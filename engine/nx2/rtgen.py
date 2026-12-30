# Copyright (C) 2026 Sacrappy

"""a64-kit's guest model (rt/a64.h, rt/a64_rt.c) with a 64-bit guest window, written next to the lifted code.

a64-kit maps all guest memory below 4 GB (`A64_MEM + (uint32_t)addr`): its own loader picks every address. MKW
does not fit: a 39-bit address space, ~9.5 GiB of planned memory on the 12 GB layout, 2x 5.7 GiB sparse GPU
regions. With A64_ADDR64 (defined by the generated header) an access is `A64_MEM + addr` over a reservation of the
whole 39-bit space (Eden's fastmem arena, or our own), and lookups of code addresses refuse anything above 4 GB
instead of truncating it (code always lies below: Eden loads it at 0x80000000).

It also adds the interrupt flag and A64_POLL that nx2/poll.py's loop-header polls use.

The changes are text substitutions on the vendored files, each required to match exactly once, so a refreshed
a64-kit that moved these lines fails here loudly instead of silently keeping the 32-bit window.
"""
import os

import kit

POLL_DECL = r"""
/* (nx2/poll.py) loop-header interrupt polls: A64_POLLING builds call a64_poll, the backend's, when c->poll is set */
void a64_poll(Ctx *A64_NOESC c);
#if defined(A64_POLLING)
#define A64_POLL(c) do { if (__builtin_expect(__atomic_load_n(&(c)->poll, __ATOMIC_RELAXED) != 0, 0)) a64_poll(c); } while (0)
#else
#define A64_POLL(c) ((void)0)
#endif"""

ADDR64 = r"""#ifndef A64_ADDR64
#define A64_ADDR64 1   /* (nx2/rtgen.py: 64-bit guest window) */
#endif
#if A64_ADDR64
#define A64_PTR(a) (A64_MEM + (uint64_t)(a))
#define A64_DIRTY_PAGES (1ull << 27)   /* (nx2/rtgen.py) A64_WRITE_TRACK: a mark per 4 KB page of the 512 GB window */
#else
#define A64_DIRTY_PAGES (1ull << 20)
#define A64_PTR(a) (A64_MEM + (uint32_t)(a))
#endif"""

RET_MISMATCH = ("void a64_ret_mismatch(Ctx *A64_NOESC c, uint64_t pc);         "
                "/* RET to something other than the caller (debug builds) */")
THREAD = "    void *thread;               /* the OS layer's thread object */\n} GuestContext;"
LOOKUP = "    uint32_t a = (uint32_t)addr, lo = 0, hi = a64_fn_count;"
# (the soft write watch's table at the window's size, the address masked into it: a stray pointer marks a wrong
# page, never memory past the table)
MARK_NATIVE = r"""extern uint8_t a64_dirty[1u << 20];
/* (Tried 2026-10-21: reading a mark first and writing it only when clear, against cache lines moving between cores:
   game threads +1.1 ms a frame, the code 18 MB bigger. Not kept.) */
#define A64_MARK(a, n) (__atomic_store_n(&a64_dirty[(uint32_t)(a) >> 12], 1, __ATOMIC_RELEASE), \
                        __atomic_store_n(&a64_dirty[(uint32_t)((a) + (n) - 1) >> 12], 1, __ATOMIC_RELEASE))"""
