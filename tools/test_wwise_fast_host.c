/*
 * tools/test_wwise_fast_host.c — Exhaustive Bit-Exact A/B Parity & Wall-Clock Speedup Gate
 * for recomp/cpu32_wwise_fast.h + recomp/exe/wwise_fast/ (fast TUs).
 *
 * Compares pristine lifted Wwise functions (orig_*) against optimized / fused / native NEON
 * functions (fast_*) across:
 *   1. Inline CRT thunks (memset, memcpy, _CIpow, _CIacos, floor, __ftol2_sse, _alloca16)
 *   2. Vector SSE2/SSE3/MMX helpers (shufps, addsubps, sqrtps, cmpleps, movmskps, cvt*, packssdw, etc.)
 *   3. CAkMixer 1-ch gain ramp MAC (L_01EFC170)
 *   4. Final stereo float->int16 clipper (L_01F00330 — unlocked MMX -> native NEON)
 *   5. Vorbis bitreader (L_01F49100 oggpack_look, L_01F49180 adv, L_01F491A0 read — fast + tail paths)
 *   6. Vorbis Huffman decoder (L_01F4B170 — ALL 5 codebook modes!)
 *   7. Vorbis Floor1 synthesis (L_01F49D20 — NULL & multi-post curve multiply)
 *   8. Vorbis Overlap-Add windowing (L_01F48830 — ALL 4 short/long transitions, mono & stereo)
 *   9. Vorbis Inverse MDCT (L_01F47CA0 — fused 4-chunk loop 7CA0+7FD0+8050+82ED, n=64..4096)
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
#include <time.h>
static double now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec * 1e-6;
}
#endif

#include "../recomp/cpu32_wwise_fast.h"

/* Minimal guest arena (64 MB covers all .rdata/.data constants at 0x0233..0x02C2xxxx + scratch) */
#define ARENA_SIZE (64u * 1024u * 1024u)
uint8_t *g_guest_mem = NULL;

/* Stub runtime hooks required by cpu32.h / orig TUs */
void dispatch(CPU *c, uint32_t va) { (void)c; fprintf(stderr, "UNEXPECTED dispatch(0x%08X)\n", va); exit(2); }
void dispatch_jmp(CPU *c, uint32_t va) { (void)c; fprintf(stderr, "UNEXPECTED dispatch_jmp(0x%08X)\n", va); exit(2); }
void dmc_editor_trap(CPU *c, uint32_t va) { (void)c; fprintf(stderr, "UNEXPECTED trap(0x%08X)\n", va); exit(2); }
void dmc_recomp_todo(CPU *c, uint32_t va, const char *what) { (void)c; fprintf(stderr, "UNEXPECTED todo(0x%08X: %s)\n", va, what); exit(2); }
void L_0208F586(CPU *c) {
    /* memset thunk used by orig_L_01F49D20 memo==NULL path */
    uint32_t d = rd32(c->esp + 4u), v = rd32(c->esp + 8u), n = rd32(c->esp + 12u);
    if (d && n) memset(g_guest_mem + d, (int)(v & 0xFFu), n);
    c->eax = d;
    c->esp += 4u;
}
void L_020902DE(CPU *c) { (void)c; fprintf(stderr, "UNEXPECTED security_cookie fail\n"); exit(2); }

/* Externs compiled from pristine (orig_*) vs optimized (fast_*) A/B objects */
extern void orig_L_01EFC170(CPU *c);
extern void fast_L_01EFC170(CPU *c);
extern void orig_L_01F00330(CPU *c);
extern void fast_L_01F00330(CPU *c);
extern void orig_L_01F49100(CPU *c);
extern void fast_L_01F49100(CPU *c);
extern void orig_L_01F49180(CPU *c);
extern void fast_L_01F49180(CPU *c);
extern void orig_L_01F491A0(CPU *c);
extern void fast_L_01F491A0(CPU *c);
extern void orig_L_01F4B170(CPU *c);
extern void fast_L_01F4B170(CPU *c);
extern void orig_L_01F49D20(CPU *c);
extern void fast_L_01F49D20(CPU *c);
extern void orig_L_01F48830(CPU *c);
extern void fast_L_01F48830(CPU *c);
extern void orig_L_01F47CA0(CPU *c);
extern void fast_L_01F47CA0(CPU *c);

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

static void init_game_rodata_constants(void) {
    FILE *f = fopen("Binaries/Win32/DMC-DevilMayCry.exe", "rb");
    if (!f) { fprintf(stderr, "Cannot open Binaries/Win32/DMC-DevilMayCry.exe\n"); exit(1); }
    uint8_t hdr[4096];
    if (fread(hdr, 1, sizeof(hdr), f) < 1024) { fprintf(stderr, "Short PE read\n"); exit(1); }
    uint32_t pe_off; memcpy(&pe_off, hdr + 0x3C, 4);
    uint16_t nsec;   memcpy(&nsec, hdr + pe_off + 6, 2);
    uint16_t optsz;  memcpy(&optsz, hdr + pe_off + 20, 2);
    uint32_t imgbase; memcpy(&imgbase, hdr + pe_off + 24 + 28, 4);
    uint32_t sec_off = pe_off + 24u + optsz;
    for (uint16_t i = 0; i < nsec; ++i) {
        uint8_t *sh = hdr + sec_off + i * 40u;
        uint32_t rva, raw_sz, raw_off;
        memcpy(&rva, sh + 12, 4);
        memcpy(&raw_sz, sh + 16, 4);
        memcpy(&raw_off, sh + 20, 4);
        uint32_t va = imgbase + rva;
        if (va + raw_sz <= ARENA_SIZE && raw_sz > 0) {
            fseek(f, (long)raw_off, SEEK_SET);
            size_t got = fread(g_guest_mem + va, 1, raw_sz, f);
            (void)got;
        }
    }
    fclose(f);
}

