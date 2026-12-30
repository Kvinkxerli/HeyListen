// (longshot, smoothness) What the ASTC blocks of a content were found to be (all opaque: RX_VK_ASTC_BC1; all gray:
// RX_VK_ASTC_BC5), kept on disk for the next run (vk_texture.cpp uses it; tests/test_astc_kinds_file.py). The game makes the
// same textures every run, and reading their blocks when one is made took ~600 ms a run on the replay thread on an RTX 5080's
// PC (2400-3300 reads, 7 ms at most): known from the last run, a texture's blocks are read no more, only hashed, which its first
// upload does anyway (storage_hash). Kept by the content's hash (its bytes, size and footprint): 64 bits, a whole hash, since a
// wrong "opaque" would drop a texture's alpha.
#pragma once

#include <cstdint>
#include <cstdio>
#include <string>
#include <unordered_map>
#include <vector>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace mkwvk::astc_kinds_file {

/// The file's head. The version goes up when what a block is found to be changes (astc_opaque.h), so a file of the old
/// rule is read as no file
constexpr uint32_t kMagic = 0x534b4e4b, kVersion = 1;
/// The most entries kept, as the memo in memory (vk_texture.cpp): ~3 MB of file
constexpr size_t kMax = 200000;

/// An entry: the kinds found (low byte) and the kinds asked (high byte), by the content's hash
using Map = std::unordered_map<uint64_t, uint16_t>;

/// The file read into `map` (added to it); false and `map` untouched when it is missing, short, of another version or has
/// more than kMax entries
inline bool load(const char* path, Map* map) {
    std::FILE* f = std::fopen(path, "rb");
    if (!f) return false;
    uint32_t head[2] = {0, 0};
    uint64_t count = 0;
    std::vector<uint64_t> all;
    bool ok = std::fread(head, sizeof head, 1, f) == 1 && head[0] == kMagic && head[1] == kVersion &&
              std::fread(&count, sizeof count, 1, f) == 1 && count <= kMax;
    if (ok) {
        all.resize((size_t)count * 2);
        ok = !count || std::fread(all.data(), sizeof(uint64_t), all.size(), f) == all.size();
        ok = ok && std::fgetc(f) == EOF;
    }
    std::fclose(f);
    if (!ok) return false;
    for (size_t i = 0; i < all.size(); i += 2) (*map)[all[i]] = (uint16_t)all[i + 1];
    return true;
}

/// `map` written to the file, whole, through a file beside it: a run cut off while it writes leaves the old one
inline bool save(const char* path, const Map& map) {
    const std::string tmp = std::string(path) + ".tmp";
    std::FILE* f = std::fopen(tmp.c_str(), "wb");
    if (!f) return false;
    const uint32_t head[2] = {kMagic, kVersion};
    const uint64_t count = map.size();
    std::vector<uint64_t> all;
    all.reserve(map.size() * 2);
    for (const auto& [k, v] : map) all.push_back(k), all.push_back(v);
    bool ok = count <= kMax && std::fwrite(head, sizeof head, 1, f) == 1 && std::fwrite(&count, sizeof count, 1, f) == 1 &&
              (!count || std::fwrite(all.data(), sizeof(uint64_t), all.size(), f) == all.size());
    ok = std::fclose(f) == 0 && ok;
    // (over the old one in one step: never removed first, a run cut off between the two would lose it)
#ifdef _WIN32
    ok = ok && MoveFileExA(tmp.c_str(), path, MOVEFILE_REPLACE_EXISTING) != 0;   // (rename does not replace there)
#else
    ok = ok && std::rename(tmp.c_str(), path) == 0;
#endif
    if (!ok) std::remove(tmp.c_str());
    return ok;
}

}  // namespace mkwvk::astc_kinds_file