MARK_NATIVE_64 = r"""extern uint8_t a64_dirty[A64_DIRTY_PAGES];
/* (Tried 2026-10-21: reading a mark first and writing it only when clear, against cache lines moving between cores:
   game threads +1.1 ms a frame, the code 18 MB bigger. Not kept.) */
#define A64_DIRTY_AT(a) (((uint64_t)(a) >> 12) & (A64_DIRTY_PAGES - 1))
#if defined(A64_GRAN)
/* (HeyListen, sprint 5; -DA64_GRAN, off by default) a mark per 512 bytes too, eight to a page, set before the page's: a capture
   that takes a page's mark then takes its eight (host/rx_backend.c hos_gran_take) and copies only what was written. A store is
   at most 64 bytes (DC ZVA): its first and last byte's granules are all it touches. */
extern uint8_t *a64_gran;
#define A64_GRAN_AT(a) (((uint64_t)(a) >> 9) & (A64_DIRTY_PAGES * 8 - 1))
#define A64_MARK_BYTES(a, n) (__atomic_store_n(&a64_gran[A64_GRAN_AT(a)], 1, __ATOMIC_RELEASE), \
                        __atomic_store_n(&a64_gran[A64_GRAN_AT((a) + (n) - 1)], 1, __ATOMIC_RELEASE), \
                        __atomic_store_n(&a64_dirty[A64_DIRTY_AT(a)], 1, __ATOMIC_RELEASE), \
                        __atomic_store_n(&a64_dirty[A64_DIRTY_AT((a) + (n) - 1)], 1, __ATOMIC_RELEASE))
#elif defined(A64_MARK_ONE)
/* (HeyListen, LIFTMARK1, A64_MARK_ONE: build.py RX_MARK_ONE, on by default) a store of one byte has one page: the second mark of
   (a, 1) is the first again, and the compiler leaves both atomic stores in (clang x86-64-v3: two identical `movb $1`). n is a
   constant at every use that matters (the store helpers, the groups' spans): the conditional folds away. Same marks. */
#define A64_MARK_BYTES(a, n) (__atomic_store_n(&a64_dirty[A64_DIRTY_AT(a)], 1, __ATOMIC_RELEASE), \
                        (void)((n) > 1 ? __atomic_store_n(&a64_dirty[A64_DIRTY_AT((a) + (n) - 1)], 1, __ATOMIC_RELEASE) : 0))
#else
#define A64_MARK_BYTES(a, n) (__atomic_store_n(&a64_dirty[A64_DIRTY_AT(a)], 1, __ATOMIC_RELEASE), \
                        __atomic_store_n(&a64_dirty[A64_DIRTY_AT((a) + (n) - 1)], 1, __ATOMIC_RELEASE))
#endif
#if defined(A64_MARK_BITMAP)
/* (longshot 11-18, 35a4a9fc #1617: build.py RX_MARK_BITMAP, host/mark_bitmap.c) only a store that starts on a page the GPU
   can read marks: a bit per page of the window, set when a GPU mapping covering it is made and for the page before it too,
   so a store crossing into a mapping from the page before is caught by its first byte; read-only on the store path. The
   renderer reads the marks of GPU pages only, and OoT's GPU pools lie in the heap among its CPU data. The host's own writes
   (HOS_WRITTEN) still mark every page. RX_MARK_BITMAP=0 at build time: A64_MARK as below, every page. */
extern uint8_t a64_gpu_pages[A64_DIRTY_PAGES / 8];
#define A64_GPU_PAGE(a) ((a64_gpu_pages[A64_DIRTY_AT(a) >> 3] >> (A64_DIRTY_AT(a) & 7)) & 1)
#define A64_MARK(a, n) (A64_GPU_PAGE(a) ? (void)A64_MARK_BYTES(a, n) : (void)0)
#else
#define A64_MARK(a, n) A64_MARK_BYTES(a, n)
#endif"""

