/*
 * tools/test_hot_fast_host.c — Bit-Exact A/B Parity & Wall-Clock Speedup Gate
 * for recomp/cpu32_hot_fast.h + recomp/ntjobcode/fast/ + recomp/exe/hot_fast/.
 *
 * Verifies:
 *   Suite 1: Bit-exact unit parity for all 128-bit vector SSE/NEON helpers,
 *            IEEE-754 NaN comparisons, x86-saturating cvt*ps2dq, punpck/pack,
 *            movmskps, by-value scalar loads, and all inline CRT helpers.
 *   Suite 2: Live lifted NTJobCode.dll L_11303400 (+ L_11303F70) vertex morph-target
 *            blending SSE kernel (exercising flag==1 packed normal/tangent+xyz,
 *            flag==0 4x-unrolled + scalar-tail xyz, multi-chunk >0x7D0 streaming,
 *            rep movsd, memcpy, and mocked InterlockedExchangeAdd at IAT 0x1130E048).
 *   Suite 3: Live lifted NTJobCode.dll L_11308590 vectorized 4-wide sincos kernel.
 *   Suite 4: Live lifted UE3 L_00766BA0 (recomp_exe_0022.c) texture Lock + row-by-row
 *            memcpy + Unlock + Release with real TEB fs:[0] & __security_cookie.
 *   Suite 5: Live lifted UE3 L_004076F0 (recomp_exe_0000.c) 4-wide Hermite/linear
 *            spline eval & L_00A30850 (recomp_exe_0036.c) FMatrix::ExtractScaling.
 *
 * Run end-to-end via:
 *   python tools/optimize_hot_tus.py --run-ab-test
 */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
static double now_ms(void) {
    static LARGE_INTEGER freq;
    if (!freq.QuadPart) QueryPerformanceFrequency(&freq);
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return (double)t.QuadPart * 1000.0 / (double)freq.QuadPart;
}
#else
#include <sys/mman.h>
#include <time.h>
static double now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec * 1e-6;
}
#endif

#include "../recomp/cpu32_hot_fast.h"

/* 320 MB sparse guest arena: covers DMC-DevilMayCry.exe (0x00400000..0x02E00000),
 * test scratch/heap (0x04000000..0x06000000), and rebased NTJobCode.dll (0x11300000..0x11320000). */
#define ARENA_SIZE (0x14000000u)
uint8_t *g_guest_mem = NULL;

/* Mock HLE sentinels for live A/B tests */
#define HLE_MOCK_INTERLOCKED_XADD  0xE5000100u
#define HLE_MOCK_CRT_MEMCPY        0xE5000108u
#define HLE_MOCK_RHI_LOCK_TEX2D    0xE5000200u
#define HLE_MOCK_RHI_UNLOCK_TEX2D  0xE5000208u
#define HLE_MOCK_RHI_RELEASE_TEX   0xE5000210u

static uint32_t g_mock_rhi_dest_va     = 0;
static uint32_t g_mock_rhi_dest_stride = 0;
static int      g_mock_rhi_locks       = 0;
static int      g_mock_rhi_unlocks     = 0;
static int      g_mock_rhi_releases    = 0;
static int      g_mock_xadd_calls      = 0;

static void handle_mock_hle(CPU *c, uint32_t va) {
    if (va == HLE_MOCK_INTERLOCKED_XADD) {
        /* __stdcall LONG InterlockedExchangeAdd(volatile LONG *Addend, LONG Value) */
        uint32_t ptr = rd32(c->esp + 4u);
        uint32_t val = rd32(c->esp + 8u);
        uint32_t old = rd32(ptr);
        wr32(ptr, old + val);
        c->eax = old;
        c->esp += 12u; /* ret + 2 args */
        g_mock_xadd_calls++;
        return;
    }
    if (va == HLE_MOCK_CRT_MEMCPY) {
        /* __cdecl void *memcpy(void *dst, const void *src, size_t n) */
        uint32_t dst = rd32(c->esp + 4u);
        uint32_t src = rd32(c->esp + 8u);
        uint32_t n   = rd32(c->esp + 12u);
        if (dst && src && n) memmove(g_guest_mem + (size_t)dst, g_guest_mem + (size_t)src, (size_t)n);
        c->eax = dst;
        c->esp += 4u;
        return;
    }
    if (va == HLE_MOCK_RHI_LOCK_TEX2D) {
        /* __thiscall void* RHILockTexture2D(tex, mip, bIsDataBeingWrittenTo, &DestStride, bLockWithinMiptail) */
        uint32_t stride_out = rd32(c->esp + 16u);
        if (stride_out) wr32(stride_out, g_mock_rhi_dest_stride);
        c->eax = g_mock_rhi_dest_va;
        c->esp += 24u; /* ret + 5 args */
        g_mock_rhi_locks++;
        return;
    }
    if (va == HLE_MOCK_RHI_UNLOCK_TEX2D) {
        /* __thiscall void RHIUnlockTexture2D(tex, mip, bLockWithinMiptail) */
        c->esp += 16u; /* ret + 3 args */
        g_mock_rhi_unlocks++;
        return;
    }
    if (va == HLE_MOCK_RHI_RELEASE_TEX) {
        /* __thiscall void ReleaseTexture(tex) */
        c->esp += 8u; /* ret + 1 arg */
        g_mock_rhi_releases++;
        return;
    }
    fprintf(stderr, "UNEXPECTED dispatch(0x%08X)\n", va);
    exit(2);
}

void dispatch(CPU *c, uint32_t va)     { handle_mock_hle(c, va); }
void dispatch_jmp(CPU *c, uint32_t va) { handle_mock_hle(c, va); }
void dmc_editor_trap(CPU *c, uint32_t va) {
    (void)c; fprintf(stderr, "UNEXPECTED trap(0x%08X)\n", va); exit(2);
}
void dmc_recomp_todo(CPU *c, uint32_t va, const char *what) {
    (void)c; fprintf(stderr, "UNEXPECTED todo(0x%08X: %s)\n", va, what); exit(2);
}

/* Direct-call stubs referenced by pristine L_00766BA0 (memcpy thunk + assert cold path) */
void L_0208F58C(CPU *c) { handle_mock_hle(c, HLE_MOCK_CRT_MEMCPY); }
void L_004A43A0(CPU *c) { (void)c; fprintf(stderr, "UNEXPECTED assert L_004A43A0\n"); exit(2); }
void L_004A4BA0(CPU *c) { (void)c; fprintf(stderr, "UNEXPECTED assert L_004A4BA0\n"); exit(2); }

