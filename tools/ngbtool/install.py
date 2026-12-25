"""`ngb install` and `ngb package --package-dir`: the console-ready folder for one person's Switch.

    tools/ngb install --input <your .iso or extracted folder> --package-dir <folder outside any repository>

runs `ngb build` up to switch-build (doctor, verify, extract, fetch-recompiler, parse, lint-annotations, discover,
lift, apply-annotations, switch-build; every stage whose inputs did not change is skipped, so a built NRO is reused)
and then writes the console package (package.assemble_console): the NRO and INSTALL.txt at the top, switch-sd/
mirroring the SD card root, game files as zpack containers unless --no-compress (ADR 0020).

`ngb package --package-dir <dir>` writes the same package from an existing build folder without running any stage.
The package folder must be outside every git work tree (paths.require_outside_repo); it may hold other files (your
disc image, for example), which are left alone. NGB_PACKAGE_DIR gives the folder when --package-dir is not passed.
"""
from __future__ import annotations

import os
import shutil
import sys
from typing import Optional

from . import __version__, annotations, build, dkpack, package, paths, recipe_record, smoke
from . import forwarder as forwarder_mod

ENV_PACKAGE_DIR = "NGB_PACKAGE_DIR"


def package_dir_from(arg: Optional[str], env=None) -> Optional[str]:
    env = os.environ if env is None else env
    return arg or env.get(ENV_PACKAGE_DIR) or None


def annotation_provenance(state: dict):
    """(annotation set record, lift record) for MANIFEST.json from a build state's `stages`; names and hashes only.
    Raises AnnotationsRequired when the build did not use a (still present, unchanged) annotation set: there is no
    escape for a console package (PKG-6)."""
    lint = state.get("lint-annotations", {}).get("outputs", {})
    d = lint.get("set")
    if not d:
        raise annotations.AnnotationsRequired(annotations.guard_message(
            None, "this build ran without an annotation set for the input (the console package rc1 failure)"))
    ann = annotations.describe(d)
    recorded = lint.get("annotation_sha256")
    if recorded and recorded != ann["sha256"]:
        raise annotations.AnnotationsRequired(annotations.guard_message(
            d, "the annotation set changed after the lift was built (hash differs); rebuild"))
    gen = build.lift_dir(state)
    sw = state.get("switch-build", {}).get("outputs", {})
    lift = None
    if gen and os.path.isdir(gen):
        lift = {"dir": os.path.basename(os.path.normpath(gen)), "sha256": sw.get("gen_sha256") or smoke.tree_sha256(gen)}
    return ann, lift


