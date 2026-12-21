// hp_d3d11.cpp - Direct3D 11 + DXGI for the recompiled 64-bit guest, backed by DXVK native.
//
// No wrapper objects: the guest is identity-mapped and receives DXVK's own interface pointers
// (runtime/src/native_call.c forwards its vtable calls). This file creates the device and the
// factory, and knows the handful of methods the generic forwarding cannot call:
//   - float arguments / results (ClearDepthStencilView, Set/GetResourceMinLOD),
//   - DXGI descriptions with WCHAR names (DXVK native: 4-byte wchar_t, Windows: 2 bytes).
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <algorithm>
#include <sys/stat.h>
#ifdef __ANDROID__
#include <dirent.h>
#include <dlfcn.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

#include <d3d11_4.h>
#include <dxgi1_6.h>
#include <atomic>
#include <mutex>
#include <unordered_map>
#include <vector>

extern "C" {
extern char w64_userdir[1024];
void w64_log(const char* fmt, ...);
void w64_log_error(const char* fmt, ...);
void w64_log_always(const char* fmt, ...);
int w64_log_enabled(void);
void w64_com_top_report(void);
void* hp_wsi_host_open(uint32_t w, uint32_t h);
void* hp_wsi_window_handle(void);
void hp_wsi_present_begin(void);
void hp_wsi_present_end(void);
void w64_sem_release(uint64_t h);
int w64_native_image(uint64_t va);   // runtime/src/native_call.c: libmain + DXVK libraries
extern unsigned long long g_perf_hle, g_perf_com_fast, g_perf_com_generic;
}

extern "C" HRESULT WINAPI D3D11CreateDevice(IDXGIAdapter*, D3D_DRIVER_TYPE, HMODULE, UINT,
    const D3D_FEATURE_LEVEL*, UINT, UINT, ID3D11Device**, D3D_FEATURE_LEVEL*, ID3D11DeviceContext**);
extern "C" HRESULT WINAPI CreateDXGIFactory1(REFIID, void**);

namespace {
enum { NK_GENERIC = 1, NK_CLEAR_DSV, NK_SET_MINLOD, NK_GET_MINLOD, NK_PRESENT, NK_PRESENT1, NK_CREATE_SC, NK_CREATE_SC_HWND, NK_RESIZE_BUFFERS, NK_REG4, NK_REG8, NK_DESC_FIRST = 16, NK_ENUM_ADAPTER = 30, NK_ENUM_OUTPUT = 31,
       NK_TR_MAP = 40, NK_TR_UPD, NK_TR_UPD1, NK_TR_DI, NK_TR_D, NK_TR_DII, NK_TR_DIN, NK_TEX2D, NK_TEX1D, NK_TEX3D, NK_BUF,
       NK_SC_FIRST = 60,
       NK_SC_VS_CB = 60, NK_SC_PS_CB, NK_SC_CS_CB,
       NK_SC_GS_CB, NK_SC_HS_CB, NK_SC_DS_CB,
       NK_SC_GS_SH, NK_SC_HS_SH, NK_SC_DS_SH,
       NK_SC_IA_LAYOUT, NK_SC_IA_IB, NK_SC_IA_VB,
       NK_SC_CLEAR, NK_SC_EXEC_CL,
       NK_SC_VS_CB1, NK_SC_PS_CB1, NK_SC_CS_CB1,
       NK_SC_GS_CB1, NK_SC_HS_CB1, NK_SC_DS_CB1,
       NK_SC_CS_UAV,
       NK_SC_DII, NK_SC_PRED,
       NK_SC_LAST };
enum { D_ADAPTER, D_ADAPTER1, D_ADAPTER2, D_ADAPTER3, D_OUTPUT, D_OUTPUT1 };

// vtable index of a virtual method from its pointer-to-member (Itanium C++ ABI; AArch64 uses the
// ARM variant with the virtual flag in the adjustment).
template <class T, class M> int vidx(M T::*pm) {
    struct { uintptr_t ptr; intptr_t adj; } r;
    static_assert(sizeof(pm) == sizeof(r), "pointer to member layout");
    std::memcpy(&r, &pm, sizeof r);
#if defined(__aarch64__) || defined(__arm__)
    return (r.adj & 1) ? int(r.ptr / sizeof(void*)) : -1;
#else
    return (r.ptr & 1) ? int((r.ptr - 1) / sizeof(void*)) : -1;
#endif
}

struct Slot { int idx, kind; };

// Is `self` (exactly) an object of interface T, and fn its method at one of the slots?
template <class T> int probe(void* self, uint64_t fn, const Slot* slots, int n) {
    IUnknown* u = static_cast<IUnknown*>(self);
    void** vt0 = *reinterpret_cast<void***>(self);
    int cand = 0;       // only ask the object (QueryInterface) when fn sits in one of the slots
    // dxvk-modern-v2: a small DXVK vtable (factory) is probed for
    // context-sized slot indexes; never read a slot outside the
    // registered host images, where a shared library's segment
    // may simply end.
    for (int i = 0; i < n; i++)
        if (slots[i].idx >= 0 &&
            w64_native_image(reinterpret_cast<uint64_t>(vt0 + slots[i].idx)) &&
            reinterpret_cast<uint64_t>(vt0[slots[i].idx]) == fn) cand = 1;
    if (!cand) return 0;
    void* p = nullptr;
    if (FAILED(u->QueryInterface(__uuidof(T), &p)) || !p) return 0;
    bool same = p == self;
    static_cast<IUnknown*>(p)->Release();
    if (!same) return 0;
    void** vt = *reinterpret_cast<void***>(self);
    for (int i = 0; i < n; i++)
        if (slots[i].idx >= 0 &&
            w64_native_image(reinterpret_cast<uint64_t>(vt + slots[i].idx)) &&
            reinterpret_cast<uint64_t>(vt[slots[i].idx]) == fn) return slots[i].kind;
    return 0;
}

bool g_logged_slots = false;
}  // namespace

// ---- D3D11 trace (HP_D3DTRACE="first-last" frames): draw parameters and hashes of the data the
// GPU reads, to compare the host (x86-64, lavapipe) with a device draw by draw.
static unsigned long g_frame;
static unsigned g_draw_no;
/* HUD frame stats: real (non-TEST) presents, EMA frame interval, last present time. */
static std::atomic<uint64_t> g_hud_frames{0}, g_hud_interval_us{0}, g_hud_last_ns{0};
static std::atomic<uint64_t> g_hud_cpu_us{0}, g_hud_dxvk_us{0}, g_hud_max_us{0};
static int g_tr_first = -1, g_tr_last = -1;
static bool trace_on() {
    static int on = -1;
    if (on < 0) {
        const char* e = getenv("HP_D3DTRACE");
        on = e && std::sscanf(e, "%d-%d", &g_tr_first, &g_tr_last) == 2;
        if (on) w64_log("[trace] D3D11 trace for frames %d-%d", g_tr_first, g_tr_last);
    }
    return on > 0;
}
static bool tr_now() { return trace_on() && (long)g_frame >= g_tr_first && (long)g_frame <= g_tr_last; }
struct Mem { const uint8_t* p = nullptr; size_t n = 0; std::vector<uint8_t> copy; };
static std::mutex g_tr_mu;
static std::unordered_map<void*, Mem> g_mem;      // buffer -> CPU-side contents
static uint64_t fnv(const void* p, size_t n) {
    const uint8_t* b = static_cast<const uint8_t*>(p);
    uint64_t h = 1469598103934665603ull;
    for (size_t i = 0; i < n; i++) { h ^= b[i]; h *= 1099511628211ull; }
    return h;
}
static size_t buf_size(ID3D11Resource* r) {
    D3D11_RESOURCE_DIMENSION d; r->GetType(&d);
    if (d != D3D11_RESOURCE_DIMENSION_BUFFER) return 0;
    D3D11_BUFFER_DESC bd; static_cast<ID3D11Buffer*>(r)->GetDesc(&bd);
    return bd.ByteWidth;
}
static const uint8_t* mem_of(void* buf, size_t* n) {
    auto it = g_mem.find(buf);
    if (it == g_mem.end()) { *n = 0; return nullptr; }
    *n = it->second.n;
    return it->second.copy.empty() ? it->second.p : it->second.copy.data();
}
static void tr_draw(ID3D11DeviceContext* c, const char* what, UINT count, UINT start, INT base, UINT inst) {
    std::lock_guard<std::mutex> l(g_tr_mu);
    ID3D11Buffer* ib = nullptr; DXGI_FORMAT fmt; UINT ioff = 0;
    c->IAGetIndexBuffer(&ib, &fmt, &ioff);
    ID3D11Buffer* vb[2] = {}; UINT st[2] = {}, vo[2] = {};
    c->IAGetVertexBuffers(0, 2, vb, st, vo);
    char line[1024]; int o = 0;
    o += std::snprintf(line + o, sizeof line - o, "[tr] f%lu d%u %s n=%u s=%u b=%d i=%u", g_frame, g_draw_no, what, count, start, base, inst);
    long lo = 0, hi = -1;
    if (ib && (what[0] == 'I')) {
        size_t n; const uint8_t* m = mem_of(ib, &n);
        UINT isz = fmt == DXGI_FORMAT_R16_UINT ? 2 : 4;
        size_t a = ioff + (size_t)start * isz, len = (size_t)count * isz;
        if (m && a + len <= n) {
            lo = 0x7fffffff; hi = -1;
            for (UINT k = 0; k < count; k++) {
                uint32_t v = isz == 2 ? *reinterpret_cast<const uint16_t*>(m + a + k * 2) : *reinterpret_cast<const uint32_t*>(m + a + k * 4);
                if ((long)v < lo) lo = v; if ((long)v > hi) hi = v;
            }
            o += std::snprintf(line + o, sizeof line - o, " ih=%016llx[%ld..%ld]", (unsigned long long)fnv(m + a, len), lo, hi);
        } else o += std::snprintf(line + o, sizeof line - o, " ih=?");
    } else if (what[0] != 'I') { lo = start; hi = (long)start + count - 1; }
    for (int s = 0; s < 2; s++) {
        if (!vb[s]) continue;
        size_t n; const uint8_t* m = mem_of(vb[s], &n);
        long f = lo + (what[0] == 'I' ? base : 0), t = hi + (what[0] == 'I' ? base : 0);
        size_t a = vo[s] + (size_t)(f < 0 ? 0 : f) * st[s], len = (t >= f) ? (size_t)(t - f + 1) * st[s] : 0;
        if (m && len && a + len <= n) o += std::snprintf(line + o, sizeof line - o, " v%d=%016llx/%u", s, (unsigned long long)fnv(m + a, len), st[s]);
        else o += std::snprintf(line + o, sizeof line - o, " v%d=?/%u", s, st[s]);
    }
    ID3D11DeviceContext1* c1 = nullptr;
    c->QueryInterface(__uuidof(ID3D11DeviceContext1), reinterpret_cast<void**>(&c1));
    for (int stage = 0; stage < 2; stage++) {
        ID3D11Buffer* cb[4] = {}; UINT first[4] = {}, num[4] = {};
        if (c1) { if (stage) c1->PSGetConstantBuffers1(0, 4, cb, first, num); else c1->VSGetConstantBuffers1(0, 4, cb, first, num); }
        for (int k = 0; k < 4; k++) {
            if (!cb[k]) continue;
            size_t n; const uint8_t* m = mem_of(cb[k], &n);
            size_t a = (size_t)first[k] * 16, len = num[k] ? (size_t)num[k] * 16 : n;
            if (m && a < n) { if (a + len > n) len = n - a; o += std::snprintf(line + o, sizeof line - o, " %c%d=%016llx", stage ? 'p' : 'v', k, (unsigned long long)fnv(m + a, len)); }
            else o += std::snprintf(line + o, sizeof line - o, " %c%d=?", stage ? 'p' : 'v', k);
            cb[k]->Release();
        }
    }
    if (c1) c1->Release();
    if (ib) ib->Release();
    for (auto* b : vb) if (b) b->Release();
    w64_log("%s", line);
}

