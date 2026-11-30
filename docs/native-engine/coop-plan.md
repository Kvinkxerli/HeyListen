<!-- Copyright (C) 2026 Sacrappy -->
# Co-op ground: what the engine offers a multiplayer module, and what comes next

Status: design plus the ground (branch `feat/coop-ground`, for 0.5.0). No network code, no server code, no puppets here.
Ideas and interfaces come from the public documentation of Squadala! (daurosk and contributors, GPL-3.0); none of its code is
used. If any is ported later, the file and its licence header are checked first and the authors are credited in the README.

## 1. Function wraps (built: `HL_WRAP_HOOK`, `host/hl_wrap.c`)
`HL_WRAP_HOOK(<address>, "<hash>[,<hash>]")` in a `host/hl_*.c` file asks `nx2/hl_gates.py` for a head in that lifted function:
one load and a branch on `hl_wrap_active` (0 until a module registers), then, for a registered address, `hl_wrap_enter`
(before callback), the function's own body (the head calls itself once; a thread-local flag lets that second entry past, so a
recursive game call is wrapped too), `hl_wrap_leave` (after callback). A module calls `hl_wrap_register(addr, before, after, user)`
before the game runs. Callbacks run on the calling game thread and get the Ctx and an `HlWrapCall`: `addr`, `arg[0..7]` = x0-x7
(before may change them), `result` = x0 (after may change it), `user`, two scratch words from before to after. Float results are
in `c->vreg[0]` (not wrapped by value; the Ctx is there). One module per address, 16 wraps at most.
Incremental lift and the two lift forms: a hooked address is kept in the plain-context form by the lift (guest_locals), so the
hash is of that form; the lift key reads only the addresses, so a hash edit does not lift again. A function's hash can differ
between lift forms (native cold helpers or not): list both, as the TALK hook does. When a hash does not match or an anchor is
missing, nothing is put in: the game is untouched and the build log says `hl_gates: ... not hooked`; the proof also logs
"no calls" after a play. A changed function from an exeFS mod is skipped by the existing rule.

## 2. Call bridge (built: `host/hl_guest.h`)
`hl_game_call(c, fn, sp, args, n, &ret)`: lookup by address (main only), Ctx saved and restored, x0-x7 set, a stack the caller
picks below the live one; `fp_guest_call` of the First person option now sits on it. `hl_game_ok / read / write`: ranges in the
heap or main only; a write marks the GPU mirror pages like a lifted store. Named `hl_game_*` because `hl_guest_call(thread, fn, a0, a1)` of host/hl_host.c is the native modules' call from a guest thread (it runs on the thread's own Ctx, no save, no stack). Header-only, tested over a fake guest. Not yet: a
helper that picks the scratch stack itself, calls from non-game threads (a game thread only), vector arguments.

