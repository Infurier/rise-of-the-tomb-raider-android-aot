/*
 * rottr_crt.c - UCRT / VCRUNTIME140 imports used by ROTTR.exe that ucrt.c does
 * not cover yet. Same conventions as ucrt.c: host functions read Win64 args
 * with A/AP/AS/AW/AI and return with RET/RETV/RETD; memory is identity
 * mapped, so guest pointers are host pointers. In particular a guest FILE*
 * is a host FILE* (ucrt.c's __acrt_iob_func hands out sentinel addresses for
 * stdin/stdout/stderr, resolved back through w64_ucrt_fp()).
 */
#define _GNU_SOURCE
#include "w64.h"
#include <ctype.h>
#include <errno.h>
#include <fenv.h>
#include <limits.h>
#include <locale.h>
#include <math.h>
#include <pthread.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <wctype.h>

extern FILE *w64_ucrt_fp(uint64_t a);   /* ucrt.c: iob sentinels -> std streams */

/* ================= string (api-ms-win-crt-string-l1-1-0) ================= */
static void strlwr_(CPU *c)
{
    char *s = AP(0);
    if (s) for (char *p = s; *p; p++) *p = (char)tolower((unsigned char)*p);
    RET(A(0));
}
static void strcat_(CPU *c)
{
    char *dst = AP(0); const char *src = AS(1);
    if (dst && src) strcat(dst, src);
    RET(A(0));
}
static void strcpy_(CPU *c)
{
    char *dst = AP(0); const char *src = AS(1);
    if (dst && src) strcpy(dst, src);
    RET(A(0));
}
static void isupper_(CPU *c)
{
    int ch = AI(0);
    RET((uint32_t)(ch >= 0 && ch <= 255 ? isupper(ch) : 0));
}
static int w16_in(const uint16_t *set, uint16_t ch)
{
    for (; *set; set++) if (*set == ch) return 1;
    return 0;
}
static void wcstok_s_(CPU *c)
{
    uint16_t *s = AP(0);
    const uint16_t *delim = AW(1);
    uint64_t ctx = A(2);
    if (!delim || !ctx) RET(0);
    if (!s) s = (uint16_t *)(uintptr_t)rd64(ctx);
    if (!s) RET(0);
    while (*s && w16_in(delim, *s)) s++;
    if (!*s) { wr64(ctx, (uint64_t)(uintptr_t)s); RET(0); }
    uint16_t *tok = s;
    while (*s && !w16_in(delim, *s)) s++;
    if (*s) *s++ = 0;
    wr64(ctx, (uint64_t)(uintptr_t)s);
    RET((uint64_t)(uintptr_t)tok);
}
static __thread char *t_strtok_state;
static void strtok_(CPU *c)
{
    char *s = AP(0);
    const char *delim = AS(1);
    if (!delim) RET(0);
    if (!s) s = t_strtok_state;
    if (!s) RET(0);
    while (*s && strchr(delim, *s)) s++;
    if (!*s) { t_strtok_state = s; RET(0); }
    char *tok = s;
    while (*s && !strchr(delim, *s)) s++;
    if (*s) *s++ = 0;
    t_strtok_state = s;
    RET((uint64_t)(uintptr_t)tok);
}
static void wcsdup_(CPU *c)
{
    const uint16_t *s = AW(0);
    if (!s) RET(0);
    size_t n = (w16len(s) + 1) * 2;
    uint16_t *d = malloc(n);
    if (d) memcpy(d, s, n);
    RET((uint64_t)(uintptr_t)d);
}
static void wcscat_(CPU *c)
{
    uint16_t *dst = AP(0); const uint16_t *src = AW(1);
    if (dst && src) memcpy(dst + w16len(dst), src, (w16len(src) + 1) * 2);
    RET(A(0));
}
static int w16_cmp(const uint16_t *a, const uint16_t *b, int fold)
{
    for (;; a++, b++) {
        uint16_t x = *a, y = *b;
        if (fold) { x = (uint16_t)towlower(x); y = (uint16_t)towlower(y); }
        if (x != y) return (int)x - (int)y;
        if (!x) return 0;
    }
}
static void wcscmp_(CPU *c) { RET((uint32_t)(AW(0) && AW(1) ? w16_cmp(AW(0), AW(1), 0) : 0)); }
static void wcscoll_(CPU *c) { RET((uint32_t)(AW(0) && AW(1) ? w16_cmp(AW(0), AW(1), 0) : 0)); }
static void wcsicoll_(CPU *c) { RET((uint32_t)(AW(0) && AW(1) ? w16_cmp(AW(0), AW(1), 1) : 0)); }
static void wcslen_(CPU *c) { RET(A(0) ? w16len(AW(0)) : 0); }

/* ================= stdio (api-ms-win-crt-stdio-l1-1-0) ================= */
/* Wide format -> UTF-8 with %s/%S meaning swapped, as in ucrt.c: in a wide
 * printf %s is a wide string and %S/%hs a narrow one; w64_vformat wants %ls
 * for wide and %s for narrow. */
