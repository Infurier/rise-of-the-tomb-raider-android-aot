/* Host ABI test for runtime/src/hle_fast_v3.h (cpu-perf-v3).
 * Checks the fast CRT/math wrappers against the GENERIC handlers'
 * semantics (ucrt.c / ue5_compat.c), not just "a memcpy happened":
 * return registers, guards, memcmp zero-extension, RETF/RETD XMM0
 * clearing, rax/XMM1 preservation, rsp pop, bit-exact libm results.
 *   cc -O2 -ffp-contract=off -I runtime/src tests/test_hle_fast_v3.c -lm
 */
#include "hle_fast_v3.h"
#include <stdio.h>
#include <stdlib.h>

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)

static uint64_t r[16];
static uint8_t xmm[16][16];
static void setup(void)
{
    for (int i = 0; i < 16; i++) r[i] = 0xA500000000000000ull + (uint64_t)i;
    r[4] = 0x100000;                                   /* rsp */
    memset(xmm, 0x5A, sizeof xmm);
}
static void setf(int i, float v) { memcpy(xmm[i], &v, 4); }
static float getf(int i) { float v; memcpy(&v, xmm[i], 4); return v; }
static uint32_t fbits(float v) { uint32_t b; memcpy(&b, &v, 4); return b; }
static int xmm0_rest_zero(void)
{
    for (int i = 4; i < 16; i++) if (xmm[0][i]) return 0;
    return 1;
}
static int xmm_untouched(int i)
{
    for (int k = 0; k < 16; k++) if (xmm[i][k] != 0x5A) return 0;
    return 1;
}

