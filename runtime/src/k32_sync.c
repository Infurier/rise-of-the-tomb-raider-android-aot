/*
 * k32_sync.c - kernel32: heaps, virtual memory, critical sections, SRW locks,
 * condition variables, init-once, events/mutexes/semaphores, waits, threads,
 * TLS/FLS, SLists, thread pool work, time.
 */
#define _GNU_SOURCE
#include "w64.h"
#include "sem_logic.h"
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <setjmp.h>
#include <stdatomic.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <time.h>
#include <unistd.h>

#define TRUE_ 1
#define WAIT_OBJECT_0   0u
#define WAIT_TIMEOUT    0x102u
#define WAIT_FAILED     0xFFFFFFFFu
#define INFINITE_       0xFFFFFFFFu
#define ERROR_INVALID_HANDLE 6
#define ERROR_NOT_ENOUGH_MEMORY 8
#define ERROR_ALREADY_EXISTS 183

uint64_t w64_thread_id(void);

/* ------------------------------------------------------------------ heap */
/* 16-byte header holding the size, so HeapSize/HeapReAlloc are exact and the
 * returned block stays 16-aligned like the Win64 heap. */
#define HHDR 16
/* Tail slack: guest code reads a few bytes past its buffers (bit readers fetching whole words).
 * Harmless on the Windows heap; Android's allocator puts guard pages behind large blocks. */
#define HTAIL(n) ((n) >= 1024 ? 64 : 0)
/* ---- big blocks in a memfd arena (W64_LOWMEM; default on Android) ----
 * Samsung kills a foreground app above ~4 GB of *anonymous* memory; shared memory pages are
 * accounted separately, are still swappable, and never touch the flash like a file would.
 * Page runs of 64 KB granules, first fit, coalescing free list; freed runs are punched out so
 * the pages go back to the system at once. */
#include <sys/syscall.h>
#include <sys/prctl.h>
#include <signal.h>
#include <linux/falloc.h>
#include <linux/futex.h>
#include <fcntl.h>
#define BIG_MIN   (64u << 10)
#define GRAN      (64u << 10)
#define ARENA     (48ull << 30)
static uint8_t *g_arena;
static size_t g_arena_off;
static int g_arena_fd = -1, g_arena_state;      /* 0 = untried, 1 = on, -1 = off */
static int g_va_memfd_state;                    /* 0 = untried, 1 = on, -1 = off */
static struct run { uint64_t start, len; } *g_free;
static int g_nfree, g_capfree;
static pthread_mutex_t g_arena_mu = PTHREAD_MUTEX_INITIALIZER;
static uint64_t g_arena_live;

static int arena_on(void)
{
    if (g_arena_state) return g_arena_state > 0;
    pthread_mutex_lock(&g_arena_mu);
    if (!g_arena_state) {
        const char *e = getenv("W64_LOWMEM");
#ifdef __ANDROID__
        int want = !e || atoi(e) != 0;
#else
        int want = e && atoi(e) != 0;
#endif
        g_arena_state = -1;
        if (want) {
            int fd = (int)syscall(__NR_memfd_create, "w64heap", 0u);
            if (fd >= 0 && ftruncate(fd, (off_t)(ARENA + GRAN)) == 0) {
                uint8_t *q = mmap(NULL, ARENA + GRAN, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_NORESERVE, fd, 0);
                if (q != MAP_FAILED) {
                    /* Align base to 64 KB (GRAN) so VirtualAlloc regions in the arena keep Win64 granularity. */
                    uint8_t *a = (uint8_t *)(((uintptr_t)q + GRAN - 1) & ~(uintptr_t)(GRAN - 1));
                    size_t off = (size_t)(a - q);
                    if (off) munmap(q, off);
                    if (GRAN - off) munmap(a + ARENA, GRAN - off);
                    g_arena = a; g_arena_off = off; g_arena_fd = fd; g_arena_state = 1;
                    g_capfree = 1024; g_free = malloc(sizeof *g_free * (size_t)g_capfree);
                    g_free[0].start = 0; g_free[0].len = ARENA / GRAN; g_nfree = 1;
                    w64_log("[lowmem] big allocations (>= %u KB) in a %llu GB memfd arena", BIG_MIN >> 10, (unsigned long long)(ARENA >> 30));
                }
            }
            if (g_arena_state < 0) w64_log("[lowmem] memfd arena unavailable (%s)", strerror(errno));
        }
    }
    pthread_mutex_unlock(&g_arena_mu);
    return g_arena_state > 0;
}
static int va_memfd_on(void)
{
    if (g_va_memfd_state) return g_va_memfd_state > 0;
    const char *e = getenv("W64_LOWMEM_VA");
    uint64_t ram = (uint64_t)sysconf(_SC_PHYS_PAGES) * (uint64_t)sysconf(_SC_PAGESIZE);
#ifdef __ANDROID__
    int want = e ? (atoi(e) != 0) : (ram > 0 && ram <= (9ull << 30));
#else
    int want = e && atoi(e) != 0;
#endif
    if (want && arena_on()) {
        g_va_memfd_state = 1;
        w64_log("[lowmem] VirtualAlloc (>= %u KB) backed by memfd arena (RAM %llu MB)", GRAN >> 10, (unsigned long long)(ram >> 20));
    } else {
        g_va_memfd_state = -1;
    }
    return g_va_memfd_state > 0;
}
static int in_arena(const void *p) { return g_arena && (const uint8_t *)p >= g_arena && (const uint8_t *)p < g_arena + ARENA; }
static void *arena_alloc(size_t bytes)
{
    uint64_t need = (bytes + GRAN - 1) / GRAN;
    pthread_mutex_lock(&g_arena_mu);
    for (int i = 0; i < g_nfree; i++)
        if (g_free[i].len >= need) {
            uint64_t st = g_free[i].start;
            g_free[i].start += need; g_free[i].len -= need;
            if (!g_free[i].len) { memmove(&g_free[i], &g_free[i + 1], sizeof *g_free * (size_t)(g_nfree - i - 1)); g_nfree--; }
            g_arena_live += need * GRAN;
            pthread_mutex_unlock(&g_arena_mu);
            return g_arena + st * GRAN;
        }
    pthread_mutex_unlock(&g_arena_mu);
    return NULL;
}
static void arena_free(void *p, size_t bytes)
{
    uint64_t st = (uint64_t)((uint8_t *)p - g_arena) / GRAN, len = (bytes + GRAN - 1) / GRAN;
    fallocate(g_arena_fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, (off_t)(g_arena_off + st * GRAN), (off_t)(len * GRAN));
    pthread_mutex_lock(&g_arena_mu);
    g_arena_live -= len * GRAN;
    int i = 0;
    while (i < g_nfree && g_free[i].start < st) i++;
    if (g_nfree + 1 > g_capfree) { g_capfree *= 2; g_free = realloc(g_free, sizeof *g_free * (size_t)g_capfree); }
    memmove(&g_free[i + 1], &g_free[i], sizeof *g_free * (size_t)(g_nfree - i));
    g_free[i].start = st; g_free[i].len = len; g_nfree++;
    if (i + 1 < g_nfree && g_free[i].start + g_free[i].len == g_free[i + 1].start) {
        g_free[i].len += g_free[i + 1].len;
        memmove(&g_free[i + 1], &g_free[i + 2], sizeof *g_free * (size_t)(g_nfree - i - 2)); g_nfree--;
    }
    if (i > 0 && g_free[i - 1].start + g_free[i - 1].len == g_free[i].start) {
        g_free[i - 1].len += g_free[i].len;
        memmove(&g_free[i], &g_free[i + 1], sizeof *g_free * (size_t)(g_nfree - i - 1)); g_nfree--;
    }
    pthread_mutex_unlock(&g_arena_mu);
}
uint64_t w64_arena_live(void) { return g_arena_live; }

static void *heap_alloc(size_t n, int zero)
{
    if (n >= BIG_MIN && arena_on()) {
        uint8_t *a = arena_alloc(n + HHDR + HTAIL(n));       /* fresh/punched pages read as zero */
        if (a) { memcpy(a, &n, sizeof n); memset(a + 8, 0, 8); return a + HHDR; }
    }
    uint8_t *p = zero ? calloc(1, n + HHDR + HTAIL(n)) : malloc(n + HHDR + HTAIL(n));
    if (!p) return NULL;
    memcpy(p, &n, sizeof n);
    memset(p + 8, 0, 8);
    return p + HHDR;
}
static size_t heap_size(void *q) { size_t n; memcpy(&n, (uint8_t *)q - HHDR, sizeof n); return n; }
/* live accounting per guest caller (W64_ALLOCLOG): callers in the header's spare 8 bytes */
#define LIVE_N 8192
static struct { uint64_t ra; int64_t bytes, count; } g_live[LIVE_N];
static pthread_mutex_t g_live_mu = PTHREAD_MUTEX_INITIALIZER;
static int g_live_on = -1;
static void live_add(uint64_t ra, int64_t n)
{
    pthread_mutex_lock(&g_live_mu);
    uint32_t h = (uint32_t)((ra * 0x9E3779B97F4A7C15ull) >> 51) % LIVE_N;
    for (int k = 0; k < LIVE_N; k++, h = (h + 1) % LIVE_N)
        if (g_live[h].ra == ra || !g_live[h].ra) { g_live[h].ra = ra; g_live[h].bytes += n; g_live[h].count += n > 0 ? 1 : -1; break; }
    pthread_mutex_unlock(&g_live_mu);
}
void w64_live_dump(void)
{
    int64_t tot = 0;
    int idx[LIVE_N], m = 0;
    pthread_mutex_lock(&g_live_mu);
    for (int i = 0; i < LIVE_N; i++) if (g_live[i].ra) { idx[m++] = i; tot += g_live[i].bytes; }
    for (int i = 0; i < m; i++) for (int j = i + 1; j < m; j++) if (g_live[idx[j]].bytes > g_live[idx[i]].bytes) { int t = idx[i]; idx[i] = idx[j]; idx[j] = t; }
    extern uint64_t w64_vmem_live;
    w64_log("[live] heap total %lld MB in %d callers; VirtualAlloc live %llu MB; memfd arena %llu MB", (long long)(tot >> 20), m,
            (unsigned long long)(w64_vmem_live >> 20), (unsigned long long)(g_arena_live >> 20));
    for (int i = 0; i < m && i < 15; i++)
        w64_log("[live] %6lld MB %8lld blocks  caller %#llx", (long long)(g_live[idx[i]].bytes >> 20), (long long)g_live[idx[i]].count, (unsigned long long)g_live[idx[i]].ra);
    pthread_mutex_unlock(&g_live_mu);
}
static void heap_free(void *q)
{
    if (!q) return;
    if (g_live_on > 0) { uint64_t ra; memcpy(&ra, (uint8_t *)q - 8, 8); if (ra) live_add(ra, -(int64_t)heap_size(q)); }
    if (in_arena(q)) { size_t n = heap_size(q); arena_free((uint8_t *)q - HHDR, n + HHDR + HTAIL(n)); return; }
    free((uint8_t *)q - HHDR);
}
static void *heap_realloc(void *q, size_t n, int zero)
{
    if (!q) return heap_alloc(n, zero);
    size_t old = heap_size(q);
    if (in_arena(q) || (n >= BIG_MIN && arena_on())) {
        uint8_t *nq = heap_alloc(n, zero);
        if (!nq) return NULL;
        memcpy(nq - 8, (uint8_t *)q - 8, 8);                    /* keep the caller tag */
        memcpy(nq, q, old < n ? old : n);
        if (zero && n > old) memset(nq + old, 0, n - old);
        uint64_t ra = 0;
        memcpy((uint8_t *)q - 8, &ra, 8);                       /* moved: no live accounting on the old block */
        heap_free(q);
        return nq;
    }
    uint8_t *p = realloc((uint8_t *)q - HHDR, n + HHDR + HTAIL(n));
    if (!p) return NULL;
    memcpy(p, &n, sizeof n);
    if (zero && n > old) memset(p + HHDR + old, 0, n - old);
    return p + HHDR;
}
void *w64_heap_alloc(size_t n) { return heap_alloc(n, 0); }
void  w64_heap_free(void *p) { heap_free(p); }

#define PROCESS_HEAP 0x0000000000150000ull
static void GetProcessHeap_(CPU *c) { RET(PROCESS_HEAP); }
static void HeapCreate_(CPU *c) { RET(w64_handle_new(H_HEAP, NULL)); }
static void HeapDestroy_(CPU *c) { w64_handle_close(A(0)); RET(1); }
static size_t g_alloclog = (size_t)-1;
static uint64_t g_big_total;
static void alloclog(CPU *c, const char *fn, size_t n)
{
    if (g_alloclog == (size_t)-1) g_alloclog = getenv("W64_ALLOCLOG") ? (size_t)atoll(getenv("W64_ALLOCLOG")) : 0;
    if (!g_alloclog || n < g_alloclog) return;
    g_big_total += n;
    /* guest return address chain: [rsp] is the caller of HeapAlloc (usually malloc), walk a little */
    uint64_t ra[4] = { 0 };
    int k = 0;
    uint64_t top = w64_teb ? rd64((uint64_t)(uintptr_t)w64_teb + TEB_STACK_BASE) : 0;
    for (uint64_t p = c->rsp; k < 4 && p < c->rsp + 0x2000 && p + 8 <= top; p += 8) {
        uint64_t v = rd64(p);
        w64_module_t *m = w64_module_by_va(v);
        if (m && v > m->base + 0x1000) ra[k++] = v;
    }
    w64_log("[alloc] %s %zu MB (total big %llu MB) from %llx %llx %llx %llx", fn, n >> 20, (unsigned long long)(g_big_total >> 20),
            (unsigned long long)ra[0], (unsigned long long)ra[1], (unsigned long long)ra[2], (unsigned long long)ra[3]);
}
/* the guest code that asked: first image return address above the CRT allocator frames */
static uint64_t stack_top(void) { return w64_teb ? rd64((uint64_t)(uintptr_t)w64_teb + TEB_STACK_BASE) : 0; }
static uint64_t guest_caller(CPU *c)
{
    int k = 0;
    uint64_t top = stack_top();
    for (uint64_t p = c->rsp; p < c->rsp + 0x300 && p + 8 <= top; p += 8) {
        uint64_t v = rd64(p);
        w64_module_t *m = w64_module_by_va(v);
        if (m && v > m->base + 0x1000) return v;
        if (++k > 96) break;
    }
    return rd64(c->rsp);
}
static void HeapAlloc_(CPU *c)
{
    alloclog(c, "HeapAlloc", (size_t)A(2));
    if (g_live_on < 0) g_live_on = getenv("W64_ALLOCLOG") != NULL;
    void *p = heap_alloc((size_t)A(2), (AU(1) & 8) != 0);
    if (p && g_live_on > 0) { uint64_t ra = guest_caller(c); memcpy((uint8_t *)p - 8, &ra, 8); live_add(ra, (int64_t)A(2)); }
    if (!p) w64_set_last_error(ERROR_NOT_ENOUGH_MEMORY);
    RET((uintptr_t)p);
}
static void HeapFree_(CPU *c) { heap_free(AP(2)); RET(1); }
static void HeapReAlloc_(CPU *c)
{
    uint32_t fl = AU(1);
    void *q = AP(2);
    size_t n = (size_t)A(3);
    if ((fl & 0x10) && q && n > heap_size(q)) RET(0);     /* HEAP_REALLOC_IN_PLACE_ONLY */
    if (g_live_on > 0 && q) { uint64_t ra; memcpy(&ra, (uint8_t *)q - 8, 8); if (ra) live_add(ra, (int64_t)n - (int64_t)heap_size(q)); }
    RET((uintptr_t)heap_realloc(q, n, (fl & 8) != 0));
}
static void HeapSize_(CPU *c) { void *q = AP(2); RET(q ? heap_size(q) : (uint64_t)-1); }
static void HeapValidate_(CPU *c) { RET(1); }
static void HeapCompact_(CPU *c) { RET(1 << 20); }

static void GlobalAlloc_(CPU *c) { RET((uintptr_t)heap_alloc((size_t)A(1), (AU(0) & 0x40) != 0)); }
static void GlobalFree_(CPU *c) { heap_free(AP(0)); RET(0); }
static void GlobalLock_(CPU *c) { RET(A(0)); }
static void GlobalUnlock_(CPU *c) { RET(1); }
static void GlobalSize_(CPU *c) { RET(A(0) ? heap_size(AP(0)) : 0); }
static void LocalFree_(CPU *c) { heap_free(AP(0)); RET(0); }
void *w64_local_alloc(size_t n) { return heap_alloc(n, 1); }

/* ------------------------------------------------------------------ virtual memory */
typedef struct vreg { uint64_t base, size; struct vreg *next; } vreg_t;
uint64_t w64_vmem_live;
static vreg_t *g_vregs;
static pthread_mutex_t g_vmu = PTHREAD_MUTEX_INITIALIZER;

