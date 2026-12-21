/*
 * hle_fast_v3.h - cpu-perf-v3 zero-copy fast HLE for the hot CRT/math
 * imports, run directly on SeCpu.r[16] + SeCpu.xmm (see core.c).
 *
 * Device log 2026-12-15 (CI #31, heavy Syria): memcpy/sinf/floorf/cosf/
 * memset/strchr/memcmp/tanf were ~35-43k calls/frame still paying the
 * full generic path -- 384-byte SeCpu->CPU sync (registers + all 16 XMM),
 * dispatch() bookkeeping, indirect handler, 384-byte sync back -- for
 * bodies that are one host libc/libm call. CI #31 proved this mechanism
 * on time + critical sections; this extends it, gates unchanged
 * (pre-Present / W64_TRACE / pending SuspendThread still go generic).
 *
 * Semantics are the GENERIC HANDLERS EXACTLY, not "the C standard":
 *   ucrt.c       memcpy_/memset_/memcmp_, m_sinf_/m_cosf_/m_tanf_/
 *                m_atan2f_/m_expf_/m_logf_/m_powf_/m_floorf_/m_fmodf_
 *   ue5_compat.c vc_strchr_, m_sqrtf_/m_ceilf_/m_fabs_
 * Same host libc/libm call on the same thread (so overlap behaviour,
 * NaN results and errno are whatever the generic path produced), same
 * NULL/zero guards, same return values:
 *   - memcpy/memset return dst even when the guard skips the work;
 *   - memcmp returns (uint32_t)result ZERO-extended into rax, exactly
 *     like RET((uint32_t)(...)) -- a negative result is 0x00000000FFFFFFxx,
 *     not sign-extended;
 *   - strchr takes (int32_t)rdx, memset (int32_t)rdx & 0xFF;
 *   - float returns follow RETF: low 32 bits of XMM0 = result, the other
 *     96 bits of XMM0 ZEROED, rax untouched; fabs follows RETD: low 64
 *     bits = result, high 64 zeroed, rax untouched;
 *   - float args are AF(i): f32[0] of XMM0/XMM1 only; XMM1 and every
 *     other register/XMM are left alone, as the generic path leaves them
 *     (its sync back rewrites them with the same values).
 * rsp += 8 is the guest `ret` pop, as in RET/RETF/RETD. Guest memory is
 * identity mapped, so guest pointers are host pointers.
 *
 * Registers (SeCpu.r, proven by native_call.c): 0=rax 1=rcx 2=rdx 4=rsp
 * 8=r8 9=r9. Win64 args: rcx, rdx, r8, r9 / XMM0..3.
 */
#pragma once
#include <math.h>
#include <stdint.h>
#include <string.h>

/* Fast ids, classified ONCE by name when a slot is created (core.c).
 * HF_NONE..HF_SRW_RELEASE are handled in core.c (time/sync bodies live
 * there and in k32_sync.c); HF_MEMCPY onward are handled below. */
enum {
    HF_NONE = 0,
    HF_QPC, HF_QPF, HF_TICK, HF_TICK64,
    HF_CS_ENTER, HF_CS_LEAVE, HF_CS_TRY,
    HF_SRW_TRY_X, HF_SRW_RELEASE_X,          /* cpu-perf-v3 */
    HF_MEMCPY, HF_MEMSET, HF_MEMCMP, HF_STRCHR,
    HF_SINF, HF_COSF, HF_TANF, HF_FLOORF, HF_CEILF, HF_SQRTF,
    HF_EXPF, HF_LOGF, HF_POWF, HF_ATAN2F, HF_FMODF, HF_FABS,
};

/* Only handlers that touch no guest state beyond their argument/return
 * registers and the memory the caller pointed them at, and never call
 * back into guest code, qualify. Name-only is safe here because every
 * name below has exactly one registered body in the runtime (ceilf is
 * registered twice, ucrt-adjacent engine_compat.c and ue5_compat.c,
 * with the identical RETF(ceilf(AF(0))) body), and a slot whose import
 * did not resolve to a handler never gets a fast id (core.c). */
static inline uint8_t hle_fast_id(const char *name)
{
    if (!name) return HF_NONE;
    if (!strcmp(name, "QueryPerformanceCounter")) return HF_QPC;
    if (!strcmp(name, "QueryPerformanceFrequency")) return HF_QPF;
    if (!strcmp(name, "GetTickCount")) return HF_TICK;
    if (!strcmp(name, "GetTickCount64")) return HF_TICK64;
    if (!strcmp(name, "EnterCriticalSection")) return HF_CS_ENTER;
    if (!strcmp(name, "LeaveCriticalSection")) return HF_CS_LEAVE;
    if (!strcmp(name, "TryEnterCriticalSection")) return HF_CS_TRY;
    if (!strcmp(name, "TryAcquireSRWLockExclusive")) return HF_SRW_TRY_X;
    if (!strcmp(name, "ReleaseSRWLockExclusive")) return HF_SRW_RELEASE_X;
    if (!strcmp(name, "memcpy")) return HF_MEMCPY;
    if (!strcmp(name, "memset")) return HF_MEMSET;
    if (!strcmp(name, "memcmp")) return HF_MEMCMP;
    if (!strcmp(name, "strchr")) return HF_STRCHR;
    if (!strcmp(name, "sinf")) return HF_SINF;
    if (!strcmp(name, "cosf")) return HF_COSF;
    if (!strcmp(name, "tanf")) return HF_TANF;
    if (!strcmp(name, "floorf")) return HF_FLOORF;
    if (!strcmp(name, "ceilf")) return HF_CEILF;
    if (!strcmp(name, "sqrtf")) return HF_SQRTF;
    if (!strcmp(name, "expf")) return HF_EXPF;
    if (!strcmp(name, "logf")) return HF_LOGF;
    if (!strcmp(name, "powf")) return HF_POWF;
    if (!strcmp(name, "atan2f")) return HF_ATAN2F;
    if (!strcmp(name, "fmodf")) return HF_FMODF;
    if (!strcmp(name, "fabs")) return HF_FABS;
    return HF_NONE;
}

