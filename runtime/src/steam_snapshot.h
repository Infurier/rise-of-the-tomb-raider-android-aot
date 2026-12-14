/*
 * steam_snapshot.h - one shared ISteamRemoteStorage enumeration snapshot.
 *
 * Device evidence (2026-12-14, CI #28, and an older core-only log): clicking
 * in-game Continue/New Game froze the game for ~5 s with the main thread
 * inside STEAMREMOTESTORAGE_INTERFACE_VERSION014#19
 * (GetFileNameAndSize) and every worker idle. That method, and #18
 * GetFileCount before it, each did mkdir + opendir + readdir (plus a stat
 * for #19) on the Android/media FUSE saves directory, on the main thread,
 * for every single call. Which of those syscalls ate the 5 s is not proven
 * by the log; that the main thread was doing FUSE directory work at click
 * time is.
 *
 * Fix: the directory is scanned ONCE into a snapshot, off the main thread,
 * prewarmed at native startup (long before the menu is reachable) and again
 * at Steam init. #13/#14/#15/#16/#18/#19 all answer from memory.
 *
 * Freshness, honestly:
 *  - Any mutation under the saves dir through this runtime (Win32/CRT/Steam
 *    write/create/delete/rename/mkdir, via w64_save_cache_invalidate_for)
 *    marks the snapshot dirty and kicks an async rescan AT THE MUTATION,
 *    not at the next click. Steam writes/deletes also update the snapshot
 *    in memory immediately.
 *  - A read that finds the snapshot dirty waits at most RS_DIRTY_WAIT_MS
 *    for that already-running rescan, then serves the snapshot and logs it,
 *    so a pathological FUSE scan can never re-freeze a click for seconds.
 *  - A clean snapshot older than RS_TTL_MS is revalidated asynchronously;
 *    the read itself never blocks on it.
 *  - With no snapshot at all (prewarm still running or failed) a read waits
 *    for the in-flight build or builds synchronously and logs it. It never
 *    invents an empty list: an empty snapshot only exists if the directory
 *    really scanned empty.
 * Entries keep the old semantics (every non-dot entry, directories
 * included, stat failure = size/mtime 0 and not "existing"), sorted so an
 * index means the same entry across calls, which rescanning never promised.
 */
#pragma once
#include <dirent.h>
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define RS_TTL_MS 30000
#define RS_DIRTY_WAIT_MS 250

typedef struct {
    char name[256];
    int64_t size;
    int64_t mtime;
    int stat_ok;
} rs_entry_t;

typedef struct {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    char dir[1100];
    rs_entry_t *e;
    int n;
    int valid;          /* a real scan has been installed (may be empty) */
    int dirty;          /* a mutation happened since that scan started */
    int building;       /* a worker (or sync fallback) owns the scan loop */
    int64_t built_ms;
    int64_t stale_log_ms;
    unsigned builds;
    unsigned dirty_gen; /* bumped per mutation; a scan only clears dirty if none landed mid-scan */
    char reason[24];
    void (*logf)(const char *fmt, ...);
} rs_state_t;

#define RS_STATE_INIT { PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, {0}, \
                        NULL, 0, 0, 0, 0, 0, 0, 0, 0, {0}, NULL }

static inline int64_t rs_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static int rs_entry_cmp(const void *a, const void *b)
{
    const rs_entry_t *x = (const rs_entry_t *)a, *y = (const rs_entry_t *)b;
    int c = strcasecmp(x->name, y->name);
    return c ? c : strcmp(x->name, y->name);
}

typedef struct { long mkdir_ms, opendir_ms, readdir_ms, stat_ms, total_ms; int stat_fail; } rs_timing_t;

/* One real directory scan. Returns 1 and a malloc'd sorted entry array
 * (possibly NULL when empty), or 0 if the directory could not be opened. */
static int rs_scan(const char *dir, rs_entry_t **out, int *out_n, rs_timing_t *t)
{
    int64_t t0 = rs_now_ms(), t1;
    memset(t, 0, sizeof *t);
    *out = NULL; *out_n = 0;
    mkdir(dir, 0777);                      /* worker thread only, never a click */
    t1 = rs_now_ms(); t->mkdir_ms = (long)(t1 - t0); t0 = t1;
    DIR *dp = opendir(dir);
    t1 = rs_now_ms(); t->opendir_ms = (long)(t1 - t0); t0 = t1;
    if (!dp) { t->total_ms = t->mkdir_ms + t->opendir_ms; return 0; }
    rs_entry_t *e = NULL;
    int n = 0, cap = 0;
    struct dirent *de;
    while ((de = readdir(dp)) != NULL) {
        if (de->d_name[0] == '.') continue;   /* old #18/#19 semantics */
        if (n == cap) {
            cap = cap ? cap * 2 : 32;
            rs_entry_t *ne = (rs_entry_t *)realloc(e, sizeof *e * (size_t)cap);
            if (!ne) { free(e); closedir(dp); return 0; }
            e = ne;
        }
        memset(&e[n], 0, sizeof e[n]);
        snprintf(e[n].name, sizeof e[n].name, "%s", de->d_name);
        n++;
    }
    closedir(dp);
    t1 = rs_now_ms(); t->readdir_ms = (long)(t1 - t0); t0 = t1;
    for (int i = 0; i < n; i++) {
        char fp[1400];
        struct stat st;
        snprintf(fp, sizeof fp, "%s/%s", dir, e[i].name);
        if (stat(fp, &st) == 0) {
            e[i].size = (int64_t)st.st_size;
            e[i].mtime = (int64_t)st.st_mtime;
            e[i].stat_ok = 1;
        } else t->stat_fail++;
    }
    t1 = rs_now_ms(); t->stat_ms = (long)(t1 - t0);
    if (n > 1) qsort(e, (size_t)n, sizeof *e, rs_entry_cmp);
    t->total_ms = t->mkdir_ms + t->opendir_ms + t->readdir_ms + t->stat_ms;
    *out = e; *out_n = n;
    return 1;
}

