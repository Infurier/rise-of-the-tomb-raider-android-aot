/*
 * steam.c - steam_api64.dll offline shim for Rise of the Tomb Raider (AppID 391220).
 */
#include "w64.h"
#include <dirent.h>
#include <errno.h>
#include <string.h>
#include <pthread.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "steam_snapshot.h"

static void steam_save_dir(char *dir, size_t cap)
{
    const char *env = getenv("W64_SAVEDIR");
    if (env && *env) {
        snprintf(dir, cap, "%s", env);
    } else {
        snprintf(dir, cap, "%s/steam_saves", w64_userdir[0] ? w64_userdir : ".");
    }
    /* Once per process, not per Steam call: this used to run mkdir on the
     * Android/media FUSE saves dir on the main thread inside every
     * RemoteStorage method, #19 included. The snapshot worker re-mkdirs
     * off-thread on every scan, so a deleted dir still recovers. */
    static int mkdir_done;
    if (!__atomic_load_n(&mkdir_done, __ATOMIC_RELAXED))
        if (mkdir(dir, 0777) == 0 || errno == EEXIST)
            __atomic_store_n(&mkdir_done, 1, __ATOMIC_RELAXED);
}

/* ---- RemoteStorage enumeration snapshot (steam_snapshot.h) ----
 * Continue/New Game ~5 s freeze, main thread in #19 doing FUSE directory
 * work at click time. One prewarmed off-thread snapshot now answers
 * #13/#14/#15/#16/#18/#19 from memory. */
static rs_state_t g_rs = RS_STATE_INIT;
static void rs_setup(void)
{
    char dir[1100];
    steam_save_dir(dir, sizeof dir);
    rs_configure(&g_rs, dir, w64_log_error);
}
void w64_remote_storage_prewarm(const char *reason)
{
    rs_setup();
    rs_prewarm(&g_rs, reason);
}
/* k32_file.c: any mutation under W64_SAVEDIR. Rescan starts at the
 * mutation, off-thread, so the next menu click finds it done. */
void w64_remote_storage_dirty(void)
{
    rs_setup();
    rs_mark_dirty(&g_rs);
}
/* Sparse hit/slow log: first call per method, plus anything over 50 ms
 * (a snapshot hit should be ~0 ms; slow means a bounded dirty wait or a
 * sync fallback, and the log should say so). */
static void rs_note_call(int k, int64_t start_ms, long long detail)
{
    static int seen[24];
    int64_t ms = rs_now_ms() - start_ms;
    int first = k >= 0 && k < 24 && !__atomic_exchange_n(&seen[k], 1, __ATOMIC_RELAXED);
    if (first || ms > 50)
        w64_log_error("[steam] remote-storage-snapshot-v1 #%d hit entries=%d detail=%lld took=%lldms%s",
                      k, rs_count(&g_rs), detail, (long long)ms, first ? " (first)" : " SLOW");
}

/* ---- profile.dat seeding ----
 * First boot stops at "Failed to load profile. Create new? [Enter] YES".
 * A fresh profile.dat supplied by the user from their own PC install is
 * bundled in the APK (assets/profile.dat) at the user's explicit
 * direction and seeded by RottrActivity.seedBundledProfile() before the
 * native thread starts. This native pass is the fallback for host builds
 * and for a user-dropped profile.dat in any accessible spot (note:
 * Download/profile.dat is unreadable under scoped storage - device log
 * 2026-12-12 "Permission denied" - which is why bundling was needed).
 * Copy into every location the game may read it from, only where
 * missing/empty - never overwrite an existing profile. Sources:
 *   <save dir>/profile.dat            (already in place)
 *   <user dir>/profile.dat, <game dir>/profile.dat
 *   /storage/emulated/0/Download/profile.dat, /storage/emulated/0/profile.dat
 * Targets: <save dir>, <user dir>/steam_saves, and the Documents paths.
 * Device log 2026-12-12 proved the game actually reads/writes under
 * C:\Users\Player\Documents\Rise of the Tomb Raider\76561197960267366\ (profile SteamID; legacy fake was 76561197960265729)
 * (its SteamID64 subfolder: saveN.dat probes + SHCreateDirectoryExW there,
 * no RemoteStorage calls at all), so that subfolder is the primary target;
 * the parent Documents folder is kept as a fallback. */
