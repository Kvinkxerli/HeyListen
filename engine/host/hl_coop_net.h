// Copyright (C) 2026 Sacrappy
// Additional terms under GNU GPL v3 section 7(b): see ADDITIONAL-TERMS.md

/* (HeyListen) The co-op session over UDP, no server of ours: one player's game is the HOST (it listens on a port the player chose),
   the others JOIN by its address. Our own presence protocol (host/hl_coop_proto.h) and nothing else: a position, a facing, a pose.
   The caller (host/hl_coop.c, the game's calc thread) calls hl_net_pump once a frame; there is no thread and no blocking call.
   Off unless hl_net_open is given a port (host) or an address (join). */
#ifndef HL_COOP_NET_H
#define HL_COOP_NET_H
#include <stdint.h>
#include "hl_coop_proto.h"

/* host_port: "<port>" or NULL; join: "<ip>:<port>" or NULL; pass: the shared passphrase or NULL. 1 = open, 0 = not (the log says why) */
int hl_net_open(const char *host_port, const char *join, const char *pass);
int hl_net_active(void);
int hl_net_is_host(void);
/* one frame: sends this player's `local` (NULL: nothing to send) every 2nd call, reads what arrived, drives the session
   (HELLO until WELCOME, timeouts, relay on the host). remotes[id] is filled from what peer `id` sent. Returns the number of live remotes. */
int hl_net_pump(uint64_t now_ms, const HlCoopMsg *local, HlCoopRemote remotes[HL_COOP_MAX_PEERS]);
void hl_net_close(void);
uint64_t hl_net_now_ms(void);
/* 1 when this process is a helper of the game (the same executable started with --crash-watch, --crash-show or --prepare-shaders), not the game itself:
   a helper must not open a session (its constructors run too). `info` gets the process id and the first words of its command line for the log. */
int hl_net_is_helper_process(char *info, size_t cap);
/* what the datagrams did since the start: refused by a check, dropped by the replay or rate rule, LOADING heard */
void hl_net_counters(unsigned *bad, unsigned *dropped, unsigned *loading_rx);
#endif
