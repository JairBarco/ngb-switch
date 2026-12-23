// SPDX-License-Identifier: GPL-3.0-or-later
// Console self-profiler, producer side (docs/perf/PROFILER.md). Two process-wide byte slots that the code under test
// updates with a relaxed store and the sampling thread reads: what the guest thread is doing and which phase the render
// thread is in. Header only and always compiled in (one relaxed store per kernel call, per batch or per draw; nothing
// reads them while the profiler is off). Counters and labels only: no game data.
#pragma once
#include <atomic>
#include <cstdint>

#include "event_trace.hpp"   // RC12 event trace: the scopes below are also its spans (one relaxed load while it is off)

namespace ngb::prof {

// What the guest host thread is doing (the "zone", set by our runtime, never by lifted code). Lifted = running lifted guest code, Shim = inside the kernel shim, the Wait*
// states are set by the code that blocks (flip wait, vblank pacing sleep, a full push-buffer ring, a kernel wait).
enum Guest : std::uint8_t { kLifted = 0, kShim, kWaitFlip, kWaitVblank, kWaitObject, kWaitRing, kPusher, kSched, kIsr, kDpc, kIo,
                            kGameSpeed, kGuestIdle,
                            // rc11 stall trace: demand zpack decode on the guest thread (kIo is the guest blocked in a file read:
                            // the read itself, the slow-storage stand-in, the wait for the I/O worker).
                            kZpack,
                            // RC12 event trace: an MMIO access from guest code (the device's register handler), and a wait
                            // for a contended device spin lock (src/devices/spin_lock.hpp slow path).
                            kMmio, kHostLock, kGuestStates };
// The render thread's phase, set by the decoder and the renderer.
// rc11 stall trace: kTexDecode = texel hash and decode (Kelvin, CPU), kTexture = the upload (staging copy, image creation);
// kPipeWait = a draw waiting for its pipeline to compile; kDrain = waiting for the GPU to go idle (target changes, readbacks).
enum Render : std::uint8_t { kRenderIdle = 0, kParse, kState, kVertex, kTexture, kRecord, kSubmit, kRenderWait,
                             kTexDecode, kPipeWait, kDrain, kRenderPhases };

inline std::atomic<std::uint8_t> g_guest{kLifted};
inline std::atomic<std::uint8_t> g_render{kRenderIdle};
// Render split (NGB_RENDER_SPLIT=1, src/pgraph/render_split.hpp): the record thread replays the renderer calls the render
// thread queued, and reports its phase here instead of in g_render (the PROF line's "record=" zones). Idle when the split
// is off.
inline std::atomic<std::uint8_t> g_record{kRenderIdle};
// rc11: scene closes for per-flip consumers on other threads (the GPU_PASSES table and the stage-module counts in
// PIPELINES): (scene number << 4) | class of the scene the profiler just closed (prof::SceneClass), 0 before the
// first. g_prof_active is set while a Profiler exists; without one there are no classes.
inline std::atomic<std::uint32_t> g_scene_closed{0};
inline std::atomic<bool> g_prof_active{false};
// The slot RenderScope writes on this thread: g_render, or g_record on the record thread (mark_thread_record()).
inline thread_local std::atomic<std::uint8_t>* t_render_slot = &g_render;
inline void mark_thread_record();

inline const char* guest_name(int i) {
    static const char* const n[kGuestStates] = {"lifted", "shim", "flip", "vblank", "object", "ring", "pusher", "sched", "isr", "dpc", "io", "gamespeed", "idle", "zpack", "mmio", "lock"};
    return i >= 0 && i < kGuestStates ? n[i] : "?";
}
inline const char* render_name(int i) {
    static const char* const n[kRenderPhases] = {"idle", "parse", "state", "vertex", "texture", "record", "submit", "wait", "texdecode", "pipewait", "drain"};
    return i >= 0 && i < kRenderPhases ? n[i] : "?";
}

// The guest slot describes the guest thread only. Code shared with other threads (the flip and ring-full waits run on the
// async pusher thread, ADR 0033) sets it through GuestScope too, so a thread that is not the guest's marks itself once and
// its scopes do nothing: before this, the pusher's flip wait showed up as the guest's "flip" zone, and its scope exit
// could restore a stale zone over the guest's own (rc6 console profiles: "flip 60 %" while the guest sat in vblank waits).
inline thread_local bool t_not_guest = false;
// rc11 stall trace (host harness): threads announce themselves so a raw sample trace and the CPU-speed model can find
// them (kind: 1 = the decoding/pusher thread, 2 = the record thread). Null on the console.
inline void (*g_thread_hook)(int kind) = nullptr;
inline void mark_thread_not_guest(int kind = 0) {
    t_not_guest = true;
    if (kind == 1) etrace::set_thread_role(etrace::kRolePusher);
    if (kind && g_thread_hook) g_thread_hook(kind);
}
// rc11 stall trace: frame boundaries and helper-thread activity for the raw sample trace. Relaxed counters, read by the
// sampling thread only: guest flips seen by the tap, frames presented, and how many helper threads are busy per kind.
enum Aux : std::uint8_t { kAuxIoWorker = 0, kAuxPrefetch, kAuxCompile, kAuxCompileUrgent, kAuxKinds };
inline std::atomic<std::uint32_t> g_guest_flips{0};
inline std::atomic<std::uint32_t> g_presents{0};
inline std::atomic<std::uint8_t> g_aux[kAuxKinds] = {};
struct AuxScope {
    Aux a;
    std::int64_t t0;
    explicit AuxScope(Aux x) : a(x), t0(etrace::span_begin()) { g_aux[a].fetch_add(1, std::memory_order_relaxed); }
    ~AuxScope() {
        g_aux[a].fetch_sub(1, std::memory_order_relaxed);
        if (t0) etrace::span_end(etrace::kAuxWork, a, t0);
    }
    AuxScope(const AuxScope&) = delete;
    AuxScope& operator=(const AuxScope&) = delete;
};

// RAII: set the slot for a scope, restore the previous value on exit (no-op on a thread marked not the guest's).
// Both scopes are also event-trace spans (etrace::kZone / kRender), on whatever thread runs them: the pusher thread's
// flip and ring-full waits are recorded on its own ring even though they do not touch the guest slot.
struct GuestScope {
    std::uint8_t prev;
    std::uint8_t zone;
    std::int64_t t0;
    explicit GuestScope(Guest s) : prev(kGuestStates), zone(s), t0(etrace::span_begin()) {
        if (t_not_guest) return;
        prev = g_guest.load(std::memory_order_relaxed);
        g_guest.store(s, std::memory_order_relaxed);
    }
    ~GuestScope() {
        if (prev != kGuestStates) g_guest.store(prev, std::memory_order_relaxed);
        if (t0) etrace::span_end(etrace::kZone, zone, t0);
    }
    GuestScope(const GuestScope&) = delete;
    GuestScope& operator=(const GuestScope&) = delete;
};
struct RenderScope {
    std::atomic<std::uint8_t>* slot;
    std::uint8_t prev;
    std::uint8_t phase;
    std::int64_t t0;
    explicit RenderScope(Render s) : slot(t_render_slot), prev(slot->load(std::memory_order_relaxed)), phase(s), t0(etrace::span_begin()) {
        slot->store(s, std::memory_order_relaxed);
    }
    ~RenderScope() {
        slot->store(prev, std::memory_order_relaxed);
        if (t0) etrace::span_end(etrace::kRender, phase, t0);
    }
    RenderScope(const RenderScope&) = delete;
    RenderScope& operator=(const RenderScope&) = delete;
};

inline void mark_thread_record() {
    t_render_slot = &g_record;
    etrace::set_thread_role(etrace::kRoleRecord);
    if (g_thread_hook) g_thread_hook(2);
}

}  // namespace ngb::prof
