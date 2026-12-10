// Buffers and their memory: allocation, staging uploads, the per-frame
// instance and overlay buffers.

#include "renderer_internal.hpp"

uint32_t LFRenderer::memoryType(uint32_t bits, VkMemoryPropertyFlags wanted,
                                VkMemoryPropertyFlags forbidden) const {
  VkPhysicalDeviceMemoryProperties props{};
  vkGetPhysicalDeviceMemoryProperties(physical, &props);
  for (uint32_t i = 0; i < props.memoryTypeCount; ++i) {
    if ((bits & (1u << i)) &&
        (props.memoryTypes[i].propertyFlags & wanted) == wanted &&
        (props.memoryTypes[i].propertyFlags & forbidden) == 0) {
      return i;
    }
  }
  return UINT32_MAX;
}

bool LFRenderer::allocate(Allocation &out, VkDeviceSize size, VkBufferUsageFlags usage,
                          VkMemoryPropertyFlags properties) {
  if (allocator == VK_NULL_HANDLE) return false;
  VkBufferCreateInfo info{
    .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
    .size = size,
    .usage = usage,
    .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
  };
  VmaAllocationCreateInfo allocInfo{};
  if (properties & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) {
    allocInfo.usage = VMA_MEMORY_USAGE_AUTO;
    allocInfo.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT |
                      VMA_ALLOCATION_CREATE_MAPPED_BIT;
    if (properties & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) {
      allocInfo.requiredFlags = VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    }
  } else {
    allocInfo.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
  }
  VmaAllocationInfo resultInfo{};
  if (vmaCreateBuffer(allocator, &info, &allocInfo, &out.buffer,
                      &out.allocation, &resultInfo) != VK_SUCCESS) {
    out = Allocation{};
    return false;
  }
  out.mapped = resultInfo.pMappedData;
  out.size = size;
  return true;
}

void LFRenderer::release(Allocation &a) {
  if (allocator == VK_NULL_HANDLE) return;
  if (a.buffer) vmaDestroyBuffer(allocator, a.buffer, a.allocation);
  a = Allocation{};
}

bool LFRenderer::allocateShared(Allocation &out, VkDeviceSize size,
                                VkBufferUsageFlags usage) {
  return allocate(out, size, usage,
                  VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                    VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
}

bool LFRenderer::upload(Allocation &out, const void *bytes, VkDeviceSize size,
                        VkBufferUsageFlags usage) {
  Allocation staging;
  if (!allocateShared(staging, size, VK_BUFFER_USAGE_TRANSFER_SRC_BIT)) {
    return false;
  }
  std::memcpy(staging.mapped, bytes, size);
  if (!allocate(out, size, usage | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) {
    release(staging);
    return false;
  }
  VkCommandBufferAllocateInfo cmdInfo{
    .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
    .commandPool = pool,
    .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
    .commandBufferCount = 1,
  };
  VkCommandBuffer cmd = VK_NULL_HANDLE;
  VkFence fence = VK_NULL_HANDLE;
  VkFenceCreateInfo fenceInfo{.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
  bool ok = vkAllocateCommandBuffers(device, &cmdInfo, &cmd) == VK_SUCCESS &&
            vkCreateFence(device, &fenceInfo, nullptr, &fence) == VK_SUCCESS;
  if (ok) {
    VkCommandBufferBeginInfo begin{
      .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
      .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    };
    vkBeginCommandBuffer(cmd, &begin);
    VkBufferCopy region{.size = size};
    vkCmdCopyBuffer(cmd, staging.buffer, out.buffer, 1, &region);
    vkEndCommandBuffer(cmd);
    VkSubmitInfo submit{
      .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
      .commandBufferCount = 1,
      .pCommandBuffers = &cmd,
    };
    // Fenced: the next frame's submit on the same queue would order the
    // copy before its reads anyway, but the staging buffer is freed below.
    ok = vkQueueSubmit(queue, 1, &submit, fence) == VK_SUCCESS &&
         vkWaitForFences(device, 1, &fence, VK_TRUE, UINT64_MAX) == VK_SUCCESS;
  }
  if (cmd) vkFreeCommandBuffers(device, pool, 1, &cmd);
  if (fence) vkDestroyFence(device, fence, nullptr);
  release(staging);
  if (!ok) release(out);
  return ok;
}

bool LFRenderer::reserve(Buffer &b, uint32_t instanceCount, uint32_t commandCount) {
  const VkDeviceSize wantInstances =
    std::max<VkDeviceSize>(64, instanceCount) * sizeof(GpuInstance);
  if (b.instances.size < wantInstances) {
    release(b.instances);
    // Doubled, so a scene that grows one node at a time does not
    // reallocate every frame.
    if (!allocateShared(b.instances, wantInstances * 2,
                        VK_BUFFER_USAGE_STORAGE_BUFFER_BIT)) {
      return false;
    }
    VkDescriptorBufferInfo bufferInfo{b.instances.buffer, 0, VK_WHOLE_SIZE};
    VkWriteDescriptorSet write{
      .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
      .dstSet = b.set,
      .dstBinding = 0,
      .descriptorCount = 1,
      .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
      .pBufferInfo = &bufferInfo,
    };
    vkUpdateDescriptorSets(device, 1, &write, 0, nullptr);
  }
  const VkDeviceSize wantCommands =
    std::max<VkDeviceSize>(16, commandCount) *
    sizeof(VkDrawIndexedIndirectCommand);
  if (b.commands.size < wantCommands) {
    release(b.commands);
    if (!allocateShared(b.commands, wantCommands * 2,
                        VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT)) {
      return false;
    }
  }
  return true;
}

void LFRenderer::uploadOverlay(Buffer &b, const LFOverlayVertex *lines, uint32_t lineCount,
                               const LFOverlayVertex *tris, uint32_t triCount,
                               uint32_t &outLines, uint32_t &outTris) {
  outLines = 0;
  outTris = 0;
  auto copyInto = [&](Allocation &alloc, const LFOverlayVertex *src, uint32_t count) -> uint32_t {
    if (src == nullptr || count == 0) return 0;
    const VkDeviceSize bytes = VkDeviceSize(count) * sizeof(LFOverlayVertex);
    if (alloc.size < bytes) {
      release(alloc);
      if (!allocateShared(alloc, std::max<VkDeviceSize>(bytes * 2, 4096),
                          VK_BUFFER_USAGE_VERTEX_BUFFER_BIT)) {
        return 0;
      }
    }
    std::memcpy(alloc.mapped, src, bytes);
    return count;
  };
  outLines = copyInto(b.overlayLines, lines, lineCount);
  outTris = copyInto(b.overlayTris, tris, triCount);
}
