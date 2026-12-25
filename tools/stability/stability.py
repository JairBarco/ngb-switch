#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Unattended stability suite for the host harness (ADR 0038). No LLM, no network, standard library only.

Picks scenes from scenes.json with a seeded RNG, runs the lifted game in tools/host-boot through each scene's
scripted route (existing input-script system) with seeded random in-scene input, and writes one compact report plus
failure artefacts under ~/ngb-local/stability/<run>/. Everything frame-time related is a proxy, console unconfirmed.
Game data, frames and saves stay under ~/ngb-local; nothing here writes into a checkout.
"""
import argparse, bisect, glob, hashlib, json, os, random, re, shutil, signal, subprocess, sys, tempfile, time, zlib

HOME = os.path.expanduser("~")
LOCAL = os.path.join(HOME, "ngb-local")
HERE = os.path.dirname(os.path.abspath(__file__))
PROXY = "proxy, console unconfirmed"
FUZZ_PRESS = ["a", "b", "x", "y", "up", "down", "left", "right", "lt", "rt",
              "lx-", "lx+", "ly-", "ly+", "rx-", "rx+", "ry-", "ry+"]


REPO_ROOT = os.path.realpath(os.path.join(HERE, "..", ".."))
_ALLOWED_ROOTS = tuple(os.path.realpath(r) for r in (HOME, REPO_ROOT, tempfile.gettempdir(), "/tmp"))  # NOSONAR read-only allow-list of roots, nothing is created in them


def checked_path(p):
    """The one place a CLI-supplied path is validated: real absolute path, no NUL, under the home folder, the
    checkout or the temp folder. Raises SystemExit otherwise (behaviour for normal paths is unchanged)."""
    if not isinstance(p, str) or not p.strip() or "\0" in p:
        raise SystemExit("stability: empty or invalid path")
    rp = os.path.realpath(os.path.expanduser(p))
    if not any(rp == r or rp.startswith(r + os.sep) for r in _ALLOWED_ROOTS):
        raise SystemExit("stability: %s is outside the home, checkout and temp folders" % rp)
    return rp


# ---------------------------------------------------------------- scene selection
def load_scenes(path=None):
    with open(checked_path(path or os.path.join(HERE, "scenes.json"))) as f:  # NOSONAR validated by checked_path
        return json.load(f)


def pick_scenes(cfg, seed, k, budget_s):
    """Seeded picker: one scene per category first (shuffled), then the rest; stops at k scenes or when the
    estimated wall time (a run group, i.e. route plus harness options, shared by several windows is paid once) exceeds
    the budget."""
    rng = random.Random(seed)
    ready = [s for s in cfg["scenes"] if s["status"] == "ready"]
    rng.shuffle(ready)
    chosen, seen_cat, rest = [], set(), []
    for s in ready:
        if s["category"] in seen_cat:
            rest.append(s)
        else:
            seen_cat.add(s["category"])
            chosen.append(s)
    order = chosen + rest
    picked, routes, cost = [], {}, 0
    for s in order:
        if len(picked) >= k:
            break
        key = group_key(s)
        extra = max(0, s["est_wall_s"] - routes.get(key, 0))
        if picked and cost + extra > budget_s:
            continue
        routes[key] = max(routes.get(key, 0), s["est_wall_s"])
        cost += extra
        picked.append(s)
    return picked


def group_key(s):
    """Scenes with the same route and harness options share one harness run."""
    return (s["route"], " ".join(s.get("harness_args", [])))


def run_order(picked):
    """Run groups cheapest first, so a long scene (the real-time game-speed run) cannot starve the short menu and
    movie windows of the quick budget."""
    groups = {}
    for s in picked:
        groups.setdefault(group_key(s), []).append(s)
    return sorted(groups.items(), key=lambda kv: (max(s["est_wall_s"] for s in kv[1]), kv[0]))


def fuzz_script(rng, scene, start_s, end_s):
    """Seeded random presses over the scene's window: one every 0.4 to 1.5 s, held 100 to 600 ms.
    fuzz_exclude drops controls from the pool: a menu or movie window must not confirm, skip or start a new game
    by chance, or the frames it judges depend on the seed rather than on the build (rc13: any face button skips the
    intro movie, and A or start on the title opens the first-boot "Unable to load game settings" notice on an empty
    save, then New Game's black caption screens; all of them read as solid frames)."""
    drop = set(scene.get("fuzz_exclude", []))
    pool = [c for c in list(FUZZ_PRESS) + list(scene.get("fuzz_extra", [])) if c not in drop]
    lines, t = [], start_s * 1000 + rng.randint(0, 400)
    while t < end_s * 1000:
        c = rng.choice(pool)
        if rng.random() < 0.25:
            c += "+" + rng.choice([b for b in FUZZ_PRESS if b not in drop])
        lines.append("%d %d %s" % (t, rng.randint(100, 600), c))
        t += rng.randint(400, 1500)
    return "\n".join(lines) + "\n"


def find_route(name):
    for d in sorted(glob.glob(os.path.join(LOCAL, "input*"))):
        p = os.path.join(d, name)
        if os.path.isfile(p):
            return p
    return None


# ---------------------------------------------------------------- harness discovery and run root
def find_binary(explicit=None):
    if explicit:
        return explicit
    best = None
    for p in glob.glob(os.path.join(LOCAL, "host-boot*", "ngb-host-boot")):
        try:
            with open(p, "rb") as f:
                if b"--frame-log" not in f.read():
                    continue
        except OSError:
            continue
        if best is None or os.path.getmtime(p) > os.path.getmtime(best):
            best = p
    return best


def file_sha256(path):
    h = hashlib.sha256()
    with open(checked_path(path), "rb") as f:  # NOSONAR validated by checked_path
        for b in iter(lambda: f.read(1 << 20), b""):
            h.update(b)
    return h.hexdigest()


def find_root(explicit=None):
    cands = [explicit] if explicit else sorted(glob.glob(os.path.join(LOCAL, "host-boot*", "root")))
    for r in cands:
        if r and os.path.isfile(os.path.join(r, "game", "default.xbe")):
            return r
    return None


def make_run_root(base, dest, save_profile):
    """Per-run root: the game dir linked (read only use), the cache copied, saves from a profile or empty."""
    os.makedirs(dest)  # NOSONAR validated by checked_path
    os.symlink(os.path.realpath(os.path.join(base, "game")), os.path.join(dest, "game"))  # NOSONAR validated by checked_path
    if os.path.isdir(os.path.join(base, "cache")):
        shutil.copytree(os.path.join(base, "cache"), os.path.join(dest, "cache"), symlinks=True)
    sd = os.path.join(dest, "saves")
    if save_profile:
        src = os.path.join(LOCAL, "stability", "saves", save_profile)
        if not os.path.isdir(src):
            raise SystemExit("save profile %s not found under %s" % (save_profile, os.path.dirname(src)))
        shutil.copytree(src, sd)
    else:
        os.makedirs(os.path.join(sd, "TDATA"))  # NOSONAR validated by checked_path
        os.makedirs(os.path.join(sd, "UDATA"))  # NOSONAR validated by checked_path


def harvest_save(root, name):
    """Copies a harness root's saves to ~/ngb-local/stability/saves/<name> (local only; may hold the founder's saves)."""
    dst = os.path.join(LOCAL, "stability", "saves", name)
    if os.path.exists(dst):
        raise SystemExit("%s exists" % dst)
    shutil.copytree(os.path.join(root, "saves"), dst)
    print("saved profile", dst)


# ---------------------------------------------------------------- PNG and frame sanity
def read_png(path):
    """(w, h, bpp, rows) of an 8-bit RGB/RGBA non-interlaced PNG; rows are bytearrays without the filter byte."""
    with open(path, "rb") as f:
        d = f.read()
    if d[:8] != b"\x89PNG\r\n\x1a\n":
        raise ValueError("not a PNG")
    pos, idat, w = 8, [], None
    while pos < len(d):
        n = int.from_bytes(d[pos:pos + 4], "big")
        t = d[pos + 4:pos + 8]
        body = d[pos + 8:pos + 8 + n]
        if t == b"IHDR":
            w, h, depth, ctype, _, _, inter = int.from_bytes(body[:4], "big"), int.from_bytes(body[4:8], "big"), body[8], body[9], body[10], body[11], body[12]
            if depth != 8 or ctype not in (2, 6) or inter:
                raise ValueError("unsupported PNG (need 8-bit RGB/RGBA, not interlaced)")
        elif t == b"IDAT":
            idat.append(body)
        pos += 12 + n
    bpp = 3 if ctype == 2 else 4
    raw = zlib.decompress(b"".join(idat))
    stride = w * bpp
    rows, prev = [], bytearray(stride)
    for y in range(h):
        o = y * (stride + 1)
        ft, cur = raw[o], bytearray(raw[o + 1:o + 1 + stride])
        if ft == 1:
            for i in range(bpp, stride):
                cur[i] = (cur[i] + cur[i - bpp]) & 255
        elif ft == 2:
            for i in range(stride):
                cur[i] = (cur[i] + prev[i]) & 255
        elif ft == 3:
            for i in range(stride):
                cur[i] = (cur[i] + (((cur[i - bpp] if i >= bpp else 0) + prev[i]) >> 1)) & 255
        elif ft == 4:
            for i in range(stride):
                a = cur[i - bpp] if i >= bpp else 0
                b = prev[i]
                c = prev[i - bpp] if i >= bpp else 0
                p = a + b - c
                pa, pb, pc = abs(p - a), abs(p - b), abs(p - c)
                cur[i] = (cur[i] + (a if pa <= pb and pa <= pc else b if pb <= pc else c)) & 255
        rows.append(cur)
        prev = cur
    return w, h, bpp, rows


def frame_stats(w, h, bpp, rows, step=3):
    """Simple image stats on a pixel lattice: mean and stddev of luma, share of the most common colour, number of
    distinct 4-bit colours, mean horizontal neighbour difference (noise)."""
    n = s = s2 = 0
    cols, diff, nd = {}, 0, 0
    for y in range(0, h, step):
        r = rows[y]
        last = None
        for x in range(0, w, step):
            i = x * bpp
            R, G, B = r[i], r[i + 1], r[i + 2]
            l = (R * 299 + G * 587 + B * 114) // 1000
            n += 1
            s += l
            s2 += l * l
            k = (R >> 4) << 8 | (G >> 4) << 4 | (B >> 4)
            cols[k] = cols.get(k, 0) + 1
            if last is not None:
                diff += abs(l - last)
                nd += 1
            last = l
    mean = s / n
    return {"mean": mean, "std": max(0.0, s2 / n - mean * mean) ** 0.5, "top_share": max(cols.values()) / n,
            "colors": len(cols), "noise": diff / max(nd, 1)}


def frame_flags(st):
    f = []
    if st["top_share"] >= 0.999:
        f.append("blank")
    elif st["top_share"] >= 0.98:
        f.append("solid")
    if st["mean"] < 3 and st["std"] < 3:
        f.append("black")
    if st["colors"] > 2800 and st["noise"] > 40:
        f.append("garbage")
    return f


def ahash(w, h, bpp, rows):
    """8x8 average hash of the luma: a tolerant fingerprint for the optional goldens (hash only, no pixels kept)."""
    g = []
    for by in range(8):
        for bx in range(8):
            r = rows[(by * h) // 8 + h // 16]
            i = ((bx * w) // 8 + w // 16) * bpp
            g.append((r[i] * 299 + r[i + 1] * 587 + r[i + 2] * 114) // 1000)
    m = sum(g) / 64
    return "%016x" % sum(1 << i for i, v in enumerate(g) if v >= m)


# ---------------------------------------------------------------- frame cost model (proxy)
def pct(v, p):
    if not v:
        return 0.0
    v = sorted(v)
    return v[min(len(v) - 1, int(round(p / 100.0 * (len(v) - 1))))]


CAPTURE_OTHER_NS = 400_000_000   # other threads' CPU in one vblank that no frame costs: the suite's own capture work
CAPTURE_GUEST_NS = 20_000_000    # ... while the guest thread itself did a normal frame's work


def is_capture_vblank(guest_ns, other_ns, flips=None, windows=()):
    """True for a vblank whose process CPU is the suite's own capture work (PNG dump, CPU reference-diff window), not a
    frame cost: the harness's frame log sums every thread, so a dump or a ref-diff in the interval shows as a 1-2 s 'frame'
    while the guest used 6-7 ms (chapter1-walk at 250 s: 17.8 s, a measurement artefact; a traced realtime run had no
    stall). `windows` are (lo, hi) guest flip numbers of the scene's refdiff_flips, with the two flips after as slack."""
    if flips is not None and any(lo <= flips <= hi + 2 for lo, hi in windows):
        return True
    return other_ns > CAPTURE_OTHER_NS and guest_ns < CAPTURE_GUEST_NS


def parse_flip_windows(spec):
    """"15000-15002,15600-15602" -> [(15000, 15002), (15600, 15602)]; empty or unparsable -> []."""
    out = []
    for part in (spec or "").split(","):
        a, _, b = part.strip().partition("-")
        if a.isdigit():
            out.append((int(a), int(b) if b.isdigit() else int(a)))
    return out


def frame_cost(csv_path, lo_ms, hi_ms, scale, flip_windows=()):
    """Per-vblank estimated frame ms = (guest-thread CPU + the other threads' CPU, i.e. render, audio, pusher) x scale
    (ADR 0021 proxy: host ms x 10 for a Cortex-A57). Also the sum of consecutive vblank pairs for the 33.3 ms case.
    Vblanks that carry the suite's own capture work (is_capture_vblank) are left out and counted in "capture_excluded"."""
    est, at = [], []
    excluded = 0
    try:
        with open(csv_path) as f:  # NOSONAR validated by checked_path
            next(f, None)
            for line in f:
                p = line.strip().split(",")
                if len(p) < 3:  # the harness appends wall_ns, gs_frames, ... after the first three columns
                    continue
                g_ms, g, pr = int(p[0]), int(p[1]), int(p[2])
                if lo_ms <= g_ms <= hi_ms:
                    flips = int(p[6]) if len(p) >= 7 and p[6].isdigit() else None
                    if is_capture_vblank(g, max(0, pr - g), flips, flip_windows):
                        excluded += 1
                        continue
                    est.append((g + max(0, pr - g)) / 1e6 * scale)
                    at.append(g_ms)
    except OSError:
        pass
    if len(est) < 10:
        return None
    pairs = [est[i] + est[i + 1] for i in range(0, len(est) - 1, 2)]
    p50 = pct(est, 50)
    spikes = [i for i, v in enumerate(est) if v > 16.7 and v > 3 * p50]
    worst = max(range(len(est)), key=lambda i: est[i])
    return {"n": len(est), "p50": p50, "p95": pct(est, 95), "p99": pct(est, 99), "max": est[worst],
            "worst_at_s": at[worst] / 1000.0, "over_16": 100.0 * sum(v > 16.7 for v in est) / len(est),
            "over_33_pairs": 100.0 * sum(v > 33.3 for v in pairs) / max(len(pairs), 1), "spikes": len(spikes),
            "capture_excluded": excluded}


def frame_flip(path):
    """Flip number of a frame file (frame_NNNNNN.png: the renderer runs from boot, so it counts the guest's flips)."""
    m = re.search(r"frame_(\d+)\.png$", path)
    return int(m.group(1)) if m else -1


def flip_clock(csv_path, rep):
    """Flip number -> guest seconds: the frame log's flips column where it covers the flip (eight-column logs), else
    the run's mean flip rate (nv2a flips over guest_ms)."""
    pts = []
    try:
        with open(csv_path) as f:  # NOSONAR validated by checked_path
            next(f, None)
            for line in f:
                p = line.strip().split(",")
                if len(p) >= 7 and p[0].isdigit() and p[6].isdigit():
                    pts.append((int(p[6]), int(p[0])))
    except OSError:
        pass
    rate = rep.get("flips", 0) / max(rep.get("guest_ms", 0), 1)   # flips per guest ms

    def to_s(n):
        if pts and pts[0][0] <= n <= pts[-1][0]:
            i = bisect.bisect_left(pts, (n, -1))
            return pts[i][1] / 1000.0
        return n / rate / 1000.0 if rate > 0 else -1.0
    return to_s


# ---------------------------------------------------------------- report parsing
def kv(line):
    return dict(t.split("=", 1) for t in line.split() if "=" in t)


def parse_report(text):
    r = {"end": "?", "flags": []}
    for line in text.splitlines():
        if line.startswith("stage="):
            d = kv(line)
            r["end"], r["stage"], r["guest_ms"] = d.get("end", "?"), d.get("stage", "?"), int(d.get("guest_ms", 0) or 0)
            r["first_unimplemented"] = d.get("first_unimplemented", "-")
        elif line.startswith("pgraph: frames="):
            # only the summary line: the later "pgraph: ..." detail lines used to overwrite it, so texture and
            # vertex-fetch failures were never flagged
            r["pg"] = {k: int(v) for k, v in kv(line).items() if v.isdigit()}
            m = re.search(r"non_empty=(\d+)/(\d+)", line)
            if m:
                r["pg"]["non_empty"], r["pg"]["inspected"] = int(m.group(1)), int(m.group(2))
        elif line.startswith("nv2a:"):
            d = kv(line)
            if d.get("flips", "").isdigit():
                r["flips"] = int(d["flips"])
        elif line.startswith("mem:"):
            m = re.search(r"total_peak_mib=([\d.]+)", line)
            if m:
                r["ledger_peak_mib"] = float(m.group(1))
            r["ledger"] = line
        elif line.startswith("mem_host:"):
            d = kv(line)
            r["footprint_peak_mib"] = float(d.get("footprint_peak_mib", 0))
        elif line.startswith("game_speed:"):
            # ADR 0040: logic ticks per wall second / 60 over the run (1.0 = real time)
            d = kv(line)
            r["game_speed"] = float(d.get("speed", 0) or 0)
            r["game_speed_mode"] = d.get("mode", "?")
        elif line.startswith("audio:"):
            d = kv(line)
            r["audio_dropped"] = int(d.get("dropped", 0))
            r["audio_max_block_ms"] = float(d.get("max_block_ms", 0))
    return r


REFDIFF_FLAG = 8.0
VK_ERR = re.compile(r"VUID-|Validation Error|VK_ERROR_|VK_ERROR|device lost|DEVICE_LOST", re.I)


def vk_layer_available():
    for d in ("/opt/homebrew/share/vulkan/explicit_layer.d", "/usr/local/share/vulkan/explicit_layer.d"):
        if glob.glob(os.path.join(d, "*validation*")):
            return True
    return False


# ---------------------------------------------------------------- one route run (several scene windows)
def run_group(opts, route, scenes, rng_seed, gdir, base_root, budget_left_s):
    os.makedirs(gdir)  # NOSONAR validated by checked_path
    rng = random.Random(rng_seed)
    lo = min(s["start_s"] for s in scenes)
    hi = max(s["start_s"] + opts.dur(s) for s in scenes)
    script = open(find_route(route)).read().rstrip("\n") + "\n# stability fuzz (seed %d)\n" % rng_seed
    seeds = {}
    for s in scenes:
        seeds[s["id"]] = rng.randint(1, 2 ** 31)
        script += fuzz_script(random.Random(seeds[s["id"]]), s, s["start_s"], s["start_s"] + opts.dur(s))
    spath = os.path.join(gdir, "input.txt")
    with open(spath, "w") as f:  # NOSONAR validated by checked_path
        f.write(script)
    root = os.path.join(gdir, "root")
    make_run_root(base_root, root, scenes[0].get("save"))
    frames, flog = os.path.join(gdir, "frames"), os.path.join(gdir, "frame-log.csv")
    wall = max(60, int(min(budget_left_s, max(s["est_wall_s"] for s in scenes) * 3)))
    cmd = ["nice", "-n", "19", opts.binary, "--xbe", os.path.join(root, "game", "default.xbe"), "--root", root,
           "--time-limit-ms", str(int(hi * 1000 + 500)), "--log", os.path.join(gdir, "harness.log"),
           "--console-memory", "--deterministic-capture", "--input-script", spath,
           # The renderer runs from boot: started mid-run (--frames-from-ms) it misses the texture uploads and the
           # Kelvin/DMA state set before, and every frame after is blank (0 textures, vertex-fetch failures).
           "--frames", "30", "--frames-dir", frames,
           "--frame-log", flog, "--frame-log-from-ms", str(int(lo * 1000)),
           "--mem-sample-ms", "1000", "--audio-timeline", os.path.join(gdir, "audio.csv"),
           "--wall-limit-s", str(wall), "--crash-handler"]
    # Scene-specific harness options (e.g. the ADR 0040 game-speed scene: real-time vblank, a per-flip throttle standing
    # in for the console's frame cost, the controller on). Scenes with options run in their own group.
    cmd += list(scenes[0].get("harness_args", []))
    env = dict(os.environ)
    # GPU-versus-CPU-reference image diff (host_frames.cpp, local only): flip windows of the scenes that ask for it.
    wins = [s["refdiff_flips"] for s in scenes if s.get("refdiff_flips")]
    if wins:
        env["NGB_PGRAPH_REF_DIFF"] = ",".join(wins)
        env["NGB_PGRAPH_REF_EVERY"] = "3"
    if vk_layer_available():
        env["VK_LOADER_LAYERS_ENABLE"] = "*validation*"
    t0 = time.time()
    with open(os.path.join(gdir, "report.txt"), "w") as out, open(os.path.join(gdir, "stderr.txt"), "w") as err:  # NOSONAR validated by checked_path
        p = subprocess.Popen(cmd, stdout=out, stderr=err, env=env, cwd=gdir, start_new_session=True)
        try:
            rc = p.wait(timeout=wall + 60)
        except subprocess.TimeoutExpired:
            os.killpg(p.pid, signal.SIGKILL)
            rc = "hang-killed"
    took = time.time() - t0
    rep = parse_report(open(os.path.join(gdir, "report.txt")).read())  # NOSONAR validated by checked_path
    stderr = open(os.path.join(gdir, "stderr.txt"), errors="replace").read()  # NOSONAR validated by checked_path
    return {"rc": rc, "wall_s": took, "rep": rep, "stderr": stderr, "frames": frames, "flog": flog, "lo": lo, "hi": hi,
            "seeds": seeds, "validation": vk_layer_available()}


def judge(opts, g, scene, gdir, sdir):
    """Result, flags and artefacts for one scene window of a group run."""
    flags, fails, rep = [], [], g["rep"]
    os.makedirs(sdir, exist_ok=True)  # NOSONAR validated by checked_path
    rc = g["rc"]
    if rc == "hang-killed" or rc == 4:
        fails.append("hang/watchdog")
    elif rc != 0:
        fails.append("crash(rc=%s)" % rc)
    if rep["end"] not in ("time-limit", "?") and not fails:
        fails.append("end=" + rep["end"])
    if rep["end"] == "?" and not fails:
        fails.append("no report")
    pg = rep.get("pg", {})
    for k in ("texture_failures", "vertex_fetch_failures", "flip_timeouts"):
        if pg.get(k):
            flags.append("%s=%d" % (k, pg[k]))
    if pg.get("draws") and not pg.get("textures"):
        flags.append("textures=0")
    verr = [l for l in g["stderr"].splitlines() if VK_ERR.search(l)]
    if verr:
        (fails if g["validation"] else flags).append("vk-errors=%d" % len(verr))
    # Reference diff lines: "[refdiff] flip=N ... mean=X". A mean above REFDIFF_FLAG (8 of 255 per channel) is flagged for a
    # look at the diff images in the frame directory (never a failure: edges at scale 1.5, a fade over a state-only start).
    if scene.get("refdiff_flips"):
        means = [float(m) for m in re.findall(r"\[refdiff\] flip=\d+ .*? mean=([0-9.]+)", g["stderr"])]
        if not means:
            flags.append("refdiff-no-samples")
        elif max(means) > REFDIFF_FLAG:
            flags.append("refdiff-mean=%.1f(n=%d)" % (max(means), len(means)))
    if not g["validation"]:
        flags.append("no-vk-validation-layer")
    # frame sanity on up to 12 frames spread over this scene's window
    to_s = flip_clock(g["flog"], rep)
    mine = [f for f in sorted(glob.glob(os.path.join(g["frames"], "frame_*.png")))  # NOSONAR validated by checked_path
            if scene["start_s"] <= to_s(frame_flip(f)) <= scene["start_s"] + opts.dur(scene)]
    step = max(1, len(mine) // 12)
    bad, first_bad, hashes = 0, None, []
    for f in mine[::step][:12]:
        try:
            w, h, bpp, rows = read_png(f)
        except Exception as e:  # unreadable frame is itself a finding
            bad += 1
            first_bad = first_bad or (f, ["unreadable:%s" % e])
            continue
        fl = frame_flags(frame_stats(w, h, bpp, rows))
        hashes.append(ahash(w, h, bpp, rows))
        if fl:
            bad += 1
            first_bad = first_bad or (f, fl)
    checked = len(mine[::step][:12])
    if checked == 0:
        flags.append("no-frames")
    elif bad:
        (fails if bad * 2 >= checked else flags).append("bad-frames=%d/%d(%s)" % (bad, checked, ",".join(first_bad[1])))
        shutil.copy(first_bad[0], os.path.join(sdir, "first-bad-frame.png"))
    # goldens: hash only, kept outside the repo, informational
    gold = opts.goldens
    if hashes and gold is not None:
        cur = hashes[-1]
        old = gold.get(scene["id"])
        if old is None or opts.update_goldens:
            gold[scene["id"]] = cur
        elif bin(int(old, 16) ^ int(cur, 16)).count("1") > 12:
            flags.append("golden-differs")
    cost = frame_cost(g["flog"], scene["start_s"] * 1000, (scene["start_s"] + opts.dur(scene)) * 1000, opts.scale,
                      parse_flip_windows(scene.get("refdiff_flips")))
    if cost:
        if cost["p99"] > 33.3:
            flags.append("p99>33.3ms")
        elif cost["p95"] > 16.7:
            flags.append("p95>16.7ms")
        if cost["spikes"]:
            flags.append("spikes=%d" % cost["spikes"])
    else:
        flags.append("no-frame-log")
    mem = rep.get("ledger_peak_mib")
    if mem is not None and mem > opts.mem_budget:
        fails.append("mem>%d MiB" % opts.mem_budget)
    elif mem is not None and mem > 0.9 * opts.mem_budget:
        flags.append("mem>90%")
    if scene.get("min_game_speed") is not None:
        sp = rep.get("game_speed")
        if sp is None:
            fails.append("no game_speed line")
        elif sp < scene["min_game_speed"]:
            fails.append("game-speed=%.0f%%<%.0f%%" % (sp * 100, scene["min_game_speed"] * 100))
    if rep.get("audio_dropped"):
        flags.append("audio-dropped=%d" % rep["audio_dropped"])
    if rep.get("audio_max_block_ms", 0) * opts.scale > 5.0:
        flags.append("audio-mix>5ms(proxy)")
    for tail_name in ("stderr.txt", "harness.log"):
        src = os.path.join(gdir, tail_name)
        if (fails or flags) and os.path.exists(src):
            with open(src, errors="replace") as f, open(os.path.join(sdir, tail_name + ".tail"), "w") as o:  # NOSONAR validated by checked_path
                o.writelines(f.readlines()[-60:])
    if verr:
        with open(os.path.join(sdir, "vk-errors.txt"), "w") as o:  # NOSONAR validated by checked_path
            o.write("\n".join(verr[:200]))
    return {"id": scene["id"], "category": scene["category"], "seed": g["seeds"][scene["id"]],
            "result": "FAIL" if fails else ("WARN" if flags else "PASS"), "fails": fails, "flags": flags,
            "cost": cost, "mem_mib": mem, "footprint_mib": rep.get("footprint_peak_mib"), "wall_s": g["wall_s"]}


# ---------------------------------------------------------------- report
def write_report(out, seed, mode, cfg, picked, rows, notes, started):
    ran = {r["id"] for r in rows}
    L = ["# Stability run %s" % os.path.basename(out), "",
         "seed=%d mode=%s scenes=%d/%d wall=%.0f min. All frame-time numbers: %s (guest + render-thread CPU x A57 scale)."
         % (seed, mode, len(rows), len(picked), (time.time() - started) / 60, PROXY), ""]
    L += notes
    L += ["", "| scene | seed | result | worst frame ms (p50/p95/p99/max) | mem MiB (ledger/host) | flags |", "|---|---|---|---|---|---|"]
    for r in rows:
        c = r["cost"]
        ft = "%.1f/%.1f/%.1f/**%.1f** @%.0fs" % (c["p50"], c["p95"], c["p99"], c["max"], c["worst_at_s"]) if c else "n/a"
        mem = "%s/%s" % ("%.0f" % r["mem_mib"] if r["mem_mib"] is not None else "n/a",
                         "%.0f" % r["footprint_mib"] if r["footprint_mib"] else "n/a")
        L.append("| %s | %d | %s | %s | %s | %s |" % (r["id"], r["seed"], r["result"], ft, mem,
                                                        ", ".join(r["fails"] + r["flags"]) or "-"))
    L += ["", "Frame budget columns: share of vblanks over 16.7 ms and of vblank pairs over 33.3 ms (%s):" % PROXY, ""]
    for r in rows:
        if r["cost"]:
            L.append("- %s: %.1f %% over 16.7 ms, %.1f %% of pairs over 33.3 ms, %d spikes, %d vblanks%s" % (
                r["id"], r["cost"]["over_16"], r["cost"]["over_33_pairs"], r["cost"]["spikes"], r["cost"]["n"],
                ", %d capture vblanks left out" % r["cost"]["capture_excluded"] if r["cost"].get("capture_excluded") else ""))
    gaps = [s for s in cfg["scenes"] if s["status"] != "ready"]
    L += ["", "Coverage gaps (no local route or save profile yet): " + (", ".join("%s[%s]" % (s["id"], s["category"]) for s in gaps) or "none"),
          "Not measured on the harness: texture evictions (no counter), audio underruns on a device (mix cost proxy only), NaN in frames (8-bit PNG).",
          "", "Failure artefacts: `%s/<scene>/` (first-bad-frame.png, *.tail, vk-errors.txt). Triage: read this summary and the FAIL rows only." % out]
    text = "\n".join(L) + "\n"
    with open(os.path.join(out, "report.md"), "w") as f:  # NOSONAR validated by checked_path
        f.write(text)
    with open(os.path.join(out, "report.json"), "w") as f:  # NOSONAR validated by checked_path
        json.dump({"seed": seed, "mode": mode, "rows": rows}, f, indent=1)
    return text


def disk_ok(min_gb=15):
    st = os.statvfs("/")
    return st.f_bavail * st.f_frsize / 2 ** 30 >= min_gb


def main(argv):
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--seed", type=int, default=None)
    ap.add_argument("--scenes", type=int, default=None)
    ap.add_argument("--budget-minutes", type=float, default=None)
    ap.add_argument("--quick", action="store_true")
    ap.add_argument("--full", action="store_true")
    ap.add_argument("--plan", action="store_true", help="print the picked scenes and exit")
    ap.add_argument("--bin")
    ap.add_argument("--root")
    ap.add_argument("--scenes-file")
    ap.add_argument("--a57-scale", type=float, default=10.0)
    ap.add_argument("--mem-budget-mib", type=int, default=1403, help="planned application-mode total (MEMORY_BUDGET.md)")
    ap.add_argument("--update-goldens", action="store_true")
    ap.add_argument("--no-goldens", action="store_true")
    ap.add_argument("--clean", action="store_true",
                    help="run ~/ngb-local/clean.sh before the suite (off by default: never clean shared inputs unasked)")
    ap.add_argument("--harvest-save", nargs=2, metavar=("ROOT", "NAME"))
    a = ap.parse_args(argv)
    a.bin, a.root, a.scenes_file = (checked_path(v) if v else v for v in (a.bin, a.root, a.scenes_file))
    if a.harvest_save:
        a.harvest_save = [checked_path(a.harvest_save[0]), os.path.basename(a.harvest_save[1])]
        harvest_save(*a.harvest_save)
        return 0
    full = a.full and not a.quick
    mode = "full" if full else "quick"
    k = a.scenes or (99 if full else 5)
    budget_min = a.budget_minutes or (120 if full else 10)
    seed = a.seed if a.seed is not None else random.SystemRandom().randint(1, 2 ** 31)
    cfg = load_scenes(a.scenes_file)
    picked = pick_scenes(cfg, seed, k, budget_min * 90)  # planning slack: est_wall_s are guesses; the run loop enforces the budget
    if a.plan:
        print("seed=%d mode=%s" % (seed, mode))
        for s in picked:
            print("%-20s %-14s route=%s window=%ds+%ds" % (s["id"], s["category"], s["route"], s["start_s"], s["dur_s"]))
        return 0
    if not disk_ok():
        print("stability: less than 15 GB free, stopping")
        return 3
    if os.path.exists(os.path.join(LOCAL, ".rc4-build.lock")):
        print("stability: ~/ngb-local/.rc4-build.lock exists (a build is running); no heavy run")
        return 3
    binary, base = find_binary(a.bin), find_root(a.root)
    if not binary or not base:
        print("stability: no harness binary with --frame-log, or no root with game/default.xbe (build one with tools/host-boot/build.sh)")
        return 3
    if a.clean and os.path.isfile(os.path.join(LOCAL, "clean.sh")):
        subprocess.call(["bash", os.path.join(LOCAL, "clean.sh")], stdout=subprocess.DEVNULL)
    out = os.path.join(LOCAL, "stability", time.strftime("%Y%m%d-%H%M%S") + "-s%d" % seed)
    os.makedirs(out)  # NOSONAR validated by checked_path
    gpath = os.path.join(LOCAL, "stability", "goldens.json")
    gold = None
    if not a.no_goldens:
        try:
            gold = json.load(open(gpath))
        except (OSError, ValueError):
            gold = {}

    class O:  # shared options for the helpers
        pass
    o = O()
    o.binary, o.scale, o.mem_budget, o.goldens, o.update_goldens = binary, a.a57_scale, a.mem_budget_mib, gold, a.update_goldens
    o.dur = lambda s: s["dur_s"]
    started = time.time()
    rows, notes = [], ["harness: `%s` (`%s`, sha256 %s), root: `%s`" % (
        os.path.basename(os.path.dirname(binary)), binary, file_sha256(binary)[:16], os.path.basename(os.path.dirname(base)))]
    if not a.bin:
        notes.append("harness picked as the newest ~/ngb-local/host-boot*/ngb-host-boot: pass --bin to test a given build")
    if not vk_layer_available():
        notes.append("Vulkan validation layer not installed: VK errors are counted from stderr only, not validated.")
    order = run_order(picked)
    keys = sorted(k for k, _ in order)
    for key, scenes in order:
        route = key[0]
        gi = keys.index(key)   # the group's index in key order: its fuzz seed does not depend on the run order
        left = budget_min * 60 - (time.time() - started)
        need = max(s["est_wall_s"] for s in scenes)
        if rows and (left < 60 or left < need):
            # skipped, not started: a run cut by the budget's wall limit would read as a hang
            notes.append("budget exhausted (%d s left, about %d s needed): skipped %s"
                         % (left, need, ", ".join(s["id"] for s in scenes)))
            continue
        if not find_route(route):
            notes.append("route %s missing under ~/ngb-local/input*: skipped %s" % (route, ", ".join(s["id"] for s in scenes)))
            continue
        gdir = os.path.join(out, "_run-%d" % gi)
        g = run_group(o, route, scenes, seed * 31 + gi, gdir, base, left)
        for s in scenes:
            rows.append(judge(o, g, s, gdir, os.path.join(out, s["id"])))
        shutil.rmtree(g["frames"], ignore_errors=True)   # game-derived frames: only the first bad frame is kept
        shutil.rmtree(os.path.join(gdir, "root"), ignore_errors=True)
    if gold is not None:
        json.dump(gold, open(gpath, "w"), indent=1)
    print(write_report(out, seed, mode, cfg, picked, rows, notes, started))
    print("report:", os.path.join(out, "report.md"))
    return 1 if any(r["result"] == "FAIL" for r in rows) else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
