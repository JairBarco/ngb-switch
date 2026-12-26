// SPDX-License-Identifier: GPL-3.0-or-later
// Per-scene open-sequence prefetch (RC13 load lane), opt-in: NGB_IO_OPEN_PREFETCH=1 and a learned list file
// (NGB_IO_OPEN_PREFETCH_LIST; NGB_IO_OPEN_PREFETCH_AHEAD paths per open; NGB_IO_PREFETCH is the zpack read-ahead). A level or
// scene load opens the same files in about the same order every time. Offline, learn() turns an IO trace (the host
// harness's NGB_HOST_IO_TRACE format) into short ordered sequences, cut where the trace pauses. At run time, on_open()
// finds the file just opened in a learned sequence and returns the next few paths of that sequence, which the caller
// warms on its IO worker (directory entry, archive header, first block) before the game asks for them.
//
// Contract:
// - Never blocks: on_open() takes its lock with try_lock and returns nothing when another thread holds it.
// - Bounded: at most kMaxEntries paths of at most kMaxPathLen bytes are loaded; each call returns at most `ahead` paths;
//   the "already suggested" memory is a fixed ring.
// - No list, or the switch off: every call returns nothing, and nothing is allocated after construction.
// - Game-independent code: the lists are local data derived from a game's own trace and never live in the repository.
//
// Paths are compared normalised (normalize_path): '\' becomes '/', ASCII letters are lowered, repeated '/' collapse,
// and a configured root prefix (e.g. the host game folder, or "d:/") is stripped, so the guest's "D:\Media\x.xpr" and
// a trace's "<root>/game/media/x.xpr" can meet as "media/x.xpr" when roots are set accordingly.
//
// List file (text, one item per line):
//   # ngb open-prefetch v1
//   seq                 starts a sequence
//   <normalised path>   the next open of the current sequence
#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace ngb::kshim {

class OpenPrefetch {
public:
    static constexpr std::size_t kMaxEntries = 16384;   // paths over all sequences
    static constexpr std::size_t kMaxPathLen = 255;
    static constexpr std::size_t kMaxAhead = 8;
    static constexpr std::size_t kRecent = 64;          // paths suggested lately, not suggested again

    struct Stats {
        std::uint64_t opens = 0;       // on_open calls while active
        std::uint64_t matched = 0;     // opens found in a sequence
        std::uint64_t suggested = 0;   // paths returned
        std::uint64_t contended = 0;   // calls that found the lock taken (returned nothing)
    };

    // `root`: a prefix stripped from every path (normalised) before matching; empty: none.
    explicit OpenPrefetch(std::string root = {}, std::size_t ahead = 4);

    // Replaces the learned list from a list file's text. False (and the list empty) on a bad header or nothing loaded.
    bool load_text(const std::string& text);
    // Reads `path` (a host file). False when missing or bad: the module stays a no-op.
    bool load_file(const std::string& path);
    // NGB_IO_OPEN_PREFETCH: set and not starting with '0' (the IO wiring reads the variable itself; same rule).
    static bool enabled_from_env();

    bool active() const { return active_.load(std::memory_order_acquire); }
    std::size_t entries() const { return entries_.size(); }
    std::size_t sequences() const { return seqs_; }

    // The game opened `path` at guest time `guest_ns` (only used to restart the "already suggested" memory after a long
    // pause, so a scene entered again gets its warm-up again). Returns up to `ahead` normalised paths to warm, in order,
    // never the opened one and never one suggested within the last kRecent suggestions. Thread-safe, non-blocking.
    std::vector<std::string> on_open(const std::string& path, std::uint64_t guest_ns);

    Stats stats() const;
    const std::string& root() const { return root_; }

    // Normalised form of `path` with `root` (already normalised) stripped when it is a prefix.
    static std::string normalize_path(const std::string& path, const std::string& root = {});

    // Offline: the list file text learned from an IO trace's text. Takes the "open" lines that succeeded (err "ok"),
    // in trace order, normalised against `root`, dropping paths that do not start with it (when root is set); starts a
    // new sequence where consecutive opens are more than `gap_ns` of guest time apart; inside a sequence keeps the first
    // open of each path only; drops sequences shorter than `min_len`. Bounded by kMaxEntries.
    static std::string learn(const std::string& trace_text, const std::string& root, std::uint64_t gap_ns = 2'000'000'000ull,
                             std::size_t min_len = 3);

private:
    struct Pos {
        std::uint32_t seq, at;
    };
    std::string root_;
    std::size_t ahead_;
    std::vector<std::string> entries_;                 // every sequence back to back
    std::vector<std::uint32_t> seq_end_;               // one past the last entry of each sequence
    std::unordered_map<std::string, std::vector<Pos>> index_;
    std::size_t seqs_ = 0;
    mutable std::mutex mu_;
    std::vector<std::string> recent_;                  // ring of kRecent
    std::size_t recent_at_ = 0;
    std::uint64_t last_ns_ = 0;
    Stats st_;
    std::atomic<bool> active_{false};
    std::atomic<std::uint64_t> contended_{0};
    bool was_recent(const std::string& p) const;
    void remember(const std::string& p);
};

}  // namespace ngb::kshim
