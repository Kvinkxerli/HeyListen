// Copyright (C) 2026 Sacrappy

/* nn::os synchronization: mutexes, condition variables, events (light, normal, system, timer), semaphores,
   message queues, reader/writer locks, multi-wait.

   Every guest object is a host monitor (SRW lock + condition variable + state) found by the guest address of its
   nn::os struct; the guest struct itself is left alone. An object the game never initialized (nn::os has static
   initializers) is created on first use. Mutexes are always recursive: relocking a non-recursive nn::os mutex
   would be a game bug on hardware anyway. */
#include "hos.h"
#include "hos_slack.h"
#include <stdlib.h>
#include <stddef.h>
#include <string.h>
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

enum { K_MUTEX = 1, K_COND, K_EVENT, K_SEMA, K_QUEUE, K_RWLOCK, K_MULTIWAIT, K_HOLDER, K_TIMER };

typedef struct Obj {
    uint64_t key;
    int kind;
    uint32_t ix;   /* (HeyListen) a mutex's number in mx_objs once it has one (0: none): see obj() */
    SRWLOCK lk;
    CONDITION_VARIABLE cv;
    /* mutex / rwlock */
    HosThread *owner;
    int count, readers;
    int mwait;   /* mutex or event: threads asleep on it (or about to be): unlock (signal) wakes only then */
    /* event / timer */
    int signaled, autoclear;
    int64_t due_ns, period_ns;
    /* semaphore */
    int sem, sem_max;
    /* queue */
    uint64_t *q;
    int qcap, qhead, qlen;
    /* condvar */
    uint64_t gen;
    /* (EvilOOT) Horizon's handoff: mutex: condition variable waiters a signal has woken that the mutex is owed to;
       condvar: its waiters, those a signal has given the mutex to and not yet out, the mutex they wait with
       (cv_mixed: waiters with more than one: no handoff) */
    int reserved;
    int cv_waiting, cv_owed, cv_mixed;
    struct Obj *cv_mutex, *cv_owed_mutex[8];
    /* multi-wait holder: its event; multi-wait: linked holders */
    uint64_t event;
    struct Obj **links;
    int nlinks, caplinks;
    struct Obj *mw;    /* holder -> the multi-wait it is linked to */
    int spin_misses, spin_waits;
    int64_t sig_ns;      /* (HOS_WAKE_LAT: when it was last signaled / sent to) */
    struct Obj *spare;   /* (on the spare list: see spares) */
} Obj;

static int wake_lat_on(void);   /* (HOS_WAKE_LAT, below) */

/* ---- the object table: open addressing on the guest address --------------------------------------------- */
static SRWLOCK table_lock = SRWLOCK_INIT;
static Obj **table;
static uint64_t *table_keys;   /* each slot's object's key, beside it: a probe compares keys without visiting objects */
static uint64_t cap, used;
/* TICK-062 A4/B7, HOS_OBJ_PACK=1: the slot pointer and its key side by side (stride 2: {Obj *, key} pairs, 16 bytes) instead of
   the pointer array and then the key array (stride 1): a probe touches one cache line, not two, before the object itself.
   The same values at the same slot numbers, so every lookup answers as before. */
static uint64_t tstride = 1;
typedef struct Table {   /* (stride 1: the slots, then the keys, cap of each; stride 2: cap pairs) */
    uint64_t cap, stride;
    Obj *slot[];
} Table;
static uint64_t *table_keys_of(const Table *t) {
    return t->stride == 2 ? (uint64_t *)(void *)t->slot + 1 : (uint64_t *)(void *)(t->slot + t->cap);
}
/* (hookshot f0fab2a1, ported by hand) and after the slots and keys, a byte a slot (both strides): its object live (1) or a
   tombstone (0), kept under table_lock wherever an object in the table changes kind (alive_set). The rehash and the locked
   probes read it instead of each object: OoT holds ~130 000 live objects from its start and ~8 000 more each area it loads,
   scattered over the heap, and a rehash that visited every one held the lock 106 ms at 524 288 slots, every game thread's next
   new object waiting behind it. HOS_SYNC_REHASH_OLD=1: liveness read from each object, as before */
static uint8_t *table_alive_of(const Table *t) {
    return (uint8_t *)(void *)t->slot + t->cap * (sizeof(Obj *) + sizeof(uint64_t));
}
static uint8_t *table_alive;
static Table *live;

static uint64_t slot_of(uint64_t key, uint64_t c) { return (key * 0x9E3779B97F4A7C15ULL >> 20) & (c - 1); }

/* the slot of key's live object (alive 1) or of its tombstone (alive 0), ~0 when none */
static uint64_t find_slot_locked(uint64_t key, uint8_t alive) {
    if (!table) return ~0ull;
    for (uint64_t i = slot_of(key, cap);; i = (i + 1) & (cap - 1)) {
        if (!table[i * tstride]) return ~0ull;
        if (table_keys[i * tstride] == key && table_alive[i] == alive) return i;
    }
}
static Obj *find_locked(uint64_t key) {
    const uint64_t i = find_slot_locked(key, 1);
    return i == ~0ull ? NULL : table[i * tstride];
}
/* an object of the table made a tombstone (kind 0) or brought back (kind k), with its slot's byte */
static void alive_set(uint64_t i, int kind, int order) {
    __atomic_store_n(&table[i * tstride]->kind, kind, order);
    table_alive[i] = kind != 0;
}

/* An object finalized (or initialized again) is a tombstone (kind 0). The same address initialized again reuses it in
   place (obj): the game initializes and finalizes ~25 short-lived mutexes and events a frame, and a new object each
   time leaked 13 MB a minute in the browser build. A tombstone whose slot another address takes (or that a rehash
   drops) is freed 30 s later, unless it still links or is linked by a multi-wait (links, mw): freeing one still
   linked (after 10 s, 2026-10-16) hung most boots. */
static Obj **graves;
static int64_t *grave_times;
static size_t grave_head, grave_count, grave_cap;

/* Objects are not given back to the heap: a freed one goes to this list (under table_lock) and a new object takes it,
   so a pointer obj()'s per-thread caches hold always points to an object, which they check by its key and kind. (A
   global count of frees that invalidated every cache missed nearly always: the game's ~25 short-lived objects a frame
   are freed 30 s later, each its own invalidation.) */
static Obj *spares;

static void bury_locked(Obj *o) {
    static int keep = -1;
    if (keep < 0) keep = getenv("HOS_KEEP_DEAD_OBJECTS") != NULL;
    if (keep) return;
    const int64_t now = hos_now_ns();
    while (grave_count && now - grave_times[grave_head] > 30000000000LL) {
        Obj *d = graves[grave_head];
        grave_head = (grave_head + 1) % grave_cap;
        grave_count--;
        if (!d->kind && !d->mw && !d->nlinks) {
            free(d->q);
            free(d->links);
            d->q = NULL;
            d->links = NULL;
            d->spare = spares;
            spares = d;
        }
    }
    if (grave_count == grave_cap) {
        const size_t ncap = grave_cap ? grave_cap * 2 : 1024;
        Obj **ng = (Obj **)malloc(ncap * sizeof *ng);
        int64_t *nt = (int64_t *)malloc(ncap * sizeof *nt);
        if (!ng || !nt) {
            free(ng);
            free(nt);
            return;
        }
        for (size_t i = 0; i < grave_count; i++) {
            ng[i] = graves[(grave_head + i) % grave_cap];
            nt[i] = grave_times[(grave_head + i) % grave_cap];
        }
        free(graves);
        free(grave_times);
        graves = ng;
        grave_times = nt;
        grave_cap = ncap;
        grave_head = 0;
    }
    graves[(grave_head + grave_count) % grave_cap] = o;
    grave_times[(grave_head + grave_count) % grave_cap] = now;
    grave_count++;
}

static void insert_locked(Obj *o) {
    if (!table || used * 2 >= cap) {
        const int64_t rh_t0 = hos_now_ns();
        static int by_object = -1;
        /* HOS_SYNC_REHASH_OLD=1: the rehash reads each object's kind to tell live from tombstone, as before the live bytes */
        if (by_object < 0) by_object = getenv("HOS_SYNC_REHASH_OLD") != NULL;
        uint64_t ncap = cap ? cap * 2 : 1 << 16;
        if (!cap) tstride = getenv("HOS_OBJ_PACK") ? 2 : 1;
        const uint64_t ns = tstride;
        Table *t = (Table *)hos_xcalloc(1, sizeof(Table) + ncap * (sizeof(Obj *) + sizeof(uint64_t) + 1), "os: sync object table");   /* (CRASH0412: never NULL) */
        Obj **nt = t->slot;
        t->cap = ncap;
        t->stride = ns;
        uint64_t *nk = table_keys_of(t);
        uint8_t *na = table_alive_of(t);
        uint64_t kept = 0;
        for (uint64_t i = 0; i < cap; i++) {
            if (!table[i * tstride]) continue;
            if (by_object ? table[i * tstride]->kind != 0 : table_alive[i] != 0) {
                uint64_t j = slot_of(table_keys[i * tstride], ncap);
                while (nt[j * ns]) j = (j + 1) & (ncap - 1);
                nt[j * ns] = table[i * tstride];
                nk[j * ns] = table_keys[i * tstride];
                na[j] = 1;
                kept++;
            } else {
                bury_locked(table[i * tstride]);
            }
        }
        const uint64_t old_used = used;
        table = nt;
        table_keys = nk;
        table_alive = na;
        cap = ncap;
        used = kept;
        __atomic_store_n(&live, t, __ATOMIC_RELEASE);
        /* (each rehash past the first in the log: the sizes, the live objects kept, the tombstones dropped, the lock's time) */
        if (cap > (1u << 16))
            hos_log("sync objects: table %llu -> %llu slots (%llu live kept, %llu tombstones dropped) in %.2f ms",
                    (unsigned long long)(cap / 2), (unsigned long long)cap, (unsigned long long)kept,
                    (unsigned long long)(old_used - kept), (hos_now_ns() - rh_t0) / 1e6);
    }
    uint64_t i = slot_of(o->key, cap);
    while (table[i * tstride] && table_alive[i]) i = (i + 1) & (cap - 1);
    if (!table[i * tstride]) used++;
    else bury_locked(table[i * tstride]);   /* (a tombstone of another address) */
    __atomic_store_n(&table_keys[i * tstride], o->key, __ATOMIC_RELAXED);   /* (before the object: see find_unlocked) */
    table_alive[i] = 1;
    __atomic_store_n(&table[i * tstride], o, __ATOMIC_RELEASE);
}

static Obj *find_unlocked(uint64_t key, int kind) {
    const Table *t = __atomic_load_n(&live, __ATOMIC_ACQUIRE);
    if (!t) return NULL;
    const uint64_t *keys = table_keys_of(t);
    for (uint64_t i = slot_of(key, t->cap), n = 0; n < t->cap; i = (i + 1) & (t->cap - 1), n++) {
        Obj *o = __atomic_load_n(&t->slot[i * t->stride], __ATOMIC_ACQUIRE);
        if (!o) return NULL;
        /* (the key beside the slot first; a slot changing meanwhile gives a miss, and the locked lookup answers) */
        if (__atomic_load_n(&keys[i * t->stride], __ATOMIC_RELAXED) == key && o->key == key &&
            __atomic_load_n(&o->kind, __ATOMIC_ACQUIRE) == kind)
            return o;
    }
    return NULL;
}

static Obj *obj_lookup(uint64_t key, int kind);
static Obj *obj(uint64_t key, int kind);
/* Every nn::os call looks its object up by the guest address (~1.6% of the game threads' time at the castle: a probe
   of the shared table and a cache miss on a scattered object). Game threads use a few objects over and over: a small
   direct-mapped cache per thread answers those. An entry holds while its object is still that address's and of the
   kind asked for (objects are reused, never freed: spares). HOS_NO_OBJ_CACHE=1: off. */
