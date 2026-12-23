// SPDX-License-Identifier: GPL-3.0-or-later
#define NGB_TEST_NAME "platform_audio"
#include "check.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <thread>
#include <vector>

#include "../../src/platform/adpcm_xbox.hpp"
#include "../../src/platform/audio_mixer.hpp"
#include "../../src/platform/audio_resample.hpp"
#include "../../src/platform/audio_device_stats.hpp"
#include "../../src/platform/audio_pacer.hpp"
#include "../../src/platform/audio_ring.hpp"
#include "../../src/platform/audio_sink.hpp"

using namespace ngb::platform;

namespace {
std::vector<uint8_t> pcm_bytes(const std::vector<int16_t>& v) {
    std::vector<uint8_t> b(v.size() * 2);
    for (size_t i = 0; i < v.size(); ++i) {
        b[i * 2] = static_cast<uint8_t>(v[i] & 0xFF);
        b[i * 2 + 1] = static_cast<uint8_t>((static_cast<uint16_t>(v[i]) >> 8) & 0xFF);
    }
    return b;
}
VoiceId make_mono(Mixer& m, const std::vector<int16_t>& s, uint32_t rate = 48000) {
    auto b = pcm_bytes(s);
    BufferDesc d;
    d.channels = 1; d.sample_rate = rate; d.data = b.data(); d.bytes = b.size();
    return m.create(d);
}
std::vector<int16_t> render(Mixer& m, size_t frames) {
    std::vector<int16_t> out(frames * 2);
    m.mix(out.data(), frames);
    return out;
}
}  // namespace

// ---- ring ----
// Master volume (rc5): the setting's percent scales what reaches the sink, live, and 100 is bit-exact.
TEST(master_volume_gain_sink_scales_live_and_100_is_exact) {
    struct Cap final : AudioSink {
        std::vector<int16_t> got;
        void write(const int16_t* s, size_t n) override { got.assign(s, s + n * 2); }
    } cap;
    GainSink g(&cap);
    std::vector<int16_t> in(2 * 480);
    for (size_t i = 0; i < in.size(); ++i) in[i] = static_cast<int16_t>((i % 2 ? -1 : 1) * 20000);
    g.write(in.data(), 480);
    CHECK(cap.got == in);                       // 100 %: untouched
    g.set_percent(50);
    g.write(in.data(), 480);                    // the ramp block: from full to half
    CHECK(std::abs(cap.got[0]) > std::abs(cap.got[2 * 479]) && std::abs(cap.got[2 * 479]) == 10000);
    g.write(in.data(), 480);                    // steady half
    CHECK(cap.got[0] == 10000 && cap.got[1] == -10000 && cap.got[2 * 479] == 10000);
    g.set_percent(0);
    g.write(in.data(), 480);
    g.write(in.data(), 480);
    CHECK(std::all_of(cap.got.begin(), cap.got.end(), [](int16_t v) { return v == 0; }));
    g.set_percent(250);                         // clamped to 100, back to exact after the ramp
    CHECK(g.percent() == 100);
    g.write(in.data(), 480);
    g.write(in.data(), 480);
    CHECK(cap.got == in);
}

TEST(ring_fifo_and_wraparound) {
    AudioRing r(8);
    int16_t in[2 * 6], out[2 * 6];
    for (int i = 0; i < 6; ++i) { in[i * 2] = static_cast<int16_t>(i + 1); in[i * 2 + 1] = static_cast<int16_t>(-(i + 1)); }
    CHECK(r.write(in, 6) == 6);
    CHECK(r.available() == 6 && r.space() == 2);
    CHECK(r.read(out, 4) == 4);
    CHECK(out[0] == 1 && out[7] == -4);
    CHECK(r.write(in, 6) == 6);  // wraps around the end
    int16_t big[2 * 8];
    CHECK(r.read(big, 8) == 8);
    CHECK(big[0] == 5 && big[2] == 6 && big[4] == 1 && big[14] == 6);
    CHECK(r.underrun_frames() == 0 && r.overrun_frames() == 0);
}

TEST(ring_underrun_gives_silence_and_counts) {
    AudioRing r(16);
    int16_t in[2 * 3] = {1, 1, 2, 2, 3, 3};
    r.write(in, 3);
    int16_t out[2 * 8];
    for (auto& v : out) v = 99;
    CHECK(r.read(out, 8) == 3);
    CHECK(out[4] == 3 && out[6] == 0 && out[15] == 0);
    CHECK(r.underrun_frames() == 5 && r.underrun_events() == 1);
    r.read(out, 4);
    CHECK(r.underrun_frames() == 9 && r.underrun_events() == 2);
    r.reset_stats();
    CHECK(r.underrun_frames() == 0 && r.underrun_events() == 0);
}

TEST(ring_overrun_drops_newest_and_counts) {
    AudioRing r(4);
    int16_t in[2 * 6];
    for (int i = 0; i < 12; ++i) in[i] = static_cast<int16_t>(i / 2 + 1);
    CHECK(r.write(in, 6) == 4);
    CHECK(r.overrun_frames() == 2);
    int16_t out[2 * 4];
    r.read(out, 4);
    CHECK(out[0] == 1 && out[6] == 4);  // the oldest four survive
    CHECK(r.write(in, 0) == 0);
}

