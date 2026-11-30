// Copyright (C) 2026 Sacrappy

/* (HeyListen) The co-op presence protocol, version 1: the codec and every check, header only and portable (no sockets, no game
   memory: tests/hl_coop_proto_test.c compiles it alone). The wire layout and the rules are docs/native-engine/coop-plan.md.

   A packet is little endian, built field by field (never a struct cast), at most HL_COOP_MAX_PACKET bytes, one datagram:
     0  u32 magic "HLCP"   4  u8 version (1)   5  u8 type   6  u8 sender (0 host, 1..7 guests)   7  u8 flags (bit 0: keyed)
     8  u32 seq
     body by type: HELLO 0 bytes; WELCOME 4 (u8 your id, 3 zero); STATE 68 (u32 scene, f32 pos[3], f32 yaw, u8 age, u8 name length,
     2 zero, char anim[32], f32 frame, f32 rate); BYE 0
     keyed: 8 more bytes, SipHash-2-4 of everything before them under a key made from the shared passphrase.
   The length must be exactly the type's. A keyed packet is refused by a game with no passphrase and an unkeyed one by a game with
   one (so a wrong or missing passphrase is a silent drop, never a partial read). The key authenticates; it does not hide the
   packet (the contents are a position and a pose: nothing worth hiding), and it is no protection against an eavesdropper who
   replays inside the sequence window: the sequence rule refuses anything not newer than the last one seen from a peer.

   What a packet may change: a HlCoopRemote's own fields (hl_coop_apply), nothing else. Every number is range checked before it is
   stored (finite, bounded), the animation name is letters, digits and underscores within its length, ids and ages are small enums: no value from
   the network is a pointer, an index or a length that is not bounded by a constant here. */
#ifndef HL_COOP_PROTO_H
#define HL_COOP_PROTO_H
#include <stdint.h>
#include <string.h>

#define HL_COOP_MAGIC 0x50434C48u   /* "HLCP" read as little endian bytes H L C P */
#define HL_COOP_VERSION 2
#define HL_COOP_HEADER 12
#define HL_COOP_TAG 8
#define HL_COOP_NAME 32
#define HL_COOP_MAX_PEERS 8         /* ids 0 (host) to 7 */
#define HL_COOP_MAX_PACKET 96
#define HL_COOP_COORD_MAX 1.0e6f
#define HL_COOP_FRAME_MAX 1.0e5f
#define HL_COOP_RATE_MAX 100.0f

enum { HL_COOP_HELLO = 1, HL_COOP_WELCOME = 2, HL_COOP_STATE = 3, HL_COOP_BYE = 4, HL_COOP_LOADING = 5 };   /* (LOADING: "alive, my game is loading": sent by a thread while the frame loop is not running) */

enum {
    HL_COOP_OK = 0, HL_COOP_E_SIZE, HL_COOP_E_MAGIC, HL_COOP_E_VERSION, HL_COOP_E_TYPE, HL_COOP_E_SENDER, HL_COOP_E_KEY,
    HL_COOP_E_TAG, HL_COOP_E_FIELD, HL_COOP_E_REPLAY, HL_COOP_E_RATE
};

typedef struct HlCoopMsg {
    uint8_t type, sender;
    uint32_t seq;
    uint32_t tms;                    /* STATE: the sender's clock in ms (his hl_net_now_ms) when the state was made */
    uint8_t your_id;                 /* WELCOME */
    uint32_t scene;                  /* STATE: an opaque id the game side makes of the map */
    float pos[3], yaw;
    uint8_t age;                     /* 0 child, 1 adult */
    char anim[HL_COOP_NAME];         /* the pose's AS command, terminated */
    float frame, rate;
} HlCoopMsg;

typedef struct HlCoopKey { uint64_t k0, k1; int set; } HlCoopKey;

/* what the network may write: one remote player's shown state */
typedef struct HlCoopRemote {
    int valid;
    uint32_t scene;
    float pos[3], yaw;
    uint8_t age;
    char anim[HL_COOP_NAME];
    float frame, rate;
    uint64_t last_ms;                /* the last time anything came from him (a STATE or a LOADING) */
    uint64_t arr_ms;                 /* when the newest STATE arrived (this game's clock) */
    uint64_t load_ms;                /* when his last LOADING arrived */
    uint32_t tms, ptms;              /* the newest state's sender clock and the one before it */
    float ppos[3], pyaw;             /* the state before the newest: for his speed and turning rate */
    int pseen;
    uint32_t count;                  /* states taken so far */
} HlCoopRemote;