// ---- render target dump (HP_D3DDUMP="frame:first-last" draw numbers within that frame) -------
// After each selected draw the first bound render target is copied to a staging texture and
// written raw to <user dir>/dump/f<frame>_d<draw>.raw (header: w h dxgi-format row-pitch).
extern "C" const char* hp_userdir(void);
static long g_dump_frame = -1, g_dump_a = 0, g_dump_b = -1;
static void dump_rt(ID3D11DeviceContext* c) {
    static int init = 0;
    if (!init) { init = 1; const char* e = getenv("HP_D3DDUMP"); if (e) std::sscanf(e, "%ld:%ld-%ld", &g_dump_frame, &g_dump_a, &g_dump_b); }
    if ((long)g_frame != g_dump_frame || (long)g_draw_no < g_dump_a || (long)g_draw_no > g_dump_b) return;
    ID3D11RenderTargetView* rtv = nullptr;
    c->OMGetRenderTargets(1, &rtv, nullptr);
    if (!rtv) return;
    ID3D11Resource* res = nullptr; rtv->GetResource(&res);
    D3D11_RENDER_TARGET_VIEW_DESC vd; rtv->GetDesc(&vd);
    rtv->Release();
    ID3D11Texture2D* tex = nullptr;
    if (!res || FAILED(res->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&tex)))) { if (res) res->Release(); return; }
    res->Release();
    D3D11_TEXTURE2D_DESC d; tex->GetDesc(&d);
    UINT mip = vd.ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2D ? vd.Texture2D.MipSlice : 0;
    UINT slice = vd.ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2DARRAY ? vd.Texture2DArray.FirstArraySlice : 0;
    D3D11_TEXTURE2D_DESC sd = d;
    sd.Width = std::max(1u, d.Width >> mip); sd.Height = std::max(1u, d.Height >> mip);
    sd.MipLevels = 1; sd.ArraySize = 1; sd.SampleDesc.Count = 1; sd.SampleDesc.Quality = 0;
    sd.Usage = D3D11_USAGE_STAGING; sd.BindFlags = 0; sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ; sd.MiscFlags = 0;
    ID3D11Device* dev = nullptr; c->GetDevice(&dev);
    ID3D11Texture2D* st = nullptr;
    if (dev && d.SampleDesc.Count == 1 && SUCCEEDED(dev->CreateTexture2D(&sd, nullptr, &st))) {
        c->CopySubresourceRegion(st, 0, 0, 0, 0, tex, D3D11CalcSubresource(mip, slice, d.MipLevels), nullptr);
        D3D11_MAPPED_SUBRESOURCE m;
        if (SUCCEEDED(c->Map(st, 0, D3D11_MAP_READ, 0, &m))) {
            char path[1200];
            std::snprintf(path, sizeof path, "%s/dump", hp_userdir());
            mkdir(path, 0777);
            std::snprintf(path, sizeof path, "%s/dump/f%lu_d%03u.raw", hp_userdir(), g_frame, g_draw_no);
            if (FILE* f = std::fopen(path, "wb")) {
                std::fprintf(f, "%u %u %u %u\n", sd.Width, sd.Height, unsigned(d.Format), m.RowPitch);
                std::fwrite(m.pData, 1, (size_t)m.RowPitch * sd.Height, f);
                std::fclose(f);
                w64_log("[trace] dumped draw %u: %ux%u fmt %u (view fmt %u) mip %u slice %u -> %s", g_draw_no, sd.Width, sd.Height,
                        unsigned(d.Format), unsigned(vd.Format), mip, slice, path);
            }
            c->Unmap(st, 0);
        }
        st->Release();
    }
    if (dev) dev->Release();
    tex->Release();
}

// ---- HP_RESLOG: live D3D11 resource memory by kind ---------------------------------------------
// Every created buffer/texture gets a private-data object whose last Release (when DXVK destroys
// the resource) takes its estimated size off again; hp_reslog_report() logs the totals.
enum { RK_TEX, RK_CUBE, RK_RT, RK_DEPTH, RK_UAVTEX, RK_TEX3D, RK_STAGING, RK_DYNAMIC, RK_VB, RK_IB, RK_CB, RK_SBUF, RK_BUF, RK_N };
static const char* const rk_name[RK_N] = { "tex", "cube", "rt", "depth", "uav-tex", "tex3d", "staging", "dynamic", "vb", "ib", "cb", "sbuf", "buf" };
static std::atomic<int64_t> g_rk_bytes[RK_N], g_rk_count[RK_N], g_rk_peak;
static const GUID HP_RES_GUID = { 0x5e7d0001, 0x48b2, 0x4c1e, { 0x9a, 0x51, 0x68, 0x70, 0x2d, 0x72, 0x65, 0x73 } };
struct ResTrack final : public IUnknown {
    std::atomic<ULONG> ref{ 1 }; int kind = 0; int64_t bytes = 0;
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void** p) override { if (p) *p = nullptr; return E_NOINTERFACE; }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++ref; }
    ULONG STDMETHODCALLTYPE Release() override {
        ULONG r = --ref;
        if (!r) { g_rk_bytes[kind] -= bytes; g_rk_count[kind]--; delete this; }
        return r;
    }
};
static uint32_t fmt_bits(DXGI_FORMAT f, bool* bc) {
    *bc = false;
    switch (f) {
    case DXGI_FORMAT_BC1_TYPELESS: case DXGI_FORMAT_BC1_UNORM: case DXGI_FORMAT_BC1_UNORM_SRGB:
    case DXGI_FORMAT_BC4_TYPELESS: case DXGI_FORMAT_BC4_UNORM: case DXGI_FORMAT_BC4_SNORM: *bc = true; return 4;
    case DXGI_FORMAT_BC2_TYPELESS: case DXGI_FORMAT_BC2_UNORM: case DXGI_FORMAT_BC2_UNORM_SRGB:
    case DXGI_FORMAT_BC3_TYPELESS: case DXGI_FORMAT_BC3_UNORM: case DXGI_FORMAT_BC3_UNORM_SRGB:
    case DXGI_FORMAT_BC5_TYPELESS: case DXGI_FORMAT_BC5_UNORM: case DXGI_FORMAT_BC5_SNORM:
    case DXGI_FORMAT_BC6H_TYPELESS: case DXGI_FORMAT_BC6H_UF16: case DXGI_FORMAT_BC6H_SF16:
    case DXGI_FORMAT_BC7_TYPELESS: case DXGI_FORMAT_BC7_UNORM: case DXGI_FORMAT_BC7_UNORM_SRGB: *bc = true; return 8;
    default: break;
    }
    if (f >= DXGI_FORMAT_R32G32B32A32_TYPELESS && f <= DXGI_FORMAT_R32G32B32A32_SINT) return 128;
    if (f >= DXGI_FORMAT_R32G32B32_TYPELESS && f <= DXGI_FORMAT_R32G32B32_SINT) return 96;
    if (f >= DXGI_FORMAT_R16G16B16A16_TYPELESS && f <= DXGI_FORMAT_X32_TYPELESS_G8X24_UINT) return 64;
    if (f >= DXGI_FORMAT_R10G10B10A2_TYPELESS && f <= DXGI_FORMAT_X24_TYPELESS_G8_UINT) return 32;
    if (f >= DXGI_FORMAT_R8G8_TYPELESS && f <= DXGI_FORMAT_R16_SINT) return 16;
    if (f >= DXGI_FORMAT_R8_TYPELESS && f <= DXGI_FORMAT_A8_UNORM) return 8;
    if (f >= DXGI_FORMAT_B5G6R5_UNORM && f <= DXGI_FORMAT_B5G5R5A1_UNORM) return 16;
    return 32;
}
static int64_t tex_bytes(uint32_t w, uint32_t h, uint32_t d, uint32_t mips, uint32_t arr, DXGI_FORMAT f) {
    bool bc; uint32_t bits = fmt_bits(f, &bc);
    if (!mips) { uint32_t m = std::max(w, std::max(h, d)); mips = 1; while (m > 1) { m >>= 1; mips++; } }
    int64_t t = 0;
    for (uint32_t i = 0; i < mips; i++) {
        uint64_t mw = std::max(1u, w >> i), mh = std::max(1u, h >> i), md = std::max(1u, d >> i);
        t += bc ? (int64_t)((mw + 3) / 4 * ((mh + 3) / 4) * bits * 2 * md) : (int64_t)(mw * mh * md * bits / 8);
    }
    return t * arr;
}
extern "C" void hp_reslog_report(void) {
    char line[1024]; int o = 0; int64_t tot = 0;
    for (int k = 0; k < RK_N; k++) {
        int64_t b = g_rk_bytes[k];
        tot += b;
        if (g_rk_count[k]) o += std::snprintf(line + o, sizeof line - o, " %s %lld MB/%lld", rk_name[k], (long long)(b >> 20), (long long)g_rk_count[k].load());
    }
    if (tot > g_rk_peak) g_rk_peak = tot;
    w64_log("[res] live %lld MB (peak %lld):%s", (long long)(tot >> 20), (long long)(g_rk_peak >> 20), line);
}
static void res_track(uint64_t out, int kind, int64_t bytes) {
    auto* r = out ? *reinterpret_cast<ID3D11Resource**>(out) : nullptr;
    if (!r) return;
    g_rk_bytes[kind] += bytes; g_rk_count[kind]++;
    auto* t = new ResTrack; t->kind = kind; t->bytes = bytes;
    r->SetPrivateDataInterface(HP_RES_GUID, t);
    t->Release();
    static std::atomic<unsigned> n{ 0 };
    if (++n % 2000 == 0 || bytes >= (32 << 20)) {
        if (bytes >= (32 << 20)) w64_log("[res] big %s %lld MB", rk_name[kind], (long long)(bytes >> 20));
        hp_reslog_report();
    }
}
static int tex_kind(UINT usage, UINT bind, UINT misc, bool is3d) {
    if (usage == D3D11_USAGE_STAGING) return RK_STAGING;
    if (bind & D3D11_BIND_DEPTH_STENCIL) return RK_DEPTH;
    if (bind & D3D11_BIND_RENDER_TARGET) return RK_RT;
    if (bind & D3D11_BIND_UNORDERED_ACCESS) return RK_UAVTEX;
    if (is3d) return RK_TEX3D;
    if (misc & D3D11_RESOURCE_MISC_TEXTURECUBE) return RK_CUBE;
    if (usage == D3D11_USAGE_DYNAMIC) return RK_DYNAMIC;
    return RK_TEX;
}

