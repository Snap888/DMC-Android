#ifdef _WIN32
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0600
#endif
#endif

#include "hle_bridge32.h"
#include "d3d9_dxvk_bridge.h"
#include "recomp_dispatch.h"

#include <ctype.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
typedef CRITICAL_SECTION hle_mutex_t;
static inline void hle_lock_init(hle_mutex_t *m)    { InitializeCriticalSection(m); }
static inline void hle_lock_destroy(hle_mutex_t *m) { DeleteCriticalSection(m); }
static inline void hle_lock(hle_mutex_t *m)         { EnterCriticalSection(m); }
static inline void hle_unlock(hle_mutex_t *m)       { LeaveCriticalSection(m); }

static SRWLOCK            g_pause_mu = SRWLOCK_INIT;
static CONDITION_VARIABLE g_pause_cv = CONDITION_VARIABLE_INIT;
static inline void pause_lock(void)           { AcquireSRWLockExclusive(&g_pause_mu); }
static inline void pause_unlock(void)         { ReleaseSRWLockExclusive(&g_pause_mu); }
static inline void pause_cond_wait(void)      { SleepConditionVariableSRW(&g_pause_cv, &g_pause_mu, INFINITE, 0); }
static inline void pause_cond_broadcast(void) { WakeAllConditionVariable(&g_pause_cv); }
#else
#include <pthread.h>
#include <sys/mman.h>
#include <unistd.h>
#ifdef __ANDROID__
#include <android/log.h>
#endif
typedef pthread_mutex_t hle_mutex_t;
static inline void hle_lock_init(hle_mutex_t *m)    { pthread_mutex_init(m, NULL); }
static inline void hle_lock_destroy(hle_mutex_t *m) { pthread_mutex_destroy(m); }
static inline void hle_lock(hle_mutex_t *m)         { pthread_mutex_lock(m); }
static inline void hle_unlock(hle_mutex_t *m)       { pthread_mutex_unlock(m); }

static pthread_mutex_t g_pause_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_pause_cv = PTHREAD_COND_INITIALIZER;
static inline void pause_lock(void)           { pthread_mutex_lock(&g_pause_mu); }
static inline void pause_unlock(void)         { pthread_mutex_unlock(&g_pause_mu); }
static inline void pause_cond_wait(void)      { pthread_cond_wait(&g_pause_cv, &g_pause_mu); }
static inline void pause_cond_broadcast(void) { pthread_cond_broadcast(&g_pause_cv); }
#endif

/* =========================================================================
 * Native Engine Freeze / Pause & Pause-Compensated Monotonic Guest Clock
 * ========================================================================= */
dmc_pause_state_t g_dmc_pause_state;

void dmc_timer_init_once(void) {
    if (__builtin_expect(__atomic_load_n(&g_dmc_pause_state.qpc_freq, __ATOMIC_ACQUIRE) != 0ULL, 1)) {
        return;
    }
    pause_lock();
    if (__atomic_load_n(&g_dmc_pause_state.qpc_freq, __ATOMIC_RELAXED) == 0ULL) {
#ifdef _WIN32
        LARGE_INTEGER li;
        uint64_t f = (QueryPerformanceFrequency(&li) && li.QuadPart > 0)
                     ? (uint64_t)li.QuadPart : 10000000ULL;
        g_dmc_pause_state.ns_mult = 0ULL;
        g_dmc_pause_state.ms_mult = 0ULL;
        __atomic_store_n(&g_dmc_pause_state.qpc_freq, f, __ATOMIC_RELEASE);
#elif defined(__aarch64__)
        uint64_t f = 0ULL;
        __asm__ __volatile__("mrs %0, cntfrq_el0" : "=r"(f));
        if (f >= 1000ULL) {
            g_dmc_pause_state.ns_mult = (uint64_t)(((((__uint128_t)1000000000ULL) << 32) + (f >> 1)) / f);
            g_dmc_pause_state.ms_mult = (uint64_t)(((((__uint128_t)1000ULL) << 40) + (f >> 1)) / f);
            __atomic_store_n(&g_dmc_pause_state.qpc_freq, f, __ATOMIC_RELEASE);
        } else {
            g_dmc_pause_state.ns_mult = 0ULL;
            g_dmc_pause_state.ms_mult = 0ULL;
            __atomic_store_n(&g_dmc_pause_state.qpc_freq, 1ULL, __ATOMIC_RELEASE);
        }
#else
        g_dmc_pause_state.ns_mult = 0ULL;
        g_dmc_pause_state.ms_mult = 0ULL;
        __atomic_store_n(&g_dmc_pause_state.qpc_freq, 1000000000ULL, __ATOMIC_RELEASE);
#endif
    }
    pause_unlock();
}

static inline uint64_t dmc_raw_qpc_ticks(void) {
#ifdef _WIN32
    LARGE_INTEGER li;
    QueryPerformanceCounter(&li);
    return (uint64_t)li.QuadPart;
#elif defined(__aarch64__)
    if (__builtin_expect(__atomic_load_n(&g_dmc_pause_state.qpc_freq, __ATOMIC_ACQUIRE) > 1ULL, 1)) {
        uint64_t v;
        __asm__ __volatile__("isb\n\tmrs %0, cntvct_el0" : "=r"(v));
        return v;
    }
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
#endif
}

static inline uint64_t dmc_ticks_to_ns(uint64_t ticks) {
#ifdef _WIN32
    uint64_t freq = __atomic_load_n(&g_dmc_pause_state.qpc_freq, __ATOMIC_ACQUIRE);
    if (__builtin_expect(freq == 0ULL, 0)) {
        dmc_timer_init_once();
        freq = __atomic_load_n(&g_dmc_pause_state.qpc_freq, __ATOMIC_ACQUIRE);
    }
#if defined(__SIZEOF_INT128__)
    return (uint64_t)(((__uint128_t)ticks * 1000000000ULL) / freq);
#else
    return (ticks / freq) * 1000000000ULL + ((ticks % freq) * 1000000000ULL) / freq;
#endif
#elif defined(__aarch64__)
    uint64_t freq = __atomic_load_n(&g_dmc_pause_state.qpc_freq, __ATOMIC_ACQUIRE);
    if (__builtin_expect(freq > 1ULL, 1)) {
        return (uint64_t)(((__uint128_t)ticks * g_dmc_pause_state.ns_mult) >> 32);
    }
    return ticks;
#else
    return ticks;
#endif
}

static inline uint32_t dmc_ticks_to_ms(uint64_t ticks) {
#if !defined(_WIN32) && defined(__aarch64__)
    uint64_t freq = __atomic_load_n(&g_dmc_pause_state.qpc_freq, __ATOMIC_ACQUIRE);
    if (__builtin_expect(freq > 1ULL, 1)) {
        return (uint32_t)(((__uint128_t)ticks * g_dmc_pause_state.ms_mult) >> 40);
    }
    return (uint32_t)(ticks / 1000000ULL);
#else
    return (uint32_t)(dmc_ticks_to_ns(ticks) / 1000000ULL);
#endif
}

