/*
 * shims/steam_api_hle.c — Clean-Room Offline Steamworks HLE (21 steam_api.dll imports
 * + 32-bit guest ISteam* COM proxies with 6-DLC folder detection, AGENTS.md 1 & 2).
 * NEVER loads or disassembles the shipped unofficial steam_api.dll!
 */
#define _CRT_SECURE_NO_WARNINGS
#include "hle_bridge32.h"

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

/* DmC: Devil May Cry Steam AppIDs */
#define DMC_BASE_APPID            220440u
#define DMC_DLC_VERGIL_APPID      223793u
#define DMC_DLC_BLOODY_APPID      223792u
#define DMC_DLC_COSTUME_APPID     223791u
#define DMC_DLC_WEAPONS_APPID     223790u

/* Steamworks SDK 1.20 Callback IDs */
#define STEAM_CB_USER_STATS_RECEIVED 0x44D /* 1101 */
#define STEAM_CB_USER_STATS_STORED   0x44E /* 1102 */

#define STEAM_MAX_CALLBACKS       64u
#define STEAM_MAX_CALL_RESULTS    128u
#define STEAM_MAX_PENDING_EVENTS  64u

/* Offline leaderboards: CallResults that complete with a real payload (bIOFailure=0).
 * DmC's find handler (0x01804C40) skips its queued score writes when bIOFailure=1, which
 * left the Mission Complete screen stuck on "Submitting score" forever. */
#define STEAM_CB_LEADERBOARD_FIND_RESULT    0x450 /* 1104 LeaderboardFindResult_t */
#define STEAM_CB_LEADERBOARD_SCORE_UPLOADED 0x452 /* 1106 LeaderboardScoreUploaded_t */
#define STEAM_MAX_LEADERBOARDS    64u
#define STEAM_LB_NAME_MAX         128u
#define STEAM_LB_HANDLE_BASE      0x10000ULL
#define STEAM_MAX_CR_PAYLOADS     64u
#define STEAM_CR_PAYLOAD_MAX      32u

typedef struct {
    uint32_t cb_va;
    int32_t  i_callback;
} steam_cb_entry_t;

typedef struct {
    uint32_t cb_va;
    uint64_t handle;
    uint32_t gen;
} steam_cr_entry_t;

typedef struct {
    int32_t  i_callback;
    uint32_t size;
    uint32_t gen;
    uint8_t  data[64];
} steam_ev_entry_t;

static uint32_t g_steam_apps_va     = 0u;
static uint32_t g_steam_user_va     = 0u;
static uint32_t g_steam_friends_va  = 0u;
static uint32_t g_steam_stats_va    = 0u;
static uint32_t g_steam_storage_va  = 0u;
static uint32_t g_steam_utils_va    = 0u;
static uint32_t g_steam_mm_va       = 0u;
static uint32_t g_steam_gs_va       = 0u;
static uint32_t g_steam_gs_stats_va = 0u;
static uint32_t g_str_english_va    = 0u;
static uint32_t g_str_dante_va      = 0u;
static uint32_t g_str_us_va         = 0u;
static uint32_t g_str_empty_va      = 0u;
static uint32_t g_rs_name_va        = 0u;
static uint32_t g_cb_param_va       = 0u;
static uint32_t g_dlc_mask          = 0u;

typedef struct {
    uint64_t handle;
    uint32_t size;
    uint8_t  data[STEAM_CR_PAYLOAD_MAX];
} steam_cr_payload_t;

static steam_cr_payload_t g_cr_payloads[STEAM_MAX_CR_PAYLOADS];
static uint32_t           g_cr_payload_count = 0u;
static uint32_t           g_lb_names_va = 0u;   /* STEAM_MAX_LEADERBOARDS x STEAM_LB_NAME_MAX guest chars */
static uint32_t           g_lb_count = 0u;
static int32_t            g_lb_sort[STEAM_MAX_LEADERBOARDS];
static int32_t            g_lb_display[STEAM_MAX_LEADERBOARDS];

static uint64_t         g_next_api_call = 1ULL;
static steam_cb_entry_t g_callbacks[STEAM_MAX_CALLBACKS];
static uint32_t         g_cb_count = 0u;
static steam_cr_entry_t g_call_results[STEAM_MAX_CALL_RESULTS];
static uint32_t         g_cr_count = 0u;
static steam_ev_entry_t g_pending_events[STEAM_MAX_PENDING_EVENTS];
static uint32_t         g_ev_count = 0u;
static uint32_t         g_cb_gen = 0u;
static int              g_in_run_callbacks = 0;

static uint64_t steam_alloc_api_call(void) {
    uint64_t h = g_next_api_call++;
    if (h == 0ULL) h = g_next_api_call++;
    return h;
}

static void steam_enqueue_event(int32_t i_cb, const void *data, uint32_t sz) {
    if (g_ev_count >= STEAM_MAX_PENDING_EVENTS || sz > 64u) return;
    steam_ev_entry_t *e = &g_pending_events[g_ev_count++];
    e->i_callback = i_cb;
    e->size = sz;
    e->gen = g_cb_gen;
    memset(e->data, 0, sizeof(e->data));
    if (data && sz > 0u) memcpy(e->data, data, sz);
}

static int steam_valid_guest_ptr(uint32_t va) {
    return (va >= 0x00400000u && va < 0xC0000000u) ? 1 : 0;
}

static void steam_set_cr_payload(uint64_t h, const void *data, uint32_t sz) {
    if (h == 0ULL || sz == 0u || sz > STEAM_CR_PAYLOAD_MAX) return;
    if (g_cr_payload_count >= STEAM_MAX_CR_PAYLOADS) {
        /* drop the oldest (its CallResult was never registered) */
        for (uint32_t j = 0; j + 1u < g_cr_payload_count; ++j) g_cr_payloads[j] = g_cr_payloads[j + 1u];
        g_cr_payload_count--;
    }
    steam_cr_payload_t *p = &g_cr_payloads[g_cr_payload_count++];
    p->handle = h;
    p->size = sz;
    memset(p->data, 0, sizeof(p->data));
    memcpy(p->data, data, sz);
}

static int steam_take_cr_payload(uint64_t h, uint8_t *out, uint32_t *out_sz) {
    for (uint32_t i = 0; i < g_cr_payload_count; ++i) {
        if (g_cr_payloads[i].handle != h) continue;
        memcpy(out, g_cr_payloads[i].data, STEAM_CR_PAYLOAD_MAX);
        *out_sz = g_cr_payloads[i].size;
        for (uint32_t j = i; j + 1u < g_cr_payload_count; ++j) g_cr_payloads[j] = g_cr_payloads[j + 1u];
        g_cr_payload_count--;
        return 1;
    }
    return 0;
}

/* Index of a leaderboard by exact name (Steam names are case-sensitive); creates it if asked. */
static int steam_lb_index(uint32_t name_va, int32_t sort, int32_t display) {
    if (!g_lb_names_va || !steam_valid_guest_ptr(name_va)) return -1;
    char name[STEAM_LB_NAME_MAX];
    size_t n = 0;
    const uint8_t *src = (const uint8_t *)guest_ptr(name_va);
    while (n < STEAM_LB_NAME_MAX - 1u && src[n] != 0u) { name[n] = (char)src[n]; n++; }
    if (n == 0u || src[n] != 0u) return -1;            /* empty or over-long name */
    name[n] = '\0';
    for (uint32_t i = 0; i < g_lb_count; ++i) {
        if (strcmp((const char *)guest_ptr(g_lb_names_va + i * STEAM_LB_NAME_MAX), name) == 0) {
            if (sort > 0) g_lb_sort[i] = sort;
            if (display > 0) g_lb_display[i] = display;
            return (int)i;
        }
    }
    if (g_lb_count >= STEAM_MAX_LEADERBOARDS) return -1;
    uint32_t idx = g_lb_count++;
    memcpy(guest_ptr(g_lb_names_va + idx * STEAM_LB_NAME_MAX), name, n + 1u);
    g_lb_sort[idx] = sort > 0 ? sort : 2;          /* k_ELeaderboardSortMethodDescending */
    g_lb_display[idx] = display > 0 ? display : 1; /* k_ELeaderboardDisplayTypeNumeric */
    return (int)idx;
}

static int steam_lb_from_handle(uint64_t h) {
    if (h < STEAM_LB_HANDLE_BASE || h >= STEAM_LB_HANDLE_BASE + g_lb_count) return -1;
    return (int)(h - STEAM_LB_HANDLE_BASE);
}

static void steam_invoke_thiscall(CPU *c, uint32_t fn_va, uint32_t this_va,
                                  const uint32_t *args, uint32_t nargs) {
    uint32_t s_esp = c->esp;
    uint32_t s_ebx = c->ebx;
    uint32_t s_esi = c->esi;
    uint32_t s_edi = c->edi;
    uint32_t s_ebp = c->ebp;
    uint32_t s_eax = c->eax;
    uint32_t s_ecx = c->ecx;
    uint32_t s_edx = c->edx;

    c->ecx = this_va;
    for (int i = (int)nargs - 1; i >= 0; --i) {
        push32(c, args[i]);
    }
    push32(c, DMC_EH_FUNCLET_RET_VA);
    dispatch(c, fn_va);

    c->esp = s_esp;
    c->ebx = s_ebx;
    c->esi = s_esi;
    c->edi = s_edi;
    c->ebp = s_ebp;
    c->eax = s_eax;
    c->ecx = s_ecx;
    c->edx = s_edx;
}

