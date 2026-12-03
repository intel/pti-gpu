//==============================================================
// Copyright (C) Intel Corporation
//
// SPDX-License-Identifier: MIT
// =============================================================

#ifndef SRC_API_PTI_METRICS_SCOPE_HELPER_H_
#define SRC_API_PTI_METRICS_SCOPE_HELPER_H_

#include <level_zero/ze_api.h>
#include <level_zero/zet_api.h>
#include <pti/pti_metrics_scope.h>
#include <spdlog/spdlog.h>

#include <atomic>
#include <cstring>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "metrics_handler.h"
#include "pti/pti_callback.h"
#include "pti_assert.h"
#include "pti_metrics_scope_buffer.h"
#include "pti_metrics_scope_buffer_handler.h"
#include "utils/pti_string_pool.h"

// Forward declarations
struct _pti_scope_collection_handle_t;
struct KernelMetricData;

namespace {
// Global mutex to serialize Level Zero API calls
std::mutex g_level_zero_api_mutex;
}  // namespace

// Per-device locks, created once by InitDeviceSlots and never added or removed afterwards.
struct PtiScopeDeviceLocks {
  std::shared_mutex mutex_;  // profiler slot, group handle, failed flag, ring
  std::mutex store_mutex_;   // ring writes from collectors that hold mutex_ shared
};

// Complete handle type
struct _pti_scope_collection_handle_t {
  _pti_scope_collection_handle_t() = default;
  _pti_scope_collection_handle_t(const _pti_scope_collection_handle_t&) = delete;
  _pti_scope_collection_handle_t& operator=(const _pti_scope_collection_handle_t&) = delete;
  _pti_scope_collection_handle_t(_pti_scope_collection_handle_t&&) = delete;
  _pti_scope_collection_handle_t& operator=(_pti_scope_collection_handle_t&&) = delete;

  // Multi-device support
  std::unordered_set<pti_device_handle_t>
      requested_devices_;  // Devices user requested to profile, empty in auto-detect mode
  std::unordered_map<pti_device_handle_t, bool>
      failed_devices_;  // True for devices that failed configuration or activation
  std::unordered_set<pti_device_handle_t>
      available_devices_;  // Devices enumerated by the last Configure
  bool auto_detect_mode_ =
      false;  // True when using auto-detect mode (devices=nullptr, device_count=0)

  // Per-device resources
  std::unordered_map<pti_device_handle_t, pti_metrics_group_handle_t> metrics_group_handles_;
  std::unordered_map<pti_device_handle_t, std::unique_ptr<PtiQueryMetricsProfiler>>
      query_profilers_;

  // Shared across all devices
  const char* collected_metrics_group_name_ = nullptr;  // Single group name for all devices
  std::vector<int32_t> requested_metric_indices_;       // Single set of indices for all devices
  std::vector<pti_metric_properties_t> requested_metric_properties_;
  std::vector<pti_metric_value_type> requested_value_types_;
  std::vector<const char*> requested_metric_names_;
  std::vector<const char*> requested_metric_units_;

  std::atomic<bool> is_configured_ = false;
  std::atomic<bool> is_collection_active_ = false;

  pti_callback_subscriber_handle callback_subscriber_ = 0;
  // Lock order: handle_mutex_, then device locks. Callbacks take only their own device lock, so
  // whole-handle state is written with handle_mutex_ and every device lock held.
  std::mutex handle_mutex_;
  std::unordered_map<pti_device_handle_t, PtiScopeDeviceLocks> device_locks_;

  // Declared before buffer_manager_ so it is destroyed after the records that point into it;
  // returned _kernel_name stays valid until Disable
  StringPool kernel_names_;

  std::unique_ptr<PtiMetricsScopeBufferHandler<PtiMetricsScopeBuffer>> buffer_manager_;
  std::atomic<size_t> configured_buffer_size_ = 0;

  // Destructor to handle cleanup
  ~_pti_scope_collection_handle_t() {
    try {
      // Stop all device profilers
      if (is_configured_) {
        for (auto& [device, profiler] : query_profilers_) {
          if (profiler) {
            pti_result stop_result = profiler->StopProfiling();
            if (stop_result != PTI_SUCCESS) {
              SPDLOG_WARN("Failed to stop profiler for device {}: {}", static_cast<void*>(device),
                          ptiResultTypeToString(stop_result));
            }
          }
        }
      }

      // Log cleanup info
      if (buffer_manager_) {
        [[maybe_unused]] size_t buffer_count = buffer_manager_->GetBufferCount();
        SPDLOG_TRACE("Cleaning up scope handle with {} collection buffers", buffer_count);
      }

      // Clean up collected data
      requested_metric_properties_.clear();
      query_profilers_.clear();

      SPDLOG_TRACE("Scope metrics collection handle destroyed");
    } catch (const std::exception& e) {
      SPDLOG_DEBUG("Exception during scope handle destruction: {}", e.what());
    } catch (...) {
      SPDLOG_DEBUG("Unknown exception during scope handle destruction");
    }
  }
};

// Builds every per-device container once. After this no per-device container gains or loses a
// key, so callbacks on different devices can use them without a common lock.
inline void InitDeviceSlots(pti_scope_collection_handle_t scope,
                            const std::vector<pti_device_handle_t>& devices) {
  if (!scope->device_locks_.empty()) {
    return;
  }
  // Built aside and swapped in, so a failed allocation leaves no partial table behind.
  decltype(scope->query_profilers_) profilers;
  decltype(scope->metrics_group_handles_) groups;
  decltype(scope->failed_devices_) failed;
  decltype(scope->device_locks_) locks;
  for (pti_device_handle_t device : devices) {
    profilers.try_emplace(device, nullptr);
    groups.try_emplace(device, nullptr);
    failed.try_emplace(device, false);
    locks.try_emplace(device);
  }
  scope->query_profilers_.swap(profilers);
  scope->metrics_group_handles_.swap(groups);
  scope->failed_devices_.swap(failed);
  scope->device_locks_.swap(locks);
}

inline PtiScopeDeviceLocks* FindDeviceLocks(pti_scope_collection_handle_t scope,
                                            pti_device_handle_t device) {
  auto it = scope->device_locks_.find(device);
  return (it == scope->device_locks_.end()) ? nullptr : &it->second;
}

// Caller holds handle_mutex_, so no two threads lock several devices at once.
inline std::vector<std::unique_lock<std::shared_mutex>> LockAllDevices(
    pti_scope_collection_handle_t scope) {
  std::vector<std::unique_lock<std::shared_mutex>> locks;
  locks.reserve(scope->device_locks_.size());
  for (auto& [device, device_locks] : scope->device_locks_) {
    locks.emplace_back(device_locks.mutex_);
  }
  return locks;
}