uint64_t dmc_guest_qpc_freq(void) {
    dmc_timer_init_once();
    uint64_t f = __atomic_load_n(&g_dmc_pause_state.qpc_freq, __ATOMIC_ACQUIRE);
    return (f > 1ULL) ? f : 1000000000ULL;
}

uint64_t dmc_guest_qpc_ticks(void) {
    dmc_timer_init_once();
    for (;;) {
        uint32_t s1 = __atomic_load_n(&g_dmc_pause_state.seq, __ATOMIC_ACQUIRE);
        if (__builtin_expect((s1 & 1u) != 0u, 0)) continue;
        int      p     = __atomic_load_n(&g_dmc_pause_state.paused, __ATOMIC_RELAXED);
        uint64_t accum = __atomic_load_n(&g_dmc_pause_state.accum_ticks, __ATOMIC_RELAXED);
        uint64_t val;
        if (__builtin_expect(p == 0, 1)) {
            uint64_t raw = dmc_raw_qpc_ticks();
            val = (raw >= accum) ? (raw - accum) : 0ULL;
        } else {
            uint64_t st = __atomic_load_n(&g_dmc_pause_state.start_ticks, __ATOMIC_RELAXED);
            val = (st >= accum) ? (st - accum) : 0ULL;
        }
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        uint32_t s2 = __atomic_load_n(&g_dmc_pause_state.seq, __ATOMIC_ACQUIRE);
        if (__builtin_expect(s1 == s2, 1)) return val;
    }
}

uint64_t dmc_guest_mono_ns(void) {
    return dmc_ticks_to_ns(dmc_guest_qpc_ticks());
}

uint32_t dmc_guest_tick_ms(void) {
    return dmc_ticks_to_ms(dmc_guest_qpc_ticks());
}

static uint64_t dmc_engine_paused_ticks_native(int has_raw, uint64_t raw_now) {
    dmc_timer_init_once();
    for (;;) {
        uint32_t s1 = __atomic_load_n(&g_dmc_pause_state.seq, __ATOMIC_ACQUIRE);
        if (__builtin_expect((s1 & 1u) != 0u, 0)) continue;
        int      p     = __atomic_load_n(&g_dmc_pause_state.paused, __ATOMIC_RELAXED);
        uint64_t accum = __atomic_load_n(&g_dmc_pause_state.accum_ticks, __ATOMIC_RELAXED);
        uint64_t total = accum;
        if (__builtin_expect(p != 0, 0)) {
            uint64_t st  = __atomic_load_n(&g_dmc_pause_state.start_ticks, __ATOMIC_RELAXED);
            uint64_t raw = has_raw ? raw_now : dmc_raw_qpc_ticks();
            if (raw > st) total += (raw - st);
        }
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        uint32_t s2 = __atomic_load_n(&g_dmc_pause_state.seq, __ATOMIC_ACQUIRE);
        if (__builtin_expect(s1 == s2, 1)) return total;
    }
}

uint64_t dmc_engine_paused_ns(void) {
    return dmc_ticks_to_ns(dmc_engine_paused_ticks_native(0, 0ULL));
}

uint64_t dmc_engine_paused_qpc_ticks(uint64_t raw_now, uint64_t freq) {
    uint64_t native_freq = dmc_guest_qpc_freq();
    if (freq == 0ULL || freq == native_freq) {
        return dmc_engine_paused_ticks_native(raw_now != 0ULL, raw_now);
    }
    uint64_t ns = dmc_engine_paused_ns();
#if defined(__SIZEOF_INT128__)
    return (uint64_t)(((__uint128_t)ns * freq) / 1000000000ULL);
#else
    return (ns / 1000000000ULL) * freq + ((ns % 1000000000ULL) * freq) / 1000000000ULL;
#endif
}

void dmc_engine_set_paused(int paused) {
    int want = paused ? 1 : 0;
    dmc_timer_init_once();

    pause_lock();
    int cur = __atomic_load_n(&g_dmc_pause_state.paused, __ATOMIC_RELAXED);
    if (want == cur) {
        pause_unlock();
        return;
    }

    uint32_t seq = __atomic_load_n(&g_dmc_pause_state.seq, __ATOMIC_RELAXED);
    __atomic_store_n(&g_dmc_pause_state.seq, seq + 1u, __ATOMIC_RELEASE);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);

    uint64_t now = dmc_raw_qpc_ticks();
    uint64_t accum_after = __atomic_load_n(&g_dmc_pause_state.accum_ticks, __ATOMIC_RELAXED);
    if (want) {
        __atomic_store_n(&g_dmc_pause_state.start_ticks, now, __ATOMIC_RELAXED);
        __atomic_store_n(&g_dmc_pause_state.paused, 1, __ATOMIC_RELEASE);
    } else {
        uint64_t st    = __atomic_load_n(&g_dmc_pause_state.start_ticks, __ATOMIC_RELAXED);
        uint64_t delta = (now > st) ? (now - st) : 0ULL;
        accum_after += delta;
        __atomic_store_n(&g_dmc_pause_state.accum_ticks, accum_after, __ATOMIC_RELAXED);
        __atomic_store_n(&g_dmc_pause_state.start_ticks, 0ULL, __ATOMIC_RELAXED);
        __atomic_store_n(&g_dmc_pause_state.paused, 0, __ATOMIC_RELEASE);
    }

    __atomic_store_n(&g_dmc_pause_state.seq, seq + 2u, __ATOMIC_RELEASE);
    if (!want) {
        pause_cond_broadcast();
    }
    pause_unlock();

    dmc_hle_log("PAUSE", "Engine %s (accum_paused=%.1fms)",
                want ? "PAUSED" : "RESUMED",
                (double)dmc_ticks_to_ns(accum_after) / 1e6);
}

void dmc_engine_pause_safepoint_slow(void) {
    pause_lock();
    while (__atomic_load_n(&g_dmc_pause_state.paused, __ATOMIC_ACQUIRE) != 0) {
        pause_cond_wait();
    }
    pause_unlock();
}

/* =========================================================================
 * Static Registry & Direct O(1) Sentinel Slot Table
 * ========================================================================= */
#define MAX_HLE_REG_ENTRIES  4096u
#define DYNAMIC_SLOT_START   16384u
#define COM_ARENA_START      DMC_VA_COM_PROXY_BASE
#define COM_ARENA_END        (DMC_VA_COM_PROXY_BASE + 0x00F00000u) /* 15 MB */

