#!/usr/bin/env python3
"""
Phase 2 Multi-Module PE32 Rebaser & Metadata Generator (tools/rebase_modules.py).

Produces workspace-local rebased copies of the 13 locked active gameplay binaries
inside tools/rebased/ (original Binaries/ files are read-only and never modified),
verifies every binary's SHA-256 against the Phase-0 integrity manifest, validates
zero VA overlaps, and writes recomp/modules_meta.json.

Phase 2a Probe Proof:
  NTPhysX_Loader_x86_s.dll [0x1000E000] -> "NTPhysX_Core_x86_r.dll"
  NTPhysX_Loader_x86_s.dll [0x1000E004] -> "NTPhysX_Cooking_x86_r.dll"
Therefore NTPhysX_Core_x86_r.dll and NTPhysX_Cooking_x86_r.dll are locked active.
"""

import hashlib
import json
import os
import shutil
import sys
import pefile

REPO_ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
sys.path.insert(0, os.path.join(REPO_ROOT, "tools", "pcrecomp", "tools", "pe"))
from rebase import rebase as pcrecomp_rebase  # noqa: E402

# Fixed Multi-Module 32-Bit Guest VA Map (AGENTS.md Section 3.4)
ACTIVE_MODULES = [
    {
        "id": "exe",
        "group": "exe",
        "name": "DMC-DevilMayCry.exe",
        "rel_path": "Binaries/Win32/DMC-DevilMayCry.exe",
        "load_base": 0x00400000,
        "slot_size": 0x02E00000,
        "expected_sha256": "9e18a39024b2fd31d1bc43e4dc6d71f02f3a50842d3ea86a834bf29b76880d6d",
        "native_entry_va": 0x0208FC8D,
    },
    {
        "id": "physx_loader",
        "group": "physx",
        "name": "NTPhysX_Loader_x86_s.dll",
        "rel_path": "Binaries/Win32/NTPhysX_Loader_x86_s.dll",
        "load_base": 0x10000000,
        "slot_size": 0x00100000,
        "expected_sha256": "ba868ebb12e07b58a0ea3c8b6db7ebebaca202514b3c1f9dfce85f1f901ba93d",
    },
    {
        "id": "physx_core_r",
        "group": "physx",
        "name": "NTPhysX_Core_x86_r.dll",
        "rel_path": "Binaries/Win32/NTPhysX_Core_x86_r.dll",
        "load_base": 0x10100000,
        "slot_size": 0x00500000,
        "expected_sha256": "aa69cad752fd3dc7fc625d21e6d693540d0bb2a9d3c76ccdd2824454b6e38f22",
    },
    {
        "id": "physx_cooking_r",
        "group": "physx",
        "name": "NTPhysX_Cooking_x86_r.dll",
        "rel_path": "Binaries/Win32/NTPhysX_Cooking_x86_r.dll",
        "load_base": 0x10600000,
        "slot_size": 0x00200000,
        "expected_sha256": "46d5b9aaad0c225deeeb37699b1c7147c2b390c4256f3d881b7235a0a45e764c",
    },
    {
        "id": "physx_char_s",
        "group": "physx",
        "name": "NTPhysX_Character_x86_s.dll",
        "rel_path": "Binaries/Win32/NTPhysX_Character_x86_s.dll",
        "load_base": 0x10800000,
        "slot_size": 0x00100000,
        "expected_sha256": "e95e73990b1eac350e0cf4bcd41ae03f7fc49556d2c0cf34ec14ef66bbe5b2da",
    },
    {
        "id": "physx_ext_s",
        "group": "physx",
        "name": "NTPhysX_Extensions_x86_s.dll",
        "rel_path": "Binaries/Win32/NTPhysX_Extensions_x86_s.dll",
        "load_base": 0x10900000,
        "slot_size": 0x00100000,
        "expected_sha256": "2630b1d5bb3fa848bac6ee54151401f47ed5a2bed21b9d4a0b4deda20b8ab1f8",
    },
    {
        "id": "apex_framework",
        "group": "apex",
        "name": "ApexFramework_x86.dll",
        "rel_path": "Binaries/Win32/ApexFramework_x86.dll",
        "load_base": 0x10A00000,
        "slot_size": 0x00200000,
        "expected_sha256": "fb22b5fa6cdb7c491e543ecc0001db1dfe0cfb5fe184cd7a1269d66c6e2d1c09",
    },
    {
        "id": "apex_clothing",
        "group": "apex",
        "name": "APEX_Clothing_x86.dll",
        "rel_path": "Binaries/Win32/APEX_Clothing_x86.dll",
        "load_base": 0x10C00000,
        "slot_size": 0x00200000,
        "expected_sha256": "6d3e83b50d9e02f6fadc4a58e7f838d3a0f39318bef5f46a2a06831264bf4d4b",
    },
    {
        "id": "apex_destructible",
        "group": "apex",
        "name": "APEX_Destructible_x86.dll",
        "rel_path": "Binaries/Win32/APEX_Destructible_x86.dll",
        "load_base": 0x10E00000,
        "slot_size": 0x00200000,
        "expected_sha256": "c2120762c352e8266b2e5158ffa97aef616fdba36d003932c7dbe596e7dc78f0",
    },
    {
        "id": "apex_framework_legacy",
        "group": "apex",
        "name": "APEX_Framework_Legacy_x86.dll",
        "rel_path": "Binaries/Win32/APEX_Framework_Legacy_x86.dll",
        "load_base": 0x11000000,
        "slot_size": 0x00100000,
        "expected_sha256": "358e3078847af6e11fdad4371492d06daae0b83cb317086cc5318e3d613c3e0b",
    },
    {
        "id": "apex_clothing_legacy",
        "group": "apex",
        "name": "APEX_Clothing_Legacy_x86.dll",
        "rel_path": "Binaries/Win32/APEX_Clothing_Legacy_x86.dll",
        "load_base": 0x11100000,
        "slot_size": 0x00100000,
        "expected_sha256": "9ee1ff80367d84c793ba760c8ee4f86fab227410999825d6e6d14fb1b26f437e",
    },
    {
        "id": "apex_destructible_legacy",
        "group": "apex",
        "name": "APEX_Destructible_Legacy_x86.dll",
        "rel_path": "Binaries/Win32/APEX_Destructible_Legacy_x86.dll",
        "load_base": 0x11200000,
        "slot_size": 0x00100000,
        "expected_sha256": "4b0458de6b4c7faddde233d867e0a8a6100152cc5e87cfb3950615a23a2f8c2e",
    },
    {
        "id": "ntjobcode",
        "group": "ntjobcode",
        "name": "NTJobCode.dll",
        "rel_path": "Binaries/NTJobCode/windows/submission/NTJobCode.dll",
        "load_base": 0x11300000,
        "slot_size": 0x00100000,
        "expected_sha256": "5330364207ebc9d6ecee1397acae16279c349b24ee3f3ac308df681661da0708",
    },
]


