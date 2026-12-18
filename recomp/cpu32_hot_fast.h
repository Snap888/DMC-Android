/*
 * recomp/cpu32_hot_fast.h — Fast Registerized + Native 128-Bit NEON Runtime
 * for Hot Lifted TUs (NTJobCode.dll + Hot UE3 RenderingThread/GameThread/Skinning/Math TUs).
 *
 * Included ONLY by generated *_fast.c TUs under recomp/ntjobcode/fast/ and
 * recomp/exe/hot_fast/, leaving recomp/cpu32.h, recomp/eh32.h, and all pristine
 * lifted TUs 100% untouched.
 *
 * Key optimizations over generic CPU *c / -Os codegen:
 *   1. Restrict-qualified scalarized register file (`HotRegs * restrict c`) +
 *      `uint8_t * const restrict _gm = g_guest_mem`, copied into a local `HotRegs _loc`
 *      so LLVM/GCC SROA promotes all GPRs, EFLAGS, and XMM0..XMM7 into hardware
 *      registers and dead-code-eliminates >90% of unused x86 flag computations.
 *   2. Native 128-bit AArch64 NEON vector lowering for packed SSE1/SSE2 ops:
 *      addps/subps/mulps/divps, addpd/subpd/mulpd/divpd, NaN-exact minps/maxps,
 *      sqrtps/rcpps/rsqrtps, xorps/andps/orps/andnps/pxor/pand/por/pandn,
 *      shufps/pshufd/unpcklps/unpckhps, cmp{eq,lt,le,unord,neq,nlt,nle,ord}ps,
 *      cvtdq2ps/cvttps2dq/cvtps2dq (exact x86 0x80000000 overflow/NaN semantics),
 *      cvtps2pd/cvtpd2ps (single NEON fcvtl/fcvtn), paddd/psubd, punpckl/h{bw,wd},
 *      packssdw/packuswb/packsswb, movmskps, and 64-bit movq loads.
 *   3. Zero-spill intra-TU `L_YYYYYYYY_fast(c, _c_orig, _gm)` calls + inlining of
 *      small non-recursive leaf helpers (<= 85 lines).
 *   4. Inline stateless CRT memory/math/stack helpers (`memcpy`, `memmove`, `memset`,
 *      `__security_check_cookie`, `_alloca_probe_16`, `_chkstk`, `_CIpow`, `_CIsqrt`,
 *      `_CIsin`, `_CIcos`, `_CIacos`, `_CIasin`, `_CIatan`, `_CIfmod`, `floor`, `ceil`)
 *      eliminating cross-TU dispatch + register spills in tight render/job loops.
 *   5. Safety invariants: Functions using `atomic_*`, `__atomic_*`, `setjmp`,
 *      `dmc_eh_*`, `do_cpuid`, `do_rdtsc`, MMX `c->mm[`, or `RECOMP_TODO` are NEVER
 *      transformed and remain untouched `void L_XXXXXXXX(CPU *c)`.
 */
#ifndef DMC_RECOMP_CPU32_HOT_FAST_H
#define DMC_RECOMP_CPU32_HOT_FAST_H

#include "cpu32.h"

#if defined(__aarch64__)
#include <arm_neon.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

#if defined(__GNUC__) || defined(__clang__)
#define HF_ALWAYS_INLINE static inline __attribute__((always_inline))
#else
#define HF_ALWAYS_INLINE static inline
#endif

typedef float    hf_v4f32 __attribute__((vector_size(16)));
typedef uint32_t hf_v4u32 __attribute__((vector_size(16)));
typedef int32_t  hf_v4i32 __attribute__((vector_size(16)));
typedef double   hf_v2f64 __attribute__((vector_size(16)));
typedef uint64_t hf_v2u64 __attribute__((vector_size(16)));
typedef uint16_t hf_v8u16 __attribute__((vector_size(16)));
typedef int16_t  hf_v8i16 __attribute__((vector_size(16)));
typedef uint8_t  hf_v16u8 __attribute__((vector_size(16)));
typedef int8_t   hf_v16i8 __attribute__((vector_size(16)));

typedef union {
    hf_v4f32 v4f;
    hf_v4u32 v4u;
    hf_v4i32 v4i;
    hf_v2f64 v2f;
    hf_v2u64 v2u;
    hf_v8u16 v8u;
    hf_v8i16 v8i;
    hf_v16u8 v16u;
    hf_v16i8 v16i;
    float    f32[4];
    double   f64[2];
    uint32_t u32[4];
    uint64_t u64[2];
    int32_t  i32[4];
    int64_t  i64[2];
    uint16_t u16[8];
    int16_t  i16[8];
    uint8_t  u8[16];
    int8_t   i8[16];
} HFXMM;

/* Hot scalarized register state (NO dynamic-indexed arrays so SROA always succeeds) */
typedef struct {
    uint32_t eax, ecx, edx, ebx, esp, ebp, esi, edi;
    uint32_t cf, zf, sf, of, pf, af, df;
    HFXMM xmm0, xmm1, xmm2, xmm3, xmm4, xmm5, xmm6, xmm7;
} HotRegs;

HF_ALWAYS_INLINE HFXMM hfxmm_from_xmm(const XMM * restrict src) {
    HFXMM x;
    memcpy(&x.v4f, src, 16);
    return x;
}
HF_ALWAYS_INLINE void hfxmm_to_xmm(XMM * restrict dst, HFXMM x) {
    memcpy(dst, &x.v4f, 16);
}

HF_ALWAYS_INLINE void hot_load_fast(HotRegs * restrict dst, const CPU * restrict src) {
    dst->eax = src->eax; dst->ecx = src->ecx; dst->edx = src->edx; dst->ebx = src->ebx;
    dst->esp = src->esp; dst->ebp = src->ebp; dst->esi = src->esi; dst->edi = src->edi;
    dst->cf  = src->cf;  dst->zf  = src->zf;  dst->sf  = src->sf;  dst->of  = src->of;
    dst->pf  = src->pf;  dst->af  = src->af;  dst->df  = src->df;
    dst->xmm0 = hfxmm_from_xmm(&src->xmm[0]);
    dst->xmm1 = hfxmm_from_xmm(&src->xmm[1]);
    dst->xmm2 = hfxmm_from_xmm(&src->xmm[2]);
    dst->xmm3 = hfxmm_from_xmm(&src->xmm[3]);
    dst->xmm4 = hfxmm_from_xmm(&src->xmm[4]);
    dst->xmm5 = hfxmm_from_xmm(&src->xmm[5]);
    dst->xmm6 = hfxmm_from_xmm(&src->xmm[6]);
    dst->xmm7 = hfxmm_from_xmm(&src->xmm[7]);
}

