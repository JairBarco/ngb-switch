"""Pipeline recipe lists (recipes.bin, magic NGBR; src/gfx/pipeline_cache.hpp): read, merge, check.

A recipe is a pipeline state description (blend, depth/stencil/raster bits, zeta class, sample count, vertex-stage key,
combiner constants) plus a u32 use count. It holds no driver data, so a list recorded on the Mac harness prewarms the
console's pipelines (the renderer maps the sample count to its own). Lists are game-derived: they are local build
outputs, shipped only inside a private package or NSP, never committed (scripts/check_no_game_data.py blocks the magic).

  python3 -m ngbtool.recipes merge -o shader-recipes.bin run1/recipes.bin run2/recipes.bin ...
  python3 -m ngbtool.recipes stat shader-recipes.bin
  python3 -m ngbtool.recipes diff shipped.bin console/recipes.bin    (coverage: what the second list adds)

rc10.1: merge writes every record at 1x (the sample count is the only host-dependent field; the renderer rebuilds each
recipe at its own MSAA), so a Mac list and a console list (2x on the quality preset) dedupe. A console's VkPipelineCache
blob (pipelines.bin, magic NGBP) can ship beside the list as cache/pipeline-seed.bin (check_seed).
"""
import argparse
import hashlib
import os
import struct
import sys
import zlib
from typing import Dict, List, Tuple

from . import paths

MAGIC = b"NGBR"
VERSION = 1
HEADER = 32
REQ_BYTES = 4 * 9 + 8 + 4 * (3 + 8 * 16 + 7)   # VkNvRenderer::encode_req, gfx::kSpecConstants = 138
SHIPPED_NAME = "shader-recipes.bin"
SEED_NAME = "pipeline-seed.bin"
SEED_MAGIC = b"NGB" + b"P"
SAMPLES_AT = 4 * 8 + 4   # version, blend, sf, df, eq, mask (u32 each), zk (u64), zeta format (u32), then the sample count
FIELDS = ("blend", "sfactor", "dfactor", "equation", "mask", "zk", "zeta", "samples", "vertex", "combiner")


class RecipeError(Exception):
    pass


def _key128(data: bytes) -> Tuple[int, int]:
    """Only a record key inside the file; the renderer re-keys every record from its bytes."""
    d = hashlib.sha256(data).digest()
    return struct.unpack("<QQ", d[:16])


def _checked(path: str, write: bool = False) -> str:
    """User-supplied paths (CLI) are resolved here before any file is opened. A list is game-derived, so it is never
    written inside the repository."""
    if not isinstance(path, str) or not path.strip() or "\0" in path:
        raise RecipeError("empty or invalid path")
    rp = os.path.realpath(os.path.expanduser(path))
    if write:
        if os.path.isdir(rp):
            raise RecipeError("%s is a folder" % rp)
        if paths.is_within(rp, paths.REPO_ROOT):
            raise RecipeError("refusing to write a recipe list inside the repository (%s)" % rp)
    elif not os.path.isfile(rp):
        raise RecipeError("%s is not a file" % rp)
    return rp


def read(path: str) -> List[bytes]:
    """The file's records (request bytes plus optional u32 use count), in file order."""
    path = _checked(path)
    with open(path, "rb") as fh:  # NOSONAR path resolved and checked by _checked
        f = fh.read()
    if len(f) < HEADER or f[:4] != MAGIC:
        raise RecipeError("%s: not a recipe list (no NGBR header)" % path)
    ver, _flags, payload, count, crc = struct.unpack_from("<HHQII", f, 4)
    if ver != VERSION:
        raise RecipeError("%s: recipe list version %d (this tool reads %d)" % (path, ver, VERSION))
    body = f[HEADER:]
    if payload != len(body):
        raise RecipeError("%s: payload size mismatch" % path)
    if zlib.crc32(body) & 0xFFFFFFFF != crc:
        raise RecipeError("%s: crc mismatch" % path)
    out, off = [], 0
    for _ in range(count):
        if len(body) - off < 20:
            raise RecipeError("%s: truncated record" % path)
        (n,) = struct.unpack_from("<I", body, off + 16)
        off += 20
        if n > len(body) - off:
            raise RecipeError("%s: record overruns the file" % path)
        out.append(body[off:off + n])
        off += n
    if off != len(body):
        raise RecipeError("%s: trailing bytes" % path)
    return out


def split(rec: bytes) -> Tuple[bytes, int]:
    if len(rec) == REQ_BYTES:
        return rec, 0
    if len(rec) == REQ_BYTES + 4:
        return rec[:REQ_BYTES], struct.unpack("<I", rec[REQ_BYTES:])[0]
    raise RecipeError("record of %d bytes (expected %d or %d)" % (len(rec), REQ_BYTES, REQ_BYTES + 4))


def encode(records: List[bytes]) -> bytes:
    payload = b"".join(struct.pack("<QQI", *_key128(r[:REQ_BYTES]), len(r)) + r for r in records)
    return MAGIC + struct.pack("<HHQIIQ", VERSION, 0, len(payload), len(records), zlib.crc32(payload) & 0xFFFFFFFF, 0) + payload


def at_1x(req: bytes) -> bytes:
    """The request with its sample count set to 1 (what the renderer replaces with its own MSAA when it builds it)."""
    return req[:SAMPLES_AT] + struct.pack("<I", 1) + req[SAMPLES_AT + 4:]


