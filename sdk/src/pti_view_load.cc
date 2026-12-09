//==============================================================
// Copyright (C) Intel Corporation
//
// SPDX-License-Identifier: MIT
// =============================================================

#include <spdlog/cfg/env.h>
#include <spdlog/sinks/stdout_color_sinks.h>
#include <spdlog/spdlog.h>

#include <mutex>

#include "pti/pti.h"
#include "pti/pti_metrics.h"
#include "pti/pti_metrics_scope.h"
#include "pti/pti_pc_sampling.h"
#include "pti/pti_view.h"
#include "pti_lib_handler.h"

#if defined(PTI_CCL_ITT_COMPILE)
#include "itt/itt_adapter.h"

// The caller has already initialized PtiLibHandler. Keep communication view
// changes and their adapter updates ordered without holding the cache mutex
// across a core call. See the ITT/PTI design comment in itt/itt_adapter.cc.
static pti_result SetCommunicationViewEnabled(decltype(&ptiViewEnable) set_core_view,
                                              bool enabled) {
  static std::mutex control_mutex;
  std::lock_guard<std::mutex> lock(control_mutex);
  const auto result = set_core_view(PTI_VIEW_COMMUNICATION);
  if (result == PTI_SUCCESS) {
    SetIttCollectionStateAdapter(enabled);
  }
  return result;
}
#endif  // PTI_CCL_ITT_COMPILE

static constexpr const char* const kInvalidString = "INVALID";

pti_result ptiViewEnable(pti_view_kind view_kind) {
  try {
    if (!pti::PtiLibHandler::Instance().ViewAvailable()) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }

    if (!pti::PtiLibHandler::Instance().ptiViewEnable_) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }

#if defined(PTI_CCL_ITT_COMPILE)
    if (view_kind == PTI_VIEW_COMMUNICATION) {
      return SetCommunicationViewEnabled(pti::PtiLibHandler::Instance().ptiViewEnable_, true);
    }
#endif  // PTI_CCL_ITT_COMPILE
    return pti::PtiLibHandler::Instance().ptiViewEnable_(view_kind);
  } catch (...) {
    return pti_result::PTI_ERROR_INTERNAL;
  }
}

pti_result ptiViewDisable(pti_view_kind view_kind) {
  try {
    if (!pti::PtiLibHandler::Instance().ViewAvailable()) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }

    if (!pti::PtiLibHandler::Instance().ptiViewDisable_) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }

#if defined(PTI_CCL_ITT_COMPILE)
    if (view_kind == PTI_VIEW_COMMUNICATION) {
      return SetCommunicationViewEnabled(pti::PtiLibHandler::Instance().ptiViewDisable_, false);
    }
#endif  // PTI_CCL_ITT_COMPILE
    return pti::PtiLibHandler::Instance().ptiViewDisable_(view_kind);
  } catch (...) {
    return pti_result::PTI_ERROR_INTERNAL;
  }
}

pti_result ptiViewGPULocalAvailable() {
  try {
    if (!pti::PtiLibHandler::Instance().ViewAvailable()) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }

    if (!pti::PtiLibHandler::Instance().ptiViewGPULocalAvailable_) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }

    return pti::PtiLibHandler::Instance().ptiViewGPULocalAvailable_();
  } catch (...) {
    return pti_result::PTI_ERROR_INTERNAL;
  }
}

const char* ptiViewOverheadKindToString(pti_view_overhead_kind type) {
  try {
    if (!pti::PtiLibHandler::Instance().ViewAvailable()) {
      return kInvalidString;
    }

    if (!pti::PtiLibHandler::Instance().ptiViewOverheadKindToString_) {
      return kInvalidString;
    }

    return pti::PtiLibHandler::Instance().ptiViewOverheadKindToString_(type);
  } catch (...) {
    return kInvalidString;
  }
}
const char* ptiViewMemoryTypeToString(pti_view_memory_type type) {
  try {
    if (!pti::PtiLibHandler::Instance().ViewAvailable()) {
      return kInvalidString;
    }

    if (!pti::PtiLibHandler::Instance().ptiViewMemoryTypeToString_) {
      return kInvalidString;
    }

    return pti::PtiLibHandler::Instance().ptiViewMemoryTypeToString_(type);
  } catch (...) {
    return kInvalidString;
  }
}

const char* ptiViewMemcpyTypeToString(pti_view_memcpy_type type) {
  try {
    if (!pti::PtiLibHandler::Instance().ViewAvailable()) {
      return kInvalidString;
    }

    if (!pti::PtiLibHandler::Instance().ptiViewMemcpyTypeToString_) {
      return kInvalidString;
    }

    return pti::PtiLibHandler::Instance().ptiViewMemcpyTypeToString_(type);
  } catch (...) {
    return kInvalidString;
  }
}

