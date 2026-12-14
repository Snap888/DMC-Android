/*
 * shims/editor_stubs.c — Clean Stubs for EasyHook32.dll and wxWidgets __xc Static Inits
 * (Bink Video HLE moved to native FFmpeg-backed shims/bink_ffmpeg_hle.c in Phase 6!)
 */
#include "hle_bridge32.h"

/* EasyHook32.dll: only hooks User32!GetCursorPos once (HANDOFF.md 1.1) — return error */
static void eh_LhInstallHook(CPU *c)         { hle_ret_stdcall(c, 4, 0xC0000001u); }
static void eh_LhSetInclusiveACL(CPU *c)     { hle_ret_stdcall(c, 3, 0xC0000001u); }
static void eh_LhSetGlobalExclusiveACL(CPU *c){ hle_ret_stdcall(c, 2, 0xC0000001u); }

/* wxWidgets static-init functions confirmed reachable from __xc_a..__xc_z */
static uint32_t g_wx_next_evt = 20000u;
static void wx_NewEventType(CPU *c)          { hle_ret_cdecl(c, g_wx_next_evt++); }
static void wx_GetXRCID(CPU *c)              { hle_ret_cdecl(c, 1u); }
static void wx_ctor0(CPU *c)                 { hle_ret_thiscall(c, 0, c->ecx); }
static void wx_ctor1(CPU *c)                 { hle_ret_thiscall(c, 1, c->ecx); }
static void wx_ctor4(CPU *c)                 { hle_ret_thiscall(c, 4, c->ecx); }
static void wx_ctor5(CPU *c)                 { hle_ret_thiscall(c, 5, c->ecx); }
static void wx_void0(CPU *c)                 { hle_ret_thiscall(c, 0, 0u); }

static const dmc_hle_reg_entry_t k_editor_stubs_table[] = {
    /* EasyHook32.dll */
    { "easyhook32.dll", "_LhInstallHook@16",         eh_LhInstallHook },
    { "easyhook32.dll", "_LhSetInclusiveACL@12",     eh_LhSetInclusiveACL },
    { "easyhook32.dll", "_LhSetGlobalExclusiveACL@8",eh_LhSetGlobalExclusiveACL },
    /* Verified wxWidgets __xc initializers */
    { "wxmsw28u_vc_custom.dll",   "?wxNewEventType@@YAHXZ", wx_NewEventType },
    { "wxmsw28u_vc_custom.dll",   "?Register@wxClassInfo@@IAEXXZ", wx_void0 },
    { "wxmsw28u_vc_custom.dll",   "??0wxEventHashTable@@QAE@ABUwxEventTable@@@Z", wx_ctor1 },
    { "wxmsw28u_vc_custom.dll",   "??0wxEventTableEntry@@QAE@ABHHHP8wxObject@@AEXAAVwxEvent@@@ZPAV1@@Z", wx_ctor5 },
    { "wxmsw28u_vc_custom.dll",   "??0wxEventTableEntryBase@@QAE@HHP8wxObject@@AEXAAVwxEvent@@@ZPAV1@@Z", wx_ctor4 },
    { "wxmsw28u_vc_custom.dll",   "??0wxClassInfo@@QAE@PB_WPBV0@1HP6APAVwxObject@@XZ@Z", wx_ctor5 },
    { "wxmsw28u_core_vc_custom.dll", "??0wxBitmap@@QAE@XZ", wx_ctor0 },
    { "wxmsw28u_core_vc_custom.dll", "??0wxColour@@QAE@EEEE@Z", wx_ctor4 },
    { "wxmsw28u_xrc_vc_custom.dll",  "?GetXRCID@wxXmlResource@@SAHPB_WH@Z", wx_GetXRCID },
};

void dmc_register_editor_stubs_hle(void) {
    dmc_hle_register_table(k_editor_stubs_table, sizeof(k_editor_stubs_table) / sizeof(k_editor_stubs_table[0]));
}