/* (HeyListen, 2026-11-13) A mutex's host object, found from the mutex itself. The game's graphics recording job locks
   one mutex per slot of a table of slots, a different one each time: the per-thread cache below misses on every one, and
   the shared table's probe was 0.69 ms a frame of that job, on the frame's critical chain (docs/native-engine/
   gfx-record-job.md). nn::os::MutexType's nesting count (+8) is the SDK's own bookkeeping, which this layer does not
   use (the count is in the host object): it holds the object's number + nothing else, and an answer is taken only when
   that object is this address's mutex, so a mutex the game copied, cleared or made anew is found the old way and
   numbered again. HOS_NO_MUTEX_IX=1: off. */
#define MX_IX_OFFSET 8
#define MX_IX_CAP (1u << 20)
static Obj *volatile mx_objs[MX_IX_CAP];
static volatile long mx_next = 1;
static Obj *obj(uint64_t key, int kind);
static Obj *obj_any(uint64_t key, int kind);
static Obj *obj(uint64_t key, int kind) {
    static int ix_off = -1;
    if (kind != K_MUTEX || ix_off > 0) return obj_any(key, kind);
    if (ix_off < 0) {
        ix_off = getenv("HOS_NO_MUTEX_IX") != NULL;
        if (ix_off) return obj_any(key, kind);
    }
    uint32_t *at = (uint32_t *)GP(key + MX_IX_OFFSET);
    const uint32_t ix = *at;
    if (ix && ix < MX_IX_CAP) {
        Obj *o = mx_objs[ix];
        if (o && __atomic_load_n(&o->key, __ATOMIC_RELAXED) == key && __atomic_load_n(&o->kind, __ATOMIC_ACQUIRE) == K_MUTEX) {
            hos_vcore_checkpoint();
            return o;
        }
    }
    Obj *o = obj_any(key, kind);
    uint32_t mine = __atomic_load_n(&o->ix, __ATOMIC_RELAXED);
    /* (once the table is full no number is taken any more: an increment on every lookup of an unnumbered mutex would
       wrap the 32-bit counter negative within an hour and index the table below its start) */
    if (!mine && __atomic_load_n(&mx_next, __ATOMIC_RELAXED) < (long)MX_IX_CAP) {
        const long n = __sync_fetch_and_add(&mx_next, 1);
        if (n < (long)MX_IX_CAP) {
            uint32_t none = 0;
            if (__atomic_compare_exchange_n(&o->ix, &none, (uint32_t)n, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
                mx_objs[n] = o;
                mine = (uint32_t)n;
            } else {
                mine = none;   /* (another thread numbered it first) */
            }
        }
    }
    if (mine && mx_objs[mine] == o && *at != mine) *at = mine;
    return o;
}

static Obj *obj_quiet(uint64_t key, int kind);
static Obj *obj_any(uint64_t key, int kind) {
    hos_vcore_checkpoint();   /* (virtual cores: every nn::os call, where a better waiter takes the core) */
    return obj_quiet(key, kind);
}
/* obj_any without the checkpoint, for a lookup made while a host lock is held (WaitAny's scan, under mw_lock): the
   checkpoint can give the core up and wait for one again (vc_yield), and a thread waiting for a core while it holds a
   lock stalls every thread that holds a core and wants that lock, until the 250-ms escape. (HeyListen: WaitAny's scan
   did, under mw_lock: every event_signal, message queue and WaitAny of the cores' holders then waited for mw_lock: the
   frames of 250 ms.) The host's signals (hos_event_signal, hos_system_event_signal) keep theirs: called by guest threads
   through the HLE, without them Kokiri ran 3-4% slower (a better waiter got its core later) */
static Obj *obj_quiet(uint64_t key, int kind) {
    /* (hookshot: 128 still missed: obj_lookup was the busiest leaf in dense Kokiri, 3.2% of all samples, 4.3% of the instants when one
       thread alone ran; each actor has its own mutexes) */
    static _Thread_local struct { uint64_t key; Obj *o; } cache[1024];
    static int off = -1;
    if (off < 0) off = getenv("HOS_NO_OBJ_CACHE") != NULL;
    if (!off) {
        const unsigned i = (unsigned)((key * 0x9E3779B97F4A7C15ULL) >> 54);
        Obj *o = cache[i].o;
        if (cache[i].key == key && o && __atomic_load_n(&o->key, __ATOMIC_RELAXED) == key &&
            __atomic_load_n(&o->kind, __ATOMIC_ACQUIRE) == kind)
            return o;
        o = obj_lookup(key, kind);
        cache[i].key = key, cache[i].o = o;
        return o;
    }
    return obj_lookup(key, kind);
}

static Obj *obj_lookup(uint64_t key, int kind) {
    static int locked_reads = -1;
    if (locked_reads < 0) locked_reads = getenv("HOS_SYNC_TABLE_LOCK") != NULL;
    Obj *o;
    if (!locked_reads) {
        if ((o = find_unlocked(key, kind))) return o;
    } else {
        AcquireSRWLockShared(&table_lock);
        o = find_locked(key);
        ReleaseSRWLockShared(&table_lock);
        if (o && o->kind == kind) return o;
    }
    AcquireSRWLockExclusive(&table_lock);
    uint64_t at = find_slot_locked(key, 1);
    o = at == ~0ull ? NULL : table[at * tstride];
    if (o && o->kind != kind) { alive_set(at, 0, __ATOMIC_RELEASE); o = NULL; }   /* memory reused for another kind of object */
    if (!o && (at = find_slot_locked(key, 0)) != ~0ull) {
        o = table[at * tstride];
        /* the same address initialized again (an object on a stack, every frame): its own tombstone, as new (the
           lock and condition variable stay as they are: nothing holds them now) */
        free(o->q);
        free(o->links);
        memset(&o->owner, 0, sizeof *o - offsetof(Obj, owner));
        alive_set(at, kind, __ATOMIC_RELEASE);
    }
    if (!o) {
        if ((o = spares)) {   /* (its old address's caches see the new key: see spares) */
            spares = o->spare;
            memset(&o->owner, 0, sizeof *o - offsetof(Obj, owner));
            __atomic_store_n(&o->kind, 0, __ATOMIC_RELAXED);
        } else {
            /* (CRASH0412: at the commit limit calloc answers NULL and InitializeSRWLock wrote through it, obj_lookup+0x478 on an
               InitializeMutex, 1 report of v0.4.4 with the commit 34714 of 34719 MB: now the wait, the notice and the fatal of
               hos_alloc_failed, as the NVN layer's allocations have) */
            o = (Obj *)hos_xcalloc(1, sizeof *o, "os: sync object");
        }
        InitializeSRWLock(&o->lk);
        InitializeConditionVariable(&o->cv);
        __atomic_store_n(&o->key, key, __ATOMIC_RELAXED);
        __atomic_store_n(&o->kind, kind, __ATOMIC_RELEASE);
        insert_locked(o);
    }
    ReleaseSRWLockExclusive(&table_lock);
    return o;
}

static Obj *fresh(uint64_t key, int kind) {
    AcquireSRWLockExclusive(&table_lock);
    const uint64_t at = find_slot_locked(key, 1);
    if (at != ~0ull) alive_set(at, 0, __ATOMIC_RELEASE);   /* re-initialized: forget the old one */
    ReleaseSRWLockExclusive(&table_lock);
    return obj(key, kind);
}

static void drop(uint64_t key) {
    AcquireSRWLockExclusive(&table_lock);
    const uint64_t at = find_slot_locked(key, 1);
    if (at != ~0ull) alive_set(at, 0, __ATOMIC_RELEASE);   /* tombstone (see bury_locked) */
    ReleaseSRWLockExclusive(&table_lock);
}

/* Wait on o->cv until `deadline` (ns, 0 = forever). Returns 0 on timeout. */
static int wait_until(Obj *o, int64_t deadline) {
    if (!deadline) return hos_cv_sleep(&o->cv, &o->lk, INFINITE), 1;
    int64_t left = deadline - hos_now_ns();
    if (left <= 0) return 0;
    const uint64_t ms = ((uint64_t)left + 999999) / 1000000;   /* (not past INFINITE: a huge timeout does not wrap to a short one) */
    hos_cv_sleep(&o->cv, &o->lk, ms >= INFINITE ? INFINITE - 1 : (DWORD)ms);
    return 1;
}

/* ---- multi-wait wake-ups: any event change pokes waiting WaitAny calls --------------------------------- */
static SRWLOCK mw_lock = SRWLOCK_INIT;
static CONDITION_VARIABLE mw_cv = CONDITION_VARIABLE_INIT;
static volatile LONG mw_waiting;
/* The guest addresses linked holders watch (events, timers, semaphores, queues), each with how many holders watch it.
   Kept by address under mw_lock, not on the Obj: objects are re-initialized and their memory reused by address (fresh,
   the tombstone path in obj_lookup) while holders still link them, and Link/Unlink never look the target up. */
typedef struct { uint64_t key; int n; } MwWatched;
static MwWatched *mw_watched;
static int mw_nwatched, mw_capwatched;
static int mw_watch_incomplete;   /* failed registration: keep old global wakes for this process */
/* (longshot 7daafa7a, #1553) A negative lookup without taking every event producer through mw_lock: a count of watched
   keys per hash bucket, kept by the writers (one add or remove per distinct key, under mw_lock). The exact table still
   resolves collisions. HOS_MW_BUCKETS=0: every poke with a WaitAny waiting takes mw_lock, as before */
static unsigned mw_watch_buckets[256];
static unsigned mw_watch_bucket(uint64_t key) {
    return (unsigned)((key * 0x9E3779B97F4A7C15ULL) >> 56);
}
static int mw_watched_at_locked(uint64_t key) {
    for (int i = 0; i < mw_nwatched; i++)
        if (mw_watched[i].key == key) return i;
    return -1;
}
static void mw_watch_add_locked(uint64_t key) {
    const int i = mw_watched_at_locked(key);
    if (i >= 0) { mw_watched[i].n++; return; }
    if (mw_nwatched == mw_capwatched) {
        MwWatched *w = (MwWatched *)realloc(mw_watched, (mw_capwatched ? mw_capwatched * 2 : 16) * sizeof *w);
        if (!w) { __atomic_store_n(&mw_watch_incomplete, 1, __ATOMIC_SEQ_CST); return; }
        mw_watched = w;
        mw_capwatched = mw_capwatched ? mw_capwatched * 2 : 16;
    }
    mw_watched[mw_nwatched].key = key, mw_watched[mw_nwatched].n = 1;
    mw_nwatched++;
    __atomic_add_fetch(&mw_watch_buckets[mw_watch_bucket(key)], 1, __ATOMIC_SEQ_CST);
}
static void mw_watch_remove_locked(uint64_t key) {
    const int i = mw_watched_at_locked(key);
    if (i >= 0 && --mw_watched[i].n <= 0) {
        mw_watched[i] = mw_watched[--mw_nwatched];
        __atomic_sub_fetch(&mw_watch_buckets[mw_watch_bucket(key)], 1, __ATOMIC_SEQ_CST);
    }
}
/* o: the object that changed. Only an object some holder links into a multi-wait can make a WaitAny ready, so the
   others no longer wake every WaitAny: each event, semaphore or queue change anywhere woke them all, and OoT's three
   nn.npln threads (offline: their own events never set) woke ~8,500 times a second each to sleep again, 57% of the game's
   context switches. The check is under mw_lock, as Link and WaitAny's scan are: a link before it is seen here, one after
   it is followed by a scan that sees the stored state. HOS_MW_WAKE=all: every change, as before */
static void poke_multiwait(Obj *o) {
    static int all = -1, buckets = -1;
    if (all < 0) all = getenv("HOS_MW_WAKE") && !strcmp(getenv("HOS_MW_WAKE"), "all");
    if (buckets < 0) buckets = !(getenv("HOS_MW_BUCKETS") && !strcmp(getenv("HOS_MW_BUCKETS"), "0"));
    if (!InterlockedCompareExchange(&mw_waiting, 0, 0)) return;
    if (buckets && !all && o && !__atomic_load_n(&mw_watch_incomplete, __ATOMIC_SEQ_CST) &&
        !__atomic_load_n(&mw_watch_buckets[mw_watch_bucket(o->key)], __ATOMIC_SEQ_CST)) return;
    AcquireSRWLockExclusive(&mw_lock);
    const int wake = all || __atomic_load_n(&mw_watch_incomplete, __ATOMIC_RELAXED) || !o || mw_watched_at_locked(o->key) >= 0;
    ReleaseSRWLockExclusive(&mw_lock);
    if (wake) WakeAllConditionVariable(&mw_cv);
}

#if (defined(__x86_64__) || defined(_M_X64)) && !defined(__EMSCRIPTEN__)
#include <emmintrin.h>
static int64_t spin_ns(void) {
    static int64_t ns = -1;
    if (ns < 0) {
        const char *e = getenv("HOS_SPIN_US");
        ns = (e ? atoll(e) : hos_spin_default_us()) * 1000;
    }
    return ns;
}
static int spin_begin(Obj *o, int *misses) {
    if (spin_ns() <= 0) return 0;
    static int adaptive = -1;
    if (adaptive < 0) adaptive = getenv("HOS_SPIN_ALWAYS") == NULL;
    *misses = __atomic_load_n(&o->spin_misses, __ATOMIC_RELAXED);
    return !(adaptive && *misses >= 4 && (__atomic_add_fetch(&o->spin_waits, 1, __ATOMIC_RELAXED) & 31));
}
static void spin_end(Obj *o, int misses, int ok) {
    if (ok) __atomic_store_n(&o->spin_misses, 0, __ATOMIC_RELAXED);
    else if (misses < 4) __atomic_store_n(&o->spin_misses, misses + 1, __ATOMIC_RELAXED);
}
static void spin_until_set(Obj *o, volatile int *flag) {
    int misses;
    if (*flag > 0 || !spin_begin(o, &misses)) return;
    const int64_t end = hos_now_ns() + spin_ns();
    for (;;) {
        for (int i = 0; i < 16; i++) {
            if (*flag > 0) {
                spin_end(o, misses, 1);
                return;
            }
            _mm_pause();
        }
        if (hos_now_ns() >= end) {
            spin_end(o, misses, 0);
            return;
        }
    }
}
static void spin_until_free(Obj *o) {
    int misses;
    if (!__atomic_load_n(&o->owner, __ATOMIC_RELAXED) || !spin_begin(o, &misses)) return;
    const int64_t end = hos_now_ns() + spin_ns();
    for (;;) {
        for (int i = 0; i < 16; i++) {
            if (!__atomic_load_n(&o->owner, __ATOMIC_RELAXED)) {
                spin_end(o, misses, 1);
                return;
            }
            _mm_pause();
        }
        if (hos_now_ns() >= end) {
            spin_end(o, misses, 0);
            return;
        }
    }
}
#else
static void spin_until_set(Obj *o, volatile int *flag) { (void)o; (void)flag; }
static void spin_until_free(Obj *o) { (void)o; }
#endif

/* ---- mutex ----------------------------------------------------------------------------------------------- */
/* Mutexes: the owner is taken with one compare-and-swap and given back with one exchange; the SRW lock and condition
   variable are only for threads that must sleep (mwait counts them, and unlock wakes only then). The engine locks
   mutexes all the time (its job queues lock one per item); an uncontended lock and unlock were two SRW lock pairs and
   a wake. No wake-up is lost: a sleeper raises mwait, then tries the CAS, under m->lk; an unlocker exchanges the owner,
   then reads mwait (both sequentially consistent): either it sees the sleeper and takes m->lk (held until the sleeper
   sleeps) to wake it, or the sleeper's CAS sees the mutex free. */
/* (EvilOOT, 11-07) Horizon hands a mutex to its waiters: a condition variable's signal makes the woken thread one of
   the mutex's waiters in the kernel, and the unlock gives the mutex to it. Here any thread could take it first: the
   movie player's thread signalled its decoder to stop, unlocked, locked again before the decoder had the mutex, and
   joined it holding the mutex: a freeze after Load about one start in four. A signal now reserves the mutex for the
   thread it wakes (reserved): others cannot take it until that thread has. */
static int mutex_take(Obj *m, HosThread *self) {
    if (__atomic_load_n(&m->reserved, __ATOMIC_SEQ_CST) > 0) return 0;   /* (owed to a woken waiter) */
    HosThread *none = NULL;
    return __atomic_compare_exchange_n(&m->owner, &none, self, 0, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED);
}
static int mutex_take_owed(Obj *m, HosThread *self) {   /* (the woken waiter the mutex is reserved for) */
    HosThread *none = NULL;
    if (!__atomic_compare_exchange_n(&m->owner, &none, self, 0, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED)) return 0;
    __atomic_sub_fetch(&m->reserved, 1, __ATOMIC_SEQ_CST);
    return 1;
}
static void mutex_give(Obj *m) {   /* (the owner's count already 0) */
    __atomic_exchange_n(&m->owner, (HosThread *)NULL, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&m->mwait, __ATOMIC_SEQ_CST)) {
        HOS_JT(JT_MX_GIVE, m->key, hos_jt_lr());
        AcquireSRWLockExclusive(&m->lk);
        ReleaseSRWLockExclusive(&m->lk);
        /* (all of them while one is owed it: woken alone, another sleeper would fail its take and sleep again) */
        if (__atomic_load_n(&m->reserved, __ATOMIC_SEQ_CST) > 0) WakeAllConditionVariable(&m->cv);
        else WakeConditionVariable(&m->cv);
    }
}
static void mutex_lock(Obj *m, uint64_t guest, Ctx *c);
/* the lock at the end of a condition variable wait: owed = the signal that woke it reserved the mutex for it */
static void mutex_lock_owed(Obj *m, uint64_t guest, int owed) {
    if (!owed) { mutex_lock(m, guest, NULL); return; }
    HosThread *self = hos_self();
    if (mutex_take_owed(m, self)) { m->count = 1; return; }
    HOS_JT(JT_MX_WAIT_B, m->key, hos_jt_lr());
    AcquireSRWLockExclusive(&m->lk);
    __atomic_add_fetch(&m->mwait, 1, __ATOMIC_SEQ_CST);
    while (!mutex_take_owed(m, self)) hos_cv_sleep(&m->cv, &m->lk, 2000);
    __atomic_sub_fetch(&m->mwait, 1, __ATOMIC_SEQ_CST);
    ReleaseSRWLockExclusive(&m->lk);
    m->count = 1;
    HOS_JT(JT_MX_WAIT_E, m->key, 0);
}
static int handoff_on(void) {   /* HOS_NO_HANDOFF=1: the old way (any thread may take a mutex a signal's waiter is owed) */
    static int v = -1;
    if (v < 0) v = getenv("HOS_NO_HANDOFF") ? 0 : 1;
    return v;
}
/* a waiter in: (cv->lk held) */
static void cv_enter(Obj *cv, Obj *m) {
    if (cv->cv_waiting && cv->cv_mutex != m) cv->cv_mixed = 1;
    if (!cv->cv_waiting) cv->cv_mixed = 0;
    cv->cv_mutex = m;
    __atomic_add_fetch(&cv->cv_waiting, 1, __ATOMIC_SEQ_CST);
}
/* a waiter out (cv->lk held): whether a signal reserved its mutex m for it. A reservation made on another mutex (a
   waiter with a different one came in after the signal) is given back: never left owed to nobody */
