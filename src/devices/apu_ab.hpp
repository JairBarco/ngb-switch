// SPDX-License-Identifier: GPL-3.0-or-later
// APU A/B switches (ngb-env.txt, ADR 0041): audio diagnosis knobs, all default OFF. With none set, every code path is the
// one that shipped before them (a test pins the mix output to the golden checksum).
//   NGB_APU_PACE=guest   do not pace the voice processor by the wall clock: back to the rc5 guest-time processor.
//   NGB_APU_PACE=wall    the rc6 wall-clock processor without feed holds (ADR 0043): guest-fed streams play on past
//                        the guest's write point (old samples replay when the guest is slow).
//   NGB_APU_BINS=front   weight only mixbins 0-2 (front L/R, centre); the voice's gains are then scaled so its loudest
//                        side keeps the loudest slot's gain (unity), instead of the rear/crosstalk bins adding in.
//   NGB_APU_LISTS=2d|no3d|nomp   mute voice lists in the output: 2d plays only the 2D list, no3d mutes the 3D list,
//                        nomp mutes the multipass list. The voice processor still runs every voice (state, notifiers
//                        and stream consumption are unchanged); only the records to the mixer are dropped.
//   NGB_APU_SCALAR=1     scalar mixer kernels instead of NEON (same bits; isolates a NEON problem).
//   NGB_APU_VP=guest     run the paced voice processor from the 4 ms service tick on the guest thread (rc9) instead of
//                        its own host thread (ADR 0046): a guest stall then skips voice-processor time again.
//   NGB_APU_REVERB=1     room reverb (ADR 0047): the I3DL2 send (mixbin 10) through a small I3DL2-style reverb instead of
//                        dropped; =0 forces it off whatever the Settings toggle says. Unset: the Settings toggle (default off).
//   NGB_APU_REVERB_SCENE=0   room reverb keeps the I3DL2 default environment instead of following the title's listener
//                        calls (per-scene parameters; they arrive only when the local annotation set hooks that call).
//   NGB_APU_SRC=linear|cubic   resampling kernel (audio_interp.hpp) for the voice pitch interpolation and the output
//                        pacer's drift correction. Default sinc (24-tap Kaiser-windowed sinc, ~60 dB image rejection;
//                        ADR 0039 addendum: +1.2 % of a core for the title's voices, +0.8 % for the pacer); linear is
//                        the rc9 path (bit for bit the golden checksum), cubic a 4-tap Catmull-Rom.
//   NGB_APU_TRAP=0       (rc11b kill switch; default run) a pending idle-voice trap stops the voice processor again until
//                        the guest's interrupt handler clears it (rc11: 88 s concealed in 30 min on the console). Default
//                        (=run): on its own thread the frame plays on and the next idle voice is reported once the guest
//                        acknowledged the last one.
//   NGB_APU_STALL_MS=<1..2000>   the guest-fed voices pause only after the guest thread has been stalled this long. Default
//                        200 ms since rc11b (kDefaultStallMs; 50 ms = the ADR 0046 rc11 value): no music/voice fade-out
//                        on short hitches (host stall harness, 120 ms stalls: 102 pauses -> 0, no replays).
//   NGB_APU_CONCEAL=replay   (rc12 kill switch; default fade) on an output underrun the pacer replays the last 20 ms
//                        played (ping-pong) under a 50 ms fade again (rc11b). Default (=fade): the last sample decays
//                        over 2 ms and then silence: no audio is repeated. The AUDIO line's replayed_ms / synth_ms /
//                        silence_ms say what was heard.
//   NGB_APU_DRIFT=v1     (rc12 kill switch; default v2) the rc11b drift controller of the output pacer: no slew limit, the
//                        integral keeps growing at the bound and is not reset after a stall. Default (=v2): slew limit
//                        (1000 ppm/s), anti-windup and a return to the settled value after a restart or an overflow cut
//                        (audio_pacer.hpp drift_v2).
//   NGB_APU_DRIFT=off    isolation switch: no adaptive resampling at all (ratio 1.0; the fill is then only kept by the
//                        underrun / overflow handling). For finding a fault, not for shipping.
//   NGB_APU_DECLICK=0    (rc12 kill switch; default 1) the rc11b mix, bit for bit: a voice's gains step at a frame edge,
//                        a voice starts and stops with a step. Default (=1): gain changes ramp over kRampFrames VP
//                        frames (2.7 ms), a voice that starts at a high level fades in over one frame (0.67 ms) and one
//                        that stops at a high level decays over one frame instead of cutting.
//   NGB_APU_ISO=nohrtf|flat[,..]   (RC12 spec 4.2) isolation switches, to find a faulty stage, not to ship:
//                        nohrtf: 3D voices (0-63) are routed by their own mixbins like 2D voices instead of the HRTF
//                        submix bins of slots 0-3 (the xemu #2343 lead: a level problem that goes away without HRTF);
//                        flat: every audible voice plays at one fixed gain (-12 dB) on both sides, whatever its
//                        attenuations and mixbins say (per-voice attenuation and routing out of the picture).
//                        The other stages have their switch already: room reverb NGB_APU_REVERB=0, the 3D list
//                        NGB_APU_LISTS=no3d, adaptive resampling NGB_APU_DRIFT=off, the pitch kernel NGB_APU_SRC. The
//                        mixer applies no HRTF filter, no per-voice filter and no envelope, so there is nothing to
//                        switch off there.
// An unrecognised value is ignored (off) and named in `warn`.
#pragma once
#include <cstdlib>
#include <cstring>
#include <string>

