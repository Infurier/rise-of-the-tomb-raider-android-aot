/*
 * engine_compat.c - Rise of the Tomb Raider (RE Engine, Win64) compatibility exports:
 *   - CONCRT140.dll _Concurrent_queue_base_v4 (ABI-exact vtable callbacks)
 *   - amd_ags_x64.dll (clean non-AMD fallback to standard D3D11)
 *   - SETUPAPI.dll / HID.DLL / D3DKMT* / IMM32 / WINHTTP / CRYPT32 / MFPlat / MFReadWrite
 *   - Missing UCRT (__stdio_common_vsscanf, towupper) & KERNEL32/USER32 helpers
 */
#define _GNU_SOURCE
#include "w64.h"
#include <ctype.h>
#include <math.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <wctype.h>

extern void w64_shutdown(int code);

/* ---- CONCRT140.dll: Concurrency::details::_Concurrent_queue_base_v4 ---- */
typedef struct cq_node {
    struct cq_node *next;
    uint64_t _pad;
    uint8_t page[16]; /* 16-byte _Page header followed by item_size bytes */
} cq_node_t;

typedef struct {
    pthread_mutex_t mu;
    cq_node_t *head;
    cq_node_t *tail;
    size_t item_size;
} cq_rep_t;

static cq_rep_t *cq_get_rep(uint64_t self)
{
    return (cq_rep_t *)(uintptr_t)rd64(self + 0x08);
}

static void concrt_cq_ctor_(CPU *c)
{
    uint64_t self = A(0);
    size_t item_size = (size_t)A(1);
    cq_rep_t *rep = (cq_rep_t *)calloc(1, sizeof(*rep));
    pthread_mutex_init(&rep->mu, NULL);
    rep->item_size = item_size ? item_size : 16;
    wr64(self + 0x08, (uint64_t)(uintptr_t)rep);
    wr64(self + 0x10, (uint64_t)rep->item_size);
    wr64(self + 0x18, 1); /* _M_items_per_page = 1 */
    RET(self);
}

static void concrt_cq_clear_impl(CPU *c, uint64_t self)
{
    cq_rep_t *rep = cq_get_rep(self);
    if (!rep) return;
    for (;;) {
        pthread_mutex_lock(&rep->mu);
        cq_node_t *n = rep->head;
        if (n) {
            rep->head = n->next;
            if (!rep->head) rep->tail = NULL;
        }
        pthread_mutex_unlock(&rep->mu);
        if (!n) break;
        uint64_t vt = rd64(self);
        uint64_t assign_destroy = vt ? rd64(vt + 16) : 0;
        if (assign_destroy)
            w64_call(c, assign_destroy, 4, self, 0, (uint64_t)(uintptr_t)n->page, 0);
        free(n);
    }
}

static void concrt_cq_finish_clear_(CPU *c)
{
    concrt_cq_clear_impl(c, A(0));
    RETV();
}

static void concrt_cq_dtor_(CPU *c)
{
    uint64_t self = A(0);
    cq_rep_t *rep = cq_get_rep(self);
    if (rep) {
        concrt_cq_clear_impl(c, self);
        pthread_mutex_destroy(&rep->mu);
        free(rep);
        wr64(self + 0x08, 0);
    }
    RETV();
}

static void concrt_cq_push_(CPU *c)
{
    uint64_t self = A(0), src = A(1);
    cq_rep_t *rep = cq_get_rep(self);
    if (!rep) RETV();
    cq_node_t *n = (cq_node_t *)calloc(1, sizeof(cq_node_t) + rep->item_size + 16);
    uint64_t vt = rd64(self);
    uint64_t copy_fn = vt ? rd64(vt + 8) : 0; /* vtable[1] = _Copy_item */
    if (copy_fn)
        w64_call(c, copy_fn, 4, self, (uint64_t)(uintptr_t)n->page, 0, src);
    else if (src)
        memcpy(n->page + 16, (const void *)(uintptr_t)src, rep->item_size);
    pthread_mutex_lock(&rep->mu);
    if (rep->tail) rep->tail->next = n;
    else rep->head = n;
    rep->tail = n;
    pthread_mutex_unlock(&rep->mu);
    RETV();
}

static void concrt_cq_pop_(CPU *c)
{
    uint64_t self = A(0), dst = A(1);
    cq_rep_t *rep = cq_get_rep(self);
    if (!rep) RET(0);
    pthread_mutex_lock(&rep->mu);
    cq_node_t *n = rep->head;
    if (n) {
        rep->head = n->next;
        if (!rep->head) rep->tail = NULL;
    }
    pthread_mutex_unlock(&rep->mu);
    if (!n) RET(0);
    uint64_t vt = rd64(self);
    uint64_t assign_destroy = vt ? rd64(vt + 16) : 0; /* vtable[2] = _Assign_and_destroy_item */
    if (assign_destroy)
        w64_call(c, assign_destroy, 4, self, dst, (uint64_t)(uintptr_t)n->page, 0);
    else if (dst)
        memcpy((void *)(uintptr_t)dst, n->page + 16, rep->item_size);
    free(n);
    RET(1);
}

static void concrt_cq_empty_(CPU *c)
{
    uint64_t self = A(0);
    cq_rep_t *rep = cq_get_rep(self);
    if (!rep) RET(1);
    pthread_mutex_lock(&rep->mu);
    int empty = (rep->head == NULL);
    pthread_mutex_unlock(&rep->mu);
    RET(empty ? 1 : 0);
}

static void concrt_cq_throw_(CPU *c)
{
    w64_log("[concrt140] _Internal_throw_exception called");
    RETV();
}

/* ---- UCRT: __stdio_common_vsscanf / __stdio_common_vswscanf / towupper ---- */
static void crt_vsscanf_(CPU *c)
{
    /* int __stdio_common_vsscanf(uint64_t opts, const char *buf, size_t buflen,
     *                            const char *fmt, _locale_t loc, va_list ap) */
    const char *buf = AS(1);
    size_t buflen = (size_t)A(2);
    const char *fmt = AS(3);
    const uint64_t *ap = (const uint64_t *)AP(5);
    if (!buf || !fmt) RET(-1);
    char stack_tmp[1024];
    char *sbuf = stack_tmp;
    if (buflen != (size_t)-1 && buflen < sizeof(stack_tmp) - 1) {
        size_t n = strnlen(buf, buflen);
        memcpy(stack_tmp, buf, n);
        stack_tmp[n] = 0;
    } else if (buflen == (size_t)-1) {
        sbuf = (char *)buf;
    } else {
        size_t n = strnlen(buf, buflen);
        sbuf = (char *)malloc(n + 1);
        memcpy(sbuf, buf, n);
        sbuf[n] = 0;
    }
    /* Pass up to 16 pointer arguments from Win64 va_list (each slot is 8-byte pointer). */
    void *p[16] = {0};
    if (ap) {
        int nspec = 0;
        for (const char *q = fmt; *q && nspec < 16; q++) {
            if (*q == '%') {
                q++;
                if (*q == '%' || *q == 0) continue;
                if (*q == '*') continue;
                p[nspec] = (void *)(uintptr_t)ap[nspec];
                nspec++;
            }
        }
    }
    int r = sscanf(sbuf, fmt,
                   p[0], p[1], p[2], p[3], p[4], p[5], p[6], p[7],
                   p[8], p[9], p[10], p[11], p[12], p[13], p[14], p[15]);
    if (sbuf != stack_tmp && sbuf != buf) free(sbuf);
    RET((uint32_t)r);
}

static void crt_vswscanf_(CPU *c)
{
    const uint16_t *wbuf = AW(1);
    const uint16_t *wfmt = AW(3);
    const uint64_t *ap = (const uint64_t *)AP(5);
    if (!wbuf || !wfmt) RET(-1);
    char *buf = w16_to_utf8(wbuf, -1);
    char *fmt = w16_to_utf8(wfmt, -1);
    void *p[16] = {0};
    if (ap && fmt) {
        int nspec = 0;
        for (const char *q = fmt; *q && nspec < 16; q++) {
            if (*q == '%') {
                q++;
                if (*q == '%' || *q == 0) continue;
                if (*q == '*') continue;
                p[nspec] = (void *)(uintptr_t)ap[nspec];
                nspec++;
            }
        }
    }
    int r = (buf && fmt) ? sscanf(buf, fmt,
                   p[0], p[1], p[2], p[3], p[4], p[5], p[6], p[7],
                   p[8], p[9], p[10], p[11], p[12], p[13], p[14], p[15]) : -1;
    free(buf);
    free(fmt);
    RET((uint32_t)r);
}

static void crt_towupper_(CPU *c)
{
    uint16_t ch = (uint16_t)A(0);
    if (ch >= 'a' && ch <= 'z') RET(ch - 32);
    RET((uint16_t)towupper(ch));
}

static void crt_towlower_(CPU *c)
{
    uint16_t ch = (uint16_t)A(0);
    if (ch >= 'A' && ch <= 'Z') RET(ch + 32);
    RET((uint16_t)towlower(ch));
}

static void crt_wcslwr_(CPU *c)
{
    uint16_t *s = (uint16_t *)AP(0);
    if (s) {
        for (uint16_t *p = s; *p; p++) {
            if (*p >= 'A' && *p <= 'Z') *p += 32;
            else if (*p >= 128) *p = (uint16_t)towlower(*p);
        }
    }
    RET(A(0));
}

static void crt_wcsupr_(CPU *c)
{
    uint16_t *s = (uint16_t *)AP(0);
    if (s) {
        for (uint16_t *p = s; *p; p++) {
            if (*p >= 'a' && *p <= 'z') *p -= 32;
            else if (*p >= 128) *p = (uint16_t)towupper(*p);
        }
    }
    RET(A(0));
}

static void crt_wcsncat_s_(CPU *c)
{
    /* errno_t wcsncat_s(wchar_t *dst, size_t dstsz, const wchar_t *src, size_t count) */
    uint16_t *dst = (uint16_t *)AP(0);
    size_t dstsz = (size_t)A(1);
    const uint16_t *src = AW(2);
    size_t count = (size_t)A(3);
    if (!dst || !dstsz) RET(22); /* EINVAL */
    size_t dlen = 0;
    while (dlen < dstsz && dst[dlen]) dlen++;
    if (dlen >= dstsz) { dst[0] = 0; RET(22); }
    if (src) {
        size_t i = 0;
        while (src[i] && i < count && dlen + i + 1 < dstsz) {
            dst[dlen + i] = src[i];
            i++;
        }
        dst[dlen + i] = 0;
    }
    RET(0);
}

static void crt_ldiv_(CPU *c)
{
    int32_t num = AI(0), den = AI(1);
    int32_t q = den ? (num / den) : 0;
    int32_t r = den ? (num % den) : 0;
    RET((uint64_t)(uint32_t)q | ((uint64_t)(uint32_t)r << 32));
}

