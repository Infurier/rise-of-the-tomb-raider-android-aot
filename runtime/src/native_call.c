/*
 * native_call.c - guest calls into native objects, and the d3d11/dxgi entry points.
 *
 * The guest is identity-mapped, so the COM objects DXVK creates are directly usable by the
 * recompiled game: same memory, and the COM layout (vtable pointer first, methods in declaration
 * order, `this` first) is the same in the Win64 and the native ABI. Only the call itself differs:
 * the guest's `call [rax+N]` lands in dispatch() with a host code address, which forwards it here.
 *
 * Arguments are moved from the Win64 registers/stack to native ones. Integer and pointer
 * arguments map positionally (the native callee ignores surplus ones), so every method is called
 * through one 14-argument prototype - except the few with float arguments or a float result, and
 * the DXGI descriptions whose WCHAR strings are 4 bytes wide in DXVK native. Those are found once
 * per method address (hp_native_classify in gfx/hp_d3d11.cpp) and remembered.
 */
#define _GNU_SOURCE
#include "w64.h"
#include <dlfcn.h>
#include <link.h>
#include <pthread.h>

int hp_native_classify(void *self, uint64_t fn);                       /* gfx/hp_d3d11.cpp */
void hp_sc_call(int kind, void *self, uint64_t fn,
                uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5);
int32_t hp_native_desc_call(int kind, void *self, uint64_t fn, void *out);
uint64_t hp_native_trace(int kind, uint64_t fn, const uint64_t *a);
int32_t hp_native_present(int kind, void *self, uint64_t fn, uint32_t sync, uint32_t flags, const void *params);
int32_t hp_d3d11_create_device(void *adapter, uint32_t driver, uint32_t flags, const void *levels, uint32_t nlevels,
                               uint32_t sdk, void **device, void *level, void **context);
int32_t hp_dxgi_create_factory(uint32_t flags, const void *riid, void **out);
void hp_swapchain_desc_log(void *sc, const char *when);                /* gfx/hp_d3d11.cpp */

enum { NK_UNKNOWN = 0, NK_GENERIC, NK_CLEAR_DSV, NK_SET_MINLOD, NK_GET_MINLOD, NK_PRESENT, NK_PRESENT1, NK_CREATE_SC, NK_CREATE_SC_HWND, NK_RESIZE_BUFFERS, NK_REG4, NK_REG8, NK_DESC_FIRST = 16,
       NK_SC_FIRST = 60, NK_SC_IA_VB = 71, NK_SC_VS_CB1 = 74, NK_SC_CS_UAV = 80, NK_SC_DII = 81, NK_SC_PRED = 82, NK_SC_LAST = 83 };

/* ---- the native images: code ranges (call targets), whole ranges (vtables) ----
 * dxvk-modern-v2 (CI #36 device crash): this used to register ONLY
 * the image containing range_init. That was correct while DXVK 1.9
 * was statically linked into libmain; DXVK 3.2.1 lives in
 * libdxvk_dxgi.so + libdxvk_d3d11.so (DT_NEEDED from libmain, so
 * both are loaded before any libmain code runs), and the first
 * guest COM call -- IDXGIFactory::EnumAdapters(0, out), vtable
 * slot 7, right after CreateDXGIFactory succeeded -- died as
 * "dispatch to unknown guest address". The vtable check in
 * kind_of() missed the same way, so classification (float args,
 * DXGI desc WCHAR conversion, Present, fast context methods)
 * would never have run either.
 *
 * Now every image that can own a guest-visible COM object is
 * registered: libmain itself (host COM shims, and the whole of
 * DXVK in the static host build), each DXVK library found by its
 * DT_NEEDED anchor symbol, and any other loaded libdxvk_*.so by
 * name (belt and braces if an anchor ever resolves to a PLT stub,
 * and it picks up libdxvk_d3d10core.so if something ever loads
 * it -- today nothing does: no DT_NEEDED references it and no
 * D3D10 entry point is exposed to the guest, D3D10 interfaces
 * live inside libdxvk_d3d11.so). Ranges come from dl_iterate_phdr
 * PT_LOAD spans, so ASLR, stripped symbols and 16-KiB pages do
 * not matter. Guest PE VAs and the HLE sentinel range are
 * reserved far from host mappings, so a host code address can
 * never be mistaken for guest code. */
#include "native_ranges.h"
/* Addresses only, never called through these declarations: the
 * anchors libmain is DT_NEEDED-linked against (gfx/hp_d3d11.cpp
 * has the real prototypes). */
extern void D3D11CreateDevice(void);
extern void CreateDXGIFactory1(void);

static w64_native_range_t g_ranges[W64_NATIVE_RANGES_MAX];
static int g_nranges;
static int g_ranges_ready;          /* atomic: fast path reads it lock-free */
static pthread_once_t g_ranges_once = PTHREAD_ONCE_INIT;

