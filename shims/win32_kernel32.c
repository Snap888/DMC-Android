#define _CRT_SECURE_NO_WARNINGS
#include "hle_bridge32.h"
#include "recomp_dispatch.h"

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <direct.h>
#ifdef DMC_FORCE_POSIX_SYNC
#include <pthread.h>
#include <sched.h>
#define DMC_USE_POSIX_SYNC 1
#endif
typedef CRITICAL_SECTION k32_mutex_t;
static inline void k32_lock_init(k32_mutex_t *m)    { InitializeCriticalSection(m); }
static inline void k32_lock_destroy(k32_mutex_t *m) { DeleteCriticalSection(m); }
static inline void k32_lock(k32_mutex_t *m)         { EnterCriticalSection(m); }
static inline void k32_unlock(k32_mutex_t *m)       { LeaveCriticalSection(m); }
#else
#include <dirent.h>
#include <pthread.h>
#include <sched.h>
#include <sys/resource.h>
#include <sys/time.h>
#include <unistd.h>
#define DMC_USE_POSIX_SYNC 1
typedef pthread_mutex_t k32_mutex_t;
static inline void k32_lock_init(k32_mutex_t *m)    { pthread_mutex_init(m, NULL); }
static inline void k32_lock_destroy(k32_mutex_t *m) { pthread_mutex_destroy(m); }
static inline void k32_lock(k32_mutex_t *m)         { pthread_mutex_lock(m); }
static inline void k32_unlock(k32_mutex_t *m)       { pthread_mutex_unlock(m); }
#endif

/* =========================================================================
 * UE3 Case-Insensitive VFS & Virtual CWD (AGENTS.md 3.5)
 * ========================================================================= */
static k32_mutex_t g_vfs_lock;
static void vfs_lcache_reset(int init_lock);
static int         g_vfs_init = 0;
static char        g_game_dir[1024];
static char        g_user_dir[1024];
static char        g_virtual_cwd[512]; /* relative to game_dir, default "Binaries/Win32" */
static volatile uint32_t g_dll_attached[DMC_MOD_COUNT];

static void ensure_parent_dirs(const char *path) {
    char tmp[1024];
    snprintf(tmp, sizeof(tmp), "%s", path);
    for (char *p = tmp + 1; *p; ++p) {
        if (*p == '/' || *p == '\\') {
            char saved = *p;
            *p = '\0';
#ifdef _WIN32
            if (!(strlen(tmp) == 2 && tmp[1] == ':')) _mkdir(tmp);
#else
            mkdir(tmp, 0755);
#endif
            *p = saved;
        }
    }
}

void dmc_kernel32_vfs_init(const char *game_dir, const char *user_data_dir) {
    if (!g_vfs_init) {
        k32_lock_init(&g_vfs_lock);
        g_vfs_init = 1;
    }
    vfs_lcache_reset(1);   /* game/user dirs may differ from a previous init */
    memset((void *)g_dll_attached, 0, sizeof(g_dll_attached));
    snprintf(g_game_dir, sizeof(g_game_dir), "%s", game_dir ? game_dir : ".");
    snprintf(g_user_dir, sizeof(g_user_dir), "%s", user_data_dir ? user_data_dir : "tools/userdata_p4");
    snprintf(g_virtual_cwd, sizeof(g_virtual_cwd), "Binaries/Win32");

    /* Ensure userDataDir + standard writable UE3 subdirs exist */
    char probe[1200];
    snprintf(probe, sizeof(probe), "%s/DevilGame/Logs/x", g_user_dir);    ensure_parent_dirs(probe);
    snprintf(probe, sizeof(probe), "%s/DevilGame/Config/x", g_user_dir);  ensure_parent_dirs(probe);
    snprintf(probe, sizeof(probe), "%s/SaveData/x", g_user_dir);          ensure_parent_dirs(probe);
    snprintf(probe, sizeof(probe), "%s/Temp/x", g_user_dir);              ensure_parent_dirs(probe);
}

void dmc_kernel32_vfs_shutdown(void) {
    if (g_vfs_init) {
        k32_lock_destroy(&g_vfs_lock);
        g_vfs_init = 0;
        vfs_lcache_reset(0);
    }
}

void dmc_vfs_get_cwd(char *out, size_t cap) {
    if (!out || cap == 0) return;
    k32_lock(&g_vfs_lock);
    char rel[512];
    snprintf(rel, sizeof(rel), "%s", g_virtual_cwd);
    k32_unlock(&g_vfs_lock);
    for (char *p = rel; *p; ++p) if (*p == '/') *p = '\\';
    if (rel[0]) snprintf(out, cap, "D:\\DmC\\%s", rel);
    else        snprintf(out, cap, "D:\\DmC");
}

/* Normalize a Win32 path (relative or absolute D:\DmC\...) into a clean forward-slash
 * relative path under game root (or detect My Documents / UserData redirection). */
static void normalize_win_path(const char *in, char *out_rel, size_t cap, int *out_is_userdata) {
    if (out_is_userdata) *out_is_userdata = 0;
    if (!in || !*in) { out_rel[0] = '\0'; return; }

    char raw[1024];
    size_t rl = 0;
    for (const char *p = in; *p && rl + 1 < sizeof(raw); ++p) {
        raw[rl++] = (*p == '\\') ? '/' : *p;
    }
    raw[rl] = '\0';

    /* Strip leading \\?\ if present */
    const char *s = raw;
    if (strncmp(s, "//?/", 4) == 0) s += 4;

    /* Check if this points into our redirected UserData / My Documents / Temp */
    if (dmc_strnicmp(s, "D:/DmCUserData/", 15) == 0) {
        if (out_is_userdata) *out_is_userdata = 1;
        s += 15;
    } else if (dmc_strnicmp(s, "D:/DmC/", 7) == 0) {
        s += 7;
    } else if (dmc_strnicmp(s, "D:/DmC", 6) == 0 && (s[6] == '\0' || s[6] == '/')) {
        s += 6;
        if (*s == '/') s++;
    } else if (s[0] && s[1] == ':' && s[2] == '/') {
        /* Other Windows drive root — treat as userdata if My Games / Temp, else game root */
        if (strstr(s, "My Games") || strstr(s, "Temp") || strstr(s, "SaveData")) {
            if (out_is_userdata) *out_is_userdata = 1;
        }
        s += 3;
    } else if (s[0] == '/') {
        /* If path already starts with host g_user_dir or g_game_dir */
        size_t ul = strlen(g_user_dir);
        size_t gl = strlen(g_game_dir);
        if (ul > 0 && strncmp(s, g_user_dir, ul) == 0 && (s[ul] == '/' || s[ul] == '\0')) {
            if (out_is_userdata) *out_is_userdata = 1;
            s += ul; if (*s == '/') s++;
        } else if (gl > 0 && strncmp(s, g_game_dir, gl) == 0 && (s[gl] == '/' || s[gl] == '\0')) {
            s += gl; if (*s == '/') s++;
        } else {
            s++;
        }
    } else {
        /* Relative path: prepend virtual CWD */
        char combined[1600];
        k32_lock(&g_vfs_lock);
        if (g_virtual_cwd[0]) snprintf(combined, sizeof(combined), "%s/%s", g_virtual_cwd, s);
        else                  snprintf(combined, sizeof(combined), "%s", s);
        k32_unlock(&g_vfs_lock);
        snprintf(raw, sizeof(raw), "%.1023s", combined);
        s = raw;
    }

    /* Collapse `.` and `..` path segments */
    const char *segs[64];
    int nseg = 0;
    char work[1024];
    snprintf(work, sizeof(work), "%s", s);
    char *tok = work;
    while (*tok) {
        while (*tok == '/') tok++;
        if (!*tok) break;
        char *end = tok;
        while (*end && *end != '/') end++;
        if (*end) *end++ = '\0';
        if (strcmp(tok, ".") == 0) {
            /* skip */
        } else if (strcmp(tok, "..") == 0) {
            if (nseg > 0) nseg--;
        } else if (nseg < 64) {
            segs[nseg++] = tok;
        }
        tok = end;
    }

    size_t pos = 0;
    for (int i = 0; i < nseg; ++i) {
        if (i > 0 && pos + 1 < cap) out_rel[pos++] = '/';
        size_t sl = strlen(segs[i]);
        if (pos + sl >= cap) sl = cap - pos - 1;
        memcpy(out_rel + pos, segs[i], sl);
        pos += sl;
    }
    out_rel[pos] = '\0';
}

void dmc_vfs_set_cwd(const char *new_cwd) {
    char rel[512];
    int ud = 0;
    normalize_win_path(new_cwd, rel, sizeof(rel), &ud);
    k32_lock(&g_vfs_lock);
    snprintf(g_virtual_cwd, sizeof(g_virtual_cwd), "%s", rel);
    k32_unlock(&g_vfs_lock);
}

/* Lookup cache for read-path resolution. UE3 retries missing localization files
 * (UnrealEd.INT, Engine.INT, NTEditor.INT, ...) thousands of times per session, and
 * every miss used to stat + opendir/readdir both the user and the game trees (the
 * game thread's largest getdents/opendir cost in simpleperf). The game directory is
 * read-only, so its hits and misses can be cached for good; a userDataDir miss is only
 * trusted while g_vfs_ud_gen is unchanged, and every userDataDir mutation goes through
 * dmc_vfs_resolve_write_path() (or dmc_vfs_invalidate_lookup_cache()), which bumps it.
 * userDataDir hits are never cached (files there can be removed or renamed). Callers
 * still log every failed open exactly as before. */
#define VFS_LCACHE_SIZE  4096u          /* power of two */
#define VFS_LCACHE_PROBE 8u
typedef struct {
    uint64_t h;
    uint32_t ud_gen;
    uint8_t  used;
    uint8_t  is_ud;
    uint8_t  game_found;
    char    *key;    /* normalized rel path, lowercase */
    char    *host;   /* resolved game-dir host path when game_found */
} vfs_lcache_ent_t;
static vfs_lcache_ent_t g_vfs_lcache[VFS_LCACHE_SIZE];
static k32_mutex_t      g_vfs_lcache_lock;
static int              g_vfs_lcache_lock_init = 0;
static volatile uint32_t g_vfs_ud_gen = 1u;

static void vfs_lcache_reset(int init_lock) {
    if (!g_vfs_lcache_lock_init) {
        if (!init_lock) return;
        k32_lock_init(&g_vfs_lcache_lock);
        g_vfs_lcache_lock_init = 1;
    }
    k32_lock(&g_vfs_lcache_lock);
    for (uint32_t i = 0; i < VFS_LCACHE_SIZE; ++i) {
        free(g_vfs_lcache[i].key);
        free(g_vfs_lcache[i].host);
        memset(&g_vfs_lcache[i], 0, sizeof(g_vfs_lcache[i]));
    }
    k32_unlock(&g_vfs_lcache_lock);
}

void dmc_vfs_invalidate_lookup_cache(void) {
    __atomic_add_fetch(&g_vfs_ud_gen, 1u, __ATOMIC_ACQ_REL);
}

static uint64_t vfs_key_hash(const char *k, int is_ud) {
    uint64_t h = 1469598103934665603ULL ^ (uint64_t)(is_ud ? 0x9Eu : 0x1u);
    for (; *k; ++k) { h ^= (unsigned char)*k; h *= 1099511628211ULL; }
    return h ? h : 1u;
}

/* Returns 1 and fills out (or sets *out_rc = -1) when a still-valid entry exists. */
static int vfs_lcache_get(const char *key, int is_ud, uint64_t h, char *out, size_t cap, int *out_rc) {
    int hit = 0;
    uint32_t gen = __atomic_load_n(&g_vfs_ud_gen, __ATOMIC_ACQUIRE);
    k32_lock(&g_vfs_lcache_lock);
    for (uint32_t i = 0; i < VFS_LCACHE_PROBE; ++i) {
        vfs_lcache_ent_t *e = &g_vfs_lcache[(h + i) & (VFS_LCACHE_SIZE - 1u)];
        if (!e->used) break;
        if (e->h != h || e->is_ud != (uint8_t)is_ud || strcmp(e->key, key) != 0) continue;
        if (e->ud_gen != gen) break;
        if (e->game_found) {
            int n = snprintf(out, cap, "%s", e->host);
            if (n >= 0 && (size_t)n < cap) { *out_rc = 0; hit = 1; }
        } else {
            *out_rc = -1; hit = 1;
        }
        break;
    }
    k32_unlock(&g_vfs_lcache_lock);
    return hit;
}

static void vfs_lcache_put(const char *key, int is_ud, uint64_t h, uint32_t gen, const char *host) {
    char *k = strdup(key);
    char *hp = host ? strdup(host) : NULL;
    if (!k || (host && !hp)) { free(k); free(hp); return; }
    k32_lock(&g_vfs_lcache_lock);
    vfs_lcache_ent_t *slot = NULL;
    for (uint32_t i = 0; i < VFS_LCACHE_PROBE; ++i) {
        vfs_lcache_ent_t *e = &g_vfs_lcache[(h + i) & (VFS_LCACHE_SIZE - 1u)];
        if (!e->used || (e->h == h && e->is_ud == (uint8_t)is_ud && strcmp(e->key, key) == 0)) { slot = e; break; }
    }
    if (!slot) slot = &g_vfs_lcache[h & (VFS_LCACHE_SIZE - 1u)];   /* evict the home slot */
    free(slot->key);
    free(slot->host);
    slot->h = h; slot->ud_gen = gen; slot->used = 1u; slot->is_ud = (uint8_t)is_ud;
    slot->game_found = host ? 1u : 0u;
    slot->key = k; slot->host = hp;
    k32_unlock(&g_vfs_lcache_lock);
}

int dmc_vfs_resolve_read_path(const char *win_path_utf8, char *out_host_path, size_t out_cap) {
    char rel[1024];
    int is_ud = 0;
    normalize_win_path(win_path_utf8, rel, sizeof(rel), &is_ud);

    if (!rel[0]) {
        if (is_ud) return -1;
        snprintf(out_host_path, out_cap, "%s", g_game_dir);
        return 0;
    }

    char key[1024];
    size_t kl = 0;
    for (; rel[kl] && kl + 1 < sizeof(key); ++kl) key[kl] = (char)tolower((unsigned char)rel[kl]);
    key[kl] = '\0';
    uint64_t h = vfs_key_hash(key, is_ud);
    int rc = -1;
    if (g_vfs_lcache_lock_init && vfs_lcache_get(key, is_ud, h, out_host_path, out_cap, &rc)) {
        return rc;
    }
    /* Read the generation before probing userDataDir: a concurrent write makes the
     * entry stale immediately instead of caching a miss that is no longer true. */
    uint32_t gen = __atomic_load_n(&g_vfs_ud_gen, __ATOMIC_ACQUIRE);

    /* Always check writable userDataDir first for configs/logs/saves or explicit userdata paths */
    if (dmc_resolve_rel_path(g_user_dir, rel, out_host_path, out_cap) == 0) {
        return 0;
    }
    if (!is_ud && dmc_resolve_rel_path(g_game_dir, rel, out_host_path, out_cap) == 0) {
        if (g_vfs_lcache_lock_init) vfs_lcache_put(key, is_ud, h, gen, out_host_path);
        return 0;
    }
    if (g_vfs_lcache_lock_init) vfs_lcache_put(key, is_ud, h, gen, NULL);
    return -1;
}

int dmc_vfs_resolve_write_path(const char *win_path_utf8, char *out_host_path, size_t out_cap) {
    char rel[1024];
    int is_ud = 0;
    normalize_win_path(win_path_utf8, rel, sizeof(rel), &is_ud);
    if (!rel[0]) return -1;
    /* Any create/rename/delete/mkdir in userDataDir resolves through here first. */
    dmc_vfs_invalidate_lookup_cache();
    /* AGENTS.md 2.1 & 3.5: ALL writes go strictly inside userDataDir — NEVER mutate game_dir! */
    int n = snprintf(out_host_path, out_cap, "%s/%s", g_user_dir, rel);
    if (n < 0 || (size_t)n >= out_cap) return -1;
    ensure_parent_dirs(out_host_path);
    return 0;
}

/* Win32-exact case-insensitive glob matcher supporting `*`, `?`, and `*.*` on extensionless dirs/files */
static int wildcard_match_ci(const char *pat, const char *str) {
    if (!pat || !str) return 0;
    if (strcmp(pat, "*.*") == 0 || strcmp(pat, "*") == 0) return 1;
    const char *p = pat, *s = str, *star = NULL, *ss = NULL;
    while (*s) {
        char cp = (char)tolower((unsigned char)*p);
        char cs = (char)tolower((unsigned char)*s);
        if (cp == '?' || cp == cs) { p++; s++; }
        else if (*p == '*') { star = p++; ss = s; }
        else if (star) { p = star + 1; s = ++ss; }
        else return 0;
    }
    while (*p == '*') p++;
    if (strcmp(p, ".*") == 0) return 1;
    return *p == '\0';
}

/* =========================================================================
 * Unified 32-Bit Win32 Handle Table (Files, Events, Mutexes, Semaphores,
 * Threads, FileMappings, FindHandles)
 * ========================================================================= */
enum {
    HND_NONE = 0,
    HND_FILE,
    HND_EVENT,
    HND_MUTEX,
    HND_SEMAPHORE,
    HND_THREAD,
    HND_MAPPING,
    HND_FIND
};

typedef struct {
    char     name[260];
    uint32_t attrs;
    uint64_t size;
} find_entry_t;

typedef struct {
    int in_use;
    int kind;
    uint32_t gen;
    /* HND_FILE */
    FILE    *fp;
    uint64_t file_size;
    char     file_path[1024];
    /* HND_MAPPING */
    uint32_t map_file_handle;
    uint64_t map_max_size;
    /* HND_FIND */
    find_entry_t *find_items;
    uint32_t      find_count;
    uint32_t      find_cursor;
    /* Sync primitives */
#ifndef DMC_USE_POSIX_SYNC
    HANDLE   win_handle;
#else
    int             manual_reset;
    int             signaled;
    int             sem_count;
    int             sem_max;
    uint32_t        mutex_owner_tid;
    uint32_t        mutex_recursion;
    int             thread_done;
    uint32_t        thread_exit_code;
    pthread_t       pt;
    int             suspended;
    int             thread_priority;
    int             thread_prio_set;
    int             os_tid;
#endif
} k32_handle_t;

#define MAX_K32_HANDLES 2048u
#define K32_HANDLE_BASE 0x4000u
static k32_handle_t g_k32_handles[MAX_K32_HANDLES];
static k32_mutex_t  g_k32_hlock;
static uint32_t     g_k32_gen_seq = 1u;
#ifdef DMC_USE_POSIX_SYNC
static pthread_mutex_t g_k32_sync_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_k32_slot_cv[MAX_K32_HANDLES];
static pthread_cond_t  g_k32_wmo_cv  = PTHREAD_COND_INITIALIZER;
static int             g_k32_wmo_waiters = 0;
/* Threads blocked on g_k32_slot_cv[i], counted under g_k32_sync_mu like the waits
 * themselves. Bionic's pthread_cond_signal/broadcast always issue a futex_wake
 * syscall even with no waiter, and UE3 calls SetEvent on every enqueued render
 * command, so skipping the wake when nobody waits removes most of the game
 * thread's kernel time without any lost-wakeup risk (same mutex). */
static int             g_k32_slot_waiters[MAX_K32_HANDLES];

static inline void sync_signal_slot_locked(k32_handle_t *s, int broadcast) {
    if (s) {
        ptrdiff_t idx = s - g_k32_handles;
        if (idx >= 0 && idx < (ptrdiff_t)MAX_K32_HANDLES && g_k32_slot_waiters[idx] > 0) {
            if (broadcast) pthread_cond_broadcast(&g_k32_slot_cv[idx]);
            else           pthread_cond_signal(&g_k32_slot_cv[idx]);
        }
    }
    if (g_k32_wmo_waiters > 0) {
        pthread_cond_broadcast(&g_k32_wmo_cv);
    }
}
#endif
static int          g_k32_hinit = 0;

/* Guest CRITICAL_SECTION -> Host Mutex Table (lock-free read fast-path).
 * 64-byte aligned slots eliminate false sharing between unrelated hot mutexes
 * (e.g. UE3 GMalloc vs Wwise g_csMain) on ARM64 big cores. */
