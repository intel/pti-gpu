//==============================================================
// Copyright (C) Intel Corporation
//
// SPDX-License-Identifier: MIT
// =============================================================

#include <pti/pti_metrics_scope.h>
#include <spdlog/spdlog.h>

#include <cstddef>
#include <mutex>
#include <shared_mutex>
#include <unordered_map>
#include <unordered_set>

#include "metrics_handler.h"
#include "pti/pti_callback.h"
#include "pti/pti_metrics.h"
#include "pti_assert.h"
#include "pti_metrics_scope_buffer.h"
#include "pti_metrics_scope_buffer_handler.h"
#include "pti_metrics_scope_helper.h"

namespace {

// Global map to manage scope collection handles
std::unordered_map<pti_scope_collection_handle_t, std::unique_ptr<_pti_scope_collection_handle_t>>
    g_scope_handles;

// Mutex to protect the global map, adding/remoing objects from this
// this map also serves to validate that handle passed by user is valid
std::shared_mutex g_scope_handles_mutex;

// For now - most of scope operations are serialized
// TODO - do it by Scope to allow more parallelism
std::mutex g_scope_ops_mutex;

// TODO: maybe_unused because SPDLOG_ERROR not guaranteed to be there on release builds
void LogException([[maybe_unused]] const std::exception& excep) {
  SPDLOG_ERROR("Caught exception before return: {}", excep.what());
}

bool IsOurHandle(pti_scope_collection_handle_t handle) {
  std::shared_lock<std::shared_mutex> lock(g_scope_handles_mutex);
  return g_scope_handles.find(handle) != g_scope_handles.end();
}

/**
 * @brief Callback function for scope-based metrics collection
 * This function handles GPU operation events and injects metric queries automatically
 *
 * @param[in] domain                    Callback domain (GPU operation events)
 * @param[in] driver_group_id           Driver group identifier
 * @param[in] driver_api_id             Driver API identifier
 * @param[in] backend_context           Backend context handle
 * @param[in] cb_data                   Callback data containing operation details
 * @param[in] user_data                 User data (scope collection handle)
 * @param[in/out] instance_user_data    Instance-specific user data
 */
void MetricsScopeCallback(pti_callback_domain domain,
                          [[maybe_unused]] pti_api_group_id driver_group_id,
                          [[maybe_unused]] uint32_t driver_api_id,
                          pti_backend_ctx_t backend_context, void* cb_data, void* user_data,
                          [[maybe_unused]] void** instance_user_data) {
  SPDLOG_TRACE(
      "========================= MetricsScopeCallback triggered =================================");
  SPDLOG_TRACE("Domain: {}", ptiCallbackDomainTypeToString(domain));
  SPDLOG_TRACE("Driver Group ID: {}", static_cast<uint64_t>(driver_group_id));
  SPDLOG_TRACE("Driver API ID: {}", driver_api_id);
  SPDLOG_TRACE("Instance user data: {}", static_cast<void*>(instance_user_data));

  _pti_scope_collection_handle_t* scope_collection_handle =
      static_cast<_pti_scope_collection_handle_t*>(user_data);

  if (!scope_collection_handle || !scope_collection_handle->is_collection_active_) {
    SPDLOG_TRACE("MetricsScopeCallback: Collection not active, returning");
    return;
  }
  auto* callback_data = static_cast<pti_callback_gpu_op_data*>(cb_data);
  if (callback_data == nullptr) {
    SPDLOG_TRACE("MetricsScopeCallback: Callback data is null. Skipping ",
                 ptiCallbackDomainTypeToString(domain));
    return;
  }

  // Delegate to handle method for cleaner separation
  HandleKernelEvent(scope_collection_handle, callback_data, backend_context, domain);
}

}  // namespace

/**
 * @brief Collect query data for a completed kernel operation
 * This function retrieves raw metric data from the query associated with the kernel
 * and stores it in the collection buffer for later processing
 *
 * @param[in] scope_collection_handle    Scope collection handle
 * @param[in] kernel_id                  Unique identifier for the kernel
 * @param[in] kernel_name                Name of the kernel
 * @param[in] queue                      Level Zero command queue handle
 */
void CollectQueryDataForKernel(pti_scope_collection_handle_t scope_collection_handle,
                               uint64_t kernel_id, const char* kernel_name,
                               ze_command_queue_handle_t queue, pti_device_handle_t device) {
  SPDLOG_TRACE(
      "CollectQueryDataForKernel: Collecting query data for kernel ID: {} "
      "About to acquire data_mutex_",
      kernel_id);
  std::lock_guard<std::mutex> lock(scope_collection_handle->data_mutex_);

  auto profiler_it = scope_collection_handle->query_profilers_.find(device);
  if (profiler_it == scope_collection_handle->query_profilers_.end() || !profiler_it->second) {
    SPDLOG_TRACE("CollectQueryDataForKernel: no profiler for device {}, skipping",
                 static_cast<void*>(device));
    return;
  }

  auto& profiler = profiler_it->second;

  // Get query from profiler (single source of truth)
  auto [query, completion_event] = profiler->GetSlotForKernel(kernel_id);

  if (!ValidateQueryAndEvent(query, completion_event, kernel_id)) {
    // Keep the slot: its data has not been read, so it must not be reused.
    return;
  }

  // Get raw metric data
  std::vector<uint8_t> raw_data;
  if (!GetRawMetricData(query, raw_data, kernel_name, profiler->MutableCachedRawDataSize())) {
    SPDLOG_DEBUG(
        "CollectQueryDataForKernel: INTERNAL ERROR:"
        " Failed to get raw metric data for kernel ID: {}",
        kernel_id);
    return;
  }

  // Create kernel data record
  auto kernel_data = CreateKernelMetricData(scope_collection_handle->kernel_names_, kernel_id,
                                            kernel_name, raw_data.data(), raw_data.size(), queue);

  if (!kernel_data) {
    SPDLOG_DEBUG(
        "CollectQueryDataForKernel: INTERNAL ERROR:"
        " Failed to create kernel metric data for kernel ID: {}",
        kernel_id);
    return;
  }

  // Store the data in buffer
  bool success = StoreKernelData(scope_collection_handle, device, std::move(kernel_data));
  if (success) {
    SPDLOG_TRACE(
        "CollectQueryDataForKernel: Successfully collected {} bytes of metric data for kernel: {}",
        raw_data.size(), kernel_name);
  } else {
    // The buffer already warned once if the record is larger than the whole budget
    SPDLOG_DEBUG(
        "CollectQueryDataForKernel: Failed to store metric data for kernel ID {} on device {}; "
        "record dropped",
        kernel_id, static_cast<void*>(device));
  }

  // The data has been read, so the slot can serve another kernel.
  profiler->RecycleKernelSlot(kernel_id, static_cast<ze_device_handle_t>(device));
}

