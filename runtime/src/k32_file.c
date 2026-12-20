/*
 * k32_file.c - kernel32 files, directories, find, mappings, console handles, paths.
 *
 * Path model: the game sees itself installed at C:\Game (GetModuleFileName,
 * current directory). C:\Game\... maps to w64_gamedir, every other C:\ path to
 * w64_userdir/C/..., and an absolute host path ("/...", which SDL_GetBasePath /
 * SDL_GetPrefPath hand out) is used as is. Lookups fall back to a
 * case-insensitive walk, as NTFS would match.
 */
#define _GNU_SOURCE
#include "w64.h"
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <strings.h>
#include <sys/mman.h>
#include <sys/statvfs.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

char w64_gamedir[1024] = ".";
char w64_userdir[1024] = "./user";
static const char *VGAME = "C:\\Game";
static char g_cwd[1024] = "C:\\Game";
static pthread_mutex_t g_cwd_mu = PTHREAD_MUTEX_INITIALIZER;
static void full_path(const char *in, char *out, size_t cap);

#define INVALID_HANDLE ((uint64_t)-1)
#define ERROR_FILE_NOT_FOUND 2
#define ERROR_PATH_NOT_FOUND 3
#define ERROR_ACCESS_DENIED 5
#define ERROR_INVALID_HANDLE 6
#define ERROR_NO_MORE_FILES 18
#define ERROR_FILE_EXISTS 80
#define ERROR_ALREADY_EXISTS 183
#define ERROR_DIR_NOT_EMPTY 145

/* ------------------------------------------------------------------ paths */
static int ieq_prefix(const char *s, const char *p)
{
    for (; *p; s++, p++) {
        char a = *s, b = *p;
        if (a == '\\') a = '/';
        if (b == '\\') b = '/';
        if (a >= 'A' && a <= 'Z') a += 32;
        if (b >= 'A' && b <= 'Z') b += 32;
        if (a != b) return 0;
    }
    return 1;
}


/* ---- Android/media (FUSE) save listing cache, CENTRAL ----
 * 2026-12-14 slow loading: core-only-v1 finally routed saves to
 * Android/media, but the old SOTTR listing cache only ran inside MSVCP
 * _Fiopen AFTER w64_host_path(). ci_resolve() had already lstat()ed every
 * path component and opendir()ed the FUSE save dir for each missing
 * saveN.dat probe; CreateFile/GetFileAttributes/CRT fopen had no cache at
 * all, only saveN/profile were covered, and save_listing_invalidate() was
 * a no-op. Now: known ROTTR save names under W64_SAVEDIR resolve from one
 * cached listing per directory (SteamID subfolders included), absent
 * probes fail in memory, present names get their real case, refresh 30 s
 * or on any write/create/delete through these paths. */
static unsigned long long g_dat_probes, g_dat_absent;
static int is_save_name(const char *b)
{
    static const char *const names[] = { "profile.dat", "lastauto.dat", "lastcamp.dat",
        "lastbackup.dat", "replay.dat", "colddarkness.dat", "croftmanor.dat" };
    for (size_t i = 0; i < sizeof names / sizeof *names; i++)
        if (!strcasecmp(b, names[i])) return 1;
    if (strncasecmp(b, "save", 4) || !isdigit((unsigned char)b[4])) return 0;
    const char *q = b + 4; while (isdigit((unsigned char)*q)) q++;
    return !strcasecmp(q, ".dat");
}
typedef struct { char dir[1024]; char names[512][64]; int n; int64_t stamp_ms; int missing; } savelist_t;
static savelist_t g_savelists[8];
static pthread_mutex_t g_savelist_mu = PTHREAD_MUTEX_INITIALIZER;
static unsigned long long g_savelist_gen;   /* bumped on every invalidation (TLS memo key) */
static unsigned long long g_path_exact, g_path_miss, g_ci_ok, g_ci_readdirs, g_save_readdirs, g_read_ns;
void w64_save_cache_invalidate(void)
{
    pthread_mutex_lock(&g_savelist_mu);
    for (int i = 0; i < 8; i++) g_savelists[i].stamp_ms = 0;
    pthread_mutex_unlock(&g_savelist_mu);
    __atomic_add_fetch(&g_savelist_gen, 1, __ATOMIC_RELAXED);
}
/* fix-v1: every name-changing mutation now invalidates, not just fopen/
 * CreateFile writes (delete/move/copy/replace/rename/mkdir/Steam left the
 * 30 s listing stale, so a just-written save could probe absent and a
 * deleted one present). Path-scoped: a mutation outside W64_SAVEDIR cannot
 * change a save listing, so it must not force a FUSE readdir either. */
void w64_save_cache_invalidate_for(const char *a, const char *b)
{
    const char *sd = getenv("W64_SAVEDIR");
    if (!sd || !*sd) return;
    size_t sl = strlen(sd);
    const char *ps[2] = { a, b };
    for (int i = 0; i < 2; i++)
        if (ps[i] && !strncmp(ps[i], sd, sl) && (ps[i][sl] == '/' || !ps[i][sl])) {
            w64_save_cache_invalidate();
            /* Steam RemoteStorage snapshot too: rescan starts now,
             * off-thread, not at the next Continue/New Game click. */
            w64_remote_storage_dirty();
            return;
        }
}
void w64_path_stats(unsigned long long *exact, unsigned long long *miss, unsigned long long *ci_ok,
                    unsigned long long *ci_readdirs, unsigned long long *save_readdirs,
                    unsigned long long *read_ms)
{
    *exact = __atomic_load_n(&g_path_exact, __ATOMIC_RELAXED);
    *miss = __atomic_load_n(&g_path_miss, __ATOMIC_RELAXED);
    *ci_ok = __atomic_load_n(&g_ci_ok, __ATOMIC_RELAXED);
    *ci_readdirs = __atomic_load_n(&g_ci_readdirs, __ATOMIC_RELAXED);
    *save_readdirs = __atomic_load_n(&g_save_readdirs, __ATOMIC_RELAXED);
    *read_ms = __atomic_load_n(&g_read_ns, __ATOMIC_RELAXED) / 1000000ull;
}
/* 1 = save file present (basename rewritten to real case), 0 = absent,
 * -1 = not a known save under W64_SAVEDIR. */