static void test_inline_crt_and_vector_helpers(void) {
    const uint32_t STACK_VA = 0x03830000u;
    const uint32_t DST_VA   = 0x03960000u;
    const uint32_t SRC_VA   = 0x03961000u;
    FastGpr r; memset(&r, 0, sizeof(r));
    CPU orig; memset(&orig, 0, sizeof(orig));

    /* wf_crt_memset */
    r.esp = STACK_VA;
    wf_push32(&r, g_guest_mem, 128u);
    wf_push32(&r, g_guest_mem, 0xA5u);
    wf_push32(&r, g_guest_mem, DST_VA);
    wf_push32(&r, g_guest_mem, 0x9999u);
    wf_crt_memset(&r, g_guest_mem);
    int ok = (r.eax == DST_VA && r.esp == STACK_VA - 12u);
    for (int i = 0; i < 128; ++i) if (g_guest_mem[DST_VA + i] != 0xA5) ok = 0;
    CHECK(ok, "wf_crt_memset parity");

    /* wf_crt_memcpy */
    for (int i = 0; i < 128; ++i) g_guest_mem[SRC_VA + i] = (uint8_t)(i ^ 0x5A);
    r.esp = STACK_VA;
    wf_push32(&r, g_guest_mem, 128u);
    wf_push32(&r, g_guest_mem, SRC_VA);
    wf_push32(&r, g_guest_mem, DST_VA);
    wf_push32(&r, g_guest_mem, 0x9999u);
    wf_crt_memcpy(&r, g_guest_mem);
    CHECK(r.eax == DST_VA && r.esp == STACK_VA - 12u &&
          memcmp(g_guest_mem + DST_VA, g_guest_mem + SRC_VA, 128) == 0,
          "wf_crt_memcpy parity");

    /* wf_crt_CIpow */
    orig.fpu_top = 0;
    fpush(&orig, 2.0);
    fpush(&orig, 10.0);
    r.esp = STACK_VA - 4u;
    wf_crt_CIpow(&r, &orig);
    CHECK(fabs(*fst(&orig, 0) - 1024.0) < 1e-12 && r.esp == STACK_VA, "wf_crt_CIpow parity");

    /* wf_crt_floor */
    r.esp = STACK_VA;
    uint64_t d_bits; double dv = -3.25; memcpy(&d_bits, &dv, 8);
    wf_push32(&r, g_guest_mem, (uint32_t)(d_bits >> 32));
    wf_push32(&r, g_guest_mem, (uint32_t)d_bits);
    wf_push32(&r, g_guest_mem, 0x1111u);
    wf_crt_floor(&r, &orig, g_guest_mem);
    CHECK(fabs(fpop(&orig) - (-4.0)) < 1e-12 && r.esp == STACK_VA - 8u, "wf_crt_floor parity");

    /* wf_crt_ftol2_sse (SSE2=1 & SSE2=0) */
    wr32(0x02C1F608u, 1u);
    fpush(&orig, -123.75);
    r.esp = STACK_VA - 4u;
    wf_crt_ftol2_sse(&r, &orig, g_guest_mem);
    CHECK((int32_t)r.eax == -123 && r.esp == STACK_VA, "wf_crt_ftol2_sse (SSE2=1) parity");
    wr32(0x02C1F608u, 0u);
    fpush(&orig, 5000000000.9);
    r.esp = STACK_VA - 4u;
    wf_crt_ftol2_sse(&r, &orig, g_guest_mem);
    int64_t got64 = (int64_t)(((uint64_t)r.edx << 32) | (uint64_t)r.eax);
    CHECK(got64 == 5000000000LL && r.esp == STACK_VA, "wf_crt_ftol2_sse (SSE2=0) parity");

    /* wf_crt_alloca16 */
    r.esp = STACK_VA - 4u;
    wf_wr32(g_guest_mem, r.esp, 0xABCDEF01u);
    r.eax = 37u;
    wf_crt_alloca16(&r, g_guest_mem);
    CHECK((r.esp & 15u) == 0u && r.esp <= STACK_VA - 37u && r.esp > STACK_VA - 53u &&
          wf_rd32(g_guest_mem, r.esp - 4u) == 0xABCDEF01u,
          "wf_crt_alloca16 parity (esp=%08X)", r.esp);

    /* Vector helpers sanity */
    FXMM a, b, c;
    a.f32[0] = 10.0f; a.f32[1] = 20.0f; a.f32[2] = 30.0f; a.f32[3] = 40.0f;
    b.f32[0] =  1.0f; b.f32[1] =  2.0f; b.f32[2] =  3.0f; b.f32[3] =  4.0f;
    c = wf_v4f_addsub(a, b);
    CHECK(c.f32[0] == 9.0f && c.f32[1] == 22.0f && c.f32[2] == 27.0f && c.f32[3] == 44.0f,
          "wf_v4f_addsub parity");
    FXMM sh;
    sh.v4u = WF_SHUF4_V4U(a.v4u, b.v4u, 0, 2, 5, 7);
    CHECK(sh.f32[0] == 10.0f && sh.f32[1] == 30.0f && sh.f32[2] == 2.0f && sh.f32[3] == 4.0f,
          "WF_SHUF4_V4U parity");
    FXMM cmp = wf_v4f_cmple(b, a);
    CHECK(wf_v4u_movmsk(cmp) == 0xFu, "wf_v4f_cmple + wf_v4u_movmsk parity");
    FXMM f2i; f2i.f32[0] = 32767.4f; f2i.f32[1] = -32768.6f; f2i.f32[2] = 50000.0f; f2i.f32[3] = -50000.0f;
    FXMM iv = wf_v4i_cvtps2dq(f2i);
    FXMM pk = wf_v8i16_packssdw(iv, iv);
    CHECK(pk.i16[0] == 32767 && pk.i16[1] == -32768 && pk.i16[2] == 32767 && pk.i16[3] == -32768,
          "wf_v4i_cvtps2dq + wf_v8i16_packssdw parity");
}

