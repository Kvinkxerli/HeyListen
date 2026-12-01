// Copyright (C) 2026 Sacrappy

/* Game-free test of the big heap blocks' tables (host/hl_stale_heads.h; tests/test_stale_heads.py builds it): the case of the
   v0.4.3 module-system crash (a 0x8000 culling buffer freed, a 0x90 CPU object allocated over it, the stale pointer judged), a
   buffer allocated again at the same start, small blocks, and the collision that made the direct-mapped table (v0.4.4's) tell a
   freed start live: the exact table keeps it freed. Exits non-zero on a failure. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "hl_stale_heads.h"

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); putchar('\n'); } } while (0)

static HlStaleHeads t;

/* the case of the crash, for the table in use (old: the direct-mapped one) */
static void crash_case(int old) {
    t.old = old;
    const uint64_t buf = 0x117e70a000;
    CHECK(!hl_stale_freed(&t, buf), "an unknown start is live");
    hl_stale_alloc(&t, buf, 0x8000);
    CHECK(!hl_stale_freed(&t, buf), "a live buffer");
    hl_stale_free(&t, buf);
    CHECK(hl_stale_freed(&t, buf), "the buffer freed by the destroy path");
    hl_stale_alloc(&t, buf + 0x10, 0x90);   /* (the loader's object over it, its header at the buffer's start) */
    CHECK(hl_stale_freed(&t, buf), "a small block over it leaves it freed");
    hl_stale_alloc(&t, buf, 0x90);
    CHECK(hl_stale_freed(&t, buf), "a small block at the same start leaves it freed");
    hl_stale_alloc(&t, buf, 0x8000);
    CHECK(!hl_stale_freed(&t, buf), "a buffer allocated again at the start revives it");
    /* a small block freed: nothing listed; an unaligned pointer: never judged */
    hl_stale_alloc(&t, 0x2000, 0x100);
    hl_stale_free(&t, 0x2000);
    CHECK(!hl_stale_freed(&t, 0x2000), "a small block is not listed");
    CHECK(!hl_stale_freed(&t, buf + 8), "an unaligned pointer");
    /* a pointer inside a freed block (not its start): not judged (the guard's known limit) */
    hl_stale_alloc(&t, 0x5000000, 0x10000);
    hl_stale_free(&t, 0x5000000);
    CHECK(hl_stale_freed(&t, 0x5000000) && !hl_stale_freed(&t, 0x5000100), "only the start");
    hl_stale_free(&t, 0x5000000);
    hl_stale_free(&t, buf);
}

int main(void) {
    crash_case(1);
    CHECK(t.unbound == 4, "four bindings refused: %llu", (unsigned long long)t.unbound);
    CHECK(t.revived == 1, "one revived: %llu", (unsigned long long)t.revived);
    memset(&t, 0, sizeof t);
    crash_case(0);
    CHECK(t.unbound == 4, "four bindings refused: %llu", (unsigned long long)t.unbound);

    /* the direct-mapped table: another block taking the slot makes the freed start live (as before the guard); the exact one: it stays freed */
    memset(&t, 0, sizeof t);
    const uint64_t a = 0x5000000;
    uint64_t other = 0;
    for (uint64_t x = a + 0x10; x < a + 0x10 + (1ull << 30) && !other; x += 16)
        if (hl_stale_index(x) == hl_stale_index(a)) other = x;
    CHECK(other, "a colliding start");
    hl_stale_alloc(&t, a, 0x10000);
    hl_stale_free(&t, a);
    hl_stale_alloc(&t, other, 0x1000);
    CHECK(hl_stale_freed_exact(&t, a), "the exact table keeps the freed start after another block took the slot");
    CHECK(!hl_stale_freed_old(&t, a), "the direct-mapped table lost it (the miss CRASH1 found)");
    CHECK(!hl_stale_freed_exact(&t, other) && !hl_stale_freed_old(&t, other), "the other block is live");
    hl_stale_free(&t, other);
    CHECK(hl_stale_freed_exact(&t, other), "the other block freed");
    CHECK(hl_stale_freed_exact(&t, a), "the first stays freed");

    /* a block freed while another block took its slot: the old table never hears of the free; the exact one does */
    memset(&t, 0, sizeof t);
    hl_stale_alloc(&t, a, 0x10000);
    hl_stale_alloc(&t, other, 0x1000);   /* (takes a's slot) */
    hl_stale_free(&t, a);
    CHECK(hl_stale_freed_exact(&t, a) && !hl_stale_freed_old(&t, a), "a free whose slot another took: exact only");

    /* two big blocks cannot both start in one page unless the first was freed: a freed start is kept, a live one is replaced */
    memset(&t, 0, sizeof t);
    hl_stale_alloc(&t, 0x30000000, 0x10000);
    hl_stale_free(&t, 0x30000000);
    hl_stale_alloc(&t, 0x30000800, 0x1000);   /* (in the freed block's page, at another start) */
    CHECK(hl_stale_freed_exact(&t, 0x30000000) && !hl_stale_freed_exact(&t, 0x30000800) && t.kept == 1, "the freed start in the page is kept");
    hl_stale_free(&t, 0x30000800);
    CHECK(hl_stale_freed_exact(&t, 0x30000000), "still freed");
    hl_stale_alloc(&t, 0x30000000, 0x10000);
    CHECK(!hl_stale_freed_exact(&t, 0x30000000), "allocated again: live");
    hl_stale_alloc(&t, 0x30000800, 0x1000);   /* (a live start replaced: the first was freed unseen) */
    CHECK(!hl_stale_freed_exact(&t, 0x30000000) && !hl_stale_freed_exact(&t, 0x30000800), "a live entry replaced");

    /* beyond the window: never judged */
    CHECK(!hl_stale_freed_exact(&t, 0x1000000000000ull), "an address beyond the window");
    hl_stale_alloc(&t, 0x1000000000000ull, 0x2000);
    hl_stale_free(&t, 0x1000000000000ull);
    CHECK(!hl_stale_freed_exact(&t, 0x1000000000000ull), "an address beyond the window is not listed");
    /* leaves made before any gate (CRASH2): a range made at once, no leaf made later, a block outside it never judged */
    {
        static HlStaleHeads f;
        CHECK(hl_stale_prealloc(&f, 0x1000000000ull >> 12, 8ull << 18), "the leaves of an 8 GB range are made");
        const uint64_t in = 0x1004137000ull, out = 0x30000000ull;
        hl_stale_alloc(&f, in, 0x8000);
        hl_stale_free(&f, in);
        CHECK(hl_stale_freed_exact(&f, in), "a freed start in the range is kept");
        hl_stale_alloc(&f, in, 0x8000);
        CHECK(!hl_stale_freed_exact(&f, in), "allocated again in the range: live");
        hl_stale_alloc(&f, out, 0x8000);
        hl_stale_free(&f, out);
        CHECK(!hl_stale_freed_exact(&f, out) && !atomic_load(&f.leaf[out >> 26]), "outside the range: no leaf made, never judged");
    }
    if (failures) {
        printf("stale_heads_test: %d failures\n", failures);
        return 1;
    }
    puts("stale heads: ok");
    return 0;
}
