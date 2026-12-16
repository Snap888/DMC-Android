#!/usr/bin/env python3
"""
tools/optimize_wwise_tus.py — High-Throughput Registerized + NEON Optimizer for Wwise Lifted TUs.

Reads the pristine lifted TUs for Wwise (recomp_exe_0154..0161, recomp_exe_unpruned_0012,
recomp_exe_split_0000) and generates optimized counterparts under:
    recomp/exe/wwise_fast/<stem>_fast.c
    recomp/exe/wwise_fast/wwise_fast_decls.h

Original lifted TUs in recomp/exe/ remain 100% untouched so host A/B parity tests can
compare original vs optimized functions bit-for-bit.

Transformations applied to all eligible Wwise functions (0x01EAE000..0x01F4D000):
  1. Split FastGpr / FastXmm register state with non-escaping local `_loc` copies:
     - 83% GPR-only Wwise functions never load/store the 128-byte XMM0..7 bank.
     - Non-inlined calls sync `_loc` into `_c_p` and pass `_c_p` (never `&_loc`),
       eliminating stack-protector canaries and unlocking full LLVM SROA across calls.
     - Normal call sites whose targets overwrite EFLAGS skip writing dead
       `cf/zf/sf/of/pf/af` via `wf_gpr_put_regs()`.
  2. Split-Loop Tail-Call Fusion: detects intra-TU tail-jump SCCs (41 split loops
     including Vorbis MDCT 7CA0+7FD0+8050+82ED, Codebook B340+B360+B448 / B4A0+B588,
     Residue A480+A483, Mixer CF71+CF80, Resampler E2F0+E2F3, Biquad FBF0+FBFA,
     RoomVerb 2460+2466) and merges them into single C functions with `goto` labels.
  3. Cross-TU direct `_fast` calls across all 10 Wwise TUs (3,085 calls) via
     `wwise_fast_decls.h`, plus true `__attribute__((always_inline))` zero-copy
     helpers for small non-calling leaf functions.
  4. Native 128-bit NEON vectorization for ALL SSE1/SSE2/SSE3 & MMX ops (unlocking
     L_01EFDF10/L_01EFDFA0/L_01EFE2F3/L_01F00330), `__builtin_shufflevector` for
     shufps/unpck/pshufd/movsldup/movshdup/movlhps/movhlps, single-precision
     `wf_sse_compare_f`, x87 float-copy peephole, and inline CRT thunks
     (`memset`, `memcpy`, `_CIpow`, `_CIacos`, `floor`, `__ftol2_sse`, `_alloca16`,
     `__security_check_cookie`).
  5. Verified bit-exact native C + ARM64 NEON kernels for the hottest Vorbis &
     output DSP routines (`L_01F49100/80/A0`, `L_01F4B170`, `L_01F49D20`,
     `L_01F48830`, `L_01F00330`).
  6. AArch64 hardware Flush-To-Zero (`FPCR.FZ`) around `CAkLEngine::Perform` (`L_01EC5600`).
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
MAX_FUSED_GROUP_LINES = 2600
MAX_INLINE_LINES = 95

DISQUALIFY_TOKENS = (
    "do_cpuid",
    "do_rdtsc",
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

# Verified bit-exact native C + ARM64 NEON overrides (all GPR-only, zero XMM state needed)
NATIVE_OVERRIDES = {
    "L_01F49100": ("wf_native_oggpack_look(c, _gm);",        True),   # inline at call sites
    "L_01F49180": ("wf_native_oggpack_adv(c, _gm);",         True),
    "L_01F491A0": ("wf_native_oggpack_read(c, _gm);",        True),
    "L_01F4B170": ("wf_native_vorbis_decode_entry(c, _gm);", True),
    "L_01F49D20": ("wf_native_vorbis_floor1_inv2(c, _gm);",  False),
    "L_01F48830": ("wf_native_vorbis_ola(c, _gm);",          False),
    "L_01F00330": ("wf_native_f32_to_i16(c, _gm);",          False),
}

INLINE_CRT_TARGETS = {
    "L_0208F586",  # memset
    "L_0208F58C",  # memcpy
    "L_0208F50C",  # _CIpow
    "L_0208F8FA",  # _CIacos
    "L_0208F500",  # floor
    "L_0208F6C0",  # __ftol2_sse
    "L_0208F650",  # _alloca_probe_16
    "L_0208F524",  # __security_check_cookie
}

FN_RE = re.compile(r"(^void (L_[0-9A-F]{8})\(CPU \*c\)\n\{.*?\n\}\n)", re.M | re.S)
LCALL_RE = re.compile(r"\b(L_[0-9A-F]{8})\(c\);")

# ---- SSE / MMX Vectorization Regexes (matched BEFORE c->xmm[N] -> _x->xmmN) ----
RE_BIN_PS = re.compile(
    r"\{\s*XMM _s = ([^;]+);\s*XMM _d = (c->xmm\[[0-7]\]);\s*"
    r"\2\.f32\[0\] = _d\.f32\[0\] ([+\-*/]) _s\.f32\[0\];\s*"
    r"\2\.f32\[1\] = _d\.f32\[1\] \3 _s\.f32\[1\];\s*"
    r"\2\.f32\[2\] = _d\.f32\[2\] \3 _s\.f32\[2\];\s*"
    r"\2\.f32\[3\] = _d\.f32\[3\] \3 _s\.f32\[3\];\s*\}"
)
RE_ADDSUB_PS = re.compile(
    r"\{\s*XMM _s = ([^;]+);\s*XMM _d = (c->xmm\[[0-7]\]);\s*"
    r"\2\.f32\[0\]=_d\.f32\[0\]-_s\.f32\[0\];\s*"
    r"\2\.f32\[1\]=_d\.f32\[1\]\+_s\.f32\[1\];\s*"
    r"\2\.f32\[2\]=_d\.f32\[2\]-_s\.f32\[2\];\s*"
    r"\2\.f32\[3\]=_d\.f32\[3\]\+_s\.f32\[3\];\s*\}"
)
RE_SQRT_PS = re.compile(
    r"\{\s*XMM _s = ([^;]+);\s*(c->xmm\[[0-7]\])\.f32\[0\] = sqrtf\(_s\.f32\[0\]\);\s*"
    r"\2\.f32\[1\] = sqrtf\(_s\.f32\[1\]\);\s*"
    r"\2\.f32\[2\] = sqrtf\(_s\.f32\[2\]\);\s*"
    r"\2\.f32\[3\] = sqrtf\(_s\.f32\[3\]\);\s*\}"
)
RE_MINMAX_PS = re.compile(
    r"\{\s*XMM _s = ([^;]+);\s*XMM _d = (c->xmm\[[0-7]\]);\s*"
    r"\2\.f32\[0\] = (sse_(?:min|max)f)\(_d\.f32\[0\], _s\.f32\[0\]\);\s*"
    r"\2\.f32\[1\] = \3\(_d\.f32\[1\], _s\.f32\[1\]\);\s*"
    r"\2\.f32\[2\] = \3\(_d\.f32\[2\], _s\.f32\[2\]\);\s*"
    r"\2\.f32\[3\] = \3\(_d\.f32\[3\], _s\.f32\[3\]\);\s*\}"
)
RE_CMPLE_PS = re.compile(
    r"\{\s*XMM _s = ([^;]+);\s*XMM _d = (c->xmm\[[0-7]\]);\s*"
    r"\{ float _a = _d\.f32\[0\], _b = _s\.f32\[0\]; \2\.u32\[0\] = \(_a <= _b\) \? 0xFFFFFFFFu : 0; \}\s*"
    r"\{ float _a = _d\.f32\[1\], _b = _s\.f32\[1\]; \2\.u32\[1\] = \(_a <= _b\) \? 0xFFFFFFFFu : 0; \}\s*"
    r"\{ float _a = _d\.f32\[2\], _b = _s\.f32\[2\]; \2\.u32\[2\] = \(_a <= _b\) \? 0xFFFFFFFFu : 0; \}\s*"
    r"\{ float _a = _d\.f32\[3\], _b = _s\.f32\[3\]; \2\.u32\[3\] = \(_a <= _b\) \? 0xFFFFFFFFu : 0; \}\s*\}"
)
RE_MOVMSK_PS = re.compile(
    r"\{\s*XMM _s = (c->xmm\[[0-7]\]);\s*(c->[a-z]+) = \(uint32_t\)\("
    r"\(uint32_t\)\(\(_s\.u32\[0\] >> 31\) & 1u\) << 0 \| "
    r"\(uint32_t\)\(\(_s\.u32\[1\] >> 31\) & 1u\) << 1 \| "
    r"\(uint32_t\)\(\(_s\.u32\[2\] >> 31\) & 1u\) << 2 \| "
    r"\(uint32_t\)\(\(_s\.u32\[3\] >> 31\) & 1u\) << 3\);\s*\}"
)
RE_CVTDQ2PS = re.compile(
    r"\{\s*XMM _s = ([^;]+);\s*(c->xmm\[[0-7]\])\.f32\[0\] = \(float\)_s\.i32\[0\];\s*"
    r"\2\.f32\[1\] = \(float\)_s\.i32\[1\];\s*"
    r"\2\.f32\[2\] = \(float\)_s\.i32\[2\];\s*"
    r"\2\.f32\[3\] = \(float\)_s\.i32\[3\];\s*\}"
)
RE_CVTPS2DQ = re.compile(
    r"\{\s*XMM _s = ([^;]+);\s*(c->xmm\[[0-7]\])\.i32\[0\] = sse_cvtt_i32\(nearbyintf\(_s\.f32\[0\]\)\);\s*"
    r"\2\.i32\[1\] = sse_cvtt_i32\(nearbyintf\(_s\.f32\[1\]\)\);\s*"
    r"\2\.i32\[2\] = sse_cvtt_i32\(nearbyintf\(_s\.f32\[2\]\)\);\s*"
    r"\2\.i32\[3\] = sse_cvtt_i32\(nearbyintf\(_s\.f32\[3\]\)\);\s*\}"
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
RE_MOVSLH_DUP = re.compile(
    r"\{\s*XMM _s = ([^;]+);\s*(c->xmm\[[0-7]\])\.u32\[0\]=_s\.u32\[([0-3])\];\s*"
    r"\2\.u32\[1\]=_s\.u32\[([0-3])\];\s*"
    r"\2\.u32\[2\]=_s\.u32\[([0-3])\];\s*"
    r"\2\.u32\[3\]=_s\.u32\[([0-3])\];\s*\}"
)
RE_PACKSSDW_XMM = re.compile(
    r"\{\s*XMM _s = ([^;]+);\s*XMM _d = (c->xmm\[[0-7]\]);\s*"
    r"\2\.i16\[0\] = sse_sat_i16\(\(int32_t\)_d\.i32\[0\]\);[^}]*?"
    r"\2\.i16\[7\] = sse_sat_i16\(\(int32_t\)_s\.i32\[3\]\);\s*\}"
)
RE_PCMPGTW_XMM = re.compile(
    r"\{\s*XMM _s = ([^;]+);\s*XMM _d = (c->xmm\[[0-7]\]);\s*"
    r"\2\.u16\[0\] = \(_d\.i16\[0\] > _s\.i16\[0\]\) \? \(uint16_t\)0xFFFFu : 0u;[^}]*?"
    r"\2\.u16\[7\] = \(_d\.i16\[7\] > _s\.i16\[7\]\) \? \(uint16_t\)0xFFFFu : 0u;\s*\}"
)
RE_PUNPCKLWD_XMM = re.compile(
    r"\{\s*XMM _s = ([^;]+);\s*XMM _d = (c->xmm\[[0-7]\]);\s*XMM _t;\s*"
    r"_t\.u16\[0\] = _d\.u16\[0\]; _t\.u16\[1\] = _s\.u16\[0\];[^}]*?"
    r"_t\.u16\[6\] = _d\.u16\[3\]; _t\.u16\[7\] = _s\.u16\[3\];\s*\2 = _t;\s*\}"
)
RE_PUNPCKHWD_XMM = re.compile(
    r"\{\s*XMM _s = ([^;]+);\s*XMM _d = (c->xmm\[[0-7]\]);\s*XMM _t;\s*"
    r"_t\.u16\[0\] = _d\.u16\[4\]; _t\.u16\[1\] = _s\.u16\[4\];[^}]*?"
    r"_t\.u16\[6\] = _d\.u16\[7\]; _t\.u16\[7\] = _s\.u16\[7\];\s*\2 = _t;\s*\}"
)
RE_PSRAD_XMM = re.compile(
    r"\{\s*unsigned _n = ([^;]+);\s*int _i;\s*for \(_i = 0; _i < 4; _i\+\+\) (c->xmm\[[0-7]\])\.i32\[_i\] >>= \(_n > 31u \? 31u : _n\);\s*\}"
)
RE_PSLLD_XMM = re.compile(
    r"\{\s*unsigned _n = ([^;]+);\s*int _i;\s*for \(_i = 0; _i < 4; _i\+\+\) (c->xmm\[[0-7]\])\.u32\[_i\] = _n > 31u \? 0 : \(uint32_t\)\(\2\.u32\[_i\] << _n\);\s*\}"
)
RE_PSLLDQ_XMM = re.compile(
    r"\{\s*XMM _t;\s*int _i;\s*for \(_i = 0; _i < 16; _i\+\+\) _t\.u8\[_i\] = \(_i >= (\d+)\) \? (c->xmm\[[0-7]\])\.u8\[_i - \1\] : 0;\s*\2 = _t;\s*\}"
)
RE_MOVLHPS = re.compile(r"(c->xmm\[[0-7]\])\.u64\[1\] = (c->xmm\[[0-7]\])\.u64\[0\];")
RE_MOVHLPS = re.compile(r"(c->xmm\[[0-7]\])\.u64\[0\] = (c->xmm\[[0-7]\])\.u64\[1\];")

# MMX vectorization regexes
RE_CVTPI2PS = re.compile(
    r"\{\s*MMX _m;\s*_m\.u64 = (c->mm\[[0-7]\])\.u64;\s*"
    r"(c->xmm\[[0-7]\])\.f32\[0\] = \(float\)_m\.i32\[0\];\s*"
    r"\2\.f32\[1\] = \(float\)_m\.i32\[1\];\s*\}"
)
RE_CVTPS2PI = re.compile(
    r"\{\s*XMM _s = ([^;]+);\s*"
    r"(c->mm\[[0-7]\])\.i32\[0\] = sse_cvtt_i32\(nearbyintf\(_s\.f32\[0\]\)\);\s*"
    r"\2\.i32\[1\] = sse_cvtt_i32\(nearbyintf\(_s\.f32\[1\]\)\);\s*\}"
)
RE_PACKSSDW_MMX = re.compile(
    r"\{\s*MMX _s;\s*_s\.u64 = ([^;]+);\s*MMX _d = (c->mm\[[0-7]\]);\s*"
    r"\2\.i16\[0\] = sse_sat_i16\(\(int32_t\)_d\.i32\[0\]\);[^}]*?"
    r"\2\.i16\[3\] = sse_sat_i16\(\(int32_t\)_s\.i32\[1\]\);\s*\}"
)
RE_PCMPGTW_MMX = re.compile(
    r"\{\s*MMX _s;\s*_s\.u64 = ([^;]+);\s*MMX _d = (c->mm\[[0-7]\]);\s*"
    r"\2\.u16\[0\] = \(_d\.i16\[0\] > _s\.i16\[0\]\) \? \(uint16_t\)0xFFFFu : 0u;[^}]*?"
    r"\2\.u16\[3\] = \(_d\.i16\[3\] > _s\.i16\[3\]\) \? \(uint16_t\)0xFFFFu : 0u;\s*\}"
)
RE_PUNPCKLWD_MMX = re.compile(
    r"\{\s*MMX _s;\s*_s\.u64 = ([^;]+);\s*MMX _d = (c->mm\[[0-7]\]), _t;\s*"
    r"_t\.u16\[0\] = _d\.u16\[0\]; _t\.u16\[1\] = _s\.u16\[0\];\s*"
    r"_t\.u16\[2\] = _d\.u16\[1\]; _t\.u16\[3\] = _s\.u16\[1\];\s*\2 = _t;\s*\}"
)
RE_PUNPCKHWD_MMX = re.compile(
    r"\{\s*MMX _s;\s*_s\.u64 = ([^;]+);\s*MMX _d = (c->mm\[[0-7]\]), _t;\s*"
    r"_t\.u16\[0\] = _d\.u16\[2\]; _t\.u16\[1\] = _s\.u16\[2\];\s*"
    r"_t\.u16\[2\] = _d\.u16\[3\]; _t\.u16\[3\] = _s\.u16\[3\];\s*\2 = _t;\s*\}"
)
RE_PSRAD_MMX = re.compile(
    r"\{\s*unsigned _n = ([^;]+);\s*for \(int _i = 0; _i < 2; _i\+\+\) (c->mm\[[0-7]\])\.i32\[_i\] >>= \(_n > 31u \? 31u : _n\);\s*\}"
)
RE_PSLLD_MMX = re.compile(
    r"\{\s*unsigned _n = ([^;]+);\s*for \(int _i = 0; _i < 2; _i\+\+\) (c->mm\[[0-7]\])\.u32\[_i\] = _n > 31u \? 0 : \(uint32_t\)\(\2\.u32\[_i\] << _n\);\s*\}"
)

OP_TO_V4F = {"+": "wf_v4f_add", "-": "wf_v4f_sub", "*": "wf_v4f_mul", "/": "wf_v4f_div"}
OP_TO_V4U = {"^": "wf_v4u_xor", "&": "wf_v4u_and", "|": "wf_v4u_or"}


def check_clobbers_flags_on_entry(fn_name: str, body: str) -> bool:
    """Conservatively check if `fn_name` overwrites all readable EFLAGS before reading any."""
    if fn_name in NATIVE_OVERRIDES:
        return True
    reads_af = ("c->af" in body)
    written = set()
    needed = {"cf", "zf", "sf", "of", "pf"} | ({"af"} if reads_af else set())
    for raw in body.splitlines():
        line = raw.strip()
        if not line or line.startswith("/*"):
            continue
        if line.endswith(":"):
            return False  # label reached before clobbering all flags
        # Check if this line reads any unwritten flag before writing
        for fl in needed - written:
            if f"c->{fl}" in line:
                return False
        if "flags_sub(" in line or "flags_add(" in line:
            written |= {"cf", "zf", "sf", "of", "pf", "af"}
        elif "flags_logicz(" in line:
            written |= {"cf", "zf", "sf", "of", "pf"}
        elif "flags_incs(" in line or "flags_decs(" in line:
            written |= {"zf", "sf", "of", "pf", "af"}
        elif "sse_compare(" in line or "fcompare_eflags(" in line:
            written |= {"cf", "zf", "sf", "of", "pf", "af"}
        if needed <= written:
            return True
        if (
            line.startswith("if ")
            or line.startswith("goto ")
            or "return;" in line
            or "dispatch" in line
            or LCALL_RE.search(line)
        ):
            return False
    return False


def tarjan_scc(nodes, adj):
    index = 0
    indices = {}
    lowlink = {}
    stack = []
    on_stack = set()
    sccs = []

    def strongconnect(v):
        nonlocal index
        indices[v] = lowlink[v] = index
        index += 1
        stack.append(v)
        on_stack.add(v)
        for w in adj.get(v, ()):
            if w not in indices:
                strongconnect(w)
                if lowlink[w] < lowlink[v]:
                    lowlink[v] = lowlink[w]
            elif w in on_stack:
                if indices[w] < lowlink[v]:
                    lowlink[v] = indices[w]
        if lowlink[v] == indices[v]:
            comp = []
            while True:
                w = stack.pop()
                on_stack.remove(w)
                comp.append(w)
                if w == v:
                    break
            sccs.append(comp)

    for v in nodes:
        if v not in indices:
            strongconnect(v)
    return sccs


def peephole_x87_float_copy(fn_name: str, body: str) -> str:
    """Replace isolated `fpush(c, rdf32(A)); ... wrf32(B, *fst(c, 0)); fpop(c);` pairs
    (e.g., float swap in Vorbis MDCT L_01F482ED bitreverse) with a local float temp
    so `_c_orig->st[]` and `fpu_top` are never touched inside tight loops."""
    lines = body.splitlines()
    out = []
    i = 0
    tmp_id = 0
    re_push = re.compile(r"^(\s*)fpush\(c,\s*rdf32\((.+)\)\);(\s*/\*.*\*/)?$")
    re_pop  = re.compile(r"^(\s*)wrf32\((.+),\s*\*fst\(c,\s*0\)\);\s*fpop\(c\);(\s*/\*.*\*/)?$")
    x87_toks = ("fpush(", "fpop(", "fst(", "fcompare(", "fpu_")
    while i < len(lines):
        m_push = re_push.match(lines[i])
        if m_push:
            # Look ahead 1..3 lines for matching wrf32 + fpop with no intervening x87 / control flow
            matched_j = -1
            for j in range(i + 1, min(len(lines), i + 4)):
                lj = lines[j]
                if re_pop.match(lj):
                    matched_j = j
                    break
                if any(t in lj for t in x87_toks) or "goto " in lj or "if (" in lj or lj.strip().endswith(":") or LCALL_RE.search(lj) or "dispatch" in lj or "return;" in lj:
                    break
            if matched_j != -1:
                m_pop = re_pop.match(lines[matched_j])
                tvar = f"_wf_ft_{fn_name}_{tmp_id}"
                tmp_id += 1
                ind = m_push.group(1)
                c1 = m_push.group(3) or ""
                c2 = m_pop.group(3) or ""
                out.append(f"{ind}; float {tvar} = rdss({m_push.group(2)});{c1}")
                for k in range(i + 1, matched_j):
                    out.append(lines[k])
                out.append(f"{m_pop.group(1)}wrss({m_pop.group(2)}, {tvar});{c2}")
                i = matched_j + 1
                continue
        out.append(lines[i])
        i += 1
    return "\n".join(out)


def vectorize_sse_and_mmx(body: str) -> str:
    has_xmm_tok = "XMM _s" in body or "c->xmm" in body
    has_mmx_tok = "MMX " in body or "c->mm[" in body
    if not has_xmm_tok and not has_mmx_tok:
        return body

    # 1. Packed float arithmetic
    if "XMM _s" in body:
        body = RE_BIN_PS.sub(
            lambda m: f"{m.group(2)} = {OP_TO_V4F[m.group(3)]}({m.group(2)}, {m.group(1)});",
            body,
        )
        if ".f32[0]=_d.f32[0]-_s.f32[0]" in body:
            body = RE_ADDSUB_PS.sub(
                lambda m: f"{m.group(2)} = wf_v4f_addsub({m.group(2)}, {m.group(1)});",
                body,
            )
        if "sqrtf(" in body:
            body = RE_SQRT_PS.sub(
                lambda m: f"{m.group(2)} = wf_v4f_sqrt({m.group(1)});",
                body,
            )
        if "sse_minf(" in body or "sse_maxf(" in body:
            body = RE_MINMAX_PS.sub(
                lambda m: f"{m.group(2)} = {'wf_v4f_min' if 'min' in m.group(3) else 'wf_v4f_max'}({m.group(2)}, {m.group(1)});",
                body,
            )
        if "0xFFFFFFFFu" in body:
            body = RE_CMPLE_PS.sub(
                lambda m: f"{m.group(2)} = wf_v4f_cmple({m.group(2)}, {m.group(1)});",
                body,
            )
        if ">> 31) & 1u" in body:
            body = RE_MOVMSK_PS.sub(
                lambda m: f"{m.group(2)} = wf_v4u_movmsk({m.group(1)});",
                body,
            )
        if "(float)_s.i32[0]" in body:
            body = RE_CVTDQ2PS.sub(
                lambda m: f"{m.group(2)} = wf_v4f_cvtdq2ps({m.group(1)});",
                body,
            )
        if "nearbyintf(" in body:
            body = RE_CVTPS2DQ.sub(
                lambda m: f"{m.group(2)} = wf_v4i_cvtps2dq({m.group(1)});",
                body,
            )

        def repl_bit(m):
            src, dst, op = m.group(1).strip(), m.group(2), m.group(3)
            if op == "^" and src == dst:
                return f"{dst} = wf_v4u_zero();"
            return f"{dst} = {OP_TO_V4U[op]}({dst}, {src});"

        if ".u64[0] " in body:
            body = RE_BIT_PS.sub(repl_bit, body)

        def repl_shuf(m):
            src, dst = m.group(1).strip(), m.group(2)
            pairs = [(m.group(3), int(m.group(4))), (m.group(5), int(m.group(6))),
                     (m.group(7), int(m.group(8))), (m.group(9), int(m.group(10)))]
            idxs = [i if p == "_d" else (4 + i) for p, i in pairs]
            if src == dst:
                s_idxs = [i % 4 for i in idxs]
                return f"{dst}.v4u = WF_SHUF4_V4U({dst}.v4u, {dst}.v4u, {s_idxs[0]}, {s_idxs[1]}, {s_idxs[2]}, {s_idxs[3]});"
            return f"{{ FXMM _s = {src}; {dst}.v4u = WF_SHUF4_V4U({dst}.v4u, _s.v4u, {idxs[0]}, {idxs[1]}, {idxs[2]}, {idxs[3]}); }}"

        if ".u32[0] = _" in body:
            body = RE_SHUF_PS.sub(repl_shuf, body)
        if ".u32[0]=_s" in body:
            body = RE_MOVSLH_DUP.sub(
                lambda m: f"{{ FXMM _s = {m.group(1).strip()}; {m.group(2)}.v4u = WF_SHUF4_V4U(_s.v4u, _s.v4u, {m.group(3)}, {m.group(4)}, {m.group(5)}, {m.group(6)}); }}",
                body,
            )
        if "sse_sat_i16(" in body:
            body = RE_PACKSSDW_XMM.sub(
                lambda m: f"{m.group(2)} = wf_v8i16_packssdw({m.group(2)}, {m.group(1)});",
                body,
            )
        if "0xFFFFu : 0u" in body:
            body = RE_PCMPGTW_XMM.sub(
                lambda m: f"{m.group(2)} = wf_v8i16_cmpgt({m.group(2)}, {m.group(1)});",
                body,
            )
        if "_t.u16[0] = _d.u16[0]" in body:
            body = RE_PUNPCKLWD_XMM.sub(
                lambda m: f"{m.group(2)} = wf_v8u16_zip_lo({m.group(2)}, {m.group(1)});",
                body,
            )
        if "_t.u16[0] = _d.u16[4]" in body:
            body = RE_PUNPCKHWD_XMM.sub(
                lambda m: f"{m.group(2)} = wf_v8u16_zip_hi({m.group(2)}, {m.group(1)});",
                body,
            )
    if "unsigned _n" in body:
        body = RE_PSRAD_XMM.sub(
            lambda m: f"{m.group(2)} = wf_v4i_sra({m.group(2)}, {m.group(1)});",
            body,
        )
        body = RE_PSLLD_XMM.sub(
            lambda m: f"{m.group(2)} = wf_v4u_sll({m.group(2)}, {m.group(1)});",
            body,
        )
    if "XMM _t;" in body:
        body = RE_PSLLDQ_XMM.sub(
            lambda m: f"{m.group(2)} = wf_v16u8_sll({m.group(2)}, {m.group(1)}u);",
            body,
        )
    if ".u64[1] = c->xmm" in body:
        body = RE_MOVLHPS.sub(
            lambda m: f"{m.group(1)}.v4u = WF_SHUF4_V4U({m.group(1)}.v4u, {m.group(2)}.v4u, 0, 1, 4, 5);",
            body,
        )
    if ".u64[0] = c->xmm" in body:
        body = RE_MOVHLPS.sub(
            lambda m: f"{m.group(1)}.v4u = WF_SHUF4_V4U({m.group(1)}.v4u, {m.group(2)}.v4u, 6, 7, 2, 3);",
            body,
        )

    # 2. MMX vectorization
    if has_mmx_tok:
        if "MMX _m;" in body:
            body = RE_CVTPI2PS.sub(
                lambda m: f"wf_mm_cvtpi2ps(&{m.group(2)}, {m.group(1)}.u64);",
                body,
            )
        if "nearbyintf(" in body:
            body = RE_CVTPS2PI.sub(
                lambda m: f"{m.group(2)}.u64 = wf_mm_cvtps2pi({m.group(1)});",
                body,
            )
        if "sse_sat_i16(" in body:
            body = RE_PACKSSDW_MMX.sub(
                lambda m: f"{m.group(2)}.u64 = wf_mm_packssdw({m.group(2)}.u64, {m.group(1)});",
                body,
            )
        if "0xFFFFu : 0u" in body:
            body = RE_PCMPGTW_MMX.sub(
                lambda m: f"{m.group(2)}.u64 = wf_mm_cmpgtw({m.group(2)}.u64, {m.group(1)});",
                body,
            )
        if "_t.u16[0] = _d.u16[0]" in body:
            body = RE_PUNPCKLWD_MMX.sub(
                lambda m: f"{m.group(2)}.u64 = wf_mm_zip_lo_w({m.group(2)}.u64, {m.group(1)});",
                body,
            )
        if "_t.u16[0] = _d.u16[2]" in body:
            body = RE_PUNPCKHWD_MMX.sub(
                lambda m: f"{m.group(2)}.u64 = wf_mm_zip_hi_w({m.group(2)}.u64, {m.group(1)});",
                body,
            )
        if "unsigned _n" in body:
            body = RE_PSRAD_MMX.sub(
                lambda m: f"{m.group(2)}.u64 = wf_mm_srad({m.group(2)}.u64, {m.group(1)});",
                body,
            )
            body = RE_PSLLD_MMX.sub(
                lambda m: f"{m.group(2)}.u64 = wf_mm_slld({m.group(2)}.u64, {m.group(1)});",
                body,
            )

    # Single-precision comiss/ucomiss and cvttss2si peepholes
    if "sse_compare(" in body:
        body = re.sub(
            r"sse_compare\(c,\s*(c->xmm\[[0-7]\]\.f32\[0\]),\s*([^;]+)\);(\s*/\* [0-9A-F]{8}: u?comiss\b)",
            r"wf_sse_compare_f(c, \1, \2);\3",
            body,
        )
    if "sse_cvtt_i32(" in body:
        body = re.sub(
            r"sse_cvtt_i32\((c->xmm\[[0-7]\]\.f32\[0\]|rdss\([^)]+\))\)",
            r"wf_cvtt_i32_f(\1)",
            body,
        )

    if "XMM" in body:
        body = re.sub(r"\bXMM\b", "FXMM", body)
    return body


def rewrite_fs_ops(body: str) -> str:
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


RE_MEM_OP = re.compile(
    r"\b(rd8|rd16|rd32|rd64|wr8|wr16|wr32|wr64|rdss|rdsd|rdxm|wrss|wrsd|wrxm|"
    r"rdf32|rdf64|rdi16|rdi32|rdi64|wrf32|wrf64|wri16_trunc|wri32_trunc|wri64_trunc|"
    r"wri16|wri32|wri64)\("
)
RE_STACK_PUSH32 = re.compile(r"\bpush32\(c,\s*")
RE_STACK_POP32  = re.compile(r"\bpop32\(c\)")
RE_STACK_PUSH16 = re.compile(r"\bpush16\(c,\s*")
RE_STACK_POP16  = re.compile(r"\bpop16\(c\)")
RE_XMM_FIELD    = re.compile(r"\bc->xmm\[([0-7])\]")
RE_MM_FIELD     = re.compile(r"\bc->mm\[([0-7])\]")
RE_TAIL_JUMP    = re.compile(r"\b(L_[0-9A-F]{8})\(c\);\s*return;")
RE_DISP_CALL    = re.compile(r"\b(dispatch(?:_jmp)?)\(c,\s*([^\n;]+)\);")


def transform_body(
    fn_name: str,
    body: str,
    *,
    has_xmm: bool,
    has_mmx: bool,
    is_inline_helper: bool,
    fused_group_members: set,
    tu_inline_set: set,
    inline_needs_xmm: dict,
    global_fast_set: set,
    uses_xmm_trans: dict,
    clobbers_flags: dict,
) -> str:
    # 0. x87 float-copy peephole (before SSE/mem rewrite)
    if "fpush(c, rdf32(" in body:
        b = peephole_x87_float_copy(fn_name, body)
    else:
        b = body

    # 1. Vectorize packed SSE & MMX
    b = vectorize_sse_and_mmx(b)

    # 2. Rewrite TEB fs: accesses
    if "FS_" in b:
        b = rewrite_fs_ops(b)

    # 3. Route x87 FPU state/helpers to _c_orig
    if "fpu_" in b or "fpush(" in b or "fpop(" in b or "fst(" in b or "fcompare(" in b:
        b = b.replace("c->fpu_sw", "_c_orig->fpu_sw")
        b = b.replace("c->fpu_cw", "_c_orig->fpu_cw")
        b = b.replace("fpush(c,", "fpush(_c_orig,")
        b = b.replace("fpop(c)", "fpop(_c_orig)")
        b = b.replace("fst(c,", "fst(_c_orig,")
        b = b.replace("fcompare(c,", "fcompare(_c_orig,")

    # 4. Scalarized XMM & MMX fields
    if "c->xmm[" in b:
        b = RE_XMM_FIELD.sub(r"_x->xmm\1", b)
    if has_mmx and "c->mm[" in b:
        b = RE_MM_FIELD.sub(r"_mm\1", b)

    # 5. Restrict-qualified memory & stack helpers (single combined regex pass!)
    b = RE_MEM_OP.sub(r"wf_\1(_gm, ", b)
    if "push32(" in b:
        b = RE_STACK_PUSH32.sub("wf_push32(c, _gm, ", b)
    if "pop32(" in b:
        b = RE_STACK_POP32.sub("wf_pop32(c, _gm)", b)
    if "push16(" in b:
        b = RE_STACK_PUSH16.sub("wf_push16(c, _gm, ", b)
    if "pop16(" in b:
        b = RE_STACK_POP16.sub("wf_pop16(c, _gm)", b)

    # 6. FastGpr arithmetic/flag/shift/compare helpers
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

    # Helpers to emit sync snippets for non-inlined calls (NEVER passing &_loc!)
    def mmx_store_str():
        if not has_mmx:
            return ""
        return " ".join(f"_c_orig->mm[{k}] = _mm{k};" for k in range(8)) + " "

    def mmx_load_str():
        if not has_mmx:
            return ""
        return " " + " ".join(f"_mm{k} = _c_orig->mm[{k}];" for k in range(8))

    def ext_sync_out_str(is_call_clobber=False):
        g_out = "wf_gpr_put_regs_cpu(_c_orig, c);" if is_call_clobber else "WF_SYNC_OUT_GPR(_c_orig, c);"
        x_out = " wwise_store_xmm(_c_orig, _x);" if has_xmm else " wwise_store_xmm(_c_orig, &_c_p->x);"
        return f"{g_out}{x_out} {mmx_store_str()}"

    def ext_sync_in_str():
        x_in = " wwise_load_xmm(_x, _c_orig);" if has_xmm else " wwise_load_xmm(&_c_p->x, _c_orig);"
        return f"WF_SYNC_IN_GPR(c, _c_orig);{x_in}{mmx_load_str()}"

    # 7. Process line-by-line so we distinguish true `call` (`wf_push32` on same line)
    #    from tail-jumps (`L_XXXX(c); return;` without `wf_push32`).
    out_lines = []
    for line in b.splitlines():
        has_push_call = ("wf_push32(c, _gm," in line)

        # First handle intra-group tail-jumps inside fused functions -> `goto L_TGT_ent;`
        if fused_group_members and not has_push_call and "(c);" in line:
            def repl_tail(m):
                tgt = m.group(1)
                if tgt in fused_group_members:
                    return f"goto {tgt}_ent;"
                return m.group(0)
            line = RE_TAIL_JUMP.sub(repl_tail, line)

        if "(c);" in line:
            def repl_lcall(m):
                tgt = m.group(1)
                # Inline CRT thunks
                if tgt == "L_0208F586":
                    return "wf_crt_memset(c, _gm);"
                if tgt == "L_0208F58C":
                    return "wf_crt_memcpy(c, _gm);"
                if tgt == "L_0208F50C":
                    return "wf_crt_CIpow(c, _c_orig);"
                if tgt == "L_0208F8FA":
                    return "wf_crt_CIacos(c, _c_orig);"
                if tgt == "L_0208F500":
                    return "wf_crt_floor(c, _c_orig, _gm);"
                if tgt == "L_0208F6C0":
                    return "wf_crt_ftol2_sse(c, _c_orig, _gm);"
                if tgt == "L_0208F650":
                    return "wf_crt_alloca16(c, _gm);"
                if tgt == "L_0208F524":
                    if is_inline_helper:
                        return "if (WF_LIKELY(c->ecx == wf_rd32(_gm, 0x02A53980u))) { c->esp += 4u; } else { WF_SYNC_OUT_GPR(_c_orig, c); L_020902DE(_c_orig); WF_SYNC_IN_GPR(c, _c_orig); }"
                    return f"if (WF_LIKELY(c->ecx == wf_rd32(_gm, 0x02A53980u))) {{ c->esp += 4u; }} else {{ {ext_sync_out_str()} L_020902DE(_c_orig); {ext_sync_in_str()} }}"
                # Direct inline native overrides
                if tgt in NATIVE_OVERRIDES:
                    call_code, inl_at_site = NATIVE_OVERRIDES[tgt]
                    if inl_at_site or is_inline_helper:
                        return call_code
                # Same-TU zero-copy always_inline helpers
                if tgt in tu_inline_set:
                    if inline_needs_xmm[tgt]:
                        x_arg = "_x" if has_xmm else "&_c_p->x"
                        return f"{tgt}_inl(c, {x_arg}, _c_orig, _gm);"
                    return f"{tgt}_inl(c, _c_orig, _gm);"
                # Direct intra-TU or cross-TU _fast call (passes _c_p, NEVER &_loc!)
                if tgt in global_fast_set:
                    assert not is_inline_helper, f"Inline helper {fn_name} should not have non-inlined call {tgt}"
                    g_put = (
                        "wf_gpr_put_regs(&_c_p->g, &_loc);"
                        if (has_push_call and clobbers_flags.get(tgt, False))
                        else "_c_p->g = _loc;"
                    )
                    need_x = has_xmm and uses_xmm_trans.get(tgt, True)
                    x_put = " _c_p->x = _loc_x;" if need_x else ""
                    x_get = " _loc_x = _c_p->x;" if need_x else ""
                    return f"do {{ {g_put}{x_put} {mmx_store_str()}{tgt}_fast(_c_p, _c_orig, _gm); _loc = _c_p->g;{x_get}{mmx_load_str()} }} while (0);"
                # External non-fast lifted function
                assert not is_inline_helper, f"Inline helper {fn_name} should not have external call {tgt}"
                return f"do {{ {ext_sync_out_str()} {tgt}(_c_orig); {ext_sync_in_str()} }} while (0);"

            line = LCALL_RE.sub(repl_lcall, line)

        # Indirect dispatch / dispatch_jmp
        if "dispatch(" in line or "dispatch_jmp(" in line:
            def repl_disp(m):
                kind = m.group(1)
                expr = m.group(2)
                return f"do {{ uint32_t _wa = ({expr}); {ext_sync_out_str()} {kind}(_c_orig, _wa); {ext_sync_in_str()} }} while (0);"
            line = RE_DISP_CALL.sub(repl_disp, line)

        # Editor traps
        if "dmc_editor_trap(" in line:
            line = re.sub(
                r"\bdmc_editor_trap\(c,\s*([^)]+)\);",
                f"do {{ {ext_sync_out_str()} dmc_editor_trap(_c_orig, \\1); {ext_sync_in_str()} }} while (0);",
                line,
            )

        out_lines.append(line)

    b = "\n".join(out_lines)

    # 8. Special: Honor Wwise's ldmxcsr |= 0x8000 (FTZ) in CAkLEngine::Perform (L_01EC5600)
    if fn_name == "L_01EC5600":
        old_enter = "/* ldmxcsr ignored (no rounding modes or FP exceptions) */   /* 01EC5625: ldmxcsr dword ptr [ebp - 4] */"
        old_exit  = "/* ldmxcsr ignored (no rounding modes or FP exceptions) */   /* 01EC5696: ldmxcsr dword ptr [ebp - 4] */"
        assert old_enter in b and old_exit in b, "L_01EC5600 ldmxcsr markers not found!"
        b = b.replace(old_enter, "uint64_t _wf_old_fpcr = wf_arm64_ftz_enter(); /* 01EC5625: ldmxcsr FTZ=1 */")
        b = b.replace(old_exit,  "wf_arm64_ftz_exit(_wf_old_fpcr);              /* 01EC5696: ldmxcsr restore */")

    return b


def main():
    # ---- Global Pass 1: Load all 10 TUs & collect metadata ----
    tu_data = {}
    fn_to_tu = {}
    fn_body = {}
    fn_full = {}
    global_fast_set = set()
    skip_stats = {}

    for rel in TARGET_TUS:
        in_path = os.path.join(REPO_ROOT, rel)
        txt = open(in_path, "r", encoding="utf-8").read()
        matches = list(FN_RE.finditer(txt))
        fast_set = set()
        sl = ss = 0
        for m in matches:
            fn_name = m.group(2)
            full_fn = m.group(1)
            body_start = full_fn.index("{\n") + 2
            body_end = full_fn.rindex("\n}\n")
            inner = full_fn[body_start:body_end]
            fn_to_tu[fn_name] = rel
            fn_body[fn_name] = inner
            fn_full[fn_name] = full_fn

            va = int(fn_name[2:], 16)
            if not (WWISE_VA_MIN <= va <= WWISE_VA_MAX):
                continue
            nlines = full_fn.count("\n")
            if nlines > MAX_FAST_LINES:
                sl += 1
                continue
            if any(tok in full_fn for tok in DISQUALIFY_TOKENS):
                ss += 1
                continue
            fast_set.add(fn_name)
            global_fast_set.add(fn_name)
        tu_data[rel] = (txt, matches, fast_set)
        skip_stats[rel] = (sl, ss)

    # Direct XMM / MMX usage & flag-clobber analysis
    uses_xmm_direct = {}
    uses_mmx_direct = {}
    clobbers_flags = {}
    direct_calls = {}
    has_indirect_or_ext = {}

    for fn in global_fast_set:
        body = fn_body[fn]
        if fn in NATIVE_OVERRIDES:
            uses_xmm_direct[fn] = False
            uses_mmx_direct[fn] = False
            clobbers_flags[fn] = True
            direct_calls[fn] = set()
            has_indirect_or_ext[fn] = False
            continue
        uses_xmm_direct[fn] = ("c->xmm" in body)
        uses_mmx_direct[fn] = ("c->mm[" in body)
        clobbers_flags[fn] = check_clobbers_flags_on_entry(fn, body)
        calls = set(LCALL_RE.findall(body))
        direct_calls[fn] = calls
        ext = ("dispatch(" in body) or ("dispatch_jmp(" in body) or ("dmc_editor_trap(" in body)
        for t in calls:
            if t not in global_fast_set and t not in INLINE_CRT_TARGETS:
                ext = True
                break
        has_indirect_or_ext[fn] = ext

    # Transitive XMM usage (fixed-point)
    uses_xmm_trans = {fn: (uses_xmm_direct[fn] or has_indirect_or_ext[fn]) for fn in global_fast_set}
    changed = True
    while changed:
        changed = False
        for fn in global_fast_set:
            if uses_xmm_trans[fn]:
                continue
            for t in direct_calls[fn]:
                if t in global_fast_set and uses_xmm_trans[t]:
                    uses_xmm_trans[fn] = True
                    changed = True
                    break

    # Cross-TU fast call set
    cross_tu_set = set()
    all_callers = {fn: set() for fn in global_fast_set}
    for fn in global_fast_set:
        src_tu = fn_to_tu[fn]
        for t in direct_calls[fn]:
            if t in global_fast_set:
                all_callers[t].add(fn)
                if fn_to_tu[t] != src_tu:
                    cross_tu_set.add(t)

    # ---- Write shared cross-TU declarations header ----
    os.makedirs(OUT_DIR, exist_ok=True)
    decls_path = os.path.join(OUT_DIR, "wwise_fast_decls.h")
    decl_lines = [
        "/* Auto-generated by tools/optimize_wwise_tus.py — Cross-TU hidden _fast declarations. */",
        "#ifndef DMC_WWISE_FAST_DECLS_H",
        "#define DMC_WWISE_FAST_DECLS_H",
        '#include "../../cpu32_wwise_fast.h"',
        "",
        "void L_020902DE(CPU *c);",
        "",
    ]
    for fn in sorted(cross_tu_set):
        decl_lines.append(
            f'WF_HIDDEN void {fn}_fast(FastRegs * restrict _c_p, CPU * restrict _c_orig, uint8_t * const restrict _gm);'
        )
    decl_lines.append("\n#endif /* DMC_WWISE_FAST_DECLS_H */\n")
    with open(decls_path, "w", encoding="utf-8", newline="\n") as f:
        f.write("\n".join(decl_lines))

    # ---- Per-TU Pass 2: Split-loop fusion, inline set, and code emission ----
    total_xform = total_large = total_spec = total_fused_groups = total_fused_fns = total_inlined = 0

    for rel in TARGET_TUS:
        txt, matches, fast_set = tu_data[rel]
        sl, ss = skip_stats[rel]
        stem = os.path.splitext(os.path.basename(rel))[0]
        out_path = os.path.join(OUT_DIR, f"{stem}_fast.c")

        # Build intra-TU tail-jump adjacency (non-call L_TGT(c); return;)
        tail_adj = {}
        tail_rev = {}
        for fn in fast_set:
            if fn in NATIVE_OVERRIDES:
                continue
            tgts = set()
            for line in fn_body[fn].splitlines():
                if "push32(" in line:
                    continue
                for m in re.finditer(r"\b(L_[0-9A-F]{8})\(c\);\s*return;", line):
                    t = m.group(1)
                    if t in fast_set and t not in NATIVE_OVERRIDES:
                        tgts.add(t)
            if tgts:
                tail_adj[fn] = tgts
                for t in tgts:
                    tail_rev.setdefault(t, set()).add(fn)

        # Find SCCs of size >= 2 or self-tail-loops
        sccs = tarjan_scc(sorted(fast_set - set(NATIVE_OVERRIDES)), tail_adj)
        groups = []
        fn_to_group = {}
        for comp in sccs:
            if len(comp) >= 2 or (len(comp) == 1 and comp[0] in tail_adj.get(comp[0], ())):
                total_lines = sum(fn_full[x].count("\n") for x in comp)
                if total_lines <= MAX_FUSED_GROUP_LINES:
                    g_set = set(comp)
                    groups.append(g_set)
                    for x in comp:
                        fn_to_group[x] = len(groups) - 1

        # Greedily pull immediate entry predecessors & private exit successors into each fused group
        for gi, g_set in enumerate(groups):
            changed_g = True
            while changed_g:
                changed_g = False
                g_lines = sum(fn_full[x].count("\n") for x in g_set)
                min_va = min(int(x[2:], 16) for x in g_set)
                max_va = max(int(x[2:], 16) for x in g_set)
                g_mmx = any(uses_mmx_direct[x] for x in g_set)
                # Predecessors that tail-jump into this group
                preds = set()
                for x in g_set:
                    preds |= tail_rev.get(x, set())
                for p in sorted(preds - g_set):
                    if p in fn_to_group or p in NATIVE_OVERRIDES:
                        continue
                    if uses_mmx_direct[p] != g_mmx:
                        continue
                    p_va = int(p[2:], 16)
                    if abs(p_va - min_va) > 0x1000 and abs(p_va - max_va) > 0x1000:
                        continue
                    p_lines = fn_full[p].count("\n")
                    if g_lines + p_lines <= MAX_FUSED_GROUP_LINES:
                        g_set.add(p)
                        fn_to_group[p] = gi
                        g_lines += p_lines
                        changed_g = True
                # Private exit successors (called ONLY from inside this group!)
                succs = set()
                for x in g_set:
                    succs |= tail_adj.get(x, set())
                for q in sorted(succs - g_set):
                    if q in fn_to_group or q in NATIVE_OVERRIDES:
                        continue
                    if uses_mmx_direct[q] != g_mmx:
                        continue
                    if not (all_callers[q] <= g_set):
                        continue
                    q_lines = fn_full[q].count("\n")
                    if g_lines + q_lines <= MAX_FUSED_GROUP_LINES:
                        g_set.add(q)
                        fn_to_group[q] = gi
                        g_lines += q_lines
                        changed_g = True

        # Verify no duplicate labels inside any group; assign canonical ordered member lists
        fused_groups_info = {}  # head -> ordered list of members
        member_to_head = {}
        for g_set in groups:
            ordered = sorted(g_set, key=lambda x: int(x[2:], 16))
            seen_labels = set()
            dup = False
            for m in ordered:
                lbls = set(re.findall(r"^(L_[0-9A-F]{8}):$", fn_body[m], re.M))
                if lbls & seen_labels:
                    dup = True
                    break
                seen_labels |= lbls
            if dup:
                continue
            head = ordered[0]
            fused_groups_info[head] = ordered
            for m in ordered:
                member_to_head[m] = head

        total_fused_groups += len(fused_groups_info)
        total_fused_fns += len(member_to_head)

        # Build zero-copy `always_inline` set: small non-fused, non-MMX, non-override functions
        # that make ZERO non-inlined calls (so they never need `_c_p` and never escape `_loc`!)
        tu_inline_set = set()
        # Pass A: leaf functions (calling only CRT / inline native overrides)
        for fn in fast_set:
            if fn in NATIVE_OVERRIDES or fn in member_to_head or uses_mmx_direct[fn]:
                continue
            if fn_full[fn].count("\n") > MAX_INLINE_LINES:
                continue
            if has_indirect_or_ext[fn]:
                continue
            bad_call = False
            for t in direct_calls[fn]:
                if t in INLINE_CRT_TARGETS:
                    continue
                if t in NATIVE_OVERRIDES and NATIVE_OVERRIDES[t][1]:
                    continue
                bad_call = True
                break
            if not bad_call:
                tu_inline_set.add(fn)
        # Pass B: depth-1 wrappers calling only Pass-A inline helpers / CRT / inline native overrides
        depth1_add = set()
        for fn in fast_set:
            if fn in tu_inline_set or fn in NATIVE_OVERRIDES or fn in member_to_head or uses_mmx_direct[fn]:
                continue
            if fn_full[fn].count("\n") > MAX_INLINE_LINES:
                continue
            if has_indirect_or_ext[fn]:
                continue
            bad_call = False
            for t in direct_calls[fn]:
                if t in INLINE_CRT_TARGETS or t in tu_inline_set:
                    continue
                if t in NATIVE_OVERRIDES and NATIVE_OVERRIDES[t][1]:
                    continue
                bad_call = True
                break
            if not bad_call:
                depth1_add.add(fn)
        tu_inline_set |= depth1_add
        inline_needs_xmm = {
            fn: (uses_xmm_direct[fn] or any(uses_xmm_direct.get(t, False) for t in direct_calls[fn] if t in tu_inline_set))
            for fn in tu_inline_set
        }
        total_inlined += len(tu_inline_set)

        # ---- Emit optimized TU ----
        first_start = matches[0].start() if matches else len(txt)
        header = txt[:first_start]
        header = header.replace('#include "../cpu32.h"', '#include "wwise_fast_decls.h"', 1)

        fdecl = ["/* BEGIN WWISE_FAST_DECLS */"]
        for fn in sorted(fast_set):
            if fn in cross_tu_set:
                # Already declared hidden in wwise_fast_decls.h
                continue
            fdecl.append(
                f"static void {fn}_fast(FastRegs * restrict _c_p, CPU * restrict _c_orig, uint8_t * const restrict _gm);"
            )
        for fn in sorted(tu_inline_set):
            if inline_needs_xmm[fn]:
                fdecl.append(
                    f"WF_ALWAYS_INLINE void {fn}_inl(FastGpr * restrict c, FastXmm * restrict _x, CPU * restrict _c_orig, uint8_t * const restrict _gm);"
                )
            else:
                fdecl.append(
                    f"WF_ALWAYS_INLINE void {fn}_inl(FastGpr * restrict c, CPU * restrict _c_orig, uint8_t * const restrict _gm);"
                )
        for head in sorted(fused_groups_info):
            fdecl.append(
                f"static void {head}_fused(FastRegs * restrict _c_p, CPU * restrict _c_orig, uint8_t * const restrict _gm, int _entry);"
            )
        fdecl.append("/* END WWISE_FAST_DECLS */\n\n")
        header = header + "\n".join(fdecl)

        out_parts = [header]
        last_end = first_start

        # Emit all inline helper definitions right after header so Clang always sees bodies before uses
        inl_defs = []
        for fn in sorted(tu_inline_set):
            has_x = inline_needs_xmm[fn]
            fi = transform_body(
                fn,
                fn_body[fn],
                has_xmm=has_x,
                has_mmx=False,
                is_inline_helper=True,
                fused_group_members=set(),
                tu_inline_set=tu_inline_set,
                inline_needs_xmm=inline_needs_xmm,
                global_fast_set=global_fast_set,
                uses_xmm_trans=uses_xmm_trans,
                clobbers_flags=clobbers_flags,
            )
            if has_x:
                inl_defs.append(
                    f"WF_ALWAYS_INLINE void {fn}_inl(FastGpr * restrict c, FastXmm * restrict _x, CPU * restrict _c_orig, uint8_t * const restrict _gm)\n"
                    f"{{\n"
                    f"    (void)_x; (void)_c_orig; (void)_gm;\n"
                    f"{fi}\n"
                    f"}}\n"
                )
            else:
                inl_defs.append(
                    f"WF_ALWAYS_INLINE void {fn}_inl(FastGpr * restrict c, CPU * restrict _c_orig, uint8_t * const restrict _gm)\n"
                    f"{{\n"
                    f"    (void)_c_orig; (void)_gm;\n"
                    f"{fi}\n"
                    f"}}\n"
                )
        if inl_defs:
            out_parts.append("/* BEGIN WWISE_INLINE_HELPERS */\n" + "".join(inl_defs) + "/* END WWISE_INLINE_HELPERS */\n\n")

        # Emit fused group implementations
        fused_defs = []
        for head in sorted(fused_groups_info):
            members = fused_groups_info[head]
            g_set = set(members)
            g_has_x = any(uses_xmm_direct[m] for m in members)
            g_has_mm = any(uses_mmx_direct[m] for m in members)

            ret_wb = "_c_p->g = _loc;"
            if g_has_x:
                ret_wb += " _c_p->x = _loc_x;"
            if g_has_mm:
                ret_wb += " " + " ".join(f"_c_orig->mm[{k}] = _mm{k};" for k in range(8))

            prologue = [
                f"static void {head}_fused(FastRegs * restrict _c_p, CPU * restrict _c_orig, uint8_t * const restrict _gm, int _entry)",
                "{",
                "    FastGpr _loc = _c_p->g;",
                "    FastGpr * restrict c = &_loc;",
            ]
            if g_has_x:
                prologue.append("    FastXmm _loc_x = _c_p->x;")
                prologue.append("    FastXmm * restrict _x = &_loc_x;")
            if g_has_mm:
                for k in range(8):
                    prologue.append(f"    MMX _mm{k} = _c_orig->mm[{k}];")
            prologue.append("    (void)_c_orig; (void)_gm;")
            prologue.append("    switch (_entry) {")
            for idx, m in enumerate(members):
                prologue.append(f"        case {idx}: goto {m}_ent;")
            prologue.append(f"        default: goto {members[0]}_ent;")
            prologue.append("    }")

            chunks = []
            for m in members:
                fi = transform_body(
                    m,
                    fn_body[m],
                    has_xmm=g_has_x,
                    has_mmx=g_has_mm,
                    is_inline_helper=False,
                    fused_group_members=g_set,
                    tu_inline_set=tu_inline_set,
                    inline_needs_xmm=inline_needs_xmm,
                    global_fast_set=global_fast_set,
                    uses_xmm_trans=uses_xmm_trans,
                    clobbers_flags=clobbers_flags,
                )
                fi = re.sub(r"\breturn;", f"{{ {ret_wb} return; }}", fi)
                chunks.append(f"{m}_ent:\n{fi}\n    {{ {ret_wb} return; }}")

            fused_defs.append("\n".join(prologue) + "\n" + "\n".join(chunks) + "\n}\n")
        if fused_defs:
            out_parts.append("/* BEGIN WWISE_FUSED_LOOPS */\n" + "".join(fused_defs) + "/* END WWISE_FUSED_LOOPS */\n\n")

        # Emit per-function bodies & wrappers
        transformed = 0
        for m in matches:
            if m.start() > last_end:
                out_parts.append(txt[last_end:m.start()])
            fn_name = m.group(2)
            full_fn = m.group(1)
            if fn_name in fast_set:
                qual = "WF_HIDDEN" if fn_name in cross_tu_set else "static"
                need_wrap_x = uses_xmm_trans[fn_name]

                def make_pub_wrapper():
                    if fn_name in NATIVE_OVERRIDES:
                        call_code, _ = NATIVE_OVERRIDES[fn_name]
                        return (
                            f"void {fn_name}(CPU * restrict _c_orig)\n"
                            f"{{\n"
                            f"    FastGpr _g;\n"
                            f"    wwise_load_gpr(&_g, _c_orig);\n"
                            f"    FastGpr * restrict c = &_g;\n"
                            f"    uint8_t * const restrict _gm = g_guest_mem;\n"
                            f"    {call_code}\n"
                            f"    wwise_store_gpr(_c_orig, &_g);\n"
                            f"}}\n"
                        )
                    if need_wrap_x:
                        return (
                            f"void {fn_name}(CPU * restrict _c_orig)\n"
                            f"{{\n"
                            f"    FastRegs _r;\n"
                            f"    wwise_load_fast(&_r, _c_orig);\n"
                            f"    {fn_name}_fast(&_r, _c_orig, g_guest_mem);\n"
                            f"    wwise_store_fast(_c_orig, &_r);\n"
                            f"}}\n"
                        )
                    return (
                        f"void {fn_name}(CPU * restrict _c_orig)\n"
                        f"{{\n"
                        f"    FastRegs _r;\n"
                        f"    wwise_load_gpr(&_r.g, _c_orig);\n"
                        f"    {fn_name}_fast(&_r, _c_orig, g_guest_mem);\n"
                        f"    wwise_store_gpr(_c_orig, &_r.g);\n"
                        f"}}\n"
                    )

                if fn_name in NATIVE_OVERRIDES:
                    call_code, _ = NATIVE_OVERRIDES[fn_name]
                    emitted = (
                        f"{qual} void {fn_name}_fast(FastRegs * restrict _c_p, CPU * restrict _c_orig, uint8_t * const restrict _gm)\n"
                        f"{{\n"
                        f"    FastGpr _loc = _c_p->g;\n"
                        f"    FastGpr * restrict c = &_loc;\n"
                        f"    (void)_c_orig;\n"
                        f"    {call_code}\n"
                        f"    _c_p->g = _loc;\n"
                        f"}}\n"
                        + make_pub_wrapper()
                    )
                elif fn_name in member_to_head:
                    head = member_to_head[fn_name]
                    idx = fused_groups_info[head].index(fn_name)
                    emitted = (
                        f"{qual} void {fn_name}_fast(FastRegs * restrict _c_p, CPU * restrict _c_orig, uint8_t * const restrict _gm)\n"
                        f"{{\n"
                        f"    {head}_fused(_c_p, _c_orig, _gm, {idx});\n"
                        f"}}\n"
                        + make_pub_wrapper()
                    )
                elif fn_name in tu_inline_set:
                    if inline_needs_xmm[fn_name]:
                        emitted = (
                            f"{qual} void {fn_name}_fast(FastRegs * restrict _c_p, CPU * restrict _c_orig, uint8_t * const restrict _gm)\n"
                            f"{{\n"
                            f"    FastGpr _loc = _c_p->g;\n"
                            f"    FastXmm _loc_x = _c_p->x;\n"
                            f"    {fn_name}_inl(&_loc, &_loc_x, _c_orig, _gm);\n"
                            f"    _c_p->g = _loc;\n"
                            f"    _c_p->x = _loc_x;\n"
                            f"}}\n"
                            + make_pub_wrapper()
                        )
                    else:
                        emitted = (
                            f"{qual} void {fn_name}_fast(FastRegs * restrict _c_p, CPU * restrict _c_orig, uint8_t * const restrict _gm)\n"
                            f"{{\n"
                            f"    FastGpr _loc = _c_p->g;\n"
                            f"    {fn_name}_inl(&_loc, _c_orig, _gm);\n"
                            f"    _c_p->g = _loc;\n"
                            f"}}\n"
                            + make_pub_wrapper()
                        )
                else:
                    has_x = uses_xmm_direct[fn_name]
                    has_mm = uses_mmx_direct[fn_name]
                    fi = transform_body(
                        fn_name,
                        fn_body[fn_name],
                        has_xmm=has_x,
                        has_mmx=has_mm,
                        is_inline_helper=False,
                        fused_group_members=set(),
                        tu_inline_set=tu_inline_set,
                        inline_needs_xmm=inline_needs_xmm,
                        global_fast_set=global_fast_set,
                        uses_xmm_trans=uses_xmm_trans,
                        clobbers_flags=clobbers_flags,
                    )
                    ret_wb = "_c_p->g = _loc;"
                    if has_x:
                        ret_wb += " _c_p->x = _loc_x;"
                    if has_mm:
                        ret_wb += " " + " ".join(f"_c_orig->mm[{k}] = _mm{k};" for k in range(8))
                    fi = re.sub(r"\breturn;", f"{{ {ret_wb} return; }}", fi)

                    decl_lines_fn = [
                        f"{qual} void {fn_name}_fast(FastRegs * restrict _c_p, CPU * restrict _c_orig, uint8_t * const restrict _gm)",
                        "{",
                        "    FastGpr _loc = _c_p->g;",
                        "    FastGpr * restrict c = &_loc;",
                    ]
                    if has_x:
                        decl_lines_fn.append("    FastXmm _loc_x = _c_p->x;")
                        decl_lines_fn.append("    FastXmm * restrict _x = &_loc_x;")
                    if has_mm:
                        for k in range(8):
                            decl_lines_fn.append(f"    MMX _mm{k} = _c_orig->mm[{k}];")
                    decl_lines_fn.append("    (void)_c_orig; (void)_gm;")
                    emitted = (
                        "\n".join(decl_lines_fn) + "\n"
                        + fi + "\n"
                        + f"    {ret_wb}\n"
                        + "}\n"
                        + make_pub_wrapper()
                    )

                out_parts.append(emitted)
                transformed += 1
            else:
                out_parts.append(full_fn)
            last_end = m.end()

        if last_end < len(txt):
            out_parts.append(txt[last_end:])

        with open(out_path, "w", encoding="utf-8", newline="\n") as f:
            f.write("".join(out_parts))

        total_xform += transformed
        total_large += sl
        total_spec += ss
        print(
            f"[wwise_fast] {os.path.basename(out_path):34s}: opt={transformed:4d}, "
            f"fused_grps={len(fused_groups_info):2d}, inl={len(tu_inline_set):3d}, "
            f"skip_large={sl}, skip_spec={ss}"
        )

    print(
        f"[wwise_fast] TOTAL: {total_xform:,} Wwise funcs optimized "
        f"(cross_tu={len(cross_tu_set)}, fused={total_fused_fns} funcs in {total_fused_groups} groups, "
        f"always_inline={total_inlined}, native={len(NATIVE_OVERRIDES)}, "
        f"skip_large={total_large}, skip_spec={total_spec})"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
