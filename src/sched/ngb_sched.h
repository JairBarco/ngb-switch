/* SPDX-License-Identifier: GPL-3.0-or-later
 * ngb_sched.h: the C interface the recompiled game's kernel shim calls (ADR 0014, docs/architecture/SCHEDULER.md).
 *
 * One virtual CPU, strict priority, Xbox/NT-style wait objects. All calls except ngb_sched_raise_interrupt() must be
 * made from guest threads (fibers) or from ISR/DPC callbacks of the active scheduler; none is thread safe on purpose,
 * because only one guest thread ever runs at a time.
 *
 * Units follow the Xbox kernel: timeouts and intervals are in 100 ns units, negative = relative, positive = absolute
 * interrupt time (100 ns since the scheduler started), NULL timeout = infinite. Status values are NTSTATUS codes.
 */
#ifndef NGB_SCHED_H
#define NGB_SCHED_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef uint32_t ngb_handle; /* 0 is never a valid handle */
typedef int32_t ngb_status;

/* NTSTATUS values used by the Xbox kernel (same numbers as Windows NT). */
#define NGB_STATUS_SUCCESS                  ((ngb_status)0x00000000)
#define NGB_STATUS_WAIT_0                   ((ngb_status)0x00000000)
#define NGB_STATUS_ABANDONED_WAIT_0         ((ngb_status)0x00000080)
#define NGB_STATUS_USER_APC                 ((ngb_status)0x000000C0)
#define NGB_STATUS_ALERTED                  ((ngb_status)0x00000101)
#define NGB_STATUS_TIMEOUT                  ((ngb_status)0x00000102)
#define NGB_STATUS_INVALID_HANDLE           ((ngb_status)0xC0000008)
#define NGB_STATUS_INVALID_PARAMETER        ((ngb_status)0xC000000D)
#define NGB_STATUS_NO_MEMORY                ((ngb_status)0xC0000017)
#define NGB_STATUS_OBJECT_TYPE_MISMATCH     ((ngb_status)0xC0000024)
#define NGB_STATUS_MUTANT_NOT_OWNED         ((ngb_status)0xC0000046)
#define NGB_STATUS_SEMAPHORE_LIMIT_EXCEEDED ((ngb_status)0xC0000047)
#define NGB_STATUS_THREAD_IS_TERMINATING    ((ngb_status)0xC000004B)
#define NGB_STATUS_INVALID_STATE            ((ngb_status)0xC0000184) /* e.g. a wait from DPC context */

#define NGB_MAXIMUM_WAIT_OBJECTS 64
#define NGB_PRIORITY_LEVELS 32       /* NT levels 0..31; 16..31 are real-time (never boosted) */
#define NGB_LOW_REALTIME_PRIORITY 16

/* Clock constants the guest compiles in (docs/architecture/TIMING_AND_THREADS.md section 1). */
#define NGB_XBOX_TSC_HZ 733333333ull
#define NGB_XBOX_ACPI_HZ 3579545ull

#define NGB_THREAD_CREATE_SUSPENDED 0x1u

typedef void (*ngb_sched_entry)(void* arg);
typedef void (*ngb_sched_dpc_fn)(void* ctx);
typedef void (*ngb_sched_apc_fn)(void* ctx, void* arg1, void* arg2);
typedef void (*ngb_sched_isr_fn)(void* ctx, uint32_t vector);

/* RTL_CRITICAL_SECTION as XAPI implements it: a lock count (-1 = free), a recursion count, an owner and a
 * synchronization event that contended entrants wait on. The shim maps the guest structure onto this one. */
typedef struct ngb_sched_critical_section {
    int32_t lock_count;
    int32_t recursion_count;
    ngb_handle owner; /* thread handle, 0 = none */
    ngb_handle event; /* synchronization (auto-reset) event, created lazily on first contention */
} ngb_sched_critical_section;

/* ---- threads ---- */
ngb_status ngb_sched_create_thread(ngb_sched_entry entry, void* arg, int priority, uint32_t stack_size,
                                   uint32_t flags, ngb_handle* out_thread);