static void m_exp2f_(CPU *c) { RETF(exp2f(AF(0))); }
static void m_log2f_(CPU *c) { RETF(log2f(AF(0))); }
static void m_log2l_(CPU *c) { RETD(log2(AD(0))); }
static void m_cbrtf_(CPU *c) { RETF(cbrtf(AF(0))); }
static void m_copysignf_(CPU *c) { RETF(copysignf(AF(0), AF(1))); }
static void m_hypotf_(CPU *c) { RETF(hypotf(AF(0), AF(1))); }
static void m_ceilf_(CPU *c) { RETF(ceilf(AF(0))); }
static void m_sinhf_(CPU *c) { RETF(sinhf(AF(0))); }
static void m_coshf_(CPU *c) { RETF(coshf(AF(0))); }
static void m_tanhf_(CPU *c) { RETF(tanhf(AF(0))); }
static void m_sinh_(CPU *c) { RETD(sinh(AD(0))); }
static void m_cosh_(CPU *c) { RETD(cosh(AD(0))); }
static void m_tanh_(CPU *c) { RETD(tanh(AD(0))); }
static void m_dsign_(CPU *c) { RET(signbit(AD(0)) ? 1 : 0); }
static void m_dtest_(CPU *c)
{
    double v = A(0) ? *(const double *)AP(0) : 0.0;
    int cls = fpclassify(v);
    RET(cls == FP_NAN ? 2 : cls == FP_INFINITE ? 1 : cls == FP_ZERO ? 0 : cls == FP_SUBNORMAL ? -2 : -1);
}
static void m_fpclass_(CPU *c)
{
    double v = AD(0);
    if (isnan(v)) RET(0x0002);
    if (isinf(v)) RET(signbit(v) ? 0x0004 : 0x0200);
    if (v == 0.0) RET(signbit(v) ? 0x0020 : 0x0040);
    RET(signbit(v) ? 0x0008 : 0x0100);
}

static void crt_wcsncat_(CPU *c)
{
    uint16_t *dst = (uint16_t *)AP(0);
    const uint16_t *src = AW(1);
    size_t count = (size_t)A(2);
    if (dst && src) {
        size_t dl = 0; while (dst[dl]) dl++;
        size_t i = 0;
        while (i < count && src[i]) { dst[dl + i] = src[i]; i++; }
        dst[dl + i] = 0;
    }
    RET(A(0));
}
static void crt_itow_s_(CPU *c)
{
    int32_t val = AI(0);
    uint16_t *buf = (uint16_t *)AP(1);
    size_t cap = (size_t)A(2);
    int32_t radix = AI(3);
    if (!buf || cap == 0 || radix < 2 || radix > 36) RET(22); /* EINVAL */
    char tmp[40];
    if (radix == 10) snprintf(tmp, sizeof tmp, "%d", val);
    else if (radix == 16) snprintf(tmp, sizeof tmp, "%x", (uint32_t)val);
    else {
        uint32_t u = (uint32_t)val;
        int n = 0;
        do {
            uint32_t d = u % (uint32_t)radix;
            tmp[n++] = (char)(d < 10 ? '0' + d : 'a' + (d - 10));
            u /= (uint32_t)radix;
        } while (u && n < 38);
        for (int i = 0; i < n / 2; i++) { char t = tmp[i]; tmp[i] = tmp[n - 1 - i]; tmp[n - 1 - i] = t; }
        tmp[n] = 0;
    }
    size_t len = strlen(tmp);
    if (len + 1 > cap) { buf[0] = 0; RET(34); /* ERANGE */ }
    for (size_t i = 0; i <= len; i++) buf[i] = (uint16_t)(unsigned char)tmp[i];
    RET(0);
}

/* ---- KERNEL32 additions ---- */
static void k32_SetProcessAffinityMask_(CPU *c) { RET(1); }
static void k32_FileTimeToLocalFileTime_(CPU *c)
{
    if (A(0) && A(1)) wr64(A(1), rd64(A(0)));
    RET(1);
}
static void k32_GetUserDefaultLangID_(CPU *c) { RET(0x0409); /* en-US */ }
static void xinput_GetKeystroke_(CPU *c) { RET(0x000010D2u); /* ERROR_EMPTY */ }
static void iphlp_NotifyAddrChange_(CPU *c) { RET(997); /* ERROR_IO_PENDING */ }
static void k32_GetLargePageMinimum_(CPU *c) { RET(0); }
static void k32_ProcessIdToSessionId_(CPU *c) { if (A(1)) wr32(A(1), 1); RET(1); }
static void k32_CreateToolhelp32Snapshot_(CPU *c) { RET(0xFFFFFFFFFFFFFFFFull); }
static void k32_Module32FirstW_(CPU *c) { RET(0); }
static void k32_Module32NextW_(CPU *c) { RET(0); }
static void k32_K32EnumProcessModules_(CPU *c) { if (A(3)) wr32(A(3), 0); RET(1); }
static void k32_K32GetModuleFileNameExA_(CPU *c)
{
    static const char *p = "C:\\Game\\ROTTR.exe";
    uint32_t sz = AU(3);
    if (A(2) && sz > 0) {
        size_t n = strlen(p);
        if (n >= sz) n = sz - 1;
        memcpy(AP(2), p, n); ((char *)AP(2))[n] = 0;
        RET((uint32_t)n);
    }
    RET(0);
}
static void k32_WriteProcessMemory_(CPU *c)
{
    uint64_t dst = A(1), src = A(2), sz = A(3), out = A(4);
    if (dst && src && sz) memcpy((void *)(uintptr_t)dst, (const void *)(uintptr_t)src, (size_t)sz);
    if (out) wr64(out, sz);
    RET(1);
}
static void k32_FatalAppExitW_(CPU *c)
{
    char *msg = A(1) ? w16_to_utf8(AW(1), -1) : NULL;
    w64_log("[rottr] FatalAppExitW: %s", msg ? msg : "");
    free(msg);
    w64_shutdown(1);
}

/* ---- SETUPAPI.dll / HID.DLL (clean empty device list) ---- */
static void ret_zero_(CPU *c) { RET(0); }
static void ret_one_(CPU *c) { RET(1); }
static void ret_enotimpl_(CPU *c) { RET(0x80004001u); } /* E_NOTIMPL */
static void ret_nt_notimpl_(CPU *c) { RET(0xC0000002u); } /* STATUS_NOT_IMPLEMENTED */
static void hid_GetHidGuid_(CPU *c)
{
    /* {4D1E55B2-F16F-11CF-88CB-001111000030} */
    static const uint8_t guid[16] = {
        0xb2,0x55,0x1e,0x4d, 0x6f,0xf1, 0xcf,0x11, 0x88,0xcb, 0x00,0x11,0x11,0x00,0x00,0x30
    };
    if (A(0)) memcpy(AP(0), guid, 16);
    RETV();
}

static void hid_GetAttributes_(CPU *c)
{   /* HIDD_ATTRIBUTES {ULONG Size; USHORT VendorID, ProductID, VersionNumber} */
    if (!A(1)) RET(0);
    wr32(A(1), 12); wr16(A(1) + 4, 0x045E); wr16(A(1) + 6, 0x028E); wr16(A(1) + 8, 0x0114);
    w64_log("[hid] HidD_GetAttributes -> VID=045e PID=028e (Xbox 360 Controller)");
    RET(1);
}
/* ---- amd_ags_x64.dll (report no AMD driver so RE Engine uses standard D3D11) ---- */
static void ags_Init5_(CPU *c)
{
    /* AGS 5.x: agsInit(AGSContext **context, const AGSConfiguration *config, AGSGPUInfo *gpuInfo) */
    if (A(0)) wr64(A(0), 0);
    RET(4); /* AGS_NO_AMD_DRIVER_INSTALLED */
}
static void ags_Initialize_(CPU *c)
{
    /* AGS 6.x: agsInitialize(int agsVersion, const AGSConfiguration *config, AGSContext **context, AGSGPUInfo *gpuInfo) */
    if (A(2)) wr64(A(2), 0);
    RET(4); /* AGS_NO_AMD_DRIVER_INSTALLED */
}
static void ags_DeInitialize_(CPU *c) { RET(0); }
static void ags_Fail_(CPU *c) { RET(1); }

/* ---- USER32 display config / raw input helpers ---- */
static void u32_GetDisplayConfigBufferSizes_(CPU *c) { RET(50); /* ERROR_NOT_SUPPORTED */ }
static void u32_QueryDisplayConfig_(CPU *c) { RET(50); }
static void u32_DisplayConfigGetDeviceInfo_(CPU *c) { RET(50); }
static void u32_GetRegisteredRawInputDevices_(CPU *c) { if (A(1)) wr32(A(1), 0); RET(0); }
static void u32_SetRect_(CPU *c)
{
    if (A(0)) {
        wr32(A(0) + 0, AU(1)); wr32(A(0) + 4, AU(2));
        wr32(A(0) + 8, AU(3)); wr32(A(0) + 12, AU(4));
    }
    RET(1);
}
static void u32_AdjustWindowRect_(CPU *c) { RET(1); }
static void u32_IsWindowEnabled_(CPU *c) { RET(1); }
static void u32_SetActiveWindow_(CPU *c) { RET(A(0)); }
static void u32_GetWindow_(CPU *c) { RET(0); }
static void u32_CallWindowProcW_(CPU *c) { RET(0); }
static void u32_SendInput_(CPU *c) { RET(AU(0)); }

/* ---- MFPlat / MFReadWrite clean-room COM shim (IMFAttributes, IMFMediaType, IMFByteStream, IMFSourceReader, IMFDXGIDeviceManager) ---- */
typedef struct { uint32_t d1; uint16_t d2, d3; uint8_t d4[8]; } mf_guid_t;
static const mf_guid_t MF_MT_MAJOR_TYPE_         = { 0x48eba18e, 0xf8c9, 0x4687, { 0xbf,0x11,0x0a,0x74,0xc9,0xf9,0x6a,0x8f } };
static const mf_guid_t MF_MT_SUBTYPE_            = { 0xf7e34c9a, 0x42e8, 0x4714, { 0xb7,0x4b,0xcb,0x29,0xd7,0x2c,0x35,0xe5 } };
static const mf_guid_t MF_MT_FRAME_SIZE_         = { 0x1652c33d, 0xd6b2, 0x4012, { 0xb8,0x34,0x72,0x03,0x08,0x49,0xa3,0x7d } };
static const mf_guid_t MF_MT_FRAME_RATE_         = { 0xc459a2e8, 0x3d2c, 0x4e44, { 0xb1,0x32,0xfe,0xe5,0x15,0x6c,0x7b,0xb0 } };
static const mf_guid_t MF_MT_PIXEL_ASPECT_RATIO_ = { 0xc6376a1e, 0x8d0a, 0x4027, { 0xbe,0x45,0x6d,0x9a,0x0a,0xd3,0x9b,0xb6 } };
static const mf_guid_t MF_MT_DEFAULT_STRIDE_     = { 0x644b4e48, 0x1e02, 0x4516, { 0xb0,0xeb,0xc0,0x1c,0xa9,0xd4,0x9a,0xc6 } };
static const mf_guid_t MF_MT_AUDIO_CHANNELS_     = { 0x37e48bf5, 0x645e, 0x4c5b, { 0x89,0xde,0xad,0xa9,0xe2,0x9b,0x69,0x6a } };
static const mf_guid_t MF_MT_AUDIO_RATE_         = { 0x5faeeae7, 0x0290, 0x4c31, { 0x9e,0x8a,0xc5,0x34,0xf6,0x8d,0x9d,0xba } };
static const mf_guid_t MF_MT_AUDIO_BITS_         = { 0xf2deb57f, 0x40fa, 0x4764, { 0xaa,0x33,0xed,0x4f,0x2d,0x1f,0xf6,0x69 } };
static const mf_guid_t MFMediaType_Video_        = { 0x73646976, 0x0000, 0x0010, { 0x80,0x00,0x00,0xaa,0x00,0x38,0x9b,0x71 } };
static const mf_guid_t MFMediaType_Audio_        = { 0x73647561, 0x0000, 0x0010, { 0x80,0x00,0x00,0xaa,0x00,0x38,0x9b,0x71 } };
static const mf_guid_t MFVideoFormat_NV12_       = { 0x3231564e, 0x0000, 0x0010, { 0x80,0x00,0x00,0xaa,0x00,0x38,0x9b,0x71 } };
static const mf_guid_t MFAudioFormat_PCM_        = { 0x00000001, 0x0000, 0x0010, { 0x80,0x00,0x00,0xaa,0x00,0x38,0x9b,0x71 } };

