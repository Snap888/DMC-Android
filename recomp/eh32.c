#include "eh32.h"
#include "guest_alloc.h"
#include "recomp_dispatch.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
typedef CRITICAL_SECTION dmc_eh_mutex_t;
static inline void eh_mutex_init(dmc_eh_mutex_t *m)    { InitializeCriticalSection(m); }
static inline void eh_mutex_destroy(dmc_eh_mutex_t *m) { DeleteCriticalSection(m); }
static inline void eh_mutex_lock(dmc_eh_mutex_t *m)    { EnterCriticalSection(m); }
static inline void eh_mutex_unlock(dmc_eh_mutex_t *m)  { LeaveCriticalSection(m); }
#else
#include <pthread.h>
typedef pthread_mutex_t dmc_eh_mutex_t;
static inline void eh_mutex_init(dmc_eh_mutex_t *m)    { pthread_mutex_init(m, NULL); }
static inline void eh_mutex_destroy(dmc_eh_mutex_t *m) { pthread_mutex_destroy(m); }
static inline void eh_mutex_lock(dmc_eh_mutex_t *m)    { pthread_mutex_lock(m); }
static inline void eh_mutex_unlock(dmc_eh_mutex_t *m)  { pthread_mutex_unlock(m); }
#endif

/* =========================================================================
 * MSVC EH3 / EH4 Binary ABI Constants
 * ========================================================================= */
#define EH_MAGIC_VC6        0x19930520u
#define EH_MAGIC_VC7        0x19930521u
#define EH_MAGIC_VC8        0x19930522u
#define EH_MAGIC_MASK       0x1FFFFFFFu

#define EH4_TRYLEVEL_NONE   (-2)

/* Win32 x86 CONTEXT register offsets (total sizeof(CONTEXT) == 0x2CC = 716) */
#define WIN32_CTX_SIZE      0x2CCu
#define WIN32_CTX_FLAGS     0x000u
#define WIN32_CTX_EDI       0x09Cu
#define WIN32_CTX_ESI       0x0A0u
#define WIN32_CTX_EBX       0x0A4u
#define WIN32_CTX_EDX       0x0A8u
#define WIN32_CTX_ECX       0x0ACu
#define WIN32_CTX_EAX       0x0B0u
#define WIN32_CTX_EBP       0x0B4u
#define WIN32_CTX_EIP       0x0B8u
#define WIN32_CTX_SEGCS     0x0BCu
#define WIN32_CTX_EFLAGS    0x0C0u
#define WIN32_CTX_ESP       0x0C4u
#define WIN32_CTX_SEGSS     0x0C8u

/* Win32 x86 EXCEPTION_RECORD offsets (sizeof == 80) */
#define WIN32_ER_SIZE       80u
#define WIN32_ER_CODE       0x00u
#define WIN32_ER_FLAGS      0x04u
#define WIN32_ER_RECORD     0x08u
#define WIN32_ER_ADDRESS    0x0Cu
#define WIN32_ER_NPARAMS    0x10u
#define WIN32_ER_PARAMS     0x14u

#define MAX_SAFESEH_MODULES 32u
#define MAX_CUSTOM_CXX_HANDLERS 256u

typedef struct {
    uint32_t  mod_base;
    uint32_t  mod_end;
    uint32_t *handlers;     /* sorted ascending VAs */
    uint32_t  count;
    int       has_table;
} safeseh_mod_t;

typedef struct {
    uint32_t handler_va;
    uint32_t func_info_va;
} custom_cxx_handler_t;

/* =========================================================================
 * Global TEB / TLS / SafeSEH State
 * ========================================================================= */
static struct {
    int                  initialized;
    dmc_eh_mutex_t       lock;
    dmc_thread_ctx_t     threads[DMC_MAX_THREADS];
    uint32_t             next_tid;

    /* Win32 dynamic TLS bitmap (1088 slots = 34 x uint32_t) */
    uint32_t             tls_bitmap[(DMC_TLS_MAX_SLOTS + 31u) / 32u];

    /* Optional EXE static .tls template info */
    uint32_t             static_tls_src_va;
    uint32_t             static_tls_raw_size;
    uint32_t             static_tls_zero_fill;
    uint32_t             static_tls_index_va;

    /* SafeSEH tables parsed from loaded modules */
    safeseh_mod_t        safeseh_mods[MAX_SAFESEH_MODULES];
    uint32_t             safeseh_mod_count;
    uint32_t             safeseh_total_handlers;

    /* Custom / explicit handler_va -> FuncInfo mappings */
    custom_cxx_handler_t custom_cxx[MAX_CUSTOM_CXX_HANDLERS];
    uint32_t             custom_cxx_count;
} g_eh;

static _Thread_local dmc_thread_ctx_t *g_tls_current_thread = NULL;

static int cmp_u32(const void *a, const void *b) {
    uint32_t va = *(const uint32_t *)a;
    uint32_t vb = *(const uint32_t *)b;
    return (va < vb) ? -1 : (va > vb) ? 1 : 0;
}

static int guest_va_readable(uint32_t va, uint32_t len) {
    if (!g_guest_mem) return 0;
    if (va < DMC_VA_GUARD_END) return 0;
    uint64_t end = (uint64_t)va + (uint64_t)len;
    return end <= DMC_ARENA_SIZE;
}

/* =========================================================================
 * SafeSEH Table Loader
 * ========================================================================= */
static void free_safeseh_tables_locked(void) {
    for (uint32_t i = 0; i < g_eh.safeseh_mod_count; ++i) {
        free(g_eh.safeseh_mods[i].handlers);
        g_eh.safeseh_mods[i].handlers = NULL;
    }
    g_eh.safeseh_mod_count = 0;
    g_eh.safeseh_total_handlers = 0;
}

static void parse_static_tls_from_exe(const dmc_guest_arena_t *arena) {
    g_eh.static_tls_src_va = 0;
    g_eh.static_tls_raw_size = 0;
    g_eh.static_tls_zero_fill = 0;
    g_eh.static_tls_index_va = 0;

    if (!arena || !arena->initialized || !arena->modules[DMC_MOD_EXE].loaded) return;
    uint32_t base = arena->modules[DMC_MOD_EXE].load_base;
    if (!guest_va_readable(base, 0x200u)) return;
    uint32_t pe_off = rd32(base + 0x3Cu);
    if (!guest_va_readable(base + pe_off, 0x100u)) return;
    uint32_t opt = base + pe_off + 24u;
    uint32_t num_dirs = rd32(opt + 92u);
    if (num_dirs <= 9u) return; /* IMAGE_DIRECTORY_ENTRY_TLS == 9 */
    uint32_t tls_rva = rd32(opt + 96u + 9u * 8u);
    uint32_t tls_sz  = rd32(opt + 96u + 9u * 8u + 4u);
    if (!tls_rva || tls_sz < 24u) return;

    uint32_t tls_dir = base + tls_rva;
    if (!guest_va_readable(tls_dir, 24u)) return;
    uint32_t start_va = rd32(tls_dir + 0u);
    uint32_t end_va   = rd32(tls_dir + 4u);
    uint32_t idx_va   = rd32(tls_dir + 8u);
    uint32_t zero_sz  = rd32(tls_dir + 16u);
    if (end_va >= start_va && (end_va - start_va) <= 0x8000u) {
        g_eh.static_tls_src_va    = start_va;
        g_eh.static_tls_raw_size  = end_va - start_va;
        g_eh.static_tls_zero_fill = zero_sz;
        g_eh.static_tls_index_va  = idx_va;
        /* Set _tls_index = 0 so fs:[0x2C][0] selects this thread's .tls copy */
        if (guest_va_readable(idx_va, 4u)) {
            wr32(idx_va, 0u);
        }
    }
}

