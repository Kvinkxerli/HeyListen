// The run-time polish of a module (gpu/vk/spirv_polish.h): hand-made modules of the few instructions it reads.
#include <cstdint>
#include <cstdio>
#include <vector>

#include "spirv_polish.h"

using Words = std::vector<std::uint32_t>;
static int bad = 0;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL line %d: %s\n", __LINE__, #c); bad++; } } while (0)

enum : std::uint32_t { TypeInt = 21, TypeFloat = 22, Const = 43, Fn = 54, FnEnd = 56, Label = 248, Ret = 253, FAdd = 129, Bitcast = 124, FNegate = 127,
                       Xor = 198, ExecMode = 16, Decorate = 71, Cap = 17 };

static void ins(Words& w, std::uint32_t op, std::initializer_list<std::uint32_t> operands) {
    w.push_back(((static_cast<std::uint32_t>(operands.size()) + 1) << 16) | op);
    w.insert(w.end(), operands);
}
static Words module(std::uint32_t xor_const_value, bool operand_is_float, bool const_first) {
    Words w{0x07230203u, 0x00010600u, 0, 64, 0};
    ins(w, Cap, {4466});
    ins(w, ExecMode, {7, 4461, 32});
    ins(w, ExecMode, {7, 7});
    ins(w, Decorate, {20, 42});
    ins(w, TypeFloat, {1, 32});
    ins(w, TypeInt, {2, 32, 0});
    ins(w, Const, {2, 3, xor_const_value});
    ins(w, Const, {2, 4, 5});
    ins(w, Fn, {8, 7, 0, 9});
    ins(w, Label, {10});
    ins(w, FAdd, {1, 20, 21, 22});                       // %20 float
    ins(w, Bitcast, {2, 30, operand_is_float ? 20u : 4u});   // %30 = bits of %20 (or of the constant: not a float)
    if (const_first) ins(w, Xor, {2, 31, 3, 30}); else ins(w, Xor, {2, 31, 30, 3});
    ins(w, Bitcast, {1, 32, 31});                        // %32 = float of the xor
    ins(w, Ret, {});
    ins(w, FnEnd, {});
    return w;
}
static std::size_t find(const Words& w, std::uint32_t op, std::uint32_t id_word2) {
    for (std::size_t i = 5; i < w.size(); i += w[i] >> 16)
        if ((w[i] & 0xFFFF) == op && (w[i] >> 16) >= 3 && w[i + 2] == id_word2) return i;
    return 0;
}

int main() {
    using namespace SpirvPolish;
    CHECK(Mask(nullptr) == 0 && Mask("") == 0 && Mask("nothing") == 0);
    CHECK(Mask("fneg") == kFneg && Mask("fneg,nonan") == (kFneg | kNoNan) && Mask("all") == (kFneg | kEmptyIf) && Mask("nocontr,emptyif") == (kNoContr | kEmptyIf));
    for (bool first : {false, true}) {
        Words w = module(0x80000000u, true, first);
        const std::size_t n = w.size();
        CHECK(Apply(w, kFneg));
        CHECK(w.size() == n);
        const std::size_t at = find(w, FNegate, 32);
        CHECK(at != 0 && w[at] == ((4u << 16) | FNegate) && w[at + 1] == 1 && w[at + 3] == 20);
    }
    {   // fneg2: the bits of a value that is not a float get a bitcast first; the id bound grows by one
        Words w = module(0x80000000u, false, false);
        const std::size_t n = w.size();
        CHECK(Mask("fneg2") == kFneg2);
        CHECK(Apply(w, kFneg2));
        CHECK(w.size() == n + 4 && w[3] == 65);
        const std::size_t at = find(w, FNegate, 32);
        CHECK(at != 0 && w[at + 3] == 64);
        CHECK(w[at - 4] == ((4u << 16) | Bitcast) && w[at - 3] == 1 && w[at - 2] == 64 && w[at - 1] == 30);
        Words v = module(0x80000000u, true, true);   // (float-born bits: in place, as fneg)
        const std::size_t m = v.size();
        CHECK(Apply(v, kFneg2) && v.size() == m && v[3] == 64);
        Words u = module(0x7fffffffu, false, false);
        CHECK(!Apply(u, kFneg2));
    }
    {   // another constant: left alone
        Words w = module(0x7fffffffu, true, false);
        CHECK(!Apply(w, kFneg));
        CHECK(find(w, FNegate, 32) == 0);
    }
    {   // the bits of something that is not a float: left alone
        Words w = module(0x80000000u, false, false);
        CHECK(!Apply(w, kFneg));
    }
    {   // nonan drops the 32-bit mode only; nocontr drops the decoration only
        Words w = module(0x80000000u, true, false);
        const std::size_t n = w.size();
        CHECK(Apply(w, kNoNan));
        CHECK(w.size() == n - 4);
        CHECK(find(w, ExecMode, 7) != 0);   // (the OriginUpperLeft mode of the same entry stays)
        CHECK(Apply(w, kNoContr));
        CHECK(w.size() == n - 4 - 3);
        CHECK(!Apply(w, kNoContr | kNoNan));
        CHECK(!Apply(w, 0));
    }
    {   // a truncated module is untouched
        Words w = module(0x80000000u, true, false);
        w.back() = (5u << 16) | FnEnd;   // (a word count that runs past the end)
        const Words keep = w;
        Apply(w, kNoNan | kNoContr);
        CHECK(w == keep);
    }
    if (bad) { std::printf("%d failed\n", bad); return 1; }
    std::printf("ok\n");
    return 0;
}
