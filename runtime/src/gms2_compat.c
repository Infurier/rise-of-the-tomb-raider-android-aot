/*
 * gms2_compat.c - Additional Win32 / GameMaker Studio 2 compatibility exports for Dead Estate.
 */
#define _GNU_SOURCE
#include "w64.h"
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

static void ret0_(CPU *c) { RET(0); }
static void ret1_(CPU *c) { RET(1); }
static void retv_(CPU *c) { RETV(); }
static void ret_enotimpl_(CPU *c) { RET(0x80004001u); } /* E_NOTIMPL */

/* ---- KERNEL32 ---- */
static void lstrlenA_(CPU *c)
{
    const char *s = AS(0);
    RET(s ? strlen(s) : 0);
}
static void GetVersion_(CPU *c)
{
    /* Windows 10.0 build 19045: major=10, minor=0, build=19045 */
    RET((19045u << 16) | 0x000Au);
}
static void CreateDirectoryA_(CPU *c)
{
    const char *p = AS(0);
    if (!p) { w64_set_last_error(87); RET(0); }
    char host[1024];
    w64_host_path(p, host, sizeof host);
    if (mkdir(host, 0777) == 0) { w64_save_cache_invalidate_for(host, NULL); RET(1); }
    if (errno == EEXIST) { w64_set_last_error(183); RET(0); }
    w64_set_last_error(3);
    RET(0);
}
static void SetCurrentDirectoryA_(CPU *c)
{
    const char *p = AS(0);
    if (!p) RET(0);
    char host[1024];
    w64_host_path(p, host, sizeof host);
    if (chdir(host) == 0) RET(1);
    w64_set_last_error(3);
    RET(0);
}
static void SetCurrentDirectoryW_(CPU *c)
{
    if (!A(0)) RET(0);
    char *u = w16_to_utf8(AW(0), -1);
    char host[1024];
    w64_host_path(u, host, sizeof host);
    free(u);
    if (chdir(host) == 0) RET(1);
    w64_set_last_error(3);
    RET(0);
}
static void MoveFileA_(CPU *c)
{
    const char *src = AS(0), *dst = AS(1);
    if (!src || !dst) { w64_set_last_error(87); RET(0); }
    char hs[1024], hd[1024];
    w64_host_path(src, hs, sizeof hs);
    w64_host_path(dst, hd, sizeof hd);
    if (rename(hs, hd) == 0) { w64_save_cache_invalidate_for(hs, hd); RET(1); }
    w64_set_last_error(errno == ENOENT ? 2 : 5);
    RET(0);
}
static void HeapWalk_(CPU *c) { w64_set_last_error(259); RET(0); } /* ERROR_NO_MORE_ITEMS */
/* GetFinalPathNameByHandleW: real implementation in k32_file.c */
/* ---- threadpool wait + TrySubmitThreadpoolCallback ----
 * Real semantics: SetThreadpoolWait arms a watcher that waits on the
 * handle (consuming an auto-reset event/semaphore signal exactly like
 * WaitForSingleObject) and then runs the callback on its own guest thread
 * as cb(instance=NULL, context, wait, waitResult). Re-arming or closing
 * suppresses a still-pending callback via the generation counter; the
 * watcher thread itself may stay blocked on a never-signaled handle until
 * it fires, then exits without calling back (objects are leaked, like the
 * threadpool timer/work objects in k32_sync.c). The callback environment
 * argument is ignored: everything runs on the default pool. */
#define TPWAIT_MAGIC 0x54505741u   /* 'TPWA' */
typedef struct {
    uint32_t magic;
    uint64_t cb, ctx;
    pthread_mutex_t mu;
    pthread_cond_t cv;
    int gen;                       /* bumped on re-arm/disarm/close: suppresses pending callbacks */
    int pending;                   /* current-generation wait armed, not yet fired */
    int running;                   /* callbacks currently executing */
    int closing;
} tpwait_t;
typedef struct { tpwait_t *w; uint64_t handle; uint32_t ms; int gen; } tpwait_arm_t;
static void *tpwait_main(void *arg)
{
    tpwait_arm_t *a = arg;
    tpwait_t *w = a->w;
    uint32_t r = w64_wait_objs(1, &a->handle, 0, a->ms);
    pthread_mutex_lock(&w->mu);
    if (a->gen == w->gen) w->pending = 0;
    int fire = !w->closing && a->gen == w->gen;
    if (fire) w->running++;
    pthread_cond_broadcast(&w->cv);
    pthread_mutex_unlock(&w->mu);
    if (fire) {
        CPU *c = w64_cpu();        /* guest stack, TEB, TLS, DLL_THREAD_ATTACH */
        w64_call(c, w->cb, 4, 0ull, w->ctx, (uint64_t)(uintptr_t)w, (uint64_t)r);
        w64_thread_detach();
        pthread_mutex_lock(&w->mu);
        w->running--;
        pthread_cond_broadcast(&w->cv);
        pthread_mutex_unlock(&w->mu);
    }
    free(a);
    return NULL;
}
static tpwait_t *tpwait_of(uint64_t h)
{
    tpwait_t *w = (tpwait_t *)(uintptr_t)h;
    return w && w->magic == TPWAIT_MAGIC ? w : NULL;
}
static void CreateThreadpoolWait_(CPU *c)   /* (cb, ctx, env) */
{
    if (!A(0)) { w64_set_last_error(87 /* ERROR_INVALID_PARAMETER */); RET(0); }
    tpwait_t *w = calloc(1, sizeof *w);
    w->magic = TPWAIT_MAGIC;
    w->cb = A(0); w->ctx = A(1);
    pthread_mutex_init(&w->mu, NULL);
    pthread_cond_init(&w->cv, NULL);
    RET((uintptr_t)w);
}
/* FILETIME timeout -> wait ms: NULL = infinite, negative = relative
 * 100 ns units, positive = absolute FILETIME. */
