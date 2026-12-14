/*
 * rottr_win32.c - Rise of the Tomb Raider (Win64, DX11) missing Win32 imports:
 * the KERNEL32 / USER32 / WINMM / HID / GDI32 / WS2_32 / ADVAPI32 / SHELL32 /
 * ole32 / SETUPAPI entries the ROTTR.exe import census found unregistered in
 * this runtime (see ROTTR-ADAPTATION.md). Companion to rottr_compat.c (EOS /
 * Bink / GfeSDK / Ansel / XeSS stubs).
 *
 * Real semantics where the runtime has something behind them: IOCP is a host
 * queue + condvar, QueueUserWorkItem runs the callback on a guest thread,
 * FindFirst/NextFileA walk the host directory like the W pair in k32_file.c,
 * WSARecvFrom/gethostbyname/inet_ntoa use the same raw-fd socket model as
 * win_extra.c, version/geo/date/env answers match the values the rest of the
 * runtime reports (Windows 10.0.19045, en-US, COMPUTERNAME=ANDROID).
 *
 * Honest stubs where there is nothing behind them (noted at each site):
 * named pipes never connect (ERROR_PIPE_NOT_CONNECTED), CreateProcessA is
 * refused like CreateProcessW, console input is empty, GDI blits/fonts and
 * menus are no-ops returning success, WINMM reports no mixer/waveIn device,
 * HID reports no device, security descriptors are empty self-relative ones.
 *
 * Memory is identity mapped: a guest pointer is a host pointer.
 */
#define _GNU_SOURCE
#include "w64.h"
#include <arpa/inet.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <netdb.h>
#include <netinet/in.h>
#include <pthread.h>
#include <strings.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

void *w64_local_alloc(size_t n);          /* k32_sync.c: LocalAlloc heap */
const char *w64_getenv(const char *name); /* k32_misc.c: guest environment */
uint64_t w64_user32_main_window(void);    /* user32.c */

#define ERROR_FILE_NOT_FOUND   2
#define ERROR_PATH_NOT_FOUND   3
#define ERROR_ACCESS_DENIED    5
#define ERROR_INVALID_HANDLE   6
#define ERROR_NO_MORE_FILES    18
#define ERROR_NOT_SUPPORTED    50
#define ERROR_INVALID_PARAMETER 87
#define ERROR_BUFFER_OVERFLOW  111
#define ERROR_INSUFFICIENT_BUFFER 122
#define ERROR_ALREADY_EXISTS   183
#define ERROR_ENVVAR_NOT_FOUND 203
#define ERROR_MORE_DATA        234
#define WAIT_TIMEOUT           258
#define ERROR_PIPE_NOT_CONNECTED 536
#define ERROR_OLD_WIN_VERSION  1150
#define ERROR_INVALID_WINDOW_HANDLE 1400
#define INVALID_HANDLE         ((uint64_t)-1)

/* Call another registered host function through its sentinel (extra args are
 * harmless: the callee reads only the ones its signature has). */
static uint64_t call_host(CPU *c, const char *dll, const char *name,
                          uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3)
{
    uint64_t fn = w64_hostfn_named(dll, name);
    if (!fn) return 0;
    return w64_call(c, fn, 4, a0, a1, a2, a3);
}

/* ------------------------------------------------------------------ small key/value maps
 * Dialog check states, window props, class longs and window titles live here
 * because user32.c's window table is private to that file. */
typedef struct { uint64_t hwnd, key, val; char name[64]; int used; } kv_t;
static kv_t g_kv[256];
static pthread_mutex_t g_kv_mu = PTHREAD_MUTEX_INITIALIZER;
static kv_t *kv_find(uint64_t hwnd, uint64_t key, const char *name, int create)
{
    kv_t *slot = NULL;
    for (int i = 0; i < 256; i++) {
        kv_t *e = &g_kv[i];
        if (!e->used) { if (!slot) slot = e; continue; }
        if (e->hwnd != hwnd || e->key != key) continue;
        if (name ? !strcasecmp(e->name, name) : !e->name[0]) return e;
    }
    if (!create || !slot) return NULL;
    memset(slot, 0, sizeof *slot);
    slot->used = 1; slot->hwnd = hwnd; slot->key = key;
    if (name) snprintf(slot->name, sizeof slot->name, "%s", name);
    return slot;
}
static uint64_t kv_get(uint64_t hwnd, uint64_t key, const char *name, int *found)
{
    pthread_mutex_lock(&g_kv_mu);
    kv_t *e = kv_find(hwnd, key, name, 0);
    uint64_t v = e ? e->val : 0;
    if (found) *found = e != NULL;
    pthread_mutex_unlock(&g_kv_mu);
    return v;
}
static uint64_t kv_set(uint64_t hwnd, uint64_t key, const char *name, uint64_t val)
{
    pthread_mutex_lock(&g_kv_mu);
    kv_t *e = kv_find(hwnd, key, name, 1);
    uint64_t old = e ? e->val : 0;
    if (e) e->val = val;
    pthread_mutex_unlock(&g_kv_mu);
    return old;
}
#define KV_DLGCHECK 0xD1
#define KV_PROP     0xD2
#define KV_CLASSLONG 0xD3

/* ================================================================== KERNEL32 */

/* ---- strings / identity ---- */
static void lstrcmpA_(CPU *c)
{
    const char *a = A(0) ? AS(0) : "", *b = A(1) ? AS(1) : "";
    int r = strcmp(a, b);
    RET((uint32_t)(r < 0 ? -1 : r > 0 ? 1 : 0));
}
static void GetComputerNameA_(CPU *c)     /* matches GetComputerNameW (win_extra.c) */
{
    const char *n = "ANDROID";
    uint32_t cap = A(1) ? rd32(A(1)) : 0;
    if (!A(0) || cap < 8) {
        if (A(1)) wr32(A(1), 8);
        w64_set_last_error(ERROR_BUFFER_OVERFLOW);
        RET(0);
    }
    strcpy((char *)AP(0), n);
    wr32(A(1), 7);                        /* chars excluding the NUL */
    RET(1);
}

/* ---- threads / process ---- */
static void TerminateThread_(CPU *c)
{
    /* Killing another guest thread mid-flight is not safe in this runtime
     * (its host thread owns a guest stack/TEB); refuse honestly instead of
     * lying, which would leave waiters on the thread handle hanging.
     * Terminating ourselves is just ExitThread. */
    if (A(0) == (uint64_t)-2) {          /* GetCurrentThread() pseudo-handle */
        call_host(c, "KERNEL32.dll", "ExitThread", AU(1), 0, 0, 0);
        RET(1);                           /* not reached */
    }
    w64_log("[rottr] TerminateThread(%#llx, %u) refused (not supported)",
            (unsigned long long)A(0), AU(1));
    w64_set_last_error(w64_handle_type(A(0)) == H_THREAD ? ERROR_NOT_SUPPORTED
                                                         : ERROR_INVALID_HANDLE);
    RET(0);
}
static void SetPriorityClass_(CPU *c)
{
    int nice_val;
    switch (AU(1)) {
    case 0x00000040: nice_val = 10; break;  /* IDLE_PRIORITY_CLASS */
    case 0x00004000: nice_val = 4;  break;  /* BELOW_NORMAL */
    case 0x00000020: nice_val = 0;  break;  /* NORMAL */
    case 0x00008000: nice_val = -6; break;  /* ABOVE_NORMAL */
    case 0x00000080: nice_val = -10; break; /* HIGH */
    case 0x00000100: nice_val = -16; break; /* REALTIME (will likely EPERM) */
    default: w64_set_last_error(ERROR_INVALID_PARAMETER); RET(0);
    }
    /* Only one guest process exists; apply to ourselves whatever handle came in. */
    if (setpriority(PRIO_PROCESS, 0, nice_val) && errno != EPERM && errno != EACCES) {
        w64_set_last_error(ERROR_ACCESS_DENIED);
        RET(0);
    }
    RET(1);
}
static void CreateProcessA_(CPU *c)       /* refused, like CreateProcessW (k32_misc.c) */
{
    w64_log_error("[proc] CreateProcessA %s %s (refused)",
            A(0) ? AS(0) : "", A(1) ? AS(1) : "");
    if (w64_arg(c, 9)) memset(AP(9), 0, 24);   /* PROCESS_INFORMATION */
    w64_set_last_error(ERROR_FILE_NOT_FOUND);
    RET(0);
}

/* ---- find files (ANSI twins of k32_file.c's W pair) ----
 * The object layout mirrors k32_file.c's private findobj_t exactly, so the
 * existing FindClose works on handles created here (and vice versa). */
