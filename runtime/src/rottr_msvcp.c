/*
 * rottr_msvcp.c - MSVCP140.dll imports ROTTR needs that the existing runtime
 * (ucrt.c / ue5_compat.c) does not register: regex/future error throwers,
 * char streambuf bump ops, perf counter, exception_ptr, the _Mtx/_Cnd/_Thrd
 * allocating forms + timed wait + at-thread-exit, Concurrency (PPL) chores /
 * context callback / task event logger, _Locinfo/_Locimp, ctype<char>,
 * setw, locale::facet, _Yarn::c_str, _Strxfrm/_Strcoll, and the data
 * imports (_BADOFF, facet ids, _Raise_handler, ios vtables).
 *
 * Conventions follow ue5_compat.c:
 *  - guest pointers are host pointers (identity mapped), args via A(i),
 *    return via RET/RETV (pops the guest return address);
 *  - _Mtx_t/_Cnd_t point at a guest "internal imp" struct whose first qword
 *    we use for a host pthread object pointer (ue5_compat stores a
 *    pthread_mutex_t* / pthread_cond_t* there; _Mtx_internal_imp_t is
 *    80 bytes on MSVC x64). We additionally keep owner tid at +8 and the
 *    recursion count at +16 so _Mtx_current_owns works;
 *  - basic_streambuf<char> layout: +0x38 _IGnext (char**), +0x40 _IPnext,
 *    +0x50 _IGcount (int*), +0x58 _IPcount; basic_ios: vbptr at +0,
 *    _Mystate at ios+0x10 (eofbit=1, failbit=2, badbit=4), _Wide at
 *    ios+0x28, _Mystrbuf at ios+0x48;
 *  - member functions returning a UDT by value take this=A(0), sret=A(1);
 *    free functions take sret=A(0).
 *
 * Registration order: the registry is first-match-wins (core.c w64_find) and
 * ue5_compat registers from constructor(103). This file uses
 * constructor(101) so that the few names we deliberately re-implement
 * (_Mtx_lock/_Mtx_unlock/_Mtx_*_in_situ, _Cnd_wait/_Cnd_broadcast/
 * _Cnd_*_in_situ/_Cnd_do_broadcast_at_thread_exit, _Thrd_join,
 * _Locimp::_New_Locimp, ctype<wchar_t>::toupper single-char) shadow the
 * ue5_compat versions: ours replicate their semantics and add owner
 * tracking / a real join, which _Mtx_current_owns and std::thread need.
 * Everything else here is new names only.
 *
 * Data imports: modules.c binds data imports through the single
 * w64_data_import() defined in ue5_compat.c, so this file cannot register
 * data objects by itself. rottr_msvcp_data_import() below must be chained
 * from there (e.g. `return rottr_msvcp_data_import(dll, name);` as the last
 * line of ue5_compat's w64_data_import) or from modules.c as a fallback.
 * It covers every data import in the ROTTR list, including the ones
 * ue5_compat already handles (ids, _Raise_handler, basic_ios vtable) with
 * identical values, so chaining it before or after ue5_compat is safe.
 */
#define _GNU_SOURCE
#include "w64.h"
#include "eh64.h"
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>

extern uint64_t w64_qpc(void);              /* k32_sync.c: 10 MHz ticks */
extern uint64_t w64_alloc_tid(void);        /* core.c */
extern __thread uint64_t w64_preset_tid;    /* core.c */

/* _Thrd_* result codes (MSVC xthreads.h) */
enum { THRD_SUCCESS = 0, THRD_NOMEM = 1, THRD_TIMEDOUT = 2, THRD_BUSY = 3, THRD_ERROR = 4 };

static void ret_void_(CPU *c) { RETV(); }
static void ret_zero_(CPU *c) { RET(0); }

/* ------------------------------------------------------------------ */
/* Throwers: no guest type-info exists for these exception types in the
 * runtime, so follow the existing _X* convention (ue5_compat/ucrt.c):
 * fatal with a precise message rather than silently returning. */
static void xregex_error_(CPU *c)
{
    w64_fatal(c, "std::_Xregex_error(%d)", AI(0));
}
static void throw_future_error_(CPU *c)
{
    w64_fatal(c, "std::_Throw_future_error(%d)", AI(0));
}

/* ------------------------------------------------------------------ */
/* Perf counter: match QueryPerformanceCounter (k32_sync.c w64_qpc). */
static void query_perf_counter_(CPU *c) { RET(w64_qpc()); }
static void query_perf_frequency_(CPU *c) { RET(10000000ull); }

/* _Xtime_get_ticks: 100 ns ticks since the Unix epoch (system_clock). */
static void xtime_get_ticks_(CPU *c)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    RET((uint64_t)ts.tv_sec * 10000000ull + (uint64_t)ts.tv_nsec / 100ull);
}

static void random_device_(CPU *c)
{
    uint32_t v = 0;
    int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    if (fd >= 0) {
        ssize_t n = read(fd, &v, sizeof v);
        close(fd);
        if (n == (ssize_t)sizeof v) RET(v);
    }
    static atomic_uint seed;
    uint32_t s = atomic_load(&seed);
    if (!s) {
        s = (uint32_t)(w64_now_ns() ^ ((uint64_t)getpid() << 16));
        atomic_store(&seed, s ? s : 0x9E3779B9u);
    }
    /* xorshift32 fallback */
    s = atomic_fetch_add(&seed, 0x9E3779B9u);
    s ^= s << 13; s ^= s >> 17; s ^= s << 5;
    RET(s);
}

/* ------------------------------------------------------------------ */
/* exception_ptr: guest storage is one qword holding a refcounted box
 * (or 0 for empty). The box remembers the thrown object + throw-info so
 * rethrow can go through the real guest EH machinery (eh64). Boxes are
 * only created by __ExceptionPtrCopyException / CurrentException; an
 * exception_ptr populated by some other path would not be recognised
 * (magic check) and rethrowing it is fatal, never silent. */
#define EXC_BOX_MAGIC 0x455843505452424fULL /* "EXCPTRBO" */
typedef struct {
    uint64_t magic;
    atomic_int refs;
    uint64_t obj;       /* guest exception object VA, 0 if unknown */
    uint64_t ti;        /* guest _ThrowInfo VA, 0 if unknown */
} exc_box_t;

static exc_box_t *exc_box_new(uint64_t obj, uint64_t ti)
{
    exc_box_t *b = calloc(1, sizeof *b);
    if (!b) return NULL;
    b->magic = EXC_BOX_MAGIC;
    atomic_init(&b->refs, 1);
    b->obj = obj;
    b->ti = ti;
    return b;
}
static exc_box_t *exc_box_of(uint64_t storage)
{
    if (!storage) return NULL;
    uint64_t p = rd64(storage);
    if (!p) return NULL;
    exc_box_t *b = (exc_box_t *)(uintptr_t)p;
    return b->magic == EXC_BOX_MAGIC ? b : NULL;
}
static void exc_box_release(exc_box_t *b)
{
    if (b && atomic_fetch_sub(&b->refs, 1) == 1) free(b);
}
static void excptr_create_(CPU *c)
{
    if (A(0)) wr64(A(0), 0);
    RETV();
}
static void excptr_destroy_(CPU *c)
{
    if (A(0)) {
        exc_box_release(exc_box_of(A(0)));
        wr64(A(0), 0);
    }
    RETV();
}
static void excptr_copy_(CPU *c)
{
    uint64_t dst = A(0), src = A(1);
    if (dst) {
        exc_box_t *b = exc_box_of(src);
        if (b) atomic_fetch_add(&b->refs, 1);
        wr64(dst, (uint64_t)(uintptr_t)b);
    }
    RETV();
}
static void excptr_tobool_(CPU *c)
{
    RET(A(0) && rd64(A(0)) ? 1 : 0);
}
static void excptr_copy_exception_(CPU *c)
{
    /* void __ExceptionPtrCopyException(void *dst, const void *obj, const void *ti) */
    if (A(0)) wr64(A(0), (uint64_t)(uintptr_t)exc_box_new(A(1), A(2)));
    RETV();
}
static void excptr_current_exception_(CPU *c)
{
    /* The runtime does not retain obj/ti for the in-flight exception
     * (ue5_compat's __current_exception is a bare qword), so this box is
     * non-empty but cannot be rethrown. */
    if (A(0)) wr64(A(0), (uint64_t)(uintptr_t)exc_box_new(0, 0));
    RETV();
}
static void exc_rethrow_box(CPU *c, exc_box_t *b, const char *what)
{
    if (!b || !b->ti)
        w64_fatal(c, "%s: exception_ptr has no recorded throw info", what);
    uint64_t ret = rd64(c->rsp);
    c->rsp += 8;
    if (es3_eh_throw(c, ret, b->obj, b->ti)) return;
    c->rsp -= 8;
    w64_fatal(c, "%s: uncaught rethrown exception (obj %#llx ti %#llx)",
              what, (unsigned long long)b->obj, (unsigned long long)b->ti);
}
static void excptr_rethrow_(CPU *c)
{
    exc_rethrow_box(c, exc_box_of(A(0)), "__ExceptionPtrRethrow");
}
static void rethrow_future_exception_(CPU *c)
{
    /* std::exception_ptr is passed by value: A(0) is the box pointer
     * itself. Accept the by-reference spelling too, just in case. */
    uint64_t v = A(0);
    exc_box_t *b = NULL;
    if (v && ((exc_box_t *)(uintptr_t)v)->magic == EXC_BOX_MAGIC)
        b = (exc_box_t *)(uintptr_t)v;
    else
        b = exc_box_of(v);
    exc_rethrow_box(c, b, "std::_Rethrow_future_exception");
}