static uint32_t tpwait_timeout_ms(uint64_t ft_ptr)
{
    if (!ft_ptr) return 0xFFFFFFFFu;
    int64_t due = (int64_t)rd64(ft_ptr);
    if (due < 0) {
        uint64_t ms = (uint64_t)(-due) / 10000ull;
        return ms > 0xFFFFFFFEull ? 0xFFFFFFFEu : (uint32_t)ms;
    }
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    int64_t ft_now = 116444736000000000ll + (int64_t)ts.tv_sec * 10000000ll + ts.tv_nsec / 100;
    if (due <= ft_now) return 0;
    uint64_t ms = (uint64_t)(due - ft_now) / 10000ull;
    return ms > 0xFFFFFFFEull ? 0xFFFFFFFEu : (uint32_t)ms;
}
static int tpwait_arm(tpwait_t *w, uint64_t handle, uint64_t timeout_ptr)
{
    pthread_mutex_lock(&w->mu);
    w->gen++;                      /* any previous pending wait is superseded */
    w->pending = 0;
    if (!handle || w->closing) {   /* SetThreadpoolWait(w, NULL, NULL) disarms */
        pthread_cond_broadcast(&w->cv);
        pthread_mutex_unlock(&w->mu);
        return 1;
    }
    tpwait_arm_t *a = malloc(sizeof *a);
    a->w = w; a->handle = handle; a->ms = tpwait_timeout_ms(timeout_ptr); a->gen = w->gen;
    w->pending = 1;
    pthread_mutex_unlock(&w->mu);
    pthread_attr_t at;
    pthread_attr_init(&at);
#ifdef W64_LAZY_JIT
    pthread_attr_setstacksize(&at, 8u << 20);
#else
    pthread_attr_setstacksize(&at, 64u << 20);   /* lifted frames live on the host stack */
#endif
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    pthread_t th;
    int r = pthread_create(&th, &at, tpwait_main, a);
    pthread_attr_destroy(&at);
    if (r) {
        pthread_mutex_lock(&w->mu);
        if (a->gen == w->gen) w->pending = 0;
        pthread_cond_broadcast(&w->cv);
        pthread_mutex_unlock(&w->mu);
        free(a);
        return 0;
    }
    return 1;
}
static void SetThreadpoolWait_(CPU *c)      /* (wait, handle, timeout) */
{
    tpwait_t *w = tpwait_of(A(0));
    if (w) tpwait_arm(w, A(1), A(2));
    RETV();
}
static void SetThreadpoolWaitEx_(CPU *c)    /* (wait, handle, timeout, reserved) -> BOOL */
{
    tpwait_t *w = tpwait_of(A(0));
    if (!w) { w64_set_last_error(6 /* ERROR_INVALID_HANDLE */); RET(0); }
    RET(tpwait_arm(w, A(1), A(2)));
}
static void WaitForThreadpoolWaitCallbacks_(CPU *c)   /* (wait, cancelPending) */
{
    tpwait_t *w = tpwait_of(A(0));
    if (!w) RETV();
    pthread_mutex_lock(&w->mu);
    if (AI(1)) { w->gen++; w->pending = 0; }   /* cancel pending: suppress, don't wait for it to fire */
    while (w->running || (!AI(1) && w->pending && !w->closing))
        pthread_cond_wait(&w->cv, &w->mu);
    pthread_mutex_unlock(&w->mu);
    RETV();
}
static void CloseThreadpoolWait_(CPU *c)
{
    tpwait_t *w = tpwait_of(A(0));
    if (w) {
        pthread_mutex_lock(&w->mu);
        w->closing = 1;
        w->gen++;                  /* pending callback, if any, is suppressed */
        w->pending = 0;
        pthread_cond_broadcast(&w->cv);
        pthread_mutex_unlock(&w->mu);
    }
    RETV();                        /* w is leaked: a watcher may still reference it */
}
typedef struct { uint64_t cb, ctx; } tpcb_t;
static void *tpcb_main(void *arg)
{
    tpcb_t *t = arg;
    CPU *c = w64_cpu();
    w64_call(c, t->cb, 2, 0ull, t->ctx);   /* cb(instance=NULL, context) */
    w64_thread_detach();
    free(t);
    return NULL;
}
static void TrySubmitThreadpoolCallback_(CPU *c)   /* (cb, ctx, env) -> BOOL */
{
    if (!A(0)) { w64_set_last_error(87 /* ERROR_INVALID_PARAMETER */); RET(0); }
    tpcb_t *t = malloc(sizeof *t);
    t->cb = A(0); t->ctx = A(1);
    pthread_attr_t at;
    pthread_attr_init(&at);
#ifdef W64_LAZY_JIT
    pthread_attr_setstacksize(&at, 8u << 20);
#else
    pthread_attr_setstacksize(&at, 64u << 20);
#endif
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    pthread_t th;
    int r = pthread_create(&th, &at, tpcb_main, t);
    pthread_attr_destroy(&at);
    if (r) { free(t); w64_set_last_error(8 /* ERROR_NOT_ENOUGH_MEMORY */); RET(0); }
    RET(1);
}
/* All overlapped I/O in this runtime completes synchronously before the
 * initiating call returns, so nothing is ever pending to cancel and
 * CancelIoEx succeeds trivially. Registered here (not k32_file.c) because
 * this file's constructor priority beats the Fail0 stub in win_more.c -
 * see the priority note at the bottom of this file. */
