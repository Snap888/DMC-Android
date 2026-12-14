#!/usr/bin/env python3
"""
tools/instrument_cxx_try.py — Exact MSVC C++ try/catch setjmp checkpoint instrumentor.

Scans all 13 PE32 modules (DMC-DevilMayCry.exe + 12 gameplay DLLs) for SafeSEH
C++ EH3 handlers with `nTryBlocks > 0` (~73 in EXE), ensures every catch funclet
and continuation `resume_va` is lifted, and injects per-function `dmc_eh_frame_t`
`setjmp` checkpoints ONLY into those ~73 catching functions so recoverable C++
exceptions (like UE3 `StaticLoadObject` -> `appThrowf` -> `catch(const TCHAR*)`)
unwind strictly to the catching function's host C frame and return cleanly into
its caller (e.g. `UEngine::Init`).
"""

import argparse
import glob
import json
import os
import re
import struct
import subprocess
import sys

import capstone
import pefile

REPO_ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
MARKER = "/* DMC_CXX_TRY_CHECKPOINT */"


def scan_module_try_handlers(mod):
    pe_path = os.path.join(REPO_ROOT, mod["analysis_path"])
    pe = pefile.PE(pe_path, fast_load=True)
    pe.parse_data_directories(
        directories=[pefile.DIRECTORY_ENTRY["IMAGE_DIRECTORY_ENTRY_LOAD_CONFIG"]]
    )
    img = pe.get_memory_mapped_image()
    base = int(mod["load_base"], 16)
    orig_base = pe.OPTIONAL_HEADER.ImageBase
    delta = base - orig_base
    c_lo = int(mod["code_start"], 16)
    c_hi = int(mod["code_end"], 16)
    md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_32)

    results = []
    if not hasattr(pe, "DIRECTORY_ENTRY_LOAD_CONFIG"):
        pe.close()
        return results

    lc = pe.DIRECTORY_ENTRY_LOAD_CONFIG.struct
    seh_va = getattr(lc, "SEHandlerTable", 0)
    n_seh = getattr(lc, "SEHandlerCount", 0)
    if not seh_va or not n_seh:
        pe.close()
        return results

    seh_off = seh_va - orig_base
    for i in range(n_seh):
        if seh_off + (i + 1) * 4 > len(img):
            break
        rva = struct.unpack_from("<I", img, seh_off + i * 4)[0]
        hva = base + rva
        if rva + 48 > len(img):
            continue
        b = img[rva : rva + 48]
        for k in range(40):
            if b[k] == 0xB8 and (
                b[k + 5] == 0xE9 or (b[k + 5] == 0xFF and b[k + 6] == 0x25)
            ):
                fi_raw = struct.unpack_from("<I", b, k + 1)[0]
                fi = fi_raw + delta
                foff = fi_raw - orig_base
                if 0 <= foff < len(img) - 24:
                    magic = struct.unpack_from("<I", img, foff)[0]
                    if (magic & 0xFFFFFFF8) == 0x19930520:
                        ntry = struct.unpack_from("<I", img, foff + 12)[0]
                        ptry_raw = struct.unpack_from("<I", img, foff + 16)[0]
                        if ntry > 0 and 0 <= ptry_raw - orig_base < len(img) - 20:
                            funclets = []
                            resumes = set()
                            for t in range(ntry):
                                toff = (ptry_raw - orig_base) + t * 20
                                if toff + 20 > len(img):
                                    continue
                                ncatch = struct.unpack_from("<i", img, toff + 12)[0]
                                ph_raw = struct.unpack_from("<I", img, toff + 16)[0]
                                for h in range(max(0, ncatch)):
                                    hoff = (ph_raw - orig_base) + h * 16
                                    if hoff + 16 > len(img):
                                        continue
                                    fva_raw = struct.unpack_from("<I", img, hoff + 12)[0]
                                    fva = fva_raw + delta
                                    if c_lo <= fva < c_hi:
                                        funclets.append(fva)
                                    fo = fva_raw - orig_base
                                    if 0 <= fo < len(img) - 4:
                                        insns = list(md.disasm(img[fo : fo + 1024], fva))
                                        for idx_i, ins in enumerate(insns):
                                            if ins.mnemonic == "mov" and ins.op_str.startswith("eax, 0x"):
                                                try:
                                                    cand = int(ins.op_str.split(", ")[1], 16) + delta
                                                    if c_lo <= cand < c_hi:
                                                        if any(
                                                            x.mnemonic == "ret"
                                                            for x in insns[idx_i + 1 : idx_i + 8]
                                                        ):
                                                            resumes.add(cand)
                                                except ValueError:
                                                    pass
                                            if ins.mnemonic == "int3":
                                                break
                            results.append((mod["id"], hva, fi, funclets, sorted(resumes)))
                break
    pe.close()
    return results


