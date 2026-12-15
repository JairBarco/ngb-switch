// SPDX-License-Identifier: GPL-3.0-or-later
#include "audio_mixer.hpp"

#include <algorithm>
#include <cmath>

#include "adpcm_xbox.hpp"

namespace ngb::platform {

struct Mixer::Voice {
    std::vector<int16_t> pcm;  // interleaved, `ch` channels
    int ch = 1;
    uint32_t rate = 48000;
    size_t length = 0;  // frames
    size_t loop_start = 0, loop_len = 0;  // loop_len 0 = whole buffer
    size_t pos = 0;
    bool playing = false, loop = false;
    int vol_mb = 0, pan_mb = 0;
    uint32_t freq = 0;
    LinearResampler rs{2};
};

Mixer::Mixer(size_t max_buffers) : voices_(max_buffers) {}
Mixer::~Mixer() = default;

Mixer::Voice* Mixer::find(VoiceId id) {
    if (id <= 0 || static_cast<size_t>(id) > voices_.size()) return nullptr;
    return voices_[static_cast<size_t>(id) - 1].get();
}
const Mixer::Voice* Mixer::find(VoiceId id) const {
    if (id <= 0 || static_cast<size_t>(id) > voices_.size()) return nullptr;
    return voices_[static_cast<size_t>(id) - 1].get();
}

VoiceId Mixer::create(const BufferDesc& d) {
    if ((d.channels != 1 && d.channels != 2) || d.sample_rate == 0 || d.sample_rate > kFreqMax || !d.data || d.bytes == 0)
        return 0;
    auto v = std::make_unique<Voice>();
    v->ch = d.channels;
    v->rate = d.sample_rate;
    if (d.format == BufferFormat::Pcm16) {
        const size_t frame_bytes = 2u * static_cast<size_t>(d.channels);
        const size_t frames = d.bytes / frame_bytes;
        if (frames == 0) return 0;
        v->pcm.resize(frames * static_cast<size_t>(d.channels));
        for (size_t i = 0; i < v->pcm.size(); ++i)
            v->pcm[i] = static_cast<int16_t>(static_cast<uint16_t>(d.data[i * 2] | (d.data[i * 2 + 1] << 8)));
        v->length = frames;
    } else {
        v->length = xadpcm_decode(d.data, d.bytes, d.channels, v->pcm);
        if (v->length == 0) return 0;
    }
    for (size_t i = 0; i < voices_.size(); ++i) {
        if (!voices_[i]) {
            voices_[i] = std::move(v);
            return static_cast<VoiceId>(i + 1);
        }
    }
    return 0;
}

bool Mixer::destroy(VoiceId id) {
    if (!find(id)) return false;
    voices_[static_cast<size_t>(id) - 1].reset();
    return true;
}

bool Mixer::play(VoiceId id, bool loop) {
    Voice* v = find(id);
    if (!v) return false;
    if (!v->playing) v->rs.reset();
    if (v->pos >= v->length) v->pos = 0;
    v->playing = true;
    v->loop = loop;
    return true;
}
bool Mixer::stop(VoiceId id) {
    Voice* v = find(id);
    if (!v) return false;
    v->playing = false;
    return true;
}
bool Mixer::set_position(VoiceId id, size_t frame) {
    Voice* v = find(id);
    if (!v) return false;
    v->pos = std::min(frame, v->length);
    v->rs.reset();
    return true;
}
bool Mixer::set_loop_region(VoiceId id, size_t start, size_t len) {
    Voice* v = find(id);
    if (!v) return false;
    if (len == 0) { v->loop_start = 0; v->loop_len = 0; return true; }
    if (start >= v->length || len > v->length - start) return false;
    v->loop_start = start;
    v->loop_len = len;
    return true;
}
bool Mixer::set_volume(VoiceId id, int mb) {
    Voice* v = find(id);
    if (!v) return false;
    v->vol_mb = std::clamp(mb, kVolumeMinMb, 0);
    return true;
}
bool Mixer::set_pan(VoiceId id, int mb) {
    Voice* v = find(id);
    if (!v) return false;
    v->pan_mb = std::clamp(mb, -10000, 10000);
    return true;
}
bool Mixer::set_frequency(VoiceId id, uint32_t hz) {
    Voice* v = find(id);
    if (!v) return false;
    v->freq = hz == 0 ? 0 : std::clamp(hz, kFreqMin, kFreqMax);
    return true;
}

Mixer::Status Mixer::status(VoiceId id) const {
    Status s;
    if (const Voice* v = find(id)) {
        s.valid = true; s.playing = v->playing; s.looping = v->loop && v->playing;
        s.position = v->pos; s.length = v->length;
    }
    return s;
}

size_t Mixer::active_voices() const {
    size_t n = 0;
    for (const auto& v : voices_) if (v && v->playing) ++n;
    return n;
}

float Mixer::mb_to_gain(int mb) {
    if (mb <= kVolumeMinMb) return 0.0f;
    if (mb >= 0) return 1.0f;
    return static_cast<float>(std::pow(10.0, mb / 2000.0));  // hundredths of dB -> amplitude
}

void Mixer::render(Voice& v, float* acc, size_t frames) {
    v.rs.set_rates(v.freq ? v.freq : v.rate, kOutputRate);
    const float vol = mb_to_gain(v.vol_mb);
    const float gl = vol * (v.pan_mb > 0 ? mb_to_gain(-v.pan_mb) : 1.0f);
    const float gr = vol * (v.pan_mb < 0 ? mb_to_gain(v.pan_mb) : 1.0f);
    const size_t region_start = v.loop && v.loop_len ? v.loop_start : 0;
    const size_t region_end = v.loop && v.loop_len ? v.loop_start + v.loop_len : v.length;
    constexpr size_t kChunk = 512, kOutChunk = 1024;
    float in[kChunk * 2], out[kOutChunk * 2];
    size_t done = 0;
    while (done < frames && v.playing) {
        if (v.pos >= region_end) {
            if (v.loop) v.pos = region_start;
            else { v.playing = false; v.pos = v.length; break; }
        }
        const size_t n_in = std::min(kChunk, region_end - v.pos);
        for (size_t i = 0; i < n_in; ++i) {
            const size_t f = v.pos + i;
            const float l = v.pcm[f * static_cast<size_t>(v.ch)] / 32768.0f;
            const float r = v.ch == 2 ? v.pcm[f * 2 + 1] / 32768.0f : l;
            in[i * 2] = l; in[i * 2 + 1] = r;
        }
        size_t consumed = 0;
        const size_t cap = std::min(kOutChunk, frames - done);
        const size_t produced = v.rs.process(in, n_in, out, cap, &consumed);
        for (size_t i = 0; i < produced; ++i) {
            acc[(done + i) * 2] += out[i * 2] * gl;
            acc[(done + i) * 2 + 1] += out[i * 2 + 1] * gr;
        }
        done += produced;
        v.pos += consumed;
        if (produced == 0 && consumed == 0) break;  // cannot happen with cap > 0; guards against a spin
    }
}

void Mixer::mix(int16_t* out, size_t frames) {
    std::vector<float> acc(frames * 2, 0.0f);
    for (auto& v : voices_)
        if (v && v->playing) render(*v, acc.data(), frames);
    for (size_t i = 0; i < frames * 2; ++i) {
        const float s = std::clamp(acc[i] * 32768.0f, -32768.0f, 32767.0f);
        out[i] = static_cast<int16_t>(std::lround(s));
    }
    gate_.apply(out, frames);
}

size_t AudioPump::pump() {
    size_t produced = 0;
    int16_t block[256 * 2];
    while (r_.available() < target_ && r_.space() > 0) {
        const size_t n = std::min<size_t>(256, r_.space());
        m_.mix(block, n);
        r_.write(block, n);
        produced += n;
    }
    total_ += produced;
    return produced;
}

}  // namespace ngb::platform
