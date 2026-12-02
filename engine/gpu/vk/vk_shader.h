// Copyright (C) 2026 Sacrappy

// NVN2 programs as SPIR-V modules (vk_shader.cpp) and what the pipelines need of them.
#pragma once

#include <array>
#include <atomic>
#include <functional>
#include <memory>
#include <string>
#include <unordered_set>
#include <vector>

#include "shader_recompiler/runtime_info.h"
#include "shader_recompiler/shader_info.h"

#include "vk_internal.h"
#include "vk_state.h"

namespace mkwvk {

struct Stage {
    int nvn_stage = 0;   // 0 vertex, 1 fragment, 5 compute (what its banks are read for)
    VkShaderStageFlagBits vk_stage = VK_SHADER_STAGE_VERTEX_BIT;
    VkShaderModule module = VK_NULL_HANDLE;
    Shader::Info info;
    std::vector<uint8_t> c1;   // its c1 constants (the code area's tail)
    uint32_t spirv_words = 0;  // (its SPIR-V's size, 32-bit words, for a program read back from the program cache; 0: not known)
};

/// A texture handle the stage reads from a storage buffer: its handle program (Shader::Info::handle_programs, Eden's
/// recompiler) run over the stage's constant banks and storage buffers as the draw has them. element is the descriptor
/// array element it computes, for a program that gives one handle per element of a table (Shader::HandleOp::Index)
uint32_t stage_handle(const NvnState& s, const Stage& st, uint32_t program, uint32_t element = 0);
/// The handles of elements 0 .. count-1 of such a table (one shadow map per light, say), into out: stage_handle for each,
/// with the constant words and storage buffer addresses the program reads read once
/// (key: the program's, for the log line that names which programs a table's count cuts)
void stage_handles(const NvnState& s, const Stage& st, uint32_t program, uint32_t count, uint32_t* out, uint64_t key = 0);

/// A translated program variant: its stages, in descriptor order. The pipeline layout and pipelines made for it live
/// in vk_pipeline.cpp (keyed by key).
struct Program {
    uint64_t key = 0;
    bool compute = false, failed = false;
    std::atomic<bool> ready{false};   // translated (graphics programs are translated on a worker: vk_jobs.h)
    std::vector<Stage> stages;
    std::array<uint32_t, 3> workgroup{1, 1, 1};
    uint32_t shared_memory = 0;
    // made by vk_pipeline.cpp at first use
    VkDescriptorSetLayout set_layout = VK_NULL_HANDLE;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    std::vector<VkDescriptorType> binding_types;   // by binding (what each descriptor write is)
    VkPipeline compute_pipeline = VK_NULL_HANDLE;
    // (the compute pipeline's build: 0 not started, 1 on a worker, 2 done (compute_pipeline made, or failed): vk_draw.cpp dispatch)
    std::atomic<int> compute_state{0};
    // (longshot #404) the optimizer's build of a compute_pipeline made without it first (Intel's one-at-a-time builds), bound in its
    // place once made: vk_draw.cpp compute_optimize. compute_pipeline stays for the session (a recording may hold it)
    std::atomic<VkPipeline> compute_optimized{VK_NULL_HANDLE};
    // (longshot #404) compute_pipeline was made without the optimizer before play (precompile_run): its first dispatch queues
    // compute_optimize. Not before: a start makes every kept compute program's, most never dispatched
    std::atomic<bool> optimize_owed{false};
    mutable std::atomic<bool> dispatched{false};   // (hookshot) noted in hookshot_computes.bin (vk_draw.cpp compute_note)
    bool push = false;             // its set is pushed (VK_KHR_push_descriptor)
    VkShaderStageFlags push_stages = 0;
    bool uses_render_area = false;
    bool uses_push = true;   // (a stage reads the push constants: render area or rescaling)
    bool mesh = false;              // task / mesh stages (VK_EXT_mesh_shader)
    bool scene_tonemap = false;     // (HeyListen, after Longshot ddb156df) its scene tone map is PsychoV35 (vk_shader.cpp scene_tonemap_for; in its key)
    // (hookshot) the GPU has no mesh shaders: the task and mesh stages are compute pipelines, and a generated vertex
    // stage reads the records they write. Its stages are (task,) mesh, vertex, fragment.
    bool fallback = false;
    bool fallback_task = false;   // (a task stage before the mesh stage: its payloads are per mesh workgroup)
    VkPrimitiveTopology fallback_topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    uint32_t fallback_vertices_per_workgroup = 1;   // (max primitives x corners: the records of one mesh workgroup)
    uint32_t fallback_record_words = 1;             // (validity, then the vertex and primitive lines)
    uint32_t fallback_payload_words = 0;
    uint32_t fallback_task_threads = 1;             // (mesh workgroups one task workgroup may start)
    bool fallback_indexed = false;   // (LAPTOP1, RX_VK_FALLBACK_INDEXED: a record a vertex, drawn indexed; MESH_FALLBACK_INDEX_WORDS)
    std::vector<VkPipeline> fallback_compute;       // (per stage: the mesh program's dispatches)
    // What the translator was told about the bound textures (when it asked: most texture instructions carry their
    // type themselves), by stage and texture descriptor: the variant stands while the textures still answer the same
    struct Answer {
        uint16_t stage, desc;
        uint8_t type;   // Shader::TextureType | 0x80 when the format is integer
        bool image = false;   // (hookshot) a storage image descriptor's: only whether its format is integer
    };
    std::vector<Answer> answers;
    uint64_t variant = 0;   // (a hash of the answers: key alone names all the variants of these stages)
    mutable std::atomic<int64_t> wm_sig{-1};   // (hookshot: what its write masks are made from, vk_draw.cpp program_wm_sig; -1: not asked yet)
    // (hookshot) how many buffer, image, texel view and sampled texture descriptors its stages have, packed (vk_draw.cpp
    // desc_counts_pack); ~0: not counted yet
    mutable std::atomic<uint64_t> desc_counts{~0ull};
    // (RENDER2, RX_VK_DESC_PARTIAL) 1: its texture, sampler and image handles are read from the driver banks only (no storage buffer, no table, no handle program),
    // so a draw after another uniform buffer bind rebuilds only the uniform buffers; 0: not; -1: not judged yet (vk_draw.cpp program_partial_ok)
    mutable std::atomic<int8_t> desc_partial{-1};
    // (hookshot) the translation's texture questions as answered, in the order asked: what makes this variant again with nothing
    // bound (the pipeline state list, vk_draw.cpp)
    std::vector<uint8_t> questions;
    // (hookshot) the constant buffer words the translation found to be pointers to memory the game made (Env::IsCbufStorageBufferPointer),
    // packed by ptr_word_pack: they decide which loads become storage buffer reads, so the descriptors the translation has. A pipeline
    // state list's variant, translated before the game with nothing bound, is given them back (state record version 2)
    std::vector<uint32_t> ptr_words;
    uint64_t codes[4]{};   // (hookshot) its stages' code keys: vertex (mesh), fragment, task, the header-only stage (the state list)
    // (hookshot, RX_VK_SHADER_KEY) a hash of what the driver compiles for this program: each stage's SPIR-V, the descriptor counts the
    // layout is made from, the push and vertex-input facts the pipeline reads. 0: not taken (switch off). The same program, translated by
    // another translator to the same SPIR-V, has the same one: vk_draw.cpp's ledger of what the driver compiled goes by it
    uint64_t fp = 0;
};

enum class ProgramKind { Graphics, Compute, Mesh };

/// The program variant for the bound state (translated at first use; null when it does not translate).
/// color_types: the attachments' Shader::AttributeType (Float / SignedInt / UnsignedInt), for the fragment outputs.
/// Graphics programs may come back not ready yet (translation queued): the draw leaves itself out or program_wait()s.
const Program* program_for(const NvnState& s, ProgramKind kind, const uint8_t color_types[8]);
uint64_t compute_code_key(const NvnState& s);   // (hookshot) the bound compute program's code key, 0: none
std::string program_textures(const NvnState& s, const Program& p);   // (hookshot, for logs)
std::string program_code_keys(const NvnState& s);   // (hookshot) " stage:key" for each of the bound program's codes
const Program* program_pick(const NvnState& s, ProgramKind kind, const uint8_t color_types[8]);   // (program_for without its cache)
void program_wait(const Program* p);
/// (Hookshot 53c8fa5a) draw() sets it around its pick: a pick there hands a cached program's read to the workers and gets a stand-in
void program_load_async_here(bool on);
/// (Hookshot 53c8fa5a) a cached program's stand-in: once ready (and failed), its records are read and the draw picks again
bool program_is_stand_in(const Program* p);
uint64_t program_cache_stamp();   // (what the kept programs and pipelines are good for)
size_t program_cache_kept();   // (hookshot) program keys in the cache now, SIZE_MAX: no cache
/// (hookshot) RX_VK_SHADER_KEY (default on, 0: off): programs get a fingerprint of what the driver compiles, and a start after a translator
/// change builds again only what the fingerprints say the driver has not seen (vk_draw.cpp, the compiled ledger)
bool shader_key_on();
/// (hookshot, RX_VK_SHADER_KEY) A program was translated here and has this fingerprint (vk_draw.cpp: the ledger lists it as seen, so that
/// the next start after a translator change can tell by a sample of programs how many of them come out differently)
void program_fingerprinted(uint64_t fp);
size_t program_cache_load_some(const std::unordered_set<uint64_t>& wanted, const std::function<void(Program&)>& fn,
                               bool computes = true, bool fallbacks = false);   // (computes: and every kept compute program)
/// The precompile of every shader of the game (hookshot_shaders.bin, from nx2/shader_census.py): how many programs it names, 0: none
size_t seed_open();
std::string seed_path();   // (hookshot_shaders.bin, beside the game)
void seed_close();
/// Program i of the seed, translated and kept for the default state (null: kept already, or it does not translate); its modules are yours
std::unique_ptr<Program> seed_program(size_t i, int inputs = 0);
bool seed_is_compute(size_t i);
uint64_t seed_compute_key(size_t i);   // (the key of seed program i's compute stage, as the program cache and hookshot_computes.bin know it; 0: none)
/// (hookshot) Seed program i, a compute program, kept in hookshot_programs.bin with every texture variant its questions can make (up
/// to cap variants); made is given each variant not kept before
struct SeedVariants {
    size_t variants = 0, questions = 0;
    bool kept = false, failed = false, capped = false;
};
SeedVariants seed_compute(size_t i, size_t cap, const std::function<void(Program&)>& made);
/// (hookshot, the prediction: vk_predict.cpp) a kept graphics program variant as hookshot_programs.bin has it: each stage's SPIR-V
struct KeptProgram {
    uint64_t key = 0, variant = 0;
    bool mesh = false;
    std::vector<std::pair<VkShaderStageFlagBits, std::vector<uint32_t>>> stages;
};
void program_cache_each(const std::function<void(const KeptProgram&)>& fn);
void program_cache_borrow(uint64_t key, const std::function<void(Program&)>& fn);   // (made for fn, then let go; still kept)
const Program* program_find(uint64_t key, uint64_t variant);
/// (hookshot) Whether the program cache or memory holds this variant of key already (the records are read as far as their answers)
bool program_variant_kept(uint64_t key, uint64_t variant);
/// (hookshot) The pipeline state list (vk_draw.cpp): a program by its stages' code keys (graphics: vertex, fragment; mesh: mesh,
/// fragment, task) and the vertex inputs and colour output types it was drawn with, from the seed (seed_open first): translated
/// and kept unless kept already (null then, or when it does not translate). *key_out: its key, 0 when a stage is not in the seed
std::unique_ptr<Program> seed_program_of(const uint64_t code[3], bool mesh, const uint32_t attributes[16], const uint8_t color_types[8],
                                         uint64_t* key_out);
/// (hookshot) The same for a program variant made by other textures' answers: translated with the answers given in the order asked
/// (Program::questions) and taking those answers (Program::answers); kept in memory for the precompile, and in the program cache.
/// Null when a stage is not in the seed or it does not translate
const Program* seed_variant_of(const uint64_t code[3], bool mesh, const uint32_t attributes[16], const uint8_t color_types[8],
                               const std::vector<uint8_t>& questions, const std::vector<Program::Answer>& answers,
                               const std::vector<uint8_t>* order = nullptr, const std::vector<uint32_t>* pointer_words = nullptr);
/// Whether the last seed_variant_of of this thread had as many descriptors as the answers it was given: a variant of the other layout's
/// stages (a mesh program recorded on a GPU that makes it with a fallback) is made then with the descriptors of this one, under its own hash
bool seed_variant_fit();
/// (RX_VK_STATE_LIST_DIAG) the same record translated as a GPU of the other kind would (handle tables on where this device has them off, off
/// where on), kept nowhere: the number of answers that translation has when it fits the record's order, else ~0
size_t seed_variant_other_mode(const uint64_t code[3], bool mesh, const uint32_t attributes[16], const uint8_t color_types[8],
                               const std::vector<uint8_t>& questions, const std::vector<uint8_t>& order, const std::vector<uint32_t>* pointer_words);
/// Whether this device translates with handle tables (descriptor arrays for a handle read from a table)
bool handle_tables_here();
/// (RX_VK_STATE_LIST_DIAG) the stage a code key is in the seed (-1: absent), and why the last seed_variant_of of this thread gave what it gave
int seed_stage_of(uint64_t code);
const char* seed_variant_why(const char** desc, size_t* questions_used);
/// The NVN stages of the bound program, for logs (stage field of each control section)
void log_program_stages(const NvnState& s, const char* why);
Shader::AttributeType attribute_type_of(uint32_t vattr);
Shader::TextureType handle_texture_type(uint32_t handle);
void shader_stats(int64_t* translated, int64_t* failed);
double shader_translate_ms();
void shader_profile(double out[6]);   // (the preparation's profile: vk_shader.cpp)
void program_released(const nvn_prog* p);

} // namespace mkwvk