int dmc_eh_load_safeseh_tables(const dmc_guest_arena_t *arena) {
    if (!g_eh.initialized || !arena || !arena->initialized) return -1;

    eh_mutex_lock(&g_eh.lock);
    free_safeseh_tables_locked();

    for (int i = 0; i < (int)DMC_MOD_COUNT; ++i) {
        const dmc_loaded_module_t *m = &arena->modules[i];
        if (!m->loaded || g_eh.safeseh_mod_count >= MAX_SAFESEH_MODULES) continue;

        safeseh_mod_t *sm = &g_eh.safeseh_mods[g_eh.safeseh_mod_count++];
        memset(sm, 0, sizeof(*sm));
        sm->mod_base = m->load_base;
        sm->mod_end  = m->load_base + m->size_of_image;

        uint32_t base = m->load_base;
        if (!guest_va_readable(base, 0x200u)) continue;
        uint32_t pe_off = rd32(base + 0x3Cu);
        if (!guest_va_readable(base + pe_off, 0x100u)) continue;
        uint32_t opt = base + pe_off + 24u;
        uint32_t num_dirs = rd32(opt + 92u);
        if (num_dirs <= 10u) continue; /* IMAGE_DIRECTORY_ENTRY_LOAD_CONFIG == 10 */

        uint32_t lc_rva = rd32(opt + 96u + 10u * 8u);
        uint32_t lc_sz  = rd32(opt + 96u + 10u * 8u + 4u);
        /* MSVC 2010 PE32 sets LoadConfig DataDirectory.Size to 0x40 even when
         * IMAGE_LOAD_CONFIG_DIRECTORY32.Size (first DWORD at lc_va) is 0x48! */
        if (!lc_rva || lc_sz == 0u) continue;

        uint32_t lc_va = base + lc_rva;
        if (!guest_va_readable(lc_va, 0x48u)) continue;
        uint32_t struct_sz = rd32(lc_va + 0u);
        if (struct_sz < 0x48u) continue;

        uint32_t seh_table_va = rd32(lc_va + 0x40u);
        uint32_t seh_count    = rd32(lc_va + 0x44u);
        if (!seh_table_va || !seh_count || seh_count > 1000000u) continue;
        if (!guest_va_readable(seh_table_va, seh_count * 4u)) continue;

        uint32_t *arr = (uint32_t *)malloc((size_t)seh_count * sizeof(uint32_t));
        if (!arr) continue;

        for (uint32_t k = 0; k < seh_count; ++k) {
            uint32_t rva = rd32(seh_table_va + k * 4u);
            arr[k] = base + rva;
        }
        qsort(arr, seh_count, sizeof(uint32_t), cmp_u32);
        sm->handlers  = arr;
        sm->count     = seh_count;
        sm->has_table = 1;
        g_eh.safeseh_total_handlers += seh_count;
    }

    parse_static_tls_from_exe(arena);
    eh_mutex_unlock(&g_eh.lock);
    return 0;
}

dmc_safeseh_result_t dmc_eh_check_safeseh(uint32_t handler_va) {
    if (handler_va >= DMC_HLE_BASE &&
        handler_va < DMC_HLE_BASE + DMC_HLE_MAX_SLOTS * DMC_HLE_STRIDE) {
        return DMC_SAFESEH_VALID_HLE;
    }
    if (!g_eh.initialized) return DMC_SAFESEH_NO_TABLE;

    eh_mutex_lock(&g_eh.lock);
    dmc_safeseh_result_t res = DMC_SAFESEH_NO_TABLE;
    for (uint32_t i = 0; i < g_eh.safeseh_mod_count; ++i) {
        const safeseh_mod_t *sm = &g_eh.safeseh_mods[i];
        if (handler_va >= sm->mod_base && handler_va < sm->mod_end) {
            if (!sm->has_table) {
                res = DMC_SAFESEH_NO_TABLE;
            } else {
                uint32_t lo = 0, hi = sm->count;
                int found = 0;
                while (lo < hi) {
                    uint32_t mid = lo + ((hi - lo) >> 1);
                    uint32_t v = sm->handlers[mid];
                    if (v == handler_va) { found = 1; break; }
                    if (v < handler_va) lo = mid + 1u;
                    else hi = mid;
                }
                res = found ? DMC_SAFESEH_VALID_TABLE : DMC_SAFESEH_REJECTED;
            }
            break;
        }
    }
    eh_mutex_unlock(&g_eh.lock);
    return res;
}

uint32_t dmc_eh_safeseh_total_handlers(void) {
    return g_eh.safeseh_total_handlers;
}

int dmc_eh_register_cxx_handler(uint32_t handler_va, uint32_t func_info_va) {
    if (!g_eh.initialized || !handler_va || !func_info_va) return -1;
    eh_mutex_lock(&g_eh.lock);
    for (uint32_t i = 0; i < g_eh.custom_cxx_count; ++i) {
        if (g_eh.custom_cxx[i].handler_va == handler_va) {
            g_eh.custom_cxx[i].func_info_va = func_info_va;
            eh_mutex_unlock(&g_eh.lock);
            return 0;
        }
    }
    if (g_eh.custom_cxx_count >= MAX_CUSTOM_CXX_HANDLERS) {
        eh_mutex_unlock(&g_eh.lock);
        return -1;
    }
    g_eh.custom_cxx[g_eh.custom_cxx_count].handler_va   = handler_va;
    g_eh.custom_cxx[g_eh.custom_cxx_count].func_info_va = func_info_va;
    g_eh.custom_cxx_count++;
    eh_mutex_unlock(&g_eh.lock);
    return 0;
}

void dmc_eh_clear_custom_handlers(void) {
    if (!g_eh.initialized) return;
    eh_mutex_lock(&g_eh.lock);
    g_eh.custom_cxx_count = 0;
    eh_mutex_unlock(&g_eh.lock);
}

/* =========================================================================
 * TEB / Thread / TLS System
 * ========================================================================= */
static void init_peb_in_guest(void) {
    /* Commit main TEB + PEB 64 KB block at 0x14000000..0x1400FFFF */
    if (dmc_arena_commit_range(DMC_MAIN_TEB_VA, 0x10000u) != 0) return;
    memset(guest_ptr(DMC_VA_PEB), 0, 0x1000u);

    /* Minimal Win32 PEB fields read by CRT / UE3 */
    wr8 (DMC_VA_PEB + 0x02u, 0u);                /* BeingDebugged = FALSE */
    wr32(DMC_VA_PEB + 0x08u, DMC_VA_EXE_BASE);   /* ImageBaseAddress */
    wr32(DMC_VA_PEB + 0x18u, DMC_VA_HEAP_BASE);  /* ProcessHeap */
    wr32(DMC_VA_PEB + 0x64u, 4u);                /* NumberOfProcessors = 4 */
    wr32(DMC_VA_PEB + 0xA4u, 6u);                /* OSMajorVersion = 6 (Win7) */
    wr32(DMC_VA_PEB + 0xA8u, 1u);                /* OSMinorVersion = 1 */
    wr16(DMC_VA_PEB + 0xACu, 7601u);             /* OSBuildNumber = 7601 */
    wr32(DMC_VA_PEB + 0xB0u, 2u);                /* OSPlatformId = VER_PLATFORM_WIN32_NT */
}

