// NVN2 programs to SPIR-V with Eden's shader recompiler (gpu/vk/eden). A stage's package is its control section
// (guest memory, 0xd8 bytes: magic 0x98761234, code length +0x38, c1 constants +0x40..+0x44, stage +0x56, workgroup
// size +0x58) and its code area (GPU memory: a graphics stage's 128-byte header, then the Ampere instructions, then
// the c1 constants). The instructions are lowered to Maxwell (frontend/ampere) and translated like any Maxwell
// program, its questions answered from the NVN state: c0 / c2 from the driver banks, c1 from the code area, user
// uniform buffers (c3-c18: slots 0-15) from guest memory, texture types from the registered textures. As the WebGPU
// renderer's gpu/render/rx_shader.cpp does for suyu's recompiler, whose comments say more.
//
// A program's stages are emitted with one Backend::Bindings, so their descriptors share one set in Eden's order
// (per stage: uniform buffers, storage buffers, texture buffers, image buffers, textures, images), which
// vk_pipeline.cpp lays out from the stages' Info the same way.
#ifndef _WIN32
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#endif
#include <io.h>
#include <algorithm>
#include <cctype>
#include <chrono>
#include <stdexcept>
#include <cstdio>
#include <functional>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_set>
#include <unordered_map>
#include <vector>

#include "shader_recompiler/backend/spirv/mma_layout.h"
#include "shader_recompiler/ir_opt/oot_visual_workaround.h"
#include "shader_recompiler/ir_opt/pseudo_fold.h"
#include "shader_recompiler/ir_opt/passes.h"
#include "shader_recompiler/ir_opt/scene_tonemap_pass.h"   // (HeyListen: PsychoV35, after Longshot ddb156df / 79a34381)
#include "shader_recompiler/ir_opt/output_encode_pass.h"
#include "shader_recompiler/backend/bindings.h"
#include "shader_recompiler/backend/spirv/emit_spirv.h"
#include "shader_recompiler/environment.h"
#include "shader_recompiler/exception.h"
#include "shader_recompiler/frontend/ampere/lower_to_maxwell.h"
#include "shader_recompiler/frontend/ampere/program_address_map.h"
#include "shader_recompiler/frontend/ampere/program_capture.h"
#include "shader_recompiler/frontend/ir/program.h"
#include "shader_recompiler/frontend/maxwell/control_flow.h"
#include "shader_recompiler/frontend/maxwell/translate_program.h"
#include "shader_recompiler/host_translate_info.h"
#include "shader_recompiler/object_pool.h"
#include "shader_recompiler/profile.h"
#include "shader_recompiler/program_header.h"
#include "shader_recompiler/runtime_info.h"

#include "prog_memo.h"   // (HL_PROG_MEMO)
#include "spirv_polish.h"   // (SHADERQ: RX_VK_POLISH, run-time polish of the modules the driver gets)
#include "vk_paths.h"
#include "zstd.h"   // (third_party/zstd: the program cache's records are kept compressed)
#include "shader_recompiler/backend/spirv/guest_page_fast32.h"
#include "vk_internal.h"
#include "vk_jobs.h"
#include "vk_draw.h"
#include "vk_menu.h"   // (scene_tonemap_on: the HDR tone mapper row)
#include "flat_map.h"

// (EvilOOT, RX_VK_PTR_DIAG) the pointer pass's counts for this thread's translations
// (global_memory_to_storage_buffer_pass.cpp, declared by hand so no Eden header changes)
namespace Shader::Optimization {
struct PointerDiag {
    uint32_t tracked, fallback, fallback_table, mixed, split, fallback_split;
};
extern thread_local PointerDiag g_pointer_diag;
// (collect_shader_info_pass.cpp: NVN2 compute's storage buffer table for the program translated on this thread, and
// where its c0 layout ends: a pointer table at 0x880 when it ends before)
extern thread_local uint32_t g_nvn2_compute_ssbo_base;
extern thread_local uint32_t g_nvn2_compute_ssbo_count;
extern thread_local uint32_t g_nvn2_compute_layout_end;
extern thread_local bool g_nvn2_miss_log_this;
extern thread_local bool g_all_global_this;
extern thread_local bool g_gm_port_this;
}
namespace mkwvk {
struct NvnState;
uint32_t compute_ssbo_table(const NvnState& s, uint32_t* count, uint32_t* layout_end);   // (vk_bank.cpp)
bool seed_cs_buffer_word(uint32_t offset);   // (vk_bank.cpp)
bool key_listed(const char* hex, const char* var);   // (below)
}
namespace {
bool ptr_diag_on() {
    static const bool on = getenv("RX_VK_PTR_DIAG") && atoi(getenv("RX_VK_PTR_DIAG")) != 0;
    return on;
}
void ptr_diag_reset() { Shader::Optimization::g_pointer_diag = {}; }
/// One line a program whose global memory accesses are not all plain constant buffer pointers
void ptr_diag_log(uint64_t key, const char* kind) {
    if (!ptr_diag_on()) return;
    const auto& d = Shader::Optimization::g_pointer_diag;
    if (!d.fallback && !d.mixed && !d.split) return;
    mkwvk::logf("vk: pointers %s %016llx: %u bound (%u with memory in the address, %u SPLIT), %u run-time search (%u through a table, "
         "%u split)",
         kind, (unsigned long long)key, d.tracked, d.mixed, d.split, d.fallback, d.fallback_table, d.fallback_split);
}
} // namespace
#include "vk_shader.h"