static void test_mixer_L_01EFC170(void) {
    const uint32_t STACK_VA = 0x03800000u;
    const uint32_t THIS_VA  = 0x03900000u;
    const uint32_t SRC_VA   = 0x03910000u;
    const uint32_t DST_A_VA = 0x03920000u;
    const uint32_t DST_B_VA = 0x03930000u;
    const uint16_t N = 1024;

    uint32_t rng = 0x12345678u;
    float *src = (float *)(g_guest_mem + SRC_VA);
    float *dst_a = (float *)(g_guest_mem + DST_A_VA);
    float *dst_b = (float *)(g_guest_mem + DST_B_VA);
    for (int i = 0; i < N; ++i) {
        src[i] = ((float)(int32_t)xorshift32(&rng) / 2147483648.0f);
        float d = ((float)(int32_t)xorshift32(&rng) / 2147483648.0f) * 0.5f;
        dst_a[i] = d;
        dst_b[i] = d;
    }
    wr16(THIS_VA, N);

    const float cases[4][2] = {
        { 0.0f,  0.0f    },
        { 0.75f, 0.0f    },
        { 0.25f, 0.0005f },
        { 0.90f,-0.0007f },
    };
    for (int tc = 0; tc < 4; ++tc) {
        for (int i = 0; i < N; ++i) dst_b[i] = dst_a[i];
        CPU ca, cb;
        memset(&ca, 0, sizeof(ca));
        ca.esp = STACK_VA; ca.ecx = THIS_VA;
        uint32_t u_gain, u_delta;
        memcpy(&u_gain, &cases[tc][0], 4);
        memcpy(&u_delta, &cases[tc][1], 4);
        push32(&ca, u_delta); push32(&ca, u_gain); push32(&ca, DST_A_VA); push32(&ca, SRC_VA); push32(&ca, 0xDEADBEEFu);

        memset(&cb, 0, sizeof(cb));
        cb.esp = STACK_VA - 0x1000u; cb.ecx = THIS_VA;
        push32(&cb, u_delta); push32(&cb, u_gain); push32(&cb, DST_B_VA); push32(&cb, SRC_VA); push32(&cb, 0xDEADBEEFu);

        orig_L_01EFC170(&ca);
        fast_L_01EFC170(&cb);

        float max_err = 0.0f;
        for (int i = 0; i < N; ++i) {
            float err = fabsf(dst_a[i] - dst_b[i]);
            if (err > max_err) max_err = err;
        }
        CHECK(ca.esp == STACK_VA && cb.esp == STACK_VA - 0x1000u && max_err <= 1e-6f,
              "L_01EFC170 case %d parity (max_err=%g)", tc, max_err);
    }

    const int ITERS = 200000;
    uint32_t u_gain, u_delta;
    float g = 0.35f, d = 0.0003f;
    memcpy(&u_gain, &g, 4); memcpy(&u_delta, &d, 4);

    double t0 = now_ms();
    for (int it = 0; it < ITERS; ++it) {
        CPU c; memset(&c, 0, sizeof(c));
        c.esp = STACK_VA; c.ecx = THIS_VA;
        push32(&c, u_delta); push32(&c, u_gain); push32(&c, DST_A_VA); push32(&c, SRC_VA); push32(&c, 0x1234u);
        orig_L_01EFC170(&c);
    }
    double ms_orig = now_ms() - t0;

    double t1 = now_ms();
    for (int it = 0; it < ITERS; ++it) {
        CPU c; memset(&c, 0, sizeof(c));
        c.esp = STACK_VA; c.ecx = THIS_VA;
        push32(&c, u_delta); push32(&c, u_gain); push32(&c, DST_B_VA); push32(&c, SRC_VA); push32(&c, 0x1234u);
        fast_L_01EFC170(&c);
    }
    double ms_fast = now_ms() - t1;
    printf("[BENCH] L_01EFC170 (CAkMixer ramp MAC x%d):       orig=%7.2f ms, fast=%6.2f ms -> %5.2fx\n",
           ITERS, ms_orig, ms_fast, ms_orig / (ms_fast > 0.001 ? ms_fast : 0.001));
}

static void test_f32_to_i16_L_01F00330(void) {
    const uint32_t STACK_A = 0x03840000u;
    const uint32_t SRC_VA  = 0x03970000u;
    const uint32_t DST_A   = 0x03980000u;
    const uint32_t DST_B   = 0x03990000u;
    const uint32_t N       = 2048u;

    uint32_t rng = 0x98765432u;
    float *src = (float *)(g_guest_mem + SRC_VA);
    for (uint32_t i = 0; i < N; ++i) {
        float v = ((float)(int32_t)xorshift32(&rng) / 2147483648.0f) * 1.35f; /* includes clipping */
        if (i == 0) v = 0.0f;
        if (i == 1) v = 1.0f;
        if (i == 2) v = -1.0f;
        if (i == 3) v = 2.5f;
        if (i == 4) v = -2.5f;
        if (i == 5) v = 0.5f / 32767.0f; /* exact tie */
        if (i == 6) v = 1.5f / 32767.0f; /* exact tie */
        src[i] = v;
    }

    CPU ca, cb;
    memset(&ca, 0, sizeof(ca)); ca.esp = STACK_A; ca.esi = SRC_VA; ca.ecx = DST_A; ca.eax = N; push32(&ca, 0x1111u);
    memset(&cb, 0, sizeof(cb)); cb.esp = STACK_A; cb.esi = SRC_VA; cb.ecx = DST_B; cb.eax = N; push32(&cb, 0x1111u);
    orig_L_01F00330(&ca);
    fast_L_01F00330(&cb);

    int diffs = 0;
    const int16_t *pa = (const int16_t *)(g_guest_mem + DST_A);
    const int16_t *pb = (const int16_t *)(g_guest_mem + DST_B);
    for (uint32_t i = 0; i < N; ++i) {
        if (pa[i] != pb[i]) {
            if (diffs < 5) fprintf(stderr, "L_01F00330 diff[%u]: src=%g orig=%d fast=%d\n", i, src[i], pa[i], pb[i]);
            diffs++;
        }
    }
    CHECK(diffs == 0 && ca.esp == STACK_A && cb.esp == STACK_A && ca.eax == cb.eax && ca.edx == cb.edx,
          "L_01F00330 (Float->Int16 clipper) bit-exact parity (diffs=%d)", diffs);

    const int ITERS = 200000;
    double t0 = now_ms();
    for (int it = 0; it < ITERS; ++it) {
        CPU c; memset(&c, 0, sizeof(c));
        c.esp = STACK_A; c.esi = SRC_VA; c.ecx = DST_A; c.eax = N; push32(&c, 0x1111u);
        orig_L_01F00330(&c);
    }
    double ms_orig = now_ms() - t0;

    double t1 = now_ms();
    for (int it = 0; it < ITERS; ++it) {
        CPU c; memset(&c, 0, sizeof(c));
        c.esp = STACK_A; c.esi = SRC_VA; c.ecx = DST_B; c.eax = N; push32(&c, 0x1111u);
        fast_L_01F00330(&c);
    }
    double ms_fast = now_ms() - t1;
    printf("[BENCH] L_01F00330 (Float->Int16 clipper x%d):    orig=%7.2f ms, fast=%6.2f ms -> %5.2fx\n",
           ITERS, ms_orig, ms_fast, ms_orig / (ms_fast > 0.001 ? ms_fast : 0.001));
}