static void detect_dlc_folders(void) {
    dmc_hle_env_t *env = dmc_hle_env();
    if (env->host_ctx && env->host_ctx->last_report.dlc_mask != 0u) {
        g_dlc_mask = env->host_ctx->last_report.dlc_mask;
        return;
    }
    static const char *const k_dlcs[6] = {
        "DevilGame/Published/Content/DLCVergilsDownfall",
        "DevilGame/Published/Content/DLCBloodyPalace",
        "DevilGame/Published/Content/DLCDanteOriginal",
        "DevilGame/Published/Content/DLCWeaponsBone",
        "DevilGame/Published/Content/DLCWeaponsSamurai",
        "DevilGame/Published/Content/DLCWeaponsGold",
    };
    g_dlc_mask = 0u;
    for (int i = 0; i < 6; ++i) {
        char p[1024];
        if (dmc_resolve_rel_path(env->game_dir, k_dlcs[i], p, sizeof(p)) == 0) {
            g_dlc_mask |= (1u << i);
        }
    }
}

/* Generic __thiscall stubs for Steam C++ interface methods (exact stack-pop dword counts!) */
static inline void st_ret64(CPU *c, uint32_t nargs, uint64_t val) {
    c->edx = (uint32_t)(val >> 32);
    hle_ret_thiscall(c, nargs, (uint32_t)(val & 0xFFFFFFFFu));
}
static void st_t0_0(CPU *c) { hle_ret_thiscall(c, 0u, 0u); }
static void st_t0_1(CPU *c) { hle_ret_thiscall(c, 0u, 1u); }
static void st_t1_0(CPU *c) { hle_ret_thiscall(c, 1u, 0u); }
static void st_t1_1(CPU *c) { hle_ret_thiscall(c, 1u, 1u); }
static void st_t2_0(CPU *c) { hle_ret_thiscall(c, 2u, 0u); }
static void st_t2_1(CPU *c) { hle_ret_thiscall(c, 2u, 1u); }
static void st_t3_0(CPU *c) { hle_ret_thiscall(c, 3u, 0u); }
static void st_t4_0(CPU *c) { hle_ret_thiscall(c, 4u, 0u); }
static void st_t4_1(CPU *c) { hle_ret_thiscall(c, 4u, 1u); }
static void st_t5_0(CPU *c) { hle_ret_thiscall(c, 5u, 0u); }
static void st_t6_0(CPU *c) { hle_ret_thiscall(c, 6u, 0u); }
static void st_t7_0(CPU *c) { hle_ret_thiscall(c, 7u, 0u); }
static void st_t9_0(CPU *c) { hle_ret_thiscall(c, 9u, 0u); }

/* 64-bit SteamAPICall_t stubs returning unique non-zero handles (completed with bIOFailure=1 in SteamAPI_RunCallbacks) */
static void st_t0_0_u64(CPU *c) { st_ret64(c, 0u, steam_alloc_api_call()); }
static void st_t1_0_u64(CPU *c) { st_ret64(c, 1u, steam_alloc_api_call()); }
static void st_t2_0_u64(CPU *c) { st_ret64(c, 2u, steam_alloc_api_call()); }
static void st_t4_0_u64(CPU *c) { st_ret64(c, 4u, steam_alloc_api_call()); }
static void st_t5_0_u64(CPU *c) { st_ret64(c, 5u, steam_alloc_api_call()); }

/* Non-NULL empty const char* stubs (UE3 FUTF8ToTCHAR dereferences result directly) */
static void st_t1_empty_str(CPU *c) { hle_ret_thiscall(c, 1u, g_str_empty_va); }
static void st_t2_empty_str(CPU *c) { hle_ret_thiscall(c, 2u, g_str_empty_va); }
static void st_t3_empty_str(CPU *c) { hle_ret_thiscall(c, 3u, g_str_empty_va); }

/* Hidden-pointer 8-byte CSteamID struct return stubs (MSVC x86 __thiscall sret in arg1) */
static void st_t1_sret_zero64(CPU *c) {
    uint32_t out = hle_arg(c, 1u);
    if (out) wr64(out, 0ULL);
    hle_ret_thiscall(c, 1u, out);
}
static void st_t2_sret_zero64(CPU *c) {
    uint32_t out = hle_arg(c, 1u);
    if (out) wr64(out, 0ULL);
    hle_ret_thiscall(c, 2u, out);
}
static void st_t3_sret_zero64(CPU *c) {
    uint32_t out = hle_arg(c, 1u);
    if (out) wr64(out, 0ULL);
    hle_ret_thiscall(c, 3u, out);
}
static void st_t4_sret_zero64(CPU *c) {
    uint32_t out = hle_arg(c, 1u);
    if (out) wr64(out, 0ULL);
    hle_ret_thiscall(c, 4u, out);
}

/* ---- ISteamApps ---- */
static void apps_GetLang(CPU *c) { hle_ret_thiscall(c, 0, g_str_english_va); }
static void apps_BIsSubscribedApp(CPU *c) {
    uint32_t id = hle_arg(c, 1);
    uint32_t yes = (id == DMC_BASE_APPID || id == DMC_DLC_VERGIL_APPID ||
                    id == DMC_DLC_BLOODY_APPID || id == DMC_DLC_COSTUME_APPID ||
                    id == DMC_DLC_WEAPONS_APPID || g_dlc_mask != 0u) ? 1u : 0u;
    hle_ret_thiscall(c, 1, yes);
}
static void apps_BIsDlcInstalled(CPU *c) {
    uint32_t id = hle_arg(c, 1);
    uint32_t yes = 0u;
    if (id == DMC_DLC_VERGIL_APPID)       yes = (g_dlc_mask & DMC_DLC_VERGILS_DOWNFALL) ? 1u : 0u;
    else if (id == DMC_DLC_BLOODY_APPID)  yes = (g_dlc_mask & DMC_DLC_BLOODY_PALACE) ? 1u : 0u;
    else if (id == DMC_DLC_COSTUME_APPID) yes = (g_dlc_mask & DMC_DLC_DANTE_ORIGINAL) ? 1u : 0u;
    else if (id == DMC_DLC_WEAPONS_APPID) yes = (g_dlc_mask & (DMC_DLC_WEAPONS_BONE | DMC_DLC_WEAPONS_SAMURAI | DMC_DLC_WEAPONS_GOLD)) ? 1u : 0u;
    else yes = (g_dlc_mask != 0u) ? 1u : 0u;
    hle_ret_thiscall(c, 1, yes);
}

/* ---- ISteamUser ---- */
static void user_GetSteamID(CPU *c) {
    /* MSVC x86 __thiscall returning 8-byte CSteamID struct uses hidden ptr in arg1! */
    uint32_t out = hle_arg(c, 1);
    if (out) wr64(out, 0x0110000100001234ULL);
    hle_ret_thiscall(c, 1, out);
}

/* ---- ISteamFriends ---- */
static void friends_GetPersonaName(CPU *c)       { hle_ret_thiscall(c, 0u, g_str_dante_va); }
static void friends_GetFriendPersonaName(CPU *c) { hle_ret_thiscall(c, 2u, g_str_dante_va); }