namespace mkwvk {
namespace {

constexpr uint32_t kControlMagic = 0x98761234;
constexpr uint32_t kControlSize = 0xd8;
constexpr uint32_t kAmpereHeader = 128;

uint64_t hash_bytes(const void* p, size_t n, uint64_t h = 0xcbf29ce484222325ull) {
    const uint8_t* b = (const uint8_t*)p;
    for (size_t i = 0; i < n; i++) h = (h ^ b[i]) * 0x100000001b3ull;
    return h;
}

/// A stage's package, read from guest memory and lowered to Maxwell
struct Code {
    int stage = -1;   // NVN stage: 0 vertex, 1 fragment, 5 compute
    uint64_t key = 0;
    std::vector<uint64_t> code;   // header (0x50 bytes, zeros for compute), Maxwell instructions, native address map
    std::vector<uint8_t> c1;
    uint32_t local[3]{};
    uint32_t shared_memory = 0;   // compute: bytes from the NVN2 control section (+0x64; klimovich008's PR 91)
    // compute: local memory, bytes a thread, from the control section (+0x68; +0x50 is the same times 32, a warp's). It was never
    // read: a compute program that spills (LDL/STL) had no local array, and the SPIR-V back end aborted the game at its first local
    // access, in the start-up's preparation once such programs lowered (#427's port). Ported from Hookshot a0838250 / f58c6c0e
    uint32_t local_memory = 0;
    uint32_t texture_bound = ~0u;   // the bank native TEX instructions name (~0: none; TEXS take the stage's own)
    bool isbe = false;              // an NVN2 task (stage 6) or mesh (stage 7) program: it writes the internal stage buffer
    // (task / mesh: control section +0x58 threads 15:0, payload bytes 31:16; +0x60 max primitives 15:0, max vertices
    // 31:16; +0x5f the output topology, 1 points, 3 triangles)
    uint32_t mesh_threads = 0, payload_bytes = 0, max_vertices = 0, max_primitives = 0, topology = 0;
    bool header_only = false;       // a graphics header and no code (NVN2's per-primitive output map of a mesh program)
    // (HeyListen, after Longshot ddb156df) a fragment stage with the game's tone map fit's five constants in its code: a scene
    // mapping program, which PsychoV35 may take (scene_tonemap_for)
    bool scene_fit = false;
    // (after Longshot 79a34381) a fragment stage with PQ's constants and its 1e-4 in its code: the HDR10 output encoder, which
    // PsychoV35's output encoder may take (output_encode_pass.h)
    bool pq_fit = false;
    uint8_t sph[sizeof(Shader::ProgramHeader)]{};
    bool ok = false;
};

/// Whether this is a control section, and how much code it says there is
bool control_end(const uint8_t* ctl, uint32_t* end_out) {
    uint32_t magic, len, c1o, end;
    uint16_t st;
    std::memcpy(&magic, ctl, 4);
    std::memcpy(&len, ctl + 0x38, 4);
    std::memcpy(&c1o, ctl + 0x40, 4);
    std::memcpy(&end, ctl + 0x44, 4);
    std::memcpy(&st, ctl + 0x56, 2);
    if (magic != kControlMagic || !len || end > (16u << 20) || c1o > end || len > end || st > 7) return false;
    return *end_out = end, true;
}
uint64_t code_key(const uint8_t* ctl, const uint8_t* area, uint32_t end) {
    return hash_bytes(area, end, hash_bytes(ctl, kControlSize));
}
Code parse_code(const uint8_t* ctl, const std::vector<uint8_t>& area);

Code read_code(const nvn_stage_data& sd) {
    uint8_t ctl[kControlSize];
    uint32_t end = 0;
    if (!sd.control || !sd.data || !host->gpu_read(sd.control, ctl, sizeof ctl) || !control_end(ctl, &end)) return Code{};
    std::vector<uint8_t> area(end);
    if (!host->gpu_read(sd.data, area.data(), end)) return Code{};
    if (const char* dir = getenv("RX_VK_DUMP_STAGES")) {   // (hookshot, RX_VK_DUMP_STAGES=<folder>: control and code as the game has them)
        char path[512];
        snprintf(path, sizeof path, "%s/%016llx.bin", dir, (unsigned long long)code_key(ctl, area.data(), end));
        if (FILE* f = fopen(path, "wb")) fwrite(ctl, 1, sizeof ctl, f), fwrite(area.data(), 1, end, f), fclose(f);
    }
    return parse_code(ctl, area);
}

/// A control section and its code, from the game's memory or the archives (the seed)
Code parse_code(const uint8_t* ctl, const std::vector<uint8_t>& area) {
    Code c;
    uint32_t len, c1o;
    const uint32_t end = (uint32_t)area.size();
    uint16_t st;
    std::memcpy(&len, ctl + 0x38, 4);
    std::memcpy(&c1o, ctl + 0x40, 4);
    std::memcpy(&st, ctl + 0x56, 2);
    c.key = code_key(ctl, area.data(), end);
    c.stage = st;
    if (st == 1) {
        static constexpr float kFit[] = {2.51f, 0.03f, 2.43f, 0.59f, 0.14f};
        c.scene_fit = true;
        for (const float f : kFit) {
            uint8_t bits[4];
            std::memcpy(bits, &f, 4);
            c.scene_fit = c.scene_fit && std::search(area.begin(), area.end(), bits, bits + 4) != area.end();
        }
        static constexpr float kPq[] = {0.1593017578125f, 78.84375f, 0.8359375f, 18.8515625f, 18.6875f, 1e-4f};
        c.pq_fit = !c.scene_fit;
        for (const float f : kPq) {
            uint8_t bits[4];
            std::memcpy(bits, &f, 4);
            c.pq_fit = c.pq_fit && std::search(area.begin(), area.end(), bits, bits + 4) != area.end();
        }
    }
    if (st == 6 || st == 7) {
        uint32_t w58, w60;
        std::memcpy(&w58, ctl + 0x58, 4), std::memcpy(&w60, ctl + 0x60, 4);
        c.isbe = true;
        c.mesh_threads = w58 & 0xFFFF, c.payload_bytes = w58 >> 16;
        c.max_primitives = w60 & 0xFFFF, c.max_vertices = w60 >> 16;
        c.topology = ctl[0x5f];
    }
    const bool graphics = st != 5;
    const uint32_t hdr = graphics ? kAmpereHeader : 0;
    if (graphics) std::memcpy(c.sph, area.data(), std::min<size_t>(sizeof c.sph, area.size()));
    if (graphics && len <= hdr + 16) {   // (a header alone)
        c.header_only = true;
        c.ok = true;
        return c;
    }
    using Shader::Ampere::Instruction;
    std::vector<Instruction> native;
    Shader::Ampere::ProgramCaptureState capture;
    // (ported from Longshot 609889f2, #427) A word the capture reads as a branch that would leave every program (to before its start,
    // between two instructions, or past the largest program, 16 MiB: program_address_map.h) is no instruction of this one. The
    // capture's end rules are narrower than the lowering's (a loop left only by predicated EXITs, a library function that ends the
    // shader), so it can read on past the program's end into what follows it there. The program ends before that word: the lowering,
    // which takes a program only to its own end with every branch inside it, says whether it does, and only if it does not is the
    // program left out (logged below, naming the word)
    uint32_t outside = ~0u;   // (that word's instruction number)
    for (uint32_t i = 0; hdr + (i + 1) * sizeof(Instruction) <= len; i++) {
        Instruction& insn = native.emplace_back();
        std::memcpy(&insn, area.data() + hdr + i * sizeof(Instruction), sizeof insn);
        const auto r = capture.Observe(insn, i);
        if (r == Shader::Ampere::ProgramCaptureState::Result::InvalidTarget) {
            native.pop_back();
            outside = i;
            break;
        }
        if (r == Shader::Ampere::ProgramCaptureState::Result::Complete) break;
    }
    {   // (hookshot, for bisecting a bad translation) RX_VK_REJECT_STAGES=<n,...> (NVN stages) and RX_VK_REJECT_KEYS=
        // <hex prefix,...>: those programs are taken as untranslatable, as a lowering failure leaves them
        static const std::string stages = getenv("RX_VK_REJECT_STAGES") ? getenv("RX_VK_REJECT_STAGES") : "";
        // (none by default: OoT's mesh program 32423793502c71e7 stayed out while it lost the device; it no longer does)
        static const std::string keys = getenv("RX_VK_REJECT_KEYS") && strcmp(getenv("RX_VK_REJECT_KEYS"), "-") ? getenv("RX_VK_REJECT_KEYS") : "";
        bool reject = false;
        for (size_t at = 0; !reject && at < stages.size();) {
            const size_t e = stages.find(',', at);
            const std::string t = stages.substr(at, e == std::string::npos ? std::string::npos : e - at);
            reject = !t.empty() && (unsigned)atoi(t.c_str()) == st;
            at = e == std::string::npos ? stages.size() : e + 1;
        }
        char hex[24];
        snprintf(hex, sizeof hex, "%016llx", (unsigned long long)c.key);
        for (size_t at = 0; !reject && at < keys.size();) {
            const size_t e = keys.find(',', at);
            const std::string t = keys.substr(at, e == std::string::npos ? std::string::npos : e - at);
            reject = !t.empty() && !strncmp(hex, t.c_str(), t.size());
            at = e == std::string::npos ? keys.size() : e + 1;
        }
        if (reject) return c;
    }
    // (compute only: the host's cooperative matrices are, vk_coopmat.cpp)
    // (hookshot) and only for the programs in RX_VK_NATIVE_MMA_KEYS (key prefixes, default the gameplay TAAU network,
    // whose output vk_draw.cpp's stand-in replaces; "all": every one). The others take the exact expansion: with the
    // cooperative matrices the movie upscaler lost its blue (the title's clip yellow) though the device's fragment
    // layout passes vk_coopmat.cpp's multiply; exact, its colours are right at the same frame rate
    // (default "all": a program left off it is expanded only with EDEN_NX2_TENSOR set, and is otherwise not lowered
    // at all; the per-key default dropped OoT's other gameplay networks, e409733c and others)
    static const std::string native_keys = getenv("RX_VK_NATIVE_MMA_KEYS") ? getenv("RX_VK_NATIVE_MMA_KEYS") : "all";
    bool native_key = native_keys == "all";
    {
        char hex[24];
        snprintf(hex, sizeof hex, "%016llx", (unsigned long long)c.key);
        for (size_t at = 0; !native_key && at < native_keys.size();) {
            const size_t e = native_keys.find(',', at);
            const std::string t = native_keys.substr(at, e == std::string::npos ? std::string::npos : e - at);
            native_key = !t.empty() && !strncmp(hex, t.c_str(), t.size());
            at = e == std::string::npos ? native_keys.size() : e + 1;
        }
    }
    Shader::Ampere::native_matrix_multiply = dev.native_mma && !graphics && native_key;
    const auto lowered = Shader::Ampere::LowerToMaxwell(native);
    if (lowered && lowered.register_map_words) {   // (hookshot) which programs run with extended registers
        static std::atomic<int> logged{0};
        if (logged++ < 64)
            logf("vk: NVN2 program %016llx (stage %u) lowered with extended registers (%u REGMAP words)",
                 (unsigned long long)c.key, st, lowered.register_map_words);
    }
    if (const char* want = getenv("RX_VK_DUMP_NATIVE")) {   // (hookshot) <key prefix,...>: native code of those programs
        char hex[24];
        snprintf(hex, sizeof hex, "%016llx", (unsigned long long)c.key);
        for (const char* q = want; *q;) {
            const char* e = q;
            while (*e && *e != ',') e++;
            if (e > q && !strncmp(hex, q, (size_t)(e - q))) {
                char path[64];
                snprintf(path, sizeof path, "native_%u_%s.bin", st, hex);
                if (FILE* f = fopen(path, "wb")) {
                    fwrite(native.data(), sizeof(Instruction), native.size(), f);
                    fclose(f);
                }
            }
            q = *e ? e + 1 : e;
        }
    }
    if (!lowered) {   // (hookshot: each program once, up to 400, with the native opcode it stopped at)
        static std::mutex mu;
        static std::unordered_set<uint64_t> seen;
        std::lock_guard lk(mu);
        if (seen.size() < 400 && seen.insert(c.key).second) {
            const uint32_t at = lowered.error_offset / (uint32_t)sizeof(Instruction);
            const uint32_t op = at < native.size() ? (uint32_t)native[at].Bits(0, 12) : 0xFFFFFFFFu;
            if (outside != ~0u)   // (the code before the word the capture stopped at does not lower: left out for that word, as before)
                logf("vk: NVN2 program %016llx (stage %u): the branch at instruction %u (+%#x) goes outside the program (%#x code bytes), and "
                     "the code before it does not lower", (unsigned long long)c.key, st, outside,
                     (unsigned)(outside * sizeof(Instruction)), len - hdr);
            logf("vk: NVN2 program %016llx (stage %u) does not lower at +%#x: %s (native op %#x, %08x %08x %08x %08x)", (unsigned long long)c.key,
                 st, lowered.error_offset, std::string(lowered.error).c_str(), op, at < native.size() ? native[at].words[0] : 0,
                 at < native.size() ? native[at].words[1] : 0, at < native.size() ? native[at].words[2] : 0, at < native.size() ? native[at].words[3] : 0);
            // (RX_VK_DUMP_FAILED=<folder>: the native code, for nx2/lowering tests: <stage>_<key>.bin, 16-byte words)
            if (const char* dir = getenv("RX_VK_DUMP_FAILED")) {
                char path[512];
                snprintf(path, sizeof path, "%s/%u_%016llx.bin", dir, st, (unsigned long long)c.key);
                if (FILE* f = fopen(path, "wb")) {
                    fwrite(native.data(), sizeof(Instruction), native.size(), f);
                    fclose(f);
                }
            }
        }
        return c;
    }
    if (outside != ~0u) {   // (each program once, up to 64: it ended before the word the capture stopped at)
        static std::mutex mu;
        static std::unordered_set<uint64_t> seen;
        std::lock_guard lk(mu);
        if (seen.size() < 64 && seen.insert(c.key).second)
            logf("vk: NVN2 program %016llx (stage %u) ends at +%#x, before the word at +%#x that would branch outside it (%#x code bytes)",
                 (unsigned long long)c.key, st, lowered.source_size, (unsigned)(outside * sizeof(Instruction)), len - hdr);
    }
    c.texture_bound = lowered.required_texture_buffer;
    c.code.assign(sizeof(Shader::ProgramHeader) / 8, 0);
    if (graphics) std::memcpy(c.code.data(), area.data(), sizeof(Shader::ProgramHeader));
    for (const uint64_t instruction : lowered.instructions) {
        if (c.code.size() * 8 % 32 == 0) c.code.push_back(0);   // (the Maxwell scheduling word)
        c.code.push_back(instruction);
    }
    c.code.push_back(0);
    Shader::Ampere::AppendNativeAddressMap(c.code, lowered.source_instruction_offsets);
    c.c1.assign(area.begin() + c1o, area.end());
    if (!graphics) {
        std::memcpy(c.local, ctl + 0x58, 12);
        std::memcpy(&c.shared_memory, ctl + 0x64, 4);
        std::memcpy(&c.local_memory, ctl + 0x68, 4);
        uint32_t warp_local = 0;   // (+0x50: the same times 32, a warp's; a size that does not match it is not trusted)
        std::memcpy(&warp_local, ctl + 0x50, 4);
        if (c.local_memory && (uint64_t{c.local_memory} * 32 != warp_local || c.local_memory > (64u << 10))) {
            static std::atomic<int> told{0};
            if (told++ < 8)
                logf("vk: compute program %016llx: local memory %#x a thread, %#x a warp: not used", (unsigned long long)c.key,
                     c.local_memory, warp_local);
            c.local_memory = 0;
        }
    }
    c.ok = true;
    return c;
}

Shader::TextureType texture_type(int target) {
    switch (target) {
    case NVN_TEXTURE_TARGET_1D: return Shader::TextureType::Color1D;
    case NVN_TEXTURE_TARGET_3D: return Shader::TextureType::Color3D;
    case NVN_TEXTURE_TARGET_1D_ARRAY: return Shader::TextureType::ColorArray1D;
    case NVN_TEXTURE_TARGET_2D_ARRAY: case NVN_TEXTURE_TARGET_2D_MULTISAMPLE_ARRAY: return Shader::TextureType::ColorArray2D;
    case NVN_TEXTURE_TARGET_RECTANGLE: return Shader::TextureType::Color2DRect;
    case NVN_TEXTURE_TARGET_CUBEMAP: return Shader::TextureType::ColorCube;
    case NVN_TEXTURE_TARGET_CUBEMAP_ARRAY: return Shader::TextureType::ColorArrayCube;
    case NVN_TEXTURE_TARGET_BUFFER: return Shader::TextureType::Buffer;
    default: return Shader::TextureType::Color2D;
    }
}

} // namespace

Shader::TextureType handle_texture_type(uint32_t handle) {
    nvn_tex t;
    nvn_view v;
    bool has_view = false;
    if (!handle || !texture_of((int)(handle & 0xFFFFF), &t, &v, &has_view)) return Shader::TextureType::Color2D;
    return texture_type(has_view && v.set_target ? v.target : t.d.target);
}

/// Whether the translated shaders keep the game's 16-bit floats: where the device has shaderFloat16. A module that declares the
/// Float16 capability without it is invalid (VUID-VkShaderModuleCreateInfo-pCode-08740) and what such a driver does with it is
/// undefined: the profile said every device had them (GTX 10xx, Polaris RX 400/500: Hookshot issues 1 and 67). Without them the
/// translator lowers the f16 math to 32 bits (host_info) and the cooperative-matrix networks, f16 by nature, are left out: their
/// stand-ins draw the upscale (vk_draw.cpp). RX_VK_NO_F16=1: off whatever the device has; RX_VK_F16=1: on whatever it has (a test)
bool float16_shaders() {
    static const bool on = [] {
        const bool has = dev.vk12.shaderFloat16 != VK_FALSE;
        const char* off_env = getenv("RX_VK_NO_F16");
        const char* on_env = getenv("RX_VK_F16");
        if (off_env && *off_env && *off_env != '0') {
            logf("vk: shaders: 16-bit floats lowered to 32 bits, networks left out (RX_VK_NO_F16; the device %s shaderFloat16)",
                 has ? "has" : "lacks");
            return false;
        }
        if (on_env && *on_env && *on_env != '0') {
            logf("vk: shaders: 16-bit floats kept (RX_VK_F16=1; the device %s shaderFloat16)", has ? "has" : "lacks");
            return true;
        }
        if (has) logf("vk: shaders: 16-bit floats kept (shaderFloat16)");
        else logf("vk: shaders: 16-bit floats lowered to 32 bits, networks left out (the device has no shaderFloat16)");
        return has;
    }();
    return on;
}

namespace {

bool handle_is_integer(uint32_t handle) {
    nvn_tex t;
    nvn_view v;
    bool has_view = false;
    if (!handle || !texture_of((int)(handle & 0xFFFFF), &t, &v, &has_view)) return false;
    const VkFormat f = vk_format(has_view && v.set_format ? v.format : t.d.format).format;
    switch (f) {
    case VK_FORMAT_R8_UINT: case VK_FORMAT_R8_SINT: case VK_FORMAT_R8G8_UINT: case VK_FORMAT_R8G8_SINT:
    case VK_FORMAT_R8G8B8A8_UINT: case VK_FORMAT_R8G8B8A8_SINT: case VK_FORMAT_R16_UINT: case VK_FORMAT_R16_SINT:
    case VK_FORMAT_R16G16_UINT: case VK_FORMAT_R16G16_SINT: case VK_FORMAT_R16G16B16A16_UINT:
    case VK_FORMAT_R16G16B16A16_SINT: case VK_FORMAT_R32_UINT: case VK_FORMAT_R32_SINT: case VK_FORMAT_R32G32_UINT:
    case VK_FORMAT_R32G32_SINT: case VK_FORMAT_R32G32B32A32_UINT: case VK_FORMAT_R32G32B32A32_SINT:
    case VK_FORMAT_A2B10G10R10_UINT_PACK32: case VK_FORMAT_S8_UINT: return true;
    default: return false;
    }
}

// (hookshot) A compute program's texture variants (seed_compute): translated with nothing bound, every texture question of a compute program
// is asked of handle 0, and which slot asks is not known. Under `forced`, c0's texture and image handles read as tokens of their
// slots, each question is noted once by its handle, and the answer wanted for it is given in place of an unbound slot's
struct Forced {
    uint32_t lo = 0, hi = 0;   // c0's texture and image handles (the program's layout)
    std::vector<std::pair<uint32_t, uint8_t>> asked;   // (handle, 0: its type / 1: whether its format is integer), in order
    std::map<std::pair<uint32_t, uint8_t>, uint8_t> want;
    uint8_t answer(uint32_t handle, uint8_t kind, uint8_t plain) {
        const std::pair<uint32_t, uint8_t> q{handle, kind};
        if (std::find(asked.begin(), asked.end(), q) == asked.end()) asked.push_back(q);
        const auto it = want.find(q);
        return it != want.end() ? it->second : plain;
    }
};
thread_local Forced* forced = nullptr;
thread_local std::vector<std::vector<uint32_t>>* seed_capture = nullptr;   // (the translation's SPIR-V, kept here and not on disk)

// (hookshot) The texture questions of a translation, in the order asked: noted in play (Program::questions), given back in that order
// when the pipeline state list makes the same variant before the game, with nothing bound to ask about
thread_local std::vector<uint8_t>* questions_out = nullptr;
thread_local const std::vector<uint8_t>* questions_in = nullptr;
thread_local size_t questions_at = 0;
uint8_t question_answer(uint8_t live) {
    if (questions_in) return questions_at < questions_in->size() ? (*questions_in)[questions_at++] : live;
    if (questions_out) questions_out->push_back(live);
    return live;
}
// (state record version 2) the constant buffer words found to be pointers, by Program::ptr_words: noted in play, given back to a variant
// the state list makes with nothing bound
thread_local std::vector<uint32_t>* ptr_out = nullptr;
thread_local const std::vector<uint32_t>* ptr_in = nullptr;
uint32_t ptr_word_pack(uint32_t stage, uint32_t index, uint32_t offset) { return (stage & 0xF) << 24 | (index & 0xFF) << 16 | (offset & 0xFFFF); }
struct QuestionsNoted {
    explicit QuestionsNoted(Program& p) {
        p.questions.clear();
        p.ptr_words.clear();
        if (questions_in) p.questions = *questions_in;
        else questions_out = &p.questions;
        if (ptr_in) p.ptr_words = *ptr_in;
        else ptr_out = &p.ptr_words;
    }
    ~QuestionsNoted() { questions_out = nullptr, ptr_out = nullptr; }
};
thread_local const std::vector<Program::Answer>* answers_in = nullptr;   // (and the variant's answers then)
// (version 2 of the pipeline state list: the answers' types in the order the translation lists its answers: the descriptors are its own)
thread_local const std::vector<uint8_t>* answers_order_in = nullptr;
thread_local bool answers_order_fit = true;   // (whether the translation had as many answers as the record)

class Env final : public Shader::Environment {
public:
    Env(const NvnState& state, const Code& c, Shader::Stage st) : s{state}, nvn{c} {
        stage = st;
        start_address = st == Shader::Stage::Compute ? static_cast<u32>(sizeof(Shader::ProgramHeader)) : 0;
        if (st != Shader::Stage::Compute) {
            std::memcpy(&sph, reinterpret_cast<const uint8_t*>(nvn.code.data()), sizeof sph);
            local_memory = static_cast<uint32_t>(sph.LocalMemorySize()) + sph.common3.shader_local_memory_crs_size;
        } else {
            local_memory = nvn.local_memory;   // (its control section's: a compute program has no header)
        }
        is_proprietary_driver = true;
    }
    uint64_t code_key() const { return nvn.key; }   // (the stage's code, RX_VK_FOLD_PSEUDO_ONLY / _SKIP name programs by it)
    u64 ReadInstruction(u32 address) override {
        return address / 8 < nvn.code.size() ? nvn.code[address / 8] : 0;
    }
    u32 TranslateProgramAddress(u32 address) const override {
        if (const auto t = Shader::Ampere::NativeProgramAddress(nvn.code, address)) return *t;
        throw Shader::RuntimeError("indirect branch to native address {:#x}, not in the program", address);
    }
    u32 ReadCbufValue(u32 index, u32 offset) override {
        if (index == 1) {
            uint32_t v = 0;
            if ((size_t)offset + 4 <= nvn.c1.size()) std::memcpy(&v, nvn.c1.data() + offset, 4);
            return v;
        }
        if (forced && index == 0 && nvn.stage == 5 && offset >= forced->lo && offset < forced->hi && !(offset & 7))
            return 0x8000 | offset;   // (a slot's token: nothing is bound in the seed)
        if (index == 0 || index == 2) return driver_bank_word(s, (int)index, nvn.stage, offset);
        if (index >= 3 && index < 3 + 16) {
            const nvn_p_bind_buf& u = s.ubo[nvn.stage][index - 3];
            uint32_t v = 0;
            if (u.addr && (uint64_t)offset + 4 <= (uint64_t)u.size) host->gpu_read(u.addr + offset, &v, 4);
            return v;
        }
        return 0;
    }
    Shader::TextureType ReadTextureType(u32 handle) override {
        texture_questions++;
        if (forced && handle) return (Shader::TextureType)forced->answer(handle, 0, (uint8_t)Shader::TextureType::Color2D);
        return static_cast<Shader::TextureType>(question_answer(static_cast<uint8_t>(handle_texture_type(handle))));
    }
    Shader::TexturePixelFormat ReadTexturePixelFormat(u32) override {
        return Shader::TexturePixelFormat{};   // (only for formatless image loads, which the device has)
    }
    bool IsTexturePixelFormatInteger(u32 handle) override {
        texture_questions++;
        if (forced && handle) return forced->answer(handle, 1, 0) != 0;
        return question_answer(handle_is_integer(handle) ? 1 : 0) != 0;
    }
    int texture_questions = 0;   // (the variant then depends on the bound textures: Program::answers)
    u32 ReadViewportTransformState() override {
        return 1;
    }
    u32 TextureBoundBuffer() const override {
        if (nvn.texture_bound != ~0u) return nvn.texture_bound;   // (as Eden's GraphicsEnvironment: TEX names it)
        return stage == Shader::Stage::Compute ? 0 : 2;   // (NVN2 compute: handles in c0)
    }
    u32 LocalMemorySize() const override {
        return local_memory;
    }
    u32 SharedMemorySize() const override {
        // (what the program declares, from the control section: 48 KB for every one was past an RX 9070 XT's 32 KB, and its
        // pipelines were invalid. klimovich008, Hookshot PR 91. RX_VK_SHARED_48K=1: as before)
        static const bool old = getenv("RX_VK_SHARED_48K") != nullptr;
        return old ? 48u << 10 : nvn.shared_memory;
    }
    std::array<u32, 3> WorkgroupSize() const override {
        return {std::max(1u, nvn.local[0]), std::max(1u, nvn.local[1]), std::max(1u, nvn.local[2])};
    }
    // NVN's draw macros put the draw's base vertex, base instance and draw index in the vertex stage's driver bank, at
    // 0x640, 0x644 and 0x648 (Eden's macro.cpp HLE: DrawIndexedInstanced and the indirect forms); a program reads
    // them there for gl_BaseVertex / gl_BaseInstance / gl_DrawID. They are Vulkan's BaseVertex, BaseInstance and
    // DrawIndex, right for indirect draws too. The bank had zeros there: MKW's terrain patches, which pass log2 of
    // their template grid as the base instance (4: 16 x 16, 3: 8 x 8), took a 1 x 1 grid, every vertex on a corner:
    // each patch two triangles, one of them often degenerate (the triangular holes in the far terrain).
    // (RX_VK_NO_DRAW_PARAMS=1: as before)
    bool HasHLEMacroState() const override {
        static const bool off = getenv("RX_VK_NO_DRAW_PARAMS") != nullptr;
        return !off && (stage == Shader::Stage::VertexA || stage == Shader::Stage::VertexB);
    }
    bool HasNativeInstructions() const override { return true; }   // (lowered NVN2 programs: Lichii's passes ask)
    bool IsNativeProgram() const override { return true; }   // (Fritchii's storage buffer pass asks: EDEN_NX2_GM_NATIVE=0 off)
    /// (Fritchii's storage buffer pass) whether the 8 bytes at c<index>+offset are a buffer's address now: in a memory pool
    /// the game made. A texture handle and a float next to it (0x10001c00a, c5+0x60 of OoT's mesh programs) are not; nor is
    /// anything in c1, the program's own constants. Answered once per word (the pass asks per access).
    bool IsCbufStorageBufferPointer(u32 index, u32 offset) override {
        if (index == 1) return false;
        // (#940: the seed's compute programs, before anything is bound: c0's buffer tables, as play has them)
        if (seed_cs_control && stage == Shader::Stage::Compute) return index == 0 && seed_cs_buffer_word(offset);
        const uint64_t key = (uint64_t)index << 32 | offset;
        if (const auto it = pointer_answers.find(key); it != pointer_answers.end()) return it->second;
        if (ptr_in) {   // (a state list variant: what play found, nothing being bound to ask)
            const uint32_t w = ptr_word_pack(nvn.stage, index, offset);
            const bool yes = std::find(ptr_in->begin(), ptr_in->end(), w) != ptr_in->end();
            pointer_answers.emplace(key, yes);
            return yes;
        }
        const uint64_t v = ReadCbufValue(index, offset) | (uint64_t)ReadCbufValue(index, offset + 4) << 32;
        // (4-byte aligned: a pointer the program reads words through. vk_bank.cpp's pointer table asks the same)
        const bool pointer = v && !(v & 3) && host->gpu_guest(v) && gpu_pool_end(v) > v;
        pointer_answers.emplace(key, pointer);
        {   // (RX_VK_CBUF_DIAG=2: each word asked, with the answer: whether play's translations and the state list's ask the same words)
            static const bool lvl2 = getenv("RX_VK_CBUF_DIAG") && atoi(getenv("RX_VK_CBUF_DIAG")) >= 2;
            static std::atomic<int> told{0};
            if (lvl2 && told++ < 3000)
                logf("vk: cbuf ptr ask: code %016llx stage %d c%u+%x -> %d (%s)", (unsigned long long)nvn.key, (int)nvn.stage, index, offset, pointer ? 1 : 0,
                     questions_in ? "list" : "play");
        }
        if (pointer && ptr_out) {
            const uint32_t w = ptr_word_pack(nvn.stage, index, offset);
            if (std::find(ptr_out->begin(), ptr_out->end(), w) == ptr_out->end()) ptr_out->push_back(w);
        }
        return pointer;
    }
    std::optional<Shader::ReplaceConstant> GetReplaceConstBuffer(u32 bank, u32 offset) override {
        if (bank != 0 || !HasHLEMacroState()) return std::nullopt;
        switch (offset) {
        case 0x640: return Shader::ReplaceConstant::BaseVertex;
        case 0x644: return Shader::ReplaceConstant::BaseInstance;
        case 0x648: return Shader::ReplaceConstant::DrawID;
        default: return std::nullopt;
        }
    }
    void Dump(u64, u64) override {}
    /// A task or mesh program's SET_MESH_SHADER_A / B and SET_MESH_INIT_SHADER, and (mesh) the header-only stage whose
    /// output map lists its per-primitive outputs (Eden's GraphicsEnvironment reads the pass-through geometry
    /// program's header for that)
    void set_mesh(const std::array<u32, 3>& registers, const uint8_t* primitive_sph) {
        mesh_registers = registers;
        if (primitive_sph) std::memcpy(&mesh_primitive_header, primitive_sph, sizeof mesh_primitive_header);
    }

private:
    const NvnState& s;
    const Code& nvn;
    uint32_t local_memory = 0;
    std::unordered_map<uint64_t, bool> pointer_answers;   // (IsCbufStorageBufferPointer's)
};

/// (Lichii bd0171f7) Handle tables as descriptor arrays: a texture handle the shader reads from a table at an index of its
/// own (OoT's clustered lights: each light's shadow map, read per pixel from the light table) becomes an array of the
/// table's first entries, which the shader indexes per pixel. Without them those samples took a constant word on their
/// path for the handle (the light table's address), bound no texture, and the lights' shadow tests read nothing: dark
/// and green blocks on Zora's Domain's ice and snow (https://git.magicbean.dev/MagicBeanDev/Longshot/issues/52,
/// https://github.com/NotRexed/Hookshot/issues/2509). Needs nonuniform sampled image array indexing (Vulkan 1.2's descriptor
/// indexing) and room for the arrays in the descriptor limits. RX_VK_HANDLE_TABLES=0: off, the translation as without them
/// (a test; in the cache's stamp). The log line names the check that turned them off
bool handle_tables_can = false;   // (the device's limits allow them, whatever RX_VK_HANDLE_TABLES says: set with handle_tables_on's first call)
bool handle_tables_on() {
    static const bool on = [] {
        const VkPhysicalDeviceLimits& l = dev.props.limits;
        // (the first check that fails, with the device's value, so a tester's log says which; empty when all pass)
        char why[160] = "";
        const auto need = [&why](const char* what, uint64_t have, uint64_t least) {
            if (!why[0] && have < least)
                snprintf(why, sizeof why, "%s is %llu, under %llu", what, (unsigned long long)have, (unsigned long long)least);
        };
        if (!dev.vk12.shaderSampledImageArrayNonUniformIndexing)
            snprintf(why, sizeof why, "no shaderSampledImageArrayNonUniformIndexing");
        need("maxPerStageDescriptorSampledImages", l.maxPerStageDescriptorSampledImages, 256);
        need("maxPerStageDescriptorSamplers", l.maxPerStageDescriptorSamplers, 256);
        need("maxPerStageResources", l.maxPerStageResources, 256);
        need("maxDescriptorSetSampledImages", l.maxDescriptorSetSampledImages, 512);
        need("maxDescriptorSetSamplers", l.maxDescriptorSetSamplers, 512);
        const bool can = !why[0];
        handle_tables_can = can;
        const char* e = getenv("RX_VK_HANDLE_TABLES");
        const bool want = !e || atoi(e) != 0;
        if (!want) logf("vk: handle tables as descriptor arrays: off (RX_VK_HANDLE_TABLES=0)");
        else if (can) logf("vk: handle tables as descriptor arrays: on");
        else logf("vk: handle tables as descriptor arrays: off (%s)", why);
        return want && can;
    }();
    return on;
}

/// (RX_VK_STATE_LIST_DIAG: a state list variant translated again as a GPU of the other kind would, with handle tables on where this
/// device has them off and off where it has them on: whether a record that does not fit was recorded by the other kind of GPU)
thread_local bool handle_tables_other_mode = false;

Shader::Profile make_profile(bool wide) {
    Shader::Profile p{};
    p.supported_spirv = 0x00010600;
    p.unified_descriptor_binding = true;
    p.support_descriptor_aliasing = true;
    // (8- and 16-bit integers only where the device has them: a module that declares the Int8 or Int16 capability without
    // shaderInt8 / shaderInt16 is invalid (VUID-VkShaderModuleCreateInfo-pCode-08740), and the driver need not accept it. The
    // validation layer named Int16 in 159 modules of the title, New Game and its first play with shaderInt16 masked. Without
    // them the translator converts through 32 bits, as Eden does on such GPUs; disk_stamp keeps those programs apart)
    p.support_int8 = dev.vk12.shaderInt8 != VK_FALSE;
    p.support_int16 = dev.features.shaderInt16 != VK_FALSE;
    p.support_int64 = true;
    p.support_uniform_and_storage_buffer_8bit = p.support_storage_buffer_8bit = true;
    p.support_uniform_and_storage_buffer_16bit = p.support_storage_buffer_16bit = true;
    p.support_vertex_instance_id = false;
    p.support_float_controls = true;
    p.support_separate_denorm_behavior = p.support_separate_rounding_mode = true;
    p.support_fp32_denorm_preserve = p.support_fp32_denorm_flush = true;
    p.support_fp16_signed_zero_nan_preserve = p.support_fp32_signed_zero_nan_preserve = true;
    p.support_vote = true;
    p.supported_subgroup_stages = VK_SHADER_STAGE_ALL;
    p.support_viewport_index_layer_non_geometry = true;
    p.support_typeless_image_loads = true;
    p.support_demote_to_helper_invocation = true;
    p.support_int64_atomics = true;
    p.support_float32_atomic_add = dev.float_atomic_add;   // (one OpAtomicFAddEXT for a float add, not a compare-exchange loop: vk_main.cpp)
    // (8/16-bit global stores written as bytes/halves through narrow views, RX_VK_NATIVE_NARROW=0: the compare-exchange loop on the
    // word as before; an RX_VK_NATIVE* switch, so the program cache stamp follows it)
    p.support_native_narrow_global_store = !(getenv("RX_VK_NATIVE_NARROW") && atoi(getenv("RX_VK_NATIVE_NARROW")) == 0);
    p.support_derivative_control = true;
    p.support_native_ndc = false;   // (the vertex stage converts NVN's -1..1 depth: RuntimeInfo::convert_depth_mode)
    p.support_scaled_attributes = false;   // (*_UI2F / *_I2F read as integers, converted in the shader: R32 has no scaled format)
    p.support_multi_viewport = true;
    p.support_sampled_image_array_nonuniform_indexing = true;
    p.warp_size_potentially_larger_than_guest = wide;   // (issue 67: subgroups wider than 32 lanes: the translator keeps the guest's warp of 32)
    p.lower_left_origin_mode = false;
    p.need_declared_frag_colors = false;
    p.max_subgroup_size = wide ? dev.warp_lanes : 32;
    p.min_ssbo_alignment = storage_binding_align();   // (at least 16: vk_internal.h)
    return p;
}

Shader::HostTranslateInfo host_info() {
    Shader::HostTranslateInfo h{};
    h.support_handle_table_arrays = handle_tables_on();
    if (handle_tables_other_mode) h.support_handle_table_arrays = !h.support_handle_table_arrays && handle_tables_can;   // (the diagnostics' probe)
    h.support_float64 = true;
    h.support_float16 = float16_shaders();   // (without shaderFloat16 the game's f16 math lowered to f32: GTX 10xx, issue 98)
    h.support_int64 = true;
    h.needs_demote_reorder = false;
    h.support_snorm_render_buffer = true;
    h.support_viewport_index_layer = true;
    h.min_ssbo_alignment = storage_binding_align();
    h.support_geometry_shader_passthrough = false;
    h.support_conditional_barrier = true;   // (barriers in loops kept: see the WebGPU renderer's 4f5e3e6)
    return h;
}

/// A translated stage: its IR program (kept for the next stage's inputs) and the pools its IR lives in
struct Translation {
    Shader::ObjectPool<Shader::IR::Inst> insts;
    Shader::ObjectPool<Shader::IR::Block> blocks;
    Shader::ObjectPool<Shader::Maxwell::Flow::Block> flow_blocks;
    Shader::IR::Program program;
};

std::unique_ptr<Translation> translate(Env& env, bool graphics, bool one_exit = false) {
    auto t = std::make_unique<Translation>();
    Shader::Optimization::g_fold_code_key = env.code_key();   // (the fold's selection, ir_opt/pseudo_fold.h, and its count)
    Shader::Optimization::g_fold_seen = Shader::Optimization::g_fold_taken = 0;
    // (NVN2 task / mesh programs get one exit: their counts are set there, as Eden's pipeline cache does)
    Shader::Maxwell::Flow::CFG cfg{env, t->flow_blocks,
                                   env.StartAddress() + (graphics ? static_cast<u32>(sizeof(Shader::ProgramHeader)) : 0u),
                                   one_exit};
    t->program = Shader::Maxwell::TranslateProgram(t->insts, t->blocks, env, cfg, host_info());
    {   // (RX_VK_FOLD_PSEUDO_LOG=1: what the fold took of each stage's flagged instructions, for the bisection and the count)
        static const bool log_fold = getenv("RX_VK_FOLD_PSEUDO_LOG") != nullptr;
        if (log_fold && Shader::Optimization::g_fold_seen)
            logf("vk: fold: code %016llx took %u of %u flagged instructions", (unsigned long long)env.code_key(),
                 Shader::Optimization::g_fold_taken, Shader::Optimization::g_fold_seen);
    }
    return t;
}

/// The denorm modes (DenormPreserve, DenormFlushToZero) a shader declares for a width the device does not report, and their
/// capability when it reports none of that kind, taken out of the module's preamble. Eden declares them for any program that
/// uses them (the profile says every device has them), validation calls each one an error, and a driver that does not know a mode
/// need not ignore it. A program loaded from the program cache is cleaned here too, so the cache stays as it was.
std::vector<uint32_t> strip_float_controls(const std::vector<uint32_t>& spirv, uint32_t preserve, uint32_t flush) {
    constexpr uint32_t kOpCapability = 17, kOpExecutionMode = 16, kOpFunction = 54;
    constexpr uint32_t kModePreserve = 4459, kModeFlush = 4460, kCapPreserve = 4464, kCapFlush = 4465;
    const auto width_bit = [](uint32_t w) { return w == 16 ? 1u : w == 32 ? 2u : w == 64 ? 4u : 0u; };
    std::vector<uint32_t> out;
    bool changed = false;
    size_t i = 5;
    while (i < spirv.size()) {
        const uint32_t op = spirv[i] & 0xFFFF, wc = spirv[i] >> 16;
        if (!wc || i + wc > spirv.size() || op == kOpFunction) break;
        bool drop = false;
        if (op == kOpExecutionMode && wc == 4) {
            if (spirv[i + 2] == kModePreserve) drop = !(preserve & width_bit(spirv[i + 3]));
            if (spirv[i + 2] == kModeFlush) drop = !(flush & width_bit(spirv[i + 3]));
        } else if (op == kOpCapability) {
            if (spirv[i + 1] == kCapPreserve) drop = !preserve;
            if (spirv[i + 1] == kCapFlush) drop = !flush;
        }
        if (drop && !changed) {
            changed = true;
            out.assign(spirv.begin(), spirv.begin() + i);
        }
        if (changed && !drop) out.insert(out.end(), spirv.begin() + i, spirv.begin() + i + wc);
        i += wc;
    }
    if (!changed) return {};
    out.insert(out.end(), spirv.begin() + i, spirv.end());
    return out;
}

// (the preparation's profile, shader_profile: the driver's shader modules, the cache's fingerprint, packing, the wait for the file and its writes; inside the translation time)
std::atomic<int64_t> st_module_ns, st_finger_ns, st_pack_ns, st_lockwait_ns, st_write_ns;
VkShaderModule make_module(const std::vector<uint32_t>& spirv_in) {
    // (RX_VK_KEEP_DENORM=1: the modules as translated, to compare a picture or a number with and without the strip)
    static const bool keep = getenv("RX_VK_KEEP_DENORM") != nullptr;
    const bool lacks = !keep && (dev.denorm_preserve_widths != 7 || dev.denorm_flush_widths != 7);
    const std::vector<uint32_t> cleaned = lacks ? strip_float_controls(spirv_in, dev.denorm_preserve_widths, dev.denorm_flush_widths)
                                                : std::vector<uint32_t>{};
    const std::vector<uint32_t>& stripped = cleaned.empty() ? spirv_in : cleaned;
    // (SHADERQ, RX_VK_POLISH=<names>, default off: the module as the driver gets it is rewritten in a few places where the translator's
    // SPIR-V costs the GPU what the guest's program did not; spirv_polish.h. The cache keeps what the translator made)
    std::vector<uint32_t> polished;
    if (const uint32_t polish = SpirvPolish::EnvMask()) {
        polished = stripped;
        if (!SpirvPolish::Apply(polished, polish)) polished.clear();
    }
    const std::vector<uint32_t>& spirv = polished.empty() ? stripped : polished;
    VkShaderModuleCreateInfo ci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    ci.codeSize = spirv.size() * 4;
    ci.pCode = spirv.data();
    VkShaderModule m = VK_NULL_HANDLE;
    // (longshot #252: one thread at a time in Intel's compiler on Windows, and a fault in the driver leaves this program out: no
    // module, and the translation of the program fails as it does when the driver refuses one)
    const auto t_module = std::chrono::steady_clock::now();
    IntelDriverGate gate;
    const bool made = extern_guarded_shader_module(&ci, &m) == VK_SUCCESS;
    st_module_ns += std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t_module).count();
    if (!made) return VK_NULL_HANDLE;
    return m;
}

} // namespace

/// A word of a stage's constant bank: c0 / c2 the driver's banks, c1 its own constants, c3.. its uniform buffers
uint32_t stage_cbuf_word(const NvnState& s, const Stage& st, uint32_t index, uint32_t offset) {
    if (index == 1) {
        uint32_t v = 0;
        if ((size_t)offset + 4 <= st.c1.size()) std::memcpy(&v, st.c1.data() + offset, 4);
        return v;
    }
    if (index == 0 || index == 2) return driver_bank_word(s, (int)index, st.nvn_stage, offset);
    if (index >= 3 && index < 3 + 16 && st.nvn_stage >= 0 && st.nvn_stage < kNvnStages) {
        const nvn_p_bind_buf& u = s.ubo[st.nvn_stage][index - 3];
        uint32_t v = 0;
        // (as the stream's place sees it, not the game's memory now: that may be its next frames' already, and a
        // handle read from it sampled their textures, for one frame: MKW's shadows in bands. RX_VK_HANDLES_LIVE=1:
        // as before)
        static const bool live = getenv("RX_VK_HANDLES_LIVE") != nullptr;
        // (EvilOOT: and a binding of no recorded size read as far as asked, as the storage buffer descriptors had it before)
        if (u.addr && (!u.size || (uint64_t)offset + 4 <= (uint64_t)u.size)) {
            if (live) host->gpu_read(u.addr + offset, &v, 4);
            else ub_read(u.addr + offset, &v, 4);
        }
        return v;
    }
    return 0;
}

namespace {
/// Storage buffer `binding` of a stage: its address, as the stage's constant bank has it (0: none)
uint64_t stage_storage_base(const NvnState& s, const Stage& st, uint32_t binding) {
    if (binding >= st.info.storage_buffers_descriptors.size()) return 0;
    const auto& d = st.info.storage_buffers_descriptors[binding];
    return stage_cbuf_word(s, st, d.cbuf_index, d.cbuf_offset) |
           (uint64_t)stage_cbuf_word(s, st, d.cbuf_index, d.cbuf_offset + 4) << 32;
}
uint32_t stage_storage_word(uint64_t base, uint32_t offset) {
    uint32_t v = 0;
    static const bool live = getenv("RX_VK_HANDLES_LIVE") != nullptr;
    if (base) {
        if (live) host->gpu_read(base + offset, &v, 4);
        else ub_read(base + offset, &v, 4);
    }
    return v;
}
} // namespace

uint32_t stage_handle(const NvnState& s, const Stage& st, uint32_t program, uint32_t element) {
    if (program >= st.info.handle_programs.size()) return 0;
    return Shader::EvaluateHandleProgram(
               st.info.handle_programs[program],
               [&](u32 index, u32 offset) -> u32 { return stage_cbuf_word(s, st, index, offset); },
               [&](u32 binding, u32 offset) -> u32 { return stage_storage_word(stage_storage_base(s, st, binding), offset); },
               element)
        .value_or(0U);
}