pti_result ptiViewSetCallbacks(pti_fptr_buffer_requested fptr_bufferRequested,
                               pti_fptr_buffer_completed fptr_bufferCompleted) {
  try {
    if (!pti::PtiLibHandler::Instance().ViewAvailable()) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }

    if (!pti::PtiLibHandler::Instance().ptiViewSetCallbacks_) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }

    return pti::PtiLibHandler::Instance().ptiViewSetCallbacks_(fptr_bufferRequested,
                                                               fptr_bufferCompleted);
  } catch (...) {
    return pti_result::PTI_ERROR_INTERNAL;
  }
}

pti_result ptiViewGetNextRecord(uint8_t* buffer, size_t valid_bytes,
                                pti_view_record_base** record) {
  try {
    if (!pti::PtiLibHandler::Instance().ViewAvailable()) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }

    if (!pti::PtiLibHandler::Instance().ptiViewGetNextRecord_) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }

    return pti::PtiLibHandler::Instance().ptiViewGetNextRecord_(buffer, valid_bytes, record);
  } catch (...) {
    return pti_result::PTI_ERROR_INTERNAL;
  }
}

pti_result ptiFlushAllViews() {
  try {
    if (!pti::PtiLibHandler::Instance().ViewAvailable()) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }

    if (!pti::PtiLibHandler::Instance().ptiFlushAllViews_) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }

    return pti::PtiLibHandler::Instance().ptiFlushAllViews_();
  } catch (...) {
    return pti_result::PTI_ERROR_INTERNAL;
  }
}

pti_result ptiViewPushExternalCorrelationId(pti_view_external_kind external_kind,
                                            uint64_t external_id) {
  try {
    if (!pti::PtiLibHandler::Instance().ViewAvailable()) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }

    if (!pti::PtiLibHandler::Instance().ptiViewPushExternalCorrelationId_) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }

    return pti::PtiLibHandler::Instance().ptiViewPushExternalCorrelationId_(external_kind,
                                                                            external_id);
  } catch (...) {
    return pti_result::PTI_ERROR_INTERNAL;
  }
}

pti_result ptiViewPopExternalCorrelationId(pti_view_external_kind external_kind,
                                           uint64_t* p_external_id) {
  try {
    if (!pti::PtiLibHandler::Instance().ViewAvailable()) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }

    if (!pti::PtiLibHandler::Instance().ptiViewPopExternalCorrelationId_) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }

    return pti::PtiLibHandler::Instance().ptiViewPopExternalCorrelationId_(external_kind,
                                                                           p_external_id);
  } catch (...) {
    return pti_result::PTI_ERROR_INTERNAL;
  }
}

uint64_t ptiViewGetTimestamp() {
  try {
    if (!pti::PtiLibHandler::Instance().ViewAvailable()) {
      return 0;
    }

    if (!pti::PtiLibHandler::Instance().ptiViewGetTimestamp_) {
      return 0;
    }

    return pti::PtiLibHandler::Instance().ptiViewGetTimestamp_();
  } catch (...) {
    return pti_result::PTI_ERROR_INTERNAL;
  }
}

pti_result ptiViewSetTimestampCallback(pti_fptr_get_timestamp fptr_timestampRequested) {
  try {
    if (!pti::PtiLibHandler::Instance().ViewAvailable()) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }

    if (!pti::PtiLibHandler::Instance().ptiViewSetTimestampCallback_) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }

    return pti::PtiLibHandler::Instance().ptiViewSetTimestampCallback_(fptr_timestampRequested);
  } catch (...) {
    return pti_result::PTI_ERROR_INTERNAL;
  }
}

pti_result ptiViewGetApiIdName(pti_api_group_id type, uint32_t unique_id, const char** name) {
  try {
    if (!pti::PtiLibHandler::Instance().ViewAvailable()) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }

    if (!pti::PtiLibHandler::Instance().ptiViewGetApiIdName_) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }

    return pti::PtiLibHandler::Instance().ptiViewGetApiIdName_(type, unique_id, name);
  } catch (...) {
    return pti_result::PTI_ERROR_INTERNAL;
  }
}

pti_result ptiViewEnableDriverApi(uint32_t enable, pti_api_group_id type, uint32_t api_id) {
  try {
    if (!pti::PtiLibHandler::Instance().ViewAvailable()) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }

    if (!pti::PtiLibHandler::Instance().ptiViewEnableDriverApi_) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }

    return pti::PtiLibHandler::Instance().ptiViewEnableDriverApi_(enable, type, api_id);
  } catch (...) {
    return pti_result::PTI_ERROR_INTERNAL;
  }
}

