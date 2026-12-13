/*
 * ue5_compat.c - Unreal Engine 5.4 Win64 compatibility exports:
 * UCRT, VCRUNTIME140, MSVCP140 concurrency/RTTI, KERNEL32, USER32, SHLWAPI, ole32, UxTheme, etc.
 */
#define _GNU_SOURCE
#include "w64.h"
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <locale.h>
#include <math.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <wctype.h>

extern FILE *w64_ucrt_fp(uint64_t a);
extern const char *w64_getenv(const char *name);
#define FD(i) (c->xmm[(i)].f64[0])
#define FF(i) (c->xmm[(i)].f32[0])

static void u_ret0_(CPU *c) { RET(0); }
/* ---- MSVC x64 RTTI: dynamic_cast / typeid / cast-to-void ----
 * vftable[-1] -> CompleteObjectLocator {u32 sig; u32 offset; u32 cdOffset; i32 pTypeDesc;
 * i32 pHierarchy; i32 pSelf}; all i32 are RVAs from the image base (= COL - pSelf).
 * Hierarchy {u32 sig; u32 attrs; u32 nBases; i32 pBaseArray}; BaseArray = i32 RVAs of
 * BaseClassDescriptor {i32 pTypeDesc; u32 nContained; i32 mdisp,pdisp,vdisp; u32 attrs; i32 pHier}. */
typedef struct { const uint8_t *base; const uint8_t *col; } rtti_ctx_t;
static int rtti_ctx(const void *obj, rtti_ctx_t *x)
{
    if (!obj) return 0;
    const uint8_t *const *vf = *(const uint8_t *const *const *)obj;
    if (!vf || (uintptr_t)vf < 0x10000) return 0;
    const uint8_t *col = vf[-1];
    if (!col || (uintptr_t)col < 0x10000) return 0;
    if (*(const uint32_t *)col != 1) return 0;               /* x64 signature */
    x->col = col; x->base = col - *(const int32_t *)(col + 20);
    return 1;
}
static const uint8_t *rtti_complete(const void *obj, const rtti_ctx_t *x)
{
    const uint8_t *p = (const uint8_t *)obj - *(const uint32_t *)(x->col + 4);
    uint32_t cd = *(const uint32_t *)(x->col + 8);
    if (cd) p -= *(const int32_t *)((const uint8_t *)obj - cd);
    return p;
}
static int rtti_same_type(const uint8_t *a, const uint8_t *b)
{
    return a == b || (a && b && !strcmp((const char *)a + 16, (const char *)b + 16));
}
static void *rtti_dyncast(void *obj, const void *target)
{
    rtti_ctx_t x;
    if (!rtti_ctx(obj, &x) || !target) return NULL;
    const uint8_t *comp = rtti_complete(obj, &x);
    const uint8_t *hier = x.base + *(const int32_t *)(x.col + 16);
    uint32_t n = *(const uint32_t *)(hier + 8);
    const int32_t *arr = (const int32_t *)(x.base + *(const int32_t *)(hier + 12));
    const uint8_t *found = NULL; int ambiguous = 0;
    for (uint32_t i = 0; i < n; i++) {
        const uint8_t *bcd = x.base + arr[i];
        if (!rtti_same_type(x.base + *(const int32_t *)bcd, (const uint8_t *)target)) continue;
        int32_t mdisp = *(const int32_t *)(bcd + 8), pdisp = *(const int32_t *)(bcd + 12), vdisp = *(const int32_t *)(bcd + 16);
        const uint8_t *sub = comp + mdisp;                    /* PMD: mdisp, then virtual-base hop */
        if (pdisp >= 0) { sub += pdisp; sub += *(const int32_t *)(*(const uint8_t *const *)sub + vdisp); }
        if (found && found != sub) ambiguous = 1;
        if (!found) found = sub;
    }
    return ambiguous ? NULL : (void *)(uintptr_t)found;
}
static void rt_dynamic_cast_(CPU *c) { RET((uint64_t)(uintptr_t)rtti_dyncast((void *)(uintptr_t)A(0), (const void *)(uintptr_t)A(3))); }
static void rt_cast_to_void_(CPU *c)
{
    rtti_ctx_t x; void *o = (void *)(uintptr_t)A(0);
    RET(rtti_ctx(o, &x) ? (uint64_t)(uintptr_t)rtti_complete(o, &x) : 0);
}
static void rt_typeid_(CPU *c)
{
    rtti_ctx_t x; void *o = (void *)(uintptr_t)A(0);
    RET(rtti_ctx(o, &x) ? (uint64_t)(uintptr_t)(x.base + *(const int32_t *)(x.col + 12)) : 0);
}

static void u_ret1_(CPU *c) { RET(1); }
static void u_retv_(CPU *c) { RETV(); }
static void u_ret_neg1_(CPU *c) { RET((uint64_t)-1); }

/* ---- VCRUNTIME140 / VCRUNTIME140_1 ---- */
static void vc_strstr_(CPU *c) { RET(A(0) && A(1) ? (uint64_t)(uintptr_t)strstr(AS(0), AS(1)) : 0); }
static void vc_strchr_(CPU *c) { RET(A(0) ? (uint64_t)(uintptr_t)strchr(AS(0), AI(1)) : 0); }
static void vc_strrchr_(CPU *c) { RET(A(0) ? (uint64_t)(uintptr_t)strrchr(AS(0), AI(1)) : 0); }
static void vc_memchr_(CPU *c) { RET(A(0) && A(2) ? (uint64_t)(uintptr_t)memchr(AP(0), AI(1), (size_t)A(2)) : 0); }

static void vc_std_exception_copy_(CPU *c)
{
    /* void __std_exception_copy(const __std_exception_data *from, __std_exception_data *to) */
    uint64_t from = A(0), to = A(1);
    if (!from || !to) RETV();
    uint64_t what = rd64(from);
    uint8_t dofree = rd8(from + 8);
    if (dofree && what) {
        char *dup = strdup((const char *)(uintptr_t)what);
        wr64(to, (uint64_t)(uintptr_t)dup);
        wr8(to + 8, 1);
    } else {
        wr64(to, what);
        wr8(to + 8, 0);
    }
    RETV();
}
static void vc_std_exception_destroy_(CPU *c)
{
    uint64_t d = A(0);
    if (!d) RETV();
    uint64_t what = rd64(d);
    uint8_t dofree = rd8(d + 8);
    if (dofree && what) free((void *)(uintptr_t)what);
    wr64(d, 0);
    wr8(d + 8, 0);
    RETV();
}
static void vc_type_info_compare_(CPU *c)
{
    /* int __std_type_info_compare(const __std_type_info_data *lhs, const __std_type_info_data *rhs) */
    uint64_t l = A(0), r = A(1);
    if (l == r) RET(0);
    if (!l) RET((uint32_t)-1);
    if (!r) RET(1);
    const char *nl = (const char *)(uintptr_t)(l + 8);
    const char *nr = (const char *)(uintptr_t)(r + 8);
    RET((uint32_t)strcmp(nl, nr));
}
static void vc_type_info_name_(CPU *c)
{
    /* const char *__std_type_info_name(__std_type_info_data *data, __type_info_node *root) */
    uint64_t d = A(0);
    if (!d) RET(0);
    uint64_t undec = rd64(d);
    if (undec) RET(undec);
    const char *dec = (const char *)(uintptr_t)(d + 8);
    RET((uint64_t)(uintptr_t)(dec[0] == '.' ? dec + 1 : dec));
}
static __thread uint64_t g_cur_exc_ptr = 0;
static __thread uint64_t g_cur_exc_ctx = 0;
static void vc_current_exception_(CPU *c) { RET((uint64_t)(uintptr_t)&g_cur_exc_ptr); }
static void vc_current_exception_ctx_(CPU *c) { RET((uint64_t)(uintptr_t)&g_cur_exc_ctx); }
static void vc_CxxFrameHandler4_(CPU *c) { RET(1 /* ExceptionContinueSearch */); }

/* ---- MSVCP140 ---- */
/* _Mtx_internal_imp_t is 80 bytes on MSVC x64; store a pthread_mutex_t* at offset 0. */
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
        return pm;
    }
    return (pthread_mutex_t *)(uintptr_t)p;
}
static void mtx_init_in_situ_(CPU *c)
{
    uint64_t m = A(0);
    if (m) { wr64(m, 0); mtx_get(m); }
    RETV();
}
static void mtx_destroy_in_situ_(CPU *c)
{
    uint64_t m = A(0);
    if (m) {
        pthread_mutex_t *pm = (pthread_mutex_t *)(uintptr_t)rd64(m);
        if (pm) { pthread_mutex_destroy(pm); free(pm); wr64(m, 0); }
    }
    RETV();
}
static void mtx_lock_(CPU *c)
{
    pthread_mutex_t *pm = mtx_get(A(0));
    if (pm) pthread_mutex_lock(pm);
    RET(0);
}
static void mtx_unlock_(CPU *c)
{
    pthread_mutex_t *pm = mtx_get(A(0));
    if (pm) pthread_mutex_unlock(pm);
    RET(0);
}
static pthread_mutex_t g_lockit_mu[4] = {
    PTHREAD_MUTEX_INITIALIZER, PTHREAD_MUTEX_INITIALIZER,
    PTHREAD_MUTEX_INITIALIZER, PTHREAD_MUTEX_INITIALIZER
};
static void lockit_ctor_(CPU *c)
{
    uint64_t self = A(0); int kind = AI(1);
    if (self) wr32(self, (uint32_t)kind);
    if (kind >= 0 && kind < 4) pthread_mutex_lock(&g_lockit_mu[kind]);
    RET(self);
}
static void lockit_dtor_(CPU *c)
{
    uint64_t self = A(0);
    int kind = self ? (int)rd32(self) : -1;
    if (kind >= 0 && kind < 4) pthread_mutex_unlock(&g_lockit_mu[kind]);
    RETV();
}
static void xout_of_range_(CPU *c) { w64_fatal(c, "std::_Xout_of_range(%s)", A(0) ? AS(0) : "?"); }
static void xlength_error_(CPU *c) { w64_fatal(c, "std::_Xlength_error(%s)", A(0) ? AS(0) : "?"); }
static void xbad_func_(CPU *c) { w64_fatal(c, "std::_Xbad_function_call"); }
static void throw_cpp_err_(CPU *c) { w64_fatal(c, "std::_Throw_Cpp_error(%d)", AI(0)); }
static void throw_c_err_(CPU *c) { w64_fatal(c, "std::_Throw_C_error(%d)", AI(0)); }
static void syserror_map_(CPU *c) { RET((uint64_t)(uintptr_t)strerror(AI(0))); }

/* MSVCP140 condition variables / threads / shared_ptr spinlock */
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
static void cnd_init_in_situ_(CPU *c) { uint64_t p = A(0); if (p) { wr64(p, 0); cnd_get(p); } RETV(); }
static void cnd_destroy_in_situ_(CPU *c) { uint64_t p = A(0); if (p) { pthread_cond_t *cv = (pthread_cond_t *)(uintptr_t)rd64(p); if (cv) { pthread_cond_destroy(cv); free(cv); wr64(p, 0); } } RETV(); }
static void cnd_wait_(CPU *c) { pthread_cond_t *cv = cnd_get(A(0)); pthread_mutex_t *pm = mtx_get(A(1)); if (cv && pm) pthread_cond_wait(cv, pm); RET(0); }
static void cnd_broadcast_(CPU *c) { pthread_cond_t *cv = cnd_get(A(0)); if (cv) pthread_cond_broadcast(cv); RET(0); }
static void thrd_yield_(CPU *c) { sched_yield(); RETV(); }
static void thrd_id_(CPU *c) { RET(w64_thread_id()); }
static pthread_mutex_t g_sptr_mu = PTHREAD_MUTEX_INITIALIZER;
static void lock_sptr_(CPU *c) { pthread_mutex_lock(&g_sptr_mu); RETV(); }
static void unlock_sptr_(CPU *c) { pthread_mutex_unlock(&g_sptr_mu); RETV(); }

/* MSVCP140 data imports (real host memory, never HLE_SENTINEL) */
static uint8_t g_msvcp_cerr[256];
static uint8_t g_msvcp_cout[256];
static uint8_t g_msvcp_cin[256];
static uint8_t g_msvcp_wcerr[256];
static uint8_t g_msvcp_wcout[256];
static uint8_t g_msvcp_wcin[256];
static int32_t g_msvcp_cerr_vbtable[4] = { 0, 0x10, 0, 0 };
static int32_t g_msvcp_ostream_vbtable[2] = { 0, 8 };
static int32_t g_msvcp_istream_vbtable[2] = { 0, 16 };
static int32_t g_msvcp_iostream_i_vbtable[2] = { 0, 24 };
static int32_t g_msvcp_iostream_o_vbtable[2] = { 0, 8 };
static uint8_t g_msvcp_cerr_sb[0x80];
static uint8_t g_msvcp_wcerr_sb[0x80];
static uint64_t g_msvcp_cerr_sb_vtbl[16];
static uint64_t g_msvcp_wcerr_sb_vtbl[16];
static uint64_t g_msvcp_cerr_ios_vtbl[8];
static int g_msvcp_cerr_inited;
static uint64_t g_msvcp_id_codecvt_c = 1, g_msvcp_id_codecvt_w = 2, g_msvcp_id_ctype_c = 3, g_msvcp_id_ctype_w = 4;
static uint64_t g_msvcp_raise_handler = 0;
static uint64_t g_msvcp_locimp[16];
static uint64_t g_msvcp_locimp_vtbl[8];
static uint64_t g_msvcp_facet[8];
static uint64_t g_msvcp_facet_vtbl[8];
static uint64_t g_msvcp_facet_vec[32];
static uint64_t g_msvcp_locale_obj[2];
static int g_msvcp_loc_inited;
static void msvcp_init_locale(void)
{
    if (g_msvcp_loc_inited) return;
    g_msvcp_loc_inited = 1;
    uint64_t fn_retv = w64_hostfn("locale::noop", u_retv_);
    uint64_t fn_ret0 = w64_hostfn("locale::ret0", u_ret0_);
    for (int i = 0; i < 8; i++) {
        g_msvcp_facet_vtbl[i] = fn_ret0;
        g_msvcp_locimp_vtbl[i] = fn_ret0;
    }
    /* MSVC std::locale::facet vtable: [0] scalar/vector dtor, [1] _Incref, [2] _Decref */
    g_msvcp_facet_vtbl[0] = fn_retv;
    g_msvcp_facet_vtbl[1] = fn_retv;
    g_msvcp_facet_vtbl[2] = fn_ret0;
    g_msvcp_facet[0] = (uint64_t)(uintptr_t)g_msvcp_facet_vtbl;
    g_msvcp_facet[1] = 1; /* _Refs */
    for (int i = 0; i < 32; i++) g_msvcp_facet_vec[i] = (uint64_t)(uintptr_t)g_msvcp_facet;

    /* MSVC x64 std::locale::_Locimp: +0x00 vtable, +0x08 _Refs, +0x10 _Facetvec, +0x18 _Facetcount */
    g_msvcp_locimp_vtbl[0] = fn_retv;
    g_msvcp_locimp_vtbl[1] = fn_retv;
    g_msvcp_locimp_vtbl[2] = fn_ret0;
    g_msvcp_locimp[0] = (uint64_t)(uintptr_t)g_msvcp_locimp_vtbl;
    g_msvcp_locimp[1] = 1;
    g_msvcp_locimp[2] = (uint64_t)(uintptr_t)g_msvcp_facet_vec;
    g_msvcp_locimp[3] = 32;
    g_msvcp_locimp[4] = 0x3Fu; /* _Catmask = LC_ALL */
    /* +0x28 _Name (_Yarn<char>): guest locale ctor assigns into it via
     * _Yarn::operator=, which frees the old _Myptr. It must be heap-owned,
     * never a string literal (free("C") aborts in bionic). */
    g_msvcp_locimp[5] = (uint64_t)(uintptr_t)strdup("C");

    /* 16-byte std::locale wrapper: populate both +0x00 and +0x08 (_Ptr) */
    g_msvcp_locale_obj[0] = (uint64_t)(uintptr_t)g_msvcp_locimp;
    g_msvcp_locale_obj[1] = (uint64_t)(uintptr_t)g_msvcp_locimp;
}

static void u_ret_weof_(CPU *c) { RET(0xFFFFu); }
static void sb_init_obj(uint64_t s);
static void ios_init_obj(uint64_t ios, uint64_t sb);
static void ios_init_obj_w(uint64_t ios, uint64_t sb);
static void msvcp_init_cerr(void)
{
    if (g_msvcp_cerr_inited) return;
    g_msvcp_cerr_inited = 1;
    uint64_t fn_retv = w64_hostfn("cerr::noop", u_retv_);
    uint64_t fn_ret0 = w64_hostfn("cerr::ret0", u_ret0_);
    uint64_t fn_neg1 = w64_hostfn("cerr::eof", u_ret_neg1_);
    uint64_t fn_weof = w64_hostfn("wcerr::eof", u_ret_weof_);
    for (int i = 0; i < 16; i++) {
        g_msvcp_cerr_sb_vtbl[i] = fn_ret0;
        g_msvcp_wcerr_sb_vtbl[i] = fn_ret0;
    }
    g_msvcp_cerr_sb_vtbl[1] = fn_retv; /* _Lock */
    g_msvcp_cerr_sb_vtbl[2] = fn_retv; /* _Unlock */
    g_msvcp_cerr_sb_vtbl[3] = fn_neg1; /* overflow */
    g_msvcp_cerr_sb_vtbl[4] = fn_neg1; /* pbackfail */
    g_msvcp_cerr_sb_vtbl[6] = fn_neg1; /* underflow */
    g_msvcp_cerr_sb_vtbl[7] = fn_neg1; /* uflow */
    g_msvcp_wcerr_sb_vtbl[1] = fn_retv;
    g_msvcp_wcerr_sb_vtbl[2] = fn_retv;
    g_msvcp_wcerr_sb_vtbl[3] = fn_weof;
    g_msvcp_wcerr_sb_vtbl[4] = fn_weof;
    g_msvcp_wcerr_sb_vtbl[6] = fn_weof;
    g_msvcp_wcerr_sb_vtbl[7] = fn_weof;
    for (int i = 0; i < 8; i++) g_msvcp_cerr_ios_vtbl[i] = fn_retv;
    uint64_t sb = (uint64_t)(uintptr_t)g_msvcp_cerr_sb;
    wr64(sb, (uint64_t)(uintptr_t)g_msvcp_cerr_sb_vtbl);
    sb_init_obj(sb);
    uint64_t wsb = (uint64_t)(uintptr_t)g_msvcp_wcerr_sb;
    wr64(wsb, (uint64_t)(uintptr_t)g_msvcp_wcerr_sb_vtbl);
    sb_init_obj(wsb);
    uint64_t cerr_va = (uint64_t)(uintptr_t)g_msvcp_cerr;
    wr64(cerr_va, (uint64_t)(uintptr_t)g_msvcp_cerr_vbtable);
    wr64(cerr_va + 0x10, (uint64_t)(uintptr_t)g_msvcp_cerr_ios_vtbl);
    ios_init_obj(cerr_va + 0x10, sb);
    uint64_t cout_va = (uint64_t)(uintptr_t)g_msvcp_cout;
    wr64(cout_va, (uint64_t)(uintptr_t)g_msvcp_ostream_vbtable);
    wr64(cout_va + 8, (uint64_t)(uintptr_t)g_msvcp_cerr_ios_vtbl);
    ios_init_obj(cout_va + 8, sb);
    uint64_t cin_va = (uint64_t)(uintptr_t)g_msvcp_cin;
    wr64(cin_va, (uint64_t)(uintptr_t)g_msvcp_istream_vbtable);
    wr64(cin_va + 8, 0);
    wr64(cin_va + 16, (uint64_t)(uintptr_t)g_msvcp_cerr_ios_vtbl);
    ios_init_obj(cin_va + 16, sb);
    uint64_t wcerr_va = (uint64_t)(uintptr_t)g_msvcp_wcerr;
    wr64(wcerr_va, (uint64_t)(uintptr_t)g_msvcp_ostream_vbtable);
    wr64(wcerr_va + 8, (uint64_t)(uintptr_t)g_msvcp_cerr_ios_vtbl);
    ios_init_obj_w(wcerr_va + 8, wsb);
    uint64_t wcout_va = (uint64_t)(uintptr_t)g_msvcp_wcout;
    wr64(wcout_va, (uint64_t)(uintptr_t)g_msvcp_ostream_vbtable);
    wr64(wcout_va + 8, (uint64_t)(uintptr_t)g_msvcp_cerr_ios_vtbl);
    ios_init_obj_w(wcout_va + 8, wsb);
    uint64_t wcin_va = (uint64_t)(uintptr_t)g_msvcp_wcin;
    wr64(wcin_va, (uint64_t)(uintptr_t)g_msvcp_istream_vbtable);
    wr64(wcin_va + 8, 0);
    wr64(wcin_va + 16, (uint64_t)(uintptr_t)g_msvcp_cerr_ios_vtbl);
    ios_init_obj_w(wcin_va + 16, wsb);
}

uint64_t w64_data_import(const char *dll, const char *name)
{
    if (!dll || !name || strcasecmp(dll, "MSVCP140.dll") != 0) return 0;
    if (!strcmp(name, "?cerr@std@@3V?$basic_ostream@DU?$char_traits@D@std@@@1@A") ||
        !strcmp(name, "?clog@std@@3V?$basic_ostream@DU?$char_traits@D@std@@@1@A")) {
        msvcp_init_cerr();
        return (uint64_t)(uintptr_t)g_msvcp_cerr;
    }
    if (!strcmp(name, "?cout@std@@3V?$basic_ostream@DU?$char_traits@D@std@@@1@A")) {
        msvcp_init_cerr();
        return (uint64_t)(uintptr_t)g_msvcp_cout;
    }
    if (!strcmp(name, "?cin@std@@3V?$basic_istream@DU?$char_traits@D@std@@@1@A")) {
        msvcp_init_cerr();
        return (uint64_t)(uintptr_t)g_msvcp_cin;
    }
    if (!strcmp(name, "?wcerr@std@@3V?$basic_ostream@_WU?$char_traits@_W@std@@@1@A") ||
        !strcmp(name, "?wclog@std@@3V?$basic_ostream@_WU?$char_traits@_W@std@@@1@A")) {
        msvcp_init_cerr();
        return (uint64_t)(uintptr_t)g_msvcp_wcerr;
    }
    if (!strcmp(name, "?wcout@std@@3V?$basic_ostream@_WU?$char_traits@_W@std@@@1@A")) {
        msvcp_init_cerr();
        return (uint64_t)(uintptr_t)g_msvcp_wcout;
    }
    if (!strcmp(name, "?wcin@std@@3V?$basic_istream@_WU?$char_traits@_W@std@@@1@A")) {
        msvcp_init_cerr();
        return (uint64_t)(uintptr_t)g_msvcp_wcin;
    }
    if (!strcmp(name, "??_7?$basic_ios@_WU?$char_traits@_W@std@@@std@@6B@") ||
        !strcmp(name, "??_7?$basic_ios@DU?$char_traits@D@std@@@std@@6B@")) {
        msvcp_init_cerr();
        return (uint64_t)(uintptr_t)g_msvcp_cerr_ios_vtbl;
    }
    if (!strcmp(name, "??_7?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@6B@")) {
        msvcp_init_cerr();
        return (uint64_t)(uintptr_t)g_msvcp_wcerr_sb_vtbl;
    }
    if (!strcmp(name, "??_7?$basic_streambuf@DU?$char_traits@D@std@@@std@@6B@")) {
        msvcp_init_cerr();
        return (uint64_t)(uintptr_t)g_msvcp_cerr_sb_vtbl;
    }
    if (!strcmp(name, "??_8?$basic_ostream@_WU?$char_traits@_W@std@@@std@@7B@") ||
        !strcmp(name, "??_8?$basic_ostream@DU?$char_traits@D@std@@@std@@7B@") ||
        !strcmp(name, "??_8?$basic_iostream@_WU?$char_traits@_W@std@@@std@@7B?$basic_ostream@_WU?$char_traits@_W@std@@@1@@"))
        return (uint64_t)(uintptr_t)g_msvcp_ostream_vbtable;
    if (!strcmp(name, "??_8?$basic_istream@_WU?$char_traits@_W@std@@@std@@7B@") ||
        !strcmp(name, "??_8?$basic_istream@DU?$char_traits@D@std@@@std@@7B@"))
        return (uint64_t)(uintptr_t)g_msvcp_istream_vbtable;
    if (!strcmp(name, "??_8?$basic_iostream@_WU?$char_traits@_W@std@@@std@@7B?$basic_istream@_WU?$char_traits@_W@std@@@1@@"))
        return (uint64_t)(uintptr_t)g_msvcp_iostream_i_vbtable;
    if (!strcmp(name, "?id@?$codecvt@DDU_Mbstatet@@@std@@2V0locale@2@A")) return (uint64_t)(uintptr_t)&g_msvcp_id_codecvt_c;
    if (!strcmp(name, "?id@?$codecvt@_WDU_Mbstatet@@@std@@2V0locale@2@A")) return (uint64_t)(uintptr_t)&g_msvcp_id_codecvt_w;
    if (!strcmp(name, "?id@?$ctype@D@std@@2V0locale@2@A")) return (uint64_t)(uintptr_t)&g_msvcp_id_ctype_c;
    if (!strcmp(name, "?id@?$ctype@_W@std@@2V0locale@2@A")) return (uint64_t)(uintptr_t)&g_msvcp_id_ctype_w;
    if (!strcmp(name, "?_Raise_handler@std@@3P6AXAEBVexception@stdext@@@ZEA")) return (uint64_t)(uintptr_t)&g_msvcp_raise_handler;
    return 0;
}