## 3. Game-side hook points of Squadala (read from its public repository at 16ca26e, read only; offsets from main base 0x80020000)
Squadala declares a wrap as a row (id, main offset, the function's first four instruction words) checked against the build id;
every call of the function (direct, tail, indirect table) is routed to a wrapper that calls the module's `hos_coop_wrap(id, phase,
x[0..31], ctx)`: phase 0 before (it may answer 1 = "I did the work, skip the body", then sets x0), phase 1 after (x0 the result).
Ours differs on purpose: the head sits in the function (all entries reach it), and the match is the hash of the lifted text, so
no instruction word is in this repository. A "skip the body" answer is a small later addition (before returns 1, the head returns
at once); not needed for the ground.
| Point | Address | For | Kind there | Our lift / local map |
|---|---|---|---|---|
| flag applier | 0x80bb9980 | the game's queued flag writes (save load too): count them | wrap 1 | entry in our lift; not named |
| time set | 0x80f0e640 | every clock change: send the jump | wrap 2 | entry in our lift; not named |
| event request | 0x80d9a820 | which event started (name at manager+0x1a90) | wrap 3 | entry in our lift; not named (an HeyListen edit may touch its head: check) |
| create request | 0x80392a94 (after the prologue of 0x80392a70) | learn what is created, veto a copy's own shot | after-instruction | head of a function in our lift; not named |
| delete request | 0x800c65d0 | actor and reason, once per accepted request | after-instruction | inside the delete request function; not named |
| life step / stops / revive | 0x804bdcb0, 0x804bdcbc, 0x804bed0c | read and change a frame's damage sum | after-instruction | inside one function; not named |
| shoot code | 0x80c36d24 | whose shot a create is | after-instruction | head of the shoot function; not named |
| AI hold | 0x80389df8 (+4) | freeze an enemy's calc bits for a guest | after-instruction | inside one function; not named |
| frame hooks (2) | 0x80706dd4, 0x807070f4 | co-op once per frame, game calc thread | before a call | inside the module system frame (map names it); the call is to the frame-time function the map names |
| puppet placement | 0x82642e50 (vtable slot 0x218 = 0x804e6580) | place a puppet every frame by the physics-aware setter | host call through the bridge | both are entries in our lift; the map names the ExecuteActorForceSetMtx action entry 0x82642d90 (the call comes from there, 0xc0 on) |
Other kinds Squadala has: the present-time call (ours: the host's present path), two play-test text wraps (not needed).

Licence of what interfaces here come from: `host/hos_coop_api.h`, `hos_coop_world.h`, `hos_coop_bosses.h` and the lichii `coop_*.h` files
carry `SPDX GPL-3.0-or-later`; `host/coop_bridge.c`, `nx2/coop_hooks.py`, `coop_world_wraps.py`, `coop_actor_lift.py` say only
"GPL-3.0" (no "only" or "or-later" written: treat as "only" until its author says). We took ideas and the table of addresses (facts
about the game), no code; if any file is ported, credit daurosk and contributors in the README.

The after-instruction points with our mechanism (no instruction word in the repo): `hl_gates.py` already inserts a call at a line of
the lifted C found by its text, once, with the function's text hash as the guard (SONG: by the return address in the call line;
SOLVER and BGM: the line after a unique store or load; FLOOR and TURN: the branch line and its label). The same works for
Squadala's points, each as one new kind (or one generic call kind with a small table of anchors): the lifted line is our own
generated text, not an instruction word. By point: create request and shoot code (at the function head: the arguments and the caller's
x30 are still intact, so a head call as HL_TALK_HOOK, plus a `goto` to an existing label for the veto as FLOOR does): yes. Frame hooks
(the call line with its return-address constant, as SONG): yes. AI hold (the line after the indirect call, the BGM hook's shape):
yes, if the line after is unique in the text. Life step and life stops (the line after a unique store or load of the Life component, as SOLVER
changes a register through a host function): yes. Delete request (after an atomic bit-set line and its test, once per actor): yes if
that line is unique, to be seen at the first lift. Life revive: yes, with the label of the continue path. All eight are expressible;
each needs its hash recorded after a lift (both lift forms) and a test like the existing kinds'. Not built now.

## 4. Steps to "a second Link in Kokiri from two local instances, no network", sizes
1. (done) wraps and bridge, proof. S.
2. Module shell `host/hl_coop.c`: option `HOS_COOP=1` (off: no code path), per-frame hook (frame site), a state block read from guest memory (Link position, yaw, scene id, animation id): read-only. S-M.
3. Local transport between two instances without a socket: a shared memory file or a named pipe under the game folder, only for the test (deleted after). S.
4. Puppet: choose between (a) create a second player actor from the game's own factory through the bridge and place it each frame (what Squadala's puppets do, needs resources the player's own data holds, pack built on the player's PC, size-table entries are the fragile part), or (b) a cheap marker: a GPU-side draw of Link's model at the other position. L for (a), M for (b). Risk: actor creation is the crash-prone part.
5. Scene change handling, ownership, shared flags and items (flag applier wrap): L. Overlay (names, chat): M. Network: see 5.

## 5. Server and protocol options (the owner decides; nothing here is decided)
- A. Speak Squadala's protocol 18 (its host serves, its relay for rooms): interop with its players; cost: we track every protocol bump (every few days), must follow its wire format and licence; no server code of ours; their host needs their module on the other side.
- B. Our own presence-only protocol: the host's game serves (UDP, an invite code), position/pose/scene only: no shared flags; cost: our own netcode (M-L), a rendezvous problem (NAT; a relay is a server somewhere, even a small one); the "no server code in the repo" rule is met only if the host's game is the server and rendezvous is manual (IP and port).
- C. No server of ours: LAN or direct IP only, and Squadala remains the online answer; cost: least; the feature is small and local.
Takedown risk: the same author's other mod was removed once; the project may disappear.

## 6. Work in progress (MP2, 29 Nov): what exists, what was learnt (paused by the owner; nothing here was run in a game)
Files: `host/hl_coop.c` (HL_COOP_PUPPET_TEST=1: wrap after the delegate runner f_802eabd0, creates one actor through the call bridge, places it
beside the player every frame, deletes it at a zone change; HL_COOP_PUPPET_ACTOR, _POSE=shadow, _OFFSET; the lift hash in its
HL_WRAP_HOOK is a PLACEHOLDER: the first lift tells the real one(s)); `host/hl_coop_proto.h` + `tests/hl_coop_proto_test.c` +
`tests/test_coop_proto.py` (presence protocol v1: codec, checks, SipHash tag from a passphrase, sequence window, rate limit; tests pass);
`nx2/puppet_pack.py` (builds the puppet pack as a mod folder from a game romfs folder, read only; round trips of its SARC, BYML and size
table codecs proven on the real files; the pack itself never loaded in the game yet).
Protocol v1 (docs of the header): 12-byte header (magic HLCP, version, type, sender, flags, seq), HELLO / WELCOME / STATE (64 bytes) / BYE,
optional 8-byte tag; a game rejects keyed packets when it has no passphrase and the reverse; per-peer newer-sequence rule and a bucket of 30
packets refilled at 120 a second. Not yet written: the socket layer (host and guest roles, relay by the host, 5 s timeouts), the menu row.
Create call (from the public notes, not yet checked in our build): request-create function takes (manager pointer, name struct {char*, len},
create argument block, handle slot, 1, 0, 0, 0 + three zero stack words); the handle slot receives a 0x30-byte request (state in the low
16 bits, the actor at +8); state 3 is taken with the "take" call, 4 is live. The actor must not be created while a scene loads. The block
(argument, name, handle slot) must live in the game's own heap: a malloc through the bridge.
Pack: the player's actor pack holds the ActorParam of the child and its base; the puppet's is the merge keeping only animation, model,
equipment, LOD, shadow and bind parts plus five shared defaults; two of the defaults live in the resident pack, one (PreActorSetting) is
optional in the player's own param. The mod needs: the pack, the two actor tables with a row each, and raised size-table entries.

## 7. Session and results (MP3, 29 Nov): what runs now
Proven in game (this PC, kokiri-forest save, 0 FATAL): `HL_COOP_PUPPET_TEST=1` makes one actor and places it 2 m beside the player every frame
(the cow, placement proof); with the puppet pack (`nx2/puppet_pack.py`, made from the player's own romfs, loaded as a mod: `<HOS_MODS>/<name>/romfs`)
`HL_COOP_PUPPET_ACTOR=CoopPuppet_Child` is a second Link, and `HL_COOP_PUPPET_POSE=shadow` copies the player's own AS command 30 frames late.
It is deleted at a zone change and made again on the new map (5-minute run, two warps). The hook hash is `5988c8d3c7b38418` for main d3ac80367.
Learnt: (1) the calc thread's stack is a low guest address `hl_game_ok` does not list; `gcall` checks the range only. (2) With `EquipmentUserRef` in
the pack the create reads a null pointer at +0x20 in f_804d8240 (the PHYSICS component's body-slot table [[actor+0x270]+0x50] was not allocated:
the puppet has no physics parameters of its own): the pack leaves `EquipmentUserRef` out, so the figure has no sword or shield yet.
Session (no server of ours): `host/hl_coop_net.c`. `HL_COOP_HOST=<port>` makes this game the host (UDP, 1024..65535); `HL_COOP_JOIN=<ip>:<port>`
joins one (IPv4); `HL_COOP_PASS=<passphrase>` is the shared secret (becomes the SipHash key, never logged); the same passphrase on both or the
packets are dropped. Host: a HELLO from a new address takes id 1..7 and is answered with WELCOME; a STATE counts only from the address that
holds that id and is relayed unchanged to the other guests; 5 s of silence drops a guest. Guest: HELLO every second until WELCOME, then STATE
(30 a second at most: every second frame); only the host's address is heard; 5 s of silence from the host and it says HELLO again. At most 64
datagrams are read a frame. Every datagram goes through `hl_coop_decode` and the sender's replay and rate rules before it touches a `HlCoopRemote`.
Tests: `tests/test_coop_proto.py` (codec), `tests/test_coop_net.py` (host and guest over loopback, hostile datagrams, wrong passphrase).
Limits of this first version: one remote puppet is shown (the first valid remote), the scene id is a constant (a remote on another map is shown at
its coordinates), the age is always child, no equipment, no menu row yet (switches only).

## 8. MP4 (30 Nov): scene, several remotes, adult, loading, the menu rows, a two-PC test
- Scene: the presence packet carries a 32-bit FNV-1a of the map name (the engine's "map:" line, hos_crash_times) and the age; a puppet is shown only for a
  remote on the same map (a scene of 0 on either side counts as unknown and shows). A zone change deletes the puppets (the player's actor changes) and they
  come back when both are on the same map.
- Up to 3 remotes, a puppet slot each; age: `CoopPuppet_Child` / `CoopPuppet_Adult` (both in the pack); the pack keeps PhysicsRef and EquipmentUserRef.
- Loading: the session's timeout is 20 s and a pause of 2 s or more between two frames of this game (its own loading) restarts its timers.
- The Insert menu's rows write multiplayer= and multiplayer_port= in hookshot_options.ini; host/hl_coop.c reads them with multiplayer_address= and
  multiplayer_passphrase= at the start (HL_COOP_* win).
- Not mirrored yet: the facing (writing the rotation does not turn the figure: the mapper says the facing is the angular velocity pushed to the body),
  the animation's time, the sword's draw state, the guard. The test puppet's body does not block the player (HL_COOP_PUPPET_FIX=1, offset 0.4: displaced <= 0.07 m).

## 9. A two-PC test on the owner's network (nothing here changes a Windows setting for you)
Both PCs: the same build; on each, make the figure once from that PC's own game folder (the files stay on that PC) and keep the folder:
`python -I engine\nx2\puppet_pack.py --romfs <that PC's romfs> --out C:\mp\mods\puppet`, then start the game with `HOS_MODS=C:\mp\mods`.
Both load the same save in Kokiri Forest. Use the same words as the passphrase on both, or none on both.