typedef struct { DIR *d; char dir[1024]; char pat[256]; } findobj_t;
static int wild_match_a(const char *p, const char *s)
{
    if (!strcmp(p, "*.*")) return 1;
    for (; *p; p++, s++) {
        if (*p == '*') { for (; *s; s++) if (wild_match_a(p + 1, s)) return 1; return wild_match_a(p + 1, s); }
        if (!*s) return 0;
        if (*p != '?' && tolower((unsigned char)*p) != tolower((unsigned char)*s)) return 0;
    }
    return !*s;
}
static uint64_t ft_from_ts_a(struct timespec ts)
{
    return 116444736000000000ull + (uint64_t)ts.tv_sec * 10000000ull + (uint64_t)ts.tv_nsec / 100;
}
/* WIN32_FILE_ATTRIBUTE_DATA / the head of WIN32_FIND_DATAA (36 bytes) */
static int fill_attr_data_a(const char *p, uint8_t *b)
{
    struct stat st;
    if (stat(p, &st)) return 0;
    uint32_t a = S_ISDIR(st.st_mode) ? 0x10 : 0x80;   /* DIRECTORY : NORMAL */
    const char *base = strrchr(p, '/');
    base = base ? base + 1 : p;
    if (base[0] == '.' && base[1] && base[1] != '.') a |= 2;   /* HIDDEN */
    uint64_t t;
    memcpy(b, &a, 4);
    t = ft_from_ts_a(st.st_ctim); memcpy(b + 4, &t, 8);
    t = ft_from_ts_a(st.st_atim); memcpy(b + 12, &t, 8);
    t = ft_from_ts_a(st.st_mtim); memcpy(b + 20, &t, 8);
    uint32_t hi = (uint32_t)((uint64_t)st.st_size >> 32), lo = (uint32_t)st.st_size;
    if (S_ISDIR(st.st_mode)) hi = lo = 0;
    memcpy(b + 28, &hi, 4); memcpy(b + 32, &lo, 4);
    return 1;
}
static int find_fill_a(findobj_t *f, uint8_t *b)   /* WIN32_FIND_DATAA: 318 bytes, name at 44 */
{
    struct dirent *de;
    while ((de = readdir(f->d))) {
        if (!wild_match_a(f->pat, de->d_name)) continue;
        char full[2048];
        snprintf(full, sizeof full, "%s/%s", f->dir, de->d_name);
        memset(b, 0, 318);
        if (!fill_attr_data_a(full, b)) continue;
        snprintf((char *)b + 44, 260, "%s", de->d_name);
        return 1;
    }
    return 0;
}
static void FindFirstFileExA_(CPU *c)     /* (name, infoLevel, data, searchOp, filter, flags) */
{
    if (!A(0) || !A(2)) { w64_set_last_error(ERROR_INVALID_PARAMETER); RET(INVALID_HANDLE); }
    char p[1024];
    w64_host_path(AS(0), p, sizeof p);
    findobj_t *f = calloc(1, sizeof *f);
    char *sl = strrchr(p, '/');
    if (sl) { *sl = 0; snprintf(f->dir, sizeof f->dir, "%s", p[0] ? p : "/"); }
    else snprintf(f->dir, sizeof f->dir, ".");
    /* the pattern component went through the case resolver too; take it from the original */
    const char *ow = AS(0) + strlen(AS(0));
    while (ow > AS(0) && ow[-1] != '\\' && ow[-1] != '/') ow--;
    snprintf(f->pat, sizeof f->pat, "%s", ow);
    f->d = opendir(f->dir);
    if (!f->d) { free(f); w64_set_last_error(ERROR_PATH_NOT_FOUND); RET(INVALID_HANDLE); }
    if (!find_fill_a(f, AP(2))) {
        closedir(f->d); free(f);
        w64_set_last_error(ERROR_FILE_NOT_FOUND);
        RET(INVALID_HANDLE);
    }
    RET(w64_handle_new(H_FIND, f));
}
static void FindNextFileA_(CPU *c)
{
    findobj_t *f = w64_handle_get(A(0), H_FIND);
    if (!f || !A(1)) { w64_set_last_error(ERROR_INVALID_HANDLE); RET(0); }
    if (!find_fill_a(f, AP(1))) { w64_set_last_error(ERROR_NO_MORE_FILES); RET(0); }
    RET(1);
}
static void GetFileAttributesExA_(CPU *c) /* (name, level, data) */
{
    if (AU(1) != 0) { w64_set_last_error(ERROR_INVALID_PARAMETER); RET(0); }
    char p[1024];
    w64_host_path(AS(0), p, sizeof p);
    if (!fill_attr_data_a(p, AP(2))) {
        w64_set_last_error(errno == ENOTDIR ? ERROR_PATH_NOT_FOUND : ERROR_FILE_NOT_FOUND);
        RET(0);
    }
    RET(1);
}
static void ReadDirectoryChangesW_(CPU *c)
{
    /* (hDir, buf, len, watchSubtree, filter, &bytes, overlapped, completion)
     * No change notification source is wired to guest directory handles, so
     * this never reports changes: overlapped calls stay pending (exactly
     * what Windows does while nothing changes), synchronous calls return
     * "no entries" after a short wait instead of blocking forever. */
    if (w64_handle_type(A(0)) != H_FILE) { w64_set_last_error(ERROR_INVALID_HANDLE); RET(0); }
    if (w64_arg(c, 5)) wr32(w64_arg(c, 5), 0);
    if (w64_arg(c, 6)) {
        uint64_t ov = w64_arg(c, 6);
        wr64(ov, 0x103);                  /* Internal = STATUS_PENDING */
        wr64(ov + 8, 0);                  /* InternalHigh = bytes transferred */
        static int logged;
        if (!logged) { logged = 1; w64_log("[rottr] ReadDirectoryChangesW: pending forever (no watcher)"); }
        RET(1);
    }
    usleep(100000);
    RET(1);
}

/* ---- module info ---- */
static w64_module_t *module_for(uint64_t base)
{
    if (!base) return g_nmods ? &g_mods[0] : NULL;
    return w64_module_by_base(base);
}
static void K32GetModuleInformation_(CPU *c)  /* (process, module, MODULEINFO*, cb) */
{
    if (!A(2) || AU(3) < 24) { w64_set_last_error(ERROR_INSUFFICIENT_BUFFER); RET(0); }
    w64_module_t *m = module_for(A(1));
    if (!m) { w64_set_last_error(126 /* ERROR_MOD_NOT_FOUND */); RET(0); }
    wr64(A(2), m->base);                  /* lpBaseOfDll */
    wr32(A(2) + 8, (uint32_t)m->size);    /* SizeOfImage */
    wr64(A(2) + 16, m->entry);            /* EntryPoint */
    RET(1);
}
static void K32GetModuleBaseNameA_(CPU *c)    /* (process, module, buf, cch) */
{
    w64_module_t *m = module_for(A(1));
    if (!m) { w64_set_last_error(126); RET(0); }
    if (!A(2) || !AU(3)) RET(0);
    size_t n = strlen(m->spec->name);
    size_t k = n < AU(3) - 1 ? n : AU(3) - 1;
    memcpy(AP(2), m->spec->name, k);
    ((char *)AP(2))[k] = 0;
    RET((uint32_t)k);
}

/* ---- version / geo / memory ---- */
#define OS_MAJOR 10
#define OS_MINOR 0
#define OS_BUILD 19045
static void GetVersionExA_(CPU *c)        /* OSVERSIONINFOA 148 / EXA 156, mirrors GetVersionExW */
{
    uint8_t *v = AP(0);
    uint32_t sz = rd32(A(0));
    if (sz < 148) { w64_set_last_error(ERROR_INVALID_PARAMETER); RET(0); }
    memset(v + 4, 0, sz - 4);
    uint32_t maj = OS_MAJOR, min = OS_MINOR, build = OS_BUILD, plat = 2;
    memcpy(v + 4, &maj, 4); memcpy(v + 8, &min, 4);
    memcpy(v + 12, &build, 4); memcpy(v + 16, &plat, 4);
    /* szCSDVersion[128] at 20 stays empty; EX fields (service pack, suite,
     * product type) stay zero = workstation, no service pack. */
    RET(1);
}
static int ver_cmp(uint32_t have, uint32_t want, uint8_t cond)
{
    switch (cond) {
    case 1: return have == want;          /* VER_EQUAL */
    case 2: return have > want;           /* VER_GREATER */
    case 3: return have >= want;          /* VER_GREATER_EQUAL */
    case 4: return have < want;           /* VER_LESS */
    case 5: return have <= want;          /* VER_LESS_EQUAL */
    }
    return 1;
}
static void VerifyVersionInfoA_(CPU *c)   /* (OSVERSIONINFOEXA*, typeMask, conditionMask) */
{
    uint64_t v = A(0);
    uint32_t mask = AU(1);
    uint64_t cond = A(2);
    struct { uint32_t type; uint32_t have, want; } chk[] = {
        { 0x01, OS_MINOR, rd32(v + 8) },  /* VER_MINORVERSION */
        { 0x02, OS_MAJOR, rd32(v + 4) },  /* VER_MAJORVERSION */
        { 0x04, OS_BUILD, rd32(v + 12) }, /* VER_BUILDNUMBER */
        { 0x08, 2,        rd32(v + 16) }, /* VER_PLATFORMID */
        { 0x10, 0,        rd16(v + 150) },/* VER_SERVICEPACKMINOR */
        { 0x20, 0,        rd16(v + 148) },/* VER_SERVICEPACKMAJOR */
    };
    for (size_t i = 0; i < sizeof chk / sizeof chk[0]; i++) {
        if (!(mask & chk[i].type)) continue;
        int bit = __builtin_ctz(chk[i].type);
        uint8_t cd = (uint8_t)((cond >> (bit * 3)) & 7);
        if (cd && !ver_cmp(chk[i].have, chk[i].want, cd)) {
            w64_set_last_error(ERROR_OLD_WIN_VERSION);
            RET(0);
        }
    }
    if (mask & 0x40) {                    /* VER_SUITENAME: have = 0 (no suites) */
        uint8_t cd = (uint8_t)((cond >> 18) & 7);
        uint16_t want = rd16(v + 152);
        if ((cd == 6 && want) || (cd == 7 && want)) {   /* VER_AND / VER_OR */
            w64_set_last_error(ERROR_OLD_WIN_VERSION);
            RET(0);
        }
    }
    if (mask & 0x80) {                    /* VER_PRODUCT_TYPE: 1 = workstation */
        uint8_t cd = (uint8_t)((cond >> 21) & 7);
        if (cd && !ver_cmp(1, ((const uint8_t *)(uintptr_t)v)[154], cd)) {
            w64_set_last_error(ERROR_OLD_WIN_VERSION);
            RET(0);
        }
    }
    RET(1);
}
static void GetGeoInfoA_(CPU *c)          /* (geoid, geotype, buf, cch, langid) */
{
    /* The runtime reports en-US everywhere else; answer for the US (244). */
    const char *s;
    switch (AU(1)) {
    case 1:  s = "244"; break;            /* GEO_NATION */
    case 2:  s = "39.76"; break;          /* GEO_LATITUDE */
    case 3:  s = "-98.50"; break;         /* GEO_LONGITUDE */
    case 4:  s = "US"; break;             /* GEO_ISO2 */
    case 5:  s = "USA"; break;            /* GEO_ISO3 */
    case 6:  s = "en-US"; break;          /* GEO_RFC1766 */
    case 7:  s = "1033"; break;           /* GEO_LCID */
    case 8:  s = "United States"; break;  /* GEO_FRIENDLYNAME */
    case 9:  s = "United States"; break;  /* GEO_OFFICIALNAME */
    case 11: s = "en"; break;             /* GEO_OFFICIALLANGUAGES */
    case 12: s = "840"; break;            /* GEO_ISO_UN_NUMBER */
    case 14: s = "1"; break;              /* GEO_DIALINGCODE */
    case 15: s = "USD"; break;            /* GEO_CURRENCYCODE */
    case 16: s = "$"; break;              /* GEO_CURRENCYSYMBOL */
    case 17: s = "United States"; break;  /* GEO_NAME */
    case 18: s = "244"; break;            /* GEO_ID */
    default: w64_set_last_error(ERROR_INVALID_PARAMETER); RET(0);
    }
    uint32_t need = (uint32_t)strlen(s) + 1;
    if (!A(2) || !AU(3)) RET(need);
    if (AU(3) < need) { w64_set_last_error(ERROR_INSUFFICIENT_BUFFER); RET(need); }
    memcpy(AP(2), s, need);
    RET(need);                            /* chars including the NUL */
}
static void GetPhysicallyInstalledSystemMemory_(CPU *c)  /* (&kilobytes u64) */
{
    long pages = sysconf(_SC_PHYS_PAGES), ps = sysconf(_SC_PAGESIZE);
    uint64_t kb = (pages > 0 && ps > 0) ? (uint64_t)pages * (uint64_t)ps / 1024
                                        : (8ull << 20);
    if (A(0)) wr64(A(0), kb);
    RET(1);
}

