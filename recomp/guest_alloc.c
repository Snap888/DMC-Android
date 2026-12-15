#include "guest_alloc.h"
#include "cpu32.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
typedef CRITICAL_SECTION dmc_mutex_t;
static inline void dmc_mutex_init(dmc_mutex_t *m)    { InitializeCriticalSection(m); }
static inline void dmc_mutex_destroy(dmc_mutex_t *m) { DeleteCriticalSection(m); }
static inline void dmc_mutex_lock(dmc_mutex_t *m)    { EnterCriticalSection(m); }
static inline void dmc_mutex_unlock(dmc_mutex_t *m)  { LeaveCriticalSection(m); }
#else
#include <pthread.h>
#include <sys/mman.h>
typedef pthread_mutex_t dmc_mutex_t;
static inline void dmc_mutex_init(dmc_mutex_t *m)    { pthread_mutex_init(m, NULL); }
static inline void dmc_mutex_destroy(dmc_mutex_t *m) { pthread_mutex_destroy(m); }
static inline void dmc_mutex_lock(dmc_mutex_t *m)    { pthread_mutex_lock(m); }
static inline void dmc_mutex_unlock(dmc_mutex_t *m)  { pthread_mutex_unlock(m); }
#endif

/* Global 3.0 GB guest arena pointer referenced by recomp/cpu32.h */
uint8_t *g_guest_mem = NULL;

/* =========================================================================
 * Constants & Internal Structures
 * ========================================================================= */
#define GRAN_SIZE        0x00010000u  /* 64 KB Win32 VirtualAlloc granularity */
#define GRAN_MASK        (GRAN_SIZE - 1u)
#define SLAB_HDR_SIZE    64u
#define LARGE_HDR_SIZE   64u

#define MAGIC_SLAB       0x534C4142u  /* "SLAB" */
#define MAGIC_LARG       0x4C415247u  /* "LARG" */

#define NUM_SIZE_CLASSES 15
static const uint32_t k_class_sizes[NUM_SIZE_CLASSES] = {
    16u, 32u, 48u, 64u, 96u, 128u, 192u, 256u,
    384u, 512u, 768u, 1024u, 1536u, 2048u, 4096u
};

/* Lives at the first 64 bytes of every 64 KB slab page inside guest memory */
typedef struct {
    uint32_t magic;         /* MAGIC_SLAB */
    uint32_t self_va;       /* == slab base VA (64 KB aligned) */
    uint32_t class_idx;     /* 0..NUM_SIZE_CLASSES-1 */
    uint32_t slot_size;
    uint32_t total_slots;
    uint32_t used_slots;
    uint32_t free_head_va;  /* 0 if full, else 32-bit guest VA of next free slot */
    uint32_t next_slab_va;  /* doubly-linked list of slabs in this class */
    uint32_t prev_slab_va;
    uint32_t _pad[7];
} dmc_slab_hdr_t;

/* Lives at offset 0 of every large (> 4096 B) allocation block */
typedef struct {
    uint32_t magic;         /* MAGIC_LARG */
    uint32_t self_va;       /* == block base VA (64 KB aligned) */
    uint32_t block_size;    /* 64 KB aligned VMM span */
    uint32_t user_va;       /* returned guest VA (self_va + 64, or aligned) */
    uint32_t user_size;     /* requested byte size */
    uint32_t alignment;
    uint32_t _pad[10];
} dmc_large_hdr_t;

/* VMM region kind */
enum {
    VMM_KIND_USER_VALLOC = 1,
    VMM_KIND_SLAB        = 2,
    VMM_KIND_LARGE       = 3
};

typedef struct {
    uint32_t base;          /* 64 KB aligned guest VA */
    uint32_t size;          /* 64 KB aligned byte size */
    uint32_t user_va;       /* for LARGE/ALIGNED: returned user VA */
    uint32_t user_size;     /* for LARGE/ALIGNED: requested user size */
    uint32_t committed;     /* 1 if backed RW, 0 if reserve-only */
    uint32_t protect;
    uint32_t kind;
} vmm_region_t;

typedef struct {
    uint32_t base;
    uint32_t size;
} vmm_free_span_t;

/* Allocator global state */
static struct {
    int              initialized;
    dmc_guest_arena_t *arena;
    size_t           host_page_size;

    dmc_mutex_t      vmm_lock;
    vmm_region_t    *regions;      /* sorted by base */
    uint32_t         region_count;
    uint32_t         region_cap;

    vmm_free_span_t *free_spans;   /* sorted by base, coalesced */
    uint32_t         free_count;
    uint32_t         free_cap;

    dmc_mutex_t      slab_locks[NUM_SIZE_CLASSES];
    uint32_t         slab_heads[NUM_SIZE_CLASSES]; /* head slab VA per class */

    dmc_alloc_stats_t stats;

#ifndef _WIN32
    /* POSIX/Android: the whole heap span is made PROT_READ|WRITE once at init (the
     * arena is MAP_NORESERVE, so this charges no commit and touches no page). Commit
     * then needs no syscall and decommit is a single madvise(MADV_DONTNEED), which
     * also guarantees every byte in free_spans reads as zero. Freed committed blocks
     * up to VMM_CACHE_MAX_BLOCK are parked (still resident) in a small LIFO cache and
     * handed back to the next allocation of the same size without any syscall or
     * page fault: simpleperf showed mprotect/madvise from GMalloc's VirtualAlloc/Free
     * and from D3D9 staging churn as ~20% of the game and render threads' kernel
     * time, taken while holding the guest GMalloc lock. */
    int              heap_premapped;
    uint32_t         cache_count;
    uint32_t         cache_bytes;
    vmm_free_span_t  cache[64];
#endif
} g_alloc;

