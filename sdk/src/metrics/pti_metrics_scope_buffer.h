//==============================================================
// Copyright (C) Intel Corporation
//
// SPDX-License-Identifier: MIT
// =============================================================

#ifndef SRC_API_PTI_METRICS_SCOPE_BUFFER_H_
#define SRC_API_PTI_METRICS_SCOPE_BUFFER_H_

#include <level_zero/ze_api.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <memory>
#include <string>
#include <vector>

#include "pti/pti.h"
#include "pti/pti_callback.h"

namespace {

// Key constants limiting sizes of Metrics Scope buffers

// Estimate based on metric group properties
// based on observation, the size of each collection is about 700-900 bytes,
// depending on the hardware. Choosing 960 for now, as it is divisible by 64 (cacheline size)
// TODO: ask Level-Zero for the API to query for it

constexpr size_t kEstimatedSizeOfRawRecord = 960;

// Minimum collection buffer size - bigger than estoimated one raw record size,
// so that if it gets bigger - at least one record would fit there
constexpr size_t kMinCollectionBufferSize = 2048;

constexpr size_t kMaxCollectionBufferSize = 1024 * 1024 * 1024;  // 1GB
}  // namespace

// Kernel metric data structure
struct KernelMetricData {
  uint64_t kernel_id = 0;
  const char* kernel_name = nullptr;  // owned by the scope's kernel name pool, outlives the record
  std::unique_ptr<uint8_t[]> raw_data;
  size_t data_size = 0;
  ze_command_queue_handle_t queue = nullptr;
};

namespace {

// Per-record cost besides the raw data: the record and its entry in the buffer's deque
constexpr size_t kRecordBookkeepingSize =
    sizeof(KernelMetricData) + sizeof(std::unique_ptr<KernelMetricData>);

// Used when ptiMetricsScopeSetCollectionBufferSize is not called; about 1 MB
constexpr size_t kDefaultCollectionBufferSize =
    1000 * (kEstimatedSizeOfRawRecord + kRecordBookkeepingSize);
}  // namespace

/**
 * @brief Per-device ring of collected records, bounded by the configured collection buffer size.
 * When full, the oldest records are evicted to make room and counted as lost. The capacity is
 * raised to one record if it is smaller, so a device always keeps its newest record.
 */
class PtiMetricsScopeBuffer {
 public:
  PtiMetricsScopeBuffer(size_t capacity, pti_device_handle_t device_handle)
      : capacity_(capacity), device_handle_(device_handle), handle_(NextCollectionBufferHandle()) {}

  PtiMetricsScopeBuffer(const PtiMetricsScopeBuffer&) = delete;
  PtiMetricsScopeBuffer& operator=(const PtiMetricsScopeBuffer&) = delete;

  // Opaque handle given to users; a new one is issued for each collection
  void* GetHandle() const { return handle_; }
  size_t GetUsedSize() const { return used_size_; }

  pti_device_handle_t GetDeviceHandle() const { return device_handle_; }
  size_t GetRecordCount() const { return records_.size(); }
  size_t GetLostCount() const { return lost_count_; }

  // Returns false if the record was not stored
  bool AddKernelRecord(std::unique_ptr<KernelMetricData> kernel_data) {
    if (!kernel_data) {
      SPDLOG_DEBUG("AddKernelRecord: REJECT null kernel_data");
      return false;
    }

    size_t required_space = RecordCost(*kernel_data);
    if (required_space > capacity_) {
      if (!warned_oversized_) {
        warned_oversized_ = true;
        SPDLOG_WARN(
            "Metrics Scope: record of {} bytes does not fit the collection buffer size of {} "
            "bytes on device {}; the buffer is raised to one record",
            required_space, capacity_, static_cast<void*>(device_handle_));
      }
      capacity_ = required_space;
    }

    EvictOldestUntilFits(required_space);
    records_.push_back(std::move(kernel_data));
    used_size_ += required_space;
    return true;
  }

  // Starts a new collection: discards the previous collection's records and lost count
  void Reset(size_t capacity) {
    WarnIfUncalculated();
    records_.clear();
    used_size_ = 0;
    lost_count_ = 0;
    capacity_ = capacity;
    calculated_count_ = 0;
    warned_overwritten_ = false;
    warned_oversized_ = false;
    handle_ = NextCollectionBufferHandle();
  }

  void WarnIfUncalculated() const {
    if (HasUncalculatedRecords()) {
      SPDLOG_WARN(
          "Metrics Scope: {} records from the previous collection on device {} were discarded "
          "without being calculated; call ptiMetricsScopeCalculateMetrics after each "
          "ptiMetricsScopeStopCollection",
          records_.size() - calculated_count_, static_cast<void*>(device_handle_));
    }
  }

  // Records are calculated in order, so a partial calculation covers the first ones
  void MarkCalculated(size_t records_written) {
    calculated_count_ = std::max(calculated_count_, records_written);
  }
  bool HasUncalculatedRecords() const { return calculated_count_ < records_.size(); }

  const KernelMetricData* GetRecord(size_t index) const {
    if (index >= records_.size()) {
      return nullptr;
    }
    return records_[index].get();
  }

 private:
  // A process-wide counter that never repeats, so a handle from an earlier collection cannot
  // match a later one. Unlike a function in an anonymous namespace, every file shares it.
  static void* NextCollectionBufferHandle() {
    static std::atomic<uintptr_t> next_handle{1};
    return reinterpret_cast<void*>(next_handle.fetch_add(1));
  }

  void EvictOldestUntilFits(size_t required_space) {
    while (!records_.empty() && used_size_ + required_space > capacity_) {
      used_size_ -= RecordCost(*records_.front());
      records_.pop_front();
      lost_count_++;
      if (!warned_overwritten_) {
        warned_overwritten_ = true;
        SPDLOG_WARN(
            "Metrics Scope: collection buffer of {} bytes is full on device {}; the oldest "
            "records are being overwritten",
            capacity_, static_cast<void*>(device_handle_));
      }
    }
  }

  static size_t RecordCost(const KernelMetricData& data) {
    return data.data_size + kRecordBookkeepingSize;
  }

  size_t used_size_ = 0;
  size_t capacity_;
  size_t lost_count_ = 0;
  pti_device_handle_t device_handle_;
  size_t calculated_count_ = 0;
  void* handle_;
  bool warned_overwritten_ = false;
  bool warned_oversized_ = false;

  std::deque<std::unique_ptr<KernelMetricData>> records_;
};

#endif  // SRC_API_PTI_METRICS_SCOPE_BUFFER_H_