TEST(ring_spsc_threads_preserve_order) {
    AudioRing r(256);
    constexpr int kN = 200000;
    std::thread prod([&] {
        int16_t f[2];
        for (int i = 1; i <= kN; ++i) {
            f[0] = static_cast<int16_t>(i & 0x7FFF); f[1] = static_cast<int16_t>(~i & 0x7FFF);
            while (r.write(f, 1) == 0) std::this_thread::yield();
        }
    });
    int expect = 1;
    bool ordered = true;
    int16_t f[2 * 32];
    while (expect <= kN) {
        const size_t got = r.read(f, 32);  // may return fewer; the rest is silence (0,0)
        for (size_t i = 0; i < got; ++i) {
            if (f[i * 2] != static_cast<int16_t>(expect & 0x7FFF) || f[i * 2 + 1] != static_cast<int16_t>(~expect & 0x7FFF)) ordered = false;
            ++expect;
        }
    }
    prod.join();
    CHECK(ordered);
}

TEST(gain_ramp_fades_without_clicks) {
    GainRamp g(100);
    std::vector<int16_t> f(2 * 300, 10000);
    g.apply(f.data(), 300);  // open: untouched
    CHECK(f[0] == 10000 && f[599] == 10000);
    g.set_open(false);
    std::vector<int16_t> a(2 * 300, 10000);
    g.apply(a.data(), 300);
    CHECK(a[0] > 9000 && a[0] < 10000);
    int maxstep = 0;
    for (int i = 1; i < 300; ++i) maxstep = std::max(maxstep, std::abs(a[i * 2] - a[(i - 1) * 2]));
    CHECK(maxstep <= 110);  // 10000/100 per frame
    CHECK(a[2 * 150] == 0 && a[2 * 299] == 0);
    CHECK(g.fully_closed());
    g.set_open(true);
    std::vector<int16_t> b(2 * 300, 10000);
    g.apply(b.data(), 300);
    CHECK(b[0] < 200 && b[2 * 299] == 10000);
}

// ---- resampler ----
TEST(resample_same_rate_is_identity) {
    LinearResampler r(1);
    r.set_rates(48000, 48000);
    std::vector<float> in(100), out(120);
    for (int i = 0; i < 100; ++i) in[i] = static_cast<float>(i);
    size_t used = 0;
    const size_t n = r.process(in.data(), 100, out.data(), 120, &used);
    CHECK(n >= 98 && n <= 100);
    bool same = true;
    for (size_t i = 0; i < n; ++i) same = same && std::fabs(out[i] - in[i]) < 1e-4f;
    CHECK(same);
}

TEST(resample_upsample_2x_interpolates_linearly) {
    LinearResampler r(1);
    r.set_rates(24000, 48000);
    std::vector<float> in = {0, 2, 4, 6, 8, 10}, out(32);
    size_t used = 0;
    const size_t n = r.process(in.data(), 6, out.data(), 32, &used);
    CHECK(n >= 9);
    bool ok = true;
    for (size_t i = 0; i < n; ++i) ok = ok && std::fabs(out[i] - static_cast<float>(i)) < 1e-4f;  // 0,1,2,3...
    CHECK(ok);
}

TEST(resample_downsample_2x_decimates) {
    LinearResampler r(1);
    r.set_rates(96000, 48000);
    std::vector<float> in(64), out(64);
    for (int i = 0; i < 64; ++i) in[i] = static_cast<float>(i);
    size_t used = 0;
    const size_t n = r.process(in.data(), 64, out.data(), 64, &used);
    CHECK(n >= 31);
    bool ok = true;
    for (size_t i = 0; i < n; ++i) ok = ok && std::fabs(out[i] - 2.0f * i) < 1e-3f;
    CHECK(ok);
}

TEST(resample_44100_to_48000_length_and_dc) {
    LinearResampler r(1);
    r.set_rates(44100, 48000);
    std::vector<float> in(44100, 0.25f), out(r.estimate_output(44100) + 8);
    size_t used = 0;
    const size_t n = r.process(in.data(), in.size(), out.data(), out.size(), &used);
    CHECK(n >= 47998 && n <= 48000);
    CHECK(used == 44100);
    bool dc = true;
    for (size_t i = 0; i < n; ++i) dc = dc && std::fabs(out[i] - 0.25f) < 1e-6f;
    CHECK(dc);
}

TEST(resample_is_chunk_invariant) {
    std::vector<float> in(5000);
    for (size_t i = 0; i < in.size(); ++i) in[i] = std::sin(0.05f * static_cast<float>(i)) * 0.5f;
    auto run = [&](size_t chunk) {
        LinearResampler r(1);
        r.set_rates(32000, 48000);
        std::vector<float> all;
        std::vector<float> out(chunk * 2 + 8);
        for (size_t pos = 0; pos < in.size(); pos += chunk) {
            const size_t n = std::min(chunk, in.size() - pos);
            size_t used = 0;
            size_t produced = r.process(in.data() + pos, n, out.data(), out.size(), &used);
            all.insert(all.end(), out.begin(), out.begin() + static_cast<long>(produced));
        }
        return all;
    };
    const auto ref = run(5000);
    for (size_t chunk : {1u, 3u, 7u, 64u, 999u}) {
        const auto got = run(chunk);
        CHECK(got.size() == ref.size());
        bool same = got.size() == ref.size();
        for (size_t i = 0; same && i < ref.size(); ++i) same = got[i] == ref[i];
        CHECK(same);
    }
}