int dmc_teb_system_init(const dmc_guest_arena_t *arena) {
    if (!arena || !arena->initialized || !arena->base) return -1;
    if (g_eh.initialized) {
        dmc_teb_system_destroy();
    }
    memset(&g_eh, 0, sizeof(g_eh));
    eh_mutex_init(&g_eh.lock);
    g_eh.initialized = 1;
    g_eh.next_tid = 0x1004u;

    /* Ensure g_guest_mem is set even if guest_alloc wasn't called yet */
    if (!g_guest_mem) {
        g_guest_mem = arena->base;
    }

    init_peb_in_guest();
    dmc_eh_load_safeseh_tables(arena);
    return 0;
}

void dmc_teb_system_destroy(void) {
    if (!g_eh.initialized) return;
    eh_mutex_lock(&g_eh.lock);
    free_safeseh_tables_locked();
    g_eh.custom_cxx_count = 0;
    eh_mutex_unlock(&g_eh.lock);
    eh_mutex_destroy(&g_eh.lock);
    g_tls_current_thread = NULL;
    memset(&g_eh, 0, sizeof(g_eh));
}

static void populate_guest_teb(const dmc_thread_ctx_t *t) {
    uint32_t teb = t->teb_va;
    /* Clear TEB + static TLS pointer table + expansion slots (but preserve PEB at 0x14004000!) */
    memset(guest_ptr(teb), 0, 0x3000u);
    memset(guest_ptr(teb + DMC_TEB_OFF_STATIC_TLS_DATA), 0, 0x8000u);

    wr32(teb + DMC_TEB_OFF_SEH_HEAD,       DMC_SEH_CHAIN_END);
    wr32(teb + DMC_TEB_OFF_STACK_BASE,     t->stack_top);
    wr32(teb + DMC_TEB_OFF_STACK_LIMIT,    t->stack_bottom);
    wr32(teb + DMC_TEB_OFF_SELF,           teb);
    wr32(teb + DMC_TEB_OFF_PID,            0x1000u);
    wr32(teb + DMC_TEB_OFF_TID,            t->tid);
    wr32(teb + DMC_TEB_OFF_STATIC_TLS_PTR, teb + DMC_TEB_OFF_STATIC_TLS_ARR);
    wr32(teb + DMC_TEB_OFF_PEB,            DMC_VA_PEB);
    wr32(teb + DMC_TEB_OFF_LAST_ERROR,     0u);
    wr32(teb + DMC_TEB_OFF_TLS_EXPANSION,  teb + DMC_TEB_OFF_TLS_EXP_BUF);

    /* Wire static TLS slot 0 -> per-thread copy of .tls template */
    uint32_t tls_data_va = teb + DMC_TEB_OFF_STATIC_TLS_DATA;
    wr32(teb + DMC_TEB_OFF_STATIC_TLS_ARR + 0u, tls_data_va);
    if (g_eh.static_tls_src_va && g_eh.static_tls_raw_size > 0 &&
        g_eh.static_tls_raw_size <= 0x8000u &&
        guest_va_readable(g_eh.static_tls_src_va, g_eh.static_tls_raw_size)) {
        memcpy(guest_ptr(tls_data_va),
               guest_ptr(g_eh.static_tls_src_va),
               g_eh.static_tls_raw_size);
    }
}

dmc_thread_ctx_t *dmc_thread_acquire(int is_main) {
    if (!g_eh.initialized) return NULL;
    eh_mutex_lock(&g_eh.lock);

    uint32_t slot = DMC_MAX_THREADS;
    if (is_main) {
        if (!g_eh.threads[0].in_use) {
            slot = 0u;
        }
    } else {
        for (uint32_t i = 1u; i < DMC_MAX_THREADS; ++i) {
            if (!g_eh.threads[i].in_use) {
                slot = i;
                break;
            }
        }
    }

    if (slot >= DMC_MAX_THREADS) {
        eh_mutex_unlock(&g_eh.lock);
        return NULL;
    }

    dmc_thread_ctx_t *t = &g_eh.threads[slot];
    memset(t, 0, sizeof(*t));
    t->in_use     = 1;
    t->slot_index = slot;
    t->tid        = g_eh.next_tid;
    g_eh.next_tid += 4u;

    if (slot == 0u) {
        t->teb_va       = DMC_MAIN_TEB_VA;
        t->stack_bottom = DMC_MAIN_STACK_BOTTOM;
        t->stack_top    = DMC_MAIN_STACK_TOP;
    } else {
        uint32_t sbase  = DMC_WORKER_SLOTS_BASE + (slot - 1u) * DMC_WORKER_SLOT_STRIDE;
        t->teb_va       = sbase;
        t->stack_bottom = sbase + DMC_WORKER_TEB_RESERVE;
        t->stack_top    = t->stack_bottom + DMC_WORKER_STACK_SIZE;
    }

    /* Commit TEB/TLS block and guest stack */
    if (dmc_arena_commit_range(t->teb_va, DMC_WORKER_TEB_RESERVE) != 0 ||
        dmc_arena_commit_range(t->stack_bottom, t->stack_top - t->stack_bottom) != 0) {
        t->in_use = 0;
        eh_mutex_unlock(&g_eh.lock);
        return NULL;
    }

    populate_guest_teb(t);
    eh_mutex_unlock(&g_eh.lock);
    return t;
}

void dmc_thread_release(dmc_thread_ctx_t *tctx) {
    if (!g_eh.initialized || !tctx) return;
    if (g_tls_current_thread == tctx) {
        g_tls_current_thread = NULL;
    }
    eh_mutex_lock(&g_eh.lock);
    tctx->in_use = 0;
    tctx->cpu = NULL;
    tctx->eh_frame_top = NULL;
    tctx->has_exit_jb = 0;
    eh_mutex_unlock(&g_eh.lock);
}

void dmc_thread_exit_current(uint32_t exit_code) {
    dmc_thread_ctx_t *tctx = g_tls_current_thread;
    if (tctx && tctx->has_exit_jb) {
        tctx->exit_code = exit_code;
        tctx->has_exit_jb = 0;
        tctx->eh_frame_top = NULL;
        longjmp(tctx->exit_jb, 1);
    }
}

void dmc_thread_bind(dmc_thread_ctx_t *tctx, CPU *c) {
    g_tls_current_thread = tctx;
    if (!tctx || !c) return;
    memset(c, 0, sizeof(*c));
    c->esp     = tctx->stack_top - 16u;
    c->ebp     = c->esp;
    c->fs_base = tctx->teb_va;
    c->fpu_cw  = 0x027Fu;
    c->mxcsr   = 0x1F80u;
    tctx->cpu  = c;
}

dmc_thread_ctx_t *dmc_thread_current(void) {
    return g_tls_current_thread;
}