/**
 * @brief Allocate and initialize the scope collection handle
 * Usage: Call this function first to create a scope collection handle before configuring metrics
 * collection
 *
 * @param[out] scope_collection_handle       Pointer to store the scope collection handle
 *
 * @return pti_result
 */
pti_result ptiMetricsScopeEnable(pti_scope_collection_handle_t* scope_collection_handle) {
  try {
    if (scope_collection_handle == nullptr) {
      return PTI_ERROR_BAD_ARGUMENT;
    }

    pti_result status = ptiMetricsEnable(nullptr);
    if (status != PTI_SUCCESS) {
      SPDLOG_ERROR("{}: Failed to enable metrics: {}", __FUNCTION__, ptiResultTypeToString(status));
      return status;
    }
    SPDLOG_INFO("ptiMetricsScopeEnable: Successfully enabled metrics for all devices");

    auto handle = std::make_unique<_pti_scope_collection_handle_t>();

    // Create the handle
    pti_scope_collection_handle_t new_handle = handle.get();

    // Protect global map access with mutex
    {
      std::lock_guard<std::shared_mutex> lock(g_scope_handles_mutex);
      g_scope_handles[new_handle] = std::move(handle);
    }

    *scope_collection_handle = new_handle;

    SPDLOG_TRACE("ptiMetricsScopeEnable: Scope metrics collection handle enabled");
    return PTI_SUCCESS;
  } catch (const std::exception& e) {
    LogException(e);
    return PTI_ERROR_INTERNAL;
  } catch (...) {
    return PTI_ERROR_INTERNAL;
  }
}

/**
 * @brief Configure MetricsScope collection
 *
 * @param[in] scope_collection_handle        Scope collection handle obtained from
 * ptiMetricsScopeEnable
 * @param[in] collection_mode                Collection mode;
 *                                           currently only PTI_METRICS_SCOPE_AUTO_KERNEL is
 * supported
 * @param[in] devices_to_profile             Array of device handles for target devices;
 *                                           currently only one device per MetricsScope is supported
 * @param[in] device_count                   Number of devices in the devices_to_profile array
 * @param[in] metric_names                   Array of metric names to collect
 * @param[in] metric_count                   Number of metric names in the metric_names array
 *
 * @return pti_result
 *
 */
pti_result ptiMetricsScopeConfigure(pti_scope_collection_handle_t scope_collection_handle,
                                    pti_metrics_scope_mode_t collection_mode,
                                    pti_device_handle_t* devices_to_profile, uint32_t device_count,
                                    const char** metric_names, size_t metric_count) {
  try {
    std::lock_guard<std::mutex> lock(g_scope_ops_mutex);

    if (!IsOurHandle(scope_collection_handle)) {
      SPDLOG_DEBUG("{}: could not find a scope_collection_handle", __func__);
      return PTI_ERROR_BAD_ARGUMENT;
    }

    // Validate all input arguments
    auto result = ValidateConfigurationArguments(devices_to_profile, device_count, metric_names,
                                                 metric_count);
    if (result != PTI_SUCCESS) {
      return result;
    }

    if (scope_collection_handle->is_collection_active_) {
      SPDLOG_DEBUG("ptiMetricsScopeConfigure: Cannot reconfigure while collection is active");
      return PTI_ERROR_METRICS_COLLECTION_ALREADY_ENABLED;
    }

    std::lock_guard<std::mutex> data_lock(scope_collection_handle->data_mutex_);

    std::vector<pti_device_properties_t> all_devices;
    result = GetAllAvailableDevices(all_devices);
    if (result != PTI_SUCCESS) {
      SPDLOG_DEBUG("ptiMetricsScopeConfigure: Failed to enumerate available devices");
      return result;
    }
    std::unordered_set<pti_device_handle_t> available_device_handles;
    available_device_handles.reserve(all_devices.size());
    for (const auto& device : all_devices) {
      available_device_handles.insert(device._handle);
    }

    // Set up the scope collection handle with all requested devices
    scope_collection_handle->requested_devices_.clear();
    scope_collection_handle->failed_devices_.clear();
    scope_collection_handle->available_devices_ = available_device_handles;
    scope_collection_handle->metrics_group_handles_.clear();

    // Stop any profilers from a previous Configure before clearing them.
    // The destructor would otherwise destroy L0 resources while the profiler
    // is still in PROFILER_ENABLED state, causing a segfault.
    if (scope_collection_handle->is_configured_) {
      for (auto& [device, profiler] : scope_collection_handle->query_profilers_) {
        if (profiler) {
          profiler->StopProfiling();
        }
      }
    }
    scope_collection_handle->query_profilers_.clear();

    scope_collection_handle->collected_metrics_group_name_ = nullptr;
    scope_collection_handle->requested_metric_indices_.clear();
    scope_collection_handle->requested_metric_names_.clear();
    scope_collection_handle->requested_metric_units_.clear();
    scope_collection_handle->requested_value_types_.clear();
    scope_collection_handle->is_configured_ = false;

    if (scope_collection_handle->buffer_manager_) {
      scope_collection_handle->buffer_manager_->WarnIfUncalculated();
    }
    scope_collection_handle->buffer_manager_ =
        std::make_unique<PtiMetricsScopeBufferHandler<PtiMetricsScopeBuffer>>();

    // Auto mode: lazy-create profilers on whichever devices the workload
    // actually touches. requested_devices_ stays empty.
    if (device_count == 0) {
      scope_collection_handle->auto_detect_mode_ = true;
    } else {  // Explicit mode: profile only on specified devices
      scope_collection_handle->auto_detect_mode_ = false;
      for (uint32_t i = 0; i < device_count; ++i) {
        result = ValidateTargetDevice(devices_to_profile[i], available_device_handles);
        if (result != PTI_SUCCESS) {
          SPDLOG_DEBUG("ptiMetricsScopeConfigure: Device validation failed for device {}: {}",
                       static_cast<void*>(devices_to_profile[i]), static_cast<int>(result));
          return result;
        }
        scope_collection_handle->requested_devices_.insert(devices_to_profile[i]);
      }
    }

    // Pick the device set for uniformity check + representative metadata
    // resolution: explicit list in explicit mode, all enumerated devices in
    // auto mode.
    const std::unordered_set<pti_device_handle_t>& candidate_devices =
        scope_collection_handle->auto_detect_mode_ ? available_device_handles
                                                   : scope_collection_handle->requested_devices_;

    if (candidate_devices.size() > 1) {
      result = ValidateDevicesUniform(candidate_devices, all_devices);
      if (result != PTI_SUCCESS) {
        SPDLOG_DEBUG("Device uniformity validation failed: {}", static_cast<int>(result));
        return result;
      }
    }

    // Set up requested metric properties (once for all devices)
    result = SetupMetricProperties(scope_collection_handle, metric_names, metric_count);
    if (result != PTI_SUCCESS) {
      return result;
    }

    // Only support AUTO_KERNEL mode for now
    if (collection_mode != PTI_METRICS_SCOPE_AUTO_KERNEL) {
      SPDLOG_DEBUG("ptiMetricsScopeConfigure: Only AUTO_KERNEL mode supported");
      return PTI_ERROR_NOT_IMPLEMENTED;
    }

    // Resolve metric group on a representative device so metadata is
    // queryable before the first kernel append. Pure enumeration, no L0
    // claim; uniformity guarantees the resolution applies to all devices.
    if (!candidate_devices.empty()) {
      pti_device_handle_t representative = *candidate_devices.begin();
      result = ResolveGroupFromMetricNames(scope_collection_handle, representative);
      if (result != PTI_SUCCESS) {
        SPDLOG_DEBUG("ptiMetricsScopeConfigure: failed to resolve metric group for metadata: {}",
                     static_cast<int>(result));
        return result;
      }
    }

    // Default buffer size when caller doesn't set one explicitly.
    // ptiMetricsScopeSetCollectionBufferSize can override; calling it is optional.
    if (scope_collection_handle->configured_buffer_size_ == 0) {
      scope_collection_handle->configured_buffer_size_ = kDefaultCollectionBufferSize;
    }

    // Profilers/buffers are built lazily on first kernel append per device.
    scope_collection_handle->is_configured_ = true;
    return PTI_SUCCESS;

  } catch (const std::exception& e) {
    LogException(e);
    return PTI_ERROR_INTERNAL;
  } catch (...) {
    return PTI_ERROR_INTERNAL;
  }
}

