//==============================================================
// Copyright (C) Intel Corporation
//
// SPDX-License-Identifier: MIT
// =============================================================

#include "pti/pti_pc_sampling.h"

#include <exception>

#include "pc_sampling/pti_pc_sampling_collector.h"
#include "pc_sampling/pti_pc_sampling_internal.h"
#include "pti/pti_metrics.h"

namespace {

// Exceptions must not cross the C API boundary; call only from a catch handler.
pti_result HandleApiException([[maybe_unused]] const char* function) {
  try {
    throw;
  } catch ([[maybe_unused]] const std::exception& e) {
    SPDLOG_ERROR("{}: caught exception: {}", function, e.what());
  } catch (...) {
    SPDLOG_ERROR("{}: caught unknown exception", function);
  }
  return PTI_ERROR_INTERNAL;
}

}  // namespace

pti_result ptiPcSamplingEnable(pti_pc_sampling_handle_t* handle) try {
  return pti::pc_sampling::PtiPcSamplingHandleStorage::Instance().Create(handle);
} catch (...) {
  return HandleApiException(__FUNCTION__);
}

pti_result ptiPcSamplingConfigure(pti_pc_sampling_handle_t handle,
                                  const pti_device_handle_t* devices, size_t device_count,
                                  uint32_t sampling_period_ns) try {
  const pti_result handle_status = pti::pc_sampling::ValidateHandle(handle);
  if (handle_status != PTI_SUCCESS) {
    return handle_status;
  }

  if (handle->state_ != pti::pc_sampling::PcSamplingState::kEnabled) {
    SPDLOG_ERROR(
        "{}: cannot configure PC sampling because handle is not in the initial state for "
        "configuration, "
        "current state is {}",
        __FUNCTION__, pti::pc_sampling::PcSamplingStateToString(handle->state_));
    return PTI_ERROR_PC_SAMPLING_ALREADY_CONFIGURED;
  }

  return pti::pc_sampling::ApplyConfiguration(handle, devices, device_count, sampling_period_ns);
} catch (...) {
  return HandleApiException(__FUNCTION__);
}

pti_result ptiPcSamplingQueryCollectionBufferSize(pti_pc_sampling_handle_t handle,
                                                  size_t* buffer_size) try {
  const pti_result handle_status = pti::pc_sampling::ValidateHandle(handle);
  if (handle_status != PTI_SUCCESS) {
    return handle_status;
  }

  if (buffer_size == nullptr) {
    SPDLOG_ERROR("{}: buffer_size output pointer is null", __FUNCTION__);
    return PTI_ERROR_BAD_ARGUMENT;
  }

  *buffer_size = pti::pc_sampling::GetCollectionBufferSize(handle);
  return PTI_SUCCESS;
} catch (...) {
  return HandleApiException(__FUNCTION__);
}

pti_result ptiPcSamplingSetCollectionBufferSize(pti_pc_sampling_handle_t handle,
                                                size_t buffer_size) try {
  const pti_result startable_status = pti::pc_sampling::ValidateStartableHandle(handle);
  if (startable_status != PTI_SUCCESS) {
    return startable_status;
  }

  if (!pti::pc_sampling::IsValidCollectionBufferSize(buffer_size)) {
    SPDLOG_ERROR("{}: invalid buffer size {}; expected a multiple of {} bytes in [{}, {}]",
                 __FUNCTION__, buffer_size, pti::pc_sampling::kEuStallSamplingRawReportSize,
                 pti::pc_sampling::kMinCollectionBufferSize,
                 pti::pc_sampling::kMaxCollectionBufferSize);
    return PTI_ERROR_BAD_ARGUMENT;
  }

  const std::optional<size_t> environment_size =
      pti::pc_sampling::GetEnvironmentCollectionBufferSize();
  if (environment_size.has_value()) {
    SPDLOG_WARN("{}: ignoring requested buffer size {}; {} overrides it with {}", __FUNCTION__,
                buffer_size, pti::pc_sampling::kCollectionBufferSizeEnv, *environment_size);
    return PTI_WARN_PC_SAMPLING_BUFFER_SIZE_OVERRIDDEN_BY_ENV;
  }

  handle->collection_buffer_size_ = buffer_size;
  return PTI_SUCCESS;
} catch (...) {
  return HandleApiException(__FUNCTION__);
}

