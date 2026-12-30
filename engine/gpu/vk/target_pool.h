// Copyright (C) 2026 Sacrappy

// The render target pool's bound by default (vk_texture.cpp pool_cap): a twelfth of what the driver allows the process, from 256 MB
// to 768 MB. OoT makes its transient targets (a 384 x 384 depth target, 1280 x 720, 640 x 360 and 2560 x 1440 ones) at shifted
// offsets of a scratch heap every frame; a dead one is reusable a frame or two after it is let go, once the GPU is done with it, so
// the pool has to hold two or three frames of them. At 256 MB it held less than that at 2560 x 1440: in Castle Town's market at
// night it destroyed ~22,000 images in 100 s for being over its bound and the replay made as many again, two a frame (vkDestroyImage
// and vmaCreateImage ~20 % of the render thread). On a small card a twelfth stays near the old 256 MB.
// (Ported from Longshot 1db4c290, #994.)
#pragma once

#include <algorithm>
#include <cstdint>

namespace mkwvk::target_pool {

inline constexpr uint64_t kMinMB = 256, kMaxMB = 768;
// How long an image waits in the pool for the next target of its shape, in presents (RX_VK_POOL_IDLE). The dead targets come
// back to the pool every present (dead_targets.h), and a shape the game makes every frame is taken again within a present or two.
// One that waits longer is a shape that is not coming back: OoT gives each character near the camera a depth map whose side it
// computes anew every frame (397, 439, 479 ...), each a pool key of its own. At 120 presents those filled the pool to its bound.
inline constexpr uint64_t kIdlePresents = 8;

// (REFONTE, RECRUN4, RX_VK_POOL_SMALL_MB, RX_VK_POOL_SMALL_IDLE) An image of kSmallBytes or less is kept longer, up to kSmallMB of them in all: creating
// and destroying one costs the thread that does it about 0.2 ms (a Castle Town market run: create 111 us, destroy 90 us for
// images of 1 MB and less) and the game makes the same few small shapes again after more than 8 presents (the 384 x 384 depth
// target 3,150 times in 100 s). Offline, on the pool's own trace (RX_VK_POOL_TRACE) of that run, 64 MB kept for 200 presents
// take 22,485 images made new to 17,804 for about 46 MB more VRAM on average. The reuse is the same: only an image of the
// same create info, put into GENERAL and cleared as a new one.
inline constexpr uint64_t kSmallBytes = 1ull << 20, kSmallIdlePresents = 200, kSmallMB = 64;

/// The presents an image of `bytes` waits in the pool: the small ones' longer wait while the pool has room for them
/// (`small_room`: the small images held are within the bound, else the oldest of them go first)
inline uint64_t idle_for(uint64_t bytes, uint64_t idle, uint64_t small_idle, bool small_room) {
    return small_room && bytes <= kSmallBytes ? std::max(idle, small_idle) : idle;
}

/// The default bound in MB for a driver allowance of `allowed` bytes (0: not known, the minimum)
inline uint64_t default_mb(uint64_t allowed) {
    if (!allowed) return kMinMB;
    return std::clamp<uint64_t>((allowed >> 20) / 12, kMinMB, kMaxMB);
}

/// Whether an image put into the pool at present `since` has waited too long at present `now`
inline bool idle_out(uint64_t now, uint64_t since, uint64_t idle) { return now - since > idle; }

}  // namespace mkwvk::target_pool