#define MAX_K32_CS 16384u
typedef struct
#if defined(__GNUC__) || defined(__clang__)
__attribute__((aligned(64)))
#endif
{
    volatile uint32_t guest_va;
    int               in_use;
    k32_mutex_t       mu;
} k32_cs_slot_t;
static k32_cs_slot_t g_k32_cs[MAX_K32_CS];
static k32_mutex_t   g_k32_cslock;
static k32_mutex_t   g_k32_slist_lock;

#if !defined(_WIN32) && defined(__aarch64__)
/* Direct EL0 ARM64 architectural counter read (cntvct_el0) matching Linux arm64 vDSO
 * ISB barrier; frequency/multipliers and pause offset live in g_dmc_pause_state. */
static inline uint64_t k32_arm64_cntvct(void) {
    uint64_t v;
    __asm__ __volatile__("isb\n\tmrs %0, cntvct_el0" : "=r"(v));
    return v;
}
#endif

#if !defined(_WIN32) || defined(DMC_USE_POSIX_SYNC)
static inline uint64_t k32_mono_ns(void) {
#if !defined(_WIN32) && defined(__aarch64__)
    uint32_t s1 = __atomic_load_n(&g_dmc_pause_state.seq, __ATOMIC_ACQUIRE);
    uint64_t freq = __atomic_load_n(&g_dmc_pause_state.qpc_freq, __ATOMIC_ACQUIRE);
    int paused = __atomic_load_n(&g_dmc_pause_state.paused, __ATOMIC_RELAXED);
    if (__builtin_expect(freq > 1ULL && paused == 0 && (s1 & 1u) == 0u, 1)) {
        uint64_t accum = __atomic_load_n(&g_dmc_pause_state.accum_ticks, __ATOMIC_RELAXED);
        uint64_t raw = k32_arm64_cntvct();
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (__builtin_expect(__atomic_load_n(&g_dmc_pause_state.seq, __ATOMIC_ACQUIRE) == s1, 1)) {
            uint64_t ticks = (raw >= accum) ? (raw - accum) : 0ULL;
            return (uint64_t)(((__uint128_t)ticks * g_dmc_pause_state.ns_mult) >> 32);
        }
    }
    return dmc_guest_mono_ns();
#else
    return dmc_guest_mono_ns();
#endif
}
#endif

static void k32_tables_init(void) {
    if (g_k32_hinit) return;
    k32_lock_init(&g_k32_hlock);
    k32_lock_init(&g_k32_cslock);
    k32_lock_init(&g_k32_slist_lock);
    memset(g_k32_handles, 0, sizeof(g_k32_handles));
    memset(g_k32_cs, 0, sizeof(g_k32_cs));
    dmc_timer_init_once();
#ifdef DMC_USE_POSIX_SYNC
    for (uint32_t i = 0u; i < MAX_K32_HANDLES; ++i) {
        pthread_cond_init(&g_k32_slot_cv[i], NULL);
        g_k32_slot_waiters[i] = 0;
    }
    g_k32_wmo_waiters = 0;
#endif
    g_k32_hinit = 1;
}

static uint32_t alloc_handle_slot(int kind, k32_handle_t **out) {
    k32_lock(&g_k32_hlock);
    for (uint32_t i = 1u; i < MAX_K32_HANDLES; ++i) {
        if (!g_k32_handles[i].in_use) {
            memset(&g_k32_handles[i], 0, sizeof(k32_handle_t));
            g_k32_handles[i].in_use = 1;
            g_k32_handles[i].kind   = kind;
            g_k32_handles[i].gen    = ++g_k32_gen_seq;
            if (out) *out = &g_k32_handles[i];
            k32_unlock(&g_k32_hlock);
            return K32_HANDLE_BASE + i * 4u;
        }
    }
    k32_unlock(&g_k32_hlock);
    return 0u;
}

static k32_handle_t *lookup_handle_slot(uint32_t h) {
    if (h < K32_HANDLE_BASE + 4u || (h & 3u) != 0u) return NULL;
    uint32_t idx = (h - K32_HANDLE_BASE) / 4u;
    if (idx >= MAX_K32_HANDLES || !g_k32_handles[idx].in_use) return NULL;
    return &g_k32_handles[idx];
}

static void release_handle_slot(uint32_t h) {
    k32_lock(&g_k32_hlock);
    k32_handle_t *s = lookup_handle_slot(h);
    if (s) {
        if (s->kind == HND_FILE && s->fp) { fclose(s->fp); s->fp = NULL; }
        if (s->kind == HND_FIND) { free(s->find_items); s->find_items = NULL; }
#ifndef DMC_USE_POSIX_SYNC
        if (s->win_handle) { CloseHandle(s->win_handle); s->win_handle = NULL; }
#else
        if (s->kind == HND_EVENT || s->kind == HND_MUTEX || s->kind == HND_SEMAPHORE || s->kind == HND_THREAD) {
            pthread_mutex_lock(&g_k32_sync_mu);
            s->in_use = 0;
            s->kind = HND_NONE;
            sync_signal_slot_locked(s, 1);
            pthread_mutex_unlock(&g_k32_sync_mu);
            k32_unlock(&g_k32_hlock);
            return;
        }
#endif
        s->in_use = 0;
        s->kind = HND_NONE;
    }
    k32_unlock(&g_k32_hlock);
}

static k32_mutex_t *get_or_create_cs(uint32_t guest_va) {
    if (!guest_va) return NULL;
    /* Lock-free O(1) read fast-path: slots are never destroyed/removed while live,
     * eliminating global g_k32_cslock contention across all 30+ UE3/Wwise/PhysX threads.
     * Fibonacci hash avoids clustering on 64KB-strided heap slabs. */
    uint32_t h = (guest_va * 2654435761u) >> 18;
    for (uint32_t step = 0; step < MAX_K32_CS; ++step) {
        uint32_t idx = (h + step) & (MAX_K32_CS - 1u);
        uint32_t va = __atomic_load_n(&g_k32_cs[idx].guest_va, __ATOMIC_ACQUIRE);
        if (__builtin_expect(va == guest_va, 1)) {
            return &g_k32_cs[idx].mu;
        }
        if (va == 0u) break;
    }

    k32_lock(&g_k32_cslock);
    for (uint32_t step = 0; step < MAX_K32_CS; ++step) {
        uint32_t idx = (h + step) & (MAX_K32_CS - 1u);
        if (g_k32_cs[idx].in_use && g_k32_cs[idx].guest_va == guest_va) {
            k32_unlock(&g_k32_cslock);
            return &g_k32_cs[idx].mu;
        }
        if (!g_k32_cs[idx].in_use) {
#ifndef _WIN32
            pthread_mutexattr_t attr;
            pthread_mutexattr_init(&attr);
            pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
#ifdef PTHREAD_PRIO_INHERIT
            /* Prevent priority inversion when nice=-16 Wwise waits on nice=-10 GameThread (g_csMain) */
            (void)pthread_mutexattr_setprotocol(&attr, PTHREAD_PRIO_INHERIT);
#endif
            if (pthread_mutex_init(&g_k32_cs[idx].mu, &attr) != 0) {
                /* Fallback without PI if platform/kernel rejects PTHREAD_PRIO_INHERIT */
                pthread_mutexattr_destroy(&attr);
                pthread_mutexattr_init(&attr);
                pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
                pthread_mutex_init(&g_k32_cs[idx].mu, &attr);
            }
            pthread_mutexattr_destroy(&attr);
#else
            InitializeCriticalSection(&g_k32_cs[idx].mu);
#endif
            g_k32_cs[idx].in_use = 1;
            /* Publish guest_va with release semantics AFTER mutex is fully initialized */
            __atomic_store_n(&g_k32_cs[idx].guest_va, guest_va, __ATOMIC_RELEASE);
            k32_unlock(&g_k32_cslock);
            return &g_k32_cs[idx].mu;
        }
    }
    k32_unlock(&g_k32_cslock);
    return NULL;
}

static void delete_cs_slot(uint32_t guest_va) {
    /* Keep initialized slot cached to preserve lock-free open-addressed probe integrity
     * and avoid mutex use-after-destroy races across worker threads. */
    (void)guest_va;
}

/* =========================================================================
 * File I/O & Directory Enumeration Shims
 * ========================================================================= */
/* ---- Touch-HUD map & stage context (front-end vs. gameplay + mission #), see dmc_vfs_map_context() ---- */
static uint32_t g_k32_map_ctx = DMC_MAPCTX_UNKNOWN;
static uint32_t g_k32_stage_id = DMC_STAGE_NONE;
static uint32_t g_k32_map_serial = 0u;

static int k32_name_ends_with_ci(const char *s, size_t len, const char *suffix) {
    size_t n = strlen(suffix);
    return len >= n && dmc_strnicmp(s + len - n, suffix, n) == 0;
}

static int k32_parse_uint_range(const char *s, size_t len, uint32_t *out) {
    if (len == 0u || len > 4u) return 0;
    uint32_t v = 0u;
    for (size_t i = 0; i < len; ++i) {
        char ch = s[i];
        if (ch < '0' || ch > '9') return 0;
        v = v * 10u + (uint32_t)(ch - '0');
    }
    *out = v;
    return 1;
}

uint32_t dmc_vfs_parse_stage_from_path(const char *win_path) {
    if (!win_path || !*win_path) return DMC_STAGE_NONE;
    const char *base = win_path;
    for (const char *p = win_path; *p; ++p) {
        if (*p == '\\' || *p == '/') base = p + 1;
    }
    size_t len = strlen(base);

    if (dmc_strnicmp(base, "BloodyPalaceArena.upk", 22) == 0 ||
        dmc_strnicmp(base, "BloodyPalace_Main.upk", 22) == 0 ||
        dmc_strnicmp(base, "BloodyPalaceBoss_Main.upk", 26) == 0) {
        return DMC_STAGE_BLOODY_PALACE;
    }
    if (dmc_strnicmp(base, "Dojo_Standalone.upk", 20) == 0) {
        return DMC_STAGE_TRAINING;
    }
    if (dmc_strnicmp(base, "Ch00_Cityscape_Main.upk", 24) == 0) {
        return 1u;
    }
    if (len <= 9u || !k32_name_ends_with_ci(base, len, "_main.upk")) {
        return DMC_STAGE_NONE;
    }
    size_t stem_len = len - 9u;

    /* Main campaign: Ch9a -> Mission 8 (Eyeless), Ch9b -> Mission 9 (Devil Inside) */
    if (stem_len == 4u) {
        if (dmc_strnicmp(base, "Ch9a", 4) == 0) return 8u;
        if (dmc_strnicmp(base, "Ch9b", 4) == 0) return 9u;
    }
    /* Main campaign: Ch1=M1, Ch2=M2, Ch4..Ch8=M3..M7, Ch10..Ch20=M10..M20 (DefaultGame.ini) */
    if (stem_len >= 3u && dmc_strnicmp(base, "Ch", 2) == 0) {
        uint32_t ch = 0u;
        if (k32_parse_uint_range(base + 2, stem_len - 2u, &ch)) {
            if (ch == 1u || ch == 2u || ch == 3u) return ch;
            if (ch >= 4u && ch <= 8u) return ch - 1u;
            if (ch >= 10u && ch <= 20u) return ch;
        }
    }
    /* Vergil's Downfall DLC: DLC1_Ch1_main.upk .. DLC1_Ch6_main.upk */
    if (stem_len == 8u && dmc_strnicmp(base, "DLC1_Ch", 7) == 0) {
        char d = base[7];
        if (d >= '1' && d <= '6') {
            return DMC_STAGE_VERGIL_BASE + (uint32_t)(d - '0');
        }
    }
    /* Secret Missions: SecretMission01_Main.upk .. SecretMission21_Main.upk */
    if (stem_len >= 14u && dmc_strnicmp(base, "SecretMission", 13) == 0) {
        uint32_t sm = 0u;
        if (k32_parse_uint_range(base + 13, stem_len - 13u, &sm) && sm >= 1u && sm <= 21u) {
            return DMC_STAGE_SECRET_BASE + sm;
        }
    }
    return DMC_STAGE_NONE;
}

static void k32_note_map_package(const char *win_path) {
    const char *base = win_path;
    for (const char *p = win_path; *p; ++p) {
        if (*p == '\\' || *p == '/') base = p + 1;
    }
    size_t len = strlen(base);
    uint32_t ctx;
    uint32_t stage = DMC_STAGE_NONE;
    if (dmc_strnicmp(base, "MainMenu_Startup.upk", 21) == 0) {
        ctx = DMC_MAPCTX_FRONTEND;
        stage = DMC_STAGE_NONE;
    } else {
        stage = dmc_vfs_parse_stage_from_path(base);
        if (stage != DMC_STAGE_NONE || k32_name_ends_with_ci(base, len, "_main.upk")) {
            ctx = DMC_MAPCTX_GAMEPLAY;
        } else {
            return;
        }
    }
    uint32_t prev_ctx = __atomic_load_n(&g_k32_map_ctx, __ATOMIC_RELAXED);
    uint32_t prev_stage = __atomic_load_n(&g_k32_stage_id, __ATOMIC_RELAXED);
    if (prev_ctx != ctx || prev_stage != stage) {
        __atomic_store_n(&g_k32_map_ctx, ctx, __ATOMIC_RELAXED);
        __atomic_store_n(&g_k32_stage_id, stage, __ATOMIC_RELAXED);
        __atomic_add_fetch(&g_k32_map_serial, 1u, __ATOMIC_RELEASE);
        dmc_hle_log("UICTX", "Map context -> %s stage=%u ('%s')",
                    ctx == DMC_MAPCTX_FRONTEND ? "FRONTEND" : "GAMEPLAY", stage, base);
    }
}

uint32_t dmc_vfs_map_context(void) {
    uint32_t serial = __atomic_load_n(&g_k32_map_serial, __ATOMIC_ACQUIRE);
    uint32_t ctx = __atomic_load_n(&g_k32_map_ctx, __ATOMIC_RELAXED);
    return (serial << 8) | (ctx & 0xFFu);
}

uint32_t dmc_vfs_current_stage(void) {
    (void)__atomic_load_n(&g_k32_map_serial, __ATOMIC_ACQUIRE);
    return __atomic_load_n(&g_k32_stage_id, __ATOMIC_RELAXED);
}

static uint32_t k32_create_file_common(CPU *c, const char *win_path, uint32_t access, uint32_t disp) {
    dmc_hle_env_t *env = dmc_hle_env();
    /* Windows named pipes (e.g. \\.\pipe\4096cout UnrealConsole): not present */
    if (dmc_strnicmp(win_path, "\\\\.\\", 4) == 0 || dmc_strnicmp(win_path, "//./", 4) == 0) {
        dmc_teb_set_last_error(c, 2u);
        return 0xFFFFFFFFu;
    }
    int want_write = (access & 0x40000000u) != 0u || disp == 2u || disp == 4u || disp == 5u;
    char host_path[1024];

    if (want_write) {
        if (dmc_vfs_resolve_write_path(win_path, host_path, sizeof(host_path)) != 0) {
            dmc_teb_set_last_error(c, 3u);
            return 0xFFFFFFFFu;
        }
        /* Copy-on-write: if opening an existing read-only game asset/ini for write,
         * copy it into userDataDir first so original game_dir stays 100% read-only. */
        if (disp == 3u || disp == 4u) {
            struct stat st_ud;
            if (stat(host_path, &st_ud) != 0) {
                char ro_path[1024];
                if (dmc_vfs_resolve_read_path(win_path, ro_path, sizeof(ro_path)) == 0 &&
                    strcmp(ro_path, host_path) != 0) {
                    FILE *fi = fopen(ro_path, "rb");
                    FILE *fo = fi ? fopen(host_path, "wb") : NULL;
                    if (fi && fo) {
                        uint8_t cbuf[8192];
                        size_t cn;
                        while ((cn = fread(cbuf, 1, sizeof(cbuf), fi)) > 0) fwrite(cbuf, 1, cn, fo);
                    }
                    if (fi) fclose(fi);
                    if (fo) fclose(fo);
                }
            }
        }
    } else {
        if (dmc_vfs_resolve_read_path(win_path, host_path, sizeof(host_path)) != 0) {
            __atomic_add_fetch(&env->files_missed, 1u, __ATOMIC_RELAXED);
            dmc_hle_log("VFS_MISS", "CreateFile('%s', access=0x%X, disp=%u) -> FILE_NOT_FOUND", win_path, access, disp);
            dmc_teb_set_last_error(c, 2u); /* ERROR_FILE_NOT_FOUND */
            return 0xFFFFFFFFu;
        }
    }

    const char *mode = "rb";
    if (want_write) {
        if (disp == 2u || disp == 5u) mode = "w+b";      /* CREATE_ALWAYS / TRUNCATE_EXISTING */
        else if (disp == 1u)          mode = "w+b";      /* CREATE_NEW */
        else {
            /* OPEN_EXISTING / OPEN_ALWAYS: preserve existing if present */
            FILE *probe = fopen(host_path, "r+b");
            if (probe) { fclose(probe); mode = "r+b"; }
            else       mode = (disp == 4u) ? "w+b" : "rb";
        }
    }

    FILE *fp = fopen(host_path, mode);
    if (!fp) {
        __atomic_add_fetch(&env->files_missed, 1u, __ATOMIC_RELAXED);
        dmc_hle_log("VFS_MISS", "CreateFile fopen('%s' -> '%s', '%s') failed errno=%d", win_path, host_path, mode, errno);
        dmc_teb_set_last_error(c, 2u);
        return 0xFFFFFFFFu;
    }

    struct stat st;
    uint64_t fsz = (stat(host_path, &st) == 0) ? (uint64_t)st.st_size : 0ULL;

    k32_handle_t *s = NULL;
    uint32_t h = alloc_handle_slot(HND_FILE, &s);
    if (!h) { fclose(fp); dmc_teb_set_last_error(c, 4u); return 0xFFFFFFFFu; }
    s->fp        = fp;
    s->file_size = fsz;
    snprintf(s->file_path, sizeof(s->file_path), "%s", host_path);
    __atomic_add_fetch(&env->files_opened, 1u, __ATOMIC_RELAXED);
    if (!want_write) {
        k32_note_map_package(win_path);
    }
    dmc_teb_set_last_error(c, 0u);
    return h;
}