namespace {

// Starts collection on a handle that already carries a resolved configuration.
pti_result StartConfiguredCollection(pti_pc_sampling_handle_t handle) {
  pti::pc_sampling::ClearProfiledDeviceData(handle);

  pti_device_handle_t profiling_device = nullptr;
  const pti_result configured_device_status =
      pti::pc_sampling::GetConfiguredDevice(handle, &profiling_device);
  if (configured_device_status != PTI_SUCCESS) {
    return configured_device_status;
  }

  ze_driver_handle_t driver =
      pti::pc_sampling::PtiPcSamplingHandleStorage::Instance().GetDriver(profiling_device);
  zet_metric_group_handle_t metric_group =
      pti::pc_sampling::PtiPcSamplingHandleStorage::Instance().GetMetricGroup(profiling_device);
  if (driver == nullptr || metric_group == nullptr) {
    SPDLOG_ERROR("{}: configured device {} is missing PC sampling configuration", __FUNCTION__,
                 static_cast<const void*>(profiling_device));
    return PTI_ERROR_INTERNAL;
  }

  const size_t collection_buffer_size = pti::pc_sampling::GetCollectionBufferSize(handle);
  handle->collector.reset(new (std::nothrow) pti::pc_sampling::PtiPcSamplingDataCollector(
      profiling_device, driver, metric_group, handle->collected_raw_data_, handle->samples_dropped_,
      collection_buffer_size));
  if (handle->collector == nullptr) {
    SPDLOG_ERROR("{}: collector creation returned null", __FUNCTION__);
    return PTI_ERROR_INTERNAL;
  }

  handle->collected_metric_group_ = metric_group;

  const pti_result start_status = handle->collector->Start(handle->sampling_period_ns_);
  if (start_status != PTI_SUCCESS) {
    pti::pc_sampling::ClearProfiledDeviceData(handle);
    return start_status;
  }

  handle->started_collection_buffer_size_ = collection_buffer_size;
  handle->state_ = pti::pc_sampling::PcSamplingState::kStarted;
  return PTI_SUCCESS;
}

}  // namespace

pti_result ptiPcSamplingStartCollection(pti_pc_sampling_handle_t handle) try {
  const pti_result startable_status = pti::pc_sampling::ValidateStartableHandle(handle);
  if (startable_status != PTI_SUCCESS) {
    return startable_status;
  }

  // Configuration is optional: apply the default one when the caller skipped
  // ptiPcSamplingConfigure.
  const bool applied_default_configuration =
      handle->state_ == pti::pc_sampling::PcSamplingState::kEnabled;
  if (applied_default_configuration) {
    SPDLOG_INFO(
        "{}: PC sampling was not configured explicitly, applying the default configuration "
        "(PTI selected device, sampling period {} ns)",
        __FUNCTION__, pti::pc_sampling::kDefaultSamplingPeriodNs);
    const pti_result default_configure_status = pti::pc_sampling::ApplyConfiguration(
        handle, /*devices=*/nullptr, /*device_count=*/0, /*sampling_period_ns=*/0);
    if (default_configure_status != PTI_SUCCESS) {
      return default_configure_status;
    }
  }

  pti_result start_status = PTI_ERROR_INTERNAL;
  try {
    start_status = StartConfiguredCollection(handle);
  } catch (...) {
    pti::pc_sampling::ClearProfiledDeviceData(handle);
    start_status = HandleApiException(__FUNCTION__);
  }
  if (start_status != PTI_SUCCESS && applied_default_configuration) {
    // Leave the handle as the caller found it, so an explicit ptiPcSamplingConfigure
    // is still accepted after a failed implicitly configured start.
    SPDLOG_WARN(
        "{}: failed to start collection on the default configuration, reverting handle to "
        "unconfigured state. Check suitable default configuration for the device.",
        __FUNCTION__);
    handle->configured_devices_.clear();
    handle->sampling_period_ns_ = pti::pc_sampling::kDefaultSamplingPeriodNs;
    handle->state_ = pti::pc_sampling::PcSamplingState::kEnabled;
  }

  return start_status;
} catch (...) {
  return HandleApiException(__FUNCTION__);
}