using NFn = uint64_t (*)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
extern "C" uint64_t hp_native_trace(int kind, uint64_t fn, const uint64_t* a) {
    auto call = [&]() { return reinterpret_cast<NFn>(fn)(a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7], a[8], a[9], a[10], a[11], a[12], a[13]); };
    auto* c = reinterpret_cast<ID3D11DeviceContext*>(a[0]);
    switch (kind) {
    case NK_ENUM_ADAPTER: {     /* IDXGIFactory::EnumAdapters[1](this, index, out**) */
        uint64_t r = call();
        static unsigned n;
        if (n++ < 40) w64_log("[dxgi] EnumAdapters(%u) -> %#x adapter %p", uint32_t(a[1]), uint32_t(r),
                              (a[2] && uint32_t(r) == 0) ? *reinterpret_cast<void**>(a[2]) : nullptr);
        return r;
    }
    case NK_ENUM_OUTPUT: {      /* IDXGIAdapter::EnumOutputs(this, index, out**) */
        uint64_t r = call();
        static unsigned n;
        if (n++ < 40) w64_log("[dxgi] EnumOutputs(%u) -> %#x output %p", uint32_t(a[1]), uint32_t(r),
                              (a[2] && uint32_t(r) == 0) ? *reinterpret_cast<void**>(a[2]) : nullptr);
        return r;
    }
    case NK_TEX2D: {            // (this, desc*, initial data*, out**): HP_TEXLOG / HP_RESLOG
        auto* d = reinterpret_cast<const D3D11_TEXTURE2D_DESC*>(a[1]);
        static unsigned long n, bytes;
        if (d && d->Width * d->Height >= 512 * 512 && getenv("HP_TEXLOG")) {
            n++; bytes += (unsigned long)d->Width * d->Height * d->ArraySize / 1024;
            if (n <= 60 || n % 100 == 0)
                w64_log("[tex] #%lu %ux%u mips %u arr %u fmt %u bind %#x  (sum ~%lu MB of px)", n, d->Width, d->Height, d->MipLevels,
                        d->ArraySize, unsigned(d->Format), d->BindFlags, bytes / 1024);
        }
        uint64_t r = call();
        if (uint32_t(r) == 0 && d) {
            int k = tex_kind(d->Usage, d->BindFlags, d->MiscFlags, false);
            int64_t b = tex_bytes(d->Width, d->Height, 1, d->MipLevels, d->ArraySize, d->Format) * std::max(1u, d->SampleDesc.Count);
            static int verbose = -1;
            if (verbose < 0) { const char* e = getenv("HP_RESLOG"); verbose = e && atoi(e) >= 2; }
            if (verbose && b >= (2 << 20) && k != RK_TEX)
                w64_log("[res] %s %ux%u mips %u arr %u fmt %u ms %u bind %#x misc %#x: %lld KB", rk_name[k], d->Width, d->Height, d->MipLevels,
                        d->ArraySize, unsigned(d->Format), d->SampleDesc.Count, d->BindFlags, d->MiscFlags, (long long)(b >> 10));
            res_track(a[3], k, b);
        }
        return r;
    }
    case NK_TEX1D: {
        auto* d = reinterpret_cast<const D3D11_TEXTURE1D_DESC*>(a[1]);
        uint64_t r = call();
        if (uint32_t(r) == 0 && d) res_track(a[3], tex_kind(d->Usage, d->BindFlags, d->MiscFlags, false), tex_bytes(d->Width, 1, 1, d->MipLevels, d->ArraySize, d->Format));
        return r;
    }
    case NK_TEX3D: {
        auto* d = reinterpret_cast<const D3D11_TEXTURE3D_DESC*>(a[1]);
        uint64_t r = call();
        if (uint32_t(r) == 0 && d) res_track(a[3], tex_kind(d->Usage, d->BindFlags, d->MiscFlags, true), tex_bytes(d->Width, d->Height, d->Depth, d->MipLevels, 1, d->Format));
        return r;
    }
    case NK_BUF: {
        auto* d = reinterpret_cast<const D3D11_BUFFER_DESC*>(a[1]);
        uint64_t r = call();
        if (uint32_t(r) == 0 && d) {
            int k = d->Usage == D3D11_USAGE_STAGING ? RK_STAGING : (d->BindFlags & D3D11_BIND_VERTEX_BUFFER) ? RK_VB
                  : (d->BindFlags & D3D11_BIND_INDEX_BUFFER) ? RK_IB : (d->BindFlags & D3D11_BIND_CONSTANT_BUFFER) ? RK_CB
                  : (d->MiscFlags & D3D11_RESOURCE_MISC_BUFFER_STRUCTURED) || (d->BindFlags & D3D11_BIND_UNORDERED_ACCESS) ? RK_SBUF : RK_BUF;
            res_track(a[3], k, d->ByteWidth);
        }
        return r;
    }
    case NK_TR_MAP: {           // (this, res, sub, type, flags, D3D11_MAPPED_SUBRESOURCE*)
        uint64_t r = call();
        if (uint32_t(r) == 0 && a[5]) {
            auto* res = reinterpret_cast<ID3D11Resource*>(a[1]);
            size_t n = buf_size(res);
            if (n) { std::lock_guard<std::mutex> l(g_tr_mu); Mem& m = g_mem[res]; m.p = *reinterpret_cast<uint8_t**>(a[5]); m.n = n; m.copy.clear(); }
        }
        return r;
    }
    case NK_TR_UPD: case NK_TR_UPD1: {  // (this, dst, sub, box, src, rowpitch, depthpitch[, flags])
        auto* res = reinterpret_cast<ID3D11Resource*>(a[1]);
        size_t n = buf_size(res);
        if (n && a[4]) {
            std::lock_guard<std::mutex> l(g_tr_mu);
            Mem& m = g_mem[res];
            if (m.copy.size() != n) { m.copy.assign(n, 0); }
            m.n = n; m.p = nullptr;
            const D3D11_BOX* box = reinterpret_cast<const D3D11_BOX*>(a[3]);
            size_t lo = box ? box->left : 0, hi = box ? box->right : n;
            if (hi > n) hi = n;
            if (hi > lo) std::memcpy(m.copy.data() + lo, reinterpret_cast<const void*>(a[4]), hi - lo);
        }
        return call();
    }
    case NK_TR_DI: case NK_TR_D: case NK_TR_DII: case NK_TR_DIN: {
        static unsigned long last_frame;
        if (g_frame != last_frame) { last_frame = g_frame; g_draw_no = 0; }
        g_draw_no++;
        if (tr_now()) {
            if (kind == NK_TR_DI) tr_draw(c, "IDX", uint32_t(a[1]), uint32_t(a[2]), int32_t(a[3]), 1);
            else if (kind == NK_TR_D) tr_draw(c, "DRW", uint32_t(a[1]), uint32_t(a[2]), 0, 1);
            else if (kind == NK_TR_DII) tr_draw(c, "IDXI", uint32_t(a[1]), uint32_t(a[3]), int32_t(a[4]), uint32_t(a[2]));
            else tr_draw(c, "DRWI", uint32_t(a[1]), uint32_t(a[3]), 0, uint32_t(a[2]));
        }
        uint64_t r = call();
        dump_rt(c);
        return r;
    }
    }
    return call();
}

// ---- Immediate-context D3D11 state shadow-cache + lazy GS/HS/DS CB deferral ---------
// [com-top] proved 49.4% of COM calls are *SetConstantBuffers (21.3% to GS/HS/DS
// stages that stay NULL with Tessellation=0) and 10.4% are IA binds.
// Scoped strictly to D3D11_DEVICE_CONTEXT_IMMEDIATE on its single render thread.
namespace sc {
static constexpr int kCbSlots = 14;
static constexpr int kVbSlots = 32;
enum { ST_VS = 0, ST_PS = 1, ST_CS = 2, ST_GS = 3, ST_HS = 4, ST_DS = 5, ST_N = 6 };
struct CbStage {
    ID3D11Buffer* buf[kCbSlots] = { };
    bool          valid[kCbSlots] = { };
    ID3D11Buffer* def_ref[kCbSlots] = { };  // AddRef'd while deferred (GS/HS/DS == NULL)
    bool          dirty[kCbSlots] = { };
    bool          shader_on = false;        // GS/HS/DS only
};
struct State {
    void*              imm_ctx = nullptr;
    int32_t            owner_tid = 0;
    void*              skip_ctx[8] = { };   // known deferred contexts
    int                skip_n = 0;
    CbStage            cb[ST_N];
    uint64_t           orig_set_cb[3] = { }; // GS, HS, DS SetConstantBuffers fn ptrs
    ID3D11InputLayout* ia_layout = nullptr;
    bool               ia_layout_valid = false;
    ID3D11Buffer*      ia_ib = nullptr;
    uint32_t           ia_ib_fmt = 0, ia_ib_off = 0;
    bool               ia_ib_valid = false;
    ID3D11Buffer*      ia_vb[kVbSlots] = { };
    uint32_t           ia_vb_stride[kVbSlots] = { };
    uint32_t           ia_vb_off[kVbSlots] = { };
    bool               ia_vb_valid[kVbSlots] = { };
    // Sparse telemetry (printed every 10 s when w64_log_enabled())
    uint64_t cb_tot = 0, cb_hit = 0, def_hit = 0, def_flush = 0, ia_tot = 0, ia_hit = 0;
    uint64_t cull_draw_skip = 0, cull_pred_skip = 0;
    int      opts_init = 0;
    int      bind_dedup = 1;
    uint32_t cull_min_idx = 0;
    int      cull_skip_pred = 0;
};
static State g;
static thread_local int32_t t_tid = 0;

static inline void ensure_opts() {
    if (__builtin_expect(g.opts_init, 1)) return;
    g.opts_init = 1;
    const char* bd = std::getenv("ROTTR_CULL_BIND_DEDUP");
    if (bd && bd[0] == '0') g.bind_dedup = 0;
    const char* mi = std::getenv("ROTTR_CULL_MIN_IDX");
    if (mi && *mi) {
        int v = std::atoi(mi);
        if (v > 6 && v <= 10000) g.cull_min_idx = (uint32_t)v;
    }
    const char* oc = std::getenv("ROTTR_CULL_OCC");
    if (oc && !std::strcmp(oc, "skip_pred")) g.cull_skip_pred = 1;
}

static inline int32_t cur_tid() {
#ifdef __ANDROID__
    if (__builtin_expect(!t_tid, 0)) t_tid = (int32_t)syscall(__NR_gettid);
    return t_tid;
#else
    return 1;
#endif
}

static inline void release_stage_refs(CbStage& s) {
    for (int i = 0; i < kCbSlots; i++) {
        if (s.def_ref[i]) { s.def_ref[i]->Release(); s.def_ref[i] = nullptr; }
        s.dirty[i] = false;
    }
}

static void invalidate_all(bool clear_shaders) {
    for (int k = 0; k < ST_N; k++) {
        release_stage_refs(g.cb[k]);
        std::memset(g.cb[k].buf, 0, sizeof(g.cb[k].buf));
        std::memset(g.cb[k].valid, 0, sizeof(g.cb[k].valid));
        if (clear_shaders) g.cb[k].shader_on = false;
    }
    g.ia_layout = nullptr; g.ia_layout_valid = false;
    g.ia_ib = nullptr; g.ia_ib_fmt = 0; g.ia_ib_off = 0; g.ia_ib_valid = false;
    std::memset(g.ia_vb, 0, sizeof(g.ia_vb));
    std::memset(g.ia_vb_stride, 0, sizeof(g.ia_vb_stride));
    std::memset(g.ia_vb_off, 0, sizeof(g.ia_vb_off));
    std::memset(g.ia_vb_valid, 0, sizeof(g.ia_vb_valid));
}

static void flush_deferred_stage(void* self, int st_idx) {
    int def_i = st_idx - ST_GS;
    if (def_i < 0 || def_i >= 3) return;
    CbStage& s = g.cb[st_idx];
    uint64_t fn = g.orig_set_cb[def_i];
    if (!fn) { release_stage_refs(s); return; }
    using SetCbFn = void (*)(void*, uint32_t, uint32_t, ID3D11Buffer* const*);
    auto call_cb = reinterpret_cast<SetCbFn>(fn);
    int i = 0;
    while (i < kCbSlots) {
        if (!s.dirty[i]) { i++; continue; }
        int start = i;
        ID3D11Buffer* tmp[kCbSlots];
        int len = 0;
        while (i < kCbSlots && s.dirty[i]) {
            tmp[len++] = s.buf[i];
            i++;
        }
        call_cb(self, (uint32_t)start, (uint32_t)len, tmp);
        g.def_flush++;
    }
    release_stage_refs(s);
}

static bool is_imm(void* self) {
    if (__builtin_expect(self == g.imm_ctx && cur_tid() == g.owner_tid, 1)) return true;
    for (int i = 0; i < g.skip_n; i++) if (g.skip_ctx[i] == self) return false;
    auto* ctx = static_cast<ID3D11DeviceContext*>(self);
    if (ctx->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE) {
        if (g.skip_n < 8) g.skip_ctx[g.skip_n++] = self;
        return false;
    }
    if (!g.imm_ctx) {
        g.imm_ctx = self;
        g.owner_tid = cur_tid();
        return true;
    }
    if (g.imm_ctx != self) {
        // New immediate context created (e.g. teardown/recreate): reset safely.
        invalidate_all(true);
        g.imm_ctx = self;
        g.owner_tid = cur_tid();
        return true;
    }
    // Different thread touched immediate context: bypass shadow cache safely.
    return false;
}

static void log_report_if_due() {
    if (!w64_log_enabled()) return;
    if (g.cb_tot == 0 && g.ia_tot == 0 && g.cull_draw_skip == 0 && g.cull_pred_skip == 0) return;
    w64_log_error("[com-cache] cb-skip=%llu/%llu (def-skip=%llu def-flush=%llu) ia-skip=%llu/%llu draw-cull=%llu pred-skip=%llu",
                  (unsigned long long)g.cb_hit, (unsigned long long)g.cb_tot,
                  (unsigned long long)g.def_hit, (unsigned long long)g.def_flush,
                  (unsigned long long)g.ia_hit, (unsigned long long)g.ia_tot,
                  (unsigned long long)g.cull_draw_skip, (unsigned long long)g.cull_pred_skip);
    g.cb_tot = g.cb_hit = g.def_hit = g.def_flush = g.ia_tot = g.ia_hit = 0;
    g.cull_draw_skip = g.cull_pred_skip = 0;
}
} // namespace sc