/* ---- SipHash-2-4 ---- */
static inline uint64_t hl_coop_rotl(uint64_t x, int b) { return (x << b) | (x >> (64 - b)); }
#define HL_COOP_SIPROUND do { \
    v0 += v1; v1 = hl_coop_rotl(v1, 13); v1 ^= v0; v0 = hl_coop_rotl(v0, 32); \
    v2 += v3; v3 = hl_coop_rotl(v3, 16); v3 ^= v2; \
    v0 += v3; v3 = hl_coop_rotl(v3, 21); v3 ^= v0; \
    v2 += v1; v1 = hl_coop_rotl(v1, 17); v1 ^= v2; v2 = hl_coop_rotl(v2, 32); } while (0)

static inline uint64_t hl_coop_siphash(uint64_t k0, uint64_t k1, const uint8_t *in, size_t n) {
    uint64_t v0 = 0x736f6d6570736575ULL ^ k0, v1 = 0x646f72616e646f6dULL ^ k1;
    uint64_t v2 = 0x6c7967656e657261ULL ^ k0, v3 = 0x7465646279746573ULL ^ k1;
    const uint8_t *end = in + (n - (n % 8));
    for (; in != end; in += 8) {
        uint64_t m = 0;
        for (int i = 7; i >= 0; i--) m = (m << 8) | in[i];
        v3 ^= m; HL_COOP_SIPROUND; HL_COOP_SIPROUND; v0 ^= m;
    }
    uint64_t b = (uint64_t)n << 56;
    for (size_t i = 0; i < (n % 8); i++) b |= (uint64_t)in[i] << (8 * i);
    v3 ^= b; HL_COOP_SIPROUND; HL_COOP_SIPROUND; v0 ^= b;
    v2 ^= 0xff; HL_COOP_SIPROUND; HL_COOP_SIPROUND; HL_COOP_SIPROUND; HL_COOP_SIPROUND;
    return v0 ^ v1 ^ v2 ^ v3;
}

/* the key from a passphrase: SipHash chains, 20000 rounds (a slow-down for guessing, not a strong KDF); an empty passphrase: no key */
static inline HlCoopKey hl_coop_key_from(const char *pass) {
    HlCoopKey k = { 0, 0, 0 };
    size_t n = pass ? strlen(pass) : 0;
    if (!n) return k;
    if (n > 128) n = 128;
    uint64_t a = 0x48454c4953544e45ULL, b = 0x4c4f4f4b434f4f50ULL;
    for (int i = 0; i < 20000; i++) {
        const uint64_t na = hl_coop_siphash(a, b, (const uint8_t *)pass, n);
        const uint64_t nb = hl_coop_siphash(b ^ na, a, (const uint8_t *)pass, n);
        a = na; b = nb;
    }
    k.k0 = a; k.k1 = b; k.set = 1;
    return k;
}

static inline void hl_coop_put32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }
static inline uint32_t hl_coop_get32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static inline void hl_coop_putf(uint8_t *p, float f) { uint32_t u; memcpy(&u, &f, 4); hl_coop_put32(p, u); }
static inline float hl_coop_getf(const uint8_t *p) { uint32_t u = hl_coop_get32(p); float f; memcpy(&f, &u, 4); return f; }

static inline size_t hl_coop_body_size(int type) {
    switch (type) {
    case HL_COOP_HELLO: return 0;
    case HL_COOP_WELCOME: return 4;
    case HL_COOP_STATE: return 68;
    case HL_COOP_BYE: return 0;
    case HL_COOP_LOADING: return 0;
    default: return (size_t)-1;
    }
}

static inline int hl_coop_finite_in(float f, float lim) { return f > -lim && f < lim; }   /* (false for NaN and infinity) */

/* a character an animation name may hold: a letter, a digit or an underscore (every name the game's own player uses is made of
   these; the name is handed to the game's lookup on the receiving PC, so nothing else is let through) */