/* ---- environment / date ---- */
static void ExpandEnvironmentStringsA_(CPU *c)  /* (src, dst, size) */
{
    const char *src = AS(0);
    if (!src) { w64_set_last_error(ERROR_INVALID_PARAMETER); RET(0); }
    char out[4096];
    size_t o = 0;
    for (size_t i = 0; src[i] && o + 1 < sizeof out;) {
        if (src[i] == '%') {
            const char *end = strchr(src + i + 1, '%');
            if (end && end > src + i + 1) {
                char name[128];
                size_t nl = (size_t)(end - (src + i + 1));
                if (nl < sizeof name) {
                    memcpy(name, src + i + 1, nl);
                    name[nl] = 0;
                    const char *v = w64_getenv(name);
                    if (v) {              /* unknown names stay literal, like Windows */
                        size_t vl = strlen(v);
                        if (o + vl >= sizeof out) vl = sizeof out - o - 1;
                        memcpy(out + o, v, vl);
                        o += vl;
                        i = (size_t)(end - src) + 1;
                        continue;
                    }
                }
            }
        }
        out[o++] = src[i++];
    }
    out[o] = 0;
    uint32_t need = (uint32_t)o + 1;      /* including the NUL */
    if (!A(1) || AU(2) < need) RET(need);
    memcpy(AP(1), out, need);
    RET(need);
}
static void GetDateFormatA_(CPU *c)       /* (locale, flags, SYSTEMTIME*, format, buf, cch) */
{
    uint16_t st[8];
    if (A(2)) memcpy(st, AP(2), 16);
    else {
        time_t t = time(NULL);
        struct tm tm;
        localtime_r(&t, &tm);
        st[0] = (uint16_t)(tm.tm_year + 1900); st[1] = (uint16_t)(tm.tm_mon + 1);
        st[2] = (uint16_t)tm.tm_wday;          st[3] = (uint16_t)tm.tm_mday;
        st[4] = (uint16_t)tm.tm_hour;          st[5] = (uint16_t)tm.tm_min;
        st[6] = (uint16_t)tm.tm_sec;           st[7] = 0;
    }
    static const char *mon[] = { "January", "February", "March", "April", "May", "June",
                                 "July", "August", "September", "October", "November", "December" };
    static const char *dow[] = { "Sunday", "Monday", "Tuesday", "Wednesday",
                                 "Thursday", "Friday", "Saturday" };
    if (st[1] < 1 || st[1] > 12) st[1] = 1;
    const char *fmt = A(3) ? AS(3) : (AU(1) & 2 /* DATE_LONGDATE */)
                                          ? "dddd, MMMM d, yyyy" : "M/d/yyyy";
    char out[256];
    size_t o = 0;
    for (size_t i = 0; fmt[i] && o + 16 < sizeof out;) {
        char tmp[32];
        const char *ins = NULL;
        if (fmt[i] == '\'') {             /* quoted literal */
            i++;
            while (fmt[i] && fmt[i] != '\'' && o + 1 < sizeof out) out[o++] = fmt[i++];
            if (fmt[i] == '\'') i++;
            continue;
        } else if (!strncmp(fmt + i, "yyyy", 4)) { snprintf(tmp, sizeof tmp, "%04u", st[0]); ins = tmp; i += 4; }
        else if (!strncmp(fmt + i, "yy", 2))   { snprintf(tmp, sizeof tmp, "%02u", st[0] % 100); ins = tmp; i += 2; }
        else if (!strncmp(fmt + i, "MMMM", 4)) { ins = mon[(st[1] - 1) % 12]; i += 4; }
        else if (!strncmp(fmt + i, "MMM", 3))  { snprintf(tmp, sizeof tmp, "%.3s", mon[(st[1] - 1) % 12]); ins = tmp; i += 3; }
        else if (!strncmp(fmt + i, "MM", 2))   { snprintf(tmp, sizeof tmp, "%02u", st[1]); ins = tmp; i += 2; }
        else if (fmt[i] == 'M')                { snprintf(tmp, sizeof tmp, "%u", st[1]); ins = tmp; i += 1; }
        else if (!strncmp(fmt + i, "dddd", 4)) { ins = dow[st[2] % 7]; i += 4; }
        else if (!strncmp(fmt + i, "ddd", 3))  { snprintf(tmp, sizeof tmp, "%.3s", dow[st[2] % 7]); ins = tmp; i += 3; }
        else if (!strncmp(fmt + i, "dd", 2))   { snprintf(tmp, sizeof tmp, "%02u", st[3]); ins = tmp; i += 2; }
        else if (fmt[i] == 'd')                { snprintf(tmp, sizeof tmp, "%u", st[3]); ins = tmp; i += 1; }
        else if (!strncmp(fmt + i, "gg", 2))   { ins = "A.D."; i += 2; }
        else { out[o++] = fmt[i++]; continue; }
        size_t il = strlen(ins);
        memcpy(out + o, ins, il);
        o += il;
    }
    out[o] = 0;
    uint32_t need = (uint32_t)o + 1;      /* including the NUL */
    if (!AU(5)) RET(need);
    if (AU(5) < need || !A(4)) { w64_set_last_error(ERROR_INSUFFICIENT_BUFFER); RET(0); }
    memcpy(AP(4), out, need);
    RET(need);
}

/* ---- console (no console exists; output goes to the log, input is empty) ---- */
static void WriteConsoleA_(CPU *c)        /* (h, buf, chars, &written, reserved) */
{
    uint32_t n = AU(2);
    if (A(1) && n) {
        char *s = malloc((size_t)n + 1);
        memcpy(s, AP(1), n);
        s[n] = 0;
        while (n && (s[n - 1] == '\n' || s[n - 1] == '\r')) s[--n] = 0;
        if (s[0]) w64_log("[guest] %s", s);
        free(s);
    }
    if (A(3)) wr32(A(3), AU(2));
    RET(1);
}
static void SetConsoleTitleA_(CPU *c)
{
    if (A(0)) w64_log("[console] title: %s", AS(0));
    RET(1);
}
static void ReadConsoleInputW_(CPU *c)    /* (h, records, len, &read) */
{
    if (A(3)) wr32(A(3), 0);
    RET(1);
}
static void GetNumberOfConsoleInputEvents_(CPU *c)
{
    if (A(1)) wr32(A(1), 0);
    RET(1);
}
static void SetConsoleCursorPosition_(CPU *c) { RET(1); }
static void WriteConsoleInputW_(CPU *c)   /* (h, records, len, &written) */
{
    if (A(3)) wr32(A(3), AU(2));
    RET(1);
}

