"""Exercise the actual generic upscale fallback without Vulkan or a GPU.

python tests/test_upscale_fallback.py [--source gpu/vk/vk_draw.cpp] [--cxx clang++]
Use --cxx g++ on Linux, or a configured Windows compiler shell. No SDK needed.
"""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = next(p for p in Path(__file__).resolve().parents if (p / 'gpu/vk/vk_draw.cpp').is_file())

def block(text, marker):
    start = text.index(marker)
    end = text.index('{', start) + 1
    depth = 1
    while depth:
        depth += (text[end] == '{') - (text[end] == '}')
        end += 1
    return text[start:end]

PREFIX = r'''
#define _CRT_SECURE_NO_WARNINGS

#include <algorithm>
#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_set>
#include <vector>

// Only the Vulkan declarations used by upscale_stub; no Vulkan SDK or runtime.
using VkCommandBuffer = uintptr_t;
using VkImage = uintptr_t;
using VkImageView = uintptr_t;
using VkPhysicalDevice = uintptr_t;
using VkFormat = uint32_t;
using VkFormatFeatureFlags = uint32_t;
using VkImageAspectFlags = uint32_t;
using VkImageType = uint32_t;
using VkImageViewType = uint32_t;
constexpr uint32_t VK_IMAGE_VIEW_TYPE_2D = 1;
using VkSampleCountFlagBits = uint32_t;
using VkImageLayout = uint32_t;
using VkFilter = uint32_t;
constexpr uint32_t VK_FORMAT_UNDEFINED = 0, VK_FORMAT_B10G11R11_UFLOAT_PACK32 = 122,
                   VK_FORMAT_E5B9G9R9_UFLOAT_PACK32 = 123, VK_FORMAT_R8G8B8A8_UNORM = 37,
                   VK_FORMAT_R16G16B16A16_SFLOAT = 97;
constexpr uint32_t VK_IMAGE_TYPE_2D = 1, VK_IMAGE_ASPECT_COLOR_BIT = 1, VK_SAMPLE_COUNT_1_BIT = 1,
                   VK_IMAGE_LAYOUT_GENERAL = 1, VK_FILTER_LINEAR = 1;
constexpr uint32_t VK_FORMAT_FEATURE_BLIT_SRC_BIT = 1, VK_FORMAT_FEATURE_BLIT_DST_BIT = 2,
                   VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT = 4,
                   VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT = 8, VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT = 16;
struct VkFormatProperties {
    VkFormatFeatureFlags optimalTilingFeatures{};
};
struct Subresource {
    uint32_t aspectMask{}, mipLevel{}, baseArrayLayer{}, layerCount{};
};
struct Offset {
    int32_t x{}, y{}, z{};
};
struct VkImageBlit {
    Subresource srcSubresource;
    Offset srcOffsets[2];
    Subresource dstSubresource;
    Offset dstOffsets[2];
};
constexpr int NVN_FORMAT_RGB9E5F = 64, NVN_FORMAT_R11G11B10F = 63;
constexpr unsigned NVN_TEXTURE_SWIZZLE_R = 2, NVN_TEXTURE_SWIZZLE_G = 3, NVN_TEXTURE_SWIZZLE_B = 4;
struct Desc {
    int target = 2, format = 64;
    unsigned width = 64, height = 32, depth = 1;
    unsigned swizzle_r = 2, swizzle_g = 3, swizzle_b = 4;
};
struct nvn_tex {
    Desc d;
    uint64_t gpu = 10, serial = 99;
};
struct nvn_view {};
struct NvnState {
    uint64_t tex[6][128]{}, img[6][32]{};
};
struct Texture {
    VkImage image = (VkImage)11;
    VkFormat format = VK_FORMAT_B10G11R11_UFLOAT_PACK32;
    unsigned width = 64, height = 32, depth = 1, layers = 1, levels = 1, skip = 0;
    VkImageType type = VK_IMAGE_TYPE_2D;
    VkImageAspectFlags aspect = VK_IMAGE_ASPECT_COLOR_BIT;
    bool bc = false;
    VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT;
};
Texture src, dst;
nvn_tex source, destination;
bool override_view = false, movie = false, pipeline_ok = true;
bool psycho = false;
bool missing_input_view = false, missing_output_view = false;
bool missing_storage = false, missing_sample = false, missing_linear = false;
unsigned blits = 0, typed_calls = 0, views = 0, movie_calls = 0, writes = 0;
struct {
    VkPhysicalDevice physical{};
} dev;
void cs_slot_counts(const NvnState &, uint32_t *t, uint32_t *i) { *t = *i = 1; }
bool texture_of(int h, nvn_tex *t, nvn_view *v, bool *hv) {
    assert(h == 1 || h == 2);
    *t = h == 1 ? source : destination;
    *v = {};
    *hv = override_view;
    return true;
}
Texture *texture_get(const nvn_tex *t, bool) { return t->gpu == 10 ? &src : &dst; }
void vkGetPhysicalDeviceFormatProperties(VkPhysicalDevice, VkFormat format, VkFormatProperties *p) {
    p->optimalTilingFeatures = VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT |
                               VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT |
                               VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT;
    if (missing_storage && (format == VK_FORMAT_B10G11R11_UFLOAT_PACK32 || format == VK_FORMAT_R16G16B16A16_SFLOAT))
        p->optimalTilingFeatures &= ~VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT;
    if (missing_sample && format == VK_FORMAT_E5B9G9R9_UFLOAT_PACK32)
        p->optimalTilingFeatures &= ~VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
    if (missing_linear && format == VK_FORMAT_E5B9G9R9_UFLOAT_PACK32)
        p->optimalTilingFeatures &= ~VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
}
void end_pass(VkCommandBuffer) {}
// (the temporal upscaler, off here: upscale_stub offers it the frame first, vk_draw.cpp temporal_rejected_network)
bool temporal_wanted() { return false; }
bool upscaler_off_now = false;   // (the Upscaler row's Off, vk_temporal.cpp upscaler_off)
bool upscaler_off() { return upscaler_off_now; }
bool scene_tonemap_on() { return psycho; }
namespace fsr3_inputs { bool wanted() { return false; } }   // (FSR 3.1, off here too)
static bool temporal_rejected_network(VkCommandBuffer, uint64_t, Texture *, const nvn_tex *, Texture *, const nvn_tex *) {
    return false;
}
// (FSR 3.1 chosen, issue 160: upscale_stub offers the left-out network to it after the temporal line)
bool fsr3_wanted_now = false;
bool fsr3_wanted() { return fsr3_wanted_now; }
unsigned fsr3_calls = 0;
bool fsr3_ok = false;
static bool fsr3_rejected_network(VkCommandBuffer, uint64_t, Texture *, const nvn_tex *, Texture *, const nvn_tex *) {
    fsr3_calls++;
    return fsr3_ok;
}
thread_local Texture *stub_picture = nullptr;   // (vk_draw.cpp: the output upscale_stub notes for frame generation's HUD-less capture)
void full_barrier(VkCommandBuffer) {}
bool dump_on() { return false; }
void logf(const char *, ...) {}
void texture_written(Texture *t) {
    assert(t == &dst);
    writes++;
}
void dump_image(VkCommandBuffer, Texture *, unsigned, unsigned, const char *) {}
bool movie_upscale(VkCommandBuffer, uint64_t, uint64_t, Texture *) {
    movie_calls++;
    return movie;
}
bool gameplay_network(uint64_t key) {
    return key == 0xfd029a317a9a4b94ull || key == 0x9dc98871eb7fc101ull;
}
enum class ViewUse { Sample, Storage };
VkImageView texture_view(Texture *t, const nvn_tex *, const nvn_view *v, VkImageViewType type,
                         ViewUse use, VkFormat *f, VkFormat forced = VK_FORMAT_UNDEFINED) {
    assert(!v && type == VK_IMAGE_VIEW_TYPE_2D);
    views++;
    if (t == &src) {
        assert(use == ViewUse::Sample && forced == (psycho ? VK_FORMAT_R16G16B16A16_SFLOAT : VK_FORMAT_UNDEFINED));
        *f = psycho ? VK_FORMAT_R16G16B16A16_SFLOAT : VK_FORMAT_E5B9G9R9_UFLOAT_PACK32;
        return missing_input_view ? 0 : (VkImageView)101;
    }
    assert(t == &dst && use == ViewUse::Storage && forced == (psycho ? VK_FORMAT_R16G16B16A16_SFLOAT : VK_FORMAT_B10G11R11_UFLOAT_PACK32));
    *f = psycho ? VK_FORMAT_R16G16B16A16_SFLOAT : VK_FORMAT_B10G11R11_UFLOAT_PACK32;
    return missing_output_view ? 0 : (VkImageView)102;
}
bool typed_temporal = false;
static bool typed_upscale(VkCommandBuffer, VkImageView input, VkImageView output, Texture *t,
                          uint32_t level, uint64_t, const char *, bool temporal) {
    assert(input == (VkImageView)101 && output == (VkImageView)102 && t == &dst && level == 0 &&
           (!psycho || temporal));
    typed_temporal = temporal;
    typed_calls++;
    return pipeline_ok;
}
void vkCmdBlitImage(VkCommandBuffer, VkImage a, VkImageLayout al, VkImage b, VkImageLayout bl,
                    uint32_t n, const VkImageBlit *r, VkFilter filter) {
    assert(a == src.image && b == dst.image && al == VK_IMAGE_LAYOUT_GENERAL &&
           bl == VK_IMAGE_LAYOUT_GENERAL && n == 1 && filter == VK_FILTER_LINEAR);
    assert(r->srcSubresource.mipLevel == 0 && r->srcSubresource.baseArrayLayer == 0 &&
           r->dstSubresource.mipLevel == 0 && r->dstSubresource.baseArrayLayer == 0);
    assert(r->srcOffsets[1].x == 64 && r->srcOffsets[1].y == 32 && r->dstOffsets[1].x == 128 &&
           r->dstOffsets[1].y == 64);
    blits++;
}
'''
SUFFIX = r'''
int main(int argc, char **argv) {
    assert(argc == 2);
    const std::string mode = argv[1];
    uint64_t key = 0x0775215f8da720e6ull;
    destination.gpu = 20;
    destination.d.format = 63;
    destination.d.width = 128;
    destination.d.height = 64;
    dst.width = 128;
    dst.height = 64;
    dst.image = (VkImage)22;
    if (mode == "r11")
        source.d.format = 63;
    if (mode == "movie") {
        dst.format = VK_FORMAT_R8G8B8A8_UNORM;
        movie = true;
    }
    if (mode == "view")
        override_view = true;
    if (mode == "skip")
        src.skip = 1;
    if (mode == "mip")
        src.levels = 2;
    if (mode == "swizzle")
        source.d.swizzle_r = 4;
    if (mode == "fd" || mode == "off-fd")
        key = 0xfd029a317a9a4b94ull;
    if (mode == "9dc" || mode == "9dc-same" || mode == "off-9dc-same")
        key = 0x9dc98871eb7fc101ull;
    if (mode == "off-fd" || mode == "off-9dc-same")
        upscaler_off_now = true;   // (Upscaler Off: the same typed upscale, with no edge smoothing)
    if (mode == "9dc-same" || mode == "off-9dc-same" || mode == "same") {   // (the full-size pass: Render resolution 100%)
        source.d.width = 128, source.d.height = 64;
        src.width = 128, src.height = 64;
    }
    if (mode == "pipeline-failure")
        pipeline_ok = false;
    if (mode == "no-storage")
        missing_storage = true;
    if (mode == "no-e5-sample")
        missing_sample = true;
    if (mode == "no-e5-linear")
        missing_linear = true;
    NvnState state;
    state.tex[5][0] = 1;
    state.img[5][0] = 2;
    if (mode.find("psycho") == 0) {
        psycho=true;key=0xfd029a317a9a4b94ull;
        src.format=dst.format=VK_FORMAT_R16G16B16A16_SFLOAT;
        if(mode=="psycho-mixed")src.format=VK_FORMAT_B10G11R11_UFLOAT_PACK32;
        if(mode=="psycho-view")override_view=true;
        if(mode=="psycho-mip")src.levels=2;
        if(mode=="psycho-swizzle")source.d.swizzle_r=4;
        if(mode=="psycho-no-storage")missing_storage=true;
        if(mode=="psycho-pipeline-failure")pipeline_ok=false;
        if(mode=="psycho-null-input")missing_input_view=true;
        if(mode=="psycho-null-output")missing_output_view=true;
        const bool success=mode=="psycho";
        assert(upscale_stub((VkCommandBuffer)5,state,key)==success);
        assert(blits==0 && writes==(success?1u:0u));
        assert(typed_calls==((success || mode=="psycho-pipeline-failure")?1u:0u));
        printf("PASS: %s\n",mode.c_str());return 0;
    }
    if (mode == "same") {   // (another network that keeps the size: not an upscale, left to its dispatch as before)
        assert(!upscale_stub((VkCommandBuffer)5, state, key) && typed_calls == 0 && blits == 0 && writes == 0);
        puts("PASS: same");
        return 0;
    }
    if (mode == "fsr3" || mode == "fsr3-fail") {   // (issue 160: with FSR 3.1 chosen, the stub offers the left-out network to it first)
        fsr3_wanted_now = true;
        fsr3_ok = (mode == "fsr3");
        assert(upscale_stub((VkCommandBuffer)5, state, key));
        // (fsr3: FSR 3.1 drew the network and the stub stops there. fsr3-fail: the offer is refused, and this setup (source
        // format 64 by Desc's default, as "captured") takes the generic RGB9E5 typed fallback instead: typed, two views, no blit)
        assert(fsr3_calls == 1 && typed_calls == (mode == "fsr3" ? 0u : 1u) && views == (mode == "fsr3" ? 0u : 2u) &&
               blits == 0 && writes == (mode == "fsr3" ? 0u : 1u));
        printf("PASS: %s\n", mode.c_str());
        return 0;
    }
    assert(upscale_stub((VkCommandBuffer)5, state, key));
    if (mode == "captured" || mode == "fd" || mode == "9dc" || mode == "9dc-same" || mode == "off-fd" || mode == "off-9dc-same") {
        // (the gameplay networks reach this only when left out (no f16 shaders): their RGB9E5 input read as B10G11R11 by the
        // blit was the full-screen noise of RX_VK_NO_F16, and the full-size pass was skipped, the 3D black. Both as the TAAU
        // network's stand-in draws (taau_stand_in: temporal, edges smoothed); the other networks' as before)
        if (typed_calls != 1 || views != 2 || blits != 0) {
            puts("RED: captured RGB9E5 input still used physical-format blit");
            return 7;
        }
        assert(writes == 1 && typed_temporal == (mode != "captured" && mode.rfind("off-", 0) != 0));
    } else if (mode == "movie") {
        assert(movie_calls == 1 && typed_calls == 0 && blits == 0 && writes == 1);
    } else if (mode == "pipeline-failure") {
        assert(typed_calls == 1 && views == 2 && blits == 1 && writes == 1);
    } else {
        assert(typed_calls == 0 && views == 0 && blits == 1 && writes == 1);
    }
    printf("PASS: %s\n", mode.c_str());
}
'''