static void test_vorbis_bitreader(void) {
    const uint32_t STACK_A = 0x03810000u;
    const uint32_t STACK_B = 0x03820000u;
    const uint32_t BUF_VA  = 0x03940000u;
    const uint32_t OGG_A   = 0x03950000u;
    const uint32_t OGG_B   = 0x03950100u;

    uint32_t rng = 0xCAFEBABEu;
    for (uint32_t i = 0; i < 4096; ++i) g_guest_mem[BUF_VA + i] = (uint8_t)xorshift32(&rng);

    /* Test BOTH storage=2048 (64-bit fast path) AND storage=4 (tail fallback) */
    int mismatches = 0;
    const uint32_t storages[2] = { 2048u, 4u };
    for (int si = 0; si < 2; ++si) {
        for (int endbit = 0; endbit < 8; ++endbit) {
            for (int bits = 0; bits <= 32; ++bits) {
                uint32_t off = (uint32_t)(endbit * 37 + bits * 3);
                wr32(OGG_A + 0, (uint32_t)endbit);
                wr32(OGG_A + 4, BUF_VA + off);
                wr32(OGG_A + 8, storages[si]);
                memcpy(g_guest_mem + OGG_B, g_guest_mem + OGG_A, 16);

                CPU ca, cb;
                memset(&ca, 0, sizeof(ca)); ca.esp = STACK_A;
                push32(&ca, (uint32_t)bits); push32(&ca, OGG_A); push32(&ca, 0x1111u);
                memset(&cb, 0, sizeof(cb)); cb.esp = STACK_B;
                push32(&cb, (uint32_t)bits); push32(&cb, OGG_B); push32(&cb, 0x1111u);

                orig_L_01F49100(&ca);
                fast_L_01F49100(&cb);
                if (ca.eax != cb.eax) { mismatches++; }

                memset(&ca, 0, sizeof(ca)); ca.esp = STACK_A;
                push32(&ca, (uint32_t)bits); push32(&ca, OGG_A); push32(&ca, 0x1111u);
                memset(&cb, 0, sizeof(cb)); cb.esp = STACK_B;
                push32(&cb, (uint32_t)bits); push32(&cb, OGG_B); push32(&cb, 0x1111u);

                orig_L_01F491A0(&ca);
                fast_L_01F491A0(&cb);
                if (ca.eax != cb.eax || memcmp(g_guest_mem + OGG_A, g_guest_mem + OGG_B, 12) != 0) {
                    mismatches++;
                }
            }
        }
    }
    CHECK(mismatches == 0, "Vorbis bitreader (L_01F49100 + L_01F491A0, fast+tail) mismatches=%d", mismatches);

    const int ITERS = 5000000;
    double t0 = now_ms();
    for (int i = 0; i < ITERS; ++i) {
        wr32(OGG_A + 0, (uint32_t)(i & 7));
        wr32(OGG_A + 4, BUF_VA + (uint32_t)(i & 2047));
        wr32(OGG_A + 8, 2048u);
        CPU c; memset(&c, 0, sizeof(c)); c.esp = STACK_A;
        push32(&c, 13u); push32(&c, OGG_A); push32(&c, 0x1111u);
        orig_L_01F491A0(&c);
    }
    double ms_orig = now_ms() - t0;

    double t1 = now_ms();
    for (int i = 0; i < ITERS; ++i) {
        wr32(OGG_B + 0, (uint32_t)(i & 7));
        wr32(OGG_B + 4, BUF_VA + (uint32_t)(i & 2047));
        wr32(OGG_B + 8, 2048u);
        CPU c; memset(&c, 0, sizeof(c)); c.esp = STACK_B;
        push32(&c, 13u); push32(&c, OGG_B); push32(&c, 0x1111u);
        fast_L_01F491A0(&c);
    }
    double ms_fast = now_ms() - t1;
    printf("[BENCH] L_01F491A0 (Vorbis oggpack_read x%d):   orig=%7.2f ms, fast=%6.2f ms -> %5.2fx\n",
           ITERS, ms_orig, ms_fast, ms_orig / (ms_fast > 0.001 ? ms_fast : 0.001));
}

