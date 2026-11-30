// Copyright (C) 2026 Sacrappy
// Additional terms under GNU GPL v3 section 7(b): see ADDITIONAL-TERMS.md
/* One side of the co-op session test (tests/test_coop_net.py runs a host and a guest of this): host/hl_coop_net.c over loopback.
   hl_coop_net_test host <port> [pass] | guest <port> [pass]: 3 seconds of pumping, a STATE a frame at a place of its own; prints
   "saw <x> <y> <z> <anim> <n>" with what it received from the other player. */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#define SLEEP_MS(x) Sleep(x)
#else
#include <unistd.h>
#define SLEEP_MS(x) usleep((x) * 1000)
#endif
#include "../host/hl_coop_net.c"

void hos_log(const char *fmt, ...) { (void)fmt; }

int main(int argc, char **argv) {
    if (argc < 3) return 2;
    const int host = !strcmp(argv[1], "host");
    char join[64];
    snprintf(join, sizeof join, "127.0.0.1:%s", argv[2]);
    const char *pass = argc > 3 ? argv[3] : NULL;
    if (!hl_net_open(host ? argv[2] : NULL, host ? NULL : join, pass)) { puts("open failed"); return 1; }
    HlCoopRemote rem[HL_COOP_MAX_PEERS];
    memset(rem, 0, sizeof rem);
    HlCoopMsg m;
    memset(&m, 0, sizeof m);
    m.type = HL_COOP_STATE;
    m.pos[0] = host ? 10.f : 20.f; m.pos[1] = 5.f; m.pos[2] = -7.f;
    snprintf(m.anim, sizeof m.anim, "%s", host ? "Wait" : "Move");
    int seen = 0;
    HlCoopRemote last;
    memset(&last, 0, sizeof last);
    for (int i = 0; i < 180; i++) {
        hl_net_pump(hl_net_now_ms(), &m, rem);
        for (int k = 0; k < HL_COOP_MAX_PEERS; k++) if (rem[k].valid) { seen++; last = rem[k]; }
        SLEEP_MS(16);
    }
    printf("saw %.1f %.1f %.1f %s %d\n", last.pos[0], last.pos[1], last.pos[2], last.anim, seen);
    hl_net_close();
    return 0;
}