static int cv_leave(Obj *cv, Obj *m) {
    __atomic_sub_fetch(&cv->cv_waiting, 1, __ATOMIC_SEQ_CST);
    if (cv->cv_owed <= 0) return 0;
    Obj *r = cv->cv_owed_mutex[--cv->cv_owed];
    if (r == m) return 1;
    __atomic_sub_fetch(&r->reserved, 1, __ATOMIC_SEQ_CST);
    return 0;
}
/* a signal (cv->lk held): the mutex reserved for the waiter it wakes */
static void cv_reserve(Obj *cv) {
    if (!handoff_on() || cv->cv_mixed || !cv->cv_mutex || cv->cv_waiting <= cv->cv_owed || cv->cv_owed >= 8) return;
    cv->cv_owed_mutex[cv->cv_owed++] = cv->cv_mutex;
    __atomic_add_fetch(&cv->cv_mutex->reserved, 1, __ATOMIC_SEQ_CST);
}
static void mutex_lock(Obj *m, uint64_t guest, Ctx *c) {
    HosThread *self = hos_self();
    if (__atomic_load_n(&m->owner, __ATOMIC_RELAXED) == self) { m->count++; return; }
    if (mutex_take(m, self)) { m->count = 1; return; }
    spin_until_free(m);
    if (mutex_take(m, self)) { m->count = 1; return; }
    /* HOS_MUTEX_TRACE=<ms> (diagnostic): waits longer than that are logged with the thread that held the mutex */
    static int trace_ms = -1;
    if (trace_ms < 0) { const char *e = getenv("HOS_MUTEX_TRACE"); trace_ms = e ? atoi(e) : 0; }
    HosThread *holder = __atomic_load_n(&m->owner, __ATOMIC_RELAXED);
    const int64_t t0 = trace_ms && holder ? hos_now_ns() : 0;
    HOS_JT(JT_MX_WAIT_B, m->key, c ? c->x[30] : hos_jt_lr());
    AcquireSRWLockExclusive(&m->lk);
    __atomic_add_fetch(&m->mwait, 1, __ATOMIC_SEQ_CST);
    {   /* (EvilOOT, 11-07: a wait of over 10 s says who holds the mutex, once per wait: the freeze after Load) */
        int64_t told_at = hos_now_ns() + 10000000000ll;
        while (!mutex_take(m, self)) {
            hos_cv_sleep(&m->cv, &m->lk, 2000);
            if (told_at && hos_now_ns() > told_at) {
                HosThread *h = __atomic_load_n(&m->owner, __ATOMIC_RELAXED);
                hos_log("mutex %#llx (obj %p): %s waiting 10 s; held by %s (count %d, %d waiting)", (unsigned long long)guest, (void *)m,
                        hos_thread_name(self), h ? hos_thread_name(h) : "nobody", m->count, (int)m->mwait);
                told_at = 0;
            }
        }
    }
    __atomic_sub_fetch(&m->mwait, 1, __ATOMIC_SEQ_CST);
    ReleaseSRWLockExclusive(&m->lk);
    m->count = 1;
    HOS_JT(JT_MX_WAIT_E, m->key, 0);
    if (t0) {
        const int64_t waited = hos_now_ns() - t0;
        static volatile LONG logged;
        if (waited > (int64_t)trace_ms * 1000000 && InterlockedIncrement(&logged) <= 60)
            hos_log("mutex %#llx: waited %.1f ms (lr %#llx); held by %s", (unsigned long long)guest, waited / 1e6,
                    (unsigned long long)(c ? c->x[30] : 0), hos_thread_name(holder));
    }
}

static int mutex_unlock(Obj *m) {   /* returns the count it had */
    if (__atomic_load_n(&m->owner, __ATOMIC_RELAXED) != hos_self()) return m->count;
    const int had = m->count;
    if (--m->count == 0) mutex_give(m);
    return had;
}
/* a condition variable's wait: the mutex given back whatever its count; the count it had */
static int mutex_release_all(Obj *m) {
    const int count = m->count;
    m->count = 0;
    mutex_give(m);
    return count;
}

/* (EvilOOT, 11-07) HOS_MUTEX_WATCH=<guest address>: every operation on that mutex, and the signals of the condition
   variables waited on with it, logged with the thread and the caller (lr). The freeze after Load: MovieOperateThread
   holds 0x106a387d58 and joins VideoDecoderThread, which waits for it on its way out of a condition variable wait. */
static uint64_t watch_mutex(void) {
    static int looked;
    static uint64_t addr;
    if (!looked) { const char *e = getenv("HOS_MUTEX_WATCH"); addr = e ? strtoull(e, NULL, 16) : 0; looked = 1; }
    return addr;
}
static volatile uint64_t watch_cvs[8];
static void watch_log(const char *what, uint64_t m, uint64_t cv, Ctx *c, Obj *o) {
    HosThread *self = hos_self(), *own = o ? __atomic_load_n(&o->owner, __ATOMIC_RELAXED) : NULL;
    hos_log("watch %s: mutex %#llx cv %#llx by %s (lr %#llx); owner %s count %d", what, (unsigned long long)m,
            (unsigned long long)cv, self ? hos_thread_name(self) : "?", (unsigned long long)(c ? c->x[30] : 0),
            own ? hos_thread_name(own) : "none", o ? o->count : -1);
}
static int watched(uint64_t m) { return m && m == watch_mutex(); }
static int watched_cv(uint64_t cv) {
    if (!watch_mutex()) return 0;
    for (int i = 0; i < 8; i++) if (watch_cvs[i] == cv) return 1;
    return 0;
}