static void mkdirs_(const char *path)
{
    char buf[1400];
    snprintf(buf, sizeof buf, "%s", path);
    for (char *p = buf + 1; *p; p++)
        if (*p == '/') { *p = 0; mkdir(buf, 0777); *p = '/'; }
    mkdir(buf, 0777);
}
static int file_nonempty(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0 && st.st_size > 0;
}
static int copy_file(const char *src, const char *dst)
{
    if (!strcmp(src, dst) || file_nonempty(dst)) return 0;
    FILE *in = fopen(src, "rb");
    if (!in) { w64_log("[profile] seed copy cannot read %s: %s", src, strerror(errno)); return 0; }
    char dir[1400];
    snprintf(dir, sizeof dir, "%s", dst);
    char *slash = strrchr(dir, '/');
    if (slash) { *slash = 0; mkdirs_(dir); }
    FILE *out = fopen(dst, "wb");
    if (!out) { w64_log("[profile] seed copy cannot write %s: %s", dst, strerror(errno)); fclose(in); return 0; }
    char buf[8192]; size_t n; int ok = 1;
    while ((n = fread(buf, 1, sizeof buf, in)) > 0)
        if (fwrite(buf, 1, n, out) != n) { ok = 0; break; }
    fclose(in);
    if (fclose(out) != 0) ok = 0;
    if (!ok) unlink(dst);
    w64_save_cache_invalidate_for(dst, NULL);
    return ok;
}
void w64_seed_profile(void)
{
    static int done;
    if (done) return;
    done = 1;
    char savedir[1100];
    steam_save_dir(savedir, sizeof savedir);
    char targets[7][1400];
    snprintf(targets[0], sizeof targets[0], "%s/profile.dat", savedir);
    snprintf(targets[1], sizeof targets[1], "%s/steam_saves/profile.dat",
             w64_userdir[0] ? w64_userdir : ".");
    snprintf(targets[2], sizeof targets[2],
             "%s/C/Users/Player/Documents/Rise of the Tomb Raider/76561197960267366/profile.dat",
             w64_userdir[0] ? w64_userdir : ".");
    snprintf(targets[3], sizeof targets[3],
             "%s/C/Users/Player/Documents/Rise of the Tomb Raider/profile.dat",
             w64_userdir[0] ? w64_userdir : ".");
    /* With Documents->Android/media routing (k32_file.c) the game path
     * resolves to <savedir>/76561197960267366/profile.dat. Seed the legacy fake-ID
     * folder too, in case an older build/save already points there. */
    snprintf(targets[4], sizeof targets[4], "%s/76561197960267366/profile.dat", savedir);
    snprintf(targets[5], sizeof targets[5],
             "%s/C/Users/Player/Documents/Rise of the Tomb Raider/76561197960265729/profile.dat",
             w64_userdir[0] ? w64_userdir : ".");
    snprintf(targets[6], sizeof targets[6], "%s/76561197960265729/profile.dat", savedir);
    /* Let the game create its own profile: the bundled/seeded profile.dat is
     * rejected by the game ("Failed to load profile"), so once per install remove the
     * seeded copies and stop seeding. Pressing YES at the dialog then makes the game
     * write a profile itself. Marker: <userdir>/.profile_fresh_v1 */
    {
        char marker[1400];
        snprintf(marker, sizeof marker, "%s/.profile_fresh_v1", w64_userdir[0] ? w64_userdir : ".");
        if (access(marker, F_OK) != 0) {
            for (int i = 0; i < 7; i++)
                if (access(targets[i], F_OK) == 0 && unlink(targets[i]) == 0) {
                    w64_save_cache_invalidate_for(targets[i], NULL);
                    w64_log("[profile] removed seeded profile.dat %s", targets[i]);
                }
            FILE *m = fopen(marker, "wb"); if (m) fclose(m);
        }
        if (getenv("W64_SEED_PROFILE") == NULL) {
            w64_log("[profile] seeding disabled: game will create its own profile (press YES)");
            return;
        }
    }
    /* No early return when only some targets exist: a previous build
     * seeded the save dir but not the SteamID Documents folder the game
     * reads, and the dialog persisted. copy_file skips existing files. */
    char sources[6][1400];
    snprintf(sources[0], sizeof sources[0], "%s", targets[0]);
    snprintf(sources[1], sizeof sources[1], "%s/profile.dat",
             w64_userdir[0] ? w64_userdir : ".");
    snprintf(sources[2], sizeof sources[2], "%s/profile.dat",
             w64_gamedir[0] ? w64_gamedir : ".");
    snprintf(sources[3], sizeof sources[3], "/storage/emulated/0/Download/profile.dat");
    snprintf(sources[4], sizeof sources[4], "/storage/emulated/0/profile.dat");
    snprintf(sources[5], sizeof sources[5], "%s", targets[2]);
    const char *src = NULL;
    for (int i = 0; i < 6; i++)
        if (file_nonempty(sources[i])) { src = sources[i]; break; }
    if (!src) {
        w64_log("[profile] no profile.dat found; to skip the profile-create dialog, "
                "copy your PC profile.dat to %s/profile.dat (or Download/profile.dat) "
                "and relaunch", savedir);
        return;
    }
    for (int i = 0; i < 7; i++)
        if (copy_file(src, targets[i]))
            w64_log("[profile] seeded profile.dat from %s -> %s", src, targets[i]);
    if (file_nonempty(targets[2]))
        w64_log("[profile] profile.dat ready at Documents SteamID path, dialog should be skipped");
    else
        w64_log("[profile] WARNING profile.dat NOT at Documents SteamID path (%s); dialog will show", targets[2]);
}

static void steam_clean_name(const char *rel, char *clean, size_t cap)
{
    size_t j = 0;
    if (rel) {
        while (*rel == '.' || *rel == '/' || *rel == '\\') rel++;
        for (size_t i = 0; rel[i] && j + 1 < cap; i++) {
            char ch = rel[i];
            if (ch == '/' || ch == '\\') ch = '_';
            if (ch == '.' && i > 0 && rel[i - 1] == '.') continue;
            clean[j++] = ch;
        }
    }
    clean[j] = 0;
    if (!clean[0]) snprintf(clean, cap, "%s", "unnamed");
}

static void steam_save_path(const char *rel, char *out, size_t cap)
{
    char dir[1100];
    w64_seed_profile(); /* import user profile.dat before first save read */
    steam_save_dir(dir, sizeof dir);
    char clean[256];
    steam_clean_name(rel, clean, sizeof clean);
    snprintf(out, cap, "%s/%s", dir, clean);
}

const char *w64_current_hostfn(void);

static int steam_fake(void)
{
    const char *m = getenv("W64_STEAM");
    return !(m && !strcmp(m, "off"));
}

static void SteamAPI_RestartAppIfNecessary_(CPU *c) { RET(0); }
static void SteamInternal_SteamAPI_Init_(CPU *c)
{
    w64_remote_storage_prewarm("steam-init");
    w64_log("[steam] SteamInternal_SteamAPI_Init -> %s", steam_fake() ? "ok (fake)" : "no client");
    RET(steam_fake() ? 0 : 2);
}
static void SteamAPI_GetHSteamUser_(CPU *c) { RET(1); }
static void SteamAPI_Shutdown_(CPU *c) { RETV(); }

/* ---- CCallback registry + event queue, dispatched from RunCallbacks ----
 * CCallbackBase layout (steam_api.h): vptr, uint8 m_nCallbackFlags (+8),
 * int m_iCallback (+12). MSVC reverses the overloaded virtual Run()s, so
 * vtable[0] = Run(pv, bIOFailure, hCall) (CallResult, below) and
 * vtable[1] = Run(pv) (plain callback), vtable[2] = GetCallbackSizeBytes. */
#define MAX_STEAM_CALLBACKS 128
#define MAX_STEAM_EVENTS 64
#define STEAM_CB_SERVERS_CONNECTED 101 /* SteamServersConnected_t, empty */
static struct { uint64_t cb; int32_t icb; } g_callbacks[MAX_STEAM_CALLBACKS];
static struct { int32_t icb; uint32_t size; uint8_t data[64]; } g_events[MAX_STEAM_EVENTS];
static int g_nevents;
static int g_servers_connected_queued;
static pthread_mutex_t g_cb_mu = PTHREAD_MUTEX_INITIALIZER;