// Exclusive lock on one device; does not own a lock if the device has no slot.
inline std::unique_lock<std::shared_mutex> LockDevice(pti_scope_collection_handle_t scope,
                                                      pti_device_handle_t device) {
  PtiScopeDeviceLocks* locks = FindDeviceLocks(scope, device);
  if (locks == nullptr) {
    // Every buffer's device got a slot at the first Configure, so this is a PTI bug.
    SPDLOG_ERROR("LockDevice: no device slot for device {}", static_cast<void*>(device));
    return {};
  }
  return std::unique_lock<std::shared_mutex>(locks->mutex_);
}

// Stops and destroys profilers on scope exit. Declare it before the locks so this runs after
// they are released: profiler teardown takes Level Zero collector locks.
struct ScopeRetiredProfilers {
  std::vector<std::unique_ptr<PtiQueryMetricsProfiler>> profilers_;
  ~ScopeRetiredProfilers() {
    for (auto& profiler : profilers_) {
      try {
        pti_result stop_result = profiler->StopProfiling();
        if (stop_result != PTI_SUCCESS) {
          SPDLOG_WARN("Failed to stop a reconfigured profiler: {}",
                      ptiResultTypeToString(stop_result));
        }
      } catch (const std::exception& e) {
        SPDLOG_DEBUG("Exception stopping a reconfigured profiler: {}", e.what());
      } catch (...) {
        SPDLOG_DEBUG("Unknown exception stopping a reconfigured profiler");
      }
    }
  }
};

// Resets per-device values but keeps every key. Caller holds every device lock.
inline void ResetDeviceSlots(pti_scope_collection_handle_t scope,
                             std::vector<std::unique_ptr<PtiQueryMetricsProfiler>>& retired) {
  // The only allocation; done first so a failure leaves every slot untouched.
  retired.reserve(retired.size() + scope->query_profilers_.size());
  for (auto& [device, failed] : scope->failed_devices_) {
    failed = false;
  }
  for (auto& [device, group] : scope->metrics_group_handles_) {
    group = nullptr;
  }
  for (auto& [device, profiler] : scope->query_profilers_) {
    if (profiler) {
      retired.push_back(std::move(profiler));
    }
  }
}

inline void MarkDeviceFailed(pti_scope_collection_handle_t scope, pti_device_handle_t device) {
  auto it = scope->failed_devices_.find(device);
  if (it != scope->failed_devices_.end()) {
    it->second = true;
  }
}

inline bool IsDeviceFailed(pti_scope_collection_handle_t scope, pti_device_handle_t device) {
  auto it = scope->failed_devices_.find(device);
  return it != scope->failed_devices_.end() && it->second;
}

/**
 * @brief Helper to get all system devices
 * This function retrieves all devices available on the machine.
 * @param[out] devices Vector to store device properties
 * @return PTI_SUCCESS if devices retrieved, error code otherwise
 */
inline pti_result GetAllAvailableDevices(std::vector<pti_device_properties_t>& devices) {
  uint32_t device_count = 0;
  pti_result result = ptiMetricsGetDevices(nullptr, &device_count);
  if (result != PTI_SUCCESS) {
    SPDLOG_DEBUG(
        "GetAllAvailableDevices: Failed to enumerate devices (error: {}). "
        "Ensure Level Zero drivers are properly installed",
        static_cast<int>(result));
    return result;
  }

  if (device_count == 0) {
    SPDLOG_DEBUG(
        "GetAllAvailableDevices: No devices available for metrics collection. "
        "Ensure ZET_ENABLE_METRICS=1 and compatible GPU hardware is present");
    return PTI_ERROR_BAD_ARGUMENT;
  }

  devices.resize(device_count);
  result = ptiMetricsGetDevices(devices.data(), &device_count);
  if (result != PTI_SUCCESS) {
    SPDLOG_DEBUG("GetAllAvailableDevices: Failed to get device properties (error: {})",
                 static_cast<int>(result));
    return result;
  }

  return PTI_SUCCESS;
}

/**
 * @brief Validate configuration arguments for metrics scope setup
 * This function validates all input arguments for the metrics scope configuration
 * including device count, metric names array, and scope collection handle
 *
 * @param[in] devices_to_profile         Array of device handles
 * @param[in] device_count               Number of devices in the array
 * @param[in] metric_names               Array of metric names
 *
 * @return PTI_SUCCESS if all arguments are valid, error code otherwise
 */
inline pti_result ValidateConfigurationArguments(pti_device_handle_t* devices_to_profile,
                                                 uint32_t device_count, const char** metric_names,
                                                 size_t metrics_count) {
  if (metric_names == nullptr) {
    SPDLOG_DEBUG("{}: Metric names array is null", __func__);
    return PTI_ERROR_BAD_ARGUMENT;
  }

  if (metrics_count == 0) {
    SPDLOG_DEBUG("{}: No metrics provided for configuration", __func__);
    return PTI_ERROR_BAD_ARGUMENT;
  }

  // Auto detect mode
  if (device_count == 0) {
    if (devices_to_profile != nullptr) {
      SPDLOG_DEBUG("{}: Auto-detect mode requires devices_to_profile == nullptr", __func__);
      return PTI_ERROR_BAD_ARGUMENT;
    }
    // Valid auto mode
    return PTI_SUCCESS;
  }

  // Explicit mode validation
  if (devices_to_profile == nullptr) {
    SPDLOG_DEBUG("{}: devices_to_profile cannot be nullptr with explicit device_count", __func__);
    return PTI_ERROR_BAD_ARGUMENT;
  }

  return PTI_SUCCESS;
}

/**
 * @brief Validate that a target device supports metrics collection
 * This function checks if the specified device handle is valid and supports
 * metrics collection by verifying it exists in the available devices list
 * and has metric groups available
 *
 * @param[in] target_device    Device handle to validate
 *
 * @return PTI_SUCCESS if device is valid and supports metrics, error code otherwise
 */
