/*
 * win_more.c - the long tail of Win32 imports Unity/IL2CPP reach: BSTR/VARIANT (oleaut32, used by
 * IL2CPP string marshaling), kernel32 odds and ends, and the libraries that have no counterpart on
 * Android (wave audio devices, HID, SetupAPI, IME, WinHTTP, certificates, adapters) - those report
 * "nothing there" in the way their callers handle.
 */
#define _GNU_SOURCE
#include "w64.h"
#include <pthread.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>

void *w64_local_alloc(size_t n);
const char *w64_getenv(const char *name);

/* ------------------------------------------------------------------ version / DPI */
/* shell32/comctl32 DllGetVersion: Unity refuses to start below shell 5. Report 6.0.19041. */
static void DllGetVersion_(CPU *c)
{
    if (!A(0) || rd32(A(0)) < 20) RET(0x80070057u);
    uint32_t v[4] = { 6, 0, 19041, 2 /* DLLVER_PLATFORM_NT */ };
    memcpy((uint8_t *)AP(0) + 4, v, 16);
    RET(0);
}
/* RTL_OSVERSIONINFOW: Windows 10 22H2 */
static void RtlGetVersion_(CPU *c)
{
    uint8_t *v = AP(0);
    uint32_t sz = rd32(A(0));
    memset(v + 4, 0, sz > 4 ? sz - 4 : 0);
    uint32_t maj = 10, min = 0, build = 19045, plat = 2;
    memcpy(v + 4, &maj, 4); memcpy(v + 8, &min, 4); memcpy(v + 12, &build, 4); memcpy(v + 16, &plat, 4);
    RET(0);
}
static void RtlVerifyVersionInfo_(CPU *c) { RET(0); }   /* STATUS_SUCCESS: we satisfy any minimum */
static void GetDpiForMonitor_(CPU *c)
{
    static int logged;
    if (!logged) { logged = 1; w64_log("[user32] GetDpiForMonitor(type %u) -> 96", AU(1)); }
    if (A(2)) wr32(A(2), 96);
    if (A(3)) wr32(A(3), 96);
    RET(0);
}
static void GetDpiForWindow_(CPU *c) { RET(96); }
static void AppPolicyGetProcessTerminationMethod_(CPU *c) { if (A(1)) wr32(A(1), 0); RET(0); }
static void AppPolicyGetThreadInitializationType_(CPU *c) { if (A(1)) wr32(A(1), 0); RET(0); }
static void SetProcessDpiAwareness_(CPU *c) { RET(0); }
static void Ok1b_(CPU *c) { RET(1); }

/* ------------------------------------------------------------------ BSTR / VARIANT */
/* A BSTR points at the characters; the byte length (excluding the NUL) is the 4 bytes before. */
static uint64_t bstr_alloc(const uint16_t *src, uint32_t nchars)
{
    uint8_t *b = malloc(4 + (size_t)nchars * 2 + 2);
    uint32_t bytes = nchars * 2;
    memcpy(b, &bytes, 4);
    if (src) memcpy(b + 4, src, bytes); else memset(b + 4, 0, bytes);
    b[4 + bytes] = b[5 + bytes] = 0;
    return (uint64_t)(uintptr_t)(b + 4);
}
static void SysAllocString_(CPU *c) { if (!A(0)) RET(0); RET(bstr_alloc(AW(0), (uint32_t)w16len(AW(0)))); }
static void SysAllocStringLen_(CPU *c) { RET(bstr_alloc(A(0) ? AW(0) : NULL, AU(1))); }
static void SysFreeString_(CPU *c) { if (A(0)) free((uint8_t *)AP(0) - 4); RETV(); }
static void SysStringLen_(CPU *c) { RET(A(0) ? rd32(A(0) - 4) / 2 : 0); }
static void VariantInit_(CPU *c) { memset(AP(0), 0, 24); RETV(); }
static void VariantClear_(CPU *c) { if (rd16(A(0)) == 8 /* VT_BSTR */ && rd64(A(0) + 8)) free((uint8_t *)(uintptr_t)rd64(A(0) + 8) - 4); memset(AP(0), 0, 24); RET(0); }
static void OleNotImpl_(CPU *c) { RET(0x80004001u); }
static void OleNull_(CPU *c) { RET(0); }

/* ------------------------------------------------------------------ kernel32 */
static void GetEnvironmentVariableW_(CPU *c)
{
    char *n = w16_to_utf8(AW(0), -1);
    const char *v = w64_getenv(n);
    free(n);
    if (!v) { w64_set_last_error(203); RET(0); }
    int need = utf8_to_w16(v, NULL, 0);
    if (!A(1) || (uint32_t)need > AU(2)) RET((uint32_t)need);
    utf8_to_w16(v, (uint16_t *)AP(1), AI(2));
    RET((uint32_t)need - 1);
}
static void K32GetModuleBaseNameW_(CPU *c)                /* (process, module, buf, cch) */
{
    w64_module_t *m = A(1) ? w64_module_by_base(A(1)) : &g_mods[0];
    const char *n = m ? m->spec->name : "unknown.dll";
    if (!AU(3)) RET(0);
    utf8_to_w16(n, (uint16_t *)AP(2), AI(3));
    RET((uint32_t)strlen(n) < AU(3) ? (uint32_t)strlen(n) : AU(3) - 1);
}
/* PROCESS_MEMORY_COUNTERS: cb, PageFaultCount, PeakWorkingSetSize 8, WorkingSetSize 16, ... PagefileUsage 56 */
static void K32GetProcessMemoryInfo_(CPU *c)
{
    uint8_t *p = AP(1);
    uint32_t cb = AU(2);
    memset(p + 4, 0, cb > 4 ? cb - 4 : 0);
    long pages = 0;
    FILE *f = fopen("/proc/self/statm", "r");
    if (f) { long a, b; if (fscanf(f, "%ld %ld", &a, &b) == 2) pages = b; fclose(f); }
    long ps = sysconf(_SC_PAGESIZE);
    uint64_t rss = (uint64_t)pages * (uint64_t)(ps > 0 ? ps : 4096L);
    if (cb >= 24) { memcpy(p + 8, &rss, 8); memcpy(p + 16, &rss, 8); }
    if (cb >= 72) { memcpy(p + 56, &rss, 8); memcpy(p + 64, &rss, 8); }
    if (cb >= 80) memcpy(p + 72, &rss, 8);                /* PrivateUsage (..._EX) */
    RET(1);
}
static void ReadProcessMemory_(CPU *c)                    /* own process only: a copy */
{
    if (A(1) && A(2)) memcpy(AP(2), AP(1), (size_t)A(3));
    if (w64_arg(c, 4)) wr64(w64_arg(c, 4), A(3));
    RET(1);
}
static void FailInvalidHandle_(CPU *c) { w64_set_last_error(6); RET((uint64_t)-1); }
static void Fail0_(CPU *c) { w64_set_last_error(50); RET(0); }
/* PROC_THREAD_ATTRIBUTE_LIST (crashpad StartHandlerProcess, dynamically
 * resolved): the size query (NULL list) must fail with
 * ERROR_INSUFFICIENT_BUFFER (122) and the required size in *lpSize.
 * Fail0_ set error 50, so crashpad logged "InitializeProcThreadAttributeList
 * (size): Error 50" and gave up on the handler (2026-12-13 23:01 log).
 * Implement the real contract: size query, init (zeroed list + magic),
 * update (accept + store value bytes), delete (no-op). CreateProcess
 * itself is still refused honestly, so no handler process ever spawns. */
#define PTAL_MAGIC 0x5054414cu /* 'PTAL' */
#define PTAL_ENTRY_SIZE 32     /* attribute(8) + size(8) + value ptr(8) + pad(8) */
static void InitProcThreadAttrList_(CPU *c) /* (list, count, flags, &size) */
{
    uint32_t count = AU(1);
    uint64_t need = 16 + (uint64_t)count * PTAL_ENTRY_SIZE;
    if (!A(3)) { w64_set_last_error(87); RET(0); }
    if (!A(0) || rd64(A(3)) < need) {
        wr64(A(3), need);
        w64_set_last_error(122); /* ERROR_INSUFFICIENT_BUFFER */
        RET(0);
    }
    memset(AP(0), 0, (size_t)need);
    wr32(A(0), PTAL_MAGIC); wr32(A(0) + 4, count);
    wr64(A(3), need);
    RET(1);
}
static void UpdateProcThreadAttr_(CPU *c) /* (list, flags, attribute, value, size, prev, &prev_size) */
{
    if (!A(0) || rd32(A(0)) != PTAL_MAGIC) { w64_set_last_error(87); RET(0); }
    uint32_t count = rd32(A(0) + 4);
    for (uint32_t i = 0; i < count; i++) {
        uint64_t e = A(0) + 16 + (uint64_t)i * PTAL_ENTRY_SIZE;
        if (!rd64(e) || rd64(e) == A(2)) {
            wr64(e, A(2)); wr64(e + 8, A(4)); wr64(e + 16, A(3));
            RET(1);
        }
    }
    w64_set_last_error(87); RET(0);
}
static void DeleteProcThreadAttrList_(CPU *c)
{
    if (A(0) && rd32(A(0)) == PTAL_MAGIC) wr32(A(0), 0);
    RETV();
}
static void Ok1_(CPU *c) { RET(1); }
static void CopyFileTime_(CPU *c) { if (A(0) && A(1)) memcpy(AP(1), AP(0), 8); RET(1); }   /* local == UTC here */
static void TzLocalToSystem_(CPU *c) { if (A(1) && A(2)) memcpy(AP(2), AP(1), 16); RET(1); }

/* ------------------------------------------------------------------ libraries with nothing behind them */
static void timeGetTime_(CPU *c) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); RET((uint32_t)(ts.tv_sec * 1000 + ts.tv_nsec / 1000000)); }
static void ret0(CPU *c) { RET(0); }
static void mmsys_err(CPU *c) { RET(2); }                 /* MMSYSERR_BADDEVICEID */
/* GetDeviceCaps: a 96-DPI display of the screen size (physical size in mm to match, so a DPI
 * computed from HORZSIZE comes out as 96 too) */
