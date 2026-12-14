#!/usr/bin/env python3
"""
Phase 2b Authoritative Seeder & x86-32 MSVC RTTI / VTable / SafeSEH / Reloc Scanner
(tools/rtti32_scan.py).

For every active module in recomp/modules_meta.json, extracts:
  1. Native startup seeds & all code-section exports
  2. C / C++ static initializers (__xc_a..__xc_z = 10,433 entries in EXE)
  3. SafeSEH handler VAs (LoadConfig.SEHandlerTable = 13,975 in EXE)
  4. MSVC 2010 RTTI CompleteObjectLocator (sig == 0) -> class name + vtable slots
     + adjustor thunk targets
  5. MSVC C++ EH FuncInfo (magic 0x19930520..0x19930522) unwind & catch funclets
  6. Relocated .rdata/.data -> .text code pointers (callbacks, GNatives[], non-RTTI vtables)

Writes per-module seed & RTTI metadata JSONs into tools/analysis/seeds_<id>.json.
"""

import json
import os
import re
import struct
import sys
import time
import pefile

REPO_ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))


def demangle_msvc_rtti(raw_name: str) -> str:
    """Turn MSVC TypeDescriptor name (e.g. '.?AVUDevilPawn@@' or '.?AVFoo@Bar@@')
    into readable C++ qualified name ('Bar::Foo' or 'UDevilPawn')."""
    s = raw_name
    for pfx in (".?AV", ".?AU", ".?AW4", ".?AT", ".?AX"):
        if s.startswith(pfx):
            s = s[len(pfx):]
            break
    if s.endswith("@@"):
        s = s[:-2]
    parts = [p for p in s.split("@") if p]
    parts.reverse()
    return "::".join(parts) if parts else raw_name


def parse_reloc_set(pe: pefile.PE, image_base: int):
    """Return dict: reloc_site_va -> target_va for all IMAGE_REL_BASED_HIGHLOW entries."""
    pe.parse_data_directories(directories=[pefile.DIRECTORY_ENTRY["IMAGE_DIRECTORY_ENTRY_BASERELOC"]])
    relocs = {}
    img_data = pe.get_memory_mapped_image()
    img_len = len(img_data)
    for block in getattr(pe, "DIRECTORY_ENTRY_BASERELOC", []):
        for e in block.entries:
            if e.type == 3:  # IMAGE_REL_BASED_HIGHLOW
                rva = e.rva
                if 0 <= rva <= img_len - 4:
                    val = struct.unpack_from("<I", img_data, rva)[0]
                    relocs[(image_base + rva) & 0xFFFFFFFF] = val
    return relocs, img_data