pti_result ptiViewEnableRuntimeApi(uint32_t enable, pti_api_group_id type, uint32_t api_id) {
  try {
    if (!pti::PtiLibHandler::Instance().ViewAvailable()) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }

    if (!pti::PtiLibHandler::Instance().ptiViewEnableRuntimeApi_) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }

    return pti::PtiLibHandler::Instance().ptiViewEnableRuntimeApi_(enable, type, api_id);
  } catch (...) {
    return pti_result::PTI_ERROR_INTERNAL;
  }
}

pti_result ptiViewEnableDriverApiClass(uint32_t enable, pti_api_class api_class,
                                       pti_api_group_id group) {
  try {
    if (!pti::PtiLibHandler::Instance().ViewAvailable()) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }

    if (!pti::PtiLibHandler::Instance().ptiViewEnableDriverApiClass_) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }

    return pti::PtiLibHandler::Instance().ptiViewEnableDriverApiClass_(enable, api_class, group);
  } catch (...) {
    return pti_result::PTI_ERROR_INTERNAL;
  }
}
pti_result ptiViewEnableRuntimeApiClass(uint32_t enable, pti_api_class api_class,
                                        pti_api_group_id group) {
  try {
    if (!pti::PtiLibHandler::Instance().ViewAvailable()) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }

    if (!pti::PtiLibHandler::Instance().ptiViewEnableRuntimeApiClass_) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }

    return pti::PtiLibHandler::Instance().ptiViewEnableRuntimeApiClass_(enable, api_class, group);
  } catch (...) {
    return pti_result::PTI_ERROR_INTERNAL;
  }
}

pti_result ptiViewSetApiReportDepth(uint32_t depth) {
  try {
    if (!pti::PtiLibHandler::Instance().ViewAvailable() ||
        !pti::PtiLibHandler::Instance().ptiViewSetApiReportDepth_) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }
    return pti::PtiLibHandler::Instance().ptiViewSetApiReportDepth_(depth);
  } catch (...) {
    return pti_result::PTI_ERROR_INTERNAL;
  }
}

pti_result ptiViewGetApiReportDepth(uint32_t* depth) {
  try {
    // The same result for nullptr with every library version; on an error *depth is not changed
    if (depth == nullptr) {
      return pti_result::PTI_ERROR_BAD_ARGUMENT;
    }
    if (!pti::PtiLibHandler::Instance().ViewAvailable() ||
        !pti::PtiLibHandler::Instance().ptiViewGetApiReportDepth_) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }
    return pti::PtiLibHandler::Instance().ptiViewGetApiReportDepth_(depth);
  } catch (...) {
    return pti_result::PTI_ERROR_INTERNAL;
  }
}

// Metrics functions
pti_result ptiMetricsGetDevices(pti_device_properties_t* devices, uint32_t* device_count) {
  try {
    if (!pti::PtiLibHandler::Instance().ViewAvailable()) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }

    if (!pti::PtiLibHandler::Instance().ptiMetricsGetDevices_) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }

    return pti::PtiLibHandler::Instance().ptiMetricsGetDevices_(devices, device_count);
  } catch (...) {
    return pti_result::PTI_ERROR_INTERNAL;
  }
}

pti_result ptiMetricsEnable(pti_device_handle_t device) {
  try {
    if (!pti::PtiLibHandler::Instance().ViewAvailable()) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }

    if (!pti::PtiLibHandler::Instance().ptiMetricsEnable_) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }

    return pti::PtiLibHandler::Instance().ptiMetricsEnable_(device);
  } catch (...) {
    return pti_result::PTI_ERROR_INTERNAL;
  }
}

pti_result ptiMetricsDisable(pti_device_handle_t device) {
  try {
    if (!pti::PtiLibHandler::Instance().ViewAvailable()) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }

    if (!pti::PtiLibHandler::Instance().ptiMetricsDisable_) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }

    return pti::PtiLibHandler::Instance().ptiMetricsDisable_(device);
  } catch (...) {
    return pti_result::PTI_ERROR_INTERNAL;
  }
}

pti_result ptiMetricsGetMetricGroups(pti_device_handle_t device_handle,
                                     pti_metrics_group_properties_t* metrics_groups,
                                     uint32_t* metrics_group_count) {
  try {
    if (!pti::PtiLibHandler::Instance().ViewAvailable()) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }

    if (!pti::PtiLibHandler::Instance().ptiMetricsGetMetricGroups_) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }

    return pti::PtiLibHandler::Instance().ptiMetricsGetMetricGroups_(device_handle, metrics_groups,
                                                                     metrics_group_count);
  } catch (...) {
    return pti_result::PTI_ERROR_INTERNAL;
  }
}

pti_result ptiMetricsGetMetricsProperties(pti_metrics_group_handle_t metrics_group_handle,
                                          pti_metric_properties_t* metrics) {
  try {
    if (!pti::PtiLibHandler::Instance().ViewAvailable()) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }

    if (!pti::PtiLibHandler::Instance().ptiMetricsGetMetricsProperties_) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }

    return pti::PtiLibHandler::Instance().ptiMetricsGetMetricsProperties_(metrics_group_handle,
                                                                          metrics);
  } catch (...) {
    return pti_result::PTI_ERROR_INTERNAL;
  }
}