/* Scan loop; s->building is already 1 and owned by the caller. Rescans
 * while mutations keep landing, so a write burst costs one extra scan. */
static void rs_run_builds(rs_state_t *s)
{
    for (;;) {
        char dir[1100], reason[24];
        pthread_mutex_lock(&s->mu);
        unsigned gen = s->dirty_gen;
        snprintf(dir, sizeof dir, "%s", s->dir);
        snprintf(reason, sizeof reason, "%s", s->reason[0] ? s->reason : "?");
        pthread_mutex_unlock(&s->mu);
        rs_entry_t *e = NULL;
        int n = 0;
        rs_timing_t t;
        int ok = rs_scan(dir, &e, &n, &t);
        pthread_mutex_lock(&s->mu);
        unsigned build_no = ++s->builds;
        if (ok) {
            free(s->e);
            s->e = e; s->n = n; s->valid = 1; s->built_ms = rs_now_ms();
            if (s->dirty_gen == gen) s->dirty = 0;
        } else {
            s->dirty = 0;   /* logged below; TTL / next mutation retries */
        }
        int again = ok && s->dirty;
        if (!again) s->building = 0;
        pthread_cond_broadcast(&s->cv);
        void (*logf)(const char *, ...) = s->logf;
        int have = s->valid;
        pthread_mutex_unlock(&s->mu);
        if (logf) {
            if (ok)
                logf("[steam] remote-storage-snapshot-v1 build#%u src=%s entries=%d "
                     "mkdir=%ldms opendir=%ldms readdir=%ldms stat=%ldms stat-fail=%d total=%ldms",
                     build_no, reason, n, t.mkdir_ms, t.opendir_ms, t.readdir_ms,
                     t.stat_ms, t.stat_fail, t.total_ms);
            else
                logf("[steam] remote-storage-snapshot-v1 build#%u src=%s FAILED opendir %s "
                     "(mkdir=%ldms opendir=%ldms); %s", build_no, reason, dir,
                     t.mkdir_ms, t.opendir_ms,
                     have ? "keeping previous snapshot" : "no snapshot, reads fall back direct");
        }
        if (!again) return;
    }
}

static void *rs_worker(void *arg) { rs_run_builds((rs_state_t *)arg); return NULL; }

/* Caller holds s->mu. */
static void rs_kick_locked(rs_state_t *s, const char *reason)
{
    if (s->building || !s->dir[0]) return;
    s->building = 1;
    snprintf(s->reason, sizeof s->reason, "%s", reason);
    pthread_t th;
    if (pthread_create(&th, NULL, rs_worker, s) != 0) {
        s->building = 0;
        pthread_cond_broadcast(&s->cv);
        if (s->logf) s->logf("[steam] remote-storage-snapshot-v1 worker spawn FAILED (%s); "
                             "next read builds synchronously", reason);
        return;
    }
    pthread_detach(th);
}

static void rs_configure(rs_state_t *s, const char *dir, void (*logf)(const char *, ...))
{
    pthread_mutex_lock(&s->mu);
    if (!s->dir[0] && dir && *dir) snprintf(s->dir, sizeof s->dir, "%s", dir);
    if (!s->logf) s->logf = logf;
    pthread_mutex_unlock(&s->mu);
}

static void rs_prewarm(rs_state_t *s, const char *reason)
{
    pthread_mutex_lock(&s->mu);
    if (!s->valid) rs_kick_locked(s, reason);
    else if (rs_now_ms() - s->built_ms > RS_TTL_MS) rs_kick_locked(s, "ttl");
    pthread_mutex_unlock(&s->mu);
}

static void rs_mark_dirty(rs_state_t *s)
{
    pthread_mutex_lock(&s->mu);
    s->dirty = 1;
    s->dirty_gen++;
    rs_kick_locked(s, "mutation");   /* rescan starts now, not at the click */
    pthread_mutex_unlock(&s->mu);
}