static void CancelIoEx_(CPU *c) { RET(1); }

/* ---- ADVAPI32 ---- */
static void CryptAcquireContextA_(CPU *c)
{
    if (A(0)) wr64(A(0), 0xC2490001ull);
    RET(1);
}

/* ---- RPCRT4 ---- */
static void UuidCreate_(CPU *c)
{
    uint8_t *out = (uint8_t *)AP(0);
    if (!out) RET(87);
    int fd = open("/dev/urandom", O_RDONLY);
    if (fd >= 0) { if (read(fd, out, 16) != 16) memset(out, 0x42, 16); close(fd); }
    else memset(out, 0x42, 16);
    out[6] = (out[6] & 0x0F) | 0x40; /* version 4 */
    out[8] = (out[8] & 0x3F) | 0x80; /* variant 1 */
    RET(0); /* RPC_S_OK */
}
static void UuidToStringW_(CPU *c)
{
    const uint8_t *u = (const uint8_t *)AP(0);
    uint64_t outp = A(1);
    if (!u || !outp) RET(87);
    char s[64];
    uint32_t d1; uint16_t d2, d3;
    memcpy(&d1, u, 4); memcpy(&d2, u + 4, 2); memcpy(&d3, u + 6, 2);
    snprintf(s, sizeof s, "%08x-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x",
             d1, d2, d3, u[8], u[9], u[10], u[11], u[12], u[13], u[14], u[15]);
    uint16_t *w = utf8_to_w16_dup(s);
    wr64(outp, (uintptr_t)w);
    RET(0);
}
static void RpcStringFreeW_(CPU *c)
{
    uint64_t p = A(0);
    if (p && rd64(p)) { free((void *)(uintptr_t)rd64(p)); wr64(p, 0); }
    RET(0);
}

/* ---- WINMM ---- */
static void timeGetDevCaps_(CPU *c)
{
    if (A(0) && AU(1) >= 8) { wr32(A(0), 1); wr32(A(0) + 4, 1000000); }
    RET(0); /* MMSYSERR_NOERROR */
}
static void joyGetPos_(CPU *c) { RET(167); }   /* JOYERR_UNPLUGGED (use XInput instead) */
static void joyGetPosEx_(CPU *c) { RET(167); } /* JOYERR_UNPLUGGED */
static void mciSendStringA_(CPU *c) { RET(0); }

/* ---- WS2_32 ---- */
static void inet_pton_(CPU *c)
{
    int af = AI(0);
    const char *src = AS(1);
    void *dst = AP(2);
    if (!src || !dst) RET(-1);
    int paf = (af == 2) ? AF_INET : (af == 23) ? AF_INET6 : af;
    RET(inet_pton(paf, src, dst));
}
static void inet_ntop_(CPU *c)
{
    int af = AI(0);
    const void *src = AP(1);
    char *dst = (char *)AP(2);
    size_t sz = (size_t)A(3);
    if (!src || !dst || !sz) RET(0);
    int paf = (af == 2) ? AF_INET : (af == 23) ? AF_INET6 : af;
    const char *r = inet_ntop(paf, src, dst, (socklen_t)sz);
    RET((uintptr_t)r);
}
static void getnameinfo_(CPU *c)
{
    const struct sockaddr *sa = (const struct sockaddr *)AP(0);
    socklen_t salen = (socklen_t)AI(1);
    char *host = (char *)AP(2);
    socklen_t hostlen = (socklen_t)AU(3);
    char *serv = (char *)AP(4);
    socklen_t servlen = (socklen_t)AU(5);
    int flags = AI(6);
    if (!sa) RET(-1);
    RET(getnameinfo(sa, salen, host, hostlen, serv, servlen, flags));
}
static void WSAAddressToStringA_(CPU *c)
{
    const uint8_t *sa = (const uint8_t *)AP(0);
    char *out = (char *)AP(3);
    uint64_t plen = A(4);
    if (!sa || !out || !plen) RET(-1);
    uint16_t fam; memcpy(&fam, sa, 2);
    char buf[128] = "0.0.0.0";
    if (fam == 2) inet_ntop(AF_INET, sa + 4, buf, sizeof buf);
    else if (fam == 23) inet_ntop(AF_INET6, sa + 8, buf, sizeof buf);
    uint32_t cap = rd32(plen);
    uint32_t need = (uint32_t)strlen(buf) + 1;
    wr32(plen, need);
    if (cap < need) RET(-1);
    memcpy(out, buf, need);
    RET(0);
}

