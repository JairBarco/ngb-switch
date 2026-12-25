"""`make-title-nsp`: the game itself as an installable title (ADR 0044), optionally with the game files in its RomFS.

Unlike the forwarder (forwarder.py) the ExeFS holds the game: main = the NSO built from the game ELF (devkitPro
elf2nso), main.npdm from the pinned forwarder's hbl.json (application type, every service, address space 39 bit).
hacBrewPack (pinned, built from source by forwarder.py) wraps ExeFS + control + RomFS into fake-signed NCAs, ticketless.
With --game-dir the folder is placed under romfs:/game, which the game reads first (platform::game_dir), and the package's
cache/ files next to it go to romfs:/ngb/ (shader-recipes.bin, pipeline-seed.bin, combiner-pack-dk.bin: the game reads
each from sdmc:/switch/ngb-switch/cache first, then romfs:/ngb). With --test-dir a local test-input folder goes to
romfs:/ngb/test/ (TEST_LAYOUT), so a test build installs as one NSP with nothing copied to the SD card.

Keys: YOUR prod.keys, read in place by hacBrewPack; never copied, logged, committed or put in the output. Output stays
outside the repository. The whole thing needs docker (devkitPro image) for elf2nso and npdmtool.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import shutil
import subprocess
from typing import Optional

from . import dkpack
from . import forwarder as fw
from . import paths
from . import recipes as recipes_mod
from . import version as version_mod

# v2 from rc10: a new title ID so HOME shows the new icon (rc7.1-rc9 used aio:v1 = 0x015F6E3AB03DF000 and HOME kept
# a cached icon). Saves, settings and caches live on sdmc:/switch/ngb-switch, so they carry over.
TITLE_SEED = "ngb-switch-title:aio:v2"
NSP_NAME = "ngb-switch-%s.nsp"
STACK = "0x800000"      # main thread stack (the hbloader value is 1 MiB; the game wants room)
INSTALL_NAME = "INSTALL-NSP.txt"
TEMPLATE = os.path.join(os.path.dirname(os.path.abspath(__file__)), "templates", INSTALL_NAME)


def title_id(seed: str = TITLE_SEED) -> str:
    return fw.title_id(seed)


def npdm_json(hbl_json: str, tid: str) -> str:
    """The hbloader NPDM (application type, all services, 39-bit address space) for our title ID and a bigger stack."""
    j = json.loads(fw.patch_npdm_json(hbl_json))
    j["name"] = "ngb-switch"
    for k in ("program_id", "program_id_range_min", "program_id_range_max"):
        j[k] = "0x" + tid
    j["main_thread_stack_size"] = STACK
    # hbloader's own NPDM says application_type 2 (Applet: the hbmenu loader, which then maps the target's memory). The
    # game is a real title: type 1 (Application) puts it in the application pool, with the full application memory.
    for c in j["kernel_capabilities"]:
        if c.get("type") == "application_type":
            c["value"] = 1
    j["pool_partition"] = 0
    return json.dumps(j, indent=2)


def _docker(image: str, mount: str, cmd: str) -> None:
    r = subprocess.run(["docker", "run", "--rm", "-v", mount + ":/w", image, "sh", "-c", "cd /w && " + cmd],  # NOSONAR mount is a folder validated by checked_path
                       capture_output=True, text=True)
    if r.returncode != 0:
        raise fw.ForwarderError("docker step failed (%s): %s" % (cmd.split()[0], (r.stdout + r.stderr)[-400:]))


def split_parts(size: int, part: int = 0xFFFF0000):
    """Sizes of the parts of a split NSP (FAT32 holds files up to 4 GiB - 1; installers read a folder with 00, 01...)."""
    out = []
    while size > 0:
        out.append(min(part, size))
        size -= out[-1]
    return out


# romfs:/ngb/test/ (--test-dir): test inputs for a test build. Captures and the route are game-derived: the folder is
# local, never in the repository; the tool copies it as it is and lists it. route.txt is required (the self-test route,
# platform/input_script.hpp); captures/ (<name>.ngbcap with <name>.ngbcap.ref.pam) and defaults.txt (ngb-env.txt lines
# the test build starts with) are optional. The game side reads it from romfs:/ngb/test/.
TEST_ROMFS = "test"
TEST_LAYOUT = ("route.txt", "captures/", "defaults.txt")


def test_files(test_dir: str):
    """The files of a --test-dir folder as sorted romfs-relative paths; ForwarderError when it is not a test folder
    (no route.txt, a capture without its .ref.pam, a symlink, or anything outside TEST_LAYOUT)."""
    out = []
    for root, dirs, files in os.walk(test_dir):
        dirs.sort()
        for f in sorted(files) + [d for d in dirs if os.path.islink(os.path.join(root, d))]:
            p = os.path.join(root, f)
            rel = os.path.relpath(p, test_dir).replace(os.sep, "/")
            if os.path.islink(p):
                raise fw.ForwarderError("--test-dir: %s is a symlink (copy the file in)" % rel)
            if not (rel in ("route.txt", "defaults.txt") or (rel.startswith("captures/") and rel.count("/") == 1)):
                raise fw.ForwarderError("--test-dir: %s is not part of the test layout (%s)" % (rel, ", ".join(TEST_LAYOUT)))
            out.append(rel)
    if "route.txt" not in out:
        raise fw.ForwarderError("--test-dir: no route.txt in %s" % test_dir)
    caps = [r for r in out if r.endswith(".ngbcap")]
    for c in caps:
        if c + ".ref.pam" not in out:
            raise fw.ForwarderError("--test-dir: %s has no %s.ref.pam" % (c, os.path.basename(c)))
    return sorted(out)


def package_cache(game_dir: str, recipes: Optional[str]):
    """{romfs:/ngb name: source} for the package's cache files beside the game folder: the recipe list (--recipes or
    cache/shader-recipes.bin), the pipeline seed (beside the recipe list, else cache/pipeline-seed.bin) and the deko3d
    combiner pack (cache/combiner-pack-dk.bin, only with at least one program). Each is checked; missing ones are
    left out."""
    cache_dir = os.path.join(os.path.dirname(os.path.normpath(game_dir)), "cache")
    out = {}
    recipes = shipped_recipes(game_dir, recipes)
    if recipes:
        out[recipes_mod.SHIPPED_NAME] = recipes
    for seed in ([os.path.join(os.path.dirname(recipes), recipes_mod.SEED_NAME)] if recipes else []) + \
            [os.path.join(cache_dir, recipes_mod.SEED_NAME)]:
        if os.path.isfile(seed):
            recipes_mod.check_seed(seed)
            out[recipes_mod.SEED_NAME] = seed
            break
    pack = os.path.join(cache_dir, dkpack.PACK_NAME)
    if os.path.isfile(pack):
        if dkpack.pack_programs(pack) <= 0:
            raise fw.ForwarderError("bad combiner pack: %s" % pack)
        out[dkpack.PACK_NAME] = pack
    return out


def build(elf: str, out_dir: str, keys: Optional[str], icon_arg: Optional[str], game_dir: Optional[str],
          version: str, cache: Optional[str] = None, work: Optional[str] = None, log=print,
          recipes: Optional[str] = None, test_dir: Optional[str] = None) -> str:
    from . import switchbuild
    env = dict(os.environ)
    cache = fw.checked_path(cache or paths.default_cache_dir(env), "cache")
    out_dir = fw.checked_path(out_dir, "outdir")
    work = fw.checked_path(work or os.path.join(out_dir, "work-title"), "outdir")
    try:
        elf = fw.checked_path(elf, "file")
    except fw.ForwarderError:
        raise fw.ForwarderError("no game ELF at %s" % elf)
    if game_dir:
        game_dir = fw.checked_path(game_dir, "dir")
    if test_dir and not game_dir:
        raise fw.ForwarderError("--test-dir needs --game-dir (test inputs are game-derived: private NSP only)")
    if test_dir:
        test_dir = fw.checked_path(test_dir, "dir")
        tests = test_files(test_dir)
    ngb_files = package_cache(game_dir, recipes) if game_dir else {}
    keyf = fw.find_keys(keys, env)
    if not keyf:
        raise fw.ForwarderError("no prod.keys (--prod-keys, NGB_PROD_KEYS or ~/.switch/prod.keys)")
    lock = fw.read_lock()
    tid = title_id()
    icon, _ = fw.pick_icon(icon_arg, env)
    image = env.get("NGB_DEVKIT_DOCKER_IMAGE") or switchbuild.DOCKER_IMAGE
    shutil.rmtree(work, ignore_errors=True)  # NOSONAR path built under a folder validated by checked_path
    inputs = os.path.join(work, "inputs")
    for d in ("exefs", "control", "romfs"):
        os.makedirs(os.path.join(inputs, d))  # NOSONAR path built under a folder validated by checked_path
    tmp = os.path.join(cache, "forwarder", "title-t")   # docker shares the home folder, not every volume
    shutil.rmtree(tmp, ignore_errors=True)  # NOSONAR path built under a folder validated by checked_path
    os.makedirs(tmp)  # NOSONAR path built under a folder validated by checked_path
    shutil.copyfile(elf, os.path.join(tmp, "game.elf"))  # NOSONAR path built under a folder validated by checked_path
    src = os.path.join(work, "fw")
    fw.extract(fw.fetch_pinned(lock["forwarder"], os.path.join(cache, "forwarder", "dl"), False), src, ("hbl.json",))
    with open(os.path.join(src, "hbl.json"), encoding="utf-8") as fh:  # NOSONAR path built under a folder validated by checked_path
        with open(os.path.join(tmp, "ngb.json"), "w", encoding="utf-8") as o:  # NOSONAR path built under a folder validated by checked_path
            o.write(npdm_json(fh.read(), tid))
    log("title: elf2nso + npdmtool in %s" % image)
    _docker(image, tmp, "elf2nso game.elf main && npdmtool ngb.json main.npdm")
    shutil.copyfile(os.path.join(tmp, "main"), os.path.join(inputs, "exefs", "main"))  # NOSONAR path built under a folder validated by checked_path
    shutil.copyfile(os.path.join(tmp, "main.npdm"), os.path.join(inputs, "exefs", "main.npdm"))  # NOSONAR path built under a folder validated by checked_path
    with open(os.path.join(inputs, "control", "control.nacp"), "wb") as fh:  # NOSONAR path built under a folder validated by checked_path
        fh.write(fw.make_nacp(version=version))
    for rel, data in fw.icon_files(icon).items():
        with open(os.path.join(inputs, *rel.split("/")), "wb") as fh:  # NOSONAR path built under a folder validated by checked_path
            fh.write(data)
    if game_dir:
        dst = os.path.join(inputs, "romfs", "game")
        r = subprocess.run(["cp", "-Rc", "--", game_dir, dst], capture_output=True)  # NOSONAR absolute validated paths, "--" ends options; APFS clone
        if r.returncode != 0:
            shutil.copytree(game_dir, dst)  # NOSONAR path built under a folder validated by checked_path
        ngb = os.path.join(inputs, "romfs", "ngb")
        # rc10: the recipe list the game prewarms at first launch; rc10.1: the pipeline-cache seed; RC13: the deko3d
        # combiner pack. The game reads each from the SD card's cache/ first, then from romfs:/ngb/ (switch/boot).
        for name, srcf in sorted(ngb_files.items()):
            os.makedirs(ngb, exist_ok=True)  # NOSONAR path built under a folder validated by checked_path
            shutil.copyfile(srcf, os.path.join(ngb, name))  # NOSONAR validated paths
            log("title: romfs:/ngb/%s from %s" % (name, srcf))
        if test_dir:   # RC13: test inputs, so a test build is one NSP (TEST_LAYOUT)
            for rel in tests:
                dst = os.path.join(ngb, TEST_ROMFS, *rel.split("/"))
                os.makedirs(os.path.dirname(dst), exist_ok=True)  # NOSONAR path built under a folder validated by checked_path
                shutil.copyfile(os.path.join(test_dir, *rel.split("/")), dst)  # NOSONAR validated paths
            log("title: romfs:/ngb/%s/ %d files: %s" % (TEST_ROMFS, len(tests), " ".join(tests)))
    else:
        with open(os.path.join(inputs, "romfs", "NO-GAME-DATA.txt"), "w") as fh:  # NOSONAR path built under a folder validated by checked_path
            fh.write("ngb-switch launcher: the game files are read from sdmc:/switch/ngb-switch/game\n")
    exe = fw.build_packer(lock, cache, False, log)
    log("title: hacBrewPack (title id 0x%s)" % tid)
    nsp = fw.pack(exe, inputs, keyf, tid, os.path.join(work, "pack"))
    os.makedirs(out_dir, exist_ok=True)  # NOSONAR path built under a folder validated by checked_path
    final = os.path.join(out_dir, NSP_NAME % version)
    shutil.move(nsp, final)  # NOSONAR path built under a folder validated by checked_path
    shutil.rmtree(tmp, ignore_errors=True)  # NOSONAR path built under a folder validated by checked_path
    shutil.rmtree(work, ignore_errors=True)  # NOSONAR path built under a folder validated by checked_path
    return final


def render_install(nsp_name: str, size: int, sha: str, version: str, tid: str, build_id: Optional[str] = None) -> str:
    """INSTALL-NSP.txt (tools/ngbtool/templates/, placeholders @NAME@) for the all-in-one NSP.

    @BUILD_ID@ is the program's build id ("ngb-switch 0.9.0-rc11 (<git short hash>)", version.build_id()), the same
    text package.render_texts puts in INSTALL.txt and the NRO shows in its menu footer."""
    with open(TEMPLATE, encoding="utf-8") as fh:
        t = fh.read()
    bid = build_id if build_id is not None else version_mod.build_id()
    for k, v in (("@VERSION@", version), ("@NSP_NAME@", nsp_name), ("@NSP_BYTES@", str(size)),
                 ("@NSP_SHA@", sha), ("@TITLE_ID@", tid.upper()), ("@BUILD_ID@", bid)):
        t = t.replace(k, v)
    if re.search(r"@[A-Z_]+@", t):
        raise fw.ForwarderError("unfilled placeholder in template %s" % INSTALL_NAME)
    return t


def write_install(nsp: str, sha: str, version: str) -> str:
    """Writes INSTALL-NSP.txt next to the NSP (CRLF, readable in Notepad) and returns its path."""
    p = os.path.join(os.path.dirname(nsp), INSTALL_NAME)
    with open(p, "w", encoding="utf-8", newline="\r\n") as fh:  # NOSONAR next to the NSP, folder validated by checked_path
        fh.write(render_install(os.path.basename(nsp), os.path.getsize(nsp), sha, version, title_id()))
    from . import package   # the licences travel with the NSP as with the folder package
    package.write_legal_files(os.path.join(os.path.dirname(nsp), package.LEGAL_DIR))
    return p


def sha256_file(p: str) -> str:
    h = hashlib.sha256()
    with open(p, "rb") as fh:  # NOSONAR path built under a folder validated by checked_path
        for b in iter(lambda: fh.read(1 << 24), b""):
            h.update(b)
    return h.hexdigest()


def shipped_recipes(game_dir: Optional[str], recipes: Optional[str]) -> Optional[str]:
    """The recipe list for the all-in-one NSP's RomFS: --recipes, else the package's cache/shader-recipes.bin next to the
    game folder. Only with game data (the public launcher never carries one). Checked: a bad list is an error."""
    if not game_dir:
        if recipes:
            raise fw.ForwarderError("--recipes needs --game-dir (recipe lists are game-derived: private NSP only)")
        return None
    if not recipes:
        cand = os.path.join(os.path.dirname(os.path.normpath(game_dir)), "cache", recipes_mod.SHIPPED_NAME)
        if not os.path.isfile(cand):
            return None
        recipes = cand
    recipes = fw.checked_path(recipes, "file")
    try:
        recipes_mod.check(recipes)
    except (OSError, recipes_mod.RecipeError) as e:
        raise fw.ForwarderError("bad recipe list: %s" % e)
    return recipes


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(prog="make-title-nsp")
    ap.add_argument("--elf", required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument("--version", default=fw.read_version())
    ap.add_argument("--game-dir", help="the game folder (D:\\ contents); omit for the public launcher (no game data)")
    ap.add_argument("--prod-keys")
    ap.add_argument("--icon")
    ap.add_argument("--cache")
    ap.add_argument("--work", help="scratch folder (needs about 4x the game data; default: <out>/work-title)")
    ap.add_argument("--recipes", help="shader recipe list for romfs:/ngb/ (default: <game-dir>/../cache/shader-recipes.bin "
                                      "when present; needs --game-dir)")
    ap.add_argument("--test-dir", help="local test inputs for romfs:/ngb/test/ (route.txt, captures/, defaults.txt; "
                                       "game-derived: never in the repository; needs --game-dir)")
    a = ap.parse_args(argv)
    try:
        p = build(a.elf, a.out, a.prod_keys, a.icon, a.game_dir, a.version, cache=a.cache, work=a.work, recipes=a.recipes,
                  test_dir=a.test_dir)
    except fw.ForwarderError as e:
        print("error: %s" % e)
        return 1
    sha = sha256_file(p)
    print("nsp: %s size %d sha256 %s title_id 0x%s" % (p, os.path.getsize(p), sha, title_id()))
    if a.game_dir:   # the all-in-one NSP gets its install steps; the launcher (no game data) has none
        print("install text: %s" % write_install(p, sha, a.version))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