static void VirtualAlloc_(CPU *c)
{
    uint64_t addr = A(0), size = (A(1) + 0xFFF) & ~0xFFFull;
    uint32_t type = AU(2);
    if (addr) {
        /* commit inside an existing reservation: already readable/writable */
        pthread_mutex_lock(&g_vmu);
        for (vreg_t *r = g_vregs; r; r = r->next)
            if (addr >= r->base && addr < r->base + r->size) { pthread_mutex_unlock(&g_vmu); RET(addr & ~0xFFFull); }
        pthread_mutex_unlock(&g_vmu);
    }
    if (!(type & 0x3000)) RET(0);
    alloclog(c, "VirtualAlloc", (size_t)size);
    void *p;
    if (addr) {
        p = mmap((void *)(uintptr_t)addr, size, PROT_READ | PROT_WRITE,
                 MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0);
    } else if (size >= GRAN && va_memfd_on()) {
        p = arena_alloc((size_t)size);
        if (!p) p = MAP_FAILED;
    } else {
        /* Windows hands out regions on the 64 KB allocation granularity; Unity's allocators find
         * their block headers by masking pointers, so a 4 KB-aligned mmap makes regions overlap. */
        const uint64_t G = 0x10000;
        uint8_t *q = mmap(NULL, size + G, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
        p = q;
        if (q != MAP_FAILED) {
            uint8_t *a = (uint8_t *)(((uintptr_t)q + G - 1) & ~(uintptr_t)(G - 1));
            if (a > q) munmap(q, (size_t)(a - q));
            if (a + size < q + size + G) munmap(a + size, (size_t)(q + size + G - (a + size)));
            p = a;
        }
    }
    if (p == MAP_FAILED) { w64_set_last_error(ERROR_NOT_ENOUGH_MEMORY); RET(0); }
    if (g_alloclog && g_alloclog != (size_t)-1 && size >= g_alloclog)
        w64_log("[alloc]   -> %p..%p type %#x", p, (void *)((uint8_t *)p + size), type);
    vreg_t *r = malloc(sizeof *r);
    r->base = (uint64_t)(uintptr_t)p; r->size = size;
    w64_vmem_live += size;
    pthread_mutex_lock(&g_vmu);
    r->next = g_vregs; g_vregs = r;
    pthread_mutex_unlock(&g_vmu);
    RET((uintptr_t)p);
}

static void VirtualFree_(CPU *c)
{
    uint64_t addr = A(0);
    uint32_t type = AU(2);
    if (!(type & 0x8000)) {                 /* MEM_DECOMMIT: zero the pages */
        uint64_t a0 = addr & ~0xFFFull;
        uint64_t sz = (A(1) + (addr - a0) + 0xFFF) & ~0xFFFull;
        if (sz) {
            if (in_arena((void *)(uintptr_t)a0)) {
                uint64_t off = g_arena_off + (a0 - (uint64_t)(uintptr_t)g_arena);
                fallocate(g_arena_fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, (off_t)off, (off_t)sz);
            } else {
                madvise((void *)(uintptr_t)a0, sz, MADV_DONTNEED);
            }
        }
        RET(1);
    }
    pthread_mutex_lock(&g_vmu);
    for (vreg_t **pp = &g_vregs; *pp; pp = &(*pp)->next)
        if ((*pp)->base == addr) {
            vreg_t *r = *pp; *pp = r->next;
            pthread_mutex_unlock(&g_vmu);
            if (in_arena((void *)(uintptr_t)r->base)) arena_free((void *)(uintptr_t)r->base, r->size);
            else munmap((void *)(uintptr_t)r->base, r->size);
            w64_vmem_live -= r->size;
            free(r);
            RET(1);
        }
    pthread_mutex_unlock(&g_vmu);
    RET(0);
}

/* All guest memory stays readable and writable (lifted code never executes guest pages), so a
 * protection change only has to report the previous protection. */
static void VirtualProtect_(CPU *c) { if (A(3)) wr32(A(3), 0x04 /* PAGE_READWRITE */); RET(1); }
/* VirtualQuery: fast path checks loaded modules and VirtualAlloc regions; fallback parses
 * /proc/self/maps (stack-bottom searches by Boehm GC need gaps to show up as MEM_FREE). */
static const char *parse_hex(const char *p, uint64_t *out)
{
    uint64_t v = 0;
    int any = 0;
    for (; *p; p++) {
        unsigned d;
        if (*p >= '0' && *p <= '9') d = (unsigned)(*p - '0');
        else if (*p >= 'a' && *p <= 'f') d = (unsigned)(*p - 'a' + 10);
        else if (*p >= 'A' && *p <= 'F') d = (unsigned)(*p - 'A' + 10);
        else break;
        v = (v << 4) | d;
        any = 1;
    }
    if (!any) return NULL;
    *out = v;
    return p;
}
static int maps_find(uint64_t a, uint64_t *lo, uint64_t *hi, int *rw)
{
    FILE *f = fopen("/proc/self/maps", "r");
    if (!f) return -1;
    char line[512];
    uint64_t prev_hi = 0, l, h;
    int r = 0;
    while (fgets(line, sizeof line, f)) {
        const char *p = parse_hex(line, &l);
        if (!p || *p != '-') continue;
        p = parse_hex(p + 1, &h);
        if (!p || *p != ' ') continue;
        p++;
        if (a < l) { *lo = prev_hi; *hi = l; r = 0; goto done; }     /* in the gap before this mapping */
        if (a < h) { *lo = l; *hi = h; *rw = (p[0] == 'r') | ((p[1] == 'w') << 1); r = 1; goto done; }
        prev_hi = h;
    }
    *lo = prev_hi; *hi = 0x800000000000ull; r = 0;
done:
    fclose(f);
    return r;
}
static void VirtualQuery_(CPU *c)                       /* MEMORY_BASIC_INFORMATION (48 bytes) */
{
    uint64_t a = A(0) & ~0xFFFull;
    uint8_t *mbi = AP(1);
    if (AU(2) < 48) RET(0);
    memset(mbi, 0, 48);
    uint64_t lo = 0, hi = 0, size, base;
    uint32_t state, prot, type;
    w64_module_t *m = w64_module_by_va(a);
    if (m) {
        state = 0x1000; prot = 0x04; type = 0x1000000;
        base = m->base; size = (m->base + m->size) - a;
    } else {
        int hit = 0;
        pthread_mutex_lock(&g_vmu);
        for (vreg_t *r = g_vregs; r; r = r->next)
            if (a >= r->base && a < r->base + r->size) { lo = r->base; hi = r->base + r->size; hit = 1; break; }
        pthread_mutex_unlock(&g_vmu);
        if (hit) {
            state = 0x1000; prot = 0x04; type = 0x20000;
            base = lo; size = hi - a;
        } else {
            int rw = 3, found = maps_find(a, &lo, &hi, &rw);
            if (found == 1) {
                state = 0x1000;                                   /* MEM_COMMIT */
                prot = (rw & 2) ? 0x04 : (rw & 1) ? 0x02 : 0x01;  /* READWRITE / READONLY / NOACCESS */
                type = 0x20000;                                   /* MEM_PRIVATE */
                base = lo;
                size = hi - a;
            } else {
                state = 0x10000; prot = 0x01; type = 0;           /* MEM_FREE */
                base = 0;
                size = hi > a ? hi - a : 0x1000;
            }
        }
    }
    memcpy(mbi, &a, 8); memcpy(mbi + 8, &base, 8); memcpy(mbi + 16, &prot, 4);
    memcpy(mbi + 24, &size, 8); memcpy(mbi + 32, &state, 4); memcpy(mbi + 36, &prot, 4); memcpy(mbi + 40, &type, 4);
    RET(48);
}

/* ------------------------------------------------------------------ critical sections */
/* Lock-free 3-state atomic + Linux futex recursive CRITICAL_SECTION (Ulrich Drepper protocol:
 * 0 = unlocked, 1 = locked uncontended, 2 = locked with waiters). Uncontended Enter/Leave costs
 * 1 atomic op with zero pthread_mutex_lock overhead, plus a short 64-yield spin on contention.
 * CRITICAL_SECTION (40 bytes): DebugInfo slot holds cs_lock_t*, RecursionCount (+0xC) and
 * OwningThread (+0x10) mirrored for guest code that peeks. */
typedef struct {
    _Atomic uint32_t state;
    _Atomic uint64_t owner;
    uint32_t rec;
} cs_lock_t;
static pthread_mutex_t g_cs_init_mu = PTHREAD_MUTEX_INITIALIZER;
static cs_lock_t *cs_lock_of(uint64_t cs)
{
    cs_lock_t *m = (cs_lock_t *)(uintptr_t)__atomic_load_n((uint64_t *)(uintptr_t)cs, __ATOMIC_ACQUIRE);
    if (__builtin_expect(m != NULL && (uint64_t)(uintptr_t)m != ~0ull, 1)) return m;
    pthread_mutex_lock(&g_cs_init_mu);
    m = (cs_lock_t *)(uintptr_t)rd64(cs);
    if (!m || (uint64_t)(uintptr_t)m == ~0ull) {
        m = calloc(1, sizeof *m);
        __atomic_store_n((uint64_t *)(uintptr_t)cs, (uint64_t)(uintptr_t)m, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&g_cs_init_mu);
    return m;
}
static inline void cs_enter(cs_lock_t *m, uint64_t me)
{
    if (__builtin_expect(atomic_load_explicit(&m->owner, memory_order_relaxed) == me, 0)) {
        m->rec++;
        return;
    }
    uint32_t zero = 0;
    if (__builtin_expect(atomic_compare_exchange_strong_explicit(
            &m->state, &zero, 1, memory_order_acquire, memory_order_relaxed), 1)) {
        atomic_store_explicit(&m->owner, me, memory_order_relaxed);
        m->rec = 1;
        return;
    }
    for (int spin = 0; spin < 64; spin++) {
        if (atomic_load_explicit(&m->state, memory_order_relaxed) == 0) {
            zero = 0;
            if (atomic_compare_exchange_weak_explicit(
                    &m->state, &zero, 1, memory_order_acquire, memory_order_relaxed)) {
                atomic_store_explicit(&m->owner, me, memory_order_relaxed);
                m->rec = 1;
                return;
            }
        }
#if defined(__aarch64__)
        __asm__ __volatile__("yield" ::: "memory");
#endif
    }
    uint32_t prev = atomic_exchange_explicit(&m->state, 2, memory_order_acquire);
    while (prev != 0) {
        syscall(SYS_futex, (uint32_t *)&m->state, FUTEX_WAIT_PRIVATE, 2, NULL, NULL, 0);
        prev = atomic_exchange_explicit(&m->state, 2, memory_order_acquire);
    }
    atomic_store_explicit(&m->owner, me, memory_order_relaxed);
    m->rec = 1;
}
static inline int cs_tryenter(cs_lock_t *m, uint64_t me)
{
    if (atomic_load_explicit(&m->owner, memory_order_relaxed) == me) {
        m->rec++;
        return 1;
    }
    uint32_t zero = 0;
    if (atomic_compare_exchange_strong_explicit(
            &m->state, &zero, 1, memory_order_acquire, memory_order_relaxed)) {
        atomic_store_explicit(&m->owner, me, memory_order_relaxed);
        m->rec = 1;
        return 1;
    }
    return 0;
}
static inline void cs_leave(cs_lock_t *m)
{
    if (__builtin_expect(m->rec > 1, 0)) {
        m->rec--;
        return;
    }
    m->rec = 0;
    atomic_store_explicit(&m->owner, 0, memory_order_relaxed);
    if (__builtin_expect(atomic_exchange_explicit(&m->state, 0, memory_order_release) == 2, 0))
        syscall(SYS_futex, (uint32_t *)&m->state, FUTEX_WAKE_PRIVATE, 1, NULL, NULL, 0);
}
static void InitializeCriticalSection_(CPU *c) { memset(AP(0), 0, 40); cs_lock_of(A(0)); RETV(); }
static void InitializeCriticalSectionAndSpinCount_(CPU *c) { memset(AP(0), 0, 40); cs_lock_of(A(0)); RET(1); }
static void InitializeCriticalSectionEx_(CPU *c) { memset(AP(0), 0, 40); cs_lock_of(A(0)); RET(1); }
/* cpu-perf-v2: same bodies, exported so core.c's zero-copy fast HLE path
 * (SeCpu registers directly, no 768-byte CPU/XMM sync) shares one
 * implementation with the generic dispatch handlers below. */
void w64_cs_enter_guest(uint64_t cs)
{
    uint64_t me = w64_thread_id();
    cs_lock_t *m = cs_lock_of(cs);
    cs_enter(m, me);
    wr32(cs + 0xC, m->rec);
    wr64(cs + 0x10, me);
}
int w64_cs_tryenter_guest(uint64_t cs)
{
    uint64_t me = w64_thread_id();
    cs_lock_t *m = cs_lock_of(cs);
    if (!cs_tryenter(m, me)) return 0;
    wr32(cs + 0xC, m->rec);
    wr64(cs + 0x10, me);
    return 1;
}
void w64_cs_leave_guest(uint64_t cs)
{
    cs_lock_t *m = cs_lock_of(cs);
    uint32_t r = m->rec;
    wr32(cs + 0xC, r > 0 ? r - 1 : 0);
    if (r <= 1) wr64(cs + 0x10, 0);
    cs_leave(m);
}
static void EnterCriticalSection_(CPU *c) { w64_cs_enter_guest(A(0)); RETV(); }
static void TryEnterCriticalSection_(CPU *c) { RET(w64_cs_tryenter_guest(A(0))); }
static void LeaveCriticalSection_(CPU *c) { w64_cs_leave_guest(A(0)); RETV(); }
static void DeleteCriticalSection_(CPU *c)
{
    cs_lock_t *m = (cs_lock_t *)(uintptr_t)rd64(A(0));
    if (m && (uint64_t)(uintptr_t)m != ~0ull) free(m);
    wr64(A(0), 0);
    RETV();
}

/* ------------------------------------------------------------------ SRW locks + condition variables */
/* Lock-free atomic + Linux futex SRW lock: uncontended Acquire/Release costs 1 atomic CAS/store
 * with zero pthread_mutex overhead and zero spurious FUTEX_WAKE broadcasts.
 * state layout: 0 = unlocked, SRW_WRITER = exclusive lock, 1..0x3FFFFFFF = shared reader count. */
#define SRW_WRITER 0x80000000u
typedef struct {
    _Atomic uint32_t state;
    _Atomic uint32_t waiters;   /* threads entering/in FUTEX_WAIT(&state, ...) */
    _Atomic uint32_t wwait;     /* writers waiting to acquire (writer preference) */
} srw_t;
typedef struct { pthread_mutex_t m; pthread_cond_t cv; uint64_t seq; } cond_t;
static pthread_mutex_t g_lazy_mu = PTHREAD_MUTEX_INITIALIZER;

static srw_t *srw_of(uint64_t p)
{
    srw_t *s = (srw_t *)(uintptr_t)__atomic_load_n((uint64_t *)(uintptr_t)p, __ATOMIC_ACQUIRE);
    if (__builtin_expect(s != NULL, 1)) return s;
    pthread_mutex_lock(&g_lazy_mu);
    s = (srw_t *)(uintptr_t)rd64(p);
    if (!s) {
        s = calloc(1, sizeof *s);
        __atomic_store_n((uint64_t *)(uintptr_t)p, (uint64_t)(uintptr_t)s, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&g_lazy_mu);
    return s;
}
static cond_t *cond_of(uint64_t p)
{
    cond_t *s = (cond_t *)(uintptr_t)__atomic_load_n((uint64_t *)(uintptr_t)p, __ATOMIC_ACQUIRE);
    if (__builtin_expect(s != NULL, 1)) return s;
    pthread_mutex_lock(&g_lazy_mu);
    s = (cond_t *)(uintptr_t)rd64(p);
    if (!s) {
        s = calloc(1, sizeof *s);
        pthread_mutex_init(&s->m, NULL);
        pthread_cond_init(&s->cv, NULL);
        __atomic_store_n((uint64_t *)(uintptr_t)p, (uint64_t)(uintptr_t)s, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&g_lazy_mu);
    return s;
}
static void srw_lock_x(srw_t *s)
{
    uint32_t z = 0;
    if (__builtin_expect(atomic_compare_exchange_strong_explicit(
            &s->state, &z, SRW_WRITER, memory_order_acquire, memory_order_relaxed), 1))
        return;
    atomic_fetch_add_explicit(&s->wwait, 1, memory_order_relaxed);
    for (int spin = 0; spin < 64; spin++) {
        z = 0;
        if (atomic_load_explicit(&s->state, memory_order_relaxed) == 0 &&
            atomic_compare_exchange_weak_explicit(
                &s->state, &z, SRW_WRITER, memory_order_acquire, memory_order_relaxed)) {
            atomic_fetch_sub_explicit(&s->wwait, 1, memory_order_relaxed);
            return;
        }
#if defined(__aarch64__)
        __asm__ __volatile__("yield" ::: "memory");
#endif
    }
    atomic_fetch_add_explicit(&s->waiters, 1, memory_order_seq_cst);
    for (;;) {
        uint32_t cur = atomic_load_explicit(&s->state, memory_order_acquire);
        if (cur == 0) {
            if (atomic_compare_exchange_weak_explicit(
                    &s->state, &cur, SRW_WRITER, memory_order_acquire, memory_order_relaxed)) {
                atomic_fetch_sub_explicit(&s->waiters, 1, memory_order_relaxed);
                atomic_fetch_sub_explicit(&s->wwait, 1, memory_order_relaxed);
                return;
            }
            continue;
        }
        { struct timespec ts = { 1, 0 }; syscall(SYS_futex, (uint32_t *)&s->state, FUTEX_WAIT_PRIVATE, cur, &ts, NULL, 0); } /* 1s recheck: never sleep through a lost wake */
    }
}
static void srw_lock_s(srw_t *s)
{
    uint32_t cur = atomic_load_explicit(&s->state, memory_order_relaxed);
    if (__builtin_expect((cur & SRW_WRITER) == 0 &&
                         atomic_load_explicit(&s->wwait, memory_order_relaxed) == 0, 1)) {
        if (__builtin_expect(atomic_compare_exchange_weak_explicit(
                &s->state, &cur, cur + 1, memory_order_acquire, memory_order_relaxed), 1))
            return;
    }
    for (int spin = 0; spin < 64; spin++) {
        cur = atomic_load_explicit(&s->state, memory_order_relaxed);
        if ((cur & SRW_WRITER) == 0 && atomic_load_explicit(&s->wwait, memory_order_relaxed) == 0) {
            if (atomic_compare_exchange_weak_explicit(
                    &s->state, &cur, cur + 1, memory_order_acquire, memory_order_relaxed))
                return;
            continue;
        }
#if defined(__aarch64__)
        __asm__ __volatile__("yield" ::: "memory");
#endif
    }
    atomic_fetch_add_explicit(&s->waiters, 1, memory_order_seq_cst);
    for (;;) {
        cur = atomic_load_explicit(&s->state, memory_order_acquire);
        if ((cur & SRW_WRITER) == 0) {
            if (atomic_load_explicit(&s->wwait, memory_order_relaxed) == 0) {
                if (atomic_compare_exchange_weak_explicit(
                        &s->state, &cur, cur + 1, memory_order_acquire, memory_order_relaxed)) {
                    atomic_fetch_sub_explicit(&s->waiters, 1, memory_order_relaxed);
                    return;
                }
                continue;
            }
            /* Writer waiting while state==0: yield instead of FUTEX_WAIT(&state, 0) to avoid ABA. */
            if (cur == 0) {
                sched_yield();
                continue;
            }
        }
        { struct timespec ts = { 1, 0 }; syscall(SYS_futex, (uint32_t *)&s->state, FUTEX_WAIT_PRIVATE, cur, &ts, NULL, 0); } /* 1s recheck: never sleep through a lost wake */
    }
}
static void srw_unlock_x(srw_t *s)
{
    atomic_store_explicit(&s->state, 0, memory_order_release);
    atomic_thread_fence(memory_order_seq_cst);
    if (__builtin_expect(atomic_load_explicit(&s->waiters, memory_order_relaxed) != 0, 0))
        syscall(SYS_futex, (uint32_t *)&s->state, FUTEX_WAKE_PRIVATE, INT32_MAX, NULL, NULL, 0);
}
static void srw_unlock_s(srw_t *s)
{
    uint32_t cur = atomic_load_explicit(&s->state, memory_order_relaxed);
    while ((cur & SRW_WRITER) == 0 && cur > 0) {
        if (atomic_compare_exchange_weak_explicit(
                &s->state, &cur, cur - 1, memory_order_release, memory_order_relaxed)) {
            if (cur == 1) {
                atomic_thread_fence(memory_order_seq_cst);
                if (__builtin_expect(atomic_load_explicit(&s->waiters, memory_order_relaxed) != 0, 0))
                    syscall(SYS_futex, (uint32_t *)&s->state, FUTEX_WAKE_PRIVATE, INT32_MAX, NULL, NULL, 0);
            }
            return;
        }
    }
}
static void AcquireSRWLockExclusive_(CPU *c) { srw_lock_x(srw_of(A(0))); RETV(); }
static void AcquireSRWLockShared_(CPU *c) { srw_lock_s(srw_of(A(0))); RETV(); }
/* cpu-perf-v3: same bodies, exported for core.c's zero-copy fast HLE
 * (TryAcquireSRWLockExclusive ~170-260k and its Release ~140-170k per
 * 10 s window in the CI #31 log; both non-blocking, one atomic op on the
 * uncontended path). Blocking Acquire* stays generic: not in the hot
 * list, and a fast blocking wait would sit outside the dispatch()
 * slot/park bookkeeping for no proven gain. */
void w64_srw_release_x_guest(uint64_t p) { srw_unlock_x(srw_of(p)); }
int w64_srw_try_x_guest(uint64_t p)
{
    srw_t *s = srw_of(p);
    uint32_t z = 0;
    return atomic_compare_exchange_strong_explicit(
        &s->state, &z, SRW_WRITER, memory_order_acquire, memory_order_relaxed);
}
static void ReleaseSRWLockExclusive_(CPU *c) { w64_srw_release_x_guest(A(0)); RETV(); }
static void ReleaseSRWLockShared_(CPU *c) { srw_unlock_s(srw_of(A(0))); RETV(); }
static void TryAcquireSRWLockExclusive_(CPU *c) { RET(w64_srw_try_x_guest(A(0))); }
static void TryAcquireSRWLockShared_(CPU *c)
{
    srw_t *s = srw_of(A(0));
    uint32_t cur = atomic_load_explicit(&s->state, memory_order_relaxed);
    int ok = 0;
    while ((cur & SRW_WRITER) == 0 && atomic_load_explicit(&s->wwait, memory_order_relaxed) == 0) {
        if (atomic_compare_exchange_weak_explicit(
                &s->state, &cur, cur + 1, memory_order_acquire, memory_order_relaxed)) {
            ok = 1;
            break;
        }
    }
    RET(ok);
}

/* Deadline-based timed wait: callers that loop on spurious wakeups compute
 * the deadline ONCE (monotonic ns, 0 = infinite) so each wakeup does not
 * restart the full timeout - the old per-call now+ms could stretch a wait
 * indefinitely under repeated wakeups. The condvars here use the default
 * CLOCK_REALTIME, so the remaining monotonic interval is converted to a
 * realtime abstime on every entry. */
static uint64_t wait_deadline(uint32_t ms)
{
    return ms == INFINITE_ ? 0 : w64_now_ns() + (uint64_t)ms * 1000000ull;
}
static int timed_wait_until(pthread_cond_t *cv, pthread_mutex_t *m, uint64_t deadline_ns)
{
    if (!deadline_ns) { /* INFINITE: wake at least 1x/s and let caller recheck real state */
        struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts); ts.tv_sec += 1;
        int r = pthread_cond_timedwait(cv, m, &ts); return r == ETIMEDOUT ? 0 : r; }
    uint64_t now = w64_now_ns();
    if (now >= deadline_ns) return ETIMEDOUT;
    uint64_t rem = deadline_ns - now;
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += (time_t)(rem / 1000000000ull);
    ts.tv_nsec += (long)(rem % 1000000000ull);
    if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
    return pthread_cond_timedwait(cv, m, &ts);
}

static void SleepConditionVariableSRW_(CPU *c)
{
    cond_t *cv = cond_of(A(0));
    srw_t *s = srw_of(A(1));
    uint32_t ms = AU(2), shared = AU(3) & 1;
    uint64_t deadline = wait_deadline(ms);
    pthread_mutex_lock(&cv->m);
    uint64_t seq = cv->seq;
    if (shared) srw_unlock_s(s); else srw_unlock_x(s);
    int to = 0;
    while (cv->seq == seq && !to) to = timed_wait_until(&cv->cv, &cv->m, deadline) == ETIMEDOUT;
    pthread_mutex_unlock(&cv->m);
    if (shared) srw_lock_s(s); else srw_lock_x(s);
    if (to) { w64_set_last_error(1460 /* ERROR_TIMEOUT */); RET(0); }
    RET(1);
}
static void WakeConditionVariable_(CPU *c)
{
    cond_t *cv = cond_of(A(0));
    pthread_mutex_lock(&cv->m); cv->seq++; pthread_cond_signal(&cv->cv); pthread_mutex_unlock(&cv->m);
    RETV();
}
static void WakeAllConditionVariable_(CPU *c)
{
    cond_t *cv = cond_of(A(0));
    pthread_mutex_lock(&cv->m); cv->seq++; pthread_cond_broadcast(&cv->cv); pthread_mutex_unlock(&cv->m);
    RETV();
}

/* CONDITION_VARIABLE with a CRITICAL_SECTION: the section may be held recursively - release it
 * completely while waiting and restore the count. */
static void SleepConditionVariableCS_(CPU *c)
{
    cond_t *cv = cond_of(A(0));
    uint64_t cs = A(1);
    uint32_t ms = AU(2);
    cs_lock_t *m = cs_lock_of(cs);
    uint64_t me = w64_thread_id();
    uint32_t rec = m->rec ? m->rec : 1;
    uint64_t deadline = wait_deadline(ms);
    pthread_mutex_lock(&cv->m);
    uint64_t seq = cv->seq;
    wr32(cs + 0xC, 0); wr64(cs + 0x10, 0);
    m->rec = 1;
    cs_leave(m);
    int to = 0;
    while (cv->seq == seq && !to) to = timed_wait_until(&cv->cv, &cv->m, deadline) == ETIMEDOUT;
    pthread_mutex_unlock(&cv->m);
    cs_enter(m, me);
    m->rec = rec;
    wr32(cs + 0xC, rec); wr64(cs + 0x10, me);
    if (to) { w64_set_last_error(1460 /* ERROR_TIMEOUT */); RET(0); }
    RET(1);
}
static void InitializeConditionVariable_(CPU *c) { wr64(A(0), 0); RETV(); }
static void InitializeSRWLock_(CPU *c) { wr64(A(0), 0); RETV(); }

/* INIT_ONCE: 0 = fresh, 1 = running, 2 = done (low bits; context pointers are not stored) */
static void InitOnceExecuteOnce_(CPU *c)                 /* (initonce, fn, param, *context) */
{
    uint64_t *p = (uint64_t *)AP(0);
    for (;;) {
        uint64_t v = __atomic_load_n(p, __ATOMIC_ACQUIRE);
        if (v == 2) { if (A(3)) wr64(A(3), 0); RET(1); }
        uint64_t z = 0;
        if (v == 0 && __atomic_compare_exchange_n(p, &z, 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            uint64_t fn = A(1), io = A(0), prm = A(2), ctx = A(3);
            uint32_t ok = (uint32_t)w64_call(c, fn, 3, io, prm, ctx);
            __atomic_store_n(p, ok ? 2 : 0, __ATOMIC_RELEASE);
            RET(ok);
        }
        usleep(50);
    }
}
static void InitOnceBeginInitialize_(CPU *c)
{
    uint64_t *p = (uint64_t *)AP(0);
    uint32_t fl = AU(1);
    uint64_t pend = A(2);
    for (;;) {
        uint64_t v = __atomic_load_n(p, __ATOMIC_ACQUIRE);
        if (v == 2) { if (pend) wr32(pend, 0); if (A(3)) wr64(A(3), 0); RET(1); }
        if (fl & 1) { w64_set_last_error(31); RET(0); }     /* INIT_ONCE_CHECK_ONLY, not done */
        uint64_t z = 0;
        if (v == 0 && __atomic_compare_exchange_n(p, &z, 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            if (pend) wr32(pend, 1);
            RET(1);
        }
        usleep(50);
    }
}
static void InitOnceComplete_(CPU *c)
{
    uint64_t *p = (uint64_t *)AP(0);
    __atomic_store_n(p, (AU(1) & 4) ? 0 : 2, __ATOMIC_RELEASE);   /* INIT_ONCE_INIT_FAILED */
    RET(1);
}

/* ------------------------------------------------------------------ waitable objects */
typedef struct wobj_s {
    int kind;                    /* H_EVENT, H_MUTEX, H_SEM, H_THREAD */
    int manual;                  /* event manual-reset flag */
    _Atomic int32_t signaled;    /* event state (lock-free atomic + futex) */
    _Atomic uint32_t ev_gen;     /* event: bumped on every state change; the futex sleep word */
    _Atomic uint32_t pulse_gen;  /* event: bumped only by PulseEvent (manual-reset release) */
    _Atomic int32_t count;       /* semaphore (lock-free atomic + futex) */
    int32_t max;                 /* semaphore max */
    uint64_t owner; int rec;     /* mutex */
    int exited; uint32_t code;   /* thread */
    pthread_t th;
    uint64_t tid;                /* thread: guest thread id */
    pid_t linux_tid;             /* thread: Linux kernel TID for setpriority */
    int want_nice, has_nice;     /* thread: requested nice value from SetThreadPriority */
    int start_hold;              /* thread: CREATE_SUSPENDED count not yet resumed */
    pthread_mutex_t mu;
    pthread_cond_t cv;
    _Atomic uint32_t waiters;       /* WaitForSingleObject / CREATE_SUSPENDED waiters on THIS object */
    _Atomic uint32_t multi_waiters; /* WaitForMultipleObjects waiters watching THIS object */
    /* Freeze diagnostics (2026-12-14 Mountain Peak hang): who made it, who last signaled it. */
    uint64_t diag_id, created_caller, created_tid;
    _Atomic uint64_t last_op_ns, last_op_caller, last_op_tid, signal_ops;
    _Atomic uint32_t last_op_kind;  /* 1=ReleaseSemaphore 2=SetEvent 3=ResetEvent 4=PulseEvent */
    _Atomic int32_t last_op_add;
    struct wobj_s *next;
} wobj_t;
/* Strict lock hierarchy: g_multi_mu (only held by WaitForMultipleObjects or multi-wake)
 * -> o->mu (in ascending pointer order if locking >1). Wakers ALWAYS release o->mu BEFORE
 * signaling o->cv or acquiring g_multi_mu (wobj_t is never freed), eliminating lock inversion
 * AND 90-thread thundering-herd futex storms on Bionic! */
static pthread_mutex_t g_multi_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_wcv = PTHREAD_COND_INITIALIZER;
static __thread uint64_t t_sync_caller;   /* guest return address of current sync API */
static __thread int t_holds_multi;
static wobj_t *g_wobjs; static pthread_mutex_t g_wobjs_mu = PTHREAD_MUTEX_INITIALIZER;
static _Atomic uint64_t g_wobj_seq;
static void multi_wake(void)
{
    /* Wait-all rollback signals objects while ALREADY holding g_multi_mu;
     * re-locking it there self-deadlocked that thread and every later
     * signal of a multi-watched object. */
    if (t_holds_multi) { pthread_cond_broadcast(&g_wcv); return; }
    pthread_mutex_lock(&g_multi_mu); pthread_cond_broadcast(&g_wcv); pthread_mutex_unlock(&g_multi_mu);
}
static void wobj_note_op(wobj_t *o, uint32_t kind, int32_t add)
{
    atomic_store_explicit(&o->last_op_ns, w64_now_ns(), memory_order_relaxed);
    atomic_store_explicit(&o->last_op_caller, t_sync_caller, memory_order_relaxed);
    atomic_store_explicit(&o->last_op_tid, w64_thread_id(), memory_order_relaxed);
    atomic_store_explicit(&o->last_op_kind, kind, memory_order_relaxed);
    atomic_store_explicit(&o->last_op_add, add, memory_order_relaxed);
    atomic_fetch_add_explicit(&o->signal_ops, 1, memory_order_relaxed);
}

static wobj_t *wobj_alloc(int kind)
{
    wobj_t *o = calloc(1, sizeof *o);
    o->kind = kind;
    pthread_mutex_init(&o->mu, NULL);
    pthread_cond_init(&o->cv, NULL);
    o->diag_id = atomic_fetch_add_explicit(&g_wobj_seq, 1, memory_order_relaxed) + 1;
    o->created_caller = t_sync_caller; o->created_tid = w64_thread_id();
    pthread_mutex_lock(&g_wobjs_mu); o->next = g_wobjs; g_wobjs = o; pthread_mutex_unlock(&g_wobjs_mu);
    return o;
}
static inline void wobj_wake_unlock(wobj_t *o, int32_t count, int all)
{
    uint32_t w = atomic_load_explicit(&o->waiters, memory_order_relaxed);
    uint32_t mw = atomic_load_explicit(&o->multi_waiters, memory_order_relaxed);
    pthread_mutex_unlock(&o->mu);
    if (w) {
        if (all || (count > 1 && (uint32_t)count >= w)) pthread_cond_broadcast(&o->cv);
        else if (count <= 1) pthread_cond_signal(&o->cv);
        else { for (int32_t i = 0; i < count; i++) pthread_cond_signal(&o->cv); }
    }
    if (__builtin_expect(mw != 0, 0)) {
        multi_wake();
    }
}

static inline int sem_post_fast(wobj_t *o, int32_t add, int32_t *prev_out)
{
    int32_t prev, next;
    do {
        prev = atomic_load_explicit(&o->count, memory_order_relaxed);
        if (!w64_sem_post_next(prev, o->max, add, &next)) return 0;
    } while (!atomic_compare_exchange_weak_explicit(&o->count, &prev, next,
                                                    memory_order_acq_rel, memory_order_relaxed));
    wobj_note_op(o, 1, add);
    if (prev_out) *prev_out = prev;
    atomic_thread_fence(memory_order_seq_cst);
    if (__builtin_expect(atomic_load_explicit(&o->waiters, memory_order_relaxed) != 0, 0))
        syscall(SYS_futex, (int32_t *)&o->count, FUTEX_WAKE_PRIVATE, add, NULL, NULL, 0);
    if (__builtin_expect(atomic_load_explicit(&o->multi_waiters, memory_order_relaxed) != 0, 0))
        multi_wake();
    return 1;
}

static inline int w64_low_power_mode(void)
{
    static int cached = -1;
    if (__builtin_expect(cached < 0, 0)) {
        const char *fe = getenv("W64_FPS_CAP");
        int fcap = (fe && *fe) ? atoi(fe) : 0;
        cached = (fcap > 0 && fcap <= 30) ? 1 : 0;
    }
    return cached;
}

static inline uint32_t sem_wait_fast(wobj_t *x, uint32_t ms)
{
    int lp = w64_low_power_mode();
    int max_spin = (atomic_load_explicit(&x->waiters, memory_order_relaxed) == 0)
                 ? (lp ? 64 : 512) : (lp ? 16 : 64);
    for (int spin = 0; ; spin++) {
        int32_t v = atomic_load_explicit(&x->count, memory_order_acquire);
        while (v > 0) {
            if (atomic_compare_exchange_weak_explicit(&x->count, &v, v - 1,
                                                      memory_order_acq_rel, memory_order_acquire))
                return WAIT_OBJECT_0;
        }
        if (ms == 0) return WAIT_TIMEOUT;
        if (spin < max_spin) {
#if defined(__aarch64__)
            __asm__ __volatile__("yield" ::: "memory");
#endif
            continue;
        }
        break;
    }
    uint64_t deadline = (ms == INFINITE_) ? 0 : (w64_now_ns() + (uint64_t)ms * 1000000ull);
    atomic_fetch_add_explicit(&x->waiters, 1, memory_order_seq_cst);
    for (;;) {
        int32_t v = atomic_load_explicit(&x->count, memory_order_acquire);
        while (v > 0) {
            if (atomic_compare_exchange_weak_explicit(&x->count, &v, v - 1,
                                                      memory_order_acq_rel, memory_order_acquire)) {
                atomic_fetch_sub_explicit(&x->waiters, 1, memory_order_relaxed);
                return WAIT_OBJECT_0;
            }
        }
        struct timespec ts = { 1, 0 }, *tsp = &ts; /* INFINITE still rechecks state 1x/s */
        if (ms != INFINITE_) {
            uint64_t now = w64_now_ns();
            if (now >= deadline) {
                atomic_fetch_sub_explicit(&x->waiters, 1, memory_order_relaxed);
                return WAIT_TIMEOUT;
            }
            uint64_t rem = deadline - now;
            ts.tv_sec = (time_t)(rem / 1000000000ull);
            ts.tv_nsec = (long)(rem % 1000000000ull);
            tsp = &ts;
        }
        syscall(SYS_futex, (int32_t *)&x->count, FUTEX_WAIT_PRIVATE, v, tsp, NULL, 0);
    }
}

static inline int event_try_take(wobj_t *o)
{
    if (o->manual) return atomic_load_explicit(&o->signaled, memory_order_acquire) != 0;
    if (atomic_load_explicit(&o->signaled, memory_order_acquire) == 0) return 0; /* no CAS on a clear event */
    int32_t one = 1;
    return atomic_compare_exchange_strong_explicit(&o->signaled, &one, 0,
                                                   memory_order_acq_rel, memory_order_acquire);
}
static inline void event_wake(wobj_t *o, int all)
{
    atomic_thread_fence(memory_order_seq_cst);
    if (__builtin_expect(atomic_load_explicit(&o->waiters, memory_order_relaxed) != 0, 0)) {
        /* Waiters sleep on ev_gen only (see event_wait_fast); nothing ever
         * futex-waits on the signaled word, so that second wake was dead. */
        syscall(SYS_futex, (uint32_t *)&o->ev_gen, FUTEX_WAKE_PRIVATE, all ? INT32_MAX : 1, NULL, NULL, 0);
    }
    if (__builtin_expect(atomic_load_explicit(&o->multi_waiters, memory_order_relaxed) != 0, 0)) {
        multi_wake();
    }
}
static inline void event_set_fast(wobj_t *o)
{
    wobj_note_op(o, 2, 1);
    /* Transition only: re-setting a signaled event used to bump the
     * generation and broadcast to every multi waiter (one log event had
     * 69,580 ops). A sleeping waiter saw signaled==0 after snapshotting
     * ev_gen, so the set that matters is always the 0->1 transition. */
    if (atomic_exchange_explicit(&o->signaled, 1, memory_order_acq_rel) == 1) return;
    atomic_fetch_add_explicit(&o->ev_gen, 1, memory_order_acq_rel);
    event_wake(o, o->manual);
}
static inline void event_reset_fast(wobj_t *o)
{
    wobj_note_op(o, 3, 0);
    atomic_store_explicit(&o->signaled, 0, memory_order_release);
    atomic_fetch_add_explicit(&o->ev_gen, 1, memory_order_acq_rel);
}
/* PulseEvent: manual-reset releases every thread waiting NOW and leaves the
 * event nonsignaled; auto-reset releases one waiter, or nobody (no latch)
 * when none is waiting. The manual case cannot be set+wake+reset - a waiter
 * that has not rechecked yet would see the reset and sleep on. Instead the
 * generation bump itself is the release: waiters captured pulse_gen on entry
 * (event_wait_fast, and the multi-object path in w64_wait_objs) and succeed
 * when it changes, while later waiters capture the new generation and wait
 * normally. Sleeping on ev_gen also closes the missed-wake window a pulse
 * of the signaled word alone would have. */
static inline void event_pulse_fast(wobj_t *o)
{
    wobj_note_op(o, 4, 1);
    if (o->manual) {
        atomic_store_explicit(&o->signaled, 0, memory_order_release);
        atomic_fetch_add_explicit(&o->pulse_gen, 1, memory_order_acq_rel);
        atomic_fetch_add_explicit(&o->ev_gen, 1, memory_order_acq_rel);
        event_wake(o, 1);
        return;
    }
    uint32_t w = atomic_load_explicit(&o->waiters, memory_order_relaxed);
    uint32_t mw = atomic_load_explicit(&o->multi_waiters, memory_order_relaxed);
    if (!w && !mw) return;               /* nobody waiting: pulse is lost, like Windows */
    atomic_store_explicit(&o->signaled, 1, memory_order_release);
    atomic_fetch_add_explicit(&o->ev_gen, 1, memory_order_acq_rel);
    event_wake(o, 0);                    /* one futex waiter; multi waiters race the same CAS take */
}
static inline uint32_t event_wait_fast(wobj_t *x, uint32_t ms)
{
    uint32_t pulse0 = atomic_load_explicit(&x->pulse_gen, memory_order_acquire);
    int lp = w64_low_power_mode();
    int max_spin = (atomic_load_explicit(&x->waiters, memory_order_relaxed) == 0)
                 ? (lp ? 32 : 256) : (lp ? 8 : 32);
    for (int spin = 0; ; spin++) {
        if (x->manual && atomic_load_explicit(&x->pulse_gen, memory_order_acquire) != pulse0)
            return WAIT_OBJECT_0;        /* pulsed while waiting */
        if (event_try_take(x)) return WAIT_OBJECT_0;
        if (ms == 0) return WAIT_TIMEOUT;
        if (spin < max_spin) {
#if defined(__aarch64__)
            __asm__ __volatile__("yield" ::: "memory");
#endif
            continue;
        }
        break;
    }
    uint64_t deadline = (ms == INFINITE_) ? 0 : (w64_now_ns() + (uint64_t)ms * 1000000ull);
    atomic_fetch_add_explicit(&x->waiters, 1, memory_order_seq_cst);
    for (;;) {
        /* Snapshot the generation BEFORE checking state: any set/reset/pulse
         * after this point changes ev_gen, so the futex below returns
         * EAGAIN instead of sleeping through the wakeup. */
        uint32_t gen = atomic_load_explicit(&x->ev_gen, memory_order_acquire);
        if (x->manual && atomic_load_explicit(&x->pulse_gen, memory_order_acquire) != pulse0) {
            atomic_fetch_sub_explicit(&x->waiters, 1, memory_order_relaxed);
            return WAIT_OBJECT_0;        /* pulsed while waiting */
        }
        if (event_try_take(x)) {
            atomic_fetch_sub_explicit(&x->waiters, 1, memory_order_relaxed);
            return WAIT_OBJECT_0;
        }
        struct timespec ts = { 1, 0 }, *tsp = &ts; /* INFINITE still rechecks state 1x/s */
        if (ms != INFINITE_) {
            uint64_t now = w64_now_ns();
            if (now >= deadline) {
                atomic_fetch_sub_explicit(&x->waiters, 1, memory_order_relaxed);
                return WAIT_TIMEOUT;
            }
            uint64_t rem = deadline - now;
            ts.tv_sec = (time_t)(rem / 1000000000ull);
            ts.tv_nsec = (long)(rem % 1000000000ull);
            tsp = &ts;
        }
        syscall(SYS_futex, (uint32_t *)&x->ev_gen, FUTEX_WAIT_PRIVATE, gen, tsp, NULL, 0);
    }
}

static wobj_t *wobj(uint64_t h)
{
    int t = w64_handle_type(h);
    if (t == H_EVENT || t == H_MUTEX || t == H_SEM || t == H_THREAD) return w64_handle_get(h, t);
    return NULL;
}

static void CreateEventW_(CPU *c)
{
    t_sync_caller = rd64(c->rsp);
    wobj_t *o = wobj_alloc(H_EVENT);
    o->manual = AI(1) != 0;
    atomic_store_explicit(&o->signaled, AI(2) != 0 ? 1 : 0, memory_order_relaxed);
    uint64_t h = w64_handle_new(H_EVENT, o);
    { static int ev_logged;
      if (ev_logged < 50) { ev_logged++;
        w64_log("[event] CreateEvent manual=%d init=%d -> h=%#llx from %#llx",
                AI(1), AI(2), (unsigned long long)h, (unsigned long long)rd64(c->rsp)); } }
    RET(h);
}
static void CreateEventExW_(CPU *c)     /* (sa, name, flags, access): 1 = manual reset, 2 = initially set */
{
    t_sync_caller = rd64(c->rsp);
    wobj_t *o = wobj_alloc(H_EVENT);
    o->manual = (AU(2) & 1) != 0;
    atomic_store_explicit(&o->signaled, (AU(2) & 2) != 0 ? 1 : 0, memory_order_relaxed);
    RET(w64_handle_new(H_EVENT, o));
}
static void SetEvent_(CPU *c)
{
    t_sync_caller = rd64(c->rsp);
    wobj_t *o = wobj(A(0));
    { static int ev_logged;
      if (ev_logged < 100) { ev_logged++;
        w64_log("[event] SetEvent h=%#llx ok=%d from %#llx",
                (unsigned long long)A(0), o != NULL, (unsigned long long)rd64(c->rsp)); } }
    if (!o || o->kind != H_EVENT) { w64_set_last_error(ERROR_INVALID_HANDLE); RET(0); }
    event_set_fast(o);
    RET(1);
}
void w64_signal_event(uint64_t h)
{
    wobj_t *o = wobj(h);
    if (o && o->kind == H_EVENT) event_set_fast(o);
}
int w64_pulse_event(uint64_t h)
{
    wobj_t *o = wobj(h);
    if (!o || o->kind != H_EVENT) { w64_set_last_error(ERROR_INVALID_HANDLE); return 0; }
    event_pulse_fast(o);
    return 1;
}
static void PulseEvent_(CPU *c) { t_sync_caller = rd64(c->rsp); RET(w64_pulse_event(A(0))); }
static void ResetEvent_(CPU *c)
{
    t_sync_caller = rd64(c->rsp);
    wobj_t *o = wobj(A(0));
    if (!o || o->kind != H_EVENT) { w64_set_last_error(ERROR_INVALID_HANDLE); RET(0); }
    event_reset_fast(o);
    RET(1);
}
static void WSACreateEvent_k32_(CPU *c)
{
    wobj_t *o = wobj_alloc(H_EVENT);
    o->manual = 1;
    atomic_store_explicit(&o->signaled, 0, memory_order_relaxed);
    RET(w64_handle_new(H_EVENT, o));
}
static void WSACloseEvent_k32_(CPU *c) { w64_handle_close(A(0)); RET(1); }
uint32_t w64_wait_objs(int n, const uint64_t *hs, int all, uint32_t ms);
static void WSAWaitForMultipleEvents_k32_(CPU *c)
{
    uint32_t n = AU(0);
    if (n > 64) n = 64;
    uint64_t hs[64];
    for (uint32_t i = 0; i < n; i++) hs[i] = rd64(A(1) + 8 * i);
    RET(w64_wait_objs((int)n, hs, AI(2) != 0, AU(3)));
}
static void CreateMutexW_(CPU *c)
{
    t_sync_caller = rd64(c->rsp);
    wobj_t *o = wobj_alloc(H_MUTEX);
    if (AI(1)) { o->owner = w64_thread_id(); o->rec = 1; }
    RET(w64_handle_new(H_MUTEX, o));
}
static void ReleaseMutex_(CPU *c)
{
    wobj_t *o = wobj(A(0));
    if (!o || o->kind != H_MUTEX) RET(0);
    pthread_mutex_lock(&o->mu);
    if (o->owner == w64_thread_id() && o->rec > 0) {
        if (--o->rec == 0) {
            o->owner = 0;
            wobj_wake_unlock(o, 1, 0);
        } else pthread_mutex_unlock(&o->mu);
        RET(1);
    }
    pthread_mutex_unlock(&o->mu);
    w64_set_last_error(288 /* ERROR_NOT_OWNER */);
    RET(0);
}
static uint64_t sem_create_validated(int32_t initial, int32_t max)
{
    if (!w64_sem_args_valid(initial, max)) {
        /* Sparse and decisive: ROTTR has two such queues. Windows returns
         * NULL; the guest stores it unchecked and polls ready flags. */
        static _Atomic int logged;
        if (atomic_fetch_add_explicit(&logged, 1, memory_order_relaxed) < 16)
            w64_log_error("[sync] hang-v2 reject semaphore initial=%d max=%d caller=%#llx tid=%#llx (Windows ERROR_INVALID_PARAMETER, NULL handle)",
                          initial, max, (unsigned long long)t_sync_caller,
                          (unsigned long long)w64_thread_id());
        w64_set_last_error(87 /* ERROR_INVALID_PARAMETER */);
        return 0;
    }
    wobj_t *o = wobj_alloc(H_SEM);
    atomic_store_explicit(&o->count, initial, memory_order_relaxed);
    o->max = max;
    return w64_handle_new(H_SEM, o);
}
static void CreateSemaphoreW_(CPU *c)
{
    t_sync_caller = rd64(c->rsp);
    RET(sem_create_validated(AI(1), AI(2)));
}
static void CreateSemaphoreExW_(CPU *c)  /* (sa, initial, max, name, flags, access) */
{
    t_sync_caller = rd64(c->rsp);
    RET(sem_create_validated(AI(1), AI(2)));
}
static void ReleaseSemaphore_(CPU *c)
{
    t_sync_caller = rd64(c->rsp);
    wobj_t *o = wobj(A(0));
    if (!o || o->kind != H_SEM) { w64_set_last_error(ERROR_INVALID_HANDLE); RET(0); }
    int32_t add = AI(1);
    if (add <= 0) { w64_set_last_error(87 /* ERROR_INVALID_PARAMETER */); RET(0); }
    int32_t prev;
    if (!sem_post_fast(o, add, &prev)) { w64_set_last_error(298 /* ERROR_TOO_MANY_POSTS */); RET(0); }
    if (A(2)) wr32(A(2), (uint32_t)prev);
    RET(1);
}

/* Host-side waitable objects (DXVK's frame latency semaphore, Flush1 events): guest handles. */
uint64_t w64_sem_create(int32_t initial, int32_t max)
{
    return sem_create_validated(initial, max);
}
void w64_sem_release(uint64_t h)
{
    wobj_t *o = wobj(h);
    if (!o) return;
    if (o->kind == H_SEM) { sem_post_fast(o, 1, NULL); return; }
    if (o->kind == H_EVENT) { event_set_fast(o); return; }
    pthread_mutex_lock(&o->mu);
    wobj_wake_unlock(o, 1, 0);
}

static int w_ready(wobj_t *o, uint64_t me)
{
    switch (o->kind) {
    case H_EVENT: return atomic_load_explicit(&o->signaled, memory_order_acquire) != 0;
    case H_SEM: return atomic_load_explicit(&o->count, memory_order_acquire) > 0;
    case H_MUTEX: return !o->rec || o->owner == me;
    case H_THREAD: return o->exited;
    }
    return 1;
}
static int w_try_take(wobj_t *o, uint64_t me)
{
    switch (o->kind) {
    case H_EVENT: return event_try_take(o);
    case H_SEM: {
        int32_t v = atomic_load_explicit(&o->count, memory_order_acquire);
        while (v > 0) {
            if (atomic_compare_exchange_weak_explicit(&o->count, &v, v - 1,
                                                      memory_order_acq_rel, memory_order_acquire))
                return 1;
        }
        return 0;
    }
    case H_MUTEX: if (o->rec && o->owner != me) return 0; o->owner = me; o->rec++; return 1;
    case H_THREAD: return o->exited != 0;
    }
    return 1;
}

/* A manual-reset event pulsed after this wait began counts as ready for
 * this wait only (pulse0 = pulse_gen captured on entry); taking it does
 * not consume anything, the event is already nonsignaled again. */
static int w_pulsed(wobj_t *o, uint32_t pulse0)
{
    return o->kind == H_EVENT && o->manual &&
           atomic_load_explicit(&o->pulse_gen, memory_order_acquire) != pulse0;
}
static int w_ready_p(wobj_t *o, uint64_t me, uint32_t pulse0)
{
    return w_pulsed(o, pulse0) || w_ready(o, me);
}
static int w_try_take_p(wobj_t *o, uint64_t me, uint32_t pulse0)
{
    if (w_pulsed(o, pulse0)) return 1;
    return w_try_take(o, me);
}

/* fix-v1 diagnostic only, semantics untouched (still WAIT_FAILED +
 * ERROR_INVALID_HANDLE, no backoff): how often does the game wait on a NULL
 * handle -- e.g. the hang-v2 rejected semaphore it stores unchecked -- and
 * from where? If a worker spins on it, the 10 s [load] line shows the rate
 * and the caller instead of us guessing. Bounded 16-caller table, lock-free;
 * caller is this thread's last sync-API return address (exact for the
 * WaitFor* entry points, which set it before waiting). */
static _Atomic unsigned long long g_nullwaits, g_invalidwaits, g_nullwait_overflow;
static struct { _Atomic uint64_t caller; _Atomic unsigned long long n; } g_nullwait_by[16];
static void note_invalid_wait(uint64_t h)
{
    if (h) { atomic_fetch_add_explicit(&g_invalidwaits, 1, memory_order_relaxed); return; }
    atomic_fetch_add_explicit(&g_nullwaits, 1, memory_order_relaxed);
    uint64_t key = t_sync_caller ? t_sync_caller : ~0ull;
    for (int i = 0; i < 16; i++) {
        uint64_t cur = atomic_load_explicit(&g_nullwait_by[i].caller, memory_order_relaxed);
        if (!cur)
            atomic_compare_exchange_strong_explicit(&g_nullwait_by[i].caller, &cur, key,
                                                    memory_order_relaxed, memory_order_relaxed);
        /* cur is now the slot owner whether we claimed it or lost the race
         * (rechecking it is what stops one caller taking two slots) */
        if (cur == key || !cur) { atomic_fetch_add_explicit(&g_nullwait_by[i].n, 1, memory_order_relaxed); return; }
    }
    atomic_fetch_add_explicit(&g_nullwait_overflow, 1, memory_order_relaxed);
}
unsigned long long w64_wait_null_stats(unsigned long long *invalid, char *callers, size_t cap)
{
    *invalid = atomic_load_explicit(&g_invalidwaits, memory_order_relaxed);
    size_t o = 0;
    if (cap) callers[0] = 0;
    for (int i = 0; i < 16 && o + 32 < cap; i++) {
        uint64_t k = atomic_load_explicit(&g_nullwait_by[i].caller, memory_order_relaxed);
        if (!k) continue;
        o += (size_t)snprintf(callers + o, cap - o, "%s%#llx:%llu", o ? " " : "",
                              (unsigned long long)(k == ~0ull ? 0 : k),
                              atomic_load_explicit(&g_nullwait_by[i].n, memory_order_relaxed));
    }
    unsigned long long ov = atomic_load_explicit(&g_nullwait_overflow, memory_order_relaxed);
    if (ov && o + 32 < cap) snprintf(callers + o, cap - o, "%s+other:%llu", o ? " " : "", ov);
    return atomic_load_explicit(&g_nullwaits, memory_order_relaxed);
}

static uint32_t w64_wait_objs_inner(int n, const uint64_t *hs, int all, uint32_t ms)
{
    wobj_t *o[64];
    if (n <= 0 || n > 64) return WAIT_FAILED;
    for (int i = 0; i < n; i++) {
        o[i] = wobj(hs[i]);
        if (!o[i]) {
            if (hs[i] == (uint64_t)-1 || hs[i] == (uint64_t)-2) { if (ms == INFINITE_) for (;;) sleep(1000); usleep(ms * 1000); return WAIT_TIMEOUT; }
            note_invalid_wait(hs[i]);
            w64_set_last_error(ERROR_INVALID_HANDLE);
            return WAIT_FAILED;
        }
    }
    /* Fast lock-free atomic + futex paths for single-semaphore / single-event WaitForSingleObject */
    if (n == 1 && o[0]->kind == H_SEM) return sem_wait_fast(o[0], ms);
    if (n == 1 && o[0]->kind == H_EVENT) return event_wait_fast(o[0], ms);
    uint64_t me = w64_thread_id();
    /* Per-object mutex + condvar for WaitForSingleObject (n == 1): zero global lock contention! */
    if (n == 1) {
        wobj_t *x = o[0];
        uint64_t deadline = wait_deadline(ms);
        pthread_mutex_lock(&x->mu);
        for (;;) {
            if (w_try_take(x, me)) { pthread_mutex_unlock(&x->mu); return WAIT_OBJECT_0; }
            if (ms == 0) break;
            atomic_fetch_add_explicit(&x->waiters, 1, memory_order_relaxed);
            int r = timed_wait_until(&x->cv, &x->mu, deadline);
            atomic_fetch_sub_explicit(&x->waiters, 1, memory_order_relaxed);
            if (r == ETIMEDOUT) {
                if (w_try_take(x, me)) { pthread_mutex_unlock(&x->mu); return WAIT_OBJECT_0; }
                break;
            }
        }
        pthread_mutex_unlock(&x->mu);
        return WAIT_TIMEOUT;
    }
    /* Multi-object path (WaitForMultipleObjects, n > 1): lock g_multi_mu then unique o[] sorted by addr. */
    wobj_t *u[64];
    int nu = 0;
    for (int i = 0; i < n; i++) {
        int dup = 0;
        for (int j = 0; j < nu; j++) if (u[j] == o[i]) { dup = 1; break; }
        if (!dup) u[nu++] = o[i];
    }
    for (int i = 1; i < nu; i++) {
        wobj_t *key = u[i]; int j = i - 1;
        while (j >= 0 && (uintptr_t)u[j] > (uintptr_t)key) { u[j + 1] = u[j]; j--; }
        u[j + 1] = key;
    }
    uint32_t pulse0[64];
    for (int i = 0; i < n; i++)
        pulse0[i] = atomic_load_explicit(&o[i]->pulse_gen, memory_order_acquire);
    uint64_t deadline = wait_deadline(ms);
    pthread_mutex_lock(&g_multi_mu); t_holds_multi = 1;
    for (int i = 0; i < nu; i++) {
        pthread_mutex_lock(&u[i]->mu);
        atomic_fetch_add_explicit(&u[i]->multi_waiters, 1, memory_order_seq_cst);
    }
    uint32_t res = WAIT_TIMEOUT;
    for (;;) {
        if (all) {
            int ok = 1;
            for (int i = 0; i < n; i++) if (!w_ready_p(o[i], me, pulse0[i])) { ok = 0; break; }
            if (ok) {
                int taken = 0;
                for (int i = 0; i < n; i++) {
                    if (!w_try_take_p(o[i], me, pulse0[i])) {
                        for (int j = 0; j < taken; j++) {
                            if (o[j]->kind == H_SEM) sem_post_fast(o[j], 1, NULL);
                            else if (o[j]->kind == H_EVENT && !o[j]->manual) event_set_fast(o[j]);
                            else if (o[j]->kind == H_MUTEX && o[j]->owner == me && o[j]->rec > 0 && --o[j]->rec == 0) o[j]->owner = 0;
                        }
                        ok = 0;
                        break;
                    }
                    taken++;
                }
                if (ok) { res = WAIT_OBJECT_0; break; }
            }
        } else {
            int hit = -1;
            for (int i = 0; i < n; i++)
                if (w_try_take_p(o[i], me, pulse0[i])) { hit = i; break; }
            if (hit >= 0) { res = WAIT_OBJECT_0 + (uint32_t)hit; break; }
        }
        if (ms == 0) break;
        for (int i = nu - 1; i >= 0; i--) pthread_mutex_unlock(&u[i]->mu);
        t_holds_multi = 0; int r = timed_wait_until(&g_wcv, &g_multi_mu, deadline); t_holds_multi = 1;
        for (int i = 0; i < nu; i++) pthread_mutex_lock(&u[i]->mu);
        if (r == ETIMEDOUT) {
            for (int i = 0; i < n && !all; i++)
                if (w_try_take_p(o[i], me, pulse0[i])) { res = WAIT_OBJECT_0 + (uint32_t)i; break; }
            break;
        }
    }
    for (int i = nu - 1; i >= 0; i--) {
        atomic_fetch_sub_explicit(&u[i]->multi_waiters, 1, memory_order_relaxed);
        pthread_mutex_unlock(&u[i]->mu);
    }
    t_holds_multi = 0; pthread_mutex_unlock(&g_multi_mu);
    return res;
}

/* Active-wait registry for the freeze watchdog: one slot per thread, written
 * only by its owner, read lock-free in the dump. Decisive for the Mountain
 * Peak hang: main waits a job-completion semaphore (exe 0x1403823c0) while
 * every worker waits its queue semaphore -- the dump now shows each handle,
 * count/max, waiters, creator and last signaler, so a lost wake (count>0,
 * still waiting) is told apart from a job never submitted/run (count=0). */
typedef struct { _Atomic int active; uint64_t tid, caller, start_ns; uint32_t ms; int n, all;
                 uint64_t hs[8]; } wait_diag_t;
static wait_diag_t g_wait_diag[256];
static _Atomic int g_wait_diag_next;
static __thread int t_wait_slot = -1;
uint32_t w64_wait_objs(int n, const uint64_t *hs, int all, uint32_t ms)
{
    if (t_wait_slot < 0) t_wait_slot = atomic_fetch_add_explicit(&g_wait_diag_next, 1, memory_order_relaxed);
    wait_diag_t *d = t_wait_slot < 256 ? &g_wait_diag[t_wait_slot] : NULL;
    if (d && ms != 0) {
        /* fix-v1: record cheaply. This used to resolve up to 8 handles
         * (handle type + get each) on every blocking wait, and the inner
         * wait resolves them all again immediately after. Handles only;
         * w64_sync_dump resolves them at dump time (a handle closed during
         * its own wait shows unresolved, which is itself the evidence). */
        d->tid = w64_thread_id(); d->caller = t_sync_caller; d->start_ns = w64_now_ns();
        d->ms = ms; d->n = n; d->all = all;
        int k = n < 8 ? n : 8;
        for (int i = 0; i < k; i++) d->hs[i] = hs[i];
        atomic_store_explicit(&d->active, 1, memory_order_release);
    }
    uint32_t r = w64_wait_objs_inner(n, hs, all, ms);
    if (d) atomic_store_explicit(&d->active, 0, memory_order_release);
    return r;
}
static const char *wobj_kind_name(int k)
{ return k == H_EVENT ? "event" : k == H_SEM ? "sem" : k == H_MUTEX ? "mutex" : k == H_THREAD ? "thread" : "?"; }
static void wobj_diag_line(const char *tag, uint64_t h, wobj_t *o, uint64_t now)
{
    if (!o) { w64_log_error("[sync] %s h=%#llx (unresolved)", tag, (unsigned long long)h); return; }
    uint64_t ln = atomic_load_explicit(&o->last_op_ns, memory_order_relaxed);
    w64_log_error("[sync] %s h=%#llx id=%llu %s count=%d max=%d signaled=%d manual=%d waiters=%u multi=%u "
        "owner=%#llx rec=%d exited=%d created=%#llx/tid%#llx lastop=%u add=%d from=%#llx tid=%#llx %llums-ago ops=%llu",
        tag, (unsigned long long)h, (unsigned long long)o->diag_id, wobj_kind_name(o->kind),
        atomic_load_explicit(&o->count, memory_order_relaxed), o->max,
        atomic_load_explicit(&o->signaled, memory_order_relaxed), o->manual,
        atomic_load_explicit(&o->waiters, memory_order_relaxed),
        atomic_load_explicit(&o->multi_waiters, memory_order_relaxed),
        (unsigned long long)o->owner, o->rec, o->exited,
        (unsigned long long)o->created_caller, (unsigned long long)o->created_tid,
        atomic_load_explicit(&o->last_op_kind, memory_order_relaxed),
        atomic_load_explicit(&o->last_op_add, memory_order_relaxed),
        (unsigned long long)atomic_load_explicit(&o->last_op_caller, memory_order_relaxed),
        (unsigned long long)atomic_load_explicit(&o->last_op_tid, memory_order_relaxed),
        (unsigned long long)(ln ? (now - ln) / 1000000ull : 0),
        (unsigned long long)atomic_load_explicit(&o->signal_ops, memory_order_relaxed));
}
void w64_sync_dump(void)
{
    uint64_t now = w64_now_ns();
    int locked = pthread_mutex_trylock(&g_multi_mu) != 0;
    if (!locked) pthread_mutex_unlock(&g_multi_mu);
    w64_log_error("[sync] hang-v2 multi_mu=%s (lastop 1=ReleaseSem 2=Set 3=Reset 4=Pulse)", locked ? "LOCKED" : "free");
    for (int i = 0; i < 256; i++) {
        wait_diag_t *d = &g_wait_diag[i];
        if (!atomic_load_explicit(&d->active, memory_order_acquire)) continue;
        w64_log_error("[sync] wait tid=%#llx caller=%#llx n=%d all=%d ms=%s%u age=%llus",
            (unsigned long long)d->tid, (unsigned long long)d->caller, d->n, d->all,
            d->ms == INFINITE_ ? "INFINITE/" : "", d->ms,
            (unsigned long long)((now - d->start_ns) / 1000000000ull));
        for (int j = 0; j < d->n && j < 8; j++) wobj_diag_line("  obj", d->hs[j], wobj(d->hs[j]), now);
    }
    int shown = 0;
    pthread_mutex_lock(&g_wobjs_mu);
    for (wobj_t *o = g_wobjs; o && shown < 64; o = o->next)
        if (o->kind == H_SEM && atomic_load_explicit(&o->count, memory_order_relaxed) > 0 &&
            (atomic_load_explicit(&o->waiters, memory_order_relaxed) ||
             atomic_load_explicit(&o->multi_waiters, memory_order_relaxed))) {
            wobj_diag_line("SIGNALED-BUT-WAITED", 0, o, now); shown++;
        }
    pthread_mutex_unlock(&g_wobjs_mu);
}
static void WaitForSingleObject_(CPU *c) { uint64_t h = A(0); t_sync_caller = rd64(c->rsp);
    /* Sampled: per-frame INFINITE waits flooded runtime.log (13k lines in
     * one export tail) and truncated away the input/dispatch lines. */
    if (h && AU(1) == 0xFFFFFFFFu) { static unsigned nlog; if (nlog < 50 || nlog % 5000 == 0) w64_log("[wait] WaitForSingleObject h=%#llx INFINITE from %#llx (#%u)", (unsigned long long)h, (unsigned long long)rd64(c->rsp), nlog); nlog++; }
    RET(w64_wait_objs(1, &h, 0, AU(1))); }
static void WaitForSingleObjectEx_(CPU *c) { uint64_t h = A(0); t_sync_caller = rd64(c->rsp); RET(w64_wait_objs(1, &h, 0, AU(1))); }
static void WaitForMultipleObjects_(CPU *c)
{
    t_sync_caller = rd64(c->rsp);
    uint32_t n = AU(0);
    uint64_t hs[64];
    if (n > 64) RET(WAIT_FAILED);
    for (uint32_t i = 0; i < n; i++) hs[i] = rd64(A(1) + 8 * i);
    RET(w64_wait_objs((int)n, hs, AI(2) != 0, AU(3)));
}
static void wtimer_disarm_handle(uint64_t h);
int w64_close_waitable(uint64_t h)
{
    wobj_t *o = wobj(h);
    if (!o) return 0;
    wtimer_disarm_handle(h);
    w64_handle_close(h);     /* the object leaks deliberately: threads may still signal it */
    return 1;
}

/* Thread-object registry: tid -> the ONE wobj_t for that thread, so
 * CreateThread, OpenThread and DuplicateHandle(GetCurrentThread()) all
 * hand out distinct handle values referencing the same object (exit state
 * included). Previously DuplicateHandle minted a fresh object that never
 * signaled, OpenThread minted one per call, and duplicating any other
 * handle aliased the same handle value, so closing the duplicate closed
 * the original. Objects are never freed, so registry pointers stay valid. */
typedef struct { uint64_t tid; wobj_t *o; } thr_reg_t;
static thr_reg_t *g_thr_reg;
static int g_nthr_reg, g_capthr_reg;
static pthread_mutex_t g_thr_reg_mu = PTHREAD_MUTEX_INITIALIZER;
static wobj_t *thread_obj_lookup(uint64_t tid)
{
    wobj_t *o = NULL;
    pthread_mutex_lock(&g_thr_reg_mu);
    for (int i = 0; i < g_nthr_reg; i++)
        if (g_thr_reg[i].tid == tid) { o = g_thr_reg[i].o; break; }
    pthread_mutex_unlock(&g_thr_reg_mu);
    return o;
}
/* Existing object for tid, or a new registered one. CreateThread adopts a
 * placeholder an earlier OpenThread created for its (not yet allocated) tid
 * instead of replacing it, keeping every handle on the same object. */
static wobj_t *thread_obj_for(uint64_t tid)
{
    pthread_mutex_lock(&g_thr_reg_mu);
    for (int i = 0; i < g_nthr_reg; i++)
        if (g_thr_reg[i].tid == tid) {
            wobj_t *o = g_thr_reg[i].o;
            pthread_mutex_unlock(&g_thr_reg_mu);
            return o;
        }
    wobj_t *o = wobj_alloc(H_THREAD);
    o->tid = tid;
    if (g_nthr_reg == g_capthr_reg) {
        g_capthr_reg = g_capthr_reg ? g_capthr_reg * 2 : 64;
        g_thr_reg = realloc(g_thr_reg, sizeof *g_thr_reg * (size_t)g_capthr_reg);
    }
    g_thr_reg[g_nthr_reg].tid = tid;
    g_thr_reg[g_nthr_reg].o = o;
    g_nthr_reg++;
    pthread_mutex_unlock(&g_thr_reg_mu);
    return o;
}

/* ------------------------------------------------------------------ threads */
extern __thread uint64_t w64_preset_tid;
uint64_t w64_alloc_tid(void);
typedef struct {
    uint64_t start, param, tid;
    wobj_t *obj;
    jmp_buf exit_jb;
    uint32_t exit_code;
} thr_t;
static __thread thr_t *t_thr;

/* FLS: index space shared with TLS bookkeeping but values kept per thread here */
#define FLS_MAX 128
static uint64_t g_fls_cb[FLS_MAX];
static int g_fls_used[FLS_MAX];
static __thread uint64_t t_fls[FLS_MAX];
static pthread_mutex_t g_fls_mu = PTHREAD_MUTEX_INITIALIZER;

static void fls_run_callbacks(CPU *c)
{
    for (int i = 0; i < FLS_MAX; i++)
        if (g_fls_used[i] && g_fls_cb[i] && t_fls[i]) {
            uint64_t v = t_fls[i];
            t_fls[i] = 0;
            w64_call(c, g_fls_cb[i], 1, v);
        }
}

static void *thread_main(void *arg)
{
    thr_t *t = arg;
    pid_t ktid = (pid_t)syscall(SYS_gettid);
    char tname[16];
    snprintf(tname, sizeof tname, "g_%llx", (unsigned long long)(t->start & 0xFFFFFFFFull));
    prctl(PR_SET_NAME, tname, 0, 0, 0);
    pthread_mutex_lock(&t->obj->mu);
    t->obj->linux_tid = ktid;
    int apply_nice = t->obj->has_nice;
    int nice_val = t->obj->want_nice;
    while (t->obj->start_hold > 0) {
        atomic_fetch_add_explicit(&t->obj->waiters, 1, memory_order_relaxed);
        pthread_cond_wait(&t->obj->cv, &t->obj->mu);   /* CREATE_SUSPENDED */
        atomic_fetch_sub_explicit(&t->obj->waiters, 1, memory_order_relaxed);
        apply_nice = t->obj->has_nice;
        nice_val = t->obj->want_nice;
    }
    pthread_mutex_unlock(&t->obj->mu);
    if (apply_nice) setpriority(PRIO_PROCESS, 0, nice_val);
    t_thr = t;
    w64_preset_tid = t->tid;
    CPU *c = w64_cpu();          /* guest stack, TEB, TLS, DLL_THREAD_ATTACH callbacks */
    if (!_setjmp(t->exit_jb)) {
        uint64_t r = w64_call(c, t->start, 1, t->param);
        t->exit_code = (uint32_t)r;
    }
    fls_run_callbacks(c);
    w64_thread_detach();
    pthread_mutex_lock(&t->obj->mu);
    t->obj->exited = 1;
    t->obj->code = t->exit_code;
    wobj_wake_unlock(t->obj, 1, 1);
    t_thr = NULL;
    free(t);
    return NULL;
}

static void CreateThread_(CPU *c)
{
    thr_t *t = calloc(1, sizeof *t);
    t->start = A(2); t->param = A(3); t->tid = w64_alloc_tid();
    t->obj = thread_obj_for(t->tid);      /* same object OpenThread/DuplicateHandle see */
    t->obj->tid = t->tid;
    if (AU(4) & 4) t->obj->start_hold = 1;          /* CREATE_SUSPENDED */
    uint64_t h = w64_handle_new(H_THREAD, t->obj);
    pthread_attr_t at;
    pthread_attr_init(&at);
#ifdef W64_LAZY_JIT
    pthread_attr_setstacksize(&at, 8u << 20);
#else
    pthread_attr_setstacksize(&at, 64u << 20);      /* lifted frames live on the host stack */
#endif
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    int perr = pthread_create(&t->obj->th, &at, thread_main, t);
    pthread_attr_destroy(&at);
    if (perr) { w64_log("[thread] pthread_create failed: err=%d (%s)", perr, strerror(perr)); w64_handle_close(h); RET(0); }
    if (A(5)) wr32(A(5), (uint32_t)t->tid);
    /* Always log thread starts during boot (verbose until first Present):
     * the 23:15 hang needs every guest thread's start address to match
     * against watchdog rips. */
    w64_log("[thread] CreateThread start %#llx param %#llx tid %#llx h %#llx",
            (unsigned long long)t->start, (unsigned long long)t->param,
            (unsigned long long)t->tid, (unsigned long long)h);
    RET(h);
}
/* ---- thread pool timers: a host thread per timer calls fn(instance, context, timer) ---- */
typedef struct { uint64_t fn, ctx; pthread_mutex_t m; pthread_cond_t cv; uint64_t due_ns; uint32_t period; int armed, closing, running; pthread_t th; } tptimer_t;
static void *tptimer_main(void *arg)
{
    tptimer_t *t = arg;
    pthread_mutex_lock(&t->m);
    while (!t->closing) {
        if (!t->armed) { pthread_cond_wait(&t->cv, &t->m); continue; }
        uint64_t now = w64_now_ns();
        if (now < t->due_ns) {
            struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
            uint64_t d = t->due_ns - now;
            ts.tv_sec += (time_t)(d / 1000000000ull); ts.tv_nsec += (long)(d % 1000000000ull);
            if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
            pthread_cond_timedwait(&t->cv, &t->m, &ts);
            continue;
        }
        if (t->period) t->due_ns += (uint64_t)t->period * 1000000ull; else t->armed = 0;
        t->running = 1;
        pthread_mutex_unlock(&t->m);
        CPU *c = w64_cpu();
        w64_call(c, t->fn, 3, 0ull, t->ctx, (uint64_t)(uintptr_t)t);
        pthread_mutex_lock(&t->m);
        t->running = 0;
        pthread_cond_broadcast(&t->cv);
    }
    pthread_mutex_unlock(&t->m);
    return NULL;
}
static void CreateThreadpoolTimer_(CPU *c)
{
    tptimer_t *t = calloc(1, sizeof *t);
    t->fn = A(0); t->ctx = A(1);
    pthread_mutex_init(&t->m, NULL); pthread_cond_init(&t->cv, NULL);
    pthread_attr_t at; pthread_attr_init(&at); pthread_attr_setstacksize(&at, 64u << 20);
    pthread_create(&t->th, &at, tptimer_main, t);
    RET((uintptr_t)t);
}
static void SetThreadpoolTimer_(CPU *c)                  /* (timer, FILETIME *due, period ms, window) */
{
    tptimer_t *t = AP(0);
    pthread_mutex_lock(&t->m);
    if (!A(1)) t->armed = 0;
    else {
        int64_t due = (int64_t)rd64(A(1));
        uint64_t now = w64_now_ns();
        if (due < 0) t->due_ns = now + (uint64_t)(-due) * 100ull;
        else {                                            /* absolute FILETIME */
            struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
            int64_t ft_now = 116444736000000000ll + (int64_t)ts.tv_sec * 10000000ll + ts.tv_nsec / 100;
            t->due_ns = now + (due > ft_now ? (uint64_t)(due - ft_now) * 100ull : 0);
        }
        t->period = AU(2); t->armed = 1;
    }
    pthread_cond_broadcast(&t->cv);
    pthread_mutex_unlock(&t->m);
    RETV();
}
static void WaitForThreadpoolTimerCallbacks_(CPU *c)
{
    tptimer_t *t = AP(0);
    pthread_mutex_lock(&t->m);
    if (AU(1)) t->armed = 0;
    while (t->running) pthread_cond_wait(&t->cv, &t->m);
    pthread_mutex_unlock(&t->m);
    RETV();
}
static void CloseThreadpoolTimer_(CPU *c)
{
    tptimer_t *t = AP(0);
    pthread_mutex_lock(&t->m); t->closing = 1; t->armed = 0; pthread_cond_broadcast(&t->cv); pthread_mutex_unlock(&t->m);
    RETV();                                               /* the thread exits on its own; t is leaked */
}
static void GetTickCount64_(CPU *c) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); RET((uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000); }
static void GetCurrentProcessorNumber_(CPU *c) { int n = sched_getcpu(); RET(n < 0 ? 0 : (uint32_t)n); }
static void FlushProcessWriteBuffers_(CPU *c) { __atomic_thread_fence(__ATOMIC_SEQ_CST); RETV(); }
static void GetCurrentPackageId_(CPU *c) { RET(15700); }            /* APPMODEL_ERROR_NO_PACKAGE */
static void CreateSymbolicLinkW_(CPU *c) { w64_set_last_error(1314); RET(0); }

/* ---- WaitOnAddress / WakeByAddress* ----
 * Unity's baselib futex (job system workers, semaphores) and the MSVC STL atomic waits. 4- and
 * 8-byte waits are Linux futexes on the (identity-mapped) address itself - an 8-byte wait sleeps
 * on its low word; every value change is followed by a wake on the same address, so a change of
 * the high word alone still wakes it. Other sizes share one condition variable. One condition
 * for everything woke all ~20 job workers for every single wake (sys time, latency). */
#include <linux/futex.h>
static pthread_mutex_t g_woa_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_woa_cv = PTHREAD_COND_INITIALIZER;
static int g_woa_slow_waiters;
static _Atomic uint32_t g_woa_fast_waiters[64];
static inline unsigned woa_bucket(const void *addr) {
    return (unsigned)(((uintptr_t)addr >> 2) * 2654435761u >> 26) & 63u;
}
static long futex_op(void *addr, int op, uint32_t val, const struct timespec *ts)
{
    return syscall(SYS_futex, addr, op | FUTEX_PRIVATE_FLAG, val, ts, NULL, 0);
}
static void WaitOnAddress_(CPU *c)
{
    const void *addr = AP(0), *cmp = AP(1);
    size_t n = (size_t)A(2);
    uint32_t ms = AU(3);
    if (n > 8) n = 8;
    if ((n == 4 || n == 8) && !((uintptr_t)addr & (n - 1))) {
        if (memcmp(addr, cmp, n)) RET(1);
        uint32_t expect; memcpy(&expect, cmp, 4);
        struct timespec ts, *tp = NULL;
        if (ms != 0xFFFFFFFFu) { ts.tv_sec = ms / 1000; ts.tv_nsec = (long)(ms % 1000) * 1000000; tp = &ts; }
        unsigned b = woa_bucket(addr);
        atomic_fetch_add_explicit(&g_woa_fast_waiters[b], 1, memory_order_seq_cst);
        if (memcmp(addr, cmp, n)) {
            atomic_fetch_sub_explicit(&g_woa_fast_waiters[b], 1, memory_order_relaxed);
            RET(1);
        }
        long r = futex_op((void *)addr, FUTEX_WAIT, expect, tp);
        atomic_fetch_sub_explicit(&g_woa_fast_waiters[b], 1, memory_order_relaxed);
        if (r < 0 && errno == ETIMEDOUT) { w64_set_last_error(1460 /* ERROR_TIMEOUT */); RET(0); }
        RET(1);                                   /* woken, value changed (EAGAIN) or signal */
    }
    pthread_mutex_lock(&g_woa_mu);
    if (memcmp(addr, cmp, n)) { pthread_mutex_unlock(&g_woa_mu); RET(1); }
    struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
    uint64_t add = ms == 0xFFFFFFFFu ? 50ull * 1000000 : (uint64_t)ms * 1000000;   /* re-check at least every 50 ms */
    ts.tv_sec += (time_t)(add / 1000000000); ts.tv_nsec += (long)(add % 1000000000);
    if (ts.tv_nsec >= 1000000000) { ts.tv_sec++; ts.tv_nsec -= 1000000000; }
    g_woa_slow_waiters++;
    int r = pthread_cond_timedwait(&g_woa_cv, &g_woa_mu, &ts);
    g_woa_slow_waiters--;
    pthread_mutex_unlock(&g_woa_mu);
    if (r && ms != 0xFFFFFFFFu) { w64_set_last_error(1460 /* ERROR_TIMEOUT */); RET(0); }
    RET(1);
}
static void wake_by_address(const void *addr, int all)
{
    if (!((uintptr_t)addr & 3)) {
        atomic_thread_fence(memory_order_seq_cst);
        if (__builtin_expect(atomic_load_explicit(&g_woa_fast_waiters[woa_bucket(addr)], memory_order_relaxed) != 0, 0))
            futex_op((void *)addr, FUTEX_WAKE, all ? 0x7FFFFFFF : 1, NULL);
    }
    if (__atomic_load_n(&g_woa_slow_waiters, __ATOMIC_RELAXED)) {
        pthread_mutex_lock(&g_woa_mu); pthread_cond_broadcast(&g_woa_cv); pthread_mutex_unlock(&g_woa_mu);
    }
}
static void WakeByAddressSingle_(CPU *c) { wake_by_address(AP(0), 0); RETV(); }
static void WakeByAddressAll_(CPU *c) { wake_by_address(AP(0), 1); RETV(); }

/* ---- SuspendThread / ResumeThread / GetThreadContext (core.c parks threads at import calls) ---- */
int w64_thread_suspend(uint64_t tid);
int w64_thread_resume(uint64_t tid);
CPU *w64_thread_cpu(uint64_t tid);
static uint64_t thread_tid(uint64_t h)
{
    if (h == (uint64_t)-2) return w64_thread_id();
    wobj_t *o = wobj(h);
    return o && o->kind == H_THREAD ? o->tid : 0;
}
static void SuspendThread_(CPU *c)
{
    wobj_t *o = A(0) == (uint64_t)-2 ? NULL : wobj(A(0));
    if (o && o->kind == H_THREAD && o->start_hold > 0) { pthread_mutex_lock(&o->mu); int p = o->start_hold++; pthread_mutex_unlock(&o->mu); RET((uint32_t)p); }
    int r = w64_thread_suspend(thread_tid(A(0)));
    RET(r < 0 ? 0xFFFFFFFFu : (uint32_t)r);
}
static void ResumeThread_(CPU *c)
{
    wobj_t *o = A(0) == (uint64_t)-2 ? NULL : wobj(A(0));
    if (o && o->kind == H_THREAD && o->start_hold > 0) {
        pthread_mutex_lock(&o->mu);
        int p = o->start_hold--;
        wobj_wake_unlock(o, 1, 1);
        RET((uint32_t)p);
    }
    int r = w64_thread_resume(thread_tid(A(0)));
    RET(r < 0 ? 0xFFFFFFFFu : (uint32_t)r);
}
/* CONTEXT (x64): Rax at 0x78 ... R15 at 0xF0, Rip 0xF8, MxCsr 0x34, EFlags 0x44, Xmm0 at 0x1A0 */
static void GetThreadContext_(CPU *c)
{
    CPU *t = w64_thread_cpu(thread_tid(A(0)));
    if (!t) { w64_set_last_error(6); RET(0); }
    uint8_t *ctx = AP(1);
    uint64_t regs[16] = { t->rax, t->rcx, t->rdx, t->rbx, t->rsp, t->rbp, t->rsi, t->rdi,
                          t->r8, t->r9, t->r10, t->r11, t->r12, t->r13, t->r14, t->r15 };
    memcpy(ctx + 0x78, regs, sizeof regs);
    memcpy(ctx + 0xF8, &t->rip, 8);
    memcpy(ctx + 0x34, &t->mxcsr, 4);
    for (int i = 0; i < 16; i++) memcpy(ctx + 0x1A0 + 16 * i, &t->xmm[i], 16);
    RET(1);
}
static void GetThreadId_(CPU *c) { RET(thread_tid(A(0))); }
/* DuplicateHandle(srcProc, src, dstProc, &out, access, inherit, flags):
 * a NEW handle value referencing the SAME object, so closing either handle
 * leaves the other usable and both observe the same state. This includes
 * the GetCurrentThread() pseudo-handle (-2), resolved through the thread
 * registry to the calling thread's real object. */
static void DuplicateHandle_(CPU *c)
{
    uint64_t src = A(1), out = A(3);
    if (!out) { w64_set_last_error(87 /* ERROR_INVALID_PARAMETER */); RET(0); }
    wr64(out, 0);
    uint64_t dup = 0;
    void *dup_obj = NULL;
    int dup_type = H_FREE;
    if (src == (uint64_t)-2) {            /* GetCurrentThread() pseudo-handle */
        dup = w64_handle_new(H_THREAD, thread_obj_for(w64_thread_id()));
    } else if (src == (uint64_t)-1) {     /* GetCurrentProcess(): the runtime's only process handle */
        dup = src;
    } else {
        int type = w64_handle_type(src);
        void *obj = type != H_FREE ? w64_handle_get(src, type) : NULL;
        if (obj) {
            dup_obj = obj; dup_type = type;
            dup = w64_handle_new(type, obj);
            if (dup && (type == H_FILE || type == H_MAPPING)) w64_dup_obj_ref(obj);
            if (dup) w64_iocp_dup_handle(src, dup);   /* completion-port association follows the object */
        } else {
            dup = src;                    /* std/fake handles have no object to share; alias as before */
        }
    }
    if (!dup) { w64_set_last_error(ERROR_INVALID_HANDLE); RET(0); }
    wr64(out, dup);
    if ((uint32_t)w64_arg(c, 6) & 1 /* DUPLICATE_CLOSE_SOURCE */ && dup != src) {
        if (dup_obj && (dup_type == H_FILE || dup_type == H_MAPPING))
            w64_release_obj_ref(dup_obj); /* source's reference; dup's keeps it alive */
        w64_iocp_forget_handle(src);
        w64_handle_close(src);            /* drop only the source slot; the object lives on via dup */
    }
    RET(1);
}

static void mark_self_exited(uint32_t code)
{
    /* Threads not created by CreateThread (main, threadpool, work items)
     * still have a registered object if anyone duplicated/opened them;
     * signal it so waiters on those handles are released. */
    wobj_t *o = thread_obj_lookup(w64_thread_id());
    if (!o) return;
    pthread_mutex_lock(&o->mu);
    o->exited = 1;
    o->code = code;
    wobj_wake_unlock(o, 1, 1);
}
static void ExitThread_(CPU *c)
{
    if (t_thr) { t_thr->exit_code = AU(0); _longjmp(t_thr->exit_jb, 1); }
    w64_log("ExitThread on a thread not created by CreateThread");
    mark_self_exited(AU(0));
    pthread_exit(NULL);
}
static void FreeLibraryAndExitThread_(CPU *c)
{
    if (t_thr) { t_thr->exit_code = AU(1); _longjmp(t_thr->exit_jb, 1); }
    mark_self_exited(AU(1));
    pthread_exit(NULL);
}
static void GetExitCodeThread_(CPU *c)
{
    wobj_t *o = wobj(A(0));
    if (!o) RET(0);
    wr32(A(1), o->exited ? o->code : 259 /* STILL_ACTIVE */);
    RET(1);
}
static void GetCurrentThread_(CPU *c) { RET((uint64_t)-2); }
static void GetCurrentThreadId_(CPU *c) { RET((uint32_t)w64_thread_id()); }
static void GetCurrentProcess_(CPU *c) { RET((uint64_t)-1); }
static void GetCurrentProcessId_(CPU *c) { RET(0x100); }
static int win_prio_to_nice(int p)
{
    if (p >= 15) return -16; /* THREAD_PRIORITY_TIME_CRITICAL (audio) */
    if (p >= 2)  return -10; /* THREAD_PRIORITY_HIGHEST */
    if (p >= 1)  return -6;  /* THREAD_PRIORITY_ABOVE_NORMAL */
    if (p == 0)  return 0;   /* THREAD_PRIORITY_NORMAL */
    if (p >= -1) return 4;   /* THREAD_PRIORITY_BELOW_NORMAL */
    return 10;               /* THREAD_PRIORITY_LOWEST / IDLE */
}
static void SetThreadPriority_(CPU *c)
{
    uint64_t h = A(0);
    int nice_val = win_prio_to_nice(AI(1));
    if (h == (uint64_t)-2) {
        setpriority(PRIO_PROCESS, 0, nice_val);
        RET(1);
    }
    wobj_t *o = wobj(h);
    if (!o || o->kind != H_THREAD) RET(0);
    pthread_mutex_lock(&o->mu);
    o->want_nice = nice_val;
    o->has_nice = 1;
    pid_t ktid = o->linux_tid;
    pthread_mutex_unlock(&o->mu);
    if (ktid > 0) setpriority(PRIO_PROCESS, (id_t)ktid, nice_val);
    RET(1);
}
/* Adaptive yield backoff for Sleep(0) / SwitchToThread(): Linux sched_yield() returns in <1 us
 * when no other runnable task shares the core, pinning mobile Oryon/Gold cores at 100% boost clocks.
 * First 4 consecutive yields stay zero-latency; sustained polling backs off to 100-300 us nanosleep
 * so Android EAS can drop CPU frequency and enter idle C-states cleanly. */
static void w64_yield_backoff(void)
{
    static _Thread_local uint64_t tl_last_ns = 0;
    static _Thread_local int tl_streak = 0;
    uint64_t now = w64_now_ns();
    if (now - tl_last_ns < 2000000ull) {
        if (tl_streak < 32) tl_streak++;
    } else {
        tl_streak = 0;
    }
    tl_last_ns = now;
    if (tl_streak < 4) {
        sched_yield();
    } else {
        struct timespec ts = { 0, (tl_streak < 16) ? 100000L : 300000L };
        nanosleep(&ts, NULL);
    }
}
static void Sleep_(CPU *c)
{
    uint32_t ms = AU(0);
    if (ms == INFINITE_) for (;;) sleep(1000);
    else if (ms == 0) w64_yield_backoff();
    else { struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000L }; nanosleep(&ts, NULL); }
    RETV();
}

/* ------------------------------------------------------------------ TLS / FLS */
static int g_tls_used[1088];
static pthread_mutex_t g_tls_mu = PTHREAD_MUTEX_INITIALIZER;
static uint64_t tls_slot_addr(uint32_t i)
{
    uint64_t teb = (uint64_t)(uintptr_t)w64_teb;
    if (i < 64) return teb + TEB_TLS_SLOTS + 8 * i;
    uint64_t ex = rd64(teb + TEB_TLS_EXP);
    if (!ex) { ex = (uint64_t)(uintptr_t)calloc(1024, 8); wr64(teb + TEB_TLS_EXP, ex); }
    return ex + 8 * (uint64_t)(i - 64);
}
static void TlsAlloc_(CPU *c)
{
    pthread_mutex_lock(&g_tls_mu);
    for (uint32_t i = 0; i < 1088; i++)
        if (!g_tls_used[i]) { g_tls_used[i] = 1; pthread_mutex_unlock(&g_tls_mu); RET(i); }
    pthread_mutex_unlock(&g_tls_mu);
    RET(0xFFFFFFFFu);
}
static void TlsFree_(CPU *c) { uint32_t i = AU(0); if (i < 1088) g_tls_used[i] = 0; RET(1); }
static void TlsGetValue_(CPU *c) { uint32_t i = AU(0); w64_set_last_error(0); RET(i < 1088 ? rd64(tls_slot_addr(i)) : 0); }
static void TlsSetValue_(CPU *c) { uint32_t i = AU(0); if (i >= 1088) RET(0); wr64(tls_slot_addr(i), A(1)); RET(1); }

static void FlsAlloc_(CPU *c)
{
    pthread_mutex_lock(&g_fls_mu);
    for (uint32_t i = 1; i < FLS_MAX; i++)
        if (!g_fls_used[i]) { g_fls_used[i] = 1; g_fls_cb[i] = A(0); pthread_mutex_unlock(&g_fls_mu); RET(i); }
    pthread_mutex_unlock(&g_fls_mu);
    RET(0xFFFFFFFFu);
}
static void FlsFree_(CPU *c) { uint32_t i = AU(0); if (i < FLS_MAX) { g_fls_used[i] = 0; g_fls_cb[i] = 0; } RET(1); }
static void FlsGetValue_(CPU *c) { uint32_t i = AU(0); RET(i < FLS_MAX ? t_fls[i] : 0); }
static void FlsSetValue_(CPU *c) { uint32_t i = AU(0); if (i >= FLS_MAX) RET(0); t_fls[i] = A(1); RET(1); }

/* ------------------------------------------------------------------ SList (global lock is enough) */
static pthread_mutex_t g_sl_mu = PTHREAD_MUTEX_INITIALIZER;
static void InitializeSListHead_(CPU *c) { memset(AP(0), 0, 16); RETV(); }
static void InterlockedPushEntrySList_(CPU *c)
{
    pthread_mutex_lock(&g_sl_mu);
    uint64_t head = A(0), e = A(1), old = rd64(head);
    wr64(e, old);
    wr64(head, e);
    wr16(head + 8, (uint16_t)(rd16(head + 8) + 1));
    pthread_mutex_unlock(&g_sl_mu);
    RET(old);
}

static void InterlockedPopEntrySList_(CPU *c)
{
    pthread_mutex_lock(&g_sl_mu);
    uint64_t head = A(0), e = rd64(head);
    if (e) { wr64(head, rd64(e)); wr16(head + 8, (uint16_t)(rd16(head + 8) - 1)); }
    pthread_mutex_unlock(&g_sl_mu);
    RET(e);
}
static void InterlockedFlushSList_(CPU *c)
{
    pthread_mutex_lock(&g_sl_mu);
    uint64_t head = A(0), e = rd64(head);
    wr64(head, 0); wr16(head + 8, 0);
    pthread_mutex_unlock(&g_sl_mu);
    RET(e);
}
static void QueryDepthSList_(CPU *c) { RET(rd16(A(0) + 8)); }

/* ------------------------------------------------------------------ more waiting */
static void SleepEx_(CPU *c) { uint32_t ms = AU(0); if (ms == INFINITE_) for (;;) sleep(1000); if (ms == 0) w64_yield_backoff(); else { struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000L }; nanosleep(&ts, NULL); } RET(0); }
static void SwitchToThread_(CPU *c) { w64_yield_backoff(); RET(1); }
static void WaitForMultipleObjectsEx_(CPU *c)
{
    t_sync_caller = rd64(c->rsp);
    uint32_t n = AU(0);
    uint64_t hs[64];
    if (n > 64) RET(WAIT_FAILED);
    for (uint32_t i = 0; i < n; i++) hs[i] = rd64(A(1) + 8 * i);
    RET(w64_wait_objs((int)n, hs, AI(2) != 0, AU(3)));
}
static void SetEvent_(CPU *c);
static void ReleaseSemaphore_(CPU *c);
static void SignalObjectAndWait_(CPU *c)                  /* (signal, wait, ms, alertable) */
{
    wobj_t *o = wobj(A(0));
    if (!o) { w64_set_last_error(ERROR_INVALID_HANDLE); RET(WAIT_FAILED); }
    {
        if (o->kind == H_SEM) {
            if (!sem_post_fast(o, 1, NULL)) { w64_set_last_error(298); RET(WAIT_FAILED); }
        } else if (o->kind == H_EVENT) {
            event_set_fast(o);
        } else {
            pthread_mutex_lock(&o->mu);
            if (o->kind != H_MUTEX || o->owner != w64_thread_id() || o->rec <= 0) {
                pthread_mutex_unlock(&o->mu); w64_set_last_error(288); RET(WAIT_FAILED);
            }
            if (--o->rec == 0) o->owner = 0;
            wobj_wake_unlock(o, 1, 0);
        }
    }
    uint64_t h = A(1);
    RET(w64_wait_objs(1, &h, 0, AU(2)));
}
static void OpenEventA_(CPU *c) { w64_set_last_error(2); RET(0); }

/* waitable timer = auto/manual event driven by one persistent host thread per timer */
/* Shared single-thread waitable-timer dispatcher (zero per-timer thread leaks, supports high-rate GMS2 frame pacing). */
#define WTIM_MAX 256
typedef struct {
    uint64_t h, due_ns;
    uint32_t period;
    int armed;
} wtim_t;
static wtim_t g_wtims[WTIM_MAX];
static pthread_mutex_t g_wtim_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_wtim_cv;
static int g_wtim_started;

static void wtimer_disarm_handle(uint64_t h)
{
    pthread_mutex_lock(&g_wtim_mu);
    for (int i = 0; i < WTIM_MAX; i++) {
        if (g_wtims[i].h == h) { g_wtims[i].h = 0; g_wtims[i].armed = 0; break; }
    }
    pthread_mutex_unlock(&g_wtim_mu);
}

static void *wtimer_dispatch_main(void *arg)
{
    (void)arg;
    setpriority(PRIO_PROCESS, 0, -12);
    pthread_mutex_lock(&g_wtim_mu);
    for (;;) {
        uint64_t now = w64_now_ns();
        uint64_t earliest = UINT64_MAX;
        uint64_t fire[WTIM_MAX];
        int nfire = 0;
        for (int i = 0; i < WTIM_MAX; i++) {
            wtim_t *t = &g_wtims[i];
            if (!t->armed || !t->h) continue;
            if (t->due_ns <= now) {
                fire[nfire++] = t->h;
                if (t->period) {
                    uint64_t pns = (uint64_t)t->period * 1000000ull;
                    uint64_t next_due = t->due_ns + pns;
                    if (next_due < now) next_due = now + pns;
                    t->due_ns = next_due;
                    if (t->due_ns < earliest) earliest = t->due_ns;
                } else {
                    t->armed = 0;
                }
            } else if (t->due_ns < earliest) {
                earliest = t->due_ns;
            }
        }
        if (nfire > 0) {
            pthread_mutex_unlock(&g_wtim_mu);
            for (int k = 0; k < nfire; k++) {
                wobj_t *o = wobj(fire[k]);
                if (!o) { wtimer_disarm_handle(fire[k]); continue; }
                event_set_fast(o);
            }
            pthread_mutex_lock(&g_wtim_mu);
            continue;
        }
        if (earliest == UINT64_MAX) {
            pthread_cond_wait(&g_wtim_cv, &g_wtim_mu);
        } else {
            struct timespec ts = { (time_t)(earliest / 1000000000ull), (long)(earliest % 1000000000ull) };
            pthread_cond_timedwait(&g_wtim_cv, &g_wtim_mu, &ts);
        }
    }
    return NULL;
}

static void wtimer_ensure_started_locked(void)
{
    if (g_wtim_started) return;
    g_wtim_started = 1;
    pthread_condattr_t ca;
    pthread_condattr_init(&ca);
    pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);
    pthread_cond_init(&g_wtim_cv, &ca);
    pthread_condattr_destroy(&ca);
    pthread_t th;
    pthread_create(&th, NULL, wtimer_dispatch_main, NULL);
    pthread_detach(th);
}

static void create_wtimer(CPU *c, int manual)
{
    wobj_t *o = wobj_alloc(H_EVENT);
    o->manual = manual;
    uint64_t h = w64_handle_new(H_EVENT, o);
    pthread_mutex_lock(&g_wtim_mu);
    wtimer_ensure_started_locked();
    int slot = -1;
    for (int i = 0; i < WTIM_MAX; i++) if (!g_wtims[i].h) { slot = i; break; }
    if (slot < 0) {
        for (int i = 0; i < WTIM_MAX; i++) if (!g_wtims[i].armed) { slot = i; break; }
    }
    if (slot >= 0) { g_wtims[slot].h = h; g_wtims[slot].armed = 0; g_wtims[slot].period = 0; g_wtims[slot].due_ns = 0; }
    pthread_mutex_unlock(&g_wtim_mu);
    RET(h);
}
static void CreateWaitableTimerExW_(CPU *c) { create_wtimer(c, (AU(2) & 1) != 0); }   /* CREATE_WAITABLE_TIMER_MANUAL_RESET */
static void CreateWaitableTimerA_(CPU *c) { create_wtimer(c, AI(1) != 0); }
/* SetWaitableTimer(h, LARGE_INTEGER *due (100 ns, < 0 relative), period ms, apc, arg, resume) */
static void SetWaitableTimer_(CPU *c)
{
    uint64_t h = A(0);
    wobj_t *o = wobj(h);
    if (!o) RET(0);
    int64_t due = (int64_t)rd64(A(1));
    event_reset_fast(o);
    uint64_t now = w64_now_ns(), target;
    if (due < 0) target = now + (uint64_t)(-due) * 100ull;
    else {
        struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
        int64_t ft_now = 116444736000000000ll + (int64_t)ts.tv_sec * 10000000ll + ts.tv_nsec / 100;
        target = now + (due > ft_now ? (uint64_t)(due - ft_now) * 100ull : 0);
    }
    pthread_mutex_lock(&g_wtim_mu);
    wtimer_ensure_started_locked();
    wtim_t *t = NULL;
    for (int i = 0; i < WTIM_MAX; i++) if (g_wtims[i].h == h) { t = &g_wtims[i]; break; }
    if (!t) {
        for (int i = 0; i < WTIM_MAX; i++) if (!g_wtims[i].h || !g_wtims[i].armed) { t = &g_wtims[i]; t->h = h; break; }
    }
    if (t) {
        t->due_ns = target;
        t->period = AU(2);
        t->armed = 1;
        pthread_cond_signal(&g_wtim_cv);
    }
    pthread_mutex_unlock(&g_wtim_mu);
    RET(t ? 1 : 0);
}

/* RegisterWaitForSingleObject(*out, handle, cb, ctx, ms, flags): cb(ctx, timedOut) on a host thread */
typedef struct { uint64_t h, cb, ctx; uint32_t ms, flags; volatile int stop; } rwait_t;
static void *rwait_main(void *arg)
{
    rwait_t *w = arg;
    CPU *c = w64_cpu();
    while (!w->stop) {
        uint32_t r = w64_wait_objs(1, &w->h, 0, w->ms == INFINITE_ ? 100 : w->ms);
        if (w->stop) break;
        if (r == WAIT_TIMEOUT && w->ms == INFINITE_) continue;
        w64_call(c, w->cb, 2, w->ctx, (uint64_t)(r == WAIT_TIMEOUT));
        if (w->flags & 8) break;                          /* WT_EXECUTEONLYONCE */
    }
    return NULL;
}
static void RegisterWaitForSingleObject_(CPU *c)
{
    rwait_t *w = calloc(1, sizeof *w);
    w->h = A(1); w->cb = A(2); w->ctx = A(3); w->ms = AU(4); w->flags = (uint32_t)w64_arg(c, 5);
    pthread_attr_t at; pthread_attr_init(&at); pthread_attr_setstacksize(&at, 64u << 20);
    pthread_t th; pthread_create(&th, &at, rwait_main, w); pthread_detach(th);
    wr64(A(0), (uint64_t)(uintptr_t)w);
    RET(1);
}
static void UnregisterWait_(CPU *c) { rwait_t *w = AP(0); if (w) w->stop = 1; RET(1); }

/* timer queues: CreateTimerQueueTimer(*out, queue, cb, param, due ms, period ms, flags) -> cb(param, TRUE) */
typedef struct { uint64_t cb, prm; uint32_t due, period; volatile int stop; } tqt_t;
static void *tqt_main(void *arg)
{
    tqt_t *t = arg;
    CPU *c = w64_cpu();
    usleep(t->due * 1000u);
    while (!t->stop) {
        w64_call(c, t->cb, 2, t->prm, 1ull);
        if (!t->period) break;
        usleep(t->period * 1000u);
    }
    return NULL;
}
static void CreateTimerQueue_(CPU *c) { RET(0x7E0Eull); }
static void CreateTimerQueueTimer_(CPU *c)
{
    tqt_t *t = calloc(1, sizeof *t);
    t->cb = A(2); t->prm = A(3); t->due = (uint32_t)w64_arg(c, 4); t->period = (uint32_t)w64_arg(c, 5);
    pthread_attr_t at; pthread_attr_init(&at); pthread_attr_setstacksize(&at, 64u << 20);
    pthread_t th; pthread_create(&th, &at, tqt_main, t); pthread_detach(th);
    wr64(A(0), (uint64_t)(uintptr_t)t);
    RET(1);
}
static void ChangeTimerQueueTimer_(CPU *c) { tqt_t *t = AP(1); if (t) t->period = AU(3); RET(1); }
static void DeleteTimerQueueTimer_(CPU *c) { tqt_t *t = AP(1); if (t) t->stop = 1; RET(1); }

static void OpenThread_(CPU *c)                           /* (access, inherit, tid) */
{
    /* Same object CreateThread registered for this tid (a placeholder is
     * registered for a tid not seen yet - e.g. the main thread or a
     * threadpool thread - so repeated opens still share one object, and
     * CreateThread adopts it if the tid is allocated later). */
    if (!AU(2)) { w64_set_last_error(87 /* ERROR_INVALID_PARAMETER */); RET(0); }
    RET(w64_handle_new(H_THREAD, thread_obj_for(AU(2))));
}
static void SetThreadAffinityMask_(CPU *c) { RET(0xFF); }
static void SetThreadErrorMode_(CPU *c) { if (A(1)) wr32(A(1), 0); RET(1); }
static void LocalAlloc_(CPU *c) { RET((uintptr_t)heap_alloc(A(1) ? A(1) : 1, (AU(0) & 0x40) != 0)); }

/* ------------------------------------------------------------------ thread pool work */
typedef struct { uint64_t cb, ctx; int pending; pthread_mutex_t m; pthread_cond_t cv; } tpw_t;
static void *tp_main(void *arg)
{
    tpw_t *w = arg;
    CPU *c = w64_cpu();
    w64_call(c, w->cb, 3, 0ull, w->ctx, (uint64_t)(uintptr_t)w);
    fls_run_callbacks(c);
    w64_thread_detach();
    pthread_mutex_lock(&w->m); w->pending--; pthread_cond_broadcast(&w->cv); pthread_mutex_unlock(&w->m);
    return NULL;
}
static void CreateThreadpoolWork_(CPU *c)
{
    tpw_t *w = calloc(1, sizeof *w);
    w->cb = A(0); w->ctx = A(1);
    pthread_mutex_init(&w->m, NULL); pthread_cond_init(&w->cv, NULL);
    RET((uintptr_t)w);
}
static void SubmitThreadpoolWork_(CPU *c)
{
    tpw_t *w = AP(0);
    pthread_mutex_lock(&w->m); w->pending++; pthread_mutex_unlock(&w->m);
    pthread_t th; pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setstacksize(&at, 64u << 20);
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    pthread_create(&th, &at, tp_main, w);
    RETV();
}
static void WaitForThreadpoolWorkCallbacks_(CPU *c)
{
    tpw_t *w = AP(0);
    pthread_mutex_lock(&w->m); while (w->pending) pthread_cond_wait(&w->cv, &w->m); pthread_mutex_unlock(&w->m);
    RETV();
}
static void CloseThreadpoolWork_(CPU *c) { RETV(); }
static void FreeLibraryWhenCallbackReturns_(CPU *c) { RETV(); }

/* ------------------------------------------------------------------ time */
#define EPOCH_DIFF_100NS 116444736000000000ull
static uint64_t filetime_now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return EPOCH_DIFF_100NS + (uint64_t)ts.tv_sec * 10000000ull + (uint64_t)ts.tv_nsec / 100;
}
/* 10 MHz ticks since process start, offset by one hour like a freshly booted PC.
 * On ARM64, read cntvct_el0 directly with a precomputed cntfrq_el0 mul-shift to
 * avoid a vDSO clock_gettime(CLOCK_MONOTONIC) call and /100 divide on ~6k+ QPC/frame. */
