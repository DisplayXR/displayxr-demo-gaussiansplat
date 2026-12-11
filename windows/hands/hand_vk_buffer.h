// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  The one Vulkan buffer helper the ghost-hand renderer needs (a
 *         host-visible vertex / index ring), kept local so the hand code does
 *         not depend on either splat renderer's internals.
 */
#pragma once

#include <vulkan/vulkan.h>

namespace gshands {

struct HandBuffer {
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkDeviceSize size = 0;
};

//! Buffer + bound memory of the first type matching `memProps`; an empty
//! HandBuffer (buffer == VK_NULL_HANDLE) on failure.
HandBuffer handCreateBuffer(VkDevice device, VkPhysicalDevice physDevice, VkDeviceSize size,
                            VkBufferUsageFlags usage, VkMemoryPropertyFlags memProps);
void handDestroyBuffer(VkDevice device, HandBuffer& buf);

//! Memory type index for `typeFilter` with all of `props`, or UINT32_MAX.
uint32_t handFindMemoryType(VkPhysicalDevice physDevice, uint32_t typeFilter, VkMemoryPropertyFlags props);

} // namespace gshands