/**
 * @brief Query the estimated collection buffer size required for collecting metrics for the
 * specified scope count
 *
 * @param[in] scope_collection_handle        Scope collection handle
 * @param[in] scopes_number                  Number of scopes to estimate collection buffer size
 * @param[out] estimated_buffer_size         Pointer to store the estimated collection buffer size
 * in bytes
 *
 * @return pti_result
 */
pti_result ptiMetricsScopeQueryCollectionBufferSize(
    pti_scope_collection_handle_t scope_collection_handle, size_t scopes_number,
    size_t* estimated_buffer_size) {
  try {
    if (!IsOurHandle(scope_collection_handle)) {
      SPDLOG_DEBUG("{}: could not find a scope_collection_handle", __func__);
      return PTI_ERROR_BAD_ARGUMENT;
    }

    if (!estimated_buffer_size) {
      return PTI_ERROR_BAD_ARGUMENT;
    }

    if (!scope_collection_handle->is_configured_) {
      return PTI_ERROR_METRICS_BAD_COLLECTION_CONFIGURATION;
    }

    // TODO: as soon as there is Level-Zero API that allows to Query metrcis recornd size
    // - we should use it here
    // Matches the per-record cost charged by PtiMetricsScopeBuffer
    size_t estimated_per_scope = kEstimatedSizeOfRawRecord + kRecordBookkeepingSize;

    // Compared by division so a huge scopes_number cannot overflow
    size_t buffer_size = (scopes_number > kMaxCollectionBufferSize / estimated_per_scope)
                             ? kMaxCollectionBufferSize
                             : scopes_number * estimated_per_scope;

    *estimated_buffer_size =
        (buffer_size > kMinCollectionBufferSize) ? buffer_size : kMinCollectionBufferSize;

    return PTI_SUCCESS;
  } catch (const std::exception& e) {
    LogException(e);
    return PTI_ERROR_INTERNAL;
  } catch (...) {
    return PTI_ERROR_INTERNAL;
  }
}

/**
 * @brief Set the collection buffer size to be used during collection
 * Note: The size limits the memory used per device; when a device's buffer is full, its oldest
 * records are overwritten.
 *
 * @param[in] scope_collection_handle        Scope collection handle
 * @param[in] buffer_size                    Size of each device's collection buffer in bytes
 *
 * @return pti_result
 */
