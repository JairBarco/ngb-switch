// SPDX-License-Identifier: GPL-3.0-or-later
// Pure building blocks of the zpack read-ahead (ADR 0030 item (m), docs/architecture/IO_PREFETCH.md): the decoded-block
// cache, the per-handle sequential detector and the recorded-pattern prefetch list. No threads, no locks, no zstd: the
// owner (ZpackVfs) locks around them. Header-only so every build that lists the kshim sources needs no new file.
#pragma once
#include <cstdint>
#include <list>
#include <map>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace ngb::kshim::io {

// ---- decoded-block cache ------------------------------------------------------------------------------------------
// Two LRU tiers with their own byte budgets: `general` for streamed blocks and `hot` for the blocks of small files
// (a file whose original size is at most hot_file_max), so a long streaming read cannot push the small, often re-read
// files out. A block lives in exactly one tier; each tier evicts only its own least recent blocks. A block inserted by
// the prefetcher is flagged until its first use, so useful and wasted prefetches can be counted.
struct BlockKey {
    uint64_t file = 0;
    uint32_t block = 0;
    bool operator==(const BlockKey& o) const { return file == o.file && block == o.block; }
    bool operator<(const BlockKey& o) const { return file != o.file ? file < o.file : block < o.block; }
};
struct BlockKeyHash {
    size_t operator()(const BlockKey& k) const { return static_cast<size_t>((k.file * 0x9E3779B97F4A7C15ull) ^ k.block); }
};

struct CacheStats {
    uint64_t hits = 0, misses = 0, inserts = 0, evictions = 0;
    uint64_t prefetch_used = 0;    // prefetched blocks that a read later hit
    uint64_t prefetch_wasted = 0;  // prefetched blocks evicted before any read used them
    uint64_t bytes[2] = {0, 0};    // resident bytes per tier (general, hot)
};

class BlockCache {
public:
    BlockCache(size_t general_bytes, size_t hot_bytes) { budget_[0] = general_bytes; budget_[1] = hot_bytes; }
    void set_budget(size_t general_bytes, size_t hot_bytes) {
        budget_[0] = general_bytes;
        budget_[1] = hot_bytes;
        trim(0);
        trim(1);
    }
    size_t budget(int tier) const { return budget_[tier]; }

    // The block's bytes (and it becomes the most recent of its tier), or null. Counts a hit or a miss.
    const std::vector<uint8_t>* get(const BlockKey& k) {
        auto it = index_.find(k);
        if (it == index_.end()) {
            ++st_.misses;
            return nullptr;
        }
        Slot& s = *it->second;
        lru_[s.tier].splice(lru_[s.tier].begin(), lru_[s.tier], it->second);
        ++st_.hits;
        if (s.prefetched) s.prefetched = false, ++st_.prefetch_used;
        return &s.data;
    }
    bool contains(const BlockKey& k) const { return index_.count(k) != 0; }

    // Inserts (or replaces) a block, then evicts the tier's least recent blocks down to its budget. A block larger
    // than its tier's whole budget is not kept.
    void put(const BlockKey& k, std::vector<uint8_t>&& data, bool hot, bool prefetched) {
        erase(k);
        const int t = hot ? 1 : 0;
        if (data.size() > budget_[t]) return;
        lru_[t].push_front(Slot{k, std::move(data), t, prefetched});
        index_[k] = lru_[t].begin();
        st_.bytes[t] += lru_[t].front().data.size();
        ++st_.inserts;
        trim(t);
    }
    void erase(const BlockKey& k) {
        auto it = index_.find(k);
        if (it == index_.end()) return;
        const int t = it->second->tier;
        st_.bytes[t] -= it->second->data.size();
        lru_[t].erase(it->second);
        index_.erase(it);
    }
    // Drops every block of `file` (a container replaced on disk).
    void erase_file(uint64_t file) {
        for (int t = 0; t < 2; ++t)
            for (auto it = lru_[t].begin(); it != lru_[t].end();) {
                if (it->key.file != file) { ++it; continue; }
                st_.bytes[t] -= it->data.size();
                index_.erase(it->key);
                it = lru_[t].erase(it);
            }
    }
    size_t blocks() const { return index_.size(); }
    size_t blocks(int tier) const { return lru_[tier].size(); }
    const CacheStats& stats() const { return st_; }
    // Least recent first, for tests and diagnostics.
    std::vector<BlockKey> order(int tier) const {
        std::vector<BlockKey> v;
        for (auto it = lru_[tier].rbegin(); it != lru_[tier].rend(); ++it) v.push_back(it->key);
        return v;
    }

private:
    struct Slot {
        BlockKey key;
        std::vector<uint8_t> data;
        int tier;
        bool prefetched;
    };
    void trim(int t) {
        while (st_.bytes[t] > budget_[t] && !lru_[t].empty()) {
            Slot& s = lru_[t].back();
            st_.bytes[t] -= s.data.size();
            ++st_.evictions;
            if (s.prefetched) ++st_.prefetch_wasted;
            index_.erase(s.key);
            lru_[t].pop_back();
        }
    }
    size_t budget_[2];
    std::list<Slot> lru_[2];  // front = most recent
    std::unordered_map<BlockKey, std::list<Slot>::iterator, BlockKeyHash> index_;
    CacheStats st_;
};

