"""Command line: `tools/ngb <command>` (or `PYTHONPATH=tools python3 -m ngbtool`)."""
from __future__ import annotations

import argparse
import json
import os
import sys
from typing import List, Optional

from . import (annotations, bind_imports, build, doctor, fetch, icallsites, inputs, install, ioprefetch, known_hashes,
               package, paths, pgo, pkgverify, profile, recipe_record, smoke, xbe, xiso)

REPO_ROOT = paths.REPO_ROOT
DEFAULT_HASHES = os.path.join(REPO_ROOT, "docs", "known-hashes.md")


def cmd_xbe_info(a) -> int:
    try:
        data = inputs.classify(a.path).read_xbe()
        info = xbe.summary(xbe.parse(data))
    except (OSError, xbe.XbeError, xiso.XisoError, inputs.InputError) as e:
        print("error: %s" % e, file=sys.stderr)
        return 2
    if a.json:
        print(json.dumps(info, indent=2))
        return 0
    c = info["certificate"]
    print("title     %s  %r  regions=%s  version=%d  disc=%d"
          % (c["title_id"], c["title_name"], ",".join(c["regions"]) or "-", c["version"], c["disc_number"]))
    print("build     %s  base=%s  entry=%s  kernel thunks=%s"
          % (info["build"], info["base_address"], info["entry_point"], info["kernel_thunk_addr"]))
    print("sections  %d" % len(info["sections"]))
    for s in info["sections"]:
        print("  %-10s va=%s vsize=%-9d raw=%-8s rsize=%-9d %s"
              % (s["name"], s["va"], s["virtual_size"], s["raw_offset"], s["raw_size"],
                 "code" if s["executable"] else "data"))
    print("libraries %s" % (", ".join(info["libraries"]) or "-"))
    print("kernel    %d ordinal import(s)" % len(info["kernel_imports"]))
    return 0


def cmd_verify_input(a) -> int:
    try:
        entries = known_hashes.load(a.hashes)
    except (OSError, ValueError) as e:
        print("error: cannot read the known-hashes list %s: %s" % (a.hashes, e), file=sys.stderr)
        return known_hashes.ERROR
    try:
        r = known_hashes.verify(a.path, entries)
    except (OSError, ValueError) as e:
        print("error: %s" % e, file=sys.stderr)
        return known_hashes.ERROR
    verdict = {
        known_hashes.MATCH: "MATCH",
        known_hashes.SECTIONS_MATCH: "MATCH (sections only)",
        known_hashes.MISMATCH: "UNKNOWN INPUT",
        known_hashes.UNVERIFIABLE: "UNVERIFIED",
    }[r.code]
    if a.json:
        print(json.dumps({
            "verdict": verdict, "code": r.code, "path": r.path, "size": r.size, "sha256": r.sha256,
            "sections_sha256": r.sections_sha256, "title_id": r.title_id, "title_name": r.title_name,
            "regions": r.regions, "header": r.header, "source": r.source,
            "identified": None if not r.identified else {"region": r.identified.region,
                                                         "version": r.identified.version},
            "accepted": known_hashes.accepted(r.code, a.accept_unknown, r.header is not None),
            "matched": None if not r.matched else {"region": r.matched.region, "version": r.matched.version,
                                                   "line": r.matched.line},
            "messages": r.messages}, indent=2))
        return _verify_exit(r, a)
    if r.source == "image":
        print("file      default.xbe inside %s (%d bytes)" % (r.path, r.size))
    else:
        print("file      %s (%d bytes)" % (r.path, r.size))
    print("sha256    %s" % r.sha256)
    if r.sections_sha256:
        print("sections  %s" % r.sections_sha256)
    if r.header:
        h = r.header
        print("title     %s %r regions=%s (flags 0x%X)" % (h["title_id"], h["title_name"],
                                                          ",".join(h["regions"]) or "-", h["region_flags"]))
        print("version   %d  disc %d  certificate timestamp 0x%08X  %s" % (
            h["version"], h["disc_number"], h["cert_timestamp"], h["build"]))
    if r.identified and r.identified is not r.matched:
        print("header    looks like %s %s (from title ID, version, region flags, timestamp)"
              % (r.identified.region, r.identified.version))
    for m in r.messages:
        print(m)
    if r.matched:
        print("verdict   %s: %s %s (%s line %d)" % (verdict, r.matched.region, r.matched.version,
                                                     os.path.basename(a.hashes), r.matched.line))
    else:
        print("verdict   %s" % verdict)
    if r.code in (known_hashes.MISMATCH, known_hashes.UNVERIFIABLE):
        is_xbe = r.header is not None
        if a.accept_unknown and is_xbe:
            print("accepted  NOT IN THE LIST: continuing at your own risk (--accept-unknown)")
        else:
            print(known_hashes.unknown_advice(r.code, is_xbe))
    return _verify_exit(r, a)