pti_result ptiMetricsConfigureCollection(
    pti_device_handle_t device_handle, pti_metrics_group_collection_params_t* metric_config_params,
    uint32_t metrics_group_count) {
  try {
    if (!pti::PtiLibHandler::Instance().ViewAvailable()) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }

    if (!pti::PtiLibHandler::Instance().ptiMetricsConfigureCollection_) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }

    return pti::PtiLibHandler::Instance().ptiMetricsConfigureCollection_(
        device_handle, metric_config_params, metrics_group_count);
  } catch (...) {
    return pti_result::PTI_ERROR_INTERNAL;
  }
}

pti_result ptiMetricsStartCollection(pti_device_handle_t device_handle) {
  try {
    if (!pti::PtiLibHandler::Instance().ViewAvailable()) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }

    if (!pti::PtiLibHandler::Instance().ptiMetricsStartCollection_) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }

    return pti::PtiLibHandler::Instance().ptiMetricsStartCollection_(device_handle);
  } catch (...) {
    return pti_result::PTI_ERROR_INTERNAL;
  }
}

pti_result ptiMetricsStartCollectionPaused(pti_device_handle_t device_handle) {
  try {
    if (!pti::PtiLibHandler::Instance().ViewAvailable()) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }

    if (!pti::PtiLibHandler::Instance().ptiMetricsStartCollectionPaused_) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }

    return pti::PtiLibHandler::Instance().ptiMetricsStartCollectionPaused_(device_handle);
  } catch (...) {
    return pti_result::PTI_ERROR_INTERNAL;
  }
}

pti_result ptiMetricsPauseCollection(pti_device_handle_t device_handle) {
  try {
    if (!pti::PtiLibHandler::Instance().ViewAvailable()) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }

    if (!pti::PtiLibHandler::Instance().ptiMetricsPauseCollection_) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }

    return pti::PtiLibHandler::Instance().ptiMetricsPauseCollection_(device_handle);
  } catch (...) {
    return pti_result::PTI_ERROR_INTERNAL;
  }
}

pti_result ptiMetricsResumeCollection(pti_device_handle_t device_handle) {
  try {
    if (!pti::PtiLibHandler::Instance().ViewAvailable()) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }

    if (!pti::PtiLibHandler::Instance().ptiMetricsResumeCollection_) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }

    return pti::PtiLibHandler::Instance().ptiMetricsResumeCollection_(device_handle);
  } catch (...) {
    return pti_result::PTI_ERROR_INTERNAL;
  }
}

pti_result ptiMetricsStopCollection(pti_device_handle_t device_handle) {
  try {
    if (!pti::PtiLibHandler::Instance().ViewAvailable()) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }

    if (!pti::PtiLibHandler::Instance().ptiMetricsStopCollection_) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }

    return pti::PtiLibHandler::Instance().ptiMetricsStopCollection_(device_handle);
  } catch (...) {
    return pti_result::PTI_ERROR_INTERNAL;
  }
}

pti_result ptiMetricsGetCalculatedData(pti_device_handle_t device_handle,
                                       pti_metrics_group_handle_t metrics_group_handle,
                                       pti_value_t* metrics_values_buffer,
                                       uint32_t* metrics_values_count) {
  try {
    if (!pti::PtiLibHandler::Instance().ViewAvailable()) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }

    if (!pti::PtiLibHandler::Instance().ptiMetricsGetCalculatedData_) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }

    return pti::PtiLibHandler::Instance().ptiMetricsGetCalculatedData_(
        device_handle, metrics_group_handle, metrics_values_buffer, metrics_values_count);
  } catch (...) {
    return pti_result::PTI_ERROR_INTERNAL;
  }
}

// Metrics Scope functions
pti_result ptiMetricsScopeEnable(pti_scope_collection_handle_t* scope_collection_handle) {
  try {
    if (!pti::PtiLibHandler::Instance().ViewAvailable()) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }

    if (!pti::PtiLibHandler::Instance().ptiMetricsScopeEnable_) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }

    return pti::PtiLibHandler::Instance().ptiMetricsScopeEnable_(scope_collection_handle);
  } catch (...) {
    return pti_result::PTI_ERROR_INTERNAL;
  }
}

pti_result ptiMetricsScopeConfigure(pti_scope_collection_handle_t scope_collection_handle,
                                    pti_metrics_scope_mode_t collection_mode,
                                    pti_device_handle_t* devices_to_profile, uint32_t device_count,
                                    const char** metric_names, size_t metric_count) {
  try {
    if (!pti::PtiLibHandler::Instance().ViewAvailable()) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }

    if (!pti::PtiLibHandler::Instance().ptiMetricsScopeConfigure_) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }

    return pti::PtiLibHandler::Instance().ptiMetricsScopeConfigure_(
        scope_collection_handle, collection_mode, devices_to_profile, device_count, metric_names,
        metric_count);
  } catch (...) {
    return pti_result::PTI_ERROR_INTERNAL;
  }
}