typedef struct {
    mf_guid_t key;
    int kind; /* 1=u32, 2=u64, 3=guid, 4=ptr, 5=dbl */
    uint64_t val;
    mf_guid_t gval;
} mf_attr_kv_t;

typedef struct {
    uint64_t vtbl;
    int32_t refs;
    int kind; /* 0=attr/mediatype, 1=bytestream, 2=sourcereader, 3=dxgimgr, 4=sample, 5=buffer */
    int nkv;
    uint32_t read_seq;
    uint64_t sample_ts;
    int is_audio;
    uint8_t *buf_data;
    uint32_t buf_len;
    mf_attr_kv_t kv[32];
    uint8_t wfx[24]; /* WAVEFORMATEX for IMFAudioMediaType::GetAudioFormat */
} mf_obj_t;

static uint64_t g_mf_vt_attr[40];
static uint64_t g_mf_vt_bs[20];
static uint64_t g_mf_vt_sr[16];
static uint64_t g_mf_vt_dxgi[12];
static uint64_t g_mf_vt_sample[46];
static uint64_t g_mf_vt_buf[10];
static pthread_once_t g_mf_once = PTHREAD_ONCE_INIT;
static uint8_t g_mf_black_nv12[640 * 360 * 3 / 2];
static uint8_t g_mf_silent_pcm[6400]; /* ~33.3 ms @ 48 kHz 16-bit stereo */
static int g_mf_bufs_ready;

static mf_attr_kv_t *mf_find_kv(mf_obj_t *o, const mf_guid_t *k, int create)
{
    if (!o || !k) return NULL;
    for (int i = 0; i < o->nkv; i++)
        if (memcmp(&o->kv[i].key, k, 16) == 0) return &o->kv[i];
    if (!create || o->nkv >= 32) return NULL;
    mf_attr_kv_t *e = &o->kv[o->nkv++];
    memset(e, 0, sizeof *e);
    memcpy(&e->key, k, 16);
    return e;
}

static void mf_set_u32_raw(mf_obj_t *o, const mf_guid_t *k, uint32_t v)
{
    mf_attr_kv_t *e = mf_find_kv(o, k, 1);
    if (e) { e->kind = 1; e->val = v; }
}
static void mf_set_u64_raw(mf_obj_t *o, const mf_guid_t *k, uint64_t v)
{
    mf_attr_kv_t *e = mf_find_kv(o, k, 1);
    if (e) { e->kind = 2; e->val = v; }
}
static void mf_set_guid_raw(mf_obj_t *o, const mf_guid_t *k, const mf_guid_t *v)
{
    mf_attr_kv_t *e = mf_find_kv(o, k, 1);
    if (e && v) { e->kind = 3; memcpy(&e->gval, v, 16); }
}

static mf_obj_t *mf_new_obj(int kind, uint64_t *vt)
{
    mf_obj_t *o = (mf_obj_t *)calloc(1, sizeof(*o));
    o->vtbl = (uint64_t)(uintptr_t)vt;
    o->refs = 1;
    o->kind = kind;
    /* Standard 48 kHz 16-bit stereo PCM WAVEFORMATEX */
    uint16_t fmt = 1, ch = 2, align = 4, bits = 16, cb = 0;
    uint32_t rate = 48000, avg = 48000 * 4;
    memcpy(o->wfx + 0, &fmt, 2); memcpy(o->wfx + 2, &ch, 2);
    memcpy(o->wfx + 4, &rate, 4); memcpy(o->wfx + 8, &avg, 4);
    memcpy(o->wfx + 12, &align, 2); memcpy(o->wfx + 14, &bits, 2);
    memcpy(o->wfx + 16, &cb, 2);
    return o;
}

static mf_obj_t *mf_new_video_type(void)
{
    mf_obj_t *o = mf_new_obj(0, g_mf_vt_attr);
    mf_set_guid_raw(o, &MF_MT_MAJOR_TYPE_, &MFMediaType_Video_);
    mf_set_guid_raw(o, &MF_MT_SUBTYPE_, &MFVideoFormat_NV12_);
    mf_set_u64_raw(o, &MF_MT_FRAME_SIZE_, (640ull << 32) | 360ull);
    mf_set_u64_raw(o, &MF_MT_FRAME_RATE_, (30ull << 32) | 1ull);
    mf_set_u64_raw(o, &MF_MT_PIXEL_ASPECT_RATIO_, (1ull << 32) | 1ull);
    mf_set_u32_raw(o, &MF_MT_DEFAULT_STRIDE_, 640u);
    return o;
}

static mf_obj_t *mf_new_audio_type(void)
{
    mf_obj_t *o = mf_new_obj(0, g_mf_vt_attr);
    mf_set_guid_raw(o, &MF_MT_MAJOR_TYPE_, &MFMediaType_Audio_);
    mf_set_guid_raw(o, &MF_MT_SUBTYPE_, &MFAudioFormat_PCM_);
    mf_set_u32_raw(o, &MF_MT_AUDIO_CHANNELS_, 2u);
    mf_set_u32_raw(o, &MF_MT_AUDIO_RATE_, 48000u);
    mf_set_u32_raw(o, &MF_MT_AUDIO_BITS_, 16u);
    return o;
}

static void mf_QI_(CPU *c)
{
    mf_obj_t *o = (mf_obj_t *)AP(0);
    if (!o || !A(2)) RET(0x80004003u);
    __atomic_add_fetch(&o->refs, 1, __ATOMIC_RELAXED);
    wr64(A(2), (uint64_t)(uintptr_t)o);
    RET(0);
}
static void mf_AddRef_(CPU *c)
{
    mf_obj_t *o = (mf_obj_t *)AP(0);
    RET(o ? (uint32_t)__atomic_add_fetch(&o->refs, 1, __ATOMIC_RELAXED) : 0);
}
static void mf_Release_(CPU *c)
{
    mf_obj_t *o = (mf_obj_t *)AP(0);
    if (!o) RET(0);
    int32_t r = __atomic_sub_fetch(&o->refs, 1, __ATOMIC_ACQ_REL);
    if (o->kind == 2 && r <= 0) w64_log("[mf] SourceReader::Release (reads=%u)", o->read_seq);
    if (r <= 0) { free(o); RET(0); }
    RET((uint32_t)r);
}
static void mf_ok_(CPU *c) { RET(0); }
static void mf_attr_GetUINT32_(CPU *c)
{
    mf_obj_t *o = (mf_obj_t *)AP(0);
    const mf_guid_t *k = (const mf_guid_t *)AP(1);
    mf_attr_kv_t *e = mf_find_kv(o, k, 0);
    if (e && A(2)) { wr32(A(2), (uint32_t)e->val); RET(0); }
    if (A(2)) wr32(A(2), 0);
    RET(0xC00D36E6u); /* MF_E_ATTRIBUTENOTFOUND */
}
static void mf_attr_GetUINT64_(CPU *c)
{
    mf_obj_t *o = (mf_obj_t *)AP(0);
    const mf_guid_t *k = (const mf_guid_t *)AP(1);
    mf_attr_kv_t *e = mf_find_kv(o, k, 0);
    if (e && A(2)) { wr64(A(2), e->val); RET(0); }
    if (k && A(2)) {
        if (memcmp(k, &MF_MT_FRAME_SIZE_, 16) == 0) { wr64(A(2), (640ull << 32) | 360ull); RET(0); }
        if (memcmp(k, &MF_MT_FRAME_RATE_, 16) == 0) { wr64(A(2), (30ull << 32) | 1ull); RET(0); }
        if (memcmp(k, &MF_MT_PIXEL_ASPECT_RATIO_, 16) == 0) { wr64(A(2), (1ull << 32) | 1ull); RET(0); }
        wr64(A(2), 0);
    }
    RET(0xC00D36E6u);
}
static void mf_attr_GetGUID_(CPU *c)
{
    mf_obj_t *o = (mf_obj_t *)AP(0);
    const mf_guid_t *k = (const mf_guid_t *)AP(1);
    mf_attr_kv_t *e = mf_find_kv(o, k, 0);
    if (e && A(2)) { memcpy(AP(2), &e->gval, 16); RET(0); }
    if (A(2)) memset(AP(2), 0, 16);
    RET(0xC00D36E6u);
}
static void mf_attr_SetUINT32_(CPU *c) { mf_set_u32_raw((mf_obj_t *)AP(0), (const mf_guid_t *)AP(1), AU(2)); RET(0); }
static void mf_attr_SetUINT64_(CPU *c) { mf_set_u64_raw((mf_obj_t *)AP(0), (const mf_guid_t *)AP(1), A(2)); RET(0); }
static void mf_attr_SetGUID_(CPU *c) { mf_set_guid_raw((mf_obj_t *)AP(0), (const mf_guid_t *)AP(1), (const mf_guid_t *)AP(2)); RET(0); }
static void mf_attr_SetUnknown_(CPU *c)
{
    mf_attr_kv_t *e = mf_find_kv((mf_obj_t *)AP(0), (const mf_guid_t *)AP(1), 1);
    if (e) { e->kind = 4; e->val = A(2); }
    RET(0);
}
static void mf_attr_GetCount_(CPU *c)
{
    mf_obj_t *o = (mf_obj_t *)AP(0);
    if (A(1)) wr32(A(1), o ? (uint32_t)o->nkv : 0);
    RET(0);
}
static void mf_mt_GetMajorType_(CPU *c)
{
    mf_obj_t *o = (mf_obj_t *)AP(0);
    mf_attr_kv_t *e = mf_find_kv(o, &MF_MT_MAJOR_TYPE_, 0);
    if (A(1)) memcpy(AP(1), e ? &e->gval : &MFMediaType_Video_, 16);
    RET(0);
}
static void mf_mt_GetAudioFormat_(CPU *c)
{
    mf_obj_t *o = (mf_obj_t *)AP(0);
    RET(o ? (uint64_t)(uintptr_t)o->wfx : 0);
}
static void mf_sr_GetStreamSelection_(CPU *c) { if (A(2)) wr32(A(2), 1); RET(0); }
static void mf_sr_SetStreamSelection_(CPU *c) { RET(0); }
static void mf_sr_GetNativeMediaType_(CPU *c)
{
    uint32_t stream = AU(1), idx = AU(2);
    if (!A(3)) RET(0x80004003u);
    if (idx > 0) { wr64(A(3), 0); RET(0xC00D36B9u); /* MF_E_NO_MORE_TYPES */ }
    if (stream == 0 || stream == 0xFFFFFFFCu) {
        wr64(A(3), (uint64_t)(uintptr_t)mf_new_video_type());
        RET(0);
    }
    if (stream == 1 || stream == 0xFFFFFFFDu) {
        wr64(A(3), (uint64_t)(uintptr_t)mf_new_audio_type());
        RET(0);
    }
    wr64(A(3), 0);
    RET(0xC00D36B9u); /* terminates RE Engine stream scan cleanly */
}
static void mf_sr_GetCurrentMediaType_(CPU *c)
{
    uint32_t stream = AU(1);
    if (!A(2)) RET(0x80004003u);
    if (stream == 1 || stream == 0xFFFFFFFDu) {
        wr64(A(2), (uint64_t)(uintptr_t)mf_new_audio_type());
        RET(0);
    }
    wr64(A(2), (uint64_t)(uintptr_t)mf_new_video_type());
    RET(0);
}
static void mf_buf_QI_(CPU *c)
{
    /* Return E_NOINTERFACE for IMF2DBuffer / IMF2DBuffer2 so RE Engine uses linear IMFMediaBuffer::Lock(). */
    if (A(2)) wr64(A(2), 0);
    RET(0x80004002u); /* E_NOINTERFACE */
}
static void mf_buf_Lock_(CPU *c)
{
    mf_obj_t *o = (mf_obj_t *)AP(0);
    if (!o || !A(1)) RET(0x80004003u);
    wr64(A(1), (uint64_t)(uintptr_t)o->buf_data);
    if (A(2)) wr32(A(2), o->buf_len);
    if (A(3)) wr32(A(3), o->buf_len);
    RET(0);
}
static void mf_buf_GetLen_(CPU *c)
{
    mf_obj_t *o = (mf_obj_t *)AP(0);
    if (A(1)) wr32(A(1), o ? o->buf_len : 0u);
    RET(0);
}
#define MF_SHIM_FRAMES   16u
#define MF_FRAME_HNS     333333ull /* 33.33 ms @ 30 fps (100-ns units) */
#define MF_TOTAL_DUR_HNS ((uint64_t)MF_SHIM_FRAMES * MF_FRAME_HNS)