static int phdr_cb(struct dl_phdr_info *info, size_t size, void *data)
{
    (void)size; (void)data;
    uint64_t lo = ~0ull, hi = 0, clo = ~0ull, chi = 0;
    for (int i = 0; i < info->dlpi_phnum; i++) {
        const ElfW(Phdr) *p = &info->dlpi_phdr[i];
        if (p->p_type != PT_LOAD) continue;
        uint64_t a = info->dlpi_addr + p->p_vaddr, b = a + p->p_memsz;
        if (a < lo) lo = a;
        if (b > hi) hi = b;
        if (p->p_flags & PF_X) { if (a < clo) clo = a; if (b > chi) chi = b; }
    }
    if (!chi) return 0;
    const char *path = info->dlpi_name ? info->dlpi_name : "";
    const char *base = strrchr(path, '/');
    base = base ? base + 1 : path;
    uint64_t me = (uint64_t)(uintptr_t)&phdr_cb;
    uint64_t d3d11 = (uint64_t)(uintptr_t)&D3D11CreateDevice;
    uint64_t dxgi = (uint64_t)(uintptr_t)&CreateDXGIFactory1;
    const char *name = NULL;
    int is_dxvk = 0;
    if (me >= clo && me < chi) name = "libmain";
    else if (d3d11 >= clo && d3d11 < chi) { name = "libdxvk_d3d11.so"; is_dxvk = 1; }
    else if (dxgi >= clo && dxgi < chi) { name = "libdxvk_dxgi.so"; is_dxvk = 1; }
    else if (strstr(base, "libdxvk_")) { name = base; is_dxvk = 1; }
    if (name)
        g_nranges = w64_ranges_add(g_ranges, g_nranges, W64_NATIVE_RANGES_MAX,
                                   clo, chi, lo, hi, name, is_dxvk);
    return 0;
}
static void com_top_init(void);
static void range_init_once(void)
{
    dl_iterate_phdr(phdr_cb, NULL);
    int own = 0, dxvk = 0;
    for (int i = 0; i < g_nranges; i++) { if (g_ranges[i].is_dxvk) dxvk++; else own++; }
    if (!own) w64_fatal(NULL, "native_call: own image not found");
    /* Sparse, once: the device log proves exactly which libraries
     * the COM bridge recognises before the guest calls into them. */
    for (int i = 0; i < g_nranges; i++)
        w64_log_error("[dxvk] dxvk-modern-v2 com range %s code %#llx-%#llx image %#llx-%#llx",
                      g_ranges[i].name,
                      (unsigned long long)g_ranges[i].code_lo, (unsigned long long)g_ranges[i].code_hi,
                      (unsigned long long)g_ranges[i].img_lo, (unsigned long long)g_ranges[i].img_hi);
#ifdef ROTTR_DXVK19
    w64_log_error("[dxvk] dual-dxvk-v1 backend=dxvk-native-1.9 com ranges=%d", g_nranges);
    (void)dxvk;
#else
    w64_log_error("[dxvk] dxvk-modern-v2 com-libs=%d/2 ranges=%d cutscene=missing gpu-profiler=dropped cache=dxvk321",
                  dxvk, g_nranges);
#endif
#if defined(__ANDROID__) && !defined(ROTTR_DXVK19)
    if (dxvk < 2)
        w64_log_error("[dxvk] dxvk-modern-v2 FAILED com range registration: %d/2 DXVK libraries found; "
                      "guest COM calls into the missing library will not be recognised", dxvk);
#endif
    com_top_init();
    __atomic_store_n(&g_ranges_ready, 1, __ATOMIC_RELEASE);
}
static void range_init(void) { pthread_once(&g_ranges_once, range_init_once); }
/* gfx/dxvk_modern/hp_platform.cpp: register eagerly at DXVK wiring
 * time, so the ranges are in the log before the guest starts. */
void w64_native_ranges_init(void) { range_init(); }
int w64_native_code(uint64_t va)
{
    if (!__atomic_load_n(&g_ranges_ready, __ATOMIC_ACQUIRE)) range_init();
    /* lifted guest code never shares addresses with a host image */
    return w64_ranges_code(g_ranges, g_nranges, va);
}
int w64_native_image(uint64_t va)
{
    if (!__atomic_load_n(&g_ranges_ready, __ATOMIC_ACQUIRE)) range_init();
    return w64_ranges_image(g_ranges, g_nranges, va);
}

/* ---- method address -> kind, filled on first call ---- */
#define KBITS 14
static struct { uint64_t key; int kind; } g_kinds[1 << KBITS];
static pthread_mutex_t g_kmu = PTHREAD_MUTEX_INITIALIZER;
static __thread struct { uint64_t fn; int kind; } t_kcache[512]; /* 64 collided among ~74 hot COM methods */
unsigned long long g_perf_com_fast, g_perf_com_generic;
/* cpu-perf-v2: batch the COM counter per thread instead of a contended
 * atomic RMW on one cacheline per D3D11 call; NK_REG8 was not counted at
 * all in CI #30, so com-fast/f will read higher for the same work. */