namespace {
/// (Longshot b9bd74a25, #2258) A handle table's array has HANDLE_TABLE_SIZE elements, the game's table as many records as the
/// frame needs (OoT's light table: 3 in Kokiri Forest, about 20 in Castle Town by day, 40 by night). The records behind them
/// are leftovers of earlier frames, whose handles name slots the game has released and given to other textures since: a
/// 3840x2160 frame target, a 4096x4096 depth. No pixel asks for them (the lists a pixel's light index comes from hold only
/// numbers under the count), but the draw fetched every element's texture, and a fetch uploads it from guest memory when a GPU
/// buffer write has marked it: one such picture on every present or every second one, 4 to 8 GB in the 15 seconds after the
/// pause menu closes. The elements at and behind the table's own count name nothing now.
/// The count is taken only from a table that says it is one: records of one size from byte 16, element k's handle inside
/// record k, word 0 the number of records and word 2 the capacity, which must be the storage buffer's size in whole records
/// past the header, rounded down (the game's 1024-light buffer has 48 bytes over). Anything else: every element, as before.
/// off0, off1: the storage offsets elements 0 and 1 read their handles at; size: the storage buffer's; n, cap: its words 0 and 2
uint32_t handle_table_live(uint32_t count, uint32_t off0, uint32_t off1, uint64_t size, uint32_t n, uint32_t cap) {
    if (off1 <= off0) return count;
    const uint64_t record = off1 - off0;
    if (record < 4 || off0 < 16 || off0 - 16 >= record) return count;   // (the handle is not a word of record 0)
    if (!cap || size < 16 || (size - 16) / record != cap || n > cap) return count;   // (not that header, or not that buffer)
    return std::min(count, n);
}
/// RX_VK_HANDLE_TABLE_COUNT (on by default): the elements of a handle table behind the game's own count of its records name
/// no texture, so no leftover's slot is uploaded again; =0 binds every element, as before (Longshot b9bd74a25).
bool handle_table_count_on() {
    static const bool on = [] {
        const char* e = getenv("RX_VK_HANDLE_TABLE_COUNT");
        return !e || atoi(e) != 0;
    }();
    return on;
}

} // namespace

void stage_handles(const NvnState& s, const Stage& st, uint32_t program, uint32_t count, uint32_t* out, uint64_t key) {
    if (program >= st.info.handle_programs.size()) {
        std::fill(out, out + count, 0u);
        return;
    }
    // (the constant words and storage buffer addresses the program reads are the same for every element: read once)
    struct Word { u32 index, offset, value; };
    std::array<Word, 16> words;
    size_t num_words = 0;
    const auto read_cbuf = [&](u32 index, u32 offset) -> u32 {
        for (size_t w = 0; w < num_words; w++)
            if (words[w].index == index && words[w].offset == offset) return words[w].value;
        const u32 value = stage_cbuf_word(s, st, index, offset);
        if (num_words < words.size()) words[num_words++] = {index, offset, value};
        return value;
    };
    static_assert(Shader::Info::MAX_SSBOS <= 64, "one bit a binding");
    std::array<uint64_t, Shader::Info::MAX_SSBOS> bases;
    uint64_t known = 0;
    const auto storage_base = [&](u32 binding) -> uint64_t {
        if (!(known >> binding & 1)) bases[binding] = stage_storage_base(s, st, binding), known |= uint64_t{1} << binding;
        return bases[binding];
    };
    const auto read_storage = [&](u32 binding, u32 offset) -> u32 {
        return binding < bases.size() ? stage_storage_word(storage_base(binding), offset) : 0U;
    };
    const auto& code = st.info.handle_programs[program];
    // (Longshot b9bd74a25) the elements behind the game's own count of its table name nothing: handle_table_live. The count
    // first, so that only the game's elements are computed
    uint32_t capacity = 0;
    const uint32_t live = [&]() -> uint32_t {
        if (count < 2 || !handle_table_count_on()) return count;
        // (the layout: the program run with each storage read's offset for its word, so no memory is read. One storage read
        // in each run (the program has no branches: a nested read shows as two); elements 0 and 1 give the record's size,
        // element 2 and the last must lie on the same line, so a masked or clamped index ((k & 7) * 96 + 16, min(k, 39) * 96
        // + 16), which would name live records from elements behind the count, is bound whole)
        u32 table = ~0U, reads = 0;
        const auto read_offset = [&](u32 binding, u32 offset) -> u32 {
            table = binding, ++reads;
            return offset;
        };
        const auto offset_of = [&](u32 k) -> std::optional<u32> {
            reads = 0;
            const auto off = Shader::EvaluateHandleProgram(code, read_cbuf, read_offset, k);
            return reads == 1 ? off : std::nullopt;
        };
        const auto first = offset_of(0), second = offset_of(1);
        if (!first || !second || *second <= *first) return count;
        const u32 off0 = *first, off1 = *second;
        for (const u32 k : {2U, count - 1}) {
            if (k < 2 || k >= count) continue;
            const auto off = offset_of(k);
            if (!off || *off != off0 + k * (off1 - off0)) return count;
        }
        if (table >= st.info.storage_buffers_descriptors.size() || table >= bases.size()) return count;
        // (the layout first, as handle_table_live asks it: for a table of another shape nothing more is read)
        if (off0 < 16 || off0 - 16 >= off1 - off0) return count;
        const uint64_t base = storage_base(table);
        if (!base || (base & 15)) return count;   // (the offsets are from the address rounded down to 16)
        const auto& d = st.info.storage_buffers_descriptors[table];
        const uint64_t size = read_cbuf(d.cbuf_index, d.cbuf_offset + 8);   // (the descriptor's third word: the size)
        // (words 0 to 2 in one read, and only from a read that succeeded: a failed one gives zeros, which would pass for an
        // empty table and leave every element unbound)
        uint32_t header[3]{};
        if (!ub_read(base, header, sizeof header)) return count;
        capacity = header[2];
        return handle_table_live(count, off0, off1, size, header[0], capacity);
    }();
    for (uint32_t k = 0; k < live; k++) out[k] = Shader::EvaluateHandleProgram(code, read_cbuf, read_storage, k).value_or(0U);
    if (live >= count) return;
    std::fill(out + live, out + count, 0u);
    // (once a program: which programs the count cuts, for a tester's log)
    static thread_local uint64_t last_told = ~0ULL;
    if (key == last_told) return;
    last_told = key;
    static std::mutex told_mu;
    static std::vector<uint64_t> told;
    std::lock_guard lk(told_mu);
    if (told.size() >= 64 || std::find(told.begin(), told.end(), key) != told.end()) return;
    told.push_back(key);
    logf("vk: handle table: program %016llx: %u of its %u elements are the game's (its table's count; capacity %u): the others "
         "name nothing (RX_VK_HANDLE_TABLE_COUNT=0: every element)", (unsigned long long)key, live, count, capacity);
}

namespace {

/// Whether the textures a variant was translated for still have its types (each texture descriptor's handle word)
/// The handle a texture descriptor reads (its primary word, ORed with the secondary one as Eden's TexturePair does;
/// a handle the shader reads from a storage buffer, its handle program's)
uint32_t descriptor_handle(const NvnState& s, const Stage& st, const Shader::TextureDescriptor& d) {
    if (d.handle_program != ~0U) return stage_handle(s, st, d.handle_program);
    uint32_t h = stage_cbuf_word(s, st, d.cbuf_index, d.cbuf_offset);
    if (d.has_secondary)
        h = h << d.shift_left | stage_cbuf_word(s, st, d.secondary_cbuf_index, d.secondary_cbuf_offset)
                                    << d.secondary_shift_left;
    return h;
}
/// (hookshot) a storage image descriptor's handle word (its handle program's, read from a storage buffer)
uint32_t descriptor_handle(const NvnState& s, const Stage& st, const Shader::ImageDescriptor& d) {
    if (d.handle_program != ~0U) return stage_handle(s, st, d.handle_program);
    return stage_cbuf_word(s, st, d.cbuf_index, d.cbuf_offset);
}
uint8_t texture_answer(uint32_t handle) {
    if (!handle) return 0xFF;
    // (by the texture slot, until a slot is registered anew: variant checks ask on every draw)
    // (hookshot, fps: a flat table by slot, not a hash map: every draw's variant check asks this for each texture it samples,
    // and the map's lookups were ~16% of the back end's time on the replay thread, 2026-11-10. Slots are the texture pool's
    // indices, ~33k in OoT: the table grows to the highest slot seen, 8 bytes a slot)
    struct Known { uint32_t version; uint8_t answer, set; };
    static thread_local std::vector<Known> known;
    const uint32_t id = handle & 0xFFFFF;
    const uint32_t version = texture_slot_version((int)id);
    if (id >= known.size()) known.resize(std::min<size_t>(std::max<size_t>(id + 1, known.size() * 2), 1u << 20));
    Known& k = known[id];
    if (k.set && k.version == version) return k.answer;
    const uint8_t a = (uint8_t)((uint8_t)handle_texture_type(handle) | (handle_is_integer(handle) ? 0x80 : 0));
    k = {version, a, 1};
    return a;
}
/// What the bound textures answer now, for a program whose translation asked about them
// (hookshot) storage images too: whether the bound image's format is integer is baked into the translation (Eden's
// is_integer, the SPIR-V image's sampled type). OoT writes R11G11B10 and RGBA8 targets through R32UI views of them,
// packing the bits itself; a variant translated while that slot held a float texture wrote the packed words as
// floats, which the R32UI view converted: the scene went NaN and yellow before the TAAU
/// (hookshot) whether every answer names a stage of the program and a slot of that stage: answers come from the program
/// cache and the pipeline state list, files that are passed around, and index the stages' descriptor lists
bool answers_fit(const Program& p, const std::vector<Program::Answer>& answers) {
    for (const Program::Answer& a : answers) {
        if (a.stage >= p.stages.size()) return false;
        const auto& info = p.stages[a.stage].info;
        if (a.desc >= (a.image ? info.image_descriptors.size() : info.texture_descriptors.size())) return false;
    }
    return true;
}
uint32_t answer_handle(const NvnState& s, const Program& p, const Program::Answer& a) {
    const Stage& st = p.stages[a.stage];
    return a.image ? descriptor_handle(s, st, st.info.image_descriptors[a.desc])
                   : descriptor_handle(s, st, st.info.texture_descriptors[a.desc]);
}
uint8_t answer_of(uint32_t handle, bool image) {
    return image ? (uint8_t)(handle ? texture_answer(handle) & 0x80 : 0xFF) : texture_answer(handle);
}
// Only ignore an answer bit when the translated module already has the corresponding type.
// Keep the entries themselves: handle/version tracking and binding-stage masks still use them.
uint8_t canonical_answer(const Program& p, const Program::Answer& a, uint8_t type) {
    static const bool strict = [] {
        const char* capture = getenv("RX_VK_CAPTURE");
        return getenv("RX_VK_HANDLES_LIVE") || getenv("RX_VK_REGISTER_AT_ONCE") ||
               (capture && atoi(capture) == 0);
    }();
    if (strict) return type;
    const auto& info = p.stages[a.stage].info;
    if (a.image) {
        const auto& d = info.image_descriptors[a.desc];
        if (d.is_integer) {
            switch (d.format) {
            case Shader::ImageFormat::R8_UINT:
            case Shader::ImageFormat::R16_UINT:
            case Shader::ImageFormat::R32_UINT:
            case Shader::ImageFormat::R32G32_UINT:
            case Shader::ImageFormat::R32G32B32A32_UINT:
                return 0x80;
            default:
                break;
            }
        }
    } else {
        const auto& d = info.texture_descriptors[a.desc];
        if (d.is_depth && !d.is_integer) return type & 0x7f;
    }
    return type;
}

uint64_t answers_hash(const Program& p) {
    uint64_t h = 0;
    for (const Program::Answer& a : p.answers)
        h = (h ^ ((uint64_t)a.stage << 32 | (uint64_t)a.desc << 16 | (uint64_t)a.type << 1 | (uint64_t)a.image)) * 1099511628211ull;
    return h;
}
// (an unbound slot answers what the instruction itself says: nothing to tell the variants apart by, and a program prepared before
// the game, with nothing bound at all, comes out as the plain variant of each of its slots)
void record_answers_live(Program& p, const NvnState& s) {
    p.answers.clear();
    for (size_t k = 0; k < p.stages.size(); k++) {
        const auto& list = p.stages[k].info.texture_descriptors;
        for (size_t i = 0; i < list.size(); i++)
            if (list[i].count == 1) {
                const uint32_t h = descriptor_handle(s, p.stages[k], list[i]);
                p.answers.push_back({(uint16_t)k, (uint16_t)i,
                                     h ? texture_answer(h) : (uint8_t)((uint8_t)list[i].type | (list[i].is_integer ? 0x80 : 0))});
            }
        const auto& images = p.stages[k].info.image_descriptors;
        for (size_t i = 0; i < images.size(); i++)
            if (images[i].count == 1) {
                const uint32_t h = descriptor_handle(s, p.stages[k], images[i]);
                p.answers.push_back({(uint16_t)k, (uint16_t)i, h ? answer_of(h, true) : (uint8_t)(images[i].is_integer ? 0x80 : 0), true});
            }
    }
    for (Program::Answer& a : p.answers) a.type = canonical_answer(p, a, a.type);
    p.variant = answers_hash(p);
}
/// (RX_VK_CBUF_DIAG=1, a developer's) a translation's answers, descriptors and pointer words, by program: the same line from play's translation
/// and from the state list's, to tell why a variant's answers do not fit the start's translation
void cbuf_diag_log(const Program& p, bool state_list) {
    static const bool on = getenv("RX_VK_CBUF_DIAG") && atoi(getenv("RX_VK_CBUF_DIAG")) != 0;
    if (!on) return;
    char d[160];
    int at = 0;
    for (size_t k = 0; k < p.stages.size() && at + 14 < (int)sizeof d; k++)
        at += snprintf(d + at, sizeof d - at, "%s%zu/%zu", k ? "," : "", p.stages[k].info.texture_descriptors.size(), p.stages[k].info.image_descriptors.size());
    char w[200];
    at = 0;
    w[0] = 0;
    for (size_t k = 0; k < p.ptr_words.size() && at + 12 < (int)sizeof w; k++) at += snprintf(w + at, sizeof w - at, "%s%x", k ? "," : "", p.ptr_words[k]);
    static const bool full = atoi(getenv("RX_VK_CBUF_DIAG")) >= 2;
    if (full && (p.answers.size() || p.questions.size())) {   // (RX_VK_CBUF_DIAG=2: each texture descriptor: the buffer and offset of its handle, its count, the handle program, the type)
        std::string t;
        char one[96];
        for (size_t k = 0; k < p.stages.size(); k++) {
            t += k ? " | " : "";
            for (const auto& d : p.stages[k].info.texture_descriptors) {
                snprintf(one, sizeof one, "c%u+%x%s%s x%u%s t%d; ", d.cbuf_index, d.cbuf_offset, d.has_secondary ? "+c" : "", d.handle_is_pointer_word ? " PTR" : "", d.count,
                         d.handle_program != ~0u ? " HP" : "", (int)d.type);
                t += one;
            }
            for (const auto& d : p.stages[k].info.image_descriptors) {
                snprintf(one, sizeof one, "img c%u+%x x%u; ", d.cbuf_index, d.cbuf_offset, d.count);
                t += one;
            }
        }
        logf("vk: cbuf diag full: %016llx %s %016llx: %s", (unsigned long long)p.key, state_list ? "list" : "play", (unsigned long long)p.variant, t.c_str());
    }
    logf("vk: cbuf diag: %016llx %s variant %016llx: %zu answers %zu questions, descriptors (tex/img by stage) %s, %zu pointer words [%s]",
         (unsigned long long)p.key, state_list ? "list" : "play", (unsigned long long)p.variant, p.answers.size(), p.questions.size(), d, p.ptr_words.size(), w);
}
void record_answers(Program& p, const NvnState& s) {
    p.answers.clear();
    if (answers_order_in) {   // (version 2: the translation's own list, the record's types in it)
        record_answers_live(p, s);
        answers_order_fit = p.answers.size() == answers_order_in->size();
        if (answers_order_fit)
            for (size_t k = 0; k < p.answers.size(); k++) p.answers[k].type = (*answers_order_in)[k];
        p.variant = answers_hash(p);
        return;
    }
    if (answers_in && answers_fit(p, *answers_in)) {   // (the pipeline state list's variant: the answers it was made with)
        p.answers = *answers_in;
        p.variant = answers_hash(p);
        return;
    }
    record_answers_live(p, s);
}
/// Whether the textures bound now answer what the variant's translation was told (a variant whose translation
/// asked nothing stands for any, and an unbound slot takes any)
bool still_valid(const NvnState& s, const Program& p) {
    for (const Program::Answer& a : p.answers) {
        const uint32_t h = answer_handle(s, p, a);
        if (h && canonical_answer(p, a, answer_of(h, a.image)) != canonical_answer(p, a, a.type)) return false;
    }
    return true;
}

std::mutex shader_mu;
std::unordered_map<uint64_t, std::vector<std::unique_ptr<Program>>> programs;   // by the stages' code keys
std::unordered_map<uint64_t, std::vector<Code>> codes;                          // by program serial
/// The profile of a stage's translation: the 32-lane one, or (warp_wide_stages: vk_main.cpp, issue 67) the one that emulates the
/// guest's 32-lane warps on a wider subgroup. The stage is the one the program runs as (a fallback mesh program is a compute one).
const Shader::Profile& profile(VkShaderStageFlagBits stage) {
    static const Shader::Profile narrow = make_profile(false);
    static const Shader::Profile wide = make_profile(true);
    return (dev.warp_wide_stages & stage) ? wide : narrow;
}

/// The profile of a compute program of this many invocations: the stage's own, or (c4e8e2ea) the wide one when 32-lane subgroups
/// cannot cover its workgroup (pins_32: its pipeline is not pinned, it runs at the default size)
const Shader::Profile& profile_compute(uint64_t invocations) {
    static const Shader::Profile wide = make_profile(true);
    if (dev.compute_unpinned_wide && !pins_32(VK_SHADER_STAGE_COMPUTE_BIT, invocations)) return wide;
    return profile(VK_SHADER_STAGE_COMPUTE_BIT);
}

const std::vector<Code>& codes_of(const NvnState& s) {
    auto& v = codes[s.prog.serial];
    if (v.empty())
        for (uint32_t i = 0; i < s.prog.nstage && i < 6; i++) {
            Code c = read_code(s.prog.sd[i]);
            if (c.ok) v.push_back(std::move(c));
        }
    return v;
}

std::atomic<int64_t> st_translated, st_failed, st_translate_ns;

} // namespace

Shader::AttributeType attribute_type_of(uint32_t vattr) {
    // (NVN vertex formats: the integer ones read as integers, everything else as float)
    const nvn_va_st a = *reinterpret_cast<const nvn_va_st*>(&vattr);
    switch (a.fmt) {
    case NVN_FORMAT_R8UI: case NVN_FORMAT_RG8UI: case NVN_FORMAT_RGB8UI: case NVN_FORMAT_RGBA8UI:
    case NVN_FORMAT_R16UI: case NVN_FORMAT_RG16UI: case NVN_FORMAT_RGB16UI: case NVN_FORMAT_RGBA16UI:
    case NVN_FORMAT_R32UI: case NVN_FORMAT_RG32UI: case NVN_FORMAT_RGB32UI: case NVN_FORMAT_RGBA32UI:
    case NVN_FORMAT_RGB10A2UI:
        return Shader::AttributeType::UnsignedInt;
    case NVN_FORMAT_R8I: case NVN_FORMAT_RG8I: case NVN_FORMAT_RGB8I: case NVN_FORMAT_RGBA8I: case NVN_FORMAT_R16I:
    case NVN_FORMAT_RG16I: case NVN_FORMAT_RGB16I: case NVN_FORMAT_RGBA16I: case NVN_FORMAT_R32I: case NVN_FORMAT_RG32I:
    case NVN_FORMAT_RGB32I: case NVN_FORMAT_RGBA32I: case NVN_FORMAT_RGB10A2I:
        return Shader::AttributeType::SignedInt;
    case NVN_FORMAT_RGB10A2_UI2F: return Shader::AttributeType::UnsignedScaled;
    case NVN_FORMAT_RGB10A2_I2F: return Shader::AttributeType::SignedScaled;
    default:
        if (a.fmt >= NVN_FORMAT_R8_UI2F && a.fmt <= NVN_FORMAT_RGBA32_I2F)
            return (a.fmt - NVN_FORMAT_R8_UI2F) & 1 ? Shader::AttributeType::SignedScaled : Shader::AttributeType::UnsignedScaled;
        return Shader::AttributeType::Float;
    }
}

namespace {
const Shader::ProgramHeader& header_of(const Code& c) {
    return *reinterpret_cast<const Shader::ProgramHeader*>(c.sph);
}
/// The colour output types a fragment program can tell apart: those of the targets it writes. They were all in the program's key,
/// and the same program drawn with another integer target it never writes was another program
void written_types(const Code* fs, const uint8_t color_types[8], uint8_t out[8]) {
    for (int i = 0; i < 8; i++) out[i] = fs && header_of(*fs).ps.HasOutputComponents(i) ? color_types[i] : 0;
}
/// A vertex and fragment program's key: their code, and the vertex input and colour output types that change what they translate to
/// (HeyListen, after Longshot ddb156df / 79a34381) Whether this fragment stage's program is to have PsychoV35 for its scene tone map
/// (scene_tonemap_pass.h), or the mod's output encoder (output_encode_pass.h): a scene mapping program or the HDR10 encoder while
/// the Tone mapper row asks for it. Its own key, so the row's change translates only these programs
bool scene_tonemap_for(const Code* fs) { return fs && (fs->scene_fit || fs->pq_fit) && scene_tonemap_on(); }
uint64_t graphics_key(const Code& vs, const Code* fs, const uint32_t vattr[16], const uint8_t color_types[8],
                      bool tonemap = false) {
    uint64_t key = vs.key ^ (fs ? fs->key * 31 : 0);
    if (tonemap) key = hash_bytes("psychov35", 9, key);
    for (int i = 0; i < 16; i++) {
        const auto used = header_of(vs).vtg.InputGeneric((size_t)i);
        const bool read = used[0] || used[1] || used[2] || used[3];
        key = key * 1099511628211ull ^ (uint64_t)(read ? attribute_type_of(vattr[i]) : Shader::AttributeType::Float) << i;
    }
    uint8_t written[8];
    written_types(fs, color_types, written);
    return hash_bytes(written, 8, key);
}
uint64_t mesh_key(const Code* task, const Code& mesh, const Code* fs, const Code* prim, const uint8_t color_types[8]) {
    uint64_t key = hash_bytes("mesh", 4, mesh.key);
    if (task) key = key * 1099511628211ull ^ task->key;
    if (fs) key = key * 1099511628211ull ^ fs->key;
    if (prim) key = hash_bytes(prim->sph, sizeof prim->sph, key);
    uint8_t written[8];
    written_types(fs, color_types, written);
    return hash_bytes(written, 8, key);
}
} // namespace

void log_program_stages(const NvnState& s, const char* why) {
    char line[1024];
    int n = snprintf(line, sizeof line, "vk: %s: program %llx, %u stages:", why, (unsigned long long)s.prog.serial,
                     s.prog.nstage);
    for (uint32_t i = 0; i < s.prog.nstage && i < 6 && n < (int)sizeof line - 32; i++) {
        uint8_t ctl[0x60]{};
        host->gpu_read(s.prog.sd[i].control, ctl, sizeof ctl);
        uint16_t st = 0;
        uint32_t magic = 0;
        std::memcpy(&magic, ctl, 4);
        std::memcpy(&st, ctl + 0x56, 2);
        const Code c = read_code(s.prog.sd[i]);
        uint32_t sph0 = 0;
        if (c.ok && !c.code.empty()) std::memcpy(&sph0, c.code.data(), 4);
        n += snprintf(line + n, sizeof line - n, " [%u: stage %u%s, code %#llx, sph type %u bits24-25 %u, isbe %d payload %u]",
                      i, st, magic == kControlMagic ? "" : " ?", (unsigned long long)s.prog.sd[i].data,
                      (sph0 >> 10) & 0xf, (sph0 >> 24) & 3, (int)c.isbe, c.payload_bytes);
    }
    logf("%s", line);
}