typedef struct {
    char         dll_lower[64];
    char         func_name[128];
    dmc_hle_fn_t fn;
    uint32_t     cached_sentinel;
} hle_reg_slot_t;

typedef struct {
    dmc_hle_fn_t fn;
    uint32_t     auto_pop_bytes; /* used when fn == auto_editor_stub */
    int          is_editor_stub;
    char         label[160];
} hle_slot_meta_t;

static dmc_hle_env_t   g_env;
static int             g_hle_ready = 0;
static hle_mutex_t     g_hle_lock;

static hle_reg_slot_t  g_reg[MAX_HLE_REG_ENTRIES];
static uint32_t        g_reg_count = 0u;

static hle_slot_meta_t g_slots[DMC_HLE_MAX_SLOTS];
static uint32_t        g_next_dynamic_slot = DYNAMIC_SLOT_START;

/* 32-bit guest COM & static data bump allocator in 0x12000000..0x12EFFFFF */
static uint32_t        g_com_cursor    = COM_ARENA_START;
static uint32_t        g_com_committed = COM_ARENA_START;

dmc_hle_env_t *dmc_hle_env(void) {
    return &g_env;
}

/* =========================================================================
 * Portable Logging & String Utilities
 * ========================================================================= */
void dmc_hle_log(const char *tag, const char *fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
#ifdef __ANDROID__
    __android_log_print(ANDROID_LOG_INFO, tag ? tag : "DmCRecomp", "%s", buf);
#else
    fprintf(stderr, "[%s] %s\n", tag ? tag : "HLE", buf);
#endif
}

int dmc_stricmp(const char *a, const char *b) {
    if (!a && !b) return 0;
    if (!a) return -1;
    if (!b) return 1;
    while (*a && *b) {
        unsigned char ca = (unsigned char)*a++;
        unsigned char cb = (unsigned char)*b++;
        if (ca >= 'A' && ca <= 'Z') ca = (unsigned char)(ca - 'A' + 'a');
        if (cb >= 'A' && cb <= 'Z') cb = (unsigned char)(cb - 'A' + 'a');
        if (ca != cb) return (int)ca - (int)cb;
    }
    return (int)(unsigned char)*a - (int)(unsigned char)*b;
}

int dmc_strnicmp(const char *a, const char *b, size_t n) {
    if (!a && !b) return 0;
    if (!a) return -1;
    if (!b) return 1;
    for (size_t i = 0; i < n; ++i) {
        unsigned char ca = (unsigned char)a[i];
        unsigned char cb = (unsigned char)b[i];
        if (ca >= 'A' && ca <= 'Z') ca = (unsigned char)(ca - 'A' + 'a');
        if (cb >= 'A' && cb <= 'Z') cb = (unsigned char)(cb - 'A' + 'a');
        if (ca != cb || ca == 0) return (int)ca - (int)cb;
    }
    return 0;
}

/* =========================================================================
 * Portable UTF-16LE (uint16_t*) <-> UTF-8 Conversion (AGENTS.md 3.3)
 * ========================================================================= */
size_t dmc_utf16_len(const uint16_t *w) {
    if (!w) return 0;
    size_t n = 0;
    while (w[n] != 0u) n++;
    return n;
}

size_t dmc_utf16_to_utf8(const uint16_t *src, int src_wchars, char *dst, size_t dst_cap) {
    if (!src || !dst || dst_cap == 0) {
        if (dst && dst_cap > 0) dst[0] = '\0';
        return 0;
    }
    size_t slen = (src_wchars < 0) ? dmc_utf16_len(src) : (size_t)src_wchars;
    size_t out = 0;
    for (size_t i = 0; i < slen; ++i) {
        uint32_t cp = src[i];
        if (cp == 0u && src_wchars < 0) break;
        if (cp >= 0xD800u && cp <= 0xDBFFu && i + 1 < slen) {
            uint32_t lo = src[i + 1];
            if (lo >= 0xDC00u && lo <= 0xDFFFu) {
                cp = 0x10000u + (((cp - 0xD800u) << 10) | (lo - 0xDC00u));
                i++;
            }
        }
        if (cp < 0x80u) {
            if (out + 1 >= dst_cap) break;
            dst[out++] = (char)cp;
        } else if (cp < 0x800u) {
            if (out + 2 >= dst_cap) break;
            dst[out++] = (char)(0xC0u | (cp >> 6));
            dst[out++] = (char)(0x80u | (cp & 0x3Fu));
        } else if (cp < 0x10000u) {
            if (out + 3 >= dst_cap) break;
            dst[out++] = (char)(0xE0u | (cp >> 12));
            dst[out++] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
            dst[out++] = (char)(0x80u | (cp & 0x3Fu));
        } else {
            if (out + 4 >= dst_cap) break;
            dst[out++] = (char)(0xF0u | (cp >> 18));
            dst[out++] = (char)(0x80u | ((cp >> 12) & 0x3Fu));
            dst[out++] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
            dst[out++] = (char)(0x80u | (cp & 0x3Fu));
        }
    }
    dst[out] = '\0';
    return out;
}

size_t dmc_utf8_to_utf16(const char *src, int src_bytes, uint16_t *dst, size_t dst_wcap) {
    if (!src || !dst || dst_wcap == 0) {
        if (dst && dst_wcap > 0) dst[0] = 0u;
        return 0;
    }
    size_t slen = (src_bytes < 0) ? strlen(src) : (size_t)src_bytes;
    size_t out = 0;
    size_t i = 0;
    while (i < slen && out + 1 < dst_wcap) {
        uint8_t b = (uint8_t)src[i];
        uint32_t cp = 0;
        if (b < 0x80u) {
            cp = b;
            i += 1;
        } else if ((b & 0xE0u) == 0xC0u && i + 1 < slen) {
            cp = ((uint32_t)(b & 0x1Fu) << 6) | ((uint32_t)src[i + 1] & 0x3Fu);
            i += 2;
        } else if ((b & 0xF0u) == 0xE0u && i + 2 < slen) {
            cp = ((uint32_t)(b & 0x0Fu) << 12)
               | (((uint32_t)src[i + 1] & 0x3Fu) << 6)
               | ((uint32_t)src[i + 2] & 0x3Fu);
            i += 3;
        } else if ((b & 0xF8u) == 0xF0u && i + 3 < slen) {
            cp = ((uint32_t)(b & 0x07u) << 18)
               | (((uint32_t)src[i + 1] & 0x3Fu) << 12)
               | (((uint32_t)src[i + 2] & 0x3Fu) << 6)
               | ((uint32_t)src[i + 3] & 0x3Fu);
            i += 4;
        } else {
            cp = '?';
            i += 1;
        }
        if (cp <= 0xFFFFu) {
            dst[out++] = (uint16_t)cp;
        } else if (out + 2 < dst_wcap) {
            cp -= 0x10000u;
            dst[out++] = (uint16_t)(0xD800u | (cp >> 10));
            dst[out++] = (uint16_t)(0xDC00u | (cp & 0x3FFu));
        } else {
            break;
        }
    }
    dst[out] = 0u;
    return out;
}