pti_result ptiMetricsScopeStartCollection(pti_scope_collection_handle_t scope_collection_handle) {
  try {
    if (!pti::PtiLibHandler::Instance().ViewAvailable()) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }

    if (!pti::PtiLibHandler::Instance().ptiMetricsScopeStartCollection_) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }

    return pti::PtiLibHandler::Instance().ptiMetricsScopeStartCollection_(scope_collection_handle);
  } catch (...) {
    return pti_result::PTI_ERROR_INTERNAL;
  }
}

pti_result ptiMetricsScopeStopCollection(pti_scope_collection_handle_t scope_collection_handle) {
  try {
    if (!pti::PtiLibHandler::Instance().ViewAvailable()) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }

    if (!pti::PtiLibHandler::Instance().ptiMetricsScopeStopCollection_) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }

    return pti::PtiLibHandler::Instance().ptiMetricsScopeStopCollection_(scope_collection_handle);
  } catch (...) {
    return pti_result::PTI_ERROR_INTERNAL;
  }
}

pti_result ptiMetricsScopeDisable(pti_scope_collection_handle_t scope_collection_handle) {
  try {
    if (!pti::PtiLibHandler::Instance().ViewAvailable()) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }

    if (!pti::PtiLibHandler::Instance().ptiMetricsScopeDisable_) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }

    return pti::PtiLibHandler::Instance().ptiMetricsScopeDisable_(scope_collection_handle);
  } catch (...) {
    return pti_result::PTI_ERROR_INTERNAL;
  }
}

pti_result ptiMetricsScopeQueryCollectionBufferSize(
    pti_scope_collection_handle_t scope_collection_handle, size_t scopes_number,
    size_t* estimated_buffer_size) {
  try {
    if (!pti::PtiLibHandler::Instance().ViewAvailable()) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }

    if (!pti::PtiLibHandler::Instance().ptiMetricsScopeQueryCollectionBufferSize_) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }

    return pti::PtiLibHandler::Instance().ptiMetricsScopeQueryCollectionBufferSize_(
        scope_collection_handle, scopes_number, estimated_buffer_size);
  } catch (...) {
    return pti_result::PTI_ERROR_INTERNAL;
  }
}

pti_result ptiMetricsScopeSetCollectionBufferSize(
    pti_scope_collection_handle_t scope_collection_handle, size_t buffer_size) {
  try {
    if (!pti::PtiLibHandler::Instance().ViewAvailable()) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }

    if (!pti::PtiLibHandler::Instance().ptiMetricsScopeSetCollectionBufferSize_) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }

    return pti::PtiLibHandler::Instance().ptiMetricsScopeSetCollectionBufferSize_(
        scope_collection_handle, buffer_size);
  } catch (...) {
    return pti_result::PTI_ERROR_INTERNAL;
  }
}

pti_result ptiMetricsScopeGetCollectionBuffersCount(
    pti_scope_collection_handle_t scope_collection_handle, size_t* buffer_count) {
  try {
    if (!pti::PtiLibHandler::Instance().ViewAvailable()) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }

    if (!pti::PtiLibHandler::Instance().ptiMetricsScopeGetCollectionBuffersCount_) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }

    return pti::PtiLibHandler::Instance().ptiMetricsScopeGetCollectionBuffersCount_(
        scope_collection_handle, buffer_count);
  } catch (...) {
    return pti_result::PTI_ERROR_INTERNAL;
  }
}

pti_result ptiMetricsScopeGetCollectionBuffer(pti_scope_collection_handle_t scope_collection_handle,
                                              size_t buffer_index, void** buffer,
                                              size_t* buffer_size) {
  try {
    if (!pti::PtiLibHandler::Instance().ViewAvailable()) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }

    if (!pti::PtiLibHandler::Instance().ptiMetricsScopeGetCollectionBuffer_) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }

    return pti::PtiLibHandler::Instance().ptiMetricsScopeGetCollectionBuffer_(
        scope_collection_handle, buffer_index, buffer, buffer_size);
  } catch (...) {
    return pti_result::PTI_ERROR_INTERNAL;
  }
}

pti_result ptiMetricsScopeGetCollectionBufferProperties(
    pti_scope_collection_handle_t scope_collection_handle, void* collection_buffer,
    pti_metrics_scope_collection_buffer_properties_t* props) {
  try {
    if (!pti::PtiLibHandler::Instance().ViewAvailable()) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }

    if (!pti::PtiLibHandler::Instance().ptiMetricsScopeGetCollectionBufferProperties_) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }

    return pti::PtiLibHandler::Instance().ptiMetricsScopeGetCollectionBufferProperties_(
        scope_collection_handle, collection_buffer, props);
  } catch (...) {
    return pti_result::PTI_ERROR_INTERNAL;
  }
}

