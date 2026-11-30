// Copyright (C) 2026 Sacrappy

/* (HeyListen) Co-op, step A: ONE extra figure standing beside the player, made, placed every frame and deleted by this file
   through the call bridge (host/hl_guest.h). Off unless HL_COOP_PUPPET_TEST=1: nothing is registered, no game memory is read,
   the lifted head of f_802eabd0 costs its one test (hl_wrap_active).

   The frame site: a wrap (host/hl_wrap.c) AFTER the delegate runner f_802eabd0 (the calc step's list of module frames: it runs
   once a frame on the game's calc thread; the module system frame f_80706be0 has a step hook already). Everything here runs
   on that thread only: the first call records it, a call from any other thread is refused and logged once.

   Every address that comes from game memory (the chain from the scene module to the player, the actor's component table, the
   AS controller, a create request) goes through hl_game_read first: a pointer that is not in the guest is never followed.

   HL_COOP_PUPPET_ACTOR=<actor name>   what is created (default Animal_Cow_LinkHouse: the placement proof on an actor the game has;
                                        the Link puppet pack's actor name goes here, see nx2/puppet_pack.py)
   HL_COOP_PUPPET_POSE=none|shadow      shadow: the player's own AS command (slot 0: name, frame, rate) copied to the figure 30 frames late
   HL_COOP_PUPPET_OFFSET=<metres>       how far beside the player (default 2)
   HL_COOP_PUPPET_DIR=ahead             (the test puppet along the player's third basis row: ahead or behind, by the offset's sign)
   HL_COOP_MAXW=<rad/s>                 (the most a remote figure turns a second toward the received yaw, default 6)
   HL_COOP_TRACE=1|2                    (logs the wall-clock ms and place of the local player and of the shown remote every frame: a test of the delay; 2 adds the newest state, its speed, the prediction and the place read back from the figure)
   HL_COOP_TURN=3                       (the body's next rotation from a quaternion of the wanted yaw; HL_COOP_QUAT=1 f_8014aad0, =2 f_804f47b0)
   HL_COOP_TURN=2                       (the facing through the actor's own basis; HL_COOP_BASIS_AT=<hex>, HL_COOP_BASIS_T=1 the transpose; HL_COOP_DUMP=1 logs the floats at +0x31c of the player and the test puppet)
   HL_COOP_SPIN=1                       (a test: the test puppet's wanted yaw turns each frame)
   HL_COOP_TURN=0                       (write the figure's rotation instead of turning its body; it does not turn)
   HL_COOP_MOVE=5|0|1|2                 (how the figure is MOVED: 5, the default: the place and the rotation are written, then the actor's own set-matrix
                                        virtual hands them to its body; 0: the place is written in the actor only, as before 30 Nov: the engine draws the
                                        figure where its body stayed; 1 and 2: a linear velocity on the body (does not move this body: kept for diagnosis,
                                        with 3 and 4 below). HL_COOP_MAXV=<m/s>: the most for 1 and 2, default 60)
   HL_COOP_TURN_SIGN=-1                 (turn the other way round, if the body's axis is the other hand)
   HL_COOP_PUPPET_FIX=1                 (the test puppet stays where it first stood: what its body does when the player walks into it)
   HL_COOP_PUPPET_FACE=back             (the test puppet turned round, facing a camera behind the player)
   HL_COOP_HOST=<port>                  the session: this game is the host (UDP; host/hl_coop_net.c); the puppet is then the other player
   HL_COOP_JOIN=<ip>:<port>             the session: this game joins the host at that address
   HL_COOP_PASS=<passphrase>            the shared secret of a session (the packets are keyed with it; never logged)
   HL_COOP_CHAIN=<index>,<link0>,<link1>  hex: the scene-to-player walk's slots, for a game build that moved them (default 15,40,50) */
#include "hl_host.h"
#include "hl_wrap.h"
#include "hl_guest.h"
#include "hl_coop_net.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* (two lift forms are listed once the build has said them; the first is the hash of the text as lifted without a hook) */
HL_WRAP_HOOK(802eabd0, "5988c8d3c7b38418");

#define MAIN(off) (0x80020000ULL + (off))
#define A_MGR_PTR   MAIN(0x4e91888)   /* the actor manager's pointer */
#define A_SCENE_PTR MAIN(0x4e97648)   /* the scene module */
#define A_GOT_EMPTY MAIN(0x4c7dad0)   /* the create argument's +0x40 default (a GOT entry) */
#define F_CREATE    MAIN(0x372a70)    /* requestCreateActorAsync */
#define F_TAKE      MAIN(0x36fbd0)    /* take a ready request (request, 1, 0) */
#define F_DROP      MAIN(0x36fde0)
#define F_MALLOC    MAIN(0x14c6c90)
#define F_DELETE    MAIN(0xa6490)     /* delete request (actor, 0) */
#define F_AS_PLAY   MAIN(0x2022a0)    /* play an AS command: one request on the stack */
#define F_AS_FRAME  MAIN(0x37b5d70)   /* (controller, slot) and the frame in s0 */
#define F_ANGVEL    MAIN(0x12b790)    /* f_8014b790 (body, s0 s1 s2): the body's next angular velocity (f_8094fde0 gets the body by the chain in body_of and calls it) */
#define F_QUAT_A    MAIN(0x12aad0)    /* f_8014aad0: a body's NEXT ROTATION: x0 = four floats x y z w, x2 = the body (read from its entry) */
#define F_QUAT_B    MAIN(0x4d47b0)    /* f_804f47b0: the same through the body's own method: x0 = the body, x2 = four floats */
#define F_LINVEL    MAIN(0x12dbe0)    /* f_8014dbe0 (body, pointer to a vec3): the body's next LINEAR velocity (the sibling of F_ANGVEL) */
#define F_VEL_TO    MAIN(0x12b0e0)    /* f_8014b0e0 (pointer to the target place, out vec3, body): COMPUTES the velocity that reaches the place in one step (HL_COOP_MOVE=2; its arguments are read, not proven) */
#define F_AS_SYNC   MAIN(0x3abec10)   /* (actor, 0, slot, 0, 0): a slot plays slot 0's command */

enum { ST_OFF, ST_IDLE, ST_WAIT, ST_LIVE };
#define RING 64
#define SHADOW_DELAY 30

typedef struct { char name[64]; float frame, rate; int valid; } Sample;

static struct {
    int on;
    char actor_name[64];
    int actor_set;          /* HL_COOP_PUPPET_ACTOR given: that actor for every puppet */
    int shadow;
    float offset, face_back;
    int ahead;
    uint64_t player;
    unsigned tick;          /* frames */
    unsigned lost_wait;     /* frames the player has been absent */
    int created;
    const void *thread;
    int thread_warned;
    unsigned lives, deletes;
    float lastw[3], maxdev, fix[3], yaw_err;
    int turn, dump, spin, trace;
    float spin_yaw;
    unsigned basis_over;
    int fixed, have_fix, wrote;
    float mind;             /* the smallest distance seen between the player and the test puppet (what its body does) */
} P;

#define MAX_PUP 3
/* one puppet: a remote player's figure (up to MAX_PUP other players) */
typedef struct Pup {
    int state, rid, age, sy_set;
    float syaw;   /* the yaw the figure is turned to: the remote's, moved toward at a bounded rate (HL_COOP_MAXW rad/s) */
    uint64_t block;         /* the game's malloc block: create argument, name, handle slot, AS request, AS names */
    uint64_t puppet;
    uint64_t mv_ms;         /* when body_move last ran for it (the frame's length, for the velocity) */
    unsigned since;         /* frames in the current state */
    Sample ring[RING];
    unsigned ring_n;
    char played[64];
    int as_flip;
} Pup;
static Pup UP[MAX_PUP];
static Pup *U = &UP[0];

static _Thread_local char thread_id_probe;
static HlCoopRemote REM[HL_COOP_MAX_PEERS];
/* what is shown of each remote: dead reckoning, no delay: the newest state carried forward by its age along his speed (at most 150 ms, then held),
   and the error a newer state shows blended away over a few frames (a jump of more than 3 m snaps) */
typedef struct { float off[3], d[3]; uint32_t seen; int init; uint64_t prev_arr; int32_t offmin; } RemView;   /* offmin: the lowest (arrival - sender clock) seen: the age of a state is measured from the sender's clock, so the time it waited in this game's socket counts */
static RemView RV[HL_COOP_MAX_PEERS];
static struct { unsigned recv, extr, held; uint64_t maxgap, next; float maxcorr; uint64_t maxage; } NS;
static int NETON;   /* a session (HL_COOP_HOST / HL_COOP_JOIN): the puppet is the other player, not a shadow */