static __thread uint32_t t_com_pending;
static int g_com_top = -1;
#define COM_TOP_CAP 512
static struct { uint64_t fn; uint64_t vtbl; unsigned long long count; } g_com_top_tbl[COM_TOP_CAP];
static __thread uint32_t t_ct_tick;

static void com_top_init(void)
{
    const char *e = getenv("W64_COM_TOP");
    __atomic_store_n(&g_com_top, (e && e[0] == '1') ? 1 : 0, __ATOMIC_RELEASE);
}

static void com_top_hit(uint64_t fn, uint64_t self)
{
    if ((++t_ct_tick & 31u) != 0) return;
    uint32_t h = (uint32_t)((fn * 0x9E3779B97F4A7C15ull) >> 55) & (COM_TOP_CAP - 1);
    for (uint32_t k = 0; k < COM_TOP_CAP; k++, h = (h + 1) & (COM_TOP_CAP - 1)) {
        uint64_t cur = __atomic_load_n(&g_com_top_tbl[h].fn, __ATOMIC_ACQUIRE);
        if (cur == fn) {
            __atomic_fetch_add(&g_com_top_tbl[h].count, 32, __ATOMIC_RELAXED);
            return;
        }
        if (!cur) {
            uint64_t zero = 0;
            if (__atomic_compare_exchange_n(&g_com_top_tbl[h].fn, &zero, fn, 0,
                                            __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
                uint64_t vt = (self > 0x10000 && w64_native_image(rd64(self))) ? rd64(self) : 0;
                __atomic_store_n(&g_com_top_tbl[h].vtbl, vt, __ATOMIC_RELEASE);
                __atomic_fetch_add(&g_com_top_tbl[h].count, 32, __ATOMIC_RELAXED);
                return;
            }
            if (zero == fn) {
                __atomic_fetch_add(&g_com_top_tbl[h].count, 32, __ATOMIC_RELAXED);
                return;
            }
        }
    }
}

static int com_top_vtbl_slot(uint64_t vtbl, uint64_t fn)
{
    if (!vtbl) return -1;
    uint64_t img_hi = 0;
    for (int i = 0; i < g_nranges; i++) {
        if (vtbl >= g_ranges[i].img_lo && vtbl < g_ranges[i].img_hi) {
            img_hi = g_ranges[i].img_hi;
            break;
        }
    }
    if (!img_hi) return -1;
    for (int s = 0; s < 160; s++) {
        uint64_t addr = vtbl + (uint64_t)s * 8u;
        if (addr + 8u > img_hi) break;
        if (rd64(addr) == fn) return s;
    }
    return -1;
}

void w64_com_top_report(void)
{
    if (__atomic_load_n(&g_com_top, __ATOMIC_ACQUIRE) < 0) com_top_init();
    if (__atomic_load_n(&g_com_top, __ATOMIC_RELAXED) <= 0) return;
    struct { uint64_t fn, vtbl; unsigned long long c; } top[12];
    memset(top, 0, sizeof top);
    unsigned long long total = 0;
    for (uint32_t i = 0; i < COM_TOP_CAP; i++) {
        unsigned long long c = __atomic_exchange_n(&g_com_top_tbl[i].count, 0, __ATOMIC_RELAXED);
        if (!c) continue;
        uint64_t fn = __atomic_load_n(&g_com_top_tbl[i].fn, __ATOMIC_ACQUIRE);
        uint64_t vt = __atomic_load_n(&g_com_top_tbl[i].vtbl, __ATOMIC_ACQUIRE);
        total += c;
        int pos = -1;
        for (int j = 0; j < 12; j++) {
            if (c > top[j].c) { pos = j; break; }
        }
        if (pos >= 0) {
            for (int j = 11; j > pos; j--) top[j] = top[j - 1];
            top[pos].fn = fn; top[pos].vtbl = vt; top[pos].c = c;
        }
    }
    if (!total) return;
    char line[1024];
    int n = snprintf(line, sizeof line, "[com-top] est calls/window (1/32 sampled, total ~%lluk):",
                     (total + 500) / 1000);
    for (int j = 0; j < 12 && top[j].c && n < (int)sizeof(line) - 96; j++) {
        Dl_info dl;
        memset(&dl, 0, sizeof dl);
        const char *lib = "?";
        unsigned long long off = (unsigned long long)top[j].fn;
        const char *sym = NULL;
        if (dladdr((void *)(uintptr_t)top[j].fn, &dl) && dl.dli_fname) {
            const char *sl = strrchr(dl.dli_fname, '/');
            lib = sl ? sl + 1 : dl.dli_fname;
            off = (unsigned long long)((uintptr_t)top[j].fn - (uintptr_t)dl.dli_fbase);
            sym = dl.dli_sname;
        }
        int slot = com_top_vtbl_slot(top[j].vtbl, top[j].fn);
        if (sym && slot >= 0)
            n += snprintf(line + n, sizeof line - (size_t)n, " %s+0x%llx(s%d:%.40s)~%lluk",
                          lib, off, slot, sym, (top[j].c + 500) / 1000);
        else if (sym)
            n += snprintf(line + n, sizeof line - (size_t)n, " %s+0x%llx(%.40s)~%lluk",
                          lib, off, sym, (top[j].c + 500) / 1000);
        else if (slot >= 0)
            n += snprintf(line + n, sizeof line - (size_t)n, " %s+0x%llx(s%d)~%lluk",
                          lib, off, slot, (top[j].c + 500) / 1000);
        else
            n += snprintf(line + n, sizeof line - (size_t)n, " %s+0x%llx~%lluk",
                          lib, off, (top[j].c + 500) / 1000);
    }
    w64_log_always("%s", line);
}

static inline void com_fast_count(void)
{
    if (++t_com_pending >= 512) {
        t_com_pending = 0;
        __atomic_fetch_add(&g_perf_com_fast, 512, __ATOMIC_RELAXED);
    }
}
static int kind_of(CPU *c, uint64_t fn)
{
    uint32_t ci = (uint32_t)((fn >> 4) ^ (fn >> 13)) & 511u;
    if (__builtin_expect(t_kcache[ci].fn == fn, 1)) return t_kcache[ci].kind;
    uint32_t h = (uint32_t)((fn * 0x9E3779B97F4A7C15ull) >> (64 - KBITS));
    for (uint32_t k = 0; k < (1u << KBITS); k++, h = (h + 1) & ((1u << KBITS) - 1)) {
        uint64_t key = __atomic_load_n(&g_kinds[h].key, __ATOMIC_ACQUIRE);
        if (key == fn) { int kd = g_kinds[h].kind; t_kcache[ci].fn = fn; t_kcache[ci].kind = kd; return kd; }
        if (!key) break;
    }
    /* first call of this method: `this` is the object it is called on */
    int kind = NK_GENERIC;
    void *self = (void *)(uintptr_t)c->rcx;
    if (self && c->rcx > 0x10000 && w64_native_image(rd64(c->rcx))) kind = hp_native_classify(self, fn);
    if (kind <= 0) kind = NK_GENERIC;
    pthread_mutex_lock(&g_kmu);
    h = (uint32_t)((fn * 0x9E3779B97F4A7C15ull) >> (64 - KBITS));
    for (uint32_t k = 0; k < (1u << KBITS); k++, h = (h + 1) & ((1u << KBITS) - 1)) {
        if (g_kinds[h].key == fn) break;
        if (!g_kinds[h].key) {
            g_kinds[h].kind = kind;
            __atomic_store_n(&g_kinds[h].key, fn, __ATOMIC_RELEASE);
            break;
        }
    }
    pthread_mutex_unlock(&g_kmu);
    t_kcache[ci].fn = fn; t_kcache[ci].kind = kind;
    if (kind != NK_GENERIC && w64_trace) w64_log("[native] %#llx kind %d", (unsigned long long)fn, kind);
    return kind;
}

typedef uint64_t (*ncall4_t)(uint64_t, uint64_t, uint64_t, uint64_t);
typedef uint64_t (*ncall8_t)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
typedef uint64_t (*ncall_t)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
                            uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);

