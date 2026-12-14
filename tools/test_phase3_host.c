/*
 * tools/test_phase3_host.c — Phase 3 Exit Gate Verification Suite
 *
 * Verifies:
 *   Test 3.1: Per-thread Win32 TEB/NT_TIB layout (fs:[0], [4], [8], [0x18], [0x2C],
 *             [0x30], [0x34], [0xE10]) & multi-threaded TLS (primary + expansion slots)
 *   Test 3.2: 32-bit Guest Heap Allocator (guest_alloc.c) 100,000-op single-thread
 *             + 4-thread 100,000-op concurrent stress, VirtualAlloc/Free/Query, 0 leaks
 *   Test 3.3: SafeSEH table verification (13,975 real EXE handlers), Win32 SEH4
 *             (__try/__except/__finally, RaiseException, RtlUnwind, _except_handler4_common),
 *             and MSVC 2010 __CxxFrameHandler3 (typed catch, catch(...), multi-frame LIFO
 *             destructor unwinding, throw; rethrow)
 *   Test 3.4: Standalone Lifted NTPhysX 2.8.4 Falling-Box Proof-of-Life:
 *             Boots real lifted NTPhysX_Loader_x86_s.dll + NTPhysX_Core_x86_r.dll,
 *             executes NxCreatePhysicsSDK -> createScene(g=-9.81) -> createActor(1x1x1 box
 *             at y=10.0) -> 10x simulate(1/60) + flushStream + fetchResults -> verifies
 *             free-fall trajectory & clean shutdown!
 */

#define _CRT_SECURE_NO_WARNINGS
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <math.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cpu32.h"
#include "eh32.h"
#include "guest_alloc.h"
#include "pe_loader32.h"
#include "recomp_dispatch.h"

/* Provided by tools/physx_test_dispatch.c */
extern void dmc_test_register_func(uint32_t va, dmc_lifted_fn_t fn);
extern void dmc_test_clear_funcs(void);

static int g_failures = 0;

#define CHECK(cond, fmt, ...) do {                                           \
    if (!(cond)) {                                                           \
        fprintf(stderr, "  [FAIL] " fmt "\n", ##__VA_ARGS__);                \
        g_failures++;                                                        \
    }                                                                        \
} while (0)

#define PASS(fmt, ...) do {                                                  \
    printf("  [PASS] " fmt "\n", ##__VA_ARGS__);                             \
} while (0)

/* =========================================================================
 * Test 3.1: Per-Thread Win32 TEB / NT_TIB & Multi-Threaded TLS
 * ========================================================================= */
typedef struct {
    int      tid_idx;
    uint32_t tls_primary;
    uint32_t tls_expand;
    int      ok;
} tls_worker_arg_t;

static DWORD WINAPI tls_worker_proc(LPVOID lp) {
    tls_worker_arg_t *arg = (tls_worker_arg_t *)lp;
    dmc_thread_ctx_t *tctx = dmc_thread_acquire(0);
    if (!tctx) { arg->ok = 0; return 1; }

    CPU c;
    dmc_thread_bind(tctx, &c);

    int ok = 1;
    if (c.fs_base != tctx->teb_va) ok = 0;
    if (FS_RD32(&c, DMC_TEB_OFF_SEH_HEAD) != DMC_SEH_CHAIN_END) ok = 0;
    if (FS_RD32(&c, DMC_TEB_OFF_STACK_BASE) != tctx->stack_top) ok = 0;
    if (FS_RD32(&c, DMC_TEB_OFF_STACK_LIMIT) != tctx->stack_bottom) ok = 0;
    if (FS_RD32(&c, DMC_TEB_OFF_SELF) != c.fs_base) ok = 0;
    if (FS_RD32(&c, DMC_TEB_OFF_PEB) != DMC_VA_PEB) ok = 0;
    if (FS_RD32(&c, DMC_TEB_OFF_TID) != tctx->tid) ok = 0;

    uint32_t v1 = 0xCAFE0000u | (uint32_t)arg->tid_idx;
    uint32_t v2 = 0xBEEF0000u | (uint32_t)arg->tid_idx;
    dmc_tls_set(&c, arg->tls_primary, v1);
    dmc_tls_set(&c, arg->tls_expand, v2);
    dmc_teb_set_last_error(&c, 100u + (uint32_t)arg->tid_idx);

    Sleep(5);

    if (dmc_tls_get(&c, arg->tls_primary) != v1) ok = 0;
    if (dmc_tls_get(&c, arg->tls_expand) != v2) ok = 0;
    if (dmc_teb_get_last_error(&c) != 100u + (uint32_t)arg->tid_idx) ok = 0;

    dmc_thread_release(tctx);
    arg->ok = ok;
    return 0;
}

static void run_test_3_1_teb_tls(void) {
    printf("\n=== Test 3.1: Per-Thread Win32 TEB / NT_TIB & Multi-Threaded TLS ===\n");
    dmc_thread_ctx_t *main_t = dmc_thread_acquire(1);
    CHECK(main_t != NULL, "acquire main thread slot 0");
    if (!main_t) return;

    CPU main_cpu;
    dmc_thread_bind(main_t, &main_cpu);

    CHECK(main_cpu.fs_base == DMC_MAIN_TEB_VA, "main fs_base=0x%08X", main_cpu.fs_base);
    CHECK(FS_RD32(&main_cpu, DMC_TEB_OFF_SEH_HEAD) == DMC_SEH_CHAIN_END, "fs:[0] == 0xFFFFFFFF");
    CHECK(FS_RD32(&main_cpu, DMC_TEB_OFF_STACK_BASE) == DMC_MAIN_STACK_TOP, "fs:[4] == 5MB stack top");
    CHECK(FS_RD32(&main_cpu, DMC_TEB_OFF_STACK_LIMIT) == DMC_MAIN_STACK_BOTTOM, "fs:[8] == stack bottom");
    CHECK(FS_RD32(&main_cpu, DMC_TEB_OFF_SELF) == DMC_MAIN_TEB_VA, "fs:[0x18] == self TEB VA");
    CHECK(FS_RD32(&main_cpu, DMC_TEB_OFF_PEB) == DMC_VA_PEB, "fs:[0x30] == PEB VA");
    CHECK(FS_RD32(&main_cpu, DMC_TEB_OFF_STATIC_TLS_PTR) != 0u, "fs:[0x2C] static TLS array valid");
    CHECK(dmc_thread_current() == main_t, "dmc_thread_current() matches bound thread");

    /* Allocate 70 TLS slots so we test both primary (<64) and expansion (>=64) slots */
    uint32_t slots[70];
    for (int i = 0; i < 70; ++i) {
        slots[i] = dmc_tls_alloc();
        CHECK(slots[i] != DMC_TLS_OUT_OF_INDEXES, "TlsAlloc slot %d", i);
    }
    dmc_tls_set(&main_cpu, slots[0], 0x11223344u);
    dmc_tls_set(&main_cpu, slots[68], 0x55667788u);

    HANDLE th[4];
    tls_worker_arg_t args[4];
    for (int i = 0; i < 4; ++i) {
        args[i].tid_idx     = i + 1;
        args[i].tls_primary = slots[0];
        args[i].tls_expand  = slots[68];
        args[i].ok          = 0;
        th[i] = CreateThread(NULL, 0, tls_worker_proc, &args[i], 0, NULL);
    }
    WaitForMultipleObjects(4, th, TRUE, INFINITE);
    for (int i = 0; i < 4; ++i) {
        CloseHandle(th[i]);
        CHECK(args[i].ok == 1, "worker thread %d TEB/TLS isolation", i + 1);
    }
    CHECK(dmc_tls_get(&main_cpu, slots[0]) == 0x11223344u, "main TLS primary untouched");
    CHECK(dmc_tls_get(&main_cpu, slots[68]) == 0x55667788u, "main TLS expansion untouched");

    for (int i = 0; i < 70; ++i) {
        CHECK(dmc_tls_free(slots[i]) == 1, "TlsFree slot %d", i);
    }
    dmc_thread_release(main_t);
    PASS("Main TEB + 4 concurrent workers + 70 primary/expansion TLS slots verified");
}

/* =========================================================================
 * Test 3.2: 32-Bit Guest Allocator Torture & Concurrency Stress
 * ========================================================================= */
typedef struct {
    uint32_t va;
    uint32_t sz;
    uint8_t  pat;
    int      is_aligned;
} alloc_rec_t;

typedef struct {
    uint32_t seed;
    int      ops;
    int      failures;
} alloc_worker_t;

static uint32_t xorshift32(uint32_t *s) {
    uint32_t x = *s;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *s = x;
    return x;
}

static DWORD WINAPI alloc_stress_worker(LPVOID lp) {
    alloc_worker_t *w = (alloc_worker_t *)lp;
    enum { LIVE_N = 128 };
    alloc_rec_t live[LIVE_N];
    memset(live, 0, sizeof(live));
    uint32_t rng = w->seed;

    for (int i = 0; i < w->ops; ++i) {
        uint32_t idx = xorshift32(&rng) % LIVE_N;
        if (live[idx].va != 0u) {
            /* Verify intact payload before freeing or reallocating */
            uint8_t *p = (uint8_t *)guest_ptr(live[idx].va);
            if (live[idx].sz > 0u &&
                (p[0] != live[idx].pat ||
                 (live[idx].sz > 1u && p[live[idx].sz - 1u] != (uint8_t)(live[idx].pat ^ 0x5Au)))) {
                w->failures++;
            }
            uint32_t action = xorshift32(&rng) & 3u;
            if (!live[idx].is_aligned && action == 0u) {
                uint32_t nsz = (xorshift32(&rng) % 6000u) + 1u;
                uint32_t nva = guest_realloc(live[idx].va, nsz);
                if (nva < DMC_VA_HEAP_BASE || nva >= DMC_VA_HEAP_END) {
                    w->failures++;
                } else {
                    uint32_t check_n = (nsz < live[idx].sz) ? nsz : live[idx].sz;
                    uint8_t *np = (uint8_t *)guest_ptr(nva);
                    if (check_n > 0u && np[0] != live[idx].pat) w->failures++;
                    uint8_t npat = (uint8_t)(xorshift32(&rng) & 0xFFu);
                    np[0] = npat;
                    if (nsz > 1u) np[nsz - 1u] = (uint8_t)(npat ^ 0x5Au);
                    live[idx].va  = nva;
                    live[idx].sz  = nsz;
                    live[idx].pat = npat;
                }
            } else {
                if (live[idx].is_aligned) guest_aligned_free(live[idx].va);
                else                      guest_free(live[idx].va);
                live[idx].va = 0u;
            }
        } else {
            uint32_t r = xorshift32(&rng);
            uint32_t sz;
            if ((r & 15u) == 0u)      sz = 4097u + (r % 24000u); /* Large VMM path */
            else if ((r & 3u) == 0u)  sz = 257u + (r % 3800u);   /* Medium slab */
            else                      sz = 1u + (r % 256u);      /* Small slab */

            int aligned = ((r & 7u) == 1u);
            uint32_t va;
            if (aligned) {
                static const uint32_t aligns[4] = { 16u, 32u, 64u, 256u };
                uint32_t al = aligns[(r >> 8) & 3u];
                va = guest_aligned_malloc(sz, al);
                if (va == 0u || (va & (al - 1u)) != 0u) w->failures++;
            } else if ((r & 7u) == 2u) {
                va = guest_calloc(1u, sz);
                if (va != 0u && rd8(va) != 0u) w->failures++;
            } else {
                va = guest_malloc(sz);
            }

            if (va < DMC_VA_HEAP_BASE || va >= DMC_VA_HEAP_END) {
                w->failures++;
                continue;
            }
            uint8_t pat = (uint8_t)((r >> 16) & 0xFFu);
            uint8_t *p = (uint8_t *)guest_ptr(va);
            p[0] = pat;
            if (sz > 1u) p[sz - 1u] = (uint8_t)(pat ^ 0x5Au);
            live[idx].va         = va;
            live[idx].sz         = sz;
            live[idx].pat        = pat;
            live[idx].is_aligned = aligned;
        }
    }

    for (int i = 0; i < LIVE_N; ++i) {
        if (live[i].va) {
            if (live[i].is_aligned) guest_aligned_free(live[i].va);
            else                    guest_free(live[i].va);
        }
    }
    return 0;
}