/* ---- ISteamUserStats ---- */
static void stats_RequestCurrentStats(CPU *c) {
    /* UserStatsReceived_t (24 B, #pragma pack(8)): +0 gameID(u64), +8 eResult(1=OK), +16 steamID(u64) */
    uint8_t ev[24];
    memset(ev, 0, sizeof(ev));
    uint64_t gid = (uint64_t)DMC_BASE_APPID;
    uint32_t res = 1u; /* k_EResultOK */
    uint64_t sid = 0x0110000100001234ULL;
    memcpy(ev + 0,  &gid, 8);
    memcpy(ev + 8,  &res, 4);
    memcpy(ev + 16, &sid, 8);
    steam_enqueue_event(STEAM_CB_USER_STATS_RECEIVED, ev, sizeof(ev));
    hle_ret_thiscall(c, 0u, 1u);
}
static void stats_StoreStats(CPU *c) {
    /* UserStatsStored_t (16 B): +0 gameID(u64), +8 eResult(1=OK) */
    uint8_t ev[16];
    memset(ev, 0, sizeof(ev));
    uint64_t gid = (uint64_t)DMC_BASE_APPID;
    uint32_t res = 1u; /* k_EResultOK */
    memcpy(ev + 0, &gid, 8);
    memcpy(ev + 8, &res, 4);
    steam_enqueue_event(STEAM_CB_USER_STATS_STORED, ev, sizeof(ev));
    hle_ret_thiscall(c, 0u, 1u);
}
/* LeaderboardFindResult_t (16 B, pack 8): +0 SteamLeaderboard_t, +8 bLeaderboardFound */
static void stats_find_lb_common(CPU *c, uint32_t nargs, int32_t sort, int32_t display) {
    uint32_t name_va = hle_arg(c, 1u);
    uint64_t h = steam_alloc_api_call();
    int idx = steam_lb_index(name_va, sort, display);
    if (idx >= 0) {
        uint8_t r[16];
        memset(r, 0, sizeof(r));
        uint64_t lb = STEAM_LB_HANDLE_BASE + (uint64_t)idx;
        memcpy(r + 0, &lb, 8);
        r[8] = 1u;
        steam_set_cr_payload(h, r, sizeof(r));
        dmc_hle_log("STEAM_LB", "Find%sLeaderboard('%s') -> lb=%llu call=%llu",
                    nargs == 3u ? "OrCreate" : "", (const char *)guest_ptr(g_lb_names_va + (uint32_t)idx * STEAM_LB_NAME_MAX),
                    (unsigned long long)lb, (unsigned long long)h);
    }
    st_ret64(c, nargs, h);
}
static void stats_FindOrCreateLeaderboard(CPU *c) {
    stats_find_lb_common(c, 3u, (int32_t)hle_arg(c, 2u), (int32_t)hle_arg(c, 3u));
}
static void stats_FindLeaderboard(CPU *c) {
    stats_find_lb_common(c, 1u, 0, 0);
}
static void stats_GetLeaderboardName(CPU *c) {
    uint64_t lb = (uint64_t)hle_arg(c, 1u) | ((uint64_t)hle_arg(c, 2u) << 32);
    int idx = steam_lb_from_handle(lb);
    hle_ret_thiscall(c, 2u, idx >= 0 ? g_lb_names_va + (uint32_t)idx * STEAM_LB_NAME_MAX : g_str_empty_va);
}
static void stats_GetLeaderboardSortMethod(CPU *c) {
    int idx = steam_lb_from_handle((uint64_t)hle_arg(c, 1u) | ((uint64_t)hle_arg(c, 2u) << 32));
    hle_ret_thiscall(c, 2u, idx >= 0 ? (uint32_t)g_lb_sort[idx] : 0u);
}
static void stats_GetLeaderboardDisplayType(CPU *c) {
    int idx = steam_lb_from_handle((uint64_t)hle_arg(c, 1u) | ((uint64_t)hle_arg(c, 2u) << 32));
    hle_ret_thiscall(c, 2u, idx >= 0 ? (uint32_t)g_lb_display[idx] : 0u);
}
/* UploadLeaderboardScore(lb64, eMethod, nScore, pDetails, cDetails) ->
 * LeaderboardScoreUploaded_t (32 B, pack 8): +0 bSuccess, +8 hLeaderboard, +16 nScore,
 * +20 bScoreChanged, +24 nGlobalRankNew, +28 nGlobalRankPrevious */
static void stats_UploadLeaderboardScore(CPU *c) {
    uint64_t lb = (uint64_t)hle_arg(c, 1u) | ((uint64_t)hle_arg(c, 2u) << 32);
    int32_t score = (int32_t)hle_arg(c, 4u);
    uint64_t h = steam_alloc_api_call();
    if (steam_lb_from_handle(lb) >= 0) {
        uint8_t r[32];
        memset(r, 0, sizeof(r));
        int32_t rank_new = 1, rank_prev = 0;
        r[0] = 1u;
        memcpy(r + 8, &lb, 8);
        memcpy(r + 16, &score, 4);
        r[20] = 1u;
        memcpy(r + 24, &rank_new, 4);
        memcpy(r + 28, &rank_prev, 4);
        steam_set_cr_payload(h, r, sizeof(r));
        dmc_hle_log("STEAM_LB", "UploadLeaderboardScore(lb=%llu, score=%d) -> call=%llu (offline OK)",
                    (unsigned long long)lb, score, (unsigned long long)h);
    }
    st_ret64(c, 6u, h);
}
static void stats_GetAchievement(CPU *c) {
    uint32_t pb = hle_arg(c, 2u);
    if (pb) wr8(pb, 0u);
    hle_ret_thiscall(c, 2u, 0u);
}

/* ---- ISteamUtils ---- */
static void utils_GetServerRealTime(CPU *c) { hle_ret_thiscall(c, 0, (uint32_t)time(NULL)); }
static void utils_GetIPCountry(CPU *c)      { hle_ret_thiscall(c, 0, g_str_us_va); }
static void utils_GetBattery(CPU *c)        { hle_ret_thiscall(c, 0, 255u); }
static void utils_GetAppID(CPU *c)          { hle_ret_thiscall(c, 0, DMC_BASE_APPID); }

/* ---- ISteamRemoteStorage008..010 (Steamworks SDK 1.20-1.22, verified against DMC-DevilMayCry.exe) ----
 *   +0x00 (slot  0): FileWrite(pchFile, pvData, cubData)               [0x00E98602, 0x017FE188]
 *   +0x04 (slot  1): FileRead(pchFile, pvData, cubDataToRead)          [0x00E9B278, 0x018007A0]
 *   +0x08 (slot  2): FileForget(pchFile)
 *   +0x0C (slot  3): FileDelete(pchFile)                               [0x00E9B709]
 *   +0x10 (slot  4): FileShare(pchFile)
 *   +0x14 (slot  5): SetSyncPlatforms(pchFile, ePlatform)
 *   +0x18 (slot  6): FileWriteStreamOpen(pchFile) -> uint64
 *   +0x1C (slot  7): FileWriteStreamWriteChunk(h64, pvData, cubData)
 *   +0x20 (slot  8): FileWriteStreamClose(h64)
 *   +0x24 (slot  9): FileWriteStreamCancel(h64)
 *   +0x28 (slot 10): FileExists(pchFile)                               [0x00E982E5]
 *   +0x2C (slot 11): FilePersisted(pchFile)
 *   +0x30 (slot 12): GetFileSize(pchFile)                              [0x00E9798B, 0x017F79CF, 0x018006D8]
 *   +0x34 (slot 13): GetFileTimestamp(pchFile) -> int64
 *   +0x38 (slot 14): GetSyncPlatforms(pchFile)
 *   +0x3C (slot 15): GetFileCount()
 *   +0x40 (slot 16): GetFileNameAndSize(iFile, pnFileSizeInBytes)
 *   +0x44 (slot 17): GetQuota(pnTotalBytes, pnAvailableBytes)          [0x00E98508]
 *   +0x48 (slot 18): IsCloudEnabledForAccount()
 *   +0x4C (slot 19): IsCloudEnabledForApp()
 *   +0x50 (slot 20): SetCloudEnabledForApp(bEnabled)
 */