pti_result ptiPcSamplingStopCollection(pti_pc_sampling_handle_t handle) try {
  const pti_result handle_status = pti::pc_sampling::ValidateHandle(handle);
  if (handle_status != PTI_SUCCESS) {
    return handle_status;
  }

  if (handle->state_ == pti::pc_sampling::PcSamplingState::kStopped) {
    SPDLOG_ERROR("{}: PC sampling is already stopped", __FUNCTION__);
    return PTI_ERROR_PC_SAMPLING_ALREADY_STOPPED;
  }

  if (handle->state_ != pti::pc_sampling::PcSamplingState::kStarted) {
    SPDLOG_ERROR("{}: cannot stop PC sampling on not running collection, current state is {}",
                 __FUNCTION__, pti::pc_sampling::PcSamplingStateToString(handle->state_));
    return PTI_ERROR_PC_SAMPLING_NOT_STARTED;
  }

  if (handle->collector == nullptr) {
    SPDLOG_ERROR("{}: collector is missing while collection is running", __FUNCTION__);
    return PTI_ERROR_INTERNAL;
  }

  const pti_result stop_status = handle->collector->Stop();
  if (handle->collector->IsStopped()) {
    handle->collector.reset();
    handle->state_ = pti::pc_sampling::PcSamplingState::kStopped;
  }

  return stop_status;
} catch (...) {
  return HandleApiException(__FUNCTION__);
}

pti_result ptiPcSamplingGetStallReasons(pti_pc_sampling_handle_t handle,
                                        pti_pc_sampling_stall_reason_info_t* reasons,
                                        size_t* reason_count) try {
  const pti_result handle_status = pti::pc_sampling::ValidateHandle(handle);
  if (handle_status != PTI_SUCCESS) {
    return handle_status;
  }

  if (reason_count == nullptr) {
    SPDLOG_ERROR("{}: reason_count output pointer is null", __FUNCTION__);
    return PTI_ERROR_BAD_ARGUMENT;
  }

  const pti_result stall_reasons_status = pti::pc_sampling::EnsureStallReasons(handle);
  if (stall_reasons_status != PTI_SUCCESS) {
    return stall_reasons_status;
  }

  const size_t total_reasons = handle->stall_reasons_.size();

  if (reasons == nullptr) {
    *reason_count = total_reasons;
    return PTI_SUCCESS;
  }

  if (*reason_count > total_reasons) {
    SPDLOG_WARN(
        "{}: provided reasons buffer holds {} entries but only {} stall reasons exist; "
        "the required count will be returned without populating the output buffer",
        __FUNCTION__, *reason_count, total_reasons);
    *reason_count = total_reasons;
    return PTI_SUCCESS;
  }

  const size_t entries_to_copy = (std::min)(*reason_count, total_reasons);
  *reason_count = entries_to_copy;
  for (size_t i = 0; i < entries_to_copy; ++i) {
    reasons[i]._name = handle->stall_reasons_[i].first;
    reasons[i]._description = handle->stall_reasons_[i].second;
  }

  return PTI_SUCCESS;
} catch (...) {
  return HandleApiException(__FUNCTION__);
}