def sha256_file(path: str) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as f:
        while True:
            b = f.read(1 << 20)
            if not b:
                break
            h.update(b)
    return h.hexdigest()


def main():
    rebased_dir = os.path.join(REPO_ROOT, "tools", "rebased")
    os.makedirs(rebased_dir, exist_ok=True)

    meta_modules = []
    spans = []

    for spec in ACTIVE_MODULES:
        src_path = os.path.join(REPO_ROOT, spec["rel_path"])
        got_sha = sha256_file(src_path)
        if got_sha != spec["expected_sha256"]:
            raise RuntimeError(f"SHA-256 mismatch for {spec['name']}: {got_sha} != {spec['expected_sha256']}")

        load_base = spec["load_base"]
        slot_size = spec["slot_size"]

        if spec["id"] == "exe":
            # Main executable stays at its preferred base 0x00400000; read directly (zero duplication of 45 MB)
            out_path = src_path
            pe = pefile.PE(src_path, fast_load=True)
            img_size = pe.OPTIONAL_HEADER.SizeOfImage
            linked = pe.OPTIONAL_HEADER.ImageBase
            assert linked == load_base, f"EXE preferred base mismatch: 0x{linked:08X}"
        else:
            out_path = os.path.join(rebased_dir, spec["name"])
            rebased_bytes, img_size, linked = pcrecomp_rebase(src_path, load_base)
            with open(out_path, "wb") as f:
                f.write(rebased_bytes)
            pe = pefile.PE(data=rebased_bytes, fast_load=True)

        assert img_size <= slot_size, f"{spec['name']} SizeOfImage 0x{img_size:X} > slot 0x{slot_size:X}"
        spans.append((load_base, load_base + img_size, spec["name"]))

        pe.parse_data_directories(directories=[
            pefile.DIRECTORY_ENTRY["IMAGE_DIRECTORY_ENTRY_EXPORT"],
            pefile.DIRECTORY_ENTRY["IMAGE_DIRECTORY_ENTRY_IMPORT"],
            pefile.DIRECTORY_ENTRY["IMAGE_DIRECTORY_ENTRY_LOAD_CONFIG"],
        ])

        text_sec = None
        for s in pe.sections:
            if s.Characteristics & 0x20000000:
                text_sec = s
                break
        code_start = load_base + text_sec.VirtualAddress
        code_end = code_start + text_sec.Misc_VirtualSize

        exports = {}
        if hasattr(pe, "DIRECTORY_ENTRY_EXPORT"):
            for sym in pe.DIRECTORY_ENTRY_EXPORT.symbols:
                if getattr(sym, "forwarder", None):
                    continue
                va = load_base + sym.address
                if code_start <= va < code_end:
                    name = sym.name.decode("ascii", errors="ignore") if sym.name else f"ord_{sym.ordinal}"
                    exports[f"0x{va:08X}"] = name

        imports = {}
        if hasattr(pe, "DIRECTORY_ENTRY_IMPORT"):
            for d in pe.DIRECTORY_ENTRY_IMPORT:
                dname = d.dll.decode("ascii", errors="ignore")
                for imp in d.imports:
                    fname = imp.name.decode("ascii", errors="ignore") if imp.name else f"#{imp.ordinal}"
                    imports[f"0x{imp.address:08X}"] = {
                        "dll": dname,
                        "func": fname,
                        "is_ordinal": imp.name is None,
                        "ordinal": imp.ordinal if imp.name is None else 0,
                    }

        entry_va = (load_base + pe.OPTIONAL_HEADER.AddressOfEntryPoint) if pe.OPTIONAL_HEADER.AddressOfEntryPoint else 0

        entry = {
            "id": spec["id"],
            "group": spec["group"],
            "name": spec["name"],
            "orig_rel_path": spec["rel_path"],
            "analysis_path": os.path.relpath(out_path, REPO_ROOT).replace("\\", "/"),
            "sha256": got_sha,
            "preferred_base": f"0x{linked:08X}",
            "load_base": f"0x{load_base:08X}",
            "slot_size": f"0x{slot_size:08X}",
            "size_of_image": f"0x{img_size:08X}",
            "code_start": f"0x{code_start:08X}",
            "code_end": f"0x{code_end:08X}",
            "entry_va": f"0x{entry_va:08X}",
            "native_entry_va": f"0x{spec.get('native_entry_va', entry_va):08X}",
            "export_count": len(exports),
            "import_count": len(imports),
            "exports": exports,
            "imports": imports,
        }
        meta_modules.append(entry)
        pe.close()
        print(f"  [{spec['group']:9s}] {spec['name']:34s} 0x{load_base:08X}-0x{load_base+img_size:08X} "
              f"code=0x{code_start:08X}-0x{code_end:08X} exp={len(exports):3d} imp={len(imports):4d}")

    # Verify zero overlaps
    spans.sort()
    for (a0, a1, an), (b0, b1, bn) in zip(spans, spans[1:]):
        if a1 > b0:
            raise RuntimeError(f"VA overlap: {an} [0x{a0:08X}..0x{a1:08X}) vs {bn} [0x{b0:08X}..0x{b1:08X})")

    out_json = os.path.join(REPO_ROOT, "recomp", "modules_meta.json")
    doc = {
        "schema": "dmc_recomp_modules_meta_v1",
        "physx_loader_probe": {
            "loader_dll": "NTPhysX_Loader_x86_s.dll",
            "core_ptr_va": "0x1000E000",
            "core_target": "NTPhysX_Core_x86_r.dll",
            "cooking_ptr_va": "0x1000E004",
            "cooking_target": "NTPhysX_Cooking_x86_r.dll",
        },
        "hle_base": "0xE5000000",
        "hle_stride": 8,
        "modules": meta_modules,
    }
    with open(out_json, "w") as f:
        json.dump(doc, f, indent=2)
    print(f"\n[*] Wrote {out_json} ({len(meta_modules)} active modules, 0 overlaps)")


if __name__ == "__main__":
    main()