size_t dmc_guest_wstr_to_utf8(uint32_t guest_va, char *dst, size_t dst_cap) {
    if (!dst || dst_cap == 0) return 0;
    if (!guest_va || !g_guest_mem) { dst[0] = '\0'; return 0; }
    return dmc_utf16_to_utf8((const uint16_t *)guest_ptr(guest_va), -1, dst, dst_cap);
}

size_t dmc_utf8_to_guest_wstr(const char *src, uint32_t guest_va, size_t dst_wcap) {
    if (!guest_va || !g_guest_mem || dst_wcap == 0) return 0;
    return dmc_utf8_to_utf16(src ? src : "", -1, (uint16_t *)guest_ptr(guest_va), dst_wcap);
}

/* =========================================================================
 * MSVC Mangled Symbol Classifier (Data Imports & Calling-Convention Stack Pop)
 * ========================================================================= */
int dmc_msvc_is_data_import(const char *name) {
    if (!name || !*name) return 0;
    if (strcmp(name, "_HUGE") == 0 ||
        strcmp(name, "_fmode") == 0 ||
        strcmp(name, "_acmdln") == 0 ||
        strcmp(name, "_wcmdln") == 0 ||
        strcmp(name, "_commode") == 0 ||
        strcmp(name, "_adjust_fdiv") == 0 ||
        strcmp(name, "_pctype") == 0 ||
        strcmp(name, "_mbctype") == 0) {
        return 1;
    }
    if (name[0] == '?') {
        const char *at2 = strstr(name, "@@");
        if (at2 && at2[2] >= '0' && at2[2] <= '7') {
            return 1; /* Static data / vtable (`@@6B@`, `@@3HB`, `@@2V...`, `@@1U...`) */
        }
    }
    return 0;
}

/* Best-effort MSVC 32-bit mangled parameter byte counter for unused editor stubs */
static const char *skip_msvc_qualname(const char *p) {
    /* MSVC qualified name: sequence of (digit backref '0'..'9' | ident'@'), ended by '@' */
    while (*p && *p != '@') {
        if (*p >= '0' && *p <= '9') {
            p++;
        } else {
            while (*p && *p != '@') p++;
            if (*p == '@') p++;
        }
    }
    if (*p == '@') p++;
    return p;
}

static const char *skip_msvc_type(const char *p, uint32_t *out_bytes) {
    uint32_t sz = 4u;
    if (*p >= '0' && *p <= '9') {
        p++;
    } else if (*p == 'N' || *p == 'O') {
        sz = 8u; p++;
    } else if (*p == '_' && (p[1] == 'J' || p[1] == 'K')) {
        sz = 8u; p += 2;
    } else if (*p == '_') {
        p += (p[1] ? 2 : 1);
    } else if (*p == 'P' || *p == 'A' || *p == 'Q' || *p == 'B') {
        p++;
        if (*p == '6' || *p == '8') {
            const char *e = strstr(p, "@Z");
            p = e ? e + 2 : p + 1;
        } else {
            if (*p && strchr("ABCD", *p)) p++;
            if (*p == '_') p += (p[1] ? 2 : 1);
            else if (*p == 'V' || *p == 'U') p = skip_msvc_qualname(p + 1);
            else if (*p == 'W') p = skip_msvc_qualname(p[1] ? p + 2 : p + 1);
            else if (*p) p++;
        }
    } else if (*p == 'V' || *p == 'U') {
        p = skip_msvc_qualname(p + 1);
    } else if (*p == 'W') {
        p = skip_msvc_qualname(p[1] ? p + 2 : p + 1);
    } else if (*p) {
        p++;
    }
    if (out_bytes) *out_bytes = sz;
    return p;
}

uint32_t dmc_msvc_mangled_pop_bytes(const char *name) {
    if (!name || !*name) return 0u;
    /* Check explicit stdcall @N suffix (e.g., _LhInstallHook@16, _BinkOpen@8) */
    if (name[0] == '_') {
        const char *at = strrchr(name, '@');
        if (at && at[1] >= '0' && at[1] <= '9') {
            return (uint32_t)atoi(at + 1);
        }
        return 0u;
    }
    if (name[0] != '?') return 0u;

    /* Known wxWidgets __xc static-init constructors verified in DMC-DevilMayCry.exe */
    if (strcmp(name, "??0wxBitmap@@QAE@XZ") == 0) return 0u;
    if (strcmp(name, "??0wxColour@@QAE@EEEE@Z") == 0) return 16u;
    if (strcmp(name, "??0wxEventHashTable@@QAE@ABUwxEventTable@@@Z") == 0) return 4u;
    if (strcmp(name, "??0wxEventTableEntry@@QAE@ABHHHP8wxObject@@AEXAAVwxEvent@@@ZPAV1@@Z") == 0) return 20u;
    if (strcmp(name, "??0wxEventTableEntryBase@@QAE@HHP8wxObject@@AEXAAVwxEvent@@@ZPAV1@@Z") == 0) return 16u;
    if (strcmp(name, "??0wxClassInfo@@QAE@PB_WPBV0@1HP6APAVwxObject@@XZ@Z") == 0) return 20u;
    if (strcmp(name, "?Register@wxClassInfo@@IAEXXZ") == 0) return 0u;
    if (strcmp(name, "?OnActivate@wxTopLevelWindowMSW@@QAEXAAVwxActivateEvent@@@Z") == 0) return 4u;

    const char *at2 = strstr(name, "@@");
    if (!at2) return 0u;
    const char *p = at2 + 2;
    /* Determine if callee cleans stack:
     *   Y/S + A = __cdecl (caller cleans -> 0)
     *   Q/U/I/M/E/A/C + A/B + E = __thiscall (callee cleans)
     *   any + G = __stdcall (callee cleans) */
    int callee_cleans = 0;
    if (*p == 'Y' || *p == 'S') {
        if (p[1] == 'G') { callee_cleans = 1; p += 2; }
        else return 0u; /* __cdecl */
    } else if (strchr("QUIMEAC", *p) != NULL) {
        if (p[1] && p[2] == 'E') { callee_cleans = 1; p += 3; }
        else if (p[1] == 'A' || p[1] == 'B') { callee_cleans = 1; p += 2; }
        else return 0u;
    } else {
        return 0u;
    }
    if (!callee_cleans) return 0u;

    /* Constructors/destructors (`??0` / `??1`) have `@` instead of return type */
    if (name[1] == '?' && (name[2] == '0' || name[2] == '1')) {
        if (*p == '@') p++;
    } else {
        p = skip_msvc_type(p, NULL);
    }

    if (*p == 'X') return 0u; /* (void) */
    uint32_t bytes = 0u;
    while (*p && *p != '@' && *p != 'Z') {
        uint32_t arg_sz = 0u;
        p = skip_msvc_type(p, &arg_sz);
        bytes += arg_sz;
    }
    return bytes;
}