int w64_user32_mode(int i, int *w, int *h);
static void GetDeviceCaps_(CPU *c)
{
    int i = AI(1), w = 1920, h = 1080, n = 0;
    while (w64_user32_mode(n, &w, &h)) n++;          /* the last mode is the screen */
    if (n) w64_user32_mode(n - 1, &w, &h);
    int r = 0;
    switch (i) {
    case 88: case 90: r = 96; break;                 /* LOGPIXELSX/Y */
    case 12: r = 32; break;                          /* BITSPIXEL */
    case 14: r = 1; break;                           /* PLANES */
    case 116: r = 60; break;                         /* VREFRESH */
    case 8: case 118: r = w; break;                  /* HORZRES, DESKTOPHORZRES */
    case 10: case 117: r = h; break;                 /* VERTRES, DESKTOPVERTRES */
    case 4: r = (int)(w * 25.4 / 96 + 0.5); break;   /* HORZSIZE (mm) */
    case 6: r = (int)(h * 25.4 / 96 + 0.5); break;   /* VERTSIZE (mm) */
    }
    static uint64_t seen;
    if (i < 128 && !(seen >> (i / 2) & 1)) { seen |= 1ull << (i / 2); w64_log("[gdi] GetDeviceCaps(%d) -> %d", i, r); }
    RET(r);
}
static void iphlp_none(CPU *c) { RET(232); }              /* ERROR_NO_DATA */
static void HidD_GetHidGuid_(CPU *c)
{
    /* {4D1E55B2-F16F-11CF-88CB-001111000030}. This registration wins over
     * engine_compat.c's (constructor 102 < 104, first match wins); the old
     * zero GUID made the game enumerate SetupDi with a zero class GUID,
     * get no devices, and conclude no controller/HID exists. */
    static const uint8_t guid[16] = {
        0xb2,0x55,0x1e,0x4d, 0x6f,0xf1, 0xcf,0x11, 0x88,0xcb, 0x00,0x11,0x11,0x00,0x00,0x30
    };
    if (A(0)) memcpy(AP(0), guid, 16);
    RETV();
}
/* an empty device list: Unity re-polls its XInput pads after walking it (a failure skips that) */
static void SetupDiGetClassDevsA_(CPU *c)
{
    /* (guid, enumerator, hwnd, flags): display class/adapter/arrival GUIDs get the
     * fake display set; anything else the empty HID set. Log every query: ROTTR's
     * "No display adapter" check may come through the A variant. */
    static const uint8_t kDisplayGuids[3][16] = {
        { 0x68, 0xe9, 0x36, 0x4d, 0x25, 0xe3, 0xce, 0x11, 0xbf, 0xc1, 0x08, 0x00, 0x2b, 0xe1, 0x03, 0x18 },
        { 0x1d, 0x20, 0x45, 0x5b, 0xf2, 0xf2, 0x3b, 0x4f, 0x85, 0xbb, 0x30, 0xff, 0x1f, 0x95, 0x35, 0x99 },
        { 0x80, 0x51, 0xa0, 0x1c, 0x99, 0xa6, 0x0a, 0x45, 0x9a, 0x0c, 0xde, 0x4f, 0xbe, 0x3d, 0xdd, 0x89 },
    };
    const uint8_t *guid = AP(0);
    static unsigned n;
    if (n++ < 60) {
        if (guid) {
            uint32_t d1; uint16_t d2, d3;
            memcpy(&d1, guid, 4); memcpy(&d2, guid + 4, 2); memcpy(&d3, guid + 6, 2);
            w64_log("[setupdi] GetClassDevsA guid={%08x-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x} enumerator='%s' flags=0x%x from %#llx",
                    d1, d2, d3, guid[8], guid[9], guid[10], guid[11], guid[12], guid[13], guid[14], guid[15],
                    A(1) ? AS(1) : "(null)", AU(3), (unsigned long long)rd64(c->rsp));
        } else w64_log("[setupdi] GetClassDevsA guid=(null) enumerator='%s' flags=0x%x from %#llx",
                       A(1) ? AS(1) : "(null)", AU(3), (unsigned long long)rd64(c->rsp));
    }
    for (int i = 0; i < 3; i++)
        if (guid && memcmp(guid, kDisplayGuids[i], 16) == 0) RET(0x53455401u);
    if (A(1) && (strcasestr(AS(1), "DISPLAY") || strcasestr(AS(1), "PCI"))) RET(0x53455401u);
    if (A(1) && (strcasestr(AS(1), "USB") || strcasestr(AS(1), "HID"))) RET(0x53455402u);
    RET(0x53455403u); /* all present devices (Xbox pad + display), never an invalid set */
}
static void SetupDiEnum_(CPU *c)
{
    /* SetupDiEnumDeviceInfo(hDevInfo, index, pDevInfoData): serve one fake display
     * adapter for the display devinfo set (0x53455401); ROTTR exits with
     * "No display adapter installed" when enumeration is empty. */
    static const uint8_t kDisplayGuid[16] = {
        0x68, 0xe9, 0x36, 0x4d, 0x25, 0xe3, 0xce, 0x11,
        0xbf, 0xc1, 0x08, 0x00, 0x2b, 0xe1, 0x03, 0x18
    };
    static unsigned dn;
    if (dn++ < 60) w64_log("[setupdi] EnumDeviceInfo set=%#llx index=%u from %#llx",
                           (unsigned long long)A(0), AU(1), (unsigned long long)rd64(c->rsp));
    if (A(0) == 0x53455401ull && AU(1) == 0 && A(2)) {
        memcpy((uint8_t *)AP(2) + 4, kDisplayGuid, 16);
        wr32(A(2) + 20, 1);   /* DevInst */
        wr64(A(2) + 24, 0);   /* Reserved */
        RET(1);
    }
    w64_set_last_error(259 /* ERROR_NO_MORE_ITEMS */); RET(0);
}
static void PathCanonicalizeW_(CPU *c) { size_t n = w16len(AW(1)) + 1; memmove(AP(0), AP(1), n * 2); RET(1); }
static void SHFileOperationW_(CPU *c) { RET(1); }         /* non-zero: failed */
static void PropVariantCopy_(CPU *c) { memcpy(AP(0), AP(1), 24); RET(0); }
static void CoGetApartmentType_(CPU *c)
{
    if (A(0)) wr32(A(0), 1); /* APTTYPE_MTA */
    if (A(1)) wr32(A(1), 0); /* APTTYPEQUALIFIER_NONE */
    RET(0);
}

static void GetRestrictedErrorInfo_(CPU *c) { if (A(0)) wr64(A(0), 0); RET(1); } /* S_FALSE */

/* Minimal WinRT HSTRING + Ro* + Windows.Gaming.Input.
 * ROTTR contains Windows.Gaming.Input.Gamepad / RawGameController strings
 * and logs "Could not initialize Windows.Gaming.Input" when activation
 * fails (RoActivateInstance used to return REGDB_E_CLASSNOTREG here), then
 * falls back to dynamically-loaded XInput. Implement the real thing: one
 * original Xbox controller (VID 0x045E/PID 0x028E, "Xbox Controller")
 * backed by the same pad-0 state as XInput (w64_xinput_snapshot), so the
 * touch overlay + hardware pad drive Gamepad, RawGameController and
 * XInput identically. ABI slot order per windows.gaming.input.idl:
 * IInspectable = QI/AddRef/Release/GetIids/GetRuntimeClassName/
 * GetTrustLevel (0-5), then interface methods in IDL order. Vtables are
 * padded with E_NOTIMPL stubs so a QI for an interface we do not model
 * (parameterized IVectorView/IIterable GUIDs, IAgileObject, ...) can be
 * accepted-and-logged instead of failing enumeration. */
typedef struct { uint32_t len; uint32_t flags; const uint16_t *ptr; } w64_hstr_t;
static uint64_t make_hstring(const char *utf8)
{
    uint32_t len = (uint32_t)strlen(utf8);
    w64_hstr_t *h = malloc(sizeof(w64_hstr_t) + ((size_t)len + 1) * 2);
    uint16_t *buf = (uint16_t *)(h + 1);
    for (uint32_t i = 0; i < len; i++) buf[i] = (uint8_t)utf8[i];
    buf[len] = 0;
    h->len = len; h->flags = 1; h->ptr = buf;
    return (uint64_t)(uintptr_t)h;
}
static void hstr_to_utf8(uint64_t hs, char *out, size_t cap)
{
    w64_hstr_t *h = (w64_hstr_t *)(uintptr_t)hs;
    size_t n = 0;
    if (h && h->ptr) {
        n = h->len;
        if (n >= cap) n = cap - 1;
        for (size_t i = 0; i < n; i++) out[i] = h->ptr[i] < 128 ? (char)h->ptr[i] : '?';
    }
    out[n] = 0;
}

typedef struct { uint32_t d1; uint16_t d2, d3; uint8_t d4[8]; } wgi_guid_t;
static const wgi_guid_t IID_IUnknown_ = { 0x00000000, 0x0000, 0x0000, { 0xC0,0,0,0,0,0,0,0x46 } };
static const wgi_guid_t IID_IInspectable_ = { 0xAF86E2E0, 0xB12D, 0x4C6A, { 0x9C,0x5A,0xD7,0xAA,0x65,0x10,0x1E,0x90 } };
static const wgi_guid_t IID_IActivationFactory_ = { 0x00000035, 0x0000, 0x0000, { 0xC0,0,0,0,0,0,0,0x46 } };
static const wgi_guid_t IID_IGamepad_ = { 0xBC7BB43C, 0x0A69, 0x3903, { 0x9E,0x9D,0xA5,0x0F,0x86,0xA4,0x5D,0xE5 } };
static const wgi_guid_t IID_IGamepad2_ = { 0x3C1689BD, 0x5915, 0x4245, { 0xB0,0xC0,0xC8,0x9F,0xAE,0x03,0x08,0xFF } };
static const wgi_guid_t IID_IGameController_ = { 0x1BAF6522, 0x5F64, 0x42C5, { 0x82,0x67,0xB9,0xFE,0x22,0x15,0xBF,0xBD } };
static const wgi_guid_t IID_IGameControllerBatteryInfo_ = { 0xDCECC681, 0x3963, 0x4DA6, { 0x95,0x5D,0x55,0x3F,0x3B,0x6F,0x61,0x61 } };
static const wgi_guid_t IID_IGamepadStatics_ = { 0x8BBCE529, 0xD49C, 0x39E9, { 0x95,0x60,0xE4,0x7D,0xDE,0x96,0xB7,0xC8 } };
static const wgi_guid_t IID_IGamepadStatics2_ = { 0x42676DC5, 0x0856, 0x47C4, { 0x92,0x13,0xB3,0x95,0x50,0x4C,0x3A,0x3C } };
static const wgi_guid_t IID_IRawGameController_ = { 0x7CAD6D91, 0xA7E1, 0x4F71, { 0x9A,0x78,0x33,0xE9,0xC5,0xDF,0xEA,0x62 } };
static const wgi_guid_t IID_IRawGameController2_ = { 0x43C0C035, 0xBB73, 0x4756, { 0xA7,0x87,0x3E,0xD6,0xBE,0xA6,0x17,0xBD } };
static const wgi_guid_t IID_IRawGameControllerStatics_ = { 0xEB8D0792, 0xE95A, 0x4B19, { 0xAF,0xC7,0x0A,0x59,0xF8,0xBF,0x75,0x9E } };
static int guid_eq(const void *g, const wgi_guid_t *want) { return g && memcmp(g, want, 16) == 0; }
static void guid_str(const void *g, char *out, size_t cap)
{
    if (!g) { snprintf(out, cap, "(null)"); return; }
    const uint8_t *b = (const uint8_t *)g;
    uint32_t d1; uint16_t d2, d3;
    memcpy(&d1, b, 4); memcpy(&d2, b + 4, 2); memcpy(&d3, b + 6, 2);
    snprintf(out, cap, "{%08x-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x}",
             d1, d2, d3, b[8], b[9], b[10], b[11], b[12], b[13], b[14], b[15]);
}