static void fmt_w16_to_utf8(const uint16_t *wfmt, char *out, size_t cap)
{
    char *u = w16_to_utf8(wfmt, -1);
    size_t o = 0;
    for (const char *p = u; *p && o + 4 < cap; ) {
        if (*p != '%') { out[o++] = *p++; continue; }
        out[o++] = *p++;
        if (*p == '%') { out[o++] = *p++; continue; }
        while (*p && strchr("-+ #0'0123456789.*", *p) && o + 4 < cap) out[o++] = *p++;
        int is_h = 0, is_l = 0;
        while (*p && o + 4 < cap) {
            if (*p == 'h') { is_h = 1; out[o++] = *p++; }
            else if (*p == 'l') { is_l = 1; out[o++] = *p++; }
            else if (strchr("Izjtw", *p)) out[o++] = *p++;
            else break;
        }
        if (*p == 's') {
            if (!is_h && !is_l) out[o++] = 'l';
            out[o++] = 's'; p++;
        } else if (*p == 'S') { out[o++] = 's'; p++; }
        else if (*p) out[o++] = *p++;
    }
    out[o] = 0;
    free(u);
}
/* Format a guest va_list into a malloc'd string; *len = full length. */
static char *format_va(const char *fmt, uint64_t va, int *len)
{
    w64_va v = { NULL, 0, va };
    int n = w64_vformat(NULL, 0, fmt, &v);
    char *buf = malloc((size_t)n + 1);
    w64_va v2 = { NULL, 0, va };
    w64_vformat(buf, (size_t)n + 1, fmt, &v2);
    if (len) *len = n;
    return buf;
}
/* __stdio_common_vswprintf_s(opts, buf, size, fmt, locale, va) - no maxcount. */
static void vswprintf_s_(CPU *c)
{
    uint16_t *buf = AP(1); size_t cap = (size_t)A(2); const uint16_t *wfmt = AW(3);
    if (!buf || !cap || !wfmt) RET((uint32_t)-1);
    char fmt[2048]; fmt_w16_to_utf8(wfmt, fmt, sizeof fmt);
    int n; char *tmp = format_va(fmt, A(5), &n);
    /* wide length of the UTF-8 result */
    size_t wn = 0;
    for (int i = 0; tmp[i]; i++) if ((tmp[i] & 0xC0) != 0x80) wn++;
    if (wn >= cap) { buf[0] = 0; free(tmp); RET((uint32_t)-1); }  /* _s: overflow is an error */
    int wrote = utf8_to_w16(tmp, buf, (int)cap);
    free(tmp);
    RET((uint32_t)(wrote > 0 ? wrote - 1 : 0));
}
/* __stdio_common_vfprintf_s(opts, stream, fmt, locale, va) */
static void vfprintf_s_(CPU *c)
{
    FILE *f = A(1) ? w64_ucrt_fp(A(1)) : NULL;
    const char *fmt = AS(2);
    if (!f || !fmt) RET((uint32_t)-1);
    int n; char *tmp = format_va(fmt, A(4), &n);
    size_t w = fwrite(tmp, 1, (size_t)n, f);
    free(tmp);
    RET((uint32_t)(w == (size_t)n ? n : -1));
}
/* __stdio_common_vsprintf_p(opts, buf, cap, fmt, locale, va): positional
 * parameters %1!d! - rewrite to a plain format with the va slots reordered
 * to match, then let w64_vformat do the work. */
static void vsprintf_p_(CPU *c)
{
    char *buf = AP(1); size_t cap = (size_t)A(2); const char *fmt = AS(3);
    uint64_t va = A(5);
    if (!fmt || (buf && !cap)) RET((uint32_t)-1);
    size_t flen = strlen(fmt);
    char *nfmt = malloc(flen + 1);
    uint64_t *slots = malloc((flen / 2 + 2) * sizeof(uint64_t));
    size_t o = 0, nslot = 0;
    int positional = 0, plain = 0, bad = 0;
    for (size_t i = 0; fmt[i] && !bad; ) {
        if (fmt[i] != '%') { nfmt[o++] = fmt[i++]; continue; }
        if (fmt[i + 1] == '%') { nfmt[o++] = '%'; nfmt[o++] = '%'; i += 2; continue; }
        size_t j = i + 1;
        long pos = 0; int digits = 0;
        while (isdigit((unsigned char)fmt[j])) { pos = pos * 10 + (fmt[j++] - '0'); digits = 1; }
        if (digits && fmt[j] == '!') {
            const char *bang = strchr(fmt + j + 1, '!');
            if (!bang || pos < 1 || plain) { bad = 1; break; }
            positional = 1;
            nfmt[o++] = '%';
            size_t sl = (size_t)(bang - (fmt + j + 1));
            memcpy(nfmt + o, fmt + j + 1, sl); o += sl;
            slots[nslot++] = rd64(va + 8 * (uint64_t)(pos - 1));
            i = (size_t)(bang - fmt) + 1;
        } else {
            if (positional) { bad = 1; break; }   /* MS forbids mixing positional and plain */
            plain = 1;
            nfmt[o++] = fmt[i++];   /* plain conversion: copy through verbatim */
            while (fmt[i] && !strchr("diouxXeEfFgGaAcspn%", fmt[i])) nfmt[o++] = fmt[i++];
            if (fmt[i]) nfmt[o++] = fmt[i++];
        }
    }
    nfmt[o] = 0;
    int n;
    if (bad) { free(nfmt); free(slots); RET((uint32_t)-1); }
    if (!positional) {
        char *tmp = format_va(fmt, va, &n);
        if (buf) {
            if ((size_t)n >= cap) { buf[0] = 0; free(tmp); free(nfmt); free(slots); RET((uint32_t)-1); }
            memcpy(buf, tmp, (size_t)n + 1);
        }
        free(tmp);
    } else {
        char *tmp = format_va(nfmt, (uint64_t)(uintptr_t)slots, &n);
        if (buf) {
            if ((size_t)n >= cap) { buf[0] = 0; free(tmp); free(nfmt); free(slots); RET((uint32_t)-1); }
            memcpy(buf, tmp, (size_t)n + 1);
        }
        free(tmp);
    }
    free(nfmt); free(slots);
    RET((uint32_t)n);
}
static void fsetpos_(CPU *c)
{
    FILE *f = A(0) ? w64_ucrt_fp(A(0)) : NULL;
    if (!f || !A(1)) RET((uint32_t)-1);
    RET((uint32_t)fseeko(f, (off_t)(int64_t)rd64(A(1)), SEEK_SET));  /* MSVC fpos_t is __int64 */
}
static void fgetpos_(CPU *c)
{
    FILE *f = A(0) ? w64_ucrt_fp(A(0)) : NULL;
    if (!f || !A(1)) RET((uint32_t)-1);
    off_t p = ftello(f);
    if (p < 0) RET((uint32_t)-1);
    wr64(A(1), (uint64_t)p);
    RET(0);
}
static void wfsopen_(CPU *c)
{
    if (!A(0) || !A(1)) RET(0);
    char *u = w16_to_utf8(AW(0), -1), *mu = w16_to_utf8(AW(1), -1), p[1024];
    w64_host_path(u, p, sizeof p);
    char hm[16]; int j = 0;
    for (int i = 0; mu[i] && mu[i] != ',' && j < 14; i++)
        if (!strchr("tSRcne", mu[i])) hm[j++] = mu[i];   /* strip MS-only mode flags */
    hm[j] = 0;
    FILE *f = w64_fopen_host(p, hm[0] ? hm : "rb");              /* shflag (A(2)) ignored: no share locks */
    free(u); free(mu);
    RET((uint64_t)(uintptr_t)f);
}
/* _get_stream_buffer_pointers(stream, &base, &ptr, &count): iostream filebuf
 * peeks at the CRT buffer. Host FILE internals are not guest-visible, so
 * report "no buffer" (NULL base/ptr, 0 count); filebuf then goes through its
 * overflow/underflow path instead of touching buffer memory directly. */