def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--source', type=Path, default=ROOT / 'gpu/vk/vk_draw.cpp')
    parser.add_argument('--cxx', default='clang++')
    args = parser.parse_args()
    body = block(args.source.read_text(encoding='utf-8'), 'bool upscale_stub(')
    env = os.environ.copy()
    env.pop('RX_VK_NO_UPSCALE_STUB', None)
    with tempfile.TemporaryDirectory(prefix='upscale-fallback-') as tmp:
        tmp = Path(tmp)
        source = tmp / 'check.cpp'
        exe = tmp / ('check.exe' if os.name == 'nt' else 'check')
        source.write_text(PREFIX + body + SUFFIX, encoding='utf-8')
        subprocess.run([args.cxx, '-std=c++20', '-UNDEBUG', str(source), '-o', str(exe)], env=env, check=True)
        cases = ('captured', 'r11', 'movie', 'view', 'skip', 'mip', 'swizzle', 'fd', '9dc', '9dc-same', 'off-fd', 'off-9dc-same', 'same',
                 'pipeline-failure', 'no-storage', 'no-e5-sample', 'no-e5-linear', 'fsr3', 'fsr3-fail',
                 'psycho', 'psycho-mixed', 'psycho-view', 'psycho-mip', 'psycho-swizzle', 'psycho-no-storage',
                 'psycho-pipeline-failure', 'psycho-null-input', 'psycho-null-output')
        for case in cases:
            subprocess.run([str(exe), case], env=env, check=True)

if __name__ == '__main__':
    main()