pti_result ptiMetricsScopeSetCollectionBufferSize(
    pti_scope_collection_handle_t scope_collection_handle, size_t buffer_size) {
  try {
    std::lock_guard<std::mutex> lock(g_scope_ops_mutex);

    if (!IsOurHandle(scope_collection_handle)) {
      SPDLOG_DEBUG("{} could not find a scope_collection_handle", __func__);
      return PTI_ERROR_BAD_ARGUMENT;
    }

    if (!scope_collection_handle->is_configured_) {
      SPDLOG_DEBUG("{}: Scope collection handle not configured", __func__);
      return PTI_ERROR_METRICS_BAD_COLLECTION_CONFIGURATION;
    }

    if (scope_collection_handle->is_collection_active_) {
      return PTI_ERROR_METRICS_COLLECTION_ALREADY_ENABLED;
    }

    if (!scope_collection_handle->buffer_manager_) {
      return PTI_ERROR_METRICS_BAD_COLLECTION_CONFIGURATION;
    }

    if (buffer_size < kMinCollectionBufferSize) {
      SPDLOG_WARN(
          "ptiMetricsScopeSetCollectionBufferSize: requested size {} below minimum {}, "
          "clamping",
          buffer_size, kMinCollectionBufferSize);
      buffer_size = kMinCollectionBufferSize;
    }
    if (buffer_size > kMaxCollectionBufferSize) {
      SPDLOG_WARN(
          "ptiMetricsScopeSetCollectionBufferSize: requested size {} above maximum {}, "
          "clamping",
          buffer_size, kMaxCollectionBufferSize);
      buffer_size = kMaxCollectionBufferSize;
    }

    // Profilers and per-device buffers are created lazily on first kernel
    // append; existing buffers take the new size at the next StartCollection.
    std::lock_guard<std::mutex> data_lock(scope_collection_handle->data_mutex_);
    scope_collection_handle->configured_buffer_size_ = buffer_size;
    return PTI_SUCCESS;
  } catch (const std::exception& e) {
    LogException(e);
    return PTI_ERROR_INTERNAL;
  } catch (...) {
    return PTI_ERROR_INTERNAL;
  }
}

/**
 * @brief Begin the metrics collection
 *
 * @param[in] scope_collection_handle    Scope collection handle
 *
 * @return pti_result
 */
pti_result ptiMetricsScopeStartCollection(pti_scope_collection_handle_t scope_collection_handle) {
  try {
    std::lock_guard<std::mutex> lock(g_scope_ops_mutex);

    if (!IsOurHandle(scope_collection_handle)) {
      SPDLOG_DEBUG("{}: could not find a scope_collection_handle", __func__);
      return PTI_ERROR_BAD_ARGUMENT;
    }

    if (!scope_collection_handle->is_configured_) {
      SPDLOG_DEBUG("{}: Scope collection handle not configured", __func__);
      return PTI_ERROR_METRICS_BAD_COLLECTION_CONFIGURATION;
    }

    PTI_ASSERT(scope_collection_handle->configured_buffer_size_ >= kMinCollectionBufferSize);

    if (scope_collection_handle->is_collection_active_) {
      SPDLOG_DEBUG("ptiMetricsScopeStartCollection: Collection already active");
      return PTI_ERROR_METRICS_COLLECTION_ALREADY_ENABLED;
    }

    // Register the callback for automatic query injection with the handle as user_data
    pti_result result = ptiCallbackSubscribe(&scope_collection_handle->callback_subscriber_,
                                             MetricsScopeCallback, scope_collection_handle);
    if (result != PTI_SUCCESS) {
      SPDLOG_DEBUG("ptiMetricsScopeStartCollection: Failed to subscribe to callback: {}",
                   static_cast<int>(result));
      return result;
    }

    // Enable GPU operation completion domain
    result = ptiCallbackEnableDomain(scope_collection_handle->callback_subscriber_,
                                     PTI_CB_DOMAIN_DRIVER_GPU_OPERATION_COMPLETED, 1, 1);
    if (result != PTI_SUCCESS) {
      SPDLOG_DEBUG(
          "ptiMetricsScopeStartCollection: Failed to enable GPU_OPERATION_COMPLETED domain: {}",
          static_cast<int>(result));
      ptiCallbackUnsubscribe(scope_collection_handle->callback_subscriber_);
      scope_collection_handle->callback_subscriber_ = 0;
      return result;
    }

    // Enable driver GPU operation append for query injection
    result = ptiCallbackEnableDomain(scope_collection_handle->callback_subscriber_,
                                     PTI_CB_DOMAIN_DRIVER_GPU_OPERATION_APPENDED, 1, 1);
    if (result != PTI_SUCCESS) {
      SPDLOG_DEBUG(
          "ptiMetricsScopeStartCollection: Failed to enable DRIVER_GPU_OPERATION_APPEND domain: {}",
          static_cast<int>(result));
      ptiCallbackUnsubscribe(scope_collection_handle->callback_subscriber_);
      scope_collection_handle->callback_subscriber_ = 0;
      return result;
    }

    // Callbacks store nothing until is_collection_active_ is set, so the previous
    // collection is only discarded once this Start can no longer fail. Both happen under
    // data_mutex_ so a concurrent loss-count query never sees the reset counts as final.
    pti_result buffer_result = PTI_SUCCESS;
    {
      std::lock_guard<std::mutex> data_lock(scope_collection_handle->data_mutex_);
      if (scope_collection_handle->buffer_manager_) {
        // Every profiled device gets a buffer, so a device that collects nothing still shows up
        const auto& profiled_devices = scope_collection_handle->auto_detect_mode_
                                           ? scope_collection_handle->available_devices_
                                           : scope_collection_handle->requested_devices_;
        for (pti_device_handle_t device : profiled_devices) {
          scope_collection_handle->buffer_manager_->RegisterDevice(device);
          buffer_result = scope_collection_handle->buffer_manager_->CreateBuffer(
              scope_collection_handle->configured_buffer_size_, device);
          if (buffer_result != PTI_SUCCESS) {
            SPDLOG_WARN("ptiMetricsScopeStartCollection: no buffer for device {}: {}",
                        static_cast<void*>(device), static_cast<int>(buffer_result));
            break;
          }
        }
        // A failed Start keeps the previous collection, so it is reset only on success
        if (buffer_result == PTI_SUCCESS) {
          scope_collection_handle->buffer_manager_->StartNewCollection(
              scope_collection_handle->configured_buffer_size_);
        }
      }
      if (buffer_result == PTI_SUCCESS) {
        scope_collection_handle->is_collection_active_ = true;
      }
    }
    if (buffer_result != PTI_SUCCESS) {
      ptiCallbackUnsubscribe(scope_collection_handle->callback_subscriber_);
      scope_collection_handle->callback_subscriber_ = 0;
      return buffer_result;
    }

    SPDLOG_TRACE(
        "ptiMetricsScopeStartCollection: Scope metrics collection started with callback "
        "registration");
    return PTI_SUCCESS;
  } catch (const std::exception& e) {
    LogException(e);
    return PTI_ERROR_INTERNAL;
  } catch (...) {
    return PTI_ERROR_INTERNAL;
  }
}

