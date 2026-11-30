// Copyright (C) 2026 Sacrappy

/* The First person option's search for Navi (host/hos_main.c: fp_rd, fp_set_materials_on, fp_navi_try, fp_navi_search, cut out
   by tests/test_fp_navi.py) over a fake guest: a heap and a main window the size of the real ones. Every guest read goes
   through the stubs below; one outside the two ranges is counted and answers 0. A fake Link, look-alike traps (one for each
   pointer a guessed object is followed through) and one real-looking Navi: the traps are skipped with no read outside,
   Navi is found, and the model look-ups of one search are bounded. */
#define _CRT_SECURE_NO_WARNINGS
#include <math.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define HOS_HEAP_BASE 0x1000000000ULL
#define MAIN_LO 0x80020000ULL
#define MAIN_HI 0x85020000ULL
typedef struct Ctx { uint64_t x[32]; } Ctx;
typedef void (*A64Fn)(Ctx *);
uint64_t hos_heap_size = 0x100000;
static uint8_t *heap, *mainmem;
static int outside, calls;
static uint64_t log_found;

static uint8_t *at(uint64_t a, uint64_t n) {
    if (a >= HOS_HEAP_BASE && a + n <= HOS_HEAP_BASE + hos_heap_size) return heap + (a - HOS_HEAP_BASE);
    if (a >= MAIN_LO && a + n <= MAIN_HI) return mainmem + (a - MAIN_LO);
    outside++;
    fprintf(stderr, "  read outside the fake ranges: %#llx (%llu bytes)\n", (unsigned long long)a, (unsigned long long)n);
    return NULL;
}
static uint64_t recomp_load64(Ctx *c, uint64_t a) { uint8_t *p = at(a, 8); uint64_t v = 0; (void)c; if (p) memcpy(&v, p, 8); return v; }
static float oot_load_float(Ctx *c, uint64_t a) { uint8_t *p = at(a, 4); float v = 0; (void)c; if (p) memcpy(&v, p, 4); return v; }
static void recomp_store8_sp(Ctx *c, uint64_t a, uint8_t v) { uint8_t *p = at(a, 1); (void)c; if (p) *p = v; }
static void recomp_store64_sp(Ctx *c, uint64_t a, uint64_t v) { uint8_t *p = at(a, 8); (void)c; if (p) memcpy(p, &v, 8); }
static void hos_log(const char *fmt, ...) {
    va_list ap;
    char line[300];
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    if (!strncmp(line, "first person: Navi is ", 22)) log_found = strtoull(line + 22, NULL, 16);
}
#define FN_INDEX 0x80100000ULL   /* the model's look-up of a material by name (vtable +208) */
#define FN_SET 0x80100100ULL     /* its set-visible (vtable +456) */
static uint64_t navi_model;
static void fake_index(Ctx *c) {   /* (x0 the model, x1 a pointer to the name's pointer): 0 for Mt_Wings on Navi's model */
    calls++;
    const uint64_t name = recomp_load64(c, c->x[1]);
    char s[16] = {0};
    for (int i = 0; i < 15; i++) {
        const uint8_t *p = at(name + i, 1);
        s[i] = p ? (char)*p : 0;
    }
    c->x[0] = (c->x[0] == navi_model && !strcmp(s, "Mt_Wings")) ? 0 : 0x80000000u;
}
static void fake_set(Ctx *c) { (void)c; }
static A64Fn a64_lookup(uint64_t fn) { return fn == FN_INDEX ? fake_index : fn == FN_SET ? fake_set : NULL; }
static volatile float fp_link[3];
static const char *const kNaviWings[] = {"Mt_Wings"};
static volatile uint64_t fp_navi_vt, fp_navi_found;

/* (the call bridge the guest call is made on: host/hl_guest.h, tested alone by tests/hl_guest_test.c; its memory is not used here)
   but its macros must exist) */
static unsigned char fp_bridge_mem[16];   /* (never read or written here: hl_game_ok below answers no; a real address, because GCC refuses
                                             a null pointer handed to memcpy even on a path that is never taken) */
#define A64_PTR(a) ((void *)fp_bridge_mem)
#define A64_MARK(a, n) ((void)0)
static int hos_mem_region(uint64_t a, uint64_t n) { (void)a; (void)n; return 0; }
#include "hl_guest.h"
#include "fp_navi_cut.inc"

