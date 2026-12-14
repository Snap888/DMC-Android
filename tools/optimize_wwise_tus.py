#!/usr/bin/env python3
"""
tools/optimize_wwise_tus.py — Registerized + NEON v4f32 Optimizer for Wwise Lifted TUs.

Reads the pristine lifted TUs for Wwise (recomp_exe_0154..0161, recomp_exe_unpruned_0012,
recomp_exe_split_0000) and generates optimized counterparts under:
    recomp/exe/wwise_fast/<stem>_fast.c

Original lifted TUs in recomp/exe/ remain 100% untouched so host A/B parity tests can
compare original vs optimized functions bit-for-bit.

Transformations applied to all eligible Wwise functions (0x01EAE000..0x01F4D000):
  1. Scalarized FastRegs (GPRs + EFLAGS + FXMM xmm0..xmm7) passed as
     `FastRegs * restrict c` alongside `uint8_t * const restrict _gm = g_guest_mem`,
     eliminating C pointer aliasing with `g_guest_mem` and enabling dead-flag elimination.
  2. Native 128-bit vector SSE (v4f32/v4u32) for addps/subps/mulps/divps/minps/maxps/
     xorps/pxor/shufps/unpcklps/unpckhps.
  3. Zero-spill intra-TU calls `L_YYYYYYYY_fast(c, _c_orig, _gm)` so entire Vorbis,
     Resampler, Mixer, and RoomVerb/FX call chains execute in hardware registers.
  4. Inline hot CRT thunks (`memset`, `memcpy`, `_CIpow`, `_alloca_probe_16`).
  5. AArch64 hardware Flush-To-Zero (FPCR.FZ) around `CAkLEngine::Perform` (`L_01EC5600`),
     matching Wwise's original `ldmxcsr |= 0x8000`.
"""

import os
import re
import sys

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT_DIR = os.path.join(REPO_ROOT, "recomp", "exe", "wwise_fast")

TARGET_TUS = (
    [f"recomp/exe/recomp_exe_{i:04d}.c" for i in range(154, 162)]
    + [
        "recomp/exe/recomp_exe_unpruned_0012.c",
        "recomp/exe/recomp_exe_split_0000.c",
    ]
)

WWISE_VA_MIN = 0x01EAE000
WWISE_VA_MAX = 0x01F4D000
MAX_FAST_LINES = 3000

DISQUALIFY_TOKENS = (
    "do_cpuid",
    "do_rdtsc",
    "c->mm[",
    "c->mxcsr",
    "RECOMP_TODO",
    "atomic_",
    "eflags_pack",
    "eflags_unpack",
    "bit_string_op",
    "rdf80",
    "wrf80",
    "op_rcl",
    "op_rcr",
    "op_shld",
    "op_shrd",
    "op_bittest",
    "fxam_op",
    "fprem",
)

