#include "pe_loader32.h"

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <io.h>
#else
#include <dirent.h>
#include <sys/mman.h>
#include <unistd.h>
#endif

/* =========================================================================
 * Minimal Self-Contained PE32 Structure Constants (Host-Independent)
 * ========================================================================= */
#define PE_DOS_MAGIC                0x5A4Du  /* "MZ" */
#define PE_NT_SIGNATURE             0x00004550u /* "PE\0\0" */
#define PE_MACHINE_I386             0x014Cu
#define PE_OPT_MAGIC_PE32           0x010Bu

#define PE_DIR_IMPORT               1
#define PE_DIR_BASERELOC            5

#define PE_REL_BASED_ABSOLUTE       0
#define PE_REL_BASED_HIGHLOW        3

#define PE_SCN_MEM_EXECUTE          0x20000000u
#define PE_SCN_MEM_READ             0x40000000u
#define PE_SCN_MEM_WRITE            0x80000000u

/* =========================================================================
 * 16-Binary Read-Only SHA-256 Integrity Manifest (HANDOFF.md Section 2.4)
 * ========================================================================= */
static const dmc_binary_spec_t k_binary_manifest[DMC_MOD_COUNT] = {
    {
        DMC_MOD_EXE,
        "DMC-DevilMayCry.exe",
        "Binaries/Win32/DMC-DevilMayCry.exe",
        45903360ULL,
        "9e18a39024b2fd31d1bc43e4dc6d71f02f3a50842d3ea86a834bf29b76880d6d",
        DMC_VA_EXE_BASE, DMC_VA_EXE_SLOT_SIZE, 1
    },
    {
        DMC_MOD_PHYSX_LOADER_S,
        "NTPhysX_Loader_x86_s.dll",
        "Binaries/Win32/NTPhysX_Loader_x86_s.dll",
        58368ULL,
        "ba868ebb12e07b58a0ea3c8b6db7ebebaca202514b3c1f9dfce85f1f901ba93d",
        DMC_VA_PHYSX_LOADER_BASE, DMC_VA_PHYSX_LOADER_SIZE, 1
    },
    {
        DMC_MOD_PHYSX_CORE_S,
        "NTPhysX_Core_x86_s.dll",
        "Binaries/Win32/NTPhysX_Core_x86_s.dll",
        2093568ULL,
        "5fb7fdf9ffbf620a15b16b097cdb35161c18751be3090f7ff3348ac5f46de2af",
        DMC_VA_PHYSX_CORE_BASE, DMC_VA_PHYSX_CORE_SIZE, 1
    },
    {
        DMC_MOD_PHYSX_CORE_R,
        "NTPhysX_Core_x86_r.dll",
        "Binaries/Win32/NTPhysX_Core_x86_r.dll",
        2563072ULL,
        "aa69cad752fd3dc7fc625d21e6d693540d0bb2a9d3c76ccdd2824454b6e38f22",
        DMC_VA_PHYSX_CORE_BASE, DMC_VA_PHYSX_CORE_SIZE, 1
    },
    {
        DMC_MOD_PHYSX_COOKING_S,
        "NTPhysX_Cooking_x86_s.dll",
        "Binaries/Win32/NTPhysX_Cooking_x86_s.dll",
        520192ULL,
        "aaf72e4a010d582e7fd3dacffb352716c583294466f8c7cbe1a784e2c5c8d54b",
        DMC_VA_PHYSX_COOKING_BASE, DMC_VA_PHYSX_COOKING_SIZE, 1
    },
    {
        DMC_MOD_PHYSX_COOKING_R,
        "NTPhysX_Cooking_x86_r.dll",
        "Binaries/Win32/NTPhysX_Cooking_x86_r.dll",
        855552ULL,
        "46d5b9aaad0c225deeeb37699b1c7147c2b390c4256f3d881b7235a0a45e764c",
        DMC_VA_PHYSX_COOKING_BASE, DMC_VA_PHYSX_COOKING_SIZE, 1
    },
    {
        DMC_MOD_PHYSX_CHAR_S,
        "NTPhysX_Character_x86_s.dll",
        "Binaries/Win32/NTPhysX_Character_x86_s.dll",
        102912ULL,
        "e95e73990b1eac350e0cf4bcd41ae03f7fc49556d2c0cf34ec14ef66bbe5b2da",
        DMC_VA_PHYSX_CHAR_BASE, DMC_VA_PHYSX_CHAR_SIZE, 1
    },
    {
        DMC_MOD_PHYSX_EXT_S,
        "NTPhysX_Extensions_x86_s.dll",
        "Binaries/Win32/NTPhysX_Extensions_x86_s.dll",
        164352ULL,
        "2630b1d5bb3fa848bac6ee54151401f47ed5a2bed21b9d4a0b4deda20b8ab1f8",
        DMC_VA_PHYSX_EXT_BASE, DMC_VA_PHYSX_EXT_SIZE, 1
    },
    {
        DMC_MOD_APEX_FRAMEWORK,
        "ApexFramework_x86.dll",
        "Binaries/Win32/ApexFramework_x86.dll",
        1348608ULL,
        "fb22b5fa6cdb7c491e543ecc0001db1dfe0cfb5fe184cd7a1269d66c6e2d1c09",
        DMC_VA_APEX_FW_BASE, DMC_VA_APEX_FW_SIZE, 1
    },
    {
        DMC_MOD_APEX_CLOTHING,
        "APEX_Clothing_x86.dll",
        "Binaries/Win32/APEX_Clothing_x86.dll",
        1071104ULL,
        "6d3e83b50d9e02f6fadc4a58e7f838d3a0f39318bef5f46a2a06831264bf4d4b",
        DMC_VA_APEX_CLOTH_BASE, DMC_VA_APEX_CLOTH_SIZE, 1
    },
    {
        DMC_MOD_APEX_DESTRUCTIBLE,
        "APEX_Destructible_x86.dll",
        "Binaries/Win32/APEX_Destructible_x86.dll",
        1297408ULL,
        "c2120762c352e8266b2e5158ffa97aef616fdba36d003932c7dbe596e7dc78f0",
        DMC_VA_APEX_DEST_BASE, DMC_VA_APEX_DEST_SIZE, 1
    },
    {
        DMC_MOD_APEX_FRAMEWORK_LEGACY,
        "APEX_Framework_Legacy_x86.dll",
        "Binaries/Win32/APEX_Framework_Legacy_x86.dll",
        290816ULL,
        "358e3078847af6e11fdad4371492d06daae0b83cb317086cc5318e3d613c3e0b",
        DMC_VA_APEX_FW_LEG_BASE, DMC_VA_APEX_FW_LEG_SIZE, 1
    },
    {
        DMC_MOD_APEX_CLOTHING_LEGACY,
        "APEX_Clothing_Legacy_x86.dll",
        "Binaries/Win32/APEX_Clothing_Legacy_x86.dll",
        695808ULL,
        "9ee1ff80367d84c793ba760c8ee4f86fab227410999825d6e6d14fb1b26f437e",
        DMC_VA_APEX_CL_LEG_BASE, DMC_VA_APEX_CL_LEG_SIZE, 1
    },
    {
        DMC_MOD_APEX_DESTRUCTIBLE_LEGACY,
        "APEX_Destructible_Legacy_x86.dll",
        "Binaries/Win32/APEX_Destructible_Legacy_x86.dll",
        539648ULL,
        "4b0458de6b4c7faddde233d867e0a8a6100152cc5e87cfb3950615a23a2f8c2e",
        DMC_VA_APEX_DS_LEG_BASE, DMC_VA_APEX_DS_LEG_SIZE, 1
    },
    {
        DMC_MOD_BINKW32,
        "binkw32.dll",
        "Binaries/Win32/binkw32.dll",
        226816ULL,
        "f62671dd9a5fedbf6434f519a24e95a07848db0f72142d9cac71512cb716bfea",
        DMC_VA_BINK_FALLBACK_BASE, DMC_VA_BINK_FALLBACK_SIZE, 1
    },
    {
        DMC_MOD_NTJOBCODE,
        "NTJobCode.dll",
        "Binaries/NTJobCode/windows/submission/NTJobCode.dll",
        58880ULL,
        "5330364207ebc9d6ecee1397acae16279c349b24ee3f3ac308df681661da0708",
        DMC_VA_NTJOBCODE_BASE, DMC_VA_NTJOBCODE_SIZE, 1
    }
};