uint32_t dmc_tls_alloc(void) {
    if (!g_eh.initialized) return DMC_TLS_OUT_OF_INDEXES;
    eh_mutex_lock(&g_eh.lock);
    for (uint32_t i = 0; i < DMC_TLS_MAX_SLOTS; ++i) {
        uint32_t w = i >> 5;
        uint32_t b = 1u << (i & 31u);
        if ((g_eh.tls_bitmap[w] & b) == 0u) {
            g_eh.tls_bitmap[w] |= b;
            /* Zero slot across all active threads per Win32 TlsAlloc spec */
            for (uint32_t t = 0; t < DMC_MAX_THREADS; ++t) {
                if (!g_eh.threads[t].in_use) continue;
                uint32_t teb = g_eh.threads[t].teb_va;
                if (i < DMC_TLS_PRIMARY_SLOTS) {
                    wr32(teb + DMC_TEB_OFF_TLS_SLOTS + i * 4u, 0u);
                } else {
                    wr32(teb + DMC_TEB_OFF_TLS_EXP_BUF + (i - DMC_TLS_PRIMARY_SLOTS) * 4u, 0u);
                }
            }
            eh_mutex_unlock(&g_eh.lock);
            return i;
        }
    }
    eh_mutex_unlock(&g_eh.lock);
    return DMC_TLS_OUT_OF_INDEXES;
}

int dmc_tls_free(uint32_t idx) {
    if (!g_eh.initialized || idx >= DMC_TLS_MAX_SLOTS) return 0;
    eh_mutex_lock(&g_eh.lock);
    uint32_t w = idx >> 5;
    uint32_t b = 1u << (idx & 31u);
    int was_set = (g_eh.tls_bitmap[w] & b) != 0u;
    g_eh.tls_bitmap[w] &= ~b;
    eh_mutex_unlock(&g_eh.lock);
    return was_set ? 1 : 0;
}

uint32_t dmc_tls_get(CPU *c, uint32_t idx) {
    if (!c || !c->fs_base || idx >= DMC_TLS_MAX_SLOTS) return 0u;
    if (idx < DMC_TLS_PRIMARY_SLOTS) {
        return FS_RD32(c, DMC_TEB_OFF_TLS_SLOTS + idx * 4u);
    }
    uint32_t exp_va = FS_RD32(c, DMC_TEB_OFF_TLS_EXPANSION);
    if (!exp_va) return 0u;
    return rd32(exp_va + (idx - DMC_TLS_PRIMARY_SLOTS) * 4u);
}

int dmc_tls_set(CPU *c, uint32_t idx, uint32_t val) {
    if (!c || !c->fs_base || idx >= DMC_TLS_MAX_SLOTS) return 0;
    if (idx < DMC_TLS_PRIMARY_SLOTS) {
        FS_WR32(c, DMC_TEB_OFF_TLS_SLOTS + idx * 4u, val);
        return 1;
    }
    uint32_t exp_va = FS_RD32(c, DMC_TEB_OFF_TLS_EXPANSION);
    if (!exp_va) return 0;
    wr32(exp_va + (idx - DMC_TLS_PRIMARY_SLOTS) * 4u, val);
    return 1;
}

uint32_t dmc_teb_get_last_error(const CPU *c) {
    if (!c || !c->fs_base) return 0u;
    return FS_RD32(c, DMC_TEB_OFF_LAST_ERROR);
}

void dmc_teb_set_last_error(CPU *c, uint32_t err) {
    if (!c || !c->fs_base) return;
    FS_WR32(c, DMC_TEB_OFF_LAST_ERROR, err);
}

/* =========================================================================
 * EH Checkpoint Frames
 * ========================================================================= */
void dmc_eh_push_frame(dmc_thread_ctx_t *tctx,
                       dmc_eh_frame_t *frame,
                       uint32_t reg_node_va,
                       uint32_t frame_ebp) {
    if (!tctx || !frame) return;
    frame->reg_node_va   = reg_node_va;
    frame->frame_ebp     = frame_ebp;
    frame->resume_va     = 0u;
    frame->caught_code   = 0u;
    frame->exc_obj_va    = 0u;
    frame->throw_info_va = 0u;
    frame->prev          = tctx->eh_frame_top;
    tctx->eh_frame_top   = frame;
}

void dmc_eh_pop_frame(dmc_thread_ctx_t *tctx, dmc_eh_frame_t *frame) {
    if (!tctx || !frame) return;
    for (dmc_eh_frame_t *p = tctx->eh_frame_top; p; p = p->prev) {
        if (p == frame) {
            tctx->eh_frame_top = frame->prev;
            return;
        }
    }
}

static dmc_eh_frame_t *find_checkpoint_frame(dmc_thread_ctx_t *tctx,
                                             uint32_t reg_node_va,
                                             uint32_t frame_ebp) {
    if (!tctx) return NULL;
    /* Exact match on reg_node_va or frame_ebp first */
    for (dmc_eh_frame_t *f = tctx->eh_frame_top; f; f = f->prev) {
        if ((reg_node_va && f->reg_node_va == reg_node_va) ||
            (frame_ebp && f->frame_ebp == frame_ebp)) {
            return f;
        }
    }
    /* Fallback: wildcard barrier (reg_node_va == 0 && frame_ebp == 0) */
    for (dmc_eh_frame_t *f = tctx->eh_frame_top; f; f = f->prev) {
        if (f->reg_node_va == 0u && f->frame_ebp == 0u) {
            return f;
        }
    }
    return NULL;
}

/* =========================================================================
 * MSVC FuncInfo Discovery & Funclet Execution
 * ========================================================================= */
static int is_valid_funcinfo_magic(uint32_t magic) {
    uint32_t m = magic & EH_MAGIC_MASK;
    return (m == EH_MAGIC_VC6 || m == EH_MAGIC_VC7 || m == EH_MAGIC_VC8);
}

static uint32_t resolve_cxx_funcinfo(uint32_t handler_va) {
    if (!handler_va) return 0u;

    /* Check custom explicit registry first */
    if (g_eh.initialized && g_eh.custom_cxx_count > 0u) {
        eh_mutex_lock(&g_eh.lock);
        for (uint32_t i = 0; i < g_eh.custom_cxx_count; ++i) {
            if (g_eh.custom_cxx[i].handler_va == handler_va) {
                uint32_t fi = g_eh.custom_cxx[i].func_info_va;
                eh_mutex_unlock(&g_eh.lock);
                if (guest_va_readable(fi, 20u) && is_valid_funcinfo_magic(rd32(fi))) {
                    return fi;
                }
                return 0u;
            }
        }
        eh_mutex_unlock(&g_eh.lock);
    }

    /* Inspect MSVC x86 EH3/GS handler stub bytes in guest memory:
     *   [optional /GS security cookie check]
     *   B8 <imm32 FuncInfoVA>       ; mov eax, FuncInfo
     *   E9 <rel32> | FF 25 <imm32>  ; jmp __CxxFrameHandler3 */
    if (!guest_va_readable(handler_va, 48u)) return 0u;
    const uint8_t *h = (const uint8_t *)guest_ptr(handler_va);
    for (int k = 0; k < 40; ++k) {
        if (h[k] != 0xB8u) continue;
        int is_jmp = (h[k + 5] == 0xE9u) || (h[k + 5] == 0xFFu && h[k + 6] == 0x25u);
        if (!is_jmp) continue;
        uint32_t fi = 0u;
        memcpy(&fi, h + k + 1, 4u);
        if (guest_va_readable(fi, 20u) && is_valid_funcinfo_magic(rd32(fi))) {
            return fi;
        }
    }
    return 0u;
}

/* Execute a guest funclet (destructor, catch handler, SEH filter/finally) with
 * ebp = frame_ebp, preserving callee-saved registers and restoring stack. */