static void steam_queue_event(int32_t icb, const void *data, uint32_t size)
{
    if (size > sizeof g_events[0].data) size = sizeof g_events[0].data;
    pthread_mutex_lock(&g_cb_mu);
    if (g_nevents < MAX_STEAM_EVENTS) {
        g_events[g_nevents].icb = icb;
        g_events[g_nevents].size = size;
        memset(g_events[g_nevents].data, 0, sizeof g_events[0].data);
        if (data && size) memcpy(g_events[g_nevents].data, data, size);
        g_nevents++;
    } else {
        w64_log("[steam] callback event queue full, dropping iCallback=%d", icb);
    }
    pthread_mutex_unlock(&g_cb_mu);
}

static void SteamAPI_RegisterCallback_(CPU *c)
{
    uint64_t cb = A(0);
    int32_t icb = AI(1);
    if (!cb) RETV();
    /* The flat API also stamps the object, like steam_api.h's inline does. */
    wr32(cb + 12, (uint32_t)icb);
    wr8(cb + 8, (uint8_t)(rd8(cb + 8) | 0x01)); /* k_ECallbackFlagsRegistered */
    int want_connected = 0;
    pthread_mutex_lock(&g_cb_mu);
    int known = 0;
    for (int i = 0; i < MAX_STEAM_CALLBACKS; i++) {
        if (g_callbacks[i].cb == cb && g_callbacks[i].icb == icb) { known = 1; break; }
    }
    if (!known) {
        for (int i = 0; i < MAX_STEAM_CALLBACKS; i++) {
            if (!g_callbacks[i].cb) { g_callbacks[i].cb = cb; g_callbacks[i].icb = icb; known = 1; break; }
        }
        if (!known) w64_log("[steam] RegisterCallback table full (iCallback=%d)", icb);
    }
    /* Fake client is "connected": tell a listener once, via RunCallbacks. */
    if (steam_fake() && icb == STEAM_CB_SERVERS_CONNECTED && !g_servers_connected_queued) {
        g_servers_connected_queued = 1;
        want_connected = 1;
    }
    pthread_mutex_unlock(&g_cb_mu);
    if (want_connected) steam_queue_event(STEAM_CB_SERVERS_CONNECTED, NULL, 0);
    RETV();
}

static void SteamAPI_UnregisterCallback_(CPU *c)
{
    uint64_t cb = A(0);
    if (!cb) RETV();
    pthread_mutex_lock(&g_cb_mu);
    for (int i = 0; i < MAX_STEAM_CALLBACKS; i++) {
        if (g_callbacks[i].cb == cb) { g_callbacks[i].cb = 0; g_callbacks[i].icb = 0; }
    }
    pthread_mutex_unlock(&g_cb_mu);
    wr8(cb + 8, (uint8_t)(rd8(cb + 8) & ~0x01));
    RETV();
}

/* Deliver queued events to matching registrants. Snapshot under the lock,
 * call with no lock held: a handler may register/unregister/re-enter. */
static void steam_dispatch_callbacks(CPU *c)
{
    for (int guard = 0; guard < MAX_STEAM_EVENTS * 4; guard++) {
        int32_t icb;
        uint8_t payload[64];
        uint64_t targets[MAX_STEAM_CALLBACKS];
        int ntargets = 0;
        pthread_mutex_lock(&g_cb_mu);
        if (!g_nevents) { pthread_mutex_unlock(&g_cb_mu); return; }
        icb = g_events[0].icb;
        memcpy(payload, g_events[0].data, sizeof payload);
        memmove(&g_events[0], &g_events[1], sizeof g_events[0] * (size_t)(--g_nevents));
        for (int i = 0; i < MAX_STEAM_CALLBACKS; i++) {
            if (g_callbacks[i].cb && g_callbacks[i].icb == icb)
                targets[ntargets++] = g_callbacks[i].cb;
        }
        pthread_mutex_unlock(&g_cb_mu);
        for (int i = 0; i < ntargets; i++) {
            uint64_t vt = rd64(targets[i]);
            uint64_t run_fn = vt ? rd64(vt + 8) : 0; /* vtable[1] = Run(pvParam) */
            if (run_fn) {
                w64_log("[steam] firing callback iCallback=%d cb=%#llx fn=%#llx",
                        icb, (unsigned long long)targets[i], (unsigned long long)run_fn);
                w64_call(c, run_fn, 2, targets[i], (uint64_t)(uintptr_t)payload);
            }
        }
    }
}

/* ---- Async SteamAPICall_t table for ISteamRemoteStorage014 saves ---- */
typedef struct {
    uint64_t call_id;
    int      kind;      /* 1 = FileWriteAsync (1331), 2 = FileReadAsync (1332) */
    int32_t  eresult;
    uint32_t offset;
    uint32_t cub_read;
    uint8_t *read_buf;
} steam_apicall_t;

typedef struct {
    uint64_t cb_ptr;
    uint64_t call_id;
} steam_callres_t;

#define MAX_STEAM_CALLS 64
static steam_apicall_t g_apicalls[MAX_STEAM_CALLS];
static steam_callres_t g_callres[MAX_STEAM_CALLS];
static uint64_t        g_next_apicall = 1;
static pthread_mutex_t g_call_mu = PTHREAD_MUTEX_INITIALIZER;

static uint64_t apicall_add(int kind, int32_t eresult, uint32_t offset, uint32_t cub_read, uint8_t *buf)
{
    pthread_mutex_lock(&g_call_mu);
    uint64_t id = g_next_apicall++;
    int slot = -1;
    for (int i = 0; i < MAX_STEAM_CALLS; i++) {
        if (g_apicalls[i].call_id == 0) { slot = i; break; }
    }
    if (slot < 0) {
        slot = (int)(id % MAX_STEAM_CALLS);
        free(g_apicalls[slot].read_buf);
    }
    g_apicalls[slot].call_id = id;
    g_apicalls[slot].kind = kind;
    g_apicalls[slot].eresult = eresult;
    g_apicalls[slot].offset = offset;
    g_apicalls[slot].cub_read = cub_read;
    g_apicalls[slot].read_buf = buf;
    pthread_mutex_unlock(&g_call_mu);
    return id;
}