TEST(resample_output_cap_limits_and_resumes) {
    LinearResampler r(1);
    r.set_rates(24000, 48000);
    std::vector<float> in(100);
    for (int i = 0; i < 100; ++i) in[i] = static_cast<float>(i);
    std::vector<float> all, out(7);
    size_t pos = 0;
    int guard = 0;
    while (pos < in.size() && guard++ < 1000) {
        size_t used = 0;
        const size_t n = r.process(in.data() + pos, in.size() - pos, out.data(), 7, &used);
        all.insert(all.end(), out.begin(), out.begin() + static_cast<long>(n));
        pos += used;
        if (n == 0 && used == 0) break;
    }
    LinearResampler r2(1);
    r2.set_rates(24000, 48000);
    std::vector<float> ref(300);
    size_t u2 = 0;
    const size_t n2 = r2.process(in.data(), 100, ref.data(), 300, &u2);
    CHECK(all.size() == n2);
    bool same = all.size() == n2;
    for (size_t i = 0; same && i < n2; ++i) same = all[i] == ref[i];
    CHECK(same);
}

TEST(resample_stereo_keeps_channels_apart) {
    LinearResampler r(2);
    r.set_rates(24000, 48000);
    std::vector<float> in = {0, 10, 2, 8, 4, 6, 6, 4}, out(40);
    size_t used = 0;
    const size_t n = r.process(in.data(), 4, out.data(), 20, &used);
    CHECK(n >= 5);
    CHECK(std::fabs(out[0] - 0) < 1e-5f && std::fabs(out[1] - 10) < 1e-5f);
    CHECK(std::fabs(out[2] - 1) < 1e-5f && std::fabs(out[3] - 9) < 1e-5f);
}

TEST(resample_ignores_zero_rates) {
    LinearResampler r(1);
    r.set_rates(0, 48000);
    r.set_rates(48000, 0);
    std::vector<float> in(10, 1.0f), out(20);
    size_t used = 0;
    CHECK(r.process(in.data(), 10, out.data(), 20, &used) >= 8);
}

// ---- mixer ----
TEST(mixer_plays_native_rate_buffer_exactly_then_stops) {
    Mixer m;
    std::vector<int16_t> s = {1000, -2000, 3000, -4000, 5000};
    const VoiceId v = make_mono(m, s);
    CHECK(v != 0);
    CHECK(m.play(v, false));
    auto out = render(m, 8);
    for (size_t i = 0; i < 5; ++i) CHECK(out[i * 2] == s[i] && out[i * 2 + 1] == s[i]);
    CHECK(out[5 * 2] == 0 && out[7 * 2 + 1] == 0);
    CHECK(!m.status(v).playing);
    CHECK(m.status(v).position == 5);
    CHECK(m.active_voices() == 0);
}

TEST(mixer_loop_repeats_and_loop_region) {
    Mixer m;
    std::vector<int16_t> s = {100, 200, 300, 400};
    const VoiceId v = make_mono(m, s);
    m.play(v, true);
    auto out = render(m, 10);
    const int expect[10] = {100, 200, 300, 400, 100, 200, 300, 400, 100, 200};
    bool ok = true;
    for (int i = 0; i < 10; ++i) ok = ok && out[i * 2] == expect[i];
    CHECK(ok);
    CHECK(m.status(v).looping);
    // loop region: frames 1..2 only
    const VoiceId w = make_mono(m, s);
    CHECK(m.set_loop_region(w, 1, 2));
    CHECK(!m.set_loop_region(w, 3, 5));  // out of range
    m.set_position(w, 1);
    m.stop(v);
    m.play(w, true);
    out = render(m, 6);
    const int e2[6] = {200, 300, 200, 300, 200, 300};
    ok = true;
    for (int i = 0; i < 6; ++i) ok = ok && out[i * 2] == e2[i];
    CHECK(ok);
}

TEST(mixer_volume_in_millibels) {
    Mixer m;
    const VoiceId v = make_mono(m, std::vector<int16_t>(4, 10000));
    m.set_volume(v, -600);  // -6 dB = 0.501
    m.play(v, false);
    auto out = render(m, 2);
    CHECK(std::abs(out[0] - 5012) <= 3);
    const VoiceId z = make_mono(m, std::vector<int16_t>(4, 10000));
    m.set_volume(z, -10000);
    m.set_volume(v, -10000);
    m.play(z, false);
    out = render(m, 2);
    CHECK(out[0] == 0);
    CHECK(Mixer::mb_to_gain(0) == 1.0f && Mixer::mb_to_gain(5) == 1.0f);
    CHECK(std::fabs(Mixer::mb_to_gain(-2000) - 0.1f) < 1e-4f);
}

TEST(mixer_pan_attenuates_opposite_channel) {
    Mixer m;
    const VoiceId v = make_mono(m, std::vector<int16_t>(8, 10000));
    m.set_pan(v, 10000);  // full right
    m.play(v, false);
    auto out = render(m, 2);
    CHECK(out[0] == 0 && out[1] == 10000);
    m.set_pan(v, -10000);
    m.set_position(v, 0);
    m.play(v, false);
    out = render(m, 2);
    CHECK(out[0] == 10000 && out[1] == 0);
    m.set_pan(v, -2000);  // -20 dB on the right
    m.set_position(v, 0);
    m.play(v, false);
    out = render(m, 2);
    CHECK(out[0] == 10000 && std::abs(out[1] - 1000) <= 2);
}