static mf_obj_t *mf_new_sample(int is_audio, uint64_t ts)
{
    if (!g_mf_bufs_ready) {
        memset(g_mf_black_nv12, 16, 640 * 360);                   /* black Y plane */
        memset(g_mf_black_nv12 + 640 * 360, 128, 640 * 180);      /* neutral UV plane */
        memset(g_mf_silent_pcm, 0, sizeof g_mf_silent_pcm);
        g_mf_bufs_ready = 1;
    }
    mf_obj_t *s = mf_new_obj(4, g_mf_vt_sample);
    s->is_audio = is_audio;
    s->sample_ts = ts;
    return s;
}
static void mf_sample_GetTime_(CPU *c)
{
    mf_obj_t *s = (mf_obj_t *)AP(0);
    if (A(1)) wr64(A(1), s ? s->sample_ts : 0ull);
    RET(0);
}
static void mf_sample_GetDur_(CPU *c) { if (A(1)) wr64(A(1), MF_FRAME_HNS); RET(0); }
static void mf_sample_GetBufCount_(CPU *c) { if (A(1)) wr32(A(1), 1u); RET(0); }
static void mf_sample_GetBufByIdx_(CPU *c)
{
    mf_obj_t *s = (mf_obj_t *)AP(0);
    if (!s || !A(2)) RET(0x80004003u);
    mf_obj_t *b = mf_new_obj(5, g_mf_vt_buf);
    b->is_audio = s->is_audio;
    b->buf_data = s->is_audio ? g_mf_silent_pcm : g_mf_black_nv12;
    b->buf_len  = s->is_audio ? (uint32_t)sizeof(g_mf_silent_pcm) : (uint32_t)sizeof(g_mf_black_nv12);
    wr64(A(2), (uint64_t)(uintptr_t)b);
    RET(0);
}
static void mf_sample_ConvertToContiguous_(CPU *c)
{
    mf_obj_t *s = (mf_obj_t *)AP(0);
    if (!s || !A(1)) RET(0x80004003u);
    mf_obj_t *b = mf_new_obj(5, g_mf_vt_buf);
    b->is_audio = s->is_audio;
    b->buf_data = s->is_audio ? g_mf_silent_pcm : g_mf_black_nv12;
    b->buf_len  = s->is_audio ? (uint32_t)sizeof(g_mf_silent_pcm) : (uint32_t)sizeof(g_mf_black_nv12);
    wr64(A(1), (uint64_t)(uintptr_t)b);
    RET(0);
}

static void mf_sr_ReadSample_(CPU *c)
{
    /* ReadSample(this, dwStreamIndex, dwControlFlags, pdwActualStreamIndex, pdwStreamFlags, pllTimestamp, ppSample)
     * RE Engine's movie state machine prebuffers 4 frames (normal playback) or 16 frames
     * (ring size 0x10 in modes 0/3) in state 4 before transitioning to state 5 (Ready) ->
     * state 7 (Playing) -> state 10/12 (Finished). Returning ENDOFSTREAM before [rbx+0x70]
     * reaches the prebuffer threshold stalls the movie thread in state 4 forever (the
     * scene-transition infinite loading hang).
     * Deliver MF_SHIM_FRAMES (16) black NV12 + silent PCM frames (~0.53 s), then audio EOS
     * followed by video EOS so UpdateMovie drains cleanly and exits the transition movie. */
    mf_obj_t *o = (mf_obj_t *)AP(0);
    uint32_t stream = AU(1);
    uint64_t pActual = A(3), pFlags = A(4), pTs = A(5), pSample = A(6);
    uint32_t seq = o ? o->read_seq++ : (MF_SHIM_FRAMES * 2u);
    uint32_t actual = 0u;
    uint32_t flags = 0x00000002u; /* MF_SOURCE_READERF_ENDOFSTREAM */
    uint64_t ts = MF_TOTAL_DUR_HNS;
    mf_obj_t *smp = NULL;

    if (stream == 0xFFFFFFFEu) {
        if (seq < MF_SHIM_FRAMES * 2u) {
            uint32_t frame = seq >> 1;
            actual = seq & 1u;
            flags = 0u;
            ts = (uint64_t)frame * MF_FRAME_HNS;
            smp = mf_new_sample((int)actual, ts);
        } else if (seq == MF_SHIM_FRAMES * 2u) {
            actual = 1u; /* audio EOS first, before video EOS triggers Flush+SetCurrentPosition */
        } else {
            actual = (seq & 1u) ? 0u : 1u;
        }
    } else if (stream == 1u || stream == 0xFFFFFFFDu) {
        actual = 1u;
        if (seq < MF_SHIM_FRAMES) {
            flags = 0u;
            ts = (uint64_t)seq * MF_FRAME_HNS;
            smp = mf_new_sample(1, ts);
        }
    } else {
        actual = 0u;
        if (seq < MF_SHIM_FRAMES) {
            flags = 0u;
            ts = (uint64_t)seq * MF_FRAME_HNS;
            smp = mf_new_sample(0, ts);
        }
    }

    if (pActual) wr32(pActual, actual);
    if (pFlags) wr32(pFlags, flags);
    if (pTs) wr64(pTs, ts);
    if (pSample) wr64(pSample, (uint64_t)(uintptr_t)smp);
    RET(0);
}
static void mf_sr_SetCurrentPos_(CPU *c) { RET(0); }
static void mf_sr_Flush_(CPU *c) { RET(0); }
static void mf_sr_GetPresAttr_(CPU *c)
{
    /* GetPresentationAttribute(this, dwStreamIndex, guidAttribute, pvarAttribute) */
    uint64_t pv = A(3);
    if (pv) {
        memset(AP(3), 0, 24);
        wr16(pv, 21 /* VT_UI8 */);
        wr64(pv + 8, MF_TOTAL_DUR_HNS);
    }
    RET(0);
}
static void mf_dxgi_OpenHandle_(CPU *c) { if (A(1)) wr64(A(1), 1); RET(0); }

static void mf_init_vtables(void)
{
    for (int i = 0; i < 40; i++) g_mf_vt_attr[i] = w64_hostfn("IMFAttributes::stub", mf_ok_);
    g_mf_vt_attr[0] = w64_hostfn("IMFAttributes::QueryInterface", mf_QI_);
    g_mf_vt_attr[1] = w64_hostfn("IMFAttributes::AddRef", mf_AddRef_);
    g_mf_vt_attr[2] = w64_hostfn("IMFAttributes::Release", mf_Release_);
    g_mf_vt_attr[7] = w64_hostfn("IMFAttributes::GetUINT32", mf_attr_GetUINT32_);
    g_mf_vt_attr[8] = w64_hostfn("IMFAttributes::GetUINT64", mf_attr_GetUINT64_);
    g_mf_vt_attr[10] = w64_hostfn("IMFAttributes::GetGUID", mf_attr_GetGUID_);
    g_mf_vt_attr[21] = w64_hostfn("IMFAttributes::SetUINT32", mf_attr_SetUINT32_);
    g_mf_vt_attr[22] = w64_hostfn("IMFAttributes::SetUINT64", mf_attr_SetUINT64_);
    g_mf_vt_attr[24] = w64_hostfn("IMFAttributes::SetGUID", mf_attr_SetGUID_);
    g_mf_vt_attr[27] = w64_hostfn("IMFAttributes::SetUnknown", mf_attr_SetUnknown_);
    g_mf_vt_attr[30] = w64_hostfn("IMFAttributes::GetCount", mf_attr_GetCount_);
    g_mf_vt_attr[33] = w64_hostfn("IMFMediaType::GetMajorType", mf_mt_GetMajorType_);
    g_mf_vt_attr[38] = w64_hostfn("IMFAudioMediaType::GetAudioFormat", mf_mt_GetAudioFormat_);

    for (int i = 0; i < 20; i++) g_mf_vt_bs[i] = w64_hostfn("IMFByteStream::stub", mf_ok_);
    g_mf_vt_bs[0] = w64_hostfn("IMFByteStream::QueryInterface", mf_QI_);
    g_mf_vt_bs[1] = w64_hostfn("IMFByteStream::AddRef", mf_AddRef_);
    g_mf_vt_bs[2] = w64_hostfn("IMFByteStream::Release", mf_Release_);

    for (int i = 0; i < 16; i++) g_mf_vt_sr[i] = w64_hostfn("IMFSourceReader::stub", mf_ok_);
    g_mf_vt_sr[0] = w64_hostfn("IMFSourceReader::QueryInterface", mf_QI_);
    g_mf_vt_sr[1] = w64_hostfn("IMFSourceReader::AddRef", mf_AddRef_);
    g_mf_vt_sr[2] = w64_hostfn("IMFSourceReader::Release", mf_Release_);
    g_mf_vt_sr[3] = w64_hostfn("IMFSourceReader::GetStreamSelection", mf_sr_GetStreamSelection_);
    g_mf_vt_sr[4] = w64_hostfn("IMFSourceReader::SetStreamSelection", mf_sr_SetStreamSelection_);
    g_mf_vt_sr[5] = w64_hostfn("IMFSourceReader::GetNativeMediaType", mf_sr_GetNativeMediaType_);
    g_mf_vt_sr[6] = w64_hostfn("IMFSourceReader::GetCurrentMediaType", mf_sr_GetCurrentMediaType_);
    g_mf_vt_sr[7] = w64_hostfn("IMFSourceReader::SetCurrentMediaType", mf_ok_);
    g_mf_vt_sr[8] = w64_hostfn("IMFSourceReader::SetCurrentPosition", mf_sr_SetCurrentPos_);
    g_mf_vt_sr[9] = w64_hostfn("IMFSourceReader::ReadSample", mf_sr_ReadSample_);
    g_mf_vt_sr[10] = w64_hostfn("IMFSourceReader::Flush", mf_sr_Flush_);
    g_mf_vt_sr[11] = w64_hostfn("IMFSourceReader::GetServiceForStream", ret_enotimpl_);
    g_mf_vt_sr[12] = w64_hostfn("IMFSourceReader::GetPresentationAttribute", mf_sr_GetPresAttr_);

    for (int i = 0; i < 12; i++) g_mf_vt_dxgi[i] = w64_hostfn("IMFDXGIDeviceManager::stub", mf_ok_);
    g_mf_vt_dxgi[0] = w64_hostfn("IMFDXGIDeviceManager::QueryInterface", mf_QI_);
    g_mf_vt_dxgi[1] = w64_hostfn("IMFDXGIDeviceManager::AddRef", mf_AddRef_);
    g_mf_vt_dxgi[2] = w64_hostfn("IMFDXGIDeviceManager::Release", mf_Release_);
    g_mf_vt_dxgi[5] = w64_hostfn("IMFDXGIDeviceManager::LockDevice", ret_enotimpl_);
    g_mf_vt_dxgi[6] = w64_hostfn("IMFDXGIDeviceManager::OpenDeviceHandle", mf_dxgi_OpenHandle_);

    for (int i = 0; i < 33; i++) g_mf_vt_sample[i] = g_mf_vt_attr[i];
    for (int i = 33; i < 46; i++) g_mf_vt_sample[i] = w64_hostfn("IMFSample::stub", mf_ok_);
    g_mf_vt_sample[35] = w64_hostfn("IMFSample::GetSampleTime", mf_sample_GetTime_);
    g_mf_vt_sample[37] = w64_hostfn("IMFSample::GetSampleDuration", mf_sample_GetDur_);
    g_mf_vt_sample[39] = w64_hostfn("IMFSample::GetBufferCount", mf_sample_GetBufCount_);
    g_mf_vt_sample[40] = w64_hostfn("IMFSample::GetBufferByIndex", mf_sample_GetBufByIdx_);
    g_mf_vt_sample[41] = w64_hostfn("IMFSample::ConvertToContiguousBuffer", mf_sample_ConvertToContiguous_);
    g_mf_vt_sample[42] = w64_hostfn("IMFSample::AddBuffer", mf_ok_);

    for (int i = 0; i < 10; i++) g_mf_vt_buf[i] = w64_hostfn("IMFMediaBuffer::stub", mf_ok_);
    g_mf_vt_buf[0] = w64_hostfn("IMFMediaBuffer::QueryInterface", mf_buf_QI_);
    g_mf_vt_buf[1] = w64_hostfn("IMFMediaBuffer::AddRef", mf_AddRef_);
    g_mf_vt_buf[2] = w64_hostfn("IMFMediaBuffer::Release", mf_Release_);
    g_mf_vt_buf[3] = w64_hostfn("IMFMediaBuffer::Lock", mf_buf_Lock_);
    g_mf_vt_buf[4] = w64_hostfn("IMFMediaBuffer::Unlock", mf_ok_);
    g_mf_vt_buf[5] = w64_hostfn("IMFMediaBuffer::GetCurrentLength", mf_buf_GetLen_);
    g_mf_vt_buf[6] = w64_hostfn("IMFMediaBuffer::SetCurrentLength", mf_ok_);
    g_mf_vt_buf[7] = w64_hostfn("IMFMediaBuffer::GetMaxLength", mf_buf_GetLen_);
}

