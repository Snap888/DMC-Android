#ifndef DMC_GUEST_ALLOC_H
#define DMC_GUEST_ALLOC_H

#include <stddef.h>
#include <stdint.h>
#include "pe_loader32.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Win32 VirtualAlloc / VirtualFree flags */
#define DMC_MEM_COMMIT      0x00001000u
#define DMC_MEM_RESERVE     0x00002000u
#define DMC_MEM_DECOMMIT    0x00004000u
#define DMC_MEM_RELEASE     0x00008000u
#define DMC_MEM_RESET       0x00080000u

#define DMC_PAGE_NOACCESS          0x01u
#define DMC_PAGE_READONLY          0x02u
#define DMC_PAGE_READWRITE         0x04u
#define DMC_PAGE_EXECUTE_READ      0x20u
#define DMC_PAGE_EXECUTE_READWRITE 0x40u

typedef struct {
    uint64_t total_alloc_calls;
    uint64_t total_free_calls;
    uint64_t slab_alloc_hits;
    uint64_t large_alloc_hits;
    uint64_t valloc_calls;
    uint64_t live_user_bytes;
    uint64_t peak_user_bytes;
    uint64_t live_vmm_bytes;
    uint64_t peak_vmm_bytes;
    uint32_t active_slabs;
    uint32_t active_vmm_regions;
} dmc_alloc_stats_t;

/* Initialize/tear down the unified 32-bit guest heap (0x18000000..0xBFFFFFFF)
 * backed by the contiguous 3.0 GB arena. Sets global `g_guest_mem`. */
int  dmc_guest_alloc_init(dmc_guest_arena_t *arena);
void dmc_guest_alloc_destroy(void);

/* CRT / HeapAlloc 32-bit guest allocation APIs — ALWAYS return 32-bit guest VA
 * inside [0x18000000, 0xC0000000) or 0 on OOM. NEVER return 64-bit host pointers! */
uint32_t guest_malloc(uint32_t size);
uint32_t guest_calloc(uint32_t count, uint32_t size);
uint32_t guest_realloc(uint32_t va, uint32_t new_size);
void     guest_free(uint32_t va);
uint32_t guest_msize(uint32_t va);

/* Aligned heap allocation (_aligned_malloc / _aligned_free / _aligned_realloc) */
uint32_t guest_aligned_malloc(uint32_t size, uint32_t alignment);
uint32_t guest_aligned_realloc(uint32_t va, uint32_t new_size, uint32_t alignment);
void     guest_aligned_free(uint32_t va);

/* Win32 VirtualAlloc / VirtualFree / VirtualQuery subset in guest heap */
uint32_t guest_virtual_alloc(uint32_t hint_va,
                             uint32_t size,
                             uint32_t alloc_type,
                             uint32_t protect);
int      guest_virtual_free(uint32_t va, uint32_t size, uint32_t free_type);
int      guest_virtual_query(uint32_t va,
                             uint32_t *out_base,
                             uint32_t *out_size,
                             uint32_t *out_state,
                             uint32_t *out_protect);

/* Reserve/commit a specific sub-range inside the guest arena (e.g. Stacks/TEBs
 * 0x14000000..0x17FFFFFF or COM proxies 0x12000000..0x12FFFFFF). */
int dmc_arena_commit_range(uint32_t va, uint32_t size);

void guest_alloc_get_stats(dmc_alloc_stats_t *out);

#ifdef __cplusplus
}
#endif

#endif /* DMC_GUEST_ALLOC_H */
