/*
 * tools/test_pause_host.c — Native Engine Freeze / Pause Host Verification Gate
 *
 * Verifies:
 *   1. QPC, GetTickCount, timeGetTime, dmc_guest_mono_ns freeze cleanly during a
 *      150 ms pause and resume monotonically with < 5 ms elapsed delta.
 *   2. 4 concurrent worker threads park cleanly in dmc_engine_pause_safepoint() /
 *      WaitForSingleObject / Sleep / PeekMessageW / QPC and wake cleanly on unpause
 *      with 0 deadlocks and 0 clock regressions across 20 rapid pause/resume cycles.
 *   3. XInputGetState parks while paused and clears buttons/triggers/sticks across
 *      the pause boundary so releasing a Pause button never leaves stuck input.
 *   4. Dual-bus AAudio mixer (Bus 0 Wwise + Bus 1 Bink) ramps smoothly to pure
 *      silence with 0 underruns and preserves ring buffers during pause, then fades
 *      back in smoothly on resume; dsb_GetCurrentPosition parks outside g_aud_mtx.
 *   5. Bink cutscene pacing clock freezes cleanly (BinkShouldSkip == 0 after 150 ms
 *      pause) and dmc_bink_ui_context_flags() never blocks against a paused BinkWait.
 */
#define _CRT_SECURE_NO_WARNINGS
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "bink_ffmpeg_hle.h"
#include "cpu32.h"
#include "eh32.h"
#include "engine_host.h"
#include "guest_alloc.h"
#include "hle_bridge32.h"
#include "pe_loader32.h"
#include "recomp_dispatch.h"

extern void dmc_audio_host_render_mix(float *out_lr, uint32_t num_frames);

/* Minimal standalone HLE dispatcher stub (avoids linking 529 lifted TUs) */
dmc_lifted_fn_t dmc_lookup_lifted(uint32_t va) { (void)va; return NULL; }
uint32_t dmc_lifted_func_count(void) { return 0u; }
uint32_t dmc_pruned_func_count(void) { return 0u; }
int dmc_is_pruned_editor_va(uint32_t va) { (void)va; return 0; }
static dmc_hle_dispatch_fn_t g_test_hle_fn = NULL;
void dmc_register_hle_dispatcher(dmc_hle_dispatch_fn_t fn) { g_test_hle_fn = fn; }
void dmc_register_unresolved_handler(dmc_unresolved_fn_t fn) { (void)fn; }
void dispatch(CPU *c, uint32_t va) {
    if (va >= DMC_HLE_BASE && va < DMC_HLE_BASE + DMC_HLE_MAX_SLOTS * DMC_HLE_STRIDE && g_test_hle_fn) {
        g_test_hle_fn(c, va);
    }
}
void dispatch_jmp(CPU *c, uint32_t va) { dispatch(c, va); }
void dmc_editor_trap(CPU *c, uint32_t va) { (void)c; (void)va; }

static int g_checks = 0;
static int g_failures = 0;