static _Atomic int g_qpc_state; /* 0 = uninit, 1 = cntvct fast path, -1 = clock_gettime fallback */
static uint64_t g_qpc_t0;
static uint64_t g_qpc_mult;     /* ((10_000_000 << 32) / cntfrq_el0) */
static pthread_once_t g_qpc_once = PTHREAD_ONCE_INIT;

static void qpc_init_once(void)
{
#if defined(__aarch64__)
    uint64_t freq = 0, cnt = 0;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(freq));
    if (freq >= 10000000ull) {
        __asm__ volatile("mrs %0, cntvct_el0" : "=r"(cnt));
        g_qpc_t0 = cnt;
        g_qpc_mult = (uint64_t)((((__uint128_t)10000000ull) << 32) / freq);
        atomic_store_explicit(&g_qpc_state, 1, memory_order_release);
        return;
    }
#endif
    g_qpc_t0 = w64_now_ns();
    atomic_store_explicit(&g_qpc_state, -1, memory_order_release);
}

uint64_t w64_qpc(void)
{
    int st = atomic_load_explicit(&g_qpc_state, memory_order_acquire);
    if (__builtin_expect(st == 0, 0)) {
        pthread_once(&g_qpc_once, qpc_init_once);
        st = atomic_load_explicit(&g_qpc_state, memory_order_relaxed);
    }
#if defined(__aarch64__)
    if (__builtin_expect(st > 0, 1)) {
        uint64_t cnt;
        __asm__ volatile("mrs %0, cntvct_el0" : "=r"(cnt));
        uint64_t delta = cnt > g_qpc_t0 ? cnt - g_qpc_t0 : 0;
        return (uint64_t)((((__uint128_t)delta) * g_qpc_mult) >> 32) + 36000000000ull;
    }
#endif
    uint64_t n = w64_now_ns();
    uint64_t d = n > g_qpc_t0 ? n - g_qpc_t0 : 0;
    return d / 100 + 36000000000ull;
}
static void QueryPerformanceCounter_(CPU *c) { wr64(A(0), w64_qpc()); RET(1); }
static void QueryPerformanceFrequency_(CPU *c) { wr64(A(0), 10000000ull); RET(1); }
static void GetTickCount_(CPU *c) { RET((uint32_t)(w64_now_ns() / 1000000ull)); }
static void GetSystemTimeAsFileTime_(CPU *c) { wr64(A(0), filetime_now()); RETV(); }