/* MSVCP140 iostream / streambuf / locale / manipulators (MSVC x64 ABI & sret-safe) */
static void msvcp_ret_this_(CPU *c) { RET(A(0)); }
static void msvcp_ret_sret_fpos_(CPU *c) { uint64_t sr = A(1); if (sr) memset((void *)(uintptr_t)sr, 0, 24); RET(sr); }
static void msvcp_ret_sret_loc_(CPU *c)
{
    msvcp_init_locale();
    uint64_t sr = A(1);
    if (sr) {
        /* MSVC x64 std::locale has _Locbase<int> padding / _Ptr at +0x08; populate both qwords. */
        wr64(sr, (uint64_t)(uintptr_t)g_msvcp_locimp);
        wr64(sr + 8, (uint64_t)(uintptr_t)g_msvcp_locimp);
    }
    RET(sr);
}
static void msvcp_loc_getfacet_(CPU *c) { msvcp_init_locale(); RET((uint64_t)(uintptr_t)g_msvcp_facet); }
static void msvcp_smanip_prec_(CPU *c)
{
    /* void _setprecision(ios_base& ios, streamsize n) */
    uint64_t ios = A(0), n = A(1);
    if (ios) wr64(ios + 0x20, n);
    RETV();
}
static uint64_t g_smanip_prec_va;
static void msvcp_setprecision_(CPU *c)
{
    uint64_t sr = A(0), arg = A(1);
    if (!g_smanip_prec_va) g_smanip_prec_va = w64_hostfn("std::_smanip_prec", msvcp_smanip_prec_);
    if (sr) { wr64(sr, g_smanip_prec_va); wr64(sr + 8, arg); }
    RET(sr);
}
static void msvcp_widen_(CPU *c) { RET(A(1) & 0xFFu); }
static void msvcp_loc_id_op_(CPU *c) { uint64_t p = A(0); uint64_t v = p ? rd64(p) : 1; if (!v && p) { static uint64_t nxt = 10; v = ++nxt; wr64(p, v); } RET(v); }
static void msvcp_getgloballoc_(CPU *c) { msvcp_init_locale(); RET((uint64_t)(uintptr_t)g_msvcp_locimp); }
static void msvcp_loc_init_(CPU *c) { msvcp_init_locale(); RET((uint64_t)(uintptr_t)g_msvcp_locimp); }
static void msvcp_getcat_(CPU *c) { msvcp_init_locale(); if (A(0)) wr64(A(0), (uint64_t)(uintptr_t)g_msvcp_facet); RET(1); }
/* _Yarn<char>::operator=(const char *): _Myptr at +0. Only free pointers
 * this handler allocated: fabricated _Locimp/_Locinfo objects may carry
 * pointers we did not allocate (string literals, guest buffers), and
 * free()ing those aborts in bionic (post-logo locale ctor crash). */
static uint64_t g_yarn_owned[64];
static void msvcp_yarn_assign_(CPU *c)
{
    uint64_t self = A(0), s = A(1);
    if (self) {
        uint64_t old = rd64(self);
        if (old) {
            for (int i = 0; i < 64; i++)
                if (g_yarn_owned[i] == old) {
                    g_yarn_owned[i] = 0;
                    free((void *)(uintptr_t)old);
                    break;
                }
        }
        uint64_t dup = s ? (uint64_t)(uintptr_t)strdup((const char *)(uintptr_t)s) : 0;
        if (dup)
            for (int i = 0; i < 64; i++)
                if (!g_yarn_owned[i]) { g_yarn_owned[i] = dup; break; }
        wr64(self, dup);
        wr8(self + 8, s ? 0 : 1); /* _Nul */
    }
    RET(self);
}
/* Exact MSVC x64 basic_streambuf<char> layout (sizeof == 0x68):
 * +0x00 vtable,   +0x08 _Gfirst,  +0x10 _Pfirst,
 * +0x18 _IGfirst, +0x20 _IPfirst, +0x28 _Gnext,   +0x30 _Pnext,
 * +0x38 _IGnext,  +0x40 _IPnext,  +0x48 _Gcount (int), +0x4C _Pcount (int),
 * +0x50 _IGcount (int*), +0x58 _IPcount (int*), +0x60 _Plocale (locale*) */
static void sb_init_obj(uint64_t s)
{
    if (s) {
        wr64(s + 0x08, 0); wr64(s + 0x10, 0);
        wr64(s + 0x18, s + 0x08); wr64(s + 0x20, s + 0x10);
        wr64(s + 0x28, 0); wr64(s + 0x30, 0);
        wr64(s + 0x38, s + 0x28); wr64(s + 0x40, s + 0x30);
        wr32(s + 0x48, 0); wr32(s + 0x4C, 0);
        wr64(s + 0x50, s + 0x48); wr64(s + 0x58, s + 0x4C);
        msvcp_init_locale();
        wr64(s + 0x60, (uint64_t)(uintptr_t)g_msvcp_locale_obj);
    }
}
static void sb_init_(CPU *c) { sb_init_obj(A(0)); RETV(); }
static void sb_ctor_(CPU *c) { sb_init_obj(A(0)); RET(A(0)); }
static void sb_eback_(CPU *c) { uint64_t p = rd64(A(0) + 0x18); RET(p ? rd64(p) : 0); }
static void sb_gptr_(CPU *c)  { uint64_t p = rd64(A(0) + 0x38); RET(p ? rd64(p) : 0); }
static void sb_egptr_(CPU *c) { uint64_t gp = rd64(A(0) + 0x38), gc = rd64(A(0) + 0x50); RET((gp && gc) ? rd64(gp) + (int64_t)(int32_t)rd32(gc) : 0); }
static void sb_pbase_(CPU *c) { uint64_t p = rd64(A(0) + 0x20); RET(p ? rd64(p) : 0); }
static void sb_pptr_(CPU *c)  { uint64_t p = rd64(A(0) + 0x40); RET(p ? rd64(p) : 0); }
static void sb_epptr_(CPU *c) { uint64_t pp = rd64(A(0) + 0x40), pc = rd64(A(0) + 0x58); RET((pp && pc) ? rd64(pp) + (int64_t)(int32_t)rd32(pc) : 0); }
static void sb_setg_(CPU *c)
{
    uint64_t s = A(0), f = A(1), n = A(2), l = A(3);
    if (s) {
        if (!rd64(s + 0x18)) sb_init_obj(s);
        wr64(rd64(s + 0x18), f);
        wr64(rd64(s + 0x38), n);
        wr32(rd64(s + 0x50), (uint32_t)(int32_t)(l - n));
    }
    RETV();
}
static void sb_setp2_(CPU *c)
{
    uint64_t s = A(0), f = A(1), l = A(2);
    if (s) {
        if (!rd64(s + 0x20)) sb_init_obj(s);
        wr64(rd64(s + 0x20), f);
        wr64(rd64(s + 0x40), f);
        wr32(rd64(s + 0x58), (uint32_t)(int32_t)(l - f));
    }
    RETV();
}
static void sb_setp3_(CPU *c)
{
    uint64_t s = A(0), f = A(1), n = A(2), l = A(3);
    if (s) {
        if (!rd64(s + 0x20)) sb_init_obj(s);
        wr64(rd64(s + 0x20), f);
        wr64(rd64(s + 0x40), n);
        wr32(rd64(s + 0x58), (uint32_t)(int32_t)(l - n));
    }
    RETV();
}
static void sb_gninc_(CPU *c)
{
    uint64_t s = A(0), gp = rd64(s + 0x38), gc = rd64(s + 0x50);
    if (!gp || !gc) RET(0);
    uint64_t p = rd64(gp);
    wr64(gp, p + 1);
    wr32(gc, rd32(gc) - 1);
    RET(p);
}
static void sb_pninc_(CPU *c)
{
    uint64_t s = A(0), pp = rd64(s + 0x40), pc = rd64(s + 0x58);
    if (!pp || !pc) RET(0);
    uint64_t p = rd64(pp);
    wr64(pp, p + 1);
    wr32(pc, rd32(pc) - 1);
    RET(p);
}
static char g_cerr_line[512];
static size_t g_cerr_len;
static void cerr_emit(const uint8_t *src, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        char ch = (char)src[i];
        if (ch == '\n' || g_cerr_len + 1 >= sizeof g_cerr_line) {
            g_cerr_line[g_cerr_len] = 0;
            if (g_cerr_len) w64_log("[cerr] %s", g_cerr_line);
            g_cerr_len = 0;
        } else if (ch != '\r') {
            g_cerr_line[g_cerr_len++] = ch;
        }
    }
}
static int sb_putc_impl(CPU *c, uint64_t s, uint8_t ch)
{
    if (!s) return -1;
    if (s == (uint64_t)(uintptr_t)g_msvcp_cerr_sb) { cerr_emit(&ch, 1); return (int)ch; }
    uint64_t pp = rd64(s + 0x40), pc = rd64(s + 0x58);
    if (pp && pc && (int32_t)rd32(pc) > 0) {
        uint64_t p = rd64(pp);
        if (p) {
            wr8(p, ch);
            wr64(pp, p + 1);
            wr32(pc, rd32(pc) - 1);
            return (int)ch;
        }
    }
    /* Buffer full or unallocated: call guest virtual overflow(this, ch) at vtable[3] */
    uint64_t vt = rd64(s);
    if (vt > 0x10000) {
        uint64_t ovf = rd64(vt + 3 * 8);
        if (ovf > 0x10000 && !W64_IS_SENTINEL(ovf)) {
            return (int)(int32_t)w64_call(c, ovf, 2, s, (uint64_t)ch);
        }
    }
    return -1;
}
static int64_t sb_putn_impl(CPU *c, uint64_t s, const uint8_t *src, int64_t cnt)
{
    if (!s || !src || cnt <= 0) return 0;
    if (s == (uint64_t)(uintptr_t)g_msvcp_cerr_sb) { cerr_emit(src, (size_t)cnt); return cnt; }
    int64_t written = 0;
    while (written < cnt) {
        uint64_t pp = rd64(s + 0x40), pc = rd64(s + 0x58);
        int32_t avail = (pp && pc) ? (int32_t)rd32(pc) : 0;
        if (avail > 0 && rd64(pp)) {
            int64_t rem = cnt - written;
            int64_t n = rem < avail ? rem : avail;
            uint64_t p = rd64(pp);
            memcpy((void *)(uintptr_t)p, src + written, (size_t)n);
            wr64(pp, p + (uint64_t)n);
            wr32(pc, (uint32_t)(avail - (int32_t)n));
            written += n;
        } else {
            if (sb_putc_impl(c, s, src[written]) == -1) break;
            written++;
        }
    }
    return written;
}
static void sb_sputc_(CPU *c)
{
    RET((uint32_t)sb_putc_impl(c, A(0), (uint8_t)A(1)));
}
static void sb_sputn_(CPU *c)
{
    RET((uint64_t)sb_putn_impl(c, A(0), (const uint8_t *)AP(1), (int64_t)A(2)));
}
/* Narrow get-area ops. When the get area is empty these must call the guest
 * virtuals (underflow = vtable[6], uflow = vtable[7]) as MSVC does: filebuf is
 * unbuffered here (_get_stream_buffer_pointers reports none), so returning EOF
 * without asking makes every file look empty. */
static int sbn_sgetc_impl(CPU *c, uint64_t s)
{
    if (!s) return -1;
    uint64_t gp = rd64(s + 0x38), gc = rd64(s + 0x50);
    if (gp && gc && (int32_t)rd32(gc) > 0 && rd64(gp)) return rd8(rd64(gp));
    uint64_t vt = rd64(s), fn = vt > 0x10000 ? rd64(vt + 6 * 8) : 0;
    return fn > 0x10000 && !W64_IS_SENTINEL(fn) ? (int32_t)w64_call(c, fn, 1, s) : -1;
}
static int sbn_sbumpc_impl(CPU *c, uint64_t s)
{
    if (!s) return -1;
    uint64_t gp = rd64(s + 0x38), gc = rd64(s + 0x50);
    if (gp && gc && (int32_t)rd32(gc) > 0 && rd64(gp)) {
        uint64_t p = rd64(gp);
        int ch = rd8(p);
        wr64(gp, p + 1);
        wr32(gc, rd32(gc) - 1);
        return ch;
    }
    uint64_t vt = rd64(s), fn = vt > 0x10000 ? rd64(vt + 7 * 8) : 0;
    if (fn > 0x10000 && !W64_IS_SENTINEL(fn)) return (int32_t)w64_call(c, fn, 1, s);
    /* uflow not overridden (basic_filebuf only overrides underflow): the base class
     * uflow is a host stub, so do what basic_streambuf::uflow does: underflow(), then
     * consume the character it put in the get area. */
    uint64_t uf = vt > 0x10000 ? rd64(vt + 6 * 8) : 0;
    if (!(uf > 0x10000) || W64_IS_SENTINEL(uf)) return -1;
    int r = (int32_t)w64_call(c, uf, 1, s);
    if (r == -1) return -1;
    gp = rd64(s + 0x38); gc = rd64(s + 0x50);
    if (gp && gc && (int32_t)rd32(gc) > 0 && rd64(gp)) {
        uint64_t p = rd64(gp);
        int ch = rd8(p);
        wr64(gp, p + 1);
        wr32(gc, rd32(gc) - 1);
        return ch;
    }
    return r & 0xff;
}
static void sb_sgetc_(CPU *c) { RET((uint32_t)sbn_sgetc_impl(c, A(0))); }
static void sb_snextc_(CPU *c)
{
    uint64_t s = A(0);
    if (sbn_sbumpc_impl(c, s) == -1) RET((uint32_t)-1);
    RET((uint32_t)sbn_sgetc_impl(c, s));
}
/* Read up to cnt bytes from streambuf s without consulting the vtable's xsgetn
 * (that slot is this host function for plain basic_filebuf). */
static int64_t sb_read_local(CPU *c, uint64_t s, uint64_t dst, int64_t cnt)
{
    int64_t got = 0;
    if (!s || !dst || cnt <= 0) return 0;
    uint64_t gp = rd64(s + 0x38), gc = rd64(s + 0x50);
    if (gp && gc) {
        int32_t avail = (int32_t)rd32(gc);
        int64_t n = cnt < avail ? cnt : avail;
        if (n > 0) {
            uint64_t p = rd64(gp);
            memcpy((void *)(uintptr_t)dst, (const void *)(uintptr_t)p, (size_t)n);
            wr64(gp, p + (uint64_t)n);
            wr32(gc, (uint32_t)(avail - (int32_t)n));
            got = n;
        }
    }
    /* Remainder (or empty get area): pull through uflow like MSVC's xsgetn, so a
     * partly buffered read does not return short and set failbit in istream::read. */
    while (got < cnt) {
        int ch = sbn_sbumpc_impl(c, s);
        if (ch == -1) break;
        wr8(dst + (uint64_t)got, (uint8_t)ch); got++;
    }
    return got;
}
/* sgetn(): honours a derived class's own xsgetn override, else reads locally. */
static int64_t sb_sgetn_impl(CPU *c, uint64_t s, uint64_t dst, int64_t cnt)
{
    uint64_t vt = s ? rd64(s) : 0, xs = vt > 0x10000 ? rd64(vt + 8 * 8) : 0;
    if (xs > 0x10000 && !W64_IS_SENTINEL(xs)) return (int64_t)w64_call(c, xs, 3, s, dst, (uint64_t)cnt);
    return sb_read_local(c, s, dst, cnt);
}
static void sb_xsgetn_(CPU *c)
{
    RET((uint64_t)sb_read_local(c, A(0), A(1), (int64_t)A(2)));
}
/* MSVC x64 basic_ios<char> (sizeof == 0x60):
 * +0x10 _Mystate, +0x18 _Fmtfl, +0x20 _Prec, +0x28 _Wide,
 * +0x40 _Ploc, +0x48 _Mystrbuf, +0x50 _Tiestr, +0x58 _Fillch */
static void ios_init_obj(uint64_t ios, uint64_t sb)
{
    if (!ios) return;
    wr32(ios + 0x10, sb ? 0 : 4); /* badbit if null sb */
    wr32(ios + 0x14, 0);
    wr32(ios + 0x18, 0x0201);     /* skipws | dec */
    wr64(ios + 0x20, 6);          /* precision = 6 */
    wr64(ios + 0x28, 0);          /* width = 0 */
    wr64(ios + 0x30, 0);
    wr64(ios + 0x38, 0);
    msvcp_init_locale();
    wr64(ios + 0x40, (uint64_t)(uintptr_t)g_msvcp_locale_obj);
    wr64(ios + 0x48, sb);
    wr64(ios + 0x50, 0);
    wr8(ios + 0x58, ' ');
}
static uint64_t stream_get_ios(uint64_t self)
{
    if (!self) return 0;
    uint64_t vbptr = rd64(self);
    if (vbptr < 0x10000) return 0;
    int32_t off = (int32_t)rd32(vbptr + 4);
    if (off < 0 || off > 0x1000) return 0;
    return self + (uint64_t)off;
}
static void istream_get1_(CPU *c)
{
    uint64_t self = A(0), ios = stream_get_ios(self), sb = ios ? rd64(ios + 0x48) : 0;
    int ch = sb ? sbn_sbumpc_impl(c, sb) : -1;
    if (self) wr64(self + 8, ch == -1 ? 0 : 1);
    if (ch == -1 && ios) wr32(ios + 0x10, rd32(ios + 0x10) | 3); /* eofbit | failbit */
    RET((uint64_t)(int64_t)ch);
}
static void ios_ctor_(CPU *c) { ios_init_obj(A(0), 0); RET(A(0)); }
static void ostream_ctor_(CPU *c)
{
    uint64_t self = A(0), sb = A(1);
    if (self && AI(3)) { /* _MostDerived != 0: install vbptr + virtual base vtable */
        msvcp_init_cerr();
        wr64(self, (uint64_t)(uintptr_t)g_msvcp_ostream_vbtable);
        wr64(self + 8, (uint64_t)(uintptr_t)g_msvcp_cerr_ios_vtbl);
    }
    uint64_t ios = stream_get_ios(self);
    if (ios) ios_init_obj(ios, sb);
    RET(self);
}
static void istream_ctor_(CPU *c)
{
    uint64_t self = A(0), sb = A(1);
    if (self && AI(3)) { /* _MostDerived != 0 */
        msvcp_init_cerr();
        wr64(self, (uint64_t)(uintptr_t)g_msvcp_istream_vbtable);
        wr64(self + 16, (uint64_t)(uintptr_t)g_msvcp_cerr_ios_vtbl);
    }
    if (self) wr64(self + 8, 0); /* _Chcount = 0 */
    uint64_t ios = stream_get_ios(self);
    if (ios) ios_init_obj(ios, sb);
    RET(self);
}
static void iostream_ctor_(CPU *c)
{
    uint64_t self = A(0), sb = A(1);
    if (self && AI(2)) { /* _MostDerived != 0 */
        msvcp_init_cerr();
        wr64(self, (uint64_t)(uintptr_t)g_msvcp_iostream_i_vbtable);
        wr64(self + 16, (uint64_t)(uintptr_t)g_msvcp_iostream_o_vbtable);
        wr64(self + 24, (uint64_t)(uintptr_t)g_msvcp_cerr_ios_vtbl);
    }
    if (self) wr64(self + 8, 0);
    uint64_t ios = stream_get_ios(self);
    if (ios) ios_init_obj(ios, sb);
    RET(self);
}
static void ostream_put_bytes(CPU *c, uint64_t self, const char *s, size_t n)
{
    uint64_t ios = stream_get_ios(self);
    if (!ios) return;
    uint64_t sb = rd64(ios + 0x48);
    if (sb) sb_putn_impl(c, sb, (const uint8_t *)s, (int64_t)n);
    wr64(ios + 0x28, 0); /* reset width */
}
static void ostream_put_(CPU *c) { char ch = (char)A(1); ostream_put_bytes(c, A(0), &ch, 1); RET(A(0)); }
static void ostream_write_(CPU *c)
{
    uint64_t self = A(0); const char *s = AS(1); int64_t n = (int64_t)A(2);
    if (s && n > 0) ostream_put_bytes(c, self, s, (size_t)n);
    RET(self);
}
/* Formatted integer insertion honoring ios_base state: _Fmtfl (+0x18),
 * _Wide (+0x28), _Fillch (+0x58). MSVC fmtflags: uppercase 0x4,
 * showbase 0x8, showpos 0x20, left 0x40, right 0x80, internal 0x100,
 * dec 0x200, oct 0x400, hex 0x800, boolalpha 0x4000.
 * The game builds its display-adapter HardwareID with
 * hex/uppercase/setw/setfill('0') and wstring-compares it against
 * SPDRP_HARDWAREID; decimal-only insertion made that compare always
 * fail ("No display adapter installed"). */
typedef struct { char core[80]; size_t len, prefix, pad, pad_at; } fmt_int_t;
static void fmt_int_build(fmt_int_t *f, uint64_t ios, int is_signed, int64_t sv, uint64_t uv)
{
    uint32_t fl = ios ? rd32(ios + 0x18) : 0x0201;
    int base = (fl & 0x800) ? 16 : (fl & 0x400) ? 8 : 10;
    char dig[64]; size_t nd = 0;
    if (base == 10 && is_signed && sv < 0) uv = (uint64_t)(-(sv + 1)) + 1;
    uint64_t v = uv;
    if (!v) dig[nd++] = '0';
    while (v) {
        unsigned d = (unsigned)(v % (uint64_t)base);
        dig[nd++] = (char)(d < 10 ? '0' + d : ((fl & 0x4) ? 'A' : 'a') + (d - 10));
        v /= (uint64_t)base;
    }
    size_t n = 0;
    if (base == 10 && is_signed && sv < 0) f->core[n++] = '-';
    else if (base == 10 && (fl & 0x20)) f->core[n++] = '+';
    if ((fl & 0x8) && base == 16 && uv) { f->core[n++] = '0'; f->core[n++] = (fl & 0x4) ? 'X' : 'x'; }
    else if ((fl & 0x8) && base == 8 && uv) f->core[n++] = '0';
    f->prefix = n;
    while (nd) f->core[n++] = dig[--nd];
    f->core[n] = 0; f->len = n;
    int64_t width = ios ? (int64_t)rd64(ios + 0x28) : 0;
    f->pad = (width > (int64_t)n) ? (size_t)(width - (int64_t)n) : 0;
    f->pad_at = (fl & 0x40) ? n : (fl & 0x100) ? f->prefix : 0;
}
static void ostream_ins_int(CPU *c, int is_signed, int64_t sv, uint64_t uv)
{
    uint64_t self = A(0), ios = stream_get_ios(self);
    fmt_int_t f; fmt_int_build(&f, ios, is_signed, sv, uv);
    char fill = ios ? (char)rd8(ios + 0x58) : ' ';
    if (!fill) fill = ' ';
    char pad[64]; size_t done = 0;
    ostream_put_bytes(c, self, f.core, f.pad_at);
    while (done < f.pad) {
        size_t chunk = f.pad - done > sizeof pad ? sizeof pad : f.pad - done;
        memset(pad, fill, chunk);
        ostream_put_bytes(c, self, pad, chunk);
        done += chunk;
    }
    ostream_put_bytes(c, self, f.core + f.pad_at, f.len - f.pad_at);
    RET(self);
}
static void ostream_ins_i16_(CPU *c) { ostream_ins_int(c, 1, (short)A(1), (uint16_t)A(1)); }
static void ostream_ins_u16_(CPU *c) { ostream_ins_int(c, 0, 0, (uint16_t)A(1)); }
static void ostream_ins_i32_(CPU *c) { ostream_ins_int(c, 1, AI(1), (uint32_t)AI(1)); }
static void ostream_ins_u32_(CPU *c) { ostream_ins_int(c, 0, 0, AU(1)); }
static void ostream_ins_i64_(CPU *c) { ostream_ins_int(c, 1, (int64_t)A(1), A(1)); }
static void ostream_ins_u64_(CPU *c) { ostream_ins_int(c, 0, 0, A(1)); }
static void ostream_ins_f32_(CPU *c)
{
    uint64_t ios = stream_get_ios(A(0));
    int prec = ios ? (int)rd64(ios + 0x20) : 6;
    if (prec < 0 || prec > 20) prec = 6;
    char b[64]; int n = snprintf(b, sizeof b, "%.*g", prec, (double)AF(1));
    ostream_put_bytes(c, A(0), b, (size_t)n);
    RET(A(0));
}
static void ostream_ins_f64_(CPU *c)
{
    uint64_t ios = stream_get_ios(A(0));
    int prec = ios ? (int)rd64(ios + 0x20) : 6;
    if (prec < 0 || prec > 20) prec = 6;
    char b[64]; int n = snprintf(b, sizeof b, "%.*g", prec, AD(1));
    ostream_put_bytes(c, A(0), b, (size_t)n);
    RET(A(0));
}
static void ostream_ins_ptr_(CPU *c) { char b[32]; int n = snprintf(b, sizeof b, "%016llX", (unsigned long long)A(1)); ostream_put_bytes(c, A(0), b, (size_t)n); RET(A(0)); }
static void ostream_ins_osfn_(CPU *c)
{
    uint64_t self = A(0), fn = A(1);
    if (fn > 0x10000) RET(w64_call(c, fn, 1, self));
    RET(self);
}
static void ostream_ins_iosfn_(CPU *c)
{
    uint64_t self = A(0), fn = A(1), ios = stream_get_ios(self);
    if (fn > 0x10000 && ios) w64_call(c, fn, 1, ios);
    RET(self);
}

/* ---- MSVCP140 wide-char (wchar_t / UTF-16LE) iostream / streambuf / ios / ctype ---- */
/* MSVC x64 basic_streambuf<wchar_t> uses identical offsets to basic_streambuf<char>,
 * with sizeof(wchar_t)==2 and _Gcount/_Pcount stored in wchar_t element units. */