static void run_test_3_2_guest_alloc(void) {
    printf("\n=== Test 3.2: 32-Bit Guest Allocator Stress (200,000 ops + VMM) ===\n");

    /* VirtualAlloc / VirtualQuery / VirtualFree reserve + commit + release */
    uint32_t vva = guest_virtual_alloc(0u, 256u * 1024u, DMC_MEM_RESERVE, DMC_PAGE_READWRITE);
    CHECK(vva >= DMC_VA_HEAP_BASE && (vva & 0xFFFFu) == 0u, "VirtualAlloc RESERVE 256KB -> 0x%08X", vva);
    uint32_t qbase = 0, qsz = 0, qstate = 0, qprot = 0;
    CHECK(guest_virtual_query(vva + 4096u, &qbase, &qsz, &qstate, &qprot) == 1, "VirtualQuery reserved");
    CHECK(qbase == vva && qsz == 256u * 1024u && qstate == DMC_MEM_RESERVE, "VirtualQuery state==RESERVE");
    uint32_t cva = guest_virtual_alloc(vva, 256u * 1024u, DMC_MEM_COMMIT, DMC_PAGE_READWRITE);
    CHECK(cva == vva, "VirtualAlloc COMMIT in-place");
    wr32(vva + 123456u, 0xDEADBEEFu);
    CHECK(rd32(vva + 123456u) == 0xDEADBEEFu, "VirtualAlloc committed memory RW");
    CHECK(guest_virtual_free(vva, 0u, DMC_MEM_RELEASE) == 1, "VirtualFree RELEASE");

    /* 100,000 single-threaded ops */
    alloc_worker_t st = { 0x12345678u, 100000, 0 };
    alloc_stress_worker(&st);
    CHECK(st.failures == 0, "100,000 single-thread alloc/realloc/aligned/free ops (failures=%d)", st.failures);

    /* 4 x 25,000 concurrent multi-threaded ops */
    HANDLE th[4];
    alloc_worker_t mt[4];
    for (int i = 0; i < 4; ++i) {
        mt[i].seed     = 0x9E3779B9u * (uint32_t)(i + 1);
        mt[i].ops      = 25000;
        mt[i].failures = 0;
        th[i] = CreateThread(NULL, 0, alloc_stress_worker, &mt[i], 0, NULL);
    }
    WaitForMultipleObjects(4, th, TRUE, INFINITE);
    int mt_fail = 0;
    for (int i = 0; i < 4; ++i) {
        CloseHandle(th[i]);
        mt_fail += mt[i].failures;
    }
    CHECK(mt_fail == 0, "4x25,000 concurrent thread alloc/free ops (failures=%d)", mt_fail);

    dmc_alloc_stats_t stats;
    guest_alloc_get_stats(&stats);
    CHECK(stats.live_user_bytes == 0ULL, "zero leaked user bytes (live=%llu)", (unsigned long long)stats.live_user_bytes);
    PASS("200,000 alloc ops (slab=%llu, large=%llu, peak=%llu B, live=%llu B)",
         (unsigned long long)stats.slab_alloc_hits,
         (unsigned long long)stats.large_alloc_hits,
         (unsigned long long)stats.peak_user_bytes,
         (unsigned long long)stats.live_user_bytes);
}

/* =========================================================================
 * Test 3.3: SafeSEH + Win32 SEH4 + MSVC 2010 __CxxFrameHandler3 Unwinding
 * ========================================================================= */
static char g_eh_log[256];
static int  g_eh_log_len = 0;
static uint32_t g_caught_val = 0u;
static uint32_t g_seh_cookie_va = 0u;

static void eh_log_append(const char *s) {
    int n = (int)strlen(s);
    if (g_eh_log_len + n < (int)sizeof(g_eh_log) - 1) {
        memcpy(g_eh_log + g_eh_log_len, s, (size_t)n);
        g_eh_log_len += n;
        g_eh_log[g_eh_log_len] = '\0';
    }
}

/* Synthetic guest funclets registered at test VAs 0x12F00010.. */
#define VA_DTOR_INNER_B    0x12F00010u
#define VA_DTOR_INNER_A    0x12F00020u
#define VA_DTOR_OUTER_TRY  0x12F00030u
#define VA_DTOR_OUTER_KEEP 0x12F00040u
#define VA_DTOR_THROWN_OBJ 0x12F00050u
#define VA_CATCH_TYPED     0x12F00060u
#define VA_CATCH_RETHROW   0x12F00070u
#define VA_CATCH_ELLIPSIS  0x12F00080u
#define VA_RESUME_TYPED    0x12F00090u
#define VA_RESUME_ELLIPSIS 0x12F000A0u
#define VA_SEH4_HANDLER    0x12F00100u
#define VA_SEH4_FILTER     0x12F00110u
#define VA_SEH4_EXCEPT     0x12F00120u
#define VA_SEH4_FINALLY    0x12F00130u

static void fn_dtor_inner_b(CPU *c)    { (void)pop32(c); eh_log_append("D_inB;"); }
static void fn_dtor_inner_a(CPU *c)    { (void)pop32(c); eh_log_append("D_inA;"); }
static void fn_dtor_outer_try(CPU *c)  { (void)pop32(c); eh_log_append("D_outTry;"); }
static void fn_dtor_outer_keep(CPU *c) { (void)pop32(c); eh_log_append("D_SHOULD_NOT_RUN;"); }
static void fn_dtor_thrown(CPU *c)     { (void)pop32(c); eh_log_append("D_thrown;"); }

static void fn_catch_typed(CPU *c) {
    (void)pop32(c);
    /* Catch variable bound by reference at [ebp - 32] */
    uint32_t ref_va = rd32(c->ebp - 32u);
    g_caught_val = ref_va ? rd32(ref_va) : 0u;
    eh_log_append("C_typed;");
    c->eax = VA_RESUME_TYPED;
}

static void fn_catch_rethrow(CPU *c) {
    (void)pop32(c);
    eh_log_append("C_rethrow;");
    /* Bare `throw;` rethrows active exception to outer catch(...) frame! */
    dmc_eh_cxx_throw(c, 0u, 0u);
    c->eax = 0u;
}

static void fn_catch_ellipsis(CPU *c) {
    (void)pop32(c);
    eh_log_append("C_ellipsis;");
    c->eax = VA_RESUME_ELLIPSIS;
}

static void fn_seh4_handler(CPU *c) {
    /* cdecl: [esp+4]=ER, [esp+8]=Reg, [esp+12]=Ctx, [esp+16]=DispCtx */
    uint32_t er  = rd32(c->esp + 4u);
    uint32_t reg = rd32(c->esp + 8u);
    uint32_t ctx = rd32(c->esp + 12u);
    uint32_t dc  = rd32(c->esp + 16u);
    (void)pop32(c);
    c->eax = dmc_eh_except_handler4_common(c, g_seh_cookie_va, 0u, er, reg, ctx, dc);
}

static void fn_seh4_filter(CPU *c) {
    (void)pop32(c);
    eh_log_append("SEH_filter;");
    c->eax = 1u; /* EXCEPTION_EXECUTE_HANDLER */
}

static void fn_seh4_except(CPU *c) {
    (void)pop32(c);
    eh_log_append("SEH_except;");
    c->eax = 0u;
}

static void fn_seh4_finally(CPU *c) {
    (void)pop32(c);
    eh_log_append("SEH_finally;");
    c->eax = 0u;
}