/* ---- GDI32 (simple RECT regions + stock objects) ---- */
typedef struct { int32_t l, t, r, b; } rgn_t;
static void CreateRectRgnIndirect_(CPU *c)
{
    rgn_t *g = calloc(1, sizeof *g);
    if (A(0)) { g->l = (int32_t)rd32(A(0)); g->t = (int32_t)rd32(A(0) + 4); g->r = (int32_t)rd32(A(0) + 8); g->b = (int32_t)rd32(A(0) + 12); }
    RET((uintptr_t)g);
}
static void GetRgnBox_(CPU *c)
{
    rgn_t *g = (rgn_t *)AP(0);
    uint64_t rc = A(1);
    if (!g || !rc) RET(0);
    wr32(rc, (uint32_t)g->l); wr32(rc + 4, (uint32_t)g->t);
    wr32(rc + 8, (uint32_t)g->r); wr32(rc + 12, (uint32_t)g->b);
    RET((g->l < g->r && g->t < g->b) ? 2 : 1); /* SIMPLEREGION / NULLREGION */
}
static void CombineRgn_(CPU *c)
{
    rgn_t *dst = (rgn_t *)AP(0), *a = (rgn_t *)AP(1), *b = (rgn_t *)AP(2);
    int mode = AI(3);
    if (!dst || !a) RET(0);
    if (mode == 5 || !b) *dst = *a; /* RGN_COPY */
    else if (mode == 1) { /* RGN_AND */
        dst->l = a->l > b->l ? a->l : b->l; dst->t = a->t > b->t ? a->t : b->t;
        dst->r = a->r < b->r ? a->r : b->r; dst->b = a->b < b->b ? a->b : b->b;
    } else { /* RGN_OR etc */
        dst->l = a->l < b->l ? a->l : b->l; dst->t = a->t < b->t ? a->t : b->t;
        dst->r = a->r > b->r ? a->r : b->r; dst->b = a->b > b->b ? a->b : b->b;
    }
    RET((dst->l < dst->r && dst->t < dst->b) ? 2 : 1);
}
static void DeleteObject_(CPU *c) { RET(1); }
static void SelectObject_(CPU *c) { RET(A(1)); }
static void GetStockObject_(CPU *c) { RET(0x6D000001ull + (AU(0) & 0xFF)); }

/* ---- GDI+ ---- */
static void GdiplusStartup_(CPU *c)
{
    if (A(0)) wr64(A(0), 0x6D100001ull);
    RET(0); /* Ok */
}
static void GdiplusShutdown_(CPU *c) { RETV(); }

/* ---- DWMAPI ---- */
static void DwmGetCompositionTimingInfo_(CPU *c)
{
    uint64_t p = A(1);
    if (!p) RET(0x80070057u);
    uint32_t cb = rd32(p);
    if (cb >= 292) {
        memset((void *)(uintptr_t)(p + 4), 0, cb - 4);
        /* rateRefresh (offset 4): 60/1, qpcRefreshPeriod (offset 12): 166667 */
        wr32(p + 4, 60); wr32(p + 8, 1);
        wr64(p + 12, 166667ull);
        wr32(p + 20, 60); wr32(p + 24, 1);
    }
    RET(0); /* S_OK */
}

/* ---- Media Foundation (cleanly unavailable on Android; GMS2 skips MP4 cutscenes gracefully) ---- */
static void MFStartup_(CPU *c)
{
    w64_log("[mf] MFStartup(ver=%#x, flags=%#x) -> E_NOTIMPL", AU(0), AU(1));
    RET(0x80004001u);
}
static void MFShutdown_(CPU *c) { RET(0); }