HLE(_ZN2nn2os15InitializeMutexEPNS0_9MutexTypeEbi) {
    fresh(ARG(0), K_MUTEX);
    if (watched(ARG(0))) watch_log("init", ARG(0), 0, c, NULL);
}
HLE(_ZN2nn2os13FinalizeMutexEPNS0_9MutexTypeE) {
    if (watched(ARG(0))) watch_log("finalize", ARG(0), 0, c, NULL);
    drop(ARG(0));
}
HLE(_ZN2nn2os9LockMutexEPNS0_9MutexTypeE) {
    Obj *m = obj(ARG(0), K_MUTEX);
    if (watched(ARG(0))) watch_log("lock", ARG(0), 0, c, m);
    mutex_lock(m, ARG(0), c);
    if (watched(ARG(0))) watch_log("locked", ARG(0), 0, c, m);
}
HLE(_ZN2nn2os11UnlockMutexEPNS0_9MutexTypeE) {
    Obj *m = obj(ARG(0), K_MUTEX);
    if (watched(ARG(0))) watch_log("unlock", ARG(0), 0, c, m);
    mutex_unlock(m);
}
HLE(_ZN2nn2os12TryLockMutexEPNS0_9MutexTypeE) {
    Obj *m = obj(ARG(0), K_MUTEX);
    HosThread *self = hos_self();
    if (__atomic_load_n(&m->owner, __ATOMIC_RELAXED) == self) { m->count++; RET(1); return; }
    const int ok = mutex_take(m, self);
    if (ok) m->count = 1;
    if (watched(ARG(0))) watch_log(ok ? "trylock ok" : "trylock failed", ARG(0), 0, c, m);
    RET(ok);
}
HLE(_ZN2nn2os28IsMutexLockedByCurrentThreadEPKNS0_9MutexTypeE) {
    RET(__atomic_load_n(&obj(ARG(0), K_MUTEX)->owner, __ATOMIC_RELAXED) == hos_self());
}

/* ---- condition variable ---------------------------------------------------------------------------------- */
HLE(_ZN2nn2os27InitializeConditionVariableEPNS0_21ConditionVariableTypeE) { fresh(ARG(0), K_COND); }
HLE(_ZN2nn2os25FinalizeConditionVariableEPNS0_21ConditionVariableTypeE) { drop(ARG(0)); }
HLE(_ZN2nn2os23SignalConditionVariableEPNS0_21ConditionVariableTypeE) {
    Obj *cv = obj(ARG(0), K_COND);
    if (watched_cv(ARG(0))) watch_log("signal", watch_mutex(), ARG(0), c, NULL);
    HOS_JT(JT_CV_SIGNAL, ARG(0), c->x[30]);
    /* TICK-062 B1, HOS_CV_SIGNAL_FAST=1: a signal with no waiter changes nothing a later wait can see, so it returns before
       taking cv->lk. No wake is lost: (1) a waiter registers (cv_waiting++, seq_cst) under cv->lk BEFORE it releases the guest
       mutex (mutex_release_all) and before it sleeps, and reads cv->gen before registering. (2) A signal the guest orders
       after a wait's registration (it took the mutex the waiter released, or any release/acquire chain from it) reads
       cv_waiting with a seq_cst load after that, so it sees >= 1 and takes the slow path below, exactly as before. (3) A
       signal not ordered with the registration (no mutex, truly concurrent) may read 0: that is the signal ordered before the
       wait, which the slow path also loses (it bumps gen before the waiter reads gen, so the waiter sleeps on). (4) With no
       waiter the slow path only bumps gen (compared only as a delta by waiters that registered later) and cv_reserve (a no-op
       with cv_waiting <= cv_owed, owed being 0 with no waiter) and wakes nobody. The wake order of waiters is untouched. */
    static int fast = -1;
    if (fast < 0) fast = getenv("HOS_CV_SIGNAL_FAST") && atoi(getenv("HOS_CV_SIGNAL_FAST")) != 0;
    if (fast && !__atomic_load_n(&cv->cv_waiting, __ATOMIC_SEQ_CST)) return;
    AcquireSRWLockExclusive(&cv->lk);
    cv_reserve(cv);
    cv->gen++;
    ReleaseSRWLockExclusive(&cv->lk);
    WakeConditionVariable(&cv->cv);
}
HLE(_ZN2nn2os21WaitConditionVariableEPNS0_21ConditionVariableTypeEPNS0_9MutexTypeE) {
    Obj *cv = obj(ARG(0), K_COND), *m = obj(ARG(1), K_MUTEX);
    const int w = watched(ARG(1));
    if (w) {
        int i = 0;
        while (i < 8 && watch_cvs[i] && watch_cvs[i] != ARG(0)) i++;
        if (i < 8) watch_cvs[i] = ARG(0);
        watch_log("cv wait", ARG(1), ARG(0), c, m);
    }
    HOS_JT(JT_CV_WAIT_B, ARG(0), c->x[30]);
    AcquireSRWLockExclusive(&cv->lk);
    uint64_t gen = cv->gen;
    cv_enter(cv, m);
    /* release the guest mutex fully while holding the condvar's lock: a signal cannot slip in between */
    const int count = mutex_release_all(m);
    while (cv->gen == gen) hos_cv_sleep(&cv->cv, &cv->lk, INFINITE);
    const int owed = cv_leave(cv, m);
    ReleaseSRWLockExclusive(&cv->lk);
    HOS_JT(JT_CV_WAIT_E, ARG(0), 2);
    if (w) watch_log(owed ? "cv woken, owed the mutex" : "cv woken", ARG(1), ARG(0), c, m);
    mutex_lock_owed(m, ARG(1), owed);
    m->count = count;
    if (w) watch_log("cv relocked", ARG(1), ARG(0), c, m);
}

/* ---- events (EventType, LightEventType, SystemEventType share this) ------------------------------------------ */
static void event_init(uint64_t key, int signaled, int clear_mode) {
    Obj *e = fresh(key, K_EVENT);
    e->signaled = signaled;
    e->autoclear = clear_mode == 1;   /* EventClearMode_AutoClear = 1, ManualClear = 0 */
}
/* (longshot 7daafa7a, #1553, and its review fdee2857) HOS_EVENT_FAST=0: an event is signalled, waited on and cleared under
   its lock, and every signal wakes every sleeper, as before. By default readiness is one atomic word: a signal sets it
   and takes e->lk only when a sleeper has registered (mwait, raised under e->lk before the sleeper's last look), a
   signal of an event already set does nothing more, and a waiter claims an auto-clear event with one compare-exchange,
   so a wait that finds the event ready, and WaitAny's scan under mw_lock, touch no lock. With one sleeper the signal
   wakes one; with several it wakes all: a woken sleeper takes a virtual core before it looks (hos_cv_sleep), and the
   host's one pick may be a thread pinned to a busy core while another sleeper's core is idle; the compare-exchange
   awards the signal to one of those that run. */
static int event_fast(void) {
    static int v = -1;
    int on = __atomic_load_n(&v, __ATOMIC_RELAXED);
    if (on < 0) {
        const char *e = getenv("HOS_EVENT_FAST");
        __atomic_store_n(&v, on = !(e && !strcmp(e, "0")), __ATOMIC_RELAXED);
    }
    return on;
}
/* Ready now? Consumes an auto-clear event's signal. No sleep, no spin, no wake-latency note: for WaitAny's scan, which
   holds mw_lock and may make no scheduling point (vcore checkpoint, yield, sleep) there */
static int event_peek(Obj *e) {
    if (!event_fast()) {
        AcquireSRWLockExclusive(&e->lk);
        const int got = e->signaled;
        if (got && e->autoclear) e->signaled = 0;
        ReleaseSRWLockExclusive(&e->lk);
        return got;
    }
    if (!__atomic_load_n(&e->signaled, __ATOMIC_SEQ_CST)) return 0;
    if (!e->autoclear) return 1;
    int ready = 1;
    return __atomic_compare_exchange_n(&e->signaled, &ready, 0, 0, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED);
}
static void event_signal(Obj *e) {
    HOS_JT(JT_EV_SIGNAL, e->key, hos_jt_lr());
    if (!event_fast()) {
        AcquireSRWLockExclusive(&e->lk);
        e->signaled = 1;
        if (wake_lat_on()) e->sig_ns = hos_now_ns();
        ReleaseSRWLockExclusive(&e->lk);
        WakeAllConditionVariable(&e->cv);
        poke_multiwait(e);
        return;
    }
    if (wake_lat_on()) __atomic_store_n(&e->sig_ns, hos_now_ns(), __ATOMIC_RELAXED);
    if (__atomic_exchange_n(&e->signaled, 1, __ATOMIC_SEQ_CST)) return;
    if (__atomic_load_n(&e->mwait, __ATOMIC_SEQ_CST)) {
        /* A sleeper registers, then looks again under e->lk; this publishes, then reads mwait. Taking e->lk orders the
           wake after that sleeper's unlock and sleep */
        AcquireSRWLockExclusive(&e->lk);
        if (__atomic_load_n(&e->mwait, __ATOMIC_RELAXED) == 1) WakeConditionVariable(&e->cv);
        else WakeAllConditionVariable(&e->cv);
        ReleaseSRWLockExclusive(&e->lk);
    }
    poke_multiwait(e);
}
static void event_clear(Obj *e) {
    if (!event_fast()) {
        AcquireSRWLockExclusive(&e->lk);
        e->signaled = 0;
        ReleaseSRWLockExclusive(&e->lk);
        return;
    }
    __atomic_store_n(&e->signaled, 0, __ATOMIC_SEQ_CST);
}

/* HOS_WAKE_LAT=1 (diagnostic): for event and message queue waits by thread, every 5 s: how many found it ready at once,
   after spinning, or after sleeping, and for the sleepers the time from the signal to running again (a hand-off's
   cost on the frame's chain of threads) */
static int wake_lat_on(void) {
    static int on = -1;
    if (on < 0) on = getenv("HOS_WAKE_LAT") != NULL;
    return on;
}
static void wake_lat_note(int how, int64_t lat_ns) {   /* how: 0 ready, 1 spun, 2 slept */
    static SRWLOCK lk = SRWLOCK_INIT;
    static struct { const char *thread; int64_t n[3], lat, max; } tab[32];
    static int64_t last;
    const char *thread = hos_thread_name(hos_self());
    AcquireSRWLockExclusive(&lk);
    int i = 0;
    while (i < 32 && tab[i].thread && tab[i].thread != thread) i++;
    if (i < 32) {
        tab[i].thread = thread;
        tab[i].n[how]++;
        if (how == 2) {
            tab[i].lat += lat_ns;
            if (lat_ns > tab[i].max) tab[i].max = lat_ns;
        }
    }
    const int64_t now = hos_now_ns();
    if (now - last > 5000000000LL) {
        last = now;
        for (int k = 0; k < 32 && tab[k].thread; k++)
            if (tab[k].n[2] > 100)
                hos_log("wake: %s: %lld ready, %lld after spinning, %lld after sleeping (signal to running %.1f us average, "
                        "%.0f us longest)", tab[k].thread, (long long)tab[k].n[0], (long long)tab[k].n[1],
                        (long long)tab[k].n[2], tab[k].lat / 1e3 / (double)tab[k].n[2], tab[k].max / 1e3);
        memset(tab, 0, sizeof tab);
    }
    ReleaseSRWLockExclusive(&lk);
}

