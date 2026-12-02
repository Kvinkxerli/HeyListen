// (HeyListen, stream SHADERQ) Run-time polish of a translated module, just before the driver gets it. Pure: tests/test_spirv_polish.cpp.
//
// The translator's output is the guest program one to one. Four places where the SPIR-V costs the GPU something the original did not
// (shader-gpu-cost.md), each one rewritten here so an A/B needs no new translation: the polish is applied to a module as it is made
// for the driver, whether it was just translated or read back from the program cache, so the cache keeps what the translator made.
//
// RX_VK_POLISH=<names, comma separated> (default: none; a name under RX_VK_POLISH is not in the program cache's stamp, the pipeline
// ledger's fingerprint carries the mask instead):
//   fneg     a negation the guest made on the register bits (OpBitcast u32 of a float, OpBitwiseXor with 0x80000000, OpBitcast to a
//            float) is an OpFNegate of the first float. Same value, bit for bit (a NaN's sign flips in both); a negation is a free
//            source modifier of the GPU's FADD/FMUL/FFMA only when the compiler sees it as one. The xor and the bitcasts stay and die
//   fneg2    as fneg, and also where the bits did not come from a float in the same function (a constant-buffer word read as u32,
//            a phi, a function parameter): the module gets one more OpBitcast f32 of the xor's other operand, then the OpFNegate
//   emptyif  a selection whose body is empty becomes the selects of its phis (empty_if_select.h, for every module)
//   nonan    the modules' SignedZeroInfNanPreserve execution modes are dropped (a test of what the preserve costs: not exact for a guest
//            program that makes or reads a NaN or a signed zero)
//   nocontr  the NoContraction decorations are dropped, so the driver may fuse a multiply and an add (a test of the upper bound: results
//            may differ in the last bit; not for shipping)
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>

#include "shader_recompiler/backend/spirv/empty_if_select.h"

