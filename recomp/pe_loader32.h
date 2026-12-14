#ifndef DMC_PE_LOADER32_H
#define DMC_PE_LOADER32_H

#include <stddef.h>
#include <stdint.h>
#include "sha256.h"

#ifdef __cplusplus
extern "C" {
#endif

/* =========================================================================
 * Fixed Multi-Module 32-Bit Guest Virtual Address Map (AGENTS.md 3.4)
 * ========================================================================= */
#define DMC_ARENA_SIZE             0xC0000000ULL  /* 3.0 GB: 0x00000000..0xBFFFFFFF */

#define DMC_VA_GUARD_END           0x00010000u    /* 64 KB unmapped NULL guard */
#define DMC_VA_EXE_BASE            0x00400000u
#define DMC_VA_EXE_SLOT_SIZE       0x02E00000u    /* 0x00400000..0x031FFFFF */

#define DMC_VA_PHYSX_LOADER_BASE   0x10000000u
#define DMC_VA_PHYSX_LOADER_SIZE   0x00100000u    /* 1 MB */
#define DMC_VA_PHYSX_CORE_BASE     0x10100000u
#define DMC_VA_PHYSX_CORE_SIZE     0x00500000u    /* 5 MB */
#define DMC_VA_PHYSX_COOKING_BASE  0x10600000u
#define DMC_VA_PHYSX_COOKING_SIZE  0x00200000u    /* 2 MB */
#define DMC_VA_PHYSX_CHAR_BASE     0x10800000u
#define DMC_VA_PHYSX_CHAR_SIZE     0x00100000u    /* 1 MB */
#define DMC_VA_PHYSX_EXT_BASE      0x10900000u
#define DMC_VA_PHYSX_EXT_SIZE      0x00100000u    /* 1 MB */

#define DMC_VA_APEX_FW_BASE        0x10A00000u
#define DMC_VA_APEX_FW_SIZE        0x00200000u    /* 2 MB */
#define DMC_VA_APEX_CLOTH_BASE     0x10C00000u
#define DMC_VA_APEX_CLOTH_SIZE     0x00200000u    /* 2 MB */
#define DMC_VA_APEX_DEST_BASE      0x10E00000u
#define DMC_VA_APEX_DEST_SIZE      0x00200000u    /* 2 MB */
#define DMC_VA_APEX_FW_LEG_BASE    0x11000000u
#define DMC_VA_APEX_FW_LEG_SIZE    0x00100000u    /* 1 MB */
#define DMC_VA_APEX_CL_LEG_BASE    0x11100000u
#define DMC_VA_APEX_CL_LEG_SIZE    0x00100000u    /* 1 MB */
#define DMC_VA_APEX_DS_LEG_BASE    0x11200000u
#define DMC_VA_APEX_DS_LEG_SIZE    0x00100000u    /* 1 MB */

#define DMC_VA_NTJOBCODE_BASE      0x11300000u
#define DMC_VA_NTJOBCODE_SIZE      0x00100000u    /* 1 MB */
#define DMC_VA_BINK_FALLBACK_BASE  0x11400000u
#define DMC_VA_BINK_FALLBACK_SIZE  0x00100000u    /* 1 MB */

#define DMC_VA_COM_PROXY_BASE      0x12000000u
#define DMC_VA_COM_PROXY_SIZE      0x01000000u    /* 16 MB */
#define DMC_VA_STACK_TEB_BASE      0x14000000u
#define DMC_VA_STACK_TEB_SIZE      0x04000000u    /* 64 MB */
#define DMC_VA_HEAP_BASE           0x18000000u
#define DMC_VA_HEAP_END            0xC0000000u    /* ~2.6 GB unified 32-bit guest heap */

#define DMC_HLE_BASE               0xE5000000u
#define DMC_HLE_STRIDE             8u
#define DMC_HLE_MAX_SLOTS          65536u
#define DMC_HLE_SENTINEL(idx)      (DMC_HLE_BASE + (uint32_t)(idx) * DMC_HLE_STRIDE)

/* Verified DMC-DevilMayCry.exe Native Boot & Invariant Addresses */
#define DMC_EXE_EXPECTED_SIZE      45903360ULL
#define DMC_EXE_EXPECTED_IMG_SIZE  0x02DAB000u
#define DMC_EXE_CLR_EP_VA          0x020EBDB8u    /* DO NOT EXECUTE (_CorExeMain) */
#define DMC_EXE_NATIVE_ENTRY_VA    0x0208FC8Du    /* __tmainCRTStartup */
#define DMC_EXE_WINMAIN_VA         0x018E3CE0u
#define DMC_EXE_GUARDEDMAIN_VA     0x018ACFD0u
#define DMC_EXE_XCA_VA             0x023202D8u    /* 10,433 C++ static initializers */
#define DMC_EXE_XCZ_VA             0x02332054u
#define DMC_EXE_SEH_TABLE_VA       0x02872ED0u
#define DMC_EXE_SEH_COUNT          13975u
#define DMC_EXE_MANAGEDAPP_VA      0x02B9DD70u    /* MUST be forced to 0 before boot */
#define DMC_EXE_SEC_COOKIE_VA      0x02A53980u    /* __security_cookie (+4 = ~cookie) */
#define DMC_EXE_SEC_COOKIE_DEFAULT 0xBB40E64Eu
#define DMC_EXE_SEC_COOKIE_INIT    0x5A3C91D7u

/* 6 Official DLC Bitflags */
#define DMC_DLC_VERGILS_DOWNFALL   (1u << 0)
#define DMC_DLC_BLOODY_PALACE      (1u << 1)
#define DMC_DLC_DANTE_ORIGINAL     (1u << 2)
#define DMC_DLC_WEAPONS_BONE       (1u << 3)
#define DMC_DLC_WEAPONS_SAMURAI    (1u << 4)
#define DMC_DLC_WEAPONS_GOLD       (1u << 5)
#define DMC_DLC_COUNT_MAX          6

typedef enum {
    DMC_MOD_EXE = 0,
    DMC_MOD_PHYSX_LOADER_S,
    DMC_MOD_PHYSX_CORE_S,
    DMC_MOD_PHYSX_CORE_R,
    DMC_MOD_PHYSX_COOKING_S,
    DMC_MOD_PHYSX_COOKING_R,
    DMC_MOD_PHYSX_CHAR_S,
    DMC_MOD_PHYSX_EXT_S,
    DMC_MOD_APEX_FRAMEWORK,
    DMC_MOD_APEX_CLOTHING,
    DMC_MOD_APEX_DESTRUCTIBLE,
    DMC_MOD_APEX_FRAMEWORK_LEGACY,
    DMC_MOD_APEX_CLOTHING_LEGACY,
    DMC_MOD_APEX_DESTRUCTIBLE_LEGACY,
    DMC_MOD_BINKW32,
    DMC_MOD_NTJOBCODE,
    DMC_MOD_COUNT
} dmc_module_id_t;

typedef struct {
    dmc_module_id_t id;
    const char     *name;
    const char     *rel_path;
    uint64_t        expected_size;
    const char     *expected_sha256;
    uint32_t        slot_base;
    uint32_t        slot_size;
    int             required_for_validation;
} dmc_binary_spec_t;

typedef struct {
    int      ok;
    int      exe_ok;
    int      binaries_verified;
    int      binaries_total;
    int      assets_verified;
    int      assets_total;
    uint32_t dlc_mask;
    int      dlc_count;
    uint64_t exe_size;
    uint32_t exe_image_base;
    uint32_t exe_size_of_image;
    uint32_t exe_entry_rva;
    char     exe_sha256_hex[DMC_SHA256_HEX_SIZE];
    char     error_msg[512];
    char     summary[1024];
} dmc_validation_report_t;

#define DMC_MAX_SECTIONS 32

typedef struct {
    char     name[9];
    uint32_t virtual_address;
    uint32_t virtual_size;
    uint32_t raw_size;
    uint32_t characteristics;
} dmc_section_info_t;

typedef struct {
    int                loaded;
    dmc_module_id_t    id;
    char               name[64];
    uint32_t           preferred_base;
    uint32_t           load_base;
    uint32_t           slot_size;
    uint32_t           size_of_image;
    uint32_t           entry_rva;
    uint32_t           section_alignment;
    uint32_t           section_count;
    dmc_section_info_t sections[DMC_MAX_SECTIONS];
    uint32_t           relocs_applied;
    uint32_t           iat_slots_patched;
    uint32_t           first_reloc_rva;
    uint32_t           first_reloc_orig_val;
    uint32_t           first_reloc_new_val;
} dmc_loaded_module_t;

typedef struct {
    dmc_module_id_t owner_mod;
    uint32_t        iat_va;
    uint32_t        sentinel_va;
    uint32_t        slot_index;
    int             is_ordinal;
    uint16_t        ordinal;
    char            dll_name[64];
    char            func_name[128];
} dmc_iat_binding_t;

typedef struct {
    uint8_t            *base;
    size_t              size;
    size_t              host_page_size;
    int                 initialized;
    dmc_loaded_module_t modules[DMC_MOD_COUNT];
    uint32_t            loaded_count;
    dmc_iat_binding_t  *iat_bindings;
    uint32_t            iat_count;
    uint32_t            iat_capacity;
} dmc_guest_arena_t;

/* Access the 16-entry read-only binary integrity manifest (HANDOFF.md 2.4). */
const dmc_binary_spec_t *dmc_get_binary_manifest(size_t *out_count);
const dmc_binary_spec_t *dmc_get_binary_spec(dmc_module_id_t id);

/* Case-insensitive path resolution under root_dir (portable Windows/Android).
 * Returns 0 on success and fills out_path, -1 if not found. */
int dmc_resolve_rel_path(const char *root_dir,
                         const char *rel_path,
                         char *out_path,
                         size_t out_cap);

/* Validate DMC-DevilMayCry.exe (PE32 headers + exact size + SHA-256).
 * Pass path != NULL OR fd >= 0. Returns 0 if valid, -1 otherwise. */
int dmc_validate_exe(const char *exe_path,
                     int exe_fd,
                     dmc_validation_report_t *report);

/* Validate complete game directory: DMC-DevilMayCry.exe + middleware DLLs +
 * core UE3 assets + detect the 6 optional DLCs.
 * Returns 0 if valid, -1 otherwise. */
int dmc_validate_game_dir(const char *game_root,
                          int verify_all_dll_hashes,
                          dmc_validation_report_t *report);

/* Reserve and tear down the contiguous 3.0 GB 32-bit guest virtual arena. */
int  dmc_arena_init(dmc_guest_arena_t *arena, char *err_buf, size_t err_cap);
void dmc_arena_destroy(dmc_guest_arena_t *arena);

/* Load a single PE32 module into the guest arena at target_base, apply
 * IMAGE_REL_BASED_HIGHLOW relocations, patch IAT slots to HLE_SENTINEL,
 * apply .exe boot invariants, and enforce section page protections. */
int dmc_pe_load_module(dmc_guest_arena_t *arena,
                       dmc_module_id_t id,
                       const char *file_path,
                       uint32_t target_base,
                       uint32_t slot_size,
                       char *err_buf,
                       size_t err_cap);

/* Load DMC-DevilMayCry.exe + all active rebased middleware DLLs.
 * use_physx_r: 0 -> load _s Core/Cooking, 1 -> load _r Core/Cooking.
 * load_bink_fallback: 1 -> also map binkw32.dll at 0x11400000. */
int dmc_pe_load_all_modules(dmc_guest_arena_t *arena,
                            const char *game_root,
                            int use_physx_r,
                            int load_bink_fallback,
                            char *err_buf,
                            size_t err_cap);

/* Verify zero overlapping virtual ranges across all loaded modules.
 * Returns 0 if clean, -1 if any overlap is detected. */
int dmc_pe_verify_no_overlaps(const dmc_guest_arena_t *arena);

const dmc_loaded_module_t *dmc_pe_find_module_by_va(const dmc_guest_arena_t *arena,
                                                    uint32_t va);
const dmc_iat_binding_t *dmc_pe_lookup_iat_by_sentinel(const dmc_guest_arena_t *arena,
                                                       uint32_t sentinel_va);

static inline uint8_t *dmc_gva(const dmc_guest_arena_t *arena, uint32_t va) {
    return arena->base + (size_t)va;
}

#ifdef __cplusplus
}
#endif

#endif /* DMC_PE_LOADER32_H */
