// SPDX-License-Identifier: GPL-3.0-or-later
#define NGB_TEST_NAME "platform_thread_cores"
#include "check.hpp"

#include "../../src/platform/thread_cores.hpp"

using namespace ngb::platform;

TEST(default_layout_is_three_distinct_cores) {
    CoreRequest r;
    CHECK(parse_core_spec(NGB_CORES_DEFAULT, &r));
    CorePlan p = plan_cores(0x7, r);   // application mode: cores 0-2
    CHECK(p.ideal(ThreadRole::Guest) == 0 && p.ideal(ThreadRole::Render) == 1 && p.ideal(ThreadRole::Presenter) == 2);
    CHECK(!p.relocated && !p.shared && p.pinned());
    CHECK(p.affinity(ThreadRole::Render) == 2);
}
TEST(core3_is_never_used_by_default) {
    CorePlan p = plan_cores(0x7, CoreRequest{});
    for (int i = 0; i < kThreadRoles; ++i) CHECK(p.core[i] != 3);
}
TEST(unavailable_core_moves_to_the_least_loaded) {
    CoreRequest r; r.core[2] = 3;                  // asks for the system core
    CorePlan p = plan_cores(0x7, r);
    CHECK(p.relocated && p.ideal(ThreadRole::Presenter) == 2 && !p.shared);
}
TEST(fewer_cores_than_roles_share) {
    CorePlan p = plan_cores(0x3, CoreRequest{});   // cores 0 and 1 only
    CHECK(p.relocated && p.shared);
    CHECK(p.ideal(ThreadRole::Guest) == 0 && p.ideal(ThreadRole::Render) == 1);
    CHECK(p.ideal(ThreadRole::Presenter) == 0);    // tie goes to the lowest id
}
TEST(empty_mask_or_off_does_not_pin) {
    CHECK(!plan_cores(0, CoreRequest{}).pinned());
    CoreRequest r;
    CHECK(parse_core_spec("off", &r));
    CorePlan p = plan_cores(0x7, r);
    CHECK(!p.pinned() && p.affinity(ThreadRole::Guest) == 0);
}
TEST(unpinned_role_stays_unpinned) {
    CoreRequest r;
    CHECK(parse_core_spec("0,-,2", &r));
    CorePlan p = plan_cores(0x7, r);
    CHECK(p.ideal(ThreadRole::Render) == -1 && p.ideal(ThreadRole::Guest) == 0 && p.ideal(ThreadRole::Presenter) == 2);
}
TEST(parse_rejects_garbage_and_keeps_output) {
    CoreRequest r; r.core[0] = 5;
    for (const char* bad : {"", "0,1", "0,1,2,3", "a,b,c", "0;1;2", "8,1,2", "0,1,2 ", "of"})
        CHECK(!parse_core_spec(bad, &r));
    CHECK(r.core[0] == 5);
    CHECK(!parse_core_spec(nullptr, &r));
}
TEST(fallback_avoids_core3_even_when_available) {
    CoreRequest r; r.core[1] = 5;                  // not in the mask
    CorePlan p = plan_cores(0xF, r);               // cores 0-3 available
    CHECK(p.relocated && p.ideal(ThreadRole::Render) != 3);
}
TEST(audio_thread_follows_the_presenter_core) {
    CorePlan p = plan_cores(0x7, CoreRequest{});
    CHECK(audio_core(p) == 2 && kAudioThreadPriority < 0x2C);   // higher priority = lower number on Horizon
    CoreRequest r;
    CHECK(parse_core_spec("0,1,-", &r));
    CHECK(audio_core(plan_cores(0x7, r)) == 0);                 // presenter unpinned: the guest's core
    CHECK(audio_core(plan_cores(0, CoreRequest{})) == -1);       // nothing pinned
    CHECK(io_core(p) == 2 && kIoThreadPriority > kAudioThreadPriority && kIoThreadPriority > 0x2C);  // below both
    CHECK(io_core(plan_cores(0x7, r)) == 0);
    CHECK(io_core(plan_cores(0, CoreRequest{})) == -1);
}
TEST(pusher_never_lands_on_the_guest_core) {
    // ASYNC-2: the async pusher and the render thread keep off the guest's core 0.
    CorePlan p = plan_cores(0x7, CoreRequest{});
    CHECK(pusher_core(p) == 1 && pusher_core(p) != p.ideal(ThreadRole::Guest));
    CHECK(non_guest_mask(p, 0x7) == 0x6);
    CoreRequest r;
    CHECK(parse_core_spec("0,0,2", &r));                        // render forced onto the guest's core
    CHECK(pusher_core(plan_cores(0x7, r)) == 2);                // the pusher goes to the presenter's instead
    CHECK(parse_core_spec("0,-,-", &r));
    CHECK(pusher_core(plan_cores(0x7, r)) == -1 && non_guest_mask(plan_cores(0x7, r), 0x7) == 0x6);
    CHECK(pusher_core(plan_cores(0x1, CoreRequest{})) == -1);   // one core: nowhere else to go
    CHECK(non_guest_mask(plan_cores(0x1, CoreRequest{}), 0x1) == 0);
    CHECK(pusher_core(plan_cores(0, CoreRequest{})) == -1);     // nothing pinned
}

TEST(record_thread_goes_to_the_presenter_core_never_the_guest_core) {
    // rc8 render split: the record thread on the presenter's core (2), below the presenter and audio.
    CorePlan p = plan_cores(0x7, CoreRequest{});
    CHECK(record_core(p) == 2 && record_core(p) != p.ideal(ThreadRole::Guest));
    CHECK(kRecordThreadPriority > 0x2C && kRecordThreadPriority > kAudioThreadPriority);
    CoreRequest r;
    CHECK(parse_core_spec("0,1,0", &r));                        // presenter forced onto the guest's core
    CHECK(record_core(plan_cores(0x7, r)) == 1);                // the render thread's core instead
    CHECK(parse_core_spec("0,-,-", &r));
    CHECK(record_core(plan_cores(0x7, r)) == -1);
    CHECK(record_core(plan_cores(0, CoreRequest{})) == -1);     // nothing pinned
}

TEST(split_needs_a_core_beside_the_guest_and_the_decode) {
    CHECK(split_has_own_core(plan_cores(0x7, CoreRequest{})));      // 3 cores: guest 0, decode 1, record 2
    CHECK(split_has_own_core(plan_cores(0, CoreRequest{})));        // nothing pinned: the OS places it
    CoreRequest r;
    CHECK(parse_core_spec("0,1,0", &r));                            // presenter on the guest's core: record would share
    CHECK(!split_has_own_core(plan_cores(0x7, r)));                 // the decode's core
    CHECK(!split_has_own_core(plan_cores(0x3, CoreRequest{})));     // only 2 cores
    for (std::uint64_t m = 1; m < 0x10; ++m) {                      // never the guest's core, whatever is free
        const CorePlan p = plan_cores(m, CoreRequest{});
        if (split_has_own_core(p) && p.ideal(ThreadRole::Guest) >= 0) CHECK(record_core(p) != p.ideal(ThreadRole::Guest));
    }
}