#include "audio_interp.hpp"

namespace ngb::dev {

struct ApuAbFlags {
    bool pace_guest = false;
    bool feed_hold_off = false;  // NGB_APU_PACE=wall
    bool bins_front = false;
    bool scalar = false;
    bool vp_guest = false;  // NGB_APU_VP=guest
    bool reverb = false;      // NGB_APU_REVERB=1
    bool reverb_off = false;  // NGB_APU_REVERB=0
    bool reverb_scene_off = false;  // NGB_APU_REVERB_SCENE=0
    static constexpr unsigned kDefaultStallMs = 200;
    bool trap_run = true;               // NGB_APU_TRAP=0 turns it off
    unsigned stall_ms = kDefaultStallMs;  // NGB_APU_STALL_MS
    unsigned list_mute = 0;  // bit 0: 2D list, bit 1: 3D list, bit 2: multipass list
    static constexpr platform::Interp kDefaultSrc = platform::Interp::Sinc;
    platform::Interp src = kDefaultSrc;  // NGB_APU_SRC
    // rc12 defaults (supervisor decision): fade concealment, drift controller v2, de-click. Each has its kill switch.
    bool conceal_fade = true;  // NGB_APU_CONCEAL=replay turns it off
    bool drift_v2 = true;      // NGB_APU_DRIFT=v1 turns it off
    bool drift_off = false;    // NGB_APU_DRIFT=off
    bool declick = true;       // NGB_APU_DECLICK=0 turns it off
    bool iso_nohrtf = false, iso_flat = false;  // NGB_APU_ISO
    std::string warn;        // unrecognised values (for the boot log)

    bool any() const {
        return pace_guest || feed_hold_off || bins_front || scalar || vp_guest || reverb || reverb_off || reverb_scene_off || !trap_run || stall_ms != kDefaultStallMs || list_mute || src != kDefaultSrc || !conceal_fade || !drift_v2 || drift_off || !declick || iso_nohrtf || iso_flat;
    }
    std::string describe() const {
        std::string s;
        if (pace_guest) s += " NGB_APU_PACE=guest";
        if (feed_hold_off) s += " NGB_APU_PACE=wall";
        if (bins_front) s += " NGB_APU_BINS=front";
        if (list_mute) s += list_mute == 0x6 ? " NGB_APU_LISTS=2d" : list_mute == 0x2 ? " NGB_APU_LISTS=no3d" : " NGB_APU_LISTS=nomp";
        if (scalar) s += " NGB_APU_SCALAR=1";
        if (vp_guest) s += " NGB_APU_VP=guest";
        if (reverb) s += " NGB_APU_REVERB=1";
        if (reverb_off) s += " NGB_APU_REVERB=0";
        if (reverb_scene_off) s += " NGB_APU_REVERB_SCENE=0";
        if (!trap_run) s += " NGB_APU_TRAP=0";
        if (stall_ms != kDefaultStallMs) s += " NGB_APU_STALL_MS=" + std::to_string(stall_ms);
        if (src == platform::Interp::Cubic) s += " NGB_APU_SRC=cubic";
        if (src == platform::Interp::Linear) s += " NGB_APU_SRC=linear";
        if (!conceal_fade) s += " NGB_APU_CONCEAL=replay";
        if (drift_off) s += " NGB_APU_DRIFT=off";
        else if (!drift_v2) s += " NGB_APU_DRIFT=v1";
        if (!declick) s += " NGB_APU_DECLICK=0";
        if (iso_nohrtf || iso_flat) s += std::string(" NGB_APU_ISO=") + (iso_nohrtf ? "nohrtf" : "") + (iso_nohrtf && iso_flat ? "," : "") + (iso_flat ? "flat" : "");
        return s.empty() ? s : s.substr(1);
    }

