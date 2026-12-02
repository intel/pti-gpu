//==============================================================
// Copyright (C) Intel Corporation
//
// SPDX-License-Identifier: MIT
// =============================================================
#ifndef SRC_API_PTI_METRICS_SCOPE_BUFFER_HANDLER_H_
#define SRC_API_PTI_METRICS_SCOPE_BUFFER_HANDLER_H_

#include <spdlog/spdlog.h>

#include <map>
#include <memory>
#include <mutex>
#include <new>

#include "pti/pti.h"

/**
 * @brief PtiMetricsScopeBufferHandler owns one buffer per device for a scope collection handle.
 * The buffer is shared by every thread that collects data for that device.
 */
template <typename BufferType>
class PtiMetricsScopeBufferHandler {
 public:
  PtiMetricsScopeBufferHandler() = default;

  PtiMetricsScopeBufferHandler(const PtiMetricsScopeBufferHandler&) = delete;
  PtiMetricsScopeBufferHandler& operator=(const PtiMetricsScopeBufferHandler&) = delete;
  PtiMetricsScopeBufferHandler(PtiMetricsScopeBufferHandler&&) = delete;
  PtiMetricsScopeBufferHandler& operator=(PtiMetricsScopeBufferHandler&&) = delete;

  void RegisterDevice(pti_device_handle_t device) {
    std::lock_guard<std::mutex> lock(buffer_mutex_);

    auto [it, inserted] = buffers_.try_emplace(device);
    if (!inserted) {
      SPDLOG_DEBUG("Device {} already registered, skipping", static_cast<void*>(device));
      return;
    }
  }

  // Create the buffer for a registered device; no-op if it already exists.
  pti_result CreateBuffer(size_t buffer_size, pti_device_handle_t device) {
    std::lock_guard<std::mutex> lock(buffer_mutex_);

    auto device_it = buffers_.find(device);
    if (device_it == buffers_.end()) {
      SPDLOG_DEBUG("CreateBuffer: Attempted to create buffer for unregistered device {}",
                   static_cast<void*>(device));
      return PTI_ERROR_BAD_ARGUMENT;
    }

    if (device_it->second) {
      return PTI_SUCCESS;
    }

    try {
      device_it->second = std::make_unique<BufferType>(buffer_size, device);
    } catch (const std::bad_alloc&) {
      return PTI_ERROR_METRICS_SCOPE_OUT_OF_MEMORY;
    }
    SPDLOG_DEBUG("CreateBuffer: Created buffer of {} bytes for device {}", buffer_size,
                 static_cast<void*>(device));
    return PTI_SUCCESS;
  }

  void WarnIfUncalculated() const {
    std::lock_guard<std::mutex> lock(buffer_mutex_);
    for (const auto& [device, buf] : buffers_) {
      if (buf) {
        buf->WarnIfUncalculated();
      }
    }
  }

  // Empty every existing buffer for a new collection and apply the configured size.
  void StartNewCollection(size_t buffer_size) {
    std::lock_guard<std::mutex> lock(buffer_mutex_);
    for (auto& [device, buf] : buffers_) {
      if (buf) {
        buf->Reset(buffer_size);
      }
    }
  }

  // Number of device buffers, including empty ones.
  size_t GetBufferCount() const {
    std::lock_guard<std::mutex> lock(buffer_mutex_);
    size_t total = 0;
    for (const auto& [device, buf] : buffers_) {
      if (buf) {
        total++;
      }
    }
    return total;
  }

  // Index over all device buffers, in device-handle order.
  BufferType* GetBuffer(size_t global_index) const {
    std::lock_guard<std::mutex> lock(buffer_mutex_);
    size_t current_index = 0;

    for (const auto& [device, buf] : buffers_) {
      if (!buf) {
        continue;
      }
      if (current_index == global_index) {
        return buf.get();
      }
      current_index++;
    }
    return nullptr;
  }

  // Returns the device's buffer, or nullptr if none was created.
  BufferType* GetDeviceBuffer(pti_device_handle_t device) const {
    std::lock_guard<std::mutex> lock(buffer_mutex_);
    auto device_it = buffers_.find(device);
    if (device_it == buffers_.end()) {
      return nullptr;
    }
    return device_it->second.get();
  }

  BufferType* FindBufferByHandle(void* handle) const {
    std::lock_guard<std::mutex> lock(buffer_mutex_);
    for (const auto& [device, buf] : buffers_) {
      if (buf && buf->GetHandle() == handle) {
        return buf.get();
      }
    }
    return nullptr;
  }

 private:
  // std::map for deterministic iteration order (sorted by device handle),
  // which GetBuffer() relies on for stable global indexing.
  std::map<pti_device_handle_t, std::unique_ptr<BufferType>> buffers_;

  mutable std::mutex buffer_mutex_;
};

#endif  // SRC_API_PTI_METRICS_SCOPE_BUFFER_HANDLER_H_