static int save_lookup(char *path)
{
    const char *sd = getenv("W64_SAVEDIR");
    if (!sd || !*sd) return -1;
    size_t sl = strlen(sd);
    if (strncmp(path, sd, sl) || (path[sl] != '/' && path[sl])) return -1;
    char *b = strrchr(path, '/'); if (!b) return -1; b++;
    if (!is_save_name(b)) return -1;
    char dir[1024]; size_t dl = (size_t)(b - path - 1);
    if (dl >= sizeof dir) return -1;
    memcpy(dir, path, dl); dir[dl] = 0;
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    int64_t now = (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
    /* fix-v1: the same path is looked up twice back to back (w64_host_path,
     * then w64_save_absent in open_file/attrs/fopen), each taking the mutex
     * and scanning the listing. Memoise the last result per thread for 250 ms,
     * keyed by the invalidation generation so any mutation kills it. The
     * key is the final (real-case) path, which is what the second call sees. */
    static __thread char t_memo[1024];
    static __thread unsigned long long t_memo_gen;
    static __thread int64_t t_memo_ms;
    static __thread int t_memo_present = -1;
    unsigned long long gen = __atomic_load_n(&g_savelist_gen, __ATOMIC_RELAXED);
    if (t_memo_present >= 0 && t_memo_gen == gen && now - t_memo_ms < 250 && !strcmp(t_memo, path)) {
        __atomic_add_fetch(&g_dat_probes, 1, __ATOMIC_RELAXED);
        if (!t_memo_present) __atomic_add_fetch(&g_dat_absent, 1, __ATOMIC_RELAXED);
        return t_memo_present;
    }
    pthread_mutex_lock(&g_savelist_mu);
    savelist_t *L = NULL;
    for (int i = 0; i < 8; i++) if (!strcmp(g_savelists[i].dir, dir)) { L = &g_savelists[i]; break; }
    if (!L) for (int i = 0; i < 8; i++) if (!g_savelists[i].dir[0]) { L = &g_savelists[i]; snprintf(L->dir, sizeof L->dir, "%s", dir); break; }
    if (!L) { pthread_mutex_unlock(&g_savelist_mu); return -1; }
    /* fix-v1: the stamp used to be set BEFORE opendir, so a directory that
     * did not exist yet was cached empty for 30 s -- every save probe in
     * that window answered absent even after the game created the folder.
     * A missing dir now gets a 500 ms negative TTL only (long enough to stop
     * a saveN probe storm re-opening it on FUSE, short enough to recover;
     * mkdir through this runtime invalidates immediately anyway). */
    int refreshed = 0, refresh_n = 0, refresh_missing = 0;
    if (!L->stamp_ms || now - L->stamp_ms > (L->missing ? 500 : 30000)) {
        L->n = 0; L->stamp_ms = now;
        DIR *dp = opendir(dir);
        L->missing = dp == NULL;
        if (dp) { struct dirent *e;
            __atomic_add_fetch(&g_save_readdirs, 1, __ATOMIC_RELAXED);
            while ((e = readdir(dp)) && L->n < 512) snprintf(L->names[L->n++], 64, "%s", e->d_name);
            closedir(dp);
        }
        refreshed = 1; refresh_n = L->n; refresh_missing = L->missing;
    }
    int present = 0;
    for (int i = 0; i < L->n; i++)
        if (!strcasecmp(L->names[i], b)) { snprintf(b, 64, "%s", L->names[i]); present = 1; break; }
    pthread_mutex_unlock(&g_savelist_mu);
    /* logging flushes + logcat: never under the listing mutex */
    if (refreshed)
        w64_log_error("[load] save listing cached %s: %d entries%s", dir, refresh_n,
                      refresh_missing ? " (dir missing, 500ms TTL)" : "");
    snprintf(t_memo, sizeof t_memo, "%s", path);
    t_memo_gen = gen; t_memo_ms = now; t_memo_present = present;
    __atomic_add_fetch(&g_dat_probes, 1, __ATOMIC_RELAXED);
    if (!present) __atomic_add_fetch(&g_dat_absent, 1, __ATOMIC_RELAXED);
    return present;
}
int w64_save_absent(const char *host)
{
    char tmp[1400]; snprintf(tmp, sizeof tmp, "%s", host);
    return save_lookup(tmp) == 0;
}
FILE *w64_fopen_host(const char *host, const char *mode)
{
    if (mode[0] == 'r' && !strchr(mode, '+') && w64_save_absent(host)) { errno = ENOENT; return NULL; }
    FILE *f = fopen(host, mode);
    /* "r+" writes too; it used to skip invalidation */
    if (f && (mode[0] != 'r' || strchr(mode, '+'))) w64_save_cache_invalidate_for(host, NULL);
    return f;
}
void w64_dat_stats(unsigned long long *d, unsigned long long *a)
{ *d = __atomic_load_n(&g_dat_probes, __ATOMIC_RELAXED); *a = __atomic_load_n(&g_dat_absent, __ATOMIC_RELAXED); }

/* resolve each component case-insensitively when the exact path does not exist */
static void ci_resolve(char *p)
{
    struct stat st;
    if (!*p) return;
    if (lstat(p, &st) == 0) { __atomic_add_fetch(&g_path_exact, 1, __ATOMIC_RELAXED); return; }
    __atomic_add_fetch(&g_path_miss, 1, __ATOMIC_RELAXED);
    char out[2048];
    size_t on = 0;
    const char *s = p;
    if (*s == '/') { out[on++] = '/'; s++; }
    out[on] = 0;
    while (*s) {
        const char *e = strchr(s, '/');
        size_t n = e ? (size_t)(e - s) : strlen(s);
        char comp[512];
        if (n >= sizeof comp) return;
        memcpy(comp, s, n); comp[n] = 0;
        char trial[2048];
        snprintf(trial, sizeof trial, "%s%s", out, comp);
        if (lstat(trial, &st) != 0) {
            DIR *d = opendir(on ? out : ".");
            int found = 0;
            if (d) {
                __atomic_add_fetch(&g_ci_readdirs, 1, __ATOMIC_RELAXED);
                struct dirent *de;
                while ((de = readdir(d)))
                    if (!strcasecmp(de->d_name, comp)) { snprintf(comp, sizeof comp, "%s", de->d_name); found = 1; break; }
                closedir(d);
            }
            if (!found) return;     /* leave the original; caller gets ENOENT */
        }
        on += (size_t)snprintf(out + on, sizeof out - on, "%s%s", comp, e ? "/" : "");
        if (!e) break;
        s = e + 1;
    }
    /* A completed walk is not proof of a usable path (the output can
     * still be over-long for the caller's buffer, or have vanished);
     * ci-ok counts only paths verified to exist and fit. */
    if (strlen(out) >= 1024 || lstat(out, &st) != 0) return;
    __atomic_add_fetch(&g_ci_ok, 1, __ATOMIC_RELAXED);
    snprintf(p, 1024, "%s", out);
}

void w64_host_path(const char *win, char *out, size_t cap)
{
    char tmp[1024], norm[1024];
    const char *s = win;
    if (!strncmp(s, "\\\\?\\", 4) || !strncmp(s, "//?/", 4)) s += 4;
    if (s[0] == '/' && s[1] != '/') {
        snprintf(tmp, sizeof tmp, "%s", s);
    } else {
        full_path(s, norm, sizeof norm);
        if (norm[0] == '/') {
            snprintf(tmp, sizeof tmp, "%s", norm);
        } else if (ieq_prefix(norm, "C:\\Users\\Player\\Documents\\Rise of the Tomb Raider")
                   && (norm[49] == 0 || norm[49] == '\\' || norm[49] == '/')
                   && getenv("W64_SAVEDIR") && *getenv("W64_SAVEDIR")) {
            /* Documents saves live in Android/media/<pkg>/saves (accessible,
             * where bundled profile.dat is seeded on app open) */
            /* 49, not 51: 51 was SOTTR's "Shadow of the Tomb Raider"
             * length, so this route NEVER matched ROTTR and saves landed
             * in <userdir>/C/Users/... instead of Android/media saves. */
            snprintf(tmp, sizeof tmp, "%s%s", getenv("W64_SAVEDIR"), norm + 49);
            { static int once; if (!once) { once = 1;
              w64_log("[path] Documents saves -> %s (W64_SAVEDIR)", tmp); } }
        } else if (ieq_prefix(norm, VGAME) && (norm[7] == 0 || norm[7] == '\\' || norm[7] == '/')) {
            snprintf(tmp, sizeof tmp, "%s%s", w64_gamedir, norm + 7);
        } else if (norm[0] && norm[1] == ':') {
            snprintf(tmp, sizeof tmp, "%s/%c%s", w64_userdir, (norm[0] & ~32), norm + 2);
        } else {
            snprintf(tmp, sizeof tmp, "%s/%s", w64_gamedir, norm);
        }
    }
    for (char *p = tmp; *p; p++) if (*p == '\\') *p = '/';
    /* collapse "//" and "/./" */
    char *w = tmp;
    for (char *r = tmp; *r; ) {
        if (r[0] == '/' && r[1] == '/') { r++; continue; }
        if (r[0] == '/' && r[1] == '.' && (r[2] == '/' || !r[2])) { r += 2; continue; }
        *w++ = *r++;
    }
    *w = 0;
    if (save_lookup(tmp) >= 0) { snprintf(out, cap, "%s", tmp); return; } /* FUSE saves: no ci walk */
    ci_resolve(tmp);
    /* Overlay check: any file previously written under C:\Game\... lives in <userdir>/game_overlay/ */
    if (w64_userdir[0] && w64_gamedir[0]) {
        size_t gl = strlen(w64_gamedir);
        if (!strncmp(tmp, w64_gamedir, gl) && (tmp[gl] == '/' || tmp[gl] == 0)) {
            char ov[1400];
            snprintf(ov, sizeof ov, "%s/game_overlay%s", w64_userdir, tmp + gl);
            struct stat ovst;
            if (lstat(ov, &ovst) == 0) {
                snprintf(out, cap, "%s", ov);
                return;
            }
        }
    }
    snprintf(out, cap, "%s", tmp);
}

static void host_path_w(const uint16_t *wn, char *out, size_t cap)
{
    char *u = w16_to_utf8(wn, -1);
    w64_host_path(u, out, cap);
    free(u);
}

static void mkdirs_for(const char *path)
{
    char t[1024];
    snprintf(t, sizeof t, "%s", path);
    for (char *p = t + 1; *p; p++)
        if (*p == '/') { *p = 0; mkdir(t, 0777); *p = '/'; }
}

/* ---- Read-only gamedir / game_overlay mutation guards ----
 * In-place mode reads ROTTR assets straight from /storage/emulated/0 (or SD).
 * Never create, modify, rename, link, or unlink anything inside w64_gamedir. */
static int is_in_gamedir(const char *p)
{
    if (!p || !w64_gamedir[0]) return 0;
    size_t gl = strlen(w64_gamedir);
    while (gl > 1 && w64_gamedir[gl - 1] == '/') gl--;
    return !strncmp(p, w64_gamedir, gl) && (p[gl] == '/' || p[gl] == 0);
}

static int overlay_path_for(const char *src, char *out, size_t cap)
{
    if (!w64_userdir[0] || !is_in_gamedir(src)) return 0;
    size_t gl = strlen(w64_gamedir);
    while (gl > 1 && w64_gamedir[gl - 1] == '/') gl--;
    int n = snprintf(out, cap, "%s/game_overlay%s", w64_userdir, src + gl);
    return n > 0 && (size_t)n < cap;
}

static const char *redirect_write_target(const char *p, char *ov_buf, size_t cap)
{
    if (overlay_path_for(p, ov_buf, cap)) return ov_buf;
    return p;
}

static int copy_file_host(const char *src, const char *dst, int *out_errno)
{
    int in = open(src, O_RDONLY);
    if (in < 0) { if (out_errno) *out_errno = errno; return -1; }
    mkdirs_for(dst);
    int out = open(dst, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0666);
    if (out < 0) { int e = errno; close(in); if (out_errno) *out_errno = e; return -1; }
    char buf[65536];
    ssize_t n;
    int err = 0;
    while ((n = read(in, buf, sizeof buf)) > 0) {
        size_t off = 0;
        while (off < (size_t)n) {
            ssize_t w = write(out, buf + off, (size_t)n - off);
            if (w <= 0) { err = errno ? errno : EIO; break; }
            off += (size_t)w;
        }
        if (err) break;
    }
    if (n < 0 && !err) err = errno;
    close(in);
    if (close(out) != 0 && !err) err = errno;
    if (err) { unlink(dst); if (out_errno) *out_errno = err; return -1; }
    return 0;
}

static int move_file_safe(const char *src, const char *dst, int replace_existing,
                          char *final_dst, size_t final_cap, int *out_errno)
{
    char ov_dst[1400];
    const char *eff_dst = redirect_write_target(dst, ov_dst, sizeof ov_dst);
    if (!replace_existing && access(eff_dst, F_OK) == 0) {
        if (out_errno) *out_errno = EEXIST;
        return -1;
    }
    mkdirs_for(eff_dst);
    int rc;
    if (is_in_gamedir(src)) {
        /* Copy into game_overlay/ and leave the user's original game folder untouched. */
        rc = copy_file_host(src, eff_dst, out_errno);
    } else {
        rc = rename(src, eff_dst);
        if (rc != 0 && out_errno) *out_errno = errno;
    }
    if (rc == 0) {
        w64_save_cache_invalidate_for(src, eff_dst);
        if (final_dst && final_cap) snprintf(final_dst, final_cap, "%s", eff_dst);
    }
    return rc;
}

static int delete_file_safe(const char *p, int is_dir, int *out_errno)
{
    if (is_in_gamedir(p)) {
        /* Never unlink/rmdir inside w64_gamedir; only remove an overlay copy if present. */
        char ov[1400];
        if (overlay_path_for(p, ov, sizeof ov) && access(ov, F_OK) == 0) {
            int rc = is_dir ? rmdir(ov) : unlink(ov);
            if (rc != 0 && out_errno) *out_errno = errno;
            if (rc == 0) w64_save_cache_invalidate_for(ov, NULL);
            return rc;
        }
        return 0;
    }
    int rc = is_dir ? rmdir(p) : unlink(p);
    if (rc != 0 && out_errno) *out_errno = errno;
    if (rc == 0) w64_save_cache_invalidate_for(p, NULL);
    return rc;
}

static uint32_t errno_to_win(int e)
{
    switch (e) {
    case ENOENT: return ERROR_FILE_NOT_FOUND;
    case ENOTDIR: return ERROR_PATH_NOT_FOUND;
    case EACCES: case EPERM: case EROFS: return ERROR_ACCESS_DENIED;
    case EEXIST: return ERROR_FILE_EXISTS;
    case ENOTEMPTY: return ERROR_DIR_NOT_EMPTY;
    }
    return 31; /* ERROR_GEN_FAILURE */
}

/* ------------------------------------------------------------------ file objects */
typedef struct { int fd; int is_dir; int std; char path[1024]; DIR *dirp; } fobj_t;
#define STD_IN  0x00000000F0000010ull
#define STD_OUT 0x00000000F0000014ull
#define STD_ERR 0x00000000F0000018ull

static fobj_t g_std[3] = { { 0, 0, 1, "stdin", NULL }, { 1, 0, 1, "stdout", NULL }, { 2, 0, 1, "stderr", NULL } };

static fobj_t *fobj(uint64_t h)
{
    if (h == STD_IN) return &g_std[0];
    if (h == STD_OUT) return &g_std[1];
    if (h == STD_ERR) return &g_std[2];
    return w64_handle_get(h, H_FILE);
}

static uint64_t ft_from_ts(struct timespec ts) { return 116444736000000000ull + (uint64_t)ts.tv_sec * 10000000ull + (uint64_t)ts.tv_nsec / 100; }

static uint32_t attrs_of(const struct stat *st, const char *name)
{
    uint32_t a = S_ISDIR(st->st_mode) ? 0x10 : 0x80;         /* DIRECTORY : NORMAL */
    if (name) { const char *b = strrchr(name, '/'); b = b ? b + 1 : name; if (b[0] == '.' && b[1] && b[1] != '.') a |= 2; }
    return a;
}

/* re2-wiring-v1: dead settings_defaults/lowmem deleted (a sibling
 * port's settings.txt writer, zero callers; ROTTR graphics are the real
 * registry in rottr_compat.c and are never lowered behind the player). */

static uint64_t open_file(const char *path, uint32_t access, uint32_t disp, uint32_t flags)
{
    size_t pl = strlen(path);
    (void)pl; (void)access;
    if (!strcasecmp(path + (strlen(path) > 4 ? strlen(path) - 4 : 0), "/nul") ) {
        int fd = open("/dev/null", O_RDWR);
        fobj_t *o = calloc(1, sizeof *o); o->fd = fd;
        return w64_handle_new(H_FILE, o);
    }
    if ((disp == 3 || disp == 5) && w64_save_absent(path)) { w64_set_last_error(ERROR_FILE_NOT_FOUND); return INVALID_HANDLE; }
    struct stat st;
    int exists = stat(path, &st) == 0;
    if (exists && S_ISDIR(st.st_mode)) {
        if (!(flags & 0x02000000)) { w64_set_last_error(ERROR_ACCESS_DENIED); return INVALID_HANDLE; }   /* BACKUP_SEMANTICS */
        int fd = open(path, O_RDONLY | O_DIRECTORY);
        if (fd < 0) { w64_set_last_error(errno_to_win(errno)); return INVALID_HANDLE; }
        fobj_t *o = calloc(1, sizeof *o); o->fd = fd; o->is_dir = 1; snprintf(o->path, sizeof o->path, "%s", path);
        return w64_handle_new(H_FILE, o);
    }
    int wr = (access & 0x40000000) || (access & 0x10000000) || (access & 0x2) || (access & 0x4);
    int rd = (access & 0x80000000) || (access & 0x10000000) || (access & 0x1) || !wr;
    int may_create = disp == 1 || disp == 2 || disp == 4;
    char ov_buf[1400];
    if ((wr || may_create) && overlay_path_for(path, ov_buf, sizeof ov_buf)) {
        mkdirs_for(ov_buf);
        /* Copy-on-write if opening an existing read-only game file for in-place modification */
        struct stat ovst;
        if (wr && exists && stat(ov_buf, &ovst) != 0 && disp != 2 && disp != 5) {
            copy_file_host(path, ov_buf, NULL);
        }
        if (wr || !exists) {
            path = ov_buf;
            exists = stat(path, &st) == 0;
        }
    }
    int of = (rd && wr) ? O_RDWR : wr ? O_WRONLY : O_RDONLY;
    switch (disp) {
    case 1: if (exists) { w64_set_last_error(ERROR_FILE_EXISTS); return INVALID_HANDLE; } of |= O_CREAT | O_EXCL; break;
    case 2: of |= O_CREAT | O_TRUNC; break;
    case 3: if (!exists) { w64_set_last_error(ERROR_FILE_NOT_FOUND); return INVALID_HANDLE; } break;
    case 4: of |= O_CREAT; break;
    case 5: if (!exists) { w64_set_last_error(ERROR_FILE_NOT_FOUND); return INVALID_HANDLE; } of |= O_TRUNC; break;
    }
    if (of & O_CREAT) mkdirs_for(path);
    int fd = open(path, of | O_CLOEXEC, 0666);
    if (fd < 0 && (of & O_ACCMODE) == O_RDWR && errno == EACCES) fd = open(path, (of & ~O_ACCMODE) | O_RDONLY | O_CLOEXEC, 0666);
    if (fd < 0) { w64_set_last_error(errno_to_win(errno)); return INVALID_HANDLE; }
    /* O_CREAT with read-only access still creates the name */
    if (wr || ((of & O_CREAT) && !exists)) w64_save_cache_invalidate_for(path, NULL);
    fobj_t *o = calloc(1, sizeof *o); o->fd = fd; snprintf(o->path, sizeof o->path, "%s", path);
    w64_set_last_error(exists && (disp == 2 || disp == 4) ? ERROR_ALREADY_EXISTS : 0);
    if (w64_trace) w64_log("[file] open %s -> fd %d", path, fd);
    return w64_handle_new(H_FILE, o);
}

static void CreateFileW_(CPU *c)
{
    char *u = w16_to_utf8(AW(0), -1);
    char p[1024];
    if (!strcmp(u, "CONOUT$")) { free(u); RET(STD_OUT); }
    if (!strcmp(u, "CONIN$")) { free(u); RET(STD_IN); }
    w64_host_path(u, p, sizeof p);
    uint64_t h = open_file(p, AU(1), AU(4), AU(5));
    w64_note_io("open", p, 0);
    static int ftrace = -1;
    if (ftrace < 0) ftrace = getenv("W64_FILES") != NULL;
    if (ftrace) w64_log("[file] CreateFileW %s acc %#x disp %u -> %#llx", u, AU(1), AU(4), (unsigned long long)h);
    else if (strstr(u, ".dat")) { /* capped: core-only-v1 logged EVERY .dat with fflush+logcat */
        static unsigned dn; unsigned k = __atomic_add_fetch(&dn, 1, __ATOMIC_RELAXED);
        if (k <= 12 || k == 100 || k == 1000 || k == 10000 || k == 100000)
            w64_log_error("[file] .dat #%u CreateFileW %s -> %s disp %u h=%#llx err=%u", k, u, p, AU(4), (unsigned long long)h, w64_get_last_error());
    }
    else if (h == INVALID_HANDLE && w64_trace) w64_log("[file] CreateFileW %s (%s) failed %u", u, p, w64_get_last_error());
    free(u);
    RET(h);
}
static void CreateFileA_(CPU *c)
{
    char p[1024];
    w64_host_path(AS(0), p, sizeof p);
    RET(open_file(p, AU(1), AU(4), AU(5)));
}

/* Overlapped I/O here completes synchronously, but completion must still
 * be delivered every way Windows delivers it: signal OVERLAPPED.hEvent
 * (ROTTR's async file thread waits INFINITE on that event before
 * GetOverlappedResult, so an unsignaled event hangs boot in the
 * DLC/bigfile scan) AND post a completion packet to the I/O completion
 * port the handle was associated with via CreateIoCompletionPort, under
 * the association key - a thread blocked in GetQueuedCompletionStatus(Ex)
 * is otherwise never woken for file I/O. Low bit of hEvent suppresses
 * event signaling (completion-port convention). */
static void ov_complete(uint64_t h, uint64_t ov, ssize_t n)
{
    if (!ov) return;
    wr64(ov, n < 0 ? 0xC0000001ull /* STATUS_UNSUCCESSFUL */ : 0);
    wr64(ov + 8, n < 0 ? 0 : (uint64_t)n);
    uint64_t ev = rd64(ov + 24);
    if (ev && !(ev & 1)) w64_signal_event(ev);
    w64_iocp_post_for_handle(h, n < 0 ? 0 : (uint32_t)n, ov);
}
static void ReadFile_(CPU *c)
{
    fobj_t *o = fobj(A(0));
    if (!o) { w64_set_last_error(ERROR_INVALID_HANDLE); RET(0); }
    uint64_t ov = A(4);
    ssize_t n;
    uint64_t rt0 = w64_now_ns();   /* fix-v1 [load] read-ms: is loading IO-bound or not */
    if (ov) {
        off_t off = (off_t)(rd32(ov + 16) | ((uint64_t)rd32(ov + 20) << 32));
        n = pread(o->fd, AP(1), AU(2), off);
    } else {
        n = read(o->fd, AP(1), AU(2));
    }
    __atomic_add_fetch(&g_read_ns, w64_now_ns() - rt0, __ATOMIC_RELAXED);
    ov_complete(A(0), ov, n);
    w64_note_io("read", o->path, (long long)n);
    { static int io_logged;   /* capped: short/EOF reads around boot scan */
      if (n < (ssize_t)AU(2) && io_logged < 50) { io_logged++;
        w64_log("[io] ReadFile h=%#llx req %u -> %zd ov=%#llx from %#llx",
                (unsigned long long)A(0), AU(2), n, (unsigned long long)ov,
                (unsigned long long)rd64(c->rsp)); } }
    if (n < 0) { w64_set_last_error(errno_to_win(errno)); if (A(3)) wr32(A(3), 0); RET(0); }
    if (A(3)) wr32(A(3), (uint32_t)n);
    if (ov && n == 0 && AU(2)) {
        wr64(ov, 0xC0000011ull);          /* STATUS_END_OF_FILE, for GetOverlappedResult */
        w64_set_last_error(38 /* ERROR_HANDLE_EOF */);
        RET(0);
    }
    RET(1);
}
/* W64_LOGTRAP="text": when the game writes a line containing it (its log file), the guest call
 * stack goes to the runtime log - the first few times. */
static void logtrap(CPU *c, const void *buf, size_t n)
{
    static const char *trap = (const char *)1;
    static int hits;
    if (trap == (const char *)1) trap = getenv("W64_LOGTRAP");
    if (!trap || hits >= 4 || n == 0) return;
    char b[512]; size_t k = n < sizeof b - 1 ? n : sizeof b - 1;
    memcpy(b, buf, k); b[k] = 0;
    if (!strstr(b, trap)) return;
    hits++;
    w64_log("[logtrap] %s", b);
    /* deeper than w64_backtrace: the C# caller sits under Unity's logging and marshalling frames */
    int k2 = 0;
    for (uint64_t p = c->rsp; k2 < 64 && p < c->rsp + 0x40000; p += 8) {
        uint64_t v = rd64(p);
        w64_module_t *m = w64_module_by_va(v);
        if (m && v > m->base + 0x1000) { w64_log("[logtrap]   +%#llx %#llx", (unsigned long long)(p - c->rsp), (unsigned long long)v); k2++; }
    }
}
static void WriteFile_(CPU *c)
{
    fobj_t *o = fobj(A(0));
    if (!o) { w64_set_last_error(ERROR_INVALID_HANDLE); RET(0); }
    logtrap(c, AP(1), AU(2));
    uint64_t ov = A(4);
    ssize_t n;
    if (o->std) {
        if (o->fd == 1 || o->fd == 2) { char b[4096]; size_t k = AU(2) < sizeof b - 1 ? AU(2) : sizeof b - 1; memcpy(b, AP(1), k); b[k] = 0; w64_log("[guest] %s", b); }
        n = AU(2);
    } else if (ov) {
        off_t off = (off_t)(rd32(ov + 16) | ((uint64_t)rd32(ov + 20) << 32));
        n = pwrite(o->fd, AP(1), AU(2), off);
    } else {
        n = write(o->fd, AP(1), AU(2));
    }
    ov_complete(A(0), ov, n);
    w64_note_io("write", o->path, (long long)n);
    if (n < 0) { w64_set_last_error(errno_to_win(errno)); RET(0); }
    if (A(3)) wr32(A(3), (uint32_t)n);
    RET(1);
}
static void SetFilePointer_(CPU *c)
{
    fobj_t *o = fobj(A(0));
    if (!o) RET(0xFFFFFFFFu);
    int64_t d = AI(1);
    if (A(2)) d = (int64_t)(((uint64_t)rd32(A(2)) << 32) | AU(1));
    off_t r = lseek(o->fd, d, AU(3) == 0 ? SEEK_SET : AU(3) == 1 ? SEEK_CUR : SEEK_END);
    if (r < 0) { w64_set_last_error(131); RET(0xFFFFFFFFu); }
    if (A(2)) wr32(A(2), (uint32_t)((uint64_t)r >> 32));
    w64_set_last_error(0);
    RET((uint32_t)r);
}
static void SetFilePointerEx_(CPU *c)
{
    fobj_t *o = fobj(A(0));
    if (!o) RET(0);
    off_t r = lseek(o->fd, (off_t)(int64_t)A(1), AU(3) == 0 ? SEEK_SET : AU(3) == 1 ? SEEK_CUR : SEEK_END);
    if (r < 0) { w64_set_last_error(131); RET(0); }
    if (A(2)) wr64(A(2), (uint64_t)r);
    RET(1);
}
static void GetFileSize_(CPU *c)
{
    fobj_t *o = fobj(A(0));
    struct stat st;
    if (!o || fstat(o->fd, &st)) RET(0xFFFFFFFFu);
    if (A(1)) wr32(A(1), (uint32_t)((uint64_t)st.st_size >> 32));
    RET((uint32_t)st.st_size);
}
static void GetFileSizeEx_(CPU *c)
{
    fobj_t *o = fobj(A(0));
    struct stat st;
    if (!o || fstat(o->fd, &st)) RET(0);
    wr64(A(1), (uint64_t)st.st_size);
    RET(1);
}
static void GetFileType_(CPU *c)
{
    fobj_t *o = fobj(A(0));
    if (!o) RET(0);
    RET(o->std ? 2 /* CHAR */ : 1 /* DISK */);
}
static void SetEndOfFile_(CPU *c)
{
    fobj_t *o = fobj(A(0));
    if (!o) RET(0);
    off_t p = lseek(o->fd, 0, SEEK_CUR);
    RET(ftruncate(o->fd, p) == 0);
}
static void FlushFileBuffers_(CPU *c) { fobj_t *o = fobj(A(0)); if (o && !o->std) fsync(o->fd); RET(1); }
static void GetFileTime_(CPU *c)
{
    fobj_t *o = fobj(A(0));
    struct stat st;
    if (!o || fstat(o->fd, &st)) RET(0);
    if (A(1)) wr64(A(1), ft_from_ts(st.st_ctim));
    if (A(2)) wr64(A(2), ft_from_ts(st.st_atim));
    if (A(3)) wr64(A(3), ft_from_ts(st.st_mtim));
    RET(1);
}
static void GetFileInformationByHandleEx_(CPU *c)
{
    fobj_t *o = fobj(A(0));
    struct stat st;
    if (!o || fstat(o->fd, &st)) { w64_set_last_error(ERROR_INVALID_HANDLE); RET(0); }
    uint32_t cls = AU(1);
    uint8_t *b = AP(2);
    uint32_t n = AU(3);
    memset(b, 0, n);
    if (cls == 0 && n >= 40) {           /* FileBasicInfo */
        uint64_t t;
        t = ft_from_ts(st.st_ctim); memcpy(b, &t, 8);
        t = ft_from_ts(st.st_atim); memcpy(b + 8, &t, 8);
        t = ft_from_ts(st.st_mtim); memcpy(b + 16, &t, 8); memcpy(b + 24, &t, 8);
        uint32_t a = attrs_of(&st, o->path); memcpy(b + 32, &a, 4);
        RET(1);
    }
    if (cls == 1 && n >= 24) {           /* FileStandardInfo */
        uint64_t sz = (uint64_t)st.st_size, al = (sz + 4095) & ~4095ull;
        uint32_t links = (uint32_t)st.st_nlink;
        memcpy(b, &al, 8); memcpy(b + 8, &sz, 8); memcpy(b + 16, &links, 4);
        b[21] = S_ISDIR(st.st_mode);
        RET(1);
    }
    if (cls == 9 && n >= 8) {            /* FileAttributeTagInfo */
        uint32_t a = attrs_of(&st, o->path); memcpy(b, &a, 4);
        RET(1);
    }
    if (cls == 18 && n >= 24) {          /* FileIdInfo */
        uint64_t vs = (uint64_t)st.st_dev, id = (uint64_t)st.st_ino;
        memcpy(b, &vs, 8); memcpy(b + 8, &id, 8);
        RET(1);
    }
    w64_set_last_error(87);
    RET(0);
}
static void SetFileInformationByHandle_(CPU *c)
{
    fobj_t *o = fobj(A(0));
    if (!o) RET(0);
    uint32_t cls = AU(1);
    uint8_t *b = AP(2);
    if (cls == 4 || cls == 21) {         /* FileDispositionInfo(Ex): delete */
        if (b[0] & 1) delete_file_safe(o->path, o->is_dir, NULL);
        RET(1);
    }
    if (cls == 3 || cls == 22) {         /* FileRenameInfo(Ex) */
        uint32_t len; memcpy(&len, b + 16, 4);
        char *u = w16_to_utf8((const uint16_t *)(b + 20), (int)(len / 2));
        char np[1024], final_np[1024];
        w64_host_path(u, np, sizeof np);
        free(u);
        int en = 0;
        if (move_file_safe(o->path, np, (b[0] & 1) != 0, final_np, sizeof final_np, &en)) {
            w64_set_last_error(errno_to_win(en)); RET(0);
        }
        snprintf(o->path, sizeof o->path, "%s", final_np);
        RET(1);
    }
    RET(1);
}

/* ------------------------------------------------------------------ mappings */
typedef struct { int fd; uint64_t size; uint32_t prot; } mapobj_t;
typedef struct { uintptr_t addr; uint64_t len; } view_t;
static view_t *g_views; static int g_nview, g_capview;
static pthread_mutex_t g_view_mu = PTHREAD_MUTEX_INITIALIZER;
static void CreateFileMappingW_(CPU *c)
{
    fobj_t *o = fobj(A(0));
    mapobj_t *m = calloc(1, sizeof *m);
    m->fd = o ? o->fd : -1;
    m->size = ((uint64_t)AU(3) << 32) | AU(4);
    m->prot = AU(2);
    if (m->fd >= 0 && m->size) {
        struct stat st;
        if (!fstat(m->fd, &st) && (uint64_t)st.st_size < m->size && (m->prot & 0x04)) if (ftruncate(m->fd, (off_t)m->size)) {}
    }
    RET(w64_handle_new(H_MAPPING, m));
}
static void MapViewOfFile_(CPU *c)
{
    mapobj_t *m = w64_handle_get(A(0), H_MAPPING);
    if (!m) RET(0);
    uint64_t off = ((uint64_t)AU(2) << 32) | AU(3), n = A(4);
    if (!n) {
        if (m->fd >= 0) { struct stat st; fstat(m->fd, &st); n = (uint64_t)st.st_size - off; }
        else n = m->size;
    }
    int prot = PROT_READ | ((AU(1) & 2) ? PROT_WRITE : 0);
    void *p = m->fd >= 0 ? mmap(NULL, n, prot, (AU(1) & 1) ? MAP_PRIVATE : MAP_SHARED, m->fd, (off_t)off)
                         : mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) RET(0);
    pthread_mutex_lock(&g_view_mu);
    if (g_nview == g_capview) { g_capview = g_capview ? g_capview * 2 : 64; g_views = realloc(g_views, sizeof *g_views * (size_t)g_capview); }
    g_views[g_nview++] = (view_t){ (uintptr_t)p, n };
    pthread_mutex_unlock(&g_view_mu);
    RET((uintptr_t)p);
}
/* views are unmapped for real: Unity maps and unmaps asset data while it loads */
static void UnmapViewOfFile_(CPU *c)
{
    uintptr_t a = (uintptr_t)A(0);
    pthread_mutex_lock(&g_view_mu);
    for (int i = 0; i < g_nview; i++)
        if (g_views[i].addr == a) { munmap((void *)a, g_views[i].len); g_views[i] = g_views[--g_nview]; break; }
    pthread_mutex_unlock(&g_view_mu);
    RET(1);
}
static void FlushViewOfFile_(CPU *c) { RET(1); }