namespace {

/// RX_VK_IR=<program key>[,...] (hex, a prefix is enough): the stages' Eden IR written to ir_<key>_<stage>.txt in the
/// working folder when the program is translated (diagnostics)
void dump_ir(const Program& p, const char* stage, const Shader::IR::Program& prog, uint64_t code_key = 0) {
    static const char* want = getenv("RX_VK_IR");
    if (!want) return;
    char key[24], alt[24];
    snprintf(key, sizeof key, "%016llx", (unsigned long long)p.key);
    snprintf(alt, sizeof alt, "%016llx", (unsigned long long)code_key);   // (hookshot: or the stage code's own key)
    bool match = false;
    for (const char* q = want; *q;) {
        const char* e = q;
        while (*e && *e != ',') e++;
        if (e > q && (!strncmp(key, q, (size_t)(e - q)) || (code_key && !strncmp(alt, q, (size_t)(e - q))))) match = true;
        q = *e ? e + 1 : e;
    }
    if (!match) return;
    char path[96];
    snprintf(path, sizeof path, "ir_%s_%s.txt", key, stage);
    if (FILE* f = fopen(path, "w")) {
        const std::string text = Shader::IR::DumpProgram(prog);
        fwrite(text.data(), 1, text.size(), f);
        fclose(f);
        logf("vk: IR of program %s, %s stage, written to %s", key, stage, path);
    }
}

/// Translates a program variant's stages into p (on a worker for graphics programs: s and the codes are copies)
// (hookshot) ir_opt/oot_visual_workaround.h, on the game's programs
void oot_visual(Shader::IR::Program& program, uint64_t key) {
    // (EvilOOT, 11-07: off unless RX_VK_OOT_VISUAL=1. With the foliage culling, the pointer reads and the first GPU work right, the
    // game's own fog is the soft haze with sun shafts of the console's picture at Kokiri's rock; the 0.08 factor was tuned against
    // the white wall those bugs made, and thinned every scene's fog)
    static const bool on = getenv("RX_VK_OOT_VISUAL") && atoi(getenv("RX_VK_OOT_VISUAL")) != 0;
    if (!on) return;
    static const float fog = getenv("RX_VK_OOT_FOG") ? (float)atof(getenv("RX_VK_OOT_FOG")) : 0.08f;   // (0.25, Orchid's, left a white forest once the game no longer lost its start)
    // (1: the game's own exposure. 0.65 was for the washed-out outdoors before shaders followed pointers; with the lighting right it
    // made scenes too dark, issue 103)
    static const float exposure = getenv("RX_VK_OOT_EXPOSURE") ? (float)atof(getenv("RX_VK_OOT_EXPOSURE")) : 1.0f;
    if (const size_t n = Shader::Optimization::ApplyOotVisualWorkaround(program, fog, exposure))
        logf("vk: OoT visual workaround: %s program %016llx, %zu edits", program.stage == Shader::Stage::Compute ? "fog" : "exposure",
             (unsigned long long)key, n);
}

// (hookshot) RX_VK_MESH_NOCULL=<task shader code key prefixes,...>, off unless set. OoT's meshlet
// culling task shader walks every cell of a coarse depth grid its meshlet covers, reading four words a cell from c3 by a
// dynamic index: on RDNA 2 one draw runs past the kernel's 10 s and the GPU is reset (Hookshot issue 817). Its answer is
// visible = (result & 1) | (c3[2320] & 4), bit 4 being the game's own "draw everything". That comparison becomes true,
// and dead code elimination takes the grid walk with it: every meshlet is drawn (the rasterizer clips what is off
// screen), none is left out; RX_VK_SKIP_CODE left these programs out instead, and their models with them. The Steam
// Deck plays with RX_VK_MESH_NOCULL=2c56dc1006942f74 (issue 817). A name under RX_VK_MESH, so the program cache starts
// again when it changes.
bool mesh_nocull_wanted(uint64_t code_key) {
    static const std::string list = getenv("RX_VK_MESH_NOCULL") ? getenv("RX_VK_MESH_NOCULL") : "";
    if (list.empty() || list == "0") return false;
    char hex[24];
    snprintf(hex, sizeof hex, "%016llx", (unsigned long long)code_key);
    for (size_t at = 0; at < list.size();) {
        const size_t e = list.find(',', at);
        const std::string k = list.substr(at, e == std::string::npos ? std::string::npos : e - at);
        if (!k.empty() && !strncmp(hex, k.c_str(), k.size())) return true;
        at = e == std::string::npos ? list.size() : e + 1;
    }
    return false;
}

bool reads_c3_2320_bit4(const Shader::IR::Value& v) {   // (BitwiseAnd32 of #4 and GetCbufU32 #3, #2320, through Identity)
    using namespace Shader::IR;
    const Value r = v.Resolve();
    if (r.IsImmediate()) return false;
    const Inst* and_ = r.InstRecursive();
    if (and_->GetOpcode() != Opcode::BitwiseAnd32) return false;
    bool four = false, cbuf = false;
    for (size_t i = 0; i < 2; i++) {
        const Value a = and_->Arg(i).Resolve();
        if (a.IsImmediate()) {
            four = four || a.U32() == 4;
            continue;
        }
        const Inst* c = a.InstRecursive();
        if (c->GetOpcode() != Opcode::GetCbufU32) continue;
        const Value bank = c->Arg(0).Resolve(), off = c->Arg(1).Resolve();
        cbuf = cbuf || (bank.IsImmediate() && off.IsImmediate() && bank.U32() == 3 && off.U32() == 2320);
    }
    return four && cbuf;
}

void mesh_nocull(Shader::IR::Program& program, uint64_t code_key) {
    using namespace Shader::IR;
    if (!mesh_nocull_wanted(code_key)) return;
    int made = 0;
    for (Block* block : program.blocks)
        for (Inst& inst : block->Instructions()) {
            if (inst.GetOpcode() != Opcode::INotEqual) continue;
            const Value zero = inst.Arg(1).Resolve();
            if (!zero.IsImmediate() || zero.U32() != 0) continue;
            const Value orv = inst.Arg(0).Resolve();
            if (orv.IsImmediate()) continue;
            const Inst* o = orv.InstRecursive();
            if (o->GetOpcode() != Opcode::BitwiseOr32) continue;
            if (!reads_c3_2320_bit4(o->Arg(0)) && !reads_c3_2320_bit4(o->Arg(1))) continue;
            inst.ReplaceUsesWith(Value{true});
            made++;
        }
    if (made) Shader::Optimization::DeadCodeEliminationPass(program);
    static std::atomic<int> told{0};
    if (told++ < 8)
        logf("vk: task code %016llx: culling %s (RX_VK_MESH_NOCULL)", (unsigned long long)code_key,
             made ? "off, every meshlet drawn" : "pattern not found, left as it is");
}

// ---- (hookshot) The program cache, hookshot_programs.bin beside the executable: what translation made, by the key of the
// stages' code and inputs. A program met for the first time stopped the frame for its translation, 9 s of it each run,
// the long stutters when walking somewhere (replay workers in jobs_wait for up to 150 ms). The pipelines themselves were
// already kept (mkw_vk_pipelines.bin). Written as made; good for this translator (HOOKSHOT_SHADER_STAMP) and these switches only
// (a file made by another starts again). RX_VK_NO_PROGRAM_CACHE=1: off ----
struct DiskRecord { int64_t at; size_t size; uint32_t kind; };
std::mutex disk_mu;
// (read as wanted: with every program of the game in it the file is gigabytes, and it was read into memory whole)
FILE* disk_in = nullptr;
std::string disk_path;   // (hookshot_programs.bin: the precompile opens it once a thread)
std::unordered_map<uint64_t, std::vector<DiskRecord>> disk_records;
FILE* disk_out = nullptr;
// (the records' heads, in the file's order, in hookshot_programs.idx beside it: see disk_init)
FILE* disk_idx = nullptr;
bool disk_listing = false;
bool disk_on = false;
std::atomic<int64_t> st_cache_hits{0};
constexpr uint32_t kDiskMagic = 0x31505348;
constexpr uint32_t kIdxMagic = 0x58495048;   // ("HPIX", then a version and the cache's stamp; 20 bytes a record: key, size, kind)
constexpr uint32_t kIdxVersion = 1;
constexpr size_t kIdxEntry = 20;

void idx_put(std::vector<uint8_t>& o, uint64_t key, uint64_t size, uint32_t kind) {
    uint8_t e[kIdxEntry];
    std::memcpy(e, &key, 8), std::memcpy(e + 8, &size, 8), std::memcpy(e + 16, &kind, 4);
    o.insert(o.end(), e, e + kIdxEntry);
}
// ---- (hookshot) Compressed records. A record is what program_cache_save built (put_head ..., its first four bytes the kind). The
// file keeps it as it is (an old file's, and any a record zstd cannot make smaller) or packed: the stored bytes are then the kind
// with kKindZstd set, then one zstd frame (level 1, with its content size and checksum) of the whole record, kind included. The
// size in the record's head, and the index's, is the stored size; the flag is in the kind the index keeps, so a reader knows from
// the index, and from the bytes themselves, which it has. An old file stays readable record by record, and is packed once
// (disk_compact). RX_VK_PROGRAM_CACHE_RAW=1: nothing is written packed, and an old file is left as it is ----
constexpr uint32_t kKindZstd = 0x80000000u;
constexpr uint32_t kCompactMin = 32u << 20;   // (raw bytes in the file from which it is packed at the start: less is not worth the wait)

bool pack_on() {
    static const bool on = !getenv("RX_VK_PROGRAM_CACHE_RAW");
    return on;
}
struct ZstdThread {   // (one context of each a thread: the precompile reads on up to 16, the translation writes on its own)
    ZSTD_DCtx* d = nullptr;
    ZSTD_CCtx* c = nullptr;
    ~ZstdThread() {
        if (d) ZSTD_freeDCtx(d);
        if (c) ZSTD_freeCCtx(c);
    }
};
ZstdThread& zstd_thread() {
    static thread_local ZstdThread z;
    return z;
}
std::atomic<int64_t> st_pack_raw{0}, st_pack_stored{0}, st_pack_n{0};

/// The record's stored bytes (to): n bytes of the record as translation made it, packed when that makes it smaller, else as they are
void record_pack(const uint8_t* raw, size_t n, std::vector<uint8_t>& to) {
    if (n >= 4 && pack_on()) {
        ZstdThread& z = zstd_thread();
        if (!z.c) {
            z.c = ZSTD_createCCtx();
            if (z.c) ZSTD_CCtx_setParameter(z.c, ZSTD_c_compressionLevel, 1), ZSTD_CCtx_setParameter(z.c, ZSTD_c_checksumFlag, 1);
        }
        if (z.c) {
            const size_t bound = ZSTD_compressBound(n);
            to.resize(4 + bound);
            const size_t c = ZSTD_compress2(z.c, to.data() + 4, bound, raw, n);
            if (!ZSTD_isError(c) && 4 + c < n) {
                uint32_t kind;
                std::memcpy(&kind, raw, 4);
                kind |= kKindZstd;
                std::memcpy(to.data(), &kind, 4);
                to.resize(4 + c);
                return;
            }
        }
    }
    to.assign(raw, raw + n);
}
/// The record (to) from its n stored bytes: all of it, or its first limit bytes when limit is not 0 (the answers come first, and
/// a packed record's frame is cut off at them as it is read). False: not a record this reads whole
bool record_unpack(const uint8_t* st, size_t n, std::vector<uint8_t>& to, size_t limit) {
    if (n < 4) return false;
    uint32_t kind;
    std::memcpy(&kind, st, 4);
    if (!(kind & kKindZstd)) {
        to.assign(st, st + (limit && limit < n ? limit : n));
        return true;
    }
    ZSTD_DCtx*& d = zstd_thread().d;
    if (!d && !(d = ZSTD_createDCtx())) return false;
    const uint8_t* frame = st + 4;
    const size_t frame_n = n - 4;
    const unsigned long long raw = ZSTD_getFrameContentSize(frame, frame_n);
    if (raw == ZSTD_CONTENTSIZE_UNKNOWN || raw == ZSTD_CONTENTSIZE_ERROR || raw < 4 || raw > (1ull << 30)) return false;
    if (!limit || limit >= raw) {
        to.resize((size_t)raw);
        const size_t got = ZSTD_decompressDCtx(d, to.data(), (size_t)raw, frame, frame_n);
        if (ZSTD_isError(got) || got != raw) return false;
    } else {
        ZSTD_DCtx_reset(d, ZSTD_reset_session_only);
        to.resize(limit);
        ZSTD_inBuffer in{frame, frame_n, 0};
        ZSTD_outBuffer out{to.data(), limit, 0};
        while (out.pos < limit) {
            const size_t left = ZSTD_decompressStream(d, &out, &in);
            if (ZSTD_isError(left)) {
                ZSTD_DCtx_reset(d, ZSTD_reset_session_only);
                return false;
            }
            if (!left || (in.pos == in.size && out.pos < limit)) break;
        }
        ZSTD_DCtx_reset(d, ZSTD_reset_session_only);
        to.resize(out.pos);
        if (to.size() < 4) return false;
    }
    uint32_t first;
    std::memcpy(&first, to.data(), 4);
    return first == (kind & ~kKindZstd);   // (the frame is the record the kind word names)
}
/// (disk_mu held, or at the start) the index made again whole, for these records in the file's order, and left open to add to
void idx_write(const std::string& path, uint64_t stamp, const std::vector<std::pair<uint64_t, DiskRecord>>& order) {
    if (disk_idx) fclose(disk_idx), disk_idx = nullptr;
    std::vector<uint8_t> o;
    o.reserve(16 + order.size() * kIdxEntry);
    const uint32_t h[2] = {kIdxMagic, kIdxVersion};
    o.insert(o.end(), (const uint8_t*)h, (const uint8_t*)h + 8);
    o.insert(o.end(), (const uint8_t*)&stamp, (const uint8_t*)&stamp + 8);
    for (const auto& [key, d] : order) idx_put(o, key, d.size, d.kind);
    FILE* f = fopen(path.c_str(), "wb");
    if (!f) return;
    const bool ok = fwrite(o.data(), 1, o.size(), f) == o.size() && fflush(f) == 0;
    fclose(f);
    if (ok) disk_idx = fopen(path.c_str(), "ab");
    else remove(path.c_str());   // (a short one would only be read as far as it goes, but the next start makes it again anyway)
}

/// (LAPTOP1) RX_VK_FALLBACK_INDEXED=1: the no-mesh fallback writes a record a vertex and draws indexed (emit_spirv.h
/// MESH_FALLBACK_INDEX_WORDS) for the mesh programs it can (triangles, no per-primitive lines). Off by default; in the program
/// cache's stamp when on
bool fallback_indexed_on() {
    static const bool on = [] {
        const char* e = getenv("RX_VK_FALLBACK_INDEXED");
        const bool v = e && *e && atoi(e) != 0;
        if (v) logf("vk: the no-mesh fallback writes a record a vertex and draws indexed (RX_VK_FALLBACK_INDEXED)");
        return v;
    }();
    return on;
}
uint64_t disk_stamp() {
    uint64_t h = 0xCBF29CE484222325ull;
    const auto add = [&h](const void* d, size_t n) {
        for (size_t i = 0; i < n; i++) h = (h ^ ((const uint8_t*)d)[i]) * 1099511628211ull;
    };
    // (what translates shaders, nx2/build.py: a rebuild of anything else keeps the cache. It was the DLL's bytes, and every build
    // lost it)
    const uint64_t translator = HOOKSHOT_SHADER_STAMP;
    add(&translator, sizeof translator);
    const uint32_t depth = host->depth_minus_w() != 0;   // (d3zessete's PR 54: programs made in either depth mode are kept apart)
    add(&depth, sizeof depth);
    // (and a GPU's mesh shaders: a file of native task and mesh programs is no use to the compute fallback, nor its to one)
    // (the fallback's bit is 0x12, not 2: a file a start-up made with programs marked native mesh and fallback at once (seed_translate)
    // is no use to it, and only a fallback GPU wrote one)
    const uint32_t mesh = (dev.mesh_shader ? 1u : 0u) | (dev.mesh_fallback ? 0x12u : 0u) | (dev.task_mesh_fallback ? 4u : 0u) | (dev.mesh_only_fallback ? 8u : 0u);
    add(&mesh, sizeof mesh);
    if (Shader::Backend::SPIRV::gp_fast32_on()) {   // (RX_VK_GP_FAST32: the lookup's code is in the programs; =0 keeps the stamp it had before the switch)
        const uint32_t gp32 = 0x33327067u;   // ("gp32")
        add(&gp32, sizeof gp32);
    }
    if (dev.mesh_fallback && fallback_indexed_on()) {   // (LAPTOP1: only then, so every other stamp is what it was)
        const uint32_t indexed = 0x66696478u;   // ("fidx")
        add(&indexed, sizeof indexed);
    }
    // (the records keep Shader::Info as it lies in memory: a cache written by another C++ library (the MSVC build's, then the
    // llvm-mingw one's libc++) has other layouts, and reading it crashed at start. The library and the sizes, so it starts again)
    const uint32_t abi[] = {(uint32_t)sizeof(Shader::Info), (uint32_t)sizeof(Program), (uint32_t)sizeof(std::vector<uint32_t>),
#if defined(_LIBCPP_VERSION)
                            1u, (uint32_t)_LIBCPP_VERSION
#elif defined(_MSVC_STL_VERSION)
                            2u, (uint32_t)_MSVC_STL_VERSION
#else
                            3u, 0u
#endif
    };
    add(abi, sizeof abi);
    // (and handle tables off, host_info: only then, so the GPUs that have them keep one cache)
    if (!handle_tables_on()) {
        const uint32_t no_tables = 0x6e687462u;   // ("nhtb")
        add(&no_tables, sizeof no_tables);
    }
    {   // (the translation's per-GPU settings, set by coopmat_init at device creation: AMD/Intel's invariant positions, the colour
        // NaN guard, the matrix layout measured on this device. Without them a cache made on one GPU was used on another (a laptop's
        // integrated and dedicated GPUs), and RX_VK_NO_INVARIANT / RX_VK_NO_NAN_GUARD did nothing for programs already cached)
        using namespace Shader::Backend::SPIRV;
        const uint32_t flags = (position_invariant ? 1u : 0u) | (frag_nan_guard ? 2u : 0u) | (mma_software ? 4u : 0u) |
                               // (and the software multiplies' form, vk_coopmat.cpp choose_software_form: 0 for the loop, as before)
                               (mma_software ? mma_software_form << 8 | (mma_software_form && mma_software_quad ? 1024u : 0u) : 0u);
        add(&flags, sizeof flags);
        add(mma_order_a.data(), sizeof(uint32_t) * mma_order_a.size());
        add(mma_order_b.data(), sizeof(uint32_t) * mma_order_b.size());
        add(mma_order_c.data(), sizeof(uint32_t) * mma_order_c.size());
    }
    // (longshot #2306: and whether a float add is the GPU's own atomic (make_profile): a program made with OpAtomicFAddEXT is no use
    // to a GPU without it. Added only when it is, so that the stamp of every GPU that keeps the loop is what it was)
    if (dev.float_atomic_add) {
        const uint32_t float_add = 1;
        add(&float_add, sizeof float_add);
    }
    // (hookshot #2442: and where the translation starts a storage binding, when that is not the device's own alignment (AMD's and
    // ANV's 4 raised to 16, vk_internal.h): offsets are counted from there, so a cache made at 4 is no use at 16. Added only then,
    // so NVIDIA's stamp, and RX_VK_SSBO_DEVICE_ALIGN=1's, are what they were)
    if (storage_binding_align() != dev.props.limits.minStorageBufferOffsetAlignment) {
        const uint32_t salign = (uint32_t)storage_binding_align();
        add(&salign, sizeof salign);
    }
    // (and 8- or 16-bit integers missing (make_profile): those programs convert through 32 bits. Added only then, so that the
    // stamp of every GPU that has both is what it was)
    if (!dev.vk12.shaderInt8 || !dev.features.shaderInt16) {
        const uint32_t narrow = 0x1600u | (dev.vk12.shaderInt8 ? 0u : 1u) | (dev.features.shaderInt16 ? 0u : 2u);
        add(&narrow, sizeof narrow);
    }
    // (and 16-bit floats missing (float16_shaders): those programs are lowered to 32 bits, or, with RX_VK_F16=1, keep them on a
    // device without them. Added only then, so that the stamp of every GPU that has shaderFloat16 is what it was)
    if (!dev.vk12.shaderFloat16) {
        const uint32_t half = 0x16f0u | (float16_shaders() ? 1u : 0u);
        add(&half, sizeof half);
    }
    // (issue 67: and the stages translated for subgroups wider than the guest's 32 lanes (vk_main.cpp), with their width. Added only then:
    // a GPU that runs 32 lanes keeps its programs and its stamp)
    if (dev.warp_wide_stages) {
        const uint32_t wide[2] = {0x77617270u, dev.warp_lanes};   // ("warp")
        add(wide, sizeof wide);
        const uint32_t stages = (uint32_t)dev.warp_wide_stages;
        add(&stages, sizeof stages);
    }
    // (c4e8e2ea: and a GPU whose 32-lane subgroups cannot cover the largest guest workgroup, 1024 invocations: its larger compute
    // programs are not pinned, pins_32. Only then, so other GPUs keep their caches)
    if (dev.sg32_stages && 32ull * dev.max_workgroup_subgroups < 1024) add(&dev.max_workgroup_subgroups, sizeof dev.max_workgroup_subgroups);
    // (Hookshot 79739445) "RX_VK_GP_" (RX_VK_GP_TEST), not "RX_VK_GP": that also took RX_VK_GPU_DUMP, RX_VK_GPU_UNSWIZZLE, RX_VK_GPU_PAGES,
    // RX_VK_GPU_PROFILE, RX_VK_GPU_CLOCK and RX_VK_GPL, none of which the translation reads, and a line of them added to hookshot_env.txt
    // or taken out prepared every shader again
    for (char** e = _environ; e && *e; e++)
        for (const char* pre : {"RX_VK_OOT", "RX_VK_MMA", "RX_VK_NATIVE", "RX_VK_NAN", "RX_VK_TASK_CAP", "RX_VK_NETWORK", "RX_VK_GP_", "RX_VK_FOLLOW", "RX_VK_NO_FOLLOW", "RX_VK_NO_F16", "RX_VK_SHARED", "RX_VK_MESH", "RX_VK_LOCAL", "RX_VK_FOLD", "RX_VK_NO_INVARIANT", "RX_VK_NO_NAN_GUARD", "RX_VK_MARKERS", "RX_VK_OLD_", "EDEN_"})
            if (!strncmp(*e, pre, strlen(pre))) add(*e, strlen(*e));
    return h;
}

/// (at the start, the file's lock held, nothing open on it) An old file's records packed, once: the same records in the same order
/// in hookshot_programs.bin.new, which then takes the file's place (the index, made for the old, goes first, so a stop between the two
/// leaves no index, which is made again from the file, and never one of the other file). Any failure leaves the file as it was.
/// order: every record (key, where its payload starts, stored size, kind), made again for the new file; good: the file's size then
bool disk_compact(const std::string& path, const std::string& idx_path, uint64_t stamp,
                  std::vector<std::pair<uint64_t, DiskRecord>>& order, int64_t& good) {
    size_t raw_n = 0;
    uint64_t raw_bytes = 0;
    for (const auto& [key, d] : order)
        if (!(d.kind & kKindZstd)) raw_n++, raw_bytes += d.size;
    if (!pack_on() || raw_bytes < kCompactMin || getenv("RX_VK_NO_PROGRAM_COMPACT")) return false;
    logf("vk: program cache: %zu records (%lld MB) are not packed: packing them once, the file stays as it is until that is done",
         raw_n, (long long)(raw_bytes >> 20));
    const auto t0 = std::chrono::steady_clock::now();
    const std::string tmp = path + ".new";
    FILE* in = fopen(path.c_str(), "rb");
    FILE* out = fopen(tmp.c_str(), "wb");
    bool ok = in && out;
    std::vector<std::pair<uint64_t, DiskRecord>> packed;
    packed.reserve(order.size());
    int64_t at = 16;
    uint64_t packed_bytes = 0;   // (what the records that were raw take now)
    if (ok) {
        const uint32_t h[2] = {kDiskMagic, 0};
        ok = fwrite(h, 4, 2, out) == 2 && fwrite(&stamp, 8, 1, out) == 1;
    }
    const unsigned cpus = std::max(1u, std::min(16u, std::thread::hardware_concurrency()));
    for (size_t i = 0; ok && i < order.size();) {
        size_t j = i;
        for (uint64_t bytes = 0; j < order.size() && bytes < (64u << 20); j++) bytes += order[j].second.size;
        std::vector<std::vector<uint8_t>> raw(j - i), stored(j - i);   // (the records i..j, as read and as they will be kept)
        for (size_t k = i; ok && k < j; k++) {
            const auto& [key, d] = order[k];
            uint64_t head[2]{};
            raw[k - i].resize(d.size);
            ok = _fseeki64(in, d.at - 16, SEEK_SET) == 0 && fread(head, 8, 2, in) == 2 && head[0] == key && head[1] == d.size &&
                 fread(raw[k - i].data(), 1, d.size, in) == d.size;
        }
        if (!ok) break;
        std::atomic<size_t> next{0};
        const auto work = [&] {
            for (size_t k; (k = next++) < raw.size();) {
                if (raw[k].size() >= 4 && !(*(const uint32_t*)raw[k].data() & kKindZstd)) record_pack(raw[k].data(), raw[k].size(), stored[k]);
                else stored[k] = std::move(raw[k]);
            }
        };
        std::vector<std::thread> threads;
        for (unsigned t = 1; t < std::min<size_t>(cpus, raw.size()); t++) threads.emplace_back(work);
        work();
        for (std::thread& t : threads) t.join();
        for (size_t k = i; ok && k < j; k++) {
            const std::vector<uint8_t>& st = stored[k - i];
            const uint64_t head[2] = {order[k].first, st.size()};
            uint32_t kind = 0;
            if (st.size() >= 4) std::memcpy(&kind, st.data(), 4);
            ok = st.size() >= 4 && fwrite(head, 8, 2, out) == 2 && fwrite(st.data(), 1, st.size(), out) == st.size();
            if (!(order[k].second.kind & kKindZstd)) packed_bytes += st.size();
            packed.push_back({order[k].first, {at + 16, st.size(), kind}});
            at += 16 + (int64_t)st.size();
        }
        i = j;
    }
    if (in) fclose(in);
    if (out) {
        ok = ok && fflush(out) == 0 &&
#ifdef _WIN32
             _commit(_fileno(out)) == 0;
#else
             fsync(fileno(out)) == 0;
#endif
        ok = (fclose(out) == 0) && ok;
    }
    if (ok) {
        remove(idx_path.c_str());
#ifdef _WIN32
        ok = MoveFileExA(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
#else
        ok = rename(tmp.c_str(), path.c_str()) == 0;
#endif
    }
    if (!ok) {
        remove(tmp.c_str());
        logf("vk: program cache: packing failed (disk full or the file changed): the file is left as it was");
        return false;
    }
    logf("vk: program cache: packed %zu records, %lld MB -> %lld MB (file %lld MB -> %lld MB), %.1f s", raw_n, (long long)(raw_bytes >> 20),
         (long long)(packed_bytes >> 20),
         (long long)(good >> 20), (long long)(at >> 20), std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count());
    order = std::move(packed);
    good = at;
    return true;
}

void disk_init() {
    static std::once_flag once;
    std::call_once(once, [] {
        if (getenv("RX_VK_NO_PROGRAM_CACHE")) return;
        char exe[MAX_PATH];
        const DWORD n = game_module_path(exe, MAX_PATH);
        std::string path(exe, n);
        path = path.substr(0, path.find_last_of("\\/") + 1) + "hookshot_programs.bin";
        // (one Hookshot at a time on a cache: a second one, started while the first wrote, took the record being written for one
        // cut short and cut the file there, under the first, whose list of records then named bytes written over since. Held
        // until the process ends)
        {
            uint64_t h = 0xCBF29CE484222325ull;
            for (const char ch : path) h = (h ^ (uint8_t)tolower((unsigned char)ch)) * 1099511628211ull;
            char name[64];
            snprintf(name, sizeof name, "Local\\HookshotProgramCache_%016llx", (unsigned long long)h);
#ifdef _WIN32
            const HANDLE held = CreateMutexA(nullptr, FALSE, name);
            const bool taken = !held || GetLastError() == ERROR_ALREADY_EXISTS;
#else   // (linux: a lock on a file beside the cache, let go when the process ends)
            const int fd = open((path + ".lock").c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0644);
            const bool taken = fd >= 0 && flock(fd, LOCK_EX | LOCK_NB) != 0;
#endif
            if (taken) {
                logf("vk: program cache %s: another Hookshot is using it: this one runs without it", path.c_str());
                return;
            }
        }
        const uint64_t stamp = disk_stamp();
        // (hookshot_programs.idx: the records' heads, 20 bytes each, in the file's order. The records follow one another in the
        // file, so finding them was a read of each one's head, 22000 of them over the 4 GB: seconds at every start, each a read
        // somewhere else on the disk (and on a compressed file system a block of 128 KB unpacked for those 20 bytes). The index
        // is taken when its stamp is the cache's, its sizes fit in the file and the last record's head in the file is the one
        // it names; the records past it (written by a build without the index, or after a run that ended between the two
        // writes) are read as before. Anything else: all of them read as before, and the index written again)
        const std::string idx_path = path.substr(0, path.size() - 4) + ".idx";
        std::vector<std::pair<uint64_t, DiskRecord>> order;   // (every record, in the file's order: for the index)
        bool idx_whole = false;   // (the index named every record, and nothing more)
        int64_t good = 0, whole = 0;
        if (FILE* f = fopen(path.c_str(), "rb")) {
            _fseeki64(f, 0, SEEK_END);
            whole = _ftelli64(f);
            _fseeki64(f, 0, SEEK_SET);
            uint32_t head[2]{};
            uint64_t kept = 0;
            if (whole >= 16 && fread(head, 4, 2, f) == 2 && fread(&kept, 8, 1, f) == 1 && head[0] == kDiskMagic && kept == stamp) {
                good = 16;
                size_t idx_n = 0;
                bool idx_short = false;   // (it named records the file does not have whole)
                if (FILE* x = fopen(idx_path.c_str(), "rb")) {
                    std::vector<uint8_t> idx;
                    _fseeki64(x, 0, SEEK_END);
                    const int64_t n = _ftelli64(x);
                    _fseeki64(x, 0, SEEK_SET);
                    if (n >= 16) {
                        idx.resize((size_t)n);
                        if (fread(idx.data(), 1, idx.size(), x) != idx.size()) idx.clear();
                    }
                    fclose(x);
                    uint32_t ih[2]{};
                    uint64_t is = 0;
                    if (idx.size() >= 16) std::memcpy(ih, idx.data(), 8), std::memcpy(&is, idx.data() + 8, 8);
                    if (ih[0] == kIdxMagic && ih[1] == kIdxVersion && is == stamp) {
                        const size_t entries = (idx.size() - 16) / kIdxEntry;
                        int64_t at = 16;
                        for (size_t i = 0; i < entries; i++) {
                            const uint8_t* e = idx.data() + 16 + i * kIdxEntry;
                            uint64_t key, size;
                            uint32_t kind;
                            std::memcpy(&key, e, 8), std::memcpy(&size, e + 8, 8), std::memcpy(&kind, e + 16, 4);
                            if (size > (uint64_t)whole || at + 16 + (int64_t)size > whole) {
                                idx_short = true;
                                break;
                            }
                            order.push_back({key, {at + 16, (size_t)size, kind}});
                            at += 16 + (int64_t)size;
                        }
                        // (the last one's head as the file has it: an index of another file, or of this one before it was cut
                        // or made again, is not taken)
                        bool same = !order.empty();
                        if (same) {
                            const auto& [key, d] = order.back();
                            uint64_t rec[2]{};
                            uint32_t kind = 0;
                            _fseeki64(f, d.at - 16, SEEK_SET);
                            same = fread(rec, 8, 2, f) == 2 && fread(&kind, 4, 1, f) == 1 && rec[0] == key && rec[1] == d.size &&
                                   kind == d.kind;
                        }
                        if (same) {
                            idx_n = order.size();
                            good = at;
                            idx_whole = !idx_short && idx.size() == 16 + entries * kIdxEntry;
                        } else {
                            order.clear();
                        }
                    }
                }
                size_t scanned = 0;
                while (good + 20 <= whole) {
                    uint64_t rec[2];
                    uint32_t kind = 0;
                    _fseeki64(f, good, SEEK_SET);
                    if (fread(rec, 8, 2, f) != 2 || fread(&kind, 4, 1, f) != 1) break;
                    if (rec[1] > (uint64_t)(whole - good - 16)) break;   // (the run stopped while writing it; unsigned: no size wraps)
                    order.push_back({rec[0], {good + 16, (size_t)rec[1], kind}});
                    good += 16 + (int64_t)rec[1];
                    scanned++;
                }
                if (scanned) idx_whole = false;
                for (const auto& [key, d] : order) disk_records[key].push_back(d);
                if (idx_n && !idx_whole)
                    logf("vk: program cache index: %zu records from it, %zu more read from the cache", idx_n, scanned);
            }
            fclose(f);
        }
        if (good && !order.empty() && disk_compact(path, idx_path, stamp, order, good)) {
            whole = good, idx_whole = false;
            disk_records.clear();
            for (const auto& [key, d] : order) disk_records[key].push_back(d);
        }
        if (good) {
            if (good != whole) {   // (a record cut short: without it)
                if (FILE* f = fopen(path.c_str(), "r+b")) _chsize_s(_fileno(f), good), fclose(f);
            }
            disk_out = fopen(path.c_str(), "ab");
        } else {
            disk_out = fopen(path.c_str(), "wb");
            if (disk_out) {
                const uint32_t h[2] = {kDiskMagic, 0};
                fwrite(h, 4, 2, disk_out);
                fwrite(&stamp, 8, 1, disk_out);
                fflush(disk_out);
            }
            order.clear();
        }
        if (disk_out) {
            if (idx_whole) disk_idx = fopen(idx_path.c_str(), "ab");
            else idx_write(idx_path, stamp, order);
        }
        disk_in = disk_out ? fopen(path.c_str(), "rb") : nullptr;
        disk_path = path;
        disk_on = disk_out != nullptr && disk_in != nullptr;
        logf("vk: program cache %s: %zu program keys kept, %lld KB", path.c_str(), disk_records.size(), (long long)(good >> 10));
        {   // (what the file holds: how many records, how many of them packed, and the bytes each kind takes in the file)
            size_t n = 0, packed = 0;
            uint64_t packed_bytes = 0, raw_bytes = 0;
            for (const auto& kv : disk_records)
                for (const DiskRecord& d : kv.second)
                    n++, (d.kind & kKindZstd) ? (packed++, packed_bytes += d.size) : (raw_bytes += d.size);
            logf("vk: program cache: %zu records, %zu of them packed (%lld MB stored), %zu as they were made (%lld MB)", n, packed,
                 (long long)(packed_bytes >> 20), n - packed, (long long)(raw_bytes >> 20));
        }
    });
}

/// (hookshot, RX_VK_SHADER_KEY) The fingerprint of a program: what the driver compiles it from, field by field (never a struct's bytes,
/// whose padding and heap pointers differ from one run to the next): the stages' SPIR-V, what the pipeline layout is made from (the
/// descriptor counts of each kind, the push constant range, the flags that decide whether the layout pushes), the vertex attributes the
/// vertex stage reads, and the mesh fallback's sizes. A translated program and the same one read back from the cache give the same
/// value. 0: not known (a program whose SPIR-V was not kept for each stage)
uint64_t program_fingerprint(const Program& p, const std::vector<std::vector<uint32_t>>& spirv) {
    if (spirv.size() != p.stages.size() || spirv.empty()) return 0;
    uint64_t h = 0x9E3779B97F4A7C15ull;
    const auto add = [&h](uint64_t w) {
        h = (h ^ w) * 0xFF51AFD7ED558CCDull;
        h ^= h >> 32;
    };
    add(1);   // (the fingerprint's own version)
    if (const uint32_t polish = SpirvPolish::EnvMask()) add(0x504F4C49534800ull | polish);   // (SHADERQ: the driver gets another module)
    add(Shader::Backend::SPIRV::MESH_FALLBACK_PUSH_END);
    add((p.compute ? 1u : 0u) | (p.mesh ? 2u : 0u) | (p.fallback ? 4u : 0u) | (p.fallback_task ? 8u : 0u));
    add(p.workgroup[0]), add(p.workgroup[1]), add(p.workgroup[2]), add(p.shared_memory);
    add((uint64_t)p.fallback_topology), add(p.fallback_vertices_per_workgroup), add(p.fallback_record_words);
    add(p.fallback_payload_words), add(p.fallback_task_threads);
    add(p.stages.size());
    for (size_t k = 0; k < p.stages.size(); k++) {
        const Stage& st = p.stages[k];
        const Shader::Info& i = st.info;
        add((uint64_t)(uint32_t)st.nvn_stage << 32 | (uint32_t)st.vk_stage);
        const auto counts = [&](const auto& list) {
            add(list.size());
            for (const auto& d : list) add(d.count);
        };
        counts(i.constant_buffer_descriptors), counts(i.storage_buffers_descriptors), counts(i.texture_buffer_descriptors);
        counts(i.image_buffer_descriptors), counts(i.texture_descriptors), counts(i.image_descriptors);
        add((i.uses_render_area ? 1u : 0u) | (i.uses_rescaling_uniform ? 2u : 0u) | (i.uses_global_memory ? 4u : 0u));
        uint64_t loads = 0;
        for (uint32_t g = 0; g < 32; g++) loads |= (uint64_t)i.loads.Generic(g) << g;
        add(loads);
        add(spirv[k].size());
        const uint32_t* w = spirv[k].data();
        size_t n = spirv[k].size();
        for (; n >= 2; n -= 2, w += 2) add((uint64_t)w[1] << 32 | w[0]);
        if (n) add(w[0]);
    }
    return h ? h : 1;
}

void put_bytes(std::vector<uint8_t>& o, const void* d, size_t n) {
    o.insert(o.end(), (const uint8_t*)d, (const uint8_t*)d + n);
}
template <class T> void put(std::vector<uint8_t>& o, const T& v) { put_bytes(o, &v, sizeof v); }
template <class V> void put_list(std::vector<uint8_t>& o, const V& v) {
    put(o, (uint64_t)v.size());
    for (const auto& e : v) put(o, e);
}
// (a record is read within its own bytes: one made wrong, a count that ran past them, read on into the heap until it met an
// unmapped page, a crash in program_cache_load. Past the end, bad is set, the gets give zeros, and the record is left out)
struct Reader {
    const uint8_t* p;
    const uint8_t* end;
    bool bad = false;
    bool has(uint64_t n) {
        if (!bad && n > (uint64_t)(end - p)) bad = true;
        return !bad;
    }
    template <class T> T get() {
        alignas(T) uint8_t b[sizeof(T)]{};
        if (has(sizeof(T))) {
            std::memcpy(b, p, sizeof(T));
            p += sizeof(T);
        }
        return *(T*)b;
    }
    /// a count of elements of size elem, no more than the bytes left could hold (0 when bad)
    uint64_t count(size_t elem) {
        const uint64_t n = get<uint64_t>();
        if (!bad && n > (uint64_t)(end - p) / (elem ? elem : 1)) bad = true;
        return bad ? 0 : n;
    }
    template <class V> void list(V& v) {
        const uint64_t n = count(sizeof(typename V::value_type));
        v.clear();
        v.reserve((size_t)n);
        for (uint64_t i = 0; i < n && !bad; i++) v.push_back(get<typename V::value_type>());
    }
};

/// (hookshot) A program record's head, what comes before its stages: written and read only here, so that program_cache_read and
/// program_cache_each read the same fields. program_cache_each read only the first ones and took the mesh fallback's five words
/// for the stage count: no kept program reached the prediction (vk_predict.cpp, "predicted 0 pipelines")
void put_head(std::vector<uint8_t>& o, const Program& p) {
    put(o, (uint32_t)((p.compute ? 1 : 0) | (p.mesh ? 2 : 0) | (p.fallback ? 4 : 0) | (p.fallback_task ? 8 : 0) |
                      (p.fallback_indexed ? 16 : 0)));
    put_list(o, p.answers);
    put_list(o, p.questions);
    put_list(o, p.ptr_words);
    put(o, p.workgroup);
    put(o, p.shared_memory);
    put(o, (uint32_t)p.fallback_topology);
    put(o, p.fallback_vertices_per_workgroup);
    put(o, p.fallback_record_words);
    put(o, p.fallback_payload_words);
    put(o, p.fallback_task_threads);
}
void get_head(Reader& r, Program& p) {
    const uint32_t kind = r.get<uint32_t>();
    p.compute = (kind & 1) != 0, p.mesh = (kind & 2) != 0, p.fallback = (kind & 4) != 0, p.fallback_task = (kind & 8) != 0;
    p.fallback_indexed = (kind & 16) != 0;
    r.list(p.answers);
    r.list(p.questions);
    r.list(p.ptr_words);
    p.workgroup = r.get<std::array<uint32_t, 3>>();
    p.shared_memory = r.get<uint32_t>();
    p.fallback_topology = (VkPrimitiveTopology)r.get<uint32_t>();
    p.fallback_vertices_per_workgroup = r.get<uint32_t>();
    p.fallback_record_words = r.get<uint32_t>();
    p.fallback_payload_words = r.get<uint32_t>();
    p.fallback_task_threads = r.get<uint32_t>();
}

/// Shader::Info is plain data but for these members (the boost containers are heap vectors here, static_vector too);
/// they go on their own, the rest as it lies
void put_info(std::vector<uint8_t>& o, const Shader::Info& i) {
    put_bytes(o, &i, sizeof i);
    put_list(o, i.constant_buffer_descriptors);
    put_list(o, i.storage_buffers_descriptors);
    put_list(o, i.texture_buffer_descriptors);
    put_list(o, i.image_buffer_descriptors);
    put_list(o, i.texture_descriptors);
    put_list(o, i.image_descriptors);
    put(o, (uint64_t)i.legacy_stores_mapping.size());
    for (const auto& kv : i.legacy_stores_mapping) put(o, kv.first), put(o, kv.second);
    put(o, (uint64_t)i.handle_programs.size());
    for (const auto& h : i.handle_programs) put_list(o, h);
}
/// (hookshot) every descriptor array within kMaxDescriptorCount: the counts come from hookshot_programs.bin, and two of 2^31
/// wrapped the layout's sum to 0 (a push layout with billions of descriptors), and one made the binds loop that often
constexpr uint32_t kMaxDescriptorCount = 4096;
template <class Info> bool descriptor_counts_fit(const Info& i) {
    auto fit = [](const auto& list) {
        for (const auto& d : list)
            if (d.count > kMaxDescriptorCount) return false;
        return true;
    };
    return fit(i.constant_buffer_descriptors) && fit(i.storage_buffers_descriptors) && fit(i.texture_buffer_descriptors) &&
           fit(i.image_buffer_descriptors) && fit(i.texture_descriptors) && fit(i.image_descriptors);
}
void get_info(Reader& r, Shader::Info& i) {
    if (!r.has(sizeof i)) return;   // (left as constructed: the record is bad, and left out)
    alignas(Shader::Info) static thread_local uint8_t fresh[sizeof(Shader::Info)];
    std::memcpy(fresh, (const void*)&i, sizeof i);   // (those members as constructed, here)
    std::memcpy((void*)&i, r.p, sizeof i);
    r.p += sizeof i;
#define KEEP(m) std::memcpy((void*)&i.m, fresh + ((const uint8_t*)&i.m - (const uint8_t*)&i), sizeof i.m)
    KEEP(constant_buffer_descriptors);
    KEEP(storage_buffers_descriptors);
    KEEP(texture_buffer_descriptors);
    KEEP(image_buffer_descriptors);
    KEEP(texture_descriptors);
    KEEP(image_descriptors);
    KEEP(legacy_stores_mapping);
    KEEP(handle_programs);
#undef KEEP
    r.list(i.constant_buffer_descriptors);
    r.list(i.storage_buffers_descriptors);
    r.list(i.texture_buffer_descriptors);
    r.list(i.image_buffer_descriptors);
    r.list(i.texture_descriptors);
    r.list(i.image_descriptors);
    for (uint64_t n = r.count(2 * sizeof(Shader::IR::Attribute)); n && !r.bad; n--) {
        const auto k = r.get<Shader::IR::Attribute>();
        i.legacy_stores_mapping[k] = r.get<Shader::IR::Attribute>();
    }
    i.handle_programs.resize((size_t)r.count(sizeof(uint64_t)));   // (each at least its own count)
    for (auto& h : i.handle_programs) r.list(h);
    if (!descriptor_counts_fit(i)) r.bad = true;   // (left out, and translated again)
}

/// The record d of key as translation made it (to), from the file in (under mu when given): all of it, or its first limit bytes when
/// limit is not 0. Its head in the file is checked against the index's word, and a packed record is unpacked here, on the caller's
/// thread and outside the lock. False: no such record there (said, the first few times: translated again)
bool disk_read_record(FILE* in, std::mutex* mu, uint64_t key, const DiskRecord& d, std::vector<uint8_t>& to, size_t limit = 0) {
    std::vector<uint8_t> stored(d.size);
    uint64_t head[2]{};
    bool read;
    {
        std::unique_lock<std::mutex> lk;
        if (mu) lk = std::unique_lock<std::mutex>(*mu);
        read = _fseeki64(in, d.at - 16, SEEK_SET) == 0 && fread(head, 8, 2, in) == 2 &&
               (stored.empty() || fread(stored.data(), 1, stored.size(), in) == stored.size());
    }
    if (!read) return false;
    static std::atomic<int> logged{0};
    if (head[0] != key || head[1] != d.size) {
        if (logged++ < 20)
            logf("vk: program cache: no record of program %016llx at %lld as the index said: translated again", (unsigned long long)key,
                 (long long)d.at);
        return false;
    }
    if (stored.size() >= 4 && !(*(const uint32_t*)stored.data() & kKindZstd) && !limit) {   // (not packed: as read)
        to = std::move(stored);
        return true;
    }
    if (record_unpack(stored.data(), stored.size(), to, limit)) return true;
    if (logged++ < 20)
        logf("vk: program cache: the record of program %016llx at %lld does not unpack: translated again", (unsigned long long)key,
             (long long)d.at);
    return false;
}

void program_cache_save(Program& p, const std::vector<std::vector<uint32_t>>& spirv) {
    const auto t_fp = std::chrono::steady_clock::now();
    if (shader_key_on()) p.fp = program_fingerprint(p, spirv), program_fingerprinted(p.fp);
    st_finger_ns += std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t_fp).count();
    disk_init();
    if (!disk_on || spirv.size() != p.stages.size()) return;
    std::vector<uint8_t> o;
    o.reserve(256 << 10);
    put_head(o, p);
    put(o, (uint64_t)p.stages.size());
    for (size_t k = 0; k < p.stages.size(); k++) {
        const Stage& st = p.stages[k];
        put(o, st.nvn_stage);
        put(o, st.vk_stage);
        put_list(o, spirv[k]);
        put_list(o, st.c1);
        put_info(o, st.info);
    }
    std::vector<uint8_t> stored;   // (packed here, outside the lock)
    const auto t_pack = std::chrono::steady_clock::now();
    record_pack(o.data(), o.size(), stored);
    st_pack_ns += std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t_pack).count();
    uint32_t kind;
    std::memcpy(&kind, stored.data(), 4);
    if (kind & kKindZstd) {
        st_pack_raw += (int64_t)o.size(), st_pack_stored += (int64_t)stored.size();
        const int64_t n = ++st_pack_n;
        if (!(n % 2000))
            logf("vk: program cache: %lld records written packed, %lld MB -> %lld MB", (long long)n,
                 (long long)(st_pack_raw.load() >> 20), (long long)(st_pack_stored.load() >> 20));
    }
    const uint64_t head[2] = {p.key, stored.size()};
    const auto t_lock = std::chrono::steady_clock::now();
    std::lock_guard lk(disk_mu);
    const auto t_got = std::chrono::steady_clock::now();
    struct Wrote {
        std::chrono::steady_clock::time_point from, asked;
        ~Wrote() {
            const auto now = std::chrono::steady_clock::now();
            st_lockwait_ns += std::chrono::duration_cast<std::chrono::nanoseconds>(from - asked).count();
            st_write_ns += std::chrono::duration_cast<std::chrono::nanoseconds>(now - from).count();
        }
    } wrote{t_got, t_lock};
    _fseeki64(disk_out, 0, SEEK_END);
    const int64_t at = _ftelli64(disk_out);
    fwrite(head, 8, 2, disk_out);
    fwrite(stored.data(), 1, stored.size(), disk_out);
    fflush(disk_out);
    if (disk_idx) {   // (after the record: an index ahead of the file would name a record it does not have)
        std::vector<uint8_t> e;
        idx_put(e, p.key, stored.size(), kind);
        fwrite(e.data(), 1, e.size(), disk_idx);
        fflush(disk_idx);
    }
    // (the precompile's: nothing holds them but the file, and the game starts on them at once)
    if (disk_listing) disk_records[p.key].push_back({at + 16, stored.size(), kind});
}