inline pti_result ValidateTargetDevice(
    pti_device_handle_t target_device,
    const std::unordered_set<pti_device_handle_t>& available_device_handles) {
  if (available_device_handles.find(target_device) == available_device_handles.end()) {
    SPDLOG_DEBUG(
        "ValidateTargetDevice: Specified device handle is not valid or not available for metrics "
        "collection");
    return PTI_ERROR_BAD_ARGUMENT;
  }

  {
    std::lock_guard<std::mutex> lock(g_level_zero_api_mutex);

    // Additional validation: check if device supports metrics
    ze_device_handle_t ze_device = static_cast<ze_device_handle_t>(target_device);
    uint32_t metric_group_count = 0;
    ze_result_t status = zetMetricGroupGet(ze_device, &metric_group_count, nullptr);
    if (status != ZE_RESULT_SUCCESS || metric_group_count == 0) {
      SPDLOG_DEBUG(
          "ValidateTargetDevice: Device does not support metrics collection or no metric groups "
          "available");
      return PTI_ERROR_METRICS_BAD_COLLECTION_CONFIGURATION;
    }
  }

  return PTI_SUCCESS;
}

/**
 * @brief Set up metric properties in the scope collection handle
 * This function initializes the requested_metric_properties vector with
 * the provided metric names, preparing them for group resolution
 *
 * @param[in] scope_collection_handle    Scope collection handle to configure
 * @param[in] metric_names               Array of metric names to set up
 * @param[in] metric_count               Number of metric names in the array
 *
 * @return PTI_SUCCESS if setup successful, error code otherwise
 */
inline pti_result SetupMetricProperties(pti_scope_collection_handle_t scope_collection_handle,
                                        const char** metric_names, size_t metric_count) {
  if (metric_count == 0) {
    return PTI_ERROR_BAD_ARGUMENT;
  }

  scope_collection_handle->requested_metric_properties_.clear();
  scope_collection_handle->requested_metric_properties_.reserve(metric_count);

  for (size_t i = 0; i < metric_count; ++i) {
    const char* name = metric_names[i];
    if (name == nullptr || name[0] == '\0') {
      return PTI_ERROR_BAD_ARGUMENT;
    }
    // Create basic property structure - will be filled in ResolveGroupFromMetricNames
    pti_metric_properties_t prop = {};
    prop._name = name;  // Store the name for now
    scope_collection_handle->requested_metric_properties_.push_back(prop);
  }

  return PTI_SUCCESS;
}

/**
 * @brief Validate that all devices are the same type
 * This ensures all devices have the same model name, which means they share
 * identical metric groups and indices.
 *
 * @param devices_to_validate Set of device handles to validate for uniformity
 * @return PTI_SUCCESS if all devices are uniform,
 *         PTI_ERROR_METRICS_SCOPE_DEVICE_TYPE_NOT_UNIFORM if mixed types
 */
inline pti_result ValidateDevicesUniform(
    const std::unordered_set<pti_device_handle_t>& devices_to_validate,
    const std::vector<pti_device_properties_t>& all_devices) {
  if (devices_to_validate.empty()) return PTI_ERROR_BAD_ARGUMENT;
  if (devices_to_validate.size() == 1) return PTI_SUCCESS;  // Single device always uniform

  // Create lookup map for requested devices
  std::unordered_map<pti_device_handle_t, const char*> device_models;
  for (const auto& device : all_devices) {
    if (devices_to_validate.find(device._handle) != devices_to_validate.end()) {
      device_models[device._handle] = device._model_name;
    }
  }

  // Get reference model from first device
  auto reference_device = *devices_to_validate.begin();
  auto it = device_models.find(reference_device);
  if (it == device_models.end()) {
    SPDLOG_DEBUG("Reference device handle {} not found in available devices",
                 static_cast<void*>(reference_device));
    return PTI_ERROR_BAD_ARGUMENT;
  }
  const char* reference_model = it->second;

  // Compare all other devices
  for (auto device : devices_to_validate) {
    if (device == reference_device) continue;

    auto it = device_models.find(device);
    if (it == device_models.end()) {
      SPDLOG_DEBUG("Device handle {} not found in available devices", static_cast<void*>(device));
      return PTI_ERROR_BAD_ARGUMENT;
    }

    if (std::strcmp(it->second, reference_model) != 0) {
      SPDLOG_DEBUG("Device type mismatch: reference='{}', device='{}'", reference_model,
                   it->second);
      return PTI_ERROR_METRICS_SCOPE_DEVICE_TYPE_NOT_UNIFORM;
    }
  }

  SPDLOG_DEBUG("All {} devices are uniform (model: {})", devices_to_validate.size(),
               reference_model);
  return PTI_SUCCESS;
}

inline pti_result GetMetricGroups(pti_device_handle_t device_handle,
                                  std::vector<pti_metrics_group_properties_t>& groups) {
  uint32_t group_count = 0;
  {
    std::lock_guard<std::mutex> lock(g_level_zero_api_mutex);
    pti_result result = ptiMetricsGetMetricGroups(device_handle, nullptr, &group_count);
    if (result != PTI_SUCCESS || group_count == 0) {
      return (result == PTI_SUCCESS) ? PTI_ERROR_BAD_ARGUMENT : result;
    }
  }
  SPDLOG_TRACE("GetMetricGroups: group count: {}", group_count);

  groups.resize(group_count);
  for (auto& g : groups) {
    g._metric_properties = nullptr;
  }

  {
    std::lock_guard<std::mutex> lock(g_level_zero_api_mutex);
    return ptiMetricsGetMetricGroups(device_handle, groups.data(), &group_count);
  }
}

inline bool CheckMetricsInGroup(pti_scope_collection_handle_t scope_collection_handle,
                                pti_metrics_group_properties_t& group_props,
                                uint32_t metric_count) {
  // Skip empty or non-event-based groups
  if (group_props._metric_count == 0 || group_props._type != PTI_METRIC_GROUP_TYPE_EVENT_BASED) {
    return false;
  }

  std::vector<pti_metric_properties_t> metrics(group_props._metric_count);
  group_props._metric_properties = metrics.data();

  pti_result result;
  {
    std::lock_guard<std::mutex> lock(g_level_zero_api_mutex);
    result = ptiMetricsGetMetricsProperties(group_props._handle, group_props._metric_properties);
  }
  if (result != PTI_SUCCESS) {
    return false;  // Skip groups we can't introspect
  }

  bool all_in_one_group = true;
  for (uint32_t mi = 0; mi < metric_count; ++mi) {
    const char* name = scope_collection_handle->requested_metric_properties_[mi]._name;
    if (name == nullptr || name[0] == '\0') {
      return false;
    }

    bool found_in_current_group = false;
    for (uint32_t k = 0; k < group_props._metric_count; ++k) {
      const char* n = group_props._metric_properties[k]._name;
      if (n != nullptr && std::strcmp(n, name) == 0) {
        found_in_current_group = true;

        scope_collection_handle->requested_metric_indices_[mi] = k;
        scope_collection_handle->requested_metric_properties_[mi] =
            group_props._metric_properties[k];
        break;
      }
    }

    if (!found_in_current_group) {
      all_in_one_group = false;
    }
  }

  return all_in_one_group;
}