def _verify_exit(r, a) -> int:
    if a.accept_unknown and known_hashes.accepted(r.code, True, r.header is not None):
        return 0
    return r.code


def cmd_extract(a) -> int:
    try:
        inp = inputs.classify(a.input)
        if a.list:
            if inp.kind != "image":
                return _list_folder(os.path.dirname(inp.xbe_path))
            with xiso.Image(inp.image_path) as img:
                print("image     %s (%s, partition at 0x%X)" % (inp.image_path, img.volume.kind,
                                                                img.volume.partition_offset))
                for e in img.walk():
                    print("%s %12s  %s" % ("d" if e.is_dir else "-", "" if e.is_dir else e.size,
                                           e.path + ("/" if e.is_dir else "")))
                files, dirs, nbytes = img.totals()
                print("%d files, %d folders, %d bytes" % (files, dirs, nbytes))
            return 0
        if not a.out:
            print("error: --out is required (a folder outside the repository)", file=sys.stderr)
            return 2
        dest = paths.require_outside_repo(os.path.join(a.out, "game_files"), "the extract output")
        if inp.kind == "image":
            counts = xiso.extract(inp.image_path, dest)
        else:
            counts = xiso.copy_tree(os.path.dirname(inp.xbe_path), dest)
        print("extracted %d files (%d bytes) to %s" % (counts["files"], counts["bytes"], dest))
        return 0
    except paths.OutsideRepoError as e:
        print("refused: %s" % e, file=sys.stderr)
        return build.EXIT_REFUSED
    except (OSError, xiso.XisoError, inputs.InputError) as e:
        print("error: %s" % e, file=sys.stderr)
        return 2


def _list_folder(root: str) -> int:
    """`extract --list` for an extracted disc folder: the same listing as for an image (symlinks skipped, as the
    copy does)."""
    print("folder    %s (extracted disc folder)" % root)
    files = dirs = nbytes = 0
    for dirpath, dirnames, filenames in os.walk(root):
        dirnames.sort(key=str.lower)
        rel = os.path.relpath(dirpath, root)
        prefix = "" if rel == "." else rel.replace(os.sep, "/") + "/"
        if prefix:
            print("d %12s  %s" % ("", prefix))
            dirs += 1
        for f in sorted(filenames, key=str.lower):
            fp = os.path.join(dirpath, f)
            if os.path.islink(fp):
                continue
            size = os.path.getsize(fp)
            print("- %12s  %s" % (size, prefix + f))
            files += 1
            nbytes += size
    print("%d files, %d folders, %d bytes" % (files, dirs, nbytes))
    return 0


def cmd_fetch(a) -> int:
    try:
        lock = fetch.load_lock(a.lock)
        if a.list:
            for n, src in sorted(lock.sources.items()):
                print("%s%-22s %s @ %s  subdir=%s" % ("*" if n == lock.default else " ", n, src.repo,
                                                     src.commit[:12], src.subdir or "."))
            return 0
        src = lock.get(a.source)
        cache = a.cache or paths.default_cache_dir()
        offline = a.offline or os.environ.get("NGB_OFFLINE") == "1"
        if a.verify:
            p = fetch.verify_cached(src, paths.require_outside_repo(cache, "the recompiler cache"))
            if not p:
                print("FAIL: %s is not cached, or its tree hash does not match the lock" % src.dirname)
                return 1
            print("ok: %s verified at %s" % (src.dirname, p))
            return 0
        fetch.fetch(src, cache, offline=offline, archive=a.archive)
        return 0
    except paths.OutsideRepoError as e:
        print("refused: %s" % e, file=sys.stderr)
        return build.EXIT_REFUSED
    except fetch.FetchError as e:
        print("error: %s" % e, file=sys.stderr)
        return 3 if isinstance(e, fetch.OfflineError) else 1


