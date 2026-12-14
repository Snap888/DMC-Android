#!/usr/bin/env python3
"""
tools/lift_split_targets.py — Finds and lifts all real cross-function split-label branch targets
(e.g. 0x010026AE inside L_010025C2) into recomp/exe/recomp_exe_split_0000.c and regenerates
recomp_decls.h, recomp_dispatch.c, and recomp_sources.cmake without touching any cached TU.
"""
import collections
import glob
import json
import os
import re
import sys
import time
import capstone
import pefile

REPO_ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
sys.path.insert(0, os.path.join(REPO_ROOT, "tools"))

import lift_multi  # noqa: E402

FUNC_DEF_RE = re.compile(r"^void L_([0-9A-Fa-f]{8})\(CPU \*c\)", re.MULTILINE)


def main():
    t0 = time.time()
    meta = json.load(open(os.path.join(REPO_ROOT, "recomp", "modules_meta.json"), encoding="utf-8"))
    pruned_doc = json.load(open(os.path.join(REPO_ROOT, "recomp", "pruned_editor_funcs.json"), encoding="utf-8"))
    pruned_vas = sorted(int(x, 16) for x in pruned_doc["pruned"])
    pruned_set = set(pruned_vas)

    mod_ranges = [(m["id"], int(m["code_start"], 16), int(m["code_end"], 16)) for m in meta["modules"]]

    def find_mod(va):
        for mid, c0, c1 in mod_ranges:
            if c0 <= va < c1:
                return mid
        return None

    # 1. Scan all existing TUs (excluding recomp_exe_split_*.c) to collect existing lifted VAs
    #    and group_sources, plus candidate missing non-fallthrough branch targets.
    existing_vas = set()
    group_sources = collections.defaultdict(list)
    tu_files = []
    for grp in ("exe", "physx", "apex", "ntjobcode"):
        for p in sorted(glob.glob(os.path.join(REPO_ROOT, "recomp", grp, "*.c"))):
            if os.path.basename(p).startswith("recomp_exe_split_"):
                continue
            tu_files.append(p)
            rel = os.path.relpath(p, REPO_ROOT).replace("\\", "/")
            group_sources[grp].append(rel)

    cand = {}  # tva -> (mod_id, caller_file, caller_fn)
    for p in tu_files:
        cur_fn = 0
        prev = ""
        with open(p, "r", encoding="utf-8", errors="ignore") as f:
            for line in f:
                if line.startswith("void L_"):
                    cur_fn = int(line[7:15], 16)
                    existing_vas.add(cur_fn)
                elif "dispatch(c, 0x" in line and "fall through" not in prev:
                    idx = line.find("dispatch(c, 0x")
                    while idx >= 0:
                        tva = int(line[idx + 14 : idx + 22], 16)
                        if tva not in pruned_set and not (0xE5000000 <= tva <= 0xE5FFFFFF):
                            if "push32" not in line[:idx]:
                                mid = find_mod(tva)
                                if mid:
                                    cand.setdefault(tva, (mid, p, cur_fn))
                        idx = line.find("dispatch(c, 0x", idx + 22)
                prev = line

    cand = {tva: info for tva, info in cand.items() if tva not in existing_vas}
    print(f"[split] Existing lifted: {len(existing_vas):,}, candidate missing branch targets: {len(cand):,}", flush=True)

    # 2. Verify which candidates are actual instruction starts /* XXXXXXXX: inside an existing lifted function
    cand_hex = {f"/* {va:08X}:": va for va in cand}
    matched = {}  # tva -> (mod_id, owner_file, owner_fn, owner_last_va)
    for p in tu_files:
        cur_fn = 0
        cur_hits = []
        last_va = 0
        with open(p, "r", encoding="utf-8", errors="ignore") as f:
            for line in f:
                if line.startswith("void L_"):
                    if cur_hits:
                        for hv in cur_hits:
                            matched[hv] = (cand[hv][0], p, cur_fn, last_va)
                        cur_hits = []
                    cur_fn = int(line[7:15], 16)
                    last_va = cur_fn
                elif "/* " in line:
                    k = line.rfind("/* ")
                    if k >= 0 and k + 12 < len(line) and line[k + 11] == ":":
                        tag = line[k : k + 12]
                        if tag in cand_hex:
                            cur_hits.append(cand_hex[tag])
                        try:
                            v = int(line[k + 3 : k + 11], 16)
                            if v > last_va:
                                last_va = v
                        except ValueError:
                            pass
            if cur_hits:
                for hv in cur_hits:
                    matched[hv] = (cand[hv][0], p, cur_fn, last_va)

    print(f"[split] Verified real mid-function split targets: {len(matched)}", flush=True)
    for tva, info in sorted(matched.items()):
        print(f"  0x{tva:08X} ({info[0]}) inside L_{info[2]:08X}..0x{info[3]:08X}", flush=True)

    exe_mod = next(m for m in meta["modules"] if m["id"] == "exe")
    pe_path = os.path.join(REPO_ROOT, exe_mod["analysis_path"])
    load_base = int(exe_mod["load_base"], 16)
    code_lo = int(exe_mod["code_start"], 16)
    code_hi = int(exe_mod["code_end"], 16)
    reloc_list, img_size = lift_multi.parse_reloc_vas(pe_path, load_base)

    # Compute exact inclusive byte length of the enclosing function's last instruction via Capstone
    pe = pefile.PE(pe_path, fast_load=True)
    img = pe.get_memory_mapped_image()
    pe.close()
    md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_32)

    chunk = []
    for tva in sorted(matched):
        mid, owner_file, owner_fn, owner_last_va = matched[tva]
        if mid != "exe":
            continue
        # Skip known jump/data-table pseudo-function 0x01EAA3CE (405 TODOs)
        if owner_fn == 0x01EAA3CE:
            continue
        off_last = owner_last_va - load_base
        last_len = 1
        for insn in md.disasm(img[off_last : off_last + 16], owner_last_va):
            last_len = insn.size
            break
        end_va = owner_last_va + last_len
        sz = max(1, end_va - tva)
        if sz > 0x4000:
            sz = 0x4000
        chunk.append((tva, sz))

    out_c = os.path.join(REPO_ROOT, "recomp", "exe", "recomp_exe_split_0000.c")
    mid, rel_c, new_vas, errs, todos, todo_samps = lift_multi._worker_lift_chunk(
        (pe_path, load_base, img_size, code_lo, code_hi, reloc_list, chunk, out_c, "exe")
    )
    if errs:
        print("[split] LIFT ERRORS:", errs[:10], file=sys.stderr)
        return 1
    print(f"[split] Lifted {len(new_vas)} split targets into {rel_c} (todos={todos})", flush=True)
    group_sources["exe"].append(rel_c)

    # Regenerate recomp_decls.h, recomp_dispatch.c, recomp_sources.cmake preserving recomp_dispatch.h mtime
    recomp_dir = os.path.join(REPO_ROOT, "recomp")
    hdr_path = os.path.join(recomp_dir, "recomp_dispatch.h")
    old_hdr = open(hdr_path, "rb").read()
    old_hdr_stat = os.stat(hdr_path)

    all_lifted_vas = sorted(existing_vas | set(new_vas))
    lift_multi.write_dispatch_and_cmake(all_lifted_vas, pruned_vas, group_sources)

    if open(hdr_path, "rb").read() == old_hdr:
        os.utime(hdr_path, (old_hdr_stat.st_atime, old_hdr_stat.st_mtime))

    print(f"[split] Done in {time.time() - t0:.1f}s! Total lifted={len(all_lifted_vas):,}, pruned={len(pruned_vas):,}", flush=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