/* Zero-copy fast path for hot DXVK COM calls directly on SeCpu.r[16] (NK_REG4 / NK_REG8),
 * avoiding 768-byte SeCpu<->CPU + XMM copy on thousands of per-frame D3D11 calls. */
int w64_native_call_fast_r(uint64_t *r, uint64_t fn)
{
    uint32_t ci = (uint32_t)((fn >> 4) ^ (fn >> 13)) & 511u;
    int kind = 0;
    if (__builtin_expect(fn && t_kcache[ci].fn == fn, 1)) {
        kind = t_kcache[ci].kind;
    } else {
        /* Only miss path needs range validation; a t_kcache hit was already
         * validated when inserted after g_ranges_ready == 1. */
        if (__builtin_expect(!__atomic_load_n(&g_ranges_ready, __ATOMIC_ACQUIRE) ||
                             !w64_ranges_code(g_ranges, g_nranges, fn), 0))
            return 0;
        uint32_t h = (uint32_t)((fn * 0x9E3779B97F4A7C15ull) >> (64 - KBITS));
        for (uint32_t k = 0; k < (1u << KBITS); k++, h = (h + 1) & ((1u << KBITS) - 1)) {
            uint64_t key = __atomic_load_n(&g_kinds[h].key, __ATOMIC_ACQUIRE);
            if (key == fn) { kind = g_kinds[h].kind; t_kcache[ci].fn = fn; t_kcache[ci].kind = kind; break; }
            if (!key) return 0; /* first call of this method: classify on full path */
        }
    }
    if (__builtin_expect(kind == NK_REG4, 1)) {
        com_fast_count();
        if (__builtin_expect(__atomic_load_n(&g_com_top, __ATOMIC_RELAXED) > 0, 0))
            com_top_hit(fn, r[1]);
        r[0] = ((ncall4_t)(uintptr_t)fn)(r[1], r[2], r[8], r[9]);
        r[4] += 8;
        return 1;
    }
    if (__builtin_expect(kind >= NK_SC_FIRST && kind < NK_SC_LAST, 0)) {
        com_fast_count();
        if (__builtin_expect(__atomic_load_n(&g_com_top, __ATOMIC_RELAXED) > 0, 0))
            com_top_hit(fn, r[1]);
        uint64_t sp = r[4];
        uint64_t a4 = (kind == NK_SC_IA_VB || kind >= NK_SC_VS_CB1) ? rd64(sp + 0x28) : 0;
        uint64_t a5 = (kind == NK_SC_IA_VB || kind >= NK_SC_VS_CB1) ? rd64(sp + 0x30) : 0;
        hp_sc_call(kind, (void *)(uintptr_t)r[1], fn, r[2], r[8], r[9], a4, a5);
        r[4] += 8;
        return 1;
    }
    if (__builtin_expect(kind == NK_REG8, 0)) {
        com_fast_count();
        if (__builtin_expect(__atomic_load_n(&g_com_top, __ATOMIC_RELAXED) > 0, 0))
            com_top_hit(fn, r[1]);
        uint64_t sp = r[4];
        r[0] = ((ncall8_t)(uintptr_t)fn)(r[1], r[2], r[8], r[9],
                                         rd64(sp + 0x28), rd64(sp + 0x30), rd64(sp + 0x38), rd64(sp + 0x40));
        r[4] += 8;
        return 1;
    }
    return 0;
}

