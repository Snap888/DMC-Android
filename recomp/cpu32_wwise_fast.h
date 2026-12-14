/*
 * recomp/cpu32_wwise_fast.h — Fast Registerized + NEON v4f32 Runtime for Wwise TUs.
 *
 * Included ONLY by the 10 Wwise lifted translation units (recomp_exe_0154..0161,
 * recomp_exe_unpruned_0012, recomp_exe_split_0000) so the remaining 515 TUs do not
 * need to recompile and recomp/cpu32.h remains untouched.
 *
 * Eliminates the 4 primary codegen bottlenecks in lifted Wwise DSP/Vorbis loops:
 *   1. Pointer aliasing between `uint8_t *g_guest_mem` and `CPU *c`:
 *      Hot GPRs, EFLAGS, and XMM0..XMM7 live in a local `FastRegs` struct passed as
 *      `FastRegs * restrict c` alongside `uint8_t * const restrict _gm = g_guest_mem`.
 *      LLVM/GCC prove guest stores never alias CPU registers or `_gm`, promoting
 *      registers into hardware registers and dead-code-eliminating >90% of unused
 *      x86 flag computations (parity8, OF, AF, SF, ZF).
 *   2. Packed SSE1/SSE2 4-float union lane splitting:
 *      `FXMM` stores a native 128-bit vector (`v4f32` / `v4u32`), emitting direct
 *      AArch64 NEON `fmul/fadd/fsub/fdiv v.4s` instructions with zero lane extraction.
 *   3. Same-TU call spill overhead:
 *      Intra-TU calls invoke `L_XXXXXXXX_fast(c, _c_orig, _gm)` directly (and inline
 *      small bitreader/butterfly helpers), avoiding `CPU` sync across Vorbis/Mixer/FX
 *      call chains. Inline CRT helpers handle `memset`/`memcpy`/`_CIpow`/`_alloca16`.
 *   4. Denormal (subnormal) floating-point stalls in IIR / RoomVerb / Biquad filters:
 *      `dmc_arm64_ftz_enter/exit` honors Wwise's `ldmxcsr |= 0x8000` (FTZ) in
 *      `CAkLEngine::Perform` (`L_01EC5600`) via AArch64 `FPCR.FZ` (bit 24).
 */
#ifndef DMC_RECOMP_CPU32_WWISE_FAST_H
#define DMC_RECOMP_CPU32_WWISE_FAST_H

#include "cpu32.h"

#if defined(__aarch64__)
#include <arm_neon.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

typedef float    v4f32 __attribute__((vector_size(16)));
typedef uint32_t v4u32 __attribute__((vector_size(16)));
typedef int32_t  v4i32 __attribute__((vector_size(16)));