/* ---- DirectInput8: real keyboard device (DIK state from shared key state) ---- */
static uint64_t g_di8_vtbl[16];
static uint64_t g_di8_obj;
static uint64_t g_didev_vtbl[32];
static uint64_t g_didev_obj;
static uint64_t g_dimouse_vtbl[32];
static uint64_t g_dimouse_obj;
void w64_user32_mouse_delta(int *dx, int *dy, int *wheel);
static void di8_addref_(CPU *c) { RET(2); }
static void di8_release_(CPU *c) { RET(1); }
static void di8_ok_(CPU *c) { RET(0); }
static void di8_qi_(CPU *c) { if (A(2)) wr64(A(2), A(0)); RET(0); }
int w64_user32_key_down(int vk);
/* DIK code -> VK (set-1 scan codes; extended keys in 0x80+ range approximated) */
static int dik_to_vk(int dik)
{
    static const char row1[] = "QWERTYUIOP", row2[] = "ASDFGHJKL", row3[] = "ZXCVBNM";
    if (dik >= 0x10 && dik <= 0x19) return row1[dik - 0x10];
    if (dik >= 0x1E && dik <= 0x26) return row2[dik - 0x1E];
    if (dik >= 0x2C && dik <= 0x32) return row3[dik - 0x2C];
    if (dik >= 0x02 && dik <= 0x0A) return '1' + dik - 0x02;
    switch (dik) {
    case 0x01: return 0x1B; case 0x0B: return '0'; case 0x0C: return 0xBD; case 0x0D: return 0xBB;
    case 0x0E: return 0x08; case 0x0F: return 0x09; case 0x1A: return 0xDB; case 0x1B: return 0xDD;
    case 0x1C: case 0x9C: return 0x0D; case 0x1D: return 0xA2; case 0x27: return 0xBA;
    case 0x28: return 0xDE; case 0x29: return 0xC0; case 0x2A: return 0xA0; case 0x2B: return 0xDC;
    case 0x33: return 0xBC; case 0x34: return 0xBE; case 0x35: return 0xBF; case 0x36: return 0xA1;
    case 0x38: return 0xA4; case 0x39: return 0x20; case 0x3A: return 0x14;
    case 0xC8: return 0x26; case 0xD0: return 0x28; case 0xCB: return 0x25; case 0xCD: return 0x27;
    }
    if (dik >= 0x3B && dik <= 0x44) return 0x70 + dik - 0x3B;
    return 0;
}
/* IDirectInputDevice8::GetDeviceState(cb, buf): keyboard = 256 DIK bytes */
static void didev_state_(CPU *c)
{
    uint32_t cb = AU(1); uint8_t *buf = AP(2);
    if (!buf || !cb) RET(0x80070057u);
    memset(buf, 0, cb);
    if (cb >= 256) {
        for (int dik = 0; dik < 256; dik++) {
            int vk = dik_to_vk(dik);
            if (vk && w64_user32_key_down(vk)) buf[dik] = 0x80;
        }
    }
    RET(0);
}
/* GetDeviceData(cb, DIDEVICEOBJECTDATA[], *n, flags): report current transitions simply */
static uint8_t g_di_prev[256];
static void didev_data_(CPU *c)
{
    uint32_t cb = AU(1); uint64_t buf = A(2);
    uint32_t want = A(3) ? rd32(A(3)) : 0, n = 0;
    if (buf && want) {
        for (int dik = 0; dik < 256 && n < want; dik++) {
            int vk = dik_to_vk(dik);
            uint8_t down = (vk && w64_user32_key_down(vk)) ? 0x80 : 0;
            if (down == g_di_prev[dik]) continue;
            g_di_prev[dik] = down;
            uint64_t e = buf + (uint64_t)n * (cb ? cb : 32);
            memset((void *)(uintptr_t)e, 0, cb ? cb : 32);
            wr32(e, (uint32_t)dik); wr32(e + 4, down);
            n++;
        }
    }
    if (A(3)) wr32(A(3), n);
    RET(0);
}
/* re2-wiring-v1: GUID_SysMouse is a real mouse device now, not the
 * keyboard object. GetDeviceState fills DIMOUSESTATE (16 B) or
 * DIMOUSESTATE2 (20 B): relative X/Y/Z since the last poll plus button
 * bytes from the shared key state. GetDeviceData reports no buffered
 * events (the game polls state; raw input carries the events). */