/* ------------------------------------------------------------------ attributes, dirs */
static int fill_attr_data(const char *p, uint8_t *b)
{
    if (w64_save_absent(p)) { errno = ENOENT; return 0; }
    struct stat st;
    if (stat(p, &st)) return 0;
    uint32_t a = attrs_of(&st, p);
    uint64_t t;
    memcpy(b, &a, 4);
    t = ft_from_ts(st.st_ctim); memcpy(b + 4, &t, 8);
    t = ft_from_ts(st.st_atim); memcpy(b + 12, &t, 8);
    t = ft_from_ts(st.st_mtim); memcpy(b + 20, &t, 8);
    uint32_t hi = (uint32_t)((uint64_t)st.st_size >> 32), lo = (uint32_t)st.st_size;
    if (S_ISDIR(st.st_mode)) hi = lo = 0;
    memcpy(b + 28, &hi, 4); memcpy(b + 32, &lo, 4);
    return 1;
}
static void GetFileAttributesW_(CPU *c)
{
    char p[1024]; struct stat st;
    host_path_w(AW(0), p, sizeof p);
    if (w64_save_absent(p)) { w64_set_last_error(ERROR_FILE_NOT_FOUND); RET(0xFFFFFFFFu); }
    if (stat(p, &st)) { w64_set_last_error(errno_to_win(errno)); RET(0xFFFFFFFFu); }
    RET(attrs_of(&st, p));
}
static void GetFileAttributesA_(CPU *c)
{
    char p[1024]; struct stat st;
    w64_host_path(AS(0), p, sizeof p);
    if (w64_save_absent(p)) { w64_set_last_error(ERROR_FILE_NOT_FOUND); RET(0xFFFFFFFFu); }
    if (stat(p, &st)) { w64_set_last_error(errno_to_win(errno)); RET(0xFFFFFFFFu); }
    RET(attrs_of(&st, p));
}
static void GetFileAttributesExW_(CPU *c)
{
    char p[1024];
    host_path_w(AW(0), p, sizeof p);
    if (!fill_attr_data(p, AP(2))) { w64_set_last_error(errno_to_win(errno)); RET(0); }
    RET(1);
}
static void CreateDirectoryW_(CPU *c)
{
    char p[1024], ov[1400];
    host_path_w(AW(0), p, sizeof p);
    struct stat st;
    /* first: report ERROR_ALREADY_EXISTS if it exists in w64_gamedir or overlay */
    if (stat(p, &st) == 0) { w64_set_last_error(ERROR_ALREADY_EXISTS); RET(0); }
    const char *eff = redirect_write_target(p, ov, sizeof ov);
    if (stat(eff, &st) == 0) { w64_set_last_error(ERROR_ALREADY_EXISTS); RET(0); }
    mkdirs_for(eff);
    if (mkdir(eff, 0777)) { w64_set_last_error(errno == EEXIST ? ERROR_ALREADY_EXISTS : errno_to_win(errno)); RET(0); }
    w64_save_cache_invalidate_for(eff, NULL);
    RET(1);
}
static void RemoveDirectoryW_(CPU *c)
{
    char p[1024];
    int en = 0;
    host_path_w(AW(0), p, sizeof p);
    if (delete_file_safe(p, 1, &en)) { w64_set_last_error(errno_to_win(en)); RET(0); }
    RET(1);
}
static void DeleteFileW_(CPU *c)
{
    char p[1024];
    int en = 0;
    host_path_w(AW(0), p, sizeof p);
    if (delete_file_safe(p, 0, &en)) { w64_set_last_error(errno_to_win(en)); RET(0); }
    RET(1);
}
static void DeleteFileA_(CPU *c)
{
    char p[1024];
    int en = 0;
    w64_host_path(AS(0), p, sizeof p);
    if (delete_file_safe(p, 0, &en)) { w64_set_last_error(errno_to_win(en)); RET(0); }
    RET(1);
}
static void MoveFileExW_(CPU *c)
{
    char a[1024], b[1024];
    int en = 0;
    host_path_w(AW(0), a, sizeof a);
    host_path_w(AW(1), b, sizeof b);
    if (move_file_safe(a, b, (AU(2) & 1) != 0, NULL, 0, &en)) { w64_set_last_error(errno_to_win(en)); RET(0); }
    RET(1);
}
static void CopyFileExW_(CPU *c)
{
    char a[1024], b[1024], ov_b[1400];
    host_path_w(AW(0), a, sizeof a);
    host_path_w(AW(1), b, sizeof b);
    const char *dst = redirect_write_target(b, ov_b, sizeof ov_b);
    if ((AU(5) & 1) && access(dst, F_OK) == 0) { w64_set_last_error(ERROR_FILE_EXISTS); RET(0); }
    int en = 0;
    if (copy_file_host(a, dst, &en)) { w64_set_last_error(errno_to_win(en)); RET(0); }
    w64_save_cache_invalidate_for(a, dst);
    RET(1);
}