static int apicall_fill_result(uint64_t id, void *out, uint32_t cap)
{
    pthread_mutex_lock(&g_call_mu);
    int found = 0;
    for (int i = 0; i < MAX_STEAM_CALLS; i++) {
        if (g_apicalls[i].call_id == id) {
            if (g_apicalls[i].kind == 1 && cap >= 4) {
                /* RemoteStorageFileWriteAsyncComplete_t */
                memcpy(out, &g_apicalls[i].eresult, 4);
                found = 1;
            } else if (g_apicalls[i].kind == 2 && cap >= 20) {
                /* RemoteStorageFileReadAsyncComplete_t */
                struct { uint64_t h; int32_t res; uint32_t off; uint32_t cub; } r = {
                    g_apicalls[i].call_id, g_apicalls[i].eresult, g_apicalls[i].offset, g_apicalls[i].cub_read
                };
                memcpy(out, &r, sizeof r);
                found = 2;
            }
            break;
        }
    }
    pthread_mutex_unlock(&g_call_mu);
    return found;
}

static void SteamAPI_RegisterCallResult_(CPU *c)
{
    uint64_t cb = A(0), id = A(1);
    if (!cb || !id) RETV();
    pthread_mutex_lock(&g_call_mu);
    for (int i = 0; i < MAX_STEAM_CALLS; i++) {
        if (g_callres[i].cb_ptr == cb && g_callres[i].call_id == id) { pthread_mutex_unlock(&g_call_mu); RETV(); }
    }
    for (int i = 0; i < MAX_STEAM_CALLS; i++) {
        if (g_callres[i].cb_ptr == 0) { g_callres[i].cb_ptr = cb; g_callres[i].call_id = id; break; }
    }
    pthread_mutex_unlock(&g_call_mu);
    RETV();
}

static void SteamAPI_UnregisterCallResult_(CPU *c)
{
    uint64_t cb = A(0), id = A(1);
    pthread_mutex_lock(&g_call_mu);
    for (int i = 0; i < MAX_STEAM_CALLS; i++) {
        if (g_callres[i].cb_ptr == cb && (!id || g_callres[i].call_id == id)) {
            g_callres[i].cb_ptr = 0; g_callres[i].call_id = 0;
        }
    }
    pthread_mutex_unlock(&g_call_mu);
    RETV();
}

static void SteamAPI_RunCallbacks_(CPU *c)
{
    for (;;) {
        uint64_t cb = 0, id = 0;
        uint8_t payload[32] = {0};
        int found = 0;
        pthread_mutex_lock(&g_call_mu);
        for (int i = 0; i < MAX_STEAM_CALLS; i++) {
            if (g_callres[i].cb_ptr && g_callres[i].call_id) {
                cb = g_callres[i].cb_ptr;
                id = g_callres[i].call_id;
                g_callres[i].cb_ptr = 0;
                g_callres[i].call_id = 0;
                break;
            }
        }
        pthread_mutex_unlock(&g_call_mu);
        if (!cb) break;
        found = apicall_fill_result(id, payload, sizeof payload);
        if (found) {
            uint64_t vt = rd64(cb);
            /* MSVC reverses overloaded virtual Run() in CCallbackBase vtable:
             * vtable[0] = Run(void *pvParam, bool bIOFailure, SteamAPICall_t hSteamAPICall) */
            uint64_t run_fn = vt ? rd64(vt) : 0;
            if (run_fn) {
                w64_log("[steam] firing CallResult id=%llu kind=%d cb=%#llx fn=%#llx",
                        (unsigned long long)id, found, (unsigned long long)cb, (unsigned long long)run_fn);
                w64_call(c, run_fn, 4, cb, (uint64_t)(uintptr_t)payload, 0, id);
            }
        }
    }
    steam_dispatch_callbacks(c);
    RETV();
}
static void SteamGameServer_RunCallbacks_(CPU *c) { RETV(); }
static void SteamGameServer_GetHSteamUser_(CPU *c) { RET(0); }
static void SteamGameServer_Shutdown_(CPU *c) { RETV(); }
static void SteamGameServer_GetSteamID_(CPU *c) { RET(0); }
static void SteamInternal_GameServer_Init_V2_(CPU *c) { RET(2); }

static void SteamInternal_ContextInit_(CPU *c)
{
    uint64_t d = A(0);
    if (rd64(d + 8) != 1) {
        wr64(d + 8, 1);
        w64_call(c, rd64(d), 1, d + 16);
    }
    RET(d + 16);
}

#define NMETH 160
typedef struct { char ver[64]; uint64_t vtbl[NMETH]; uint64_t self_vptr; } iface_t;
static iface_t *g_if[64];
static int g_nif;
static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static uint64_t g_seen[1024];
static int g_nseen;

static void make_iface(CPU *c, const char *ver);

/* re2-wiring-v1: launcher Language row. Exact Steam spellings only,
 * anything else falls back to english; the language files must be in
 * the user's own copy (this shim only answers which one to use). */
static const char *const g_steam_langs[] = {
    "english", "french", "italian", "german", "spanish", "dutch", "polish",
    "brazilian", "russian", "japanese", "schinese", "tchinese", "koreana",
    "arabic", NULL
};
static const char *steam_lang(void)
{
    const char *e = getenv("ROTTR_STEAM_LANG");
    const char *out = "english";
    if (e) for (int i = 0; g_steam_langs[i]; i++)
        if (!strcmp(e, g_steam_langs[i])) out = g_steam_langs[i];
    static int logged;
    if (!__atomic_exchange_n(&logged, 1, __ATOMIC_RELAXED))
        w64_log_error("[steam] re2-wiring-v1 language=%s (ROTTR_STEAM_LANG=%s, files must be in the game copy)",
                      out, e ? e : "<unset>");
    return out;
}
static void steam_dlc_diag(const char *what, uint32_t appid, int answer)
{
    /* Diagnostic only, once per (call, appid): no DLC is faked or
     * unlocked, the existing answers are preserved exactly. */
    static uint32_t seen[64];
    static int nseen;
    uint32_t key = appid ^ (what[1] == 'I' && what[2] == 's' && what[3] == 'D' ? 0x80000000u : 0);
    pthread_mutex_lock(&g_mu);
    int dup = 0;
    for (int i = 0; i < nseen; i++) if (seen[i] == key) dup = 1;
    if (!dup && nseen < 64) seen[nseen++] = key;
    pthread_mutex_unlock(&g_mu);
    if (!dup)
        w64_log_error("[steam] re2-wiring-v1 %s appid=%u -> %d (diagnostic only, no fake DLC)",
                      what, appid, answer);
}