void w64_native_call(CPU *c, uint64_t fn)
{
    __atomic_fetch_add(&g_perf_com_generic, 1, __ATOMIC_RELAXED);
    if (__builtin_expect(__atomic_load_n(&g_com_top, __ATOMIC_RELAXED) > 0, 0))
        com_top_hit(fn, c->rcx);
    int kind = kind_of(c, fn);
    if (__builtin_expect(kind == NK_REG4, 1)) {
        c->rax = ((ncall4_t)(uintptr_t)fn)(c->rcx, c->rdx, c->r8, c->r9);
        c->rsp += 8;
        return;
    }
    if (__builtin_expect(kind >= NK_SC_FIRST && kind < NK_SC_LAST, 0)) {
        uint64_t sp = c->rsp;
        uint64_t a4 = (kind == NK_SC_IA_VB || kind >= NK_SC_VS_CB1) ? rd64(sp + 0x28) : 0;
        uint64_t a5 = (kind == NK_SC_IA_VB || kind >= NK_SC_VS_CB1) ? rd64(sp + 0x30) : 0;
        hp_sc_call(kind, (void *)(uintptr_t)c->rcx, fn, c->rdx, c->r8, c->r9, a4, a5);
        c->rsp += 8;
        return;
    }
    if (__builtin_expect(kind == NK_REG8, 0)) {
        uint64_t sp = c->rsp;
        c->rax = ((ncall8_t)(uintptr_t)fn)(c->rcx, c->rdx, c->r8, c->r9,
                                           rd64(sp + 0x28), rd64(sp + 0x30), rd64(sp + 0x38), rd64(sp + 0x40));
        c->rsp += 8;
        return;
    }
    switch (kind) {
    case NK_CLEAR_DSV:          /* (this, dsv, UINT flags, FLOAT depth, UINT8 stencil) */
        ((void (*)(void *, void *, uint32_t, float, uint8_t))(uintptr_t)fn)(AP(0), AP(1), AU(2), c->xmm[3].f32[0], (uint8_t)A(4));
        break;
    case NK_SET_MINLOD:         /* (this, resource, FLOAT) */
        ((void (*)(void *, void *, float))(uintptr_t)fn)(AP(0), AP(1), c->xmm[2].f32[0]);
        break;
    case NK_GET_MINLOD: {       /* FLOAT (this, resource) */
        float r = ((float (*)(void *, void *))(uintptr_t)fn)(AP(0), AP(1));
        c->xmm[0].u64[0] = 0; c->xmm[0].u64[1] = 0; c->xmm[0].f32[0] = r;
        break;
    }
    case NK_PRESENT:
    case NK_PRESENT1: {
        int32_t hr = hp_native_present(kind, AP(0), fn, AU(1), AU(2), AP(3));
        /* Gate log: the first Present proves the game got a swap chain and reached its
         * frame loop (vs. hanging in window/device setup). Later presents stay quiet;
         * hp_native_present already logs failures and periodic counts. */
        static int gate;
        if (__atomic_fetch_add(&gate, 1, __ATOMIC_RELAXED) == 0)
            w64_log("[dxgi] Present gate: first Present%s(sync %u, flags %#x) -> %#x",
                    kind == NK_PRESENT1 ? "1" : "", AU(1), AU(2), (uint32_t)hr);
        c->rax = (uint64_t)(uint32_t)hr;
        break;
    }
    /* fix-v1: these were w64_log, i.e. suppressed after first Present (no
     * error keyword) -- exactly when a ResizeBuffers or a recreated chain
     * decides the real render size, so no device log ever proved what
     * resolution the game actually renders at. Always emitted now (a handful
     * per session), requested desc AND the chain's own GetDesc after the
     * call. Log only: no clamp, no desc edit. */
    case NK_CREATE_SC: {        /* (this, device, DXGI_SWAP_CHAIN_DESC*, out) */
        void **out = (void **)AP(3);
        w64_log_error("[dxgi] CreateSwapChain req %ux%u fmt %u, %u buffers, effect %u, flags %#x, windowed %u, hwnd %#llx",
                rd32(A(2)), rd32(A(2) + 4), rd32(A(2) + 16), rd32(A(2) + 40), rd32(A(2) + 64), rd32(A(2) + 68), rd32(A(2) + 56),
                (unsigned long long)rd64(A(2) + 48));
        c->rax = ((ncall_t)(uintptr_t)fn)(A(0), A(1), A(2), A(3), A(4), A(5), A(6), A(7), A(8), A(9), A(10), A(11), A(12), A(13));
        w64_log_error("[dxgi] CreateSwapChain -> %#x", (uint32_t)c->rax);
        if ((int32_t)c->rax >= 0 && out && *out) hp_swapchain_desc_log(*out, "CreateSwapChain");
        break;
    }
    case NK_CREATE_SC_HWND: {   /* (this, device, hwnd, DXGI_SWAP_CHAIN_DESC1*, fullscreen desc*, output, out) */
        void **out = (void **)AP(6);
        w64_log_error("[dxgi] CreateSwapChainForHwnd %#llx: req %ux%u fmt %u, %u buffers, scaling %u, effect %u, flags %#x, fullscreen desc %s windowed %u",
                (unsigned long long)A(2), rd32(A(3)), rd32(A(3) + 4), rd32(A(3) + 8), rd32(A(3) + 24), rd32(A(3) + 28),
                rd32(A(3) + 32), rd32(A(3) + 40), A(4) ? "yes" : "no", A(4) ? rd32(A(4) + 16) : 1);
        c->rax = ((ncall_t)(uintptr_t)fn)(A(0), A(1), A(2), A(3), A(4), A(5), A(6), A(7), A(8), A(9), A(10), A(11), A(12), A(13));
        w64_log_error("[dxgi] CreateSwapChainForHwnd -> %#x", (uint32_t)c->rax);
        if ((int32_t)c->rax >= 0 && out && *out) hp_swapchain_desc_log(*out, "CreateSwapChainForHwnd");
        break;
    }
    case NK_RESIZE_BUFFERS: {   /* (this, count, w, h, fmt, flags) */
        void *self = AP(0);
        w64_log_error("[dxgi] ResizeBuffers req (%u, %ux%u, fmt %u, flags %#x)", AU(1), AU(2), AU(3), AU(4), AU(5));
        c->rax = ((ncall_t)(uintptr_t)fn)(A(0), A(1), A(2), A(3), A(4), A(5), A(6), A(7), A(8), A(9), A(10), A(11), A(12), A(13));
        w64_log_error("[dxgi] ResizeBuffers -> %#x", (uint32_t)c->rax);
        hp_swapchain_desc_log(self, "ResizeBuffers");
        break;
    }
    default:
        if (kind >= 30) {
            uint64_t a[14];
            for (int i = 0; i < 14; i++) a[i] = A(i);
            c->rax = hp_native_trace(kind, fn, a);
            break;
        }
        if (kind >= NK_DESC_FIRST) { c->rax = (uint64_t)(uint32_t)hp_native_desc_call(kind, AP(0), fn, AP(1)); break; }
        c->rax = ((ncall_t)(uintptr_t)fn)(A(0), A(1), A(2), A(3), A(4), A(5), A(6), A(7), A(8), A(9), A(10), A(11), A(12), A(13));
        break;
    }
    c->rsp += 8;
}