static void mf_Startup_(CPU *c) { pthread_once(&g_mf_once, mf_init_vtables); RET(0); /* S_OK */ }
static void mf_Shutdown_(CPU *c) { RET(0); }
static void mf_CreateAttributes_(CPU *c)
{
    pthread_once(&g_mf_once, mf_init_vtables);
    if (!A(0)) RET(0x80004003u);
    wr64(A(0), (uint64_t)(uintptr_t)mf_new_obj(0, g_mf_vt_attr));
    RET(0);
}
static void mf_CreateMediaType_(CPU *c)
{
    pthread_once(&g_mf_once, mf_init_vtables);
    if (!A(0)) RET(0x80004003u);
    wr64(A(0), (uint64_t)(uintptr_t)mf_new_obj(0, g_mf_vt_attr));
    RET(0);
}
static void mf_CreateByteStream_(CPU *c)
{
    pthread_once(&g_mf_once, mf_init_vtables);
    if (!A(1)) RET(0x80004003u);
    wr64(A(1), (uint64_t)(uintptr_t)mf_new_obj(1, g_mf_vt_bs));
    RET(0);
}
static void mf_CreateSourceReader_(CPU *c)
{
    pthread_once(&g_mf_once, mf_init_vtables);
    if (!A(2)) RET(0x80004003u);
    wr64(A(2), (uint64_t)(uintptr_t)mf_new_obj(2, g_mf_vt_sr));
    w64_log("[mf] MFCreateSourceReaderFromByteStream -> shim reader (%u frames)", MF_SHIM_FRAMES);
    RET(0);
}
static void mf_CreateDXGIDeviceManager_(CPU *c)
{
    pthread_once(&g_mf_once, mf_init_vtables);
    if (A(0)) wr32(A(0), 1);
    if (A(1)) wr64(A(1), (uint64_t)(uintptr_t)mf_new_obj(3, g_mf_vt_dxgi));
    RET(0);
}
static void dinput8_Create_(CPU *c) { if (A(3)) wr64(A(3), 0); RET(0x80004001u); }

#define R(dll, fn, impl) { dll, fn, impl }
/* ---- SETUPAPI + GDI32 D3DKMT (RE Engine VRAM budget detection on DX11) ----
 * RE Engine enumerates display adapters via SetupDiGetClassDevsW(GUID_DISPLAY_DEVICE_ARRIVAL),
 * opens the adapter with D3DKMTOpenAdapterFromDeviceName, and queries segment CommitLimit
 * via D3DKMTQueryStatistics(Type=0 ADAPTER, Type=3 SEGMENT). Returning the device's real
 * safe UMA VRAM budget (50% of physical RAM, clamped to 2..8 GiB) fixes the "0.00 GB" red
 * VRAM warning in Options -> Graphics and unlocks Medium/High texture streaming cleanly. */
#define FAKE_DISPLAY_DEVINFO 0x53455401ull
#define FAKE_XUSB_DEVINFO    0x53455402ull
#define FAKE_ALL_DEVINFO     0x53455403ull
static const uint8_t kGuidDisplayArrival[16] = {
    0x80, 0x51, 0xa0, 0x1c, 0x99, 0xa6, 0x0a, 0x45,
    0x9a, 0x0c, 0xde, 0x4f, 0xbe, 0x3d, 0xdd, 0x89
};
static uint64_t engine_vram_budget_bytes(void)
{
    const char *panvk = getenv("ROTTR_PANVK");
    if (panvk && panvk[0] == '1') {
        /* PanVK on Mali currently hits an mmap/VRAM ceiling near ~2.7 GiB; stay safely below it. */
        return 1536ull << 20;
    }
    long pages = sysconf(_SC_PHYS_PAGES), ps = sysconf(_SC_PAGESIZE);
    uint64_t ram = (pages > 0 && ps > 0) ? (uint64_t)pages * (uint64_t)ps : (8ull << 30);
    /* Keep <=8 GB Android devices (e.g. One UI / RADV phones reporting ~7.2 GB) safely below
     * LMK kill thresholds when streaming large scenes (2 GiB VRAM budget), while 12-24 GB
     * devices get 50% of RAM up to 8 GiB. */
    uint64_t vram = (ram <= (9ull << 30)) ? (2ull << 30) : (ram / 2);
    if (vram < (2ull << 30)) vram = 2ull << 30;
    if (vram > (8ull << 30)) vram = 8ull << 30;
    return vram;
}
static const uint8_t kGuidDevClassDisplay[16] = { /* {4d36e968-e325-11ce-bfc1-08002be10318} */
    0x68, 0xe9, 0x36, 0x4d, 0x25, 0xe3, 0xce, 0x11,
    0xbf, 0xc1, 0x08, 0x00, 0x2b, 0xe1, 0x03, 0x18
};
static const uint8_t kGuidDisplayAdapter[16] = { /* {5b45201d-f2f2-4f3b-85bb-30ff1f953599} */
    0x1d, 0x20, 0x45, 0x5b, 0xf2, 0xf2, 0x3b, 0x4f,
    0x85, 0xbb, 0x30, 0xff, 0x1f, 0x95, 0x35, 0x99
};
static int setupdi_is_display_guid(const uint8_t *guid)
{
    return guid && (memcmp(guid, kGuidDisplayArrival, 16) == 0 ||
                    memcmp(guid, kGuidDevClassDisplay, 16) == 0 ||
                    memcmp(guid, kGuidDisplayAdapter, 16) == 0);
}
/* Original Xbox 360 controller (wired, VID 045E/PID 028E, IG_00 = XInput
 * index 0). ROTTR enumerates it three ways, all empty before: XUSB device
 * interface {EC87F1E3-C13B-4100-B5F7-8B84D54260CB} with enumerator "USB"
 * (device log: GetClassDevsW -> set=0), HID interface via HidD_GetHidGuid
 * (was zeroed by a duplicate registration), and all-classes present
 * devices. With no controller enumerated it prompts for keyboard only and
 * never polls XInput per frame, however connected XInputGetState says
 * pad 0 is. The touch overlay drives this same pad internally. */
static const uint8_t kGuidXusbIface[16] = { /* {ec87f1e3-c13b-4100-b5f7-8b84d54260cb} */
    0xe3,0xf1,0x87,0xec, 0x3b,0xc1, 0x00,0x41, 0xb5,0xf7, 0x8b,0x84,0xd5,0x42,0x60,0xcb };
static const uint8_t kGuidHidIface[16] = { /* {4d1e55b2-f16f-11cf-88cb-001111000030} */
    0xb2,0x55,0x1e,0x4d, 0x6f,0xf1, 0xcf,0x11, 0x88,0xcb, 0x00,0x11,0x11,0x00,0x00,0x30 };
static const uint8_t kGuidHidClass[16] = { /* {745a17a0-74d3-11d0-b6fe-00a0c90f57da} */
    0xa0,0x17,0x5a,0x74, 0xd3,0x74, 0xd0,0x11, 0xb6,0xfe, 0x00,0xa0,0xc9,0x0f,0x57,0xda };
static const uint8_t kGuidXnaClass[16] = { /* {d61ca365-5af4-4486-998b-9db4734c6ca3} XnaComposite */
    0x65,0xa3,0x1c,0xd6, 0xf4,0x5a, 0x86,0x44, 0x99,0x8b, 0x9d,0xb4,0x73,0x4c,0x6c,0xa3 };
static const uint8_t kGuidUsbIface[16] = { /* {a5dcbf10-6530-11d2-901f-00c04fb951ed} */
    0x10,0xbf,0xdc,0xa5, 0x30,0x65, 0xd2,0x11, 0x90,0x1f, 0x00,0xc0,0x4f,0xb9,0x51,0xed };
