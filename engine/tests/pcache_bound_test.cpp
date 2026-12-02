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
    // the size rule (not applied by default): 3 times the first start's size and 256 MB, 1 GB with no note
    const uint64_t amd = rule_bytes(145 * kMB);
    CHECK(amd == 145 * 3 * kMB + 256 * kMB);
    CHECK(too_big(1207 * kMB, amd) && !too_big(300 * kMB, amd));
    CHECK(too_big(2328 * kMB, rule_bytes(371 * kMB)) && !too_big(900 * kMB, rule_bytes(371 * kMB)));
    CHECK(rule_bytes(0) == 1024 * kMB);
    // by default nothing is let go: only RX_VK_PCACHE_MAX_MB acts; 0 is no bound
    CHECK(limit_bytes(UNSET) == 0);
    CHECK(!too_big(64ull << 30, limit_bytes(UNSET)));
    CHECK(!too_big(64ull << 30, limit_bytes(env_cap_bytes("0"))));
    CHECK(limit_bytes(env_cap_bytes("300")) == 300 * kMB);
    CHECK(too_big(2328 * kMB, limit_bytes(env_cap_bytes("300"))));
    CHECK(!too_big(0, limit_bytes(UNSET)));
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