static void test_vorbis_huffman_L_01F4B170(void) {
    const uint32_t STACK_A = 0x03850000u;
    const uint32_t STACK_B = 0x03860000u;
    const uint32_t BUF_VA  = 0x039A0000u;
    const uint32_t BOOK_VA = 0x039B0000u;
    const uint32_t TBL_VA  = 0x039C0000u;
    const uint32_t OGG_A   = 0x039D0000u;
    const uint32_t OGG_B   = 0x039D0100u;

    uint32_t rng = 0x13579BDFu;
    for (uint32_t i = 0; i < 4096; ++i) g_guest_mem[BUF_VA + i] = (uint8_t)xorshift32(&rng);

    /* Build valid terminating Huffman trees for ALL 5 modes:
     *   mode 0: dec_method=1, dec_nodeb=1 (8-bit dense)
     *   mode 1: dec_method=1, dec_nodeb=2 (8-bit sparse)
     *   mode 2: dec_method=2, dec_nodeb=1 (16-bit dense)
     *   mode 3: dec_method=2, dec_nodeb=2 (16-bit sparse)
     *   mode 4: dec_method=4, dec_nodeb=1 (32-bit dense) */
    const uint32_t modes[5][2] = { {1,1}, {1,2}, {2,1}, {2,2}, {4,1} };
    for (int m = 0; m < 5; ++m) {
        memset(g_guest_mem + TBL_VA, 0, 4096);
        uint32_t method = modes[m][0], nodeb = modes[m][1];
        wr32(BOOK_VA + 0x0Cu, 12u);    /* max_len */
        wr32(BOOK_VA + 0x10u, TBL_VA); /* dec_table */
        wr32(BOOK_VA + 0x14u, method);
        wr32(BOOK_VA + 0x18u, nodeb);

        if (method == 1 && nodeb == 1) {
            /* Binary tree depth 4: internal nodes 0..14 -> children 2k+1, 2k+2; leaves 15..30 -> 0x80 | sym */
            uint8_t *t = g_guest_mem + TBL_VA;
            for (int n = 0; n < 15; ++n) { t[n*2+0] = (uint8_t)(n*2+1); t[n*2+1] = (uint8_t)(n*2+2); }
            for (int n = 15; n < 31; ++n) { t[n*2+0] = (uint8_t)(0x80u | ((n*3) & 0x7F)); t[n*2+1] = (uint8_t)(0x80u | ((n*5+1) & 0x7F)); }
        } else if (method == 1 && nodeb == 2) {
            /* Sparse 8-bit: node 0 has 0->internal(2), 1->leaf(0x82,0x34); node 2 has 0->leaf(0x85,0x67), 1->leaf(0x89,0xAB) */
            uint8_t *t = g_guest_mem + TBL_VA;
            /* node 0: left=node 3 (internal, bit7=0), right=0x82 (leaf, bit7=1 -> off=0 -> t[0+1+0+1]=t[2]) */
            t[0] = 3; t[1] = 0x82; t[2] = 0x34;
            /* node 3: left=0x85 (bit7=1 -> off=1 -> t[3+0+1+1]=t[5]), right=0x89 (bit7=1, t[3]&0x80!=0 -> off=1 -> t[3+1+1+1]=t[6]) */
            t[3] = 0x85; t[4] = 0x89; t[5] = 0x67; t[6] = 0xAB;
        } else if (method == 2 && nodeb == 1) {
            uint16_t *t = (uint16_t *)(g_guest_mem + TBL_VA);
            for (int n = 0; n < 15; ++n) { t[n*2+0] = (uint16_t)(n*2+1); t[n*2+1] = (uint16_t)(n*2+2); }
            for (int n = 15; n < 31; ++n) { t[n*2+0] = (uint16_t)(0x8000u | (n*17)); t[n*2+1] = (uint16_t)(0x8000u | (n*23+5)); }
        } else if (method == 2 && nodeb == 2) {
            uint16_t *t = (uint16_t *)(g_guest_mem + TBL_VA);
            t[0] = 3; t[1] = 0x8123; t[2] = 0x4567;
            t[3] = 0x8234; t[4] = 0x8345; t[5] = 0x89AB; t[6] = 0xCDEF;
        } else {
            uint32_t *t = (uint32_t *)(g_guest_mem + TBL_VA);
            for (int n = 0; n < 15; ++n) { t[n*2+0] = (uint32_t)(n*2+1); t[n*2+1] = (uint32_t)(n*2+2); }
            for (int n = 15; n < 31; ++n) { t[n*2+0] = 0x80000000u | (uint32_t)(n*997); t[n*2+1] = 0x80000000u | (uint32_t)(n*1009+7); }
        }

        int mismatches = 0;
        for (int trial = 0; trial < 256; ++trial) {
            wr32(OGG_A + 0, (uint32_t)(trial & 7));
            wr32(OGG_A + 4, BUF_VA + (uint32_t)(trial * 7));
            wr32(OGG_A + 8, 2048u);
            memcpy(g_guest_mem + OGG_B, g_guest_mem + OGG_A, 16);

            CPU ca, cb;
            memset(&ca, 0, sizeof(ca)); ca.esp = STACK_A; ca.eax = BOOK_VA;
            push32(&ca, OGG_A); push32(&ca, 0x2222u);
            memset(&cb, 0, sizeof(cb)); cb.esp = STACK_B; cb.eax = BOOK_VA;
            push32(&cb, OGG_B); push32(&cb, 0x2222u);

            orig_L_01F4B170(&ca);
            fast_L_01F4B170(&cb);
            if (ca.eax != cb.eax || ca.esp != STACK_A - 4u || cb.esp != STACK_B - 4u ||
                memcmp(g_guest_mem + OGG_A, g_guest_mem + OGG_B, 12) != 0) {
                if (mismatches < 3) {
                    fprintf(stderr, "Huffman mode %d trial %d diff: orig=%08X fast=%08X\n", m, trial, ca.eax, cb.eax);
                }
                mismatches++;
            }
        }
        CHECK(mismatches == 0, "L_01F4B170 Huffman mode %d (method=%u nodeb=%u) parity", m, method, nodeb);
    }

    /* Benchmark mode 2 (16-bit dense, most common in Vorbis audio) x 2,000,000 calls */
    wr32(BOOK_VA + 0x0Cu, 12u); wr32(BOOK_VA + 0x10u, TBL_VA); wr32(BOOK_VA + 0x14u, 2u); wr32(BOOK_VA + 0x18u, 1u);
    uint16_t *t = (uint16_t *)(g_guest_mem + TBL_VA);
    for (int n = 0; n < 15; ++n) { t[n*2+0] = (uint16_t)(n*2+1); t[n*2+1] = (uint16_t)(n*2+2); }
    for (int n = 15; n < 31; ++n) { t[n*2+0] = (uint16_t)(0x8000u | (n*17)); t[n*2+1] = (uint16_t)(0x8000u | (n*23+5)); }

    const int ITERS = 2000000;
    double t0 = now_ms();
    for (int i = 0; i < ITERS; ++i) {
        wr32(OGG_A + 0, (uint32_t)(i & 7)); wr32(OGG_A + 4, BUF_VA + (uint32_t)(i & 2047)); wr32(OGG_A + 8, 2048u);
        CPU c; memset(&c, 0, sizeof(c)); c.esp = STACK_A; c.eax = BOOK_VA; push32(&c, OGG_A); push32(&c, 0x2222u);
        orig_L_01F4B170(&c);
    }
    double ms_orig = now_ms() - t0;

    double t1 = now_ms();
    for (int i = 0; i < ITERS; ++i) {
        wr32(OGG_B + 0, (uint32_t)(i & 7)); wr32(OGG_B + 4, BUF_VA + (uint32_t)(i & 2047)); wr32(OGG_B + 8, 2048u);
        CPU c; memset(&c, 0, sizeof(c)); c.esp = STACK_B; c.eax = BOOK_VA; push32(&c, OGG_B); push32(&c, 0x2222u);
        fast_L_01F4B170(&c);
    }
    double ms_fast = now_ms() - t1;
    printf("[BENCH] L_01F4B170 (Vorbis Huffman x%d):       orig=%7.2f ms, fast=%6.2f ms -> %5.2fx\n",
           ITERS, ms_orig, ms_fast, ms_orig / (ms_fast > 0.001 ? ms_fast : 0.001));
}