static inline int hl_coop_name_char(uint8_t ch) {
    return (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '_';
}
/* a whole name a state may carry: shorter than HL_COOP_NAME and made of those characters (the sender checks its own name with this:
   a name that does not pass is sent as "no name", never as a state the encoder refuses) */
static inline int hl_coop_name_ok(const char *s) {
    size_t n = 0;
    for (; s[n]; n++) if (n >= HL_COOP_NAME - 1 || !hl_coop_name_char((uint8_t)s[n])) return 0;
    return 1;
}

/* the packet for a message; its length, 0 when the message is not one a game may send (a bad field, an unknown type) */
static inline size_t hl_coop_encode(const HlCoopMsg *m, const HlCoopKey *key, uint8_t *buf, size_t cap) {
    const size_t body = hl_coop_body_size(m->type);
    if (body == (size_t)-1 || m->sender >= HL_COOP_MAX_PEERS) return 0;
    const size_t total = HL_COOP_HEADER + body + (key && key->set ? HL_COOP_TAG : 0);
    if (cap < total || total > HL_COOP_MAX_PACKET) return 0;
    memset(buf, 0, total);
    hl_coop_put32(buf, HL_COOP_MAGIC);
    buf[4] = HL_COOP_VERSION; buf[5] = m->type; buf[6] = m->sender; buf[7] = key && key->set ? 1 : 0;
    hl_coop_put32(buf + 8, m->seq);
    uint8_t *b = buf + HL_COOP_HEADER;
    if (m->type == HL_COOP_WELCOME) {
        if (m->your_id >= HL_COOP_MAX_PEERS) return 0;
        b[0] = m->your_id;
    } else if (m->type == HL_COOP_STATE) {
        size_t len = 0;
        while (len < HL_COOP_NAME && m->anim[len]) len++;
        if (len >= HL_COOP_NAME || m->age > 1) return 0;
        for (size_t i = 0; i < len; i++) if (!hl_coop_name_char((uint8_t)m->anim[i])) return 0;
        for (int i = 0; i < 3; i++) if (!hl_coop_finite_in(m->pos[i], HL_COOP_COORD_MAX)) return 0;
        if (!hl_coop_finite_in(m->yaw, 100.f) || !hl_coop_finite_in(m->frame, HL_COOP_FRAME_MAX) ||
            !hl_coop_finite_in(m->rate, HL_COOP_RATE_MAX)) return 0;
        hl_coop_put32(b, m->scene);
        for (int i = 0; i < 3; i++) hl_coop_putf(b + 4 + 4 * i, m->pos[i]);
        hl_coop_putf(b + 16, m->yaw);
        b[20] = m->age; b[21] = (uint8_t)len;
        memcpy(b + 24, m->anim, len);
        hl_coop_putf(b + 56, m->frame);
        hl_coop_putf(b + 60, m->rate);
        hl_coop_put32(b + 64, m->tms);
    }
    if (key && key->set) {
        const uint64_t t = hl_coop_siphash(key->k0, key->k1, buf, total - HL_COOP_TAG);
        for (int i = 0; i < 8; i++) buf[total - HL_COOP_TAG + i] = (uint8_t)(t >> (8 * i));
    }
    return total;
}

/* checks one datagram and fills `m`: HL_COOP_OK or the first thing wrong. The sequence and the rate are the peer's (below). */
static inline int hl_coop_decode(const uint8_t *buf, size_t n, const HlCoopKey *key, HlCoopMsg *m) {
    memset(m, 0, sizeof *m);
    if (n < HL_COOP_HEADER || n > HL_COOP_MAX_PACKET) return HL_COOP_E_SIZE;
    if (hl_coop_get32(buf) != HL_COOP_MAGIC) return HL_COOP_E_MAGIC;
    if (buf[4] != HL_COOP_VERSION) return HL_COOP_E_VERSION;
    const size_t body = hl_coop_body_size(buf[5]);
    if (body == (size_t)-1) return HL_COOP_E_TYPE;
    const int keyed = (buf[7] & 1) != 0, want_key = key && key->set;
    if ((buf[7] & ~1) != 0) return HL_COOP_E_FIELD;
    if (keyed != want_key) return HL_COOP_E_KEY;
    if (n != HL_COOP_HEADER + body + (keyed ? HL_COOP_TAG : 0)) return HL_COOP_E_SIZE;
    if (buf[6] >= HL_COOP_MAX_PEERS) return HL_COOP_E_SENDER;
    if (keyed) {
        const uint64_t t = hl_coop_siphash(key->k0, key->k1, buf, n - HL_COOP_TAG);
        uint8_t diff = 0;
        for (int i = 0; i < 8; i++) diff |= (uint8_t)(buf[n - HL_COOP_TAG + i] ^ (uint8_t)(t >> (8 * i)));
        if (diff) return HL_COOP_E_TAG;
    }
    m->type = buf[5]; m->sender = buf[6]; m->seq = hl_coop_get32(buf + 8);
    const uint8_t *b = buf + HL_COOP_HEADER;
    if (m->type == HL_COOP_WELCOME) {
        if (b[0] >= HL_COOP_MAX_PEERS || b[1] || b[2] || b[3]) return HL_COOP_E_FIELD;
        m->your_id = b[0];
    } else if (m->type == HL_COOP_STATE) {
        m->scene = hl_coop_get32(b);
        for (int i = 0; i < 3; i++) {
            m->pos[i] = hl_coop_getf(b + 4 + 4 * i);
            if (!hl_coop_finite_in(m->pos[i], HL_COOP_COORD_MAX)) return HL_COOP_E_FIELD;
        }
        m->yaw = hl_coop_getf(b + 16);
        m->frame = hl_coop_getf(b + 56);
        m->rate = hl_coop_getf(b + 60);
        m->tms = hl_coop_get32(b + 64);
        if (!hl_coop_finite_in(m->yaw, 100.f) || !hl_coop_finite_in(m->frame, HL_COOP_FRAME_MAX) ||
            !hl_coop_finite_in(m->rate, HL_COOP_RATE_MAX)) return HL_COOP_E_FIELD;
        m->age = b[20];
        const unsigned len = b[21];
        if (m->age > 1 || len >= HL_COOP_NAME || b[22] || b[23]) return HL_COOP_E_FIELD;
        for (unsigned i = 0; i < HL_COOP_NAME; i++) {   /* (the name: letters, digits, underscores up to its length, zeros after) */
            const uint8_t ch = b[24 + i];
            if (i < len ? !hl_coop_name_char(ch) : ch != 0) return HL_COOP_E_FIELD;
        }
        memcpy(m->anim, b + 24, len);
        m->anim[len] = 0;
    }
    return HL_COOP_OK;
}

/* ---- one peer's rules: a newer sequence only, and a rate limit (a bucket of 30 packets, 120 a second) ---- */
typedef struct HlCoopPeer { int seen; uint32_t last_seq; uint64_t bucket_ms; uint32_t tokens; } HlCoopPeer;

static inline int hl_coop_peer_accept(HlCoopPeer *p, const HlCoopMsg *m, uint64_t now_ms) {
    if (p->seen && (int32_t)(m->seq - p->last_seq) <= 0) return HL_COOP_E_REPLAY;
    if (!p->seen) { p->tokens = 30; p->bucket_ms = now_ms; }
    const uint64_t dt = now_ms - p->bucket_ms;   /* (a clock that went back counts as no time) */
    if (now_ms >= p->bucket_ms && dt) {
        const uint64_t add = dt * 120 / 1000;
        if (add) { p->tokens = (uint32_t)(p->tokens + add > 30 ? 30 : p->tokens + add); p->bucket_ms += add * 1000 / 120; }
    }
    if (!p->tokens) return HL_COOP_E_RATE;
    p->tokens--;
    p->seen = 1;
    p->last_seq = m->seq;
    return HL_COOP_OK;
}

/* a known peer's STATE or LOADING: a newer sequence only, no rate limit (only the newest matters, and a slow frame reads many at once) */
static inline int hl_coop_peer_accept_known(HlCoopPeer *p, const HlCoopMsg *m) {
    if (p->seen && (int32_t)(m->seq - p->last_seq) <= 0) return HL_COOP_E_REPLAY;
    p->seen = 1;
    p->last_seq = m->seq;
    return HL_COOP_OK;
}

/* the only way a packet changes a remote's state (m is a decoded STATE) */
static inline void hl_coop_apply(HlCoopRemote *r, const HlCoopMsg *m, uint64_t now_ms) {
    if (m->type != HL_COOP_STATE) return;
    if (r->valid) { memcpy(r->ppos, r->pos, sizeof r->ppos); r->pyaw = r->yaw; r->ptms = r->tms; r->pseen = 1; }
    else r->pseen = 0;
    r->tms = m->tms; r->arr_ms = now_ms; r->count++;
    r->valid = 1; r->scene = m->scene; memcpy(r->pos, m->pos, sizeof r->pos); r->yaw = m->yaw; r->age = m->age;
    memcpy(r->anim, m->anim, sizeof r->anim); r->anim[HL_COOP_NAME - 1] = 0; r->frame = m->frame; r->rate = m->rate;
    r->last_ms = now_ms;
}
#endif