inline pti_result ValidateMetricAvailability(pti_scope_collection_handle_t scope_collection_handle,
                                             uint32_t metric_count) {
  for (uint32_t mi = 0; mi < metric_count; ++mi) {
    if (scope_collection_handle->requested_metric_indices_[mi] == -1) {
      return PTI_ERROR_METRICS_SCOPE_METRIC_NOT_FOUND;
    }
  }
  return PTI_ERROR_METRICS_SCOPE_NOT_A_SINGLE_GROUP;
}

/**
 * @brief Helper function to resolve a metric group that contains all provided metric names on the
 * given device Returns PTI_SUCCESS and sets metrics_group_handle_ if a single group contains all
 * names. Returns PTI_ERROR_BAD_ARGUMENT if any name is null/empty or no matching metric is found.
 * Returns PTI_ERROR_METRICS_BAD_COLLECTION_CONFIGURATION if names span multiple groups
 *
 * @param[in] scope_collection_handle    Scope collection handle containing device and metric names
 * @return pti_result
 */
inline pti_result ResolveGroupFromMetricNames(pti_scope_collection_handle_t scope_collection_handle,
                                              pti_device_handle_t device) {
  if (scope_collection_handle == nullptr) {
    return PTI_ERROR_BAD_ARGUMENT;
  }

  if (!scope_collection_handle->auto_detect_mode_ &&
      scope_collection_handle->requested_devices_.find(device) ==
          scope_collection_handle->requested_devices_.end()) {
    SPDLOG_DEBUG("ResolveGroupFromMetricNames: Device {} not in requested_devices_",
                 static_cast<void*>(device));
    return PTI_ERROR_BAD_ARGUMENT;
  }

  pti_metrics_group_handle_t found_group = nullptr;

  // Get all metric groups for the device
  std::vector<pti_metrics_group_properties_t> groups;
  pti_result result = GetMetricGroups(device, groups);
  if (result != PTI_SUCCESS) return result;

  uint32_t metric_count =
      static_cast<uint32_t>(scope_collection_handle->requested_metric_properties_.size());
  scope_collection_handle->requested_metric_indices_.resize(metric_count, -1);
  scope_collection_handle->requested_value_types_.resize(metric_count);
  scope_collection_handle->requested_metric_names_.resize(metric_count);
  scope_collection_handle->requested_metric_units_.resize(metric_count);

  // Find a group that contains all requested metrics
  for (auto& group_props : groups) {
    if (CheckMetricsInGroup(scope_collection_handle, group_props, metric_count)) {
      found_group = group_props._handle;
      if (scope_collection_handle->collected_metrics_group_name_ == nullptr) {
        scope_collection_handle->collected_metrics_group_name_ = group_props._name;
      }
      break;  // Choose the first matched group
    }
  }

  if (found_group == nullptr) {
    SPDLOG_TRACE(
        "ResolveGroupFromMetricNames: No single metric group contains all {} requested metrics",
        metric_count);
    return ValidateMetricAvailability(scope_collection_handle, metric_count);
  }

  auto group_it = scope_collection_handle->metrics_group_handles_.find(device);
  if (group_it == scope_collection_handle->metrics_group_handles_.end()) {
    SPDLOG_ERROR("ResolveGroupFromMetricNames: no device slot for device {}",
                 static_cast<void*>(device));
    return PTI_ERROR_INTERNAL;
  }
  group_it->second = found_group;

  // Fill other requested properties
  if (scope_collection_handle->requested_metric_names_[0] == nullptr) {
    for (size_t i = 0; i < metric_count; ++i) {
      scope_collection_handle->requested_metric_names_[i] =
          scope_collection_handle->requested_metric_properties_[i]._name;
      scope_collection_handle->requested_value_types_[i] =
          scope_collection_handle->requested_metric_properties_[i]._value_type;
      scope_collection_handle->requested_metric_units_[i] =
          scope_collection_handle->requested_metric_properties_[i]._units;
    }
  }

  return PTI_SUCCESS;
}

// Look up the metric-group handle on `device` by the group name already
// resolved at Configure.
inline pti_result ResolveGroupHandleByName(pti_scope_collection_handle_t scope_collection_handle,
                                           pti_device_handle_t device) {
  PTI_ASSERT(scope_collection_handle != nullptr);
  PTI_ASSERT(scope_collection_handle->is_configured_);
  if (scope_collection_handle->collected_metrics_group_name_ == nullptr) {
    return PTI_ERROR_METRICS_BAD_COLLECTION_CONFIGURATION;
  }

  std::vector<pti_metrics_group_properties_t> groups;
  pti_result result = GetMetricGroups(device, groups);
  if (result != PTI_SUCCESS) return result;

  const char* target_name = scope_collection_handle->collected_metrics_group_name_;
  for (auto& g : groups) {
    if (g._type != PTI_METRIC_GROUP_TYPE_EVENT_BASED) {
      continue;
    }
    if (g._name != nullptr && std::strcmp(g._name, target_name) == 0) {
      auto group_it = scope_collection_handle->metrics_group_handles_.find(device);
      if (group_it == scope_collection_handle->metrics_group_handles_.end()) {
        SPDLOG_ERROR("ResolveGroupHandleByName: no device slot for device {}",
                     static_cast<void*>(device));
        return PTI_ERROR_INTERNAL;
      }
      group_it->second = g._handle;
      return PTI_SUCCESS;
    }
  }

  SPDLOG_DEBUG("ResolveGroupHandleByName: group '{}' not found on device {}", target_name,
               static_cast<void*>(device));
  return PTI_ERROR_METRICS_SCOPE_METRIC_NOT_FOUND;
}

/**
 * @brief Align a size value up to the specified alignment boundary
 * This utility function rounds up a size to the next multiple of the alignment value
 *
 * @param[in] size        Size value to align
 * @param[in] alignment   Alignment boundary (bytes)
 *
 * @return Aligned size value
 */
inline size_t AlignUp(size_t size, size_t alignment) {
  if (alignment == 0) return size;
  return ((size + alignment - 1) / alignment) * alignment;
}

/**
 * @brief Convert Level Zero typed value to PTI value format
 * This function converts a zet_typed_value_t to a pti_value_t based on the source type
 *
 * @param[in] src     Source typed value from Level Zero
 * @param[out] dst    Destination PTI value structure
 */
