// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
//
// Grid3DRenderer: the in-app browser's 3D grid, drawn into the projection layer. While the
// browser shows with its 3D grid on, this pass REPLACES the splats' render for the frame
// (browser_hud.h, render_grid_3d): it clears every view's tile of the atlas to the browser's background and draws
// each tile of a dxr::browser::Grid3DFrame into every view, the thumbnail's first picture
// (the left image) into the views that show it and the second into the others
// (dxr::browser::ShowsSecond), at the rect the browser's UI laid out THIS frame. The UI (a
// window-space layer at disparity 0) stays the flat chrome on top, transparent over the
// tiles, so a tile's picture sits behind and in front of the glass while the top bar, the
// captions and the badges stay flat and opaque.
//
// It samples the thumbnail atlas pages through their own UI descriptor sets (the set
// layout here is defined identically to the Dear ImGui Vulkan backend's, so the sets are
// compatible): one bind per page and view, one instanced draw each, never one per tile.
//
// Records into a caller's command buffer. The caller must submit it after the command
// buffer that uploaded this frame's thumbnails (same queue, later submit), and must lay out
// the browser first, so a scrolling tile is never drawn a frame behind the UI. With one
// view (the panel still on its way to the 3D mode, or in 2D) every tile shows its first
// picture: the same page as the flat one, never an empty one. Instances go
// through a ring of host-visible buffers, one more than the frames in flight.
//
// The media player's src/rhi/StereoGridRenderer.{h,cpp} (displayxr-demo-mediaplayer #180),
// on displayxr-common's dxr::browser::Grid3DFrame.
#pragma once

#include "dxr_browser/grid_3d.h"

#include <vulkan/vulkan.h>

#include <cstdint>
#include <unordered_map>

namespace gsbrowser {

class Grid3DRenderer {
public:
	// `format`: the projection swapchain's format (an _SRGB format encodes on store).
	bool init(VkPhysicalDevice phys, VkDevice device, VkFormat format, uint32_t framesInFlight);
	void cleanup();

	// Record the grid into `image` (the projection atlas, atlasW x atlasH): views
	// 0..viewCount-1 at tiles of renderW x renderH in a `cols`-column grid. The image arrives
	// in any layout and is left in COLOR_ATTACHMENT_OPTIMAL. Returns false (nothing
	// recorded) when the frame is not active or a resource is missing; the caller then
	// renders the frame as usual.
	bool draw(VkCommandBuffer cmd, VkImage image, uint32_t atlasW, uint32_t atlasH, uint32_t renderW,
	          uint32_t renderH, uint32_t cols, uint32_t viewCount, const dxr::browser::Grid3DFrame &frame);

private:
	struct Instance {
		float rect[4];
		float uv[4];
		float fade[2];
	};
	struct Target {
		VkImageView view = VK_NULL_HANDLE;
		VkFramebuffer fb = VK_NULL_HANDLE;
		uint32_t w = 0, h = 0;
	};
	struct Buffer {
		VkBuffer buffer = VK_NULL_HANDLE;
		VkDeviceMemory memory = VK_NULL_HANDLE;
		Instance *mapped = nullptr;
	};
	static constexpr uint32_t kMaxTiles = 256;  // a screen of tiles many times over
	static constexpr uint32_t kMaxBuffers = 8;

	const Target *targetFor(VkImage image, uint32_t w, uint32_t h);
	uint32_t findMemoryType(uint32_t typeBits, VkMemoryPropertyFlags props) const;

	VkPhysicalDevice phys_ = VK_NULL_HANDLE;
	VkDevice device_ = VK_NULL_HANDLE;
	VkFormat format_ = VK_FORMAT_UNDEFINED;
	bool srgbTarget_ = false;
	VkRenderPass renderPass_ = VK_NULL_HANDLE;
	VkDescriptorSetLayout setLayout_ = VK_NULL_HANDLE;
	VkPipelineLayout pipeLayout_ = VK_NULL_HANDLE;
	VkPipeline pipeline_ = VK_NULL_HANDLE;
	Buffer buffers_[kMaxBuffers];
	uint32_t bufferCount_ = 0;
	uint32_t nextBuffer_ = 0;
	std::unordered_map<VkImage, Target> targets_;
};

} // namespace gsbrowser