static void method(CPU *c)
{
    const char *n = w64_current_hostfn();
    uint64_t key = (uint64_t)(uintptr_t)n;
    int dup = 0;
    pthread_mutex_lock(&g_mu);
    for (int i = 0; i < g_nseen; i++) if (g_seen[i] == key) { dup = 1; break; }
    if (!dup && g_nseen < 1024) g_seen[g_nseen++] = key;
    pthread_mutex_unlock(&g_mu);
    const char *h = strchr(n, '#');
    int k = h ? atoi(h + 1) : -1;
    size_t pl = h ? (size_t)(h - n) : strlen(n);
    char ifn[64];
    snprintf(ifn, sizeof ifn, "%.*s", (int)pl, n);
    /* User's PC profile lives under SteamID64 76561197960267366; the old
     * fake 76561197960265729 made ROTTR create/read a different Documents
     * subfolder, so profile.dat was never recognised (device log
     * 2026-12-12). Return the profile's ID from every CSteamID slot. */
    const uint64_t steamid = 76561197960267366ull; /* 0x0110000100000666 */
    uint64_t r = 0;
    int sret = 0;
    if (!strncmp(ifn, "SteamUserStats", 14) || !strncmp(ifn, "STEAMUSERSTATS", 14)) {
        static int logged;
        if (!__atomic_exchange_n(&logged, 1, __ATOMIC_RELAXED))
            w64_log_error("[steam] re2-wiring-v1 SteamUserStats interface=%s first-slot=%d (diagnostic only)", ifn, k);
    }
    if (!strncmp(ifn, "SteamClient", 11)) {
        if (k == 0 || k == 1 || k == 2 || k == 3) { RET(1); } /* CreateSteamPipe / BRelease / ConnectToGlobalUser */
        if (k == 9) { make_iface(c, A(2) ? AS(2) : "SteamUtils009"); return; }
        if (k == 5 || k == 6 || k == 8 || (k >= 10 && k <= 18) || (k >= 22 && k <= 29) || k == 33 || k == 34) {
            const char *ver = A(3) ? AS(3) : NULL;
            make_iface(c, (ver && *ver) ? ver : "SteamGeneric");
            return;
        }
    } else if (!strncmp(ifn, "SteamUser", 9)) {
        if (k == 0 || k == 1) r = 1;
        else if (k == 2) sret = 1;
        else if (k == 6) { /* GetUserDataFolder(char *pchBuffer, int cubBuffer) */
            char *dst = AP(1); int32_t cap = AI(2);
            if (dst && cap > 0) { snprintf(dst, (size_t)cap, "C:\\Users\\Player\\SteamData"); r = 1; }
        }
        else if (k == 18) r = 0;
        else if (k == 23 || k == 24) r = 1;
    } else if (!strncmp(ifn, "SteamFriends", 12)) {
        /* ISteamFriends015, offline: no friends/clans/groups, local persona
         * only. Every const char* slot must return a valid string: ROTTR
         * dereferences GetFriendPersonaName (slot 7, vtable+0x38) as a C
         * string without a NULL check (guest 0x140fd92a0 call, strlen at
         * 0x140fd92b3) after HasFriend (17) and RequestUserInformation
         * (37) both return false, so returning 0 crashed right after the
         * logo screen. Same unchecked-deref risk applies to the other
         * name/tag/rich-presence string slots. */
        switch (k) {
        case 0:  /* GetPersonaName */
        case 7:  /* GetFriendPersonaName */
            r = (uintptr_t)"Player";
            break;
        case 9:  /* GetFriendPersonaNameHistory */
        case 11: /* GetPlayerNickname */
        case 14: /* GetFriendsGroupName */
        case 20: /* GetClanName */
        case 21: /* GetClanTag */
        case 45: /* GetFriendRichPresence */
        case 47: /* GetFriendRichPresenceKeyByIndex */
            r = (uintptr_t)"";
            break;
        case 2:  /* GetPersonaState: k_EPersonaStateOnline */
        case 6:  /* GetFriendPersonaState */
            r = 1;
            break;
        case 8:  /* GetFriendGamePlayed(id, FriendGameInfo_t *): not in game */
            if (A(2)) memset(AP(2), 0, 32);
            r = 0;
            break;
        case 43: /* SetRichPresence: accept, nothing to publish offline */
        case 64: /* SetListenForFriendsMessages */
            r = 1;
            break;
        default:
            /* Counts (3/12/18/24/40/46/50/56/72), HasFriend (17),
             * avatar handles (34/35/36, 0 = no image), RequestUserInformation
             * (37, false = use the name directly), SteamAPICall slots
             * (1/23/38/54/67/68/69, 0 = invalid call), CSteamID slots
             * (4/13/25/39/41/51/57), bools and voids: all zero offline. */
            r = 0;
            break;
        }
    } else if (!strncmp(ifn, "SteamUtils", 10)) {
        if (k == 2) r = 1;
        else if (k == 3) r = (uint64_t)time(NULL);
        else if (k == 4) r = (uintptr_t)"US";
        else if (k == 7) r = 255;
        else if (k == 8) r = 391220;                          /* Rise of the Tomb Raider Steam AppID */
        else if (k == 10) { /* IsAPICallCompleted(hSteamAPICall, pbFailed) */
            if (A(2)) wr8(A(2), 0);
            r = (A(1) != 0) ? 1 : 0;
        }
        else if (k == 11) r = 0; /* GetAPICallFailureReason */
        else if (k == 12) { /* GetAPICallResult(hSteamAPICall, pCallback, cubCallback, iCallbackExpected, pbFailed) */
            if (A(5)) wr8(A(5), 0);
            r = (A(2) && apicall_fill_result(A(1), AP(2), AU(3))) ? 1 : 0;
        }
        else if (k == 21) r = (uintptr_t)steam_lang();
        /* ROTTR (SteamUtils009) calls slot 23 (vtable+0xb8) for
         * GetSteamUILanguage and strcmp()s the result against its language
         * table without a NULL check; returning 0 crashed boot after
         * swapchain creation (guest 0x1401d6286). */
        else if (k == 23) r = (uintptr_t)steam_lang();  /* GetSteamUILanguage */
    } else if (!strncmp(ifn, "STEAMAPPS_INTERFACE_VERSION", 27) || !strncmp(ifn, "SteamApps", 9)) {
        if (k == 0) r = 1;                                    /* BIsSubscribed */
        else if (k == 6) { r = 1; steam_dlc_diag("BIsSubscribedApp", AU(1), 1); }
        else if (k == 7) { r = 0; steam_dlc_diag("BIsDlcInstalled", AU(1), 0); }
        else if (k == 10 || k == 11) r = 0;                   /* GetDLCCount / BGetDLCDataByIndex: consistently no DLC */
        else if (k == 4) r = (uintptr_t)steam_lang();         /* GetCurrentGameLanguage */
        else if (k == 5) r = (uintptr_t)"english,french,italian,german,spanish,dutch,polish,brazilian,russian,japanese,schinese,tchinese,koreana,arabic"; /* GetAvailableGameLanguages */
        else if (k == 15) r = 0;
        else if (k == 19) r = 1;
        else if (k == 20) sret = 1;
    } else if (!strncmp(ifn, "STEAMREMOTESTORAGE_INTERFACE_VERSION", 36) || !strncmp(ifn, "SteamRemoteStorage", 18)) {
        /* ISteamRemoteStorage014 offline persistence under <userdir>/steam_saves/ */
        char sp[1280];
        if (k == 0) { /* FileWrite(pchFile, pvData, cubData) */
            const char *fn = A(1) ? AS(1) : NULL;
            const void *buf = AP(2);
            int32_t sz = AI(3);
            if (fn && buf && sz >= 0) {
                steam_save_path(fn, sp, sizeof sp);
                FILE *fp = fopen(sp, "wb");
                if (fp) {
                    if (sz > 0) fwrite(buf, 1, (size_t)sz, fp);
                    fclose(fp);
                    w64_save_cache_invalidate_for(sp, NULL);
                    { char cn[256]; steam_clean_name(fn, cn, sizeof cn);
                      rs_note_write(&g_rs, cn, sz, (int64_t)time(NULL)); }
                    r = 1;
                    w64_log("[steam] RemoteStorage FileWrite(%s, %d B) -> ok", fn, sz);
                }
            }
        } else if (k == 1) { /* FileRead(pchFile, pvData, cubDataToRead) */
            const char *fn = A(1) ? AS(1) : NULL;
            void *buf = AP(2);
            int32_t sz = AI(3);
            if (fn && buf && sz > 0) {
                steam_save_path(fn, sp, sizeof sp);
                FILE *fp = fopen(sp, "rb");
                if (fp) {
                    r = (uint64_t)fread(buf, 1, (size_t)sz, fp);
                    fclose(fp);
                    w64_log("[steam] RemoteStorage FileRead(%s, %d B) -> %llu", fn, sz, (unsigned long long)r);
                }
            }
        } else if (k == 2) { /* FileWriteAsync(pchFile, pvData, cubData) -> SteamAPICall_t */
            const char *fn = A(1) ? AS(1) : NULL;
            const void *buf = AP(2);
            uint32_t sz = AU(3);
            int32_t er = 2; /* k_EResultFail */
            if (fn && (buf || sz == 0)) {
                steam_save_path(fn, sp, sizeof sp);
                char tmp[1300];
                snprintf(tmp, sizeof tmp, "%s.tmp", sp);
                FILE *fp = fopen(tmp, "wb");
                if (fp) {
                    size_t wn = sz > 0 ? fwrite(buf, 1, sz, fp) : 0;
                    fclose(fp);
                    if (wn == sz && rename(tmp, sp) == 0) er = 1; /* k_EResultOK */
                    else unlink(tmp);
                    w64_save_cache_invalidate_for(sp, tmp);
                    if (er == 1) { char cn[256]; steam_clean_name(fn, cn, sizeof cn);
                                   rs_note_write(&g_rs, cn, sz, (int64_t)time(NULL)); }
                }
            }
            r = apicall_add(1, er, 0, sz, NULL);
            w64_log("[steam] RemoteStorage FileWriteAsync(%s, %u B) -> call=%llu res=%d",
                    fn ? fn : "(null)", sz, (unsigned long long)r, er);
        } else if (k == 3) { /* FileReadAsync(pchFile, nOffset, cubToRead) -> SteamAPICall_t */
            const char *fn = A(1) ? AS(1) : NULL;
            uint32_t off = AU(2), sz = AU(3);
            int32_t er = 9; /* k_EResultFileNotFound */
            uint32_t got = 0;
            uint8_t *rbuf = NULL;
            if (fn) {
                steam_save_path(fn, sp, sizeof sp);
                FILE *fp = fopen(sp, "rb");
                if (fp) {
                    if (fseek(fp, (long)off, SEEK_SET) == 0 && sz > 0) {
                        rbuf = (uint8_t *)malloc(sz);
                        if (rbuf) {
                            got = (uint32_t)fread(rbuf, 1, sz, fp);
                            er = 1; /* k_EResultOK */
                        }
                    } else if (sz == 0) {
                        er = 1;
                    }
                    fclose(fp);
                }
            }
            r = apicall_add(2, er, off, got, rbuf);
            w64_log("[steam] RemoteStorage FileReadAsync(%s, off=%u, req=%u) -> call=%llu got=%u res=%d",
                    fn ? fn : "(null)", off, sz, (unsigned long long)r, got, er);
        } else if (k == 4) { /* FileReadAsyncComplete(hReadCall, pvBuffer, cubToRead) -> bool */
            uint64_t cid = A(1);
            void *dst = AP(2);
            uint32_t cap = AU(3);
            pthread_mutex_lock(&g_call_mu);
            for (int i = 0; i < MAX_STEAM_CALLS; i++) {
                if (g_apicalls[i].call_id == cid && g_apicalls[i].kind == 2) {
                    uint32_t cp = g_apicalls[i].cub_read < cap ? g_apicalls[i].cub_read : cap;
                    if (dst && g_apicalls[i].read_buf && cp > 0) memcpy(dst, g_apicalls[i].read_buf, cp);
                    free(g_apicalls[i].read_buf);
                    g_apicalls[i].read_buf = NULL;
                    g_apicalls[i].call_id = 0;
                    r = 1;
                    break;
                }
            }
            pthread_mutex_unlock(&g_call_mu);
            w64_log("[steam] RemoteStorage FileReadAsyncComplete(call=%llu, cap=%u) -> %llu",
                    (unsigned long long)cid, cap, (unsigned long long)r);
        } else if (k == 5) { /* FileForget */
            r = 1;
        } else if (k == 6) { /* FileDelete */
            const char *fn = A(1) ? AS(1) : NULL;
            if (fn) { steam_save_path(fn, sp, sizeof sp); r = (unlink(sp) == 0) ? 1 : 0;
                      if (r) { w64_save_cache_invalidate_for(sp, NULL);
                               char cn[256]; steam_clean_name(fn, cn, sizeof cn);
                               rs_note_delete(&g_rs, cn); } }
        } else if (k == 13 || k == 14 || k == 15 || k == 16) {
            /* FileExists / FilePersisted / GetFileSize / GetFileTimestamp.
             * Same click path as #19 and the same old bug: a FUSE stat on
             * the main thread per call. Snapshot first; a direct stat only
             * if no snapshot could be built at all (logged in the build
             * line), never a fake answer. */
            const char *fn = A(1) ? AS(1) : NULL;
            int64_t t0 = rs_now_ms();
            if (fn) {
                rs_setup();
                rs_entry_t e;
                char cn[256]; steam_clean_name(fn, cn, sizeof cn);
                if (rs_ensure(&g_rs)) {
                    int found = rs_find(&g_rs, cn, &e) && e.stat_ok;
                    r = !found ? 0 : (k == 15 ? (uint64_t)e.size
                                    : k == 16 ? (uint64_t)e.mtime : 1);
                } else {
                    struct stat st;
                    steam_save_path(fn, sp, sizeof sp);
                    int found = stat(sp, &st) == 0;
                    r = !found ? 0 : (k == 15 ? (uint64_t)st.st_size
                                    : k == 16 ? (uint64_t)st.st_mtime : 1);
                }
            }
            rs_note_call(k, t0, (long long)r);
            if (!dup) w64_log("[steam] RemoteStorage #%d(%s) -> %llu", k, fn ? fn : "(null)", (unsigned long long)r);
        } else if (k == 18) { /* GetFileCount: snapshot, no FUSE rescan */
            int64_t t0 = rs_now_ms();
            rs_setup();
            r = rs_ensure(&g_rs) ? (uint64_t)rs_count(&g_rs) : 0;
            rs_note_call(k, t0, (long long)r);
        } else if (k == 19) { /* GetFileNameAndSize(iFile, pnFileSizeInBytes) */
            /* The Continue/New Game freeze method. Now a memory lookup in
             * the same snapshot #18 counted, so the index is stable and no
             * mkdir/opendir/readdir/stat runs on the main thread. Returned
             * name is a thread-local copy, valid until this thread's next
             * #19, as the Steam API contract expects. */
            static __thread char s_fname[256];
            int64_t t0 = rs_now_ms();
            rs_setup();
            rs_entry_t e;
            if (rs_ensure(&g_rs) && rs_at(&g_rs, AI(1), &e)) {
                snprintf(s_fname, sizeof s_fname, "%s", e.name);
                if (A(2)) wr32(A(2), (uint32_t)e.size);
                r = (uintptr_t)s_fname;
            }
            rs_note_call(k, t0, AI(1));
        } else if (k == 20) { /* GetQuota(pnTotalBytes, pnAvailableBytes) */
            if (A(1)) wr64(A(1), 100ull * 1024 * 1024);
            if (A(2)) wr64(A(2), 100ull * 1024 * 1024);
            r = 1;
        } else if (k == 21 || k == 22) { /* IsCloudEnabledForAccount / IsCloudEnabledForApp */
            r = 1;
        }
    }
    if (sret) { wr64(c->rdx, steamid); r = c->rdx; }
    if (!dup) w64_log("[steam] %s -> %#llx%s%llu%s", n, (unsigned long long)r, sret ? " (CSteamID " : "", sret ? (unsigned long long)steamid : 0ull, sret ? ")" : "");
    RET(r);
}