TEST(mixer_stereo_buffer_keeps_channels) {
    Mixer m;
    std::vector<int16_t> s = {100, -100, 200, -200, 300, -300};
    auto b = pcm_bytes(s);
    BufferDesc d;
    d.channels = 2; d.sample_rate = 48000; d.data = b.data(); d.bytes = b.size();
    const VoiceId v = m.create(d);
    m.play(v, false);
    auto out = render(m, 3);
    CHECK(out[0] == 100 && out[1] == -100 && out[4] == 300 && out[5] == -300);
}

TEST(mixer_frequency_changes_pitch_and_rate_conversion) {
    Mixer m;
    std::vector<int16_t> ramp(200);
    for (int i = 0; i < 200; ++i) ramp[i] = static_cast<int16_t>(i * 10);
    // 24 kHz source plays at 48 kHz: each source frame lasts two output frames
    const VoiceId v = make_mono(m, ramp, 24000);
    m.play(v, false);
    auto out = render(m, 20);
    CHECK(out[0] == 0 && std::abs(out[2] - 5) <= 1 && std::abs(out[4] - 10) <= 1 && std::abs(out[6] - 15) <= 1);
    // set_frequency 96 kHz on a 48 kHz buffer reads two frames per output frame
    m.stop(v);
    const VoiceId w = make_mono(m, ramp, 48000);
    m.set_frequency(w, 96000);
    m.play(w, false);
    out = render(m, 10);
    CHECK(out[0] == 0 && std::abs(out[2] - 20) <= 1 && std::abs(out[4] - 40) <= 1);
    m.set_frequency(w, 1);  // clamped to the documented minimum, not UB
    CHECK(m.status(w).valid);
}

TEST(mixer_sums_voices_and_clips) {
    Mixer m;
    const VoiceId a = make_mono(m, std::vector<int16_t>(4, 30000));
    const VoiceId b = make_mono(m, std::vector<int16_t>(4, 30000));
    const VoiceId c = make_mono(m, std::vector<int16_t>(4, -30000));
    m.play(a, false); m.play(b, false);
    auto out = render(m, 2);
    CHECK(out[0] == 32767);  // clipped, not wrapped
    m.set_position(a, 0); m.set_position(b, 0); m.play(a, false); m.play(b, false); m.play(c, false); m.set_position(c, 0);
    m.stop(c);
    const VoiceId d = make_mono(m, std::vector<int16_t>(4, -30000));
    const VoiceId e = make_mono(m, std::vector<int16_t>(4, -30000));
    m.stop(a); m.stop(b);
    m.play(d, false); m.play(e, false);
    out = render(m, 2);
    CHECK(out[0] == -32768);
}

TEST(mixer_adpcm_buffer_decodes_on_create) {
    // 1 block of synthetic ADPCM: header predictor 1000, nibbles 0 -> output creeps slowly from 1000.
    std::vector<uint8_t> blk(36, 0);
    blk[0] = 1000 & 0xFF; blk[1] = 1000 >> 8;
    Mixer m;
    BufferDesc d;
    d.format = BufferFormat::XboxAdpcm; d.channels = 1; d.sample_rate = 48000; d.data = blk.data(); d.bytes = blk.size();
    const VoiceId v = m.create(d);
    CHECK(v != 0);
    CHECK(m.status(v).length == 65);
    m.play(v, false);
    auto out = render(m, 65);
    CHECK(out[0] == 1000);
    // the decoded stream equals the standalone decoder
    std::vector<int16_t> ref;
    xadpcm_decode(blk.data(), blk.size(), 1, ref);
    bool same = true;
    for (size_t i = 0; i < 65; ++i) same = same && out[i * 2] == ref[i];
    CHECK(same);
    // too small for one block -> rejected
    d.bytes = 20;
    CHECK(m.create(d) == 0);
}

TEST(mixer_rejects_bad_buffers_and_handles) {
    Mixer m(2);
    BufferDesc d;
    uint8_t b[8] = {};
    d.data = b; d.bytes = 8;
    d.channels = 3;
    CHECK(m.create(d) == 0);
    d.channels = 1; d.sample_rate = 0;
    CHECK(m.create(d) == 0);
    d.sample_rate = 48000; d.bytes = 1;
    CHECK(m.create(d) == 0);
    d.bytes = 8;
    const VoiceId a = m.create(d), b2 = m.create(d);
    CHECK(a == 1 && b2 == 2);
    CHECK(m.create(d) == 0);  // table full
    CHECK(m.destroy(a));
    CHECK(!m.destroy(a));
    CHECK(m.create(d) == 1);  // slot reused
    CHECK(!m.play(0, false) && !m.play(99, false) && !m.play(-1, false));
    CHECK(!m.status(77).valid);
}

TEST(mixer_gate_fades_out_on_pause) {
    Mixer m;
    const VoiceId v = make_mono(m, std::vector<int16_t>(4000, 10000));
    m.play(v, false);
    render(m, 10);
    m.gate().set_open(false);
    auto out = render(m, 600);
    CHECK(out[0] < 10000 && out[2 * 599] == 0);
    CHECK(m.gate().fully_closed());
}

