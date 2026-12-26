# SPDX-License-Identifier: GPL-3.0-or-later
"""scripts/diag-summary on synthetic self-profiler lines: scene blocks, frame breakdown, symbol resolution (nm and ld map
formats, bias), merging of 64-byte buckets into functions, and a file with no profiler lines. Synthetic offsets only."""
import os
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
SCRIPT = os.path.join(ROOT, "scripts", "diag-summary")

LOG = """BUILD test
PROF_CFG v=1 hz=500 scene_ms=10000 top=30 key=pc64 src=pc max_bytes=65536
PROF s=1 t=0 ms=10000 samples=1000 nopc=0 guest=lifted:600,shim:300,flip:100 render=parse:700,idle:300 frames=300 frame=33.5/50.0/66.0 gframe=33.3/50.0/66.0 guest_cpu=10.0/12.0/15.0 pusher=0.0/0.0/0.0 render=5.0/6.0/7.0 gpu_wait=3.0/4.0/5.0 vblank=1.0/2.0/3.0
HOT s=1 r=1 id=0x1040 n=400
HOT s=1 r=2 id=0x1100 n=200
HOT s=1 r=3 id=0x2000 n=100
PROF s=2 t=10 ms=2000 samples=200 nopc=20 label=boss guest=lifted:200 render=idle:200
HOT s=2 r=1 id=0x2000 n=180
PROF s=T t=0 ms=12000 samples=1200 nopc=20 guest=lifted:800,shim:300,flip:100 render=parse:700,idle:500
HOT s=T r=1 id=0x1040 n=400
HOT s=T r=2 id=0x2000 n=280
WORST s=T r=1 frame=120.0 guest_cpu=50.0 pusher=0.0 render=9.0 gpu_wait=40.0 vblank=1.0
PROF_COST hz=500 ticks=6000 missed=0 no_pc=20 src_us_avg=9.5 stopped_pct=0.48
PROF_SRC pc_ok=5980 pc_failed=20 last_rc=0x0 mode=pc
PROF_CLASS cls=gameplay scenes=1 gframes=300 gframe=33.3/50.0/66.0 over30=40 over30_pct=13.3 worst=120.0 why=guest_cpu s=1
PROF_CLASS cls=menu scenes=1 gframes=120 gframe=16.8/16.8/17.0 over30=0 over30_pct=0.0 worst=17.0 why=vblank s=2
HOTR s=gameplay r=1 id=0x1040 n=300 of=600
HOTR s=T r=1 id=0x2000 n=450 of=900
PROF_END scenes=2 dropped=0 lost=0 bytes=1200
"""

NM = "0000000000001000 T alpha\n0000000000001100 t beta\n0000000000002000 T gamma\n"
MAP = ("  .text.alpha     0x0000000100001000      0x100 obj.o\n"
       "                0x0000000100001000                alpha\n"
       "  .text.beta      0x0000000100001100      0x100 obj.o\n"
       "                0x0000000100002000                gamma\n")


def run(args):
    return subprocess.run([sys.executable, "-I", SCRIPT] + args, capture_output=True, text=True)


