#!/usr/bin/env python3
"""
Phase 2a Probe: Disassembles NTPhysX_Loader_x86_s.dll and inspects dynamic
LoadLibrary/DLL references across NTPhysX, APEX, NTJobCode, and DMC-DevilMayCry.exe
to lock the exact active gameplay DLL set before lifting and rebasing.
"""

import os
import re
import struct
import sys
import pefile
from capstone import Cs, CS_ARCH_X86, CS_MODE_32


def extract_dll_strings(data: bytes, base_va: int, pe: pefile.PE):
    """Find ASCII and UTF-16LE strings mentioning .dll or NTPhysX/APEX/NTJobCode."""
    hits = []
    # ASCII
    for m in re.finditer(rb'[A-Za-z0-9_./\\-]{3,80}\.[dD][lL][lL]', data):
        off = m.start()
        try:
            rva = pe.get_rva_from_offset(off)
            va = base_va + rva
        except Exception:
            va = 0
        hits.append(("ASCII", va, m.group(0).decode("ascii", errors="ignore")))
    # UTF-16LE
    for m in re.finditer(rb'(?:[A-Za-z0-9_./\\-]\x00){3,80}\.\x00[dD]\x00[lL]\x00[lL]\x00', data):
        off = m.start()
        try:
            rva = pe.get_rva_from_offset(off)
            va = base_va + rva
        except Exception:
            va = 0
        hits.append(("UTF16", va, m.group(0).decode("utf-16le", errors="ignore")))
    return hits


def probe_loader_disasm(dll_path: str):
    print("=" * 78)
    print(f"DISASSEMBLY PROBE: {dll_path}")
    print("=" * 78)
    with open(dll_path, "rb") as f:
        raw = f.read()
    pe = pefile.PE(data=raw)
    img_base = pe.OPTIONAL_HEADER.ImageBase

    # Collect imports by IAT VA
    iat_map = {}
    if hasattr(pe, "DIRECTORY_ENTRY_IMPORT"):
        for d in pe.DIRECTORY_ENTRY_IMPORT:
            dname = d.dll.decode("ascii", errors="ignore")
            for imp in d.imports:
                fname = imp.name.decode("ascii", errors="ignore") if imp.name else f"#{imp.ordinal}"
                iat_map[imp.address] = f"{dname}!{fname}"

    # Collect exports
    print("Exports:")
    exports = {}
    if hasattr(pe, "DIRECTORY_ENTRY_EXPORT"):
        for sym in pe.DIRECTORY_ENTRY_EXPORT.symbols:
            va = img_base + sym.address
            name = sym.name.decode("ascii", errors="ignore") if sym.name else f"ord_{sym.ordinal}"
            exports[va] = name
            print(f"  0x{va:08X}  ord={sym.ordinal:2d}  {name}")

    # Collect DLL strings and their VAs
    dll_strs = extract_dll_strings(raw, img_base, pe)
    str_vas = {}
    print("\nEmbedded .dll strings:")
    for enc, va, s in dll_strs:
        print(f"  [{enc:5s}] VA=0x{va:08X}  {s!r}")
        if va:
            str_vas[va] = s

    # Also find any string containing NTPhysX or Core or Cooking (even without .dll suffix!)
    print("\nEmbedded PhysX/Core/Cooking/Apex strings:")
    for m in re.finditer(rb'[A-Za-z0-9_./\\:%-]{3,80}(?:PhysX|Core|Cooking|Character|Apex|APEX|NTJob)[A-Za-z0-9_./\\:%-]{0,80}', raw):
        off = m.start()
        try:
            va = img_base + pe.get_rva_from_offset(off)
        except Exception:
            va = 0
        s = m.group(0).decode("ascii", errors="ignore")
        print(f"  [ASCII] VA=0x{va:08X}  {s!r}")
        if va:
            str_vas[va] = s

    # Disassemble .text and find all references to LoadLibrary*, GetProcAddress, or str_vas
    text_sec = None
    for s in pe.sections:
        if s.Name.rstrip(b"\x00") == b".text":
            text_sec = s
            break
    if not text_sec:
        return

    code = text_sec.get_data()
    code_va = img_base + text_sec.VirtualAddress
    md = Cs(CS_ARCH_X86, CS_MODE_32)
    md.detail = True
    insns = list(md.disasm(code, code_va))

    print(f"\n.text: VA=0x{code_va:08X}, size={len(code)} B, {len(insns)} instructions")
    interesting_indices = set()
    for idx, ins in enumerate(insns):
        hit = None
        for op in ins.operands:
            if op.type == 2:  # IMM
                v = op.imm & 0xFFFFFFFF
                if v in str_vas:
                    hit = f"STR({str_vas[v]!r})"
            elif op.type == 3:  # MEM
                disp = op.mem.disp & 0xFFFFFFFF
                if disp in iat_map:
                    fn = iat_map[disp]
                    if any(k in fn for k in ("LoadLibrary", "GetProcAddress", "GetModuleHandle", "SearchPath", "FreeLibrary")):
                        hit = f"IAT({fn})"
                elif disp in str_vas:
                    hit = f"MEM_STR({str_vas[disp]!r})"
        if hit:
            print(f"  XREF 0x{ins.address:08X}: {ins.mnemonic:8s} {ins.op_str:32s} ; {hit}")
            for k in range(max(0, idx - 18), min(len(insns), idx + 22)):
                interesting_indices.add(k)

    # Print annotated disassembly slices around all interesting xrefs
    print("\nAnnotated Disassembly Around Loader Xrefs:")
    sorted_idx = sorted(interesting_indices)
    prev = -999
    for idx in sorted_idx:
        if idx > prev + 1:
            print("  ---")
        ins = insns[idx]
        ann = []
        if ins.address in exports:
            ann.append(f"EXPORT {exports[ins.address]}")
        for op in ins.operands:
            if op.type == 2:
                v = op.imm & 0xFFFFFFFF
                if v in str_vas:
                    ann.append(f'"{str_vas[v]}"')
                elif v in exports:
                    ann.append(f"EXPORT {exports[v]}")
            elif op.type == 3:
                d = op.mem.disp & 0xFFFFFFFF
                if d in iat_map:
                    ann.append(iat_map[d])
        note = (" ; " + " | ".join(ann)) if ann else ""
        print(f"  0x{ins.address:08X}: {ins.mnemonic:8s} {ins.op_str:34s}{note}")
        prev = idx