extern "C" void hp_sc_call(int kind, void* self, uint64_t fn,
                           uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5) {
    using Fn4 = void (*)(void*, uint64_t, uint64_t, uint64_t);
    using Fn6 = void (*)(void*, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
    using Fn1 = void (*)(void*);
    sc::ensure_opts();
    if (kind == NK_SC_DII) {
        uint32_t idx_cnt = (uint32_t)a1, inst_cnt = (uint32_t)a2;
        if (sc::g.cull_min_idx > 0 && inst_cnt == 1 && idx_cnt > 6 && idx_cnt < sc::g.cull_min_idx) {
            sc::g.cull_draw_skip++;
            return;
        }
        reinterpret_cast<Fn6>(fn)(self, a1, a2, a3, a4, a5);
        return;
    }
    if (kind == NK_SC_PRED) {
        if (sc::g.cull_skip_pred) { sc::g.cull_pred_skip++; return; }
        reinterpret_cast<Fn4>(fn)(self, a1, a2, a3);
        return;
    }
    if (__builtin_expect(!sc::g.bind_dedup || !self || !sc::is_imm(self), 0)) {
        if (kind == NK_SC_IA_VB || kind >= NK_SC_VS_CB1)
            reinterpret_cast<Fn6>(fn)(self, a1, a2, a3, a4, a5);
        else if (kind == NK_SC_CLEAR)
            reinterpret_cast<Fn1>(fn)(self);
        else
            reinterpret_cast<Fn4>(fn)(self, a1, a2, a3);
        return;
    }
    switch (kind) {
    case NK_SC_VS_CB:
    case NK_SC_PS_CB:
    case NK_SC_CS_CB: {
        int st_idx = kind - NK_SC_VS_CB;
        uint32_t start = (uint32_t)a1, num = (uint32_t)a2;
        auto* const* pp = reinterpret_cast<ID3D11Buffer* const*>(a3);
        if (!num) return;
        sc::g.cb_tot++;
        if (pp && start < sc::kCbSlots && num <= sc::kCbSlots - start) {
            sc::CbStage& s = sc::g.cb[st_idx];
            bool same = true;
            for (uint32_t i = 0; i < num; i++) {
                uint32_t sl = start + i;
                if (!s.valid[sl] || s.buf[sl] != pp[i]) { same = false; break; }
            }
            if (same) { sc::g.cb_hit++; return; }
            for (uint32_t i = 0; i < num; i++) {
                s.buf[start + i] = pp[i];
                s.valid[start + i] = true;
            }
        }
        reinterpret_cast<Fn4>(fn)(self, a1, a2, a3);
        return;
    }
    case NK_SC_GS_CB:
    case NK_SC_HS_CB:
    case NK_SC_DS_CB: {
        int st_idx = sc::ST_GS + (kind - NK_SC_GS_CB);
        int def_i = kind - NK_SC_GS_CB;
        if (!sc::g.orig_set_cb[def_i]) sc::g.orig_set_cb[def_i] = fn;
        uint32_t start = (uint32_t)a1, num = (uint32_t)a2;
        auto* const* pp = reinterpret_cast<ID3D11Buffer* const*>(a3);
        if (!num) return;
        sc::g.cb_tot++;
        if (!pp || start >= sc::kCbSlots || num > sc::kCbSlots - start) {
            sc::flush_deferred_stage(self, st_idx);
            reinterpret_cast<Fn4>(fn)(self, a1, a2, a3);
            return;
        }
        sc::CbStage& s = sc::g.cb[st_idx];
        bool same = true;
        for (uint32_t i = 0; i < num; i++) {
            uint32_t sl = start + i;
            if (!s.valid[sl] || s.buf[sl] != pp[i]) { same = false; break; }
        }
        if (same) { sc::g.cb_hit++; return; }
        if (!s.shader_on) {
            for (uint32_t i = 0; i < num; i++) {
                uint32_t sl = start + i;
                ID3D11Buffer* nb = pp[i];
                if (s.valid[sl] && s.buf[sl] == nb) continue;
                if (nb) nb->AddRef();
                if (s.def_ref[sl]) s.def_ref[sl]->Release();
                s.def_ref[sl] = nb;
                s.buf[sl] = nb;
                s.valid[sl] = true;
                s.dirty[sl] = true;
            }
            sc::g.cb_hit++;
            sc::g.def_hit++;
            return;
        }
        for (uint32_t i = 0; i < num; i++) {
            uint32_t sl = start + i;
            s.buf[sl] = pp[i];
            s.valid[sl] = true;
            s.dirty[sl] = false;
        }
        reinterpret_cast<Fn4>(fn)(self, a1, a2, a3);
        return;
    }
    case NK_SC_GS_SH:
    case NK_SC_HS_SH:
    case NK_SC_DS_SH: {
        int st_idx = sc::ST_GS + (kind - NK_SC_GS_SH);
        sc::CbStage& s = sc::g.cb[st_idx];
        if (a1 != 0) {
            if (!s.shader_on) sc::flush_deferred_stage(self, st_idx);
            s.shader_on = true;
        } else {
            s.shader_on = false;
        }
        reinterpret_cast<Fn4>(fn)(self, a1, a2, a3);
        return;
    }
    case NK_SC_IA_LAYOUT: {
        auto* lay = reinterpret_cast<ID3D11InputLayout*>(a1);
        sc::g.ia_tot++;
        if (sc::g.ia_layout_valid && sc::g.ia_layout == lay) { sc::g.ia_hit++; return; }
        sc::g.ia_layout = lay;
        sc::g.ia_layout_valid = true;
        reinterpret_cast<Fn4>(fn)(self, a1, a2, a3);
        return;
    }
    case NK_SC_IA_IB: {
        auto* buf = reinterpret_cast<ID3D11Buffer*>(a1);
        uint32_t fmt = (uint32_t)a2, off = (uint32_t)a3;
        sc::g.ia_tot++;
        if (sc::g.ia_ib_valid && sc::g.ia_ib == buf && sc::g.ia_ib_fmt == fmt && sc::g.ia_ib_off == off) {
            sc::g.ia_hit++;
            return;
        }
        sc::g.ia_ib = buf; sc::g.ia_ib_fmt = fmt; sc::g.ia_ib_off = off; sc::g.ia_ib_valid = true;
        reinterpret_cast<Fn4>(fn)(self, a1, a2, a3);
        return;
    }
    case NK_SC_IA_VB: {
        uint32_t start = (uint32_t)a1, num = (uint32_t)a2;
        auto* const* pp = reinterpret_cast<ID3D11Buffer* const*>(a3);
        auto* const ps = reinterpret_cast<const uint32_t*>(a4);
        auto* const po = reinterpret_cast<const uint32_t*>(a5);
        if (!num) return;
        sc::g.ia_tot++;
        if (pp && ps && po && start < sc::kVbSlots && num <= sc::kVbSlots - start) {
            bool same = true;
            for (uint32_t i = 0; i < num; i++) {
                uint32_t sl = start + i;
                if (!sc::g.ia_vb_valid[sl] || sc::g.ia_vb[sl] != pp[i]
                        || sc::g.ia_vb_stride[sl] != ps[i] || sc::g.ia_vb_off[sl] != po[i]) {
                    same = false; break;
                }
            }
            if (same) { sc::g.ia_hit++; return; }
            for (uint32_t i = 0; i < num; i++) {
                uint32_t sl = start + i;
                sc::g.ia_vb[sl] = pp[i];
                sc::g.ia_vb_stride[sl] = ps[i];
                sc::g.ia_vb_off[sl] = po[i];
                sc::g.ia_vb_valid[sl] = true;
            }
        }
        reinterpret_cast<Fn6>(fn)(self, a1, a2, a3, a4, a5);
        return;
    }
    case NK_SC_CLEAR:
        sc::invalidate_all(true);
        reinterpret_cast<Fn1>(fn)(self);
        return;
    case NK_SC_EXEC_CL:
        sc::invalidate_all(true);
        reinterpret_cast<Fn4>(fn)(self, a1, a2, a3);
        return;
    case NK_SC_VS_CB1:
    case NK_SC_PS_CB1:
    case NK_SC_CS_CB1:
    case NK_SC_GS_CB1:
    case NK_SC_HS_CB1:
    case NK_SC_DS_CB1: {
        int st_idx = kind - NK_SC_VS_CB1;
        uint32_t start = (uint32_t)a1, num = (uint32_t)a2;
        if (st_idx >= sc::ST_GS) sc::flush_deferred_stage(self, st_idx);
        sc::CbStage& s = sc::g.cb[st_idx];
        for (uint32_t i = 0; i < num && start + i < sc::kCbSlots; i++)
            s.valid[start + i] = false;
        reinterpret_cast<Fn6>(fn)(self, a1, a2, a3, a4, a5);
        return;
    }
    case NK_SC_CS_UAV: {
        // Compute-written buffers bound as UAVs can be auto-unbound from IA VB/IB slots by D3D11/DXVK.
        uint32_t num = (uint32_t)a2;
        if (num > 0 && a3 != 0) {
            std::memset(sc::g.ia_vb_valid, 0, sizeof(sc::g.ia_vb_valid));
            sc::g.ia_ib_valid = false;
        }
        reinterpret_cast<Fn6>(fn)(self, a1, a2, a3, a4, a5);
        return;
    }
    default:
        return;
    }
}

extern "C" int hp_native_classify(void* self, uint64_t fn) {
    static const Slot ctx[] = {
        { vidx(&ID3D11DeviceContext::ClearDepthStencilView), NK_CLEAR_DSV },
        { vidx(&ID3D11DeviceContext::SetResourceMinLOD), NK_SET_MINLOD },
        { vidx(&ID3D11DeviceContext::GetResourceMinLOD), NK_GET_MINLOD },
    };
    static const Slot adapter[] = {
        { vidx(&IDXGIAdapter::GetDesc), NK_DESC_FIRST + D_ADAPTER },
        { vidx(&IDXGIAdapter1::GetDesc1), NK_DESC_FIRST + D_ADAPTER1 },
        { vidx(&IDXGIAdapter::EnumOutputs), NK_ENUM_OUTPUT },
        { vidx(&IDXGIAdapter2::GetDesc2), NK_DESC_FIRST + D_ADAPTER2 },
        { vidx(&IDXGIAdapter4::GetDesc3), NK_DESC_FIRST + D_ADAPTER3 },
    };
    static const Slot output[] = {
        { vidx(&IDXGIOutput::GetDesc), NK_DESC_FIRST + D_OUTPUT },
        { vidx(&IDXGIOutput6::GetDesc1), NK_DESC_FIRST + D_OUTPUT1 },
    };
    static const Slot swap[] = {
        { vidx(&IDXGISwapChain::Present), NK_PRESENT },
        { vidx(&IDXGISwapChain1::Present1), NK_PRESENT1 },
        { vidx(&IDXGISwapChain::ResizeBuffers), NK_RESIZE_BUFFERS },
    };
    static const Slot factory[] = {
        { vidx(&IDXGIFactory::CreateSwapChain), NK_CREATE_SC },
        { vidx(&IDXGIFactory2::CreateSwapChainForHwnd), NK_CREATE_SC_HWND },
        { vidx(&IDXGIFactory::EnumAdapters), NK_ENUM_ADAPTER },
        { vidx(&IDXGIFactory1::EnumAdapters1), NK_ENUM_ADAPTER },
    };
    if (!g_logged_slots) {
        g_logged_slots = true;
        w64_log("[d3d11] vtable slots: ClearDSV %d MinLOD %d/%d, adapter desc %d/%d/%d/%d, output desc %d/%d",
                ctx[0].idx, ctx[1].idx, ctx[2].idx, adapter[0].idx, adapter[1].idx, adapter[3].idx, adapter[4].idx,
                output[0].idx, output[1].idx);
    }
    int k;
    if ((k = probe<ID3D11DeviceContext>(self, fn, ctx, 3))) return k;
    if (getenv("HP_TEXLOG") || getenv("HP_RESLOG")) {
        static const Slot dev[] = {
            { vidx(&ID3D11Device::CreateTexture2D), NK_TEX2D }, { vidx(&ID3D11Device::CreateTexture1D), NK_TEX1D },
            { vidx(&ID3D11Device::CreateTexture3D), NK_TEX3D }, { vidx(&ID3D11Device::CreateBuffer), NK_BUF },
        };
        if ((k = probe<ID3D11Device>(self, fn, dev, 4))) return k;
    }
    if (trace_on()) {
        static const Slot tr[] = {
            { vidx(&ID3D11DeviceContext::Map), NK_TR_MAP },
            { vidx(&ID3D11DeviceContext::UpdateSubresource), NK_TR_UPD },
            { vidx(&ID3D11DeviceContext1::UpdateSubresource1), NK_TR_UPD1 },
            { vidx(&ID3D11DeviceContext::DrawIndexed), NK_TR_DI },
            { vidx(&ID3D11DeviceContext::Draw), NK_TR_D },
            { vidx(&ID3D11DeviceContext::DrawIndexedInstanced), NK_TR_DII },
            { vidx(&ID3D11DeviceContext::DrawInstanced), NK_TR_DIN },
        };
        if ((k = probe<ID3D11DeviceContext1>(self, fn, tr, 7))) return k;
    }
    if ((k = probe<IDXGIAdapter4>(self, fn, adapter, 5))) return k;
    if ((k = probe<IDXGIAdapter1>(self, fn, adapter, 3))) return k;
    if ((k = probe<IDXGIOutput6>(self, fn, output, 2))) return k;
    if ((k = probe<IDXGIOutput>(self, fn, output, 1))) return k;
    if ((k = probe<IDXGISwapChain1>(self, fn, swap, 3))) return k;
    if ((k = probe<IDXGISwapChain>(self, fn, swap, 3))) return k;
    if ((k = probe<IDXGIFactory2>(self, fn, factory, 4))) return k;
    if ((k = probe<IDXGIFactory1>(self, fn, factory, 4))) return k;
    if ((k = probe<IDXGIFactory>(self, fn, factory, 3))) return k;
    // Fast register-only dispatch for hot ID3D11DeviceContext1 methods (avoids 10 guest stack reads/call)
    static const Slot ctx_fast[] = {
        { vidx(&ID3D11DeviceContext::VSSetConstantBuffers), NK_SC_VS_CB },
        { vidx(&ID3D11DeviceContext::PSSetShaderResources), NK_REG4 },
        { vidx(&ID3D11DeviceContext::PSSetShader), NK_REG4 },
        { vidx(&ID3D11DeviceContext::PSSetSamplers), NK_REG4 },
        { vidx(&ID3D11DeviceContext::VSSetShader), NK_REG4 },
        { vidx(&ID3D11DeviceContext::DrawIndexed), NK_REG4 },
        { vidx(&ID3D11DeviceContext::Draw), NK_REG4 },
        { vidx(&ID3D11DeviceContext::Unmap), NK_REG4 },
        { vidx(&ID3D11DeviceContext::PSSetConstantBuffers), NK_SC_PS_CB },
        { vidx(&ID3D11DeviceContext::IASetInputLayout), NK_SC_IA_LAYOUT },
        { vidx(&ID3D11DeviceContext::IASetIndexBuffer), NK_SC_IA_IB },
        { vidx(&ID3D11DeviceContext::GSSetConstantBuffers), NK_SC_GS_CB },
        { vidx(&ID3D11DeviceContext::GSSetShader), NK_SC_GS_SH },
        { vidx(&ID3D11DeviceContext::IASetPrimitiveTopology), NK_REG4 },
        { vidx(&ID3D11DeviceContext::VSSetShaderResources), NK_REG4 },
        { vidx(&ID3D11DeviceContext::VSSetSamplers), NK_REG4 },
        { vidx(&ID3D11DeviceContext::OMSetRenderTargets), NK_REG4 },
        { vidx(&ID3D11DeviceContext::OMSetBlendState), NK_REG4 },
        { vidx(&ID3D11DeviceContext::OMSetDepthStencilState), NK_REG4 },
        { vidx(&ID3D11DeviceContext::RSSetState), NK_REG4 },
        { vidx(&ID3D11DeviceContext::RSSetViewports), NK_REG4 },
        { vidx(&ID3D11DeviceContext::RSSetScissorRects), NK_REG4 },
        { vidx(&ID3D11DeviceContext::ClearRenderTargetView), NK_REG4 },
        { vidx(&ID3D11DeviceContext::CopyResource), NK_REG4 },
        { vidx(&ID3D11DeviceContext::Dispatch), NK_REG4 },
        { vidx(&ID3D11DeviceContext::Flush), NK_REG4 },
        { vidx(&ID3D11DeviceContext::CSSetShader), NK_REG4 },
        { vidx(&ID3D11DeviceContext::CSSetShaderResources), NK_REG4 },
        { vidx(&ID3D11DeviceContext::CSSetConstantBuffers), NK_SC_CS_CB },
        { vidx(&ID3D11DeviceContext::CSSetSamplers), NK_REG4 },
        { vidx(&ID3D11DeviceContext::GSSetShaderResources), NK_REG4 },
        { vidx(&ID3D11DeviceContext::GSSetSamplers), NK_REG4 },
        { vidx(&ID3D11DeviceContext::HSSetShader), NK_SC_HS_SH },
        { vidx(&ID3D11DeviceContext::HSSetShaderResources), NK_REG4 },
        { vidx(&ID3D11DeviceContext::HSSetSamplers), NK_REG4 },
        { vidx(&ID3D11DeviceContext::HSSetConstantBuffers), NK_SC_HS_CB },
        { vidx(&ID3D11DeviceContext::DSSetShader), NK_SC_DS_SH },
        { vidx(&ID3D11DeviceContext::DSSetShaderResources), NK_REG4 },
        { vidx(&ID3D11DeviceContext::DSSetSamplers), NK_REG4 },
        { vidx(&ID3D11DeviceContext::DSSetConstantBuffers), NK_SC_DS_CB },
        { vidx(&ID3D11DeviceContext::DrawIndexedInstancedIndirect), NK_REG4 },
        { vidx(&ID3D11DeviceContext::DrawInstancedIndirect), NK_REG4 },
        { vidx(&ID3D11DeviceContext::DispatchIndirect), NK_REG4 },
        { vidx(&ID3D11DeviceContext::FinishCommandList), NK_REG4 },
        { vidx(&ID3D11DeviceContext::ExecuteCommandList), NK_SC_EXEC_CL },
        { vidx(&ID3D11DeviceContext1::DiscardView), NK_REG4 },
        { vidx(&ID3D11DeviceContext1::DiscardResource), NK_REG4 },
        { vidx(&ID3D11DeviceContext::Begin), NK_REG4 },
        { vidx(&ID3D11DeviceContext::End), NK_REG4 },
        { vidx(&ID3D11DeviceContext::ClearUnorderedAccessViewUint), NK_REG4 },
        { vidx(&ID3D11DeviceContext::ClearUnorderedAccessViewFloat), NK_REG4 },
        { vidx(&ID3D11DeviceContext::GenerateMips), NK_REG4 },
        { vidx(&ID3D11DeviceContext::ClearState), NK_SC_CLEAR },
        { vidx(&ID3D11DeviceContext::SetPredication), NK_SC_PRED },
        { vidx(&ID3D11DeviceContext::SOSetTargets), NK_REG4 },
        { vidx(&ID3D11DeviceContext::CopyStructureCount), NK_REG4 },
        { vidx(&ID3D11DeviceContext::Map), NK_REG8 },
        { vidx(&ID3D11DeviceContext::IASetVertexBuffers), NK_SC_IA_VB },
        { vidx(&ID3D11DeviceContext::DrawIndexedInstanced), NK_SC_DII },
        { vidx(&ID3D11DeviceContext::DrawInstanced), NK_REG8 },
        { vidx(&ID3D11DeviceContext::UpdateSubresource), NK_REG8 },
        { vidx(&ID3D11DeviceContext1::UpdateSubresource1), NK_REG8 },
        { vidx(&ID3D11DeviceContext1::VSSetConstantBuffers1), NK_SC_VS_CB1 },
        { vidx(&ID3D11DeviceContext1::PSSetConstantBuffers1), NK_SC_PS_CB1 },
        { vidx(&ID3D11DeviceContext1::CSSetConstantBuffers1), NK_SC_CS_CB1 },
        { vidx(&ID3D11DeviceContext1::GSSetConstantBuffers1), NK_SC_GS_CB1 },
        { vidx(&ID3D11DeviceContext1::HSSetConstantBuffers1), NK_SC_HS_CB1 },
        { vidx(&ID3D11DeviceContext1::DSSetConstantBuffers1), NK_SC_DS_CB1 },
        { vidx(&ID3D11DeviceContext::CSSetUnorderedAccessViews), NK_SC_CS_UAV },
        { vidx(&ID3D11DeviceContext::OMSetRenderTargetsAndUnorderedAccessViews), NK_REG8 },
        { vidx(&ID3D11DeviceContext::GetData), NK_REG8 },
        { vidx(&ID3D11DeviceContext::ResolveSubresource), NK_REG8 },
        { vidx(&ID3D11DeviceContext1::ClearView), NK_REG8 },
    };
    if ((k = probe<ID3D11DeviceContext1>(self, fn, ctx_fast, (int)(sizeof ctx_fast / sizeof ctx_fast[0])))) return k;
    return NK_GENERIC;
}

// GetDesc*(this, out): call with a native-layout struct, convert the name to UTF-16.
extern "C" int32_t hp_native_desc_call(int kind, void* self, uint64_t fn, void* out) {
    alignas(16) uint8_t buf[2048];
    std::memset(buf, 0, sizeof buf);
    using F = HRESULT (*)(void*, void*);
    HRESULT hr = reinterpret_cast<F>(fn)(self, out ? buf : nullptr);
    if (FAILED(hr) || !out) return hr;
    size_t nchars = 0, nsize = 0;
    switch (kind - NK_DESC_FIRST) {
    case D_ADAPTER:  nchars = 128; nsize = sizeof(DXGI_ADAPTER_DESC); break;
    case D_ADAPTER1: nchars = 128; nsize = sizeof(DXGI_ADAPTER_DESC1); break;
    case D_ADAPTER2: nchars = 128; nsize = sizeof(DXGI_ADAPTER_DESC2); break;
    case D_ADAPTER3: nchars = 128; nsize = sizeof(DXGI_ADAPTER_DESC3); break;
    case D_OUTPUT:   nchars = 32;  nsize = sizeof(DXGI_OUTPUT_DESC); break;
    case D_OUTPUT1:  nchars = 32;  nsize = sizeof(DXGI_OUTPUT_DESC1); break;
    default: return hr;
    }
    const WCHAR* name = reinterpret_cast<const WCHAR*>(buf);
    uint16_t* g = static_cast<uint16_t*>(out);
    for (size_t i = 0; i < nchars; i++) g[i] = uint16_t(name[i]);
    std::memcpy(static_cast<uint8_t*>(out) + nchars * 2, buf + nchars * sizeof(WCHAR), nsize - nchars * sizeof(WCHAR));
    /* Adapter diagnostic: DXVK-native's GetAdapterLUID is a stub returning {0,0};
     * titles that match adapters by LUID (or reject a zero LUID as "no adapter")
     * need a stable nonzero one, identical across GetDesc* and D3DKMT. */
    char nm[160]; size_t ni = 0;
    for (size_t i = 0; i < nchars && name[i] && ni + 1 < sizeof nm; i++)
        nm[ni++] = name[i] < 128 ? char(name[i]) : '?';
    nm[ni] = 0;
    static unsigned dn;
    if (kind - NK_DESC_FIRST <= D_ADAPTER3) {
        uint8_t* o = static_cast<uint8_t*>(out);
        uint32_t vendor, device, subsys, rev; uint64_t vram, sysram, shared; uint32_t luid_lo; int32_t luid_hi;
        std::memcpy(&vendor, o + 256, 4); std::memcpy(&device, o + 260, 4);
        std::memcpy(&subsys, o + 264, 4); std::memcpy(&rev, o + 268, 4);
        std::memcpy(&vram, o + 272, 8); std::memcpy(&sysram, o + 280, 8); std::memcpy(&shared, o + 288, 8);
        std::memcpy(&luid_lo, o + 296, 4); std::memcpy(&luid_hi, o + 300, 4);
        if (dn++ < 40)
            w64_log("[dxgi] GetDesc%d '%s' vendor %#x device %#x subsys %#x rev %u vram %lluMB sys %lluMB shared %lluMB luid {%u,%d} -> {%u,1}",
                    kind - NK_DESC_FIRST, nm, vendor, device, subsys, rev,
                    (unsigned long long)(vram >> 20), (unsigned long long)(sysram >> 20),
                    (unsigned long long)(shared >> 20), luid_lo, luid_hi, 0x534f5454u);
        luid_lo = 0x534f5454u; luid_hi = 1;   /* stable nonzero, matches D3DKMT */
        std::memcpy(o + 296, &luid_lo, 4); std::memcpy(o + 300, &luid_hi, 4);
    } else if (dn++ < 40) {
        uint8_t* o = static_cast<uint8_t*>(out);
        int32_t coords[4]; uint32_t attached, rotation;
        std::memcpy(coords, o + 64, 16); std::memcpy(&attached, o + 80, 4); std::memcpy(&rotation, o + 84, 4);
        w64_log("[dxgi] GetOutputDesc%d '%s' rect %d,%d-%d,%d attached %u rotation %u",
                kind - NK_DESC_FIRST - D_OUTPUT, nm, coords[0], coords[1], coords[2], coords[3], attached, rotation);
    }
    return hr;
}

extern "C" int32_t hp_d3d11_create_device(void* adapter, uint32_t driver, uint32_t flags, const void* levels,
                                          uint32_t nlevels, uint32_t sdk, void** device, void* level, void** context) {
#ifdef ROTTR_DXVK19
    if (!getenv("DXVK_STATE_CACHE_PATH") && w64_userdir[0]) setenv("DXVK_STATE_CACHE_PATH", w64_userdir, 0);
#else
    if (!getenv("DXVK_SHADER_CACHE_PATH") && w64_userdir[0]) setenv("DXVK_SHADER_CACHE_PATH", w64_userdir, 0);
#endif
#ifndef __ANDROID__
    // host test: present into an X window (Xvfb), sized like the runtime's screen
    if (!hp_wsi_window_handle()) {
        uint32_t w = 1280, h = 720;
        if (const char* s = getenv("W64_SCREEN")) std::sscanf(s, "%ux%u", &w, &h);
        hp_wsi_host_open(w, h);
    }
#endif
    {   // dxvk-modern-v1, once: cache namespace + log level actually
        // in effect. 3.2.1 has no vk_pipeline.cache and no DXVK_ASYNC
        // (upstream compiler workers); do not log dead knobs.
        static int once;
        if (!once) {
            once = 1;
#ifdef ROTTR_DXVK19
            w64_log_error("[dxvk] dual-dxvk-v1 backend=dxvk-native-1.9 state-cache-path=%s",
                          getenv("DXVK_STATE_CACHE_PATH") ? getenv("DXVK_STATE_CACHE_PATH") : "(unset)");
#else
            w64_log_error("[dxvk] dxvk-modern-v1 DXVK 3.2.1 shader-cache-path=%s DXVK_LOG_LEVEL=%s cutscene=missing gpu-profiler=dropped",
                          getenv("DXVK_SHADER_CACHE_PATH") ? getenv("DXVK_SHADER_CACHE_PATH") : "(unset)",
                          getenv("DXVK_LOG_LEVEL") ? getenv("DXVK_LOG_LEVEL") : "(unset)");
#endif
        }
    }
    flags &= ~uint32_t(D3D11_CREATE_DEVICE_DEBUG);
    {   // dxvk-modern-v3: exact guest arguments, sparse (device
        // creation only). CI #37's failing call was the no-output
        // feature-level probe DXVK answers S_FALSE for; prove the
        // output pointers and requested levels instead of inferring
        // them. Arguments are passed through unchanged.
        char lv[96] = "-";
        if (levels && nlevels) {
            size_t n = 0;
            for (uint32_t i = 0; i < nlevels && i < 8; i++)
                n += size_t(std::snprintf(lv + n, sizeof lv - n, "%s%#x", i ? "," : "",
                                          unsigned(static_cast<const uint32_t*>(levels)[i])));
        }
        w64_log_error("[d3d11] dxvk-modern-v3 create-device adapter=%p driver=%u flags=%#x sdk=%u levels=%u [%s] out-device=%d out-level=%d out-context=%d probe=%d",
                      adapter, driver, flags, sdk, nlevels, lv,
                      device != nullptr, level != nullptr, context != nullptr,
                      !device && !context);
    }
    HRESULT hr = D3D11CreateDevice(static_cast<IDXGIAdapter*>(adapter), D3D_DRIVER_TYPE(driver), nullptr, flags,
                                   static_cast<const D3D_FEATURE_LEVEL*>(levels), nlevels, sdk,
                                   reinterpret_cast<ID3D11Device**>(device), static_cast<D3D_FEATURE_LEVEL*>(level),
                                   reinterpret_cast<ID3D11DeviceContext**>(context));
    unsigned fl = level ? *static_cast<const uint32_t*>(level) : 0;
    if (!fl && device && *device) fl = static_cast<ID3D11Device*>(*device)->GetFeatureLevel();
    w64_log("[d3d11] D3D11CreateDevice(adapter %p, driver %u, flags %#x, %u levels) -> %#x, feature level %#x",
            adapter, driver, flags, nlevels, unsigned(hr), fl);
    if (FAILED(hr))
        w64_log_error("[d3d11] D3D11CreateDevice failed hr=%#x adapter=%p driver=%u flags=%#x levels=%u",
                      unsigned(hr), adapter, driver, flags, nlevels);
    return hr;
}

// fix-v1: the swap chain's OWN desc after create/resize (typed, real DXGI
// headers), always emitted. Requested desc alone never proved what DXVK
// settled on; this is the render size/format/MSAA evidence line. Log only.
extern "C" void hp_swapchain_desc_log(void* sc, const char* when) {
    if (!sc) { w64_log_error("[dxgi] %s actual: no swap chain", when); return; }
    DXGI_SWAP_CHAIN_DESC d{};
    HRESULT hr = static_cast<IDXGISwapChain*>(sc)->GetDesc(&d);
    if (FAILED(hr)) { w64_log_error("[dxgi] %s actual: GetDesc -> %#x", when, unsigned(hr)); return; }
    w64_log_error("[dxgi] %s actual %ux%u fmt %u refresh %u/%u msaa %u/%u usage %#x %u buffers effect %u flags %#x windowed %d",
                  when, d.BufferDesc.Width, d.BufferDesc.Height, unsigned(d.BufferDesc.Format),
                  d.BufferDesc.RefreshRate.Numerator, d.BufferDesc.RefreshRate.Denominator,
                  d.SampleDesc.Count, d.SampleDesc.Quality, unsigned(d.BufferUsage), d.BufferCount,
                  unsigned(d.SwapEffect), d.Flags, int(d.Windowed));
}

static std::mutex g_dxgi_factory_mu;
static IDXGIFactory1* g_dxgi_factory = nullptr;

extern "C" int32_t hp_dxgi_create_factory(uint32_t flags, const void* riid, void** out) {
    if (!riid || !out) return E_INVALIDARG;
    std::lock_guard<std::mutex> lk(g_dxgi_factory_mu);
    if (!g_dxgi_factory) {
        HRESULT hr = CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&g_dxgi_factory));
        w64_log("[dxgi] CreateDXGIFactory(flags %#x) -> %#x %p", flags, unsigned(hr), g_dxgi_factory);
        if (FAILED(hr)) { *out = nullptr; return hr; }
    }
    return g_dxgi_factory->QueryInterface(*static_cast<const IID*>(riid), out);
}

