// Copyright (C) 2026 Sacrappy

// (heylisten) The pipeline state telemetry's rules (perf_report.cpp gathers the batch and writes it to pipelines_pending/, the host's
// sender, host/hos_crash_dialog.c, posts it to <the build's address>/telemetry/pipelines): what a player's game recorded in
// hookshot_pipeline_states.bin that the shipped list (hookshot_pipeline_states_shipped.bin, profile/pipeline_states.bin) does not
// have, so that the list a release ships can grow from what players meet.
//
// On only with "Send performance statistics" (the same row, the same address) and not HL_TELEMETRY_PIPELINES=0. A record is the
// state list's own (vk_draw.cpp StateRecV2, 696 bytes: hashes of the stages' code keys, formats and draw state, nothing of the game's
// code or data); it is checked here by the rules tools/release/check_states.py holds a shipped list to (every field in the range it
// can have, no name, no path), and one that fails is left out. At most kMaxRecords a session; the hashes of those queued are kept
// in hookshot_pipeline_states_sent.bin beside the list, so that no record is queued twice.
//
// Plain functions and data, no Vulkan: tests/test_state_report.cpp checks them.
#pragma once

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <unordered_set>
#include <vector>

#include "../../host/hos_telemetry.h"
#include "perf_report.h"

namespace mkwvk::state_report {

constexpr size_t kRecordSize1 = 528;   // (version 1: vk_draw.cpp StateRecV1, static_assert there; nx2/pipeline_states.py has the layout)
constexpr size_t kRecordSize = 696;    // (version 2: StateRecV2: what the game writes and sends)
constexpr size_t kCore = 388;          // (what both start with)
constexpr size_t kHeaderSize = 12;     // ("HKSTATE2", u32 record size)
constexpr char kListMagic1[8] = {'H', 'K', 'S', 'T', 'A', 'T', 'E', '1'};
constexpr char kListMagic[8] = {'H', 'K', 'S', 'T', 'A', 'T', 'E', '2'};
/// The sent-memory's version. THE RESET: a release that must have every record queued again once bumps this digit (2 on 3 Dec 2026: the
/// reports a server limit refused from 20 Nov to 3 Dec were remembered as sent and lost). A file with another digit is ignored and
/// replaced by a new one at the next queue (sent_is_older), so the reset happens once per install: the new file keeps its digit
/// across restarts, and a later release that does not bump it keeps the memory
constexpr char kSentMagic[8] = {'H', 'K', 'S', 'E', 'N', 'T', '2', 0};
/// The records one session queues at most: 1400 of them are 0.97 MB, 1.3 MB as base64. More wait for the next session
constexpr size_t kMaxRecords = 1400;
constexpr size_t kMaxSentFile = 4u << 20;   // (the memory of what was sent: read to here)
constexpr int kFormat = 2;                  // ("v" in the payload)

constexpr const char* kListFile = "hookshot_pipeline_states.bin";
constexpr const char* kShippedFile = "hookshot_pipeline_states_shipped.bin";
constexpr const char* kSentFile = "hookshot_pipeline_states_sent.bin";

inline uint64_t record_hash(const uint8_t* r) {   // (vk_draw.cpp state_hash: FNV-1a over the common 388 bytes, whatever the version)
    uint64_t h = 0xCBF29CE484222325ull;
    for (size_t i = 0; i < kCore; i++) h = (h ^ r[i]) * 1099511628211ull;
    return h;
}

namespace detail {
inline uint32_t u32(const uint8_t* r, size_t at) {
    return (uint32_t)r[at] | (uint32_t)r[at + 1] << 8 | (uint32_t)r[at + 2] << 16 | (uint32_t)r[at + 3] << 24;
}
inline uint64_t u64(const uint8_t* r, size_t at) { return (uint64_t)u32(r, at) | (uint64_t)u32(r, at + 4) << 32; }
inline bool vk_format(uint32_t v) { return v <= 184 || (v >= 1000000000u && v < 1001000000u); }
inline bool blend_ok(uint64_t v) {   // (check_states.py blend_ok: NVN's factors and equations in a 37-bit field)
    if (v >> 37) return false;
    for (int s : {3, 10, 17, 24}) {
        const unsigned f = (unsigned)(v >> s & 127);
        if (!(f <= 0xB || (f >= 0x10 && f <= 0x13) || (f >= 0x61 && f <= 0x64))) return false;
    }
    return (v >> 31 & 7) <= 5 && (v >> 34 & 7) <= 5;
}
/// A name no list may hold (check_states.py NAMES), as ASCII or UTF-16, in any case
inline bool has_name(const uint8_t* r, size_t size) {
    static const char* const names[] = {"zelda", "ocarina", "hyrule", "navi", "kokiri", "nintendo", "switch", "hookshot", "heylisten", "users", "appdata"};
    uint8_t low[kRecordSize];
    for (size_t i = 0; i < size; i++) low[i] = (r[i] >= 'A' && r[i] <= 'Z') ? (uint8_t)(r[i] + 32) : r[i];
    for (const char* n : names) {
        const size_t len = strlen(n);
        for (size_t i = 0; i + len <= size; i++)
            if (!memcmp(low + i, n, len)) return true;
        for (size_t i = 0; i + 2 * len <= size; i++) {
            size_t k = 0;
            while (k < len && low[i + 2 * k] == (uint8_t)n[k] && low[i + 2 * k + 1] == 0) k++;
            if (k == len) return true;
        }
    }
    return false;
}
inline bool path_char(uint8_t c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == ' ' || c == '_' || c == '.' || c == '-';
}
/// A path (check_states.py PATH): a drive letter, a colon, a separator and three name characters; or two backslashes and three
inline bool has_path(const uint8_t* r, size_t size) {
    for (size_t i = 0; i + 6 <= size; i++) {
        const uint8_t c = r[i];
        if (((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z')) && r[i + 1] == ':' && (r[i + 2] == '\\' || r[i + 2] == '/') &&
            path_char(r[i + 3]) && path_char(r[i + 4]) && path_char(r[i + 5]))
            return true;
    }
    for (size_t i = 0; i + 5 <= size; i++)
        if (r[i] == '\\' && r[i + 1] == '\\' && path_char(r[i + 2]) && path_char(r[i + 3]) && path_char(r[i + 4]) && r[i + 2] != ' ' &&
            r[i + 3] != ' ' && r[i + 4] != ' ')   // (a UNC name: no spaces)
            return true;
    return false;
}
}   // namespace detail

/// Whether a record is one a shipped list may hold (tools/release/check_states.py, field by field): each value is in the range it can
/// have, which leaves no room for an address or a host pointer, and no name or path is in it
inline bool record_ok(const uint8_t* r) {
    using namespace detail;
    if (!u64(r, 0)) return false;   // (no vertex or mesh stage)
    for (int k = 0; k < 8; k++)
        if (r[96 + k] > 15) return false;
    for (int k = 0; k < 8; k++)
        if (!blend_ok(u64(r, 104 + 8 * k))) return false;
    if (u32(r, 40) > 1 || u32(r, 44) > 10 || u32(r, 48) > 8) return false;   // (mesh, topology, targets)
    const uint32_t samples = u32(r, 52);
    if (!(samples >= 1 && samples <= 64 && !(samples & (samples - 1)))) return false;
    if (!vk_format(u32(r, 56)) || u32(r, 60) > 1) return false;   // (depth format, has depth)
    for (int k = 0; k < 8; k++)
        if (!vk_format(u32(r, 64 + 4 * k))) return false;
    if (u32(r, 232) > 16) return false;   // (attribute count)
    for (int k = 0; k < 16; k++)
        if (u32(r, 236 + 4 * k) > 0xFFFF || u32(r, 300 + 4 * k) > 0xFFFFF) return false;   // (strides, divisors)
    if (u32(r, 364) > 0xFF || u32(r, 372) > 0xFFFF || u32(r, 376) > 1 || u32(r, 380) > 1 || u32(r, 384) != 0) return false;
    const uint32_t nanswers = u32(r, 388), nquestions = u32(r, 392), nptr = u32(r, 400);
    if (nanswers > 128 || nquestions > 96 || nptr > 16 || u32(r, 396) > 1) return false;   // (the reserved word: 1 = carried from version 1)
    for (size_t k = 0; k < 16; k++) {   // (a pointer word: the stage 0 to 7, the constant buffer 0 to 18, an offset in 16 bits; zero past nptr)
        const uint32_t w = u32(r, 404 + 4 * k);
        if (k >= nptr ? w != 0 : ((w >> 24) > 7 || (w >> 16 & 0xFF) > 18)) return false;
    }
    for (size_t k = 0; k < 128; k++) {   // (an answer: a texture type 0 to 8, 0x80 added for an integer format, or 0xFF: nothing bound)
        const uint8_t a = r[468 + k];
        if (k >= nanswers ? a != 0 : !((a & 0x7F) <= 8 || a == 0xFF)) return false;
    }
    for (size_t k = 0; k < 96; k++) {   // (a question: a texture type, or whether the format is integer)
        const uint8_t q = r[596 + k];
        if (k >= nquestions ? q != 0 : q > 8) return false;
    }
    for (size_t k = 692; k < 696; k++)
        if (r[k]) return false;
    return !has_name(r, kRecordSize) && !has_path(r, kRecordSize);
}

/// The records of a state list's bytes, as pointers into it (none when it is not a list: its magic and record size are checked;
/// a record cut short at the end is not one)
/// 1 or 2: the version of a list's header (0: not a list)
inline int list_version(const std::string& bytes) {
    if (bytes.size() < kHeaderSize) return 0;
    const uint8_t* b = (const uint8_t*)bytes.data();
    if (!memcmp(bytes.data(), kListMagic, 8) && detail::u32(b, 8) == kRecordSize) return 2;
    if (!memcmp(bytes.data(), kListMagic1, 8) && detail::u32(b, 8) == kRecordSize1) return 1;
    return 0;
}
/// The records of a state list's bytes of either version, as pointers into it (none when it is not a list: its magic and record size are
/// checked; a record cut short at the end is not one). *size: the record size of the version
inline std::vector<const uint8_t*> list_records(const std::string& bytes, size_t* size = nullptr) {
    std::vector<const uint8_t*> out;
    const int v = list_version(bytes);
    const size_t rs = v == 1 ? kRecordSize1 : kRecordSize;
    if (size) *size = rs;
    if (!v) return out;
    const uint8_t* b = (const uint8_t*)bytes.data();
    for (size_t at = kHeaderSize; at + rs <= bytes.size(); at += rs) out.push_back(b + at);
    return out;
}

/// The hashes of every record in a list (the shipped one: what the player's game already has the pipelines of)
/// A record that kept no answers although its variant has some (a program with more than the version had room for): its pipeline cannot be
/// prepared from it. A version 2 record of the same identity that has answers is worth sending once (select_new)
inline bool record_poor(const uint8_t* r) {
    // (kept no answers although its variant has some, or carried over from version 1: its pointer words were not noted, and some variants
    // cannot be made before the game without them)
    return detail::u64(r, 32) != 0 && ((detail::u32(r, 388) == 0 && detail::u32(r, 392) == 0) || detail::u32(r, 396) == 1);
}
/// *poor: the identities of the records that are poor (not in the returned set: those are what the game already has whole)
inline std::unordered_set<uint64_t> list_hashes(const std::string& bytes, std::unordered_set<uint64_t>* poor = nullptr) {
    std::unordered_set<uint64_t> out;
    for (const uint8_t* r : list_records(bytes)) {
        if (poor && record_poor(r)) poor->insert(record_hash(r));
        else out.insert(record_hash(r));
    }
    return out;
}

/// hookshot_pipeline_states_sent.bin: "HKSENT1\0" and the hashes (u64, little endian) of the records already queued. A file that is
/// not one reads as empty
inline std::unordered_set<uint64_t> sent_decode(const std::string& bytes, bool* valid = nullptr) {
    std::unordered_set<uint64_t> out;
    const bool ok = bytes.size() >= 8 && !memcmp(bytes.data(), kSentMagic, 8);
    if (valid) *valid = ok;
    if (!ok) return out;
    for (size_t at = 8; at + 8 <= bytes.size(); at += 8) out.insert(detail::u64((const uint8_t*)bytes.data(), at));
    return out;
}
/// Whether the bytes are a sent file of another version (an older "HKSENT" + digit file: ignored, to be replaced)
inline bool sent_is_older(const std::string& bytes) {
    return bytes.size() >= 8 && !memcmp(bytes.data(), kSentMagic, 6) && memcmp(bytes.data(), kSentMagic, 8) != 0;
}
/// What to append to the sent file (the header too when it is new: `fresh`)
inline std::string sent_encode(const std::vector<uint64_t>& hashes, bool fresh) {
    std::string out;
    if (fresh) out.append(kSentMagic, 8);
    for (uint64_t h : hashes)
        for (int i = 0; i < 8; i++) out += (char)(h >> (8 * i) & 0xFF);
    return out;
}

/// What select_new found
struct Batch {
    std::string list;                 // (the records as a state list: header and records, the exact bytes the player's list holds)
    std::vector<uint64_t> hashes;     // (of each record in it)
    size_t count = 0;
    size_t in_shipped = 0, already_sent = 0, refused = 0, twice = 0, over_cap = 0;
};

/// The records one more queue may take this session: the session's cap less what was queued already (the window's close and the exit both
/// queue: together they stay under kMaxRecords)
inline size_t session_room(size_t queued_this_session, size_t cap = kMaxRecords) { return queued_this_session >= cap ? 0 : cap - queued_this_session; }

/// The records of the player's list that are not in the shipped list, not queued before, pass record_ok and are not repeated: the
/// first `cap` of them in the list's order
inline Batch select_new(const std::string& player_list, const std::unordered_set<uint64_t>& shipped,
                        const std::unordered_set<uint64_t>& sent, size_t cap = kMaxRecords,
                        const std::unordered_set<uint64_t>* shipped_poor = nullptr) {
    Batch b;
    std::unordered_set<uint64_t> seen;
    std::string body;
    const bool v1 = list_version(player_list) == 1;   // (the game writes its own list again as version 2 at its start: a list that is still version 1 sends nothing)
    for (const uint8_t* r : list_records(player_list)) {
        const uint64_t h = record_hash(r);
        if (v1) { b.refused++; continue; }
        if (shipped.count(h) || (shipped_poor && shipped_poor->count(h) && record_poor(r))) { b.in_shipped++; continue; }   // (a poor shipped record is bettered by one with answers, once)
        if (sent.count(h)) { b.already_sent++; continue; }
        if (!seen.insert(h).second) { b.twice++; continue; }
        if (!record_ok(r)) { b.refused++; continue; }
        if (b.count >= cap) { b.over_cap++; continue; }
        body.append((const char*)r, kRecordSize);
        b.hashes.push_back(h);
        b.count++;
    }
    if (b.count) {
        b.list.append(kListMagic, 8);
        for (int i = 0; i < 4; i++) b.list += (char)(kRecordSize >> (8 * i) & 0xFF);
        b.list += body;
    }
    return b;
}

inline std::string base64(const std::string& in) {
    static const char* const t = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve((in.size() + 2) / 3 * 4);
    for (size_t i = 0; i < in.size(); i += 3) {
        const uint32_t n = (uint32_t)(uint8_t)in[i] << 16 | (i + 1 < in.size() ? (uint32_t)(uint8_t)in[i + 1] << 8 : 0) |
                           (i + 2 < in.size() ? (uint32_t)(uint8_t)in[i + 2] : 0);
        out += t[n >> 18 & 63], out += t[n >> 12 & 63];
        out += i + 1 < in.size() ? t[n >> 6 & 63] : '=';
        out += i + 2 < in.size() ? t[n & 63] : '=';
    }
    return out;
}

/// What the payload says besides the records
struct Meta {
    std::string version, driver;   // (as the performance summary's: perf_report::Machine)
    bool release = false;
    uint32_t vendor_id = 0;        // (the GPU's PCI vendor: 0x10DE, 0x1002, 0x8086)
    uint64_t state_stamp = 0, shader_stamp = 0;
};

inline std::string hex16(uint64_t v) {
    char b[24];
    snprintf(b, sizeof b, "%016llx", (unsigned long long)v);
    return b;
}

/// The body posted to /telemetry/pipelines (format 1). `states` is the batch's list, base64: decoded it is a state list file, which
/// tools/release/check_states.py and nx2/pipeline_states.py read as they are. Release, the two stamps, the GPU's vendor and the
/// driver as the performance summary says it (the server derives the class); no path, name, id or other hardware
inline std::string payload_json(const Meta& m, const Batch& b) {
    namespace pr = mkwvk::perf_report;
    return "{\"v\":" + std::to_string(kFormat) + ",\"version\":" + pr::json_text(m.version, 40) + ",\"release\":" + (m.release ? "true" : "false") +
           ",\"state_stamp\":\"" + hex16(m.state_stamp) + "\",\"shader_stamp\":\"" + hex16(m.shader_stamp) +
           "\",\"vendor_id\":" + std::to_string(m.vendor_id) + ",\"driver\":" + pr::json_text(m.driver, 60) +
           ",\"record_size\":" + std::to_string(kRecordSize) + ",\"count\":" + std::to_string(b.count) + ",\"states\":\"" + base64(b.list) + "\"}";
}

/// Why nothing is queued, "" when it may be: the row first (the opt-in), then the address, then the separate switch
inline const char* why_not(bool row_on, bool has_address, const char* env_switch) {
    if (!row_on) return "Send performance statistics is off";
    if (!has_address) return "this build has no telemetry address";
    if (!hos_telemetry_pipelines_on(env_switch)) return "HL_TELEMETRY_PIPELINES=0";
    return "";
}

}   // namespace mkwvk::state_report
