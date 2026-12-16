// Copyright 2025, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  Vulkan buffer/image creation helpers for 3DGS compute pipeline
 */

#pragma once

#include <vulkan/vulkan.h>
#include <cstdint>
#include <cstddef>

// Find a memory type index matching the required properties. Returns false
// (and leaves *outIndex alone) when none matches.
bool gsTryFindMemoryType(VkPhysicalDevice physDevice,
                         uint32_t typeFilter,
                         VkMemoryPropertyFlags properties,
                         uint32_t* outIndex);

// Find a memory type index matching the required properties. Logs and
// returns 0 when none matches; prefer gsTryFindMemoryType for new code.
uint32_t gsFindMemoryType(VkPhysicalDevice physDevice,
                          uint32_t typeFilter,
                          VkMemoryPropertyFlags properties);

struct GsBuffer {
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkDeviceSize size = 0;
};

// Create a GPU buffer with the specified usage and memory properties.
// On any failure (create, no matching memory type, allocate, bind) returns an
// empty GsBuffer (null handles, size 0) with everything it made destroyed.
GsBuffer gsCreateBuffer(VkDevice device,
                        VkPhysicalDevice physDevice,
                        VkDeviceSize size,
                        VkBufferUsageFlags usage,
                        VkMemoryPropertyFlags memProps);

// Destroy a buffer and free its memory.
void gsDestroyBuffer(VkDevice device, GsBuffer& buf);

struct GsImage {
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    uint32_t width = 0;
    uint32_t height = 0;
    VkFormat format = VK_FORMAT_UNDEFINED;
};

// Create a 2D image with a view.
GsImage gsCreateImage2D(VkDevice device,
                        VkPhysicalDevice physDevice,
                        uint32_t width,
                        uint32_t height,
                        VkFormat format,
                        VkImageUsageFlags usage);

// ── Render target → swapchain transfer (display-referred bytes) ──────────
//
// The splat renderers composite display-referred (sRGB-encoded) colours — the
// space 3DGS is trained and blended in — into an R8G8B8A8_UNORM target, and
// those bytes must reach the swapchain unchanged. vkCmdBlitImage is NOT a byte
// copy: it converts through each image's FORMAT, so blitting into an *_SRGB
// swapchain image sRGB-ENCODES the already-encoded values a second time
// (washed out). A runtime that returns the VkImage in the format the app asked
// for (XR_KHR_vulkan_enable; DisplayXR runtime >= v2.18.0) exposes exactly
// that.
//
// So on an *_SRGB swapchain the transfer is two steps: blit (scale + channel
// swizzle, no colour conversion) into a scratch image of the swapchain's UNORM
// sibling, then vkCmdCopyImage — which never converts — into the swapchain.
// That is byte-exact whatever format the runtime's VkImage really has, so the
// demo stays correct on older runtimes that substituted an UNORM image too.
// On a non-sRGB swapchain it is the single blit it always was.

// Is `format` an 8-bit *_SRGB colour format?
bool gsIsSrgbFormat(VkFormat format);

// The 8-bit UNORM format with the same layout as an *_SRGB one; `format`
// itself for anything else.
VkFormat gsUnormSiblingOf(VkFormat format);

// Pick the colour swapchain format from the runtime's xrEnumerateSwapchainFormats
// list — the ONE choice every leg (macOS, Linux, Android) makes, so no leg can
// drift from the rule again (INV-4.6).
//
// Returns the first 8-bit *_SRGB format in runtime order, else the first 8-bit
// UNORM, else formats[0] (VK_FORMAT_UNDEFINED for an empty list).
//
// Why _SRGB is not optional: since DisplayXR runtime v2.21.7 (#1589/#1610) the
// compositor reads a swapchain honestly, as OpenXR specifies — an _SRGB image
// holds ENCODED colour, and anything else "will be treated as linear values"
// and gets sRGB-encoded on the way to the panel. These renderers produce
// display-referred bytes, so on an UNORM swapchain they are encoded a second
// time: lifted blacks, desaturated, washed out (Android leg, v1.29.0 and
// earlier, which preferred UNORM). On an _SRGB swapchain gsCmdBlitToSwapchain
// lands the same bytes unchanged and they reach the panel as authored.
//
// DXR_SWAPCHAIN_ENCODING=unorm reverses the preference, for A/B only (it
// reproduces the washed-out picture on a v2.21.7+ runtime).
int64_t gsChooseSwapchainFormat(const int64_t* formats, uint32_t count);