/* ------------------------------------------------------------------ find */
typedef struct { DIR *d; char dir[1024]; char pat[256]; } findobj_t;

static int wild(const char *p, const char *s)
{
    if (!strcmp(p, "*.*")) return 1;
    for (; *p; p++, s++) {
        if (*p == '*') { for (; *s; s++) if (wild(p + 1, s)) return 1; return wild(p + 1, s); }
        if (!*s) return 0;
        if (*p != '?' && ((*p | 32) != (*s | 32))) return 0;
    }
    return !*s;
}
static int find_fill(findobj_t *f, uint8_t *b)
{
    struct dirent *de;
    while ((de = readdir(f->d))) {
        if (!wild(f->pat, de->d_name)) continue;
        char full[2048];
        snprintf(full, sizeof full, "%s/%s", f->dir, de->d_name);
        memset(b, 0, 592);
        uint8_t ad[36];
        if (!fill_attr_data(full, ad)) continue;
        memcpy(b, ad, 36);
        uint16_t *wn = (uint16_t *)(b + 44);
        utf8_to_w16(de->d_name, wn, 260);
        return 1;
    }
    return 0;
}
static uint64_t find_first(const char *win, uint8_t *data)
{
    char p[1024];
    w64_host_path(win, p, sizeof p);
    findobj_t *f = calloc(1, sizeof *f);
    char *sl = strrchr(p, '/');
    if (sl) { *sl = 0; snprintf(f->dir, sizeof f->dir, "%s", p[0] ? p : "/"); snprintf(f->pat, sizeof f->pat, "%s", sl + 1); }
    else { snprintf(f->dir, sizeof f->dir, "."); snprintf(f->pat, sizeof f->pat, "%s", p); }
    /* the pattern component went through the case resolver too; take it from the original */
    const char *ow = win + strlen(win);
    while (ow > win && ow[-1] != '\\' && ow[-1] != '/') ow--;
    snprintf(f->pat, sizeof f->pat, "%s", ow);
    f->d = opendir(f->dir);
    if (!f->d) { free(f); w64_set_last_error(ERROR_PATH_NOT_FOUND); return INVALID_HANDLE; }
    if (!find_fill(f, data)) { closedir(f->d); free(f); w64_set_last_error(ERROR_FILE_NOT_FOUND); return INVALID_HANDLE; }
    return w64_handle_new(H_FIND, f);
}
static void FindFirstFileExW_(CPU *c) { char *u = w16_to_utf8(AW(0), -1); uint64_t h = find_first(u, AP(2)); free(u); RET(h); }
static void FindFirstFileW_(CPU *c) { char *u = w16_to_utf8(AW(0), -1); uint64_t h = find_first(u, AP(1)); free(u); RET(h); }
static void FindNextFileW_(CPU *c)
{
    findobj_t *f = w64_handle_get(A(0), H_FIND);
    if (!f) RET(0);
    if (!find_fill(f, AP(1))) { w64_set_last_error(ERROR_NO_MORE_FILES); RET(0); }
    RET(1);
}
static void FindClose_(CPU *c)
{
    findobj_t *f = w64_handle_get(A(0), H_FIND);
    if (f) { closedir(f->d); free(f); w64_handle_close(A(0)); }
    RET(1);
}