/// The kept variants of key read from the file (in: a handle on it, used under mu when given) and made ready, to variants
void program_cache_read(FILE* in, std::mutex* mu, uint64_t key, const std::vector<DiskRecord>& recs,
                        std::vector<std::unique_ptr<Program>>& variants) {
    for (const DiskRecord& d : recs) {
        std::vector<uint8_t> data;
        if (!disk_read_record(in, mu, key, d, data)) continue;   // (the head checked against the index's word, a packed record unpacked)
        Reader r{data.data(), data.data() + data.size()};
        auto p = std::make_unique<Program>();
        p->key = key;
        get_head(r, *p);
        p->variant = answers_hash(*p);
        const uint64_t n = r.count(1);
        bool ok = !r.bad && n <= 8;   // (a program has at most a few stages)
        std::vector<std::vector<uint32_t>> all_spirv;   // (RX_VK_SHADER_KEY: for the fingerprint)
        for (uint64_t k = 0; ok && k < n; k++) {
            p->stages.emplace_back();
            Stage& st = p->stages.back();
            st.nvn_stage = r.get<int>();
            st.vk_stage = r.get<VkShaderStageFlagBits>();
            std::vector<uint32_t> spirv;
            r.list(spirv);
            r.list(st.c1);
            get_info(r, st.info);
            if (r.bad || spirv.empty()) {
                ok = false;
                break;
            }
            st.spirv_words = (uint32_t)spirv.size();
            st.module = make_module(spirv);
            ok = ok && st.module;
            if (shader_key_on()) all_spirv.push_back(std::move(spirv));
        }
        if (ok && shader_key_on()) p->fp = program_fingerprint(*p, all_spirv);
        ok = ok && answers_fit(*p, p->answers);   // (hookshot: an answer past the stages or their slots: not this record)
        if (!ok) {
            static std::atomic<int> logged{0};
            // Program owns the stage containers, but their Vulkan handles are not RAII-managed.
            for (Stage& st : p->stages) {
                if (st.module) {
                    vkDestroyShaderModule(dev.device, st.module, nullptr);
                    st.module = VK_NULL_HANDLE;
                }
            }
            if (r.bad && logged++ < 20)
                logf("vk: program cache: the record of program %016llx at %lld (%zu bytes) is not whole: left out, translated again",
                     (unsigned long long)key, (long long)d.at, d.size);
            continue;
        }
        p->ready.store(true, std::memory_order_release);
        variants.push_back(std::move(p));
        st_cache_hits++;
    }
}

/// (shader_mu held) the kept variants of key go to its list, ready, once
void program_cache_load(uint64_t key, std::vector<std::unique_ptr<Program>>& variants, bool keep = false) {
    disk_init();
    if (!disk_on) return;
    std::vector<DiskRecord> recs;
    {
        std::lock_guard lk(disk_mu);
        auto it = disk_records.find(key);
        if (it == disk_records.end()) return;
        if (keep) {   // (borrowed: still on disk for play)
            recs = it->second;
        } else {
            recs = std::move(it->second);
            disk_records.erase(it);
        }
    }
    PROF_EXACT();   // (from disk: a mesh program's too)
    program_cache_read(disk_in, &disk_mu, key, recs, variants);
}

// (Hookshot 53c8fa5a, pixl27, ported by hand) Cached programs read off the replay threads. A program's first draw of a session read its
// records from hookshot_programs.bin where it was drawn (ReadFile under shader_mu, then its shader modules made): as an area came in and
// while the camera turned to things not drawn yet, the replay thread and its workers stopped for it and for each other (a PC with less
// than 20 GB of RAM keeps only the compute programs from the start, so every graphics program goes this way once). A draw's pick now
// hands the read to the background workers, each with its own handle on the file, side by side, and gets a stand-in that is not ready:
// the draw waits for it as for a translation (where its targets already hold a picture it is left out for a frame; elsewhere until it
// is read, on the waiting thread itself when no worker has it yet) and picks again (vk_draw.cpp). Compute programs are read where
// they are dispatched, as before. RX_VK_ASYNC_LOAD=0: every read where it is asked for, as before
thread_local bool load_async_here = false;
std::mutex stand_ins_mu;
std::unordered_set<const Program*> stand_ins;
std::vector<std::unique_ptr<Program>> stand_ins_done;   // (shader_mu: kept, a draw may still hold one)
std::atomic<int64_t> st_async_loads{0}, st_async_ns{0}, st_async_variants{0};
bool async_loads_on() {
    static const bool on = !getenv("RX_VK_ASYNC_LOAD") || atoi(getenv("RX_VK_ASYNC_LOAD")) != 0;
    return on;
}
FILE* own_cache_handle() {
    static thread_local FILE* in = nullptr;
    static thread_local bool tried = false;
    if (!tried) {
        tried = true;
        if (!disk_path.empty()) in = fopen(disk_path.c_str(), "rb");
    }
    return in;
}
/// (shader_mu held) When key's records are still on disk: their read handed to a worker, and variants given the stand-in.
/// mesh_fallback: null for a graphics program; for a mesh program whether this GPU runs it as the compute fallback (what
/// mesh_program_locked's variants are told apart by), so that the mesh picks take the stand-in
bool program_cache_load_async(uint64_t key, std::vector<std::unique_ptr<Program>>& variants, const bool* mesh_fallback) {
    if (!load_async_here || !async_loads_on()) return false;
    disk_init();
    if (!disk_on) return false;
    auto recs = std::make_shared<std::vector<DiskRecord>>();
    {
        std::lock_guard lk(disk_mu);
        auto it = disk_records.find(key);
        if (it == disk_records.end()) return false;
        *recs = std::move(it->second);
        disk_records.erase(it);
    }
    auto stand_in = std::make_unique<Program>();
    stand_in->key = key;
    if (mesh_fallback) stand_in->mesh = !*mesh_fallback, stand_in->fallback = *mesh_fallback;
    Program* raw = stand_in.get();
    variants.push_back(std::move(stand_in));
    {
        std::lock_guard lk(stand_ins_mu);
        stand_ins.insert(raw);
    }
    jobs_push(
        [key, recs, raw] {
            const auto t0 = std::chrono::steady_clock::now();
            std::vector<std::unique_ptr<Program>> made;
            if (FILE* in = own_cache_handle()) program_cache_read(in, nullptr, key, *recs, made);
            else program_cache_read(disk_in, &disk_mu, key, *recs, made);
            st_async_variants += (int64_t)made.size();
            {
                std::lock_guard lk(shader_mu);
                auto& vs = programs[key];
                auto at = std::find_if(vs.begin(), vs.end(), [raw](const std::unique_ptr<Program>& p) { return p.get() == raw; });
                size_t pos = vs.size();
                if (at != vs.end()) {   // (what was read takes the stand-in's place, in the order the file has it)
                    pos = (size_t)(at - vs.begin());
                    stand_ins_done.push_back(std::move(*at));
                    vs.erase(at);
                }
                for (auto& p : made) vs.insert(vs.begin() + (ptrdiff_t)pos++, std::move(p));
            }
            raw->failed = true;   // (a stand-in: picked again once ready)
            raw->ready.store(true, std::memory_order_release);
            st_async_loads++;
            st_async_ns += std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count();
        },
        true, &raw->ready);
    return true;
}