static void dimouse_state_(CPU *c)
{
    uint32_t cb = AU(1); uint8_t *buf = AP(2);
    if (!buf || cb < 16) RET(0x80070057u);
    memset(buf, 0, cb);
    int dx, dy, wheel;
    w64_user32_mouse_delta(&dx, &dy, &wheel);
    memcpy(buf, &dx, 4); memcpy(buf + 4, &dy, 4); memcpy(buf + 8, &wheel, 4);
    static const int vk[8] = { 1, 2, 4, 5, 6, 0, 0, 0 }; /* L R M X1 X2 */
    for (uint32_t i = 0; i < 8 && 12 + i < cb; i++)
        if (vk[i] && w64_user32_key_down(vk[i])) buf[12 + i] = 0x80;
    RET(0);
}
static void dimouse_data_(CPU *c)
{
    if (A(3)) wr32(A(3), 0);
    RET(0);
}
static void di8_create_dev_(CPU *c)
{
    /* GUID_SysMouse {6F1D2B60-D5A0-11CF-BFC7-444553540000};
     * GUID_SysKeyboard is the same with ...B61. First dword decides. */
    if (A(1) && rd32(A(1)) == 0x6F1D2B60u) {
        if (!g_dimouse_obj) {
            for (int i = 0; i < 32; i++) g_dimouse_vtbl[i] = w64_hostfn("IDirectInputDevice8::ok", di8_ok_);
            g_dimouse_vtbl[0] = w64_hostfn("IDirectInputDevice8::QI", di8_qi_);
            g_dimouse_vtbl[1] = w64_hostfn("IDirectInputDevice8::AddRef", di8_addref_);
            g_dimouse_vtbl[2] = w64_hostfn("IDirectInputDevice8::Release", di8_release_);
            g_dimouse_vtbl[9] = w64_hostfn("IDirectInputDevice8::GetDeviceStateMouse", dimouse_state_);
            g_dimouse_vtbl[10] = w64_hostfn("IDirectInputDevice8::GetDeviceDataMouse", dimouse_data_);
            g_dimouse_obj = (uint64_t)(uintptr_t)g_dimouse_vtbl;
        }
        if (A(2)) wr64(A(2), (uint64_t)(uintptr_t)&g_dimouse_obj);
        w64_log_error("[dinput8] re2-wiring-v1 CreateDevice GUID_SysMouse -> mouse device");
        RET(0);
    }
    if (!g_didev_obj) {
        for (int i = 0; i < 32; i++) g_didev_vtbl[i] = w64_hostfn("IDirectInputDevice8::ok", di8_ok_);
        g_didev_vtbl[0] = w64_hostfn("IDirectInputDevice8::QI", di8_qi_);
        g_didev_vtbl[1] = w64_hostfn("IDirectInputDevice8::AddRef", di8_addref_);
        g_didev_vtbl[2] = w64_hostfn("IDirectInputDevice8::Release", di8_release_);
        g_didev_vtbl[9] = w64_hostfn("IDirectInputDevice8::GetDeviceState", didev_state_);
        g_didev_vtbl[10] = w64_hostfn("IDirectInputDevice8::GetDeviceData", didev_data_);
        g_didev_obj = (uint64_t)(uintptr_t)g_didev_vtbl;
    }
    if (A(2)) wr64(A(2), (uint64_t)(uintptr_t)&g_didev_obj);
    w64_log("[dinput8] CreateDevice -> keyboard device");
    RET(0);
}
static void DirectInput8Create_(CPU *c)
{
    if (!g_di8_obj) {
        g_di8_vtbl[0] = w64_hostfn("IDirectInput8::QueryInterface", di8_qi_);
        g_di8_vtbl[1] = w64_hostfn("IDirectInput8::AddRef", di8_addref_);
        g_di8_vtbl[2] = w64_hostfn("IDirectInput8::Release", di8_release_);
        g_di8_vtbl[3] = w64_hostfn("IDirectInput8::CreateDevice", di8_create_dev_);
        g_di8_vtbl[4] = w64_hostfn("IDirectInput8::EnumDevices", di8_ok_);
        for (int i = 5; i < 16; i++) g_di8_vtbl[i] = w64_hostfn("IDirectInput8::Stub", di8_ok_);
        g_di8_obj = (uint64_t)(uintptr_t)g_di8_vtbl;
    }
    if (A(3)) wr64(A(3), (uint64_t)(uintptr_t)&g_di8_obj);
    w64_log("[dinput8] DirectInput8Create -> stub IDirectInput8 (XInput active)");
    RET(0); /* DI_OK */
}

/* ---- PROPSYS ---- */
static void PropVariantToUInt32_(CPU *c)
{
    uint64_t pv = A(0), out = A(1);
    if (!pv || !out) RET(0x80070057u);
    wr32(out, rd32(pv + 8));
    RET(0);
}
static void PropVariantToInt64_(CPU *c)
{
    uint64_t pv = A(0), out = A(1);
    if (!pv || !out) RET(0x80070057u);
    wr64(out, rd64(pv + 8));
    RET(0);
}

/* ---- VERSION.dll ----
 * NxApp (Rise of the Tomb Raider) PreInit reads its own file version:
 * LoadLibraryW("version.dll") + GetFileVersionInfoSizeW/GetFileVersionInfoW/
 * VerQueryValueW("\\", "\\VarFileInfo\\Translation",
 * "\\StringFileInfo\\%04x%04x\\ProductName"). Returning 0 (the old stub)
 * makes PreInit fail silently and the game exit(0)s before any window.
 * Serve a synthetic VS_VERSIONINFO matching ROTTR.exe's resource
 * (ProductName "Rise of the Tomb Raider", FileVersion 1.0, lang 0409/04b0).
 * Layout inside the guest buffer is ours; VerQueryValueW is the only reader. */