/* ---- named pipes (objects exist, nobody ever connects) ---- */
#define PIPE_MAGIC 0x50495045u   /* 'PIPE' */
typedef struct { uint32_t magic; char name[256]; } pipe_t;
static pipe_t *g_pipes[32];
static int g_npipes;
static pthread_mutex_t g_pipe_mu = PTHREAD_MUTEX_INITIALIZER;
static void CreateNamedPipeW_(CPU *c)
{
    /* (name, openMode, pipeMode, maxInstances, outBuf, inBuf, timeout, secAttr) */
    pipe_t *p = calloc(1, sizeof *p);
    p->magic = PIPE_MAGIC;
    if (A(0)) {
        char *u = w16_to_utf8(AW(0), -1);
        snprintf(p->name, sizeof p->name, "%s", u);
        free(u);
    }
    pthread_mutex_lock(&g_pipe_mu);
    if (g_npipes < 32) g_pipes[g_npipes++] = p;
    pthread_mutex_unlock(&g_pipe_mu);
    w64_log("[rottr] CreateNamedPipeW %s (no client will connect)", p->name);
    RET(w64_handle_new(H_OTHER, p));
}
static pipe_t *pipe_of(uint64_t h)
{
    pipe_t *p = w64_handle_get(h, H_OTHER);
    return p && p->magic == PIPE_MAGIC ? p : NULL;
}
static void ConnectNamedPipe_(CPU *c)
{
    if (!pipe_of(A(0))) { w64_set_last_error(ERROR_INVALID_HANDLE); RET(0); }
    w64_set_last_error(ERROR_PIPE_NOT_CONNECTED);
    RET(0);
}
static void TransactNamedPipe_(CPU *c)    /* (h, in, inLen, out, outLen, &read, overlapped) */
{
    if (w64_arg(c, 5)) wr32(w64_arg(c, 5), 0);
    w64_set_last_error(pipe_of(A(0)) ? ERROR_PIPE_NOT_CONNECTED : ERROR_INVALID_HANDLE);
    RET(0);
}
static void WaitNamedPipeW_(CPU *c)       /* (name, timeout) */
{
    char *u = A(0) ? w16_to_utf8(AW(0), -1) : strdup("");
    int found = 0;
    pthread_mutex_lock(&g_pipe_mu);
    for (int i = 0; i < g_npipes; i++)
        if (!strcasecmp(g_pipes[i]->name, u)) found = 1;
    pthread_mutex_unlock(&g_pipe_mu);
    free(u);
    if (!found) { w64_set_last_error(ERROR_FILE_NOT_FOUND); RET(0); }
    RET(1);
}
static void GetNamedPipeHandleStateA_(CPU *c)
{
    /* (h, &state, &curInstances, &maxCollection, &collectTimeout, userName, bufSize) */
    if (!pipe_of(A(0))) { w64_set_last_error(ERROR_INVALID_HANDLE); RET(0); }
    if (A(1)) wr32(A(1), 0);
    if (A(2)) wr32(A(2), 1);
    if (A(3)) wr32(A(3), 0);
    if (w64_arg(c, 4)) wr32(w64_arg(c, 4), 0);
    if (w64_arg(c, 5) && w64_arg(c, 6)) ((char *)AP(5))[0] = 0;
    RET(1);
}

/* ---- I/O completion ports (host queue + condvar) ----
 * Objects are H_OTHER handles like other runtime objects; CloseHandle
 * (k32_file.c) drops the handle and deliberately leaks the object, so a
 * thread blocked in GetQueuedCompletionStatus on a just-closed port keeps
 * a valid pointer and simply times out.
 *
 * CreateIoCompletionPort associations live in a handle -> (port, key) map
 * so overlapped I/O completion (k32_file.c ReadFile/WriteFile, WSARecvFrom
 * below) can post a packet to the right port under the right key via
 * w64_iocp_post_for_handle. Previously only the last association was
 * remembered on the port and nothing ever posted for real I/O, so a
 * completion-port consumer blocked forever. */
typedef struct iocp_ent {
    uint32_t bytes;
    uint64_t key, overlapped;
    struct iocp_ent *next;
} iocp_ent_t;
#define IOCP_MAGIC 0x494F4350u   /* 'IOCP' */
typedef struct {
    uint32_t magic;
    pthread_mutex_t mu;
    pthread_cond_t cv;
    iocp_ent_t *head, *tail;
} iocp_t;
static iocp_t *iocp_of(uint64_t h)
{
    /* H_OTHER is shared with named pipes; tell them apart by magic. */
    iocp_t *p = w64_handle_get(h, H_OTHER);
    return p && p->magic == IOCP_MAGIC ? p : NULL;
}
typedef struct { uint64_t file, key; iocp_t *port; } iocp_assoc_t;
static iocp_assoc_t *g_iocp_assoc;
static int g_niocp_assoc, g_capiocp_assoc;
static pthread_mutex_t g_iocp_assoc_mu = PTHREAD_MUTEX_INITIALIZER;
static void iocp_associate(uint64_t file, iocp_t *port, uint64_t key)
{
    if (!file || file == INVALID_HANDLE) return;
    pthread_mutex_lock(&g_iocp_assoc_mu);
    for (int i = 0; i < g_niocp_assoc; i++)
        if (g_iocp_assoc[i].file == file) {
            g_iocp_assoc[i].port = port;
            g_iocp_assoc[i].key = key;
            pthread_mutex_unlock(&g_iocp_assoc_mu);
            return;
        }
    if (g_niocp_assoc == g_capiocp_assoc) {
        g_capiocp_assoc = g_capiocp_assoc ? g_capiocp_assoc * 2 : 32;
        g_iocp_assoc = realloc(g_iocp_assoc, sizeof *g_iocp_assoc * (size_t)g_capiocp_assoc);
    }
    g_iocp_assoc[g_niocp_assoc].file = file;
    g_iocp_assoc[g_niocp_assoc].key = key;
    g_iocp_assoc[g_niocp_assoc].port = port;
    g_niocp_assoc++;
    pthread_mutex_unlock(&g_iocp_assoc_mu);
}
void w64_iocp_forget_handle(uint64_t h)
{
    pthread_mutex_lock(&g_iocp_assoc_mu);
    for (int i = 0; i < g_niocp_assoc; i++)
        if (g_iocp_assoc[i].file == h) { g_iocp_assoc[i] = g_iocp_assoc[--g_niocp_assoc]; break; }
    pthread_mutex_unlock(&g_iocp_assoc_mu);
}
void w64_iocp_dup_handle(uint64_t src, uint64_t dst)
{
    /* A duplicated handle references the same file object, so it shares
     * the source's completion-port association and key. */
    iocp_t *port = NULL;
    uint64_t key = 0;
    pthread_mutex_lock(&g_iocp_assoc_mu);
    for (int i = 0; i < g_niocp_assoc; i++)
        if (g_iocp_assoc[i].file == src) { port = g_iocp_assoc[i].port; key = g_iocp_assoc[i].key; break; }
    pthread_mutex_unlock(&g_iocp_assoc_mu);
    if (port) iocp_associate(dst, port, key);
}
static void iocp_post(iocp_t *p, uint32_t bytes, uint64_t key, uint64_t overlapped)
{
    iocp_ent_t *e = malloc(sizeof *e);
    e->bytes = bytes; e->key = key; e->overlapped = overlapped; e->next = NULL;
    pthread_mutex_lock(&p->mu);
    if (p->tail) p->tail->next = e; else p->head = e;
    p->tail = e;
    pthread_cond_signal(&p->cv);
    pthread_mutex_unlock(&p->mu);
}
int w64_iocp_post_for_handle(uint64_t h, uint32_t bytes, uint64_t overlapped)
{
    iocp_t *port = NULL;
    uint64_t key = 0;
    pthread_mutex_lock(&g_iocp_assoc_mu);
    for (int i = 0; i < g_niocp_assoc; i++)
        if (g_iocp_assoc[i].file == h) { port = g_iocp_assoc[i].port; key = g_iocp_assoc[i].key; break; }
    pthread_mutex_unlock(&g_iocp_assoc_mu);
    if (!port) return 0;
    iocp_post(port, bytes, key, overlapped);
    return 1;
}
static void CreateIoCompletionPort_(CPU *c)  /* (file, existingPort, key, threads) */
{
    if (A(1)) {
        iocp_t *p = iocp_of(A(1));
        if (!p) { w64_set_last_error(ERROR_INVALID_HANDLE); RET(0); }
        iocp_associate(A(0), p, A(2));
        RET(A(1));
    }
    iocp_t *p = calloc(1, sizeof *p);
    p->magic = IOCP_MAGIC;
    pthread_mutex_init(&p->mu, NULL);
    pthread_cond_init(&p->cv, NULL);
    uint64_t h = w64_handle_new(H_OTHER, p);
    if (!h) { w64_set_last_error(ERROR_INVALID_HANDLE); RET(0); }
    iocp_associate(A(0), p, A(2));        /* no-op for INVALID_HANDLE_VALUE: port only */
    RET(h);
}
static void PostQueuedCompletionStatus_(CPU *c)  /* (port, bytes, key, overlapped) */
{
    iocp_t *p = iocp_of(A(0));
    if (!p) { w64_set_last_error(ERROR_INVALID_HANDLE); RET(0); }
    iocp_post(p, AU(1), A(2), A(3));
    RET(1);
}
/* Dequeue one entry, waiting up to timeout ms (0xFFFFFFFF = infinite).
 * Returns NULL on timeout. The deadline is computed once, so spurious
 * wakeups do not extend the wait. */