/* ---- d3d11.dll / dxgi.dll ---- */
static void D3D11CreateDevice_(CPU *c)
{
    /* (pAdapter, DriverType, Software, Flags, pFeatureLevels, FeatureLevels, SDKVersion,
     *  ppDevice, pFeatureLevel, ppImmediateContext) */
    if (AU(3) & 0x800u /* D3D11_CREATE_DEVICE_VIDEO_SUPPORT */) {
        if (AP(7)) *(void **)AP(7) = NULL;
        if (AP(9)) *(void **)AP(9) = NULL;
        w64_log("[d3d11] D3D11CreateDevice(flags=0x%x VIDEO_SUPPORT) -> DXGI_ERROR_UNSUPPORTED", AU(3));
        RET(0x887A0004u);
    }
    int32_t hr = hp_d3d11_create_device(AP(0), AU(1), AU(3), AP(4), AU(5), AU(6), (void **)AP(7), AP(8), (void **)AP(9));
    /* who creates devices (Unity creates more than one): stay strictly below TEB StackBase */
    extern __thread uint8_t *w64_teb;
    uint64_t stack_top = w64_teb ? rd64((uint64_t)(uintptr_t)w64_teb + 8) : (c->rsp + 0x200);
    uint64_t scan_end = c->rsp + 0x1000;
    if (stack_top > c->rsp && stack_top < scan_end) scan_end = stack_top;
    char who[256]; int n = 0, k = 0;
    who[0] = 0;
    for (uint64_t p = c->rsp; k < 8 && p + 8 <= scan_end; p += 8) {
        uint64_t v = rd64(p);
        w64_module_t *m = w64_module_by_va(v);
        if (m && v > m->base + 0x1000) { n += snprintf(who + n, sizeof who - (size_t)n, " %#llx", (unsigned long long)v); k++; }
    }
    w64_log("[d3d11] device created from%s", who);
    RET((uint32_t)hr);
}
static void com_release(void *o)
{
    if (o) ((uint32_t (*)(void *))((void **)*(void **)o)[2])(o);   /* IUnknown::Release */
}
/* D3D11CreateDeviceAndSwapChain(pAdapter, DriverType, Software, Flags, pFeatureLevels,
 * FeatureLevels, SDKVersion, pSwapChainDesc, ppSwapChain, ppDevice, pFeatureLevel,
 * ppImmediateContext): compose the two calls the game would otherwise make itself -
 * D3D11CreateDevice, then IDXGIFactory::CreateSwapChain(device, desc, ppSwapChain) -
 * instead of failing with E_NOTIMPL, which some titles treat as "no D3D11 at all". */