static void k32_CreateFileW(CPU *c) {
    char path[1024]; dmc_guest_wstr_to_utf8(hle_arg(c, 1), path, sizeof(path));
    uint32_t h = k32_create_file_common(c, path, hle_arg(c, 2), hle_arg(c, 5));
    hle_ret_stdcall(c, 7, h);
}
static void k32_CreateFileA(CPU *c) {
    uint32_t p = hle_arg(c, 1);
    uint32_t h = k32_create_file_common(c, p ? (const char *)guest_ptr(p) : "", hle_arg(c, 2), hle_arg(c, 5));
    hle_ret_stdcall(c, 7, h);
}
static void k32_ReadFile(CPU *c) {
    k32_handle_t *s = lookup_handle_slot(hle_arg(c, 1));
    uint32_t buf = hle_arg(c, 2), n = hle_arg(c, 3), p_read = hle_arg(c, 4);
    if (!s || s->kind != HND_FILE || !s->fp) {
        if (p_read) wr32(p_read, 0u);
        hle_ret_stdcall(c, 5, 0u); return;
    }
    size_t got = (buf && n) ? fread(guest_ptr(buf), 1, n, s->fp) : 0u;
    if (p_read) wr32(p_read, (uint32_t)got);
    hle_ret_stdcall(c, 5, 1u);
}
static void k32_WriteFile(CPU *c) {
    uint32_t h = hle_arg(c, 1), buf = hle_arg(c, 2), n = hle_arg(c, 3), p_wr = hle_arg(c, 4);
    if (h == 0xFFFFFFF5u || h == 0xFFFFFFF4u) { /* STD_OUTPUT / STD_ERROR */
        if (p_wr) wr32(p_wr, n);
        hle_ret_stdcall(c, 5, 1u); return;
    }
    k32_handle_t *s = lookup_handle_slot(h);
    if (!s || s->kind != HND_FILE || !s->fp) {
        if (p_wr) wr32(p_wr, 0u);
        hle_ret_stdcall(c, 5, 0u); return;
    }
    size_t wrote = (buf && n) ? fwrite(guest_ptr(buf), 1, n, s->fp) : 0u;
    if (p_wr) wr32(p_wr, (uint32_t)wrote);
    hle_ret_stdcall(c, 5, 1u);
}
static void k32_SetFilePointer(CPU *c) {
    k32_handle_t *s = lookup_handle_slot(hle_arg(c, 1));
    int32_t lo = (int32_t)hle_arg(c, 2);
    uint32_t hi_p = hle_arg(c, 3), method = hle_arg(c, 4);
    if (!s || s->kind != HND_FILE || !s->fp) { hle_ret_stdcall(c, 4, 0xFFFFFFFFu); return; }
    int64_t off = hi_p ? (((int64_t)(int32_t)rd32(hi_p) << 32) | (uint32_t)lo) : (int64_t)lo;
    int whence = (method == 1u) ? SEEK_CUR : (method == 2u) ? SEEK_END : SEEK_SET;
#ifdef _WIN32
    _fseeki64(s->fp, off, whence);
    int64_t pos = _ftelli64(s->fp);
#else
    fseeko(s->fp, (off_t)off, whence);
    int64_t pos = (int64_t)ftello(s->fp);
#endif
    if (hi_p) wr32(hi_p, (uint32_t)((uint64_t)pos >> 32));
    hle_ret_stdcall(c, 4, (uint32_t)(pos & 0xFFFFFFFFu));
}
static void k32_GetFileSize(CPU *c) {
    k32_handle_t *s = lookup_handle_slot(hle_arg(c, 1));
    uint32_t hi_p = hle_arg(c, 2);
    if (!s || s->kind != HND_FILE || !s->fp) { hle_ret_stdcall(c, 2, 0xFFFFFFFFu); return; }
#ifdef _WIN32
    int64_t cur = _ftelli64(s->fp); _fseeki64(s->fp, 0, SEEK_END); int64_t end = _ftelli64(s->fp); _fseeki64(s->fp, cur, SEEK_SET);
#else
    off_t cur = ftello(s->fp); fseeko(s->fp, 0, SEEK_END); off_t end = ftello(s->fp); fseeko(s->fp, cur, SEEK_SET);
#endif
    if (hi_p) wr32(hi_p, (uint32_t)((uint64_t)end >> 32));
    hle_ret_stdcall(c, 2, (uint32_t)(end & 0xFFFFFFFFu));
}
static void k32_GetFileSizeEx(CPU *c) {
    k32_handle_t *s = lookup_handle_slot(hle_arg(c, 1));
    uint32_t out_li = hle_arg(c, 2);
    if (!s || s->kind != HND_FILE || !s->fp || !out_li) { hle_ret_stdcall(c, 2, 0u); return; }
#ifdef _WIN32
    int64_t cur = _ftelli64(s->fp); _fseeki64(s->fp, 0, SEEK_END); int64_t end = _ftelli64(s->fp); _fseeki64(s->fp, cur, SEEK_SET);
#else
    off_t cur = ftello(s->fp); fseeko(s->fp, 0, SEEK_END); off_t end = ftello(s->fp); fseeko(s->fp, cur, SEEK_SET);
#endif
    wr64(out_li, (uint64_t)end);
    hle_ret_stdcall(c, 2, 1u);
}
static void k32_FlushFileBuffers(CPU *c) {
    k32_handle_t *s = lookup_handle_slot(hle_arg(c, 1));
    if (s && s->kind == HND_FILE && s->fp) fflush(s->fp);
    hle_ret_stdcall(c, 1, 1u);
}
static void k32_GetFileInformationByHandle(CPU *c) {
    k32_handle_t *s = lookup_handle_slot(hle_arg(c, 1));
    uint32_t out = hle_arg(c, 2);
    if (!s || s->kind != HND_FILE || !out) { hle_ret_stdcall(c, 2, 0u); return; }
    memset(guest_ptr(out), 0, 52u);
    wr32(out + 0u, 0x80u); /* FILE_ATTRIBUTE_NORMAL */
    wr32(out + 32u, (uint32_t)(s->file_size >> 32));
    wr32(out + 36u, (uint32_t)(s->file_size & 0xFFFFFFFFu));
    wr32(out + 40u, 1u);
    hle_ret_stdcall(c, 2, 1u);
}
static void k32_GetFileTime(CPU *c) {
    uint32_t fc = hle_arg(c, 2), fa = hle_arg(c, 3), fw = hle_arg(c, 4);
    uint64_t ft = 130000000000000000ULL;
    if (fc) wr64(fc, ft);
    if (fa) wr64(fa, ft);
    if (fw) wr64(fw, ft);
    hle_ret_stdcall(c, 4, 1u);
}
static uint32_t get_file_attrs_common(CPU *c, const char *win_path) {
    char hp[1024];
    if (dmc_vfs_resolve_read_path(win_path, hp, sizeof(hp)) != 0) {
        dmc_teb_set_last_error(c, 2u);
        return 0xFFFFFFFFu;
    }
    struct stat st;
    if (stat(hp, &st) != 0) {
        dmc_teb_set_last_error(c, 2u);
        return 0xFFFFFFFFu;
    }
    dmc_teb_set_last_error(c, 0u);
    return (st.st_mode & S_IFDIR) ? 0x10u : 0x80u; /* FILE_ATTRIBUTE_DIRECTORY vs NORMAL */
}
static void k32_GetFileAttributesW(CPU *c) {
    char p[1024]; dmc_guest_wstr_to_utf8(hle_arg(c, 1), p, sizeof(p));
    hle_ret_stdcall(c, 1, get_file_attrs_common(c, p));
}
static void k32_GetFileAttributesA(CPU *c) {
    uint32_t p = hle_arg(c, 1);
    hle_ret_stdcall(c, 1, get_file_attrs_common(c, p ? (const char *)guest_ptr(p) : ""));
}
static void k32_SetFileAttributesW(CPU *c) { hle_ret_stdcall(c, 2, 1u); }
static void k32_CreateDirectoryW(CPU *c) {
    char p[1024], hp[1024]; dmc_guest_wstr_to_utf8(hle_arg(c, 1), p, sizeof(p));
    if (dmc_vfs_resolve_write_path(p, hp, sizeof(hp)) == 0) {
#ifdef _WIN32
        _mkdir(hp);
#else
        mkdir(hp, 0755);
#endif
    }
    hle_ret_stdcall(c, 2, 1u);
}
static void k32_DeleteFileW(CPU *c) {
    char p[1024], hp[1024]; dmc_guest_wstr_to_utf8(hle_arg(c, 1), p, sizeof(p));
    int ok = (dmc_vfs_resolve_write_path(p, hp, sizeof(hp)) == 0 && remove(hp) == 0);
    hle_ret_stdcall(c, 1, ok ? 1u : 0u);
}
static void k32_MoveFileW(CPU *c) {
    char p1[1024], p2[1024], h1[1024], h2[1024];
    dmc_guest_wstr_to_utf8(hle_arg(c, 1), p1, sizeof(p1));
    dmc_guest_wstr_to_utf8(hle_arg(c, 2), p2, sizeof(p2));
    int ok = (dmc_vfs_resolve_write_path(p1, h1, sizeof(h1)) == 0 &&
              dmc_vfs_resolve_write_path(p2, h2, sizeof(h2)) == 0 &&
              rename(h1, h2) == 0);
    hle_ret_stdcall(c, 2, ok ? 1u : 0u);
}
static void k32_CopyFileW(CPU *c) {
    char p1[1024], p2[1024], h1[1024], h2[1024];
    dmc_guest_wstr_to_utf8(hle_arg(c, 1), p1, sizeof(p1));
    dmc_guest_wstr_to_utf8(hle_arg(c, 2), p2, sizeof(p2));
    if (dmc_vfs_resolve_read_path(p1, h1, sizeof(h1)) != 0 ||
        dmc_vfs_resolve_write_path(p2, h2, sizeof(h2)) != 0) {
        hle_ret_stdcall(c, 3, 0u); return;
    }
    FILE *fi = fopen(h1, "rb"), *fo = fi ? fopen(h2, "wb") : NULL;
    if (!fi || !fo) { if (fi) fclose(fi); if (fo) fclose(fo); hle_ret_stdcall(c, 3, 0u); return; }
    uint8_t buf[8192]; size_t n;
    while ((n = fread(buf, 1, sizeof(buf), fi)) > 0) fwrite(buf, 1, n, fo);
    fclose(fi); fclose(fo);
    hle_ret_stdcall(c, 3, 1u);
}
static void k32_RemoveDirectoryW(CPU *c) { hle_ret_stdcall(c, 1, 1u); }
static void k32_RemoveDirectoryA(CPU *c) { hle_ret_stdcall(c, 1, 1u); }

/* Directory listing helper for FindFirstFileW/A */
static void collect_dir_matches(const char *host_dir, const char *pattern,
                                find_entry_t **arr, uint32_t *cnt, uint32_t *cap) {
#ifdef _WIN32
    char search[1024];
    snprintf(search, sizeof(search), "%s\\*", host_dir);
    WIN32_FIND_DATAA fd;
    HANDLE hf = FindFirstFileA(search, &fd);
    if (hf == INVALID_HANDLE_VALUE) return;
    do {
        if (!wildcard_match_ci(pattern, fd.cFileName)) continue;
        int dup = 0;
        for (uint32_t i = 0; i < *cnt; ++i) {
            if (dmc_stricmp((*arr)[i].name, fd.cFileName) == 0) { dup = 1; break; }
        }
        if (dup) continue;
        if (*cnt >= *cap) {
            *cap = (*cap == 0u) ? 32u : (*cap * 2u);
            *arr = (find_entry_t *)realloc(*arr, (size_t)(*cap) * sizeof(find_entry_t));
        }
        find_entry_t *e = &(*arr)[(*cnt)++];
        snprintf(e->name, sizeof(e->name), "%s", fd.cFileName);
        e->attrs = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ? 0x10u : 0x80u;
        e->size  = ((uint64_t)fd.nFileSizeHigh << 32) | fd.nFileSizeLow;
    } while (FindNextFileA(hf, &fd));
    FindClose(hf);
#else
    DIR *d = opendir(host_dir);
    if (!d) return;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (!wildcard_match_ci(pattern, ent->d_name)) continue;
        int dup = 0;
        for (uint32_t i = 0; i < *cnt; ++i) {
            if (dmc_stricmp((*arr)[i].name, ent->d_name) == 0) { dup = 1; break; }
        }
        if (dup) continue;
        char full[1024];
        snprintf(full, sizeof(full), "%s/%s", host_dir, ent->d_name);
        struct stat st;
        if (stat(full, &st) != 0) continue;
        if (*cnt >= *cap) {
            *cap = (*cap == 0u) ? 32u : (*cap * 2u);
            *arr = (find_entry_t *)realloc(*arr, (size_t)(*cap) * sizeof(find_entry_t));
        }
        find_entry_t *e = &(*arr)[(*cnt)++];
        snprintf(e->name, sizeof(e->name), "%s", ent->d_name);
        e->attrs = S_ISDIR(st.st_mode) ? 0x10u : 0x80u;
        e->size  = (uint64_t)st.st_size;
    }
    closedir(d);
#endif
}

static void write_find_data_w(uint32_t va, const find_entry_t *e) {
    /* sizeof(WIN32_FIND_DATAW) == 592 bytes; cFileName at +44 (260 WCHARs) */
    memset(guest_ptr(va), 0, 592u);
    wr32(va +  0u, e->attrs);
    wr32(va + 28u, (uint32_t)(e->size >> 32));
    wr32(va + 32u, (uint32_t)(e->size & 0xFFFFFFFFu));
    dmc_utf8_to_guest_wstr(e->name, va + 44u, 260u);
}

static void write_find_data_a(uint32_t va, const find_entry_t *e) {
    /* sizeof(WIN32_FIND_DATAA) == 320 bytes; cFileName at +44 (260 chars) */
    memset(guest_ptr(va), 0, 320u);
    wr32(va +  0u, e->attrs);
    wr32(va + 28u, (uint32_t)(e->size >> 32));
    wr32(va + 32u, (uint32_t)(e->size & 0xFFFFFFFFu));
    snprintf((char *)guest_ptr(va + 44u), 260u, "%s", e->name);
}

static uint32_t find_first_common(CPU *c, const char *win_pat, uint32_t out_va, int is_wide) {
    char rel[1024];
    int is_ud = 0;
    normalize_win_path(win_pat, rel, sizeof(rel), &is_ud);

    char dir_rel[1024], pat[260];
    const char *sl = strrchr(rel, '/');
    if (sl) {
        size_t dl = (size_t)(sl - rel);
        memcpy(dir_rel, rel, dl); dir_rel[dl] = '\0';
        snprintf(pat, sizeof(pat), "%s", sl + 1);
    } else {
        dir_rel[0] = '\0';
        snprintf(pat, sizeof(pat), "%s", rel);
    }

    find_entry_t *arr = NULL;
    uint32_t cnt = 0, cap = 0;
    char hdir[1024];

    if (dir_rel[0]) {
        if (dmc_resolve_rel_path(g_user_dir, dir_rel, hdir, sizeof(hdir)) == 0) {
            collect_dir_matches(hdir, pat, &arr, &cnt, &cap);
        }
        if (!is_ud && dmc_resolve_rel_path(g_game_dir, dir_rel, hdir, sizeof(hdir)) == 0) {
            collect_dir_matches(hdir, pat, &arr, &cnt, &cap);
        }
    } else {
        collect_dir_matches(g_user_dir, pat, &arr, &cnt, &cap);
        if (!is_ud) collect_dir_matches(g_game_dir, pat, &arr, &cnt, &cap);
    }

    if (cnt == 0u) {
        free(arr);
        dmc_hle_log("VFS_MISS", "FindFirstFile('%s') -> 0 matches", win_pat);
        dmc_teb_set_last_error(c, 2u);
        return 0xFFFFFFFFu;
    }

    k32_handle_t *s = NULL;
    uint32_t h = alloc_handle_slot(HND_FIND, &s);
    if (!h) { free(arr); return 0xFFFFFFFFu; }
    s->find_items  = arr;
    s->find_count  = cnt;
    s->find_cursor = 1u;
    if (is_wide) write_find_data_w(out_va, &arr[0]);
    else         write_find_data_a(out_va, &arr[0]);
    dmc_teb_set_last_error(c, 0u);
    return h;
}

static void k32_FindFirstFileW(CPU *c) {
    char p[1024]; dmc_guest_wstr_to_utf8(hle_arg(c, 1), p, sizeof(p));
    hle_ret_stdcall(c, 2, find_first_common(c, p, hle_arg(c, 2), 1));
}
static void k32_FindFirstFileA(CPU *c) {
    uint32_t p = hle_arg(c, 1);
    hle_ret_stdcall(c, 2, find_first_common(c, p ? (const char *)guest_ptr(p) : "", hle_arg(c, 2), 0));
}
static void k32_FindNextFileW(CPU *c) {
    k32_handle_t *s = lookup_handle_slot(hle_arg(c, 1));
    uint32_t out = hle_arg(c, 2);
    if (!s || s->kind != HND_FIND || s->find_cursor >= s->find_count) {
        dmc_teb_set_last_error(c, 18u); /* ERROR_NO_MORE_FILES */
        hle_ret_stdcall(c, 2, 0u); return;
    }
    write_find_data_w(out, &s->find_items[s->find_cursor++]);
    hle_ret_stdcall(c, 2, 1u);
}
static void k32_FindNextFileA(CPU *c) {
    k32_handle_t *s = lookup_handle_slot(hle_arg(c, 1));
    uint32_t out = hle_arg(c, 2);
    if (!s || s->kind != HND_FIND || s->find_cursor >= s->find_count) {
        dmc_teb_set_last_error(c, 18u);
        hle_ret_stdcall(c, 2, 0u); return;
    }
    write_find_data_a(out, &s->find_items[s->find_cursor++]);
    hle_ret_stdcall(c, 2, 1u);
}
static void k32_FindClose(CPU *c) { release_handle_slot(hle_arg(c, 1)); hle_ret_stdcall(c, 1, 1u); }

/* File Mapping (32-bit guest VA backed!) */
static void k32_CreateFileMappingW(CPU *c) {
    uint32_t fh = hle_arg(c, 1), sz_hi = hle_arg(c, 4), sz_lo = hle_arg(c, 5);
    k32_handle_t *s = NULL;
    uint32_t h = alloc_handle_slot(HND_MAPPING, &s);
    if (!h) { hle_ret_stdcall(c, 6, 0u); return; }
    s->map_file_handle = fh;
    s->map_max_size    = ((uint64_t)sz_hi << 32) | sz_lo;
    hle_ret_stdcall(c, 6, h);
}
static void k32_MapViewOfFile(CPU *c) {
    k32_handle_t *m = lookup_handle_slot(hle_arg(c, 1));
    uint64_t off = ((uint64_t)hle_arg(c, 3) << 32) | hle_arg(c, 4);
    uint32_t nbytes = hle_arg(c, 5);
    if (!m || m->kind != HND_MAPPING) { hle_ret_stdcall(c, 5, 0u); return; }
    k32_handle_t *f = lookup_handle_slot(m->map_file_handle);
    if (nbytes == 0u) {
        uint64_t total = f ? f->file_size : m->map_max_size;
        nbytes = (total > off) ? (uint32_t)(total - off) : 4096u;
    }
    uint32_t va = guest_virtual_alloc(0u, nbytes, DMC_MEM_RESERVE | DMC_MEM_COMMIT, DMC_PAGE_READWRITE);
    if (va && f && f->kind == HND_FILE && f->fp) {
#ifdef _WIN32
        _fseeki64(f->fp, (int64_t)off, SEEK_SET);
#else
        fseeko(f->fp, (off_t)off, SEEK_SET);
#endif
        (void)fread(guest_ptr(va), 1, nbytes, f->fp);
    }
    hle_ret_stdcall(c, 5, va);
}
static void k32_UnmapViewOfFile(CPU *c) {
    guest_virtual_free(hle_arg(c, 1), 0u, DMC_MEM_RELEASE);
    hle_ret_stdcall(c, 1, 1u);
}

/* =========================================================================
 * Sync Primitives & Threading (Portable Windows + POSIX/Android)
 * ========================================================================= */
static void k32_InitCS(CPU *c)       { (void)get_or_create_cs(hle_arg(c, 1)); hle_ret_stdcall(c, 1, 0u); }
static void k32_InitCSSpin(CPU *c)   { (void)get_or_create_cs(hle_arg(c, 1)); hle_ret_stdcall(c, 2, 1u); }
static void k32_SetCSSpin(CPU *c)    { hle_ret_stdcall(c, 2, 0u); }
static void k32_DeleteCS(CPU *c)     { delete_cs_slot(hle_arg(c, 1)); hle_ret_stdcall(c, 1, 0u); }
/* Win32 critical sections spin before sleeping (UE3/CRT heaps use spin counts of
 * ~4000). Guest CS mutexes here are PTHREAD_PRIO_INHERIT, whose contended lock and
 * unlock both enter the kernel (futex_lock_pi / futex_unlock_pi): in simpleperf they
 * were half of the render thread's syscalls, almost all on UE3's GMalloc lock shared
 * with the game thread. A bounded spin on trylock (a userspace CAS, no syscall) takes
 * the lock without a kernel waiter in the common short-hold case, so the owner's
 * unlock stays on the fast path too. */
static inline void k32_cs_enter(k32_mutex_t *m) {
#ifdef _WIN32
    EnterCriticalSection(m);
#else
    if (pthread_mutex_trylock(m) == 0) return;
    for (int i = 1; i <= 2048; ++i) {
#if defined(__aarch64__)
        __asm__ __volatile__("yield" ::: "memory");
#elif defined(__x86_64__) || defined(__i386__)
        __builtin_ia32_pause();
#endif
        if ((i & 15) == 0 && pthread_mutex_trylock(m) == 0) return;
    }
    pthread_mutex_lock(m);
#endif
}
static void k32_EnterCS(CPU *c)      { k32_mutex_t *m = get_or_create_cs(hle_arg(c, 1)); if (m) k32_cs_enter(m); hle_ret_stdcall(c, 1, 0u); }
static void k32_LeaveCS(CPU *c)      { k32_mutex_t *m = get_or_create_cs(hle_arg(c, 1)); if (m) k32_unlock(m); hle_ret_stdcall(c, 1, 0u); }
static void k32_TryEnterCS(CPU *c) {
    k32_mutex_t *m = get_or_create_cs(hle_arg(c, 1));
    uint32_t ok = 0u;
    if (m) {
#ifdef _WIN32
        ok = TryEnterCriticalSection(m) ? 1u : 0u;
#else
        ok = (pthread_mutex_trylock(m) == 0) ? 1u : 0u;
#endif
    }
    hle_ret_stdcall(c, 1, ok);
}