#define B_ARG    0x000
#define B_NAME   0x100
#define B_CHARS  0x110
#define B_HANDLE 0x150
#define B_ASREQ  0x200
#define B_ASNAME 0x240   /* two 0x50 buffers */
#define B_VEC    0x2e0
#define B_OUT    0x2f0
#define B_SIZE   0x300

static uint64_t rd64(uint64_t a, int *ok) { uint64_t v = 0; if (!hl_game_read(a, &v, 8)) { *ok = 0; return 0; } return v; }
static uint32_t rd32(uint64_t a, int *ok) { uint32_t v = 0; if (!hl_game_read(a, &v, 4)) { *ok = 0; return 0; } return v; }

/* (the calc thread's stack is a low guest address that hl_game_ok does not list: only its range is checked) a call into the game on this thread's Ctx: the stack below the live one, `nstack` zero words at its top for stack arguments */
static int gcall(Ctx *c, uint64_t fn, const uint64_t *args, unsigned n, uint64_t *ret) {
    const uint64_t sp = (c->x[31] - 0x400) & ~15ULL;
    static const uint8_t zeros[32];
    if (sp < 0x10000ULL || sp >= (1ULL << 39)) { hos_log("coop puppet: call %llx: stack %llx not ok", (unsigned long long)fn, (unsigned long long)sp); return 0; }
    memcpy(A64_PTR(sp), zeros, sizeof zeros);
    const int r = hl_game_call(c, fn, sp, args, n, ret);
    if (!r) hos_log("coop puppet: call %llx refused (in main %d, lookup %p)", (unsigned long long)fn, hl_game_in_main(fn), (void *)a64_lookup(fn));
    return r;
}

/* the player actor: the walk Squadala's map names (scene module -> table -> player manager -> link -> holder -> actor), each read checked */
static int pa_stage;
static unsigned cfg_k = 15, cfg_l0 = 0x40, cfg_l1 = 0x50;   /* HL_COOP_CHAIN=<index>,<link0>,<link1> in hex: the walk's slots, for a game version that moved them */
static void chain_dump(void) {
    int ok = 1;
    const uint64_t s = rd64(A_SCENE_PTR, &ok), t = s ? rd64(s + 0x1f0, &ok) : 0;
    const uint32_t n = t ? rd32(t + 0x50, &ok) : 0;
    const uint64_t arr = t ? rd64(t + 0x58, &ok) : 0, o = arr ? rd64(arr + 8ULL * cfg_k, &ok) : 0;
    hos_log("coop puppet: chain S %llx C %llx n %u arr %llx O %llx", (unsigned long long)s, (unsigned long long)t, n, (unsigned long long)arr, (unsigned long long)o);
    for (int i = 0; o && i < 2; i++) {
        ok = 1;
        const uint64_t l = rd64(o + (i ? cfg_l1 : cfg_l0), &ok), h = l ? rd64(l + 8, &ok) : 0;
        const uint32_t id = l ? rd32(l + 0x10, &ok) : 0, hid = h ? rd32(h + 0x48, &ok) : 0;
        const uint64_t a = h ? rd64(h + 0x40, &ok) : 0;
        const uint32_t st = a ? rd32(a + 0x2c, &ok) : 0;
        hos_log("coop puppet: link %d L %llx H %llx id %x hid %x actor %llx state %u", i, (unsigned long long)l, (unsigned long long)h, id, hid, (unsigned long long)a, st);
    }
}
static void chain_scan(void) {
    int ok = 1;
    const uint64_t s = rd64(A_SCENE_PTR, &ok), t = s ? rd64(s + 0x1f0, &ok) : 0;
    const uint32_t n = t ? rd32(t + 0x50, &ok) : 0;
    const uint64_t arr = t ? rd64(t + 0x58, &ok) : 0;
    if (!arr || n > 256) return;
    for (uint32_t k = 0; k < n; k++) {
        ok = 1;
        const uint64_t o = rd64(arr + 8ULL * k, &ok);
        if (!ok || !o) continue;
        for (unsigned off = 0; off < 0x100; off += 8) {
            int ok2 = 1;
            const uint64_t l = rd64(o + off, &ok2), h = ok2 && l ? rd64(l + 8, &ok2) : 0;
            const uint32_t id = h ? rd32(l + 0x10, &ok2) : 0, hid = h ? rd32(h + 0x48, &ok2) : 0;
            const uint64_t a = h && ok2 ? rd64(h + 0x40, &ok2) : 0;
            const uint32_t st = a && ok2 ? rd32(a + 0x2c, &ok2) : 0;
            float pos[3] = { 0, 0, 0 };
            if (a && ok2 && st == 4 && id == hid && id != 0xffffffffu && hl_game_read(a + 0x31c, pos, 12))
                hos_log("coop puppet: scan k %u off %x actor %llx id %x pos %.1f %.1f %.1f", k, off, (unsigned long long)a, id, pos[0], pos[1], pos[2]);
        }
    }
}
static uint64_t player_actor(void) {
    int ok = 1;
    const uint64_t s = rd64(A_SCENE_PTR, &ok);
    if (!ok || !s) { pa_stage = 1; return 0; }
    const uint64_t t = rd64(s + 0x1f0, &ok);
    if (!ok || !t) { pa_stage = 2; return 0; }
    if (rd32(t + 0x50, &ok) < 0x10 || !ok) { pa_stage = 3; return 0; }
    const uint64_t arr = rd64(t + 0x58, &ok);
    if (!ok || !arr) { pa_stage = 4; return 0; }
    const uint64_t o = rd64(arr + 8ULL * cfg_k, &ok);
    if (!ok || !o || !rd64(o + 0x30, &ok) || !ok) { pa_stage = 5; return 0; }
    const unsigned links[2] = { cfg_l0, cfg_l1 };
    for (int i = 0; i < 2; i++) {
        ok = 1;
        const uint64_t l = rd64(o + links[i], &ok);
        if (!ok || !l) { pa_stage = 20 + i; continue; }
        const uint64_t h = rd64(l + 8, &ok);
        const uint32_t id = rd32(l + 0x10, &ok);
        if (!ok || !h || id == 0xffffffffu || rd32(h + 0x48, &ok) != id || !ok) { pa_stage = 30 + i; continue; }
        const uint64_t a = rd64(h + 0x40, &ok);
        if (!ok || !a) { pa_stage = 40 + i; continue; }
        if (rd32(a + 0x2c, &ok) == 4 && ok) return a;
        pa_stage = 50 + i;
    }
    return 0;
}

static int read_pose(uint64_t actor, float pos[3], float rot[9]) {
    return hl_game_read(actor + 0x31c, pos, 12) && hl_game_read(actor + 0x328, rot, 36);
}

static int finite_ok(const float *f, int n) {
    for (int i = 0; i < n; i++) if (!(f[i] > -1e7f && f[i] < 1e7f)) return 0;
    return 1;
}

/* the AS controller of an actor: +0x270 -> +0x40 -> +0x18 -> +0x18 */
static uint64_t as_controller(uint64_t actor) {
    int ok = 1;
    uint64_t p = rd64(actor + 0x270, &ok);
    if (!ok || !p) return 0;
    p = rd64(p + 0x40, &ok);
    if (!ok || !p) return 0;
    p = rd64(p + 0x18, &ok);
    if (!ok || !p) return 0;
    p = rd64(p + 0x18, &ok);
    return ok ? p : 0;
}

/* slot n of a controller: its address, 0 when not there (the count and the array are read checked) */
static uint64_t as_slot(uint64_t ctrl, int n, int *count) {
    int ok = 1;
    const int cnt = (int)rd32(ctrl + 0x18, &ok);
    if (!ok || cnt <= 0 || cnt > 64) return 0;
    if (count) *count = cnt;
    if (n < 0 || n >= cnt) return 0;
    const uint64_t arr = rd64(ctrl + 0x20, &ok);
    if (!ok || !arr) return 0;
    const uint64_t e = rd64(arr + (uint64_t)n * 0x48, &ok);
    return ok ? e : 0;
}

/* the player's slot 0: command name (printable, under 64), frame, rate */
static int read_as(uint64_t actor, Sample *out) {
    uint64_t ctrl = as_controller(actor), slot;
    int ok = 1;
    if (!ctrl || !(slot = as_slot(ctrl, 0, NULL))) return 0;
    const uint64_t np = rd64(slot + 0x10, &ok);
    if (!ok || !np) return 0;
    uint8_t buf[64];
    int len = -1;
    for (int i = 0; i < 64; i++) {   /* (byte by byte: a name that ends at the end of a mapped page still reads) */
        if (!hl_game_read(np + (uint64_t)i, &buf[i], 1)) return 0;
        if (!buf[i]) { len = i; break; }
        if (buf[i] < 0x20 || buf[i] > 0x7e) return 0;
    }
    if (len <= 0) return 0;
    memcpy(out->name, buf, (size_t)len + 1);
    uint32_t f = rd32(slot + 0xe8, &ok), r = rd32(slot + 0xd4, &ok);
    if (!ok) return 0;
    memcpy(&out->frame, &f, 4);
    memcpy(&out->rate, &r, 4);
    if (!(out->frame > -1e5f && out->frame < 1e5f) || !(out->rate > -100.f && out->rate < 100.f)) return 0;
    out->valid = 1;
    return 1;
}