inline void ConvertTypedValueToPtiValue(const zet_typed_value_t& src, pti_value_t& dst) {
  switch (src.type) {
    case ZET_VALUE_TYPE_UINT32:
      dst.ui32 = src.value.ui32;
      break;
    case ZET_VALUE_TYPE_UINT64:
      dst.ui64 = src.value.ui64;
      break;
    case ZET_VALUE_TYPE_FLOAT32:
      dst.fp32 = src.value.fp32;
      break;
    case ZET_VALUE_TYPE_FLOAT64:
      dst.fp64 = src.value.fp64;
      break;
    case ZET_VALUE_TYPE_BOOL8:
      dst.b8 = src.value.b8;
      break;
    default:
      dst.ui64 = 0;
      break;
  }
}

inline uint8_t* ProcessMetricValues(pti_scope_collection_handle_t scope_collection_handle,
                                    const KernelMetricData* kernel_data,
                                    pti_metrics_scope_record_t* record,
                                    zet_metric_group_handle_t metric_group, uint8_t* current_pos) {
  if (!kernel_data->raw_data || kernel_data->data_size == 0) {
    record->_metrics_values = nullptr;
    return current_pos;
  }

  uint32_t total_metric_values = 0;
  zet_metric_group_calculation_type_t calculation_type =
      ZET_METRIC_GROUP_CALCULATION_TYPE_METRIC_VALUES;

  ze_result_t status = zetMetricGroupCalculateMetricValues(
      metric_group, calculation_type, kernel_data->data_size, kernel_data->raw_data.get(),
      &total_metric_values, nullptr);

  if (status != ZE_RESULT_SUCCESS || total_metric_values == 0) {
    record->_metrics_values = nullptr;
    return current_pos;
  }

  std::vector<zet_typed_value_t> all_metric_values(total_metric_values);
  status = zetMetricGroupCalculateMetricValues(metric_group, calculation_type,
                                               kernel_data->data_size, kernel_data->raw_data.get(),
                                               &total_metric_values, all_metric_values.data());

  if (status != ZE_RESULT_SUCCESS) {
    record->_metrics_values = nullptr;
    return current_pos;
  }

  // Store only requested metric values
  uint32_t requested_count =
      static_cast<uint32_t>(scope_collection_handle->requested_metric_properties_.size());
  record->_metrics_values = reinterpret_cast<pti_value_t*>(current_pos);

  for (uint32_t j = 0; j < requested_count; ++j) {
    uint32_t index = scope_collection_handle->requested_metric_indices_[j];
    if (index < total_metric_values) {
      ConvertTypedValueToPtiValue(all_metric_values[index], record->_metrics_values[j]);
    }
  }
  current_pos += AlignUp(requested_count * sizeof(pti_value_t), 8);

  return current_pos;
}

inline uint8_t* ProcessSingleRecord(pti_scope_collection_handle_t scope_collection_handle,
                                    PtiMetricsScopeBuffer* found_buffer,
                                    pti_metrics_scope_record_t* records,
                                    zet_metric_group_handle_t metric_group, size_t record_index,
                                    uint8_t* current_pos) {
  const KernelMetricData* kernel_data = found_buffer->GetRecord(record_index);
  if (!kernel_data) return current_pos;

  pti_metrics_scope_record_t* record = &records[record_index];

  // Set basic record fields
  record->_kernel_id = kernel_data->kernel_id;
  record->_queue = kernel_data->queue;

  record->_kernel_name = kernel_data->kernel_name;

  // Process metric values
  current_pos =
      ProcessMetricValues(scope_collection_handle, kernel_data, record, metric_group, current_pos);

  return current_pos;
}

// Helper to create KernelMetricData
inline std::unique_ptr<KernelMetricData> CreateKernelMetricData(
    StringPool& kernel_names, uint64_t kernel_id, const char* kernel_name, const uint8_t* raw_data,
    size_t data_size, ze_command_queue_handle_t queue) {
  auto data = std::make_unique<KernelMetricData>();
  if (!data) {
    SPDLOG_DEBUG("CreateKernelMetricData: Failed to allocate KernelMetricData structure");
    return nullptr;
  }

  data->kernel_id = kernel_id;
  data->data_size = data_size;
  data->queue = queue;
  if (kernel_name && *kernel_name) {
    data->kernel_name = kernel_names.Get(kernel_name);
  }

  // Handle raw data
  if (raw_data && data_size > 0) {
    try {
      data->raw_data = std::make_unique<uint8_t[]>(data_size);
      std::memcpy(data->raw_data.get(), raw_data, data_size);
    } catch (const std::bad_alloc&) {
      SPDLOG_DEBUG("CreateKernelMetricData: Raw data allocation failed.");
      return nullptr;
    }
  }

  return data;
}

// Helper function to extract GPU operation context data
struct GpuOperationContext {
  ze_context_handle_t context;
  ze_command_queue_handle_t queue;
  ze_command_list_handle_t cmd_list;
  pti_backend_command_list_type submit_type;
  ze_device_handle_t device;
};

inline GpuOperationContext ExtractGpuOperationContext(pti_callback_gpu_op_data* callback_data,
                                                      pti_backend_ctx_t backend_context) {
  return GpuOperationContext{static_cast<ze_context_handle_t>(backend_context),
                             static_cast<ze_command_queue_handle_t>(callback_data->_queue_handle),
                             static_cast<ze_command_list_handle_t>(callback_data->_cmd_list_handle),
                             callback_data->_cmd_list_properties,
                             static_cast<ze_device_handle_t>(callback_data->_device_handle)};
}

/**
 * @brief Log GPU operation context information for debugging
 */
inline void LogGpuOperationContext([[maybe_unused]] const GpuOperationContext& ctx) {
  SPDLOG_DEBUG("\tContext:     {}", static_cast<void*>(ctx.context));
  SPDLOG_DEBUG("\tDevice:      {}", static_cast<void*>(ctx.device));
  SPDLOG_DEBUG("\tQueue:       {}", static_cast<void*>(ctx.queue));
  SPDLOG_DEBUG("\tCommandList: {}", static_cast<void*>(ctx.cmd_list));
}

/**
 * @brief Validate metric query and completion event state
 * This function checks if a metric query and its associated completion event are valid
 * and ready for data collection
 *
 * @param[in] query               Metric query handle to validate
 * @param[in] completion_event    Completion event handle to check
 * @param[in] kernel_id          Kernel ID for logging purposes
 *
 * @return true if query and event are valid and ready, false otherwise
 */