static iocp_ent_t *iocp_dequeue(iocp_t *p, uint32_t timeout)
{
    struct timespec deadline;
    clock_gettime(CLOCK_REALTIME, &deadline);
    if (timeout != 0xFFFFFFFFu) {
        deadline.tv_sec += timeout / 1000;
        deadline.tv_nsec += (long)(timeout % 1000) * 1000000L;
        if (deadline.tv_nsec >= 1000000000L) { deadline.tv_sec++; deadline.tv_nsec -= 1000000000L; }
    }
    pthread_mutex_lock(&p->mu);
    while (!p->head) {
        int r = timeout == 0xFFFFFFFFu ? pthread_cond_wait(&p->cv, &p->mu)
                                       : pthread_cond_timedwait(&p->cv, &p->mu, &deadline);
        if (r == ETIMEDOUT) break;
    }
    iocp_ent_t *e = p->head;
    if (e) {
        p->head = e->next;
        if (!p->head) p->tail = NULL;
    }
    pthread_mutex_unlock(&p->mu);
    return e;
}
static void GetQueuedCompletionStatus_(CPU *c)   /* (port, &bytes, &key, &overlapped, timeout) */
{
    iocp_t *p = iocp_of(A(0));
    if (A(3)) wr64(A(3), 0);
    if (!p) { w64_set_last_error(ERROR_INVALID_HANDLE); RET(0); }
    iocp_ent_t *e = iocp_dequeue(p, AU(4));
    if (!e) { w64_set_last_error(WAIT_TIMEOUT); RET(0); }
    if (A(1)) wr32(A(1), e->bytes);
    if (A(2)) wr64(A(2), e->key);
    if (A(3)) wr64(A(3), e->overlapped);
    free(e);
    RET(1);
}
static void GetQueuedCompletionStatusEx_(CPU *c)
{
    /* (port, OVERLAPPED_ENTRY *entries, count, &removed, timeout, alertable)
     * OVERLAPPED_ENTRY (32 bytes): lpCompletionKey 0, lpOverlapped 8,
     * Internal 16, dwNumberOfBytesTransferred 24. Waits for at least one
     * entry, then drains up to count already-queued entries without
     * blocking further. Alertable is ignored (no APC queue here). */
    iocp_t *p = iocp_of(A(0));
    uint32_t count = AU(2);
    if (A(3)) wr32(A(3), 0);
    if (!p) { w64_set_last_error(ERROR_INVALID_HANDLE); RET(0); }
    if (!A(1) || !count) { w64_set_last_error(ERROR_INVALID_PARAMETER); RET(0); }
    iocp_ent_t *e = iocp_dequeue(p, AU(4));
    if (!e) { w64_set_last_error(WAIT_TIMEOUT); RET(0); }
    uint32_t n = 0;
    while (e) {
        uint64_t ent = A(1) + 32ull * n;
        wr64(ent, e->key);
        wr64(ent + 8, e->overlapped);
        wr64(ent + 16, e->overlapped ? rd64(e->overlapped) : 0);   /* Internal = NTSTATUS */
        wr32(ent + 24, e->bytes);
        wr32(ent + 28, 0);
        free(e);
        n++;
        e = n < count ? iocp_dequeue(p, 0) : NULL;
    }
    if (A(3)) wr32(A(3), n);
    RET(1);
}

/* ---- QueueUserWorkItem: callback on its own guest thread, like CreateThread ---- */
typedef struct { uint64_t fn, param; } work_t;
static void *work_main(void *arg)
{
    work_t *w = arg;
    CPU *c = w64_cpu();                   /* guest stack, TEB, TLS, DLL_THREAD_ATTACH */
    w64_call(c, w->fn, 1, w->param);
    w64_thread_detach();
    free(w);
    return NULL;
}
static void QueueUserWorkItem_(CPU *c)    /* (fn, param, flags) */
{
    if (!A(0)) { w64_set_last_error(ERROR_INVALID_PARAMETER); RET(0); }
    work_t *w = malloc(sizeof *w);
    w->fn = A(0); w->param = A(1);
    pthread_attr_t at;
    pthread_attr_init(&at);
#ifdef W64_LAZY_JIT
    pthread_attr_setstacksize(&at, 8u << 20);
#else
    pthread_attr_setstacksize(&at, 64u << 20);   /* lifted frames live on the host stack */
#endif
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    pthread_t th;
    int r = pthread_create(&th, &at, work_main, w);
    pthread_attr_destroy(&at);
    if (r) { free(w); w64_set_last_error(ERROR_NOT_SUPPORTED); RET(0); }
    RET(1);
}

/* ================================================================== USER32 */
static void CheckDlgButton_(CPU *c)       /* (dlg, id, check) */
{
    pthread_mutex_lock(&g_kv_mu);
    kv_t *e = kv_find(A(0), KV_DLGCHECK + ((uint64_t)AU(1) << 8), NULL, 1);
    if (e) e->val = AU(2);
    pthread_mutex_unlock(&g_kv_mu);
    RET(1);
}
static void IsDlgButtonChecked_(CPU *c)   /* (dlg, id) -> BST_* */
{
    RET((uint32_t)kv_get(A(0), KV_DLGCHECK + ((uint64_t)AU(1) << 8), NULL, NULL));
}
static const char *prop_name(uint64_t a, char *buf, size_t cap)
{
    if (a < 0x10000) { snprintf(buf, cap, "#%llu", (unsigned long long)a); return buf; }
    return (const char *)(uintptr_t)a;
}
static void SetPropA_(CPU *c)             /* (hwnd, name, value) */
{
    char buf[32];
    kv_set(A(0), KV_PROP, prop_name(A(1), buf, sizeof buf), A(2));
    RET(1);
}
static void GetPropA_(CPU *c)
{
    char buf[32];
    int found;
    uint64_t v = kv_get(A(0), KV_PROP, prop_name(A(1), buf, sizeof buf), &found);
    if (!found) w64_set_last_error(ERROR_FILE_NOT_FOUND);
    RET(v);
}
static void GetClassNameW_(CPU *c)
{
    /* user32.c's class table is private; there is no honest name to return.
     * Fail cleanly rather than invent one the game might compare against. */
    if (A(1) && AI(2) > 0) ((uint16_t *)AP(1))[0] = 0;
    w64_set_last_error(ERROR_INVALID_WINDOW_HANDLE);
    RET(0);
}
static void WaitMessage_(CPU *c)
{
    /* Poll PeekMessageW(PM_NOREMOVE) through its sentinel: that also pumps
     * the host UI (q_take -> pump_ui_if_owner) like GetMessageW does. */
    uint8_t msg[48];
    uint64_t peek = w64_hostfn_named("USER32.dll", "PeekMessageW");
    for (;;) {
        /* (msg, hwnd, lo, hi, PM_NOREMOVE) - the 5th arg must be explicit */
        if (!peek || w64_call(c, peek, 5, (uint64_t)(uintptr_t)msg, 0ull, 0ull, 0ull, 0ull)) break;
        usleep(2000);
    }
    RET(1);
}
static void GetUpdateRect_(CPU *c)        /* (hwnd, rect, erase): no invalid region is tracked */
{
    if (A(1)) memset(AP(1), 0, 16);
    RET(0);
}
static uint16_t lower_w(uint16_t ch)
{
    if (ch < 128) return (uint16_t)tolower(ch);
    if (ch >= 0xC0 && ch <= 0xDE && ch != 0xD7) return ch + 32;
    return ch;
}
static void CharLowerW_(CPU *c)
{
    if (A(0) < 0x10000) RET(lower_w((uint16_t)A(0)));   /* a character, not a string */
    uint16_t *s = AP(0);
    for (size_t i = 0; s[i]; i++) s[i] = lower_w(s[i]);
    RET(A(0));
}
static void SetClassLongPtrW_(CPU *c)     /* (hwnd, index, value) -> previous */
{
    /* Stored here; note GetClassLongPtrW (ue5_compat.c) still returns 0 and
     * will not see this value. */
    RET(kv_set(A(0), KV_CLASSLONG + ((uint64_t)(uint32_t)AI(1) << 8), NULL, A(2)));
}
static uint64_t g_fake_gdi = 0x6D100000ull;
static void LoadBitmapW_(CPU *c)          /* no resources; a distinct fake HBITMAP */
{
    static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&mu);
    uint64_t h = g_fake_gdi += 0x10;
    pthread_mutex_unlock(&mu);
    RET(h);
}
static void PhysicalToLogicalPoint_(CPU *c)   /* 96 DPI, no scaling: identity */
{
    (void)c;
    RET(1);
}
static void LogicalToPhysicalPoint_(CPU *c)
{
    (void)c;
    RET(1);
}
static void GetPhysicalCursorPos_(CPU *c)
{
    call_host(c, "USER32.dll", "GetCursorPos", A(0), 0, 0, 0);
    RET(1);
}
static void SetPhysicalCursorPos_(CPU *c)
{
    call_host(c, "USER32.dll", "SetCursorPos", A(0), A(1), 0, 0);
    RET(1);
}
static void InsertMenuItemW_(CPU *c)      /* no menus exist; accept and drop */
{
    (void)c;
    RET(1);
}
static void DrawMenuBar_(CPU *c)
{
    (void)c;
    RET(1);
}
static void mouse_event_(CPU *c)          /* (flags, dx, dy, data, extra) */
{
    uint32_t flags = AU(0);
    int32_t pt[2] = { 0, 0 };
    call_host(c, "USER32.dll", "GetCursorPos", (uint64_t)(uintptr_t)pt, 0, 0, 0);
    if (flags & 0x0001) {                 /* MOUSEEVENTF_MOVE */
        if (flags & 0x8000) {             /* MOUSEEVENTF_ABSOLUTE: 0..65535 */
            int sw = 1920, sh = 1080;
            const char *s = getenv("W64_SCREEN");
            if (s) sscanf(s, "%dx%d", &sw, &sh);
            pt[0] = (int)((int64_t)AI(1) * sw / 65535);
            pt[1] = (int)((int64_t)AI(2) * sh / 65535);
        } else {
            pt[0] += AI(1);
            pt[1] += AI(2);
        }
        call_host(c, "USER32.dll", "SetCursorPos", (uint64_t)(uint32_t)pt[0],
                  (uint64_t)(uint32_t)pt[1], 0, 0);
    }
    uint64_t hwnd = w64_user32_main_window();
    if (!hwnd) RETV();
    uint64_t lp = (uint64_t)(uint16_t)pt[0] | ((uint64_t)(uint16_t)pt[1] << 16);
    struct { uint32_t flag, msg, mk; } btn[] = {
        { 0x0002, 0x0201, 0x0001 },       /* LEFTDOWN   WM_LBUTTONDOWN */
        { 0x0004, 0x0202, 0 },            /* LEFTUP */
        { 0x0008, 0x0204, 0x0002 },       /* RIGHTDOWN */
        { 0x0010, 0x0205, 0 },            /* RIGHTUP */
        { 0x0020, 0x0207, 0x0010 },       /* MIDDLEDOWN */
        { 0x0040, 0x0208, 0 },            /* MIDDLEUP */
    };
    for (size_t i = 0; i < sizeof btn / sizeof btn[0]; i++)
        if (flags & btn[i].flag)
            call_host(c, "USER32.dll", "PostMessageW", hwnd, btn[i].msg, btn[i].mk, lp);
    if (flags & 0x0800)                   /* MOUSEEVENTF_WHEEL */
        call_host(c, "USER32.dll", "PostMessageW", hwnd, 0x020A,
                  (uint64_t)(AU(3) << 16), lp);
    RETV();
}
static void SetWindowTextA_(CPU *c)
{
    if (A(1)) w64_log("[user32] SetWindowTextA %#llx: %s",
                      (unsigned long long)A(0), AS(1));
    RET(1);
}