// IDXGISwapChain::Present / IDXGISwapChain1::Present1. Waits while the app has no surface
// (paused), and keeps the frame latency waitable object counting when DXVK skips a present
// (DXGI_STATUS_OCCLUDED, no swap chain): on Windows it is signalled for every Present, and Unity
// waits on it before each frame.
extern "C" void hp_dxvk_save_pipeline_cache(void) __attribute__((weak));
extern "C" unsigned long hp_present_count(void) { return __atomic_load_n(&g_frame, __ATOMIC_RELAXED); }
static std::atomic<uint32_t> g_st_gp_n{0}, g_st_cp_n{0}, g_st_sp_n{0};
static std::atomic<uint64_t> g_st_gp_us{0}, g_st_cp_us{0}, g_st_sp_us{0};
static int stutter_on() {
    static int on = -1;
    if (on < 0) on = getenv("HP_STUTTER") && atoi(getenv("HP_STUTTER")) != 0 ? 1 : 0;
    return on;
}
extern "C" void hp_stutter_add_pipe(int is_compute, uint64_t us) {
    if (!stutter_on()) return;
    if (is_compute) { g_st_cp_n.fetch_add(1, std::memory_order_relaxed); g_st_cp_us.fetch_add(us, std::memory_order_relaxed); }
    else            { g_st_gp_n.fetch_add(1, std::memory_order_relaxed); g_st_gp_us.fetch_add(us, std::memory_order_relaxed); }
}
extern "C" void hp_stutter_add_susp(uint64_t us) {
    if (!stutter_on()) return;
    g_st_sp_n.fetch_add(1, std::memory_order_relaxed);
    g_st_sp_us.fetch_add(us, std::memory_order_relaxed);
}
static uint64_t mono_ns() {
    struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}