enum { K_GP_STATICS, K_RAW_STATICS, K_GAMEPAD, K_RAW, K_VECTOR, K_ITERATOR };
enum { ITEM_GAMEPAD, ITEM_RAW, ITEM_NONE };
struct wgi_obj;
typedef struct { uint64_t vtbl; struct wgi_obj *self; } wgi_iface_t;
typedef struct wgi_obj {
    wgi_iface_t ifaces[6];
    int32_t refs;
    int immortal, kind, item, pos;
    double vibration[4];
} wgi_obj_t;
static const char *wgi_kind_name(wgi_obj_t *o)
{
    if (!o) return "(null)";
    switch (o->kind) {
    case K_GP_STATICS: return "GamepadStatics";
    case K_RAW_STATICS: return "RawGameControllerStatics";
    case K_GAMEPAD: return "Gamepad";
    case K_RAW: return "RawGameController";
    case K_VECTOR: return o->item == ITEM_RAW ? "IVectorView<RawGameController>" :
                            o->item == ITEM_GAMEPAD ? "IVectorView<Gamepad>" : "IVectorView<empty>";
    default: return "IIterator";
    }
}
static const char *wgi_class_name(wgi_obj_t *o)
{
    if (!o) return "Windows.Gaming.Input.Gamepad";
    if (o->kind == K_RAW || o->kind == K_RAW_STATICS) return "Windows.Gaming.Input.RawGameController";
    if (o->kind == K_VECTOR || o->kind == K_ITERATOR)
        return o->item == ITEM_RAW ? "Windows.Foundation.Collections.IVectorView`1<Windows.Gaming.Input.RawGameController>"
                                   : "Windows.Foundation.Collections.IVectorView`1<Windows.Gaming.Input.Gamepad>";
    return "Windows.Gaming.Input.Gamepad";
}
static wgi_obj_t *wgi_self(CPU *c)
{
    wgi_iface_t *i = (wgi_iface_t *)AP(0);
    return i ? i->self : NULL;
}
static void wgi_addref_obj(wgi_obj_t *o) { if (o) __atomic_add_fetch(&o->refs, 1, __ATOMIC_RELAXED); }

static uint64_t vt_gp_statics[48], vt_gp_statics2[48], vt_raw_statics[48], vt_factory[48];
static uint64_t vt_gamepad[48], vt_gamepad2[48], vt_raw[48], vt_raw2[48];
static uint64_t vt_controller[48], vt_battery[48], vt_vector[48], vt_iterable[48], vt_iterator[48];
static wgi_obj_t *g_gp_statics, *g_raw_statics, *g_gamepad, *g_raw;
static wgi_obj_t *g_vec_gamepad, *g_vec_raw, *g_vec_empty;
static pthread_once_t g_wgi_once = PTHREAD_ONCE_INIT;

static wgi_obj_t *wgi_new_obj(int kind, int item, int immortal)
{
    wgi_obj_t *o = (wgi_obj_t *)calloc(1, sizeof(*o));
    o->refs = 1; o->immortal = immortal; o->kind = kind; o->item = item;
    uint64_t *vts[6] = { 0 };
    switch (kind) {
    case K_GP_STATICS: vts[0] = vt_gp_statics; vts[1] = vt_gp_statics2; vts[2] = vt_factory; break;
    case K_RAW_STATICS: vts[0] = vt_raw_statics; vts[1] = vt_factory; break;
    case K_GAMEPAD: vts[0] = vt_gamepad; vts[1] = vt_controller; vts[2] = vt_gamepad2; vts[3] = vt_battery; break;
    case K_RAW: vts[0] = vt_raw; vts[1] = vt_controller; vts[2] = vt_raw2; vts[3] = vt_battery; break;
    case K_VECTOR: vts[0] = vt_vector; vts[1] = vt_iterable; break;
    default: vts[0] = vt_iterator; break;
    }
    for (int i = 0; i < 6; i++) {
        o->ifaces[i].vtbl = (uint64_t)(uintptr_t)(vts[i] ? vts[i] : vts[0]);
        o->ifaces[i].self = o;
    }
    return o;
}
static wgi_obj_t *wgi_item_obj(int item)
{
    return item == ITEM_RAW ? g_raw : item == ITEM_GAMEPAD ? g_gamepad : NULL;
}
static int wgi_count(wgi_obj_t *o) { return o && o->item != ITEM_NONE ? 1 : 0; }

/* ---- IInspectable ---- */
static int wgi_qi_index(wgi_obj_t *o, const void *guid, int *known)
{
    *known = 1;
    if (!guid || guid_eq(guid, &IID_IUnknown_) || guid_eq(guid, &IID_IInspectable_)) return 0;
    switch (o->kind) {
    case K_GP_STATICS:
        if (guid_eq(guid, &IID_IGamepadStatics_)) return 0;
        if (guid_eq(guid, &IID_IGamepadStatics2_)) return 1;
        if (guid_eq(guid, &IID_IActivationFactory_)) return 2;
        break;
    case K_RAW_STATICS:
        if (guid_eq(guid, &IID_IRawGameControllerStatics_)) return 0;
        if (guid_eq(guid, &IID_IActivationFactory_)) return 1;
        break;
    case K_GAMEPAD:
        if (guid_eq(guid, &IID_IGamepad_)) return 0;
        if (guid_eq(guid, &IID_IGameController_)) return 1;
        if (guid_eq(guid, &IID_IGamepad2_)) return 2;
        if (guid_eq(guid, &IID_IGameControllerBatteryInfo_)) return 3;
        break;
    case K_RAW:
        if (guid_eq(guid, &IID_IRawGameController_)) return 0;
        if (guid_eq(guid, &IID_IGameController_)) return 1;
        if (guid_eq(guid, &IID_IRawGameController2_)) return 2;
        if (guid_eq(guid, &IID_IGameControllerBatteryInfo_)) return 3;
        break;
    default: /* vector/iterator: parameterized GUIDs, accept primary iface */
        return 0;
    }
    *known = 0;
    return 0;
}
static void wgi_QI_(CPU *c)
{
    wgi_obj_t *o = wgi_self(c);
    if (!o || !A(2)) RET(0x80004003u); /* E_POINTER */
    int known;
    int idx = wgi_qi_index(o, AP(1), &known);
    if (!known) {
        static unsigned n;
        if (__atomic_add_fetch(&n, 1, __ATOMIC_RELAXED) <= 40) {
            char gs[48]; guid_str(AP(1), gs, sizeof gs);
            w64_log("[wgi] %s QueryInterface unknown %s -> primary iface (accepted)", wgi_kind_name(o), gs);
        }
    }
    wgi_addref_obj(o);
    wr64(A(2), (uint64_t)(uintptr_t)&o->ifaces[idx]);
    RET(0);
}
static void wgi_AddRef_(CPU *c)
{
    wgi_obj_t *o = wgi_self(c);
    RET(o ? (uint32_t)__atomic_add_fetch(&o->refs, 1, __ATOMIC_RELAXED) : 0);
}
static void wgi_Release_(CPU *c)
{
    wgi_obj_t *o = wgi_self(c);
    if (!o) RET(0);
    int32_t r = __atomic_sub_fetch(&o->refs, 1, __ATOMIC_ACQ_REL);
    if (r <= 0 && !o->immortal) { free(o); RET(0); }
    RET(r > 0 ? (uint32_t)r : 0);
}
static void wgi_GetIids_(CPU *c)
{
    wgi_obj_t *o = wgi_self(c);
    if (!A(1) || !A(2)) RET(0x80004003u);
    const wgi_guid_t *g = &IID_IInspectable_;
    if (o) switch (o->kind) {
    case K_GP_STATICS: g = &IID_IGamepadStatics_; break;
    case K_RAW_STATICS: g = &IID_IRawGameControllerStatics_; break;
    case K_GAMEPAD: g = &IID_IGamepad_; break;
    case K_RAW: g = &IID_IRawGameController_; break;
    default: break;
    }
    void *arr = malloc(16);          /* CoTaskMemFree is free() here */
    memcpy(arr, g, 16);
    wr32(A(1), 1);
    wr64(A(2), (uint64_t)(uintptr_t)arr);
    RET(0);
}
static void wgi_GetRuntimeClassName_(CPU *c)
{
    if (!A(1)) RET(0x80004003u);
    wr64(A(1), make_hstring(wgi_class_name(wgi_self(c))));
    RET(0);
}
static void wgi_GetTrustLevel_(CPU *c) { if (A(1)) wr32(A(1), 0 /* BaseTrust */); RET(0); }
static void wgi_stub_(CPU *c)
{
    static unsigned n;
    if (__atomic_add_fetch(&n, 1, __ATOMIC_RELAXED) <= 40)
        w64_log("[wgi] unmodelled method on %s -> E_NOTIMPL", wgi_kind_name(wgi_self(c)));
    RET(0x80004001u);
}

/* ---- events: controller is always present in the list. Added handlers
 * are NOT invoked synchronously from inside add_* (reentrancy/deadlock
 * risk if the caller holds its input lock); instead delivery is queued
 * and fired at the start of the next statics call (get_Gamepads /
 * get_RawGameControllers / FromGameController) on the game's own input
 * thread. Device log 2026-12-12: handlers were never invoked at all and
 * the game re-enumerated RawGameControllers+FromGameController thousands
 * of times without ever logging a button reading - it never registered
 * the controller as added, so A at the profile dialog was never read.
 * On Windows GamepadAdded fires for already-connected pads too.
 *
 * Lifetime/ABI rules (device crash 2026-12-12, signal 11 at ASCII
 * "I Missi..." inside get_RawGameControllers, before the delivering log):
 * the statics must AddRef the handler on add_* and Release it on
 * remove_*. Without the AddRef the game dropped its reference after
 * registering, the delegate was freed and its heap block reused by a
 * string, so rd64(handler) yielded ASCII bytes as a vtable pointer.
 * Also, w64_call into guest code clobbers the volatile argument
 * registers, so every caller must save A(n) BEFORE delivering, and the
 * vtable/Invoke pointers are validated against the guest image before
 * dereferencing/calling them. ---- */
static struct { uint64_t handler; int64_t token; int which; int pending; } g_wgi_handlers[32];
static int wgi_in_image(uint64_t va)
{
    return w64_image_base && va - w64_image_base < w64_image_size;
}
/* IUnknown slot 1 (AddRef) / slot 2 (Release) on a guest handler.
 * Returns 0 without calling if the vtable/method is not in the image. */