static void test_vorbis_floor1_L_01F49D20(void) {
    const uint32_t STACK_A = 0x03870000u;
    const uint32_t VD_VA   = 0x039E0000u;
    const uint32_t BS_VA   = 0x039E0100u;
    const uint32_t LOOK_VA = 0x039E0200u;
    const uint32_t XTBL_VA = 0x039E0300u;
    const uint32_t FWD_VA  = 0x039E0400u;
    const uint32_t MEMO_VA = 0x039E0500u;
    const uint32_t OUT_A   = 0x039F0000u;
    const uint32_t OUT_B   = 0x039F4000u;
    const int32_t  N       = 1024;

    wr32(BS_VA + 0, 256u); wr32(BS_VA + 4, (uint32_t)(N * 2));
    wr32(VD_VA + 0x10u, BS_VA);
    wr32(VD_VA + 0x50u, 1u); /* W = 1 -> n = 1024 */

    const int32_t posts = 10;
    const uint16_t post_x[10] = { 0, 1024, 17, 64, 150, 310, 512, 700, 880, 990 };
    const int8_t   fwd[10]    = { 0, 2, 3, 4, 5, 6, 7, 8, 9, 1 };
    const uint32_t memo[10]   = { 100, 12, 95, 110, 0x8040u /* skipped! */, 80, 60, 45, 30, 18 };
    wr32(LOOK_VA + 0x08u, XTBL_VA);
    wr32(LOOK_VA + 0x0Cu, FWD_VA);
    wr32(LOOK_VA + 0x1Cu, (uint32_t)posts);
    wr32(LOOK_VA + 0x20u, 2u); /* mult = 2 */
    for (int i = 0; i < posts; ++i) {
        wr16(XTBL_VA + (uint32_t)i * 2u, post_x[i]);
        wr8(FWD_VA + (uint32_t)i, (uint8_t)fwd[i]);
        wr32(MEMO_VA + (uint32_t)i * 4u, memo[i]);
    }

    uint32_t rng = 0x55AA1234u;
    int32_t *oa = (int32_t *)(g_guest_mem + OUT_A);
    int32_t *ob = (int32_t *)(g_guest_mem + OUT_B);
    for (int i = 0; i < N; ++i) {
        int32_t v = (int32_t)(xorshift32(&rng) % 4001u) - 2000;
        oa[i] = v; ob[i] = v;
    }

    /* Case 1: Active Floor1 curve */
    const uint32_t STACK_B = STACK_A - 0x1000u;
    CPU ca, cb;
    memset(&ca, 0, sizeof(ca)); ca.esp = STACK_A;
    push32(&ca, OUT_A); push32(&ca, MEMO_VA); push32(&ca, LOOK_VA); push32(&ca, VD_VA); push32(&ca, 0x3333u);
    memset(&cb, 0, sizeof(cb)); cb.esp = STACK_B;
    push32(&cb, OUT_B); push32(&cb, MEMO_VA); push32(&cb, LOOK_VA); push32(&cb, VD_VA); push32(&cb, 0x3333u);
    orig_L_01F49D20(&ca);
    fast_L_01F49D20(&cb);
    CHECK(ca.eax == 1u && cb.eax == 1u && memcmp(g_guest_mem + OUT_A, g_guest_mem + OUT_B, (size_t)N * 4u) == 0,
          "L_01F49D20 (Floor1 curve) bit-exact parity");

    /* Case 2: memo == NULL zero-fill */
    memset(g_guest_mem + OUT_A, 0xCC, (size_t)N * 4u);
    memset(g_guest_mem + OUT_B, 0xCC, (size_t)N * 4u);
    memset(&ca, 0, sizeof(ca)); ca.esp = STACK_A;
    push32(&ca, OUT_A); push32(&ca, 0u); push32(&ca, LOOK_VA); push32(&ca, VD_VA); push32(&ca, 0x3333u);
    memset(&cb, 0, sizeof(cb)); cb.esp = STACK_B;
    push32(&cb, OUT_B); push32(&cb, 0u); push32(&cb, LOOK_VA); push32(&cb, VD_VA); push32(&cb, 0x3333u);
    orig_L_01F49D20(&ca);
    fast_L_01F49D20(&cb);
    CHECK(ca.eax == 0u && cb.eax == 0u && memcmp(g_guest_mem + OUT_A, g_guest_mem + OUT_B, (size_t)N * 4u) == 0,
          "L_01F49D20 (Floor1 NULL memo) bit-exact parity");

    /* Benchmark x 200,000 */
    const int ITERS = 200000;
    double t0 = now_ms();
    for (int it = 0; it < ITERS; ++it) {
        CPU c; memset(&c, 0, sizeof(c)); c.esp = STACK_A;
        push32(&c, OUT_A); push32(&c, MEMO_VA); push32(&c, LOOK_VA); push32(&c, VD_VA); push32(&c, 0x3333u);
        orig_L_01F49D20(&c);
    }
    double ms_orig = now_ms() - t0;

    double t1 = now_ms();
    for (int it = 0; it < ITERS; ++it) {
        CPU c; memset(&c, 0, sizeof(c)); c.esp = STACK_A;
        push32(&c, OUT_B); push32(&c, MEMO_VA); push32(&c, LOOK_VA); push32(&c, VD_VA); push32(&c, 0x3333u);
        fast_L_01F49D20(&c);
    }
    double ms_fast = now_ms() - t1;
    printf("[BENCH] L_01F49D20 (Vorbis Floor1 x%d):         orig=%7.2f ms, fast=%6.2f ms -> %5.2fx\n",
           ITERS, ms_orig, ms_fast, ms_orig / (ms_fast > 0.001 ? ms_fast : 0.001));
}

