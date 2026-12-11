// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  Ghost hands over the splats (see gs_hand_overlay.h).
 */

#include "gs_hand_overlay.h"

#include <cstring>

#include "gs_vulkan_utils.h"   // gsIsSrgbFormat
#include "hand_log.h"
#include "hand_vk_buffer.h"

namespace gshands {

namespace {

VkFormat pickDepthFormat(VkPhysicalDevice pd) {
    // D32 first: the view projections keep a far plane up to ~1000 virtual
    // display heights away, and the hand sits near the near plane.
    const VkFormat candidates[] = {VK_FORMAT_D32_SFLOAT, VK_FORMAT_X8_D24_UNORM_PACK32, VK_FORMAT_D16_UNORM};
    for (VkFormat f : candidates) {
        VkFormatProperties p;
        vkGetPhysicalDeviceFormatProperties(pd, f, &p);
        if (p.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) return f;
    }
    return VK_FORMAT_UNDEFINED;
}

//! GL clip depth [-w, w] -> Vulkan [0, w]: row 2 becomes (row 2 + row 3) / 2.
void glToVulkanDepth(const float in[16], float out[16]) {
    std::memcpy(out, in, sizeof(float) * 16);
    for (int c = 0; c < 4; ++c) out[c * 4 + 2] = 0.5f * (in[c * 4 + 2] + in[c * 4 + 3]);
}

} // namespace

bool HandOverlay::init(VkDevice device, VkPhysicalDevice physDevice, VkQueue queue, uint32_t queueFamilyIndex,
                       VkFormat colorFormat, uint32_t width, uint32_t height, const std::vector<VkImage>& images) {
    destroy();
    if (device == VK_NULL_HANDLE || images.empty() || width == 0 || height == 0) return false;
    device_ = device;
    physDevice_ = physDevice;
    queue_ = queue;
    colorFormat_ = colorFormat;
    width_ = width;
    height_ = height;
    // An _SRGB attachment encodes (and blends) in linear on its own; a UNORM
    // one holds display-referred bytes, so the shader encodes.
    encodeSrgb_ = !gsIsSrgbFormat(colorFormat);

    depthFormat_ = pickDepthFormat(physDevice);
    if (depthFormat_ == VK_FORMAT_UNDEFINED) {
        HAND_ERR("Hands: no depth format for the ghost-hand pass - hands not drawn");
        destroy();
        return false;
    }

    // ── Render pass: the splats' colour is LOADED and kept; own depth cleared.
    VkAttachmentDescription att[2] = {};
    att[0].format = colorFormat;
    att[0].samples = VK_SAMPLE_COUNT_1_BIT;
    att[0].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    att[0].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    att[0].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    att[0].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    att[0].initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    att[0].finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    att[1].format = depthFormat_;
    att[1].samples = VK_SAMPLE_COUNT_1_BIT;
    att[1].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    att[1].storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    att[1].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    att[1].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    att[1].initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    att[1].finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    VkAttachmentReference colorRef = {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkAttachmentReference depthRef = {1, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
    VkSubpassDescription sub = {};
    sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    sub.colorAttachmentCount = 1;
    sub.pColorAttachments = &colorRef;
    sub.pDepthStencilAttachment = &depthRef;
    // In: whatever the splat renderers last did to the swapchain image (a
    // transfer blit, a compute write, a colour attachment) and this pass's own
    // depth writes from the previous frame. Out: the colour, for the runtime.
    VkSubpassDependency dep[2] = {};
    dep[0].srcSubpass = VK_SUBPASS_EXTERNAL;
    dep[0].dstSubpass = 0;
    dep[0].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT |
                          VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
    dep[0].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT |
                           VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    dep[0].dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                          VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
    dep[0].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                           VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                           VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    dep[1].srcSubpass = 0;
    dep[1].dstSubpass = VK_SUBPASS_EXTERNAL;
    dep[1].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dep[1].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    dep[1].dstStageMask = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    dep[1].dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    VkRenderPassCreateInfo rp = {VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
    rp.attachmentCount = 2;
    rp.pAttachments = att;
    rp.subpassCount = 1;
    rp.pSubpasses = &sub;
    rp.dependencyCount = 2;
    rp.pDependencies = dep;
    if (vkCreateRenderPass(device_, &rp, nullptr, &renderPass_) != VK_SUCCESS) {
        renderPass_ = VK_NULL_HANDLE;
        HAND_ERR("Hands: vkCreateRenderPass failed - hands not drawn");
        destroy();
        return false;
    }

    // ── Depth buffer, atlas-sized.
    VkImageCreateInfo di = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    di.imageType = VK_IMAGE_TYPE_2D;
    di.format = depthFormat_;
    di.extent = {width, height, 1};
    di.mipLevels = 1;
    di.arrayLayers = 1;
    di.samples = VK_SAMPLE_COUNT_1_BIT;
    di.tiling = VK_IMAGE_TILING_OPTIMAL;
    di.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
    di.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (vkCreateImage(device_, &di, nullptr, &depthImage_) != VK_SUCCESS) {
        depthImage_ = VK_NULL_HANDLE;
        HAND_ERR("Hands: depth image creation failed - hands not drawn");
        destroy();
        return false;
    }
    VkMemoryRequirements req;
    vkGetImageMemoryRequirements(device_, depthImage_, &req);
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = handFindMemoryType(physDevice_, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (ai.memoryTypeIndex == UINT32_MAX || vkAllocateMemory(device_, &ai, nullptr, &depthMemory_) != VK_SUCCESS) {
        depthMemory_ = VK_NULL_HANDLE;
        HAND_ERR("Hands: depth memory unavailable - hands not drawn");
        destroy();
        return false;
    }
    vkBindImageMemory(device_, depthImage_, depthMemory_, 0);
    VkImageViewCreateInfo dv = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    dv.image = depthImage_;
    dv.viewType = VK_IMAGE_VIEW_TYPE_2D;
    dv.format = depthFormat_;
    dv.subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1};
    if (vkCreateImageView(device_, &dv, nullptr, &depthView_) != VK_SUCCESS) {
        depthView_ = VK_NULL_HANDLE;
        destroy();
        return false;
    }

    // ── One framebuffer per swapchain image (its own format, layer 0).
    for (VkImage img : images) {
        VkImageViewCreateInfo cv = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        cv.image = img;
        cv.viewType = VK_IMAGE_VIEW_TYPE_2D;
        cv.format = colorFormat;
        cv.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        VkImageView view = VK_NULL_HANDLE;
        if (vkCreateImageView(device_, &cv, nullptr, &view) != VK_SUCCESS) {
            HAND_ERR("Hands: swapchain image view creation failed - hands not drawn");
            destroy();
            return false;
        }
        colorViews_.push_back(view);
        VkImageView fbAtt[2] = {view, depthView_};
        VkFramebufferCreateInfo fb = {VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
        fb.renderPass = renderPass_;
        fb.attachmentCount = 2;
        fb.pAttachments = fbAtt;
        fb.width = width;
        fb.height = height;
        fb.layers = 1;
        VkFramebuffer f = VK_NULL_HANDLE;
        if (vkCreateFramebuffer(device_, &fb, nullptr, &f) != VK_SUCCESS) {
            HAND_ERR("Hands: framebuffer creation failed - hands not drawn");
            destroy();
            return false;
        }
        framebuffers_.push_back(f);
    }

    // ── Command ring: one buffer + fence per mesh slot (fences start signalled).
    VkCommandPoolCreateInfo pci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pci.queueFamilyIndex = queueFamilyIndex;
    if (vkCreateCommandPool(device_, &pci, nullptr, &pool_) != VK_SUCCESS) {
        pool_ = VK_NULL_HANDLE;
        destroy();
        return false;
    }
    VkCommandBufferAllocateInfo cai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cai.commandPool = pool_;
    cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cai.commandBufferCount = kSlots;
    if (vkAllocateCommandBuffers(device_, &cai, cmd_) != VK_SUCCESS) {
        destroy();
        return false;
    }
    for (uint32_t i = 0; i < kSlots; ++i) {
        VkFenceCreateInfo fci = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        fci.flags = VK_FENCE_CREATE_SIGNALED_BIT;
        if (vkCreateFence(device_, &fci, nullptr, &fence_[i]) != VK_SUCCESS) {
            fence_[i] = VK_NULL_HANDLE;
            destroy();
            return false;
        }
    }

    if (!renderer_.init(device_, physDevice_, renderPass_, VK_SAMPLE_COUNT_1_BIT, 1)) {
        destroy();
        return false;
    }
    HAND_LOG("Hands: ghost-hand overlay ready (%ux%u atlas, colour %d, depth %d, %zu swapchain images, "
             "%s look; H toggles, DXR_GS_HANDS_DRAW=0 starts hidden)",
             width, height, (int)colorFormat, (int)depthFormat_, images.size(),
             renderer_.look() == HandRenderer::Look::Mesh ? "mesh" : "capsule");
    return true;
}

void HandOverlay::destroy() {
    if (device_ == VK_NULL_HANDLE) return;
    bool anyFence = false;
    for (VkFence f : fence_) anyFence |= (f != VK_NULL_HANDLE);
    if (anyFence) {
        VkFence live[kSlots];
        uint32_t n = 0;
        for (VkFence f : fence_) if (f != VK_NULL_HANDLE) live[n++] = f;
        vkWaitForFences(device_, n, live, VK_TRUE, 1000000000ull);  // dxr-lint: allow-blocking-wait teardown only
    }
    renderer_.destroy();
    for (VkFence& f : fence_) {
        if (f != VK_NULL_HANDLE) vkDestroyFence(device_, f, nullptr);
        f = VK_NULL_HANDLE;
    }
    if (pool_ != VK_NULL_HANDLE) vkDestroyCommandPool(device_, pool_, nullptr);
    pool_ = VK_NULL_HANDLE;
    for (VkCommandBuffer& c : cmd_) c = VK_NULL_HANDLE;
    for (VkFramebuffer f : framebuffers_) vkDestroyFramebuffer(device_, f, nullptr);
    framebuffers_.clear();
    for (VkImageView v : colorViews_) vkDestroyImageView(device_, v, nullptr);
    colorViews_.clear();
    if (depthView_ != VK_NULL_HANDLE) vkDestroyImageView(device_, depthView_, nullptr);
    depthView_ = VK_NULL_HANDLE;
    if (depthImage_ != VK_NULL_HANDLE) vkDestroyImage(device_, depthImage_, nullptr);
    depthImage_ = VK_NULL_HANDLE;
    if (depthMemory_ != VK_NULL_HANDLE) vkFreeMemory(device_, depthMemory_, nullptr);
    depthMemory_ = VK_NULL_HANDLE;
    if (renderPass_ != VK_NULL_HANDLE) vkDestroyRenderPass(device_, renderPass_, nullptr);
    renderPass_ = VK_NULL_HANDLE;
    device_ = VK_NULL_HANDLE;
}

void HandOverlay::update(const HandRenderHand hands[2], float dtSeconds) {
    if (!ready()) return;
    // HandRenderer writes its NEXT ring slot; this ring advances in lockstep,
    // so the fence of that slot is the frame that last read those vertices.
    slot_ = (slot_ + 1) % kSlots;
    vkWaitForFences(device_, 1, &fence_[slot_], VK_TRUE, 100000000ull);  // dxr-lint: allow-blocking-wait 3-deep ring, signalled frames ago
    renderer_.update(hands, dtSeconds);
}

void HandOverlay::draw(uint32_t imageIndex, const HandOverlayView* views, int viewCount) {
    if (!visible() || imageIndex >= framebuffers_.size() || views == nullptr || viewCount <= 0) return;

    VkCommandBuffer cmd = cmd_[slot_];
    vkResetCommandBuffer(cmd, 0);
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(cmd, &bi);

    VkClearValue clears[2] = {};
    clears[1].depthStencil = {1.0f, 0};
    VkRenderPassBeginInfo rbi = {VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
    rbi.renderPass = renderPass_;
    rbi.framebuffer = framebuffers_[imageIndex];
    rbi.renderArea = {{0, 0}, {width_, height_}};
    rbi.clearValueCount = 2;
    rbi.pClearValues = clears;
    vkCmdBeginRenderPass(cmd, &rbi, VK_SUBPASS_CONTENTS_INLINE);

    for (int i = 0; i < viewCount; ++i) {
        const HandOverlayView& v = views[i];
        if (v.w == 0 || v.h == 0 || v.x + v.w > width_ || v.y + v.h > height_) continue;
        // Negative height: the viewer's projections are +Y-up (GL), Vulkan's
        // framebuffer is +Y-down. The tiles are disjoint, so one depth clear
        // at the start of the pass serves every view.
        VkViewport vp = {(float)v.x, (float)(v.y + v.h), (float)v.w, -(float)v.h, 0.0f, 1.0f};
        VkRect2D sc = {{(int32_t)v.x, (int32_t)v.y}, {v.w, v.h}};
        vkCmdSetViewport(cmd, 0, 1, &vp);
        vkCmdSetScissor(cmd, 0, 1, &sc);
        float projVk[16];
        glToVulkanDepth(v.proj, projVk);
        renderer_.draw(cmd, v.view, projVk, encodeSrgb_);
    }

    vkCmdEndRenderPass(cmd);
    vkEndCommandBuffer(cmd);

    vkResetFences(device_, 1, &fence_[slot_]);
    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cmd;
    const VkResult r = vkQueueSubmit(queue_, 1, &si, fence_[slot_]);
    if (!firstDrawLogged_) {
        firstDrawLogged_ = true;
        HAND_LOG("Hands: first ghost-hand pass submitted (%d view(s), image %u): %d", viewCount, imageIndex, (int)r);
    }
}

} // namespace gshands
