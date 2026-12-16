#!/usr/bin/env python3
"""
tools/make_recomp_manifest.py — Developer tool: snapshot the exact lifted-TU layout.

Reads the current generated tree (recomp/{exe,physx,apex,ntjobcode}/*.c plus
recomp/exe/wwise_fast/*.c and the dispatch/decls/CMake outputs) and writes two
small, code-free files that are committed to git:

  recomp/recomp_layout.txt.gz   for every lifted TU, in order: the module id and
                                the exact (function VA, byte size) list it was
                                lifted from. Addresses and sizes only, no code.
  recomp/recomp_generated.sha256  SHA-256 of every generated file, so
                                tools/regen_recomp.py can prove a regenerated
                                tree is byte-identical to the tested build.

Function sizes are recovered with the same rules the incremental lifters used:
  base TUs      tools/analysis/funcs_<id>.txt (EXE: funcs_exe_active.txt) chunks
  unpruned TUs  extra_exe_callbacks.txt -> funcs_exe_active -> funcs_exe -> gap
  split TU      enclosing function's last instruction end (lift_split_targets.py)
Run tools/regen_recomp.py --verify-layout afterwards to prove the sizes replay
byte-identically.
"""

import bisect
import glob
import gzip
import hashlib
import json
import os
import re
import sys

import capstone
import pefile

REPO_ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
sys.path.insert(0, os.path.join(REPO_ROOT, "tools"))
import lift_multi  # noqa: E402

FN_RE = re.compile(r"^void L_([0-9A-Fa-f]{8})\(CPU \*c\)$", re.M)  # definitions only
TU_RE = re.compile(r"^recomp_(.+?)_(?:(unpruned|split)_)?(\d{4})\.c$")
GROUPS = ("exe", "physx", "apex", "ntjobcode")
LAYOUT_PATH = os.path.join(REPO_ROOT, "recomp", "recomp_layout.txt.gz")
HASHES_PATH = os.path.join(REPO_ROOT, "recomp", "recomp_generated.sha256")


def tu_files():
    out = []
    for grp in GROUPS:
        out.extend(sorted(glob.glob(os.path.join(REPO_ROOT, "recomp", grp, "*.c"))))
    return out


def generated_files():
    files = tu_files()
    files += sorted(glob.glob(os.path.join(REPO_ROOT, "recomp", "exe", "wwise_fast", "*.c")))
    files += sorted(glob.glob(os.path.join(REPO_ROOT, "recomp", "exe", "wwise_fast", "*.h")))
    files += sorted(glob.glob(os.path.join(REPO_ROOT, "recomp", "exe", "hot_fast", "*.c")))
    files += sorted(glob.glob(os.path.join(REPO_ROOT, "recomp", "ntjobcode", "fast", "*.c")))
    for name in ("recomp_dispatch.c", "recomp_decls.h", "recomp_sources.cmake"):
        files.append(os.path.join(REPO_ROOT, "recomp", name))
    return files


def rel(p):
    return os.path.relpath(p, REPO_ROOT).replace("\\", "/")


def split_target_sizes(split_vas, meta):
    """Recompute split-target sizes exactly like tools/lift_split_targets.py."""
    want = {f"/* {va:08X}:": va for va in split_vas}
    owner_last = {}
    for p in tu_files():
        if os.path.basename(p).startswith("recomp_exe_split_"):
            continue
        cur_hits, last_va = [], 0
        with open(p, encoding="utf-8", errors="ignore") as f:
            for line in f:
                if line.startswith("void L_"):
                    for hv in cur_hits:
                        owner_last[hv] = last_va
                    cur_hits = []
                    last_va = int(line[7:15], 16)
                elif "/* " in line:
                    k = line.rfind("/* ")
                    if k >= 0 and k + 12 < len(line) and line[k + 11] == ":":
                        tag = line[k:k + 12]
                        if tag in want:
                            cur_hits.append(want[tag])
                        try:
                            v = int(line[k + 3:k + 11], 16)
                            if v > last_va:
                                last_va = v
                        except ValueError:
                            pass
            for hv in cur_hits:
                owner_last[hv] = last_va
    exe = next(m for m in meta["modules"] if m["id"] == "exe")
    base = int(exe["load_base"], 16)
    pe = pefile.PE(os.path.join(REPO_ROOT, exe["analysis_path"]), fast_load=True)
    img = pe.get_memory_mapped_image()
    pe.close()
    md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_32)
    sizes = {}
    for va in split_vas:
        last = owner_last.get(va)
        if last is None:
            raise SystemExit(f"split target 0x{va:08X}: enclosing function not found")
        ln = 1
        for insn in md.disasm(img[last - base:last - base + 16], last):
            ln = insn.size
            break
        sizes[va] = min(max(1, last + ln - va), 0x4000)
    return sizes


