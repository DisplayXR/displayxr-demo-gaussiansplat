// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  Vulkan buffer helper for the ghost hands (see hand_vk_buffer.h).
 */

#include "hand_vk_buffer.h"

#include <cstdint>

#include "hand_log.h"

namespace gshands {

uint32_t handFindMemoryType(VkPhysicalDevice physDevice, uint32_t typeFilter, VkMemoryPropertyFlags props) {
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(physDevice, &mp);
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++) {
        if ((typeFilter & (1u << i)) && (mp.memoryTypes[i].propertyFlags & props) == props) return i;
    }
    return UINT32_MAX;
}

HandBuffer handCreateBuffer(VkDevice device, VkPhysicalDevice physDevice, VkDeviceSize size,
                            VkBufferUsageFlags usage, VkMemoryPropertyFlags memProps) {
    HandBuffer buf;
    VkBufferCreateInfo ci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    ci.size = size;
    ci.usage = usage;
    ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (vkCreateBuffer(device, &ci, nullptr, &buf.buffer) != VK_SUCCESS) {
        HAND_ERR("HandRenderer: vkCreateBuffer(%llu bytes) failed", (unsigned long long)size);
        buf.buffer = VK_NULL_HANDLE;
        return buf;
    }
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(device, buf.buffer, &req);
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = handFindMemoryType(physDevice, req.memoryTypeBits, memProps);
    if (ai.memoryTypeIndex == UINT32_MAX || vkAllocateMemory(device, &ai, nullptr, &buf.memory) != VK_SUCCESS) {
        HAND_ERR("HandRenderer: buffer memory (%llu bytes) unavailable", (unsigned long long)req.size);
        vkDestroyBuffer(device, buf.buffer, nullptr);
        buf.buffer = VK_NULL_HANDLE;
        buf.memory = VK_NULL_HANDLE;
        return buf;
    }
    vkBindBufferMemory(device, buf.buffer, buf.memory, 0);
    buf.size = size;
    return buf;
}

void handDestroyBuffer(VkDevice device, HandBuffer& buf) {
    if (buf.buffer != VK_NULL_HANDLE) vkDestroyBuffer(device, buf.buffer, nullptr);
    if (buf.memory != VK_NULL_HANDLE) vkFreeMemory(device, buf.memory, nullptr);
    buf = HandBuffer();
}

} // namespace gshands