/* ------------------------------------------------------------------ ntdll directory listing */
/* NtQueryDirectoryFile(handle, event, apc, apcctx, IO_STATUS_BLOCK*, buf, len, class, single,
 * UNICODE_STRING* mask, restart): .NET's FileSystemEnumerator lists directories with it
 * (FileFullDirectoryInformation). Entries 8-byte aligned, linked by NextEntryOffset. */
static int wild_match(const char *p, const char *s)
{
    for (; *p; p++, s++) {
        if (*p == '*') { for (p++; ; s++) { if (wild_match(p, s)) return 1; if (!*s) return 0; } }
        if (!*s) return 0;
        if (*p != '?' && tolower((unsigned char)*p) != tolower((unsigned char)*s)) return 0;
    }
    return !*s;
}
static void NtQueryDirectoryFile_(CPU *c)
{
    fobj_t *o = fobj(A(0));
    uint64_t iosb = A(4), buf = A(5);
    uint32_t len = AU(6), cls = AU(7);
    int single = (uint8_t)A(8), restart = (uint8_t)A(10);
    uint64_t umask = A(9);
    if (!o || !o->is_dir) RET(0xC0000008u);                         /* STATUS_INVALID_HANDLE */
    uint32_t name_off;
    switch (cls) {
    case 1: name_off = 64; break;                                   /* FileDirectoryInformation */
    case 2: name_off = 68; break;                                   /* FileFullDirectoryInformation */
    case 3: name_off = 94; break;                                   /* FileBothDirectoryInformation */
    case 12: name_off = 12; break;                                  /* FileNamesInformation */
    case 37: name_off = 104; break;                                 /* FileIdBothDirectoryInformation */
    case 38: name_off = 80; break;                                  /* FileIdFullDirectoryInformation */
    default: w64_log("[ntdll] NtQueryDirectoryFile class %u not supported", cls); RET(0xC0000003u);
    }
    char mask[512] = "";
    if (umask && rd64(umask + 8)) {
        char *m = w16_to_utf8((const uint16_t *)(uintptr_t)rd64(umask + 8), rd16(umask) / 2);
        snprintf(mask, sizeof mask, "%s", m); free(m);
    }
    int first = !o->dirp;
    if (!o->dirp || restart) { if (o->dirp) closedir(o->dirp); o->dirp = opendir(o->path); }
    if (!o->dirp) RET(0xC0000034u);                                 /* STATUS_OBJECT_NAME_NOT_FOUND */
    uint32_t off = 0, prev = (uint32_t)-1, n = 0;
    for (;;) {
        long pos = telldir(o->dirp);
        struct dirent *de = readdir(o->dirp);
        if (!de) break;
        if (mask[0] && strcmp(mask, "*") && !wild_match(mask, de->d_name)) continue;
        uint16_t wname[520];
        utf8_to_w16(de->d_name, wname, 520);
        uint32_t nl = (uint32_t)w16len(wname) * 2;
        uint32_t need = (name_off + nl + 7) & ~7u;
        if (off + name_off + nl > len) { seekdir(o->dirp, pos); break; }
        char full[2048];
        snprintf(full, sizeof full, "%s/%s", o->path, de->d_name);
        struct stat st;
        if (stat(full, &st)) memset(&st, 0, sizeof st);
        uint64_t e = buf + off;
        memset((void *)(uintptr_t)e, 0, name_off);
        if (cls == 12) { wr32(e + 8, nl); }
        else {
            uint64_t ct = ft_from_ts(st.st_ctim), at = ft_from_ts(st.st_atim), mt = ft_from_ts(st.st_mtim);
            wr64(e + 8, mt); wr64(e + 16, at); wr64(e + 24, mt); wr64(e + 32, ct);
            uint64_t size = S_ISDIR(st.st_mode) ? 0 : (uint64_t)st.st_size;
            wr64(e + 40, size); wr64(e + 48, (size + 4095) & ~4095ull);
            wr32(e + 56, attrs_of(&st, de->d_name)); wr32(e + 60, nl);
            if (cls == 37 || cls == 38) wr64(e + (cls == 38 ? 72 : 96), (uint64_t)st.st_ino);
        }
        memcpy((void *)(uintptr_t)(e + name_off), wname, nl);
        if (prev != (uint32_t)-1) wr32(buf + prev, off - prev);
        prev = off; off += need; n++;
        if (single) break;
    }
    uint32_t status = 0;
    if (!n) status = (first && !mask[0]) ? 0xC000000Fu /* NO_SUCH_FILE */ : 0x80000006u /* NO_MORE_FILES */;
    if (!n && off == 0 && len < name_off + 2) status = 0x80000005u;            /* BUFFER_OVERFLOW */
    if (iosb) { wr64(iosb, status); wr64(iosb + 8, prev == (uint32_t)-1 ? 0 : off); }
    RET(status);
}
/* NtCreateFile(PHANDLE, access, OBJECT_ATTRIBUTES*, IO_STATUS_BLOCK*, allocsize, attrs, share,
 * disposition, options, ea, ealen): .NET opens directories for enumeration with it. NT path
 * "\??\C:\..." (optionally relative to OBJECT_ATTRIBUTES.RootDirectory). */
static void NtCreateFile_(CPU *c)
{
    uint64_t oa = A(2), iosb = A(3);
    uint32_t access = AU(1), disp = (uint32_t)w64_arg(c, 7), opts = (uint32_t)w64_arg(c, 8);
    uint64_t us = rd64(oa + 16), root = rd64(oa + 8);
    if (!us) RET(0xC000000Du);                                       /* STATUS_INVALID_PARAMETER */
    char *u = w16_to_utf8((const uint16_t *)(uintptr_t)rd64(us + 8), rd16(us) / 2);
    char *win = u;
    if (!strncmp(win, "\\??\\", 4) || !strncmp(win, "\\\\?\\", 4)) win += 4;
    char p[1024];
    fobj_t *r = root ? fobj(root) : NULL;
    if (r) snprintf(p, sizeof p, "%s/%s", r->path, win);
    else w64_host_path(win, p, sizeof p);
    for (char *q = p; *q; q++) if (*q == '\\') *q = '/';
    static const uint32_t w32disp[] = { 2, 3, 1, 4, 5, 2 };    /* SUPERSEDE..OVERWRITE_IF -> Win32 */
    uint32_t flags = (opts & 0x1) ? 0x02000000 : 0;               /* FILE_DIRECTORY_FILE: open dirs */
    uint64_t h = open_file(p, access, disp <= 5 ? w32disp[disp] : 3, flags);
    uint32_t st = 0;
    if (h == INVALID_HANDLE) {
        uint32_t e = w64_get_last_error();
        st = e == 2 ? 0xC0000034u : e == 3 ? 0xC000003Au : e == 5 ? 0xC0000022u : e == 80 ? 0xC0000035u : 0xC0000001u;
    } else if ((opts & 0x1) && !fobj(h)->is_dir) {                /* wanted a directory */
        fobj_t *o = fobj(h); close(o->fd); free(o); w64_handle_close(h); h = 0; st = 0xC0000103u;  /* NOT_A_DIRECTORY */
    }
    if (st == 0) wr64(A(0), h);
    if (iosb) { wr64(iosb, st); wr64(iosb + 8, st ? 0 : 1 /* FILE_OPENED */); }
    if (w64_trace || st) w64_log("[ntdll] NtCreateFile %s (%s) -> %#x", u, p, st);
    free(u);
    RET(st);
}
static void NtClose_(CPU *c)
{
    uint64_t h = A(0);
    fobj_t *o = w64_handle_get(h, H_FILE);
    if (o) { if (o->dirp) closedir(o->dirp); close(o->fd); free(o); w64_handle_close(h); RET(0); }
    if (w64_handle_type(h) != H_FREE) w64_handle_close(h);
    RET(0);
}
static void RtlNtStatusToDosError_(CPU *c)
{
    uint32_t s = AU(0);
    switch (s) {
    case 0: RET(0);
    case 0x80000006u: RET(18);              /* ERROR_NO_MORE_FILES */
    case 0xC000000Fu: case 0xC0000034u: RET(2);
    case 0xC000003Au: RET(3);
    case 0xC0000022u: RET(5);
    case 0xC0000008u: RET(6);
    case 0x80000005u: RET(234);
    case 0xC0000003u: RET(87);              /* ERROR_INVALID_PARAMETER */
    case 0xC0000004u: RET(122);             /* ERROR_INSUFFICIENT_BUFFER */
    case 0xC0000010u: RET(1);               /* ERROR_INVALID_FUNCTION */
    case 0xC0000035u: RET(183);             /* ERROR_ALREADY_EXISTS */
    case 0xC0000275u: RET(4390);            /* ERROR_NOT_A_REPARSE_POINT */
    }
    RET(317);                               /* ERROR_MR_MID_NOT_FOUND */
}

/* libuv (statically linked in ROTTR) resolves these ntdll entry points in
 * uv__winapi_init and aborts the process (uv_fatal_error -> *(char*)0) if
 * any is missing: NtDeviceIoControlFile was the first NULL, error 127.
 * Implement the file-information classes libuv actually uses (fstat/stat,
 * utime, unlink-on-close, rename, statfs, readlink, cpu_info) for real. */