/* ------------------------------------------------------------------ */
/* _Mtx_*: imp struct +0 pthread_mutex_t*, +8 owner tid, +16 recursion. */
static pthread_mutex_t *mtx_get(uint64_t m)
{
    if (!m) return NULL;
    uint64_t p = rd64(m);
    if (!p) {
        pthread_mutex_t *pm = calloc(1, sizeof *pm);
        pthread_mutexattr_t attr;
        pthread_mutexattr_init(&attr);
        pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
        pthread_mutex_init(pm, &attr);
        pthread_mutexattr_destroy(&attr);
        wr64(m, (uint64_t)(uintptr_t)pm);
        wr64(m + 8, 0);
        wr64(m + 16, 0);
        return pm;
    }
    return (pthread_mutex_t *)(uintptr_t)p;
}
static void mtx_note_lock(uint64_t m)
{
    uint64_t self = w64_thread_id();
    if (rd64(m + 8) == self) wr64(m + 16, rd64(m + 16) + 1);
    else { wr64(m + 8, self); wr64(m + 16, 1); }
}
static void mtx_note_unlock(uint64_t m)
{
    if (rd64(m + 8) == w64_thread_id()) {
        uint64_t n = rd64(m + 16);
        if (n <= 1) { wr64(m + 16, 0); wr64(m + 8, 0); }
        else wr64(m + 16, n - 1);
    }
}
static void mtx_init_in_situ_(CPU *c)
{
    uint64_t m = A(0);
    if (m) { wr64(m, 0); wr64(m + 8, 0); wr64(m + 16, 0); mtx_get(m); }
    RETV();
}
static void mtx_destroy_in_situ_(CPU *c)
{
    uint64_t m = A(0);
    if (m) {
        pthread_mutex_t *pm = (pthread_mutex_t *)(uintptr_t)rd64(m);
        if (pm) { pthread_mutex_destroy(pm); free(pm); }
        wr64(m, 0); wr64(m + 8, 0); wr64(m + 16, 0);
    }
    RETV();
}
static void mtx_init_(CPU *c)
{
    /* int _Mtx_init(_Mtx_t *mtx, int type) - allocating form */
    uint64_t out = A(0);
    if (!out) RET(THRD_ERROR);
    uint64_t imp = (uint64_t)(uintptr_t)calloc(1, 80);
    if (!imp) RET(THRD_NOMEM);
    mtx_get(imp);
    wr64(out, imp);
    RET(THRD_SUCCESS);
}
static void mtx_destroy_(CPU *c)
{
    uint64_t m = A(0);
    if (m) {
        pthread_mutex_t *pm = (pthread_mutex_t *)(uintptr_t)rd64(m);
        if (pm) { pthread_mutex_destroy(pm); free(pm); }
        free((void *)(uintptr_t)m);
    }
    RETV();
}
static void mtx_lock_(CPU *c)
{
    uint64_t m = A(0);
    pthread_mutex_t *pm = mtx_get(m);
    if (!pm) RET(THRD_ERROR);
    pthread_mutex_lock(pm);
    mtx_note_lock(m);
    RET(THRD_SUCCESS);
}
static void mtx_unlock_(CPU *c)
{
    uint64_t m = A(0);
    pthread_mutex_t *pm = mtx_get(m);
    if (!pm) RET(THRD_ERROR);
    mtx_note_unlock(m);
    pthread_mutex_unlock(pm);
    RET(THRD_SUCCESS);
}
static void mtx_trylock_(CPU *c)
{
    uint64_t m = A(0);
    pthread_mutex_t *pm = mtx_get(m);
    if (!pm) RET(THRD_ERROR);
    if (pthread_mutex_trylock(pm) != 0) RET(THRD_BUSY);
    mtx_note_lock(m);
    RET(THRD_SUCCESS);
}
static void mtx_current_owns_(CPU *c)
{
    uint64_t m = A(0);
    RET(m && rd64(m + 8) == w64_thread_id() && rd64(m + 16) > 0 ? 1 : 0);
}

/* ------------------------------------------------------------------ */
/* _Cnd_*: imp struct +0 pthread_cond_t* (CLOCK_REALTIME, matching the
 * absolute system-time xtime _Cnd_timedwait receives). */
static pthread_cond_t *cnd_get(uint64_t p)
{
    if (!p) return NULL;
    uint64_t v = rd64(p);
    if (!v) {
        pthread_cond_t *cv = calloc(1, sizeof *cv);
        pthread_cond_init(cv, NULL);
        wr64(p, (uint64_t)(uintptr_t)cv);
        return cv;
    }
    return (pthread_cond_t *)(uintptr_t)v;
}
static void cnd_init_in_situ_(CPU *c)
{
    uint64_t p = A(0);
    if (p) { wr64(p, 0); cnd_get(p); }
    RETV();
}
static void cnd_destroy_in_situ_(CPU *c)
{
    uint64_t p = A(0);
    if (p) {
        pthread_cond_t *cv = (pthread_cond_t *)(uintptr_t)rd64(p);
        if (cv) { pthread_cond_destroy(cv); free(cv); wr64(p, 0); }
    }
    RETV();
}
static void cnd_init_(CPU *c)
{
    /* int _Cnd_init(_Cnd_t *cnd) - allocating form */
    uint64_t out = A(0);
    if (!out) RET(THRD_ERROR);
    uint64_t imp = (uint64_t)(uintptr_t)calloc(1, 80);
    if (!imp) RET(THRD_NOMEM);
    cnd_get(imp);
    wr64(out, imp);
    RET(THRD_SUCCESS);
}
static void cnd_destroy_(CPU *c)
{
    uint64_t p = A(0);
    if (p) {
        pthread_cond_t *cv = (pthread_cond_t *)(uintptr_t)rd64(p);
        if (cv) { pthread_cond_destroy(cv); free(cv); }
        free((void *)(uintptr_t)p);
    }
    RETV();
}
static void cnd_signal_(CPU *c)
{
    pthread_cond_t *cv = cnd_get(A(0));
    if (cv) pthread_cond_signal(cv);
    RET(THRD_SUCCESS);
}
static void cnd_broadcast_(CPU *c)
{
    pthread_cond_t *cv = cnd_get(A(0));
    if (cv) pthread_cond_broadcast(cv);
    RET(THRD_SUCCESS);
}
/* Owner bookkeeping around a cond wait: the mutex is released while
 * waiting and reacquired (same recursion count) on wake. Note
 * pthread_cond_wait on a recursive mutex locked more than once is
 * undefined; MSVC _Cnd_wait likewise requires a single lock. */