# Regexes for packed SSE vectorization (before c->xmm[N] -> c->xmmN)
RE_BIN_PS = re.compile(
    r"\{\s*XMM _s = ([^;]+);\s*XMM _d = (c->xmm\[[0-7]\]);\s*"
    r"\2\.f32\[0\] = _d\.f32\[0\] ([+\-*/]) _s\.f32\[0\];\s*"
    r"\2\.f32\[1\] = _d\.f32\[1\] \3 _s\.f32\[1\];\s*"
    r"\2\.f32\[2\] = _d\.f32\[2\] \3 _s\.f32\[2\];\s*"
    r"\2\.f32\[3\] = _d\.f32\[3\] \3 _s\.f32\[3\];\s*\}"
)
RE_MINMAX_PS = re.compile(
    r"\{\s*XMM _s = ([^;]+);\s*XMM _d = (c->xmm\[[0-7]\]);\s*"
    r"\2\.f32\[0\] = (sse_(?:min|max)f)\(_d\.f32\[0\], _s\.f32\[0\]\);\s*"
    r"\2\.f32\[1\] = \3\(_d\.f32\[1\], _s\.f32\[1\]\);\s*"
    r"\2\.f32\[2\] = \3\(_d\.f32\[2\], _s\.f32\[2\]\);\s*"
    r"\2\.f32\[3\] = \3\(_d\.f32\[3\], _s\.f32\[3\]\);\s*\}"
)
RE_BIT_PS = re.compile(
    r"\{\s*XMM _s = ([^;]+);\s*(c->xmm\[[0-7]\])\.u64\[0\] (\^|\&|\|)= _s\.u64\[0\];\s*"
    r"\2\.u64\[1\] \3= _s\.u64\[1\];\s*\}"
)
RE_SHUF_PS = re.compile(
    r"\{\s*XMM _s = ([^;]+);\s*XMM _d = (c->xmm\[[0-7]\]);\s*"
    r"\2\.u32\[0\] = (_[ds])\.u32\[([0-3])\];\s*"
    r"\2\.u32\[1\] = (_[ds])\.u32\[([0-3])\];\s*"
    r"\2\.u32\[2\] = (_[ds])\.u32\[([0-3])\];\s*"
    r"\2\.u32\[3\] = (_[ds])\.u32\[([0-3])\];\s*\}"
)

OP_TO_V4F = {"+": "wf_v4f_add", "-": "wf_v4f_sub", "*": "wf_v4f_mul", "/": "wf_v4f_div"}
OP_TO_V4U = {"^": "wf_v4u_xor", "&": "wf_v4u_and", "|": "wf_v4u_or"}


def vectorize_sse(body: str) -> str:
    body = RE_BIN_PS.sub(
        lambda m: f"{m.group(2)} = {OP_TO_V4F[m.group(3)]}({m.group(2)}, {m.group(1)});",
        body,
    )
    body = RE_MINMAX_PS.sub(
        lambda m: f"{m.group(2)} = {'wf_v4f_min' if 'min' in m.group(3) else 'wf_v4f_max'}({m.group(2)}, {m.group(1)});",
        body,
    )

    def repl_bit(m):
        src, dst, op = m.group(1).strip(), m.group(2), m.group(3)
        if op == "^" and src == dst:
            return f"{dst} = wf_v4u_zero();"
        return f"{dst} = {OP_TO_V4U[op]}({dst}, {src});"

    body = RE_BIT_PS.sub(repl_bit, body)

    def repl_shuf(m):
        src, dst = m.group(1), m.group(2)
        p0, i0 = m.group(3), m.group(4)
        p1, i1 = m.group(5), m.group(6)
        p2, i2 = m.group(7), m.group(8)
        p3, i3 = m.group(9), m.group(10)
        # Special case: broadcast single lane of dst (shufps xmmN, xmmN, 0x00/0x55/0xAA/0xFF)
        if src == dst and i0 == i1 == i2 == i3:
            return f"{{ uint32_t _b = {dst}.u32[{i0}]; {dst}.v4u = (v4u32){{ _b, _b, _b, _b }}; }}"
        return (
            f"{{ FXMM _s = {src}; FXMM _d = {dst}; "
            f"{dst}.v4u = (v4u32){{ {p0}.u32[{i0}], {p1}.u32[{i1}], {p2}.u32[{i2}], {p3}.u32[{i3}] }}; }}"
        )

    body = RE_SHUF_PS.sub(repl_shuf, body)
    # Any remaining XMM temporaries (e.g., punpcklwd/cmpleps/movmskps) -> FXMM
    body = re.sub(r"\bXMM\b", "FXMM", body)
    return body


def rewrite_fs_ops(body: str) -> str:
    # FS_RD{8,16,32}(c, off) -> wf_rd{8,16,32}(_gm, (uint32_t)(_c_orig->fs_base + (uint32_t)(off)))
    body = re.sub(
        r"\bFS_RD(8|16|32)\(c,\s*([^)]+)\)",
        r"wf_rd\1(_gm, (uint32_t)(_c_orig->fs_base + (uint32_t)(\2)))",
        body,
    )
    body = re.sub(
        r"\bFS_WR(8|16|32)\(c,\s*([^,]+),\s*([^)]+)\)",
        r"wf_wr\1(_gm, (uint32_t)(_c_orig->fs_base + (uint32_t)(\2)), \3)",
        body,
    )
    return body