static uint32_t create_event_common(int manual, int init_sig) {
    k32_handle_t *s = NULL;
    uint32_t h = alloc_handle_slot(HND_EVENT, &s);
    if (!h) return 0u;
#ifndef DMC_USE_POSIX_SYNC
    s->win_handle = CreateEventA(NULL, manual != 0, init_sig != 0, NULL);
#else
    pthread_mutex_lock(&g_k32_sync_mu);
    s->manual_reset = manual;
    s->signaled = init_sig;
    pthread_mutex_unlock(&g_k32_sync_mu);
#endif
    return h;
}
static void k32_CreateEventW(CPU *c) { hle_ret_stdcall(c, 4, create_event_common(hle_arg(c, 2) != 0u, hle_arg(c, 3) != 0u)); }
static void k32_CreateEventA(CPU *c) { k32_CreateEventW(c); }
static void k32_OpenEventW(CPU *c)   { hle_ret_stdcall(c, 3, 0u); }
static void k32_SetEvent(CPU *c) {
    k32_handle_t *s = lookup_handle_slot(hle_arg(c, 1));
    if (s && s->kind == HND_EVENT) {
#ifndef DMC_USE_POSIX_SYNC
        SetEvent(s->win_handle);
#else
        pthread_mutex_lock(&g_k32_sync_mu);
        /* Already signaled: every waiter that went to sleep since the flag was last
         * cleared has been woken by the SetEvent that set it (waiters re-check the flag
         * under this mutex before sleeping), so another wake is a redundant futex
         * syscall. UE3 calls SetEvent for every enqueued render command, usually
         * several times before the rendering thread gets to run. The flag is not a
         * counter, so which waiters end up released is unchanged. */
        int was_signaled = s->signaled;
        s->signaled = 1;
        if (!was_signaled) sync_signal_slot_locked(s, s->manual_reset != 0);
        pthread_mutex_unlock(&g_k32_sync_mu);
#endif
    }
    hle_ret_stdcall(c, 1, 1u);
}
static void k32_PulseEvent(CPU *c) {
    k32_handle_t *s = lookup_handle_slot(hle_arg(c, 1));
    if (s && s->kind == HND_EVENT) {
#ifndef DMC_USE_POSIX_SYNC
        PulseEvent(s->win_handle);
#else
        /* Keep event signaled so an asynchronous waiter entering right after PulseEvent
         * never suffers a lost-wakeup deadlock on ARM64/Android scheduling. */
        pthread_mutex_lock(&g_k32_sync_mu);
        s->signaled = 1;
        sync_signal_slot_locked(s, 1);
        pthread_mutex_unlock(&g_k32_sync_mu);
#endif
    }
    hle_ret_stdcall(c, 1, 1u);
}
static void k32_ResetEvent(CPU *c) {
    k32_handle_t *s = lookup_handle_slot(hle_arg(c, 1));
    if (s && s->kind == HND_EVENT) {
#ifndef DMC_USE_POSIX_SYNC
        ResetEvent(s->win_handle);
#else
        pthread_mutex_lock(&g_k32_sync_mu);
        s->signaled = 0;
        pthread_mutex_unlock(&g_k32_sync_mu);
#endif
    }
    hle_ret_stdcall(c, 1, 1u);
}
static void k32_CreateMutexA(CPU *c) {
    k32_handle_t *s = NULL;
    uint32_t h = alloc_handle_slot(HND_MUTEX, &s);
    if (h) {
#ifndef DMC_USE_POSIX_SYNC
        s->win_handle = CreateMutexA(NULL, hle_arg(c, 2) != 0u, NULL);
#else
        uint32_t my_tid = FS_RD32(c, DMC_TEB_OFF_TID);
        if (!my_tid) my_tid = 1u;
        pthread_mutex_lock(&g_k32_sync_mu);
        if (hle_arg(c, 2) != 0u) {
            s->mutex_owner_tid = my_tid;
            s->mutex_recursion = 1u;
        } else {
            s->mutex_owner_tid = 0u;
            s->mutex_recursion = 0u;
        }
        pthread_mutex_unlock(&g_k32_sync_mu);
#endif
    }
    hle_ret_stdcall(c, 3, h);
}
static void k32_ReleaseMutex(CPU *c) {
    k32_handle_t *s = lookup_handle_slot(hle_arg(c, 1));
    if (s && s->kind == HND_MUTEX) {
#ifndef DMC_USE_POSIX_SYNC
        ReleaseMutex(s->win_handle);
#else
        pthread_mutex_lock(&g_k32_sync_mu);
        if (s->mutex_recursion > 0u) {
            s->mutex_recursion--;
            if (s->mutex_recursion == 0u) {
                s->mutex_owner_tid = 0u;
                sync_signal_slot_locked(s, 0);
            }
        }
        pthread_mutex_unlock(&g_k32_sync_mu);
#endif
    }
    hle_ret_stdcall(c, 1, 1u);
}
static void k32_CreateSemaphoreA(CPU *c) {
    int init_c = (int)hle_arg(c, 2), max_c = (int)hle_arg(c, 3);
    k32_handle_t *s = NULL;
    uint32_t h = alloc_handle_slot(HND_SEMAPHORE, &s);
    if (h) {
#ifndef DMC_USE_POSIX_SYNC
        s->win_handle = CreateSemaphoreA(NULL, init_c, max_c, NULL);
#else
        pthread_mutex_lock(&g_k32_sync_mu);
        s->sem_count = init_c;
        s->sem_max   = max_c;
        pthread_mutex_unlock(&g_k32_sync_mu);
#endif
    }
    hle_ret_stdcall(c, 4, h);
}
static void k32_ReleaseSemaphore(CPU *c) {
    k32_handle_t *s = lookup_handle_slot(hle_arg(c, 1));
    int rel = (int)hle_arg(c, 2);
    uint32_t prev_p = hle_arg(c, 3);
    if (s && s->kind == HND_SEMAPHORE) {
#ifndef DMC_USE_POSIX_SYNC
        LONG prev = 0;
        ReleaseSemaphore(s->win_handle, rel, &prev);
        if (prev_p) wr32(prev_p, (uint32_t)prev);
#else
        pthread_mutex_lock(&g_k32_sync_mu);
        if (prev_p) wr32(prev_p, (uint32_t)s->sem_count);
        s->sem_count += rel;
        if (s->sem_count > s->sem_max) s->sem_count = s->sem_max;
        sync_signal_slot_locked(s, rel > 1);
        pthread_mutex_unlock(&g_k32_sync_mu);
#endif
    }
    hle_ret_stdcall(c, 3, 1u);
}

#ifdef DMC_USE_POSIX_SYNC
static int sync_handle_ready_locked(const k32_handle_t *s, uint32_t expected_gen, uint32_t my_tid) {
    if (!s || !s->in_use || s->gen != expected_gen) return 1;
    if (s->kind == HND_EVENT)     return s->signaled != 0;
    if (s->kind == HND_MUTEX)     return (s->mutex_recursion == 0u) || (s->mutex_owner_tid == my_tid);
    if (s->kind == HND_SEMAPHORE) return s->sem_count > 0;
    if (s->kind == HND_THREAD)    return s->thread_done != 0;
    return 1;
}

static void sync_handle_consume_locked(k32_handle_t *s, uint32_t expected_gen, uint32_t my_tid) {
    if (!s || !s->in_use || s->gen != expected_gen) return;
    if (s->kind == HND_EVENT && !s->manual_reset) s->signaled = 0;
    else if (s->kind == HND_MUTEX) { s->mutex_owner_tid = my_tid; s->mutex_recursion++; }
    else if (s->kind == HND_SEMAPHORE && s->sem_count > 0) s->sem_count--;
}
#endif

#ifdef __ANDROID__
/* ---- [PERF] blocked-wait accounting: ns each OS thread spent asleep inside
 * WaitForSingle/MultipleObjects, read (and reset) by the jni_bridge telemetry thread. */
#define K32_WAIT_ACCT_SLOTS 256u
typedef struct { int tid; int pad; uint64_t ns; } k32_wait_acct_t;
static k32_wait_acct_t g_k32_wait_acct[K32_WAIT_ACCT_SLOTS];

static k32_wait_acct_t *k32_wait_acct_slot(int tid, int create) {
    uint32_t h = ((uint32_t)tid * 2654435761u) >> 24;
    for (uint32_t i = 0u; i < K32_WAIT_ACCT_SLOTS; ++i) {
        k32_wait_acct_t *e = &g_k32_wait_acct[(h + i) & (K32_WAIT_ACCT_SLOTS - 1u)];
        int cur = __atomic_load_n(&e->tid, __ATOMIC_ACQUIRE);
        if (cur == tid) return e;
        if (cur == 0) {
            if (!create) return NULL;
            int expect = 0;
            if (__atomic_compare_exchange_n(&e->tid, &expect, tid, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE) ||
                expect == tid) {
                return e;
            }
        }
    }
    return NULL;
}
static void k32_wait_acct_add(uint64_t ns) {
    k32_wait_acct_t *e = k32_wait_acct_slot((int)gettid(), 1);
    if (e) __atomic_add_fetch(&e->ns, ns, __ATOMIC_RELAXED);
}
uint64_t dmc_k32_take_wait_ns(int tid);
uint64_t dmc_k32_take_wait_ns(int tid) {
    k32_wait_acct_t *e = k32_wait_acct_slot(tid, 0);
    return e ? __atomic_exchange_n(&e->ns, 0ull, __ATOMIC_RELAXED) : 0ull;
}
#endif

static uint32_t wait_multiple_impl(uint32_t cnt, const uint32_t *handles, int wait_all,
                                   uint32_t ms, int alertable, uint32_t my_tid) {
    if (cnt == 0u || !handles) return 0xFFFFFFFFu; /* WAIT_FAILED */
    if (cnt > 64u) cnt = 64u;
    /* Park cleanly outside g_k32_sync_mu before entering any WaitFor*Object(s) */
    dmc_engine_pause_safepoint();
#ifndef DMC_USE_POSIX_SYNC
    (void)my_tid;
    HANDLE raw[64];
    for (uint32_t i = 0; i < cnt; ++i) {
        k32_handle_t *s = lookup_handle_slot(handles[i]);
        if (!s || !s->win_handle) {
            if (!wait_all) return i;
            return 0u;
        }
        raw[i] = s->win_handle;
    }
    uint32_t result = (cnt == 1u)
        ? (uint32_t)WaitForSingleObjectEx(raw[0], ms, alertable != 0)
        : (uint32_t)WaitForMultipleObjectsEx(cnt, raw, wait_all != 0, ms, alertable != 0);
    dmc_engine_pause_safepoint();
    return result;
#else
    (void)alertable;
    if (!my_tid) my_tid = 1u;
    k32_handle_t *slots[64];
    uint32_t slot_gen[64];
    pthread_mutex_lock(&g_k32_sync_mu);
    for (uint32_t i = 0; i < cnt; ++i) {
        slots[i] = lookup_handle_slot(handles[i]);
        slot_gen[i] = slots[i] ? slots[i]->gen : 0u;
    }
    struct timespec ts;
    int has_timeout = (ms != 0xFFFFFFFFu && ms != 0u);
    if (has_timeout) {
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_sec  += (time_t)(ms / 1000u);
        ts.tv_nsec += (long)((ms % 1000u) * 1000000u);
        if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
    }
    pthread_cond_t *wait_cv = &g_k32_wmo_cv;
    int is_wmo = 1;
    ptrdiff_t wait_idx = -1;
    if (cnt == 1u && slots[0]) {
        ptrdiff_t idx = slots[0] - g_k32_handles;
        if (idx >= 0 && idx < (ptrdiff_t)MAX_K32_HANDLES) {
            wait_cv = &g_k32_slot_cv[idx];
            is_wmo = 0;
            wait_idx = idx;
        }
    }
    if (is_wmo) g_k32_wmo_waiters++;
    else        g_k32_slot_waiters[wait_idx]++;
    uint32_t result = 0x102u; /* WAIT_TIMEOUT */
    for (;;) {
        if (!wait_all) {
            int found = -1;
            for (uint32_t i = 0; i < cnt; ++i) {
                if (sync_handle_ready_locked(slots[i], slot_gen[i], my_tid)) {
                    found = (int)i;
                    break;
                }
            }
            if (found >= 0) {
                sync_handle_consume_locked(slots[found], slot_gen[found], my_tid);
                result = (uint32_t)found; /* WAIT_OBJECT_0 + found */
                break;
            }
        } else {
            int all_ready = 1;
            for (uint32_t i = 0; i < cnt; ++i) {
                if (!sync_handle_ready_locked(slots[i], slot_gen[i], my_tid)) {
                    all_ready = 0;
                    break;
                }
            }
            if (all_ready) {
                for (uint32_t i = 0; i < cnt; ++i) {
                    sync_handle_consume_locked(slots[i], slot_gen[i], my_tid);
                }
                result = 0u; /* WAIT_OBJECT_0 */
                break;
            }
        }
        if (ms == 0u) { result = 0x102u; break; }
#ifdef __ANDROID__
        uint64_t w0 = k32_mono_ns();
#endif
        int rc = has_timeout ? pthread_cond_timedwait(wait_cv, &g_k32_sync_mu, &ts)
                             : pthread_cond_wait(wait_cv, &g_k32_sync_mu);
#ifdef __ANDROID__
        k32_wait_acct_add(k32_mono_ns() - w0);
#endif
        if (rc == ETIMEDOUT) { result = 0x102u; break; }
    }
    if (is_wmo) g_k32_wmo_waiters--;
    else        g_k32_slot_waiters[wait_idx]--;
    pthread_mutex_unlock(&g_k32_sync_mu);
    /* Park cleanly strictly OUTSIDE g_k32_sync_mu after waking/timing out */
    dmc_engine_pause_safepoint();
    return result;
#endif
}

static void k32_WaitForSingleObject(CPU *c) {
    uint32_t h = hle_arg(c, 1);
    hle_ret_stdcall(c, 2, wait_multiple_impl(1u, &h, 0, hle_arg(c, 2), 0, FS_RD32(c, DMC_TEB_OFF_TID)));
}
static void k32_WaitForSingleObjectEx(CPU *c) {
    uint32_t h = hle_arg(c, 1);
    hle_ret_stdcall(c, 3, wait_multiple_impl(1u, &h, 0, hle_arg(c, 2), hle_arg(c, 3) != 0u, FS_RD32(c, DMC_TEB_OFF_TID)));
}
static void k32_WaitForMultipleObjects(CPU *c) {
    uint32_t cnt = hle_arg(c, 1), arr = hle_arg(c, 2), wait_all = hle_arg(c, 3), ms = hle_arg(c, 4);
    uint32_t handles[64];
    if (cnt > 64u) cnt = 64u;
    for (uint32_t i = 0; i < cnt; ++i) handles[i] = rd32(arr + i * 4u);
    hle_ret_stdcall(c, 4, wait_multiple_impl(cnt, handles, wait_all != 0u, ms, 0, FS_RD32(c, DMC_TEB_OFF_TID)));
}
static void k32_WaitForMultipleObjectsEx(CPU *c) {
    uint32_t cnt = hle_arg(c, 1), arr = hle_arg(c, 2), wait_all = hle_arg(c, 3), ms = hle_arg(c, 4), alert = hle_arg(c, 5);
    uint32_t handles[64];
    if (cnt > 64u) cnt = 64u;
    for (uint32_t i = 0; i < cnt; ++i) handles[i] = rd32(arr + i * 4u);
    hle_ret_stdcall(c, 5, wait_multiple_impl(cnt, handles, wait_all != 0u, ms, alert != 0u, FS_RD32(c, DMC_TEB_OFF_TID)));
}
#if !defined(_WIN32) || defined(DMC_USE_POSIX_SYNC)
/* Win32 Sleep(0)/SwitchToThread hand the core to another ready thread, but Linux
 * sched_yield() returns at once when nothing else is queued on that core, so guest
 * spin-wait loops (PhysX/NTJobCode workers, engine fences) keep a big core 100% busy
 * and starve the job/DXVK threads. After a long run of back-to-back yields from the
 * same thread, back off with a short real sleep; isolated yields stay sched_yield(). */
#define K32_YIELD_SPIN_LIMIT 256u
static void k32_yield_adaptive(void) {
    static __thread uint32_t t_streak;
    static __thread uint64_t t_last_exit_ns;
    uint64_t now = k32_mono_ns();
    if (t_last_exit_ns != 0u && now - t_last_exit_ns < 200000ull) {
        if (t_streak < 0xFFFFFFFFu) t_streak++;
    } else {
        t_streak = 0u;
    }
    if (t_streak < K32_YIELD_SPIN_LIMIT) {
        sched_yield();
    } else {
        struct timespec d = { 0, 50000L }; /* 50 us */
        nanosleep(&d, NULL);
    }
    t_last_exit_ns = k32_mono_ns();
}
#endif

static void k32_SwitchToThread(CPU *c) {
    dmc_engine_pause_safepoint();
#ifndef DMC_USE_POSIX_SYNC
    hle_ret_stdcall(c, 0, SwitchToThread() ? 1u : 0u);
#else
    k32_yield_adaptive();
    hle_ret_stdcall(c, 0, 1u);
#endif
}

#ifndef _WIN32
static int win32_prio_to_nice(int32_t p) {
    /* Android top-app threads inherit nice = -10 (PRI=29); AudioTrack runs at -16 (PRI=35).
     * Map Win32 priorities relative to -10 so THREAD_PRIORITY_ABOVE_NORMAL (+1, used by Wwise
     * AK::EventManager & AK::IOThread) runs ABOVE Game/Render/PhysX/Morpheme/DXVK (-10)! */
    if (p >= 15) return -19; /* THREAD_PRIORITY_TIME_CRITICAL */
    if (p >= 1)  return -16; /* THREAD_PRIORITY_ABOVE_NORMAL / HIGHEST -> Android audio tier */
    if (p == 0)  return -10; /* THREAD_PRIORITY_NORMAL -> Android top-app baseline */
    if (p >= -1) return -2;  /* THREAD_PRIORITY_BELOW_NORMAL */
    return 4;                /* THREAD_PRIORITY_LOWEST / IDLE */
}
static int apply_linux_thread_nice(int tid, int nice_val) {
    if (setpriority(PRIO_PROCESS, (id_t)tid, nice_val) != 0 && nice_val < -10) {
        if (nice_val < -16 && setpriority(PRIO_PROCESS, (id_t)tid, -16) == 0) {
            /* fell back to -16 */
        } else if (nice_val < -14 && setpriority(PRIO_PROCESS, (id_t)tid, -14) == 0) {
            /* fell back to -14 */
        } else if (nice_val < -12 && setpriority(PRIO_PROCESS, (id_t)tid, -12) == 0) {
            /* fell back to -12 */
        } else {
            (void)setpriority(PRIO_PROCESS, (id_t)tid, -10);
        }
    }
    errno = 0;
    int actual = getpriority(PRIO_PROCESS, (id_t)tid);
    return (errno == 0) ? actual : nice_val;
}
#endif

typedef struct {
    uint32_t          start_va;
    uint32_t          param_va;
    k32_handle_t     *slot;
    uint32_t          slot_gen;
    dmc_thread_ctx_t *tctx;
} k32_thread_boot_t;