inline bool ValidateQueryAndEvent(zet_metric_query_handle_t query,
                                  ze_event_handle_t completion_event, uint64_t kernel_id) {
  if (!query) {
    SPDLOG_DEBUG("ValidateQueryAndEvent: No query found for kernel ID: {}", kernel_id);
    return false;
  }

  if (!completion_event) {
    SPDLOG_WARN(
        "ValidateQueryAndEvent: No completion event found for query associated with kernel ID: {}",
        kernel_id);
    return false;
  }

  ze_result_t event_status = zeEventQueryStatus(completion_event);
  if (event_status != ZE_RESULT_SUCCESS) {
    if (event_status == ZE_RESULT_NOT_READY) {
      SPDLOG_TRACE(
          "ValidateQueryAndEvent: Query for kernel ID {} is not yet completed, skipping data "
          "collection",
          kernel_id);
    } else {
      SPDLOG_TRACE("ValidateQueryAndEvent: Error checking event status for kernel ID {}: 0x{:x}",
                   kernel_id, static_cast<uint32_t>(event_status));
    }
    return false;
  }

  SPDLOG_TRACE(
      "ValidateQueryAndEvent: Query completion event is signaled, proceeding with data collection");
  return true;
}

/**
 * @brief Retrieve raw metric data from a completed query
 * This function extracts the raw metric data from a Level Zero metric query
 * and stores it in the provided vector
 *
 * @param[in] query         Metric query handle to get data from
 * @param[out] raw_data     Vector to store the retrieved raw data
 * @param[in] kernel_name   Kernel name for logging purposes
 * @param[in,out] cached_data_size  Raw data size for the metric group; probed once when 0
 *
 * @return true if data was successfully retrieved, false otherwise
 */
inline bool GetRawMetricData(zet_metric_query_handle_t query, std::vector<uint8_t>& raw_data,
                             [[maybe_unused]] const char* kernel_name,
                             std::atomic<size_t>& cached_data_size) {
  SPDLOG_TRACE("GetRawMetricData: Attempting to retrieve raw metric data for kernel: {}",
               kernel_name);
  // The raw size is a property of the metric group, identical for every query,
  // so it is probed once per profiler and reused from then on.
  size_t raw_data_size = cached_data_size.load();
  if (raw_data_size == 0) {
    size_t queried_size = 0;
    ze_result_t size_status = zetMetricQueryGetData(query, &queried_size, nullptr);
    if (size_status != ZE_RESULT_SUCCESS) {
      SPDLOG_DEBUG("GetRawMetricData: Failed to get query data size: {}",
                   static_cast<uint64_t>(size_status));
      return false;
    }
    SPDLOG_TRACE("GetRawMetricData: Raw data size {} bytes", queried_size);
    if (queried_size == 0) {
      SPDLOG_TRACE("GetRawMetricData: No metric data available for kernel: {}", kernel_name);
      return false;
    }
    cached_data_size.store(queried_size);
    raw_data_size = queried_size;
  }

  raw_data.resize(raw_data_size);
  ze_result_t status = zetMetricQueryGetData(query, &raw_data_size, raw_data.data());
  if (status != ZE_RESULT_SUCCESS) {
    SPDLOG_TRACE("GetRawMetricData: Failed to get query data: {}", static_cast<uint64_t>(status));
    return false;
  }
  SPDLOG_TRACE("GetRawMetricData: Successfully retrieved Query raw data");

  return true;
}

/**
 * @brief Store kernel metric data in the device's collection buffer
 * When the buffer is full, its oldest records are overwritten.
 *
 * @param[in] scope_collection_handle    Scope collection handle containing buffer manager
 * @param[in] device                    Device the kernel ran on
 * @param[in] kernel_data               Kernel metric data to store
 *
 * @return true if data was successfully stored, false otherwise
 */
inline bool StoreKernelData(pti_scope_collection_handle_t scope_collection_handle,
                            pti_device_handle_t device,
                            std::unique_ptr<KernelMetricData> kernel_data) {
  SPDLOG_DEBUG("StoreKernelData: Storing data for kernel ID: {}, raw data size: {} bytes",
               kernel_data->kernel_id, kernel_data->data_size);
  PtiScopeDeviceLocks* locks = FindDeviceLocks(scope_collection_handle, device);
  if (locks == nullptr) {
    return false;
  }
  // Collectors hold the device lock shared, and the ring has no lock of its own.
  std::lock_guard<std::mutex> store_lock(locks->store_mutex_);
  PtiMetricsScopeBuffer* buffer = scope_collection_handle->buffer_manager_->GetDeviceBuffer(device);
  return buffer && buffer->AddKernelRecord(std::move(kernel_data));
}

inline bool ValidateAppendedOperation(pti_callback_gpu_op_data* callback_data,
                                      pti_gpu_op_details* op_details) {
  if (callback_data->_operation_count > 1) {
    SPDLOG_WARN(
        "ValidateAppendedOperation: Metrics Scope: Multiple operations appended in a single "
        "append. "
        "Can not process such cases.");
    return false;
  }

  // Check operation type and handle appropriately
  switch (op_details->_operation_kind) {
    case PTI_GPU_OPERATION_KIND_KERNEL:
      // Process kernel operations normally
      return true;
    case PTI_GPU_OPERATION_KIND_MEMORY:
    default:
      // For now, skip memory operations due to known issue with query submission
      SPDLOG_TRACE(
          "ValidateAppendedOperation: Skipping memory (known limitation) or other operation type: "
          "{}",
          static_cast<uint32_t>(op_details->_operation_kind));
      return false;
  }
}

inline PtiQueryMetricsProfiler* FindProfiler(pti_scope_collection_handle_t scope,
                                             pti_device_handle_t device) {
  auto it = scope->query_profilers_.find(device);
  if (it == scope->query_profilers_.end() || !it->second) {
    return nullptr;
  }
  return it->second.get();
}

