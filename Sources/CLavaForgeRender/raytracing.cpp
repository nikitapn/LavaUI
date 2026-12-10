// Acceleration structures for ray queries: a BLAS per mesh and per wax
// volume, and the TLAS over them rebuilt each frame.

#include "renderer_internal.hpp"

VkDeviceAddress LFRenderer::bufferAddress(VkBuffer buf) const {
  VkBufferDeviceAddressInfo info{
    .sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO,
    .buffer = buf,
  };
  return vkGetBufferDeviceAddress(device, &info);
}

void LFRenderer::destroyMeshBlas(Mesh &mesh) {
  if (mesh.blas && destroyAS) {
    destroyAS(device, mesh.blas, nullptr);
    mesh.blas = VK_NULL_HANDLE;
  }
  release(mesh.blasBuffer);
  mesh.blasAddress = 0;
}

bool LFRenderer::buildBlas(Mesh &mesh) {
  if (!hasRayQuery) return true;
  const uint32_t triCount = mesh.indexCount / 3;
  if (triCount == 0 || mesh.vertexCount == 0) return true;

  VkAccelerationStructureGeometryTrianglesDataKHR triangles{
    .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR,
    .vertexFormat = VK_FORMAT_R32G32B32_SFLOAT,
    .vertexData = {.deviceAddress = bufferAddress(mesh.vertices.buffer)},
    .vertexStride = sizeof(LFVertex),
    .maxVertex = mesh.vertexCount - 1,
    .indexType = VK_INDEX_TYPE_UINT32,
    .indexData = {.deviceAddress = bufferAddress(mesh.indices.buffer)},
  };
  VkAccelerationStructureGeometryKHR geom{
    .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR,
    .geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR,
    .geometry = {.triangles = triangles},
    .flags = VK_GEOMETRY_OPAQUE_BIT_KHR,
  };
  VkAccelerationStructureBuildGeometryInfoKHR buildInfo{
    .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR,
    .type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR,
    .flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR,
    .mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR,
    .geometryCount = 1,
    .pGeometries = &geom,
  };
  VkAccelerationStructureBuildSizesInfoKHR sizeInfo{
    .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR,
  };
  getASBuildSizes(device, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR,
                  &buildInfo, &triCount, &sizeInfo);

  if (!allocate(mesh.blasBuffer, sizeInfo.accelerationStructureSize,
                VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR |
                  VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) {
    return false;
  }
  VkAccelerationStructureCreateInfoKHR createInfo{
    .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR,
    .buffer = mesh.blasBuffer.buffer,
    .offset = 0,
    .size = sizeInfo.accelerationStructureSize,
    .type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR,
  };
  if (createAS(device, &createInfo, nullptr, &mesh.blas) != VK_SUCCESS) {
    release(mesh.blasBuffer);
    return false;
  }

  Allocation scratch;
  if (!allocate(scratch, sizeInfo.buildScratchSize + scratchAlign,
                VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                  VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) {
    destroyMeshBlas(mesh);
    return false;
  }

  buildInfo.dstAccelerationStructure = mesh.blas;
  buildInfo.scratchData.deviceAddress =
    alignUp(bufferAddress(scratch.buffer), scratchAlign);

  VkAccelerationStructureBuildRangeInfoKHR rangeInfo{
    .primitiveCount = triCount,
    .primitiveOffset = 0,
    .firstVertex = 0,
    .transformOffset = 0,
  };
  const VkAccelerationStructureBuildRangeInfoKHR *pRange = &rangeInfo;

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
    cmdBuildAS(cmd, 1, &buildInfo, &pRange);
    vkEndCommandBuffer(cmd);
    VkSubmitInfo submit{
      .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
      .commandBufferCount = 1,
      .pCommandBuffers = &cmd,
    };
    ok = vkQueueSubmit(queue, 1, &submit, fence) == VK_SUCCESS &&
         vkWaitForFences(device, 1, &fence, VK_TRUE, UINT64_MAX) == VK_SUCCESS;
  }
  if (cmd) vkFreeCommandBuffers(device, pool, 1, &cmd);
  if (fence) vkDestroyFence(device, fence, nullptr);
  release(scratch);

  if (!ok) {
    destroyMeshBlas(mesh);
    return false;
  }
  VkAccelerationStructureDeviceAddressInfoKHR addrInfo{
    .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR,
    .accelerationStructure = mesh.blas,
  };
  mesh.blasAddress = getASAddress(device, &addrInfo);
  return mesh.blasAddress != 0;
}

bool LFRenderer::ensureTlas(Buffer &b, uint32_t instanceCount) {
  if (!hasRayQuery) return true;
  if (b.tlas != VK_NULL_HANDLE && instanceCount <= b.tlasCapacity) return true;

  const uint32_t newCap =
    std::max<uint32_t>(16u, std::max(instanceCount, b.tlasCapacity * 2u));

  if (b.tlas && destroyAS) {
    destroyAS(device, b.tlas, nullptr);
    b.tlas = VK_NULL_HANDLE;
  }
  release(b.tlasBuffer);
  release(b.tlasScratch);
  release(b.tlasInstances);
  b.tlasCapacity = 0;

  if (!allocateShared(
        b.tlasInstances,
        VkDeviceSize(newCap) * sizeof(VkAccelerationStructureInstanceKHR),
        VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT |
          VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR)) {
    return false;
  }

  VkAccelerationStructureGeometryInstancesDataKHR instData{
    .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR,
    .arrayOfPointers = VK_FALSE,
    .data = {.deviceAddress = bufferAddress(b.tlasInstances.buffer)},
  };
  VkAccelerationStructureGeometryKHR geom{
    .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR,
    .geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR,
    .geometry = {.instances = instData},
  };
  VkAccelerationStructureBuildGeometryInfoKHR buildInfo{
    .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR,
    .type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR,
    .flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_BUILD_BIT_KHR,
    .mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR,
    .geometryCount = 1,
    .pGeometries = &geom,
  };
  VkAccelerationStructureBuildSizesInfoKHR sizeInfo{
    .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR,
  };
  getASBuildSizes(device, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR,
                  &buildInfo, &newCap, &sizeInfo);

  if (!allocate(b.tlasBuffer, sizeInfo.accelerationStructureSize,
                VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR |
                  VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) ||
      !allocate(b.tlasScratch, sizeInfo.buildScratchSize + scratchAlign,
                VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                  VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) {
    release(b.tlasBuffer);
    release(b.tlasScratch);
    release(b.tlasInstances);
    return false;
  }

  VkAccelerationStructureCreateInfoKHR createInfo{
    .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR,
    .buffer = b.tlasBuffer.buffer,
    .offset = 0,
    .size = sizeInfo.accelerationStructureSize,
    .type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR,
  };
  if (createAS(device, &createInfo, nullptr, &b.tlas) != VK_SUCCESS) {
    release(b.tlasBuffer);
    release(b.tlasScratch);
    release(b.tlasInstances);
    return false;
  }

  VkWriteDescriptorSetAccelerationStructureKHR asWrite{
    .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR,
    .accelerationStructureCount = 1,
    .pAccelerationStructures = &b.tlas,
  };
  VkWriteDescriptorSet write{
    .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
    .pNext = &asWrite,
    .dstSet = b.set,
    .dstBinding = 3,
    .descriptorCount = 1,
    .descriptorType = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR,
  };
  vkUpdateDescriptorSets(device, 1, &write, 0, nullptr);
  b.tlasCapacity = newCap;
  return true;
}

void LFRenderer::planVolumeBlas(VkCommandBuffer cmd, Volume &v) {
  const uint32_t capacity = v.indexCapacity() / 3;
  const uint32_t counted =
    v.countReadback.mapped ? *static_cast<const uint32_t *>(v.countReadback.mapped) / 3 : 0;
  // A margin, so a surface that grew since the count was taken is still
  // all in; what falls past it is missing from the shadows for a frame.
  const uint32_t want = std::min(capacity, counted + counted / 4 + 4096);
  if (want > v.blasCapacity) {
    vkDeviceWaitIdle(device);  // rare: growth only, and older frames use it
    if (v.blas && destroyAS) destroyAS(device, v.blas, nullptr);
    v.blas = VK_NULL_HANDLE;
    v.blasAddress = 0;
    release(v.blasBuffer);
    release(v.blasScratch);
    const uint32_t grown = std::min(capacity, want + want / 2);
    VkAccelerationStructureGeometryKHR geom = volumeGeometry(v);
    VkAccelerationStructureBuildGeometryInfoKHR info = volumeBuildInfo(geom);
    VkAccelerationStructureBuildSizesInfoKHR sizes{
      .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR,
    };
    getASBuildSizes(device, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &info,
                    &grown, &sizes);
    VkAccelerationStructureCreateInfoKHR createInfo{
      .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR,
      .size = sizes.accelerationStructureSize,
      .type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR,
    };
    const bool ok =
      allocate(v.blasBuffer, sizes.accelerationStructureSize,
               VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR |
                 VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
               VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) &&
      allocate(v.blasScratch, sizes.buildScratchSize + scratchAlign,
               VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                 VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
               VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) &&
      (createInfo.buffer = v.blasBuffer.buffer,
       createAS(device, &createInfo, nullptr, &v.blas) == VK_SUCCESS);
    if (!ok) {
      release(v.blasBuffer);
      release(v.blasScratch);
      v.blas = VK_NULL_HANDLE;
      v.blasCapacity = 0;
      v.blasTriangles = 0;
      return;
    }
    VkAccelerationStructureDeviceAddressInfoKHR addrInfo{
      .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR,
      .accelerationStructure = v.blas,
    };
    v.blasAddress = getASAddress(device, &addrInfo);
    v.blasCapacity = grown;
  }
  v.blasTriangles = want;
  vkCmdFillBuffer(cmd, v.indices.buffer, 0, VkDeviceSize(want) * 3 * sizeof(uint32_t), 0);
}

VkAccelerationStructureGeometryKHR LFRenderer::volumeGeometry(const Volume &v) const {
  VkAccelerationStructureGeometryTrianglesDataKHR triangles{
    .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR,
    .vertexFormat = VK_FORMAT_R32G32B32_SFLOAT,
    .vertexData = {.deviceAddress = bufferAddress(v.vertices.buffer)},
    .vertexStride = sizeof(LFVertex),
    .maxVertex = v.cells() - 1,
    .indexType = VK_INDEX_TYPE_UINT32,
    .indexData = {.deviceAddress = bufferAddress(v.indices.buffer)},
  };
  return VkAccelerationStructureGeometryKHR{
    .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR,
    .geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR,
    .geometry = {.triangles = triangles},
  };
}

VkAccelerationStructureBuildGeometryInfoKHR LFRenderer::volumeBuildInfo(
         const VkAccelerationStructureGeometryKHR &geom) {
  return VkAccelerationStructureBuildGeometryInfoKHR{
    .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR,
    .type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR,
    .flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_BUILD_BIT_KHR,
    .mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR,
    .geometryCount = 1,
    .pGeometries = &geom,
  };
}

void LFRenderer::buildVolumeBlas(VkCommandBuffer cmd, Volume &v) {
  if (v.countReadback.buffer) {
    VkBufferCopy copy{offsetof(VkDrawIndexedIndirectCommand, indexCount), 0,
                      sizeof(uint32_t)};
    vkCmdCopyBuffer(cmd, v.command.buffer, v.countReadback.buffer, 1, &copy);
  }
  if (!v.blas || v.blasTriangles == 0) return;
  VkAccelerationStructureGeometryKHR geom = volumeGeometry(v);
  VkAccelerationStructureBuildGeometryInfoKHR info = volumeBuildInfo(geom);
  info.dstAccelerationStructure = v.blas;
  info.scratchData.deviceAddress = alignUp(bufferAddress(v.blasScratch.buffer), scratchAlign);
  VkAccelerationStructureBuildRangeInfoKHR range{.primitiveCount = v.blasTriangles};
  const VkAccelerationStructureBuildRangeInfoKHR *pRange = &range;
  cmdBuildAS(cmd, 1, &info, &pRange);
}