static uint64_t mono_us() { return mono_ns() / 1000ull; }
/* Precision monotonic frame pacer driven by W64_FPS_CAP (or HP_FPS_LIMIT override; 0 = uncapped).
 * Prevents 120 Hz MAILBOX displays from spinning menus/loading at 150-300 fps and heating the SoC,
 * and locks 30 FPS mode to exact 33.33 ms intervals (4x divider on 120 Hz, 2x on 60 Hz). */
static int read_fps_cap() {
    static int cap = -2;
    if (cap == -2) {
        const char* ovr = getenv("HP_FPS_LIMIT");
        if (ovr && *ovr) {
            cap = atoi(ovr);
        } else {
            const char* e = getenv("W64_FPS_CAP");
            cap = (e && *e) ? atoi(e) : 0;
        }
        if (cap > 0) w64_log("[dxgi] frame pacer active: %d fps (%.2f ms)", cap, 1000.0 / cap);
    }
    return cap;
}
static bool cpu_gpu_sync_enabled() {
    static int on = -1;
    if (on < 0) {
        const char* e = getenv("ROTTR_CPU_GPU_SYNC");
        on = (e && !strcmp(e, "1")) ? 1 : 0;
    }
    return on != 0;
}
static void pace_frame_if_capped() {
    int cap = read_fps_cap();
    if (cap <= 0) return;
    static uint64_t next_ns = 0;
    const uint64_t period_ns = 1000000000ull / (uint64_t)cap;
    uint64_t now = mono_ns();
    if (next_ns == 0 || now > next_ns + period_ns) {
        next_ns = now + period_ns;
        return;
    }
    if (now < next_ns) {
        if (cap <= 30 || cpu_gpu_sync_enabled()) {
            /* Zero-spin sleep: avoids waking CPU cores into max-clock busy loops. */
            struct timespec ts;
            ts.tv_sec = (time_t)(next_ns / 1000000000ull);
            ts.tv_nsec = (long)(next_ns % 1000000000ull);
            clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, nullptr);
        } else {
            if (next_ns - now > 250000ull) {
                uint64_t wake = next_ns - 150000ull;
                struct timespec ts;
                ts.tv_sec = (time_t)(wake / 1000000000ull);
                ts.tv_nsec = (long)(wake % 1000000000ull);
                clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, nullptr);
            }
            while ((now = mono_ns()) < next_ns) {
#if defined(__aarch64__)
                __asm__ __volatile__("yield" ::: "memory");
#endif
            }
        }
    }
    next_ns += period_ns;
}

