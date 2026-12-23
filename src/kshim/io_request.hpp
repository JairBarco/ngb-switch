// SPDX-License-Identifier: GPL-3.0-or-later
// RC12 5.2: end-to-end request states for scene prefetch (NGB_IO_SCENE), so "prefetched" means usable, not merely read.
// One table of requests keyed by block (io::BlockKey), each in exactly one state:
//
//   Queued -> Reading -> Decoding -> CpuReady -> Uploading -> GpuReady        (any state before a ready one -> Failed)
//
// The I/O side (ZpackVfs and its worker) drives Queued..CpuReady; a consumer that uploads (the renderer, 5.3) drives
// Uploading/GpuReady with the same calls. Rules:
// - Coalescing: a submit of a key that is already known never creates a second request. A higher class upgrades it
//   (demand outranks audio streaming outranks speculative), and a queued request moves to its new class's queue.
// - Priority: next() hands out queued requests demand first, then audio, then speculative; FIFO within a class.
// - Bounds: at most max_queued requests wait. A speculative submit is refused when the queue is full or the
//   speculative bytes not yet CPU-ready exceed spec_budget_bytes (backpressure: the caller simply does not prefetch).
//   A demand or audio submit is never refused: with a full queue it pushes out the newest queued speculative one, or,
//   with none left, goes over the bound (counted as overflow: demand is bounded by the readers waiting for it).
// - A demand reader that finds its key Reading/Decoding waits for CpuReady or Failed (wait_ready). Failed is never
//   ready: the reader then reads the block itself (the missed-prefetch path is the normal read, never a fake success).
// - Eviction is deferred while a consumer holds a pin: evict() of a pinned request only marks it, and the last unpin
//   removes it (and reports it through on_evict), so no buffer is freed under a reader or a GPU copy.
// - scene_changed(): every queued speculative request is dropped (the old scene's prefetch); requests already being
//   read or decoded finish normally.
// Thread-safe (one mutex, never held by the caller during I/O or decode). The trace hook, when set, receives every
// state change with the host time (lane T's event trace wires it to IO spans); it runs under the lock: keep it short.
#pragma once
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <unordered_map>

#include "io_prefetch.hpp"

namespace ngb::kshim::io {

enum class ReqState : uint8_t { Queued, Reading, Decoding, CpuReady, Uploading, GpuReady, Failed };
enum class ReqClass : uint8_t { Demand = 0, Audio = 1, Speculative = 2 };
constexpr int kReqClasses = 3;
constexpr int kReqStates = 7;

inline const char* to_string(ReqState s) {
    static const char* const n[kReqStates] = {"queued", "reading", "decoding", "cpu-ready", "uploading", "gpu-ready", "failed"};
    return n[static_cast<int>(s)];
}

struct ReqTableConfig {
    size_t max_queued = 256;                  // requests waiting for next() (all classes)
    uint64_t spec_budget_bytes = 8ull << 20;  // speculative bytes queued or in progress (not yet CPU-ready)
};

struct ReqStats {
    uint64_t submitted = 0, coalesced = 0, upgraded = 0;
    uint64_t refused = 0;           // speculative submits refused (queue full or budget)
    uint64_t displaced = 0;         // queued speculative requests pushed out by a demand/audio submit
    uint64_t scene_dropped = 0;     // queued speculative requests dropped by scene_changed()
    uint64_t failed = 0, bad_transitions = 0;
    uint64_t evicted = 0, evict_deferred = 0;
    uint64_t ready_waits = 0, ready_wait_ns = 0;
    uint64_t overflow = 0;          // demand/audio submits queued over max_queued (no speculative one to push out)
    uint64_t max_queued_seen = 0, max_spec_queued_seen = 0;
    uint64_t in_state[kReqStates] = {};       // requests in each state now
};

class RequestTable {
public:
    struct Submit {
        bool accepted = false;   // false: refused (speculative backpressure)
        bool coalesced = false;  // the key was already known
        ReqState state = ReqState::Queued;
    };
    using TraceFn = std::function<void(const BlockKey&, ReqState from, ReqState to, ReqClass cls, int64_t host_ns)>;
    using EvictFn = std::function<void(const BlockKey&)>;

    explicit RequestTable(const ReqTableConfig& c = ReqTableConfig()) : cfg_(c) {}

    void set_trace(TraceFn f) {
        std::lock_guard<std::mutex> g(mu_);
        trace_ = std::move(f);
    }
    void set_on_evict(EvictFn f) {
        std::lock_guard<std::mutex> g(mu_);
        on_evict_ = std::move(f);
    }