void translate_into(Program& p, const NvnState& s, const Code* vsc, const Code* fsc, const Code* csc,
                    const uint8_t color_types[8]) {
    const auto t0 = std::chrono::steady_clock::now();
    QuestionsNoted noted{p};
    ptr_diag_reset();
    try {
        Shader::Backend::Bindings bindings{};
        int questions = 0;
        std::vector<std::vector<uint32_t>> kept;   // (each stage's SPIR-V, for the program cache)
        if (csc) {
            Env env{s, *csc, Shader::Stage::Compute};
            {   // (EvilOOT) where this program's storage buffer table is in c0 (NVN2's layout, not Maxwell's 0x310)
                uint32_t count = 0, end = 0;
                const uint32_t base = compute_ssbo_table(s, &count, &end);
                Shader::Optimization::g_nvn2_compute_ssbo_base = count ? base : 0;   // (no table found: Maxwell's, as before)
                Shader::Optimization::g_nvn2_compute_ssbo_count = count ? count : 16;
                Shader::Optimization::g_nvn2_compute_layout_end = count ? end : 0;
                // (RX_VK_MISS_LOG_PROG=<key prefix>: the miss log for that program only)
                static const char* only = getenv("RX_VK_MISS_LOG_PROG");
                char hex[24];
                snprintf(hex, sizeof hex, "%016llx", (unsigned long long)p.key);
                Shader::Optimization::g_nvn2_miss_log_this = !only || !strncmp(hex, only, strlen(only));
                // (RX_VK_ALL_GLOBAL_PROGS=<key prefix>[,...], a test: no access of those programs bound to a descriptor)
                bool all_global = false;
                if (const char* ag = getenv("RX_VK_ALL_GLOBAL_PROGS"))
                    for (const char* q = ag; *q;) {
                        const char* e = strchr(q, ',');
                        const size_t len = e ? (size_t)(e - q) : strlen(q);
                        if (len && !strncmp(hex, q, len)) all_global = true;
                        q = e ? e + 1 : q + len;
                    }
                Shader::Optimization::g_all_global_this = all_global;
                if (all_global) logf("vk: program %s: every memory access left global (RX_VK_ALL_GLOBAL_PROGS)", hex);
                Shader::Optimization::g_gm_port_this = key_listed(hex, "EDEN_NX2_GM_PORT_PROGS");
                if (Shader::Optimization::g_gm_port_this) logf("vk: program %s: the Fritchii tracking (EDEN_NX2_GM_PORT_PROGS)", hex);
            }
            struct ResetTable {
                ~ResetTable() {
                    Shader::Optimization::g_nvn2_compute_ssbo_base = 0, Shader::Optimization::g_nvn2_compute_ssbo_count = 16;
                    Shader::Optimization::g_nvn2_compute_layout_end = 0;
                    Shader::Optimization::g_all_global_this = false;
                    Shader::Optimization::g_gm_port_this = false;
                }
            } reset_table;
            auto t = translate(env, false);
            questions += env.texture_questions;
            oot_visual(t->program, csc->key);
            Shader::RuntimeInfo rt{};
            dump_ir(p, "compute", t->program);   // (before the SPIR-V: the programs it fails on are the ones to read)
            if (getenv("RX_VK_IR"))
                logf("vk: compute %016llx: workgroup %ux%ux%u, shared memory %u bytes, local memory %u", (unsigned long long)p.key,
                     t->program.workgroup_size[0], t->program.workgroup_size[1], t->program.workgroup_size[2],
                     t->program.shared_memory_size, t->program.local_memory_size);
            // (hookshot) The movie upscaler's dozen networks, on a card that cannot run them as the console does: their software matrix multiplies
            // took minutes each for AMD's compiler (the black screen with sound, Hookshot issue 26: JaredEzz's analysis) and the movies ran at 10 fps
            // (issues 38, 43). Left out, the last pass becomes a linear upscale of the movie (upscale_stub in vk_draw.cpp): the same picture at 60
            // fps, a little softer. The gameplay TAAU network stays. RX_VK_NETWORK_KEEP=<key prefixes>, "all": every one runs
            if (t->program.info.uses_cooperative_matrix) {
                static const std::string keep = getenv("RX_VK_NETWORK_KEEP") ? getenv("RX_VK_NETWORK_KEEP") : "fd029a317a9a4b94,9dc98871eb7fc101";   // (amd-fix: 9dc98871 resolves the dynamic-resolution scene to 2048x1152; left out, the 3D picture is black under the HUD)
                char hex[24];
                snprintf(hex, sizeof hex, "%016llx", (unsigned long long)p.key);
                bool kept_one = keep == "all";
                for (size_t at = 0; !kept_one && at < keep.size();) {
                    const size_t e = keep.find(',', at);
                    const std::string k = keep.substr(at, e == std::string::npos ? std::string::npos : e - at);
                    kept_one = !k.empty() && !strncmp(hex, k.c_str(), k.size());
                    at = e == std::string::npos ? keep.size() : e + 1;
                }
                if ((!kept_one && (Shader::Backend::SPIRV::mma_software || dev.props.vendorID != 0x10DE)) || !float16_shaders())
                    throw std::runtime_error("a network left out on this card");
            }
            const std::vector<uint32_t> spirv = Shader::Backend::SPIRV::EmitSPIRV(profile_compute(uint64_t(t->program.workgroup_size[0]) * t->program.workgroup_size[1] * t->program.workgroup_size[2]), rt, t->program, bindings);
            // (EvilOOT) RX_VK_DUMP_SPV=<folder>: the SPIR-V of the programs RX_VK_MISS_LOG_PROG names (all: unset), for spirv-val
            if (const char* dir = getenv("RX_VK_DUMP_SPV"); dir && Shader::Optimization::g_nvn2_miss_log_this) {
                char path[512];
                snprintf(path, sizeof path, "%s/%016llx.spv", dir, (unsigned long long)p.key);
                if (FILE* f = fopen(path, "wb")) fwrite(spirv.data(), 4, spirv.size(), f), fclose(f);
            }
            if (const char* d = getenv("RX_VK_IR")) {   // (the SPIR-V too, for spirv-val)
                char name[64];
                snprintf(name, sizeof name, "spv_%016llx.spv", (unsigned long long)p.key);
                if (strstr(d, name + 4 > name ? name + 4 : name) || true)
                    if (std::string(d).find(std::string(name + 4, 16)) != std::string::npos)
                        if (FILE* f = fopen(name, "wb")) fwrite(spirv.data(), 4, spirv.size(), f), fclose(f);
            }
            Stage st;
            st.nvn_stage = 5;
            st.info = t->program.info;
            st.module = make_module(spirv);
            kept.push_back(spirv);
            st.vk_stage = VK_SHADER_STAGE_COMPUTE_BIT;
            st.c1 = csc->c1;
            p.workgroup = {t->program.workgroup_size[0], t->program.workgroup_size[1], t->program.workgroup_size[2]};
            p.shared_memory = t->program.shared_memory_size;
            p.stages.push_back(std::move(st));
        } else {
            Env vs_env{s, *vsc, Shader::Stage::VertexB};
            auto vs = translate(vs_env, true);
            questions += vs_env.texture_questions;
            Shader::RuntimeInfo vrt{};
            if (!vs->program.info.stores[Shader::IR::Attribute::PointSize]) vrt.fixed_state_point_size = 1.0f;
            // (an attribute the draw leaves unset: build_graphics gives it a stream of (0, 0, 0, 1). It took Disabled here, under the
            // same key)
            for (int i = 0; i < 16; i++) vrt.generic_input_types[i] = attribute_type_of(s.vattr[i]);
            vrt.previous_stage_stores.mask.set();
            vrt.convert_depth_mode = host->depth_minus_w() != 0;
            // Deku Tree web (#455): with DontInline, NVIDIA's compiled vertex shader substitutes the grid-origin
            // load result for the grid dimensions in the coordinate clamps. The SPIR-V names the right result.
            constexpr uint64_t kDekuWebVertexCode = 0xb449bcdb69b36a8aull;
            vrt.inline_global_128_loads = dev.props.vendorID == 0x10DE && vsc->key == kDekuWebVertexCode;
            Stage v;
            v.nvn_stage = 0;
            const std::vector<uint32_t> vspirv = Shader::Backend::SPIRV::EmitSPIRV(profile(VK_SHADER_STAGE_VERTEX_BIT), vrt, vs->program, bindings);
            dump_ir(p, "vertex", vs->program);
            {   // (the programs that read the draw's parameters from the driver bank, each once)
                const auto& ld = vs->program.info.loads;
                const bool bi = ld[Shader::IR::Attribute::BaseInstance], bv = ld[Shader::IR::Attribute::BaseVertex],
                           di = ld[Shader::IR::Attribute::DrawID];
                static std::atomic<int> logged{0};
                if ((bi || bv || di) && logged++ < 64)
                    logf("vk: program %016llx reads the draw's%s%s%s", (unsigned long long)p.key, bv ? " base vertex" : "",
                         bi ? " base instance" : "", di ? " draw index" : "");
            }
            v.info = vs->program.info;
            v.module = make_module(vspirv);
            kept.push_back(vspirv);
            v.vk_stage = VK_SHADER_STAGE_VERTEX_BIT;
            v.c1 = vsc->c1;
            p.stages.push_back(std::move(v));
            if (fsc) {
                Env fs_env{s, *fsc, Shader::Stage::Fragment};
                auto fs = translate(fs_env, true);
                questions += fs_env.texture_questions;
                oot_visual(fs->program, fsc->key);
                Shader::RuntimeInfo frt{};
                frt.previous_stage_stores = vs->program.info.stores;
                for (int i = 0; i < 8; i++) frt.color_output_types[i] = static_cast<Shader::AttributeType>(color_types[i]);
                if (p.scene_tonemap) {   // (the HDR tone mapper row: PsychoV35; before the NaN guard, which then guards it)
                    const bool encoder = fsc->pq_fit;   // (else a scene mapping program: scene_tonemap_for)
                    const char* why = encoder ? Shader::Optimization::OutputEncodePass(fs->program)
                                              : Shader::Optimization::SceneToneMapPass(fs->program);
                    static std::atomic<int> told{0};
                    if (told++ < 64)
                        logf("vk: program %016llx: %s %s%s", (unsigned long long)p.key, encoder ? "output encoder" : "scene tone map",
                             why ? "left as the game's: " : "PsychoV35", why ? why : "");
                }
                static const bool nan_guard = !getenv("RX_VK_NAN_GUARD") || atoi(getenv("RX_VK_NAN_GUARD")) != 0;
                if (nan_guard) {
                    uint32_t float_targets = 0;
                    for (int i = 0; i < 8; i++)
                        if (frt.color_output_types[i] == Shader::AttributeType::Float) float_targets |= 1u << i;
                    Shader::Optimization::GuardFragmentOutputs(fs->program, float_targets);
                }
                const std::vector<uint32_t> fspirv = Shader::Backend::SPIRV::EmitSPIRV(profile(VK_SHADER_STAGE_FRAGMENT_BIT), frt, fs->program, bindings);
                dump_ir(p, "fragment", fs->program);
                Stage f;
                f.nvn_stage = 1;
                f.info = fs->program.info;
                f.module = make_module(fspirv);
                kept.push_back(fspirv);
                f.vk_stage = VK_SHADER_STAGE_FRAGMENT_BIT;
                f.c1 = fsc->c1;
                p.stages.push_back(std::move(f));
            }
        }
        for (const Stage& st : p.stages)
            if (!st.module) throw Shader::LogicError("vkCreateShaderModule failed");
        if (questions || answers_in || answers_order_in) record_answers(p, s);
        cbuf_diag_log(p, questions_in != nullptr);
        st_translated++;
        ptr_diag_log(p.key, csc ? "compute" : fsc ? "graphics" : "vertex");
        if (seed_capture) *seed_capture = std::move(kept);
        else program_cache_save(p, kept);
    } catch (const std::exception& e) {
        p.failed = true;
        const bool trial = forced && !forced->want.empty();   // (an answer seed_compute tries: it may well not translate)
        if (!trial) st_failed++;
        static std::atomic<int> logged;
        if (!trial && logged++ < 30) logf("vk: program %016llx not translated: %s", (unsigned long long)p.key, e.what());
    }
    st_translate_ns += std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count();
    p.ready.store(true, std::memory_order_release);
}

} // namespace

namespace {

/// The mesh registers of an NVN2 task / mesh pair as the Switch 2 driver sets them up (clc597.h SET_MESH_SHADER_A / B,
/// SET_MESH_INIT_SHADER), from their control sections: what Eden's recompiler sizes the stage buffer and outputs by
/// A program translated in play: what it was (the shader precompile leaves none of these to be met)
std::unordered_set<uint64_t> seed_keys;   // (RX_VK_SEED_CHECK=1: the seed's stages, for miss_note)
void miss_note(uint64_t key, const char* what, uint64_t a, uint64_t b, const NvnState& s, const uint8_t color_types[8], size_t others) {
    static std::atomic<int> told{0};
    if (told++ >= 1500) return;
    char attrs[20]{};
    for (int i = 0; i < 16; i++) attrs[i] = (char)('0' + (int)attribute_type_of(s.vattr[i]));
    logf("vk: in play: %s %016llx (%016llx%s %016llx%s), inputs %s, outputs %02x %02x %02x %02x %02x %02x %02x %02x, %zu other variants", what,
         (unsigned long long)key, (unsigned long long)a, seed_keys.count(a) ? "+" : "", (unsigned long long)b, seed_keys.count(b) ? "+" : "", attrs,
         color_types[0], color_types[1], color_types[2],
         color_types[3], color_types[4], color_types[5], color_types[6], color_types[7], others);
}

std::array<u32, 3> mesh_registers_of(const Code* task, const Code& mesh) {
    // (the control section's topology in GL's numbers: 3 triangles; 1 points, not lines. OoT's four mesh programs with a 1 (the grass
    // drawn into the 2400 x 2400 shadow map around Link) write one index byte per primitive, the primitive count = their vertex
    // count, and a point size. Read as lines, each joined vertex 2i to 2i + 1 of its meshlet: a mesh of long thin dark stripes on
    // the ground, the water and Link around him, on AMD; Hookshot issue 302)
    const uint32_t topology = mesh.topology == 3 ? 4 : mesh.topology == 1 ? 0 : mesh.topology;
    const uint32_t lines = task ? (task->payload_bytes + 127) / 128 : 0;
    // (the larger of the two for both: the control section's pair is not always vertices and primitives in that order. The door's
    // says 126 and 64, where its code writes 64 vertices and up to 128 primitives; held to 64, a meshlet's other primitives were
    // never output: holes in models and through the walls of the scene)
    const uint32_t most = std::max(mesh.max_vertices, mesh.max_primitives);
    return {(topology & 0xF) | (std::min(most, 0x100u) << 4) | (std::min(most, 0x100u) << 13),
            std::min(mesh.mesh_threads, 0x3Fu) << 20,
            (task ? std::min(task->mesh_threads, 0x3Fu) : 0) | (std::min(lines, 0x1FFu) << 12) |
                (std::min(lines, 0x1FFu) << 22)};
}

/// The stage whose banks a task / mesh program reads (its control section's stage when it is one of NVN's six)
int bank_stage(const Code& c) {
    return c.stage >= 0 && c.stage < kNvnStages ? c.stage : 0;   // (NVN2: task 6, mesh 7, with their own bindings)
}

void translate_mesh_into(Program& p, const NvnState& s, const Code* task, const Code& mesh, const Code* prim,
                         const Code* fsc, const uint8_t color_types[8]) {
    const auto t0 = std::chrono::steady_clock::now();
    QuestionsNoted noted{p};
    ptr_diag_reset();
    {   // (EvilOOT, RX_VK_MISS_LOG_PROG=<key prefix>: the miss log for that program only)
        static const char* only = getenv("RX_VK_MISS_LOG_PROG");
        char hex[24];
        snprintf(hex, sizeof hex, "%016llx", (unsigned long long)p.key);
        Shader::Optimization::g_nvn2_miss_log_this = !only || !strncmp(hex, only, strlen(only));
    }
    try {
        Shader::Backend::Bindings bindings{};
        std::vector<std::vector<uint32_t>> kept;   // (each stage's SPIR-V, for the program cache: mesh programs were never kept,
                                                   // so each was translated and its pipeline built in the middle of play, every run)
        const bool fallback = p.fallback;   // (no mesh shaders, or a task program on a GPU that runs those as compute: compute stages and a generated vertex stage)
        std::unique_ptr<Translation> task_t;
        const std::array<u32, 3> mesh_regs = mesh_registers_of(task, mesh);
        if (task) {
            Env env{s, *task, Shader::Stage::Task};
            env.set_mesh(mesh_regs, nullptr);
            task_t = translate(env, true, true);
            mesh_nocull(task_t->program, task->key);
            dump_ir(p, "task", task_t->program, task->key);
            Shader::RuntimeInfo rt{};
            rt.previous_stage_stores.mask.set();
            rt.mesh_fallback = fallback;
            rt.mesh_fallback_capacity = Shader::Backend::SPIRV::MESH_FALLBACK_CAPACITY;
            const std::vector<uint32_t> spirv = Shader::Backend::SPIRV::EmitSPIRV(profile(fallback ? VK_SHADER_STAGE_COMPUTE_BIT : VK_SHADER_STAGE_TASK_BIT_EXT), rt, task_t->program, bindings);
            kept.push_back(spirv);
            Stage st;
            st.nvn_stage = bank_stage(*task);
            st.info = task_t->program.info;
            st.module = make_module(spirv);
            st.vk_stage = fallback ? VK_SHADER_STAGE_COMPUTE_BIT : VK_SHADER_STAGE_TASK_BIT_EXT;
            st.c1 = task->c1;
            p.stages.push_back(std::move(st));
        }
        Env menv{s, mesh, Shader::Stage::Mesh};
        menv.set_mesh(mesh_regs, prim ? prim->sph : nullptr);
        auto mesh_t = translate(menv, true, true);
        dump_ir(p, "mesh", mesh_t->program, mesh.key);
        {
            static std::atomic<int> told{0};
            if (told++ < 400) {
                const auto& mi = mesh_t->program.mesh;
                char l[300];
                int k = snprintf(l, sizeof l, "vk: mesh %016llx: threads %u max v %u p %u payload %u, %zu vertex lines:", (unsigned long long)p.key,
                                 mesh_t->program.workgroup_size[0], mi.max_vertices, mi.max_primitives, mi.payload_words, mi.vertex_lines.size());
                for (const u32 line : mi.vertex_lines)
                    if (k < 270) k += snprintf(l + k, sizeof l - k, " %x", line);
                k += snprintf(l + k, sizeof l - k, "; %zu primitive", mi.primitive_lines.size());
                logf("%s", l);
            }
        }
        int questions = menv.texture_questions;
        Shader::RuntimeInfo mrt{};
        if (task_t) mrt.previous_stage_stores = task_t->program.info.stores;
        else mrt.previous_stage_stores.mask.set();
        mrt.convert_depth_mode = host->depth_minus_w() != 0;
        mrt.mesh_fallback = fallback;
        mrt.mesh_fallback_capacity = Shader::Backend::SPIRV::MESH_FALLBACK_CAPACITY;
        mrt.mesh_fallback_task = task_t != nullptr;
        // (LAPTOP1) the indexed form: triangles with no per-primitive lines only (their values would need a record a corner)
        const bool fb_indexed = fallback && fallback_indexed_on() && mesh_t->program.mesh.primitive_lines.empty() &&
                                mesh_t->program.mesh.Corners() == 3;
        mrt.mesh_fallback_indexed = fb_indexed;
        mrt.mesh_fallback_task_threads = task_t ? task_t->program.workgroup_size[0] : 0;
        const std::vector<uint32_t> mspirv = Shader::Backend::SPIRV::EmitSPIRV(profile(fallback ? VK_SHADER_STAGE_COMPUTE_BIT : VK_SHADER_STAGE_MESH_BIT_EXT), mrt, mesh_t->program, bindings);
        if (getenv("RX_VK_MESH_NOINLINE_ABOVE")) {   // (stream P5: the IR size the threshold is read against, with the SPIR-V's)
            size_t ir_n = 0;
            for (const Shader::IR::Block* b : mesh_t->program.blocks) ir_n += b->size();
            logf("vk: mesh stage: %zu IR instructions, %zu SPIR-V words (RX_VK_MESH_NOINLINE_ABOVE)", ir_n, mspirv.size());
        }
        kept.push_back(mspirv);
        Stage ms;
        ms.nvn_stage = bank_stage(mesh);
        ms.info = mesh_t->program.info;
        ms.module = make_module(mspirv);
        ms.vk_stage = fallback ? VK_SHADER_STAGE_COMPUTE_BIT : VK_SHADER_STAGE_MESH_BIT_EXT;
        ms.c1 = mesh.c1;
        p.stages.push_back(std::move(ms));
        if (fallback) {   // (the ordinary vertex stage that reads the mesh epilogue's records)
            const Shader::MeshInfo& mi = mesh_t->program.mesh;
            Shader::RuntimeInfo vrt{};
            vrt.mesh_fallback = true;
            vrt.mesh_fallback_vertex = true;
            vrt.mesh_fallback_capacity = Shader::Backend::SPIRV::MESH_FALLBACK_CAPACITY;
            vrt.convert_depth_mode = host->depth_minus_w() != 0;
            const Shader::Stage saved_stage{mesh_t->program.stage};
            // (the generated vertex stage has no descriptors of its own: its inputs are the records. Only the stores
            // (the outputs) are kept from the mesh program's info.)
            Shader::Info saved_info{std::move(mesh_t->program.info)};
            mesh_t->program.info = Shader::Info{};
            mesh_t->program.info.stores = saved_info.stores;
            mesh_t->program.stage = Shader::Stage::VertexB;
            for (const u32 line : mi.primitive_lines) {
                const auto attribute = static_cast<Shader::IR::Attribute>(line);
                if (Shader::IR::IsGeneric(attribute))
                    vrt.per_primitive_generics.set(Shader::IR::GenericAttributeIndex(attribute));
            }
            const std::vector<uint32_t> vspirv =
                Shader::Backend::SPIRV::EmitSPIRV(profile(VK_SHADER_STAGE_VERTEX_BIT), vrt, mesh_t->program, bindings);
            mesh_t->program.info = std::move(saved_info);
            mesh_t->program.stage = saved_stage;
            kept.push_back(vspirv);
            Stage v;
            v.nvn_stage = 0;
            v.vk_stage = VK_SHADER_STAGE_VERTEX_BIT;
            v.module = make_module(vspirv);
            v.c1 = mesh.c1;
            p.stages.push_back(std::move(v));
            const u32 topo{mesh.topology == 3 ? 4u : mesh.topology == 1 ? 0u : mesh.topology};
            p.fallback = true;
            p.fallback_task = task_t != nullptr;
            p.fallback_task_threads = task_t ? task_t->program.workgroup_size[0] : 1;
            p.fallback_topology = topo == 0 ? VK_PRIMITIVE_TOPOLOGY_POINT_LIST
                                 : topo == 1 ? VK_PRIMITIVE_TOPOLOGY_LINE_LIST
                                             : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
            p.fallback_vertices_per_workgroup = mi.max_primitives * mi.Corners();
            p.fallback_record_words = 1 + static_cast<u32>(mi.vertex_lines.size()) +
                                      static_cast<u32>(mi.primitive_lines.size());
            p.fallback_payload_words = mi.payload_words;
            p.fallback_indexed = fb_indexed;
        }
        if (fsc) {
            Env fenv{s, *fsc, Shader::Stage::Fragment};
            auto fs = translate(fenv, true);
            questions += fenv.texture_questions;
            Shader::RuntimeInfo frt{};
            // (what the mesh program stores, and its per-primitive generics: Eden's MakeRuntimeInfo)
            frt.previous_stage_stores = mesh_t->program.info.stores;
            for (const u32 line : mesh_t->program.mesh.primitive_lines) {
                const auto attribute = static_cast<Shader::IR::Attribute>(line);
                if (!Shader::IR::IsGeneric(attribute)) continue;
                const u32 index = Shader::IR::GenericAttributeIndex(attribute);
                if (fallback)   // (a vertex pipeline has no PerPrimitiveEXT: Flat the same values, as the generated stage writes them)
                    fs->program.info.interpolation[index] = Shader::Interpolation::Flat;
                else
                    frt.per_primitive_generics.set(index);
            }
            // (points: a generic the fragment program reads and the mesh program never writes is the point sprite's coordinate,
            // as the hardware replaces it. OoT's grass shadow reads its alpha mask at generic 5's (s, t): left at (0, 0, 0, 1),
            // each point was a filled square in the shadow map instead of a tuft)
            if (mesh_t->program.mesh.topology == 0)
                for (size_t i = 0; i < Shader::IR::NUM_GENERICS; i++)
                    if (fs->program.info.loads.Generic(i) && !mesh_t->program.info.stores.Generic(i))
                        frt.point_coord_generics.set(i);
            for (int i = 0; i < 8; i++) frt.color_output_types[i] = static_cast<Shader::AttributeType>(color_types[i]);
            const std::vector<uint32_t> fspirv = Shader::Backend::SPIRV::EmitSPIRV(profile(VK_SHADER_STAGE_FRAGMENT_BIT), frt, fs->program, bindings);
            kept.push_back(fspirv);
            Stage f;
            f.nvn_stage = 1;
            f.info = fs->program.info;
            f.module = make_module(fspirv);
            f.vk_stage = VK_SHADER_STAGE_FRAGMENT_BIT;
            f.c1 = fsc->c1;
            p.stages.push_back(std::move(f));
        }
        // (RX_VK_DUMP_MESH_SPV=<folder>: each stage's SPIR-V of the mesh programs translated, <key>_<n>_<stage>.spv, for
        // spirv-val; the fallback's compute and generated vertex stages too. A program the cache holds is not translated)
        if (const char* dir = getenv("RX_VK_DUMP_MESH_SPV"); dir && kept.size() == p.stages.size()) {
            static std::atomic<uint32_t> dumped{0};
            const uint32_t n = dumped++;
            for (size_t k = 0; k < kept.size(); k++) {
                const VkShaderStageFlags vs = p.stages[k].vk_stage;
                const char* name = vs == VK_SHADER_STAGE_COMPUTE_BIT     ? (p.fallback_task && k == 0 ? "task_cs" : "mesh_cs")
                                   : vs == VK_SHADER_STAGE_TASK_BIT_EXT  ? "task"
                                   : vs == VK_SHADER_STAGE_MESH_BIT_EXT  ? "mesh"
                                   : vs == VK_SHADER_STAGE_VERTEX_BIT    ? "vert"
                                   : vs == VK_SHADER_STAGE_FRAGMENT_BIT ? "frag"
                                                                         : "stage";
                char path[512];
                snprintf(path, sizeof path, "%s/%016llx_%u_%s.spv", dir, (unsigned long long)p.key, n, name);
                if (FILE* f = fopen(path, "wb")) fwrite(kept[k].data(), 4, kept[k].size(), f), fclose(f);
            }
        }
        for (const Stage& st : p.stages)
            if (!st.module) throw Shader::LogicError("vkCreateShaderModule failed");
        record_answers(p, s);   // (task questions not counted: kept conservative)
        cbuf_diag_log(p, questions_in != nullptr);
        (void)questions;
        ptr_diag_log(p.key, task ? "task+mesh" : "mesh");
        program_cache_save(p, kept);
        // (where its stages read their storage buffers: the driver bank layout of NVN2's stages 6 and 7)
        static std::atomic<int> logged_ssbo;
        for (const Stage& st : p.stages)
            if (!st.info.storage_buffers_descriptors.empty() && logged_ssbo++ < 12)
                logf("vk: mesh program %016llx, NVN stage %d: %zu storage buffers, first in c%u at %#x, base %#x",
                     (unsigned long long)p.key, st.nvn_stage, st.info.storage_buffers_descriptors.size(),
                     st.info.storage_buffers_descriptors[0].cbuf_index, st.info.storage_buffers_descriptors[0].cbuf_offset,
                     st.info.nvn_buffer_base);
        st_translated++;
    } catch (const std::exception& e) {
        p.failed = true;
        st_failed++;
        static std::atomic<int> logged;
        if (logged++ < 30) logf("vk: mesh program %016llx not translated: %s", (unsigned long long)p.key, e.what());
    }
    st_translate_ns += std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count();
    p.ready.store(true, std::memory_order_release);
}

/// An NVN2 mesh program: the stages that write the internal stage buffer are its task (attribute writes only, when
/// there are two) and mesh programs; a header-only stage, its per-primitive outputs (shader_lock held)
const Program* mesh_program_locked(const NvnState& s, const uint8_t color_types[8]) {
    if (!dev.mesh_shader && !dev.mesh_fallback) return nullptr;
    const std::vector<Code>& cs = codes_of(s);
    const Code *fsc = nullptr, *prim = nullptr, *task = nullptr, *mesh = nullptr;
    for (const Code& c : cs) {
        if (c.header_only) prim = &c;
        else if (c.stage == 6) task = &c;
        else if (c.stage == 7) mesh = &c;
        else if (c.stage == 1) fsc = &c;
    }
    static int logged;
    if (logged++ < 6) log_program_stages(s, "mesh draw");
    if (!mesh) return nullptr;
    const bool fallback = dev.uses_mesh_fallback(task != nullptr);   // (a task program too, where task + mesh draws run as compute: mesh_mode.h)
    const uint64_t key = mesh_key(task, *mesh, fsc, prim, color_types);
    auto& variants = programs[key];
    if (!program_cache_load_async(key, variants, &fallback)) program_cache_load(key, variants);
    const uint64_t codes[4] = {mesh->key, fsc ? fsc->key : 0, task ? task->key : 0, prim ? prim->key : 0};
    for (auto& p : variants)
        if (!p->codes[0]) std::memcpy(p->codes, codes, sizeof codes);
    for (auto& p : variants) {
        if (p->fallback != fallback || p->mesh == fallback) continue;   // (another GPU's: native or fallback)
        if (!p->ready.load(std::memory_order_acquire)) return p.get();
        if (p->failed) return nullptr;
        if (still_valid(s, *p)) return p.get();
    }
    miss_note(key, "mesh", mesh->key, fsc ? fsc->key : 0, s, color_types, variants.size());
    auto p = std::make_unique<Program>();
    p->key = key;
    p->mesh = !fallback;   // (not a native mesh program: a fallback one is an ordinary graphics pipeline)
    p->fallback = fallback;   // (no mesh shaders, or a task program on a GPU that runs those as compute: its stages are compute and vertex)
    std::memcpy(p->codes, codes, sizeof codes);
    Program* raw = p.get();
    variants.push_back(std::move(p));
    struct Job {
        Program* p;
        NvnState s;
        Code task, mesh, prim, fs;
        bool has_task, has_prim, has_fs;
        uint8_t ct[8];
    };
    auto job = std::make_shared<Job>();
    job->p = raw, job->s = s;
    job->has_task = task != nullptr, job->has_prim = prim != nullptr, job->has_fs = fsc != nullptr;
    if (task) job->task = *task;
    job->mesh = *mesh;
    if (prim) job->prim = *prim;
    if (fsc) job->fs = *fsc;
    std::memcpy(job->ct, color_types, 8);
    jobs_push([job] {
        translate_mesh_into(*job->p, job->s, job->has_task ? &job->task : nullptr, job->mesh,
                            job->has_prim ? &job->prim : nullptr, job->has_fs ? &job->fs : nullptr, job->ct);
    }, false, &raw->ready);   // (a draw that waits for it runs it at once if it is still queued: jobs_wait)
    return raw;
}

const Program* mesh_program_for(const NvnState& s, const uint8_t color_types[8]) {
    std::lock_guard lk(shader_mu);
    return mesh_program_locked(s, color_types);
}

} // namespace