HF_ALWAYS_INLINE void hot_store_fast(CPU * restrict dst, const HotRegs * restrict src) {
    dst->eax = src->eax; dst->ecx = src->ecx; dst->edx = src->edx; dst->ebx = src->ebx;
    dst->esp = src->esp; dst->ebp = src->ebp; dst->esi = src->esi; dst->edi = src->edi;
    dst->cf  = src->cf;  dst->zf  = src->zf;  dst->sf  = src->sf;  dst->of  = src->of;
    dst->pf  = src->pf;  dst->af  = src->af;  dst->df  = src->df;
    hfxmm_to_xmm(&dst->xmm[0], src->xmm0);
    hfxmm_to_xmm(&dst->xmm[1], src->xmm1);
    hfxmm_to_xmm(&dst->xmm[2], src->xmm2);
    hfxmm_to_xmm(&dst->xmm[3], src->xmm3);
    hfxmm_to_xmm(&dst->xmm[4], src->xmm4);
    hfxmm_to_xmm(&dst->xmm[5], src->xmm5);
    hfxmm_to_xmm(&dst->xmm[6], src->xmm6);
    hfxmm_to_xmm(&dst->xmm[7], src->xmm7);
}

/* ---- Restrict-qualified 32-bit guest memory accessors (zero alias with HotRegs/CPU) ---- */
HF_ALWAYS_INLINE uint8_t  hf_rd8 (const uint8_t * restrict gm, uint32_t a) { return gm[(size_t)a]; }
HF_ALWAYS_INLINE uint16_t hf_rd16(const uint8_t * restrict gm, uint32_t a) { uint16_t v; memcpy(&v, gm + (size_t)a, 2); return v; }
HF_ALWAYS_INLINE uint32_t hf_rd32(const uint8_t * restrict gm, uint32_t a) { uint32_t v; memcpy(&v, gm + (size_t)a, 4); return v; }
HF_ALWAYS_INLINE uint64_t hf_rd64(const uint8_t * restrict gm, uint32_t a) { uint64_t v; memcpy(&v, gm + (size_t)a, 8); return v; }

HF_ALWAYS_INLINE void hf_wr8 (uint8_t * restrict gm, uint32_t a, uint8_t  v) { gm[(size_t)a] = v; }
HF_ALWAYS_INLINE void hf_wr16(uint8_t * restrict gm, uint32_t a, uint16_t v) { memcpy(gm + (size_t)a, &v, 2); }
HF_ALWAYS_INLINE void hf_wr32(uint8_t * restrict gm, uint32_t a, uint32_t v) { memcpy(gm + (size_t)a, &v, 4); }
HF_ALWAYS_INLINE void hf_wr64(uint8_t * restrict gm, uint32_t a, uint64_t v) { memcpy(gm + (size_t)a, &v, 8); }

HF_ALWAYS_INLINE float  hf_rdss(const uint8_t * restrict gm, uint32_t a) { float  f; memcpy(&f, gm + (size_t)a, 4); return f; }
HF_ALWAYS_INLINE double hf_rdsd(const uint8_t * restrict gm, uint32_t a) { double d; memcpy(&d, gm + (size_t)a, 8); return d; }
HF_ALWAYS_INLINE HFXMM  hf_rdxm(const uint8_t * restrict gm, uint32_t a) { HFXMM  x; memcpy(&x.v4f, gm + (size_t)a, 16); return x; }

HF_ALWAYS_INLINE void hf_wrss(uint8_t * restrict gm, uint32_t a, float  v) { memcpy(gm + (size_t)a, &v, 4); }
HF_ALWAYS_INLINE void hf_wrsd(uint8_t * restrict gm, uint32_t a, double v) { memcpy(gm + (size_t)a, &v, 8); }
HF_ALWAYS_INLINE void hf_wrxm(uint8_t * restrict gm, uint32_t a, HFXMM  v) { memcpy(gm + (size_t)a, &v.v4f, 16); }

static inline double hf_rdf32(const uint8_t * restrict gm, uint32_t a) { float   f; memcpy(&f, gm + (size_t)a, 4); return (double)f; }
static inline double hf_rdf64(const uint8_t * restrict gm, uint32_t a) { double  d; memcpy(&d, gm + (size_t)a, 8); return d; }
static inline double hf_rdi16(const uint8_t * restrict gm, uint32_t a) { int16_t i; memcpy(&i, gm + (size_t)a, 2); return (double)i; }
static inline double hf_rdi32(const uint8_t * restrict gm, uint32_t a) { int32_t i; memcpy(&i, gm + (size_t)a, 4); return (double)i; }
static inline double hf_rdi64(const uint8_t * restrict gm, uint32_t a) { int64_t i; memcpy(&i, gm + (size_t)a, 8); return (double)i; }