static void w64(uint64_t a, uint64_t v) { memcpy(at(a, 8), &v, 8); }
static void wf(uint64_t a, float v) { memcpy(at(a, 4), &v, 4); }
#define VT_ACTOR 0x80200000ULL
#define VT_COMP 0x80210000ULL
#define VT_MODEL 0x80220000ULL
#define GETTER 0x80230000ULL
#define H(off) (HOS_HEAP_BASE + (off))
static int in_heap(uint64_t a) { return a >= HOS_HEAP_BASE && a + 8 <= HOS_HEAP_BASE + hos_heap_size; }
/* an actor of Link's class at heap offset o, 1 m from him; its model list is built as far as the given pointers are inside */
static void actor(uint64_t o, uint64_t slots, uint64_t slot, uint64_t model, uint64_t model_vt) {
    w64(H(o), VT_ACTOR);
    w64(H(o + 624), H(o + 0x400));         /* components */
    w64(H(o + 0x400 + 8), H(o + 0x500));   /* the model component */
    w64(H(o + 0x500), VT_COMP);
    w64(H(o + 0x500 + 24), H(o + 0x600));  /* the holder */
    w64(H(o + 0x600 + 40), slots);
    wf(H(o + 796), 1.0f), wf(H(o + 800), 0), wf(H(o + 804), 0);
    if (in_heap(slots)) w64(slots, slot);
    if (in_heap(slot)) w64(slot, model);
    if (in_heap(model)) w64(model, model_vt);
}
static int checks;
static void check(int ok, const char *what) {
    if (!ok) {
        fprintf(stderr, "FAIL: %s\n", what);
        exit(1);
    }
    checks++;
}
int main(void) {
    heap = calloc(1, hos_heap_size);
    mainmem = calloc(1, MAIN_HI - MAIN_LO);
    Ctx c;
    memset(&c, 0, sizeof c);
    c.x[31] = H(0xe0000);
    w64(VT_COMP + 248, GETTER);
    w64(0x84cd9d58ULL, GETTER);
    w64(VT_MODEL + 208, FN_INDEX), w64(VT_MODEL + 456, FN_SET);
    const uint64_t link = H(0x1000), components = H(0x10000);
    w64(link, VT_ACTOR);
    w64(link + 624, components);
    w64(components + 8, H(0x11000));
    w64(H(0x11000), VT_COMP);
    /* traps: each within 5 m of Link and of Link's class, each with one bad pointer in its model list */
    actor(0x20000, 0xfffffffff00ULL, 0, 0, 0);                         /* the model list's pointer outside */
    actor(0x21000, H(0x22000), 0xfffffffff00ULL, 0, 0);                /* a slot outside */
    actor(0x23000, H(0x24000), H(0x24100), 0xfffffffff00ULL, 0);       /* a model outside */
    actor(0x25000, H(0x26000), H(0x26100), H(0x26200), MAIN_HI - 0x40);   /* a model's vtable so near the end of main that +208 is past it */
    actor(0x27000, H(0xfffc0), 0, 0, 0);                               /* a model list the heap's end cuts */
    actor(0x29000, 0x1234, 0, 0, 0);                                   /* a model list that is nowhere */
    actor(0x2a000, H(0x2a800), H(0x2a900), H(0x2aa00), VT_MODEL);      /* a look-alike whose model has no wings: one look-up */
    /* Navi */
    navi_model = H(0x2c200);
    actor(0x2c000, H(0x2c800), H(0x2c900), navi_model, VT_MODEL);
    /* Link's own words: the traps first, then a word that is no pointer at all */
    const uint64_t list[] = {0x20000, 0x21000, 0x23000, 0x25000, 0x27000, 0x29000, 0x2a000, 0x2c000};
    for (unsigned i = 0; i < sizeof list / sizeof list[0]; i++) w64(link + 0x100 + 8 * i, H(list[i]));
    w64(link + 0x180, 0xfffffffff00ULL);
    fp_navi_search(&c, link, components);
    check(outside == 0, "no read outside the fake ranges");
    check(fp_navi_found == H(0x2c000) && log_found == H(0x2c000), "Navi is found");
    check(calls == 2, "only the two objects with a whole model list reached the guest's look-up");
    /* without Navi: nothing found, nothing read outside */
    fp_navi_found = 0, log_found = 0, calls = 0;
    w64(link + 0x100 + 8 * 7, 0);
    fp_navi_search(&c, link, components);
    check(outside == 0 && !fp_navi_found && calls == 1, "no Navi: not found, still no read outside");
    /* the cost: sixty more look-alikes, a bounded number of look-ups */
    for (int i = 0; i < 60; i++) {
        const uint64_t o = 0x30000 + 0x800 * (uint64_t)i;
        actor(o, H(o + 0x700), H(o + 0x780), H(o + 0x7c0), VT_MODEL);
        w64(link + 0x300 + 8 * (uint64_t)i, H(o));
    }
    calls = 0;
    fp_navi_search(&c, link, components);
    check(outside == 0 && !fp_navi_found, "sixty look-alikes: not found, no read outside");
    /* (the traps' own look-ups, which do not reach the guest's index, count against the same bound) */
    check(calls <= kNaviLookups && calls >= kNaviLookups - 10, "the model look-ups of one search are bounded (61 candidates, 48 looked up)");
    printf("checks: %d\n", checks);
    return 0;
}