/* ================================================================== WINMM
 * No mixer or waveIn device exists (waveInGetNumDevs already returns 0 in
 * win_more.c), so every call fails the way it does with no hardware.
 * The census counted 7 missing WINMM imports ("mixer, waveInMessage")
 * without naming them; the A/W pairs below cover either spelling. */
#define MMSYSERR_BADDEVICEID 2
#define MMSYSERR_INVALHANDLE 5
static void mixerGetNumDevs_(CPU *c) { RET(0); }
static void mixerOpen_(CPU *c)            /* (&hmx, deviceId, callback, instance, flags) */
{
    if (A(0)) wr64(A(0), 0);
    RET(MMSYSERR_BADDEVICEID);
}
static void mmsys_invalhandle_(CPU *c) { RET(MMSYSERR_INVALHANDLE); }

/* ================================================================== HID
 * No HID devices are enumerated (SetupDi lists are empty), so string and
 * feature requests fail and HidP caps queries report invalid preparsed
 * data. The census counted 7 missing HID imports ("HidP caps, feature,
 * strings") without naming them; this set covers the family. */
#define HIDP_STATUS_INVALID_PREPARSED_DATA 0xC0110001u
static void hid_string_fail_(CPU *c)      /* (handle, buf, len) -> BOOLEAN */
{
    if (A(1) && AU(2) >= 2) ((uint16_t *)AP(1))[0] = 0;
    RET(0);
}
static void hid_mfg_string_(CPU *c)
{
    if (!A(1) || AU(2) < 20) RET(0);
    utf8_to_w16("Microsoft", (uint16_t *)AP(1), (int)(AU(2) / 2));
    RET(1);
}
static void hid_product_string_(CPU *c)
{
    if (!A(1) || AU(2) < 64) RET(0);
    utf8_to_w16("Xbox 360 Controller for Windows", (uint16_t *)AP(1), (int)(AU(2) / 2));
    RET(1);
}
static void hid_feature_fail_(CPU *c) { RET(0); }   /* BOOLEAN */
static void hidp_caps_fail_(CPU *c)       /* (preparsed, caps, &capsLength) */
{
    if (A(2)) wr32(A(2), 0);
    RET(HIDP_STATUS_INVALID_PREPARSED_DATA);
}
static void hidp_usage_fail_(CPU *c)      /* HidP_GetUsageValue(..., &value) */
{
    if (w64_arg(c, 5)) wr32(w64_arg(c, 5), 0);
    RET(HIDP_STATUS_INVALID_PREPARSED_DATA);
}
static void hid_indexed_string_fail_(CPU *c)  /* (handle, stringIndex, buf, len) */
{
    if (A(2) && AU(3) >= 2) ((uint16_t *)AP(2))[0] = 0;
    RET(0);
}
static void hidp_usages_fail_(CPU *c)     /* HidP_GetUsages(..., usageList, &usageLength, ...) */
{
    if (w64_arg(c, 4)) wr32(w64_arg(c, 4), 0);
    RET(HIDP_STATUS_INVALID_PREPARSED_DATA);
}

/* ================================================================== GDI32
 * DCs in this runtime are fake handles with no surface behind them, so
 * blits accept-and-drop and fonts are distinct fake handles. */
static void ExtEscape_(CPU *c) { RET(0); }  /* escape not supported (incl. QUERYESCSUPPORT) */
static void CreateFontW_(CPU *c)
{
    static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&mu);
    uint64_t h = g_fake_gdi += 0x10;
    pthread_mutex_unlock(&mu);
    RET(h);
}
static int g_stretch_mode = 1;            /* BLACKONWHITE */
static void SetStretchBltMode_(CPU *c)
{
    if (AI(1) < 1 || AI(1) > 4) RET(0);
    int prev = g_stretch_mode;
    g_stretch_mode = AI(1);
    RET((uint32_t)prev);
}
static void BitBlt_(CPU *c) { RET(1); }
static void StretchBlt_(CPU *c) { RET(1); }

/* ================================================================== WS2_32
 * Sockets are raw host fds (win_extra.c); WSA error state lives in that
 * file's thread-local, so set it through the WSASetLastError sentinel. */
static void wsa_set_error(CPU *c, int e)
{
    call_host(c, "WS2_32.dll", "WSASetLastError", (uint64_t)(uint32_t)e, 0, 0, 0);
    w64_set_last_error((uint32_t)e);
}
static int errno_to_wsa_a(int e)
{
    switch (e) {
    case EAGAIN: return 10035;            /* WSAEWOULDBLOCK */
    case EBADF: return 10038;             /* WSAENOTSOCK */
    case EMSGSIZE: return 10040;
    case ECONNRESET: return 10054;
    case ENOTCONN: return 10057;
    case ETIMEDOUT: return 10060;
    case EINVAL: return 10022;
    case EACCES: return 10013;            /* WSAEACCES */
    case EPERM: return 10013;
    case EMFILE: return 10024;
    case ENFILE: return 10024;
    case ENOBUFS: return 10055;
    case ENOMEM: return 10055;
    case EPIPE: return 10053;
    case ECONNABORTED: return 10053;
    case EHOSTUNREACH: return 10065;
    default: return 10050;                /* WSAENETDOWN */
    }
}
static void WSARecvFrom_(CPU *c)
{
    /* (s, WSABUF* buffers, count, &bytes, &flags, from, &fromLen, overlapped, routine)
     * Synchronous completion even when an overlapped is supplied: Winsock
     * allows immediate completion (return 0, event signaled). */
    uint32_t count = AU(2);
    if (!A(1) || !count || count > 64) { wsa_set_error(c, 10022); RET(0xFFFFFFFFull); }
    struct iovec iov[64];
    for (uint32_t i = 0; i < count; i++) {
        iov[i].iov_len = rd32(A(1) + 16ull * i);          /* WSABUF.len */
        iov[i].iov_base = (void *)(uintptr_t)rd64(A(1) + 16ull * i + 8);
    }
    uint32_t flags = A(4) ? rd32(A(4)) : 0;
    int pflags = 0;
    if (flags & 0x0001) pflags |= MSG_OOB;
    if (flags & 0x0002) pflags |= MSG_PEEK;
    struct sockaddr_storage ss;
    socklen_t sl = sizeof ss;
    struct msghdr mh;
    memset(&mh, 0, sizeof mh);
    mh.msg_name = w64_arg(c, 5) ? &ss : NULL;
    mh.msg_namelen = w64_arg(c, 5) ? sl : 0;
    mh.msg_iov = iov;
    mh.msg_iovlen = (int)count;
    ssize_t r = recvmsg((int)A(0), &mh, pflags);
    if (r < 0) { wsa_set_error(c, errno_to_wsa_a(errno)); RET(0xFFFFFFFFull); }
    if (A(3)) wr32(A(3), (uint32_t)r);
    if (A(4)) wr32(A(4), flags & 0x0003);
    if (w64_arg(c, 5) && w64_arg(c, 6)) {
        int cap = (int)rd32(w64_arg(c, 6));
        int n = (int)mh.msg_namelen < cap ? (int)mh.msg_namelen : cap;
        if (n > 0) memcpy(AP(5), &ss, (size_t)n);
        if (n >= 2) {                     /* host AF_INET/AF_INET6 -> Win32 2/23 */
            uint16_t wf = ss.ss_family == AF_INET ? 2 : ss.ss_family == AF_INET6 ? 23
                                                  : (uint16_t)ss.ss_family;
            memcpy(AP(5), &wf, 2);
        }
        wr32(w64_arg(c, 6), mh.msg_namelen);
    }
    uint64_t ov = w64_arg(c, 7);
    if (ov) {
        wr64(ov, 0);                      /* Internal = STATUS_SUCCESS */
        wr64(ov + 8, (uint64_t)r);        /* InternalHigh = bytes */
        uint64_t ev = rd64(ov + 24);      /* hEvent; low bit suppresses signaling */
        if (ev && !(ev & 1)) call_host(c, "KERNEL32.dll", "SetEvent", ev, 0, 0, 0);
        w64_iocp_post_for_handle(A(0), (uint32_t)r, ov);
    }
    RET(0);
}
static void gethostbyname_(CPU *c)        /* WS2_32 #52 */
{
    /* Guest hostent has the host layout (identity-mapped pointers). */
    static __thread struct hostent he;
    static __thread char namebuf[256];
    static __thread char *aliases[1];
    static __thread char *addrlist[2];
    static __thread struct in_addr addr;
    if (!A(0)) { wsa_set_error(c, 11001 /* WSAHOST_NOT_FOUND */); RET(0); }
    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(AS(0), NULL, &hints, &res) || !res) {
        wsa_set_error(c, 11001);
        RET(0);
    }
    addr = ((struct sockaddr_in *)res->ai_addr)->sin_addr;
    snprintf(namebuf, sizeof namebuf, "%s", AS(0));
    freeaddrinfo(res);
    aliases[0] = NULL;
    addrlist[0] = (char *)&addr;
    addrlist[1] = NULL;
    he.h_name = namebuf;
    he.h_aliases = aliases;
    he.h_addrtype = 2;                    /* AF_INET */
    he.h_length = 4;
    he.h_addr_list = addrlist;
    RET((uintptr_t)&he);
}
static void inet_ntoa_(CPU *c)            /* WS2_32 #12: in_addr by value */
{
    static __thread char buf[16];
    struct in_addr a;
    a.s_addr = AU(0);
    if (!inet_ntop(AF_INET, &a, buf, sizeof buf)) snprintf(buf, sizeof buf, "0.0.0.0");
    RET((uintptr_t)buf);
}