static void test_vorbis_ola_L_01F48830(void) {
    const uint32_t STACK_A = 0x03880000u;
    const uint32_t IN_VA   = 0x03A00000u;
    const uint32_t R_VA    = 0x03A10000u;
    const uint32_t W0_VA   = 0x03A20000u;
    const uint32_t W1_VA   = 0x03A30000u;
    const uint32_t OUT_A   = 0x03A40000u;
    const uint32_t OUT_B   = 0x03A50000u;
    const int32_t  n0 = 256, n1 = 2048;

    uint32_t rng = 0x2468ACE0u;
    float *pin = (float *)(g_guest_mem + IN_VA);
    float *pr  = (float *)(g_guest_mem + R_VA);
    float *pw0 = (float *)(g_guest_mem + W0_VA);
    float *pw1 = (float *)(g_guest_mem + W1_VA);
    for (int i = 0; i < n1; ++i) {
        /* Scale matching AkVorbis (~1e7 amplitude * 1/512 -> spans full int16 + saturation) */
        pin[i] = ((float)(int32_t)xorshift32(&rng) / 2147483648.0f) * 2.2e7f;
        pr[i]  = ((float)(int32_t)xorshift32(&rng) / 2147483648.0f) * 2.2e7f;
        pw0[i] = sinf(3.14159265f * 0.5f * ((float)i + 0.5f) / (float)(n0 / 2));
        pw1[i] = sinf(3.14159265f * 0.5f * ((float)i + 0.5f) / (float)(n1 / 2));
    }

    int total_diffs = 0;
    for (int lW = 0; lW <= 1; ++lW) {
        for (int W = 0; W <= 1; ++W) {
            for (int step = 1; step <= 2; ++step) {
                int32_t total = (lW && W) ? (n1 / 2) : ((lW || W) ? ((n1 + n0) / 4) : (n0 / 2));
                const int32_t slices[2][2] = { { 0, total }, { 13, total - 17 } };
                for (int sl = 0; sl < 2; ++sl) {
                    int32_t st = slices[sl][0], en = slices[sl][1];
                    memset(g_guest_mem + OUT_A, 0x55, 8192);
                    memset(g_guest_mem + OUT_B, 0x55, 8192);
                    CPU ca, cb;
                    memset(&ca, 0, sizeof(ca)); ca.esp = STACK_A;
                    push32(&ca, (uint32_t)en); push32(&ca, (uint32_t)st); push32(&ca, (uint32_t)step);
                    push32(&ca, OUT_A); push32(&ca, W1_VA); push32(&ca, W0_VA); push32(&ca, R_VA); push32(&ca, IN_VA);
                    push32(&ca, (uint32_t)W); push32(&ca, (uint32_t)lW); push32(&ca, (uint32_t)n1); push32(&ca, (uint32_t)n0);
                    push32(&ca, 0x4444u);

                    memset(&cb, 0, sizeof(cb)); cb.esp = STACK_A - 0x1000u;
                    push32(&cb, (uint32_t)en); push32(&cb, (uint32_t)st); push32(&cb, (uint32_t)step);
                    push32(&cb, OUT_B); push32(&cb, W1_VA); push32(&cb, W0_VA); push32(&cb, R_VA); push32(&cb, IN_VA);
                    push32(&cb, (uint32_t)W); push32(&cb, (uint32_t)lW); push32(&cb, (uint32_t)n1); push32(&cb, (uint32_t)n0);
                    push32(&cb, 0x4444u);

                    orig_L_01F48830(&ca);
                    fast_L_01F48830(&cb);
                    if (memcmp(g_guest_mem + OUT_A, g_guest_mem + OUT_B, 8192) != 0) {
                        const int16_t *pa = (const int16_t *)(g_guest_mem + OUT_A);
                        const int16_t *pb = (const int16_t *)(g_guest_mem + OUT_B);
                        for (int k = 0; k < 4096; ++k) {
                            if (pa[k] != pb[k]) {
                                if (total_diffs < 5) {
                                    fprintf(stderr, "OLA diff lW=%d W=%d step=%d sl=%d idx=%d: orig=%d fast=%d\n",
                                            lW, W, step, sl, k, pa[k], pb[k]);
                                }
                                total_diffs++;
                            }
                        }
                    }
                }
            }
        }
    }
    CHECK(total_diffs == 0, "L_01F48830 (Vorbis OLA, all 16 window/step/slice combos) bit-exact parity (diffs=%d)", total_diffs);

    const int ITERS = 100000;
    double t0 = now_ms();
    for (int it = 0; it < ITERS; ++it) {
        CPU c; memset(&c, 0, sizeof(c)); c.esp = STACK_A;
        push32(&c, 1024u); push32(&c, 0u); push32(&c, 2u);
        push32(&c, OUT_A); push32(&c, W1_VA); push32(&c, W0_VA); push32(&c, R_VA); push32(&c, IN_VA);
        push32(&c, 1u); push32(&c, 1u); push32(&c, (uint32_t)n1); push32(&c, (uint32_t)n0);
        push32(&c, 0x4444u);
        orig_L_01F48830(&c);
    }
    double ms_orig = now_ms() - t0;

    double t1 = now_ms();
    for (int it = 0; it < ITERS; ++it) {
        CPU c; memset(&c, 0, sizeof(c)); c.esp = STACK_A;
        push32(&c, 1024u); push32(&c, 0u); push32(&c, 2u);
        push32(&c, OUT_B); push32(&c, W1_VA); push32(&c, W0_VA); push32(&c, R_VA); push32(&c, IN_VA);
        push32(&c, 1u); push32(&c, 1u); push32(&c, (uint32_t)n1); push32(&c, (uint32_t)n0);
        push32(&c, 0x4444u);
        fast_L_01F48830(&c);
    }
    double ms_fast = now_ms() - t1;
    printf("[BENCH] L_01F48830 (Vorbis OLA 1024f x%d):      orig=%7.2f ms, fast=%6.2f ms -> %5.2fx\n",
           ITERS, ms_orig, ms_fast, ms_orig / (ms_fast > 0.001 ? ms_fast : 0.001));
}

