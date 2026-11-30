// Copyright (C) 2026 Sacrappy

/* host/hl_coop_proto.h over plain buffers: the codec, every check, the sequence and rate rules. Exit 0 and "ok" when all hold. */
#include "../host/hl_coop_proto.h"
#include <stdio.h>
#include <stdlib.h>

static int fails;
#define CHECK(c) do { if (!(c)) { fails++; printf("FAIL line %d: %s\n", __LINE__, #c); } } while (0)

static HlCoopMsg state(uint32_t seq) {
    HlCoopMsg m;
    memset(&m, 0, sizeof m);
    m.type = HL_COOP_STATE; m.sender = 1; m.seq = seq; m.scene = 0xdeadbeef;
    m.pos[0] = 1.5f; m.pos[1] = -2.f; m.pos[2] = 300.25f; m.yaw = 1.25f; m.age = 1;
    strcpy(m.anim, "Walk"); m.frame = 12.5f; m.rate = 1.f;
    return m;
}

int main(void) {
    /* SipHash-2-4's published vector: key 00..0f, message 00..0e */
    uint8_t msg[15];
    for (int i = 0; i < 15; i++) msg[i] = (uint8_t)i;
    CHECK(hl_coop_siphash(0x0706050403020100ULL, 0x0f0e0d0c0b0a0908ULL, msg, 15) == 0xa129ca6149be45e5ULL);

    uint8_t buf[256];
    HlCoopMsg in = state(10), out;
    HlCoopKey none = { 0, 0, 0 };
    size_t n = hl_coop_encode(&in, &none, buf, sizeof buf);
    CHECK(n == HL_COOP_HEADER + 68);
    CHECK(hl_coop_decode(buf, n, &none, &out) == HL_COOP_OK);
    CHECK(out.type == HL_COOP_STATE && out.sender == 1 && out.seq == 10 && out.scene == 0xdeadbeef && out.age == 1);
    CHECK(out.pos[0] == 1.5f && out.pos[1] == -2.f && out.pos[2] == 300.25f && out.yaw == 1.25f && !strcmp(out.anim, "Walk"));
    CHECK(out.frame == 12.5f && out.rate == 1.f);

    /* the other types */
    HlCoopMsg h = { .type = HL_COOP_HELLO, .sender = 0, .seq = 1 };
    n = hl_coop_encode(&h, &none, buf, sizeof buf);
    CHECK(n == HL_COOP_HEADER && hl_coop_decode(buf, n, &none, &out) == HL_COOP_OK && out.type == HL_COOP_HELLO);
    HlCoopMsg w = { .type = HL_COOP_WELCOME, .sender = 0, .seq = 2, .your_id = 3 };
    n = hl_coop_encode(&w, &none, buf, sizeof buf);
    CHECK(hl_coop_decode(buf, n, &none, &out) == HL_COOP_OK && out.your_id == 3);
    HlCoopMsg bye = { .type = HL_COOP_BYE, .sender = 2, .seq = 3 };
    n = hl_coop_encode(&bye, &none, buf, sizeof buf);
    CHECK(hl_coop_decode(buf, n, &none, &out) == HL_COOP_OK && out.type == HL_COOP_BYE);

    /* malformed: every prefix and a longer length, a bad magic, version, type, flags */
    n = hl_coop_encode(&in, &none, buf, sizeof buf);
    for (size_t k = 0; k < n; k++) CHECK(hl_coop_decode(buf, k, &none, &out) != HL_COOP_OK);
    CHECK(hl_coop_decode(buf, n + 1, &none, &out) != HL_COOP_OK);
    uint8_t big[4096];
    memset(big, 0, sizeof big);
    memcpy(big, buf, n);
    CHECK(hl_coop_decode(big, sizeof big, &none, &out) == HL_COOP_E_SIZE);   /* (oversized) */
    CHECK(hl_coop_decode(big, HL_COOP_MAX_PACKET + 1, &none, &out) == HL_COOP_E_SIZE);
    uint8_t t[256];
    memcpy(t, buf, n); t[0] ^= 1; CHECK(hl_coop_decode(t, n, &none, &out) == HL_COOP_E_MAGIC);
    memcpy(t, buf, n); t[4] = 3; CHECK(hl_coop_decode(t, n, &none, &out) == HL_COOP_E_VERSION);
    memcpy(t, buf, n); t[5] = 9; CHECK(hl_coop_decode(t, n, &none, &out) == HL_COOP_E_TYPE);
    memcpy(t, buf, n); t[5] = 0; CHECK(hl_coop_decode(t, n, &none, &out) == HL_COOP_E_TYPE);
    memcpy(t, buf, n); t[6] = 8; CHECK(hl_coop_decode(t, n, &none, &out) == HL_COOP_E_SENDER);
    memcpy(t, buf, n); t[7] = 2; CHECK(hl_coop_decode(t, n, &none, &out) == HL_COOP_E_FIELD);
    memcpy(t, buf, n); t[5] = HL_COOP_HELLO; CHECK(hl_coop_decode(t, n, &none, &out) == HL_COOP_E_SIZE);   /* (a long body under a short type) */

    /* out of range fields: each refused, and the encoder refuses them too */
    const uint32_t nan = 0x7fc00000u, inf = 0x7f800000u;
    struct { int at; uint32_t v; } bad[] = { {12 + 4, nan}, {12 + 8, inf}, {12 + 12, 0x4b189680u /* 1e7 */}, {12 + 16, nan},
        {12 + 44, 0x47c35000u /* 1e5 */}, {12 + 48, 0x42c80001u /* just over 100 */} };
    for (unsigned i = 0; i < sizeof bad / sizeof *bad; i++) {
        memcpy(t, buf, n);
        hl_coop_put32(t + bad[i].at, bad[i].v);
        CHECK(hl_coop_decode(t, n, &none, &out) == HL_COOP_E_FIELD);
    }
    memcpy(t, buf, n); t[12 + 20] = 2; CHECK(hl_coop_decode(t, n, &none, &out) == HL_COOP_E_FIELD);          /* age */
    memcpy(t, buf, n); t[12 + 21] = 32; CHECK(hl_coop_decode(t, n, &none, &out) == HL_COOP_E_FIELD);         /* name length */
    memcpy(t, buf, n); t[12 + 21] = 200; CHECK(hl_coop_decode(t, n, &none, &out) == HL_COOP_E_FIELD);
    memcpy(t, buf, n); t[12 + 24] = 0x07; CHECK(hl_coop_decode(t, n, &none, &out) == HL_COOP_E_FIELD);       /* a control char */
    {   /* the name holds letters, digits and underscores only: every other printable character is refused (it reaches the game's lookup) */
        static const char no[] = " %/\\.-'\"{}:;()*?<>|&$#@!~`^+=,[]";
        for (unsigned i = 0; i + 1 < sizeof no; i++) {
            memcpy(t, buf, n); t[12 + 24 + 1] = (uint8_t)no[i];
            CHECK(hl_coop_decode(t, n, &none, &out) == HL_COOP_E_FIELD);
        }
        memcpy(t, buf, n); t[12 + 24 + 1] = 0x7f; CHECK(hl_coop_decode(t, n, &none, &out) == HL_COOP_E_FIELD);
        memcpy(t, buf, n); t[12 + 24 + 1] = 0xe9; CHECK(hl_coop_decode(t, n, &none, &out) == HL_COOP_E_FIELD);
        static const char yes[] = "AZaz09_";
        for (unsigned i = 0; i + 1 < sizeof yes; i++) {
            memcpy(t, buf, n); t[12 + 24 + 1] = (uint8_t)yes[i];
            CHECK(hl_coop_decode(t, n, &none, &out) == HL_COOP_OK);
        }
    }
    memcpy(t, buf, n); t[12 + 24 + 10] = 'x'; CHECK(hl_coop_decode(t, n, &none, &out) == HL_COOP_E_FIELD);   /* data after the name */
    memcpy(t, buf, n); t[12 + 22] = 1; CHECK(hl_coop_decode(t, n, &none, &out) == HL_COOP_E_FIELD);          /* padding */
    HlCoopMsg e = state(1); e.pos[1] = 1e30f; CHECK(!hl_coop_encode(&e, &none, buf, sizeof buf));
    e = state(1); e.rate = 1000.f; CHECK(!hl_coop_encode(&e, &none, buf, sizeof buf));
    e = state(1); memset(e.anim, 'a', 32); CHECK(!hl_coop_encode(&e, &none, buf, sizeof buf));   /* (no terminator) */
    e = state(1); strcpy(e.anim, "Wa lk"); CHECK(!hl_coop_encode(&e, &none, buf, sizeof buf));    /* (a space in the name) */
    e = state(1); strcpy(e.anim, "../Walk"); CHECK(!hl_coop_encode(&e, &none, buf, sizeof buf));
    e = state(1); strcpy(e.anim, "Cut_S1"); CHECK(hl_coop_encode(&e, &none, buf, sizeof buf) != 0);
    CHECK(hl_coop_name_ok("") && hl_coop_name_ok("Wait") && hl_coop_name_ok("Cut_S1") && hl_coop_name_ok("abcdefghijklmnopqrstuvwxyz01234"));
    CHECK(!hl_coop_name_ok("abcdefghijklmnopqrstuvwxyz012345") && !hl_coop_name_ok("Wa lk") && !hl_coop_name_ok("a/b") && !hl_coop_name_ok("%s"));
    e = state(1); e.age = 2; CHECK(!hl_coop_encode(&e, &none, buf, sizeof buf));
    e = state(1); e.sender = 8; CHECK(!hl_coop_encode(&e, &none, buf, sizeof buf));
    CHECK(!hl_coop_encode(&in, &none, buf, 20));   /* (a buffer too small) */

    /* the passphrase: keyed packets, a wrong key, a flipped bit, a missing or an extra key */
    HlCoopKey k1 = hl_coop_key_from("correct horse"), k2 = hl_coop_key_from("correct hors"), kn = hl_coop_key_from("");
    CHECK(k1.set && k2.set && !kn.set && (k1.k0 != k2.k0 || k1.k1 != k2.k1));
    n = hl_coop_encode(&in, &k1, buf, sizeof buf);
    CHECK(n == HL_COOP_HEADER + 68 + HL_COOP_TAG);
    CHECK(hl_coop_decode(buf, n, &k1, &out) == HL_COOP_OK && out.seq == 10);
    CHECK(hl_coop_decode(buf, n, &k2, &out) == HL_COOP_E_TAG);
    CHECK(hl_coop_decode(buf, n, &none, &out) == HL_COOP_E_KEY);
    for (size_t i = 0; i < n; i++) {   /* any single flipped bit (a tag byte too) is refused */
        memcpy(t, buf, n);
        t[i] ^= 0x10;
        CHECK(hl_coop_decode(t, n, &k1, &out) != HL_COOP_OK);
    }
    uint8_t plain[256];
    size_t pn = hl_coop_encode(&in, &none, plain, sizeof plain);
    CHECK(hl_coop_decode(plain, pn, &k1, &out) == HL_COOP_E_KEY);
    CHECK(hl_coop_decode(buf, n - 1, &k1, &out) == HL_COOP_E_SIZE);

    /* the sequence and rate rules */
    HlCoopPeer p;
    memset(&p, 0, sizeof p);
    HlCoopMsg a = state(100), b = state(101), r = state(100);
    CHECK(hl_coop_peer_accept(&p, &a, 0) == HL_COOP_OK);
    CHECK(hl_coop_peer_accept(&p, &r, 5) == HL_COOP_E_REPLAY);       /* replayed */
    CHECK(hl_coop_peer_accept(&p, &b, 10) == HL_COOP_OK);
    r = state(50); CHECK(hl_coop_peer_accept(&p, &r, 15) == HL_COOP_E_REPLAY);   /* older */
    r = state(0x80000066u); CHECK(hl_coop_peer_accept(&p, &r, 20) == HL_COOP_E_REPLAY);   /* (half the range away is "behind") */
    HlCoopPeer w1;
    memset(&w1, 0, sizeof w1);
    a = state(0xfffffffeu); b = state(2);
    CHECK(hl_coop_peer_accept(&w1, &a, 0) == HL_COOP_OK && hl_coop_peer_accept(&w1, &b, 1) == HL_COOP_OK);   /* wraps */
    HlCoopPeer fl;
    memset(&fl, 0, sizeof fl);
    int ok = 0, limited = 0;
    for (uint32_t i = 0; i < 200; i++) {
        HlCoopMsg s = state(1000 + i);
        int rc = hl_coop_peer_accept(&fl, &s, 100);
        if (rc == HL_COOP_OK) ok++; else if (rc == HL_COOP_E_RATE) limited++;
    }
    CHECK(ok == 30 && limited == 170);                                 /* a burst: the bucket's 30 */
    { HlCoopMsg s = state(5000); CHECK(hl_coop_peer_accept(&fl, &s, 100 + 1000) == HL_COOP_OK); }   /* a second later: refilled */
    { HlCoopMsg s = state(5001); CHECK(hl_coop_peer_accept(&fl, &s, 50) == HL_COOP_OK); }           /* (a clock that went back) */

    /* apply: only a STATE writes, only the remote's own fields; the name stays terminated */
    HlCoopRemote rem;
    memset(&rem, 0, sizeof rem);
    HlCoopMsg hh = { .type = HL_COOP_HELLO };
    hl_coop_apply(&rem, &hh, 1);
    CHECK(!rem.valid);
    hl_coop_apply(&rem, &in, 77);
    CHECK(rem.valid && rem.scene == 0xdeadbeef && rem.pos[2] == 300.25f && !strcmp(rem.anim, "Walk") && rem.last_ms == 77);

    /* a fuzz run: random datagrams never decode into an out of range state */
    srand(12345);
    for (int i = 0; i < 200000; i++) {
        size_t len = (size_t)(rand() % 100);
        uint8_t f[128];
        for (size_t j = 0; j < len; j++) f[j] = (uint8_t)rand();
        if (len >= 12 && (i & 1)) { hl_coop_put32(f, HL_COOP_MAGIC); f[4] = 1; f[5] = (uint8_t)(1 + rand() % 4); f[7] &= 1; if (len > 12) f[6] &= 7; }
        if (hl_coop_decode(f, len, &none, &out) == HL_COOP_OK && out.type == HL_COOP_STATE) {
            CHECK(out.age <= 1 && strlen(out.anim) < HL_COOP_NAME && out.sender < HL_COOP_MAX_PEERS);
            CHECK(out.pos[0] > -1e6f && out.pos[0] < 1e6f && out.rate > -100.f && out.rate < 100.f);
        }
    }
    printf(fails ? "FAILED %d\n" : "ok\n", fails);
    return fails ? 1 : 0;
}
