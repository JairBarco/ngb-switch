// SPDX-License-Identifier: GPL-3.0-or-later
#include "audio_sink.hpp"

#include <algorithm>
#include <chrono>
#include <thread>

namespace ngb::platform {

namespace {
void put16(uint8_t* p, uint32_t v) { p[0] = uint8_t(v); p[1] = uint8_t(v >> 8); }
void put32(uint8_t* p, uint32_t v) { put16(p, v); put16(p + 2, v >> 16); }
}  // namespace

void wav_header(uint8_t h[44], uint64_t frames, uint32_t rate) {
    // Canonical RIFF/WAVE, PCM format tag 1 (Microsoft "Multimedia Programming Interface and Data Specifications 1.0").
    const uint64_t bytes64 = frames * 4;
    const uint32_t bytes = bytes64 > 0xFFFFFFFFull - 36 ? 0xFFFFFFFFu - 36 : static_cast<uint32_t>(bytes64);
    h[0] = 'R'; h[1] = 'I'; h[2] = 'F'; h[3] = 'F';
    put32(h + 4, 36 + bytes);
    h[8] = 'W'; h[9] = 'A'; h[10] = 'V'; h[11] = 'E';
    h[12] = 'f'; h[13] = 'm'; h[14] = 't'; h[15] = ' ';
    put32(h + 16, 16);
    put16(h + 20, 1);         // PCM
    put16(h + 22, 2);         // channels
    put32(h + 24, rate);
    put32(h + 28, rate * 4);  // byte rate
    put16(h + 32, 4);         // block align
    put16(h + 34, 16);        // bits per sample
    h[36] = 'd'; h[37] = 'a'; h[38] = 't'; h[39] = 'a';
    put32(h + 40, bytes);
}

bool WavSink::open(const std::string& path) {
    close();
    f_ = std::fopen(path.c_str(), "wb");
    if (!f_) return false;
    frames_ = 0;
    error_ = false;
    uint8_t h[44];
    wav_header(h, 0);
    error_ = std::fwrite(h, 1, sizeof h, f_) != sizeof h;
    return !error_;
}

void WavSink::write(const int16_t* s, size_t n) {
    if (!f_ || error_) return;
    uint8_t buf[1024 * 4];
    while (n) {
        const size_t k = n < 1024 ? n : 1024;
        for (size_t i = 0; i < k * 2; ++i) put16(buf + 2 * i, static_cast<uint16_t>(s[i]));  // little-endian
        if (std::fwrite(buf, 4, k, f_) != k) { error_ = true; return; }
        frames_ += k;
        s += k * 2;
        n -= k;
    }
}

void WavSink::close() {
    if (!f_) return;
    uint8_t h[44];
    wav_header(h, frames_);
    if (std::fseek(f_, 0, SEEK_SET) == 0) std::fwrite(h, 1, sizeof h, f_);
    std::fclose(f_);
    f_ = nullptr;
}

void RingSink::write(const int16_t* s, size_t n) {
    int waited = 0;
    while (n) {
        const size_t w = r_.write(s, std::min(n, r_.space()));
        s += w * 2;
        n -= w;
        if (!n) break;
        if (waited >= max_wait_ms_) {
            dropped_ += n;
            return;
        }
        service();  // let the device take what it has released
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        ++waited;
    }
}

uint64_t fnv1a64(const uint8_t* p, size_t n, uint64_t h) {
    for (size_t i = 0; i < n; ++i) {
        h ^= p[i];
        h *= 0x100000001b3ull;
    }
    return h;
}

}  // namespace ngb::platform
