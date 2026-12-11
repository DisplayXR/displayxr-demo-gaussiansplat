// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  Ghost hands over the splats: an app-side graphics pass that draws
 *         HandRenderer's translucent hands into the swapchain atlas AFTER the
 *         splat renderer has composited every view.
 *
 * Why app-side, and not inside the splat renderer the way the model viewer
 * hooks its renderer's pass: the splat viewer has two renderers behind
 * GsAutoRenderer (the compute GsRenderer and the graphics GsAdrenoRenderer)
 * and neither keeps a depth buffer the hands could test against. Both leave
 * every view's tile of the swapchain image in COLOR_ATTACHMENT_OPTIMAL, so one
 * render pass on the same queue, recorded after the splats' endFrame(), draws
 * the hands into each tile with that view's matrices whichever renderer ran,
 * and the swapchain image comes back out in the same layout for xrReleaseSwapchainImage.
 *
 * The hands draw OVER the splats (no splat occludes a hand) against their own
 * depth buffer, cleared every frame, so the prime pass still leaves one hand
 * surface per pixel.
 *
 * Joints come in the RIG frame (XR_DXR_view_rig spec >= 4: the same rig
 * descriptor chained on xrLocateHandJointsEXT as on xrLocateViews), i.e. the
 * world the view matrices live in, on both the display and the camera rig.
 *
 * Render-thread object: every call below comes from the thread that owns the
 * graphics queue's per-frame submissions.
 */
#pragma once

#include <vulkan/vulkan.h>

#include <cstdint>
#include <vector>

#include "hand_renderer.h"

namespace gshands {

//! One view's tile in the atlas and its matrices (column-major; the
//! projection in the GL [-1, 1] depth, +Y-up convention the viewer's
//! matrices use — the overlay converts it).
struct HandOverlayView {
    uint32_t x = 0, y = 0, w = 0, h = 0;
    float view[16];
    float proj[16];
};

class HandOverlay {
public:
    //! Render pass, depth buffer, one framebuffer per swapchain image, command
    //! ring and the hand renderer. False leaves the overlay inert.
    bool init(VkDevice device, VkPhysicalDevice physDevice, VkQueue queue, uint32_t queueFamilyIndex,
              VkFormat colorFormat, uint32_t width, uint32_t height, const std::vector<VkImage>& images);
    void destroy();
    bool ready() const { return renderPass_ != VK_NULL_HANDLE && renderer_.initialized(); }

    //! Once per app frame, before draw(): advance the fades and skin the mesh.
    //! Waits for the GPU to finish the frame that last used the ring slot the
    //! mesh is about to be written into.
    void update(const HandRenderHand hands[2], float dtSeconds);

    //! Anything to draw this frame (a fading hand counts)?
    bool visible() const { return ready() && renderer_.visible(); }

    //! Record + submit the hands into every listed view's tile of
    //! images[imageIndex] (which must be in COLOR_ATTACHMENT_OPTIMAL, as both
    //! splat renderers leave it). No-op when nothing is visible.
    void draw(uint32_t imageIndex, const HandOverlayView* views, int viewCount);

    HandRenderer::Look look() const { return renderer_.look(); }

private:
    static constexpr uint32_t kSlots = 3;   // == HandRenderer's mesh ring

    VkDevice device_ = VK_NULL_HANDLE;
    VkPhysicalDevice physDevice_ = VK_NULL_HANDLE;
    VkQueue queue_ = VK_NULL_HANDLE;
    VkFormat colorFormat_ = VK_FORMAT_UNDEFINED;
    VkFormat depthFormat_ = VK_FORMAT_UNDEFINED;
    uint32_t width_ = 0, height_ = 0;
    bool encodeSrgb_ = false;

    VkRenderPass renderPass_ = VK_NULL_HANDLE;
    VkImage depthImage_ = VK_NULL_HANDLE;
    VkDeviceMemory depthMemory_ = VK_NULL_HANDLE;
    VkImageView depthView_ = VK_NULL_HANDLE;
    std::vector<VkImageView> colorViews_;
    std::vector<VkFramebuffer> framebuffers_;

    VkCommandPool pool_ = VK_NULL_HANDLE;
    VkCommandBuffer cmd_[kSlots] = {};
    VkFence fence_[kSlots] = {};
    uint32_t slot_ = 0;

    HandRenderer renderer_;
    bool firstDrawLogged_ = false;
};

} // namespace gshands
