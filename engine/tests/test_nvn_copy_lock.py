"""The recordings' copy lock is held for less, with the same copies kept and let go (host/nvn_native.c; no game/GPU).

From Hookshot d1ce8a4cd: check_handle reads the live-handle set without copy_lock first (a miss is asked again under
the lock), free_dead_copies returns at once until the replay has passed the oldest copy let go (dead_first), and
sweep_overwritten_copies goes over SWEEP_SLICE of the buckets every SWEEP_EVERY recordings instead of all of them at
once every 25,000. The copies' tables (rec_node to the end of sweep_overwritten_copies) and check_handle are cut out of
the source and compiled with stubs for the host (the SRW lock as a pthread rwlock, the replay's counters, guest memory):

- 3000 copies marked in their control memory, a third of the marks overwritten by the game: after one round of slices
  (every bucket once) exactly that third is let go, the rest still live, and both reads of the set agree;
- nothing let go is freed before the replay passes it, and all of it once it does (dead_first then back to none);
- check_handle accepts every live copy.

python -I -B tests/test_nvn_copy_lock.py [--cc gcc]
"""
import argparse
from pathlib import Path
import os
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]

STUBS = r'''
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <pthread.h>
typedef int64_t LONG64;
typedef pthread_rwlock_t SRWLOCK;
#define SRWLOCK_INIT PTHREAD_RWLOCK_INITIALIZER
static void AcquireSRWLockExclusive(SRWLOCK *l) { pthread_rwlock_wrlock(l); }
static void ReleaseSRWLockExclusive(SRWLOCK *l) { pthread_rwlock_unlock(l); }
static void AcquireSRWLockShared(SRWLOCK *l) { pthread_rwlock_rdlock(l); }
static void ReleaseSRWLockShared(SRWLOCK *l) { pthread_rwlock_unlock(l); }
static LONG64 InterlockedAdd64(volatile LONG64 *p, LONG64 v) { return __atomic_add_fetch(p, v, __ATOMIC_SEQ_CST); }
static LONG64 InterlockedIncrement64(volatile LONG64 *p) { return __atomic_add_fetch(p, 1, __ATOMIC_SEQ_CST); }
#include <time.h>
static int64_t hos_now_ns(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (int64_t)t.tv_sec * 1000000000ll + t.tv_nsec; }
static void die(const char *fmt, ...) { va_list a; va_start(a, fmt); vfprintf(stderr, fmt, a); va_end(a); fputc('\n', stderr); exit(3); }
static void hos_log(const char *fmt, ...) { (void)fmt; }
static void *hos_xmalloc(size_t n, const char *w) { (void)w; void *p = malloc(n); if (!p) exit(3); return p; }
static void *hos_xcalloc(size_t c, size_t n, const char *w) { (void)w; void *p = calloc(c, n); if (!p) exit(3); return p; }
static void *hos_xrealloc(void *o, size_t n, const char *w) { (void)w; void *p = realloc(o, n); if (!p) exit(3); return p; }
static int env_on(const char *n) { return getenv(n) != NULL; }
static uint64_t replayed, pushed;
static uint64_t rx_nvn_replayed(void) { return replayed; }
static uint64_t rx_nvn_pushed(void) { return pushed; }
static uint64_t held_count(void) { return 0; }
static int freed;
static void pool_put(void *b, unsigned cls) { (void)cls; free(b); freed++; }
/* (guest memory: one 64-byte block of control memory a 64 KiB block, the copies' bucket unit, so that they spread over
   the buckets and every slice has some) */
static uint8_t guest[4096 * 64];
static void *hos_guest_range(uint64_t a, uint64_t n) {
    return (a & 0xffff) + n <= 64 && (a >> 16) < 4096 ? guest + (a >> 16) * 64 + (a & 0xffff) : NULL;
}
'''

