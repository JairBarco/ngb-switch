#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Builds the deko3d backend's specialised-combiner pack from a recipe list (docs/research/DEKO3D.md, 2.3).

deko3d has no specialisation constants and no compiler on the console, so each distinct combiner configuration a
recipe names becomes its own fragment program here, on the build machine: the specialised combiner's GLSL in uam's
source (pgraph_spec.vk.frag, written by scripts/gen-pgraph-dksh.sh) rewritten for uam by glsl_vk_to_dk.py with the
recipe's 138 constants in place of the specialisation constants, compiled by uam. The pack is game-derived (it encodes which combiner set-ups the title uses): it is written next to the
package's other local caches, never committed or published.

Pack (little endian): "NGBD", u32 version 1, u64 source key (the first 8 bytes of the SHA-256 of the template text; the
backend was built from the same template and refuses another key), u32 count, u32 0; then per shader 138 x i32
constants, u32 DKSH size, the DKSH bytes padded to 4.

Usage: gen-combiner-dksh-pack.py <dksh-dir> <recipes.bin> [<recipes.bin> ...] -o <pack>     (UAM=<path> overrides uam)
"""
import argparse
import hashlib
import os
import struct
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
sys.path.insert(0, os.path.join(HERE, "..", "tools"))

import glsl_vk_to_dk  # noqa: E402
from ngbtool import recipes  # noqa: E402

SPEC_COUNT = 3 + 8 * 16 + 7   # gfx::kSpecConstants
SPEC_AT = 4 * 9 + 8           # VkNvRenderer::encode_req: the constants follow the pipeline key
MAGIC = b"NGBD"
VERSION = 1


def source_key(template_text):
    return struct.unpack("<Q", hashlib.sha256(template_text.encode("utf-8")).digest()[:8])[0]


def constant_sets(paths):
    """The distinct non-zero constant sets of the lists, in first-seen order."""
    seen = {}
    for p in paths:
        for rec in recipes.read(p):
            req, _ = recipes.split(rec)
            vals = struct.unpack_from(f"<{SPEC_COUNT}i", req, SPEC_AT)
            if any(vals):
                seen.setdefault(vals, None)
    return list(seen)


def build(dksh_dir, recipe_paths, out_path, uam):
    dksh_dir = glsl_vk_to_dk.checked_path(dksh_dir, "dir")
    recipe_paths = [glsl_vk_to_dk.checked_path(p, "file") for p in recipe_paths]
    out_path = glsl_vk_to_dk.checked_path(out_path, "out")
    template = glsl_vk_to_dk.checked_path(os.path.join(dksh_dir, "pgraph_spec.vk.frag"), "file")
    with open(template, encoding="utf-8") as f:  # NOSONAR validated by checked_path
        text = f.read()
    lines = text.split("\n")
    sets = constant_sets(recipe_paths)
    body = []
    with tempfile.TemporaryDirectory() as tmp:
        src, dst = os.path.join(tmp, "s.frag"), os.path.join(tmp, "s.dksh")
        for vals in sets:
            out = glsl_vk_to_dk.convert(lines, 15, {i: str(v) for i, v in enumerate(vals)})
            with open(src, "w", encoding="utf-8") as f:
                f.write("\n".join(out))
            r = subprocess.run([uam, "-s", "frag", "-o", dst, src], capture_output=True, text=True, check=False)
            if r.returncode != 0 or not os.path.exists(dst):
                raise SystemExit(f"gen-combiner-dksh-pack: uam failed: {(r.stdout + r.stderr)[:400]}")
            with open(dst, "rb") as f:
                dksh = f.read()
            os.remove(dst)
            body.append(struct.pack(f"<{SPEC_COUNT}i", *vals) + struct.pack("<I", len(dksh)) + dksh + b"\0" * (-len(dksh) % 4))
    data = MAGIC + struct.pack("<IQII", VERSION, source_key(text), len(body), 0) + b"".join(body)
    tmp_out = out_path + ".tmp"
    with open(tmp_out, "wb") as f:  # NOSONAR validated by checked_path
        f.write(data)
    os.replace(tmp_out, out_path)  # NOSONAR validated by checked_path
    return len(body), len(data)


def main(argv):
    ap = argparse.ArgumentParser()
    ap.add_argument("dksh_dir")
    ap.add_argument("recipes", nargs="+")
    ap.add_argument("-o", "--out", required=True)
    a = ap.parse_args(argv)
    n, size = build(a.dksh_dir, a.recipes, a.out, os.environ.get("UAM", "uam"))
    print(f"gen-combiner-dksh-pack: {n} shaders, {size} bytes -> {a.out}")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