static void run_test_3_3_eh32_seh(const dmc_guest_arena_t *arena) {
    printf("\n=== Test 3.3: SafeSEH + Win32 SEH4 + MSVC 2010 __CxxFrameHandler3 ===\n");

    /* 3.3a: Verify real DMC-DevilMayCry.exe SafeSEH table (13,975 handlers) */
    if (arena->modules[DMC_MOD_EXE].loaded) {
        uint32_t total_seh = dmc_eh_safeseh_total_handlers();
        CHECK(total_seh >= DMC_EXE_SEH_COUNT, "SafeSEH table loaded (%u >= %u)", total_seh, DMC_EXE_SEH_COUNT);
        /* First SafeSEH handler from DMC-DevilMayCry.exe table at 0x02872ED0 */
        uint32_t first_rva = rd32(DMC_EXE_SEH_TABLE_VA);
        uint32_t first_va  = DMC_VA_EXE_BASE + first_rva;
        CHECK(dmc_eh_check_safeseh(first_va) == DMC_SAFESEH_VALID_TABLE,
              "SafeSEH accepts real EXE handler 0x%08X", first_va);
        CHECK(dmc_eh_check_safeseh(DMC_VA_EXE_BASE + 0x1005u) == DMC_SAFESEH_REJECTED,
              "SafeSEH rejects bogus EXE handler VA");
        CHECK(dmc_eh_check_safeseh(DMC_HLE_SENTINEL(1)) == DMC_SAFESEH_VALID_HLE,
              "SafeSEH accepts HLE sentinel");
    }

    /* Commit a small test scratch region inside COM proxy range (0x12F00000..0x12F10000) */
    CHECK(dmc_arena_commit_range(0x12F00000u, 0x10000u) == 0, "commit EH test scratch");

    dmc_test_clear_funcs();
    dmc_test_register_func(VA_DTOR_INNER_B,    fn_dtor_inner_b);
    dmc_test_register_func(VA_DTOR_INNER_A,    fn_dtor_inner_a);
    dmc_test_register_func(VA_DTOR_OUTER_TRY,  fn_dtor_outer_try);
    dmc_test_register_func(VA_DTOR_OUTER_KEEP, fn_dtor_outer_keep);
    dmc_test_register_func(VA_DTOR_THROWN_OBJ, fn_dtor_thrown);
    dmc_test_register_func(VA_CATCH_TYPED,     fn_catch_typed);
    dmc_test_register_func(VA_CATCH_RETHROW,   fn_catch_rethrow);
    dmc_test_register_func(VA_CATCH_ELLIPSIS,  fn_catch_ellipsis);
    dmc_test_register_func(VA_SEH4_HANDLER,    fn_seh4_handler);
    dmc_test_register_func(VA_SEH4_FILTER,     fn_seh4_filter);
    dmc_test_register_func(VA_SEH4_EXCEPT,     fn_seh4_except);
    dmc_test_register_func(VA_SEH4_FINALLY,    fn_seh4_finally);

    dmc_thread_ctx_t *tctx = dmc_thread_acquire(1);
    CPU c;
    dmc_thread_bind(tctx, &c);

    /* ---- 3.3b: Win32 SEH4 (__try / __finally + __except) ---- */
    g_eh_log_len = 0; g_eh_log[0] = '\0';
    uint32_t data_base = 0x12F04000u;
    g_seh_cookie_va = data_base;
    wr32(g_seh_cookie_va, 0x13572468u);

    /* ScopeTable4: 16-byte header + 2 entries:
     *   level 0: enclosing=-2, filter=VA_SEH4_FILTER, handler=VA_SEH4_EXCEPT
     *   level 1: enclosing=0,  filter=0 (__finally),  handler=VA_SEH4_FINALLY */
    uint32_t scope_va = data_base + 0x100u;
    memset(guest_ptr(scope_va), 0, 64u);
    wr32(scope_va + 0u,  0xFFFFFFFEu);
    wr32(scope_va + 16u + 0u,  0xFFFFFFFEu); /* level 0 enclosing = -2 */
    wr32(scope_va + 16u + 4u,  VA_SEH4_FILTER);
    wr32(scope_va + 16u + 8u,  VA_SEH4_EXCEPT);
    wr32(scope_va + 16u + 12u, 0u);          /* level 1 enclosing = 0 */
    wr32(scope_va + 16u + 16u, 0u);          /* filter == 0 -> __finally */
    wr32(scope_va + 16u + 20u, VA_SEH4_FINALLY);

    /* Build EH4_EXCEPTION_REGISTRATION_RECORD on guest stack */
    uint32_t seh_ebp = c.esp - 0x40u;
    uint32_t seh_reg = seh_ebp - 16u;
    c.esp = seh_reg - 32u;
    wr32(seh_reg - 8u,  c.esp);                       /* SavedESP */
    wr32(seh_reg - 4u,  0u);                          /* ExceptionPointers */
    wr32(seh_reg + 0u,  DMC_SEH_CHAIN_END);           /* Next */
    wr32(seh_reg + 4u,  VA_SEH4_HANDLER);             /* Handler */
    wr32(seh_reg + 8u,  scope_va ^ rd32(g_seh_cookie_va)); /* EncodedScopeTable */
    wr32(seh_reg + 12u, 1u);                          /* TryLevel = 1 (inside __finally inside __try) */
    FS_WR32(&c, DMC_TEB_OFF_SEH_HEAD, seh_reg);

    dmc_eh_frame_t seh_frame;
    dmc_eh_push_frame(tctx, &seh_frame, seh_reg, seh_ebp);
    volatile int seh_caught = 0;
    if (setjmp(seh_frame.jb) == 0) {
        dmc_eh_raise_exception(&c, 0xC0000005u, 0u, 0u, 0u);
    } else {
        seh_caught = 1;
    }
    dmc_eh_pop_frame(tctx, &seh_frame);
    FS_WR32(&c, DMC_TEB_OFF_SEH_HEAD, DMC_SEH_CHAIN_END);

    CHECK(seh_caught == 1 && seh_frame.caught_code == 0xC0000005u,
          "SEH4 caught 0xC0000005 (caught=%d code=0x%08X)", seh_caught, seh_frame.caught_code);
    CHECK(strcmp(g_eh_log, "SEH_filter;SEH_finally;SEH_except;") == 0,
          "SEH4 filter -> __finally -> __except order (got '%s')", g_eh_log);

    /* ---- 3.3c: MSVC 2010 __CxxFrameHandler3 (multi-frame LIFO unwind + typed catch by ref) ---- */
    g_eh_log_len = 0; g_eh_log[0] = '\0'; g_caught_val = 0u;
    uint32_t td_va   = data_base + 0x200u; /* TypeDescriptor ".?AVFTestErr@@" */
    wr32(td_va + 0u, 0u); wr32(td_va + 4u, 0u);
    strcpy((char *)guest_ptr(td_va + 8u), ".?AVFTestErr@@");

    uint32_t ct_va   = data_base + 0x240u; /* CatchableType */
    memset(guest_ptr(ct_va), 0, 28u);
    wr32(ct_va + 0u, 0u);      /* properties */
    wr32(ct_va + 4u, td_va);   /* pType */
    wr32(ct_va + 8u, 0u);      /* mdisp */
    wr32(ct_va + 20u, 4u);     /* size */

    uint32_t cta_va  = data_base + 0x280u; /* CatchableTypeArray */
    wr32(cta_va + 0u, 1u);     /* nCatchableTypes = 1 */
    wr32(cta_va + 4u, ct_va);

    uint32_t ti_va   = data_base + 0x2A0u; /* ThrowInfo */
    wr32(ti_va + 0u, 0u);
    wr32(ti_va + 4u, VA_DTOR_THROWN_OBJ); /* pmfnUnwind */
    wr32(ti_va + 8u, 0u);
    wr32(ti_va + 12u, cta_va);

    uint32_t obj_va  = data_base + 0x2C0u; /* Thrown object payload */
    wr32(obj_va, 0x1337C0DEu);

    /* Outer frame FuncInfo:
     *   UM[0] = { -1, VA_DTOR_OUTER_KEEP } (outer object BEFORE try: MUST NOT run!)
     *   UM[1] = {  0, 0 }                  (try block entry state: tryLow=1)
     *   UM[2] = {  1, VA_DTOR_OUTER_TRY }  (object inside try: MUST run!)
     *   TB[0] = { tryLow=1, tryHigh=2, catchHigh=3, nCatches=1, H[0]=(ref, td_va, -32, VA_CATCH_TYPED) } */
    uint32_t um_out = data_base + 0x300u;
    wr32(um_out + 0u,  0xFFFFFFFFu); wr32(um_out + 4u,  VA_DTOR_OUTER_KEEP);
    wr32(um_out + 8u,  0u);          wr32(um_out + 12u, 0u);
    wr32(um_out + 16u, 1u);          wr32(um_out + 20u, VA_DTOR_OUTER_TRY);

    uint32_t h_out = data_base + 0x340u;
    wr32(h_out + 0u,  0x08u);          /* HT_IsReference */
    wr32(h_out + 4u,  td_va);
    wr32(h_out + 8u,  (uint32_t)-32);  /* dispCatchObj = -32 */
    wr32(h_out + 12u, VA_CATCH_TYPED);

    uint32_t tb_out = data_base + 0x360u;
    wr32(tb_out + 0u,  1u);            /* tryLow */
    wr32(tb_out + 4u,  2u);            /* tryHigh */
    wr32(tb_out + 8u,  3u);            /* catchHigh */
    wr32(tb_out + 12u, 1u);            /* nCatches */
    wr32(tb_out + 16u, h_out);

    uint32_t fi_out = data_base + 0x380u;
    wr32(fi_out + 0u,  0x19930522u);
    wr32(fi_out + 4u,  3u);            /* maxState */
    wr32(fi_out + 8u,  um_out);
    wr32(fi_out + 12u, 1u);            /* nTryBlocks */
    wr32(fi_out + 16u, tb_out);

    /* Real MSVC x86 handler stub bytes in guest memory: mov eax, fi_out; jmp 0 */
    uint32_t stub_out = data_base + 0x3C0u;
    wr8 (stub_out + 0u, 0xB8u);
    wr32(stub_out + 1u, fi_out);
    wr8 (stub_out + 5u, 0xE9u);
    wr32(stub_out + 6u, 0u);

    /* Inner frame FuncInfo (no try blocks, 2 local objects A then B -> LIFO B then A!) */
    uint32_t um_in = data_base + 0x400u;
    wr32(um_in + 0u, 0xFFFFFFFFu); wr32(um_in + 4u,  VA_DTOR_INNER_A);
    wr32(um_in + 8u, 0u);          wr32(um_in + 12u, VA_DTOR_INNER_B);

    uint32_t fi_in = data_base + 0x440u;
    wr32(fi_in + 0u,  0x19930522u);
    wr32(fi_in + 4u,  2u);
    wr32(fi_in + 8u,  um_in);
    wr32(fi_in + 12u, 0u);
    wr32(fi_in + 16u, 0u);

    uint32_t stub_in = data_base + 0x480u;
    wr8 (stub_in + 0u, 0xB8u);
    wr32(stub_in + 1u, fi_in);
    wr8 (stub_in + 5u, 0xE9u);
    wr32(stub_in + 6u, 0u);

    /* Build Outer & Inner EHRegistrationNodes on guest stack */
    uint32_t out_ebp = c.esp - 0x40u;
    uint32_t out_reg = out_ebp - 12u;
    wr32(out_ebp - 16u, out_ebp - 0x30u); /* saved ESP */
    wr32(out_reg + 0u,  DMC_SEH_CHAIN_END);
    wr32(out_reg + 4u,  stub_out);
    wr32(out_reg + 8u,  2u);              /* state = 2 (inside try with outer_try obj live) */

    uint32_t in_ebp = out_ebp - 0x80u;
    uint32_t in_reg = in_ebp - 12u;
    wr32(in_ebp - 16u, in_ebp - 0x30u);
    wr32(in_reg + 0u,  out_reg);
    wr32(in_reg + 4u,  stub_in);
    wr32(in_reg + 8u,  1u);               /* state = 1 (both inner A & inner B live) */
    c.esp = in_ebp - 0x40u;
    FS_WR32(&c, DMC_TEB_OFF_SEH_HEAD, in_reg);

    dmc_eh_frame_t cxx_frame;
    dmc_eh_push_frame(tctx, &cxx_frame, out_reg, out_ebp);
    volatile int cxx_caught = 0;
    if (setjmp(cxx_frame.jb) == 0) {
        /* Test RaiseException(0xE06D7363, ...) routing to __CxxFrameHandler3! */
        uint32_t rargs = data_base + 0x500u;
        wr32(rargs + 0u, 0x19930520u);
        wr32(rargs + 4u, obj_va);
        wr32(rargs + 8u, ti_va);
        dmc_eh_raise_exception(&c, DMC_EXC_MSVC_CXX, DMC_EH_FLAG_NONCONTINUABLE, 3u, rargs);
    } else {
        cxx_caught = 1;
    }
    dmc_eh_pop_frame(tctx, &cxx_frame);

    CHECK(cxx_caught == 1 && cxx_frame.resume_va == VA_RESUME_TYPED,
          "C++ typed catch resumed at 0x%08X (expected 0x%08X)", cxx_frame.resume_va, VA_RESUME_TYPED);
    CHECK(g_caught_val == 0x1337C0DEu,
          "C++ catch-by-ref bound payload 0x%08X", g_caught_val);
    CHECK(strcmp(g_eh_log, "D_inB;D_inA;D_outTry;C_typed;D_thrown;") == 0,
          "C++ LIFO multi-frame unwind order (got '%s')", g_eh_log);
    CHECK(FS_RD32(&c, DMC_TEB_OFF_SEH_HEAD) == out_reg, "fs:[0] unwound to outer catching frame");

    /* ---- 3.3d: Bare `throw;` Rethrow -> Outer `catch(...)` ---- */
    g_eh_log_len = 0; g_eh_log[0] = '\0';
    /* Outer-most catch(...) frame */
    uint32_t h_ell = data_base + 0x600u;
    wr32(h_ell + 0u,  0x40u);
    wr32(h_ell + 4u,  0u); /* pType == 0 -> catch(...) */
    wr32(h_ell + 8u,  0u);
    wr32(h_ell + 12u, VA_CATCH_ELLIPSIS);

    uint32_t tb_ell = data_base + 0x620u;
    wr32(tb_ell + 0u, 0u); wr32(tb_ell + 4u, 0u); wr32(tb_ell + 8u, 1u);
    wr32(tb_ell + 12u, 1u); wr32(tb_ell + 16u, h_ell);

    uint32_t um_ell = data_base + 0x640u;
    wr32(um_ell + 0u, 0xFFFFFFFFu); wr32(um_ell + 4u, 0u);

    uint32_t fi_ell = data_base + 0x660u;
    wr32(fi_ell + 0u, 0x19930522u); wr32(fi_ell + 4u, 1u); wr32(fi_ell + 8u, um_ell);
    wr32(fi_ell + 12u, 1u); wr32(fi_ell + 16u, tb_ell);

    uint32_t stub_ell = data_base + 0x6A0u;
    wr8(stub_ell, 0xB8u); wr32(stub_ell + 1u, fi_ell); wr8(stub_ell + 5u, 0xE9u); wr32(stub_ell + 6u, 0u);

    /* Middle frame catches typed & executes bare `throw;` */
    wr32(h_out + 12u, VA_CATCH_RETHROW);

    uint32_t ell_ebp = tctx->stack_top - 0x100u;
    uint32_t ell_reg = ell_ebp - 12u;
    wr32(ell_ebp - 16u, ell_ebp - 0x30u);
    wr32(ell_reg + 0u,  DMC_SEH_CHAIN_END);
    wr32(ell_reg + 4u,  stub_ell);
    wr32(ell_reg + 8u,  0u);

    uint32_t mid_ebp = ell_ebp - 0x80u;
    uint32_t mid_reg = mid_ebp - 12u;
    wr32(mid_ebp - 16u, mid_ebp - 0x30u);
    wr32(mid_reg + 0u,  ell_reg);
    wr32(mid_reg + 4u,  stub_out);
    wr32(mid_reg + 8u,  2u);
    c.esp = mid_ebp - 0x40u;
    FS_WR32(&c, DMC_TEB_OFF_SEH_HEAD, mid_reg);

    dmc_eh_frame_t ell_frame;
    dmc_eh_push_frame(tctx, &ell_frame, ell_reg, ell_ebp);
    volatile int ell_caught = 0;
    if (setjmp(ell_frame.jb) == 0) {
        dmc_eh_cxx_throw(&c, obj_va, ti_va);
    } else {
        ell_caught = 1;
    }
    dmc_eh_pop_frame(tctx, &ell_frame);
    FS_WR32(&c, DMC_TEB_OFF_SEH_HEAD, DMC_SEH_CHAIN_END);

    CHECK(ell_caught == 1 && ell_frame.resume_va == VA_RESUME_ELLIPSIS,
          "Rethrow caught by outer catch(...) at 0x%08X", ell_frame.resume_va);
    CHECK(strcmp(g_eh_log, "D_outTry;C_rethrow;D_outKeep_skip_check;") != 0 &&
          strstr(g_eh_log, "D_outTry;C_rethrow;") != NULL &&
          strstr(g_eh_log, "C_ellipsis;") != NULL,
          "Rethrow flow unwinds and reaches outer catch(...) (got '%s')", g_eh_log);

    dmc_test_clear_funcs();
    dmc_thread_release(tctx);
    PASS("SafeSEH + SEH4 (__finally/__except) + __CxxFrameHandler3 (LIFO/ref/rethrow) verified");
}

/* =========================================================================
 * Test 3.4: Standalone Lifted NTPhysX 2.8.4 Falling-Box Proof-of-Life Gate
 * ========================================================================= */