static void sb_init6_(CPU *c)
{
    uint64_t s = A(0);
    if (s) {
        wr64(s + 0x18, A(1)); wr64(s + 0x38, A(2)); wr64(s + 0x50, A(3));
        wr64(s + 0x20, A(4)); wr64(s + 0x40, A(5)); wr64(s + 0x58, A(6));
    }
    RETV();
}
static void sbw_egptr_(CPU *c) { uint64_t gp = rd64(A(0) + 0x38), gc = rd64(A(0) + 0x50); RET((gp && gc) ? rd64(gp) + (int64_t)(int32_t)rd32(gc) * 2 : 0); }
static void sbw_epptr_(CPU *c) { uint64_t pp = rd64(A(0) + 0x40), pc = rd64(A(0) + 0x58); RET((pp && pc) ? rd64(pp) + (int64_t)(int32_t)rd32(pc) * 2 : 0); }
static void sbw_setg_(CPU *c)
{
    uint64_t s = A(0), f = A(1), n = A(2), l = A(3);
    if (s) {
        if (!rd64(s + 0x18)) sb_init_obj(s);
        wr64(rd64(s + 0x18), f);
        wr64(rd64(s + 0x38), n);
        wr32(rd64(s + 0x50), (uint32_t)(int32_t)((int64_t)(l - n) / 2));
    }
    RETV();
}
static void sbw_setp2_(CPU *c)
{
    uint64_t s = A(0), f = A(1), l = A(2);
    if (s) {
        if (!rd64(s + 0x20)) sb_init_obj(s);
        wr64(rd64(s + 0x20), f);
        wr64(rd64(s + 0x40), f);
        wr32(rd64(s + 0x58), (uint32_t)(int32_t)((int64_t)(l - f) / 2));
    }
    RETV();
}
static void sbw_setp3_(CPU *c)
{
    uint64_t s = A(0), f = A(1), n = A(2), l = A(3);
    if (s) {
        if (!rd64(s + 0x20)) sb_init_obj(s);
        wr64(rd64(s + 0x20), f);
        wr64(rd64(s + 0x40), n);
        wr32(rd64(s + 0x58), (uint32_t)(int32_t)((int64_t)(l - n) / 2));
    }
    RETV();
}
static void sbw_gninc_(CPU *c)
{
    uint64_t s = A(0), gp = rd64(s + 0x38), gc = rd64(s + 0x50);
    if (!gp || !gc) RET(0);
    uint64_t p = rd64(gp);
    wr64(gp, p + 2);
    wr32(gc, rd32(gc) - 1);
    RET(p);
}
static void sbw_pninc_(CPU *c)
{
    uint64_t s = A(0), pp = rd64(s + 0x40), pc = rd64(s + 0x58);
    if (!pp || !pc) RET(0);
    uint64_t p = rd64(pp);
    wr64(pp, p + 2);
    wr32(pc, rd32(pc) - 1);
    RET(p);
}
static void sbw_gbump_(CPU *c)
{
    uint64_t s = A(0); int32_t off = AI(1);
    uint64_t gp = s ? rd64(s + 0x38) : 0, gc = s ? rd64(s + 0x50) : 0;
    if (gp && gc) { wr64(gp, rd64(gp) + (int64_t)off * 2); wr32(gc, (uint32_t)((int32_t)rd32(gc) - off)); }
    RETV();
}
static void sbw_pbump_(CPU *c)
{
    uint64_t s = A(0); int32_t off = AI(1);
    uint64_t pp = s ? rd64(s + 0x40) : 0, pc = s ? rd64(s + 0x58) : 0;
    if (pp && pc) { wr64(pp, rd64(pp) + (int64_t)off * 2); wr32(pc, (uint32_t)((int32_t)rd32(pc) - off)); }
    RETV();
}
static void wcerr_emit(const uint16_t *src, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        uint8_t ch = (src[i] < 0x80) ? (uint8_t)src[i] : (uint8_t)'?';
        cerr_emit(&ch, 1);
    }
}
static uint16_t sbw_putc_impl(CPU *c, uint64_t s, uint16_t wch)
{
    if (!s) return 0xFFFFu;
    if (s == (uint64_t)(uintptr_t)g_msvcp_wcerr_sb) { wcerr_emit(&wch, 1); return wch; }
    uint64_t pp = rd64(s + 0x40), pc = rd64(s + 0x58);
    if (pp && pc && (int32_t)rd32(pc) > 0) {
        uint64_t p = rd64(pp);
        if (p) {
            wr16(p, wch);
            wr64(pp, p + 2);
            wr32(pc, rd32(pc) - 1);
            return wch;
        }
    }
    uint64_t vt = rd64(s);
    if (vt > 0x10000) {
        uint64_t ovf = rd64(vt + 3 * 8);
        if (ovf > 0x10000 && !W64_IS_SENTINEL(ovf))
            return (uint16_t)w64_call(c, ovf, 2, s, (uint64_t)wch);
    }
    return 0xFFFFu;
}
static int64_t sbw_putn_impl(CPU *c, uint64_t s, const uint16_t *src, int64_t cnt)
{
    if (!s || !src || cnt <= 0) return 0;
    if (s == (uint64_t)(uintptr_t)g_msvcp_wcerr_sb) { wcerr_emit(src, (size_t)cnt); return cnt; }
    int64_t written = 0;
    while (written < cnt) {
        uint64_t pp = rd64(s + 0x40), pc = rd64(s + 0x58);
        int32_t avail = (pp && pc) ? (int32_t)rd32(pc) : 0;
        if (avail > 0 && rd64(pp)) {
            int64_t rem = cnt - written;
            int64_t n = rem < avail ? rem : avail;
            uint64_t p = rd64(pp);
            memcpy((void *)(uintptr_t)p, src + written, (size_t)n * 2);
            wr64(pp, p + (uint64_t)n * 2);
            wr32(pc, (uint32_t)(avail - (int32_t)n));
            written += n;
        } else {
            if (sbw_putc_impl(c, s, src[written]) == 0xFFFFu) break;
            written++;
        }
    }
    return written;
}
static uint16_t sbw_sgetc_impl(CPU *c, uint64_t s)
{
    if (!s) return 0xFFFFu;
    uint64_t gp = rd64(s + 0x38), gc = rd64(s + 0x50);
    if (gp && gc && (int32_t)rd32(gc) > 0) {
        uint64_t p = rd64(gp);
        if (p) return rd16(p);
    }
    uint64_t vt = rd64(s);
    if (vt > 0x10000) {
        uint64_t uf = rd64(vt + 6 * 8); /* underflow */
        if (uf > 0x10000 && !W64_IS_SENTINEL(uf))
            return (uint16_t)w64_call(c, uf, 1, s);
    }
    return 0xFFFFu;
}
static uint16_t sbw_sbumpc_impl(CPU *c, uint64_t s)
{
    if (!s) return 0xFFFFu;
    uint64_t gp = rd64(s + 0x38), gc = rd64(s + 0x50);
    if (gp && gc && (int32_t)rd32(gc) > 0) {
        uint64_t p = rd64(gp);
        if (p) {
            uint16_t ch = rd16(p);
            wr64(gp, p + 2);
            wr32(gc, rd32(gc) - 1);
            return ch;
        }
    }
    uint64_t vt = rd64(s);
    if (vt > 0x10000) {
        uint64_t uf = rd64(vt + 7 * 8); /* uflow */
        if (uf > 0x10000 && !W64_IS_SENTINEL(uf))
            return (uint16_t)w64_call(c, uf, 1, s);
    }
    return 0xFFFFu;
}
static void sbw_sputc_(CPU *c) { RET((uint32_t)sbw_putc_impl(c, A(0), (uint16_t)A(1))); }
static void sbw_sputn_(CPU *c) { RET((uint64_t)sbw_putn_impl(c, A(0), (const uint16_t *)AP(1), (int64_t)A(2))); }
static void sbw_sgetc_(CPU *c) { RET((uint32_t)sbw_sgetc_impl(c, A(0))); }
static void sbw_sbumpc_(CPU *c) { RET((uint32_t)sbw_sbumpc_impl(c, A(0))); }
static void sbw_snextc_(CPU *c)
{
    uint64_t s = A(0);
    if (sbw_sbumpc_impl(c, s) == 0xFFFFu) RET(0xFFFFu);
    RET((uint32_t)sbw_sgetc_impl(c, s));
}
static void sbw_xsgetn_(CPU *c)
{
    uint64_t s = A(0), dst = A(1); int64_t cnt = (int64_t)A(2);
    if (!s || !dst || cnt <= 0) RET(0);
    int64_t got = 0;
    while (got < cnt) {
        uint64_t gp = rd64(s + 0x38), gc = rd64(s + 0x50);
        int32_t avail = (gp && gc) ? (int32_t)rd32(gc) : 0;
        if (avail > 0 && rd64(gp)) {
            int64_t rem = cnt - got;
            int64_t n = rem < avail ? rem : avail;
            uint64_t p = rd64(gp);
            memcpy((void *)(uintptr_t)(dst + (uint64_t)got * 2), (const void *)(uintptr_t)p, (size_t)n * 2);
            wr64(gp, p + (uint64_t)n * 2);
            wr32(gc, (uint32_t)(avail - (int32_t)n));
            got += n;
        } else {
            uint16_t ch = sbw_sbumpc_impl(c, s);
            if (ch == 0xFFFFu) break;
            wr16(dst + (uint64_t)got * 2, ch);
            got++;
        }
    }
    RET((uint64_t)got);
}
static void ios_init_obj_w(uint64_t ios, uint64_t sb)
{
    if (!ios) return;
    ios_init_obj(ios, sb);
    wr16(ios + 0x58, (uint16_t)' ');
}
static void wios_ctor_(CPU *c) { ios_init_obj_w(A(0), 0); RET(A(0)); }
static void wios_init_(CPU *c) { ios_init_obj_w(A(0), A(1)); RETV(); }
static void wios_setstate_(CPU *c) { uint64_t ios = A(0); if (ios) wr32(ios + 0x10, rd32(ios + 0x10) | (uint32_t)AI(1)); RETV(); }
static void wios_clear_(CPU *c) { uint64_t ios = A(0); if (ios) wr32(ios + 0x10, (uint32_t)AI(1)); RETV(); }
static void wios_widen_(CPU *c) { RET((uint16_t)(uint8_t)A(1)); }
static void wios_narrow_(CPU *c) { uint16_t ch = (uint16_t)A(1); RET(ch < 0x80 ? (uint8_t)ch : (uint8_t)A(2)); }
static void wios_fill_get_(CPU *c) { uint64_t ios = A(0); RET(ios ? (uint16_t)rd16(ios + 0x58) : (uint16_t)' '); }
static void wios_fill_set_(CPU *c)
{
    uint64_t ios = A(0); uint16_t old = (uint16_t)' ';
    if (ios) { old = rd16(ios + 0x58); wr16(ios + 0x58, (uint16_t)A(1)); }
    RET(old);
}
static void wios_rdbuf_get_(CPU *c) { uint64_t ios = A(0); RET(ios ? rd64(ios + 0x48) : 0); }
static void wios_rdbuf_set_(CPU *c)
{
    uint64_t ios = A(0), old = 0;
    if (ios) { old = rd64(ios + 0x48); wr64(ios + 0x48, A(1)); wr32(ios + 0x10, A(1) ? 0 : 4); }
    RET(old);
}
static void wostream_ctor_(CPU *c)
{
    uint64_t self = A(0), sb = A(1);
    if (self && AI(3)) { /* _MostDerived != 0 */
        msvcp_init_cerr();
        wr64(self, (uint64_t)(uintptr_t)g_msvcp_ostream_vbtable);
        wr64(self + 8, (uint64_t)(uintptr_t)g_msvcp_cerr_ios_vtbl);
    }
    uint64_t ios = stream_get_ios(self);
    if (ios) ios_init_obj_w(ios, sb);
    RET(self);
}
static void wistream_ctor_(CPU *c)
{
    uint64_t self = A(0), sb = A(1);
    if (self && AI(3)) { /* _MostDerived != 0 */
        msvcp_init_cerr();
        wr64(self, (uint64_t)(uintptr_t)g_msvcp_istream_vbtable);
        wr64(self + 16, (uint64_t)(uintptr_t)g_msvcp_cerr_ios_vtbl);
    }
    if (self) wr64(self + 8, 0); /* _Chcount = 0 */
    uint64_t ios = stream_get_ios(self);
    if (ios) ios_init_obj_w(ios, sb);
    RET(self);
}
static void wiostream_ctor_(CPU *c)
{
    uint64_t self = A(0), sb = A(1);
    if (self && AI(2)) { /* _MostDerived != 0 */
        msvcp_init_cerr();
        wr64(self, (uint64_t)(uintptr_t)g_msvcp_iostream_i_vbtable);
        wr64(self + 16, (uint64_t)(uintptr_t)g_msvcp_iostream_o_vbtable);
        wr64(self + 24, (uint64_t)(uintptr_t)g_msvcp_cerr_ios_vtbl);
    }
    if (self) wr64(self + 8, 0);
    uint64_t ios = stream_get_ios(self);
    if (ios) ios_init_obj_w(ios, sb);
    RET(self);
}
static void wostream_put_chars(CPU *c, uint64_t self, const uint16_t *s, size_t n)
{
    uint64_t ios = stream_get_ios(self);
    if (!ios) return;
    uint64_t sb = rd64(ios + 0x48);
    if (sb) sbw_putn_impl(c, sb, s, (int64_t)n);
    wr64(ios + 0x28, 0);
}
static void wostream_put_ascii(CPU *c, uint64_t self, const char *s, size_t n)
{
    uint16_t wb[128];
    size_t pos = 0;
    while (pos < n) {
        size_t chunk = n - pos;
        if (chunk > 128) chunk = 128;
        for (size_t i = 0; i < chunk; i++) wb[i] = (uint16_t)(uint8_t)s[pos + i];
        wostream_put_chars(c, self, wb, chunk);
        pos += chunk;
    }
}
static void wostream_put_(CPU *c) { uint16_t ch = (uint16_t)A(1); wostream_put_chars(c, A(0), &ch, 1); RET(A(0)); }
static void wostream_write_(CPU *c)
{
    uint64_t self = A(0); const uint16_t *s = (const uint16_t *)AP(1); int64_t n = (int64_t)A(2);
    if (s && n > 0) wostream_put_chars(c, self, s, (size_t)n);
    RET(self);
}
static void wostream_ins_int(CPU *c, int is_signed, int64_t sv, uint64_t uv)
{
    uint64_t self = A(0), ios = stream_get_ios(self);
    fmt_int_t f; fmt_int_build(&f, ios, is_signed, sv, uv);
    uint16_t fill = ios ? rd16(ios + 0x58) : (uint16_t)' ';
    if (!fill) fill = (uint16_t)' ';
    uint16_t pad[64]; size_t done = 0;
    wostream_put_ascii(c, self, f.core, f.pad_at);
    while (done < f.pad) {
        size_t chunk = f.pad - done > 64 ? 64 : f.pad - done;
        for (size_t i = 0; i < chunk; i++) pad[i] = fill;
        wostream_put_chars(c, self, pad, chunk);
        done += chunk;
    }
    wostream_put_ascii(c, self, f.core + f.pad_at, f.len - f.pad_at);
    RET(self);
}
static void wostream_ins_bool_(CPU *c) { char b[8]; int n = snprintf(b, sizeof b, "%d", (A(1) & 0xFF) ? 1 : 0); wostream_put_ascii(c, A(0), b, (size_t)n); RET(A(0)); }
static void wostream_ins_i16_(CPU *c) { wostream_ins_int(c, 1, (short)A(1), (uint16_t)A(1)); }
static void wostream_ins_u16_(CPU *c) { wostream_ins_int(c, 0, 0, (uint16_t)A(1)); }
static void wostream_ins_i32_(CPU *c) { wostream_ins_int(c, 1, AI(1), (uint32_t)AI(1)); }
static void wostream_ins_u32_(CPU *c) { wostream_ins_int(c, 0, 0, AU(1)); }
static void wostream_ins_i64_(CPU *c) { wostream_ins_int(c, 1, (int64_t)A(1), A(1)); }
static void wostream_ins_u64_(CPU *c) { wostream_ins_int(c, 0, 0, A(1)); }
static void wostream_ins_f32_(CPU *c)
{
    uint64_t ios = stream_get_ios(A(0));
    int prec = ios ? (int)rd64(ios + 0x20) : 6;
    if (prec < 0 || prec > 20) prec = 6;
    char b[64]; int n = snprintf(b, sizeof b, "%.*g", prec, (double)AF(1));
    wostream_put_ascii(c, A(0), b, (size_t)n);
    RET(A(0));
}
static void wostream_ins_f64_(CPU *c)
{
    uint64_t ios = stream_get_ios(A(0));
    int prec = ios ? (int)rd64(ios + 0x20) : 6;
    if (prec < 0 || prec > 20) prec = 6;
    char b[64]; int n = snprintf(b, sizeof b, "%.*g", prec, AD(1));
    wostream_put_ascii(c, A(0), b, (size_t)n);
    RET(A(0));
}
static void wostream_ins_ptr_(CPU *c) { char b[32]; int n = snprintf(b, sizeof b, "%016llX", (unsigned long long)A(1)); wostream_put_ascii(c, A(0), b, (size_t)n); RET(A(0)); }
static int wistream_skip_ws(CPU *c, uint64_t self, uint64_t *out_ios, uint64_t *out_sb)
{
    uint64_t ios = stream_get_ios(self);
    uint64_t sb = ios ? rd64(ios + 0x48) : 0;
    if (out_ios) *out_ios = ios;
    if (out_sb) *out_sb = sb;
    if (!ios || !sb || (rd32(ios + 0x10) & 6)) return 0;
    if (rd32(ios + 0x18) & 0x0001) { /* skipws */
        for (;;) {
            uint16_t ch = sbw_sgetc_impl(c, sb);
            if (ch == 0xFFFFu) { wr32(ios + 0x10, rd32(ios + 0x10) | 1); return 0; }
            if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n' || ch == '\v' || ch == '\f')
                sbw_sbumpc_impl(c, sb);
            else
                break;
        }
    }
    return 1;
}
static int wistream_read_token(CPU *c, uint64_t self, char *buf, size_t cap)
{
    uint64_t ios = 0, sb = 0;
    if (!wistream_skip_ws(c, self, &ios, &sb)) {
        if (ios) wr32(ios + 0x10, rd32(ios + 0x10) | 2); /* failbit */
        return 0;
    }
    size_t n = 0;
    while (n + 1 < cap) {
        uint16_t ch = sbw_sgetc_impl(c, sb);
        if (ch == 0xFFFFu) { wr32(ios + 0x10, rd32(ios + 0x10) | 1); break; }
        if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n' || ch == '\v' || ch == '\f') break;
        sbw_sbumpc_impl(c, sb);
        buf[n++] = (ch < 0x80) ? (char)ch : '?';
    }
    buf[n] = 0;
    if (!n && ios) wr32(ios + 0x10, rd32(ios + 0x10) | 2);
    return (int)n;
}
static int wistream_base(uint64_t self)
{
    uint64_t ios = stream_get_ios(self);
    uint32_t fl = ios ? rd32(ios + 0x18) : 0;
    if (fl & 0x0800) return 16; /* hex */
    if (fl & 0x0400) return 8;  /* oct */
    return 10;
}
/* basic_istream<char>::_Ipfx: the sentry check behind getline/operator>>.
 * Returning false unconditionally made every formatted read fail. */
static void istream_ipfx_(CPU *c)
{
    uint64_t self = A(0); int noskip = AI(1) & 1;
    uint64_t ios = stream_get_ios(self);
    if (!ios) RET(0);
    uint64_t sb = rd64(ios + 0x48);
    if (!sb || rd32(ios + 0x10)) {
        wr32(ios + 0x10, rd32(ios + 0x10) | (sb ? 2u : 6u));
        RET(0);
    }
    if (!noskip && (rd32(ios + 0x18) & 0x0001 /* skipws */)) {
        for (;;) {
            int ch = sbn_sgetc_impl(c, sb);
            if (ch == -1) { wr32(ios + 0x10, rd32(ios + 0x10) | 3u); RET(0); }
            if (!isspace((unsigned char)ch)) break;
            sbn_sbumpc_impl(c, sb);
        }
    }
    RET(1);
}
/* basic_istream<char>::read/peek/gcount/tellg/seekg(pos): these were stubs (read did
 * nothing, tellg reported offset 0, gcount 0), so any ifstream-based load - profile.dat,
 * saves - saw an empty file. _Chcount lives at istream+8; ios_base::_State at ios+0x10. */
