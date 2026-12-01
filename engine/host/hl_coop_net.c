// Copyright (C) 2026 Sacrappy
// Additional terms under GNU GPL v3 section 7(b): see ADDITIONAL-TERMS.md

/* (HeyListen) The co-op session over UDP: see hl_coop_net.h. The rules, all in this file:
   - host: a HELLO from an address it does not know takes the next free id (1..7) and is answered with a WELCOME; a known address is
     answered again (the WELCOME may have been lost). A STATE is accepted only from a known address whose assigned id is the packet's
     sender id (a guest cannot speak as another), then relayed unchanged to the other guests. 20 s of silence drops a guest.
   - guest: HELLO every second until the WELCOME; then STATE to the host; packets only from the host's address; 20 s of silence from
     the host and it starts again with HELLO. BYE on exit.
   - every datagram goes through hl_coop_decode (length, ranges, key) and the sender's own replay and rate rules before it touches
     a HlCoopRemote; the passphrase only ever becomes the key (never logged). */
#include "hl_coop_net.h"
void hos_log(const char *fmt, ...);
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
typedef SOCKET sock_t;
#define SOCK_BAD INVALID_SOCKET
#define sock_close closesocket
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <pthread.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#include <errno.h>
typedef int sock_t;
#define SOCK_BAD (-1)
#define sock_close close
#endif

#define TIMEOUT_MS 6000    /* (a game that is loading keeps answering from its own thread: this long without a word and a peer is gone) */
#define GAP_MS 2000        /* a pause of this long between two pumps is a load of this game: its own timers start again */

typedef struct { int used; struct sockaddr_in addr; uint64_t last_ms; } Guest;

static struct {
    int active, host;
    sock_t s;
    HlCoopKey key;
    uint8_t my_id;               /* host 0; a guest's after the WELCOME */
    int welcomed;
    struct sockaddr_in hostaddr;
    uint32_t seq;
    uint64_t last_hello, last_heard, tick;
    volatile uint64_t last_pump, last_send;
    volatile int stop;
    Guest g[HL_COOP_MAX_PEERS];
    HlCoopPeer rules[HL_COOP_MAX_PEERS];
    uint64_t last_seen[HL_COOP_MAX_PEERS];
    unsigned bad, dropped, loading_rx, hello_n;
    uint64_t hello_win;
} N;

uint64_t hl_net_now_ms(void) {
#ifdef _WIN32
    static LARGE_INTEGER freq;   /* (QueryPerformanceCounter, in ms: GetTickCount64 steps 15.6 ms, which made a state's clock and so his speed jump) */
    LARGE_INTEGER t;
    if (!freq.QuadPart) QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&t);
    return (uint64_t)((t.QuadPart * 1000) / freq.QuadPart);
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
#endif
}

static int same_addr(const struct sockaddr_in *a, const struct sockaddr_in *b) {
    return a->sin_addr.s_addr == b->sin_addr.s_addr && a->sin_port == b->sin_port;
}

static void send_to(const struct sockaddr_in *to, const uint8_t *buf, size_t n) {
    sendto(N.s, (const char *)buf, (int)n, 0, (const struct sockaddr *)to, sizeof *to);
}

static void send_msg(const struct sockaddr_in *to, HlCoopMsg *m) {
    uint8_t buf[HL_COOP_MAX_PACKET];
    m->seq = __atomic_add_fetch(&N.seq, 1, __ATOMIC_RELAXED);
    const size_t n = hl_coop_encode(m, &N.key, buf, sizeof buf);
    if (n) send_to(to, buf, n);
}

/* The keep-alive: while this game's frame loop is not running (a load) a thread of its own tells the peers "loading" once a second, so a load of any length
   is not mistaken for a peer that left (a peer that really went is gone after TIMEOUT_MS, or at once on its BYE). It only sends: the receiving is the frame loop's. */