static inline void hf_wrf32(uint8_t * restrict gm, uint32_t a, double v) { float   f = (float)v;           memcpy(gm + (size_t)a, &f, 4); }
static inline void hf_wrf64(uint8_t * restrict gm, uint32_t a, double v) {                                 memcpy(gm + (size_t)a, &v, 8); }
static inline void hf_wri16_cw(uint8_t * restrict gm, uint16_t cw, uint32_t a, double v) {
    double r = fpu_round_cw(cw, v);
    int16_t i = (r >= -32768.0 && r <= 32767.0) ? (int16_t)r : INT16_MIN;
    memcpy(gm + (size_t)a, &i, 2);
}
static inline void hf_wri32_cw(uint8_t * restrict gm, uint16_t cw, uint32_t a, double v) {
    double r = fpu_round_cw(cw, v);
    int32_t i = (r >= -2147483648.0 && r <= 2147483647.0) ? (int32_t)r : INT32_MIN;
    memcpy(gm + (size_t)a, &i, 4);
}
static inline void hf_wri64_cw(uint8_t * restrict gm, uint16_t cw, uint32_t a, double v) {
    double r = fpu_round_cw(cw, v);
    int64_t i = (r >= -9223372036854775808.0 && r < 9223372036854775808.0) ? (int64_t)r : INT64_MIN;
    memcpy(gm + (size_t)a, &i, 8);
}
#define hf_wri16(gm, a, v) hf_wri16_cw((gm), _c_orig->fpu_cw, (a), (v))
#define hf_wri32(gm, a, v) hf_wri32_cw((gm), _c_orig->fpu_cw, (a), (v))
#define hf_wri64(gm, a, v) hf_wri64_cw((gm), _c_orig->fpu_cw, (a), (v))
static inline void hf_wri16_trunc(uint8_t * restrict gm, uint32_t a, double v) {
    double r = trunc(v);
    int16_t i = (r >= -32768.0 && r <= 32767.0) ? (int16_t)r : INT16_MIN;
    memcpy(gm + (size_t)a, &i, 2);
}
static inline void hf_wri32_trunc(uint8_t * restrict gm, uint32_t a, double v) {
    double r = trunc(v);
    int32_t i = (r >= -2147483648.0 && r <= 2147483647.0) ? (int32_t)r : INT32_MIN;
    memcpy(gm + (size_t)a, &i, 4);
}
static inline void hf_wri64_trunc(uint8_t * restrict gm, uint32_t a, double v) {
    double r = trunc(v);
    int64_t i = (r >= -9223372036854775808.0 && r < 9223372036854775808.0) ? (int64_t)r : INT64_MIN;
    memcpy(gm + (size_t)a, &i, 8);
}

/* ---- Stack helpers ---- */
HF_ALWAYS_INLINE void     hf_push32(HotRegs * restrict c, uint8_t * restrict gm, uint32_t v) { c->esp -= 4u; hf_wr32(gm, c->esp, v); }
HF_ALWAYS_INLINE uint32_t hf_pop32 (HotRegs * restrict c, const uint8_t * restrict gm)       { uint32_t v = hf_rd32(gm, c->esp); c->esp += 4u; return v; }
HF_ALWAYS_INLINE void     hf_push16(HotRegs * restrict c, uint8_t * restrict gm, uint16_t v) { c->esp -= 2u; hf_wr16(gm, c->esp, v); }
HF_ALWAYS_INLINE uint16_t hf_pop16 (HotRegs * restrict c, const uint8_t * restrict gm)       { uint16_t v = hf_rd16(gm, c->esp); c->esp += 2u; return v; }