// Reads the completed query of `kernel_id` into a record. Returns nullptr when there is nothing to
// store; the slot must then be kept, because its data was not read.
inline std::unique_ptr<KernelMetricData> ReadKernelMetricData(
    pti_scope_collection_handle_t scope_collection_handle, PtiQueryMetricsProfiler* profiler,
    uint64_t kernel_id, const char* kernel_name, ze_command_queue_handle_t queue) {
  auto [query, completion_event] = profiler->GetSlotForKernel(kernel_id);
  if (!ValidateQueryAndEvent(query, completion_event, kernel_id)) {
    return nullptr;
  }

  std::vector<uint8_t> raw_data;
  if (!GetRawMetricData(query, raw_data, kernel_name, profiler->MutableCachedRawDataSize())) {
    SPDLOG_DEBUG(
        "ReadKernelMetricData: INTERNAL ERROR:"
        " Failed to get raw metric data for kernel ID: {}",
        kernel_id);
    return nullptr;
  }

  auto kernel_data = CreateKernelMetricData(scope_collection_handle->kernel_names_, kernel_id,
                                            kernel_name, raw_data.data(), raw_data.size(), queue);
  if (!kernel_data) {
    SPDLOG_DEBUG(
        "ReadKernelMetricData: INTERNAL ERROR:"
        " Failed to create kernel metric data for kernel ID: {}",
        kernel_id);
  }
  return kernel_data;
}

/**
 * @brief Collect query data for a completed kernel operation
 * This function retrieves raw metric data from the query associated with the kernel
 * and stores it in the collection buffer for later processing
 *
 * @param[in] scope_collection_handle    Scope collection handle
 * @param[in] kernel_id                  Unique identifier for the kernel
 * @param[in] kernel_name                Name of the kernel
 * @param[in] queue                      Level Zero command queue handle
 * @param[in] device                     Device the kernel ran on
 */