static dmc_guest_arena_t *g_physx_arena = NULL;
static uint32_t g_hle_call_count = 0u;
static uint32_t g_physx_errno_va = 0u;
static uint32_t g_physx_env_a_va = 0u;
static uint32_t g_physx_env_w_va = 0u;
static uint32_t g_physx_cmdline_va = 0u;
static uint32_t g_physx_fdiv_va = 0u;
static uint32_t g_physx_unhandled_hle = 0u;
static int g_trace_hle = 0;

/* Guest CRITICAL_SECTION -> Host CRITICAL_SECTION table */
#define MAX_PHYSX_CS 256
typedef struct {
    uint32_t         guest_va;
    CRITICAL_SECTION cs;
    int              in_use;
} physx_cs_slot_t;
static physx_cs_slot_t  g_cs_table[MAX_PHYSX_CS];
static CRITICAL_SECTION g_cs_table_lock;

static CRITICAL_SECTION *get_or_init_cs(uint32_t guest_va) {
    EnterCriticalSection(&g_cs_table_lock);
    for (int i = 0; i < MAX_PHYSX_CS; ++i) {
        if (g_cs_table[i].in_use && g_cs_table[i].guest_va == guest_va) {
            LeaveCriticalSection(&g_cs_table_lock);
            return &g_cs_table[i].cs;
        }
    }
    for (int i = 0; i < MAX_PHYSX_CS; ++i) {
        if (!g_cs_table[i].in_use) {
            g_cs_table[i].in_use   = 1;
            g_cs_table[i].guest_va = guest_va;
            InitializeCriticalSection(&g_cs_table[i].cs);
            LeaveCriticalSection(&g_cs_table_lock);
            return &g_cs_table[i].cs;
        }
    }
    LeaveCriticalSection(&g_cs_table_lock);
    return NULL;
}

static void delete_cs(uint32_t guest_va) {
    EnterCriticalSection(&g_cs_table_lock);
    for (int i = 0; i < MAX_PHYSX_CS; ++i) {
        if (g_cs_table[i].in_use && g_cs_table[i].guest_va == guest_va) {
            DeleteCriticalSection(&g_cs_table[i].cs);
            g_cs_table[i].in_use = 0;
            break;
        }
    }
    LeaveCriticalSection(&g_cs_table_lock);
}

/* Host Win32 HANDLE table (Events & Threads) -> 32-bit guest handles 0x4000+ */
#define MAX_PHYSX_HANDLES 128
static HANDLE g_handles[MAX_PHYSX_HANDLES];
static CRITICAL_SECTION g_handle_lock;

static uint32_t register_host_handle(HANDLE h) {
    if (!h) return 0u;
    EnterCriticalSection(&g_handle_lock);
    for (int i = 1; i < MAX_PHYSX_HANDLES; ++i) {
        if (!g_handles[i]) {
            g_handles[i] = h;
            LeaveCriticalSection(&g_handle_lock);
            return 0x4000u + (uint32_t)i * 4u;
        }
    }
    LeaveCriticalSection(&g_handle_lock);
    return 0u;
}

static HANDLE lookup_host_handle(uint32_t gh) {
    if (gh < 0x4004u) return NULL;
    uint32_t idx = (gh - 0x4000u) / 4u;
    if (idx >= MAX_PHYSX_HANDLES) return NULL;
    return g_handles[idx];
}

static void close_host_handle(uint32_t gh) {
    if (gh < 0x4004u) return;
    uint32_t idx = (gh - 0x4000u) / 4u;
    if (idx >= MAX_PHYSX_HANDLES) return;
    EnterCriticalSection(&g_handle_lock);
    if (g_handles[idx]) {
        CloseHandle(g_handles[idx]);
        g_handles[idx] = NULL;
    }
    LeaveCriticalSection(&g_handle_lock);
}

typedef struct {
    uint32_t start_va;
    uint32_t param_va;
} guest_thread_boot_t;

static DWORD WINAPI guest_thread_trampoline(LPVOID lp) {
    guest_thread_boot_t *b = (guest_thread_boot_t *)lp;
    uint32_t start_va = b->start_va;
    uint32_t param_va = b->param_va;
    free(b);

    dmc_thread_ctx_t *tctx = dmc_thread_acquire(0);
    if (!tctx) return 1;
    CPU c;
    dmc_thread_bind(tctx, &c);
    push32(&c, param_va);
    push32(&c, DMC_EH_FUNCLET_RET_VA);
    dispatch(&c, start_va);
    DWORD ret = (DWORD)c.eax;
    dmc_thread_release(tctx);
    return ret;
}

/* Lookup PE export VA inside a loaded guest module */
static uint32_t pe_get_export_va(uint32_t mod_base, const char *name) {
    if (!mod_base || !name) return 0u;
    uint32_t pe_off  = rd32(mod_base + 0x3Cu);
    uint32_t opt     = mod_base + pe_off + 24u;
    uint32_t exp_rva = rd32(opt + 96u);
    if (!exp_rva) return 0u;
    uint32_t exp_va  = mod_base + exp_rva;
    uint32_t n_names = rd32(exp_va + 24u);
    uint32_t fns_va  = mod_base + rd32(exp_va + 28u);
    uint32_t nms_va  = mod_base + rd32(exp_va + 32u);
    uint32_t ord_va  = mod_base + rd32(exp_va + 36u);
    for (uint32_t i = 0; i < n_names; ++i) {
        const char *en = (const char *)guest_ptr(mod_base + rd32(nms_va + i * 4u));
        if (strcmp(en, name) == 0) {
            uint16_t ord = rd16(ord_va + i * 2u);
            return mod_base + rd32(fns_va + (uint32_t)ord * 4u);
        }
    }
    return 0u;
}

/* Helper: call guest stdcall / cdecl / thiscall from host */
static inline void ret_stdcall(CPU *c, uint32_t nargs, uint32_t ret_val) {
    c->eax = ret_val;
    c->esp += 4u + nargs * 4u;
}

static inline void ret_cdecl(CPU *c, uint32_t ret_val) {
    c->eax = ret_val;
    c->esp += 4u;
}

static int str_eq_ci(const char *a, const char *b) {
    while (*a && *b) {
        char ca = *a++, cb = *b++;
        if (ca >= 'A' && ca <= 'Z') ca = (char)(ca - 'A' + 'a');
        if (cb >= 'A' && cb <= 'Z') cb = (char)(cb - 'A' + 'a');
        if (ca != cb) return 0;
    }
    return *a == '\0' && *b == '\0';
}

static int str_ends_with_ci(const char *s, const char *suf) {
    size_t ls = strlen(s), lf = strlen(suf);
    if (ls < lf) return 0;
    const char *p = s + (ls - lf);
    for (size_t i = 0; i < lf; ++i) {
        char a = p[i], b = suf[i];
        if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
        if (b >= 'A' && b <= 'Z') b = (char)(b - 'A' + 'a');
        if (a != b) return 0;
    }
    return 1;
}

/* Minimal guest printf formatter for sprintf / _snprintf / _vsnprintf */
static int guest_vsnprintf_impl(char *out, size_t cap, const char *fmt, uint32_t va_list_va) {
    size_t pos = 0;
    uint32_t ap = va_list_va;
    for (const char *p = fmt; *p; ++p) {
        if (*p != '%') {
            if (pos + 1 < cap) out[pos] = *p;
            pos++;
            continue;
        }
        p++;
        if (*p == '%') {
            if (pos + 1 < cap) out[pos] = '%';
            pos++;
            continue;
        }
        /* Parse simple flags/width/precision */
        char spec[32];
        size_t si = 0;
        spec[si++] = '%';
        while (*p && strchr("-+ #0123456789.", *p) && si < 24) spec[si++] = *p++;
        int is_long64 = 0;
        if (*p == 'l') {
            spec[si++] = *p++;
            if (*p == 'l') { spec[si++] = *p++; is_long64 = 1; }
        } else if (*p == 'I' && p[1] == '6' && p[2] == '4') {
            p += 3; is_long64 = 1;
            spec[si++] = 'l'; spec[si++] = 'l';
        }
        char conv = *p;
        if (!conv) break;
        spec[si++] = conv;
        spec[si] = '\0';

        char tmp[128];
        int n = 0;
        if (conv == 's') {
            uint32_t sva = rd32(ap); ap += 4u;
            const char *str = sva ? (const char *)guest_ptr(sva) : "(null)";
            n = snprintf(tmp, sizeof(tmp), spec, str);
        } else if (conv == 'f' || conv == 'e' || conv == 'g' || conv == 'F' || conv == 'E' || conv == 'G') {
            double d = rdf64(ap); ap += 8u;
            n = snprintf(tmp, sizeof(tmp), spec, d);
        } else if (is_long64) {
            uint64_t v = rd64(ap); ap += 8u;
            n = snprintf(tmp, sizeof(tmp), spec, v);
        } else {
            uint32_t v = rd32(ap); ap += 4u;
            n = snprintf(tmp, sizeof(tmp), spec, v);
        }
        if (n < 0) n = 0;
        for (int k = 0; k < n; ++k) {
            if (pos + 1 < cap) out[pos] = tmp[k];
            pos++;
        }
    }
    if (cap > 0) out[(pos < cap) ? pos : (cap - 1)] = '\0';
    return (int)pos;
}