static int event_wait(Obj *e, int64_t timeout_ns, int try_only) {
    if (event_fast()) {
        if (event_peek(e)) {
            if (!try_only && wake_lat_on()) wake_lat_note(0, 0);
            return 1;
        }
        if (try_only) return 0;
        const int64_t now = timeout_ns > 0 ? hos_now_ns() : 0;
        const int64_t until = timeout_ns > INT64_MAX - now ? INT64_MAX : now + timeout_ns;
        const uint64_t slack_lr = hos_jt_lr();   /* (PIPE2 stage 0: hos_slack.c) */
        const int64_t slack_t0 = now ? now : hos_now_ns();
        HOS_JT(JT_EV_WAIT_B, e->key, slack_lr);
        spin_until_set(e, &e->signaled);
        int got = event_peek(e), slept = 0;
        int64_t signaled_at = 0;
        if (!got) {
            HOS_JT(JT_SPIN_E, e->key, 0);
            AcquireSRWLockExclusive(&e->lk);
            __atomic_add_fetch(&e->mwait, 1, __ATOMIC_SEQ_CST);
            while (!(got = event_peek(e))) {
                if (timeout_ns > 0) {
                    if (!wait_until(e, until)) break;
                } else {
                    hos_cv_sleep(&e->cv, &e->lk, INFINITE);
                }
                slept = 1;
            }
            if (got && slept && wake_lat_on()) signaled_at = __atomic_load_n(&e->sig_ns, __ATOMIC_RELAXED);
            __atomic_sub_fetch(&e->mwait, 1, __ATOMIC_SEQ_CST);
            ReleaseSRWLockExclusive(&e->lk);
        }
        if (got && wake_lat_on()) wake_lat_note(slept ? 2 : 1, slept ? hos_now_ns() - signaled_at : 0);
        HOS_JT(JT_EV_WAIT_E, e->key, (slept ? 2 : got ? 1 : 0) | (got ? 0 : 4));
        hos_slack_wait(HOS_SLACK_EVENT, slack_lr, hos_now_ns() - slack_t0);
        return got;
    }
    int64_t deadline = timeout_ns > 0 ? hos_now_ns() + timeout_ns : 0;
    const int was_set = e->signaled > 0;
    const int64_t slack_t0 = try_only || was_set ? 0 : hos_now_ns();   /* (PIPE2 stage 0: hos_slack.c) */
    if (!try_only) HOS_JT(JT_EV_WAIT_B, e->key, hos_jt_lr());
    if (!try_only) spin_until_set(e, &e->signaled);
    int slept = 0;
    AcquireSRWLockExclusive(&e->lk);
    const int spun = !was_set && e->signaled;
    if (!try_only && !e->signaled) HOS_JT(JT_SPIN_E, e->key, 0);
    while (!e->signaled) {
        if (try_only || (timeout_ns > 0 && !wait_until(e, deadline))) break;
        if (timeout_ns <= 0) hos_cv_sleep(&e->cv, &e->lk, INFINITE);
        slept = 1;
    }
    int got = e->signaled;
    if (got && !try_only && wake_lat_on()) wake_lat_note(slept ? 2 : spun ? 1 : 0, slept ? hos_now_ns() - e->sig_ns : 0);
    if (got && e->autoclear) e->signaled = 0;
    ReleaseSRWLockExclusive(&e->lk);
    if (!try_only) HOS_JT(JT_EV_WAIT_E, e->key, (slept ? 2 : spun ? 1 : 0) | (got ? 0 : 4));
    if (slack_t0) hos_slack_wait(HOS_SLACK_EVENT, hos_jt_lr(), hos_now_ns() - slack_t0);
    return got;
}

/* SignalEvent from host code (any host thread): devices the OS layer emulates, the video decoder for one. */
void hos_event_signal(uint64_t guest_event) { event_signal(obj(guest_event, K_EVENT)); }

HLE(_ZN2nn2os15InitializeEventEPNS0_9EventTypeEbNS0_14EventClearModeE) { event_init(ARG(0), (int)(ARG(1) & 1), (int)ARG(2)); }
HLE(_ZN2nn2os13FinalizeEventEPNS0_9EventTypeE) { drop(ARG(0)); }
HLE(_ZN2nn2os11SignalEventEPNS0_9EventTypeE) { event_signal(obj(ARG(0), K_EVENT)); }
HLE(_ZN2nn2os10ClearEventEPNS0_9EventTypeE) { event_clear(obj(ARG(0), K_EVENT)); }

/* HOS_WAIT_LOG=1 (diagnostic): event waits by guest caller and thread every 5 s (count, total, longest), the
   longest first: what a thread blocks on */
static int logged_wait(Ctx *c, Obj *e, int64_t timeout_ns, int try_only, const char *what) {
    static int on = -1, long_waits = -1;
    if (on < 0) on = getenv("HOS_WAIT_LOG") != NULL;
    /* HOS_LONG_WAITS=1 (diagnostic): an untimed wait still blocked after 5 s is logged (thread, caller), then goes on:
       what a stuck game waits for */
    if (long_waits < 0) long_waits = getenv("HOS_LONG_WAITS") != NULL;
    if (long_waits && !try_only && timeout_ns == 0) {
        static int logged;
        if (event_wait(e, 5000000000LL, 0)) return 1;
        if (logged++ < 64) hos_log("wait: %s blocked 5 s on a %s event %#llx (lr %#llx)", hos_thread_name(hos_self()), what,
                (unsigned long long)e->key, (unsigned long long)c->x[30]);
        const int r = event_wait(e, 0, 0);
        if (logged < 64) hos_log("wait: %s's %s event %#llx came (lr %#llx)", hos_thread_name(hos_self()), what,
                (unsigned long long)e->key, (unsigned long long)c->x[30]);
        return r;
    }
    if (!on || try_only) return event_wait(e, timeout_ns, try_only);
    const int64_t t0 = hos_now_ns();
    const int r = event_wait(e, timeout_ns, try_only);
    const int64_t took = hos_now_ns() - t0;
    static SRWLOCK lk = SRWLOCK_INIT;
    static struct { uint64_t lr; const char *thread, *what; int64_t n, total, max; } tab[128];
    static int64_t last;
    const char *thread = hos_thread_name(hos_self());
    AcquireSRWLockExclusive(&lk);
    int i = 0;
    while (i < 128 && tab[i].lr && !(tab[i].lr == c->x[30] && tab[i].thread == thread)) i++;
    if (i < 128) {
        tab[i].lr = c->x[30];
        tab[i].thread = thread;
        tab[i].what = what;
        tab[i].n++;
        tab[i].total += took;
        if (took > tab[i].max) tab[i].max = took;
    }
    const int64_t now = hos_now_ns();
    if (now - last > 5000000000LL) {
        last = now;
        for (int k = 0; k < 12; k++) {   /* the 12 longest totals */
            int best = -1;
            for (int j = 0; j < 128 && tab[j].lr; j++)
                if (tab[j].n && (best < 0 || tab[j].total > tab[best].total)) best = j;
            if (best < 0) break;
            hos_log("wait: %s %s lr %#llx: %lld waits, %.1f ms in all, longest %.2f ms", tab[best].thread ? tab[best].thread : "?",
                    tab[best].what, (unsigned long long)tab[best].lr, (long long)tab[best].n, tab[best].total / 1e6,
                    tab[best].max / 1e6);
            tab[best].n = 0;
        }
        memset(tab, 0, sizeof tab);
    }
    ReleaseSRWLockExclusive(&lk);
    return r;
}

HLE(_ZN2nn2os20InitializeLightEventEPNS0_14LightEventTypeEbNS0_14EventClearModeE) { event_init(ARG(0), (int)(ARG(1) & 1), (int)ARG(2)); }
HLE(_ZN2nn2os18FinalizeLightEventEPNS0_14LightEventTypeE) { drop(ARG(0)); }
/* HOS_WAIT_WHO=<thread name> (diagnostic): which threads (and guest callers) signal the light events that thread
   waits on, every 5 s: the other end of its waits */
static const char *who_thread;
static uint64_t who_keys[64];
static int nwho_keys;
static void who_note_wait(Ctx *c, uint64_t key) {   /* HOS_WAIT_WHO_LR=<hex>: only waits from that caller */
    static int on = -1;
    static uint64_t only_lr;
    if (on < 0) {
        who_thread = getenv("HOS_WAIT_WHO");
        on = who_thread != NULL;
        const char *l = getenv("HOS_WAIT_WHO_LR");
        only_lr = l ? strtoull(l, NULL, 16) : 0;
    }
    if (!on || strcmp(hos_thread_name(hos_self()), who_thread) || (only_lr && c->x[30] != only_lr)) return;
    for (int i = 0; i < nwho_keys; i++)
        if (who_keys[i] == key) return;
    static int next;
    if (nwho_keys < 64) who_keys[nwho_keys++] = key;
    else who_keys[next++ & 63] = key;
}
static void who_note_signal(Ctx *c, uint64_t key) {
    if (!who_thread) return;
    int hit = 0;
    for (int i = 0; i < nwho_keys && !hit; i++) hit = who_keys[i] == key;
    if (!hit) return;
    static SRWLOCK lk = SRWLOCK_INIT;
    static struct { uint64_t key, lr; const char *thread; int64_t n; } tab[64];
    static int64_t last;
    const char *thread = hos_thread_name(hos_self());
    AcquireSRWLockExclusive(&lk);
    int i = 0;
    while (i < 64 && tab[i].key && !(tab[i].key == key && tab[i].lr == c->x[30] && tab[i].thread == thread)) i++;
    if (i < 64) {
        tab[i].key = key, tab[i].lr = c->x[30], tab[i].thread = thread;
        tab[i].n++;
    }
    const int64_t now = hos_now_ns();
    if (now - last > 5000000000LL) {
        last = now;
        for (int k = 0; k < 64 && tab[k].key; k++)
            hos_log("who: %s's event %#llx signaled by %s (lr %#llx) %lld times", who_thread,
                    (unsigned long long)tab[k].key, tab[k].thread, (unsigned long long)tab[k].lr, (long long)tab[k].n);
        memset(tab, 0, sizeof tab);
    }
    ReleaseSRWLockExclusive(&lk);
}
/* (hookshot, TICK-014) The real-time step's frame rate (nn_vi.c realtime_step; 0: none). The game sets the graphics
   module's nominal fps (+0x2c8) back to 60 each frame when it is over 60, so the rate written at the present was lost
   above 60 and every frame stepped a whole 1/60 s: at 68 fps the game ran 13% fast, 2x at 120. f_80706be0 signals this
   light event (lr 0x80706c88) right before it reads the rate for the frame's step (60 / +0x2c8), with the module in x21:
   the rate is written there, after the game's own write */
volatile int hos_realtime_fps;
HLE(_ZN2nn2os16SignalLightEventEPNS0_14LightEventTypeE) {
    if (c->x[30] == 0x80706c88 && hos_realtime_fps && c->x[21]) G32(c->x[21] + 0x2c8) = (uint32_t)hos_realtime_fps;
    who_note_signal(c, ARG(0));
    event_signal(obj(ARG(0), K_EVENT));
}
HLE(_ZN2nn2os15ClearLightEventEPNS0_14LightEventTypeE) { event_clear(obj(ARG(0), K_EVENT)); }
/* HOS_PROFILE_GATE=<thread name part>:<lr hex> (diagnostic, with HOS_PROFILE): the profiler samples only while that
   thread waits on a light event from that caller (hos_prof.c): what the other threads run while it waits, the frame's
   critical path when it is the one the frame waits for */
volatile long hos_prof_gate;
static int prof_gate_match(Ctx *c) {
    static int on = -1;
    static char thread[64];
    static uint64_t lr;
    if (on < 0) {
        const char *e = getenv("HOS_PROFILE_GATE"), *colon = e ? strchr(e, ':') : NULL;
        on = colon && colon - e < (long)sizeof thread;
        if (on) {
            memcpy(thread, e, (size_t)(colon - e));
            thread[colon - e] = 0;
            lr = strtoull(colon + 1, NULL, 16);
        }
    }
    return on && c->x[30] == lr && strstr(hos_thread_name(hos_self()), thread) != NULL;
}
/* (HeyListen, TICK-054) HOS_PRECOPY_KICK=1: when the game's main thread leaves its end-of-frame wait (OoT's f_83acfb90,
   lr 0x83acfcf4: the last BaseProc stage is done, every job thread's writes of the frame are final, and the main thread's
   draw code and its submits are still 2-4 ms away), the renderer's capture pre-copy thread is kicked (rx_backend.c
   rx_precopy_kick, with RX_VK_CAPTURE_PRECOPY=1 RX_VK_PRECOPY_KICK=1): the frame's pages are copied while the job threads
   idle, and the submit copies only what was written since. */
