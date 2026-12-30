// Copyright (C) 2026 Sacrappy

// The ASTC blocks' kinds kept between runs (gpu/vk/astc_kinds_file.h): tests/test_astc_kinds_file.py compiles and runs this.
#include "../gpu/vk/astc_kinds_file.h"

#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#define CHECK(x) do { if (!(x)) { std::printf("FAIL line %d: %s\n", __LINE__, #x); std::exit(1); } } while (0)

int main(int argc, char** argv) {
    using namespace mkwvk::astc_kinds_file;
    if (argc < 2) return 1;
    const std::string path = std::string(argv[1]) + "/kinds.bin";
    Map map{{1, 0x0301}, {0xfeedfacecafebeefull, 0x0300}, {0x8000000000000001ull, 0x0101}}, back;
    CHECK(!load(path.c_str(), &back) && back.empty());   // (no file yet)
    CHECK(save(path.c_str(), map));
    CHECK(load(path.c_str(), &back) && back == map);     // (the whole hash and both bytes back)
    map[77] = 0x0200;
    CHECK(save(path.c_str(), map));                      // (over the one there)
    back.clear();
    CHECK(load(path.c_str(), &back) && back == map);
    // (a file cut short: nothing taken from it)
    std::FILE* f = std::fopen(path.c_str(), "rb");
    CHECK(f);
    std::fseek(f, 0, SEEK_END);
    const long size = std::ftell(f);
    std::vector<char> bytes((size_t)size);
    std::fseek(f, 0, SEEK_SET);
    CHECK(std::fread(bytes.data(), 1, bytes.size(), f) == bytes.size());
    std::fclose(f);
    f = std::fopen(path.c_str(), "wb");
    std::fwrite(bytes.data(), 1, bytes.size() - 3, f);
    std::fclose(f);
    back.clear();
    CHECK(!load(path.c_str(), &back) && back.empty());
    // (one with a byte more than it says: not taken)
    f = std::fopen(path.c_str(), "wb");
    std::fwrite(bytes.data(), 1, bytes.size(), f);
    std::fputc(0, f);
    std::fclose(f);
    CHECK(!load(path.c_str(), &back) && back.empty());
    // (another version, another rule for what a block is: not taken)
    f = std::fopen(path.c_str(), "wb");
    const uint32_t old_head[2] = {kMagic, kVersion + 1};
    const uint64_t none = 0;
    std::fwrite(old_head, sizeof old_head, 1, f);
    std::fwrite(&none, sizeof none, 1, f);
    std::fclose(f);
    CHECK(!load(path.c_str(), &back) && back.empty());
    // (one that says it holds more than the memo ever does: not taken)
    f = std::fopen(path.c_str(), "wb");
    const uint32_t head[2] = {kMagic, kVersion};
    const uint64_t count = kMax + 1;
    std::fwrite(head, sizeof head, 1, f);
    std::fwrite(&count, sizeof count, 1, f);
    std::fclose(f);
    CHECK(!load(path.c_str(), &back) && back.empty());
    // (the file is the size its entries say: 16 bytes of head, 16 an entry)
    CHECK(save(path.c_str(), map));
    f = std::fopen(path.c_str(), "rb");
    std::fseek(f, 0, SEEK_END);
    CHECK(std::ftell(f) == (long)(16 + 16 * map.size()));
    std::fclose(f);
    std::printf("PASS: the ASTC blocks' kinds kept between runs\n");
    return 0;
}