static int wgi_handler_ref(CPU *c, uint64_t handler, int slot)
{
    if (handler <= 0x10000 || W64_IS_SENTINEL(handler)) return 0;
    uint64_t vtbl = rd64(handler);
    if (!wgi_in_image(vtbl)) {
        w64_log("[wgi] handler %#llx vtbl %#llx not in guest image, skipping ref",
                (unsigned long long)handler, (unsigned long long)vtbl);
        return 0;
    }
    uint64_t fn = rd64(vtbl + 8 * (uint64_t)slot);
    if (!wgi_in_image(fn)) {
        w64_log("[wgi] handler %#llx slot %d fn %#llx not in guest image, skipping ref",
                (unsigned long long)handler, slot, (unsigned long long)fn);
        return 0;
    }
    w64_call(c, fn, 1, handler);
    return 1;
}
static void wgi_deliver_added(CPU *c)
{
    static int delivering;
    if (delivering) return; /* nested statics call from a handler: outer loop continues */
    delivering = 1;
    for (int i = 0; i < 32; i++) {
        if (!g_wgi_handlers[i].handler || !g_wgi_handlers[i].pending) continue;
        g_wgi_handlers[i].pending = 0;
        int raw = g_wgi_handlers[i].which == 2;
        wgi_obj_t *statics = raw ? g_raw_statics : g_gp_statics;
        wgi_obj_t *item = raw ? g_raw : g_gamepad;
        uint64_t handler = g_wgi_handlers[i].handler;
        uint64_t vtbl = handler > 0x10000 ? rd64(handler) : 0;
        uint64_t invoke = wgi_in_image(vtbl) ? rd64(vtbl + 24) : 0; /* EventHandler::Invoke slot 3 */
        w64_log("[wgi] delivering %sAdded handler=%#llx vtbl=%#llx invoke=%#llx (%s)",
                raw ? "RawGameController" : "Gamepad",
                (unsigned long long)handler, (unsigned long long)vtbl,
                (unsigned long long)invoke, W64_PAD_NAME);
        if (wgi_in_image(invoke) && statics && item)
            w64_call(c, invoke, 3, handler,
                     (uint64_t)(uintptr_t)&statics->ifaces[0],
                     (uint64_t)(uintptr_t)&item->ifaces[0]);
        else
            w64_log("[wgi] %sAdded delivery skipped: invoke not in guest image",
                    raw ? "RawGameController" : "Gamepad");
    }
    delivering = 0;
}
static int64_t g_wgi_token_seq;
static void wgi_add_event(CPU *c, int which, const char *name)
{
    uint64_t handler = A(1), token_out = A(2); /* save before guest call clobbers regs */
    int64_t token = __atomic_add_fetch(&g_wgi_token_seq, 1, __ATOMIC_RELAXED);
    int stored = 0;
    for (int i = 0; i < 32; i++)
        if (!g_wgi_handlers[i].handler) {
            g_wgi_handlers[i].handler = handler;
            g_wgi_handlers[i].token = token;
            g_wgi_handlers[i].which = which;
            g_wgi_handlers[i].pending = (which == 0 || which == 2); /* Added only */
            stored = 1;
            break;
        }
    if (stored) wgi_handler_ref(c, handler, 1); /* AddRef: we hold it until remove_* */
    if (token_out) wr64(token_out, (uint64_t)token);
    w64_log("[wgi] add_%s handler=%#llx token=%lld (%s already in list)",
            name, (unsigned long long)handler, (long long)token, W64_PAD_NAME);
    RET(0);
}
static void wgi_remove_event(CPU *c, int which, const char *name)
{
    int64_t token = (int64_t)A(1);
    uint64_t release[32]; int nrel = 0;
    for (int i = 0; i < 32; i++)
        if (g_wgi_handlers[i].handler && g_wgi_handlers[i].token == token &&
            g_wgi_handlers[i].which == which) {
            release[nrel++] = g_wgi_handlers[i].handler;
            g_wgi_handlers[i].handler = 0;
            g_wgi_handlers[i].pending = 0;
        }
    for (int i = 0; i < nrel; i++) wgi_handler_ref(c, release[i], 2); /* Release our AddRef */
    w64_log("[wgi] remove_%s token=%lld", name, (long long)token);
    RET(0);
}
#define WGI_EVENT(which, name) \
    static void wgi_add_##name##_(CPU *c) { wgi_add_event(c, which, #name); } \
    static void wgi_remove_##name##_(CPU *c) { wgi_remove_event(c, which, #name); }
WGI_EVENT(0, GamepadAdded)
WGI_EVENT(1, GamepadRemoved)
WGI_EVENT(2, RawGameControllerAdded)
WGI_EVENT(3, RawGameControllerRemoved)
WGI_EVENT(4, HeadsetConnected)
WGI_EVENT(5, HeadsetDisconnected)
WGI_EVENT(6, UserChanged)

/* ---- statics ---- */
/* NOTE: save every A(n) before wgi_deliver_added() - the guest handler
 * Invoke clobbers rcx/rdx/r8/r9, so reading A(1) afterwards would write
 * the vector pointer through the handler's sender argument instead of
 * the caller's out-pointer. */
static void wgi_get_Gamepads_(CPU *c)
{
    uint64_t out = A(1);
    wgi_deliver_added(c);
    if (!out) RET(0x80004003u);
    static unsigned n;
    if (__atomic_add_fetch(&n, 1, __ATOMIC_RELAXED) <= 20)
        w64_log("[wgi] get_Gamepads -> 1 controller (%s VID=%04x PID=%04x)", W64_PAD_NAME, W64_PAD_VID, W64_PAD_PID);
    wgi_addref_obj(g_vec_gamepad);
    wr64(out, (uint64_t)(uintptr_t)&g_vec_gamepad->ifaces[0]);
    RET(0);
}
static void wgi_get_RawGameControllers_(CPU *c)
{
    uint64_t out = A(1);
    wgi_deliver_added(c);
    if (!out) RET(0x80004003u);
    static unsigned n;
    if (__atomic_add_fetch(&n, 1, __ATOMIC_RELAXED) <= 20)
        w64_log("[wgi] get_RawGameControllers -> 1 controller (%s VID=%04x PID=%04x)", W64_PAD_NAME, W64_PAD_VID, W64_PAD_PID);
    wgi_addref_obj(g_vec_raw);
    wr64(out, (uint64_t)(uintptr_t)&g_vec_raw->ifaces[0]);
    RET(0);
}
static void wgi_FromGameController_(CPU *c)   /* (controller, out**) on statics */
{
    wgi_obj_t *o = wgi_self(c);
    uint64_t ctrl = A(1), out = A(2);
    wgi_deliver_added(c);
    if (!out) RET(0x80004003u);
    wgi_obj_t *item = (o && o->kind == K_RAW_STATICS) ? g_raw : g_gamepad;
    { static unsigned n; if (__atomic_add_fetch(&n, 1, __ATOMIC_RELAXED) <= 20)
    w64_log("[wgi] %s FromGameController(%#llx) -> %s", wgi_kind_name(o),
            (unsigned long long)ctrl, wgi_kind_name(item)); }
    if (!ctrl) { wr64(out, 0); RET(0); }
    wgi_addref_obj(item);
    wr64(out, (uint64_t)(uintptr_t)&item->ifaces[0]);
    RET(0);
}
static void wgi_ActivateInstance_(CPU *c)     /* IActivationFactory slot 6 */
{
    wgi_obj_t *o = wgi_self(c);
    if (!A(1)) RET(0x80004003u);
    wgi_obj_t *item = (o && o->kind == K_RAW_STATICS) ? g_raw : g_gamepad;
    w64_log("[wgi] ActivateInstance on %s -> %s", wgi_kind_name(o), wgi_kind_name(item));
    wgi_addref_obj(item);
    wr64(A(1), (uint64_t)(uintptr_t)&item->ifaces[0]);
    RET(0);
}

/* ---- Gamepad ---- */
static uint32_t wgi_buttons(uint16_t b)       /* XInput bits -> GamepadButtons */
{
    uint32_t r = 0;
    if (b & 0x0010) r |= 0x0001;              /* START -> Menu */
    if (b & 0x0020) r |= 0x0002;              /* BACK -> View */
    if (b & 0x1000) r |= 0x0004;              /* A */
    if (b & 0x2000) r |= 0x0008;              /* B */
    if (b & 0x4000) r |= 0x0010;              /* X */
    if (b & 0x8000) r |= 0x0020;              /* Y */
    if (b & 0x0001) r |= 0x0040;              /* DPadUp */
    if (b & 0x0002) r |= 0x0080;              /* DPadDown */
    if (b & 0x0004) r |= 0x0100;              /* DPadLeft */
    if (b & 0x0008) r |= 0x0200;              /* DPadRight */
    if (b & 0x0100) r |= 0x0400;              /* LeftShoulder */
    if (b & 0x0200) r |= 0x0800;              /* RightShoulder */
    if (b & 0x0040) r |= 0x1000;              /* LeftThumbstick */
    if (b & 0x0080) r |= 0x2000;              /* RightThumbstick */
    return r;
}
static double clamp1(int16_t v) { double d = v / 32767.0; return d < -1 ? -1 : d > 1 ? 1 : d; }
static void wgi_get_Vibration_(CPU *c)
{
    wgi_obj_t *o = wgi_self(c);
    if (!A(1)) RET(0x80004003u);
    memcpy(AP(1), o ? o->vibration : (double[]){0,0,0,0}, 32);
    RET(0);
}
/* rumble-v1: GamepadVibration double 0..1 -> XInput motor speed.
 * !(x > 0) also catches NaN, so a bad effect can never stick on. */
