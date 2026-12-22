"""`make-title-nsp`: the game itself as an installable title (ADR 0044), optionally with the game files in its RomFS.

Unlike the forwarder (forwarder.py) the ExeFS holds the game: main = the NSO built from the game ELF (devkitPro
elf2nso), main.npdm from the pinned forwarder's hbl.json (application type, every service, address space 39 bit).
hacBrewPack (pinned, built from source by forwarder.py) wraps ExeFS + control + RomFS into fake-signed NCAs, ticketless.
With --game-dir the folder is placed under romfs:/game, which the game reads first (platform::game_dir).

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


def build(elf: str, out_dir: str, keys: Optional[str], icon_arg: Optional[str], game_dir: Optional[str],
          version: str, cache: Optional[str] = None, work: Optional[str] = None, log=print,
          recipes: Optional[str] = None) -> str:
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
    recipes = shipped_recipes(game_dir, recipes)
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
        if recipes:   # rc10: the shader recipe list the game prewarms at first launch (romfs:/ngb/shader-recipes.bin)
            os.makedirs(os.path.join(inputs, "romfs", "ngb"))  # NOSONAR path built under a folder validated by checked_path
            shutil.copyfile(recipes, os.path.join(inputs, "romfs", "ngb", recipes_mod.SHIPPED_NAME))  # NOSONAR validated paths
            log("title: shader recipes %s (%d)" % (recipes, recipes_mod.check(recipes)))
            seed = os.path.join(os.path.dirname(recipes), recipes_mod.SEED_NAME)   # rc10.1: the package's pipeline-cache seed
            if os.path.isfile(seed):
                recipes_mod.check_seed(seed)
                shutil.copyfile(seed, os.path.join(inputs, "romfs", "ngb", recipes_mod.SEED_NAME))  # NOSONAR validated paths
                log("title: pipeline cache seed %s" % seed)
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
    a = ap.parse_args(argv)
    try:
        p = build(a.elf, a.out, a.prod_keys, a.icon, a.game_dir, a.version, cache=a.cache, work=a.work, recipes=a.recipes)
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