pti_result ptiMetricsScopeCalculateMetrics2(pti_scope_collection_handle_t scope_collection_handle,
                                            void* collection_buffer, void* metrics_buffer,
                                            size_t metrics_buffer_size, size_t* records_count,
                                            size_t* lost_records) {
  try {
    if (!pti::PtiLibHandler::Instance().ViewAvailable()) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }

    if (!pti::PtiLibHandler::Instance().ptiMetricsScopeCalculateMetrics2_) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }

    return pti::PtiLibHandler::Instance().ptiMetricsScopeCalculateMetrics2_(
        scope_collection_handle, collection_buffer, metrics_buffer, metrics_buffer_size,
        records_count, lost_records);
  } catch (...) {
    return pti_result::PTI_ERROR_INTERNAL;
  }
}

pti_result ptiMetricsScopeCalculateMetrics(pti_scope_collection_handle_t scope_collection_handle,
                                           void* collection_buffer, void* metrics_buffer,
                                           size_t metrics_buffer_size, size_t* records_count) {
  try {
    if (!pti::PtiLibHandler::Instance().ViewAvailable()) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }

    if (!pti::PtiLibHandler::Instance().ptiMetricsScopeCalculateMetrics_) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }

    return pti::PtiLibHandler::Instance().ptiMetricsScopeCalculateMetrics_(
        scope_collection_handle, collection_buffer, metrics_buffer, metrics_buffer_size,
        records_count);
  } catch (...) {
    return pti_result::PTI_ERROR_INTERNAL;
  }
}

pti_result ptiMetricsScopeQueryMetricsBufferSize(
    pti_scope_collection_handle_t scope_collection_handle, void* collection_buffer,
    size_t* required_metrics_buffer_size, size_t* records_count) {
  try {
    if (!pti::PtiLibHandler::Instance().ViewAvailable()) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }

    if (!pti::PtiLibHandler::Instance().ptiMetricsScopeQueryMetricsBufferSize_) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }

    return pti::PtiLibHandler::Instance().ptiMetricsScopeQueryMetricsBufferSize_(
        scope_collection_handle, collection_buffer, required_metrics_buffer_size, records_count);
  } catch (...) {
    return pti_result::PTI_ERROR_INTERNAL;
  }
}

pti_result ptiPcSamplingEnable(pti_pc_sampling_handle_t* handle) {
  try {
    if (!pti::PtiLibHandler::Instance().ViewAvailable()) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }

    if (!pti::PtiLibHandler::Instance().ptiPcSamplingEnable_) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }

    return pti::PtiLibHandler::Instance().ptiPcSamplingEnable_(handle);
  } catch (...) {
    return pti_result::PTI_ERROR_INTERNAL;
  }
}

pti_result ptiPcSamplingConfigure(pti_pc_sampling_handle_t handle,
                                  const pti_device_handle_t* devices, size_t device_count,
                                  uint32_t sampling_period_ns) {
  try {
    if (!pti::PtiLibHandler::Instance().ViewAvailable()) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }

    if (!pti::PtiLibHandler::Instance().ptiPcSamplingConfigure_) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }

    return pti::PtiLibHandler::Instance().ptiPcSamplingConfigure_(handle, devices, device_count,
                                                                  sampling_period_ns);
  } catch (...) {
    return pti_result::PTI_ERROR_INTERNAL;
  }
}

pti_result ptiPcSamplingQueryCollectionBufferSize(pti_pc_sampling_handle_t handle,
                                                  size_t* buffer_size) {
  try {
    if (!pti::PtiLibHandler::Instance().ViewAvailable()) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }

    if (!pti::PtiLibHandler::Instance().ptiPcSamplingQueryCollectionBufferSize_) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }

    return pti::PtiLibHandler::Instance().ptiPcSamplingQueryCollectionBufferSize_(handle,
                                                                                  buffer_size);
  } catch (...) {
    return pti_result::PTI_ERROR_INTERNAL;
  }
}

pti_result ptiPcSamplingSetCollectionBufferSize(pti_pc_sampling_handle_t handle,
                                                size_t buffer_size) {
  try {
    if (!pti::PtiLibHandler::Instance().ViewAvailable()) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }

    if (!pti::PtiLibHandler::Instance().ptiPcSamplingSetCollectionBufferSize_) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }

    return pti::PtiLibHandler::Instance().ptiPcSamplingSetCollectionBufferSize_(handle,
                                                                                buffer_size);
  } catch (...) {
    return pti_result::PTI_ERROR_INTERNAL;
  }
}