static char *g_sbp_base, *g_sbp_ptr;
static int g_sbp_count;
static void get_stream_buffer_pointers_(CPU *c)
{
    g_sbp_base = NULL; g_sbp_ptr = NULL; g_sbp_count = 0;
    if (A(1)) wr64(A(1), (uint64_t)(uintptr_t)&g_sbp_base);
    if (A(2)) wr64(A(2), (uint64_t)(uintptr_t)&g_sbp_ptr);
    if (A(3)) wr64(A(3), (uint64_t)(uintptr_t)&g_sbp_count);
    RETV();
}
static void dup2_(CPU *c)
{
    /* The game _wfopen()s its own log then _dup2()s it over fds 1 and 2.
     * Host fd 2 IS stderr.log, so every device export's stderr section
     * stopped dead at crashpad (2026-12-14 log: last stderr lines are the
     * two _dup2 boot-imp lines) while the game ran on to Mountain Peak.
     * Refuse to hand the guest the host std fds; its FILE* log still works. */
    if (AI(1) >= 0 && AI(1) <= 2) {
        w64_log_error("[crt] _dup2(%d, %d) refused: host std fd kept (stderr.log stays alive)", AI(0), AI(1));
        RET(0);
    }
    RET((uint32_t)(dup2(AI(0), AI(1)) < 0 ? -1 : 0));
}
static int g_fmode = 0x4000;    /* _O_TEXT, the CRT default */
static void p_fmode_(CPU *c) { RET((uint64_t)(uintptr_t)&g_fmode); }

/* __stdio_common_vfscanf(opts, stream, fmt, locale, va): hand-rolled scanner
 * over the host FILE* (guest va_list is a pointer to 8-byte slots). Supports
 * %d%i%u%x%X%o %f%e%g%a %c %s %[...] %p %n %%, width, *, and hh/h/l/ll/I32/
 * I64/z lengths (Win64 long is 32-bit; %ls/%lc write UTF-16). */
typedef struct { FILE *f; int pb; long consumed; } scan_t;
static int scan_getc(scan_t *s)
{
    int ch = s->pb >= 0 ? s->pb : fgetc(s->f);
    s->pb = -1;
    if (ch != EOF) s->consumed++;
    return ch;
}
static void scan_ungetc(scan_t *s, int ch)
{
    if (ch != EOF) { s->pb = ch; s->consumed--; }
}
static int scan_skip_ws(scan_t *s)
{
    int ch;
    do { ch = scan_getc(s); } while (ch != EOF && isspace(ch));
    scan_ungetc(s, ch);
    return ch;   /* EOF if input exhausted */
}
static void store_int(uint64_t dst, int bytes, uint64_t v)
{
    if (!dst) return;
    if (bytes == 1) wr8(dst, (uint8_t)v);
    else if (bytes == 2) wr16(dst, (uint16_t)v);
    else if (bytes == 4) wr32(dst, (uint32_t)v);
    else wr64(dst, v);
}
static void vfscanf_(CPU *c)
{
    FILE *f = A(1) ? w64_ucrt_fp(A(1)) : NULL;
    const char *fmt = AS(2);
    uint64_t va = A(4);
    if (!f || !fmt) RET((uint32_t)-1);
    scan_t s = { f, -1, 0 };
    int matched = 0, input_fail = 0;
    const char *p = fmt;
    while (*p) {
        if (isspace((unsigned char)*p)) {
            while (isspace((unsigned char)*p)) p++;
            scan_skip_ws(&s);
            continue;
        }
        if (*p != '%') {
            int ch = scan_getc(&s);
            if (ch == EOF) { input_fail = 1; break; }
            if (ch != (unsigned char)*p) { scan_ungetc(&s, ch); goto done; }
            p++;
            continue;
        }
        p++;
        if (*p == '%') {
            if (scan_skip_ws(&s) == EOF) { input_fail = 1; break; }
            int ch = scan_getc(&s);
            if (ch != '%') { scan_ungetc(&s, ch); goto done; }
            p++;
            continue;
        }
        int suppress = 0, width = 0, bytes = 4, wide = 0, is_double = 0;
        if (*p == '*') { suppress = 1; p++; }
        while (isdigit((unsigned char)*p)) width = width * 10 + (*p++ - '0');
        for (;;) {
            if (p[0] == 'h' && p[1] == 'h') { bytes = 1; p += 2; }
            else if (*p == 'h') { bytes = 2; p++; }
            else if (p[0] == 'l' && p[1] == 'l') { bytes = 8; p += 2; }
            else if (*p == 'l') { wide = 1; is_double = 1; p++; }   /* %ld is 32-bit on Win64 */
            else if (*p == 'L') { is_double = 1; p++; }
            else if (p[0] == 'I' && p[1] == '6' && p[2] == '4') { bytes = 8; p += 3; }
            else if (p[0] == 'I' && p[1] == '3' && p[2] == '2') { bytes = 4; p += 3; }
            else if (*p == 'I' || *p == 'z' || *p == 'j' || *p == 't') { bytes = 8; p++; }
            else if (*p == 'w') { wide = 1; p++; }
            else break;
        }
        char conv = *p ? *p++ : 0;
        uint64_t dst = 0;
        if (!suppress && conv != 0) { dst = rd64(va); va += 8; }
        if (conv == 'n') { store_int(dst, bytes, (uint64_t)s.consumed); continue; }
        if (conv == 'c' || conv == '[') {
            int want = conv == 'c' ? (width > 0 ? width : 1) : (width > 0 ? width : INT_MAX);
            uint8_t set[256]; int negate = 0;
            if (conv == '[') {
                memset(set, 0, sizeof set);
                if (*p == '^') { negate = 1; p++; }
                int first = 1;
                while (*p && (*p != ']' || first)) {
                    first = 0;
                    if (p[1] == '-' && p[2] && p[2] != ']') {
                        for (int k = (unsigned char)p[0]; k <= (unsigned char)p[2]; k++) set[k] = 1;
                        p += 3;
                    } else set[(unsigned char)*p++] = 1;
                }
                if (*p == ']') p++;
            }
            int got = 0;
            while (got < want) {
                int ch = scan_getc(&s);
                if (ch == EOF) { if (!got) input_fail = 1; break; }
                if (conv == '[' && (set[ch] == negate)) { scan_ungetc(&s, ch); break; }
                if (dst) {
                    if (wide) wr16(dst + 2 * (uint64_t)got, (uint16_t)ch);
                    else wr8(dst + (uint64_t)got, (uint8_t)ch);
                }
                got++;
            }
            if (!got) goto done;
            if (conv == '[' && dst) {
                if (wide) wr16(dst + 2 * (uint64_t)got, 0); else wr8(dst + (uint64_t)got, 0);
            }
            if (!suppress) matched++;
            continue;
        }
        if (scan_skip_ws(&s) == EOF) { input_fail = 1; break; }
        if (conv == 's') {
            int limit = width > 0 ? width : INT_MAX, got = 0, ch;
            while (got < limit && (ch = scan_getc(&s)) != EOF && !isspace(ch)) {
                if (dst) {
                    if (wide) wr16(dst + 2 * (uint64_t)got, (uint16_t)ch);
                    else wr8(dst + (uint64_t)got, (uint8_t)ch);
                }
                got++;
            }
            if (got < limit) scan_ungetc(&s, ch);
            if (!got) goto done;
            if (dst) { if (wide) wr16(dst + 2 * (uint64_t)got, 0); else wr8(dst + (uint64_t)got, 0); }
            if (!suppress) matched++;
            continue;
        }
        /* numeric conversions: collect a token, convert with host strto* */
        char tok[128]; int tl = 0, limit = width > 0 ? width : (int)sizeof tok - 1;
        if (limit > (int)sizeof tok - 1) limit = (int)sizeof tok - 1;
        int ch = scan_getc(&s);
        if (ch == '+' || ch == '-') { if (tl < limit) tok[tl++] = (char)ch; ch = scan_getc(&s); }
        int is_float = strchr("fFeEgGaA", conv) != NULL;
        if (is_float && (ch == 'i' || ch == 'I' || ch == 'n' || ch == 'N')) {
            while (ch != EOF && isalpha(ch) && tl < limit) { tok[tl++] = (char)ch; ch = scan_getc(&s); }
        } else if (is_float) {
            int seen_digit = 0, seen_dot = 0;
            while (ch != EOF && tl < limit) {
                if (isdigit(ch)) seen_digit = 1;
                else if (ch == '.' && !seen_dot) seen_dot = 1;
                else if ((ch == 'e' || ch == 'E') && seen_digit) {
                    tok[tl++] = (char)ch; ch = scan_getc(&s);
                    if ((ch == '+' || ch == '-') && tl < limit) { tok[tl++] = (char)ch; ch = scan_getc(&s); }
                    continue;
                } else break;
                tok[tl++] = (char)ch; ch = scan_getc(&s);
            }
            (void)seen_digit;
        } else {
            int base = conv == 'i' ? 0 : conv == 'o' ? 8 : (conv == 'x' || conv == 'X' || conv == 'p') ? 16 : 10;
            if (ch == '0' && tl < limit) {
                tok[tl++] = '0'; ch = scan_getc(&s);
                if ((ch == 'x' || ch == 'X') && base != 10 && base != 8 && tl < limit) {
                    tok[tl++] = (char)ch; ch = scan_getc(&s);
                }
            }
            while (ch != EOF && tl < limit) {
                int ok = base == 16 || base == 0 ? isxdigit(ch)
                       : base == 8 ? (ch >= '0' && ch <= '7') : isdigit(ch);
                if (!ok) break;
                tok[tl++] = (char)ch; ch = scan_getc(&s);
            }
            (void)base;
        }
        scan_ungetc(&s, ch);
        tok[tl] = 0;
        char *end = NULL;
        if (is_float) {
            double v = strtod(tok, &end);
            if (end == tok) goto done;
            if (dst) {
                if (is_double) memcpy((void *)(uintptr_t)dst, &v, 8);
                else { float fv = (float)v; memcpy((void *)(uintptr_t)dst, &fv, 4); }
            }
        } else if (conv == 'd' || conv == 'i') {
            long long v = strtoll(tok, &end, conv == 'i' ? 0 : 10);
            if (end == tok) goto done;
            store_int(dst, bytes, (uint64_t)v);
        } else if (strchr("uxXop", conv)) {
            unsigned long long v = strtoull(tok, &end, conv == 'o' ? 8 : conv == 'u' ? 10 : 16);
            if (end == tok) goto done;
            store_int(dst, conv == 'p' ? 8 : bytes, v);
        } else goto done;
        if (!suppress) matched++;
    }
done:
    if (s.pb >= 0) ungetc(s.pb, f);   /* hand the lookahead char back to the stream */
    RET((uint32_t)(input_fail && !matched ? -1 : matched));
}