static void make_cloud_write_path(const char *fname, char *out, size_t cap) {
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "SaveData/%s", (fname && fname[0]) ? fname : "save.bin");
    dmc_vfs_resolve_write_path(tmp, out, cap);
}
static int resolve_cloud_read_path(const char *fname, char *out, size_t cap) {
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "SaveData/%s", (fname && fname[0]) ? fname : "save.bin");
    if (dmc_vfs_resolve_read_path(tmp, out, cap) == 0) {
        return 0;
    }
    dmc_vfs_resolve_write_path(tmp, out, cap);
    struct stat st;
    return (stat(out, &st) == 0) ? 0 : -1;
}
static void make_cloud_dir_path(char *out, size_t cap) {
    char dummy[1024];
    make_cloud_write_path(".dir", dummy, sizeof(dummy));
    char *slash = strrchr(dummy, '/');
#ifdef _WIN32
    char *bslash = strrchr(dummy, '\\');
    if (bslash && (!slash || bslash > slash)) slash = bslash;
#endif
    if (slash) *slash = '\0';
    snprintf(out, cap, "%s", dummy);
}
static void rs_FileWrite(CPU *c) {
    uint32_t fn = hle_arg(c, 1), data = hle_arg(c, 2), sz = hle_arg(c, 3);
    if (!fn || !data) { hle_ret_thiscall(c, 3, 0u); return; }
    const char *name = (const char *)guest_ptr(fn);
    char path[1024]; make_cloud_write_path(name, path, sizeof(path));
    FILE *fp = fopen(path, "wb");
    if (!fp) {
        dmc_hle_log("STEAM_RS", "FileWrite('%s', %u B) -> FAILED open '%s'", name, sz, path);
        hle_ret_thiscall(c, 3, 0u);
        return;
    }
    size_t w = fwrite(guest_ptr(data), 1, sz, fp);
    fflush(fp);
    fclose(fp);
    uint32_t ok = (w == sz) ? 1u : 0u;
    dmc_hle_log("STEAM_RS", "FileWrite('%s', %u B) -> %s", name, sz, ok ? "OK" : "SHORT");
    hle_ret_thiscall(c, 3, ok);
}
static void rs_FileRead(CPU *c) {
    uint32_t fn = hle_arg(c, 1), data = hle_arg(c, 2), sz = hle_arg(c, 3);
    if (!fn || !data) { hle_ret_thiscall(c, 3, 0u); return; }
    const char *name = (const char *)guest_ptr(fn);
    char path[1024];
    if (resolve_cloud_read_path(name, path, sizeof(path)) != 0) {
        dmc_hle_log("STEAM_RS", "FileRead('%s', %u B) -> NOT_FOUND", name, sz);
        hle_ret_thiscall(c, 3, 0u);
        return;
    }
    FILE *fp = fopen(path, "rb");
    if (!fp) { hle_ret_thiscall(c, 3, 0u); return; }
    size_t r = fread(guest_ptr(data), 1, sz, fp);
    fclose(fp);
    dmc_hle_log("STEAM_RS", "FileRead('%s', %u B) -> %u B", name, sz, (uint32_t)r);
    hle_ret_thiscall(c, 3, (uint32_t)r);
}
static void rs_FileDelete(CPU *c) {
    uint32_t fn = hle_arg(c, 1);
    if (!fn) { hle_ret_thiscall(c, 1, 0u); return; }
    const char *name = (const char *)guest_ptr(fn);
    char path[1024];
    uint32_t ok = 0u;
    if (resolve_cloud_read_path(name, path, sizeof(path)) == 0) {
        ok = (remove(path) == 0) ? 1u : 0u;
    }
    dmc_hle_log("STEAM_RS", "FileDelete('%s') -> %u", name, ok);
    hle_ret_thiscall(c, 1, ok);
}
static void rs_StreamOpen(CPU *c)  { c->edx = 0u; hle_ret_thiscall(c, 1, 0u); }
static void rs_StreamWrite(CPU *c) { hle_ret_thiscall(c, 4, 0u); }
static void rs_StreamClose(CPU *c) { hle_ret_thiscall(c, 2, 0u); }
static void rs_FileExists(CPU *c) {
    uint32_t fn = hle_arg(c, 1);
    if (!fn) { hle_ret_thiscall(c, 1, 0u); return; }
    const char *name = (const char *)guest_ptr(fn);
    char path[1024];
    uint32_t exists = (resolve_cloud_read_path(name, path, sizeof(path)) == 0) ? 1u : 0u;
    dmc_hle_log("STEAM_RS", "FileExists('%s') -> %u", name, exists);
    hle_ret_thiscall(c, 1, exists);
}
static void rs_GetFileSize(CPU *c) {
    uint32_t fn = hle_arg(c, 1);
    if (!fn) { hle_ret_thiscall(c, 1, 0u); return; }
    const char *name = (const char *)guest_ptr(fn);
    char path[1024];
    uint32_t fsz = 0u;
    if (resolve_cloud_read_path(name, path, sizeof(path)) == 0) {
        struct stat st;
        if (stat(path, &st) == 0 && st.st_size > 0) fsz = (uint32_t)st.st_size;
    }
    dmc_hle_log("STEAM_RS", "GetFileSize('%s') -> %u", name, fsz);
    hle_ret_thiscall(c, 1, fsz);
}
static void rs_GetFileTimestamp(CPU *c) {
    uint32_t fn = hle_arg(c, 1);
    uint64_t ts = 0ULL;
    if (fn) {
        char path[1024];
        if (resolve_cloud_read_path((const char *)guest_ptr(fn), path, sizeof(path)) == 0) {
            struct stat st;
            if (stat(path, &st) == 0) ts = (uint64_t)st.st_mtime;
        }
    }
    c->edx = (uint32_t)(ts >> 32);
    hle_ret_thiscall(c, 1, (uint32_t)(ts & 0xFFFFFFFFu));
}
static void rs_GetFileCount(CPU *c) {
    char dirp[1024];
    make_cloud_dir_path(dirp, sizeof(dirp));
    uint32_t cnt = 0u;
    DIR *d = opendir(dirp);
    if (d) {
        struct dirent *de;
        while ((de = readdir(d)) != NULL) {
            if (de->d_name[0] == '.') continue;
            cnt++;
        }
        closedir(d);
    }
    hle_ret_thiscall(c, 0, cnt);
}
static void rs_GetFileNameAndSize(CPU *c) {
    int32_t want = (int32_t)hle_arg(c, 1);
    uint32_t psz = hle_arg(c, 2);
    if (psz) wr32(psz, 0u);
    if (want < 0 || !g_rs_name_va) { hle_ret_thiscall(c, 2, 0u); return; }
    char dirp[1024];
    make_cloud_dir_path(dirp, sizeof(dirp));
    DIR *d = opendir(dirp);
    if (!d) { hle_ret_thiscall(c, 2, 0u); return; }
    int32_t idx = 0;
    uint32_t ret_va = 0u;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (de->d_name[0] == '.') continue;
        if (idx == want) {
            char full[1536];
            snprintf(full, sizeof(full), "%s/%s", dirp, de->d_name);
            struct stat st;
            uint32_t fsz = (stat(full, &st) == 0 && st.st_size > 0) ? (uint32_t)st.st_size : 0u;
            if (psz) wr32(psz, fsz);
            char *dst = (char *)guest_ptr(g_rs_name_va);
            snprintf(dst, 260u, "%s", de->d_name);
            ret_va = g_rs_name_va;
            break;
        }
        idx++;
    }
    closedir(d);
    hle_ret_thiscall(c, 2, ret_va);
}
static void rs_GetQuota(CPU *c) {
    uint32_t ptot = hle_arg(c, 1), pav = hle_arg(c, 2);
    if (ptot) wr32(ptot, 100u * 1024u * 1024u);
    if (pav)  wr32(pav,   96u * 1024u * 1024u);
    hle_ret_thiscall(c, 2, 1u);
}

static uint32_t build_steam_proxy(const dmc_hle_fn_t *fns, uint32_t n) {
    uint32_t vt = dmc_com_build_vtable(fns, NULL, n);
    uint32_t obj = dmc_com_alloc(16u, 16u);
    wr32(obj, vt);
    return obj;
}