/* Make a snapshot available for a read. Returns s->valid. See header
 * comment for the exact blocking policy; a valid snapshot can block a
 * read for at most RS_DIRTY_WAIT_MS, and only while a mutation rescan
 * that started earlier is still running. */
static int rs_ensure(rs_state_t *s)
{
    pthread_mutex_lock(&s->mu);
    if (!s->dir[0]) { pthread_mutex_unlock(&s->mu); return 0; }
    while (!s->valid) {
        if (s->building) { pthread_cond_wait(&s->cv, &s->mu); continue; }
        s->building = 1;
        snprintf(s->reason, sizeof s->reason, "%s", "sync-fallback");
        pthread_mutex_unlock(&s->mu);
        rs_run_builds(s);
        pthread_mutex_lock(&s->mu);
        break;   /* valid, or the scan failed and the caller falls back */
    }
    if (s->valid && s->dirty) {
        rs_kick_locked(s, "mutation");
        if (s->building) {
            struct timespec dl;
            clock_gettime(CLOCK_REALTIME, &dl);
            dl.tv_nsec += RS_DIRTY_WAIT_MS * 1000000L;
            if (dl.tv_nsec >= 1000000000L) { dl.tv_sec += dl.tv_nsec / 1000000000L; dl.tv_nsec %= 1000000000L; }
            while (s->dirty && s->building)
                if (pthread_cond_timedwait(&s->cv, &s->mu, &dl) == ETIMEDOUT) break;
        }
        if (s->dirty && s->logf && rs_now_ms() - s->stale_log_ms > 10000) {
            s->stale_log_ms = rs_now_ms();
            void (*logf)(const char *, ...) = s->logf;
            int n = s->n;
            pthread_mutex_unlock(&s->mu);
            logf("[steam] remote-storage-snapshot-v1 rescan still running after %dms; "
                 "serving snapshot (%d entries), click not blocked", RS_DIRTY_WAIT_MS, n);
            return 1;
        }
    } else if (s->valid && rs_now_ms() - s->built_ms > RS_TTL_MS) {
        rs_kick_locked(s, "ttl");    /* async revalidate; this read does not wait */
    }
    int v = s->valid;
    pthread_mutex_unlock(&s->mu);
    return v;
}

static int rs_count(rs_state_t *s)
{
    pthread_mutex_lock(&s->mu);
    int n = s->valid ? s->n : 0;
    pthread_mutex_unlock(&s->mu);
    return n;
}

static int rs_at(rs_state_t *s, int i, rs_entry_t *out)
{
    pthread_mutex_lock(&s->mu);
    int ok = s->valid && i >= 0 && i < s->n;
    if (ok) *out = s->e[i];
    pthread_mutex_unlock(&s->mu);
    return ok;
}

static int rs_find(rs_state_t *s, const char *name, rs_entry_t *out)
{
    pthread_mutex_lock(&s->mu);
    int ok = 0;
    if (s->valid && name)
        for (int i = 0; i < s->n; i++)
            if (!strcasecmp(s->e[i].name, name)) { *out = s->e[i]; ok = 1; break; }
    pthread_mutex_unlock(&s->mu);
    return ok;
}

/* A Steam FileWrite we just performed: the name/size are known, so the
 * snapshot is correct immediately without touching FUSE. The async rescan
 * kicked by the mutation invalidation still reconciles everything. */
static void rs_note_write(rs_state_t *s, const char *name, int64_t size, int64_t mtime)
{
    if (!name || !*name || name[0] == '.') return;
    pthread_mutex_lock(&s->mu);
    if (s->valid) {
        int i;
        for (i = 0; i < s->n; i++) if (!strcasecmp(s->e[i].name, name)) break;
        if (i == s->n) {
            rs_entry_t *ne = (rs_entry_t *)realloc(s->e, sizeof *s->e * (size_t)(s->n + 1));
            if (!ne) { pthread_mutex_unlock(&s->mu); return; }
            s->e = ne;
            memset(&s->e[s->n], 0, sizeof s->e[s->n]);
            snprintf(s->e[s->n].name, sizeof s->e[s->n].name, "%s", name);
            s->n++;
        }
        s->e[i].size = size; s->e[i].mtime = mtime; s->e[i].stat_ok = 1;
        if (s->n > 1) qsort(s->e, (size_t)s->n, sizeof *s->e, rs_entry_cmp);
    }
    pthread_mutex_unlock(&s->mu);
}

static void rs_note_delete(rs_state_t *s, const char *name)
{
    if (!name || !*name) return;
    pthread_mutex_lock(&s->mu);
    if (s->valid)
        for (int i = 0; i < s->n; i++)
            if (!strcasecmp(s->e[i].name, name)) {
                memmove(&s->e[i], &s->e[i + 1], sizeof *s->e * (size_t)(s->n - i - 1));
                s->n--;
                break;
            }
    pthread_mutex_unlock(&s->mu);
}