/* ================= convert (api-ms-win-crt-convert-l1-1-0) ================= */
static void atol_(CPU *c)
{
    long long v = A(0) ? atoll(AS(0)) : 0;   /* Win64 long is 32-bit: clamp */
    if (v > INT32_MAX) v = INT32_MAX;
    if (v < INT32_MIN) v = INT32_MIN;
    RET((uint32_t)(int32_t)v);
}
static void strtoui64_(CPU *c)
{
    const char *s = AS(0); char *end = NULL;
    uint64_t v = s ? strtoull(s, &end, AI(2)) : 0;
    if (A(1)) wr64(A(1), (uint64_t)(uintptr_t)(s && end ? end : s));
    RET(v);
}
static void strtoull_(CPU *c) { strtoui64_(c); }
static void strtold_(CPU *c)
{
    const char *s = AS(0); char *end = NULL;
    double v = s ? (double)strtold(s, &end) : 0;   /* MSVC long double == double */
    if (A(1)) wr64(A(1), (uint64_t)(uintptr_t)(s && end ? end : s));
    RETD(v);
}
/* Decode one UTF-8 sequence (host strings are UTF-8 here); a stray byte is
 * taken as its Latin-1 code point rather than failing the conversion. */
static int utf8_decode(const unsigned char *s, uint32_t *cp)
{
    if (s[0] < 0x80) { *cp = s[0]; return 1; }
    int n = (s[0] & 0xE0) == 0xC0 ? 2 : (s[0] & 0xF0) == 0xE0 ? 3 : (s[0] & 0xF8) == 0xF0 ? 4 : 0;
    if (!n) { *cp = s[0]; return 1; }
    uint32_t v = s[0] & (0x7Fu >> n);
    for (int i = 1; i < n; i++) {
        if ((s[i] & 0xC0) != 0x80) { *cp = s[0]; return 1; }
        v = (v << 6) | (s[i] & 0x3Fu);
    }
    *cp = v;
    return n;
}
/* Convert src to UTF-16. byte_limit < 0 = whole string. Stores at most cap
 * units (plus NUL if it fits and the source ended); returns units needed /
 * converted excluding the NUL, or (size_t)-1 if it did not fit in cap. */