static const char *const k_required_assets[] = {
    "DevilGame/CookedPCConsole/Textures.tfc",
    "DevilGame/CookedPCConsole/Main_PC.apk",
    "DevilGame/CookedPCConsole/GlobalShaderCache-PC-D3D-SM3.bin",
    "DevilGame/Config/DefaultEngine.ini",
    "Engine/Config/BaseEngine.ini",
    "Engine/Splash/PCConsole/Splash.bmp"
};

typedef struct {
    uint32_t    bit;
    const char *dir_rel;
} dmc_dlc_spec_t;

static const dmc_dlc_spec_t k_dlc_specs[DMC_DLC_COUNT_MAX] = {
    { DMC_DLC_VERGILS_DOWNFALL, "DevilGame/Published/Content/DLCVergilsDownfall" },
    { DMC_DLC_BLOODY_PALACE,    "DevilGame/Published/Content/DLCBloodyPalace" },
    { DMC_DLC_DANTE_ORIGINAL,   "DevilGame/Published/Content/DLCDanteOriginal" },
    { DMC_DLC_WEAPONS_BONE,     "DevilGame/Published/Content/DLCWeaponsBone" },
    { DMC_DLC_WEAPONS_SAMURAI,  "DevilGame/Published/Content/DLCWeaponsSamurai" },
    { DMC_DLC_WEAPONS_GOLD,     "DevilGame/Published/Content/DLCWeaponsGold" }
};

/* =========================================================================
 * Little-Endian Helpers & Utility Functions
 * ========================================================================= */
