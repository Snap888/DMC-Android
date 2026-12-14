/*
 * shims/msvcp100_hle.c — All 17 MSVCP100.dll C++ STL Imports (MSVC 2010 x86-32 ABI)
 */
#include "hle_bridge32.h"

static void cp_this0_ret0(CPU *c)      { hle_ret_thiscall(c, 0, 0u); }
static void cp_this0_ret_this(CPU *c)  { hle_ret_thiscall(c, 0, c->ecx); }
static void cp_this1_ret_this(CPU *c)  { hle_ret_thiscall(c, 1, c->ecx); }
static void cp_cdecl_ret0(CPU *c)      { hle_ret_cdecl(c, 0u); }

static void cp_setstate(CPU *c)        { hle_ret_thiscall(c, 2, 0u); } /* (int, bool) = 8 bytes */
static void cp_sputn(CPU *c) {
    /* __thiscall streamsize sputn(const char* s, streamsize n):
     * x86-32 streamsize in MSVC 2010 is int64_t (8 bytes)! So args = 4 + 8 = 12 bytes */
    uint64_t n = hle_arg64(c, 2);
    c->eax = (uint32_t)(n & 0xFFFFFFFFu);
    c->edx = (uint32_t)(n >> 32);
    c->esp += 4u + 12u;
}
static void cp_sputc(CPU *c)           { hle_ret_thiscall(c, 1, hle_arg(c, 1) & 0xFFu); }
static void cp_endl(CPU *c)            { hle_ret_cdecl(c, hle_arg(c, 1)); }
static void cp_xlength_err(CPU *c) {
    uint32_t msg = hle_arg(c, 1);
    dmc_hle_log("MSVCP100", "std::_Xlength_error('%s')", msg ? (const char *)guest_ptr(msg) : "?");
    hle_ret_cdecl(c, 0u);
}
static void cp_xout_of_range(CPU *c) {
    uint32_t msg = hle_arg(c, 1);
    dmc_hle_log("MSVCP100", "std::_Xout_of_range('%s')", msg ? (const char *)guest_ptr(msg) : "?");
    hle_ret_cdecl(c, 0u);
}

static const dmc_hle_reg_entry_t k_msvcp100_table[] = {
    { "msvcp100.dll", "?_Decref@facet@locale@std@@QAEPAV123@XZ",                                 cp_this0_ret0 },
    { "msvcp100.dll", "?_Lockit_ctor@_Lockit@std@@SAXH@Z",                                       cp_cdecl_ret0 },
    { "msvcp100.dll", "?_Lockit_dtor@_Lockit@std@@SAXH@Z",                                       cp_cdecl_ret0 },
    { "msvcp100.dll", "?_Xlength_error@std@@YAXPBD@Z",                                           cp_xlength_err },
    { "msvcp100.dll", "?_Xout_of_range@std@@YAXPBD@Z",                                           cp_xout_of_range },
    { "msvcp100.dll", "?_Orphan_all@_Container_base0@std@@QAEXXZ",                               cp_this0_ret0 },
    { "msvcp100.dll", "??1_Container_base12@std@@QAE@XZ",                                        cp_this0_ret0 },
    { "msvcp100.dll", "?flush@?$basic_ostream@DU?$char_traits@D@std@@@std@@QAEAAV12@XZ",         cp_this0_ret_this },
    { "msvcp100.dll", "?_Osfx@?$basic_ostream@DU?$char_traits@D@std@@@std@@QAEXXZ",              cp_this0_ret0 },
    { "msvcp100.dll", "?uncaught_exception@std@@YA_NXZ",                                         cp_cdecl_ret0 },
    { "msvcp100.dll", "?setstate@?$basic_ios@DU?$char_traits@D@std@@@std@@QAEXH_N@Z",            cp_setstate },
    { "msvcp100.dll", "?sputn@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QAE_JPBD_J@Z",      cp_sputn },
    { "msvcp100.dll", "?sputc@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QAEHD@Z",           cp_sputc },
    { "msvcp100.dll", "??6?$basic_ostream@DU?$char_traits@D@std@@@std@@QAEAAV01@P6AAAV01@AAV01@@Z@Z", cp_this1_ret_this },
    { "msvcp100.dll", "??6?$basic_ostream@DU?$char_traits@D@std@@@std@@QAEAAV01@H@Z",            cp_this1_ret_this },
    { "msvcp100.dll", "?endl@std@@YAAAV?$basic_ostream@DU?$char_traits@D@std@@@1@AAV21@@Z",      cp_endl },
};

void dmc_register_msvcp100_hle(void) {
    dmc_hle_register_table(k_msvcp100_table, sizeof(k_msvcp100_table) / sizeof(k_msvcp100_table[0]));
}
