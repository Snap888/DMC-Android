/*
 * recomp/cpu32.h — Portable Reentrant x86-32 CPU Runtime for 64-Bit Hosts
 * (ARM64 Android NDK Clang & Windows x64 MinGW64 GCC).
 *
 * Adapted from tools/pcrecomp/runtime/recomp32_cpu/cpu.h with mandatory DmC invariants:
 *   1. Strict 32-bit guest virtual addressing via contiguous 3.0 GB arena `g_guest_mem`
 *      (`g_guest_mem + (uint32_t)va`) — NEVER leaks 64-bit host pointers to guest state.
 *   2. Per-thread reentrant `CPU *c` + simulated Win32 TEB at 32-bit guest VA `c->fs_base`.
 *   3. C11 `__ATOMIC_SEQ_CST` atomics & fences for ALL x86 `lock`-prefixed RMW ops,
 *      implicit-lock `xchg [mem], reg`, `cmpxchg8b`, and `sfence`/`lfence`/`mfence`
 *      (required for weakly-ordered ARM64 UE3 Game/Render/Wwise/PhysX threads).
 *   4. Direction Flag (`c->df`) support for forward & backward (`std`) string ops.
 *   5. Exact x86 flag semantics (including 1-bit shift OF, SSE/x87 unordered compares,
 *      baseline SSE1+SSE2-only `do_cpuid`, MMX `mm[8]`, SSE3/SSE4 helpers).
 */
#ifndef DMC_RECOMP_CPU32_H
#define DMC_RECOMP_CPU32_H

#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Contiguous 3.0 GB 32-bit guest virtual arena base pointer (0x00000000..0xBFFFFFFF).
 * Defined in pe_loader32 / recomp runtime (or test harness). */
extern uint8_t *g_guest_mem;

/* Pre-rebased multi-module builds map every module at its fixed VA, so GVA is identity.
 * Override DMC_GVA_DELTA only if testing a single relocated module dynamically. */
#ifndef GVA
#define GVA(abs_va) ((uint32_t)(abs_va))
#endif

typedef union {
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
} XMM;

typedef union {
    uint64_t u64;
    int64_t  i64;
    uint32_t u32[2];
    int32_t  i32[2];
    uint16_t u16[4];
    int16_t  i16[4];
    uint8_t  u8[8];
    int8_t   i8[8];
    float    f32[2];
} MMX;

typedef struct CPU {
    uint32_t eax, ecx, edx, ebx, esp, ebp, esi, edi;
    uint32_t eip;
    /* EFLAGS discrete bits (0 or 1) */
    uint32_t cf, zf, sf, of, pf, af, df;
    /* x87 FPU register stack of doubles; st(0) == st[fpu_top] */
    double   st[8];
    int      fpu_top;
    uint32_t fpu_sw;
    uint16_t fpu_cw;
    uint16_t _pad_fpu;
    /* MMX register file (mm0..mm7) */
    MMX      mm[8];
    /* SSE register file (xmm0..xmm7) */
    XMM      xmm[8];
    uint32_t mxcsr;
    /* Segment selectors (storage only; flat memory model) */
    uint16_t cs, ds, es, fs, gs, ss;
    /* 32-bit guest VA of this thread's simulated Win32 TEB/NT_TIB (0x14000000..0x17FFFFFF) */
    uint32_t fs_base;
    /* Stop/exit/exception metadata for runtime & harnesses */
    uint32_t halt_reason;
    uint32_t halt_va;
} CPU;

/* Runtime dispatch entry points (implemented in recomp_dispatch.c / test harness) */
void dispatch(CPU *c, uint32_t va);
void dispatch_jmp(CPU *c, uint32_t va);
void dmc_editor_trap(CPU *c, uint32_t va);

#ifndef RECOMP_TODO
void dmc_recomp_todo(CPU *c, uint32_t va, const char *what);
#define RECOMP_TODO(va, text) dmc_recomp_todo(c, (uint32_t)(va), (text))
#endif

/* ---- Partial register access ---- */
#define R8L(r)        ((uint8_t)(r))
#define R8H(r)        ((uint8_t)((r) >> 8))
#define R16(r)        ((uint16_t)(r))
#define SET8L(r, v)   ((r) = ((r) & 0xFFFFFF00u) | (uint8_t)(v))
#define SET8H(r, v)   ((r) = ((r) & 0xFFFF00FFu) | ((uint32_t)(uint8_t)(v) << 8))
#define SET16(r, v)   ((r) = ((r) & 0xFFFF0000u) | (uint16_t)(v))

/* ---- Strict 32-bit Guest Arena Memory Access (Safe on 64-bit ARM64 & Unaligned) ---- */
static inline void *guest_ptr(uint32_t a) {
    return (void *)(g_guest_mem + (size_t)a);
}