/* =========================================================================
 * 32-Bit Guest COM Proxy & Static Data Allocator (0x12000000..0x12EFFFFF)
 * ========================================================================= */
uint32_t dmc_com_alloc(uint32_t size, uint32_t align) {
    if (size == 0u) size = 4u;
    if (align < 4u) align = 4u;

    hle_lock(&g_hle_lock);
    uint32_t cur = (g_com_cursor + align - 1u) & ~(align - 1u);
    uint32_t end = cur + size;
    if (end > COM_ARENA_END) {
        hle_unlock(&g_hle_lock);
        dmc_hle_log("HLE", "ERROR: COM proxy arena exhausted (req=%u)", size);
        return 0u;
    }
    if (end > g_com_committed) {
        uint32_t new_com = (end + 0xFFFFu) & ~0xFFFFu;
        if (new_com > COM_ARENA_END) new_com = COM_ARENA_END;
        if (dmc_arena_commit_range(g_com_committed, new_com - g_com_committed) != 0) {
            hle_unlock(&g_hle_lock);
            return 0u;
        }
        g_com_committed = new_com;
    }
    g_com_cursor = end;
    hle_unlock(&g_hle_lock);

    memset(guest_ptr(cur), 0, size);
    return cur;
}

uint32_t dmc_hle_alloc_dynamic_slot(dmc_hle_fn_t fn, const char *debug_name) {
    hle_lock(&g_hle_lock);
    if (g_next_dynamic_slot >= DMC_HLE_MAX_SLOTS) {
        hle_unlock(&g_hle_lock);
        dmc_hle_log("HLE", "ERROR: Out of dynamic HLE sentinel slots!");
        return 0u;
    }
    uint32_t idx = g_next_dynamic_slot++;
    g_slots[idx].fn = fn;
    g_slots[idx].auto_pop_bytes = 0u;
    g_slots[idx].is_editor_stub = 0;
    snprintf(g_slots[idx].label, sizeof(g_slots[idx].label), "%s", debug_name ? debug_name : "dyn");
    hle_unlock(&g_hle_lock);
    return DMC_HLE_SENTINEL(idx);
}

uint32_t dmc_com_build_vtable(const dmc_hle_fn_t *methods,
                              const char *const *names,
                              uint32_t count) {
    uint32_t vt_va = dmc_com_alloc(count * 4u, 16u);
    if (!vt_va) return 0u;
    for (uint32_t i = 0; i < count; ++i) {
        const char *nm = (names && names[i]) ? names[i] : "com_method";
        uint32_t s = dmc_hle_alloc_dynamic_slot(methods[i], nm);
        wr32(vt_va + i * 4u, s);
    }
    return vt_va;
}

int dmc_patch_guest_u32(uint32_t va, uint32_t value) {
    if (!g_guest_mem || va < DMC_VA_GUARD_END || (uint64_t)va + 4ULL > DMC_ARENA_SIZE) {
        return -1;
    }
#ifdef _WIN32
    DWORD old_prot = 0;
    void *page = guest_ptr(va & ~0xFFFu);
    if (!VirtualProtect(page, 4096u, PAGE_READWRITE, &old_prot)) {
        return -1;
    }
    wr32(va, value);
    VirtualProtect(page, 4096u, old_prot, &old_prot);
#else
    long pgsz = sysconf(_SC_PAGESIZE);
    if (pgsz <= 0) pgsz = 4096;
    uintptr_t p = (uintptr_t)guest_ptr(va) & ~((uintptr_t)pgsz - 1u);
    mprotect((void *)p, (size_t)pgsz, PROT_READ | PROT_WRITE);
    wr32(va, value);
#endif
    return 0;
}

uint32_t dmc_pe_get_export_va(uint32_t mod_base, const char *name_or_ord) {
    if (!mod_base || !name_or_ord || !g_guest_mem) return 0u;
    if (mod_base < DMC_VA_GUARD_END || mod_base + 0x200u > DMC_ARENA_SIZE) return 0u;
    if (rd16(mod_base) != 0x5A4Du) return 0u; /* "MZ" */
    uint32_t pe_off  = rd32(mod_base + 0x3Cu);
    uint32_t opt     = mod_base + pe_off + 24u;
    uint32_t exp_rva = rd32(opt + 96u);
    if (!exp_rva) return 0u;
    uint32_t exp_va   = mod_base + exp_rva;
    uint32_t ord_base = rd32(exp_va + 16u);
    uint32_t n_funcs  = rd32(exp_va + 20u);
    uint32_t n_names  = rd32(exp_va + 24u);
    uint32_t fns_va   = mod_base + rd32(exp_va + 28u);
    uint32_t nms_va   = mod_base + rd32(exp_va + 32u);
    uint32_t ord_va   = mod_base + rd32(exp_va + 36u);

    if (name_or_ord[0] == '#') {
        uint32_t ord = (uint32_t)atoi(name_or_ord + 1);
        if (ord >= ord_base && (ord - ord_base) < n_funcs) {
            uint32_t rva = rd32(fns_va + (ord - ord_base) * 4u);
            return rva ? (mod_base + rva) : 0u;
        }
        return 0u;
    }

    for (uint32_t i = 0; i < n_names; ++i) {
        const char *en = (const char *)guest_ptr(mod_base + rd32(nms_va + i * 4u));
        if (strcmp(en, name_or_ord) == 0) {
            uint16_t ord_idx = rd16(ord_va + i * 2u);
            if (ord_idx < n_funcs) {
                uint32_t rva = rd32(fns_va + (uint32_t)ord_idx * 4u);
                return rva ? (mod_base + rva) : 0u;
            }
        }
    }
    return 0u;
}

/* =========================================================================
 * Registration & Lookup
 * ========================================================================= */