typedef union {
    v4f32    v4f;
    v4u32    v4u;
    v4i32    v4i;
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

/* Hot scalarized register state (NO dynamic-indexed arrays like x87 st[8] so SROA succeeds!) */
typedef struct {
    uint32_t eax, ecx, edx, ebx, esp, ebp, esi, edi;
    uint32_t cf, zf, sf, of, pf, af, df;
    FXMM xmm0, xmm1, xmm2, xmm3, xmm4, xmm5, xmm6, xmm7;
} FastRegs;

static inline FXMM fxmm_from_xmm(const XMM * restrict src) {
    FXMM x;
    memcpy(&x.v4f, src, 16);
    return x;
}
static inline void fxmm_to_xmm(XMM * restrict dst, FXMM x) {
    memcpy(dst, &x.v4f, 16);
}

static inline void wwise_load_fast(FastRegs * restrict dst, const CPU * restrict src) {
    dst->eax = src->eax; dst->ecx = src->ecx; dst->edx = src->edx; dst->ebx = src->ebx;
    dst->esp = src->esp; dst->ebp = src->ebp; dst->esi = src->esi; dst->edi = src->edi;
    dst->cf  = src->cf;  dst->zf  = src->zf;  dst->sf  = src->sf;  dst->of  = src->of;
    dst->pf  = src->pf;  dst->af  = src->af;  dst->df  = src->df;
    dst->xmm0 = fxmm_from_xmm(&src->xmm[0]);
    dst->xmm1 = fxmm_from_xmm(&src->xmm[1]);
    dst->xmm2 = fxmm_from_xmm(&src->xmm[2]);
    dst->xmm3 = fxmm_from_xmm(&src->xmm[3]);
    dst->xmm4 = fxmm_from_xmm(&src->xmm[4]);
    dst->xmm5 = fxmm_from_xmm(&src->xmm[5]);
    dst->xmm6 = fxmm_from_xmm(&src->xmm[6]);
    dst->xmm7 = fxmm_from_xmm(&src->xmm[7]);
}

static inline void wwise_store_fast(CPU * restrict dst, const FastRegs * restrict src) {
    dst->eax = src->eax; dst->ecx = src->ecx; dst->edx = src->edx; dst->ebx = src->ebx;
    dst->esp = src->esp; dst->ebp = src->ebp; dst->esi = src->esi; dst->edi = src->edi;
    dst->cf  = src->cf;  dst->zf  = src->zf;  dst->sf  = src->sf;  dst->of  = src->of;
    dst->pf  = src->pf;  dst->af  = src->af;  dst->df  = src->df;
    fxmm_to_xmm(&dst->xmm[0], src->xmm0);
    fxmm_to_xmm(&dst->xmm[1], src->xmm1);
    fxmm_to_xmm(&dst->xmm[2], src->xmm2);
    fxmm_to_xmm(&dst->xmm[3], src->xmm3);
    fxmm_to_xmm(&dst->xmm[4], src->xmm4);
    fxmm_to_xmm(&dst->xmm[5], src->xmm5);
    fxmm_to_xmm(&dst->xmm[6], src->xmm6);
    fxmm_to_xmm(&dst->xmm[7], src->xmm7);
}

/* ---- Restrict-qualified 32-bit guest memory accessors (zero alias with FastRegs/CPU) ---- */
static inline uint8_t  wf_rd8 (const uint8_t * restrict gm, uint32_t a) { return gm[(size_t)a]; }
static inline uint16_t wf_rd16(const uint8_t * restrict gm, uint32_t a) { uint16_t v; memcpy(&v, gm + (size_t)a, 2); return v; }
static inline uint32_t wf_rd32(const uint8_t * restrict gm, uint32_t a) { uint32_t v; memcpy(&v, gm + (size_t)a, 4); return v; }
static inline uint64_t wf_rd64(const uint8_t * restrict gm, uint32_t a) { uint64_t v; memcpy(&v, gm + (size_t)a, 8); return v; }

static inline void wf_wr8 (uint8_t * restrict gm, uint32_t a, uint8_t  v) { gm[(size_t)a] = v; }
static inline void wf_wr16(uint8_t * restrict gm, uint32_t a, uint16_t v) { memcpy(gm + (size_t)a, &v, 2); }
static inline void wf_wr32(uint8_t * restrict gm, uint32_t a, uint32_t v) { memcpy(gm + (size_t)a, &v, 4); }
static inline void wf_wr64(uint8_t * restrict gm, uint32_t a, uint64_t v) { memcpy(gm + (size_t)a, &v, 8); }

static inline float  wf_rdss(const uint8_t * restrict gm, uint32_t a) { float  f; memcpy(&f, gm + (size_t)a, 4); return f; }
static inline double wf_rdsd(const uint8_t * restrict gm, uint32_t a) { double d; memcpy(&d, gm + (size_t)a, 8); return d; }
static inline FXMM   wf_rdxm(const uint8_t * restrict gm, uint32_t a) { FXMM   x; memcpy(&x.v4f, gm + (size_t)a, 16); return x; }

static inline void wf_wrss(uint8_t * restrict gm, uint32_t a, float  v) { memcpy(gm + (size_t)a, &v, 4); }
static inline void wf_wrsd(uint8_t * restrict gm, uint32_t a, double v) { memcpy(gm + (size_t)a, &v, 8); }
static inline void wf_wrxm(uint8_t * restrict gm, uint32_t a, FXMM   v) { memcpy(gm + (size_t)a, &v.v4f, 16); }

static inline double wf_rdf32(const uint8_t * restrict gm, uint32_t a) { float   f; memcpy(&f, gm + (size_t)a, 4); return (double)f; }
static inline double wf_rdf64(const uint8_t * restrict gm, uint32_t a) { double  d; memcpy(&d, gm + (size_t)a, 8); return d; }
static inline double wf_rdi16(const uint8_t * restrict gm, uint32_t a) { int16_t i; memcpy(&i, gm + (size_t)a, 2); return (double)i; }
static inline double wf_rdi32(const uint8_t * restrict gm, uint32_t a) { int32_t i; memcpy(&i, gm + (size_t)a, 4); return (double)i; }
static inline double wf_rdi64(const uint8_t * restrict gm, uint32_t a) { int64_t i; memcpy(&i, gm + (size_t)a, 8); return (double)i; }

static inline void wf_wrf32(uint8_t * restrict gm, uint32_t a, double v) { float   f = (float)v;           memcpy(gm + (size_t)a, &f, 4); }
static inline void wf_wrf64(uint8_t * restrict gm, uint32_t a, double v) {                                 memcpy(gm + (size_t)a, &v, 8); }
static inline void wf_wri16(uint8_t * restrict gm, uint32_t a, double v) { int16_t i = (int16_t)nearbyint(v); memcpy(gm + (size_t)a, &i, 2); }
static inline void wf_wri32(uint8_t * restrict gm, uint32_t a, double v) { int32_t i = (int32_t)nearbyint(v); memcpy(gm + (size_t)a, &i, 4); }
static inline void wf_wri64(uint8_t * restrict gm, uint32_t a, double v) { int64_t i = (int64_t)nearbyint(v); memcpy(gm + (size_t)a, &i, 8); }
static inline void wf_wri16_trunc(uint8_t * restrict gm, uint32_t a, double v) { int16_t i = (int16_t)v; memcpy(gm + (size_t)a, &i, 2); }
static inline void wf_wri32_trunc(uint8_t * restrict gm, uint32_t a, double v) { int32_t i = (int32_t)v; memcpy(gm + (size_t)a, &i, 4); }
static inline void wf_wri64_trunc(uint8_t * restrict gm, uint32_t a, double v) { int64_t i = (int64_t)v; memcpy(gm + (size_t)a, &i, 8); }

/* ---- Stack helpers ---- */
static inline void     wf_push32(FastRegs * restrict c, uint8_t * restrict gm, uint32_t v) { c->esp -= 4u; wf_wr32(gm, c->esp, v); }
static inline uint32_t wf_pop32 (FastRegs * restrict c, const uint8_t * restrict gm)       { uint32_t v = wf_rd32(gm, c->esp); c->esp += 4u; return v; }
static inline void     wf_push16(FastRegs * restrict c, uint8_t * restrict gm, uint16_t v) { c->esp -= 2u; wf_wr16(gm, c->esp, v); }
static inline uint16_t wf_pop16 (FastRegs * restrict c, const uint8_t * restrict gm)       { uint16_t v = wf_rd16(gm, c->esp); c->esp += 2u; return v; }

/* ---- FastRegs Flag & Integer Arithmetic Helpers (identical semantics to cpu32.h) ---- */
static inline uint32_t wf_sub(FastRegs * restrict c, uint32_t a, uint32_t b, int sz) {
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
static inline uint32_t wf_add(FastRegs * restrict c, uint32_t a, uint32_t b, int sz) {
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
static inline uint32_t wf_logicz(FastRegs * restrict c, uint32_t r, int sz) {
    uint32_t m = mask_sz(sz), s = sign_sz(sz);
    r &= m;
    c->cf = 0; c->of = 0;
    c->sf = (r & s) != 0;
    c->zf = (r == 0);
    c->pf = parity8((uint8_t)r);
    return r;
}
static inline uint32_t wf_incs(FastRegs * restrict c, uint32_t a, int sz) {
    uint32_t keep = c->cf, r = wf_add(c, a, 1u, sz); c->cf = keep; return r;
}
static inline uint32_t wf_decs(FastRegs * restrict c, uint32_t a, int sz) {
    uint32_t keep = c->cf, r = wf_sub(c, a, 1u, sz); c->cf = keep; return r;
}
static inline uint32_t wf_adc(FastRegs * restrict c, uint32_t a, uint32_t b, int sz) {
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
static inline uint32_t wf_sbb(FastRegs * restrict c, uint32_t a, uint32_t b, int sz) {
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
static inline uint32_t wf_shl(FastRegs * restrict c, uint32_t v, uint32_t cnt, int sz) {
    uint32_t m = mask_sz(sz), s = sign_sz(sz); int w = sz * 8;
    v &= m; cnt &= 31u; if (!cnt) return v;
    uint32_t r = (cnt >= (uint32_t)w) ? 0u : ((v << cnt) & m);
    c->cf = (cnt <= (uint32_t)w) ? ((v >> (w - (int)cnt)) & 1u) : 0u;
    if (cnt == 1u) c->of = (((r & s) != 0) ^ c->cf);
    c->zf = (r == 0); c->sf = (r & s) != 0; c->pf = parity8((uint8_t)r);
    return r;
}
static inline uint32_t wf_shr(FastRegs * restrict c, uint32_t v, uint32_t cnt, int sz) {
    uint32_t m = mask_sz(sz), s = sign_sz(sz); int w = sz * 8;
    v &= m; cnt &= 31u; if (!cnt) return v;
    c->cf = (cnt <= (uint32_t)w) ? ((v >> (cnt - 1u)) & 1u) : 0u;
    uint32_t r = (cnt >= (uint32_t)w) ? 0u : (v >> cnt);
    if (cnt == 1u) c->of = (v & s) != 0;
    c->zf = (r == 0); c->sf = (r & s) != 0; c->pf = parity8((uint8_t)r);
    return r;
}
static inline uint32_t wf_sar(FastRegs * restrict c, uint32_t v, uint32_t cnt, int sz) {
    uint32_t m = mask_sz(sz), s = sign_sz(sz); int w = sz * 8;
    v &= m; cnt &= 31u; if (!cnt) return v;
    uint32_t neg = (v & s) != 0; uint32_t r;
    if (cnt >= (uint32_t)w) { c->cf = neg; r = neg ? m : 0u; }
    else { c->cf = (v >> (cnt - 1u)) & 1u; uint32_t ext = neg ? ((m << (w - (int)cnt)) & m) : 0u; r = ((v >> cnt) | ext) & m; }
    if (cnt == 1u) c->of = 0u;
    c->zf = (r == 0); c->sf = (r & s) != 0; c->pf = parity8((uint8_t)r);
    return r;
}
static inline uint32_t wf_rol(FastRegs * restrict c, uint32_t v, uint32_t cnt, int sz) {
    uint32_t m = mask_sz(sz); int w = sz * 8;
    v &= m; cnt &= 31u; if (!cnt) return v;
    uint32_t rcnt = cnt % (uint32_t)w;
    uint32_t r = rcnt ? (((v << rcnt) | (v >> (w - (int)rcnt))) & m) : v;
    c->cf = r & 1u;
    if (cnt == 1u) c->of = (((r >> (w - 1)) & 1u) ^ c->cf);
    return r;
}
static inline uint32_t wf_ror(FastRegs * restrict c, uint32_t v, uint32_t cnt, int sz) {
    uint32_t m = mask_sz(sz); int w = sz * 8;
    v &= m; cnt &= 31u; if (!cnt) return v;
    uint32_t rcnt = cnt % (uint32_t)w;
    uint32_t r = rcnt ? (((v >> rcnt) | (v << (w - (int)rcnt))) & m) : v;
    c->cf = (r >> (w - 1)) & 1u;
    if (cnt == 1u) c->of = (((r >> (w - 1)) & 1u) ^ ((r >> (w - 2)) & 1u));
    return r;
}
static inline uint32_t wf_bsf(FastRegs * restrict c, uint32_t d, uint32_t s, int sz) {
    s &= mask_sz(sz); c->zf = (s == 0);
    if (s == 0) return d;
    return (uint32_t)__builtin_ctz(s);
}
static inline uint32_t wf_bsr(FastRegs * restrict c, uint32_t d, uint32_t s, int sz) {
    s &= mask_sz(sz); c->zf = (s == 0);
    if (s == 0) return d;
    return (uint32_t)(31 - __builtin_clz(s));
}
static inline void wf_do_sahf(FastRegs * restrict c, uint8_t ah) {
    c->cf = ah & 1u; c->pf = (ah >> 2) & 1u; c->af = (ah >> 4) & 1u;
    c->zf = (ah >> 6) & 1u; c->sf = (ah >> 7) & 1u;
}
static inline void wf_sse_compare(FastRegs * restrict c, double a, double b) {
    c->of = 0; c->sf = 0; c->af = 0;
    if (a != a || b != b) { c->zf = 1; c->pf = 1; c->cf = 1; }
    else                  { c->zf = (a == b); c->pf = 0; c->cf = (a < b); }
}
static inline void wf_fcompare_eflags(FastRegs * restrict c, double a, double b) {
    c->of = c->sf = c->af = 0u;
    if      (a > b)  { c->zf = 0; c->pf = 0; c->cf = 0; }
    else if (a < b)  { c->zf = 0; c->pf = 0; c->cf = 1; }
    else if (a == b) { c->zf = 1; c->pf = 0; c->cf = 0; }
    else             { c->zf = 1; c->pf = 1; c->cf = 1; }
}
static inline void wf_sse_load_ss(FXMM * restrict d, float v) {
    v4f32 z = { v, 0.0f, 0.0f, 0.0f };
    d->v4f = z;
}
static inline void wf_sse_load_sd(FXMM * restrict d, double v) {
    d->u64[1] = 0;
    d->f64[0] = v;
}

/* ---- Native 128-bit Vector SSE Helpers (NaN-exact on AArch64 NEON & x86_64) ---- */
static inline FXMM wf_v4f_add(FXMM d, FXMM s) { FXMM r; r.v4f = d.v4f + s.v4f; return r; }
static inline FXMM wf_v4f_sub(FXMM d, FXMM s) { FXMM r; r.v4f = d.v4f - s.v4f; return r; }
static inline FXMM wf_v4f_mul(FXMM d, FXMM s) { FXMM r; r.v4f = d.v4f * s.v4f; return r; }
static inline FXMM wf_v4f_div(FXMM d, FXMM s) { FXMM r; r.v4f = d.v4f / s.v4f; return r; }
static inline FXMM wf_v4f_min(FXMM d, FXMM s) {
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
static inline FXMM wf_v4f_max(FXMM d, FXMM s) {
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
static inline FXMM wf_v4u_zero(void) { FXMM r; r.v4u = (v4u32){0u, 0u, 0u, 0u}; return r; }
static inline FXMM wf_v4u_xor(FXMM d, FXMM s) { FXMM r; r.v4u = d.v4u ^ s.v4u; return r; }
static inline FXMM wf_v4u_and(FXMM d, FXMM s) { FXMM r; r.v4u = d.v4u & s.v4u; return r; }
static inline FXMM wf_v4u_or (FXMM d, FXMM s) { FXMM r; r.v4u = d.v4u | s.v4u; return r; }

/* ---- Inline Hot CRT Thunks (avoid cross-TU dispatch + FastRegs spill in Vorbis/FX) ---- */
static inline void wf_crt_memset(FastRegs * restrict c, uint8_t * restrict gm) {
    uint32_t d = wf_rd32(gm, c->esp + 4u);
    uint32_t v = wf_rd32(gm, c->esp + 8u);
    uint32_t n = wf_rd32(gm, c->esp + 12u);
    if (d && n) memset(gm + (size_t)d, (int)(v & 0xFFu), (size_t)n);
    c->eax = d;
    c->esp += 4u;
}
static inline void wf_crt_memcpy(FastRegs * restrict c, uint8_t * restrict gm) {
    uint32_t d = wf_rd32(gm, c->esp + 4u);
    uint32_t s = wf_rd32(gm, c->esp + 8u);
    uint32_t n = wf_rd32(gm, c->esp + 12u);
    if (d && s && n) memmove(gm + (size_t)d, gm + (size_t)s, (size_t)n);
    c->eax = d;
    c->esp += 4u;
}
static inline void wf_crt_CIpow(FastRegs * restrict c, CPU * restrict _c_orig) {
    double e = fpop(_c_orig);
    double *b = fst(_c_orig, 0);
    *b = pow(*b, e);
    c->esp += 4u;
}
static inline void wf_crt_alloca16(FastRegs * restrict c, uint8_t * restrict gm) {
    uint32_t ret = wf_rd32(gm, c->esp);
    uint32_t target = (c->esp + 4u - c->eax) & ~15u;
    wf_wr32(gm, target - 4u, ret);
    c->esp = target;
    c->eax = ret;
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

/* ---- Macro Scopes (activated ONLY inside _fast function bodies via WWISE_FAST_SCOPE) ---- */
#define WF_SYNC_OUT(_orig, _f) wwise_store_fast((_orig), (_f))
#define WF_SYNC_IN(_f, _orig)  wwise_load_fast((_f), (_orig))

#ifdef __cplusplus
}
#endif

#endif /* DMC_RECOMP_CPU32_WWISE_FAST_H */