static void init_steam_proxies(void) {
    if (g_steam_apps_va) return;
    detect_dlc_folders();
    g_str_english_va = dmc_com_alloc(16u, 4u); strcpy((char *)guest_ptr(g_str_english_va), "english");
    g_str_dante_va   = dmc_com_alloc(16u, 4u); strcpy((char *)guest_ptr(g_str_dante_va),   "Dante");
    g_str_us_va      = dmc_com_alloc(8u,  4u); strcpy((char *)guest_ptr(g_str_us_va),      "US");
    g_str_empty_va   = dmc_com_alloc(8u,  4u); ((char *)guest_ptr(g_str_empty_va))[0] = '\0';
    g_rs_name_va     = dmc_com_alloc(260u, 4u);
    g_cb_param_va    = dmc_com_alloc(256u, 8u);
    g_lb_names_va    = dmc_com_alloc(STEAM_MAX_LEADERBOARDS * STEAM_LB_NAME_MAX, 4u);
    if (g_lb_names_va) memset(guest_ptr(g_lb_names_va), 0, STEAM_MAX_LEADERBOARDS * STEAM_LB_NAME_MAX);
    g_lb_count = 0u;

    /* ISteamApps004..005 (Steamworks SDK 1.20-1.22, verified against DMC-DevilMayCry.exe) */
    static const dmc_hle_fn_t k_apps_vt[24] = {
        /*  0 +0x00 */ st_t0_1,               /* BIsSubscribed() */
        /*  1 +0x04 */ st_t0_0,               /* BIsLowViolence() [0x01800052] */
        /*  2 +0x08 */ st_t0_0,               /* BIsCybercafe() */
        /*  3 +0x0C */ st_t0_0,               /* BIsVACBanned() */
        /*  4 +0x10 */ apps_GetLang,          /* GetCurrentGameLanguage() [0x017F5DEB] */
        /*  5 +0x14 */ apps_GetLang,          /* GetAvailableGameLanguages() */
        /*  6 +0x18 */ apps_BIsSubscribedApp, /* BIsSubscribedApp(AppId_t) */
        /*  7 +0x1C */ apps_BIsDlcInstalled,  /* BIsDlcInstalled(AppId_t) */
        /*  8 +0x20 */ st_t1_0,               /* GetEarliestPurchaseUnixTime(AppId_t) */
        /*  9 +0x24 */ st_t0_0,               /* BIsSubscribedFromFreeWeekend() */
        /* 10 +0x28 */ st_t0_0,               /* GetDLCCount() */
        /* 11 +0x2C */ st_t5_0,               /* BGetDLCDataByIndex(...) */
        /* 12 +0x30 */ st_t1_0,               /* InstallDLC(AppId_t) */
        /* 13 +0x34 */ st_t1_0,               /* UninstallDLC(AppId_t) */
        /* 14 +0x38 */ st_t1_0,               /* RequestAppProofOfPurchaseKey(AppId_t) */
        /* 15 +0x3C */ st_t2_0,               /* GetCurrentBetaName(char*, int) */
        /* 16 +0x40 */ st_t1_0,               /* MarkContentCorrupt(bool) */
        /* 17..23   */ st_t0_0, st_t0_0, st_t0_0, st_t0_0, st_t0_0, st_t0_0, st_t0_0
    };
    g_steam_apps_va = build_steam_proxy(k_apps_vt, 24u);

    /* ISteamUser016 (Steamworks SDK 1.20-1.22, verified against DMC-DevilMayCry.exe) */
    static const dmc_hle_fn_t k_user_vt[24] = {
        /*  0 +0x00 */ st_t0_1,               /* GetHSteamUser() */
        /*  1 +0x04 */ st_t0_1,               /* BLoggedOn() [0x017F54C1, 0x017FD80E, 0x01800068, 0x018002F2] */
        /*  2 +0x08 */ user_GetSteamID,       /* GetSteamID() -> sret CSteamID* [0x00E96DFD, ...] */
        /*  3 +0x0C */ st_t7_0,               /* InitiateGameConnection(p, cb, id64, ip, port, bSecure) [0x017F664E, 0x017FD644, 0x0180FF7C] */
        /*  4 +0x10 */ st_t2_0,               /* TerminateGameConnection(ip, port) [0x017F528E] */
        /*  5 +0x14 */ st_t4_0,               /* TrackAppUsageEvent(gameID64, eEvent, pchExtra) */
        /*  6 +0x18 */ st_t2_0,               /* GetUserDataFolder(pchBuf, cubBuf) */
        /*  7 +0x1C */ st_t0_0,               /* StartVoiceRecording() [0x0180911C] */
        /*  8 +0x20 */ st_t0_0,               /* StopVoiceRecording() [0x01809196, 0x01810C1C] */
        /*  9 +0x24 */ st_t3_0,               /* GetAvailableVoice(uint32*, uint32*, uint32) */
        /* 10 +0x28 */ st_t9_0,               /* GetVoice(...) */
        /* 11 +0x2C */ st_t6_0,               /* DecompressVoice(...) */
        /* 12 +0x30 */ st_t0_0,               /* GetVoiceOptimalSampleRate() */
        /* 13 +0x34 */ st_t3_0,               /* GetAuthSessionTicket(void*, int, uint32*) */
        /* 14 +0x38 */ st_t4_0,               /* BeginAuthSession(const void*, int, CSteamID) */
        /* 15 +0x3C */ st_t2_0,               /* EndAuthSession(CSteamID) */
        /* 16 +0x40 */ st_t1_0,               /* CancelAuthTicket(HAuthTicket) */
        /* 17 +0x44 */ st_t3_0,               /* UserHasLicenseForApp(CSteamID, AppId_t) */
        /* 18 +0x48 */ st_t0_0,               /* BIsBehindNAT() */
        /* 19 +0x4C */ st_t4_0,               /* AdvertiseGame(CSteamID, uint32, uint16) */
        /* 20 +0x50 */ st_t2_0_u64,           /* RequestEncryptedAppTicket(void*, int) -> SteamAPICall_t */
        /* 21..23   */ st_t2_0, st_t0_0, st_t0_0
    };
    g_steam_user_va = build_steam_proxy(k_user_vt, 24u);

    /* ISteamFriends010..013 (Steamworks SDK 1.20-1.22, verified against DMC-DevilMayCry.exe) */
    static const dmc_hle_fn_t k_friends_vt[32] = {
        /*  0 +0x00 */ friends_GetPersonaName,       /* GetPersonaName() [0x017F73A7, 0x0180007C, 0x01800306] */
        /*  1 +0x04 */ st_t1_0_u64,                  /* SetPersonaName(const char*) -> SteamAPICall_t */
        /*  2 +0x08 */ st_t0_1,                      /* GetPersonaState() */
        /*  3 +0x0C */ st_t1_0,                      /* GetFriendCount(int) [0x017F9179, 0x01800A44] */
        /*  4 +0x10 */ st_t3_sret_zero64,            /* GetFriendByIndex(int, int) -> sret CSteamID [0x017F91B4, 0x01800AA3] */
        /*  5 +0x14 */ st_t2_0,                      /* GetFriendRelationship(CSteamID) [0x017F6811, 0x017F6878, 0x017F68F8] */
        /*  6 +0x18 */ st_t2_0,                      /* GetFriendPersonaState(CSteamID) [0x01800AD3] */
        /*  7 +0x1C */ friends_GetFriendPersonaName, /* GetFriendPersonaName(CSteamID) -> const char* [0x017F85FE, 0x017FC7AE, 0x01800ABA, 0x01802355] */
        /*  8 +0x20 */ st_t3_0,                      /* GetFriendGamePlayed(CSteamID, FriendGameInfo_t*) [0x01800B28] */
        /*  9 +0x24 */ st_t3_empty_str,              /* GetFriendPersonaNameHistory(CSteamID, int) */
        /* 10 +0x28 */ st_t3_0,                      /* HasFriend(CSteamID, int) */
        /* 11 +0x2C */ st_t0_0,                      /* GetClanCount() */
        /* 12 +0x30 */ st_t2_sret_zero64,            /* GetClanByIndex(int) -> sret CSteamID */
        /* 13 +0x34 */ st_t2_empty_str,              /* GetClanName(CSteamID) */
        /* 14 +0x38 */ st_t2_empty_str,              /* GetClanTag(CSteamID) */
        /* 15 +0x3C */ st_t5_0,                      /* GetClanActivityCounts(CSteamID, int*, int*, int*) */
        /* 16 +0x40 */ st_t2_0_u64,                  /* DownloadClanActivityCounts(CSteamID*, int) */
        /* 17 +0x44 */ st_t2_0,                      /* GetFriendCountFromSource(CSteamID) */
        /* 18 +0x48 */ st_t4_sret_zero64,            /* GetFriendFromSourceByIndex(CSteamID, int) -> sret CSteamID */
        /* 19 +0x4C */ st_t4_0,                      /* IsUserInSource(CSteamID, CSteamID) */
        /* 20 +0x50 */ st_t3_0,                      /* SetInGameVoiceSpeaking(CSteamID, bool) [0x01809149, 0x018091C3, 0x01810C48] */
        /* 21 +0x54 */ st_t1_0,                      /* ActivateGameOverlay(const char*) [0x017F642B, 0x017F646B, 0x017F64AB] */
        /* 22 +0x58 */ st_t3_0,                      /* ActivateGameOverlayToUser(const char*, CSteamID) [0x017F6890..0x017F6B75] */
        /* 23 +0x5C */ st_t1_0,                      /* ActivateGameOverlayToWebPage(const char*) */
        /* 24 +0x60 */ st_t2_0,                      /* ActivateGameOverlayToStore(AppId_t, flag) */
        /* 25 +0x64 */ st_t2_0,                      /* SetPlayedWith(CSteamID) */
        /* 26 +0x68 */ st_t2_0,                      /* ActivateGameOverlayInviteDialog(CSteamID) */
        /* 27 +0x6C */ st_t2_0,                      /* GetSmallFriendAvatar(CSteamID) */
        /* 28 +0x70 */ st_t2_0,                      /* GetMediumFriendAvatar(CSteamID) */
        /* 29 +0x74 */ st_t2_0,                      /* GetLargeFriendAvatar(CSteamID) */
        /* 30 +0x78 */ st_t3_0,                      /* RequestUserInformation(CSteamID, bool) */
        /* 31 +0x7C */ st_t2_0_u64                   /* RequestClanOfficerList(CSteamID) -> SteamAPICall_t */
    };
    g_steam_friends_va = build_steam_proxy(k_friends_vt, 32u);

    /* ISteamUserStats010..011 (Steamworks SDK 1.20-1.22, verified against DMC-DevilMayCry.exe) */
    static const dmc_hle_fn_t k_stats_vt[40] = {
        /*  0 +0x00 */ stats_RequestCurrentStats, /* RequestCurrentStats() [0x017FE801] */
        /*  1 +0x04 */ st_t2_0,              /* GetStat(const char*, float*) */
        /*  2 +0x08 */ st_t2_0,              /* GetStat(const char*, int32*) */
        /*  3 +0x0C */ st_t2_1,              /* SetStat(const char*, float) [0x01803EA5, 0x01803FA2] */
        /*  4 +0x10 */ st_t2_1,              /* SetStat(const char*, int32) [0x01803A8F, 0x01803B89] */
        /*  5 +0x14 */ st_t4_1,              /* UpdateAvgRateStat(const char*, float, double) */
        /*  6 +0x18 */ stats_GetAchievement, /* GetAchievement(const char*, bool*) [0x017F9645, 0x017FAF4C, 0x017FEB79] */
        /*  7 +0x1C */ st_t1_1,              /* SetAchievement(const char*) [0x017FEC00] */
        /*  8 +0x20 */ st_t1_1,              /* ClearAchievement(const char*) */
        /*  9 +0x24 */ st_t3_0,              /* GetAchievementAndUnlockTime(const char*, bool*, uint32*) */
        /* 10 +0x28 */ stats_StoreStats,     /* StoreStats() [0x017F64EB, 0x017FEC7B, 0x018001BC, 0x018040C0] */
        /* 11 +0x2C */ st_t1_0,              /* GetAchievementIcon(const char*) [0x017FA91E] */
        /* 12 +0x30 */ st_t2_empty_str,      /* GetAchievementDisplayAttribute(const char*, const char*) [0x017FA764, 0x017FAA25] */
        /* 13 +0x34 */ st_t3_0,              /* IndicateAchievementProgress(const char*, uint32, uint32) [0x017FB328] */
        /* 14 +0x38 */ st_t0_0,              /* GetNumAchievements() */
        /* 15 +0x3C */ st_t1_empty_str,      /* GetAchievementName(uint32) */
        /* 16 +0x40 */ st_t2_0_u64,          /* RequestUserStats(CSteamID) -> SteamAPICall_t [0x01801B1D, 0x01810945] */
        /* 17 +0x44 */ st_t4_0,              /* GetUserStat(CSteamID, const char*, float*) [0x017FCDC4] */
        /* 18 +0x48 */ st_t4_0,              /* GetUserStat(CSteamID, const char*, int32*) [0x017F975F, 0x017FCCFB] */
        /* 19 +0x4C */ st_t4_0,              /* GetUserAchievement(CSteamID, const char*, bool*) */
        /* 20 +0x50 */ st_t5_0,              /* GetUserAchievementAndUnlockTime(CSteamID, const char*, bool*, uint32*) */
        /* 21 +0x54 */ st_t1_0,              /* ResetAllStats(bool) [0x017F64DA, 0x018001AF] */
        /* 22 +0x58 */ stats_FindOrCreateLeaderboard, /* FindOrCreateLeaderboard(pchName, eSort, eDisplay) -> SteamAPICall_t [0x01805FA0] */
        /* 23 +0x5C */ stats_FindLeaderboard, /* FindLeaderboard(pchName) -> SteamAPICall_t [0x017F82CE] */
        /* 24 +0x60 */ stats_GetLeaderboardName, /* GetLeaderboardName(SteamLeaderboard_t) -> const char* [0x01801E44, 0x01804CE2] */
        /* 25 +0x64 */ st_t2_0,              /* GetLeaderboardEntryCount(SteamLeaderboard_t) [0x0180146E, 0x01801F01, 0x01804EF1] */
        /* 26 +0x68 */ stats_GetLeaderboardSortMethod, /* GetLeaderboardSortMethod(SteamLeaderboard_t) [0x01804F0D] */
        /* 27 +0x6C */ stats_GetLeaderboardDisplayType, /* GetLeaderboardDisplayType(SteamLeaderboard_t) [0x01804FDC] */
        /* 28 +0x70 */ st_t5_0_u64,          /* DownloadLeaderboardEntries(lb64, eReq, nStart, nEnd) -> SteamAPICall_t [0x01804790] */
        /* 29 +0x74 */ st_t4_0_u64,          /* DownloadLeaderboardEntriesForUsers(lb64, CSteamID*, int) -> SteamAPICall_t */
        /* 30 +0x78 */ st_t6_0,              /* GetDownloadedLeaderboardEntry(h64, idx, entry*, details*, max) [0x01802056] */
        /* 31 +0x7C */ stats_UploadLeaderboardScore, /* UploadLeaderboardScore(lb64, method, score, details*, count) -> SteamAPICall_t [0x01803264] */
        /* 32 +0x80 */ st_t4_0_u64,          /* AttachLeaderboardUGC(lb64, ugc64) -> SteamAPICall_t */
        /* 33 +0x84 */ st_t0_0_u64,          /* GetNumberOfCurrentPlayers() -> SteamAPICall_t [0x017FFDC3] */
        /* 34 +0x88 */ st_t0_0_u64,          /* RequestGlobalAchievementPercentages() -> SteamAPICall_t */
        /* 35 +0x8C */ st_t4_0,              /* GetMostAchievedAchievementInfo(char*, uint32, float*, bool*) */
        /* 36 +0x90 */ st_t5_0,              /* GetNextMostAchievedAchievementInfo(int, char*, uint32, float*, bool*) */
        /* 37 +0x94 */ st_t2_0,              /* GetAchievementAchievedPercent(const char*, float*) */
        /* 38 +0x98 */ st_t1_0_u64,          /* RequestGlobalStats(int nHistoryDays) -> SteamAPICall_t */
        /* 39 +0x9C */ st_t2_0               /* GetGlobalStat(const char*, int64_or_double*) */
    };
    g_steam_stats_va = build_steam_proxy(k_stats_vt, 40u);

    static const dmc_hle_fn_t k_storage_vt[24] = {
        /*  0 +0x00 */ rs_FileWrite,
        /*  1 +0x04 */ rs_FileRead,
        /*  2 +0x08 */ st_t1_1,           /* FileForget */
        /*  3 +0x0C */ rs_FileDelete,     /* FileDelete */
        /*  4 +0x10 */ st_t1_0_u64,       /* FileShare -> SteamAPICall_t */
        /*  5 +0x14 */ st_t2_1,           /* SetSyncPlatforms */
        /*  6 +0x18 */ rs_StreamOpen,     /* FileWriteStreamOpen */
        /*  7 +0x1C */ rs_StreamWrite,    /* FileWriteStreamWriteChunk */
        /*  8 +0x20 */ rs_StreamClose,    /* FileWriteStreamClose */
        /*  9 +0x24 */ rs_StreamClose,    /* FileWriteStreamCancel */
        /* 10 +0x28 */ rs_FileExists,     /* FileExists */
        /* 11 +0x2C */ rs_FileExists,     /* FilePersisted */
        /* 12 +0x30 */ rs_GetFileSize,    /* GetFileSize */
        /* 13 +0x34 */ rs_GetFileTimestamp,/* GetFileTimestamp */
        /* 14 +0x38 */ st_t1_0,           /* GetSyncPlatforms */
        /* 15 +0x3C */ rs_GetFileCount,   /* GetFileCount */
        /* 16 +0x40 */ rs_GetFileNameAndSize, /* GetFileNameAndSize */
        /* 17 +0x44 */ rs_GetQuota,       /* GetQuota */
        /* 18 +0x48 */ st_t0_1,           /* IsCloudEnabledForAccount */
        /* 19 +0x4C */ st_t0_1,           /* IsCloudEnabledForApp */
        /* 20 +0x50 */ st_t1_0,           /* SetCloudEnabledForApp */
        /* 21..23   */ st_t0_0, st_t0_0, st_t0_0
    };
    g_steam_storage_va = build_steam_proxy(k_storage_vt, 24u);

    /* ISteamUtils005 (Steamworks SDK 1.20-1.22, verified against DMC-DevilMayCry.exe) */
    static const dmc_hle_fn_t k_utils_vt[24] = {
        /*  0 +0x00 */ st_t0_1,               /* GetSecondsSinceAppActive() */
        /*  1 +0x04 */ st_t0_0,               /* GetSecondsSinceComputerActive() */
        /*  2 +0x08 */ st_t0_1,               /* GetConnectedUniverse() */
        /*  3 +0x0C */ utils_GetServerRealTime,/* GetServerRealTime() */
        /*  4 +0x10 */ utils_GetIPCountry,    /* GetIPCountry() [0x017F58CB] */
        /*  5 +0x14 */ st_t3_0,               /* GetImageSize(int, uint32*, uint32*) [0x017F7C61] */
        /*  6 +0x18 */ st_t3_0,               /* GetImageRGBA(int, uint8*, int) [0x017F7CF1] */
        /*  7 +0x1C */ st_t2_0,               /* GetCSERIPPort(uint32*, uint16*) */
        /*  8 +0x20 */ utils_GetBattery,      /* GetCurrentBatteryPower() */
        /*  9 +0x24 */ utils_GetAppID,        /* GetAppID() [0x0049AC0F, 0x017FFFD5] */
        /* 10 +0x28 */ st_t1_0,               /* SetOverlayNotificationPosition(pos) */
        /* 11 +0x2C */ st_t3_0,               /* IsAPICallCompleted(SteamAPICall_t h64, bool*) */
        /* 12 +0x30 */ st_t2_0,               /* GetAPICallFailureReason(SteamAPICall_t h64) */
        /* 13 +0x34 */ st_t6_0,               /* GetAPICallResult(SteamAPICall_t h64, void*, int, int, bool*) */
        /* 14 +0x38 */ st_t0_0,               /* RunFrame() */
        /* 15 +0x3C */ st_t0_0,               /* GetIPCCallCount() */
        /* 16 +0x40 */ st_t1_0,               /* SetWarningMessageHook(fn) [0x017FA869, 0x017FA965, 0x017FFFEC] */
        /* 17 +0x44 */ st_t0_0,               /* IsOverlayEnabled() */
        /* 18 +0x48 */ st_t0_0,               /* BOverlayNeedsPresent() */
        /* 19 +0x4C */ st_t1_0_u64,           /* CheckFileSignature(const char*) -> SteamAPICall_t */
        /* 20 +0x50 */ st_t5_0,               /* ShowGamepadTextInput(...) */
        /* 21 +0x54 */ st_t0_0,               /* GetEnteredGamepadTextLength() */
        /* 22 +0x58 */ st_t2_0,               /* GetEnteredGamepadTextInput(char*, uint32) */
        /* 23 +0x5C */ st_t0_0
    };
    g_steam_utils_va = build_steam_proxy(k_utils_vt, 24u);

    /* ISteamMatchmakingServers002 (verified against DMC-DevilMayCry.exe) */
    static const dmc_hle_fn_t k_mm_vt[20] = {
        /*  0 +0x00 */ st_t4_0, /* RequestInternetServerList(app, filters, nFilters, resp*) [0x01810456] */
        /*  1 +0x04 */ st_t2_0, /* RequestLANServerList(app, resp*) [0x0181052C] */
        /*  2 +0x08 */ st_t4_0, /* RequestFriendsServerList */
        /*  3 +0x0C */ st_t4_0, /* RequestFavoritesServerList */
        /*  4 +0x10 */ st_t4_0, /* RequestHistoryServerList */
        /*  5 +0x14 */ st_t4_0, /* RequestSpectatorServerList */
        /*  6 +0x18 */ st_t1_0, /* ReleaseRequest(HServerListRequest) [0x0180A736, 0x0180F6C0, 0x018100F8] */
        /*  7 +0x1C */ st_t2_0, /* GetServerDetails(req, iServer) [0x0180FA99] */
        /*  8 +0x20 */ st_t1_0, /* CancelQuery(req) [0x0180A722, 0x0180F6AC, 0x018100E4] */
        /*  9 +0x24 */ st_t1_0, /* RefreshQuery(req) */
        /* 10 +0x28 */ st_t1_0, /* IsRefreshing(req) */
        /* 11 +0x2C */ st_t1_0, /* GetServerCount(req) */
        /* 12 +0x30 */ st_t2_0, /* RefreshServer(req, iServer) */
        /* 13 +0x34 */ st_t3_0, /* PingServer(ip, port, resp*) */
        /* 14 +0x38 */ st_t3_0, /* PlayerDetails(ip, port, resp*) */
        /* 15 +0x3C */ st_t3_0, /* ServerRules(ip, port, resp*) [0x0180F928] */
        /* 16 +0x40 */ st_t1_0, /* CancelServerQuery(hQuery) [0x018101E5, 0x018102FC] */
        /* 17..19   */ st_t0_0, st_t0_0, st_t0_0
    };
    g_steam_mm_va = build_steam_proxy(k_mm_vt, 20u);

    /* ISteamGameServer011 (verified against DMC-DevilMayCry.exe) */
    static const dmc_hle_fn_t k_gs_vt[36] = {
        /*  0 +0x00 */ st_t6_0,           /* InitGameServer(ip, sPort, gPort, qPort, flags, ver) */
        /*  1 +0x04 */ st_t1_0,           /* SetProduct(const char*) */
        /*  2 +0x08 */ st_t1_0,           /* SetGameDescription(const char*) */
        /*  3 +0x0C */ st_t1_0,           /* SetModDir(const char*) */
        /*  4 +0x10 */ st_t1_0,           /* SetDedicatedServer(bool) */
        /*  5 +0x14 */ st_t2_0,           /* LogOn(const char*, const char*) */
        /*  6 +0x18 */ st_t0_0,           /* LogOnAnonymous() */
        /*  7 +0x1C */ st_t0_0,           /* LogOff() */
        /*  8 +0x20 */ st_t0_0,           /* BLoggedOn() [0x0180A832] */
        /*  9 +0x24 */ st_t0_0,           /* BSecure() */
        /* 10 +0x28 */ st_t1_sret_zero64, /* GetSteamID() -> sret CSteamID */
        /* 11 +0x2C */ st_t0_0,           /* WasRestartRequested() */
        /* 12 +0x30 */ st_t1_0,           /* SetMaxPlayerCount(int) */
        /* 13 +0x34 */ st_t1_0,           /* SetBotPlayerCount(int) */
        /* 14 +0x38 */ st_t1_0,           /* SetServerName(const char*) */
        /* 15 +0x3C */ st_t1_0,           /* SetMapName(const char*) */
        /* 16 +0x40 */ st_t1_0,           /* SetPasswordProtected(bool) */
        /* 17 +0x44 */ st_t1_0,           /* SetSpectatorPort(uint16) */
        /* 18 +0x48 */ st_t1_0,           /* SetSpectatorServerName(const char*) */
        /* 19 +0x4C */ st_t0_0,           /* ClearAllKeyValues() */
        /* 20 +0x50 */ st_t2_0,           /* SetKeyValue(const char*, const char*) */
        /* 21 +0x54 */ st_t1_0,           /* SetGameTags(const char*) [0x0180ACAB] */
        /* 22 +0x58 */ st_t1_0,           /* SetGameData(const char*) */
        /* 23 +0x5C */ st_t1_0,           /* SetRegion(const char*) */
        /* 24 +0x60 */ st_t4_0,           /* SendUserConnectAndAuthenticate(ip, pBlob, cbBlob, CSteamID*) [0x017F5213, 0x017FD65D, 0x0180FFB1] */
        /* 25 +0x64 */ st_t1_sret_zero64, /* CreateUnauthenticatedUserConnection() -> sret CSteamID */
        /* 26 +0x68 */ st_t2_0,           /* SendUserDisconnect(CSteamID) [0x017F6682, 0x017FD618, 0x01810A7D] */
        /* 27 +0x6C */ st_t4_0,           /* BUpdateUserData(CSteamID, pchName, uScore) [0x0180AE05] */
        /* 28 +0x70 */ st_t3_0,           /* GetAuthSessionTicket(void*, int, uint32*) */
        /* 29 +0x74 */ st_t4_0,           /* BeginAuthSession(const void*, int, CSteamID) */
        /* 30 +0x78 */ st_t2_0,           /* EndAuthSession(CSteamID) */
        /* 31 +0x7C */ st_t1_0,           /* CancelAuthTicket(HAuthTicket) */
        /* 32 +0x80 */ st_t3_0,           /* UserHasLicenseForApp(CSteamID, AppId_t) */
        /* 33 +0x84 */ st_t4_0,           /* RequestUserGroupStatus(CSteamID, CSteamID) */
        /* 34 +0x88 */ st_t0_0,           /* GetGameplayStats() */
        /* 35 +0x8C */ st_t0_0_u64        /* GetServerReputation() -> SteamAPICall_t */
    };
    g_steam_gs_va = build_steam_proxy(k_gs_vt, 36u);

    /* ISteamGameServerStats001 (verified against DMC-DevilMayCry.exe) */
    static const dmc_hle_fn_t k_gs_stats_vt[12] = {
        /*  0 +0x00 */ st_t2_0_u64, /* RequestUserStats(CSteamID) -> SteamAPICall_t [0x01801AF9, 0x01810923] */
        /*  1 +0x04 */ st_t4_0,     /* GetUserStat(CSteamID, const char*, float*) [0x01803CE6] */
        /*  2 +0x08 */ st_t4_0,     /* GetUserStat(CSteamID, const char*, int32*) [0x01803898] */
        /*  3 +0x0C */ st_t4_0,     /* GetUserAchievement(CSteamID, const char*, bool*) */
        /*  4 +0x10 */ st_t4_0,     /* SetUserStat(CSteamID, const char*, float) [0x01803DEE] */
        /*  5 +0x14 */ st_t4_0,     /* SetUserStat(CSteamID, const char*, int32) [0x0180399B] */
        /*  6 +0x18 */ st_t6_0,     /* UpdateUserAvgRateStat(CSteamID, const char*, float, double) */
        /*  7 +0x1C */ st_t3_0,     /* SetUserAchievement(CSteamID, const char*) */
        /*  8 +0x20 */ st_t3_0,     /* ClearUserAchievement(CSteamID, const char*) */
        /*  9 +0x24 */ st_t2_0_u64, /* StoreUserStats(CSteamID) -> SteamAPICall_t [0x01804075] */
        /* 10..11   */ st_t0_0, st_t0_0
    };
    g_steam_gs_stats_va = build_steam_proxy(k_gs_stats_vt, 12u);
}