static uint16_t wgi_motor(double a, double b)
{
    if (!(a > 0)) a = 0;
    if (!(b > 0)) b = 0;
    double d = a > b ? a : b;
    if (!d) return 0;
    return (uint16_t)(d >= 1 ? 65535 : d * 65535.0 + 0.5);
}
static void wgi_put_Vibration_(CPU *c)        /* struct by reference (32 bytes) */
{
    wgi_obj_t *o = wgi_self(c);
    if (o && A(1)) {
        memcpy(o->vibration, AP(1), 32);
        /* rumble-v1: was stored and dropped. The one WGI gamepad is pad 0
         * (same snapshot as XInput), so its motors drive the phone too;
         * impulse triggers fold into their side's motor by max. */
        w64_rumble_set(W64_RUMBLE_WGI,
                       wgi_motor(o->vibration[0], o->vibration[2]),
                       wgi_motor(o->vibration[1], o->vibration[3]));
        static unsigned n;
        if (__atomic_add_fetch(&n, 1, __ATOMIC_RELAXED) <= 10)
            w64_log("[wgi] put_Vibration L=%.2f R=%.2f LT=%.2f RT=%.2f",
                    o->vibration[0], o->vibration[1], o->vibration[2], o->vibration[3]);
    }
    RET(0);
}
static void wgi_Gamepad_GetCurrentReading_(CPU *c)
{
    if (!A(1)) RET(0x80004003u);
    w64_pad_state_t p;
    w64_xinput_snapshot(0, &p);
    uint8_t *r = AP(1);                       /* GamepadReading, 64 bytes */
    memset(r, 0, 64);
    uint64_t ts = w64_now_ns() / 1000;        /* microseconds */
    uint32_t btn = wgi_buttons(p.buttons);
    double v[6] = { p.lt / 255.0, p.rt / 255.0, clamp1(p.lx), clamp1(p.ly), clamp1(p.rx), clamp1(p.ry) };
    memcpy(r, &ts, 8);
    memcpy(r + 8, &btn, 4);
    memcpy(r + 16, v, sizeof v);
    static uint32_t prev; static unsigned nlog, first, polls;
    if (!first) { first = 1; w64_log("[wgi] Gamepad GetCurrentReading first poll buttons=%#x", btn); }
    if ((++polls % 1800) == 0) w64_log("[wgi] Gamepad GetCurrentReading polls=%u buttons=%#x", polls, btn);
    if (btn != prev) { prev = btn;
        if (__atomic_add_fetch(&nlog, 1, __ATOMIC_RELAXED) <= 200)
            w64_log("[wgi] Gamepad reading buttons=%#x lt=%.2f rt=%.2f lx=%.2f ly=%.2f rx=%.2f ry=%.2f",
                    btn, v[0], v[1], v[2], v[3], v[4], v[5]); }
    RET(0);
}
static void wgi_Gamepad_GetButtonLabel_(CPU *c)   /* IGamepad2 slot 6 */
{
    static const struct { uint32_t btn, label; } map[] = {
        { 0x0001, 3 }, { 0x0002, 4 }, { 0x0004, 9 }, { 0x0008, 10 },   /* Menu View A B */
        { 0x0010, 11 }, { 0x0020, 12 }, { 0x0040, 5 }, { 0x0080, 6 },   /* X Y Up Down */
        { 0x0100, 7 }, { 0x0200, 8 }, { 0x0400, 13 }, { 0x0800, 16 },   /* Left Right LB RB */
        { 0x1000, 15 }, { 0x2000, 18 },                                 /* LS RS */
    };
    uint32_t label = 0;
    for (unsigned i = 0; i < sizeof map / sizeof *map; i++)
        if (AU(1) == map[i].btn) label = map[i].label;
    if (A(2)) wr32(A(2), label);
    RET(0);
}

/* ---- RawGameController: 16 buttons, 6 axes, 1 eight-way switch ---- */
static const uint16_t wgi_raw_bits[16] = {
    0x1000, 0x2000, 0x4000, 0x8000,           /* A B X Y */
    0x0100, 0x0200, 0x0020, 0x0010,           /* LB RB View Menu */
    0x0040, 0x0080, 0, 0,                     /* LS RS LT(digital) RT(digital) */
    0x0001, 0x0002, 0x0004, 0x0008,           /* DPad Up Down Left Right */
};
static const uint32_t wgi_raw_labels[16] = { 9, 10, 11, 12, 13, 16, 4, 3, 15, 18, 14, 17, 5, 6, 7, 8 };
static void wgi_raw_count_(CPU *c, int32_t v) { if (A(1)) wr32(A(1), (uint32_t)v); RET(0); }
static void wgi_get_AxisCount_(CPU *c) { wgi_raw_count_(c, 6); }
static void wgi_get_ButtonCount_(CPU *c) { wgi_raw_count_(c, 16); }
static void wgi_get_SwitchCount_(CPU *c) { wgi_raw_count_(c, 1); }
static void wgi_get_HardwareProductId_(CPU *c) { if (A(1)) wr16(A(1), W64_PAD_PID); RET(0); }
static void wgi_get_HardwareVendorId_(CPU *c) { if (A(1)) wr16(A(1), W64_PAD_VID); RET(0); }
static void wgi_get_EmptyVector_(CPU *c)      /* ForceFeedbackMotors / SimpleHapticsControllers */
{
    if (!A(1)) RET(0x80004003u);
    wgi_addref_obj(g_vec_empty);
    wr64(A(1), (uint64_t)(uintptr_t)&g_vec_empty->ifaces[0]);
    RET(0);
}
static void wgi_Raw_GetButtonLabel_(CPU *c)
{
    int32_t i = AI(1);
    if (A(2)) wr32(A(2), i >= 0 && i < 16 ? wgi_raw_labels[i] : 0);
    RET(0);
}
static void wgi_Raw_GetSwitchKind_(CPU *c) { if (A(2)) wr32(A(2), 2 /* EightWay */); RET(0); }
static void wgi_Raw_GetCurrentReading_(CPU *c)
{
    /* (this, buttons_size, buttons, switches_size, switches, axes_size, axes, timestamp*) */
    w64_pad_state_t p;
    w64_xinput_snapshot(0, &p);
    uint32_t nb = AU(1), ns = AU(3), na = AU(5);
    uint8_t *buttons = AP(2);
    int32_t *switches = AP(4);
    double *axes = AP(6);
    uint32_t mask = 0;
    if (buttons) for (uint32_t i = 0; i < nb; i++) {
        int down = 0;
        if (i < 16) down = wgi_raw_bits[i] ? (p.buttons & wgi_raw_bits[i]) != 0
                                           : (i == 10 ? p.lt > 30 : p.rt > 30);
        buttons[i] = down ? 1 : 0;
        if (down && i < 32) mask |= 1u << i;
    }
    if (switches) for (uint32_t i = 0; i < ns; i++) {
        int up = !!(p.buttons & 0x1), dn = !!(p.buttons & 0x2), lf = !!(p.buttons & 0x4), rt = !!(p.buttons & 0x8);
        switches[i] = up && rt ? 2 : up && lf ? 8 : dn && rt ? 4 : dn && lf ? 6 :
                      up ? 1 : rt ? 3 : dn ? 5 : lf ? 7 : 0;
    }
    if (axes) {
        double ax[6] = { 0.5 + clamp1(p.lx) * 0.5, 0.5 - clamp1(p.ly) * 0.5,
                         0.5 + clamp1(p.rx) * 0.5, 0.5 - clamp1(p.ry) * 0.5,
                         p.lt / 255.0, p.rt / 255.0 };
        for (uint32_t i = 0; i < na; i++) axes[i] = i < 6 ? ax[i] : 0.5;
    }
    if (A(7)) wr64(A(7), w64_now_ns() / 1000);
    static uint32_t prev; static unsigned nlog, first;
    if (!first) { first = 1; w64_log("[wgi] RawGameController GetCurrentReading first poll (16 buttons/6 axes/1 switch, VID=%04x PID=%04x)", W64_PAD_VID, W64_PAD_PID); }
    if (mask != prev) { prev = mask;
        if (__atomic_add_fetch(&nlog, 1, __ATOMIC_RELAXED) <= 200)
            w64_log("[wgi] Raw reading buttonMask=%#x lt=%u rt=%u", mask, p.lt, p.rt); }
    RET(0);
}
static void wgi_get_NonRoamableId_(CPU *c)
{
    if (!A(1)) RET(0x80004003u);
    wr64(A(1), make_hstring("\\\\?\\HID#VID_045E&PID_028E&IG_00#0001"));
    RET(0);
}
static void wgi_get_DisplayName_(CPU *c)
{
    if (!A(1)) RET(0x80004003u);
    wr64(A(1), make_hstring(W64_PAD_NAME));
    RET(0);
}

/* ---- IGameController / battery ---- */
static void wgi_get_Headset_(CPU *c) { if (A(1)) wr64(A(1), 0); RET(0); }
static void wgi_get_IsWireless_(CPU *c) { if (A(1)) wr8(A(1), 0); RET(0); }
static void wgi_get_User_(CPU *c) { if (A(1)) wr64(A(1), 0); RET(0); }
static void wgi_TryGetBatteryReport_(CPU *c)
{
    static int logged;
    if (!logged) { logged = 1; w64_log("[wgi] TryGetBatteryReport -> null (wired %s)", W64_PAD_NAME); }
    if (A(1)) wr64(A(1), 0);
    RET(0);
}

/* ---- IVectorView / IIterable / IIterator (1 item) ---- */
static void wgi_vec_First_(CPU *c)
{
    wgi_obj_t *o = wgi_self(c);
    if (!A(1)) RET(0x80004003u);
    wgi_obj_t *it = wgi_new_obj(K_ITERATOR, o ? o->item : ITEM_NONE, 0);
    wr64(A(1), (uint64_t)(uintptr_t)&it->ifaces[0]);
    RET(0);
}
static void wgi_vec_GetAt_(CPU *c)
{
    /* Dual-purpose slot 6: IVectorView::GetAt(index, out) and, when a QI for
     * IIterable was accepted onto this same iface, IIterable::First(out).
     * A pointer-sized first arg is First; a small index is GetAt. */
    if (A(1) > 0x10000) { wgi_vec_First_(c); return; }
    wgi_obj_t *o = wgi_self(c);
    if (!A(2)) RET(0x80004003u);
    wgi_obj_t *item = o ? wgi_item_obj(o->item) : NULL;
    if (!item || AU(1) >= (uint32_t)wgi_count(o)) { wr64(A(2), 0); RET(0x8000000Bu); /* E_BOUNDS */ }
    wgi_addref_obj(item);
    wr64(A(2), (uint64_t)(uintptr_t)&item->ifaces[0]);
    RET(0);
}
static void wgi_vec_get_Size_(CPU *c)
{
    if (A(1)) wr32(A(1), (uint32_t)wgi_count(wgi_self(c)));
    RET(0);
}
static void wgi_vec_IndexOf_(CPU *c)
{
    wgi_obj_t *o = wgi_self(c);
    wgi_obj_t *item = o ? wgi_item_obj(o->item) : NULL;
    int found = 0;
    if (item) for (int i = 0; i < 6; i++)
        if (A(1) == (uint64_t)(uintptr_t)&item->ifaces[i]) found = 1;
    if (A(2)) wr32(A(2), 0);
    if (A(3)) wr8(A(3), found ? 1 : 0);
    RET(0);
}
static void wgi_vec_GetMany_(CPU *c)          /* (start, capacity, items, actual*) */
{
    wgi_obj_t *o = wgi_self(c);
    wgi_obj_t *item = o ? wgi_item_obj(o->item) : NULL;
    uint32_t n = (item && AU(1) == 0 && AU(2) > 0 && A(3)) ? 1 : 0;
    if (n) { wgi_addref_obj(item); wr64(A(3), (uint64_t)(uintptr_t)&item->ifaces[0]); }
    if (A(4)) wr32(A(4), n);
    RET(0);
}
static void wgi_it_get_Current_(CPU *c)
{
    wgi_obj_t *o = wgi_self(c);
    if (!A(1)) RET(0x80004003u);
    wgi_obj_t *item = o ? wgi_item_obj(o->item) : NULL;
    if (!item || o->pos >= wgi_count(o)) { wr64(A(1), 0); RET(0x8000000Bu); }
    wgi_addref_obj(item);
    wr64(A(1), (uint64_t)(uintptr_t)&item->ifaces[0]);
    RET(0);
}
static void wgi_it_get_HasCurrent_(CPU *c)
{
    wgi_obj_t *o = wgi_self(c);
    if (A(1)) wr8(A(1), o && o->pos < wgi_count(o) ? 1 : 0);
    RET(0);
}
static void wgi_it_MoveNext_(CPU *c)
{
    wgi_obj_t *o = wgi_self(c);
    if (o) o->pos++;
    if (A(1)) wr8(A(1), o && o->pos < wgi_count(o) ? 1 : 0);
    RET(0);
}
static void wgi_it_GetMany_(CPU *c)           /* (capacity, items, actual*) */
{
    wgi_obj_t *o = wgi_self(c);
    wgi_obj_t *item = o ? wgi_item_obj(o->item) : NULL;
    uint32_t n = 0;
    if (item && o->pos < wgi_count(o) && AU(1) > 0 && A(2)) {
        wgi_addref_obj(item);
        wr64(A(2), (uint64_t)(uintptr_t)&item->ifaces[0]);
        o->pos++;
        n = 1;
    }
    if (A(3)) wr32(A(3), n);
    RET(0);
}