static void set_state(int s, const char *why) {
    hos_log("coop puppet: state %d -> %d (%s), tick %u", U->state, s, why, P.tick);
    U->state = s;
    U->since = 0;
}

static void write_pos(uint64_t actor, const float pos[3]) {
    hl_game_write(actor + 0x31c, pos, 12);
    hl_game_write(actor + 0x358, pos, 12);
}

/* the facing: the figure's own rotation is made by its body, so it is turned the way the game turns a body: an angular velocity about
   the vertical, a step of the way to the wanted yaw each frame (HL_COOP_TURN=0 writes the rotation instead, which does not turn it) */
static float turn_sign = 1.f;
/* the body f_8094fde0 reaches from the actor (the function is given an object whose +24 is the actor): [[[[[[actor+0x270]+0x50]+0x20]+0x10]+0x18]+0, every hop read checked (0 when one is not a guest pointer); with `log`, the hops' values */
static uint64_t body_of(uint64_t actor, const char *who) {
    static unsigned hop[6] = { 0x270, 0x50, 0x20, 0x10, 0x18, 0 };   /* (HL_COOP_BODY_HOPS=a,b,c,d,e,f in hex tries another walk without a build) */
    static int parsed;
    if (!parsed) {
        parsed = 1;
        const char *e = getenv("HL_COOP_BODY_HOPS");
        unsigned h[6];
        if (e && sscanf(e, "%x,%x,%x,%x,%x,%x", &h[0], &h[1], &h[2], &h[3], &h[4], &h[5]) == 6) memcpy(hop, h, sizeof hop);
    }
    uint64_t p = actor, vals[7] = { 0 };
    int ok = 1, n = 0;
    for (; n < 5; n++) {
        ok = 1;
        p = rd64(p + hop[n], &ok);
        vals[n] = p;
        if (!ok || !p || !hl_game_ok(p, 8)) break;
    }
    if (who) hos_log("coop puppet: %s body chain: %llx %llx %llx %llx %llx (%s)", who, (unsigned long long)vals[0], (unsigned long long)vals[1], (unsigned long long)vals[2],
                     (unsigned long long)vals[3], (unsigned long long)vals[4], n == 5 ? "whole" : "broken");
    if (n < 5) return 0;
    ok = 1;
    const uint64_t body = rd64(vals[4] + hop[5], &ok);   /* (the last read: the body itself) */
    return ok && body && hl_game_ok(body, 8) ? body : 0;
}
static void turn_to(Ctx *c, float want_yaw, uint64_t player) {
    static int logged;
    float rot[9];
    if (!hl_game_read(U->puppet + 0x328, rot, 36) || !finite_ok(rot, 9)) return;
    if (!logged) { logged = 1; body_of(player, "player"); body_of(U->puppet, "puppet"); }
    const uint64_t body = body_of(U->puppet, NULL);
    if (!body) return;
    float d = want_yaw - atan2f(rot[2], rot[0]);
    while (d > 3.14159265f) d -= 6.2831853f;
    while (d < -3.14159265f) d += 6.2831853f;
    P.yaw_err = d;
    const float v[3] = { 0.f, turn_sign * d * 0.5f * 60.f, 0.f };   /* (the body's next angular velocity, radians a second: half the way each frame) */
    const Ctx keep = *c;
    uint32_t b0, b1, b2;
    memcpy(&b0, &v[0], 4); memcpy(&b1, &v[1], 4); memcpy(&b2, &v[2], 4);
    a64_vset64(c->vreg[0], b0); a64_vset64(c->vreg[1], b1); a64_vset64(c->vreg[2], b2);
    const uint64_t args[1] = { body };
    gcall(c, F_ANGVEL, args, 1, NULL);
    *c = keep;
}

/* HL_COOP_TURN=2: the figure's facing through the actor's own basis (three vectors of three floats; the mapper reads it at actor+816 / 828 / 840:
   HL_COOP_BASIS_AT=<hex offset> moves it, HL_COOP_BASIS_T=1 writes the transpose); the value read back before the next write says whether
   something else writes it each frame (counted in P.basis_over, "overwritten" in the tick line) */
static unsigned basis_at = 0x330;
static int basis_t;
static float basis_last[9];
static int basis_have;
static void write_basis(uint64_t actor, const float rr[9], float want_yaw) {
    float cur[9];
    if (hl_game_read(actor + basis_at, cur, 36) && basis_have) {
        float m = 0.f;
        for (int i = 0; i < 9; i++) { const float d = cur[i] - basis_last[i]; m = d > m ? d : (-d > m ? -d : m); }
        if (m > 0.01f) P.basis_over++;
        P.yaw_err = want_yaw - atan2f(cur[2], cur[0]);
        while (P.yaw_err > 3.14159265f) P.yaw_err -= 6.2831853f;
        while (P.yaw_err < -3.14159265f) P.yaw_err += 6.2831853f;
    }
    float w[9];
    for (int i = 0; i < 9; i++) w[i] = basis_t ? rr[(i % 3) * 3 + i / 3] : rr[i];
    hl_game_write(actor + basis_at, w, 36);
    memcpy(basis_last, w, sizeof w);
    basis_have = 1;
}
/* the floats from +0x31c (position, then the rotation and what follows it), to see which of them follow a player's yaw */
static void dump_floats(const char *who, uint64_t actor) {
    float f[14];
    if (!hl_game_read(actor + 0x31c, f, sizeof f)) return;
    hos_log("coop puppet: %s +0x31c: %.2f %.2f %.2f | %.2f %.2f %.2f | %.2f %.2f %.2f | %.2f %.2f %.2f | %.2f %.2f", who,
            f[0], f[1], f[2], f[3], f[4], f[5], f[6], f[7], f[8], f[9], f[10], f[11], f[12], f[13]);
}

/* HL_COOP_TURN=3: the facing through the body's angular velocity, the way the game turns a controller body: f_804f47b0 (body, out vec3, target quaternion)
   or f_8014aad0 (quaternion, out, body) COMPUTE the angular velocity that reaches the target in one step, f_8014b790 (body, pointer to a vec3) applies it.
   HL_COOP_QUAT=1 the second order, 2 the first (default), 5 no computing: omega = HL_COOP_GAIN (default 20) times the yaw error. The omega and the yaw read
   back from actor+0x328 are logged for the first frames; the flags at body+112 of the player's body and the puppet's are logged once. */
static int quat_mode = 2;
static float quat_gain = 20.f, quat_maxw = 60.f;
static unsigned qlog;
static void quat_turn(Ctx *c, float want_yaw, uint64_t player) {
    const uint64_t body = body_of(U->puppet, NULL);
    static int flagged;
    if (!flagged) {
        flagged = 1;
        const uint64_t pb = body_of(player, NULL);
        uint32_t pf[2] = { 0, 0 }, uf[2] = { 0, 0 };
        if (pb) hl_game_read(pb + 112, pf, 8);
        if (body) hl_game_read(body + 112, uf, 8);
        hos_log("coop puppet: body flags +112: player %08x %08x, puppet %08x %08x", pf[0], pf[1], uf[0], uf[1]);
    }
    if (!body) return;
    float rot[9], d = 0.f;
    if (hl_game_read(U->puppet + 0x328, rot, 36) && finite_ok(rot, 9)) {
        d = want_yaw - atan2f(rot[2], rot[0]);
        while (d > 3.14159265f) d -= 6.2831853f;
        while (d < -3.14159265f) d += 6.2831853f;
        P.yaw_err = d;
    }
    const float q[4] = { 0.f, sinf(want_yaw * 0.5f), 0.f, cosf(want_yaw * 0.5f) };
    float om[3] = { 0.f, 0.f, 0.f };
    if (quat_mode == 5) om[1] = quat_gain * d;
    else {
        if (!hl_game_write(U->block + B_VEC, q, 16) || !hl_game_write(U->block + B_OUT, om, 12)) return;
        const Ctx keep = *c;
        if (quat_mode == 1) { const uint64_t args[3] = { U->block + B_VEC, U->block + B_OUT, body }; gcall(c, F_QUAT_A, args, 3, NULL); }
        else { const uint64_t args[3] = { body, U->block + B_OUT, U->block + B_VEC }; gcall(c, F_QUAT_B, args, 3, NULL); }
        *c = keep;
        if (!hl_game_read(U->block + B_OUT, om, 12) || !finite_ok(om, 3)) return;
    }
    if (qlog < 24) { qlog++; hos_log("coop puppet: turn want %.2f read %.2f omega %.3f %.3f %.3f", want_yaw, atan2f(rot[2], rot[0]), om[0], om[1], om[2]); }
    if (!hl_game_write(U->block + B_OUT, om, 12)) return;
    const Ctx keep2 = *c;
    const uint64_t a2[2] = { body, U->block + B_OUT };
    gcall(c, F_ANGVEL, a2, 2, NULL);
    *c = keep2;
}