pti_result ptiPcSamplingGetProfiledDevices(pti_pc_sampling_handle_t handle,
                                           pti_device_handle_t* devices, size_t* device_count) try {
  const pti_result handle_status = pti::pc_sampling::ValidateHandle(handle);
  if (handle_status != PTI_SUCCESS) {
    return handle_status;
  }

  if (device_count == nullptr) {
    SPDLOG_ERROR("{}: device_count output pointer is null", __FUNCTION__);
    return PTI_ERROR_BAD_ARGUMENT;
  }

  if (handle->state_ != pti::pc_sampling::PcSamplingState::kStopped) {
    SPDLOG_ERROR("{}: profiled devices can be queried only after collection is stopped",
                 __FUNCTION__);
    return PTI_ERROR_PC_SAMPLING_NOT_STOPPED;
  }

  return pti::pc_sampling::FillProfiledDevices(handle, devices, device_count);
} catch (...) {
  return HandleApiException(__FUNCTION__);
}

pti_result ptiPcSamplingGetObservedKernelHandles(pti_pc_sampling_handle_t handle,
                                                 pti_device_handle_t device,
                                                 uint64_t* kernel_handles,
                                                 size_t* kernel_count) try {
  const pti_result handle_status = pti::pc_sampling::ValidateStoppedCollectionHandle(handle);
  if (handle_status != PTI_SUCCESS) {
    return handle_status;
  }

  if (kernel_count == nullptr) {
    SPDLOG_ERROR("{}: kernel_count output pointer is null", __FUNCTION__);
    return PTI_ERROR_BAD_ARGUMENT;
  }

  const pti_result device_status =
      pti::pc_sampling::ValidateConfiguredProfiledDevice(handle, device);
  if (device_status != PTI_SUCCESS) {
    return device_status;
  }

  const pti_result aggregate_status = pti::pc_sampling::EnsureAggregatedResults(handle);
  if (aggregate_status != PTI_SUCCESS) {
    return aggregate_status;
  }

  return pti::pc_sampling::FillObservedKernelHandles(handle, kernel_handles, kernel_count);
} catch (...) {
  return HandleApiException(__FUNCTION__);
}

pti_result ptiPcSamplingGetObservedKernelInfo(pti_pc_sampling_handle_t handle,
                                              pti_device_handle_t device, uint64_t kernel_handle,
                                              pti_pc_sampling_kernel_info_t* kernel_info) try {
  const pti_result handle_status = pti::pc_sampling::ValidateStoppedCollectionHandle(handle);
  if (handle_status != PTI_SUCCESS) {
    return handle_status;
  }

  if (kernel_info == nullptr || kernel_info->_struct_size < sizeof(pti_pc_sampling_kernel_info_t)) {
    SPDLOG_ERROR("{}: kernel_info output is invalid", __FUNCTION__);
    return PTI_ERROR_BAD_ARGUMENT;
  }

  const pti_result device_status =
      pti::pc_sampling::ValidateConfiguredProfiledDevice(handle, device);
  if (device_status != PTI_SUCCESS) {
    return device_status;
  }

  const pti_result aggregate_status = pti::pc_sampling::EnsureAggregatedResults(handle);
  if (aggregate_status != PTI_SUCCESS) {
    return aggregate_status;
  }

  return pti::pc_sampling::FillObservedKernelInfo(device, handle, kernel_handle, kernel_info);
} catch (...) {
  return HandleApiException(__FUNCTION__);
}