def transform_body(fn_name: str, body: str, fast_set: set) -> str:
    # 1. Vectorize packed SSE before rewriting c->xmm[N]
    b = vectorize_sse(body)

    # 2. Rewrite TEB fs: accesses
    b = rewrite_fs_ops(b)

    # 3. Route x87 FPU state/helpers to _c_orig (keeps FastRegs free of dynamic st[8] array)
    b = re.sub(r"\bc->fpu_sw\b", "_c_orig->fpu_sw", b)
    b = re.sub(r"\bc->fpu_cw\b", "_c_orig->fpu_cw", b)
    b = re.sub(r"\bfpush\(c,", "fpush(_c_orig,", b)
    b = re.sub(r"\bfpop\(c\)", "fpop(_c_orig)", b)
    b = re.sub(r"\bfst\(c,", "fst(_c_orig,", b)
    b = re.sub(r"\bfcompare\(c,", "fcompare(_c_orig,", b)

    # 4. Scalarized XMM fields
    b = re.sub(r"\bc->xmm\[([0-7])\]", r"c->xmm\1", b)

    # 5. Restrict-qualified memory & stack helpers
    for op in (
        "rd8", "rd16", "rd32", "rd64",
        "wr8", "wr16", "wr32", "wr64",
        "rdss", "rdsd", "rdxm",
        "wrss", "wrsd", "wrxm",
        "rdf32", "rdf64", "rdi16", "rdi32", "rdi64",
        "wrf32", "wrf64",
        "wri16_trunc", "wri32_trunc", "wri64_trunc",
        "wri16", "wri32", "wri64",
    ):
        b = re.sub(rf"\b{op}\(", f"wf_{op}(_gm, ", b)

    b = re.sub(r"\bpush32\(c,\s*", "wf_push32(c, _gm, ", b)
    b = re.sub(r"\bpop32\(c\)", "wf_pop32(c, _gm)", b)
    b = re.sub(r"\bpush16\(c,\s*", "wf_push16(c, _gm, ", b)
    b = re.sub(r"\bpop16\(c\)", "wf_pop16(c, _gm)", b)

    # 6. FastRegs arithmetic/flag/shift/compare helpers
    for old, new in (
        ("flags_sub(", "wf_sub("),
        ("flags_add(", "wf_add("),
        ("flags_logicz(", "wf_logicz("),
        ("flags_incs(", "wf_incs("),
        ("flags_decs(", "wf_decs("),
        ("flags_adc(", "wf_adc("),
        ("flags_sbb(", "wf_sbb("),
        ("op_shl(", "wf_shl("),
        ("op_shr(", "wf_shr("),
        ("op_sar(", "wf_sar("),
        ("op_rol(", "wf_rol("),
        ("op_ror(", "wf_ror("),
        ("op_bsf(", "wf_bsf("),
        ("op_bsr(", "wf_bsr("),
        ("do_sahf(", "wf_do_sahf("),
        ("sse_compare(", "wf_sse_compare("),
        ("fcompare_eflags(", "wf_fcompare_eflags("),
        ("sse_load_ss(", "wf_sse_load_ss("),
        ("sse_load_sd(", "wf_sse_load_sd("),
    ):
        b = b.replace(old, new)

    # 7. Calls: inline hot CRT thunks, intra-TU _fast direct calls, and synced cross-TU / dispatch calls
    def repl_lcall(m):
        tgt = m.group(1)
        if tgt == "L_0208F586":
            return "wf_crt_memset(c, _gm);"
        if tgt == "L_0208F58C":
            return "wf_crt_memcpy(c, _gm);"
        if tgt == "L_0208F50C":
            return "wf_crt_CIpow(c, _c_orig);"
        if tgt == "L_0208F650":
            return "wf_crt_alloca16(c, _gm);"
        if tgt in fast_set:
            return f"{tgt}_fast(c, _c_orig, _gm);"
        return f"do {{ WF_SYNC_OUT(_c_orig, c); {tgt}(_c_orig); WF_SYNC_IN(c, _c_orig); }} while (0);"

    b = re.sub(r"\b(L_[0-9A-F]{8})\(c\);", repl_lcall, b)

    # Indirect dispatch(c, expr); and dispatch_jmp(c, expr);
    # Note: match balanced expression up to ');' on the same line
    def repl_disp(m):
        kind = m.group(1)
        expr = m.group(2)
        return (
            f"do {{ uint32_t _wa = ({expr}); "
            f"WF_SYNC_OUT(_c_orig, c); {kind}(_c_orig, _wa); WF_SYNC_IN(c, _c_orig); }} while (0);"
        )

    b = re.sub(r"\b(dispatch(?:_jmp)?)\(c,\s*([^\n;]+)\);", repl_disp, b)

    # Editor traps (if any)
    b = re.sub(
        r"\bdmc_editor_trap\(c,\s*([^)]+)\);",
        r"do { WF_SYNC_OUT(_c_orig, c); dmc_editor_trap(_c_orig, \1); WF_SYNC_IN(c, _c_orig); } while (0);",
        b,
    )

    # 8. Special: Honor Wwise's ldmxcsr |= 0x8000 (FTZ) in CAkLEngine::Perform (L_01EC5600)
    if fn_name == "L_01EC5600":
        old_enter = "/* ldmxcsr ignored (no rounding modes or FP exceptions) */   /* 01EC5625: ldmxcsr dword ptr [ebp - 4] */"
        old_exit  = "/* ldmxcsr ignored (no rounding modes or FP exceptions) */   /* 01EC5696: ldmxcsr dword ptr [ebp - 4] */"
        assert old_enter in b and old_exit in b, "L_01EC5600 ldmxcsr markers not found!"
        b = b.replace(old_enter, "uint64_t _wf_old_fpcr = wf_arm64_ftz_enter(); /* 01EC5625: ldmxcsr FTZ=1 */")
        b = b.replace(old_exit,  "wf_arm64_ftz_exit(_wf_old_fpcr);              /* 01EC5696: ldmxcsr restore */")

    return b