def scan_dll_strings_summary(paths):
    print("\n" + "=" * 78)
    print("DYNAMIC DLL STRING SCAN ACROSS GAMEPLAY BINARIES")
    print("=" * 78)
    for p in paths:
        if not os.path.exists(p):
            print(f"  [MISSING] {p}")
            continue
        with open(p, "rb") as f:
            raw = f.read()
        pe = pefile.PE(data=raw, fast_load=True)
        hits = extract_dll_strings(raw, pe.OPTIONAL_HEADER.ImageBase, pe)
        uniq = sorted(set(s for _, _, s in hits))
        interesting = [s for s in uniq if any(k in s.lower() for k in ("physx", "apex", "job", "bink", "cuda", "nx", "d3d", "xaudio"))]
        print(f"  {os.path.basename(p):34s}: {interesting}")


def main():
    probe_loader_disasm("Binaries/Win32/NTPhysX_Loader_x86_s.dll")
    scan_dll_strings_summary([
        "Binaries/Win32/DMC-DevilMayCry.exe",
        "Binaries/Win32/NTPhysX_Loader_x86_s.dll",
        "Binaries/Win32/NTPhysX_Core_x86_s.dll",
        "Binaries/Win32/NTPhysX_Core_x86_r.dll",
        "Binaries/Win32/NTPhysX_Cooking_x86_s.dll",
        "Binaries/Win32/NTPhysX_Cooking_x86_r.dll",
        "Binaries/Win32/NTPhysX_Character_x86_s.dll",
        "Binaries/Win32/NTPhysX_Extensions_x86_s.dll",
        "Binaries/Win32/ApexFramework_x86.dll",
        "Binaries/Win32/APEX_Clothing_x86.dll",
        "Binaries/Win32/APEX_Destructible_x86.dll",
        "Binaries/Win32/APEX_Framework_Legacy_x86.dll",
        "Binaries/Win32/APEX_Clothing_Legacy_x86.dll",
        "Binaries/Win32/APEX_Destructible_Legacy_x86.dll",
        "Binaries/NTJobCode/windows/submission/NTJobCode.dll",
    ])


if __name__ == "__main__":
    main()