#ifndef DMC_USE_POSIX_SYNC
static DWORD WINAPI k32_thread_proc(LPVOID lp) {
#else
static void *k32_thread_proc(void *lp) {
#endif
    k32_thread_boot_t *tb = (k32_thread_boot_t *)lp;
    uint32_t start_va = tb->start_va, param_va = tb->param_va;
    k32_handle_t *volatile slot = tb->slot;
    volatile uint32_t slot_gen = tb->slot_gen;
    dmc_thread_ctx_t *volatile tctx = tb->tctx;
    free(tb);
#ifndef _WIN32
    {   /* Host thread name = guest entry VA until UE3's SetThreadName renames it */
        char tn[16];
        snprintf(tn, sizeof(tn), "g%08X", (unsigned)start_va);
        (void)pthread_setname_np(pthread_self(), tn);
    }
#endif

#ifdef DMC_USE_POSIX_SYNC
    {
        ptrdiff_t sidx = slot - g_k32_handles;
        pthread_cond_t *scv = (sidx >= 0 && sidx < (ptrdiff_t)MAX_K32_HANDLES)
                              ? &g_k32_slot_cv[sidx] : &g_k32_wmo_cv;
        int init_prio = 0, has_prio = 0;
        pthread_mutex_lock(&g_k32_sync_mu);
#ifdef __ANDROID__
        if (slot->in_use && slot->kind == HND_THREAD && slot->gen == slot_gen) {
            slot->os_tid = (int)gettid();
        }
#endif
        int *wcount = (scv == &g_k32_wmo_cv) ? &g_k32_wmo_waiters : &g_k32_slot_waiters[sidx];
        while (slot->in_use && slot->kind == HND_THREAD && slot->gen == slot_gen && slot->suspended) {
            (*wcount)++;
            pthread_cond_wait(scv, &g_k32_sync_mu);
            (*wcount)--;
        }
        if (slot->in_use && slot->kind == HND_THREAD && slot->gen == slot_gen && slot->thread_prio_set) {
            has_prio = 1;
            init_prio = slot->thread_priority;
        }
        pthread_mutex_unlock(&g_k32_sync_mu);
#ifndef _WIN32
        if (has_prio) {
            int req_nice = win32_prio_to_nice(init_prio);
            int actual_nice = apply_linux_thread_nice(0, req_nice);
            if (init_prio > 0) {
                dmc_hle_log("THREAD", "Applied deferred thread priority (prio=%d -> req_nice=%d, actual_nice=%d)",
                            init_prio, req_nice, actual_nice);
            }
        }
#else
        (void)init_prio; (void)has_prio;
#endif
    }
#else
    (void)slot;
    (void)slot_gen;
#endif

    if (!tctx) tctx = dmc_thread_acquire(0);
    volatile uint32_t rc = 0u;
    if (tctx) {
        dmc_thread_ctx_t *cur = tctx;
        CPU c;
        dmc_thread_bind(cur, &c);
        cur->has_exit_jb = 1;
        cur->exit_code = 0u;
        if (setjmp(cur->exit_jb) == 0) {
            push32(&c, param_va);
            push32(&c, DMC_EH_FUNCLET_RET_VA);
            dispatch(&c, start_va);
            rc = c.eax;
        } else {
            rc = tctx->exit_code;
        }
        tctx->has_exit_jb = 0;
        dmc_thread_release(tctx);
    }
#ifdef DMC_USE_POSIX_SYNC
    pthread_mutex_lock(&g_k32_sync_mu);
    if (slot->in_use && slot->kind == HND_THREAD && slot->gen == slot_gen) {
        slot->thread_exit_code = rc;
        slot->thread_done = 1;
        sync_signal_slot_locked(slot, 1);
    }
    pthread_mutex_unlock(&g_k32_sync_mu);
    return (void *)(uintptr_t)rc;
#else
    return (DWORD)rc;
#endif
}

static void k32_CreateThread(CPU *c) {
    uint32_t start_va = hle_arg(c, 3), param_va = hle_arg(c, 4), flags = hle_arg(c, 5), tid_p = hle_arg(c, 6);
    k32_handle_t *s = NULL;
    uint32_t h = alloc_handle_slot(HND_THREAD, &s);
    if (!h) { hle_ret_stdcall(c, 6, 0u); return; }
    /* Acquire guest TEB/TID synchronously BEFORE spawning so *lpThreadId ALWAYS matches
     * GetCurrentThreadId() inside the new thread (critical for UE3 IsInRenderingThread()!). */
    dmc_thread_ctx_t *tctx = dmc_thread_acquire(0);
    if (!tctx) {
        release_handle_slot(h);
        hle_ret_stdcall(c, 6, 0u);
        return;
    }
    k32_thread_boot_t *tb = (k32_thread_boot_t *)malloc(sizeof(*tb));
    if (!tb) {
        dmc_thread_release(tctx);
        release_handle_slot(h);
        hle_ret_stdcall(c, 6, 0u);
        return;
    }
    tb->start_va = start_va;
    tb->param_va = param_va;
    tb->slot     = s;
    tb->slot_gen = s->gen;
    tb->tctx     = tctx;
    if (tid_p) wr32(tid_p, tctx->tid);
    dmc_hle_log("THREAD", "CreateThread(tid=0x%X, start=0x%08X, flags=0x%X)", tctx->tid, start_va, flags);
#ifndef DMC_USE_POSIX_SYNC
    DWORD host_tid = 0;
    s->win_handle = CreateThread(NULL, 8u * 1024u * 1024u, k32_thread_proc, tb, flags, &host_tid);
    if (!s->win_handle) {
        free(tb);
        dmc_thread_release(tctx);
        release_handle_slot(h);
        hle_ret_stdcall(c, 6, 0u);
        return;
    }
#else
    pthread_mutex_lock(&g_k32_sync_mu);
    s->suspended = (flags & 4u) != 0u;
    s->thread_done = 0;
    pthread_mutex_unlock(&g_k32_sync_mu);
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 8u * 1024u * 1024u);
    int prc = pthread_create(&s->pt, &attr, k32_thread_proc, tb);
    pthread_attr_destroy(&attr);
    if (prc != 0) {
        free(tb);
        dmc_thread_release(tctx);
        release_handle_slot(h);
        hle_ret_stdcall(c, 6, 0u);
        return;
    }
    pthread_detach(s->pt);
#endif
    hle_ret_stdcall(c, 6, h);
}
static void k32_ResumeThread(CPU *c) {
    k32_handle_t *s = lookup_handle_slot(hle_arg(c, 1));
    if (s && s->kind == HND_THREAD) {
#ifndef DMC_USE_POSIX_SYNC
        if (s->win_handle) ResumeThread(s->win_handle);
#else
        pthread_mutex_lock(&g_k32_sync_mu);
        s->suspended = 0;
        sync_signal_slot_locked(s, 1);
        pthread_mutex_unlock(&g_k32_sync_mu);
#endif
    }
    hle_ret_stdcall(c, 1, 1u);
}
static void k32_ExitThread(CPU *c) {
    uint32_t code = hle_arg(c, 1);
    dmc_thread_exit_current(code);
    hle_ret_stdcall(c, 1, 0u);
}
static void k32_GetExitCodeThread(CPU *c) {
    k32_handle_t *s = lookup_handle_slot(hle_arg(c, 1));
    uint32_t out = hle_arg(c, 2);
    if (out) {
#ifndef DMC_USE_POSIX_SYNC
        DWORD ec = 0;
        if (s && s->win_handle) GetExitCodeThread(s->win_handle, &ec);
        wr32(out, (uint32_t)ec);
#else
        wr32(out, (s && s->thread_done) ? s->thread_exit_code : 259u /* STILL_ACTIVE */);
#endif
    }
    hle_ret_stdcall(c, 2, 1u);
}
static void k32_SetThreadPriority(CPU *c) {
    uint32_t h = hle_arg(c, 1);
    int32_t prio = (int32_t)hle_arg(c, 2);
#ifndef _WIN32
    int nice_val = win32_prio_to_nice(prio);
    if (h == 0xFFFFFFFEu /* GetCurrentThread() */) {
        int actual = apply_linux_thread_nice(0, nice_val);
        if (prio > 0) {
            dmc_hle_log("THREAD", "SetThreadPriority(self, prio=%d -> req_nice=%d, actual_nice=%d)",
                        prio, nice_val, actual);
        }
    } else {
        k32_handle_t *s = lookup_handle_slot(h);
        if (s && s->kind == HND_THREAD) {
            int otid = 0;
            pthread_mutex_lock(&g_k32_sync_mu);
            s->thread_priority = prio;
            s->thread_prio_set = 1;
            otid = s->os_tid;
            pthread_mutex_unlock(&g_k32_sync_mu);
            int actual = (otid > 0) ? apply_linux_thread_nice(otid, nice_val) : nice_val;
            if (prio > 0) {
                dmc_hle_log("THREAD", "SetThreadPriority(h=0x%X, os_tid=%d, prio=%d -> req_nice=%d, actual_nice=%d)",
                            h, otid, prio, nice_val, actual);
            }
        }
    }
#elif defined(DMC_USE_POSIX_SYNC)
    if (h != 0xFFFFFFFEu) {
        k32_handle_t *s = lookup_handle_slot(h);
        if (s && s->kind == HND_THREAD) {
            pthread_mutex_lock(&g_k32_sync_mu);
            s->thread_priority = prio;
            s->thread_prio_set = 1;
            pthread_mutex_unlock(&g_k32_sync_mu);
        }
    }
#else
    (void)h; (void)prio;
#endif
    hle_ret_stdcall(c, 2, 1u);
}
static void k32_GetThreadPriority(CPU *c) {
    uint32_t h = hle_arg(c, 1);
    int32_t prio = 0;
#ifdef DMC_USE_POSIX_SYNC
    if (h != 0xFFFFFFFEu) {
        k32_handle_t *s = lookup_handle_slot(h);
        if (s && s->kind == HND_THREAD) prio = s->thread_priority;
    }
#else
    (void)h;
#endif
    hle_ret_stdcall(c, 1, (uint32_t)prio);
}
static void k32_CloseHandle(CPU *c) { release_handle_slot(hle_arg(c, 1)); hle_ret_stdcall(c, 1, 1u); }
static void k32_DuplicateHandle(CPU *c) {
    uint32_t src = hle_arg(c, 2), dst_p = hle_arg(c, 4);
    if (dst_p) wr32(dst_p, src);
    hle_ret_stdcall(c, 7, 1u);
}

/* =========================================================================
 * Dynamic Linking: LoadLibrary / GetModuleHandle / GetProcAddress
 * ========================================================================= */
#define SYNTH_MOD_KERNEL32   0x76000000u
#define SYNTH_MOD_USER32     0x76010000u
#define SYNTH_MOD_GDI32      0x76020000u
#define SYNTH_MOD_D3D9       0x76030000u
#define SYNTH_MOD_OLE32      0x76040000u
#define SYNTH_MOD_STEAM      0x76050000u
#define SYNTH_MOD_XINPUT     0x76060000u
#define SYNTH_MOD_MSVCR100   0x76070000u
#define SYNTH_MOD_ADVAPI32   0x76080000u
#define SYNTH_MOD_NTDLL      0x76090000u

static uint32_t resolve_module_handle_by_name(const char *name) {
    if (!name || !*name) return DMC_VA_EXE_BASE;
    /* Strip directory prefix */
    const char *base = strrchr(name, '\\');
    const char *fsl  = strrchr(name, '/');
    if (fsl && (!base || fsl > base)) base = fsl;
    base = base ? (base + 1) : name;

    /* Out-of-scope DLLs MUST return NULL (AGENTS.md 1 & 3.5) */
    if (dmc_stricmp(base, "d3d11.dll") == 0 || dmc_stricmp(base, "d3d11") == 0 ||
        dmc_stricmp(base, "dxgi.dll") == 0  || dmc_stricmp(base, "dxgi") == 0 ||
        dmc_stricmp(base, "PhysXDevice.dll") == 0 ||
        dmc_stricmp(base, "cudart32_30_9.dll") == 0 ||
        dmc_stricmp(base, "nvcuda.dll") == 0 ||
        dmc_stricmp(base, "atimgpud.dll") == 0 ||
        dmc_stricmp(base, "mscoree.dll") == 0 ||
        dmc_stricmp(base, "nvapi.dll") == 0) {
        return 0u;
    }

    /* Check our loaded lifted PE32 modules first! */
    const dmc_guest_arena_t *arena = dmc_hle_env()->arena;
    if (arena) {
        for (int i = 0; i < (int)DMC_MOD_COUNT; ++i) {
            if (!arena->modules[i].loaded) continue;
            if (dmc_stricmp(arena->modules[i].name, base) == 0) {
                return arena->modules[i].load_base;
            }
        }
        /* Handle NTPhysX _s -> _r fallback if asked */
        if (dmc_stricmp(base, "NTPhysX_Core_x86_s.dll") == 0 && arena->modules[DMC_MOD_PHYSX_CORE_R].loaded)
            return DMC_VA_PHYSX_CORE_BASE;
        if (dmc_stricmp(base, "NTPhysX_Cooking_x86_s.dll") == 0 && arena->modules[DMC_MOD_PHYSX_COOKING_R].loaded)
            return DMC_VA_PHYSX_COOKING_BASE;
    }

    if (dmc_strnicmp(base, "kernel32", 8) == 0) return SYNTH_MOD_KERNEL32;
    if (dmc_strnicmp(base, "user32",   6) == 0) return SYNTH_MOD_USER32;
    if (dmc_strnicmp(base, "gdi32",    5) == 0) return SYNTH_MOD_GDI32;
    if (dmc_strnicmp(base, "d3d9",     4) == 0) return SYNTH_MOD_D3D9;
    if (dmc_strnicmp(base, "ole32",    5) == 0) return SYNTH_MOD_OLE32;
    if (dmc_strnicmp(base, "steam_api",9) == 0) return SYNTH_MOD_STEAM;
    if (dmc_strnicmp(base, "xinput",   6) == 0) return SYNTH_MOD_XINPUT;
    if (dmc_strnicmp(base, "msvcr100", 8) == 0) return SYNTH_MOD_MSVCR100;
    if (dmc_strnicmp(base, "advapi32", 8) == 0) return SYNTH_MOD_ADVAPI32;
    if (dmc_strnicmp(base, "ntdll",    5) == 0) return SYNTH_MOD_NTDLL;

    dmc_hle_log("LOADER", "LoadLibrary/GetModuleHandle('%s') -> NULL", name);
    return 0u;
}

static const char *synth_handle_to_dll(uint32_t hmod) {
    switch (hmod) {
        case SYNTH_MOD_KERNEL32: return "kernel32.dll";
        case SYNTH_MOD_USER32:   return "user32.dll";
        case SYNTH_MOD_GDI32:    return "gdi32.dll";
        case SYNTH_MOD_D3D9:     return "d3d9.dll";
        case SYNTH_MOD_OLE32:    return "ole32.dll";
        case SYNTH_MOD_STEAM:    return "steam_api.dll";
        case SYNTH_MOD_XINPUT:   return "xinput1_3.dll";
        case SYNTH_MOD_MSVCR100: return "msvcr100.dll";
        case SYNTH_MOD_ADVAPI32: return "advapi32.dll";
        case SYNTH_MOD_NTDLL:    return "kernel32.dll";
        default: return NULL;
    }
}

void dmc_ensure_dll_attached(CPU *c, uint32_t mod_base) {
    const dmc_guest_arena_t *arena = dmc_hle_env()->arena;
    if (!arena || !c || mod_base == 0u || mod_base == DMC_VA_EXE_BASE) return;
    for (int i = 1; i < (int)DMC_MOD_COUNT; ++i) {
        const dmc_loaded_module_t *mod = &arena->modules[i];
        if (!mod->loaded || mod->load_base != mod_base) continue;
        if (__atomic_exchange_n(&g_dll_attached[i], 1u, __ATOMIC_SEQ_CST) != 0u) return;
        if (mod->entry_rva == 0u) return;
        uint32_t ep_va = mod->load_base + mod->entry_rva;
        if (!dmc_lookup_lifted(ep_va)) return;

        /* Save caller registers so nested DllMain(DLL_PROCESS_ATTACH) is transparent */
        uint32_t s_eax = c->eax, s_ecx = c->ecx, s_edx = c->edx;
        uint32_t s_ebx = c->ebx, s_esi = c->esi, s_edi = c->edi, s_ebp = c->ebp;
        uint32_t s_esp = c->esp;

        push32(c, 0u);             /* lpvReserved = NULL */
        push32(c, 1u);             /* fdwReason = DLL_PROCESS_ATTACH */
        push32(c, mod->load_base); /* hinstDLL */
        push32(c, DMC_EH_FUNCLET_RET_VA);
        dispatch(c, ep_va);
        uint32_t ok = c->eax;

        c->esp = s_esp;
        c->eax = s_eax; c->ecx = s_ecx; c->edx = s_edx;
        c->ebx = s_ebx; c->esi = s_esi; c->edi = s_edi; c->ebp = s_ebp;
        dmc_hle_log("LOADER", "DllMain('%s', 0x%08X, ATTACH) -> %u", mod->name, mod->load_base, ok);
        return;
    }
}