static void wgi_init_vtables(void)
{
    uint64_t *all[] = { vt_gp_statics, vt_gp_statics2, vt_raw_statics, vt_factory, vt_gamepad,
                        vt_gamepad2, vt_raw, vt_raw2, vt_controller, vt_battery, vt_vector,
                        vt_iterable, vt_iterator };
    for (unsigned t = 0; t < sizeof all / sizeof *all; t++) {
        for (int i = 0; i < 48; i++) all[t][i] = w64_hostfn("WGI::stub", wgi_stub_);
        all[t][0] = w64_hostfn("WGI::QueryInterface", wgi_QI_);
        all[t][1] = w64_hostfn("WGI::AddRef", wgi_AddRef_);
        all[t][2] = w64_hostfn("WGI::Release", wgi_Release_);
        all[t][3] = w64_hostfn("WGI::GetIids", wgi_GetIids_);
        all[t][4] = w64_hostfn("WGI::GetRuntimeClassName", wgi_GetRuntimeClassName_);
        all[t][5] = w64_hostfn("WGI::GetTrustLevel", wgi_GetTrustLevel_);
    }
    /* IGamepadStatics: add/remove GamepadAdded, add/remove GamepadRemoved, get_Gamepads */
    vt_gp_statics[6] = w64_hostfn("IGamepadStatics::add_GamepadAdded", wgi_add_GamepadAdded_);
    vt_gp_statics[7] = w64_hostfn("IGamepadStatics::remove_GamepadAdded", wgi_remove_GamepadAdded_);
    vt_gp_statics[8] = w64_hostfn("IGamepadStatics::add_GamepadRemoved", wgi_add_GamepadRemoved_);
    vt_gp_statics[9] = w64_hostfn("IGamepadStatics::remove_GamepadRemoved", wgi_remove_GamepadRemoved_);
    vt_gp_statics[10] = w64_hostfn("IGamepadStatics::get_Gamepads", wgi_get_Gamepads_);
    vt_gp_statics2[6] = w64_hostfn("IGamepadStatics2::FromGameController", wgi_FromGameController_);
    /* IRawGameControllerStatics: add/remove Added, add/remove Removed, get_RawGameControllers, FromGameController */
    vt_raw_statics[6] = w64_hostfn("IRawGameControllerStatics::add_RawGameControllerAdded", wgi_add_RawGameControllerAdded_);
    vt_raw_statics[7] = w64_hostfn("IRawGameControllerStatics::remove_RawGameControllerAdded", wgi_remove_RawGameControllerAdded_);
    vt_raw_statics[8] = w64_hostfn("IRawGameControllerStatics::add_RawGameControllerRemoved", wgi_add_RawGameControllerRemoved_);
    vt_raw_statics[9] = w64_hostfn("IRawGameControllerStatics::remove_RawGameControllerRemoved", wgi_remove_RawGameControllerRemoved_);
    vt_raw_statics[10] = w64_hostfn("IRawGameControllerStatics::get_RawGameControllers", wgi_get_RawGameControllers_);
    vt_raw_statics[11] = w64_hostfn("IRawGameControllerStatics::FromGameController", wgi_FromGameController_);
    vt_factory[6] = w64_hostfn("IActivationFactory::ActivateInstance", wgi_ActivateInstance_);
    /* IGamepad: get_Vibration, put_Vibration, GetCurrentReading */
    vt_gamepad[6] = w64_hostfn("IGamepad::get_Vibration", wgi_get_Vibration_);
    vt_gamepad[7] = w64_hostfn("IGamepad::put_Vibration", wgi_put_Vibration_);
    vt_gamepad[8] = w64_hostfn("IGamepad::GetCurrentReading", wgi_Gamepad_GetCurrentReading_);
    vt_gamepad2[6] = w64_hostfn("IGamepad2::GetButtonLabel", wgi_Gamepad_GetButtonLabel_);
    /* IRawGameController: AxisCount, ButtonCount, ForceFeedbackMotors, HardwareProductId,
     * HardwareVendorId, SwitchCount, GetButtonLabel, GetCurrentReading, GetSwitchKind */
    vt_raw[6] = w64_hostfn("IRawGameController::get_AxisCount", wgi_get_AxisCount_);
    vt_raw[7] = w64_hostfn("IRawGameController::get_ButtonCount", wgi_get_ButtonCount_);
    vt_raw[8] = w64_hostfn("IRawGameController::get_ForceFeedbackMotors", wgi_get_EmptyVector_);
    vt_raw[9] = w64_hostfn("IRawGameController::get_HardwareProductId", wgi_get_HardwareProductId_);
    vt_raw[10] = w64_hostfn("IRawGameController::get_HardwareVendorId", wgi_get_HardwareVendorId_);
    vt_raw[11] = w64_hostfn("IRawGameController::get_SwitchCount", wgi_get_SwitchCount_);
    vt_raw[12] = w64_hostfn("IRawGameController::GetButtonLabel", wgi_Raw_GetButtonLabel_);
    vt_raw[13] = w64_hostfn("IRawGameController::GetCurrentReading", wgi_Raw_GetCurrentReading_);
    vt_raw[14] = w64_hostfn("IRawGameController::GetSwitchKind", wgi_Raw_GetSwitchKind_);
    /* IRawGameController2: SimpleHapticsControllers, NonRoamableId, DisplayName */
    vt_raw2[6] = w64_hostfn("IRawGameController2::get_SimpleHapticsControllers", wgi_get_EmptyVector_);
    vt_raw2[7] = w64_hostfn("IRawGameController2::get_NonRoamableId", wgi_get_NonRoamableId_);
    vt_raw2[8] = w64_hostfn("IRawGameController2::get_DisplayName", wgi_get_DisplayName_);
    /* IGameController: HeadsetConnected/Disconnected/UserChanged add+remove, Headset, IsWireless, User */
    vt_controller[6] = w64_hostfn("IGameController::add_HeadsetConnected", wgi_add_HeadsetConnected_);
    vt_controller[7] = w64_hostfn("IGameController::remove_HeadsetConnected", wgi_remove_HeadsetConnected_);
    vt_controller[8] = w64_hostfn("IGameController::add_HeadsetDisconnected", wgi_add_HeadsetDisconnected_);
    vt_controller[9] = w64_hostfn("IGameController::remove_HeadsetDisconnected", wgi_remove_HeadsetDisconnected_);
    vt_controller[10] = w64_hostfn("IGameController::add_UserChanged", wgi_add_UserChanged_);
    vt_controller[11] = w64_hostfn("IGameController::remove_UserChanged", wgi_remove_UserChanged_);
    vt_controller[12] = w64_hostfn("IGameController::get_Headset", wgi_get_Headset_);
    vt_controller[13] = w64_hostfn("IGameController::get_IsWireless", wgi_get_IsWireless_);
    vt_controller[14] = w64_hostfn("IGameController::get_User", wgi_get_User_);
    vt_battery[6] = w64_hostfn("IGameControllerBatteryInfo::TryGetBatteryReport", wgi_TryGetBatteryReport_);
    /* IVectorView: GetAt, get_Size, IndexOf, GetMany. IIterable: First. IIterator: Current, HasCurrent, MoveNext, GetMany */
    vt_vector[6] = w64_hostfn("IVectorView::GetAt", wgi_vec_GetAt_);
    vt_vector[7] = w64_hostfn("IVectorView::get_Size", wgi_vec_get_Size_);
    vt_vector[8] = w64_hostfn("IVectorView::IndexOf", wgi_vec_IndexOf_);
    vt_vector[9] = w64_hostfn("IVectorView::GetMany", wgi_vec_GetMany_);
    vt_iterable[6] = w64_hostfn("IIterable::First", wgi_vec_First_);
    vt_iterator[6] = w64_hostfn("IIterator::get_Current", wgi_it_get_Current_);
    vt_iterator[7] = w64_hostfn("IIterator::get_HasCurrent", wgi_it_get_HasCurrent_);
    vt_iterator[8] = w64_hostfn("IIterator::MoveNext", wgi_it_MoveNext_);
    vt_iterator[9] = w64_hostfn("IIterator::GetMany", wgi_it_GetMany_);

    g_gp_statics = wgi_new_obj(K_GP_STATICS, ITEM_GAMEPAD, 1);
    g_raw_statics = wgi_new_obj(K_RAW_STATICS, ITEM_RAW, 1);
    g_gamepad = wgi_new_obj(K_GAMEPAD, ITEM_GAMEPAD, 1);
    g_raw = wgi_new_obj(K_RAW, ITEM_RAW, 1);
    g_vec_gamepad = wgi_new_obj(K_VECTOR, ITEM_GAMEPAD, 1);
    g_vec_raw = wgi_new_obj(K_VECTOR, ITEM_RAW, 1);
    g_vec_empty = wgi_new_obj(K_VECTOR, ITEM_NONE, 1);
}
static void wgi_ensure(void) { pthread_once(&g_wgi_once, wgi_init_vtables); }