/* ---- HotRegs Flag & Integer Arithmetic Helpers (bit-exact with cpu32.h) ---- */
HF_ALWAYS_INLINE uint32_t hf_sub(HotRegs * restrict c, uint32_t a, uint32_t b, int sz) {
    uint32_t m = mask_sz(sz), s = sign_sz(sz);
    a &= m; b &= m;
    uint32_t r = (a - b) & m;
    c->cf = (a < b);
    c->zf = (r == 0);
    c->sf = (r & s) != 0;
    c->of = (((a ^ b) & (a ^ r)) & s) != 0;
    c->af = ((a ^ b ^ r) & 0x10u) != 0;
    c->pf = parity8((uint8_t)r);
    return r;
}
HF_ALWAYS_INLINE uint32_t hf_add(HotRegs * restrict c, uint32_t a, uint32_t b, int sz) {
    uint32_t m = mask_sz(sz), s = sign_sz(sz);
    a &= m; b &= m;
    uint32_t r = (a + b) & m;
    c->cf = (r < a);
    c->zf = (r == 0);
    c->sf = (r & s) != 0;
    c->of = ((~(a ^ b) & (a ^ r)) & s) != 0;
    c->af = ((a ^ b ^ r) & 0x10u) != 0;
    c->pf = parity8((uint8_t)r);
    return r;
}
HF_ALWAYS_INLINE uint32_t hf_logicz(HotRegs * restrict c, uint32_t r, int sz) {
    uint32_t m = mask_sz(sz), s = sign_sz(sz);
    r &= m;
    c->cf = 0; c->of = 0;
    c->sf = (r & s) != 0;
    c->zf = (r == 0);
    c->pf = parity8((uint8_t)r);
    return r;
}
HF_ALWAYS_INLINE uint32_t hf_incs(HotRegs * restrict c, uint32_t a, int sz) {
    uint32_t keep = c->cf, r = hf_add(c, a, 1u, sz); c->cf = keep; return r;
}
HF_ALWAYS_INLINE uint32_t hf_decs(HotRegs * restrict c, uint32_t a, int sz) {
    uint32_t keep = c->cf, r = hf_sub(c, a, 1u, sz); c->cf = keep; return r;
}
HF_ALWAYS_INLINE uint32_t hf_adc(HotRegs * restrict c, uint32_t a, uint32_t b, int sz) {
    uint32_t m = mask_sz(sz), s = sign_sz(sz), cin = c->cf & 1u;
    a &= m; b &= m;
    uint64_t full = (uint64_t)a + b + cin;
    uint32_t r = (uint32_t)full & m;
    c->cf = (uint32_t)((full >> (sz * 8)) & 1u);
    c->zf = (r == 0);
    c->sf = (r & s) != 0;
    c->of = ((~(a ^ b) & (a ^ r)) & s) != 0;
    c->af = ((a ^ b ^ r) & 0x10u) != 0;
    c->pf = parity8((uint8_t)r);
    return r;
}
HF_ALWAYS_INLINE uint32_t hf_sbb(HotRegs * restrict c, uint32_t a, uint32_t b, int sz) {
    uint32_t m = mask_sz(sz), s = sign_sz(sz), bin = c->cf & 1u;
    a &= m; b &= m;
    uint64_t full = (uint64_t)a - b - bin;
    uint32_t r = (uint32_t)full & m;
    c->cf = (uint32_t)((full >> (sz * 8)) & 1u);
    c->zf = (r == 0);
    c->sf = (r & s) != 0;
    c->of = (((a ^ b) & (a ^ r)) & s) != 0;
    c->af = ((a ^ b ^ r) & 0x10u) != 0;
    c->pf = parity8((uint8_t)r);
    return r;
}
HF_ALWAYS_INLINE uint32_t hf_shl(HotRegs * restrict c, uint32_t v, uint32_t cnt, int sz) {
    uint32_t m = mask_sz(sz), s = sign_sz(sz); int w = sz * 8;
    v &= m; cnt &= 31u; if (!cnt) return v;
    uint32_t r = (cnt >= (uint32_t)w) ? 0u : ((v << cnt) & m);
    c->cf = (cnt <= (uint32_t)w) ? ((v >> (w - (int)cnt)) & 1u) : 0u;
    if (cnt == 1u) c->of = (((r & s) != 0) ^ c->cf);
    c->zf = (r == 0); c->sf = (r & s) != 0; c->pf = parity8((uint8_t)r);
    return r;
}
HF_ALWAYS_INLINE uint32_t hf_shr(HotRegs * restrict c, uint32_t v, uint32_t cnt, int sz) {
    uint32_t m = mask_sz(sz), s = sign_sz(sz); int w = sz * 8;
    v &= m; cnt &= 31u; if (!cnt) return v;
    c->cf = (cnt <= (uint32_t)w) ? ((v >> (cnt - 1u)) & 1u) : 0u;
    uint32_t r = (cnt >= (uint32_t)w) ? 0u : (v >> cnt);
    if (cnt == 1u) c->of = (v & s) != 0;
    c->zf = (r == 0); c->sf = (r & s) != 0; c->pf = parity8((uint8_t)r);
    return r;
}
HF_ALWAYS_INLINE uint32_t hf_sar(HotRegs * restrict c, uint32_t v, uint32_t cnt, int sz) {
    uint32_t m = mask_sz(sz), s = sign_sz(sz); int w = sz * 8;
    v &= m; cnt &= 31u; if (!cnt) return v;
    uint32_t neg = (v & s) != 0; uint32_t r;
    if (cnt >= (uint32_t)w) { c->cf = neg; r = neg ? m : 0u; }
    else { c->cf = (v >> (cnt - 1u)) & 1u; uint32_t ext = neg ? ((m << (w - (int)cnt)) & m) : 0u; r = ((v >> cnt) | ext) & m; }
    if (cnt == 1u) c->of = 0u;
    c->zf = (r == 0); c->sf = (r & s) != 0; c->pf = parity8((uint8_t)r);
    return r;
}
HF_ALWAYS_INLINE uint32_t hf_rol(HotRegs * restrict c, uint32_t v, uint32_t cnt, int sz) {
    uint32_t m = mask_sz(sz); int w = sz * 8;
    v &= m; cnt &= 31u; if (!cnt) return v;
    uint32_t rcnt = cnt % (uint32_t)w;
    uint32_t r = rcnt ? (((v << rcnt) | (v >> (w - (int)rcnt))) & m) : v;
    c->cf = r & 1u;
    if (cnt == 1u) c->of = (((r >> (w - 1)) & 1u) ^ c->cf);
    return r;
}
HF_ALWAYS_INLINE uint32_t hf_ror(HotRegs * restrict c, uint32_t v, uint32_t cnt, int sz) {
    uint32_t m = mask_sz(sz); int w = sz * 8;
    v &= m; cnt &= 31u; if (!cnt) return v;
    uint32_t rcnt = cnt % (uint32_t)w;
    uint32_t r = rcnt ? (((v >> rcnt) | (v << (w - (int)rcnt))) & m) : v;
    c->cf = (r >> (w - 1)) & 1u;
    if (cnt == 1u) c->of = (((r >> (w - 1)) & 1u) ^ ((r >> (w - 2)) & 1u));
    return r;
}
HF_ALWAYS_INLINE uint32_t hf_bsf(HotRegs * restrict c, uint32_t d, uint32_t s, int sz) {
    s &= mask_sz(sz); c->zf = (s == 0);
    if (s == 0) return d;
    return (uint32_t)__builtin_ctz(s);
}
HF_ALWAYS_INLINE uint32_t hf_bsr(HotRegs * restrict c, uint32_t d, uint32_t s, int sz) {
    s &= mask_sz(sz); c->zf = (s == 0);
    if (s == 0) return d;
    return (uint32_t)(31 - __builtin_clz(s));
}
HF_ALWAYS_INLINE void hf_do_sahf(HotRegs * restrict c, uint8_t ah) {
    c->cf = ah & 1u; c->pf = (ah >> 2) & 1u; c->af = (ah >> 4) & 1u;
    c->zf = (ah >> 6) & 1u; c->sf = (ah >> 7) & 1u;
}
HF_ALWAYS_INLINE void hf_sse_compare(HotRegs * restrict c, double a, double b) {
    c->of = 0; c->sf = 0; c->af = 0;
    if (a != a || b != b) { c->zf = 1; c->pf = 1; c->cf = 1; }
    else                  { c->zf = (a == b); c->pf = 0; c->cf = (a < b); }
}
HF_ALWAYS_INLINE void hf_fcompare_eflags(HotRegs * restrict c, double a, double b) {
    c->of = c->sf = c->af = 0u;
    if      (a > b)  { c->zf = 0; c->pf = 0; c->cf = 0; }
    else if (a < b)  { c->zf = 0; c->pf = 0; c->cf = 1; }
    else if (a == b) { c->zf = 1; c->pf = 0; c->cf = 0; }
    else             { c->zf = 1; c->pf = 1; c->cf = 1; }
}
HF_ALWAYS_INLINE HFXMM hf_load_ss(float v) {
    HFXMM d;
    d.v4f = (hf_v4f32){ v, 0.0f, 0.0f, 0.0f };
    return d;
}
HF_ALWAYS_INLINE HFXMM hf_load_sd(double v) {
    HFXMM d;
    d.v2f = (hf_v2f64){ v, 0.0 };
    return d;
}
HF_ALWAYS_INLINE HFXMM hf_load_u64(uint64_t v) {
    HFXMM d;
    d.v2u = (hf_v2u64){ v, 0ULL };
    return d;
}
HF_ALWAYS_INLINE void hf_sse_load_ss(HFXMM * restrict d, float v)    { *d = hf_load_ss(v); }
HF_ALWAYS_INLINE void hf_sse_load_sd(HFXMM * restrict d, double v)   { *d = hf_load_sd(v); }
HF_ALWAYS_INLINE void hf_sse_load_u64(HFXMM * restrict d, uint64_t v){ *d = hf_load_u64(v); }

