#!/bin/sh
# Builds the host boot harness (see Makefile). Space-safe: every path is quoted.
set -eu
# Local only (ADR 0023): never in CI, checked before anything is read or created.
if [ -n "${CI:-}" ] || [ -n "${GITHUB_ACTIONS:-}" ]; then echo "host-boot: local only, not built in CI"; exit 3; fi
here=$(cd "$(dirname "$0")" && pwd)
repo=$(cd "$here/../.." && pwd -P)
: "${NGB_GEN_DIR:?NGB_GEN_DIR is required}"
NGB_TOOLKIT_DIR=${NGB_TOOLKIT_DIR:-}
out=${NGB_HOST_OUT:-$HOME/ngb-local/host-boot}
case "$out" in /*) ;; *) echo "host-boot: NGB_HOST_OUT must be an absolute path"; exit 2;; esac
case "$NGB_GEN_DIR" in /*) ;; *) echo "host-boot: NGB_GEN_DIR must be an absolute path"; exit 2;; esac
# Guard: game-derived objects and binaries must never land inside the repository (AGENTS.md legal guardrails).
# Checked on the nearest existing ancestor (symlinks resolved) before anything is created.
anc=$out
while [ ! -d "$anc" ]; do anc=$(dirname "$anc"); done
anc=$(cd "$anc" && pwd -P)
case "$anc/" in "$repo"/*) echo "host-boot: refusing NGB_HOST_OUT inside the repository ($out)"; exit 3;; esac
mkdir -p "$out"
out=$(cd "$out" && pwd -P)
case "$out/" in "$repo"/*) echo "host-boot: refusing NGB_HOST_OUT inside the repository ($out)"; exit 3;; esac
gen=$(cd "$NGB_GEN_DIR" && pwd -P)
case "$gen/" in "$repo"/*) echo "host-boot: refusing an NGB_GEN_DIR inside the repository ($gen)"; exit 3;; esac

CC=${CC:-cc}
CXX=${CXX:-c++}
JOBS=${JOBS:-8}
GEN_OPT=${GEN_OPT:--O1}
# Extra flags for our runtime objects only (local perf builds: NGB_RT_CFLAGS=-DNGB_PERF=1 with GEN_OPT="-O2 -DNGB_PERF=1",
# docs/perf/FRAME_BUDGET.md).
RT_CFLAGS=${NGB_RT_CFLAGS:-}
# Extra link flags (ADR 0026 A/Bs, e.g. NGB_RT_CFLAGS=-flto=thin NGB_HOST_LDFLAGS=-flto=thin).
HOST_LDFLAGS=${NGB_HOST_LDFLAGS:-}
# The repository path may contain spaces; reach it through a link in the output dir so flags need no quoting.
ln -sfn "$repo" "$out/repo"
src="$out/repo/src"
case "$src" in *" "*) echo "host-boot: NGB_HOST_OUT must not contain spaces"; exit 2;; esac
inc="-I$src/recomp_rt -I$src/kshim -I$src/sched -I$src/glue -I$src/devices -I$src/platform -I$src/platform/mem -I$src/core/include"
geninc="-I$gen"
[ -n "$NGB_TOOLKIT_DIR" ] && geninc="$geninc -I$(cd "$NGB_TOOLKIT_DIR" && pwd -P)/include"
mkdir -p "$out/obj/gen" "$out/obj/rt"

# Lifted chunks: cached by mtime, compiled in parallel (-w: generated code; flags per ADR 0022).
ls "$gen"/*.c > "$out/gen.list"
while IFS= read -r f; do
  o="$out/obj/gen/$(basename "$f" .c).o"
  if [ ! -f "$o" ] || [ "$f" -nt "$o" ]; then printf '%s\n' "$f"; fi
done < "$out/gen.list" > "$out/gen.todo"
n=$(wc -l < "$out/gen.todo" | tr -d ' ')
echo "host-boot: compiling $n lifted file(s) with $GEN_OPT, $JOBS jobs"
# Every lifted file gets the prelude (inline entry countdown, spin interval, packed SSE as NEON; perf counters under
# -DNGB_PERF), and -ffp-contract=off (no fused multiply-add in lifted code, ADR 0009 A3):
# src/recomp_rt/ngb_gen_prelude.h. The object cache keys on the lift's mtime only: after changing the prelude or
# GEN_OPT, use a fresh NGB_HOST_OUT (or delete $out/obj/gen).
# The prelude is included by the repository's real path when it has no spaces (the out-dir link otherwise): a PGO
# training build (ADR 0042) mounts the repository at /work and the lift at /gen, the Switch build's container paths,
# so GCC's per-function profile ids and checksums (which hash source paths) match the devkitA64 build.
case "$repo" in *" "*) prelude_src=$src ;; *) prelude_src=$repo/src ;; esac
prelude="-include $prelude_src/recomp_rt/ngb_gen_prelude.h"
# NGB_CONSOLE_MEM=1: the console's memory layout (ngb_gen_prelude.h): every guest access is bounds-checked against
# kshim's window and the runtime never reserves the 4 GiB space, as on Horizon. Lifted objects and the runtime must
# agree, so it applies to both (use a separate NGB_HOST_OUT: the object cache does not key on it).
if [ "${NGB_CONSOLE_MEM:-0}" = 1 ]; then
  prelude="$prelude -DNGB_CONSOLE_MEM=1"
  RT_CFLAGS="$RT_CFLAGS -DNGB_CONSOLE_MEM=1"
  echo "host-boot: console memory layout (NGB_CONSOLE_MEM=1)"
fi
export CC GEN_OPT geninc out prelude
# (GNU xargs runs the command once on empty input, so the step is skipped when nothing changed.)
[ "$n" -gt 0 ] && tr '\n' '\0' < "$out/gen.todo" | xargs -0 -n1 -P "$JOBS" sh -c \
  '$CC $GEN_OPT $prelude -g0 -fno-strict-aliasing -fwrapv -ffp-contract=off -w $geninc -c "$1" -o "$out/obj/gen/$(basename "$1" .c).o"' sh

# Our runtime (small; always rebuilt).
rt_src="recomp_rt/rt_runtime.cpp recomp_rt/rt_boot.cpp recomp_rt/rt_fibers.cpp recomp_rt/ngb_mv.cpp
recomp_rt/ngb_mv_colour.cpp recomp_rt/ngb_mv_coeffs.cpp recomp_rt/ngb_mv_idct.cpp recomp_rt/ngb_mv_mc.cpp recomp_rt/ngb_mv_mb.cpp recomp_rt/ngb_hk.cpp kshim/diag.cpp kshim/guest_mem.cpp kshim/mm.cpp kshim/pool.cpp
kshim/ob.cpp kshim/vfs.cpp kshim/exports.cpp kshim/kernel.cpp kshim/file_io.cpp kshim/open_prefetch.cpp kshim/ke.cpp kshim/rtl.cpp kshim/hal.cpp
kshim/xcrypt.cpp kshim/dispatch.cpp kshim/binding.cpp kshim/io.cpp kshim/posix_vfs.cpp kshim/archive_vfs.cpp kshim/xbe_image.cpp sched/fiber.cpp
sched/scheduler.cpp sched/trace.cpp sched/ngb_sched_c.cpp glue/sched_adapter.cpp glue/guest_seh.cpp glue/vblank.cpp
devices/nv2a.cpp devices/ac97.cpp devices/apu.cpp devices/apu_mixer.cpp devices/apu_audio.cpp platform/adpcm_xbox.cpp
platform/profiler.cpp platform/prof_sampler.cpp platform/event_trace.cpp platform/audio_mixer.cpp platform/audio_resample.cpp platform/audio_ring.cpp platform/audio_sink.cpp devices/stub_device.cpp devices/usb_ohci.cpp devices/xid_gamepad.cpp devices/xbox_devices.cpp platform/path_map.cpp platform/xbox_pad_bridge.cpp platform/input_map.cpp platform/overclock.cpp platform/perf_config.cpp platform/input_script.cpp platform/mem/a64_ldst.cpp
platform/mem/mmio_bus.cpp platform/mem/mmio_fault.cpp platform/mem/posix_fault_host.cpp platform/mem/guest_space.cpp platform/mem/mem_budget.cpp"
# zpack containers under game/ (ADR 0020, ADR 0030 (m)): ZpackVfs and its read-ahead when libzstd is found.
zdef="" zlib=""
for d in /opt/homebrew /usr/local /usr; do
  if [ -f "$d/include/zstd.h" ]; then
    rt_src="$rt_src kshim/zpack_vfs.cpp"
    zdef="-DNGB_HAVE_ZSTD"
    [ "$d" != /usr ] && zdef="$zdef -I$d/include" && zlib="-L$d/lib"
    zlib="$zlib -lzstd"
    echo "host-boot: zpack enabled (libzstd in $d)"
    break
  fi
done
[ -z "$zdef" ] && echo "host-boot: zpack disabled (no zstd.h; brew install zstd)"
# Optional renderer (ADR 0025, --frames): needs Vulkan headers (brew install vulkan-headers molten-vk vulkan-loader) and
# glslangValidator (brew install glslang); the loader is opened at run time, nothing is linked or vendored.
vkinc=""
for d in /opt/homebrew/include /usr/local/include /usr/include; do [ -f "$d/vulkan/vulkan.h" ] && vkinc="-I$d" && break; done
pg_def="" pg_inc="" dk_src=""
if [ -n "$vkinc" ] && command -v glslangValidator >/dev/null 2>&1; then
  gen_pg="$out/obj/pgraph-gen"
  mkdir -p "$gen_pg"
  sh "$src/pgraph/shaders/make_pgraph_frag.sh" "$src/gfx/shaders/uber_combiner.frag" "$src/pgraph/shaders/pgraph_tex.glsl" "$gen_pg/pgraph.frag"
  glslangValidator -V --quiet --vn kPgraphFragSpv -o "$gen_pg/pgraph_frag_spv.h" "$gen_pg/pgraph.frag"
  glslangValidator -V --quiet --vn kPgraphVertSpv -o "$gen_pg/pgraph_vert_spv.h" "$src/pgraph/shaders/pgraph.vert"
  glslangValidator -V --quiet --vn kPgraphFfVertSpv -o "$gen_pg/pgraph_ff_vert_spv.h" "$src/pgraph/shaders/pgraph_ff.vert"
  glslangValidator -V --quiet --vn kPgraphVpVertSpv -o "$gen_pg/pgraph_vp_vert_spv.h" "$src/pgraph/shaders/pgraph_vp.vert"
  sh "$src/pgraph/shaders/make_spec_combiner.sh" "$src/gfx/shaders/uber_combiner.frag" "$gen_pg/spec_combiner.frag"
  sh "$src/pgraph/shaders/make_pgraph_frag.sh" "$gen_pg/spec_combiner.frag" "$src/pgraph/shaders/pgraph_tex.glsl" "$gen_pg/pgraph_spec.frag"
  glslangValidator -V --quiet --vn kPgraphSpecFragSpv -o "$gen_pg/pgraph_spec_frag_spv.h" "$gen_pg/pgraph_spec.frag"
  sh "$src/pgraph/shaders/make_pgraph_bump_frag.sh" "$gen_pg/pgraph.frag" "$src/pgraph/shaders/pgraph_bump.glsl" "$gen_pg/pgraph_bump.frag"
  glslangValidator -V --quiet --vn kPgraphBumpFragSpv -o "$gen_pg/pgraph_bump_frag_spv.h" "$gen_pg/pgraph_bump.frag"
  glslangValidator -V --quiet --vn kOverlayVertSpv -o "$gen_pg/overlay_vert_spv.h" "$src/pgraph/shaders/overlay.vert"
  glslangValidator -V --quiet --vn kOverlayFragSpv -o "$gen_pg/overlay_frag_spv.h" "$src/pgraph/shaders/overlay.frag"
  glslangValidator -V --quiet --vn kFsrVertSpv -o "$gen_pg/fsr_vert_spv.h" "$src/pgraph/shaders/fsr.vert"
  glslangValidator -V --quiet --vn kFsrEasuFragSpv -o "$gen_pg/fsr_easu_frag_spv.h" "$src/pgraph/shaders/fsr_easu.frag"
  glslangValidator -V --quiet --vn kFsrRcasFragSpv -o "$gen_pg/fsr_rcas_frag_spv.h" "$src/pgraph/shaders/fsr_rcas.frag"
  rt_src="$rt_src pgraph/pgraph_tap.cpp pgraph/render_split.cpp pgraph/vk_renderer.cpp pgraph/vk_compositor.cpp pgraph/vk_offscreen.cpp present/presenter.cpp present/overlay_draw.cpp pgraph/host_frames.cpp pgraph/frame_dir.cpp pgraph/frame_capture.cpp gfx/hash.cpp gfx/combiner.cpp
gfx/combiner_glsl.cpp gfx/image.cpp gfx/render_scale.cpp gfx/nv_vertex_program.cpp gfx/nv_texture.cpp gfx/nv_renderer.cpp
gfx/kelvin.cpp gfx/nv_capture.cpp gfx/cache_fs.cpp gfx/pipeline_cache.cpp overlay/png.cpp overlay/raster.cpp overlay/drawlist.cpp overlay/font.cpp overlay/session.cpp
overlay/menu.cpp overlay/menu_view.cpp overlay/overlay.cpp overlay/loc.cpp overlay/pause.cpp overlay/perf_overlay.cpp overlay/frame_hud.cpp
settings/settings.cpp settings/toml_lite.cpp gfx/frame_stats.cpp gfx/frame_pacer.cpp"
  pg_def="-DNGB_HOST_PGRAPH" pg_inc="-I$src/pgraph -I$gen_pg $vkinc"
  echo "host-boot: renderer enabled (--frames)"
  # --renderer dk-shim (docs/research/DEKO3D-SHIM.md): the console's deko3d backend on the host stand-in, the SPIR-V
  # above and stand-in DKSH headers. Harness only; NGB_HOST_DKSHIM=0 leaves it out.
  if [ "${NGB_HOST_DKSHIM:-1}" != 0 ] && command -v python3 >/dev/null 2>&1; then
    glslangValidator -V --quiet --vn kDkshimClearVertSpv -o "$gen_pg/dkshim_clear_vert_spv.h" "$src/pgraph/dkshim/dkshim_clear.vert"
    glslangValidator -V --quiet --vn kDkshimClearFragSpv -o "$gen_pg/dkshim_clear_frag_spv.h" "$src/pgraph/dkshim/dkshim_clear.frag"
    mkdir -p "$gen_pg/dkshim"
    python3 "$out/repo/scripts/gen-dkshim-dksh.py" "$gen_pg/pgraph_spec.frag" "$gen_pg/dkshim"
    dk_src="switch/gfx_dk/dk_renderer.cpp pgraph/dkshim/dkshim.cpp pgraph/dkshim/pgraph_programs.cpp"
    pg_def="$pg_def -DNGB_HOST_DKSHIM"
    echo "host-boot: deko3d stand-in enabled (--renderer dk-shim)"
  fi
else
  echo "host-boot: renderer disabled (no Vulkan headers or glslangValidator)"
fi
inc="$inc $pg_inc"
objs=""
# NGB_RT_JOBS=N compiles the runtime N files at a time (a small VM runs out of memory otherwise); default: all at once.
rt_jobs=${NGB_RT_JOBS:-0} rt_n=0
for s in $rt_src; do
  o="$out/obj/rt/$(echo "$s" | tr '/' '_' | sed 's/\.cpp$/.o/')"
  $CXX -std=c++17 -O2 -g $RT_CFLAGS $zdef $inc -c "$src/$s" -o "$o" &
  objs="$objs $o"
  rt_n=$((rt_n + 1))
  if [ "$rt_jobs" -gt 0 ] && [ $((rt_n % rt_jobs)) -eq 0 ]; then wait; fi
done
# The deko3d stand-in's files: its deko3d.h first on the include path (nothing else includes deko3d.h).
for s in $dk_src; do
  o="$out/obj/rt/$(echo "$s" | tr '/' '_' | sed 's/\.cpp$/.o/')"
  $CXX -std=c++17 -O2 -g $RT_CFLAGS -I$src/pgraph/dkshim -I$gen_pg/dkshim $inc -c "$src/$s" -o "$o" &
  objs="$objs $o"
done
if [ -n "$dk_src" ]; then
  $CXX -std=c++17 -O2 -g $RT_CFLAGS -I$src/pgraph/dkshim -I$gen_pg/dkshim $inc -c "$out/repo/tools/host-boot/dk_shim_backend.cpp" -o "$out/obj/rt/dk_shim_backend.o" &
  objs="$objs $out/obj/rt/dk_shim_backend.o"
fi
$CC -O2 -g -fno-strict-aliasing -fwrapv -w $RT_CFLAGS $geninc $inc -c "$src/recomp_rt/rt_gen_bridge.c" -o "$out/obj/rt/rt_gen_bridge.o" &
# Audio output (ADR 0027): CoreAudio on macOS for --audio-out; --audio-wav works everywhere.
ca_def="" ca_obj="" ca_lib=""
if [ "$(uname -s)" = Darwin ]; then
  ca_def="-DNGB_HOST_COREAUDIO"
  ca_obj="$out/obj/rt/coreaudio_sink.o"
  ca_lib="-framework AudioToolbox -framework CoreFoundation"
  $CXX -std=c++17 -O2 -g $RT_CFLAGS $inc -c "$out/repo/tools/host-boot/coreaudio_sink.cpp" -o "$ca_obj" &
fi
$CXX -std=c++17 -O2 -g $RT_CFLAGS $pg_def $ca_def $inc -I"$out/repo/tools/host-boot" -c "$out/repo/tools/host-boot/main.cpp" -o "$out/obj/rt/main.o" &
wait
# shellcheck disable=SC2086
$CXX $HOST_LDFLAGS -o "$out/ngb-host-boot" $objs "$out/obj/rt/rt_gen_bridge.o" "$out/obj/rt/main.o" "$out"/obj/gen/*.o $ca_obj -lpthread $ca_lib $zlib
echo "host-boot: built $out/ngb-host-boot"