void ngb_sched_exit_thread(int32_t exit_status) __attribute__((noreturn));
ngb_handle ngb_sched_current_thread(void);
int ngb_sched_get_priority(ngb_handle thread);
ngb_status ngb_sched_set_priority(ngb_handle thread, int priority, int* old_priority);           /* KeSetPriorityThread */
ngb_status ngb_sched_set_base_priority(ngb_handle thread, int priority, int* old_base);          /* KeSetBasePriorityThread (absolute) */
ngb_status ngb_sched_suspend_thread(ngb_handle thread, uint32_t* previous_count);
ngb_status ngb_sched_resume_thread(ngb_handle thread, uint32_t* previous_count);
ngb_status ngb_sched_alert_thread(ngb_handle thread);
/* XAPI SetThreadPriority increment (-15, -2..2, 15) -> NT level, assuming base 8 (unverified for the Xbox). */
int ngb_sched_priority_from_xapi(int increment);

/* ---- dispatcher objects ---- */
ngb_status ngb_sched_create_event(int notification, int initial_state, ngb_handle* out);
ngb_status ngb_sched_set_event(ngb_handle event, int increment, int32_t* previous_state);
ngb_status ngb_sched_reset_event(ngb_handle event, int32_t* previous_state);
ngb_status ngb_sched_pulse_event(ngb_handle event, int increment, int32_t* previous_state);
ngb_status ngb_sched_create_semaphore(int32_t initial_count, int32_t limit, ngb_handle* out);
ngb_status ngb_sched_release_semaphore(ngb_handle sem, int32_t count, int increment, int32_t* previous_count);
ngb_status ngb_sched_create_mutant(int initial_owner, ngb_handle* out);
ngb_status ngb_sched_release_mutant(ngb_handle mutant, int32_t* previous_count);
ngb_status ngb_sched_create_timer(int notification, ngb_handle* out);
ngb_status ngb_sched_set_timer(ngb_handle timer, int64_t due_100ns, int32_t period_ms, ngb_sched_dpc_fn dpc,
                               void* dpc_ctx, int* was_set);
ngb_status ngb_sched_cancel_timer(ngb_handle timer, int* was_set);
ngb_status ngb_sched_close(ngb_handle h);

/* ---- waits ---- */
ngb_status ngb_sched_wait(ngb_handle h, int alertable, const int64_t* timeout_100ns);
ngb_status ngb_sched_wait_multiple(const ngb_handle* handles, uint32_t count, int wait_all, int alertable,
                                   const int64_t* timeout_100ns);
ngb_status ngb_sched_signal_and_wait(ngb_handle signal, ngb_handle wait, int alertable, const int64_t* timeout_100ns);
ngb_status ngb_sched_delay(int alertable, int64_t interval_100ns); /* KeDelayExecutionThread; 0 = yield */
ngb_status ngb_sched_yield(void);                                   /* NtYieldExecution */

/* ---- critical sections ---- */
void ngb_sched_cs_init(ngb_sched_critical_section* cs);
void ngb_sched_cs_enter(ngb_sched_critical_section* cs);
int ngb_sched_cs_try_enter(ngb_sched_critical_section* cs);
void ngb_sched_cs_leave(ngb_sched_critical_section* cs);
void ngb_sched_cs_delete(ngb_sched_critical_section* cs);

/* ---- deferred work ---- */
ngb_status ngb_sched_queue_dpc(ngb_sched_dpc_fn fn, void* ctx);
ngb_status ngb_sched_queue_apc(ngb_handle thread, ngb_sched_apc_fn fn, void* ctx, void* arg1, void* arg2,
                               int user_mode);
ngb_status ngb_sched_connect_interrupt(uint32_t vector, ngb_sched_isr_fn isr, void* ctx); /* vector < 64 */
void ngb_sched_raise_interrupt(uint32_t vector); /* the only call that is safe from any host thread */

/* ---- clocks (guest view) ---- */
int64_t ngb_sched_interrupt_time(void); /* 100 ns units since start (KeQueryInterruptTime) */
uint32_t ngb_sched_tick_count(void);    /* milliseconds (KeTickCount) */
uint64_t ngb_sched_rdtsc(void);         /* 733.333 MHz */
uint32_t ngb_sched_acpi_timer(void);    /* 3.579545 MHz, 24-bit wrap */

/* ---- preemption points inserted by the recompiler (ADR 0009 B11: loop back-edges and blocking calls) ---- */
extern int32_t ngb_sched_poll_budget; /* plain global on purpose: never TLS (BENCH_RESULTS.md K7) */
void ngb_sched_checkpoint_slow(void);
static inline void ngb_sched_checkpoint(void) {
    if (__builtin_expect(--ngb_sched_poll_budget <= 0, 0)) ngb_sched_checkpoint_slow();
}
/* Synthetic programs only: account `ns` of guest work, preemptible at any point inside it (simulated clock). */
void ngb_sched_consume(int64_t ns);

#ifdef __cplusplus
}
#endif
#endif