static uint32_t call_guest_funclet(CPU *c, uint32_t funclet_va, uint32_t frame_ebp) {
    uint32_t save_esp = c->esp;
    uint32_t save_ebp = c->ebp;
    uint32_t save_ebx = c->ebx;
    uint32_t save_esi = c->esi;
    uint32_t save_edi = c->edi;

    c->ebp = frame_ebp;
    push32(c, DMC_EH_FUNCLET_RET_VA);
    dispatch(c, funclet_va);
    uint32_t ret_eax = c->eax;

    c->esp = save_esp;
    c->ebp = save_ebp;
    c->ebx = save_ebx;
    c->esi = save_esi;
    c->edi = save_edi;
    return ret_eax;
}

/* Call a 4-argument cdecl Win32 SEH handler:
 * EXCEPTION_DISPOSITION __cdecl handler(ER*, Reg*, CONTEXT*, DispCtx*) */
static uint32_t call_guest_seh_handler(CPU *c,
                                       uint32_t handler_va,
                                       uint32_t er_va,
                                       uint32_t reg_va,
                                       uint32_t ctx_va,
                                       uint32_t disp_ctx_va) {
    uint32_t save_esp = c->esp;
    uint32_t save_ebp = c->ebp;
    uint32_t save_ebx = c->ebx;
    uint32_t save_esi = c->esi;
    uint32_t save_edi = c->edi;

    push32(c, disp_ctx_va);
    push32(c, ctx_va);
    push32(c, reg_va);
    push32(c, er_va);
    push32(c, DMC_EH_FUNCLET_RET_VA);
    dispatch(c, handler_va);
    uint32_t disp = c->eax;

    c->esp = save_esp;
    c->ebp = save_ebp;
    c->ebx = save_ebx;
    c->esi = save_esi;
    c->edi = save_edi;
    return disp;
}

/* =========================================================================
 * Win32 CONTEXT <-> CPU Conversion
 * ========================================================================= */
static void cpu_to_win32_context(const CPU *c, uint32_t ctx_va) {
    memset(guest_ptr(ctx_va), 0, WIN32_CTX_SIZE);
    wr32(ctx_va + WIN32_CTX_FLAGS,  0x00010007u); /* CONTEXT_FULL */
    wr32(ctx_va + WIN32_CTX_EDI,    c->edi);
    wr32(ctx_va + WIN32_CTX_ESI,    c->esi);
    wr32(ctx_va + WIN32_CTX_EBX,    c->ebx);
    wr32(ctx_va + WIN32_CTX_EDX,    c->edx);
    wr32(ctx_va + WIN32_CTX_ECX,    c->ecx);
    wr32(ctx_va + WIN32_CTX_EAX,    c->eax);
    wr32(ctx_va + WIN32_CTX_EBP,    c->ebp);
    wr32(ctx_va + WIN32_CTX_EIP,    c->eip);
    wr32(ctx_va + WIN32_CTX_SEGCS,  0x23u);
    wr32(ctx_va + WIN32_CTX_EFLAGS, eflags_pack((CPU *)c));
    wr32(ctx_va + WIN32_CTX_ESP,    c->esp);
    wr32(ctx_va + WIN32_CTX_SEGSS,  0x2Bu);
}

static void win32_context_to_cpu(CPU *c, uint32_t ctx_va) {
    c->edi = rd32(ctx_va + WIN32_CTX_EDI);
    c->esi = rd32(ctx_va + WIN32_CTX_ESI);
    c->ebx = rd32(ctx_va + WIN32_CTX_EBX);
    c->edx = rd32(ctx_va + WIN32_CTX_EDX);
    c->ecx = rd32(ctx_va + WIN32_CTX_ECX);
    c->eax = rd32(ctx_va + WIN32_CTX_EAX);
    c->ebp = rd32(ctx_va + WIN32_CTX_EBP);
    c->eip = rd32(ctx_va + WIN32_CTX_EIP);
    c->esp = rd32(ctx_va + WIN32_CTX_ESP);
    eflags_unpack(c, rd32(ctx_va + WIN32_CTX_EFLAGS));
}

/* =========================================================================
 * MSVC 2010 __CxxFrameHandler3 Unwinding & Throw Dispatch
 * ========================================================================= */
void dmc_eh_unwind_cxx_frame(CPU *c,
                             uint32_t reg_node_va,
                             uint32_t func_info_va,
                             int32_t stop_state) {
    if (!c || !guest_va_readable(reg_node_va, 12u) || !guest_va_readable(func_info_va, 20u)) {
        return;
    }
    int32_t  state     = (int32_t)rd32(reg_node_va + 8u);
    int32_t  max_state = (int32_t)rd32(func_info_va + 4u);
    uint32_t map_va    = rd32(func_info_va + 8u);
    uint32_t frame_ebp = reg_node_va + 12u;

    int guard = 0;
    while (state != stop_state && state >= 0 && state < max_state && guard < 1024) {
        guard++;
        uint32_t entry_va = map_va + (uint32_t)state * 8u;
        if (!guest_va_readable(entry_va, 8u)) break;
        int32_t  next_state = (int32_t)rd32(entry_va + 0u);
        uint32_t action_va  = rd32(entry_va + 4u);

        /* Update guest state BEFORE invoking destructor (MSVC re-entrancy rule) */
        wr32(reg_node_va + 8u, (uint32_t)next_state);
        if (action_va != 0u) {
            call_guest_funclet(c, action_va, frame_ebp);
        }
        state = next_state;
    }
}

static uint32_t match_catchable_type(uint32_t throw_info_va, uint32_t catch_td_va) {
    if (!guest_va_readable(throw_info_va, 16u) || !guest_va_readable(catch_td_va, 12u)) {
        return 0u;
    }
    uint32_t cta_va = rd32(throw_info_va + 12u);
    if (!guest_va_readable(cta_va, 4u)) return 0u;

    uint32_t count = rd32(cta_va);
    if (count > 128u) count = 128u;
    const char *catch_name = (const char *)guest_ptr(catch_td_va + 8u);

    for (uint32_t i = 0; i < count; ++i) {
        uint32_t ct_va = rd32(cta_va + 4u + i * 4u);
        if (!guest_va_readable(ct_va, 28u)) continue;
        uint32_t ct_td_va = rd32(ct_va + 4u);
        if (!guest_va_readable(ct_td_va, 12u)) continue;
        if (ct_td_va == catch_td_va) {
            return ct_va;
        }
        const char *ct_name = (const char *)guest_ptr(ct_td_va + 8u);
        if (strcmp(ct_name, catch_name) == 0) {
            return ct_va;
        }
    }
    return 0u;
}