static uint64_t cnd_wait_begin(uint64_t m)
{
    uint64_t saved = m ? rd64(m + 16) : 0;
    if (m) { wr64(m + 8, 0); wr64(m + 16, 0); }
    return saved;
}
static void cnd_wait_end(uint64_t m, uint64_t saved)
{
    if (m) { wr64(m + 8, w64_thread_id()); wr64(m + 16, saved ? saved : 1); }
}
static void cnd_wait_(CPU *c)
{
    uint64_t m = A(1);
    pthread_cond_t *cv = cnd_get(A(0));
    pthread_mutex_t *pm = mtx_get(m);
    if (!cv || !pm) RET(THRD_ERROR);
    uint64_t saved = cnd_wait_begin(m);
    pthread_cond_wait(cv, pm);
    cnd_wait_end(m, saved);
    RET(THRD_SUCCESS);
}
static void cnd_timedwait_(CPU *c)
{
    /* int _Cnd_timedwait(_Cnd_t, _Mtx_t, const xtime *abs)
     * xtime { long long sec; long nsec; } absolute system time. */
    uint64_t m = A(1), xt = A(2);
    pthread_cond_t *cv = cnd_get(A(0));
    pthread_mutex_t *pm = mtx_get(m);
    if (!cv || !pm || !xt) RET(THRD_ERROR);
    struct timespec ts;
    ts.tv_sec = (time_t)(int64_t)rd64(xt);
    ts.tv_nsec = (long)(int32_t)rd32(xt + 8);
    if (ts.tv_nsec < 0) ts.tv_nsec = 0;
    if (ts.tv_nsec > 999999999L) ts.tv_nsec = 999999999L;
    uint64_t saved = cnd_wait_begin(m);
    int r = pthread_cond_timedwait(cv, pm, &ts);
    cnd_wait_end(m, saved);
    RET(r == ETIMEDOUT ? THRD_TIMEDOUT : r == 0 ? THRD_SUCCESS : THRD_ERROR);
}

/* notify_all_at_thread_exit registry. Fires for threads started via
 * _Thrd_start below; threads created with Win32 CreateThread do not run
 * it (k32_sync.c owns that path) - documented limitation. */
#define CND_EXIT_MAX 16
typedef struct { uint64_t cnd, mtx, flag; } cnd_exit_t;
static __thread cnd_exit_t t_cnd_exit[CND_EXIT_MAX];
static __thread int t_cnd_exit_n;

static void cnd_do_broadcast(uint64_t cnd, uint64_t mtx, uint64_t flag)
{
    pthread_mutex_t *pm = mtx_get(mtx);
    if (pm) pthread_mutex_lock(pm);
    if (flag) wr32(flag, 1);
    pthread_cond_t *cv = cnd_get(cnd);
    if (cv) pthread_cond_broadcast(cv);
    if (pm) pthread_mutex_unlock(pm);
}
static void cnd_run_at_thread_exit(void)
{
    for (int i = 0; i < t_cnd_exit_n; i++)
        cnd_do_broadcast(t_cnd_exit[i].cnd, t_cnd_exit[i].mtx, t_cnd_exit[i].flag);
    t_cnd_exit_n = 0;
}
static void cnd_register_at_thread_exit_(CPU *c)
{
    if (t_cnd_exit_n < CND_EXIT_MAX) {
        t_cnd_exit[t_cnd_exit_n].cnd = A(0);
        t_cnd_exit[t_cnd_exit_n].mtx = A(1);
        t_cnd_exit[t_cnd_exit_n].flag = A(2);
        t_cnd_exit_n++;
    } else {
        w64_log("[rottr_msvcp] _Cnd_register_at_thread_exit: registry full, dropped");
    }
    RETV();
}
static void cnd_unregister_at_thread_exit_(CPU *c)
{
    uint64_t flag = A(0);
    for (int i = 0; i < t_cnd_exit_n; i++) {
        if (t_cnd_exit[i].flag == flag) {
            t_cnd_exit[i] = t_cnd_exit[--t_cnd_exit_n];
            break;
        }
    }
    RETV();
}
static void cnd_do_broadcast_at_thread_exit_(CPU *c)
{
    /* MSVC: void _Cnd_do_broadcast_at_thread_exit(void) - broadcasts the
     * condition variables registered by THIS thread via
     * _Cnd_register_at_thread_exit. It takes no arguments; treating the
     * leftover registers as (cnd, mtx, flag) wrote through a garbage
     * pointer on every std::thread exit. */
    (void)c;
    cnd_run_at_thread_exit();
    RETV();
}

/* ------------------------------------------------------------------ */
/* _Thrd_*: _Thrd_t { void *_Hnd; unsigned int _Id; } (16 bytes, passed
 * by invisible reference). _Hnd is our refcounted thread record. */
typedef struct {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    pthread_t th;
    uint64_t fn, arg, tid;
    uint32_t exit_code;
    int done, detached, joined, finalized;
} thrd_rec_t;

static void thrd_finalize(thrd_rec_t *r, uint32_t code)
{
    pthread_mutex_lock(&r->mu);
    if (!r->finalized) {
        r->finalized = 1;
        r->exit_code = code;
        r->done = 1;
        pthread_cond_broadcast(&r->cv);
    }
    int reap = r->detached;
    pthread_mutex_unlock(&r->mu);
    if (reap) {
        pthread_mutex_destroy(&r->mu);
        pthread_cond_destroy(&r->cv);
        free(r);
    }
}
static void thrd_cleanup(void *p)
{
    /* Runs on pthread_exit (guest ExitThread on a _Thrd_start thread)
     * as well as normal return via pthread_cleanup_pop(1) avoidance:
     * we pop(0) and finalize manually on the normal path. */
    thrd_rec_t *r = p;
    cnd_run_at_thread_exit();
    w64_thread_detach();
    thrd_finalize(r, 0);
}
static void *thrd_main(void *p)
{
    thrd_rec_t *r = p;
    w64_preset_tid = r->tid;
    CPU *c = w64_cpu();     /* guest stack, TEB, TLS, DLL_THREAD_ATTACH */
    uint32_t code = 0;
    pthread_cleanup_push(thrd_cleanup, r);
    code = (uint32_t)w64_call(c, r->fn, 1, r->arg);
    pthread_cleanup_pop(0);
    cnd_run_at_thread_exit();
    w64_thread_detach();
    thrd_finalize(r, code);
    return NULL;
}
static void thrd_start_(CPU *c)
{
    /* int _Thrd_start(_Thrd_t *thr, _Thrd_start_t func, void *arg) */
    uint64_t out = A(0), fn = A(1), arg = A(2);
    if (!out || !fn) RET(THRD_ERROR);
    thrd_rec_t *r = calloc(1, sizeof *r);
    if (!r) RET(THRD_NOMEM);
    pthread_mutex_init(&r->mu, NULL);
    pthread_cond_init(&r->cv, NULL);
    r->fn = fn;
    r->arg = arg;
    r->tid = w64_alloc_tid();
    pthread_attr_t at;
    pthread_attr_init(&at);
#ifdef W64_LAZY_JIT
    pthread_attr_setstacksize(&at, 8u << 20);
#else
    pthread_attr_setstacksize(&at, 64u << 20);  /* lifted frames: host stack */
#endif
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    int perr = pthread_create(&r->th, &at, thrd_main, r);
    pthread_attr_destroy(&at);
    if (perr) {
        w64_log("[rottr_msvcp] _Thrd_start: pthread_create failed err=%d", perr);
        pthread_mutex_destroy(&r->mu);
        pthread_cond_destroy(&r->cv);
        free(r);
        RET(THRD_ERROR);
    }
    wr64(out, (uint64_t)(uintptr_t)r);
    wr32(out + 8, (uint32_t)r->tid);
    RET(THRD_SUCCESS);
}
static thrd_rec_t *thrd_rec_of(uint64_t thr_ref)
{
    if (!thr_ref) return NULL;
    return (thrd_rec_t *)(uintptr_t)rd64(thr_ref);
}
static void thrd_detach_(CPU *c)
{
    thrd_rec_t *r = thrd_rec_of(A(0));
    if (!r) RET(THRD_ERROR);
    pthread_mutex_lock(&r->mu);
    r->detached = 1;
    int reap = r->done;
    pthread_mutex_unlock(&r->mu);
    if (reap) {
        pthread_mutex_destroy(&r->mu);
        pthread_cond_destroy(&r->cv);
        free(r);
    }
    RET(THRD_SUCCESS);
}
static void thrd_join_(CPU *c)
{
    /* int _Thrd_join(_Thrd_t thr, int *res) - real wait, replacing the
     * ue5_compat return-0 stub. */
    thrd_rec_t *r = thrd_rec_of(A(0));
    if (!r) RET(THRD_ERROR);
    pthread_mutex_lock(&r->mu);
    while (!r->done) pthread_cond_wait(&r->cv, &r->mu);
    uint32_t code = r->exit_code;
    int reap = !r->detached && !r->joined;
    r->joined = 1;
    pthread_mutex_unlock(&r->mu);
    if (A(1)) wr32(A(1), code);
    if (reap) {
        pthread_mutex_destroy(&r->mu);
        pthread_cond_destroy(&r->cv);
        free(r);
    }
    RET(THRD_SUCCESS);
}
static void thrd_sleep_(CPU *c)
{
    /* int _Thrd_sleep(const xtime *duration, xtime *remaining) */
    uint64_t xt = A(0), rem = A(1);
    if (!xt) RET(THRD_ERROR);
    struct timespec ts;
    ts.tv_sec = (time_t)(int64_t)rd64(xt);
    ts.tv_nsec = (long)(int32_t)rd32(xt + 8);
    if (ts.tv_sec < 0) ts.tv_sec = 0;
    if (ts.tv_nsec < 0) ts.tv_nsec = 0;
    struct timespec left = { 0, 0 };
    int r;
    while ((r = nanosleep(&ts, &left)) != 0 && errno == EINTR) ts = left;
    if (rem) {
        wr64(rem, (uint64_t)(r == 0 ? 0 : left.tv_sec));
        wr32(rem + 8, (uint32_t)(r == 0 ? 0 : left.tv_nsec));
    }
    RET(r == 0 ? THRD_SUCCESS : THRD_ERROR);
}