static int precopy_kick_lr(void) {
    static int v = -1;
    if (v < 0) v = getenv("HOS_PRECOPY_KICK") && atoi(getenv("HOS_PRECOPY_KICK")) != 0;
    return v;
}
HLE(_ZN2nn2os14WaitLightEventEPNS0_14LightEventTypeE) {
    who_note_wait(c, ARG(0));
    const int gate = prof_gate_match(c);
    if (gate) __atomic_add_fetch(&hos_prof_gate, 1, __ATOMIC_SEQ_CST);
    logged_wait(c, obj(ARG(0), K_EVENT), 0, 0, "light");
    if (gate) __atomic_sub_fetch(&hos_prof_gate, 1, __ATOMIC_SEQ_CST);
    if (c->x[30] == 0x83acfcf4ULL && precopy_kick_lr()) { void rx_precopy_kick(void); rx_precopy_kick(); }
}
HLE(_ZN2nn2os19TimedWaitLightEventEPNS0_14LightEventTypeENS_8TimeSpanE) {
    RET(event_wait(obj(ARG(0), K_EVENT), (int64_t)ARG(1) > 0 ? (int64_t)ARG(1) : 1, (int64_t)ARG(1) <= 0));
}

/* System events are created by other HLE APIs (vsync, audio device changes ...) with hos_system_event_init. */
void hos_system_event_init(uint64_t key, int autoclear) { event_init(key, 0, autoclear); }
void hos_system_event_signal(uint64_t key) { event_signal(obj(key, K_EVENT)); }
HLE(_ZN2nn2os18DestroySystemEventEPNS0_15SystemEventTypeE) { drop(ARG(0)); }
HLE(_ZN2nn2os16ClearSystemEventEPNS0_15SystemEventTypeE) { event_clear(obj(ARG(0), K_EVENT)); }
HLE(_ZN2nn2os15WaitSystemEventEPNS0_15SystemEventTypeE) { logged_wait(c, obj(ARG(0), K_EVENT), 0, 0, "system"); }
HLE(_ZN2nn2os18TryWaitSystemEventEPNS0_15SystemEventTypeE) { RET(event_wait(obj(ARG(0), K_EVENT), 0, 1)); }

/* ---- timer events ------------------------------------------------------------------------------------------ */
HLE(_ZN2nn2os20InitializeTimerEventEPNS0_14TimerEventTypeENS0_14EventClearModeE) {
    Obj *t = fresh(ARG(0), K_TIMER);
    t->autoclear = (int)ARG(1) == 1;
}
HLE(_ZN2nn2os18FinalizeTimerEventEPNS0_14TimerEventTypeE) { drop(ARG(0)); }
/* StartPeriodicTimerEvent(TimerEventType*, TimeSpan first, TimeSpan interval) */
HLE(_ZN2nn2os23StartPeriodicTimerEventEPNS0_14TimerEventTypeENS_8TimeSpanES3_) {
    Obj *t = obj(ARG(0), K_TIMER);
    AcquireSRWLockExclusive(&t->lk);
    t->due_ns = hos_now_ns() + (int64_t)ARG(1);
    t->period_ns = (int64_t)ARG(2);
    t->signaled = 0;
    ReleaseSRWLockExclusive(&t->lk);
    WakeAllConditionVariable(&t->cv);   /* (a first wait that beat this start sleeps on the cv) */
    poke_multiwait(t);
}
HLE(_ZN2nn2os14WaitTimerEventEPNS0_14TimerEventTypeE) {
    Obj *t = obj(ARG(0), K_TIMER);
    AcquireSRWLockExclusive(&t->lk);
    while (!t->due_ns) hos_cv_sleep(&t->cv, &t->lk, INFINITE);   /* (the rumble thread can wait before the start, a pad connected at boot) */
    int64_t due = t->due_ns;
    ReleaseSRWLockExclusive(&t->lk);
    /* (chrispository, PR 55: a first wait before the start blocks until it, as on Horizon) */
    hos_sleep_ns(due - hos_now_ns());
    AcquireSRWLockExclusive(&t->lk);
    if (t->period_ns > 0) {
        int64_t now = hos_now_ns();
        while (t->due_ns <= now) t->due_ns += t->period_ns;   /* skip missed periods, as a hardware timer would */
    }
    ReleaseSRWLockExclusive(&t->lk);
}

/* ---- semaphores (normal and light) ------------------------------------------------------------------------ */
static void sema_init(uint64_t key, int initial, int max) {
    Obj *s = fresh(key, K_SEMA);
    s->sem = initial;
    s->sem_max = max;
}
static void sema_acquire(Obj *s) {
    const int jt = s->sem <= 0;
    if (jt) HOS_JT(JT_Q_WAIT_B, s->key, hos_jt_lr());
    spin_until_set(s, &s->sem);
    AcquireSRWLockExclusive(&s->lk);
    while (s->sem <= 0) hos_cv_sleep(&s->cv, &s->lk, INFINITE);
    s->sem--;
    ReleaseSRWLockExclusive(&s->lk);
    if (jt) HOS_JT(JT_Q_WAIT_E, s->key, 0);
}
static void sema_release(Obj *s, int n) {
    HOS_JT(JT_Q_SIGNAL, s->key, hos_jt_lr());
    AcquireSRWLockExclusive(&s->lk);
    s->sem += n;
    if (s->sem_max && s->sem > s->sem_max) s->sem = s->sem_max;
    ReleaseSRWLockExclusive(&s->lk);
    WakeAllConditionVariable(&s->cv);
    poke_multiwait(s);
}
HLE(_ZN2nn2os19InitializeSemaphoreEPNS0_13SemaphoreTypeEii) { sema_init(ARG(0), (int)ARG(1), (int)ARG(2)); }
HLE(_ZN2nn2os17FinalizeSemaphoreEPNS0_13SemaphoreTypeE) { drop(ARG(0)); }
HLE(_ZN2nn2os16AcquireSemaphoreEPNS0_13SemaphoreTypeE) { sema_acquire(obj(ARG(0), K_SEMA)); }
HLE(_ZN2nn2os16ReleaseSemaphoreEPNS0_13SemaphoreTypeEi) { sema_release(obj(ARG(0), K_SEMA), (int)ARG(1)); }
HLE(_ZN2nn2os24InitializeLightSemaphoreEPNS0_18LightSemaphoreTypeEii) { sema_init(ARG(0), (int)ARG(1), (int)ARG(2)); }
HLE(_ZN2nn2os22FinalizeLightSemaphoreEPNS0_18LightSemaphoreTypeE) { drop(ARG(0)); }
HLE(_ZN2nn2os21AcquireLightSemaphoreEPNS0_18LightSemaphoreTypeE) { sema_acquire(obj(ARG(0), K_SEMA)); }
HLE(_ZN2nn2os21ReleaseLightSemaphoreEPNS0_18LightSemaphoreTypeE) { sema_release(obj(ARG(0), K_SEMA), 1); }
/* (hookshot) the count overload, which OoT imports: left to the guest SDK it would bypass the host's state */
HLE(_ZN2nn2os21ReleaseLightSemaphoreEPNS0_18LightSemaphoreTypeEi) { sema_release(obj(ARG(0), K_SEMA), (int)ARG(1)); }

/* ---- message queues (normal and light): the guest's buffer size is the capacity ------------------------------ */
static void queue_init(uint64_t key, int capacity) {
    Obj *q = fresh(key, K_QUEUE);
    q->qcap = capacity > 0 ? capacity : 1;
    q->q = (uint64_t *)hos_xcalloc((size_t)q->qcap, 8, "os: message queue");   /* (never NULL: waits at the commit limit, then says out of memory) */
}
/* (mkw-recomp) HOS_QUEUE_TRACE=1: the first 400 puts (thread, queue, value) */
static void queue_trace(Obj *q, uint64_t v, const char *what) {
    static int on = -1;
    static volatile LONG n;
    if (on < 0) on = getenv("HOS_QUEUE_TRACE") != NULL;
    if (on && InterlockedIncrement(&n) <= 400)
        hos_log("queue: %s %s %#llx value %#llx (len %d)", hos_thread_name(hos_self()), what, (unsigned long long)q->key,
                (unsigned long long)v, q->qlen);
}
/* mode: 0 send (back), 1 jam (front). try: do not block. Returns 1 if done. */
static int queue_put(Obj *q, uint64_t v, int jam, int try_only) {
    queue_trace(q, v, jam ? "jam" : "send");
    HOS_JT(JT_Q_SIGNAL, q->key, hos_jt_lr());
    AcquireSRWLockExclusive(&q->lk);
    while (q->qlen == q->qcap) {
        if (try_only) { ReleaseSRWLockExclusive(&q->lk); return 0; }
        hos_cv_sleep(&q->cv, &q->lk, INFINITE);
    }
    if (jam) {
        q->qhead = (q->qhead + q->qcap - 1) % q->qcap;
        q->q[q->qhead] = v;
    } else {
        q->q[(q->qhead + q->qlen) % q->qcap] = v;
    }
    q->qlen++;
    if (wake_lat_on()) q->sig_ns = hos_now_ns();
    ReleaseSRWLockExclusive(&q->lk);
    WakeAllConditionVariable(&q->cv);
    poke_multiwait(q);
    return 1;
}
/* take: remove it; timeout_ns: < 0 forever, 0 try, > 0 timed. Returns 1 if a value was read. */
static int queue_get(Obj *q, uint64_t *out, int take, int64_t timeout_ns) {
    int64_t deadline = timeout_ns > 0 ? hos_now_ns() + timeout_ns : 0;
    const int was_set = q->qlen > 0;
    const int jt = timeout_ns != 0 && take;
    const int64_t slack_t0 = jt && !was_set ? hos_now_ns() : 0;   /* (PIPE2 stage 0: hos_slack.c) */
    if (jt) HOS_JT(JT_Q_WAIT_B, q->key, hos_jt_lr());
    if (timeout_ns != 0) spin_until_set(q, &q->qlen);
    int slept = 0;
    AcquireSRWLockExclusive(&q->lk);
    const int spun = !was_set && q->qlen;
    while (!q->qlen) {
        if (timeout_ns == 0 || (timeout_ns > 0 && !wait_until(q, deadline))) {
            ReleaseSRWLockExclusive(&q->lk);
            if (jt) HOS_JT(JT_Q_WAIT_E, q->key, 6);
            return 0;
        }
        if (timeout_ns < 0) hos_cv_sleep(&q->cv, &q->lk, INFINITE);
        slept = 1;
    }
    if (timeout_ns != 0 && wake_lat_on()) wake_lat_note(slept ? 2 : spun ? 1 : 0, slept ? hos_now_ns() - q->sig_ns : 0);
    if (jt) HOS_JT(JT_Q_WAIT_E, q->key, slept ? 2 : spun ? 1 : 0);
    if (slack_t0) hos_slack_wait(HOS_SLACK_QUEUE, hos_jt_lr(), hos_now_ns() - slack_t0);
    *out = q->q[q->qhead];
    if (take) {
        q->qhead = (q->qhead + 1) % q->qcap;
        q->qlen--;
    }
    ReleaseSRWLockExclusive(&q->lk);
    if (take) {
        WakeAllConditionVariable(&q->cv);
        poke_multiwait(q);
    }
    return 1;
}

HLE(_ZN2nn2os22InitializeMessageQueueEPNS0_16MessageQueueTypeEPmm) { queue_init(ARG(0), (int)ARG(2)); }
HLE(_ZN2nn2os20FinalizeMessageQueueEPNS0_16MessageQueueTypeE) { drop(ARG(0)); }
HLE(_ZN2nn2os16SendMessageQueueEPNS0_16MessageQueueTypeEm) { queue_put(obj(ARG(0), K_QUEUE), ARG(1), 0, 0); }
HLE(_ZN2nn2os19ReceiveMessageQueueEPmPNS0_16MessageQueueTypeE) {
    uint64_t v;
    queue_get(obj(ARG(1), K_QUEUE), &v, 1, -1);
    G64(ARG(0)) = v;
}

