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
#include <atomic>
#include <cstring>
#include <memory>
#include <utility>

#include <rex/assert.h>
#include <rex/bit.h>
#include <rex/chrono.h>
#include <rex/platform/perf.h>
#include <rex/logging/log_category.h>
#include "gpu/xenos/shared_memory.h"
#include <rex/math.h>
#include <rex/memory.h>

namespace rex::gpu {

namespace {

static_assert(std::atomic_ref<u64>::is_always_lock_free);
static_assert(std::atomic_ref<u64>::required_alignment == alignof(u64));

/** Writes valid page bits atomically so they can be read without the lock. */
void StoreBits(u64& bits, u64 value) {
  std::atomic_ref<u64>(bits).store(value, std::memory_order_relaxed);
}

}  // namespace

SharedMemory::SharedMemory(IPhysicalMemory& memory, IPhysicalWriteWatch& watch,
                           const XenosSettings& settings)
    : physical_memory_(memory), write_watch_(watch), settings_(settings) {
  page_size_log2_ = rex::log2_ceil(static_cast<u32>(rex::memory::GetPageSize()));
}

SharedMemory::~SharedMemory() {
  log::NoThrow(log::gpu, [this] { ShutdownCommon(); });
}

void SharedMemory::InitializeCommon() {
  num_system_page_flags_ = ((kBufferSize >> page_size_log2_) + 63) / 64;
  system_page_flags_valid_.assign(num_system_page_flags_, 0);
  system_page_flags_valid_and_gpu_written_.assign(num_system_page_flags_, 0);
  page_heat_.assign(static_cast<size_t>(num_system_page_flags_) * 64, 0);
  page_hot_until_ms_.assign(static_cast<size_t>(num_system_page_flags_) * 64, 0);
  page_heat_decay_ms_ = 0;
  page_hot_latest_until_ms_ = 0;

  write_listener_ = write_watch_.AddWriteListener(*this);
  write_listener_registered_ = true;
}

void SharedMemory::InitializeSparseHostGPUMemory(u32 granularity_log2) {
  REX_ASSERT(granularity_log2 <= kBufferSizeLog2);
  REX_ASSERT(host_gpu_memory_sparse_granularity_log2_ == UINT32_MAX);
  host_gpu_memory_sparse_granularity_log2_ = granularity_log2;
  host_gpu_memory_sparse_allocated_.resize(
      static_cast<size_t>(1) << (std::max(kBufferSizeLog2 - granularity_log2, static_cast<u32>(6)) -
                                 6));
}

void SharedMemory::ShutdownCommon() {
  FireWatches(0, (kBufferSize - 1) >> page_size_log2_, false);
  REX_ASSERT(global_watches_.empty());
  // No watches remain, so guest threads cannot reach the pools without the lock.
  watch_node_first_free_ = nullptr;
  watch_node_current_pool_allocated_ = 0;
  watch_node_pools_.clear();
  watch_range_first_free_ = nullptr;
  watch_range_current_pool_allocated_ = 0;
  watch_range_pools_.clear();

  if (write_listener_registered_) {
    write_listener_ = ScopeGuard();
    write_listener_registered_ = false;
  }

  if (host_gpu_memory_sparse_used_bytes_) {
    host_gpu_memory_sparse_used_bytes_ = 0;
    REX_PROFILE_PLOT("gpu/shared_memory/host_gpu_memory_sparse_used_mb", 0);
  }
  if (host_gpu_memory_sparse_allocations_) {
    host_gpu_memory_sparse_allocations_ = 0;
    REX_PROFILE_PLOT("gpu/shared_memory/host_gpu_memory_sparse_allocations", 0);
  }
  host_gpu_memory_sparse_allocated_.clear();
  host_gpu_memory_sparse_allocated_.shrink_to_fit();
  host_gpu_memory_sparse_granularity_log2_ = UINT32_MAX;

  system_page_flags_valid_.clear();
  system_page_flags_valid_.shrink_to_fit();
  system_page_flags_valid_and_gpu_written_.clear();
  system_page_flags_valid_and_gpu_written_.shrink_to_fit();
  page_heat_.clear();
  page_heat_.shrink_to_fit();
  page_hot_until_ms_.clear();
  page_hot_until_ms_.shrink_to_fit();
  pending_hot_page_watches_.clear();
  has_pending_hot_page_watches_.store(false, std::memory_order_relaxed);
  num_system_page_flags_ = 0;
}

void SharedMemory::InvalidateAllPages() {
  auto lock = AcquireLock();

  for (u64& bits : system_page_flags_valid_) {
    StoreBits(bits, 0);
  }
  std::fill(system_page_flags_valid_and_gpu_written_.begin(),
            system_page_flags_valid_and_gpu_written_.end(), static_cast<u64>(0));
}

void SharedMemory::SetSystemPageFlagsValidWithGPUDataWritten() {
  auto lock = AcquireLock();

  for (u32 i = 0; i < num_system_page_flags_; ++i) {
    StoreBits(system_page_flags_valid_[i], system_page_flags_valid_and_gpu_written_[i]);
  }
}

void SharedMemory::SetExactWriteInvalidation(bool exact) {
  auto lock = AcquireLock();
  exact_write_invalidation_ = exact;
}

void SharedMemory::ClearCache() {
  // GPU written data is kept, so the watches fire as GPU invalidations.
  FireWatches(0, (kBufferSize - 1) >> page_size_log2_, true);
  // No watches remain, so guest threads cannot reach the pools without the lock.
  watch_node_first_free_ = nullptr;
  watch_node_current_pool_allocated_ = 0;
  watch_node_pools_.clear();
  watch_range_first_free_ = nullptr;
  watch_range_current_pool_allocated_ = 0;
  watch_range_pools_.clear();
  SetSystemPageFlagsValidWithGPUDataWritten();
}

SharedMemory::GlobalWatchHandle SharedMemory::RegisterGlobalWatch(GlobalWatchCallback callback,
                                                                  void* callback_context) {
  auto watch = std::make_unique<GlobalWatch>();
  watch->callback = callback;
  watch->callback_context = callback_context;
  GlobalWatch* raw = watch.get();

  auto lock = AcquireLock();
  global_watches_.push_back(std::move(watch));

  return reinterpret_cast<GlobalWatchHandle>(raw);
}

void SharedMemory::UnregisterGlobalWatch(GlobalWatchHandle handle) {
  auto watch = reinterpret_cast<GlobalWatch*>(handle);
  std::unique_ptr<GlobalWatch> removed;
  {
    auto lock = AcquireLock();
    auto it = std::find_if(
        global_watches_.begin(), global_watches_.end(),
        [watch](const std::unique_ptr<GlobalWatch>& entry) { return entry.get() == watch; });
    REX_ASSERT(!(it == global_watches_.end()));
    if (it != global_watches_.end()) {
      removed = std::move(*it);
      global_watches_.erase(it);
    }
  }
}

SharedMemory::WatchHandle SharedMemory::WatchMemoryRange(const ScopeGuard&, u32 start, u32 length,
                                                         WatchCallback callback,
                                                         void* callback_context,
                                                         void* callback_data,
                                                         u64 callback_argument) {
  if (length == 0 || start >= kBufferSize) {
    return nullptr;
  }
  length = std::min(length, kBufferSize - start);
  u32 watch_page_first = start >> page_size_log2_;
  u32 watch_page_last = (start + length - 1) >> page_size_log2_;
  u32 bucket_first = watch_page_first << page_size_log2_ >> kWatchBucketSizeLog2;
  u32 bucket_last = watch_page_last << page_size_log2_ >> kWatchBucketSizeLog2;

  WatchRange* range = watch_range_first_free_;
  if (range != nullptr) {
    watch_range_first_free_ = range->next_free;
  } else {
    if (watch_range_pools_.empty() || watch_range_current_pool_allocated_ >= kWatchRangePoolSize) {
      watch_range_pools_.push_back(
          std::make_unique_for_overwrite<WatchRange[]>(kWatchRangePoolSize));
      watch_range_current_pool_allocated_ = 0;
    }
    range = &(watch_range_pools_.back()[watch_range_current_pool_allocated_++]);
  }
  range->callback = callback;
  range->callback_context = callback_context;
  range->callback_data = callback_data;
  range->callback_argument = callback_argument;
  range->page_first = watch_page_first;
  range->page_last = watch_page_last;

  WatchNode* node_previous = nullptr;
  for (u32 i = bucket_first; i <= bucket_last; ++i) {
    WatchNode* node = watch_node_first_free_;
    if (node != nullptr) {
      watch_node_first_free_ = node->next_free;
    } else {
      if (watch_node_pools_.empty() || watch_node_current_pool_allocated_ >= kWatchNodePoolSize) {
        watch_node_pools_.push_back(
            std::make_unique_for_overwrite<WatchNode[]>(kWatchNodePoolSize));
        watch_node_current_pool_allocated_ = 0;
      }
      node = &(watch_node_pools_.back()[watch_node_current_pool_allocated_++]);
    }
    node->range = range;
    node->range_node_next = nullptr;
    if (node_previous != nullptr) {
      node_previous->range_node_next = node;
    } else {
      range->node_first = node;
    }
    node_previous = node;
    node->bucket_node_previous = nullptr;
    node->bucket_node_next = watch_buckets_[i];
    if (watch_buckets_[i] != nullptr) {
      watch_buckets_[i]->bucket_node_previous = node;
    }
    watch_buckets_[i] = node;
  }

  // A hot page is not write-protected, so a guest write to it never faults and would never fire
  // this watch: what was loaded from it (a texture the CPU rewrites every frame, such as a movie's
  // planes) would stay as loaded until the page cooled down. Watching wins: the watched hot pages
  // are tracked again (still invalid), so the next write faults and fires the watch. A page that
  // keeps being written turns hot again after gpu.xenos.shared_memory_hot_page_faults faults, and
  // the next load cools it again. The protection itself waits for ApplyPendingHotPageWatches, as
  // the write watch lock is held here.
  const u32 now_ms = static_cast<u32>(rex::Clock::QueryHostUptimeMillis());
  if (write_listener_registered_ && AnyPageHot(now_ms)) {
    u32 run_first = UINT32_MAX;
    for (u32 page = watch_page_first; page <= watch_page_last + 1; ++page) {
      if (page <= watch_page_last && IsPageHot(page, now_ms)) {
        page_hot_until_ms_[page] = now_ms;
        if (run_first == UINT32_MAX) {
          run_first = page;
        }
      } else if (run_first != UINT32_MAX) {
        pending_hot_page_watches_.emplace_back(run_first, page - run_first);
        run_first = UINT32_MAX;
      }
    }
    has_pending_hot_page_watches_.store(!pending_hot_page_watches_.empty(),
                                        std::memory_order_release);
  }

  return reinterpret_cast<WatchHandle>(range);
}

void SharedMemory::UnwatchMemoryRange(const ScopeGuard&, WatchHandle handle) {
  UnlinkWatchRange(reinterpret_cast<WatchRange*>(handle));
}

void SharedMemory::FireWatches(u32 page_first, u32 page_last, bool invalidated_by_gpu) {
  auto lock = AcquireLock();
  FireWatchesLocked(page_first, page_last, invalidated_by_gpu);
}

void SharedMemory::FireWatchesLocked(u32 page_first, u32 page_last, bool invalidated_by_gpu) {
  u32 address_first = page_first << page_size_log2_;
  u32 address_last = (page_last << page_size_log2_) + ((1 << page_size_log2_) - 1);
  u32 bucket_first = address_first >> kWatchBucketSizeLog2;
  u32 bucket_last = address_last >> kWatchBucketSizeLog2;

  for (const auto& global_watch : global_watches_) {
    global_watch->callback(global_watch->callback_context, address_first, address_last,
                           invalidated_by_gpu);
  }

  for (u32 i = bucket_first; i <= bucket_last; ++i) {
    WatchNode* node = watch_buckets_[i];
    while (node != nullptr) {
      WatchRange* range = node->range;
      // Fetch the next node first, since the callback breaks the links.
      node = node->bucket_node_next;
      if (page_first <= range->page_last && page_last >= range->page_first) {
        range->callback(range->callback_context, range->callback_data, range->callback_argument,
                        invalidated_by_gpu);
        UnlinkWatchRange(range);
      }
    }
  }
}

void SharedMemory::RangeWrittenByGPU(u32 start, u32 length) {
  if (length == 0 || start >= kBufferSize) {
    return;
  }
  length = std::min(length, kBufferSize - start);
  u32 end = start + length - 1;
  u32 page_first = start >> page_size_log2_;
  u32 page_last = end >> page_size_log2_;

  FireWatches(page_first, page_last, true);

  MarkRangeValid(start, length, true);
}

bool SharedMemory::IsRangeValid(const ScopeGuard&, u32 start, u32 length) const {
  if (length == 0 || start >= kBufferSize) {
    return true;
  }
  length = std::min(length, kBufferSize - start);
  u32 page_first = start >> page_size_log2_;
  u32 page_last = (start + length - 1) >> page_size_log2_;
  u32 block_first = page_first >> 6;
  u32 block_last = page_last >> 6;
  for (u32 i = block_first; i <= block_last; ++i) {
    u64 range_bits = UINT64_MAX;
    if (i == block_first) {
      range_bits &= ~((static_cast<u64>(1) << (page_first & 63)) - 1);
    }
    if (i == block_last && (page_last & 63) != 63) {
      range_bits &= (static_cast<u64>(1) << ((page_last & 63) + 1)) - 1;
    }
    const u64 valid = std::atomic_ref<u64>(const_cast<u64&>(system_page_flags_valid_[i]))
                          .load(std::memory_order_relaxed);
    if ((valid & range_bits) != range_bits) {
      return false;
    }
  }
  return true;
}

bool SharedMemory::AreAllPagesValidUnlocked(u32 start, u32 length) {
  u32 page_first = start >> page_size_log2_;
  u32 page_last = (start + length - 1) >> page_size_log2_;
  u32 block_first = page_first >> 6;
  u32 block_last = page_last >> 6;
  for (u32 i = block_first; i <= block_last; ++i) {
    u64 range_bits = UINT64_MAX;
    if (i == block_first) {
      range_bits &= ~((static_cast<u64>(1) << (page_first & 63)) - 1);
    }
    if (i == block_last && (page_last & 63) != 63) {
      range_bits &= (static_cast<u64>(1) << ((page_last & 63) + 1)) - 1;
    }
    // Only the GPU thread sets bits, so a relaxed load is enough.
    u64 valid = std::atomic_ref<u64>(system_page_flags_valid_[i]).load(std::memory_order_relaxed);
    if ((valid & range_bits) != range_bits) {
      return false;
    }
  }
  return true;
}

bool SharedMemory::AllocateSparseHostGPUMemoryRange([[maybe_unused]] u32 offset_allocations,
                                                    [[maybe_unused]] u32 length_allocations) {
  REX_ASSERT_ALWAYS(
      "Sparse host GPU memory allocation has been initialized, but the "
      "implementation doesn't provide AllocateSparseHostGPUMemoryRange");
  return false;
}

void SharedMemory::MarkRangeValid(u32 start, u32 length, bool written_by_gpu) {
  if (length == 0 || start >= kBufferSize) {
    return;
  }
  length = std::min(length, kBufferSize - start);
  u32 last = start + length - 1;
  u32 valid_page_first = start >> page_size_log2_;
  u32 valid_page_last = last >> page_size_log2_;
  u32 valid_block_first = valid_page_first >> 6;
  u32 valid_block_last = valid_page_last >> 6;

  // Data uploaded from guest memory to a hot page is good for this request
  // only: the page is not marked valid and not watched (data the GPU wrote is
  // different, it exists nowhere else, so it is tracked as usual).
  const u32 now_ms = static_cast<u32>(rex::Clock::QueryHostUptimeMillis());
  bool skipped_hot_pages = false;
  {
    auto lock = AcquireLock();
    const bool check_hot = !written_by_gpu && AnyPageHot(now_ms);

    for (u32 i = valid_block_first; i <= valid_block_last; ++i) {
      u64 valid_bits = UINT64_MAX;
      if (i == valid_block_first) {
        valid_bits &= ~((static_cast<u64>(1) << (valid_page_first & 63)) - 1);
      }
      if (i == valid_block_last && (valid_page_last & 63) != 63) {
        valid_bits &= (static_cast<u64>(1) << ((valid_page_last & 63) + 1)) - 1;
      }
      if (check_hot) {
        const u64 hot_bits = HotPageMask(i, now_ms) & valid_bits;
        if (hot_bits) {
          skipped_hot_pages = true;
          valid_bits &= ~hot_bits;
        }
      }
      std::atomic_ref<u64> valid(system_page_flags_valid_[i]);
      valid.store(valid.load(std::memory_order_relaxed) | valid_bits, std::memory_order_relaxed);
      u64& gpu_written = system_page_flags_valid_and_gpu_written_[i];
      gpu_written = written_by_gpu ? (gpu_written | valid_bits) : (gpu_written & ~valid_bits);
    }
  }

  if (write_listener_registered_) {
    if (!skipped_hot_pages) {
      write_watch_.WatchPhysicalWrites(
          {valid_page_first << page_size_log2_, (valid_page_last - valid_page_first + 1)
                                                    << page_size_log2_});
    } else {
      // Watch the runs of pages between the hot ones.
      // CHECK: page_hot_until_ms_ is read here after the lock is released, as in the fork; at
      // worst a page turning hot at this moment is watched, or left unwatched, one request early.
      u32 run_first = UINT32_MAX;
      for (u32 page = valid_page_first; page <= valid_page_last + 1; ++page) {
        const bool watch = page <= valid_page_last && !IsPageHot(page, now_ms);
        if (watch) {
          if (run_first == UINT32_MAX) {
            run_first = page;
          }
        } else if (run_first != UINT32_MAX) {
          write_watch_.WatchPhysicalWrites(
              {run_first << page_size_log2_, (page - run_first) << page_size_log2_});
          run_first = UINT32_MAX;
        }
      }
    }
  }
}

u64 SharedMemory::HotPageMask(u32 block, u32 now_ms) const {
  u64 mask = 0;
  const u32* until = &page_hot_until_ms_[static_cast<size_t>(block) * 64];
  for (u32 n = 0; n < 64; ++n) {
    if (static_cast<i32>(until[n] - now_ms) > 0) {
      mask |= static_cast<u64>(1) << n;
    }
  }
  return mask;
}

void SharedMemory::ApplyPendingHotPageWatches() {
  if (!has_pending_hot_page_watches_.load(std::memory_order_acquire)) {
    return;
  }
  std::vector<std::pair<u32, u32>> runs;
  {
    auto lock = AcquireLock();
    runs.swap(pending_hot_page_watches_);
    has_pending_hot_page_watches_.store(false, std::memory_order_release);
  }
  for (const std::pair<u32, u32>& run : runs) {
    write_watch_.WatchPhysicalWrites({run.first << page_size_log2_, run.second << page_size_log2_});
  }
}

void SharedMemory::UnlinkWatchRange(WatchRange* range) {
  u32 bucket = range->page_first << page_size_log2_ >> kWatchBucketSizeLog2;
  WatchNode* node = range->node_first;
  while (node != nullptr) {
    WatchNode* node_next = node->range_node_next;
    if (node->bucket_node_previous != nullptr) {
      node->bucket_node_previous->bucket_node_next = node->bucket_node_next;
    } else {
      watch_buckets_[bucket] = node->bucket_node_next;
    }
    if (node->bucket_node_next != nullptr) {
      node->bucket_node_next->bucket_node_previous = node->bucket_node_previous;
    }
    node->next_free = watch_node_first_free_;
    watch_node_first_free_ = node;
    node = node_next;
    ++bucket;
  }
  range->next_free = watch_range_first_free_;
  watch_range_first_free_ = range;
}

bool SharedMemory::AreAllPagesValid(const std::pair<u32, u32>* ranges, size_t count) {
  for (size_t i = 0; i < count; ++i) {
    const u32 start = ranges[i].first;
    const u32 length = ranges[i].second;
    if (!length) {
      continue;
    }
    if (start > kBufferSize || (kBufferSize - start) < length) {
      // The full path reports the bad range.
      return false;
    }
    const u32 page_first = start >> page_size_log2_;
    const u32 page_last = (start + length - 1) >> page_size_log2_;
    const u32 block_first = page_first >> 6;
    const u32 block_last = page_last >> 6;
    for (u32 block = block_first; block <= block_last; ++block) {
      u64 needed = UINT64_MAX;
      if (block == block_first) {
        needed &= ~((static_cast<u64>(1) << (page_first & 63)) - 1);
      }
      if (block == block_last && (page_last & 63) != 63) {
        needed &= (static_cast<u64>(1) << ((page_last & 63) + 1)) - 1;
      }
      // No lock: a page seen as valid may be one that a concurrent invalidation is about to clear,
      // which is the same as an invalidation right after a locked check.
      const u64 valid =
          std::atomic_ref<u64>(system_page_flags_valid_[block]).load(std::memory_order_relaxed);
      if ((valid & needed) != needed) {
        return false;
      }
    }
  }
  return true;
}

bool SharedMemory::RequestRanges(const std::pair<u32, u32>* ranges, size_t count,
                                  bool watch_after_upload) {
  if (ranges == nullptr || !count) {
    return true;
  }

  size_t non_empty_count = 0;
  for (size_t i = 0; i < count; ++i) {
    u32 start = ranges[i].first;
    u32 length = ranges[i].second;
    if (!length) {
      continue;
    }
    if (start > kBufferSize || (kBufferSize - start) < length) {
      return false;
    }
    ++non_empty_count;
  }
  if (!non_empty_count) {
    return true;
  }

  REX_PROFILE_SCOPE("gpu");

  // Allocate every range, valid or not: a resolve can make pages valid without allocating them.
  bool all_valid = settings_.shared_memory_request_fast_path.Get();
  for (size_t i = 0; i < count; ++i) {
    u32 start = ranges[i].first;
    u32 length = ranges[i].second;
    if (!length) {
      continue;
    }
    if (!AllocateHostGPUMemory(start, length)) {
      return false;
    }
    if (all_valid) {
      all_valid = AreAllPagesValidUnlocked(start, length);
    }
  }
  if (all_valid) {
    return true;
  }

  merged_ranges_.clear();
  merged_ranges_.reserve(non_empty_count);
  for (size_t i = 0; i < count; ++i) {
    if (ranges[i].second) {
      merged_ranges_.push_back(ranges[i]);
    }
  }
  std::sort(
      merged_ranges_.begin(), merged_ranges_.end(),
      [](const std::pair<u32, u32>& a, const std::pair<u32, u32>& b) { return a.first < b.first; });
  size_t merged_write = 0;
  for (size_t i = 1; i < merged_ranges_.size(); ++i) {
    std::pair<u32, u32>& range_previous = merged_ranges_[merged_write];
    const std::pair<u32, u32>& range_current = merged_ranges_[i];
    u64 previous_end =
        static_cast<u64>(range_previous.first) + static_cast<u64>(range_previous.second);
    u64 current_start = static_cast<u64>(range_current.first);
    if (current_start <= previous_end) {
      u64 current_end = current_start + static_cast<u64>(range_current.second);
      if (current_end > previous_end) {
        range_previous.second =
            static_cast<u32>(current_end - static_cast<u64>(range_previous.first));
      }
    } else {
      merged_ranges_[++merged_write] = range_current;
    }
  }
  merged_ranges_.resize(merged_write + 1);

  return UploadMergedRanges(merged_ranges_.data(), merged_ranges_.size(), count, watch_after_upload);
}

bool SharedMemory::UploadMergedRanges(const std::pair<u32, u32>* merged, size_t merged_count,
                                      [[maybe_unused]] size_t request_count,
                                      bool watch_after_upload) {
  upload_ranges_.clear();
  hot_byte_ranges_.clear();
  auto append_upload_range = [this](u32 page_start, u32 page_count) {
    if (!page_count) {
      return;
    }
    if (!upload_ranges_.empty()) {
      std::pair<u32, u32>& last_upload_range = upload_ranges_.back();
      if (last_upload_range.first + last_upload_range.second == page_start) {
        last_upload_range.second += page_count;
        return;
      }
    }
    upload_ranges_.emplace_back(page_start, page_count);
  };
  {
    auto lock = AcquireLock();
    const u32 now_ms = static_cast<u32>(rex::Clock::QueryHostUptimeMillis());
    const bool any_hot = AnyPageHot(now_ms);
    const bool upload_hot_bytes = any_hot && !watch_after_upload;
    for (size_t merged_index = 0; merged_index < merged_count; ++merged_index) {
      const std::pair<u32, u32>& range = merged[merged_index];
      u32 page_first = range.first >> page_size_log2_;
      u32 page_last = (range.first + range.second - 1) >> page_size_log2_;
      // A texture watch needs ordinary validity and write protection before the
      // backend reads the pages. A hot byte upload cannot provide either.
      if (any_hot && watch_after_upload) {
        for (u32 page = page_first; page <= page_last; ++page) {
          if (IsPageHot(page, now_ms)) {
            page_hot_until_ms_[page] = now_ms;
          }
        }
      }
      u32 block_first = page_first >> 6;
      u32 block_last = page_last >> 6;
      u32 range_start = UINT32_MAX;
      for (u32 i = block_first; i <= block_last; ++i) {
        u64 block_valid =
            std::atomic_ref<u64>(system_page_flags_valid_[i]).load(std::memory_order_relaxed);
        // Hot pages are handled below.
        if (upload_hot_bytes) {
          block_valid |= HotPageMask(i, now_ms);
        }
        if (i == block_first) {
          u64 block_before = (static_cast<u64>(1) << (page_first & 63)) - 1;
          block_valid |= block_before;
        }
        if (i == block_last && (page_last & 63) != 63) {
          u64 block_inside = (static_cast<u64>(1) << ((page_last & 63) + 1)) - 1;
          block_valid |= ~block_inside;
        }

        while (true) {
          u32 block_page;
          if (range_start == UINT32_MAX) {
            if (!rex::bit_scan_forward(~block_valid, &block_page)) {
              break;
            }
            range_start = (i << 6) + block_page;
          } else {
            u64 block_valid_from_start = block_valid;
            if (i == (range_start >> 6)) {
              block_valid_from_start &= ~((static_cast<u64>(1) << (range_start & 63)) - 1);
            }
            if (!rex::bit_scan_forward(block_valid_from_start, &block_page)) {
              break;
            }
            append_upload_range(range_start, (i << 6) + block_page - range_start);
            block_valid |= (static_cast<u64>(1) << block_page) - 1;
            range_start = UINT32_MAX;
          }
        }
      }
      if (range_start != UINT32_MAX) {
        append_upload_range(range_start, page_last + 1 - range_start);
      }
    }
    // Hot pages: always uploaded where a draw uses them, unless the GPU wrote
    // them, in which case guest memory does not have the data. Anything
    // watching such a page (a texture loaded from it) is told it may have
    // changed, since no fault will say so.
    if (upload_hot_bytes) {
      for (size_t merged_index = 0; merged_index < merged_count; ++merged_index) {
        const std::pair<u32, u32>& range = merged[merged_index];
        const u32 page_first = range.first >> page_size_log2_;
        const u32 page_last = (range.first + range.second - 1) >> page_size_log2_;
        u32 run_first = UINT32_MAX;
        for (u32 page = page_first; page <= page_last + 1; ++page) {
          const bool upload = page <= page_last && IsPageHot(page, now_ms) &&
                              !(system_page_flags_valid_and_gpu_written_[page >> 6] &
                                (static_cast<u64>(1) << (page & 63)));
          if (upload) {
            if (run_first == UINT32_MAX) {
              run_first = page;
            }
          } else if (run_first != UINT32_MAX) {
            // Only what is used, to 64-byte boundaries (a page is a multiple).
            const u64 run_start = static_cast<u64>(run_first) << page_size_log2_;
            const u64 run_end = static_cast<u64>(page) << page_size_log2_;
            const u64 asked_start = std::max(run_start, static_cast<u64>(range.first));
            const u64 asked_end = std::min(run_end, static_cast<u64>(range.first) + range.second);
            const u32 byte_start = static_cast<u32>(asked_start) & ~static_cast<u32>(63);
            const u32 byte_end = static_cast<u32>((asked_end + 63) & ~static_cast<u64>(63));
            hot_byte_ranges_.emplace_back(byte_start, byte_end - byte_start);
            FireWatchesLocked(run_first, page - 1, false);
            run_first = UINT32_MAX;
          }
        }
      }
    }
  }

  REX_PROFILE_PLOT("gpu/shared_memory/request_ranges_count", static_cast<u32>(request_count));
  REX_PROFILE_PLOT("gpu/shared_memory/request_ranges_merged_count", static_cast<u32>(merged_count));
  REX_PROFILE_PLOT("gpu/shared_memory/request_ranges_upload_count",
                   static_cast<u32>(upload_ranges_.size()));

  if (upload_ranges_.empty() && hot_byte_ranges_.empty()) {
    return true;
  }

#ifdef REXGLUE_ENABLE_PERF_COUNTERS
  u64 upload_pages = 0;
  for (const std::pair<u32, u32>& upload_range : upload_ranges_) {
    upload_pages += upload_range.second;
  }
  REX_PERF_ADD("shared_memory_upload_bytes", static_cast<i64>(upload_pages << page_size_log2_));
  REX_PERF_ADD("shared_memory_upload_ranges", static_cast<i64>(upload_ranges_.size()));
#endif

  if (!UploadRanges(upload_ranges_)) {
    return false;
  }
  if (!hot_byte_ranges_.empty() && !UploadByteRanges(hot_byte_ranges_)) {
    // No byte path in this backend: the whole pages. CHECK: D3D12 has none
    // (neither has the fork), so there a hot page is copied whole each time.
    upload_ranges_.clear();
    for (const std::pair<u32, u32>& byte_range : hot_byte_ranges_) {
      const u32 page_first = byte_range.first >> page_size_log2_;
      const u32 page_last = (byte_range.first + byte_range.second - 1) >> page_size_log2_;
      upload_ranges_.emplace_back(page_first, page_last - page_first + 1);
    }
    std::sort(upload_ranges_.begin(), upload_ranges_.end());
    return UploadRanges(upload_ranges_);
  }
  return true;
}

bool SharedMemory::RequestRange(u32 start, u32 length) {
  if (!length) {
    return true;
  }
  if (start > kBufferSize || (kBufferSize - start) < length) {
    return false;
  }

  const std::pair<u32, u32> range(start, length);
  REX_PROFILE_SCOPE("gpu");
  if (!AllocateHostGPUMemory(start, length)) {
    return false;
  }
  if (settings_.shared_memory_request_fast_path.Get() && AreAllPagesValidUnlocked(start, length)) {
    return true;
  }
  return UploadMergedRanges(&range, 1, 1);
}

PhysicalRange SharedMemory::OnPhysicalWrite(PhysicalRange range, bool exact_range) {
  u32 physical_address_start = range.address;
  u32 length = range.length;
  if (length == 0 || physical_address_start >= kBufferSize) {
    return PhysicalRange{0, UINT32_MAX};
  }
  length = std::min(length, kBufferSize - physical_address_start);
  u32 physical_address_last = physical_address_start + (length - 1);

  u32 page_first = physical_address_start >> page_size_log2_;
  u32 page_last = physical_address_last >> page_size_log2_;
  u32 block_first = page_first >> 6;
  u32 block_last = page_last >> 6;

  // A guest write fault (not an exact-range invalidation, which is the GPU
  // side or an explicit request): count it against the pages written, and
  // make a page that keeps faulting hot.
  const u32 hot_threshold = settings_.shared_memory_hot_page_faults.Get();
  if (!exact_range && hot_threshold) {
    const u32 now_ms = static_cast<u32>(rex::Clock::QueryHostUptimeMillis());
    if (static_cast<u32>(now_ms - page_heat_decay_ms_) >= 1000) {
      page_heat_decay_ms_ = now_ms;
      for (u8& heat : page_heat_) {
        heat >>= 1;
      }
    }
    const u32 hot_until =
        now_ms + std::max(settings_.shared_memory_hot_page_ms.Get(), static_cast<u32>(1));
    for (u32 page = page_first; page <= page_last; ++page) {
      if (page_heat_[page] < 255) {
        ++page_heat_[page];
      }
      if (page_heat_[page] >= hot_threshold) {
        page_heat_[page] = 0;
        page_hot_until_ms_[page] = hot_until;
        page_hot_latest_until_ms_ = hot_until;
      }
    }
  }

  if (!exact_range && !exact_write_invalidation_) {
    if (page_first & 63) {
      u64 gpu_written_start = system_page_flags_valid_and_gpu_written_[block_first];
      gpu_written_start &= (static_cast<u64>(1) << (page_first & 63)) - 1;
      page_first = (page_first & ~static_cast<u32>(63)) + (64 - rex::lzcnt(gpu_written_start));
    }
    if ((page_last & 63) != 63) {
      u64 gpu_written_end = system_page_flags_valid_and_gpu_written_[block_last];
      gpu_written_end &= ~((static_cast<u64>(1) << ((page_last & 63) + 1)) - 1);
      page_last = (page_last & ~static_cast<u32>(63)) +
                  (std::max(rex::tzcnt(gpu_written_end), static_cast<u8>(1)) - 1);
    }
  }

  REX_PERF_INC("shared_memory_write_invalidations");
  // Only an access violation passes an inexact range.
  if (!exact_range) {
    REX_PERF_INC("shared_memory_write_faults");
  }
  for (u32 i = block_first; i <= block_last; ++i) {
    u64 invalidate_bits = UINT64_MAX;
    if (i == block_first) {
      invalidate_bits &= ~((static_cast<u64>(1) << (page_first & 63)) - 1);
    }
    if (i == block_last && (page_last & 63) != 63) {
      invalidate_bits &= (static_cast<u64>(1) << ((page_last & 63) + 1)) - 1;
    }
    std::atomic_ref<u64> valid(system_page_flags_valid_[i]);
    valid.store(valid.load(std::memory_order_relaxed) & ~invalidate_bits, std::memory_order_relaxed);
    system_page_flags_valid_and_gpu_written_[i] &= ~invalidate_bits;
  }

  FireWatchesLocked(page_first, page_last, false);

  return PhysicalRange{page_first << page_size_log2_, (page_last - page_first + 1)
                                                          << page_size_log2_};
}

bool SharedMemory::AllocateHostGPUMemory(u32 start, u32 length) {
  if (host_gpu_memory_sparse_granularity_log2_ == UINT32_MAX) {
    return true;
  }
  if (!length) {
    return true;
  }
  if (start > kBufferSize || (kBufferSize - start) < length) {
    return false;
  }
  u32 page_first = start >> page_size_log2_;
  u32 page_last = (start + length - 1) >> page_size_log2_;
  u32 allocation_first = page_first << page_size_log2_ >> host_gpu_memory_sparse_granularity_log2_;
  u32 allocation_last = page_last << page_size_log2_ >> host_gpu_memory_sparse_granularity_log2_;
  while (true) {
    std::pair<size_t, size_t> allocation_range =
        rex::GetNextRangeUnset(host_gpu_memory_sparse_allocated_.data(), allocation_first,
                               allocation_last - allocation_first + 1);
    if (!allocation_range.second) {
      break;
    }
    if (!AllocateSparseHostGPUMemoryRange(static_cast<u32>(allocation_range.first),
                                          static_cast<u32>(allocation_range.second))) {
      return false;
    }
    rex::SetRange(host_gpu_memory_sparse_allocated_.data(), allocation_range.first,
                  allocation_range.second);
    ++host_gpu_memory_sparse_allocations_;
    REX_PROFILE_PLOT("gpu/shared_memory/host_gpu_memory_sparse_allocations",
                     host_gpu_memory_sparse_allocations_);
    host_gpu_memory_sparse_used_bytes_ += static_cast<u32>(allocation_range.second)
                                          << host_gpu_memory_sparse_granularity_log2_;
    REX_PROFILE_PLOT("gpu/shared_memory/host_gpu_memory_sparse_used_mb",
                     (host_gpu_memory_sparse_used_bytes_ + ((1 << 20) - 1)) >> 20);
    allocation_first = static_cast<u32>(allocation_range.first + allocation_range.second);
  }
  return true;
}

}  // namespace rex::gpu