static size_t mb_to_w16(const char *src, long byte_limit, uint16_t *dst, size_t cap, int *truncated)
{
    const unsigned char *s = (const unsigned char *)src;
    size_t units = 0;
    long used = 0;
    *truncated = 0;
    while (*s && (byte_limit < 0 || used < byte_limit)) {
        uint32_t cp; int n = utf8_decode(s, &cp);
        if (byte_limit >= 0 && used + n > byte_limit) break;
        used += n; s += n;
        if (cp >= 0x10000) {
            if (dst && units + 2 <= cap) {
                dst[units] = (uint16_t)(0xD800 + ((cp - 0x10000) >> 10));
                dst[units + 1] = (uint16_t)(0xDC00 + ((cp - 0x10000) & 0x3FF));
            } else if (dst) *truncated = 1;
            units += 2;
        } else {
            if (dst && units < cap) dst[units] = (uint16_t)cp;
            else if (dst) *truncated = 1;
            units++;
        }
    }
    if (dst && !*truncated && units < cap) dst[units] = 0;
    return units;
}
static void mbstowcs_(CPU *c)
{
    uint16_t *dst = AP(0); const char *src = AS(1); size_t count = (size_t)A(2);
    if (!src) RET((uint64_t)-1);
    int trunc;
    if (!dst) RET(mb_to_w16(src, -1, NULL, 0, &trunc));
    size_t need = mb_to_w16(src, -1, NULL, 0, &trunc);
    size_t n = mb_to_w16(src, -1, dst, count, &trunc);
    RET(trunc ? count : (need < count ? need : n));
}
static void mbstowcs_s_(CPU *c)
{
    uint64_t pret = A(0);
    uint16_t *dst = AP(1); size_t cap = (size_t)A(2);
    const char *src = AS(3); size_t count = (size_t)A(4);
    if (!src || (!dst && cap)) {
        if (dst && cap) dst[0] = 0;
        if (pret) wr64(pret, 0);
        RET(22);    /* EINVAL */
    }
    long blimit = count == (size_t)-1 ? -1 : (long)count;
    int trunc;
    size_t need = mb_to_w16(src, blimit, NULL, 0, &trunc);
    if (!dst) { if (pret) wr64(pret, need + 1); RET(0); }
    if (need + 1 > cap) {
        if (count == (size_t)-1 && cap) {           /* _TRUNCATE */
            mb_to_w16(src, -1, dst, cap - 1, &trunc);
            dst[cap - 1] = 0;
            if (pret) wr64(pret, cap);
            RET(80);    /* STRUNCATE */
        }
        dst[0] = 0;
        if (pret) wr64(pret, 0);
        RET(34);        /* ERANGE */
    }
    mb_to_w16(src, blimit, dst, cap, &trunc);
    if (pret) wr64(pret, need + 1);
    RET(0);
}
static int itoa_buf(int32_t v, char *buf, int radix)
{
    if (radix < 2 || radix > 36) return -1;
    char tmp[40]; int n = 0;
    uint32_t u = (uint32_t)v;
    int neg = radix == 10 && v < 0;
    if (neg) u = (uint32_t)(-(int64_t)v);
    do {
        unsigned d = u % (unsigned)radix;
        tmp[n++] = (char)(d < 10 ? '0' + d : 'a' + d - 10);
        u /= (unsigned)radix;
    } while (u);
    int o = 0;
    if (neg) buf[o++] = '-';
    while (n) buf[o++] = tmp[--n];
    buf[o] = 0;
    return o;
}
static void itoa_(CPU *c)
{
    char *buf = AP(1);
    if (buf) itoa_buf(AI(0), buf, AI(2));
    RET(A(1));
}
static void itoa_s_(CPU *c)
{
    char *buf = AP(1); size_t cap = (size_t)A(2);
    if (!buf || !cap) RET(22);
    char tmp[40];
    int n = itoa_buf(AI(0), tmp, AI(3));
    if (n < 0) { buf[0] = 0; RET(22); }
    if ((size_t)n + 1 > cap) { buf[0] = 0; RET(34); }
    memcpy(buf, tmp, (size_t)n + 1);
    RET(0);
}

/* ================= runtime (api-ms-win-crt-runtime-l1-1-0) ================= */
/* __sys_nerr is a data import (extern int), not a function: the IAT slot must
 * hold the address of this int. Data imports are bound by w64_data_import(),
 * whose strong definition lives in ue5_compat.c, so this file cannot hook it
 * alone; the registered entry returns the address if called, and the parent
 * can wire rottr_crt_sys_nerr() into w64_data_import for the real binding. */
static int g_sys_nerr = 43;     /* MSVC errno values run 0..42 (EILSEQ) */
uint64_t rottr_crt_sys_nerr(void) { return (uint64_t)(uintptr_t)&g_sys_nerr; }
static void sys_nerr_(CPU *c) { RET(rottr_crt_sys_nerr()); }
static uint64_t g_terminate_handler;
static void set_terminate_(CPU *c)
{
    uint64_t prev = g_terminate_handler;
    g_terminate_handler = A(0);
    RET(prev);  /* stored/returned; ucrt.c's terminate still fatals, handler not invoked */
}
/* Delegate to KERNEL32 CreateThread/ExitThread so CRT threads get real
 * thread handles, TEB/TLS and exit semantics from k32_sync.c. */
