// Copyright (C) 2026 Sacrappy

// (RADEON1) RX_VK_CHECKPOINTS=2: the Vulkan calls that begin and end command buffers, submit them, and record passes, barriers, copies,
// clears and blits are wrapped, so that each leaves a marker (the same VK_AMD_buffer_marker / NV checkpoint mechanism as the draws' and
// dispatches', vk_draw.cpp checkpoint_mark) and the report at a device loss can say, for the markers around the stuck point, which command
// buffer each belongs to, in the order the queue got them. Below level 2 nothing is wrapped and nothing changes.
#include "vk_internal.h"
#include <cstdlib>

namespace mkwvk {
namespace {

PFN_vkBeginCommandBuffer real_begin;
PFN_vkEndCommandBuffer real_end;
PFN_vkQueueSubmit2 real_submit2;
PFN_vkCmdPipelineBarrier2 real_barrier2;
PFN_vkCmdBeginRendering real_begin_rendering;
PFN_vkCmdEndRendering real_end_rendering;
PFN_vkCmdCopyBuffer real_copy_buffer;
PFN_vkCmdCopyBufferToImage real_copy_buffer_image;
PFN_vkCmdCopyImage real_copy_image;
PFN_vkCmdCopyImageToBuffer real_copy_image_buffer;
PFN_vkCmdBlitImage real_blit;
PFN_vkCmdClearColorImage real_clear_color;
PFN_vkCmdClearDepthStencilImage real_clear_depth;
PFN_vkCmdClearAttachments real_clear_attachments;
PFN_vkCmdFillBuffer real_fill;
PFN_vkCmdUpdateBuffer real_update;
PFN_vkCmdResolveImage real_resolve;

VkResult VKAPI_CALL begin_hook(VkCommandBuffer cmd, const VkCommandBufferBeginInfo* info) {
    const VkResult r = real_begin(cmd, info);
    if (r == VK_SUCCESS) diag_cb_begin(cmd);
    return r;
}
VkResult VKAPI_CALL end_hook(VkCommandBuffer cmd) {
    diag_cb_end(cmd);
    return real_end(cmd);
}
VkResult VKAPI_CALL submit2_hook(VkQueue q, uint32_t n, const VkSubmitInfo2* info, VkFence fence) {
    for (uint32_t i = 0; info && i < n; i++)
        for (uint32_t k = 0; k < info[i].commandBufferInfoCount; k++) diag_cb_submit(info[i].pCommandBufferInfos[k].commandBuffer);
    return real_submit2(q, n, info, fence);
}
void VKAPI_CALL barrier2_hook(VkCommandBuffer cmd, const VkDependencyInfo* d) {
    diag_mark(cmd, 'B', 0, d ? d->memoryBarrierCount : 0, d ? d->bufferMemoryBarrierCount : 0, d ? d->imageMemoryBarrierCount : 0, 0);
    real_barrier2(cmd, d);
}
void VKAPI_CALL begin_rendering_hook(VkCommandBuffer cmd, const VkRenderingInfo* info) {
    diag_mark(cmd, 'R', 0, info ? info->renderArea.extent.width : 0, info ? info->renderArea.extent.height : 0,
              info ? info->colorAttachmentCount : 0, 0);
    real_begin_rendering(cmd, info);
}
void VKAPI_CALL end_rendering_hook(VkCommandBuffer cmd) {
    real_end_rendering(cmd);
    diag_mark(cmd, 'r', 0, 0, 0, 0, 0);
}
void VKAPI_CALL copy_buffer_hook(VkCommandBuffer cmd, VkBuffer s, VkBuffer d, uint32_t n, const VkBufferCopy* r) {
    diag_mark(cmd, 'k', 0, n, n ? (uint32_t)r[0].size : 0, n > 1 ? (uint32_t)r[1].size : 0, (uint64_t)r);
    real_copy_buffer(cmd, s, d, n, r);
}
void VKAPI_CALL copy_buffer_image_hook(VkCommandBuffer cmd, VkBuffer s, VkImage d, VkImageLayout l, uint32_t n, const VkBufferImageCopy* r) {
    diag_mark(cmd, 'e', 0, n, 0, 0, 0);
    real_copy_buffer_image(cmd, s, d, l, n, r);
}
void VKAPI_CALL copy_image_hook(VkCommandBuffer cmd, VkImage s, VkImageLayout sl, VkImage d, VkImageLayout dl, uint32_t n, const VkImageCopy* r) {
    diag_mark(cmd, 'a', 0, n, 0, 0, 0);
    real_copy_image(cmd, s, sl, d, dl, n, r);
}
void VKAPI_CALL copy_image_buffer_hook(VkCommandBuffer cmd, VkImage s, VkImageLayout l, VkBuffer d, uint32_t n, const VkBufferImageCopy* r) {
    diag_mark(cmd, 'o', 0, n, 0, 0, 0);
    real_copy_image_buffer(cmd, s, l, d, n, r);
}
void VKAPI_CALL blit_hook(VkCommandBuffer cmd, VkImage s, VkImageLayout sl, VkImage d, VkImageLayout dl, uint32_t n, const VkImageBlit* r, VkFilter f) {
    diag_mark(cmd, 'x', 0, n, 0, 0, 0);
    real_blit(cmd, s, sl, d, dl, n, r, f);
}
void VKAPI_CALL clear_color_hook(VkCommandBuffer cmd, VkImage i, VkImageLayout l, const VkClearColorValue* c, uint32_t n, const VkImageSubresourceRange* r) {
    diag_mark(cmd, 'l', 0, n, 0, 0, 0);
    real_clear_color(cmd, i, l, c, n, r);
}
void VKAPI_CALL clear_depth_hook(VkCommandBuffer cmd, VkImage i, VkImageLayout l, const VkClearDepthStencilValue* c, uint32_t n, const VkImageSubresourceRange* r) {
    diag_mark(cmd, 'n', 0, n, 0, 0, 0);
    real_clear_depth(cmd, i, l, c, n, r);
}
void VKAPI_CALL clear_attachments_hook(VkCommandBuffer cmd, uint32_t n, const VkClearAttachment* a, uint32_t rn, const VkClearRect* r) {
    diag_mark(cmd, 'A', 0, n, rn, 0, 0);
    real_clear_attachments(cmd, n, a, rn, r);
}
void VKAPI_CALL fill_hook(VkCommandBuffer cmd, VkBuffer b, VkDeviceSize off, VkDeviceSize size, uint32_t data) {
    diag_mark(cmd, 'f', 0, (uint32_t)off, (uint32_t)size, data, 0);
    real_fill(cmd, b, off, size, data);
}
void VKAPI_CALL update_hook(VkCommandBuffer cmd, VkBuffer b, VkDeviceSize off, VkDeviceSize size, const void* data) {
    diag_mark(cmd, 'q', 0, (uint32_t)off, (uint32_t)size, 0, 0);
    real_update(cmd, b, off, size, data);
}
void VKAPI_CALL resolve_hook(VkCommandBuffer cmd, VkImage s, VkImageLayout sl, VkImage d, VkImageLayout dl, uint32_t n, const VkImageResolve* r) {
    diag_mark(cmd, 'v', 0, n, 0, 0, 0);
    real_resolve(cmd, s, sl, d, dl, n, r);
}

}  // namespace

/// The calls wrapped, once the device's functions are loaded (vk_main.cpp, beside vk_trace_install). RX_VK_CHECKPOINTS=2 and up only.
void vk_diag_install() {
    static bool done = false;
    const char* e = getenv("RX_VK_CHECKPOINTS");
    if (done || !e || atoi(e) < 2) return;
    done = true;
#define DIAG_HOOK(real, name, hook) do { if (name) { real = name; name = hook; } } while (0)
    DIAG_HOOK(real_begin, vkBeginCommandBuffer, begin_hook);
    DIAG_HOOK(real_end, vkEndCommandBuffer, end_hook);
    DIAG_HOOK(real_submit2, vkQueueSubmit2, submit2_hook);
    DIAG_HOOK(real_barrier2, vkCmdPipelineBarrier2, barrier2_hook);
    DIAG_HOOK(real_begin_rendering, vkCmdBeginRendering, begin_rendering_hook);
    DIAG_HOOK(real_end_rendering, vkCmdEndRendering, end_rendering_hook);
    DIAG_HOOK(real_copy_buffer, vkCmdCopyBuffer, copy_buffer_hook);
    DIAG_HOOK(real_copy_buffer_image, vkCmdCopyBufferToImage, copy_buffer_image_hook);
    DIAG_HOOK(real_copy_image, vkCmdCopyImage, copy_image_hook);
    DIAG_HOOK(real_copy_image_buffer, vkCmdCopyImageToBuffer, copy_image_buffer_hook);
    DIAG_HOOK(real_blit, vkCmdBlitImage, blit_hook);
    DIAG_HOOK(real_clear_color, vkCmdClearColorImage, clear_color_hook);
    DIAG_HOOK(real_clear_depth, vkCmdClearDepthStencilImage, clear_depth_hook);
    DIAG_HOOK(real_clear_attachments, vkCmdClearAttachments, clear_attachments_hook);
    DIAG_HOOK(real_fill, vkCmdFillBuffer, fill_hook);
    DIAG_HOOK(real_update, vkCmdUpdateBuffer, update_hook);
    DIAG_HOOK(real_resolve, vkCmdResolveImage, resolve_hook);
#undef DIAG_HOOK
    logf("vk: RX_VK_CHECKPOINTS=2: command buffers, passes, barriers, copies, clears and blits get markers too (the report names each marker's command buffer, in submission order)");
}

}  // namespace mkwvk