static void istream_read_(CPU *c)
{
    uint64_t self = A(0), dst = A(1); int64_t n = (int64_t)A(2);
    uint64_t ios = stream_get_ios(self), sb = ios ? rd64(ios + 0x48) : 0;
    if (self) wr64(self + 8, 0);
    if (!ios) RET(self);
    if (!sb || rd32(ios + 0x10)) { wr32(ios + 0x10, rd32(ios + 0x10) | (sb ? 2u : 6u)); RET(self); }
    if (n > 0) {
        int64_t got = sb_sgetn_impl(c, sb, dst, n);
        wr64(self + 8, (uint64_t)got);
        if (got != n) wr32(ios + 0x10, rd32(ios + 0x10) | 3u);   /* eofbit | failbit */
    }
    RET(self);
}
static void istream_peek_(CPU *c)
{
    uint64_t self = A(0), ios = stream_get_ios(self), sb = ios ? rd64(ios + 0x48) : 0;
    if (self) wr64(self + 8, 0);
    if (!ios) RET((uint32_t)-1);
    if (!sb || rd32(ios + 0x10)) { wr32(ios + 0x10, rd32(ios + 0x10) | (sb ? 2u : 6u)); RET((uint32_t)-1); }
    int ch = sbn_sgetc_impl(c, sb);
    if (ch == -1) wr32(ios + 0x10, rd32(ios + 0x10) | 1u);      /* eofbit */
    RET((uint32_t)ch);
}
static void istream_gcount_(CPU *c) { RET(A(0) ? rd64(A(0) + 8) : 0); }
/* tellg: pos_type is fpos<_Mbstatet> (24 bytes, returned via hidden pointer in A(1)). */
static void istream_tellg_(CPU *c)
{
    uint64_t self = A(0), sr = A(1);
    uint64_t ios = stream_get_ios(self), sb = ios ? rd64(ios + 0x48) : 0;
    int ok = 0;
    if (sr) { wr64(sr, (uint64_t)-1); wr64(sr + 8, 0); wr64(sr + 16, 0); }
    if (sr && sb && !(rd32(ios + 0x10) & 6u)) {
        uint64_t vt = rd64(sb), seekoff = vt > 0x10000 ? rd64(vt + 10 * 8) : 0;
        if (seekoff > 0x10000 && !W64_IS_SENTINEL(seekoff)) {
            w64_call(c, seekoff, 5, sb, sr, 0ull, 1ull /* cur */, 1ull /* in */);
            ok = 1;
        }
    }
    (void)ok;
    RET(sr);
}
/* seekg(pos_type): the 24-byte fpos is passed by pointer in A(1). */
static void istream_seekg_pos_(CPU *c)
{
    uint64_t self = A(0), pos = A(1);
    uint64_t ios = stream_get_ios(self), sb = ios ? rd64(ios + 0x48) : 0;
    if (!ios) RET(self);
    wr32(ios + 0x10, rd32(ios + 0x10) & ~1u);                    /* clear eofbit */
    if (rd32(ios + 0x10) & 6u) RET(self);
    int ok = 0;
    uint64_t vt = sb ? rd64(sb) : 0, seekpos = vt > 0x10000 ? rd64(vt + 11 * 8) : 0;
    if (pos && seekpos > 0x10000 && !W64_IS_SENTINEL(seekpos)) {
        uint64_t res[3] = { 0, 0, 0 };
        w64_call(c, seekpos, 4, sb, (uint64_t)(uintptr_t)res, pos, 1ull /* in */);
        ok = (int64_t)(res[0] + res[1]) != -1;
    }
    if (!ok) wr32(ios + 0x10, rd32(ios + 0x10) | 2u);            /* failbit */
    RET(self);
}
static void wistream_ipfx_(CPU *c)
{
    uint64_t self = A(0); int noskip = AI(1) & 1;
    uint64_t ios = stream_get_ios(self), sb = ios ? rd64(ios + 0x48) : 0;
    if (!ios || !sb || (rd32(ios + 0x10) & 6)) RET(0);
    if (!noskip && !wistream_skip_ws(c, self, NULL, NULL)) RET(0);
    RET(1);
}
static void wistream_peek_(CPU *c)
{
    uint64_t ios = stream_get_ios(A(0)), sb = ios ? rd64(ios + 0x48) : 0;
    if (A(0)) wr64(A(0) + 8, 0);
    RET(sb ? (uint32_t)sbw_sgetc_impl(c, sb) : 0xFFFFu);
}
static void wistream_gcount_(CPU *c) { uint64_t self = A(0); RET(self ? rd64(self + 8) : 0); }
static void wistream_get1_(CPU *c)
{
    uint64_t self = A(0), ios = stream_get_ios(self), sb = ios ? rd64(ios + 0x48) : 0;
    uint16_t ch = sb ? sbw_sbumpc_impl(c, sb) : 0xFFFFu;
    if (self) wr64(self + 8, ch == 0xFFFFu ? 0 : 1);
    if (ch == 0xFFFFu && ios) wr32(ios + 0x10, rd32(ios + 0x10) | 3);
    RET((uint32_t)ch);
}
static void wistream_get_ref_(CPU *c)
{
    uint64_t self = A(0), dst = A(1), ios = stream_get_ios(self), sb = ios ? rd64(ios + 0x48) : 0;
    uint16_t ch = sb ? sbw_sbumpc_impl(c, sb) : 0xFFFFu;
    if (self) wr64(self + 8, ch == 0xFFFFu ? 0 : 1);
    if (ch != 0xFFFFu && dst) wr16(dst, ch);
    else if (ios) wr32(ios + 0x10, rd32(ios + 0x10) | 3);
    RET(self);
}
static void wistream_read_(CPU *c)
{
    uint64_t self = A(0), dst = A(1); int64_t cnt = (int64_t)A(2);
    uint64_t ios = stream_get_ios(self), sb = ios ? rd64(ios + 0x48) : 0;
    int64_t got = 0;
    if (sb && dst && cnt > 0) {
        while (got < cnt) {
            uint16_t ch = sbw_sbumpc_impl(c, sb);
            if (ch == 0xFFFFu) { if (ios) wr32(ios + 0x10, rd32(ios + 0x10) | 3); break; }
            wr16(dst + (uint64_t)got * 2, ch);
            got++;
        }
    }
    if (self) wr64(self + 8, (uint64_t)got);
    RET(self);
}
static void wistream_getline_(CPU *c)
{
    uint64_t self = A(0), dst = A(1); int64_t cnt = (int64_t)A(2); uint16_t delim = (uint16_t)A(3);
    uint64_t ios = stream_get_ios(self), sb = ios ? rd64(ios + 0x48) : 0;
    int64_t got = 0;
    if (sb && dst && cnt > 0) {
        while (got + 1 < cnt) {
            uint16_t ch = sbw_sbumpc_impl(c, sb);
            if (ch == 0xFFFFu) { if (ios) wr32(ios + 0x10, rd32(ios + 0x10) | (got ? 1 : 3)); break; }
            if (ch == delim) { got++; break; }
            wr16(dst + (uint64_t)got * 2, ch);
            got++;
        }
        int64_t term = (got < cnt) ? got : cnt - 1;
        wr16(dst + (uint64_t)term * 2, 0);
    }
    if (self) wr64(self + 8, (uint64_t)got);
    RET(self);
}
static void wistream_ignore_(CPU *c)
{
    uint64_t self = A(0); int64_t cnt = (int64_t)A(1); uint16_t delim = (uint16_t)A(2);
    uint64_t ios = stream_get_ios(self), sb = ios ? rd64(ios + 0x48) : 0;
    int64_t got = 0;
    if (sb && cnt > 0) {
        while (got < cnt) {
            uint16_t ch = sbw_sbumpc_impl(c, sb);
            if (ch == 0xFFFFu) { if (ios) wr32(ios + 0x10, rd32(ios + 0x10) | 1); break; }
            got++;
            if (delim != 0xFFFFu && ch == delim) break;
        }
    }
    if (self) wr64(self + 8, (uint64_t)got);
    RET(self);
}
static void wistream_ext_i16_(CPU *c) { char b[64]; if (wistream_read_token(c, A(0), b, sizeof b) && A(1)) wr16(A(1), (uint16_t)(int16_t)strtol(b, NULL, wistream_base(A(0)))); RET(A(0)); }
static void wistream_ext_u16_(CPU *c) { char b[64]; if (wistream_read_token(c, A(0), b, sizeof b) && A(1)) wr16(A(1), (uint16_t)strtoul(b, NULL, wistream_base(A(0)))); RET(A(0)); }
static void wistream_ext_i32_(CPU *c) { char b[64]; if (wistream_read_token(c, A(0), b, sizeof b) && A(1)) wr32(A(1), (uint32_t)(int32_t)strtol(b, NULL, wistream_base(A(0)))); RET(A(0)); }
static void wistream_ext_u32_(CPU *c) { char b[64]; if (wistream_read_token(c, A(0), b, sizeof b) && A(1)) wr32(A(1), (uint32_t)strtoul(b, NULL, wistream_base(A(0)))); RET(A(0)); }
static void wistream_ext_i64_(CPU *c) { char b[64]; if (wistream_read_token(c, A(0), b, sizeof b) && A(1)) wr64(A(1), (uint64_t)strtoll(b, NULL, wistream_base(A(0)))); RET(A(0)); }
static void wistream_ext_u64_(CPU *c) { char b[64]; if (wistream_read_token(c, A(0), b, sizeof b) && A(1)) wr64(A(1), (uint64_t)strtoull(b, NULL, wistream_base(A(0)))); RET(A(0)); }
static void wistream_ext_bool_(CPU *c) { char b[64]; if (wistream_read_token(c, A(0), b, sizeof b) && A(1)) wr8(A(1), (uint8_t)(strtol(b, NULL, 10) != 0)); RET(A(0)); }
static void wistream_ext_f32_(CPU *c) { char b[64]; if (wistream_read_token(c, A(0), b, sizeof b) && A(1)) { float v = strtof(b, NULL); uint32_t u; memcpy(&u, &v, 4); wr32(A(1), u); } RET(A(0)); }
static void wistream_ext_f64_(CPU *c) { char b[64]; if (wistream_read_token(c, A(0), b, sizeof b) && A(1)) { double v = strtod(b, NULL); uint64_t u; memcpy(&u, &v, 8); wr64(A(1), u); } RET(A(0)); }
static void wistream_ext_ptr_(CPU *c) { char b[64]; if (wistream_read_token(c, A(0), b, sizeof b) && A(1)) wr64(A(1), (uint64_t)strtoull(b, NULL, 16)); RET(A(0)); }
static void ctype_w_widen_rng_(CPU *c)
{
    uint64_t f = A(1), l = A(2), dst = A(3);
    while (f < l) { wr16(dst, (uint16_t)rd8(f)); f++; dst += 2; }
    RET(l);
}
static void ctype_w_narrow_rng_(CPU *c)
{
    uint64_t f = A(1), l = A(2), dst = A(4); uint8_t dflt = (uint8_t)A(3);
    while (f < l) { uint16_t ch = rd16(f); wr8(dst, ch < 0x80 ? (uint8_t)ch : dflt); f += 2; dst++; }
    RET(l);
}
static void ctype_w_is_(CPU *c)
{
    uint16_t mask = (uint16_t)A(1), ch = (uint16_t)A(2);
    int r = 0;
    if (ch < 0x80) {
        if ((mask & 0x01) && (ch >= 'A' && ch <= 'Z')) r = 1;
        if ((mask & 0x02) && (ch >= 'a' && ch <= 'z')) r = 1;
        if ((mask & 0x04) && (ch >= '0' && ch <= '9')) r = 1;
        if ((mask & 0x08) && (ch == ' ' || (ch >= 9 && ch <= 13))) r = 1;
        if ((mask & 0x10) && ((ch >= 33 && ch <= 47) || (ch >= 58 && ch <= 64) || (ch >= 91 && ch <= 96) || (ch >= 123 && ch <= 126))) r = 1;
        if ((mask & 0x20) && (ch < 32 || ch == 127)) r = 1;
        if ((mask & 0x40) && (ch == ' ')) r = 1;
        if ((mask & 0x80) && ((ch >= '0' && ch <= '9') || (ch >= 'A' && ch <= 'F') || (ch >= 'a' && ch <= 'f'))) r = 1;
    }
    RET(r);
}
static void ctype_w_tolower_(CPU *c) { uint16_t ch = (uint16_t)A(1); RET((ch >= 'A' && ch <= 'Z') ? (uint16_t)(ch + 32) : ch); }
static void ctype_w_toupper_(CPU *c) { uint16_t ch = (uint16_t)A(1); RET((ch >= 'a' && ch <= 'z') ? (uint16_t)(ch - 32) : ch); }

/* Additional ios_base & wide-stream helpers */
static void ios_good_(CPU *c)    { uint64_t ios = A(0); RET(ios ? (rd32(ios + 0x10) == 0) : 0); }
static void ios_eof_(CPU *c)     { uint64_t ios = A(0); RET(ios ? ((rd32(ios + 0x10) & 1) != 0) : 1); }
static void ios_fail_(CPU *c)    { uint64_t ios = A(0); RET(ios ? ((rd32(ios + 0x10) & 6) != 0) : 1); }
static void ios_bad_(CPU *c)     { uint64_t ios = A(0); RET(ios ? ((rd32(ios + 0x10) & 4) != 0) : 1); }
static void ios_op_bool_(CPU *c) { uint64_t ios = A(0); RET(ios ? ((rd32(ios + 0x10) & 6) == 0) : 0); }
static void ios_rdstate_(CPU *c) { uint64_t ios = A(0); RET(ios ? rd32(ios + 0x10) : 4); }
static void ios_flags_get_(CPU *c) { uint64_t ios = A(0); RET(ios ? rd32(ios + 0x18) : 0x0201); }
static void ios_flags_set_(CPU *c)
{
    uint64_t ios = A(0); uint32_t old = ios ? rd32(ios + 0x18) : 0x0201;
    if (ios) wr32(ios + 0x18, (uint32_t)AI(1));
    RET(old);
}
static void ios_setf1_(CPU *c)
{
    uint64_t ios = A(0); uint32_t old = ios ? rd32(ios + 0x18) : 0x0201;
    if (ios) wr32(ios + 0x18, old | (uint32_t)AI(1));
    RET(old);
}
static void ios_setf2_(CPU *c)
{
    uint64_t ios = A(0); uint32_t old = ios ? rd32(ios + 0x18) : 0x0201;
    uint32_t fl = (uint32_t)AI(1), mask = (uint32_t)AI(2);
    if (ios) wr32(ios + 0x18, (old & ~mask) | (fl & mask));
    RET(old);
}
static void ios_unsetf_(CPU *c)
{
    uint64_t ios = A(0);
    if (ios) wr32(ios + 0x18, rd32(ios + 0x18) & ~(uint32_t)AI(1));
    RETV();
}
static void ios_prec_get_(CPU *c) { uint64_t ios = A(0); RET(ios ? rd64(ios + 0x20) : 6); }
static void ios_prec_set_(CPU *c)
{
    uint64_t ios = A(0), old = ios ? rd64(ios + 0x20) : 6;
    if (ios) wr64(ios + 0x20, A(1));
    RET(old);
}
static void ios_width_get_(CPU *c) { uint64_t ios = A(0); RET(ios ? rd64(ios + 0x28) : 0); }
static void ios_width_set_(CPU *c)
{
    uint64_t ios = A(0), old = ios ? rd64(ios + 0x28) : 0;
    if (ios) wr64(ios + 0x28, A(1));
    RET(old);
}
static void ios_xalloc_(CPU *c) { static int idx = 0; RET(__atomic_fetch_add(&idx, 1, __ATOMIC_RELAXED)); }
static void wios_tie_get_(CPU *c) { uint64_t ios = A(0); RET(ios ? rd64(ios + 0x50) : 0); }
static void wios_tie_set_(CPU *c)
{
    uint64_t ios = A(0), old = ios ? rd64(ios + 0x50) : 0;
    if (ios) wr64(ios + 0x50, A(1));
    RET(old);
}
static void sbw_gnavail_(CPU *c)
{
    uint64_t s = A(0), gc = s ? rd64(s + 0x50) : 0;
    RET(gc ? (uint64_t)(int64_t)(int32_t)rd32(gc) : 0);
}
static void sbw_pnavail_(CPU *c)
{
    uint64_t s = A(0), pc = s ? rd64(s + 0x58) : 0;
    RET(pc ? (uint64_t)(int64_t)(int32_t)rd32(pc) : 0);
}
static void sbw_gndec_(CPU *c)
{
    uint64_t s = A(0), gp = s ? rd64(s + 0x38) : 0, gc = s ? rd64(s + 0x50) : 0;
    if (!gp || !gc) RET(0);
    uint64_t p = rd64(gp) - 2;
    wr64(gp, p); wr32(gc, rd32(gc) + 1);
    RET(p);
}
static void sbw_pndec_(CPU *c)
{
    uint64_t s = A(0), pp = s ? rd64(s + 0x40) : 0, pc = s ? rd64(s + 0x58) : 0;
    if (!pp || !pc) RET(0);
    uint64_t p = rd64(pp) - 2;
    wr64(pp, p); wr32(pc, rd32(pc) + 1);
    RET(p);
}
static void wistream_getline2_(CPU *c) { c->r9 = '\n'; wistream_getline_(c); }
static void wistream_get_str2_(CPU *c) { c->r9 = '\n'; wistream_getline_(c); }
static void wistream_readsome_(CPU *c)
{
    uint64_t self = A(0), dst = A(1); int64_t cnt = (int64_t)A(2);
    uint64_t ios = stream_get_ios(self), sb = ios ? rd64(ios + 0x48) : 0;
    uint64_t gp = sb ? rd64(sb + 0x38) : 0, gc = sb ? rd64(sb + 0x50) : 0;
    int64_t avail = (gp && gc) ? (int32_t)rd32(gc) : 0;
    int64_t n = (cnt > 0 && avail > 0 && dst) ? (cnt < avail ? cnt : avail) : 0;
    if (n > 0) {
        uint64_t p = rd64(gp);
        memcpy((void *)(uintptr_t)dst, (const void *)(uintptr_t)p, (size_t)n * 2);
        wr64(gp, p + (uint64_t)n * 2);
        wr32(gc, (uint32_t)(avail - n));
    }
    if (self) wr64(self + 8, (uint64_t)n);
    RET((uint64_t)n);
}
FILE *w64_trace_fp; /* profile.dat stream being traced (read ops logged by ucrt shims) */
unsigned w64_trace_n;
void w64_trace_op(const char *what, long a, long b, long r)
{
    if (w64_trace_n >= 120) return;
    w64_trace_n++;
    w64_log("[profile-io] %s(%ld,%ld) -> %ld", what, a, b, r);
}
/* Diagnostics: the profile step retries _Fiopen forever; log the first opens and every failure. */
static void fiopen_log(const char *win, const char *host, const char *m, FILE *fp, int en)
{
    static unsigned nok, nfail, nsave; static int maxsave;
    int write = m && (strchr(m, 'w') || strchr(m, 'a') || strchr(m, '+'));
    /* saveN.dat probing: count it, report only the highest N reached. */
    const char *b = strrchr(win, '\\'); b = b ? b + 1 : win;
    if (!fp && !strncmp(b, "save", 4) && isdigit((unsigned char)b[4])) {
        int n = atoi(b + 4); nsave++;
        if (n > maxsave) maxsave = n;
        if (nsave == 1 || (nsave % 100) == 0)
            w64_log("[fiopen] saveN.dat probes=%u highest=%d (last '%s')", nsave, maxsave, win);
        return;
    }
    if (!strcmp(b, "profile.dat")) {
        w64_log("[fiopen] profile.dat '%s' -> '%s' mode=%s %s errno=%d", win, host, m, fp ? "ok" : "FAILED", en);
        if (fp) {
            static int dumped;
            w64_trace_fp = fp;
            if (!dumped) {
                dumped = 1;
                FILE *d = fopen(host, "rb");
                if (d) {
                    unsigned char buf[48]; size_t n = fread(buf, 1, sizeof buf, d);
                    fseek(d, 0, SEEK_END); long sz = ftell(d); fclose(d);
                    char hx[110]; size_t k = 0;
                    for (size_t i = 0; i < n && k + 3 < sizeof hx; i++) k += (size_t)snprintf(hx + k, sizeof hx - k, "%02x", buf[i]);
                    w64_log("[profile-io] file size %ld, first %zu bytes: %s", sz, n, hx);
                }
            }
        }
        return;
    }
    if (fp && !write && nok >= 60) return;
    if (!fp && nfail >= 200) return;
    if (fp) nok++; else nfail++;
    if (fp) w64_log("[fiopen] '%s' -> '%s' mode=%s ok", win, host, m);
    else w64_log("[fiopen] '%s' -> '%s' mode=%s FAILED errno=%d (%s)", win, host, m, en, strerror(en));
}
/* Save-slot probing (save1..206.dat, repeated every frame at the profile
 * dialog) now resolves into Android/media (FUSE): each fopen there costs
 * ~ms, collapsing FPS to single digits. Cache the save directory listing;
 * a read probe for a name absent from the listing fails ENOENT in-memory.
 * Listing refreshes every 30 s and after any write-mode open. */
static int save_probe_absent(const char *host, const char *m)
{
    if (m[0] != 'r' || m[1] == '+') return 0;
    const char *b = strrchr(host, '/'); if (!b) return 0; b++;
    int is_save = !strncmp(b, "save", 4) && isdigit((unsigned char)b[4]);
    int is_profile = !strcmp(b, "profile.dat");
    if (!is_save && !is_profile) return 0;
    static char dir[1200]; static char names[512][64]; static int nnames = -1;
    static struct timespec stamp;
    char d[1200]; size_t dl = (size_t)(b - host - 1);
    if (dl >= sizeof d) return 0;
    memcpy(d, host, dl); d[dl] = 0;
    struct timespec now; clock_gettime(CLOCK_MONOTONIC, &now);
    long age_ms = (now.tv_sec - stamp.tv_sec) * 1000 + (now.tv_nsec - stamp.tv_nsec) / 1000000;
    if (nnames < 0 || strcmp(dir, d) || age_ms > 30000) {
        snprintf(dir, sizeof dir, "%s", d); nnames = 0; stamp = now;
        DIR *dp = opendir(d);
        if (dp) { struct dirent *e;
            while ((e = readdir(dp)) && nnames < 512)
                snprintf(names[nnames++], 64, "%s", e->d_name);
            closedir(dp);
        }
        w64_log("[fiopen] save dir listing %s: %d entries", d, nnames);
        for (int i = 0; i < nnames; i++)
            if (strstr(names[i], ".dat"))
                w64_log("[fiopen]   %s", names[i]);
    }
    for (int i = 0; i < nnames; i++)
        if (!strcmp(names[i], b)) return 0;
    return 1;
}
static void save_listing_invalidate(void) { /* next probe re-lists */ }
static FILE *fiopen_host(const char *host, const char *m)
{
    if (save_probe_absent(host, m)) { errno = ENOENT; return NULL; }
    FILE *fp = fopen(host, m);
    if (fp && m[0] != 'r') save_listing_invalidate();
    return fp;
}
static void msvcp_fiopen_a_(CPU *c)
{
    const char *p = AS(0);
    int mode = AI(1);
    const char *m = (mode & 2) ? ((mode & 1) ? "r+b" : "wb") : "rb";
    char host[1400];
    w64_host_path(p, host, sizeof host);
    FILE *fp = fiopen_host(host, m);
    fiopen_log(p ? p : "", host, m, fp, errno);
    RET((uint64_t)(uintptr_t)fp);
}
static void msvcp_fiopen_w_(CPU *c)
{
    char *p = w16_to_utf8(AP(0), -1);
    char host[1400];
    int mode = AI(1);
    const char *m = (mode & 2) ? ((mode & 1) ? "r+b" : "wb") : "rb";
    w64_host_path(p ? p : "", host, sizeof host);
    FILE *fp = fiopen_host(host, m);
    fiopen_log(p ? p : "", host, m, fp, errno);
    free(p);
    RET((uint64_t)(uintptr_t)fp);
}

/* ---- UCRT heap ---- */
static void u_calloc_(CPU *c)
{
    size_t n = (size_t)A(0), s = (size_t)A(1);
    if (!n || !s) { n = 1; s = 1; }
    RET((uint64_t)(uintptr_t)calloc(n, s));
}
static void u_realloc_(CPU *c) { RET((uint64_t)(uintptr_t)realloc(AP(0), (size_t)A(1))); }
static void u_aligned_malloc_(CPU *c)
{
    size_t sz = (size_t)A(0), align = (size_t)A(1);
    if (align < sizeof(void *)) align = sizeof(void *);
    if (align & (align - 1)) align = 16;
    /* store original allocation pointer and size right before returned aligned block */
    size_t extra = align + 2 * sizeof(void *);
    uint8_t *raw = malloc(sz + extra);
    if (!raw) RET(0);
    uintptr_t p = ((uintptr_t)(raw + 2 * sizeof(void *)) + (align - 1)) & ~(align - 1);
    ((void **)p)[-1] = raw;
    ((size_t *)p)[-2] = sz;
    RET((uint64_t)p);
}
static void u_aligned_free_(CPU *c)
{
    void *p = AP(0);
    if (p) free(((void **)p)[-1]);
    RETV();
}
static void u_aligned_msize_(CPU *c)
{
    void *p = AP(0);
    RET(p ? ((size_t *)p)[-2] : 0);
}
static void u_aligned_realloc_(CPU *c)
{
    void *oldp = AP(0);
    size_t sz = (size_t)A(1), align = (size_t)A(2);
    if (!oldp) { c->rcx = sz; c->rdx = align; u_aligned_malloc_(c); return; }
    if (!sz) { free(((void **)oldp)[-1]); RET(0); }
    size_t oldsz = ((size_t *)oldp)[-2];
    CPU tmp = *c; tmp.rcx = sz; tmp.rdx = align;
    u_aligned_malloc_(&tmp);
    void *np = (void *)(uintptr_t)tmp.rax;
    if (!np) RET(0);
    memcpy(np, oldp, oldsz < sz ? oldsz : sz);
    free(((void **)oldp)[-1]);
    RET((uint64_t)(uintptr_t)np);
}

/* ---- UCRT math ---- */
static void m_sqrt_(CPU *c) { RETD(sqrt(FD(0))); }
static void m_sqrtf_(CPU *c) { RETF(sqrtf(FF(0))); }
static void m_ceil_(CPU *c) { RETD(ceil(FD(0))); }
static void m_ceilf_(CPU *c) { RETF(ceilf(FF(0))); }
static void m_exp_(CPU *c) { RETD(exp(FD(0))); }
static void m_exp2_(CPU *c) { RETD(exp2(FD(0))); }
static void m_log_(CPU *c) { RETD(log(FD(0))); }
static void m_log2_(CPU *c) { RETD(log2(FD(0))); }
static void m_log2f_(CPU *c) { RETF(log2f(FF(0))); }
static void m_logbf_(CPU *c) { RETF(logbf(FF(0))); }
static void m_fabs_(CPU *c) { RETD(fabs(FD(0))); }
static void m_round_(CPU *c) { RETD(round(FD(0))); }
static void m_roundf_(CPU *c) { RETF(roundf(FF(0))); }
static void m_lroundf_(CPU *c) { RET((uint32_t)(long)lroundf(FF(0))); }
static void m_trunc_(CPU *c) { RETD(trunc(FD(0))); }
static void m_truncf_(CPU *c) { RETF(truncf(FF(0))); }
static void m_asin_(CPU *c) { RETD(asin(FD(0))); }
static void m_acos_(CPU *c) { RETD(acos(FD(0))); }
static void m_atan_(CPU *c) { RETD(atan(FD(0))); }
static void m_sinhf_(CPU *c) { RETF(sinhf(FF(0))); }
static void m_tanhf_(CPU *c) { RETF(tanhf(FF(0))); }
static void m_hypot_(CPU *c) { RETD(hypot(FD(0), FD(1))); }
static void m_nextafterf_(CPU *c) { RETF(nextafterf(FF(0), FF(1))); }
static void m_modf_(CPU *c) { double ip = 0; double r = modf(FD(0), &ip); if (A(1)) memcpy(AP(1), &ip, 8); RETD(r); }
static void m_modff_(CPU *c) { float ip = 0; float r = modff(FF(0), &ip); if (A(1)) memcpy(AP(1), &ip, 4); RETF(r); }
static int fp_class_win(int fc)
{
    switch (fc) {
    case FP_INFINITE: return 1;
    case FP_NAN: return 2;
    case FP_NORMAL: return -1;
    case FP_SUBNORMAL: return -2;
    default: return 0;
    }
}
static void m_dclass_(CPU *c) { RET((uint32_t)fp_class_win(fpclassify(FD(0)))); }
static void m_fdclass_(CPU *c) { RET((uint32_t)fp_class_win(fpclassify(FF(0)))); }
static void m_dtest_(CPU *c)
{
    double v = 0;
    if (A(0)) memcpy(&v, AP(0), 8);
    RET((uint32_t)fp_class_win(fpclassify(v)));
}
static void m_dsign_(CPU *c) { RET((uint32_t)(signbit(FD(0)) ? 1 : 0)); }

