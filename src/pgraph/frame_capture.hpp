// SPDX-License-Identifier: GPL-3.0-or-later
// Device side of a frame capture (src/gfx/nv_capture.hpp, RENDERER.md 16.4): Settings > Lab "Capture next frame" on
// the console, NGB_PGRAPH_CAPTURE_FLIP / NGB_PGRAPH_CAPTURE_OUT on the harness. Off until armed: while idle the render
// thread pays one relaxed load per batch and nothing else, so frames and audio are unchanged.
//
// arm() (any thread) -> at the next flip the render thread decodes, Kelvin's state is taken (Kelvin::capture_state)
// -> every method of the next frame is recorded -> at that frame's flip RAMIN and guest RAM are read and the file is
// written, streaming the RAM (no copy of it is held), through zstd when the path ends in ".zst" and libzstd is linked.
// The render thread stops for the write (about a second on the console); the game hitches once.
// The file holds game data: it stays where it is written (the SD card, the developer's machine). Never publish it.
#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

#include "../gfx/kelvin.hpp"
#include "../gfx/nv_capture.hpp"
#include "pgraph_tap.hpp"

namespace ngb::dev { class Nv2a; }

namespace ngb::pgraph {

class FrameCapture {
public:
    using Item = PgraphTap::Consumer::Item;

    // Captures the frame after the next flip into `path`. `meta` goes into the file (build, settings; no paths, no
    // keys). false: a capture is already pending (the earlier one goes on).
    bool arm(const std::string& path, const std::string& meta);
    bool idle() const { return state_.load(std::memory_order_acquire) == kIdle; }

    // Render thread: around every batch (or single method) Kelvin takes, `before` ahead of it and `after` behind it.
    void before(const Item* it, std::size_t n) {
        if (state_.load(std::memory_order_relaxed) == kRecording) record(it, n);
    }
    void after(const Item* it, std::size_t n, const gfx::Kelvin& k, dev::Nv2a* nv) {
        if (n && state_.load(std::memory_order_relaxed) != kIdle && is_flip(it[n - 1])) at_flip(k, nv);
    }
    // Render thread: the frame being decoded is the captured one (its flip will end the capture).
    bool recording() const { return state_.load(std::memory_order_relaxed) == kRecording; }

    // Captures finished (written or failed), and the last one's result line: "path=<path> bytes=<n> methods=<n>" or
    // "fail=<reason>". Any thread.
    std::uint64_t finished() const { return finished_.load(std::memory_order_acquire); }
    std::string result() const;

    // Writes `c` to `path`: with `nv`, RAMIN is read into c.ramin and the RAM streams from the guest; without, c.ramin
    // and c.ram are written as they are. Exposed for tests.
    static bool write_file(const std::string& path, gfx::NvCapture& c, dev::Nv2a* nv, std::uint64_t* bytes,
                           std::string* err);

private:
    enum : int { kIdle, kArmed, kRecording };
    static bool is_flip(const Item& m) { return m.cls == 0x97 && m.method == 0x012C; }   // FLIP_INCREMENT_WRITE
    void record(const Item* it, std::size_t n);
    void at_flip(const gfx::Kelvin& k, dev::Nv2a* nv);

    std::atomic<int> state_{kIdle};
    std::atomic<std::uint64_t> finished_{0};
    mutable std::mutex mu_;   // path_, meta_, result_
    std::string path_, meta_, result_;
    gfx::NvCapture cap_;      // render thread only while armed or recording
};

}  // namespace ngb::pgraph