HLE(_ZN2nn2os27InitializeLightMessageQueueEPNS0_21LightMessageQueueTypeEPmm) { queue_init(ARG(0), (int)ARG(2)); }
HLE(_ZN2nn2os25FinalizeLightMessageQueueEPNS0_21LightMessageQueueTypeE) { drop(ARG(0)); }
HLE(_ZN2nn2os21SendLightMessageQueueEPNS0_21LightMessageQueueTypeEm) { queue_put(obj(ARG(0), K_QUEUE), ARG(1), 0, 0); }
HLE(_ZN2nn2os24TrySendLightMessageQueueEPNS0_21LightMessageQueueTypeEm) { RET(queue_put(obj(ARG(0), K_QUEUE), ARG(1), 0, 1)); }
HLE(_ZN2nn2os20JamLightMessageQueueEPNS0_21LightMessageQueueTypeEm) { queue_put(obj(ARG(0), K_QUEUE), ARG(1), 1, 0); }
HLE(_ZN2nn2os23TryJamLightMessageQueueEPNS0_21LightMessageQueueTypeEm) { RET(queue_put(obj(ARG(0), K_QUEUE), ARG(1), 1, 1)); }
HLE(_ZN2nn2os24ReceiveLightMessageQueueEPmPNS0_21LightMessageQueueTypeE) {
    uint64_t v;
    queue_get(obj(ARG(1), K_QUEUE), &v, 1, -1);
    G64(ARG(0)) = v;
}
HLE(_ZN2nn2os27TryReceiveLightMessageQueueEPmPNS0_21LightMessageQueueTypeE) {
    uint64_t v;
    int ok = queue_get(obj(ARG(1), K_QUEUE), &v, 1, 0);
    if (ok) G64(ARG(0)) = v;
    RET(ok);
}
HLE(_ZN2nn2os24TryPeekLightMessageQueueEPmPKNS0_21LightMessageQueueTypeE) {
    uint64_t v;
    int ok = queue_get(obj(ARG(1), K_QUEUE), &v, 0, 0);
    if (ok) G64(ARG(0)) = v;
    RET(ok);
}
HLE(_ZN2nn2os26TimedPeekLightMessageQueueEPmPKNS0_21LightMessageQueueTypeENS_8TimeSpanE) {
    uint64_t v;
    int64_t t = (int64_t)ARG(2);
    int ok = queue_get(obj(ARG(1), K_QUEUE), &v, 0, t > 0 ? t : 0);
    if (ok) G64(ARG(0)) = v;
    RET(ok);
}

/* ---- reader/writer locks: the write owner may also take read locks and relock for write --------------------- */
static void rw_read(Obj *l) {
    HosThread *self = hos_self();
    AcquireSRWLockExclusive(&l->lk);
    while (l->owner && l->owner != self) hos_cv_sleep(&l->cv, &l->lk, INFINITE);
    l->readers++;
    ReleaseSRWLockExclusive(&l->lk);
}
static int rw_try_read(Obj *l) {
    HosThread *self = hos_self();
    AcquireSRWLockExclusive(&l->lk);
    int ok = !l->owner || l->owner == self;
    if (ok) l->readers++;
    ReleaseSRWLockExclusive(&l->lk);
    return ok;
}
static void rw_unread(Obj *l) {
    AcquireSRWLockExclusive(&l->lk);
    if (l->readers > 0) l->readers--;
    ReleaseSRWLockExclusive(&l->lk);
    WakeAllConditionVariable(&l->cv);
}
static int rw_write(Obj *l, int try_only) {
    HosThread *self = hos_self();
    AcquireSRWLockExclusive(&l->lk);
    if (l->owner == self) { l->count++; ReleaseSRWLockExclusive(&l->lk); return 1; }
    while (l->owner || l->readers) {
        if (try_only) { ReleaseSRWLockExclusive(&l->lk); return 0; }
        hos_cv_sleep(&l->cv, &l->lk, INFINITE);
    }
    l->owner = self;
    l->count = 1;
    ReleaseSRWLockExclusive(&l->lk);
    return 1;
}
static void rw_unwrite(Obj *l) {
    AcquireSRWLockExclusive(&l->lk);
    if (l->owner == hos_self() && --l->count == 0) l->owner = NULL;
    ReleaseSRWLockExclusive(&l->lk);
    WakeAllConditionVariable(&l->cv);
}
HLE(_ZN2nn2os26InitializeReaderWriterLockEPNS0_20ReaderWriterLockTypeE) { fresh(ARG(0), K_RWLOCK); }
HLE(_ZN2nn2os24FinalizeReaderWriterLockEPNS0_20ReaderWriterLockTypeE) { drop(ARG(0)); }
HLE(_ZN2nn2os15AcquireReadLockEPNS0_20ReaderWriterLockTypeE) { rw_read(obj(ARG(0), K_RWLOCK)); }
HLE(_ZN2nn2os18TryAcquireReadLockEPNS0_20ReaderWriterLockTypeE) { RET(rw_try_read(obj(ARG(0), K_RWLOCK))); }
HLE(_ZN2nn2os15ReleaseReadLockEPNS0_20ReaderWriterLockTypeE) { rw_unread(obj(ARG(0), K_RWLOCK)); }
HLE(_ZN2nn2os16AcquireWriteLockEPNS0_20ReaderWriterLockTypeE) { rw_write(obj(ARG(0), K_RWLOCK), 0); }
HLE(_ZN2nn2os19TryAcquireWriteLockEPNS0_20ReaderWriterLockTypeE) { RET(rw_write(obj(ARG(0), K_RWLOCK), 1)); }
HLE(_ZN2nn2os16ReleaseWriteLockEPNS0_20ReaderWriterLockTypeE) { rw_unwrite(obj(ARG(0), K_RWLOCK)); }
HLE(_ZN2nn2os30IsWriteLockHeldByCurrentThreadEPKNS0_20ReaderWriterLockTypeE) { RET(obj(ARG(0), K_RWLOCK)->owner == hos_self()); }

/* ---- multi-wait: holders over events, timers, threads, semaphores, queues; WaitAny returns the first ready one -- */
enum { H_EVENT, H_TIMER, H_THREAD, H_SEMA, H_QUEUE_NOT_EMPTY, H_QUEUE_NOT_FULL, H_NATIVE };
static void holder(Ctx *c, int what) {
    Obj *h = fresh(ARG(0), K_HOLDER);
    h->event = ARG(1);
    h->sem_max = what;   /* the kind of object watched (Obj fields reused: a holder has no semaphore) */
}
/* Ready now? Consumes an auto-clear event's signal, as the kernel does when a wait is satisfied by it. Called under
   mw_lock: lookups without the checkpoint (obj_quiet) */
static int holder_ready(Obj *h) {
    switch (h->sem_max) {
    case H_EVENT: return event_peek(obj_quiet(h->event, K_EVENT));
    case H_TIMER: { Obj *t = obj_quiet(h->event, K_TIMER); return t->due_ns && hos_now_ns() >= t->due_ns; }
    case H_THREAD: return 0;   /* thread exit is not tracked as an object yet */
    case H_SEMA: { Obj *s = obj_quiet(h->event, K_SEMA); return s->sem > 0; }
    case H_QUEUE_NOT_EMPTY: { Obj *q = obj_quiet(h->event, K_QUEUE); return q->qlen > 0; }
    case H_QUEUE_NOT_FULL: { Obj *q = obj_quiet(h->event, K_QUEUE); return q->qlen < q->qcap; }
    default: return 0;         /* native handles: never, without a kernel behind them */
    }
}
/* The guest address a holder watches, whose changes poke WaitAny (poke_multiwait); 0: threads and native handles, never
   ready. The address alone: no object lookup (Unlink runs at teardown, often after the object was finalized) */
static uint64_t holder_watch(const Obj *h) {
    return h->sem_max == H_THREAD || h->sem_max == H_NATIVE ? 0 : h->event;
}
HLE(_ZN2nn2os19InitializeMultiWaitEPNS0_13MultiWaitTypeE) { fresh(ARG(0), K_MULTIWAIT); }
HLE(_ZN2nn2os17FinalizeMultiWaitEPNS0_13MultiWaitTypeE) { drop(ARG(0)); }
HLE(_ZN2nn2os25InitializeMultiWaitHolderEPNS0_19MultiWaitHolderTypeEPNS0_9EventTypeE) { holder(c, H_EVENT); }
HLE(_ZN2nn2os25InitializeMultiWaitHolderEPNS0_19MultiWaitHolderTypeEPNS0_15SystemEventTypeE) { holder(c, H_EVENT); }
HLE(_ZN2nn2os25InitializeMultiWaitHolderEPNS0_19MultiWaitHolderTypeEPNS0_14TimerEventTypeE) { holder(c, H_TIMER); }
HLE(_ZN2nn2os25InitializeMultiWaitHolderEPNS0_19MultiWaitHolderTypeEPNS0_10ThreadTypeE) { holder(c, H_THREAD); }
HLE(_ZN2nn2os25InitializeMultiWaitHolderEPNS0_19MultiWaitHolderTypeEPNS0_13SemaphoreTypeE) { holder(c, H_SEMA); }
HLE(_ZN2nn2os25InitializeMultiWaitHolderEPNS0_19MultiWaitHolderTypeEPNS0_16MessageQueueTypeENS0_20MessageQueueWaitTypeE) {
    holder(c, (int)ARG(2) == 0 ? H_QUEUE_NOT_FULL : H_QUEUE_NOT_EMPTY);   /* MessageQueueWaitType: ForNotFull = 0 (assumed) */
}
HLE(_ZN2nn2os25InitializeMultiWaitHolderEPNS0_19MultiWaitHolderTypeEj) { holder(c, H_NATIVE); }
HLE(_ZN2nn2os26SetMultiWaitHolderUserDataEPNS0_19MultiWaitHolderTypeEm) { obj(ARG(0), K_HOLDER)->period_ns = (int64_t)ARG(1); }
HLE(_ZN2nn2os26GetMultiWaitHolderUserDataEPKNS0_19MultiWaitHolderTypeE) { RET(obj(ARG(0), K_HOLDER)->period_ns); }
HLE(_ZN2nn2os23FinalizeMultiWaitHolderEPNS0_19MultiWaitHolderTypeE) { drop(ARG(0)); }
HLE(_ZN2nn2os19LinkMultiWaitHolderEPNS0_13MultiWaitTypeEPNS0_19MultiWaitHolderTypeE) {
    Obj *mw = obj(ARG(0), K_MULTIWAIT), *h = obj(ARG(1), K_HOLDER);
    AcquireSRWLockExclusive(&mw_lock);
    if (mw->nlinks == mw->caplinks) {
        mw->caplinks = mw->caplinks ? mw->caplinks * 2 : 8;
        mw->links = (Obj **)hos_xrealloc(mw->links, mw->caplinks * sizeof *mw->links, "os: multi-wait links");
    }
    mw->links[mw->nlinks++] = h;
    h->mw = mw;
    if (holder_watch(h)) mw_watch_add_locked(holder_watch(h));
    ReleaseSRWLockExclusive(&mw_lock);
}
HLE(_ZN2nn2os21UnlinkMultiWaitHolderEPNS0_19MultiWaitHolderTypeE) {
    Obj *h = obj(ARG(0), K_HOLDER), *mw = h->mw;
    AcquireSRWLockExclusive(&mw_lock);
    if (mw) {
        for (int i = 0; i < mw->nlinks; i++)
            if (mw->links[i] == h) { mw->links[i] = mw->links[--mw->nlinks]; break; }
        if (holder_watch(h)) mw_watch_remove_locked(holder_watch(h));
    }
    h->mw = NULL;
    ReleaseSRWLockExclusive(&mw_lock);
}
/* WaitAny / TimedWaitAny / TryWaitAny -> the first ready holder, or 0. timeout_ns: < 0 forever, 0 try.
   Events signaled through event_signal poke mw_cv; everything else is re-checked every 5 ms. */