pti_result ptiPcSamplingGetSamplesPerInstruction(pti_pc_sampling_handle_t handle,
                                                 pti_device_handle_t device, uint64_t kernel_handle,
                                                 pti_pc_sampling_instruction_t* instruction_buffer,
                                                 size_t instruction_buffer_count,
                                                 uint64_t* samples_buffer,
                                                 size_t samples_buffer_count) try {
  const pti_result handle_status = pti::pc_sampling::ValidateStoppedCollectionHandle(handle);
  if (handle_status != PTI_SUCCESS) {
    return handle_status;
  }

  if (instruction_buffer == nullptr || samples_buffer == nullptr) {
    SPDLOG_ERROR("{}: instruction_buffer or samples_buffer is null", __FUNCTION__);
    return PTI_ERROR_BAD_ARGUMENT;
  }

  const pti_result device_status =
      pti::pc_sampling::ValidateConfiguredProfiledDevice(handle, device);
  if (device_status != PTI_SUCCESS) {
    return device_status;
  }

  const pti_result aggregate_status = pti::pc_sampling::EnsureAggregatedResults(handle);
  if (aggregate_status != PTI_SUCCESS) {
    return aggregate_status;
  }

  return pti::pc_sampling::FillSamplesPerInstruction(handle, kernel_handle, instruction_buffer,
                                                     instruction_buffer_count, samples_buffer,
                                                     samples_buffer_count);
} catch (...) {
  return HandleApiException(__FUNCTION__);
}

pti_result ptiPcSamplingGetDeviceStatus(pti_pc_sampling_handle_t handle, pti_device_handle_t device,
                                        pti_pc_sampling_device_status_t* device_status) try {
  const pti_result handle_status = pti::pc_sampling::ValidateStoppedCollectionHandle(handle);
  if (handle_status != PTI_SUCCESS) {
    return handle_status;
  }

  const size_t expected_struct_size = sizeof(pti_pc_sampling_device_status_t);
  if (device == nullptr || device_status == nullptr ||
      device_status->_struct_size != expected_struct_size) {
    SPDLOG_ERROR("{}: device status output is invalid", __FUNCTION__);
    return PTI_ERROR_BAD_ARGUMENT;
  }

  const pti_result aggregate_status = pti::pc_sampling::EnsureAggregatedResults(handle);
  if (aggregate_status != PTI_SUCCESS) {
    return aggregate_status;
  }

  const pti_pc_sampling_device_status_t& device_data = handle->device_aggregate_.status;
  if (device_data._device != device) {
    SPDLOG_ERROR("{}: device does not match the profiled PC sampling device", __FUNCTION__);
    return PTI_ERROR_BAD_ARGUMENT;
  }

  *device_status = device_data;
  return PTI_SUCCESS;
} catch (...) {
  return HandleApiException(__FUNCTION__);
}

pti_result ptiPcSamplingDisable(pti_pc_sampling_handle_t handle) try {
  pti_result handle_status = pti::pc_sampling::ValidateHandle(handle);
  if (handle_status != PTI_SUCCESS) {
    return handle_status;
  }

  if (handle->state_ != pti::pc_sampling::PcSamplingState::kStopped) {
    SPDLOG_WARN("{}: destroying PC sampling handle while collection state is {}", __FUNCTION__,
                pti::pc_sampling::PcSamplingStateToString(handle->state_));
    // Attempt to stop collection if it's still running before destroying handle
    if (handle->state_ == pti::pc_sampling::PcSamplingState::kStarted) {
      handle_status = ptiPcSamplingStopCollection(handle);
      if (handle_status != PTI_SUCCESS && handle_status != PTI_WARN_PC_SAMPLING_NO_DATA_COLLECTED) {
        SPDLOG_WARN("{}: failed to stop collection before destroying handle, status: {:#x}",
                    __FUNCTION__, static_cast<uint32_t>(handle_status));
      }
    }
  }

  pti::pc_sampling::ClearProfiledDeviceData(handle);

  pti_result destroy_result =
      pti::pc_sampling::PtiPcSamplingHandleStorage::Instance().Destroy(handle);

  // Release this handle's metrics reference. The reference count in MetricStateManager
  // decides whether the driver actually disables metrics.
  pti_result disable_status = ptiMetricsDisable(nullptr);
  if (disable_status != PTI_SUCCESS) {
    SPDLOG_WARN("{}: Failed to disable metrics: {}", __FUNCTION__,
                ptiResultTypeToString(disable_status));
  }

  return destroy_result;
} catch (...) {
  return HandleApiException(__FUNCTION__);
}