static int setupdi_is_pad_guid(const uint8_t *guid)
{
    return guid && (memcmp(guid, kGuidXusbIface, 16) == 0 || memcmp(guid, kGuidHidIface, 16) == 0 ||
                    memcmp(guid, kGuidHidClass, 16) == 0 || memcmp(guid, kGuidXnaClass, 16) == 0 ||
                    memcmp(guid, kGuidUsbIface, 16) == 0);
}
static uint64_t setupdi_classify(const uint8_t *guid, const char *en, uint32_t flags)
{
    if (setupdi_is_display_guid(guid) || (en && (strcasestr(en, "DISPLAY") || strcasestr(en, "PCI"))))
        return FAKE_DISPLAY_DEVINFO;
    if (setupdi_is_pad_guid(guid) || (en && (strcasestr(en, "USB") || strcasestr(en, "HID") ||
                                             strcasestr(en, "XUSB"))))
        return FAKE_XUSB_DEVINFO;
    (void)flags;
    return FAKE_ALL_DEVINFO; /* present devices: pad (index 0) + display (1) */
}
static void setupdi_fill_devinfo(uint64_t out, int pad)
{
    memcpy((uint8_t *)(uintptr_t)out + 4, pad ? kGuidXnaClass : kGuidDevClassDisplay, 16);
    wr32(out + 20, pad ? 2 : 1);   /* DevInst: 1 display, 2 Xbox pad */
    wr64(out + 24, 0);
}
static int setupdi_dev_is_pad(CPU *c, int devinfo_arg)
{
    uint64_t d = w64_arg(c, devinfo_arg);
    if (d && rd32(d + 20) == 2) return 1;
    if (d && rd32(d + 20) == 1) return 0;
    return A(0) == FAKE_XUSB_DEVINFO;
}
static void setupdi_log_guid(const char *what, CPU *c, const uint8_t *guid, const char *enumerator, uint32_t flags)
{
    static unsigned n;
    if (n++ >= 60) return;
    if (guid) {
        uint32_t d1; uint16_t d2, d3;
        memcpy(&d1, guid, 4); memcpy(&d2, guid + 4, 2); memcpy(&d3, guid + 6, 2);
        w64_log("[setupdi] %s guid={%08x-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x} enumerator='%s' flags=0x%x from %#llx",
                what, d1, d2, d3, guid[8], guid[9], guid[10], guid[11], guid[12], guid[13], guid[14], guid[15],
                enumerator ? enumerator : "(null)", flags, (unsigned long long)rd64(c->rsp));
    } else {
        w64_log("[setupdi] %s guid=(null) enumerator='%s' flags=0x%x from %#llx",
                what, enumerator ? enumerator : "(null)", flags, (unsigned long long)rd64(c->rsp));
    }
}
static void setupdi_GetClassDevsW_(CPU *c)
{
    const uint8_t *guid = AP(0);
    char *en = A(1) ? w16_to_utf8(AW(1), -1) : NULL;
    setupdi_log_guid("GetClassDevsW", c, guid, en, AU(3));
    uint64_t set = setupdi_classify(guid, en, AU(3));
    free(en);
    RET(set);
}
static void setupdi_GetClassDevsExW_(CPU *c)
{   /* (guid, enumerator, hwnd, flags, devInfoSet, machine, reserved): same set */
    const uint8_t *guid = AP(0);
    char *en = A(1) ? w16_to_utf8(AW(1), -1) : NULL;
    setupdi_log_guid("GetClassDevsExW", c, guid, en, AU(3));
    uint64_t set = setupdi_classify(guid, en, AU(3));
    free(en);
    RET(set);
}
static void setupdi_GetClassDevsExA_(CPU *c)
{
    const uint8_t *guid = AP(0);
    setupdi_log_guid("GetClassDevsExA", c, guid, A(1) ? AS(1) : NULL, AU(3));
    RET(setupdi_classify(guid, A(1) ? AS(1) : NULL, AU(3)));
}
static void setupdi_EnumDeviceInfo_(CPU *c)
{
    /* (hDevInfo, memberIndex, pDevInfoData) SP_DEVINFO_DATA: cbSize, ClassGuid, DevInst, Reserved */
    if (!A(2)) { w64_set_last_error(259); RET(0); }
    if (A(0) == FAKE_DISPLAY_DEVINFO && AU(1) == 0) { setupdi_fill_devinfo(A(2), 0); RET(1); }
    if (A(0) == FAKE_XUSB_DEVINFO && AU(1) == 0) { setupdi_fill_devinfo(A(2), 1); RET(1); }
    if (A(0) == FAKE_ALL_DEVINFO && AU(1) < 2) { setupdi_fill_devinfo(A(2), AU(1) == 0); RET(1); }
    w64_set_last_error(259); RET(0);
}
static void setupdi_GetDeviceInstanceIdW_(CPU *c)
{
    static const uint16_t kIdDisp[] = { 'P','C','I','\\','V','E','N','_','5','1','4','3','&','D','E','V','_','4','4','0','3','0','0','0','0','&','S','U','B','S','Y','S','_','0','0','0','0','0','0','0','0','&','R','E','V','_','0','0',0 };
    static const char kIdPad[] = "USB\\VID_045E&PID_028E&IG_00\\6&12345678&0&0000";
    int pad = setupdi_dev_is_pad(c, 1);
    uint16_t kIdPadW[64]; size_t pi = 0;
    for (const char *q = kIdPad; *q && pi < 63; q++) kIdPadW[pi++] = (uint8_t)*q;
    kIdPadW[pi] = 0;
    const uint16_t *kId = pad ? kIdPadW : kIdDisp;
    uint32_t need = pad ? (uint32_t)(pi + 1) : (uint32_t)(sizeof(kIdDisp) / 2);
    /* (hDevInfo, pDevInfoData, pInstanceId, instanceIdSize, pRequiredSize):
     * size is arg 3, required-size pointer is arg 4. Swapping them wrote
     * through the size value (0x800) -> crash addr=0x800 on device. */
    w64_log("[setupdi] GetDeviceInstanceIdW set=%#llx pad=%d size=%u -> %s",
            (unsigned long long)A(0), pad, AU(3), pad ? kIdPad : "PCI\\VEN_5143&DEV_44030000");
    if (A(0) != FAKE_DISPLAY_DEVINFO && A(0) != FAKE_XUSB_DEVINFO && A(0) != FAKE_ALL_DEVINFO) RET(0);
    if (w64_arg(c, 4) > 0x10000) wr32(w64_arg(c, 4), need);
    if (!A(2) || AU(3) < need) { w64_set_last_error(122); RET(0); }
    memcpy(AP(2), kId, need * 2);
    RET(1);
}
static void setupdi_EnumDeviceInterfaces_(CPU *c)
{
    /* (hDevInfo, pDevInfoData, pInterfaceClassGuid, memberIndex, pInterfaceData) */
    setupdi_log_guid("EnumDeviceInterfaces", c, AP(2), NULL, AU(3));
    static unsigned nenum; if (nenum++ < 20)
    w64_log("[setupdi] EnumDeviceInterfaces set=%#llx index=%u", (unsigned long long)A(0), AU(3));
    if (AU(3) != 0) { w64_set_last_error(259); RET(0); }
    uint8_t *out = (uint8_t *)AP(4);
    if (out) {
        const uint8_t *g = AP(2) ? AP(2) : (A(0) == FAKE_XUSB_DEVINFO ? kGuidXusbIface : kGuidDisplayArrival);
        memcpy(out + 4, g, 16);
        wr32((uint64_t)(uintptr_t)(out + 20), 1); /* SPINT_ACTIVE */
        wr64((uint64_t)(uintptr_t)(out + 24), setupdi_is_pad_guid(g) ? 2 : 1); /* Reserved: DevInst tag */
    }
    RET(1);
}
static void setupdi_GetDeviceInterfaceDetailW_(CPU *c)
{
    /* (hDevInfo, pIfData, pDetail, detailSize, pReqSize, pDevInfoData) */
    const uint8_t *ig = A(1) ? (const uint8_t *)AP(1) + 4 : NULL;
    int pad = setupdi_is_pad_guid(ig) || A(0) == FAKE_XUSB_DEVINFO ||
              (A(1) && rd64(A(1) + 24) == 2);
    int hid = ig && memcmp(ig, kGuidHidIface, 16) == 0;
    const char *path = pad
        ? (hid ? "\\\\?\\HID#VID_045E&PID_028E&IG_00#6&12345678&0&0000#{4d1e55b2-f16f-11cf-88cb-001111000030}"
               : "\\\\?\\USB#VID_045E&PID_028E&IG_00#6&12345678&0&0000#{ec87f1e3-c13b-4100-b5f7-8b84d54260cb}")
        : "\\\\?\\DISPLAY1";
    uint32_t need = 4u + (uint32_t)(strlen(path) + 1) * 2;
    if (A(4)) wr32(A(4), need);
    uint64_t devinfo = w64_arg(c, 5);
    if (devinfo) setupdi_fill_devinfo(devinfo, pad);
    if (!A(2) || AU(3) < need) { w64_set_last_error(122); RET(0); }
    uint16_t *out = (uint16_t *)((uint8_t *)AP(2) + 4);
    for (size_t i = 0; path[i]; i++) out[i] = (uint8_t)path[i];
    out[strlen(path)] = 0;
    static unsigned ndet; if (ndet++ < 20) w64_log("[setupdi] GetDeviceInterfaceDetailW -> %s", path);
    RET(1);
}
/* SPDRP_* property table for the fake display adapter. Verified against the
 * game: it enumerates the PCI set, reads prop 7 (SPDRP_CLASS) and only keeps
 * devices whose class is exactly "Display", then reads prop 1
 * (SPDRP_HARDWAREID), prop 0 (SPDRP_DEVICEDESC) and prop 9 (SPDRP_DRIVER).
 * Returning a generic description for every property made the class check
 * fail, so the adapter was skipped -> "No display adapter installed".
 * The game then wstring-compares SPDRP_HARDWAREID against a string it
 * constructs from the DXGI desc with hex/uppercase/setw(4,4,8,2)/setfill('0')
 * (verified at 0x140fe208f-0x140fe26c3): setw is a minimum, so DXVK's raw
 * device 0x44030000 and subsys 0 produce exactly
 * "PCI\\VEN_5143&DEV_44030000&SUBSYS_00000000&REV_00". A normalised
 * DEV_4403/SUBSYS_00005143 ID fails that compare -> adapter skipped ->
 * "No display adapter installed". First MULTI_SZ entry must be exact. */