static uint64_t wait_any(uint64_t multiwait, int64_t timeout_ns) {
    Obj *mw = obj(multiwait, K_MULTIWAIT);
    int64_t deadline = timeout_ns > 0 ? hos_now_ns() + timeout_ns : 0;
    if (timeout_ns) HOS_JT(JT_Q_WAIT_B, multiwait, hos_jt_lr());
    AcquireSRWLockExclusive(&mw_lock);
    InterlockedIncrement(&mw_waiting);
    uint64_t found = 0;
    for (;;) {
        int64_t wake = deadline ? deadline : INT64_MAX;
        for (int i = 0; i < mw->nlinks && !found; i++) {
            if (holder_ready(mw->links[i])) found = mw->links[i]->key;
            else if (mw->links[i]->sem_max == H_TIMER) {
                const int64_t due = obj_quiet(mw->links[i]->event, K_TIMER)->due_ns;
                if (due && due < wake) wake = due;
            }
        }
        if (found) break;
        const int64_t now = hos_now_ns();
        if (timeout_ns == 0 || (timeout_ns > 0 && now >= deadline)) break;
        const int64_t left = wake - now;
        hos_cv_sleep(&mw_cv, &mw_lock, left < 1000000 ? 1 : left < 5000000 ? (DWORD)((left + 999999) / 1000000) : 5);
    }
    InterlockedDecrement(&mw_waiting);
    ReleaseSRWLockExclusive(&mw_lock);
    if (timeout_ns) HOS_JT(JT_Q_WAIT_E, multiwait, found ? 2 : 6);
    return found;
}
HLE(_ZN2nn2os7WaitAnyEPNS0_13MultiWaitTypeE) { RET(wait_any(ARG(0), -1)); }
HLE(_ZN2nn2os12TimedWaitAnyEPNS0_13MultiWaitTypeENS_8TimeSpanE) { RET(wait_any(ARG(0), (int64_t)ARG(1) > 0 ? (int64_t)ARG(1) : 0)); }
HLE(_ZN2nn2os10TryWaitAnyEPNS0_13MultiWaitTypeE) { RET(wait_any(ARG(0), 0)); }
HLE(_ZN2nn2os24UnlinkAllMultiWaitHolderEPNS0_13MultiWaitTypeE) {
    Obj *mw = obj(ARG(0), K_MULTIWAIT);
    AcquireSRWLockExclusive(&mw_lock);
    for (int i = 0; i < mw->nlinks; i++) {
        if (holder_watch(mw->links[i])) mw_watch_remove_locked(holder_watch(mw->links[i]));
        mw->links[i]->mw = NULL;
    }
    mw->nlinks = 0;
    ReleaseSRWLockExclusive(&mw_lock);
}
HLE(_ZN2nn2os22MoveAllMultiWaitHolderEPNS0_13MultiWaitTypeES2_) {
    Obj *to = obj(ARG(0), K_MULTIWAIT), *from = obj(ARG(1), K_MULTIWAIT);
    AcquireSRWLockExclusive(&mw_lock);
    for (int i = 0; i < from->nlinks; i++) {
        if (to->nlinks == to->caplinks) {
            to->caplinks = to->caplinks ? to->caplinks * 2 : 8;
            to->links = (Obj **)hos_xrealloc(to->links, to->caplinks * sizeof *to->links, "os: multi-wait links");
        }
        to->links[to->nlinks++] = from->links[i];
        from->links[i]->mw = to;
    }
    from->nlinks = 0;
    ReleaseSRWLockExclusive(&mw_lock);
}

/* ---- system events made by the SDK itself (the game's come from other HLE APIs) ------------------------------- */
/* CreateSystemEvent(SystemEventType*, EventClearMode, bool interProcess) -> Result */
HLE(_ZN2nn2os17CreateSystemEventEPNS0_15SystemEventTypeENS0_14EventClearModeEb) { event_init(ARG(0), 0, (int)ARG(1)); RET(0); }
HLE(_ZN2nn2os17SignalSystemEventEPNS0_15SystemEventTypeE) { event_signal(obj(ARG(0), K_EVENT)); }
HLE(_ZN2nn2os20TimedWaitSystemEventEPNS0_15SystemEventTypeENS_8TimeSpanE) {
    RET(logged_wait(c, obj(ARG(0), K_EVENT), (int64_t)ARG(1) > 0 ? (int64_t)ARG(1) : 1, (int64_t)ARG(1) <= 0, "system timed"));
}
/* Attaching kernel handles: without a kernel nothing ever signals them, which is what an idle device would do. */
HLE(_ZN2nn2os33AttachReadableHandleToSystemEventEPNS0_15SystemEventTypeEjbNS0_14EventClearModeE) { event_init(ARG(0), 0, (int)ARG(3)); }
HLE(_ZN2nn2os33AttachWritableHandleToSystemEventEPNS0_15SystemEventTypeEjbNS0_14EventClearModeE) { event_init(ARG(0), 0, (int)ARG(3)); }
HLE(_ZN2nn2os17AttachSystemEventEPNS0_15SystemEventTypeEjbjbNS0_14EventClearModeE) { event_init(ARG(0), 0, (int)ARG(5)); }
HLE(_ZN2nn2os33DetachReadableHandleOfSystemEventEPNS0_15SystemEventTypeE) { RET(0xFFFF0001u); }
HLE(_ZN2nn2os33DetachWritableHandleOfSystemEventEPNS0_15SystemEventTypeE) { RET(0xFFFF0002u); }
HLE(_ZN2nn2os30GetReadableHandleOfSystemEventEPKNS0_15SystemEventTypeE) { RET(0xFFFF0001u); }
HLE(_ZN2nn2os30GetWritableHandleOfSystemEventEPKNS0_15SystemEventTypeE) { RET(0xFFFF0002u); }
/* nn::os::SystemEvent: the C++ wrapper holds a SystemEventType at offset 0 */
HLE(_ZN2nn2os11SystemEventC2ENS0_14EventClearModeEb) { event_init(ARG(0), 0, (int)ARG(1)); }
HLE(_ZN2nn2os11SystemEventD2Ev) { drop(ARG(0)); }

/* ---- the remaining waits on the HLE's objects ----------------------------------------------------------------- */
HLE(_ZN2nn2os9WaitEventEPNS0_9EventTypeE) { event_wait(obj(ARG(0), K_EVENT), 0, 0); }
HLE(_ZN2nn2os12TryWaitEventEPNS0_9EventTypeE) { RET(event_wait(obj(ARG(0), K_EVENT), 0, 1)); }
HLE(_ZN2nn2os14TimedWaitEventEPNS0_9EventTypeENS_8TimeSpanE) {
    RET(event_wait(obj(ARG(0), K_EVENT), (int64_t)ARG(1) > 0 ? (int64_t)ARG(1) : 1, (int64_t)ARG(1) <= 0));
}
HLE(_ZN2nn2os17TryWaitLightEventEPNS0_14LightEventTypeE) { RET(event_wait(obj(ARG(0), K_EVENT), 0, 1)); }
HLE(_ZN2nn2os17TryWaitTimerEventEPNS0_14TimerEventTypeE) {
    Obj *t = obj(ARG(0), K_TIMER);
    int64_t now = hos_now_ns();
    AcquireSRWLockExclusive(&t->lk);
    int ready = t->due_ns && now >= t->due_ns;
    if (ready && t->period_ns > 0) while (t->due_ns <= now) t->due_ns += t->period_ns;
    ReleaseSRWLockExclusive(&t->lk);
    RET(ready);
}
/* TimedWaitConditionVariable(cv, mutex, TimeSpan) -> ConditionVariableStatus (0 timeout, 1 no timeout) */
HLE(_ZN2nn2os26TimedWaitConditionVariableEPNS0_21ConditionVariableTypeEPNS0_9MutexTypeENS_8TimeSpanE) {
    Obj *cv = obj(ARG(0), K_COND), *m = obj(ARG(1), K_MUTEX);
    int64_t deadline = hos_now_ns() + ((int64_t)ARG(2) > 0 ? (int64_t)ARG(2) : 0);
    HOS_JT(JT_CV_WAIT_B, ARG(0), c->x[30]);
    AcquireSRWLockExclusive(&cv->lk);
    uint64_t gen = cv->gen;
    cv_enter(cv, m);
    const int count = mutex_release_all(m);
    int signaled = 1;
    while (cv->gen == gen) {
        if (!wait_until(cv, deadline) || hos_now_ns() >= deadline) { signaled = cv->gen != gen; break; }
    }
    const int owed = cv_leave(cv, m);
    ReleaseSRWLockExclusive(&cv->lk);
    HOS_JT(JT_CV_WAIT_E, ARG(0), signaled ? 2 : 6);
    mutex_lock_owed(m, ARG(1), owed);
    m->count = count;
    RET(signaled);
}

/* ---- (mkw-recomp) MKW's SDK: the variants TOTK never called. Every call on an object the HLE made must reach the
   HLE: one left to the lifted SDK writes the SDK's own structure and never wakes an HLE waiter (the loader threads
   slept forever on ReceiveMessageQueue while the game posted their work with TrySendMessageQueue). ---------------- */
HLE(_ZN2nn2os19TrySendMessageQueueEPNS0_16MessageQueueTypeEm) { RET(queue_put(obj(ARG(0), K_QUEUE), ARG(1), 0, 1)); }
HLE(_ZN2nn2os15JamMessageQueueEPNS0_16MessageQueueTypeEm) { queue_put(obj(ARG(0), K_QUEUE), ARG(1), 1, 0); }
HLE(_ZN2nn2os18TryJamMessageQueueEPNS0_16MessageQueueTypeEm) { RET(queue_put(obj(ARG(0), K_QUEUE), ARG(1), 1, 1)); }
HLE(_ZN2nn2os22TryReceiveMessageQueueEPmPNS0_16MessageQueueTypeE) {
    uint64_t v;
    const int ok = queue_get(obj(ARG(1), K_QUEUE), &v, 1, 0);
    if (ok) G64(ARG(0)) = v;
    RET(ok);
}
/* ReleaseSemaphore(SemaphoreType*): the Switch 2 SDK's form without a count */
HLE(_ZN2nn2os16ReleaseSemaphoreEPNS0_13SemaphoreTypeE) { sema_release(obj(ARG(0), K_SEMA), 1); }
HLE(_ZN2nn2os19TryAcquireSemaphoreEPNS0_13SemaphoreTypeE) {
    Obj *s = obj(ARG(0), K_SEMA);
    AcquireSRWLockExclusive(&s->lk);
    const int ok = s->sem > 0;
    if (ok) s->sem--;
    ReleaseSRWLockExclusive(&s->lk);
    RET(ok);
}
/* StartOneShotTimerEvent(TimerEventType*, TimeSpan): a periodic timer without a period */
HLE(_ZN2nn2os22StartOneShotTimerEventEPNS0_14TimerEventTypeENS_8TimeSpanE) {
    Obj *t = obj(ARG(0), K_TIMER);
    AcquireSRWLockExclusive(&t->lk);
    t->due_ns = hos_now_ns() + (int64_t)ARG(1);
    t->period_ns = 0;
    t->signaled = 0;
    ReleaseSRWLockExclusive(&t->lk);
    WakeAllConditionVariable(&t->cv);
    poke_multiwait(t);
}
/* GenerateRandomBytes(void*, size_t) */
HLE(_ZN2nn2os19GenerateRandomBytesEPvm) {
    uint8_t *p = (uint8_t *)GP(ARG(0));
    static volatile LONG64 state = 0x9E3779B97F4A7C15LL;
    for (uint64_t i = 0; i < ARG(1); i++) {
        const uint64_t x = (uint64_t)InterlockedAdd64(&state, 0x9E3779B97F4A7C15LL);
        p[i] = (uint8_t)((x ^ (x >> 29) ^ (x >> 47)) * 0xBF58476D1CE4E5B9ULL >> 56);
    }
}