def process_tu(rel_path: str):
    in_path = os.path.join(REPO_ROOT, rel_path)
    stem = os.path.splitext(os.path.basename(rel_path))[0]
    out_path = os.path.join(OUT_DIR, f"{stem}_fast.c")

    txt = open(in_path, "r", encoding="utf-8").read()

    # Split header + function blocks
    fn_re = re.compile(r"(^void (L_[0-9A-F]{8})\(CPU \*c\)\n\{.*?\n\}\n)", re.M | re.S)
    matches = list(fn_re.finditer(txt))

    fast_set = set()
    skipped_large = 0
    skipped_special = 0
    for m in matches:
        fn_name = m.group(2)
        va = int(fn_name[2:], 16)
        if not (WWISE_VA_MIN <= va <= WWISE_VA_MAX):
            continue
        full_fn = m.group(1)
        nlines = full_fn.count("\n")
        if nlines > MAX_FAST_LINES:
            skipped_large += 1
            continue
        if any(tok in full_fn for tok in DISQUALIFY_TOKENS):
            skipped_special += 1
            continue
        fast_set.add(fn_name)

    # Rebuild file
    out_parts = []
    last_end = 0

    # Header before first function
    first_start = matches[0].start() if matches else len(txt)
    header = txt[:first_start]
    # Replace `#include "../cpu32.h"` with `../../cpu32_wwise_fast.h` (which includes cpu32.h)
    header = header.replace('#include "../cpu32.h"', '#include "../../cpu32_wwise_fast.h"', 1)
    # Add forward declarations for all _fast helpers in this TU
    # Identify small non-recursive helpers (<= 85 lines) to mark `static inline` so LLVM
    # inlines bitreader/butterfly helpers before SROA (keeping caller's FastRegs in registers!)
    inline_set = set()
    for m in matches:
        fn_name = m.group(2)
        if fn_name not in fast_set:
            continue
        full_fn = m.group(1)
        nlines = full_fn.count("\n")
        if nlines <= 85:
            # Exclude direct self-recursion
            body_only = full_fn[full_fn.index("{\n"):]
            if f"{fn_name}(c);" not in body_only:
                inline_set.add(fn_name)

    if fast_set:
        fdecl = ["/* BEGIN WWISE_FAST_DECLS */"]
        for fn in sorted(fast_set):
            qual = "static inline" if fn in inline_set else "static"
            fdecl.append(f"{qual} void {fn}_fast(FastRegs * restrict _c_p, CPU * restrict _c_orig, uint8_t * const restrict _gm);")
        fdecl.append("/* END WWISE_FAST_DECLS */\n\n")
        header = header + "\n".join(fdecl)

    out_parts.append(header)
    last_end = first_start

    transformed = 0
    for m in matches:
        if m.start() > last_end:
            out_parts.append(txt[last_end:m.start()])
        fn_name = m.group(2)
        full_fn = m.group(1)
        if fn_name in fast_set:
            # Extract inner body between opening '{' and closing '\n}'
            body_start = full_fn.index("{\n") + 2
            body_end = full_fn.rindex("\n}\n")
            inner = full_fn[body_start:body_end]
            fast_inner = transform_body(fn_name, inner, fast_set)
            # Copy FastRegs by value into a local `_loc` so SROA explodes all GPRs/flags/XMMs
            # into hardware registers instead of keeping them in caller-owned memory!
            fast_inner = re.sub(r"\breturn;", "{ *_c_p = _loc; return; }", fast_inner)
            qual = "static inline" if fn_name in inline_set else "static"
            emitted = (
                f"{qual} void {fn_name}_fast(FastRegs * restrict _c_p, CPU * restrict _c_orig, uint8_t * const restrict _gm)\n"
                f"{{\n"
                f"    FastRegs _loc = *_c_p;\n"
                f"    FastRegs * restrict c = &_loc;\n"
                f"    (void)_c_orig; (void)_gm;\n"
                f"{fast_inner}\n"
                f"    *_c_p = _loc;\n"
                f"}}\n"
                f"void {fn_name}(CPU * restrict _c_orig)\n"
                f"{{\n"
                f"    FastRegs _r;\n"
                f"    wwise_load_fast(&_r, _c_orig);\n"
                f"    {fn_name}_fast(&_r, _c_orig, g_guest_mem);\n"
                f"    wwise_store_fast(_c_orig, &_r);\n"
                f"}}\n"
            )
            out_parts.append(emitted)
            transformed += 1
        else:
            out_parts.append(full_fn)
        last_end = m.end()

    if last_end < len(txt):
        out_parts.append(txt[last_end:])

    os.makedirs(OUT_DIR, exist_ok=True)
    with open(out_path, "w", encoding="utf-8", newline="\n") as f:
        f.write("".join(out_parts))

    return transformed, skipped_large, skipped_special, out_path


def main():
    total_xform = 0
    total_large = 0
    total_spec = 0
    for rel in TARGET_TUS:
        xf, sl, ss, outp = process_tu(rel)
        total_xform += xf
        total_large += sl
        total_spec += ss
        print(f"[wwise_fast] {os.path.basename(outp):34s}: optimized={xf:4d}, skip_large={sl}, skip_special={ss}")
    print(f"[wwise_fast] TOTAL: {total_xform:,} Wwise functions optimized (skip_large={total_large}, skip_special={total_spec})")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
