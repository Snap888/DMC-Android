#!/usr/bin/env python3
"""
tools/scan_exe_callbacks.py — Discovers all unlifted .text-site immediate relocation
callbacks (UE3 UClass InternalConstructor<T>, StaticConstructor, GNatives, thread/sort
callbacks) in DMC-DevilMayCry.exe, computes exact non-overlapping function bounds,
writes recomp/extra_exe_callbacks.txt, and invokes tools/unprune_fast.py!
"""

import bisect
import json
import os
import re
import subprocess
import sys
import pefile
from capstone import Cs, CS_ARCH_X86, CS_MODE_32

REPO_ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))


def main():
    pe_path = os.path.join(REPO_ROOT, "Binaries", "Win32", "DMC-DevilMayCry.exe")
    pe = pefile.PE(pe_path, fast_load=True)
    pe.parse_data_directories(directories=[pefile.DIRECTORY_ENTRY["IMAGE_DIRECTORY_ENTRY_BASERELOC"]])
    ib = pe.OPTIONAL_HEADER.ImageBase
    sec = next(s for s in pe.sections if s.Name.startswith(b".text"))
    tva = ib + sec.VirtualAddress
    tend = tva + sec.Misc_VirtualSize
    tb = sec.get_data()
    img = pe.get_memory_mapped_image()

    # Load all already-lifted base + pruned VAs
    disp_txt = open(os.path.join(REPO_ROOT, "recomp", "recomp_dispatch.c"), "r", encoding="utf-8").read()
    lifted = {int(m, 16) for m in re.findall(r"\{ 0x([0-9A-Fa-f]{8})u, L_", disp_txt)}
    pruned_doc = json.load(open(os.path.join(REPO_ROOT, "recomp", "pruned_editor_funcs.json")))
    pruned = {int(x, 16) for x in pruned_doc["pruned"]}

    # Existing function starts for boundary calculation
    all_starts = set()
    with open(os.path.join(REPO_ROOT, "tools", "analysis", "funcs_exe.txt")) as f:
        for line in f:
            p = line.split()
            if len(p) >= 2 and p[0].startswith("0x"):
                all_starts.add(int(p[0], 16))

    cb_targets = set()
    for br in getattr(pe, "DIRECTORY_ENTRY_BASERELOC", []):
        for e in br.entries:
            if e.type != 3:
                continue
            sva = ib + e.rva
            val = int.from_bytes(img[e.rva:e.rva + 4], "little")
            if not (tva <= val < tend):
                continue
            if val in lifted or val in pruned:
                continue

            toff = val - tva
            prev = tb[toff - 1] if toff > 0 else 0xCC
            prev3 = tb[toff - 3] if toff >= 3 else 0x00
            if not ((val & 0xF) == 0 or prev in (0xCC, 0x90, 0xC3) or prev3 == 0xC2):
                continue
            if tb[toff] in (0x00, 0xCC):
                continue

            if tva <= sva < tend:
                soff = sva - tva
                b1 = tb[soff - 1] if soff >= 1 else 0
                is_imm_op = (b1 == 0x68) or (0xB8 <= b1 <= 0xBF)
                if not is_imm_op:
                    for back in range(2, 8):
                        if soff >= back and tb[soff - back] == 0xC7:
                            is_imm_op = True
                            break
                if is_imm_op:
                    cb_targets.add(val)
            else:
                cb_targets.add(val)

    # Validate each candidate starts with decodable x86 and compute exact size
    # bounded by next known function/callback start (trimmed of trailing 0xCC only!)
    md = Cs(CS_ARCH_X86, CS_MODE_32)
    merged_starts = sorted(all_starts | cb_targets)
    valid = []
    skipped_bad = 0
    for va in sorted(cb_targets):
        off = va - tva
        insns = list(md.disasm(tb[off:off + 16], va, count=1))
        if not insns:
            skipped_bad += 1
            continue
        # Reject obvious non-code / privileged instructions
        mn = insns[0].mnemonic
        if mn in ("int3", "hlt", "in", "out", "insb", "outsb", "cli", "sti", "iret", "iretd", "arpl", "bound", "les", "lds"):
            skipped_bad += 1
            continue

        idx = bisect.bisect_right(merged_starts, va)
        nxt = merged_starts[idx] if idx < len(merged_starts) else tend
        sz = min(nxt - va, 0x10000)
        # Trim trailing 0xCC padding ONLY (never 0x90!)
        while sz > 1 and tb[off + sz - 1] == 0xCC:
            sz -= 1
        if sz < 1:
            skipped_bad += 1
            continue
        valid.append((va, sz))

    # Merge with any previously saved extra callbacks
    out_path = os.path.join(REPO_ROOT, "recomp", "extra_exe_callbacks.txt")
    merged = {}
    if os.path.exists(out_path):
        with open(out_path, "r", encoding="utf-8") as f:
            for line in f:
                s = line.strip()
                if s and not s.startswith("#"):
                    parts = s.split()
                    merged[int(parts[0], 16)] = int(parts[1]) if len(parts) >= 2 else 0
    for va, sz in valid:
        merged[va] = sz

    with open(out_path, "w", encoding="utf-8") as f:
        f.write("# Extra EXE .text-site immediate callback VAs (UClass InternalConstructor<T>, etc.)\n")
        for va in sorted(merged):
            f.write(f"0x{va:08X} {merged[va]}\n")

    print(f"[scan_exe_callbacks] Validated {len(valid):,} callback funcs (skipped={skipped_bad}), wrote {out_path}")
    pe.close()

    # Now invoke tools/unprune_fast.py to lift all delta + callback funcs incrementally!
    rc = subprocess.call([sys.executable, os.path.join(REPO_ROOT, "tools", "unprune_fast.py")])
    return rc


if __name__ == "__main__":
    raise SystemExit(main())