static void ft_to_st(uint64_t ft, uint64_t st)
{
    time_t t = (time_t)((ft - EPOCH_DIFF_100NS) / 10000000ull);
    struct tm tm;
    gmtime_r(&t, &tm);
    uint16_t v[8] = { (uint16_t)(tm.tm_year + 1900), (uint16_t)(tm.tm_mon + 1), (uint16_t)tm.tm_wday, (uint16_t)tm.tm_mday,
                      (uint16_t)tm.tm_hour, (uint16_t)tm.tm_min, (uint16_t)tm.tm_sec, (uint16_t)((ft / 10000) % 1000) };
    memcpy((void *)(uintptr_t)st, v, 16);
}
static uint64_t st_to_ft(uint64_t st)
{
    uint16_t v[8];
    memcpy(v, (void *)(uintptr_t)st, 16);
    struct tm tm = { 0 };
    tm.tm_year = v[0] - 1900; tm.tm_mon = v[1] - 1; tm.tm_mday = v[3];
    tm.tm_hour = v[4]; tm.tm_min = v[5]; tm.tm_sec = v[6];
    time_t t = timegm(&tm);
    return EPOCH_DIFF_100NS + (uint64_t)t * 10000000ull + (uint64_t)v[7] * 10000ull;
}
static void GetSystemTime_(CPU *c) { ft_to_st(filetime_now(), A(0)); RETV(); }
static void FileTimeToSystemTime_(CPU *c) { ft_to_st(rd64(A(0)), A(1)); RET(1); }
static void SystemTimeToFileTime_(CPU *c) { wr64(A(1), st_to_ft(A(0))); RET(1); }
static void SystemTimeToTzSpecificLocalTime_(CPU *c) { memcpy(AP(2), AP(1), 16); RET(1); }
static void GetTimeZoneInformation_(CPU *c) { memset(AP(0), 0, 172); RET(0); }
static void timeBeginPeriod_(CPU *c) { RET(0); }
static void timeEndPeriod_(CPU *c) { RET(0); }