def cmd_lint(a) -> int:
    targets = a.paths or [annotations.default_root()]
    sets, files, problems = annotations.lint(targets)
    for p in problems:
        print(p)
    print("%d annotation set(s), %d file(s), %d problem(s)" % (sets, files, len(problems)))
    return 1 if problems else 0


def _build_opts(a) -> "build.Options":
    return build.Options(input=a.input, out=a.out or os.path.join(paths.ngb_local(), "build"),
                         dry_run=a.dry_run, accept_unknown=a.accept_unknown, force=a.force,
                         from_stage=a.from_stage, until=a.until, only=a.only, hashes=a.hashes, lock=a.lock,
                         source=a.source, cache=a.cache,
                         offline=a.offline or os.environ.get("NGB_OFFLINE") == "1", archive=a.archive,
                         game_files_mode=getattr(a, "game_files", "copy"),
                         zpack_version=getattr(a, "zpack_version", None), nro=a.nro, vulkan=a.vulkan, icon=getattr(a, "icon", None),
                         pgo=getattr(a, "pgo", None),
                         splash=getattr(a, "splash", None),
                         allow_no_annotations=getattr(a, "allow_no_annotations", False),
                         annotation_set=getattr(a, "annotation_set", None))


def cmd_build(a) -> int:
    return build.run(_build_opts(a))


def cmd_install(a) -> int:
    pdir = install.package_dir_from(a.package_dir)
    if not pdir:
        print("error: --package-dir (or NGB_PACKAGE_DIR) is required: a folder outside any repository", file=sys.stderr)
        return build.EXIT_USAGE
    return install.run(_build_opts(a), pdir, compress=not a.no_compress, forwarder=a.forwarder, prod_keys=a.prod_keys,
                       nsp_icon=a.nsp_icon, zpack_version=getattr(a, "zpack_version", None),
                       smoke_seconds=0 if a.no_smoke else a.smoke_seconds, recipes=a.recipes,
                       pipeline_seed=a.pipeline_seed, record_routes=a.record_recipes, record_args=a)


def cmd_package(a) -> int:
    out = a.out or os.path.join(paths.ngb_local(), "build")
    pdir = install.package_dir_from(a.package_dir)
    if a.verify:
        if not pdir:
            print("error: --verify needs --package-dir (or NGB_PACKAGE_DIR)", file=sys.stderr)
            return build.EXIT_USAGE
        code = pkgverify.run(pdir, deep=a.deep, dry=a.dry_run, cache_dir=a.cache)
        if code == 0 and a.smoke:
            rc = smoke.run_smoke(pdir, out, a.smoke_seconds, cache_dir=a.cache)
            return {0: 0, 1: 1}.get(rc, 2)
        return code
    if a.smoke:
        print("error: --smoke applies to --verify", file=sys.stderr)
        return build.EXIT_USAGE
    if a.deep or a.dry_run:
        print("error: --deep and --dry-run apply to --verify", file=sys.stderr)
        return build.EXIT_USAGE
    if pdir:
        return install.write_package(out, pdir, compress=not a.no_compress, nro=a.nro, game_files=a.game_files_dir,
                                     offline=os.environ.get("NGB_OFFLINE") == "1", forwarder=a.forwarder,
                                     prod_keys=a.prod_keys, nsp_icon=a.nsp_icon, zpack_version=a.zpack_version,
                                     profile=a.profile, recipes=a.recipes, pipeline_seed=a.pipeline_seed)
    if a.forwarder:
        print("error: --forwarder applies to --package-dir", file=sys.stderr)
        return build.EXIT_USAGE
    if a.no_compress:
        print("error: --no-compress applies to --package-dir; for dist/ use --game-files", file=sys.stderr)
        return build.EXIT_USAGE
    a.out = out
    try:
        rep = package.assemble(a.out, nro=a.nro, game_files=a.game_files_dir, game_mode=a.game_files,
                               offline=os.environ.get("NGB_OFFLINE") == "1", log=print, zpack_version=a.zpack_version)
    except paths.OutsideRepoError as e:
        print("refused: %s" % e, file=sys.stderr)
        return build.EXIT_REFUSED
    except (OSError, package.PackageError) as e:
        print("error: %s" % e, file=sys.stderr)
        return 1
    for w in rep.warnings:
        print(w)
    print("packaged %d file(s), %d bytes. Copy the contents of %s to the root of your SD card."
          % (rep.files, rep.bytes, rep.sd_root))
    return 0