static uint64_t call_kernel32(CPU *c, const char *name,
                              uint64_t a0, uint64_t a1, uint64_t a2,
                              uint64_t a3, uint64_t a4, uint64_t a5)
{
    w64_fn fn = w64_find("KERNEL32.dll", name);
    if (!fn) return 0;
    uint64_t rcx = c->rcx, rdx = c->rdx, r8 = c->r8, r9 = c->r9, rsp = c->rsp;
    c->rsp = rsp - 64;
    wr64(c->rsp, 0);                    /* dummy return address */
    wr64(c->rsp + 8 + 32, a4);
    wr64(c->rsp + 8 + 40, a5);
    c->rcx = a0; c->rdx = a1; c->r8 = a2; c->r9 = a3;
    fn(c);
    uint64_t r = c->rax;
    c->rcx = rcx; c->rdx = rdx; c->r8 = r8; c->r9 = r9; c->rsp = rsp;
    return r;
}
static void beginthread_(CPU *c)        /* _beginthread(start, stack, arg) */
{
    uint64_t h = call_kernel32(c, "CreateThread", 0, A(1), A(0), A(2), 0, 0);
    RET(h ? h : (uint64_t)-1);
}
static void beginthreadex_(CPU *c)      /* _beginthreadex(sec, stack, start, arg, flags, &tid) */
{
    RET(call_kernel32(c, "CreateThread", A(0), A(1), A(2), A(3), A(4), A(5)));
}
static void endthread_(CPU *c)
{
    call_kernel32(c, "ExitThread", 0, 0, 0, 0, 0, 0);   /* does not return */
    pthread_exit(NULL);
}
static void endthreadex_(CPU *c)  /* _endthreadex(code): was unimplemented -> returned 0, thread kept running */
{
    call_kernel32(c, "ExitThread", AU(0), 0, 0, 0, 0, 0);   /* does not return */
    pthread_exit(NULL);
}
static void strtok_s_(CPU *c)     /* strtok_s(str, delim, &ctx) */
{
    char *s = AP(0);
    const char *delim = AS(1);
    uint64_t ctx = A(2);
    if (!delim || !ctx) RET(0);
    if (!s) s = (char *)(uintptr_t)rd64(ctx);
    if (!s) RET(0);
    while (*s && strchr(delim, *s)) s++;
    if (!*s) { wr64(ctx, (uint64_t)(uintptr_t)s); RET(0); }
    char *tok = s;
    while (*s && !strchr(delim, *s)) s++;
    if (*s) *s++ = 0;
    wr64(ctx, (uint64_t)(uintptr_t)s);
    RET((uint64_t)(uintptr_t)tok);
}
static void clock_(CPU *c)        /* MSVC CLOCKS_PER_SEC = 1000 */
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    RET((uint32_t)(ts.tv_sec * 1000 + ts.tv_nsec / 1000000));
}
static void atoi64_(CPU *c) { RET(AS(0) ? (uint64_t)strtoll(AS(0), NULL, 10) : 0); }
static void i64toa_(CPU *c)       /* _i64toa(val, buf, radix) -> buf */
{
    int64_t v = (int64_t)A(0);
    char *buf = AP(1);
    int radix = AI(2);
    if (!buf) RET(0);
    if (radix < 2 || radix > 36) radix = 10;
    char tmp[66]; int n = 0, neg = 0;
    uint64_t u;
    if (v < 0 && radix == 10) { neg = 1; u = (uint64_t)(-(v + 1)) + 1; }
    else u = (uint64_t)v;
    do { int d = (int)(u % (uint64_t)radix); tmp[n++] = (char)(d < 10 ? '0' + d : 'a' + d - 10); u /= (uint64_t)radix; } while (u);
    char *o = buf;
    if (neg) *o++ = '-';
    while (n) *o++ = tmp[--n];
    *o = 0;
    RET(A(1));
}
static void fullpath_(CPU *c)     /* _fullpath(buf, path, maxlen) -> buf or NULL */
{
    char *buf = AP(0);
    const char *path = AS(1);
    size_t maxlen = (size_t)A(2);
    if (!path) RET(0);
    char tmp[1024];
    if (path[0] == '/' || path[1] == ':') snprintf(tmp, sizeof tmp, "%s", path);
    else {
        char cwd[768];
        if (!getcwd(cwd, sizeof cwd)) snprintf(cwd, sizeof cwd, "%s", w64_gamedir);
        snprintf(tmp, sizeof tmp, "%s/%s", cwd, path);
    }
    if (!buf) RET((uint64_t)(uintptr_t)strdup(tmp));
    if (strlen(tmp) + 1 > maxlen) RET(0);
    strcpy(buf, tmp);
    RET(A(0));
}
static void control87_(CPU *c)
{
    static unsigned state = 0x8001F;    /* exceptions masked, round-nearest, 64-bit precision */
    unsigned nw = AU(0), mask = AU(1);
    if (mask) {
        state = (state & ~mask) | (nw & mask);
        if (mask & 0x300) {             /* _MCW_RC */
            switch (state & 0x300) {
            case 0x100: fesetround(FE_DOWNWARD); break;
            case 0x200: fesetround(FE_UPWARD); break;
            case 0x300: fesetround(FE_TOWARDZERO); break;
            default:    fesetround(FE_TONEAREST); break;
            }
        }
    }
    RET(state);
}

/* ================= math (api-ms-win-crt-math-l1-1-0) ================= */
static void fdtest_(CPU *c)     /* short _fdtest(double *px): _FPCLASS_* code */
{
    if (!A(0)) RET(0);
    double v; memcpy(&v, AP(0), 8);
    int cls = fpclassify(v), neg = signbit(v) != 0, code;
    if (cls == FP_NAN) {
        uint64_t bits; memcpy(&bits, &v, 8);
        code = (bits & (1ull << 51)) ? 0x0002 : 0x0001;     /* QNAN / SNAN */
    } else if (cls == FP_INFINITE) code = neg ? 0x0004 : 0x0200;
    else if (cls == FP_ZERO) code = neg ? 0x0020 : 0x0040;
    else if (cls == FP_SUBNORMAL) code = neg ? 0x0010 : 0x0080;
    else code = neg ? 0x0008 : 0x0100;
    RET((uint32_t)code);
}
static void fdsign_(CPU *c) { RET(signbit(AD(0)) ? 1 : 0); }
static void hypot_(CPU *c) { RETD(hypot(AD(0), AD(1))); }

/* ================= multibyte (api-ms-win-crt-multibyte-l1-1-0) ================= */
/* Single-byte (UTF-8/ANSI) locale: byte-wise semantics. */
static void mbschr_(CPU *c)
{
    const unsigned char *s = AP(0);
    if (!s) RET(0);
    unsigned ch = AU(1) & 0xFF;
    for (;; s++) {
        if (*s == ch) RET((uint64_t)(uintptr_t)s);
        if (!*s) RET(0);
    }
}
static void mbsnbcpy_(CPU *c)
{
    unsigned char *dst = AP(0); const unsigned char *src = AP(1); size_t n = (size_t)A(2);
    if (dst && src) {
        size_t i = 0;
        while (i < n && src[i]) { dst[i] = src[i]; i++; }
        while (i < n) dst[i++] = 0;     /* pad with NULs, no terminator added */
    }
    RET(A(0));
}
static void mbspbrk_(CPU *c)
{
    const unsigned char *s = AP(0), *set = AP(1);
    if (!s || !set) RET(0);
    for (; *s; s++) if (strchr((const char *)set, *s)) RET((uint64_t)(uintptr_t)s);
    RET(0);
}