/* ---- Native 128-bit Vector SSE1/SSE2 Helpers (NaN-exact on AArch64 NEON & x86_64) ---- */
static inline HFXMM hf_v4f_add(HFXMM d, HFXMM s) { HFXMM r; r.v4f = d.v4f + s.v4f; return r; }
static inline HFXMM hf_v4f_sub(HFXMM d, HFXMM s) { HFXMM r; r.v4f = d.v4f - s.v4f; return r; }
static inline HFXMM hf_v4f_mul(HFXMM d, HFXMM s) { HFXMM r; r.v4f = d.v4f * s.v4f; return r; }
static inline HFXMM hf_v4f_div(HFXMM d, HFXMM s) { HFXMM r; r.v4f = d.v4f / s.v4f; return r; }

static inline HFXMM hf_v2f_add(HFXMM d, HFXMM s) { HFXMM r; r.v2f = d.v2f + s.v2f; return r; }
static inline HFXMM hf_v2f_sub(HFXMM d, HFXMM s) { HFXMM r; r.v2f = d.v2f - s.v2f; return r; }
static inline HFXMM hf_v2f_mul(HFXMM d, HFXMM s) { HFXMM r; r.v2f = d.v2f * s.v2f; return r; }
static inline HFXMM hf_v2f_div(HFXMM d, HFXMM s) { HFXMM r; r.v2f = d.v2f / s.v2f; return r; }

static inline HFXMM hf_v4f_min(HFXMM d, HFXMM s) {
    HFXMM r;
#if defined(__aarch64__)
    r.v4f = (hf_v4f32)vbslq_f32(vcltq_f32((float32x4_t)d.v4f, (float32x4_t)s.v4f),
                                (float32x4_t)d.v4f, (float32x4_t)s.v4f);
#else
    for (int i = 0; i < 4; ++i) r.f32[i] = (d.f32[i] < s.f32[i]) ? d.f32[i] : s.f32[i];
#endif
    return r;
}
static inline HFXMM hf_v4f_max(HFXMM d, HFXMM s) {
    HFXMM r;
#if defined(__aarch64__)
    r.v4f = (hf_v4f32)vbslq_f32(vcgtq_f32((float32x4_t)d.v4f, (float32x4_t)s.v4f),
                                (float32x4_t)d.v4f, (float32x4_t)s.v4f);
#else
    for (int i = 0; i < 4; ++i) r.f32[i] = (d.f32[i] > s.f32[i]) ? d.f32[i] : s.f32[i];
#endif
    return r;
}
static inline HFXMM hf_v4f_sqrt(HFXMM s) {
    HFXMM r;
#if defined(__aarch64__)
    r.v4f = (hf_v4f32)vsqrtq_f32((float32x4_t)s.v4f);
#else
    for (int i = 0; i < 4; ++i) r.f32[i] = sqrtf(s.f32[i]);
#endif
    return r;
}
static inline HFXMM hf_v4f_rcp(HFXMM s) {
    HFXMM r;
    hf_v4f32 ones = { 1.0f, 1.0f, 1.0f, 1.0f };
    r.v4f = ones / s.v4f;
    return r;
}
static inline HFXMM hf_v4f_rsqrt(HFXMM s) {
    HFXMM r;
#if defined(__aarch64__)
    hf_v4f32 ones = { 1.0f, 1.0f, 1.0f, 1.0f };
    r.v4f = ones / (hf_v4f32)vsqrtq_f32((float32x4_t)s.v4f);
#else
    for (int i = 0; i < 4; ++i) r.f32[i] = 1.0f / sqrtf(s.f32[i]);
#endif
    return r;
}

static inline HFXMM hf_v4u_zero(void) { HFXMM r; r.v4u = (hf_v4u32){0u, 0u, 0u, 0u}; return r; }
static inline HFXMM hf_v4u_xor (HFXMM d, HFXMM s) { HFXMM r; r.v4u = d.v4u ^ s.v4u; return r; }
static inline HFXMM hf_v4u_and (HFXMM d, HFXMM s) { HFXMM r; r.v4u = d.v4u & s.v4u; return r; }
static inline HFXMM hf_v4u_or  (HFXMM d, HFXMM s) { HFXMM r; r.v4u = d.v4u | s.v4u; return r; }
static inline HFXMM hf_v4u_andn(HFXMM d, HFXMM s) { HFXMM r; r.v4u = (~d.v4u) & s.v4u; return r; }

static inline HFXMM hf_v4u_add (HFXMM d, HFXMM s) { HFXMM r; r.v4u = d.v4u + s.v4u; return r; }
static inline HFXMM hf_v4u_sub (HFXMM d, HFXMM s) { HFXMM r; r.v4u = d.v4u - s.v4u; return r; }
static inline HFXMM hf_v8u_add (HFXMM d, HFXMM s) { HFXMM r; r.v8u = d.v8u + s.v8u; return r; }
static inline HFXMM hf_v8u_sub (HFXMM d, HFXMM s) { HFXMM r; r.v8u = d.v8u - s.v8u; return r; }
static inline HFXMM hf_v16u_add(HFXMM d, HFXMM s) { HFXMM r; r.v16u = d.v16u + s.v16u; return r; }
static inline HFXMM hf_v16u_sub(HFXMM d, HFXMM s) { HFXMM r; r.v16u = d.v16u - s.v16u; return r; }