static void k32_LoadLibraryW(CPU *c) {
    char n[512]; dmc_guest_wstr_to_utf8(hle_arg(c, 1), n, sizeof(n));
    uint32_t h = resolve_module_handle_by_name(n);
    if (h) dmc_ensure_dll_attached(c, h);
    hle_ret_stdcall(c, 1, h);
}
static void k32_LoadLibraryA(CPU *c) {
    uint32_t p = hle_arg(c, 1);
    uint32_t h = resolve_module_handle_by_name(p ? (const char *)guest_ptr(p) : "");
    if (h) dmc_ensure_dll_attached(c, h);
    hle_ret_stdcall(c, 1, h);
}
static void k32_LoadLibraryExW(CPU *c) {
    char n[512]; dmc_guest_wstr_to_utf8(hle_arg(c, 1), n, sizeof(n));
    uint32_t h = resolve_module_handle_by_name(n);
    if (h) dmc_ensure_dll_attached(c, h);
    hle_ret_stdcall(c, 3, h);
}
static void k32_LoadLibraryExA(CPU *c) {
    uint32_t p = hle_arg(c, 1);
    uint32_t h = resolve_module_handle_by_name(p ? (const char *)guest_ptr(p) : "");
    if (h) dmc_ensure_dll_attached(c, h);
    hle_ret_stdcall(c, 3, h);
}
static void k32_GetModuleHandleW(CPU *c) {
    uint32_t p = hle_arg(c, 1);
    if (!p) { hle_ret_stdcall(c, 1, DMC_VA_EXE_BASE); return; }
    char n[512]; dmc_guest_wstr_to_utf8(p, n, sizeof(n));
    hle_ret_stdcall(c, 1, resolve_module_handle_by_name(n));
}
static void k32_GetModuleHandleA(CPU *c) {
    uint32_t p = hle_arg(c, 1);
    if (!p) { hle_ret_stdcall(c, 1, DMC_VA_EXE_BASE); return; }
    hle_ret_stdcall(c, 1, resolve_module_handle_by_name((const char *)guest_ptr(p)));
}
static void k32_InitializeSListHead(CPU *c) {
    uint32_t h = hle_arg(c, 1);
    if (h) wr64(h, 0ULL);
    hle_ret_stdcall(c, 1, 0u);
}
static void k32_InterlockedPushEntrySList(CPU *c) {
    uint32_t h = hle_arg(c, 1), entry = hle_arg(c, 2);
    uint32_t old = 0u;
    if (h && entry) {
        k32_tables_init();
        k32_lock(&g_k32_slist_lock);
        old = rd32(h);
        wr32(entry, old);
        wr32(h, entry);
        wr16(h + 4u, (uint16_t)(rd16(h + 4u) + 1u));
        k32_unlock(&g_k32_slist_lock);
    }
    hle_ret_stdcall(c, 2, old);
}
static void k32_InterlockedPopEntrySList(CPU *c) {
    uint32_t h = hle_arg(c, 1), first = 0u;
    if (h) {
        k32_tables_init();
        k32_lock(&g_k32_slist_lock);
        first = rd32(h);
        if (first) {
            wr32(h, rd32(first));
            uint16_t d = rd16(h + 4u);
            if (d > 0u) wr16(h + 4u, (uint16_t)(d - 1u));
        }
        k32_unlock(&g_k32_slist_lock);
    }
    hle_ret_stdcall(c, 1, first);
}
static void k32_InterlockedFlushSList(CPU *c) {
    uint32_t h = hle_arg(c, 1), first = 0u;
    if (h) {
        k32_tables_init();
        k32_lock(&g_k32_slist_lock);
        first = rd32(h);
        wr32(h, 0u);
        wr16(h + 4u, 0u);
        k32_unlock(&g_k32_slist_lock);
    }
    hle_ret_stdcall(c, 1, first);
}
static void k32_CompareStringW(CPU *c) {
    uint32_t flags = hle_arg(c, 2), s1 = hle_arg(c, 3);
    int32_t c1 = (int32_t)hle_arg(c, 4);
    uint32_t s2 = hle_arg(c, 5);
    int32_t c2 = (int32_t)hle_arg(c, 6);
    if (!s1 || !s2) { hle_ret_stdcall(c, 6, 2u); return; }
    const uint16_t *p1 = (const uint16_t *)guest_ptr(s1);
    const uint16_t *p2 = (const uint16_t *)guest_ptr(s2);
    size_t n1 = (c1 < 0) ? dmc_utf16_len(p1) : (size_t)c1;
    size_t n2 = (c2 < 0) ? dmc_utf16_len(p2) : (size_t)c2;
    size_t mn = (n1 < n2) ? n1 : n2;
    int ci = (flags & 1u) != 0u;
    int cmp = 0;
    for (size_t i = 0; i < mn; ++i) {
        uint16_t a = p1[i], b = p2[i];
        if (ci) {
            if (a >= 'A' && a <= 'Z') a += 32;
            if (b >= 'A' && b <= 'Z') b += 32;
        }
        if (a != b) { cmp = (a < b) ? -1 : 1; break; }
    }
    if (cmp == 0 && n1 != n2) cmp = (n1 < n2) ? -1 : 1;
    hle_ret_stdcall(c, 6, (cmp < 0) ? 1u : (cmp > 0) ? 3u : 2u);
}
static void k32_GetUserDefaultLCID(CPU *c) { hle_ret_stdcall(c, 0, 0x0409u); }
static void k32_FatalAppExitA(CPU *c) {
    uint32_t msg = hle_arg(c, 2);
    dmc_hle_log("K32", "FatalAppExitA('%s')", msg ? (const char *)guest_ptr(msg) : "");
    hle_ret_stdcall(c, 2, 0u);
}
static void k32_GetDateTimeFmtA(CPU *c) {
    uint32_t dst = hle_arg(c, 5), cap = hle_arg(c, 6);
    if (dst && cap > 0u) {
        const char *s = "01/01/2013";
        size_t l = strlen(s) + 1u;
        if (l > cap) l = cap;
        memcpy(guest_ptr(dst), s, l);
        wr8(dst + l - 1u, 0u);
        hle_ret_stdcall(c, 6, (uint32_t)l);
        return;
    }
    hle_ret_stdcall(c, 6, 11u);
}
static void k32_GetProcAddress(CPU *c) {
    uint32_t hmod = hle_arg(c, 1), proc = hle_arg(c, 2);
    char name_buf[160];
    const char *ename = name_buf;
    if (proc < 0x10000u) {
        snprintf(name_buf, sizeof(name_buf), "#%u", proc);
    } else {
        ename = (const char *)guest_ptr(proc);
    }
    const char *sdll = synth_handle_to_dll(hmod);
    if (sdll) {
        hle_ret_stdcall(c, 2, dmc_hle_resolve_proc(sdll, ename));
        return;
    }
    /* Real loaded lifted guest module (EXE / NTPhysX / APEX / NTJobCode) */
    uint32_t eva = dmc_pe_get_export_va(hmod, ename);
    hle_ret_stdcall(c, 2, eva);
}
static void k32_FreeLibrary(CPU *c) { hle_ret_stdcall(c, 1, 1u); }

/* =========================================================================
 * System, Time, Memory, TLS, Strings, Process, EH
 * ========================================================================= */
static void k32_VirtualAlloc(CPU *c) {
    hle_ret_stdcall(c, 4, guest_virtual_alloc(hle_arg(c, 1), hle_arg(c, 2), hle_arg(c, 3), hle_arg(c, 4)));
}
static void k32_VirtualFree(CPU *c) {
    hle_ret_stdcall(c, 3, (uint32_t)guest_virtual_free(hle_arg(c, 1), hle_arg(c, 2), hle_arg(c, 3)));
}
static void k32_GetProcessHeap(CPU *c)  { hle_ret_stdcall(c, 0, DMC_VA_HEAP_BASE); }
static void k32_HeapCreate(CPU *c)      { hle_ret_stdcall(c, 3, DMC_VA_HEAP_BASE); }
static void k32_HeapDestroy(CPU *c)     { hle_ret_stdcall(c, 1, 1u); }
static void k32_HeapSetInformation(CPU *c) { hle_ret_stdcall(c, 4, 1u); }
static void k32_HeapAlloc(CPU *c) {
    uint32_t fl = hle_arg(c, 2), sz = hle_arg(c, 3);
    hle_ret_stdcall(c, 3, (fl & 8u) ? guest_calloc(1u, sz) : guest_malloc(sz));
}
static void k32_HeapReAlloc(CPU *c)     { hle_ret_stdcall(c, 4, guest_realloc(hle_arg(c, 3), hle_arg(c, 4))); }
static void k32_HeapFree(CPU *c)        { guest_free(hle_arg(c, 3)); hle_ret_stdcall(c, 3, 1u); }
static void k32_HeapSize(CPU *c)        { hle_ret_stdcall(c, 3, guest_msize(hle_arg(c, 3))); }
static void k32_LocalAlloc(CPU *c)      { uint32_t fl = hle_arg(c, 1), sz = hle_arg(c, 2); hle_ret_stdcall(c, 2, (fl & 0x40u) ? guest_calloc(1u, sz) : guest_malloc(sz)); }
static void k32_LocalFree(CPU *c)       { guest_free(hle_arg(c, 1)); hle_ret_stdcall(c, 1, 0u); }
static void k32_GlobalAlloc(CPU *c)     { k32_LocalAlloc(c); }
static void k32_GlobalLock(CPU *c)      { hle_ret_stdcall(c, 1, hle_arg(c, 1)); }
static void k32_GlobalUnlock(CPU *c)    { hle_ret_stdcall(c, 1, 1u); }
static void k32_GlobalSize(CPU *c)      { hle_ret_stdcall(c, 1, guest_msize(hle_arg(c, 1))); }

static inline uint32_t k32_tls_get_inline(const CPU *c, uint32_t idx) {
    if (__builtin_expect(!c->fs_base || idx >= DMC_TLS_MAX_SLOTS, 0)) return 0u;
    if (__builtin_expect(idx < DMC_TLS_PRIMARY_SLOTS, 1)) {
        return FS_RD32(c, DMC_TEB_OFF_TLS_SLOTS + idx * 4u);
    }
    uint32_t exp_va = FS_RD32(c, DMC_TEB_OFF_TLS_EXPANSION);
    return exp_va ? rd32(exp_va + (idx - DMC_TLS_PRIMARY_SLOTS) * 4u) : 0u;
}
static inline uint32_t k32_tls_set_inline(CPU *c, uint32_t idx, uint32_t val) {
    if (__builtin_expect(!c->fs_base || idx >= DMC_TLS_MAX_SLOTS, 0)) return 0u;
    if (__builtin_expect(idx < DMC_TLS_PRIMARY_SLOTS, 1)) {
        FS_WR32(c, DMC_TEB_OFF_TLS_SLOTS + idx * 4u, val);
        return 1u;
    }
    uint32_t exp_va = FS_RD32(c, DMC_TEB_OFF_TLS_EXPANSION);
    if (!exp_va) return 0u;
    wr32(exp_va + (idx - DMC_TLS_PRIMARY_SLOTS) * 4u, val);
    return 1u;
}
static void k32_TlsAlloc(CPU *c)        { hle_ret_stdcall(c, 0, dmc_tls_alloc()); }
static void k32_TlsFree(CPU *c)         { hle_ret_stdcall(c, 1, (uint32_t)dmc_tls_free(hle_arg(c, 1))); }
static void k32_TlsGetValue(CPU *c)     { hle_ret_stdcall(c, 1, k32_tls_get_inline(c, hle_arg(c, 1))); }
static void k32_TlsSetValue(CPU *c)     { hle_ret_stdcall(c, 2, k32_tls_set_inline(c, hle_arg(c, 1), hle_arg(c, 2))); }
static void k32_FlsAlloc(CPU *c)        { (void)hle_arg(c, 1); hle_ret_stdcall(c, 1, dmc_tls_alloc()); }
static void k32_FlsFree(CPU *c)         { hle_ret_stdcall(c, 1, (uint32_t)dmc_tls_free(hle_arg(c, 1))); }
static void k32_FlsGetValue(CPU *c)     { hle_ret_stdcall(c, 1, k32_tls_get_inline(c, hle_arg(c, 1))); }
static void k32_FlsSetValue(CPU *c)     { hle_ret_stdcall(c, 2, k32_tls_set_inline(c, hle_arg(c, 1), hle_arg(c, 2))); }
static void k32_GetLastError(CPU *c)    { hle_ret_stdcall(c, 0, c->fs_base ? FS_RD32(c, DMC_TEB_OFF_LAST_ERROR) : 0u); }
static void k32_SetLastError(CPU *c)    { if (c->fs_base) FS_WR32(c, DMC_TEB_OFF_LAST_ERROR, hle_arg(c, 1)); hle_ret_stdcall(c, 1, 0u); }
static void k32_GetCurrentThreadId(CPU *c)  { hle_ret_stdcall(c, 0, FS_RD32(c, DMC_TEB_OFF_TID)); }
static void k32_GetCurrentProcessId(CPU *c) { hle_ret_stdcall(c, 0, FS_RD32(c, DMC_TEB_OFF_PID)); }
static void k32_GetProcessId(CPU *c)        { hle_ret_stdcall(c, 1, FS_RD32(c, DMC_TEB_OFF_PID)); }
static void k32_GetCurrentProcess(CPU *c)   { hle_ret_stdcall(c, 0, 0xFFFFFFFFu); }
static void k32_GetCurrentThread(CPU *c)    { hle_ret_stdcall(c, 0, 0xFFFFFFFEu); }
static void k32_InterlockedInc(CPU *c)      { hle_ret_stdcall(c, 1, atomic_xadd32(hle_arg(c, 1), 1u) + 1u); }
static void k32_InterlockedDec(CPU *c)      { hle_ret_stdcall(c, 1, atomic_xsub32(hle_arg(c, 1), 1u) - 1u); }
static void k32_InterlockedXchg(CPU *c)     { hle_ret_stdcall(c, 2, atomic_xchg32(hle_arg(c, 1), hle_arg(c, 2))); }
static void k32_InterlockedXadd(CPU *c)     { hle_ret_stdcall(c, 2, atomic_xadd32(hle_arg(c, 1), hle_arg(c, 2))); }
static void k32_InterlockedCmpXchg(CPU *c)  { hle_ret_stdcall(c, 3, atomic_cmpxchg32(hle_arg(c, 1), hle_arg(c, 3), hle_arg(c, 2))); }
static void k32_EncodePointer(CPU *c)       { hle_ret_stdcall(c, 1, hle_arg(c, 1) ^ 0xA5A55A5Au); }

#if !defined(_WIN32) && defined(__aarch64__)
static __attribute__((noinline)) void k32_QPC_slow(CPU *c) {
    uint32_t out = hle_arg(c, 1);
    dmc_engine_pause_safepoint();
    uint64_t v = dmc_guest_qpc_ticks();
    if (out) wr64(out, v);
    hle_ret_stdcall(c, 1, 1u);
}
static __attribute__((noinline)) void k32_QPF_slow(CPU *c) {
    uint32_t out = hle_arg(c, 1);
    uint64_t f = dmc_guest_qpc_freq();
    if (out) wr64(out, f);
    hle_ret_stdcall(c, 1, 1u);
}
static __attribute__((noinline)) void k32_GetTickCount_slow(CPU *c) {
    hle_ret_stdcall(c, 0, dmc_guest_tick_ms());
}
#endif

static void k32_QPC(CPU *c) {
#if !defined(_WIN32) && defined(__aarch64__)
    uint32_t s1 = __atomic_load_n(&g_dmc_pause_state.seq, __ATOMIC_ACQUIRE);
    uint64_t freq = __atomic_load_n(&g_dmc_pause_state.qpc_freq, __ATOMIC_ACQUIRE);
    int paused = __atomic_load_n(&g_dmc_pause_state.paused, __ATOMIC_RELAXED);
    if (__builtin_expect(freq > 1ULL && paused == 0 && (s1 & 1u) == 0u, 1)) {
        uint64_t accum = __atomic_load_n(&g_dmc_pause_state.accum_ticks, __ATOMIC_RELAXED);
        uint64_t raw = k32_arm64_cntvct();
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (__builtin_expect(__atomic_load_n(&g_dmc_pause_state.seq, __ATOMIC_ACQUIRE) == s1, 1)) {
            uint32_t out = hle_arg(c, 1);
            uint64_t v = (raw >= accum) ? (raw - accum) : 0ULL;
            if (out) wr64(out, v);
            hle_ret_stdcall(c, 1, 1u);
            return;
        }
    }
    k32_QPC_slow(c);
#else
    uint32_t out = hle_arg(c, 1);
    dmc_engine_pause_safepoint();
    uint64_t v = dmc_guest_qpc_ticks();
    if (out) wr64(out, v);
    hle_ret_stdcall(c, 1, 1u);
#endif
}
static void k32_QPF(CPU *c) {
#if !defined(_WIN32) && defined(__aarch64__)
    uint64_t f = __atomic_load_n(&g_dmc_pause_state.qpc_freq, __ATOMIC_ACQUIRE);
    if (__builtin_expect(f > 1ULL, 1)) {
        uint32_t out = hle_arg(c, 1);
        if (out) wr64(out, f);
        hle_ret_stdcall(c, 1, 1u);
        return;
    }
    k32_QPF_slow(c);
#else
    uint32_t out = hle_arg(c, 1);
    uint64_t v = dmc_guest_qpc_freq();
    if (out) wr64(out, v);
    hle_ret_stdcall(c, 1, 1u);
#endif
}
static void k32_GetTickCount(CPU *c) {
#if !defined(_WIN32) && defined(__aarch64__)
    uint32_t s1 = __atomic_load_n(&g_dmc_pause_state.seq, __ATOMIC_ACQUIRE);
    uint64_t freq = __atomic_load_n(&g_dmc_pause_state.qpc_freq, __ATOMIC_ACQUIRE);
    int paused = __atomic_load_n(&g_dmc_pause_state.paused, __ATOMIC_RELAXED);
    if (__builtin_expect(freq > 1ULL && paused == 0 && (s1 & 1u) == 0u, 1)) {
        uint64_t accum = __atomic_load_n(&g_dmc_pause_state.accum_ticks, __ATOMIC_RELAXED);
        uint64_t raw = k32_arm64_cntvct();
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (__builtin_expect(__atomic_load_n(&g_dmc_pause_state.seq, __ATOMIC_ACQUIRE) == s1, 1)) {
            uint64_t ticks = (raw >= accum) ? (raw - accum) : 0ULL;
            uint32_t ms = (uint32_t)(((__uint128_t)ticks * g_dmc_pause_state.ms_mult) >> 40);
            hle_ret_stdcall(c, 0, ms);
            return;
        }
    }
    k32_GetTickCount_slow(c);
#else
    hle_ret_stdcall(c, 0, dmc_guest_tick_ms());
#endif
}
static void k32_GetSystemTimeAsFileTime(CPU *c) {
    uint32_t out = hle_arg(c, 1);
    uint64_t ft = ((uint64_t)time(NULL) + 11644473600ULL) * 10000000ULL;
    if (out) wr64(out, ft);
    hle_ret_stdcall(c, 1, 0u);
}
static void write_systime(uint32_t va, const struct tm *t) {
    if (!va || !t) return;
    wr16(va +  0u, (uint16_t)(t->tm_year + 1900));
    wr16(va +  2u, (uint16_t)(t->tm_mon + 1));
    wr16(va +  4u, (uint16_t)t->tm_wday);
    wr16(va +  6u, (uint16_t)t->tm_mday);
    wr16(va +  8u, (uint16_t)t->tm_hour);
    wr16(va + 10u, (uint16_t)t->tm_min);
    wr16(va + 12u, (uint16_t)t->tm_sec);
    wr16(va + 14u, 0u);
}
static void k32_GetSystemTime(CPU *c) {
    time_t now = time(NULL); write_systime(hle_arg(c, 1), gmtime(&now)); hle_ret_stdcall(c, 1, 0u);
}
static void k32_GetLocalTime(CPU *c) {
    time_t now = time(NULL); write_systime(hle_arg(c, 1), localtime(&now)); hle_ret_stdcall(c, 1, 0u);
}
static void k32_SystemTimeToFileTime(CPU *c) {
    uint32_t out = hle_arg(c, 2);
    if (out) wr64(out, ((uint64_t)time(NULL) + 11644473600ULL) * 10000000ULL);
    hle_ret_stdcall(c, 2, 1u);
}
static void k32_GetTimeZoneInformation(CPU *c) {
    uint32_t out = hle_arg(c, 1);
    if (out) memset(guest_ptr(out), 0, 172u);
    hle_ret_stdcall(c, 1, 0u);
}
static void k32_Sleep(CPU *c) {
    uint32_t ms = hle_arg(c, 1);
    dmc_engine_pause_safepoint();
#ifdef _WIN32
    Sleep(ms > 50u ? 50u : ms);
#else
    if (ms == 0u) k32_yield_adaptive(); else usleep((ms > 50u ? 50u : ms) * 1000u);
#endif
    dmc_engine_pause_safepoint();
    hle_ret_stdcall(c, 1, 0u);
}
static void k32_SleepEx(CPU *c) {
    uint32_t ms = hle_arg(c, 1);
    dmc_engine_pause_safepoint();
#ifdef _WIN32
    Sleep(ms > 50u ? 50u : ms);
#else
    if (ms == 0u) k32_yield_adaptive(); else usleep((ms > 50u ? 50u : ms) * 1000u);
#endif
    dmc_engine_pause_safepoint();
    hle_ret_stdcall(c, 2, 0u);
}