// ---- pump and device behaviour ----
TEST(pump_fills_to_target_and_never_overruns) {
    Mixer m;
    AudioRing ring(4800);
    AudioPump p(m, ring, 2400);
    const size_t n = p.pump();
    CHECK(n >= 2400 && n <= 2400 + 256);
    CHECK(ring.available() >= 2400);
    CHECK(p.pump() == 0);  // already full enough
    CHECK(ring.overrun_frames() == 0);
}

TEST(device_loop_one_second_has_no_underruns_when_pumped) {
    Mixer m;
    std::vector<int16_t> s(48000);
    for (int i = 0; i < 48000; ++i) s[i] = static_cast<int16_t>(8000 * std::sin(0.1 * i));
    const VoiceId v = make_mono(m, s);
    m.play(v, false);
    AudioRing ring(8192);
    AudioPump p(m, ring, 2400);
    p.pump();  // prefill before the device starts
    std::vector<int16_t> dev(1024 * 2);
    for (int tick = 0; tick < 46; ++tick) {  // ~1 s of 1024-frame device buffers
        ring.read(dev.data(), 1024);
        p.pump();
    }
    CHECK(ring.underrun_frames() == 0);
    CHECK(ring.overrun_frames() == 0);
}

TEST(device_loop_starved_producer_counts_underruns) {
    AudioRing ring(4096);
    std::vector<int16_t> dev(1024 * 2);
    ring.read(dev.data(), 1024);
    CHECK(ring.underrun_events() == 1 && ring.underrun_frames() == 1024);
}

// ---- AudioPacer (ADR 0039) ----------------------------------------------------------------------------------------
namespace {
constexpr double kTwoPi = 6.28318530717958647692;
// A 220 Hz sine source written to the ring in bursts; the device reads 512 frames whenever due. Simulated time.
struct PaceSim {
    AudioRing ring{9600};
    AudioPacer pacer;
    PaceSim() : PaceSim(PacerConfig()) {}
    explicit PaceSim(const PacerConfig& c) : pacer(ring, c) {}
    int64_t max_ppm_step = 0, last_ppm = 0;  // largest change of the correction between two device reads
    std::vector<int64_t>* trace = nullptr;   // the correction at each device read (one per 10.67 ms)
    double phase = 0, amp = 8000;
    uint64_t clicks = 0, overrun = 0;
    int prev = 0;
    bool have = false;
    // seconds of wall time; producer delivers `rate` x 48 kHz in bursts every burst_ms.
    void run(double seconds, double rate, double burst_ms, bool count_clicks = true) {
        const double dt = 0.0005;
        double t = 0, next_burst = 0, next_dev = 0, owed = 0;
        std::vector<int16_t> chunk, out(512 * 2);
        const double slope = amp * kTwoPi * 220 / 48000;
        while (t < seconds) {
            if (t >= next_burst) {
                owed += rate * 48000 * burst_ms / 1000.0;
                const size_t n = static_cast<size_t>(owed);
                owed -= double(n);
                chunk.resize(n * 2);
                for (size_t i = 0; i < n; ++i) {
                    const int16_t v = static_cast<int16_t>(std::lround(amp * std::sin(phase)));
                    chunk[2 * i] = chunk[2 * i + 1] = v;
                    phase += kTwoPi * 220 / 48000;
                }
                const size_t w = ring.write(chunk.data(), n);
                overrun += n - w;
                next_burst += burst_ms / 1000.0;
            }
            if (t >= next_dev) {
                pacer.read(out.data(), 512);
                {
                    const int64_t ppm = pacer.stats().ratio_ppm;
                    max_ppm_step = std::max<int64_t>(max_ppm_step, std::llabs(ppm - last_ppm));
                    last_ppm = ppm;
                    if (trace) trace->push_back(ppm);
                }
                for (int i = 0; i < 512; ++i) {
                    // The resampler moves the pitch by at most 0.5 %, a crossfade or fade by amp / 96 per frame.
                    if (count_clicks && have && std::abs(out[2 * i] - prev) > slope * 1.1 + amp / 96.0 + 2) ++clicks;
                    prev = out[2 * i];
                    have = true;
                }
                next_dev += 512 / 48000.0;
            }
            t += dt;
        }
    }
};
}  // namespace

TEST(ring_peek_and_consume) {
    AudioRing r(8);
    const int16_t in[10] = {1, -1, 2, -2, 3, -3, 4, -4, 5, -5};
    CHECK(r.write(in, 5) == 5);
    int16_t o[6] = {};
    CHECK(r.peek(o, 1, 3) == 3 && o[0] == 2 && o[5] == -4);
    CHECK(r.available() == 5);  // peek consumes nothing
    CHECK(r.peek(o, 5, 1) == 0);
    CHECK(r.consume(2) == 2 && r.available() == 3);
    CHECK(r.consume(10) == 3 && r.available() == 0 && r.underrun_events() == 0);
}

TEST(pacer_slow_bursty_producer_plays_without_underrun_or_click) {
    // ~30 guest frames per second worth of bursts (33 ms) at the real rate: the jitter buffer absorbs them.
    PaceSim s;
    s.run(30, 1.0, 33.3);
    const auto st = s.pacer.stats();
    CHECK(st.starts == 1 && st.underruns == 0 && st.dropped_frames == 0 && s.overrun == 0);
    CHECK(s.clicks == 0);
    const double avg_ms = double(st.fill_sum) / st.fill_reads / 48.0;
    std::printf("  bursts of 33 ms: fill avg %.1f ms, min %.1f ms, max %.1f ms, drift %lld ppm\n", avg_ms,
                st.fill_min / 48.0, st.fill_max / 48.0, (long long)st.ratio_ppm);
    CHECK(avg_ms > 40 && avg_ms < 80);
}