/* ---- C Exports of steam_api.dll (ALL __cdecl!) ---- */
static void steam_Init(CPU *c) {
    init_steam_proxies();
    dmc_hle_env()->steam_init_called++;
    dmc_hle_log("STEAM_HLE", "SteamAPI_Init() -> TRUE (offline clean-room, dlc_mask=0x%02X)", g_dlc_mask);
    hle_ret_cdecl(c, 1u);
}
static void steam_Shutdown(CPU *c)       { hle_ret_cdecl(c, 0u); }

static void steam_RegisterCallback(CPU *c) {
    uint32_t cb_va = hle_arg(c, 1u);
    int32_t  i_cb  = (int32_t)hle_arg(c, 2u);
    if (steam_valid_guest_ptr(cb_va)) {
        wr8(cb_va + 4u, (uint8_t)(rd8(cb_va + 4u) | 1u));
        wr32(cb_va + 8u, (uint32_t)i_cb);
        int found = 0;
        for (uint32_t i = 0; i < g_cb_count; ++i) {
            if (g_callbacks[i].cb_va == cb_va) {
                g_callbacks[i].i_callback = i_cb;
                found = 1;
                break;
            }
        }
        if (!found && g_cb_count < STEAM_MAX_CALLBACKS) {
            g_callbacks[g_cb_count].cb_va = cb_va;
            g_callbacks[g_cb_count].i_callback = i_cb;
            g_cb_count++;
        }
    }
    hle_ret_cdecl(c, 0u);
}

