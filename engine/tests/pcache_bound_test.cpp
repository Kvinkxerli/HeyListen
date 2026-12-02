// Copyright (C) 2026 Sacrappy
// Additional terms under GNU GPL v3 section 7(b): see ADDITIONAL-TERMS.md

// gpu/vk/pcache_bound.h: the size the pipeline cache's file may reach, and the room a save in play wants
#include "../gpu/vk/pcache_bound.h"

#include <cstdio>

static int failures = 0;
#define CHECK(c) do { if (!(c)) { std::fprintf(stderr, "failed line %d: %s\n", __LINE__, #c); failures++; } } while (0)

int main() {
    using namespace pcache_bound;
    const uint64_t UNSET = UINT64_MAX;
    // RX_VK_PCACHE_MAX_MB's text
    CHECK(env_cap_bytes(nullptr) == UNSET);
    CHECK(env_cap_bytes("") == UNSET);
    CHECK(env_cap_bytes("abc") == UNSET);
    CHECK(env_cap_bytes("-5") == UNSET);
    CHECK(env_cap_bytes("0") == 0);
    CHECK(env_cap_bytes("300") == 300 * kMB);
    // with the note: 3 times the first start's size and 256 MB (the RX 6600 player's 145 MB: 691 MB; her 1207 MB goes)
    const uint64_t amd = limit_bytes(145 * kMB, 0x1002, UNSET);
    CHECK(amd == 145 * 3 * kMB + 256 * kMB);
    CHECK(!too_big(300 * kMB, amd));       // a few sessions of growth stay
    CHECK(!too_big(amd, amd));
    CHECK(too_big(amd + 1, amd));
    CHECK(too_big(1207 * kMB, amd));       // the 1.2 GB file is let go
    // the NVIDIA owner's full cache (1.1 GB made by the precompile itself): its own note keeps it
    const uint64_t nv = limit_bytes(1146 * kMB, 0x10DE, UNSET);
    CHECK(!too_big(1500 * kMB, nv));
    CHECK(too_big(4000 * kMB, nv));
    // without a note (a file from before): 1 GB, 3 GB on NVIDIA, so the 1.1 GB cache of an NVIDIA PC is not thrown away
    CHECK(limit_bytes(0, 0x1002, UNSET) == 1024 * kMB);
    CHECK(limit_bytes(0, 0x8086, UNSET) == 1024 * kMB);
    CHECK(limit_bytes(0, 0x10DE, UNSET) == 3072 * kMB);
    CHECK(too_big(1207 * kMB, limit_bytes(0, 0x1002, UNSET)));
    CHECK(!too_big(1146 * kMB, limit_bytes(0, 0x10DE, UNSET)));
    // the variable wins over the note; 0 is no bound
    CHECK(limit_bytes(145 * kMB, 0x1002, 300 * kMB) == 300 * kMB);
    CHECK(!too_big(64ull << 30, limit_bytes(145 * kMB, 0x1002, 0)));
    CHECK(!too_big(0, limit_bytes(0, 0x1002, UNSET)));
    // the note's text
    CHECK(parse_base(base_text(152043520)) == 152043520);
    CHECK(parse_base("152043520") == 152043520);
    CHECK(parse_base("152043520\r\n") == 152043520);
    CHECK(parse_base("") == 0);
    CHECK(parse_base("junk") == 0);
    CHECK(parse_base("12 junk") == 0);
    // the room for a save in play
    CHECK(play_spare_mb(145 * kMB) == 1024);
    CHECK(play_spare_mb(512 * kMB) == 1024);
    CHECK(play_spare_mb(512 * kMB + 1) == 4096);
    CHECK(play_spare_mb(1207 * kMB) == 4096);
    if (failures) return 1;
    std::puts("pcache_bound: all checks passed");
    return 0;
}