void dmc_hle_register_table(const dmc_hle_reg_entry_t *entries, size_t count) {
    if (!entries || count == 0) return;
    hle_lock(&g_hle_lock);
    for (size_t i = 0; i < count; ++i) {
        if (!entries[i].dll_name || !entries[i].func_name || !entries[i].fn) continue;
        /* Update existing if duplicate */
        int updated = 0;
        for (uint32_t k = 0; k < g_reg_count; ++k) {
            if (dmc_stricmp(g_reg[k].dll_lower, entries[i].dll_name) == 0 &&
                strcmp(g_reg[k].func_name, entries[i].func_name) == 0) {
                g_reg[k].fn = entries[i].fn;
                updated = 1;
                break;
            }
        }
        if (!updated && g_reg_count < MAX_HLE_REG_ENTRIES) {
            hle_reg_slot_t *s = &g_reg[g_reg_count++];
            memset(s, 0, sizeof(*s));
            size_t dl = strlen(entries[i].dll_name);
            if (dl >= sizeof(s->dll_lower)) dl = sizeof(s->dll_lower) - 1;
            for (size_t c = 0; c < dl; ++c) {
                s->dll_lower[c] = (char)tolower((unsigned char)entries[i].dll_name[c]);
            }
            snprintf(s->func_name, sizeof(s->func_name), "%s", entries[i].func_name);
            s->fn = entries[i].fn;
        }
    }
    hle_unlock(&g_hle_lock);
}

static hle_reg_slot_t *find_reg_entry_locked(const char *dll_name, const char *func_name) {
    for (uint32_t i = 0; i < g_reg_count; ++i) {
        if (dmc_stricmp(g_reg[i].dll_lower, dll_name) == 0 &&
            strcmp(g_reg[i].func_name, func_name) == 0) {
            return &g_reg[i];
        }
    }
    /* Compatibility alias: MSVCR90.dll shares core CRT shims with MSVCR100.dll */
    if (dmc_stricmp(dll_name, "msvcr90.dll") == 0 ||
        dmc_stricmp(dll_name, "msvcrt.dll") == 0) {
        for (uint32_t i = 0; i < g_reg_count; ++i) {
            if (strcmp(g_reg[i].dll_lower, "msvcr100.dll") == 0 &&
                strcmp(g_reg[i].func_name, func_name) == 0) {
                return &g_reg[i];
            }
        }
    }
    return NULL;
}

uint32_t dmc_hle_resolve_proc(const char *dll_name, const char *func_name) {
    if (!dll_name || !func_name) return 0u;
    hle_lock(&g_hle_lock);
    hle_reg_slot_t *r = find_reg_entry_locked(dll_name, func_name);
    if (!r) {
        hle_unlock(&g_hle_lock);
        return 0u;
    }
    if (r->cached_sentinel != 0u) {
        uint32_t s = r->cached_sentinel;
        hle_unlock(&g_hle_lock);
        return s;
    }
    if (g_next_dynamic_slot >= DMC_HLE_MAX_SLOTS) {
        hle_unlock(&g_hle_lock);
        return 0u;
    }
    uint32_t idx = g_next_dynamic_slot++;
    g_slots[idx].fn = r->fn;
    g_slots[idx].auto_pop_bytes = 0u;
    g_slots[idx].is_editor_stub = 0;
    snprintf(g_slots[idx].label, sizeof(g_slots[idx].label), "%s!%s", dll_name, func_name);
    r->cached_sentinel = DMC_HLE_SENTINEL(idx);
    uint32_t s = r->cached_sentinel;
    hle_unlock(&g_hle_lock);
    return s;
}

/* =========================================================================
 * Master O(1) HLE Sentinel Dispatcher (called by recomp_dispatch.c)
 * ========================================================================= */
#define HLE_RING_SIZE 32u
typedef struct {
    uint64_t seq;
    uint32_t ret_va;
    uint32_t a1, a2, a3;
    const char *label;
} hle_ring_entry_t;
static hle_ring_entry_t g_hle_ring[HLE_RING_SIZE];
static volatile uint32_t g_hle_ring_pos = 0u;

void dmc_hle_dump_recent(void) {
    uint32_t pos = __atomic_load_n(&g_hle_ring_pos, __ATOMIC_RELAXED);
    fprintf(stderr, "  --- Recent 32 HLE Calls ---\n");
    for (uint32_t i = 0; i < HLE_RING_SIZE; ++i) {
        uint32_t idx = (pos + i) & (HLE_RING_SIZE - 1u);
        const hle_ring_entry_t *e = &g_hle_ring[idx];
        if (!e->label) continue;
        fprintf(stderr, "    #%llu %s (ret=0x%08X a1=0x%X a2=0x%X a3=0x%X)\n",
                (unsigned long long)e->seq, e->label, e->ret_va, e->a1, e->a2, e->a3);
    }
    fflush(stderr);
}

/* The global HLE call counter and the recent-call ring are diagnostics read only by the
 * host gates (dmc_hle_dump_recent / total_hle_calls in tools/test_phase*). Every guest
 * thread passes through here thousands of times per frame, so on Android the shared
 * counter + ring cache lines bounce between the game, render, audio and job cores
 * (~6% of the game and render threads in simpleperf). Keep them on host builds only. */
#if !defined(__ANDROID__) || defined(DMC_HLE_CALL_RING)
#define DMC_HLE_RECORD_CALLS 1
#endif

static void hle_master_dispatch(CPU *c, uint32_t sentinel_va) {
#ifdef DMC_HLE_RECORD_CALLS
    uint64_t seq = __atomic_add_fetch(&g_env.total_hle_calls, 1ULL, __ATOMIC_RELAXED);
#endif
    uint32_t idx = (sentinel_va - DMC_HLE_BASE) / DMC_HLE_STRIDE;
    if (idx >= DMC_HLE_MAX_SLOTS) {
        dmc_hle_log("HLE", "INVALID SENTINEL 0x%08X", sentinel_va);
        hle_ret_cdecl(c, 0u);
        return;
    }

    const hle_slot_meta_t *sm = &g_slots[idx];
#ifdef DMC_HLE_RECORD_CALLS
    uint32_t rpos = __atomic_fetch_add(&g_hle_ring_pos, 1u, __ATOMIC_RELAXED) & (HLE_RING_SIZE - 1u);
    g_hle_ring[rpos].seq    = seq;
    g_hle_ring[rpos].ret_va = rd32(c->esp);
    g_hle_ring[rpos].a1     = hle_arg(c, 1);
    g_hle_ring[rpos].a2     = hle_arg(c, 2);
    g_hle_ring[rpos].a3     = hle_arg(c, 3);
    g_hle_ring[rpos].label  = sm->label;
#endif

    if (g_env.trace_hle) {
        dmc_hle_log("HLE_TRACE", "#%llu %s (esp=0x%08X a1=0x%X a2=0x%X a3=0x%X)",
                    (unsigned long long)g_env.total_hle_calls,
                    sm->label, c->esp, hle_arg(c, 1), hle_arg(c, 2), hle_arg(c, 3));
    }

    if (sm->fn) {
        sm->fn(c);
        return;
    }

    if (sm->is_editor_stub) {
        /* Constructors return `this` (ecx), others return 0 */
        uint32_t ret = (strstr(sm->label, "??0") != NULL) ? c->ecx : 0u;
        hle_ret_stdcall_bytes(c, sm->auto_pop_bytes, ret);
        return;
    }

    uint32_t n = __atomic_add_fetch(&g_env.unhandled_hle_calls, 1u, __ATOMIC_RELAXED);
    if (n <= 64u) {
        dmc_hle_log("HLE_UNHANDLED", "%s (sentinel 0x%08X, esp=0x%08X a1=0x%X a2=0x%X)",
                    sm->label, sentinel_va, c->esp, hle_arg(c, 1), hle_arg(c, 2));
    }
    hle_ret_stdcall_bytes(c, sm->auto_pop_bytes, 0u);
}