namespace {
/// Picks by program and inputs (the replay thread's): draws mostly use programs seen a moment ago with the same
/// inputs; the variant search runs again only when those changed, and a variant chosen for its textures' types is
/// kept while the handles it was checked against are the same
struct Pick {
    const Program* p = nullptr;
    std::vector<uint32_t> handles;   // (at its answers' descriptors: their slots and the slots' versions)
    mkwvk::progmemo::Set valid;      // (HL_PROG_MEMO: the last vectors of `handles`' kind the variant was validated for)
};
// (HeyListen, HL_PROG_MEMO, on by default since 2026-11-18: main-PC castle-move A/B within noise, 80.9 vs 79.4 fps, program lookup
// ~1.74 vs ~1.68 ms; HL_PROG_MEMO=0 turns it off; prog_memo.h) a pick whose handles differ from its last ones is answered from the vectors the
// variant was validated for before, and a vector not among them is validated from the vector itself (one pass over the descriptors, not
// two). HL_PROG_MEMO_CHECK=1 (implies the switch): the reference (`still_valid`, the descriptors read again) is worked out on every
// memo answer, compared, and the reference used; the mismatches are counted, the first twelve logged, a line every 10 s.
// Left off: RX_VK_HANDLES_LIVE, RX_VK_REGISTER_AT_ONCE (the answers are read from other state then)
int prog_memo_mode() {
    static const int mode = [] {
        const char* c = getenv("HL_PROG_MEMO_CHECK");
        const char* e = getenv("HL_PROG_MEMO");
        const int v = c && *c && *c != '0' ? 2 : !e || (*e && *e != '0') ? 1 : 0;
        if (!v) return 0;
        if (getenv("RX_VK_HANDLES_LIVE") || getenv("RX_VK_REGISTER_AT_ONCE")) {
            logf("hl prog memo: left off (RX_VK_HANDLES_LIVE or RX_VK_REGISTER_AT_ONCE is set)");
            return 0;
        }
        logf("hl prog memo: the program picks' validated texture handles kept per pick, one pass over the descriptors%s (HL_PROG_MEMO=1)",
             v == 2 ? ", every memo answer compared with the reference pick (HL_PROG_MEMO_CHECK=1)" : "");
        return v;
    }();
    return mode;
}
void prog_memo_compare(bool memo, bool reference, int why) {
    static std::atomic<uint64_t> compared{0}, bad{0}, last_log{0};
    compared++;
    if (memo != reference && bad++ < 12)
        logf("hl prog memo check: MISMATCH (%s): memo says %s, the reference pick %s", why ? "vector not seen before, worked out in one pass" : "vector kept",
             memo ? "valid" : "not valid", reference ? "valid" : "not valid");
    const uint64_t now = (uint64_t)std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    uint64_t prev = last_log.load();
    if (prev == 0) last_log.compare_exchange_strong(prev, now);
    else if (now - prev >= 10000 && last_log.compare_exchange_strong(prev, now))
        logf("hl prog memo check: %llu memo answers compared, %llu mismatches", (unsigned long long)compared.load(),
             (unsigned long long)bad.load());
}
/// HL_PROG_MEMO: `answer_handles` with the slot words of prog_memo.h (and the descriptors read once)
void answer_handles_memo(const NvnState& s, const Program& p, std::vector<uint32_t>& out) {
    out.clear();
    for (const Program::Answer& a : p.answers) {
        const uint32_t w = mkwvk::progmemo::slot_word(answer_handle(s, p, a));
        out.push_back(w);
        out.push_back(texture_slot_version((int)(w & mkwvk::progmemo::kSlotMask)));
    }
}
/// `still_valid` from the vector `answer_handles_memo` made: the same compare, the descriptors not read again
bool still_valid_from(const Program& p, const std::vector<uint32_t>& now) {
    size_t i = 0;
    for (const Program::Answer& a : p.answers) {
        const uint32_t h = mkwvk::progmemo::handle_of(now[i]);
        i += 2;
        if (h && canonical_answer(p, a, answer_of(h, a.image)) != canonical_answer(p, a, a.type)) return false;
    }
    return true;
}
thread_local FlatMap<uint64_t, Pick> picks;   // (each recording thread's: program_pick has its own lock; hookshot: flat, flat_map.h)
uint64_t pick_inputs(const NvnState& s, const uint8_t color_types[8]) {
    uint64_t h = 0x9E37;
    for (int i = 0; i < 16; i++) h = h * 1099511628211ull ^ (uint64_t)s.vattr[i];
    h = h * 1099511628211ull ^ (uint64_t)s.nvattr;
    uint64_t ct = 0;
    std::memcpy(&ct, color_types, 8);
    return h * 1099511628211ull ^ ct;
}
void answer_handles(const NvnState& s, const Program& p, std::vector<uint32_t>& out) {
    out.clear();
    for (const Program::Answer& a : p.answers) {
        const uint32_t id = answer_handle(s, p, a) & 0xFFFFF;
        out.push_back(id);
        out.push_back(texture_slot_version((int)id));
    }
}
} // namespace

/// (hookshot) the bound program's stages and code keys, as "stage:key" words (RX_VK_SKIP_PROG's log)
/// (for logs) what the program's textures resolve to now
std::string program_textures(const NvnState& s, const Program& p) {
    std::string out;
    for (const Stage& st : p.stages)
        for (const auto& d : st.info.texture_descriptors) {
            const uint32_t h = descriptor_handle(s, st, d);
            nvn_tex t;
            nvn_view v;
            bool has_view = false;
            char b[160];
            const bool known = h && texture_of((int)(h & 0xFFFFF), &t, &v, &has_view);
            if (known)
                snprintf(b, sizeof b, " tex %#x %ux%ux%u fmt %#x target %d view %d", h, (unsigned)t.d.width, (unsigned)t.d.height, (unsigned)t.d.depth,
                         (unsigned)t.d.format, (int)t.d.target, (int)has_view);
            else
                snprintf(b, sizeof b, " tex %#x (not registered)", h);
            out += b;
        }
    return out;
}

std::string program_code_keys(const NvnState& s) {
    std::string out;
    if (!s.has_prog) return out;
    for (const Code& c : codes_of(s)) {
        char b[40];
        snprintf(b, sizeof b, " %u:%016llx", c.stage, (unsigned long long)c.key);
        out += b;
    }
    return out;
}

/// (hookshot) the bound compute program's code key (0: none): what "does not lower" names, for a rejected dispatch
uint64_t compute_code_key(const NvnState& s) {
    if (!s.has_prog) return 0;
    for (const Code& c : codes_of(s))
        if (c.stage == 5 && !c.header_only) return c.key;
    return 0;
}

/// The last answer for this serial, these stages, these bindings and these vertex inputs
bool prog_same(int kind, uint64_t serial, uint64_t stages, uint64_t bind, uint64_t reg, uint64_t ub, int nvattr,
               const uint32_t* vattr, const uint8_t* ct, int ckind, uint64_t cserial, uint64_t cstages, uint64_t cbind,
               uint64_t creg, uint64_t cub, int cnvattr, const uint32_t* cvattr, const uint8_t* cct) {
    if (kind != ckind || serial != cserial || stages != cstages || bind != cbind || reg != creg || ub != cub ||
        nvattr != cnvattr)
        return false;
    for (int i = 0; i < 16; i++)
        if (vattr[i] != cvattr[i]) return false;
    for (int i = 0; i < 8; i++)
        if (ct[i] != cct[i]) return false;
    return true;
}
uint64_t prog_stage_sig(const nvn_prog& p) {
    uint64_t h = (uint64_t)p.nstage << 32 | p.magic;
    for (int i = 0; i < 6; i++) h = h * 1099511628211ull ^ p.sd[i].data ^ (p.sd[i].control << 1);
    return h ^ p.serial;
}
// (hookshot) The stages whose bindings a graphics program's answers are read from, one bit a stage, when each answer is a handle in c2 of the
// stage itself (a handle program reads uniform memory, another bank other state): then the pick stands while those stages' textures,
// samplers and images do (NvnState::tex_gen), whatever else was bound. ~0: not so, the pick stands while nothing at all was bound anew
uint32_t answer_stage_mask(const Program& p) {
    uint32_t mask = 0;
    for (const Program::Answer& a : p.answers) {
        const Stage& st = p.stages[a.stage];
        if (st.nvn_stage < 0 || st.nvn_stage > 4) return ~0u;
        bool c2;
        if (a.image) {
            const auto& d = st.info.image_descriptors[a.desc];
            c2 = d.handle_program == ~0U && d.cbuf_index == 2;
        } else {
            const auto& d = st.info.texture_descriptors[a.desc];
            c2 = d.handle_program == ~0U && d.cbuf_index == 2 && (!d.has_secondary || d.secondary_cbuf_index == 2);
        }
        if (!c2) return ~0u;
        mask |= 1u << st.nvn_stage;
    }
    return mask;
}
struct ProgFast {
    bool on = false;
    int kind = 0;
    uint64_t serial = 0, stages = 0, bind = 0, reg = 0, ub = 0;
    int nvattr = 0;
    uint32_t vattr[16]{};
    uint8_t ct[8]{};
    const Program* p = nullptr;
    uint32_t amask = ~0u;           // (answer_stage_mask of p, ~0 for a compute program)
    uint64_t tex_gen[kNvnStages]{};   // (the stages' tex_gen it was kept at)
};
thread_local ProgFast prog_fast[2];

const Program* program_for(const NvnState& s, ProgramKind kind, const uint8_t color_types[8]) {
    if (!s.has_prog) return nullptr;
    if (kind == ProgramKind::Mesh) return mesh_program_for(s, color_types);
    {   // (the HDR tone mapper changed: the picks before it name the other variant of the scene mapping programs)
        static thread_local int tonemap_seen = -1;
        const int tonemap_now = scene_tonemap_on() ? 1 : 0;
        if (tonemap_now != tonemap_seen) {
            tonemap_seen = tonemap_now;
            picks.clear();
            prog_fast[0].on = prog_fast[1].on = false;
        }
    }
    const bool compute = kind == ProgramKind::Compute;
    static int64_t st_hit, st_none, st_differ, st_calls, st_by_tex;   // (logged now and then: how the cache does)
    if (++st_calls % 200000 == 0)
        logf("vk: program picks: %lld kept (%lld by the last picks' textures, a uniform buffer bound since), %lld new, %lld with other textures (of %lld); "
             "cached programs read by the workers: %lld (%lld variants, %.2f ms each)",
             (long long)st_hit, (long long)st_by_tex, (long long)st_none, (long long)st_differ, (long long)st_calls,
             (long long)st_async_loads.load(), (long long)st_async_variants.load(),
             st_async_loads.load() ? st_async_ns.load() / 1e6 / (double)st_async_loads.load() : 0.0);
    const uint64_t stages = prog_stage_sig(s.prog);
    const uint64_t bind = s.bind_gen, reg = registrations_generation(), ub = ub_generation();
    // (hookshot) the pair of the last picks stood only while nothing at all was bound anew, and OoT binds a uniform buffer for nearly every
    // draw: a draw of the same program with the same textures found its program through the full pick (the key, the answers' handles, a
    // compare). It stands now while the textures its answers are read from do (answer_stage_mask). RX_VK_PICK_BIND_GEN=1: as before
    static const bool by_bind = getenv("RX_VK_PICK_BIND_GEN") != nullptr;
    for (const ProgFast& f : prog_fast) {   // (the draw before this one, and the one that took turns with it)
        if (!(f.on && f.p && f.p->ready.load(std::memory_order_acquire) && !f.p->failed)) continue;
        uint64_t fbind = f.bind;
        bool by_tex = false;
        if (fbind != bind && !by_bind && !compute && f.amask != ~0u) {
            by_tex = true;
            for (int k = 0; k < kNvnStages; k++)
                if ((f.amask >> k & 1) && f.tex_gen[k] != s.tex_gen[k]) by_tex = false;
            if (by_tex) fbind = bind;
        }
        if (prog_same((int)kind, s.prog.serial, stages, bind, reg, ub, s.nvattr, s.vattr, color_types, f.kind, f.serial,
                      f.stages, fbind, f.reg, f.ub, f.nvattr, f.vattr, f.ct)) {
            st_by_tex += by_tex && f.bind != bind;
            return st_hit++, f.p;
        }
    }
    const uint64_t key = (compute ? 0x5EED : pick_inputs(s, color_types)) * 1099511628211ull ^ s.prog.serial;
    // (hookshot: held across program_pick below and written through after it, though an insert into the FlatMap picks would move it
    // (flat_map.h): nothing in between inserts into this thread's picks. program_pick takes shader_mu, which is not recursive,
    // so it cannot reach program_for again; a callback from it into the draw path would have to look pk up anew)
    Pick& pk = picks[key];
    auto keep = [&](const Program* p) {
        if (!p || !p->ready.load(std::memory_order_acquire) || p->failed) return p;
        if (!(prog_fast[0].on && prog_fast[0].p == p)) prog_fast[1] = prog_fast[0];
        ProgFast& f = prog_fast[0];
        f.on = true, f.kind = (int)kind, f.serial = s.prog.serial, f.stages = stages, f.bind = bind, f.reg = reg, f.ub = ub;
        f.nvattr = s.nvattr, f.p = p;
        f.amask = compute ? ~0u : answer_stage_mask(*p);
        std::memcpy(f.tex_gen, s.tex_gen, sizeof f.tex_gen);
        std::memcpy(f.vattr, s.vattr, sizeof f.vattr);
        std::memcpy(f.ct, color_types, sizeof f.ct);
        return p;
    };
    if (pk.p && pk.p->ready.load(std::memory_order_acquire) && !pk.p->failed) {
        if (pk.p->answers.empty()) return st_hit++, keep(pk.p);
        static thread_local std::vector<uint32_t> now;
        const int pm = prog_memo_mode();
        if (pm) answer_handles_memo(s, *pk.p, now);
        else answer_handles(s, *pk.p, now);
        if (now == pk.handles) return st_hit++, keep(pk.p);
        st_differ++;
        if (pm) {   // (HL_PROG_MEMO: a vector this variant was validated for stands; another is validated from itself, once)
            const bool kept = pk.valid.has(now);
            bool ok = kept || still_valid_from(*pk.p, now);
            if (pm == 2) {
                const bool reference = still_valid(s, *pk.p);
                prog_memo_compare(ok, reference, kept ? 0 : 1);
                ok = reference;
            }
            if (ok) {
                if (!kept) pk.valid.add(now);
                pk.handles.swap(now);
                return keep(pk.p);
            }
        } else if (still_valid(s, *pk.p)) {   // (other textures of the same types: the same variant)
            pk.handles.swap(now);
            return keep(pk.p);
        }
    } else {
        st_none++;
    }
    const Program* picked = program_pick(s, kind, color_types);
    if (picked && picked->ready.load(std::memory_order_acquire) && !picked->failed) {
        if (pk.p != picked) pk.valid.clear();
        pk.p = picked;
        if (prog_memo_mode()) answer_handles_memo(s, *picked, pk.handles);
        else answer_handles(s, *picked, pk.handles);
    } else {
        pk.valid.clear();
        pk.p = nullptr;
    }
    if (picks.size() > 65536) picks.clear();
    return keep(picked);
}

const Program* program_pick(const NvnState& s, ProgramKind kind, const uint8_t color_types[8]) {
    PROF_EXACT();   // (the picks' slow path: a translation, a cache read; PROF_PROGRAM samples the rest)
    const bool compute = kind == ProgramKind::Compute;
    std::lock_guard lk(shader_mu);
    const std::vector<Code>& cs = codes_of(s);
    const Code* stage_code[8]{};
    for (const Code& c : cs)
        if (!c.header_only) stage_code[c.stage] = &c;
    if (compute ? !stage_code[5] : !stage_code[0]) return nullptr;
    if (!compute && (stage_code[2] || stage_code[3] || stage_code[4])) {   // (geometry/tessellation: not translated)
        static int logged;
        if (logged++ < 40) log_program_stages(s, "dropped stages");
    }
    // the variants of these stages, for these vertex input types and colour output types
    const bool tonemap = !compute && scene_tonemap_for(stage_code[1]);
    const uint64_t key = compute ? stage_code[5]->key : graphics_key(*stage_code[0], stage_code[1], s.vattr, color_types, tonemap);
    auto& variants = programs[key];
    if (compute || !program_cache_load_async(key, variants, nullptr)) program_cache_load(key, variants);
    const uint64_t codes[4] = {stage_code[compute ? 5 : 0]->key, !compute && stage_code[1] ? stage_code[1]->key : 0, 0, 0};
    for (auto& p : variants)
        if (!p->codes[0]) std::memcpy(p->codes, codes, sizeof codes);
    for (auto& p : variants) {
        if (!p->ready.load(std::memory_order_acquire)) return p.get();   // (being translated)
        if (p->failed) return nullptr;
        if (still_valid(s, *p)) return p.get();
    }
    miss_note(key, compute ? "compute" : "graphics", stage_code[compute ? 5 : 0]->key, stage_code[1] ? stage_code[1]->key : 0, s, color_types,
              variants.size());
    auto p = std::make_unique<Program>();
    p->key = key;
    p->compute = compute;
    p->scene_tonemap = tonemap;
    std::memcpy(p->codes, codes, sizeof codes);
    Program* raw = p.get();
    variants.push_back(std::move(p));
    static const bool sync = getenv("RX_VK_SYNC_SHADERS") != nullptr;
    if (compute || sync) {   // (compute: dispatches are never left out, so they are translated where they are)
        translate_into(*raw, s, stage_code[0], stage_code[1], compute ? stage_code[5] : nullptr, color_types);
        return raw->failed ? nullptr : raw;
    }
    struct Job {
        Program* p;
        NvnState s;
        Code vs, fs;
        bool has_fs;
        uint8_t ct[8];
    };
    auto job = std::make_shared<Job>();
    job->p = raw, job->s = s, job->vs = *stage_code[0], job->has_fs = stage_code[1] != nullptr;
    if (job->has_fs) job->fs = *stage_code[1];
    std::memcpy(job->ct, color_types, 8);
    jobs_push([job] { translate_into(*job->p, job->s, &job->vs, job->has_fs ? &job->fs : nullptr, nullptr, job->ct); }, false,
              &raw->ready);   // (as the mesh one: a waiting draw runs it, not every job queued before it)
    return raw;
}

void program_wait(const Program* p) {
    if (p && !p->ready.load(std::memory_order_acquire)) jobs_wait(p->ready);
}

/// (hookshot) Whether the environment variable var lists hex (key prefixes, comma-separated)
bool key_listed(const char* hex, const char* var) {
    const char* list = getenv(var);
    for (const char* q = list ? list : ""; *q;) {
        const char* e = strchr(q, ',');
        const size_t len = e ? (size_t)(e - q) : strlen(q);
        if (len && !strncmp(hex, q, len)) return true;
        q = e ? e + 1 : q + len;
    }
    return false;
}
bool shader_key_on() {
    static const bool on = !getenv("RX_VK_SHADER_KEY") || atoi(getenv("RX_VK_SHADER_KEY")) != 0;
    return on;
}
void program_load_async_here(bool on) { load_async_here = on; }
bool program_is_stand_in(const Program* p) {
    std::lock_guard lk(stand_ins_mu);
    return stand_ins.count(p) != 0;
}

uint64_t program_cache_stamp() { return disk_stamp(); }
/// (hookshot) How many program keys the program cache holds now (SIZE_MAX: it is off). vk_draw.cpp's prepare check compares it with
/// what the last prepare left there: a cache cut short or made again under another stamp (a start with other shader settings,
/// stopped before it prepared) has lost what the record says was prepared
size_t program_cache_kept() {
    disk_init();
    if (!disk_on) return SIZE_MAX;
    std::lock_guard lk(disk_mu);
    return disk_records.size();
}
/// (the precompile, before the game: vk_draw.cpp) the kept compute programs and those named, ready, each given to fn. The rest of the
/// game's programs stay on disk until a draw asks for one
size_t program_cache_load_some(const std::unordered_set<uint64_t>& wanted, const std::function<void(Program&)>& fn, bool computes,
                               bool fallbacks) {
    disk_init();
    // (read and made on several threads, each with a handle of its own on the file: one after the other, the few hundred records
    // (about 200 MB) were a second or more of the start before the first pipeline was built, a CPU or the disk at a time)
    std::vector<std::pair<uint64_t, std::vector<DiskRecord>>> work;
    if (disk_on) {
        std::lock_guard lk(disk_mu);
        for (auto it = disk_records.begin(); it != disk_records.end();) {
            // (fallbacks: and every program translated for the mesh fallback (kind 4), not only those play has drawn, whatever the
            // compute list says: their compute pipelines, made in play, took AMD up to 12 s each on first sight, the foliage and the
            // door white until then. Only a GPU without mesh shaders has such programs)
            if (wanted.count(it->first) ||
                (!it->second.empty() && ((computes && (it->second[0].kind & 1)) || (fallbacks && (it->second[0].kind & 4))))) {
                work.push_back({it->first, std::move(it->second)});
                it = disk_records.erase(it);
            } else {
                ++it;
            }
        }
    }
    std::vector<std::vector<std::unique_ptr<Program>>> made(work.size());
    std::atomic<size_t> next{0};
    const auto worker = [&] {
        FILE* in = fopen(disk_path.c_str(), "rb");
        for (;;) {
            const size_t i = next++;
            if (i >= work.size()) break;
            if (in) program_cache_read(in, nullptr, work[i].first, work[i].second, made[i]);
            else program_cache_read(disk_in, &disk_mu, work[i].first, work[i].second, made[i]);
        }
        if (in) fclose(in);
    };
    {
        const unsigned cpus = std::max(1u, std::thread::hardware_concurrency());
        std::vector<std::thread> threads;
        for (unsigned i = 1; i < std::min({cpus, 16u, (unsigned)work.size()}); i++) threads.emplace_back(worker);
        worker();
        for (std::thread& t : threads) t.join();
    }
    std::lock_guard lk(shader_mu);
    size_t n = 0;
    for (size_t i = 0; i < work.size(); i++) {
        auto& variants = programs[work[i].first];
        for (auto& p : made[i]) variants.push_back(std::move(p));
        for (auto& p : variants) n++, fn(*p);
    }
    return n;
}

/// (hookshot) Program key's kept variants made for fn, then let go (modules and layouts): the records stay for play
void program_cache_borrow(uint64_t key, const std::function<void(Program&)>& fn) {
    std::vector<std::unique_ptr<Program>> variants;
    program_cache_load(key, variants, true);
    for (auto& p : variants) {
        fn(*p);
        for (Stage& st : p->stages)
            if (st.module) vkDestroyShaderModule(dev.device, st.module, nullptr);
        if (p->layout) vkDestroyPipelineLayout(dev.device, p->layout, nullptr);
        if (p->set_layout) vkDestroyDescriptorSetLayout(dev.device, p->set_layout, nullptr);
    }
}