static void RoInitialize_(CPU *c)
{
    static int logged;
    if (!logged) { logged = 1; w64_log("[wgi] RoInitialize(type=%u) -> S_OK", AU(0)); }
    RET(0);
}
static void RoUninitialize_(CPU *c) { RETV(); }
static void RoGetActivationFactory_(CPU *c)
{
    char cls[128], gs[48];
    hstr_to_utf8(A(0), cls, sizeof cls);
    guid_str(AP(1), gs, sizeof gs);
    if (!A(2)) RET(0x80004003u);
    wr64(A(2), 0);
    wgi_ensure();
    wgi_obj_t *statics = NULL;
    if (!strcmp(cls, "Windows.Gaming.Input.Gamepad")) statics = g_gp_statics;
    else if (!strcmp(cls, "Windows.Gaming.Input.RawGameController")) statics = g_raw_statics;
    if (!statics) {
        static unsigned n;
        if (__atomic_add_fetch(&n, 1, __ATOMIC_RELAXED) <= 40)
            w64_log("[wgi] RoGetActivationFactory '%s' iid=%s -> REGDB_E_CLASSNOTREG", cls, gs);
        RET(0x80040154u);
    }
    int known;
    int idx = wgi_qi_index(statics, AP(1), &known);
    w64_log("[wgi] RoGetActivationFactory '%s' iid=%s -> %s iface %d%s", cls, gs,
            wgi_kind_name(statics), idx, known ? "" : " (unknown iid, accepted)");
    wgi_addref_obj(statics);
    wr64(A(2), (uint64_t)(uintptr_t)&statics->ifaces[idx]);
    RET(0);
}
static void RoActivateInstance_(CPU *c)
{
    char cls[128];
    hstr_to_utf8(A(0), cls, sizeof cls);
    if (!A(1)) RET(0x80004003u);
    wr64(A(1), 0);
    wgi_ensure();
    wgi_obj_t *item = NULL;
    if (!strcmp(cls, "Windows.Gaming.Input.Gamepad")) item = g_gamepad;
    else if (!strcmp(cls, "Windows.Gaming.Input.RawGameController")) item = g_raw;
    if (!item) {
        static unsigned n;
        if (__atomic_add_fetch(&n, 1, __ATOMIC_RELAXED) <= 40)
            w64_log("[wgi] RoActivateInstance '%s' -> REGDB_E_CLASSNOTREG", cls);
        RET(0x80040154u);
    }
    /* Real WGI classes have no default ctor; returning the one connected
     * controller is strictly more useful if the game activates directly. */
    w64_log("[wgi] RoActivateInstance '%s' -> %s (%s VID=%04x PID=%04x)",
            cls, wgi_kind_name(item), W64_PAD_NAME, W64_PAD_VID, W64_PAD_PID);
    wgi_addref_obj(item);
    wr64(A(1), (uint64_t)(uintptr_t)&item->ifaces[0]);
    RET(0);
}
static void WindowsCreateString_(CPU *c)
{
    const uint16_t *src = A(0) ? AW(0) : NULL;
    uint32_t len = AU(1);
    uint64_t out = A(2);
    if (!out) RET(0x80070057u);
    if (!len || !src) { wr64(out, 0); RET(0); }
    w64_hstr_t *h = malloc(sizeof(w64_hstr_t) + ((size_t)len + 1) * 2);
    uint16_t *buf = (uint16_t *)(h + 1);
    memcpy(buf, src, (size_t)len * 2);
    buf[len] = 0;
    h->len = len; h->flags = 1; h->ptr = buf;
    wr64(out, (uintptr_t)h);
    RET(0);
}
static void WindowsCreateStringReference_(CPU *c)
{
    const uint16_t *src = A(0) ? AW(0) : NULL;
    uint32_t len = AU(1);
    uint64_t hdr = A(2), out = A(3);
    if (!out || !hdr) RET(0x80070057u);
    if (!len || !src) { wr64(out, 0); RET(0); }
    w64_hstr_t *h = (w64_hstr_t *)(uintptr_t)hdr;
    h->len = len; h->flags = 0; h->ptr = src;
    wr64(out, hdr);
    RET(0);
}
static void WindowsDeleteString_(CPU *c)
{
    w64_hstr_t *h = (w64_hstr_t *)AP(0);
    if (h && h->flags == 1) free(h);
    RET(0);
}
static void WindowsDuplicateString_(CPU *c)
{
    w64_hstr_t *h = (w64_hstr_t *)AP(0);
    uint64_t out = A(1);
    if (!out) RET(0x80070057u);
    if (!h) { wr64(out, 0); RET(0); }
    w64_hstr_t *n = malloc(sizeof(w64_hstr_t) + ((size_t)h->len + 1) * 2);
    uint16_t *buf = (uint16_t *)(n + 1);
    memcpy(buf, h->ptr, (size_t)h->len * 2);
    buf[h->len] = 0;
    n->len = h->len; n->flags = 1; n->ptr = buf;
    wr64(out, (uintptr_t)n);
    RET(0);
}
static void WindowsGetStringRawBuffer_(CPU *c)
{
    static const uint16_t empty[1] = { 0 };
    w64_hstr_t *h = (w64_hstr_t *)AP(0);
    if (A(1)) wr32(A(1), h ? h->len : 0);
    RET((uintptr_t)(h && h->ptr ? h->ptr : empty));
}
static void WindowsCompareStringOrdinal_(CPU *c)
{
    w64_hstr_t *a = (w64_hstr_t *)AP(0), *b = (w64_hstr_t *)AP(1);
    uint32_t la = a ? a->len : 0, lb = b ? b->len : 0;
    uint32_t n = la < lb ? la : lb;
    int cmp = 0;
    for (uint32_t i = 0; i < n; i++) {
        if (a->ptr[i] != b->ptr[i]) { cmp = a->ptr[i] < b->ptr[i] ? -1 : 1; break; }
    }
    if (!cmp && la != lb) cmp = la < lb ? -1 : 1;
    if (A(2)) wr32(A(2), (uint32_t)cmp);
    RET(0);
}


static void WindowsGetStringLen_(CPU *c)
{
    w64_hstr_t *h = (w64_hstr_t *)AP(0);
    RET(h ? h->len : 0);
}
static void WindowsIsStringEmpty_(CPU *c)
{
    w64_hstr_t *h = (w64_hstr_t *)AP(0);
    RET(!h || !h->len ? 1 : 0);
}
static void WindowsStringHasEmbeddedNull_(CPU *c)
{
    w64_hstr_t *h = (w64_hstr_t *)AP(0);
    int has = 0;
    if (h && h->ptr) for (uint32_t i = 0; i < h->len; i++) if (!h->ptr[i]) has = 1;
    if (A(1)) wr8(A(1), has ? 1 : 0);
    RET(0);
}
static void WindowsPreallocateStringBuffer_(CPU *c)  /* (length, wchar** buffer, HSTRING* out) */
{
    uint32_t len = AU(0);
    if (!A(1) || !A(2)) RET(0x80070057u);
    w64_hstr_t *h = malloc(sizeof(w64_hstr_t) + ((size_t)len + 1) * 2);
    uint16_t *buf = (uint16_t *)(h + 1);
    memset(buf, 0, ((size_t)len + 1) * 2);
    h->len = len; h->flags = 1; h->ptr = buf;
    wr64(A(1), (uint64_t)(uintptr_t)buf);
    wr64(A(2), (uint64_t)(uintptr_t)h);
    RET(0);
}
static void WindowsPromoteStringBuffer_(CPU *c)      /* (buffer, HSTRING* out) */
{
    if (!A(0) || !A(1)) RET(0x80070057u);
    w64_hstr_t *h = ((w64_hstr_t *)AP(0)) - 1;
    h->flags = 1;
    wr64(A(1), (uint64_t)(uintptr_t)h);
    RET(0);
}
static void WindowsDeleteStringBuffer_(CPU *c)
{
    if (A(0)) free(((w64_hstr_t *)AP(0)) - 1);
    RET(0);
}

static void D3D12Unsup_(CPU *c) { RET(0x887A0004u); } /* DXGI_ERROR_UNSUPPORTED */
static void D3D12CreateDevice_(CPU *c) { if (A(3)) wr64(A(3), 0); RET(0x887A0004u); }