TEST(pacer_corrects_drift_both_ways) {
    for (double rate : {1.003, 0.997}) {
        PaceSim s;
        s.run(120, rate, 8);
        const auto st = s.pacer.stats();
        std::printf("  producer at %.3f x: drift %lld ppm, fill %.1f ms, underruns %llu, dropped %llu\n", rate,
                    (long long)st.ratio_ppm, st.fill / 48.0, (unsigned long long)st.underruns,
                    (unsigned long long)st.dropped_frames);
        CHECK(st.underruns == 0 && st.dropped_frames == 0 && s.clicks == 0);
        CHECK(rate > 1 ? st.ratio_ppm > 1500 : st.ratio_ppm < -1500);  // ~3000 ppm needed
    }
}

TEST(pacer_recentres_fill_on_target_under_standing_drift_for_30_minutes) {
    // A producer 0.3 % slow in 33 ms bursts: proportional control alone parks the fill ~30 % under the target (the
    // drain seen in the rc10 console logs); the integral term must bring it back to the target.
    for (double rate : {0.997, 1.003}) {
        PaceSim s;
        s.run(120, rate, 33.3);  // settle
        const auto a = s.pacer.stats();
        s.run(1800, rate, 33.3);
        const auto b = s.pacer.stats();
        const double avg_ms = double(b.fill_sum - a.fill_sum) / double(b.fill_reads - a.fill_reads) / 48.0;
        std::printf("  30 min at %.3f x: fill avg %.1f ms, drift %lld ppm, underruns %llu, dropped %llu\n", rate,
                    avg_ms, (long long)b.ratio_ppm, (unsigned long long)b.underruns,
                    (unsigned long long)b.dropped_frames);
        CHECK(avg_ms > 54 && avg_ms < 66);
        CHECK(b.underruns == 0 && b.dropped_frames == 0 && s.clicks == 0);
    }
}

TEST(pacer_underrun_replays_the_tail_then_fades_to_silence_without_clicks) {
    AudioRing r(9600);
    PacerConfig c;
    AudioPacer p(r, c);
    const double slope = 8000 * kTwoPi * 220 / 48000;
    double ph = 0;
    std::vector<int16_t> in(2 * 4800), out(2 * 256);
    for (auto& v : in) v = 0;
    for (size_t i = 0; i < 4800; ++i, ph += kTwoPi * 220 / 48000) in[2 * i] = in[2 * i + 1] = int16_t(8000 * std::sin(ph));
    r.write(in.data(), 4800);
    int prev = 0, clicks = 0;
    bool started = false;
    unsigned loud = 0, tail_loud = 0;
    for (int k = 0; k < 60; ++k) {  // 60 x 256 frames = 320 ms; the ring (100 ms) runs dry after 18 reads
        p.read(out.data(), 256);
        for (int i = 0; i < 256; ++i) {
            if (started && std::abs(out[2 * i] - prev) > slope * 1.1 + 8000.0 / 96 + 2) ++clicks;
            prev = out[2 * i];
            started = started || out[2 * i] != 0;
            if (k >= 20 && k < 30 && out[2 * i]) ++loud;  // 20-30: after the ring ran dry, inside the 50 ms replay
            if (k >= 50 && out[2 * i]) ++tail_loud;
        }
    }
    const auto st = p.stats();
    CHECK(st.underruns == 1);
    CHECK(clicks == 0);
    CHECK(loud > 300);      // replayed, not an instant cut to silence
    CHECK(tail_loud == 0);  // and silent once the hold has faded
    // RC12 accounting: the 50 ms hold is repeated audio, the rest is missing; nothing is unaccounted for.
    CHECK(st.replayed_frames == c.hold_frames && st.synthesized_frames == 0);
    CHECK(st.silence_frames > 0 && st.replayed_frames + st.synthesized_frames + st.silence_frames == st.concealed_frames);
}

// NGB_APU_CONCEAL=fade (hold_frames = 0): the same starvation with no repeated audio: a 2 ms decay, then silence.
TEST(pacer_fade_recovery_repeats_nothing_and_accounts_for_every_concealed_frame) {
    AudioRing r(9600);
    PacerConfig c;
    c.hold_frames = 0;
    AudioPacer p(r, c);
    std::vector<int16_t> in(2 * 4800), out(2 * 256);
    double ph = 0;
    for (size_t i = 0; i < 4800; ++i, ph += kTwoPi * 220 / 48000) in[2 * i] = in[2 * i + 1] = int16_t(8000 * std::sin(ph));
    r.write(in.data(), 4800);
    int prev = 0, worst = 0;
    unsigned late_loud = 0;
    for (int k = 0; k < 60; ++k) {
        p.read(out.data(), 256);
        for (int i = 0; i < 256; ++i) {
            worst = std::max(worst, std::abs(out[2 * i] - prev));
            prev = out[2 * i];
            if (k >= 20 && out[2 * i]) ++late_loud;  // 13 ms after the ring ran dry: already silent
        }
    }
    const auto st = p.stats();
    CHECK(st.underruns == 1);
    CHECK(st.replayed_frames == 0);
    CHECK(st.synthesized_frames > 0 && st.synthesized_frames <= c.fade_frames);
    CHECK(st.replayed_frames + st.synthesized_frames + st.silence_frames == st.concealed_frames);
    CHECK(late_loud == 0);
    CHECK(worst < 8000 * kTwoPi * 220 / 48000 * 1.1 + 8000.0 / 96 + 2);  // no step larger than the tone's slope plus the decay's
}