/* ================= filesystem (api-ms-win-crt-filesystem-l1-1-0) ================= */
static void wremove_(CPU *c)
{
    if (!A(0)) RET((uint32_t)-1);
    char *u = w16_to_utf8(AW(0), -1), p[1024];
    w64_host_path(u, p, sizeof p); free(u);
    int r = remove(p);
    if (!r) w64_save_cache_invalidate_for(p, NULL);
    RET((uint32_t)r);
}
static void wstat64_(CPU *c)
{
    if (!A(0)) RET((uint32_t)-1);
    char *u = w16_to_utf8(AW(0), -1), p[1024];
    w64_host_path(u, p, sizeof p); free(u);
    struct stat st;
    if (stat(p, &st) != 0) RET((uint32_t)-1);
    uint8_t *b = AP(1);
    if (b) {    /* MSVC struct _stat64 (56 bytes) */
        memset(b, 0, 56);
        uint32_t dev = 0, rdev = 0;
        uint16_t ino = 0, mode = S_ISDIR(st.st_mode) ? 0x41FF : S_ISLNK(st.st_mode) ? 0xA1FF : 0x81FF;
        int16_t nlink = 1, uid = 0, gid = 0;
        int64_t size = (int64_t)st.st_size, at = st.st_atime, mt = st.st_mtime, ct = st.st_ctime;
        memcpy(b + 0, &dev, 4);  memcpy(b + 4, &ino, 2);   memcpy(b + 6, &mode, 2);
        memcpy(b + 8, &nlink, 2); memcpy(b + 10, &uid, 2); memcpy(b + 12, &gid, 2);
        memcpy(b + 16, &rdev, 4); memcpy(b + 24, &size, 8);
        memcpy(b + 32, &at, 8);  memcpy(b + 40, &mt, 8);   memcpy(b + 48, &ct, 8);
    }
    RET(0);
}

/* ================= utility / time / locale ================= */
static void abs_(CPU *c) { int32_t v = AI(0); RET((uint32_t)(v == INT32_MIN ? INT32_MIN : v < 0 ? -v : v)); }
static void ftime64_(CPU *c)    /* struct __timeb64 { __time64_t time; unsigned short millitm; short timezone, dstflag; } */
{
    if (!A(0)) RETV();
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    time_t t = ts.tv_sec;
    struct tm tm; localtime_r(&t, &tm);
    uint8_t *b = AP(0);
    int64_t sec = (int64_t)t;
    uint16_t ms = (uint16_t)(ts.tv_nsec / 1000000);
    int16_t tz = (int16_t)(-(tm.tm_gmtoff / 60));   /* minutes west of UTC */
    int16_t dst = tm.tm_isdst > 0 ? 1 : 0;
    memcpy(b + 0, &sec, 8); memcpy(b + 8, &ms, 2);
    memcpy(b + 10, &tz, 2); memcpy(b + 12, &dst, 2);
    RETV();
}
static void ftime64_s_(CPU *c)    /* _ftime64_s: same fill, errno_t return */
{
    if (!A(0)) RET(22); /* EINVAL */
    uint64_t rsp = c->rsp;
    c->rsp = rsp - 16; wr64(c->rsp, 0);
    ftime64_(c);                  /* RETV pops the dummy return address */
    c->rsp = rsp;
    RET(0);
}
/* MSVC struct lconv layout (differs from glibc's): narrow fields, their
 * UTF-16 twins, then the char fields. Filled once from host localeconv(). */
typedef struct {
    char *decimal_point, *thousands_sep, *grouping;
    uint16_t *w_decimal_point, *w_thousands_sep, *w_grouping;
    char *int_curr_symbol, *currency_symbol, *mon_decimal_point, *mon_thousands_sep,
         *mon_grouping, *positive_sign, *negative_sign;
    uint16_t *w_int_curr_symbol, *w_currency_symbol, *w_mon_decimal_point, *w_mon_thousands_sep,
             *w_mon_grouping, *w_positive_sign, *w_negative_sign;
    char int_frac_digits, frac_digits, p_cs_precedes, p_sep_by_space,
         n_cs_precedes, n_sep_by_space, p_sign_posn, n_sign_posn;
} ms_lconv_t;
static ms_lconv_t g_lconv;
static int g_lconv_init;
static void localeconv_(CPU *c)
{
    if (!g_lconv_init) {
        g_lconv_init = 1;
        struct lconv *h = localeconv();
        g_lconv.decimal_point = h->decimal_point;
        g_lconv.thousands_sep = h->thousands_sep;
        g_lconv.grouping = h->grouping;
        g_lconv.int_curr_symbol = h->int_curr_symbol;
        g_lconv.currency_symbol = h->currency_symbol;
        g_lconv.mon_decimal_point = h->mon_decimal_point;
        g_lconv.mon_thousands_sep = h->mon_thousands_sep;
        g_lconv.mon_grouping = h->mon_grouping;
        g_lconv.positive_sign = h->positive_sign;
        g_lconv.negative_sign = h->negative_sign;
        g_lconv.w_decimal_point = utf8_to_w16_dup(h->decimal_point);
        g_lconv.w_thousands_sep = utf8_to_w16_dup(h->thousands_sep);
        g_lconv.w_grouping = utf8_to_w16_dup(h->grouping);
        g_lconv.w_int_curr_symbol = utf8_to_w16_dup(h->int_curr_symbol);
        g_lconv.w_currency_symbol = utf8_to_w16_dup(h->currency_symbol);
        g_lconv.w_mon_decimal_point = utf8_to_w16_dup(h->mon_decimal_point);
        g_lconv.w_mon_thousands_sep = utf8_to_w16_dup(h->mon_thousands_sep);
        g_lconv.w_mon_grouping = utf8_to_w16_dup(h->mon_grouping);
        g_lconv.w_positive_sign = utf8_to_w16_dup(h->positive_sign);
        g_lconv.w_negative_sign = utf8_to_w16_dup(h->negative_sign);
        g_lconv.int_frac_digits = h->int_frac_digits;
        g_lconv.frac_digits = h->frac_digits;
        g_lconv.p_cs_precedes = h->p_cs_precedes;
        g_lconv.p_sep_by_space = h->p_sep_by_space;
        g_lconv.n_cs_precedes = h->n_cs_precedes;
        g_lconv.n_sep_by_space = h->n_sep_by_space;
        g_lconv.p_sign_posn = h->p_sign_posn;
        g_lconv.n_sign_posn = h->n_sign_posn;
    }
    RET((uint64_t)(uintptr_t)&g_lconv);
}