    // get(key) returns the value or nullptr.
    template <class Get>
    static ApuAbFlags parse(Get get) {
        ApuAbFlags f;
        auto is = [](const char* v, const char* want) { return v && std::strcmp(v, want) == 0; };
        if (const char* v = get("NGB_APU_PACE")) {
            if (is(v, "guest")) f.pace_guest = true;
            else if (is(v, "wall")) f.feed_hold_off = true;
            else if (*v) f.warn += " NGB_APU_PACE=" + std::string(v);
        }
        if (const char* v = get("NGB_APU_BINS")) {
            if (is(v, "front")) f.bins_front = true;
            else if (*v) f.warn += " NGB_APU_BINS=" + std::string(v);
        }
        if (const char* v = get("NGB_APU_LISTS")) {
            if (is(v, "2d")) f.list_mute = 0x6;
            else if (is(v, "no3d")) f.list_mute = 0x2;
            else if (is(v, "nomp")) f.list_mute = 0x4;
            else if (*v) f.warn += " NGB_APU_LISTS=" + std::string(v);
        }
        if (const char* v = get("NGB_APU_SCALAR")) {
            if (is(v, "1")) f.scalar = true;
            else if (*v && !is(v, "0")) f.warn += " NGB_APU_SCALAR=" + std::string(v);
        }
        if (const char* v = get("NGB_APU_VP")) {
            if (is(v, "guest")) f.vp_guest = true;
            else if (*v && !is(v, "thread")) f.warn += " NGB_APU_VP=" + std::string(v);
        }
        if (const char* v = get("NGB_APU_REVERB")) {
            if (is(v, "1")) f.reverb = true;
            else if (is(v, "0")) f.reverb_off = true;
            else if (*v) f.warn += " NGB_APU_REVERB=" + std::string(v);
        }
        if (const char* v = get("NGB_APU_REVERB_SCENE")) {
            if (is(v, "0")) f.reverb_scene_off = true;
            else if (*v && !is(v, "1")) f.warn += " NGB_APU_REVERB_SCENE=" + std::string(v);
        }
        if (const char* v = get("NGB_APU_TRAP")) {
            if (is(v, "0") || is(v, "stop")) f.trap_run = false;
            else if (*v && !is(v, "run") && !is(v, "1")) f.warn += " NGB_APU_TRAP=" + std::string(v);
        }
        if (const char* v = get("NGB_APU_STALL_MS")) {
            char* end = nullptr;
            const long ms = std::strtol(v, &end, 10);
            if (end != v && *end == 0 && ms >= 1 && ms <= 2000) f.stall_ms = static_cast<unsigned>(ms);
            else if (*v) f.warn += " NGB_APU_STALL_MS=" + std::string(v);
        }
        if (const char* v = get("NGB_APU_SRC")) {
            if (is(v, "cubic")) f.src = platform::Interp::Cubic;
            else if (is(v, "linear")) f.src = platform::Interp::Linear;
            else if (*v && !is(v, "sinc")) f.warn += " NGB_APU_SRC=" + std::string(v);
        }
        if (const char* v = get("NGB_APU_CONCEAL")) {
            if (is(v, "replay")) f.conceal_fade = false;
            else if (*v && !is(v, "fade")) f.warn += " NGB_APU_CONCEAL=" + std::string(v);
        }
        if (const char* v = get("NGB_APU_DRIFT")) {
            if (is(v, "v1")) f.drift_v2 = false;
            else if (is(v, "off")) f.drift_off = true;
            else if (*v && !is(v, "v2")) f.warn += " NGB_APU_DRIFT=" + std::string(v);
        }
        if (const char* v = get("NGB_APU_DECLICK")) {
            if (is(v, "0")) f.declick = false;
            else if (*v && !is(v, "1")) f.warn += " NGB_APU_DECLICK=" + std::string(v);
        }
        if (const char* v = get("NGB_APU_ISO")) {
            std::string rest = v;
            bool bad = false;
            while (!rest.empty()) {
                const size_t comma = rest.find(',');
                const std::string tok = rest.substr(0, comma);
                rest = comma == std::string::npos ? std::string() : rest.substr(comma + 1);
                if (tok == "nohrtf") f.iso_nohrtf = true;
                else if (tok == "flat") f.iso_flat = true;
                else if (!tok.empty()) bad = true;
            }
            if (bad) {
                f.iso_nohrtf = f.iso_flat = false;
                f.warn += " NGB_APU_ISO=" + std::string(v);
            }
        }
        if (!f.warn.empty()) f.warn = f.warn.substr(1);
        return f;
    }
    // The output pacer's part of the flags (console and harness build their PacerConfig through this).
    template <class Config>
    void apply_pacer(Config& c) const {
        c.interp = src;
        if (conceal_fade) c.hold_frames = 0;  // NGB_APU_CONCEAL=fade: no replay, a 2 ms decay then silence
        c.drift_v2 = drift_v2;
        if (drift_off) c.max_ppm = 0;
    }
    static ApuAbFlags from_env() {
        return parse([](const char* k) { return std::getenv(k); });
    }
};

}  // namespace ngb::dev