def cmd_doctor(a) -> int:
    stages = a.stage or list(doctor.STAGES)
    checks = doctor.run_checks(doctor.Probe(), stages=stages, work_dir=a.out)
    if a.json:
        print(json.dumps([c.__dict__ for c in checks], indent=2))
    else:
        print(doctor.format_report(checks))
    return doctor.exit_code(checks)


def build_parser() -> argparse.ArgumentParser:
    p = argparse.ArgumentParser(prog="ngb", description="ngb-switch user-side build tools (no game data inside)")
    sub = p.add_subparsers(dest="cmd")
    s = sub.add_parser("xbe-info", help="print an XBE's header, sections and kernel imports")
    s.add_argument("path", help="default.xbe, a folder containing it, a disc image (.iso/.xiso, trimmed or full) "
                                "or a single-track .cue")
    s.add_argument("--json", action="store_true")
    s.set_defaults(func=cmd_xbe_info)
    s = sub.add_parser("verify-input", help="hash your default.xbe and compare it with docs/known-hashes.md",
                       description="Exit codes: 0 match, 1 unknown input, 2 error, 3 list not populated, "
                                   "4 sections match but header differs.")
    s.add_argument("path", help="default.xbe, a folder containing it, a disc image (.iso/.xiso, trimmed or "
                                "full) or a single-track .cue; default.xbe is read straight from an image")
    s.add_argument("--hashes", default=DEFAULT_HASHES, help="known-hashes Markdown table (default: %(default)s)")
    s.add_argument("--json", action="store_true")
    s.add_argument("--accept-unknown", "--unverified-input", dest="accept_unknown", action="store_true",
                   help="exit 0 for an XBE that is not in the list: continue at your own risk")
    s.set_defaults(func=cmd_verify_input)
    s = sub.add_parser("doctor", help="check the local toolchain")
    s.add_argument("--stage", action="append", choices=doctor.STAGES, help="limit to a stage (repeatable)")
    s.add_argument("--out", help="work folder to measure free space at (default: $NGB_LOCAL or ~/ngb-local)")
    s.add_argument("--json", action="store_true")
    s.set_defaults(func=cmd_doctor)

    s = sub.add_parser("extract", help="list or unpack an Xbox disc image (pure Python, no external tools)")
    s.add_argument("input", help=".iso/.xiso image, single-track .cue, or an extracted folder")
    s.add_argument("--out", help="work folder outside the repository; files go to <out>/game_files/")
    s.add_argument("--list", action="store_true", help="print the image's (or folder's) file tree and exit")
    s.set_defaults(func=cmd_extract)

    s = sub.add_parser("fetch-recompiler", help="download and verify the pinned recompiler toolkit",
                       description="Exit codes: 0 ok, 1 fetch or verification failed, 3 offline and not cached, "
                                   "5 refused (cache inside a repository).")
    s.add_argument("--lock", default=fetch.DEFAULT_LOCK, help="lock file (default: %(default)s)")
    s.add_argument("--source", help="lock source name (default: the lock's default)")
    s.add_argument("--cache", help="cache folder (default: $NGB_CACHE or $NGB_LOCAL/cache)")
    s.add_argument("--offline", action="store_true", help="never use the network (also NGB_OFFLINE=1)")
    s.add_argument("--archive", help="use this already-downloaded tarball instead of the URL (still verified)")
    s.add_argument("--verify", action="store_true", help="only check the cached copy against the lock")
    s.add_argument("--list", action="store_true", help="list the sources in the lock")
    s.set_defaults(func=cmd_fetch)

    s = sub.add_parser("lint-annotations", help="validate annotation files (addresses only; CI-safe)")
    s.add_argument("paths", nargs="*", help="annotation sets, files, or a root of sets (default: annotations/)")
    s.set_defaults(func=cmd_lint)

    def add_build_args(s, stages=True):
        s.add_argument("--input", required=True, help="your own disc image (.iso/.xiso) or extracted folder")
        s.add_argument("--out", help="work folder outside the repository (default: $NGB_LOCAL/build)")
        s.add_argument("--dry-run", action="store_true", help="print each stage and whether it would run")
        s.add_argument("--accept-unknown", "--unverified-input", dest="accept_unknown", action="store_true",
                       help="continue with an XBE that is not in docs/known-hashes.md, at your own risk")
        s.add_argument("--force", action="store_true", help="re-run every stage")
        s.add_argument("--annotation-set", help="annotation set folder name under $NGB_ANNOTATIONS_ROOT when the "
                                                "input is not in docs/known-hashes.md (default: from the match)")
        if stages:
            s.add_argument("--from", dest="from_stage", choices=build.STAGE_NAMES, help="re-run from this stage")
            s.add_argument("--until", choices=build.STAGE_NAMES, help="stop after this stage")
            s.add_argument("--only", choices=build.STAGE_NAMES, help="run just this stage on recorded outputs")
        else:
            s.set_defaults(from_stage=None, until=None, only=None)
        s.add_argument("--hashes", default=DEFAULT_HASHES)
        s.add_argument("--lock", default=fetch.DEFAULT_LOCK)
        s.add_argument("--source", help="recompiler lock source (default: the lock's default)")
        s.add_argument("--cache", help="recompiler cache folder")
        s.add_argument("--offline", action="store_true")
        s.add_argument("--archive", help="pre-downloaded toolkit tarball (verified against the lock)")
        s.add_argument("--nro", help="package this .nro instead of build/ngb-switch.nro (developers)")
        s.add_argument("--icon", help="switch-build: embed this image (256x256 baseline JPEG; converted if not) as the "
                                      "game NRO's icon instead of the original assets/icon/ngb-icon.jpg (also "
                                      "NGB_ICON). Personal use only; never commit or distribute it")
        s.add_argument("--splash", help="switch-build: use this image (PNG, JPEG or BMP, at least 640x360; cover-cropped "
                                        "to 16:9) as the boot splash background instead of the original art (also "
                                        "NGB_SPLASH). Text sits on a dark panel. Private local builds only; never "
                                        "commit or distribute it")
        v = s.add_mutually_exclusive_group()
        v.add_argument("--vulkan", dest="vulkan", action="store_true", default=None,
                       help="switch-build: Vulkan presenter and renderer on NXVK (needs the NXVK image, "
                            "docker/README.md). Default: on when the NXVK image is present (also NGB_VULKAN=1/0)")
        v.add_argument("--no-vulkan", dest="vulkan", action="store_false",
                       help="switch-build: framebuffer presenter and CPU renderer, plain devkitA64 image")
        g = s.add_mutually_exclusive_group()
        g.add_argument("--pgo", metavar="DIR", default=None,
                       help="switch-build: compile the lifted C with this local training profile (ADR 0042; "
                            "tools/host-boot/pgo-train.sh). It must match the lift, else the stage stops. Also NGB_PGO. "
                            "Default: <out>/pgo when it holds a profile that matches the lift")
        g.add_argument("--no-pgo", dest="pgo", action="store_const", const="off",
                       help="switch-build: no profile-guided optimisation, even with a profile in <out>/pgo")

    s = sub.add_parser("install", help="build (or reuse) the NRO from your disc and write the console package",
                       description="Runs the build stages up to switch-build (unchanged stages are skipped, so a "
                                   "built NRO is reused), then writes <package-dir>/: ngb-switch.nro, INSTALL.txt, "
                                   "MANIFEST.json and switch-sd/ (copy its contents to the SD card root). Game files "
                                   "are zpack containers unless --no-compress (ADR 0020). The package dir must be "
                                   "outside every git work tree; other files in it are left alone. Exit codes as "
                                   "for build.")
    add_build_args(s, stages=False)
    s.add_argument("--package-dir", help="where the console package goes (default: $NGB_PACKAGE_DIR)")
    s.add_argument("--no-compress", action="store_true", help="copy the game files as they are (no zpack)")
    s.add_argument("--no-smoke", action="store_true",
                   help="skip the smoke run after packaging (default: run it, `package --verify --smoke`)")
    s.add_argument("--smoke-seconds", type=int, default=smoke.DEFAULT_SECONDS,
                   help="guest seconds of the smoke run (default: %(default)s)")
    s.add_argument("--zpack-version", type=int, choices=package.ZPACK_VERSIONS, default=None,
                   help="zpack container version written by --game-files compress (default: %d; 2 = reference "
                        "blocks that name blocks of other files, ADR 0034, needs an NRO with the v2 reader)"
                        % package.ZPACK_DEFAULT_VERSION)
    s.add_argument("--forwarder", action="store_true",
                   help="also build the home-menu forwarder ngb-switch.nsp (needs your prod.keys; without them the "
                        "inputs are cached, one warning is printed and the NSP is skipped)")
    s.add_argument("--prod-keys", help="--forwarder: your prod.keys (default: $NGB_PROD_KEYS, then ~/.switch/prod.keys)")
    s.add_argument("--nsp-icon", help="--forwarder: 256x256 baseline JPEG without EXIF (default: $NGB_NSP_ICON, then "
                                      "assets/icon/ngb-icon.jpg, else a plain icon)")
    s.add_argument("--recipes", action="append", help="rc10: shader recipe list (scripts/record-shader-recipes.sh) shipped in "
                   "the private package as cache/shader-recipes.bin; repeat it to merge lists (e.g. the Mac list and a console's "
                   "recipes.bin, deduped at 1x) (default: $NGB_SHADER_RECIPES; game-derived, never published)")
    s.add_argument("--pipeline-seed", help="rc10.1: a console's pipelines.bin shipped as cache/pipeline-seed.bin, the first "
                   "launch's VkPipelineCache (used only when the driver accepts its header; default: $NGB_PIPELINE_SEED; "
                   "game-derived, private packages only)")
    s.add_argument("--record-recipes", metavar="ROUTES",
                   help="record a shader recipe list on this disc first (`ngb recipes record`: the host harness over "
                        "the input routes in this folder) and ship it merged with any --recipes lists (default: off)")
    recipe_record.add_record_args(s, prefix="record-")
    s.set_defaults(func=cmd_install)

    s = sub.add_parser("build", help="run the user build stages in order, resumably",
                       description="Exit codes: 0 done, 1 a stage failed, 2 usage, 5 refused (output inside a "
                                   "repository, input not accepted), 6 reached a stage that is not wired yet "
                                   "(switch-build: the Switch Makefile does not compile gen/ yet), 7 no Switch "
                                   "toolchain found (devkitPro, NGB_SWITCH_BUILD_WRAPPER, or Docker).")
    add_build_args(s)
    s.add_argument("--game-files", choices=package.GAME_MODES, default="copy",
                   help="how package puts your disc files into the SD folder (default: copy; compress is opt-in, "
                        "ADR 0020)")
    s.add_argument("--zpack-version", type=int, choices=package.ZPACK_VERSIONS, default=None,
                   help="zpack container version written by --game-files compress (default: %d; 2 = reference "
                        "blocks that name blocks of other files, ADR 0034, needs an NRO with the v2 reader)"
                        % package.ZPACK_DEFAULT_VERSION)
    s.add_argument("--allow-no-annotations", action="store_true",
                   help="developers only (synthetic lift): build a game NRO although no annotation set applies; "
                        "the result can never be packaged for a console")
    s.set_defaults(func=cmd_build)

    s = sub.add_parser("package", help="assemble the SD-card folder from the build outputs",
                       description="Without --package-dir: <out>/dist/ (as the build's package stage). With "
                                   "--package-dir (or NGB_PACKAGE_DIR): the console package (ngb-switch.nro, "
                                   "INSTALL.txt, switch-sd/), game files as zpack unless --no-compress.")
    s.add_argument("--out", help="the work folder used by `ngb build` (default: $NGB_LOCAL/build)")
    s.add_argument("--package-dir", help="write the console package here (outside any repository)")
    s.add_argument("--no-compress", action="store_true", help="--package-dir: copy the game files as they are")
    s.add_argument("--profile", dest="profile", action="store_true", default=True,
                   help="--package-dir: ship settings.toml with profile = true (the default for console test packages)")
    s.add_argument("--no-profile", dest="profile", action="store_false", help="--package-dir: ship the default settings (profiling off)")
    s.add_argument("--verify", action="store_true",
                   help="check an existing console package (needs --package-dir): layout the NRO expects, NRO copies, "
                        "every file's size and SHA-256 against MANIFEST.json, zpack headers, default settings; exit 1 "
                        "with a list of problems")
    s.add_argument("--deep", action="store_true", help="--verify: also decode every zpack block (slow, needs zstd)")
    s.add_argument("--dry-run", action="store_true",
                   help="--verify: also build the host loader harness and read a sample of game files through the "
                        "kernel file layer, path mapper and zpack reader (needs make, a C++ compiler, libzstd)")
    s.add_argument("--smoke", action="store_true",
                   help="--verify: also run the package's game files on the host harness built from the same lift "
                        "(see --smoke-seconds), no SIGBUS/abort/icall miss, frame and vblank counts above thresholds; "
                        "needs --out (the build folder) for the provenance check; the result goes into MANIFEST.json")
    s.add_argument("--smoke-seconds", type=int, default=smoke.DEFAULT_SECONDS,
                   help="guest seconds for --smoke (default: %(default)s)")
    s.add_argument("--cache", help="--verify --dry-run: where the harness is built (default: $NGB_CACHE or ~/ngb-local/cache)")
    s.add_argument("--nro", help="the .nro to package (default: <out>/build/ngb-switch.nro)")
    s.add_argument("--game-files-dir", help="extracted disc folder (default: <out>/game_files)")
    s.add_argument("--game-files", choices=package.GAME_MODES, default="copy")
    s.add_argument("--zpack-version", type=int, choices=package.ZPACK_VERSIONS, default=None,
                   help="zpack container version written by --game-files compress (default: %d; 2 = reference "
                        "blocks that name blocks of other files, ADR 0034, needs an NRO with the v2 reader)"
                        % package.ZPACK_DEFAULT_VERSION)
    s.add_argument("--forwarder", action="store_true",
                   help="also build the home-menu forwarder ngb-switch.nsp (needs your prod.keys; without them the "
                        "inputs are cached, one warning is printed and the NSP is skipped)")
    s.add_argument("--prod-keys", help="--forwarder: your prod.keys (default: $NGB_PROD_KEYS, then ~/.switch/prod.keys)")
    s.add_argument("--nsp-icon", help="--forwarder: 256x256 baseline JPEG without EXIF (default: $NGB_NSP_ICON, then "
                                      "assets/icon/ngb-icon.jpg, else a plain icon)")
    s.add_argument("--recipes", action="append", help="rc10: shader recipe list (scripts/record-shader-recipes.sh) shipped in "
                   "the private package as cache/shader-recipes.bin; repeat it to merge lists (e.g. the Mac list and a console's "
                   "recipes.bin, deduped at 1x) (default: $NGB_SHADER_RECIPES; game-derived, never published)")
    s.add_argument("--pipeline-seed", help="rc10.1: a console's pipelines.bin shipped as cache/pipeline-seed.bin, the first "
                   "launch's VkPipelineCache (used only when the driver accepts its header; default: $NGB_PIPELINE_SEED; "
                   "game-derived, private packages only)")
    s.set_defaults(func=cmd_package)
    bind_imports.register(sub)
    ioprefetch.register(sub)
    profile.register(sub)
    pgo.register(sub)
    icallsites.register(sub)
    recipe_record.register(sub)
    return p


def main(argv: Optional[List[str]] = None) -> int:
    p = build_parser()
    a = p.parse_args(argv)
    if not getattr(a, "func", None):
        p.print_help()
        return 2
    return a.func(a)