/* ---- UCRT string & ctype ---- */
static void s_strlen_(CPU *c) { RET(A(0) ? strlen(AS(0)) : 0); }
static void s_strnlen_(CPU *c) { RET(A(0) ? strnlen(AS(0), (size_t)A(1)) : 0); }
static void s_strncmp_(CPU *c) { RET((uint32_t)strncmp(A(0) ? AS(0) : "", A(1) ? AS(1) : "", (size_t)A(2))); }
static void s_strnicmp_(CPU *c) { RET((uint32_t)strncasecmp(A(0) ? AS(0) : "", A(1) ? AS(1) : "", (size_t)A(2))); }
static void s_strncpy_(CPU *c) { RET(A(0) ? (uint64_t)(uintptr_t)strncpy(AP(0), A(1) ? AS(1) : "", (size_t)A(2)) : 0); }
static void s_strncat_(CPU *c) { RET(A(0) ? (uint64_t)(uintptr_t)strncat(AP(0), A(1) ? AS(1) : "", (size_t)A(2)) : 0); }
static void s_strpbrk_(CPU *c) { RET((A(0) && A(1)) ? (uint64_t)(uintptr_t)strpbrk(AS(0), AS(1)) : 0); }
static void s_strspn_(CPU *c) { RET((A(0) && A(1)) ? strspn(AS(0), AS(1)) : 0); }
static void s_strcspn_(CPU *c) { RET((A(0) && A(1)) ? strcspn(AS(0), AS(1)) : 0); }
static void s_wcsncpy_(CPU *c)
{
    uint16_t *d = (uint16_t *)AP(0); const uint16_t *s = AW(1); size_t n = (size_t)A(2), i = 0;
    if (d && s) { for (; i < n && s[i]; i++) d[i] = s[i]; for (; i < n; i++) d[i] = 0; }
    RET(A(0));
}
static void c_toupper_(CPU *c) { RET((uint32_t)toupper(AI(0) & 0xFF)); }
static void c_isalpha_(CPU *c) { RET((uint32_t)isalpha(AI(0) & 0xFF)); }
static void c_isdigit_(CPU *c) { RET((uint32_t)isdigit(AI(0) & 0xFF)); }
static void c_isxdigit_(CPU *c) { RET((uint32_t)isxdigit(AI(0) & 0xFF)); }
static void c_isalnum_(CPU *c) { RET((uint32_t)isalnum(AI(0) & 0xFF)); }
static void c_isspace_(CPU *c) { RET((uint32_t)isspace(AI(0) & 0xFF)); }
static void c_isprint_(CPU *c) { RET((uint32_t)isprint(AI(0) & 0xFF)); }
static void c_iscntrl_(CPU *c) { RET((uint32_t)iscntrl(AI(0) & 0xFF)); }
static void c_iswspace_(CPU *c) { RET((uint32_t)iswspace((wint_t)(AU(0) & 0xFFFF))); }
static void c_iswupper_(CPU *c) { RET((uint32_t)iswupper((wint_t)(AU(0) & 0xFFFF))); }
static void c_iswlower_(CPU *c) { RET((uint32_t)iswlower((wint_t)(AU(0) & 0xFFFF))); }
static void c_iswxdigit_(CPU *c) { RET((uint32_t)iswxdigit((wint_t)(AU(0) & 0xFFFF))); }
static void c_iswalpha_(CPU *c) { RET((uint32_t)iswalpha((wint_t)(AU(0) & 0xFFFF))); }
static void c_iswalnum_(CPU *c) { RET((uint32_t)iswalnum((wint_t)(AU(0) & 0xFFFF))); }
static void c_iswdigit_(CPU *c) { RET((uint32_t)iswdigit((wint_t)(AU(0) & 0xFFFF))); }

/* ---- UCRT convert ---- */
static void cv_atoi_(CPU *c) { RET((uint32_t)(A(0) ? atoi(AS(0)) : 0)); }
static void cv_atoll_(CPU *c) { RET((uint64_t)(A(0) ? atoll(AS(0)) : 0)); }
static void cv_atof_(CPU *c) { RETD(A(0) ? atof(AS(0)) : 0.0); }
static void cv_strtol_(CPU *c)
{
    char *end = NULL;
    long r = strtol(AS(0), &end, AI(2));
    if (A(1)) wr64(A(1), (uint64_t)(uintptr_t)end);
    RET((uint32_t)r);
}
static void cv_strtoul_(CPU *c)
{
    char *end = NULL;
    unsigned long r = strtoul(AS(0), &end, AI(2));
    if (A(1)) wr64(A(1), (uint64_t)(uintptr_t)end);
    RET((uint32_t)r);
}
static void cv_strtoll_(CPU *c)
{
    char *end = NULL;
    long long r = strtoll(AS(0), &end, AI(2));
    if (A(1)) wr64(A(1), (uint64_t)(uintptr_t)end);
    RET((uint64_t)r);
}
static void cv_strtod_(CPU *c)
{
    char *end = NULL;
    double r = strtod(AS(0), &end);
    if (A(1)) wr64(A(1), (uint64_t)(uintptr_t)end);
    RETD(r);
}
static void cv_wcstol_(CPU *c)
{
    const uint16_t *w = AW(0);
    if (!w) RET(0);
    char *u = w16_to_utf8(w, -1), *end = NULL;
    long r = strtol(u, &end, AI(2));
    if (A(1)) wr64(A(1), A(0) + 2 * (uint64_t)(end - u));
    free(u);
    RET((uint32_t)r);
}
static void cv_wcstoi64_(CPU *c)
{
    const uint16_t *w = AW(0);
    if (!w) RET(0);
    char *u = w16_to_utf8(w, -1), *end = NULL;
    long long r = strtoll(u, &end, AI(2));
    if (A(1)) wr64(A(1), A(0) + 2 * (uint64_t)(end - u));
    free(u);
    RET((uint64_t)r);
}
static void cv_wcstombs_(CPU *c)
{
    char *u = w16_to_utf8(AW(1), -1);
    size_t n = strlen(u);
    if (A(0)) {
        size_t cap = (size_t)A(2);
        size_t cp = n < cap ? n : cap;
        memcpy(AP(0), u, cp);
        if (cp < cap) ((char *)AP(0))[cp] = 0;
        n = cp;
    }
    free(u);
    RET(n);
}

/* ---- UCRT runtime / env / time / utility ---- */
static __thread int g_ucrt_errno = 0;
static void u_errno_(CPU *c) { RET((uint64_t)(uintptr_t)&g_ucrt_errno); }
static void u_getpid_(CPU *c) { RET((uint32_t)getpid()); }
static void u_strerror_(CPU *c) { RET((uint64_t)(uintptr_t)strerror(AI(0))); }
static void u_strerror_s_(CPU *c)
{
    if (A(0) && A(1)) snprintf(AP(0), (size_t)A(1), "%s", strerror(AI(2)));
    RET(0);
}
static void u_getenv_(CPU *c)
{
    const char *v = A(0) ? w64_getenv(AS(0)) : NULL;
    RET((uint64_t)(uintptr_t)v);
}
static void u_getenv_s_(CPU *c)
{
    size_t *req = (size_t *)AP(0);
    char *buf = AP(1); size_t cap = (size_t)A(2);
    const char *v = A(3) ? w64_getenv(AS(3)) : NULL;
    if (!v) { if (req) *req = 0; if (buf && cap) buf[0] = 0; RET(0); }
    size_t n = strlen(v) + 1;
    if (req) *req = n;
    if (buf && cap >= n) { memcpy(buf, v, n); RET(0); }
    RET(34 /* ERANGE */);
}
static void u_wgetenv_s_(CPU *c)
{
    size_t *req = (size_t *)AP(0);
    uint16_t *buf = (uint16_t *)AP(1); size_t cap = (size_t)A(2);
    char *k = w16_to_utf8(AW(3), -1);
    const char *v = k ? w64_getenv(k) : NULL;
    free(k);
    if (!v) { if (req) *req = 0; if (buf && cap) buf[0] = 0; RET(0); }
    int need = utf8_to_w16(v, NULL, 0);
    if (req) *req = (size_t)need;
    if (buf && cap >= (size_t)need) { utf8_to_w16(v, buf, (int)cap); RET(0); }
    RET(34);
}
static void u_setlocale_(CPU *c) { static char loc[] = "C"; RET((uint64_t)(uintptr_t)loc); }
static void u_signal_(CPU *c) { RET(0); }
static void u_raise_(CPU *c) { RET(0); }
static void u_div_(CPU *c)
{
    div_t d = div(AI(0), AI(1));
    uint64_t r = ((uint64_t)(uint32_t)d.rem << 32) | (uint32_t)d.quot;
    RET(r);
}
static void u_bsearch_(CPU *c)
{
    uint64_t key = A(0), base = A(1), num = A(2), sz = A(3), cmp = A(4);
    size_t lo = 0, hi = (size_t)num;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        uint64_t elem = base + mid * sz;
        int32_t r = (int32_t)w64_call(c, cmp, 2, key, elem);
        if (r == 0) RET(elem);
        if (r < 0) hi = mid; else lo = mid + 1;
    }
    RET(0);
}
static __thread struct tm g_tls_tm;
static void u_localtime64_(CPU *c)
{
    time_t t = A(0) ? (time_t)(int64_t)rd64(A(0)) : time(NULL);
    localtime_r(&t, &g_tls_tm);
    RET((uint64_t)(uintptr_t)&g_tls_tm);
}
static void u_gmtime64_(CPU *c)
{
    time_t t = A(0) ? (time_t)(int64_t)rd64(A(0)) : time(NULL);
    gmtime_r(&t, &g_tls_tm);
    RET((uint64_t)(uintptr_t)&g_tls_tm);
}
static void u_localtime64_s_(CPU *c)
{
    struct tm *out = AP(0);
    time_t t = A(1) ? (time_t)(int64_t)rd64(A(1)) : time(NULL);
    if (!out) RET(22);
    struct tm tmp; localtime_r(&t, &tmp);
    int32_t *p = (int32_t *)out;
    p[0]=tmp.tm_sec; p[1]=tmp.tm_min; p[2]=tmp.tm_hour; p[3]=tmp.tm_mday;
    p[4]=tmp.tm_mon; p[5]=tmp.tm_year; p[6]=tmp.tm_wday; p[7]=tmp.tm_yday; p[8]=tmp.tm_isdst;
    RET(0);
}
static void u_mktime64_(CPU *c)
{
    int32_t *p = (int32_t *)AP(0);
    if (!p) RET((uint64_t)-1);
    struct tm tmp = {0};
    tmp.tm_sec=p[0]; tmp.tm_min=p[1]; tmp.tm_hour=p[2]; tmp.tm_mday=p[3];
    tmp.tm_mon=p[4]; tmp.tm_year=p[5]; tmp.tm_isdst=p[8];
    RET((uint64_t)(int64_t)mktime(&tmp));
}
static void u_strftime_(CPU *c)
{
    int32_t *p = (int32_t *)AP(3);
    struct tm tmp = {0};
    if (p) {
        tmp.tm_sec=p[0]; tmp.tm_min=p[1]; tmp.tm_hour=p[2]; tmp.tm_mday=p[3];
        tmp.tm_mon=p[4]; tmp.tm_year=p[5]; tmp.tm_wday=p[6]; tmp.tm_yday=p[7]; tmp.tm_isdst=p[8];
    }
    RET(strftime(AP(0), (size_t)A(1), AS(2), &tmp));
}
static long g_tz_off = 0;
static int g_daylight = 0;
static char *g_tznames[2] = { "UTC", "UTC" };
static void u_timezone_(CPU *c) { RET((uint64_t)(uintptr_t)&g_tz_off); }
static void u_daylight_(CPU *c) { RET((uint64_t)(uintptr_t)&g_daylight); }
static void u_tzname_(CPU *c) { RET((uint64_t)(uintptr_t)g_tznames); }

/* ---- UCRT stdio & filesystem ---- */
static void u_fopen_(CPU *c)
{
    const char *fn = AS(0), *mode = AS(1);
    if (!fn || !mode) RET(0);
    char p[1024]; w64_host_path(fn, p, sizeof p);
    char hm[16]; int j = 0;
    for (int i = 0; mode[i] && j < 14; i++) if (mode[i] != 't' && mode[i] != 'S' && mode[i] != 'R') hm[j++] = mode[i];
    hm[j] = 0;
    RET((uint64_t)(uintptr_t)fopen(p, hm[0] ? hm : "rb"));
}
static void u_wfopen_(CPU *c)
{
    if (!A(0) || !A(1)) RET(0);
    char *fn = w16_to_utf8(AW(0), -1), *mode = w16_to_utf8(AW(1), -1);
    char p[1024]; w64_host_path(fn, p, sizeof p);
    char hm[16]; int j = 0;
    for (int i = 0; mode[i] && j < 14; i++) if (mode[i] != 't' && mode[i] != 'S' && mode[i] != 'R') hm[j++] = mode[i];
    hm[j] = 0;
    FILE *f = fopen(p, hm[0] ? hm : "rb");
    free(fn); free(mode);
    RET((uint64_t)(uintptr_t)f);
}
static void u_fseek_(CPU *c) { FILE *f = w64_ucrt_fp(A(0)); RET((uint32_t)(f ? fseeko(f, (off_t)(int32_t)AI(1), AI(2)) : -1)); }
static void u_feof_(CPU *c) { FILE *f = w64_ucrt_fp(A(0)); RET((uint32_t)(f ? feof(f) : 1)); }
static void u_ferror_(CPU *c) { FILE *f = w64_ucrt_fp(A(0)); RET((uint32_t)(f ? ferror(f) : 1)); }
extern FILE *w64_trace_fp; void w64_trace_op(const char *, long, long, long);
static void u_fgetc_(CPU *c) { FILE *f = w64_ucrt_fp(A(0)); int r = f ? fgetc(f) : -1; if (f && f == w64_trace_fp) w64_trace_op("fgetc", 0, 0, r); RET((uint32_t)r); }
static void u_ungetc_(CPU *c) { FILE *f = w64_ucrt_fp(A(1)); RET((uint32_t)(f ? ungetc(AI(0), f) : -1)); }
static void u_puts_(CPU *c) { RET((uint32_t)(A(0) ? puts(AS(0)) : -1)); }
static void u_setvbuf_(CPU *c) { FILE *f = w64_ucrt_fp(A(0)); RET((uint32_t)(f ? setvbuf(f, AP(1), AI(2), (size_t)A(3)) : -1)); }
static void u_fileno_(CPU *c) { FILE *f = w64_ucrt_fp(A(0)); RET((uint32_t)(f ? fileno(f) : -1)); }
static void u_isatty_(CPU *c) { RET((uint32_t)isatty(AI(0))); }
static void u_open_(CPU *c)
{
    if (!A(0)) RET((uint32_t)-1);
    char p[1024]; w64_host_path(AS(0), p, sizeof p);
    int wfl = AI(1), fl = (wfl & 3);
    if (wfl & 0x100) fl |= O_CREAT;
    if (wfl & 0x200) fl |= O_TRUNC;
    if (wfl & 0x008) fl |= O_APPEND;
    RET((uint32_t)open(p, fl, 0666));
}
static void u_close_(CPU *c) { RET((uint32_t)close(AI(0))); }
static void u_read_(CPU *c) { RET((uint32_t)read(AI(0), AP(1), AU(2))); }
static void u_write_(CPU *c) { RET((uint32_t)write(AI(0), AP(1), AU(2))); }
static void u_lseeki64_(CPU *c) { RET((uint64_t)lseek(AI(0), (off_t)(int64_t)A(1), AI(2))); }
static void u_access_(CPU *c)
{
    if (!A(0)) RET((uint32_t)-1);
    char p[1024]; w64_host_path(AS(0), p, sizeof p);
    RET((uint32_t)access(p, AI(1) & 6));
}
static void u_waccess_(CPU *c)
{
    if (!A(0)) RET((uint32_t)-1);
    char *u = w16_to_utf8(AW(0), -1);
    char p[1024]; w64_host_path(u, p, sizeof p); free(u);
    RET((uint32_t)access(p, AI(1) & 6));
}
static void u_unlink_(CPU *c)
{
    if (!A(0)) RET((uint32_t)-1);
    char p[1024]; w64_host_path(AS(0), p, sizeof p);
    RET((uint32_t)unlink(p));
}
static void u_rename_(CPU *c)
{
    char p1[1024], p2[1024];
    w64_host_path(AS(0), p1, sizeof p1); w64_host_path(AS(1), p2, sizeof p2);
    RET((uint32_t)rename(p1, p2));
}
static void fill_stat64(uint8_t *b, const struct stat *st)
{
    memset(b, 0, 56);
    uint16_t mode = S_ISDIR(st->st_mode) ? 0040777 : 0100666;
    memcpy(b + 6, &mode, 2);
    uint16_t nl = 1; memcpy(b + 8, &nl, 2);
    int64_t sz = (int64_t)st->st_size; memcpy(b + 24, &sz, 8);
    int64_t at = (int64_t)st->st_atime, mt = (int64_t)st->st_mtime, ct = (int64_t)st->st_ctime;
    memcpy(b + 32, &at, 8); memcpy(b + 40, &mt, 8); memcpy(b + 48, &ct, 8);
}
static void u_stat64_(CPU *c)
{
    char p[1024]; w64_host_path(AS(0), p, sizeof p);
    struct stat st;
    if (stat(p, &st)) RET((uint32_t)-1);
    if (A(1)) fill_stat64(AP(1), &st);
    RET(0);
}
static void u_fstat64_(CPU *c)
{
    struct stat st;
    if (fstat(AI(0), &st)) RET((uint32_t)-1);
    if (A(1)) fill_stat64(AP(1), &st);
    RET(0);
}
static void u_getcwd_(CPU *c)
{
    static const char *cwd = "C:\\Game";
    char *buf = (char *)AP(0);
    int maxlen = AI(1);
    size_t len = strlen(cwd) + 1;
    if (!buf) {
        size_t alloc = (maxlen > 0 && (size_t)maxlen > len) ? (size_t)maxlen : len;
        buf = malloc(alloc);
        if (!buf) RET(0);
        memcpy(buf, cwd, len);
        RET((uint64_t)(uintptr_t)buf);
    }
    if (maxlen <= 0 || (size_t)maxlen < len) RET(0);
    memcpy(buf, cwd, len);
    RET((uint64_t)(uintptr_t)buf);
}
static void u_wgetcwd_(CPU *c)
{
    static const char *cwd = "C:\\Game";
    uint16_t *buf = (uint16_t *)AP(0);
    int maxlen = AI(1);
    int need = utf8_to_w16(cwd, NULL, 0);
    if (!buf) {
        int alloc = maxlen > need ? maxlen : need;
        buf = malloc((size_t)alloc * 2);
        if (!buf) RET(0);
        utf8_to_w16(cwd, buf, alloc);
        RET((uint64_t)(uintptr_t)buf);
    }
    if (maxlen < need) RET(0);
    utf8_to_w16(cwd, buf, maxlen);
    RET((uint64_t)(uintptr_t)buf);
}

/* ---- KERNEL32 UE5 additions ---- */
static void k32_GetLargePageMinimum_(CPU *c) { RET(0); }
static void k32_QueryUnbiasedInterruptTime_(CPU *c)
{
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    uint64_t t100ns = (uint64_t)ts.tv_sec * 10000000ull + (uint64_t)ts.tv_nsec / 100ull;
    if (A(0)) wr64(A(0), t100ns);
    RET(1);
}
static void k32_GetNumaNodeProcessorMaskEx_(CPU *c)
{
    /* GROUP_AFFINITY: Mask(0..7), Group(8..9), Reserved(10..15) */
    if (A(1)) { memset(AP(1), 0, 16); wr64(A(1), 0xFFull); }
    RET(1);
}
static void k32_GetNumaNodeProcessorMask_(CPU *c)
{
    if (A(1)) wr64(A(1), 0xFFull);
    RET(1);
}
static void k32_GetNumaProcessorNode_(CPU *c) { if (A(1)) wr8(A(1), 0); RET(1); }
static void k32_GetNumaProcessorNodeEx_(CPU *c) { if (A(1)) wr16(A(1), 0); RET(1); }
static void k32_GetThreadIdealProcessorEx_(CPU *c) { if (A(1)) memset(AP(1), 0, 4); RET(1); }
static void k32_SetThreadGroupAffinity_(CPU *c)
{
    if (A(2)) { memset(AP(2), 0, 16); wr64(A(2), 0xFFull); }
    RET(1);
}
static void k32_CreateMemoryResourceNotification_(CPU *c) { RET(0x55AA0001ull); }
static void k32_QueryMemoryResourceNotification_(CPU *c) { if (A(1)) wr32(A(1), 0); RET(1); }
static void k32_IsProcessInJob_(CPU *c) { if (A(2)) wr32(A(2), 0); RET(1); }
static void k32_QueryInformationJobObject_(CPU *c) { RET(0); }
static void k32_GetProcessTimes_(CPU *c)
{
    if (A(1)) wr64(A(1), 0); if (A(2)) wr64(A(2), 0);
    if (A(3)) wr64(A(3), 1000); if (A(4)) wr64(A(4), 1000);
    RET(1);
}
static void k32_GetProcessHandleCount_(CPU *c) { if (A(1)) wr32(A(1), 64); RET(1); }
static void k32_QueryFullProcessImageNameW_(CPU *c)
{
    static const char *p = "C:\\Game\\ROTTR.exe";
    uint32_t cap = A(3) ? rd32(A(3)) : 0;
    int need = utf8_to_w16(p, NULL, 0);
    if (A(2) && cap >= (uint32_t)need) {
        utf8_to_w16(p, (uint16_t *)AP(2), (int)cap);
        wr32(A(3), (uint32_t)(need - 1));
        RET(1);
    }
    RET(0);
}
static void k32_CompareFileTime_(CPU *c)
{
    uint64_t a = A(0) ? rd64(A(0)) : 0, b = A(1) ? rd64(A(1)) : 0;
    RET(a < b ? (uint32_t)-1 : (a > b ? 1u : 0u));
}
static void k32_GetUserPreferredUILanguages_(CPU *c)
{
    /* Double-null terminated "en-US\0\0" */
    static const uint16_t lang[] = { 'e','n','-','U','S',0,0 };
    if (A(1)) wr32(A(1), 1);
    uint32_t cap = A(3) ? rd32(A(3)) : 0;
    if (A(3)) wr32(A(3), 7);
    if (A(2) && cap >= 7) memcpy(AP(2), lang, sizeof lang);
    RET(1);
}
static void k32_LCIDToLocaleName_(CPU *c)
{
    static const uint16_t en[] = { 'e','n','-','U','S',0 };
    if (A(1) && AU(2) >= 6) memcpy(AP(1), en, sizeof en);
    RET(6);
}
static void k32_LocaleNameToLCID_(CPU *c) { RET(0x0409); }
static void k32_ResolveLocaleName_(CPU *c)
{
    static const uint16_t en[] = { 'e','n','-','U','S',0 };
    if (A(1) && AU(2) >= 6) memcpy(AP(1), en, sizeof en);
    RET(6);
}
static void k32_GetUserGeoID_(CPU *c) { RET(244 /* US */); }
static void k32_GetGeoInfoW_(CPU *c)
{
    static const uint16_t us[] = { 'U','S',0 };
    if (A(2) && AI(3) >= 3) memcpy(AP(2), us, sizeof us);
    RET(3);
}
static pthread_mutex_t g_ini_mu = PTHREAD_MUTEX_INITIALIZER;

static void ini_mkdirs_for(const char *path)
{
    char t[1400];
    snprintf(t, sizeof t, "%s", path);
    for (char *p = t + 1; *p; p++)
        if (*p == '/') { *p = 0; mkdir(t, 0777); *p = '/'; }
}

static void ini_resolve_path(const char *win_file, char *out, size_t cap, int for_write)
{
    char tmp[1400];
    w64_host_path(win_file, tmp, sizeof tmp);
    if (for_write && w64_userdir[0] && w64_gamedir[0]) {
        size_t gl = strlen(w64_gamedir);
        if (!strncmp(tmp, w64_gamedir, gl) && (tmp[gl] == '/' || tmp[gl] == 0)) {
            snprintf(out, cap, "%s/game_overlay%s", w64_userdir, tmp + gl);
            ini_mkdirs_for(out);
            return;
        }
    }
    snprintf(out, cap, "%s", tmp);
}

static char *ini_load_utf8(const char *path, size_t *out_len)
{
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    if (sz < 0 || sz > (4 << 20)) { fclose(f); return NULL; }
    fseek(f, 0, SEEK_SET);
    uint8_t *raw = (uint8_t *)malloc((size_t)sz + 2);
    if (!raw) { fclose(f); return NULL; }
    size_t n = fread(raw, 1, (size_t)sz, f);
    fclose(f);
    raw[n] = 0; raw[n + 1] = 0;
    if (n >= 2 && raw[0] == 0xFF && raw[1] == 0xFE) {
        size_t wlen = (n - 2) / 2;
        char *u8 = w16_to_utf8((const uint16_t *)(raw + 2), (int)wlen);
        free(raw);
        if (out_len) *out_len = u8 ? strlen(u8) : 0;
        return u8;
    }
    if (n >= 3 && raw[0] == 0xEF && raw[1] == 0xBB && raw[2] == 0xBF) {
        memmove(raw, raw + 3, n - 3);
        n -= 3;
        raw[n] = 0;
    }
    if (out_len) *out_len = n;
    return (char *)raw;
}