static void steam_UnregisterCallback(CPU *c) {
    uint32_t cb_va = hle_arg(c, 1u);
    if (steam_valid_guest_ptr(cb_va)) {
        wr8(cb_va + 4u, (uint8_t)(rd8(cb_va + 4u) & ~1u));
    }
    for (uint32_t i = 0; i < g_cb_count; ) {
        if (g_callbacks[i].cb_va == cb_va) {
            g_callbacks[i] = g_callbacks[--g_cb_count];
        } else {
            i++;
        }
    }
    hle_ret_cdecl(c, 0u);
}

static void steam_RegisterCallResult(CPU *c) {
    uint32_t cb_va = hle_arg(c, 1u);
    uint64_t h     = (uint64_t)hle_arg(c, 2u) | ((uint64_t)hle_arg(c, 3u) << 32);
    if (steam_valid_guest_ptr(cb_va) && h != 0ULL) {
        int found = 0;
        for (uint32_t i = 0; i < g_cr_count; ++i) {
            if (g_call_results[i].cb_va == cb_va && g_call_results[i].handle == h) {
                found = 1;
                break;
            }
        }
        if (!found && g_cr_count < STEAM_MAX_CALL_RESULTS) {
            g_call_results[g_cr_count].cb_va = cb_va;
            g_call_results[g_cr_count].handle = h;
            g_call_results[g_cr_count].gen = g_cb_gen;
            g_cr_count++;
        }
    }
    hle_ret_cdecl(c, 0u);
}

