#!/usr/bin/env python3
"""
Phase 2c UnrealEd / wxWidgets Editor Function Classifier & Prune Builder
(tools/classify_ue3_editor.py).

Identifies strictly editor/tooling-only functions in DMC-DevilMayCry.exe so they
can be emitted as lightweight diagnostic trap stubs (`dmc_editor_trap(c, va)`),
reducing lifted C volume and NDK compile time while keeping 100% of runtime
gameplay, UE3 core, Wwise, Scaleform, Morpheme, Havok, SafeSEH, and all 10,436
__xc_a..__xc_z / __xi_a..__xi_z static initializers intact.

Supports deterministic restoration via `--unprune 0xVA` (persisted in
recomp/unprune_overrides.txt).
"""

import argparse
import json
import os
import sys
import time
import pefile

REPO_ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))

EDITOR_DLL_PREFIXES = (
    "wxmsw28u_",
)
EDITOR_DLL_EXACT = frozenset((
    "nvtt.dll",
    "xmd.dll",
    "natnetlib.dll",
    "mscoree.dll",
))


def is_editor_dll(dll_name: str) -> bool:
    low = dll_name.lower()
    if low in EDITOR_DLL_EXACT:
        return True
    return any(low.startswith(p) for p in EDITOR_DLL_PREFIXES)


def load_unprune_overrides(path: str) -> set:
    out = set()
    if os.path.exists(path):
        with open(path) as f:
            for line in f:
                s = line.strip()
                if not s or s.startswith("#"):
                    continue
                out.add(int(s.split()[0], 16))
    return out


def save_unprune_overrides(path: str, addrs: set):
    if not addrs:
        return
    with open(path, "w") as f:
        f.write("# Deterministic --unprune overrides for tools/classify_ue3_editor.py\n")
        for va in sorted(addrs):
            f.write(f"0x{va:08X}\n")