static void bind_catch_object(CPU *c,
                              uint32_t handler_entry_va,
                              uint32_t ct_va,
                              uint32_t exc_obj_va,
                              uint32_t frame_ebp) {
    uint32_t adj   = rd32(handler_entry_va + 0u);
    uint32_t ptype = rd32(handler_entry_va + 4u);
    int32_t  disp  = (int32_t)rd32(handler_entry_va + 8u);
    if (!ptype || disp == 0 || !ct_va) return; /* catch(...) or unnamed catch */

    uint32_t dst_va   = (uint32_t)((int32_t)frame_ebp + disp);
    uint32_t ct_props = rd32(ct_va + 0u);
    int32_t  mdisp    = (int32_t)rd32(ct_va + 8u);
    uint32_t size     = rd32(ct_va + 20u);
    uint32_t copy_fn  = rd32(ct_va + 24u);
    uint32_t src_va   = (uint32_t)((int32_t)exc_obj_va + mdisp);

    if (adj & 0x08u) {
        /* Catch by reference (`catch (const T& e)`): store 32-bit guest VA */
        wr32(dst_va, src_va);
    } else if ((ct_props & 0x01u) || copy_fn == 0u) {
        /* Simple type or bitwise-copyable object */
        if (size > 0u && guest_va_readable(dst_va, size) && guest_va_readable(src_va, size)) {
            memcpy(guest_ptr(dst_va), guest_ptr(src_va), size);
        }
    } else {
        /* Invoke MSVC __thiscall copy constructor: ecx = dst_va, arg0 = src_va */
        uint32_t save_ecx = c->ecx;
        uint32_t save_esp = c->esp;
        uint32_t save_ebp = c->ebp;
        c->ecx = dst_va;
        if (ct_props & 0x04u) {
            /* Has virtual base: extra int flag = 1 */
            push32(c, 1u);
        }
        push32(c, src_va);
        push32(c, DMC_EH_FUNCLET_RET_VA);
        dispatch(c, copy_fn);
        c->ecx = save_ecx;
        c->esp = save_esp;
        c->ebp = save_ebp;
    }
}

static void destroy_thrown_object(CPU *c, uint32_t exc_obj_va, uint32_t throw_info_va) {
    if (!exc_obj_va || !guest_va_readable(throw_info_va, 16u)) return;
    uint32_t dtor_va = rd32(throw_info_va + 4u); /* ThrowInfo::pmfnUnwind */
    if (!dtor_va) return;
    uint32_t save_ecx = c->ecx;
    uint32_t save_esp = c->esp;
    uint32_t save_ebp = c->ebp;
    c->ecx = exc_obj_va;
    push32(c, DMC_EH_FUNCLET_RET_VA);
    dispatch(c, dtor_va);
    c->ecx = save_ecx;
    c->esp = save_esp;
    c->ebp = save_ebp;
}

static void unwind_chain_to(CPU *c, uint32_t target_reg, uint32_t er_va) {
    uint32_t node = FS_RD32(c, DMC_TEB_OFF_SEH_HEAD);
    int guard = 0;
    while (node && node != DMC_SEH_CHAIN_END && node != target_reg && guard < 256) {
        guard++;
        if (!guest_va_readable(node, 8u)) break;
        uint32_t next_node  = rd32(node + 0u);
        uint32_t handler_va = rd32(node + 4u);

        uint32_t fi = resolve_cxx_funcinfo(handler_va);
        if (fi) {
            dmc_eh_unwind_cxx_frame(c, node, fi, -1);
        } else if (handler_va != 0u) {
            /* Non-C++ SEH frame: deliver EXCEPTION_UNWINDING so __finally runs */
            uint32_t tmp_er = er_va;
            uint32_t save_esp = c->esp;
            if (!tmp_er) {
                c->esp = (c->esp - WIN32_ER_SIZE - WIN32_CTX_SIZE - 16u) & ~15u;
                tmp_er = c->esp;
                memset(guest_ptr(tmp_er), 0, WIN32_ER_SIZE);
                wr32(tmp_er + WIN32_ER_CODE,  DMC_EXC_MSVC_CXX);
                wr32(tmp_er + WIN32_ER_FLAGS, DMC_EH_FLAG_UNWINDING);
            } else {
                wr32(tmp_er + WIN32_ER_FLAGS,
                     rd32(tmp_er + WIN32_ER_FLAGS) | DMC_EH_FLAG_UNWINDING);
            }
            uint32_t tmp_ctx = (c->esp - WIN32_CTX_SIZE - 16u) & ~15u;
            c->esp = tmp_ctx;
            cpu_to_win32_context(c, tmp_ctx);
            uint32_t disp_ctx = tmp_ctx - 16u;
            c->esp = disp_ctx;
            wr32(disp_ctx, 0u);
            call_guest_seh_handler(c, handler_va, tmp_er, node, tmp_ctx, disp_ctx);
            c->esp = save_esp;
        }

        /* Unlink unwound registration node */
        FS_WR32(c, DMC_TEB_OFF_SEH_HEAD, next_node);
        node = next_node;
    }
    if (target_reg) {
        FS_WR32(c, DMC_TEB_OFF_SEH_HEAD, target_reg);
    }
}