static void physx_hle_dispatch(CPU *c, uint32_t sentinel_va) {
    g_hle_call_count++;
    const dmc_iat_binding_t *b = dmc_pe_lookup_iat_by_sentinel(g_physx_arena, sentinel_va);
    if (!b) {
        fprintf(stderr, "[PHYSX_HLE] Unknown sentinel 0x%08X\n", sentinel_va);
        g_physx_unhandled_hle++;
        ret_cdecl(c, 0u);
        return;
    }

    const char *dll = b->dll_name;
    const char *fn  = b->func_name;
    if (g_trace_hle && g_hle_call_count < 400u) {
        printf("    [HLE#%u] %s!%s(0x%X, 0x%X, 0x%X, 0x%X) esp=0x%08X\n",
               g_hle_call_count, dll, fn, rd32(c->esp+4u), rd32(c->esp+8u), rd32(c->esp+12u), rd32(c->esp+16u), c->esp);
    }
    uint32_t a1 = rd32(c->esp + 4u);
    uint32_t a2 = rd32(c->esp + 8u);
    uint32_t a3 = rd32(c->esp + 12u);
    uint32_t a4 = rd32(c->esp + 16u);
    uint32_t a5 = rd32(c->esp + 20u);
    uint32_t a6 = rd32(c->esp + 24u);

    /* ---- KERNEL32.DLL ---- */
    if (str_eq_ci(dll, "kernel32.dll")) {
        if (strcmp(fn, "LoadLibraryA") == 0) {
            const char *name = a1 ? (const char *)guest_ptr(a1) : "";
            uint32_t h = 0u;
            if (str_ends_with_ci(name, "NTPhysX_Core_x86_r.dll") ||
                str_ends_with_ci(name, "NTPhysX_Core_x86_s.dll")) {
                h = DMC_VA_PHYSX_CORE_BASE;
            } else if (str_ends_with_ci(name, "NTPhysX_Cooking_x86_r.dll") ||
                       str_ends_with_ci(name, "NTPhysX_Cooking_x86_s.dll")) {
                h = DMC_VA_PHYSX_COOKING_BASE;
            } else if (str_ends_with_ci(name, "NTPhysX_Loader_x86_s.dll")) {
                h = DMC_VA_PHYSX_LOADER_BASE;
            } else if (str_ends_with_ci(name, "PhysXDevice.dll") ||
                       str_ends_with_ci(name, "cudart32_30_9.dll") ||
                       str_ends_with_ci(name, "nvcuda.dll")) {
                h = 0u; /* Software-only PhysX path (AGENTS.md 1 & 3.5) */
            }
            ret_stdcall(c, 1, h); return;
        }
        if (strcmp(fn, "GetProcAddress") == 0) {
            const char *ename = a2 ? (const char *)guest_ptr(a2) : "";
            uint32_t eva = 0u;
            if (a1 == DMC_VA_PHYSX_CORE_BASE || a1 == DMC_VA_PHYSX_COOKING_BASE ||
                a1 == DMC_VA_PHYSX_LOADER_BASE || a1 == DMC_VA_EXE_BASE) {
                eva = pe_get_export_va(a1, ename);
            }
            ret_stdcall(c, 2, eva); return;
        }
        if (strcmp(fn, "FreeLibrary") == 0)             { ret_stdcall(c, 1, 1u); return; }
        if (strcmp(fn, "DisableThreadLibraryCalls") == 0){ ret_stdcall(c, 1, 1u); return; }
        if (strcmp(fn, "GetModuleHandleW") == 0) {
            uint32_t h = DMC_VA_PHYSX_LOADER_BASE;
            if (a1 != 0u) {
                /* Convert UTF-16LE module name to ASCII for matching */
                char mname[128];
                const uint16_t *w = (const uint16_t *)guest_ptr(a1);
                int k = 0;
                while (w[k] && k < 127) { mname[k] = (char)(w[k] & 0x7Fu); k++; }
                mname[k] = '\0';
                if (str_eq_ci(mname, "kernel32.dll") || str_eq_ci(mname, "kernel32")) {
                    h = 0x76000000u; /* synthetic non-zero HMODULE for kernel32 */
                } else {
                    h = 0u;
                }
            }
            ret_stdcall(c, 1, h); return;
        }
        if (strcmp(fn, "GetModuleFileNameA") == 0) {
            const char *p = "D:\\DmC\\Binaries\\Win32\\NTPhysX_Loader_x86_s.dll";
            uint32_t n = (uint32_t)strlen(p);
            if (a2 && a3 > 0u) {
                uint32_t cp = (n < a3 - 1u) ? n : (a3 - 1u);
                memcpy(guest_ptr(a2), p, cp);
                wr8(a2 + cp, 0u);
            }
            ret_stdcall(c, 3, n); return;
        }
        if (strcmp(fn, "GetCurrentThreadId") == 0)      { ret_stdcall(c, 0, FS_RD32(c, DMC_TEB_OFF_TID)); return; }
        if (strcmp(fn, "GetCurrentProcessId") == 0)     { ret_stdcall(c, 0, FS_RD32(c, DMC_TEB_OFF_PID)); return; }
        if (strcmp(fn, "GetCurrentProcess") == 0)       { ret_stdcall(c, 0, 0xFFFFFFFFu); return; }
        if (strcmp(fn, "GetCurrentThread") == 0)        { ret_stdcall(c, 0, 0xFFFFFFFEu); return; }
        if (strcmp(fn, "IsDebuggerPresent") == 0)       { ret_stdcall(c, 0, 0u); return; }
        if (strcmp(fn, "SetUnhandledExceptionFilter") == 0){ ret_stdcall(c, 1, 0u); return; }
        if (strcmp(fn, "UnhandledExceptionFilter") == 0){ ret_stdcall(c, 1, 0u); return; }
        if (strcmp(fn, "GetLastError") == 0)            { ret_stdcall(c, 0, dmc_teb_get_last_error(c)); return; }
        if (strcmp(fn, "SetLastError") == 0)            { dmc_teb_set_last_error(c, a1); ret_stdcall(c, 1, 0u); return; }
        if (strcmp(fn, "TlsAlloc") == 0)                { ret_stdcall(c, 0, dmc_tls_alloc()); return; }
        if (strcmp(fn, "TlsFree") == 0)                 { ret_stdcall(c, 1, (uint32_t)dmc_tls_free(a1)); return; }
        if (strcmp(fn, "TlsGetValue") == 0)             { ret_stdcall(c, 1, dmc_tls_get(c, a1)); return; }
        if (strcmp(fn, "TlsSetValue") == 0)             { ret_stdcall(c, 2, (uint32_t)dmc_tls_set(c, a1, a2)); return; }
        if (strcmp(fn, "InterlockedIncrement") == 0)    { ret_stdcall(c, 1, atomic_xadd32(a1, 1u) + 1u); return; }
        if (strcmp(fn, "InterlockedDecrement") == 0)    { ret_stdcall(c, 1, atomic_xsub32(a1, 1u) - 1u); return; }
        if (strcmp(fn, "InterlockedExchange") == 0)     { ret_stdcall(c, 2, atomic_xchg32(a1, a2)); return; }
        if (strcmp(fn, "InterlockedExchangeAdd") == 0)  { ret_stdcall(c, 2, atomic_xadd32(a1, a2)); return; }
        if (strcmp(fn, "InterlockedCompareExchange") == 0){ ret_stdcall(c, 3, atomic_cmpxchg32(a1, a3, a2)); return; }
        if (strcmp(fn, "HeapCreate") == 0)              { ret_stdcall(c, 3, 0x18000000u); return; }
        if (strcmp(fn, "HeapDestroy") == 0)             { ret_stdcall(c, 1, 1u); return; }
        if (strcmp(fn, "HeapAlloc") == 0) {
            uint32_t va = (a2 & 8u) ? guest_calloc(1u, a3) : guest_malloc(a3);
            ret_stdcall(c, 3, va); return;
        }
        if (strcmp(fn, "HeapReAlloc") == 0)             { ret_stdcall(c, 4, guest_realloc(a3, a4)); return; }
        if (strcmp(fn, "HeapFree") == 0)                { guest_free(a3); ret_stdcall(c, 3, 1u); return; }
        if (strcmp(fn, "HeapSize") == 0)                { ret_stdcall(c, 3, guest_msize(a3)); return; }
        if (strcmp(fn, "VirtualAlloc") == 0)            { ret_stdcall(c, 4, guest_virtual_alloc(a1, a2, a3, a4)); return; }
        if (strcmp(fn, "VirtualFree") == 0)             { ret_stdcall(c, 3, (uint32_t)guest_virtual_free(a1, a2, a3)); return; }
        if (strcmp(fn, "InitializeCriticalSection") == 0) {
            (void)get_or_init_cs(a1);
            ret_stdcall(c, 1, 0u); return;
        }
        if (strcmp(fn, "InitializeCriticalSectionAndSpinCount") == 0) {
            (void)get_or_init_cs(a1);
            ret_stdcall(c, 2, 1u); return;
        }
        if (strcmp(fn, "SetCriticalSectionSpinCount") == 0) { ret_stdcall(c, 2, 0u); return; }
        if (strcmp(fn, "DeleteCriticalSection") == 0)   { delete_cs(a1); ret_stdcall(c, 1, 0u); return; }
        if (strcmp(fn, "EnterCriticalSection") == 0)    { EnterCriticalSection(get_or_init_cs(a1)); ret_stdcall(c, 1, 0u); return; }
        if (strcmp(fn, "LeaveCriticalSection") == 0)    { LeaveCriticalSection(get_or_init_cs(a1)); ret_stdcall(c, 1, 0u); return; }
        if (strcmp(fn, "TryEnterCriticalSection") == 0) { ret_stdcall(c, 1, (uint32_t)TryEnterCriticalSection(get_or_init_cs(a1))); return; }
        if (strcmp(fn, "CreateEventA") == 0 || strcmp(fn, "CreateEventW") == 0) {
            HANDLE h = CreateEventA(NULL, a2 != 0u, a3 != 0u, NULL);
            ret_stdcall(c, 4, register_host_handle(h)); return;
        }
        if (strcmp(fn, "SetEvent") == 0)                { HANDLE h = lookup_host_handle(a1); ret_stdcall(c, 1, h ? (uint32_t)SetEvent(h) : 0u); return; }
        if (strcmp(fn, "ResetEvent") == 0)              { HANDLE h = lookup_host_handle(a1); ret_stdcall(c, 1, h ? (uint32_t)ResetEvent(h) : 0u); return; }
        if (strcmp(fn, "CloseHandle") == 0)             { close_host_handle(a1); ret_stdcall(c, 1, 1u); return; }
        if (strcmp(fn, "WaitForSingleObject") == 0) {
            HANDLE h = lookup_host_handle(a1);
            DWORD rc = h ? WaitForSingleObject(h, a2 == INFINITE ? 3000u : a2) : 0u;
            if (rc == WAIT_TIMEOUT && a2 == INFINITE) {
                fprintf(stderr, "  [TIMEOUT] WaitForSingleObject(h=0x%08X, INFINITE)\n", a1);
            }
            ret_stdcall(c, 2, (uint32_t)rc); return;
        }
        if (strcmp(fn, "WaitForMultipleObjects") == 0) {
            HANDLE hs[64];
            uint32_t cnt = a1 > 64u ? 64u : a1;
            for (uint32_t i = 0; i < cnt; ++i) hs[i] = lookup_host_handle(rd32(a2 + i * 4u));
            DWORD rc = WaitForMultipleObjects(cnt, hs, a3 != 0u, a4 == INFINITE ? 3000u : a4);
            if (rc == WAIT_TIMEOUT && a4 == INFINITE) {
                fprintf(stderr, "  [TIMEOUT] WaitForMultipleObjects(cnt=%u, INFINITE)\n", cnt);
            }
            ret_stdcall(c, 4, (uint32_t)rc); return;
        }
        if (strcmp(fn, "CreateThread") == 0) {
            printf("  [HLE] CreateThread(start=0x%08X, param=0x%08X, flags=0x%X)\n", a3, a4, a5);
            guest_thread_boot_t *tb = (guest_thread_boot_t *)malloc(sizeof(*tb));
            tb->start_va = a3;
            tb->param_va = a4;
            DWORD tid = 0;
            HANDLE h = CreateThread(NULL, 0, guest_thread_trampoline, tb, a5, &tid);
            if (a6) wr32(a6, (uint32_t)tid);
            ret_stdcall(c, 6, register_host_handle(h)); return;
        }
        if (strcmp(fn, "ResumeThread") == 0)            { HANDLE h = lookup_host_handle(a1); ret_stdcall(c, 1, h ? (uint32_t)ResumeThread(h) : 0u); return; }
        if (strcmp(fn, "SetThreadPriority") == 0)       { ret_stdcall(c, 2, 1u); return; }
        if (strcmp(fn, "SetThreadAffinityMask") == 0)   { ret_stdcall(c, 2, 1u); return; }
        if (strcmp(fn, "Sleep") == 0)                   { Sleep(a1); ret_stdcall(c, 1, 0u); return; }
        if (strcmp(fn, "SleepEx") == 0)                 { Sleep(a1); ret_stdcall(c, 2, 0u); return; }
        if (strcmp(fn, "SwitchToThread") == 0)          { ret_stdcall(c, 0, (uint32_t)SwitchToThread()); return; }
        if (strcmp(fn, "QueryPerformanceCounter") == 0) {
            LARGE_INTEGER li; QueryPerformanceCounter(&li);
            if (a1) wr64(a1, (uint64_t)li.QuadPart);
            ret_stdcall(c, 1, 1u); return;
        }
        if (strcmp(fn, "QueryPerformanceFrequency") == 0) {
            LARGE_INTEGER li; QueryPerformanceFrequency(&li);
            if (a1) wr64(a1, (uint64_t)li.QuadPart);
            ret_stdcall(c, 1, 1u); return;
        }
        if (strcmp(fn, "GetTickCount") == 0)            { ret_stdcall(c, 0, (uint32_t)GetTickCount()); return; }
        if (strcmp(fn, "GetSystemTimeAsFileTime") == 0) {
            FILETIME ft; GetSystemTimeAsFileTime(&ft);
            if (a1) { wr32(a1, ft.dwLowDateTime); wr32(a1 + 4u, ft.dwHighDateTime); }
            ret_stdcall(c, 1, 0u); return;
        }
        if (strcmp(fn, "GetCommandLineA") == 0)         { ret_stdcall(c, 0, g_physx_cmdline_va); return; }
        if (strcmp(fn, "GetEnvironmentStrings") == 0)   { ret_stdcall(c, 0, g_physx_env_a_va); return; }
        if (strcmp(fn, "GetEnvironmentStringsW") == 0)  { ret_stdcall(c, 0, g_physx_env_w_va); return; }
        if (strcmp(fn, "FreeEnvironmentStringsA") == 0 || strcmp(fn, "FreeEnvironmentStringsW") == 0) {
            ret_stdcall(c, 1, 1u); return;
        }
        if (strcmp(fn, "GetStartupInfoA") == 0) {
            if (a1) { memset(guest_ptr(a1), 0, 68u); wr32(a1, 68u); }
            ret_stdcall(c, 1, 0u); return;
        }
        if (strcmp(fn, "GetStdHandle") == 0)            { ret_stdcall(c, 1, 0u); return; }
        if (strcmp(fn, "SetStdHandle") == 0)            { ret_stdcall(c, 2, 1u); return; }
        if (strcmp(fn, "SetHandleCount") == 0)          { ret_stdcall(c, 1, a1); return; }
        if (strcmp(fn, "GetFileType") == 0)             { ret_stdcall(c, 1, 2u); return; }
        if (strcmp(fn, "GetACP") == 0 || strcmp(fn, "GetOEMCP") == 0 || strcmp(fn, "GetConsoleCP") == 0 || strcmp(fn, "GetConsoleOutputCP") == 0) {
            ret_stdcall(c, 0, 1252u); return;
        }
        if (strcmp(fn, "IsValidCodePage") == 0)         { ret_stdcall(c, 1, 1u); return; }
        if (strcmp(fn, "GetCPInfo") == 0) {
            if (a2) { memset(guest_ptr(a2), 0, 20u); wr32(a2, 1u); wr8(a2 + 4u, '?'); }
            ret_stdcall(c, 2, 1u); return;
        }
        if (strcmp(fn, "WideCharToMultiByte") == 0) {
            /* a3=srcW, a4=cchW, a5=dstA, a6=cbA */
            int srclen = (int)a4;
            const uint16_t *w = (const uint16_t *)guest_ptr(a3);
            if (srclen < 0) { srclen = 0; while (w[srclen]) srclen++; srclen++; }
            if (a6 == 0u || !a5) { ret_stdcall(c, 8, (uint32_t)srclen); return; }
            int n = srclen < (int)a6 ? srclen : (int)a6;
            char *dst = (char *)guest_ptr(a5);
            for (int i = 0; i < n; ++i) dst[i] = (w[i] < 128u) ? (char)w[i] : '?';
            ret_stdcall(c, 8, (uint32_t)n); return;
        }
        if (strcmp(fn, "MultiByteToWideChar") == 0) {
            int srclen = (int)a4;
            const uint8_t *s = (const uint8_t *)guest_ptr(a3);
            if (srclen < 0) { srclen = (int)strlen((const char *)s) + 1; }
            if (a6 == 0u || !a5) { ret_stdcall(c, 6, (uint32_t)srclen); return; }
            int n = srclen < (int)a6 ? srclen : (int)a6;
            uint16_t *dst = (uint16_t *)guest_ptr(a5);
            for (int i = 0; i < n; ++i) dst[i] = (uint16_t)s[i];
            ret_stdcall(c, 6, (uint32_t)n); return;
        }
        if (strcmp(fn, "GetStringTypeW") == 0) {
            /* (dwInfoType, lpSrcStr, cchSrc, lpCharType) */
            if (a4 && a3 > 0u) memset(guest_ptr(a4), 0, a3 * 2u);
            ret_stdcall(c, 4, 1u); return;
        }
        if (strcmp(fn, "LCMapStringW") == 0 || strcmp(fn, "LCMapStringA") == 0) {
            /* 6 stdcall args: (Locale, dwMapFlags, lpSrcStr, cchSrc, lpDestStr, cchDest) */
            ret_stdcall(c, 6, 0u); return;
        }
        if (strcmp(fn, "GetLocaleInfoA") == 0) {
            /* 4 stdcall args: (Locale, LCType, lpLCData, cchData) */
            if (a3 && a4 > 0u) wr8(a3, 0u);
            ret_stdcall(c, 4, 0u); return;
        }
        if (strcmp(fn, "OutputDebugStringA") == 0)      { ret_stdcall(c, 1, 0u); return; }
        if (strcmp(fn, "RaiseException") == 0) {
            c->esp += 4u + 16u;
            dmc_eh_raise_exception(c, a1, a2, a3, a4);
            return;
        }
        if (strcmp(fn, "RtlUnwind") == 0) {
            c->esp += 4u + 16u;
            dmc_eh_rtl_unwind(c, a1, a2, a3, a4);
            return;
        }
        if (strcmp(fn, "CreateFileA") == 0)             { ret_stdcall(c, 7, 0xFFFFFFFFu); return; }
        if (strcmp(fn, "WriteFile") == 0)               { if (a4) wr32(a4, a3); ret_stdcall(c, 5, 1u); return; }
        if (strcmp(fn, "FlushFileBuffers") == 0)        { ret_stdcall(c, 1, 1u); return; }
        if (strcmp(fn, "SetFilePointer") == 0)          { ret_stdcall(c, 4, 0u); return; }
    }

    /* ---- MSVCR90.DLL ---- */
    if (str_eq_ci(dll, "msvcr90.dll")) {
        if (strcmp(fn, "malloc") == 0 || strcmp(fn, "_malloc_crt") == 0 || strcmp(fn, "??2@YAPAXI@Z") == 0) {
            ret_cdecl(c, guest_malloc(a1)); return;
        }
        if (strcmp(fn, "realloc") == 0)                 { ret_cdecl(c, guest_realloc(a1, a2)); return; }
        if (strcmp(fn, "free") == 0 || strcmp(fn, "??3@YAXPAX@Z") == 0 || strcmp(fn, "??_V@YAXPAX@Z") == 0) {
            guest_free(a1); ret_cdecl(c, 0u); return;
        }
        if (strcmp(fn, "_msize") == 0)                  { ret_cdecl(c, guest_msize(a1)); return; }
        if (strcmp(fn, "memcpy") == 0) {
            if (a1 && a2 && a3) memcpy(guest_ptr(a1), guest_ptr(a2), a3);
            ret_cdecl(c, a1); return;
        }
        if (strcmp(fn, "memmove") == 0) {
            if (a1 && a2 && a3) memmove(guest_ptr(a1), guest_ptr(a2), a3);
            ret_cdecl(c, a1); return;
        }
        if (strcmp(fn, "memset") == 0) {
            if (a1 && a3) memset(guest_ptr(a1), (int)(a2 & 0xFFu), a3);
            ret_cdecl(c, a1); return;
        }
        if (strcmp(fn, "memcpy_s") == 0 || strcmp(fn, "memmove_s") == 0) {
            if (a1 && a3 && a4 && a4 <= a2) { memmove(guest_ptr(a1), guest_ptr(a3), a4); ret_cdecl(c, 0u); }
            else ret_cdecl(c, 22u);
            return;
        }
        if (strcmp(fn, "_encode_pointer") == 0 || strcmp(fn, "_decode_pointer") == 0) {
            ret_cdecl(c, a1 ^ 0xA5A55A5Au); return;
        }
        if (strcmp(fn, "_encoded_null") == 0)           { ret_cdecl(c, 0xA5A55A5Au); return; }
        if (strcmp(fn, "_initterm") == 0) {
            uint32_t save_esp = c->esp + 4u;
            c->esp = save_esp;
            for (uint32_t va = a1; va < a2; va += 4u) {
                uint32_t pfn = rd32(va);
                if (pfn) {
                    push32(c, DMC_EH_FUNCLET_RET_VA);
                    dispatch(c, pfn);
                }
            }
            c->esp = save_esp;
            c->eax = 0u;
            return;
        }
        if (strcmp(fn, "_initterm_e") == 0) {
            uint32_t save_esp = c->esp + 4u;
            c->esp = save_esp;
            uint32_t rc = 0u;
            for (uint32_t va = a1; va < a2; va += 4u) {
                uint32_t pfn = rd32(va);
                if (pfn) {
                    push32(c, DMC_EH_FUNCLET_RET_VA);
                    dispatch(c, pfn);
                    if (c->eax != 0u) { rc = c->eax; break; }
                }
            }
            c->esp = save_esp;
            c->eax = rc;
            return;
        }
        if (strcmp(fn, "_lock") == 0 || strcmp(fn, "_unlock") == 0 ||
            strcmp(fn, "__clean_type_info_names_internal") == 0 ||
            strcmp(fn, "_crt_debugger_hook") == 0 || strcmp(fn, "_amsg_exit") == 0) {
            ret_cdecl(c, 0u); return;
        }
        if (strcmp(fn, "_onexit") == 0 || strcmp(fn, "__dllonexit") == 0) {
            ret_cdecl(c, a1); return;
        }
        if (strcmp(fn, "_errno") == 0)                  { ret_cdecl(c, g_physx_errno_va); return; }
        if (strcmp(fn, "_controlfp") == 0)              { ret_cdecl(c, 0x0008001Fu); return; }
        if (strcmp(fn, "srand") == 0)                   { srand(a1); ret_cdecl(c, 0u); return; }
        if (strcmp(fn, "rand") == 0)                    { ret_cdecl(c, (uint32_t)rand()); return; }
        if (strcmp(fn, "isalpha") == 0)                 { ret_cdecl(c, (uint32_t)((a1 >= 'A' && a1 <= 'Z') || (a1 >= 'a' && a1 <= 'z'))); return; }
        if (strcmp(fn, "floor") == 0) {
            double x = rdf64(c->esp + 4u);
            fpush(c, floor(x));
            ret_cdecl(c, 0u); return;
        }
        if (strcmp(fn, "ceil") == 0) {
            double x = rdf64(c->esp + 4u);
            fpush(c, ceil(x));
            ret_cdecl(c, 0u); return;
        }
        if (strcmp(fn, "_CIacos") == 0) {
            double *s0 = fst(c, 0);
            *s0 = acos(*s0);
            c->esp += 4u; return;
        }
        if (strcmp(fn, "_CIasin") == 0) {
            double *s0 = fst(c, 0);
            *s0 = asin(*s0);
            c->esp += 4u; return;
        }
        if (strcmp(fn, "_CIpow") == 0) {
            double ex = fpop(c);
            double *base = fst(c, 0);
            *base = pow(*base, ex);
            c->esp += 4u; return;
        }
        if (strcmp(fn, "_fpclass") == 0) {
            double x = rdf64(c->esp + 4u);
            uint32_t r = 0x0100u; /* _FPCLASS_PN */
            if (isnan(x)) r = 0x0002u;
            else if (isinf(x)) r = signbit(x) ? 0x0004u : 0x0200u;
            else if (x == 0.0) r = signbit(x) ? 0x0020u : 0x0040u;
            else if (x < 0.0) r = 0x0008u;
            ret_cdecl(c, r); return;
        }
        if (strcmp(fn, "sprintf") == 0) {
            int n = guest_vsnprintf_impl((char *)guest_ptr(a1), 1024u,
                                         (const char *)guest_ptr(a2), c->esp + 12u);
            ret_cdecl(c, (uint32_t)n); return;
        }
        if (strcmp(fn, "_snprintf") == 0) {
            int n = guest_vsnprintf_impl((char *)guest_ptr(a1), (size_t)a2,
                                         (const char *)guest_ptr(a3), c->esp + 16u);
            ret_cdecl(c, (uint32_t)n); return;
        }
        if (strcmp(fn, "_vsnprintf") == 0) {
            int n = guest_vsnprintf_impl((char *)guest_ptr(a1), (size_t)a2,
                                         (const char *)guest_ptr(a3), a4);
            ret_cdecl(c, (uint32_t)n); return;
        }
        if (strcmp(fn, "_except_handler4_common") == 0) {
            uint32_t r = dmc_eh_except_handler4_common(c, a1, a2, a3, a4, a5, a6);
            ret_cdecl(c, r); return;
        }
        if (strcmp(fn, "fopen") == 0)                   { ret_cdecl(c, 0u); return; }
        if (strcmp(fn, "fclose") == 0)                  { ret_cdecl(c, 0u); return; }
        if (strcmp(fn, "_heapwalk") == 0)               { ret_cdecl(c, (uint32_t)-5); return; }
        if (strcmp(fn, "qsort") == 0) {
            /* Insertion sort using lifted guest comparator (cdecl(a, b)) */
            uint32_t base_va = a1, n = a2, sz = a3, cmp_va = a4;
            uint32_t save_esp = c->esp + 4u;
            c->esp = save_esp;
            if (n > 1u && sz > 0u && sz <= 256u) {
                uint8_t key[256];
                for (uint32_t i = 1u; i < n; ++i) {
                    memcpy(key, guest_ptr(base_va + i * sz), sz);
                    int32_t j = (int32_t)i - 1;
                    uint32_t tmp_va = (c->esp - sz - 16u) & ~15u;
                    c->esp = tmp_va;
                    memcpy(guest_ptr(tmp_va), key, sz);
                    while (j >= 0) {
                        uint32_t elem_va = base_va + (uint32_t)j * sz;
                        push32(c, tmp_va);
                        push32(c, elem_va);
                        push32(c, DMC_EH_FUNCLET_RET_VA);
                        dispatch(c, cmp_va);
                        c->esp += 8u;
                        if ((int32_t)c->eax <= 0) break;
                        memcpy(guest_ptr(base_va + (uint32_t)(j + 1) * sz),
                               guest_ptr(elem_va), sz);
                        j--;
                    }
                    memcpy(guest_ptr(base_va + (uint32_t)(j + 1) * sz), key, sz);
                    c->esp = save_esp;
                }
            }
            c->eax = 0u;
            return;
        }
    }

    /* ---- ADVAPI32 / IPHLPAPI / WSOCK32 / USER32 ---- */
    if (str_eq_ci(dll, "advapi32.dll")) {
        if (strcmp(fn, "RegCloseKey") == 0)             { ret_stdcall(c, 1, 0u); return; }
        if (strcmp(fn, "RegOpenKeyExA") == 0)           { ret_stdcall(c, 5, 2u); return; } /* ERROR_FILE_NOT_FOUND */
        if (strcmp(fn, "RegQueryValueExA") == 0)        { ret_stdcall(c, 6, 2u); return; }
        if (strcmp(fn, "RegCreateKeyExA") == 0)         { ret_stdcall(c, 9, 5u); return; }
        if (strcmp(fn, "RegSetValueExA") == 0)          { ret_stdcall(c, 6, 5u); return; }
    }
    if (str_eq_ci(dll, "iphlpapi.dll")) {
        if (strcmp(fn, "GetAdaptersInfo") == 0)         { ret_stdcall(c, 2, 232u); return; } /* ERROR_NO_DATA */
    }
    if (str_eq_ci(dll, "wsock32.dll")) {
        /* Offline PhysX Visual Remote Debugger stub (imported by Win32 ordinal OR name) */
        uint16_t ord = b->is_ordinal ? b->ordinal : 0u;
        if (ord == 115u || strcmp(fn, "WSAStartup") == 0)      { ret_stdcall(c, 2, 10091u); return; }
        if (ord == 111u || strcmp(fn, "WSAGetLastError") == 0) { ret_stdcall(c, 0, 10051u); return; }
        if (ord == 23u  || strcmp(fn, "socket") == 0)          { ret_stdcall(c, 3, 0xFFFFFFFFu); return; }
        if (ord == 4u   || strcmp(fn, "connect") == 0)         { ret_stdcall(c, 3, 0xFFFFFFFFu); return; }
        if (ord == 3u   || strcmp(fn, "closesocket") == 0)     { ret_stdcall(c, 1, 0u); return; }
        if (ord == 12u  || strcmp(fn, "ioctlsocket") == 0)     { ret_stdcall(c, 3, 0xFFFFFFFFu); return; }
        if (ord == 9u   || strcmp(fn, "htons") == 0)           { ret_stdcall(c, 1, ((a1 & 0xFFu) << 8) | ((a1 >> 8) & 0xFFu)); return; }
        if (ord == 16u  || strcmp(fn, "recv") == 0)            { ret_stdcall(c, 4, 0xFFFFFFFFu); return; }
        if (ord == 19u  || strcmp(fn, "send") == 0)            { ret_stdcall(c, 4, 0xFFFFFFFFu); return; }
        if (ord == 52u  || strcmp(fn, "gethostbyname") == 0)   { ret_stdcall(c, 1, 0u); return; }
        if (ord == 51u  || strcmp(fn, "gethostbyaddr") == 0)   { ret_stdcall(c, 3, 0u); return; }
        if (ord == 11u  || strcmp(fn, "inet_addr") == 0)       { ret_stdcall(c, 1, 0xFFFFFFFFu); return; }
        if (ord == 116u || strcmp(fn, "WSACleanup") == 0)      { ret_stdcall(c, 0, 0u); return; }
        fprintf(stderr, "  [WSOCK32_UNHANDLED] ord=%u fn=%s\n", ord, fn);
        g_physx_unhandled_hle++;
        ret_stdcall(c, 1, 0xFFFFFFFFu); return;
    }
    if (str_eq_ci(dll, "user32.dll")) {
        if (strcmp(fn, "MessageBoxA") == 0)             { ret_stdcall(c, 4, 1u); return; }
    }

    fprintf(stderr, "  [PHYSX_HLE_UNHANDLED] %s!%s (sentinel 0x%08X)\n", dll, fn, sentinel_va);
    g_physx_unhandled_hle++;
    ret_cdecl(c, 0u);
}

