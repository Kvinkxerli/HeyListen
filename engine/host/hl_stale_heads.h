// Copyright (C) 2026 Sacrappy

/* (CRASH3, CRASH1) Which big guest heap blocks the game has freed, for the back end's bare storage entries (gpu/vk/vk_draw.cpp: a table
   entry that is a bare pointer the program writes through). OoT's culling tables keep the pointer of a GPU buffer the module system's
   destroy path freed (f_80a30a00 -> f_8093f... -> the heap's free); a loader then allocates small CPU objects over the freed memory,
   and every later pass that binds the stale entry wrote GPU words over their headers and fields: the v0.4.3 module-system crash
   family (issue 55). The heap's entry gates (host/hl_trace.c) tell this table each allocation of HL_STALE_BIG bytes or more and each
   free by the block's start; the back end asks before binding a bare written entry, and leaves unbound one whose pointer starts a
   block the game freed, until a block of HL_STALE_BIG bytes or more is allocated at that address again.
   Two tables hear the same calls:
   - the exact one (the default; HL_STALE_EXACT): one 16-bit word per 4 KB page of the guest window, in 32 KB leaves made on first
     use. A block of 4 KB or more is the only one that can start in its page, so the page holds its start (in 16-byte units), live
     or freed. Nothing is lost to a collision: a freed start stays freed until a big block is allocated at it again (CRASH1: the
     first table below lost the freed mark whenever another big block took its slot, and a stale pointer was then told live);
   - the direct-mapped one, v0.4.4's (RX_VK_STALE_HEAD_EXACT=0): HL_STALE_SLOTS words (the block's start and its state packed; a
     start whose slot another took is told as live).
   Header only, so tests/stale_heads_test.c runs it with no game. */
#ifndef HL_STALE_HEADS_H
#define HL_STALE_HEADS_H
#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>

enum { HL_STALE_SLOTS = 1 << 17, HL_STALE_BIG = 0x1000 };
enum { HL_STALE_LEAF_BITS = 14, HL_STALE_LEAVES = 1 << 11 };   /* (16 K pages = 64 MB of the guest window a leaf; 2048 leaves: 128 GB) */
#define HL_STALE_FREED 1ull   /* (the low bit: block starts are 16-aligned) */
/* (an exact entry: bits 0-7 the start's 16-byte unit in its page, bit 8 a block is listed, bit 9 it was freed) */
enum { HL_STALE_E_LISTED = 0x100, HL_STALE_E_FREED = 0x200, HL_STALE_E_OFF = 0xff };

typedef struct {
    _Atomic uint64_t slot[HL_STALE_SLOTS];   /* the block's start | HL_STALE_FREED when it was freed (0: empty) */
    _Atomic(_Atomic uint16_t *) leaf[HL_STALE_LEAVES];
    _Atomic uint64_t listed, freed, revived;   /* (for the log) slots filled, big blocks freed, freed starts allocated big again */
    _Atomic uint64_t unbound;                  /* (for the log) bindings the back end was told to leave unbound */
    _Atomic uint64_t kept;                     /* (for the log) big blocks not listed in the exact table: a freed start in their page was kept */
    int old;                                   /* 1: judged by the direct-mapped table (RX_VK_STALE_HEAD_EXACT=0) */
    int fixed;                                 /* 1: the leaves were all made by hl_stale_prealloc: no leaf is made in a gate */
} HlStaleHeads;

static inline uint32_t hl_stale_index(uint64_t block) {
    return (uint32_t)(((block >> 4) * 0x9E3779B97F4A7C15ull) >> 40) & (HL_STALE_SLOTS - 1);
}

/* the exact table's entry of the page of `block`; make: its leaf made when it is not there (NULL: no room, or beyond the window) */
static inline _Atomic uint16_t *hl_stale_entry(HlStaleHeads *t, uint64_t block, int make) {
    const uint64_t page = block >> 12, li = page >> HL_STALE_LEAF_BITS;
    if (li >= HL_STALE_LEAVES) return NULL;
    _Atomic uint16_t *leaf = atomic_load_explicit(&t->leaf[li], memory_order_acquire);
    if (!leaf) {
        if (!make || t->fixed) return NULL;
        _Atomic uint16_t *fresh = (_Atomic uint16_t *)calloc((size_t)1 << HL_STALE_LEAF_BITS, sizeof(uint16_t));
        if (!fresh) return NULL;
        _Atomic uint16_t *none = NULL;
        if (atomic_compare_exchange_strong_explicit(&t->leaf[li], &none, fresh, memory_order_acq_rel, memory_order_acquire)) leaf = fresh;
        else free(fresh), leaf = none;
    }
    return &leaf[page & (((uint64_t)1 << HL_STALE_LEAF_BITS) - 1)];
}

/* The leaves of the pages [first_page, first_page + pages) made now, in one block, and none made later (CRASH2: the gates of the heaps
   run on the game's threads, under the game's locks and the virtual cores; a calloc in one of them, a host heap's lock taken from there,
   held the core of a worker for seconds in a run of the exact table and the loading never ended). A page outside the range is not
   judged: its block is told live. 1 when made */