void dmc_eh_cxx_throw(CPU *c, uint32_t exc_obj_va, uint32_t throw_info_va) {
    if (!c) return;
    dmc_thread_ctx_t *tctx = dmc_thread_current();
    if (tctx) tctx->cxx_throw_count++;

    int is_rethrow = (exc_obj_va == 0u && throw_info_va == 0u);
    if (is_rethrow) {
        if (tctx && tctx->exc_depth > 0u) {
            exc_obj_va    = tctx->exc_stack[tctx->exc_depth - 1u].exc_obj_va;
            throw_info_va = tctx->exc_stack[tctx->exc_depth - 1u].throw_info_va;
            tctx->rethrow_pending = 1;
        }
    }

    if (!throw_info_va || !guest_va_readable(throw_info_va, 16u)) {
        if (tctx) tctx->unhandled_count++;
        c->halt_reason = 5u;
        return;
    }

    uint32_t head = FS_RD32(c, DMC_TEB_OFF_SEH_HEAD);
    int chain_guard = 0;

    for (uint32_t reg = head;
         reg && reg != DMC_SEH_CHAIN_END && chain_guard < 256;
         reg = rd32(reg), ++chain_guard) {
        if (!guest_va_readable(reg, 12u)) break;
        uint32_t handler_va = rd32(reg + 4u);
        uint32_t fi = resolve_cxx_funcinfo(handler_va);
        if (!fi) continue;

        int32_t  cur_state = (int32_t)rd32(reg + 8u);
        uint32_t n_tries   = rd32(fi + 12u);
        uint32_t p_tries   = rd32(fi + 16u);
        if (!n_tries || !guest_va_readable(p_tries, n_tries * 20u)) continue;

        for (uint32_t t = 0; t < n_tries; ++t) {
            uint32_t tb = p_tries + t * 20u;
            int32_t  try_low    = (int32_t)rd32(tb + 0u);
            int32_t  try_high   = (int32_t)rd32(tb + 4u);
            int32_t  catch_high = (int32_t)rd32(tb + 8u);
            int32_t  n_catches  = (int32_t)rd32(tb + 12u);
            uint32_t p_handlers = rd32(tb + 16u);
            if (cur_state < try_low || cur_state > try_high) continue;
            if (n_catches <= 0 || !guest_va_readable(p_handlers, (uint32_t)n_catches * 16u)) continue;

            for (int32_t h_idx = 0; h_idx < n_catches; ++h_idx) {
                uint32_t h_va  = p_handlers + (uint32_t)h_idx * 16u;
                uint32_t ptype = rd32(h_va + 4u);
                uint32_t ct_va = ptype ? match_catchable_type(throw_info_va, ptype) : 0u;
                if (ptype && !ct_va) continue;

                /* === MATCH FOUND === */
                uint32_t catch_funclet_va = rd32(h_va + 12u);
                uint32_t frame_ebp        = reg + 12u;

                /* Step 1: Unwind all inner frames above `reg` */
                unwind_chain_to(c, reg, 0u);

                /* Step 2: Unwind target catching frame's locals down to `try_low` */
                dmc_eh_unwind_cxx_frame(c, reg, fi, try_low);

                /* Step 3: Enter catch state & bind catch variable */
                FS_WR32(c, DMC_TEB_OFF_SEH_HEAD, reg);
                wr32(reg + 8u, (uint32_t)(catch_high + 1));
                bind_catch_object(c, h_va, ct_va, exc_obj_va, frame_ebp);

                /* Push active exception onto thread stack (for nested `throw;`) */
                int pushed_exc = 0;
                if (tctx && tctx->exc_depth < DMC_EH_MAX_EXC_STACK) {
                    tctx->exc_stack[tctx->exc_depth].exc_obj_va    = exc_obj_va;
                    tctx->exc_stack[tctx->exc_depth].throw_info_va = throw_info_va;
                    tctx->exc_depth++;
                    tctx->rethrow_pending = 0;
                    pushed_exc = 1;
                }

                /* Step 4: Execute catch funclet (returns continuation VA in EAX) */
                uint32_t resume_va = 0u;
                if (catch_funclet_va != 0u) {
                    resume_va = call_guest_funclet(c, catch_funclet_va, frame_ebp);
                }

                int was_rethrown = 0;
                if (pushed_exc && tctx && tctx->exc_depth > 0u) {
                    was_rethrown = tctx->rethrow_pending;
                    tctx->exc_depth--;
                }

                /* Step 5: Destroy thrown object unless it was rethrown */
                if (!was_rethrown && !is_rethrow) {
                    destroy_thrown_object(c, exc_obj_va, throw_info_va);
                }

                /* Step 6: Restore frame EBP/ESP ([ebp-0x10]) & resume via checkpoint */
                c->ebp = frame_ebp;
                if (guest_va_readable(frame_ebp - 0x10u, 4u)) {
                    uint32_t saved_esp = rd32(frame_ebp - 0x10u);
                    if (saved_esp >= DMC_VA_STACK_TEB_BASE &&
                        saved_esp < DMC_VA_STACK_TEB_BASE + DMC_VA_STACK_TEB_SIZE) {
                        c->esp = saved_esp;
                    }
                }
                c->eip = resume_va;
                c->eax = resume_va;

                dmc_eh_frame_t *chk = find_checkpoint_frame(tctx, reg, frame_ebp);
                if (chk) {
                    tctx->eh_frame_top = chk;
                    chk->resume_va     = resume_va;
                    chk->caught_code   = DMC_EXC_MSVC_CXX;
                    chk->exc_obj_va    = exc_obj_va;
                    chk->throw_info_va = throw_info_va;
                    longjmp(chk->jb, 1);
                }

                /* No checkpoint frame registered: if continuation is directly lifted, run it */
                if (resume_va && dmc_lookup_lifted(resume_va)) {
                    dispatch_jmp(c, resume_va);
                }
                return;
            }
        }
    }

    /* No matching C++ catch frame found */
    if (tctx) tctx->unhandled_count++;
    dmc_eh_frame_t *barrier = find_checkpoint_frame(tctx, 0u, 0u);
    if (barrier) {
        tctx->eh_frame_top     = barrier;
        barrier->resume_va     = 0u;
        barrier->caught_code   = DMC_EXC_MSVC_CXX;
        barrier->exc_obj_va    = exc_obj_va;
        barrier->throw_info_va = throw_info_va;
        longjmp(barrier->jb, 2);
    }
    c->halt_reason = 5u;
}

/* =========================================================================
 * Win32 SEH: RaiseException, RtlUnwind, _except_handler4_common, _local_unwind
 * ========================================================================= */
void dmc_eh_rtl_unwind(CPU *c,
                       uint32_t target_frame,
                       uint32_t target_ip,
                       uint32_t er_va,
                       uint32_t ret_val) {
    (void)target_ip;
    if (!c) return;
    unwind_chain_to(c, target_frame ? target_frame : DMC_SEH_CHAIN_END, er_va);
    c->eax = ret_val;
}

void dmc_eh_local_unwind4(CPU *c,
                          uint32_t cookie_ptr_va,
                          uint32_t reg_va,
                          int32_t stop_level) {
    if (!c || !guest_va_readable(reg_va, 16u)) return;
    uint32_t cookie    = (cookie_ptr_va && guest_va_readable(cookie_ptr_va, 4u))
                         ? rd32(cookie_ptr_va) : 0u;
    uint32_t scope_va  = rd32(reg_va + 8u) ^ cookie;
    int32_t  try_level = (int32_t)rd32(reg_va + 12u);
    uint32_t frame_ebp = reg_va + 16u;

    if (!guest_va_readable(scope_va, 16u)) return;
    uint32_t entries_va = scope_va + 16u;

    int guard = 0;
    while (try_level != EH4_TRYLEVEL_NONE && try_level != stop_level && try_level >= 0 && guard < 256) {
        guard++;
        uint32_t ent_va = entries_va + (uint32_t)try_level * 12u;
        if (!guest_va_readable(ent_va, 12u)) break;
        int32_t  enclosing  = (int32_t)rd32(ent_va + 0u);
        uint32_t filter_va  = rd32(ent_va + 4u);
        uint32_t handler_va = rd32(ent_va + 8u);

        wr32(reg_va + 12u, (uint32_t)enclosing);
        if (filter_va == 0u && handler_va != 0u) {
            /* __finally handler: MSVC passes abnormal_termination = 1 */
            c->eax = 1u;
            call_guest_funclet(c, handler_va, frame_ebp);
        }
        try_level = enclosing;
    }
}

void dmc_eh_local_unwind2(CPU *c, uint32_t reg_va, int32_t stop_level) {
    if (!c || !guest_va_readable(reg_va, 16u)) return;
    uint32_t scope_va  = rd32(reg_va + 8u);
    int32_t  try_level = (int32_t)rd32(reg_va + 12u);
    uint32_t frame_ebp = reg_va + 16u;

    int guard = 0;
    while (try_level != -1 && try_level != stop_level && try_level >= 0 && guard < 256) {
        guard++;
        uint32_t ent_va = scope_va + (uint32_t)try_level * 12u;
        if (!guest_va_readable(ent_va, 12u)) break;
        int32_t  enclosing  = (int32_t)rd32(ent_va + 0u);
        uint32_t filter_va  = rd32(ent_va + 4u);
        uint32_t handler_va = rd32(ent_va + 8u);

        wr32(reg_va + 12u, (uint32_t)enclosing);
        if (filter_va == 0u && handler_va != 0u) {
            call_guest_funclet(c, handler_va, frame_ebp);
        }
        try_level = enclosing;
    }
}