static void steam_UnregisterCallResult(CPU *c) {
    uint32_t cb_va = hle_arg(c, 1u);
    uint64_t h     = (uint64_t)hle_arg(c, 2u) | ((uint64_t)hle_arg(c, 3u) << 32);
    for (uint32_t i = 0; i < g_cr_count; ) {
        if (g_call_results[i].cb_va == cb_va && (h == 0ULL || g_call_results[i].handle == h)) {
            /* preserve FIFO ordering */
            for (uint32_t j = i; j + 1u < g_cr_count; ++j) g_call_results[j] = g_call_results[j + 1u];
            g_cr_count--;
        } else {
            i++;
        }
    }
    hle_ret_cdecl(c, 0u);
}

static void steam_RunCallbacks(CPU *c) {
    if (!g_in_run_callbacks && g_cb_param_va != 0u) {
        g_in_run_callbacks = 1;
        uint32_t cur_gen = ++g_cb_gen;

        /* 1. Drain CallResults queued before this tick (gen < cur_gen so re-queued ops run next frame) */
        for (uint32_t guard = 0; guard < STEAM_MAX_CALL_RESULTS; ++guard) {
            uint32_t idx = STEAM_MAX_CALL_RESULTS;
            for (uint32_t i = 0; i < g_cr_count; ++i) {
                if (g_call_results[i].gen < cur_gen) { idx = i; break; }
            }
            if (idx == STEAM_MAX_CALL_RESULTS) break;

            steam_cr_entry_t cur = g_call_results[idx];
            for (uint32_t j = idx; j + 1u < g_cr_count; ++j) g_call_results[j] = g_call_results[j + 1u];
            g_cr_count--;

            if (!steam_valid_guest_ptr(cur.cb_va)) continue;
            uint32_t vt = rd32(cur.cb_va);
            if (!steam_valid_guest_ptr(vt)) continue;
            uint32_t fn_run_cr = rd32(vt); /* MSVC slot 0: CCallbackBase::Run(pvParam, bIOFailure, hAPICall) */
            if (!fn_run_cr) continue;

            memset(guest_ptr(g_cb_param_va), 0, 256u);
            uint8_t payload[STEAM_CR_PAYLOAD_MAX];
            uint32_t payload_sz = 0u;
            int has_payload = steam_take_cr_payload(cur.handle, payload, &payload_sz);
            if (has_payload) memcpy(guest_ptr(g_cb_param_va), payload, payload_sz);
            uint32_t args[4] = {
                g_cb_param_va,
                /* offline leaderboards complete with real data; everything else keeps
                 * bIOFailure = true (cleanly finishes stats/other waits) */
                has_payload ? 0u : 1u,
                (uint32_t)(cur.handle & 0xFFFFFFFFu),
                (uint32_t)(cur.handle >> 32)
            };
            dmc_hle_log("STEAM_CB", "CallResult cb=0x%08X h=%llu -> Run(bIOFailure=%u) fn=0x%08X",
                        cur.cb_va, (unsigned long long)cur.handle, args[1], fn_run_cr);
            steam_invoke_thiscall(c, fn_run_cr, cur.cb_va, args, 4u);
        }

        /* 2. Drain queued broadcast Callbacks (UserStatsReceived_t 0x44D, UserStatsStored_t 0x44E) */
        for (uint32_t guard = 0; guard < STEAM_MAX_PENDING_EVENTS; ++guard) {
            uint32_t idx = STEAM_MAX_PENDING_EVENTS;
            for (uint32_t i = 0; i < g_ev_count; ++i) {
                if (g_pending_events[i].gen < cur_gen) { idx = i; break; }
            }
            if (idx == STEAM_MAX_PENDING_EVENTS) break;

            steam_ev_entry_t ev = g_pending_events[idx];
            for (uint32_t j = idx; j + 1u < g_ev_count; ++j) g_pending_events[j] = g_pending_events[j + 1u];
            g_ev_count--;

            uint32_t targets[STEAM_MAX_CALLBACKS];
            uint32_t n_tgt = 0u;
            for (uint32_t i = 0; i < g_cb_count; ++i) {
                if (g_callbacks[i].i_callback == ev.i_callback) {
                    targets[n_tgt++] = g_callbacks[i].cb_va;
                }
            }
            for (uint32_t t = 0; t < n_tgt; ++t) {
                uint32_t cb_va = targets[t];
                if (!steam_valid_guest_ptr(cb_va)) continue;
                uint32_t vt = rd32(cb_va);
                if (!steam_valid_guest_ptr(vt)) continue;
                uint32_t fn_run_cb = rd32(vt + 4u); /* MSVC slot 1: CCallbackBase::Run(pvParam) */
                if (!fn_run_cb) continue;

                memset(guest_ptr(g_cb_param_va), 0, 256u);
                memcpy(guest_ptr(g_cb_param_va), ev.data, ev.size);
                uint32_t arg1[1] = { g_cb_param_va };
                dmc_hle_log("STEAM_CB", "Callback iCB=0x%X cb=0x%08X -> Run(pvParam) fn=0x%08X",
                            ev.i_callback, cb_va, fn_run_cb);
                steam_invoke_thiscall(c, fn_run_cb, cb_va, arg1, 1u);
            }
        }

        g_in_run_callbacks = 0;
    }
    hle_ret_cdecl(c, 0u);
}
static void steam_Apps(CPU *c)           { init_steam_proxies(); hle_ret_cdecl(c, g_steam_apps_va); }
static void steam_User(CPU *c)           { init_steam_proxies(); hle_ret_cdecl(c, g_steam_user_va); }
static void steam_Friends(CPU *c)        { init_steam_proxies(); hle_ret_cdecl(c, g_steam_friends_va); }
static void steam_UserStats(CPU *c)      { init_steam_proxies(); hle_ret_cdecl(c, g_steam_stats_va); }
static void steam_RemoteStorage(CPU *c)  { init_steam_proxies(); hle_ret_cdecl(c, g_steam_storage_va); }
static void steam_Utils(CPU *c)          { init_steam_proxies(); hle_ret_cdecl(c, g_steam_utils_va); }
static void steam_MMServers(CPU *c)      { init_steam_proxies(); hle_ret_cdecl(c, g_steam_mm_va); }
static void steam_GS(CPU *c)             { init_steam_proxies(); hle_ret_cdecl(c, g_steam_gs_va); }
static void steam_GSStats(CPU *c)        { init_steam_proxies(); hle_ret_cdecl(c, g_steam_gs_stats_va); }
static void steam_GSInit(CPU *c)         { hle_ret_cdecl(c, 0u); }
static void steam_GSGetSteamID(CPU *c)   { hle_ret_cdecl64(c, 0x0110000100001234ULL); }

static const dmc_hle_reg_entry_t k_steam_table[] = {
    { "steam_api.dll", "SteamAPI_Init",                steam_Init },
    { "steam_api.dll", "SteamAPI_Shutdown",            steam_Shutdown },
    { "steam_api.dll", "SteamAPI_RunCallbacks",        steam_RunCallbacks },
    { "steam_api.dll", "SteamAPI_RegisterCallback",    steam_RegisterCallback },
    { "steam_api.dll", "SteamAPI_UnregisterCallback",  steam_UnregisterCallback },
    { "steam_api.dll", "SteamAPI_RegisterCallResult",  steam_RegisterCallResult },
    { "steam_api.dll", "SteamAPI_UnregisterCallResult",steam_UnregisterCallResult },
    { "steam_api.dll", "SteamApps",                    steam_Apps },
    { "steam_api.dll", "SteamUser",                    steam_User },
    { "steam_api.dll", "SteamFriends",                 steam_Friends },
    { "steam_api.dll", "SteamUserStats",               steam_UserStats },
    { "steam_api.dll", "SteamRemoteStorage",           steam_RemoteStorage },
    { "steam_api.dll", "SteamUtils",                   steam_Utils },
    { "steam_api.dll", "SteamMatchmakingServers",      steam_MMServers },
    { "steam_api.dll", "SteamGameServer",              steam_GS },
    { "steam_api.dll", "SteamGameServerStats",         steam_GSStats },
    { "steam_api.dll", "SteamGameServer_Init",         steam_GSInit },
    { "steam_api.dll", "SteamGameServer_Shutdown",     steam_Shutdown },
    { "steam_api.dll", "SteamGameServer_RunCallbacks", steam_RunCallbacks },
    { "steam_api.dll", "SteamGameServer_BSecure",      steam_Shutdown },
    { "steam_api.dll", "SteamGameServer_GetSteamID",   steam_GSGetSteamID },
};

void dmc_register_steam_api_hle(void) {
    g_steam_apps_va = g_steam_user_va = g_steam_friends_va = 0u;
    g_steam_stats_va = g_steam_storage_va = g_steam_utils_va = 0u;
    g_steam_mm_va = g_steam_gs_va = g_steam_gs_stats_va = 0u;
    g_str_empty_va = g_rs_name_va = g_cb_param_va = g_lb_names_va = 0u;
    g_lb_count = g_cr_payload_count = 0u;
    g_next_api_call = 1ULL;
    g_cb_count = g_cr_count = g_ev_count = g_cb_gen = 0u;
    g_in_run_callbacks = 0;
    dmc_hle_register_table(k_steam_table, sizeof(k_steam_table) / sizeof(k_steam_table[0]));
}