static inline uint8_t rd8(uint32_t a) {
    return g_guest_mem[(size_t)a];
}
static inline uint16_t rd16(uint32_t a) {
    uint16_t v;
    memcpy(&v, g_guest_mem + (size_t)a, 2);
    return v;
}
static inline uint32_t rd32(uint32_t a) {
    uint32_t v;
    memcpy(&v, g_guest_mem + (size_t)a, 4);
    return v;
}
static inline uint64_t rd64(uint32_t a) {
    uint64_t v;
    memcpy(&v, g_guest_mem + (size_t)a, 8);
    return v;
}

static inline void wr8(uint32_t a, uint8_t v) {
    g_guest_mem[(size_t)a] = v;
}
static inline void wr16(uint32_t a, uint16_t v) {
    memcpy(g_guest_mem + (size_t)a, &v, 2);
}
static inline void wr32(uint32_t a, uint32_t v) {
    memcpy(g_guest_mem + (size_t)a, &v, 4);
}
static inline void wr64(uint32_t a, uint64_t v) {
    memcpy(g_guest_mem + (size_t)a, &v, 8);
}

/* ---- Simulated Win32 TEB (fs:) inside 32-bit Guest Arena ---- */
#define FS_RD8(c, off)      rd8 ((uint32_t)((c)->fs_base + (uint32_t)(off)))
#define FS_RD16(c, off)     rd16((uint32_t)((c)->fs_base + (uint32_t)(off)))
#define FS_RD32(c, off)     rd32((uint32_t)((c)->fs_base + (uint32_t)(off)))
#define FS_WR8(c, off, v)   wr8 ((uint32_t)((c)->fs_base + (uint32_t)(off)), (uint8_t)(v))
#define FS_WR16(c, off, v)  wr16((uint32_t)((c)->fs_base + (uint32_t)(off)), (uint16_t)(v))
#define FS_WR32(c, off, v)  wr32((uint32_t)((c)->fs_base + (uint32_t)(off)), (uint32_t)(v))

/* ---- Stack helpers ---- */
#ifndef STACK_BASE
#define STACK_BASE(c) 0u
#endif
static inline void push32(CPU *c, uint32_t v) { c->esp -= 4u; wr32(STACK_BASE(c) + c->esp, v); }
static inline uint32_t pop32(CPU *c) { uint32_t v = rd32(STACK_BASE(c) + c->esp); c->esp += 4u; return v; }
static inline void push16(CPU *c, uint16_t v) { c->esp -= 2u; wr16(STACK_BASE(c) + c->esp, v); }
static inline uint16_t pop16(CPU *c) { uint16_t v = rd16(STACK_BASE(c) + c->esp); c->esp += 2u; return v; }

/* ---- ARM64-Safe Sequential-Consistency Atomics & Fences (AGENTS.md 3.2) ---- */
static inline void atomic_fence(void) {
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
}

static inline void cpu_pause(void) {
#if defined(__aarch64__)
    __asm__ __volatile__("yield" ::: "memory");
#elif defined(__x86_64__) || defined(__i386__)
    __asm__ __volatile__("pause" ::: "memory");
#else
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
}

static inline uint8_t atomic_xadd8(uint32_t a, uint8_t v) {
    return __atomic_fetch_add((uint8_t *)(g_guest_mem + (size_t)a), v, __ATOMIC_SEQ_CST);
}
static inline uint16_t atomic_xadd16(uint32_t a, uint16_t v) {
    return __atomic_fetch_add((uint16_t *)(g_guest_mem + (size_t)a), v, __ATOMIC_SEQ_CST);
}
static inline uint32_t atomic_xadd32(uint32_t a, uint32_t v) {
    return __atomic_fetch_add((uint32_t *)(g_guest_mem + (size_t)a), v, __ATOMIC_SEQ_CST);
}

static inline uint8_t atomic_xsub8(uint32_t a, uint8_t v) {
    return __atomic_fetch_sub((uint8_t *)(g_guest_mem + (size_t)a), v, __ATOMIC_SEQ_CST);
}
static inline uint16_t atomic_xsub16(uint32_t a, uint16_t v) {
    return __atomic_fetch_sub((uint16_t *)(g_guest_mem + (size_t)a), v, __ATOMIC_SEQ_CST);
}
static inline uint32_t atomic_xsub32(uint32_t a, uint32_t v) {
    return __atomic_fetch_sub((uint32_t *)(g_guest_mem + (size_t)a), v, __ATOMIC_SEQ_CST);
}