// Make `scratch` a (width x height) image in the UNORM sibling of
// `swapchainFormat`, (re)creating it only when missing or of the wrong
// size/format. No-op (returns true, leaves `scratch` empty) for a non-sRGB
// swapchain. Returns false only when an sRGB swapchain needs one and creation
// failed. The caller must own `scratch` exclusively (no GPU use in flight).
bool gsEnsureSwapchainScratch(VkDevice device,
                              VkPhysicalDevice physDevice,
                              GsImage& scratch,
                              uint32_t width,
                              uint32_t height,
                              VkFormat swapchainFormat);

// Record the transfer of `src` region (0,0)-(srcW,srcH) onto `dst` region
// (dstX,dstY)+(dstW,dstH). `src` must be in TRANSFER_SRC_OPTIMAL and `dst` in
// TRANSFER_DST_OPTIMAL; both are left there. `scratch` (from
// gsEnsureSwapchainScratch) is used when `dstFormat` is *_SRGB and it covers
// dstW x dstH; otherwise this is a direct blit.
void gsCmdBlitToSwapchain(VkCommandBuffer cmd,
                          VkImage src,
                          uint32_t srcW,
                          uint32_t srcH,
                          VkImage dst,
                          VkFormat dstFormat,
                          int32_t dstX,
                          int32_t dstY,
                          uint32_t dstW,
                          uint32_t dstH,
                          VkFilter filter,
                          const GsImage& scratch);

// Destroy an image, its view, and free memory.
void gsDestroyImage(VkDevice device, GsImage& img);

// Upload CPU data to a device-local buffer via a staging buffer.
bool gsUploadBuffer(VkDevice device,
                    VkPhysicalDevice physDevice,
                    VkQueue queue,
                    VkCommandPool cmdPool,
                    GsBuffer& dst,
                    const void* data,
                    VkDeviceSize size);

// Size of the largest DEVICE_LOCAL memory heap (0 when none is reported).
uint64_t gsLargestDeviceLocalHeap(VkPhysicalDevice physDevice);

// Upload CPU data into a device-local buffer a piece at a time, so a large scene goes
// up over several frames (gs_load_queue.h) instead of stalling one. Owns a small
// host-visible staging buffer, a command pool and a fence on `queue`; each step()
// copies up to `budget` bytes and waits for its own copies only (never the queue or
// the device), so the frames rendering beside it are not held. The source must stay
// valid until step() returns 1 or destroy() is called. Render thread (the thread that
// submits to `queue`).
class GsChunkedUpload {
public:
    GsChunkedUpload() = default;
    ~GsChunkedUpload() { destroy(); }
    GsChunkedUpload(const GsChunkedUpload&) = delete;
    GsChunkedUpload& operator=(const GsChunkedUpload&) = delete;

    bool begin(VkDevice device, VkPhysicalDevice physDevice, VkQueue queue, uint32_t queueFamily,
               VkBuffer dst, const void* src, VkDeviceSize bytes, VkDeviceSize chunkBytes = 16ull << 20);
    // 1 = all copied, 0 = call again, -1 = failed.
    int step(VkDeviceSize budget);
    void destroy();
    bool active() const { return device_ != VK_NULL_HANDLE; }

private:
    VkDevice device_ = VK_NULL_HANDLE;
    VkQueue queue_ = VK_NULL_HANDLE;
    VkCommandPool pool_ = VK_NULL_HANDLE;
    VkCommandBuffer cmd_ = VK_NULL_HANDLE;
    VkFence fence_ = VK_NULL_HANDLE;
    GsBuffer staging_;
    void* mapped_ = nullptr;
    VkBuffer dst_ = VK_NULL_HANDLE;
    const unsigned char* src_ = nullptr;
    VkDeviceSize bytes_ = 0, done_ = 0, chunk_ = 0;
};