/* ================================================================== ADVAPI32
 * Security descriptors are empty self-relative ones (NULL DACL): the game
 * only hands them back to other Win32 calls, which ignore them here. The
 * caller LocalFree()s them, so they come from w64_local_alloc. */
static uint8_t *empty_sd(uint32_t *size)
{
    uint8_t *sd = w64_local_alloc(20);
    memset(sd, 0, 20);
    sd[0] = 1;                            /* Revision */
    uint16_t control = 0x8000;            /* SE_SELF_RELATIVE */
    memcpy(sd + 2, &control, 2);
    /* Owner/Group/Dacl/Sacl offsets at 4/8/12/16 stay 0 = absent. */
    if (size) *size = 20;
    return sd;
}
static void ConvertStringSecurityDescriptorToSecurityDescriptorW_(CPU *c)
{
    /* (sddl, revision, &sd, &size) - the SDDL text is not parsed */
    if (!A(0) || !A(2)) { w64_set_last_error(ERROR_INVALID_PARAMETER); RET(0); }
    uint32_t size;
    uint8_t *sd = empty_sd(&size);
    wr64(A(2), (uint64_t)(uintptr_t)sd);
    if (A(3)) wr32(A(3), size);
    RET(1);
}
static void BuildExplicitAccessWithNameW_(CPU *c)
{
    /* (EXPLICIT_ACCESS_W* out, trusteeName, permissions, mode, inheritance)
     * Win64 layout: perms 0, mode 4, inheritance 8, TRUSTEE_W at 16
     * (pMultipleTrustee 16, operation 24, form 28, type 32, ptstrName 40). */
    uint8_t *ea = AP(0);
    if (!ea) RETV();
    memset(ea, 0, 48);
    wr32(A(0), AU(2));
    wr32(A(0) + 4, AU(3));
    wr32(A(0) + 8, AU(4));
    wr32(A(0) + 28, 1);                   /* TRUSTEE_IS_NAME */
    wr32(A(0) + 32, 0);                   /* TRUSTEE_IS_UNKNOWN */
    wr64(A(0) + 40, A(1));
    RETV();
}
static void BuildSecurityDescriptorW_(CPU *c)
{
    /* (owner, group, nAccess, accessList, nAudit, auditList, oldSD, &size, &sd)
     * Access/audit entries are ignored; returns ERROR_SUCCESS. */
    uint64_t sizep = w64_arg(c, 7), sdp = w64_arg(c, 8);
    if (!sdp) RET(ERROR_INVALID_PARAMETER);
    uint32_t size;
    uint8_t *sd = empty_sd(&size);
    wr64(sdp, (uint64_t)(uintptr_t)sd);
    if (sizep) wr32(sizep, size);
    RET(0);
}

/* ================================================================== SHELL32 */
static void ShellExecuteExW_(CPU *c)
{
    /* SHELLEXECUTEINFOW: cbSize 0, fMask 4, hwnd 8, lpVerb 16, lpFile 24,
     * lpParams 32, lpDirectory 40, nShow 48, hInstApp 56, ..., hProcess 104.
     * Like ShellExecuteW (w32_stubs.c): log and report success, run nothing. */
    uint64_t info = A(0);
    if (!info) { w64_set_last_error(ERROR_INVALID_PARAMETER); RET(0); }
    char *verb = rd64(info + 16) ? w16_to_utf8((const uint16_t *)(uintptr_t)rd64(info + 16), -1) : strdup("");
    char *file = rd64(info + 24) ? w16_to_utf8((const uint16_t *)(uintptr_t)rd64(info + 24), -1) : strdup("");
    w64_log("[shell] ShellExecuteExW %s %s (ignored)", verb, file);
    free(verb); free(file);
    wr64(info + 56, 42);                  /* hInstApp > 32 = success */
    if (rd32(info + 4) & 0x40)            /* SEE_MASK_NOCLOSEPROCESS */
        wr64(info + 104, 0);              /* hProcess: nothing was started */
    RET(1);
}
static void SHCreateDirectoryExW_(CPU *c) /* (hwnd, path, secAttr) -> Win32 error code */
{
    if (!A(1)) RET(ERROR_INVALID_PARAMETER);
    char *u = w16_to_utf8(AW(1), -1);
    char p[1024];
    w64_host_path(u, p, sizeof p);
    static unsigned nlog;
    int dolog = nlog < 60; /* diagnostics: the profile step retries this forever */
    /* Cache known-existing dirs: game calls this per frame, stat on
     * Android/media FUSE collapses FPS. */
    static char known[16][1024]; static int nknown;
    for (int i = 0; i < nknown; i++)
        if (!strcmp(known[i], p)) { free(u); RET(ERROR_ALREADY_EXISTS); }
    struct stat st;
    if (stat(p, &st) == 0) {
        if (S_ISDIR(st.st_mode) && nknown < 16)
            snprintf(known[nknown++], 1024, "%s", p);
        uint32_t r = S_ISDIR(st.st_mode) ? ERROR_ALREADY_EXISTS : ERROR_ACCESS_DENIED;
        if (dolog) { nlog++; w64_log("[shdir] '%s' -> '%s' exists dir=%d -> %u", u, p, S_ISDIR(st.st_mode) ? 1 : 0, r); }
        free(u);
        RET(r);
    }
    char t[1024];
    snprintf(t, sizeof t, "%s", p);
    for (char *q = t + 1; *q; q++)
        if (*q == '/') { *q = 0; mkdir(t, 0777); *q = '/'; }
    int rc = mkdir(p, 0777), en = errno;
    if (!rc) w64_save_cache_invalidate_for(p, NULL);
    uint32_t r = rc ? (en == EEXIST ? ERROR_ALREADY_EXISTS : ERROR_PATH_NOT_FOUND) : 0;
    if (dolog || rc) {
        if (dolog) nlog++;
        if (rc) w64_log("[shdir] '%s' -> '%s' mkdir failed errno=%d (%s) -> %u", u, p, en, strerror(en), r);
        else w64_log("[shdir] '%s' -> '%s' created", u, p);
    }
    free(u);
    RET(r);                               /* 0 = ERROR_SUCCESS */
}

/* ================================================================== ole32 */
static void StringFromCLSID_(CPU *c)      /* (clsid, &str): CoTaskMemAlloc'd, like StringFromGUID2 */
{
    if (!A(0) || !A(1)) RET(0x80070057u); /* E_INVALIDARG */
    const uint8_t *g = AP(0);
    uint32_t d1; uint16_t d2, d3;
    memcpy(&d1, g, 4); memcpy(&d2, g + 4, 2); memcpy(&d3, g + 6, 2);
    char s[64];
    snprintf(s, sizeof s, "{%08X-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X}",
             d1, d2, d3, g[8], g[9], g[10], g[11], g[12], g[13], g[14], g[15]);
    int n = utf8_to_w16(s, NULL, 0);
    uint16_t *w = malloc((size_t)n * 2);  /* CoTaskMemFree is free() in this runtime */
    utf8_to_w16(s, w, n);
    wr64(A(1), (uint64_t)(uintptr_t)w);
    RET(0);                               /* S_OK */
}

/* ================================================================== SETUPAPI */
static void SetupDiOpenDeviceInterfaceW_(CPU *c)
{
    /* (devInfoSet, devicePath, flags, devInfoData)
     * The only device this runtime enumerates is engine_compat.c's fake display
     * adapter (set handle 0x53455401, path \\?\DISPLAY1); open that, refuse
     * everything else. */
    { char *path = A(1) ? w16_to_utf8(AW(1), -1) : NULL;
      w64_log("[setupdi] OpenDeviceInterfaceW set=%#llx path='%s' flags=0x%x from %#llx",
              (unsigned long long)A(0), path ? path : "(null)", AU(2), (unsigned long long)rd64(c->rsp));
      free(path); }
    char *path2 = A(1) ? w16_to_utf8(AW(1), -1) : NULL;
    int pad = path2 && (strcasestr(path2, "VID_045E") || strcasestr(path2, "ec87f1e3") ||
                        strcasestr(path2, "4d1e55b2"));
    free(path2);
    if (w64_arg(c, 3)) {
        uint64_t d = w64_arg(c, 3);
        static const uint8_t guid_disp[16] = { 0x68,0xe9,0x36,0x4d, 0x25,0xe3, 0xce,0x11,
                                               0xbf,0xc1, 0x08,0x00,0x2b,0xe1,0x03,0x18 };
        static const uint8_t guid_xna[16] = { 0x65,0xa3,0x1c,0xd6, 0xf4,0x5a, 0x86,0x44,
                                              0x99,0x8b, 0x9d,0xb4,0x73,0x4c,0x6c,0xa3 };
        memcpy((uint8_t *)(uintptr_t)d + 4, pad ? guid_xna : guid_disp, 16);
        wr32(d + 20, pad ? 2 : 1);
        wr64(d + 24, 0);
    }
    RET(1);
}