static void D3D11CreateDeviceAndSwapChain_(CPU *c)
{
    void **pp_sc = (void **)AP(8), **pp_dev = (void **)AP(9), **pp_ctx = (void **)AP(11);
    if (pp_sc) *pp_sc = NULL;
    if (pp_dev) *pp_dev = NULL;
    if (pp_ctx) *pp_ctx = NULL;
    if (!AP(7)) RET(0x80070057u);                                  /* E_INVALIDARG: no swap chain desc */
    if (AU(3) & 0x800u /* D3D11_CREATE_DEVICE_VIDEO_SUPPORT */) {
        w64_log("[d3d11] D3D11CreateDeviceAndSwapChain(flags=0x%x VIDEO_SUPPORT) -> DXGI_ERROR_UNSUPPORTED", AU(3));
        RET(0x887A0004u);
    }
    void *dev = NULL, *ctx = NULL, *sc = NULL, *factory = NULL;
    int32_t hr = hp_d3d11_create_device(AP(0), AU(1), AU(3), AP(4), AU(5), AU(6), &dev, AP(10), &ctx);
    if (hr < 0 || !dev) { com_release(ctx); RET((uint32_t)hr); }
    /* IID_IDXGIFactory {7b7166ec-21c7-44ae-b21a-c9ae321ae369} */
    static const uint8_t iid_factory[16] = { 0xec, 0x66, 0x71, 0x7b, 0xc7, 0x21, 0xae, 0x44,
                                             0xb2, 0x1a, 0xc9, 0xae, 0x32, 0x1a, 0xe3, 0x69 };
    hr = hp_dxgi_create_factory(0, iid_factory, &factory);
    if (hr >= 0 && factory) {
        /* IDXGIFactory vtable: IUnknown 0-2, IDXGIObject 3-6, EnumAdapters 7,
         * MakeWindowAssociation 8, GetWindowAssociation 9, CreateSwapChain 10. */
        typedef int32_t (*create_sc_t)(void *, void *, const void *, void **);
        create_sc_t create_sc = (create_sc_t)((void **)*(void **)factory)[10];
        w64_log_error("[d3d11] D3D11CreateDeviceAndSwapChain: CreateSwapChain req %ux%u fmt %u hwnd %#llx",
                rd32(A(7)), rd32(A(7) + 4), rd32(A(7) + 16), (unsigned long long)rd64(A(7) + 48));
        hr = create_sc(factory, dev, AP(7), &sc);
        if (hr >= 0 && sc) hp_swapchain_desc_log(sc, "D3D11CreateDeviceAndSwapChain");
    }
    com_release(factory);
    if (hr < 0 || !sc) {
        w64_log("[d3d11] D3D11CreateDeviceAndSwapChain -> %#x (no swap chain)", (uint32_t)hr);
        com_release(sc); com_release(ctx); com_release(dev);
        RET(hr < 0 ? (uint32_t)hr : 0x80004005u);                /* E_FAIL */
    }
    if (pp_sc) *pp_sc = sc; else com_release(sc);
    if (pp_dev) *pp_dev = dev; else com_release(dev);
    if (pp_ctx) *pp_ctx = ctx; else com_release(ctx);
    w64_log("[d3d11] D3D11CreateDeviceAndSwapChain -> S_OK (device %p, swap chain %p)", dev, sc);
    RET(0);
}
static void CreateDXGIFactory_(CPU *c) { RET((uint32_t)hp_dxgi_create_factory(0, AP(0), (void **)AP(1))); }
static void CreateDXGIFactory2_(CPU *c) { RET((uint32_t)hp_dxgi_create_factory(AU(0), AP(1), (void **)AP(2))); }
static void DXGIGetDebugInterface1_(CPU *c) { RET(0x80004002u); }      /* E_NOINTERFACE */
static void D3DPerf_(CPU *c) { RET(0); }