/* =========================================================================
 * Populate Shared CRT / OS Guest Data Blocks & Bind All IAT Slots
 * ========================================================================= */
static void init_shared_guest_data(void) {
    /* _HUGE = +INFINITY (8-byte IEEE754 double) */
    g_env.va_huge = dmc_com_alloc(8u, 8u);
    wrf64(g_env.va_huge, (double)INFINITY);

    g_env.va_fmode       = dmc_com_alloc(8u, 8u);
    g_env.va_commode     = dmc_com_alloc(8u, 8u);
    g_env.va_adjust_fdiv = dmc_com_alloc(8u, 8u);
    g_env.va_errno       = dmc_com_alloc(16u, 8u);
    g_env.va_cerr_obj    = dmc_com_alloc(256u, 16u);

    /* __iob_func(): 3 x 32-byte MSVC _iobuf structs (stdin=0, stdout=1, stderr=2) */
    g_env.va_iob_array = dmc_com_alloc(3u * 32u, 16u);
    wr32(g_env.va_iob_array + 0u * 32u + 16u, 0u); /* _file = 0 */
    wr32(g_env.va_iob_array + 1u * 32u + 16u, 1u); /* _file = 1 */
    wr32(g_env.va_iob_array + 2u * 32u + 16u, 2u); /* _file = 2 */

    /* Executable path & command line in guest memory (A and W) */
    char exe_win_path[512];
    snprintf(exe_win_path, sizeof(exe_win_path), "D:\\DmC\\Binaries\\Win32\\DMC-DevilMayCry.exe");
    g_env.va_exe_module_path_a = dmc_com_alloc(512u, 16u);
    g_env.va_exe_module_path_w = dmc_com_alloc(1024u, 16u);
    snprintf((char *)guest_ptr(g_env.va_exe_module_path_a), 512u, "%s", exe_win_path);
    dmc_utf8_to_guest_wstr(exe_win_path, g_env.va_exe_module_path_w, 512u);

    g_env.va_cmdline_a = dmc_com_alloc(1024u, 16u);
    g_env.va_cmdline_w = dmc_com_alloc(2048u, 16u);
    snprintf((char *)guest_ptr(g_env.va_cmdline_a), 1024u, "%s", g_env.cmdline_utf8);
    dmc_utf8_to_guest_wstr(g_env.cmdline_utf8, g_env.va_cmdline_w, 1024u);

    /* _acmdln is a `char **` data import pointing to `va_cmdline_a`! */
    g_env.va_acmdln = dmc_com_alloc(8u, 8u);
    wr32(g_env.va_acmdln, g_env.va_cmdline_a);

    /* Minimal double-NUL environment blocks */
    g_env.va_env_a = dmc_com_alloc(64u, 16u);
    g_env.va_env_w = dmc_com_alloc(128u, 16u);
    const char *env_str = "PATH=D:\\DmC\\Binaries\\Win32";
    strcpy((char *)guest_ptr(g_env.va_env_a), env_str);
    dmc_utf8_to_guest_wstr(env_str, g_env.va_env_w, 60u);

    /* Minimal C-locale `struct lconv` (64 bytes, 32-bit guest pointers!) */
    g_env.va_localeconv = dmc_com_alloc(128u, 16u);
    uint32_t dot_va   = dmc_com_alloc(8u, 4u); strcpy((char *)guest_ptr(dot_va), ".");
    uint32_t empty_va = dmc_com_alloc(8u, 4u); wr8(empty_va, 0u);
    /* MSVC x86 lconv: first 10 fields are char* (4 bytes each) */
    wr32(g_env.va_localeconv +  0u, dot_va);   /* decimal_point */
    wr32(g_env.va_localeconv +  4u, empty_va); /* thousands_sep */
    wr32(g_env.va_localeconv +  8u, empty_va); /* grouping */
    wr32(g_env.va_localeconv + 12u, empty_va); /* int_curr_symbol */
    wr32(g_env.va_localeconv + 16u, empty_va); /* currency_symbol */
    wr32(g_env.va_localeconv + 20u, empty_va); /* mon_decimal_point */
    wr32(g_env.va_localeconv + 24u, empty_va); /* mon_thousands_sep */
    wr32(g_env.va_localeconv + 28u, empty_va); /* mon_grouping */
    wr32(g_env.va_localeconv + 32u, empty_va); /* positive_sign */
    wr32(g_env.va_localeconv + 36u, empty_va); /* negative_sign */
    memset(guest_ptr(g_env.va_localeconv + 40u), 0x7F, 12u); /* CHAR_MAX flags */
}

static int is_editor_only_dll(const char *dll) {
    return dmc_strnicmp(dll, "wxmsw28u_", 9) == 0 ||
           dmc_stricmp(dll, "nvtt.dll") == 0 ||
           dmc_stricmp(dll, "xmd.dll") == 0 ||
           dmc_stricmp(dll, "nmtinyxml.dll") == 0 ||
           dmc_stricmp(dll, "natnetlib.dll") == 0 ||
           dmc_stricmp(dll, "mscoree.dll") == 0;
}

static uint32_t find_loaded_lifted_module_base(const dmc_guest_arena_t *arena, const char *dll) {
    if (!arena || !dll) return 0u;
    for (int i = 1; i < (int)DMC_MOD_COUNT; ++i) {
        if (!arena->modules[i].loaded) continue;
        if (dmc_stricmp(arena->modules[i].name, dll) == 0) {
            return arena->modules[i].load_base;
        }
    }
    return 0u;
}