/* ------------------------------------------------------------------ */
/* Concurrency (PPL). Two distinct chore types share these names:
 *
 *  - _Chore (class, void _Schedule_chore(_Chore*)): polymorphic,
 *    vtable[0] is _Invoke(). Scheduling runs it inline on the calling
 *    thread: preserves the captured context/apartment and cannot lose
 *    work, at the cost of recursion depth on long continuation chains.
 *  - _Threadpool_chore (struct, int _Schedule_chore(_Threadpool_chore*)):
 *    NOT polymorphic. Layout (ppltaskscheduler.h, verified against the
 *    ROTTR _PPLTaskChore construction at 0x14061d8e0):
 *      +0x00 void *_M_work     (PTP_WORK, zero-init; filled by us)
 *      +0x08 void (__cdecl *_M_callback)(void *)
 *      +0x10 void *_M_arg
 *    The previous code treated this as _Chore, read the zero _M_work as
 *    a vtable ("bad chore ... vtable 0"), and returned success without
 *    ever running the callback, so the PPL task (DLC/bigfile scan
 *    continuation) never completed and boot crashed downstream.
 *    Real MSVCP submits it to the Win32 threadpool and returns 0 on
 *    success; the caller (_PPLTaskChore::_Schedule) releases + frees
 *    the chore and throws if we return nonzero. We run the callback
 *    on its own guest thread, like TrySubmitThreadpoolCallback in
 *    gms2_compat.c. The callback owns the chore (it deletes it, which
 *    calls _Release_chore), so after a successful spawn we must not
 *    touch the chore again. _M_work holds a host token freed by
 *    _Release_chore (CloseThreadpoolWork analogue; does not wait). */
static void schedule_chore_(CPU *c)
{
    uint64_t chore = A(0);
    if (!chore) RETV();
    uint64_t vt = rd64(chore);
    uint64_t invoke = vt > 0x10000 ? rd64(vt) : 0;
    if (invoke > 0x10000) w64_call(c, invoke, 1, chore);
    else w64_log("[rottr_msvcp] _Schedule_chore: bad chore %#llx vtable %#llx",
                 (unsigned long long)chore, (unsigned long long)vt);
    RETV();
}
static void release_chore_(CPU *c) { (void)c; RETV(); }

#define TPCHORE_MAGIC 0x54504348u   /* 'TPCH' */
typedef struct { uint32_t magic; } tpchore_work_t;
typedef struct { uint64_t cb, arg; } tpchore_run_t;
static void *tpchore_main(void *arg)
{
    tpchore_run_t *r = arg;
    CPU *c = w64_cpu();             /* guest stack, TEB, TLS, DLL_THREAD_ATTACH */
    w64_call(c, r->cb, 1, r->arg);
    w64_thread_detach();
    free(r);
    return NULL;
}
/* Returns 0 on success (callback will run), nonzero on failure. */
static int tpchore_submit(uint64_t chore)
{
    uint64_t cb = rd64(chore + 8), arg = rd64(chore + 0x10);
    if (cb <= 0x10000) {
        w64_log("[rottr_msvcp] _Schedule_chore: bad _Threadpool_chore %#llx callback %#llx",
                (unsigned long long)chore, (unsigned long long)cb);
        return 1;
    }
    tpchore_work_t *work = malloc(sizeof *work);
    tpchore_run_t *r = malloc(sizeof *r);
    if (!work || !r) { free(work); free(r); return 1; }
    work->magic = TPCHORE_MAGIC;
    r->cb = cb; r->arg = arg;
    wr64(chore, (uint64_t)(uintptr_t)work);   /* before spawn: callback may release/free chore */
    pthread_attr_t at;
    pthread_attr_init(&at);
#ifdef W64_LAZY_JIT
    pthread_attr_setstacksize(&at, 8u << 20);
#else
    pthread_attr_setstacksize(&at, 64u << 20);   /* lifted frames live on the host stack */
#endif
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    pthread_t th;
    int perr = pthread_create(&th, &at, tpchore_main, r);
    pthread_attr_destroy(&at);
    if (perr) {
        /* Chore still owned by caller on failure: it releases + frees it,
         * and _Release_chore frees the token. Drop our run record. */
        free(r);
        return 1;
    }
    return 0;
}
static void schedule_threadpool_chore_(CPU *c)
{
    uint64_t chore = A(0);
    RET(chore ? tpchore_submit(chore) : 1);
}
static void reschedule_threadpool_chore_(CPU *c)
{
    /* int _Reschedule_chore(const _Threadpool_chore *): submit the work
     * object again. Only meaningful after a successful schedule. */
    uint64_t chore = A(0);
    if (!chore) RET(1);
    tpchore_work_t *work = (tpchore_work_t *)(uintptr_t)rd64(chore);
    if (!work || work->magic != TPCHORE_MAGIC) RET(1);
    /* tpchore_submit would replace _M_work and leak the old token; the
     * callback/arg are unchanged, so spawn directly. */
    uint64_t cb = rd64(chore + 8), arg = rd64(chore + 0x10);
    if (cb <= 0x10000) RET(1);
    tpchore_run_t *r = malloc(sizeof *r);
    if (!r) RET(1);
    r->cb = cb; r->arg = arg;
    pthread_attr_t at;
    pthread_attr_init(&at);
#ifdef W64_LAZY_JIT
    pthread_attr_setstacksize(&at, 8u << 20);
#else
    pthread_attr_setstacksize(&at, 64u << 20);
#endif
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    pthread_t th;
    int perr = pthread_create(&th, &at, tpchore_main, r);
    pthread_attr_destroy(&at);
    if (perr) { free(r); RET(1); }
    RET(0);
}
static void release_threadpool_chore_(CPU *c)
{
    uint64_t chore = A(0);
    if (chore) {
        tpchore_work_t *work = (tpchore_work_t *)(uintptr_t)rd64(chore);
        if (work && work->magic == TPCHORE_MAGIC) {
            wr64(chore, 0);
            free(work);
        }
    }
    RETV();
}
static void concrt_current_thread_id_(CPU *c) { RET((uint32_t)w64_thread_id()); }
static void context_callback_capture_(CPU *c)
{
    if (A(0)) wr64(A(0), w64_thread_id());
    RETV();
}
static void context_callback_reset_(CPU *c)
{
    if (A(0)) wr64(A(0), 0);
    RETV();
}
static void context_callback_call_(CPU *c)
{
    /* void _CallInContext(void (__cdecl *fn)(void *), void *ctx) const */
    uint64_t fn = A(1), ctx = A(2);
    if (fn > 0x10000) w64_call(c, fn, 1, ctx);
    RETV();
}
static void task_continuation_context_ctor_(CPU *c)
{
    /* { _ContextCallback (8 bytes); bool _M_fHasPresetContext; } = 16 */
    if (A(0)) { wr64(A(0), 0); wr64(A(0) + 8, 0); }
    RET(A(0));
}
static void task_continuation_context_ctor_ctx_(CPU *c)
{
    if (A(0)) {
        wr64(A(0), A(1) ? rd64(A(1)) : 0);
        wr64(A(0) + 8, 1);     /* has preset context */
    }
    RET(A(0));
}