def write_package(out: str, package_dir: str, compress: bool, nro: Optional[str] = None,
                  game_files: Optional[str] = None, offline: bool = False, cache: Optional[str] = None,
                  env=None, say=print, forwarder: bool = False, prod_keys: Optional[str] = None,
                  nsp_icon: Optional[str] = None, zpack_version: Optional[int] = None, profile: bool = True,
                  recipes=None, pipeline_seed: Optional[str] = None) -> int:
    """Console package from the build folder `out` (its state.json names the game files and the NRO)."""
    env = os.environ if env is None else env
    try:
        out = paths.require_outside_repo(out, "--out")
        state = build._load_state(os.path.join(out, build.STATE_FILE))["stages"]
        game = game_files or state.get("extract", {}).get("outputs", {}).get("game_files") or os.path.join(out, "game_files")
        nro = nro or state.get("switch-build", {}).get("outputs", {}).get("nro") or os.path.join(out, "build", package.NRO_NAME)
        v = state.get("verify", {}).get("outputs", {})
        ann, lift = annotation_provenance(state)
        recipe_arg = recipes or env.get("NGB_SHADER_RECIPES") or None
        sb = state.get("switch-build", {}).get("outputs", {})
        pack = None
        if sb.get("deko3d"):   # gap 4: the deko3d backend's specialised combiners from the same recipes (dkpack.py)
            dksh_dir = sb.get("dksh_dir") or os.path.join(out, "build", "tree", "dksh")
            pack = dkpack.build_for_package(paths.REPO_ROOT, dksh_dir, package.recipe_list(recipe_arg), dict(env),
                                            log=lambda m: say("  " + m), work_root=cache or paths.default_cache_dir(env))
            if not pack.path:
                say("  deko3d combiner pack skipped (%s); the deko3d backend draws every combiner with the uber shader"
                    % "; ".join(pack.why))
        fwd = None
        if forwarder:
            fwd = forwarder_mod.build(cache or paths.default_cache_dir(env), prod_keys, nsp_icon, env=env,
                                      offline=offline, log=lambda m: say("  " + m))
        rep = package.assemble_console(
            package_dir, nro, game, compress=compress, offline=offline, forwarder=fwd, zpack_version=zpack_version, profile=profile,
            # rc10: the shader recipe list (scripts/record-shader-recipes.sh): --recipes or $NGB_SHADER_RECIPES
            recipes=recipe_arg,
            combiner_pack=pack.path if pack else None,
            # rc10.1: a console's pipelines.bin as the first launch's VkPipelineCache seed: --pipeline-seed or $NGB_PIPELINE_SEED
            pipeline_seed=pipeline_seed or env.get("NGB_PIPELINE_SEED") or None,
            cache_dir=cache or paths.default_cache_dir(env), log=lambda m: say("  " + m),
            # No input hash here: the XBE SHA-256 identifies the player's disc, and a known one is already in
            # docs/known-hashes.md; whether it matched is all the package needs to record.
            provenance={"known_release": None if not v else not v.get("accepted_unknown"),
                        "toolkit_commit": state.get("fetch-recompiler", {}).get("outputs", {}).get("commit"),
                        "vulkan": state.get("switch-build", {}).get("outputs", {}).get("vulkan"),
                        "renderer": state.get("switch-build", {}).get("outputs", {}).get("renderer"),
                        "pgo": state.get("switch-build", {}).get("outputs", {}).get("pgo"),
                        "spv_sha256": state.get("switch-build", {}).get("outputs", {}).get("spv_sha256"),
                        "splash_override": state.get("switch-build", {}).get("outputs", {}).get("splash"),
                        "toolchain": state.get("switch-build", {}).get("outputs", {}).get("toolchain"),
                        "toolchain_image": state.get("switch-build", {}).get("outputs", {}).get("toolchain_image"),
                        "toolchain_image_id": state.get("switch-build", {}).get("outputs", {}).get("toolchain_image_id"),
                        "annotation_set": ann, "lift": lift,
                        "ngbtool": __version__})
        if pack and pack.path:   # the pack is in the package now; its game-derived work copy goes
            shutil.rmtree(os.path.dirname(pack.path), ignore_errors=True)
    except annotations.AnnotationsRequired as e:
        say("refused: %s" % e)
        return build.EXIT_REFUSED
    except paths.OutsideRepoError as e:
        say("refused: %s" % e)
        return build.EXIT_REFUSED
    except (OSError, package.PackageError, forwarder_mod.ForwarderError) as e:
        say("error: %s" % e)
        return build.EXIT_FAILED
    for w in rep.warnings:
        say(w)
    gb = 1e9
    say("package   %s" % rep.package_dir)
    say("  NRO       %d bytes" % rep.nro_bytes)
    say("  game      %d files, %.2f GB on disc -> %.2f GB on the card (%s)"
        % (rep.game_files, rep.game_original_bytes / gb, rep.game_stored_bytes / gb,
           "zpack" if rep.compressed else "plain copies"))
    say("  switch-sd %d files, %.2f GB" % (rep.files, rep.sd_bytes / gb))
    if rep.shader_recipes:
        say("  shaders   %d recipes in cache/shader-recipes.bin (prewarmed at first launch)" % rep.shader_recipes)
    if rep.combiner_programs:
        say("  shaders   %d deko3d combiner programs in cache/%s" % (rep.combiner_programs, dkpack.PACK_NAME))
    if rep.pipeline_seed:
        say("  shaders   pipeline cache seed cache/pipeline-seed.bin (%d bytes; used when the driver accepts it)" % rep.pipeline_seed)
    if fwd and fwd.nsp:
        say("  forwarder %s (title id %s): install it with your usual installer, see INSTALL.txt" % (package.NSP_NAME, fwd.title_id))
    say("Copy the contents of %s to the root of your SD card; INSTALL.txt has the steps." % rep.sd_root)
    return build.EXIT_OK