/* DXVK waitable objects as guest handles (gfx/dxvk/prepare.py) */
uint64_t w64_sem_create(int32_t initial, int32_t max);
void w64_sem_release(uint64_t h);
void *hp_dxvk_sem_create(uint32_t initial, uint32_t max)
{
    uint64_t h = w64_sem_create((int32_t)initial, (int32_t)max);
    w64_log("[dxgi] frame latency waitable object %#llx (initial %u)", (unsigned long long)h, initial);
    return (void *)(uintptr_t)h;
}
void hp_dxvk_sem_release(void *h) { w64_sem_release((uint64_t)(uintptr_t)h); }
void hp_dxvk_event_set(void *h) { w64_sem_release((uint64_t)(uintptr_t)h); }
void hp_dxvk_handle_close(void *h) { w64_handle_close((uint64_t)(uintptr_t)h); }
/* DXVK also writes every line to stderr itself; on Android that goes
 * nowhere useful, so the runtime (Download) log gets the lines that
 * decide a device test. dxvk-modern-v1: 3.2.1 device compatibility
 * is Logger::info ("Found device:", "  Skipping: <reason>",
 * "Creating device:", driver/feature dump, swapchain properties),
 * so DXVK_LOG_LEVEL=info and those sparse info prefixes are
 * forwarded, plus every warn/error. HP_DXVK_LOG overrides the floor
 * (2 = all info, 3 = warn, 4 = error). */
void hp_dxvk_log(int level, const char *line)
{
#ifdef __ANDROID__
    static int min = -1;
    /* Every 3.2.1 Logger::info site is one-shot init/presenter state
     * (checked: no per-shader or per-draw info), so forward info+. */
#ifdef ROTTR_DXVK19
    /* 1.9: errors only, plus the sparse one-shot lines (as on main). */
    if (min < 0) { const char *e = getenv("HP_DXVK_LOG"); min = e && *e ? atoi(e) : 4; }
    if (level >= min ||
        !strncmp(line, "hp: loaded VkPipelineCache", 26) ||
        !strncmp(line, "hp: DXVK async pipeline compiler", 32) ||
        !strncmp(line, "hp: SetMaximumFrameLatency", 26))
        w64_log_error("[dxvk] %s", line);
#else
    if (min < 0) { const char *e = getenv("HP_DXVK_LOG"); min = e && *e ? atoi(e) : 2; }
    if (level >= min) w64_log_error("[dxvk] %s", line);
#endif
#else
    (void)level; (void)line;
#endif
}

static const w64_export_t d3d_exports[] = {
    { "d3d11.dll", "D3D11CreateDevice", D3D11CreateDevice_ },
    { "d3d11.dll", "D3D11CreateDeviceAndSwapChain", D3D11CreateDeviceAndSwapChain_ },
    { "dxgi.dll", "CreateDXGIFactory", CreateDXGIFactory_ },
    { "dxgi.dll", "CreateDXGIFactory1", CreateDXGIFactory_ },
    { "dxgi.dll", "CreateDXGIFactory2", CreateDXGIFactory2_ },
    { "dxgi.dll", "DXGIGetDebugInterface1", DXGIGetDebugInterface1_ },
    { "d3d9.dll", "D3DPERF_BeginEvent", D3DPerf_ }, { "d3d9.dll", "D3DPERF_EndEvent", D3DPerf_ },
    { 0 }
};
__attribute__((constructor(102))) static void native_call_init(void) { w64_register(d3d_exports); }

/* DXVK (gfx/dxvk/prepare.py): what to do when the game changes render targets.
 *   0 = DXVK's own timer-driven implicit flush, 1 = end the render pass + full barrier,
 *   2 = a submission (Flush). Adreno drivers draw some passes wrongly when several render
 *   passes sharing attachments sit in one command buffer (see trackmania-port-android). */
int hp_rp_mode(void)
{
    static int m = -1;
    if (m < 0) {
        const char *e = getenv("HP_RP_MODE");
        m = e && *e ? atoi(e) : 0;
        w64_log("[d3d11] render-target change: %s", m == 2 ? "flush" : m == 1 ? "barrier" : "DXVK default");
    }
    return m;
}

const char *hp_userdir(void) { return w64_userdir; }
