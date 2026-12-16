/*
 * recomp/cpu32_wwise_fast.h — High-Throughput Registerized + NEON Runtime for Wwise TUs.
 *
 * Included ONLY by the 10 Wwise lifted translation units (recomp_exe_0154..0161,
 * recomp_exe_unpruned_0012, recomp_exe_split_0000) and tools/test_wwise_fast_host.c,
 * so the remaining 515 TUs do not recompile and recomp/cpu32.h remains untouched.
 *
 * Key codegen optimizations over baseline lifted CPU *c:
 *   1. Split FastGpr / FastXmm state with non-escaping local `_loc` copies:
 *      - 83.2% (3,424+) of Wwise functions are GPR-only and never load/store the
 *        128-byte XMM0..XMM7 register bank.
 *      - Non-inlined calls sync `_loc` into `_c_p` and pass `_c_p` (never `&_loc`),
 *        eliminating stack-protector canaries (`TPIDR_EL0`) and enabling full SROA
 *        into hardware registers even across function calls.
 *      - Normal call sites whose targets overwrite EFLAGS skip writing dead
 *        `cf/zf/sf/of/pf/af` via `wf_gpr_put_regs()`, eliminating `parity8` overhead.
 *   2. Native 128-bit ARM64 NEON vectors for ALL SSE1/SSE2/SSE3 & MMX ops:
 *      `addps/subps/mulps/divps/addsubps/sqrtps/minps/maxps/cmpleps/movmskps/
 *      shufps/unpcklps/unpckhps/pshufd/movlhps/movhlps/movsldup/movshdup/
 *      cvtdq2ps/cvtps2dq/cvtpi2ps/cvtps2pi/packssdw/pcmpgtw/punpcklwd/punpckhwd/
 *      psrad/pslld/pslldq` + single-precision `wf_sse_compare_f`.
 *   3. Cross-TU `_fast` direct calls across all 10 Wwise TUs, true `always_inline`
 *      small helpers, split-loop tail-call fusion, and inline hot CRT thunks
 *      (`memset`, `memcpy`, `_CIpow`, `_alloca16`, `__ftol2_sse`, `floor`, `_CIacos`).
 *   4. Verified bit-exact native C + ARM64 NEON kernels for the hottest Wwise
 *      Vorbis & output DSP inner loops (`oggpack_look/adv/read`, Huffman
 *      `decode_packed_entry_number`, `floor1_inverse2`, `mdct_unroll_lap`, and
 *      final float->int16 stereo clipper `L_01F00330`).
 *   5. AArch64 hardware Flush-To-Zero (`FPCR.FZ = bit 24`) around `CAkLEngine::Perform`.
 */
#ifndef DMC_RECOMP_CPU32_WWISE_FAST_H
#define DMC_RECOMP_CPU32_WWISE_FAST_H

#include "cpu32.h"

#if defined(__aarch64__)
#include <arm_neon.h>
#elif defined(__SSE2__)
#include <emmintrin.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

#if defined(__GNUC__) || defined(__clang__)
#define WF_ALWAYS_INLINE static inline __attribute__((always_inline))
#define WF_LIKELY(x)     __builtin_expect(!!(x), 1)
#define WF_UNLIKELY(x)   __builtin_expect(!!(x), 0)
#if defined(_WIN32)
#define WF_HIDDEN
#else
#define WF_HIDDEN        __attribute__((visibility("hidden")))
#endif
#else
#define WF_ALWAYS_INLINE static inline
#define WF_LIKELY(x)     (x)
#define WF_UNLIKELY(x)   (x)
#define WF_HIDDEN
#endif

typedef float    v4f32 __attribute__((vector_size(16)));
typedef uint32_t v4u32 __attribute__((vector_size(16)));
typedef int32_t  v4i32 __attribute__((vector_size(16)));
typedef uint16_t v8u16 __attribute__((vector_size(16)));
typedef int16_t  v8i16 __attribute__((vector_size(16)));
typedef uint8_t  v16u8 __attribute__((vector_size(16)));

typedef union {
    v4f32    v4f;
    v4u32    v4u;
    v4i32    v4i;
    v8u16    v8u;
    v8i16    v8i;
    v16u8    v16b;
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
} FXMM;

/* Split scalarized register state so GPR-only functions (83% of Wwise) never touch XMM0..7 */
typedef struct {
    uint32_t eax, ecx, edx, ebx, esp, ebp, esi, edi;
    uint32_t cf, zf, sf, of, pf, af, df;
} FastGpr;

typedef struct {
    FXMM xmm0, xmm1, xmm2, xmm3, xmm4, xmm5, xmm6, xmm7;
} FastXmm;

typedef struct {
    FastGpr g;
    FastXmm x;
} FastRegs;

WF_ALWAYS_INLINE FXMM fxmm_from_xmm(const XMM * restrict src) {
    FXMM x;
    memcpy(&x.v4f, src, 16);
    return x;
}
WF_ALWAYS_INLINE void fxmm_to_xmm(XMM * restrict dst, FXMM x) {
    memcpy(dst, &x.v4f, 16);
}

WF_ALWAYS_INLINE void wwise_load_gpr(FastGpr * restrict dst, const CPU * restrict src) {
    dst->eax = src->eax; dst->ecx = src->ecx; dst->edx = src->edx; dst->ebx = src->ebx;
    dst->esp = src->esp; dst->ebp = src->ebp; dst->esi = src->esi; dst->edi = src->edi;
    dst->cf  = src->cf;  dst->zf  = src->zf;  dst->sf  = src->sf;  dst->of  = src->of;
    dst->pf  = src->pf;  dst->af  = src->af;  dst->df  = src->df;
}
WF_ALWAYS_INLINE void wwise_store_gpr(CPU * restrict dst, const FastGpr * restrict src) {
    dst->eax = src->eax; dst->ecx = src->ecx; dst->edx = src->edx; dst->ebx = src->ebx;
    dst->esp = src->esp; dst->ebp = src->ebp; dst->esi = src->esi; dst->edi = src->edi;
    dst->cf  = src->cf;  dst->zf  = src->zf;  dst->sf  = src->sf;  dst->of  = src->of;
    dst->pf  = src->pf;  dst->af  = src->af;  dst->df  = src->df;
}

/* Put only architectural GPRs + DF before calling a normal function that overwrites EFLAGS */
WF_ALWAYS_INLINE void wf_gpr_put_regs(FastGpr * restrict dst, const FastGpr * restrict src) {
    dst->eax = src->eax; dst->ecx = src->ecx; dst->edx = src->edx; dst->ebx = src->ebx;
    dst->esp = src->esp; dst->ebp = src->ebp; dst->esi = src->esi; dst->edi = src->edi;
    dst->df  = src->df;
}
WF_ALWAYS_INLINE void wf_gpr_put_regs_cpu(CPU * restrict dst, const FastGpr * restrict src) {
    dst->eax = src->eax; dst->ecx = src->ecx; dst->edx = src->edx; dst->ebx = src->ebx;
    dst->esp = src->esp; dst->ebp = src->ebp; dst->esi = src->esi; dst->edi = src->edi;
    dst->df  = src->df;
}

WF_ALWAYS_INLINE void wwise_load_xmm(FastXmm * restrict dst, const CPU * restrict src) {
    dst->xmm0 = fxmm_from_xmm(&src->xmm[0]);
    dst->xmm1 = fxmm_from_xmm(&src->xmm[1]);
    dst->xmm2 = fxmm_from_xmm(&src->xmm[2]);
    dst->xmm3 = fxmm_from_xmm(&src->xmm[3]);
    dst->xmm4 = fxmm_from_xmm(&src->xmm[4]);
    dst->xmm5 = fxmm_from_xmm(&src->xmm[5]);
    dst->xmm6 = fxmm_from_xmm(&src->xmm[6]);
    dst->xmm7 = fxmm_from_xmm(&src->xmm[7]);
}
WF_ALWAYS_INLINE void wwise_store_xmm(CPU * restrict dst, const FastXmm * restrict src) {
    fxmm_to_xmm(&dst->xmm[0], src->xmm0);
    fxmm_to_xmm(&dst->xmm[1], src->xmm1);
    fxmm_to_xmm(&dst->xmm[2], src->xmm2);
    fxmm_to_xmm(&dst->xmm[3], src->xmm3);
    fxmm_to_xmm(&dst->xmm[4], src->xmm4);
    fxmm_to_xmm(&dst->xmm[5], src->xmm5);
    fxmm_to_xmm(&dst->xmm[6], src->xmm6);
    fxmm_to_xmm(&dst->xmm[7], src->xmm7);
}

WF_ALWAYS_INLINE void wwise_load_fast(FastRegs * restrict dst, const CPU * restrict src) {
    wwise_load_gpr(&dst->g, src);
    wwise_load_xmm(&dst->x, src);
}
WF_ALWAYS_INLINE void wwise_store_fast(CPU * restrict dst, const FastRegs * restrict src) {
    wwise_store_gpr(dst, &src->g);
    wwise_store_xmm(dst, &src->x);
}