namespace SpirvPolish {

enum : std::uint32_t { kFneg = 1, kEmptyIf = 2, kNoNan = 4, kNoContr = 8, kFneg2 = 16 };

/// The mask of the names in a switch's text ("fneg,emptyif"; unknown names are ignored; "all" is the first two)
inline std::uint32_t Mask(const char* text) {
    if (!text || !*text) {
        return 0;
    }
    std::uint32_t mask = 0;
    const std::string s{text};
    std::size_t at = 0;
    while (at <= s.size()) {
        std::size_t end = s.find(',', at);
        if (end == std::string::npos) {
            end = s.size();
        }
        const std::string name = s.substr(at, end - at);
        if (name == "fneg") mask |= kFneg;
        else if (name == "emptyif") mask |= kEmptyIf;
        else if (name == "nonan") mask |= kNoNan;
        else if (name == "nocontr") mask |= kNoContr;
        else if (name == "fneg2") mask |= kFneg2;
        else if (name == "all") mask |= kFneg | kEmptyIf;
        at = end + 1;
    }
    return mask;
}

/// The mask of RX_VK_POLISH, read once
inline std::uint32_t EnvMask() {
    static const std::uint32_t mask = Mask(std::getenv("RX_VK_POLISH"));
    return mask;
}

namespace detail {
constexpr std::uint32_t kOpExecutionMode = 16, kOpDecorate = 71, kOpTypeInt = 21, kOpTypeFloat = 22, kOpConstant = 43, kOpBitcast = 124,
                        kOpFNegate = 127, kOpBitwiseXor = 198, kOpFunction = 54;
constexpr std::uint32_t kModeSignedZeroInfNanPreserve = 4461, kDecorationNoContraction = 42;

/// Does the instruction carry a result type and a result id as its first two operands (the ids this reads the type of)
inline bool Typed(std::uint32_t op) {
    return op == 4 || op == 12 || (op >= 43 && op <= 52) || op == 54 || op == 55 || op == 57 || op == 59 || op == 61 || op == 65 ||
           op == 66 || op == 67 || op == 68 || (op >= 79 && op <= 84) || (op >= 86 && op <= 107) || (op >= 109 && op <= 212) ||
           op == 245;
}
}  // namespace detail

/// Drops the instructions the predicate names (it gets an instruction's words and their count) from a module; returns how many. A
/// module this does not know (a word count that runs past the end) is left as it was
template <class Pred>
inline std::size_t Erase(std::vector<std::uint32_t>& code, Pred drop) {
    std::vector<std::uint32_t> out(code.begin(), code.begin() + 5);
    out.reserve(code.size());
    std::size_t removed = 0;
    for (std::size_t i = 5; i < code.size();) {
        const std::uint32_t size = code[i] >> 16;
        if (size == 0 || i + size > code.size()) {
            return 0;
        }
        if (drop(code.data() + i, size)) {
            removed++;
        } else {
            out.insert(out.end(), code.begin() + i, code.begin() + i + size);
        }
        i += size;
    }
    if (removed) {
        code.swap(out);
    }
    return removed;
}

/// fneg: rewrites each `OpBitcast f32 (OpBitwiseXor (OpBitcast u32 f) 0x80000000)` as `OpFNegate f32 f`, in place (both are four words)
inline std::size_t FoldNegations(std::vector<std::uint32_t>& code) {
    using namespace detail;
    if (code.size() < 6) {
        return 0;
    }
    std::uint32_t f32 = 0, u32 = 0;
    std::unordered_map<std::uint32_t, std::uint32_t> constant;       // (u32 constant id -> value)
    std::unordered_map<std::uint32_t, std::uint32_t> type_of;        // (value id -> its type id)
    std::unordered_map<std::uint32_t, std::uint32_t> float_of_bits;  // (id of OpBitcast u32 f -> f)
    std::unordered_map<std::uint32_t, std::uint32_t> negated_bits;   // (id of the xor -> f)
    std::size_t rewritten = 0;
    for (std::size_t i = 5; i < code.size();) {
        const std::uint32_t size = code[i] >> 16, op = code[i] & 0xFFFFu;
        if (size == 0 || i + size > code.size()) {
            return rewritten;
        }
        const std::uint32_t* w = code.data() + i;
        if (op == kOpTypeFloat && size == 3 && w[2] == 32) f32 = w[1];
        if (op == kOpTypeInt && size == 4 && w[2] == 32 && w[3] == 0) u32 = w[1];
        if (op == kOpConstant && size == 4 && w[1] == u32 && u32) constant[w[2]] = w[3];
        if (Typed(op) && size >= 3) {
            type_of[w[2]] = w[1];
        }
        if (op == kOpBitcast && size == 4) {
            const std::uint32_t result_type = w[1], result = w[2], operand = w[3];
            if (result_type == u32 && u32 && f32) {
                const auto t = type_of.find(operand);
                if (t != type_of.end() && t->second == f32) float_of_bits[result] = operand;
            } else if (result_type == f32 && f32) {
                const auto n = negated_bits.find(operand);
                if (n != negated_bits.end()) {
                    code[i] = (4u << 16) | kOpFNegate;   // (result type and id stay; the operand is the float)
                    code[i + 3] = n->second;
                    rewritten++;
                }
            }
        } else if (op == kOpBitwiseXor && size == 5 && w[1] == u32 && u32) {
            for (int side = 0; side < 2; side++) {
                const std::uint32_t a = w[3 + side], b = w[4 - side];
                const auto c = constant.find(b);
                const auto f = float_of_bits.find(a);
                if (c != constant.end() && c->second == 0x80000000u && f != float_of_bits.end()) {
                    negated_bits[w[2]] = f->second;
                    break;
                }
            }
        }
        i += size;
    }
    return rewritten;
}

/// fneg2: every `OpBitcast f32 (OpBitwiseXor x 0x80000000)` (x any u32 value) becomes `OpBitcast f32 x` and `OpFNegate` of it, or, where x is
/// the bits of a float, the OpFNegate of that float in place. The module grows by one four-word instruction a negation of the first kind
inline std::size_t FoldNegationsAny(std::vector<std::uint32_t>& code) {
    using namespace detail;
    if (code.size() < 6) {
        return 0;
    }
    std::uint32_t f32 = 0, u32 = 0;
    std::unordered_map<std::uint32_t, std::uint32_t> constant;
    std::unordered_map<std::uint32_t, std::uint32_t> type_of;
    std::unordered_map<std::uint32_t, std::uint32_t> float_of_bits;
    std::unordered_map<std::uint32_t, std::uint32_t> negated_bits;   // (id of the xor -> the other operand, a u32)
    std::vector<std::uint32_t> out(code.begin(), code.begin() + 5);
    out.reserve(code.size() + code.size() / 16);
    std::uint32_t bound = code[3];
    std::size_t rewritten = 0;
    for (std::size_t i = 5; i < code.size();) {
        const std::uint32_t size = code[i] >> 16, op = code[i] & 0xFFFFu;
        if (size == 0 || i + size > code.size()) {
            return 0;
        }
        const std::uint32_t* w = code.data() + i;
        bool copied = false;
        if (op == kOpTypeFloat && size == 3 && w[2] == 32) f32 = w[1];
        if (op == kOpTypeInt && size == 4 && w[2] == 32 && w[3] == 0) u32 = w[1];
        if (op == kOpConstant && size == 4 && w[1] == u32 && u32) constant[w[2]] = w[3];
        if (Typed(op) && size >= 3) {
            type_of[w[2]] = w[1];
        }
        if (op == kOpBitcast && size == 4) {
            const std::uint32_t result_type = w[1], result = w[2], operand = w[3];
            if (result_type == u32 && u32 && f32) {
                const auto t = type_of.find(operand);
                if (t != type_of.end() && t->second == f32) float_of_bits[result] = operand;
            } else if (result_type == f32 && f32) {
                const auto n = negated_bits.find(operand);
                if (n != negated_bits.end()) {
                    const auto f = float_of_bits.find(n->second);
                    std::uint32_t source = 0;
                    if (f != float_of_bits.end()) {
                        source = f->second;
                    } else {
                        source = bound++;
                        out.push_back((4u << 16) | kOpBitcast), out.push_back(f32), out.push_back(source), out.push_back(n->second);
                    }
                    out.push_back((4u << 16) | kOpFNegate), out.push_back(f32), out.push_back(result), out.push_back(source);
                    rewritten++;
                    copied = true;
                }
            }
        } else if (op == kOpBitwiseXor && size == 5 && w[1] == u32 && u32) {
            for (int side = 0; side < 2; side++) {
                const std::uint32_t a = w[3 + side], b = w[4 - side];
                const auto c = constant.find(b);
                if (c != constant.end() && c->second == 0x80000000u) {
                    negated_bits[w[2]] = a;
                    break;
                }
            }
        }
        if (!copied) out.insert(out.end(), code.begin() + i, code.begin() + i + size);
        i += size;
    }
    if (rewritten) {
        out[3] = bound;
        code.swap(out);
    }
    return rewritten;
}

/// Applies the mask's polish to a module; returns true when the module changed. `code` is untouched when nothing applies
inline bool Apply(std::vector<std::uint32_t>& code, std::uint32_t mask) {
    using namespace detail;
    if (!mask || code.size() < 6) {
        return false;
    }
    std::size_t changed = 0;
    if (mask & kFneg2) changed += FoldNegationsAny(code);
    else if (mask & kFneg) changed += FoldNegations(code);
    if (mask & kEmptyIf) changed += Shader::Backend::SPIRV::SelectEmptyIfs(code);
    if (mask & kNoNan) {
        changed += Erase(code, [](const std::uint32_t* w, std::uint32_t size) {
            return (w[0] & 0xFFFFu) == kOpExecutionMode && size >= 3 && w[2] == kModeSignedZeroInfNanPreserve;
        });
    }
    if (mask & kNoContr) {
        changed += Erase(code, [](const std::uint32_t* w, std::uint32_t size) {
            return (w[0] & 0xFFFFu) == kOpDecorate && size == 3 && w[2] == kDecorationNoContraction;
        });
    }
    return changed != 0;
}

}  // namespace SpirvPolish