static uint32_t nt_iosb(uint64_t iosb, uint32_t st, uint64_t info)
{
    if (iosb) { wr64(iosb, st); wr64(iosb + 8, info); }
    return st;
}
static void nt_basic(uint8_t *b, const struct stat *st, const char *path)
{
    uint64_t t;
    t = ft_from_ts(st->st_ctim); memcpy(b, &t, 8);
    t = ft_from_ts(st->st_atim); memcpy(b + 8, &t, 8);
    t = ft_from_ts(st->st_mtim); memcpy(b + 16, &t, 8); memcpy(b + 24, &t, 8);
    uint32_t a = attrs_of(st, path); memcpy(b + 32, &a, 4); memset(b + 36, 0, 4);
}
static void nt_standard(uint8_t *b, const struct stat *st)
{
    uint64_t sz = S_ISDIR(st->st_mode) ? 0 : (uint64_t)st->st_size;
    uint64_t al = (sz + 4095) & ~4095ull;
    uint32_t links = (uint32_t)st->st_nlink;
    memcpy(b, &al, 8); memcpy(b + 8, &sz, 8); memcpy(b + 16, &links, 4);
    b[20] = 0; b[21] = S_ISDIR(st->st_mode); b[22] = b[23] = 0;
}
static void NtQueryInformationFile_(CPU *c)
{
    fobj_t *o = fobj(A(0));
    uint64_t iosb = A(1), buf = A(2);
    uint32_t len = AU(3), cls = AU(4);
    struct stat st;
    if (!o || o->std || fstat(o->fd, &st)) RET(nt_iosb(iosb, 0xC0000008u, 0));
    uint8_t *b = (uint8_t *)(uintptr_t)buf;
    uint32_t need = 0;
    switch (cls) {
    case 4: need = 40; if (len >= need) nt_basic(b, &st, o->path); break;
    case 5: need = 24; if (len >= need) nt_standard(b, &st); break;
    case 6: need = 8; if (len >= need) { uint64_t id = (uint64_t)st.st_ino; memcpy(b, &id, 8); } break;
    case 7: case 8: case 16: case 17: need = 4; if (len >= need) memset(b, 0, 4); break;
    case 9: {                                   /* FileNameInformation */
        char win[1200];
        size_t gl = strlen(w64_gamedir);
        if (!strncmp(o->path, w64_gamedir, gl)) snprintf(win, sizeof win, "\\Game%s", o->path + gl);
        else snprintf(win, sizeof win, "%s", o->path);
        for (char *q = win; *q; q++) if (*q == '/') *q = '\\';
        uint16_t wn[1200]; utf8_to_w16(win, wn, 1200);
        uint32_t nl = (uint32_t)w16len(wn) * 2;
        need = 4 + nl;
        if (len >= 4) { memcpy(b, &nl, 4); uint32_t cp = len - 4 < nl ? len - 4 : nl; memcpy(b + 4, wn, cp); }
        if (len < need) RET(nt_iosb(iosb, 0x80000005u, need));   /* BUFFER_OVERFLOW, name truncated */
        break; }
    case 14: need = 8; if (len >= need) { uint64_t pos = (uint64_t)lseek(o->fd, 0, SEEK_CUR); memcpy(b, &pos, 8); } break;
    case 18: need = 100;                        /* FileAllInformation */
        if (len >= need) {
            memset(b, 0, need); nt_basic(b, &st, o->path); nt_standard(b + 40, &st);
            uint64_t id = (uint64_t)st.st_ino; memcpy(b + 64, &id, 8);
            uint64_t pos = (uint64_t)lseek(o->fd, 0, SEEK_CUR); memcpy(b + 80, &pos, 8);
        } break;
    case 34: need = 56;                         /* FileNetworkOpenInformation */
        if (len >= need) {
            memset(b, 0, need); nt_basic(b, &st, o->path);
            uint64_t sz = S_ISDIR(st.st_mode) ? 0 : (uint64_t)st.st_size, al = (sz + 4095) & ~4095ull;
            memcpy(b + 32, &al, 8); memcpy(b + 40, &sz, 8);
            uint32_t a = attrs_of(&st, o->path); memcpy(b + 48, &a, 4);
        } break;
    case 35: need = 8; if (len >= need) { memset(b, 0, 8); uint32_t a = attrs_of(&st, o->path); memcpy(b, &a, 4); } break;
    default:
        w64_log("[ntdll] NtQueryInformationFile class %u not supported", cls);
        RET(nt_iosb(iosb, 0xC0000003u, 0));     /* STATUS_INVALID_INFO_CLASS */
    }
    if (len < need) RET(nt_iosb(iosb, 0xC0000004u, need));      /* STATUS_INFO_LENGTH_MISMATCH */
    RET(nt_iosb(iosb, 0, need));
}
static void NtSetInformationFile_(CPU *c)
{
    fobj_t *o = fobj(A(0));
    uint64_t iosb = A(1), buf = A(2);
    uint32_t len = AU(3), cls = AU(4);
    if (!o || o->std) RET(nt_iosb(iosb, 0xC0000008u, 0));
    uint8_t *b = (uint8_t *)(uintptr_t)buf;
    switch (cls) {
    case 4: {                                   /* FileBasicInformation: times */
        if (len < 40) RET(nt_iosb(iosb, 0xC0000004u, 0));
        struct stat st; if (fstat(o->fd, &st)) RET(nt_iosb(iosb, 0xC0000001u, 0));
        struct timespec ts[2] = { st.st_atim, st.st_mtim };
        int64_t at, mt; memcpy(&at, b + 8, 8); memcpy(&mt, b + 16, 8);
        /* NT: 0 = leave unchanged, -1/-2 = suppress/restore updates */
        if (at > 0) { int64_t s = (at - 116444736000000000ll) / 10000000ll;
                      ts[0].tv_sec = (time_t)s; ts[0].tv_nsec = (long)((at - 116444736000000000ll - s * 10000000ll) * 100); }
        if (mt > 0) { int64_t s = (mt - 116444736000000000ll) / 10000000ll;
                      ts[1].tv_sec = (time_t)s; ts[1].tv_nsec = (long)((mt - 116444736000000000ll - s * 10000000ll) * 100); }
        RET(nt_iosb(iosb, futimens(o->fd, ts) ? 0xC0000001u : 0, 0)); }
    case 10: case 11: {                         /* FileRename/LinkInformation */
        if (len < 20) RET(nt_iosb(iosb, 0xC0000004u, 0));
        uint32_t nl; memcpy(&nl, b + 16, 4);
        char *u = w16_to_utf8((const uint16_t *)(b + 20), (int)(nl / 2));
        char dst[1024], final_dst[1024], ov_dst[1400];
        uint64_t root; memcpy(&root, b + 8, 8);
        fobj_t *r = root ? fobj(root) : NULL;
        if (r) snprintf(dst, sizeof dst, "%s/%s", r->path, u);
        else w64_host_path(u, dst, sizeof dst);
        for (char *q = dst; *q; q++) if (*q == '\\') *q = '/';
        int rc, en = 0;
        if (cls == 10) {
            rc = move_file_safe(o->path, dst, (b[0] & 1) != 0, final_dst, sizeof final_dst, &en);
            if (rc == 0) snprintf(o->path, sizeof o->path, "%s", final_dst);
        } else {
            const char *eff_dst = redirect_write_target(dst, ov_dst, sizeof ov_dst);
            mkdirs_for(eff_dst);
            rc = is_in_gamedir(o->path) ? copy_file_host(o->path, eff_dst, &en) : link(o->path, eff_dst);
            if (rc != 0 && !en) en = errno;
            if (rc == 0) w64_save_cache_invalidate_for(o->path, eff_dst);
        }
        free(u);
        RET(nt_iosb(iosb, rc ? (en == EEXIST ? 0xC0000035u : 0xC0000001u) : 0, 0)); }
    case 13:                                    /* FileDispositionInformation */
        if (len >= 1 && b[0]) delete_file_safe(o->path, o->is_dir, NULL);
        RET(nt_iosb(iosb, 0, 0));
    case 14: {                                  /* FilePositionInformation */
        if (len < 8) RET(nt_iosb(iosb, 0xC0000004u, 0));
        int64_t pos; memcpy(&pos, b, 8);
        RET(nt_iosb(iosb, lseek(o->fd, (off_t)pos, SEEK_SET) < 0 ? 0xC0000001u : 0, 0)); }
    case 19: case 20: {                         /* Allocation / EndOfFile */
        if (len < 8) RET(nt_iosb(iosb, 0xC0000004u, 0));
        int64_t sz; memcpy(&sz, b, 8);
        RET(nt_iosb(iosb, ftruncate(o->fd, (off_t)sz) ? 0xC0000001u : 0, 0)); }
    default:
        w64_log("[ntdll] NtSetInformationFile class %u not supported", cls);
        RET(nt_iosb(iosb, 0xC0000003u, 0));
    }
}
static void NtQueryVolumeInformationFile_(CPU *c)
{
    fobj_t *o = fobj(A(0));
    uint64_t iosb = A(1);
    uint32_t len = AU(3), cls = AU(4);
    uint8_t *b = AP(2);
    if (!o) RET(nt_iosb(iosb, 0xC0000008u, 0));
    struct statvfs v;
    memset(&v, 0, sizeof v);
    statvfs(o->std ? "/" : o->path, &v);
    uint32_t need = 0;
    switch (cls) {
    case 1: {                                   /* FileFsVolumeInformation */
        const char *label = "ROTTR";
        uint16_t wl[64]; utf8_to_w16(label, wl, 64);
        uint32_t ll = (uint32_t)w16len(wl) * 2;
        need = 18 + ll;
        if (len >= 18) { memset(b, 0, 18); uint32_t serial = 0x534F5454u, l = ll;
                         memcpy(b + 8, &serial, 4); memcpy(b + 12, &l, 4);
                         uint32_t cp = len - 18 < ll ? len - 18 : ll; memcpy(b + 18, wl, cp); }
        if (len < need) RET(nt_iosb(iosb, 0x80000005u, need));
        break; }
    case 3: case 7: {                           /* FileFsSize / FullSize */
        need = cls == 3 ? 24 : 32;
        if (len >= need) {
            uint64_t unit = v.f_frsize ? v.f_frsize : 4096;
            uint64_t total = (uint64_t)v.f_blocks, avail = (uint64_t)v.f_bavail, freeu = (uint64_t)v.f_bfree;
            uint32_t spu = 1, bps = (uint32_t)unit;
            memset(b, 0, need); memcpy(b, &total, 8);
            if (cls == 3) { memcpy(b + 8, &avail, 8); memcpy(b + 16, &spu, 4); memcpy(b + 20, &bps, 4); }
            else { memcpy(b + 8, &avail, 8); memcpy(b + 16, &freeu, 8); memcpy(b + 24, &spu, 4); memcpy(b + 28, &bps, 4); }
        } break; }
    case 4: need = 8; if (len >= need) { uint32_t t = 7 /* FILE_DEVICE_DISK */, ch = 0;
                                         memcpy(b, &t, 4); memcpy(b + 4, &ch, 4); } break;
    case 5: {                                   /* FileFsAttributeInformation */
        uint16_t wn[64]; utf8_to_w16("NTFS", wn, 64);
        uint32_t nl = (uint32_t)w16len(wn) * 2;
        need = 12 + nl;
        if (len >= 12) { uint32_t at = 0x000700FFu /* case-preserved, unicode, ACLs, compression... */, mc = 255;
                         memcpy(b, &at, 4); memcpy(b + 4, &mc, 4); memcpy(b + 8, &nl, 4);
                         uint32_t cp = len - 12 < nl ? len - 12 : nl; memcpy(b + 12, wn, cp); }
        if (len < need) RET(nt_iosb(iosb, 0x80000005u, need));
        break; }
    default:
        w64_log("[ntdll] NtQueryVolumeInformationFile class %u not supported", cls);
        RET(nt_iosb(iosb, 0xC0000003u, 0));
    }
    if (len < need) RET(nt_iosb(iosb, 0xC0000004u, need));
    RET(nt_iosb(iosb, 0, need));
}
static void NtDeviceIoControlFile_(CPU *c)
{
    uint64_t iosb = A(4);
    uint32_t code = AU(5);
    /* FSCTL_GET_REPARSE_POINT: our files are never reparse points, which is
     * the honest answer libuv's readlink expects for a regular file. */
    if (code == 0x000900A8u) RET(nt_iosb(iosb, 0xC0000275u, 0));  /* STATUS_NOT_A_REPARSE_POINT */
    w64_log("[ntdll] NtDeviceIoControlFile code %#x not supported", code);
    RET(nt_iosb(iosb, 0xC0000010u, 0));         /* STATUS_INVALID_DEVICE_REQUEST */
}
static void NtQuerySystemInformation_(CPU *c)
{
    uint32_t cls = AU(0), len = AU(2);
    uint8_t *b = AP(1);
    long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
    if (ncpu < 1) ncpu = 1;
    if (cls == 0) {                             /* SystemBasicInformation */
        if (len < 64) { if (A(3)) wr32(A(3), 64); RET(0xC0000004u); }
        memset(b, 0, 64);
        uint32_t page = 4096, gran = 65536, n = (uint32_t)ncpu;
        memcpy(b + 8, &page, 4); memcpy(b + 12, &gran, 4);
        uint64_t lo = 0x10000, hi = 0x7FFFFFFEFFFFull, mask = ncpu >= 64 ? ~0ull : ((1ull << ncpu) - 1);
        memcpy(b + 16, &lo, 8); memcpy(b + 24, &hi, 8); memcpy(b + 32, &mask, 8);
        b[40] = (uint8_t)n;
        if (A(3)) wr32(A(3), 64);
        RET(0);
    }
    if (cls == 8) {                             /* SystemProcessorPerformanceInformation (libuv cpu_info) */
        uint32_t need = (uint32_t)ncpu * 48;
        if (len < need) { if (A(3)) wr32(A(3), need); RET(0xC0000004u); }
        memset(b, 0, need);
        struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
        uint64_t up = ((uint64_t)ts.tv_sec * 10000000ull + (uint64_t)ts.tv_nsec / 100) / (uint64_t)ncpu;
        for (long i = 0; i < ncpu; i++) {
            uint64_t idle = up / 2, user = up / 4, kern = up - idle - user;
            memcpy(b + i * 48, &idle, 8); memcpy(b + i * 48 + 8, &user, 8); memcpy(b + i * 48 + 16, &kern, 8);
        }
        if (A(3)) wr32(A(3), need);
        RET(0);
    }
    if (cls == 3) {                             /* SystemTimeOfDayInformation */
        if (len < 48) { if (A(3)) wr32(A(3), 48); RET(0xC0000004u); }
        memset(b, 0, 48);
        struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
        uint64_t now = ft_from_ts(ts);
        memcpy(b, &now, 8); memcpy(b + 8, &now, 8);
        if (A(3)) wr32(A(3), 48);
        RET(0);
    }
    w64_log("[ntdll] NtQuerySystemInformation class %u not supported", cls);
    if (A(3)) wr32(A(3), 0);
    RET(0xC0000003u);
}
/* libuv optional kernel32/powrprof symbols: present-but-honest beats absent
 * (absent disables IOCP completion-mode optimisation / suspend handling). */