static pti_result InternalMetricsScopeStopCollectionNoHandleCheck(
    pti_scope_collection_handle_t scope_collection_handle) {
  if (!scope_collection_handle->is_collection_active_) {
    SPDLOG_DEBUG("{}: Collection not active", __func__);
    return PTI_ERROR_METRICS_COLLECTION_NOT_ENABLED;
  }
  // Disable callback domains first
  if (scope_collection_handle->callback_subscriber_ != 0) {
    pti_result result = ptiCallbackDisableDomain(scope_collection_handle->callback_subscriber_,
                                                 PTI_CB_DOMAIN_DRIVER_GPU_OPERATION_COMPLETED);
    if (result != PTI_SUCCESS) {
      SPDLOG_WARN("{}: Failed to disable GPU_OPERATION_COMPLETED domain: {}", __func__,
                  static_cast<int>(result));
    }
    result = ptiCallbackDisableDomain(scope_collection_handle->callback_subscriber_,
                                      PTI_CB_DOMAIN_DRIVER_GPU_OPERATION_APPENDED);
    if (result != PTI_SUCCESS) {
      SPDLOG_WARN("{}: Failed to disable DRIVER_GPU_OPERATION_APPEND domain: {}", __func__,
                  static_cast<int>(result));
    }

    // Unregister the callback
    result = ptiCallbackUnsubscribe(scope_collection_handle->callback_subscriber_);
    if (result != PTI_SUCCESS) {
      SPDLOG_WARN("ptiMetricsScopeStopCollection: Failed to unsubscribe callback: {}",
                  static_cast<int>(result));
    }
    scope_collection_handle->callback_subscriber_ = 0;

    scope_collection_handle->is_collection_active_ = false;
    SPDLOG_TRACE("{}: Scope metrics collection stopped and callback unregistered", __func__);

    return PTI_SUCCESS;
  }
  return PTI_ERROR_INTERNAL;
}

/**
 * @brief Stop metrics scope collection
 *
 * @param[in] scope_collection_handle        Scope collection handle
 *
 * @return pti_result
 */
pti_result ptiMetricsScopeStopCollection(pti_scope_collection_handle_t scope_collection_handle) {
  try {
    std::lock_guard<std::mutex> lock(g_scope_ops_mutex);

    if (!IsOurHandle(scope_collection_handle)) {
      SPDLOG_DEBUG("{}: could not find a scope_collection_handle", __func__);
      return PTI_ERROR_BAD_ARGUMENT;
    }
    return InternalMetricsScopeStopCollectionNoHandleCheck(scope_collection_handle);
  } catch (const std::exception& e) {
    LogException(e);
    return PTI_ERROR_INTERNAL;
  } catch (...) {
    return PTI_ERROR_INTERNAL;
  }
}

/**
 * @brief Get metadata for user's metrics buffer in a scope collection
 * This function provides type and unit information for all requested metrics.
 * Call this function to get metadata per scope that applies to all records in all buffers.
 *
 * The metadata structure contains direct pointers to metric information stored within the
 * scope collection handle. These pointers remain valid until ptiMetricsScopeDisable is called.
 *
 * Usage:
 *  - User must set metadata->_struct_size = sizeof(pti_metrics_scope_record_metadata_t) before
 * calling
 *  - Function populates metadata->_metrics_count and the three array pointers
 *  - No memory allocation is performed by this function
 *  - Returned pointers reference internal scope collection data (no copying)
 *
 * @param[in] scope_collection_handle    Scope collection handle
 * @param[out] metadata                  Metadata structure to populate
 *
 * @return pti_result
 */
pti_result ptiMetricsScopeGetMetricsMetadata(pti_scope_collection_handle_t scope_collection_handle,
                                             pti_metrics_scope_record_metadata_t* metadata) {
  try {
    if (!IsOurHandle(scope_collection_handle)) {
      SPDLOG_DEBUG("{}: could not find a scope_collection_handle", __func__);
      return PTI_ERROR_BAD_ARGUMENT;
    }

    if (!metadata) {
      return PTI_ERROR_BAD_ARGUMENT;
    }

    // Validate that user set _struct_size
    if (metadata->_struct_size == 0) {
      SPDLOG_TRACE("{}: Metadata struct size is 0/not set", __func__);
      return PTI_ERROR_BAD_ARGUMENT;
    }

    if (!scope_collection_handle->is_configured_) {
      return PTI_ERROR_METRICS_BAD_COLLECTION_CONFIGURATION;
    }

    std::lock_guard<std::mutex> lock(scope_collection_handle->data_mutex_);

    size_t metrics_count =
        static_cast<size_t>(scope_collection_handle->requested_metric_properties_.size());

    // Populate metadata struct fields with direct pointers
    metadata->_metrics_count = metrics_count;

    if (metrics_count > 0) {
      metadata->_value_types = scope_collection_handle->requested_value_types_.data();
      metadata->_metric_names = scope_collection_handle->requested_metric_names_.data();
      metadata->_metric_units = scope_collection_handle->requested_metric_units_.data();
    } else {
      // No metrics case
      metadata->_value_types = nullptr;
      metadata->_metric_names = nullptr;
      metadata->_metric_units = nullptr;
    }

    return PTI_SUCCESS;

  } catch (const std::exception& e) {
    LogException(e);
    return PTI_ERROR_INTERNAL;
  } catch (...) {
    return PTI_ERROR_INTERNAL;
  }
}

/**
 * @brief Get the number of collection buffers available
 *
 * @param[in] scope_collection_handle        Scope collection handle
 * @param[out] buffer_count                  Pointer to store the number of available collection
 * buffers
 *
 * @return pti_result
 */