/* ---- Packed Float Comparisons (IEEE-754 / x86 CMPccPS exact NaN rules) ---- */
static inline HFXMM hf_v4f_cmpeq(HFXMM d, HFXMM s) {
    HFXMM r;
#if defined(__aarch64__)
    r.v4u = (hf_v4u32)vceqq_f32((float32x4_t)d.v4f, (float32x4_t)s.v4f);
#else
    for (int i = 0; i < 4; ++i) r.u32[i] = (d.f32[i] == s.f32[i]) ? 0xFFFFFFFFu : 0u;
#endif
    return r;
}
static inline HFXMM hf_v4f_cmplt(HFXMM d, HFXMM s) {
    HFXMM r;
#if defined(__aarch64__)
    r.v4u = (hf_v4u32)vcltq_f32((float32x4_t)d.v4f, (float32x4_t)s.v4f);
#else
    for (int i = 0; i < 4; ++i) r.u32[i] = (d.f32[i] < s.f32[i]) ? 0xFFFFFFFFu : 0u;
#endif
    return r;
}
static inline HFXMM hf_v4f_cmple(HFXMM d, HFXMM s) {
    HFXMM r;
#if defined(__aarch64__)
    r.v4u = (hf_v4u32)vcleq_f32((float32x4_t)d.v4f, (float32x4_t)s.v4f);
#else
    for (int i = 0; i < 4; ++i) r.u32[i] = (d.f32[i] <= s.f32[i]) ? 0xFFFFFFFFu : 0u;
#endif
    return r;
}
static inline HFXMM hf_v4f_cmpneq(HFXMM d, HFXMM s) {
    HFXMM r;
#if defined(__aarch64__)
    r.v4u = (hf_v4u32)vmvnq_u32(vceqq_f32((float32x4_t)d.v4f, (float32x4_t)s.v4f));
#else
    for (int i = 0; i < 4; ++i) r.u32[i] = !(d.f32[i] == s.f32[i]) ? 0xFFFFFFFFu : 0u;
#endif
    return r;
}
static inline HFXMM hf_v4f_cmpnlt(HFXMM d, HFXMM s) {
    HFXMM r;
#if defined(__aarch64__)
    r.v4u = (hf_v4u32)vmvnq_u32(vcltq_f32((float32x4_t)d.v4f, (float32x4_t)s.v4f));
#else
    for (int i = 0; i < 4; ++i) r.u32[i] = !(d.f32[i] < s.f32[i]) ? 0xFFFFFFFFu : 0u;
#endif
    return r;
}
static inline HFXMM hf_v4f_cmpnle(HFXMM d, HFXMM s) {
    HFXMM r;
#if defined(__aarch64__)
    r.v4u = (hf_v4u32)vmvnq_u32(vcleq_f32((float32x4_t)d.v4f, (float32x4_t)s.v4f));
#else
    for (int i = 0; i < 4; ++i) r.u32[i] = !(d.f32[i] <= s.f32[i]) ? 0xFFFFFFFFu : 0u;
#endif
    return r;
}
static inline HFXMM hf_v4f_cmpord(HFXMM d, HFXMM s) {
    HFXMM r;
#if defined(__aarch64__)
    uint32x4_t da = vceqq_f32((float32x4_t)d.v4f, (float32x4_t)d.v4f);
    uint32x4_t sb = vceqq_f32((float32x4_t)s.v4f, (float32x4_t)s.v4f);
    r.v4u = (hf_v4u32)vandq_u32(da, sb);
#else
    for (int i = 0; i < 4; ++i) r.u32[i] = !(d.f32[i] != d.f32[i] || s.f32[i] != s.f32[i]) ? 0xFFFFFFFFu : 0u;
#endif
    return r;
}
static inline HFXMM hf_v4f_cmpunord(HFXMM d, HFXMM s) {
    HFXMM r;
#if defined(__aarch64__)
    uint32x4_t da = vceqq_f32((float32x4_t)d.v4f, (float32x4_t)d.v4f);
    uint32x4_t sb = vceqq_f32((float32x4_t)s.v4f, (float32x4_t)s.v4f);
    r.v4u = (hf_v4u32)vmvnq_u32(vandq_u32(da, sb));
#else
    for (int i = 0; i < 4; ++i) r.u32[i] = (d.f32[i] != d.f32[i] || s.f32[i] != s.f32[i]) ? 0xFFFFFFFFu : 0u;
#endif
    return r;
}

/* ---- Packed Conversions (NEON accelerated with exact x86 saturation/NaN) ---- */
static inline HFXMM hf_v4_cvtdq2ps(HFXMM s) {
    HFXMM r;
#if defined(__aarch64__)
    r.v4f = (hf_v4f32)vcvtq_f32_s32((int32x4_t)s.v4i);
#else
    for (int i = 0; i < 4; ++i) r.f32[i] = (float)s.i32[i];
#endif
    return r;
}
static inline HFXMM hf_v4_cvttps2dq(HFXMM s) {
    HFXMM r;
#if defined(__aarch64__)
    float32x4_t f = (float32x4_t)s.v4f;
    uint32x4_t in_rng = vandq_u32(vcgeq_f32(f, vdupq_n_f32(-2147483648.0f)),
                                  vcltq_f32(f, vdupq_n_f32(2147483648.0f)));
    int32x4_t cvt = vcvtq_s32_f32(f);
    r.v4i = (hf_v4i32)vbslq_s32(in_rng, cvt, vdupq_n_s32((int32_t)0x80000000u));
#else
    for (int i = 0; i < 4; ++i) r.i32[i] = sse_cvtt_i32(s.f32[i]);
#endif
    return r;
}
static inline HFXMM hf_v4_cvtps2dq(HFXMM s) {
    HFXMM r;
#if defined(__aarch64__)
    float32x4_t f = (float32x4_t)s.v4f;
    uint32x4_t in_rng = vandq_u32(vcgeq_f32(f, vdupq_n_f32(-2147483648.0f)),
                                  vcltq_f32(f, vdupq_n_f32(2147483648.0f)));
    int32x4_t cvt = vcvtnq_s32_f32(f);
    r.v4i = (hf_v4i32)vbslq_s32(in_rng, cvt, vdupq_n_s32((int32_t)0x80000000u));
#else
    for (int i = 0; i < 4; ++i) r.i32[i] = sse_cvtt_i32(nearbyintf(s.f32[i]));
#endif
    return r;
}
static inline HFXMM hf_v2_cvtps2pd(HFXMM s) {
    HFXMM r;
#if defined(__aarch64__)
    r.v2f = (hf_v2f64)vcvt_f64_f32(vget_low_f32((float32x4_t)s.v4f));
#else
    r.f64[0] = (double)s.f32[0];
    r.f64[1] = (double)s.f32[1];
#endif
    return r;
}
static inline HFXMM hf_v2_cvtps2pd_mem(const uint8_t * restrict gm, uint32_t a) {
    HFXMM r;
#if defined(__aarch64__)
    float32x2_t f2;
    memcpy(&f2, gm + (size_t)a, 8);
    r.v2f = (hf_v2f64)vcvt_f64_f32(f2);
#else
    float a0 = hf_rdss(gm, a), a1 = hf_rdss(gm, a + 4u);
    r.f64[0] = (double)a0;
    r.f64[1] = (double)a1;
#endif
    return r;
}
static inline HFXMM hf_v2_cvtpd2ps(HFXMM s) {
    HFXMM r;
#if defined(__aarch64__)
    r.v4f = (hf_v4f32)vcombine_f32(vcvt_f32_f64((float64x2_t)s.v2f), vdup_n_f32(0.0f));
#else
    r.f32[0] = (float)s.f64[0];
    r.f32[1] = (float)s.f64[1];
    r.i32[2] = 0;
    r.i32[3] = 0;
#endif
    return r;
}