def main():
    fails = 0

    def check(c, what):
        nonlocal fails
        if not c:
            fails += 1
            print("FAIL", what)

    with tempfile.TemporaryDirectory() as d:
        log = os.path.join(d, "diag-001.txt")
        open(log, "w").write(LOG)
        nm = os.path.join(d, "nm.txt")
        open(nm, "w").write(NM)
        mp = os.path.join(d, "ld.map")
        open(mp, "w").write(MAP)
        r = run([log])
        check(r.returncode == 0, "plain run exits 0")
        check("profiler: hz 500" in r.stdout and "2 scenes written" in r.stdout, "header line")
        check("0.48% of wall" in r.stdout and "pc mode pc" in r.stdout, "cost and mode")
        check("64-byte buckets" in r.stdout, "hint to give a symbol map")
        check("0x1040" in r.stdout, "raw offsets without a map")
        check("frames 300 (ms p50/p95/p99): frame 33.5/50.0/66.0 | game frame" in r.stdout, "frame breakdown")
        check("game frame 33.3/50.0/66.0" in r.stdout, "game frame")
        check("guest cpu 10.0/12.0/15.0" in r.stdout and "gpu wait 3.0/4.0/5.0" in r.stdout, "zone breakdown")
        check("lifted 60%, shim 30%, flip 10%" in r.stdout, "guest state shares")
        check("label boss" in r.stdout, "scene label")
        check("scene TOTAL" in r.stdout and "slowest frames" in r.stdout, "run total and worst frames")
        check("per scene class" in r.stdout and "over 33.3 ms 40 (13.3%)" in r.stdout, "per-class game frames")
        check("30 fps verdict: misses in gameplay (13.3% of game frames, worst 120.0 ms, guest_cpu, scene 1)" in r.stdout,
              "30 fps verdict names the class and the cause")
        check("render thread top functions (run, 900 busy samples)" in r.stdout and " 50.0%    450  0x2000" in r.stdout,
              "render-thread hot functions (run)")
        check("render thread top functions (gameplay, 600 busy samples)" in r.stdout, "render-thread hot functions (class)")
        r = run(["--symbols", nm, log])
        check("alpha" in r.stdout and "gamma" in r.stdout and "beta" in r.stdout, "names resolved (nm)")
        check("40.0%    400  alpha" in r.stdout, "scene 1 alpha share")
        check("64-byte buckets" not in r.stdout, "no hint with a map")
        r = run(["--symbols", mp, "--symbol-bias", "0x100000000", log])
        check("alpha" in r.stdout and "gamma" in r.stdout, "names resolved (ld map with bias)")
        r = run(["--symbols", os.path.join(d, "missing"), log])
        check(r.returncode == 2, "missing map exits 2")
        av = os.path.join(d, "diag-002.txt")
        open(av, "w").write("BUILD x\nAUDIO vp_pace=wall secs=10.0 underruns=0 underruns_per_s=0.00 latency_ms=90.0 fill_ms=50.0 "
                            "fill_avg_ms=60.0 fill_min_ms=20.0 fill_max_ms=100.0 target_ms=60.0 drift_ppm=1 concealed_ms=0.0 "
                            "dropped_ms=0.0 starts=1 out_frames=480000 nonsilent=400000 vp_frames=15000 vp_skipped=0 "
                            "sink_dropped=0 clipped=77 clipped_blocks=9\n"
                            "APU_VOICES list2d=1000 list3d=200 listmp=3 effect_only=40 voices_on=55 voices_ended=50 "
                            "max_voices=31 unsupported=1 adpcm_rewrites=6\n")
        r = run([av])
        check("clipped 77 samples in 9 blocks" in r.stdout, "clip counter in the audio line")
        check("voices: 2d 1000, 3d 200, multipass 3 | effect-only 40 | on 55 ended 50 | max 31" in r.stdout, "APU_VOICES line")
        check("streams:" not in r.stdout, "no feed fields, no streams line")
        open(av, "a").write("APU_VOICES list2d=1000 list3d=200 listmp=3 effect_only=40 voices_on=55 voices_ended=50 "
                            "max_voices=31 unsupported=1 adpcm_rewrites=6 rings=5 ring_stale=40 ssl_stale=2 holds=12 "
                            "held_ms=200 holds_given_up=1\n")
        r = run([av])
        check("streams: guest-fed rings 5 | replays 42 | holds 12 (200 ms held, 1 given up) | STALE REPLAY" in r.stdout,
              "feed tracking line (ADR 0043)")
        open(av, "a").write("APU_VOICES list2d=1000 list3d=200 listmp=3 effect_only=40 voices_on=55 voices_ended=50 "
                            "max_voices=31 unsupported=1 adpcm_rewrites=6 rings=5 ring_stale=0 ssl_stale=0 holds=0 "
                            "held_ms=0 holds_given_up=0 stall_pauses=7 stall_ms=2800\n")
        r = run([av])
        check("holds 0 (0 ms held, 0 given up) | stall pauses 7 (2800 ms)" in r.stdout, "stall pauses (ADR 0046)")
        open(av, "a").write("APU_VOICES list2d=1000 list3d=200 listmp=3 effect_only=40 voices_on=55 voices_ended=50 "
                            "max_voices=31 unsupported=1 adpcm_rewrites=6 rings=5 ring_stale=0 ssl_stale=0 holds=0 "
                            "held_ms=0 holds_given_up=0 stall_pauses=7 stall_ms=2800 trap_lost_ms=1383 halt_lost_ms=0 "
                            "other_lost_ms=182 traps=58\n")
        r = run([av])
        check("vp lost: trapped 1383 ms, halted 0 ms, other 182 ms | traps 58 | VP STOPPED BY TRAPS" in r.stdout,
              "VP lost time (rc11 lane C)")
        gp = os.path.join(d, "diag-003.txt")   # rc11 R1/R3: the GPU_PASSES table and the stage-module counts
        open(gp, "w").write("BUILD x\n== periodic t=60s dock=handheld preset=balanced overclock=off ==\n"
                            "PIPELINES recipes=1 skipped=0 prewarmed=1 prewarm_ms=1.0 ondemand=0 built=40 stage_pipelines=40 "
                            "stage_vs=3 stage_fs=25 stage_per_pipeline=0.70 stage_cls=loading:30/2/20,gameplay:10/1/5\n"
                            "GPU_PASSES v=2 ts_valid_bits=64 period_ns=1.000 compute_graphics=1 every_s=60 up_s=60 profiler=1\n"
                            "GPU_PASSES cls=gameplay flips=2400 gpu_ms=18.50/24.10 draws=812 spec_pct=94.1 uber_pct=5.9\n"
                            "GPU_PASSES cls=gameplay pass=pass:960x720z ms=12.100/16.400 in_pct=100 draws=700 uber_pct=4.0\n"
                            "GPU_PASSES cls=gameplay pass=upload ms=0.410/1.900 in_pct=35 draws=0 uber_pct=0.0\n")
        r = run([gp])
        check("gpu passes (NGB_PGRAPH_GPU_PASSES=1, up 60 s; timestamps: valid bits 64, period 1.000 ns, profiler 1)" in r.stdout,
              "GPU_PASSES header")
        check("ALL (2400 flips)" in r.stdout and "18.50/24.10" in r.stdout and "(spec 94.1 %)" in r.stdout, "GPU_PASSES class row")
        check("pass:960x720z" in r.stdout and "12.100/16.400" in r.stdout, "GPU_PASSES pass row")
        check("stage modules: 3 vertex + 25 fragment for 40 pipelines (0.70 per pipeline); per class pipelines/new vs/new fs: "
              "loading:30/2/20,gameplay:10/1/5" in r.stdout, "stage-module counts")
        gv = os.path.join(d, "diag-004.txt")   # rc11: the game's flip spacing in vblanks
        open(gv, "w").write("BUILD x\nGFRAME_VBL n1=100 n2=700 n3=150 n4=40 n5p=10\n")
        r = run([gv])
        check("game frame spacing (vblanks): 1: 10.0 %, 2: 70.0 %, 3: 15.0 %, 4: 4.0 %, 5+: 1.0 % of 1000 flips | "
              "judder pairs (3 then 1) at most 100 (20.0 % of flips)" in r.stdout, "GFRAME_VBL line")
        u3 = os.path.join(d, "diag-005.txt")   # rc11: UNDER30 per scene class (docs/perf/UNDER30.md)
        open(u3, "w").write("BUILD x\nUNDER30 cls=gameplay frames=1800 m1_pct=97.5 p95_ms=33.6 p99_ms=50.2 win_under=1 win=6 "
                            "judder_pm=2.00 judder=2 min=1.00 gaps=0 level=-\n"
                            "UNDER30 cls=fight frames=0 class=n/a why=no_signal\n")
        r = run([u3])
        check("  gameplay  frames 1800 | m1 97.5 % (m1j ? %) | p95 33.6 p99 50.2 ms | windows under 1 of 6 (16.7 %) | judder 2.00/min (2)"
              in r.stdout and "  fight     n/a (no_signal)" in r.stdout, "UNDER30 lines")
        gc = os.path.join(d, "diag-006.txt")   # RC12: GUEST_CLOCK per block (cumulative), deltas printed
        open(gc, "w").write("BUILD x\nGUEST_CLOCK guest_ms=60000 guest_cpu_ms=20000 idle_jump_ms=30000 device_wait_ms=100 "
                            "device_waits=120 device_wait_timeouts=0 hold_releases=0\n"
                            "GUEST_CLOCK guest_ms=67000 guest_cpu_ms=45000 idle_jump_ms=31000 device_wait_ms=40100 "
                            "device_waits=40300 device_wait_timeouts=0 hold_releases=2\n")
        r = run([gc])
        check("guest clock block: guest +7000 ms | guest-thread cpu +25000 ms | idle jumps +1000 ms | device waits +40180 "
              "(40000 ms wall, guest time still) | hold releases +2" in r.stdout, "GUEST_CLOCK deltas")
        dw = os.path.join(d, "diag-006b.txt")   # RC13 C2: DEV_WAIT per block (cumulative), deltas printed
        open(dw, "w").write("BUILD x\nDEV_WAIT decode_ms=100 lock_ms=10 reserve_ms=0 idle_ms=20 flip_ms=400 uber_ms=5 submit_ms=15 "
                            "run_wall_ms=-1 run_cpu_ms=-1\n"
                            "DEV_WAIT decode_ms=700 lock_ms=60 reserve_ms=0 idle_ms=120 flip_ms=900 uber_ms=25 submit_ms=45 "
                            "run_wall_ms=900 run_cpu_ms=640\n")
        r = run([dw])
        check("dev wait block: decode +600 | lock +50 | reserve +0 | idle +100 | flip +500 | uber +20 | submit +30 ms | "
              "pusher chunks wall +900 ms, cpu +640 ms" in r.stdout, "DEV_WAIT deltas")
        lio = os.path.join(d, "diag-006c.txt")   # RC13 LOAD_IO: the last line of each scene is printed
        open(lio, "w").write("BUILD x\nLOAD_IO scene=0 stage=Files t_ms=1000..2000 closed=0 opens=10 open_ms=50.0 max_open_ms=9.00 "
                             "resolve_ms=20.0 stat_ms=10.0 vfs_ms=15.0 kshim_ms=5.0 lists=3 list_ms=1.5 fails=0 fail_ms=0.0 wr=0 "
                             "wr_ms=0.0 qdir=2/0.5 qinfo=4/1.0 qattr=1/0.2 reads=4 mb=8.0 blocked_ms=7.0 zp_reads=4 zp_decode_ms=2.0 "
                             "zp_read_ms=3.0 zp_hdr=1/0.4 zp_live=2 zp_scene_switches=0\n"
                             "LOAD_IO scene=0 stage=Files t_ms=1000..3000 closed=1 opens=30 open_ms=90.0 max_open_ms=12.00 "
                             "resolve_ms=40.0 stat_ms=20.0 vfs_ms=25.0 kshim_ms=5.0 lists=3 list_ms=1.5 fails=0 fail_ms=0.0 wr=0 "
                             "wr_ms=0.0 qdir=2/0.5 qinfo=4/1.0 qattr=1/0.2 reads=10 mb=20.0 blocked_ms=17.0 zp_reads=4 zp_decode_ms=2.0 "
                             "zp_read_ms=3.0 zp_hdr=1/0.4 zp_live=2 zp_scene_switches=0\n")
        r = run([lio])
        check("load io scene 0 (Files, t 1000..3000 ms): opens 30 = 90.0 ms (resolve 40.0, stat 20.0, vfs open 25.0, kshim 5.0)"
              in r.stdout and "opens 10 = 50.0" not in r.stdout, "LOAD_IO last line per scene")
        st = os.path.join(d, "diag-007.txt")   # RC12 stall watchdog (docs/perf/EVENT_TRACE.md)
        open(st, "w").write("BUILD x\nSTALL_CFG v=1 stall_ms=100\n"
                            "STALL_EVENT n=1 t_s=12.5 dur_ms=150 trigger=guest+present cause=storage share=0.90 mix=storage:90,execution:10 "
                            "zone=io render=idle record=idle dev_hold_ms=0.0 wait_object_id=na completion_status=na guest_pc_or_runtime_symbol=0x1040\n"
                            "STALL_EVENT n=2 t_s=40.0 dur_ms=4800 trigger=guest+present cause=device_sync share=0.71 mix=device_sync:71,guest_wait:29 "
                            "zone=sched render=parse record=idle dev_hold_ms=3400.0 wait_object_id=na completion_status=na guest_pc_or_runtime_symbol=0x2000\n"
                            "STALL_SUM stalls=2 emitted=2 suppressed=0 by_cause=device_sync:1,storage:1 ms_by_cause=device_sync:4800,storage:150 "
                            "present_misses=7 miss_by_cause=present_wait:7 underruns=0 snapshots=2 dropped_events=0 ticks=100 capped=0\n")
        r = run([st])
        check("stall watchdog: 2 stalls, by cause device_sync:1,storage:1" in r.stdout and "frame misses 7 (present_wait:7)" in r.stdout,
              "STALL_SUM summary")
        check(r.stdout.find("STALL t=40.0s 4800ms device_sync") < r.stdout.find("STALL t=12.5s 150ms storage") and
              "hold=3400.0ms" in r.stdout, "longest stalls first, with class and hold")
        plain = os.path.join(d, "plain.txt")
        open(plain, "w").write("BUILD x\n")
        r = run([plain])
        check(r.returncode == 0 and "profiler:" not in r.stdout, "no profiler lines, no profiler section")
    print("diag_summary_prof: %s" % ("ok" if not fails else "%d failed" % fails))
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