#ifdef __ANDROID__
// Opt-in Android ADPF PerformanceHint session (ROTTR_CPU_GPU_SYNC=1).
// Dynamically resolved from libandroid.so for API 29 minSdk compatibility.
// Uses API 35 AWorkDuration / reportActualWorkDuration2 when available (with
// full start-ts + total + cpu + gpu=0 fields to avoid EINVAL), falling back
// automatically to API 33 reportActualWorkDuration if unavailable or rejected.
struct AdpfState {
    bool init_done = false;
    bool use_v2 = false;
    bool v2_checked = false;
    bool threads_rescanned = false;
    uint64_t init_ns = 0;
    int32_t main_tid = 0;
    int32_t render_tid = 0;
    int32_t last_tids[6] = { };
    size_t last_ntids = 0;
    void* lib = nullptr;
    void* session = nullptr;
    void* work_dur = nullptr;
    int (*report_v1)(void*, int64_t) = nullptr;
    int (*report_v2)(void*, void*) = nullptr;
    int (*set_threads)(void*, const int32_t*, size_t) = nullptr;
    void (*close_sess)(void*) = nullptr;
    void (*wd_release)(void*) = nullptr;
    void (*wd_set_start)(void*, int64_t) = nullptr;
    void (*wd_set_total)(void*, int64_t) = nullptr;
    void (*wd_set_cpu)(void*, int64_t) = nullptr;
    void (*wd_set_gpu)(void*, int64_t) = nullptr;
};
static AdpfState g_adpf;
static std::atomic<int32_t> g_adpf_main_tid{0};
static std::atomic<bool> g_adpf_closing{false};
static std::mutex g_adpf_mu;
extern "C" void hp_adpf_register_main_tid(int32_t tid) {
    if (tid > 0) g_adpf_main_tid.store(tid, std::memory_order_release);
}
static size_t adpf_collect_tids(int32_t render_tid, int32_t* out, size_t max_out, bool* found_dxvk) {
    size_t n = 0;
    auto push = [&](int32_t t) {
        if (t <= 0 || n >= max_out) return;
        for (size_t i = 0; i < n; i++) if (out[i] == t) return;
        out[n++] = t;
    };
    push(render_tid);
    push(g_adpf_main_tid.load(std::memory_order_acquire));
    bool got_cs = false, got_sub = false;
    DIR* d = opendir("/proc/self/task");
    if (d) {
        while (dirent* e = readdir(d)) {
            if (e->d_name[0] < '0' || e->d_name[0] > '9') continue;
            int32_t t = (int32_t)std::atoi(e->d_name);
            if (t <= 0) continue;
            char path[64], comm[64];
            std::snprintf(path, sizeof(path), "/proc/self/task/%s/comm", e->d_name);
            FILE* f = std::fopen(path, "r");
            if (!f) continue;
            size_t r = std::fread(comm, 1, sizeof(comm) - 1, f);
            std::fclose(f);
            comm[r] = '\0';
            while (r > 0 && (comm[r - 1] == '\n' || comm[r - 1] == '\r')) comm[--r] = '\0';
            // Strictly match persistent DXVK pipeline threads, never short-lived compiler workers.
            if (!std::strcmp(comm, "dxvk-cs")) { push(t); got_cs = true; }
            else if (!std::strcmp(comm, "dxvk-submit")) { push(t); got_sub = true; }
        }
        closedir(d);
    }
    if (found_dxvk) *found_dxvk = (got_cs && got_sub);
    return n;
}
static void adpf_format_tids(const int32_t* tids, size_t n, char* buf, size_t bsz) {
    size_t o = 0;
    buf[0] = '\0';
    for (size_t i = 0; i < n && o + 14 < bsz; i++)
        o += (size_t)std::snprintf(buf + o, bsz - o, "%s%d", i ? "," : "", (int)tids[i]);
}
static void adpf_teardown() {
    g_adpf_closing.store(true, std::memory_order_release);
    std::lock_guard<std::mutex> lk(g_adpf_mu);
    if (g_adpf.work_dur && g_adpf.wd_release) { g_adpf.wd_release(g_adpf.work_dur); g_adpf.work_dur = nullptr; }
    if (g_adpf.session && g_adpf.close_sess) { g_adpf.close_sess(g_adpf.session); g_adpf.session = nullptr; }
}
static void adpf_report_frame(uint64_t start_ns, uint64_t total_ns, uint64_t active_ns) {
    if (!cpu_gpu_sync_enabled() || g_adpf_closing.load(std::memory_order_acquire)) return;
    std::lock_guard<std::mutex> lk(g_adpf_mu);
    if (g_adpf_closing.load(std::memory_order_acquire)) return;
    if (!g_adpf.init_done) {
        g_adpf.init_done = true;
        g_adpf.init_ns = mono_ns();
        int cap = read_fps_cap();
        if (cap != 30 && cap != 40 && cap != 60 && cap != 90 && cap != 120) {
            w64_log_always("[adpf] session=skipped reason=uncapped cap=%d", cap);
            return;
        }
        int64_t target_ns = 1000000000LL / (int64_t)cap;
        int32_t tid = (int32_t)syscall(__NR_gettid);
        g_adpf.render_tid = tid;
        g_adpf.main_tid = g_adpf_main_tid.load(std::memory_order_acquire);
        g_adpf.lib = dlopen("libandroid.so", RTLD_NOW | RTLD_LOCAL);
        if (!g_adpf.lib) { w64_log_always("[adpf] session=unavail reason=dlopen"); return; }
        using GetMgrFn = void* (*)();
        using CreateFn = void* (*)(void*, const int32_t*, size_t, int64_t);
        auto get_mgr = reinterpret_cast<GetMgrFn>(dlsym(g_adpf.lib, "APerformanceHint_getManager"));
        auto create_sess = reinterpret_cast<CreateFn>(dlsym(g_adpf.lib, "APerformanceHint_createSession"));
        g_adpf.report_v1 = reinterpret_cast<int (*)(void*, int64_t)>(dlsym(g_adpf.lib, "APerformanceHint_reportActualWorkDuration"));
        g_adpf.set_threads = reinterpret_cast<int (*)(void*, const int32_t*, size_t)>(dlsym(g_adpf.lib, "APerformanceHint_setThreads"));
        g_adpf.close_sess = reinterpret_cast<void (*)(void*)>(dlsym(g_adpf.lib, "APerformanceHint_closeSession"));
        if (!get_mgr || !create_sess || !g_adpf.report_v1 || !g_adpf.close_sess) {
            w64_log_always("[adpf] session=unavail reason=symbols-api33");
            return;
        }
        void* mgr = get_mgr();
        if (!mgr) { w64_log_always("[adpf] session=unavail reason=no-manager"); return; }
        int32_t tids[6];
        bool found_dxvk = false;
        size_t ntids = adpf_collect_tids(tid, tids, 6, &found_dxvk);
        g_adpf.session = create_sess(mgr, tids, ntids, target_ns);
        if (!g_adpf.session) { w64_log_always("[adpf] session=unavail reason=create-failed tid=%d", tid); return; }
        std::memcpy(g_adpf.last_tids, tids, ntids * sizeof(int32_t));
        g_adpf.last_ntids = ntids;
        g_adpf.threads_rescanned = found_dxvk;
        using WdCreateFn = void* (*)();
        auto wd_create = reinterpret_cast<WdCreateFn>(dlsym(g_adpf.lib, "AWorkDuration_create"));
        g_adpf.wd_release = reinterpret_cast<void (*)(void*)>(dlsym(g_adpf.lib, "AWorkDuration_release"));
        g_adpf.wd_set_start = reinterpret_cast<void (*)(void*, int64_t)>(dlsym(g_adpf.lib, "AWorkDuration_setWorkPeriodStartTimestampNanos"));
        g_adpf.wd_set_total = reinterpret_cast<void (*)(void*, int64_t)>(dlsym(g_adpf.lib, "AWorkDuration_setActualTotalDurationNanos"));
        g_adpf.wd_set_cpu = reinterpret_cast<void (*)(void*, int64_t)>(dlsym(g_adpf.lib, "AWorkDuration_setActualCpuDurationNanos"));
        g_adpf.wd_set_gpu = reinterpret_cast<void (*)(void*, int64_t)>(dlsym(g_adpf.lib, "AWorkDuration_setActualGpuDurationNanos"));
        g_adpf.report_v2 = reinterpret_cast<int (*)(void*, void*)>(dlsym(g_adpf.lib, "APerformanceHint_reportActualWorkDuration2"));
        if (wd_create && g_adpf.wd_release && g_adpf.wd_set_start && g_adpf.wd_set_total
                && g_adpf.wd_set_cpu && g_adpf.wd_set_gpu && g_adpf.report_v2) {
            g_adpf.work_dur = wd_create();
            if (g_adpf.work_dur) g_adpf.use_v2 = true;
        }
        std::atexit(adpf_teardown);
        char tbuf[96];
        adpf_format_tids(tids, ntids, tbuf, sizeof(tbuf));
        w64_log_always("[adpf] session=ok tids=%zu (%s) cap=%d target-ns=%lld api=%d setThreads=%d",
                       ntids, tbuf, cap, (long long)target_ns, g_adpf.use_v2 ? 35 : 33, g_adpf.set_threads ? 1 : 0);
    }
    if (!g_adpf.session || start_ns == 0 || active_ns == 0 || total_ns == 0) return;
    // One-time rescan after 5 s if dxvk-cs/dxvk-submit were not yet created at first Present.
    if (!g_adpf.threads_rescanned && g_adpf.set_threads && (mono_ns() - g_adpf.init_ns >= 5000000000ull)) {
        g_adpf.threads_rescanned = true;
        int32_t tids[6];
        bool found_dxvk = false;
        size_t ntids = adpf_collect_tids(g_adpf.render_tid, tids, 6, &found_dxvk);
        bool changed = (ntids != g_adpf.last_ntids) ||
                       std::memcmp(tids, g_adpf.last_tids, ntids * sizeof(int32_t)) != 0;
        if (changed && ntids > 0) {
            int rc = g_adpf.set_threads(g_adpf.session, tids, ntids);
            char tbuf[96];
            adpf_format_tids(tids, ntids, tbuf, sizeof(tbuf));
            if (rc == 0) {
                std::memcpy(g_adpf.last_tids, tids, ntids * sizeof(int32_t));
                g_adpf.last_ntids = ntids;
            }
            w64_log_always("[adpf] setThreads rc=%d tids=%zu (%s)", rc, ntids, tbuf);
        }
    }
    if (g_adpf.use_v2 && g_adpf.work_dur) {
        g_adpf.wd_set_start(g_adpf.work_dur, (int64_t)start_ns);
        g_adpf.wd_set_total(g_adpf.work_dur, (int64_t)active_ns);
        g_adpf.wd_set_cpu(g_adpf.work_dur, (int64_t)active_ns);
        g_adpf.wd_set_gpu(g_adpf.work_dur, 0); // 0 = unmeasured (valid per NDK contract)
        int rc = g_adpf.report_v2(g_adpf.session, g_adpf.work_dur);
        if (!g_adpf.v2_checked) {
            g_adpf.v2_checked = true;
            if (rc != 0) {
                w64_log_always("[adpf] reportActualWorkDuration2 rc=%d, falling back to API 33", rc);
                g_adpf.use_v2 = false;
                g_adpf.report_v1(g_adpf.session, (int64_t)active_ns);
            }
        }
    } else if (g_adpf.report_v1) {
        g_adpf.report_v1(g_adpf.session, (int64_t)active_ns);
    }
}
#else
static void adpf_report_frame(uint64_t, uint64_t, uint64_t) {}
#endif
extern "C" uint64_t hp_native_present_count(void) {
    return (uint64_t)__atomic_load_n(&g_frame, __ATOMIC_RELAXED);
}
/* HUD: frames presented, EMA frame interval (us), age of last present (ms, -1 = none yet). */
extern "C" void hp_frame_stats(uint64_t* frames, uint64_t* interval_us, int64_t* age_ms) {
    *frames = g_hud_frames.load(std::memory_order_relaxed);
    *interval_us = g_hud_interval_us.load(std::memory_order_relaxed);
    uint64_t last = g_hud_last_ns.load(std::memory_order_relaxed);
    *age_ms = last ? (int64_t)((mono_ns() - last) / 1000000ull) : -1;
}
/* Extended HUD telemetry (always-on, zero per-frame alloc/lock): EMA cpu-record
 * & dxvk-present wait (us), peak frame time since last poll (us, reset on read),
 * and cumulative COM/HLE call counters. */