def main():
    ap = argparse.ArgumentParser(description="Classify & prune unreachable UnrealEd/wxWidgets functions.")
    ap.add_argument("--unprune", action="append", default=[],
                    help="Hex VA to restore from pruned list (repeatable, persisted)")
    args = ap.parse_args()

    t0 = time.time()
    meta = json.load(open(os.path.join(REPO_ROOT, "recomp", "modules_meta.json")))
    exe_mod = next(m for m in meta["modules"] if m["id"] == "exe")

    cat = json.load(open(os.path.join(REPO_ROOT, "tools", "analysis", "catalog_exe.json")))
    seeds = json.load(open(os.path.join(REPO_ROOT, "tools", "analysis", "seeds_exe.json")))

    override_path = os.path.join(REPO_ROOT, "recomp", "unprune_overrides.txt")
    unprune_set = load_unprune_overrides(override_path)
    for raw_va in args.unprune:
        unprune_set.add(int(raw_va, 16))
    if args.unprune:
        save_unprune_overrides(override_path, unprune_set)

    # Map IAT VA -> DLL name & editor flag
    editor_iats = set()
    for va_hex, info in exe_mod["imports"].items():
        if is_editor_dll(info["dll"]):
            editor_iats.add(int(va_hex, 16))

    # Build integer-keyed call graph
    funcs = {}  # va -> rec
    callers = {}  # va -> set of caller vas
    for va_hex, rec in cat["functions"].items():
        va = int(va_hex, 16)
        funcs[va] = rec
        callers.setdefault(va, set())

    for va, rec in funcs.items():
        for tgt in rec["calls"]:
            if tgt in funcs and tgt != va:
                callers[tgt].add(va)
        for tgt in rec["ext_branches"]:
            if tgt in funcs and tgt != va:
                callers[tgt].add(va)

    # Build hard Protected Set (NEVER PRUNE!)
    protected = set()
    # 1. Native startup chain (including GuardedMainWrapper 0x018E3C10 & GuardedMain 0x018E3970
    #    reached through the /clr IJW VTableFixup slot [0x02A2FB1C]!)
    startup_roots = (0x0208FC8D, 0x018E3CE0, 0x018ACFD0, 0x018E3C10, 0x018E3970, 0x0209067C, 0x02090682)
    for va in startup_roots:
        if va in funcs:
            protected.add(va)
    # 2. All 10,436 __xc_a..__xc_z and __xi_a..__xi_z static initializers
    xc_set = {int(x, 16) for x in seeds["xc_initializers"]}
    protected |= (xc_set & funcs.keys())
    # 3. All 196 Wwise code exports
    exp_set = {int(x, 16) for x in exe_mod["exports"].keys()}
    protected |= (exp_set & funcs.keys())
    # 4. All 13,975 SafeSEH handlers
    seh_set = {int(x, 16) for x in seeds["safeseh"]}
    protected |= (seh_set & funcs.keys())
    # 5. All user --unprune overrides
    protected |= (unprune_set & funcs.keys())

    # Parse PE base relocations once so we can inspect both .text code immediates
    # (e.g., UClass InternalConstructor/StaticConstructor callbacks registered by
    # __xc_a..__xc_z) and .rdata vtables.
    pe = pefile.PE(os.path.join(REPO_ROOT, exe_mod["analysis_path"]), fast_load=True)
    pe.parse_data_directories(directories=[pefile.DIRECTORY_ENTRY["IMAGE_DIRECTORY_ENTRY_BASERELOC"]])
    img = pe.get_memory_mapped_image()
    base = int(exe_mod["load_base"], 16)
    c_lo = int(exe_mod["code_start"], 16)
    c_hi = int(exe_mod["code_end"], 16)
    rdata_lo = rdata_hi = 0
    for s in pe.sections:
        if s.Name.rstrip(b"\x00") == b".rdata":
            rdata_lo = base + s.VirtualAddress
            rdata_hi = rdata_lo + s.Misc_VirtualSize
            break

    import bisect
    sorted_fvas = sorted(funcs.keys())
    func_ends = [va + funcs[va]["size"] for va in sorted_fvas]
    text_imm_targets = {}  # owner_va -> list of target func vas
    rdata_code_relocs = {}
    for br in getattr(pe, "DIRECTORY_ENTRY_BASERELOC", []):
        for e in br.entries:
            if e.type == 3:
                sva = base + e.rva
                val = int.from_bytes(img[e.rva:e.rva + 4], "little")
                if not (c_lo <= val < c_hi):
                    continue
                if rdata_lo <= sva < rdata_hi:
                    rdata_code_relocs[sva] = val
                elif c_lo <= sva < c_hi and val in funcs:
                    idx = bisect.bisect_right(sorted_fvas, sva) - 1
                    if idx >= 0 and sva < func_ends[idx]:
                        owner = sorted_fvas[idx]
                        text_imm_targets.setdefault(owner, []).append(val)
    pe.close()

    # Protect EVERYTHING transitively reachable from GuardedMain (0x018E3970) and __xc_a..__xc_z!
    # Core UE3 functions (GuardedMain, FEngineLoop::PreInit/Init/Tick) contain `if (GIsEditor)`
    # branches referencing wxWidgets IATs, and __xc_a..__xc_z registers every UClass's
    # InternalConstructor/StaticConstructor (executed by UObject::StaticInit() at boot) via
    # .text immediate pointers — so all of those MUST stay unpruned!
    gm_work = [va for va in startup_roots if va in funcs] + list(xc_set & funcs.keys())
    gm_reach = set(gm_work)
    while gm_work:
        cur = gm_work.pop()
        rec = funcs.get(cur)
        if not rec:
            continue
        for tgt in rec["calls"] + rec["ext_branches"] + text_imm_targets.get(cur, []):
            if tgt in funcs and tgt not in gm_reach:
                gm_reach.add(tgt)
                gm_work.append(tgt)
    protected |= gm_reach

    direct_editor = set()
    for va, rec in funcs.items():
        if va in protected:
            continue
        if any(iat in editor_iats for iat in rec["iat_refs"]):
            direct_editor.add(va)

    # Indirectly referenced code pointers (.rdata/.data relocs) cannot be pruned solely
    # by having zero direct callers (they may be gameplay vtable slots / GNatives[]).
    reloc_data_ptrs = set(int(x, 16) for x in seeds["all_seeds"]) - seh_set
    eh_set = set(int(x, 16) for x in seeds["eh_funclets"])
    non_eh_data_ptrs = reloc_data_ptrs - eh_set

    # Group consecutive 4-byte .rdata code-pointer runs into candidate vtables
    sorted_sites = sorted(rdata_code_relocs.keys())
    vtable_runs = []
    cur_run = []
    for sva in sorted_sites:
        if cur_run and sva == cur_run[-1][0] + 4:
            cur_run.append((sva, rdata_code_relocs[sva]))
        else:
            if len(cur_run) >= 3:
                vtable_runs.append(cur_run)
            cur_run = [(sva, rdata_code_relocs[sva])]
    if len(cur_run) >= 3:
        vtable_runs.append(cur_run)

    # Track which functions appear in editor vtables vs non-editor vtables
    in_editor_vt = set()
    in_non_editor_vt = set()
    editor_vt_count = 0
    for run in vtable_runs:
        targets = [t for _, t in run]
        n_ed = sum(1 for t in targets if t in direct_editor)
        n_prot = sum(1 for t in targets if t in protected)
        if n_ed >= 2 and n_prot == 0:
            editor_vt_count += 1
            in_editor_vt.update(targets)
        else:
            in_non_editor_vt.update(targets)

    # Tag pruned functions with exact reason
    pruned = {}  # va -> reason
    for va in direct_editor:
        pruned[va] = "editor_direct_iat"

    # Functions appearing ONLY in editor vtables (never in any non-editor vtable, never protected,
    # and no direct non-editor callers)
    for va in in_editor_vt:
        if va in pruned or va in protected or va in in_non_editor_vt or va not in funcs:
            continue
        c_set = callers.get(va, set())
        if all(c in pruned for c in c_set):
            pruned[va] = "editor_vtable_only"

    # Iterative exclusive-callee propagation:
    # A function F with >=1 direct caller where 100% of callers are pruned, AND F is not
    # in protected, AND F is not referenced in any non-editor .rdata/.data pointer table.
    changed = True
    rounds = 0
    while changed and rounds < 32:
        changed = False
        rounds += 1
        for va in funcs:
            if va in pruned or va in protected:
                continue
            if va in non_eh_data_ptrs and va not in in_editor_vt:
                continue
            c_set = callers.get(va, set())
            if c_set and all(c in pruned for c in c_set):
                pruned[va] = "editor_exclusive_callee"
                changed = True

    # Safety assertions (AGENTS.md Section 3.5)
    assert not (pruned.keys() & xc_set), "SAFETY VIOLATION: __xc static initializer pruned!"
    assert not (pruned.keys() & exp_set), "SAFETY VIOLATION: Wwise export pruned!"
    assert not (pruned.keys() & seh_set), "SAFETY VIOLATION: SafeSEH handler pruned!"
    for critical in (0x0208FC8D, 0x018E3CE0, 0x018ACFD0, 0x0209067C, 0x02090682):
        assert critical not in pruned, f"SAFETY VIOLATION: critical startup 0x{critical:08X} pruned!"
    assert not (pruned.keys() & unprune_set), "SAFETY VIOLATION: --unprune override pruned!"

    # Also ensure no KEPT function's external branch (intra-function jump across clamp) jumps into pruned
    # (Direct calls to pruned are fine — dispatch routes them to dmc_editor_trap!)
    unpruned_ext = 0
    for va, rec in funcs.items():
        if va in pruned:
            continue
        for tgt in rec["ext_branches"]:
            if tgt in pruned and pruned[tgt] != "editor_direct_iat":
                del pruned[tgt]
                unpruned_ext += 1

    # Compute byte/instruction savings
    total_funcs = len(funcs)
    pruned_funcs = len(pruned)
    active_funcs = total_funcs - pruned_funcs
    total_bytes = sum(r["size"] for r in funcs.values())
    pruned_bytes = sum(funcs[va]["size"] for va in pruned)
    total_insns = sum(r["insns"] for r in funcs.values())
    pruned_insns = sum(funcs[va]["insns"] for va in pruned)

    by_reason = {}
    for reason in pruned.values():
        by_reason[reason] = by_reason.get(reason, 0) + 1

    # Write recomp/pruned_editor_funcs.json
    out_pruned = os.path.join(REPO_ROOT, "recomp", "pruned_editor_funcs.json")
    pdoc = {
        "schema": "dmc_pruned_editor_funcs_v1",
        "stats": {
            "total_exe_functions": total_funcs,
            "active_exe_functions": active_funcs,
            "pruned_exe_functions": pruned_funcs,
            "pruned_pct_funcs": round(100.0 * pruned_funcs / max(1, total_funcs), 2),
            "total_bytes": total_bytes,
            "pruned_bytes": pruned_bytes,
            "pruned_pct_bytes": round(100.0 * pruned_bytes / max(1, total_bytes), 2),
            "total_insns": total_insns,
            "pruned_insns": pruned_insns,
            "pruned_pct_insns": round(100.0 * pruned_insns / max(1, total_insns), 2),
            "editor_vtables_detected": editor_vt_count,
            "protected_functions": len(protected),
            "xc_initializers_preserved": len(xc_set & funcs.keys()),
            "unprune_overrides": len(unprune_set),
            "by_reason": by_reason,
        },
        "pruned": {f"0x{va:08X}": reason for va, reason in sorted(pruned.items())},
    }
    with open(out_pruned, "w") as f:
        json.dump(pdoc, f, indent=1)

    # Write active EXE bounds file for lifting
    active_txt = os.path.join(REPO_ROOT, "tools", "analysis", "funcs_exe_active.txt")
    with open(active_txt, "w") as f:
        for va in sorted(funcs):
            if va not in pruned:
                f.write(f"0x{va:08X}  {funcs[va]['size']}  sub_{va:08X}\n")

    st = pdoc["stats"]
    print("=== Phase 2c: UnrealEd / wxWidgets Editor Classification ===")
    print(f"  Editor IAT slots matched : {len(editor_iats)}")
    print(f"  Editor vtables detected  : {st['editor_vtables_detected']}")
    print(f"  Total EXE functions      : {st['total_exe_functions']:,}")
    print(f"  Pruned editor functions  : {st['pruned_exe_functions']:,} ({st['pruned_pct_funcs']}%) -> {by_reason}")
    print(f"  Pruned code bytes        : {st['pruned_bytes']:,} / {st['total_bytes']:,} ({st['pruned_pct_bytes']}%)")
    print(f"  Pruned instructions      : {st['pruned_insns']:,} / {st['total_insns']:,} ({st['pruned_pct_insns']}%)")
    print(f"  Active EXE functions     : {st['active_exe_functions']:,}")
    print(f"  Protected (__xc/SEH/exp) : {st['protected_functions']:,} (0 pruned, {st['xc_initializers_preserved']}/{len(xc_set)} __xc preserved)")
    print(f"[*] Wrote {out_pruned} and {active_txt} in {time.time() - t0:.1f}s")


if __name__ == "__main__":
    main()
