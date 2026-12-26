// See meshes.hpp.

#include "renderer_internal.hpp"

namespace lf {

MeshStore::~MeshStore() {
  if (!gpu.device) return;
  // Teardown: whatever retired meshes are still waiting on goes with it.
  gpu.waitForDevice();
  for (auto &r : retired) freeRetired(r);
  retired.clear();
  freeRetired(unfenced);
  for (auto &[handle, mesh] : meshes) {
    destroyBlas(mesh);
    gpu.release(mesh.vertices);
    gpu.release(mesh.indices);
  }
  meshes.clear();
}

void MeshStore::beginBatch() {
  if (batch.active) return;
  LF_CPU_ZONE("Mesh batch begin");
  VkCommandBufferAllocateInfo cmdInfo{
    .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
    .commandPool = gpu.pool,
    .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
    .commandBufferCount = 1,
  };
  if (vkAllocateCommandBuffers(gpu.device, &cmdInfo, &batch.cmd) != VK_SUCCESS) {
    batch.cmd = VK_NULL_HANDLE;
    return;
  }
  VkCommandBufferBeginInfo begin{
    .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
    .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
  };
  if (vkBeginCommandBuffer(batch.cmd, &begin) != VK_SUCCESS) {
    vkFreeCommandBuffers(gpu.device, gpu.pool, 1, &batch.cmd);
    batch.cmd = VK_NULL_HANDLE;
    return;
  }
  batch.active = true;
}

bool MeshStore::tryBeginUpload() {
  collectRetired();
  // Count upload submissions only. An ordinary frame may also retire meshes.
  if (std::count_if(retired.begin(), retired.end(),
                    [](const Retired& r) { return r.cmd != VK_NULL_HANDLE; }) >= 3)
    return false;
  beginBatch();
  return batch.active;
}

bool MeshStore::endBatch(bool wait) {
  if (!batch.active) return true;
  LF_CPU_ZONE("Mesh batch submit");
  batch.active = false;
  bool ok = true;
  if (!batch.builds.empty()) {
    // Every copy before any build: the builds read the vertex and index
    // buffers the copies just wrote.
    VkMemoryBarrier toBuild{
      .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
      .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
      .dstAccessMask = VK_ACCESS_SHADER_READ_BIT |
                       VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR,
    };
    vkCmdPipelineBarrier(batch.cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR, 0,
                         1, &toBuild, 0, nullptr, 0, nullptr);
    // Each build has its own scratch, so one call builds them all at once.
    std::vector<VkAccelerationStructureBuildGeometryInfoKHR> infos;
    std::vector<const VkAccelerationStructureBuildRangeInfoKHR *> ranges;
    infos.reserve(batch.builds.size());
    ranges.reserve(batch.builds.size());
    for (PendingBuild &pb : batch.builds) {
      pb.info.pGeometries = &pb.geometry; // the vector no longer moves
      infos.push_back(pb.info);
      ranges.push_back(&pb.range);
    }
    gpu.cmdBuildAS(batch.cmd, uint32_t(infos.size()), infos.data(), ranges.data());
  }
  if (!wait) {
    // Later draws share this queue. Make copies and BLAS writes visible
    // to vertex fetch, TLAS construction and ray queries in those submits.
    VkMemoryBarrier ready{.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                          .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                          .dstAccessMask = VK_ACCESS_INDEX_READ_BIT | VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT};
    VkPipelineStageFlags src = VK_PIPELINE_STAGE_TRANSFER_BIT;
    VkPipelineStageFlags dst = VK_PIPELINE_STAGE_VERTEX_INPUT_BIT;
    if (!batch.builds.empty()) {
      ready.srcAccessMask |= VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
      ready.dstAccessMask |= VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR;
      src |= VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR;
      dst |= VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
    }
    vkCmdPipelineBarrier(batch.cmd, src, dst, 0, 1, &ready, 0, nullptr, 0, nullptr);
  }

  VkFence fence = VK_NULL_HANDLE;
  VkFenceCreateInfo fenceInfo{.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
  VkSubmitInfo submit{
    .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
    .commandBufferCount = 1,
    .pCommandBuffers = &batch.cmd,
  };
  ok = vkEndCommandBuffer(batch.cmd) == VK_SUCCESS &&
       vkCreateFence(gpu.device, &fenceInfo, nullptr, &fence) == VK_SUCCESS &&
       gpu.submitQueue(1, &submit, fence) == VK_SUCCESS;
  if (ok && !wait) {
    Retired upload;
    upload.buffers.swap(batch.transient);
    upload.fence = fence;
    upload.cmd = batch.cmd;
    retired.push_back(std::move(upload));
  } else {
    if (ok) ok = vkWaitForFences(gpu.device, 1, &fence, VK_TRUE, UINT64_MAX) == VK_SUCCESS;
    if (fence) vkDestroyFence(gpu.device, fence, nullptr);
    vkFreeCommandBuffers(gpu.device, gpu.pool, 1, &batch.cmd);
    for (Allocation &a : batch.transient) gpu.release(a);
    batch.transient.clear();
  }
  batch.cmd = VK_NULL_HANDLE;
  batch.builds.clear();

  if (!ok) {
    // Nothing of the batch can be trusted: drop its meshes.
    gpu.waitForDevice();
    for (uint32_t handle : batch.added) {
      auto it = meshes.find(handle);
      if (it == meshes.end()) continue;
      destroyBlas(it->second);
      gpu.release(it->second.vertices);
      gpu.release(it->second.indices);
      meshes.erase(it);
    }
  }
  batch.added.clear();
  return ok;
}

uint32_t MeshStore::add(const LFVertex *vertices, uint32_t vertexCount,
                        const uint32_t *indices, uint32_t indexCount,
                        char *error, size_t cap, bool buildBlas) {
  LF_CPU_ZONE("Mesh add");
  if (vertexCount == 0 || indexCount == 0 || indexCount % 3 != 0) {
    say(error, cap, "a mesh needs vertices and whole triangles");
    return 0;
  }
  // An index past the end reads memory the mesh does not own, on the GPU,
  // where nothing reports it.
  for (uint32_t i = 0; i < indexCount; ++i) {
    if (indices[i] >= vertexCount) {
      say(error, cap, "index %u names vertex %u of %u", i,
          indices[i], vertexCount);
      return 0;
    }
  }
  // Outside a batch, a batch of one: the same path either way.
  const bool own = !batch.active;
  if (own) beginBatch();
  if (!batch.active) {
    say(error, cap, "no command buffer for the upload");
    return 0;
  }

  Mesh mesh;
  const VkBufferUsageFlags rtFlags =
    (buildBlas && gpu.hasRayQuery)
      ? (VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT |
         VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR)
      : 0;
  Allocation vStage, iStage;
  if (!gpu.stage(mesh.vertices, vStage, vertices,
                 VkDeviceSize(vertexCount) * sizeof(LFVertex),
                 VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | rtFlags, batch.cmd) ||
      !gpu.stage(mesh.indices, iStage, indices,
                 VkDeviceSize(indexCount) * sizeof(uint32_t),
                 VK_BUFFER_USAGE_INDEX_BUFFER_BIT | rtFlags, batch.cmd)) {
    // A recorded copy may still name these; free them with the batch.
    batch.transient.push_back(vStage);
    batch.transient.push_back(iStage);
    batch.transient.push_back(mesh.vertices);
    batch.transient.push_back(mesh.indices);
    if (own) endBatch();
    say(error, cap, "could not upload %u vertices", vertexCount);
    return 0;
  }
  batch.transient.push_back(vStage);
  batch.transient.push_back(iStage);
  mesh.vertexCount = vertexCount;
  mesh.indexCount = indexCount;
  for (uint32_t i = 0; i < vertexCount; ++i) {
    const float *p = vertices[i].position;
    mesh.bounds.expand(float3(p[0], p[1], p[2]));
  }
  const uint32_t handle = next++;
  if (buildBlas && !prepareBlas(handle, mesh)) {
    batch.transient.push_back(mesh.vertices);
    batch.transient.push_back(mesh.indices);
    if (own) endBatch();
    say(error, cap, "could not build BLAS for %u vertices", vertexCount);
    return 0;
  }
  meshes[handle] = mesh;
  batch.added.push_back(handle);
  if (own && !endBatch()) {
    say(error, cap, "the upload of %u vertices failed on the GPU", vertexCount);
    return 0;
  }
  return handle;
}

void MeshStore::retire(Mesh &mesh) {
  if (mesh.floodOwner) {
    unfenced.floodOwners.push_back(std::move(mesh.floodOwner));
    return;
  }
  unfenced.buffers.push_back(mesh.vertices);
  unfenced.buffers.push_back(mesh.indices);
  unfenced.buffers.push_back(mesh.blasBuffer);
  if (mesh.blas) unfenced.structures.push_back(mesh.blas);
  mesh = Mesh{};
}

void MeshStore::freeRetired(Retired &r) {
  for (VkAccelerationStructureKHR as : r.structures)
    if (gpu.destroyAS) gpu.destroyAS(gpu.device, as, nullptr);
  for (Allocation &a : r.buffers) gpu.release(a);
  if (r.cmd) vkFreeCommandBuffers(gpu.device, gpu.pool, 1, &r.cmd);
  if (r.fence) vkDestroyFence(gpu.device, r.fence, nullptr);
  r = Retired{};
}

void MeshStore::remove(uint32_t handle) {
  auto it = meshes.find(handle);
  if (it == meshes.end()) return;
  // Frames already submitted may still read it, so it waits for a fence
  // behind them (collectRetired) rather than for the whole device. This used
  // to be vkDeviceWaitIdle, on the theory that meshes were rarely freed;
  // voxel LOD replaces dozens a refresh, and each wait was a stall.
  LF_CPU_ZONE("Mesh remove");
  const std::vector<Mesh::Level> levels = std::move(it->second.levels);
  retire(it->second);
  meshes.erase(it);
  for (const Mesh::Level &level : levels) remove(level.mesh);
}

void MeshStore::collectRetired() {
  if (!unfenced.buffers.empty() || !unfenced.structures.empty() || !unfenced.floodOwners.empty()) {
    // A submit of no work still signals its fence only once everything
    // submitted before it has finished: every frame that drew these meshes.
    VkFenceCreateInfo fenceInfo{.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    if (vkCreateFence(gpu.device, &fenceInfo, nullptr, &unfenced.fence) == VK_SUCCESS &&
        gpu.submitQueue(0, nullptr, unfenced.fence) == VK_SUCCESS) {
      retired.push_back(std::move(unfenced));
    } else {
      LF_CPU_ZONE("Mesh retire (device idle)");
      gpu.waitForDevice(); // no fence to wait on: the old way
      freeRetired(unfenced);
    }
    unfenced = Retired{};
  }
  size_t done = 0;
  while (done < retired.size() &&
         vkGetFenceStatus(gpu.device, retired[done].fence) == VK_SUCCESS) {
    freeRetired(retired[done]);
    ++done;
  }
  retired.erase(retired.begin(), retired.begin() + ptrdiff_t(done));
}

const Mesh *MeshStore::find(uint32_t handle) const {
  auto it = meshes.find(handle);
  return it == meshes.end() ? nullptr : &it->second;
}

void MeshStore::destroyBlas(Mesh &mesh) {
  if (mesh.blas && gpu.destroyAS) {
    gpu.destroyAS(gpu.device, mesh.blas, nullptr);
    mesh.blas = VK_NULL_HANDLE;
  }
  gpu.release(mesh.blasBuffer);
  mesh.blasAddress = 0;
}

bool MeshStore::prepareBlas(uint32_t handle, Mesh &mesh) {
  if (!gpu.hasRayQuery) return true;
  const uint32_t triCount = mesh.indexCount / 3;
  if (triCount == 0 || mesh.vertexCount == 0) return true;

  PendingBuild pb;
  pb.handle = handle;
  VkAccelerationStructureGeometryTrianglesDataKHR triangles{
    .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR,
    .vertexFormat = VK_FORMAT_R32G32B32_SFLOAT,
    .vertexData = {.deviceAddress = gpu.bufferAddress(mesh.vertices.buffer)},
    .vertexStride = sizeof(LFVertex),
    .maxVertex = mesh.vertexCount - 1,
    .indexType = VK_INDEX_TYPE_UINT32,
    .indexData = {.deviceAddress = gpu.bufferAddress(mesh.indices.buffer)},
  };
  pb.geometry = VkAccelerationStructureGeometryKHR{
    .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR,
    .geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR,
    .geometry = {.triangles = triangles},
    .flags = VK_GEOMETRY_OPAQUE_BIT_KHR,
  };
  pb.info = VkAccelerationStructureBuildGeometryInfoKHR{
    .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR,
    .type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR,
    .flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR,
    .mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR,
    .geometryCount = 1,
    .pGeometries = &pb.geometry,
  };
  VkAccelerationStructureBuildSizesInfoKHR sizeInfo{
    .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR,
  };
  gpu.getASBuildSizes(gpu.device, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR,
                      &pb.info, &triCount, &sizeInfo);

  if (!gpu.allocate(mesh.blasBuffer, sizeInfo.accelerationStructureSize,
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
  if (gpu.createAS(gpu.device, &createInfo, nullptr, &mesh.blas) != VK_SUCCESS) {
    gpu.release(mesh.blasBuffer);
    return false;
  }

  Allocation scratch;
  if (!gpu.allocate(scratch, sizeInfo.buildScratchSize + gpu.scratchAlign,
                    VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                      VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                    VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) {
    destroyBlas(mesh);
    return false;
  }
  batch.transient.push_back(scratch);
  pb.info.dstAccelerationStructure = mesh.blas;
  pb.info.scratchData.deviceAddress =
    alignUp(gpu.bufferAddress(scratch.buffer), gpu.scratchAlign);
  pb.range = VkAccelerationStructureBuildRangeInfoKHR{
    .primitiveCount = triCount,
    .primitiveOffset = 0,
    .firstVertex = 0,
    .transformOffset = 0,
  };
  // Valid from creation; the build fills it in by the time anything traces.
  VkAccelerationStructureDeviceAddressInfoKHR addrInfo{
    .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR,
    .accelerationStructure = mesh.blas,
  };
  mesh.blasAddress = gpu.getASAddress(gpu.device, &addrInfo);
  if (mesh.blasAddress == 0) {
    destroyBlas(mesh);
    return false;
  }
  batch.builds.push_back(pb);
  return true;
}

void MeshStore::destroyTlas(Tlas &tlas) {
  if (tlas.handle && gpu.destroyAS) {
    gpu.destroyAS(gpu.device, tlas.handle, nullptr);
    tlas.handle = VK_NULL_HANDLE;
  }
  gpu.release(tlas.buffer);
  gpu.release(tlas.scratch);
  gpu.release(tlas.instances);
  tlas.capacity = 0;
}

bool MeshStore::ensureTlas(Tlas &current, VkDescriptorSet sceneSet,
                           uint32_t instanceCount) {
  if (!gpu.hasRayQuery) return true;
  if (current.handle != VK_NULL_HANDLE && instanceCount <= current.capacity) return true;

  const uint32_t newCap =
    std::max<uint32_t>(16u, std::max(instanceCount, current.capacity * 2u));

  // The one there is stays until this one is whole: the frame's descriptors
  // name it, and rays into one that was destroyed lose the GPU.
  Tlas tlas;

  if (!gpu.allocateShared(
        tlas.instances,
        VkDeviceSize(newCap) * sizeof(VkAccelerationStructureInstanceKHR),
        VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT |
          VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR)) {
    return false;
  }

  VkAccelerationStructureGeometryInstancesDataKHR instData{
    .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR,
    .arrayOfPointers = VK_FALSE,
    .data = {.deviceAddress = gpu.bufferAddress(tlas.instances.buffer)},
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
  gpu.getASBuildSizes(gpu.device, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR,
                      &buildInfo, &newCap, &sizeInfo);

  if (!gpu.allocate(tlas.buffer, sizeInfo.accelerationStructureSize,
                    VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR |
                      VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                    VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) ||
      !gpu.allocate(tlas.scratch, sizeInfo.buildScratchSize + gpu.scratchAlign,
                    VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                      VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                    VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) {
    gpu.release(tlas.buffer);
    gpu.release(tlas.scratch);
    gpu.release(tlas.instances);
    return false;
  }

  VkAccelerationStructureCreateInfoKHR createInfo{
    .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR,
    .buffer = tlas.buffer.buffer,
    .offset = 0,
    .size = sizeInfo.accelerationStructureSize,
    .type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR,
  };
  if (gpu.createAS(gpu.device, &createInfo, nullptr, &tlas.handle) != VK_SUCCESS) {
    gpu.release(tlas.buffer);
    gpu.release(tlas.scratch);
    gpu.release(tlas.instances);
    return false;
  }

  VkWriteDescriptorSetAccelerationStructureKHR asWrite{
    .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR,
    .accelerationStructureCount = 1,
    .pAccelerationStructures = &tlas.handle,
  };
  VkWriteDescriptorSet write{
    .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
    .pNext = &asWrite,
    .dstSet = sceneSet,
    .dstBinding = 3,
    .descriptorCount = 1,
    .descriptorType = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR,
  };
  vkUpdateDescriptorSets(gpu.device, 1, &write, 0, nullptr);
  tlas.capacity = newCap;
  std::swap(current, tlas);
  destroyTlas(tlas);
  return true;
}

void MeshStore::buildTlas(VkCommandBuffer cmd, Tlas &tlas,
                          VkDescriptorSet sceneSet, const GpuInstance *rows,
                          const GpuMaterial *mats, const Frame &frame,
                          bool volumesDrawn) {
  if (!gpu.hasRayQuery) return;
  uint32_t rtCount = 0;
  // Voxel chunks draw with a separate shading pipeline but their BLAS
  // instances are solid occluders just like the ordinary opaque meshes.
  for (const auto* list : {&frame.opaque, &frame.voxel, &frame.wax}) {
    for (const Draw& draw : *list)
      if (draw.mesh->blasAddress != 0) rtCount += draw.count;
  }
  if (volumesDrawn) {
    for (const auto &v : frame.volumes) {
      if (v.volume->blasAddress != 0) ++rtCount;
    }
  }
  for (const Draw &draw : frame.glass) {
    if (draw.mesh->blasAddress != 0) ++rtCount;
  }
  // With no memory for a larger one, what does not fit casts no shadow.
  if (!ensureTlas(tlas, sceneSet, rtCount) && !tlas.handle) return;

  auto *dstInst =
    static_cast<VkAccelerationStructureInstanceKHR *>(tlas.instances.mapped);
  uint32_t outIdx = 0;
  auto addMeshes = [&](const std::vector<Draw>& draws, uint32_t mask,
                       VkGeometryInstanceFlagsKHR extraFlags) {
    for (const Draw& draw : draws) {
      if (draw.mesh->blasAddress == 0) continue;
      for (uint32_t j = 0; j < draw.count; ++j) {
        const uint32_t rowIdx = draw.first + j;
        const float *m = rows[rowIdx].model;
        VkAccelerationStructureInstanceKHR inst{};
        for (int r = 0; r < 3; ++r) {
          for (int c = 0; c < 4; ++c) inst.transform.matrix[r][c] = m[c * 4 + r];
        }
        inst.instanceCustomIndex = rowIdx & 0xFFFFFFu;
        inst.mask = mask;
        inst.flags = VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR | extraFlags;
        inst.accelerationStructureReference = draw.mesh->blasAddress;
        if (outIdx < tlas.capacity) dstInst[outIdx++] = inst;
      }
    }
  };
  addMeshes(frame.opaque, kRayMaskSolid, 0);
  addMeshes(frame.voxel, kRayMaskSolid, 0);
  // Wax lets some light through and its shading can look past its own mask.
  addMeshes(frame.wax, kRayMaskWax, VK_GEOMETRY_INSTANCE_FORCE_NO_OPAQUE_BIT_KHR);
  if (volumesDrawn) {
    for (const auto &v : frame.volumes) {
      if (v.volume->blasAddress == 0) continue;
      const float *m = rows[v.row].model;
      VkAccelerationStructureInstanceKHR inst{};
      for (int r = 0; r < 3; ++r) {
        for (int c = 0; c < 4; ++c) inst.transform.matrix[r][c] = m[c * 4 + r];
      }
      inst.instanceCustomIndex = v.row & 0xFFFFFFu;
      inst.mask = kRayMaskWax;
      inst.flags = VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR |
                   VK_GEOMETRY_INSTANCE_FORCE_NO_OPAQUE_BIT_KHR;
      inst.accelerationStructureReference = v.volume->blasAddress;
      if (outIdx < tlas.capacity) dstInst[outIdx++] = inst;
    }
  }
  // Glass: the material's colour (sRGB, as the shaders take it) in the
  // custom index, 8 bits a channel.
  for (const Draw &draw : frame.glass) {
    if (draw.mesh->blasAddress == 0) continue;
    const GpuInstance &row = rows[draw.first];
    const GpuMaterial &mat = mats[row.materialIndex];
    VkAccelerationStructureInstanceKHR inst{};
    for (int r = 0; r < 3; ++r) {
      for (int c = 0; c < 4; ++c) inst.transform.matrix[r][c] = row.model[c * 4 + r];
    }
    auto channel = [](float v) {
      return uint32_t(std::lround(std::clamp(v, 0.0f, 1.0f) * 255.0f));
    };
    inst.instanceCustomIndex = channel(mat.color[0]) | (channel(mat.color[1]) << 8) |
                               (channel(mat.color[2]) << 16);
    inst.mask = kRayMaskGlass;
    inst.flags = VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR |
                 VK_GEOMETRY_INSTANCE_FORCE_NO_OPAQUE_BIT_KHR;
    inst.accelerationStructureReference = draw.mesh->blasAddress;
    if (outIdx < tlas.capacity) dstInst[outIdx++] = inst;
  }

  VkAccelerationStructureGeometryInstancesDataKHR instData{
    .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR,
    .arrayOfPointers = VK_FALSE,
    .data = {.deviceAddress = gpu.bufferAddress(tlas.instances.buffer)},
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
    .dstAccelerationStructure = tlas.handle,
    .geometryCount = 1,
    .pGeometries = &geom,
    .scratchData = {
      .deviceAddress = alignUp(gpu.bufferAddress(tlas.scratch.buffer), gpu.scratchAlign),
    },
  };
  VkAccelerationStructureBuildRangeInfoKHR rangeInfo{
    .primitiveCount = outIdx,
    .primitiveOffset = 0,
    .firstVertex = 0,
    .transformOffset = 0,
  };
  const VkAccelerationStructureBuildRangeInfoKHR *pRange = &rangeInfo;
  gpu.cmdBuildAS(cmd, 1, &buildInfo, &pRange);

  barrier(cmd,
          VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
          VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR,
          VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
          VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR);
}

}  // namespace lf
