#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Rewrites our Vulkan-dialect GLSL (#version 450, glslang -V) into the OpenGL dialect uam accepts (deko3d, DKSH).

uam (devkitPro's deko3d shader compiler) takes GLSL 4.60 with OpenGL semantics: no descriptor sets, no push
constants, no specialisation constants, no SPIR-V input. The rewrite is textual and reversible by eye:

  #version 450                      -> #version 460
  #include "x" (GOOGLE directive)   -> the file's text, inline (relative to the including file)
  layout(set = N, binding = B ...)  -> layout(binding = B ...)
  layout(push_constant) uniform X   -> layout(std140, binding = <--pc-binding>) uniform X   (a small per-draw UBO)
  layout(constant_id = N) const T k = D;   -> const T k = <--spec N=V, else D>;   (one DKSH per variant)
  gl_VertexIndex / gl_InstanceIndex -> gl_VertexID / gl_InstanceID

Clip space needs no rewrite: the deko3d device is made with DkDeviceFlags_DepthZeroToOne and
DkDeviceFlags_OriginUpperLeft, which is Vulkan's convention.

Usage: glsl_vk_to_dk.py [--pc-binding N] [--spec ID=VALUE ...] <in.glsl> <out.glsl>
"""
import argparse
import os
import re
import sys

INCLUDE = re.compile(r'^\s*#include\s+"([^"]+)"\s*$')
EXT_INCLUDE = re.compile(r'^\s*#extension\s+GL_GOOGLE_include_directive\b')
VERSION = re.compile(r'^\s*#version\s+450\b.*$')
SET = re.compile(r'\bset\s*=\s*\d+\s*,\s*')
PUSH = re.compile(r'layout\s*\(\s*push_constant\s*\)')
SPEC = re.compile(r'layout\s*\(\s*constant_id\s*=\s*(\d+)\s*\)\s*const\s+(\w+)\s+(\w+)\s*=\s*([^;]+);')


def checked_path(p, kind):
    """Validate a command-line path before it is opened (SonarCloud S8707).

    kind "file": an existing regular file; "dir": an existing folder; "out": a file whose folder exists.
    Returns the real absolute path.
    """
    if not isinstance(p, str) or not p.strip() or "\0" in p:
        raise SystemExit(f"glsl_vk_to_dk: invalid {kind} path")
    rp = os.path.realpath(os.path.expanduser(p))
    if kind == "file" and not os.path.isfile(rp):
        raise SystemExit(f"glsl_vk_to_dk: not a file: {rp}")
    if kind == "dir" and not os.path.isdir(rp):
        raise SystemExit(f"glsl_vk_to_dk: not a folder: {rp}")
    if kind == "out" and not os.path.isdir(os.path.dirname(rp)):
        raise SystemExit(f"glsl_vk_to_dk: output folder missing: {rp}")
    return rp


def inline(path, depth=0):
    if depth > 8:
        raise SystemExit(f"glsl_vk_to_dk: include depth at {path}")
    out = []
    with open(checked_path(path, "file"), encoding="utf-8") as f:  # NOSONAR validated by checked_path
        for line in f.read().split("\n"):
            m = INCLUDE.match(line)
            if m:
                out.extend(inline(os.path.join(os.path.dirname(path), m.group(1)), depth + 1))
            elif not EXT_INCLUDE.match(line):
                out.append(line)
    return out


def convert(lines, pc_binding, spec):
    used = set()

    def spec_sub(m):
        sid = int(m.group(1))
        used.add(sid)
        return f"const {m.group(2)} {m.group(3)} = {spec.get(sid, m.group(4).strip())};"

    out = []
    pushes = 0
    for line in lines:
        line = VERSION.sub("#version 460", line)
        line = SET.sub("", line)
        if PUSH.search(line):
            pushes += 1
            line = PUSH.sub(f"layout(std140, binding = {pc_binding})", line)
        line = SPEC.sub(spec_sub, line)
        line = line.replace("gl_VertexIndex", "gl_VertexID").replace("gl_InstanceIndex", "gl_InstanceID")
        out.append(line)
    if pushes > 1:
        raise SystemExit("glsl_vk_to_dk: more than one push_constant block")
    unknown = sorted(set(spec) - used)
    if unknown:
        raise SystemExit(f"glsl_vk_to_dk: no constant_id {unknown} in the shader")
    return out


def main(argv):
    ap = argparse.ArgumentParser()
    ap.add_argument("--pc-binding", type=int, default=15)
    ap.add_argument("--spec", action="append", default=[], metavar="ID=VALUE")
    ap.add_argument("src")
    ap.add_argument("dst")
    a = ap.parse_args(argv)
    spec = {}
    for s in a.spec:
        k, _, v = s.partition("=")
        spec[int(k)] = str(int(v, 0))
    text = "\n".join(convert(inline(checked_path(a.src, "file")), a.pc_binding, spec))
    with open(checked_path(a.dst, "out"), "w", encoding="utf-8") as f:  # NOSONAR validated by checked_path
        f.write(text)
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