static void make_iface(CPU *c, const char *ver)
{
    if (!steam_fake()) RET(0);
    pthread_mutex_lock(&g_mu);
    for (int i = 0; i < g_nif; i++) if (!strcmp(g_if[i]->ver, ver)) { pthread_mutex_unlock(&g_mu); RET((uintptr_t)&g_if[i]->self_vptr); }
    iface_t *f = calloc(1, sizeof *f);
    snprintf(f->ver, sizeof f->ver, "%s", ver);
    for (int k = 0; k < NMETH; k++) {
        char *nm = malloc(96);
        snprintf(nm, 96, "%s#%d", ver, k);
        f->vtbl[k] = w64_hostfn(nm, method);
    }
    f->self_vptr = (uint64_t)(uintptr_t)f->vtbl;
    if (g_nif < 64) g_if[g_nif++] = f;
    pthread_mutex_unlock(&g_mu);
    w64_log("[steam] interface %s -> fake", ver);
    RET((uintptr_t)&f->self_vptr);
}

static void SteamAPI_InitSafe_(CPU *c) { w64_remote_storage_prewarm("steam-init"); w64_log("[steam] SteamAPI_InitSafe -> %d", steam_fake()); RET(steam_fake() ? 1 : 0); }
static void SteamAPI_Init_(CPU *c) { w64_remote_storage_prewarm("steam-init"); w64_log("[steam] SteamAPI_Init -> %d", steam_fake()); RET(steam_fake() ? 1 : 0); }
static void SteamAPI_InitFlat_(CPU *c)
{
    /* SteamAPI_InitFlat(SteamErrMsg *pOutErrMsg) -> ESteamAPIInitResult (0 = OK, 2 = NoSteamClient) */
    if (A(0)) wr8(A(0), 0);
    w64_remote_storage_prewarm("steam-init");
    w64_log("[steam] SteamAPI_InitFlat -> %s", steam_fake() ? "ok (fake)" : "no client");
    RET(steam_fake() ? 0 : 2);
}
static void SteamAPI_IsSteamRunning_(CPU *c) { RET(steam_fake() ? 1 : 0); }
static void SteamAPI_GetHSteamPipe_(CPU *c) { RET(steam_fake() ? 1 : 0); }
static void Steam_GetHSteamUserCurrent_(CPU *c) { RET(steam_fake() ? 1 : 0); }
static void SteamAPI_GetSteamInstallPath_(CPU *c) { RET((uintptr_t)"C:\\Steam"); }
static void SteamAPI_NoOp_(CPU *c) { RETV(); }
static void SteamAPI_Ret0_(CPU *c) { RET(0); }
static void SteamClient_(CPU *c) { make_iface(c, "SteamClient017"); }
static void SteamInternal_CreateInterface_(CPU *c) { make_iface(c, A(0) ? AS(0) : "SteamClient021"); }
static void SteamInternal_FindOrCreateUserInterface_(CPU *c) { make_iface(c, A(1) ? AS(1) : "?"); }
static void SteamInternal_FindOrCreateGameServerInterface_(CPU *c) { RET(0); }