static const w64_export_t more_exports[] = {
    { "OLEAUT32.dll", "#2", SysAllocString_ }, { "OLEAUT32.dll", "SysAllocString", SysAllocString_ },
    { "OLEAUT32.dll", "#4", SysAllocStringLen_ }, { "OLEAUT32.dll", "SysAllocStringLen", SysAllocStringLen_ },
    { "OLEAUT32.dll", "#6", SysFreeString_ }, { "OLEAUT32.dll", "SysFreeString", SysFreeString_ },
    { "OLEAUT32.dll", "#7", SysStringLen_ }, { "OLEAUT32.dll", "SysStringLen", SysStringLen_ },
    { "OLEAUT32.dll", "#8", VariantInit_ }, { "OLEAUT32.dll", "#9", VariantClear_ },
    { "OLEAUT32.dll", "#12", OleNotImpl_ }, { "OLEAUT32.dll", "#15", OleNull_ }, { "OLEAUT32.dll", "#16", OleNotImpl_ },
    { "OLEAUT32.dll", "#17", OleNull_ }, { "OLEAUT32.dll", "#19", OleNotImpl_ }, { "OLEAUT32.dll", "#20", OleNotImpl_ },
    { "OLEAUT32.dll", "#23", OleNotImpl_ }, { "OLEAUT32.dll", "#24", OleNotImpl_ }, { "OLEAUT32.dll", "#77", OleNotImpl_ },
    { "KERNEL32.dll", "GetEnvironmentVariableW", GetEnvironmentVariableW_ },
    { "KERNEL32.dll", "K32GetModuleBaseNameW", K32GetModuleBaseNameW_ },
    { "KERNEL32.dll", "K32GetProcessMemoryInfo", K32GetProcessMemoryInfo_ },
    { "KERNEL32.dll", "ReadProcessMemory", ReadProcessMemory_ },
    { "KERNEL32.dll", "CreateToolhelp32Snapshot", FailInvalidHandle_ },
    { "KERNEL32.dll", "Thread32First", Fail0_ }, { "KERNEL32.dll", "Thread32Next", Fail0_ },
    { "KERNEL32.dll", "InitializeProcThreadAttributeList", InitProcThreadAttrList_ },
    { "KERNEL32.dll", "UpdateProcThreadAttribute", UpdateProcThreadAttr_ },
    { "KERNEL32.dll", "DeleteProcThreadAttributeList", DeleteProcThreadAttrList_ },
    { "KERNEL32.dll", "CancelIoEx", Fail0_ }, { "KERNEL32.dll", "PeekNamedPipe", Fail0_ },
    { "KERNEL32.dll", "OpenFileMappingW", Fail0_ }, { "KERNEL32.dll", "DeleteVolumeMountPointW", Fail0_ },
    { "KERNEL32.dll", "SetDllDirectoryW", Ok1_ },
    { "KERNEL32.dll", "LocalFileTimeToFileTime", CopyFileTime_ },
    { "KERNEL32.dll", "TzSpecificLocalTimeToSystemTime", TzLocalToSystem_ },
    { "WINMM.dll", "timeGetTime", timeGetTime_ },
    { "WINMM.dll", "waveOutGetNumDevs", ret0 }, { "WINMM.dll", "waveInGetNumDevs", ret0 },
    { "WINMM.dll", "waveOutOpen", mmsys_err }, { "WINMM.dll", "waveInOpen", mmsys_err },
    { "WINMM.dll", "waveOutGetDevCapsA", mmsys_err }, { "WINMM.dll", "waveOutGetDevCapsW", mmsys_err },
    { "WINMM.dll", "waveInGetDevCapsA", mmsys_err }, { "WINMM.dll", "waveInGetDevCapsW", mmsys_err },
    { "GDI32.dll", "GetDeviceCaps", GetDeviceCaps_ },
    { "GDI32.dll", "ChoosePixelFormat", ret0 }, { "GDI32.dll", "SetPixelFormat", ret0 }, { "GDI32.dll", "SwapBuffers", ret0 },
    { "IPHLPAPI.DLL", "GetAdaptersAddresses", iphlp_none }, { "IPHLPAPI.DLL", "GetNetworkParams", iphlp_none },
    { "IPHLPAPI.DLL", "GetIfEntry", iphlp_none },
    { "HID.DLL", "HidD_GetHidGuid", HidD_GetHidGuid_ },
    { "SETUPAPI.dll", "SetupDiGetClassDevsA", SetupDiGetClassDevsA_ },
    { "SETUPAPI.dll", "SetupDiDestroyDeviceInfoList", Ok1_ }, /* EnumDeviceInfo: engine_compat (all sets) */
    { "IMM32.dll", "ImmGetContext", ret0 }, { "IMM32.dll", "ImmReleaseContext", Ok1_ },
    { "IMM32.dll", "ImmAssociateContext", ret0 }, { "IMM32.dll", "ImmAssociateContextEx", Ok1_ },
    { "IMM32.dll", "ImmGetCompositionStringW", ret0 }, { "IMM32.dll", "ImmGetConversionStatus", ret0 },
    { "IMM32.dll", "ImmNotifyIME", ret0 }, { "IMM32.dll", "ImmSetCompositionStringW", ret0 },
    { "WINHTTP.dll", "WinHttpOpen", ret0 }, { "WINHTTP.dll", "WinHttpCloseHandle", Ok1_ },
    { "WINHTTP.dll", "WinHttpGetIEProxyConfigForCurrentUser", ret0 }, { "WINHTTP.dll", "WinHttpGetProxyForUrl", ret0 },
    { "CRYPT32.dll", "CertOpenStore", ret0 }, { "CRYPT32.dll", "CertCloseStore", Ok1_ },
    { "CRYPT32.dll", "CertFreeCertificateContext", Ok1_ }, { "CRYPT32.dll", "CertFreeCertificateChain", ret0 },
    { "CRYPT32.dll", "CertGetCertificateChain", ret0 }, { "CRYPT32.dll", "CertVerifyCertificateChainPolicy", ret0 },
    { "CRYPT32.dll", "CertAddEncodedCertificateToStore", ret0 },
    { "ADVAPI32.dll", "CryptCreateHash", ret0 }, { "ADVAPI32.dll", "CryptHashData", ret0 },
    { "ADVAPI32.dll", "CryptGetHashParam", ret0 }, { "ADVAPI32.dll", "CryptDestroyHash", Ok1_ },
    { "VERSION.dll", "GetFileVersionInfoA", ret0 }, { "VERSION.dll", "VerQueryValueA", ret0 },
    { "SHLWAPI.dll", "PathCanonicalizeW", PathCanonicalizeW_ },
    { "SHELL32.dll", "SHFileOperationW", SHFileOperationW_ },
    { "ole32.dll", "PropVariantCopy", PropVariantCopy_ },
    { "ole32.dll", "CoGetApartmentType", CoGetApartmentType_ },
    { "dbghelp.dll", "SymInitialize", ret0 }, { "dbghelp.dll", "SymFromAddr", ret0 },
    { "SHELL32.dll", "DllGetVersion", DllGetVersion_ }, { "COMCTL32.dll", "DllGetVersion", DllGetVersion_ },
    { "ntdll.dll", "RtlGetVersion", RtlGetVersion_ }, { "ntdll.dll", "RtlVerifyVersionInfo", RtlVerifyVersionInfo_ },
    { "SHCORE.dll", "GetDpiForMonitor", GetDpiForMonitor_ }, { "SHCORE.dll", "SetProcessDpiAwareness", SetProcessDpiAwareness_ },
    { "USER32.dll", "GetDpiForWindow", GetDpiForWindow_ }, { "USER32.dll", "SetProcessDpiAwarenessContext", Ok1b_ },
    { "USER32.dll", "SetProcessDPIAware", Ok1b_ },
    { "KERNEL32.dll", "AppPolicyGetProcessTerminationMethod", AppPolicyGetProcessTerminationMethod_ },
    { "KERNEL32.dll", "AppPolicyGetThreadInitializationType", AppPolicyGetThreadInitializationType_ },
    { "KERNEL32.dll", "SetThreadDescription", ret0 },
    { "UIAutomationCore.DLL", "UiaClientsAreListening", ret0 },
    { "UIAutomationCore.DLL", "UiaHostProviderFromHwnd", OleNotImpl_ },
    { "UIAutomationCore.DLL", "UiaReturnRawElementProvider", ret0 },
    { "UIAutomationCore.DLL", "UiaRaiseStructureChangedEvent", ret0 },
    { "UIAutomationCore.DLL", "UiaRaiseNotificationEvent", ret0 },
    { "UIAutomationCore.DLL", "UiaRaiseAutomationEvent", ret0 },
    { "UIAutomationCore.DLL", "UiaRaiseAutomationPropertyChangedEvent", ret0 },
    { "api-ms-win-core-winrt-robuffer-l1-1-0.dll", "RoGetBufferMarshaler", OleNotImpl_ },
    { "api-ms-win-core-winrt-error-l1-1-0.dll", "GetRestrictedErrorInfo", GetRestrictedErrorInfo_ },
    { "api-ms-win-core-winrt-error-l1-1-0.dll", "RoSetErrorReportingFlags", ret0 },
    { "api-ms-win-core-winrt-l1-1-0.dll", "RoInitialize", RoInitialize_ },
    { "api-ms-win-core-winrt-l1-1-0.dll", "RoUninitialize", RoUninitialize_ },
    { "api-ms-win-core-winrt-l1-1-0.dll", "RoGetActivationFactory", RoGetActivationFactory_ },
    { "api-ms-win-core-winrt-l1-1-0.dll", "RoActivateInstance", RoActivateInstance_ },
    { "api-ms-win-core-winrt-string-l1-1-0.dll", "WindowsCreateString", WindowsCreateString_ },
    { "api-ms-win-core-winrt-string-l1-1-0.dll", "WindowsCreateStringReference", WindowsCreateStringReference_ },
    { "api-ms-win-core-winrt-string-l1-1-0.dll", "WindowsDeleteString", WindowsDeleteString_ },
    { "api-ms-win-core-winrt-string-l1-1-0.dll", "WindowsDuplicateString", WindowsDuplicateString_ },
    { "api-ms-win-core-winrt-string-l1-1-0.dll", "WindowsGetStringRawBuffer", WindowsGetStringRawBuffer_ },
    { "api-ms-win-core-winrt-string-l1-1-0.dll", "WindowsCompareStringOrdinal", WindowsCompareStringOrdinal_ },
    { "api-ms-win-core-winrt-string-l1-1-0.dll", "WindowsGetStringLen", WindowsGetStringLen_ },
    { "api-ms-win-core-winrt-string-l1-1-0.dll", "WindowsIsStringEmpty", WindowsIsStringEmpty_ },
    { "api-ms-win-core-winrt-string-l1-1-0.dll", "WindowsStringHasEmbeddedNull", WindowsStringHasEmbeddedNull_ },
    { "api-ms-win-core-winrt-string-l1-1-0.dll", "WindowsPreallocateStringBuffer", WindowsPreallocateStringBuffer_ },
    { "api-ms-win-core-winrt-string-l1-1-0.dll", "WindowsPromoteStringBuffer", WindowsPromoteStringBuffer_ },
    { "api-ms-win-core-winrt-string-l1-1-0.dll", "WindowsDeleteStringBuffer", WindowsDeleteStringBuffer_ },
    { "combase.dll", "RoInitialize", RoInitialize_ },
    { "combase.dll", "RoUninitialize", RoUninitialize_ },
    { "combase.dll", "RoGetActivationFactory", RoGetActivationFactory_ },
    { "combase.dll", "RoActivateInstance", RoActivateInstance_ },
    { "combase.dll", "WindowsCreateString", WindowsCreateString_ },
    { "combase.dll", "WindowsCreateStringReference", WindowsCreateStringReference_ },
    { "combase.dll", "WindowsDeleteString", WindowsDeleteString_ },
    { "combase.dll", "WindowsDuplicateString", WindowsDuplicateString_ },
    { "combase.dll", "WindowsGetStringRawBuffer", WindowsGetStringRawBuffer_ },
    { "combase.dll", "WindowsCompareStringOrdinal", WindowsCompareStringOrdinal_ },
    { "combase.dll", "WindowsGetStringLen", WindowsGetStringLen_ },
    { "combase.dll", "WindowsIsStringEmpty", WindowsIsStringEmpty_ },
    { "combase.dll", "WindowsStringHasEmbeddedNull", WindowsStringHasEmbeddedNull_ },
    { "combase.dll", "WindowsPreallocateStringBuffer", WindowsPreallocateStringBuffer_ },
    { "combase.dll", "WindowsPromoteStringBuffer", WindowsPromoteStringBuffer_ },
    { "combase.dll", "WindowsDeleteStringBuffer", WindowsDeleteStringBuffer_ },
    { "d3d11.dll", "D3D11On12CreateDevice", OleNotImpl_ },
    { "d3d12.dll", "#101", D3D12CreateDevice_ },
    { "d3d12.dll", "D3D12CreateDevice", D3D12CreateDevice_ },
    { "d3d12.dll", "#102", D3D12Unsup_ },
    { "d3d12.dll", "D3D12GetDebugInterface", D3D12Unsup_ },
    { "d3d12.dll", "D3D12SerializeRootSignature", D3D12Unsup_ },
    { "d3d12.dll", "D3D12SerializeVersionedRootSignature", D3D12Unsup_ },
    { "d3d12.dll", "D3D12CreateRootSignatureDeserializer", D3D12Unsup_ },
    { "d3d12.dll", "D3D12CreateVersionedRootSignatureDeserializer", D3D12Unsup_ },
    { "IPHLPAPI.DLL", "IcmpCreateFile", FailInvalidHandle_ },
    { "IPHLPAPI.DLL", "IcmpSendEcho", ret0 },
    { "IPHLPAPI.DLL", "IcmpCloseHandle", Ok1_ },
    { "SHLWAPI.dll", "SHDeleteKeyW", ret0 },
    { 0 }
};
__attribute__((constructor(102))) static void win_more_init(void) { w64_register(more_exports); }