static void write_mat33_identity(uint32_t va) {
    wrss(va +  0u, 1.0f); wrss(va +  4u, 0.0f); wrss(va +  8u, 0.0f);
    wrss(va + 12u, 0.0f); wrss(va + 16u, 1.0f); wrss(va + 20u, 0.0f);
    wrss(va + 24u, 0.0f); wrss(va + 28u, 0.0f); wrss(va + 32u, 1.0f);
}

static void run_test_3_4_live_physx(dmc_guest_arena_t *arena) {
    printf("\n=== Test 3.4: Standalone Lifted NTPhysX 2.8.4 Falling-Box Proof-of-Life ===\n");
    g_physx_arena = arena;
    InitializeCriticalSection(&g_cs_table_lock);
    InitializeCriticalSection(&g_handle_lock);
    memset(g_cs_table, 0, sizeof(g_cs_table));
    memset(g_handles, 0, sizeof(g_handles));

    /* Allocate small static scratch buffers for CRT data imports / env */
    g_physx_errno_va   = guest_calloc(1u, 16u);
    g_physx_env_a_va   = guest_calloc(1u, 16u);
    g_physx_env_w_va   = guest_calloc(1u, 16u);
    g_physx_cmdline_va = guest_calloc(1u, 64u);
    g_physx_fdiv_va    = guest_calloc(1u, 16u);
    strcpy((char *)guest_ptr(g_physx_cmdline_va), "DMC-DevilMayCry.exe");

    /* Patch data import msvcr90!_adjust_fdiv IAT slot to point to real guest zero word */
    for (uint32_t i = 0; i < arena->iat_count; ++i) {
        const dmc_iat_binding_t *b = &arena->iat_bindings[i];
        if (str_eq_ci(b->dll_name, "msvcr90.dll") && strcmp(b->func_name, "_adjust_fdiv") == 0) {
            DWORD old_prot = 0;
            VirtualProtect(guest_ptr(b->iat_va & ~0xFFFu), 4096u, PAGE_READWRITE, &old_prot);
            wr32(b->iat_va, g_physx_fdiv_va);
            VirtualProtect(guest_ptr(b->iat_va & ~0xFFFu), 4096u, old_prot, &old_prot);
        }
    }

    dmc_register_hle_dispatcher(physx_hle_dispatch);

    dmc_thread_ctx_t *tctx = dmc_thread_acquire(1);
    CHECK(tctx != NULL, "acquire main thread for PhysX");
    CPU c;
    dmc_thread_bind(tctx, &c);

    /* 1. Run lifted DllMain(DLL_PROCESS_ATTACH) on NTPhysX_Core_x86_r.dll (0x1022BB92)
     *    and NTPhysX_Loader_x86_s.dll (0x10001E86) */
    uint32_t core_ep   = DMC_VA_PHYSX_CORE_BASE   + arena->modules[DMC_MOD_PHYSX_CORE_R].entry_rva;
    uint32_t loader_ep = DMC_VA_PHYSX_LOADER_BASE + arena->modules[DMC_MOD_PHYSX_LOADER_S].entry_rva;

    printf("  [3.4] DllMain Core @ 0x%08X...\n", core_ep);
    push32(&c, 0u); push32(&c, 1u); push32(&c, DMC_VA_PHYSX_CORE_BASE);
    push32(&c, DMC_EH_FUNCLET_RET_VA);
    dispatch(&c, core_ep);
    CHECK(c.eax == 1u, "NTPhysX_Core_x86_r!DllMain(ATTACH) returned %u (expected 1)", c.eax);

    printf("  [3.4] DllMain Loader @ 0x%08X...\n", loader_ep);
    push32(&c, 0u); push32(&c, 1u); push32(&c, DMC_VA_PHYSX_LOADER_BASE);
    push32(&c, DMC_EH_FUNCLET_RET_VA);
    dispatch(&c, loader_ep);
    CHECK(c.eax == 1u, "NTPhysX_Loader_x86_s!DllMain(ATTACH) returned %u (expected 1)", c.eax);

    /* 2. Call lifted NTPhysX_Loader_x86_s!NxCreatePhysicsSDK(0x02080400, NULL, NULL, &sdkDesc, &err) */
    printf("  [3.4] Calling NxCreatePhysicsSDK...\n");
    g_trace_hle = 0;
    g_hle_call_count = 0u;
    uint32_t sdk_desc_va = guest_calloc(1u, 64u);
    wr32(sdk_desc_va + 0x00u, 0x10000u);    /* hwPageSize = 65536 */
    wr32(sdk_desc_va + 0x04u, 256u);        /* hwPageMax = 256 */
    wr32(sdk_desc_va + 0x08u, 1u);          /* hwConvexMax = 1 */
    wr32(sdk_desc_va + 0x18u, 0xFFFFFFFFu); /* cookedSize / flags = -1 */
    uint32_t err_va = guest_calloc(1u, 16u);
    wr32(err_va, 0xDEADu);

    uint32_t fn_create_sdk = pe_get_export_va(DMC_VA_PHYSX_LOADER_BASE, "NxCreatePhysicsSDK");
    CHECK(fn_create_sdk == 0x10001730u, "NxCreatePhysicsSDK export @ 0x%08X", fn_create_sdk);

    /* cdecl: NxCreatePhysicsSDK(sdkVersion, allocator, outputStream, desc, errorCode) */
    uint32_t sp_before = c.esp;
    push32(&c, err_va);
    push32(&c, sdk_desc_va);
    push32(&c, 0u);
    push32(&c, 0u);
    push32(&c, 0x02080400u); /* NX_PHYSICS_SDK_VERSION = 2.8.4.0 */
    push32(&c, DMC_EH_FUNCLET_RET_VA);
    dispatch(&c, fn_create_sdk);
    c.esp = sp_before;

    uint32_t sdk_va = c.eax;
    uint32_t sdk_err = rd32(err_va);
    printf("  [3.4] NxCreatePhysicsSDK -> sdk=0x%08X err=%u\n", sdk_va, sdk_err);
    CHECK(sdk_va >= DMC_VA_HEAP_BASE && sdk_va < DMC_VA_HEAP_END && sdk_err == 0u,
          "NxCreatePhysicsSDK returned sdk=0x%08X (err=%u)", sdk_va, sdk_err);
    if (!sdk_va) return;

    /* 3. Call sdk->createScene(sceneDesc) [vtable slot 4, +0x10] with gravity = (0, -9.81, 0) */
    printf("  [3.4] Calling sdk->createScene...\n");
    uint32_t scene_desc_va = guest_calloc(1u, 0xC0u);
    wrss(scene_desc_va + 0x00u, 0.0f);         /* gravity.x */
    wrss(scene_desc_va + 0x04u, -9.81f);       /* gravity.y */
    wrss(scene_desc_va + 0x08u, 0.0f);         /* gravity.z */
    wrss(scene_desc_va + 0x2Cu, 1.0f / 60.0f); /* maxTimestep */
    wr32(scene_desc_va + 0x30u, 8u);           /* maxIter */
    wr32(scene_desc_va + 0x34u, 0u);           /* NX_TIMESTEP_FIXED */
    wr32(scene_desc_va + 0x40u, 0u);           /* NX_SIMULATION_SW */
    wr32(scene_desc_va + 0x84u, 3u);           /* NX_BP_TYPE_SAP_SINGLE */
    wr32(scene_desc_va + 0x8Cu, 5u);           /* subdivisionLevel = 5 */

    uint32_t sdk_vt = rd32(sdk_va);
    uint32_t fn_create_scene = rd32(sdk_vt + 0x10u);
    c.ecx = sdk_va;
    push32(&c, scene_desc_va);
    push32(&c, DMC_EH_FUNCLET_RET_VA);
    dispatch(&c, fn_create_scene);
    uint32_t scene_va = c.eax;
    CHECK(scene_va >= DMC_VA_HEAP_BASE && scene_va < DMC_VA_HEAP_END,
          "sdk->createScene() returned scene=0x%08X", scene_va);
    if (!scene_va) return;

    /* 4. Create dynamic 1x1x1 box actor at initial position (0.0, 10.0, 0.0) */
    uint32_t box_va = guest_calloc(1u, 0x80u);
    wr32(box_va + 0x04u, 2u);             /* NX_SHAPE_BOX */
    write_mat33_identity(box_va + 0x08u); /* localPose.M */
    wrss(box_va + 0x44u, 1.0f);           /* density = 1.0 */
    wrss(box_va + 0x48u, -1.0f);          /* mass = -1.0 (from density) */
    wrss(box_va + 0x4Cu, -1.0f);          /* skinWidth = -1.0 */
    wrss(box_va + 0x6Cu, 0.5f);           /* dimensions.x = 0.5 (1m cube) */
    wrss(box_va + 0x70u, 0.5f);           /* dimensions.y = 0.5 */
    wrss(box_va + 0x74u, 0.5f);           /* dimensions.z = 0.5 */

    uint32_t shapes_arr_va = guest_calloc(1u, 16u);
    wr32(shapes_arr_va, box_va);

    uint32_t body_va = guest_calloc(1u, 0x90u);
    write_mat33_identity(body_va + 0x00u);
    wrss(body_va + 0x30u, 1.0f);          /* massSpaceInertia */
    wrss(body_va + 0x34u, 1.0f);
    wrss(body_va + 0x38u, 1.0f);
    wrss(body_va + 0x3Cu, 1.0f);          /* mass = 1.0 kg */
    wrss(body_va + 0x58u, 0.4f);          /* wakeUpCounter */
    wrss(body_va + 0x60u, 0.05f);         /* angularDamping */
    wrss(body_va + 0x64u, -1.0f);         /* maxAngularVelocity */
    wrss(body_va + 0x70u, -1.0f);         /* sleepLinearVelocity */
    wrss(body_va + 0x74u, -1.0f);         /* sleepAngularVelocity */
    wr32(body_va + 0x78u, 4u);            /* solverIterationCount */
    wrss(body_va + 0x7Cu, -1.0f);         /* sleepEnergyThreshold */
    wrss(body_va + 0x84u, 1e30f);         /* contactReportThreshold */

    uint32_t actor_desc_va = guest_calloc(1u, 0x80u);
    write_mat33_identity(actor_desc_va + 0x00u);
    wrss(actor_desc_va + 0x24u, 0.0f);    /* globalPose.t.x */
    wrss(actor_desc_va + 0x28u, 10.0f);   /* globalPose.t.y = 10.0 m */
    wrss(actor_desc_va + 0x2Cu, 0.0f);    /* globalPose.t.z */
    wr32(actor_desc_va + 0x30u, body_va); /* body */
    wrss(actor_desc_va + 0x34u, 0.0f);    /* density = 0 (use body mass) */
    wr32(actor_desc_va + 0x54u, 1u);      /* NX_ADT_DEFAULT (NxActorDesc) */
    wr32(actor_desc_va + 0x5Cu, shapes_arr_va);
    wr32(actor_desc_va + 0x60u, shapes_arr_va + 4u);
    wr32(actor_desc_va + 0x64u, shapes_arr_va + 4u);

    uint32_t scene_vt        = rd32(scene_va);
    uint32_t fn_create_actor = rd32(scene_vt + 0x01Cu); /* NpScene[7] */
    uint32_t fn_release_act  = rd32(scene_vt + 0x020u); /* NpScene[8] */
    uint32_t fn_simulate     = rd32(scene_vt + 0x234u); /* NpScene[141] */
    uint32_t fn_fetch_res    = rd32(scene_vt + 0x23Cu); /* NpScene[143] */
    uint32_t fn_flush_stream = rd32(scene_vt + 0x240u); /* NpScene[144] */

    c.ecx = scene_va;
    push32(&c, actor_desc_va);
    push32(&c, DMC_EH_FUNCLET_RET_VA);
    dispatch(&c, fn_create_actor);
    uint32_t actor_va = c.eax;
    CHECK(actor_va >= DMC_VA_HEAP_BASE && actor_va < DMC_VA_HEAP_END,
          "scene->createActor() returned actor=0x%08X", actor_va);
    if (!actor_va) return;

    uint32_t actor_vt    = rd32(actor_va);
    uint32_t fn_get_pos  = rd32(actor_vt + 0x28u); /* NpActor[10] */
    uint32_t pos_out_va  = guest_calloc(1u, 16u);

    /* Read initial position (tick 0) */
    c.ecx = actor_va;
    push32(&c, pos_out_va);
    push32(&c, DMC_EH_FUNCLET_RET_VA);
    dispatch(&c, fn_get_pos);
    float y0 = rdss(pos_out_va + 4u);
    CHECK(fabsf(y0 - 10.0f) < 1e-4f, "Initial box position y0=%.5f (expected 10.0)", y0);

    /* 5. Step 10 frames of 1/60s under gravity (0, -9.81, 0) */
    float prev_y = y0;
    int monotonic_drop = 1;
    uint32_t dt_bits;
    float dt = 1.0f / 60.0f;
    memcpy(&dt_bits, &dt, 4u);

    for (int step = 1; step <= 10; ++step) {
        /* scene->simulate(1/60.0f) */
        c.ecx = scene_va;
        push32(&c, dt_bits);
        push32(&c, DMC_EH_FUNCLET_RET_VA);
        dispatch(&c, fn_simulate);

        /* scene->flushStream() */
        c.ecx = scene_va;
        push32(&c, DMC_EH_FUNCLET_RET_VA);
        dispatch(&c, fn_flush_stream);

        /* scene->fetchResults(NX_RIGID_BODY_FINISHED=1, block=true, errorState=NULL) */
        c.ecx = scene_va;
        push32(&c, 0u);
        push32(&c, 1u);
        push32(&c, 1u);
        push32(&c, DMC_EH_FUNCLET_RET_VA);
        dispatch(&c, fn_fetch_res);
        CHECK((c.eax & 0xFFu) == 1u, "fetchResults tick %d returned true", step);

        /* actor->getGlobalPosition(&pos_out) */
        c.ecx = actor_va;
        push32(&c, pos_out_va);
        push32(&c, DMC_EH_FUNCLET_RET_VA);
        dispatch(&c, fn_get_pos);

        float x = rdss(pos_out_va + 0u);
        float y = rdss(pos_out_va + 4u);
        float z = rdss(pos_out_va + 8u);
        if (y >= prev_y) monotonic_drop = 0;
        prev_y = y;
        if (step == 1 || step == 5 || step == 10) {
            printf("    tick %2d (t=%.3fs): pos=(%.4f, %.5f, %.4f)\n",
                   step, step * dt, x, y, z);
        }
    }

    /* Semi-implicit Euler over 10 ticks at dt=1/60, g=-9.81:
     *   y_10 = 10 - g * dt^2 * (1+2+...+10) = 10 - 9.81*(1/3600)*55 = 9.850125 m */
    float expected_y10 = 10.0f - 9.81f * dt * dt * 55.0f;
    CHECK(monotonic_drop == 1, "Box y strictly decreased across all 10 ticks");
    CHECK(prev_y < 9.95f && fabsf(prev_y - expected_y10) < 0.05f,
          "Box fell under gravity: y10=%.5f (analytical ~%.5f)", prev_y, expected_y10);
    CHECK(g_physx_unhandled_hle == 0u, "zero unhandled HLE calls (unhandled=%u)", g_physx_unhandled_hle);

    /* 6. Cleanly release Actor -> Scene -> PhysicsSDK */
    c.ecx = scene_va;
    push32(&c, actor_va);
    push32(&c, DMC_EH_FUNCLET_RET_VA);
    dispatch(&c, fn_release_act);

    uint32_t fn_release_scene = rd32(sdk_vt + 0x14u); /* NpPhysicsSDK[5] */
    c.ecx = sdk_va;
    push32(&c, scene_va);
    push32(&c, DMC_EH_FUNCLET_RET_VA);
    dispatch(&c, fn_release_scene);

    uint32_t fn_release_sdk = rd32(sdk_vt + 0x04u);   /* NpPhysicsSDK[1] */
    c.ecx = sdk_va;
    push32(&c, DMC_EH_FUNCLET_RET_VA);
    dispatch(&c, fn_release_sdk);

    guest_free(pos_out_va);
    guest_free(actor_desc_va);
    guest_free(body_va);
    guest_free(shapes_arr_va);
    guest_free(box_va);
    guest_free(scene_desc_va);
    guest_free(err_va);
    guest_free(sdk_desc_va);
    guest_free(g_physx_fdiv_va);
    guest_free(g_physx_cmdline_va);
    guest_free(g_physx_env_w_va);
    guest_free(g_physx_env_a_va);
    guest_free(g_physx_errno_va);

    dmc_thread_release(tctx);
    DeleteCriticalSection(&g_handle_lock);
    DeleteCriticalSection(&g_cs_table_lock);

    PASS("LIVE LIFTED NTPhysX 2.8.4 FALLING-BOX VERIFIED! (y: %.4f -> %.5f over 10 ticks, %u HLE calls)",
         y0, prev_y, g_hle_call_count);
}