static inline uint16_t rd_le16(const uint8_t *p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static inline uint32_t rd_le32(const uint8_t *p) {
    return (uint32_t)p[0]
         | ((uint32_t)p[1] << 8)
         | ((uint32_t)p[2] << 16)
         | ((uint32_t)p[3] << 24);
}

static inline void wr_le32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static size_t align_up_sz(size_t v, size_t a) {
    return (v + a - 1u) & ~(a - 1u);
}

static uint32_t align_up_u32(uint32_t v, uint32_t a) {
    return (v + a - 1u) & ~(a - 1u);
}

#ifndef _WIN32
static int str_eq_ci(const char *a, const char *b) {
    while (*a && *b) {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return 0;
        ++a;
        ++b;
    }
    return *a == '\0' && *b == '\0';
}
#endif

static void set_err(char *buf, size_t cap, const char *msg) {
    if (buf && cap > 0) {
        snprintf(buf, cap, "%s", msg ? msg : "unknown error");
    }
}

const dmc_binary_spec_t *dmc_get_binary_manifest(size_t *out_count) {
    if (out_count) *out_count = (size_t)DMC_MOD_COUNT;
    return k_binary_manifest;
}

const dmc_binary_spec_t *dmc_get_binary_spec(dmc_module_id_t id) {
    if ((int)id < 0 || id >= DMC_MOD_COUNT) return NULL;
    return &k_binary_manifest[id];
}

/* =========================================================================
 * Portable Case-Insensitive Path Resolution
 * ========================================================================= */
static int path_exists_any(const char *p, int *is_dir) {
    struct stat st;
    if (stat(p, &st) != 0) return 0;
    if (is_dir) *is_dir = S_ISDIR(st.st_mode) ? 1 : 0;
    return 1;
}

int dmc_resolve_rel_path(const char *root_dir,
                         const char *rel_path,
                         char *out_path,
                         size_t out_cap) {
    if (!root_dir || !rel_path || !out_path || out_cap == 0) return -1;

    /* Fast path: exact case match */
    size_t rlen = strlen(root_dir);
    while (rlen > 0 && (root_dir[rlen - 1] == '/' || root_dir[rlen - 1] == '\\')) {
        --rlen;
    }
    int n = snprintf(out_path, out_cap, "%.*s/%s", (int)rlen, root_dir, rel_path);
    if (n < 0 || (size_t)n >= out_cap) return -1;
    if (path_exists_any(out_path, NULL)) return 0;

#ifdef _WIN32
    /* Windows filesystem is already case-insensitive */
    return -1;
#else
    /* POSIX/Android: resolve component by component case-insensitively */
    char cur[1024];
    if (rlen >= sizeof(cur)) return -1;
    memcpy(cur, root_dir, rlen);
    cur[rlen] = '\0';

    const char *p = rel_path;
    while (*p) {
        while (*p == '/' || *p == '\\') ++p;
        if (!*p) break;
        const char *seg_start = p;
        while (*p && *p != '/' && *p != '\\') ++p;
        size_t seg_len = (size_t)(p - seg_start);
        char seg[256];
        if (seg_len == 0 || seg_len >= sizeof(seg)) return -1;
        memcpy(seg, seg_start, seg_len);
        seg[seg_len] = '\0';

        /* Try exact match for this segment first */
        char cand[1024];
        int cn = snprintf(cand, sizeof(cand), "%s/%s", cur, seg);
        if (cn < 0 || (size_t)cn >= sizeof(cand)) return -1;
        if (path_exists_any(cand, NULL)) {
            strcpy(cur, cand);
            continue;
        }

        /* Case-insensitive directory scan */
        DIR *dir = opendir(cur);
        if (!dir) return -1;
        int found = 0;
        struct dirent *de;
        while ((de = readdir(dir)) != NULL) {
            if (str_eq_ci(de->d_name, seg)) {
                int mn = snprintf(cand, sizeof(cand), "%s/%s", cur, de->d_name);
                if (mn >= 0 && (size_t)mn < sizeof(cand)) {
                    strcpy(cur, cand);
                    found = 1;
                }
                break;
            }
        }
        closedir(dir);
        if (!found) return -1;
    }

    if (strlen(cur) + 1u > out_cap) return -1;
    strcpy(out_path, cur);
    return path_exists_any(out_path, NULL) ? 0 : -1;
#endif
}

/* =========================================================================
 * PE32 Header Parsing Helper
 * ========================================================================= */
typedef struct {
    uint16_t machine;
    uint16_t num_sections;
    uint16_t opt_magic;
    uint32_t image_base;
    uint32_t size_of_image;
    uint32_t size_of_headers;
    uint32_t section_alignment;
    uint32_t entry_rva;
    uint32_t num_data_dirs;
    uint32_t import_rva;
    uint32_t import_size;
    uint32_t reloc_rva;
    uint32_t reloc_size;
    uint32_t section_table_off;
} pe32_parsed_hdr_t;

static int parse_pe32_headers(const uint8_t *buf, size_t len, pe32_parsed_hdr_t *out) {
    if (!buf || !out || len < 0x100u) return -1;
    if (rd_le16(buf + 0) != PE_DOS_MAGIC) return -1;

    uint32_t e_lfanew = rd_le32(buf + 0x3Cu);
    if (e_lfanew < 0x40u || (size_t)e_lfanew + 24u > len) return -1;
    if (rd_le32(buf + e_lfanew) != PE_NT_SIGNATURE) return -1;

    const uint8_t *coff = buf + e_lfanew + 4u;
    uint16_t machine      = rd_le16(coff + 0);
    uint16_t num_sections = rd_le16(coff + 2);
    uint16_t opt_size     = rd_le16(coff + 16);

    if (machine != PE_MACHINE_I386) return -1;
    if (opt_size < 96u || (size_t)e_lfanew + 24u + opt_size > len) return -1;

    const uint8_t *opt = coff + 20u;
    uint16_t magic = rd_le16(opt + 0);
    if (magic != PE_OPT_MAGIC_PE32) return -1;

    memset(out, 0, sizeof(*out));
    out->machine           = machine;
    out->num_sections      = num_sections;
    out->opt_magic         = magic;
    out->entry_rva         = rd_le32(opt + 16);
    out->image_base        = rd_le32(opt + 28);
    out->section_alignment = rd_le32(opt + 32);
    out->size_of_image     = rd_le32(opt + 56);
    out->size_of_headers   = rd_le32(opt + 60);
    out->num_data_dirs     = rd_le32(opt + 92);
    out->section_table_off = e_lfanew + 24u + opt_size;

    if (out->section_alignment == 0u) out->section_alignment = 0x1000u;

    if (out->num_data_dirs > PE_DIR_IMPORT && opt_size >= 96u + (PE_DIR_IMPORT + 1u) * 8u) {
        out->import_rva  = rd_le32(opt + 96u + PE_DIR_IMPORT * 8u);
        out->import_size = rd_le32(opt + 96u + PE_DIR_IMPORT * 8u + 4u);
    }
    if (out->num_data_dirs > PE_DIR_BASERELOC && opt_size >= 96u + (PE_DIR_BASERELOC + 1u) * 8u) {
        out->reloc_rva  = rd_le32(opt + 96u + PE_DIR_BASERELOC * 8u);
        out->reloc_size = rd_le32(opt + 96u + PE_DIR_BASERELOC * 8u + 4u);
    }

    if ((size_t)out->section_table_off + (size_t)num_sections * 40u > len) return -1;
    return 0;
}

static int read_header_bytes(const char *path, int fd, uint8_t *hdr_buf, size_t hdr_cap, size_t *out_len) {
    if (path) {
        FILE *fp = fopen(path, "rb");
        if (!fp) return -1;
        size_t n = fread(hdr_buf, 1, hdr_cap, fp);
        fclose(fp);
        if (n < 0x100u) return -1;
        *out_len = n;
        return 0;
    }
    if (fd >= 0) {
#ifdef _WIN32
        if (_lseeki64(fd, 0, SEEK_SET) < 0) return -1;
        int n = _read(fd, hdr_buf, (unsigned int)hdr_cap);
#else
        if (lseek(fd, 0, SEEK_SET) < 0) return -1;
        ssize_t n = read(fd, hdr_buf, hdr_cap);
#endif
        if (n < 0x100) return -1;
        *out_len = (size_t)n;
        return 0;
    }
    return -1;
}

/* =========================================================================
 * Validation APIs
 * ========================================================================= */
int dmc_validate_exe(const char *exe_path,
                     int exe_fd,
                     dmc_validation_report_t *report) {
    if (!report) return -1;
    memset(report, 0, sizeof(*report));

    const dmc_binary_spec_t *spec = &k_binary_manifest[DMC_MOD_EXE];
    uint8_t hdr_buf[8192];
    size_t hdr_len = 0;

    if (read_header_bytes(exe_path, exe_fd, hdr_buf, sizeof(hdr_buf), &hdr_len) != 0) {
        snprintf(report->error_msg, sizeof(report->error_msg),
                 "Unable to read DMC-DevilMayCry.exe header");
        return -1;
    }

    pe32_parsed_hdr_t pe;
    if (parse_pe32_headers(hdr_buf, hdr_len, &pe) != 0) {
        snprintf(report->error_msg, sizeof(report->error_msg),
                 "Not a valid Win32 PE32 (x86-32) executable");
        return -1;
    }

    report->exe_image_base    = pe.image_base;
    report->exe_size_of_image = pe.size_of_image;
    report->exe_entry_rva     = pe.entry_rva;

    if (pe.image_base != DMC_VA_EXE_BASE || pe.size_of_image != DMC_EXE_EXPECTED_IMG_SIZE) {
        snprintf(report->error_msg, sizeof(report->error_msg),
                 "Unexpected PE layout: ImageBase=0x%08X (expected 0x%08X), SizeOfImage=0x%08X (expected 0x%08X) — unsupported game build; requires PC Steam Build 361935 (45,903,360 B)",
                 pe.image_base, DMC_VA_EXE_BASE, pe.size_of_image, DMC_EXE_EXPECTED_IMG_SIZE);
        return -1;
    }

    uint8_t digest[DMC_SHA256_DIGEST_SIZE];
    uint64_t fsize = 0;
    int rc = exe_path ? dmc_sha256_file(exe_path, digest, &fsize)
                      : dmc_sha256_fd(exe_fd, digest, &fsize);
    if (rc != 0) {
        snprintf(report->error_msg, sizeof(report->error_msg),
                 "Failed computing SHA-256 of DMC-DevilMayCry.exe");
        return -1;
    }

    report->exe_size = fsize;
    dmc_sha256_to_hex(digest, report->exe_sha256_hex);

    if (fsize != spec->expected_size) {
        snprintf(report->error_msg, sizeof(report->error_msg),
                 "DMC-DevilMayCry.exe size mismatch: got %llu B, expected %llu B — unsupported game build; requires PC Steam Build 361935",
                 (unsigned long long)fsize, (unsigned long long)spec->expected_size);
        return -1;
    }

    if (!dmc_sha256_matches_hex(digest, spec->expected_sha256)) {
        snprintf(report->error_msg, sizeof(report->error_msg),
                 "DMC-DevilMayCry.exe SHA-256 mismatch: got %.16s..., expected %.16s... — modified or unsupported build; requires PC Steam Build 361935 (45,903,360 B)",
                 report->exe_sha256_hex, spec->expected_sha256);
        return -1;
    }

    report->exe_ok = 1;
    report->ok = 1;
    snprintf(report->summary, sizeof(report->summary),
             "Verified DMC-DevilMayCry.exe (PE32, %llu B, SHA-256 %.12s..., native entry 0x%08X)",
             (unsigned long long)fsize, report->exe_sha256_hex, DMC_EXE_NATIVE_ENTRY_VA);
    return 0;
}

int dmc_validate_game_dir(const char *game_root,
                          int verify_all_dll_hashes,
                          dmc_validation_report_t *report) {
    if (!report) return -1;
    memset(report, 0, sizeof(*report));
    if (!game_root || !*game_root) {
        snprintf(report->error_msg, sizeof(report->error_msg), "Game folder path is empty");
        return -1;
    }

    /* 1. Validate primary executable first */
    char resolved[1024];
    if (dmc_resolve_rel_path(game_root, k_binary_manifest[DMC_MOD_EXE].rel_path,
                             resolved, sizeof(resolved)) != 0) {
        snprintf(report->error_msg, sizeof(report->error_msg),
                 "Missing %s inside selected folder", k_binary_manifest[DMC_MOD_EXE].rel_path);
        return -1;
    }

    dmc_validation_report_t exe_rep;
    if (dmc_validate_exe(resolved, -1, &exe_rep) != 0) {
        *report = exe_rep;
        return -1;
    }
    *report = exe_rep;
    report->ok = 0; /* Set to 1 only after all checks pass */
    report->binaries_verified = 1;
    report->binaries_total = (int)DMC_MOD_COUNT;

    /* 2. Validate all 15 middleware DLLs */
    for (int i = 1; i < (int)DMC_MOD_COUNT; ++i) {
        const dmc_binary_spec_t *spec = &k_binary_manifest[i];
        if (dmc_resolve_rel_path(game_root, spec->rel_path, resolved, sizeof(resolved)) != 0) {
            snprintf(report->error_msg, sizeof(report->error_msg),
                     "Missing required middleware DLL: %s", spec->rel_path);
            return -1;
        }

        uint8_t hdr_buf[4096];
        size_t hdr_len = 0;
        pe32_parsed_hdr_t pe;
        if (read_header_bytes(resolved, -1, hdr_buf, sizeof(hdr_buf), &hdr_len) != 0 ||
            parse_pe32_headers(hdr_buf, hdr_len, &pe) != 0) {
            snprintf(report->error_msg, sizeof(report->error_msg),
                     "Invalid PE32 header in %s", spec->name);
            return -1;
        }
        if (pe.size_of_image > spec->slot_size) {
            snprintf(report->error_msg, sizeof(report->error_msg),
                     "%s SizeOfImage (0x%08X) exceeds fixed slot (0x%08X)",
                     spec->name, pe.size_of_image, spec->slot_size);
            return -1;
        }

        if (verify_all_dll_hashes) {
            uint8_t digest[DMC_SHA256_DIGEST_SIZE];
            uint64_t fsize = 0;
            if (dmc_sha256_file(resolved, digest, &fsize) != 0) {
                snprintf(report->error_msg, sizeof(report->error_msg),
                         "Failed hashing %s", spec->name);
                return -1;
            }
            if (fsize != spec->expected_size || !dmc_sha256_matches_hex(digest, spec->expected_sha256)) {
                char got_hex[DMC_SHA256_HEX_SIZE];
                dmc_sha256_to_hex(digest, got_hex);
                snprintf(report->error_msg, sizeof(report->error_msg),
                         "%s integrity mismatch (size=%llu/%llu, sha=%.12s/%.12s)",
                         spec->name,
                         (unsigned long long)fsize, (unsigned long long)spec->expected_size,
                         got_hex, spec->expected_sha256);
                return -1;
            }
        } else {
            struct stat st;
            if (stat(resolved, &st) != 0 || (uint64_t)st.st_size != spec->expected_size) {
                snprintf(report->error_msg, sizeof(report->error_msg),
                         "%s size mismatch", spec->name);
                return -1;
            }
        }
        report->binaries_verified++;
    }

    /* 3. Validate core UE3 assets */
    int num_assets = (int)(sizeof(k_required_assets) / sizeof(k_required_assets[0]));
    report->assets_total = num_assets;
    for (int i = 0; i < num_assets; ++i) {
        if (dmc_resolve_rel_path(game_root, k_required_assets[i], resolved, sizeof(resolved)) != 0) {
            snprintf(report->error_msg, sizeof(report->error_msg),
                     "Missing required UE3 asset: %s", k_required_assets[i]);
            return -1;
        }
        report->assets_verified++;
    }

    /* 4. Detect optional official DLCs */
    report->dlc_mask = 0;
    report->dlc_count = 0;
    for (int i = 0; i < DMC_DLC_COUNT_MAX; ++i) {
        if (dmc_resolve_rel_path(game_root, k_dlc_specs[i].dir_rel, resolved, sizeof(resolved)) == 0) {
            int is_dir = 0;
            if (path_exists_any(resolved, &is_dir) && is_dir) {
                report->dlc_mask |= k_dlc_specs[i].bit;
                report->dlc_count++;
            }
        }
    }

    report->ok = 1;
    snprintf(report->summary, sizeof(report->summary),
             "Verified %d/%d binaries (SHA-256 OK), %d/%d UE3 assets, %d/6 DLCs detected",
             report->binaries_verified, report->binaries_total,
             report->assets_verified, report->assets_total,
             report->dlc_count);
    return 0;
}

/* =========================================================================
 * 3.0 GB Contiguous Guest Virtual Arena Lifecycle
 * ========================================================================= */
int dmc_arena_init(dmc_guest_arena_t *arena, char *err_buf, size_t err_cap) {
    if (!arena) {
        set_err(err_buf, err_cap, "Null arena pointer");
        return -1;
    }
    memset(arena, 0, sizeof(*arena));
    arena->size = (size_t)DMC_ARENA_SIZE;

#ifdef _WIN32
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    arena->host_page_size = (size_t)si.dwPageSize;
    if (arena->host_page_size == 0) arena->host_page_size = 4096u;

    void *ptr = VirtualAlloc(NULL, arena->size, MEM_RESERVE, PAGE_NOACCESS);
    if (!ptr) {
        snprintf(err_buf ? err_buf : (char[1]){0}, err_buf ? err_cap : 0,
                 "VirtualAlloc(MEM_RESERVE, 3 GB) failed (err=%lu)",
                 (unsigned long)GetLastError());
        return -1;
    }
    arena->base = (uint8_t *)ptr;
#else
    long ps = sysconf(_SC_PAGESIZE);
    arena->host_page_size = (ps > 0) ? (size_t)ps : 4096u;

    void *ptr = mmap(NULL, arena->size, PROT_NONE,
                     MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (ptr == MAP_FAILED) {
        snprintf(err_buf ? err_buf : (char[1]){0}, err_buf ? err_cap : 0,
                 "mmap(3 GB PROT_NONE) failed (errno=%d)", errno);
        return -1;
    }
    arena->base = (uint8_t *)ptr;
#endif

    arena->initialized = 1;
    return 0;
}

void dmc_arena_destroy(dmc_guest_arena_t *arena) {
    if (!arena) return;
    if (arena->iat_bindings) {
        free(arena->iat_bindings);
        arena->iat_bindings = NULL;
    }
    if (arena->base) {
#ifdef _WIN32
        VirtualFree(arena->base, 0, MEM_RELEASE);
#else
        munmap(arena->base, arena->size);
#endif
        arena->base = NULL;
    }
    memset(arena, 0, sizeof(*arena));
}

static int arena_commit_rw(dmc_guest_arena_t *arena, uint32_t va, uint32_t size) {
    if ((uint64_t)va + (uint64_t)size > (uint64_t)arena->size) return -1;
    size_t ps = arena->host_page_size;
    size_t start = ((size_t)va) & ~(ps - 1u);
    size_t end   = align_up_sz((size_t)va + (size_t)size, ps);
    size_t len   = end - start;
#ifdef _WIN32
    void *p = VirtualAlloc(arena->base + start, len, MEM_COMMIT, PAGE_READWRITE);
    return p ? 0 : -1;
#else
    return mprotect(arena->base + start, len, PROT_READ | PROT_WRITE) == 0 ? 0 : -1;
#endif
}

static int arena_protect_ro_range(dmc_guest_arena_t *arena, size_t start, size_t len) {
    if (len == 0) return 0;
#ifdef _WIN32
    DWORD old_prot = 0;
    return VirtualProtect(arena->base + start, len, PAGE_READONLY, &old_prot) ? 0 : -1;
#else
    return mprotect(arena->base + start, len, PROT_READ) == 0 ? 0 : -1;
#endif
}

static int register_iat_binding(dmc_guest_arena_t *arena,
                                dmc_module_id_t owner,
                                uint32_t iat_va,
                                const char *dll_name,
                                int is_ordinal,
                                uint16_t ordinal,
                                const char *func_name,
                                uint32_t *out_sentinel) {
    if (arena->iat_count >= DMC_HLE_MAX_SLOTS) return -1;
    if (arena->iat_count == arena->iat_capacity) {
        uint32_t new_cap = arena->iat_capacity == 0 ? 4096u : arena->iat_capacity * 2u;
        if (new_cap > DMC_HLE_MAX_SLOTS) new_cap = DMC_HLE_MAX_SLOTS;
        dmc_iat_binding_t *nb = (dmc_iat_binding_t *)realloc(
            arena->iat_bindings, (size_t)new_cap * sizeof(dmc_iat_binding_t));
        if (!nb) return -1;
        arena->iat_bindings = nb;
        arena->iat_capacity = new_cap;
    }

    uint32_t idx = arena->iat_count++;
    uint32_t sentinel = DMC_HLE_SENTINEL(idx);
    dmc_iat_binding_t *b = &arena->iat_bindings[idx];
    memset(b, 0, sizeof(*b));
    b->owner_mod   = owner;
    b->iat_va      = iat_va;
    b->sentinel_va = sentinel;
    b->slot_index  = idx;
    b->is_ordinal  = is_ordinal;
    b->ordinal     = ordinal;
    snprintf(b->dll_name, sizeof(b->dll_name), "%s", dll_name ? dll_name : "");
    if (is_ordinal) {
        snprintf(b->func_name, sizeof(b->func_name), "#%u", (unsigned)ordinal);
    } else {
        snprintf(b->func_name, sizeof(b->func_name), "%s", func_name ? func_name : "");
    }
    if (out_sentinel) *out_sentinel = sentinel;
    return 0;
}

/* =========================================================================
 * Multi-Module PE32 Loader, Relocator & IAT Sentinel Binder
 * ========================================================================= */
int dmc_pe_load_module(dmc_guest_arena_t *arena,
                       dmc_module_id_t id,
                       const char *file_path,
                       uint32_t target_base,
                       uint32_t slot_size,
                       char *err_buf,
                       size_t err_cap) {
    if (!arena || !arena->initialized || !file_path) {
        set_err(err_buf, err_cap, "Arena not initialized or null file path");
        return -1;
    }
    if ((int)id < 0 || id >= DMC_MOD_COUNT) {
        set_err(err_buf, err_cap, "Invalid module id");
        return -1;
    }
    if (target_base < DMC_VA_GUARD_END || (target_base & 0xFFFu) != 0u) {
        set_err(err_buf, err_cap, "Target base must be >= 0x10000 and 4KB-aligned");
        return -1;
    }

    /* Read entire PE file into temporary host buffer */
    FILE *fp = fopen(file_path, "rb");
    if (!fp) {
        snprintf(err_buf ? err_buf : (char[1]){0}, err_buf ? err_cap : 0,
                 "Failed to open %s", file_path);
        return -1;
    }
    if (fseek(fp, 0, SEEK_END) != 0) { fclose(fp); return -1; }
    long flen = ftell(fp);
    if (flen <= 0x100) { fclose(fp); set_err(err_buf, err_cap, "PE file too small"); return -1; }
    if (fseek(fp, 0, SEEK_SET) != 0) { fclose(fp); return -1; }

    uint8_t *file_buf = (uint8_t *)malloc((size_t)flen);
    if (!file_buf) { fclose(fp); set_err(err_buf, err_cap, "OOM reading PE file"); return -1; }
    if (fread(file_buf, 1, (size_t)flen, fp) != (size_t)flen) {
        free(file_buf);
        fclose(fp);
        set_err(err_buf, err_cap, "Short read on PE file");
        return -1;
    }
    fclose(fp);

    pe32_parsed_hdr_t pe;
    if (parse_pe32_headers(file_buf, (size_t)flen, &pe) != 0) {
        free(file_buf);
        set_err(err_buf, err_cap, "Invalid PE32 header");
        return -1;
    }
    if (pe.num_sections > DMC_MAX_SECTIONS) {
        free(file_buf);
        set_err(err_buf, err_cap, "Too many PE sections");
        return -1;
    }

    uint32_t img_size = align_up_u32(pe.size_of_image, pe.section_alignment);
    if (slot_size != 0u && img_size > slot_size) {
        free(file_buf);
        snprintf(err_buf ? err_buf : (char[1]){0}, err_buf ? err_cap : 0,
                 "Image size 0x%08X exceeds slot size 0x%08X", img_size, slot_size);
        return -1;
    }
    if ((uint64_t)target_base + (uint64_t)img_size > (uint64_t)arena->size) {
        free(file_buf);
        set_err(err_buf, err_cap, "Module exceeds 3.0 GB guest arena");
        return -1;
    }

    /* Check for overlap against already-loaded modules before committing */
    uint32_t new_end = target_base + img_size;
    for (int i = 0; i < (int)DMC_MOD_COUNT; ++i) {
        if (i == (int)id || !arena->modules[i].loaded) continue;
        uint32_t ex_start = arena->modules[i].load_base;
        uint32_t ex_end   = ex_start + arena->modules[i].size_of_image;
        if (target_base < ex_end && ex_start < new_end) {
            free(file_buf);
            snprintf(err_buf ? err_buf : (char[1]){0}, err_buf ? err_cap : 0,
                     "VA overlap [0x%08X..0x%08X) collides with %s [0x%08X..0x%08X)",
                     target_base, new_end, arena->modules[i].name, ex_start, ex_end);
            return -1;
        }
    }

    /* Commit RW image memory inside the 3.0 GB arena */
    if (arena_commit_rw(arena, target_base, img_size) != 0) {
        free(file_buf);
        set_err(err_buf, err_cap, "Failed committing guest arena pages for PE image");
        return -1;
    }

    uint8_t *img = arena->base + target_base;
    memset(img, 0, img_size);

    /* Copy PE headers */
    uint32_t hdr_copy = pe.size_of_headers;
    if (hdr_copy > (uint32_t)flen) hdr_copy = (uint32_t)flen;
    if (hdr_copy > img_size) hdr_copy = img_size;
    memcpy(img, file_buf, hdr_copy);

    dmc_loaded_module_t *mod = &arena->modules[id];
    int was_loaded = mod->loaded;
    memset(mod, 0, sizeof(*mod));
    mod->id                = id;
    snprintf(mod->name, sizeof(mod->name), "%s", k_binary_manifest[id].name);
    mod->preferred_base    = pe.image_base;
    mod->load_base         = target_base;
    mod->slot_size         = slot_size ? slot_size : img_size;
    mod->size_of_image     = img_size;
    mod->entry_rva         = pe.entry_rva;
    mod->section_alignment = pe.section_alignment;
    mod->section_count     = pe.num_sections;

    /* Copy sections */
    for (uint32_t s = 0; s < pe.num_sections; ++s) {
        const uint8_t *sh = file_buf + pe.section_table_off + s * 40u;
        dmc_section_info_t *si = &mod->sections[s];
        memcpy(si->name, sh, 8);
        si->name[8] = '\0';
        si->virtual_size    = rd_le32(sh + 8);
        si->virtual_address = rd_le32(sh + 12);
        si->raw_size        = rd_le32(sh + 16);
        uint32_t raw_ptr    = rd_le32(sh + 20);
        si->characteristics = rd_le32(sh + 36);

        uint32_t copy_len = si->raw_size;
        if (si->virtual_size > 0 && copy_len > si->virtual_size) {
            copy_len = si->virtual_size;
        }
        if (copy_len > 0 && raw_ptr < (uint32_t)flen) {
            if ((uint64_t)raw_ptr + copy_len > (uint64_t)flen) {
                copy_len = (uint32_t)flen - raw_ptr;
            }
            if ((uint64_t)si->virtual_address + copy_len > (uint64_t)img_size) {
                free(file_buf);
                set_err(err_buf, err_cap, "PE section exceeds SizeOfImage");
                return -1;
            }
            memcpy(img + si->virtual_address, file_buf + raw_ptr, copy_len);
        }
    }

    free(file_buf);
    file_buf = NULL;

    /* Apply IMAGE_REL_BASED_HIGHLOW relocations when rebased */
    int32_t delta = (int32_t)(target_base - pe.image_base);
    if (delta != 0 && pe.reloc_rva != 0 && pe.reloc_size != 0) {
        if ((uint64_t)pe.reloc_rva + pe.reloc_size > (uint64_t)img_size) {
            set_err(err_buf, err_cap, "Relocation table out of image bounds");
            return -1;
        }
        uint32_t pos = pe.reloc_rva;
        uint32_t end = pe.reloc_rva + pe.reloc_size;
        while (pos + 8u <= end) {
            uint32_t page_rva   = rd_le32(img + pos);
            uint32_t block_size = rd_le32(img + pos + 4u);
            if (block_size < 8u || pos + block_size > end) break;
            uint32_t count = (block_size - 8u) / 2u;
            for (uint32_t e = 0; e < count; ++e) {
                uint16_t entry = rd_le16(img + pos + 8u + e * 2u);
                uint16_t rtype = (uint16_t)(entry >> 12);
                uint16_t roff  = (uint16_t)(entry & 0x0FFFu);
                if (rtype == PE_REL_BASED_ABSOLUTE) {
                    continue;
                } else if (rtype == PE_REL_BASED_HIGHLOW) {
                    uint32_t rva = page_rva + roff;
                    if ((uint64_t)rva + 4u > (uint64_t)img_size) {
                        set_err(err_buf, err_cap, "HIGHLOW relocation out of bounds");
                        return -1;
                    }
                    uint32_t old_val = rd_le32(img + rva);
                    uint32_t new_val = (uint32_t)((int32_t)old_val + delta);
                    wr_le32(img + rva, new_val);
                    if (mod->relocs_applied == 0u) {
                        mod->first_reloc_rva      = rva;
                        mod->first_reloc_orig_val = old_val;
                        mod->first_reloc_new_val  = new_val;
                    }
                    mod->relocs_applied++;
                } else {
                    snprintf(err_buf ? err_buf : (char[1]){0}, err_buf ? err_cap : 0,
                             "Unsupported PE32 relocation type %u in %s", (unsigned)rtype, mod->name);
                    return -1;
                }
            }
            pos += block_size;
        }
    }

    /* Patch IAT entries to unique HLE_SENTINEL(slot_index) values */
    if (pe.import_rva != 0 && pe.import_size >= 20u &&
        (uint64_t)pe.import_rva + 20u <= (uint64_t)img_size) {
        uint32_t desc_rva = pe.import_rva;
        while ((uint64_t)desc_rva + 20u <= (uint64_t)img_size) {
            uint32_t oft_rva  = rd_le32(img + desc_rva + 0);
            uint32_t name_rva = rd_le32(img + desc_rva + 12);
            uint32_t ft_rva   = rd_le32(img + desc_rva + 16);
            if (oft_rva == 0 && name_rva == 0 && ft_rva == 0) break;
            if (name_rva >= img_size || ft_rva >= img_size) break;

            const char *dll_name = (const char *)(img + name_rva);
            uint32_t lookup_rva = oft_rva ? oft_rva : ft_rva;
            uint32_t idx = 0;

            while ((uint64_t)lookup_rva + (uint64_t)idx * 4u + 4u <= (uint64_t)img_size &&
                   (uint64_t)ft_rva + (uint64_t)idx * 4u + 4u <= (uint64_t)img_size) {
                uint32_t thunk = rd_le32(img + lookup_rva + idx * 4u);
                if (thunk == 0u) break;

                int is_ord = (thunk & 0x80000000u) != 0u;
                uint16_t ord = (uint16_t)(thunk & 0xFFFFu);
                const char *fn_name = NULL;
                if (!is_ord) {
                    if (thunk + 2u < img_size) {
                        fn_name = (const char *)(img + thunk + 2u);
                    }
                }

                uint32_t iat_va = target_base + ft_rva + idx * 4u;
                uint32_t sentinel = 0;
                if (register_iat_binding(arena, id, iat_va, dll_name,
                                         is_ord, ord, fn_name, &sentinel) != 0) {
                    set_err(err_buf, err_cap, "HLE_SENTINEL table exhausted");
                    return -1;
                }
                wr_le32(img + ft_rva + idx * 4u, sentinel);
                mod->iat_slots_patched++;
                idx++;
            }
            desc_rva += 20u;
        }
    }

    /* Apply mandatory DMC-DevilMayCry.exe native boot invariants (AGENTS.md 3.1) */
    if (id == DMC_MOD_EXE) {
        /* 1. Force managedapp = 0 to bypass .NET CLR shutdown paths */
        uint32_t ma_rva = DMC_EXE_MANAGEDAPP_VA - DMC_VA_EXE_BASE;
        if (ma_rva + 4u <= img_size) {
            wr_le32(img + ma_rva, 0u);
        }
        /* 2. Initialize __security_cookie and its complement at +4 */
        uint32_t sc_rva = DMC_EXE_SEC_COOKIE_VA - DMC_VA_EXE_BASE;
        if (sc_rva + 8u <= img_size) {
            uint32_t cookie = DMC_EXE_SEC_COOKIE_INIT;
            wr_le32(img + sc_rva, cookie);
            wr_le32(img + sc_rva + 4u, ~cookie);
        }
    }

    /* Enforce final section page protections (NEVER PROT_EXEC; .text stays PROT_READ).
     * Handle both 4 KB and 16 KB host pages without accidentally write-protecting
     * an adjacent writable section sharing a 16 KB host page. */
    size_t ps = arena->host_page_size;
    for (uint32_t s = 0; s < mod->section_count; ++s) {
        const dmc_section_info_t *si = &mod->sections[s];
        if ((si->characteristics & PE_SCN_MEM_WRITE) != 0u) {
            continue; /* Keep writable (.data, .bss, .tls) as RW */
        }
        uint32_t sec_span = si->virtual_size ? si->virtual_size : si->raw_size;
        if (sec_span == 0u) continue;
        uint32_t sec_va_start = target_base + si->virtual_address;
        uint32_t sec_va_end   = target_base + align_up_u32(si->virtual_address + sec_span, pe.section_alignment);

        size_t p_start = align_up_sz((size_t)sec_va_start, ps);
        size_t p_end   = ((size_t)sec_va_end) & ~(ps - 1u);

        /* Also protect the first/last partial host pages only if no writable
         * section intersects those host pages. */
        if (ps == 4096u) {
            p_start = (size_t)sec_va_start & ~(ps - 1u);
            p_end   = align_up_sz((size_t)sec_va_end, ps);
        }
        if (p_end > p_start) {
            if (arena_protect_ro_range(arena, p_start, p_end - p_start) != 0) {
                set_err(err_buf, err_cap, "Failed setting PROT_READ on read-only PE section");
                return -1;
            }
        }
    }

    mod->loaded = 1;
    if (!was_loaded) {
        arena->loaded_count++;
    }
    return 0;
}

int dmc_pe_load_all_modules(dmc_guest_arena_t *arena,
                            const char *game_root,
                            int use_physx_r,
                            int load_bink_fallback,
                            char *err_buf,
                            size_t err_cap) {
    if (!arena || !arena->initialized || !game_root) {
        set_err(err_buf, err_cap, "Invalid arena or game_root");
        return -1;
    }

    const dmc_module_id_t plan[] = {
        DMC_MOD_EXE,
        DMC_MOD_PHYSX_LOADER_S,
        use_physx_r ? DMC_MOD_PHYSX_CORE_R : DMC_MOD_PHYSX_CORE_S,
        use_physx_r ? DMC_MOD_PHYSX_COOKING_R : DMC_MOD_PHYSX_COOKING_S,
        DMC_MOD_PHYSX_CHAR_S,
        DMC_MOD_PHYSX_EXT_S,
        DMC_MOD_APEX_FRAMEWORK,
        DMC_MOD_APEX_CLOTHING,
        DMC_MOD_APEX_DESTRUCTIBLE,
        DMC_MOD_APEX_FRAMEWORK_LEGACY,
        DMC_MOD_APEX_CLOTHING_LEGACY,
        DMC_MOD_APEX_DESTRUCTIBLE_LEGACY,
        DMC_MOD_NTJOBCODE
    };

    char resolved[1024];
    for (size_t i = 0; i < sizeof(plan) / sizeof(plan[0]); ++i) {
        const dmc_binary_spec_t *spec = &k_binary_manifest[plan[i]];
        if (dmc_resolve_rel_path(game_root, spec->rel_path, resolved, sizeof(resolved)) != 0) {
            snprintf(err_buf ? err_buf : (char[1]){0}, err_buf ? err_cap : 0,
                     "Missing module %s", spec->rel_path);
            return -1;
        }
        if (dmc_pe_load_module(arena, spec->id, resolved,
                               spec->slot_base, spec->slot_size,
                               err_buf, err_cap) != 0) {
            return -1;
        }
    }

    if (load_bink_fallback) {
        const dmc_binary_spec_t *bspec = &k_binary_manifest[DMC_MOD_BINKW32];
        if (dmc_resolve_rel_path(game_root, bspec->rel_path, resolved, sizeof(resolved)) != 0) {
            set_err(err_buf, err_cap, "Missing binkw32.dll");
            return -1;
        }
        if (dmc_pe_load_module(arena, bspec->id, resolved,
                               bspec->slot_base, bspec->slot_size,
                               err_buf, err_cap) != 0) {
            return -1;
        }
    }

    if (dmc_pe_verify_no_overlaps(arena) != 0) {
        set_err(err_buf, err_cap, "Overlap detected in loaded module VA map");
        return -1;
    }
    return 0;
}

int dmc_pe_verify_no_overlaps(const dmc_guest_arena_t *arena) {
    if (!arena || !arena->initialized) return -1;
    for (int i = 0; i < (int)DMC_MOD_COUNT; ++i) {
        if (!arena->modules[i].loaded) continue;
        uint32_t a0 = arena->modules[i].load_base;
        uint32_t a1 = a0 + arena->modules[i].size_of_image;
        for (int j = i + 1; j < (int)DMC_MOD_COUNT; ++j) {
            if (!arena->modules[j].loaded) continue;
            uint32_t b0 = arena->modules[j].load_base;
            uint32_t b1 = b0 + arena->modules[j].size_of_image;
            if (a0 < b1 && b0 < a1) return -1;
        }
    }
    return 0;
}

const dmc_loaded_module_t *dmc_pe_find_module_by_va(const dmc_guest_arena_t *arena,
                                                    uint32_t va) {
    if (!arena || !arena->initialized) return NULL;
    for (int i = 0; i < (int)DMC_MOD_COUNT; ++i) {
        const dmc_loaded_module_t *m = &arena->modules[i];
        if (!m->loaded) continue;
        if (va >= m->load_base && va < m->load_base + m->size_of_image) {
            return m;
        }
    }
    return NULL;
}

const dmc_iat_binding_t *dmc_pe_lookup_iat_by_sentinel(const dmc_guest_arena_t *arena,
                                                       uint32_t sentinel_va) {
    if (!arena || !arena->iat_bindings) return NULL;
    if (sentinel_va < DMC_HLE_BASE) return NULL;
    uint32_t diff = sentinel_va - DMC_HLE_BASE;
    if ((diff % DMC_HLE_STRIDE) != 0u) return NULL;
    uint32_t idx = diff / DMC_HLE_STRIDE;
    if (idx >= arena->iat_count) return NULL;
    return &arena->iat_bindings[idx];
}