/// (hookshot, the prediction: vk_predict.cpp) every kept graphics program variant, read without making its modules
void program_cache_each(const std::function<void(const KeptProgram&)>& fn) {
    disk_init();
    if (!disk_on) return;
    std::vector<std::pair<uint64_t, DiskRecord>> all;
    {
        std::lock_guard lk(disk_mu);
        for (const auto& kv : disk_records)
            for (const DiskRecord& d : kv.second)
                if (!(d.kind & 1)) all.push_back({kv.first, d});
    }
    std::sort(all.begin(), all.end(), [](const auto& a, const auto& b) { return a.second.at < b.second.at; });   // (file order)
    KeptProgram k;
    for (const auto& [key, d] : all) {
        std::vector<uint8_t> data;
        if (!disk_read_record(disk_in, &disk_mu, key, d, data)) continue;
        Reader r{data.data(), data.data() + data.size()};
        Program p;
        p.key = key;
        get_head(r, p);   // (the whole head: reading past only part of it took the fallback's fields for the stage count)
        k.key = key, k.variant = answers_hash(p), k.mesh = p.mesh;
        const uint64_t n = r.count(1);
        k.stages.resize(n <= 8 ? n : 0);
        for (auto& [stage, spirv] : k.stages) {
            r.get<int>();
            stage = r.get<VkShaderStageFlagBits>();
            r.list(spirv);
            std::vector<uint8_t> c1;
            r.list(c1);
            Shader::Info info;
            get_info(r, info);
        }
        if (!r.bad && !k.stages.empty()) fn(k);
    }
}

// ---- (hookshot) Every shader of the game before it starts, as TotK Recomp's tools/prepare_shaders.py and totk.exe --prepare-shaders: the
// builder writes hookshot_shaders.bin (nx2/shader_census.py) from the archives, each program's stages, and here each is translated
// for the default state (nothing bound, float inputs and outputs) and kept in hookshot_programs.bin. What a draw then asks for is on
// disk, whatever part of the game it is first met in ----
namespace {
struct SeedStage {
    uint64_t key = 0;
    uint32_t stage = 0, end = 0;
    size_t control = 0, code = 0;
    uint8_t sph[sizeof(Shader::ProgramHeader)]{};
};
struct Seed {
    std::vector<uint8_t> blob;
    std::vector<SeedStage> stages;
    std::vector<std::vector<uint32_t>> programs;
    std::unordered_map<uint64_t, uint32_t> index;   // (a stage by its code key: the pipeline state list's programs)
} seed;
std::string beside_exe(const char* name) {
    char exe[MAX_PATH];
    const DWORD n = game_module_path(exe, MAX_PATH);
    std::string dir(exe, n);
    return dir.substr(0, dir.find_last_of("\\/") + 1) + name;
}
Code stage_of_seed(const SeedStage& st) {
    return parse_code(seed.blob.data() + st.control, std::vector<uint8_t>(seed.blob.begin() + (ptrdiff_t)st.code,
                                                                          seed.blob.begin() + (ptrdiff_t)st.code + st.end));
}
} // namespace

std::string seed_path() { return beside_exe("hookshot_shaders.bin"); }

size_t seed_open() {
    if (FILE* f = fopen(seed_path().c_str(), "rb")) {
        _fseeki64(f, 0, SEEK_END);
        seed.blob.resize((size_t)_ftelli64(f));
        _fseeki64(f, 0, SEEK_SET);
        if (seed.blob.size() < 16 || fread(seed.blob.data(), 1, seed.blob.size(), f) != seed.blob.size() ||
            memcmp(seed.blob.data(), "HKSEED01", 8))
            seed.blob.clear();
        fclose(f);
    }
    if (seed.blob.empty()) return 0;
    disk_init();
    disk_listing = true;
    size_t at = 16;
    // (hookshot) every count, size and index is checked against the file before it is used: a file cut short or made
    // wrong is no seed, never a read past it
    const size_t size = seed.blob.size();
    const auto u32 = [](size_t pos) { uint32_t v; std::memcpy(&v, seed.blob.data() + pos, 4); return v; };
    const auto bad = [] {
        seed.blob.clear(), seed.stages.clear(), seed.programs.clear(), seed.index.clear();
        disk_listing = false;
        return (size_t)0;
    };
    const uint32_t nprograms = u32(8), nstages = u32(12);
    if (nstages > (size - 16) / 20 || nprograms > (size - 16) / 4) return bad();
    seed.stages.resize(nstages);
    for (SeedStage& st : seed.stages) {
        if (size - at < 20) return bad();
        const uint32_t csize = u32(at + 12), bytes = u32(at + 16);
        if (csize > size - at - 20 || bytes > size - at - 20 - csize) return bad();
        st.stage = u32(at + 8);
        st.control = at + 20;
        st.code = st.control + csize;
        at = st.code + bytes;
        if (csize < kControlSize || !control_end(seed.blob.data() + st.control, &st.end) || st.end > bytes) {
            st.end = 0;   // (not one this game's programs can be)
            continue;
        }
        st.key = code_key(seed.blob.data() + st.control, seed.blob.data() + st.code, st.end);
        seed_keys.insert(st.key);
        seed.index.emplace(st.key, (uint32_t)(&st - seed.stages.data()));
        std::memcpy(st.sph, seed.blob.data() + st.code, std::min<size_t>(sizeof st.sph, st.end));
    }
    seed.programs.resize(nprograms);
    for (auto& list : seed.programs) {
        if (size - at < 4) return bad();
        const uint32_t n = u32(at);
        if (n > (size - at - 4) / 4) return bad();
        list.resize(n);
        if (n) std::memcpy(list.data(), seed.blob.data() + at + 4, (size_t)n * 4);
        for (const uint32_t k : list)
            if (k >= nstages) return bad();
        at += 4 + (size_t)n * 4;
    }
    return seed.programs.size();
}

void seed_close() {
    seed = Seed{};
    disk_listing = false;
}


std::unique_ptr<Program> seed_translate(const SeedStage* const by_stage[8], const uint32_t attributes[16], const uint8_t color_types[8],
                                        uint64_t* key_out);

/// (hookshot) How many variants of key are in memory, made or read in already, their variant hashes to *variants. They are kept
/// too, though disk_records no longer lists them: program_cache_load and program_cache_load_some take a key's records out as they
/// read them. By disk_records alone the prepare in play (prepare_background) translated again every program the precompile had
/// read, every kept compute program among them, and kept each a second time
size_t loaded_variants(uint64_t key, std::unordered_set<uint64_t>* variants) {
    std::lock_guard lk(shader_mu);
    const auto it = programs.find(key);
    if (it == programs.end()) return 0;
    size_t n = 0;
    for (const auto& p : it->second)
        if (p->ready.load(std::memory_order_acquire) && !p->failed) {
            n++;
            if (variants) variants->insert(p->variant);
        }
    return n;
}

// (the game's skinned models read their bone indices as unsigned integers from generic attributes 6 and 7: each vertex program that
// reads those is also made that way)
std::unique_ptr<Program> seed_program(size_t i, int inputs) {
    static const uint8_t no_types[8]{};
    uint32_t attributes[16]{};
    if (inputs) {
        nvn_va_st a{};
        a.fmt = NVN_FORMAT_RGBA8UI;
        std::memcpy(&attributes[6], &a, 4);
        if (inputs == 2) attributes[7] = attributes[6];
    }
    const SeedStage* by_stage[8]{};
    for (const uint32_t k : seed.programs[i]) {
        if (!seed.stages[k].end) return nullptr;
        by_stage[seed.stages[k].stage & 7] = &seed.stages[k];
    }
    const SeedStage* one = by_stage[5] ? by_stage[5] : by_stage[7] ? by_stage[7] : by_stage[0];
    if (!one) return nullptr;
    if (inputs) {   // (a variant only where it changes what the program reads)
        if (by_stage[5] || by_stage[7]) return nullptr;
        const auto read = [&](size_t g) {
            const auto used = reinterpret_cast<const Shader::ProgramHeader*>(by_stage[0]->sph)->vtg.InputGeneric(g);
            return used[0] || used[1] || used[2] || used[3];
        };
        if (!read(6) || (inputs == 2 && !read(7))) return nullptr;
    }
    return seed_translate(by_stage, attributes, no_types, nullptr);
}

/// The program of these seed stages for these vertex inputs and colour outputs, translated and kept (null: kept already, or it does
/// not translate); its key to *key_out
std::unique_ptr<Program> seed_translate(const SeedStage* const by_stage[8], const uint32_t attributes[16], const uint8_t color_types[8],
                                        uint64_t* key_out) {
    // the key first, from what the stages say of themselves: a program kept already is only read back
    Code head[8];   // (the back end's Code is a large object only once parsed)
    for (int k = 0; k < 8; k++)
        if (by_stage[k]) head[k].key = by_stage[k]->key, std::memcpy(head[k].sph, by_stage[k]->sph, sizeof head[k].sph);
    const Code* fs_head = by_stage[1] ? &head[1] : nullptr;
    const uint64_t key = by_stage[5] ? by_stage[5]->key
                         : by_stage[7] ? mesh_key(by_stage[6] ? &head[6] : nullptr, head[7], fs_head, nullptr, color_types)
                                       : graphics_key(head[0], fs_head, attributes, color_types);
    if (key_out) *key_out = key;
    bool have;
    {
        std::lock_guard lk(disk_mu);
        have = disk_records.count(key) != 0;
    }
    if (have || loaded_variants(key, nullptr)) return nullptr;
    Code code[8];
    for (int k = 0; k < 8; k++)
        if (by_stage[k]) {
            code[k] = stage_of_seed(*by_stage[k]);
            if (!code[k].ok) return st_failed++, nullptr;
        }
    auto blank = std::make_unique<NvnState>();
    blank->nvattr = 16;
    std::memcpy(blank->vattr, attributes, sizeof blank->vattr);
    auto p = std::make_unique<Program>();
    p->key = key;
    p->compute = by_stage[5] != nullptr;
    // (a program made at start-up from the seed, as play makes it: on a GPU without mesh shaders it is a fallback program, an ordinary
    // graphics pipeline with a vertex input state. It was marked native mesh too, and its pipelines were built with no vertex input
    // and no input assembly state (the validation layer's VUID-VkGraphicsPipelineCreateInfo-pStages-02097) and a static topology, which
    // the draws of the same program then used in place of the dynamic one: validation 07842 and 04879)
    const bool is_mesh = by_stage[7] != nullptr;
    if (is_mesh && !dev.mesh_shader && !dev.mesh_fallback) return nullptr;
    p->fallback = is_mesh && dev.uses_mesh_fallback(by_stage[6] != nullptr);
    p->mesh = is_mesh && !p->fallback;
    if (is_mesh)
        translate_mesh_into(*p, *blank, by_stage[6] ? &code[6] : nullptr, code[7], nullptr, by_stage[1] ? &code[1] : nullptr, color_types);
    else if (p->compute) {
        seed_cs_control = seed.blob.data() + by_stage[5]->control;
        translate_into(*p, *blank, nullptr, nullptr, &code[5], color_types);
        seed_cs_control = nullptr;
    } else
        translate_into(*p, *blank, &code[0], by_stage[1] ? &code[1] : nullptr, nullptr, color_types);
    return p;
}

bool seed_is_compute(size_t i) {
    for (const uint32_t k : seed.programs[i])
        if ((seed.stages[k].stage & 7) == 5) return true;
    return false;
}

uint64_t seed_compute_key(size_t i) {
    for (const uint32_t k : seed.programs[i])
        if ((seed.stages[k].stage & 7) == 5) return seed.stages[k].end ? seed.stages[k].key : 0;
    return 0;
}

// (hookshot) The seed's compute programs, each with its texture variants. A program's texture questions are answered in play by the
// textures bound (Program::answers), which nothing before the game knows; the questions themselves are few, so each is tried with every
// answer it can get, and an answer that changes the SPIR-V makes a variant. Variants of two answers and more are taken fewest first, up
// to cap: one of them is the variant play makes, which still_valid then finds kept. All go to hookshot_programs.bin, as play keeps them,
// and each new one is given to made (its modules live until it returns)
SeedVariants seed_compute(size_t i, size_t cap, const std::function<void(Program&)>& made) {
    static const uint8_t no_types[8]{};
    SeedVariants r;
    const SeedStage* cs = nullptr;
    for (const uint32_t k : seed.programs[i])
        if ((seed.stages[k].stage & 7) == 5) cs = &seed.stages[k];
    if (!cs || !cs->end) return r;
    // (the variants kept already, by play or an earlier prepare: the others are
    // still asked for, as a kept base says nothing of them)
    std::unordered_set<uint64_t> variants;
    {
        std::vector<DiskRecord> kept;
        {
            std::lock_guard lk(disk_mu);
            if (auto it = disk_records.find(cs->key); it != disk_records.end()) kept = it->second;
        }
        for (const DiskRecord& d : kept) {
            std::vector<uint8_t> data;
            if (!disk_read_record(disk_in, &disk_mu, cs->key, d, data, 1 << 16)) continue;   // (the answers come first)
            Reader rd{data.data(), data.data() + data.size()};
            Program q;
            rd.get<uint32_t>();
            rd.list(q.answers);
            if (!rd.bad) variants.insert(answers_hash(q));
        }
    }
    loaded_variants(cs->key, &variants);
    const size_t had = variants.size();
    const Code code = stage_of_seed(*cs);
    if (!code.ok) return st_failed++, r.failed = true, r;
    auto blank = std::make_unique<NvnState>();
    blank->nvattr = 16;
    seed_cs_control = seed.blob.data() + cs->control;
    struct Reset { ~Reset() { seed_cs_control = nullptr, forced = nullptr, seed_capture = nullptr; } } reset;
    Forced f;
    uint32_t count = 0, end = 0;
    f.lo = compute_ssbo_table(*blank, &count, &end) + 16 * count;   // (the texture handles follow the storage buffers)
    f.hi = end;
    struct Try {
        std::unique_ptr<Program> p;
        std::vector<std::vector<uint32_t>> spirv;
        std::vector<std::pair<uint32_t, uint8_t>> asked;
    };
    const auto run = [&](std::map<std::pair<uint32_t, uint8_t>, uint8_t> want) {
        Try t;
        f.asked.clear();
        f.want = std::move(want);
        t.p = std::make_unique<Program>();
        t.p->key = cs->key;
        t.p->compute = true;
        forced = &f, seed_capture = &t.spirv;
        translate_into(*t.p, *blank, nullptr, nullptr, &code, no_types);
        forced = nullptr, seed_capture = nullptr;
        t.asked = f.asked;
        return t;
    };
    const auto drop = [](Try& t) {
        for (Stage& st : t.p->stages)
            if (st.module) vkDestroyShaderModule(dev.device, st.module, nullptr), st.module = VK_NULL_HANDLE;
    };
    std::vector<Try> kept;
    kept.push_back(run({}));
    if (kept[0].p->failed) return drop(kept[0]), r.failed = true, r;
    const auto base_asked = kept[0].asked;
    const auto base_spirv = kept[0].spirv;
    r.questions = base_asked.size();
    // each question alone: the answers that change the SPIR-V
    std::vector<std::vector<uint8_t>> options(base_asked.size());
    for (size_t q = 0; q < base_asked.size(); q++) {
        const uint8_t kind = base_asked[q].second, plain = kind ? 0 : (uint8_t)Shader::TextureType::Color2D;
        for (uint8_t a = 0; a < (kind ? 2 : 9); a++) {
            if (a == plain) continue;
            Try t = run({{base_asked[q], a}});
            if (!t.p->failed && t.asked == base_asked && t.spirv != base_spirv && kept.size() < cap) {
                options[q].push_back(a);
                kept.push_back(std::move(t));
            } else {
                drop(t);
            }
        }
    }
    // then two answers and more, fewest first
    std::vector<size_t> open;
    for (size_t q = 0; q < options.size(); q++)
        if (!options[q].empty()) open.push_back(q);
    for (size_t n = 2; n <= open.size() && kept.size() < cap; n++) {
        std::vector<size_t> pick(n), choice(n);
        for (size_t k = 0; k < n; k++) pick[k] = k;
        for (;;) {   // (each n of the open questions, each answer of each)
            std::fill(choice.begin(), choice.end(), 0);
            for (;;) {
                if (kept.size() >= cap) break;
                std::map<std::pair<uint32_t, uint8_t>, uint8_t> want;
                for (size_t k = 0; k < n; k++) want[base_asked[open[pick[k]]]] = options[open[pick[k]]][choice[k]];
                Try t = run(std::move(want));
                if (!t.p->failed && t.asked == base_asked) kept.push_back(std::move(t));
                else drop(t);
                size_t k = 0;
                while (k < n && ++choice[k] == options[open[pick[k]]].size()) choice[k++] = 0;
                if (k == n) break;
            }
            if (kept.size() >= cap) break;
            size_t k = n;
            while (k > 0 && pick[k - 1] == open.size() - n + k - 1) k--;
            if (k == 0) break;
            pick[k - 1]++;
            for (size_t j = k; j < n; j++) pick[j] = pick[j - 1] + 1;
        }
    }
    r.capped = kept.size() >= cap;
    for (Try& t : kept) {
        if (variants.insert(t.p->variant).second) {
            program_cache_save(*t.p, t.spirv), r.variants++;
            if (made) made(*t.p);
        }
        drop(t);
    }
    r.kept = had && !r.variants;
    return r;
}


/// (RX_VK_STATE_LIST_DIAG) What the seed holds of one stage code key: -1 absent, else the stage it is (0 vertex, 1 fragment, 5 compute,
/// 6 task, 7 mesh)
int seed_stage_of(uint64_t code) {
    const auto it = seed.index.find(code);
    return it == seed.index.end() ? -1 : (int)(seed.stages[it->second].stage & 7);
}
/// (RX_VK_STATE_LIST_DIAG) why seed_variant_of's last call on this thread gave what it gave, and the descriptor lists of the program it
/// translated (texture and image counts of each stage, as "t/i,t/i")
thread_local const char* seed_why = "";
thread_local char seed_desc[64];
thread_local bool seed_fit = false;   // (the last seed_variant_of's answers fitted the translation's descriptors)
thread_local size_t seed_qused = 0;   // (the questions the translation took of those given)
thread_local size_t seed_other_answers = 0;   // (the probe's translation: how many answers it had)
bool seed_variant_fit() { return seed_fit; }
size_t seed_variant_other_mode(const uint64_t code[3], bool mesh, const uint32_t attributes[16], const uint8_t color_types[8],
                               const std::vector<uint8_t>& questions, const std::vector<uint8_t>& order, const std::vector<uint32_t>* pointer_words) {
    handle_tables_other_mode = true;
    seed_other_answers = ~size_t{0};
    seed_variant_of(code, mesh, attributes, color_types, questions, {}, &order, pointer_words);
    handle_tables_other_mode = false;
    return seed_fit ? seed_other_answers : ~size_t{0};   // (~0: it does not translate, or its answers do not fit either)
}
bool handle_tables_here() { return handle_tables_on(); }
const char* seed_variant_why(const char** desc, size_t* questions_used) {
    *desc = seed_desc, *questions_used = seed_qused;
    return seed_why;
}

/// (hookshot) a program of the pipeline state list (vk_draw.cpp): by its stages' code keys (graphics: vertex, fragment; mesh: mesh,
/// fragment, task), as the seed holds them, and the vertex input and colour output types it was drawn with
std::unique_ptr<Program> seed_program_of(const uint64_t code[3], bool mesh, const uint32_t attributes[16], const uint8_t color_types[8],
                                         uint64_t* key_out) {
    *key_out = 0;
    const SeedStage* by_stage[8]{};
    const int want[3] = {mesh ? 7 : 0, 1, mesh ? 6 : -1};
    for (int k = 0; k < 3; k++) {
        if (!code[k]) continue;
        const auto it = seed.index.find(code[k]);
        if (want[k] < 0 || it == seed.index.end()) return nullptr;
        const SeedStage& st = seed.stages[it->second];
        if ((int)(st.stage & 7) != want[k]) return nullptr;
        by_stage[want[k]] = &st;
    }
    if (!by_stage[want[0]]) return nullptr;
    return seed_translate(by_stage, attributes, color_types, key_out);
}
const Program* seed_variant_of(const uint64_t code[3], bool mesh, const uint32_t attributes[16], const uint8_t color_types[8],
                               const std::vector<uint8_t>& questions, const std::vector<Program::Answer>& answers,
                               const std::vector<uint8_t>* order, const std::vector<uint32_t>* pointer_words) {
    seed_why = "stage not in the seed", seed_desc[0] = 0, seed_fit = false;
    const SeedStage* by_stage[8]{};
    const int want[3] = {mesh ? 7 : 0, 1, mesh ? 6 : -1};
    for (int k = 0; k < 3; k++) {
        if (!code[k]) continue;
        const auto it = seed.index.find(code[k]);
        if (want[k] < 0 || it == seed.index.end()) return nullptr;
        const SeedStage& st = seed.stages[it->second];
        if ((int)(st.stage & 7) != want[k]) return nullptr;
        by_stage[want[k]] = &st;
    }
    if (!by_stage[want[0]]) return nullptr;
    Code code_of[8];
    for (int k = 0; k < 8; k++)
        if (by_stage[k]) {
            code_of[k] = stage_of_seed(*by_stage[k]);
            if (!code_of[k].ok) return seed_why = "stage code does not parse", nullptr;
        }
    const Code* fs = by_stage[1] ? &code_of[1] : nullptr;
    auto blank = std::make_unique<NvnState>();
    blank->nvattr = 16;
    std::memcpy(blank->vattr, attributes, sizeof blank->vattr);
    auto p = std::make_unique<Program>();
    p->scene_tonemap = !mesh && scene_tonemap_for(fs);
    p->key = mesh ? mesh_key(by_stage[6] ? &code_of[6] : nullptr, code_of[7], fs, nullptr, color_types)
                  : graphics_key(code_of[0], fs, attributes, color_types, p->scene_tonemap);
    if (mesh && !dev.mesh_shader && !dev.mesh_fallback) return seed_why = "mesh program, GPU has neither mesh shaders nor the fallback", nullptr;
    p->fallback = mesh && dev.uses_mesh_fallback(by_stage[6] != nullptr);   // (as play makes it, mesh_program_locked: a fallback one is an ordinary graphics pipeline)
    p->mesh = mesh && !p->fallback;
    p->codes[0] = code[0], p->codes[1] = code[1], p->codes[2] = code[2];
    questions_in = &questions, questions_at = 0, answers_in = order ? nullptr : &answers, answers_order_in = order, answers_order_fit = true;
    ptr_in = pointer_words;
    struct Reset { ~Reset() { questions_in = nullptr, answers_in = nullptr, answers_order_in = nullptr, ptr_in = nullptr; } } reset;
    if (mesh) translate_mesh_into(*p, *blank, by_stage[6] ? &code_of[6] : nullptr, code_of[7], nullptr, fs, color_types);
    else translate_into(*p, *blank, &code_of[0], fs, nullptr, color_types);
    if (p->failed) return seed_why = "translation failed", nullptr;
    seed_qused = questions_at;
    seed_fit = order ? answers_order_fit : answers_fit(*p, answers);
    seed_why = seed_fit ? "translated, answers fit" : "translated, answers do not fit the descriptor lists";
    {
        size_t at = 0;
        for (size_t k = 0; k < p->stages.size() && at + 12 < sizeof seed_desc; k++)
            at += (size_t)snprintf(seed_desc + at, sizeof seed_desc - at, "%s%zu/%zu", k ? "," : "", p->stages[k].info.texture_descriptors.size(),
                                   p->stages[k].info.image_descriptors.size());
    }
    if (handle_tables_other_mode) {   // (a probe of the diagnostics: what the translation of the other kind of GPU has; kept nowhere)
        for (Stage& st : p->stages)
            if (st.module) vkDestroyShaderModule(dev.device, st.module, nullptr);
        seed_other_answers = p->answers.size();
        return nullptr;
    }
    std::lock_guard lk(shader_mu);
    auto& variants = programs[p->key];
    for (auto& v : variants)
        if (v->variant == p->variant && v->mesh == p->mesh && v->fallback == p->fallback && v->ready.load(std::memory_order_acquire) &&
            !v->failed) {
            for (Stage& st : p->stages)
                if (st.module) vkDestroyShaderModule(dev.device, st.module, nullptr);
            return v.get();
        }
    variants.push_back(std::move(p));
    return variants.back().get();
}

const Program* program_find(uint64_t key, uint64_t variant) {
    std::lock_guard lk(shader_mu);
    auto it = programs.find(key);
    if (it == programs.end()) return nullptr;
    for (auto& p : it->second)
        if (p->variant == variant && p->ready.load(std::memory_order_acquire) && !p->failed) return p.get();
    return nullptr;
}

bool program_variant_kept(uint64_t key, uint64_t variant) {
    std::unordered_set<uint64_t> have;
    loaded_variants(key, &have);
    if (have.count(variant)) return true;
    std::vector<DiskRecord> kept;
    {
        std::lock_guard lk(disk_mu);
        const auto it = disk_records.find(key);
        if (it == disk_records.end() || !disk_in) return false;
        kept = it->second;
    }
    for (const DiskRecord& d : kept) {
        std::vector<uint8_t> data;
        if (!disk_read_record(disk_in, &disk_mu, key, d, data, 1 << 16)) continue;   // (the answers come first)
        Reader rd{data.data(), data.data() + data.size()};
        Program q;
        rd.get<uint32_t>();
        rd.list(q.answers);
        if (!rd.bad && answers_hash(q) == variant) return true;
    }
    return false;
}

void shader_stats(int64_t* translated, int64_t* failed) {
    static int64_t hits_logged;
    if (st_cache_hits.load() >= hits_logged + 500) logf("vk: %lld programs from the program cache", (long long)(hits_logged = st_cache_hits.load()));
    *translated = st_translated, *failed = st_failed;
}
double shader_translate_ms() {
    return st_translate_ns.load() / 1e6;
}
/// (the preparation's profile, in seconds of thread time: the translation as a whole, then what it holds of the driver's shader modules, the cache's fingerprints, packing, the wait for the program cache's file and the writes to it)
void shader_profile(double out[6]) {
    out[0] = st_translate_ns.load() / 1e9, out[1] = st_module_ns.load() / 1e9, out[2] = st_finger_ns.load() / 1e9;
    out[3] = st_pack_ns.load() / 1e9, out[4] = st_lockwait_ns.load() / 1e9, out[5] = st_write_ns.load() / 1e9;
}

void program_released(const nvn_prog* p) {
    if (!p) return;
    std::lock_guard lk(shader_mu);
    codes.erase(p->serial);
}

} // namespace mkwvk