/* ================================================================== registry */
#define R(dll, fn, impl) { dll, fn, impl }
static const w64_export_t rottr_win32_exports[] = {
    /* KERNEL32 (32) */
    R("KERNEL32.dll", "lstrcmpA", lstrcmpA_),
    R("KERNEL32.dll", "TerminateThread", TerminateThread_),
    R("KERNEL32.dll", "GetComputerNameA", GetComputerNameA_),
    R("KERNEL32.dll", "FindNextFileA", FindNextFileA_),
    R("KERNEL32.dll", "FindFirstFileExA", FindFirstFileExA_),
    R("KERNEL32.dll", "K32GetModuleInformation", K32GetModuleInformation_),
    R("KERNEL32.dll", "K32GetModuleBaseNameA", K32GetModuleBaseNameA_),
    R("KERNEL32.dll", "GetGeoInfoA", GetGeoInfoA_),
    R("KERNEL32.dll", "GetPhysicallyInstalledSystemMemory", GetPhysicallyInstalledSystemMemory_),
    R("KERNEL32.dll", "GetVersionExA", GetVersionExA_),
    R("KERNEL32.dll", "ExpandEnvironmentStringsA", ExpandEnvironmentStringsA_),
    R("KERNEL32.dll", "GetDateFormatA", GetDateFormatA_),
    R("KERNEL32.dll", "SetPriorityClass", SetPriorityClass_),
    R("KERNEL32.dll", "GetFileAttributesExA", GetFileAttributesExA_),
    R("KERNEL32.dll", "VerifyVersionInfoA", VerifyVersionInfoA_),
    R("KERNEL32.dll", "ReadDirectoryChangesW", ReadDirectoryChangesW_),
    R("KERNEL32.dll", "WriteConsoleA", WriteConsoleA_),
    R("KERNEL32.dll", "SetConsoleTitleA", SetConsoleTitleA_),
    R("KERNEL32.dll", "ReadConsoleInputW", ReadConsoleInputW_),
    R("KERNEL32.dll", "GetNumberOfConsoleInputEvents", GetNumberOfConsoleInputEvents_),
    R("KERNEL32.dll", "SetConsoleCursorPosition", SetConsoleCursorPosition_),
    R("KERNEL32.dll", "TransactNamedPipe", TransactNamedPipe_),
    R("KERNEL32.dll", "CreateProcessA", CreateProcessA_),
    R("KERNEL32.dll", "CreateIoCompletionPort", CreateIoCompletionPort_),
    R("KERNEL32.dll", "GetQueuedCompletionStatus", GetQueuedCompletionStatus_),
    R("KERNEL32.dll", "GetQueuedCompletionStatusEx", GetQueuedCompletionStatusEx_),
    R("KERNEL32.dll", "PostQueuedCompletionStatus", PostQueuedCompletionStatus_),
    R("KERNEL32.dll", "QueueUserWorkItem", QueueUserWorkItem_),
    R("KERNEL32.dll", "ConnectNamedPipe", ConnectNamedPipe_),
    R("KERNEL32.dll", "CreateNamedPipeW", CreateNamedPipeW_),
    R("KERNEL32.dll", "WaitNamedPipeW", WaitNamedPipeW_),
    R("KERNEL32.dll", "GetNamedPipeHandleStateA", GetNamedPipeHandleStateA_),
    R("KERNEL32.dll", "WriteConsoleInputW", WriteConsoleInputW_),
    /* USER32 (18) */
    R("USER32.dll", "IsDlgButtonChecked", IsDlgButtonChecked_),
    R("USER32.dll", "SetPropA", SetPropA_),
    R("USER32.dll", "GetPropA", GetPropA_),
    R("USER32.dll", "CheckDlgButton", CheckDlgButton_),
    R("USER32.dll", "GetClassNameW", GetClassNameW_),
    R("USER32.dll", "WaitMessage", WaitMessage_),
    R("USER32.dll", "GetUpdateRect", GetUpdateRect_),
    R("USER32.dll", "CharLowerW", CharLowerW_),
    R("USER32.dll", "SetClassLongPtrW", SetClassLongPtrW_),
    R("USER32.dll", "LoadBitmapW", LoadBitmapW_),
    R("USER32.dll", "PhysicalToLogicalPoint", PhysicalToLogicalPoint_),
    R("USER32.dll", "LogicalToPhysicalPoint", LogicalToPhysicalPoint_),
    R("USER32.dll", "GetPhysicalCursorPos", GetPhysicalCursorPos_),
    R("USER32.dll", "SetPhysicalCursorPos", SetPhysicalCursorPos_),
    R("USER32.dll", "InsertMenuItemW", InsertMenuItemW_),
    R("USER32.dll", "DrawMenuBar", DrawMenuBar_),
    R("USER32.dll", "mouse_event", mouse_event_),
    R("USER32.dll", "SetWindowTextA", SetWindowTextA_),
    /* WINMM (7 in the census; A/W spellings both registered) */
    R("WINMM.dll", "mixerGetNumDevs", mixerGetNumDevs_),
    R("WINMM.dll", "mixerOpen", mixerOpen_),
    R("WINMM.dll", "mixerGetDevCapsW", mmsys_invalhandle_),
    R("WINMM.dll", "mixerClose", mmsys_invalhandle_),
    R("WINMM.dll", "mixerGetLineInfoA", mmsys_invalhandle_),
    R("WINMM.dll", "mixerGetLineInfoW", mmsys_invalhandle_),
    R("WINMM.dll", "mixerGetLineControlsA", mmsys_invalhandle_),
    R("WINMM.dll", "mixerGetLineControlsW", mmsys_invalhandle_),
    R("WINMM.dll", "mixerGetControlDetailsA", mmsys_invalhandle_),
    R("WINMM.dll", "mixerGetControlDetailsW", mmsys_invalhandle_),
    R("WINMM.dll", "mixerSetControlDetails", mmsys_invalhandle_),
    R("WINMM.dll", "waveInMessage", mmsys_invalhandle_),
    /* HID (7 in the census; the strings/feature/caps family) */
    R("HID.DLL", "HidD_GetManufacturerString", hid_mfg_string_),
    R("HID.DLL", "HidD_GetProductString", hid_product_string_),
    R("HID.DLL", "HidD_GetSerialNumberString", hid_string_fail_),
    R("HID.DLL", "HidD_GetIndexedString", hid_indexed_string_fail_),
    R("HID.DLL", "HidD_GetFeature", hid_feature_fail_),
    R("HID.DLL", "HidD_SetFeature", hid_feature_fail_),
    R("HID.DLL", "HidD_GetInputReport", hid_feature_fail_),
    R("HID.DLL", "HidD_SetOutputReport", hid_feature_fail_),
    R("HID.DLL", "HidP_GetButtonCaps", hidp_caps_fail_),
    R("HID.DLL", "HidP_GetValueCaps", hidp_caps_fail_),
    R("HID.DLL", "HidP_GetUsageValue", hidp_usage_fail_),
    R("HID.DLL", "HidP_GetUsages", hidp_usages_fail_),
    /* GDI32 (5) */
    R("GDI32.dll", "ExtEscape", ExtEscape_),
    R("GDI32.dll", "CreateFontW", CreateFontW_),
    R("GDI32.dll", "SetStretchBltMode", SetStretchBltMode_),
    R("GDI32.dll", "StretchBlt", StretchBlt_),
    R("GDI32.dll", "BitBlt", BitBlt_),
    /* WS2_32 (3, ordinals + names) */
    R("WS2_32.dll", "WSARecvFrom", WSARecvFrom_),
    R("WS2_32.dll", "#52", gethostbyname_),
    R("WS2_32.dll", "gethostbyname", gethostbyname_),
    R("WS2_32.dll", "#12", inet_ntoa_),
    R("WS2_32.dll", "inet_ntoa", inet_ntoa_),
    /* ADVAPI32 (3) */
    R("ADVAPI32.dll", "ConvertStringSecurityDescriptorToSecurityDescriptorW",
      ConvertStringSecurityDescriptorToSecurityDescriptorW_),
    R("ADVAPI32.dll", "BuildExplicitAccessWithNameW", BuildExplicitAccessWithNameW_),
    R("ADVAPI32.dll", "BuildSecurityDescriptorW", BuildSecurityDescriptorW_),
    /* SHELL32 (2) */
    R("SHELL32.dll", "ShellExecuteExW", ShellExecuteExW_),
    R("SHELL32.dll", "SHCreateDirectoryExW", SHCreateDirectoryExW_),
    /* ole32 (1) */
    R("ole32.dll", "StringFromCLSID", StringFromCLSID_),
    /* SETUPAPI (1) */
    R("SETUPAPI.dll", "SetupDiOpenDeviceInterfaceW", SetupDiOpenDeviceInterfaceW_),
    { NULL, NULL, NULL }
};

__attribute__((constructor(104))) static void rottr_win32_init(void)
{
    w64_register(rottr_win32_exports);
}