static inline float hf_argf(uint8_t (*xmm)[16], int i)
{
    float f;
    memcpy(&f, xmm[i], 4);                    /* f32[0]; XMM base is 8-aligned */
    return f;
}
static inline void hf_retf(uint8_t (*xmm)[16], float v)
{
    uint32_t bits;
    memcpy(&bits, &v, 4);
    uint64_t lo = (uint64_t)bits, hi = 0;       /* RETF: f32[1] = 0, u64[1] = 0 */
    memcpy(xmm[0], &lo, 8);
    memcpy(xmm[0] + 8, &hi, 8);
}

/* Double-precision range-reduced minimax/Taylor for |x| <= 16.0f (~1 ULP in float32,
 * avoids Bionic libm PLT + errno/Payne-Hanek path on 4.4M sinf+cosf calls per 10 s). */
static inline float hf_fast_sin_quad(int q, double y)
{
    double z = y * y;
    double s = ((q & 1) == 0)
        ? y * (1.0 + z * (-0.16666666666631655886 + z * (0.00833333331649011352 + z * (-0.00019841266006591714 + z * 0.00000275569011491737))))
        :      1.0 + z * (-0.50000000000000000000 + z * (0.04166666666662205917 + z * (-0.00138888888880227494 + z * (0.00002480158728947673 + z * -0.00000027557319223986))));
    return (float)((q & 2) ? -s : s);
}
static inline float hf_fast_sinf(float x)
{
    if (__builtin_expect(__builtin_fabsf(x) <= 16.0f, 1)) {
        double xd = (double)x;
        double kd = __builtin_roundeven(xd * 0.63661977236758134308);
        int q = (int)kd;
        double y = xd - kd * 1.57079632679489661923;
        return hf_fast_sin_quad(q, y);
    }
    return sinf(x);
}
static inline float hf_fast_cosf(float x)
{
    if (__builtin_expect(__builtin_fabsf(x) <= 16.0f, 1)) {
        double xd = (double)x;
        double kd = __builtin_roundeven(xd * 0.63661977236758134308);
        int q = (int)kd + 1;
        double y = xd - kd * 1.57079632679489661923;
        return hf_fast_sin_quad(q, y);
    }
    return cosf(x);
}

/* CRT/math half of the fast path. Returns 1 when `f` was one of these
 * (rsp already popped), 0 when core.c owns it. */
static inline int hle_fast_crt(uint8_t f, uint64_t *r, uint8_t (*xmm)[16])
{
    switch (f) {
    case HF_MEMCPY:
        if (r[1] && r[2] && r[8])
            memcpy((void *)(uintptr_t)r[1], (const void *)(uintptr_t)r[2], (size_t)r[8]);
        r[0] = r[1];
        break;
    case HF_MEMSET:
        if (r[1] && r[8])
            memset((void *)(uintptr_t)r[1], (int32_t)r[2] & 0xFF, (size_t)r[8]);
        r[0] = r[1];
        break;
    case HF_MEMCMP:
        r[0] = (uint32_t)(r[8] ? memcmp((const void *)(uintptr_t)r[1],
                                         (const void *)(uintptr_t)r[2], (size_t)r[8]) : 0);
        break;
    case HF_STRCHR:
        r[0] = r[1] ? (uint64_t)(uintptr_t)strchr((const char *)(uintptr_t)r[1], (int32_t)r[2]) : 0;
        break;
    case HF_SINF:   hf_retf(xmm, hf_fast_sinf(hf_argf(xmm, 0))); break;
    case HF_COSF:   hf_retf(xmm, hf_fast_cosf(hf_argf(xmm, 0))); break;
    case HF_TANF:   hf_retf(xmm, tanf(hf_argf(xmm, 0))); break;
    case HF_FLOORF: hf_retf(xmm, __builtin_floorf(hf_argf(xmm, 0))); break;
    case HF_CEILF:  hf_retf(xmm, __builtin_ceilf(hf_argf(xmm, 0))); break;
    case HF_SQRTF:  hf_retf(xmm, __builtin_sqrtf(hf_argf(xmm, 0))); break;
    case HF_EXPF:   hf_retf(xmm, expf(hf_argf(xmm, 0))); break;
    case HF_LOGF:   hf_retf(xmm, logf(hf_argf(xmm, 0))); break;
    case HF_POWF:   hf_retf(xmm, powf(hf_argf(xmm, 0), hf_argf(xmm, 1))); break;
    case HF_ATAN2F: hf_retf(xmm, atan2f(hf_argf(xmm, 0), hf_argf(xmm, 1))); break;
    case HF_FMODF:  hf_retf(xmm, fmodf(hf_argf(xmm, 0), hf_argf(xmm, 1))); break;
    case HF_FABS: {
        double d;
        memcpy(&d, xmm[0], 8);                /* f64[0] */
        d = fabs(d);
        memset(xmm[0], 0, 16);                /* RETD: u64[1] = 0 */
        memcpy(xmm[0], &d, 8);
        break;
    }
    default:
        return 0;
    }
    r[4] += 8;
    return 1;
}