static void k32_GetCommandLineW(CPU *c) { hle_ret_stdcall(c, 0, dmc_hle_env()->va_cmdline_w); }
static void k32_GetCommandLineA(CPU *c) { hle_ret_stdcall(c, 0, dmc_hle_env()->va_cmdline_a); }
static void k32_GetStartupInfoW(CPU *c) {
    uint32_t p = hle_arg(c, 1);
    if (p) { memset(guest_ptr(p), 0, 68u); wr32(p, 68u); }
    hle_ret_stdcall(c, 1, 0u);
}
static void k32_GetModuleFileNameW(CPU *c) {
    uint32_t dst = hle_arg(c, 2), cap = hle_arg(c, 3);
    const char *p = "D:\\DmC\\Binaries\\Win32\\DMC-DevilMayCry.exe";
    size_t n = dmc_utf8_to_guest_wstr(p, dst, cap);
    hle_ret_stdcall(c, 3, (uint32_t)n);
}
static void k32_GetModuleFileNameA(CPU *c) {
    uint32_t dst = hle_arg(c, 2), cap = hle_arg(c, 3);
    const char *p = "D:\\DmC\\Binaries\\Win32\\DMC-DevilMayCry.exe";
    uint32_t n = (uint32_t)strlen(p);
    if (dst && cap > 0u) {
        uint32_t cp = (n < cap - 1u) ? n : (cap - 1u);
        memcpy(guest_ptr(dst), p, cp); wr8(dst + cp, 0u);
    }
    hle_ret_stdcall(c, 3, n);
}
static void k32_GetCurrentDirectoryA(CPU *c) {
    uint32_t cap = hle_arg(c, 1), dst = hle_arg(c, 2);
    char cwd[512]; dmc_vfs_get_cwd(cwd, sizeof(cwd));
    if (dst && cap > 0u) { strncpy((char *)guest_ptr(dst), cwd, cap - 1u); wr8(dst + cap - 1u, 0u); }
    hle_ret_stdcall(c, 2, (uint32_t)strlen(cwd));
}
static void k32_SetCurrentDirectoryW(CPU *c) {
    char p[512]; dmc_guest_wstr_to_utf8(hle_arg(c, 1), p, sizeof(p));
    dmc_vfs_set_cwd(p);
    hle_ret_stdcall(c, 1, 1u);
}
static void k32_SetCurrentDirectoryA(CPU *c) {
    uint32_t p = hle_arg(c, 1);
    if (p) dmc_vfs_set_cwd((const char *)guest_ptr(p));
    hle_ret_stdcall(c, 1, 1u);
}
static void k32_GetFullPathNameW(CPU *c) {
    char in[1024], rel[1024], out[1024];
    dmc_guest_wstr_to_utf8(hle_arg(c, 1), in, sizeof(in));
    int ud = 0; normalize_win_path(in, rel, sizeof(rel), &ud);
    for (char *p = rel; *p; ++p) if (*p == '/') *p = '\\';
    snprintf(out, sizeof(out), "%s\\%s", ud ? "D:\\DmCUserData" : "D:\\DmC", rel);
    uint32_t cap = hle_arg(c, 2), dst = hle_arg(c, 3), pfile = hle_arg(c, 4);
    size_t n = (dst && cap > 0u) ? dmc_utf8_to_guest_wstr(out, dst, cap) : strlen(out);
    if (pfile) {
        const char *sl = strrchr(out, '\\');
        wr32(pfile, (dst && sl) ? (dst + (uint32_t)((sl - out + 1) * 2)) : 0u);
    }
    hle_ret_stdcall(c, 4, (uint32_t)n);
}
static void k32_GetFullPathNameA(CPU *c) {
    uint32_t inp = hle_arg(c, 1), cap = hle_arg(c, 2), dst = hle_arg(c, 3), pfile = hle_arg(c, 4);
    char rel[1024], out[1024];
    int ud = 0; normalize_win_path(inp ? (const char *)guest_ptr(inp) : "", rel, sizeof(rel), &ud);
    for (char *p = rel; *p; ++p) if (*p == '/') *p = '\\';
    snprintf(out, sizeof(out), "%s\\%s", ud ? "D:\\DmCUserData" : "D:\\DmC", rel);
    uint32_t n = (uint32_t)strlen(out);
    if (dst && cap > 0u) {
        uint32_t cp = (n < cap - 1u) ? n : (cap - 1u);
        memcpy(guest_ptr(dst), out, cp); wr8(dst + cp, 0u);
    }
    if (pfile) {
        const char *sl = strrchr(out, '\\');
        wr32(pfile, (dst && sl) ? (dst + (uint32_t)(sl - out + 1)) : 0u);
    }
    hle_ret_stdcall(c, 4, n);
}
static void k32_GetTempPathW(CPU *c) {
    uint32_t cap = hle_arg(c, 1), dst = hle_arg(c, 2);
    size_t n = dmc_utf8_to_guest_wstr("D:\\DmCUserData\\Temp\\", dst, cap);
    hle_ret_stdcall(c, 2, (uint32_t)n);
}
static void k32_GetTempPathA(CPU *c) {
    uint32_t cap = hle_arg(c, 1), dst = hle_arg(c, 2);
    const char *t = "D:\\DmCUserData\\Temp\\";
    if (dst && cap > 0u) { strncpy((char *)guest_ptr(dst), t, cap - 1u); wr8(dst + cap - 1u, 0u); }
    hle_ret_stdcall(c, 2, (uint32_t)strlen(t));
}
static void k32_GetTempFileNameW(CPU *c) {
    static uint32_t seq = 1u;
    uint32_t dst = hle_arg(c, 4);
    char buf[256]; snprintf(buf, sizeof(buf), "D:\\DmCUserData\\Temp\\dmc%u.tmp", seq++);
    dmc_utf8_to_guest_wstr(buf, dst, 260u);
    hle_ret_stdcall(c, 4, seq);
}
static void k32_GetTempFileNameA(CPU *c) {
    static uint32_t seq = 1u;
    uint32_t dst = hle_arg(c, 4);
    if (dst) snprintf((char *)guest_ptr(dst), 260u, "D:\\DmCUserData\\Temp\\dmc%u.tmp", seq++);
    hle_ret_stdcall(c, 4, seq);
}
static void k32_GetSystemInfo(CPU *c) {
    uint32_t p = hle_arg(c, 1);
    if (p) {
        memset(guest_ptr(p), 0, 36u);
        wr32(p +  4u, 4096u);        /* dwPageSize */
        wr32(p +  8u, 0x00010000u);  /* lpMinimumApplicationAddress */
        wr32(p + 12u, 0xBFFEFFFFu);  /* lpMaximumApplicationAddress */
        wr32(p + 16u, 0x0Fu);        /* dwActiveProcessorMask (4 cores) */
        wr32(p + 20u, 4u);           /* dwNumberOfProcessors = 4 */
        wr32(p + 24u, 586u);         /* dwProcessorType */
        wr32(p + 28u, 65536u);       /* dwAllocationGranularity */
        wr16(p + 32u, 6u);           /* wProcessorLevel */
    }
    hle_ret_stdcall(c, 1, 0u);
}
static void k32_GlobalMemoryStatusEx(CPU *c) {
    uint32_t p = hle_arg(c, 1);
    if (p) {
        wr32(p +  0u, 64u);
        wr32(p +  4u, 25u);                           /* dwMemoryLoad */
        wr64(p +  8u, 4ULL * 1024 * 1024 * 1024);     /* ullTotalPhys = 4 GB */
        wr64(p + 16u, 2560ULL * 1024 * 1024);         /* ullAvailPhys = 2.5 GB */
        wr64(p + 24u, 4ULL * 1024 * 1024 * 1024);     /* ullTotalPageFile */
        wr64(p + 32u, 2560ULL * 1024 * 1024);         /* ullAvailPageFile */
        wr64(p + 40u, 3ULL * 1024 * 1024 * 1024);     /* ullTotalVirtual = 3 GB */
        wr64(p + 48u, 2560ULL * 1024 * 1024);         /* ullAvailVirtual = 2.5 GB */
        wr64(p + 56u, 0ULL);
    }
    hle_ret_stdcall(c, 1, 1u);
}
static void k32_GetVersionExW(CPU *c) {
    uint32_t p = hle_arg(c, 1);
    if (p) {
        wr32(p +  4u, 6u);    /* Windows 7 (6.1.7601) */
        wr32(p +  8u, 1u);
        wr32(p + 12u, 7601u);
        wr32(p + 16u, 2u);    /* VER_PLATFORM_WIN32_NT */
        wr16(p + 20u, 0u);
    }
    hle_ret_stdcall(c, 1, 1u);
}
static void k32_VerifyVersionInfoW(CPU *c) { hle_ret_stdcall(c, 3, 1u); }
static void k32_VerSetConditionMask(CPU *c) {
    /* (ULONGLONG ConditionMask, DWORD TypeMask, BYTE Condition) = 16 bytes! */
    uint64_t m = hle_arg64(c, 1);
    c->eax = (uint32_t)m; c->edx = (uint32_t)(m >> 32); c->esp += 4u + 16u;
}
static void k32_IsProcessorFeaturePresent(CPU *c) {
    uint32_t f = hle_arg(c, 1);
    /* Report MMX(3), SSE(6), SSE2(10), RDTSC(8), CMPXCHG(4) ONLY — matches do_cpuid! */
    uint32_t yes = (f == 3u || f == 4u || f == 6u || f == 8u || f == 10u) ? 1u : 0u;
    hle_ret_stdcall(c, 1, yes);
}
static void k32_GetProcessAffinityMask(CPU *c) {
    uint32_t pm = hle_arg(c, 2), sm = hle_arg(c, 3);
    if (pm) wr32(pm, 0x0Fu);
    if (sm) wr32(sm, 0x0Fu);
    hle_ret_stdcall(c, 3, 1u);
}
static void k32_GetComputerNameW(CPU *c) {
    uint32_t dst = hle_arg(c, 1), p_sz = hle_arg(c, 2);
    size_t n = dmc_utf8_to_guest_wstr("ANDROID-ARM64", dst, p_sz ? rd32(p_sz) : 64u);
    if (p_sz) wr32(p_sz, (uint32_t)n);
    hle_ret_stdcall(c, 2, 1u);
}
static void k32_GetComputerNameA(CPU *c) {
    uint32_t dst = hle_arg(c, 1), p_sz = hle_arg(c, 2);
    const char *nm = "ANDROID-ARM64";
    if (dst) strcpy((char *)guest_ptr(dst), nm);
    if (p_sz) wr32(p_sz, (uint32_t)strlen(nm));
    hle_ret_stdcall(c, 2, 1u);
}
static void k32_GetEnvironmentVariableW(CPU *c) {
    dmc_teb_set_last_error(c, 203u); /* ERROR_ENVVAR_NOT_FOUND */
    hle_ret_stdcall(c, 3, 0u);
}
static void k32_GetLocaleInfoW(CPU *c) {
    uint32_t dst = hle_arg(c, 3), cap = hle_arg(c, 4);
    size_t n = dmc_utf8_to_guest_wstr("ENU", dst, cap) + 1u;
    hle_ret_stdcall(c, 4, (uint32_t)n);
}
static void k32_WideCharToMultiByte(CPU *c) {
    /* (cp, flags, lpW, cchW, lpMB, cbMB, def, usedDef) -> 8 args */
    uint32_t src = hle_arg(c, 3); int cchw = (int)hle_arg(c, 4);
    uint32_t dst = hle_arg(c, 5); int cbmb = (int)hle_arg(c, 6);
    if (!src) { hle_ret_stdcall(c, 8, 0u); return; }
    const uint16_t *w = (const uint16_t *)guest_ptr(src);
    int include_nul = (cchw < 0);
    int slen = include_nul ? (int)dmc_utf16_len(w) : cchw;
    if (slen < 0) slen = 0;
    size_t cap = (size_t)slen * 4u + 16u;
    char stack_tmp[4096];
    char *tmp = (cap <= sizeof(stack_tmp)) ? stack_tmp : (char *)malloc(cap);
    if (!tmp) { hle_ret_stdcall(c, 8, 0u); return; }
    size_t u8n = dmc_utf16_to_utf8(w, slen, tmp, cap);
    size_t total = u8n + (include_nul ? 1u : 0u);
    if (cbmb == 0 || !dst) {
        if (tmp != stack_tmp) free(tmp);
        hle_ret_stdcall(c, 8, (uint32_t)total);
        return;
    }
    size_t cp = total < (size_t)cbmb ? total : (size_t)cbmb;
    memcpy(guest_ptr(dst), tmp, cp);
    if (tmp != stack_tmp) free(tmp);
    hle_ret_stdcall(c, 8, (uint32_t)cp);
}
static void k32_MultiByteToWideChar(CPU *c) {
    /* (cp, flags, lpMB, cbMB, lpW, cchW) -> 6 args */
    uint32_t src = hle_arg(c, 3); int cbmb = (int)hle_arg(c, 4);
    uint32_t dst = hle_arg(c, 5); int cchw = (int)hle_arg(c, 6);
    if (!src) { hle_ret_stdcall(c, 6, 0u); return; }
    const char *s = (const char *)guest_ptr(src);
    int include_nul = (cbmb < 0);
    int slen = include_nul ? (int)strlen(s) : cbmb;
    if (slen < 0) slen = 0;
    size_t wcap = (size_t)slen + 16u;
    uint16_t stack_tmp[4096];
    uint16_t *tmp = (wcap <= 4096u) ? stack_tmp : (uint16_t *)malloc(wcap * sizeof(uint16_t));
    if (!tmp) { hle_ret_stdcall(c, 6, 0u); return; }
    size_t wn = dmc_utf8_to_utf16(s, slen, tmp, wcap - 1u);
    size_t total = wn + (include_nul ? 1u : 0u);
    if (cchw == 0 || !dst) {
        if (tmp != stack_tmp) free(tmp);
        hle_ret_stdcall(c, 6, (uint32_t)total);
        return;
    }
    size_t cp = total < (size_t)cchw ? total : (size_t)cchw;
    memcpy(guest_ptr(dst), tmp, cp * 2u);
    if (tmp != stack_tmp) free(tmp);
    hle_ret_stdcall(c, 6, (uint32_t)cp);
}
static void k32_lstrlenA(CPU *c) {
    uint32_t s = hle_arg(c, 1);
    hle_ret_stdcall(c, 1, s ? (uint32_t)strlen((const char *)guest_ptr(s)) : 0u);
}
static void k32_lstrlenW(CPU *c) {
    uint32_t s = hle_arg(c, 1);
    hle_ret_stdcall(c, 1, s ? (uint32_t)dmc_utf16_len((const uint16_t *)guest_ptr(s)) : 0u);
}
static void k32_CompareStringA(CPU *c) {
    /* (locale, flags, s1, c1, s2, c2) -> 1 (<), 2 (==), 3 (>) */
    uint32_t flags = hle_arg(c, 2), s1 = hle_arg(c, 3), s2 = hle_arg(c, 5);
    int r = (flags & 1u) ? dmc_stricmp((const char *)guest_ptr(s1), (const char *)guest_ptr(s2))
                         : strcmp((const char *)guest_ptr(s1), (const char *)guest_ptr(s2));
    hle_ret_stdcall(c, 6, (r < 0) ? 1u : (r > 0) ? 3u : 2u);
}
static void k32_OutputDebugStringA(CPU *c) {
    uint32_t s = hle_arg(c, 1);
    if (s) {
        const char *str = (const char *)guest_ptr(s);
        if (str[0]) dmc_hle_log("UE3_DBG", "%s", str);
    }
    hle_ret_stdcall(c, 1, 0u);
}
static void k32_OutputDebugStringW(CPU *c) {
    char buf[512]; dmc_guest_wstr_to_utf8(hle_arg(c, 1), buf, sizeof(buf));
    /* Strip trailing CR/LF */
    size_t l = strlen(buf);
    while (l > 0 && (buf[l - 1] == '\n' || buf[l - 1] == '\r')) buf[--l] = '\0';
    if (l > 0) dmc_hle_log("UE3_LOG", "%s", buf);
    hle_ret_stdcall(c, 1, 0u);
}
static void k32_RaiseException(CPU *c) {
    uint32_t a1 = hle_arg(c, 1), a2 = hle_arg(c, 2), a3 = hle_arg(c, 3), a4 = hle_arg(c, 4);
    /* MS_VC_EXCEPTION (0x406D1388): Visual Studio SetThreadName debugger notification.
     * Always wrapped in empty __try/__except; log thread name and continue cleanly! */
    if (a1 == 0x406D1388u) {
        if (a3 >= 3u && a4 >= 0x10000u && a4 < DMC_ARENA_SIZE - 16u) {
            uint32_t name_va = rd32(a4 + 4u);
            uint32_t tid     = rd32(a4 + 8u);
            if (name_va >= 0x10000u && name_va < DMC_ARENA_SIZE - 64u) {
                dmc_hle_log("THREAD", "SetThreadName(tid=0x%X, name='%s')",
                            tid, (const char *)guest_ptr(name_va));
#ifndef _WIN32
                /* Mirror the guest name onto the host thread (15 printable chars max) so
                 * per-thread CPU telemetry, logcat and simpleperf can tell UE3 threads apart. */
                dmc_thread_ctx_t *self = dmc_thread_current();
                if (tid == 0xFFFFFFFFu || (self && self->tid == tid)) {
                    char tn[16];
                    size_t n = 0;
                    const uint8_t *src = (const uint8_t *)guest_ptr(name_va);
                    while (n < sizeof(tn) - 1u && src[n] >= 0x20u && src[n] < 0x7Fu) {
                        tn[n] = (char)src[n];
                        n++;
                    }
                    tn[n] = '\0';
                    if (n > 0) (void)pthread_setname_np(pthread_self(), tn);
                }
#endif
            }
        }
        hle_ret_stdcall(c, 4, 0u);
        return;
    }
    c->esp += 4u + 16u;
    dmc_eh_raise_exception(c, a1, a2, a3, a4);
}
static void k32_RtlUnwind(CPU *c) {
    uint32_t a1 = hle_arg(c, 1), a2 = hle_arg(c, 2), a3 = hle_arg(c, 3), a4 = hle_arg(c, 4);
    c->esp += 4u + 16u;
    dmc_eh_rtl_unwind(c, a1, a2, a3, a4);
}
static void k32_ExitProcess(CPU *c) {
    uint32_t code = hle_arg(c, 1);
    dmc_hle_log("KERNEL32", "Guest called ExitProcess(%u)", code);
    c->halt_reason = 11u;
    c->halt_va = code;
    dmc_thread_ctx_t *tctx = dmc_thread_current();
    if (tctx && tctx->eh_frame_top) {
        tctx->eh_frame_top->caught_code = 0xE0010000u | (code & 0xFFFFu);
        longjmp(tctx->eh_frame_top->jb, 3);
    }
    hle_ret_stdcall(c, 1, 0u);
}

/* Trivial stdcall stubs with exact arg counts */
static void k32_std0_ret0(CPU *c) { hle_ret_stdcall(c, 0, 0u); }
static void k32_std0_ret1(CPU *c) { hle_ret_stdcall(c, 0, 1u); }
static void k32_std1_ret0(CPU *c) { hle_ret_stdcall(c, 1, 0u); }
static void k32_std1_ret1(CPU *c) { hle_ret_stdcall(c, 1, 1u); }
static void k32_std2_ret0(CPU *c) { hle_ret_stdcall(c, 2, 0u); }
static void k32_std2_ret1(CPU *c) { hle_ret_stdcall(c, 2, 1u); }
static void k32_std3_ret0(CPU *c) { hle_ret_stdcall(c, 3, 0u); }
static void k32_std4_ret0(CPU *c) { hle_ret_stdcall(c, 4, 0u); }
static void k32_std5_ret0(CPU *c) { hle_ret_stdcall(c, 5, 0u); }
static void k32_std7_ret0(CPU *c) { hle_ret_stdcall(c, 7, 0u); }
static void k32_std8_ret0(CPU *c) { hle_ret_stdcall(c, 8, 0u); }
static void k32_std10_ret0(CPU *c){ hle_ret_stdcall(c, 10, 0u); }
static void k32_GetStdHandle(CPU *c) { hle_ret_stdcall(c, 1, hle_arg(c, 1)); }
static void k32_GetCP1252(CPU *c)    { hle_ret_stdcall(c, 0, 1252u); }
static void k32_GetEnvA(CPU *c)      { hle_ret_stdcall(c, 0, dmc_hle_env()->va_env_a); }
static void k32_GetEnvW(CPU *c)      { hle_ret_stdcall(c, 0, dmc_hle_env()->va_env_w); }
static void k32_GetCPInfo(CPU *c) {
    uint32_t p = hle_arg(c, 2);
    if (p) { memset(guest_ptr(p), 0, 20u); wr32(p, 1u); wr8(p + 4u, '?'); }
    hle_ret_stdcall(c, 2, 1u);
}
static void k32_GetStringTypeW(CPU *c) {
    uint32_t out = hle_arg(c, 4), cnt = hle_arg(c, 3);
    if (out && cnt) memset(guest_ptr(out), 0, cnt * 2u);
    hle_ret_stdcall(c, 4, 1u);
}
static void k32_LCMapString(CPU *c) { hle_ret_stdcall(c, 6, 0u); }
static void k32_GetLocaleInfoA(CPU *c) {
    uint32_t dst = hle_arg(c, 3), cap = hle_arg(c, 4);
    if (dst && cap) wr8(dst, 0u);
    hle_ret_stdcall(c, 4, 0u);
}
static void k32_WriteConsoleW(CPU *c) {
    uint32_t buf_va = hle_arg(c, 2), n = hle_arg(c, 3), p_wr = hle_arg(c, 4);
    if (buf_va && n > 0u) {
        char out[1024];
        size_t len = dmc_utf16_to_utf8((const uint16_t *)guest_ptr(buf_va),
                                       (int)(n > 500u ? 500u : n), out, sizeof(out));
        while (len > 0u && (out[len - 1u] == '\n' || out[len - 1u] == '\r')) out[--len] = '\0';
        if (len > 0u) dmc_hle_log("UE3_CON", "%s", out);
    }
    if (p_wr) wr32(p_wr, n);
    hle_ret_stdcall(c, 5, 1u);
}
static void k32_WriteConsoleA(CPU *c) {
    uint32_t buf_va = hle_arg(c, 2), n = hle_arg(c, 3), p_wr = hle_arg(c, 4);
    if (buf_va && n > 0u) {
        char out[1024];
        size_t copy = n < sizeof(out) - 1u ? (size_t)n : sizeof(out) - 1u;
        memcpy(out, guest_ptr(buf_va), copy);
        out[copy] = '\0';
        while (copy > 0u && (out[copy - 1u] == '\n' || out[copy - 1u] == '\r')) out[--copy] = '\0';
        if (copy > 0u) dmc_hle_log("UE3_CON", "%s", out);
    }
    if (p_wr) wr32(p_wr, n);
    hle_ret_stdcall(c, 5, 1u);
}