/* ---- Packed Unpack / Pack / Mask Helpers (NEON zip/sqxtn/sqxtun) ---- */
static inline HFXMM hf_punpcklbw(HFXMM d, HFXMM s) {
    HFXMM r;
#if defined(__aarch64__)
    r.v16u = (hf_v16u8)vzip1q_u8((uint8x16_t)d.v16u, (uint8x16_t)s.v16u);
#else
    for (int i = 0; i < 8; ++i) { r.u8[2*i] = d.u8[i]; r.u8[2*i + 1] = s.u8[i]; }
#endif
    return r;
}
static inline HFXMM hf_punpckhbw(HFXMM d, HFXMM s) {
    HFXMM r;
#if defined(__aarch64__)
    r.v16u = (hf_v16u8)vzip2q_u8((uint8x16_t)d.v16u, (uint8x16_t)s.v16u);
#else
    for (int i = 0; i < 8; ++i) { r.u8[2*i] = d.u8[8 + i]; r.u8[2*i + 1] = s.u8[8 + i]; }
#endif
    return r;
}
static inline HFXMM hf_punpcklwd(HFXMM d, HFXMM s) {
    HFXMM r;
#if defined(__aarch64__)
    r.v8u = (hf_v8u16)vzip1q_u16((uint16x8_t)d.v8u, (uint16x8_t)s.v8u);
#else
    for (int i = 0; i < 4; ++i) { r.u16[2*i] = d.u16[i]; r.u16[2*i + 1] = s.u16[i]; }
#endif
    return r;
}
static inline HFXMM hf_punpckhwd(HFXMM d, HFXMM s) {
    HFXMM r;
#if defined(__aarch64__)
    r.v8u = (hf_v8u16)vzip2q_u16((uint16x8_t)d.v8u, (uint16x8_t)s.v8u);
#else
    for (int i = 0; i < 4; ++i) { r.u16[2*i] = d.u16[4 + i]; r.u16[2*i + 1] = s.u16[4 + i]; }
#endif
    return r;
}
static inline HFXMM hf_packssdw(HFXMM d, HFXMM s) {
    HFXMM r;
#if defined(__aarch64__)
    int16x4_t lo = vqmovn_s32((int32x4_t)d.v4i);
    int16x4_t hi = vqmovn_s32((int32x4_t)s.v4i);
    r.v8i = (hf_v8i16)vcombine_s16(lo, hi);
#else
    for (int i = 0; i < 4; ++i) r.i16[i]     = sse_sat_i16(d.i32[i]);
    for (int i = 0; i < 4; ++i) r.i16[4 + i] = sse_sat_i16(s.i32[i]);
#endif
    return r;
}
static inline HFXMM hf_packuswb(HFXMM d, HFXMM s) {
    HFXMM r;
#if defined(__aarch64__)
    uint8x8_t lo = vqmovun_s16((int16x8_t)d.v8i);
    uint8x8_t hi = vqmovun_s16((int16x8_t)s.v8i);
    r.v16u = (hf_v16u8)vcombine_u8(lo, hi);
#else
    for (int i = 0; i < 8; ++i) r.u8[i]     = sse_sat_u8((int32_t)d.i16[i]);
    for (int i = 0; i < 8; ++i) r.u8[8 + i] = sse_sat_u8((int32_t)s.i16[i]);
#endif
    return r;
}
static inline HFXMM hf_packsswb(HFXMM d, HFXMM s) {
    HFXMM r;
#if defined(__aarch64__)
    int8x8_t lo = vqmovn_s16((int16x8_t)d.v8i);
    int8x8_t hi = vqmovn_s16((int16x8_t)s.v8i);
    r.v16i = (hf_v16i8)vcombine_s8(lo, hi);
#else
    for (int i = 0; i < 8; ++i) r.i8[i]     = sse_sat_i8((int32_t)d.i16[i]);
    for (int i = 0; i < 8; ++i) r.i8[8 + i] = sse_sat_i8((int32_t)s.i16[i]);
#endif
    return r;
}
static inline uint32_t hf_movmskps(HFXMM s) {
#if defined(__aarch64__)
    static const uint32_t k_bits[4] = { 1u, 2u, 4u, 8u };
    uint32x4_t sign = vshrq_n_u32((uint32x4_t)s.v4u, 31);
    uint32x4_t masked = vmulq_u32(sign, vld1q_u32(k_bits));
    return vaddvq_u32(masked);
#else
    return ((s.u32[0] >> 31) & 1u)
         | (((s.u32[1] >> 31) & 1u) << 1)
         | (((s.u32[2] >> 31) & 1u) << 2)
         | (((s.u32[3] >> 31) & 1u) << 3);
#endif
}