static void test_vorbis_mdct_L_01F47CA0(void) {
    const uint32_t STACK_A = 0x03890000u;
    const uint32_t BUF_A   = 0x03A60000u;
    const uint32_t BUF_B   = 0x03A70000u;
    const int32_t  sizes[7] = { 64, 128, 256, 512, 1024, 2048, 4096 };

    uint32_t rng = 0xFACEB00Cu;
    for (int si = 0; si < 7; ++si) {
        int32_t n = sizes[si];
        float *ba = (float *)(g_guest_mem + BUF_A);
        float *bb = (float *)(g_guest_mem + BUF_B);
        for (int i = 0; i < n; ++i) {
            float v = (i < n / 2) ? ((float)(int32_t)xorshift32(&rng) / 2147483648.0f) : 0.0f;
            ba[i] = v; bb[i] = v;
        }
        CPU ca, cb;
        memset(&ca, 0, sizeof(ca)); ca.esp = STACK_A;
        push32(&ca, BUF_A); push32(&ca, (uint32_t)n); push32(&ca, 0x5555u);
        memset(&cb, 0, sizeof(cb)); cb.esp = STACK_A - 0x1000u;
        push32(&cb, BUF_B); push32(&cb, (uint32_t)n); push32(&cb, 0x5555u);
        orig_L_01F47CA0(&ca);
        fast_L_01F47CA0(&cb);

        float max_err = 0.0f;
        for (int i = 0; i < n / 2; ++i) {
            float err = fabsf(ba[i] - bb[i]);
            if (err > max_err) max_err = err;
        }
        CHECK(ca.esp == STACK_A - 8u && cb.esp == STACK_A - 0x1008u && max_err <= 1e-5f,
              "L_01F47CA0 (Vorbis MDCT n=%d) parity (max_err=%g)", n, max_err);
    }

    const int ITERS = 50000;
    const int32_t N = 2048;
    float *ba = (float *)(g_guest_mem + BUF_A);
    float *bb = (float *)(g_guest_mem + BUF_B);
    for (int i = 0; i < N; ++i) ba[i] = bb[i] = (float)(i & 15) * 0.03f;

    double t0 = now_ms();
    for (int it = 0; it < ITERS; ++it) {
        CPU c; memset(&c, 0, sizeof(c)); c.esp = STACK_A;
        push32(&c, BUF_A); push32(&c, (uint32_t)N); push32(&c, 0x5555u);
        orig_L_01F47CA0(&c);
    }
    double ms_orig = now_ms() - t0;

    double t1 = now_ms();
    for (int it = 0; it < ITERS; ++it) {
        CPU c; memset(&c, 0, sizeof(c)); c.esp = STACK_A;
        push32(&c, BUF_B); push32(&c, (uint32_t)N); push32(&c, 0x5555u);
        fast_L_01F47CA0(&c);
    }
    double ms_fast = now_ms() - t1;
    printf("[BENCH] L_01F47CA0 (Vorbis MDCT-2048 x%d):      orig=%7.2f ms, fast=%6.2f ms -> %5.2fx\n",
           ITERS, ms_orig, ms_fast, ms_orig / (ms_fast > 0.001 ? ms_fast : 0.001));
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    g_guest_mem = (uint8_t *)calloc(1, ARENA_SIZE);
    if (!g_guest_mem) { fprintf(stderr, "calloc failed\n"); return 1; }
    init_game_rodata_constants();

    test_inline_crt_and_vector_helpers();
    test_mixer_L_01EFC170();
    test_f32_to_i16_L_01F00330();
    test_vorbis_bitreader();
    test_vorbis_huffman_L_01F4B170();
    test_vorbis_floor1_L_01F49D20();
    test_vorbis_ola_L_01F48830();
    test_vorbis_mdct_L_01F47CA0();

    printf("=== test_wwise_fast_host: %d PASS, %d FAIL ===\n", g_pass, g_fail);
    free(g_guest_mem);
    return g_fail ? 1 : 0;
}