static void SetFileCompletionNotificationModes_(CPU *c) { (void)c; RET(1); }
static void CancelSynchronousIo_(CPU *c) { (void)c; RET(1); }
static void PowerRegisterSuspendResumeNotification_(CPU *c)
{
    if (A(2)) wr64(A(2), 0x504F5752ull);        /* fake HPOWERNOTIFY, never fires */
    RET(0);                                     /* ERROR_SUCCESS */
}
static void GetFinalPathNameByHandleW_(CPU *c)
{
    fobj_t *o = fobj(A(0));
    uint32_t cap = AU(2), flags = AU(3);
    if (!o || o->std) { w64_set_last_error(ERROR_INVALID_HANDLE); RET(0); }
    char win[1200];
    size_t gl = strlen(w64_gamedir), ul = strlen(w64_userdir);
    if (!strncmp(o->path, w64_gamedir, gl)) snprintf(win, sizeof win, "C:\\Game%s", o->path + gl);
    else if (!strncmp(o->path, w64_userdir, ul) && o->path[ul] == '/' && o->path[ul + 2] == '/')
        snprintf(win, sizeof win, "%c:%s", o->path[ul + 1], o->path + ul + 2);
    else snprintf(win, sizeof win, "C:\\Game\\%s", o->path);
    for (char *q = win; *q; q++) if (*q == '/') *q = '\\';
    char full[1300];
    if (flags & 4) snprintf(full, sizeof full, "%s", win + 2);          /* VOLUME_NAME_NONE */
    else snprintf(full, sizeof full, "\\\\?\\%s", win);
    int need = utf8_to_w16(full, NULL, 0);      /* includes NUL */
    if (!cap || cap < (uint32_t)need) RET(need);
    utf8_to_w16(full, (uint16_t *)AP(1), (int)cap);
    RET(need - 1);
}

/* ------------------------------------------------------------------ CloseHandle */
/* Duplicated file/mapping handles share one object (DuplicateHandle in
 * k32_sync.c): refcount those objects here so closing one handle does not
 * close the fd / free the object out from under the other. Entries exist
 * only for objects that have been duplicated; refs counts live handles. */
typedef struct { void *obj; int refs; } dupref_t;
static dupref_t *g_duprefs;
static int g_nduprefs, g_capduprefs;
static pthread_mutex_t g_dupref_mu = PTHREAD_MUTEX_INITIALIZER;
void w64_dup_obj_ref(void *obj)
{
    pthread_mutex_lock(&g_dupref_mu);
    for (int i = 0; i < g_nduprefs; i++)
        if (g_duprefs[i].obj == obj) { g_duprefs[i].refs++; pthread_mutex_unlock(&g_dupref_mu); return; }
    if (g_nduprefs == g_capduprefs) {
        g_capduprefs = g_capduprefs ? g_capduprefs * 2 : 32;
        g_duprefs = realloc(g_duprefs, sizeof *g_duprefs * (size_t)g_capduprefs);
    }
    g_duprefs[g_nduprefs].obj = obj;
    g_duprefs[g_nduprefs].refs = 2;       /* original + the new duplicate */
    g_nduprefs++;
    pthread_mutex_unlock(&g_dupref_mu);
}
int w64_release_obj_ref(void *obj)
{
    int last = 1;
    pthread_mutex_lock(&g_dupref_mu);
    for (int i = 0; i < g_nduprefs; i++)
        if (g_duprefs[i].obj == obj) {
            if (--g_duprefs[i].refs > 0) last = 0;         /* other handles still reference it */
            else g_duprefs[i] = g_duprefs[--g_nduprefs];
            break;
        }
    pthread_mutex_unlock(&g_dupref_mu);
    return last;
}
int w64_close_waitable(uint64_t h);
static void CloseHandle_(CPU *c)
{
    uint64_t h = A(0);
    /* Handle values are recycled (first free slot), so a stale IOCP
     * association must not survive into the next object with this value. */
    w64_iocp_forget_handle(h);
    fobj_t *o = w64_handle_get(h, H_FILE);
    if (o) {
        if (w64_release_obj_ref(o)) { if (o->dirp) closedir(o->dirp); close(o->fd); free(o); }
        w64_handle_close(h);
        RET(1);
    }
    mapobj_t *m = w64_handle_get(h, H_MAPPING);
    if (m) { if (w64_release_obj_ref(m)) free(m); w64_handle_close(h); RET(1); }
    if (w64_close_waitable(h)) RET(1);
    if (w64_handle_type(h) != H_FREE) { w64_handle_close(h); RET(1); }
    RET(1);
}

/* ------------------------------------------------------------------ paths & dirs */
static uint16_t g_cwd_w[260];
static int put_w(uint64_t buf, uint32_t cap, const char *s)
{
    int need = utf8_to_w16(s, NULL, 0);
    if ((uint32_t)need > cap) return need;
    utf8_to_w16(s, (uint16_t *)(uintptr_t)buf, (int)cap);
    return need - 1;
}
static int put_a(uint64_t buf, uint32_t cap, const char *s)
{
    size_t n = strlen(s);
    if (n + 1 > cap) return (int)n + 1;
    memcpy((void *)(uintptr_t)buf, s, n + 1);
    return (int)n;
}
static void GetCurrentDirectoryW_(CPU *c)
{
    (void)g_cwd_w;
    char cur[1024];
    pthread_mutex_lock(&g_cwd_mu);
    snprintf(cur, sizeof cur, "%s", g_cwd);
    pthread_mutex_unlock(&g_cwd_mu);
    RET(put_w(A(1), AU(0), cur));
}
static void GetCurrentDirectoryA_(CPU *c)
{
    char cur[1024];
    pthread_mutex_lock(&g_cwd_mu);
    snprintf(cur, sizeof cur, "%s", g_cwd);
    pthread_mutex_unlock(&g_cwd_mu);
    RET(put_a(A(1), AU(0), cur));
}
static int set_cwd_utf8(const char *in)
{
    if (!in || !*in) return 0;
    char norm[1024];
    full_path(in, norm, sizeof norm);
    size_t l = strlen(norm);
    while (l > 3 && (norm[l - 1] == '\\' || norm[l - 1] == '/')) norm[--l] = 0;
    pthread_mutex_lock(&g_cwd_mu);
    snprintf(g_cwd, sizeof g_cwd, "%s", norm);
    pthread_mutex_unlock(&g_cwd_mu);
    return 1;
}
static void SetCurrentDirectoryW_(CPU *c)
{
    char *u = w16_to_utf8(AW(0), -1);
    int ok = set_cwd_utf8(u);
    free(u);
    RET(ok);
}
static void SetCurrentDirectoryA_(CPU *c) { RET(set_cwd_utf8(AS(0))); }
static void GetTempPathW_(CPU *c) { RET(put_w(A(1), AU(0), "C:\\Temp\\")); }
static void GetTempPathA_(CPU *c) { RET(put_a(A(1), AU(0), "C:\\Temp\\")); }

static void full_path(const char *in, char *out, size_t cap)
{
    char t[1024];
    if (in[0] && in[1] == ':') snprintf(t, sizeof t, "%s", in);
    else if (in[0] == '\\' || in[0] == '/') {
        if (in[0] == '/' && in[1] != '/') snprintf(t, sizeof t, "%s", in);     /* host absolute */
        else snprintf(t, sizeof t, "C:%s", in);
    } else {
        pthread_mutex_lock(&g_cwd_mu);
        snprintf(t, sizeof t, "%s\\%s", g_cwd, in);
        pthread_mutex_unlock(&g_cwd_mu);
    }
    /* normalise separators (keep host paths with '/') and resolve . and .. */
    int host = t[0] == '/';
    char *parts[256]; int np = 0;
    char buf[1024]; snprintf(buf, sizeof buf, "%s", host ? t + 1 : t + 3);
    char *save = NULL;
    for (char *s = strtok_r(buf, "\\/", &save); s; s = strtok_r(NULL, "\\/", &save)) {
        if (!strcmp(s, ".")) continue;
        if (!strcmp(s, "..")) { if (np) np--; continue; }
        if (np < 256) parts[np++] = s;
    }
    size_t o = 0;
    if (host) o += (size_t)snprintf(out + o, cap - o, "/");
    else o += (size_t)snprintf(out + o, cap - o, "%c:\\", t[0]);
    for (int i = 0; i < np && o < cap; i++) o += (size_t)snprintf(out + o, cap - o, "%s%s", parts[i], i + 1 < np ? (host ? "/" : "\\") : "");
    size_t l = strlen(in);
    if (l && (in[l - 1] == '\\' || in[l - 1] == '/') && o + 1 < cap && np) { out[o++] = host ? '/' : '\\'; out[o] = 0; }
}
static void GetFullPathNameW_(CPU *c)
{
    char *u = w16_to_utf8(AW(0), -1);
    char o[1024];
    full_path(u, o, sizeof o);
    free(u);
    int r = put_w(A(2), AU(1), o);
    if (A(3) && r < (int)AU(1)) {
        uint16_t *w = (uint16_t *)AP(2);
        int last = -1;
        for (int i = 0; w[i]; i++) if (w[i] == '\\' || w[i] == '/') last = i;
        wr64(A(3), w[last + 1] ? A(2) + 2 * (uint64_t)(last + 1) : 0);
    }
    RET(r);
}
static void GetFullPathNameA_(CPU *c)
{
    char o[1024];
    full_path(AS(0), o, sizeof o);
    int r = put_a(A(2), AU(1), o);
    if (A(3) && r < (int)AU(1)) {
        const char *s = AS(2), *l = strrchr(s, '\\');
        wr64(A(3), l && l[1] ? (uint64_t)(uintptr_t)(l + 1) : 0);
    }
    RET(r);
}
static void GetDiskFreeSpaceW_(CPU *c)
{
    if (A(1)) wr32(A(1), 8);
    if (A(2)) wr32(A(2), 512);
    if (A(3)) wr32(A(3), 0x01000000);
    if (A(4)) wr32(A(4), 0x02000000);
    RET(1);
}
static void GetLogicalDrives_(CPU *c) { RET(1u << 2); }

/* ------------------------------------------------------------------ console / std handles */
static void GetStdHandle_(CPU *c)
{
    int32_t n = AI(0);
    RET(n == -10 ? STD_IN : n == -11 ? STD_OUT : n == -12 ? STD_ERR : INVALID_HANDLE);
}
static void SetStdHandle_(CPU *c) { RET(1); }
static void GetConsoleMode_(CPU *c) { RET(0); }
static void GetConsoleOutputCP_(CPU *c) { RET(65001); }
static void AttachConsole_(CPU *c) { RET(0); }
static void SetConsoleCtrlHandler_(CPU *c) { RET(1); }
static void WriteConsoleW_(CPU *c)
{
    char *u = w16_to_utf8(AW(1), (int)AU(2));
    w64_log("[guest] %s", u);
    free(u);
    if (A(3)) wr32(A(3), AU(2));
    RET(1);
}
static void ReadConsoleW_(CPU *c) { if (A(3)) wr32(A(3), 0); RET(0); }
static void LockFile_(CPU *c) { RET(1); }
static void UnlockFile_(CPU *c) { RET(1); }
static void LockFileEx_(CPU *c) { RET(1); }
static void UnlockFileEx_(CPU *c) { RET(1); }
static void AreFileApisANSI_(CPU *c) { RET(1); }
static void DeviceIoControl_(CPU *c) { w64_set_last_error(1); RET(0); }
/* GetOverlappedResult(h, ov, &bytes, wait): report what actually happened
 * instead of unconditional success. Internal holds the NTSTATUS our
 * synchronous completion wrote (0 = success, STATUS_PENDING = still in
 * flight, anything else = the failure). Pending + wait=FALSE is
 * ERROR_IO_INCOMPLETE; pending + wait=TRUE waits for completion (on
 * hEvent when there is one) and then reports the final status. */