TEST(pacer_fast_producer_is_cut_back_without_overflow) {
    PaceSim s;
    s.run(5, 1.0, 8);
    s.run(3, 1.6, 8);  // a burst well above real time: drift alone cannot follow
    const auto st = s.pacer.stats();
    std::printf("  producer at 1.6 x for 3 s: dropped %.1f ms, overrun %llu frames, clicks %llu\n",
                st.dropped_frames / 48.0, (unsigned long long)s.overrun, (unsigned long long)s.clicks);
    CHECK(st.dropped_frames > 0 && s.overrun == 0 && st.underruns == 0);
    CHECK(st.fill_max <= s.pacer.config().high_frames + 2 * 48 * 8);
}

TEST(pacer_starvation_fades_out_and_restarts_with_a_fade_in) {
    PaceSim s;
    s.run(3, 1.0, 8);
    s.run(0.5, 0.0, 8);  // the producer stops
    auto st = s.pacer.stats();
    CHECK(st.underruns == 1 && !st.playing && st.concealed_frames > 0);
    s.run(3, 1.0, 8);
    st = s.pacer.stats();
    CHECK(st.underruns == 1 && st.starts == 2 && st.playing);
    CHECK(s.clicks == 0);  // fade out, silence, fade in: no step larger than the fades allow
    // Before the first start nothing is counted as concealed.
    AudioRing r(1000);
    AudioPacer p(r);
    int16_t out[64];
    p.read(out, 32);
    CHECK(p.stats().concealed_frames == 0 && p.stats().played_frames == 0 && out[0] == 0);
}

// ---- device queue monitor (RC12 4.1 stage 6: the device's own queue running dry is invisible to the pacer) ----
TEST(device_queue_monitor_counts_a_dry_queue_and_the_time_it_was_empty) {
    DeviceQueueMonitor m(512);
    const int64_t ms = 1000000;
    m.poll(0, 0, 4);                // priming: nothing queued before the first submission is not a dry queue
    CHECK(m.stats().dry_polls == 0);
    m.poll(11 * ms, 3, 1);          // one buffer played, refilled
    m.poll(22 * ms, 3, 1);
    CHECK(m.stats().dry_polls == 0 && m.stats().min_held == 3);
    // The feeder is late by 60 ms: four buffers (42.67 ms) cannot cover it, the device was silent for 17.3 ms at least.
    m.poll(82 * ms, 0, 4);
    DeviceQueueMonitor::Stats s = m.stats();
    CHECK(s.dry_polls == 1 && s.min_held == 0);
    CHECK(s.max_poll_gap_ns == 60 * ms);
    CHECK(s.dry_ns > 17 * ms && s.dry_ns < 18 * ms);
    CHECK(s.submitted_frames == 10 * 512);
    CHECK(s.polls == 4);
    // A poll that finds the queue empty but within what was queued (it drained exactly) counts dry, with no dry time.
    m.poll(120 * ms, 0, 4);
    CHECK(m.stats().dry_polls == 2 && m.stats().dry_ns == s.dry_ns);
}

TEST(device_queue_monitor_reports_played_against_wall_time) {
    DeviceQueueMonitor m(512);
    CHECK(!m.stats().played_valid);
    CHECK(DeviceQueueMonitor::format(m.stats()) ==
          "AUDIO_DEV polls=0 dry_polls=0 dry_ms=0.0 min_held=0 max_poll_gap_ms=0.0 submitted_ms=0.0 played_ms=-1.0 wall_ms=-1.0 "
          "shortfall_ms=-1.0");
    m.played(1000000000, 96000);             // the origin: counts from here
    m.played(2000000000, 96000 + 47040);     // one second of wall time, 980 ms played: 20 ms were not sound
    const DeviceQueueMonitor::Stats s = m.stats();
    CHECK(s.played_valid && s.played_frames == 47040 && s.wall_ns == 1000000000);
    m.poll(0, 0, 4);
    CHECK(DeviceQueueMonitor::format(m.stats()) ==
          "AUDIO_DEV polls=1 dry_polls=0 dry_ms=0.0 min_held=0 max_poll_gap_ms=0.0 submitted_ms=42.7 played_ms=980.0 wall_ms=1000.0 "
          "shortfall_ms=20.0");
}
// ---- NGB_APU_DRIFT=v2 (RC12 spec 4.5): bounded, slew-limited, anti-windup, reset after a discontinuity ----
namespace {
PacerConfig drift_v2_config() {
    PacerConfig c;
    c.drift_v2 = true;
    return c;
}
}  // namespace