MAIN = r'''
#define FAIL(...) do { fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); return 1; } while (0)
static size_t dead_n(void) { return ndead + ndheap + ndheld; }
static int cache_test(void) {   /* (HL_REC_REPLAYED_US=1000000: one answer a second, asked only when asked for, never lower) */
    replayed = 5;
    if (replayed_cached(0) != 0) FAIL("the cache answered before anyone asked");
    if (replayed_cached(1) != 5) FAIL("the first ask did not read the replay");
    replayed = 9;
    if (replayed_cached(1) != 5 || replayed_cached(0) != 5) FAIL("an ask inside the gap read the replay again");
    replayed_seen_at = 0;
    if (replayed_cached(1) != 9) FAIL("an ask past the gap did not read the replay");
    replayed_seen_at = 0, replayed = 7;
    if (replayed_cached(1) != 9) FAIL("a lower answer lowered the count");
    replayed_seen_at = 0, replayed = 12;
    if (replayed_cached(1) != 12) FAIL("a later ask did not rise");
    puts("ok");
    return 0;
}
int main(int argc, char **argv) {
    if (argc > 1) return cache_test();
    rec_buckets = (rec_node **)calloc(REC_BUCKETS, sizeof *rec_buckets);
    static uint8_t *copies[3000];
    for (int i = 0; i < 3000; i++) {
        copy_prefix *p = (copy_prefix *)calloc(1, sizeof *p + 64);
        p->magic = COPY_MAGIC, p->bytes = 64;
        copies[i] = (uint8_t *)(p + 1);
        const uint64_t ctl = (uint64_t)i << 16;
        rec_node *n = (rec_node *)calloc(1, sizeof *n);
        n->ctl = ctl, n->copy = copies[i], n->marked = 1;
        const unsigned b = rec_bucket(ctl);
        n->next = rec_buckets[b], rec_buckets[b] = n;
        const uint64_t mark[2] = {COPY_MARK, (uint64_t)(uintptr_t)copies[i]};
        memcpy(hos_guest_range(ctl, sizeof mark), mark, sizeof mark);
        AcquireSRWLockExclusive(&copy_lock);
        live_handle_add((uint64_t)(uintptr_t)copies[i]);
        ReleaseSRWLockExclusive(&copy_lock);
        ncopies++;
    }
    for (int i = 0; i < 3000; i += 3) memset(hos_guest_range((uint64_t)i << 16, 16), 0x55, 16);   /* (the game reused it) */
    pushed = 10;
    const unsigned sweeps = (REC_BUCKETS + SWEEP_SLICE - 1) / SWEEP_SLICE;
    if ((unsigned long long)sweeps * SWEEP_EVERY > 26000) FAIL("a bucket is swept less often than every ~25,000 recordings");
    AcquireSRWLockExclusive(&copy_lock);
    sweep_overwritten_copies();   /* (one slice: some of the overwritten copies, not all) */
    ReleaseSRWLockExclusive(&copy_lock);
    if (!dead_n() || dead_n() >= 1000) FAIL("one slice let go %zu of the 1000 (a slice is not a part of the buckets)", dead_n());
    for (unsigned k = 1; k < sweeps; k++) {   /* (the rest of the round: every bucket seen once) */
        AcquireSRWLockExclusive(&copy_lock);
        sweep_overwritten_copies();
        ReleaseSRWLockExclusive(&copy_lock);
    }
    if (ncopies != 2000 || dead_n() != 1000) FAIL("one round of slices: %zu live, %zu let go (want 2000, 1000)", ncopies, dead_n());
    for (int i = 0; i < 3000; i++) {
        const uint64_t h = (uint64_t)(uintptr_t)copies[i];
        const int live = i % 3 != 0;
        if (live_handle_seen(h) != live || live_handle_has(h) != live) FAIL("copy %d: the set's two reads disagree", i);
        if (live) check_handle(h);
    }
    AcquireSRWLockExclusive(&copy_lock);
    replayed = 5, free_dead_copies(UINT64_MAX);
    if (freed || dead_first != 10) FAIL("freed before the replay passed them: %d (first %llu)", freed, (unsigned long long)dead_first);
    replayed = 10, free_dead_copies(UINT64_MAX);
    ReleaseSRWLockExclusive(&copy_lock);
    if (freed != 1000 || dead_n() || dead_first != UINT64_MAX) FAIL("once passed: %d freed, %zu left", freed, dead_n());
    /* (HOS_NVN_CALL_REF) a copy that is called by reference stays while a caller copy holds the reference, whatever the replay did */
    {
        copy_prefix *A = (copy_prefix *)calloc(1, sizeof *A + 64), *B = (copy_prefix *)calloc(1, sizeof *B + 64 + 8);
        A->magic = B->magic = COPY_MAGIC, A->bytes = B->bytes = sizeof *A + 64;
        A->refs = 1, B->nrefs = 1;
        *(uint64_t *)((uint8_t *)B + B->bytes) = (uint64_t)(uintptr_t)(A + 1);
        pushed = 20;
        AcquireSRWLockExclusive(&copy_lock);
        dead_copy_add(A, 21);
        replayed = 21, free_dead_copies(UINT64_MAX);
        if (freed != 1000 || dead_n() != 1 || dead_first != UINT64_MAX) FAIL("a referenced copy was freed or kept scanning: %d freed, %zu left, first %llu", freed, dead_n(), (unsigned long long)dead_first);
        dead_copy_add(B, 22);   /* (the caller goes: the callee goes with it, in the same pass) */
        replayed = 22, free_dead_copies(UINT64_MAX);
        ReleaseSRWLockExclusive(&copy_lock);
        if (freed != 1002 || dead_n() || dead_first != UINT64_MAX) FAIL("the caller and the callee it held: %d freed, %zu left", freed, dead_n());
    }
    puts("ok");
    return 0;
}
'''