int dmc_hle_init(dmc_guest_arena_t *arena,
                 dmc_host_context_t *host_ctx,
                 const char *game_dir,
                 const char *user_data_dir,
                 const char *extra_cmdline) {
    if (!arena || !arena->initialized) return -1;
    if (g_hle_ready) dmc_hle_shutdown();

    memset(&g_env, 0, sizeof(g_env));
    memset(g_reg, 0, sizeof(g_reg));
    memset(g_slots, 0, sizeof(g_slots));
    g_reg_count = 0u;
    g_next_dynamic_slot = DYNAMIC_SLOT_START;
    g_com_cursor    = COM_ARENA_START;
    g_com_committed = COM_ARENA_START;

    hle_lock_init(&g_hle_lock);
    dmc_timer_init_once();
    dmc_engine_set_paused(0);
    g_hle_ready = 1;

    g_env.arena    = arena;
    g_env.host_ctx = host_ctx;
    snprintf(g_env.game_dir, sizeof(g_env.game_dir), "%s", game_dir ? game_dir : ".");
    snprintf(g_env.user_data_dir, sizeof(g_env.user_data_dir), "%s",
             user_data_dir ? user_data_dir : "tools/userdata_p4");
    snprintf(g_env.cmdline_utf8, sizeof(g_env.cmdline_utf8),
             "\"D:\\DmC\\Binaries\\Win32\\DMC-DevilMayCry.exe\" %s",
             extra_cmdline ? extra_cmdline : "-nomovie -log -nosplash");

    init_shared_guest_data();
    dmc_kernel32_vfs_init(g_env.game_dir, g_env.user_data_dir);

    /* Register all Phase 4 HLE subsystems */
    dmc_register_msvcr100_hle();
    dmc_register_msvcp100_hle();
    dmc_register_kernel32_hle();
    dmc_register_user32_gdi32_hle();
    dmc_register_win32_misc_hle();
    dmc_register_editor_stubs_hle();
    dmc_register_steam_api_hle();
    dmc_register_xaudio2_hle();
    dmc_register_vorbis_hle();
    dmc_register_bink_hle();
    dmc_register_d3d9_hle();
    dmc_register_d3dx9_hle();

    return 0;
}

int dmc_hle_bind_arena(void) {
    if (!g_hle_ready || !g_env.arena) return -1;
    const dmc_guest_arena_t *arena = g_env.arena;

    uint32_t bound_hle = 0, bound_lifted = 0, bound_data = 0, bound_editor = 0, unbound = 0;
    uint32_t next_wx_evt_id = 10000u;

    for (uint32_t i = 0; i < arena->iat_count; ++i) {
        const dmc_iat_binding_t *b = &arena->iat_bindings[i];
        uint32_t slot = b->slot_index;
        if (slot >= DYNAMIC_SLOT_START) continue;

        /* 1. Direct cross-DLL binding to already-loaded lifted gameplay DLLs
         *    (NTPhysX_Loader, NTPhysX_Extensions, ApexFramework, etc.) */
        uint32_t mod_base = find_loaded_lifted_module_base(arena, b->dll_name);
        if (mod_base != 0u) {
            uint32_t exp_va = dmc_pe_get_export_va(mod_base, b->func_name);
            if (exp_va != 0u) {
                dmc_patch_guest_u32(b->iat_va, exp_va);
                bound_lifted++;
                continue;
            }
        }

        /* 2. Static data imports (_HUGE, _acmdln, _fmode, _commode, _adjust_fdiv,
         *    std::cerr, and 179 wxWidgets/TinyXML static data exports!) */
        if (!b->is_ordinal && dmc_msvc_is_data_import(b->func_name)) {
            uint32_t data_va = 0u;
            if (strcmp(b->func_name, "_HUGE") == 0)            data_va = g_env.va_huge;
            else if (strcmp(b->func_name, "_fmode") == 0)      data_va = g_env.va_fmode;
            else if (strcmp(b->func_name, "_commode") == 0)    data_va = g_env.va_commode;
            else if (strcmp(b->func_name, "_adjust_fdiv") == 0)data_va = g_env.va_adjust_fdiv;
            else if (strcmp(b->func_name, "_acmdln") == 0)     data_va = g_env.va_acmdln;
            else if (strstr(b->func_name, "?cerr@std@@") != NULL) data_va = g_env.va_cerr_obj;
            else {
                /* Allocate dedicated zeroed 256-byte guest object for wx* / editor data symbol */
                data_va = dmc_com_alloc(256u, 16u);
                if (strstr(b->func_name, "?wxEVT_") != NULL) {
                    wr32(data_va, next_wx_evt_id++);
                }
            }
            if (data_va != 0u) {
                dmc_patch_guest_u32(b->iat_va, data_va);
                bound_data++;
                continue;
            }
        }

        /* 3. Registered native HLE shim lookup */
        snprintf(g_slots[slot].label, sizeof(g_slots[slot].label), "%s!%s",
                 b->dll_name, b->func_name);

        hle_lock(&g_hle_lock);
        hle_reg_slot_t *r = find_reg_entry_locked(b->dll_name, b->func_name);
        hle_unlock(&g_hle_lock);

        if (r && r->fn) {
            g_slots[slot].fn = r->fn;
            g_slots[slot].is_editor_stub = 0;
            g_slots[slot].auto_pop_bytes = 0u;
            bound_hle++;
        } else if (is_editor_only_dll(b->dll_name)) {
            g_slots[slot].fn = NULL;
            g_slots[slot].is_editor_stub = 1;
            g_slots[slot].auto_pop_bytes = dmc_msvc_mangled_pop_bytes(b->func_name);
            bound_editor++;
        } else {
            g_slots[slot].fn = NULL;
            g_slots[slot].is_editor_stub = 0;
            g_slots[slot].auto_pop_bytes = dmc_msvc_mangled_pop_bytes(b->func_name);
            unbound++;
        }
    }

    /* Bypass the sole /clr IJW VTableFixup slot on the gameplay boot path:
     * WinMain (0x018E3CE0) calls 0x018ACFD0 (`jmp [0x02A2FB1C]`), whose PE slot
     * holds .NET MethodDef token 0x0600010A (`ManagedGuardedMain`), a thin try/catch
     * wrapper around native x86-32 `GuardedMainWrapper` at VA 0x018E3C10. */
    if (arena->modules[DMC_MOD_EXE].loaded && rd32(0x02A2FB1Cu) == 0x0600010Au) {
        dmc_patch_guest_u32(0x02A2FB1Cu, 0x018E3C10u);
        dmc_hle_log("HLE_BIND", "Patched /clr IJW VTableFixup [0x02A2FB1C] 0x0600010A -> native GuardedMainWrapper 0x018E3C10");
    }

    dmc_register_hle_dispatcher(hle_master_dispatch);
    dmc_hle_log("HLE_BIND",
                "IAT bound (%u total): hle=%u, lifted_dll=%u, data_imports=%u, editor_auto=%u, unbound=%u",
                arena->iat_count, bound_hle, bound_lifted, bound_data, bound_editor, unbound);
    return 0;
}

void dmc_hle_shutdown(void) {
    dmc_engine_set_paused(0);
    if (!g_hle_ready) return;
    dmc_bink_shutdown();
    dmc_d3d9_shutdown();
    dmc_xaudio2_shutdown();
    dmc_kernel32_vfs_shutdown();
    dmc_register_hle_dispatcher(NULL);
    hle_lock_destroy(&g_hle_lock);
    g_hle_ready = 0;
}