static void GetOverlappedResult_(CPU *c)
{
    uint64_t ov = A(1);
    if (!ov) { w64_set_last_error(87 /* ERROR_INVALID_PARAMETER */); RET(0); }
    for (;;) {
        uint64_t status = rd64(ov);
        if (status != 0x103 /* STATUS_PENDING */) {
            if (A(2)) wr32(A(2), (uint32_t)rd64(ov + 8));
            if (status == 0) RET(1);
            uint32_t err;
            switch ((uint32_t)status) {
            case 0xC0000011u: err = 38; break;    /* STATUS_END_OF_FILE -> ERROR_HANDLE_EOF */
            case 0xC0000120u: err = 995; break;   /* STATUS_CANCELLED -> ERROR_OPERATION_ABORTED */
            case 0xC0000008u: err = ERROR_INVALID_HANDLE; break;
            case 0xC0000022u: err = ERROR_ACCESS_DENIED; break;
            default:          err = 31; break;    /* ERROR_GEN_FAILURE */
            }
            w64_set_last_error(err);
            RET(0);
        }
        if (!AI(3)) {                             /* wait = FALSE */
            if (A(2)) wr32(A(2), 0);
            w64_set_last_error(996 /* ERROR_IO_INCOMPLETE */);
            RET(0);
        }
        uint64_t ev = rd64(ov + 24);
        if (ev && !(ev & 1)) {
            uint64_t h = ev;
            w64_wait_objs(1, &h, 0, 0xFFFFFFFFu);
            /* The event may have been signaled for an earlier operation on
             * this OVERLAPPED; only trust the status field, so loop and
             * recheck rather than reporting success blindly. If it is
             * still pending the event is already consumed/signaled, so
             * fall through to polling to avoid a busy spin on it. */
            if (rd64(ov) == 0x103) usleep(1000);
        } else {
            usleep(1000);                         /* no event to wait on: poll the status */
        }
    }
}
/* All overlapped I/O in this runtime completes synchronously before the
 * initiating call returns, so there is never anything pending to cancel:
 * CancelIo/CancelIoEx succeed trivially. (CancelIoEx itself is registered
 * in gms2_compat.c, whose earlier constructor priority beats the Fail0
 * stub in win_more.c; registering it here would never be reached.) */
static void CancelIo_(CPU *c) { RET(1); }

/* CopyFileW(src, dst, failIfExists) -> CopyFileExW semantics */
static void CopyFileW_(CPU *c)
{
    char a[1024], b[1024], ov_b[1400];
    host_path_w(AW(0), a, sizeof a);
    host_path_w(AW(1), b, sizeof b);
    const char *dst = redirect_write_target(b, ov_b, sizeof ov_b);
    if (AU(2) && access(dst, F_OK) == 0) { w64_set_last_error(ERROR_FILE_EXISTS); RET(0); }
    int en = 0;
    if (copy_file_host(a, dst, &en)) { w64_set_last_error(errno_to_win(en)); RET(0); }
    w64_save_cache_invalidate_for(a, dst);
    RET(1);
}
/* ReplaceFileW(replaced, replacement, backup, flags, ...): rename replacement over replaced */
static void ReplaceFileW_(CPU *c)
{
    char a[1024], b[1024];
    int en = 0;
    host_path_w(AW(0), a, sizeof a);
    host_path_w(AW(1), b, sizeof b);
    if (A(2)) { char k[1024]; host_path_w(AW(2), k, sizeof k); move_file_safe(a, k, 1, NULL, 0, NULL); }
    if (move_file_safe(b, a, 1, NULL, 0, &en)) { w64_save_cache_invalidate_for(a, b); w64_set_last_error(errno_to_win(en)); RET(0); }
    RET(1);
}
static void SetFileAttributesW_(CPU *c) { RET(1); }
static void SetFileTime_(CPU *c) { RET(1); }
/* BY_HANDLE_FILE_INFORMATION: attrs 0, ctime 4, atime 12, mtime 20, serial 28, sizeHi 32, sizeLo 36, links 40, idxHi 44, idxLo 48 */
static void GetFileInformationByHandle_(CPU *c)
{
    fobj_t *o = fobj(A(0));
    struct stat st;
    if (!o || fstat(o->fd, &st)) { w64_set_last_error(ERROR_INVALID_HANDLE); RET(0); }
    uint8_t *b = AP(1);
    memset(b, 0, 52);
    uint32_t a = attrs_of(&st, o->path); memcpy(b, &a, 4);
    uint64_t t = ft_from_ts(st.st_ctim); memcpy(b + 4, &t, 8);
    t = ft_from_ts(st.st_atim); memcpy(b + 12, &t, 8);
    t = ft_from_ts(st.st_mtim); memcpy(b + 20, &t, 8);
    uint32_t v = (uint32_t)st.st_dev; memcpy(b + 28, &v, 4);
    v = (uint32_t)((uint64_t)st.st_size >> 32); memcpy(b + 32, &v, 4);
    v = (uint32_t)st.st_size; memcpy(b + 36, &v, 4);
    v = (uint32_t)st.st_nlink; memcpy(b + 40, &v, 4);
    v = (uint32_t)((uint64_t)st.st_ino >> 32); memcpy(b + 44, &v, 4);
    v = (uint32_t)st.st_ino; memcpy(b + 48, &v, 4);
    RET(1);
}
/* GetTempFileNameW(dir, prefix, unique, out): <dir>\<pre><hex>.tmp, created empty when unique == 0 */
static void GetTempFileNameW_(CPU *c)
{
    char *d = w16_to_utf8(AW(0), -1), *p = A(1) ? w16_to_utf8(AW(1), -1) : strdup("tmp");
    static unsigned ctr;
    unsigned u = AU(2) ? AU(2) : ((unsigned)getpid() * 31u + ++ctr) & 0xFFFF;
    char win[1200];
    snprintf(win, sizeof win, "%s%s%.3s%X.tmp", d, (*d && d[strlen(d) - 1] == '\\') ? "" : "\\", p, u);
    if (!AU(2)) {
        char hp[1200], ov[1400];
        w64_host_path(win, hp, sizeof hp);
        const char *eff = redirect_write_target(hp, ov, sizeof ov);
        mkdirs_for(eff);
        int fd = open(eff, O_WRONLY | O_CREAT | O_CLOEXEC, 0666);
        if (fd >= 0) close(fd);
    }
    utf8_to_w16(win, (uint16_t *)AP(3), 260);
    free(d); free(p);
    RET(u);
}
static const w64_export_t k32_file_exports[] = {
    { "KERNEL32.dll", "CopyFileW", CopyFileW_ },
    { "KERNEL32.dll", "ReplaceFileW", ReplaceFileW_ },
    { "KERNEL32.dll", "SetFileAttributesW", SetFileAttributesW_ },
    { "KERNEL32.dll", "SetFileTime", SetFileTime_ },
    { "KERNEL32.dll", "GetFileInformationByHandle", GetFileInformationByHandle_ },
    { "KERNEL32.dll", "GetTempFileNameW", GetTempFileNameW_ },
    { "KERNEL32.dll", "CreateFileW", CreateFileW_ },
    { "KERNEL32.dll", "CreateFileA", CreateFileA_ },
    { "KERNEL32.dll", "ReadFile", ReadFile_ },
    { "KERNEL32.dll", "WriteFile", WriteFile_ },
    { "KERNEL32.dll", "SetFilePointer", SetFilePointer_ },
    { "KERNEL32.dll", "SetFilePointerEx", SetFilePointerEx_ },
    { "KERNEL32.dll", "GetFileSize", GetFileSize_ },
    { "KERNEL32.dll", "GetFileSizeEx", GetFileSizeEx_ },
    { "KERNEL32.dll", "GetFileType", GetFileType_ },
    { "KERNEL32.dll", "SetEndOfFile", SetEndOfFile_ },
    { "KERNEL32.dll", "FlushFileBuffers", FlushFileBuffers_ },
    { "KERNEL32.dll", "GetFileTime", GetFileTime_ },
    { "KERNEL32.dll", "GetFileInformationByHandleEx", GetFileInformationByHandleEx_ },
    { "KERNEL32.dll", "SetFileInformationByHandle", SetFileInformationByHandle_ },
    { "KERNEL32.dll", "CreateFileMappingW", CreateFileMappingW_ },
    { "KERNEL32.dll", "MapViewOfFile", MapViewOfFile_ },
    { "KERNEL32.dll", "UnmapViewOfFile", UnmapViewOfFile_ },
    { "KERNEL32.dll", "FlushViewOfFile", FlushViewOfFile_ },
    { "KERNEL32.dll", "GetFileAttributesW", GetFileAttributesW_ },
    { "KERNEL32.dll", "GetFileAttributesA", GetFileAttributesA_ },
    { "KERNEL32.dll", "GetFileAttributesExW", GetFileAttributesExW_ },
    { "KERNEL32.dll", "CreateDirectoryW", CreateDirectoryW_ },
    { "KERNEL32.dll", "RemoveDirectoryW", RemoveDirectoryW_ },
    { "KERNEL32.dll", "DeleteFileW", DeleteFileW_ },
    { "KERNEL32.dll", "DeleteFileA", DeleteFileA_ },
    { "KERNEL32.dll", "MoveFileExW", MoveFileExW_ },
    { "KERNEL32.dll", "CopyFileExW", CopyFileExW_ },
    { "KERNEL32.dll", "FindFirstFileExW", FindFirstFileExW_ },
    { "KERNEL32.dll", "FindFirstFileW", FindFirstFileW_ },
    { "KERNEL32.dll", "FindNextFileW", FindNextFileW_ },
    { "KERNEL32.dll", "FindClose", FindClose_ },
    { "KERNEL32.dll", "CloseHandle", CloseHandle_ },
    { "KERNEL32.dll", "GetCurrentDirectoryW", GetCurrentDirectoryW_ },
    { "KERNEL32.dll", "GetCurrentDirectoryA", GetCurrentDirectoryA_ },
    { "KERNEL32.dll", "SetCurrentDirectoryW", SetCurrentDirectoryW_ },
    { "KERNEL32.dll", "SetCurrentDirectoryA", SetCurrentDirectoryA_ },
    { "KERNEL32.dll", "GetTempPathW", GetTempPathW_ },
    { "KERNEL32.dll", "GetTempPathA", GetTempPathA_ },
    { "KERNEL32.dll", "GetFullPathNameW", GetFullPathNameW_ },
    { "KERNEL32.dll", "GetFullPathNameA", GetFullPathNameA_ },
    { "KERNEL32.dll", "GetDiskFreeSpaceW", GetDiskFreeSpaceW_ },
    { "KERNEL32.dll", "GetDiskFreeSpaceA", GetDiskFreeSpaceW_ },
    { "KERNEL32.dll", "GetLogicalDrives", GetLogicalDrives_ },
    { "KERNEL32.dll", "GetStdHandle", GetStdHandle_ },
    { "KERNEL32.dll", "SetStdHandle", SetStdHandle_ },
    { "KERNEL32.dll", "GetConsoleMode", GetConsoleMode_ },
    { "KERNEL32.dll", "GetConsoleOutputCP", GetConsoleOutputCP_ },
    { "KERNEL32.dll", "AttachConsole", AttachConsole_ },
    { "KERNEL32.dll", "SetConsoleCtrlHandler", SetConsoleCtrlHandler_ },
    { "KERNEL32.dll", "WriteConsoleW", WriteConsoleW_ },
    { "KERNEL32.dll", "ReadConsoleW", ReadConsoleW_ },
    { "KERNEL32.dll", "LockFile", LockFile_ },
    { "KERNEL32.dll", "UnlockFile", UnlockFile_ },
    { "KERNEL32.dll", "LockFileEx", LockFileEx_ },
    { "KERNEL32.dll", "UnlockFileEx", UnlockFileEx_ },
    { "KERNEL32.dll", "AreFileApisANSI", AreFileApisANSI_ },
    { "KERNEL32.dll", "DeviceIoControl", DeviceIoControl_ },
    { "KERNEL32.dll", "GetOverlappedResult", GetOverlappedResult_ },
    { "KERNEL32.dll", "CancelIo", CancelIo_ },
    { "KERNEL32.dll", "SetFileCompletionNotificationModes", SetFileCompletionNotificationModes_ },
    { "KERNEL32.dll", "CancelSynchronousIo", CancelSynchronousIo_ },
    { "KERNEL32.dll", "GetFinalPathNameByHandleW", GetFinalPathNameByHandleW_ },
    { "powrprof.dll", "PowerRegisterSuspendResumeNotification", PowerRegisterSuspendResumeNotification_ },
    { "ntdll.dll", "NtQueryDirectoryFile", NtQueryDirectoryFile_ },
    { "ntdll.dll", "NtDeviceIoControlFile", NtDeviceIoControlFile_ },
    { "ntdll.dll", "NtQueryInformationFile", NtQueryInformationFile_ },
    { "ntdll.dll", "NtSetInformationFile", NtSetInformationFile_ },
    { "ntdll.dll", "NtQueryVolumeInformationFile", NtQueryVolumeInformationFile_ },
    { "ntdll.dll", "NtQuerySystemInformation", NtQuerySystemInformation_ },
    { "ntdll.dll", "NtCreateFile", NtCreateFile_ }, { "ntdll.dll", "NtClose", NtClose_ }, { "ntdll.dll", "RtlNtStatusToDosError", RtlNtStatusToDosError_ },
    { 0 }
};

__attribute__((constructor)) static void k32_file_init(void) { w64_register(k32_file_exports); }