/* ------------------------------------------------------------------ */
/* basic_streambuf<char> bump ops (wide versions exist in ue5_compat). */
static void sb_gbump_(CPU *c)
{
    uint64_t s = A(0);
    int32_t off = AI(1);
    uint64_t gp = s ? rd64(s + 0x38) : 0, gc = s ? rd64(s + 0x50) : 0;
    if (gp && gc) {
        wr64(gp, rd64(gp) + (int64_t)off);
        wr32(gc, (uint32_t)((int32_t)rd32(gc) - off));
    }
    RETV();
}
static void sb_pbump_(CPU *c)
{
    uint64_t s = A(0);
    int32_t off = AI(1);
    uint64_t pp = s ? rd64(s + 0x40) : 0, pc = s ? rd64(s + 0x58) : 0;
    if (pp && pc) {
        wr64(pp, rd64(pp) + (int64_t)off);
        wr32(pc, (uint32_t)((int32_t)rd32(pc) - off));
    }
    RETV();
}
static void sb_sbumpc_(CPU *c)
{
    uint64_t s = A(0);
    uint64_t gp = s ? rd64(s + 0x38) : 0, gc = s ? rd64(s + 0x50) : 0;
    if (gp && gc && (int32_t)rd32(gc) > 0 && rd64(gp)) {
        uint64_t p = rd64(gp);
        int ch = rd8(p);
        wr64(gp, p + 1);
        wr32(gc, rd32(gc) - 1);
        RET((uint32_t)ch);
    }
    /* Buffer empty: guest virtual uflow() at vtable[7], like ue5_compat. */
    uint64_t vt = s ? rd64(s) : 0;
    if (vt > 0x10000) {
        uint64_t uf = rd64(vt + 7 * 8);
        if (uf > 0x10000) RET((uint32_t)w64_call(c, uf, 1, s));
    }
    RET((uint32_t)-1);
}

/* basic_ios<char>::setstate/clear: ue5_compat registers setstate as a
 * no-op (u_retv_) while the wide version is real. That hung ROTTR boot:
 * the DLC/bigfile scan thread loops std::getline over bigfile.000.nfo
 * while ios_base::good(); getline reports EOF via setstate(eofbit|
 * failbit), which was dropped, so good() stayed true and getline spun
 * forever at EOF (main thread Sleep-polling scan completion, IO thread
 * idle). _Mystate is at ios+0x10, matching ios_good_/istream_get1_. */
static void ios_setstate_(CPU *c)
{
    uint64_t ios = A(0);
    if (ios) {
        uint32_t st = rd32(ios + 0x10) | (uint32_t)AI(1);
        wr32(ios + 0x10, st);
        static int logged;
        if (logged < 20) { logged++; w64_log("[ios] setstate(%d) -> state %u", AI(1), st); }
    }
    RETV();
}
static void ios_clear_(CPU *c)
{
    uint64_t ios = A(0);
    if (ios) {
        uint32_t st = (uint32_t)AI(1);
        if (!rd64(ios + 0x48)) st |= 4u;   /* badbit if no streambuf */
        wr32(ios + 0x10, st);
    }
    RETV();
}

/* basic_istream<char>::seekg(off, dir): forward to the streambuf's
 * virtual seekoff (vtable[10], returns fpos via sret), set failbit if
 * it reports -1. */
static uint64_t stream_get_ios(uint64_t self)
{
    if (!self) return 0;
    uint64_t vbptr = rd64(self);
    if (vbptr < 0x10000) return 0;
    int32_t off = (int32_t)rd32(vbptr + 4);
    if (off < 0 || off > 0x1000) return 0;
    return self + (uint64_t)off;
}
static void istream_seekg_off_(CPU *c)
{
    uint64_t self = A(0), off = A(1), dir = A(2);
    uint64_t ios = stream_get_ios(self);
    uint64_t sb = ios ? rd64(ios + 0x48) : 0;
    if (ios) wr32(ios + 0x10, rd32(ios + 0x10) & ~1u);    /* clear eofbit */
    int ok = 0;
    uint64_t vt = sb ? rd64(sb) : 0;
    if (vt > 0x10000) {
        uint64_t seekoff = rd64(vt + 10 * 8);
        if (seekoff > 0x10000) {
            uint64_t fpos[3] = { 0, 0, 0 };
            w64_call(c, seekoff, 5, sb, (uint64_t)(uintptr_t)fpos, off, dir,
                     1ull /* ios_base::in */);
            ok = (int64_t)fpos[0] != -1;
        }
    }
    if (!ok && ios) wr32(ios + 0x10, rd32(ios + 0x10) | 2u);   /* failbit */
    RET(self);
}

/* setw: _Smanip<long long> { fn, arg }; fn sets ios_base::_Wide (+0x28). */
static void smanip_width_(CPU *c)
{
    if (A(0)) wr64(A(0) + 0x28, A(1));
    RETV();
}
static uint64_t g_smanip_width_va;
static void setw_(CPU *c)
{
    uint64_t sr = A(0), arg = A(1);
    if (!g_smanip_width_va)
        g_smanip_width_va = w64_hostfn("std::_smanip_width", smanip_width_);
    if (sr) { wr64(sr, g_smanip_width_va); wr64(sr + 8, arg); }
    RET(sr);
}

/* ------------------------------------------------------------------ */
/* Locale: our own _Locimp/facet pair with the same layout ue5_compat
 * fabricates (vtable, _Refs, _Facetvec, _Facetcount, _Catmask, name),
 * for _Makeloc/_New_Locimp. _Getfacet in ue5_compat ignores `this`, so
 * mixing the two fabrications is harmless. */