// ---- sequential detector (one per open handle) ---------------------------------------------------------------------
// States: Idle (no history) -> Candidate (one read seen) -> Streaming (a read started where the last one ended, or a
// short forward skip of at most one block). Streaming asks for a read-ahead window that starts at `base` blocks and
// doubles with every further sequential read up to `max`; a read that starts inside the last one and runs past it
// keeps the window. A backward or far seek drops to Candidate (window 0).
// A first read at offset 0 that covers at least one whole block is treated as the start of a stream (window `base`):
// loading a file from its start is the common case on a load screen.
class SeqDetector {
public:
    enum class State : uint8_t { Idle, Candidate, Streaming };
    SeqDetector(uint32_t base = 4, uint32_t max = 16) : base_(base), max_(max < base ? base : max) {}

    // Feeds one read; returns how many blocks after the read's last block to have ready (0 = none).
    uint32_t on_read(uint64_t off, uint32_t len, uint32_t block_size) {
        const uint64_t end = off + len;
        uint32_t want = 0;
        if (state_ == State::Idle) {
            state_ = State::Candidate;
            if (off == 0 && len >= block_size) {
                state_ = State::Streaming;
                window_ = base_;
                want = window_;
            }
        } else if (off >= next_ && off - next_ <= block_size) {
            if (state_ == State::Streaming) {
                window_ = window_ * 2 > max_ ? max_ : window_ * 2;
            } else {
                state_ = State::Streaming;
                window_ = base_;
            }
            want = window_;
        } else if (off > prev_ && off < next_ && state_ == State::Streaming) {
            want = window_;  // a read overlapping the tail of the last one (records that straddle): keep, do not grow
        } else {
            state_ = State::Candidate;
            window_ = 0;
        }
        prev_ = off;
        next_ = end;
        return want;
    }
    State state() const { return state_; }
    uint32_t window() const { return window_; }

private:
    uint32_t base_, max_;
    State state_ = State::Idle;
    uint64_t prev_ = 0, next_ = 0;  // start and end of the last read
    uint32_t window_ = 0;
};

// ---- recorded-pattern prefetch list ---------------------------------------------------------------------------------
// The first-touch order of (file, block) pairs from the user's own scripted run, made by `tools/ngb io-prefetch-list`
// from a local trace and kept next to the game files on the SD card (game-derived: never shipped, never committed).
// Text format, one pair per line: "<path relative to the game folder>\t<block index>"; '#' starts a comment line.
// While the guest reads, the list follows it: a demand read of a pair at list position i moves the cursor to i and
// asks for the next `lookahead` pairs. A pair that is not in the list asks for nothing; one listed several times
// matches the first occurrence at or after the cursor (else the first one).
class PatternList {
public:
    struct Item {
        std::string path;
        uint32_t block;
    };
    // Parses `text`; returns the number of pairs, or -1 (and `err`) on a malformed line.
    long load(const std::string& text, std::string* err = nullptr) {
        items_.clear();
        where_.clear();
        cursor_ = 0;
        size_t i = 0, line = 0;
        while (i < text.size()) {
            size_t j = text.find('\n', i);
            if (j == std::string::npos) j = text.size();
            std::string l = text.substr(i, j - i);
            i = j + 1;
            ++line;
            if (!l.empty() && l.back() == '\r') l.pop_back();
            if (l.empty() || l[0] == '#') continue;
            const size_t tab = l.rfind('\t');
            if (tab == std::string::npos || tab == 0 || tab + 1 >= l.size()) {
                if (err) *err = "line " + std::to_string(line) + ": expected <path><TAB><block>";
                return -1;
            }
            uint64_t b = 0;
            for (size_t k = tab + 1; k < l.size(); ++k) {
                if (l[k] < '0' || l[k] > '9' || b > 0xFFFFFFFFull) {
                    if (err) *err = "line " + std::to_string(line) + ": bad block index";
                    return -1;
                }
                b = b * 10 + static_cast<uint64_t>(l[k] - '0');
            }
            if (b > 0xFFFFFFFFull) {
                if (err) *err = "line " + std::to_string(line) + ": bad block index";
                return -1;
            }
            where_[{l.substr(0, tab), static_cast<uint32_t>(b)}].push_back(items_.size());
            items_.push_back(Item{l.substr(0, tab), static_cast<uint32_t>(b)});
        }
        return static_cast<long>(items_.size());
    }
    size_t size() const { return items_.size(); }
    size_t cursor() const { return cursor_; }

    // A demand read of (path, block); appends up to `lookahead` following pairs to `out`. False if not listed.
    bool on_demand(const std::string& path, uint32_t block, size_t lookahead, std::vector<Item>& out) {
        auto it = where_.find({path, block});
        if (it == where_.end()) return false;
        size_t at = it->second.front();
        for (size_t p : it->second)
            if (p >= cursor_) { at = p; break; }
        cursor_ = at;
        for (size_t k = at + 1; k < items_.size() && k <= at + lookahead; ++k) out.push_back(items_[k]);
        return true;
    }

private:
    std::vector<Item> items_;
    std::map<std::pair<std::string, uint32_t>, std::vector<size_t>> where_;
    size_t cursor_ = 0;
};

}  // namespace ngb::kshim::io