static const char *setupdi_prop_string(uint32_t prop, uint32_t *reg_type)
{
    *reg_type = 1; /* REG_SZ */
    switch (prop) {
    case 0:  return "Adreno (TM) 825";                    /* SPDRP_DEVICEDESC */
    case 1:  *reg_type = 7;                               /* SPDRP_HARDWAREID, REG_MULTI_SZ */
             return "PCI\\VEN_5143&DEV_44030000&SUBSYS_00000000&REV_00\0"
                    "PCI\\VEN_5143&DEV_4403&SUBSYS_00005143&REV_00\0"
                    "PCI\\VEN_5143&DEV_4403\0";
    case 2:  *reg_type = 7;                               /* SPDRP_COMPATIBLEIDS */
             return "PCI\\VEN_5143&DEV_44030000&REV_00\0PCI\\VEN_5143&DEV_4403&REV_00\0PCI\\VEN_5143&DEV_4403\0"
                    "PCI\\VEN_5143&CC_030000\0PCI\\CC_030000\0PCI\\CC_0300\0";
    case 4:  return "AndroidVulkan";                      /* SPDRP_SERVICE */
    case 7:  return "Display";                            /* SPDRP_CLASS */
    case 8:  return "{4d36e968-e325-11ce-bfc1-08002be10318}"; /* SPDRP_CLASSGUID */
    case 9:  return "{4d36e968-e325-11ce-bfc1-08002be10318}\\0000"; /* SPDRP_DRIVER */
    case 11: return "Qualcomm";                           /* SPDRP_MFG */
    case 12: return "Adreno (TM) 825";                    /* SPDRP_FRIENDLYNAME */
    case 13: return "PCI bus 1, device 0, function 0";    /* SPDRP_LOCATION_INFORMATION */
    case 16: return "PCI\\VEN_5143&DEV_44030000&SUBSYS_00000000&REV_00";             /* SPDRP_PHYSICAL_DEVICE_OBJECT_NAME-ish */
    default: return NULL;
    }
}
static const char *setupdi_pad_prop_string(uint32_t prop, uint32_t *reg_type)
{
    *reg_type = 1;
    switch (prop) {
    case 0:  return "Xbox 360 Controller for Windows";   /* DEVICEDESC */
    case 1:  *reg_type = 7;
             return "USB\\VID_045E&PID_028E&IG_00\0USB\\VID_045E&PID_028E\0";
    case 2:  *reg_type = 7;
             return "USB\\Class_FF&SubClass_5D&Prot_01\0USB\\Class_FF&SubClass_5D\0USB\\Class_FF\0";
    case 4:  return "xusb22";                            /* SERVICE */
    case 7:  return "XnaComposite";                      /* CLASS */
    case 8:  return "{d61ca365-5af4-4486-998b-9db4734c6ca3}";
    case 9:  return "{d61ca365-5af4-4486-998b-9db4734c6ca3}\\0000";
    case 11: return "Microsoft";                         /* MFG */
    case 12: return "Xbox 360 Controller for Windows";   /* FRIENDLYNAME */
    case 13: return "Port_#0001.Hub_#0001";
    default: return NULL;
    }
}
static void setupdi_GetDeviceRegistryPropertyW_(CPU *c)
{
    /* (hDevInfo, pDevInfoData, prop, pRegDataType, pBuf, bufSize, pReqSize) */
    static unsigned n;
    uint32_t reg_type = 1;
    const char *val = setupdi_dev_is_pad(c, 1) ? setupdi_pad_prop_string(AU(2), &reg_type)
                                               : setupdi_prop_string(AU(2), &reg_type);
    if (n++ < 60) w64_log("[setupdi] GetDeviceRegistryPropertyW set=%#llx prop=%u bufSize=%u -> %s from %#llx",
                          (unsigned long long)A(0), AU(2), AU(5), val ? val : "(none)",
                          (unsigned long long)rd64(c->rsp));
    if ((A(0) != FAKE_DISPLAY_DEVINFO && A(0) != FAKE_XUSB_DEVINFO && A(0) != FAKE_ALL_DEVINFO) || !val) { w64_set_last_error(13); RET(0); }
    /* MULTI_SZ strings above carry embedded NULs + a final empty string. */
    size_t chars = strlen(val) + 1;
    if (reg_type == 7) { const char *p = val; chars = 0; while (*p) { size_t l = strlen(p) + 1; chars += l; p += l; } chars += 1; }
    uint32_t need = (uint32_t)(chars * 2);
    if (A(3)) wr32(A(3), reg_type);
    if (w64_arg(c, 6)) wr32(w64_arg(c, 6), need);
    if (!A(4) || AU(5) < need) { w64_set_last_error(122); RET(0); }
    uint16_t *out = (uint16_t *)AP(4);
    for (size_t i = 0; i < chars; i++) out[i] = (uint8_t)val[i];
    RET(1);
}
static void setupdi_GetDeviceRegistryPropertyA_(CPU *c)
{
    static unsigned n;
    uint32_t reg_type = 1;
    const char *val = setupdi_dev_is_pad(c, 1) ? setupdi_pad_prop_string(AU(2), &reg_type)
                                               : setupdi_prop_string(AU(2), &reg_type);
    if (n++ < 60) w64_log("[setupdi] GetDeviceRegistryPropertyA set=%#llx prop=%u bufSize=%u -> %s from %#llx",
                          (unsigned long long)A(0), AU(2), AU(5), val ? val : "(none)",
                          (unsigned long long)rd64(c->rsp));
    if ((A(0) != FAKE_DISPLAY_DEVINFO && A(0) != FAKE_XUSB_DEVINFO && A(0) != FAKE_ALL_DEVINFO) || !val) { w64_set_last_error(13); RET(0); }
    size_t chars = strlen(val) + 1;
    if (reg_type == 7) { const char *p = val; chars = 0; while (*p) { size_t l = strlen(p) + 1; chars += l; p += l; } chars += 1; }
    if (A(3)) wr32(A(3), reg_type);
    if (w64_arg(c, 6)) wr32(w64_arg(c, 6), (uint32_t)chars);
    if (!A(4) || AU(5) < chars) { w64_set_last_error(122); RET(0); }
    memcpy(AP(4), val, chars);
    RET(1);
}
static void setupdi_GetDeviceInstanceIdA_(CPU *c)
{
    const char *kId = setupdi_dev_is_pad(c, 1) ? "USB\\VID_045E&PID_028E&IG_00\\6&12345678&0&0000"
                                               : "PCI\\VEN_5143&DEV_44030000&SUBSYS_00000000&REV_00";
    w64_log("[setupdi] GetDeviceInstanceIdA set=%#llx -> %s", (unsigned long long)A(0), kId);
    if (A(0) != FAKE_DISPLAY_DEVINFO && A(0) != FAKE_XUSB_DEVINFO && A(0) != FAKE_ALL_DEVINFO) RET(0);
    if (w64_arg(c, 4) > 0x10000) wr32(w64_arg(c, 4), (uint32_t)strlen(kId) + 1);
    if (!A(2) || AU(3) < strlen(kId) + 1) { w64_set_last_error(122); RET(0); }
    memcpy(AP(2), kId, strlen(kId) + 1);
    RET(1);
}
static void setupdi_GetDeviceInterfaceDetailA_(CPU *c)
{
    const uint8_t *ig = A(1) ? (const uint8_t *)AP(1) + 4 : NULL;
    int pad = setupdi_is_pad_guid(ig) || A(0) == FAKE_XUSB_DEVINFO || (A(1) && rd64(A(1) + 24) == 2);
    const char *kDevPath = pad
        ? "\\\\?\\USB#VID_045E&PID_028E&IG_00#6&12345678&0&0000#{ec87f1e3-c13b-4100-b5f7-8b84d54260cb}"
        : "\\\\?\\DISPLAY1";
    uint32_t need = 4u + (uint32_t)strlen(kDevPath) + 1;
    w64_log("[setupdi] GetDeviceInterfaceDetailA set=%#llx size=%u -> %s", (unsigned long long)A(0), AU(3), kDevPath);
    if (A(4)) wr32(A(4), need);
    if (w64_arg(c, 5)) setupdi_fill_devinfo(w64_arg(c, 5), pad);
    if (!A(2) || AU(3) < need) { w64_set_last_error(122); RET(0); }
    memcpy((uint8_t *)AP(2) + 4, kDevPath, strlen(kDevPath) + 1);
    RET(1);
}
static void setupdi_OpenDeviceInfo_(CPU *c)
{   /* (devInfoSet, instanceId, hwnd, flags, devInfoData) */
    w64_log("[setupdi] OpenDeviceInfo set=%#llx flags=0x%x from %#llx",
            (unsigned long long)A(0), AU(3), (unsigned long long)rd64(c->rsp));
    char *iid = A(1) ? w16_to_utf8(AW(1), -1) : NULL;
    int pad = iid && (strcasestr(iid, "VID_045E") || strcasestr(iid, "USB"));
    free(iid);
    if (w64_arg(c, 4)) setupdi_fill_devinfo(w64_arg(c, 4), pad);
    RET(1);
}
static void d3dkmt_OpenAdapterFromDeviceName_(CPU *c)
{
    /* D3DKMT_OPENADAPTERFROMDEVICENAME: +0 pDeviceName, +8 hAdapter, +12 AdapterLuid(8) */
    uint64_t p = A(0);
    if (!p) RET(0xC000000Du);
    wr32(p + 8, 1);     /* hAdapter */
    wr64(p + 12, 0x00000001534f5454ull);    /* AdapterLuid matching GetDesc* fixup {0x534f5454,1} */
    w64_log("[d3dkmt] OpenAdapterFromDeviceName -> hAdapter 1 luid {0x534f5454,1}");
    RET(0);             /* STATUS_SUCCESS */
}
static void d3dkmt_QueryStatistics_(CPU *c)
{
    /* D3DKMT_QUERYSTATISTICS (Win64): +0 Type, +4 AdapterLuid(8), +16 hProcess(8), +24 QueryResult */
    uint64_t p = A(0);
    if (!p) RET(0xC000000Du);
    uint32_t type = rd32(p);
    if (type == 0) {
        /* D3DKMT_QUERYSTATISTICS_ADAPTER: +0x18 NbSegments, +0x1c NodeCount */
        wr32(p + 0x18, 1);
        wr32(p + 0x1c, 1);
        RET(0);
    }
    if (type == 3) {
        /* D3DKMT_QUERYSTATISTICS_SEGMENT: +0x18 CommitLimit (u64), +0x40 Aperture (u32, 0 = dedicated VRAM) */
        uint64_t vram = engine_vram_budget_bytes();
        wr64(p + 0x18, vram);
        wr64(p + 0x20, 0); /* BytesCommitted */
        wr64(p + 0x28, 0); /* BytesResident */
        wr32(p + 0x38, 0); /* Win7 Aperture offset */
        wr32(p + 0x40, 0); /* Win8+ Aperture = 0 (dedicated local VRAM) */
        static int logged = 0;
        if (!logged) {
            logged = 1;
            w64_log("[d3dkmt] reporting dedicated VRAM budget: %llu MiB", (unsigned long long)(vram >> 20));
        }
        RET(0);
    }
    RET(0);
}

