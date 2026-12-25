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
  T v[N] = T[N](e0, ..., eN-1);     -> (dropped), and its one use v[i] on the next line becomes
  ... v[i] ...                         (i == 0 ? (e0) : i == 1 ? (e1) : ... : (eN-1))

The last one is for uam, not for the dialect: it gives every such selector array (uber_combiner.frag's map1 and omap,
inlined hundreds of times) its own slot in local memory, which made the uber combiner need 904,704 bytes of scratch
per warp; as selects it needs 7,680 (docs/research/DEKO3D.md 2.2). The values are the same expressions, chosen by the
same index. Only a declaration whose array is read exactly once, on the next line, and nowhere else in the function, is
rewritten. The Vulkan shaders (and their pinned text, tools/tests/test_pgraph_frag_pinned.py) are not touched.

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
ARRAY_INIT = re.compile(r'^\s*(float|int|uint|[iu]?vec[234])\s+(\w+)\s*\[\s*(\d+)\s*\]\s*=\s*\1\s*\[\s*\3\s*\]\s*'
                        r'\((.*)\)\s*;\s*$')
SPEC = re.compile(r'layout\s*\(\s*constant_id\s*=\s*(\d+)\s*\)\s*const\s+(\w+)\s+(\w+)\s*=\s*([^;\s][^;]*);')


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


def split_args(text):
    """Top-level comma split of a constructor's arguments."""
    args, depth, cur = [], 0, ""
    for ch in text:
        if ch in "([":
            depth += 1
        elif ch in ")]":
            depth -= 1
        if ch == "," and depth == 0:
            args.append(cur.strip())
            cur = ""
        else:
            cur += ch
    args.append(cur.strip())
    return args


def function_rest(lines, start):
    """The lines from `start` to the end of the enclosing function (its closing brace at column 0)."""
    rest = []
    for line in lines[start:]:
        if line.startswith("}"):
            break
        rest.append(line)
    return rest


def select_line(decl, nxt, rest):
    """`nxt` with the array of `decl` replaced by a select chain, or None when the pair is not one to rewrite."""
    m = ARRAY_INIT.match(decl)
    if not m:
        return None
    name, count, args = m.group(2), int(m.group(3)), split_args(m.group(4))
    use = re.compile(r"\b" + re.escape(name) + r"\s*\[\s*([A-Za-z_]\w*)\s*\]")
    word = re.compile(r"\b" + re.escape(name) + r"\b")
    uses = use.findall(nxt)
    if count < 2 or len(args) != count or len(uses) != 1 or len(word.findall(nxt)) != 1:
        return None
    if any(word.search(line) for line in rest):
        return None
    idx = uses[0]
    chain = "".join(f"{idx} == {k} ? ({a}) : " for k, a in enumerate(args[:-1])) + f"({args[-1]})"
    return use.sub(lambda _m: "(" + chain + ")", nxt)


def select_arrays(lines):
    out, i = [], 0
    while i < len(lines):
        new = select_line(lines[i], lines[i + 1], function_rest(lines, i + 2)) if i + 1 < len(lines) else None
        if new is None:
            out.append(lines[i])
            i += 1
        else:
            out.append(new)
            i += 2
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
    out = select_arrays(out)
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
