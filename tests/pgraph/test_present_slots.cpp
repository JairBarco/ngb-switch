// SPDX-License-Identifier: GPL-3.0-or-later
// PresentSlots under two threads (src/switch/gfx_dk/dk_present_slots.hpp): a producer publishing frames and a presenter
// holding, "sampling" and releasing them. The invariant: a slot is never written while it is held. Run under TSan.
#include "../../src/switch/gfx_dk/dk_present_slots.hpp"

#include <atomic>
#include <cstdio>
#include <thread>

int main() {
    ngb::sw::PresentSlots ps;
    std::atomic<int> in_use[ngb::sw::PresentSlots::kSlots] = {};
    std::atomic<bool> stop{false}, bad{false};
    std::uint64_t published = 0;
    std::thread producer([&] {
        for (std::uint64_t seq = 1; seq <= 200000; ++seq) {
            const int i = ps.acquire();
            if (i < 0) {
                ps.count_drop();
                continue;
            }
            if (in_use[i].load() != 0) bad = true;   // writing a slot the presenter holds
            ps.publish(i, seq);
            ++published;
        }
        stop = true;
    });
    std::uint64_t shown = 0, last = 0;
    std::thread presenter([&] {
        int held = -1;
        while (!stop.load()) {
            std::uint64_t seq = 0;
            const int i = ps.take(last, &seq);
            if (i < 0) continue;
            in_use[i].fetch_add(1);
            if (held >= 0) {
                in_use[held].fetch_sub(1);
                ps.release(held);
            }
            held = i;
            last = seq;
            ++shown;
        }
        if (held >= 0) {
            in_use[held].fetch_sub(1);
            ps.release(held);
        }
    });
    producer.join();
    presenter.join();
    if (bad || published == 0 || shown == 0) {
        std::fprintf(stderr, "FAIL: present slots (bad %d, published %llu, shown %llu)\n", bad ? 1 : 0,
                     static_cast<unsigned long long>(published), static_cast<unsigned long long>(shown));
        return 1;
    }
    std::printf("present_slots: OK (published %llu, shown %llu, dropped %llu)\n", static_cast<unsigned long long>(published),
                static_cast<unsigned long long>(shown), static_cast<unsigned long long>(ps.drops()));
    return 0;
}