pti_result ptiPcSamplingStartCollection(pti_pc_sampling_handle_t handle) {
  try {
    if (!pti::PtiLibHandler::Instance().ViewAvailable()) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }

    if (!pti::PtiLibHandler::Instance().ptiPcSamplingStartCollection_) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }

    return pti::PtiLibHandler::Instance().ptiPcSamplingStartCollection_(handle);
  } catch (...) {
    return pti_result::PTI_ERROR_INTERNAL;
  }
}

pti_result ptiPcSamplingStopCollection(pti_pc_sampling_handle_t handle) {
  try {
    if (!pti::PtiLibHandler::Instance().ViewAvailable()) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }

    if (!pti::PtiLibHandler::Instance().ptiPcSamplingStopCollection_) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }

    return pti::PtiLibHandler::Instance().ptiPcSamplingStopCollection_(handle);
  } catch (...) {
    return pti_result::PTI_ERROR_INTERNAL;
  }
}

pti_result ptiPcSamplingGetStallReasons(pti_pc_sampling_handle_t handle,
                                        pti_pc_sampling_stall_reason_info_t* reasons,
                                        size_t* reason_count) {
  try {
    if (!pti::PtiLibHandler::Instance().ViewAvailable()) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }

    if (!pti::PtiLibHandler::Instance().ptiPcSamplingGetStallReasons_) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }

    return pti::PtiLibHandler::Instance().ptiPcSamplingGetStallReasons_(handle, reasons,
                                                                        reason_count);
  } catch (...) {
    return pti_result::PTI_ERROR_INTERNAL;
  }
}

pti_result ptiPcSamplingGetProfiledDevices(pti_pc_sampling_handle_t handle,
                                           pti_device_handle_t* devices, size_t* device_count) {
  try {
    if (!pti::PtiLibHandler::Instance().ViewAvailable()) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }

    if (!pti::PtiLibHandler::Instance().ptiPcSamplingGetProfiledDevices_) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }

    return pti::PtiLibHandler::Instance().ptiPcSamplingGetProfiledDevices_(handle, devices,
                                                                           device_count);
  } catch (...) {
    return pti_result::PTI_ERROR_INTERNAL;
  }
}

pti_result ptiPcSamplingGetObservedKernelHandles(pti_pc_sampling_handle_t handle,
                                                 pti_device_handle_t device,
                                                 uint64_t* kernel_handles, size_t* kernel_count) {
  try {
    if (!pti::PtiLibHandler::Instance().ViewAvailable()) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }

    if (!pti::PtiLibHandler::Instance().ptiPcSamplingGetObservedKernelHandles_) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }

    return pti::PtiLibHandler::Instance().ptiPcSamplingGetObservedKernelHandles_(
        handle, device, kernel_handles, kernel_count);
  } catch (...) {
    return pti_result::PTI_ERROR_INTERNAL;
  }
}

pti_result ptiPcSamplingGetObservedKernelInfo(pti_pc_sampling_handle_t handle,
                                              pti_device_handle_t device, uint64_t kernel_handle,
                                              pti_pc_sampling_kernel_info_t* kernel_info) {
  try {
    if (!pti::PtiLibHandler::Instance().ViewAvailable()) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }

    if (!pti::PtiLibHandler::Instance().ptiPcSamplingGetObservedKernelInfo_) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }

    return pti::PtiLibHandler::Instance().ptiPcSamplingGetObservedKernelInfo_(
        handle, device, kernel_handle, kernel_info);
  } catch (...) {
    return pti_result::PTI_ERROR_INTERNAL;
  }
}

pti_result ptiPcSamplingGetSamplesPerInstruction(pti_pc_sampling_handle_t handle,
                                                 pti_device_handle_t device, uint64_t kernel_handle,
                                                 pti_pc_sampling_instruction_t* instruction_buffer,
                                                 size_t instruction_buffer_count,
                                                 uint64_t* samples_buffer,
                                                 size_t samples_buffer_count) {
  try {
    if (!pti::PtiLibHandler::Instance().ViewAvailable()) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }

    if (!pti::PtiLibHandler::Instance().ptiPcSamplingGetSamplesPerInstruction_) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }

    return pti::PtiLibHandler::Instance().ptiPcSamplingGetSamplesPerInstruction_(
        handle, device, kernel_handle, instruction_buffer, instruction_buffer_count, samples_buffer,
        samples_buffer_count);
  } catch (...) {
    return pti_result::PTI_ERROR_INTERNAL;
  }
}

pti_result ptiPcSamplingGetDeviceStatus(pti_pc_sampling_handle_t handle, pti_device_handle_t device,
                                        pti_pc_sampling_device_status_t* device_status) {
  try {
    if (!pti::PtiLibHandler::Instance().ViewAvailable()) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }

    if (!pti::PtiLibHandler::Instance().ptiPcSamplingGetDeviceStatus_) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }

    return pti::PtiLibHandler::Instance().ptiPcSamplingGetDeviceStatus_(handle, device,
                                                                        device_status);
  } catch (...) {
    return pti_result::PTI_ERROR_INTERNAL;
  }
}