/* ---- Inline Hot Stateless CRT Helpers (avoid cross-TU dispatch + HotRegs spill) ---- */
HF_ALWAYS_INLINE void hf_crt_memset(HotRegs * restrict c, uint8_t * restrict gm) {
    uint32_t d = hf_rd32(gm, c->esp + 4u);
    uint32_t v = hf_rd32(gm, c->esp + 8u);
    uint32_t n = hf_rd32(gm, c->esp + 12u);
    if (d && n) memset(gm + (size_t)d, (int)(v & 0xFFu), (size_t)n);
    c->eax = d;
    c->esp += 4u;
}
HF_ALWAYS_INLINE void hf_crt_memcpy(HotRegs * restrict c, uint8_t * restrict gm) {
    uint32_t d = hf_rd32(gm, c->esp + 4u);
    uint32_t s = hf_rd32(gm, c->esp + 8u);
    uint32_t n = hf_rd32(gm, c->esp + 12u);
    if (d && s && n) memmove(gm + (size_t)d, gm + (size_t)s, (size_t)n);
    c->eax = d;
    c->esp += 4u;
}
HF_ALWAYS_INLINE void hf_crt_sec_check_cookie(HotRegs * restrict c, CPU * restrict _c_orig, uint8_t * const restrict gm) {
    hf_sub(c, c->ecx, hf_rd32(gm, GVA(0x02A53980)), 4);
    if (__builtin_expect(!c->zf, 0)) {
        hot_store_fast(_c_orig, c);
        dispatch(_c_orig, 0x0208F524u);
        hot_load_fast(c, _c_orig);
        return;
    }
    c->esp += 4u;
}
HF_ALWAYS_INLINE void hf_crt_alloca16(HotRegs * restrict c, uint8_t * restrict gm) {
    uint32_t ret = hf_rd32(gm, c->esp);
    uint32_t target = (c->esp + 4u - c->eax) & ~15u;
    hf_wr32(gm, target - 4u, ret);
    c->esp = target;
    c->eax = ret;
}
HF_ALWAYS_INLINE void hf_crt_chkstk(HotRegs * restrict c, uint8_t * restrict gm) {
    uint32_t ret = hf_rd32(gm, c->esp);
    uint32_t target = c->esp + 4u - c->eax;
    hf_wr32(gm, target - 4u, ret);
    c->esp = target;
    c->eax = ret;
}
HF_ALWAYS_INLINE void hf_crt_CIpow(HotRegs * restrict c, CPU * restrict _c_orig) {
    double e = fpop(_c_orig);
    double *b = fst(_c_orig, 0);
    *b = pow(*b, e);
    c->esp += 4u;
}
HF_ALWAYS_INLINE void hf_crt_CIsqrt(HotRegs * restrict c, CPU * restrict _c_orig) {
    double *s = fst(_c_orig, 0);
    *s = sqrt(*s);
    c->esp += 4u;
}
HF_ALWAYS_INLINE void hf_crt_CIsin(HotRegs * restrict c, CPU * restrict _c_orig) {
    double *s = fst(_c_orig, 0);
    *s = sin(*s);
    c->esp += 4u;
}
HF_ALWAYS_INLINE void hf_crt_CIcos(HotRegs * restrict c, CPU * restrict _c_orig) {
    double *s = fst(_c_orig, 0);
    *s = cos(*s);
    c->esp += 4u;
}
HF_ALWAYS_INLINE void hf_crt_CIacos(HotRegs * restrict c, CPU * restrict _c_orig) {
    double *s = fst(_c_orig, 0);
    *s = acos(*s);
    c->esp += 4u;
}
HF_ALWAYS_INLINE void hf_crt_CIasin(HotRegs * restrict c, CPU * restrict _c_orig) {
    double *s = fst(_c_orig, 0);
    *s = asin(*s);
    c->esp += 4u;
}
HF_ALWAYS_INLINE void hf_crt_CIatan(HotRegs * restrict c, CPU * restrict _c_orig) {
    double *s = fst(_c_orig, 0);
    *s = atan(*s);
    c->esp += 4u;
}
HF_ALWAYS_INLINE void hf_crt_CIfmod(HotRegs * restrict c, CPU * restrict _c_orig) {
    double y = fpop(_c_orig);
    double *x = fst(_c_orig, 0);
    *x = fmod(*x, y);
    c->esp += 4u;
}
HF_ALWAYS_INLINE void hf_crt_floor(HotRegs * restrict c, CPU * restrict _c_orig, const uint8_t * restrict gm) {
    double x = hf_rdsd(gm, c->esp + 4u);
    fpush(_c_orig, floor(x));
    c->eax = 0u;
    c->esp += 4u;
}
HF_ALWAYS_INLINE void hf_crt_ceil(HotRegs * restrict c, CPU * restrict _c_orig, const uint8_t * restrict gm) {
    double x = hf_rdsd(gm, c->esp + 4u);
    fpush(_c_orig, ceil(x));
    c->eax = 0u;
    c->esp += 4u;
}

/* ---- AArch64 Hardware Flush-To-Zero (FPCR.FZ = bit 24), opt-in only where x86 sets FTZ ---- */
static inline uint64_t hf_arm64_ftz_enter(void) {
#if defined(__aarch64__)
    uint64_t old_fpcr = 0;
    __asm__ __volatile__("mrs %0, fpcr" : "=r"(old_fpcr));
    uint64_t new_fpcr = old_fpcr | (1ULL << 24);
    __asm__ __volatile__("msr fpcr, %0" :: "r"(new_fpcr));
    return old_fpcr;
#else
    return 0;
#endif
}
static inline void hf_arm64_ftz_exit(uint64_t old_fpcr) {
#if defined(__aarch64__)
    __asm__ __volatile__("msr fpcr, %0" :: "r"(old_fpcr));
#else
    (void)old_fpcr;
#endif
}

#define HF_SYNC_OUT(_orig, _f) hot_store_fast((_orig), (_f))
#define HF_SYNC_IN(_f, _orig)  hot_load_fast((_f), (_orig))

#ifdef __cplusplus
}
#endif

#endif /* DMC_RECOMP_CPU32_HOT_FAST_H */