def record_recipes(opts: build.Options, routes_dir: str, a, say) -> Optional[str]:
    """--record-recipes: `ngb recipes record` on the lift just built; the list goes to the cache (it is merged into the
    package by write_package). None when it could not be recorded (the reason is printed)."""
    cache = opts.cache or paths.default_cache_dir(opts.env)
    dst = os.path.join(cache, "recipes-record", recipe_record.recipes.SHIPPED_NAME)
    os.makedirs(os.path.dirname(dst), exist_ok=True)
    say("recording shader recipes over the routes in %s (--record-recipes):" % routes_dir)
    lock = None
    if getattr(a, "heavy_lock", False):
        lock = recipe_record.HeavyLock(os.path.join(paths.ngb_local(opts.env), ".heavy.lock"), "ngb-install", say=say)
    try:
        routes = recipe_record.find_routes(os.path.abspath(os.path.expanduser(routes_dir)), getattr(a, "route", None))
        stages = build._load_state(os.path.join(opts.out, build.STATE_FILE))["stages"]
        res = recipe_record.record(dst, routes, stages, cache, opts.env, say=say, harness=getattr(a, "harness", None),
                                   preset=getattr(a, "preset", recipe_record.DEFAULT_PRESET),
                                   guest_ms=(getattr(a, "seconds", 0) or 0) * 1000 or None, lock=lock,
                                   min_free_gb=getattr(a, "min_free_gb", recipe_record.DEFAULT_MIN_FREE_GB))
    except (OSError, recipe_record.RecordError, recipe_record.recipes.RecipeError, paths.OutsideRepoError) as e:
        say("error: --record-recipes: %s" % e)
        return None
    say("  recorded %d recipes -> %s" % (res.recipes, dst))
    return dst


def run(opts: build.Options, package_dir: str, compress: bool, out=None, forwarder: bool = False,
        prod_keys: Optional[str] = None, nsp_icon: Optional[str] = None, zpack_version: Optional[int] = None,
        smoke_seconds: Optional[int] = smoke.DEFAULT_SECONDS, recipes=None, pipeline_seed: Optional[str] = None,
        record_routes: Optional[str] = None, record_args=None) -> int:
    """verify -> extract -> ... -> switch-build (resumable, cached), then the console package."""
    out = out or sys.stdout

    def say(msg: str):
        print(msg, file=out)

    try:
        paths.require_outside_repo(package_dir, "--package-dir")
    except paths.OutsideRepoError as e:
        say("refused: %s" % e)
        return build.EXIT_REFUSED
    opts.until = "switch-build"   # the build's own package stage (dist/) is not needed here
    if opts.dry_run:
        code = build.run(opts, out=out)
        say("then: console package -> %s (game files %s)" % (os.path.abspath(os.path.expanduser(package_dir)),
                                                           "zpack" if compress else "plain copies"))
        return code
    code = build.run(opts, out=out)
    if code != build.EXIT_OK:
        return code
    if record_routes:
        recorded = record_recipes(opts, record_routes, record_args, say)
        if recorded is None:
            return build.EXIT_FAILED
        recipes = package.recipe_list(recipes or opts.env.get("NGB_SHADER_RECIPES")) + [recorded]
    code = write_package(opts.out, package_dir, compress, nro=opts.nro, offline=opts.offline, cache=opts.cache,
                         env=opts.env, say=say, forwarder=forwarder, prod_keys=prod_keys, nsp_icon=nsp_icon,
                         zpack_version=zpack_version, recipes=recipes, pipeline_seed=pipeline_seed)
    if code != build.EXIT_OK or not smoke_seconds:
        return code
    say("smoke run (ngb install runs it by default; --no-smoke skips it, never for a package you will use):")
    rc = smoke.run_smoke(package_dir, opts.out, smoke_seconds, cache_dir=opts.cache, env=opts.env, say=say)
    return build.EXIT_OK if rc == 0 else build.EXIT_FAILED