#ifdef _WIN32
static DWORD WINAPI keepalive_main(LPVOID arg) {
    (void)arg;
#else
static void *keepalive_main(void *arg) {
    (void)arg;
#endif
    while (!N.stop) {
#ifdef _WIN32
        Sleep(250);
#else
        usleep(250 * 1000);
#endif
        const uint64_t now = hl_net_now_ms();
        if (N.stop || !N.active || now - N.last_pump < 500) continue;
        HlCoopMsg m;
        memset(&m, 0, sizeof m);
        if (N.host) {
            m.type = HL_COOP_LOADING; m.sender = 0;
            for (int i = 1; i < HL_COOP_MAX_PEERS; i++) if (N.g[i].used) { const struct sockaddr_in a = N.g[i].addr; send_msg(&a, &m); }
        } else if (N.welcomed) {
            m.type = HL_COOP_LOADING; m.sender = N.my_id;
            send_msg(&N.hostaddr, &m);
        } else {
            m.type = HL_COOP_HELLO;
            send_msg(&N.hostaddr, &m);
        }
    }
    return 0;
}

int hl_net_open(const char *host_port, const char *join, const char *pass) {
    memset(&N, 0, sizeof N);
    N.s = SOCK_BAD;
    if (!host_port && !join) return 0;
    if (host_port && join) { hos_log("coop net: HL_COOP_HOST and HL_COOP_JOIN together: neither"); return 0; }
    N.key = hl_coop_key_from(pass && *pass ? pass : NULL);
#ifdef _WIN32
    WSADATA wd;
    if (WSAStartup(MAKEWORD(2, 2), &wd)) { hos_log("coop net: no sockets"); return 0; }
#endif
    N.s = socket(AF_INET, SOCK_DGRAM, 0);
    if (N.s == SOCK_BAD) { hos_log("coop net: no socket"); return 0; }
#ifdef _WIN32
    u_long nb = 1;
    ioctlsocket(N.s, FIONBIO, &nb);
    {   /* (a datagram sent to a port nobody listens on yet would make a LATER recvfrom fail with WSAECONNRESET: switched off, and skipped below if it comes anyway) */
        BOOL off = FALSE;
        DWORD got = 0;
        WSAIoctl(N.s, _WSAIOW(IOC_VENDOR, 12), &off, sizeof off, NULL, 0, &got, NULL, NULL);
    }
#else
    fcntl(N.s, F_SETFL, fcntl(N.s, F_GETFL, 0) | O_NONBLOCK);
#endif
    struct sockaddr_in me;
    memset(&me, 0, sizeof me);
    me.sin_family = AF_INET;
#ifdef HL_COOP_NET_LOOPBACK_ONLY
    /* (the unit test: both ends are on this PC; a socket open to the network makes Windows' firewall ask the user about every
       freshly built test program) */
    me.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
#else
    me.sin_addr.s_addr = htonl(INADDR_ANY);
#endif
    if (host_port) {
        const long p = strtol(host_port, NULL, 10);
        if (p < 1024 || p > 65535) { hos_log("coop net: the host port must be 1024..65535"); sock_close(N.s); return 0; }
        me.sin_port = htons((unsigned short)p);
        if (bind(N.s, (struct sockaddr *)&me, sizeof me)) { hos_log("coop net: cannot listen on port %ld", p); sock_close(N.s); return 0; }
        N.host = 1;
        N.my_id = 0;
        hos_log("coop net: HOST listening on UDP port %ld, %s", p, N.key.set ? "with a passphrase" : "no passphrase");
    } else {
        char ip[64];
        const char *colon = strrchr(join, ':');
        if (!colon || colon == join || (size_t)(colon - join) >= sizeof ip) { hos_log("coop net: HL_COOP_JOIN is <ip>:<port>"); sock_close(N.s); return 0; }
        memcpy(ip, join, (size_t)(colon - join));
        ip[colon - join] = 0;
        const long p = strtol(colon + 1, NULL, 10);
        memset(&N.hostaddr, 0, sizeof N.hostaddr);
        N.hostaddr.sin_family = AF_INET;
        N.hostaddr.sin_port = htons((unsigned short)p);
        if (p < 1 || p > 65535 || inet_pton(AF_INET, ip, &N.hostaddr.sin_addr) != 1) { hos_log("coop net: HL_COOP_JOIN needs an IPv4 address and a port"); sock_close(N.s); return 0; }
        me.sin_port = 0;
        if (bind(N.s, (struct sockaddr *)&me, sizeof me)) { hos_log("coop net: cannot bind"); sock_close(N.s); return 0; }
        hos_log("coop net: JOIN %s:%ld, %s", ip, p, N.key.set ? "with a passphrase" : "no passphrase");
    }
    N.active = 1;
    N.last_pump = hl_net_now_ms();
#ifdef _WIN32
    CreateThread(NULL, 0, keepalive_main, NULL, 0, NULL);
#else
    { pthread_t th; if (!pthread_create(&th, NULL, keepalive_main, NULL)) pthread_detach(th); }
#endif
    return 1;
}

int hl_net_is_helper_process(char *info, size_t cap) {
    char cmd[512];
    cmd[0] = 0;
#ifdef _WIN32
    snprintf(cmd, sizeof cmd, "%s", GetCommandLineA());
    snprintf(info, cap, "pid %lu, command line: %.120s", (unsigned long)GetCurrentProcessId(), cmd);
#else
    FILE *f = fopen("/proc/self/cmdline", "rb");
    if (f) { size_t n = fread(cmd, 1, sizeof cmd - 1, f); fclose(f); for (size_t i = 0; i < n; i++) if (!cmd[i]) cmd[i] = ' '; cmd[n] = 0; }
    snprintf(info, cap, "pid %ld, command line: %.120s", (long)getpid(), cmd);
#endif
    return strstr(cmd, "--crash-watch") || strstr(cmd, "--crash-show") || strstr(cmd, "--prepare-shaders");
}
int hl_net_active(void) { return N.active; }
void hl_net_counters(unsigned *bad, unsigned *dropped, unsigned *loading_rx) { *bad = N.bad; *dropped = N.dropped; *loading_rx = N.loading_rx; }
int hl_net_is_host(void) { return N.active && N.host; }

static int guest_of(const struct sockaddr_in *a) {
    for (int i = 1; i < HL_COOP_MAX_PEERS; i++) if (N.g[i].used && same_addr(&N.g[i].addr, a)) return i;
    return -1;
}

static void drop_guest(int id, HlCoopRemote remotes[HL_COOP_MAX_PEERS], const char *why) {
    N.g[id].used = 0;
    memset(&N.rules[id], 0, sizeof N.rules[id]);
    memset(&remotes[id], 0, sizeof remotes[id]);
    hos_log("coop net: peer %d gone (%s)", id, why);
}

static void handle(const uint8_t *buf, size_t n, const struct sockaddr_in *from, uint64_t now, HlCoopRemote remotes[HL_COOP_MAX_PEERS]) {
    HlCoopMsg m;
    if (hl_coop_decode(buf, n, &N.key, &m) != HL_COOP_OK) { N.bad++; return; }
    if (N.host) {
        int id = guest_of(from);
        if (m.type == HL_COOP_HELLO) {
            if (now - N.hello_win >= 1000) { N.hello_win = now; N.hello_n = 0; }
            if (++N.hello_n > 20) { N.dropped++; return; }   /* (the limiter stays for HELLO: 20 a second) */
            if (id < 0) {
                for (int i = 1; i < HL_COOP_MAX_PEERS && id < 0; i++) if (!N.g[i].used) id = i;
                if (id < 0) return;
                N.g[id].used = 1; N.g[id].addr = *from;
                memset(&N.rules[id], 0, sizeof N.rules[id]);
                hos_log("coop net: peer %d joined", id);
            }
            N.g[id].last_ms = now;
            HlCoopMsg w;
            memset(&w, 0, sizeof w);
            w.type = HL_COOP_WELCOME; w.sender = 0; w.your_id = (uint8_t)id;
            send_msg(from, &w);
            return;
        }
        if (id < 0 || m.sender != id) { N.bad++; return; }   /* (no impersonation, no stranger) */
        N.g[id].last_ms = now;
        if (m.type == HL_COOP_BYE) { drop_guest(id, remotes, "bye"); return; }
        if (m.type == HL_COOP_LOADING) {
            if (hl_coop_peer_accept_known(&N.rules[id], &m) != HL_COOP_OK) { N.dropped++; return; }
            remotes[id].load_ms = now; remotes[id].last_ms = now; N.loading_rx++;
            for (int i = 1; i < HL_COOP_MAX_PEERS; i++) if (i != id && N.g[i].used) send_to(&N.g[i].addr, buf, n);
            return;
        }
        if (m.type != HL_COOP_STATE) return;
        if (hl_coop_peer_accept_known(&N.rules[id], &m) != HL_COOP_OK) { N.dropped++; return; }
        hl_coop_apply(&remotes[id], &m, now);
        for (int i = 1; i < HL_COOP_MAX_PEERS; i++) if (i != id && N.g[i].used) send_to(&N.g[i].addr, buf, n);   /* relay */
    } else {
        if (!same_addr(from, &N.hostaddr)) { N.bad++; return; }
        N.last_heard = now;
        if (m.type == HL_COOP_WELCOME) {
            if (m.your_id == 0 || m.sender != 0) return;
            if (!N.welcomed || N.my_id != m.your_id) hos_log("coop net: welcomed as player %u", m.your_id);
            N.welcomed = 1; N.my_id = m.your_id;
            return;
        }
        if (!N.welcomed || (m.type != HL_COOP_STATE && m.type != HL_COOP_LOADING) || m.sender == N.my_id) return;
        if (hl_coop_peer_accept_known(&N.rules[m.sender], &m) != HL_COOP_OK) { N.dropped++; return; }
        if (m.type == HL_COOP_LOADING) { remotes[m.sender].load_ms = now; remotes[m.sender].last_ms = now; N.loading_rx++; return; }
        hl_coop_apply(&remotes[m.sender], &m, now);
    }
}

int hl_net_pump(uint64_t now, const HlCoopMsg *local, HlCoopRemote remotes[HL_COOP_MAX_PEERS]) {
    if (!N.active) return 0;
    N.tick++;
    if (N.last_pump && now - N.last_pump > GAP_MS) {   /* (this game was busy: the silence was ours, not the peers') */
        for (int i = 1; i < HL_COOP_MAX_PEERS; i++) if (N.g[i].used) N.g[i].last_ms = now;
        N.last_heard = now;
        for (int i = 0; i < HL_COOP_MAX_PEERS; i++) if (remotes[i].valid) remotes[i].last_ms = now;
    }
    N.last_pump = now;
    uint8_t buf[HL_COOP_MAX_PACKET + 8];
    for (int k = 0; k < 512; k++) {   /* (at most 512 datagrams a frame: a flood costs bounded time; 60 states a second queue about 180 in a 3 s stall of one peer) */
        struct sockaddr_in from;
#ifdef _WIN32
        int fl = (int)sizeof from;
#else
        socklen_t fl = sizeof from;
#endif
        const int r = recvfrom(N.s, (char *)buf, sizeof buf, 0, (struct sockaddr *)&from, &fl);
        if (r < 0) {
#ifdef _WIN32
            if (WSAGetLastError() == WSAECONNRESET) continue;
#else
            if (errno == ECONNREFUSED || errno == EINTR) continue;
#endif
        }
        if (r <= 0) break;
        handle(buf, (size_t)r, &from, now, remotes);
    }
    if (N.host) {
        for (int i = 1; i < HL_COOP_MAX_PEERS; i++) if (N.g[i].used && now - N.g[i].last_ms > TIMEOUT_MS) drop_guest(i, remotes, "silent");
        if (local && now - N.last_send >= 15) {
            N.last_send = now;
            HlCoopMsg m = *local;
            m.type = HL_COOP_STATE; m.sender = 0;
            for (int i = 1; i < HL_COOP_MAX_PEERS; i++) if (N.g[i].used) send_msg(&N.g[i].addr, &m);
        } else if (!local && now - N.last_send >= 250) {   /* (no player of this game yet: its loading screens run frames but there is no state to send: tell the peers "loading") */
            N.last_send = now;
            HlCoopMsg m;
            memset(&m, 0, sizeof m);
            m.type = HL_COOP_LOADING; m.sender = 0;
            for (int i = 1; i < HL_COOP_MAX_PEERS; i++) if (N.g[i].used) send_msg(&N.g[i].addr, &m);
        }
    } else {
        if (N.welcomed && now - N.last_heard > TIMEOUT_MS) {
            hos_log("coop net: the host is silent: HELLO again");
            N.welcomed = 0;
            memset(remotes, 0, sizeof(HlCoopRemote) * HL_COOP_MAX_PEERS);
            memset(N.rules, 0, sizeof N.rules);
        }
        if (!N.welcomed) {
            if (now - N.last_hello >= 1000 || !N.last_hello) {
                HlCoopMsg h;
                memset(&h, 0, sizeof h);
                h.type = HL_COOP_HELLO;
                send_msg(&N.hostaddr, &h);
                N.last_hello = now ? now : 1;
            }
        } else if (local && now - N.last_send >= 15) {
            N.last_send = now;
            HlCoopMsg m = *local;
            m.type = HL_COOP_STATE; m.sender = N.my_id;
            send_msg(&N.hostaddr, &m);
        } else if (!local && now - N.last_send >= 250) {
            N.last_send = now;
            HlCoopMsg m;
            memset(&m, 0, sizeof m);
            m.type = HL_COOP_LOADING; m.sender = N.my_id;
            send_msg(&N.hostaddr, &m);
        }
    }
    int live = 0;
    for (int i = 0; i < HL_COOP_MAX_PEERS; i++) {
        if (remotes[i].valid && now - remotes[i].last_ms > TIMEOUT_MS) memset(&remotes[i], 0, sizeof remotes[i]);
        live += remotes[i].valid;
    }
    return live;
}

void hl_net_close(void) {
    if (!N.active) return;
    HlCoopMsg b;
    memset(&b, 0, sizeof b);
    b.type = HL_COOP_BYE;
    if (N.host) { b.sender = 0; for (int i = 1; i < HL_COOP_MAX_PEERS; i++) if (N.g[i].used) send_msg(&N.g[i].addr, &b); }
    else if (N.welcomed) { b.sender = N.my_id; send_msg(&N.hostaddr, &b); }
    N.stop = 1;
    N.active = 0;
    sock_close(N.s);
}
