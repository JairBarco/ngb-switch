// SPDX-License-Identifier: GPL-3.0-or-later
#include "frame_capture.hpp"

#include <algorithm>
#include <cstdio>
#include <memory>

#include "../devices/nv2a.hpp"

#if defined(NGB_HAVE_ZSTD)
#include <zstd.h>
#endif

namespace ngb::pgraph {

namespace {

bool ends_with(const std::string& s, const char* suffix) {
    const std::size_t n = std::char_traits<char>::length(suffix);
    return s.size() >= n && s.compare(s.size() - n, n, suffix) == 0;
}

// A byte sink over a FILE: plain, or one zstd stream when compressing.
class Sink {
public:
    Sink(std::FILE* f, bool zstd) : f_(f) {
#if defined(NGB_HAVE_ZSTD)
        if (zstd) {
            z_ = ZSTD_createCStream();
            ok_ = z_ && !ZSTD_isError(ZSTD_initCStream(z_, 3));
            out_.resize(ZSTD_CStreamOutSize());
        }
#else
        ok_ = !zstd;   // asked for .zst without libzstd: refused by the caller before this
#endif
    }
    ~Sink() {
#if defined(NGB_HAVE_ZSTD)
        if (z_) ZSTD_freeCStream(z_);
#endif
    }
    Sink(const Sink&) = delete;
    Sink& operator=(const Sink&) = delete;
    bool put(const void* p, std::size_t n) {
        if (!ok_) return false;
#if defined(NGB_HAVE_ZSTD)
        if (z_) {
            ZSTD_inBuffer in{p, n, 0};
            while (ok_ && in.pos < in.size) {
                ZSTD_outBuffer o{out_.data(), out_.size(), 0};
                ok_ = !ZSTD_isError(ZSTD_compressStream(z_, &o, &in)) && flush_out(o.pos);
            }
            return ok_;
        }
#endif
        ok_ = std::fwrite(p, 1, n, f_) == n;
        written_ += n;
        return ok_;
    }
    bool finish() {
#if defined(NGB_HAVE_ZSTD)
        if (z_ && ok_) {
            std::size_t left = 1;
            while (ok_ && left) {
                ZSTD_outBuffer o{out_.data(), out_.size(), 0};
                left = ZSTD_endStream(z_, &o);
                ok_ = !ZSTD_isError(left) && flush_out(o.pos);
            }
        }
#endif
        return ok_;
    }
    std::uint64_t written() const { return written_; }

private:
    bool flush_out(std::size_t n) {
        const bool w = std::fwrite(out_.data(), 1, n, f_) == n;
        written_ += n;
        return w;
    }
    std::FILE* f_;
    bool ok_ = true;
    std::uint64_t written_ = 0;
    std::vector<std::uint8_t> out_;
#if defined(NGB_HAVE_ZSTD)
    ZSTD_CStream* z_ = nullptr;
#endif
};

}  // namespace

bool FrameCapture::arm(const std::string& path, const std::string& meta) {
    int expect = kIdle;
    std::lock_guard<std::mutex> g(mu_);
    if (!state_.compare_exchange_strong(expect, kArmed, std::memory_order_acq_rel)) return false;
    path_ = path;
    meta_ = meta;
    return true;
}

std::string FrameCapture::result() const {
    std::lock_guard<std::mutex> g(mu_);
    return result_;
}

void FrameCapture::record(const Item* it, std::size_t n) {
    for (std::size_t i = 0; i < n; ++i) cap_.methods.push_back({it[i].cls, it[i].method, it[i].param});
}

void FrameCapture::at_flip(const gfx::Kelvin& k, dev::Nv2a* nv) {
    if (state_.load(std::memory_order_relaxed) == kArmed) {   // the captured frame starts after this flip
        cap_ = gfx::NvCapture{};
        k.capture_state(&cap_.preamble);
        cap_.methods.reserve(1u << 16);
        state_.store(kRecording, std::memory_order_relaxed);
        return;
    }
    std::string path;
    {
        std::lock_guard<std::mutex> g(mu_);
        path = path_;
        cap_.meta = meta_;
    }
    std::uint64_t bytes = 0;
    std::string err;
    const bool ok = write_file(path, cap_, nv, &bytes, &err);
    char line[64];
    std::snprintf(line, sizeof line, " bytes=%llu methods=%zu", static_cast<unsigned long long>(bytes), cap_.methods.size());
    {
        std::lock_guard<std::mutex> g(mu_);
        result_ = ok ? "path=" + path + line : "fail=" + err;
    }
    cap_ = gfx::NvCapture{};   // the method list can be large: freed now
    state_.store(kIdle, std::memory_order_release);
    finished_.fetch_add(1, std::memory_order_acq_rel);
}

bool FrameCapture::write_file(const std::string& path, gfx::NvCapture& c, dev::Nv2a* nv, std::uint64_t* bytes,
                              std::string* err) {
    const bool zstd = ends_with(path, ".zst");
#if !defined(NGB_HAVE_ZSTD)
    if (zstd) {
        *err = "zstd not linked in this build (use a .ngbcap path)";
        return false;
    }
#endif
    if (nv) {   // RAMIN now; the RAM streams from the guest below (no copy of it is held)
        c.ramin.resize(0x100000);   // dev::kRaminSize
        nv->copy_ramin(c.ramin.data());
    }
    const std::uint64_t ram_size = nv ? nv->ram_bytes() : c.ram.size();
    std::vector<std::uint8_t> prefix;
    gfx::nv_capture_write_prefix(c, ram_size, &prefix);
    std::FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) {
        *err = "cannot create " + path;
        return false;
    }
    bool ok;
    std::uint64_t written = 0;
    {
        Sink s(f, zstd);
        ok = s.put(prefix.data(), prefix.size());
        const std::vector<std::uint8_t> zero(1u << 20, 0);
        for (std::uint64_t at = 0; ok && at < ram_size; at += 1u << 20) {
            const auto len = static_cast<std::uint32_t>(std::min<std::uint64_t>(1u << 20, ram_size - at));
            const std::uint8_t* p = nv ? nv->ram_map(static_cast<std::uint32_t>(at), len) : c.ram.data() + at;
            ok = s.put(p ? p : zero.data(), len);   // an unmapped range reads as zeros
        }
        ok = s.finish() && ok;
        written = s.written();
    }
    ok = std::fclose(f) == 0 && ok;
    if (!ok) {
        *err = "write failed (" + path + ")";
        std::remove(path.c_str());
        return false;
    }
    *bytes = written;
    return true;
}

}  // namespace ngb::pgraph