def fields(req: bytes) -> Tuple:
    """The key fields of a request (FIELDS order; the combiner as its constants tuple)."""
    v = struct.unpack_from("<6I", req, 0)
    zk = struct.unpack_from("<Q", req, 24)[0]
    zf, samples, vertex = struct.unpack_from("<3I", req, 32)
    combiner = req[44:REQ_BYTES]
    return (v[1], v[2], v[3], v[4], v[5], zk, zf, samples, vertex, combiner)


def merge(paths: List[str], normalise: bool = True) -> Tuple[List[bytes], Dict[str, int]]:
    """Union by request bytes (at 1x unless normalise is False), use counts summed (capped at u32), first-seen order
    kept. Bad records are skipped."""
    order: List[bytes] = []
    uses: Dict[bytes, int] = {}
    stats = {"files": 0, "records": 0, "bad": 0}
    for p in paths:
        stats["files"] += 1
        for rec in read(p):
            stats["records"] += 1
            try:
                req, u = split(rec)
            except RecipeError:
                stats["bad"] += 1
                continue
            if normalise:
                req = at_1x(req)
            if req not in uses:
                order.append(req)
                uses[req] = 0
            uses[req] = min(0xFFFFFFFF, uses[req] + u)
    stats["unique"] = len(order)
    return [r + struct.pack("<I", uses[r]) for r in order], stats


def check(path: str) -> int:
    """Recipe count of a list the packager may ship (raises RecipeError when it is not one)."""
    recs = read(path)
    for r in recs:
        split(r)
    if not recs:
        raise RecipeError("%s: empty recipe list" % path)
    return len(recs)


def diff(base: str, other: str) -> Dict[str, object]:
    """Coverage of `other` by `base` (both at 1x): counts, and for each recipe only in `other` the fields that differ from
    its nearest recipe in `base` (which host-dependent field, if any, keeps a list from covering another)."""
    a = {at_1x(split(r)[0]) for r in read(base)}
    b = {at_1x(split(r)[0]) for r in read(other)}
    fa = [fields(r) for r in a]
    near: Dict[str, int] = {}
    for r in b - a:
        fb = fields(r)
        best = None
        for f in fa:
            d = tuple(FIELDS[i] for i in range(len(FIELDS)) if f[i] != fb[i])
            if best is None or len(d) < len(best):
                best = d
        key = "+".join(best) if best else "(new)"
        near[key] = near.get(key, 0) + 1
    return {"base": len(a), "other": len(b), "common": len(a & b), "only_base": len(a - b), "only_other": len(b - a),
            "nearest_diff": dict(sorted(near.items(), key=lambda kv: -kv[1]))}


def check_seed(path: str) -> int:
    """Size of a VkPipelineCache seed the packager may ship: a pipelines.bin (NGBP header, one record, crc ok). The
    driver checks the blob's own header at run time and the game falls back to compiling when it does not match."""
    path = _checked(path)
    with open(path, "rb") as fh:  # NOSONAR path resolved and checked by _checked
        f = fh.read()
    if len(f) < HEADER or f[:4] != SEED_MAGIC:
        raise RecipeError("%s: not a pipeline cache (no NGBP header)" % path)
    ver, _flags, payload, count, crc = struct.unpack_from("<HHQII", f, 4)
    body = f[HEADER:]
    if ver != VERSION or payload != len(body) or count != 1 or zlib.crc32(body) & 0xFFFFFFFF != crc:
        raise RecipeError("%s: damaged pipeline cache (version, size, record count or crc)" % path)
    return len(f)


def write_atomic(path: str, data: bytes) -> None:
    path = _checked(path, write=True)
    tmp = path + ".tmp"
    with open(tmp, "wb") as fh:  # NOSONAR path resolved and checked by _checked (outside the repository)
        fh.write(data)
        fh.flush()
        os.fsync(fh.fileno())
    os.replace(tmp, path)  # NOSONAR path resolved and checked by _checked


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(prog="ngbtool.recipes", description=__doc__.split("\n\n")[0])
    sub = ap.add_subparsers(dest="cmd", required=True)
    m = sub.add_parser("merge", help="merge recipe lists into one (dedupe, uses summed)")
    m.add_argument("-o", "--out", required=True)
    m.add_argument("inputs", nargs="+")
    m.add_argument("--keep-samples", action="store_true", help="keep each record's sample count (default: 1x)")
    s = sub.add_parser("stat", help="count the recipes of a list")
    s.add_argument("path")
    d = sub.add_parser("diff", help="what the second list adds to the first (at 1x), by nearest differing field")
    d.add_argument("base")
    d.add_argument("other")
    a = ap.parse_args(argv)
    try:
        if a.cmd == "merge":
            recs, st = merge([p for p in a.inputs if os.path.isfile(p)], normalise=not a.keep_samples)
            if not recs:
                print("error: no recipes in %s" % ", ".join(a.inputs), file=sys.stderr)
                return 1
            write_atomic(a.out, encode(recs))
            print("merged %d file(s): %d records, %d unique recipes, %d bad skipped -> %s"
                  % (st["files"], st["records"], st["unique"], st["bad"], a.out))
        elif a.cmd == "diff":
            r = diff(a.base, a.other)
            print("base %(base)d, other %(other)d, common %(common)d, only in base %(only_base)d, only in other "
                  "%(only_other)d" % r)
            for k, n in r["nearest_diff"].items():
                print("  %4d differ from their nearest base recipe in: %s" % (n, k))
        else:
            recs = read(a.path)
            n_uses = sum(split(r)[1] for r in recs)
            print("%s: %d recipes, %d uses" % (a.path, len(recs), n_uses))
    except (OSError, RecipeError) as e:
        print("error: %s" % e, file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