static inline uint8_t atomic_xand8(uint32_t a, uint8_t v) {
    return __atomic_fetch_and((uint8_t *)(g_guest_mem + (size_t)a), v, __ATOMIC_SEQ_CST);
}
static inline uint16_t atomic_xand16(uint32_t a, uint16_t v) {
    return __atomic_fetch_and((uint16_t *)(g_guest_mem + (size_t)a), v, __ATOMIC_SEQ_CST);
}
static inline uint32_t atomic_xand32(uint32_t a, uint32_t v) {
    return __atomic_fetch_and((uint32_t *)(g_guest_mem + (size_t)a), v, __ATOMIC_SEQ_CST);
}

static inline uint8_t atomic_xor_or8(uint32_t a, uint8_t v, int is_xor) {
    uint8_t *p = (uint8_t *)(g_guest_mem + (size_t)a);
    return is_xor ? __atomic_fetch_xor(p, v, __ATOMIC_SEQ_CST)
                  : __atomic_fetch_or(p, v, __ATOMIC_SEQ_CST);
}
static inline uint16_t atomic_xor_or16(uint32_t a, uint16_t v, int is_xor) {
    uint16_t *p = (uint16_t *)(g_guest_mem + (size_t)a);
    return is_xor ? __atomic_fetch_xor(p, v, __ATOMIC_SEQ_CST)
                  : __atomic_fetch_or(p, v, __ATOMIC_SEQ_CST);
}
static inline uint32_t atomic_xor_or32(uint32_t a, uint32_t v, int is_xor) {
    uint32_t *p = (uint32_t *)(g_guest_mem + (size_t)a);
    return is_xor ? __atomic_fetch_xor(p, v, __ATOMIC_SEQ_CST)
                  : __atomic_fetch_or(p, v, __ATOMIC_SEQ_CST);
}

static inline uint8_t atomic_xchg8(uint32_t a, uint8_t v) {
    return __atomic_exchange_n((uint8_t *)(g_guest_mem + (size_t)a), v, __ATOMIC_SEQ_CST);
}
static inline uint16_t atomic_xchg16(uint32_t a, uint16_t v) {
    return __atomic_exchange_n((uint16_t *)(g_guest_mem + (size_t)a), v, __ATOMIC_SEQ_CST);
}
static inline uint32_t atomic_xchg32(uint32_t a, uint32_t v) {
    return __atomic_exchange_n((uint32_t *)(g_guest_mem + (size_t)a), v, __ATOMIC_SEQ_CST);
}