#ifndef _WIN32
#define VMM_CACHE_SLOTS     64u
#define VMM_CACHE_MAX_BLOCK (4u << 20)   /* 4 MB */
#define VMM_CACHE_BUDGET    (64u << 20)  /* resident bytes parked at most */
static inline int heap_range_premapped(size_t start, size_t len) {
    return g_alloc.heap_premapped && start >= (size_t)DMC_VA_HEAP_BASE &&
           start + len <= (size_t)DMC_VA_HEAP_END;
}
#endif

/* Per-call user-heap counters (alloc/free counts, live/peak user bytes) are only read
 * by the host allocator gate (tools/test_phase3_host.c). Every guest thread updates
 * them on every malloc/free, so on Android the shared cache line ping-pongs between
 * the game, render, Wwise and job threads; compile them out there. VMM counters
 * (live_vmm_bytes, used by GetProcessMemoryInfo) are unaffected. */
#if defined(__ANDROID__) && !defined(DMC_ALLOC_USER_STATS)
#define DMC_ALLOC_STAT_ADD(field, v)  ((void)(v))
#define DMC_ALLOC_STAT_SUB(field, v)  ((void)(v))
#define DMC_ALLOC_STAT_LIVE_ADD(v)    ((void)(v))
#else
#define DMC_ALLOC_STAT_ADD(field, v)  ((void)__atomic_add_fetch(&g_alloc.stats.field, (v), __ATOMIC_RELAXED))
#define DMC_ALLOC_STAT_SUB(field, v)  ((void)__atomic_sub_fetch(&g_alloc.stats.field, (v), __ATOMIC_RELAXED))
#define DMC_ALLOC_STAT_LIVE_ADD(v) do { \
        uint64_t live_ = __atomic_add_fetch(&g_alloc.stats.live_user_bytes, (uint64_t)(v), __ATOMIC_RELAXED); \
        uint64_t peak_ = __atomic_load_n(&g_alloc.stats.peak_user_bytes, __ATOMIC_RELAXED); \
        while (live_ > peak_ && !__atomic_compare_exchange_n(&g_alloc.stats.peak_user_bytes, &peak_, live_, 1, \
                                                             __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {} \
    } while (0)
#endif

static inline uint32_t align_up_u32(uint32_t v, uint32_t a) {
    return (v + a - 1u) & ~(a - 1u);
}

static inline size_t align_up_sz(size_t v, size_t a) {
    return (v + a - 1u) & ~(a - 1u);
}

/* =========================================================================
 * OS Page Commit / Decommit Backing Helpers (Inside 3.0 GB g_guest_mem)
 * ========================================================================= */
static int os_commit_rw(uint32_t va, uint32_t size) {
    if (!g_guest_mem || size == 0u) return -1;
    if ((uint64_t)va + (uint64_t)size > (uint64_t)DMC_ARENA_SIZE) return -1;
    size_t ps = g_alloc.host_page_size ? g_alloc.host_page_size : 4096u;
    size_t start = ((size_t)va) & ~(ps - 1u);
    size_t end   = align_up_sz((size_t)va + (size_t)size, ps);
    size_t len   = end - start;
#ifdef _WIN32
    void *p = VirtualAlloc(g_guest_mem + start, len, MEM_COMMIT, PAGE_READWRITE);
    return p ? 0 : -1;
#else
    if (heap_range_premapped(start, len)) return 0;
    return mprotect(g_guest_mem + start, len, PROT_READ | PROT_WRITE) == 0 ? 0 : -1;
#endif
}

static void os_decommit_pages(uint32_t va, uint32_t size) {
    if (!g_guest_mem || size == 0u) return;
    if ((uint64_t)va + (uint64_t)size > (uint64_t)DMC_ARENA_SIZE) return;
    size_t ps = g_alloc.host_page_size ? g_alloc.host_page_size : 4096u;
    size_t start = ((size_t)va) & ~(ps - 1u);
    size_t end   = align_up_sz((size_t)va + (size_t)size, ps);
    size_t len   = end - start;
#ifdef _WIN32
    /* NEVER pass MEM_RELEASE on a sub-range of the 3 GB reserved arena! */
    VirtualFree(g_guest_mem + start, len, MEM_DECOMMIT);
#else
    if (!heap_range_premapped(start, len)) {
        mprotect(g_guest_mem + start, len, PROT_NONE);
    }
    madvise(g_guest_mem + start, len, MADV_DONTNEED);
#endif
}

int dmc_arena_commit_range(uint32_t va, uint32_t size) {
    return os_commit_rw(va, size);
}

/* =========================================================================
 * VMM Sorted Free-Span & Active-Region Table (Must Hold vmm_lock)
 * ========================================================================= */
static int vmm_ensure_caps(void) {
    if (g_alloc.region_count + 2u >= g_alloc.region_cap) {
        uint32_t nc = g_alloc.region_cap ? g_alloc.region_cap * 2u : 1024u;
        vmm_region_t *nr = (vmm_region_t *)realloc(g_alloc.regions, (size_t)nc * sizeof(vmm_region_t));
        if (!nr) return -1;
        g_alloc.regions = nr;
        g_alloc.region_cap = nc;
    }
    if (g_alloc.free_count + 2u >= g_alloc.free_cap) {
        uint32_t nc = g_alloc.free_cap ? g_alloc.free_cap * 2u : 512u;
        vmm_free_span_t *nf = (vmm_free_span_t *)realloc(g_alloc.free_spans, (size_t)nc * sizeof(vmm_free_span_t));
        if (!nf) return -1;
        g_alloc.free_spans = nf;
        g_alloc.free_cap = nc;
    }
    return 0;
}

/* Binary search region containing va, or -1 */
static int vmm_find_region_containing_locked(uint32_t va) {
    uint32_t lo = 0, hi = g_alloc.region_count;
    while (lo < hi) {
        uint32_t mid = lo + ((hi - lo) >> 1);
        const vmm_region_t *r = &g_alloc.regions[mid];
        if (va < r->base) {
            hi = mid;
        } else if (va >= r->base + r->size) {
            lo = mid + 1u;
        } else {
            return (int)mid;
        }
    }
    return -1;
}

static void vmm_insert_region_locked(const vmm_region_t *reg) {
    uint32_t lo = 0, hi = g_alloc.region_count;
    while (lo < hi) {
        uint32_t mid = lo + ((hi - lo) >> 1);
        if (g_alloc.regions[mid].base < reg->base) lo = mid + 1u;
        else hi = mid;
    }
    if (lo < g_alloc.region_count) {
        memmove(&g_alloc.regions[lo + 1u], &g_alloc.regions[lo],
                (size_t)(g_alloc.region_count - lo) * sizeof(vmm_region_t));
    }
    g_alloc.regions[lo] = *reg;
    g_alloc.region_count++;
    g_alloc.stats.active_vmm_regions = g_alloc.region_count;
}

static void vmm_remove_region_idx_locked(uint32_t idx) {
    if (idx + 1u < g_alloc.region_count) {
        memmove(&g_alloc.regions[idx], &g_alloc.regions[idx + 1u],
                (size_t)(g_alloc.region_count - idx - 1u) * sizeof(vmm_region_t));
    }
    g_alloc.region_count--;
    g_alloc.stats.active_vmm_regions = g_alloc.region_count;
}

static void vmm_return_free_span_locked(uint32_t base, uint32_t size) {
    if (size == 0u) return;
    /* Find insertion point sorted by base */
    uint32_t lo = 0, hi = g_alloc.free_count;
    while (lo < hi) {
        uint32_t mid = lo + ((hi - lo) >> 1);
        if (g_alloc.free_spans[mid].base < base) lo = mid + 1u;
        else hi = mid;
    }

    int merge_prev = (lo > 0 && g_alloc.free_spans[lo - 1u].base + g_alloc.free_spans[lo - 1u].size == base);
    int merge_next = (lo < g_alloc.free_count && base + size == g_alloc.free_spans[lo].base);

    if (merge_prev && merge_next) {
        g_alloc.free_spans[lo - 1u].size += size + g_alloc.free_spans[lo].size;
        if (lo + 1u < g_alloc.free_count) {
            memmove(&g_alloc.free_spans[lo], &g_alloc.free_spans[lo + 1u],
                    (size_t)(g_alloc.free_count - lo - 1u) * sizeof(vmm_free_span_t));
        }
        g_alloc.free_count--;
    } else if (merge_prev) {
        g_alloc.free_spans[lo - 1u].size += size;
    } else if (merge_next) {
        g_alloc.free_spans[lo].base = base;
        g_alloc.free_spans[lo].size += size;
    } else {
        if (lo < g_alloc.free_count) {
            memmove(&g_alloc.free_spans[lo + 1u], &g_alloc.free_spans[lo],
                    (size_t)(g_alloc.free_count - lo) * sizeof(vmm_free_span_t));
        }
        g_alloc.free_spans[lo].base = base;
        g_alloc.free_spans[lo].size = size;
        g_alloc.free_count++;
    }
}

#ifndef _WIN32
/* Return the oldest parked block to free_spans (zeroing it with MADV_DONTNEED). */
static void vmm_cache_evict_oldest_locked(void) {
    if (g_alloc.cache_count == 0u) return;
    vmm_free_span_t b = g_alloc.cache[0];
    memmove(&g_alloc.cache[0], &g_alloc.cache[1],
            (size_t)(g_alloc.cache_count - 1u) * sizeof(vmm_free_span_t));
    g_alloc.cache_count--;
    g_alloc.cache_bytes -= b.size;
    os_decommit_pages(b.base, b.size);
    vmm_return_free_span_locked(b.base, b.size);
}

static void vmm_cache_flush_locked(void) {
    while (g_alloc.cache_count) vmm_cache_evict_oldest_locked();
}

/* Take a parked block of exactly aligned_size (newest first: warmest in cache). */
static uint32_t vmm_cache_take_locked(uint32_t aligned_size) {
    for (uint32_t i = g_alloc.cache_count; i-- > 0u;) {
        if (g_alloc.cache[i].size != aligned_size) continue;
        uint32_t base = g_alloc.cache[i].base;
        memmove(&g_alloc.cache[i], &g_alloc.cache[i + 1u],
                (size_t)(g_alloc.cache_count - i - 1u) * sizeof(vmm_free_span_t));
        g_alloc.cache_count--;
        g_alloc.cache_bytes -= aligned_size;
        return base;
    }
    return 0u;
}
#endif

/* Allocate a 64 KB-aligned virtual range from free_spans (must hold vmm_lock). */
static uint32_t vmm_alloc_locked(uint32_t hint_va,
                                 uint32_t aligned_size,
                                 int commit,
                                 uint32_t protect,
                                 uint32_t kind,
                                 uint32_t user_va_off,
                                 uint32_t user_size) {
    if (aligned_size == 0u || vmm_ensure_caps() != 0) return 0u;

    uint32_t chosen = 0u;
    uint32_t span_idx = 0xFFFFFFFFu;

#ifndef _WIN32
    if (hint_va == 0u && commit && g_alloc.heap_premapped) {
        uint32_t base = vmm_cache_take_locked(aligned_size);
        if (base != 0u) {
            /* Parked blocks keep their old bytes. VirtualAlloc must return zeroed
             * pages, and so must big heap blocks (Windows serves those from
             * VirtualAlloc too); slab pages and ordinary malloc blocks need not. */
            if (kind == VMM_KIND_USER_VALLOC || (kind == VMM_KIND_LARGE && user_size >= 0x7F000u)) {
                memset(g_guest_mem + (size_t)base, 0, aligned_size);
            }
            vmm_region_t reg;
            reg.base      = base;
            reg.size      = aligned_size;
            reg.user_va   = base + user_va_off;
            reg.user_size = user_size;
            reg.committed = 1u;
            reg.protect   = protect;
            reg.kind      = kind;
            vmm_insert_region_locked(&reg);
            g_alloc.stats.live_vmm_bytes += aligned_size;
            if (g_alloc.stats.live_vmm_bytes > g_alloc.stats.peak_vmm_bytes) {
                g_alloc.stats.peak_vmm_bytes = g_alloc.stats.live_vmm_bytes;
            }
            return base;
        }
    }
    for (int attempt = 0; attempt < 2; ++attempt) {
        if (attempt == 1) {
            /* Parked blocks may hold the requested VA or fragment the space. */
            if (g_alloc.cache_count == 0u) break;
            vmm_cache_flush_locked();
            if (vmm_ensure_caps() != 0) return 0u;
        }
#endif
    if (hint_va != 0u) {
        uint32_t req = hint_va & ~GRAN_MASK;
        if (req < DMC_VA_HEAP_BASE || (uint64_t)req + aligned_size > (uint64_t)DMC_VA_HEAP_END) {
            return 0u;
        }
        for (uint32_t i = 0; i < g_alloc.free_count; ++i) {
            uint32_t s0 = g_alloc.free_spans[i].base;
            uint32_t s1 = s0 + g_alloc.free_spans[i].size;
            if (req >= s0 && req + aligned_size <= s1) {
                chosen = req;
                span_idx = i;
                break;
            }
        }
#ifdef _WIN32
        if (span_idx == 0xFFFFFFFFu) return 0u;
#endif
    } else {
        /* First-fit in free_spans */
        for (uint32_t i = 0; i < g_alloc.free_count; ++i) {
            if (g_alloc.free_spans[i].size >= aligned_size) {
                chosen = g_alloc.free_spans[i].base;
                span_idx = i;
                break;
            }
        }
    }
#ifndef _WIN32
        if (span_idx != 0xFFFFFFFFu) break;
    }
#endif
    if (span_idx == 0xFFFFFFFFu) return 0u;

    if (commit) {
        if (os_commit_rw(chosen, aligned_size) != 0) {
            return 0u;
        }
#ifndef _WIN32
        /* Premapped heap: free_spans only hold never-touched or MADV_DONTNEED'd pages,
         * which already read as zero; writing them would fault every page in. */
        if (!heap_range_premapped(chosen, aligned_size))
#endif
        memset(g_guest_mem + (size_t)chosen, 0, aligned_size);
    }

    /* Carve [chosen, chosen + aligned_size) out of free_spans[span_idx] */
    uint32_t s0 = g_alloc.free_spans[span_idx].base;
    uint32_t s1 = s0 + g_alloc.free_spans[span_idx].size;
    uint32_t c1 = chosen + aligned_size;

    if (chosen == s0 && c1 == s1) {
        if (span_idx + 1u < g_alloc.free_count) {
            memmove(&g_alloc.free_spans[span_idx], &g_alloc.free_spans[span_idx + 1u],
                    (size_t)(g_alloc.free_count - span_idx - 1u) * sizeof(vmm_free_span_t));
        }
        g_alloc.free_count--;
    } else if (chosen == s0) {
        g_alloc.free_spans[span_idx].base = c1;
        g_alloc.free_spans[span_idx].size = s1 - c1;
    } else if (c1 == s1) {
        g_alloc.free_spans[span_idx].size = chosen - s0;
    } else {
        /* Split into two free spans */
        g_alloc.free_spans[span_idx].size = chosen - s0;
        if (span_idx + 1u < g_alloc.free_count) {
            memmove(&g_alloc.free_spans[span_idx + 2u], &g_alloc.free_spans[span_idx + 1u],
                    (size_t)(g_alloc.free_count - span_idx - 1u) * sizeof(vmm_free_span_t));
        }
        g_alloc.free_spans[span_idx + 1u].base = c1;
        g_alloc.free_spans[span_idx + 1u].size = s1 - c1;
        g_alloc.free_count++;
    }

    vmm_region_t reg;
    reg.base      = chosen;
    reg.size      = aligned_size;
    reg.user_va   = chosen + user_va_off;
    reg.user_size = user_size;
    reg.committed = commit ? 1u : 0u;
    reg.protect   = protect;
    reg.kind      = kind;
    vmm_insert_region_locked(&reg);

    g_alloc.stats.live_vmm_bytes += aligned_size;
    if (g_alloc.stats.live_vmm_bytes > g_alloc.stats.peak_vmm_bytes) {
        g_alloc.stats.peak_vmm_bytes = g_alloc.stats.live_vmm_bytes;
    }
    return chosen;
}

static int vmm_free_base_locked(uint32_t base_va) {
    int idx = vmm_find_region_containing_locked(base_va);
    if (idx < 0 || g_alloc.regions[idx].base != base_va) return -1;
    uint32_t sz = g_alloc.regions[idx].size;
    int was_committed = (int)g_alloc.regions[idx].committed;
    vmm_remove_region_idx_locked((uint32_t)idx);

#ifndef _WIN32
    if (g_alloc.heap_premapped) {
        if (was_committed && sz <= VMM_CACHE_MAX_BLOCK) {
            while (g_alloc.cache_count >= VMM_CACHE_SLOTS ||
                   (g_alloc.cache_count && g_alloc.cache_bytes + sz > VMM_CACHE_BUDGET)) {
                vmm_cache_evict_oldest_locked();
            }
            g_alloc.cache[g_alloc.cache_count].base = base_va;
            g_alloc.cache[g_alloc.cache_count].size = sz;
            g_alloc.cache_count++;
            g_alloc.cache_bytes += sz;
        } else {
            /* Always zero on release, even reserve-only regions: free_spans must
             * read as zero now that the heap is never PROT_NONE. */
            os_decommit_pages(base_va, sz);
            vmm_return_free_span_locked(base_va, sz);
        }
    } else
#endif
    {
        if (was_committed) {
            os_decommit_pages(base_va, sz);
        }
        vmm_return_free_span_locked(base_va, sz);
    }

    if (g_alloc.stats.live_vmm_bytes >= sz) {
        g_alloc.stats.live_vmm_bytes -= sz;
    }
    return 0;
}

/* =========================================================================
 * Lifecycle
 * ========================================================================= */
int dmc_guest_alloc_init(dmc_guest_arena_t *arena) {
    if (!arena || !arena->initialized || !arena->base) return -1;
    if (g_alloc.initialized) {
        dmc_guest_alloc_destroy();
    }
    memset(&g_alloc, 0, sizeof(g_alloc));
    g_alloc.arena          = arena;
    g_alloc.host_page_size = arena->host_page_size ? arena->host_page_size : 4096u;
    g_guest_mem            = arena->base;

    dmc_mutex_init(&g_alloc.vmm_lock);
    for (int i = 0; i < NUM_SIZE_CLASSES; ++i) {
        dmc_mutex_init(&g_alloc.slab_locks[i]);
        g_alloc.slab_heads[i] = 0u;
    }

    if (vmm_ensure_caps() != 0) {
        dmc_guest_alloc_destroy();
        return -1;
    }

    g_alloc.free_spans[0].base = DMC_VA_HEAP_BASE;
    g_alloc.free_spans[0].size = DMC_VA_HEAP_END - DMC_VA_HEAP_BASE;
    g_alloc.free_count         = 1u;
#ifndef _WIN32
    if ((uint64_t)arena->size >= (uint64_t)DMC_VA_HEAP_END &&
        mprotect(g_guest_mem + DMC_VA_HEAP_BASE, (size_t)(DMC_VA_HEAP_END - DMC_VA_HEAP_BASE),
                 PROT_READ | PROT_WRITE) == 0) {
        g_alloc.heap_premapped = 1;
    }
#endif
    g_alloc.initialized        = 1;
    return 0;
}

void dmc_guest_alloc_destroy(void) {
    if (!g_alloc.initialized) return;

    dmc_mutex_lock(&g_alloc.vmm_lock);
#ifndef _WIN32
    vmm_cache_flush_locked();
#endif
    for (uint32_t i = 0; i < g_alloc.region_count; ++i) {
        if (g_alloc.regions[i].committed) {
            os_decommit_pages(g_alloc.regions[i].base, g_alloc.regions[i].size);
        }
    }
#ifndef _WIN32
    if (g_alloc.heap_premapped) {
        g_alloc.heap_premapped = 0;
        mprotect(g_guest_mem + DMC_VA_HEAP_BASE, (size_t)(DMC_VA_HEAP_END - DMC_VA_HEAP_BASE), PROT_NONE);
        madvise(g_guest_mem + DMC_VA_HEAP_BASE, (size_t)(DMC_VA_HEAP_END - DMC_VA_HEAP_BASE), MADV_DONTNEED);
    }
#endif
    free(g_alloc.regions);
    free(g_alloc.free_spans);
    dmc_mutex_unlock(&g_alloc.vmm_lock);

    for (int i = 0; i < NUM_SIZE_CLASSES; ++i) {
        dmc_mutex_destroy(&g_alloc.slab_locks[i]);
    }
    dmc_mutex_destroy(&g_alloc.vmm_lock);
    memset(&g_alloc, 0, sizeof(g_alloc));
}

/* =========================================================================
 * Tier 1: Segregated Size-Class Slab Allocator (<= 4096 B)
 * ========================================================================= */
static int find_size_class(uint32_t size) {
    for (int i = 0; i < NUM_SIZE_CLASSES; ++i) {
        if (size <= k_class_sizes[i]) return i;
    }
    return -1;
}

static uint32_t slab_alloc_in_class(int cls) {
    uint32_t slot_sz = k_class_sizes[cls];
    dmc_mutex_lock(&g_alloc.slab_locks[cls]);

    /* Walk slabs in this class for one with a free slot */
    uint32_t slab_va = g_alloc.slab_heads[cls];
    while (slab_va != 0u) {
        dmc_slab_hdr_t *hdr = (dmc_slab_hdr_t *)(g_guest_mem + (size_t)slab_va);
        if (hdr->free_head_va != 0u) {
            uint32_t slot_va = hdr->free_head_va;
            hdr->free_head_va = rd32(slot_va);
            hdr->used_slots++;
            DMC_ALLOC_STAT_ADD(total_alloc_calls, 1ULL);
            DMC_ALLOC_STAT_ADD(slab_alloc_hits, 1ULL);
            DMC_ALLOC_STAT_LIVE_ADD(slot_sz);
            dmc_mutex_unlock(&g_alloc.slab_locks[cls]);
            return slot_va;
        }
        slab_va = hdr->next_slab_va;
    }

    /* Need a fresh 64 KB slab page from VMM */
    dmc_mutex_lock(&g_alloc.vmm_lock);
    uint32_t new_slab_va = vmm_alloc_locked(0u, GRAN_SIZE, 1, DMC_PAGE_READWRITE, VMM_KIND_SLAB, 0u, 0u);
    if (new_slab_va != 0u) {
        g_alloc.stats.active_slabs++;
    }
    dmc_mutex_unlock(&g_alloc.vmm_lock);

    if (new_slab_va == 0u) {
        dmc_mutex_unlock(&g_alloc.slab_locks[cls]);
        return 0u;
    }

    dmc_slab_hdr_t *hdr = (dmc_slab_hdr_t *)(g_guest_mem + (size_t)new_slab_va);
    hdr->magic        = MAGIC_SLAB;
    hdr->self_va      = new_slab_va;
    hdr->class_idx    = (uint32_t)cls;
    hdr->slot_size    = slot_sz;

    uint32_t first_off = align_up_u32(SLAB_HDR_SIZE, slot_sz <= 64u ? slot_sz : 64u);
    uint32_t usable    = GRAN_SIZE - first_off;
    uint32_t nslots    = usable / slot_sz;
    hdr->total_slots   = nslots;
    hdr->used_slots    = 1u;

    /* Build intrusive freelist starting from slot 1 (slot 0 is returned immediately) */
    uint32_t first_slot_va = new_slab_va + first_off;
    if (nslots > 1u) {
        hdr->free_head_va = first_slot_va + slot_sz;
        for (uint32_t i = 1u; i < nslots; ++i) {
            uint32_t cur_va  = first_slot_va + i * slot_sz;
            uint32_t next_va = (i + 1u < nslots) ? (cur_va + slot_sz) : 0u;
            wr32(cur_va, next_va);
        }
    } else {
        hdr->free_head_va = 0u;
    }

    /* Push new slab at head of class list */
    uint32_t old_head = g_alloc.slab_heads[cls];
    hdr->prev_slab_va = 0u;
    hdr->next_slab_va = old_head;
    if (old_head != 0u) {
        dmc_slab_hdr_t *oh = (dmc_slab_hdr_t *)(g_guest_mem + (size_t)old_head);
        oh->prev_slab_va = new_slab_va;
    }
    g_alloc.slab_heads[cls] = new_slab_va;

    DMC_ALLOC_STAT_ADD(total_alloc_calls, 1ULL);
    DMC_ALLOC_STAT_ADD(slab_alloc_hits, 1ULL);
    DMC_ALLOC_STAT_LIVE_ADD(slot_sz);

    dmc_mutex_unlock(&g_alloc.slab_locks[cls]);
    return first_slot_va;
}

static void slab_free_slot(uint32_t slab_va, uint32_t slot_va, int cls) {
    dmc_mutex_lock(&g_alloc.slab_locks[cls]);
    dmc_slab_hdr_t *hdr = (dmc_slab_hdr_t *)(g_guest_mem + (size_t)slab_va);
    uint32_t slot_sz = hdr->slot_size;

    wr32(slot_va, hdr->free_head_va);
    hdr->free_head_va = slot_va;
    if (hdr->used_slots > 0u) hdr->used_slots--;

    DMC_ALLOC_STAT_ADD(total_free_calls, 1ULL);
    DMC_ALLOC_STAT_SUB(live_user_bytes, slot_sz);

    /* Keep at least 1 hot slab per class; release empty extra slabs back to VMM */
    if (hdr->used_slots == 0u && (hdr->prev_slab_va != 0u || hdr->next_slab_va != 0u)) {
        uint32_t prev = hdr->prev_slab_va;
        uint32_t next = hdr->next_slab_va;
        if (prev != 0u) {
            ((dmc_slab_hdr_t *)(g_guest_mem + (size_t)prev))->next_slab_va = next;
        } else {
            g_alloc.slab_heads[cls] = next;
        }
        if (next != 0u) {
            ((dmc_slab_hdr_t *)(g_guest_mem + (size_t)next))->prev_slab_va = prev;
        }
        hdr->magic = 0u;
        dmc_mutex_unlock(&g_alloc.slab_locks[cls]);

        dmc_mutex_lock(&g_alloc.vmm_lock);
        vmm_free_base_locked(slab_va);
        if (g_alloc.stats.active_slabs > 0u) g_alloc.stats.active_slabs--;
        dmc_mutex_unlock(&g_alloc.vmm_lock);
        return;
    }

    dmc_mutex_unlock(&g_alloc.slab_locks[cls]);
}

/* =========================================================================
 * Tier 2: Large & Aligned Heap Allocations
 * ========================================================================= */
static uint32_t large_alloc(uint32_t size, uint32_t alignment) {
    if (alignment < 16u) alignment = 16u;
    /* Ensure power of two */
    if ((alignment & (alignment - 1u)) != 0u) return 0u;

    uint32_t hdr_pad = (alignment > LARGE_HDR_SIZE) ? alignment : LARGE_HDR_SIZE;
    uint64_t total64 = (uint64_t)hdr_pad + (uint64_t)size;
    if (total64 > (uint64_t)(DMC_VA_HEAP_END - DMC_VA_HEAP_BASE)) return 0u;
    uint32_t block_size = align_up_u32((uint32_t)total64, GRAN_SIZE);

    dmc_mutex_lock(&g_alloc.vmm_lock);
    uint32_t block_va = vmm_alloc_locked(0u, block_size, 1, DMC_PAGE_READWRITE,
                                         VMM_KIND_LARGE, hdr_pad, size);
    dmc_mutex_unlock(&g_alloc.vmm_lock);
    if (block_va == 0u) return 0u;

    uint32_t user_va = block_va + hdr_pad;
    dmc_large_hdr_t *lh = (dmc_large_hdr_t *)(g_guest_mem + (size_t)block_va);
    lh->magic      = MAGIC_LARG;
    lh->self_va    = block_va;
    lh->block_size = block_size;
    lh->user_va    = user_va;
    lh->user_size  = size;
    lh->alignment  = alignment;

    DMC_ALLOC_STAT_ADD(total_alloc_calls, 1ULL);
    DMC_ALLOC_STAT_ADD(large_alloc_hits, 1ULL);
    DMC_ALLOC_STAT_LIVE_ADD(size);

    return user_va;
}

/* =========================================================================
 * Public CRT Heap & Aligned APIs
 * ========================================================================= */
uint32_t guest_malloc(uint32_t size) {
    if (!g_alloc.initialized) return 0u;
    if (size == 0u) size = 1u;
    int cls = find_size_class(size);
    if (cls >= 0) {
        return slab_alloc_in_class(cls);
    }
    return large_alloc(size, 64u);
}

uint32_t guest_calloc(uint32_t count, uint32_t size) {
    uint64_t total = (uint64_t)count * (uint64_t)size;
    if (total > 0x7FFFFFFFULL) return 0u;
    uint32_t sz = (total == 0u) ? 1u : (uint32_t)total;
    uint32_t va = guest_malloc(sz);
    if (va != 0u) {
        memset(g_guest_mem + (size_t)va, 0, sz);
    }
    return va;
}

uint32_t guest_aligned_malloc(uint32_t size, uint32_t alignment) {
    if (!g_alloc.initialized) return 0u;
    if (size == 0u) size = 1u;
    if (alignment <= 16u) {
        return guest_malloc(size);
    }
    /* For alignments 32 or 64 and small sizes, round size up to alignment in slab */
    if (alignment <= 64u && size <= 4096u) {
        uint32_t eff = size < alignment ? alignment : size;
        int cls = find_size_class(eff);
        if (cls >= 0 && (k_class_sizes[cls] % alignment) == 0u) {
            return slab_alloc_in_class(cls);
        }
    }
    return large_alloc(size, alignment);
}

uint32_t guest_msize(uint32_t va) {
    if (!g_alloc.initialized || va < DMC_VA_HEAP_BASE || va >= DMC_VA_HEAP_END) return 0u;

    uint32_t page_va = va & ~GRAN_MASK;
    uint32_t magic = rd32(page_va);
    if (magic == MAGIC_SLAB) {
        const dmc_slab_hdr_t *sh = (const dmc_slab_hdr_t *)(g_guest_mem + (size_t)page_va);
        if (sh->self_va == page_va && sh->class_idx < NUM_SIZE_CLASSES) {
            return sh->slot_size;
        }
    } else if (magic == MAGIC_LARG) {
        const dmc_large_hdr_t *lh = (const dmc_large_hdr_t *)(g_guest_mem + (size_t)page_va);
        if (lh->self_va == page_va && lh->user_va == va) {
            return lh->user_size;
        }
    }

    /* Fallback: binary search VMM region table (handles align > 64KB) */
    dmc_mutex_lock(&g_alloc.vmm_lock);
    int idx = vmm_find_region_containing_locked(va);
    uint32_t res = 0u;
    if (idx >= 0 && g_alloc.regions[idx].kind == VMM_KIND_LARGE && g_alloc.regions[idx].user_va == va) {
        res = g_alloc.regions[idx].user_size;
    }
    dmc_mutex_unlock(&g_alloc.vmm_lock);
    return res;
}

void guest_free(uint32_t va) {
    if (!g_alloc.initialized || va == 0u) return;
    if (va < DMC_VA_HEAP_BASE || va >= DMC_VA_HEAP_END) return;

    uint32_t page_va = va & ~GRAN_MASK;
    uint32_t magic = rd32(page_va);
    if (magic == MAGIC_SLAB) {
        const dmc_slab_hdr_t *sh = (const dmc_slab_hdr_t *)(g_guest_mem + (size_t)page_va);
        if (sh->self_va == page_va && sh->class_idx < NUM_SIZE_CLASSES) {
            slab_free_slot(page_va, va, (int)sh->class_idx);
            return;
        }
    } else if (magic == MAGIC_LARG) {
        dmc_large_hdr_t *lh = (dmc_large_hdr_t *)(g_guest_mem + (size_t)page_va);
        if (lh->self_va == page_va && lh->user_va == va) {
            uint32_t usz = lh->user_size;
            lh->magic = 0u;
            dmc_mutex_lock(&g_alloc.vmm_lock);
            vmm_free_base_locked(page_va);
            dmc_mutex_unlock(&g_alloc.vmm_lock);
            DMC_ALLOC_STAT_ADD(total_free_calls, 1ULL);
            DMC_ALLOC_STAT_SUB(live_user_bytes, usz);
            return;
        }
    }

    /* Fallback for high-alignment large allocations */
    dmc_mutex_lock(&g_alloc.vmm_lock);
    int idx = vmm_find_region_containing_locked(va);
    if (idx >= 0 && g_alloc.regions[idx].kind == VMM_KIND_LARGE && g_alloc.regions[idx].user_va == va) {
        uint32_t base_va = g_alloc.regions[idx].base;
        uint32_t usz     = g_alloc.regions[idx].user_size;
        vmm_free_base_locked(base_va);
        dmc_mutex_unlock(&g_alloc.vmm_lock);
        DMC_ALLOC_STAT_ADD(total_free_calls, 1ULL);
        DMC_ALLOC_STAT_SUB(live_user_bytes, usz);
        return;
    }
    dmc_mutex_unlock(&g_alloc.vmm_lock);
}

void guest_aligned_free(uint32_t va) {
    guest_free(va);
}

uint32_t guest_realloc(uint32_t va, uint32_t new_size) {
    if (va == 0u) return guest_malloc(new_size);
    if (new_size == 0u) {
        guest_free(va);
        return 0u;
    }
    uint32_t old_size = guest_msize(va);
    if (old_size == 0u) return 0u;
    if (new_size <= old_size && (old_size <= 4096u || new_size >= old_size / 2u)) {
        /* Fast in-place keep when fitting inside existing slot/block */
        return va;
    }
    uint32_t nv = guest_malloc(new_size);
    if (nv == 0u) return 0u;
    uint32_t copy_sz = old_size < new_size ? old_size : new_size;
    memcpy(g_guest_mem + (size_t)nv, g_guest_mem + (size_t)va, copy_sz);
    guest_free(va);
    return nv;
}

uint32_t guest_aligned_realloc(uint32_t va, uint32_t new_size, uint32_t alignment) {
    if (va == 0u) return guest_aligned_malloc(new_size, alignment);
    if (new_size == 0u) {
        guest_aligned_free(va);
        return 0u;
    }
    uint32_t old_size = guest_msize(va);
    uint32_t nv = guest_aligned_malloc(new_size, alignment);
    if (nv == 0u) return 0u;
    if (old_size > 0u) {
        uint32_t copy_sz = old_size < new_size ? old_size : new_size;
        memcpy(g_guest_mem + (size_t)nv, g_guest_mem + (size_t)va, copy_sz);
    }
    guest_aligned_free(va);
    return nv;
}

/* =========================================================================
 * Win32 VirtualAlloc / VirtualFree / VirtualQuery
 * ========================================================================= */
uint32_t guest_virtual_alloc(uint32_t hint_va,
                             uint32_t size,
                             uint32_t alloc_type,
                             uint32_t protect) {
    if (!g_alloc.initialized || size == 0u) return 0u;

    dmc_mutex_lock(&g_alloc.vmm_lock);
    g_alloc.stats.valloc_calls++;

    /* Case 1: Commit inside an already-reserved region */
    if (hint_va != 0u && (alloc_type & DMC_MEM_COMMIT) && !(alloc_type & DMC_MEM_RESERVE)) {
        int idx = vmm_find_region_containing_locked(hint_va);
        if (idx >= 0) {
            vmm_region_t *r = &g_alloc.regions[idx];
            uint32_t p0 = hint_va & ~0xFFFu;
            uint32_t p1 = align_up_u32(hint_va + size, 0x1000u);
            if (p1 <= r->base + r->size) {
                if (os_commit_rw(p0, p1 - p0) == 0) {
                    if (!r->committed) {
                        memset(g_guest_mem + (size_t)p0, 0, p1 - p0);
                    }
                    r->committed = 1u;
                    r->protect   = protect;
                    dmc_mutex_unlock(&g_alloc.vmm_lock);
                    return p0;
                }
            }
        }
        dmc_mutex_unlock(&g_alloc.vmm_lock);
        return 0u;
    }

    /* Case 2: Reserve (and optionally Commit) a fresh region */
    uint32_t aligned_sz = align_up_u32(size, GRAN_SIZE);
    int do_commit = (alloc_type & DMC_MEM_COMMIT) != 0u;
    uint32_t base = vmm_alloc_locked(hint_va, aligned_sz, do_commit, protect,
                                     VMM_KIND_USER_VALLOC, 0u, size);
    dmc_mutex_unlock(&g_alloc.vmm_lock);
    return base;
}

int guest_virtual_free(uint32_t va, uint32_t size, uint32_t free_type) {
    if (!g_alloc.initialized || va == 0u) return 0;
    dmc_mutex_lock(&g_alloc.vmm_lock);
    int ok = 0;
    if (free_type & DMC_MEM_RELEASE) {
        ok = (vmm_free_base_locked(va & ~GRAN_MASK) == 0);
    } else if (free_type & DMC_MEM_DECOMMIT) {
        int idx = vmm_find_region_containing_locked(va);
        if (idx >= 0) {
            uint32_t p0 = va & ~0xFFFu;
            uint32_t sz = size ? align_up_u32(size, 0x1000u) : g_alloc.regions[idx].size;
            os_decommit_pages(p0, sz);
            if (p0 == g_alloc.regions[idx].base && sz >= g_alloc.regions[idx].size) {
                g_alloc.regions[idx].committed = 0u;
            }
            ok = 1;
        }
    }
    dmc_mutex_unlock(&g_alloc.vmm_lock);
    return ok;
}

int guest_virtual_query(uint32_t va,
                        uint32_t *out_base,
                        uint32_t *out_size,
                        uint32_t *out_state,
                        uint32_t *out_protect) {
    if (!g_alloc.initialized) return 0;
    dmc_mutex_lock(&g_alloc.vmm_lock);
    int idx = vmm_find_region_containing_locked(va);
    if (idx >= 0) {
        const vmm_region_t *r = &g_alloc.regions[idx];
        if (out_base)    *out_base    = r->base;
        if (out_size)    *out_size    = r->size;
        if (out_state)   *out_state   = r->committed ? DMC_MEM_COMMIT : DMC_MEM_RESERVE;
        if (out_protect) *out_protect = r->protect;
        dmc_mutex_unlock(&g_alloc.vmm_lock);
        return 1;
    }
    dmc_mutex_unlock(&g_alloc.vmm_lock);
    return 0;
}

void guest_alloc_get_stats(dmc_alloc_stats_t *out) {
    if (!out) return;
    dmc_mutex_lock(&g_alloc.vmm_lock);
    *out = g_alloc.stats;
    dmc_mutex_unlock(&g_alloc.vmm_lock);
}
