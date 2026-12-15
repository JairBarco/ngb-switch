// SPDX-License-Identifier: GPL-3.0-or-later
#include "sched_stub.hpp"

#include "status.hpp"

namespace ngb::kshim {

NTSTATUS_ SchedStub::create_thread(const ThreadStart& s, uint32_t& id) {
    created.push_back(s);
    id = next_tid_++;
    priorities[id] = s.priority;
    suspend_counts[id] = s.suspended ? 1 : 0;
    return st::SUCCESS;
}

NTSTATUS_ SchedStub::suspend_thread(uint32_t t, uint32_t& prev) {
    auto it = suspend_counts.find(t);
    if (it == suspend_counts.end()) return st::INVALID_HANDLE;
    prev = it->second++;
    return st::SUCCESS;
}

NTSTATUS_ SchedStub::resume_thread(uint32_t t, uint32_t& prev) {
    auto it = suspend_counts.find(t);
    if (it == suspend_counts.end()) return st::INVALID_HANDLE;
    prev = it->second;
    if (it->second) --it->second;
    return st::SUCCESS;
}

int32_t SchedStub::set_priority(uint32_t t, int32_t p) {
    const int32_t old = priority(t);
    priorities[t] = p;
    return old;
}

int32_t SchedStub::priority(uint32_t t) const {
    auto it = priorities.find(t);
    return it == priorities.end() ? 0 : it->second;
}

NTSTATUS_ SchedStub::delay(int64_t interval, bool) {
    if (interval < 0) now += uint64_t(-interval);
    else if (uint64_t(interval) > now) now = uint64_t(interval);
    return st::SUCCESS;
}

bool SchedStub::set_timer(uint32_t timer, int64_t due, int32_t, uint32_t) {
    const bool was = timers.count(timer) != 0;
    timers[timer] = due < 0 ? int64_t(now) - due : due;
    return was;
}

NTSTATUS_ SchedStub::poll(IWaitTarget& t, const uint32_t* keys, uint32_t count, bool wait_all, bool& done) {
    done = true;
    if (wait_all) {
        for (uint32_t i = 0; i < count; ++i)
            if (!t.is_signalled(keys[i], tid)) { done = false; return st::TIMEOUT; }
        for (uint32_t i = 0; i < count; ++i) t.try_satisfy(keys[i], tid);
        return st::WAIT_0;
    }
    for (uint32_t i = 0; i < count; ++i)
        if (t.try_satisfy(keys[i], tid)) return st::WAIT_0 + i;
    done = false;
    return st::TIMEOUT;
}

NTSTATUS_ SchedStub::wait(IWaitTarget& t, const uint32_t* keys, uint32_t count, bool wait_all, bool,
                          const int64_t* timeout) {
    bool done = false;
    NTSTATUS_ r = poll(t, keys, count, wait_all, done);
    if (done) return r;
    if (timeout) {
        if (*timeout != 0) delay(*timeout, false);  // the stub has no other thread: time simply passes
        r = poll(t, keys, count, wait_all, done);
        return done ? r : st::TIMEOUT;
    }
    if (on_block) {
        on_block();
        r = poll(t, keys, count, wait_all, done);
        if (done) return r;
    }
    ++deadlocks;
    return st::INTERNAL_ERROR;  // a single-threaded stub cannot block forever; the shim reports this loudly
}

}  // namespace ngb::kshim