def main():
    meta = json.load(open(os.path.join(REPO_ROOT, "recomp", "modules_meta.json")))
    an = os.path.join(REPO_ROOT, "tools", "analysis")
    bounds = {}
    for m in meta["modules"]:
        mid = m["id"]
        bounds[mid] = lift_multi.load_bounds(os.path.join(an, "funcs_exe_active.txt" if mid == "exe" else f"funcs_{mid}.txt"))
    active = dict(bounds["exe"])
    all_exe = dict(lift_multi.load_bounds(os.path.join(an, "funcs_exe.txt")))
    sorted_all = sorted(all_exe)
    extra = {}
    with open(os.path.join(REPO_ROOT, "recomp", "extra_exe_callbacks.txt"), encoding="utf-8") as f:
        for line in f:
            s = line.strip()
            if s and not s.startswith("#"):
                parts = s.split()
                extra[int(parts[0], 16)] = int(parts[1]) if len(parts) > 1 else 0

    def unpruned_size(va):
        sz = extra.get(va) or active.get(va) or all_exe.get(va)
        if not sz:
            i = bisect.bisect_right(sorted_all, va)
            nxt = sorted_all[i] if i < len(sorted_all) else va + 0x400
            sz = min(max(16, nxt - va), 0x2000)
        return sz

    all_bounds_by_mod = {mid: dict(b) for mid, b in bounds.items()}
    all_bounds_by_mod["exe"] = {**all_exe, **active}
    stale_tus = 0
    layout = []
    split_vas = []
    total = 0
    for p in tu_files():
        name = os.path.basename(p)
        m = TU_RE.match(name)
        if not m:
            raise SystemExit(f"unexpected TU name: {rel(p)}")
        mid, kind, num = m.group(1), m.group(2), int(m.group(3))
        vas = [int(h, 16) for h in FN_RE.findall(open(p, encoding="utf-8").read())]
        total += len(vas)
        if kind is None:
            chunk = bounds[mid][num * 600:(num + 1) * 600]
            if [va for va, _ in chunk] == vas:
                funcs = chunk
            else:
                # Analysis was re-run after this TU was lifted: look each VA up.
                stale_tus += 1
                bd = all_bounds_by_mod[mid]
                funcs = []
                for va in vas:
                    sz = bd.get(va) or (unpruned_size(va) if mid == "exe" else 0)
                    if not sz:
                        raise SystemExit(f"{rel(p)}: no size for 0x{va:08X}")
                    funcs.append((va, sz))
        elif kind == "unpruned":
            funcs = [(va, unpruned_size(va)) for va in vas]
        else:
            split_vas.extend(vas)
            funcs = [(va, None) for va in vas]
        layout.append([rel(p), mid, funcs])

    if split_vas:
        ss = split_target_sizes(split_vas, meta)
        for entry in layout:
            entry[2] = [(va, ss[va] if sz is None else sz) for va, sz in entry[2]]

    lines = ["# DmC recomp lifted-TU layout v1: '@ <tu path> <module id>' then '<VA> <size>' lines"]
    for path, mid, funcs in layout:
        lines.append(f"@ {path} {mid}")
        lines.extend(f"0x{va:08X} {sz}" for va, sz in funcs)
    with open(LAYOUT_PATH, "wb") as raw, gzip.GzipFile(filename="", mode="wb", fileobj=raw, mtime=0) as f:
        f.write(("\n".join(lines) + "\n").encode("utf-8"))

    with open(HASHES_PATH, "w", encoding="utf-8", newline="\n") as f:
        for p in generated_files():
            # CRLF normalised to LF so the list verifies on every OS (see regen_recomp.file_hash)
            h = hashlib.sha256(open(p, "rb").read().replace(b"\r\n", b"\n")).hexdigest()
            f.write(f"{h}  {rel(p)}\n")

    print(f"[manifest] {len(layout)} TUs, {total:,} functions ({len(split_vas)} split targets, "
          f"{stale_tus} TUs sized by per-VA lookup)")
    print(f"[manifest] wrote {rel(LAYOUT_PATH)} ({os.path.getsize(LAYOUT_PATH):,} B) and {rel(HASHES_PATH)}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