pti_result ptiMetricsScopeGetCollectionBuffersCount(
    pti_scope_collection_handle_t scope_collection_handle, size_t* buffer_count) {
  try {
    if (!IsOurHandle(scope_collection_handle)) {
      SPDLOG_DEBUG("{}: could not find a scope_collection_handle", __func__);
      return PTI_ERROR_BAD_ARGUMENT;
    }
    if (!buffer_count) {
      return PTI_ERROR_BAD_ARGUMENT;
    }

    if (scope_collection_handle->is_collection_active_) {
      return PTI_ERROR_METRICS_SCOPE_COLLECTION_NOT_STOPPED;
    }

    if (!scope_collection_handle->buffer_manager_) {
      *buffer_count = 0;
      return PTI_SUCCESS;
    }

    std::lock_guard<std::mutex> lock(scope_collection_handle->data_mutex_);

    *buffer_count = scope_collection_handle->buffer_manager_->GetBufferCount();

    return PTI_SUCCESS;
  } catch (const std::exception& e) {
    LogException(e);
    return PTI_ERROR_INTERNAL;
  } catch (...) {
    return PTI_ERROR_INTERNAL;
  }
}

/**
 * @brief Get the collection buffer of the specified index and its size
 * Note: The returned buffer is an opaque handle to be passed to other MetricsScope functions;
 * it must not be dereferenced.
 *
 * @param[in] scope_collection_handle        Scope collection handle
 * @param[in] buffer_index                   Index of the collection buffer to retrieve
 * @param[out] buffer                        Pointer to store the collection buffer handle
 * @param[out] buffer_size                   Pointer to store the used size of the collection
 * buffer in bytes
 *
 * @return pti_result
 */
pti_result ptiMetricsScopeGetCollectionBuffer(pti_scope_collection_handle_t scope_collection_handle,
                                              size_t buffer_index, void** buffer,
                                              size_t* buffer_size) {
  try {
    if (!IsOurHandle(scope_collection_handle)) {
      SPDLOG_DEBUG("{}: could not find a scope_collection_handle", __func__);
      return PTI_ERROR_BAD_ARGUMENT;
    }

    if (!buffer || !buffer_size) {
      return PTI_ERROR_BAD_ARGUMENT;
    }

    if (!scope_collection_handle->buffer_manager_) {
      return PTI_ERROR_BAD_ARGUMENT;
    }

    std::lock_guard<std::mutex> lock(scope_collection_handle->data_mutex_);

    if (scope_collection_handle->is_collection_active_) {
      return PTI_ERROR_METRICS_SCOPE_COLLECTION_NOT_STOPPED;
    }

    PtiMetricsScopeBuffer* target_buffer =
        scope_collection_handle->buffer_manager_->GetBuffer(buffer_index);
    if (!target_buffer) {
      return PTI_ERROR_BAD_ARGUMENT;
    }

    *buffer = target_buffer->GetHandle();
    *buffer_size = target_buffer->GetUsedSize();

    return PTI_SUCCESS;

  } catch (const std::exception& e) {
    LogException(e);
    return PTI_ERROR_INTERNAL;
  } catch (...) {
    return PTI_ERROR_INTERNAL;
  }
}

/**
 * @brief Get information about the collection buffer
 *
 * @param[in] scope_collection_handle        Scope collection handle
 * @param[in] collection_buffer              Collection buffer to query properties for
 * @param[in/out] props                      Pointer to store the collection buffer properties;
 *                                           user must not forget to initialize props->_struct_size
 * prior to the call
 *
 * @return pti_result
 */
pti_result ptiMetricsScopeGetCollectionBufferProperties(
    pti_scope_collection_handle_t scope_collection_handle, void* collection_buffer,
    pti_metrics_scope_collection_buffer_properties_t* props) {
  try {
    if (!IsOurHandle(scope_collection_handle)) {
      SPDLOG_DEBUG("{}: could not find a scope_collection_handle", __func__);
      return PTI_ERROR_BAD_ARGUMENT;
    }

    if (!collection_buffer || !props) {
      return PTI_ERROR_BAD_ARGUMENT;
    }

    // Validate structure size.
    // To be used in further version to distinguish between versions of this structure
    if (props->_struct_size < sizeof(pti_metrics_scope_collection_buffer_properties_t)) {
      return PTI_ERROR_BAD_ARGUMENT;
    }

    if (!scope_collection_handle->buffer_manager_) {
      return PTI_ERROR_BAD_ARGUMENT;
    }

    std::lock_guard<std::mutex> lock(scope_collection_handle->data_mutex_);

    if (scope_collection_handle->is_collection_active_) {
      return PTI_ERROR_METRICS_SCOPE_COLLECTION_NOT_STOPPED;
    }

    PtiMetricsScopeBuffer* found_buffer =
        scope_collection_handle->buffer_manager_->FindBufferByHandle(collection_buffer);
    if (!found_buffer) {
      return PTI_ERROR_BAD_ARGUMENT;
    }

    // Fill properties using Buffer methods
    props->_device_handle = found_buffer->GetDeviceHandle();
    props->_num_scopes = found_buffer->GetRecordCount();
    props->_buffer_size = found_buffer->GetUsedSize();

    // TODO: Add timing information if needed
    props->_host_time_first_scope_append = 0;
    props->_host_time_last_scope_append = 0;
    props->_metric_group_name = scope_collection_handle->collected_metrics_group_name_;

    return PTI_SUCCESS;
  } catch (const std::exception& e) {
    LogException(e);
    return PTI_ERROR_INTERNAL;
  } catch (...) {
    return PTI_ERROR_INTERNAL;
  }
}

/**
 * @brief Query for the required metrics buffer size for storing calculated metrics records
 *
 * This function calculates the exact metrics buffer size needed to store all records
 * from a collection buffer, including space for strings and metric values.
 *
 * @param[in] scope_collection_handle           Scope collection handle
 * @param[in] collection_buffer                 Collection buffer to query
 * @param[out] required_metrics_buffer_size     Required metrics buffer size in bytes
 * @param[out] records_count                    Number of records that will be stored
 *
 * @return pti_result
 */