REFSTUBS = r"""
typedef struct { uint32_t op, size; } nvn_op_hdr;
enum { NOP_END, NOP_JUMP, NOP_BEGIN, NOP_CALL, NOP_REC_A = 40, NOP_CALL_REF = 99 };
typedef struct { uint64_t handle, bytes, blob; } nvn_p_call_ref;
static void *pool_get(size_t n, unsigned *cls, const char *w) { (void)w; *cls = 0; return calloc(1, n); }
static void put_hdr(uint8_t *p, uint32_t op, uint32_t size) { nvn_op_hdr h = {op, size}; memcpy(p, &h, sizeof h); }
"""

REFMAIN = r"""
#define FAIL(...) do { fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); return 1; } while (0)
static cmd_rec mk(void) { cmd_rec r; memset(&r, 0, sizeof r); r.seg = r.cur = (uint8_t *)calloc(1, 4096); r.end = r.seg + 4096; return r; }
static void rec(cmd_rec *r, uint32_t op, uint32_t size, uint8_t fill) { put_hdr(r->cur, op, size); memset(r->cur + 8, fill, size - 8); r->cur += size; }
/* the old CallCommands: the callee's records between its BEGIN and END copied into the caller; the references' bookkeeping as inline_recording's */
static void call_old(cmd_rec *r, const uint8_t *h) {
    const copy_prefix *pre = (const copy_prefix *)h - 1;
    const size_t n = pre->bytes - sizeof *pre - 16;
    memcpy(r->cur, h + 8, n), r->cur += n, r->extra += pre->extra;
}
static void call_ref(cmd_rec *r, const uint8_t *h) {
    const copy_prefix *pre = (const copy_prefix *)h - 1;
    const nvn_p_call_ref k = {(uint64_t)(uintptr_t)h, pre->xlen - 16, 0};
    put_hdr(r->cur, NOP_CALL_REF, 32), memcpy(r->cur + 8, &k, sizeof k), r->cur += 32;
    if (r->nrefs == r->caprefs) r->caprefs = r->caprefs ? r->caprefs * 2 : 16, r->refs = (uint64_t *)realloc(r->refs, r->caprefs * 8);
    r->refs[r->nrefs++] = (uint64_t)(uintptr_t)h;
    ((copy_prefix *)(uintptr_t)pre)->refs++;
    r->extra += 32, r->ref_inl += pre->inl, r->xadd += (int64_t)(pre->xlen - 16) - 32;
}
static uint8_t *end(cmd_rec *r) { rec(r, NOP_END, 8, 0); uint8_t *c = flatten(r); r->nrefs = 0; return c; }
int main(void) {
    for (int mode = 0; mode < 2; mode++) {   /* (0: the old copies, 1: the references) */
        void (*call)(cmd_rec *, const uint8_t *) = mode ? call_ref : call_old;
        cmd_rec a = mk(); rec(&a, NOP_BEGIN, 8, 0); rec(&a, NOP_REC_A, 16, 1); rec(&a, NOP_REC_A, 24, 2);
        uint8_t *R1 = end(&a);
        cmd_rec b = mk(); rec(&b, NOP_BEGIN, 8, 0); rec(&b, NOP_REC_A, 16, 3); call(&b, R1); rec(&b, NOP_REC_A, 16, 4); call(&b, R1);
        uint8_t *R2 = end(&b);
        cmd_rec c = mk(); rec(&c, NOP_BEGIN, 8, 0); call(&c, R2); rec(&c, NOP_REC_A, 16, 5); call(&c, R1); call(&c, R2);
        uint8_t *R3 = end(&c);
        const copy_prefix *p3 = (const copy_prefix *)R3 - 1;
        /* the stream the old design held in R3 (what mode 0 made): its length, its accounting */
        static uint8_t oldbytes[4096]; static uint64_t oldinl, oldlen;
        uint8_t *buf = (uint8_t *)calloc(1, 4096), *w = buf;
        expand_into(p3, &w, 1);
        if (mode == 0) { memcpy(oldbytes, buf, (size_t)(w - buf)); oldlen = (uint64_t)(w - buf); oldinl = p3->inl; }
        else {
            if ((uint64_t)(w - buf) != oldlen || memcmp(buf, oldbytes, oldlen)) FAIL("the expansion is not the old stream (%zu / %llu bytes)", (size_t)(w - buf), (unsigned long long)oldlen);
            if (p3->xlen != oldlen) FAIL("xlen %llu, the old stream %llu", (unsigned long long)p3->xlen, (unsigned long long)oldlen);
            if (p3->inl != oldinl) FAIL("accounting %llu, the old %llu", (unsigned long long)p3->inl, (unsigned long long)oldinl);
            if (p3->nrefs != 3 || (uint64_t)(p3->bytes - sizeof *p3) >= oldlen) FAIL("references %u, stream %llu", p3->nrefs, (unsigned long long)(p3->bytes - sizeof *p3));
        }
    }
    puts("ok");
    return 0;
}
"""


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--cc", default="gcc")
    a = p.parse_args()
    cc = shutil.which(a.cc)
    if not cc:
        print("SKIP: no C compiler " + a.cc)
        return
    src = (ROOT / "host" / "nvn_native.c").read_text(encoding="utf-8")
    start = src.index("typedef struct rec_node {")
    tables = src[start:src.index("NV(nvnCommandBufferAddControlMemory)", start)]
    ch = src.index("static void check_handle(uint64_t h) {")
    check = src[ch:src.index("\n}\n", ch) + 3]
    if "live_handle_seen(h)" not in check:
        raise SystemExit("check_handle takes copy_lock before it looks: Hookshot d1ce8a4cd's lock-free first read is gone")
    if "recording % SWEEP_EVERY == 0 ? sweep_overwritten_copies() : 0;" not in src:
        raise SystemExit("EndRecording no longer sweeps a slice every SWEEP_EVERY recordings")
    with tempfile.TemporaryDirectory(prefix="nvn-copy-lock-") as tmp:
        c, exe = Path(tmp) / "t.c", Path(tmp) / "t"
        c.write_text(STUBS + tables + check + MAIN, encoding="utf-8")
        subprocess.run([cc, "-std=gnu11", "-D_GNU_SOURCE", "-O1", "-Wall", "-Wno-unused-function", "-Wno-unused-variable",
                        "-pthread", str(c), "-o", str(exe)], check=True)
        for env, args in (({"HL_REC_DEAD_HEAP": "0", "HL_REC_REPLAYED_US": "0"}, []), ({"HL_REC_DEAD_HEAP": "1", "HL_REC_REPLAYED_US": "0"}, []), ({"HL_REC_REPLAYED_US": "1000000"}, ["cache"])):
            # (the dead list as a heap with the short list beside it: the same copies kept and let go; the replay's answer cached)
            r = subprocess.run([str(exe)] + args, text=True, capture_output=True, timeout=60, env=dict(os.environ, **env))
            if r.returncode or r.stdout.strip() != "ok":
                raise SystemExit("%s %s: %s" % (env, args, r.stderr or r.stdout or "exit %d" % r.returncode))
    with tempfile.TemporaryDirectory(prefix="nvn-call-ref-") as tmp:   # (HOS_NVN_CALL_REF: flatten, the expansion and the accounting)
        cr = src.index("typedef struct { uint64_t owner; uint8_t *seg")
        crt = src[cr:src.index(chr(10), cr) + 1]
        fl = src[src.index("static int call_ref_check(void) {"):src.index("/* (the watches below)")]
        ex = src[src.index("static void expand_into("):src.index("/* the handle the replay gets for a submitted copy")]
        c, exe = Path(tmp) / "t.c", Path(tmp) / "t"
        c.write_text(STUBS + tables.split("static void check_handle")[0] + crt + REFSTUBS + fl + ex + REFMAIN, encoding="utf-8")
        subprocess.run([cc, "-std=gnu11", "-D_GNU_SOURCE", "-O1", "-Wall", "-Wno-unused-function", "-Wno-unused-variable",
                        "-pthread", str(c), "-o", str(exe)], check=True)
        r = subprocess.run([str(exe)], text=True, capture_output=True, timeout=60)
        if r.returncode or r.stdout.strip() != "ok":
            raise SystemExit(r.stderr or r.stdout or "exit %d" % r.returncode)
    print("PASS: the copy tables keep and let go the same copies, with the lock-free read, the dead list's first and the swept slices")


if __name__ == "__main__":
    main()