    Submit submit(const BlockKey& k, ReqClass cls, uint32_t bytes) {
        std::lock_guard<std::mutex> g(mu_);
        ++st_.submitted;
        auto it = reqs_.find(k);
        if (it != reqs_.end()) {
            Req& r = it->second;
            ++st_.coalesced;
            if (r.state == ReqState::Failed) {  // a new submit retries once from the start (a later read may succeed)
                set_state(k, r, ReqState::Queued);
                r.cls = cls;
                if (!admit(k, r)) return {false, true, ReqState::Queued};   // refused: r is gone
                return {true, true, ReqState::Queued};
            }
            if (cls < r.cls) {
                ++st_.upgraded;
                if (r.cls == ReqClass::Speculative && !cpu_ready(r.state)) spec_bytes_ -= r.bytes;
                if (r.state == ReqState::Queued) {
                    erase_from(queue_[static_cast<int>(r.cls)], k);
                    queue_[static_cast<int>(cls)].push_back(k);
                }
                r.cls = cls;
            }
            return {true, true, r.state};
        }
        Req r;
        r.cls = cls;
        r.bytes = bytes;
        r.state = ReqState::Queued;
        auto ins = reqs_.emplace(k, r).first;
        ++st_.in_state[static_cast<int>(ReqState::Queued)];
        emit(k, ReqState::Queued, ReqState::Queued, cls);
        if (!admit(k, ins->second)) return {false, false, ReqState::Queued};
        return {true, false, ReqState::Queued};
    }

    // The next queued request in priority order, moved to Reading; false when nothing waits.
    bool next(BlockKey& out, ReqClass* cls = nullptr) {
        std::lock_guard<std::mutex> g(mu_);
        for (auto& q : queue_) {
            if (q.empty()) continue;
            out = q.front();
            q.pop_front();
            Req& r = reqs_.at(out);
            if (cls) *cls = r.cls;
            set_state(out, r, ReqState::Reading);
            return true;
        }
        return false;
    }

    // Moves `k` forward. Allowed: Reading->Decoding, Reading/Decoding->CpuReady (a raw block skips decoding),
    // CpuReady->Uploading, Uploading->GpuReady, Queued->Reading (a reader took it over), and anything not ready ->
    // Failed. Anything else is refused and counted. False also for an unknown key.
    bool advance(const BlockKey& k, ReqState to) {
        std::lock_guard<std::mutex> g(mu_);
        auto it = reqs_.find(k);
        if (it == reqs_.end()) return false;
        Req& r = it->second;
        if (!allowed(r.state, to)) {
            ++st_.bad_transitions;
            return false;
        }
        if (r.state == ReqState::Queued) erase_from(queue_[static_cast<int>(r.cls)], k);
        if (to == ReqState::Failed) ++st_.failed;
        if (r.cls == ReqClass::Speculative && !cpu_ready(r.state) && (cpu_ready(to) || to == ReqState::Failed))
            spec_bytes_ -= r.bytes;
        set_state(k, r, to);
        if (to == ReqState::Failed || cpu_ready(to)) cv_.notify_all();
        return true;
    }

    // A demand reader: waits until `k` is CPU-ready (or further) or failed, at most `timeout`. Returns the state then
    // (Queued for an unknown key: nothing to wait for; read it yourself).
    ReqState wait_ready(const BlockKey& k, std::chrono::nanoseconds timeout) {
        std::unique_lock<std::mutex> g(mu_);
        auto state = [&]() -> ReqState {
            auto it = reqs_.find(k);
            return it == reqs_.end() ? ReqState::Queued : it->second.state;
        };
        const ReqState s0 = state();
        if (s0 != ReqState::Reading && s0 != ReqState::Decoding) return s0;
        const auto t0 = std::chrono::steady_clock::now();
        ++st_.ready_waits;
        cv_.wait_for(g, timeout, [&] {
            const ReqState s = state();
            return s != ReqState::Reading && s != ReqState::Decoding;
        });
        st_.ready_wait_ns += static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
        return state();
    }

    // Consumers (a reader copying the block, an upload in flight) pin the request; eviction waits for the last unpin.
    bool pin(const BlockKey& k) {
        std::lock_guard<std::mutex> g(mu_);
        auto it = reqs_.find(k);
        if (it == reqs_.end()) return false;
        ++it->second.pins;
        return true;
    }
    void unpin(const BlockKey& k) {
        EvictFn cb;
        {
            std::lock_guard<std::mutex> g(mu_);
            auto it = reqs_.find(k);
            if (it == reqs_.end() || it->second.pins == 0) return;
            if (--it->second.pins == 0 && it->second.evict_pending) {
                remove(it);
                cb = on_evict_;
            }
        }
        if (cb) cb(k);
    }
    // True when removed now; false when unknown or deferred until the last unpin.
    bool evict(const BlockKey& k) {
        EvictFn cb;
        {
            std::lock_guard<std::mutex> g(mu_);
            auto it = reqs_.find(k);
            if (it == reqs_.end()) return false;
            if (it->second.pins) {
                if (!it->second.evict_pending) ++st_.evict_deferred;
                it->second.evict_pending = true;
                return false;
            }
            remove(it);
            cb = on_evict_;
        }
        if (cb) cb(k);
        return true;
    }

    // A scene change: drops every queued speculative request.
    size_t scene_changed() {
        std::lock_guard<std::mutex> g(mu_);
        auto& q = queue_[static_cast<int>(ReqClass::Speculative)];
        const size_t n = q.size();
        while (!q.empty()) {
            const BlockKey k = q.front();
            q.pop_front();
            auto it = reqs_.find(k);
            if (it == reqs_.end()) continue;
            spec_bytes_ -= it->second.bytes;
            erase_req(it);
        }
        st_.scene_dropped += n;
        return n;
    }

