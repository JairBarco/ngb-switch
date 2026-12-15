// SPDX-License-Identifier: GPL-3.0-or-later
// C interface (ngb_sched.h): thin forwarding to the active Scheduler.
#include "ngb_sched.h"

#include <cstdio>
#include <cstdlib>

#include "scheduler.hpp"

using ngb::sched::Scheduler;

namespace {
inline Scheduler* S() { return Scheduler::active(); }
constexpr ngb_status kNoSched = NGB_STATUS_INVALID_STATE;
}  // namespace

extern "C" {

ngb_status ngb_sched_create_thread(ngb_sched_entry entry, void* arg, int priority, uint32_t stack_size, uint32_t flags,
                                   ngb_handle* out_thread) {
    return S() ? S()->create_thread(entry, arg, priority, stack_size, flags, out_thread) : kNoSched;
}
void ngb_sched_exit_thread(int32_t exit_status) {
    if (!S()) { std::fprintf(stderr, "ngb_sched_exit_thread: no scheduler\n"); std::abort(); }
    S()->exit_thread(exit_status);
}
ngb_handle ngb_sched_current_thread(void) { return S() ? S()->current_thread() : 0; }
int ngb_sched_get_priority(ngb_handle t) { return S() ? S()->get_priority(t) : -1; }
ngb_status ngb_sched_set_priority(ngb_handle t, int p, int* old) { return S() ? S()->set_priority(t, p, old) : kNoSched; }
ngb_status ngb_sched_set_base_priority(ngb_handle t, int p, int* old) {
    return S() ? S()->set_base_priority(t, p, old) : kNoSched;
}
ngb_status ngb_sched_suspend_thread(ngb_handle t, uint32_t* prev) { return S() ? S()->suspend_thread(t, prev) : kNoSched; }
ngb_status ngb_sched_resume_thread(ngb_handle t, uint32_t* prev) { return S() ? S()->resume_thread(t, prev) : kNoSched; }
ngb_status ngb_sched_alert_thread(ngb_handle t) { return S() ? S()->alert_thread(t) : kNoSched; }

int ngb_sched_priority_from_xapi(int inc) {
    if (inc >= 15) return 15;   // THREAD_PRIORITY_TIME_CRITICAL
    if (inc <= -15) return 1;   // THREAD_PRIORITY_IDLE
    int p = 8 + inc;
    return p < 1 ? 1 : (p > 15 ? 15 : p);
}

ngb_status ngb_sched_create_event(int notification, int initial, ngb_handle* out) {
    return S() ? S()->create_event(notification != 0, initial != 0, out) : kNoSched;
}
ngb_status ngb_sched_set_event(ngb_handle e, int inc, int32_t* prev) { return S() ? S()->set_event(e, inc, prev) : kNoSched; }
ngb_status ngb_sched_reset_event(ngb_handle e, int32_t* prev) { return S() ? S()->reset_event(e, prev) : kNoSched; }
ngb_status ngb_sched_pulse_event(ngb_handle e, int inc, int32_t* prev) {
    return S() ? S()->pulse_event(e, inc, prev) : kNoSched;
}
ngb_status ngb_sched_create_semaphore(int32_t initial, int32_t limit, ngb_handle* out) {
    return S() ? S()->create_semaphore(initial, limit, out) : kNoSched;
}
ngb_status ngb_sched_release_semaphore(ngb_handle s, int32_t count, int inc, int32_t* prev) {
    return S() ? S()->release_semaphore(s, count, inc, prev) : kNoSched;
}
ngb_status ngb_sched_create_mutant(int initial_owner, ngb_handle* out) {
    return S() ? S()->create_mutant(initial_owner != 0, out) : kNoSched;
}
ngb_status ngb_sched_release_mutant(ngb_handle m, int32_t* prev) { return S() ? S()->release_mutant(m, prev) : kNoSched; }
ngb_status ngb_sched_create_timer(int notification, ngb_handle* out) {
    return S() ? S()->create_timer(notification != 0, out) : kNoSched;
}
ngb_status ngb_sched_set_timer(ngb_handle t, int64_t due, int32_t period_ms, ngb_sched_dpc_fn dpc, void* ctx,
                               int* was_set) {
    return S() ? S()->set_timer(t, due, period_ms, dpc, ctx, was_set) : kNoSched;
}
ngb_status ngb_sched_cancel_timer(ngb_handle t, int* was_set) { return S() ? S()->cancel_timer(t, was_set) : kNoSched; }
ngb_status ngb_sched_close(ngb_handle h) { return S() ? S()->close(h) : kNoSched; }

ngb_status ngb_sched_wait(ngb_handle h, int alertable, const int64_t* timeout) {
    return S() ? S()->wait(h, alertable != 0, timeout) : kNoSched;
}
ngb_status ngb_sched_wait_multiple(const ngb_handle* hs, uint32_t n, int wait_all, int alertable,
                                   const int64_t* timeout) {
    return S() ? S()->wait_multiple(hs, n, wait_all != 0, alertable != 0, timeout) : kNoSched;
}
ngb_status ngb_sched_signal_and_wait(ngb_handle sig, ngb_handle w, int alertable, const int64_t* timeout) {
    return S() ? S()->signal_and_wait(sig, w, alertable != 0, timeout) : kNoSched;
}
ngb_status ngb_sched_delay(int alertable, int64_t interval) { return S() ? S()->delay(alertable != 0, interval) : kNoSched; }
ngb_status ngb_sched_yield(void) { return S() ? S()->yield() : kNoSched; }

void ngb_sched_cs_init(ngb_sched_critical_section* cs) {
    cs->lock_count = -1;
    cs->recursion_count = 0;
    cs->owner = 0;
    cs->event = 0;
}
void ngb_sched_cs_enter(ngb_sched_critical_section* cs) { if (S()) S()->cs_enter(cs); }
int ngb_sched_cs_try_enter(ngb_sched_critical_section* cs) { return S() && S()->cs_try_enter(cs) ? 1 : 0; }
void ngb_sched_cs_leave(ngb_sched_critical_section* cs) { if (S()) S()->cs_leave(cs); }
void ngb_sched_cs_delete(ngb_sched_critical_section* cs) { if (S()) S()->cs_delete(cs); }

ngb_status ngb_sched_queue_dpc(ngb_sched_dpc_fn fn, void* ctx) { return S() ? S()->queue_dpc(fn, ctx) : kNoSched; }
ngb_status ngb_sched_queue_apc(ngb_handle t, ngb_sched_apc_fn fn, void* ctx, void* a1, void* a2, int user_mode) {
    return S() ? S()->queue_apc(t, fn, ctx, a1, a2, user_mode != 0) : kNoSched;
}
ngb_status ngb_sched_connect_interrupt(uint32_t v, ngb_sched_isr_fn isr, void* ctx) {
    return S() ? S()->connect_interrupt(v, isr, ctx) : kNoSched;
}
void ngb_sched_raise_interrupt(uint32_t v) { if (Scheduler* s = S()) s->raise_interrupt(v); }

int64_t ngb_sched_interrupt_time(void) { return S() ? S()->now_ns() / 100 : 0; }
uint32_t ngb_sched_tick_count(void) { return S() ? static_cast<uint32_t>(S()->now_ns() / 1000000) : 0; }
static uint64_t scale(int64_t ns, uint64_t hz) {
    const uint64_t n = static_cast<uint64_t>(ns < 0 ? 0 : ns);
    return (n / 1000000000ull) * hz + ((n % 1000000000ull) * hz) / 1000000000ull;
}
uint64_t ngb_sched_rdtsc(void) { return S() ? scale(S()->now_ns(), NGB_XBOX_TSC_HZ) : 0; }
uint32_t ngb_sched_acpi_timer(void) {
    return S() ? static_cast<uint32_t>(scale(S()->now_ns(), NGB_XBOX_ACPI_HZ) & 0xFFFFFFu) : 0;
}

void ngb_sched_checkpoint_slow(void) {
    if (Scheduler* s = S()) s->checkpoint_slow();
    else ngb_sched_poll_budget = 1 << 30;
}
void ngb_sched_consume(int64_t ns) { if (Scheduler* s = S()) s->consume(ns); }

}  // extern "C"