static uint64_t g_locimp[16];
static uint64_t g_locimp_vtbl[8];
static uint64_t g_facet[8];
static uint64_t g_facet_vtbl[8];
static uint64_t g_facet_vec[32];
static int g_loc_inited;
static void init_locale(void)
{
    if (g_loc_inited) return;
    g_loc_inited = 1;
    uint64_t fn_retv = w64_hostfn("rottr_locale::noop", ret_void_);
    uint64_t fn_ret0 = w64_hostfn("rottr_locale::ret0", ret_zero_);
    for (int i = 0; i < 8; i++) {
        g_facet_vtbl[i] = fn_ret0;
        g_locimp_vtbl[i] = fn_ret0;
    }
    /* facet vtable: [0] dtor, [1] _Incref, [2] _Decref */
    g_facet_vtbl[0] = fn_retv;
    g_facet_vtbl[1] = fn_retv;
    g_facet_vtbl[2] = fn_ret0;
    g_locimp_vtbl[0] = fn_retv;
    g_locimp_vtbl[1] = fn_retv;
    g_locimp_vtbl[2] = fn_ret0;
    g_facet[0] = (uint64_t)(uintptr_t)g_facet_vtbl;
    g_facet[1] = 1;
    for (int i = 0; i < 32; i++) g_facet_vec[i] = (uint64_t)(uintptr_t)g_facet;
    g_locimp[0] = (uint64_t)(uintptr_t)g_locimp_vtbl;
    g_locimp[1] = 1;
    g_locimp[2] = (uint64_t)(uintptr_t)g_facet_vec;
    g_locimp[3] = 32;
    g_locimp[4] = 0x3Fu;    /* _Catmask = LC_ALL */
    /* +0x28 _Name (_Yarn<char>): heap-owned, _Yarn assign frees old ptr. */
    g_locimp[5] = (uint64_t)(uintptr_t)strdup("C");
}
static void locimp_new_(CPU *c)
{
    /* static _Locimp *_New_Locimp(const _Locimp &old): keep identity of
     * the source object when there is one (ue5_compat returns its global
     * regardless); fall back to our global. */
    init_locale();
    RET(A(0) ? A(0) : (uint64_t)(uintptr_t)g_locimp);
}
static void locimp_makeloc_(CPU *c)
{
    /* static _Locimp *_Makeloc(const _Locinfo &, int cat, _Locimp *loc,
     * const locale *): reuse the supplied _Locimp if present. */
    init_locale();
    RET(A(2) ? A(2) : (uint64_t)(uintptr_t)g_locimp);
}
/* _Locinfo: only _Getcoll is out-of-line in practice; keep the object
 * zeroed (a zero _Collvec means "C" collation to _Strcoll/_Strxfrm).
 * Guest locale ctor (ROTTR 0x140fb7320) constructs _Locinfo(cat, name)
 * on its stack (0x68 bytes at rsp+0x30) and inline-reads the name
 * pointer at +0x58 (fallback buffer +0x60) to reject "*". Zeroing only
 * the first 16 bytes left that pointer as uninitialized stack garbage.
 * Zero the whole object and store a heap copy of the name at +0x58. */
static void locinfo_init_(uint64_t self, uint64_t name)
{
    if (!self) return;
    for (int i = 0; i < 0x68; i += 8) wr64(self + i, 0);
    const char *n = name ? (const char *)(uintptr_t)name : "C";
    wr64(self + 0x58, (uint64_t)(uintptr_t)strdup(n));
}
static void locinfo_ctor_name_(CPU *c) /* _Locinfo(const char *) */
{
    locinfo_init_(A(0), A(1));
    RET(A(0));
}
static void locinfo_ctor_cat_(CPU *c) /* _Locinfo(int, const char *) */
{
    locinfo_init_(A(0), A(2));
    RET(A(0));
}
static void locinfo_dtor_(CPU *c) { RETV(); }
static void locinfo_getcoll_(CPU *c)
{
    uint64_t sr = A(1);     /* member UDT return: this=A(0), sret=A(1) */
    if (sr) { wr64(sr, 0); wr64(sr + 8, 0); }
    RET(sr);
}
static void facet_ctor_(CPU *c)
{
    /* locale::facet::facet(size_t refs): vtable + _Refs at +8. The
     * derived facet ctor overwrites the vtable right after. */
    init_locale();
    if (A(0)) {
        wr64(A(0), (uint64_t)(uintptr_t)g_facet_vtbl);
        wr64(A(0) + 8, A(1));
    }
    RET(A(0));
}
static void facet_dtor_(CPU *c) { RETV(); }

/* _Yarn<char>::c_str: _Myptr at +0 (ue5_compat assign stores strdup). */
static void yarn_c_str_(CPU *c)
{
    uint64_t p = A(0) ? rd64(A(0)) : 0;
    RET(p ? p : (uint64_t)(uintptr_t)"");
}

/* _Strxfrm/_Strcoll: "C" locale semantics via the host C library.
 * _Collvec argument ignored (always the zero/"C" collation here). */
static void strxfrm_(CPU *c)
{
    /* size_t _Strxfrm(char *dst, size_t size, const char *src, const _Collvec *) */
    if (!A(2)) RET(0);
    RET(strxfrm(AP(0), AS(2), (size_t)A(1)));
}
static int coll_cmp(const uint8_t *a, size_t na, const uint8_t *b, size_t nb)
{
    size_t n = na < nb ? na : nb;
    int r = n ? memcmp(a, b, n) : 0;
    if (r) return r;
    return na < nb ? -1 : na > nb ? 1 : 0;
}
static void strcoll_(CPU *c)
{
    /* int _Strcoll(const char *f1, const char *l1, const char *f2,
     *              const char *l2, const _Collvec *) */
    uint64_t f1 = A(0), l1 = A(1), f2 = A(2), l2 = A(3);
    if (!f1 || !f2) RET(0);
    size_t n1 = l1 ? (size_t)(l1 - f1) : strlen(AS(0));
    size_t n2 = l2 ? (size_t)(l2 - f2) : strlen(AS(2));
    RET((uint32_t)coll_cmp(AP(0), n1, AP(2), n2));
}
static void wcsxfrm_(CPU *c)
{
    /* size_t _Wcsxfrm(wchar_t *dst, size_t size, const wchar_t *src, const _Collvec *) */
    uint64_t dst = A(0), size = A(1), src = A(2);
    if (!src) RET(0);
    size_t n = 0;
    while (rd16(src + 2 * n)) n++;
    if (dst && size) {
        size_t k = n < size - 1 ? n : size - 1;
        for (size_t i = 0; i < k; i++) wr16(dst + 2 * i, rd16(src + 2 * i));
        wr16(dst + 2 * k, 0);
    }
    RET(n);
}
static void wcscoll_(CPU *c)
{
    uint64_t f1 = A(0), l1 = A(1), f2 = A(2), l2 = A(3);
    if (!f1 || !f2) RET(0);
    size_t n1 = 0, n2 = 0;
    if (l1) n1 = (size_t)(l1 - f1) / 2;
    else while (rd16(f1 + 2 * n1)) n1++;
    if (l2) n2 = (size_t)(l2 - f2) / 2;
    else while (rd16(f2 + 2 * n2)) n2++;
    size_t n = n1 < n2 ? n1 : n2;
    for (size_t i = 0; i < n; i++) {
        uint16_t a = rd16(f1 + 2 * i), b = rd16(f2 + 2 * i);
        if (a != b) RET((uint32_t)(a < b ? -1 : 1));
    }
    RET((uint32_t)(n1 < n2 ? -1 : n1 > n2 ? 1 : 0));
}

/* ------------------------------------------------------------------ */
/* ctype. MSVC ctype_base mask bits (same mapping as ue5_compat):
 * upper=1 lower=2 digit=4 space=8 punct=16 cntrl=32 blank=64 xdigit=128;
 * alpha/alnum/graph/print are composites of those bits. ASCII only,
 * matching the fabricated "C" locale. */
static uint16_t ctype_mask_of(int ch)
{
    if (ch < 0 || ch > 127) return 0;
    uint16_t m = 0;
    if (ch >= 'A' && ch <= 'Z') m |= 0x01;
    if (ch >= 'a' && ch <= 'z') m |= 0x02;
    if (ch >= '0' && ch <= '9') m |= 0x04;
    if (ch == ' ' || (ch >= 9 && ch <= 13)) m |= 0x08;
    if ((ch >= 33 && ch <= 47) || (ch >= 58 && ch <= 64) ||
        (ch >= 91 && ch <= 96) || (ch >= 123 && ch <= 126)) m |= 0x10;
    if (ch < 32 || ch == 127) m |= 0x20;
    if (ch == ' ' || ch == '\t') m |= 0x40;
    if ((ch >= '0' && ch <= '9') || (ch >= 'A' && ch <= 'F') ||
        (ch >= 'a' && ch <= 'f')) m |= 0x80;
    return m;
}
static void ctype_c_is_(CPU *c)
{
    RET((ctype_mask_of((uint8_t)A(2)) & (uint16_t)A(1)) ? 1 : 0);
}
static void ctype_c_is_range_(CPU *c)
{
    /* const char *is(const char *f, const char *l, mask *dst) const */
    uint64_t f = A(1), l = A(2), dst = A(3);
    while (f < l) {
        wr16(dst, ctype_mask_of(rd8(f)));
        f++;
        dst += 2;
    }
    RET(l);
}
static void ctype_c_tolower_(CPU *c) { RET((uint32_t)tolower((uint8_t)A(1))); }
static void ctype_c_toupper_(CPU *c) { RET((uint32_t)toupper((uint8_t)A(1))); }
static void ctype_c_tolower_range_(CPU *c)
{
    uint64_t f = A(1), l = A(2), dst = A(3);
    while (f < l) { wr8(dst, (uint8_t)tolower(rd8(f))); f++; dst++; }
    RET(dst);
}
static void ctype_c_toupper_range_(CPU *c)
{
    uint64_t f = A(1), l = A(2), dst = A(3);
    while (f < l) { wr8(dst, (uint8_t)toupper(rd8(f))); f++; dst++; }
    RET(dst);
}
static void ctype_w_toupper_(CPU *c)
{
    uint16_t ch = (uint16_t)A(1);
    RET((ch >= 'a' && ch <= 'z') ? (uint16_t)(ch - 32) : ch);
}
static void ctype_w_toupper_range_(CPU *c)
{
    uint64_t f = A(1), l = A(2), dst = A(3);
    while (f < l) {
        uint16_t ch = rd16(f);
        wr16(dst, (ch >= 'a' && ch <= 'z') ? (uint16_t)(ch - 32) : ch);
        f += 2;
        dst += 2;
    }
    RET(dst);
}

