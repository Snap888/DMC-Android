#!/usr/bin/env python3
"""
tools/optimize_hot_tus.py — Registerized + Native 128-Bit NEON Optimizer
for NTJobCode.dll and Top Hot UE3 RenderingThread/GameThread/Skinning/Math TUs.

Reads pristine lifted TUs (leaving originals 100% untouched for host A/B parity tests)
and deterministically generates optimized counterparts under:
  - recomp/ntjobcode/fast/recomp_ntjobcode_0000_fast.c
  - recomp/exe/hot_fast/recomp_exe_XXXX_fast.c

Transformations applied to every eligible function:
  1. Scalarized `HotRegs` (GPRs + EFLAGS + HFXMM xmm0..xmm7) copied into a local
     `HotRegs _loc = *_c_p` alongside `uint8_t * const restrict _gm = g_guest_mem`,
     eliminating `g_guest_mem` pointer aliasing and triggering LLVM/GCC SROA + >90%
     dead-flag elimination.
  2. Native 128-bit NEON vectorization for packed SSE1/SSE2:
     addps/subps/mulps/divps, addpd/subpd/mulpd/divpd, NaN-exact minps/maxps,
     sqrtps/rcpps/rsqrtps, xorps/andps/orps/andnps/pxor/pand/por/pandn,
     shufps/pshufd/unpcklps/unpckhps, cmp{eq,lt,le,unord,neq,nlt,nle,ord}ps,
     cvtdq2ps/cvttps2dq/cvtps2dq, cvtps2pd/cvtpd2ps, paddd/psubd,
     punpck{l,h}{bw,wd}, pack{ssdw,uswb,sswb}, movmskps, and 64-bit movq loads.
  3. Zero-spill intra-TU `L_YYYYYYYY_fast(c, _c_orig, _gm)` calls + `static inline`
     for small non-recursive helpers (<= 85 lines).
  4. Inline stateless CRT memory/math/stack helpers (`memcpy`, `memmove`, `memset`,
     `__security_check_cookie`, `_alloca_probe_16`, `_chkstk`, `_CI*`, `floor`, `ceil`).
  5. Strict safety disqualification: functions containing `atomic_*`, `__atomic_*`,
     `setjmp`, `dmc_eh_*`, `cpu_pause`, `do_cpuid`, `do_rdtsc`, `c->mm[`, `c->mxcsr`,
     `RECOMP_TODO`, `eflags_pack/unpack`, `bit_string_op`, `rdf80/wrf80`, `op_rcl/rcr/
     shld/shrd/bittest`, `fxam_op`, `fprem`, pure trap/thunk stubs, or >5000 lines
     remain untouched `void L_XXXXXXXX(CPU *c)`.
"""

import os
import re
import sys

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

# (rel_input_path, rel_output_dir, module_kind)
# Selected via static call-graph in-degree, GDynamicRHI/D3D9 call-site density,
# packed-SSE4f density, and on-device POCO F3 simpleperf profiling (HANDOFF.md §4.4).
# Excludes recomp_exe_0001.c (0001-render-ring-arm64-ordering.patch) and all Wwise TUs.
TARGET_SPECS = [
    # NTJobCode.dll (L_11303400 morph/vertex delta kernel + all SSE worker kernels)
    ("recomp/ntjobcode/recomp_ntjobcode_0000.c", "recomp/ntjobcode/fast", "ntjobcode"),
    # Core UE3 Foundation / Math / Render Ring Wait (GameThread + global helpers)
    ("recomp/exe/recomp_exe_0000.c", "recomp/exe/hot_fast", "exe"),  # Core FMatrix/FVector/TArray (112,976 callers)
    ("recomp/exe/recomp_exe_0002.c", "recomp/exe/hot_fast", "exe"),  # L_004501C0 ring wait + FRenderResource (11,251 callers)
    ("recomp/exe/recomp_exe_0004.c", "recomp/exe/hot_fast", "exe"),  # Core UObject/FMemory/DevTick (118,077 callers; EH skipped)
    # RenderingThread: FD3D9DynamicRHI + FSceneRenderer + Scene/Lighting/Shadow/PostProcess
    ("recomp/exe/recomp_exe_0007.c", "recomp/exe/hot_fast", "exe"),  # Core Render + AnimDecomp (221 GDynamicRHI, 14,744 XMM)
    ("recomp/exe/recomp_exe_0008.c", "recomp/exe/hot_fast", "exe"),  # SceneRendering / DownSample / LightAtten (212 GDynamicRHI)
    ("recomp/exe/recomp_exe_0010.c", "recomp/exe/hot_fast", "exe"),  # SceneRendering / View / ImageReflection (150 GDynamicRHI)
    ("recomp/exe/recomp_exe_0022.c", "recomp/exe/hot_fast", "exe"),  # L_00766BA0 hot texture memcpy + BeginDrawingCommand
    ("recomp/exe/recomp_exe_0043.c", "recomp/exe/hot_fast", "exe"),  # FSceneRenderer / Deferred / LightMap (377 GDynamicRHI)
    ("recomp/exe/recomp_exe_0044.c", "recomp/exe/hot_fast", "exe"),  # FSceneRenderer / Lights / Shadows / Fog (282 GDynamicRHI)
    ("recomp/exe/recomp_exe_0045.c", "recomp/exe/hot_fast", "exe"),  # FSceneRenderer / FinishRendering / PostProcessAA (237 GDynamicRHI)
    ("recomp/exe/recomp_exe_0046.c", "recomp/exe/hot_fast", "exe"),  # #1 FSceneRenderer ShadowDepth/BasePass/LightAtten (701 GDynamicRHI)
    ("recomp/exe/recomp_exe_0059.c", "recomp/exe/hot_fast", "exe"),  # Scaleform GFxUI / HUD D3D9 rendering (181 GDynamicRHI)
    ("recomp/exe/recomp_exe_0100.c", "recomp/exe/hot_fast", "exe"),  # Core FD3D9DynamicRHI (598 D3D9 calls, 126 GDynamicRHI)
    ("recomp/exe/recomp_exe_0101.c", "recomp/exe/hot_fast", "exe"),  # FD3D9DynamicRHI + GFx & BasePass shaders (365 D3D9 calls)
    # Skeletal Skinning / Animation / Combat Particles SIMD
    ("recomp/exe/recomp_exe_0035.c", "recomp/exe/hot_fast", "exe"),  # #1 UE3 Gameplay Packed-SSE Math/Anim/Transform (36,813 XMM)
    ("recomp/exe/recomp_exe_0036.c", "recomp/exe/hot_fast", "exe"),  # USkeletalMeshComponent / AnimTree / Skinning (23,396 XMM)
    ("recomp/exe/recomp_exe_0037.c", "recomp/exe/hot_fast", "exe"),  # SkeletalMesh / CPUSkin / GPUSkin (15,710 XMM)
    ("recomp/exe/recomp_exe_0049.c", "recomp/exe/hot_fast", "exe"),  # Combat Particle Tick & Update SIMD (26,017 XMM)
]

MAX_FAST_LINES = 5000
MAX_FUSED_GROUP_LINES = 3000
MAX_INLINE_LINES = 85

INLINE_CRT_EXE = {
    "L_0208F586", "L_0208F58C", "L_0208F524", "L_0208F650", "L_0208F680",
    "L_0208F50C", "L_0208FF30", "L_0208FF3C", "L_0208FF42", "L_0208F8FA",
    "L_0208F900", "L_0208FF54", "L_0208F506", "L_0208F500",
}
INLINE_CRT_NT = {"L_1130D294", "L_1130D34C"}