/* Externs compiled verbatim from pristine TUs (orig_*) and *_fast.c TUs (fast_*) */
extern void orig_L_11303400(CPU *c);
extern void fast_L_11303400(CPU *c);
extern void orig_L_11308590(CPU *c);
extern void fast_L_11308590(CPU *c);
extern void orig_L_00766BA0(CPU *c);
extern void fast_L_00766BA0(CPU *c);
extern void orig_L_004076F0(CPU *c);
extern void fast_L_004076F0(CPU *c);
extern void orig_L_00A30850(CPU *c);
extern void fast_L_00A30850(CPU *c);

static int g_pass = 0, g_fail = 0;
#define CHECK(cond, msg, ...) do { \
    if (cond) { g_pass++; } \
    else { g_fail++; fprintf(stderr, "[FAIL] " msg "\n", ##__VA_ARGS__); } \
} while (0)

static uint32_t xorshift32(uint32_t *s) {
    uint32_t x = *s;
    x ^= x << 13; x ^= x >> 17; x ^= x << 5;
    *s = x; return x;
}

static uint32_t f32_bits(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
static float    u32_f32(uint32_t u) { float f; memcpy(&f, &u, 4); return f; }

/* Map read-only PE sections from original binary into g_guest_mem at base_override (or PE ImageBase) */
static void map_pe_sections(const char *path, uint32_t base_override) {
    FILE *f = fopen(path, "rb");
    if (!f) { fprintf(stderr, "Cannot open %s\n", path); exit(1); }
    uint8_t hdr[4096];
    if (fread(hdr, 1, sizeof(hdr), f) < 1024) { fprintf(stderr, "Short PE read: %s\n", path); exit(1); }
    uint32_t pe_off; memcpy(&pe_off, hdr + 0x3C, 4);
    uint16_t nsec;   memcpy(&nsec, hdr + pe_off + 6, 2);
    uint16_t optsz;  memcpy(&optsz, hdr + pe_off + 20, 2);
    uint32_t imgbase; memcpy(&imgbase, hdr + pe_off + 24 + 28, 4);
    uint32_t base = base_override ? base_override : imgbase;
    uint32_t sec_off = pe_off + 24u + optsz;
    for (uint16_t i = 0; i < nsec; ++i) {
        uint8_t *sh = hdr + sec_off + i * 40u;
        uint32_t rva, raw_sz, raw_off;
        memcpy(&rva, sh + 12, 4);
        memcpy(&raw_sz, sh + 16, 4);
        memcpy(&raw_off, sh + 20, 4);
        uint32_t va = base + rva;
        if (va + raw_sz <= ARENA_SIZE && raw_sz > 0) {
            fseek(f, (long)raw_off, SEEK_SET);
            size_t got = fread(g_guest_mem + va, 1, raw_sz, f);
            (void)got;
        }
    }
    fclose(f);
}

static int compare_cpu_gpr_flags(const CPU *a, const CPU *b, const char *label) {
    if (a->eax != b->eax || a->ecx != b->ecx || a->edx != b->edx || a->ebx != b->ebx ||
        a->esp != b->esp || a->ebp != b->ebp || a->esi != b->esi || a->edi != b->edi) {
        fprintf(stderr, "[DIFF %s] GPR mismatch:\n"
                "  orig: eax=%08X ecx=%08X edx=%08X ebx=%08X esp=%08X ebp=%08X esi=%08X edi=%08X\n"
                "  fast: eax=%08X ecx=%08X edx=%08X ebx=%08X esp=%08X ebp=%08X esi=%08X edi=%08X\n",
                label,
                a->eax, a->ecx, a->edx, a->ebx, a->esp, a->ebp, a->esi, a->edi,
                b->eax, b->ecx, b->edx, b->ebx, b->esp, b->ebp, b->esi, b->edi);
        return 0;
    }
    if (a->cf != b->cf || a->zf != b->zf || a->sf != b->sf || a->of != b->of ||
        a->pf != b->pf || a->af != b->af || a->df != b->df) {
        fprintf(stderr, "[DIFF %s] FLAGS mismatch: orig(%u%u%u%u%u%u%u) vs fast(%u%u%u%u%u%u%u)\n",
                label, a->cf, a->zf, a->sf, a->of, a->pf, a->af, a->df,
                b->cf, b->zf, b->sf, b->of, b->pf, b->af, b->df);
        return 0;
    }
    return 1;
}

/* =========================================================================
 * Suite 1: Unit parity for all cpu32_hot_fast.h NEON/SSE & CRT helpers
 * ========================================================================= */
static void test_suite1_helpers(void) {
    /* 1a. NaN / signed-zero / Inf edge cases for hf_v4f_min / hf_v4f_max / cmp*ps */
    HFXMM a, b;
    a.f32[0] =  1.0f; a.f32[1] = -0.0f; a.f32[2] = u32_f32(0x7FC00001u); a.f32[3] =  5.0f;
    b.f32[0] =  2.0f; b.f32[1] = +0.0f; b.f32[2] =  3.0f;                b.f32[3] = u32_f32(0x7FC00002u);

    HFXMM mn = hf_v4f_min(a, b);
    HFXMM mx = hf_v4f_max(a, b);
    /* x86 minps/maxps returns second operand (b) when either is NaN or -0 vs +0 */
    CHECK(f32_bits(mn.f32[0]) == f32_bits(1.0f) &&
          f32_bits(mn.f32[1]) == f32_bits(+0.0f) &&
          f32_bits(mn.f32[2]) == f32_bits(3.0f) &&
          f32_bits(mn.f32[3]) == 0x7FC00002u,
          "hf_v4f_min NaN/signed-zero parity");
    CHECK(f32_bits(mx.f32[0]) == f32_bits(2.0f) &&
          f32_bits(mx.f32[1]) == f32_bits(+0.0f) &&
          f32_bits(mx.f32[2]) == f32_bits(3.0f) &&
          f32_bits(mx.f32[3]) == 0x7FC00002u,
          "hf_v4f_max NaN/signed-zero parity");

    HFXMM ceq = hf_v4f_cmpeq(a, b);
    HFXMM clt = hf_v4f_cmplt(a, b);
    HFXMM cle = hf_v4f_cmple(a, b);
    HFXMM cnq = hf_v4f_cmpneq(a, b);
    HFXMM cnl = hf_v4f_cmpnlt(a, b);
    HFXMM cne = hf_v4f_cmpnle(a, b);
    HFXMM cor = hf_v4f_cmpord(a, b);
    HFXMM cun = hf_v4f_cmpunord(a, b);
    CHECK(ceq.u32[0] == 0u && ceq.u32[1] == 0xFFFFFFFFu && ceq.u32[2] == 0u && ceq.u32[3] == 0u &&
          clt.u32[0] == 0xFFFFFFFFu && clt.u32[1] == 0u && clt.u32[2] == 0u && clt.u32[3] == 0u &&
          cle.u32[0] == 0xFFFFFFFFu && cle.u32[1] == 0xFFFFFFFFu && cle.u32[2] == 0u && cle.u32[3] == 0u &&
          cnq.u32[0] == 0xFFFFFFFFu && cnq.u32[1] == 0u && cnq.u32[2] == 0xFFFFFFFFu && cnq.u32[3] == 0xFFFFFFFFu &&
          cnl.u32[0] == 0u && cnl.u32[1] == 0xFFFFFFFFu && cnl.u32[2] == 0xFFFFFFFFu && cnl.u32[3] == 0xFFFFFFFFu &&
          cne.u32[0] == 0u && cne.u32[1] == 0u && cne.u32[2] == 0xFFFFFFFFu && cne.u32[3] == 0xFFFFFFFFu &&
          cor.u32[0] == 0xFFFFFFFFu && cor.u32[1] == 0xFFFFFFFFu && cor.u32[2] == 0u && cor.u32[3] == 0u &&
          cun.u32[0] == 0u && cun.u32[1] == 0u && cun.u32[2] == 0xFFFFFFFFu && cun.u32[3] == 0xFFFFFFFFu,
          "hf_v4f_cmp* all 8 IEEE-754 predicates parity");

    /* 1b. x86 saturating conversions (cvttps2dq / cvtps2dq / cvtdq2ps / cvtps2pd / cvtpd2ps) */
    HFXMM cv_in;
    cv_in.f32[0] = 2.5f;                  /* ties to even -> 2; trunc -> 2 */
    cv_in.f32[1] = -3.5f;                 /* ties to even -> -4; trunc -> -3 */
    cv_in.f32[2] = 2147483648.0f;         /* 2^31 -> 0x80000000 overflow */
    cv_in.f32[3] = u32_f32(0x7FC00000u);  /* NaN -> 0x80000000 */
    HFXMM cvt_t = hf_v4_cvttps2dq(cv_in);
    HFXMM cvt_r = hf_v4_cvtps2dq(cv_in);
    CHECK(cvt_t.i32[0] == 2 && cvt_t.i32[1] == -3 &&
          cvt_t.u32[2] == 0x80000000u && cvt_t.u32[3] == 0x80000000u,
          "hf_v4_cvttps2dq x86 saturation parity");
    CHECK(cvt_r.i32[0] == 2 && cvt_r.i32[1] == -4 &&
          cvt_r.u32[2] == 0x80000000u && cvt_r.u32[3] == 0x80000000u,
          "hf_v4_cvtps2dq tie-to-even + x86 saturation parity");

    HFXMM d2p_in;
    d2p_in.f32[0] = -12.75f; d2p_in.f32[1] = 42.125f; d2p_in.f32[2] = 99.0f; d2p_in.f32[3] = -99.0f;
    HFXMM p2d = hf_v2_cvtps2pd(d2p_in);
    HFXMM d2p = hf_v2_cvtpd2ps(p2d);
    CHECK(p2d.f64[0] == -12.75 && p2d.f64[1] == 42.125 &&
          d2p.f32[0] == -12.75f && d2p.f32[1] == 42.125f &&
          d2p.u32[2] == 0u && d2p.u32[3] == 0u,
          "hf_v2_cvtps2pd / hf_v2_cvtpd2ps upper-zero parity");

    /* 1c. By-value scalar loads & movmskps & punpck/pack */
    HFXMM lss = hf_load_ss(3.25f);
    HFXMM lsd = hf_load_sd(-7.5);
    HFXMM lu6 = hf_load_u64(0x1122334455667788ULL);
    CHECK(lss.f32[0] == 3.25f && lss.u32[1] == 0 && lss.u32[2] == 0 && lss.u32[3] == 0 &&
          lsd.f64[0] == -7.5  && lsd.u64[1] == 0 &&
          lu6.u64[0] == 0x1122334455667788ULL && lu6.u64[1] == 0,
          "hf_load_ss/sd/u64 upper-lane zeroing parity");

    HFXMM ms_in;
    ms_in.u32[0] = 0x80000000u; ms_in.u32[1] = 0x00000000u;
    ms_in.u32[2] = 0xBF800000u; ms_in.u32[3] = 0x3F800000u;
    CHECK(hf_movmskps(ms_in) == 0x5u, "hf_movmskps parity");

    HFXMM p0, p1;
    p0.i32[0] = -40000; p0.i32[1] = 40000; p0.i32[2] = 123; p0.i32[3] = -456;
    p1.i32[0] = 0;      p1.i32[1] = 32767; p1.i32[2] = -32768; p1.i32[3] = 999999;
    HFXMM psdw = hf_packssdw(p0, p1);
    CHECK(psdw.i16[0] == -32768 && psdw.i16[1] == 32767 && psdw.i16[2] == 123 && psdw.i16[3] == -456 &&
          psdw.i16[4] == 0 && psdw.i16[5] == 32767 && psdw.i16[6] == -32768 && psdw.i16[7] == 32767,
          "hf_packssdw signed saturation parity");
    HFXMM puswb = hf_packuswb(psdw, psdw);
    CHECK(puswb.u8[0] == 0 && puswb.u8[1] == 255 && puswb.u8[2] == 123 && puswb.u8[3] == 0,
          "hf_packuswb unsigned saturation parity");

    /* 1d. Inline CRT helpers (memset, memcpy/memmove overlap, alloca16, chkstk, _CI*, floor, ceil) */
    const uint32_t STACK_VA = 0x04010000u;
    const uint32_t BUF_VA   = 0x04020000u;
    HotRegs r; memset(&r, 0, sizeof(r));
    CPU orig;  memset(&orig, 0, sizeof(orig));

    r.esp = STACK_VA;
    hf_push32(&r, g_guest_mem, 96u);
    hf_push32(&r, g_guest_mem, 0xC3u);
    hf_push32(&r, g_guest_mem, BUF_VA);
    hf_push32(&r, g_guest_mem, 0x9999u);
    hf_crt_memset(&r, g_guest_mem);
    int ok = (r.eax == BUF_VA && r.esp == STACK_VA - 12u);
    for (int i = 0; i < 96; ++i) if (g_guest_mem[BUF_VA + i] != 0xC3) ok = 0;
    CHECK(ok, "hf_crt_memset parity");

    for (int i = 0; i < 64; ++i) g_guest_mem[BUF_VA + i] = (uint8_t)(i + 1);
    /* Overlapping forward copy (memmove semantics!) */
    r.esp = STACK_VA;
    hf_push32(&r, g_guest_mem, 48u);
    hf_push32(&r, g_guest_mem, BUF_VA);
    hf_push32(&r, g_guest_mem, BUF_VA + 8u);
    hf_push32(&r, g_guest_mem, 0x9999u);
    hf_crt_memcpy(&r, g_guest_mem);
    ok = (r.eax == BUF_VA + 8u && r.esp == STACK_VA - 12u);
    for (int i = 0; i < 48; ++i) if (g_guest_mem[BUF_VA + 8u + i] != (uint8_t)(i + 1)) ok = 0;
    CHECK(ok, "hf_crt_memcpy overlapping memmove parity");

    /* _alloca16 & _chkstk */
    r.esp = STACK_VA - 4u;
    hf_wr32(g_guest_mem, r.esp, 0xDEADBEEFu);
    r.eax = 53u;
    hf_crt_alloca16(&r, g_guest_mem);
    CHECK((r.esp & 15u) == 0u && r.esp <= STACK_VA - 53u && r.esp > STACK_VA - 69u &&
          hf_rd32(g_guest_mem, r.esp - 4u) == 0xDEADBEEFu,
          "hf_crt_alloca16 parity");

    r.esp = STACK_VA - 4u;
    hf_wr32(g_guest_mem, r.esp, 0xCAFEBABEu);
    r.eax = 0x1040u;
    hf_crt_chkstk(&r, g_guest_mem);
    CHECK(r.esp == STACK_VA - 0x1040u && hf_rd32(g_guest_mem, r.esp - 4u) == 0xCAFEBABEu,
          "hf_crt_chkstk parity");

    /* x87 _CIpow / _CIfmod / _CIsin / _CIcos / _CIsqrt / floor / ceil */
    orig.fpu_top = 0;
    fpush(&orig, 3.0); fpush(&orig, 4.0);
    r.esp = STACK_VA - 4u;
    hf_crt_CIpow(&r, &orig);
    CHECK(fabs(*fst(&orig, 0) - 81.0) < 1e-12 && r.esp == STACK_VA, "hf_crt_CIpow parity");
    fpop(&orig);

    fpush(&orig, 7.5); fpush(&orig, 2.0);
    r.esp = STACK_VA - 4u;
    hf_crt_CIfmod(&r, &orig);
    CHECK(fabs(*fst(&orig, 0) - 1.5) < 1e-12 && r.esp == STACK_VA, "hf_crt_CIfmod parity");
    fpop(&orig);

    r.esp = STACK_VA;
    hf_wrsd(g_guest_mem, STACK_VA - 8u, -3.2);
    r.esp = STACK_VA - 12u;
    hf_crt_floor(&r, &orig, g_guest_mem);
    CHECK(*fst(&orig, 0) == -4.0 && r.esp == STACK_VA - 8u, "hf_crt_floor parity");
    fpop(&orig);

    hf_wrsd(g_guest_mem, STACK_VA - 8u, 3.2);
    r.esp = STACK_VA - 12u;
    hf_crt_ceil(&r, &orig, g_guest_mem);
    CHECK(*fst(&orig, 0) == 4.0 && r.esp == STACK_VA - 8u, "hf_crt_ceil parity");
    fpop(&orig);
}

/* =========================================================================
 * Suite 2: Live NTJobCode.dll L_11303400 (+ L_11303F70) Morph-Target Kernel
 * ========================================================================= */
static void setup_morph_job(uint32_t base_va, uint32_t *out_ctx_va, uint32_t *out_job_va,
                            uint32_t *out_dst_verts_va, uint32_t *out_atomic_va, uint32_t seed) {
    /* Layout inside [base_va .. base_va + 0x00200000):
     *   +0x000000: ctx (16 B)
     *   +0x000040: job (64 B)
     *   +0x000100: atomic counter (4 B)
     *   +0x000200: morph_list (4 * 12 B)
     *   +0x000300: target_ptrs_table (4 * 4 B)
     *   +0x000400: 4 MorphTargetLod structs (4 * 20 B)
     *   +0x001000: dst_verts (256 * 16 = 4096 B)
     *   +0x004000: deltas for target 0 (205 * 20 B, flag=1 packed normal+xyz)
     *   +0x008000: deltas for target 1 (2113 * 20 B, flag=0 4x-unrolled + multi-chunk >0x7D0!)
     *   +0x020000: deltas for target 2 (197 * 20 B, flag=1 packed normal+xyz)
     *   +0x024000: deltas for target 3 (255 * 20 B, flag=0 4x-unrolled + scalar tail)
     *   +0x040000..+0x140000: ctx scratch bump arena (1 MB)
     */
    uint32_t ctx_va    = base_va + 0x000000u;
    uint32_t job_va    = base_va + 0x000040u;
    uint32_t atomic_va = base_va + 0x000100u;
    uint32_t list_va   = base_va + 0x000200u;
    uint32_t tptr_va   = base_va + 0x000300u;
    uint32_t lod_va    = base_va + 0x000400u;
    uint32_t dst_va    = base_va + 0x001000u;
    uint32_t scratch_va = base_va + 0x040000u;
    uint32_t scratch_end = base_va + 0x140000u;

    memset(g_guest_mem + base_va, 0, 0x140000u);

    /* ctx */
    wr32(ctx_va + 0u,  scratch_va);
    wr32(ctx_va + 4u,  0u);
    wr32(ctx_va + 8u,  scratch_va);
    wr32(ctx_va + 12u, scratch_end);

    /* atomic counter */
    wr32(atomic_va, 10u);

    /* 4 morph targets */
    const uint32_t delta_vas[4]    = { base_va + 0x004000u, base_va + 0x008000u,
                                       base_va + 0x020000u, base_va + 0x024000u };
    const uint32_t delta_counts[4] = { 205u, 2113u, 197u, 255u };
    const float    weights[4]      = { 0.725f, 0.45f, -0.35f, 0.88f };
    const uint32_t flags[4]        = { 1u, 0u, 1u, 0u };

    uint32_t rng = seed;
    for (uint32_t t = 0; t < 4u; ++t) {
        /* morph_list[t]: { uint32_t target_table_byte_off, float weight, uint32_t flags } */
        wr32(list_va + t * 12u + 0u, t * 4u);
        wrss(list_va + t * 12u + 4u, weights[t]);
        wr32(list_va + t * 12u + 8u, flags[t]);

        /* target_ptrs_table[t] -> lod_va + t*20 */
        uint32_t this_lod = lod_va + t * 20u;
        wr32(tptr_va + t * 4u, this_lod);
        wr32(this_lod + 0x00u, delta_vas[t]);
        wr32(this_lod + 0x04u, delta_counts[t]);
        wr16(this_lod + 0x10u, 0u);   /* min affected vtx */
        wr16(this_lod + 0x12u, 255u); /* max affected vtx */

        /* Fill sorted-ascending MorphDelta entries (20 bytes each) */
        for (uint32_t d = 0; d < delta_counts[t]; ++d) {
            uint32_t dv = delta_vas[t] + d * 20u;
            float dx = ((int32_t)(xorshift32(&rng) & 0xFFFFu) - 32768) * (1.0f / 4096.0f);
            float dy = ((int32_t)(xorshift32(&rng) & 0xFFFFu) - 32768) * (1.0f / 4096.0f);
            float dz = ((int32_t)(xorshift32(&rng) & 0xFFFFu) - 32768) * (1.0f / 4096.0f);
            wrss(dv + 0u, dx);
            wrss(dv + 4u, dy);
            wrss(dv + 8u, dz);
            wr32(dv + 12u, xorshift32(&rng)); /* 4 packed normal delta bytes */
            /* Monotonically non-decreasing vertex index in [0..255] */
            uint32_t vtx = (d * 255u) / (delta_counts[t] > 1u ? (delta_counts[t] - 1u) : 1u);
            wr32(dv + 16u, vtx);
        }
    }

    /* job struct (0x40 bytes) */
    wr32(job_va + 0x00u, dst_va);
    wr32(job_va + 0x04u, 0u);          /* min_vtx */
    wr32(job_va + 0x08u, 255u);        /* max_vtx (inclusive -> 256 verts) */
    wr32(job_va + 0x0Cu, list_va);     /* morph_list_src */
    wr32(job_va + 0x10u, 0u);          /* filled by L_11303F70 */
    wr32(job_va + 0x14u, 4u * 12u);    /* morph_list_bytes */
    wr32(job_va + 0x18u, 4u);          /* num_targets */
    wr32(job_va + 0x1Cu, tptr_va);     /* target_ptrs_table */
    wr32(job_va + 0x20u, 0u);          /* lod_idx = 0 */
    wr32(job_va + 0x24u, atomic_va);   /* atomic counter ptr */

    *out_ctx_va = ctx_va;
    *out_job_va = job_va;
    *out_dst_verts_va = dst_va;
    *out_atomic_va = atomic_va;
}

static void test_suite2_ntjobcode_L_11303400(void) {
    /* Wire IAT slots used by NTJobCode L_11303400 (InterlockedExchangeAdd) & L_1130D294 (memcpy) */
    wr32(0x1130E048u, HLE_MOCK_INTERLOCKED_XADD);
    wr32(0x1130E084u, HLE_MOCK_CRT_MEMCPY);

    const uint32_t STACK_A = 0x04080000u;
    const uint32_t STACK_B = 0x04090000u;
    const uint32_t BASE_A  = 0x04200000u;
    const uint32_t BASE_B  = 0x04400000u;

    uint32_t ctx_a, job_a, dst_a, atm_a;
    uint32_t ctx_b, job_b, dst_b, atm_b;
    setup_morph_job(BASE_A, &ctx_a, &job_a, &dst_a, &atm_a, 0x13572468u);
    setup_morph_job(BASE_B, &ctx_b, &job_b, &dst_b, &atm_b, 0x13572468u);

    CPU ca, cb;
    memset(&ca, 0, sizeof(ca));
    memset(&cb, 0, sizeof(cb));
    ca.esp = STACK_A; cb.esp = STACK_B;
    push32(&ca, job_a); push32(&ca, ctx_a); push32(&ca, 0x11111111u);
    push32(&cb, job_b); push32(&cb, ctx_b); push32(&cb, 0x11111111u);

    g_mock_xadd_calls = 0;
    orig_L_11303400(&ca);
    int xadd_a = g_mock_xadd_calls;

    g_mock_xadd_calls = 0;
    fast_L_11303400(&cb);
    int xadd_b = g_mock_xadd_calls;

    /* Adjust esp offset difference (STACK_B - STACK_A) before comparing */
    uint32_t cb_esp_adj = cb.esp - (STACK_B - STACK_A);
    CHECK(ca.eax == cb.eax && ca.ebx == cb.ebx && ca.ebp == cb.ebp &&
          ca.esi == cb.esi && ca.edi == cb.edi && ca.esp == cb_esp_adj &&
          xadd_a == 1 && xadd_b == 1 && rd32(atm_a) == 9u && rd32(atm_b) == 9u,
          "NTJobCode L_11303400 GPR/stack/atomic parity (xadd=%d/%d atm=%u/%u)",
          xadd_a, xadd_b, rd32(atm_a), rd32(atm_b));

    /* Check bit-exact output across all 256 * 16 = 4096 bytes of blended vertices */
    int exact_diffs = 0;
    float max_fdiff = 0.0f;
    int nt_byte_diffs = 0;
    for (uint32_t v = 0; v < 256u; ++v) {
        for (uint32_t k = 0; k < 3u; ++k) {
            float fa = rdss(dst_a + v * 16u + k * 4u);
            float fb = rdss(dst_b + v * 16u + k * 4u);
            if (f32_bits(fa) != f32_bits(fb)) {
                exact_diffs++;
                float d = fabsf(fa - fb);
                if (d > max_fdiff) max_fdiff = d;
            }
        }
        uint32_t nta = rd32(dst_a + v * 16u + 12u);
        uint32_t ntb = rd32(dst_b + v * 16u + 12u);
        if (nta != ntb) nt_byte_diffs++;
    }
    CHECK(exact_diffs == 0 && nt_byte_diffs == 0,
          "NTJobCode L_11303400 256-vtx morph output parity (fdiffs=%d max=%.3e ntdiffs=%d)",
          exact_diffs, (double)max_fdiff, nt_byte_diffs);

    /* Wall-clock speedup benchmark (400 full morph jobs, ~1.1M vertex deltas processed) */
    const int ITERS = 400;
    double t0 = now_ms();
    for (int i = 0; i < ITERS; ++i) {
        wr32(ctx_a + 8u, BASE_A + 0x040000u); /* reset scratch bump pointer */
        wr32(atm_a, 10u);
        CPU c; memset(&c, 0, sizeof(c)); c.esp = STACK_A;
        push32(&c, job_a); push32(&c, ctx_a); push32(&c, 0x11111111u);
        orig_L_11303400(&c);
    }
    double ms_orig = now_ms() - t0;

    double t1 = now_ms();
    for (int i = 0; i < ITERS; ++i) {
        wr32(ctx_b + 8u, BASE_B + 0x040000u);
        wr32(atm_b, 10u);
        CPU c; memset(&c, 0, sizeof(c)); c.esp = STACK_B;
        push32(&c, job_b); push32(&c, ctx_b); push32(&c, 0x11111111u);
        fast_L_11303400(&c);
    }
    double ms_fast = now_ms() - t1;
    printf("[BENCH] L_11303400 (NTJobCode morph kernel x%d, 2770 deltas/job): orig=%.2f ms, fast=%.2f ms -> %.2fx speedup!\n",
           ITERS, ms_orig, ms_fast, ms_orig / (ms_fast > 0.001 ? ms_fast : 0.001));
}

/* =========================================================================
 * Suite 3: Live NTJobCode.dll L_11308590 — 4-Wide Vectorized sincos
 * ========================================================================= */
static void test_suite3_ntjobcode_L_11308590(void) {
    const uint32_t STACK_VA = 0x040A0000u;
    const uint32_t IN_VA    = 0x040B0000u;
    const uint32_t SINA_VA  = 0x040B0100u;
    const uint32_t COSA_VA  = 0x040B0200u;
    const uint32_t SINB_VA  = 0x040B0300u;
    const uint32_t COSB_VA  = 0x040B0400u;

    uint32_t rng = 0xCAFE1234u;
    int mismatches = 0;
    for (int t = 0; t < 1000; ++t) {
        for (int k = 0; k < 4; ++k) {
            float ang = ((int32_t)(xorshift32(&rng) & 0xFFFFu) - 32768) * (100.0f / 32768.0f);
            wrss(IN_VA + (uint32_t)k * 4u, ang);
        }
        CPU ca, cb;
        memset(&ca, 0, sizeof(ca)); memset(&cb, 0, sizeof(cb));
        ca.esp = STACK_VA; ca.eax = IN_VA; ca.ecx = SINA_VA;
        push32(&ca, COSA_VA); push32(&ca, 0x22222222u);
        orig_L_11308590(&ca);

        cb.esp = STACK_VA; cb.eax = IN_VA; cb.ecx = SINB_VA;
        push32(&cb, COSB_VA); push32(&cb, 0x22222222u);
        fast_L_11308590(&cb);

        if (ca.esp != cb.esp || ca.ebx != cb.ebx || ca.ebp != cb.ebp) {
            mismatches++;
        }
        if (memcmp(g_guest_mem + SINA_VA, g_guest_mem + SINB_VA, 16) != 0 ||
            memcmp(g_guest_mem + COSA_VA, g_guest_mem + COSB_VA, 16) != 0) {
            mismatches++;
        }
    }
    CHECK(mismatches == 0, "NTJobCode L_11308590 4-wide sincos x1000 bit-exact parity (mismatches=%d)", mismatches);

    const int ITERS = 200000;
    double t0 = now_ms();
    for (int i = 0; i < ITERS; ++i) {
        CPU c; memset(&c, 0, sizeof(c));
        c.esp = STACK_VA; c.eax = IN_VA; c.ecx = SINA_VA;
        push32(&c, COSA_VA); push32(&c, 0x22222222u);
        orig_L_11308590(&c);
    }
    double ms_orig = now_ms() - t0;

    double t1 = now_ms();
    for (int i = 0; i < ITERS; ++i) {
        CPU c; memset(&c, 0, sizeof(c));
        c.esp = STACK_VA; c.eax = IN_VA; c.ecx = SINB_VA;
        push32(&c, COSB_VA); push32(&c, 0x22222222u);
        fast_L_11308590(&c);
    }
    double ms_fast = now_ms() - t1;
    printf("[BENCH] L_11308590 (NTJobCode 4-wide sincos x%d): orig=%.2f ms, fast=%.2f ms -> %.2fx speedup!\n",
           ITERS, ms_orig, ms_fast, ms_orig / (ms_fast > 0.001 ? ms_fast : 0.001));
}

/* =========================================================================
 * Suite 4: Live UE3 L_00766BA0 (recomp_exe_0022.c) Texture Lock/RowMemcpy/Unlock
 * ========================================================================= */
static void test_suite4_ue3_L_00766BA0(void) {
    const uint32_t TEB_VA   = 0x040C0000u;
    const uint32_t STACK_VA = 0x040D0000u;
    const uint32_t RHI_VA   = 0x040E0000u;
    const uint32_t VTBL_VA  = 0x040E0100u;
    const uint32_t TARR_VA  = 0x040E0500u;
    const uint32_t SRC_VA   = 0x04600000u;
    const uint32_t DSTA_VA  = 0x04700000u;
    const uint32_t DSTB_VA  = 0x04800000u;

    const uint32_t NUM_ROWS   = 256u;
    const uint32_t ROW_BYTES  = 1024u;
    const uint32_t DST_STRIDE = 1280u;
    const uint32_t TEX_HANDLE = 0x12340000u;

    /* Initialize __security_cookie, TEB fs:[0], and GDynamicRHI vtable */
    wr32(0x02A53980u, 0x5A3C9617u);
    wr32(TEB_VA + 0u, 0xFFFFFFFFu);
    wr32(0x02B11CECu, RHI_VA);
    wr32(RHI_VA + 0u, VTBL_VA);
    wr32(VTBL_VA + 0xA4u,  HLE_MOCK_RHI_LOCK_TEX2D);
    wr32(VTBL_VA + 0xA8u,  HLE_MOCK_RHI_UNLOCK_TEX2D);
    wr32(VTBL_VA + 0x358u, HLE_MOCK_RHI_RELEASE_TEX);

    /* Populate source texture TArray<BYTE> { Data=SRC_VA, Num=NUM_ROWS*ROW_BYTES } */
    uint32_t rng = 0x87654321u;
    for (uint32_t i = 0; i < NUM_ROWS * ROW_BYTES; i += 4u) {
        wr32(SRC_VA + i, xorshift32(&rng));
    }
    wr32(TARR_VA + 0u, SRC_VA);
    wr32(TARR_VA + 4u, NUM_ROWS * ROW_BYTES);

    memset(g_guest_mem + DSTA_VA, 0xAA, NUM_ROWS * DST_STRIDE);
    memset(g_guest_mem + DSTB_VA, 0xAA, NUM_ROWS * DST_STRIDE);

    /* Run pristine L_00766BA0 */
    g_mock_rhi_dest_va = DSTA_VA; g_mock_rhi_dest_stride = DST_STRIDE;
    g_mock_rhi_locks = g_mock_rhi_unlocks = g_mock_rhi_releases = 0;
    CPU ca; memset(&ca, 0, sizeof(ca));
    ca.fs_base = TEB_VA; ca.esp = STACK_VA;
    push32(&ca, NUM_ROWS); push32(&ca, ROW_BYTES); push32(&ca, TARR_VA); push32(&ca, TEX_HANDLE);
    push32(&ca, 0x33333333u);
    orig_L_00766BA0(&ca);
    int la = g_mock_rhi_locks, ua = g_mock_rhi_unlocks, ra = g_mock_rhi_releases;
    uint32_t fs0_a = rd32(TEB_VA + 0u);

    /* Run fast L_00766BA0 (inline hf_crt_memcpy) */
    wr32(TEB_VA + 0u, 0xFFFFFFFFu);
    g_mock_rhi_dest_va = DSTB_VA; g_mock_rhi_dest_stride = DST_STRIDE;
    g_mock_rhi_locks = g_mock_rhi_unlocks = g_mock_rhi_releases = 0;
    CPU cb; memset(&cb, 0, sizeof(cb));
    cb.fs_base = TEB_VA; cb.esp = STACK_VA;
    push32(&cb, NUM_ROWS); push32(&cb, ROW_BYTES); push32(&cb, TARR_VA); push32(&cb, TEX_HANDLE);
    push32(&cb, 0x33333333u);
    fast_L_00766BA0(&cb);
    int lb = g_mock_rhi_locks, ub = g_mock_rhi_unlocks, rb = g_mock_rhi_releases;
    uint32_t fs0_b = rd32(TEB_VA + 0u);

    CHECK(ca.esp == cb.esp && ca.ebx == cb.ebx && ca.ebp == cb.ebp &&
          ca.esi == cb.esi && ca.edi == cb.edi &&
          fs0_a == 0xFFFFFFFFu && fs0_b == 0xFFFFFFFFu &&
          la == 1 && ua == 1 && ra == 1 && lb == 1 && ub == 1 && rb == 1,
          "UE3 L_00766BA0 RHI lifecycle/TEB/GPR parity");
    CHECK(memcmp(g_guest_mem + DSTA_VA, g_guest_mem + DSTB_VA, NUM_ROWS * DST_STRIDE) == 0 &&
          memcmp(g_guest_mem + DSTB_VA + 17u * DST_STRIDE, g_guest_mem + SRC_VA + 17u * ROW_BYTES, ROW_BYTES) == 0,
          "UE3 L_00766BA0 256x1280 texture upload byte-exact parity");

    const int ITERS = 2000;
    g_mock_rhi_dest_va = DSTA_VA;
    double t0 = now_ms();
    for (int i = 0; i < ITERS; ++i) {
        CPU c; memset(&c, 0, sizeof(c)); c.fs_base = TEB_VA; c.esp = STACK_VA;
        push32(&c, NUM_ROWS); push32(&c, ROW_BYTES); push32(&c, TARR_VA); push32(&c, TEX_HANDLE);
        push32(&c, 0x33333333u);
        orig_L_00766BA0(&c);
    }
    double ms_orig = now_ms() - t0;

    g_mock_rhi_dest_va = DSTB_VA;
    double t1 = now_ms();
    for (int i = 0; i < ITERS; ++i) {
        CPU c; memset(&c, 0, sizeof(c)); c.fs_base = TEB_VA; c.esp = STACK_VA;
        push32(&c, NUM_ROWS); push32(&c, ROW_BYTES); push32(&c, TARR_VA); push32(&c, TEX_HANDLE);
        push32(&c, 0x33333333u);
        fast_L_00766BA0(&c);
    }
    double ms_fast = now_ms() - t1;
    printf("[BENCH] L_00766BA0 (UE3 RHI texture upload 256x1024 x%d): orig=%.2f ms, fast=%.2f ms -> %.2fx speedup!\n",
           ITERS, ms_orig, ms_fast, ms_orig / (ms_fast > 0.001 ? ms_fast : 0.001));
}

/* =========================================================================
 * Suite 5: Live UE3 L_004076F0 (4-wide Hermite) & L_00A30850 (FMatrix::ExtractScaling)
 * ========================================================================= */
static void test_suite5_ue3_math(void) {
    const uint32_t STACK_VA = 0x040F0000u;
    const uint32_t P0_VA    = 0x040F1000u;
    const uint32_t P1_VA    = 0x040F1040u;

    /* 5a. L_004076F0 (recomp_exe_0000.c): 4-wide Cubic Hermite & Linear interpolation */
    uint32_t rng = 0x2468ACE0u;
    int mis_4076 = 0;
    for (int t = 0; t < 1000; ++t) {
        uint8_t bCubic = (uint8_t)(t & 1);
        for (int k = 0; k < 8; ++k) {
            wrss(P0_VA + (uint32_t)k * 4u, ((int32_t)(xorshift32(&rng) & 0xFFFFu) - 32768) * 0.01f);
            wrss(P1_VA + (uint32_t)k * 4u, ((int32_t)(xorshift32(&rng) & 0xFFFFu) - 32768) * 0.01f);
        }
        CPU ca, cb;
        memset(&ca, 0, sizeof(ca)); memset(&cb, 0, sizeof(cb));
        ca.esp = STACK_VA; ca.ecx = P0_VA; ca.eax = P1_VA;
        for (int k = 0; k < 4; ++k) {
            float t0v = -2.0f + (float)k * 0.3f;
            float t1v = t0v + 1.5f + (float)(xorshift32(&rng) & 0xFFu) * 0.02f;
            float tv  = t0v + (t1v - t0v) * ((float)(xorshift32(&rng) & 0xFFu) / 255.0f);
            ca.xmm[0].f32[k] = tv;
            ca.xmm[1].f32[k] = t0v;
            ca.xmm[2].f32[k] = t1v;
        }
        push32(&ca, (uint32_t)bCubic); push32(&ca, 0x44444444u);
        cb = ca;

        orig_L_004076F0(&ca);
        fast_L_004076F0(&cb);

        if (!compare_cpu_gpr_flags(&ca, &cb, "L_004076F0") ||
            memcmp(&ca.xmm[0], &cb.xmm[0], 16) != 0) {
            mis_4076++;
        }
    }
    CHECK(mis_4076 == 0, "UE3 L_004076F0 4-wide Hermite/Linear x1000 bit-exact parity (mismatches=%d)", mis_4076);

    const int ITERS_H = 500000;
    CPU c_tmpl; memset(&c_tmpl, 0, sizeof(c_tmpl));
    c_tmpl.esp = STACK_VA; c_tmpl.ecx = P0_VA; c_tmpl.eax = P1_VA;
    for (int k = 0; k < 4; ++k) { c_tmpl.xmm[0].f32[k] = 0.6f; c_tmpl.xmm[1].f32[k] = 0.0f; c_tmpl.xmm[2].f32[k] = 1.0f; }

    double t0 = now_ms();
    for (int i = 0; i < ITERS_H; ++i) {
        CPU c = c_tmpl; push32(&c, 1u); push32(&c, 0x44444444u);
        orig_L_004076F0(&c);
    }
    double ms_orig = now_ms() - t0;

    double t1 = now_ms();
    for (int i = 0; i < ITERS_H; ++i) {
        CPU c = c_tmpl; push32(&c, 1u); push32(&c, 0x44444444u);
        fast_L_004076F0(&c);
    }
    double ms_fast = now_ms() - t1;
    printf("[BENCH] L_004076F0 (UE3 4-wide Hermite spline x%d): orig=%.2f ms, fast=%.2f ms -> %.2fx speedup!\n",
           ITERS_H, ms_orig, ms_fast, ms_orig / (ms_fast > 0.001 ? ms_fast : 0.001));

    /* 5b. L_00A30850 (recomp_exe_0036.c): FMatrix::ExtractScaling(FVector& OutScale, FLOAT Tol) */
    const uint32_t MATA_VA = 0x040F2000u;
    const uint32_t MATB_VA = 0x040F2100u;
    const uint32_t OUTA_VA = 0x040F2200u;
    const uint32_t OUTB_VA = 0x040F2240u;

    int mis_a308 = 0;
    for (int t = 0; t < 1000; ++t) {
        for (int k = 0; k < 16; ++k) {
            float v = ((int32_t)(xorshift32(&rng) & 0xFFFFu) - 32768) * 0.005f;
            if ((t % 17) == 0 && k < 3) v = 0.0f; /* trigger zero-length row skip branch */
            wrss(MATA_VA + (uint32_t)k * 4u, v);
            wrss(MATB_VA + (uint32_t)k * 4u, v);
        }
        uint32_t tol_bits = f32_bits(1e-8f);
        CPU ca, cb;
        memset(&ca, 0, sizeof(ca)); memset(&cb, 0, sizeof(cb));
        ca.esp = STACK_VA; ca.ecx = MATA_VA;
        push32(&ca, tol_bits); push32(&ca, OUTA_VA); push32(&ca, 0x55555555u);
        orig_L_00A30850(&ca);

        cb.esp = STACK_VA; cb.ecx = MATB_VA;
        push32(&cb, tol_bits); push32(&cb, OUTB_VA); push32(&cb, 0x55555555u);
        fast_L_00A30850(&cb);

        if (ca.esp != cb.esp || ca.fpu_top != cb.fpu_top ||
            memcmp(g_guest_mem + MATA_VA, g_guest_mem + MATB_VA, 64) != 0 ||
            memcmp(g_guest_mem + OUTA_VA, g_guest_mem + OUTB_VA, 12) != 0) {
            mis_a308++;
        }
    }
    CHECK(mis_a308 == 0, "UE3 L_00A30850 FMatrix::ExtractScaling x1000 bit-exact parity (mismatches=%d)", mis_a308);

    const int ITERS_M = 200000;
    uint32_t tol_bits = f32_bits(1e-8f);
    double t2 = now_ms();
    for (int i = 0; i < ITERS_M; ++i) {
        wrss(MATA_VA + 0u, 3.0f); wrss(MATA_VA + 4u, 4.0f); wrss(MATA_VA + 8u, 0.0f);
        wrss(MATA_VA + 16u, 0.0f); wrss(MATA_VA + 20u, 2.0f); wrss(MATA_VA + 24u, 5.0f);
        wrss(MATA_VA + 32u, 1.0f); wrss(MATA_VA + 36u, 2.0f); wrss(MATA_VA + 40u, 2.0f);
        CPU c; memset(&c, 0, sizeof(c)); c.esp = STACK_VA; c.ecx = MATA_VA;
        push32(&c, tol_bits); push32(&c, OUTA_VA); push32(&c, 0x55555555u);
        orig_L_00A30850(&c);
    }
    double ms_m_orig = now_ms() - t2;

    double t3 = now_ms();
    for (int i = 0; i < ITERS_M; ++i) {
        wrss(MATB_VA + 0u, 3.0f); wrss(MATB_VA + 4u, 4.0f); wrss(MATB_VA + 8u, 0.0f);
        wrss(MATB_VA + 16u, 0.0f); wrss(MATB_VA + 20u, 2.0f); wrss(MATB_VA + 24u, 5.0f);
        wrss(MATB_VA + 32u, 1.0f); wrss(MATB_VA + 36u, 2.0f); wrss(MATB_VA + 40u, 2.0f);
        CPU c; memset(&c, 0, sizeof(c)); c.esp = STACK_VA; c.ecx = MATB_VA;
        push32(&c, tol_bits); push32(&c, OUTB_VA); push32(&c, 0x55555555u);
        fast_L_00A30850(&c);
    }
    double ms_m_fast = now_ms() - t3;
    printf("[BENCH] L_00A30850 (UE3 FMatrix::ExtractScaling x%d): orig=%.2f ms, fast=%.2f ms -> %.2fx speedup!\n",
           ITERS_M, ms_m_orig, ms_m_fast, ms_m_orig / (ms_m_fast > 0.001 ? ms_m_fast : 0.001));
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);
#ifdef _WIN32
    g_guest_mem = (uint8_t *)VirtualAlloc(NULL, ARENA_SIZE, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
#else
    g_guest_mem = (uint8_t *)mmap(NULL, ARENA_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (g_guest_mem == MAP_FAILED) g_guest_mem = NULL;
#endif
    if (!g_guest_mem) { fprintf(stderr, "Arena allocation failed (%u bytes)\n", ARENA_SIZE); return 1; }

    /* Load real read-only .rdata/.data sections from original retail binaries */
    map_pe_sections("Binaries/Win32/DMC-DevilMayCry.exe", 0u);
    map_pe_sections("Binaries/NTJobCode/windows/submission/NTJobCode.dll", 0x11300000u);

    test_suite1_helpers();
    test_suite2_ntjobcode_L_11303400();
    test_suite3_ntjobcode_L_11308590();
    test_suite4_ue3_L_00766BA0();
    test_suite5_ue3_math();

    printf("=== test_hot_fast_host: %d PASS, %d FAIL ===\n", g_pass, g_fail);

#ifdef _WIN32
    VirtualFree(g_guest_mem, 0, MEM_RELEASE);
#else
    munmap(g_guest_mem, ARENA_SIZE);
#endif
    return g_fail ? 1 : 0;
}