TEST(drift_v2_holds_the_target_under_standing_drift_like_the_shipped_controller) {
    for (double rate : {0.997, 1.003}) {
        PaceSim s(drift_v2_config());
        s.run(120, rate, 33.3);
        const auto a = s.pacer.stats();
        s.run(600, rate, 33.3);
        const auto b = s.pacer.stats();
        const double avg_ms = double(b.fill_sum - a.fill_sum) / double(b.fill_reads - a.fill_reads) / 48.0;
        std::printf("  v2, 10 min at %.3f x: fill avg %.1f ms, drift %lld ppm, underruns %llu, dropped %llu, largest step %lld ppm\n",
                    rate, avg_ms, (long long)b.ratio_ppm, (unsigned long long)b.underruns,
                    (unsigned long long)b.dropped_frames, (long long)s.max_ppm_step);
        CHECK(avg_ms > 54 && avg_ms < 66);
        CHECK(b.underruns == 0 && b.dropped_frames == 0 && s.clicks == 0);
        CHECK(std::llabs(b.ratio_ppm) <= 5000);
    }
}

TEST(drift_v2_is_slew_limited) {
    // 512 frames per read at 1000 ppm/s: at most 10.7 ppm per read (+1 for the rounding of the reported value). The
    // shipped controller jumps by hundreds of ppm on a burst.
    PaceSim v1, v2(drift_v2_config());
    for (PaceSim* s : {&v1, &v2}) {
        s->run(20, 1.0, 33.3);
        s->run(20, 1.001, 33.3);  // the producer's clock steps by 0.1 %, then by 0.2 % the other way
        s->run(20, 0.999, 33.3);
    }
    std::printf("  largest change of the correction between two reads: shipped %lld ppm, v2 %lld ppm\n",
                (long long)v1.max_ppm_step, (long long)v2.max_ppm_step);
    CHECK(v2.max_ppm_step <= 12);
    CHECK(v1.max_ppm_step > v2.max_ppm_step);
    CHECK(v2.pacer.stats().underruns == 0);
}

TEST(drift_v2_does_not_wind_up_in_a_stall_and_returns_to_its_settled_value) {
    // A long quiet stretch at +0.1 % teaches the integral the clocks; then the producer starves for 20 s (a guest
    // stall: 60 % of real time), then it is back. The shipped controller leaves the stall with its integral bent
    // towards the rail; v2 restarts from what it had learned.
    int64_t before[2] = {0, 0}, peak[2] = {0, 0};
    double mean_dev[2] = {0, 0};
    uint64_t underruns[2] = {0, 0};
    for (int v = 0; v < 2; ++v) {
        PaceSim s(v ? drift_v2_config() : PacerConfig());
        s.run(180, 1.001, 8);
        before[v] = s.pacer.stats().ratio_ppm;
        s.run(30, 0.992, 8, false);  // 0.8 % slow: more than the controller may correct
        std::vector<int64_t> tr;
        s.trace = &tr;
        const uint64_t u0 = s.pacer.stats().underruns;
        s.run(30, 1.001, 8, false);
        underruns[v] = s.pacer.stats().underruns - u0;
        // The 15 s after the stall (1406 reads): how far the correction is from what the clocks need, and for how long.
        const size_t n = std::min<size_t>(tr.size(), 1406);
        for (size_t i = 0; i < n; ++i) {
            const int64_t d = std::llabs(tr[i] - before[v]);
            peak[v] = std::max(peak[v], d);
            mean_dev[v] += double(d) / double(n);
        }
        std::printf("  %s: settled %lld ppm; 15 s after a 30 s stall: mean pitch error %.0f ppm, peak %lld ppm; underruns %llu\n",
                    v ? "v2     " : "shipped", (long long)before[v], mean_dev[v], (long long)peak[v],
                    (unsigned long long)underruns[v]);
    }
    CHECK(std::llabs(before[0] - 1000) < 400 && std::llabs(before[1] - 1000) < 400);  // both learned +0.1 %
    CHECK(peak[0] > 5500);                       // shipped: left at the rail (-5000 against +1000 needed)
    CHECK(peak[1] < 3500);                       // v2: never near it
    CHECK(mean_dev[1] < 0.6 * mean_dev[0]);
    CHECK(underruns[1] <= underruns[0]);
}

// The rc12 console defaults together (ApuAbFlags::apply_pacer with nothing set): v2 and the fade recovery.
TEST(rc12_default_pacer_config_holds_the_target_and_recovers_from_a_starvation_without_repeating_audio) {
    PacerConfig c;
    c.drift_v2 = true;
    c.hold_frames = 0;
    PaceSim s(c);
    s.run(120, 0.997, 33.3);
    const auto a = s.pacer.stats();
    CHECK(a.underruns == 0 && a.dropped_frames == 0 && s.clicks == 0);
    s.run(3, 0.2, 33.3, false);   // the producer nearly stops for 3 s: the ring runs dry
    s.run(60, 0.997, 33.3, false);
    const auto b = s.pacer.stats();
    CHECK(b.underruns >= 1);
    CHECK(b.replayed_frames == 0);                                // nothing repeated
    CHECK(b.synthesized_frames > 0 && b.silence_frames > 0);      // a short decay, then silence
    CHECK(b.replayed_frames + b.synthesized_frames + b.silence_frames == b.concealed_frames);
    s.run(120, 0.997, 33.3);
    const auto d = s.pacer.stats();
    CHECK(d.underruns == b.underruns && s.clicks == 0);           // steady again, no click
    CHECK(std::llabs(d.ratio_ppm + 3000) < 600);                  // and back on the clocks' mismatch
}

TEST(drift_off_is_ratio_one) {
    PacerConfig c;
    c.max_ppm = 0;
    PaceSim s(c);
    s.run(30, 1.001, 8);
    CHECK(s.pacer.stats().ratio_ppm == 0 && s.max_ppm_step == 0);
}