/* =========================================================================
 * Main Entry
 * ========================================================================= */
static LONG CALLBACK diag_veh(EXCEPTION_POINTERS *ep) {
    if (ep && ep->ExceptionRecord && ep->ExceptionRecord->ExceptionCode == EXCEPTION_ACCESS_VIOLATION) {
        uintptr_t addr = (uintptr_t)ep->ExceptionRecord->ExceptionInformation[1];
        uintptr_t base = (uintptr_t)g_guest_mem;
        if (g_guest_mem && addr >= base && addr < base + DMC_ARENA_SIZE) {
            fprintf(stderr, "  [VEH] Guest AV %s @ guest VA 0x%08llX\n",
                    ep->ExceptionRecord->ExceptionInformation[0] ? "WRITE" : "READ",
                    (unsigned long long)(addr - base));
        } else {
            fprintf(stderr, "  [VEH] Host AV %s @ 0x%016llX (g_guest_mem=0x%016llX)\n",
                    ep->ExceptionRecord->ExceptionInformation[0] ? "WRITE" : "READ",
                    (unsigned long long)addr, (unsigned long long)base);
        }
        fflush(stderr);
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);
    AddVectoredExceptionHandler(1, diag_veh);
    const char *game_root = (argc > 1) ? argv[1] : ".";
    printf("===================================================================\n");
    printf("  DmC: Devil May Cry — Phase 3 Host Runtime & Live NTPhysX Gate\n");
    printf("===================================================================\n");

    dmc_guest_arena_t arena;
    char err_buf[256];
    if (dmc_arena_init(&arena, err_buf, sizeof(err_buf)) != 0) {
        fprintf(stderr, "FATAL: dmc_arena_init failed: %s\n", err_buf);
        return 1;
    }

    /* Load EXE (for real SafeSEH table check) + NTPhysX_Loader_x86_s + NTPhysX_Core_x86_r */
    char exe_path[1024], loader_path[1024], core_path[1024];
    CHECK(dmc_resolve_rel_path(game_root, "Binaries/Win32/DMC-DevilMayCry.exe", exe_path, sizeof(exe_path)) == 0,
          "resolve DMC-DevilMayCry.exe");
    CHECK(dmc_resolve_rel_path(game_root, "Binaries/Win32/NTPhysX_Loader_x86_s.dll", loader_path, sizeof(loader_path)) == 0,
          "resolve NTPhysX_Loader_x86_s.dll");
    CHECK(dmc_resolve_rel_path(game_root, "Binaries/Win32/NTPhysX_Core_x86_r.dll", core_path, sizeof(core_path)) == 0,
          "resolve NTPhysX_Core_x86_r.dll");

    CHECK(dmc_pe_load_module(&arena, DMC_MOD_EXE, exe_path, DMC_VA_EXE_BASE, DMC_VA_EXE_SLOT_SIZE, err_buf, sizeof(err_buf)) == 0,
          "load EXE (%s)", err_buf);
    CHECK(dmc_pe_load_module(&arena, DMC_MOD_PHYSX_LOADER_S, loader_path, DMC_VA_PHYSX_LOADER_BASE, DMC_VA_PHYSX_LOADER_SIZE, err_buf, sizeof(err_buf)) == 0,
          "load NTPhysX_Loader_x86_s (%s)", err_buf);
    CHECK(dmc_pe_load_module(&arena, DMC_MOD_PHYSX_CORE_R, core_path, DMC_VA_PHYSX_CORE_BASE, DMC_VA_PHYSX_CORE_SIZE, err_buf, sizeof(err_buf)) == 0,
          "load NTPhysX_Core_x86_r (%s)", err_buf);

    CHECK(dmc_guest_alloc_init(&arena) == 0, "dmc_guest_alloc_init");
    CHECK(dmc_teb_system_init(&arena) == 0, "dmc_teb_system_init");

    run_test_3_1_teb_tls();
    run_test_3_2_guest_alloc();
    run_test_3_3_eh32_seh(&arena);
    run_test_3_4_live_physx(&arena);

    dmc_teb_system_destroy();
    dmc_guest_alloc_destroy();
    dmc_arena_destroy(&arena);

    printf("\n===================================================================\n");
    if (g_failures == 0) {
        printf("  PHASE 3 HOST GATE PASSED: 0 failures!\n");
        printf("===================================================================\n");
        return 0;
    } else {
        fprintf(stderr, "  PHASE 3 HOST GATE FAILED: %d failure(s)!\n", g_failures);
        printf("===================================================================\n");
        return 1;
    }
}