/* ---- Restrict-qualified 32-bit guest memory accessors (zero alias with FastRegs/CPU) ---- */
WF_ALWAYS_INLINE uint8_t  wf_rd8 (const uint8_t * restrict gm, uint32_t a) { return gm[(size_t)a]; }
WF_ALWAYS_INLINE uint16_t wf_rd16(const uint8_t * restrict gm, uint32_t a) { uint16_t v; memcpy(&v, gm + (size_t)a, 2); return v; }
WF_ALWAYS_INLINE uint32_t wf_rd32(const uint8_t * restrict gm, uint32_t a) { uint32_t v; memcpy(&v, gm + (size_t)a, 4); return v; }
WF_ALWAYS_INLINE uint64_t wf_rd64(const uint8_t * restrict gm, uint32_t a) { uint64_t v; memcpy(&v, gm + (size_t)a, 8); return v; }

WF_ALWAYS_INLINE void wf_wr8 (uint8_t * restrict gm, uint32_t a, uint8_t  v) { gm[(size_t)a] = v; }
WF_ALWAYS_INLINE void wf_wr16(uint8_t * restrict gm, uint32_t a, uint16_t v) { memcpy(gm + (size_t)a, &v, 2); }
WF_ALWAYS_INLINE void wf_wr32(uint8_t * restrict gm, uint32_t a, uint32_t v) { memcpy(gm + (size_t)a, &v, 4); }
WF_ALWAYS_INLINE void wf_wr64(uint8_t * restrict gm, uint32_t a, uint64_t v) { memcpy(gm + (size_t)a, &v, 8); }

WF_ALWAYS_INLINE float  wf_rdss(const uint8_t * restrict gm, uint32_t a) { float  f; memcpy(&f, gm + (size_t)a, 4); return f; }
WF_ALWAYS_INLINE double wf_rdsd(const uint8_t * restrict gm, uint32_t a) { double d; memcpy(&d, gm + (size_t)a, 8); return d; }
WF_ALWAYS_INLINE FXMM   wf_rdxm(const uint8_t * restrict gm, uint32_t a) { FXMM   x; memcpy(&x.v4f, gm + (size_t)a, 16); return x; }

WF_ALWAYS_INLINE void wf_wrss(uint8_t * restrict gm, uint32_t a, float  v) { memcpy(gm + (size_t)a, &v, 4); }
WF_ALWAYS_INLINE void wf_wrsd(uint8_t * restrict gm, uint32_t a, double v) { memcpy(gm + (size_t)a, &v, 8); }
WF_ALWAYS_INLINE void wf_wrxm(uint8_t * restrict gm, uint32_t a, FXMM   v) { memcpy(gm + (size_t)a, &v.v4f, 16); }

WF_ALWAYS_INLINE double wf_rdf32(const uint8_t * restrict gm, uint32_t a) { float   f; memcpy(&f, gm + (size_t)a, 4); return (double)f; }
WF_ALWAYS_INLINE double wf_rdf64(const uint8_t * restrict gm, uint32_t a) { double  d; memcpy(&d, gm + (size_t)a, 8); return d; }
WF_ALWAYS_INLINE double wf_rdi16(const uint8_t * restrict gm, uint32_t a) { int16_t i; memcpy(&i, gm + (size_t)a, 2); return (double)i; }
WF_ALWAYS_INLINE double wf_rdi32(const uint8_t * restrict gm, uint32_t a) { int32_t i; memcpy(&i, gm + (size_t)a, 4); return (double)i; }
WF_ALWAYS_INLINE double wf_rdi64(const uint8_t * restrict gm, uint32_t a) { int64_t i; memcpy(&i, gm + (size_t)a, 8); return (double)i; }

WF_ALWAYS_INLINE void wf_wrf32(uint8_t * restrict gm, uint32_t a, double v) { float   f = (float)v;           memcpy(gm + (size_t)a, &f, 4); }
WF_ALWAYS_INLINE void wf_wrf64(uint8_t * restrict gm, uint32_t a, double v) {                                 memcpy(gm + (size_t)a, &v, 8); }
WF_ALWAYS_INLINE void wf_wri16_cw(uint8_t * restrict gm, uint16_t cw, uint32_t a, double v) {
    double r = fpu_round_cw(cw, v);
    int16_t i = (r >= -32768.0 && r <= 32767.0) ? (int16_t)r : INT16_MIN;
    memcpy(gm + (size_t)a, &i, 2);
}
WF_ALWAYS_INLINE void wf_wri32_cw(uint8_t * restrict gm, uint16_t cw, uint32_t a, double v) {
    double r = fpu_round_cw(cw, v);
    int32_t i = (r >= -2147483648.0 && r <= 2147483647.0) ? (int32_t)r : INT32_MIN;
    memcpy(gm + (size_t)a, &i, 4);
}
WF_ALWAYS_INLINE void wf_wri64_cw(uint8_t * restrict gm, uint16_t cw, uint32_t a, double v) {
    double r = fpu_round_cw(cw, v);
    int64_t i = (r >= -9223372036854775808.0 && r < 9223372036854775808.0) ? (int64_t)r : INT64_MIN;
    memcpy(gm + (size_t)a, &i, 8);
}
#define wf_wri16(gm, a, v) wf_wri16_cw((gm), _c_orig->fpu_cw, (a), (v))
#define wf_wri32(gm, a, v) wf_wri32_cw((gm), _c_orig->fpu_cw, (a), (v))
#define wf_wri64(gm, a, v) wf_wri64_cw((gm), _c_orig->fpu_cw, (a), (v))
WF_ALWAYS_INLINE void wf_wri16_trunc(uint8_t * restrict gm, uint32_t a, double v) {
    double r = trunc(v);
    int16_t i = (r >= -32768.0 && r <= 32767.0) ? (int16_t)r : INT16_MIN;
    memcpy(gm + (size_t)a, &i, 2);
}
WF_ALWAYS_INLINE void wf_wri32_trunc(uint8_t * restrict gm, uint32_t a, double v) {
    double r = trunc(v);
    int32_t i = (r >= -2147483648.0 && r <= 2147483647.0) ? (int32_t)r : INT32_MIN;
    memcpy(gm + (size_t)a, &i, 4);
}
WF_ALWAYS_INLINE void wf_wri64_trunc(uint8_t * restrict gm, uint32_t a, double v) {
    double r = trunc(v);
    int64_t i = (r >= -9223372036854775808.0 && r < 9223372036854775808.0) ? (int64_t)r : INT64_MIN;
    memcpy(gm + (size_t)a, &i, 8);
}

/* ---- Stack helpers (take FastGpr * restrict so GPR-only & XMM functions share them) ---- */
WF_ALWAYS_INLINE void     wf_push32(FastGpr * restrict c, uint8_t * restrict gm, uint32_t v) { c->esp -= 4u; wf_wr32(gm, c->esp, v); }
WF_ALWAYS_INLINE uint32_t wf_pop32 (FastGpr * restrict c, const uint8_t * restrict gm)       { uint32_t v = wf_rd32(gm, c->esp); c->esp += 4u; return v; }
WF_ALWAYS_INLINE void     wf_push16(FastGpr * restrict c, uint8_t * restrict gm, uint16_t v) { c->esp -= 2u; wf_wr16(gm, c->esp, v); }
WF_ALWAYS_INLINE uint16_t wf_pop16 (FastGpr * restrict c, const uint8_t * restrict gm)       { uint16_t v = wf_rd16(gm, c->esp); c->esp += 2u; return v; }