# A64_STORE_LOG (JOBS13, a CHECK build only: build.py RX_STORE_LOG=1 passes -DA64_STORE_LOG): the store helpers of the lifted
# code call A64_SLOG(address, size, value) before they write, which keeps (address, size, old bytes, new bytes) in a
# per-thread list while the host's flag a64_slog_on is set (host/hl_storelog.c reads it). Without the option the macro is
# nothing: the lifted text is the lift's, untouched, and the helpers compile to what they were.
SLOG_DECL = """#if defined(A64_STORE_LOG)
extern _Thread_local uint32_t a64_slog_on;   /* (host/hl_storelog.c) non-zero: this thread's stores are logged */
void a64_slog_rec(uint64_t a, uint32_t n, uint64_t v);
#define A64_SLOG(a, n, v) do { if (__builtin_expect(a64_slog_on, 0)) a64_slog_rec((a), (n), (v)); } while (0)
#else
#define A64_SLOG(a, n, v) ((void)0)
#endif
A64_INLINE uint64_t recomp_load8("""
STORES = [
    ("A64_INLINE void recomp_store8(GuestContext *c, uint64_t a, uint64_t v) { (void)c; ",
     "A64_INLINE void recomp_store8(GuestContext *c, uint64_t a, uint64_t v) { (void)c; A64_SLOG(a, 1, v); "),
    ("A64_INLINE void recomp_store16(GuestContext *c, uint64_t a, uint64_t v) { uint16_t t = (uint16_t)v; (void)c; ",
     "A64_INLINE void recomp_store16(GuestContext *c, uint64_t a, uint64_t v) { uint16_t t = (uint16_t)v; (void)c; A64_SLOG(a, 2, v); "),
    ("A64_INLINE void recomp_store32(GuestContext *c, uint64_t a, uint64_t v) { uint32_t t = (uint32_t)v; (void)c; ",
     "A64_INLINE void recomp_store32(GuestContext *c, uint64_t a, uint64_t v) { uint32_t t = (uint32_t)v; (void)c; A64_SLOG(a, 4, v); "),
    ("A64_INLINE void recomp_store64(GuestContext *c, uint64_t a, uint64_t v) { (void)c; ",
     "A64_INLINE void recomp_store64(GuestContext *c, uint64_t a, uint64_t v) { (void)c; A64_SLOG(a, 8, v); "),
    ("A64_INLINE void recomp_store8_sp(GuestContext *c, uint64_t a, uint64_t v) { (void)c; ",
     "A64_INLINE void recomp_store8_sp(GuestContext *c, uint64_t a, uint64_t v) { (void)c; A64_SLOG(a, 1, v); "),
    ("A64_INLINE void recomp_store16_sp(GuestContext *c, uint64_t a, uint64_t v) { uint16_t t = (uint16_t)v; (void)c; ",
     "A64_INLINE void recomp_store16_sp(GuestContext *c, uint64_t a, uint64_t v) { uint16_t t = (uint16_t)v; (void)c; A64_SLOG(a, 2, v); "),
    ("A64_INLINE void recomp_store32_sp(GuestContext *c, uint64_t a, uint64_t v) { uint32_t t = (uint32_t)v; (void)c; ",
     "A64_INLINE void recomp_store32_sp(GuestContext *c, uint64_t a, uint64_t v) { uint32_t t = (uint32_t)v; (void)c; A64_SLOG(a, 4, v); "),
    ("A64_INLINE void recomp_store64_sp(GuestContext *c, uint64_t a, uint64_t v) { (void)c; ",
     "A64_INLINE void recomp_store64_sp(GuestContext *c, uint64_t a, uint64_t v) { (void)c; A64_SLOG(a, 8, v); "),
]


SUBST = {
    "a64.h": [
        (THREAD, THREAD.replace("\n} GuestContext;", "\n    uint32_t poll;              "
                                "/* (nx2/rtgen.py) interrupt request: A64_POLL calls a64_poll when set */\n} GuestContext;")),
        (RET_MISMATCH, RET_MISMATCH + POLL_DECL),
        ("#define A64_PTR(a) (A64_MEM + (uint32_t)(a))", ADDR64),
        (MARK_NATIVE, MARK_NATIVE_64),
        ("A64_INLINE uint64_t recomp_load8(", SLOG_DECL),
    ] + STORES,
    "a64_rt.c": [
        (LOOKUP, "#if A64_ADDR64\n    if (addr >> 32) return NULL;   /* (code lies below 4 GB: never a truncated match) */\n"
                 "#endif\n" + LOOKUP),
        ("uint8_t a64_dirty[1u << 20];", "uint8_t a64_dirty[A64_DIRTY_PAGES];\n#if defined(A64_GRAN)\n"
         "uint8_t *a64_gran;   /* (nx2/rtgen.py: 8 marks a page, reserved and committed by host/hos_mem.c hos_gran_init) */\n#endif"),
    ],
}

def write(out_dir):
    os.makedirs(out_dir, exist_ok=True)
    for name, subs in SUBST.items():
        text = open(os.path.join(kit.KIT, "rt", name), encoding="utf-8").read()
        for old, new in subs:
            n = text.count(old)
            if n != 1:
                raise SystemExit("rtgen: %r found %d times in a64-kit rt/%s (expected once): update nx2/rtgen.py"
                                 % (old[:60], n, name))
            text = text.replace(old, new)
        head = "/* Generated by mkw-recomp nx2/rtgen.py from a64-kit rt/%s (64-bit guest window). Do not edit. */\n" % name
        with open(os.path.join(out_dir, name), "w", newline="\n", encoding="utf-8") as f:
            f.write(head + text)
    return out_dir