static const w64_export_t k32_sync_exports[] = {
    { "KERNEL32.dll", "GetProcessHeap", GetProcessHeap_ },
    { "KERNEL32.dll", "HeapCreate", HeapCreate_ },
    { "KERNEL32.dll", "HeapDestroy", HeapDestroy_ },
    { "KERNEL32.dll", "HeapAlloc", HeapAlloc_ },
    { "KERNEL32.dll", "HeapFree", HeapFree_ },
    { "KERNEL32.dll", "HeapReAlloc", HeapReAlloc_ },
    { "KERNEL32.dll", "HeapSize", HeapSize_ },
    { "KERNEL32.dll", "HeapValidate", HeapValidate_ },
    { "KERNEL32.dll", "HeapCompact", HeapCompact_ },
    { "KERNEL32.dll", "GlobalAlloc", GlobalAlloc_ },
    { "KERNEL32.dll", "GlobalFree", GlobalFree_ },
    { "KERNEL32.dll", "GlobalLock", GlobalLock_ },
    { "KERNEL32.dll", "GlobalUnlock", GlobalUnlock_ },
    { "KERNEL32.dll", "GlobalSize", GlobalSize_ },
    { "KERNEL32.dll", "LocalFree", LocalFree_ },
    { "KERNEL32.dll", "VirtualAlloc", VirtualAlloc_ },
    { "KERNEL32.dll", "VirtualFree", VirtualFree_ },
    { "KERNEL32.dll", "InitializeCriticalSection", InitializeCriticalSection_ },
    { "KERNEL32.dll", "InitializeCriticalSectionAndSpinCount", InitializeCriticalSectionAndSpinCount_ },
    { "KERNEL32.dll", "InitializeCriticalSectionEx", InitializeCriticalSectionEx_ },
    { "KERNEL32.dll", "EnterCriticalSection", EnterCriticalSection_ },
    { "KERNEL32.dll", "TryEnterCriticalSection", TryEnterCriticalSection_ },
    { "KERNEL32.dll", "LeaveCriticalSection", LeaveCriticalSection_ },
    { "KERNEL32.dll", "DeleteCriticalSection", DeleteCriticalSection_ },
    { "KERNEL32.dll", "AcquireSRWLockExclusive", AcquireSRWLockExclusive_ },
    { "KERNEL32.dll", "AcquireSRWLockShared", AcquireSRWLockShared_ },
    { "KERNEL32.dll", "ReleaseSRWLockExclusive", ReleaseSRWLockExclusive_ },
    { "KERNEL32.dll", "ReleaseSRWLockShared", ReleaseSRWLockShared_ },
    { "KERNEL32.dll", "TryAcquireSRWLockExclusive", TryAcquireSRWLockExclusive_ },
    { "KERNEL32.dll", "TryAcquireSRWLockShared", TryAcquireSRWLockShared_ },
    { "ntdll.dll", "RtlTryAcquireSRWLockExclusive", TryAcquireSRWLockExclusive_ },
    { "ntdll.dll", "RtlTryAcquireSRWLockShared", TryAcquireSRWLockShared_ },
    { "KERNEL32.dll", "SleepConditionVariableSRW", SleepConditionVariableSRW_ },
    { "KERNEL32.dll", "WakeConditionVariable", WakeConditionVariable_ },
    { "KERNEL32.dll", "WakeAllConditionVariable", WakeAllConditionVariable_ },
    { "KERNEL32.dll", "InitOnceBeginInitialize", InitOnceBeginInitialize_ },
    { "KERNEL32.dll", "InitOnceComplete", InitOnceComplete_ },
    { "KERNEL32.dll", "CreateEventW", CreateEventW_ },
    { "KERNEL32.dll", "CreateEventA", CreateEventW_ },
    { "KERNEL32.dll", "CreateEventExW", CreateEventExW_ },
    { "KERNEL32.dll", "CreateEventExA", CreateEventExW_ },
    { "KERNEL32.dll", "CreateMutexA", CreateMutexW_ },
    { "KERNEL32.dll", "CreateSemaphoreExW", CreateSemaphoreExW_ },
    { "KERNEL32.dll", "SetEvent", SetEvent_ },
    { "KERNEL32.dll", "PulseEvent", PulseEvent_ },
    { "KERNEL32.dll", "ResetEvent", ResetEvent_ },
    { "WS2_32.dll", "WSACreateEvent", WSACreateEvent_k32_ },
    { "WS2_32.dll", "WSACloseEvent", WSACloseEvent_k32_ },
    { "WS2_32.dll", "WSASetEvent", SetEvent_ },
    { "WS2_32.dll", "WSAResetEvent", ResetEvent_ },
    { "WS2_32.dll", "WSAWaitForMultipleEvents", WSAWaitForMultipleEvents_k32_ },
    { "KERNEL32.dll", "CreateMutexW", CreateMutexW_ },
    { "KERNEL32.dll", "ReleaseMutex", ReleaseMutex_ },
    { "KERNEL32.dll", "CreateSemaphoreW", CreateSemaphoreW_ },
    { "KERNEL32.dll", "CreateSemaphoreA", CreateSemaphoreW_ },
    { "KERNEL32.dll", "ReleaseSemaphore", ReleaseSemaphore_ },
    { "KERNEL32.dll", "WaitForSingleObject", WaitForSingleObject_ },
    { "KERNEL32.dll", "WaitForSingleObjectEx", WaitForSingleObjectEx_ },
    { "KERNEL32.dll", "WaitForMultipleObjects", WaitForMultipleObjects_ },
    { "KERNEL32.dll", "CreateThread", CreateThread_ },
    { "KERNEL32.dll", "ExitThread", ExitThread_ },
    { "KERNEL32.dll", "FreeLibraryAndExitThread", FreeLibraryAndExitThread_ },
    { "KERNEL32.dll", "GetExitCodeThread", GetExitCodeThread_ },
    { "KERNEL32.dll", "GetCurrentThread", GetCurrentThread_ },
    { "KERNEL32.dll", "SuspendThread", SuspendThread_ },
    { "KERNEL32.dll", "InterlockedPopEntrySList", InterlockedPopEntrySList_ },
    { "KERNEL32.dll", "InterlockedFlushSList", InterlockedFlushSList_ },
    { "KERNEL32.dll", "QueryDepthSList", QueryDepthSList_ },
    { "KERNEL32.dll", "SleepEx", SleepEx_ },
    { "KERNEL32.dll", "SwitchToThread", SwitchToThread_ },
    { "KERNEL32.dll", "WaitForMultipleObjectsEx", WaitForMultipleObjectsEx_ },
    { "KERNEL32.dll", "SignalObjectAndWait", SignalObjectAndWait_ },
    { "KERNEL32.dll", "OpenEventA", OpenEventA_ },
    { "KERNEL32.dll", "CreateWaitableTimerExW", CreateWaitableTimerExW_ },
    { "KERNEL32.dll", "CreateWaitableTimerA", CreateWaitableTimerA_ },
    { "KERNEL32.dll", "CreateWaitableTimerW", CreateWaitableTimerA_ },
    { "KERNEL32.dll", "SetWaitableTimer", SetWaitableTimer_ },
    { "KERNEL32.dll", "RegisterWaitForSingleObject", RegisterWaitForSingleObject_ },
    { "KERNEL32.dll", "UnregisterWait", UnregisterWait_ },
    { "KERNEL32.dll", "UnregisterWaitEx", UnregisterWait_ },
    { "KERNEL32.dll", "CreateTimerQueue", CreateTimerQueue_ },
    { "KERNEL32.dll", "CreateTimerQueueTimer", CreateTimerQueueTimer_ },
    { "KERNEL32.dll", "ChangeTimerQueueTimer", ChangeTimerQueueTimer_ },
    { "KERNEL32.dll", "DeleteTimerQueueTimer", DeleteTimerQueueTimer_ },
    { "KERNEL32.dll", "OpenThread", OpenThread_ },
    { "KERNEL32.dll", "SetThreadAffinityMask", SetThreadAffinityMask_ },
    { "KERNEL32.dll", "SetThreadErrorMode", SetThreadErrorMode_ },
    { "KERNEL32.dll", "LocalAlloc", LocalAlloc_ },
    { "KERNEL32.dll", "VirtualProtect", VirtualProtect_ },
    { "KERNEL32.dll", "VirtualQuery", VirtualQuery_ },
    { "KERNEL32.dll", "SleepConditionVariableCS", SleepConditionVariableCS_ },
    { "KERNEL32.dll", "InitializeConditionVariable", InitializeConditionVariable_ },
    { "KERNEL32.dll", "InitializeSRWLock", InitializeSRWLock_ },
    { "KERNEL32.dll", "InitOnceExecuteOnce", InitOnceExecuteOnce_ },
    { "KERNEL32.dll", "CreateThreadpoolTimer", CreateThreadpoolTimer_ },
    { "KERNEL32.dll", "SetThreadpoolTimer", SetThreadpoolTimer_ },
    { "KERNEL32.dll", "WaitForThreadpoolTimerCallbacks", WaitForThreadpoolTimerCallbacks_ },
    { "KERNEL32.dll", "CloseThreadpoolTimer", CloseThreadpoolTimer_ },
    { "KERNEL32.dll", "GetTickCount64", GetTickCount64_ },
    { "KERNEL32.dll", "GetCurrentProcessorNumber", GetCurrentProcessorNumber_ },
    { "KERNEL32.dll", "FlushProcessWriteBuffers", FlushProcessWriteBuffers_ },
    { "KERNEL32.dll", "GetCurrentPackageId", GetCurrentPackageId_ },
    { "KERNEL32.dll", "CreateSymbolicLinkW", CreateSymbolicLinkW_ },
    { "KERNEL32.dll", "WaitOnAddress", WaitOnAddress_ },
    { "KERNEL32.dll", "WakeByAddressSingle", WakeByAddressSingle_ },
    { "KERNEL32.dll", "WakeByAddressAll", WakeByAddressAll_ },
    { "KERNEL32.dll", "ResumeThread", ResumeThread_ },
    { "KERNEL32.dll", "GetThreadContext", GetThreadContext_ },
    { "KERNEL32.dll", "GetThreadId", GetThreadId_ },
    { "KERNEL32.dll", "DuplicateHandle", DuplicateHandle_ },
    { "KERNEL32.dll", "GetCurrentThreadId", GetCurrentThreadId_ },
    { "KERNEL32.dll", "GetCurrentProcess", GetCurrentProcess_ },
    { "KERNEL32.dll", "GetCurrentProcessId", GetCurrentProcessId_ },
    { "KERNEL32.dll", "SetThreadPriority", SetThreadPriority_ },
    { "KERNEL32.dll", "Sleep", Sleep_ },
    { "KERNEL32.dll", "TlsAlloc", TlsAlloc_ },
    { "KERNEL32.dll", "TlsFree", TlsFree_ },
    { "KERNEL32.dll", "TlsGetValue", TlsGetValue_ },
    { "KERNEL32.dll", "TlsSetValue", TlsSetValue_ },
    { "KERNEL32.dll", "FlsAlloc", FlsAlloc_ },
    { "KERNEL32.dll", "FlsFree", FlsFree_ },
    { "KERNEL32.dll", "FlsGetValue", FlsGetValue_ },
    { "KERNEL32.dll", "FlsSetValue", FlsSetValue_ },
    { "KERNEL32.dll", "InitializeSListHead", InitializeSListHead_ },
    { "KERNEL32.dll", "InterlockedPushEntrySList", InterlockedPushEntrySList_ },
    { "KERNEL32.dll", "CreateThreadpoolWork", CreateThreadpoolWork_ },
    { "KERNEL32.dll", "SubmitThreadpoolWork", SubmitThreadpoolWork_ },
    { "KERNEL32.dll", "WaitForThreadpoolWorkCallbacks", WaitForThreadpoolWorkCallbacks_ },
    { "KERNEL32.dll", "CloseThreadpoolWork", CloseThreadpoolWork_ },
    { "KERNEL32.dll", "FreeLibraryWhenCallbackReturns", FreeLibraryWhenCallbackReturns_ },
    { "KERNEL32.dll", "QueryPerformanceCounter", QueryPerformanceCounter_ },
    { "KERNEL32.dll", "QueryPerformanceFrequency", QueryPerformanceFrequency_ },
    { "KERNEL32.dll", "GetTickCount", GetTickCount_ },
    { "KERNEL32.dll", "GetSystemTimeAsFileTime", GetSystemTimeAsFileTime_ },
    { "KERNEL32.dll", "GetSystemTimePreciseAsFileTime", GetSystemTimeAsFileTime_ },
    { "KERNEL32.dll", "GetSystemTime", GetSystemTime_ },
    { "KERNEL32.dll", "FileTimeToSystemTime", FileTimeToSystemTime_ },
    { "KERNEL32.dll", "SystemTimeToFileTime", SystemTimeToFileTime_ },
    { "KERNEL32.dll", "SystemTimeToTzSpecificLocalTime", SystemTimeToTzSpecificLocalTime_ },
    { "KERNEL32.dll", "GetTimeZoneInformation", GetTimeZoneInformation_ },
    { "WINMM.dll", "timeBeginPeriod", timeBeginPeriod_ },
    { "WINMM.dll", "timeEndPeriod", timeEndPeriod_ },
    { 0 }
};

__attribute__((constructor)) static void k32_sync_init(void) { w64_register(k32_sync_exports); }