// ── Radix-sort subgroup-size precondition (shaders/sort.comp) ───────────────
//
// sort.comp's cross-workgroup scan is written against a specialization
// constant SUBGROUP_SIZE that the host feeds from
// VkPhysicalDeviceSubgroupProperties::subgroupSize. Two preconditions come out
// of the shader source and NEITHER was checked anywhere:
//
//   1. `shared uint[RADIX_SORT_BINS / SUBGROUP_SIZE] sums;` is indexed by
//      gl_SubgroupID, so the workgroup's subgroup count must equal
//      256 / SUBGROUP_SIZE exactly — i.e. SUBGROUP_SIZE must DIVIDE 256, and
//      must equal the real subgroup size at dispatch.
//
//   2. `subgroupBroadcast(subgroupExclusiveAdd(sums[lsID]), sID)` reduces the
//      per-subgroup sums inside ONE subgroup and broadcasts lane sID, so the
//      number of subgroups must not exceed the subgroup size:
//      256 / SUBGROUP_SIZE <= SUBGROUP_SIZE, i.e. SUBGROUP_SIZE >= 16.
//      Below 16 the broadcast lane index runs past gl_SubgroupSize (undefined
//      behaviour) and only the first SUBGROUP_SIZE of the 256/SUBGROUP_SIZE
//      bin sums are ever accumulated.
//
// So the legal set is {16, 32, 64, 128, 256}. Precondition 2 is not
// theoretical: llvmpipe — Mesa's software Vulkan device, which is what a
// headless, VM or no-GPU box falls back to — reports subgroupSize 8 with
// minSubgroupSize == maxSubgroupSize == 8, so it cannot satisfy it at all.
// The failure mode is a silently mis-sorted splat list: wrong back-to-front
// order, garbled alpha compositing, and not one validation-layer message,
// because every individual Vulkan call is legal.
//
// Returns true when `subgroupSize` is usable. On false, *whyNot (optional) is
// set to a short static string naming which precondition failed.
bool gsSortSubgroupSizeSupported(uint32_t subgroupSize, const char** whyNot);

//! True when this SPIR-V module is version 1.6 or newer.
//!
//! This is precondition 1's real trigger, and it is not where anyone looks.
//! The usual belief is that a pipeline stage created WITHOUT
//! VK_PIPELINE_SHADER_STAGE_CREATE_ALLOW_VARYING_SUBGROUP_SIZE_BIT and without
//! VkPipelineShaderStageRequiredSubgroupSizeCreateInfo is guaranteed a subgroup
//! size equal to VkPhysicalDeviceSubgroupProperties::subgroupSize. That is only
//! two thirds of the rule. The Vulkan spec (Shaders, "varying subgroup size")
//! lists THREE ways to opt in, and the first one needs no API call at all:
//!
//!     Varying subgroups are allowed if ANY of:
//!       * the shader was created from SPIR-V version 1.6 or higher
//!       * VK_SHADER_CREATE_ALLOW_VARYING_SUBGROUP_SIZE_BIT_EXT
//!       * VK_PIPELINE_SHADER_STAGE_CREATE_ALLOW_VARYING_SUBGROUP_SIZE_BIT
//!
//! glslangValidator emits SPIR-V 1.6 by default for --target-env vulkan1.3, so
//! bumping that one word in 3dgs_common/CMakeLists.txt silently forfeits the
//! guarantee, and the shared-memory array sized 256/SUBGROUP_SIZE starts being
//! indexed past its end. Measured on this project's target hardware (Intel
//! PTL, Mesa 26.0.8): at SPIR-V 1.5 the driver honours 32; at SPIR-V 1.6 with
//! identical pipeline state it reports 32 and dispatches 16.
//!
//! So the SPIR-V version is a correctness input to this shader, and the
//! renderers check it rather than trusting the build to stay pinned.
bool gsSpirvAllowsVaryingSubgroupSize(const void* spirv, size_t byteSize);

//! Longest legal subgroup size in [minSubgroupSize, maxSubgroupSize] that
//! satisfies gsSortSubgroupSizeSupported, or 0 when the device's whole range
//! is unusable. Only meaningful with VK_EXT_subgroup_size_control /
//! Vulkan 1.3; without it the size is not the app's to choose.
uint32_t gsPickSortSubgroupSize(uint32_t minSubgroupSize, uint32_t maxSubgroupSize);