static inline int hl_stale_prealloc(HlStaleHeads *t, uint64_t first_page, uint64_t pages) {
    const uint64_t l0 = first_page >> HL_STALE_LEAF_BITS, l1 = (first_page + pages - 1) >> HL_STALE_LEAF_BITS;
    if (l1 >= HL_STALE_LEAVES) return 0;
    const size_t leaf_bytes = ((size_t)1 << HL_STALE_LEAF_BITS) * sizeof(uint16_t);
    _Atomic uint16_t *all = (_Atomic uint16_t *)calloc((size_t)(l1 - l0 + 1), leaf_bytes);
    if (!all) return 0;
    for (uint64_t l = l0; l <= l1; l++)
        atomic_store_explicit(&t->leaf[l], all + (l - l0) * (leaf_bytes / sizeof(uint16_t)), memory_order_release);
    t->fixed = 1;
    return 1;
}

/* An allocation of `size` bytes at `block`: a big one is listed live (a freed one at the same start, live again) */
static inline void hl_stale_alloc(HlStaleHeads *t, uint64_t block, uint64_t size) {
    if (!block || (block & 15) || size < HL_STALE_BIG) return;
    const uint64_t was = atomic_exchange_explicit(&t->slot[hl_stale_index(block)], block, memory_order_acq_rel);
    if (!was) atomic_fetch_add_explicit(&t->listed, 1, memory_order_relaxed);
    else if (was == (block | HL_STALE_FREED)) atomic_fetch_add_explicit(&t->revived, 1, memory_order_relaxed);
    _Atomic uint16_t *e = hl_stale_entry(t, block, 1);
    if (!e) return;
    const uint16_t mine = (uint16_t)(HL_STALE_E_LISTED | ((block >> 4) & HL_STALE_E_OFF));
    uint16_t w = atomic_load_explicit(e, memory_order_acquire);
    for (;;) {
        /* (another start in this page, freed: kept, the new block is told live as a block never listed; a live one was freed
           unseen: the new block takes the entry) */
        if ((w & HL_STALE_E_LISTED) && (w & HL_STALE_E_OFF) != (mine & HL_STALE_E_OFF) && (w & HL_STALE_E_FREED)) {
            atomic_fetch_add_explicit(&t->kept, 1, memory_order_relaxed);
            return;
        }
        if (atomic_compare_exchange_weak_explicit(e, &w, mine, memory_order_acq_rel, memory_order_acquire)) return;
    }
}

/* A free of the block at `block`: a listed big block becomes freed (a small one, or one whose slot was taken: nothing) */
static inline void hl_stale_free(HlStaleHeads *t, uint64_t block) {
    if (!block || (block & 15)) return;
    _Atomic uint64_t *s = &t->slot[hl_stale_index(block)];
    uint64_t w = block;
    if (atomic_compare_exchange_strong_explicit(s, &w, block | HL_STALE_FREED, memory_order_acq_rel, memory_order_relaxed))
        atomic_fetch_add_explicit(&t->freed, 1, memory_order_relaxed);
    _Atomic uint16_t *e = hl_stale_entry(t, block, 0);
    if (!e) return;
    const uint16_t off = (uint16_t)((block >> 4) & HL_STALE_E_OFF);
    uint16_t v = atomic_load_explicit(e, memory_order_acquire);
    while ((v & HL_STALE_E_LISTED) && (v & HL_STALE_E_OFF) == off && !(v & HL_STALE_E_FREED))
        if (atomic_compare_exchange_weak_explicit(e, &v, (uint16_t)(v | HL_STALE_E_FREED), memory_order_acq_rel, memory_order_acquire)) break;
}

/* what each table says (no count): 1 when `guest` is the start of a big block the game freed and no big block was allocated there since */
static inline int hl_stale_freed_old(HlStaleHeads *t, uint64_t guest) {
    if (!guest || (guest & 15)) return 0;
    return atomic_load_explicit(&t->slot[hl_stale_index(guest)], memory_order_acquire) == (guest | HL_STALE_FREED);
}
static inline int hl_stale_freed_exact(HlStaleHeads *t, uint64_t guest) {
    if (!guest || (guest & 15)) return 0;
    const _Atomic uint16_t *e = hl_stale_entry(t, guest, 0);
    if (!e) return 0;
    const uint16_t v = atomic_load_explicit((_Atomic uint16_t *)e, memory_order_acquire);
    return (v & HL_STALE_E_LISTED) && (v & HL_STALE_E_FREED) && (v & HL_STALE_E_OFF) == ((guest >> 4) & HL_STALE_E_OFF);
}

/* 1 when `guest` is the start of a big block the game freed and no big block was allocated there since (the table in use) */
static inline int hl_stale_freed(HlStaleHeads *t, uint64_t guest) {
    if (!(t->old ? hl_stale_freed_old(t, guest) : hl_stale_freed_exact(t, guest))) return 0;
    atomic_fetch_add_explicit(&t->unbound, 1, memory_order_relaxed);
    return 1;
}

#endif