/* The figure's PLACE through its body. Once the body is given an angular velocity each frame (quat_turn), the engine takes the figure's whole transform
   from the body: a place written in the actor (write_pos) is put back the next frame and the figure is drawn where its body stayed (seen 30 Nov: the other
   player's Link standing at the spot it was created on while its player walked 100 m). So the body is moved the way it is turned: its next linear velocity
   (F_LINVEL) is the one that takes it from where the engine left it (actor+0x31c, read before anything is written) to the wanted place in one frame. */
static int move_mode = 5;
static float move_maxv = 60.f;
static unsigned mlog;
/* DIAGNOSIS (30 Nov: the linear velocity on the chain's body does not move the figure). HL_COOP_MOVE=3 calls a function chosen at launch on an object
   chosen at launch: HL_COOP_MOVE_FN=<hex address>, HL_COOP_MOVE_OBJ=0 the body, 1..5 the chain's hops ([actor+0x270] first), 9 the actor;
   HL_COOP_MOVE_SIG=1 (object, pointer to the velocity), 2 (object, pointer to the wanted place), 3 (object, pointer to the wanted place, 1).
   HL_COOP_MOVE=4 writes the wanted place at HL_COOP_POS_OFF (hex) of that object. HL_COOP_MOVE_DIAG=1 logs once, for the body and each hop, its first
   ten 64-bit words and every offset under 0x400 where three floats equal the figure's place (where a body keeps its place). */