#define CHECK(cond, fmt, ...) do { \
    g_checks++; \
    if (!(cond)) { \
        fprintf(stderr, "  [FAIL] " fmt "\n", ##__VA_ARGS__); \
        g_failures++; \
    } else { \
        printf("  [PASS] " fmt "\n", ##__VA_ARGS__); \
    } \
} while (0)

static uint32_t call_stdcall(CPU *c, uint32_t target_va, const uint32_t *args, uint32_t nargs) {
    uint32_t esp_before = c->esp;
    for (int i = (int)nargs - 1; i >= 0; --i) push32(c, args[i]);
    push32(c, 0xCAFEBABEu);
    dispatch(c, target_va);
    if (c->esp != esp_before) {
        fprintf(stderr, "  [FAIL] stdcall stack imbalance at 0x%08X: before=0x%08X after=0x%08X\n",
                target_va, esp_before, c->esp);
        g_failures++;
        c->esp = esp_before;
    }
    return c->eax;
}

static uint32_t call_com(CPU *c, uint32_t obj_va, uint32_t slot, const uint32_t *extra, uint32_t nextra) {
    uint32_t vt_va = rd32(obj_va);
    uint32_t fn_va = rd32(vt_va + slot * 4u);
    uint32_t args[16];
    args[0] = obj_va;
    for (uint32_t i = 0; i < nextra; ++i) args[i + 1u] = extra[i];
    return call_stdcall(c, fn_va, args, nextra + 1u);
}

/* =========================================================================
 * Test 1: Clock Freeze (QPC / GetTickCount / timeGetTime / mono_ns)
 * ========================================================================= */
static void test_clock_freeze(CPU *c) {
    printf("\n--- Test 1: Clock Freeze (150ms Pause -> <5ms Resume Delta) ---\n");
    uint32_t fn_qpf = dmc_hle_resolve_proc("kernel32.dll", "QueryPerformanceFrequency");
    uint32_t fn_qpc = dmc_hle_resolve_proc("kernel32.dll", "QueryPerformanceCounter");
    uint32_t fn_gtc = dmc_hle_resolve_proc("kernel32.dll", "GetTickCount");
    uint32_t fn_tgt = dmc_hle_resolve_proc("winmm.dll",    "timeGetTime");
    CHECK(fn_qpf && fn_qpc && fn_gtc && fn_tgt, "Resolved QPF/QPC/GetTickCount/timeGetTime HLE slots");

    uint32_t qpf_va = guest_calloc(1u, 16u);
    uint32_t qpc_va = qpf_va + 8u;
    call_stdcall(c, fn_qpf, &qpf_va, 1u);
    uint64_t freq = rd64(qpf_va);
    CHECK(freq >= 1000ULL, "QueryPerformanceFrequency = %llu Hz", (unsigned long long)freq);

    call_stdcall(c, fn_qpc, &qpc_va, 1u);
    uint64_t q0    = rd64(qpc_va);
    uint32_t gtc0  = call_stdcall(c, fn_gtc, NULL, 0u);
    uint32_t tgt0  = call_stdcall(c, fn_tgt, NULL, 0u);
    uint64_t mono0 = dmc_guest_mono_ns();

    /* Pause for 150 ms */
    dmc_engine_set_paused(1);
    CHECK(dmc_engine_is_paused() == 1, "dmc_engine_is_paused() == 1 while paused");

    uint64_t q_p1    = dmc_guest_qpc_ticks();
    uint64_t mono_p1 = dmc_guest_mono_ns();
    uint32_t gtc_p1  = call_stdcall(c, fn_gtc, NULL, 0u);
    uint32_t tgt_p1  = call_stdcall(c, fn_tgt, NULL, 0u);
    uint64_t pns1    = dmc_engine_paused_ns();
    uint64_t ptks1   = dmc_engine_paused_qpc_ticks(0ULL, freq);

    Sleep(150);

    uint64_t q_p2    = dmc_guest_qpc_ticks();
    uint64_t mono_p2 = dmc_guest_mono_ns();
    uint32_t gtc_p2  = call_stdcall(c, fn_gtc, NULL, 0u);
    uint32_t tgt_p2  = call_stdcall(c, fn_tgt, NULL, 0u);
    uint64_t pns2    = dmc_engine_paused_ns();
    uint64_t ptks2   = dmc_engine_paused_qpc_ticks(0ULL, freq);

    double paused_seen_ms = (double)(pns2 - pns1) / 1e6;
    double paused_qpc_ms  = (double)(ptks2 - ptks1) * 1000.0 / (double)freq;
    CHECK(q_p2 == q_p1 && mono_p2 == mono_p1 && gtc_p2 == gtc_p1 && tgt_p2 == tgt_p1,
          "All guest clocks stood 100%% still during 150ms pause (q_diff=%llu, gtc_diff=%u, tgt_diff=%u)",
          (unsigned long long)(q_p2 - q_p1), gtc_p2 - gtc_p1, tgt_p2 - tgt_p1);
    CHECK(paused_seen_ms >= 130.0 && paused_qpc_ms >= 130.0,
          "Live paused accumulators advanced during pause (ns=%.1fms, qpc=%.1fms)",
          paused_seen_ms, paused_qpc_ms);

    /* Unpause and immediately measure resumed elapsed delta */
    dmc_engine_set_paused(0);
    CHECK(dmc_engine_is_paused() == 0, "dmc_engine_is_paused() == 0 after resume");

    call_stdcall(c, fn_qpc, &qpc_va, 1u);
    uint64_t q1    = rd64(qpc_va);
    uint32_t gtc1  = call_stdcall(c, fn_gtc, NULL, 0u);
    uint32_t tgt1  = call_stdcall(c, fn_tgt, NULL, 0u);
    uint64_t mono1 = dmc_guest_mono_ns();

    double dq_ms   = (q1 >= q0) ? ((double)(q1 - q0) * 1000.0 / (double)freq) : -1.0;
    double dmono_ms = (mono1 >= mono0) ? ((double)(mono1 - mono0) / 1e6) : -1.0;
    int32_t dgtc   = (int32_t)(gtc1 - gtc0);
    int32_t dtgt   = (int32_t)(tgt1 - tgt0);

    CHECK(q1 >= q0 && dq_ms >= 0.0 && dq_ms < 5.0,
          "QPC resumed monotonically with <5ms elapsed delta (%.3f ms)", dq_ms);
    CHECK(mono1 >= mono0 && dmono_ms >= 0.0 && dmono_ms < 5.0,
          "dmc_guest_mono_ns resumed monotonically with <5ms elapsed delta (%.3f ms)", dmono_ms);
    CHECK(dgtc >= 0 && dgtc < 5 && dtgt >= 0 && dtgt < 5,
          "GetTickCount (delta=%dms) and timeGetTime (delta=%dms) resumed cleanly (<5ms)", dgtc, dtgt);

    /* Verify clocks advance normally again while unpaused */
    Sleep(35);
    call_stdcall(c, fn_qpc, &qpc_va, 1u);
    uint64_t q2   = rd64(qpc_va);
    uint32_t gtc2 = call_stdcall(c, fn_gtc, NULL, 0u);
    uint32_t tgt2 = call_stdcall(c, fn_tgt, NULL, 0u);
    double run_q_ms = (double)(q2 - q1) * 1000.0 / (double)freq;
    CHECK(run_q_ms >= 20.0 && (int32_t)(gtc2 - gtc1) >= 20 && (int32_t)(tgt2 - tgt1) >= 20,
          "Clocks advance normally after resume (QPC=+%.1fms, GTC=+%ums, TGT=+%ums)",
          run_q_ms, gtc2 - gtc1, tgt2 - tgt1);

    guest_free(qpf_va);
}

/* =========================================================================
 * Test 2: 4 Concurrent Workers x 20 Rapid Pause/Resume Cycles (0 Deadlocks)
 * ========================================================================= */
typedef struct {
    int               id;
    uint32_t          ev_handle;
    volatile uint32_t iters;
    volatile uint32_t mono_violations;
    volatile int      stop_flag;
    volatile int      ready;
} worker_state_t;

static DWORD WINAPI pause_stress_worker(LPVOID arg) {
    worker_state_t *w = (worker_state_t *)arg;
    dmc_thread_ctx_t *tctx = dmc_thread_acquire(0);
    CPU cpu;
    dmc_thread_bind(tctx, &cpu);

    uint32_t fn_qpc   = dmc_hle_resolve_proc("kernel32.dll", "QueryPerformanceCounter");
    uint32_t fn_sleep = dmc_hle_resolve_proc("kernel32.dll", "Sleep");
    uint32_t fn_wfso  = dmc_hle_resolve_proc("kernel32.dll", "WaitForSingleObject");
    uint32_t fn_peek  = dmc_hle_resolve_proc("user32.dll",   "PeekMessageW");

    uint32_t q_va = guest_calloc(1u, 16u);
    uint64_t prev_q = 0ULL;
    __atomic_store_n(&w->ready, 1, __ATOMIC_RELEASE);

    while (!__atomic_load_n(&w->stop_flag, __ATOMIC_ACQUIRE)) {
        uint32_t n = __atomic_add_fetch(&w->iters, 1u, __ATOMIC_RELAXED);
        dmc_engine_pause_safepoint();

        /* Exercise distinct subsystem safepoints across the 4 workers */
        if ((n & 3u) == 0u) {
            uint32_t a1 = 0u;
            call_stdcall(&cpu, fn_sleep, &a1, 1u);
        } else if ((n & 3u) == 1u) {
            uint32_t a2[2] = { w->ev_handle, 0u };
            call_stdcall(&cpu, fn_wfso, a2, 2u);
        } else if ((n & 3u) == 2u) {
            uint32_t a5[5] = { 0u, 0u, 0u, 0u, 0u };
            call_stdcall(&cpu, fn_peek, a5, 5u);
        } else {
            call_stdcall(&cpu, fn_qpc, &q_va, 1u);
            uint64_t cur_q = rd64(q_va);
            if (cur_q < prev_q) {
                __atomic_add_fetch(&w->mono_violations, 1u, __ATOMIC_RELAXED);
            }
            prev_q = cur_q;
        }
    }

    guest_free(q_va);
    dmc_thread_release(tctx);
    return 0u;
}

static void test_multithread_pause_stress(CPU *c) {
    printf("\n--- Test 2: 4 Concurrent Workers x 20 Rapid Pause/Resume Cycles ---\n");
    uint32_t fn_cev = dmc_hle_resolve_proc("kernel32.dll", "CreateEventW");
    uint32_t fn_cls = dmc_hle_resolve_proc("kernel32.dll", "CloseHandle");
    uint32_t cev_a[4] = { 0u, 1u, 1u, 0u }; /* manual-reset, signaled */
    uint32_t ev = call_stdcall(c, fn_cev, cev_a, 4u);

    worker_state_t ws[4];
    HANDLE threads[4];
    memset(ws, 0, sizeof(ws));
    for (int i = 0; i < 4; ++i) {
        ws[i].id = i;
        ws[i].ev_handle = ev;
        threads[i] = CreateThread(NULL, 0, pause_stress_worker, &ws[i], 0, NULL);
    }
    for (int i = 0; i < 4; ++i) {
        while (!__atomic_load_n(&ws[i].ready, __ATOMIC_ACQUIRE)) Sleep(1);
    }

    /* Explicit park verification: pause, let all 4 workers park, confirm 0 progress during 50 ms */
    dmc_engine_set_paused(1);
    Sleep(15);
    uint32_t snap0[4], snap1[4];
    for (int i = 0; i < 4; ++i) snap0[i] = __atomic_load_n(&ws[i].iters, __ATOMIC_ACQUIRE);
    Sleep(50);
    for (int i = 0; i < 4; ++i) snap1[i] = __atomic_load_n(&ws[i].iters, __ATOMIC_ACQUIRE);
    int all_parked = 1;
    for (int i = 0; i < 4; ++i) {
        if (snap1[i] != snap0[i]) all_parked = 0;
    }
    CHECK(all_parked, "All 4 workers parked cleanly at 0 progress during 50ms pause (%u,%u,%u,%u)",
          snap1[0] - snap0[0], snap1[1] - snap0[1], snap1[2] - snap0[2], snap1[3] - snap0[3]);

    /* Unpause and confirm all 4 workers resume immediately */
    dmc_engine_set_paused(0);
    Sleep(20);
    int all_resumed = 1;
    for (int i = 0; i < 4; ++i) {
        if (__atomic_load_n(&ws[i].iters, __ATOMIC_ACQUIRE) <= snap1[i]) all_resumed = 0;
    }
    CHECK(all_resumed, "All 4 workers resumed immediately on unpause");

    /* 20 rapid pause/resume cycles */
    int cycles_ok = 1;
    for (int cyc = 0; cyc < 20; ++cyc) {
        dmc_engine_set_paused(1);
        Sleep((DWORD)(2 + (cyc % 4)));
        dmc_engine_set_paused(0);
        Sleep((DWORD)(2 + (cyc % 3)));
    }
    uint32_t after_cycles[4];
    for (int i = 0; i < 4; ++i) after_cycles[i] = __atomic_load_n(&ws[i].iters, __ATOMIC_ACQUIRE);
    Sleep(15);
    for (int i = 0; i < 4; ++i) {
        if (__atomic_load_n(&ws[i].iters, __ATOMIC_ACQUIRE) <= after_cycles[i]) cycles_ok = 0;
    }
    CHECK(cycles_ok, "20 rapid pause/resume cycles completed with all 4 workers live");

    /* Clean join within 2000 ms (0 deadlocks!) */
    for (int i = 0; i < 4; ++i) __atomic_store_n(&ws[i].stop_flag, 1, __ATOMIC_RELEASE);
    DWORD wr = WaitForMultipleObjects(4, threads, TRUE, 2000);
    CHECK(wr == WAIT_OBJECT_0, "All 4 workers joined cleanly within 2000ms (0 deadlocks, wr=%lu)",
          (unsigned long)wr);

    uint32_t total_mono_err = 0u;
    uint32_t total_iters = 0u;
    for (int i = 0; i < 4; ++i) {
        CloseHandle(threads[i]);
        total_mono_err += ws[i].mono_violations;
        total_iters += ws[i].iters;
    }
    CHECK(total_mono_err == 0u && total_iters > 100u,
          "0 QPC monotonicity violations across %u total worker iterations", total_iters);

    call_stdcall(c, fn_cls, &ev, 1u);
}

/* =========================================================================
 * Test 3: XInput Park & Neutral-Input Boundary Clearing
 * ========================================================================= */
typedef struct {
    volatile int entered;
    volatile int done;
    uint16_t     res_buttons;
    uint8_t      res_lt;
    uint8_t      res_rt;
    int16_t      res_lx;
} xinput_worker_t;

static DWORD WINAPI xinput_pause_worker(LPVOID arg) {
    xinput_worker_t *xw = (xinput_worker_t *)arg;
    dmc_thread_ctx_t *tctx = dmc_thread_acquire(0);
    CPU cpu;
    dmc_thread_bind(tctx, &cpu);

    uint32_t fn_xi = dmc_hle_resolve_proc("xinput1_3.dll", "XInputGetState");
    uint32_t st_va = guest_calloc(1u, 16u);
    uint32_t a2[2] = { 0u, st_va };

    __atomic_store_n(&xw->entered, 1, __ATOMIC_RELEASE);
    call_stdcall(&cpu, fn_xi, a2, 2u);

    xw->res_buttons = rd16(st_va + 4u);
    xw->res_lt      = rd8(st_va + 6u);
    xw->res_rt      = rd8(st_va + 7u);
    xw->res_lx      = (int16_t)rd16(st_va + 8u);
    __atomic_store_n(&xw->done, 1, __ATOMIC_RELEASE);

    guest_free(st_va);
    dmc_thread_release(tctx);
    return 0u;
}

static void test_xinput_pause_clear(CPU *c, dmc_host_context_t *host_ctx) {
    printf("\n--- Test 3: XInputGetState Park & Stuck-Button Clear ---\n");
    uint32_t fn_xi = dmc_hle_resolve_proc("xinput1_3.dll", "XInputGetState");
    dmc_host_update_xinput(host_ctx, 0x1010u, 220u, 180u, 15000, -14000, 9000, -9000, 0);

    uint32_t st_va = guest_calloc(1u, 16u);
    uint32_t a2[2] = { 0u, st_va };
    call_stdcall(c, fn_xi, a2, 2u);
    CHECK(rd16(st_va + 4u) == 0x1010u && rd8(st_va + 6u) == 220u && (int16_t)rd16(st_va + 8u) == 15000,
          "Unpaused XInputGetState reads live buttons/triggers/sticks");

    dmc_engine_set_paused(1);
    xinput_worker_t xw;
    memset(&xw, 0, sizeof(xw));
    HANDLE th = CreateThread(NULL, 0, xinput_pause_worker, &xw, 0, NULL);
    while (!__atomic_load_n(&xw.entered, __ATOMIC_ACQUIRE)) Sleep(1);
    Sleep(30);
    int parked_while_paused = (__atomic_load_n(&xw.done, __ATOMIC_ACQUIRE) == 0);
    dmc_engine_set_paused(0);
    DWORD wr = WaitForSingleObject(th, 1000);
    CloseHandle(th);

    CHECK(parked_while_paused && wr == WAIT_OBJECT_0 &&
          xw.res_buttons == 0u && xw.res_lt == 0u && xw.res_rt == 0u && xw.res_lx == 0,
          "XInputGetState parked during pause and zeroed input across resume boundary");

    /* Subsequent unpaused read sees live input again */
    call_stdcall(c, fn_xi, a2, 2u);
    CHECK(rd16(st_va + 4u) == 0x1010u, "Subsequent unpaused XInputGetState restores live input");
    guest_free(st_va);
}

/* =========================================================================
 * Test 4: Dual-Bus Audio Silence, Zero Underruns, Ring Preservation & Resume
 * ========================================================================= */
typedef struct {
    uint32_t     sbuf;
    volatile int entered;
    volatile int done;
} dsb_worker_t;

static DWORD WINAPI dsb_poll_worker(LPVOID arg) {
    dsb_worker_t *dw = (dsb_worker_t *)arg;
    dmc_thread_ctx_t *tctx = dmc_thread_acquire(0);
    CPU cpu;
    dmc_thread_bind(tctx, &cpu);

    uint32_t pv = guest_calloc(1u, 8u);
    uint32_t e2[2] = { pv, pv + 4u };
    __atomic_store_n(&dw->entered, 1, __ATOMIC_RELEASE);
    call_com(&cpu, dw->sbuf, 4u /* GetCurrentPosition */, e2, 2u);
    __atomic_store_n(&dw->done, 1, __ATOMIC_RELEASE);

    guest_free(pv);
    dmc_thread_release(tctx);
    return 0u;
}

static void test_audio_pause_silence(CPU *c) {
    printf("\n--- Test 4: Audio Mixer Clean Silence, 0 Underruns & Smooth Resume ---\n");
    dmc_audio_set_dsound_demand_pacing(1, 1024u, 2048u);
    dmc_audio_flush_bink();

    /* Push 8192 frames of 440Hz sine to Bus 0 and 8192 frames of 0.35 DC to Bus 1 */
    float bus0_in[1024 * 2];
    float bus1_in[1024 * 2];
    for (uint32_t blk = 0; blk < 8u; ++blk) {
        for (uint32_t i = 0; i < 1024u; ++i) {
            float s = 0.45f * sinf(2.0f * 3.14159265f * 440.0f * (float)(blk * 1024u + i) / 48000.0f);
            bus0_in[i * 2u + 0u] = s;
            bus0_in[i * 2u + 1u] = s;
            bus1_in[i * 2u + 0u] = 0.35f;
            bus1_in[i * 2u + 1u] = 0.35f;
        }
        dmc_audio_push_float_pcm(bus0_in, 1024u);
        dmc_audio_push_bink_pcm((const uint8_t *)bus1_in, sizeof(bus1_in), 3u, 2u, 48000u, 32u, 1.0f);
    }

    float out[1024 * 2];
    dmc_audio_host_render_mix(out, 1024u);
    double rms_active = 0.0;
    for (uint32_t i = 0; i < 1024u * 2u; ++i) rms_active += (double)out[i] * (double)out[i];
    rms_active = sqrt(rms_active / (double)(1024u * 2u));
    uint64_t u_before   = dmc_audio_get_bus0_underruns();
    uint32_t bink_before = dmc_audio_bink_buffered_frames();
    CHECK(rms_active > 0.2 && u_before == 0ULL && bink_before == 7168u,
          "Pre-pause dual-bus active (rms=%.3f, underruns=%llu, bink_buf=%u)",
          rms_active, (unsigned long long)u_before, bink_before);

    /* Pause engine: first callback smoothly fades to silence over 64 frames */
    dmc_engine_set_paused(1);
    dmc_audio_host_render_mix(out, 1024u);
    float tail_max = 0.0f;
    for (uint32_t f = 64u; f < 1024u; ++f) {
        float al = fabsf(out[f * 2u + 0u]);
        float ar = fabsf(out[f * 2u + 1u]);
        if (al > tail_max) tail_max = al;
        if (ar > tail_max) tail_max = ar;
    }
    CHECK(tail_max < 1e-6f,
          "First paused callback faded cleanly to silence after 64 frames (tail_max=%.6f)", tail_max);

    /* 10 more paused callbacks (~213 ms) MUST output pure 0.0 silence with 0 underruns and 0 ring drain */
    float paused_max = 0.0f;
    for (int cb = 0; cb < 10; ++cb) {
        dmc_audio_host_render_mix(out, 1024u);
        for (uint32_t i = 0; i < 1024u * 2u; ++i) {
            float a = fabsf(out[i]);
            if (a > paused_max) paused_max = a;
        }
    }
    uint64_t u_paused    = dmc_audio_get_bus0_underruns();
    uint32_t bink_paused = dmc_audio_bink_buffered_frames();
    CHECK(paused_max == 0.0f && u_paused == 0ULL && bink_paused == bink_before,
          "10 paused callbacks produced pure silence (max=%.6f, underruns=%llu, bink_buf=%u preserved)",
          paused_max, (unsigned long long)u_paused, bink_paused);

    /* Verify dsb_GetCurrentPosition parks strictly OUTSIDE g_aud_mtx (push_pcm still succeeds!) */
    dmc_engine_set_paused(0);
    uint32_t ds8 = dmc_dsound8_create_instance();
    uint32_t wfx = guest_calloc(1u, 20u);
    wr16(wfx + 0u, 1u); wr16(wfx + 2u, 2u); wr32(wfx + 4u, 48000u);
    wr32(wfx + 8u, 192000u); wr16(wfx + 12u, 4u); wr16(wfx + 14u, 16u);
    uint32_t desc = guest_calloc(1u, 36u);
    wr32(desc + 0u, 36u); wr32(desc + 4u, 0x00018080u); wr32(desc + 8u, 16384u); wr32(desc + 16u, wfx);
    uint32_t pp = guest_calloc(1u, 4u);
    uint32_t e3[3] = { desc, pp, 0u };
    call_com(c, ds8, 3u, e3, 3u);
    uint32_t sbuf = rd32(pp);
    e3[0] = 0u; e3[1] = 0u; e3[2] = 1u;
    call_com(c, sbuf, 12u /* Play */, e3, 3u);

    dmc_engine_set_paused(1);
    dsb_worker_t dw = { sbuf, 0, 0 };
    HANDLE th = CreateThread(NULL, 0, dsb_poll_worker, &dw, 0, NULL);
    while (!__atomic_load_n(&dw.entered, __ATOMIC_ACQUIRE)) Sleep(1);
    Sleep(25);
    /* Acquiring g_aud_mtx via dmc_audio_push_float_pcm while worker is parked proves lock-free safepoint! */
    float zero_f[16 * 2];
    memset(zero_f, 0, sizeof(zero_f));
    dmc_audio_push_float_pcm(zero_f, 16u);
    int dsb_parked = (__atomic_load_n(&dw.done, __ATOMIC_ACQUIRE) == 0);
    dmc_engine_set_paused(0);
    DWORD wr = WaitForSingleObject(th, 1000);
    CloseHandle(th);
    CHECK(dsb_parked && wr == WAIT_OBJECT_0,
          "dsb_GetCurrentPosition parked cleanly OUTSIDE g_aud_mtx and resumed on unpause");

    /* Resume audio playback: smooth fade-in from low amplitude, 0 underruns, rings drain again */
    dmc_audio_host_render_mix(out, 1024u);
    double rms_resume = 0.0;
    for (uint32_t i = 0; i < 1024u * 2u; ++i) rms_resume += (double)out[i] * (double)out[i];
    rms_resume = sqrt(rms_resume / (double)(1024u * 2u));
    float fade0_abs = fabsf(out[0]);
    uint64_t u_resume    = dmc_audio_get_bus0_underruns();
    uint32_t bink_resume = dmc_audio_bink_buffered_frames();
    CHECK(fade0_abs < 0.05f && rms_resume > 0.2 && u_resume == 0ULL && bink_resume < bink_before,
          "Resume faded in smoothly (f0=%.4f, rms=%.3f, underruns=%llu, bink_buf=%u->%u)",
          fade0_abs, rms_resume, (unsigned long long)u_resume, bink_before, bink_resume);

    dmc_audio_set_dsound_demand_pacing(0, 1024u, 2048u);
    guest_free(pp); guest_free(desc); guest_free(wfx);
}

/* =========================================================================
 * Test 5: Bink Cutscene Pause Freeze & Lock-Free UI Context Query
 * ========================================================================= */
typedef struct {
    uint32_t     hbink;
    volatile int entered;
    volatile int done;
} bink_wait_worker_t;

static DWORD WINAPI bink_wait_worker(LPVOID arg) {
    bink_wait_worker_t *bw = (bink_wait_worker_t *)arg;
    dmc_thread_ctx_t *tctx = dmc_thread_acquire(0);
    CPU cpu;
    dmc_thread_bind(tctx, &cpu);

    uint32_t fn_wait = dmc_hle_resolve_proc("binkw32.dll", "_BinkWait@4");
    __atomic_store_n(&bw->entered, 1, __ATOMIC_RELEASE);
    call_stdcall(&cpu, fn_wait, &bw->hbink, 1u);
    __atomic_store_n(&bw->done, 1, __ATOMIC_RELEASE);

    dmc_thread_release(tctx);
    return 0u;
}

static void test_bink_pause_freeze(CPU *c) {
    printf("\n--- Test 5: Bink Pacing Freeze & Non-Blocking UI Context Query ---\n");
    uint32_t fn_open  = dmc_hle_resolve_proc("binkw32.dll", "_BinkOpen@8");
    uint32_t fn_close = dmc_hle_resolve_proc("binkw32.dll", "_BinkClose@4");
    uint32_t fn_do    = dmc_hle_resolve_proc("binkw32.dll", "_BinkDoFrame@4");
    uint32_t fn_next  = dmc_hle_resolve_proc("binkw32.dll", "_BinkNextFrame@4");
    uint32_t fn_skip  = dmc_hle_resolve_proc("binkw32.dll", "_BinkShouldSkip@4");

    dmc_bink_set_realtime_pacing(1);
    uint32_t path_va = guest_calloc(1u, 256u);
    strcpy((char *)guest_ptr(path_va), "..\\..\\DevilGame\\Movies\\Capcom.bik");
    uint32_t a2[2] = { path_va, 0x00000400u };
    uint32_t hbink = call_stdcall(c, fn_open, a2, 2u);
    CHECK(hbink != 0u, "Opened Capcom.bik for pause pacing test (0x%08X)", hbink);
    if (!hbink) { guest_free(path_va); return; }

    /* Decode 2 frames to establish pacing grid */
    call_stdcall(c, fn_do, &hbink, 1u);
    call_stdcall(c, fn_next, &hbink, 1u);
    call_stdcall(c, fn_do, &hbink, 1u);
    call_stdcall(c, fn_next, &hbink, 1u);

    /* Pause for 150 ms (> 4 video frames!) while a worker is parked in BinkWait */
    dmc_engine_set_paused(1);
    bink_wait_worker_t bw = { hbink, 0, 0 };
    HANDLE th = CreateThread(NULL, 0, bink_wait_worker, &bw, 0, NULL);
    while (!__atomic_load_n(&bw.entered, __ATOMIC_ACQUIRE)) Sleep(1);
    Sleep(150);

    /* UI thread 4Hz context query MUST NOT block on g_bink_mtx while worker is parked! */
    uint32_t ui_flags = dmc_bink_ui_context_flags();
    int wait_parked = (__atomic_load_n(&bw.done, __ATOMIC_ACQUIRE) == 0);

    dmc_engine_set_paused(0);
    DWORD wr = WaitForSingleObject(th, 1000);
    CloseHandle(th);

    uint32_t should_skip = call_stdcall(c, fn_skip, &hbink, 1u);
    CHECK(wait_parked && wr == WAIT_OBJECT_0 && (ui_flags & DMC_UICTX_FULLSCREEN_MOVIE) != 0u,
          "BinkWait parked cleanly outside g_bink_mtx; UI context query succeeded (flags=0x%X)", ui_flags);
    CHECK(should_skip == 0u,
          "BinkShouldSkip == 0 immediately after 150ms pause (pacing clock frozen, 0 catch-up skips)");

    call_stdcall(c, fn_close, &hbink, 1u);
    dmc_bink_set_realtime_pacing(0);
    guest_free(path_va);
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);

    printf("======================================================================\n");
    printf("  DmC: Devil May Cry — Native Engine Pause / Freeze Host Gate\n");
    printf("======================================================================\n");

    dmc_guest_arena_t arena;
    dmc_host_context_t host_ctx;
    memset(&host_ctx, 0, sizeof(host_ctx));
    host_ctx.config.surface_width  = 1280;
    host_ctx.config.surface_height = 720;

    char err[256];
    if (dmc_arena_init(&arena, err, sizeof(err)) != 0 ||
        dmc_guest_alloc_init(&arena) != 0 ||
        dmc_teb_system_init(&arena) != 0 ||
        dmc_hle_init(&arena, &host_ctx, ".", "tools/userdata_p6_unit", "-log") != 0 ||
        dmc_hle_bind_arena() != 0) {
        fprintf(stderr, "FATAL: test_pause_host init failed\n");
        return 1;
    }

    dmc_thread_ctx_t *tctx = dmc_thread_acquire(1);
    CPU cpu;
    dmc_thread_bind(tctx, &cpu);

    test_clock_freeze(&cpu);
    test_multithread_pause_stress(&cpu);
    test_xinput_pause_clear(&cpu, &host_ctx);
    test_audio_pause_silence(&cpu);
    test_bink_pause_freeze(&cpu);

    /* Ensure shutdown unpauses cleanly even if called while paused */
    dmc_engine_set_paused(1);
    dmc_hle_shutdown();
    CHECK(dmc_engine_is_paused() == 0, "dmc_hle_shutdown() automatically unpaused engine");

    dmc_teb_system_destroy();
    dmc_guest_alloc_destroy();
    dmc_arena_destroy(&arena);

    printf("\n======================================================================\n");
    if (g_failures == 0) {
        printf("  PAUSE HOST GATE PASSED: %d/%d checks, 0 failures!\n", g_checks, g_checks);
        printf("======================================================================\n");
        return 0;
    }
    fprintf(stderr, "  PAUSE HOST GATE FAILED: %d failure(s)!\n", g_failures);
    printf("======================================================================\n");
    return 1;
}
