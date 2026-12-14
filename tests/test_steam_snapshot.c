/* Host test: gcc -O1 -Wall -Wextra -pthread tests/test_steam_snapshot.c -o /tmp/t && /tmp/t */
#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include "../runtime/src/steam_snapshot.h"

static void tlog(const char *fmt, ...) { va_list ap; va_start(ap, fmt); vprintf(fmt, ap); va_end(ap); putchar('\n'); }
static void put(const char *dir, const char *name, const char *data)
{
    char p[1400]; snprintf(p, sizeof p, "%s/%s", dir, name);
    FILE *f = fopen(p, "wb"); assert(f); fputs(data, f); fclose(f);
}
int main(void)
{
    char dir[] = "/tmp/rs-snapshot-test-XXXXXX";
    assert(mkdtemp(dir));
    put(dir, "save1.dat", "12345");
    put(dir, "profile.dat", "xy");
    put(dir, ".hidden", "no");
    char sub[1400]; snprintf(sub, sizeof sub, "%s/76561197960267366", dir); assert(mkdir(sub, 0777) == 0);

    rs_state_t s = RS_STATE_INIT;
    rs_configure(&s, dir, tlog);
    rs_prewarm(&s, "prewarm-test");
    assert(rs_ensure(&s));                       /* waits for the worker, never empty-fake */
    assert(rs_count(&s) == 3);                   /* dot entry excluded, subdir kept (old semantics) */
    rs_entry_t e;
    assert(rs_at(&s, 0, &e) && !strcmp(e.name, "76561197960267366"));  /* sorted, stable index */
    assert(rs_at(&s, 1, &e) && !strcmp(e.name, "profile.dat") && e.size == 2 && e.stat_ok);
    assert(rs_at(&s, 2, &e) && !strcmp(e.name, "save1.dat") && e.size == 5);
    assert(!rs_at(&s, 3, &e) && !rs_at(&s, -1, &e));
    assert(rs_find(&s, "SAVE1.DAT", &e) && e.size == 5 && e.mtime > 0); /* FUSE-style case match */
    assert(!rs_find(&s, "missing.dat", &e));

    /* Mutation through the runtime: dirty kicks the rescan at once, the
     * next read sees the new file (bounded wait, fast local scan). */
    put(dir, "lastauto.dat", "1234567");
    rs_mark_dirty(&s);
    assert(rs_ensure(&s));
    assert(rs_count(&s) == 4 && rs_find(&s, "lastauto.dat", &e) && e.size == 7);

    /* Steam write/delete we performed ourselves: correct in memory now. */
    rs_note_write(&s, "cloud.dat", 99, 123456);
    assert(rs_count(&s) == 5 && rs_find(&s, "cloud.dat", &e) && e.size == 99 && e.mtime == 123456);
    rs_note_write(&s, "cloud.dat", 100, 123457);
    assert(rs_count(&s) == 5 && rs_find(&s, "cloud.dat", &e) && e.size == 100);
    rs_note_delete(&s, "CLOUD.DAT");
    assert(rs_count(&s) == 4 && !rs_find(&s, "cloud.dat", &e));

    /* No snapshot + unopenable dir: ensure fails loudly, no fake empty. */
    rs_state_t bad = RS_STATE_INIT;
    char notdir[1400]; snprintf(notdir, sizeof notdir, "%s/save1.dat/sub", dir);
    rs_configure(&bad, notdir, tlog);
    assert(!rs_ensure(&bad) && rs_count(&bad) == 0);
    puts("steam snapshot: PASS");
    return 0;
}