    bool find(const BlockKey& k, ReqState& s, ReqClass* cls = nullptr) const {
        std::lock_guard<std::mutex> g(mu_);
        auto it = reqs_.find(k);
        if (it == reqs_.end()) return false;
        s = it->second.state;
        if (cls) *cls = it->second.cls;
        return true;
    }
    size_t queued() const {
        std::lock_guard<std::mutex> g(mu_);
        return queue_[0].size() + queue_[1].size() + queue_[2].size();
    }
    uint64_t spec_bytes() const {
        std::lock_guard<std::mutex> g(mu_);
        return spec_bytes_;
    }
    ReqStats stats() const {
        std::lock_guard<std::mutex> g(mu_);
        return st_;
    }

private:
    struct Req {
        ReqClass cls = ReqClass::Speculative;
        ReqState state = ReqState::Queued;
        uint32_t bytes = 0;
        uint32_t pins = 0;
        bool evict_pending = false;
    };

    static bool cpu_ready(ReqState s) {
        return s == ReqState::CpuReady || s == ReqState::Uploading || s == ReqState::GpuReady;
    }
    static bool allowed(ReqState from, ReqState to) {
        if (to == ReqState::Failed) return !cpu_ready(from) && from != ReqState::Failed;
        switch (from) {
            case ReqState::Queued: return to == ReqState::Reading;
            case ReqState::Reading: return to == ReqState::Decoding || to == ReqState::CpuReady;
            case ReqState::Decoding: return to == ReqState::CpuReady;
            case ReqState::CpuReady: return to == ReqState::Uploading;
            case ReqState::Uploading: return to == ReqState::GpuReady;
            default: return false;
        }
    }
    static void erase_from(std::deque<BlockKey>& q, const BlockKey& k) {
        for (auto it = q.begin(); it != q.end(); ++it)
            if (*it == k) {
                q.erase(it);
                return;
            }
    }
    // Puts a Queued request in its class queue within the bounds. False (and the request is gone) when refused.
    bool admit(const BlockKey& k, Req& r) {
        const size_t total = queue_[0].size() + queue_[1].size() + queue_[2].size();
        if (r.cls == ReqClass::Speculative) {
            if (total >= cfg_.max_queued || spec_bytes_ + r.bytes > cfg_.spec_budget_bytes) {
                ++st_.refused;
                erase_req(reqs_.find(k));
                return false;
            }
            spec_bytes_ += r.bytes;
        } else if (total >= cfg_.max_queued) {
            auto& sq = queue_[static_cast<int>(ReqClass::Speculative)];
            if (!sq.empty()) {  // the newest speculative request makes room
                const BlockKey victim = sq.back();
                sq.pop_back();
                auto vit = reqs_.find(victim);
                if (vit != reqs_.end()) {
                    spec_bytes_ -= vit->second.bytes;
                    erase_req(vit);
                }
                ++st_.displaced;
            } else {
                ++st_.overflow;
            }
        }
        queue_[static_cast<int>(r.cls)].push_back(k);
        const uint64_t q = queue_[0].size() + queue_[1].size() + queue_[2].size();
        if (q > st_.max_queued_seen) st_.max_queued_seen = q;
        const uint64_t sq = queue_[static_cast<int>(ReqClass::Speculative)].size();
        if (sq > st_.max_spec_queued_seen) st_.max_spec_queued_seen = sq;
        return true;
    }
    void set_state(const BlockKey& k, Req& r, ReqState to) {
        --st_.in_state[static_cast<int>(r.state)];
        ++st_.in_state[static_cast<int>(to)];
        const ReqState from = r.state;
        r.state = to;
        emit(k, from, to, r.cls);
    }
    void emit(const BlockKey& k, ReqState from, ReqState to, ReqClass cls) {
        if (trace_)
            trace_(k, from, to, cls,
                   std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
    }
    template <typename It>
    void erase_req(It it) {
        if (it == reqs_.end()) return;
        --st_.in_state[static_cast<int>(it->second.state)];
        reqs_.erase(it);
    }
    template <typename It>
    void remove(It it) {
        if (it->second.state == ReqState::Queued) erase_from(queue_[static_cast<int>(it->second.cls)], it->first);
        if (it->second.cls == ReqClass::Speculative && !cpu_ready(it->second.state) && it->second.state != ReqState::Failed)
            spec_bytes_ -= it->second.bytes;
        ++st_.evicted;
        erase_req(it);
    }

    ReqTableConfig cfg_;
    mutable std::mutex mu_;
    std::condition_variable cv_;
    std::unordered_map<BlockKey, Req, BlockKeyHash> reqs_;
    std::deque<BlockKey> queue_[kReqClasses];
    uint64_t spec_bytes_ = 0;
    ReqStats st_;
    TraceFn trace_;
    EvictFn on_evict_;
};

}  // namespace ngb::kshim::io