inline void CollectQueryDataForKernel(pti_scope_collection_handle_t scope_collection_handle,
                                      uint64_t kernel_id, const char* kernel_name,
                                      ze_command_queue_handle_t queue, pti_device_handle_t device) {
  SPDLOG_TRACE("CollectQueryDataForKernel: Collecting query data for kernel ID: {}", kernel_id);
  PtiScopeDeviceLocks* locks = FindDeviceLocks(scope_collection_handle, device);
  if (locks == nullptr) {
    return;
  }
  std::shared_lock<std::shared_mutex> lock(locks->mutex_);

  PtiQueryMetricsProfiler* profiler = FindProfiler(scope_collection_handle, device);
  if (profiler == nullptr) {
    SPDLOG_TRACE("CollectQueryDataForKernel: no profiler for device {}, skipping",
                 static_cast<void*>(device));
    return;
  }

  auto kernel_data =
      ReadKernelMetricData(scope_collection_handle, profiler, kernel_id, kernel_name, queue);
  if (!kernel_data) {
    return;
  }

  [[maybe_unused]] size_t data_size = kernel_data->data_size;
  if (StoreKernelData(scope_collection_handle, device, std::move(kernel_data))) {
    SPDLOG_TRACE(
        "CollectQueryDataForKernel: Successfully collected {} bytes of metric data for kernel: {}",
        data_size, kernel_name);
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

inline void HandleGpuOperationCompleted(pti_scope_collection_handle_t scope_collection_handle,
                                        pti_callback_gpu_op_data* callback_data,
                                        const GpuOperationContext& ctx,
                                        [[maybe_unused]] pti_device_handle_t device) {
  SPDLOG_TRACE("GPU OP COMPLETED");
  SPDLOG_TRACE("\tSubmit type: {}", static_cast<int>(ctx.submit_type));

  // Process several GPU ops - they might come in a batch
  if (callback_data->_operation_count > 0 && callback_data->_operation_details != nullptr) {
    auto* op_details_array = static_cast<pti_gpu_op_details*>(callback_data->_operation_details);

    for (uint32_t i = 0; i < callback_data->_operation_count; ++i) {
      const pti_gpu_op_details* op_details = &op_details_array[i];

      uint64_t kernel_id = op_details->_operation_id;
      const char* kernel_name = op_details->_name;

      SPDLOG_TRACE("\tKernel ID: {}, Name: {}", kernel_id, kernel_name);

      // Collect query data for this completed kernel
      CollectQueryDataForKernel(scope_collection_handle, kernel_id, kernel_name, ctx.queue,
                                static_cast<pti_device_handle_t>(ctx.device));
    }
  }
}

inline bool ShouldLazyCreateProfiler(pti_scope_collection_handle_t scope,
                                     pti_device_handle_t device) {
  auto failed_it = scope->failed_devices_.find(device);
  if (failed_it == scope->failed_devices_.end() || failed_it->second) {
    return false;
  }
  if (scope->auto_detect_mode_) {
    return true;
  }
  return scope->requested_devices_.count(device) != 0;
}

inline PtiQueryMetricsProfiler* CreateProfilerForDevice(pti_scope_collection_handle_t scope,
                                                        pti_device_handle_t device) {
  PTI_ASSERT(scope != nullptr);
  PTI_ASSERT(scope->is_configured_);
  PTI_ASSERT(scope->buffer_manager_ != nullptr);

  pti_result res = ResolveGroupHandleByName(scope, device);
  if (res != PTI_SUCCESS) {
    SPDLOG_WARN("CreateProfilerForDevice: ResolveGroupHandleByName failed for device {}: {}",
                static_cast<void*>(device), ptiResultTypeToString(res));
    MarkDeviceFailed(scope, device);
    return nullptr;
  }

  auto group_it = scope->metrics_group_handles_.find(device);
  if (group_it == scope->metrics_group_handles_.end() || group_it->second == nullptr) {
    SPDLOG_ERROR("CreateProfilerForDevice: no metric group for device {}",
                 static_cast<void*>(device));
    MarkDeviceFailed(scope, device);
    return nullptr;
  }
  auto new_profiler = std::make_unique<PtiQueryMetricsProfiler>(device, group_it->second);
  pti_result start_res = new_profiler->StartProfiling(false);
  if (start_res != PTI_SUCCESS) {
    SPDLOG_WARN(
        "CreateProfilerForDevice: StartProfiling failed for device {} ({}); "
        "skipping metrics for this device (likely held by another process)",
        static_cast<void*>(device), ptiResultTypeToString(start_res));
    MarkDeviceFailed(scope, device);
    return nullptr;
  }

  PTI_ASSERT(scope->configured_buffer_size_ >= kMinCollectionBufferSize);

  scope->buffer_manager_->RegisterDevice(device);

  pti_result buf_res = scope->buffer_manager_->CreateBuffer(scope->configured_buffer_size_, device);
  if (buf_res != PTI_SUCCESS) {
    SPDLOG_WARN("CreateProfilerForDevice: failed to pre-allocate buffer for device {}: {}",
                static_cast<void*>(device), ptiResultTypeToString(buf_res));
    new_profiler->StopProfiling();
    MarkDeviceFailed(scope, device);
    return nullptr;
  }

  auto profiler_it = scope->query_profilers_.find(device);
  if (profiler_it == scope->query_profilers_.end()) {
    SPDLOG_ERROR("CreateProfilerForDevice: no device slot for device {}",
                 static_cast<void*>(device));
    new_profiler->StopProfiling();
    MarkDeviceFailed(scope, device);
    return nullptr;
  }
  PtiQueryMetricsProfiler* raw = new_profiler.get();
  profiler_it->second = std::move(new_profiler);
  SPDLOG_DEBUG("CreateProfilerForDevice: lazily created profiler for device {}",
               static_cast<void*>(device));
  return raw;
}

inline void HandleAppendEnter(pti_scope_collection_handle_t scope,
                              pti_callback_gpu_op_data* callback_data,
                              pti_gpu_op_details* op_details, const GpuOperationContext& ctx,
                              pti_device_handle_t device) {
  PTI_ASSERT(scope != nullptr);
  PTI_ASSERT(callback_data != nullptr);
  PTI_ASSERT(callback_data->_phase == PTI_CB_PHASE_API_ENTER);
  PtiScopeDeviceLocks* locks = FindDeviceLocks(scope, device);
  if (locks == nullptr) {
    SPDLOG_DEBUG("HandleAppendEnter: skipping device {} (not enumerated at Configure)",
                 static_cast<void*>(device));
    return;
  }

  uint64_t kernel_id = 0;
  if (callback_data->_operation_count > 0 && callback_data->_operation_details != nullptr) {
    if (!ValidateAppendedOperation(callback_data, op_details)) {
      return;
    }
    kernel_id = op_details->_operation_id;
  }

  // Shared when the profiler exists or will not be created, so appends don't wait for
  // completion reads on this device.
  {
    std::shared_lock<std::shared_mutex> shared_lock(locks->mutex_);
    PtiQueryMetricsProfiler* profiler = FindProfiler(scope, device);
    if (profiler != nullptr) {
      SPDLOG_TRACE("API Enter phase - injecting query begin (kernel ID: {})", kernel_id);
      profiler->HandleKernelAppendEnter(ctx.cmd_list, ctx.device, kernel_id);
      return;
    }
    if (!ShouldLazyCreateProfiler(scope, device)) {
      SPDLOG_DEBUG("HandleAppendEnter: skipping device {} (not requested or previously failed)",
                   static_cast<void*>(device));
      return;
    }
  }

  // Exclusive for lazy creation; another append may have created it in between.
  std::unique_lock<std::shared_mutex> lock(locks->mutex_);
  PtiQueryMetricsProfiler* profiler = FindProfiler(scope, device);
  if (profiler == nullptr) {
    if (!ShouldLazyCreateProfiler(scope, device)) {
      return;
    }
    profiler = CreateProfilerForDevice(scope, device);
    if (profiler == nullptr) {
      return;
    }
  }

  SPDLOG_TRACE("API Enter phase - injecting query begin (kernel ID: {})", kernel_id);
  profiler->HandleKernelAppendEnter(ctx.cmd_list, ctx.device, kernel_id);
}

inline void HandleAppendExit(pti_scope_collection_handle_t scope,
                             pti_callback_gpu_op_data* callback_data,
                             pti_gpu_op_details* op_details, const GpuOperationContext& ctx,
                             pti_device_handle_t device) {
  PTI_ASSERT(scope != nullptr);
  PTI_ASSERT(callback_data != nullptr);
  PTI_ASSERT(callback_data->_phase == PTI_CB_PHASE_API_EXIT);
  PtiScopeDeviceLocks* locks = FindDeviceLocks(scope, device);
  if (locks == nullptr) {
    return;
  }
  std::shared_lock<std::shared_mutex> lock(locks->mutex_);

  PtiQueryMetricsProfiler* profiler = FindProfiler(scope, device);
  if (profiler == nullptr) {
    SPDLOG_DEBUG("HandleAppendExit: no profiler for device {} (not requested or skipped)",
                 static_cast<void*>(device));
    return;
  }

  uint64_t kernel_id = 0;
  if (callback_data->_operation_count > 0 && callback_data->_operation_details != nullptr) {
    if (!ValidateAppendedOperation(callback_data, op_details)) {
      return;
    }
    kernel_id = op_details->_operation_id;
  }

  SPDLOG_TRACE("API Exit phase - injecting query end (kernel ID: {})", kernel_id);
  profiler->HandleKernelAppendExit(ctx.cmd_list, ctx.device, kernel_id);
}

inline void HandleGpuOperationAppended(pti_scope_collection_handle_t scope_collection_handle,
                                       pti_callback_gpu_op_data* callback_data,
                                       pti_gpu_op_details* op_details,
                                       const GpuOperationContext& ctx, pti_device_handle_t device) {
  SPDLOG_TRACE("GPU OP APPENDED");
  if (callback_data->_phase == PTI_CB_PHASE_API_ENTER) {
    HandleAppendEnter(scope_collection_handle, callback_data, op_details, ctx, device);
    return;
  }
  if (callback_data->_phase == PTI_CB_PHASE_API_EXIT) {
    HandleAppendExit(scope_collection_handle, callback_data, op_details, ctx, device);
  }
}

inline void HandleKernelEvent(pti_scope_collection_handle_t scope_collection_handle,
                              pti_callback_gpu_op_data* callback_data,
                              pti_backend_ctx_t backend_context, pti_callback_domain domain) {
  SPDLOG_TRACE("In {}: {}", __func__, "Processing GPU operation appending or completion");

  auto* op_details = static_cast<pti_gpu_op_details*>(callback_data->_operation_details);
  if (op_details == nullptr) {
    SPDLOG_DEBUG("MetricsScope: Operation details are null. Skipping domain {}",
                 ptiCallbackDomainTypeToString(domain));
    return;
  }

  GpuOperationContext ctx = ExtractGpuOperationContext(callback_data, backend_context);
  LogGpuOperationContext(ctx);

  pti_device_handle_t callback_device = static_cast<pti_device_handle_t>(ctx.device);
  if (domain == PTI_CB_DOMAIN_DRIVER_GPU_OPERATION_COMPLETED) {
    HandleGpuOperationCompleted(scope_collection_handle, callback_data, ctx, callback_device);
  } else if (domain == PTI_CB_DOMAIN_DRIVER_GPU_OPERATION_APPENDED) {
    HandleGpuOperationAppended(scope_collection_handle, callback_data, op_details, ctx,
                               static_cast<pti_device_handle_t>(ctx.device));
  }
}

#endif  // SRC_API_PTI_METRICS_SCOPE_HELPER_H_