static uint64_t move_fn;
static int move_obj, move_sig = 1, move_diag;
static unsigned move_pos_off;
static int chain_vals(uint64_t actor, uint64_t v[6]) {   /* v[0] the body, v[1..5] the hops; how many hops held */
    static const unsigned hop[5] = { 0x270, 0x50, 0x20, 0x10, 0x18 };
    uint64_t p = actor;
    int n = 0;
    memset(v, 0, 6 * sizeof v[0]);
    for (; n < 5; n++) {
        int ok = 1;
        p = rd64(p + hop[n], &ok);
        if (!ok || !p || !hl_game_ok(p, 8)) break;
        v[1 + n] = p;
    }
    if (n == 5) { int ok = 1; const uint64_t b = rd64(v[5], &ok); if (ok && b && hl_game_ok(b, 8)) v[0] = b; }
    return n;
}
static void move_diag_once(const float cur[3]) {
    uint64_t v[6];
    const int n = chain_vals(U->puppet, v);
    hos_log("coop puppet: diag: the chain held %d hops; the figure at %.2f %.2f %.2f", n, cur[0], cur[1], cur[2]);
    for (int k = 0; k < 6; k++) {
        if (!v[k]) continue;
        uint64_t w[10] = { 0 };
        hl_game_read(v[k], w, sizeof w);
        hos_log("coop puppet: diag: object %d (%s) %llx: %llx %llx %llx %llx %llx | %llx %llx %llx %llx %llx", k, k ? "hop" : "body", (unsigned long long)v[k],
                (unsigned long long)w[0], (unsigned long long)w[1], (unsigned long long)w[2], (unsigned long long)w[3], (unsigned long long)w[4],
                (unsigned long long)w[5], (unsigned long long)w[6], (unsigned long long)w[7], (unsigned long long)w[8], (unsigned long long)w[9]);
        static float f[0x100];
        for (unsigned base = 0; base < 0x400; base += 0x100) {
            if (!hl_game_read(v[k] + base, f, 0x100 + 8)) continue;
            for (unsigned o = 0; o < 0x100; o += 4) {
                const float *q = (const float *)((const char *)f + o);
                if (fabsf(q[0] - cur[0]) < 0.05f && fabsf(q[1] - cur[1]) < 1.5f && fabsf(q[2] - cur[2]) < 0.05f)
                    hos_log("coop puppet: diag: object %d + 0x%x holds the place: %.2f %.2f %.2f", k, base + o, q[0], q[1], q[2]);
            }
        }
    }
}
static int body_move(Ctx *c, const float want[3]) {
    const uint64_t body = body_of(U->puppet, NULL);
    float cur[3], v[3] = { 0.f, 0.f, 0.f };
    if (!body || !hl_game_read(U->puppet + 0x31c, cur, 12) || !finite_ok(cur, 3)) return 0;
    const uint64_t now = hl_net_now_ms();
    float dt = U->mv_ms && now > U->mv_ms ? (float)(now - U->mv_ms) / 1000.f : 1.f / 60.f;
    U->mv_ms = now;
    if (dt < 1.f / 120.f) dt = 1.f / 120.f;
    if (dt > 1.f / 20.f) dt = 1.f / 20.f;
    if (move_mode == 2) {
        if (!hl_game_write(U->block + B_VEC, want, 12) || !hl_game_write(U->block + B_OUT, v, 12)) return 0;
        const Ctx keep = *c;
        const uint64_t args[3] = { U->block + B_VEC, U->block + B_OUT, body };
        gcall(c, F_VEL_TO, args, 3, NULL);
        *c = keep;
        if (!hl_game_read(U->block + B_OUT, v, 12) || !finite_ok(v, 3)) return 0;
    } else {
        for (int q = 0; q < 3; q++) v[q] = (want[q] - cur[q]) / dt;
    }
    const float len = sqrtf(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
    if (len > move_maxv) { for (int q = 0; q < 3; q++) v[q] *= move_maxv / len; }
    if (move_diag == 1 && U->since > 120) { move_diag = 2; move_diag_once(cur); }
    if (move_mode >= 3) {
        uint64_t cv[6];
        chain_vals(U->puppet, cv);
        const uint64_t obj = move_obj == 9 ? U->puppet : (move_obj >= 0 && move_obj <= 5 ? cv[move_obj] : 0);
        if (mlog < 6 || (mlog % 120) == 0)
            hos_log("coop puppet: move %d: object %d = %llx, the figure at %.2f %.2f %.2f, wanted %.2f %.2f %.2f, velocity %.2f %.2f %.2f", move_mode, move_obj,
                    (unsigned long long)obj, cur[0], cur[1], cur[2], want[0], want[1], want[2], v[0], v[1], v[2]);
        mlog++;
        if (!obj) return 0;
        if (move_mode == 4) return move_pos_off && hl_game_write(obj + move_pos_off, want, 12);
        if (!move_fn || !hl_game_write(U->block + B_OUT, v, 12) || !hl_game_write(U->block + B_VEC, want, 12)) return 0;
        const Ctx keep3 = *c;
        const uint64_t a3[3] = { obj, U->block + (move_sig == 1 ? B_OUT : B_VEC), 1 };
        gcall(c, move_fn, a3, move_sig == 3 ? 3 : 2, NULL);
        *c = keep3;
        return 1;
    }
    if (mlog < 12 || (P.trace >= 2 && (mlog % 60) == 0))
        hos_log("coop puppet: move: the body at %.2f %.2f %.2f, wanted %.2f %.2f %.2f, velocity %.2f %.2f %.2f (dt %.1f ms)", cur[0], cur[1], cur[2], want[0], want[1], want[2],
                v[0], v[1], v[2], dt * 1000.f);
    mlog++;
    if (!hl_game_write(U->block + B_OUT, v, 12)) return 0;
    const Ctx keep2 = *c;
    const uint64_t a2[2] = { body, U->block + B_OUT };
    gcall(c, F_LINVEL, a2, 2, NULL);
    *c = keep2;
    return 1;
}

/* HL_COOP_MOVE=5, the default: the game's OWN way to move an actor that has a physics body, as its "force set matrix" node does: the place (+0x31c) and
   the 3x3 rotation (+0x328) are written, then the actor's virtual at slot 0x218 is called with (actor, 0): it hands the transform to the body. Known from
   Squadala's public documentation (daurosk and contributors, docs/addresses.md "kSetMatrix"); none of its code is used. A plain write is undone the next
   frame (the body rules the figure: f_80156ae0 writes +0x31c from it each frame, seen with a write watch), and a linear velocity on the body is never
   consumed (the figure's body is not stepped). The function is read from the figure's own vtable and must lie in the game's main module. */
static int setter_logged;
static int actor_set(Ctx *c, const float pos[3], const float rot[9]) {
    int ok = 1;
    const uint64_t vt = rd64(U->puppet, &ok);
    const uint64_t fn = ok && vt && hl_game_ok(vt + 0x218, 8) ? rd64(vt + 0x218, &ok) : 0;
    if (!ok || fn < MAIN(0) || fn >= MAIN(0x8000000)) {
        if (!setter_logged) { setter_logged = 1; hos_log("coop puppet: no set-matrix virtual (vtable %llx, slot %llx): the place is written only", (unsigned long long)vt, (unsigned long long)fn); }
        return 0;
    }
    if (!hl_game_write(U->puppet + 0x31c, pos, 12) || !hl_game_write(U->puppet + 0x328, rot, 36)) return 0;
    if (!setter_logged) { setter_logged = 1; hos_log("coop puppet: moved by its set-matrix virtual %llx (vtable %llx)", (unsigned long long)fn, (unsigned long long)vt); }
    const Ctx keep = *c;
    const uint64_t a[2] = { U->puppet, 0 };
    gcall(c, fn, a, 2, NULL);
    *c = keep;
    return 1;
}

static void write_pose(uint64_t actor, const float pos[3], const float rot[9]) {
    hl_game_write(actor + 0x31c, pos, 12);
    hl_game_write(actor + 0x328, rot, 36);
    hl_game_write(actor + 0x358, pos, 12);   /* the pending transform the engine's setter keeps (applied by the actor's calc) */
    hl_game_write(actor + 0x364, rot, 36);
}

static void target_of(const float pos[3], const float rot[9], float out[3]) {
    if (NETON) { out[0] = pos[0]; out[1] = pos[1]; out[2] = pos[2]; return; }   /* (the other player's own place) */
    /* beside the player along his own right: the rotation's first row (the layout reads as rows) scaled by the offset */
    float rx = P.ahead ? rot[6] : rot[0], rz = P.ahead ? rot[8] : rot[2];   /* (HL_COOP_PUPPET_DIR=ahead: along the third row, in front or behind) */
    if (!(rx * rx + rz * rz > 0.25f)) { rx = 1.f; rz = 0.f; }
    out[0] = pos[0] + rx * P.offset;
    out[1] = pos[1];
    out[2] = pos[2] + rz * P.offset;
}

static void create_puppet(Ctx *c, const float pos[3], const float rot[9]) {
    int ok = 1;
    const char *an = (NETON && !P.actor_set) ? (U->age ? "CoopPuppet_Adult" : "CoopPuppet_Child") : P.actor_name;
    if (!U->block) {
        uint64_t b = 0;
        const uint64_t a[1] = { B_SIZE };
        if (!gcall(c, F_MALLOC, a, 1, &b) || !b || !hl_game_ok(b, B_SIZE)) { hos_log("coop puppet: no memory block"); P.on = 0; return; }
        U->block = b;
    }
    const uint64_t mgr = rd64(A_MGR_PTR, &ok), got = rd64(A_GOT_EMPTY, &ok);
    if (!ok || !mgr) return;
    uint8_t blk[B_SIZE];
    memset(blk, 0, sizeof blk);
    float t[3];
    target_of(pos, rot, t);
    memcpy(blk + B_ARG, t, 12);
    const float ident[9] = { 1, 0, 0, 0, 1, 0, 0, 0, 1 };
    memcpy(blk + B_ARG + 0x0c, rot, 36);
    (void)ident;
    const float one[3] = { 1, 1, 1 };
    memcpy(blk + B_ARG + 0x30, one, 12);
    memcpy(blk + B_ARG + 0x40, &got, 8);
    const uint32_t v1 = 1;
    memcpy(blk + B_ARG + 0x98, &v1, 4);
    const uint64_t chars = U->block + B_CHARS;
    memcpy(blk + B_NAME, &chars, 8);
    const int len = (int)strlen(an);
    memcpy(blk + B_NAME + 8, &len, 4);
    memcpy(blk + B_CHARS, an, (size_t)len + 1);
    if (!hl_game_write(U->block, blk, B_SIZE)) return;
    const uint64_t args[8] = { mgr, U->block + B_NAME, U->block + B_ARG, U->block + B_HANDLE, 1, 0, 0, 0 };
    uint64_t r = 0;
    if (!gcall(c, F_CREATE, args, 8, &r)) { hos_log("coop puppet: create call refused"); P.on = 0; return; }
    P.created++;
    hos_log("coop puppet: create '%s' asked at %.2f %.2f %.2f (returned %llx)", an, t[0], t[1], t[2], (unsigned long long)r);
    set_state(ST_WAIT, "create asked");
}

static void wait_puppet(Ctx *c) {
    int ok = 1;
    const uint64_t req = rd64(U->block + B_HANDLE, &ok);
    if (!ok || !req) { if (U->since > 600) { hos_log("coop puppet: no create request after 600 frames: give up"); P.on = 0; } return; }
    const uint32_t w0 = rd32(req, &ok);
    const uint64_t actor = rd64(req + 8, &ok);
    if (!ok) { hos_log("coop puppet: request %llx unreadable", (unsigned long long)req); set_state(ST_IDLE, "request unreadable"); return; }
    const unsigned st = w0 & 0xffff;
    if ((U->since & 63) == 1) hos_log("coop puppet: request %llx state %u actor %llx", (unsigned long long)req, st, (unsigned long long)actor);
    if (st == 3) {
        const uint64_t args[3] = { req, 1, 0 };
        uint64_t r = 0;
        gcall(c, F_TAKE, args, 3, &r);
        uint64_t zero = 0;
        hl_game_write(U->block + B_HANDLE, &zero, 8);
        U->puppet = actor;
        hos_log("coop puppet: taken, actor %llx", (unsigned long long)actor);
        set_state(ST_LIVE, "request ready");
    } else if (st >= 5 && st <= 6) {
        const uint64_t args[1] = { req };
        uint64_t zero = 0;
        hl_game_write(U->block + B_HANDLE, &zero, 8);
        hos_log("coop puppet: create failed (request state %u)", st);
        P.on = 0;
        (void)args;
    } else if (U->since > 900) {
        hos_log("coop puppet: create not ready after 900 frames (state %u): give up", st);
        P.on = 0;
    }
}

static void as_play(Ctx *c, const char *name, float rate) {
    uint8_t rq[0x30];
    memset(rq, 0, sizeof rq);
    const uint64_t nb = U->block + B_ASNAME + (uint64_t)(U->as_flip++ & 1) * 0x50;
    char nm[0x50];
    memset(nm, 0, sizeof nm);
    strncpy(nm, name, 0x4f);
    hl_game_write(nb, nm, sizeof nm);
    const float m1 = -1.f;
    memcpy(rq, &U->puppet, 8);
    memcpy(rq + 8, &nb, 8);
    memcpy(rq + 0x14, &rate, 4);
    memcpy(rq + 0x18, &m1, 4);
    memcpy(rq + 0x1c, &m1, 4);
    rq[0x20] = 0;
    hl_game_write(U->block + B_ASREQ, rq, sizeof rq);
    const uint64_t args[1] = { U->block + B_ASREQ };
    gcall(c, F_AS_PLAY, args, 1, NULL);
}

/* (the frame function takes its argument in s0: set it, call, put the registers back) */
static void as_set_frame(Ctx *c, uint64_t ctrl, float frame) {
    uint32_t bits;
    memcpy(&bits, &frame, 4);
    const Ctx keep = *c;
    a64_vset64(c->vreg[0], bits);
    const uint64_t args[2] = { ctrl, 0 };
    gcall(c, F_AS_FRAME, args, 2, NULL);
    *c = keep;
}

static void apply_sample(Ctx *c, const Sample *d);
static void shadow_pose(Ctx *c, uint64_t player) {
    Sample s;
    memset(&s, 0, sizeof s);
    read_as(player, &s);
    U->ring[U->ring_n % RING] = s;
    U->ring_n++;
    if (U->ring_n <= SHADOW_DELAY) return;
    apply_sample(c, &U->ring[(U->ring_n - 1 - SHADOW_DELAY) % RING]);
}

/* the puppet plays `d`: its command when it changed, its frame when the puppet's is more than 3 frames off */
static void apply_sample(Ctx *c, const Sample *d) {
    if (!d->valid) return;
    const uint64_t ctrl = as_controller(U->puppet);
    if (!ctrl) return;
    if (strcmp(d->name, U->played)) {
        as_play(c, d->name, d->rate);
        as_set_frame(c, ctrl, d->frame);
        int count = 0;
        as_slot(ctrl, 0, &count);
        for (int i = 1; i < count && i < 8; i++) {   /* the upper body and the face are other slots: they play slot 0's command */
            const uint64_t args[5] = { U->puppet, 0, (uint64_t)i, 0, 0 };
            gcall(c, F_AS_SYNC, args, 5, NULL);
        }
        strncpy(U->played, d->name, sizeof U->played - 1);
        hos_log("coop puppet: plays '%s' (the player's, 30 frames ago) from frame %.1f", d->name, d->frame);
    } else {
        int ok = 1;
        uint64_t slot = as_slot(ctrl, 0, NULL);
        uint32_t fb = slot ? rd32(slot + 0xe8, &ok) : 0;
        float now;
        memcpy(&now, &fb, 4);
        if (slot && ok && (now - d->frame > 3.f || d->frame - now > 3.f)) as_set_frame(c, ctrl, d->frame);
    }
}

static void delete_puppet(Ctx *c, const char *why) {
    int ok = 1;
    const uint32_t st = U->puppet ? rd32(U->puppet + 0x2c, &ok) : 0;
    if (U->puppet && ok && st == 4) {
        const uint64_t args[2] = { U->puppet, 0 };
        gcall(c, F_DELETE, args, 2, NULL);
        P.deletes++;
        hos_log("coop puppet: deleted (%s)", why);
    } else {
        hos_log("coop puppet: gone already (%s), actor state %u", why, st);
    }
    U->puppet = 0;
    U->sy_set = 0;
    U->mv_ms = 0;
    U->played[0] = 0;
    U->ring_n = 0;
    memset(U->ring, 0, sizeof U->ring);
}

/* the map's name as the engine's "map:" line has it ("KokiriForest_Child (child)"): a scene id (FNV-1a of the name before the age) and the age */
extern void hos_crash_times(double *since_play, double *since_map, char *map, size_t cap);
static uint32_t local_scene, local_age;
static void read_scene(void) {
    char map[100];
    double a, b;
    map[0] = 0;
    hos_crash_times(&a, &b, map, sizeof map);
    if (!map[0]) return;
    uint32_t h = 2166136261u;
    for (const char *q = map; *q && !(q[0] == ' ' && q[1] == '('); q++) h = (h ^ (uint8_t)*q) * 16777619u;
    local_scene = h ? h : 1;
    local_age = strstr(map, "(adult)") ? 1 : 0;
}

/* one puppet's frame: `want` = its remote (or the test's player) is there; (rpos, rrot, rs, rage) the place and pose it shows */
static void run_slot(Ctx *c, Pup *u, int want, const float rpos[3], const float rrot[9], const Sample *rs, int rage, const float pos[3], const float rot[9], uint64_t player) {
    U = u;
    if (want && U->state == ST_LIVE && U->age != rage && NETON) { delete_puppet(c, "its player's age changed"); set_state(ST_IDLE, "age"); }
    switch (U->state) {
    case ST_IDLE:
        if (want && ((NETON && U->since >= 60) || (!NETON && U->since >= 180))) { U->age = rage; create_puppet(c, rpos, rrot); }
        else if (!want) U->rid = -1;
        break;
    case ST_WAIT:
        wait_puppet(c);
        break;
    case ST_LIVE: {
        int ok = 1;
        if (rd32(U->puppet + 0x2c, &ok) != 4 || !ok) {
            hos_log("coop puppet: the engine removed it (state %u)", rd32(U->puppet + 0x2c, &ok));
            U->puppet = 0;
            set_state(ST_IDLE, "removed by the engine");
            U->since = 0;
            break;
        }
        if (!want) { delete_puppet(c, "the other player is gone or elsewhere"); set_state(ST_IDLE, "remote gone"); U->rid = -1; break; }
        float t[3], rr[9];
        memcpy(rr, rrot, sizeof rr);
        if (!NETON && P.face_back == 2.f) { for (int q = 0; q < 3; q++) { rr[q] = -rr[q]; rr[6 + q] = -rr[6 + q]; } }   /* (the same turn read the other way: the rows) */
        else if (!NETON && P.face_back > 0.f) { rr[0] = -rr[0]; rr[3] = -rr[3]; rr[6] = -rr[6]; rr[2] = -rr[2]; rr[5] = -rr[5]; rr[8] = -rr[8]; }   /* (turned round: faces the camera behind the player) */
        if (!NETON && P.spin) {   /* HL_COOP_SPIN=1 (a test): the target yaw turns a little each frame, to see in pictures whether the figure turns */
            P.spin_yaw += 0.04f;
            const float cs = cosf(P.spin_yaw), sn = sinf(P.spin_yaw), m[9] = { cs, 0, sn, 0, 1, 0, -sn, 0, cs };
            memcpy(rr, m, sizeof rr);
        }
        target_of(rpos, rr, t);
        if (!NETON && P.fixed) { if (!P.have_fix) { memcpy(P.fix, t, sizeof t); P.have_fix = 1; } memcpy(t, P.fix, sizeof t); }   /* (HL_COOP_PUPPET_FIX=1: stays where it first stood, so the player can walk into it) */
        if (!NETON) {   /* (what its body does: where the engine left it since our last write, and how near the player came) */
            float q[3];
            if (hl_game_read(U->puppet + 0x31c, q, 12)) {
                const float ex = q[0] - P.lastw[0], ez = q[2] - P.lastw[2], dev = sqrtf(ex * ex + ez * ez);
                if (P.wrote && dev > P.maxdev) P.maxdev = dev;
                const float dx = q[0] - pos[0], dz = q[2] - pos[2], d = sqrtf(dx * dx + dz * dz);
                if (P.mind == 0.f || d < P.mind) P.mind = d;
            }
            P.lastw[0] = t[0]; P.lastw[2] = t[2]; P.wrote = 1;
        }
        if (P.trace >= 2 && NETON) {   /* where the engine left the figure since our last write, and what we are about to write */
            float qb[3] = { 0, 0, 0 };
            hl_game_read(U->puppet + 0x31c, qb, 12);
            hos_log("coop trace rb %llu write %.3f %.3f readback %.3f %.3f", (unsigned long long)hl_net_now_ms(), t[0], t[2], qb[0], qb[2]);
        }
        if (P.turn == 2) { write_pos(U->puppet, t); write_basis(U->puppet, rr, atan2f(rr[2], rr[0])); }
        else if (P.turn == 3) {
            float ty = atan2f(rr[2], rr[0]);
            if (NETON) {   /* (a late or a far-off packet is not a snap: toward the received yaw at most quat_maxw radians a second, the shortest way round) */
                if (!U->sy_set) { U->syaw = ty; U->sy_set = 1; }
                float dd = ty - U->syaw;
                while (dd > 3.14159265f) dd -= 6.2831853f;
                while (dd < -3.14159265f) dd += 6.2831853f;
                const float lim = quat_maxw / 60.f;
                U->syaw += dd > lim ? lim : (dd < -lim ? -lim : dd);
                ty = U->syaw;
            }
            const float cyw = cosf(ty), syw = sinf(ty), mw[9] = { cyw, 0, syw, 0, 1, 0, -syw, 0, cyw };
            if (move_mode == 5 && actor_set(c, t, mw)) { /* (place and facing in one call of the game's own setter) */ }
            else {
                if (!move_mode || move_mode == 5 || !body_move(c, t)) write_pos(U->puppet, t);   /* (the earlier ways: see body_move) */
                quat_turn(c, ty, player);
            }
        }
        else if (P.turn) { write_pos(U->puppet, t); turn_to(c, atan2f(rr[2], rr[0]), player); }
        else write_pose(U->puppet, t, rr);
        if (NETON) apply_sample(c, rs);
        else if (P.shadow) shadow_pose(c, player);
        if (!NETON && P.dump && (U->since % 60) == 0) { dump_floats("player", player); dump_floats("puppet", U->puppet); }
        if ((U->since % 300) == 0) {
            float q[3];
            hl_game_read(U->puppet + 0x31c, q, 12);
            hos_log("coop puppet: tick %u slot %d player %.2f %.2f %.2f puppet %.2f %.2f %.2f (lives %u deletes %u, closest %.2f, pushed off its place by up to %.2f, yaw error %.2f, basis overwritten %u times)", P.tick,
                    (int)(U - UP), pos[0], pos[1], pos[2], q[0], q[1], q[2], P.lives, P.deletes, P.mind, P.maxdev, P.yaw_err, P.basis_over);
        }
        break;
    }
    default: break;
    }
}

static void coop_after(Ctx *c, HlWrapCall *call) {
    (void)call;
    if (!P.on) return;
    if (!P.thread) P.thread = &thread_id_probe;
    if (P.thread != &thread_id_probe) {
        if (!P.thread_warned) { P.thread_warned = 1; hos_log("coop puppet: called from a second thread: refused"); }
        return;
    }
    P.tick++;
    if (P.tick == 1 || (P.tick % 1800) == 0) hos_log("coop puppet: alive, tick %u", P.tick);
    for (int i = 0; i < MAX_PUP; i++) UP[i].since++;
    if ((P.tick % 20) == 1) read_scene();
    const uint64_t player = player_actor();
    float pos[3], rot[9];
    const int have = player && read_pose(player, pos, rot) && finite_ok(pos, 3) && finite_ok(rot, 9);
    float rp[HL_COOP_MAX_PEERS][3], rr[HL_COOP_MAX_PEERS][9];
    Sample rs[HL_COOP_MAX_PEERS];
    int shown[HL_COOP_MAX_PEERS];
    memset(rs, 0, sizeof rs);
    memset(shown, 0, sizeof shown);
    if (NETON) {
        HlCoopMsg lm;
        memset(&lm, 0, sizeof lm);
        lm.type = HL_COOP_STATE;
        if (have) {
            Sample ls;
            memset(&ls, 0, sizeof ls);
            read_as(player, &ls);
            memcpy(lm.pos, pos, sizeof pos);
            lm.yaw = atan2f(rot[2], rot[0]);
            lm.scene = local_scene;
            lm.age = (uint8_t)local_age;
            lm.tms = (uint32_t)hl_net_now_ms();
            if (P.trace) hos_log("coop trace snd %llu %.3f %.3f", (unsigned long long)hl_net_now_ms(), pos[0], pos[2]);
            if (ls.valid && hl_coop_name_ok(ls.name)) { memcpy(lm.anim, ls.name, strlen(ls.name) + 1); lm.frame = ls.frame; lm.rate = ls.rate; }
        }
        hl_net_pump(hl_net_now_ms(), have ? &lm : NULL, REM);
        const uint64_t tnow = hl_net_now_ms();
        int first = 1;
        for (int i = 0; i < HL_COOP_MAX_PEERS; i++) {
            HlCoopRemote *r = &REM[i];
            RemView *v = &RV[i];
            if (!r->valid) { v->init = 0; continue; }
            if (local_scene && r->scene && r->scene != local_scene) continue;   /* (another map: no puppet here) */
            shown[i] = 1;
            float vel[3] = { 0, 0, 0 }, yr = 0.f;
            if (r->pseen) {
                const uint32_t dt = r->tms - r->ptms;
                if (dt >= 1 && dt <= 400) {
                    const float k = 1000.f / (float)dt;
                    for (int q = 0; q < 3; q++) vel[q] = (r->pos[q] - r->ppos[q]) * k;
                    float dy = r->yaw - r->pyaw;
                    while (dy > 3.14159265f) dy -= 6.2831853f;
                    while (dy < -3.14159265f) dy += 6.2831853f;
                    yr = dy * k;
                }
            }
            {   /* the age of the newest state, from the sender's own clock: (now - his clock) less the lowest delay seen (the base the link cannot go below) */
                const int32_t o = (int32_t)((uint32_t)r->arr_ms - r->tms);
                if (!v->init || (int32_t)(o - v->offmin) < 0) v->offmin = o;
                else if (v->seen != r->count) v->offmin += (int32_t)(o - v->offmin) / 128;   /* (a slow rise: the clocks drift) */
            }
            const int32_t age32 = (int32_t)((uint32_t)tnow - r->tms - (uint32_t)v->offmin);
            const uint64_t age = age32 > 0 ? (uint64_t)age32 : 0;
            const float eff = age > 150 ? 150.f : (float)age;
            if (age > 150) NS.held++; else if (age > 0) NS.extr++;
            if (age > NS.maxage) NS.maxage = age;
            float pred[3];
            for (int q = 0; q < 3; q++) pred[q] = r->pos[q] + vel[q] * eff / 1000.f;
            const float pyaw = r->yaw + yr * eff / 1000.f;
            if (!v->init) { memset(v->off, 0, sizeof v->off); v->init = 1; v->seen = r->count; v->prev_arr = r->arr_ms; }
            else if (v->seen != r->count) {
                /* a newer state: the correction is the error of the PREVIOUS prediction (the state before it, carried to this moment along the same speed) against the new one,
                   added to what is left of the corrections before it and blended away: it acts on the prediction's error only, never on the motion (a blend of the shown place
                   toward the prediction is a low-pass filter and lags a mover by speed x time constant). A jump of over 3 m snaps. */
                float dist = 0.f;
                if (r->pseen) {
                    const int32_t oa = (int32_t)((uint32_t)tnow - r->ptms - (uint32_t)v->offmin);
                    const float oe = oa > 0 ? (oa > 150 ? 150.f : (float)oa) : 0.f;
                    for (int q = 0; q < 3; q++) v->off[q] = v->off[q] * 0.55f + ((r->ppos[q] + vel[q] * oe / 1000.f) - pred[q]);
                }
                for (int q = 0; q < 3; q++) dist += v->off[q] * v->off[q];
                dist = sqrtf(dist);
                if (dist > 3.f) memset(v->off, 0, sizeof v->off);
                else if (dist > NS.maxcorr) NS.maxcorr = dist;
                NS.recv += r->count - v->seen;
                if (r->arr_ms - v->prev_arr > NS.maxgap) NS.maxgap = r->arr_ms - v->prev_arr;
                v->seen = r->count; v->prev_arr = r->arr_ms;
            } else for (int q = 0; q < 3; q++) v->off[q] *= 0.55f;
            for (int q = 0; q < 3; q++) v->d[q] = pred[q] + v->off[q];
            memcpy(rp[i], v->d, sizeof rp[i]);
            const float cy = cosf(pyaw), sy = sinf(pyaw);
            const float m[9] = { cy, 0, sy, 0, 1, 0, -sy, 0, cy };
            memcpy(rr[i], m, sizeof m);
            if (r->anim[0]) { memcpy(rs[i].name, r->anim, HL_COOP_NAME); rs[i].frame = r->frame + r->rate * eff / 1000.f * 30.f; rs[i].rate = r->rate; rs[i].valid = 1; }
            if (first) {
                first = 0;
                if (P.trace) hos_log("coop trace shw %llu %.3f %.3f", (unsigned long long)tnow, v->d[0], v->d[2]);
                if (P.trace >= 2) hos_log("coop trace st %llu state %.3f %.3f vel %.3f %.3f age %llu pred %.3f %.3f off %.3f %.3f cnt %u", (unsigned long long)tnow, r->pos[0], r->pos[2],
                                          vel[0], vel[2], (unsigned long long)age, pred[0], pred[2], v->off[0], v->off[2], r->count);
                if (r->load_ms > r->arr_ms && tnow - r->load_ms < 2500 && tnow >= NS.next) hos_log("coop net: peer %d is loading", i);
            }
        }
        if (tnow >= NS.next) {
            if (NS.next && (NS.recv || NS.extr || NS.held))
{
                unsigned nb, nd, nl;
                hl_net_counters(&nb, &nd, &nl);
                hos_log("coop net: 1 s: states %u, newest state up to %llu ms old, largest gap %llu ms, frames extrapolated %u held %u, largest correction %.2f m (refused %u, dropped %u, loading heard %u)",
                        NS.recv, (unsigned long long)NS.maxage, (unsigned long long)NS.maxgap, NS.extr, NS.held, NS.maxcorr, nb, nd, nl);
            }
            memset(&NS, 0, sizeof NS);
            NS.next = tnow + 1000;
        }
    }
    if (!have || player != P.player) {   /* a zone change: the player's actor is not there or is another one */
        for (int k = 0; k < MAX_PUP; k++) {
            U = &UP[k];
            if (U->state == ST_LIVE || U->state == ST_WAIT) {
                if (U->state == ST_LIVE) delete_puppet(c, have ? "the player's actor changed" : "the player is gone");
                else { uint64_t z = 0; hl_game_write(U->block + B_HANDLE, &z, 8); }
                set_state(ST_IDLE, "zone change");
            }
            U->rid = -1;
            U->since = 0;
        }
        P.player = have ? player : 0;
        P.lost_wait = 0;
        P.mind = 0.f;
        return;
    }
    if (!NETON) {
        float id9[9];
        memcpy(id9, rot, sizeof id9);
        run_slot(c, &UP[0], 1, pos, id9, &rs[0], 0, pos, rot, player);
        return;
    }
    /* sessions: a slot for each remote shown (kept while it stays), freed when its remote is gone or on another map */
    for (int k = 0; k < MAX_PUP; k++) if (UP[k].rid >= 0 && !shown[UP[k].rid]) { /* its remote left: the slot's run deletes it */ }
    for (int i = 0; i < HL_COOP_MAX_PEERS; i++) {
        if (!shown[i]) continue;
        int has = 0;
        for (int k = 0; k < MAX_PUP; k++) if (UP[k].rid == i) has = 1;
        for (int k = 0; k < MAX_PUP && !has; k++) if (UP[k].rid < 0) { UP[k].rid = i; UP[k].since = UP[k].state == ST_IDLE ? 0 : UP[k].since; has = 1; }
    }
    for (int k = 0; k < MAX_PUP; k++) {
        const int id = UP[k].rid;
        const int want = id >= 0 && shown[id];
        static const float z3[3] = { 0, 0, 0 }, i9[9] = { 1, 0, 0, 0, 1, 0, 0, 0, 1 };
        static const Sample zs;
        run_slot(c, &UP[k], want, want ? rp[id] : z3, want ? rr[id] : i9, want ? &rs[id] : &zs, want ? REM[id].age : 0, pos, rot, player);
    }
}

/* hookshot_options.ini of the game folder (the Insert menu's rows keep multiplayer= and multiplayer_port= there; the address and the
   passphrase are lines to type): value of `key` in `out`, 1 when there */
static int ini_get(const char *key, char *out, size_t cap) {
    FILE *f = fopen("hookshot_options.ini", "rb");
    if (!f) return 0;
    static char ini[1 << 15];
    const size_t n = fread(ini, 1, sizeof ini - 1, f);
    fclose(f);
    ini[n] = 0;
    const size_t kl = strlen(key);
    for (char *l = ini; *l;) {
        char *e = strpbrk(l, "\r\n");
        const size_t len = e ? (size_t)(e - l) : strlen(l);
        if (len > kl && !strncmp(l, key, kl) && l[kl] == '=') {
            size_t v = len - kl - 1;
            if (v >= cap) v = cap - 1;
            memcpy(out, l + kl + 1, v);
            out[v] = 0;
            return 1;
        }
        l += len;
        while (*l == '\r' || *l == '\n') l++;
    }
    return 0;
}

__attribute__((constructor)) static void hl_coop_init(void) {
    {   /* (the game starts a helper from the same executable: it runs these constructors too and must not open a session) */
        const char *he = getenv("HL_COOP_HOST"), *hj = getenv("HL_COOP_JOIN"), *ht = getenv("HL_COOP_PUPPET_TEST");
        char info[200];
        const int helper = hl_net_is_helper_process(info, sizeof info);
        if (helper) { if ((he && *he) || (hj && *hj) || (ht && *ht)) hos_log("coop: helper process (%s): no co-op here", info); return; }
        if ((he && *he) || (hj && *hj)) hos_log("coop: the game process (%s): the co-op session is opened here", info);
    }
    const char *e = getenv("HL_COOP_PUPPET_TEST");
    const char *hp = getenv("HL_COOP_HOST"), *jn = getenv("HL_COOP_JOIN"), *pw = getenv("HL_COOP_PASS");
    char ini_host[16] = "", ini_join[96] = "", ini_pass[64] = "";
    if (!(hp && *hp) && !(jn && *jn)) {   /* (the Insert menu's Multiplayer row: 1 host, 2 join) */
        char v[64];
        if (ini_get("multiplayer", v, sizeof v) && (v[0] == '1' || v[0] == '2') && !v[1]) {
            char pv[16] = "0", addr[64] = "127.0.0.1";
            ini_get("multiplayer_port", pv, sizeof pv);
            ini_get("multiplayer_address", addr, sizeof addr);
            const int port = 47500 + (atoi(pv) < 0 || atoi(pv) > 9 ? 0 : atoi(pv));
            if (v[0] == '1') snprintf(ini_host, sizeof ini_host, "%d", port);
            else snprintf(ini_join, sizeof ini_join, "%s:%d", addr, port);
            if (ini_get("multiplayer_passphrase", ini_pass, sizeof ini_pass) && ini_pass[0]) pw = ini_pass;
            hp = ini_host[0] ? ini_host : NULL;
            jn = ini_join[0] ? ini_join : NULL;
        }
    }
    const int test = e && e[0] == '1' && !e[1];
    if (!test && !(hp && *hp) && !(jn && *jn)) return;
    if ((hp && *hp) || (jn && *jn)) {
        NETON = hl_net_open(hp && *hp ? hp : NULL, jn && *jn ? jn : NULL, pw);
        if (NETON) atexit(hl_net_close);
        else if (!test) return;
    }
    const char *ch = getenv("HL_COOP_CHAIN");
    if (ch) { unsigned a, b, d; if (sscanf(ch, "%x,%x,%x", &a, &b, &d) == 3 && a < 256 && b < 0x400 && d < 0x400) { cfg_k = a; cfg_l0 = b; cfg_l1 = d; } }
    for (int k = 0; k < MAX_PUP; k++) UP[k].rid = -1;
    const char *dr = getenv("HL_COOP_PUPPET_DIR");
    const char *tn = getenv("HL_COOP_TURN");
    P.turn = tn ? atoi(tn) : 3;   /* (3: the facing through the body's angular velocity; 0 writes the rotation, which does not turn the figure) */
    if (getenv("HL_COOP_BASIS_AT")) { unsigned v; if (sscanf(getenv("HL_COOP_BASIS_AT"), "%x", &v) == 1 && v < 0x800) basis_at = v; }
    basis_t = getenv("HL_COOP_BASIS_T") != NULL;
    P.dump = getenv("HL_COOP_DUMP") != NULL;
    P.spin = getenv("HL_COOP_SPIN") != NULL;
    P.trace = getenv("HL_COOP_TRACE") ? atoi(getenv("HL_COOP_TRACE")) : 0;
    if (getenv("HL_COOP_TRACE") && !P.trace) P.trace = 1;
    if (getenv("HL_COOP_TURN_SIGN") && atoi(getenv("HL_COOP_TURN_SIGN")) < 0) turn_sign = -1.f;
    if (getenv("HL_COOP_QUAT")) { const int qm = atoi(getenv("HL_COOP_QUAT")); if (qm == 1 || qm == 2 || qm == 5) quat_mode = qm; }
    if (getenv("HL_COOP_MAXW")) quat_maxw = (float)atof(getenv("HL_COOP_MAXW"));
    if (getenv("HL_COOP_MOVE")) { const int mm = atoi(getenv("HL_COOP_MOVE")); if (mm >= 0 && mm <= 5) move_mode = mm; }
    if (getenv("HL_COOP_MOVE_FN")) move_fn = strtoull(getenv("HL_COOP_MOVE_FN"), NULL, 16);
    if (getenv("HL_COOP_MOVE_OBJ")) move_obj = atoi(getenv("HL_COOP_MOVE_OBJ"));
    if (getenv("HL_COOP_MOVE_SIG")) move_sig = atoi(getenv("HL_COOP_MOVE_SIG"));
    if (getenv("HL_COOP_POS_OFF")) move_pos_off = (unsigned)strtoul(getenv("HL_COOP_POS_OFF"), NULL, 16);
    if (getenv("HL_COOP_MOVE_DIAG")) move_diag = atoi(getenv("HL_COOP_MOVE_DIAG")) != 0;
    if (getenv("HL_COOP_MAXV") && atof(getenv("HL_COOP_MAXV")) > 0.) move_maxv = (float)atof(getenv("HL_COOP_MAXV"));
    if (getenv("HL_COOP_GAIN")) quat_gain = (float)atof(getenv("HL_COOP_GAIN"));
    P.fixed = getenv("HL_COOP_PUPPET_FIX") != NULL;
    P.ahead = dr && !strcmp(dr, "ahead");
    const char *fc = getenv("HL_COOP_PUPPET_FACE");
    P.face_back = fc && !strcmp(fc, "back") ? 1.f : fc && !strcmp(fc, "back2") ? 2.f : 0.f;
    const char *n = getenv("HL_COOP_PUPPET_ACTOR");
    P.actor_set = n && *n;
    snprintf(P.actor_name, sizeof P.actor_name, "%s", n && *n && strlen(n) < 48 ? n : NETON ? "CoopPuppet_Child" : "Animal_Cow_LinkHouse");
    const char *p = getenv("HL_COOP_PUPPET_POSE");
    P.shadow = p && !strcmp(p, "shadow");
    const char *o = getenv("HL_COOP_PUPPET_OFFSET");
    P.offset = o && *o ? (float)atof(o) : 2.f;
    if (!(P.offset > -50.f && P.offset < 50.f)) P.offset = 2.f;
    P.on = 1;
    U->state = ST_IDLE;
    if (!hl_wrap_register(0x802eabd0ULL, NULL, coop_after, NULL)) { hos_log("coop puppet: wrap not registered"); P.on = 0; return; }
    hos_log("coop puppet: test on, actor '%s', pose %s, offset %.1f", P.actor_name, P.shadow ? "shadow" : "none", P.offset);
}
