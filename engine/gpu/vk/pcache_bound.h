// Copyright (C) 2026 Sacrappy
// Additional terms under GNU GPL v3 section 7(b): see ADDITIONAL-TERMS.md

// The size the pipeline cache's file may reach before the next start lets it go (vk_draw.cpp pcache_init), and the room a save in
// play wants. Standard library only: tests/pcache_bound_test.cpp.
//
// The driver's cache data is one opaque blob: Vulkan has no call that drops an entry or writes only what is new, and every
// pipeline a session builds under a key the file did not hold is added for good. After hours of play over several updates an
// RX 6600's file went from 145 MB (a fresh install) to 1207 MB, and one save of it in play took the game's builds and fences for
// 134 s. The file is not the only record of what to build: the state list (the ledger) names every pipeline, and a start that
// finds no cache builds them all again. So a file that has outgrown what that rebuild yields is let go at the start, and
// the next precompile writes a fresh one of the right size.
//
// "What that rebuild yields" is measured, not assumed (an AMD one 145 MB; an RTX 3050's 9,800 graphics and 860 compute pipelines
// 371 MB, where the files this PC had grown to were 2.3 to 2.8 GB): the size of the cache right after a start that began with none
// is kept in a note beside the file (mkw_vk_pipelines.bin.base). With the note, the file may be 3 times that plus 256 MB. Without
// it (a file from before this), 1 GB.
// OFF BY DEFAULT: the file is let go only with RX_VK_PCACHE_MAX_MB=<n> (that many MB at most; 0 or unset: no bound).
#pragma once
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>

namespace pcache_bound {
constexpr uint64_t kMB = 1ull << 20;
constexpr uint64_t kGrowthFactor = 3;
constexpr uint64_t kGrowthSlackMB = 256;
constexpr uint64_t kLegacyCapMB = 1024;
/// Caches up to this size are saved in play with a small spare of memory; larger ones keep the 4 GB spare (below)
constexpr uint64_t kSmallCacheMB = 512;
constexpr uint64_t kSmallSpareMB = 1024;
constexpr uint64_t kLargeSpareMB = 4096;

/// RX_VK_PCACHE_MAX_MB's value in bytes; UINT64_MAX when it is unset or not a whole number (the rule below), 0 for "no bound"
inline uint64_t env_cap_bytes(const char* value) {
    if (!value || !*value) return UINT64_MAX;
    char* end = nullptr;
    const long long mb = strtoll(value, &end, 10);
    if (*end || mb < 0) return UINT64_MAX;
    return (uint64_t)mb * kMB;
}
/// What a file of this history may reach by the size rule: 3 times the note's size and 256 MB, or 1 GB with no note. NOT applied
/// by default (the owner, 3 Dec: find why the file grows before throwing it away); kept to say what RX_VK_PCACHE_MAX_MB=<n> would
/// be compared with in the logs
inline uint64_t rule_bytes(uint64_t base_bytes) {
    return base_bytes ? base_bytes * kGrowthFactor + kGrowthSlackMB * kMB : kLegacyCapMB * kMB;
}
/// The largest file kept at the start: only what RX_VK_PCACHE_MAX_MB says (env, in bytes, from env_cap_bytes); unset: no bound (0)
inline uint64_t limit_bytes(uint64_t env) {
    return env == UINT64_MAX ? 0 : env;
}
/// Whether a file of file_bytes is let go at the start
inline bool too_big(uint64_t file_bytes, uint64_t limit) {
    return limit && file_bytes > limit;
}
/// The note's text: the size in bytes, "<n>\n"; 0 when it is not that
inline uint64_t parse_base(const std::string& text) {
    char* end = nullptr;
    const unsigned long long v = strtoull(text.c_str(), &end, 10);
    if (end == text.c_str() || (*end && *end != '\n' && *end != '\r')) return 0;
    return v;
}
inline std::string base_text(uint64_t bytes) {
    char b[32];
    snprintf(b, sizeof b, "%llu\n", (unsigned long long)bytes);
    return b;
}
/// The spare memory a save in play wants beyond twice the cache (MB): the mapped write of a small cache takes pages from free
/// memory only for a moment, a large one (a 1.27 GB file written seven times in play stopped the game for seconds) wants room
inline uint64_t play_spare_mb(uint64_t cache_bytes) {
    return cache_bytes <= kSmallCacheMB * kMB ? kSmallSpareMB : kLargeSpareMB;
}
}  // namespace pcache_bound