static const dmc_hle_reg_entry_t k_kernel32_table[] = {
    /* File I/O & VFS */
    { "kernel32.dll", "CreateFileW",                k32_CreateFileW },
    { "kernel32.dll", "CreateFileA",                k32_CreateFileA },
    { "kernel32.dll", "ReadFile",                   k32_ReadFile },
    { "kernel32.dll", "WriteFile",                  k32_WriteFile },
    { "kernel32.dll", "SetFilePointer",             k32_SetFilePointer },
    { "kernel32.dll", "GetFileSize",                k32_GetFileSize },
    { "kernel32.dll", "GetFileSizeEx",              k32_GetFileSizeEx },
    { "kernel32.dll", "FlushFileBuffers",           k32_FlushFileBuffers },
    { "kernel32.dll", "GetFileInformationByHandle", k32_GetFileInformationByHandle },
    { "kernel32.dll", "GetFileTime",                k32_GetFileTime },
    { "kernel32.dll", "GetFileAttributesW",         k32_GetFileAttributesW },
    { "kernel32.dll", "GetFileAttributesA",         k32_GetFileAttributesA },
    { "kernel32.dll", "SetFileAttributesW",         k32_SetFileAttributesW },
    { "kernel32.dll", "CreateDirectoryW",           k32_CreateDirectoryW },
    { "kernel32.dll", "DeleteFileW",                k32_DeleteFileW },
    { "kernel32.dll", "MoveFileW",                  k32_MoveFileW },
    { "kernel32.dll", "CopyFileW",                  k32_CopyFileW },
    { "kernel32.dll", "RemoveDirectoryW",           k32_RemoveDirectoryW },
    { "kernel32.dll", "RemoveDirectoryA",           k32_RemoveDirectoryA },
    { "kernel32.dll", "FindFirstFileW",             k32_FindFirstFileW },
    { "kernel32.dll", "FindFirstFileA",             k32_FindFirstFileA },
    { "kernel32.dll", "FindNextFileW",              k32_FindNextFileW },
    { "kernel32.dll", "FindNextFileA",              k32_FindNextFileA },
    { "kernel32.dll", "FindClose",                  k32_FindClose },
    { "kernel32.dll", "CreateFileMappingW",         k32_CreateFileMappingW },
    { "kernel32.dll", "MapViewOfFile",              k32_MapViewOfFile },
    { "kernel32.dll", "UnmapViewOfFile",            k32_UnmapViewOfFile },
    { "kernel32.dll", "ReadDirectoryChangesW",      k32_std8_ret0 },
    /* Sync & Threading */
    { "kernel32.dll", "InitializeCriticalSection",  k32_InitCS },
    { "kernel32.dll", "InitializeCriticalSectionAndSpinCount", k32_InitCSSpin },
    { "kernel32.dll", "SetCriticalSectionSpinCount",k32_SetCSSpin },
    { "kernel32.dll", "DeleteCriticalSection",      k32_DeleteCS },
    { "kernel32.dll", "EnterCriticalSection",       k32_EnterCS },
    { "kernel32.dll", "LeaveCriticalSection",       k32_LeaveCS },
    { "kernel32.dll", "TryEnterCriticalSection",    k32_TryEnterCS },
    { "kernel32.dll", "CreateEventW",               k32_CreateEventW },
    { "kernel32.dll", "CreateEventA",               k32_CreateEventA },
    { "kernel32.dll", "OpenEventW",                 k32_OpenEventW },
    { "kernel32.dll", "SetEvent",                   k32_SetEvent },
    { "kernel32.dll", "PulseEvent",                 k32_PulseEvent },
    { "kernel32.dll", "ResetEvent",                 k32_ResetEvent },
    { "kernel32.dll", "CreateMutexA",               k32_CreateMutexA },
    { "kernel32.dll", "ReleaseMutex",               k32_ReleaseMutex },
    { "kernel32.dll", "CreateSemaphoreA",           k32_CreateSemaphoreA },
    { "kernel32.dll", "ReleaseSemaphore",           k32_ReleaseSemaphore },
    { "kernel32.dll", "WaitForSingleObject",        k32_WaitForSingleObject },
    { "kernel32.dll", "WaitForSingleObjectEx",      k32_WaitForSingleObjectEx },
    { "kernel32.dll", "WaitForMultipleObjects",     k32_WaitForMultipleObjects },
    { "kernel32.dll", "WaitForMultipleObjectsEx",   k32_WaitForMultipleObjectsEx },
    { "kernel32.dll", "CreateThread",               k32_CreateThread },
    { "kernel32.dll", "ResumeThread",               k32_ResumeThread },
    { "kernel32.dll", "SuspendThread",              k32_std1_ret0 },
    { "kernel32.dll", "TerminateThread",            k32_std2_ret1 },
    { "kernel32.dll", "ExitThread",                 k32_ExitThread },
    { "kernel32.dll", "GetExitCodeThread",          k32_GetExitCodeThread },
    { "kernel32.dll", "SetThreadPriority",          k32_SetThreadPriority },
    { "kernel32.dll", "GetThreadPriority",          k32_GetThreadPriority },
    { "kernel32.dll", "SetThreadAffinityMask",      k32_std2_ret1 },
    { "kernel32.dll", "SetThreadIdealProcessor",    k32_std2_ret0 },
    { "kernel32.dll", "SwitchToThread",             k32_SwitchToThread },
    { "kernel32.dll", "CloseHandle",                k32_CloseHandle },
    { "kernel32.dll", "DuplicateHandle",            k32_DuplicateHandle },
    /* Loader */
    { "kernel32.dll", "LoadLibraryW",               k32_LoadLibraryW },
    { "kernel32.dll", "LoadLibraryA",               k32_LoadLibraryA },
    { "kernel32.dll", "LoadLibraryExW",             k32_LoadLibraryExW },
    { "kernel32.dll", "LoadLibraryExA",             k32_LoadLibraryExA },
    { "kernel32.dll", "GetModuleHandleW",           k32_GetModuleHandleW },
    { "kernel32.dll", "GetProcAddress",             k32_GetProcAddress },
    { "kernel32.dll", "FreeLibrary",                k32_FreeLibrary },
    { "kernel32.dll", "DisableThreadLibraryCalls",  k32_std1_ret1 },
    { "kernel32.dll", "SetDllDirectoryW",           k32_std1_ret1 },
    /* Memory */
    { "kernel32.dll", "VirtualAlloc",               k32_VirtualAlloc },
    { "kernel32.dll", "VirtualFree",                k32_VirtualFree },
    { "kernel32.dll", "GetProcessHeap",             k32_GetProcessHeap },
    { "kernel32.dll", "HeapCreate",                 k32_HeapCreate },
    { "kernel32.dll", "HeapDestroy",                k32_HeapDestroy },
    { "kernel32.dll", "HeapSetInformation",         k32_HeapSetInformation },
    { "kernel32.dll", "HeapAlloc",                  k32_HeapAlloc },
    { "kernel32.dll", "HeapReAlloc",                k32_HeapReAlloc },
    { "kernel32.dll", "HeapFree",                   k32_HeapFree },
    { "kernel32.dll", "HeapSize",                   k32_HeapSize },
    { "kernel32.dll", "LocalAlloc",                 k32_LocalAlloc },
    { "kernel32.dll", "LocalFree",                  k32_LocalFree },
    { "kernel32.dll", "GlobalAlloc",                k32_GlobalAlloc },
    { "kernel32.dll", "GlobalLock",                 k32_GlobalLock },
    { "kernel32.dll", "GlobalUnlock",               k32_GlobalUnlock },
    { "kernel32.dll", "GlobalSize",                 k32_GlobalSize },
    /* TLS, TEB, Atomics */
    { "kernel32.dll", "TlsAlloc",                   k32_TlsAlloc },
    { "kernel32.dll", "TlsFree",                    k32_TlsFree },
    { "kernel32.dll", "TlsGetValue",                k32_TlsGetValue },
    { "kernel32.dll", "TlsSetValue",                k32_TlsSetValue },
    { "kernel32.dll", "FlsAlloc",                   k32_FlsAlloc },
    { "kernel32.dll", "FlsFree",                    k32_FlsFree },
    { "kernel32.dll", "FlsGetValue",                k32_FlsGetValue },
    { "kernel32.dll", "FlsSetValue",                k32_FlsSetValue },
    { "kernel32.dll", "GetLastError",               k32_GetLastError },
    { "kernel32.dll", "SetLastError",               k32_SetLastError },
    { "kernel32.dll", "GetCurrentThreadId",         k32_GetCurrentThreadId },
    { "kernel32.dll", "GetCurrentProcessId",        k32_GetCurrentProcessId },
    { "kernel32.dll", "GetProcessId",               k32_GetProcessId },
    { "kernel32.dll", "GetCurrentProcess",          k32_GetCurrentProcess },
    { "kernel32.dll", "GetCurrentThread",           k32_GetCurrentThread },
    { "kernel32.dll", "InterlockedIncrement",       k32_InterlockedInc },
    { "kernel32.dll", "InterlockedDecrement",       k32_InterlockedDec },
    { "kernel32.dll", "InterlockedExchange",        k32_InterlockedXchg },
    { "kernel32.dll", "InterlockedExchangeAdd",     k32_InterlockedXadd },
    { "kernel32.dll", "InterlockedCompareExchange", k32_InterlockedCmpXchg },
    { "kernel32.dll", "EncodePointer",              k32_EncodePointer },
    { "kernel32.dll", "DecodePointer",              k32_EncodePointer },
    /* Time */
    { "kernel32.dll", "QueryPerformanceCounter",    k32_QPC },
    { "kernel32.dll", "QueryPerformanceFrequency",  k32_QPF },
    { "kernel32.dll", "GetTickCount",               k32_GetTickCount },
    { "kernel32.dll", "GetSystemTimeAsFileTime",    k32_GetSystemTimeAsFileTime },
    { "kernel32.dll", "GetSystemTime",              k32_GetSystemTime },
    { "kernel32.dll", "GetLocalTime",               k32_GetLocalTime },
    { "kernel32.dll", "SystemTimeToFileTime",       k32_SystemTimeToFileTime },
    { "kernel32.dll", "GetTimeZoneInformation",     k32_GetTimeZoneInformation },
    { "kernel32.dll", "Sleep",                      k32_Sleep },
    { "kernel32.dll", "SleepEx",                    k32_SleepEx },
    /* Process / Paths / System */
    { "kernel32.dll", "GetCommandLineW",            k32_GetCommandLineW },
    { "kernel32.dll", "GetCommandLineA",            k32_GetCommandLineA },
    { "kernel32.dll", "GetStartupInfoW",            k32_GetStartupInfoW },
    { "kernel32.dll", "GetStartupInfoA",            k32_GetStartupInfoW },
    { "kernel32.dll", "GetModuleFileNameW",         k32_GetModuleFileNameW },
    { "kernel32.dll", "GetModuleFileNameA",         k32_GetModuleFileNameA },
    { "kernel32.dll", "GetCurrentDirectoryA",       k32_GetCurrentDirectoryA },
    { "kernel32.dll", "SetCurrentDirectoryW",       k32_SetCurrentDirectoryW },
    { "kernel32.dll", "SetCurrentDirectoryA",       k32_SetCurrentDirectoryA },
    { "kernel32.dll", "GetFullPathNameW",           k32_GetFullPathNameW },
    { "kernel32.dll", "GetFullPathNameA",           k32_GetFullPathNameA },
    { "kernel32.dll", "GetTempPathW",               k32_GetTempPathW },
    { "kernel32.dll", "GetTempPathA",               k32_GetTempPathA },
    { "kernel32.dll", "GetTempFileNameW",           k32_GetTempFileNameW },
    { "kernel32.dll", "GetTempFileNameA",           k32_GetTempFileNameA },
    { "kernel32.dll", "GetSystemInfo",              k32_GetSystemInfo },
    { "kernel32.dll", "GlobalMemoryStatusEx",       k32_GlobalMemoryStatusEx },
    { "kernel32.dll", "GetVersionExW",              k32_GetVersionExW },
    { "kernel32.dll", "VerifyVersionInfoW",         k32_VerifyVersionInfoW },
    { "kernel32.dll", "VerSetConditionMask",        k32_VerSetConditionMask },
    { "kernel32.dll", "IsProcessorFeaturePresent",  k32_IsProcessorFeaturePresent },
    { "kernel32.dll", "GetProcessAffinityMask",     k32_GetProcessAffinityMask },
    { "kernel32.dll", "SetProcessAffinityMask",     k32_std2_ret1 },
    { "kernel32.dll", "GetComputerNameW",           k32_GetComputerNameW },
    { "kernel32.dll", "GetComputerNameA",           k32_GetComputerNameA },
    { "kernel32.dll", "GetEnvironmentVariableW",    k32_GetEnvironmentVariableW },
    { "kernel32.dll", "GetEnvironmentStrings",      k32_GetEnvA },
    { "kernel32.dll", "GetEnvironmentStringsW",     k32_GetEnvW },
    { "kernel32.dll", "FreeEnvironmentStringsA",    k32_std1_ret1 },
    { "kernel32.dll", "FreeEnvironmentStringsW",    k32_std1_ret1 },
    { "kernel32.dll", "GetLocaleInfoW",             k32_GetLocaleInfoW },
    { "kernel32.dll", "GetLocaleInfoA",             k32_GetLocaleInfoA },
    { "kernel32.dll", "WideCharToMultiByte",        k32_WideCharToMultiByte },
    { "kernel32.dll", "MultiByteToWideChar",        k32_MultiByteToWideChar },
    { "kernel32.dll", "lstrlenA",                   k32_lstrlenA },
    { "kernel32.dll", "lstrlenW",                   k32_lstrlenW },
    { "kernel32.dll", "CompareStringA",             k32_CompareStringA },
    { "kernel32.dll", "OutputDebugStringA",         k32_OutputDebugStringA },
    { "kernel32.dll", "OutputDebugStringW",         k32_OutputDebugStringW },
    { "kernel32.dll", "IsDebuggerPresent",          k32_std0_ret0 },
    { "kernel32.dll", "SetUnhandledExceptionFilter",k32_std1_ret0 },
    { "kernel32.dll", "UnhandledExceptionFilter",   k32_std1_ret0 },
    { "kernel32.dll", "SetErrorMode",               k32_std1_ret0 },
    { "kernel32.dll", "SetPriorityClass",           k32_std2_ret1 },
    { "kernel32.dll", "GetPriorityClass",           k32_std1_ret0 },
    { "kernel32.dll", "RaiseException",             k32_RaiseException },
    { "kernel32.dll", "RtlUnwind",                  k32_RtlUnwind },
    { "kernel32.dll", "RtlCaptureStackBackTrace",   k32_std4_ret0 },
    { "kernel32.dll", "RtlCaptureContext",          k32_std1_ret0 },
    { "kernel32.dll", "ExitProcess",                k32_ExitProcess },
    { "kernel32.dll", "TerminateProcess",           k32_std2_ret1 },
    { "kernel32.dll", "GetExitCodeProcess",         k32_std2_ret0 },
    { "kernel32.dll", "OpenProcess",                k32_std3_ret0 },
    { "kernel32.dll", "CreateProcessW",             k32_std10_ret0 },
    { "kernel32.dll", "CreateProcessA",             k32_std10_ret0 },
    { "kernel32.dll", "CreatePipe",                 k32_std4_ret0 },
    /* Resources, Console, Codepage */
    { "kernel32.dll", "FindResourceW",              k32_std3_ret0 },
    { "kernel32.dll", "LoadResource",               k32_std2_ret0 },
    { "kernel32.dll", "LockResource",               k32_std1_ret0 },
    { "kernel32.dll", "SizeofResource",             k32_std2_ret0 },
    { "kernel32.dll", "FormatMessageW",             k32_std7_ret0 },
    { "kernel32.dll", "FormatMessageA",             k32_std7_ret0 },
    { "kernel32.dll", "AllocConsole",               k32_std0_ret1 },
    { "kernel32.dll", "FreeConsole",                k32_std0_ret1 },
    { "kernel32.dll", "GetConsoleWindow",           k32_std0_ret0 },
    { "kernel32.dll", "SetConsoleTitleW",           k32_std1_ret1 },
    { "kernel32.dll", "SetConsoleCtrlHandler",      k32_std2_ret1 },
    { "kernel32.dll", "SetConsoleTextAttribute",    k32_std2_ret1 },
    { "kernel32.dll", "SetConsoleScreenBufferSize", k32_std2_ret1 },
    { "kernel32.dll", "GetConsoleScreenBufferInfo", k32_std2_ret0 },
    { "kernel32.dll", "WriteConsoleW",              k32_WriteConsoleW },
    { "kernel32.dll", "WriteConsoleA",              k32_WriteConsoleA },
    { "kernel32.dll", "GetStdHandle",               k32_GetStdHandle },
    { "kernel32.dll", "SetStdHandle",               k32_std2_ret1 },
    { "kernel32.dll", "SetHandleCount",             k32_std1_ret1 },
    { "kernel32.dll", "GetFileType",                k32_std1_ret1 },
    { "kernel32.dll", "GetACP",                     k32_GetCP1252 },
    { "kernel32.dll", "GetOEMCP",                   k32_GetCP1252 },
    { "kernel32.dll", "GetConsoleCP",               k32_GetCP1252 },
    { "kernel32.dll", "GetConsoleOutputCP",         k32_GetCP1252 },
    { "kernel32.dll", "IsValidCodePage",            k32_std1_ret1 },
    { "kernel32.dll", "GetCPInfo",                  k32_GetCPInfo },
    { "kernel32.dll", "GetStringTypeW",             k32_GetStringTypeW },
    { "kernel32.dll", "GetStringTypeA",             k32_std5_ret0 },
    { "kernel32.dll", "LCMapStringW",               k32_LCMapString },
    { "kernel32.dll", "LCMapStringA",               k32_LCMapString },
    /* Additional DLL-imported KERNEL32 functions (NTPhysX / APEX / NTJobCode) */
    { "kernel32.dll", "GetModuleHandleA",           k32_GetModuleHandleA },
    { "kernel32.dll", "InitializeSListHead",        k32_InitializeSListHead },
    { "kernel32.dll", "InterlockedPushEntrySList",  k32_InterlockedPushEntrySList },
    { "kernel32.dll", "InterlockedPopEntrySList",   k32_InterlockedPopEntrySList },
    { "kernel32.dll", "InterlockedFlushSList",      k32_InterlockedFlushSList },
    { "kernel32.dll", "CompareStringW",             k32_CompareStringW },
    { "kernel32.dll", "GetUserDefaultLCID",         k32_GetUserDefaultLCID },
    { "kernel32.dll", "IsValidLocale",              k32_std2_ret1 },
    { "kernel32.dll", "EnumSystemLocalesA",         k32_std2_ret1 },
    { "kernel32.dll", "GetDateFormatA",             k32_GetDateTimeFmtA },
    { "kernel32.dll", "GetTimeFormatA",             k32_GetDateTimeFmtA },
    { "kernel32.dll", "GetConsoleMode",             k32_std2_ret0 },
    { "kernel32.dll", "SetEndOfFile",               k32_std1_ret1 },
    { "kernel32.dll", "SetEnvironmentVariableA",    k32_std2_ret1 },
    { "kernel32.dll", "FatalAppExitA",              k32_FatalAppExitA },
};

void dmc_register_kernel32_hle(void) {
    k32_tables_init();
    dmc_hle_register_table(k_kernel32_table, sizeof(k_kernel32_table) / sizeof(k_kernel32_table[0]));
}