pti_result ptiMetricsScopeQueryMetricsBufferSize(
    pti_scope_collection_handle_t scope_collection_handle, void* collection_buffer,
    size_t* required_metrics_buffer_size, size_t* records_count) {
  try {
    if (!IsOurHandle(scope_collection_handle)) {
      SPDLOG_DEBUG("{}: could not find a scope_collection_handle", __func__);
      return PTI_ERROR_BAD_ARGUMENT;
    }

    if (!collection_buffer || !required_metrics_buffer_size || !records_count) {
      return PTI_ERROR_BAD_ARGUMENT;
    }

    if (!scope_collection_handle->buffer_manager_) {
      return PTI_ERROR_BAD_ARGUMENT;
    }

    std::lock_guard<std::mutex> lock(scope_collection_handle->data_mutex_);

    if (scope_collection_handle->is_collection_active_) {
      return PTI_ERROR_METRICS_SCOPE_COLLECTION_NOT_STOPPED;
    }

    PtiMetricsScopeBuffer* found_buffer =
        scope_collection_handle->buffer_manager_->FindBufferByHandle(collection_buffer);
    if (!found_buffer) {
      return PTI_ERROR_BAD_ARGUMENT;
    }

    *records_count = found_buffer->GetRecordCount();
    if (*records_count == 0) {
      *required_metrics_buffer_size = 0;
      return PTI_SUCCESS;
    }

    size_t total_size = 0;

    // Space for record structs (aligned)
    size_t records_array_size = *records_count * sizeof(pti_metrics_scope_record_t);
    records_array_size = AlignUp(records_array_size, 8);
    total_size += records_array_size;

    // Calculate space needed for each record's data
    // TODO: maybe can be optimized if the size of each record is the same
    for (size_t i = 0; i < *records_count; ++i) {
      const KernelMetricData* kernel_data = found_buffer->GetRecord(i);
      if (!kernel_data) continue;

      // Space for metric values array
      auto num_metrics = scope_collection_handle->requested_metric_properties_.size();
      if (num_metrics > 0) {
        size_t values_size = num_metrics * sizeof(pti_value_t);
        total_size += AlignUp(values_size, 8);
      }
    }

    *required_metrics_buffer_size = total_size;
    return PTI_SUCCESS;

  } catch (const std::exception& e) {
    LogException(e);
    return PTI_ERROR_INTERNAL;
  }
}

// Shared by both Calculate functions. lost_records is optional: ptiMetricsScopeCalculateMetrics
// passes nullptr
static pti_result CalculateMetricsImpl(pti_scope_collection_handle_t scope_collection_handle,
                                       void* collection_buffer, void* metrics_buffer,
                                       size_t metrics_buffer_size, size_t* records_count,
                                       size_t* lost_records) {
  try {
    if (!IsOurHandle(scope_collection_handle)) {
      SPDLOG_DEBUG("{}: could not find a scope_collection_handle", __func__);
      return PTI_ERROR_BAD_ARGUMENT;
    }

    // TODO: Validate collection_buffer - that it is indeed our buffer
    // metrics_buffer is checked once the buffer is known to hold records: for an empty buffer
    // Query reports 0 bytes, so a client following it passes no metrics buffer
    if (!collection_buffer || !records_count) {
      return PTI_ERROR_BAD_ARGUMENT;
    }

    if (!scope_collection_handle->buffer_manager_) {
      return PTI_ERROR_BAD_ARGUMENT;
    }

    // Get the total size needed for all records
    size_t total_size_needed = 0;
    size_t total_records = 0;
    pti_result size_result = ptiMetricsScopeQueryMetricsBufferSize(
        scope_collection_handle, collection_buffer, &total_size_needed, &total_records);
    if (size_result != PTI_SUCCESS) {
      return size_result;
    }

    if (total_records == 0) {
      *records_count = 0;
      if (lost_records) {
        *lost_records = 0;
      }
      std::lock_guard<std::mutex> lock(scope_collection_handle->data_mutex_);
      PtiMetricsScopeBuffer* empty_buffer =
          scope_collection_handle->buffer_manager_->FindBufferByHandle(collection_buffer);
      if (!empty_buffer) {
        return PTI_ERROR_BAD_ARGUMENT;
      }
      // Tells "PTI could not collect on this device" apart from "no kernels ran"
      if (scope_collection_handle->failed_devices_.count(empty_buffer->GetDeviceHandle()) != 0) {
        return PTI_ERROR_METRICS_ENABLE_FAILED;
      }
      if (lost_records) {
        *lost_records = empty_buffer->GetLostCount();
      }
      return PTI_WARN_METRICS_SCOPE_EMPTY_BUFFER;
    }

    if (!metrics_buffer) {
      return PTI_ERROR_BAD_ARGUMENT;
    }

    // Calculate size per record
    size_t size_per_record = total_size_needed / total_records;

    // Calculate how many records can fit
    size_t records_that_fit = metrics_buffer_size / size_per_record;

    // Make sure we don't exceed the available records
    if (records_that_fit > total_records) {
      records_that_fit = total_records;
    }

    if (records_that_fit == 0) {
      *records_count = 0;
      SPDLOG_DEBUG(
          "ptiMetricsScopeCalculateMetrics: Buffer too small ({} bytes) for even one record "
          "(need {} bytes). Minimum buffer size required: {} bytes",
          metrics_buffer_size, size_per_record, size_per_record);
      return PTI_ERROR_METRICS_SCOPE_COLLECTION_BUFFER_TOO_SMALL;
    }

    if (records_that_fit < total_records) {
      SPDLOG_WARN(
          "ptiMetricsScopeCalculateMetrics: Buffer can fit {} of {} records. "
          "For complete data, allocate {} bytes (current: {} bytes)",
          records_that_fit, total_records, total_size_needed, metrics_buffer_size);
      // Continue processing what fits
    }

    std::lock_guard<std::mutex> lock(scope_collection_handle->data_mutex_);

    // Find the buffer
    PtiMetricsScopeBuffer* found_buffer =
        scope_collection_handle->buffer_manager_->FindBufferByHandle(collection_buffer);
    if (!found_buffer) {
      return PTI_ERROR_BAD_ARGUMENT;
    }

    // Layout the buffer
    uint8_t* buffer_ptr = static_cast<uint8_t*>(metrics_buffer);
    uint8_t* current_pos = buffer_ptr;

    // Records array at the beginning (sized for records_that_fit)
    size_t final_records_array_size =
        AlignUp(records_that_fit * sizeof(pti_metrics_scope_record_t), 8);
    pti_metrics_scope_record_t* records =
        reinterpret_cast<pti_metrics_scope_record_t*>(current_pos);
    current_pos += final_records_array_size;

    pti_device_handle_t device = found_buffer->GetDeviceHandle();
    auto it = scope_collection_handle->metrics_group_handles_.find(device);
    if (it == scope_collection_handle->metrics_group_handles_.end()) {
      SPDLOG_DEBUG("No metrics group handle found for device {}", static_cast<void*>(device));
      return PTI_ERROR_INTERNAL;
    }
    zet_metric_group_handle_t metric_group = static_cast<zet_metric_group_handle_t>(it->second);

    // Process each kernel record, ensuring we do not overflow the buffer
    size_t records_written = 0;
    // The records array is sized for records_that_fit; going further overwrites metric values
    for (size_t i = 0; i < records_that_fit; ++i) {
      uint8_t* next_pos = ProcessSingleRecord(scope_collection_handle, found_buffer, records,
                                              metric_group, i, current_pos);
      if ((next_pos - buffer_ptr) > static_cast<ptrdiff_t>(metrics_buffer_size)) {
        // Not enough space for this record, stop writing
        break;
      }
      current_pos = next_pos;
      ++records_written;
    }

    *records_count = records_written;
    found_buffer->MarkCalculated(records_written);
    if (lost_records) {
      *lost_records = found_buffer->GetLostCount();
    }

    // Return a warning if we couldn't fit all records
    if (records_written < total_records) {
      return PTI_WARN_METRICS_SCOPE_PARTIAL_BUFFER;
    }

    return PTI_SUCCESS;
  } catch (const std::exception& e) {
    LogException(e);
    return PTI_ERROR_INTERNAL;
  } catch (...) {
    return PTI_ERROR_INTERNAL;
  }
}