def scan_module(mod: dict):
    t0 = time.time()
    mod_id = mod["id"]
    path = os.path.join(REPO_ROOT, mod["analysis_path"])
    load_base = int(mod["load_base"], 16)
    code_start = int(mod["code_start"], 16)
    code_end = int(mod["code_end"], 16)

    pe = pefile.PE(path, fast_load=True)
    assert pe.OPTIONAL_HEADER.ImageBase == load_base, (
        f"{mod['name']}: ImageBase 0x{pe.OPTIONAL_HEADER.ImageBase:08X} != 0x{load_base:08X}"
    )

    relocs, img = parse_reloc_set(pe, load_base)
    img_len = len(img)
    img_end = load_base + img_len

    def rd32(va: int):
        rva = va - load_base
        if 0 <= rva <= img_len - 4:
            return struct.unpack_from("<I", img, rva)[0]
        return None

    def rd_cstr(va: int, max_len=256):
        rva = va - load_base
        if not (0 <= rva < img_len):
            return ""
        end = img.find(b"\x00", rva, min(img_len, rva + max_len))
        if end < 0:
            end = min(img_len, rva + max_len)
        return img[rva:end].decode("ascii", errors="ignore")

    # Classify sections
    rdata_ranges = []
    data_ranges = []
    text_ranges = []
    for s in pe.sections:
        lo = load_base + s.VirtualAddress
        hi = lo + max(s.Misc_VirtualSize, s.SizeOfRawData)
        name = s.Name.rstrip(b"\x00").decode("ascii", errors="ignore")
        if s.Characteristics & 0x20000000:
            text_ranges.append((lo, hi))
        elif s.Characteristics & 0x80000000:
            data_ranges.append((lo, hi))
        elif name not in (".rsrc", ".reloc"):
            rdata_ranges.append((lo, hi))

    def in_ranges(va, ranges):
        for lo, hi in ranges:
            if lo <= va < hi:
                return True
        return False

    # 1. Entry & Exports
    hard_seeds = set()
    xc_seeds = set()
    seh_seeds = set()
    eh_funclets = set()
    export_seeds = set()

    if mod_id == "exe":
        # Native CRT bypass seeds (skip CLR stub 0x020EBDB8!)
        for va in (0x0208FC8D, 0x018E3CE0, 0x018ACFD0, 0x0209067C, 0x02090682):
            hard_seeds.add(va)
        # __xc_a..__xc_z (10,433 C++ static initializers) + __xi_a..__xi_z
        for va in range(0x023202D8, 0x0233206C, 4):
            fn = rd32(va)
            if fn and code_start <= fn < code_end:
                xc_seeds.add(fn)
    else:
        ep = int(mod["entry_va"], 16)
        if code_start <= ep < code_end:
            hard_seeds.add(ep)

    for va_hex in mod["exports"].keys():
        va = int(va_hex, 16)
        if code_start <= va < code_end:
            export_seeds.add(va)

    # 2. SafeSEH handlers from LoadConfig
    pe.parse_data_directories(directories=[pefile.DIRECTORY_ENTRY["IMAGE_DIRECTORY_ENTRY_LOAD_CONFIG"]])
    lc = getattr(pe, "DIRECTORY_ENTRY_LOAD_CONFIG", None)
    if lc and hasattr(lc, "struct"):
        tbl_va = getattr(lc.struct, "SEHandlerTable", 0)
        cnt = getattr(lc.struct, "SEHandlerCount", 0)
        if tbl_va and cnt and cnt < 200000:
            for i in range(cnt):
                rva_entry = rd32(tbl_va + i * 4)
                if rva_entry is None:
                    break
                h_va = load_base + rva_entry
                if code_start <= h_va < code_end:
                    seh_seeds.add(h_va)

    # 3. Scan TypeDescriptors ('.?AV' / '.?AU') in .data/.rdata -> find CompleteObjectLocators -> vtables!
    # A TypeDescriptor has: +0 pVFTable, +4 spare (0), +8 ".?AV..."
    td_names = {}  # td_va -> readable class name
    for lo, hi in data_ranges + rdata_ranges:
        sec_rva = lo - load_base
        sec_end = min(img_len, hi - load_base)
        chunk = img[sec_rva:sec_end]
        for m in re.finditer(rb'\.\?A[VUTW][A-Za-z0-9_@$?]+@@\x00', chunk):
            str_rva = sec_rva + m.start()
            td_rva = str_rva - 8
            if td_rva < 0:
                continue
            spare = struct.unpack_from("<I", img, td_rva + 4)[0]
            if spare != 0:
                continue
            td_va = load_base + td_rva
            raw = m.group(0)[:-1].decode("ascii", errors="ignore")
            td_names[td_va] = demangle_msvc_rtti(raw)

    # Reverse index: for every reloc in .rdata whose value is a TypeDescriptor VA,
    # check if (site - 12) is a valid RTTICompleteObjectLocator (sig==0).
    col_map = {}  # col_va -> (class_name, offset, cd_offset)
    for site_va, target_va in relocs.items():
        if target_va not in td_names:
            continue
        if not in_ranges(site_va, rdata_ranges):
            continue
        col_va = site_va - 12
        sig = rd32(col_va)
        off = rd32(col_va + 4)
        cdoff = rd32(col_va + 8)
        chd_va = rd32(col_va + 16)
        if sig == 0 and off is not None and off < 0x10000 and cdoff is not None and cdoff < 0x10000:
            if chd_va and in_ranges(chd_va, rdata_ranges):
                chd_sig = rd32(chd_va)
                chd_nbase = rd32(chd_va + 8)
                if chd_sig == 0 and chd_nbase is not None and 1 <= chd_nbase <= 512:
                    col_map[col_va] = (td_names[target_va], off, cdoff)

    # Every reloc in .rdata pointing to a COL is (vtable_va - 4)!
    vtables = []
    vtable_meta_sites = set()
    for site_va, target_va in relocs.items():
        if target_va in col_map and in_ranges(site_va, rdata_ranges):
            vtable_meta_sites.add(site_va)
            vtables.append((site_va + 4, col_map[target_va]))
    vtables.sort(key=lambda x: x[0])

    # Walk each vtable's consecutive relocated code pointers
    vtable_methods = {}  # method_va -> set of class names
    vtable_seeds = set()
    adjustor_targets = set()

    for vt_va, (cls_name, offset, cdoff) in vtables:
        slot_va = vt_va
        slots = []
        while slot_va < img_end:
            if slot_va in vtable_meta_sites:
                break
            fn_va = relocs.get(slot_va)
            if fn_va is None or not (code_start <= fn_va < code_end):
                break
            slots.append(fn_va)
            vtable_seeds.add(fn_va)
            vtable_methods.setdefault(fn_va, set()).add(cls_name)
            # Check for MSVC adjustor thunk (sub/add ecx, imm; jmp rel32)
            rva = fn_va - load_base
            if 0 <= rva <= img_len - 12:
                b = img[rva:rva + 12]
                tgt = None
                if b[0:2] in (b"\x83\xE9", b"\x83\xC1") and b[3] == 0xE9:  # sub/add ecx, imm8; jmp rel32
                    rel = struct.unpack_from("<i", b, 4)[0]
                    tgt = (fn_va + 8 + rel) & 0xFFFFFFFF
                elif b[0:2] in (b"\x81\xE9", b"\x81\xC1") and b[6] == 0xE9:  # sub/add ecx, imm32; jmp rel32
                    rel = struct.unpack_from("<i", b, 7)[0]
                    tgt = (fn_va + 11 + rel) & 0xFFFFFFFF
                elif b[0:3] == b"\x2B\x49\xFC" and b[3] == 0xE9:  # sub ecx, [ecx-4]; jmp rel32
                    rel = struct.unpack_from("<i", b, 4)[0]
                    tgt = (fn_va + 8 + rel) & 0xFFFFFFFF
                if tgt and code_start <= tgt < code_end:
                    adjustor_targets.add(tgt)
                    vtable_methods.setdefault(tgt, set()).add(cls_name)
            slot_va += 4

    # 4. Scan MSVC C++ EH FuncInfo tables in .rdata (magic 0x19930520..0x19930522)
    # Every __ehhandler stub in .text does `mov eax, FuncInfoVA; jmp __CxxFrameHandler3`.
    # Scanning .rdata for 4-byte-aligned FuncInfo magics is instant and recovers every
    # unwind thunk and catch handler!
    for lo, hi in rdata_ranges:
        sec_rva = (lo - load_base + 3) & ~3
        sec_end = min(img_len - 28, hi - load_base)
        for rva in range(sec_rva, sec_end, 4):
            magic = struct.unpack_from("<I", img, rva)[0]
            if (magic & 0x1FFFFFFF) not in (0x19930520, 0x19930521, 0x19930522):
                continue
            max_state, p_unwind, n_try, p_try = struct.unpack_from("<IIII", img, rva + 4)
            if max_state > 4096 or n_try > 512:
                continue
            if p_unwind and in_ranges(p_unwind, rdata_ranges) and max_state > 0:
                # Verify unwind map entries look valid
                ok = True
                actions = []
                for k in range(max_state):
                    to_st = rd32(p_unwind + k * 8)
                    act = rd32(p_unwind + k * 8 + 4)
                    if to_st is None or act is None:
                        ok = False
                        break
                    if to_st != 0xFFFFFFFF and to_st >= max_state:
                        ok = False
                        break
                    if act != 0 and not (code_start <= act < code_end):
                        ok = False
                        break
                    if act != 0:
                        actions.append(act)
                if ok:
                    eh_funclets.update(actions)
            if p_try and in_ranges(p_try, rdata_ranges) and n_try > 0:
                for k in range(n_try):
                    try_lo = rd32(p_try + k * 20)
                    try_hi = rd32(p_try + k * 20 + 4)
                    catch_hi = rd32(p_try + k * 20 + 8)
                    n_catches = rd32(p_try + k * 20 + 12)
                    p_handlers = rd32(p_try + k * 20 + 16)
                    if (try_lo is None or p_handlers is None or
                            n_catches == 0 or n_catches > 32 or
                            not in_ranges(p_handlers, rdata_ranges)):
                        continue
                    if try_lo <= try_hi <= catch_hi <= max_state:
                        for c in range(n_catches):
                            addr_of_handler = rd32(p_handlers + c * 16 + 12)
                            if addr_of_handler and code_start <= addr_of_handler < code_end:
                                eh_funclets.add(addr_of_handler)

    # 5. Relocated .rdata/.data -> .text code pointers (callbacks, GNatives[], non-RTTI vtables)
    # Exclude known switch-table destinations (identified in .text by `jmp [reg*4 + disp32]` / `jmp [disp32 + reg*4]`)
    switch_table_vas = set()
    for lo, hi in text_ranges:
        sec_rva = lo - load_base
        sec_end = min(img_len, hi - load_base)
        chunk = img[sec_rva:sec_end]
        # FF 24 [85|8D|95|9D|AD|B5|BD] disp32  -> jmp dword ptr [reg*4 + disp32]
        for m in re.finditer(rb'\xFF\x24[\x85\x8D\x95\x9D\xAD\xB5\xBD]', chunk):
            pos = m.end()
            if pos + 4 <= len(chunk):
                tva = struct.unpack_from("<I", chunk, pos)[0]
                if load_base <= tva < img_end:
                    switch_table_vas.add(tva)

    switch_entry_sites = set()
    for tva in switch_table_vas:
        cur = tva
        for _ in range(512):
            v = relocs.get(cur)
            if v is None or not (code_start <= v < code_end):
                break
            switch_entry_sites.add(cur)
            cur += 4

    reloc_data_code_ptrs = set()
    reloc_text_code_ptrs = set()
    for site_va, target_va in relocs.items():
        if not (code_start <= target_va < code_end):
            continue
        if site_va in switch_entry_sites:
            continue
        if in_ranges(site_va, text_ranges):
            # Capture immediate function pointers embedded in .text instructions
            # (push imm32 = 0x68, mov reg, imm32 = 0xB8..0xBF, mov [mem], imm32 = 0xC7)
            # such as CRT FlsAlloc fallbacks, CreateThread procs, atexit/qsort callbacks!
            rva = site_va - load_base
            is_imm_ptr = False
            if rva >= 1 and img[rva - 1] in (0x68, 0xB8, 0xB9, 0xBA, 0xBB, 0xBC, 0xBD, 0xBE, 0xBF):
                is_imm_ptr = True
            elif (rva >= 2 and img[rva - 2] == 0xC7) or (rva >= 3 and img[rva - 3] == 0xC7) or (rva >= 6 and img[rva - 6] == 0xC7):
                is_imm_ptr = True
            if is_imm_ptr:
                reloc_text_code_ptrs.add(target_va)
            continue
        if in_ranges(site_va, rdata_ranges) or in_ranges(site_va, data_ranges):
            reloc_data_code_ptrs.add(target_va)

    # Combine authoritative seeds
    all_seeds = hard_seeds | xc_seeds | export_seeds | seh_seeds | vtable_seeds | adjustor_targets | eh_funclets | reloc_data_code_ptrs | reloc_text_code_ptrs
    # Exclude CLR stub in EXE
    if mod_id == "exe":
        all_seeds.discard(0x020EBDB8)

    # Serialize class->methods and method->classes cleanly for editor classifier
    method_classes = {f"0x{va:08X}": sorted(cls_set) for va, cls_set in vtable_methods.items()}

    out_dir = os.path.join(REPO_ROOT, "tools", "analysis")
    os.makedirs(out_dir, exist_ok=True)
    out_path = os.path.join(out_dir, f"seeds_{mod_id}.json")

    doc = {
        "module_id": mod_id,
        "name": mod["name"],
        "load_base": mod["load_base"],
        "code_start": mod["code_start"],
        "code_end": mod["code_end"],
        "stats": {
            "hard_seeds": len(hard_seeds),
            "xc_initializers": len(xc_seeds),
            "exports": len(export_seeds),
            "safeseh": len(seh_seeds),
            "rtti_type_descriptors": len(td_names),
            "rtti_vtables": len(vtables),
            "vtable_methods": len(vtable_seeds),
            "adjustor_targets": len(adjustor_targets),
            "eh_funclets": len(eh_funclets),
            "reloc_data_code_ptrs": len(reloc_data_code_ptrs),
            "switch_tables_detected": len(switch_table_vas),
            "total_unique_seeds": len(all_seeds),
        },
        "xc_initializers": [f"0x{va:08X}" for va in sorted(xc_seeds)],
        "safeseh": [f"0x{va:08X}" for va in sorted(seh_seeds)],
        "eh_funclets": [f"0x{va:08X}" for va in sorted(eh_funclets)],
        "all_seeds": [f"0x{va:08X}" for va in sorted(all_seeds)],
        "vtable_method_classes": method_classes,
    }
    with open(out_path, "w") as f:
        json.dump(doc, f)

    dt = time.time() - t0
    st = doc["stats"]
    print(f"  [{mod_id:24s}] seeds={st['total_unique_seeds']:6d} "
          f"(xc={st['xc_initializers']:5d}, seh={st['safeseh']:5d}, "
          f"rtti_vt={st['rtti_vtables']:5d}, vt_meth={st['vtable_methods']:5d}, "
          f"eh={st['eh_funclets']:5d}, reloc_dc={st['reloc_data_code_ptrs']:5d}, "
          f"sw_tbl={st['switch_tables_detected']:4d})  [{dt:.1f}s]")
    pe.close()
    return doc["stats"]


def main():
    meta_path = os.path.join(REPO_ROOT, "recomp", "modules_meta.json")
    with open(meta_path) as f:
        meta = json.load(f)

    target_ids = set(sys.argv[1:]) if len(sys.argv) > 1 else None
    print("=== Phase 2b: Authoritative Seeding & MSVC RTTI/VTable Scan ===")
    t_all = time.time()
    for mod in meta["modules"]:
        if target_ids and mod["id"] not in target_ids:
            continue
        scan_module(mod)
    print(f"\n[*] Completed seeding in {time.time() - t_all:.1f}s")


if __name__ == "__main__":
    main()