/* ---- FastGpr Flag & Integer Arithmetic Helpers (identical semantics to cpu32.h) ---- */
WF_ALWAYS_INLINE uint32_t wf_sub(FastGpr * restrict c, uint32_t a, uint32_t b, int sz) {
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
WF_ALWAYS_INLINE uint32_t wf_add(FastGpr * restrict c, uint32_t a, uint32_t b, int sz) {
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
WF_ALWAYS_INLINE uint32_t wf_logicz(FastGpr * restrict c, uint32_t r, int sz) {
    uint32_t m = mask_sz(sz), s = sign_sz(sz);
    r &= m;
    c->cf = 0; c->of = 0;
    c->sf = (r & s) != 0;
    c->zf = (r == 0);
    c->pf = parity8((uint8_t)r);
    return r;
}
WF_ALWAYS_INLINE uint32_t wf_incs(FastGpr * restrict c, uint32_t a, int sz) {
    uint32_t keep = c->cf, r = wf_add(c, a, 1u, sz); c->cf = keep; return r;
}
WF_ALWAYS_INLINE uint32_t wf_decs(FastGpr * restrict c, uint32_t a, int sz) {
    uint32_t keep = c->cf, r = wf_sub(c, a, 1u, sz); c->cf = keep; return r;
}
WF_ALWAYS_INLINE uint32_t wf_adc(FastGpr * restrict c, uint32_t a, uint32_t b, int sz) {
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
WF_ALWAYS_INLINE uint32_t wf_sbb(FastGpr * restrict c, uint32_t a, uint32_t b, int sz) {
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
WF_ALWAYS_INLINE uint32_t wf_shl(FastGpr * restrict c, uint32_t v, uint32_t cnt, int sz) {
    uint32_t m = mask_sz(sz), s = sign_sz(sz); int w = sz * 8;
    v &= m; cnt &= 31u; if (!cnt) return v;
    uint32_t r = (cnt >= (uint32_t)w) ? 0u : ((v << cnt) & m);
    c->cf = (cnt <= (uint32_t)w) ? ((v >> (w - (int)cnt)) & 1u) : 0u;
    if (cnt == 1u) c->of = (((r & s) != 0) ^ c->cf);
    c->zf = (r == 0); c->sf = (r & s) != 0; c->pf = parity8((uint8_t)r);
    return r;
}
WF_ALWAYS_INLINE uint32_t wf_shr(FastGpr * restrict c, uint32_t v, uint32_t cnt, int sz) {
    uint32_t m = mask_sz(sz), s = sign_sz(sz); int w = sz * 8;
    v &= m; cnt &= 31u; if (!cnt) return v;
    c->cf = (cnt <= (uint32_t)w) ? ((v >> (cnt - 1u)) & 1u) : 0u;
    uint32_t r = (cnt >= (uint32_t)w) ? 0u : (v >> cnt);
    if (cnt == 1u) c->of = (v & s) != 0;
    c->zf = (r == 0); c->sf = (r & s) != 0; c->pf = parity8((uint8_t)r);
    return r;
}
WF_ALWAYS_INLINE uint32_t wf_sar(FastGpr * restrict c, uint32_t v, uint32_t cnt, int sz) {
    uint32_t m = mask_sz(sz), s = sign_sz(sz); int w = sz * 8;
    v &= m; cnt &= 31u; if (!cnt) return v;
    uint32_t neg = (v & s) != 0; uint32_t r;
    if (cnt >= (uint32_t)w) { c->cf = neg; r = neg ? m : 0u; }
    else { c->cf = (v >> (cnt - 1u)) & 1u; uint32_t ext = neg ? ((m << (w - (int)cnt)) & m) : 0u; r = ((v >> cnt) | ext) & m; }
    if (cnt == 1u) c->of = 0u;
    c->zf = (r == 0); c->sf = (r & s) != 0; c->pf = parity8((uint8_t)r);
    return r;
}
WF_ALWAYS_INLINE uint32_t wf_rol(FastGpr * restrict c, uint32_t v, uint32_t cnt, int sz) {
    uint32_t m = mask_sz(sz); int w = sz * 8;
    v &= m; cnt &= 31u; if (!cnt) return v;
    uint32_t rcnt = cnt % (uint32_t)w;
    uint32_t r = rcnt ? (((v << rcnt) | (v >> (w - (int)rcnt))) & m) : v;
    c->cf = r & 1u;
    if (cnt == 1u) c->of = (((r >> (w - 1)) & 1u) ^ c->cf);
    return r;
}
WF_ALWAYS_INLINE uint32_t wf_ror(FastGpr * restrict c, uint32_t v, uint32_t cnt, int sz) {
    uint32_t m = mask_sz(sz); int w = sz * 8;
    v &= m; cnt &= 31u; if (!cnt) return v;
    uint32_t rcnt = cnt % (uint32_t)w;
    uint32_t r = rcnt ? (((v >> rcnt) | (v << (w - (int)rcnt))) & m) : v;
    c->cf = (r >> (w - 1)) & 1u;
    if (cnt == 1u) c->of = (((r >> (w - 1)) & 1u) ^ ((r >> (w - 2)) & 1u));
    return r;
}
WF_ALWAYS_INLINE uint32_t wf_bsf(FastGpr * restrict c, uint32_t d, uint32_t s, int sz) {
    s &= mask_sz(sz); c->zf = (s == 0);
    if (s == 0) return d;
    return (uint32_t)__builtin_ctz(s);
}
WF_ALWAYS_INLINE uint32_t wf_bsr(FastGpr * restrict c, uint32_t d, uint32_t s, int sz) {
    s &= mask_sz(sz); c->zf = (s == 0);
    if (s == 0) return d;
    return (uint32_t)(31 - __builtin_clz(s));
}
WF_ALWAYS_INLINE void wf_do_sahf(FastGpr * restrict c, uint8_t ah) {
    c->cf = ah & 1u; c->pf = (ah >> 2) & 1u; c->af = (ah >> 4) & 1u;
    c->zf = (ah >> 6) & 1u; c->sf = (ah >> 7) & 1u;
}
WF_ALWAYS_INLINE void wf_sse_compare(FastGpr * restrict c, double a, double b) {
    c->of = 0; c->sf = 0; c->af = 0;
    if (a != a || b != b) { c->zf = 1; c->pf = 1; c->cf = 1; }
    else                  { c->zf = (a == b); c->pf = 0; c->cf = (a < b); }
}
/* Single-precision comiss/ucomiss avoiding float->double fcvt pairs */
WF_ALWAYS_INLINE void wf_sse_compare_f(FastGpr * restrict c, float a, float b) {
    c->of = 0; c->sf = 0; c->af = 0;
    if (a != a || b != b) { c->zf = 1; c->pf = 1; c->cf = 1; }
    else                  { c->zf = (a == b); c->pf = 0; c->cf = (a < b); }
}
WF_ALWAYS_INLINE int32_t wf_cvtt_i32_f(float v) {
    return (v >= -2147483648.0f && v < 2147483648.0f) ? (int32_t)v : (int32_t)0x80000000;
}
WF_ALWAYS_INLINE void wf_fcompare_eflags(FastGpr * restrict c, double a, double b) {
    c->of = c->sf = c->af = 0u;
    if      (a > b)  { c->zf = 0; c->pf = 0; c->cf = 0; }
    else if (a < b)  { c->zf = 0; c->pf = 0; c->cf = 1; }
    else if (a == b) { c->zf = 1; c->pf = 0; c->cf = 0; }
    else             { c->zf = 1; c->pf = 1; c->cf = 1; }
}
WF_ALWAYS_INLINE void wf_sse_load_ss(FXMM * restrict d, float v) {
    v4f32 z = { v, 0.0f, 0.0f, 0.0f };
    d->v4f = z;
}
WF_ALWAYS_INLINE void wf_sse_load_sd(FXMM * restrict d, double v) {
    d->u64[1] = 0;
    d->f64[0] = v;
}

/* ---- Portable 4-lane Shuffle Macro (lowers to single NEON uzp/zip/trn/ext/dup!) ---- */
#if defined(__clang__)
#define WF_SHUF4_V4U(d_v4u, s_v4u, i0, i1, i2, i3) \
    __builtin_shufflevector((d_v4u), (s_v4u), (i0), (i1), (i2), (i3))
#else
#define WF_SHUF4_V4U(d_v4u, s_v4u, i0, i1, i2, i3) \
    __builtin_shuffle((d_v4u), (s_v4u), (v4u32){ (uint32_t)(i0), (uint32_t)(i1), (uint32_t)(i2), (uint32_t)(i3) })
#endif

/* ---- Native 128-bit Vector SSE1/SSE2/SSE3 Helpers (NaN-exact on AArch64 NEON & x86_64) ---- */
WF_ALWAYS_INLINE FXMM wf_v4f_add(FXMM d, FXMM s) { FXMM r; r.v4f = d.v4f + s.v4f; return r; }
WF_ALWAYS_INLINE FXMM wf_v4f_sub(FXMM d, FXMM s) { FXMM r; r.v4f = d.v4f - s.v4f; return r; }
WF_ALWAYS_INLINE FXMM wf_v4f_mul(FXMM d, FXMM s) { FXMM r; r.v4f = d.v4f * s.v4f; return r; }
WF_ALWAYS_INLINE FXMM wf_v4f_div(FXMM d, FXMM s) { FXMM r; r.v4f = d.v4f / s.v4f; return r; }
WF_ALWAYS_INLINE FXMM wf_v4f_addsub(FXMM d, FXMM s) {
    FXMM r;
    const v4f32 sign = { -1.0f, 1.0f, -1.0f, 1.0f };
    r.v4f = d.v4f + s.v4f * sign;
    return r;
}
WF_ALWAYS_INLINE FXMM wf_v4f_sqrt(FXMM s) {
    FXMM r;
#if defined(__aarch64__)
    r.v4f = (v4f32)vsqrtq_f32((float32x4_t)s.v4f);
#else
    for (int i = 0; i < 4; ++i) r.f32[i] = sqrtf(s.f32[i]);
#endif
    return r;
}
WF_ALWAYS_INLINE FXMM wf_v4f_min(FXMM d, FXMM s) {
    FXMM r;
#if defined(__aarch64__)
    /* Exact x86 minps semantics: (d < s) ? d : s (even for NaN / -0.0) */
    r.v4f = (v4f32)vbslq_f32(vcltq_f32((float32x4_t)d.v4f, (float32x4_t)s.v4f),
                             (float32x4_t)d.v4f, (float32x4_t)s.v4f);
#else
    for (int i = 0; i < 4; ++i) r.f32[i] = (d.f32[i] < s.f32[i]) ? d.f32[i] : s.f32[i];
#endif
    return r;
}
WF_ALWAYS_INLINE FXMM wf_v4f_max(FXMM d, FXMM s) {
    FXMM r;
#if defined(__aarch64__)
    /* Exact x86 maxps semantics: (d > s) ? d : s (even for NaN / -0.0) */
    r.v4f = (v4f32)vbslq_f32(vcgtq_f32((float32x4_t)d.v4f, (float32x4_t)s.v4f),
                             (float32x4_t)d.v4f, (float32x4_t)s.v4f);
#else
    for (int i = 0; i < 4; ++i) r.f32[i] = (d.f32[i] > s.f32[i]) ? d.f32[i] : s.f32[i];
#endif
    return r;
}
WF_ALWAYS_INLINE FXMM wf_v4f_cmple(FXMM d, FXMM s) {
    FXMM r;
#if defined(__aarch64__)
    r.v4u = (v4u32)vcleq_f32((float32x4_t)d.v4f, (float32x4_t)s.v4f);
#else
    for (int i = 0; i < 4; ++i) r.u32[i] = (d.f32[i] <= s.f32[i]) ? 0xFFFFFFFFu : 0u;
#endif
    return r;
}
WF_ALWAYS_INLINE uint32_t wf_v4u_movmsk(FXMM s) {
#if defined(__aarch64__)
    static const uint32x4_t k_bits = { 1u, 2u, 4u, 8u };
    uint32x4_t signs = vshrq_n_u32((uint32x4_t)s.v4u, 31);
    return vaddvq_u32(vmulq_u32(signs, k_bits));
#else
    return ((s.u32[0] >> 31) & 1u) | (((s.u32[1] >> 31) & 1u) << 1) |
           (((s.u32[2] >> 31) & 1u) << 2) | (((s.u32[3] >> 31) & 1u) << 3);
#endif
}
WF_ALWAYS_INLINE FXMM wf_v4f_cvtdq2ps(FXMM s) {
    FXMM r;
#if defined(__aarch64__)
    r.v4f = (v4f32)vcvtq_f32_s32((int32x4_t)s.v4i);
#else
    for (int i = 0; i < 4; ++i) r.f32[i] = (float)s.i32[i];
#endif
    return r;
}
WF_ALWAYS_INLINE FXMM wf_v4i_cvtps2dq(FXMM s) {
    FXMM r;
#if defined(__aarch64__)
    float32x4_t vf = (float32x4_t)s.v4f;
    uint32x4_t ok = vandq_u32(vcgeq_f32(vf, vdupq_n_f32(-2147483648.0f)),
                              vcltq_f32(vf, vdupq_n_f32(2147483648.0f)));
    r.v4i = (v4i32)vbslq_s32(ok, vcvtnq_s32_f32(vf), vdupq_n_s32((int32_t)0x80000000));
#else
    for (int i = 0; i < 4; ++i) r.i32[i] = sse_cvtt_i32(nearbyintf(s.f32[i]));
#endif
    return r;
}
WF_ALWAYS_INLINE FXMM wf_v8i16_packssdw(FXMM d, FXMM s) {
    FXMM r;
#if defined(__aarch64__)
    int16x4_t lo = vqmovn_s32((int32x4_t)d.v4i);
    int16x4_t hi = vqmovn_s32((int32x4_t)s.v4i);
    r.v8i = (v8i16)vcombine_s16(lo, hi);
#else
    for (int i = 0; i < 4; ++i) r.i16[i]     = sse_sat_i16(d.i32[i]);
    for (int i = 0; i < 4; ++i) r.i16[i + 4] = sse_sat_i16(s.i32[i]);
#endif
    return r;
}
WF_ALWAYS_INLINE FXMM wf_v8i16_cmpgt(FXMM d, FXMM s) {
    FXMM r;
#if defined(__aarch64__)
    r.v8u = (v8u16)vcgtq_s16((int16x8_t)d.v8i, (int16x8_t)s.v8i);
#else
    for (int i = 0; i < 8; ++i) r.u16[i] = (d.i16[i] > s.i16[i]) ? (uint16_t)0xFFFFu : 0u;
#endif
    return r;
}
WF_ALWAYS_INLINE FXMM wf_v8u16_zip_lo(FXMM d, FXMM s) {
    FXMM r;
#if defined(__aarch64__)
    r.v8u = (v8u16)vzip1q_u16((uint16x8_t)d.v8u, (uint16x8_t)s.v8u);
#else
    r.u16[0] = d.u16[0]; r.u16[1] = s.u16[0]; r.u16[2] = d.u16[1]; r.u16[3] = s.u16[1];
    r.u16[4] = d.u16[2]; r.u16[5] = s.u16[2]; r.u16[6] = d.u16[3]; r.u16[7] = s.u16[3];
#endif
    return r;
}
WF_ALWAYS_INLINE FXMM wf_v8u16_zip_hi(FXMM d, FXMM s) {
    FXMM r;
#if defined(__aarch64__)
    r.v8u = (v8u16)vzip2q_u16((uint16x8_t)d.v8u, (uint16x8_t)s.v8u);
#else
    r.u16[0] = d.u16[4]; r.u16[1] = s.u16[4]; r.u16[2] = d.u16[5]; r.u16[3] = s.u16[5];
    r.u16[4] = d.u16[6]; r.u16[5] = s.u16[6]; r.u16[6] = d.u16[7]; r.u16[7] = s.u16[7];
#endif
    return r;
}
WF_ALWAYS_INLINE FXMM wf_v4i_sra(FXMM d, unsigned n) {
    FXMM r;
    unsigned s = (n > 31u) ? 31u : n;
#if defined(__aarch64__)
    r.v4i = (v4i32)vshlq_s32((int32x4_t)d.v4i, vdupq_n_s32(-(int32_t)s));
#else
    for (int i = 0; i < 4; ++i) r.i32[i] = d.i32[i] >> s;
#endif
    return r;
}
WF_ALWAYS_INLINE FXMM wf_v4u_sll(FXMM d, unsigned n) {
    FXMM r;
    if (n > 31u) { r.v4u = (v4u32){0u, 0u, 0u, 0u}; return r; }
#if defined(__aarch64__)
    r.v4u = (v4u32)vshlq_u32((uint32x4_t)d.v4u, vdupq_n_s32((int32_t)n));
#else
    for (int i = 0; i < 4; ++i) r.u32[i] = d.u32[i] << n;
#endif
    return r;
}
WF_ALWAYS_INLINE FXMM wf_v16u8_sll(FXMM d, unsigned n) {
    FXMM r;
    if (n >= 16u) { r.v4u = (v4u32){0u, 0u, 0u, 0u}; return r; }
    for (int i = 0; i < 16; ++i) r.u8[i] = (i >= (int)n) ? d.u8[i - (int)n] : 0u;
    return r;
}
WF_ALWAYS_INLINE FXMM wf_v4u_zero(void) { FXMM r; r.v4u = (v4u32){0u, 0u, 0u, 0u}; return r; }
WF_ALWAYS_INLINE FXMM wf_v4u_xor(FXMM d, FXMM s) { FXMM r; r.v4u = d.v4u ^ s.v4u; return r; }
WF_ALWAYS_INLINE FXMM wf_v4u_and(FXMM d, FXMM s) { FXMM r; r.v4u = d.v4u & s.v4u; return r; }
WF_ALWAYS_INLINE FXMM wf_v4u_or (FXMM d, FXMM s) { FXMM r; r.v4u = d.v4u | s.v4u; return r; }

/* ---- MMX NEON Helpers (unlocks L_01EFDF10/L_01EFDFA0/L_01EFE2F3/L_01F00330) ---- */
WF_ALWAYS_INLINE void wf_mm_cvtpi2ps(FXMM * restrict d, uint64_t mm_u64) {
#if defined(__aarch64__)
    int32x2_t iv = vreinterpret_s32_u64(vcreate_u64(mm_u64));
    float32x2_t fv = vcvt_f32_s32(iv);
    float32x4_t dv = (float32x4_t)d->v4f;
    d->v4f = (v4f32)vcombine_f32(fv, vget_high_f32(dv));
#else
    MMX m; m.u64 = mm_u64;
    d->f32[0] = (float)m.i32[0];
    d->f32[1] = (float)m.i32[1];
#endif
}
WF_ALWAYS_INLINE uint64_t wf_mm_cvtps2pi(FXMM s) {
#if defined(__aarch64__)
    float32x2_t vf = vget_low_f32((float32x4_t)s.v4f);
    uint32x2_t ok = vand_u32(vcge_f32(vf, vdup_n_f32(-2147483648.0f)),
                             vclt_f32(vf, vdup_n_f32(2147483648.0f)));
    int32x2_t iv = vbsl_s32(ok, vcvtn_s32_f32(vf), vdup_n_s32((int32_t)0x80000000));
    return vget_lane_u64(vreinterpret_u64_s32(iv), 0);
#else
    MMX m;
    m.i32[0] = sse_cvtt_i32(nearbyintf(s.f32[0]));
    m.i32[1] = sse_cvtt_i32(nearbyintf(s.f32[1]));
    return m.u64;
#endif
}
WF_ALWAYS_INLINE uint64_t wf_mm_packssdw(uint64_t d_u64, uint64_t s_u64) {
#if defined(__aarch64__)
    int32x4_t comb = vcombine_s32(vreinterpret_s32_u64(vcreate_u64(d_u64)),
                                  vreinterpret_s32_u64(vcreate_u64(s_u64)));
    int16x4_t res = vqmovn_s32(comb);
    return vget_lane_u64(vreinterpret_u64_s16(res), 0);
#else
    MMX d, s, r; d.u64 = d_u64; s.u64 = s_u64;
    r.i16[0] = sse_sat_i16(d.i32[0]); r.i16[1] = sse_sat_i16(d.i32[1]);
    r.i16[2] = sse_sat_i16(s.i32[0]); r.i16[3] = sse_sat_i16(s.i32[1]);
    return r.u64;
#endif
}
WF_ALWAYS_INLINE uint64_t wf_mm_cmpgtw(uint64_t d_u64, uint64_t s_u64) {
#if defined(__aarch64__)
    uint16x4_t res = vcgt_s16(vreinterpret_s16_u64(vcreate_u64(d_u64)),
                              vreinterpret_s16_u64(vcreate_u64(s_u64)));
    return vget_lane_u64(vreinterpret_u64_u16(res), 0);
#else
    MMX d, s, r; d.u64 = d_u64; s.u64 = s_u64;
    for (int i = 0; i < 4; ++i) r.u16[i] = (d.i16[i] > s.i16[i]) ? (uint16_t)0xFFFFu : 0u;
    return r.u64;
#endif
}
WF_ALWAYS_INLINE uint64_t wf_mm_zip_lo_w(uint64_t d_u64, uint64_t s_u64) {
#if defined(__aarch64__)
    uint16x4_t res = vzip1_u16(vreinterpret_u16_u64(vcreate_u64(d_u64)),
                               vreinterpret_u16_u64(vcreate_u64(s_u64)));
    return vget_lane_u64(vreinterpret_u64_u16(res), 0);
#else
    MMX d, s, r; d.u64 = d_u64; s.u64 = s_u64;
    r.u16[0] = d.u16[0]; r.u16[1] = s.u16[0]; r.u16[2] = d.u16[1]; r.u16[3] = s.u16[1];
    return r.u64;
#endif
}
WF_ALWAYS_INLINE uint64_t wf_mm_zip_hi_w(uint64_t d_u64, uint64_t s_u64) {
#if defined(__aarch64__)
    uint16x4_t res = vzip2_u16(vreinterpret_u16_u64(vcreate_u64(d_u64)),
                               vreinterpret_u16_u64(vcreate_u64(s_u64)));
    return vget_lane_u64(vreinterpret_u64_u16(res), 0);
#else
    MMX d, s, r; d.u64 = d_u64; s.u64 = s_u64;
    r.u16[0] = d.u16[2]; r.u16[1] = s.u16[2]; r.u16[2] = d.u16[3]; r.u16[3] = s.u16[3];
    return r.u64;
#endif
}
WF_ALWAYS_INLINE uint64_t wf_mm_srad(uint64_t d_u64, unsigned n) {
    MMX d; d.u64 = d_u64;
    unsigned s = (n > 31u) ? 31u : n;
    d.i32[0] >>= s; d.i32[1] >>= s;
    return d.u64;
}
WF_ALWAYS_INLINE uint64_t wf_mm_slld(uint64_t d_u64, unsigned n) {
    if (n > 31u) return 0ULL;
    MMX d; d.u64 = d_u64;
    d.u32[0] <<= n; d.u32[1] <<= n;
    return d.u64;
}

/* ---- Inline Hot CRT Thunks (avoid cross-TU dispatch + register spill in Vorbis/FX) ---- */
WF_ALWAYS_INLINE void wf_crt_memset(FastGpr * restrict c, uint8_t * restrict gm) {
    uint32_t d = wf_rd32(gm, c->esp + 4u);
    uint32_t v = wf_rd32(gm, c->esp + 8u);
    uint32_t n = wf_rd32(gm, c->esp + 12u);
    if (d && n) memset(gm + (size_t)d, (int)(v & 0xFFu), (size_t)n);
    c->eax = d;
    c->esp += 4u;
}
WF_ALWAYS_INLINE void wf_crt_memcpy(FastGpr * restrict c, uint8_t * restrict gm) {
    uint32_t d = wf_rd32(gm, c->esp + 4u);
    uint32_t s = wf_rd32(gm, c->esp + 8u);
    uint32_t n = wf_rd32(gm, c->esp + 12u);
    if (d && s && n) memmove(gm + (size_t)d, gm + (size_t)s, (size_t)n);
    c->eax = d;
    c->esp += 4u;
}
WF_ALWAYS_INLINE void wf_crt_CIpow(FastGpr * restrict c, CPU * restrict _c_orig) {
    double e = fpop(_c_orig);
    double *b = fst(_c_orig, 0);
    *b = pow(*b, e);
    c->esp += 4u;
}
WF_ALWAYS_INLINE void wf_crt_CIacos(FastGpr * restrict c, CPU * restrict _c_orig) {
    double *b = fst(_c_orig, 0);
    *b = acos(*b);
    c->esp += 4u;
}
WF_ALWAYS_INLINE void wf_crt_floor(FastGpr * restrict c, CPU * restrict _c_orig, const uint8_t * restrict gm) {
    double x = wf_rdsd(gm, c->esp + 4u);
    fpush(_c_orig, floor(x));
    c->esp += 4u;
}
WF_ALWAYS_INLINE void wf_crt_ftol2_sse(FastGpr * restrict c, CPU * restrict _c_orig, const uint8_t * restrict gm) {
    double v = fpop(_c_orig);
    if (WF_LIKELY(wf_rd32(gm, 0x02C1F608u) != 0u)) {
        c->eax = (uint32_t)sse_cvtt_i32(v);
    } else {
        int64_t iv = (int64_t)trunc(v);
        c->eax = (uint32_t)iv;
        c->edx = (uint32_t)((uint64_t)iv >> 32);
    }
    c->esp += 4u;
}
WF_ALWAYS_INLINE void wf_crt_alloca16(FastGpr * restrict c, uint8_t * restrict gm) {
    uint32_t ret = wf_rd32(gm, c->esp);
    uint32_t target = (c->esp + 4u - c->eax) & ~15u;
    wf_wr32(gm, target - 4u, ret);
    c->esp = target;
    c->eax = ret;
}

/* =========================================================================
 * Verified Bit-Exact Native C + ARM64 NEON Kernels for Hottest Wwise DSP
 * ========================================================================= */

/* 1. AkVorbis Bitreader: oggpack_look (L_01F49100), oggpack_adv (L_01F49180), oggpack_read (L_01F491A0) */
WF_ALWAYS_INLINE uint32_t wf_oggpack_look_raw(const uint8_t * restrict gm, uint32_t b_va, int32_t bits) {
    int32_t  endbit  = (int32_t)wf_rd32(gm, b_va);
    uint32_t ptr_va  = wf_rd32(gm, b_va + 4u);
    int32_t  storage = (int32_t)wf_rd32(gm, b_va + 8u);
    const uint8_t *p = gm + (size_t)ptr_va;
    uint32_t mask;
    if (WF_LIKELY((uint32_t)bits <= 32u)) {
        mask = (bits == 32) ? 0xFFFFFFFFu : ((1u << (uint32_t)bits) - 1u);
    } else {
        mask = wf_rd32(gm, 0x02A4E810u + (uint32_t)bits * 4u);
    }
    if (WF_LIKELY(storage >= 8 && (uint32_t)endbit < 8u)) {
        uint64_t w;
        memcpy(&w, p, 8);
        return (uint32_t)(w >> (uint32_t)endbit) & mask;
    }
    int32_t total = bits + endbit;
    uint32_t ret = (uint32_t)p[0] >> (uint32_t)(endbit & 31);
    if (total > 8) {
        ret |= (uint32_t)p[1] << (uint32_t)((8 - endbit) & 31);
        if (total > 16) {
            ret |= (uint32_t)p[2] << (uint32_t)((16 - endbit) & 31);
            if (total > 24) {
                ret |= (uint32_t)p[3] << (uint32_t)((24 - endbit) & 31);
                if (total > 32 && endbit != 0) {
                    ret |= (uint32_t)p[4] << (uint32_t)((32 - endbit) & 31);
                }
            }
        }
    }
    return ret & mask;
}
WF_ALWAYS_INLINE void wf_oggpack_adv_raw(uint8_t * restrict gm, uint32_t b_va, int32_t bits) {
    int32_t total = bits + (int32_t)wf_rd32(gm, b_va);
    int32_t bytes = total >> 3;
    wf_wr32(gm, b_va,      (uint32_t)(total & 7));
    wf_wr32(gm, b_va + 4u, wf_rd32(gm, b_va + 4u) + (uint32_t)bytes);
    wf_wr32(gm, b_va + 8u, wf_rd32(gm, b_va + 8u) - (uint32_t)bytes);
}
WF_ALWAYS_INLINE void wf_native_oggpack_look(FastGpr * restrict c, const uint8_t * restrict gm) {
    uint32_t b_va = wf_rd32(gm, c->esp + 4u);
    int32_t  bits = (int32_t)wf_rd32(gm, c->esp + 8u);
    c->eax = wf_oggpack_look_raw(gm, b_va, bits);
    c->esp += 4u;
}
WF_ALWAYS_INLINE void wf_native_oggpack_adv(FastGpr * restrict c, uint8_t * restrict gm) {
    uint32_t b_va = wf_rd32(gm, c->esp + 4u);
    int32_t  bits = (int32_t)wf_rd32(gm, c->esp + 8u);
    wf_oggpack_adv_raw(gm, b_va, bits);
    c->esp += 4u;
}
WF_ALWAYS_INLINE void wf_native_oggpack_read(FastGpr * restrict c, uint8_t * restrict gm) {
    uint32_t b_va = wf_rd32(gm, c->esp + 4u);
    int32_t  bits = (int32_t)wf_rd32(gm, c->esp + 8u);
    c->eax = wf_oggpack_look_raw(gm, b_va, bits);
    wf_oggpack_adv_raw(gm, b_va, bits);
    c->esp += 4u;
}

/* 2. AkVorbis Huffman Tree Decode: decode_packed_entry_number (L_01F4B170)
 * Custom MSVC /GL ABI: book_va = c->eax, b_va = [esp+4], returns entry in c->eax, c->esp += 4. */
WF_ALWAYS_INLINE void wf_native_vorbis_decode_entry(FastGpr * restrict c, uint8_t * restrict gm) {
    uint32_t book_va    = c->eax;
    uint32_t b_va       = wf_rd32(gm, c->esp + 4u);
    int32_t  max_len    = (int32_t)wf_rd32(gm, book_va + 0x0Cu);
    uint32_t tbl_va     = wf_rd32(gm, book_va + 0x10u);
    uint32_t dec_method = wf_rd32(gm, book_va + 0x14u);
    uint32_t dec_nodeb  = wf_rd32(gm, book_va + 0x18u);

    int32_t  chase = (int32_t)wf_oggpack_look_raw(gm, b_va, max_len);
    uint32_t bit   = (uint32_t)chase & 1u;
    uint32_t node  = 0u;
    int32_t  i     = 0;

    if (dec_method == 1u) {
        const uint8_t * restrict t = gm + (size_t)tbl_va;
        if (dec_nodeb == 1u) {
            while (i < max_len) {
                node = (uint32_t)t[node * 2u + bit];
                if (node & 0x80u) break;
                chase >>= 1;
                bit = (uint32_t)chase & 1u;
                i++;
            }
            node &= 0x7Fu;
        } else {
            while (i < max_len) {
                uint32_t v = (uint32_t)t[node + bit];
                if (v & 0x80u) {
                    uint32_t off = (bit && !(t[node] & 0x80u)) ? 0u : 1u;
                    node = (v << 8) | (uint32_t)t[node + bit + off + 1u];
                    break;
                }
                chase >>= 1;
                bit = (uint32_t)chase & 1u;
                i++;
                node = v;
            }
            node &= 0x7FFFu;
        }
    } else if (dec_method == 2u) {
        const uint8_t * restrict t = gm + (size_t)tbl_va;
        if (dec_nodeb == 1u) {
            while (i < max_len) {
                uint16_t v;
                memcpy(&v, t + (size_t)(node * 2u + bit) * 2u, 2);
                node = (uint32_t)v;
                if (node & 0x8000u) break;
                chase >>= 1;
                bit = (uint32_t)chase & 1u;
                i++;
            }
            node &= 0x7FFFu;
        } else {
            while (i < max_len) {
                uint16_t v;
                memcpy(&v, t + (size_t)(node + bit) * 2u, 2);
                if (v & 0x8000u) {
                    uint32_t off = 1u;
                    if (bit) {
                        uint16_t n0;
                        memcpy(&n0, t + (size_t)node * 2u, 2);
                        if (!(n0 & 0x8000u)) off = 0u;
                    }
                    uint16_t lo;
                    memcpy(&lo, t + (size_t)(node + bit + off + 1u) * 2u, 2);
                    node = ((uint32_t)v << 16) | (uint32_t)lo;
                    break;
                }
                chase >>= 1;
                bit = (uint32_t)chase & 1u;
                i++;
                node = (uint32_t)v;
            }
            node &= 0x7FFFFFFFu;
        }
    } else {
        const uint8_t * restrict t = gm + (size_t)tbl_va;
        while (i < max_len) {
            uint32_t v;
            memcpy(&v, t + (size_t)(node * 2u + bit) * 4u, 4);
            node = v;
            if (node & 0x80000000u) break;
            chase >>= 1;
            bit = (uint32_t)chase & 1u;
            i++;
        }
        node &= 0x7FFFFFFFu;
    }

    wf_oggpack_adv_raw(gm, b_va, i + 1);
    c->eax = node;
    c->esp += 4u;
}

/* 3. AkVorbis Floor1 Curve Synthesis & Spectral Multiply: floor1_inverse2 (L_01F49D20) */
static inline void wf_native_vorbis_floor1_inv2(FastGpr * restrict c, uint8_t * restrict gm) {
    uint32_t vd_va   = wf_rd32(gm, c->esp + 4u);
    uint32_t look_va = wf_rd32(gm, c->esp + 8u);
    uint32_t memo_va = wf_rd32(gm, c->esp + 12u);
    uint32_t out_va  = wf_rd32(gm, c->esp + 16u);

    int32_t  W     = (int32_t)wf_rd32(gm, vd_va + 0x50u);
    uint32_t bs_va = wf_rd32(gm, vd_va + 0x10u);
    int32_t  n     = (int32_t)wf_rd32(gm, bs_va + (uint32_t)W * 4u) / 2;

    if (!memo_va) {
        if (n > 0) memset(gm + (size_t)out_va, 0, (size_t)n * 4u);
        c->eax = 0u;
        c->esp += 4u;
        return;
    }

    int32_t  mult  = (int32_t)wf_rd32(gm, look_va + 0x20u);
    int32_t  posts = (int32_t)wf_rd32(gm, look_va + 0x1Cu);
    const int8_t  * restrict fwd_idx = (const int8_t *)(gm + (size_t)wf_rd32(gm, look_va + 0x0Cu));
    const uint8_t * restrict x_tbl   = gm + (size_t)wf_rd32(gm, look_va + 0x08u);
    const float   * restrict fl_tbl  = (const float *)(gm + 0x02A4F208u);
    uint8_t       * restrict out_p   = gm + (size_t)out_va;

    int32_t hx = 0;
    int32_t hy = (int32_t)wf_rd32(gm, memo_va) * mult;

    for (int32_t i = 1; i < posts; ++i) {
        int32_t idx = (int32_t)fwd_idx[i];
        uint32_t raw_y = wf_rd32(gm, memo_va + (uint32_t)idx * 4u);
        if ((raw_y & 0x7FFFu) == raw_y) {
            int32_t ly = (int32_t)raw_y * mult;
            uint16_t lx16;
            memcpy(&lx16, x_tbl + (size_t)idx * 2u, 2);
            int32_t lx = (int32_t)lx16;

            int32_t dy = ly - hy;
            int32_t ady = dy < 0 ? -dy : dy;
            int32_t dx = lx - hx;
            int32_t base = dy / dx;
            int32_t sy = (dy < 0) ? (base - 1) : (base + 1);
            int32_t abase = base * dx;
            if (abase < 0) abase = -abase;
            int32_t ady_rem = ady - abase;
            int32_t y = hy;
            int32_t err = 0;

            /* First point x = hx */
            {
                int32_t iv;
                memcpy(&iv, out_p + (size_t)hx * 4u, 4);
                float fv = (float)iv * fl_tbl[y];
                memcpy(out_p + (size_t)hx * 4u, &fv, 4);
            }
            int32_t x = hx + 1;
#if defined(__aarch64__)
            for (; x + 4 <= lx; x += 4) {
                int32_t y0, y1, y2, y3;
                err += ady_rem; if (err >= dx) { err -= dx; y += sy; } else { y += base; } y0 = y;
                err += ady_rem; if (err >= dx) { err -= dx; y += sy; } else { y += base; } y1 = y;
                err += ady_rem; if (err >= dx) { err -= dx; y += sy; } else { y += base; } y2 = y;
                err += ady_rem; if (err >= dx) { err -= dx; y += sy; } else { y += base; } y3 = y;
                int32x4_t iv;
                memcpy(&iv, out_p + (size_t)x * 4u, 16);
                float32x4_t mult4 = { fl_tbl[y0], fl_tbl[y1], fl_tbl[y2], fl_tbl[y3] };
                float32x4_t res4 = vmulq_f32(vcvtq_f32_s32(iv), mult4);
                memcpy(out_p + (size_t)x * 4u, &res4, 16);
            }
#endif
            for (; x < lx; ++x) {
                err += ady_rem;
                if (err >= dx) { err -= dx; y += sy; } else { y += base; }
                int32_t iv;
                memcpy(&iv, out_p + (size_t)x * 4u, 4);
                float fv = (float)iv * fl_tbl[y];
                memcpy(out_p + (size_t)x * 4u, &fv, 4);
            }
            hx = lx;
            hy = ly;
        }
    }
    c->eax = 1u;
    c->esp += 4u;
}

/* 4. AkVorbis Overlap-Add & Windowing: mdct_unroll_lap (L_01F48830) */
WF_ALWAYS_INLINE int16_t wf_ola_clamp_i16(float x) {
    int32_t iv = wf_cvtt_i32_f(x);
    if (iv < -32768) return (int16_t)-32768;
    if (iv >  32767) return (int16_t) 32767;
    return (int16_t)iv;
}
static inline void wf_native_vorbis_ola(FastGpr * restrict c, uint8_t * restrict gm) {
    int32_t  n0     = (int32_t)wf_rd32(gm, c->esp + 0x04u);
    int32_t  n1     = (int32_t)wf_rd32(gm, c->esp + 0x08u);
    int32_t  lW     = (int32_t)wf_rd32(gm, c->esp + 0x0Cu);
    int32_t  W      = (int32_t)wf_rd32(gm, c->esp + 0x10u);
    uint32_t in_va  = wf_rd32(gm, c->esp + 0x14u);
    uint32_t r_va   = wf_rd32(gm, c->esp + 0x18u);
    uint32_t w0_va  = wf_rd32(gm, c->esp + 0x1Cu);
    uint32_t w1_va  = wf_rd32(gm, c->esp + 0x20u);
    uint32_t out_va = wf_rd32(gm, c->esp + 0x24u);
    int32_t  step   = (int32_t)wf_rd32(gm, c->esp + 0x28u);
    int32_t  start  = (int32_t)wf_rd32(gm, c->esp + 0x2Cu);
    int32_t  end    = (int32_t)wf_rd32(gm, c->esp + 0x30u);

    uint32_t l_va    = in_va + (uint32_t)(((W && lW) ? n1 : n0) >> 1) * 4u;
    uint32_t r_ptr   = r_va  + (uint32_t)((lW ? n1 : n0) >> 2) * 4u;
    uint32_t wR_va   = (W && lW) ? (w1_va + (uint32_t)(n1 >> 1) * 4u)
                                 : (w0_va + (uint32_t)(n0 >> 1) * 4u);
    uint32_t wL_va   = (W && lW) ? w1_va : w0_va;
    int32_t  preLap  = (lW && !W) ? ((n1 >> 2) - (n0 >> 2)) : 0;
    int32_t  halfLap = ((lW && W) ? n1 : n0) >> 2;
    int32_t  postLap = (!lW && W) ? ((n1 >> 2) - (n0 >> 2)) : 0;

    const float k_pos =  0.001953125f; /* [0x0236ADBC] = 1/512 */
    const float k_neg = -0.001953125f; /* [0x02791E30] = -1/512 */
    uint32_t out_cur  = out_va;
    uint32_t out_step = (uint32_t)step * 2u;

    /* Phase 1: preLap (r descending) */
    if (preLap != 0) {
        int32_t e = (end < preLap) ? end : preLap;
        int32_t s = (start < preLap) ? start : preLap;
        start -= s;
        end   -= e;
        uint32_t p_end = r_ptr - (uint32_t)e * 4u;
        r_ptr -= (uint32_t)s * 4u;
        while (r_ptr > p_end) {
            r_ptr -= 4u;
            wf_wr16(gm, out_cur, (uint16_t)wf_ola_clamp_i16(wf_rdss(gm, r_ptr) * k_pos));
            out_cur += out_step;
        }
    }

    /* Phase 2: first halfLap (l desc by 8, r desc by 4, wR desc by 4, wL asc by 4) */
    {
        int32_t e = (end < halfLap) ? end : halfLap;
        int32_t s = (start < halfLap) ? start : halfLap;
        start -= s;
        end   -= e;
        uint32_t p_end = r_ptr - (uint32_t)e * 4u;
        r_ptr -= (uint32_t)s * 4u;
        wR_va -= (uint32_t)s * 4u;
        l_va  -= (uint32_t)s * 8u;
        wL_va += (uint32_t)s * 4u;
#if defined(__aarch64__)
        if (r_ptr > p_end) {
            uint32_t cnt = (r_ptr - p_end) >> 2;
            const float32x4_t vpos = vdupq_n_f32(k_pos);
            const float32x4_t vmin = vdupq_n_f32(-2147483648.0f);
            const float32x4_t vmax = vdupq_n_f32( 2147483648.0f);
            while (cnt >= 4u) {
                r_ptr -= 16u; wR_va -= 16u; l_va -= 32u;
                float32x4_t vr  = vrev64q_f32(vld1q_f32((const float *)(gm + (size_t)r_ptr)));
                vr = vextq_f32(vr, vr, 2);
                float32x4_t vwr = vrev64q_f32(vld1q_f32((const float *)(gm + (size_t)wR_va)));
                vwr = vextq_f32(vwr, vwr, 2);
                float32x4x2_t vl2 = vld2q_f32((const float *)(gm + (size_t)l_va));
                float32x4_t vl  = vrev64q_f32(vl2.val[0]);
                vl = vextq_f32(vl, vl, 2);
                float32x4_t vwl = vld1q_f32((const float *)(gm + (size_t)wL_va));
                wL_va += 16u;
                float32x4_t val = vmulq_f32(vaddq_f32(vmulq_f32(vl, vwl), vmulq_f32(vwr, vr)), vpos);
                uint32x4_t ok = vandq_u32(vcgeq_f32(val, vmin), vcltq_f32(val, vmax));
                int32x4_t iv = vbslq_s32(ok, vcvtq_s32_f32(val), vdupq_n_s32((int32_t)0x80000000));
                int16x4_t s16 = vqmovn_s32(iv);
                if (step == 1) {
                    memcpy(gm + (size_t)out_cur, &s16, 8);
                    out_cur += 8u;
                } else {
                    wf_wr16(gm, out_cur + 0u * out_step, (uint16_t)vget_lane_s16(s16, 0));
                    wf_wr16(gm, out_cur + 1u * out_step, (uint16_t)vget_lane_s16(s16, 1));
                    wf_wr16(gm, out_cur + 2u * out_step, (uint16_t)vget_lane_s16(s16, 2));
                    wf_wr16(gm, out_cur + 3u * out_step, (uint16_t)vget_lane_s16(s16, 3));
                    out_cur += 4u * out_step;
                }
                cnt -= 4u;
            }
        }
#endif
        while (r_ptr > p_end) {
            wR_va -= 4u; l_va -= 8u; r_ptr -= 4u;
            float val = (wf_rdss(gm, l_va) * wf_rdss(gm, wL_va) +
                         wf_rdss(gm, wR_va) * wf_rdss(gm, r_ptr)) * k_pos;
            wL_va += 4u;
            wf_wr16(gm, out_cur, (uint16_t)wf_ola_clamp_i16(val));
            out_cur += out_step;
        }
    }

    /* Phase 3: second halfLap (l asc by 8, r asc by 4, wR desc by 4, wL asc by 4) */
    {
        int32_t e = (end < halfLap) ? end : halfLap;
        int32_t s = (start < halfLap) ? start : halfLap;
        start -= s;
        end   -= e;
        uint32_t p_end = r_ptr + (uint32_t)e * 4u;
        r_ptr += (uint32_t)s * 4u;
        l_va  += (uint32_t)s * 8u;
        wR_va -= (uint32_t)s * 4u;
        wL_va += (uint32_t)s * 4u;
#if defined(__aarch64__)
        if (r_ptr < p_end) {
            uint32_t cnt = (p_end - r_ptr) >> 2;
            const float32x4_t vpos = vdupq_n_f32(k_pos);
            const float32x4_t vmin = vdupq_n_f32(-2147483648.0f);
            const float32x4_t vmax = vdupq_n_f32( 2147483648.0f);
            while (cnt >= 4u) {
                wR_va -= 16u;
                float32x4_t vwr = vrev64q_f32(vld1q_f32((const float *)(gm + (size_t)wR_va)));
                vwr = vextq_f32(vwr, vwr, 2);
                float32x4_t vr  = vld1q_f32((const float *)(gm + (size_t)r_ptr));
                float32x4_t vwl = vld1q_f32((const float *)(gm + (size_t)wL_va));
                float32x4x2_t vl2 = vld2q_f32((const float *)(gm + (size_t)l_va));
                r_ptr += 16u; wL_va += 16u; l_va += 32u;
                float32x4_t val = vmulq_f32(vsubq_f32(vmulq_f32(vwr, vr), vmulq_f32(vl2.val[0], vwl)), vpos);
                uint32x4_t ok = vandq_u32(vcgeq_f32(val, vmin), vcltq_f32(val, vmax));
                int32x4_t iv = vbslq_s32(ok, vcvtq_s32_f32(val), vdupq_n_s32((int32_t)0x80000000));
                int16x4_t s16 = vqmovn_s32(iv);
                if (step == 1) {
                    memcpy(gm + (size_t)out_cur, &s16, 8);
                    out_cur += 8u;
                } else {
                    wf_wr16(gm, out_cur + 0u * out_step, (uint16_t)vget_lane_s16(s16, 0));
                    wf_wr16(gm, out_cur + 1u * out_step, (uint16_t)vget_lane_s16(s16, 1));
                    wf_wr16(gm, out_cur + 2u * out_step, (uint16_t)vget_lane_s16(s16, 2));
                    wf_wr16(gm, out_cur + 3u * out_step, (uint16_t)vget_lane_s16(s16, 3));
                    out_cur += 4u * out_step;
                }
                cnt -= 4u;
            }
        }
#endif
        while (r_ptr < p_end) {
            wR_va -= 4u;
            float val = (wf_rdss(gm, wR_va) * wf_rdss(gm, r_ptr) -
                         wf_rdss(gm, l_va) * wf_rdss(gm, wL_va)) * k_pos;
            r_ptr += 4u; wL_va += 4u; l_va += 8u;
            wf_wr16(gm, out_cur, (uint16_t)wf_ola_clamp_i16(val));
            out_cur += out_step;
        }
    }

    /* Phase 4: postLap (l asc by 8) */
    if (postLap != 0) {
        int32_t e = (end < postLap) ? end : postLap;
        int32_t s = (start < postLap) ? start : postLap;
        uint32_t l_end = l_va + (uint32_t)e * 8u;
        l_va += (uint32_t)s * 8u;
        while (l_va < l_end) {
            float val = wf_rdss(gm, l_va) * k_neg;
            l_va += 8u;
            wf_wr16(gm, out_cur, (uint16_t)wf_ola_clamp_i16(val));
            out_cur += out_step;
        }
    }

    c->esp += 4u;
}

/* 5. Wwise Final Stereo Float->Int16 Clipper (L_01F00330):
 * Custom /GL ABI: esi = float *src, ecx = int16_t *dst, eax = num_floats, c->esp += 4. */
static inline void wf_native_f32_to_i16(FastGpr * restrict c, uint8_t * restrict gm) {
    uint32_t src_va = c->esi;
    uint32_t dst_va = c->ecx;
    uint32_t end_va = src_va + c->eax * 4u;
    if (src_va < end_va) {
        uint32_t iters = ((end_va - src_va - 1u) >> 6) + 1u;
        const uint8_t * restrict sp = gm + (size_t)src_va;
        uint8_t       * restrict dp = gm + (size_t)dst_va;
#if defined(__aarch64__)
        const float32x4_t vscale = vdupq_n_f32(32767.0f);
        const float32x4_t vmin   = vdupq_n_f32(-2147483648.0f);
        const float32x4_t vmax   = vdupq_n_f32( 2147483648.0f);
        const int32x4_t   vnan   = vdupq_n_s32((int32_t)0x80000000);
        for (uint32_t k = 0; k < iters; ++k) {
            float32x4_t f0 = vmulq_f32(vld1q_f32((const float *)(sp +  0u)), vscale);
            float32x4_t f1 = vmulq_f32(vld1q_f32((const float *)(sp + 16u)), vscale);
            float32x4_t f2 = vmulq_f32(vld1q_f32((const float *)(sp + 32u)), vscale);
            float32x4_t f3 = vmulq_f32(vld1q_f32((const float *)(sp + 48u)), vscale);
            int32x4_t i0 = vbslq_s32(vandq_u32(vcgeq_f32(f0, vmin), vcltq_f32(f0, vmax)), vcvtnq_s32_f32(f0), vnan);
            int32x4_t i1 = vbslq_s32(vandq_u32(vcgeq_f32(f1, vmin), vcltq_f32(f1, vmax)), vcvtnq_s32_f32(f1), vnan);
            int32x4_t i2 = vbslq_s32(vandq_u32(vcgeq_f32(f2, vmin), vcltq_f32(f2, vmax)), vcvtnq_s32_f32(f2), vnan);
            int32x4_t i3 = vbslq_s32(vandq_u32(vcgeq_f32(f3, vmin), vcltq_f32(f3, vmax)), vcvtnq_s32_f32(f3), vnan);
            int16x8_t o0 = vcombine_s16(vqmovn_s32(i0), vqmovn_s32(i1));
            int16x8_t o1 = vcombine_s16(vqmovn_s32(i2), vqmovn_s32(i3));
            vst1q_s16((int16_t *)(dp +  0u), o0);
            vst1q_s16((int16_t *)(dp + 16u), o1);
            sp += 64u;
            dp += 32u;
        }
#elif defined(__SSE2__)
        const __m128 vscale = _mm_set1_ps(32767.0f);
        for (uint32_t k = 0; k < iters; ++k) {
            __m128i i0 = _mm_cvtps_epi32(_mm_mul_ps(_mm_loadu_ps((const float *)(sp +  0u)), vscale));
            __m128i i1 = _mm_cvtps_epi32(_mm_mul_ps(_mm_loadu_ps((const float *)(sp + 16u)), vscale));
            __m128i i2 = _mm_cvtps_epi32(_mm_mul_ps(_mm_loadu_ps((const float *)(sp + 32u)), vscale));
            __m128i i3 = _mm_cvtps_epi32(_mm_mul_ps(_mm_loadu_ps((const float *)(sp + 48u)), vscale));
            _mm_storeu_si128((__m128i *)(dp +  0u), _mm_packs_epi32(i0, i1));
            _mm_storeu_si128((__m128i *)(dp + 16u), _mm_packs_epi32(i2, i3));
            sp += 64u;
            dp += 32u;
        }
#else
        for (uint32_t k = 0; k < iters; ++k) {
            for (uint32_t j = 0; j < 16u; ++j) {
                float f;
                memcpy(&f, sp + j * 4u, 4);
                int16_t s = sse_sat_i16(sse_cvtt_i32(nearbyintf(f * 32767.0f)));
                memcpy(dp + j * 2u, &s, 2);
            }
            sp += 64u;
            dp += 32u;
        }
#endif
        c->eax = src_va + 0x20u + iters * 0x40u;
        c->ecx = dst_va + 0x10u + iters * 0x20u;
        c->edx = 0u;
    } else {
        c->edx = end_va;
    }
    c->esp += 4u;
}

/* ---- AArch64 Hardware Flush-To-Zero (FPCR.FZ = bit 24) for CAkLEngine::Perform ---- */
static inline uint64_t wf_arm64_ftz_enter(void) {
#if defined(__aarch64__)
    uint64_t old_fpcr = 0;
    __asm__ __volatile__("mrs %0, fpcr" : "=r"(old_fpcr));
    uint64_t new_fpcr = old_fpcr | (1ULL << 24); /* FZ = 1 */
    __asm__ __volatile__("msr fpcr, %0" :: "r"(new_fpcr));
    return old_fpcr;
#else
    return 0;
#endif
}
static inline void wf_arm64_ftz_exit(uint64_t old_fpcr) {
#if defined(__aarch64__)
    __asm__ __volatile__("msr fpcr, %0" :: "r"(old_fpcr));
#else
    (void)old_fpcr;
#endif
}

/* ---- Sync Macros ---- */
#define WF_SYNC_OUT(_orig, _f)      wwise_store_fast((_orig), (_f))
#define WF_SYNC_IN(_f, _orig)       wwise_load_fast((_f), (_orig))
#define WF_SYNC_OUT_GPR(_orig, _g)  wwise_store_gpr((_orig), (_g))
#define WF_SYNC_IN_GPR(_g, _orig)   wwise_load_gpr((_g), (_orig))

#ifdef __cplusplus
}
#endif

#endif /* DMC_RECOMP_CPU32_WWISE_FAST_H */