pti_result ptiPcSamplingDisable(pti_pc_sampling_handle_t handle) {
  try {
    if (!pti::PtiLibHandler::Instance().ViewAvailable()) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }

    if (!pti::PtiLibHandler::Instance().ptiPcSamplingDisable_) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }

    return pti::PtiLibHandler::Instance().ptiPcSamplingDisable_(handle);
  } catch (...) {
    return pti_result::PTI_ERROR_INTERNAL;
  }
}

pti_result ptiMetricsScopeGetMetricsMetadata(pti_scope_collection_handle_t scope_collection_handle,
                                             pti_metrics_scope_record_metadata_t* metadata) {
  try {
    if (!pti::PtiLibHandler::Instance().ViewAvailable()) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }

    if (!pti::PtiLibHandler::Instance().ptiMetricsScopeGetMetricsMetadata_) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }

    return pti::PtiLibHandler::Instance().ptiMetricsScopeGetMetricsMetadata_(
        scope_collection_handle, metadata);
  } catch (...) {
    return pti_result::PTI_ERROR_INTERNAL;
  }
}

pti_result ptiCallbackSubscribe(pti_callback_subscriber_handle* subscriber,
                                pti_callback_function callback, void* user_data) {
  try {
    if (!pti::PtiLibHandler::Instance().ViewAvailable()) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }

    if (!pti::PtiLibHandler::Instance().ptiCallbackSubscribe_) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }

    return pti::PtiLibHandler::Instance().ptiCallbackSubscribe_(subscriber, callback, user_data);
  } catch (...) {
    return pti_result::PTI_ERROR_INTERNAL;
  }
}

pti_result ptiCallbackUnsubscribe(pti_callback_subscriber_handle subscriber) {
  try {
    if (!pti::PtiLibHandler::Instance().ViewAvailable()) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }

    if (!pti::PtiLibHandler::Instance().ptiCallbackUnsubscribe_) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }

    return pti::PtiLibHandler::Instance().ptiCallbackUnsubscribe_(subscriber);
  } catch (...) {
    return pti_result::PTI_ERROR_INTERNAL;
  }
}

pti_result ptiCallbackEnableDomain(pti_callback_subscriber_handle subscriber,
                                   pti_callback_domain domain, uint32_t enter_cb,
                                   uint32_t exit_cb) {
  try {
    if (!pti::PtiLibHandler::Instance().ViewAvailable()) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }

    if (!pti::PtiLibHandler::Instance().ptiCallbackEnableDomain_) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }

    return pti::PtiLibHandler::Instance().ptiCallbackEnableDomain_(subscriber, domain, enter_cb,
                                                                   exit_cb);
  } catch (...) {
    return pti_result::PTI_ERROR_INTERNAL;
  }
}

pti_result ptiCallbackDisableDomain(pti_callback_subscriber_handle subscriber,
                                    pti_callback_domain domain) {
  try {
    if (!pti::PtiLibHandler::Instance().ViewAvailable()) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }

    if (!pti::PtiLibHandler::Instance().ptiCallbackDisableDomain_) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }

    return pti::PtiLibHandler::Instance().ptiCallbackDisableDomain_(subscriber, domain);
  } catch (...) {
    return pti_result::PTI_ERROR_INTERNAL;
  }
}

pti_result ptiCallbackDisableAllDomains(pti_callback_subscriber_handle subscriber) {
  try {
    if (!pti::PtiLibHandler::Instance().ViewAvailable()) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }

    if (!pti::PtiLibHandler::Instance().ptiCallbackDisableAllDomains_) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }

    return pti::PtiLibHandler::Instance().ptiCallbackDisableAllDomains_(subscriber);
  } catch (...) {
    return pti_result::PTI_ERROR_INTERNAL;
  }
}

const char* ptiCallbackDomainTypeToString(pti_callback_domain domain) {
  try {
    if (!pti::PtiLibHandler::Instance().ptiCallbackDomainTypeToString_) {
      return kInvalidString;
    }

    return pti::PtiLibHandler::Instance().ptiCallbackDomainTypeToString_(domain);
  } catch (...) {
    return kInvalidString;
  }
}

const char* ptiCallbackPhaseTypeToString(pti_callback_phase phase) {
  try {
    if (!pti::PtiLibHandler::Instance().ptiCallbackPhaseTypeToString_) {
      return kInvalidString;
    }

    return pti::PtiLibHandler::Instance().ptiCallbackPhaseTypeToString_(phase);
  } catch (...) {
    return kInvalidString;
  }
}