/* ================= VCRUNTIME140 ================= */
/* __vcrt_InitializeCriticalSectionEx(cs, spin, flags): zeroing the 40-byte
 * CRITICAL_SECTION is enough - k32_sync.c's EnterCriticalSection lazily
 * allocates its host lock in the first qword on first use. */
static void vcrt_init_cs_ex_(CPU *c)
{
    if (!A(0)) RET(0);
    memset(AP(0), 0, 40);
    RET(1);
}

#define R(dll, fn, impl) { dll, fn, impl }
static const w64_export_t rottr_crt_exports[] = {
    R("api-ms-win-crt-string-l1-1-0.dll", "_strlwr", strlwr_),
    R("api-ms-win-crt-string-l1-1-0.dll", "strcat", strcat_),
    R("api-ms-win-crt-string-l1-1-0.dll", "wcstok_s", wcstok_s_),
    R("api-ms-win-crt-string-l1-1-0.dll", "strcpy", strcpy_),
    R("api-ms-win-crt-string-l1-1-0.dll", "isupper", isupper_),
    R("api-ms-win-crt-string-l1-1-0.dll", "strtok", strtok_),
    R("api-ms-win-crt-string-l1-1-0.dll", "strtok_s", strtok_s_),
    R("api-ms-win-crt-string-l1-1-0.dll", "_wcsdup", wcsdup_),
    R("api-ms-win-crt-string-l1-1-0.dll", "wcscat", wcscat_),
    R("api-ms-win-crt-string-l1-1-0.dll", "wcscmp", wcscmp_),
    R("api-ms-win-crt-string-l1-1-0.dll", "wcslen", wcslen_),
    R("api-ms-win-crt-string-l1-1-0.dll", "_wcsicoll", wcsicoll_),
    R("api-ms-win-crt-string-l1-1-0.dll", "wcscoll", wcscoll_),
    R("api-ms-win-crt-stdio-l1-1-0.dll", "__stdio_common_vswprintf_s", vswprintf_s_),
    R("api-ms-win-crt-stdio-l1-1-0.dll", "fsetpos", fsetpos_),
    R("api-ms-win-crt-stdio-l1-1-0.dll", "fgetpos", fgetpos_),
    R("api-ms-win-crt-stdio-l1-1-0.dll", "_wfsopen", wfsopen_),
    R("api-ms-win-crt-stdio-l1-1-0.dll", "_get_stream_buffer_pointers", get_stream_buffer_pointers_),
    R("api-ms-win-crt-stdio-l1-1-0.dll", "__stdio_common_vfscanf", vfscanf_),
    R("api-ms-win-crt-stdio-l1-1-0.dll", "_dup2", dup2_),
    R("api-ms-win-crt-stdio-l1-1-0.dll", "__p__fmode", p_fmode_),
    R("api-ms-win-crt-stdio-l1-1-0.dll", "__stdio_common_vfprintf_s", vfprintf_s_),
    R("api-ms-win-crt-stdio-l1-1-0.dll", "__stdio_common_vsprintf_p", vsprintf_p_),
    R("api-ms-win-crt-convert-l1-1-0.dll", "atol", atol_),
    R("api-ms-win-crt-convert-l1-1-0.dll", "_atoi64", atoi64_),
    R("api-ms-win-crt-convert-l1-1-0.dll", "_i64toa", i64toa_),
    R("api-ms-win-crt-convert-l1-1-0.dll", "_strtoui64", strtoui64_),
    R("api-ms-win-crt-convert-l1-1-0.dll", "mbstowcs", mbstowcs_),
    R("api-ms-win-crt-convert-l1-1-0.dll", "_itoa_s", itoa_s_),
    R("api-ms-win-crt-convert-l1-1-0.dll", "strtoull", strtoull_),
    R("api-ms-win-crt-convert-l1-1-0.dll", "mbstowcs_s", mbstowcs_s_),
    R("api-ms-win-crt-convert-l1-1-0.dll", "_itoa", itoa_),
    R("api-ms-win-crt-convert-l1-1-0.dll", "strtold", strtold_),
    R("api-ms-win-crt-runtime-l1-1-0.dll", "__sys_nerr", sys_nerr_),
    R("api-ms-win-crt-runtime-l1-1-0.dll", "set_terminate", set_terminate_),
    R("api-ms-win-crt-runtime-l1-1-0.dll", "_beginthread", beginthread_),
    R("api-ms-win-crt-runtime-l1-1-0.dll", "_endthread", endthread_),
    R("api-ms-win-crt-runtime-l1-1-0.dll", "_endthreadex", endthreadex_),
    R("api-ms-win-crt-runtime-l1-1-0.dll", "_beginthreadex", beginthreadex_),
    R("api-ms-win-crt-runtime-l1-1-0.dll", "_control87", control87_),
    R("api-ms-win-crt-math-l1-1-0.dll", "_fdtest", fdtest_),
    R("api-ms-win-crt-math-l1-1-0.dll", "_fdsign", fdsign_),
    R("api-ms-win-crt-math-l1-1-0.dll", "_hypot", hypot_),
    R("api-ms-win-crt-multibyte-l1-1-0.dll", "_mbschr", mbschr_),
    R("api-ms-win-crt-multibyte-l1-1-0.dll", "_mbsnbcpy", mbsnbcpy_),
    R("api-ms-win-crt-multibyte-l1-1-0.dll", "_mbspbrk", mbspbrk_),
    R("api-ms-win-crt-filesystem-l1-1-0.dll", "_wremove", wremove_),
    R("api-ms-win-crt-filesystem-l1-1-0.dll", "_fullpath", fullpath_),
    R("api-ms-win-crt-filesystem-l1-1-0.dll", "_wstat64", wstat64_),
    R("api-ms-win-crt-utility-l1-1-0.dll", "abs", abs_),
    R("api-ms-win-crt-time-l1-1-0.dll", "_ftime64", ftime64_),
    R("api-ms-win-crt-time-l1-1-0.dll", "_ftime64_s", ftime64_s_),
    R("api-ms-win-crt-time-l1-1-0.dll", "clock", clock_),
    R("api-ms-win-crt-locale-l1-1-0.dll", "localeconv", localeconv_),
    R("VCRUNTIME140.dll", "__vcrt_InitializeCriticalSectionEx", vcrt_init_cs_ex_),
    { 0 }
};
__attribute__((constructor(103))) static void rottr_crt_init(void) { w64_register(rottr_crt_exports); }