#define VER_BUF_SIZE 0x400u
#define VER_FIXED_OFF 0x40u
#define VER_TRANS_OFF 0x80u
#define VER_PRODUCT_OFF 0x90u
#define VER_COMPANY_OFF 0xd0u
#define VER_VERSION_OFF 0xf0u
static void ver_put_w16(uint8_t *dst, const char *s)
{
    while (*s) { uint16_t ch = (uint8_t)*s++; memcpy(dst, &ch, 2); dst += 2; }
    uint16_t z = 0; memcpy(dst, &z, 2);
}
static void GetFileVersionInfoSizeW_(CPU *c)
{
    if (A(1)) wr32(A(1), 0);
    w64_log("[version] GetFileVersionInfoSizeW -> %u", VER_BUF_SIZE);
    RET(VER_BUF_SIZE);
}
static void GetFileVersionInfoW_(CPU *c)
{
    uint8_t *data = (uint8_t *)AP(3);
    uint32_t len = AU(2);
    if (!data || len < VER_BUF_SIZE) { w64_set_last_error(122); RET(0); }
    memset(data, 0, VER_BUF_SIZE);
    uint32_t *ffi = (uint32_t *)(data + VER_FIXED_OFF); /* VS_FIXEDFILEINFO */
    ffi[0] = 0xFEEF04BDu;        /* dwSignature */
    ffi[1] = 0x00010000u;        /* dwStrucVersion */
    ffi[2] = 0x00010000u;        /* dwFileVersionMS 1.0 */
    ffi[3] = 0x00000000u;        /* dwFileVersionLS */
    ffi[4] = 0x00010000u;        /* dwProductVersionMS */
    ffi[5] = 0x00000000u;        /* dwProductVersionLS */
    ffi[6] = 0x0000003Fu;        /* dwFileFlagsMask */
    ffi[7] = 0;                  /* dwFileFlags */
    ffi[8] = 0x00040004u;        /* dwFileOS: NT/Win32 */
    ffi[9] = 1;                  /* dwFileType: application */
    ffi[10] = 0;                 /* dwFileSubtype */
    uint16_t lang = 0x0409, cp = 0x04b0;
    memcpy(data + VER_TRANS_OFF, &lang, 2);
    memcpy(data + VER_TRANS_OFF + 2, &cp, 2);
    ver_put_w16(data + VER_PRODUCT_OFF, "Rise of the Tomb Raider");
    ver_put_w16(data + VER_COMPANY_OFF, "Eidos Inc.");
    ver_put_w16(data + VER_VERSION_OFF, "1.0");
    RET(1);
}
static void VerQueryValueW_(CPU *c)
{
    uint8_t *block = (uint8_t *)AP(0);
    char *sub = A(1) ? w16_to_utf8(AW(1), -1) : NULL;
    uint64_t out = A(2), out_len = A(3);
    if (!block || !sub || !out || !out_len) { free(sub); RET(0); }
    uint64_t ptr = 0; uint32_t n = 0;
    if (!strcmp(sub, "\\")) { ptr = (uint64_t)(uintptr_t)(block + VER_FIXED_OFF); n = 0x34; }
    else if (strstr(sub, "Translation")) { ptr = (uint64_t)(uintptr_t)(block + VER_TRANS_OFF); n = 4; }
    else if (strstr(sub, "ProductName") || strstr(sub, "FileDescription")) {
        ptr = (uint64_t)(uintptr_t)(block + VER_PRODUCT_OFF); n = 26;
    } else if (strstr(sub, "CompanyName")) {
        ptr = (uint64_t)(uintptr_t)(block + VER_COMPANY_OFF); n = 11;
    } else if (strstr(sub, "FileVersion") || strstr(sub, "ProductVersion")) {
        ptr = (uint64_t)(uintptr_t)(block + VER_VERSION_OFF); n = 4;
    }
    w64_log("[version] VerQueryValueW(%s) -> %s", sub, ptr ? "ok" : "not found");
    free(sub);
    if (!ptr) { w64_set_last_error(1813); RET(0); }
    wr64(out, ptr);
    wr32(out_len, n);
    RET(1);
}