int main(void)
{
    char dst[64], src[64];
    /* classification: hot names in, everything else out */
    CHECK(hle_fast_id("memcpy") == HF_MEMCPY);
    CHECK(hle_fast_id("sinf") == HF_SINF);
    CHECK(hle_fast_id("TryAcquireSRWLockExclusive") == HF_SRW_TRY_X);
    CHECK(hle_fast_id("AcquireSRWLockExclusive") == HF_NONE);   /* blocking: generic */
    CHECK(hle_fast_id("RtlTryAcquireSRWLockExclusive") == HF_NONE);
    CHECK(hle_fast_id("malloc") == HF_NONE);
    CHECK(hle_fast_id(NULL) == HF_NONE);
    CHECK(hle_fast_crt(HF_QPC, r, xmm) == 0);                   /* core.c owns it */

    /* memcpy: bytes, rax=dst, rsp pop, other regs/XMM untouched */
    setup(); memset(dst, 0, sizeof dst); memcpy(src, "hello world", 12);
    r[1] = (uint64_t)(uintptr_t)dst; r[2] = (uint64_t)(uintptr_t)src; r[8] = 12;
    CHECK(hle_fast_crt(HF_MEMCPY, r, xmm) == 1);
    CHECK(!memcmp(dst, "hello world", 12));
    CHECK(r[0] == (uint64_t)(uintptr_t)dst && r[4] == 0x100008);
    CHECK(r[3] == 0xA500000000000003ull && r[9] == 0xA500000000000009ull && xmm_untouched(0));
    /* guards exactly like memcpy_: NULL src / n=0 skip the work, still return dst */
    setup(); memset(dst, 0x11, sizeof dst);
    r[1] = (uint64_t)(uintptr_t)dst; r[2] = 0; r[8] = 12;
    CHECK(hle_fast_crt(HF_MEMCPY, r, xmm) == 1);
    CHECK(dst[0] == 0x11 && r[0] == (uint64_t)(uintptr_t)dst);
    setup(); r[1] = 0; r[2] = (uint64_t)(uintptr_t)src; r[8] = 12;
    CHECK(hle_fast_crt(HF_MEMCPY, r, xmm) == 1 && r[0] == 0);

    /* memset: (int32_t)rdx & 0xFF, rax=dst */
    setup(); memset(dst, 0, sizeof dst);
    r[1] = (uint64_t)(uintptr_t)dst; r[2] = 0xDEADBE00ull | 0xAB; r[8] = 5;
    CHECK(hle_fast_crt(HF_MEMSET, r, xmm) == 1);
    CHECK((uint8_t)dst[0] == 0xAB && (uint8_t)dst[4] == 0xAB && dst[5] == 0);
    CHECK(r[0] == (uint64_t)(uintptr_t)dst && r[4] == 0x100008);

    /* memcmp: RET((uint32_t)...) -- negative ZERO-extended, n=0 -> 0 */
    setup(); r[1] = (uint64_t)(uintptr_t)"abc"; r[2] = (uint64_t)(uintptr_t)"abd"; r[8] = 3;
    CHECK(hle_fast_crt(HF_MEMCMP, r, xmm) == 1);
    CHECK(r[0] == (uint32_t)memcmp("abc", "abd", 3));
    CHECK((int32_t)r[0] < 0 && (r[0] >> 32) == 0);
    setup(); r[1] = (uint64_t)(uintptr_t)"abd"; r[2] = (uint64_t)(uintptr_t)"abc"; r[8] = 3;
    hle_fast_crt(HF_MEMCMP, r, xmm); CHECK((int32_t)r[0] > 0);
    setup(); r[1] = 0; r[2] = 0; r[8] = 0;
    hle_fast_crt(HF_MEMCMP, r, xmm); CHECK(r[0] == 0);

    /* strchr: hit, miss=NULL, NUL terminator, NULL string, (int32_t)rdx */
    const char *s = "rise/of";
    setup(); r[1] = (uint64_t)(uintptr_t)s; r[2] = '/';
    hle_fast_crt(HF_STRCHR, r, xmm); CHECK(r[0] == (uint64_t)(uintptr_t)(s + 4));
    setup(); r[1] = (uint64_t)(uintptr_t)s; r[2] = 'z';
    hle_fast_crt(HF_STRCHR, r, xmm); CHECK(r[0] == 0);
    setup(); r[1] = (uint64_t)(uintptr_t)s; r[2] = 0;
    hle_fast_crt(HF_STRCHR, r, xmm); CHECK(r[0] == (uint64_t)(uintptr_t)(s + 7));
    setup(); r[1] = 0; r[2] = 'a';
    hle_fast_crt(HF_STRCHR, r, xmm); CHECK(r[0] == 0 && r[4] == 0x100008);

    /* float math: bit-exact vs host libm over awkward inputs (incl.
     * NaN/Inf/-0/denormal-ish), RETF clears XMM0[4..15], rax kept */
    const float xs[] = { 0.0f, -0.0f, 0.5f, -1.25f, 3.14159265f, 100.0f, -1000.5f,
                         1e-30f, 1e30f, INFINITY, -INFINITY, NAN, 2.5f, -2.5f };
    const struct { uint8_t id; float (*fn)(float); } f1[] = {
        { HF_SINF, sinf }, { HF_COSF, cosf }, { HF_TANF, tanf },
        { HF_FLOORF, floorf }, { HF_CEILF, ceilf }, { HF_SQRTF, sqrtf },
        { HF_EXPF, expf }, { HF_LOGF, logf },
    };
    for (size_t k = 0; k < sizeof f1 / sizeof f1[0]; k++)
        for (size_t i = 0; i < sizeof xs / sizeof xs[0]; i++) {
            setup(); setf(0, xs[i]);
            CHECK(hle_fast_crt(f1[k].id, r, xmm) == 1);
            float want = f1[k].fn(xs[i]);
            /* NaN payloads: same libm call, but a compiler may still
             * differ in payload propagation; require NaN-ness there,
             * bit-exact everywhere else. */
            if (isnan(want)) CHECK(isnan(getf(0)));
            else CHECK(fbits(getf(0)) == fbits(want));
            CHECK(xmm0_rest_zero());
            CHECK(r[0] == 0xA500000000000000ull && r[4] == 0x100008);
            CHECK(xmm_untouched(1) && xmm_untouched(15));
        }

    /* two-arg float: AF(0)/AF(1), XMM1 preserved bit for bit */
    const struct { uint8_t id; float (*fn)(float, float); } f2[] = {
        { HF_POWF, powf }, { HF_ATAN2F, atan2f }, { HF_FMODF, fmodf },
    };
    for (size_t k = 0; k < sizeof f2 / sizeof f2[0]; k++) {
        setup(); setf(0, 2.5f); setf(1, 0.75f);
        uint8_t keep[16]; memcpy(keep, xmm[1], 16);
        CHECK(hle_fast_crt(f2[k].id, r, xmm) == 1);
        CHECK(fbits(getf(0)) == fbits(f2[k].fn(2.5f, 0.75f)));
        CHECK(xmm0_rest_zero() && !memcmp(keep, xmm[1], 16));
        CHECK(r[0] == 0xA500000000000000ull);
    }

    /* fabs (double, RETD): low 64 = result, high 64 zeroed, rax kept */
    setup(); double d = -123.456; memcpy(xmm[0], &d, 8);
    CHECK(hle_fast_crt(HF_FABS, r, xmm) == 1);
    double out; memcpy(&out, xmm[0], 8);
    CHECK(out == 123.456);
    for (int i = 8; i < 16; i++) CHECK(xmm[0][i] == 0);
    CHECK(r[0] == 0xA500000000000000ull && r[4] == 0x100008);

    printf(fails ? "hle_fast_v3: %d FAILURES\n" : "hle_fast_v3: all checks passed\n", fails);
    return fails != 0;
}