extern "C" void hp_frame_stats_ext(uint64_t* cpu_us, uint64_t* dxvk_us, uint64_t* max_us,
                                   uint64_t* com_total, uint64_t* hle_total) {
    *cpu_us = g_hud_cpu_us.load(std::memory_order_relaxed);
    *dxvk_us = g_hud_dxvk_us.load(std::memory_order_relaxed);
    *max_us = g_hud_max_us.exchange(0, std::memory_order_relaxed);
    *com_total = (uint64_t)(__atomic_load_n(&g_perf_com_fast, __ATOMIC_RELAXED)
                          + __atomic_load_n(&g_perf_com_generic, __ATOMIC_RELAXED));
    *hle_total = (uint64_t)__atomic_load_n(&g_perf_hle, __ATOMIC_RELAXED);
}
extern "C" int32_t hp_native_present(int kind, void* self, uint64_t fn, uint32_t sync, uint32_t flags, const void* params) {
    static int sync_ovr = -2;
    if (sync_ovr == -2) { const char* e = getenv("HP_SYNC_INTERVAL"); sync_ovr = e && *e ? atoi(e) : -1; }
    if (sync_ovr >= 0) sync = (uint32_t)sync_ovr;
    int st = stutter_on();
    uint64_t pt0 = st ? mono_us() : 0;
    /* perf-v1: always-on present split, 4 vDSO timestamps per present.
     * dxvk = submit+acquire+frame-latency GPU wait (backpressure);
     * cpu-record = interval - gate - dxvk - pace (guest AOT + HLE + DXVK
     * recording + render-thread waits). One [perf] line per 10 s. */
    uint64_t pf0 = mono_ns();
    hp_wsi_present_begin();
    uint64_t pf1 = mono_ns();
    HRESULT hr;
    if (kind == NK_PRESENT1)
        hr = reinterpret_cast<HRESULT (*)(void*, UINT, UINT, const void*)>(fn)(self, sync, flags, params);
    else
        hr = reinterpret_cast<HRESULT (*)(void*, UINT, UINT)>(fn)(self, sync, flags);
    hp_wsi_present_end();
    uint64_t pf2 = mono_ns();
    if (!(flags & DXGI_PRESENT_TEST)) pace_frame_if_capped();
    uint64_t pf3 = mono_ns();
    if (!(flags & DXGI_PRESENT_TEST)) {
        static uint64_t adpf_prev3 = 0;
        uint64_t gate_ns = pf1 - pf0;
        uint64_t dxvk_ns = pf2 - pf1;
        uint64_t pace_ns = pf3 - pf2;
        if (adpf_prev3 && pf3 > adpf_prev3 && gate_ns <= 50000000ull) {
            uint64_t total_ns = pf3 - adpf_prev3;
            if (total_ns <= 250000000ull && total_ns > gate_ns + pace_ns) {
                adpf_report_frame(adpf_prev3, total_ns, total_ns - gate_ns - pace_ns);
            }
            if (total_ns < 2000000000ull) {
                uint64_t dx_us = dxvk_ns / 1000ull;
                uint64_t cp_us = (total_ns > gate_ns + dxvk_ns + pace_ns)
                    ? (total_ns - gate_ns - dxvk_ns - pace_ns) / 1000ull : 0;
                uint64_t prev_dx = g_hud_dxvk_us.load(std::memory_order_relaxed);
                uint64_t prev_cp = g_hud_cpu_us.load(std::memory_order_relaxed);
                g_hud_dxvk_us.store(prev_dx ? (uint64_t)((int64_t)prev_dx + ((int64_t)dx_us - (int64_t)prev_dx) / 8) : dx_us,
                                    std::memory_order_relaxed);
                g_hud_cpu_us.store(prev_cp ? (uint64_t)((int64_t)prev_cp + ((int64_t)cp_us - (int64_t)prev_cp) / 8) : cp_us,
                                   std::memory_order_relaxed);
                uint64_t ft_us = total_ns / 1000ull;
                uint64_t cur_mx = g_hud_max_us.load(std::memory_order_relaxed);
                while (ft_us > cur_mx && !g_hud_max_us.compare_exchange_weak(cur_mx, ft_us, std::memory_order_relaxed)) {}
            }
        }
        adpf_prev3 = pf3;
    }
    {
        static int com_top_env = -1;
        static uint64_t com_top_last = 0;
        if (com_top_env < 0) {
            const char* e = getenv("W64_COM_TOP");
            com_top_env = (e && e[0] == '1') ? 1 : 0;
        }
        if (__builtin_expect(com_top_env > 0, 0) && pf3 - com_top_last >= 10000000000ull) {
            com_top_last = pf3;
            w64_com_top_report();
        }
    }
    if (w64_log_enabled() && !(flags & DXGI_PRESENT_TEST)) { /* loggers-off-v1: no perf aggregation */
        static uint64_t prev3, win0, s_int, s_gate, s_dxvk, s_pace, m_int, m_dxvk;
        static unsigned frames;
        static uint32_t ring[512];
        static unsigned long long c_hle, c_fast, c_gen;
        if (prev3 && pf3 > prev3) {
            uint64_t in = pf3 - prev3;
            if (in < 2000000000ull) {           /* skip freezes/background */
                if (!win0) { win0 = prev3; c_hle = __atomic_load_n(&g_perf_hle, __ATOMIC_RELAXED);
                             c_fast = __atomic_load_n(&g_perf_com_fast, __ATOMIC_RELAXED);
                             c_gen = __atomic_load_n(&g_perf_com_generic, __ATOMIC_RELAXED); }
                s_int += in; s_gate += pf1 - pf0; s_dxvk += pf2 - pf1; s_pace += pf3 - pf2;
                if (in > m_int) m_int = in;
                if (pf2 - pf1 > m_dxvk) m_dxvk = pf2 - pf1;
                if (frames < 512) ring[frames] = (uint32_t)(in / 1000);
                frames++;
                if (pf3 - win0 >= 10000000000ull && frames >= 10) {
                    unsigned rn = frames < 512 ? frames : 512;
                    uint32_t tmp[512]; std::memcpy(tmp, ring, rn * 4); std::sort(tmp, tmp + rn);
                    double f = frames;
                    w64_log_error("[perf] perf-v1 %.1fs frames=%u fps=%.1f frame avg=%.1f p95=%.1f max=%.1fms | "
                                  "dxvk-present avg=%.1f max=%.1f gate=%.2f pace=%.2f cpu-record avg=%.1fms | "
                                  "hle/f=%.0f com-fast/f=%.0f com-generic/f=%.0f sync=%u",
                                  (pf3 - win0) / 1e9, frames, f / ((pf3 - win0) / 1e9),
                                  s_int / f / 1e6, tmp[(rn * 95) / 100 < rn ? (rn * 95) / 100 : rn - 1] / 1000.0, m_int / 1e6,
                                  s_dxvk / f / 1e6, m_dxvk / 1e6, s_gate / f / 1e6, s_pace / f / 1e6,
                                  (s_int - s_gate - s_dxvk - s_pace) / f / 1e6,
                                  (__atomic_load_n(&g_perf_hle, __ATOMIC_RELAXED) - c_hle) / f,
                                  (__atomic_load_n(&g_perf_com_fast, __ATOMIC_RELAXED) - c_fast) / f,
                                  (__atomic_load_n(&g_perf_com_generic, __ATOMIC_RELAXED) - c_gen) / f, sync);
                    sc::log_report_if_due();
                    win0 = 0; s_int = s_gate = s_dxvk = s_pace = m_int = m_dxvk = 0; frames = 0;
                }
            }
        }
        prev3 = pf3;
    }
    uint64_t pt1 = st ? mono_us() : 0;
    static unsigned long n, bad;
    n++;
    __atomic_store_n(&g_frame, n, __ATOMIC_RELAXED);
    if (!(flags & DXGI_PRESENT_TEST)) {
        uint64_t now_ns = mono_ns();
        uint64_t prev_ns = g_hud_last_ns.exchange(now_ns, std::memory_order_relaxed);
        if (prev_ns && now_ns > prev_ns) {
            uint64_t dt_us = (now_ns - prev_ns) / 1000ull;
            uint64_t ema = g_hud_interval_us.load(std::memory_order_relaxed);
            /* Reset EMA after a stall so frame time reflects current cadence, not the hang. */
            ema = (!ema || dt_us > 500000ull) ? dt_us
                  : (uint64_t)((int64_t)ema + ((int64_t)dt_us - (int64_t)ema) / 8);
            g_hud_interval_us.store(ema, std::memory_order_relaxed);
        }
        g_hud_frames.fetch_add(1, std::memory_order_relaxed);
    }
    if (st && !(flags & DXGI_PRESENT_TEST)) {
        static uint64_t prev_t = 0;
        static float dts[150];
        static int dti = 0;
        static uint32_t bkt[6], w_gp_n, w_cp_n, w_sp_n;
        static uint64_t w_gp_us, w_cp_us, w_sp_us;
        uint32_t gp_n = g_st_gp_n.exchange(0, std::memory_order_relaxed);
        uint64_t gp_us = g_st_gp_us.exchange(0, std::memory_order_relaxed);
        uint32_t cp_n = g_st_cp_n.exchange(0, std::memory_order_relaxed);
        uint64_t cp_us = g_st_cp_us.exchange(0, std::memory_order_relaxed);
        uint32_t sp_n = g_st_sp_n.exchange(0, std::memory_order_relaxed);
        uint64_t sp_us = g_st_sp_us.exchange(0, std::memory_order_relaxed);
        w_gp_n += gp_n; w_gp_us += gp_us; w_cp_n += cp_n; w_cp_us += cp_us; w_sp_n += sp_n; w_sp_us += sp_us;
        if (prev_t) {
            float dt = (float)(pt1 - prev_t) / 1000.0f;
            float pr = (float)(pt1 - pt0) / 1000.0f;
            int bi = dt < 20 ? 0 : dt < 30 ? 1 : dt < 45 ? 2 : dt < 80 ? 3 : dt < 150 ? 4 : 5;
            bkt[bi]++;
            if (dt >= 45.0f) {
                static int spk = 0;
                if (spk++ < 120)
                    w64_log("[spike] f%lu dt=%.1fms pres=%.1fms sync=%u | gp=%u(%.1fms) cp=%u(%.1fms) susp=%u(%.1fms)",
                            n, dt, pr, sync, gp_n, gp_us / 1000.0, cp_n, cp_us / 1000.0, sp_n, sp_us / 1000.0);
            }
            dts[dti++] = dt;
            if (dti == 150) {
                std::sort(dts, dts + 150);
                w64_log("[stutter] 150f sync=%u p50=%.1f p95=%.1f p99=%.1f max=%.1f ms | <20:%u 20-30:%u 30-45:%u 45-80:%u 80-150:%u >150:%u | gp=%u(%.0fms) cp=%u(%.0fms) susp=%u(%.0fms)",
                        sync, dts[75], dts[142], dts[148], dts[149], bkt[0], bkt[1], bkt[2], bkt[3], bkt[4], bkt[5],
                        w_gp_n, w_gp_us / 1000.0, w_cp_n, w_cp_us / 1000.0, w_sp_n, w_sp_us / 1000.0);
                dti = 0; std::memset(bkt, 0, sizeof bkt);
                w_gp_n = w_cp_n = w_sp_n = 0; w_gp_us = w_cp_us = w_sp_us = 0;
            }
        }
        prev_t = pt1;
    }
    if (hr != S_OK && !(flags & DXGI_PRESENT_TEST)) {
        if (bad++ < 20) w64_log("[dxgi] Present #%lu (sync %u flags %#x) -> %#x", n, sync, flags, unsigned(hr));
        IDXGISwapChain2* sc2 = nullptr;
        if (SUCCEEDED(static_cast<IUnknown*>(self)->QueryInterface(__uuidof(IDXGISwapChain2), reinterpret_cast<void**>(&sc2))) && sc2) {
            HANDLE h = sc2->GetFrameLatencyWaitableObject();
            if (h) w64_sem_release(reinterpret_cast<uint64_t>(h));
            sc2->Release();
        }
    }
    /* Always emitted: boot verbose turns off at first Present, which hid
     * both the present count and the old profile auto-Enter pulses in the
     * 2026-12-13 23:49 black-screen log. Sparse (1/100/1000, then ~1/min
     * at 60 fps), so no gameplay cost. */
    { static uint64_t fp0 = 0; if (!fp0) fp0 = mono_ns();
      if (n == 1 || n == 100 || n == 1000 || n % 3600 == 0)
          w64_log_error("[load] %lu presents at +%.1fs since first Present", n, (mono_ns() - fp0) / 1e9); }
    static struct timespec t0;
    if (n % 300 == 1) {
        struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
        if (n > 1) w64_log("[dxgi] %.1f fps", 300.0 / ((t.tv_sec - t0.tv_sec) + (t.tv_nsec - t0.tv_nsec) / 1e9));
        t0 = t;
    }
    return hr;
}
