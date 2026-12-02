// Copyright (C) 2026 winterelfeas (Longshot grass_distance_test.cpp, #1382), Sacrappy (the factors below 1)
// Additional terms under GNU GPL v3 section 7(b): see ADDITIONAL-TERMS.md
// The Grass distance patch (gpu/vk/grass_distance.h, after Longshot's grass_distance_test.cpp by winterelfeas): the words of the three
// programs' scene buffer, a factor above and below 1, only positive values, only the scene buffer's index, nothing for other keys.
#include "../gpu/vk/grass_distance.h"
#include <cassert>
#include <cstdint>
#include <initializer_list>

int main() {
    constexpr uint64_t radius = 0x383a566958350efeull;
    constexpr uint64_t colour = 0x43ec86f35fd937b9ull;
    constexpr uint64_t second = 0x8a8304edb7bdf4bfull;
    constexpr uint64_t field = 0xd5a9475f2790532eull;   // (not one of them)
    for (float reach : {4.0f, 2.0f, 0.75f, 0.5f, 0.25f})
        for (uint64_t key : {radius, colour, second, field, uint64_t{1}}) {
            float data[100];
            for (float& value : data) value = 12.0f;
            int changes = 0;
            mkwvk::grass_patch(key, 3, data, sizeof data, reach, [&](uint16_t, float, float) { ++changes; });
            for (unsigned i = 0; i < 100; ++i) {
                const float expected = key == radius && i == 75 ? 12.0f * reach
                                       : (key == colour || key == second) && (i == 46 || i == 47) ? 12.0f / reach : 12.0f;
                assert(data[i] == expected);
            }
            assert(changes == (key == radius ? 1 : (key == colour || key == second) ? 2 : 0));
        }
    {   // (the game's own reach changes nothing, bit for bit)
        float data[100], copy[100];
        for (unsigned i = 0; i < 100; ++i) data[i] = copy[i] = 3.0f + (float)i * 0.37f;
        for (uint64_t key : {radius, colour, second}) mkwvk::grass_patch(key, 3, data, sizeof data, 1.0f, [](uint16_t, float, float) {});
        for (unsigned i = 0; i < 100; ++i) assert(data[i] == copy[i]);
    }
    float data[100] = {};
    data[46] = -4.0f; data[47] = 8.0f; data[75] = 8.0f;
    auto changed = [](uint16_t, float, float) { assert(false); };
    mkwvk::grass_patch(colour, 3, data, 47 * sizeof(float), 2.0f, changed);   // (word 47 is past the buffer, word 46 is negative)
    mkwvk::grass_patch(radius, 4, data, sizeof data, 2.0f, changed);          // (another buffer slot)
    assert(data[46] == -4.0f && data[47] == 8.0f && data[75] == 8.0f);
}
