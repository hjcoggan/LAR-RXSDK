/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2020 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#include <algorithm>
#include <cstring>
#include <utility>
#include <vector>

#include <rex/assert.h>
#include "gpu/xenos/vulkan/command_processor.h"
#include "gpu/xenos/vulkan/deferred_command_buffer.h"
#include "gpu/xenos/vulkan/shared_memory.h"
#include "gpu/xenos/physical_memory.h"
#include <rex/logging/log_category.h>
#include <rex/platform/perf.h>
#include <rex/math.h>
#include <rex/bit.h>
#include "gpu/xenos/host/vulkan/vulkan_objects.h"

namespace rex::gpu::vulkan {

VulkanSharedMemory::VulkanSharedMemory(VulkanCommandProcessor& command_processor,
                                       IPhysicalMemory& memory, IPhysicalWriteWatch& watch,
                                       VkPipelineStageFlags guest_shader_pipeline_stages)
    : SharedMemory(memory, watch, command_processor.GetXenosSettings()),
      command_processor_(command_processor),
      guest_shader_pipeline_stages_(guest_shader_pipeline_stages) {}

VulkanSharedMemory::~VulkanSharedMemory() {
  Shutdown(true);
}

bool VulkanSharedMemory::Initialize() {
  SetExactWriteInvalidation(command_processor_.GetXenosSettings().exact_write_invalidation.Get());
  InitializeCommon();

  const gpu::vulkan::VulkanDevice* const vulkan_device = command_processor_.GetVulkanDevice();
  const gpu::vulkan::VulkanDevice::Functions& dfn = vulkan_device->GetFunctions();
  const VkDevice device = vulkan_device->GetDevice();

  const VkBufferCreateFlags sparse_flags =
      VK_BUFFER_CREATE_SPARSE_BINDING_BIT | VK_BUFFER_CREATE_SPARSE_RESIDENCY_BIT;

  VkBufferCreateInfo buffer_create_info;
  buffer_create_info.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
  buffer_create_info.pNext = nullptr;
  buffer_create_info.flags = sparse_flags;
  buffer_create_info.size = kBufferSize;
  buffer_create_info.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                             VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT;
  buffer_create_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
  buffer_create_info.queueFamilyIndexCount = 0;
  buffer_create_info.pQueueFamilyIndices = nullptr;
  if (command_processor_.GetVulkanSettings().sparse_shared_memory.Get() &&
      vulkan_device->GetProperties().sparseResidencyBuffer) {
    if (dfn.vkCreateBuffer(device, &buffer_create_info, nullptr, &buffer_) == VK_SUCCESS) {
      VkMemoryRequirements buffer_memory_requirements;
      dfn.vkGetBufferMemoryRequirements(device, buffer_, &buffer_memory_requirements);
      if (rex::bit_scan_forward(buffer_memory_requirements.memoryTypeBits &
                                    vulkan_device->GetMemoryTypes().device_local,
                                &buffer_memory_type_)) {
        u32 allocation_size_log2;
        rex::bit_scan_forward(
            std::max(static_cast<u64>(buffer_memory_requirements.alignment), static_cast<u64>(1)),
            &allocation_size_log2);
        if (allocation_size_log2 < kBufferSizeLog2) {
          // Windows drivers cap allocations at 4096 in total, so use at most 1024 here.
          InitializeSparseHostGPUMemory(
              std::max(allocation_size_log2, std::max(kHostGPUMemoryOptimalSparseAllocationLog2,
                                                      kBufferSizeLog2 - static_cast<u32>(10))));
        } else {
          dfn.vkDestroyBuffer(device, buffer_, nullptr);
          buffer_ = VK_NULL_HANDLE;
        }
      } else {
        REXGPU_ERROR(
            "Shared memory: Failed to get a device-local Vulkan memory type "
            "for the sparse buffer");
        dfn.vkDestroyBuffer(device, buffer_, nullptr);
        buffer_ = VK_NULL_HANDLE;
      }
    } else {
      REXGPU_ERROR("Shared memory: Failed to create the {} MB Vulkan sparse buffer",
                   kBufferSize >> 20);
    }
  }

  if (buffer_ == VK_NULL_HANDLE) {
    REXGPU_INFO(
        "Vulkan sparse binding is not used for shared memory emulation. Video "
        "memory usage may increase significantly because a full {} MB buffer "
        "will be created",
        kBufferSize >> 20);
    buffer_create_info.flags &= ~sparse_flags;
    if (dfn.vkCreateBuffer(device, &buffer_create_info, nullptr, &buffer_) != VK_SUCCESS) {
      REXGPU_ERROR("Shared memory: Failed to create the {} MB Vulkan buffer", kBufferSize >> 20);
      Shutdown();
      return false;
    }
    VkMemoryRequirements buffer_memory_requirements;
    dfn.vkGetBufferMemoryRequirements(device, buffer_, &buffer_memory_requirements);
    if (!rex::bit_scan_forward(buffer_memory_requirements.memoryTypeBits &
                                   vulkan_device->GetMemoryTypes().device_local,
                               &buffer_memory_type_)) {
      REXGPU_ERROR(
          "Shared memory: Failed to get a device-local Vulkan memory type for "
          "the buffer");
      Shutdown();
      return false;
    }
    VkMemoryAllocateInfo buffer_memory_allocate_info;
    VkMemoryAllocateInfo* buffer_memory_allocate_info_last = &buffer_memory_allocate_info;
    buffer_memory_allocate_info.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    buffer_memory_allocate_info.pNext = nullptr;
    buffer_memory_allocate_info.allocationSize = buffer_memory_requirements.size;
    buffer_memory_allocate_info.memoryTypeIndex = buffer_memory_type_;
    VkMemoryDedicatedAllocateInfo buffer_memory_dedicated_allocate_info;
    if (vulkan_device->GetExtensions().ext_1_1_KHR_dedicated_allocation) {
      buffer_memory_allocate_info_last->pNext = &buffer_memory_dedicated_allocate_info;
      buffer_memory_allocate_info_last =
          reinterpret_cast<VkMemoryAllocateInfo*>(&buffer_memory_dedicated_allocate_info);
      buffer_memory_dedicated_allocate_info.sType =
          VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO;
      buffer_memory_dedicated_allocate_info.pNext = nullptr;
      buffer_memory_dedicated_allocate_info.image = VK_NULL_HANDLE;
      buffer_memory_dedicated_allocate_info.buffer = buffer_;
    }
    VkDeviceMemory buffer_memory;
    if (dfn.vkAllocateMemory(device, &buffer_memory_allocate_info, nullptr, &buffer_memory) !=
        VK_SUCCESS) {
      REXGPU_ERROR(
          "Shared memory: Failed to allocate {} MB of memory for the Vulkan "
          "buffer",
          kBufferSize >> 20);
      Shutdown();
      return false;
    }
    buffer_memory_.push_back(buffer_memory);
    if (dfn.vkBindBufferMemory(device, buffer_, buffer_memory, 0) != VK_SUCCESS) {
      REXGPU_ERROR("Shared memory: Failed to bind memory to the Vulkan buffer");
      Shutdown();
      return false;
    }
  }

  last_usage_ = Usage::kTransferDestination;
  last_written_range_ = std::make_pair<u32, u32>(0, 0);

  upload_buffer_pool_ = std::make_unique<gpu::vulkan::VulkanUploadBufferPool>(
      vulkan_device, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
      rex::RoundUpPow2(gpu::vulkan::VulkanUploadBufferPool::kDefaultPageSize,
                       static_cast<size_t>(1) << GetPageSizeLog2()));

  return true;
}

void VulkanSharedMemory::Shutdown(bool from_destructor) {
  upload_buffer_pool_.reset();

  const gpu::vulkan::VulkanDevice* const vulkan_device = command_processor_.GetVulkanDevice();
  const gpu::vulkan::VulkanDevice::Functions& dfn = vulkan_device->GetFunctions();
  const VkDevice device = vulkan_device->GetDevice();

  gpu::vulkan::objects::DestroyAndNullHandle(dfn.vkDestroyBuffer, device, buffer_);
  for (VkDeviceMemory memory : buffer_memory_) {
    dfn.vkFreeMemory(device, memory, nullptr);
  }
  buffer_memory_.clear();

  if (!from_destructor) {
    ShutdownCommon();
  }
}

void VulkanSharedMemory::CompletedSubmissionUpdated() {
  upload_buffer_pool_->Reclaim(command_processor_.GetCompletedSubmission());
}

void VulkanSharedMemory::EndSubmission() {
  upload_buffer_pool_->FlushWrites();
}

void VulkanSharedMemory::Use(Usage usage, std::pair<u32, u32> written_range) {
  written_range.first = std::min(written_range.first, kBufferSize);
  written_range.second = std::min(written_range.second, kBufferSize - written_range.first);
  REX_ASSERT(usage != Usage::kRead || !written_range.second);
  if (last_usage_ != usage || last_written_range_.second) {
    VkPipelineStageFlags src_stage_mask, dst_stage_mask;
    VkAccessFlags src_access_mask, dst_access_mask;
    GetUsageMasks(last_usage_, src_stage_mask, src_access_mask);
    GetUsageMasks(usage, dst_stage_mask, dst_access_mask);
    VkDeviceSize offset, size;
    if (last_usage_ == usage) {
      offset = static_cast<VkDeviceSize>(last_written_range_.first);
      size = static_cast<VkDeviceSize>(last_written_range_.second);
    } else {
      // A usage change covers all earlier writes.
      offset = 0;
      size = VK_WHOLE_SIZE;
      last_usage_ = usage;
    }
    command_processor_.PushBufferMemoryBarrier(
        buffer_, offset, size, src_stage_mask, dst_stage_mask, src_access_mask, dst_access_mask,
        VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, false);
  }
  last_written_range_ = written_range;
}

bool VulkanSharedMemory::AllocateSparseHostGPUMemoryRange(u32 offset_allocations,
                                                          u32 length_allocations) {
  if (!length_allocations) {
    return true;
  }

  const gpu::vulkan::VulkanDevice* const vulkan_device = command_processor_.GetVulkanDevice();
  const gpu::vulkan::VulkanDevice::Functions& dfn = vulkan_device->GetFunctions();
  const VkDevice device = vulkan_device->GetDevice();

  VkMemoryAllocateInfo memory_allocate_info;
  memory_allocate_info.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
  memory_allocate_info.pNext = nullptr;
  memory_allocate_info.allocationSize = length_allocations
                                        << GetHostGPUMemorySparseGranularityLog2();
  memory_allocate_info.memoryTypeIndex = buffer_memory_type_;
  VkDeviceMemory memory;
  if (dfn.vkAllocateMemory(device, &memory_allocate_info, nullptr, &memory) != VK_SUCCESS) {
    REXGPU_FAIL(false, "Shared memory failed to allocate sparse buffer memory");
  }
  buffer_memory_.push_back(memory);

  VkSparseMemoryBind bind;
  bind.resourceOffset = offset_allocations << GetHostGPUMemorySparseGranularityLog2();
  bind.size = memory_allocate_info.allocationSize;
  bind.memory = memory;
  bind.memoryOffset = 0;
  bind.flags = 0;
  VkPipelineStageFlags bind_wait_stage_mask =
      VK_PIPELINE_STAGE_VERTEX_INPUT_BIT | VK_PIPELINE_STAGE_VERTEX_SHADER_BIT |
      VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
      VK_PIPELINE_STAGE_TRANSFER_BIT;
  if (vulkan_device->GetProperties().tessellationShader) {
    bind_wait_stage_mask |= VK_PIPELINE_STAGE_TESSELLATION_EVALUATION_SHADER_BIT;
  }
  command_processor_.SparseBindBuffer(buffer_, 1, &bind, bind_wait_stage_mask);

  return true;
}

bool VulkanSharedMemory::UploadByteRanges(
    const std::vector<std::pair<u32, u32>>& upload_byte_ranges) {
  if (upload_byte_ranges.empty()) {
    return true;
  }
  // The ranges are in any order, so the barrier covers all of them.
  u32 bounds_start = UINT32_MAX;
  u32 bounds_end = 0;
  // The pages the bytes are in, for the hoisting, which decides by pages.
  hoist_byte_pages_temp_.clear();
  for (const std::pair<u32, u32>& range : upload_byte_ranges) {
    bounds_start = std::min(bounds_start, range.first);
    bounds_end = std::max(bounds_end, range.first + range.second);
    if (range.second) {
      const u32 page_first = range.first >> GetPageSizeLog2();
      const u32 page_last = (range.first + range.second - 1) >> GetPageSizeLog2();
      hoist_byte_pages_temp_.emplace_back(page_first, page_last - page_first + 1);
    }
  }
  // The hot pages' bytes join the upload hoisting like the page uploads (BeginHoistedUpload and
  // EndHoistedUpload only know pages, so this is where bytes meet them): a draw that needs a hot
  // page, which is every draw that uses one, then does not end the render pass for it unless a
  // draw before it in the render pass has read a page of these bytes, or an upload of one is in the
  // render pass already (the page marks decide, and a miss is the in-place path below).
  const bool hoist = BeginHoistedUpload(hoist_byte_pages_temp_);
  if (!hoist) {
    // The buffer is written, so its usage changes through Use, like in UploadRanges; the barriers
    // are submitted with the render pass ended, which also ends the hoisting for that render pass
    // (EndRenderPass clears hoist_render_pass_).
    Use(Usage::kTransferDestination, std::make_pair(bounds_start, bounds_end - bounds_start));
    command_processor_.SubmitBarriers(true);
  }
  DeferredCommandBuffer& command_buffer = command_processor_.GetDeferredCommandBuffer();
  u64 submission_current = command_processor_.GetCurrentSubmission();
  bool successful = true;
  upload_regions_.clear();
  VkBuffer upload_buffer_previous = VK_NULL_HANDLE;
  for (const std::pair<u32, u32>& range : upload_byte_ranges) {
    u32 start = range.first;
    u32 remaining = range.second;
    while (remaining) {
      VkBuffer upload_buffer;
      VkDeviceSize upload_buffer_offset, upload_buffer_size;
      u8* upload_buffer_mapping =
          upload_buffer_pool_->RequestPartial(submission_current, remaining, 64, upload_buffer,
                                              upload_buffer_offset, upload_buffer_size);
      if (upload_buffer_mapping == nullptr) {
        REXGPU_ERROR("Shared memory: Failed to get a Vulkan upload buffer");
        successful = false;
        break;
      }
      upload_buffer_size = std::min(upload_buffer_size, VkDeviceSize(remaining));
      const u8* upload_source =
          GetPhysicalForRead(GetMemory(), start, static_cast<u32>(upload_buffer_size));
      if (!upload_source) {
        successful = false;
        break;
      }
      std::memcpy(upload_buffer_mapping, upload_source, upload_buffer_size);
      if (upload_buffer_previous != upload_buffer && !upload_regions_.empty()) {
        command_buffer.CmdVkCopyBuffer(upload_buffer_previous, buffer_,
                                       static_cast<u32>(upload_regions_.size()),
                                       upload_regions_.data());
        upload_regions_.clear();
      }
      upload_buffer_previous = upload_buffer;
      VkBufferCopy& upload_region = upload_regions_.emplace_back();
      upload_region.srcOffset = upload_buffer_offset;
      upload_region.dstOffset = VkDeviceSize(start);
      upload_region.size = upload_buffer_size;
      start += static_cast<u32>(upload_buffer_size);
      remaining -= static_cast<u32>(upload_buffer_size);
    }
    if (!successful) {
      break;
    }
  }
  if (!upload_regions_.empty()) {
    command_buffer.CmdVkCopyBuffer(upload_buffer_previous, buffer_,
                                   static_cast<u32>(upload_regions_.size()),
                                   upload_regions_.data());
    upload_regions_.clear();
  }
  if (hoist) {
    // Also after a failure, to leave the hoisted commands well-formed (the caller uploads the
    // whole pages after a failure, which then finds these pages marked and is done in place).
    EndHoistedUpload(upload_byte_ranges);
  }
  return successful;
}

bool VulkanSharedMemory::UploadRanges(const std::vector<std::pair<u32, u32>>& upload_page_ranges) {
  REX_PROFILE_SCOPE("gpu");
  if (upload_page_ranges.empty()) {
    return true;
  }
  bool hoist = BeginHoistedUpload(upload_page_ranges);
  if (!hoist) {
    // The ranges are sorted, so front and back bound the barrier.
    Use(Usage::kTransferDestination,
        std::make_pair(upload_page_ranges.front().first << GetPageSizeLog2(),
                       (upload_page_ranges.back().first + upload_page_ranges.back().second -
                        upload_page_ranges.front().first)
                           << GetPageSizeLog2()));
    command_processor_.SubmitBarriers(true);
  }
  DeferredCommandBuffer& command_buffer = command_processor_.GetDeferredCommandBuffer();
  u64 submission_current = command_processor_.GetCurrentSubmission();
  bool successful = true;
  upload_regions_.clear();
  VkBuffer upload_buffer_previous = VK_NULL_HANDLE;
  for (auto upload_range : upload_page_ranges) {
    u32 upload_range_start = upload_range.first;
    u32 upload_range_length = upload_range.second;
    while (upload_range_length) {
      VkBuffer upload_buffer;
      VkDeviceSize upload_buffer_offset, upload_buffer_size;
      u8* upload_buffer_mapping = upload_buffer_pool_->RequestPartial(
          submission_current, upload_range_length << GetPageSizeLog2(),
          static_cast<size_t>(1) << GetPageSizeLog2(), upload_buffer, upload_buffer_offset,
          upload_buffer_size);
      if (upload_buffer_mapping == nullptr) {
        REXGPU_ERROR("Shared memory: Failed to get a Vulkan upload buffer");
        successful = false;
        break;
      }
      MarkRangeValid(upload_range_start << GetPageSizeLog2(), static_cast<u32>(upload_buffer_size),
                     false);
      const u8* upload_source =
          GetPhysicalForRead(GetMemory(), upload_range_start << GetPageSizeLog2(),
                             static_cast<u32>(upload_buffer_size));
      if (!upload_source) {
        successful = false;
        break;
      }
      std::memcpy(upload_buffer_mapping, upload_source, upload_buffer_size);
      if (upload_buffer_previous != upload_buffer && !upload_regions_.empty()) {
        REX_ASSERT(upload_buffer_previous != VK_NULL_HANDLE);
        command_buffer.CmdVkCopyBuffer(upload_buffer_previous, buffer_,
                                       static_cast<u32>(upload_regions_.size()),
                                       upload_regions_.data());
        upload_regions_.clear();
      }
      upload_buffer_previous = upload_buffer;
      VkBufferCopy& upload_region = upload_regions_.emplace_back();
      upload_region.srcOffset = upload_buffer_offset;
      upload_region.dstOffset = static_cast<VkDeviceSize>(upload_range_start) << GetPageSizeLog2();
      upload_region.size = upload_buffer_size;
      u32 upload_buffer_pages = static_cast<u32>(upload_buffer_size >> GetPageSizeLog2());
      upload_range_start += upload_buffer_pages;
      upload_range_length -= upload_buffer_pages;
    }
    if (!successful) {
      break;
    }
  }
  if (!upload_regions_.empty()) {
    REX_ASSERT(upload_buffer_previous != VK_NULL_HANDLE);
    command_buffer.CmdVkCopyBuffer(upload_buffer_previous, buffer_,
                                   static_cast<u32>(upload_regions_.size()),
                                   upload_regions_.data());
    upload_regions_.clear();
  }
  if (hoist) {
    hoist_page_ranges_temp_.clear();
    for (const std::pair<u32, u32>& range : upload_page_ranges) {
      hoist_page_ranges_temp_.emplace_back(range.first << GetPageSizeLog2(),
                                           range.second << GetPageSizeLog2());
    }
    EndHoistedUpload(hoist_page_ranges_temp_);
  }
  return successful;
}

bool VulkanSharedMemory::BeginHoistedUpload(
    const std::vector<std::pair<u32, u32>>& upload_page_ranges) {
  // In a render pass whose draws have not read these pages, copy before the
  // render pass instead of ending it: between a barrier after everything that
  // read the buffer before the render pass and one before the render pass's
  // reads, which all the uploads hoisted before the same render pass share.
  if (last_usage_ != Usage::kRead || last_written_range_.second ||
      !command_processor_.CanHoistSharedMemoryUpload(upload_page_ranges)) {
    return false;
  }
  command_processor_.BeginHoistedCommands();
  u64 hoist_render_pass_serial = command_processor_.hoist_render_pass_serial();
  if (hoist_render_pass_serial_ != hoist_render_pass_serial) {
    hoist_render_pass_serial_ = hoist_render_pass_serial;
    WriteUsageBarrier(Usage::kRead, Usage::kTransferDestination);
  } else {
    command_processor_.GetDeferredCommandBuffer().TruncateHoistedStream(
        hoist_closing_barrier_offset_);
  }
  return true;
}

void VulkanSharedMemory::EndHoistedUpload(
    const std::vector<std::pair<u32, u32>>& upload_byte_ranges) {
  hoist_closing_barrier_offset_ =
      command_processor_.GetDeferredCommandBuffer().hoisted_stream_size();
  WriteUsageBarrier(Usage::kTransferDestination, Usage::kRead);
  command_processor_.EndHoistedCommands();
  // Another upload of these pages before this render pass would need a barrier
  // between the two copies: let it end the render pass instead.
  for (const std::pair<u32, u32>& range : upload_byte_ranges) {
    command_processor_.MarkSharedMemoryReadInRenderPass(range.first, range.second);
  }
}

void VulkanSharedMemory::WriteUsageBarrier(Usage from, Usage to) {
  VkPipelineStageFlags src_stage_mask, dst_stage_mask;
  VkAccessFlags src_access_mask, dst_access_mask;
  GetUsageMasks(from, src_stage_mask, src_access_mask);
  GetUsageMasks(to, dst_stage_mask, dst_access_mask);
  VkBufferMemoryBarrier barrier;
  barrier.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
  barrier.pNext = nullptr;
  barrier.srcAccessMask = src_access_mask;
  barrier.dstAccessMask = dst_access_mask;
  barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  barrier.buffer = buffer_;
  barrier.offset = 0;
  barrier.size = VK_WHOLE_SIZE;
  command_processor_.GetDeferredCommandBuffer().CmdVkPipelineBarrier(
      src_stage_mask, dst_stage_mask, 0, 0, nullptr, 1, &barrier, 0, nullptr);
}

void VulkanSharedMemory::GetUsageMasks(Usage usage, VkPipelineStageFlags& stage_mask,
                                       VkAccessFlags& access_mask) const {
  switch (usage) {
    case Usage::kComputeWrite:
      stage_mask = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
      access_mask = VK_ACCESS_SHADER_READ_BIT;
      return;
    case Usage::kTransferDestination:
      stage_mask = VK_PIPELINE_STAGE_TRANSFER_BIT;
      access_mask = VK_ACCESS_TRANSFER_WRITE_BIT;
      return;
    default:
      break;
  }
  stage_mask = VK_PIPELINE_STAGE_VERTEX_INPUT_BIT | guest_shader_pipeline_stages_;
  access_mask = VK_ACCESS_INDEX_READ_BIT | VK_ACCESS_SHADER_READ_BIT;
  switch (usage) {
    case Usage::kRead:
      stage_mask |= VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT;
      access_mask |= VK_ACCESS_TRANSFER_READ_BIT;
      break;
    case Usage::kGuestDrawReadWrite:
      access_mask |= VK_ACCESS_SHADER_WRITE_BIT;
      break;
    default:
      REX_UNHANDLED_CASE(usage);
  }
}

}  // namespace rex::gpu::vulkan