DISQUALIFY_TOKENS = (
    "do_cpuid",
    "do_rdtsc",
    "c->mm[",
    "c->mxcsr",
    "RECOMP_TODO",
    "atomic_",
    "__atomic_",
    "cpu_pause",
    "dmc_rcmd_",
    "setjmp",
    "dmc_eh_",
    "dispatch_jmp(",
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

# ---- Packed SSE1/SSE2 vectorization regexes (run BEFORE c->xmm[N] -> c->xmmN) ----
RE_BIN_PS = re.compile(
    r"\{\s*XMM _s = ([^;]+);\s*XMM _d = (c->xmm\[[0-7]\]);\s*"
    r"\2\.f32\[0\] = _d\.f32\[0\] ([+\-*/]) _s\.f32\[0\];\s*"
    r"\2\.f32\[1\] = _d\.f32\[1\] \3 _s\.f32\[1\];\s*"
    r"\2\.f32\[2\] = _d\.f32\[2\] \3 _s\.f32\[2\];\s*"
    r"\2\.f32\[3\] = _d\.f32\[3\] \3 _s\.f32\[3\];\s*\}"
)
RE_BIN_PD = re.compile(
    r"\{\s*XMM _s = ([^;]+);\s*XMM _d = (c->xmm\[[0-7]\]);\s*"
    r"\2\.f64\[0\] = _d\.f64\[0\] ([+\-*/]) _s\.f64\[0\];\s*"
    r"\2\.f64\[1\] = _d\.f64\[1\] \3 _s\.f64\[1\];\s*\}"
)
RE_MINMAX_PS = re.compile(
    r"\{\s*XMM _s = ([^;]+);\s*XMM _d = (c->xmm\[[0-7]\]);\s*"
    r"\2\.f32\[0\] = (sse_(?:min|max)f)\(_d\.f32\[0\], _s\.f32\[0\]\);\s*"
    r"\2\.f32\[1\] = \3\(_d\.f32\[1\], _s\.f32\[1\]\);\s*"
    r"\2\.f32\[2\] = \3\(_d\.f32\[2\], _s\.f32\[2\]\);\s*"
    r"\2\.f32\[3\] = \3\(_d\.f32\[3\], _s\.f32\[3\]\);\s*\}"
)
RE_SQRT_PS = re.compile(
    r"\{\s*XMM _s = ([^;]+);\s*"
    r"(c->xmm\[[0-7]\])\.f32\[0\] = sqrtf\(_s\.f32\[0\]\);\s*"
    r"\2\.f32\[1\] = sqrtf\(_s\.f32\[1\]\);\s*"
    r"\2\.f32\[2\] = sqrtf\(_s\.f32\[2\]\);\s*"
    r"\2\.f32\[3\] = sqrtf\(_s\.f32\[3\]\);\s*\}"
)
RE_RCP_PS = re.compile(
    r"\{\s*XMM _s = ([^;]+);\s*"
    r"(c->xmm\[[0-7]\])\.f32\[0\] = 1\.0f / _s\.f32\[0\];\s*"
    r"\2\.f32\[1\] = 1\.0f / _s\.f32\[1\];\s*"
    r"\2\.f32\[2\] = 1\.0f / _s\.f32\[2\];\s*"
    r"\2\.f32\[3\] = 1\.0f / _s\.f32\[3\];\s*\}"
)
RE_RSQRT_PS = re.compile(
    r"\{\s*XMM _s = ([^;]+);\s*"
    r"(c->xmm\[[0-7]\])\.f32\[0\] = 1\.0f / sqrtf\(_s\.f32\[0\]\);\s*"
    r"\2\.f32\[1\] = 1\.0f / sqrtf\(_s\.f32\[1\]\);\s*"
    r"\2\.f32\[2\] = 1\.0f / sqrtf\(_s\.f32\[2\]\);\s*"
    r"\2\.f32\[3\] = 1\.0f / sqrtf\(_s\.f32\[3\]\);\s*\}"
)
RE_BIT_PS = re.compile(
    r"\{\s*XMM _s = ([^;]+);\s*(c->xmm\[[0-7]\])\.u64\[0\] (\^|\&|\|)= _s\.u64\[0\];\s*"
    r"\2\.u64\[1\] \3= _s\.u64\[1\];\s*\}"
)
RE_ANDN_PS = re.compile(
    r"\{\s*XMM _s = ([^;]+);\s*(c->xmm\[[0-7]\])\.u64\[0\] = ~\2\.u64\[0\] & _s\.u64\[0\];\s*"
    r"\2\.u64\[1\] = ~\2\.u64\[1\] & _s\.u64\[1\];\s*\}"
)
RE_SHUF_PS = re.compile(
    r"\{\s*XMM _s = ([^;]+);\s*XMM _d = (c->xmm\[[0-7]\]);\s*"
    r"\2\.u32\[0\] = (_[ds])\.u32\[([0-3])\];\s*"
    r"\2\.u32\[1\] = (_[ds])\.u32\[([0-3])\];\s*"
    r"\2\.u32\[2\] = (_[ds])\.u32\[([0-3])\];\s*"
    r"\2\.u32\[3\] = (_[ds])\.u32\[([0-3])\];\s*\}"
)
RE_CMP_PS = re.compile(
    r"\{\s*XMM _s = ([^;]+);\s*XMM _d = (c->xmm\[[0-7]\]);\s*"
    r"\{ float _a = _d\.f32\[0\], _b = _s\.f32\[0\]; \2\.u32\[0\] = ([^?]+)\? 0xFFFFFFFFu : 0; \}\s*"
    r"\{ float _a = _d\.f32\[1\], _b = _s\.f32\[1\]; \2\.u32\[1\] = \3\? 0xFFFFFFFFu : 0; \}\s*"
    r"\{ float _a = _d\.f32\[2\], _b = _s\.f32\[2\]; \2\.u32\[2\] = \3\? 0xFFFFFFFFu : 0; \}\s*"
    r"\{ float _a = _d\.f32\[3\], _b = _s\.f32\[3\]; \2\.u32\[3\] = \3\? 0xFFFFFFFFu : 0; \}\s*\}"
)
RE_CVTDQ2PS = re.compile(
    r"\{\s*XMM _s = ([^;]+);\s*"
    r"(c->xmm\[[0-7]\])\.f32\[0\] = \(float\)_s\.i32\[0\];\s*"
    r"\2\.f32\[1\] = \(float\)_s\.i32\[1\];\s*"
    r"\2\.f32\[2\] = \(float\)_s\.i32\[2\];\s*"
    r"\2\.f32\[3\] = \(float\)_s\.i32\[3\];\s*\}"
)
RE_CVTTPS2DQ = re.compile(
    r"\{\s*XMM _s = ([^;]+);\s*"
    r"(c->xmm\[[0-7]\])\.i32\[0\] = sse_cvtt_i32\(_s\.f32\[0\]\);\s*"
    r"\2\.i32\[1\] = sse_cvtt_i32\(_s\.f32\[1\]\);\s*"
    r"\2\.i32\[2\] = sse_cvtt_i32\(_s\.f32\[2\]\);\s*"
    r"\2\.i32\[3\] = sse_cvtt_i32\(_s\.f32\[3\]\);\s*\}"
)
RE_CVTPS2DQ = re.compile(
    r"\{\s*XMM _s = ([^;]+);\s*"
    r"(c->xmm\[[0-7]\])\.i32\[0\] = sse_cvtt_i32\(nearbyintf\(_s\.f32\[0\]\)\);\s*"
    r"\2\.i32\[1\] = sse_cvtt_i32\(nearbyintf\(_s\.f32\[1\]\)\);\s*"
    r"\2\.i32\[2\] = sse_cvtt_i32\(nearbyintf\(_s\.f32\[2\]\)\);\s*"
    r"\2\.i32\[3\] = sse_cvtt_i32\(nearbyintf\(_s\.f32\[3\]\)\);\s*\}"
)
RE_CVTPS2PD_REG = re.compile(
    r"\{\s*float _a = (c->xmm\[[0-7]\])\.f32\[0\], _b = \1\.f32\[1\];\s*"
    r"(c->xmm\[[0-7]\])\.f64\[0\] = _a;\s*\2\.f64\[1\] = _b;\s*\}"
)
RE_CVTPS2PD_MEM = re.compile(
    r"\{\s*uint32_t _p = ([^;]+);\s*float _a = rdf32\(_p\), _b = rdf32\(_p \+ 4u\);\s*"
    r"(c->xmm\[[0-7]\])\.f64\[0\] = _a;\s*\2\.f64\[1\] = _b;\s*\}"
)
RE_CVTPD2PS = re.compile(
    r"\{\s*XMM _s = ([^;]+);\s*"
    r"(c->xmm\[[0-7]\])\.f32\[0\] = \(float\)_s\.f64\[0\];\s*"
    r"\2\.f32\[1\] = \(float\)_s\.f64\[1\];\s*"
    r"\2\.i32\[2\] = 0;\s*\2\.i32\[3\] = 0;\s*\}"
)
RE_PINT32 = re.compile(
    r"\{\s*XMM _s = ([^;]+);\s*XMM _d = (c->xmm\[[0-7]\]);\s*"
    r"\2\.u32\[0\] = \(uint32_t\)\(_d\.u32\[0\] ([+\-]) _s\.u32\[0\]\);\s*"
    r"\2\.u32\[1\] = \(uint32_t\)\(_d\.u32\[1\] \3 _s\.u32\[1\]\);\s*"
    r"\2\.u32\[2\] = \(uint32_t\)\(_d\.u32\[2\] \3 _s\.u32\[2\]\);\s*"
    r"\2\.u32\[3\] = \(uint32_t\)\(_d\.u32\[3\] \3 _s\.u32\[3\]\);\s*\}"
)
RE_PUNPCK_LBW = re.compile(
    r"\{\s*XMM _s = ([^;]+);\s*XMM _d = (c->xmm\[[0-7]\]);\s*XMM _t;\s*"
    r"_t\.u8\[0\] = _d\.u8\[0\]; _t\.u8\[1\] = _s\.u8\[0\];[^}]+?_t\.u8\[15\] = _s\.u8\[7\];\s*\2 = _t;\s*\}"
)
RE_PUNPCK_HBW = re.compile(
    r"\{\s*XMM _s = ([^;]+);\s*XMM _d = (c->xmm\[[0-7]\]);\s*XMM _t;\s*"
    r"_t\.u8\[0\] = _d\.u8\[8\]; _t\.u8\[1\] = _s\.u8\[8\];[^}]+?_t\.u8\[15\] = _s\.u8\[15\];\s*\2 = _t;\s*\}"
)
RE_PUNPCK_LWD = re.compile(
    r"\{\s*XMM _s = ([^;]+);\s*XMM _d = (c->xmm\[[0-7]\]);\s*XMM _t;\s*"
    r"_t\.u16\[0\] = _d\.u16\[0\]; _t\.u16\[1\] = _s\.u16\[0\];[^}]+?_t\.u16\[7\] = _s\.u16\[3\];\s*\2 = _t;\s*\}"
)
RE_PUNPCK_HWD = re.compile(
    r"\{\s*XMM _s = ([^;]+);\s*XMM _d = (c->xmm\[[0-7]\]);\s*XMM _t;\s*"
    r"_t\.u16\[0\] = _d\.u16\[4\]; _t\.u16\[1\] = _s\.u16\[4\];[^}]+?_t\.u16\[7\] = _s\.u16\[7\];\s*\2 = _t;\s*\}"
)
RE_PACKSSDW = re.compile(
    r"\{\s*XMM _s = ([^;]+);\s*XMM _d = (c->xmm\[[0-7]\]);\s*"
    r"\2\.i16\[0\] = sse_sat_i16\(\(int32_t\)_d\.i32\[0\]\);[^}]+?\2\.i16\[7\] = sse_sat_i16\(\(int32_t\)_s\.i32\[3\]\);\s*\}"
)
RE_PACKUSWB = re.compile(
    r"\{\s*XMM _s = ([^;]+);\s*XMM _d = (c->xmm\[[0-7]\]);\s*"
    r"\2\.u8\[0\] = sse_sat_u8\(\(int32_t\)_d\.i16\[0\]\);[^}]+?\2\.u8\[15\] = sse_sat_u8\(\(int32_t\)_s\.i16\[7\]\);\s*\}"
)
RE_PACKSSWB = re.compile(
    r"\{\s*XMM _s = ([^;]+);\s*XMM _d = (c->xmm\[[0-7]\]);\s*"
    r"\2\.i8\[0\] = sse_sat_i8\(\(int32_t\)_d\.i16\[0\]\);[^}]+?\2\.i8\[15\] = sse_sat_i8\(\(int32_t\)_s\.i16\[7\]\);\s*\}"
)
RE_MOVMSKPS = re.compile(
    r"\{\s*XMM _s = ([^;]+);\s*(c->[a-z]{3}) = \(uint32_t\)\("
    r"\(uint32_t\)\(\(_s\.u32\[0\] >> 31\) & 1u\) << 0 \| "
    r"\(uint32_t\)\(\(_s\.u32\[1\] >> 31\) & 1u\) << 1 \| "
    r"\(uint32_t\)\(\(_s\.u32\[2\] >> 31\) & 1u\) << 2 \| "
    r"\(uint32_t\)\(\(_s\.u32\[3\] >> 31\) & 1u\) << 3\);\s*\}"
)
RE_MOVQ_MEM = re.compile(
    r"(c->xmm\[[0-7]\])\.u64\[0\] = rdxm\(([^\n;]+)\)\.u64\[0\];\s*\1\.u64\[1\] = 0;"
)
RE_MOVQ_REG = re.compile(
    r"(c->xmm\[[0-7]\])\.u64\[0\] = (c->xmm\[[0-7]\])\.u64\[0\];\s*\1\.u64\[1\] = 0;"
)

OP_TO_V4F = {"+": "hf_v4f_add", "-": "hf_v4f_sub", "*": "hf_v4f_mul", "/": "hf_v4f_div"}
OP_TO_V2F = {"+": "hf_v2f_add", "-": "hf_v2f_sub", "*": "hf_v2f_mul", "/": "hf_v2f_div"}
OP_TO_V4U = {"^": "hf_v4u_xor", "&": "hf_v4u_and", "|": "hf_v4u_or"}
CMP_PRED_MAP = {
    "(_a == _b)": "hf_v4f_cmpeq",
    "(_a < _b)": "hf_v4f_cmplt",
    "(_a <= _b)": "hf_v4f_cmple",
    "(_a != _a || _b != _b)": "hf_v4f_cmpunord",
    "!(_a == _b)": "hf_v4f_cmpneq",
    "!(_a < _b)": "hf_v4f_cmpnlt",
    "!(_a <= _b)": "hf_v4f_cmpnle",
    "!(_a != _a || _b != _b)": "hf_v4f_cmpord",
}


def vectorize_sse(body: str) -> str:
    if "xmm[" not in body and "XMM" not in body:
        return body

    if ".f32[3] =" in body:
        body = RE_BIN_PS.sub(
            lambda m: f"{m.group(2)} = {OP_TO_V4F[m.group(3)]}({m.group(2)}, {m.group(1)});",
            body,
        )
        if "sse_minf" in body or "sse_maxf" in body:
            body = RE_MINMAX_PS.sub(
                lambda m: f"{m.group(2)} = {'hf_v4f_min' if 'min' in m.group(3) else 'hf_v4f_max'}({m.group(2)}, {m.group(1)});",
                body,
            )
        if "sqrtf(" in body:
            body = RE_SQRT_PS.sub(lambda m: f"{m.group(2)} = hf_v4f_sqrt({m.group(1)});", body)
            body = RE_RSQRT_PS.sub(lambda m: f"{m.group(2)} = hf_v4f_rsqrt({m.group(1)});", body)
        if "1.0f /" in body:
            body = RE_RCP_PS.sub(lambda m: f"{m.group(2)} = hf_v4f_rcp({m.group(1)});", body)
        if "(float)_s.i32[" in body:
            body = RE_CVTDQ2PS.sub(lambda m: f"{m.group(2)} = hf_v4_cvtdq2ps({m.group(1)});", body)

    if ".f64[1] =" in body:
        body = RE_BIN_PD.sub(
            lambda m: f"{m.group(2)} = {OP_TO_V2F[m.group(3)]}({m.group(2)}, {m.group(1)});",
            body,
        )
        if "float _a =" in body:
            body = RE_CVTPS2PD_REG.sub(lambda m: f"{m.group(2)} = hf_v2_cvtps2pd({m.group(1)});", body)
            body = RE_CVTPS2PD_MEM.sub(lambda m: f"{m.group(2)} = hf_v2_cvtps2pd_mem(_gm, {m.group(1)});", body)

    if "(float)_s.f64[0]" in body:
        body = RE_CVTPD2PS.sub(lambda m: f"{m.group(2)} = hf_v2_cvtpd2ps({m.group(1)});", body)

    if ".u64[1]" in body:
        def repl_bit(m):
            src, dst, op = m.group(1).strip(), m.group(2), m.group(3)
            if op == "^" and src == dst:
                return f"{dst} = hf_v4u_zero();"
            return f"{dst} = {OP_TO_V4U[op]}({dst}, {src});"

        body = RE_BIT_PS.sub(repl_bit, body)
        if "& _s.u64[0]" in body:
            body = RE_ANDN_PS.sub(lambda m: f"{m.group(2)} = hf_v4u_andn({m.group(2)}, {m.group(1)});", body)
        if ".u64[1] = 0;" in body:
            if "rdxm(" in body:
                body = RE_MOVQ_MEM.sub(lambda m: f"{m.group(1)} = hf_load_u64(rd64({m.group(2)}));", body)
            body = RE_MOVQ_REG.sub(lambda m: f"{m.group(1)} = hf_load_u64({m.group(2)}.u64[0]);", body)

    if ".u32[3] =" in body:
        def repl_shuf(m):
            src, dst = m.group(1), m.group(2)
            p0, i0 = m.group(3), m.group(4)
            p1, i1 = m.group(5), m.group(6)
            p2, i2 = m.group(7), m.group(8)
            p3, i3 = m.group(9), m.group(10)
            if src == dst and i0 == i1 == i2 == i3:
                return f"{{ uint32_t _b = {dst}.u32[{i0}]; {dst}.v4u = (hf_v4u32){{ _b, _b, _b, _b }}; }}"
            return (
                f"{{ HFXMM _s = {src}; HFXMM _d = {dst}; "
                f"{dst}.v4u = (hf_v4u32){{ {p0}.u32[{i0}], {p1}.u32[{i1}], {p2}.u32[{i2}], {p3}.u32[{i3}] }}; }}"
            )

        body = RE_SHUF_PS.sub(repl_shuf, body)
        if "0xFFFFFFFFu : 0;" in body:
            def repl_cmp(m):
                pred = m.group(3).strip()
                fn = CMP_PRED_MAP.get(pred)
                if not fn:
                    return m.group(0)
                return f"{m.group(2)} = {fn}({m.group(2)}, {m.group(1)});"

            body = RE_CMP_PS.sub(repl_cmp, body)
        if "(uint32_t)(_d.u32[0]" in body:
            body = RE_PINT32.sub(
                lambda m: f"{m.group(2)} = {'hf_v4u_add' if m.group(3) == '+' else 'hf_v4u_sub'}({m.group(2)}, {m.group(1)});",
                body,
            )

    if ".i32[3] = sse_cvtt_i32(" in body:
        body = RE_CVTTPS2DQ.sub(lambda m: f"{m.group(2)} = hf_v4_cvttps2dq({m.group(1)});", body)
        if "nearbyintf(" in body:
            body = RE_CVTPS2DQ.sub(lambda m: f"{m.group(2)} = hf_v4_cvtps2dq({m.group(1)});", body)

    if "_t.u8[0]" in body:
        body = RE_PUNPCK_LBW.sub(lambda m: f"{m.group(2)} = hf_punpcklbw({m.group(2)}, {m.group(1)});", body)
        body = RE_PUNPCK_HBW.sub(lambda m: f"{m.group(2)} = hf_punpckhbw({m.group(2)}, {m.group(1)});", body)
    if "_t.u16[0]" in body:
        body = RE_PUNPCK_LWD.sub(lambda m: f"{m.group(2)} = hf_punpcklwd({m.group(2)}, {m.group(1)});", body)
        body = RE_PUNPCK_HWD.sub(lambda m: f"{m.group(2)} = hf_punpckhwd({m.group(2)}, {m.group(1)});", body)
    if "sse_sat_" in body:
        body = RE_PACKSSDW.sub(lambda m: f"{m.group(2)} = hf_packssdw({m.group(2)}, {m.group(1)});", body)
        body = RE_PACKUSWB.sub(lambda m: f"{m.group(2)} = hf_packuswb({m.group(2)}, {m.group(1)});", body)
        body = RE_PACKSSWB.sub(lambda m: f"{m.group(2)} = hf_packsswb({m.group(2)}, {m.group(1)});", body)
    if ">> 31) & 1u) << 3" in body:
        body = RE_MOVMSKPS.sub(lambda m: f"{m.group(2)} = hf_movmskps({m.group(1)});", body)

    if "XMM" in body:
        body = RE_XMM_TYPE.sub("HFXMM", body)
    return body


RE_XMM_TYPE = re.compile(r"\bXMM\b")
RE_FS_RD_PAT = re.compile(r"\bFS_RD(8|16|32)\(c,\s*")
RE_FS_WR_PAT = re.compile(r"\bFS_WR(8|16|32)\(c,\s*")
RE_XMM_IDX = re.compile(r"\bc->xmm\[([0-7])\]")
RE_LOAD_SS = re.compile(r"\bsse_load_ss\(&(c->xmm[0-7]),\s*([^\n;]+)\);")
RE_LOAD_SD = re.compile(r"\bsse_load_sd\(&(c->xmm[0-7]),\s*([^\n;]+)\);")
RE_VEC_LANE = re.compile(r"(\bc->xmm[0-7]|\b_[ds])\.(f32|f64|u32|i32|u64|u16|i16|u8|i8)\[")
LANE_TO_VEC = {
    "f32": "v4f", "f64": "v2f", "u32": "v4u", "i32": "v4i",
    "u64": "v2u", "u16": "v8u", "i16": "v8i", "u8": "v16u", "i8": "v16i",
}
RE_MEM_OPS = re.compile(
    r"\b(rd8|rd16|rd32|rd64|wr8|wr16|wr32|wr64|rdss|rdsd|rdxm|wrss|wrsd|wrxm|"
    r"rdf32|rdf64|rdi16|rdi32|rdi64|wrf32|wrf64|wri16_trunc|wri32_trunc|wri64_trunc|"
    r"wri16|wri32|wri64)\("
)
RE_PUSH32 = re.compile(r"\bpush32\(c,\s*")
RE_POP32 = re.compile(r"\bpop32\(c\)")
RE_PUSH16 = re.compile(r"\bpush16\(c,\s*")
RE_POP16 = re.compile(r"\bpop16\(c\)")
RE_LCALL = re.compile(r"\b(L_[0-9A-F]{8})\(c\);")
RE_TAIL_JUMP = re.compile(r"\b(L_[0-9A-F]{8})\(c\);\s*return;")
RE_DISP = re.compile(r"\b(dispatch(?:_jmp)?)\(c,\s*([^\n;]+)\);")
RE_TRAP = re.compile(r"\bdmc_editor_trap\(c,\s*([^)]+)\);")
RE_RETURN = re.compile(r"\breturn;")
RE_LABEL_DEF = re.compile(r"^(L_[0-9A-F]{8}):$", re.M)
TAIL_RET_MARKER = "__HF_TAIL_RET__"
RE_FPU_SW = re.compile(r"\bc->fpu_sw\b")
RE_FPU_CW = re.compile(r"\bc->fpu_cw\b")
RE_FPU_TOP = re.compile(r"\bc->fpu_top\b")
RE_FPUSH = re.compile(r"\bfpush\(c,")
RE_FPOP = re.compile(r"\bfpop\(c\)")
RE_FST = re.compile(r"\bfst\(c,")
RE_FCOMPARE = re.compile(r"\bfcompare\(c,")


def rewrite_fs_ops(body: str) -> str:
    """Safely rewrite FS_RD{8,16,32}(c, expr) and FS_WR{8,16,32}(c, expr, val) with balanced parens."""
    if "FS_" not in body:
        return body

    def replace_call(text: str, pat, is_write: bool) -> str:
        out = []
        pos = 0
        while True:
            m = pat.search(text, pos)
            if not m:
                out.append(text[pos:])
                break
            out.append(text[pos:m.start()])
            bits = m.group(1)
            i = m.end()
            depth = 1
            comma_idx = -1
            while i < len(text) and depth > 0:
                ch = text[i]
                if ch == "(":
                    depth += 1
                elif ch == ")":
                    depth -= 1
                    if depth == 0:
                        break
                elif ch == "," and depth == 1 and is_write and comma_idx < 0:
                    comma_idx = i
                i += 1
            if depth != 0:
                raise RuntimeError(f"Unbalanced FS op in fast optimizer")
            if is_write:
                assert comma_idx >= 0
                off_expr = text[m.end():comma_idx].strip()
                val_expr = text[comma_idx + 1:i].strip()
                out.append(
                    f"hf_wr{bits}(_gm, (uint32_t)(_c_orig->fs_base + (uint32_t)({off_expr})), {val_expr})"
                )
            else:
                off_expr = text[m.end():i].strip()
                out.append(
                    f"hf_rd{bits}(_gm, (uint32_t)(_c_orig->fs_base + (uint32_t)({off_expr})))"
                )
            pos = i + 1
        return "".join(out)

    if "FS_RD" in body:
        body = replace_call(body, RE_FS_RD_PAT, False)
    if "FS_WR" in body:
        body = replace_call(body, RE_FS_WR_PAT, True)
    return body


RE_DIRECT_IAT_MEMMOVE = re.compile(
    r"\{\s*uint32_t _ct = hf_rd32\(_gm, \(GVA\(0x0231D74C\)\)\);\s*"
    r"hf_push32\(c, _gm, (0x[0-9A-F]{8}u)\);\s*dispatch\(c, _ct\);\s*\}"
)
RE_DIRECT_IAT_CEIL = re.compile(
    r"\{\s*uint32_t _ct = hf_rd32\(_gm, \(GVA\(0x0231D644\)\)\);\s*"
    r"hf_push32\(c, _gm, (0x[0-9A-F]{8}u)\);\s*dispatch\(c, _ct\);\s*\}"
)


def tarjan_scc(nodes, adj):
    """Iterative Tarjan SCC over directed tail-jump graph."""
    idx = 0
    indices = {}
    low = {}
    stack = []
    on_stack = set()
    sccs = []
    for root in nodes:
        if root in indices:
            continue
        call_st = [(root, iter(sorted(adj.get(root, ()))))]
        indices[root] = low[root] = idx
        idx += 1
        stack.append(root)
        on_stack.add(root)
        while call_st:
            u, it = call_st[-1]
            try:
                w = next(it)
                if w not in indices:
                    indices[w] = low[w] = idx
                    idx += 1
                    stack.append(w)
                    on_stack.add(w)
                    call_st.append((w, iter(sorted(adj.get(w, ())))))
                elif w in on_stack:
                    if indices[w] < low[u]:
                        low[u] = indices[w]
            except StopIteration:
                call_st.pop()
                if call_st:
                    pu = call_st[-1][0]
                    if low[u] < low[pu]:
                        low[pu] = low[u]
                if low[u] == indices[u]:
                    comp = []
                    while True:
                        w = stack.pop()
                        on_stack.remove(w)
                        comp.append(w)
                        if w == u:
                            break
                    sccs.append(comp)
    return sccs


def _inline_crt_call(tgt: str, mod_kind: str):
    if mod_kind == "exe":
        if tgt == "L_0208F586":
            return "hf_crt_memset(c, _gm);"
        if tgt == "L_0208F58C":
            return "hf_crt_memcpy(c, _gm);"
        if tgt == "L_0208F524":
            return "hf_crt_sec_check_cookie(c, _c_orig, _gm);"
        if tgt == "L_0208F650":
            return "hf_crt_alloca16(c, _gm);"
        if tgt == "L_0208F680":
            return "hf_crt_chkstk(c, _gm);"
        if tgt == "L_0208F50C":
            return "hf_crt_CIpow(c, _c_orig);"
        if tgt == "L_0208FF30":
            return "hf_crt_CIsqrt(c, _c_orig);"
        if tgt == "L_0208FF3C":
            return "hf_crt_CIsin(c, _c_orig);"
        if tgt == "L_0208FF42":
            return "hf_crt_CIcos(c, _c_orig);"
        if tgt == "L_0208F8FA":
            return "hf_crt_CIacos(c, _c_orig);"
        if tgt == "L_0208F900":
            return "hf_crt_CIasin(c, _c_orig);"
        if tgt == "L_0208FF54":
            return "hf_crt_CIatan(c, _c_orig);"
        if tgt == "L_0208F506":
            return "hf_crt_CIfmod(c, _c_orig);"
        if tgt == "L_0208F500":
            return "hf_crt_floor(c, _c_orig, _gm);"
    elif mod_kind == "ntjobcode":
        if tgt == "L_1130D294":
            return "hf_crt_memcpy(c, _gm);"
        if tgt == "L_1130D34C":
            return "hf_crt_memset(c, _gm);"
    return None


def transform_body(
    fn_name: str,
    body: str,
    fast_set: set,
    fused_group_members: set,
    tu_inline_set: set,
    is_inline_helper: bool,
    mod_kind: str,
) -> str:
    # 1. Vectorize packed SSE before rewriting c->xmm[N]
    b = vectorize_sse(body)

    # 2. Rewrite TEB fs: accesses with balanced paren parser
    b = rewrite_fs_ops(b)

    # 3. Route x87 FPU state/helpers to _c_orig (keeps HotRegs scalarized for SROA)
    if "fpu_" in b or "fpush(" in b or "fpop(" in b or "fst(" in b or "fcompare(" in b:
        b = RE_FPU_SW.sub("_c_orig->fpu_sw", b)
        b = RE_FPU_CW.sub("_c_orig->fpu_cw", b)
        b = RE_FPU_TOP.sub("_c_orig->fpu_top", b)
        b = RE_FPUSH.sub("fpush(_c_orig,", b)
        b = RE_FPOP.sub("fpop(_c_orig)", b)
        b = RE_FST.sub("fst(_c_orig,", b)
        b = RE_FCOMPARE.sub("fcompare(_c_orig,", b)

    # 4. Scalarized XMM fields + by-value scalar loads (zero &c->xmmN address-taking!) + direct vector lane access
    if "c->xmm[" in b:
        b = RE_XMM_IDX.sub(r"c->xmm\1", b)
    if "sse_load_ss(" in b:
        b = RE_LOAD_SS.sub(r"\1 = hf_load_ss(\2);", b)
    if "sse_load_sd(" in b:
        b = RE_LOAD_SD.sub(r"\1 = hf_load_sd(\2);", b)
    if "c->xmm" in b:
        b = RE_VEC_LANE.sub(lambda m: f"{m.group(1)}.{LANE_TO_VEC[m.group(2)]}[", b)

    # 5. Restrict-qualified memory & stack helpers
    b = RE_MEM_OPS.sub(r"hf_\1(_gm, ", b)
    if "push32(" in b:
        b = RE_PUSH32.sub("hf_push32(c, _gm, ", b)
    if "pop32(" in b:
        b = RE_POP32.sub("hf_pop32(c, _gm)", b)
    if "push16(" in b:
        b = RE_PUSH16.sub("hf_push16(c, _gm, ", b)
    if "pop16(" in b:
        b = RE_POP16.sub("hf_pop16(c, _gm)", b)

    # 6. HotRegs arithmetic/flag/shift/compare helpers
    for old, new in (
        ("flags_sub(", "hf_sub("),
        ("flags_add(", "hf_add("),
        ("flags_logicz(", "hf_logicz("),
        ("flags_incs(", "hf_incs("),
        ("flags_decs(", "hf_decs("),
        ("flags_adc(", "hf_adc("),
        ("flags_sbb(", "hf_sbb("),
        ("op_shl(", "hf_shl("),
        ("op_shr(", "hf_shr("),
        ("op_sar(", "hf_sar("),
        ("op_rol(", "hf_rol("),
        ("op_ror(", "hf_ror("),
        ("op_bsf(", "hf_bsf("),
        ("op_bsr(", "hf_bsr("),
        ("do_sahf(", "hf_do_sahf("),
        ("sse_compare(", "hf_sse_compare("),
        ("fcompare_eflags(", "hf_fcompare_eflags("),
        ("sse_load_ss(", "hf_sse_load_ss("),
        ("sse_load_sd(", "hf_sse_load_sd("),
    ):
        if old in b:
            b = b.replace(old, new)

    # 7. Inline direct IAT memmove / ceil calls in EXE before general dispatch rewrite
    if mod_kind == "exe":
        if "0x0231D74C" in b:
            b = RE_DIRECT_IAT_MEMMOVE.sub(
                r"{ hf_push32(c, _gm, \1); hf_crt_memcpy(c, _gm); }",
                b,
            )
        if "0x0231D644" in b:
            b = RE_DIRECT_IAT_CEIL.sub(
                r"{ hf_push32(c, _gm, \1); hf_crt_ceil(c, _c_orig, _gm); }",
                b,
            )

    # 8. Per-line lowering of fused tail-jumps, true TCO _fast tail-jumps, non-escaping _fast calls,
    #    zero-copy _inl helpers, external calls, and indirect dispatch.
    crt_set = INLINE_CRT_NT if mod_kind == "ntjobcode" else INLINE_CRT_EXE
    out_lines = []
    for line in b.splitlines():
        has_push_call = "hf_push32(" in line

        # 8a. Intra-fused-group tail jump -> direct goto (zero call, zero stack, zero sync)
        if fused_group_members and not has_push_call and "(c);" in line and "return;" in line:
            def repl_fused_tail(m):
                tgt = m.group(1)
                if tgt in fused_group_members:
                    return f"goto {tgt}_ent;"
                return m.group(0)

            line = RE_TAIL_JUMP.sub(repl_fused_tail, line)

        # 8b. Non-fused intra-TU fast tail jump -> sync _loc -> *_c_p BEFORE call, pass _c_p,
        #     return immediately with ZERO post-call writeback (guaranteed Clang R_AARCH64_JUMP26 TCO!)
        if not is_inline_helper and not has_push_call and "(c);" in line and "return;" in line:
            def repl_fast_tail(m):
                tgt = m.group(1)
                if tgt in fast_set and tgt not in tu_inline_set and tgt not in crt_set:
                    return f"{{ *_c_p = _loc; {tgt}_fast(_c_p, _c_orig, _gm); {TAIL_RET_MARKER} }}"
                return m.group(0)

            line = RE_TAIL_JUMP.sub(repl_fast_tail, line)

        # 8c. Remaining direct L_XXXXXXXX(c); calls (normal calls, inline CRT, _inl leaves, external)
        if "(c);" in line:
            def repl_lcall(m):
                tgt = m.group(1)
                crt = _inline_crt_call(tgt, mod_kind)
                if crt is not None:
                    return crt
                if tgt in tu_inline_set:
                    return f"{tgt}_inl(c, _c_orig, _gm);"
                if tgt in fast_set:
                    assert not is_inline_helper, f"Inline helper {fn_name} cannot call non-inlined {tgt}"
                    # Pass _c_p (NEVER c = &_loc!) so _loc stays non-escaping for SROA + zero stack canary
                    return f"do {{ *_c_p = _loc; {tgt}_fast(_c_p, _c_orig, _gm); _loc = *_c_p; }} while (0);"
                assert not is_inline_helper, f"Inline helper {fn_name} cannot call external {tgt}"
                return f"do {{ HF_SYNC_OUT(_c_orig, c); {tgt}(_c_orig); HF_SYNC_IN(c, _c_orig); }} while (0);"

            line = RE_LCALL.sub(repl_lcall, line)

        # 8d. Indirect dispatch(c, expr);
        if "dispatch(" in line or "dispatch_jmp(" in line:
            assert not is_inline_helper, f"Inline helper {fn_name} cannot dispatch"

            def repl_disp(m):
                kind = m.group(1)
                expr = m.group(2)
                return (
                    f"do {{ uint32_t _ha = ({expr}); "
                    f"HF_SYNC_OUT(_c_orig, c); {kind}(_c_orig, _ha); HF_SYNC_IN(c, _c_orig); }} while (0);"
                )

            line = RE_DISP.sub(repl_disp, line)

        # 8e. Editor traps (if any)
        if "dmc_editor_trap(" in line:
            assert not is_inline_helper, f"Inline helper {fn_name} cannot trap"
            line = RE_TRAP.sub(
                r"do { HF_SYNC_OUT(_c_orig, c); dmc_editor_trap(_c_orig, \1); HF_SYNC_IN(c, _c_orig); } while (0);",
                line,
            )

        out_lines.append(line)

    return "\n".join(out_lines)


def is_trivial_thunk_or_trap(inner: str) -> bool:
    lines = [ln.strip() for ln in inner.splitlines() if ln.strip()]
    if len(lines) == 1:
        ln = lines[0]
        if "dispatch_jmp(" in ln or "dmc_editor_trap(" in ln:
            return True
    return False


def process_tu(rel_in: str, rel_out_dir: str, mod_kind: str):
    in_path = os.path.join(REPO_ROOT, rel_in)
    out_dir = os.path.join(REPO_ROOT, rel_out_dir)
    stem = os.path.splitext(os.path.basename(rel_in))[0]
    out_path = os.path.join(out_dir, f"{stem}_fast.c")
    crt_set = INLINE_CRT_NT if mod_kind == "ntjobcode" else INLINE_CRT_EXE

    txt = open(in_path, "r", encoding="utf-8").read()
    fn_re = re.compile(r"(^void (L_[0-9A-F]{8})\(CPU \*c\)\n\{.*?\n\}\n)", re.M | re.S)
    matches = list(fn_re.finditer(txt))

    fn_body = {}
    fn_full = {}
    fn_lines = {}
    direct_calls = {}
    tail_adj_all = {}
    fast_set = set()
    skipped_large = 0
    skipped_special = 0
    skipped_thunk = 0

    for m in matches:
        fn_name = m.group(2)
        full_fn = m.group(1)
        body_start = full_fn.index("{\n") + 2
        body_end = full_fn.rindex("\n}\n")
        inner = full_fn[body_start:body_end]
        nlines = full_fn.count("\n")

        fn_body[fn_name] = inner
        fn_full[fn_name] = full_fn
        fn_lines[fn_name] = nlines
        direct_calls[fn_name] = set(RE_LCALL.findall(inner))

        tgts = set()
        for ln in inner.splitlines():
            if "push32(" in ln:
                continue
            if "(c);" in ln and "return;" in ln:
                for tm in RE_TAIL_JUMP.finditer(ln):
                    tgts.add(tm.group(1))
        if tgts:
            tail_adj_all[fn_name] = tgts

        if nlines > MAX_FAST_LINES:
            skipped_large += 1
            continue
        if any(tok in full_fn for tok in DISQUALIFY_TOKENS):
            skipped_special += 1
            continue
        if is_trivial_thunk_or_trap(inner):
            skipped_thunk += 1
            continue
        fast_set.add(fn_name)

    # Strict tail-jump closure (fixed point): no fast function may tail-jump outside fast_set
    # (other than leaf inline CRT thunks). Guarantees zero cross-TU or mixed fast/non-fast TCO cycles!
    skipped_tail_closure = 0
    changed = True
    while changed:
        changed = False
        for fn in list(fast_set):
            for t in tail_adj_all.get(fn, ()):
                if t in crt_set:
                    continue
                if t not in fast_set:
                    fast_set.remove(fn)
                    skipped_tail_closure += 1
                    changed = True
                    break

    # Build intra-TU tail-jump adjacency & caller map over fast_set
    tail_adj = {}
    tail_rev = {}
    tu_callers = {fn: set() for fn in fast_set}
    for fn in fast_set:
        for t in direct_calls[fn]:
            if t in tu_callers:
                tu_callers[t].add(fn)
        tgts = {t for t in tail_adj_all.get(fn, ()) if t in fast_set}
        if tgts:
            tail_adj[fn] = tgts
            for t in tgts:
                tail_rev.setdefault(t, set()).add(fn)

    # Tarjan SCC split-loop fusion (all pure-fast intra-TU tail-jump loops -> flat goto loops)
    sccs = tarjan_scc(sorted(fast_set), tail_adj)
    fn_labels = {fn: set(RE_LABEL_DEF.findall(fn_body[fn])) for fn in fast_set}
    groups = []
    group_labels = []
    fn_to_group = {}
    for comp in sccs:
        if len(comp) >= 2 or (len(comp) == 1 and comp[0] in tail_adj.get(comp[0], ())):
            total_lines = sum(fn_lines[x] for x in comp)
            if total_lines > MAX_FUSED_GROUP_LINES:
                continue
            seen = set()
            dup = False
            for x in comp:
                if fn_labels[x] & seen:
                    dup = True
                    break
                seen |= fn_labels[x]
            if dup:
                continue
            gi = len(groups)
            g_set = set(comp)
            groups.append(g_set)
            group_labels.append(seen)
            for x in comp:
                fn_to_group[x] = gi

    # Greedily pull immediate entry predecessors & private exit successors into each fused group
    # (verifying label uniqueness BEFORE adding so the core SCC is never invalidated!)
    for gi, g_set in enumerate(groups):
        seen_lbls = group_labels[gi]
        changed_g = True
        while changed_g:
            changed_g = False
            g_lines = sum(fn_lines[x] for x in g_set)
            min_va = min(int(x[2:], 16) for x in g_set)
            max_va = max(int(x[2:], 16) for x in g_set)

            preds = set()
            for x in g_set:
                preds |= tail_rev.get(x, set())
            for p in sorted(preds - g_set):
                if p in fn_to_group:
                    continue
                p_va = int(p[2:], 16)
                if abs(p_va - min_va) > 0x1000 and abs(p_va - max_va) > 0x1000:
                    continue
                if fn_labels[p] & seen_lbls:
                    continue
                if g_lines + fn_lines[p] <= MAX_FUSED_GROUP_LINES:
                    g_set.add(p)
                    fn_to_group[p] = gi
                    seen_lbls |= fn_labels[p]
                    g_lines += fn_lines[p]
                    changed_g = True

            succs = set()
            for x in g_set:
                succs |= tail_adj.get(x, set())
            for q in sorted(succs - g_set):
                if q in fn_to_group:
                    continue
                if not (tu_callers[q] <= g_set):
                    continue
                if fn_labels[q] & seen_lbls:
                    continue
                if g_lines + fn_lines[q] <= MAX_FUSED_GROUP_LINES:
                    g_set.add(q)
                    fn_to_group[q] = gi
                    seen_lbls |= fn_labels[q]
                    g_lines += fn_lines[q]
                    changed_g = True

    fused_groups_info = {}
    member_to_head = {}
    for g_set in groups:
        ordered = sorted(g_set, key=lambda x: int(x[2:], 16))
        head = ordered[0]
        fused_groups_info[head] = ordered
        for x in ordered:
            member_to_head[x] = head

    # Build acyclic zero-copy HF_ALWAYS_INLINE leaf/depth-1 helper set (ZERO non-inlined calls!)
    has_ind_or_ext = {}
    for fn in fast_set:
        body = fn_body[fn]
        ext = ("dispatch(" in body) or ("dispatch_jmp(" in body) or ("dmc_editor_trap(" in body)
        if not ext:
            for t in direct_calls[fn]:
                if t not in fast_set and t not in crt_set:
                    ext = True
                    break
        has_ind_or_ext[fn] = ext

    tu_inline_set = set()
    # Pass A: leaf functions calling ONLY inline CRT thunks
    for fn in fast_set:
        if fn in member_to_head or fn_lines[fn] > MAX_INLINE_LINES or has_ind_or_ext[fn]:
            continue
        if all(t in crt_set for t in direct_calls[fn]):
            tu_inline_set.add(fn)
    # Pass B: depth-1 wrappers calling ONLY inline CRT thunks or Pass-A helpers (guaranteed acyclic)
    depth1_add = set()
    for fn in fast_set:
        if fn in tu_inline_set or fn in member_to_head or fn_lines[fn] > MAX_INLINE_LINES or has_ind_or_ext[fn]:
            continue
        if all((t in crt_set or t in tu_inline_set) for t in direct_calls[fn]):
            depth1_add.add(fn)
    tu_inline_set |= depth1_add

    out_parts = []
    first_start = matches[0].start() if matches else len(txt)
    header = txt[:first_start]
    assert '#include "../cpu32.h"' in header, f"Missing cpu32.h include in {rel_in}"
    header = header.replace('#include "../cpu32.h"', '#include "../../cpu32_hot_fast.h"', 1)
    header = header.replace('#include "../eh32.h"', '#include "../../eh32.h"')

    if fast_set:
        fdecl = ["/* BEGIN HOT_FAST_DECLS */"]
        for fn in sorted(fast_set):
            fdecl.append(
                f"static void {fn}_fast(HotRegs * restrict _c_p, CPU * restrict _c_orig, uint8_t * const restrict _gm);"
            )
        for fn in sorted(tu_inline_set):
            fdecl.append(
                f"HF_ALWAYS_INLINE void {fn}_inl(HotRegs * restrict c, CPU * restrict _c_orig, uint8_t * const restrict _gm);"
            )
        for head in sorted(fused_groups_info):
            fdecl.append(
                f"static void {head}_fused(HotRegs * restrict _c_p, CPU * restrict _c_orig, uint8_t * const restrict _gm, int _entry);"
            )
        fdecl.append("/* END HOT_FAST_DECLS */\n\n")
        header = header + "\n".join(fdecl)

    out_parts.append(header)
    last_end = first_start

    # Emit zero-copy HF_ALWAYS_INLINE helpers right after header so Clang always sees bodies before uses
    if tu_inline_set:
        inl_defs = []
        for fn in sorted(tu_inline_set):
            fi = transform_body(
                fn,
                fn_body[fn],
                fast_set=fast_set,
                fused_group_members=set(),
                tu_inline_set=tu_inline_set,
                is_inline_helper=True,
                mod_kind=mod_kind,
            )
            inl_defs.append(
                f"HF_ALWAYS_INLINE void {fn}_inl(HotRegs * restrict c, CPU * restrict _c_orig, uint8_t * const restrict _gm)\n"
                f"{{\n"
                f"    (void)_c_orig; (void)_gm;\n"
                f"{fi}\n"
                f"}}\n"
            )
        out_parts.append("/* BEGIN HOT_INLINE_HELPERS */\n" + "".join(inl_defs) + "/* END HOT_INLINE_HELPERS */\n\n")

    # Emit fused split-loop groups
    if fused_groups_info:
        fused_defs = []
        for head in sorted(fused_groups_info):
            members = fused_groups_info[head]
            g_set = set(members)
            prologue = [
                f"static void {head}_fused(HotRegs * restrict _c_p, CPU * restrict _c_orig, uint8_t * const restrict _gm, int _entry)",
                "{",
                "    HotRegs _loc = *_c_p;",
                "    HotRegs * restrict c = &_loc;",
                "    (void)_c_orig; (void)_gm;",
                "    switch (_entry) {",
            ]
            for idx, mem in enumerate(members):
                prologue.append(f"        case {idx}: goto {mem}_ent;")
            prologue.append(f"        default: goto {members[0]}_ent;")
            prologue.append("    }")

            chunks = []
            for mem in members:
                fi = transform_body(
                    mem,
                    fn_body[mem],
                    fast_set=fast_set,
                    fused_group_members=g_set,
                    tu_inline_set=tu_inline_set,
                    is_inline_helper=False,
                    mod_kind=mod_kind,
                )
                fi = RE_RETURN.sub("{ *_c_p = _loc; return; }", fi)
                fi = fi.replace(TAIL_RET_MARKER, "return;")
                chunks.append(f"{mem}_ent:\n{fi}\n    {{ *_c_p = _loc; return; }}")
            fused_defs.append("\n".join(prologue) + "\n" + "\n".join(chunks) + "\n}\n")
        out_parts.append("/* BEGIN HOT_FUSED_LOOPS */\n" + "".join(fused_defs) + "/* END HOT_FUSED_LOOPS */\n\n")

    transformed = 0
    for m in matches:
        if m.start() > last_end:
            out_parts.append(txt[last_end:m.start()])
        fn_name = m.group(2)
        full_fn = m.group(1)
        if fn_name in fast_set:
            pub_wrap = (
                f"void {fn_name}(CPU * restrict _c_orig)\n"
                f"{{\n"
                f"    HotRegs _r;\n"
                f"    hot_load_fast(&_r, _c_orig);\n"
                f"    {fn_name}_fast(&_r, _c_orig, g_guest_mem);\n"
                f"    hot_store_fast(_c_orig, &_r);\n"
                f"}}\n"
            )
            if fn_name in member_to_head:
                head = member_to_head[fn_name]
                idx = fused_groups_info[head].index(fn_name)
                emitted = (
                    f"static void {fn_name}_fast(HotRegs * restrict _c_p, CPU * restrict _c_orig, uint8_t * const restrict _gm)\n"
                    f"{{\n"
                    f"    {head}_fused(_c_p, _c_orig, _gm, {idx});\n"
                    f"}}\n"
                    + pub_wrap
                )
            elif fn_name in tu_inline_set:
                emitted = (
                    f"static void {fn_name}_fast(HotRegs * restrict _c_p, CPU * restrict _c_orig, uint8_t * const restrict _gm)\n"
                    f"{{\n"
                    f"    HotRegs _loc = *_c_p;\n"
                    f"    {fn_name}_inl(&_loc, _c_orig, _gm);\n"
                    f"    *_c_p = _loc;\n"
                    f"}}\n"
                    + pub_wrap
                )
            else:
                fast_inner = transform_body(
                    fn_name,
                    fn_body[fn_name],
                    fast_set=fast_set,
                    fused_group_members=set(),
                    tu_inline_set=tu_inline_set,
                    is_inline_helper=False,
                    mod_kind=mod_kind,
                )
                fast_inner = RE_RETURN.sub("{ *_c_p = _loc; return; }", fast_inner)
                fast_inner = fast_inner.replace(TAIL_RET_MARKER, "return;")
                emitted = (
                    f"static void {fn_name}_fast(HotRegs * restrict _c_p, CPU * restrict _c_orig, uint8_t * const restrict _gm)\n"
                    f"{{\n"
                    f"    HotRegs _loc = *_c_p;\n"
                    f"    HotRegs * restrict c = &_loc;\n"
                    f"    (void)_c_orig; (void)_gm;\n"
                    f"{fast_inner}\n"
                    f"    *_c_p = _loc;\n"
                    f"}}\n"
                    + pub_wrap
                )
            out_parts.append(emitted)
            transformed += 1
        else:
            out_parts.append(full_fn)
        last_end = m.end()

    if last_end < len(txt):
        out_parts.append(txt[last_end:])

    final_src = "".join(out_parts)
    # Self-verify zero escaping &_loc calls, zero leftover markers, and zero broken fast tail-jumps
    assert "_fast(c," not in final_src, f"BUG: escaping &_loc call in {out_path}"
    assert TAIL_RET_MARKER not in final_src, f"BUG: unexpanded tail marker in {out_path}"
    assert "_fast(_c_p, _c_orig, _gm); _loc = *_c_p; } while (0); { *_c_p = _loc; return; }" not in final_src, (
        f"BUG: non-TCO fast tail-jump emitted in {out_path}"
    )

    os.makedirs(out_dir, exist_ok=True)
    with open(out_path, "w", encoding="utf-8", newline="\n") as f:
        f.write(final_src)

    return (
        transformed,
        len(fused_groups_info),
        len(member_to_head),
        len(tu_inline_set),
        skipped_large,
        skipped_special,
        skipped_thunk,
        skipped_tail_closure,
        out_path,
    )


def _extract_fn(txt: str, fn_name: str, is_fast: bool) -> str:
    if is_fast:
        # Extract both the static L_XXXXXXXX_fast(...) definition and void L_XXXXXXXX(...) wrapper
        pat = re.compile(
            rf"(^static void {fn_name}_fast\([^\n;]+\)\n\{{.*?\n\}}\nvoid {fn_name}\(CPU \* restrict _c_orig\)\n\{{.*?\n\}}\n)",
            re.M | re.S,
        )
    else:
        pat = re.compile(rf"(^void {fn_name}\(CPU \*c\)\n\{{.*?\n\}}\n)", re.M | re.S)
    m = pat.search(txt)
    if not m:
        raise RuntimeError(f"Could not extract {fn_name} (is_fast={is_fast})")
    return m.group(1)


def _extract_fast_helpers(txt: str, fn_names) -> str:
    """Extract any HF_ALWAYS_INLINE *_inl and static *_fused definitions referenced by fn_names."""
    wanted = set(fn_names)
    bodies = [_extract_fn(txt, fn, True) for fn in fn_names]
    blob = "".join(bodies)
    # Find all *_fused and *_inl references (transitively for depth-1 _inl -> _inl)
    fused_refs = sorted(set(re.findall(r"\b(L_[0-9A-F]{8}_fused)\(", blob)))
    fused_defs = []
    for fsym in fused_refs:
        m = re.search(rf"(^static void {fsym}\([^\n;]+\)\n\{{.*?\n\}}\n)", txt, re.M | re.S)
        if not m:
            raise RuntimeError(f"Could not extract {fsym}")
        fused_defs.append(m.group(1))
        blob += m.group(1)
    inl_seen = set()
    inl_defs = []
    queue = sorted(set(re.findall(r"\b(L_[0-9A-F]{8}_inl)\(", blob)))
    while queue:
        isym = queue.pop(0)
        if isym in inl_seen:
            continue
        inl_seen.add(isym)
        m = re.search(rf"(^HF_ALWAYS_INLINE void {isym}\([^\n;]+\)\n\{{.*?\n\}}\n)", txt, re.M | re.S)
        if not m:
            raise RuntimeError(f"Could not extract {isym}")
        inl_defs.append(m.group(1))
        for sub in re.findall(r"\b(L_[0-9A-F]{8}_inl)\(", m.group(1)):
            if sub not in inl_seen:
                queue.append(sub)
    # Emit forward decls for _inl and _fused, then _inl defs, then _fused defs, then _fast + wrappers
    out = []
    for isym in sorted(inl_seen):
        out.append(f"HF_ALWAYS_INLINE void {isym}(HotRegs * restrict c, CPU * restrict _c_orig, uint8_t * const restrict _gm);\n")
    for fsym in fused_refs:
        out.append(f"static void {fsym}(HotRegs * restrict _c_p, CPU * restrict _c_orig, uint8_t * const restrict _gm, int _entry);\n")
    out.extend(inl_defs)
    out.extend(fused_defs)
    out.extend(bodies)
    _ = wanted
    return "".join(out)


def run_ab_test() -> int:
    """Extract verbatim pristine & _fast benchmark functions into a temporary build dir,
    compile with MinGW64 GCC (matching CMakeLists.txt flags: -O2/-Os vs -O3 -ffp-contract=fast),
    link against tools/test_hot_fast_host.c, and run the A/B parity & speedup gate."""
    import shutil
    import subprocess
    import tempfile

    gcc = r"D:\AndroidTools\mingw64\bin\gcc.exe"
    if not os.path.exists(gcc):
        gcc = shutil.which("gcc") or "gcc"
    env = os.environ.copy()
    mingw_bin = r"D:\AndroidTools\mingw64\bin"
    if os.path.isdir(mingw_bin):
        env["PATH"] = mingw_bin + os.pathsep + env.get("PATH", "")

    nt_orig_txt = open(os.path.join(REPO_ROOT, "recomp/ntjobcode/recomp_ntjobcode_0000.c"), encoding="utf-8").read()
    nt_fast_txt = open(os.path.join(REPO_ROOT, "recomp/ntjobcode/fast/recomp_ntjobcode_0000_fast.c"), encoding="utf-8").read()
    e00_orig_txt = open(os.path.join(REPO_ROOT, "recomp/exe/recomp_exe_0000.c"), encoding="utf-8").read()
    e00_fast_txt = open(os.path.join(REPO_ROOT, "recomp/exe/hot_fast/recomp_exe_0000_fast.c"), encoding="utf-8").read()
    e07_orig_txt = open(os.path.join(REPO_ROOT, "recomp/exe/recomp_exe_0007.c"), encoding="utf-8").read()
    e07_fast_txt = open(os.path.join(REPO_ROOT, "recomp/exe/hot_fast/recomp_exe_0007_fast.c"), encoding="utf-8").read()
    e22_orig_txt = open(os.path.join(REPO_ROOT, "recomp/exe/recomp_exe_0022.c"), encoding="utf-8").read()
    e22_fast_txt = open(os.path.join(REPO_ROOT, "recomp/exe/hot_fast/recomp_exe_0022_fast.c"), encoding="utf-8").read()
    e36_orig_txt = open(os.path.join(REPO_ROOT, "recomp/exe/recomp_exe_0036.c"), encoding="utf-8").read()
    e36_fast_txt = open(os.path.join(REPO_ROOT, "recomp/exe/hot_fast/recomp_exe_0036_fast.c"), encoding="utf-8").read()
    e52_orig_txt = open(os.path.join(REPO_ROOT, "recomp/exe/recomp_exe_0052.c"), encoding="utf-8").read()

    recomp_dir = os.path.join(REPO_ROOT, "recomp")
    tmp_dir = tempfile.mkdtemp(prefix="dmc_hot_fast_ab_")
    try:
        # 1. Pristine NTJobCode functions (-O2, exact CMakeLists.txt flags)
        nt_orig_src = os.path.join(tmp_dir, "ab_nt_orig.c")
        with open(nt_orig_src, "w", encoding="utf-8", newline="\n") as f:
            f.write('#include "cpu32.h"\n')
            f.write("#define L_11303400 orig_L_11303400\n")
            f.write("#define L_11303F70 orig_L_11303F70\n")
            f.write("#define L_1130D294 orig_L_1130D294\n")
            f.write("#define L_11308590 orig_L_11308590\n")
            f.write("void L_11303F70(CPU *c);\nvoid L_1130D294(CPU *c);\n")
            f.write(_extract_fn(nt_orig_txt, "L_1130D294", False))
            f.write(_extract_fn(nt_orig_txt, "L_11303F70", False))
            f.write(_extract_fn(nt_orig_txt, "L_11303400", False))
            f.write(_extract_fn(nt_orig_txt, "L_11308590", False))

        # 2. Fast NTJobCode functions (-O3 -ffp-contract=fast -fno-math-errno)
        nt_fast_src = os.path.join(tmp_dir, "ab_nt_fast.c")
        with open(nt_fast_src, "w", encoding="utf-8", newline="\n") as f:
            f.write('#include "cpu32_hot_fast.h"\n')
            f.write("#define L_11303400 fast_L_11303400\n")
            f.write("#define L_11303F70 fast_L_11303F70\n")
            f.write("#define L_11308590 fast_L_11308590\n")
            f.write("static void L_11303F70_fast(HotRegs * restrict _c_p, CPU * restrict _c_orig, uint8_t * const restrict _gm);\n")
            f.write(_extract_fast_helpers(nt_fast_txt, ["L_11303F70", "L_11303400", "L_11308590"]))

        # Closure of L_00402380 (NTAnim evaluator + L_00406160 keyframe quantizer + L_00406F30/L_004074E3 + L_004076F0)
        anim_fns = [
            "L_00402380", "L_004020D0", "L_004021F0", "L_00402281", "L_00402331",
            "L_00405360", "L_00405710", "L_00405AF0", "L_00405BB0", "L_00405C20",
            "L_00405C90", "L_00405DF0", "L_00405E60", "L_00405E63", "L_00405EF9",
            "L_00406160", "L_00406F30", "L_00407190", "L_004072E0", "L_004074E3",
            "L_004076D8", "L_004076F0",
        ]
        # Closure of L_005470F0 (TArray<WORD> operator<< split-loop regression test from GitHub issue)
        tarr_fns = [
            "L_005470F0", "L_00547167", "L_00547180", "L_00547198",
            "L_005471A4", "L_005471B2", "L_00547251",
        ]

        # 3. Pristine UE3 EXE functions (-Os, exact CMakeLists.txt flags)
        exe_orig_src = os.path.join(tmp_dir, "ab_exe_orig.c")
        with open(exe_orig_src, "w", encoding="utf-8", newline="\n") as f:
            f.write('#include "cpu32.h"\n')
            f.write("void L_0208F58C(CPU *c);\nvoid L_004A43A0(CPU *c);\nvoid L_004A4BA0(CPU *c);\n")
            f.write("void L_0043C4E0(CPU *c);\nvoid L_00408DF0(CPU *c);\n")
            f.write("void L_00408610(CPU *c);\nvoid L_00D05ED0(CPU *c);\n")
            f.write("#define L_00766BA0 orig_L_00766BA0\n")
            f.write("#define L_00A30850 orig_L_00A30850\n")
            for fn in anim_fns + tarr_fns:
                f.write(f"#define {fn} orig_{fn}\n")
            for fn in anim_fns + tarr_fns:
                f.write(f"void {fn}(CPU *c);\n")
            f.write(_extract_fn(e00_orig_txt, "L_00408610", False))
            f.write(_extract_fn(e52_orig_txt, "L_00D05ED0", False))
            f.write(_extract_fn(e22_orig_txt, "L_00766BA0", False))
            for fn in anim_fns:
                f.write(_extract_fn(e00_orig_txt, fn, False))
            for fn in tarr_fns:
                f.write(_extract_fn(e07_orig_txt, fn, False))
            f.write(_extract_fn(e36_orig_txt, "L_00A30850", False))

        # 4. Fast UE3 EXE functions (-O3 -ffp-contract=fast -fno-math-errno)
        exe_fast_src = os.path.join(tmp_dir, "ab_exe_fast.c")
        with open(exe_fast_src, "w", encoding="utf-8", newline="\n") as f:
            f.write('#include "cpu32_hot_fast.h"\n')
            f.write("void L_004A43A0(CPU *c);\nvoid L_004A4BA0(CPU *c);\n")
            f.write("void L_0043C4E0(CPU *c);\nvoid L_00408610(CPU *c);\nvoid L_00D05ED0(CPU *c);\n")
            f.write("#define L_00766BA0 fast_L_00766BA0\n")
            f.write("#define L_00A30850 fast_L_00A30850\n")
            for fn in anim_fns + tarr_fns:
                f.write(f"#define {fn} fast_{fn}\n")
            for fn in anim_fns + tarr_fns:
                f.write(f"static void {fn}_fast(HotRegs * restrict _c_p, CPU * restrict _c_orig, uint8_t * const restrict _gm);\n")
            f.write(_extract_fast_helpers(e22_fast_txt, ["L_00766BA0"]))
            f.write(_extract_fast_helpers(e00_fast_txt, anim_fns))
            f.write(_extract_fast_helpers(e07_fast_txt, tarr_fns))
            f.write(_extract_fast_helpers(e36_fast_txt, ["L_00A30850"]))

        common_w = ["-std=c11", f"-I{recomp_dir}", "-Wno-unused-label", "-Wno-unused-variable",
                    "-Wno-unused-parameter", "-Wno-unused-function"]
        objs = []
        for src, opt, name in [
            (nt_orig_src, ["-O2"], "ab_nt_orig.o"),
            (nt_fast_src, ["-O3", "-ffp-contract=fast", "-fno-math-errno"], "ab_nt_fast.o"),
            (exe_orig_src, ["-Os"], "ab_exe_orig.o"),
            (exe_fast_src, ["-O3", "-ffp-contract=fast", "-fno-math-errno"], "ab_exe_fast.o"),
        ]:
            obj = os.path.join(tmp_dir, name)
            cmd = [gcc] + opt + common_w + ["-c", src, "-o", obj]
            r = subprocess.run(cmd, env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
            if r.returncode != 0:
                sys.stderr.write(f"Compile failed for {name}:\n{r.stderr}\n")
                return 1
            objs.append(obj)

        exe_out = os.path.join(tmp_dir, "test_hot_fast_host.exe")
        harness = os.path.join(REPO_ROOT, "tools", "test_hot_fast_host.c")
        link_cmd = [gcc, "-std=c11", "-O2", "-Wall", "-Wextra", f"-I{recomp_dir}", harness] + objs + ["-lm", "-o", exe_out]
        r = subprocess.run(link_cmd, env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        if r.returncode != 0:
            sys.stderr.write(f"Link failed:\n{r.stderr}\n")
            return 1
        if r.stderr.strip():
            sys.stderr.write(r.stderr)

        run_r = subprocess.run([exe_out], cwd=REPO_ROOT, env=env)
        return run_r.returncode
    finally:
        shutil.rmtree(tmp_dir, ignore_errors=True)


def main():
    if "--run-ab-test" in sys.argv[1:]:
        return run_ab_test()
    only = set(sys.argv[1:]) if len(sys.argv) > 1 else None
    total_xform = 0
    total_fgrps = 0
    total_ffns = 0
    total_inl = 0
    total_large = 0
    total_spec = 0
    total_thunk = 0
    total_tclose = 0
    ran = 0
    for rel_in, rel_out_dir, mod_kind in TARGET_SPECS:
        if only and mod_kind not in only and os.path.basename(rel_in) not in only:
            continue
        xf, fg, ff, inl, sl, ss, st, stc, outp = process_tu(rel_in, rel_out_dir, mod_kind)
        total_xform += xf
        total_fgrps += fg
        total_ffns += ff
        total_inl += inl
        total_large += sl
        total_spec += ss
        total_thunk += st
        total_tclose += stc
        ran += 1
        print(
            f"[hot_fast] {os.path.basename(outp):34s}: "
            f"opt={xf:4d}, fused={ff:3d}({fg:2d}g), inl={inl:3d}, "
            f"skip(lg={sl:2d},sp={ss:2d},th={st:2d},tc={stc:2d})",
            flush=True,
        )
    print(
        f"[hot_fast] TOTAL ({ran} TUs): {total_xform:,} funcs optimized "
        f"(fused={total_ffns} in {total_fgrps} groups, always_inline={total_inl}, "
        f"skip_large={total_large}, skip_special={total_spec}, skip_thunk={total_thunk}, "
        f"skip_tail_closure={total_tclose})"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
