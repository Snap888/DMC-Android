#!/usr/bin/env python3
"""
tools/devirt_all_tus.py — Direct-call devirtualizer for every lifted TU (EXE + DLLs).

Same transformation as tools/devirt_wwise_tus.py, applied to all generated TUs under
recomp/{exe,physx,apex,ntjobcode}/ (recomp/exe/wwise_fast/ is left alone):

    dispatch(c, 0xXXXXXXXXu);      ->  L_XXXXXXXX(c);
    dispatch_jmp(c, 0xXXXXXXXXu);  ->  L_XXXXXXXX(c);

only when 0xXXXXXXXX has an entry { 0xXXXXXXXXu, L_XXXXXXXX } in the static lifted table
(recomp/recomp_dispatch.c). For such a VA, dispatch()/dispatch_jmp() do exactly
`fn = table[va]; fn(c); return;`, so the direct call is behaviour-identical: it only skips
the hash probe into the 8 MB table (a likely cache miss on every guest call) and turns the
indirect `blr` into a direct `bl`. Indirect/vtable calls, HLE sentinels and pruned editor
VAs are never touched. Idempotent (BEGIN/END DEVIRT_DECLS block is rebuilt each run).

Runs after recomp/patches/*.patch (those are line-number based), see tools/regen_recomp.py.
"""

import glob
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from devirt_wwise_tus import REPO_ROOT, load_lifted_set, process_tu  # noqa: E402

GROUPS = ("exe", "physx", "apex", "ntjobcode")


def all_tus():
    out = []
    for g in GROUPS:
        out += sorted(glob.glob(os.path.join(REPO_ROOT, "recomp", g, "*.c")))
    return [os.path.relpath(p, REPO_ROOT).replace("\\", "/") for p in out]


def main():
    lifted = load_lifted_set()
    if not lifted:
        print("[devirt-all] ERROR: no lifted VAs found in recomp/recomp_dispatch.c")
        return 1
    tus = all_tus()
    total = changed = 0
    for rel in tus:
        rep, _ntgt, chg = process_tu(rel, lifted)
        total += rep
        changed += int(chg)
    print(f"[devirt-all] {len(lifted):,} lifted VAs; {len(tus)} TUs; "
          f"converted {total:,} constant dispatch() calls to direct calls ({changed} files modified)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