uint32_t dmc_eh_except_handler4_common(CPU *c,
                                       uint32_t cookie_ptr_va,
                                       uint32_t cookie_check_va,
                                       uint32_t er_va,
                                       uint32_t reg_va,
                                       uint32_t ctx_va,
                                       uint32_t disp_ctx_va) {
    (void)cookie_check_va;
    (void)disp_ctx_va;
    if (!c || !guest_va_readable(er_va, WIN32_ER_SIZE) || !guest_va_readable(reg_va, 16u)) {
        return DMC_EXC_CONTINUE_SEARCH;
    }

    uint32_t flags     = rd32(er_va + WIN32_ER_FLAGS);
    uint32_t cookie    = (cookie_ptr_va && guest_va_readable(cookie_ptr_va, 4u))
                         ? rd32(cookie_ptr_va) : 0u;
    uint32_t scope_va  = rd32(reg_va + 8u) ^ cookie;
    int32_t  try_level = (int32_t)rd32(reg_va + 12u);
    uint32_t frame_ebp = reg_va + 16u;

    if (flags & DMC_EH_UNWINDING_MASK) {
        dmc_eh_local_unwind4(c, cookie_ptr_va, reg_va, EH4_TRYLEVEL_NONE);
        return DMC_EXC_CONTINUE_SEARCH;
    }

    if (!guest_va_readable(scope_va, 16u)) return DMC_EXC_CONTINUE_SEARCH;
    uint32_t entries_va = scope_va + 16u;

    /* Populate EXCEPTION_POINTERS { ExceptionRecord, ContextRecord } on stack
     * and store pointer at [reg_va - 4] (where GetExceptionInformation() reads it) */
    uint32_t save_esp = c->esp;
    uint32_t ep_va    = (c->esp - 16u) & ~15u;
    c->esp = ep_va;
    wr32(ep_va + 0u, er_va);
    wr32(ep_va + 4u, ctx_va);
    if (guest_va_readable(reg_va - 4u, 4u)) {
        wr32(reg_va - 4u, ep_va);
    }

    int32_t cur = try_level;
    int guard = 0;
    while (cur != EH4_TRYLEVEL_NONE && cur >= 0 && guard < 256) {
        guard++;
        uint32_t ent_va = entries_va + (uint32_t)cur * 12u;
        if (!guest_va_readable(ent_va, 12u)) break;
        int32_t  enclosing  = (int32_t)rd32(ent_va + 0u);
        uint32_t filter_va  = rd32(ent_va + 4u);
        uint32_t handler_va = rd32(ent_va + 8u);

        if (filter_va != 0u) {
            int32_t verdict = (int32_t)call_guest_funclet(c, filter_va, frame_ebp);
            if (verdict < 0) {
                /* EXCEPTION_CONTINUE_EXECUTION (-1) */
                c->esp = save_esp;
                return DMC_EXC_CONTINUE_EXECUTION;
            }
            if (verdict > 0) {
                /* EXCEPTION_EXECUTE_HANDLER (1): unwind inner frames & local __finally */
                uint32_t exc_code = rd32(er_va + WIN32_ER_CODE);
                dmc_eh_rtl_unwind(c, reg_va, 0u, er_va, exc_code);
                dmc_eh_local_unwind4(c, cookie_ptr_va, reg_va, enclosing);
                wr32(reg_va + 12u, (uint32_t)enclosing);
                FS_WR32(c, DMC_TEB_OFF_SEH_HEAD, reg_va);

                /* Restore saved frame ESP ([reg_va - 8]) & EBP */
                c->ebp = frame_ebp;
                if (guest_va_readable(reg_va - 8u, 4u)) {
                    uint32_t saved_esp = rd32(reg_va - 8u);
                    if (saved_esp >= DMC_VA_STACK_TEB_BASE &&
                        saved_esp < DMC_VA_STACK_TEB_BASE + DMC_VA_STACK_TEB_SIZE) {
                        c->esp = saved_esp;
                    }
                }
                c->eax = exc_code;

                /* Execute __except handler body if provided, then longjmp to checkpoint */
                if (handler_va != 0u && dmc_lookup_lifted(handler_va)) {
                    call_guest_funclet(c, handler_va, frame_ebp);
                }

                dmc_thread_ctx_t *tctx = dmc_thread_current();
                dmc_eh_frame_t *chk = find_checkpoint_frame(tctx, reg_va, frame_ebp);
                if (chk) {
                    tctx->eh_frame_top   = chk;
                    chk->resume_va       = handler_va;
                    chk->caught_code     = exc_code;
                    longjmp(chk->jb, 1);
                }
                return DMC_EXC_CONTINUE_EXECUTION;
            }
        }
        cur = enclosing;
    }

    c->esp = save_esp;
    return DMC_EXC_CONTINUE_SEARCH;
}

void dmc_eh_raise_exception(CPU *c,
                            uint32_t code,
                            uint32_t flags,
                            uint32_t nparams,
                            uint32_t args_va) {
    if (!c) return;
    dmc_thread_ctx_t *tctx = dmc_thread_current();
    if (tctx) tctx->seh_raise_count++;

    /* Route MSVC C++ exceptions (0xE06D7363) from statically linked CRTs directly
     * into __CxxFrameHandler3 dispatch */
    if (code == DMC_EXC_MSVC_CXX && nparams >= 3u && args_va && guest_va_readable(args_va, 12u)) {
        uint32_t magic = rd32(args_va + 0u);
        if (is_valid_funcinfo_magic(magic)) {
            uint32_t obj  = rd32(args_va + 4u);
            uint32_t info = rd32(args_va + 8u);
            dmc_eh_cxx_throw(c, obj, info);
            return;
        }
    }

    /* Build Win32 EXCEPTION_RECORD + CONTEXT on guest stack */
    uint32_t save_esp = c->esp;
    uint32_t total_sz = WIN32_ER_SIZE + WIN32_CTX_SIZE + 32u;
    uint32_t block_va = (c->esp - total_sz) & ~15u;
    c->esp = block_va;

    uint32_t er_va       = block_va;
    uint32_t ctx_va      = block_va + WIN32_ER_SIZE;
    uint32_t disp_ctx_va = ctx_va + WIN32_CTX_SIZE;

    memset(guest_ptr(er_va), 0, WIN32_ER_SIZE);
    wr32(er_va + WIN32_ER_CODE,    code);
    wr32(er_va + WIN32_ER_FLAGS,   flags & DMC_EH_FLAG_NONCONTINUABLE);
    wr32(er_va + WIN32_ER_RECORD,  0u);
    wr32(er_va + WIN32_ER_ADDRESS, c->eip);
    if (nparams > 15u) nparams = 15u;
    wr32(er_va + WIN32_ER_NPARAMS, nparams);
    if (nparams > 0u && args_va && guest_va_readable(args_va, nparams * 4u)) {
        memcpy(guest_ptr(er_va + WIN32_ER_PARAMS), guest_ptr(args_va), nparams * 4u);
    }

    cpu_to_win32_context(c, ctx_va);
    wr32(disp_ctx_va, 0u);

    uint32_t head = FS_RD32(c, DMC_TEB_OFF_SEH_HEAD);
    int guard = 0;
    for (uint32_t reg = head;
         reg && reg != DMC_SEH_CHAIN_END && guard < 256;
         reg = rd32(reg), ++guard) {
        if (!guest_va_readable(reg, 8u)) break;
        uint32_t handler_va = rd32(reg + 4u);
        if (!handler_va) continue;
        /* Skip pure C++ FuncInfo frames for raw non-C++ Win32 exceptions unless
         * they're explicitly handled via HLE/SEH4 */
        if (resolve_cxx_funcinfo(handler_va)) continue;

        uint32_t disp = call_guest_seh_handler(c, handler_va, er_va, reg, ctx_va, disp_ctx_va);
        if (disp == DMC_EXC_CONTINUE_EXECUTION) {
            win32_context_to_cpu(c, ctx_va);
            c->esp = save_esp;
            return;
        }
    }

    c->esp = save_esp;
    if (tctx) tctx->unhandled_count++;
    dmc_eh_frame_t *barrier = find_checkpoint_frame(tctx, 0u, 0u);
    if (barrier) {
        tctx->eh_frame_top   = barrier;
        barrier->resume_va   = 0u;
        barrier->caught_code = code;
        longjmp(barrier->jb, 2);
    }
    c->halt_reason = 6u;
}