static char *ini_trim(char *s)
{
    while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') s++;
    size_t n = strlen(s);
    while (n > 0 && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\r' || s[n - 1] == '\n')) s[--n] = 0;
    return s;
}

static int ini_lookup(const char *path, const char *sec, const char *key, char *val, size_t vcap)
{
    size_t len = 0;
    char *buf = ini_load_utf8(path, &len);
    if (!buf) return 0;
    int in_sec = 0, found = 0;
    char *p = buf;
    while (*p) {
        char *nl = strchr(p, '\n');
        if (nl) *nl = 0;
        char *line = ini_trim(p);
        if (line[0] == '[') {
            char *rb = strchr(line + 1, ']');
            if (rb) {
                *rb = 0;
                char *sname = ini_trim(line + 1);
                in_sec = (strcasecmp(sname, sec) == 0);
            }
        } else if (in_sec && line[0] != 0 && line[0] != ';' && line[0] != '#') {
            char *eq = strchr(line, '=');
            if (eq) {
                *eq = 0;
                char *k = ini_trim(line);
                if (strcasecmp(k, key) == 0) {
                    char *v = ini_trim(eq + 1);
                    size_t vn = strlen(v);
                    if (vn >= 2 && ((v[0] == '"' && v[vn - 1] == '"') || (v[0] == '\'' && v[vn - 1] == '\''))) {
                        v[vn - 1] = 0;
                        v++;
                    }
                    snprintf(val, vcap, "%s", v);
                    found = 1;
                    break;
                }
            }
        }
        if (!nl) break;
        p = nl + 1;
    }
    free(buf);
    return found;
}

static uint32_t ini_enum_to_w16(const char *path, const char *sec, uint16_t *out, uint32_t cap)
{
    if (cap < 2) { if (cap == 1) out[0] = 0; return 0; }
    size_t len = 0;
    char *buf = ini_load_utf8(path, &len);
    if (!buf) { out[0] = 0; out[1] = 0; return 0; }
    uint32_t pos = 0;
    int in_sec = 0;
    char *p = buf;
    while (*p && pos + 2 < cap) {
        char *nl = strchr(p, '\n');
        if (nl) *nl = 0;
        char *line = ini_trim(p);
        if (line[0] == '[') {
            char *rb = strchr(line + 1, ']');
            if (rb) {
                *rb = 0;
                char *sname = ini_trim(line + 1);
                if (!sec) {
                    size_t w = utf8_to_w16(sname, out + pos, (size_t)(cap - pos - 1));
                    pos += (uint32_t)w;
                    if (pos + 1 < cap) out[pos++] = 0;
                } else {
                    in_sec = (strcasecmp(sname, sec) == 0);
                }
            }
        } else if (sec && in_sec && line[0] != 0 && line[0] != ';' && line[0] != '#') {
            char *eq = strchr(line, '=');
            if (eq) {
                *eq = 0;
                char *k = ini_trim(line);
                if (*k) {
                    size_t w = utf8_to_w16(k, out + pos, (size_t)(cap - pos - 1));
                    pos += (uint32_t)w;
                    if (pos + 1 < cap) out[pos++] = 0;
                }
            }
        }
        if (!nl) break;
        p = nl + 1;
    }
    free(buf);
    if (pos == 0) { out[0] = 0; out[1] = 0; return 0; }
    if (pos >= cap - 1) pos = cap - 2;
    out[pos] = 0;
    out[pos + 1] = 0;
    return pos;
}

static void k32_GetPrivateProfileStringW_(CPU *c)
{
    /* DWORD GetPrivateProfileStringW(lpAppName, lpKeyName, lpDefault, lpReturnedString, nSize, lpFileName) */
    const uint16_t *wapp = AW(0), *wkey = AW(1), *wdef = AW(2), *wfile = AW(5);
    uint16_t *out = (uint16_t *)AP(3);
    uint32_t cap = AU(4);
    if (!out || !cap) RET(0);
    if (wfile && *wfile) {
        char *f8 = w16_to_utf8(wfile, -1);
        char path[1400];
        ini_resolve_path(f8, path, sizeof path, 0);
        char *sec8 = wapp ? w16_to_utf8(wapp, -1) : NULL;
        char *key8 = wkey ? w16_to_utf8(wkey, -1) : NULL;
        if (!sec8 || !key8) {
            pthread_mutex_lock(&g_ini_mu);
            uint32_t n = ini_enum_to_w16(path, sec8, out, cap);
            pthread_mutex_unlock(&g_ini_mu);
            free(sec8); free(key8); free(f8);
            RET(n);
        }
        char val[1024];
        pthread_mutex_lock(&g_ini_mu);
        int ok = ini_lookup(path, sec8, key8, val, sizeof val);
        pthread_mutex_unlock(&g_ini_mu);
        if (getenv("W64_INI_LOG")) {
            char *def8 = wdef ? w16_to_utf8(wdef, -1) : NULL;
            w64_log("[ini] Get [%s] %s = %s (file=%s, def=%s)", sec8, key8, ok ? val : "(default)", f8, def8 ? def8 : "");
            free(def8);
        }
        free(sec8); free(key8); free(f8);
        if (ok) {
            size_t n = utf8_to_w16(val, out, (size_t)cap);
            RET((uint32_t)n);
        }
    }
    if (!wdef) { out[0] = 0; RET(0); }
    uint32_t i = 0;
    for (; i + 1 < cap && wdef[i]; i++) out[i] = wdef[i];
    /* Win32 strips trailing spaces from lpDefault when returning default */
    while (i > 0 && out[i - 1] == ' ') i--;
    out[i] = 0;
    RET(i);
}

static void k32_GetPrivateProfileIntW_(CPU *c)
{
    /* UINT GetPrivateProfileIntW(lpAppName, lpKeyName, nDefault, lpFileName) */
    const uint16_t *wapp = AW(0), *wkey = AW(1), *wfile = AW(3);
    int32_t def = AI(2);
    if (!wapp || !wkey || !wfile || !*wfile) RET((uint32_t)def);
    char *f8 = w16_to_utf8(wfile, -1);
    char *sec8 = w16_to_utf8(wapp, -1);
    char *key8 = w16_to_utf8(wkey, -1);
    char path[1400], val[256];
    ini_resolve_path(f8, path, sizeof path, 0);
    pthread_mutex_lock(&g_ini_mu);
    int ok = ini_lookup(path, sec8, key8, val, sizeof val);
    pthread_mutex_unlock(&g_ini_mu);
    free(f8); free(sec8); free(key8);
    if (!ok || !val[0]) RET((uint32_t)def);
    char *end = NULL;
    long v = strtol(val, &end, 0);
    RET((uint32_t)(end != val ? (int32_t)v : def));
}

static void k32_WritePrivateProfileStringW_(CPU *c)
{
    /* BOOL WritePrivateProfileStringW(lpAppName, lpKeyName, lpString, lpFileName) */
    const uint16_t *wapp = AW(0), *wkey = AW(1), *wval = AW(2), *wfile = AW(3);
    if (!wfile || !*wfile) RET(0);
    if (!wapp && !wkey && !wval) RET(1); /* flush */
    char *f8 = w16_to_utf8(wfile, -1);
    char *sec8 = wapp ? w16_to_utf8(wapp, -1) : NULL;
    char *key8 = wkey ? w16_to_utf8(wkey, -1) : NULL;
    char *val8 = wval ? w16_to_utf8(wval, -1) : NULL;
    if (!sec8) { free(f8); free(key8); free(val8); RET(0); }

    char rpath[1400], wpath[1400];
    ini_resolve_path(f8, rpath, sizeof rpath, 0);
    ini_resolve_path(f8, wpath, sizeof wpath, 1);

    /* Never let in-game preset changes switch rottr_config.ini to DirectX12 (DXVK D3D11 backend only). */
    if (key8 && val8 &&
        (strcasecmp(key8, "TargetPlatform") == 0 || strcasecmp(key8, "PCDXver") == 0 || strcasecmp(key8, "Capability") == 0) &&
        strncasecmp(val8, "DirectX12", 9) == 0) {
        free(val8);
        val8 = strdup("DirectX11");
    }

    if (getenv("W64_INI_LOG")) {
        w64_log("[ini] Write [%s] %s = %s (file=%s -> %s)", sec8, key8 ? key8 : "(del-sec)", val8 ? val8 : "(del-key)", f8, wpath);
    }

    pthread_mutex_lock(&g_ini_mu);
    size_t len = 0;
    char *buf = ini_load_utf8(rpath, &len);
    size_t out_cap = (buf ? len : 0) + (sec8 ? strlen(sec8) : 0) + (key8 ? strlen(key8) : 0) + (val8 ? strlen(val8) : 0) + 256;
    char *out = (char *)malloc(out_cap);
    size_t opos = 0;
    if (!out) { free(buf); pthread_mutex_unlock(&g_ini_mu); free(f8); free(sec8); free(key8); free(val8); RET(0); }

    int in_sec = 0, sec_seen = 0, key_written = 0;
    if (buf) {
        char *p = buf;
        while (*p) {
            char *nl = strchr(p, '\n');
            size_t raw_len = nl ? (size_t)(nl - p) : strlen(p);
            char *line_copy = (char *)malloc(raw_len + 1);
            memcpy(line_copy, p, raw_len);
            line_copy[raw_len] = 0;
            if (raw_len > 0 && line_copy[raw_len - 1] == '\r') line_copy[raw_len - 1] = 0;
            char tbuf[1024];
            snprintf(tbuf, sizeof tbuf, "%s", line_copy);
            char *t = ini_trim(tbuf);

            int skip = 0;
            if (t[0] == '[') {
                char *rb = strchr(t + 1, ']');
                if (rb) {
                    *rb = 0;
                    char *sn = ini_trim(t + 1);
                    if (in_sec && key8 && val8 && !key_written) {
                        opos += (size_t)snprintf(out + opos, out_cap - opos, "%s=%s\r\n", key8, val8);
                        key_written = 1;
                    }
                    in_sec = (strcasecmp(sn, sec8) == 0);
                    if (in_sec) {
                        sec_seen = 1;
                        if (!key8) skip = 1; /* deleting entire section */
                    }
                }
            } else if (in_sec) {
                if (!key8) {
                    skip = 1;
                } else if (t[0] != 0 && t[0] != ';' && t[0] != '#') {
                    char *eq = strchr(t, '=');
                    if (eq) {
                        *eq = 0;
                        char *k = ini_trim(t);
                        if (strcasecmp(k, key8) == 0) {
                            skip = 1;
                            if (val8 && !key_written) {
                                opos += (size_t)snprintf(out + opos, out_cap - opos, "%s=%s\r\n", key8, val8);
                                key_written = 1;
                            }
                        }
                    }
                }
            }
            if (!skip) {
                if (opos + raw_len + 4 > out_cap) {
                    out_cap = (out_cap + raw_len + 256) * 2;
                    out = (char *)realloc(out, out_cap);
                }
                opos += (size_t)snprintf(out + opos, out_cap - opos, "%s\r\n", line_copy);
            }
            free(line_copy);
            if (!nl) break;
            p = nl + 1;
        }
        free(buf);
    }
    if (key8 && val8 && !key_written) {
        size_t need = strlen(sec8) + strlen(key8) + strlen(val8) + 16;
        if (opos + need > out_cap) { out_cap = opos + need + 128; out = (char *)realloc(out, out_cap); }
        if (!sec_seen) opos += (size_t)snprintf(out + opos, out_cap - opos, "[%s]\r\n", sec8);
        opos += (size_t)snprintf(out + opos, out_cap - opos, "%s=%s\r\n", key8, val8);
    }
    FILE *wf = fopen(wpath, "wb");
    int ok = 0;
    if (wf) {
        ok = (fwrite(out, 1, opos, wf) == opos);
        fclose(wf);
    }
    free(out);
    pthread_mutex_unlock(&g_ini_mu);
    free(f8); free(sec8); free(key8); free(val8);
    RET(ok ? 1 : 0);
}
static void k32_MoveFileExA_(CPU *c)
{
    char p1[1024], p2[1024];
    w64_host_path(AS(0), p1, sizeof p1); w64_host_path(AS(1), p2, sizeof p2);
    RET(rename(p1, p2) == 0 ? 1 : 0);
}
static void k32_GetTempFileNameA_(CPU *c)
{
    static uint32_t seq = 1;
    if (A(3)) snprintf(AP(3), 260, "%s\\%s%04x.tmp", A(0) ? AS(0) : "C:\\Temp", A(1) ? AS(1) : "tmp", seq++);
    RET(seq);
}

/* ---- USER32 / SHLWAPI / ole32 / UxTheme / Steam ---- */
static void u32_GetWindowTextW_(CPU *c)
{
    static const uint16_t t[] = { 'T','h','e',' ','C','a','b','i','n',' ','F','a','c','t','o','r','y',0 };
    int cap = AI(2);
    if (A(1) && cap > 0) {
        int n = 17; if (n >= cap) n = cap - 1;
        memcpy(AP(1), t, (size_t)n * 2); ((uint16_t *)AP(1))[n] = 0;
        RET((uint32_t)n);
    }
    RET(0);
}
static void u32_GetWindowTextLengthW_(CPU *c) { RET(17); }
static void u32_GetWindowInfo_(CPU *c)
{
    if (A(1)) {
        memset(AP(1), 0, 60);
        wr32(A(1) + 0, 60);
        wr32(A(1) + 12, 1280); wr32(A(1) + 16, 720);
        wr32(A(1) + 28, 1280); wr32(A(1) + 32, 720);
        wr32(A(1) + 36, 0x10CF0000u);
    }
    RET(1);
}
static void u32_GetKeyboardLayoutList_(CPU *c)
{
    if (A(1) && AI(0) >= 1) wr64(A(1), 0x04090409ull);
    RET(1);
}
static void u32_WindowFromPoint_(CPU *c) { RET(0x00010001ull); }
static void shlwapi_PathFileExistsW_(CPU *c)
{
    if (!A(0)) RET(0);
    char *u = w16_to_utf8(AW(0), -1);
    char p[1024]; w64_host_path(u, p, sizeof p); free(u);
    struct stat st;
    RET(stat(p, &st) == 0 ? 1 : 0);
}
static void dbghelp_ImageNtHeader_(CPU *c)
{
    uint64_t b = A(0);
    if (!b || rd16(b) != 0x5A4Du) RET(0);
    uint32_t off = rd32(b + 0x3c);
    if (off > 0x10000 || rd32(b + off) != 0x00004550u) RET(0);
    RET(b + off);
}
static void gdi_CreateRectRgn_(CPU *c)
{
    int32_t *r = malloc(16);
    if (!r) RET(0);
    r[0] = AI(0); r[1] = AI(1); r[2] = AI(2); r[3] = AI(3);
    RET((uint64_t)(uintptr_t)r);
}
static void gdi_PtInRegion_(CPU *c)
{
    int32_t *r = (int32_t *)AP(0);
    int32_t x = AI(1), y = AI(2);
    if (!r) RET(0);
    RET(x >= r[0] && x < r[2] && y >= r[1] && y < r[3] ? 1 : 0);
}

static const w64_export_t ue5_compat_exports[] = {
    /* VCRUNTIME140 / VCRUNTIME140_1 */
    { "VCRUNTIME140.dll", "strstr", vc_strstr_ },
    { "VCRUNTIME140.dll", "strchr", vc_strchr_ },
    { "VCRUNTIME140.dll", "strrchr", vc_strrchr_ },
    { "VCRUNTIME140.dll", "memchr", vc_memchr_ },
    { "VCRUNTIME140.dll", "__std_exception_copy", vc_std_exception_copy_ },
    { "VCRUNTIME140.dll", "__std_exception_destroy", vc_std_exception_destroy_ },
    { "VCRUNTIME140.dll", "__std_type_info_compare", vc_type_info_compare_ },
    { "VCRUNTIME140.dll", "__std_type_info_name", vc_type_info_name_ },
    { "VCRUNTIME140.dll", "__current_exception", vc_current_exception_ },
    { "VCRUNTIME140.dll", "__current_exception_context", vc_current_exception_ctx_ },
    { "VCRUNTIME140.dll", "__RTDynamicCast", rt_dynamic_cast_ },
    { "VCRUNTIME140.dll", "__RTtypeid", rt_typeid_ },
    { "VCRUNTIME140.dll", "__RTCastToVoid", rt_cast_to_void_ },
    { "VCRUNTIME140_1.dll", "__CxxFrameHandler4", vc_CxxFrameHandler4_ },
    /* MSVCP140 */
    { "MSVCP140.dll", "_Mtx_init_in_situ", mtx_init_in_situ_ },
    { "MSVCP140.dll", "_Mtx_destroy_in_situ", mtx_destroy_in_situ_ },
    { "MSVCP140.dll", "_Mtx_lock", mtx_lock_ },
    { "MSVCP140.dll", "_Mtx_unlock", mtx_unlock_ },
    { "MSVCP140.dll", "_Cnd_init_in_situ", cnd_init_in_situ_ },
    { "MSVCP140.dll", "_Cnd_destroy_in_situ", cnd_destroy_in_situ_ },
    { "MSVCP140.dll", "_Cnd_wait", cnd_wait_ },
    { "MSVCP140.dll", "_Cnd_broadcast", cnd_broadcast_ },
    { "MSVCP140.dll", "_Cnd_do_broadcast_at_thread_exit", u_retv_ },
    { "MSVCP140.dll", "_Thrd_yield", thrd_yield_ },
    { "MSVCP140.dll", "_Thrd_id", thrd_id_ },
    { "MSVCP140.dll", "_Thrd_join", u_ret0_ },
    { "MSVCP140.dll", "_Lock_shared_ptr_spin_lock", lock_sptr_ },
    { "MSVCP140.dll", "_Unlock_shared_ptr_spin_lock", unlock_sptr_ },
    { "MSVCP140.dll", "??0_Lockit@std@@QEAA@H@Z", lockit_ctor_ },
    { "MSVCP140.dll", "??1_Lockit@std@@QEAA@XZ", lockit_dtor_ },
    { "MSVCP140.dll", "?_Xout_of_range@std@@YAXPEBD@Z", xout_of_range_ },
    { "MSVCP140.dll", "?_Xlength_error@std@@YAXPEBD@Z", xlength_error_ },
    { "MSVCP140.dll", "?_Xbad_function_call@std@@YAXXZ", xbad_func_ },
    { "MSVCP140.dll", "?_Throw_Cpp_error@std@@YAXH@Z", throw_cpp_err_ },
    { "MSVCP140.dll", "?_Throw_C_error@std@@YAXH@Z", throw_c_err_ },
    { "MSVCP140.dll", "?_Syserror_map@std@@YAPEBDH@Z", syserror_map_ },
    { "MSVCP140.dll", "?setprecision@std@@YA?AU?$_Smanip@_J@1@_J@Z", msvcp_setprecision_ },
    { "MSVCP140.dll", "??0?$basic_ios@DU?$char_traits@D@std@@@std@@IEAA@XZ", ios_ctor_ },
    { "MSVCP140.dll", "??1?$basic_ios@DU?$char_traits@D@std@@@std@@UEAA@XZ", u_retv_ },
    { "MSVCP140.dll", "?widen@?$basic_ios@DU?$char_traits@D@std@@@std@@QEBADD@Z", msvcp_widen_ },
    { "MSVCP140.dll", "?setstate@?$basic_ios@DU?$char_traits@D@std@@@std@@QEAAXH_N@Z", u_retv_ },
    { "MSVCP140.dll", "?clear@?$basic_ios@DU?$char_traits@D@std@@@std@@QEAAXH_N@Z", u_retv_ },
    { "MSVCP140.dll", "??7ios_base@std@@QEBA_NXZ", u_ret0_ },
    { "MSVCP140.dll", "?getloc@ios_base@std@@QEBA?AVlocale@2@XZ", msvcp_ret_sret_loc_ },
    { "MSVCP140.dll", "??0?$basic_ostream@DU?$char_traits@D@std@@@std@@QEAA@PEAV?$basic_streambuf@DU?$char_traits@D@std@@@1@_N@Z", ostream_ctor_ },
    { "MSVCP140.dll", "??1?$basic_ostream@DU?$char_traits@D@std@@@std@@UEAA@XZ", u_retv_ },
    { "MSVCP140.dll", "??_D?$basic_ostream@DU?$char_traits@D@std@@@std@@QEAAXXZ", u_retv_ },
    { "MSVCP140.dll", "?_Osfx@?$basic_ostream@DU?$char_traits@D@std@@@std@@QEAAXXZ", u_retv_ },
    { "MSVCP140.dll", "?flush@?$basic_ostream@DU?$char_traits@D@std@@@std@@QEAAAEAV12@XZ", msvcp_ret_this_ },
    { "MSVCP140.dll", "?put@?$basic_ostream@DU?$char_traits@D@std@@@std@@QEAAAEAV12@D@Z", ostream_put_ },
    { "MSVCP140.dll", "?write@?$basic_ostream@DU?$char_traits@D@std@@@std@@QEAAAEAV12@PEBD_J@Z", ostream_write_ },
    { "MSVCP140.dll", "?seekp@?$basic_ostream@DU?$char_traits@D@std@@@std@@QEAAAEAV12@V?$fpos@U_Mbstatet@@@2@@Z", msvcp_ret_this_ },
    { "MSVCP140.dll", "?tellp@?$basic_ostream@DU?$char_traits@D@std@@@std@@QEAA?AV?$fpos@U_Mbstatet@@@2@XZ", msvcp_ret_sret_fpos_ },
    { "MSVCP140.dll", "??6?$basic_ostream@DU?$char_traits@D@std@@@std@@QEAAAEAV01@F@Z", ostream_ins_i16_ },
    { "MSVCP140.dll", "??6?$basic_ostream@DU?$char_traits@D@std@@@std@@QEAAAEAV01@G@Z", ostream_ins_u16_ },
    { "MSVCP140.dll", "??6?$basic_ostream@DU?$char_traits@D@std@@@std@@QEAAAEAV01@H@Z", ostream_ins_i32_ },
    { "MSVCP140.dll", "??6?$basic_ostream@DU?$char_traits@D@std@@@std@@QEAAAEAV01@I@Z", ostream_ins_u32_ },
    { "MSVCP140.dll", "??6?$basic_ostream@DU?$char_traits@D@std@@@std@@QEAAAEAV01@K@Z", ostream_ins_u32_ },
    { "MSVCP140.dll", "??6?$basic_ostream@DU?$char_traits@D@std@@@std@@QEAAAEAV01@_J@Z", ostream_ins_i64_ },
    { "MSVCP140.dll", "??6?$basic_ostream@DU?$char_traits@D@std@@@std@@QEAAAEAV01@_K@Z", ostream_ins_u64_ },
    { "MSVCP140.dll", "??6?$basic_ostream@DU?$char_traits@D@std@@@std@@QEAAAEAV01@M@Z", ostream_ins_f32_ },
    { "MSVCP140.dll", "??6?$basic_ostream@DU?$char_traits@D@std@@@std@@QEAAAEAV01@N@Z", ostream_ins_f64_ },
    { "MSVCP140.dll", "??6?$basic_ostream@DU?$char_traits@D@std@@@std@@QEAAAEAV01@PEBX@Z", ostream_ins_ptr_ },
    { "MSVCP140.dll", "??6?$basic_ostream@DU?$char_traits@D@std@@@std@@QEAAAEAV01@P6AAEAV01@AEAV01@@Z@Z", ostream_ins_osfn_ },
    { "MSVCP140.dll", "??6?$basic_ostream@DU?$char_traits@D@std@@@std@@QEAAAEAV01@P6AAEAVios_base@1@AEAV21@@Z@Z", ostream_ins_iosfn_ },
    { "MSVCP140.dll", "??0?$basic_istream@DU?$char_traits@D@std@@@std@@QEAA@PEAV?$basic_streambuf@DU?$char_traits@D@std@@@1@_N@Z", istream_ctor_ },
    { "MSVCP140.dll", "??1?$basic_istream@DU?$char_traits@D@std@@@std@@UEAA@XZ", u_retv_ },
    { "MSVCP140.dll", "??_D?$basic_istream@DU?$char_traits@D@std@@@std@@QEAAXXZ", u_retv_ },
    { "MSVCP140.dll", "?_Ipfx@?$basic_istream@DU?$char_traits@D@std@@@std@@QEAA_N_N@Z", istream_ipfx_ },
    { "MSVCP140.dll", "?read@?$basic_istream@DU?$char_traits@D@std@@@std@@QEAAAEAV12@PEAD_J@Z", istream_read_ },
    { "MSVCP140.dll", "?tellg@?$basic_istream@DU?$char_traits@D@std@@@std@@QEAA?AV?$fpos@U_Mbstatet@@@2@XZ", istream_tellg_ },
    { "MSVCP140.dll", "?seekg@?$basic_istream@DU?$char_traits@D@std@@@std@@QEAAAEAV12@V?$fpos@U_Mbstatet@@@2@@Z", istream_seekg_pos_ },
    { "MSVCP140.dll", "?peek@?$basic_istream@DU?$char_traits@D@std@@@std@@QEAAHXZ", istream_peek_ },
    { "MSVCP140.dll", "?get@?$basic_istream@DU?$char_traits@D@std@@@std@@QEAAHXZ", istream_get1_ },
    { "MSVCP140.dll", "?gcount@?$basic_istream@DU?$char_traits@D@std@@@std@@QEBA_JXZ", istream_gcount_ },
    { "MSVCP140.dll", "??5?$basic_istream@DU?$char_traits@D@std@@@std@@QEAAAEAV01@AEAF@Z", msvcp_ret_this_ },
    { "MSVCP140.dll", "??5?$basic_istream@DU?$char_traits@D@std@@@std@@QEAAAEAV01@AEAG@Z", msvcp_ret_this_ },
    { "MSVCP140.dll", "??5?$basic_istream@DU?$char_traits@D@std@@@std@@QEAAAEAV01@AEAH@Z", msvcp_ret_this_ },
    { "MSVCP140.dll", "??5?$basic_istream@DU?$char_traits@D@std@@@std@@QEAAAEAV01@AEAI@Z", msvcp_ret_this_ },
    { "MSVCP140.dll", "??5?$basic_istream@DU?$char_traits@D@std@@@std@@QEAAAEAV01@AEAM@Z", msvcp_ret_this_ },
    { "MSVCP140.dll", "??0?$basic_iostream@DU?$char_traits@D@std@@@std@@QEAA@PEAV?$basic_streambuf@DU?$char_traits@D@std@@@1@@Z", iostream_ctor_ },
    { "MSVCP140.dll", "??1?$basic_iostream@DU?$char_traits@D@std@@@std@@UEAA@XZ", u_retv_ },
    { "MSVCP140.dll", "??0?$basic_streambuf@DU?$char_traits@D@std@@@std@@IEAA@XZ", sb_ctor_ },
    { "MSVCP140.dll", "??1?$basic_streambuf@DU?$char_traits@D@std@@@std@@UEAA@XZ", u_retv_ },
    { "MSVCP140.dll", "?_Init@?$basic_streambuf@DU?$char_traits@D@std@@@std@@IEAAXXZ", sb_init_ },
    { "MSVCP140.dll", "?_Init@?$basic_streambuf@DU?$char_traits@D@std@@@std@@IEAAXPEAPEAD0PEAH001@Z", sb_init6_ },
    { "MSVCP140.dll", "?eback@?$basic_streambuf@DU?$char_traits@D@std@@@std@@IEBAPEADXZ", sb_eback_ },
    { "MSVCP140.dll", "?gptr@?$basic_streambuf@DU?$char_traits@D@std@@@std@@IEBAPEADXZ", sb_gptr_ },
    { "MSVCP140.dll", "?egptr@?$basic_streambuf@DU?$char_traits@D@std@@@std@@IEBAPEADXZ", sb_egptr_ },
    { "MSVCP140.dll", "?pbase@?$basic_streambuf@DU?$char_traits@D@std@@@std@@IEBAPEADXZ", sb_pbase_ },
    { "MSVCP140.dll", "?pptr@?$basic_streambuf@DU?$char_traits@D@std@@@std@@IEBAPEADXZ", sb_pptr_ },
    { "MSVCP140.dll", "?epptr@?$basic_streambuf@DU?$char_traits@D@std@@@std@@IEBAPEADXZ", sb_epptr_ },
    { "MSVCP140.dll", "?setg@?$basic_streambuf@DU?$char_traits@D@std@@@std@@IEAAXPEAD00@Z", sb_setg_ },
    { "MSVCP140.dll", "?setp@?$basic_streambuf@DU?$char_traits@D@std@@@std@@IEAAXPEAD0@Z", sb_setp2_ },
    { "MSVCP140.dll", "?setp@?$basic_streambuf@DU?$char_traits@D@std@@@std@@IEAAXPEAD00@Z", sb_setp3_ },
    { "MSVCP140.dll", "?_Gninc@?$basic_streambuf@DU?$char_traits@D@std@@@std@@IEAAPEADXZ", sb_gninc_ },
    { "MSVCP140.dll", "?_Pninc@?$basic_streambuf@DU?$char_traits@D@std@@@std@@IEAAPEADXZ", sb_pninc_ },
    { "MSVCP140.dll", "?sputc@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QEAAHD@Z", sb_sputc_ },
    { "MSVCP140.dll", "?sputn@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QEAA_JPEBD_J@Z", sb_sputn_ },
    { "MSVCP140.dll", "?xsputn@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MEAA_JPEBD_J@Z", sb_sputn_ },
    { "MSVCP140.dll", "?xsgetn@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MEAA_JPEAD_J@Z", sb_xsgetn_ },
    { "MSVCP140.dll", "?sgetc@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QEAAHXZ", sb_sgetc_ },
    { "MSVCP140.dll", "?snextc@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QEAAHXZ", sb_snextc_ },
    { "MSVCP140.dll", "?getloc@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QEBA?AVlocale@2@XZ", msvcp_ret_sret_loc_ },
    { "MSVCP140.dll", "?showmanyc@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MEAA_JXZ", u_ret0_ },
    { "MSVCP140.dll", "?imbue@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MEAAXAEBVlocale@2@@Z", u_retv_ },
    { "MSVCP140.dll", "?sync@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MEAAHXZ", u_ret0_ },
    { "MSVCP140.dll", "?setbuf@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MEAAPEAV12@PEAD_J@Z", msvcp_ret_this_ },
    { "MSVCP140.dll", "?uflow@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MEAAHXZ", u_ret_neg1_ },
    { "MSVCP140.dll", "?underflow@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MEAAHXZ", u_ret_neg1_ },
    { "MSVCP140.dll", "?overflow@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MEAAHH@Z", u_ret_neg1_ },
    { "MSVCP140.dll", "?pbackfail@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MEAAHH@Z", u_ret_neg1_ },
    { "MSVCP140.dll", "?seekpos@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MEAA?AV?$fpos@U_Mbstatet@@@2@V32@H@Z", msvcp_ret_sret_fpos_ },
    { "MSVCP140.dll", "?seekoff@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MEAA?AV?$fpos@U_Mbstatet@@@2@_JHH@Z", msvcp_ret_sret_fpos_ },
    { "MSVCP140.dll", "?_Lock@?$basic_streambuf@DU?$char_traits@D@std@@@std@@UEAAXXZ", u_retv_ },
    { "MSVCP140.dll", "?_Unlock@?$basic_streambuf@DU?$char_traits@D@std@@@std@@UEAAXXZ", u_retv_ },
    { "MSVCP140.dll", "??Bid@locale@std@@QEAA_KXZ", msvcp_loc_id_op_ },
    { "MSVCP140.dll", "?_Getfacet@locale@std@@QEBAPEBVfacet@12@_K@Z", msvcp_loc_getfacet_ },
    { "MSVCP140.dll", "?_Getgloballocale@locale@std@@CAPEAV_Locimp@12@XZ", msvcp_getgloballoc_ },
    { "MSVCP140.dll", "?_New_Locimp@_Locimp@locale@std@@CAPEAV123@AEBV123@@Z", msvcp_getgloballoc_ },
    { "MSVCP140.dll", "?_Locimp_Addfac@_Locimp@locale@std@@CAXPEAV123@PEAVfacet@23@_K@Z", u_retv_ },
    { "MSVCP140.dll", "?_Init@locale@std@@CAPEAV_Locimp@12@_N@Z", msvcp_loc_init_ },
    { "MSVCP140.dll", "?_Getcat@?$codecvt@DDU_Mbstatet@@@std@@SA_KPEAPEBVfacet@locale@2@PEBV42@@Z", msvcp_getcat_ },
    { "MSVCP140.dll", "?_Getcat@?$ctype@D@std@@SA_KPEAPEBVfacet@locale@2@PEBV42@@Z", msvcp_getcat_ },
    { "MSVCP140.dll", "?always_noconv@codecvt_base@std@@QEBA_NXZ", u_ret1_ },
    { "MSVCP140.dll", "?in@?$codecvt@DDU_Mbstatet@@@std@@QEBAHAEAU_Mbstatet@@PEBD1AEAPEBDPEAD3AEAPEAD@Z", u_ret0_ },
    { "MSVCP140.dll", "?out@?$codecvt@DDU_Mbstatet@@@std@@QEBAHAEAU_Mbstatet@@PEBD1AEAPEBDPEAD3AEAPEAD@Z", u_ret0_ },
    { "MSVCP140.dll", "?unshift@?$codecvt@DDU_Mbstatet@@@std@@QEBAHAEAU_Mbstatet@@PEAD1AEAPEAD@Z", u_ret0_ },
    { "MSVCP140.dll", "??0?$codecvt@_WDU_Mbstatet@@@std@@QEAA@_K@Z", msvcp_ret_this_ },
    { "MSVCP140.dll", "??1?$codecvt@_WDU_Mbstatet@@@std@@MEAA@XZ", u_retv_ },
    { "MSVCP140.dll", "?in@?$codecvt@_WDU_Mbstatet@@@std@@QEBAHAEAU_Mbstatet@@PEBD1AEAPEBDPEA_W3AEAPEA_W@Z", u_ret0_ },
    { "MSVCP140.dll", "?_Incref@facet@locale@std@@UEAAXXZ", u_retv_ },
    { "MSVCP140.dll", "?_Decref@facet@locale@std@@UEAAPEAV_Facet_base@3@XZ", u_ret0_ },
    { "MSVCP140.dll", "??4?$_Yarn@D@std@@QEAAAEAV01@PEBD@Z", msvcp_yarn_assign_ },
    { "MSVCP140.dll", "?_Fiopen@std@@YAPEAU_iobuf@@PEBDHH@Z", msvcp_fiopen_a_ },
    { "MSVCP140.dll", "?_Fiopen@std@@YAPEAU_iobuf@@PEB_WHH@Z", msvcp_fiopen_w_ },
    /* MSVCP140 wide-char (wchar_t) iostream / streambuf / ios / ctype / codecvt */
    { "MSVCP140.dll", "??0?$basic_ios@_WU?$char_traits@_W@std@@@std@@IEAA@XZ", wios_ctor_ },
    { "MSVCP140.dll", "??1?$basic_ios@_WU?$char_traits@_W@std@@@std@@UEAA@XZ", u_retv_ },
    { "MSVCP140.dll", "?init@?$basic_ios@_WU?$char_traits@_W@std@@@std@@IEAAXPEAV?$basic_streambuf@_WU?$char_traits@_W@std@@@2@_N@Z", wios_init_ },
    { "MSVCP140.dll", "?widen@?$basic_ios@_WU?$char_traits@_W@std@@@std@@QEBA_WD@Z", wios_widen_ },
    { "MSVCP140.dll", "?narrow@?$basic_ios@_WU?$char_traits@_W@std@@@std@@QEBAD_WD@Z", wios_narrow_ },
    { "MSVCP140.dll", "?fill@?$basic_ios@_WU?$char_traits@_W@std@@@std@@QEBA_WXZ", wios_fill_get_ },
    { "MSVCP140.dll", "?fill@?$basic_ios@_WU?$char_traits@_W@std@@@std@@QEAA_W_W@Z", wios_fill_set_ },
    { "MSVCP140.dll", "?setstate@?$basic_ios@_WU?$char_traits@_W@std@@@std@@QEAAXH_N@Z", wios_setstate_ },
    { "MSVCP140.dll", "?clear@?$basic_ios@_WU?$char_traits@_W@std@@@std@@QEAAXH_N@Z", wios_clear_ },
    { "MSVCP140.dll", "?rdbuf@?$basic_ios@_WU?$char_traits@_W@std@@@std@@QEBAPEAV?$basic_streambuf@_WU?$char_traits@_W@std@@@2@XZ", wios_rdbuf_get_ },
    { "MSVCP140.dll", "?rdbuf@?$basic_ios@_WU?$char_traits@_W@std@@@std@@QEAAPEAV?$basic_streambuf@_WU?$char_traits@_W@std@@@2@PEAV32@@Z", wios_rdbuf_set_ },
    { "MSVCP140.dll", "?copyfmt@?$basic_ios@_WU?$char_traits@_W@std@@@std@@QEAAXAEBV12@@Z", u_retv_ },
    { "MSVCP140.dll", "??0?$basic_ostream@_WU?$char_traits@_W@std@@@std@@QEAA@PEAV?$basic_streambuf@_WU?$char_traits@_W@std@@@1@_N@Z", wostream_ctor_ },
    { "MSVCP140.dll", "??1?$basic_ostream@_WU?$char_traits@_W@std@@@std@@UEAA@XZ", u_retv_ },
    { "MSVCP140.dll", "??_D?$basic_ostream@_WU?$char_traits@_W@std@@@std@@QEAAXXZ", u_retv_ },
    { "MSVCP140.dll", "?_Osfx@?$basic_ostream@_WU?$char_traits@_W@std@@@std@@QEAAXXZ", u_retv_ },
    { "MSVCP140.dll", "?flush@?$basic_ostream@_WU?$char_traits@_W@std@@@std@@QEAAAEAV12@XZ", msvcp_ret_this_ },
    { "MSVCP140.dll", "?put@?$basic_ostream@_WU?$char_traits@_W@std@@@std@@QEAAAEAV12@_W@Z", wostream_put_ },
    { "MSVCP140.dll", "?write@?$basic_ostream@_WU?$char_traits@_W@std@@@std@@QEAAAEAV12@PEB_W_J@Z", wostream_write_ },
    { "MSVCP140.dll", "?seekp@?$basic_ostream@_WU?$char_traits@_W@std@@@std@@QEAAAEAV12@V?$fpos@U_Mbstatet@@@2@@Z", msvcp_ret_this_ },
    { "MSVCP140.dll", "?seekp@?$basic_ostream@_WU?$char_traits@_W@std@@@std@@QEAAAEAV12@_JH@Z", msvcp_ret_this_ },
    { "MSVCP140.dll", "?tellp@?$basic_ostream@_WU?$char_traits@_W@std@@@std@@QEAA?AV?$fpos@U_Mbstatet@@@2@XZ", msvcp_ret_sret_fpos_ },
    { "MSVCP140.dll", "??6?$basic_ostream@_WU?$char_traits@_W@std@@@std@@QEAAAEAV01@_N@Z", wostream_ins_bool_ },
    { "MSVCP140.dll", "??6?$basic_ostream@_WU?$char_traits@_W@std@@@std@@QEAAAEAV01@F@Z", wostream_ins_i16_ },
    { "MSVCP140.dll", "??6?$basic_ostream@_WU?$char_traits@_W@std@@@std@@QEAAAEAV01@G@Z", wostream_ins_u16_ },
    { "MSVCP140.dll", "??6?$basic_ostream@_WU?$char_traits@_W@std@@@std@@QEAAAEAV01@H@Z", wostream_ins_i32_ },
    { "MSVCP140.dll", "??6?$basic_ostream@_WU?$char_traits@_W@std@@@std@@QEAAAEAV01@I@Z", wostream_ins_u32_ },
    { "MSVCP140.dll", "??6?$basic_ostream@_WU?$char_traits@_W@std@@@std@@QEAAAEAV01@J@Z", wostream_ins_i32_ },
    { "MSVCP140.dll", "??6?$basic_ostream@_WU?$char_traits@_W@std@@@std@@QEAAAEAV01@K@Z", wostream_ins_u32_ },
    { "MSVCP140.dll", "??6?$basic_ostream@_WU?$char_traits@_W@std@@@std@@QEAAAEAV01@_J@Z", wostream_ins_i64_ },
    { "MSVCP140.dll", "??6?$basic_ostream@_WU?$char_traits@_W@std@@@std@@QEAAAEAV01@_K@Z", wostream_ins_u64_ },
    { "MSVCP140.dll", "??6?$basic_ostream@_WU?$char_traits@_W@std@@@std@@QEAAAEAV01@M@Z", wostream_ins_f32_ },
    { "MSVCP140.dll", "??6?$basic_ostream@_WU?$char_traits@_W@std@@@std@@QEAAAEAV01@N@Z", wostream_ins_f64_ },
    { "MSVCP140.dll", "??6?$basic_ostream@_WU?$char_traits@_W@std@@@std@@QEAAAEAV01@O@Z", wostream_ins_f64_ },
    { "MSVCP140.dll", "??6?$basic_ostream@_WU?$char_traits@_W@std@@@std@@QEAAAEAV01@PEBX@Z", wostream_ins_ptr_ },
    { "MSVCP140.dll", "??6?$basic_ostream@_WU?$char_traits@_W@std@@@std@@QEAAAEAV01@P6AAEAV01@AEAV01@@Z@Z", ostream_ins_osfn_ },
    { "MSVCP140.dll", "??6?$basic_ostream@_WU?$char_traits@_W@std@@@std@@QEAAAEAV01@P6AAEAVios_base@1@AEAV21@@Z@Z", ostream_ins_iosfn_ },
    { "MSVCP140.dll", "??6?$basic_ostream@_WU?$char_traits@_W@std@@@std@@QEAAAEAV01@P6AAEAV?$basic_ios@_WU?$char_traits@_W@std@@@1@AEAV21@@Z@Z", ostream_ins_iosfn_ },
    { "MSVCP140.dll", "??0?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEAA@PEAV?$basic_streambuf@_WU?$char_traits@_W@std@@@1@_N@Z", wistream_ctor_ },
    { "MSVCP140.dll", "??1?$basic_istream@_WU?$char_traits@_W@std@@@std@@UEAA@XZ", u_retv_ },
    { "MSVCP140.dll", "??_D?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEAAXXZ", u_retv_ },
    { "MSVCP140.dll", "?_Ipfx@?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEAA_N_N@Z", wistream_ipfx_ },
    { "MSVCP140.dll", "?read@?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEAAAEAV12@PEA_W_J@Z", wistream_read_ },
    { "MSVCP140.dll", "?get@?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEAAGXZ", wistream_get1_ },
    { "MSVCP140.dll", "?get@?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEAAAEAV12@AEA_W@Z", wistream_get_ref_ },
    { "MSVCP140.dll", "?getline@?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEAAAEAV12@PEA_W_J_W@Z", wistream_getline_ },
    { "MSVCP140.dll", "?ignore@?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEAAAEAV12@_JG@Z", wistream_ignore_ },
    { "MSVCP140.dll", "?tellg@?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEAA?AV?$fpos@U_Mbstatet@@@2@XZ", msvcp_ret_sret_fpos_ },
    { "MSVCP140.dll", "?seekg@?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEAAAEAV12@V?$fpos@U_Mbstatet@@@2@@Z", msvcp_ret_this_ },
    { "MSVCP140.dll", "?seekg@?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEAAAEAV12@_JH@Z", msvcp_ret_this_ },
    { "MSVCP140.dll", "?peek@?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEAAGXZ", wistream_peek_ },
    { "MSVCP140.dll", "?gcount@?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEBA_JXZ", wistream_gcount_ },
    { "MSVCP140.dll", "??5?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEAAAEAV01@AEA_N@Z", wistream_ext_bool_ },
    { "MSVCP140.dll", "??5?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEAAAEAV01@AEAF@Z", wistream_ext_i16_ },
    { "MSVCP140.dll", "??5?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEAAAEAV01@AEAG@Z", wistream_ext_u16_ },
    { "MSVCP140.dll", "??5?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEAAAEAV01@AEAH@Z", wistream_ext_i32_ },
    { "MSVCP140.dll", "??5?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEAAAEAV01@AEAI@Z", wistream_ext_u32_ },
    { "MSVCP140.dll", "??5?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEAAAEAV01@AEAJ@Z", wistream_ext_i32_ },
    { "MSVCP140.dll", "??5?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEAAAEAV01@AEAK@Z", wistream_ext_u32_ },
    { "MSVCP140.dll", "??5?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEAAAEAV01@AEA_J@Z", wistream_ext_i64_ },
    { "MSVCP140.dll", "??5?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEAAAEAV01@AEA_K@Z", wistream_ext_u64_ },
    { "MSVCP140.dll", "??5?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEAAAEAV01@AEAM@Z", wistream_ext_f32_ },
    { "MSVCP140.dll", "??5?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEAAAEAV01@AEAN@Z", wistream_ext_f64_ },
    { "MSVCP140.dll", "??5?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEAAAEAV01@AEAO@Z", wistream_ext_f64_ },
    { "MSVCP140.dll", "??5?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEAAAEAV01@AEAPEAX@Z", wistream_ext_ptr_ },
    { "MSVCP140.dll", "??5?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEAAAEAV01@P6AAEAV01@AEAV01@@Z@Z", ostream_ins_osfn_ },
    { "MSVCP140.dll", "??5?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEAAAEAV01@P6AAEAVios_base@1@AEAV21@@Z@Z", ostream_ins_iosfn_ },
    { "MSVCP140.dll", "??0?$basic_iostream@_WU?$char_traits@_W@std@@@std@@QEAA@PEAV?$basic_streambuf@_WU?$char_traits@_W@std@@@1@@Z", wiostream_ctor_ },
    { "MSVCP140.dll", "??1?$basic_iostream@_WU?$char_traits@_W@std@@@std@@UEAA@XZ", u_retv_ },
    { "MSVCP140.dll", "??_D?$basic_iostream@_WU?$char_traits@_W@std@@@std@@QEAAXXZ", u_retv_ },
    { "MSVCP140.dll", "??0?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@IEAA@XZ", sb_ctor_ },
    { "MSVCP140.dll", "??1?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@UEAA@XZ", u_retv_ },
    { "MSVCP140.dll", "?_Init@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@IEAAXXZ", sb_init_ },
    { "MSVCP140.dll", "?_Init@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@IEAAXPEAPEA_W0PEAH001@Z", sb_init6_ },
    { "MSVCP140.dll", "?eback@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@IEBAPEA_WXZ", sb_eback_ },
    { "MSVCP140.dll", "?gptr@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@IEBAPEA_WXZ", sb_gptr_ },
    { "MSVCP140.dll", "?egptr@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@IEBAPEA_WXZ", sbw_egptr_ },
    { "MSVCP140.dll", "?pbase@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@IEBAPEA_WXZ", sb_pbase_ },
    { "MSVCP140.dll", "?pptr@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@IEBAPEA_WXZ", sb_pptr_ },
    { "MSVCP140.dll", "?epptr@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@IEBAPEA_WXZ", sbw_epptr_ },
    { "MSVCP140.dll", "?setg@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@IEAAXPEA_W00@Z", sbw_setg_ },
    { "MSVCP140.dll", "?setp@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@IEAAXPEA_W0@Z", sbw_setp2_ },
    { "MSVCP140.dll", "?setp@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@IEAAXPEA_W00@Z", sbw_setp3_ },
    { "MSVCP140.dll", "?_Gninc@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@IEAAPEA_WXZ", sbw_gninc_ },
    { "MSVCP140.dll", "?_Pninc@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@IEAAPEA_WXZ", sbw_pninc_ },
    { "MSVCP140.dll", "?gbump@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@IEAAXH@Z", sbw_gbump_ },
    { "MSVCP140.dll", "?pbump@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@IEAAXH@Z", sbw_pbump_ },
    { "MSVCP140.dll", "?sputc@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@QEAAG_W@Z", sbw_sputc_ },
    { "MSVCP140.dll", "?sputn@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@QEAA_JPEB_W_J@Z", sbw_sputn_ },
    { "MSVCP140.dll", "?xsputn@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@MEAA_JPEB_W_J@Z", sbw_sputn_ },
    { "MSVCP140.dll", "?sgetn@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@QEAA_JPEA_W_J@Z", sbw_xsgetn_ },
    { "MSVCP140.dll", "?xsgetn@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@MEAA_JPEA_W_J@Z", sbw_xsgetn_ },
    { "MSVCP140.dll", "?sgetc@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@QEAAGXZ", sbw_sgetc_ },
    { "MSVCP140.dll", "?sbumpc@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@QEAAGXZ", sbw_sbumpc_ },
    { "MSVCP140.dll", "?snextc@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@QEAAGXZ", sbw_snextc_ },
    { "MSVCP140.dll", "?sputbackc@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@QEAAG_W@Z", u_ret_weof_ },
    { "MSVCP140.dll", "?sungetc@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@QEAAGXZ", u_ret_weof_ },
    { "MSVCP140.dll", "?pubsync@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@QEAAHXZ", u_ret0_ },
    { "MSVCP140.dll", "?getloc@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@QEBA?AVlocale@2@XZ", msvcp_ret_sret_loc_ },
    { "MSVCP140.dll", "?showmanyc@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@MEAA_JXZ", u_ret0_ },
    { "MSVCP140.dll", "?imbue@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@MEAAXAEBVlocale@2@@Z", u_retv_ },
    { "MSVCP140.dll", "?sync@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@MEAAHXZ", u_ret0_ },
    { "MSVCP140.dll", "?setbuf@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@MEAAPEAV12@PEA_W_J@Z", msvcp_ret_this_ },
    { "MSVCP140.dll", "?uflow@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@MEAAGXZ", u_ret_weof_ },
    { "MSVCP140.dll", "?underflow@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@MEAAGXZ", u_ret_weof_ },
    { "MSVCP140.dll", "?overflow@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@MEAAGG@Z", u_ret_weof_ },
    { "MSVCP140.dll", "?pbackfail@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@MEAAGG@Z", u_ret_weof_ },
    { "MSVCP140.dll", "?seekpos@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@MEAA?AV?$fpos@U_Mbstatet@@@2@V32@H@Z", msvcp_ret_sret_fpos_ },
    { "MSVCP140.dll", "?seekoff@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@MEAA?AV?$fpos@U_Mbstatet@@@2@_JHH@Z", msvcp_ret_sret_fpos_ },
    { "MSVCP140.dll", "?_Lock@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@UEAAXXZ", u_retv_ },
    { "MSVCP140.dll", "?_Unlock@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@UEAAXXZ", u_retv_ },
    { "MSVCP140.dll", "?_Getcat@?$ctype@_W@std@@SA_KPEAPEBVfacet@locale@2@PEBV42@@Z", msvcp_getcat_ },
    { "MSVCP140.dll", "?_Getcat@?$codecvt@_WDU_Mbstatet@@@std@@SA_KPEAPEBVfacet@locale@2@PEBV42@@Z", msvcp_getcat_ },
    { "MSVCP140.dll", "?widen@?$ctype@_W@std@@QEBA_WD@Z", wios_widen_ },
    { "MSVCP140.dll", "?widen@?$ctype@_W@std@@QEBAPEBDPEBD0PEA_W@Z", ctype_w_widen_rng_ },
    { "MSVCP140.dll", "?narrow@?$ctype@_W@std@@QEBAD_WD@Z", wios_narrow_ },
    { "MSVCP140.dll", "?narrow@?$ctype@_W@std@@QEBAPEB_WPEB_W0DPEAD@Z", ctype_w_narrow_rng_ },
    { "MSVCP140.dll", "?is@?$ctype@_W@std@@QEBA_NF_W@Z", ctype_w_is_ },
    { "MSVCP140.dll", "?tolower@?$ctype@_W@std@@QEBA_W_W@Z", ctype_w_tolower_ },
    { "MSVCP140.dll", "?toupper@?$ctype@_W@std@@QEBA_W_W@Z", ctype_w_toupper_ },
    { "MSVCP140.dll", "?out@?$codecvt@_WDU_Mbstatet@@@std@@QEBAHAEAU_Mbstatet@@PEB_W1AEAPEB_WPEAD3AEAPEAD@Z", u_ret0_ },
    { "MSVCP140.dll", "?unshift@?$codecvt@_WDU_Mbstatet@@@std@@QEBAHAEAU_Mbstatet@@PEAD1AEAPEAD@Z", u_ret0_ },
    /* Additional ios_base, wide-stream, and std exception helpers */
    { "MSVCP140.dll", "??Bios_base@std@@QEBA_NXZ", ios_op_bool_ },
    { "MSVCP140.dll", "?good@ios_base@std@@QEBA_NXZ", ios_good_ },
    { "MSVCP140.dll", "?eof@ios_base@std@@QEBA_NXZ", ios_eof_ },
    { "MSVCP140.dll", "?fail@ios_base@std@@QEBA_NXZ", ios_fail_ },
    { "MSVCP140.dll", "?bad@ios_base@std@@QEBA_NXZ", ios_bad_ },
    { "MSVCP140.dll", "?rdstate@ios_base@std@@QEBAHXZ", ios_rdstate_ },
    { "MSVCP140.dll", "?flags@ios_base@std@@QEBAHXZ", ios_flags_get_ },
    { "MSVCP140.dll", "?flags@ios_base@std@@QEAAHH@Z", ios_flags_set_ },
    { "MSVCP140.dll", "?setf@ios_base@std@@QEAAHH@Z", ios_setf1_ },
    { "MSVCP140.dll", "?setf@ios_base@std@@QEAAHHH@Z", ios_setf2_ },
    { "MSVCP140.dll", "?unsetf@ios_base@std@@QEAAXH@Z", ios_unsetf_ },
    { "MSVCP140.dll", "?precision@ios_base@std@@QEBA_JXZ", ios_prec_get_ },
    { "MSVCP140.dll", "?precision@ios_base@std@@QEAA_J_J@Z", ios_prec_set_ },
    { "MSVCP140.dll", "?width@ios_base@std@@QEBA_JXZ", ios_width_get_ },
    { "MSVCP140.dll", "?width@ios_base@std@@QEAA_J_J@Z", ios_width_set_ },
    { "MSVCP140.dll", "?imbue@ios_base@std@@QEAA?AVlocale@2@AEBV32@@Z", msvcp_ret_sret_loc_ },
    { "MSVCP140.dll", "?_Ios_base_dtor@ios_base@std@@CAXPEAV12@@Z", u_retv_ },
    { "MSVCP140.dll", "?_Ios_base_dtor@ios_base@std@@SAXPEAV12@@Z", u_retv_ },
    { "MSVCP140.dll", "?xalloc@ios_base@std@@SAHXZ", ios_xalloc_ },
    { "MSVCP140.dll", "?tie@?$basic_ios@_WU?$char_traits@_W@std@@@std@@QEBAPEAV?$basic_ostream@_WU?$char_traits@_W@std@@@2@XZ", wios_tie_get_ },
    { "MSVCP140.dll", "?tie@?$basic_ios@_WU?$char_traits@_W@std@@@std@@QEAAPEAV?$basic_ostream@_WU?$char_traits@_W@std@@@2@PEAV32@@Z", wios_tie_set_ },
    { "MSVCP140.dll", "?imbue@?$basic_ios@_WU?$char_traits@_W@std@@@std@@QEAA?AVlocale@2@AEBV32@@Z", msvcp_ret_sret_loc_ },
    { "MSVCP140.dll", "?in_avail@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@QEAA_JXZ", sbw_gnavail_ },
    { "MSVCP140.dll", "?_Gnavail@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@IEBA_JXZ", sbw_gnavail_ },
    { "MSVCP140.dll", "?_Pnavail@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@IEBA_JXZ", sbw_pnavail_ },
    { "MSVCP140.dll", "?_Gndec@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@IEAAPEA_WXZ", sbw_gndec_ },
    { "MSVCP140.dll", "?_Pndec@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@IEAAPEA_WXZ", sbw_pndec_ },
    { "MSVCP140.dll", "?pubseekoff@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@QEAA?AV?$fpos@U_Mbstatet@@@2@_JHH@Z", msvcp_ret_sret_fpos_ },
    { "MSVCP140.dll", "?pubseekpos@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@QEAA?AV?$fpos@U_Mbstatet@@@2@V32@H@Z", msvcp_ret_sret_fpos_ },
    { "MSVCP140.dll", "?pubsetbuf@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@QEAAPEAV12@PEA_W_J@Z", msvcp_ret_this_ },
    { "MSVCP140.dll", "?get@?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEAAAEAV12@PEA_W_J@Z", wistream_get_str2_ },
    { "MSVCP140.dll", "?get@?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEAAAEAV12@PEA_W_J_W@Z", wistream_getline_ },
    { "MSVCP140.dll", "?getline@?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEAAAEAV12@PEA_W_J@Z", wistream_getline2_ },
    { "MSVCP140.dll", "?readsome@?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEAA_JPEA_W_J@Z", wistream_readsome_ },
    { "MSVCP140.dll", "?putback@?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEAAAEAV12@_W@Z", msvcp_ret_this_ },
    { "MSVCP140.dll", "?unget@?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEAAAEAV12@XZ", msvcp_ret_this_ },
    { "MSVCP140.dll", "?sync@?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEAAHXZ", u_ret0_ },
    { "MSVCP140.dll", "?_Xinvalid_argument@std@@YAXPEBD@Z", xout_of_range_ },
    { "MSVCP140.dll", "?_Xoverflow_error@std@@YAXPEBD@Z", xout_of_range_ },
    { "MSVCP140.dll", "?_Xruntime_error@std@@YAXPEBD@Z", xout_of_range_ },
    { "MSVCP140.dll", "?uncaught_exception@std@@YA_NXZ", u_ret0_ },
    { "MSVCP140.dll", "?uncaught_exceptions@std@@YAHXZ", u_ret0_ },
    /* UCRT heap */
    { "api-ms-win-crt-heap-l1-1-0.dll", "calloc", u_calloc_ },
    { "api-ms-win-crt-heap-l1-1-0.dll", "realloc", u_realloc_ },
    { "api-ms-win-crt-heap-l1-1-0.dll", "_aligned_malloc", u_aligned_malloc_ },
    { "api-ms-win-crt-heap-l1-1-0.dll", "_aligned_free", u_aligned_free_ },
    { "api-ms-win-crt-heap-l1-1-0.dll", "_aligned_msize", u_aligned_msize_ },
    { "api-ms-win-crt-heap-l1-1-0.dll", "_aligned_realloc", u_aligned_realloc_ },
    { "api-ms-win-crt-heap-l1-1-0.dll", "_heapchk", u_ret_neg1_ },
    { "api-ms-win-crt-heap-l1-1-0.dll", "_get_heap_handle", u_ret1_ },
    /* UCRT math */
    { "api-ms-win-crt-math-l1-1-0.dll", "sqrt", m_sqrt_ },
    { "api-ms-win-crt-math-l1-1-0.dll", "sqrtf", m_sqrtf_ },
    { "api-ms-win-crt-math-l1-1-0.dll", "ceil", m_ceil_ },
    { "api-ms-win-crt-math-l1-1-0.dll", "ceilf", m_ceilf_ },
    { "api-ms-win-crt-math-l1-1-0.dll", "exp", m_exp_ },
    { "api-ms-win-crt-math-l1-1-0.dll", "exp2", m_exp2_ },
    { "api-ms-win-crt-math-l1-1-0.dll", "log", m_log_ },
    { "api-ms-win-crt-math-l1-1-0.dll", "log2", m_log2_ },
    { "api-ms-win-crt-math-l1-1-0.dll", "log2f", m_log2f_ },
    { "api-ms-win-crt-math-l1-1-0.dll", "logbf", m_logbf_ },
    { "api-ms-win-crt-math-l1-1-0.dll", "fabs", m_fabs_ },
    { "api-ms-win-crt-math-l1-1-0.dll", "round", m_round_ },
    { "api-ms-win-crt-math-l1-1-0.dll", "roundf", m_roundf_ },
    { "api-ms-win-crt-math-l1-1-0.dll", "lroundf", m_lroundf_ },
    { "api-ms-win-crt-math-l1-1-0.dll", "trunc", m_trunc_ },
    { "api-ms-win-crt-math-l1-1-0.dll", "truncf", m_truncf_ },
    { "api-ms-win-crt-math-l1-1-0.dll", "asin", m_asin_ },
    { "api-ms-win-crt-math-l1-1-0.dll", "acos", m_acos_ },
    { "api-ms-win-crt-math-l1-1-0.dll", "atan", m_atan_ },
    { "api-ms-win-crt-math-l1-1-0.dll", "sinhf", m_sinhf_ },
    { "api-ms-win-crt-math-l1-1-0.dll", "tanhf", m_tanhf_ },
    { "api-ms-win-crt-math-l1-1-0.dll", "hypot", m_hypot_ },
    { "api-ms-win-crt-math-l1-1-0.dll", "nextafterf", m_nextafterf_ },
    { "api-ms-win-crt-math-l1-1-0.dll", "modf", m_modf_ },
    { "api-ms-win-crt-math-l1-1-0.dll", "modff", m_modff_ },
    { "api-ms-win-crt-math-l1-1-0.dll", "_dclass", m_dclass_ },
    { "api-ms-win-crt-math-l1-1-0.dll", "_fdclass", m_fdclass_ },
    { "api-ms-win-crt-math-l1-1-0.dll", "_dtest", m_dtest_ },
    { "api-ms-win-crt-math-l1-1-0.dll", "_dsign", m_dsign_ },
    /* UCRT string & ctype */
    { "api-ms-win-crt-string-l1-1-0.dll", "strlen", s_strlen_ },
    { "api-ms-win-crt-string-l1-1-0.dll", "strnlen", s_strnlen_ },
    { "api-ms-win-crt-string-l1-1-0.dll", "strncmp", s_strncmp_ },
    { "api-ms-win-crt-string-l1-1-0.dll", "_strnicmp", s_strnicmp_ },
    { "api-ms-win-crt-string-l1-1-0.dll", "strncpy", s_strncpy_ },
    { "api-ms-win-crt-string-l1-1-0.dll", "strncat", s_strncat_ },
    { "api-ms-win-crt-string-l1-1-0.dll", "strpbrk", s_strpbrk_ },
    { "api-ms-win-crt-string-l1-1-0.dll", "strspn", s_strspn_ },
    { "api-ms-win-crt-string-l1-1-0.dll", "strcspn", s_strcspn_ },
    { "api-ms-win-crt-string-l1-1-0.dll", "wcsncpy", s_wcsncpy_ },
    { "api-ms-win-crt-string-l1-1-0.dll", "toupper", c_toupper_ },
    { "api-ms-win-crt-string-l1-1-0.dll", "isalpha", c_isalpha_ },
    { "api-ms-win-crt-string-l1-1-0.dll", "isdigit", c_isdigit_ },
    { "api-ms-win-crt-string-l1-1-0.dll", "isxdigit", c_isxdigit_ },
    { "api-ms-win-crt-string-l1-1-0.dll", "isalnum", c_isalnum_ },
    { "api-ms-win-crt-string-l1-1-0.dll", "isspace", c_isspace_ },
    { "api-ms-win-crt-string-l1-1-0.dll", "isprint", c_isprint_ },
    { "api-ms-win-crt-string-l1-1-0.dll", "iscntrl", c_iscntrl_ },
    { "api-ms-win-crt-string-l1-1-0.dll", "iswspace", c_iswspace_ },
    { "api-ms-win-crt-string-l1-1-0.dll", "iswupper", c_iswupper_ },
    { "api-ms-win-crt-string-l1-1-0.dll", "iswlower", c_iswlower_ },
    { "api-ms-win-crt-string-l1-1-0.dll", "iswxdigit", c_iswxdigit_ },
    { "api-ms-win-crt-string-l1-1-0.dll", "iswalpha", c_iswalpha_ },
    { "api-ms-win-crt-string-l1-1-0.dll", "iswalnum", c_iswalnum_ },
    { "api-ms-win-crt-string-l1-1-0.dll", "iswdigit", c_iswdigit_ },
    /* UCRT convert */
    { "api-ms-win-crt-convert-l1-1-0.dll", "atoi", cv_atoi_ },
    { "api-ms-win-crt-convert-l1-1-0.dll", "atoll", cv_atoll_ },
    { "api-ms-win-crt-convert-l1-1-0.dll", "atof", cv_atof_ },
    { "api-ms-win-crt-convert-l1-1-0.dll", "strtol", cv_strtol_ },
    { "api-ms-win-crt-convert-l1-1-0.dll", "strtoul", cv_strtoul_ },
    { "api-ms-win-crt-convert-l1-1-0.dll", "strtoll", cv_strtoll_ },
    { "api-ms-win-crt-convert-l1-1-0.dll", "strtod", cv_strtod_ },
    { "api-ms-win-crt-convert-l1-1-0.dll", "wcstol", cv_wcstol_ },
    { "api-ms-win-crt-convert-l1-1-0.dll", "_wcstoi64", cv_wcstoi64_ },
    { "api-ms-win-crt-convert-l1-1-0.dll", "wcstombs", cv_wcstombs_ },
    /* UCRT env / locale / runtime / utility / time */
    { "api-ms-win-crt-environment-l1-1-0.dll", "getenv", u_getenv_ },
    { "api-ms-win-crt-environment-l1-1-0.dll", "getenv_s", u_getenv_s_ },
    { "api-ms-win-crt-environment-l1-1-0.dll", "_wgetenv_s", u_wgetenv_s_ },
    { "api-ms-win-crt-environment-l1-1-0.dll", "_putenv_s", u_ret0_ },
    { "api-ms-win-crt-locale-l1-1-0.dll", "setlocale", u_setlocale_ },
    { "api-ms-win-crt-locale-l1-1-0.dll", "__initialize_lconv_for_unsigned_char", u_ret0_ },
    { "api-ms-win-crt-runtime-l1-1-0.dll", "_errno", u_errno_ },
    { "api-ms-win-crt-runtime-l1-1-0.dll", "_getpid", u_getpid_ },
    { "api-ms-win-crt-runtime-l1-1-0.dll", "strerror", u_strerror_ },
    { "api-ms-win-crt-runtime-l1-1-0.dll", "strerror_s", u_strerror_s_ },
    { "api-ms-win-crt-runtime-l1-1-0.dll", "signal", u_signal_ },
    { "api-ms-win-crt-runtime-l1-1-0.dll", "raise", u_raise_ },
    { "api-ms-win-crt-runtime-l1-1-0.dll", "_invalid_parameter_noinfo", u_retv_ },
    { "api-ms-win-crt-runtime-l1-1-0.dll", "_invoke_watson", u_retv_ },
    { "api-ms-win-crt-runtime-l1-1-0.dll", "_wassert", u_retv_ },
    { "api-ms-win-crt-utility-l1-1-0.dll", "div", u_div_ },
    { "api-ms-win-crt-utility-l1-1-0.dll", "bsearch", u_bsearch_ },
    { "api-ms-win-crt-time-l1-1-0.dll", "_localtime64", u_localtime64_ },
    { "api-ms-win-crt-time-l1-1-0.dll", "_gmtime64", u_gmtime64_ },
    { "api-ms-win-crt-time-l1-1-0.dll", "_localtime64_s", u_localtime64_s_ },
    { "api-ms-win-crt-time-l1-1-0.dll", "_mktime64", u_mktime64_ },
    { "api-ms-win-crt-time-l1-1-0.dll", "strftime", u_strftime_ },
    { "api-ms-win-crt-time-l1-1-0.dll", "_tzset", u_retv_ },
    { "api-ms-win-crt-time-l1-1-0.dll", "__timezone", u_timezone_ },
    { "api-ms-win-crt-time-l1-1-0.dll", "__daylight", u_daylight_ },
    { "api-ms-win-crt-time-l1-1-0.dll", "__tzname", u_tzname_ },
    /* UCRT stdio / filesystem / conio */
    { "api-ms-win-crt-stdio-l1-1-0.dll", "fopen", u_fopen_ },
    { "api-ms-win-crt-stdio-l1-1-0.dll", "_wfopen", u_wfopen_ },
    { "api-ms-win-crt-stdio-l1-1-0.dll", "fseek", u_fseek_ },
    { "api-ms-win-crt-stdio-l1-1-0.dll", "feof", u_feof_ },
    { "api-ms-win-crt-stdio-l1-1-0.dll", "ferror", u_ferror_ },
    { "api-ms-win-crt-stdio-l1-1-0.dll", "fgetc", u_fgetc_ },
    { "api-ms-win-crt-stdio-l1-1-0.dll", "ungetc", u_ungetc_ },
    { "api-ms-win-crt-stdio-l1-1-0.dll", "puts", u_puts_ },
    { "api-ms-win-crt-stdio-l1-1-0.dll", "setvbuf", u_setvbuf_ },
    { "api-ms-win-crt-stdio-l1-1-0.dll", "_fileno", u_fileno_ },
    { "api-ms-win-crt-stdio-l1-1-0.dll", "_isatty", u_isatty_ },
    { "api-ms-win-crt-stdio-l1-1-0.dll", "_open", u_open_ },
    { "api-ms-win-crt-stdio-l1-1-0.dll", "_close", u_close_ },
    { "api-ms-win-crt-stdio-l1-1-0.dll", "_read", u_read_ },
    { "api-ms-win-crt-stdio-l1-1-0.dll", "_write", u_write_ },
    { "api-ms-win-crt-stdio-l1-1-0.dll", "_lseeki64", u_lseeki64_ },
    { "api-ms-win-crt-stdio-l1-1-0.dll", "_setmode", u_ret0_ },
    { "api-ms-win-crt-stdio-l1-1-0.dll", "_getcwd", u_getcwd_ },
    { "api-ms-win-crt-stdio-l1-1-0.dll", "_wgetcwd", u_wgetcwd_ },
    { "api-ms-win-crt-filesystem-l1-1-0.dll", "_getcwd", u_getcwd_ },
    { "api-ms-win-crt-filesystem-l1-1-0.dll", "_wgetcwd", u_wgetcwd_ },
    { "api-ms-win-crt-filesystem-l1-1-0.dll", "_access", u_access_ },
    { "api-ms-win-crt-filesystem-l1-1-0.dll", "_waccess", u_waccess_ },
    { "api-ms-win-crt-filesystem-l1-1-0.dll", "_unlink", u_unlink_ },
    { "api-ms-win-crt-filesystem-l1-1-0.dll", "remove", u_unlink_ },
    { "api-ms-win-crt-filesystem-l1-1-0.dll", "rename", u_rename_ },
    { "api-ms-win-crt-filesystem-l1-1-0.dll", "_stat64", u_stat64_ },
    { "api-ms-win-crt-filesystem-l1-1-0.dll", "_stat64i32", u_stat64_ },
    { "api-ms-win-crt-filesystem-l1-1-0.dll", "_stat32i64", u_stat64_ },
    { "api-ms-win-crt-filesystem-l1-1-0.dll", "_fstat64", u_fstat64_ },
    { "api-ms-win-crt-filesystem-l1-1-0.dll", "_lock_file", u_retv_ },
    { "api-ms-win-crt-filesystem-l1-1-0.dll", "_unlock_file", u_retv_ },
    { "api-ms-win-crt-conio-l1-1-0.dll", "_cputs", u_ret0_ },
    /* KERNEL32 */
    { "KERNEL32.dll", "GetLargePageMinimum", k32_GetLargePageMinimum_ },
    { "KERNEL32.dll", "QueryUnbiasedInterruptTime", k32_QueryUnbiasedInterruptTime_ },
    { "KERNEL32.dll", "GetNumaNodeProcessorMaskEx", k32_GetNumaNodeProcessorMaskEx_ },
    { "KERNEL32.dll", "GetNumaNodeProcessorMask", k32_GetNumaNodeProcessorMask_ },
    { "KERNEL32.dll", "GetNumaProcessorNode", k32_GetNumaProcessorNode_ },
    { "KERNEL32.dll", "GetNumaProcessorNodeEx", k32_GetNumaProcessorNodeEx_ },
    { "KERNEL32.dll", "GetThreadIdealProcessorEx", k32_GetThreadIdealProcessorEx_ },
    { "KERNEL32.dll", "SetThreadGroupAffinity", k32_SetThreadGroupAffinity_ },
    { "KERNEL32.dll", "CreateMemoryResourceNotification", k32_CreateMemoryResourceNotification_ },
    { "KERNEL32.dll", "QueryMemoryResourceNotification", k32_QueryMemoryResourceNotification_ },
    { "KERNEL32.dll", "IsProcessInJob", k32_IsProcessInJob_ },
    { "KERNEL32.dll", "QueryInformationJobObject", k32_QueryInformationJobObject_ },
    { "KERNEL32.dll", "GetProcessTimes", k32_GetProcessTimes_ },
    { "KERNEL32.dll", "GetProcessHandleCount", k32_GetProcessHandleCount_ },
    { "KERNEL32.dll", "QueryFullProcessImageNameW", k32_QueryFullProcessImageNameW_ },
    { "KERNEL32.dll", "HeapSetInformation", u_ret1_ },
    { "KERNEL32.dll", "VirtualUnlock", u_ret1_ },
    { "KERNEL32.dll", "CompareFileTime", k32_CompareFileTime_ },
    { "KERNEL32.dll", "GetUserPreferredUILanguages", k32_GetUserPreferredUILanguages_ },
    { "KERNEL32.dll", "LCIDToLocaleName", k32_LCIDToLocaleName_ },
    { "KERNEL32.dll", "LocaleNameToLCID", k32_LocaleNameToLCID_ },
    { "KERNEL32.dll", "ResolveLocaleName", k32_ResolveLocaleName_ },
    { "KERNEL32.dll", "GetUserGeoID", k32_GetUserGeoID_ },
    { "KERNEL32.dll", "GetGeoInfoW", k32_GetGeoInfoW_ },
    { "KERNEL32.dll", "GetPrivateProfileStringW", k32_GetPrivateProfileStringW_ },
    { "KERNEL32.dll", "GetPrivateProfileIntW", k32_GetPrivateProfileIntW_ },
    { "KERNEL32.dll", "WritePrivateProfileStringW", k32_WritePrivateProfileStringW_ },
    { "KERNEL32.dll", "MoveFileExA", k32_MoveFileExA_ },
    { "KERNEL32.dll", "GetTempFileNameA", k32_GetTempFileNameA_ },
    { "KERNEL32.dll", "GetDllDirectoryW", u_ret0_ },
    { "KERNEL32.dll", "SetConsoleMode", u_ret1_ },
    { "KERNEL32.dll", "SetConsoleWindowInfo", u_ret1_ },
    { "KERNEL32.dll", "K32EnumProcessModules", u_ret0_ },
    { "KERNEL32.dll", "K32EnumProcessModulesEx", u_ret0_ },
    { "KERNEL32.dll", "K32GetModuleFileNameExW", u_ret0_ },
    /* USER32 / SHLWAPI / ole32 / UxTheme / OPENGL32 / Steam */
    { "USER32.dll", "DisableProcessWindowsGhosting", u_retv_ },
    { "USER32.dll", "GetWindowTextW", u32_GetWindowTextW_ },
    { "USER32.dll", "GetWindowTextLengthW", u32_GetWindowTextLengthW_ },
    { "USER32.dll", "GetWindowInfo", u32_GetWindowInfo_ },
    { "USER32.dll", "IsZoomed", u_ret0_ },
    { "USER32.dll", "IsWindowEnabled", u_ret1_ },
    { "USER32.dll", "IsChild", u_ret0_ },
    { "USER32.dll", "EnableWindow", u_ret1_ },
    { "USER32.dll", "GetSystemMenu", u_ret0_ },
    { "USER32.dll", "EnableMenuItem", u_ret0_ },
    { "USER32.dll", "DeleteMenu", u_ret1_ },
    { "USER32.dll", "RegisterTouchWindow", u_ret1_ },
    { "USER32.dll", "AddClipboardFormatListener", u_ret1_ },
    { "USER32.dll", "FlashWindowEx", u_ret1_ },
    { "USER32.dll", "SetLayeredWindowAttributes", u_ret1_ },
    { "USER32.dll", "ChangeDisplaySettingsW", u_ret0_ },
    { "USER32.dll", "ChangeDisplaySettingsExW", u_ret0_ },
    { "USER32.dll", "GetWindowDisplayAffinity", u_ret0_ },
    { "USER32.dll", "SetWindowDisplayAffinity", u_ret1_ },
    { "USER32.dll", "GetKeyboardLayoutList", u32_GetKeyboardLayoutList_ },
    { "USER32.dll", "ActivateKeyboardLayout", u_ret0_ },
    { "USER32.dll", "GetClassLongPtrW", u_ret0_ },
    { "USER32.dll", "EnumChildWindows", u_ret1_ },
    { "USER32.dll", "GetSysColor", u_ret0_ },
    { "USER32.dll", "GetSysColorBrush", u_ret1_ },
    { "USER32.dll", "FillRect", u_ret1_ },
    { "USER32.dll", "WindowFromPoint", u32_WindowFromPoint_ },
    { "USER32.dll", "RedrawWindow", u_ret1_ },
    { "USER32.dll", "GetProcessWindowStation", u_ret1_ },
    { "USER32.dll", "GetUserObjectInformationW", u_ret0_ },
    { "UxTheme.dll", "SetWindowTheme", u_ret0_ },
    { "SHLWAPI.dll", "PathFileExistsW", shlwapi_PathFileExistsW_ },
    { "ole32.dll", "CoInitializeSecurity", u_ret0_ },
    { "ole32.dll", "RegisterDragDrop", u_ret0_ },
    { "ole32.dll", "RevokeDragDrop", u_ret0_ },
    { "ole32.dll", "OleUninitialize", u_retv_ },
    { "OPENGL32.dll", "wglGetCurrentContext", u_ret0_ },
    { "OPENGL32.dll", "wglGetCurrentDC", u_ret0_ },
    { "OPENGL32.dll", "wglDeleteContext", u_ret1_ },
    { "steam_api64.dll", "SteamInternal_GameServer_Init", u_ret0_ },
    { "d3d9.dll", "D3DPERF_BeginEvent", u_ret0_ },
    { "d3d9.dll", "D3DPERF_EndEvent", u_ret0_ },
    { "dbghelp.dll", "ImageNtHeader", dbghelp_ImageNtHeader_ },
    { "GDI32.dll", "CreateRectRgn", gdi_CreateRectRgn_ },
    { "GDI32.dll", "PtInRegion", gdi_PtInRegion_ },
    { 0 }
};
__attribute__((constructor(103))) static void ue5_compat_init(void) { w64_register(ue5_compat_exports); }