static const w64_export_t engine_compat_exports[] = {
    /* CONCRT140.dll */
    R("CONCRT140.dll", "??0_Concurrent_queue_base_v4@details@Concurrency@@IEAA@_K@Z", concrt_cq_ctor_),
    R("CONCRT140.dll", "??1_Concurrent_queue_base_v4@details@Concurrency@@MEAA@XZ", concrt_cq_dtor_),
    R("CONCRT140.dll", "?_Internal_push@_Concurrent_queue_base_v4@details@Concurrency@@IEAAXPEBX@Z", concrt_cq_push_),
    R("CONCRT140.dll", "?_Internal_pop_if_present@_Concurrent_queue_base_v4@details@Concurrency@@IEAA_NPEAX@Z", concrt_cq_pop_),
    R("CONCRT140.dll", "?_Internal_empty@_Concurrent_queue_base_v4@details@Concurrency@@IEBA_NXZ", concrt_cq_empty_),
    R("CONCRT140.dll", "?_Internal_finish_clear@_Concurrent_queue_base_v4@details@Concurrency@@IEAAXXZ", concrt_cq_finish_clear_),
    R("CONCRT140.dll", "?_Internal_throw_exception@_Concurrent_queue_base_v4@details@Concurrency@@IEBAXXZ", concrt_cq_throw_),

    /* UCRT */
    R("api-ms-win-crt-stdio-l1-1-0.dll", "__stdio_common_vsscanf", crt_vsscanf_),
    R("api-ms-win-crt-stdio-l1-1-0.dll", "__stdio_common_vswscanf", crt_vswscanf_),
    R("api-ms-win-crt-string-l1-1-0.dll", "towupper", crt_towupper_),
    R("api-ms-win-crt-string-l1-1-0.dll", "towlower", crt_towlower_),
    R("api-ms-win-crt-string-l1-1-0.dll", "_wcslwr", crt_wcslwr_),
    R("api-ms-win-crt-string-l1-1-0.dll", "_wcsupr", crt_wcsupr_),
    R("api-ms-win-crt-string-l1-1-0.dll", "wcsncat_s", crt_wcsncat_s_),
    R("api-ms-win-crt-string-l1-1-0.dll", "wcsncat", crt_wcsncat_),
    R("api-ms-win-crt-convert-l1-1-0.dll", "_itow_s", crt_itow_s_),
    R("api-ms-win-crt-utility-l1-1-0.dll", "ldiv", crt_ldiv_),
    R("api-ms-win-crt-math-l1-1-0.dll", "exp2f", m_exp2f_),
    R("api-ms-win-crt-math-l1-1-0.dll", "log2f", m_log2f_),
    R("api-ms-win-crt-math-l1-1-0.dll", "log2l", m_log2l_),
    R("api-ms-win-crt-math-l1-1-0.dll", "cbrtf", m_cbrtf_),
    R("api-ms-win-crt-math-l1-1-0.dll", "copysignf", m_copysignf_),
    R("api-ms-win-crt-math-l1-1-0.dll", "_hypotf", m_hypotf_),
    R("api-ms-win-crt-math-l1-1-0.dll", "ceilf", m_ceilf_),
    R("api-ms-win-crt-math-l1-1-0.dll", "sinhf", m_sinhf_),
    R("api-ms-win-crt-math-l1-1-0.dll", "coshf", m_coshf_),
    R("api-ms-win-crt-math-l1-1-0.dll", "tanhf", m_tanhf_),
    R("api-ms-win-crt-math-l1-1-0.dll", "sinh", m_sinh_),
    R("api-ms-win-crt-math-l1-1-0.dll", "cosh", m_cosh_),
    R("api-ms-win-crt-math-l1-1-0.dll", "tanh", m_tanh_),
    R("api-ms-win-crt-math-l1-1-0.dll", "_dsign", m_dsign_),
    R("api-ms-win-crt-math-l1-1-0.dll", "_dtest", m_dtest_),
    R("api-ms-win-crt-math-l1-1-0.dll", "_fpclass", m_fpclass_),
    R("ucrtbase.dll", "__stdio_common_vsscanf", crt_vsscanf_),
    R("ucrtbase.dll", "__stdio_common_vswscanf", crt_vswscanf_),
    R("ucrtbase.dll", "towupper", crt_towupper_),
    R("ucrtbase.dll", "towlower", crt_towlower_),
    R("ucrtbase.dll", "_wcslwr", crt_wcslwr_),
    R("ucrtbase.dll", "_wcsupr", crt_wcsupr_),
    R("ucrtbase.dll", "wcsncat_s", crt_wcsncat_s_),
    R("ucrtbase.dll", "ldiv", crt_ldiv_),

    /* KERNEL32 */
    R("KERNEL32.dll", "SetProcessAffinityMask", k32_SetProcessAffinityMask_),
    R("KERNEL32.dll", "FileTimeToLocalFileTime", k32_FileTimeToLocalFileTime_),
    R("KERNEL32.dll", "LocalFileTimeToFileTime", k32_FileTimeToLocalFileTime_),
    R("KERNEL32.dll", "GetUserDefaultLangID", k32_GetUserDefaultLangID_),
    R("SHELL32.dll", "DragAcceptFiles", ret_zero_),
    R("XINPUT1_3.dll", "#6", xinput_GetKeystroke_),
    R("XINPUT1_3.dll", "XInputGetKeystroke", xinput_GetKeystroke_),
    R("IPHLPAPI.DLL", "NotifyAddrChange", iphlp_NotifyAddrChange_),
    R("KERNEL32.dll", "GetLargePageMinimum", k32_GetLargePageMinimum_),
    R("KERNEL32.dll", "ProcessIdToSessionId", k32_ProcessIdToSessionId_),
    R("KERNEL32.dll", "CreateToolhelp32Snapshot", k32_CreateToolhelp32Snapshot_),
    R("KERNEL32.dll", "Module32FirstW", k32_Module32FirstW_),
    R("KERNEL32.dll", "Module32NextW", k32_Module32NextW_),
    R("KERNEL32.dll", "K32EnumProcessModules", k32_K32EnumProcessModules_),
    R("KERNEL32.dll", "K32GetModuleFileNameExA", k32_K32GetModuleFileNameExA_),
    R("KERNEL32.dll", "WriteProcessMemory", k32_WriteProcessMemory_),
    R("KERNEL32.dll", "FatalAppExitW", k32_FatalAppExitW_),

    /* SETUPAPI & HID */
    R("SETUPAPI.dll", "SetupDiGetClassDevsW", setupdi_GetClassDevsW_),
    R("SETUPAPI.dll", "SetupDiEnumDeviceInterfaces", setupdi_EnumDeviceInterfaces_),
    R("SETUPAPI.dll", "SetupDiGetDeviceInterfaceDetailW", setupdi_GetDeviceInterfaceDetailW_),
    R("SETUPAPI.dll", "SetupDiEnumDeviceInfo", setupdi_EnumDeviceInfo_),
    R("SETUPAPI.dll", "SetupDiGetDeviceRegistryPropertyW", setupdi_GetDeviceRegistryPropertyW_),
    R("SETUPAPI.dll", "SetupDiGetDeviceInstanceIdW", setupdi_GetDeviceInstanceIdW_),
    R("SETUPAPI.dll", "SetupDiDestroyDeviceInfoList", ret_one_),
    R("SETUPAPI.dll", "SetupDiGetClassDevsExW", setupdi_GetClassDevsExW_),
    R("SETUPAPI.dll", "SetupDiGetClassDevsExA", setupdi_GetClassDevsExA_),
    R("SETUPAPI.dll", "SetupDiGetDeviceRegistryPropertyA", setupdi_GetDeviceRegistryPropertyA_),
    R("SETUPAPI.dll", "SetupDiGetDeviceInstanceIdA", setupdi_GetDeviceInstanceIdA_),
    R("SETUPAPI.dll", "SetupDiGetDeviceInterfaceDetailA", setupdi_GetDeviceInterfaceDetailA_),
    R("SETUPAPI.dll", "SetupDiOpenDeviceInfoW", setupdi_OpenDeviceInfo_),
    R("SETUPAPI.dll", "SetupDiOpenDeviceInfoA", setupdi_OpenDeviceInfo_),
    R("HID.DLL", "HidD_GetHidGuid", hid_GetHidGuid_),
    R("HID.DLL", "HidD_GetAttributes", hid_GetAttributes_),
    R("HID.DLL", "HidD_GetPreparsedData", ret_zero_),
    R("HID.DLL", "HidD_FreePreparsedData", ret_one_),
    R("HID.DLL", "HidP_GetCaps", ret_zero_),

    /* GDI32 D3DKMT */
    R("GDI32.dll", "D3DKMTOpenAdapterFromDeviceName", d3dkmt_OpenAdapterFromDeviceName_),
    R("GDI32.dll", "D3DKMTCloseAdapter", ret_zero_),
    R("GDI32.dll", "D3DKMTQueryStatistics", d3dkmt_QueryStatistics_),

    /* amd_ags_x64.dll (AGS 5.x + 6.x) */
    R("amd_ags_x64.dll", "agsInit", ags_Init5_),
    R("amd_ags_x64.dll", "agsDeInit", ags_DeInitialize_),
    R("amd_ags_x64.dll", "agsInitialize", ags_Initialize_),
    R("amd_ags_x64.dll", "agsDeInitialize", ags_DeInitialize_),
    R("amd_ags_x64.dll", "agsGetCrossfireGPUCount", ags_Fail_),
    R("amd_ags_x64.dll", "agsGetVersionNumber", ags_Fail_),
    R("amd_ags_x64.dll", "agsCheckDriverVersion", ags_Fail_),
    R("amd_ags_x64.dll", "agsDriverExtensionsDX11_SetDiskShaderCacheEnabled", ags_Fail_),
    R("amd_ags_x64.dll", "agsSetDisplayMode", ags_Fail_),
    R("amd_ags_x64.dll", "agsDriverExtensionsDX11_CreateDevice", ags_Fail_),
    R("amd_ags_x64.dll", "agsDriverExtensionsDX11_DestroyDevice", ags_Fail_),
    R("amd_ags_x64.dll", "agsDriverExtensionsDX11_BeginUAVOverlap", ags_Fail_),
    R("amd_ags_x64.dll", "agsDriverExtensionsDX11_EndUAVOverlap", ags_Fail_),
    R("amd_ags_x64.dll", "agsDriverExtensionsDX11_SetDepthBounds", ags_Fail_),
    R("amd_ags_x64.dll", "agsDriverExtensionsDX11_WriteBreadcrumb", ags_Fail_),
    R("amd_ags_x64.dll", "agsDriverExtensionsDX11_MultiDrawIndexedInstancedIndirect", ags_Fail_),
    R("amd_ags_x64.dll", "agsDriverExtensionsDX11_MultiDrawIndexedInstancedIndirectCountIndirect", ags_Fail_),
    R("amd_ags_x64.dll", "agsDriverExtensionsDX12_CreateDevice", ags_Fail_),
    R("amd_ags_x64.dll", "agsDriverExtensionsDX12_DestroyDevice", ags_Fail_),
    R("amd_ags_x64.dll", "agsDriverExtensionsDX12_PushMarker", ags_Fail_),
    R("amd_ags_x64.dll", "agsDriverExtensionsDX12_PopMarker", ags_Fail_),

    /* USER32 */
    R("USER32.dll", "GetDisplayConfigBufferSizes", u32_GetDisplayConfigBufferSizes_),
    R("USER32.dll", "QueryDisplayConfig", u32_QueryDisplayConfig_),
    R("USER32.dll", "DisplayConfigGetDeviceInfo", u32_DisplayConfigGetDeviceInfo_),
    R("USER32.dll", "GetRegisteredRawInputDevices", u32_GetRegisteredRawInputDevices_),
    R("USER32.dll", "SetRect", u32_SetRect_),
    R("USER32.dll", "AdjustWindowRect", u32_AdjustWindowRect_),
    R("USER32.dll", "IsWindowEnabled", u32_IsWindowEnabled_),
    R("USER32.dll", "SetActiveWindow", u32_SetActiveWindow_),
    R("USER32.dll", "GetWindow", u32_GetWindow_),
    R("USER32.dll", "CallWindowProcW", u32_CallWindowProcW_),
    R("USER32.dll", "SendInput", u32_SendInput_),
    R("USER32.dll", "SetPropW", ret_one_),
    R("USER32.dll", "GetPropW", ret_zero_),

    /* DINPUT8 / IMM32 / MFPlat / MFReadWrite / WINHTTP / CRYPT32 / PROPSYS */
    R("DINPUT8.dll", "DirectInput8Create", dinput8_Create_),
    R("IMM32.dll", "ImmAssociateContext", ret_zero_),
    R("IMM32.dll", "ImmGetContext", ret_zero_),
    R("IMM32.dll", "ImmReleaseContext", ret_one_),
    R("IMM32.dll", "ImmGetCompositionStringW", ret_zero_),
    R("IMM32.dll", "ImmNotifyIME", ret_one_),
    R("IMM32.dll", "ImmGetDefaultIMEWnd", ret_zero_),
    R("MFPlat.DLL", "MFStartup", mf_Startup_),
    R("MFPlat.DLL", "MFShutdown", mf_Shutdown_),
    R("MFPlat.DLL", "MFCreateDXGIDeviceManager", mf_CreateDXGIDeviceManager_),
    R("MFPlat.DLL", "MFCreateAttributes", mf_CreateAttributes_),
    R("MFPlat.DLL", "MFCreateMediaType", mf_CreateMediaType_),
    R("MFPlat.DLL", "MFCreateMFByteStreamOnStream", mf_CreateByteStream_),
    R("MFReadWrite.dll", "MFCreateSourceReaderFromByteStream", mf_CreateSourceReader_),
    R("PROPSYS.dll", "PropVariantToStringAlloc", ret_enotimpl_),
    R("CRYPT32.dll", "CertOpenSystemStoreW", ret_zero_),
    R("CRYPT32.dll", "CertEnumCertificatesInStore", ret_zero_),
    R("CRYPT32.dll", "CertGetNameStringW", ret_zero_),
    R("CRYPT32.dll", "CertFreeCertificateContext", ret_one_),
    R("CRYPT32.dll", "CertCloseStore", ret_one_),
    R("WINHTTP.dll", "WinHttpOpen", ret_zero_),
    R("WINHTTP.dll", "WinHttpConnect", ret_zero_),
    R("WINHTTP.dll", "WinHttpOpenRequest", ret_zero_),
    R("WINHTTP.dll", "WinHttpSendRequest", ret_zero_),
    R("WINHTTP.dll", "WinHttpReceiveResponse", ret_zero_),
    R("WINHTTP.dll", "WinHttpQueryHeaders", ret_zero_),
    R("WINHTTP.dll", "WinHttpReadData", ret_zero_),
    R("WINHTTP.dll", "WinHttpCloseHandle", ret_one_),
    R("WINHTTP.dll", "WinHttpSetOption", ret_one_),
    R("WINHTTP.dll", "WinHttpSetTimeouts", ret_one_),
    R("WINHTTP.dll", "WinHttpSetStatusCallback", ret_zero_),
    R("WINHTTP.dll", "WinHttpCheckPlatform", ret_one_),
    R("WINHTTP.dll", "WinHttpCrackUrl", ret_zero_),

    { NULL, NULL, NULL }
};

__attribute__((constructor(104))) static void engine_compat_init(void) { w64_register(engine_compat_exports); }