A. The 3050 is the guest, the other PC is the host (nothing to change on the 3050):
- other PC (host; its address, for example 192.168.31.50, from `ipconfig`): `set HL_COOP_HOST=47500`, `set HL_COOP_PASS=words`, `set HOS_MODS=C:\mp\mods`, start HeyListen.exe. Windows may ask whether HeyListen may use private networks: that is that PC's owner's choice.
  Log: `coop net: HOST listening on UDP port 47500, with a passphrase`, then `coop net: peer 1 joined`.
- 3050 (guest): `set HL_COOP_JOIN=192.168.31.50:47500`, `set HL_COOP_PASS=words`, `set HOS_MODS=C:\mp\mods`, start HeyListen.exe. Log: `coop net: welcomed as player 1`.
  (the guest's own packets go out and the host's answers come back on the same port: a guest needs no inbound rule.)
B. The 3050 is the host: this needs one change that only the owner can make. Windows has inbound Block rules named `heylisten` (UDP and TCP, Private and Public
  profiles) for `C:\OOT\slots\pc3050s-c\HeyListen.exe`; a Block rule wins over any Allow. Until he removes them himself (Windows Defender Firewall with Advanced
  Security, Inbound Rules, `heylisten`, or from an administrator prompt `netsh advfirewall firewall delete rule name=heylisten program=C:\OOT\slots\pc3050s-c\HeyListen.exe`),
  other PCs cannot reach that exe; another slot's exe has no such rule, but Windows will ask for it the first time it listens. The 3050's addresses: 192.168.31.219 and 10.142.214.71.
  3050 (host): `set HL_COOP_HOST=47500` (and the pass, mods), other PC: `set HL_COOP_JOIN=192.168.31.219:47500`.
What each should see: both logs say joined / welcomed; within a few seconds each game shows the other player's Link two to three metres from where he stands
(it is made when both are in play on the same map), walking when he walks and with his animation (Wait, Move...); a player who leaves the map makes the other's figure vanish and it
returns when both are on the same map again; closing one game removes its figure in the other within 20 seconds, and starting it again brings it back.
The figure is seen from behind whatever way it faces (the facing is not mirrored yet).
