// SPDX-License-Identifier: GPL-3.0-or-later
// Ping-pong present images shared by the render thread (DkNvRenderer::snapshot_frame writes one) and the presenter thread
// (the deko3d compositor samples one): which image the next snapshot may write. A slot the presenter holds, from take()
// until release() after its GPU work that sampled the slot completed, is never written; when every slot is held the
// snapshot is dropped (the presenter shows the frame it has). A published frame nobody took yet may be replaced by a newer
// one. Thread-safe. Host-tested (tests/pgraph/test_dksh_info.cpp).
#pragma once
#include <cstdint>
#include <mutex>

namespace ngb::sw {

class PresentSlots {
public:
    static constexpr int kSlots = 3;

    // Render thread: the slot to write next, or -1 (all held: drop this frame). The slot stays out of the presenter's
    // reach until publish().
    int acquire() {
        std::lock_guard<std::mutex> g(mu_);
        int pick = -1;
        for (int i = 0; i < kSlots; ++i) {
            if (st_[i].state == State::Free) return claim(i);
            if (st_[i].state == State::Ready && (pick < 0 || st_[i].seq < st_[pick].seq)) pick = i;
        }
        return pick >= 0 ? claim(pick) : -1;
    }
    // Render thread: the slot now holds frame `seq` (its GPU copy is ordered by the fence the handle carries).
    void publish(int i, std::uint64_t seq) {
        std::lock_guard<std::mutex> g(mu_);
        st_[i].state = State::Ready;
        st_[i].seq = seq;
    }
    // Presenter thread: the newest published frame, held until release(); -1 when there is none newer than `after`.
    int take(std::uint64_t after, std::uint64_t* seq) {
        std::lock_guard<std::mutex> g(mu_);
        int best = -1;
        for (int i = 0; i < kSlots; ++i)
            if (st_[i].state == State::Ready && st_[i].seq > after && (best < 0 || st_[i].seq > st_[best].seq)) best = i;
        if (best >= 0) {
            st_[best].state = State::Held;
            if (seq) *seq = st_[best].seq;
        }
        return best;
    }
    // Presenter thread: holds the slot a frame handle names (slot i, frame seq) for sampling; false when the slot has
    // been given to a newer frame since (the handle is stale: the presenter keeps what it shows).
    bool hold(int i, std::uint64_t seq) {
        std::lock_guard<std::mutex> g(mu_);
        if (i < 0 || i >= kSlots || st_[i].state != State::Ready || st_[i].seq != seq) return false;
        st_[i].state = State::Held;
        return true;
    }
    // Presenter thread: its GPU work that sampled slot i completed; the slot may be written again.
    void release(int i) {
        std::lock_guard<std::mutex> g(mu_);
        st_[i].state = State::Free;
    }
    // Stop: every slot free again (the consumer is gone or recreating; called after its GPU work drained).
    void reset() {
        std::lock_guard<std::mutex> g(mu_);
        for (Slot& s : st_) s = Slot{};
    }
    std::uint64_t drops() const {
        std::lock_guard<std::mutex> g(mu_);
        return drops_;
    }
    void count_drop() {
        std::lock_guard<std::mutex> g(mu_);
        ++drops_;
    }

private:
    enum class State : std::uint8_t { Free, Writing, Ready, Held };
    struct Slot {
        State state = State::Free;
        std::uint64_t seq = 0;
    };
    int claim(int i) {
        st_[i].state = State::Writing;
        return i;
    }
    mutable std::mutex mu_;
    Slot st_[kSlots];
    std::uint64_t drops_ = 0;
};

}  // namespace ngb::sw