/* ------------------------------------------------------------------ */
/* Data imports (see header comment: chain rottr_msvcp_data_import from
 * ue5_compat's w64_data_import or modules.c). */
static int64_t g_badoff = -1;
static uint64_t g_id_codecvt_c = 1, g_id_codecvt_w = 2;
static uint64_t g_id_ctype_c = 3, g_id_ctype_w = 4;
static uint64_t g_id_collate_c = 5, g_id_collate_w = 6;
static uint64_t g_raise_handler = 0;
static uint64_t g_ios_base_vtbl[8];
static uint64_t g_basic_ios_vtbl[8];
static int g_vtbl_inited;
static void init_vtbls(void)
{
    if (g_vtbl_inited) return;
    g_vtbl_inited = 1;
    uint64_t fn_retv = w64_hostfn("rottr_ios::noop", ret_void_);
    for (int i = 0; i < 8; i++) {
        g_ios_base_vtbl[i] = fn_retv;
        g_basic_ios_vtbl[i] = fn_retv;
    }
}

uint64_t rottr_msvcp_data_import(const char *dll, const char *name)
{
    if (!dll || !name || strcasecmp(dll, "MSVCP140.dll") != 0) return 0;
    if (!strcmp(name, "?_BADOFF@std@@3_JB"))
        return (uint64_t)(uintptr_t)&g_badoff;
    if (!strcmp(name, "?id@?$ctype@D@std@@2V0locale@2@A"))
        return (uint64_t)(uintptr_t)&g_id_ctype_c;
    if (!strcmp(name, "?id@?$ctype@_W@std@@2V0locale@2@A"))
        return (uint64_t)(uintptr_t)&g_id_ctype_w;
    if (!strcmp(name, "?id@?$codecvt@DDU_Mbstatet@@@std@@2V0locale@2@A"))
        return (uint64_t)(uintptr_t)&g_id_codecvt_c;
    if (!strcmp(name, "?id@?$codecvt@_WDU_Mbstatet@@@std@@2V0locale@2@A"))
        return (uint64_t)(uintptr_t)&g_id_codecvt_w;
    if (!strcmp(name, "?id@?$collate@D@std@@2V0locale@2@A"))
        return (uint64_t)(uintptr_t)&g_id_collate_c;
    if (!strcmp(name, "?id@?$collate@_W@std@@2V0locale@2@A"))
        return (uint64_t)(uintptr_t)&g_id_collate_w;
    if (!strcmp(name, "?_Raise_handler@std@@3P6AXAEBVexception@stdext@@@ZEA"))
        return (uint64_t)(uintptr_t)&g_raise_handler;
    if (!strcmp(name, "??_7ios_base@std@@6B@")) {
        init_vtbls();
        return (uint64_t)(uintptr_t)g_ios_base_vtbl;
    }
    if (!strcmp(name, "??_7?$basic_ios@DU?$char_traits@D@std@@@std@@6B@") ||
        !strcmp(name, "??_7?$basic_ios@_WU?$char_traits@_W@std@@@std@@6B@")) {
        init_vtbls();
        return (uint64_t)(uintptr_t)g_basic_ios_vtbl;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
#define R(fn, impl) { "MSVCP140.dll", fn, impl }
static const w64_export_t rottr_msvcp_exports[] = {
    R("?_Xregex_error@std@@YAXW4error_type@regex_constants@1@@Z", xregex_error_),
    R("?_Throw_future_error@std@@YAXH@Z", throw_future_error_),
    R("?_Rethrow_future_exception@std@@YAXVexception_ptr@1@@Z", rethrow_future_exception_),
    R("?_Random_device@std@@YAIXZ", random_device_),
    R("?_Xtime_get_ticks@std@@YA_JXZ", xtime_get_ticks_),
    R("_Query_perf_counter", query_perf_counter_),
    R("_Query_perf_frequency", query_perf_frequency_),
    /* exception_ptr */
    R("__ExceptionPtrCreate", excptr_create_),
    R("__ExceptionPtrDestroy", excptr_destroy_),
    R("__ExceptionPtrCopy", excptr_copy_),
    R("__ExceptionPtrToBool", excptr_tobool_),
    R("__ExceptionPtrCopyException", excptr_copy_exception_),
    R("__ExceptionPtrCurrentException", excptr_current_exception_),
    R("__ExceptionPtrRethrow", excptr_rethrow_),
    /* mutex / condition variable / thread (xthreads) */
    R("_Mtx_init", mtx_init_),
    R("_Mtx_destroy", mtx_destroy_),
    R("_Mtx_trylock", mtx_trylock_),
    R("_Mtx_current_owns", mtx_current_owns_),
    R("_Mtx_lock", mtx_lock_),                  /* shadows ue5_compat */
    R("_Mtx_unlock", mtx_unlock_),              /* shadows ue5_compat */
    R("_Mtx_init_in_situ", mtx_init_in_situ_),  /* shadows ue5_compat */
    R("_Mtx_destroy_in_situ", mtx_destroy_in_situ_),
    R("_Cnd_init", cnd_init_),
    R("_Cnd_destroy", cnd_destroy_),
    R("_Cnd_signal", cnd_signal_),
    R("_Cnd_timedwait", cnd_timedwait_),
    R("_Cnd_register_at_thread_exit", cnd_register_at_thread_exit_),
    R("_Cnd_unregister_at_thread_exit", cnd_unregister_at_thread_exit_),
    R("_Cnd_wait", cnd_wait_),                  /* shadows ue5_compat */
    R("_Cnd_broadcast", cnd_broadcast_),        /* shadows ue5_compat */
    R("_Cnd_init_in_situ", cnd_init_in_situ_),  /* shadows ue5_compat */
    R("_Cnd_destroy_in_situ", cnd_destroy_in_situ_),
    R("_Cnd_do_broadcast_at_thread_exit", cnd_do_broadcast_at_thread_exit_),
    R("_Thrd_start", thrd_start_),
    R("_Thrd_detach", thrd_detach_),
    R("_Thrd_join", thrd_join_),                /* shadows ue5_compat stub */
    R("_Thrd_sleep", thrd_sleep_),
    /* Concurrency (PPL) */
    R("?_Schedule_chore@details@Concurrency@@YAXPEAV_Chore@12@@Z", schedule_chore_),
    R("?_Release_chore@details@Concurrency@@YAXPEAV_Chore@12@@Z", release_chore_),
    R("?GetCurrentThreadId@details@Concurrency@@YAIXZ", concrt_current_thread_id_),
    R("?GetCurrentThreadId@Concurrency@@YAIXZ", concrt_current_thread_id_),
    R("?_CallInContext@_ContextCallback@details@Concurrency@@QEBAXP6AXPEAX@Z0@Z", context_callback_call_),
    R("?_Reset@_ContextCallback@details@Concurrency@@QEAAXXZ", context_callback_reset_),
    R("?_Capture@_ContextCallback@details@Concurrency@@QEAAXXZ", context_callback_capture_),
    R("??0task_continuation_context@Concurrency@@QEAA@XZ", task_continuation_context_ctor_),
    R("??0task_continuation_context@Concurrency@@QEAA@AEBV_ContextCallback@details@1@@Z", task_continuation_context_ctor_ctx_),
    /* _TaskEventLogger: diagnostics only, all no-ops */
    R("?_LogScheduleTask@_TaskEventLogger@details@Concurrency@@SAXPEAXH@Z", ret_void_),
    R("?_LogScheduleTask@_TaskEventLogger@details@Concurrency@@SAXPEAX@Z", ret_void_),
    R("?_LogCancelTask@_TaskEventLogger@details@Concurrency@@SAXPEAX@Z", ret_void_),
    R("?_LogTaskCompleted@_TaskEventLogger@details@Concurrency@@SAXPEAX@Z", ret_void_),
    R("?_LogTaskExecutionCompleted@_TaskEventLogger@details@Concurrency@@SAXPEAX@Z", ret_void_),
    R("?_LogWorkItemStarted@_TaskEventLogger@details@Concurrency@@SAXPEAX@Z", ret_void_),
    R("?_LogWorkItemCompleted@_TaskEventLogger@details@Concurrency@@SAXPEAX@Z", ret_void_),
    /* char streambuf / istream / manipulators */
    R("?gbump@?$basic_streambuf@DU?$char_traits@D@std@@@std@@IEAAXH@Z", sb_gbump_),
    R("?pbump@?$basic_streambuf@DU?$char_traits@D@std@@@std@@IEAAXH@Z", sb_pbump_),
    R("?sbumpc@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QEAAHXZ", sb_sbumpc_),
    R("?seekg@?$basic_istream@DU?$char_traits@D@std@@@std@@QEAAAEAV12@_JH@Z", istream_seekg_off_),
    R("?setstate@?$basic_ios@DU?$char_traits@D@std@@@std@@QEAAXH_N@Z", ios_setstate_), /* shadows ue5_compat no-op */
    R("?clear@?$basic_ios@DU?$char_traits@D@std@@@std@@QEAAXH_N@Z", ios_clear_),       /* shadows ue5_compat no-op */
    R("?setw@std@@YA?AU?$_Smanip@_J@1@_J@Z", setw_),
    /* locale internals */
    R("??0_Locinfo@std@@QEAA@PEBD@Z", locinfo_ctor_name_),
    R("??0_Locinfo@std@@QEAA@HPEBD@Z", locinfo_ctor_cat_),
    R("??1_Locinfo@std@@QEAA@XZ", locinfo_dtor_),
    R("?_Getcoll@_Locinfo@std@@QEAA?AU_Collvec@2@XZ", locinfo_getcoll_),
    R("?_Getcoll@_Locinfo@std@@QEBA?AU_Collvec@2@XZ", locinfo_getcoll_),
    R("?_New_Locimp@_Locimp@locale@std@@CAPEAV123@AEBV123@@Z", locimp_new_),
    R("?_Makeloc@_Locimp@locale@std@@CAPEAV123@AEBV_Locinfo@3@HPEAV123@PEBV23@@Z", locimp_makeloc_),
    R("??0facet@locale@std@@IEAA@_K@Z", facet_ctor_),
    R("??0facet@locale@std@@QEAA@_K@Z", facet_ctor_),
    R("??1facet@locale@std@@MEAA@XZ", facet_dtor_),
    R("?c_str@?$_Yarn@D@std@@QEBAPEBDXZ", yarn_c_str_),
    R("?c_str@?$_Yarn@_W@std@@QEBAPEB_WXZ", yarn_c_str_),
    R("?_Strxfrm@std@@YA_KPEAD_KPEBDPEBU_Collvec@1@@Z", strxfrm_),
    R("?_Strcoll@std@@YAHPEBD000PEBU_Collvec@1@@Z", strcoll_),
    R("?_Wcsxfrm@std@@YA_KPEA_W_KPEB_WPEBU_Collvec@1@@Z", wcsxfrm_),
    R("?_Wcscoll@std@@YAHPEB_W000PEBU_Collvec@1@@Z", wcscoll_),
    /* ctype */
    R("?toupper@?$ctype@_W@std@@QEBA_W_W@Z", ctype_w_toupper_),
    R("?toupper@?$ctype@_W@std@@QEBAPEB_WPEB_W0PEA_W@Z", ctype_w_toupper_range_),
    R("?tolower@?$ctype@D@std@@QEBADD@Z", ctype_c_tolower_),
    R("?tolower@?$ctype@D@std@@QEBAPEBDPEBD0PEAD@Z", ctype_c_tolower_range_),
    R("?toupper@?$ctype@D@std@@QEBADD@Z", ctype_c_toupper_),
    R("?toupper@?$ctype@D@std@@QEBAPEBDPEBD0PEAD@Z", ctype_c_toupper_range_),
    R("?is@?$ctype@D@std@@QEBA_NFD@Z", ctype_c_is_),
    R("?is@?$ctype@D@std@@QEBAPEBDPEBD0PEAF@Z", ctype_c_is_range_),
    /* exact census manglings (aliases) */
    R("?__ExceptionPtrCreate@@YAXPEAX@Z", excptr_create_),
    R("?__ExceptionPtrDestroy@@YAXPEAX@Z", excptr_destroy_),
    R("?__ExceptionPtrCopy@@YAXPEAXPEBX@Z", excptr_copy_),
    R("?__ExceptionPtrToBool@@YA_NPEBX@Z", excptr_tobool_),
    R("?_Schedule_chore@details@Concurrency@@YAHPEAU_Threadpool_chore@12@@Z", schedule_threadpool_chore_),
    R("?_Reschedule_chore@details@Concurrency@@YAHPEBU_Threadpool_chore@12@@Z", reschedule_threadpool_chore_),
    R("?_Release_chore@details@Concurrency@@YAXPEAU_Threadpool_chore@12@@Z", release_threadpool_chore_),
    R("?GetCurrentThreadId@platform@details@Concurrency@@YAJXZ", concrt_current_thread_id_),
    R("?_CallInContext@_ContextCallback@details@Concurrency@@QEBAXV?$function@$$A6AXXZ@std@@_N@Z", context_callback_call_),
    R("?_Reset@_ContextCallback@details@Concurrency@@AEAAXXZ", context_callback_reset_),
    R("?_Capture@_ContextCallback@details@Concurrency@@AEAAXXZ", context_callback_capture_),
    R("??0task_continuation_context@Concurrency@@AEAA@XZ", task_continuation_context_ctor_),
    R("?_LogScheduleTask@_TaskEventLogger@details@Concurrency@@QEAAX_N@Z", ret_void_),
    R("?_LogCancelTask@_TaskEventLogger@details@Concurrency@@QEAAXXZ", ret_void_),
    R("?_LogTaskCompleted@_TaskEventLogger@details@Concurrency@@QEAAXXZ", ret_void_),
    R("?_LogTaskExecutionCompleted@_TaskEventLogger@details@Concurrency@@QEAAXXZ", ret_void_),
    R("?_LogWorkItemStarted@_TaskEventLogger@details@Concurrency@@QEAAXXZ", ret_void_),
    R("?_LogWorkItemCompleted@_TaskEventLogger@details@Concurrency@@QEAAXXZ", ret_void_),
    R("?_Throw_future_error@std@@YAXAEBVerror_code@1@@Z", throw_future_error_),
    R("?_New_Locimp@_Locimp@locale@std@@CAPEAV123@_N@Z", locimp_new_),
    R("?toupper@?$ctype@_W@std@@QEBAPEB_WPEA_WPEB_W@Z", ctype_w_toupper_range_),
    R("?tolower@?$ctype@D@std@@QEBAPEBDPEADPEBD@Z", ctype_c_tolower_range_),
    R("?_Getcoll@_Locinfo@std@@QEBA?AU_Collvec@@XZ", locinfo_getcoll_),
    R("_Xtime_get_ticks", xtime_get_ticks_),
    { NULL, NULL, NULL }
};
#undef R

__attribute__((constructor(101))) static void rottr_msvcp_init(void)
{
    w64_register(rottr_msvcp_exports);
}