static inline uint8_t atomic_cmpxchg8(uint32_t a, uint8_t cmp, uint8_t nv) {
    uint8_t expected = cmp;
    __atomic_compare_exchange_n((uint8_t *)(g_guest_mem + (size_t)a),
                                &expected, nv, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    return expected;
}
static inline uint16_t atomic_cmpxchg16(uint32_t a, uint16_t cmp, uint16_t nv) {
    uint16_t expected = cmp;
    __atomic_compare_exchange_n((uint16_t *)(g_guest_mem + (size_t)a),
                                &expected, nv, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    return expected;
}
static inline uint32_t atomic_cmpxchg32(uint32_t a, uint32_t cmp, uint32_t nv) {
    uint32_t expected = cmp;
    __atomic_compare_exchange_n((uint32_t *)(g_guest_mem + (size_t)a),
                                &expected, nv, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    return expected;
}
static inline void atomic_cmpxchg8b(CPU *c, uint32_t a) {
    uint64_t expected = ((uint64_t)c->edx << 32) | (uint64_t)c->eax;
    uint64_t desired  = ((uint64_t)c->ecx << 32) | (uint64_t)c->ebx;
    int ok = __atomic_compare_exchange_n((uint64_t *)(g_guest_mem + (size_t)a),
                                         &expected, desired, 0,
                                         __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    if (ok) {
        c->zf = 1u;
    } else {
        c->zf = 0u;
        c->eax = (uint32_t)(expected & 0xFFFFFFFFu);
        c->edx = (uint32_t)(expected >> 32);
    }
}

/* ---- EFLAGS Pack/Unpack (includes DF at bit 10) ---- */
static inline uint32_t eflags_pack(CPU *c) {
    return 0x202u
         | (c->cf & 1u)
         | ((c->pf & 1u) << 2)
         | ((c->af & 1u) << 4)
         | ((c->zf & 1u) << 6)
         | ((c->sf & 1u) << 7)
         | ((c->df & 1u) << 10)
         | ((c->of & 1u) << 11);
}
static inline void eflags_unpack(CPU *c, uint32_t v) {
    c->cf = v & 1u;
    c->pf = (v >> 2) & 1u;
    c->af = (v >> 4) & 1u;
    c->zf = (v >> 6) & 1u;
    c->sf = (v >> 7) & 1u;
    c->df = (v >> 10) & 1u;
    c->of = (v >> 11) & 1u;
}

static inline void do_sahf(CPU *c, uint8_t ah) {
    c->cf = ah & 1u;
    c->pf = (ah >> 2) & 1u;
    c->af = (ah >> 4) & 1u;
    c->zf = (ah >> 6) & 1u;
    c->sf = (ah >> 7) & 1u;
}

/* ---- Flag & Integer Arithmetic Helpers ---- */
static inline uint32_t parity8(uint8_t v) {
    v ^= v >> 4; v ^= v >> 2; v ^= v >> 1; return (~v) & 1u;
}
static inline uint32_t mask_sz(int sz) { return sz == 1 ? 0xFFu : sz == 2 ? 0xFFFFu : 0xFFFFFFFFu; }
static inline uint32_t sign_sz(int sz) { return sz == 1 ? 0x80u : sz == 2 ? 0x8000u : 0x80000000u; }

static inline uint32_t flags_sub(CPU *c, uint32_t a, uint32_t b, int sz) {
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
static inline uint32_t flags_add(CPU *c, uint32_t a, uint32_t b, int sz) {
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
static inline uint32_t flags_logicz(CPU *c, uint32_t r, int sz) {
    uint32_t m = mask_sz(sz), s = sign_sz(sz);
    r &= m;
    c->cf = 0; c->of = 0;
    c->sf = (r & s) != 0;
    c->zf = (r == 0);
    c->pf = parity8((uint8_t)r);
    return r;
}
static inline uint32_t flags_incs(CPU *c, uint32_t a, int sz) {
    uint32_t keep = c->cf, r = flags_add(c, a, 1u, sz); c->cf = keep; return r;
}
static inline uint32_t flags_decs(CPU *c, uint32_t a, int sz) {
    uint32_t keep = c->cf, r = flags_sub(c, a, 1u, sz); c->cf = keep; return r;
}
static inline uint32_t flags_adc(CPU *c, uint32_t a, uint32_t b, int sz) {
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
static inline uint32_t flags_sbb(CPU *c, uint32_t a, uint32_t b, int sz) {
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

/* ---- Shifts & Rotates (exact x86 OF for count == 1!) ---- */
static inline uint32_t op_shl(CPU *c, uint32_t v, uint32_t cnt, int sz) {
    uint32_t m = mask_sz(sz), s = sign_sz(sz);
    int w = sz * 8;
    v &= m; cnt &= 31u;
    if (!cnt) return v;
    uint32_t r = (cnt >= (uint32_t)w) ? 0u : ((v << cnt) & m);
    c->cf = (cnt <= (uint32_t)w) ? ((v >> (w - (int)cnt)) & 1u) : 0u;
    if (cnt == 1u) c->of = (((r & s) != 0) ^ c->cf);
    c->zf = (r == 0);
    c->sf = (r & s) != 0;
    c->pf = parity8((uint8_t)r);
    return r;
}
static inline uint32_t op_shr(CPU *c, uint32_t v, uint32_t cnt, int sz) {
    uint32_t m = mask_sz(sz), s = sign_sz(sz);
    int w = sz * 8;
    v &= m; cnt &= 31u;
    if (!cnt) return v;
    c->cf = (cnt <= (uint32_t)w) ? ((v >> (cnt - 1u)) & 1u) : 0u;
    uint32_t r = (cnt >= (uint32_t)w) ? 0u : (v >> cnt);
    if (cnt == 1u) c->of = (v & s) != 0;
    c->zf = (r == 0);
    c->sf = (r & s) != 0;
    c->pf = parity8((uint8_t)r);
    return r;
}
static inline uint32_t op_sar(CPU *c, uint32_t v, uint32_t cnt, int sz) {
    uint32_t m = mask_sz(sz), s = sign_sz(sz);
    int w = sz * 8;
    v &= m; cnt &= 31u;
    if (!cnt) return v;
    uint32_t neg = (v & s) != 0;
    uint32_t r;
    if (cnt >= (uint32_t)w) {
        c->cf = neg;
        r = neg ? m : 0u;
    } else {
        c->cf = (v >> (cnt - 1u)) & 1u;
        uint32_t ext = neg ? ((m << (w - (int)cnt)) & m) : 0u;
        r = ((v >> cnt) | ext) & m;
    }
    if (cnt == 1u) c->of = 0u;
    c->zf = (r == 0);
    c->sf = (r & s) != 0;
    c->pf = parity8((uint8_t)r);
    return r;
}
static inline uint32_t op_rol(CPU *c, uint32_t v, uint32_t cnt, int sz) {
    uint32_t m = mask_sz(sz); int w = sz * 8;
    v &= m; cnt &= 31u;
    if (!cnt) return v;
    uint32_t rcnt = cnt % (uint32_t)w;
    uint32_t r = rcnt ? (((v << rcnt) | (v >> (w - (int)rcnt))) & m) : v;
    c->cf = r & 1u;
    if (cnt == 1u) c->of = (((r >> (w - 1)) & 1u) ^ c->cf);
    return r;
}
static inline uint32_t op_ror(CPU *c, uint32_t v, uint32_t cnt, int sz) {
    uint32_t m = mask_sz(sz); int w = sz * 8;
    v &= m; cnt &= 31u;
    if (!cnt) return v;
    uint32_t rcnt = cnt % (uint32_t)w;
    uint32_t r = rcnt ? (((v >> rcnt) | (v << (w - (int)rcnt))) & m) : v;
    c->cf = (r >> (w - 1)) & 1u;
    if (cnt == 1u) c->of = (((r >> (w - 1)) & 1u) ^ ((r >> (w - 2)) & 1u));
    return r;
}
static inline uint32_t op_rcl(CPU *c, uint32_t d, uint32_t cnt, int sz) {
    uint32_t n = (uint32_t)sz * 8u;
    uint32_t mask = mask_sz(sz);
    d &= mask;
    cnt &= 31u;
    uint32_t eff = cnt % (n + 1u);
    if (eff == 0u) return d;
    for (uint32_t i = 0; i < eff; ++i) {
        uint32_t top = (d >> (n - 1u)) & 1u;
        d = ((d << 1) | (c->cf & 1u)) & mask;
        c->cf = top;
    }
    if (cnt == 1u) c->of = (((d >> (n - 1u)) & 1u) ^ c->cf);
    return d;
}
static inline uint32_t op_rcr(CPU *c, uint32_t d, uint32_t cnt, int sz) {
    uint32_t n = (uint32_t)sz * 8u;
    uint32_t mask = mask_sz(sz);
    d &= mask;
    cnt &= 31u;
    uint32_t eff = cnt % (n + 1u);
    if (eff == 0u) return d;
    if (cnt == 1u) {
        c->of = (((d >> (n - 1u)) & 1u) ^ (c->cf & 1u));
    }
    for (uint32_t i = 0; i < eff; ++i) {
        uint32_t bot = d & 1u;
        d = ((d >> 1) | ((c->cf & 1u) << (n - 1u))) & mask;
        c->cf = bot;
    }
    return d;
}
static inline uint32_t op_shld(CPU *c, uint32_t d, uint32_t s, uint32_t cnt, int sz) {
    uint32_t m = mask_sz(sz), sg = sign_sz(sz); int w = sz * 8;
    d &= m; s &= m; cnt &= 31u;
    if (!cnt) return d;
    if (cnt > (uint32_t)w) return d;
    uint32_t r = (cnt == (uint32_t)w) ? s : (((d << cnt) | (s >> (w - (int)cnt))) & m);
    c->cf = (d >> (w - (int)cnt)) & 1u;
    if (cnt == 1u) c->of = (((r & sg) != 0) ^ ((d & sg) != 0));
    c->zf = (r == 0); c->sf = (r & sg) != 0; c->pf = parity8((uint8_t)r);
    return r;
}
static inline uint32_t op_shrd(CPU *c, uint32_t d, uint32_t s, uint32_t cnt, int sz) {
    uint32_t m = mask_sz(sz), sg = sign_sz(sz); int w = sz * 8;
    d &= m; s &= m; cnt &= 31u;
    if (!cnt) return d;
    if (cnt > (uint32_t)w) return d;
    uint32_t r = (cnt == (uint32_t)w) ? s : (((d >> cnt) | (s << (w - (int)cnt))) & m);
    c->cf = (d >> (cnt - 1u)) & 1u;
    if (cnt == 1u) c->of = (((r & sg) != 0) ^ ((d & sg) != 0));
    c->zf = (r == 0); c->sf = (r & sg) != 0; c->pf = parity8((uint8_t)r);
    return r;
}
static inline uint32_t op_bswap32(uint32_t v) {
    return (v >> 24) | ((v >> 8) & 0x0000FF00u)
         | ((v << 8) & 0x00FF0000u) | (v << 24);
}
static inline uint32_t op_bsf(CPU *c, uint32_t d, uint32_t s, int sz) {
    uint32_t n = (uint32_t)sz * 8u;
    s &= mask_sz(sz);
    c->zf = (s == 0);
    if (s == 0) return d;
    for (uint32_t i = 0; i < n; ++i) if (s & (1u << i)) return i;
    return d;
}
static inline uint32_t op_bsr(CPU *c, uint32_t d, uint32_t s, int sz) {
    uint32_t n = (uint32_t)sz * 8u;
    s &= mask_sz(sz);
    c->zf = (s == 0);
    if (s == 0) return d;
    for (uint32_t i = n; i-- > 0; ) if (s & (1u << i)) return i;
    return d;
}
static inline uint32_t op_bittest(CPU *c, uint32_t d, uint32_t bit, int sz, int op) {
    uint32_t mask = 1u << (bit & ((uint32_t)sz * 8u - 1u));
    c->cf = (d & mask) ? 1u : 0u;
    if (op == 1) return d | mask;
    if (op == 2) return d & ~mask;
    if (op == 3) return d ^ mask;
    return d;
}
static inline uint32_t bit_string_op(CPU *c, uint32_t addr, int32_t idx, int op) {
    int32_t word_off = idx >> 5;
    unsigned b = (unsigned)(idx & 31);
    uint32_t a = addr + (uint32_t)(word_off * 4);
    uint32_t w = rd32(a);
    c->cf = (w >> b) & 1u;
    if      (op == 1) w |=  (1u << b);
    else if (op == 2) w &= ~(1u << b);
    else if (op == 3) w ^=  (1u << b);
    if (op) wr32(a, w);
    return c->cf;
}
static inline uint32_t atomic_bit_string_op(CPU *c, uint32_t addr, int32_t idx, int op) {
    int32_t word_off = idx >> 5;
    unsigned b = (unsigned)(idx & 31);
    uint32_t a = addr + (uint32_t)(word_off * 4);
    uint32_t mask = 1u << b;
    uint32_t *p = (uint32_t *)(g_guest_mem + (size_t)a);
    uint32_t old;
    if      (op == 1) old = __atomic_fetch_or(p, mask, __ATOMIC_SEQ_CST);
    else if (op == 2) old = __atomic_fetch_and(p, ~mask, __ATOMIC_SEQ_CST);
    else if (op == 3) old = __atomic_fetch_xor(p, mask, __ATOMIC_SEQ_CST);
    else              old = __atomic_load_n(p, __ATOMIC_SEQ_CST);
    c->cf = (old >> b) & 1u;
    return c->cf;
}

/* ---- Baseline CPUID (SSE1 + SSE2 ONLY — AGENTS.md 3.2) & RDTSC ---- */
static inline void do_cpuid(CPU *c) {
    uint32_t leaf = c->eax;
    if (leaf == 0u) {
        c->eax = 1u;          /* max standard leaf = 1 */
        c->ebx = 0x756E6547u; /* "Genu" */
        c->edx = 0x49656E69u; /* "ineI" */
        c->ecx = 0x6C65746Eu; /* "ntel" */
    } else if (leaf == 1u) {
        c->eax = 0x00000F27u; /* Pentium 4 stepping */
        c->ebx = 0x00040800u; /* 4 logical CPUs, 64-byte CLFLUSH */
        c->ecx = 0x00000000u; /* ZERO SSE3/SSSE3/SSE4/AVX bits! */
        /* EDX: FPU(0) | TSC(4) | CX8(8) | CMOV(15) | CLFSH(19) | MMX(23) | FXSR(24) | SSE(25) | SSE2(26) | HTT(28) */
        c->edx = (1u << 0) | (1u << 4) | (1u << 8) | (1u << 15) | (1u << 19)
               | (1u << 23) | (1u << 24) | (1u << 25) | (1u << 26) | (1u << 28);
    } else if (leaf == 0x80000000u) {
        c->eax = 0x80000001u;
        c->ebx = c->ecx = c->edx = 0u;
    } else {
        c->eax = c->ebx = c->ecx = c->edx = 0u;
    }
}

static inline void do_rdtsc(CPU *c) {
    static uint64_t s_tsc = 0x0000010000000000ULL;
    uint64_t v = __atomic_add_fetch(&s_tsc, 64ULL, __ATOMIC_RELAXED);
    c->eax = (uint32_t)(v & 0xFFFFFFFFu);
    c->edx = (uint32_t)(v >> 32);
}

/* ---- x87 FPU ---- */
static inline void   fpush(CPU *c, double v) { c->fpu_top = (c->fpu_top - 1) & 7; c->st[c->fpu_top] = v; }
static inline double fpop(CPU *c) { double v = c->st[c->fpu_top]; c->fpu_top = (c->fpu_top + 1) & 7; return v; }
static inline double *fst(CPU *c, int i) { return &c->st[(c->fpu_top + i) & 7]; }

static inline double rdf32(uint32_t a) { float  f; memcpy(&f, g_guest_mem + (size_t)a, 4); return (double)f; }
static inline double rdf64(uint32_t a) { double d; memcpy(&d, g_guest_mem + (size_t)a, 8); return d; }
static inline double rdi16(uint32_t a) { int16_t i; memcpy(&i, g_guest_mem + (size_t)a, 2); return (double)i; }
static inline double rdi32(uint32_t a) { int32_t i; memcpy(&i, g_guest_mem + (size_t)a, 4); return (double)i; }
static inline double rdi64(uint32_t a) { int64_t i; memcpy(&i, g_guest_mem + (size_t)a, 8); return (double)i; }
static inline void   wrf32(uint32_t a, double v) { float f = (float)v; memcpy(g_guest_mem + (size_t)a, &f, 4); }
static inline void   wrf64(uint32_t a, double v) { memcpy(g_guest_mem + (size_t)a, &v, 8); }
static inline double fpu_round_cw(uint16_t cw, double v) {
    switch ((cw >> 10) & 3u) {
        case 0u: return nearbyint(v); /* RC=00: round to nearest even (default 0x027F/0x037F/0) */
        case 1u: return floor(v);     /* RC=01: round down (-inf) */
        case 2u: return ceil(v);      /* RC=10: round up (+inf) */
        default: return trunc(v);     /* RC=11: round toward zero (0x0C00, MSVC (int)/(uint32_t) cast) */
    }
}
static inline void   wri16_cw(uint16_t cw, uint32_t a, double v) {
    double r = fpu_round_cw(cw, v);
    int16_t i = (r >= -32768.0 && r <= 32767.0) ? (int16_t)r : INT16_MIN;
    memcpy(g_guest_mem + (size_t)a, &i, 2);
}
static inline void   wri32_cw(uint16_t cw, uint32_t a, double v) {
    double r = fpu_round_cw(cw, v);
    int32_t i = (r >= -2147483648.0 && r <= 2147483647.0) ? (int32_t)r : INT32_MIN;
    memcpy(g_guest_mem + (size_t)a, &i, 4);
}
static inline void   wri64_cw(uint16_t cw, uint32_t a, double v) {
    double r = fpu_round_cw(cw, v);
    int64_t i = (r >= -9223372036854775808.0 && r < 9223372036854775808.0) ? (int64_t)r : INT64_MIN;
    memcpy(g_guest_mem + (size_t)a, &i, 8);
}
#define wri16(a, v) wri16_cw(c->fpu_cw, (a), (v))
#define wri32(a, v) wri32_cw(c->fpu_cw, (a), (v))
#define wri64(a, v) wri64_cw(c->fpu_cw, (a), (v))
static inline void   wri16_trunc(uint32_t a, double v) {
    double r = trunc(v);
    int16_t i = (r >= -32768.0 && r <= 32767.0) ? (int16_t)r : INT16_MIN;
    memcpy(g_guest_mem + (size_t)a, &i, 2);
}
static inline void   wri32_trunc(uint32_t a, double v) {
    double r = trunc(v);
    int32_t i = (r >= -2147483648.0 && r <= 2147483647.0) ? (int32_t)r : INT32_MIN;
    memcpy(g_guest_mem + (size_t)a, &i, 4);
}
static inline void   wri64_trunc(uint32_t a, double v) {
    double r = trunc(v);
    int64_t i = (r >= -9223372036854775808.0 && r < 9223372036854775808.0) ? (int64_t)r : INT64_MIN;
    memcpy(g_guest_mem + (size_t)a, &i, 8);
}

static inline double rdf80(uint32_t a) {
    unsigned char b[10];
    memcpy(b, g_guest_mem + (size_t)a, 10);
    uint64_t mant; uint16_t se;
    memcpy(&mant, b, 8); memcpy(&se, b + 8, 2);
    int sign = (se >> 15) & 1;
    int exp  = se & 0x7FFF;
    if (exp == 0 && mant == 0) return sign ? -0.0 : 0.0;
    if (exp == 0x7FFF) {
        if (mant << 1) return (double)NAN;
        return sign ? -(double)INFINITY : (double)INFINITY;
    }
    double m = (double)mant * 5.4210108624275222e-20;
    return ldexp(sign ? -m : m, exp - 16383 + 1);
}
static inline void wrf80(uint32_t a, double v) {
    unsigned char b[10]; uint64_t mant = 0; uint16_t se = 0;
    memset(b, 0, sizeof b);
    if (v != v) { se = 0x7FFF; mant = 0xC000000000000000ull; }
    else if (v == (double)INFINITY || v == -(double)INFINITY) {
        se = 0x7FFF; mant = 0x8000000000000000ull;
        if (v < 0) se |= 0x8000;
    } else if (v != 0.0) {
        int e; double m = frexp(signbit(v) ? -v : v, &e);
        mant = (uint64_t)ldexp(m, 64);
        se = (uint16_t)((e - 1 + 16383) & 0x7FFF);
        if (signbit(v)) se |= 0x8000;
    } else if (signbit(v)) {
        se = 0x8000;
    }
    memcpy(b, &mant, 8); memcpy(b + 8, &se, 2);
    memcpy(g_guest_mem + (size_t)a, b, 10);
}

static inline void fcompare(CPU *c, double a, double b) {
    uint32_t sw = c->fpu_sw & ~0x4700u;
    if      (a > b)  { /* 000 */ }
    else if (a < b)  sw |= 0x0100u;
    else if (a == b) sw |= 0x4000u;
    else             sw |= 0x4700u;
    c->fpu_sw = sw;
}
static inline void fcompare_eflags(CPU *c, double a, double b) {
    c->of = c->sf = c->af = 0u;
    if      (a > b)  { c->zf = 0; c->pf = 0; c->cf = 0; }
    else if (a < b)  { c->zf = 0; c->pf = 0; c->cf = 1; }
    else if (a == b) { c->zf = 1; c->pf = 0; c->cf = 0; }
    else             { c->zf = 1; c->pf = 1; c->cf = 1; }
}
static inline void fxam_op(CPU *c) {
    double v = *fst(c, 0);
    uint32_t sw = c->fpu_sw & ~0x4700u;
    if (signbit(v)) sw |= 0x0200u;      /* C1 = sign */
    if (isnan(v))       sw |= 0x0100u;  /* NaN: C3=0, C2=0, C0=1 */
    else if (isinf(v))  sw |= 0x0500u;  /* Inf: C3=0, C2=1, C0=1 */
    else if (v == 0.0)  sw |= 0x4000u;  /* Zero: C3=1, C2=0, C0=0 */
    else                sw |= 0x0400u;  /* Normal: C3=0, C2=1, C0=0 */
    c->fpu_sw = sw;
}
static inline double fprem_op(CPU *c, double a, double b) {
    c->fpu_sw &= ~0x0400u;
    return fmod(a, b);
}
static inline double fprem1_op(CPU *c, double a, double b) {
    c->fpu_sw &= ~0x0400u;
    return remainder(a, b);
}

/* ---- SSE & MMX Memory / Conversion / Saturation Helpers ---- */
static inline float  rdss(uint32_t a) { float  f; memcpy(&f, g_guest_mem + (size_t)a, 4); return f; }
static inline double rdsd(uint32_t a) { double d; memcpy(&d, g_guest_mem + (size_t)a, 8); return d; }
static inline XMM    rdxm(uint32_t a) { XMM x;    memcpy(&x, g_guest_mem + (size_t)a, 16); return x; }
static inline void   wrss(uint32_t a, float  v) { memcpy(g_guest_mem + (size_t)a, &v, 4); }
static inline void   wrsd(uint32_t a, double v) { memcpy(g_guest_mem + (size_t)a, &v, 8); }
static inline void   wrxm(uint32_t a, XMM    v) { memcpy(g_guest_mem + (size_t)a, &v, 16); }

static inline void sse_load_ss(XMM *d, float  v) { d->u64[0] = 0; d->u64[1] = 0; d->f32[0] = v; }
static inline void sse_load_sd(XMM *d, double v) { d->u64[0] = 0; d->u64[1] = 0; d->f64[0] = v; }

static inline void sse_compare(CPU *c, double a, double b) {
    c->of = 0; c->sf = 0; c->af = 0;
    if (a != a || b != b) { c->zf = 1; c->pf = 1; c->cf = 1; }
    else                  { c->zf = (a == b); c->pf = 0; c->cf = (a < b); }
}

static inline float  sse_minf(float  d, float  s) { return (d < s) ? d : s; }
static inline float  sse_maxf(float  d, float  s) { return (d > s) ? d : s; }
static inline double sse_mind(double d, double s) { return (d < s) ? d : s; }
static inline double sse_maxd(double d, double s) { return (d > s) ? d : s; }

static inline int32_t sse_cvtt_i32(double v) {
    return (v >= -2147483648.0 && v < 2147483648.0) ? (int32_t)v : (int32_t)0x80000000;
}

static inline int8_t   sse_sat_i8 (int32_t v) { return v >  127 ?  127 : v < -128 ? -128 : (int8_t)v; }
static inline int16_t  sse_sat_i16(int32_t v) { return v >  32767 ?  32767 : v < -32768 ? -32768 : (int16_t)v; }
static inline uint8_t  sse_sat_u8 (int32_t v) { return v >  255 ?  255 : v < 0 ? 0 : (uint8_t)v; }
static inline uint16_t sse_sat_u16(int32_t v) { return v > 65535 ? 65535 : v < 0 ? 0 : (uint16_t)v; }

#ifdef __cplusplus
}
#endif

#endif /* DMC_RECOMP_CPU32_H */