/**
 * @brief Calculate metrics from collection data and populate into user-provided metrics buffer
 * Usage:   The user must first call ptiMetricsScopeQueryMetricsBufferSize to determine
 *          the required metrics buffer size, then allocate the metrics buffer and call this
 * function.
 *
 * @param[in] scope_collection_handle        Scope collection handle
 * @param[in] collection_buffer              Collection buffer containing raw metrics data
 * @param[in] metrics_buffer                 User metrics buffer for storing records
 * @param[in] metrics_buffer_size            Size of metrics_buffer in bytes
 * @param[out] records_count                 Number of records that will be/were written to the
 * metrics buffer
 *
 * @return pti_result
 */
pti_result ptiMetricsScopeCalculateMetrics(pti_scope_collection_handle_t scope_collection_handle,
                                           void* collection_buffer, void* metrics_buffer,
                                           size_t metrics_buffer_size, size_t* records_count) {
  return CalculateMetricsImpl(scope_collection_handle, collection_buffer, metrics_buffer,
                              metrics_buffer_size, records_count, nullptr);
}

/**
 * @brief Calculate metrics like ptiMetricsScopeCalculateMetrics and report the records lost on
 * the buffer's device in the last collection
 *
 * @param[out] lost_records                  Number of records lost on the buffer's device
 *
 * @return pti_result
 */
pti_result ptiMetricsScopeCalculateMetrics2(pti_scope_collection_handle_t scope_collection_handle,
                                            void* collection_buffer, void* metrics_buffer,
                                            size_t metrics_buffer_size, size_t* records_count,
                                            size_t* lost_records) {
  if (!lost_records) {
    return PTI_ERROR_BAD_ARGUMENT;
  }
  return CalculateMetricsImpl(scope_collection_handle, collection_buffer, metrics_buffer,
                              metrics_buffer_size, records_count, lost_records);
}

/**
 * @brief Disable MetricsScope and free all associated resources
 *
 * @param[in] scope_collection_handle        Scope collection handle to cleanup
 *
 * @return pti_result
 */
pti_result ptiMetricsScopeDisable(pti_scope_collection_handle_t scope_collection_handle) {
  try {
    std::lock_guard<std::mutex> lock(g_scope_ops_mutex);

    pti_result stop_result = PTI_SUCCESS;

    // Remove handle from global registry under exclusive lock
    {
      std::lock_guard<std::shared_mutex> lock(g_scope_handles_mutex);

      // Validate handle exists in the registry
      auto it = g_scope_handles.find(scope_collection_handle);
      if (it == g_scope_handles.end()) {
        return PTI_ERROR_BAD_ARGUMENT;
      }
      PTI_ASSERT(it != g_scope_handles.end());

      // Stop collection if still active
      if (scope_collection_handle->is_collection_active_) {
        stop_result = InternalMetricsScopeStopCollectionNoHandleCheck(scope_collection_handle);
        if (stop_result != PTI_SUCCESS) {
          SPDLOG_WARN("Failed to stop collection during disable: {}",
                      static_cast<int>(stop_result));
        }
      }
      // Remove handle from registry
      g_scope_handles.erase(it);
    }

    // Release this handle's metrics reference. The reference count in MetricStateManager
    // decides whether the driver actually disables metrics. Done outside
    // g_scope_handles_mutex to keep the driver call off a global registry lock.
    pti_result disable_status = ptiMetricsDisable(nullptr);
    if (disable_status != PTI_SUCCESS) {
      SPDLOG_WARN("{}: Failed to disable metrics: {}", __FUNCTION__,
                  ptiResultTypeToString(disable_status));
    }

    SPDLOG_TRACE("Scope metrics collection handle disabled");
    return stop_result;
  } catch (const std::exception& e) {
    LogException(e);
    return PTI_ERROR_INTERNAL;
  } catch (...) {
    return PTI_ERROR_INTERNAL;
  }
}