def load_lifted_vas():
    lifted = set()
    decls = os.path.join(REPO_ROOT, "recomp", "recomp_decls.h")
    with open(decls, "r", encoding="utf-8") as f:
        for line in f:
            if line.startswith("void L_"):
                lifted.add(int(line[7:15], 16))
    return lifted


def instrument_function_body(body: str, resume_vas: list) -> str:
    if MARKER in body:
        return body

    # Find opening brace line
    brace_pos = body.find("{\n")
    if brace_pos == -1:
        return body

    # Find the SEH frame install: FS_WR32(c, (0x00000000u), <REG>);
    fs_m = re.search(
        r"(^[ \t]*FS_WR32\(c,\s*\(0x00000000u\),\s*(c->[a-z0-9]+)\);[^\n]*\n)",
        body,
        re.MULTILINE,
    )
    if not fs_m:
        return body

    reg_expr = fs_m.group(2)

    # Check which resume_vas are ALREADY labels inside this exact function body
    local_labels = set()
    for m in re.finditer(r"^L_([0-9A-Fa-f]{8}):", body, re.MULTILINE):
        local_labels.add(int(m.group(1), 16))

    # Build switch cases for local labels
    cases = []
    for rva in resume_vas:
        if rva in local_labels:
            cases.append(f"            case 0x{rva:08X}u: goto L_{rva:08X};")

    case_block = "\n".join(cases)
    if case_block:
        resume_code = (
            f"        switch (_eh_res) {{\n"
            f"{case_block}\n"
            f"            default: if (_eh_res) {{ dispatch(c, _eh_res); }} "
            f"if (_eh_pushed) {{ dmc_eh_pop_frame(_eh_tctx, &_eh_chk); _eh_pushed = 0; }} return;\n"
            f"        }}\n"
        )
    else:
        resume_code = (
            f"        if (_eh_res) {{ dispatch(c, _eh_res); }}\n"
            f"        if (_eh_pushed) {{ dmc_eh_pop_frame(_eh_tctx, &_eh_chk); _eh_pushed = 0; }}\n"
            f"        return;\n"
        )

    checkpoint_snippet = (
        f"    {MARKER}\n"
        f"    dmc_eh_push_frame(_eh_tctx, &_eh_chk, {reg_expr}, {reg_expr} + 12u);\n"
        f"    _eh_pushed = 1;\n"
        f"    if (setjmp(_eh_chk.jb) != 0) {{\n"
        f"        uint32_t _eh_res = _eh_chk.resume_va;\n"
        f"{resume_code}"
        f"    }}\n"
    )

    decl_snippet = (
        "    dmc_thread_ctx_t *volatile _eh_tctx = dmc_thread_current();\n"
        "    dmc_eh_frame_t _eh_chk;\n"
        "    volatile int _eh_pushed = 0;\n"
    )

    # Replace every `return;` in the original body (BEFORE inserting checkpoint) with pop+return
    # so `_eh_chk` is ALWAYS popped on every exit path, AFTER any preceding dispatch(...) returns.
    prefix = body[: brace_pos + 2]
    rest = body[brace_pos + 2 :]

    # Re-locate FS_WR32 inside `rest`
    fs_m2 = re.search(
        r"(^[ \t]*FS_WR32\(c,\s*\(0x00000000u\),\s*(c->[a-z0-9]+)\);[^\n]*\n)",
        rest,
        re.MULTILINE,
    )
    if not fs_m2:
        return body

    before_fs = rest[: fs_m2.end()]
    after_fs = rest[fs_m2.end() :]

    pop_ret = "{ if (_eh_pushed) { dmc_eh_pop_frame(_eh_tctx, &_eh_chk); _eh_pushed = 0; } return; }"
    after_fs_patched = re.sub(r"\breturn;", pop_ret, after_fs)

    return prefix + decl_snippet + before_fs + checkpoint_snippet + after_fs_patched


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--dry-run", action="store_true")
    args = ap.parse_args()

    meta = json.load(open(os.path.join(REPO_ROOT, "recomp", "modules_meta.json")))
    all_try = []
    for mod in meta["modules"]:
        res = scan_module_try_handlers(mod)
        if res:
            print(f"  [{mod['id']}] {len(res)} C++ try/catch handlers")
        all_try.extend(res)

    lifted = load_lifted_vas()
    exe_funclets = sorted({f for mid, _, _, fcs, _ in all_try if mid == "exe" for f in fcs})
    exe_resumes = sorted({r for mid, _, _, _, rs in all_try if mid == "exe" for r in rs})
    missing_exe = sorted((set(exe_funclets) | set(exe_resumes)) - lifted)

    print(
        f"[instrument_cxx_try] Total handlers={len(all_try)}, "
        f"EXE funclets={len(exe_funclets)}, EXE resumes={len(exe_resumes)}, "
        f"missing EXE entrypoints to lift={len(missing_exe)}"
    )

    # Map handler_va -> resume_vas
    handler_map = {}
    for mid, hva, fi, fcs, rs in all_try:
        handler_map[hva] = (mid, rs)

    if args.dry_run:
        if missing_exe:
            print("  Sample missing EXE entrypoints:", [f"0x{x:08X}" for x in missing_exe[:20]])
        return 0

    # 1. Lift any missing EXE catch funclets / resume VAs incrementally via unprune_fast.py!
    if missing_exe:
        cmd = [sys.executable, os.path.join(REPO_ROOT, "tools", "unprune_fast.py")]
        for va in missing_exe:
            cmd += ["--add-va", f"0x{va:08X}"]
        print(f"[instrument_cxx_try] Lifting {len(missing_exe)} missing EXE EH entrypoints via unprune_fast.py...")
        rc = subprocess.call(cmd)
        if rc != 0:
            print("[instrument_cxx_try] ERROR: unprune_fast.py failed!", file=sys.stderr)
            return rc

    # 2. Scan all lifted C TUs for functions that push any try/catch handler VA
    tu_files = []
    for sub in ("exe", "physx", "apex", "ntjobcode"):
        tu_files.extend(sorted(glob.glob(os.path.join(REPO_ROOT, "recomp", sub, "*.c"))))

    # Pre-compile regex matching any try/catch handler hex literal
    # In lifted code: `push32(c, GVA(0x020F582B));` or `push32(c, 0x020F582Bu);`
    handler_hex_set = {f"{hva:08X}": hva for hva in handler_map}
    push_re = re.compile(
        r"push32\(c,\s*(?:GVA\()?0x([0-9A-Fa-f]{8})u?\)?\);"
    )
    func_split_re = re.compile(r"(?=^void L_[0-9A-Fa-f]{8}\(CPU \*c\))", re.MULTILINE)

    files_modified = 0
    funcs_instrumented = 0
    matched_handlers = set()

    for path in tu_files:
        txt = open(path, "r", encoding="utf-8", errors="ignore").read()
        # Fast pre-check
        found_in_file = False
        for m in push_re.finditer(txt):
            if m.group(1).upper() in handler_hex_set:
                found_in_file = True
                break
        if not found_in_file:
            continue

        parts = func_split_re.split(txt)
        changed = False
        for idx in range(1, len(parts)):
            fn_body = parts[idx]
            fn_handlers = []
            for m in push_re.finditer(fn_body):
                hx = m.group(1).upper()
                if hx in handler_hex_set:
                    fn_handlers.append(handler_hex_set[hx])
            if not fn_handlers:
                continue
            resumes = []
            for hva in fn_handlers:
                matched_handlers.add(hva)
                resumes.extend(handler_map[hva][1])
            new_body = instrument_function_body(fn_body, sorted(set(resumes)))
            if new_body != fn_body:
                parts[idx] = new_body
                funcs_instrumented += 1
                changed = True

        if changed or (MARKER in "".join(parts) and '#include "../eh32.h"' not in "".join(parts)):
            new_txt = "".join(parts)
            if '#include "../eh32.h"' not in new_txt:
                new_txt = new_txt.replace(
                    '#include "../cpu32.h"',
                    '#include "../cpu32.h"\n#include "../eh32.h"',
                    1,
                )
            with open(path, "w", encoding="utf-8") as f:
                f.write(new_txt)
            files_modified += 1

    print(
        f"[instrument_cxx_try] Done! Instrumented {funcs_instrumented} functions across "
        f"{files_modified} TU files (matched {len(matched_handlers)}/{len(handler_map)} handlers)."
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