static const w64_export_t gms2_exports[] = {
    /* KERNEL32 */
    { "KERNEL32.dll", "lstrlenA", lstrlenA_ },
    { "KERNEL32.dll", "GetVersion", GetVersion_ },
    { "KERNEL32.dll", "CreateDirectoryA", CreateDirectoryA_ },
    { "KERNEL32.dll", "SetCurrentDirectoryA", SetCurrentDirectoryA_ },
    { "KERNEL32.dll", "SetCurrentDirectoryW", SetCurrentDirectoryW_ },
    { "KERNEL32.dll", "MoveFileA", MoveFileA_ },
    { "KERNEL32.dll", "GetConsoleWindow", ret0_ },
    { "KERNEL32.dll", "HeapWalk", HeapWalk_ },
    { "KERNEL32.dll", "CreateThreadpoolWait", CreateThreadpoolWait_ },
    { "KERNEL32.dll", "SetThreadpoolWait", SetThreadpoolWait_ },
    { "KERNEL32.dll", "SetThreadpoolWaitEx", SetThreadpoolWaitEx_ },
    { "KERNEL32.dll", "WaitForThreadpoolWaitCallbacks", WaitForThreadpoolWaitCallbacks_ },
    { "KERNEL32.dll", "CloseThreadpoolWait", CloseThreadpoolWait_ },
    { "KERNEL32.dll", "TrySubmitThreadpoolCallback", TrySubmitThreadpoolCallback_ },
    { "KERNEL32.dll", "CancelIoEx", CancelIoEx_ },
    /* ADVAPI32 */
    { "ADVAPI32.dll", "CryptAcquireContextA", CryptAcquireContextA_ },
    /* RPCRT4 */
    { "RPCRT4.dll", "UuidCreate", UuidCreate_ },
    { "RPCRT4.dll", "UuidToStringW", UuidToStringW_ },
    { "RPCRT4.dll", "RpcStringFreeW", RpcStringFreeW_ },
    /* WINMM */
    { "WINMM.dll", "timeGetDevCaps", timeGetDevCaps_ },
    { "WINMM.dll", "joyGetPos", joyGetPos_ },
    { "WINMM.dll", "joyGetPosEx", joyGetPosEx_ },
    { "WINMM.dll", "mciSendStringA", mciSendStringA_ },
    /* WS2_32 */
    { "WS2_32.dll", "inet_pton", inet_pton_ },
    { "WS2_32.dll", "inet_ntop", inet_ntop_ },
    { "WS2_32.dll", "getnameinfo", getnameinfo_ },
    { "WS2_32.dll", "WSAAddressToStringA", WSAAddressToStringA_ },
    /* GDI32 */
    { "GDI32.dll", "CreateRectRgnIndirect", CreateRectRgnIndirect_ },
    { "GDI32.dll", "GetRgnBox", GetRgnBox_ },
    { "GDI32.dll", "CombineRgn", CombineRgn_ },
    { "GDI32.dll", "DeleteObject", DeleteObject_ },
    { "GDI32.dll", "SelectObject", SelectObject_ },
    { "GDI32.dll", "GetStockObject", GetStockObject_ },
    /* gdiplus */
    { "gdiplus.dll", "GdiplusStartup", GdiplusStartup_ },
    { "gdiplus.dll", "GdiplusShutdown", GdiplusShutdown_ },
    /* dwmapi */
    { "dwmapi.dll", "DwmGetCompositionTimingInfo", DwmGetCompositionTimingInfo_ },
    { "dwmapi.dll", "DwmEnableMMCSS", ret0_ },
    { "dwmapi.dll", "DwmFlush", ret0_ },
    { "dwmapi.dll", "DwmIsCompositionEnabled", ret0_ },
    /* COMCTL32 / COMDLG32 / IMM32 / dbghelp / VERSION */
    { "COMCTL32.dll", "InitCommonControlsEx", ret1_ },
    { "COMDLG32.dll", "GetOpenFileNameW", ret0_ },
    { "COMDLG32.dll", "GetSaveFileNameW", ret0_ },
    { "IMM32.dll", "ImmSetCompositionWindow", ret1_ },
    { "IMM32.dll", "ImmSetCandidateWindow", ret1_ },
    { "dbghelp.dll", "MiniDumpWriteDump", ret0_ },
    { "VERSION.dll", "GetFileVersionInfoSizeW", GetFileVersionInfoSizeW_ },
    { "VERSION.dll", "GetFileVersionInfoW", GetFileVersionInfoW_ },
    { "VERSION.dll", "VerQueryValueW", VerQueryValueW_ },
    /* IPHLPAPI */
    { "IPHLPAPI.DLL", "NotifyIpInterfaceChange", ret0_ },
    { "IPHLPAPI.DLL", "CancelMibChangeNotify2", ret0_ },
    /* WININET (offline) */
    { "WININET.dll", "InternetOpenA", ret0_ },
    { "WININET.dll", "InternetConnectA", ret0_ },
    { "WININET.dll", "InternetCloseHandle", ret1_ },
    { "WININET.dll", "InternetSetOptionA", ret1_ },
    { "WININET.dll", "InternetCrackUrlA", ret0_ },
    { "WININET.dll", "InternetCanonicalizeUrlA", ret0_ },
    { "WININET.dll", "InternetReadFile", ret0_ },
    { "WININET.dll", "InternetWriteFile", ret0_ },
    { "WININET.dll", "InternetGetConnectedState", ret0_ },
    { "WININET.dll", "HttpOpenRequestA", ret0_ },
    { "WININET.dll", "HttpSendRequestA", ret0_ },
    { "WININET.dll", "HttpEndRequestW", ret0_ },
    { "WININET.dll", "HttpQueryInfoA", ret0_ },
    /* Media Foundation (core MFPlat COM shims live in engine_compat.c) */
    { "MFPlat.DLL", "MFCreateSourceResolver", ret_enotimpl_ },
    { "MFPlat.DLL", "MFCreateWaveFormatExFromMFMediaType", ret_enotimpl_ },
    { "MFPlat.DLL", "MFGetStrideForBitmapInfoHeader", ret_enotimpl_ },
    { "MFReadWrite.dll", "MFCreateSourceReaderFromMediaSource", ret_enotimpl_ },
    /* PROPSYS */
    { "PROPSYS.dll", "PropVariantToUInt32", PropVariantToUInt32_ },
    { "PROPSYS.dll", "PropVariantToInt64", PropVariantToInt64_ },
    /* DirectInput8 */
    { "dinput8.dll", "DirectInput8Create", DirectInput8Create_ },
    { 0 }
};

/* Priority 101 (was 102): first registration wins in w64_find, and
 * CancelIoEx above must beat the Fail0 stub in win_more.c (102). Every
 * other name in this table either is unique or already won against
 * 104/unprioritized tables, so no existing resolution changes. */
__attribute__((constructor(101))) static void gms2_compat_init(void) { w64_register(gms2_exports); }