static const w64_export_t steam_exports[] = {
    { "steam_api64.dll", "SteamAPI_RestartAppIfNecessary", SteamAPI_RestartAppIfNecessary_ },
    { "steam_api64.dll", "SteamInternal_SteamAPI_Init", SteamInternal_SteamAPI_Init_ },
    { "steam_api64.dll", "SteamAPI_InitFlat", SteamAPI_InitFlat_ },
    { "steam_api64.dll", "SteamAPI_Init", SteamAPI_Init_ },
    { "steam_api64.dll", "SteamAPI_InitSafe", SteamAPI_InitSafe_ },
    { "steam_api64.dll", "SteamAPI_ManualDispatch_Init", SteamAPI_NoOp_ },
    { "steam_api64.dll", "SteamAPI_ManualDispatch_RunFrame", SteamAPI_NoOp_ },
    { "steam_api64.dll", "SteamAPI_ManualDispatch_GetNextCallback", SteamAPI_Ret0_ },
    { "steam_api64.dll", "SteamAPI_ManualDispatch_FreeLastCallback", SteamAPI_NoOp_ },
    { "steam_api64.dll", "SteamAPI_ManualDispatch_GetAPICallResult", SteamAPI_Ret0_ },
    { "steam_api64.dll", "SteamAPI_ReleaseCurrentThreadMemory", SteamAPI_NoOp_ },
    { "steam_api64.dll", "SteamAPI_IsSteamRunning", SteamAPI_IsSteamRunning_ },
    { "steam_api64.dll", "SteamAPI_GetHSteamUser", SteamAPI_GetHSteamUser_ },
    { "steam_api64.dll", "SteamAPI_GetHSteamPipe", SteamAPI_GetHSteamPipe_ },
    { "steam_api64.dll", "Steam_GetHSteamUserCurrent", Steam_GetHSteamUserCurrent_ },
    { "steam_api64.dll", "SteamAPI_GetSteamInstallPath", SteamAPI_GetSteamInstallPath_ },
    { "steam_api64.dll", "SteamClient", SteamClient_ },
    { "steam_api64.dll", "SteamAPI_RunCallbacks", SteamAPI_RunCallbacks_ },
    { "steam_api64.dll", "Steam_RunCallbacks", SteamAPI_RunCallbacks_ },
    { "steam_api64.dll", "Steam_RegisterInterfaceFuncs", SteamAPI_NoOp_ },
    { "steam_api64.dll", "SteamAPI_SetBreakpadAppID", SteamAPI_NoOp_ },
    { "steam_api64.dll", "SteamAPI_SetMiniDumpComment", SteamAPI_NoOp_ },
    { "steam_api64.dll", "SteamAPI_SetTryCatchCallbacks", SteamAPI_NoOp_ },
    { "steam_api64.dll", "SteamAPI_UseBreakpadCrashHandler", SteamAPI_NoOp_ },
    { "steam_api64.dll", "SteamAPI_WriteMiniDump", SteamAPI_NoOp_ },
    { "steam_api64.dll", "SteamAPI_Shutdown", SteamAPI_Shutdown_ },
    { "steam_api64.dll", "SteamAPI_RegisterCallback", SteamAPI_RegisterCallback_ },
    { "steam_api64.dll", "SteamAPI_UnregisterCallback", SteamAPI_UnregisterCallback_ },
    { "steam_api64.dll", "SteamAPI_RegisterCallResult", SteamAPI_RegisterCallResult_ },
    { "steam_api64.dll", "SteamAPI_UnregisterCallResult", SteamAPI_UnregisterCallResult_ },
    { "steam_api64.dll", "SteamInternal_ContextInit", SteamInternal_ContextInit_ },
    { "steam_api64.dll", "SteamInternal_CreateInterface", SteamInternal_CreateInterface_ },
    { "steam_api64.dll", "SteamInternal_FindOrCreateUserInterface", SteamInternal_FindOrCreateUserInterface_ },
    { "steam_api64.dll", "SteamInternal_FindOrCreateGameServerInterface", SteamInternal_FindOrCreateGameServerInterface_ },
    { "steam_api64.dll", "SteamGameServer_RunCallbacks", SteamGameServer_RunCallbacks_ },
    { "steam_api64.dll", "SteamGameServer_GetHSteamUser", SteamGameServer_GetHSteamUser_ },
    { "steam_api64.dll", "SteamGameServer_GetHSteamPipe", SteamAPI_Ret0_ },
    { "steam_api64.dll", "SteamGameServer_BSecure", SteamAPI_Ret0_ },
    { "steam_api64.dll", "SteamGameServer_InitSafe", SteamAPI_Ret0_ },
    { "steam_api64.dll", "SteamGameServer_Shutdown", SteamGameServer_Shutdown_ },
    { "steam_api64.dll", "SteamGameServer_GetSteamID", SteamGameServer_GetSteamID_ },
    { "steam_api64.dll", "SteamInternal_GameServer_Init_V2", SteamInternal_GameServer_Init_V2_ },
    { 0 }
};
__attribute__((constructor(102))) static void steam_init(void) { w64_register(steam_exports); }
