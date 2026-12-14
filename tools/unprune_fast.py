#!/usr/bin/env python3
"""
tools/unprune_fast.py — Fast incremental unprune / missing-callback lifter for DMC-DevilMayCry.exe.

Runs `tools/classify_ue3_editor.py` (optionally with `--unprune <VA>`), diffs all active EXE
functions in `tools/analysis/funcs_exe_active.txt` (plus any `--add-va`) against already-lifted
TUs in `recomp/exe/recomp_exe_[0-9][0-9][0-9][0-9].c`, lifts ONLY the delta in parallel into
`recomp/exe/recomp_exe_unpruned_%04d.c`, runs `fix_nop_fallthroughs.py` on those delta TUs,
and regenerates `recomp/recomp_decls.h`, `recomp/recomp_dispatch.c`, and `recomp/recomp_sources.cmake`
without modifying ANY of the 513 cached lifted TU `.c` files!
"""

import argparse
import collections
import concurrent.futures
import glob
import json
import os
import re
import subprocess
import sys
import time

REPO_ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
sys.path.insert(0, os.path.join(REPO_ROOT, "tools"))

import lift_multi  # noqa: E402

FUNC_DEF_RE = re.compile(r"^void L_([0-9A-Fa-f]{8})\(CPU \*c\)", re.MULTILINE)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--reclassify", action="store_true", help="Re-run classify_ue3_editor.py")
    ap.add_argument("--unprune", action="append", default=[], help="Hex VA to unprune")
    ap.add_argument("--add-va", action="append", default=[], help="Extra hex VA[:size] to lift in exe")
    ap.add_argument("--split", type=int, default=600, help="Functions per unpruned delta TU")
    ap.add_argument("--workers", type=int, default=max(1, os.cpu_count() or 8))
    args = ap.parse_args()

    t0 = time.time()

    # 1. Run canonical classify_ue3_editor.py if requested or --unprune passed
    if args.reclassify or args.unprune:
        cmd = [sys.executable, os.path.join(REPO_ROOT, "tools", "classify_ue3_editor.py")]
        for v in args.unprune:
            cmd += ["--unprune", v]
        rc = subprocess.call(cmd)
        if rc != 0:
            return rc

    # Optional explicit extra-callbacks file (persisted separately)
    extra_cb_path = os.path.join(REPO_ROOT, "recomp", "extra_exe_callbacks.txt")
    extra_sizes = {}
    if os.path.exists(extra_cb_path):
        with open(extra_cb_path, "r", encoding="utf-8") as f:
            for line in f:
                s = line.strip()
                if not s or s.startswith("#"):
                    continue
                parts = s.split()
                va = int(parts[0], 16)
                extra_sizes[va] = int(parts[1]) if len(parts) >= 2 else 0

    if args.add_va:
        for spec in args.add_va:
            if ":" in spec:
                vs, sz = spec.split(":", 1)
                extra_sizes[int(vs, 16)] = int(sz)
            else:
                extra_sizes[int(spec, 16)] = 0
        with open(extra_cb_path, "w", encoding="utf-8") as f:
            f.write("# Extra EXE callback VAs lifted incrementally\n")
            for va in sorted(extra_sizes):
                if extra_sizes[va] > 0:
                    f.write(f"0x{va:08X} {extra_sizes[va]}\n")
                else:
                    f.write(f"0x{va:08X}\n")

    # 2. Scan all existing base lifted TUs (excluding recomp_exe_unpruned*.c)
    existing_vas = set()
    group_sources = collections.defaultdict(list)
    for grp in ("exe", "physx", "apex", "ntjobcode"):
        for p in sorted(glob.glob(os.path.join(REPO_ROOT, "recomp", grp, "*.c"))):
            bn = os.path.basename(p)
            if bn.startswith("recomp_exe_unpruned"):
                continue
            rel = os.path.relpath(p, REPO_ROOT).replace("\\", "/")
            group_sources[grp].append(rel)
            txt = open(p, "r", encoding="utf-8", errors="ignore").read()
            for m in FUNC_DEF_RE.finditer(txt):
                existing_vas.add(int(m.group(1), 16))

    # 3. Compute exact delta from funcs_exe_active.txt + extra_exe_callbacks.txt
    active_bounds = dict(lift_multi.load_bounds(
        os.path.join(REPO_ROOT, "tools", "analysis", "funcs_exe_active.txt")
    ))
    all_bounds = dict(lift_multi.load_bounds(
        os.path.join(REPO_ROOT, "tools", "analysis", "funcs_exe.txt")
    ))
    desired_vas = set(active_bounds.keys()) | set(extra_sizes.keys())
    to_lift_vas = sorted(desired_vas - existing_vas)
    print(f"[unprune_fast] Base lifted: {len(existing_vas):,}, active delta to lift: {len(to_lift_vas):,}", flush=True)

    # Remove stale unpruned delta files
    exe_dir = os.path.join(REPO_ROOT, "recomp", "exe")
    for old in glob.glob(os.path.join(exe_dir, "recomp_exe_unpruned*.c")):
        os.remove(old)

    meta = json.load(open(os.path.join(REPO_ROOT, "recomp", "modules_meta.json")))
    exe_mod = next(m for m in meta["modules"] if m["id"] == "exe")
    pe_path = os.path.join(REPO_ROOT, exe_mod["analysis_path"])
    load_base = int(exe_mod["load_base"], 16)
    code_lo = int(exe_mod["code_start"], 16)
    code_hi = int(exe_mod["code_end"], 16)
    reloc_list, img_size = lift_multi.parse_reloc_vas(pe_path, load_base)

    sorted_all = sorted(all_bounds.keys())
    chunks = []
    cur = []
    for va in to_lift_vas:
        sz = extra_sizes.get(va) or active_bounds.get(va) or all_bounds.get(va)
        if not sz:
            import bisect
            idx = bisect.bisect_right(sorted_all, va)
            nxt = sorted_all[idx] if idx < len(sorted_all) else (va + 0x400)
            sz = min(max(16, nxt - va), 0x2000)
        cur.append((va, sz))
        if len(cur) >= args.split:
            chunks.append(cur)
            cur = []
    if cur:
        chunks.append(cur)

    tasks = []
    for idx, ch in enumerate(chunks):
        out_c = os.path.join(exe_dir, f"recomp_exe_unpruned_{idx:04d}.c")
        tasks.append((pe_path, load_base, img_size, code_lo, code_hi, reloc_list, ch, out_c, "exe"))

    new_vas = []
    if tasks:
        with concurrent.futures.ProcessPoolExecutor(max_workers=min(args.workers, len(tasks))) as pool:
            for mid, rel_c, vas, errs, todos, todo_samps in pool.map(lift_multi._worker_lift_chunk, tasks):
                if errs:
                    print(f"[unprune_fast] LIFT ERRORS in {rel_c}:", errs[:5], file=sys.stderr)
                    return 1
                new_vas.extend(vas)
                group_sources["exe"].append(rel_c)
        print(f"[unprune_fast] Emitted {len(new_vas):,} functions across {len(tasks)} delta TU(s) in {time.time()-t0:.1f}s", flush=True)

        # Ensure NOP-padding fall-through fix is applied cleanly to the new delta TUs!
        fix_script = os.path.join(REPO_ROOT, "tools", "fix_nop_fallthroughs.py")
        if os.path.exists(fix_script):
            subprocess.call([sys.executable, fix_script])

    # 4. Regenerate recomp_decls.h, recomp_dispatch.c, recomp_sources.cmake
    pruned_doc = json.load(open(os.path.join(REPO_ROOT, "recomp", "pruned_editor_funcs.json")))
    pruned_vas = sorted(int(x, 16) for x in pruned_doc["pruned"])
    all_lifted_vas = sorted(existing_vas | set(new_vas))

    recomp_dir = os.path.join(REPO_ROOT, "recomp")
    hdr_path = os.path.join(recomp_dir, "recomp_dispatch.h")
    old_hdr = open(hdr_path, "rb").read()
    old_hdr_stat = os.stat(hdr_path)

    lift_multi.write_dispatch_and_cmake(all_lifted_vas, pruned_vas, group_sources)

    if open(hdr_path, "rb").read() == old_hdr:
        os.utime(hdr_path, (old_hdr_stat.st_atime, old_hdr_stat.st_mtime))

    print(f"[unprune_fast] Done in {time.time()-t0:.1f}s! Total lifted={len(all_lifted_vas):,}, pruned={len(pruned_vas):,}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
