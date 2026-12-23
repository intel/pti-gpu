//==============================================================
// Copyright (C) Intel Corporation
//
// SPDX-License-Identifier: MIT
// =============================================================

#ifndef PTI_TOOLS_PTI_LEVEL_ZERO_COLLECTOR_H_
#define PTI_TOOLS_PTI_LEVEL_ZERO_COLLECTOR_H_

/*
 * Level zero collection methods:  hook into the level zero api to capture
 * kernel/memory movement, collect relevant timing and handles key structures
 * and issue callbacks to buffer,etc interfaces to capture this data in view
 * records.
 */

#include <level_zero/layers/zel_tracing_api.h>
#include <level_zero/layers/zel_tracing_register_cb.h>
#include <level_zero/loader/ze_loader.h>
#include <level_zero/ze_api.h>
#include <pti/pti_driver_levelzero_api_ids.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <limits>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

#include "collector_options.h"
#include "lz_api_tracing_api_loader.h"
#include "overhead_kinds.h"
#include "pti/pti_view.h"
#include "pti_api_ids_state_maps.h"
#include "pti_memory_route.h"
#include "unikernel.h"
#include "utils.h"
#include "ze_collector_cb_helpers.h"
#include "ze_command_visitor.h"
#include "ze_driver_init.h"
#include "ze_event_cache.h"
#include "ze_event_managers.h"
#include "ze_events_and_pools_observer.h"
#include "ze_gpu_command.h"
#include "ze_graph_storage.h"
#include "ze_kernel_name_cache.h"
#include "ze_kernel_properties.h"
#include "ze_local_collection_helpers.h"
#include "ze_timer_helper.h"
#include "ze_utils.h"
#include "ze_wrappers.h"

#if defined(PTI_TRACE_SYCL)
#include "sycl_collector.h"
#endif

struct CallbacksEnabled {
  std::atomic<bool> acallback = false;
  std::atomic<bool> fcallback = false;
};

inline std::atomic<uint64_t> global_ref_count =
    0;  // Keeps track of zelEnable/zelDisable TracingLayer()
        // calls issued. 0 => truly disabled tracing.

struct ZeInstanceData {
  uint64_t start_time_host;
  uint64_t timestamp_host;    // in ns
  uint64_t timestamp_device;  // in ticks
  uint64_t end_time_host;
  uint64_t kid;  // passing kid from enter callback to exit callback
  uint32_t callback_id_;
  uint32_t corr_id;
};

inline thread_local ZeInstanceData ze_instance_data;

// Used for CPU/GPU sync points. See description to ZeCollector::GetDeviceTimestamps function
inline thread_local std::map<ze_device_handle_t, std::unique_ptr<CPUGPUTimeInterpolationHelper>>
    timer_helpers;

using ZeKernelGroupSizeMap = std::map<ze_kernel_handle_t, ZeKernelGroupSize>;
using ZeCommandListMap = std::map<ze_command_list_handle_t, ZeCommandListInfo>;
using ZeImageSizeMap = std::map<ze_image_handle_t, size_t>;
using ZeDeviceMap = std::map<ze_device_handle_t, std::vector<ze_device_handle_t>>;

using OnZeKernelFinishCallback = void (*)(void*, std::vector<ZeKernelCommandExecutionRecord>&);
using OnZeApiCallsFinishCallback = void (*)(void*, ZeKernelCommandExecutionRecord&);

class ZeCollector {
 public:  // Interface
  ZeCollector(const ZeCollector&) = delete;
  ZeCollector& operator=(const ZeCollector&) = delete;
  ZeCollector(ZeCollector&&) = delete;
  ZeCollector& operator=(ZeCollector&&) = delete;

  static std::unique_ptr<ZeCollector> Create(std::atomic<pti_result>* pti_state,
                                             CollectorOptions options,
                                             OnZeKernelFinishCallback acallback = nullptr,
                                             OnZeApiCallsFinishCallback fcallback = nullptr,
                                             void* callback_data = nullptr) {
    SPDLOG_DEBUG("In {}", __FUNCTION__);
    PTI_ASSERT(nullptr != pti_state);
    ZeDriverInit driver_init{};
    if (!driver_init.Success()) {
      SPDLOG_ERROR("Unable to initialize Level Zero driver(s)");
      *pti_state = pti_result::PTI_ERROR_DRIVER;
      return nullptr;
    }

    auto collector = std::unique_ptr<ZeCollector>(
        new ZeCollector(options, acallback, fcallback, callback_data, driver_init));

    PTI_ASSERT(collector != nullptr);
    collector->parent_state_ = pti_state;

    zel_tracer_desc_t tracer_desc = {ZEL_STRUCTURE_TYPE_TRACER_EXP_DESC, nullptr, collector.get()};
    zel_tracer_handle_t tracer = nullptr;
    overhead::Init();
    auto status = zelTracerCreate(&tracer_desc, &tracer);
    overhead_fini(zelTracerCreate_id);

    if (status != ZE_RESULT_SUCCESS) {
      SPDLOG_CRITICAL(
          "Unable to create Level Zero tracer, error code {0:#x}\n"
          "It could be due to old driver installed where tracing enabled with "
          "setting env variable ZE_ENABLE_TRACING_LAYER to 1.",
          static_cast<std::size_t>(status));
      *pti_state = pti_result::PTI_ERROR_TRACING_NOT_INITIALIZED;
      return nullptr;
    }

    collector->collection_mode_ = SelectZeCollectionMode(collector->driver_introspection_capable_,
                                                         collector->options_.disabled_mode);
    SPDLOG_DEBUG("\tCollection_mode: {}", (uint32_t)collector->collection_mode_);

    collector->options_.api_tracing = true;
    collector->EnableTracer(tracer);

    status = collector->l0_wrapper_.w_zelEnableTracingLayer();
    if (ZE_RESULT_SUCCESS == status) {
      global_ref_count++;
    }

    if (collector->options_.disabled_mode) {
      SPDLOG_DEBUG("\tRunning in disabled mode");
      status = collector->l0_wrapper_.w_zelDisableTracingLayer();
      if (ZE_RESULT_SUCCESS == status) {
        global_ref_count--;
      }
    } else {
      SPDLOG_DEBUG("\tRunning in enabled mode");
    }

    collector->tracer_ = tracer;
    return collector;
  }

  ~ZeCollector() {
    if (tracer_ != nullptr) {
      // TODO(PTI): Right now, if called from a singleton, this will crash on Windows due to DLL
      // unload order. Leak the collector on Windows.
      [[maybe_unused]] auto status = zelTracerSetEnabled(tracer_, static_cast<ze_bool_t>(false));
      status = zelTracerDestroy(tracer_);
      tracer_ = nullptr;
    }
  }
  // Values match PTI_COLLECTION_MODE; 1 was the removed Hybrid mode.
  enum class ZeCollectionMode { kFull = 0, kLocal = 2 };
  enum class ZeCollectionState { kNormal = 0, kAbnormal = 1 };

  /**
   * \internal
   * \brief Returns the current device timestamps, CPU in nanoseconds and GPU in ticks
   *
   * \param [in] device - the device to get the timestamps from
   * \param [out] host_time - the CPU time in nanoseconds
   * \param [out] device_time - the GPU time in ticks
   * \return ZE_RESULT_SUCCESS on success, ZE_RESULT_ERROR on failure
   *
   * Previously, zeDeviceGetGlobalTimestamps was called every time CPU and GPU timestamps
   * needed to be synced (via utils::ze::GetDeviceTimestamps(device, host_time, device_time);)
   * GPU cycles were then converted to CPU (aka host) timescale.
   * However, zeDeviceGetGlobalTimestamps has a high latency,
   * so it is not suitable for frequent calls (e.g. each dozen of micro-secs),
   * especially in profiler
   *
   * The current implementation calls zeDeviceGetGlobalTimestamp less often:
   * once in  ~ hundreds of microseconds (and maybe even less often...)
   * (see CPUGPUTimeInterpolationHelper.delta) - for sync CPU/GPU point
   * per thread per device. (per thread - to avoid any synchronization between threads)
   * The delta between sync points is selected  empirically, but it is important to keep in mind
   * that on systems with 32-bit GPU time counter - this counter would wrap around every few
   * seconds. The delta should be less than this wrap around time.
   *
   * Another change - the GPU timer frequency is not interpolated anymore but rather
   * taken from the device descriptor. This assumes that it is constant.
   *
   * The function is called synchronously in a profiled thread, once per device.
   *
   * InterpolationHelper keeps the sync point from some recent past.
   * If CPU time, from the recent sync point, exceeded delta - makes a new sync point.
   * The sync point data are returned to a caller. The caller uses the sync point data
   * to convert GPU cycles to CPU time or do other ops with them.
   */
  ze_result_t GetDeviceTimestamps(ze_device_handle_t device, uint64_t* host_time,
                                  uint64_t* device_time) {
    // PTI-336 talks about Interpolation approach.
    // At the moment of this change - all tests on real devices are passing.
    // If any issues - they need to be carefully investigated prior to disabling this pass.
    //
    // Frequent calls of high latency zeDeviceGetGlobalTimestamps()
    // not only introduce CPU overhead, but also skews the workload behaviour,
    // so that PTI ends up profiling a different workload than the original one.
    // This is especially true when a workload submits many short running kernels with high density.
    //
    // If this solution doesn't work for simulator - the suggested change should not harm
    // the profiling workloads running on real silicon.
    PTI_ASSERT(device != nullptr);
    PTI_ASSERT(host_time != nullptr);
    PTI_ASSERT(device_time != nullptr);

    if (device_descriptors_.find(device) != device_descriptors_.end()) {
      if (timer_helpers.find(device) == timer_helpers.end()) {
        SPDLOG_DEBUG(
            "Creating new CPUGPUTimeInterpolationHelper for device {}, "
            "device_timer_frequency: {}, device_timer_mask: {}, device_sync_delta: {}",
            static_cast<void*>(device), device_descriptors_[device].device_timer_frequency,
            device_descriptors_[device].device_timer_mask,
            device_descriptors_[device].device_sync_delta);

        timer_helpers[device] = std::make_unique<CPUGPUTimeInterpolationHelper>(
            device, device_descriptors_[device].device_timer_frequency,
            device_descriptors_[device].device_timer_mask,
            device_descriptors_[device].device_sync_delta);
      }

      uint64_t anchor_host_time = 0;
      uint64_t anchor_device_time = 0;

      auto helper = timer_helpers[device].get();
      uint64_t current_host_time = utils::GetTime();

      // Why integer arithmetic below:
      // 1. Avoids any precision issues with floating point arithmetic,
      //    as here dealing with large numbers (nanoseconds and GPU ticks) - conversion to/from FP
      //    can cause significant precision loss in the last decimal digits, we care about
      // 2. Avoids any performance issues with floating point arithmetic,
      //    (this is in the critical path)
      //    especially, denormals etc. - which are costly from a performance perspective,
      // 3. Reproducibility - with FP can get different results on different runs
      //    + dependence on what FP instructions code compiled - x87, SSE, AVX..
      //    can contribute to issues with reproducibility and precision.

      if (current_host_time - helper->cpu_timestamp_ > helper->delta_) {
        auto res = utils::ze::GetDeviceTimestamps(device, &anchor_host_time, &anchor_device_time);
        PTI_ASSERT(res == ZE_RESULT_SUCCESS);
        helper->cpu_timestamp_ = anchor_host_time;
        helper->gpu_timestamp_ = anchor_device_time;
      } else {
        anchor_host_time = helper->cpu_timestamp_;
        anchor_device_time = helper->gpu_timestamp_;
      }
      current_host_time = utils::GetTime();

      uint64_t current_device_time = anchor_device_time + ((current_host_time - anchor_host_time) /
                                                           helper->GetNsecInGPUTimerTick());

      *host_time = current_host_time;
      *device_time = current_device_time;
    } else {
      SPDLOG_WARN("Device {} not found in device_descriptors. Fallback to old GPU timing method.",
                  static_cast<void*>(device));
      auto res = utils::ze::GetDeviceTimestamps(device, host_time, device_time);
      PTI_ASSERT(res == ZE_RESULT_SUCCESS);
    }
    return ZE_RESULT_SUCCESS;
  }

  static ZeCollectionMode SelectZeCollectionMode(bool introspection_capable, bool& disabled_mode) {
    // Default: Local collection when the driver supports introspection, Full otherwise.
    const ZeCollectionMode default_mode =
        introspection_capable ? ZeCollectionMode::kLocal : ZeCollectionMode::kFull;
    ZeCollector::ZeCollectionMode mode = default_mode;
    SPDLOG_TRACE("In {}", __FUNCTION__);

    SPDLOG_INFO("\tIntrospectable?: {}", introspection_capable);
    SPDLOG_INFO("\tChecking if the mode enforced by PTI_COLLECTION_MODE environment variable");
    try {
      std::string env_string = utils::GetEnv("PTI_COLLECTION_MODE");
      if (!env_string.empty()) {
        const int32_t env_value = std::stoi(env_string);
        SPDLOG_INFO("\tDetected var: {}", env_value);
        switch (env_value) {
          case 0:  // FullAPI collection mode
            SPDLOG_INFO("\tForced Full collection");
            mode = ZeCollectionMode::kFull;
            break;
          case 1:  // Former Hybrid collection mode
            SPDLOG_WARN(
                "\tPTI_COLLECTION_MODE=1 (Hybrid) is no longer supported: using the default mode.");
            break;
          case 2:  // Asking for Local collection mode
            if (introspection_capable) {
              SPDLOG_INFO("\tForced fallback to Local mode.");
              mode = ZeCollectionMode::kLocal;
            } else {
              SPDLOG_WARN("\tLevel-Zero Introspection API not available: Cannot do Local mode.");
            }
            break;
          default:  // Unknown value: Full collection, as before
            mode = ZeCollectionMode::kFull;
            break;
        }
      }
    } catch (std::invalid_argument const& /*ex*/) {
      mode = ZeCollectionMode::kFull;
    } catch (std::out_of_range const& /*ex*/) {
      mode = ZeCollectionMode::kFull;
    }
    disabled_mode = (mode == ZeCollectionMode::kLocal);
    return mode;
  }

  bool IsIntrospectionCapable() const { return driver_introspection_capable_; }

  bool IsDynamicTracingCapable() const { return loader_dynamic_tracing_capable_; }

  // We get here on StartTracing/enable of L0 related view kinds.
  // The caller needs to ensure duplicated enable of view_kinds do not happen on a per thread basis.
  void EnableTracing() {
    // switches to full api mode - only if we are not already in full api mode.  Else
    // records another view_kind active in region.
    startstop_mode_changer.ToStartTracing();
  }

  // We get here on StopTracing/disable of L0 related view kinds.
  // The caller needs to ensure duplicated disables of view_kinds do not happen on a per thread
  // basis.
  void DisableTracing() {
    // disables full api mode - only if all previously active view_kinds are disabled
    // across all threads. Else records another view_kind deactivated in region.
    startstop_mode_changer.ToStopTracing();
  }

  /**
   * @brief Stop Tracing if in case of any abnormal collection situation
   *
   * this could be no L0 Introspection API while dynamic tracing enabled
   * so application called PTI after context, or queue created
   */
  void AbnormalStopTracing() {
    ze_result_t status = l0_wrapper_.w_zelDisableTracingLayer();
    if (ZE_RESULT_SUCCESS == status) {
      global_ref_count--;
      collection_state_ = ZeCollectionState::kAbnormal;

      PTI_ASSERT(global_ref_count == 0);
      SPDLOG_DEBUG("In {}, L0 Tracing OFF, tid: {}", __FUNCTION__, PidTidInfo::Get().tid);
      return;
    }
    SPDLOG_CRITICAL("In {}, Cannot stop L0 Tracing, tid: {}", __FUNCTION__, PidTidInfo::Get().tid);
    PTI_ASSERT(false);
  }

  void DisableTracer() {
    // In the past: pre- oneAPI 2025.2 and old L0, on Windows due to not specified DLLs unload order
    // we had issues here.
    // Now this works and prevents from receiving L0 Callbacks when the process is winding down.
    overhead::ScopedOverheadCollector overhead_fini(zelTracerSetEnabled_id);
    [[maybe_unused]] const auto status =
        zelTracerSetEnabled(tracer_, static_cast<ze_bool_t>(false));
    SPDLOG_DEBUG("In {}, zelTracerSetEnabled(.., false) returns: {:x}", __func__,
                 static_cast<uint32_t>(status));
  }

  const CollectorOptions& GetCollectorOptions() const { return options_; }
  bool IsTracingOn() const { return startstop_mode_changer.IsTracingOn(); }
  void SetKernelTracing(bool enable) { options_.kernel_tracing = enable; }

  void SetCollectorOptionSynchronization() { options_.lz_enabled_views.synch_enabled = true; }
  void SetCollectorOptionApiCalls() { options_.lz_enabled_views.api_calls_enabled = true; }

  void UnSetCollectorOptionSynchronization() { options_.lz_enabled_views.synch_enabled = false; }
  void UnSetCollectorOptionApiCalls() { options_.lz_enabled_views.api_calls_enabled = false; }

  // Multiple subscribers support with handle-based management
  pti_callback_subscriber_handle AddCallbackSubscriber(pti_callback_function callback,
                                                       void* user_data) {
    std::unique_lock<std::shared_mutex> lock(subscribers_mutex_);
    auto subscriber = std::make_unique<ZeCollectorCBSubscriber>();
    subscriber->SetUserData(user_data);
    subscriber->SetCallback(callback);
    return cb_subscribers_collection_.AddExternalSubscriber(std::move(subscriber));
  }

  pti_result RemoveCallbackSubscriber(pti_callback_subscriber_handle subscriber_handle) {
    std::unique_lock<std::shared_mutex> lock(subscribers_mutex_);
    if (cb_subscribers_collection_.RemoveExternalSubscriber(subscriber_handle)) {
      return pti_result::PTI_SUCCESS;
    }
    return pti_result::PTI_ERROR_BAD_ARGUMENT;
  }

  std::vector<pti_callback_subscriber_handle> GetAllSubscriberHandles() const {
    std::unique_lock<std::shared_mutex> lock(subscribers_mutex_);
    return cb_subscribers_collection_.GetAllSubscriberHandles();
  }

  pti_result EnableCallbackDomain(pti_callback_subscriber_handle handle, pti_callback_domain domain,
                                  uint32_t enter_cb, uint32_t exit_cb) {
    std::unique_lock<std::shared_mutex> lock(subscribers_mutex_);
    return cb_subscribers_collection_.EnableCallbackDomain(handle, domain, enter_cb, exit_cb);
  }

  pti_result DisableCallbackDomain(pti_callback_subscriber_handle handle,
                                   pti_callback_domain domain) {
    std::unique_lock<std::shared_mutex> lock(subscribers_mutex_);
    return cb_subscribers_collection_.DisableCallbackDomain(handle, domain);
  }

  pti_result DisableAllCallbackDomains(pti_callback_subscriber_handle handle) {
    std::unique_lock<std::shared_mutex> lock(subscribers_mutex_);
    return cb_subscribers_collection_.DisableAllCallbackDomains(handle);
  }

  // Check if any subscriber has the given domain enabled
  bool IsCallbackDomainEnabled(pti_callback_domain domain, uint32_t cb_type) {
    std::shared_lock<std::shared_mutex> lock(subscribers_mutex_);
    for (auto& subscriber_handle : cb_subscribers_collection_) {
      auto subscriber = cb_subscribers_collection_.GetSubscriber(subscriber_handle);
      PTI_ASSERT(subscriber != nullptr);
      if (subscriber->IsEnabled(domain, cb_type)) {
        return true;
      }
    }
    return false;
  }

  bool IsAnyCallbackSubscriberActive() {
    std::shared_lock<std::shared_mutex> lock(subscribers_mutex_);
    return cb_subscribers_collection_.IsAnySubscriberActive();
  }

 private:
  pti_gpu_op_details MakeGPUOpDetails(const ZeKernelCommand& command) {
    return pti_gpu_op_details{
        ZeCollectorCBSubscriber::GetGPUOperationKind(command.props.type), command.kernel_id,
        INVALID_KERNEL_HANDLE,  // temp, until modules & kernels in them supported
        command.props.name.c_str()};
  }

  pti_callback_gpu_op_data MakeGPUOpData(const ZeKernelCommand& command, pti_callback_phase phase,
                                         ze_result_t return_code, pti_gpu_op_details* op_details) {
    pti_backend_command_list_type cmd_list_props = IsCommandListImmediate(command.command_list)
                                                       ? PTI_BACKEND_COMMAND_LIST_TYPE_IMMEDIATE
                                                       : PTI_BACKEND_COMMAND_LIST_TYPE_UNKNOWN;
    pti_backend_queue_t queue_handle =
        (IsCommandListImmediate(command.command_list)) ? command.command_list : nullptr;
    return pti_callback_gpu_op_data{PTI_CB_DOMAIN_DRIVER_GPU_OPERATION_APPENDED,
                                    cmd_list_props,
                                    command.command_list,
                                    queue_handle,
                                    command.device,
                                    phase,
                                    static_cast<uint32_t>(return_code),
                                    command.corr_id_,
                                    1,
                                    op_details};
  }

  void DoCallbackOnGPUOperationCompletion(
      const std::vector<ZeKernelCommandExecutionRecord>& kcexecrec) {
    SPDLOG_TRACE("In {} on {} commands: {}", __func__,
                 ptiCallbackDomainTypeToString(PTI_CB_DOMAIN_DRIVER_GPU_OPERATION_COMPLETED),
                 kcexecrec.size());
    if (IsCallbackDomainEnabled(PTI_CB_DOMAIN_DRIVER_GPU_OPERATION_COMPLETED, 1) &&
        kcexecrec.size() > 0) {
      ExecRecordsMap record_map;
      ZeCollectorCBSubscriber::MapRecordsByContextAndDevice(kcexecrec, record_map);
      SPDLOG_TRACE("\trecord map size: {}", record_map.size());
      // For each context/device pair, make a callback
      for (const auto& [key, records] : record_map) {
        const auto& [context, device_handle] = key;
        SPDLOG_TRACE("\tGPU op records: {}", records.size());
        // all records in this group have same context and device
        std::vector<pti_gpu_op_details> op_details(records.size());
        ZeCollectorCBSubscriber::MakeGPUOpDetailsArray(records, op_details);

        pti_callback_gpu_op_data callback_data = {
            PTI_CB_DOMAIN_DRIVER_GPU_OPERATION_COMPLETED,
            // as operations from many cmd lists and queues comes in one completion callback
            PTI_BACKEND_COMMAND_LIST_TYPE_UNKNOWN, nullptr, nullptr, device_handle,
            PTI_CB_PHASE_API_EXIT, 0, 0, static_cast<uint32_t>(op_details.size()),
            op_details.data()};

        InvokeCallbacksForSubscribers(PTI_CB_DOMAIN_DRIVER_GPU_OPERATION_COMPLETED,
                                      PTI_CB_PHASE_API_EXIT, ze_instance_data.callback_id_, context,
                                      &callback_data);
      }
    }
  }

  void DoCallbackOnGPUOperationAppended(const ZeKernelCommand* command, pti_callback_phase phase,
                                        ze_result_t return_code) {
    SPDLOG_TRACE("On {}", __func__);
    if (IsCallbackDomainEnabled(PTI_CB_DOMAIN_DRIVER_GPU_OPERATION_APPENDED, phase)) {
      pti_gpu_op_details op_details = MakeGPUOpDetails(*command);
      pti_callback_gpu_op_data callback_data =
          MakeGPUOpData(*command, phase, return_code, &op_details);

      // Invoke callbacks for all subscribers with this domain enabled
      // TODO: Make correct order for different phases:
      // ENTER - forward, EXIT -> backward
      InvokeCallbacksForSubscribers(PTI_CB_DOMAIN_DRIVER_GPU_OPERATION_APPENDED, phase,
                                    ze_instance_data.callback_id_, command->context,
                                    &callback_data);
    }
    SPDLOG_TRACE(
        "\tCallback calls completed in domain: "
        "PTI_CB_DOMAIN_DRIVER_GPU_OPERATION_APPENDED");
  }

  void InvokeCallbacksForSubscribers(pti_callback_domain domain, pti_callback_phase phase,
                                     uint32_t api_id, pti_backend_ctx_t context,
                                     void* callback_data) {
    std::shared_lock<std::shared_mutex> lock(subscribers_mutex_);
    for (const auto& subscriber_handle : cb_subscribers_collection_) {
      auto subscriber = cb_subscribers_collection_.GetSubscriber(subscriber_handle);
      PTI_ASSERT(subscriber != nullptr);
      if (subscriber->IsEnabled(domain, phase) && subscriber->GetCallback()) {
        thread_local_is_within_subscriber_callback = true;
        subscriber->GetCallback()(domain, PTI_API_GROUP_LEVELZERO, api_id, context, callback_data,
                                  subscriber->GetUserData(),
                                  subscriber->GetPtrForInstanceUserData());
        thread_local_is_within_subscriber_callback = false;
      }
    }
  }

  void DoCallbackOnKernelLifecycle(pti_callback_domain domain, pti_callback_phase phase,
                                   ze_context_handle_t context, ze_kernel_handle_t kernel_handle,
                                   ze_module_handle_t module_handle,
                                   ze_device_handle_t device_handle, const char* kernel_name,
                                   ze_result_t return_code, uint32_t api_id) {
    SPDLOG_TRACE("In {} domain {} phase {}", __func__, static_cast<uint32_t>(domain),
                 static_cast<uint32_t>(phase));
    if (domain != PTI_CB_DOMAIN_DRIVER_KERNEL_CREATED &&
        domain != PTI_CB_DOMAIN_DRIVER_KERNEL_DESTROYED) {
      return;
    }
    if (!IsCallbackDomainEnabled(domain, phase)) {
      return;
    }
    pti_callback_kernel_data callback_data = {};
    callback_data._domain = domain;
    callback_data._phase = phase;
    callback_data._return_code =
        (phase == PTI_CB_PHASE_API_EXIT) ? static_cast<uint32_t>(return_code) : 0u;
    callback_data._device_kernel_handle = static_cast<pti_backend_kernel_t>(kernel_handle);
    callback_data._module_handle = static_cast<pti_backend_module_t>(module_handle);
    callback_data._name = kernel_name;
    callback_data._device_handle = static_cast<pti_device_handle_t>(device_handle);

    InvokeCallbacksForSubscribers(domain, phase, api_id, context, &callback_data);
  }

 private:  // Implementation
  ZeCollector(CollectorOptions options, OnZeKernelFinishCallback acallback,
              OnZeApiCallsFinishCallback fcallback, void* callback_data,
              const ZeDriverInit& driver_init)
      : options_(options),
        acallback_(acallback),
        fcallback_(fcallback),
        callback_data_(callback_data),
        l0_wrapper_(),
        graph_storage_(&l0_wrapper_),
        event_cache_(ZE_EVENT_POOL_FLAG_KERNEL_TIMESTAMP),
        event_pools_observer_(l0_wrapper_),
        startstop_mode_changer(this) {
    CreateDeviceMap(driver_init);
    DetermineIfCounterEventsPossible(driver_init);
    DetermineIfVisitorExtensionIsAvailable(driver_init);
    UpdateDeviceSyncDelta();
    ze_result_t res = l0_wrapper_.InitDynamicTracingWrappers();
    if (ZE_RESULT_SUCCESS == res) {
      loader_dynamic_tracing_capable_ = true;
      MarkIntrospection(driver_init);
    }
  }

  int32_t trace_all_env_value = utils::IsSetEnv("PTI_VIEW_DRIVER_API");

  ze_result_t DetectIntrospectionApis(const ze_driver_handle_t& driver) {
    SPDLOG_TRACE("In {}", __FUNCTION__);

    ze_result_t res = l0_wrapper_.InitIntrospectionWrappers();
    if (ZE_RESULT_SUCCESS != res) {
      return res;
    }

    // Create Context
    ze_context_handle_t context = nullptr;
    ze_context_desc_t cdesc = {ZE_STRUCTURE_TYPE_CONTEXT_DESC, nullptr, 0};

    overhead::Init();
    ze_result_t status = zeContextCreate(driver, &cdesc, &context);
    overhead_fini(zeContextCreate_id);
    PTI_ASSERT(status == ZE_RESULT_SUCCESS);

    // Create Event Pool
    ze_event_pool_handle_t event_pool = nullptr;
    ze_event_pool_desc_t event_pool_desc = {
        ZE_STRUCTURE_TYPE_EVENT_POOL_DESC, nullptr,
        ZE_EVENT_POOL_FLAG_KERNEL_TIMESTAMP | ZE_EVENT_POOL_FLAG_HOST_VISIBLE, 1};

    overhead::Init();
    status = zeEventPoolCreate(context, &event_pool_desc, 0, nullptr, &event_pool);
    overhead_fini(zeEventPoolCreate_id);
    PTI_ASSERT(status == ZE_RESULT_SUCCESS);

    // IntrospectionAPI --- return status determines if api's available on this driver.
    ze_event_pool_flags_t event_pool_flags;
    overhead::Init();
    status = l0_wrapper_.w_zeEventPoolGetFlags(event_pool, &event_pool_flags);
    overhead_fini(zeEventPoolGetFlags_id);

    // Cleanup
    overhead::Init();
    ze_result_t status1 = zeEventPoolDestroy(event_pool);
    overhead_fini(zeEventPoolDestroy_id);
    PTI_ASSERT(status1 == ZE_RESULT_SUCCESS);

    overhead::Init();
    status1 = zeContextDestroy(context);
    overhead_fini(zeContextDestroy_id);
    PTI_ASSERT(status1 == ZE_RESULT_SUCCESS);

    return status;
  }

  void CreateDeviceMap(const ZeDriverInit& driver_init) {
    for (auto* const driver : driver_init.Drivers()) {
      const auto visit = driver_init.GetExtension<ZeExts::Visit>(driver);
      const auto cmdlist_introspection =
          driver_init.GetExtension<ZeExts::CmdListIntrospection>(driver);
      const auto graph_ext = driver_init.GetExtension<ZeExts::GraphExt>(driver);
      const auto devices = utils::ze::GetDeviceList(driver);
      for (auto* const device : devices) {
        device_descriptors_[device] = GetZeDeviceDescriptor(device);
        device_descriptors_[device].visit = visit;
        device_descriptors_[device].cmdlist_introspection = cmdlist_introspection;
        device_descriptors_[device].graph_exp = graph_ext;
        SPDLOG_DEBUG("\tdevice: {}", static_cast<const void*>(device));
        const auto sub_devices = utils::ze::GetSubDeviceList(device);
        device_map_[device] = sub_devices;
        for (auto* const sub_device : sub_devices) {
          SPDLOG_DEBUG("\tsub-device: {}", static_cast<const void*>(sub_device));
          device_descriptors_[sub_device] = GetZeDeviceDescriptor(sub_device);
          device_descriptors_[sub_device].visit = visit;
          device_descriptors_[sub_device].cmdlist_introspection = cmdlist_introspection;
          device_descriptors_[sub_device].graph_exp = graph_ext;
        }
      }
    }
  }

  void UpdateDeviceSyncDelta() {
    // in future we can try make it per device
    SPDLOG_DEBUG("In {}", __FUNCTION__);
    uint64_t delta = 0;
    auto env_string = utils::GetEnv("PTI_DEVICE_SYNC_DELTA");
    SPDLOG_INFO("Checking DeviceSyncDelta by PTI_DEVICE_SYNC_DELTA environment variable");
    if (!env_string.empty()) {
      try {
        delta = std::stoll(env_string);
        SPDLOG_INFO("\tPTI_DEVICE_SYNC_DELTA is {} ns, will use it in device tracing", delta);
      } catch (std::invalid_argument const& /*ex*/) {
        delta = CPUGPUTimeInterpolationHelper::kSyncDeltaDefault;  // fallback to default
      } catch (std::out_of_range const& /*ex*/) {
        delta = CPUGPUTimeInterpolationHelper::kSyncDeltaDefault;  // fallback to default
      }
    }
    for (auto& [device, descriptor] : device_descriptors_) {
      descriptor.device_sync_delta = delta;
    }
  }
  void MarkIntrospection(const ZeDriverInit& drivers) {
    for (auto* const driver : drivers.Drivers()) {
      const auto devices = utils::ze::GetDeviceList(driver);
      for (auto* const device : devices) {
        ze_device_properties_t device_properties = {};
        device_properties.stype = ZE_STRUCTURE_TYPE_DEVICE_PROPERTIES;
        device_properties.pNext = nullptr;
        overhead::Init();
        ze_result_t status = zeDeviceGetProperties(device, &device_properties);
        overhead_fini(zeDeviceGetProperties_id);
        PTI_ASSERT(status == ZE_RESULT_SUCCESS);

        // Checking only on one driver for GPU device
        if (device_properties.type == ZE_DEVICE_TYPE_GPU) {
          // Issue api call here and detect if introspection apis are supported by underlying
          // rolling driver.
          status = DetectIntrospectionApis(driver);
          if (status == ze_result_t::ZE_RESULT_ERROR_UNSUPPORTED_FEATURE) {
            driver_introspection_capable_ = false;
          } else if (status == ze_result_t::ZE_RESULT_SUCCESS) {
            driver_introspection_capable_ = true;
          }
          break;
        }
      }
    }
  }

  void DetermineIfCounterEventsPossible(const ZeDriverInit& drivers) {
    driver_supports_counter_events_ = std::any_of(
        drivers.Drivers().cbegin(), drivers.Drivers().cend(), [&](ze_driver_handle_t driver) {
          return drivers.GetExtension<ZeExts::CounterBasedEvents>(driver).has_value();
        });
    SPDLOG_TRACE("Driver supports counter events: {}", driver_supports_counter_events_);
  }

  void DetermineIfVisitorExtensionIsAvailable(const ZeDriverInit& drivers) {
    if (std::any_of(drivers.Drivers().cbegin(), drivers.Drivers().cend(),
                    [&](ze_driver_handle_t driver) {
                      return drivers.GetExtension<ZeExts::Visit>(driver).has_value();
                    })) {
      swap_cmd_lists_func_ = &ZeCollector::SwapCommandListsWithInstrumentedCommandLists;
    }
  }

  static ZeDeviceDescriptor GetZeDeviceDescriptor(const ze_device_handle_t device) {
    ZeDeviceDescriptor desc = {};

    bool ret = utils::ze::GetDeviceTimerFrequency_TimestampMask_UUID(
        device, desc.device_timer_frequency, desc.device_timer_mask, desc.uuid);
    PTI_ASSERT(ret);

    ze_pci_ext_properties_t pci_device_properties{};
    pci_device_properties.pNext = nullptr;
    pci_device_properties.stype = ZE_STRUCTURE_TYPE_PCI_EXT_PROPERTIES;

    overhead::Init();
    ze_result_t status = zeDevicePciGetPropertiesExt(device, &pci_device_properties);
    overhead_fini(zeDevicePciGetPropertiesExt_id);

    if (status != ZE_RESULT_SUCCESS) {
      // Not critical to have PCI properties. User might have an idea about the device topology,
      // so just log the info and continue. This is not 'core' functionality.
      SPDLOG_INFO("Unable to get PCI properties for device {} driver returned 0x{:x}",
                  static_cast<const void*>(device), static_cast<std::size_t>(status));
      std::memset(&pci_device_properties.address, 0, sizeof(pci_device_properties.address));
      std::memset(&pci_device_properties.maxSpeed, 0, sizeof(pci_device_properties.maxSpeed));
    }
    desc.pci_properties = pci_device_properties;

    auto ip_version = utils::ze::GetGpuDeviceIpVersion(device);

    if (!ip_version.has_value()) {
      SPDLOG_INFO(
          "Failed to get IP version for device {}. For newer GPUs (e.g., BMG, IP version >= "
          "{:#x}), this may cause instability on versions of SYCL in Intel(R) oneAPI 2025.3 and "
          "newer or Level Zero workloads using counter-based events.",
          static_cast<const void*>(device), utils::ze::kBmgIpVersion);
    }

    desc.ip_version = ip_version.value_or(0);
    SPDLOG_TRACE("Device IP Version: {:#x}", desc.ip_version);

    return desc;
  }

  ze_result_t RebuildCommandListInfo(ze_command_list_handle_t command_list) {
    SPDLOG_DEBUG("In {}", __FUNCTION__);
    ze_result_t status = ZE_RESULT_SUCCESS;

    ze_bool_t is_immediate = true;
    ze_context_handle_t ctx_handle = nullptr;
    ze_device_handle_t device_handle = nullptr;
    auto ordinal = static_cast<uint32_t>(-1);
    auto index = static_cast<uint32_t>(-1);

    status = l0_wrapper_.w_zeCommandListGetDeviceHandle(command_list, &device_handle);

    if (ZE_RESULT_SUCCESS != status) {
      // as this function is called from many places - makes sense to communicate an issue here
      SPDLOG_WARN(
          "Level-Zero Introspection API is not present. Local Collection not possible."
          " Disabling Level-Zero Tracing.");
      if (nullptr != parent_state_) {
        *(parent_state_) = pti_result::PTI_ERROR_L0_LOCAL_PROFILING_NOT_SUPPORTED;
      }
      return status;
    }

    status = l0_wrapper_.w_zeCommandListGetContextHandle(command_list, &ctx_handle);
    PTI_ASSERT(status == ZE_RESULT_SUCCESS);
    status = l0_wrapper_.w_zeCommandListIsImmediate(command_list, &is_immediate);
    PTI_ASSERT(status == ZE_RESULT_SUCCESS);
    SPDLOG_DEBUG("\tIs CmdList immediate?  {}", is_immediate);
    if (is_immediate) {
      status = l0_wrapper_.w_zeCommandListImmediateGetIndex(command_list, &index);
      PTI_ASSERT(status == ZE_RESULT_SUCCESS);
      status = l0_wrapper_.w_zeCommandListGetOrdinal(command_list, &ordinal);
      PTI_ASSERT(status == ZE_RESULT_SUCCESS);
    }

    std::pair<uint32_t, uint32_t> ordinal_index(ordinal, index);
    CreateCommandListInfo(command_list, ctx_handle, device_handle, ordinal_index,
                          static_cast<bool>(is_immediate));

    return status;
  }

  bool CommandListInfoExists(ze_command_list_handle_t clist_handle) {
    std::shared_lock lock(command_list_map_mutex_);
    return command_list_map_.find(clist_handle) != command_list_map_.end();
  }

  const ZeCommandListInfo& GetCommandListInfoConst(ze_command_list_handle_t clist_handle) {
    if (!CommandListInfoExists(clist_handle)) {
      auto result = RebuildCommandListInfo(clist_handle);
      PTI_ASSERT(result == ZE_RESULT_SUCCESS);  // Can't happen - unsupported mode (non-local).
    }

    std::shared_lock lock(command_list_map_mutex_);
    return command_list_map_[clist_handle];
  }

  ZeCommandListInfo& GetCommandListInfo(ze_command_list_handle_t clist_handle) {
    if (!CommandListInfoExists(clist_handle)) {
      auto result = RebuildCommandListInfo(clist_handle);
      PTI_ASSERT(result == ZE_RESULT_SUCCESS);  // Can't happen - unsupported mode (non-local).
    }

    std::shared_lock lock(command_list_map_mutex_);
    return command_list_map_[clist_handle];
  }

  auto FindCommandListInfo(ze_command_list_handle_t clist_handle) {
    std::shared_lock lock(command_list_map_mutex_);
    return command_list_map_.find(clist_handle);
  }

  void CopyDeviceUuid(ze_device_handle_t device_handle, uint8_t* ptr) {
    SPDLOG_TRACE("In {} device_handle: {}", __FUNCTION__, (void*)device_handle);
    if (device_descriptors_.find(device_handle) != device_descriptors_.end()) {
      std::copy_n(device_descriptors_[device_handle].uuid.id, ZE_MAX_DEVICE_UUID_SIZE, ptr);
      return;
    }
    // in some cases for CCL Copy GetMemoryAllocProperties returns new,
    // not seen so far, device handle that looks like a parent device to two tile devices
    // TODO: this is not a good solution, need to investigate why this happens
    // and how to handle it properly
    // Specifically - bad that here write to device_descriptors_ without lock
    SPDLOG_DEBUG("In {} detected new device: device_handle: {}", __FUNCTION__,
                 (void*)device_handle);
    device_descriptors_[device_handle] = GetZeDeviceDescriptor(device_handle);
    std::copy_n(device_descriptors_[device_handle].uuid.id, ZE_MAX_DEVICE_UUID_SIZE, ptr);
  }

  void CollectOrdinalAndIndex(ze_command_queue_handle_t queue) {
    uint32_t ordinal = static_cast<uint32_t>(-1);
    uint32_t index = static_cast<uint32_t>(-1);
    const std::lock_guard<std::mutex> lock(lock_);
    if (queue_ordinal_index_map_.count(queue) == 0) {
      ze_result_t res = l0_wrapper_.w_zeCommandQueueGetIndex(queue, &index);
      ze_result_t res2 = l0_wrapper_.w_zeCommandQueueGetOrdinal(queue, &ordinal);
      if (ZE_RESULT_SUCCESS != res || ZE_RESULT_SUCCESS != res2) {
        if (nullptr != parent_state_) {
          *(parent_state_) = pti_result::PTI_ERROR_L0_LOCAL_PROFILING_NOT_SUPPORTED;
        }
        SPDLOG_WARN("Failed to get queue ordinal and index, disabling Level Zero Tracing.");
        AbnormalStopTracing();
      }
      queue_ordinal_index_map_[queue] = std::make_pair(ordinal, index);
    }
  }

  void CollectOrdinalAndIndex(ze_command_list_handle_t command_list) {
    // Ordinal and index will be acquired regardless
    auto ordinal_index = GetCommandListInfoConst(command_list).oi_pair;
    // Immediate command lists ordinal and indexes are stored as queues so we
    // can cast. This is done in a few places.
    const auto queue = reinterpret_cast<ze_command_queue_handle_t>(command_list);
    const std::lock_guard<std::mutex> lock(lock_);
    if (queue_ordinal_index_map_.count(queue) == 0) {
      queue_ordinal_index_map_[queue] = std::move(ordinal_index);
    }
  }

  /**
   *  \internal
   *  \warning lock to be acquired in caller chain
   */
  ze_result_t QueryEventStatusUnlessDestroyed(ze_event_handle_t event) const {
    const bool destroyed = destroyed_events_.find(event) != destroyed_events_.end();
    SPDLOG_TRACE("\tPrior checking event status event: {}, destroyed: {} ",
                 static_cast<const void*>(event), destroyed);
    if (destroyed) {
      return ZE_RESULT_SUCCESS;
    }
    overhead::ScopedOverheadCollector overhead_collector{zeEventQueryStatus_id};
    return zeEventQueryStatus(event);
  }

  std::vector<ZeKernelCommandExecutionRecord> CollectCommandExecutionRecordsProcessingEvent(
      ze_event_handle_t event, std::vector<uint64_t>* kids) {
    std::vector<ZeKernelCommandExecutionRecord> kcexecrec;
    {
      const std::lock_guard<std::mutex> lock(lock_);
      ProcessCallEvent(event, kids, &kcexecrec);
    }
    return kcexecrec;
  }

  void ProcessEventAndReturnCommandExecutionsRecordsToUser(ze_event_handle_t event,
                                                           std::vector<uint64_t>* kids) {
    auto cmd_records = CollectCommandExecutionRecordsProcessingEvent(event, kids);
    if (cb_enabled_.acallback && acallback_ != nullptr) {
      acallback_(callback_data_, cmd_records);
    }
    DoCallbackOnGPUOperationCompletion(cmd_records);
  }

  void ProcessCommandsAndReturnCommandExecutionsRecordsToUser(
      std::vector<uint64_t>* kids, ze_event_handle_t event_ready_to_process) {
    std::vector<ZeKernelCommandExecutionRecord> kcexec;
    {
      const std::lock_guard<std::mutex> lock(lock_);
      ProcessCalls(kids, &kcexec, event_ready_to_process);
    }
    if (cb_enabled_.acallback && acallback_ != nullptr) {
      acallback_(callback_data_, kcexec);
    }
    DoCallbackOnGPUOperationCompletion(kcexec);
  }

  // Heavy handed operation - only call if the user's event is signaled and we have to wait for
  // kernel timestamps to be available.
  static bool EnsureTimestampsAvailable(const ZeKernelCommand* command) {
    static constexpr auto kTimeout =
        std::chrono::nanoseconds(std::chrono::microseconds(50)).count();

    bool timestamps_available = true;  // since event is signaled, no need to
                                       // sync unless timestamp query event exists.
    if (!command->timestamp_query_event.Empty() && !command->timestamp_query_event.Ready()) {
      overhead::ScopedOverheadCollector overhead_collector{zeEventHostSynchronize_id};
      auto result = zeEventHostSynchronize(command->timestamp_query_event.Get(), kTimeout);
      timestamps_available = (result == ZE_RESULT_SUCCESS);
      if (!timestamps_available) {
        if (result == ZE_RESULT_NOT_READY) {
          SPDLOG_INFO(
              "Reached timeout of {} ns while trying to synchronize device timestamp event. Data "
              "might be lost.",
              kTimeout);
        }
        SPDLOG_INFO("Unable to synchronize timestamp query event for command {}",
                    static_cast<const void*>(command));
      }
    }
    return timestamps_available;
  }

  bool AbleToProcessCommand(const ZeKernelCommand* command) {
    const bool event_signaled =
        (QueryEventStatusUnlessDestroyed(command->event_self) == ZE_RESULT_SUCCESS);
    //  event_signaled could be the event was reset on device, so check the
    //  timestamp query event if not signaled.
    return event_signaled ? EnsureTimestampsAvailable(command)
                          : command->timestamp_query_event.Ready();
  }

  // Return true if the graph execution was processed (ready and commands processed) or
  // empty/invalid. Helper function to determine whether to skip processing of a graph in the
  // submission list.
  bool TryToProcessBatchedSubmission(
      ZeBatchedExecution* graph_execution, std::vector<uint64_t>* kernel_ids,
      std::vector<ZeKernelCommandExecutionRecord>* kernel_execution_command_records,
      ze_event_handle_t ready_event = nullptr) {
    if (!graph_execution || !graph_execution->completion_event ||
        graph_execution->completion_event->Empty()) {
      SPDLOG_DEBUG(
          "\tInvalid graph execution. Null graph execution or empty/missing completion event. "
          "Command processing skipped.");
      return true;
    }

    // ready_event avoids unnecessary zeEventQueryStatus calls when we know the event is already
    // signaled. Otherwise, check the event status.
    const bool is_signaled =
        (ready_event != nullptr) && (graph_execution->completion_event->Get() == ready_event ||
                                     graph_execution->user_completion_event == ready_event);
    if (is_signaled || graph_execution->completion_event->Ready()) {
      for (const auto& command : graph_execution->commands) {
        if (command) {
          ProcessCallCommand(command.get(), kernel_ids, kernel_execution_command_records,
                             graph_execution);
        } else {
          SPDLOG_DEBUG("\tIgnoring unexpected null command in graph execution.");
        }
      }
      return true;
    }
    return false;
  }

  void ProcessCallEvent(ze_event_handle_t event, std::vector<uint64_t>* kids,
                        std::vector<ZeKernelCommandExecutionRecord>* kcexecrec) {
    // lock is acquired in caller
    // const std::lock_guard<std::mutex> lock(lock_);
    SPDLOG_TRACE("In {}, event: {}", __FUNCTION__, static_cast<const void*>(event));

    ze_result_t status = ZE_RESULT_SUCCESS;
    {
      overhead::ScopedOverheadCollector overhead_collector{zeEventQueryStatus_id};
      status = zeEventQueryStatus(event);
    }
    if (status != ZE_RESULT_SUCCESS) {
      SPDLOG_DEBUG("\tIn {} EventQueryStatus returned: {}, Returning...", __FUNCTION__,
                   static_cast<uint32_t>(status));
      return;
    }

    for (auto it = submitted_commands_.begin(); it != submitted_commands_.end();) {
      if (auto* cmd_ptr = std::get_if<std::shared_ptr<ZeKernelCommand>>(&(*it))) {
        ZeKernelCommand* command = cmd_ptr->get();

        if (!command || !command->event_self) {
          SPDLOG_DEBUG("\tDeleting of unexpected command {} containing zero event.",
                       static_cast<const void*>(command));
          it = submitted_commands_.erase(it);
          continue;
        }

        const bool is_target_event = (command->event_self == event);
        auto ready_to_process_command =
            is_target_event ? EnsureTimestampsAvailable(command) : AbleToProcessCommand(command);

        if (ready_to_process_command) {
          ProcessCallCommand(command, kids, kcexecrec);
          it = submitted_commands_.erase(it);
        } else {
          it++;
        }
      } else if (auto* graph_execution_ptr =
                     std::get_if<std::unique_ptr<ZeBatchedExecution>>(&(*it))) {
        if (TryToProcessBatchedSubmission(graph_execution_ptr->get(), kids, kcexecrec, event)) {
          it = submitted_commands_.erase(it);
        } else {
          ++it;
        }
      } else {
        SPDLOG_WARN("\tUnhandled type of submitted command, deleting it.");
        it = submitted_commands_.erase(it);
      }
    }
  }

  void ProcessCallFence(ze_fence_handle_t fence, std::vector<uint64_t>* kids,
                        std::vector<ZeKernelCommandExecutionRecord>* kcexecrec) {
    // lock is acquired in the caller
    // const std::lock_guard<std::mutex> lock(lock_);
    SPDLOG_TRACE("In {}, fence: {}", __FUNCTION__, static_cast<const void*>(fence));
    ze_result_t status = ZE_RESULT_SUCCESS;
    overhead::Init();
    status = zeFenceQueryStatus(fence);
    overhead_fini(zeFenceQueryStatus_id);
    if (status != ZE_RESULT_SUCCESS) {
      SPDLOG_WARN("\tFence Query Status unsuccessful.");
      return;
    }

    for (auto it = submitted_commands_.begin(); it != submitted_commands_.end();) {
      if (auto* cmd_ptr = std::get_if<std::shared_ptr<ZeKernelCommand>>(&(*it))) {
        ZeKernelCommand* command = cmd_ptr->get();
        if (!command) {
          SPDLOG_DEBUG("\tDeleting unexpected null command.");
          it = submitted_commands_.erase(it);
          continue;
        }

        SPDLOG_TRACE("\tFence Query: {} - {}.", static_cast<const void*>(command),
                     static_cast<const void*>(fence));

        if ((command->fence != nullptr) && (command->fence == fence)) {
          SPDLOG_TRACE("\tFound current fence query {} - {}.", static_cast<const void*>(command),
                       static_cast<const void*>(fence));
          ProcessCallCommand(command, kids, kcexecrec);
          // TODO - check if we need to clean up the fence event
          it = submitted_commands_.erase(it);
          return;
        }
        if (command->event_self != nullptr) {
          if (AbleToProcessCommand(command)) {
            ProcessCallCommand(command, kids, kcexecrec);
            it = submitted_commands_.erase(it);
          } else {
            it++;
          }
        } else {
          SPDLOG_WARN("\tDeleting of unexpected command {} containing zero event.",
                      static_cast<const void*>(command));
          it = submitted_commands_.erase(it);
        }
      } else if (auto* graph_execution_ptr =
                     std::get_if<std::unique_ptr<ZeBatchedExecution>>(&(*it))) {
        if (TryToProcessBatchedSubmission(graph_execution_ptr->get(), kids, kcexecrec)) {
          it = submitted_commands_.erase(it);
        } else {
          ++it;
        }
      } else {
        SPDLOG_WARN("\tUnhandled type of submitted command, deleting it.");
        it = submitted_commands_.erase(it);
      }
    }
  }

  constexpr uint64_t ComputeDuration(uint64_t start, uint64_t end, uint64_t freq, uint64_t mask) {
    return CPUGPUTimeInterpolationHelper::DurationNs(start, end, mask, freq);
  }

  // A skew beyond the sync interval is more than the drift between syncs: the device timer runs
  // slower than the host (as on a simulator, where the sync call itself takes tens of ms, so the
  // extrapolation from the anchor overshoots by far more than the interval) or the clocks are
  // broken. Its records then start at
  // their submit, so say so once per device; the per-record message is compiled out of release
  // builds.
  void WarnOnceOfLargeSkew(ze_device_handle_t device, uint64_t device_start, uint64_t device_sync,
                           uint64_t device_mask, uint64_t device_freq) {
    // The caller holds lock_. The state lives outside the descriptor, which InstrumentGraph
    // copies without lock_.
    if (std::find(large_skew_reported_.begin(), large_skew_reported_.end(), device) !=
        large_skew_reported_.end()) {
      return;
    }
    const auto it = device_descriptors_.find(device);
    if (it == device_descriptors_.end()) {
      return;
    }
    const uint64_t skew_ns =
        CPUGPUTimeInterpolationHelper::SkewNs(device_start, device_sync, device_mask, device_freq);
    const uint64_t sync_delta = it->second.device_sync_delta != 0
                                    ? it->second.device_sync_delta
                                    : CPUGPUTimeInterpolationHelper::kSyncDeltaDefault;
    if (skew_ns <= sync_delta) {
      return;
    }
    large_skew_reported_.push_back(device);
    SPDLOG_WARN(
        "Device {} timer runs behind the host clock (skew of {} ticks): its GPU records start at "
        "their submit, and their start times are approximate",
        static_cast<const void*>(device),
        utils::AposFormat((device_sync - device_start) & device_mask));
  }

  inline void GetHostTime(const ZeKernelCommand* command, const ze_kernel_timestamp_result_t& ts,
                          uint64_t& start, uint64_t& end,
                          ZeBatchedExecution* batched_execution = nullptr) {
    uint64_t device_freq = command->device_timer_frequency_;
    uint64_t device_mask = command->device_timer_mask_;

    uint64_t device_start = ts.global.kernelStart & device_mask;
    uint64_t device_end = ts.global.kernelEnd & device_mask;
    SPDLOG_TRACE(
        "In {}\nBefore applying mask.\nGPU op device time start: {}\n"
        "                     end: {}\n"
        "After applying mask.\nGPU op device time start: {}\n"
        "                     end: {}",
        __func__, utils::AposFormat(ts.global.kernelStart), utils::AposFormat(ts.global.kernelEnd),
        utils::AposFormat(device_start), utils::AposFormat(device_end));

    // Why submit_time_device_ and time_shift ?
    //
    // - All times reported by PTI_VIEW in CPU (aka Host) timescale
    // - However GPU "commands" (kernel & memory transfers) start/end reported in GPU timescale
    // - There is significant time drift between CPU and GPU, so to cope with it, we need to
    // "sync" often calling zeDeviceGetGlobalTimestamps,
    //  where command->submit_time_device_ comes with GPU time
    //        command->submit_time         comes with CPU time
    //
    // "sync" points are made around "command(s)" submit to GPU:
    // - at Enter to CommandListAppendLaunch<...>  time for an Immediate Command List
    // - at Enter to CommandQueueExecuteCommandLists for not Immediate CommandLists

    //  GPU time mask applied to the GPU time to remove some spurious bits (in case they made
    //  there)
    uint64_t raw_device_time = 0;
    uint64_t raw_submit_time = 0;
    uint64_t api_start_time = 0;

    if (batched_execution) {
      raw_device_time = batched_execution->submit_time_device;
      raw_submit_time = batched_execution->submit_time_host;
      api_start_time = batched_execution->api_start_host;
    } else {
      raw_device_time = command->submit_time_device_;
      raw_submit_time = command->submit_time;
      api_start_time = command->api_start_time;
    }

    uint64_t device_submit_time = (raw_device_time & device_mask);

    if (device_start != 0ULL || device_end != 0ULL) {
      // typically both stamps are non-zero, but could be [rare] a case when one of them is zero
      // due to timer overflow

      // time_shift calculated in GPU scale between sync point and GPU command start,
      // then it recalculated to CPU timescale units
      const auto shift = CPUGPUTimeInterpolationHelper::ShiftFromSyncPoint(
          device_start, device_submit_time, device_mask, device_freq);
      if (shift.skew) {
        SPDLOG_DEBUG("In {} detected sync skew case, device_start: {}, device_submit_time: {}",
                     __func__, utils::AposFormat(device_start),
                     utils::AposFormat(device_submit_time));
        WarnOnceOfLargeSkew(command->device, device_start, device_submit_time, device_mask,
                            device_freq);
      }
      uint64_t time_shift = shift.ns;

      // GPU command duration recalculated to CPU time scale units
      uint64_t duration = ComputeDuration(device_start, device_end, device_freq, device_mask);

      // here GPU command start and end (on GPU) are calculated in CPU timescale
      start = raw_submit_time + time_shift;
      if (shift.skew) {
        // The sync point is taken before the submitting call starts, so a command started at it
        // would start before that call.
        start = (std::max)(start, api_start_time);
      }
      end = start + duration;
    } else {
      // This processes the case when for some reason a profiling event was not ready (not signaled)
      // and we have not received GPU timestamps - so we zeroed them out.
      // Such "pathological" GPU op records could be easily spotted in the result trace.
      start = raw_submit_time;
      end = raw_submit_time;
    }
  }

  void ProcessCallTimestamp(const ZeKernelCommand* command,
                            const ze_kernel_timestamp_result_t& timestamp, int tile,
                            bool /*in_summary*/,
                            std::vector<ZeKernelCommandExecutionRecord>* kcexecrec,
                            ZeBatchedExecution* batched_execution = nullptr) {
    SPDLOG_TRACE("In {}", __FUNCTION__);
    uint64_t host_start = 0;
    uint64_t host_end = 0;
    GetHostTime(command, timestamp, host_start, host_end, batched_execution);
    PTI_ASSERT(host_start <= host_end);

    std::string name = command->props.name;

    PTI_ASSERT(!name.empty());

    if (kcexecrec && acallback_) {
      SPDLOG_TRACE("Processing callback rec: {}", name);
      ZeKernelCommandExecutionRecord rec = {};

      rec.kid_ = command->kernel_id;
      rec.tid_ = command->tid;

      rec.cid_ = batched_execution && batched_execution->graph_correlation_id
                     ? static_cast<uint32_t>(batched_execution->graph_correlation_id)
                     : command->corr_id_;
      rec.callback_id_ = command->callback_id_;
      rec.append_time_ = command->append_time;
      rec.submit_time_ =
          batched_execution ? batched_execution->submit_time_host : command->submit_time;
      rec.start_time_ = host_start;
      rec.end_time_ = host_end;
      auto oi = std::make_pair(static_cast<uint32_t>(-1), static_cast<uint32_t>(-1));
      const auto oi_it = queue_ordinal_index_map_.find(command->queue);
      if (oi_it != queue_ordinal_index_map_.end()) {
        oi = oi_it->second;
      } else {
        SPDLOG_DEBUG("In {} no engine ordinal/index known for queue: {}, command: {}", __FUNCTION__,
                     static_cast<const void*>(command->queue), name);
      }
      rec.engine_ordinal_ = oi.first;
      rec.engine_index_ = oi.second;
      rec.tile_ = tile;
      auto it = device_descriptors_.find(command->device);
      PTI_ASSERT(it != device_descriptors_.end());
      // CopyDeviceUuid below may insert into device_descriptors_: a rehash invalidates `it`, but
      // not a reference to the element.
      const ZeDeviceDescriptor& device_desc = it->second;
      rec.pci_prop_ = device_desc.pci_properties;
      rec.name_ = std::move(name);
      rec.queue_ = command->queue;
      rec.device_ = command->device;
      rec.memory_route_ = command->props.route;
      rec.num_wait_events_ = command->num_wait_events;
      rec.result_ = static_cast<uint32_t>(command->result_);
      if (command->props.src_device != nullptr) {
        CopyDeviceUuid(command->props.src_device, static_cast<uint8_t*>(rec.src_device_uuid));
      }
      if (command->props.dst_device != nullptr) {
        CopyDeviceUuid(command->props.dst_device, static_cast<uint8_t*>(rec.dst_device_uuid));
      }

      if ((tile >= 0) && (device_map_.count(command->device) == 1) &&
          !device_map_[command->device].empty()) {  // Implicit Scaling
        rec.implicit_scaling_ = true;
      } else {
        rec.implicit_scaling_ = false;
      }

      rec.command_type_ = command->props.type;
      if (command->props.type == KernelCommandType::kMemory) {
        rec.exec_device_ = command->device;
        rec.exec_pci_prop_ = device_desc.pci_properties;
        std::copy_n(device_desc.uuid.id, ZE_MAX_DEVICE_UUID_SIZE, rec.exec_device_uuid);
        rec.device_ = command->props.src_device;
        rec.dst_device_ = command->props.dst_device;
        if (command->props.src_device != nullptr) {
          auto dev_it = device_descriptors_.find(command->props.src_device);
          PTI_ASSERT(dev_it != device_descriptors_.end());
          rec.pci_prop_ = dev_it->second.pci_properties;
        }
        if (command->props.dst_device != nullptr) {
          auto dev_it = device_descriptors_.find(command->props.dst_device);
          PTI_ASSERT(dev_it != device_descriptors_.end());
          rec.dst_pci_prop_ = dev_it->second.pci_properties;
        }
        if (command->props.bytes_transferred > 0) {
          rec.bytes_xfered_ = command->props.bytes_transferred;
        } else if (command->props.value_size > 0) {
          rec.value_set_ = command->props.value_size;
        }
      }

      rec.context_ = command->context;

      if (command->props.type == KernelCommandType::kKernel) {
        rec.group_count_ = command->props.group_count;
        rec.group_size_ = command->props.group_size;
        rec.max_subgroup_size_ = static_cast<uint32_t>(command->props.simd_width);
        rec.local_mem_size_ = command->props.local_mem_size;
        rec.private_mem_size_ = command->props.private_mem_size;
        rec.spill_mem_size_ = command->props.spill_mem_size;
        rec.registers_per_hw_thread_ = command->props.registers_per_hw_thread;
        rec.sycl_node_id_ = command->sycl_node_id_;
        rec.sycl_queue_id_ = command->sycl_queue_id_;
        rec.sycl_invocation_id_ = command->sycl_invocation_id_;
        rec.sycl_task_begin_time_ = command->sycl_task_begin_time_;
        // rec.sycl_task_end_time_ = command->sycl_task_end_time_;
        rec.sycl_enqk_begin_time_ = command->sycl_enqk_begin_time_;

        // rec.sycl_enqk_end_time_ = sycl_data_kview.sycl_enqk_end_time_;

        rec.source_file_name_ = command->source_file_name_;
        rec.source_line_number_ = command->source_line_number_;
        if (command->device != nullptr) {
          CopyDeviceUuid(command->device, static_cast<uint8_t*>(rec.src_device_uuid));
        }
      }
      if (command->props.type == KernelCommandType::kMemory) {
        rec.sycl_node_id_ = command->sycl_node_id_;
        rec.sycl_queue_id_ = command->sycl_queue_id_;
        rec.sycl_invocation_id_ = command->sycl_invocation_id_;
        rec.sycl_task_begin_time_ = command->sycl_task_begin_time_;
        // rec.sycl_task_end_time_ = command->sycl_task_end_time_;
        rec.source_file_name_ = command->source_file_name_;
        rec.source_line_number_ = command->source_line_number_;
      }

      kcexecrec->push_back(std::move(rec));
    }
  }

  void ProcessCallCommand(ZeKernelCommand* command, std::vector<uint64_t>* kids,
                          std::vector<ZeKernelCommandExecutionRecord>* kcexecrec,
                          ZeBatchedExecution* batched_execution = nullptr) {
    SPDLOG_TRACE("In {} command kid: {}", __FUNCTION__, command->kernel_id);
    if (kids) {
      kids->push_back(command->kernel_id);
    }

    ze_kernel_timestamp_result_t timestamp{};

    ze_event_handle_t event_to_query = command->event_self;
    // In most cases event_swap present for Local collection,
    // but since introduction UR V2, where UR uses counter-based events by default
    // - for all modes PTI uses the same event_swap flow
    const bool using_swap_event = (command->event_swap.Get() != nullptr);
    if (using_swap_event) {
      event_to_query = command->event_swap.Get();
    }
    ze_result_t status = ZE_RESULT_SUCCESS;
    SPDLOG_TRACE("\tQuery KernelTimestamp on event: {}", static_cast<const void*>(event_to_query));
    if (!command->timestamp) {
      overhead::ScopedOverheadCollector overhead_collector{zeEventQueryKernelTimestamp_id};
      status = zeEventQueryKernelTimestamp(event_to_query, &timestamp);
    } else {
      timestamp = *command->timestamp;
    }

    if (status != ZE_RESULT_SUCCESS) {
      // sporadic - smth wrong with event from time to time
      // TODO: watch for it and investigate
      SPDLOG_WARN("In {}, zeEventQueryKernelTimestamp returned: {} for event: {} command type: {}",
                  __FUNCTION__, static_cast<uint32_t>(status),
                  static_cast<const void*>(event_to_query),
                  static_cast<uint32_t>(command->props.type));
      // zero-ing timestamp (although test shows that when Query failed - it not changed,
      // so stays zero in this code - but to make sure)
      // then later in ProcessCallTimestamp - Zero timestamp signals about this issue
      // and further if GPU record has Zero duration - it tells that PTI was not able to capture
      // GPU duration
      timestamp = {{0ULL, 0ULL}, {0ULL, 0ULL}};
    }

    ProcessCallTimestamp(command, timestamp, -1, true, kcexecrec, batched_execution);

    // Reset events that signal timestamp availability, but don't allow them to be re-issued until
    // the command list is reset or destroyed.
    bool reset_result = command->event_swap.ResetSignal();

    if (!reset_result) {
      SPDLOG_WARN("Failed to reset swap event for command {}, event: {}",
                  static_cast<const void*>(command),
                  static_cast<const void*>(command->event_swap.Get()));
    }

    if (!using_swap_event) {
      event_cache_.ResetEvent(command->event_self);
    }
    reset_result = command->timestamp_query_event.ResetSignal();
    if (!reset_result) {
      SPDLOG_WARN("Failed to reset timestamp event for command {}, event: {}",
                  static_cast<const void*>(command),
                  static_cast<const void*>(command->timestamp_query_event.Get()));
    }
  }

  void ProcessCalls(std::vector<uint64_t>* kids,
                    std::vector<ZeKernelCommandExecutionRecord>* kcexecrec,
                    ze_event_handle_t event_ready_to_process) {
    SPDLOG_TRACE("In {} Kernel command list size: {}", __FUNCTION__, submitted_commands_.size());
    // lock is acquired in the caller
    // const std::lock_guard<std::mutex> lock(lock_);
    //
    auto it = submitted_commands_.begin();
    while (it != submitted_commands_.end()) {
      if (auto* cmd_ptr = std::get_if<std::shared_ptr<ZeKernelCommand>>(&(*it))) {
        auto* command = cmd_ptr->get();
        if (!command || !command->event_self) {
          SPDLOG_DEBUG("\tDeleting of unexpected command {} containing zero event.",
                       static_cast<const void*>(command));
          it = submitted_commands_.erase(it);
          continue;
        }

        if (AbleToProcessCommand(command)) {
          ProcessCallCommand(command, kids, kcexecrec);
          it = submitted_commands_.erase(it);
        } else {
          ++it;
        }
      } else if (auto* graph_execution_ptr =
                     std::get_if<std::unique_ptr<ZeBatchedExecution>>(&(*it))) {
        if (TryToProcessBatchedSubmission(graph_execution_ptr->get(), kids, kcexecrec,
                                          event_ready_to_process)) {
          it = submitted_commands_.erase(it);
        } else {
          ++it;
        }
      } else {
        SPDLOG_WARN("\tUnhandled type of submitted command, deleting it.");
        it = submitted_commands_.erase(it);
      }
    }
  }

  void CreateCommandListInfo(ze_command_list_handle_t command_list, ze_context_handle_t context,
                             ze_device_handle_t device, std::pair<uint32_t, uint32_t>& oi_pair,
                             bool immediate) {
    const std::lock_guard<std::mutex> lock(lock_);

    // exclusive lock of command_list_map_   as we are changing it ("writing" to it)
    // all other accesses to it ("reading") would be protected by shared_lock
    {
      const std::lock_guard<std::shared_mutex> cl_list_lock(command_list_map_mutex_);
      if (command_list_map_.count(command_list)) {
        ZeCommandListInfo& command_list_info = command_list_map_[command_list];
        if (command_list_info.immediate) {
          queue_ordinal_index_map_.erase(reinterpret_cast<ze_command_queue_handle_t>(command_list));
        }
        ReleaseInstrumentedCommandList(command_list_info);
        command_list_map_.erase(command_list);
      }

      PTI_ASSERT(device_descriptors_.count(device) != 0);
      auto cmdlist_intro = device_descriptors_[device].cmdlist_introspection;

      ze_command_list_flags_t command_list_info_flags = ZE_COMMAND_LIST_FLAG_FORCE_UINT32;
      {
        overhead::ScopedOverheadCollector overhead_collector{zeCommandListGetFlags_id};
        auto flag_result =
            l0_wrapper_.w_zeCommandListGetFlags(command_list, &command_list_info_flags);

        if (cmdlist_intro.has_value() && flag_result != ZE_RESULT_SUCCESS) {
          flag_result =
              cmdlist_intro->ze_command_list_get_flags(command_list, &command_list_info_flags);
          if (flag_result != ZE_RESULT_SUCCESS) {
            SPDLOG_DEBUG("Failed to get command list flags for command list {}, status: {:x}",
                         static_cast<const void*>(command_list),
                         static_cast<uint32_t>(flag_result));
            command_list_info_flags = ZE_COMMAND_LIST_FLAG_FORCE_UINT32;
          }
        }
      }

      ze_command_queue_flags_t immediate_command_list_flags = ZE_COMMAND_QUEUE_FLAG_FORCE_UINT32;
      if (immediate) {
        overhead::ScopedOverheadCollector overhead_collector2{zeCommandListImmediateGetFlags_id};
        const auto immediate_result = l0_wrapper_.w_zeCommandListImmediateGetFlags(
            command_list, &immediate_command_list_flags);
        if (immediate_result != ZE_RESULT_SUCCESS) {
          SPDLOG_DEBUG(
              "Failed to get immediate command list flags for command list {}, status: {:x}",
              static_cast<const void*>(command_list), static_cast<uint32_t>(immediate_result));
          immediate_command_list_flags = ZE_COMMAND_QUEUE_FLAG_FORCE_UINT32;
        }
      }

      command_list_map_[command_list] = {std::vector<std::shared_ptr<ZeKernelCommand>>(),
                                         context,
                                         device,
                                         immediate,
                                         false,
                                         oi_pair,
                                         command_list_info_flags,
                                         immediate_command_list_flags,
                                         command_list,
                                         nullptr};
    }

    if (immediate) {
      if (queue_ordinal_index_map_.count(
              reinterpret_cast<ze_command_queue_handle_t>(command_list)) == 0) {
        queue_ordinal_index_map_[reinterpret_cast<ze_command_queue_handle_t>(command_list)] =
            oi_pair;
      }
    }
  }

  void CleanEventsAssociatedWithCommandsInList(
      std::vector<std::shared_ptr<ZeKernelCommand>>& commands) {
    for (auto& cmd : commands) {
      if (collection_mode_ != ZeCollectionMode::kLocal) {
        event_cache_.ReleaseEvent(cmd->event_self);
      }
    }
  }

  static void ReleaseCommandList(ze_command_list_handle_t command_list) {
    if (!command_list) {
      return;
    }
    overhead::ScopedOverheadCollector overhead_collector{zeCommandListDestroy_id};
    auto status = zeCommandListDestroy(command_list);
    if (status != ZE_RESULT_SUCCESS) {
      SPDLOG_WARN("Failed to destroy command list {}, status: {:x}",
                  static_cast<const void*>(command_list), static_cast<uint32_t>(status));
    }
  }

  static void ReleaseInstrumentedCommandList(ZeCommandListInfo& command_list_info) {
    ReleaseCommandList(command_list_info.instrumented_command_list);
    command_list_info.instrumented_command_list = nullptr;
  }

  void ResetCommandListInfo(ZeCommandListInfo& command_list_info) {
    CleanEventsAssociatedWithCommandsInList(command_list_info.appended_commands);
    command_list_info.appended_commands.clear();
    command_list_info.closed = false;
    ReleaseInstrumentedCommandList(command_list_info);
  }

  void ResetCommandList(ze_command_list_handle_t command_list) {
    const std::lock_guard<std::mutex> lock(lock_);
    const std::lock_guard<std::shared_mutex> cl_list_lock(command_list_map_mutex_);
    auto cmd_list_iter = command_list_map_.find(command_list);
    if (cmd_list_iter != command_list_map_.end()) {
      ResetCommandListInfo(cmd_list_iter->second);
    }
  }

  void DestroyCommandList(ze_command_list_handle_t command_list) {
    const std::lock_guard<std::mutex> lock(lock_);
    const std::lock_guard<std::shared_mutex> cl_list_lock(command_list_map_mutex_);
    auto cmd_list_iter = command_list_map_.find(command_list);
    if (cmd_list_iter != command_list_map_.end()) {
      if (cmd_list_iter->second.immediate) {
        auto queue_ordinal_index_map_iter = queue_ordinal_index_map_.find(
            reinterpret_cast<ze_command_queue_handle_t>(command_list));
        if (queue_ordinal_index_map_iter != queue_ordinal_index_map_.end()) {
          queue_ordinal_index_map_.erase(queue_ordinal_index_map_iter);
        }
      }
      CleanEventsAssociatedWithCommandsInList(cmd_list_iter->second.appended_commands);
      ReleaseInstrumentedCommandList(cmd_list_iter->second);
      command_list_map_.erase(cmd_list_iter);
    }
  }

  void ClearCommandListMap() {
    const std::lock_guard<std::mutex> lock(lock_);
    const std::lock_guard<std::shared_mutex> cl_list_lock(command_list_map_mutex_);
    for (auto& [command_list, info] : command_list_map_) {
      if (info.immediate) {
        queue_ordinal_index_map_.erase(reinterpret_cast<ze_command_queue_handle_t>(command_list));
      }
      CleanEventsAssociatedWithCommandsInList(info.appended_commands);
      ReleaseInstrumentedCommandList(info);
    }
    command_list_map_.clear();
  }

  void PrepareToExecuteCommandLists(ze_command_list_handle_t* command_lists,
                                    uint32_t command_list_count, ze_command_queue_handle_t queue,
                                    ze_fence_handle_t fence) {
    uint64_t host_time_sync = 0;
    uint64_t device_time_sync = 0;

    // TODO Consider taking only one Timestamp for all command lists
    // as all those are in one queue and on one device
    /*
        auto it = command_queues_.find(queue);
        PTI_ASSERT(it != command_queues_.end());
        ze_device_handle_t device = it->second.device_;
        PTI_ASSERT(nullptr != device);
        ze_result_t status = zeDeviceGetGlobalTimestamps(device, &host_time_sync,
       &device_time_sync); PTI_ASSERT(status == ZE_RESULT_SUCCESS);
    */

    for (uint32_t i = 0; i < command_list_count; ++i) {
      ze_command_list_handle_t clist = command_lists[i];
      PTI_ASSERT(clist != nullptr);

      auto& info = GetCommandListInfo(clist);
      std::lock_guard<std::shared_mutex> cl_list_lock(command_list_map_mutex_);
      auto dev_it = device_descriptors_.find(info.device);
      const auto visitor_extension_available =
          (dev_it != device_descriptors_.end() && dev_it->second.visit.has_value());
      if (visitor_extension_available && info.appended_commands.empty()) {
        if (!info.instrumented_command_list) {
          ze_command_list_handle_t clist_for_visit = nullptr;
          ze_command_list_desc_t desc{};
          desc.stype = ZE_STRUCTURE_TYPE_COMMAND_LIST_DESC;
          desc.pNext = nullptr;

          uint32_t ordinal = 0;
          ze_result_t ord_status = ZE_RESULT_SUCCESS;

          {
            overhead::ScopedOverheadCollector overhead_coll{zeCommandListGetOrdinal_id};
            ord_status = l0_wrapper_.w_zeCommandListGetOrdinal(clist, &ordinal);
          }
          if (ord_status != ZE_RESULT_SUCCESS) {
            SPDLOG_WARN("Failed to query ordinal for command list {}, status: {}, skipping visit",
                        static_cast<const void*>(clist), static_cast<uint32_t>(ord_status));
          } else {
            desc.commandQueueGroupOrdinal = ordinal;
            desc.flags = (info.flags == ZE_COMMAND_LIST_FLAG_FORCE_UINT32)
                             ? ze_command_list_flags_t{0}
                             : info.flags;
            overhead::ScopedOverheadCollector overhead_collector{zeCommandListCreate_id};
            auto create_status =
                zeCommandListCreate(info.context, info.device, &desc, &clist_for_visit);
            if (create_status != ZE_RESULT_SUCCESS || clist_for_visit == nullptr) {
              SPDLOG_WARN(
                  "Failed to create command list for visit, status: {}, skipping visit for "
                  "this command list. Flags {}",
                  static_cast<uint32_t>(create_status), desc.flags);
            } else {
              info.instrumented_command_list = clist_for_visit;
            }
          }
        }
        try {
          if (info.instrumented_command_list && info.appended_commands.empty()) {
            auto visitor = ZeCommandVisitor{*dev_it->second.visit, &event_pool_manager_};
            auto [commands, result] =
                visitor.Visit(dev_it->second, info, clist, info.instrumented_command_list);
            if (result == ZE_RESULT_SUCCESS) {
              SPDLOG_TRACE(
                  "Found {} commands in command list {} during visit. Instrumented Command List {}",
                  commands.size(), static_cast<const void*>(clist),
                  static_cast<const void*>(info.instrumented_command_list));
              ze_result_t close_status = ZE_RESULT_SUCCESS;
              {
                overhead::ScopedOverheadCollector overhead_collector{zeCommandListClose_id};
                close_status = zeCommandListClose(info.instrumented_command_list);
              }
              if (close_status == ZE_RESULT_SUCCESS) {
                info.appended_commands = std::move(commands);
              } else {
                SPDLOG_INFO("Failed to close instrumented command list {}, status: {:x}",
                            static_cast<const void*>(info.instrumented_command_list),
                            static_cast<uint32_t>(close_status));
                ZeCollector::ReleaseInstrumentedCommandList(info);
              }
            } else {
              SPDLOG_INFO(
                  "Failed to visit command list {}, status: {:x}, skipping visit for this "
                  "command list.",
                  static_cast<const void*>(clist), static_cast<uint32_t>(result));
              ZeCollector::ReleaseInstrumentedCommandList(info);
            }
          }
        } catch (const std::exception& e) {
          SPDLOG_ERROR("Exception occurred during command list visit for command list {}: {}",
                       static_cast<const void*>(clist), e.what());
          ZeCollector::ReleaseInstrumentedCommandList(info);
        } catch (...) {
          SPDLOG_ERROR("Unknown exception occurred during command list visit for command list {}",
                       static_cast<const void*>(clist));
          ZeCollector::ReleaseInstrumentedCommandList(info);
        }
      }

      if (info.appended_commands.empty() && !visitor_extension_available) {
        SPDLOG_INFO(
            "Command list {} submitted with no PTI tracking: visitor extension "
            "unavailable and no commands captured via tracer.",
            static_cast<const void*>(clist));
      }

      // as all command lists submitted to the execution into queue - they are not immediate
      PTI_ASSERT(!info.immediate);
      PTI_ASSERT(info.device != nullptr);
      ze_result_t status = GetDeviceTimestamps(info.device, &host_time_sync, &device_time_sync);
      PTI_ASSERT(status == ZE_RESULT_SUCCESS);

      for (auto it = info.appended_commands.begin(); it != info.appended_commands.end(); it++) {
        ZeKernelCommand* command = (*it).get();
        if (!command->tid) {
          command->tid = PidTidInfo::Get().tid;
        }
        command->queue = queue;
        command->submit_time = host_time_sync;
        command->submit_time_device_ = device_time_sync;

        PTI_ASSERT(command->append_time <= command->submit_time);
        command->fence = fence;
      }
    }
  }

  void SwapCommandListsWithInstrumentedCommandLists(
      ze_command_list_handle_t* old_command_lists, uint32_t command_list_count,
      void** instance_data, ze_command_list_handle_t** executed_command_lists) {
    auto* new_command_lists = new ze_command_list_handle_t[command_list_count];
    bool any_swapped = false;
    {
      std::shared_lock<std::shared_mutex> cl_list_lock(command_list_map_mutex_);
      for (uint32_t i = 0; i < command_list_count; ++i) {
        auto info_it = command_list_map_.find(old_command_lists[i]);
        if (info_it != command_list_map_.end() &&
            info_it->second.instrumented_command_list != nullptr) {
          new_command_lists[i] = info_it->second.instrumented_command_list;
          any_swapped = true;
        } else {
          new_command_lists[i] = old_command_lists[i];
        }
      }
    }

    if (any_swapped) {
      *instance_data = old_command_lists;
      *executed_command_lists = new_command_lists;
    } else {
      *instance_data = nullptr;
      delete[] new_command_lists;
    }
  }

  void DisabledSwapCommandListsWithInstrumentedCommandLists(ze_command_list_handle_t*, uint32_t,
                                                            void**, ze_command_list_handle_t**) {
    return;
  }

  // api_start_time: when the submitting call started, after its sync point (see GetHostTime).
  void PostSubmitKernelCommands(ze_command_list_handle_t* command_lists,
                                uint32_t command_list_count, std::vector<uint64_t>* kids,
                                uint64_t api_start_time) {
    for (uint32_t i = 0; i < command_list_count; ++i) {
      ze_command_list_handle_t clist = command_lists[i];
      PTI_ASSERT(clist != nullptr);
      ZeCommandListInfo& info = GetCommandListInfo(clist);

      // Needs to go after GetCommandListInfo and before cl_list_lock to avoid deadlocks.
      const std::lock_guard<std::mutex> lock(lock_);

      // info is a reference to an element in this map, which we're modifying here.
      const std::lock_guard<std::shared_mutex> cl_list_lock(command_list_map_mutex_);
      // as all command lists submitted to the execution into queue - they are not immediate
      PTI_ASSERT(!info.immediate);
      for (auto it = info.appended_commands.begin(); it != info.appended_commands.end(); it++) {
        ZeKernelCommand* command = (*it).get();
        if (kids) {
          kids->push_back(command->kernel_id);
        }
        command->api_start_time = api_start_time;
        submitted_commands_.push_back(*it);
      }
    }
  }

  ze_context_handle_t GetCommandListContext(ze_command_list_handle_t command_list) {
    PTI_ASSERT(command_list != nullptr);
    const ZeCommandListInfo& command_list_info = GetCommandListInfoConst(command_list);
    return command_list_info.context;
  }

  ze_device_handle_t GetCommandListDevice(ze_command_list_handle_t command_list) {
    PTI_ASSERT(command_list != nullptr);
    const ZeCommandListInfo& command_list_info = GetCommandListInfoConst(command_list);
    return command_list_info.device;
  }

  bool IsCommandListImmediate(ze_command_list_handle_t command_list) {
    const ZeCommandListInfo& command_list_info = GetCommandListInfoConst(command_list);
    return command_list_info.immediate;
  }

  bool IsCommandListInOrder(ze_command_list_handle_t command_list) {
    {
      std::shared_lock lock1(command_list_map_mutex_);
      auto cmd_list_it = command_list_map_.find(command_list);
      if (cmd_list_it != command_list_map_.end()) {
        return IsInOrder(cmd_list_it->second);
      }
    }
    if (RebuildCommandListInfo(command_list) != ZE_RESULT_SUCCESS) {
      return false;
    }
    std::shared_lock lock2(command_list_map_mutex_);
    auto new_cmd_list_it = command_list_map_.find(command_list);
    if (new_cmd_list_it == command_list_map_.end()) {
      return false;  // extremely rare case, the entry should be rebuilt.
    }
    return IsInOrder(new_cmd_list_it->second);
  }

  void AddImage(ze_image_handle_t image, size_t size) {
    // PTI_ASSERT(image != nullptr);
    const std::lock_guard<std::mutex> lock(lock_);
    image_size_map_[image] = size;
  }

  void RemoveImage(ze_image_handle_t image) {
    // PTI_ASSERT(image != nullptr);
    const std::lock_guard<std::mutex> lock(lock_);
    image_size_map_.erase(image);
  }

  size_t GetImageSize(ze_image_handle_t image) {
    // PTI_ASSERT(image != nullptr);
    const std::lock_guard<std::mutex> lock(lock_);
    if (image_size_map_.count(image) == 1) {
      return image_size_map_[image];
    }
    return 0;
  }

  void AddKernelGroupSize(ze_kernel_handle_t kernel, const ZeKernelGroupSize& group_size) {
    // PTI_ASSERT(kernel != nullptr);
    const std::lock_guard<std::mutex> lock(lock_);
    kernel_group_size_map_[kernel] = group_size;
  }

  void RemoveKernelGroupSize(ze_kernel_handle_t kernel) {
    // PTI_ASSERT(kernel != nullptr);
    const std::lock_guard<std::mutex> lock(lock_);
    kernel_group_size_map_.erase(kernel);
  }

  void ClearKernelGroupSizes() {
    const std::lock_guard<std::mutex> lock(lock_);
    kernel_group_size_map_.clear();
  }

  ZeKernelGroupSize GetKernelGroupSize(ze_kernel_handle_t kernel) {
    // PTI_ASSERT(kernel != nullptr);
    const std::lock_guard<std::mutex> lock(lock_);
    if (kernel_group_size_map_.count(kernel) == 0) {
      return {0, 0, 0};
    }
    return kernel_group_size_map_[kernel];
  }

  template <pti_api_id_driver_levelzero E>
  ZeKernelCommandExecutionRecord MakeSyncRecord(
      std::string_view name, ze_event_pool_handle_t event_pool, ze_event_handle_t event,
      ze_context_handle_t context, ze_command_queue_handle_t queue,
      ze_command_list_handle_t command_list, uint64_t corr_id, ze_result_t result) {
    ZeKernelCommandExecutionRecord rec = {};
    if (IsIntrospectionCapable()) {
      if (event && event_pool == nullptr) {
        // TODO(PTI): Counter-based events no longer need an event pool, it may be a good idea to
        // check if the event is counter-based and skip this call in that case.
        auto status = l0_wrapper_.w_zeEventGetEventPool(event, &event_pool);
        if (status != ZE_RESULT_SUCCESS) {
          SPDLOG_DEBUG("Failed to get event pool for event {}, result: {:x}",
                       static_cast<const void*>(event), static_cast<uint32_t>(status));
          event_pool = nullptr;
        }
      }
      if (event_pool && context == nullptr) {
        auto status = l0_wrapper_.w_zeEventPoolGetContextHandle(event_pool, &context);
        if (status != ZE_RESULT_SUCCESS) {
          SPDLOG_DEBUG("Failed to get context for event pool {}, result: {:x}",
                       static_cast<const void*>(event_pool), static_cast<uint32_t>(status));
          context = nullptr;
        }
      }
      if (command_list && context == nullptr) {
        auto status = l0_wrapper_.w_zeCommandListGetContextHandle(command_list, &context);
        if (status != ZE_RESULT_SUCCESS) {
          SPDLOG_DEBUG("Failed to get context for command list {}, result: {:x}",
                       static_cast<const void*>(command_list), static_cast<uint32_t>(status));
          context = nullptr;
        }
      }
    }
    rec.name_ = name;
    rec.tid_ = PidTidInfo::Get().tid;
    rec.start_time_ = ze_instance_data.start_time_host;
    rec.end_time_ = ze_instance_data.end_time_host;
    rec.context_ = context;
    rec.queue_ = queue;
    rec.event_ = event;
    rec.cid_ = corr_id;
    rec.result_ = static_cast<uint32_t>(result);
    rec.callback_id_ = E;
    rec.command_type_ = KernelCommandType::kCommand;
    return rec;
  }

  // Callbacks
  static void OnEnterEventPoolCreate(ze_event_pool_create_params_t* params, void* global_data,
                                     void** instance_data) {
    const ze_event_pool_desc_t* desc = *(params->pdesc);
    if (desc == nullptr) {
      return;
    }
    auto* collector = static_cast<ZeCollector*>(global_data);
    if (collector->collection_mode_ == ZeCollectionMode::kLocal) {
      return;
    }

    if (desc->flags & ZE_EVENT_POOL_FLAG_IPC) {
      // TODO Might need special processing of such pool
      SPDLOG_DEBUG("In {} skipping IPC event pool", __func__);
      return;
    }

    ze_event_pool_desc_t* profiling_desc = nullptr;

    // Creating timestamp enabled description only for non-counter-based event pool
    // where pNext == nullptr
    if (desc->pNext == nullptr) {
      profiling_desc = new ze_event_pool_desc_t;
      PTI_ASSERT(profiling_desc != nullptr);
      profiling_desc->stype = desc->stype;
      // PTI_ASSERT(profiling_desc->stype == ZE_STRUCTURE_TYPE_EVENT_POOL_DESC);
      profiling_desc->pNext = desc->pNext;
      profiling_desc->flags = desc->flags;

      profiling_desc->flags |= ZE_EVENT_POOL_FLAG_KERNEL_TIMESTAMP;
      profiling_desc->flags |= ZE_EVENT_POOL_FLAG_HOST_VISIBLE;
      profiling_desc->count = desc->count;
      *(params->pdesc) = profiling_desc;
      SPDLOG_DEBUG("In {} overwrote pool description", __func__);
    }

    *instance_data = profiling_desc;
  }

  static void OnExitEventPoolCreate(ze_event_pool_create_params_t* params, ze_result_t /*result*/,
                                    void* global_data, void** instance_data) {
    ZeCollector* collector = static_cast<ZeCollector*>(global_data);

    // this might be original desc or desc that we created
    const ze_event_pool_desc_t* passed_desc = *(params->pdesc);

    ze_event_pool_desc_t* desc = static_cast<ze_event_pool_desc_t*>(*instance_data);

    const ze_event_pool_handle_t pool = **(params->pphEventPool);
    SPDLOG_DEBUG("In {} pool: {}\n\tcleaned up the profiling_desc", __func__,
                 static_cast<const void*>(pool));

    // A non-null pNext indicates that this event pool uses an extension
    // structure for counter-based profiling (implementation-specific
    // convention used as a proxy here).
    collector->event_pools_observer_.Add(
        pool, *(params->phContext), passed_desc->flags,
        (passed_desc->pNext != nullptr) ? EventPoolType::kCounterBased : EventPoolType::kRegular);

    if (desc != nullptr) {
      delete desc;
    }
  }

  static void OnExitEventPoolDestroy(ze_event_pool_destroy_params_t* params, ze_result_t /*result*/,
                                     void* global_data, void** /*instance_data*/) {
    ZeCollector* collector = static_cast<ZeCollector*>(global_data);

    const ze_event_pool_handle_t pool = *(params->phEventPool);
    SPDLOG_DEBUG("In {} pool: {}\n\tcleaned up the profiling_desc", __func__,
                 static_cast<const void*>(pool));

    collector->event_pools_observer_.ClearPool(pool);
  }

  static void OnEnterEventDestroy(ze_event_destroy_params_t* params, void* global_data,
                                  void** /*instance_data*/, std::vector<uint64_t>* kids) {
    SPDLOG_TRACE("In {} event: {}", __FUNCTION__, static_cast<const void*>(*(params->phEvent)));
    if (*params->phEvent == nullptr) {
      return;
    }
    auto* const collector = static_cast<ZeCollector*>(global_data);
    collector->ProcessEventAndReturnCommandExecutionsRecordsToUser(*params->phEvent, kids);

    // only events that managed by collector should be taken care
    if (ZeCollectionMode::kLocal == collector->collection_mode_) {
      const std::lock_guard<std::mutex> lock(collector->lock_);
      collector->destroyed_events_.insert(*params->phEvent);
    }
  }

  static void OnExitEventCreate(ze_event_create_params_t* params, ze_result_t result,
                                void* global_data, void** /*instance_data*/) {
    if (result != ZE_RESULT_SUCCESS || *params->pphEvent == nullptr) {
      return;
    }
    auto* const collector = static_cast<ZeCollector*>(global_data);
    if (ZeCollectionMode::kLocal == collector->collection_mode_) {
      const std::lock_guard<std::mutex> lock(collector->lock_);
      collector->destroyed_events_.erase(*(*params->pphEvent));
    }
  }

  static void OnEnterEventHostReset(ze_event_host_reset_params_t* params, void* global_data,
                                    void** /*instance_data*/, std::vector<uint64_t>* kids) {
    SPDLOG_TRACE("In {} event: {}", __FUNCTION__, static_cast<const void*>(*(params->phEvent)));
    if (*params->phEvent == nullptr) {
      return;
    }
    auto* const collector = static_cast<ZeCollector*>(global_data);
    collector->ProcessEventAndReturnCommandExecutionsRecordsToUser(*(params->phEvent), kids);
  }

  static void OnExitEventHostSynchronize(ze_event_host_synchronize_params_t* params,
                                         ze_result_t result, void* global_data,
                                         void** /*instance_data*/, std::vector<uint64_t>* kids,
                                         uint64_t synch_corrid) {
    SPDLOG_TRACE("In {} event: {}", __FUNCTION__, (void*)*(params->phEvent));
    ZeCollector* collector = static_cast<ZeCollector*>(global_data);
    if (result == ZE_RESULT_SUCCESS) {
      collector->ProcessEventAndReturnCommandExecutionsRecordsToUser(*(params->phEvent), kids);
    }
    // Process generation of synch record even if result is not successful.
    if (collector->cb_enabled_.acallback && collector->options_.lz_enabled_views.synch_enabled &&
        collector->acallback_ != nullptr) {
      std::vector<ZeKernelCommandExecutionRecord> kcexec;
      ze_event_handle_t event_h = *params->phEvent;
      auto rec = collector->MakeSyncRecord<zeEventHostSynchronize_id>(
          "zeEventHostSynchronize", nullptr, event_h, nullptr, nullptr, nullptr, synch_corrid,
          result);
      kcexec.push_back(std::move(rec));
      collector->acallback_(collector->callback_data_, kcexec);
    }
  }

  static void OnExitCommandListHostSynchronize(
      [[maybe_unused]] ze_command_list_host_synchronize_params_t* params, ze_result_t result,
      void* global_data, void** /*instance_data*/, std::vector<uint64_t>* kids,
      [[maybe_unused]] uint64_t synch_corrid) {
    SPDLOG_TRACE("In {}", __FUNCTION__);
    ZeCollector* collector = static_cast<ZeCollector*>(global_data);
    std::vector<ZeKernelCommandExecutionRecord> kcexec;
    {
      const std::lock_guard<std::mutex> lock(collector->lock_);
      if (result == ZE_RESULT_SUCCESS) {
        collector->ProcessCalls(kids, &kcexec, nullptr);
        if (collector->cb_enabled_.acallback && collector->acallback_ != nullptr) {
          collector->acallback_(collector->callback_data_, kcexec);
        }
      }
    }

    // Process generation of synch record even if result is not successful.
    if (collector->cb_enabled_.acallback && collector->options_.lz_enabled_views.synch_enabled &&
        collector->acallback_ != nullptr) {
      std::vector<ZeKernelCommandExecutionRecord> kcexec1;
      auto rec = collector->MakeSyncRecord<zeCommandListHostSynchronize_id>(
          "zeCommandListHostSynchronize", nullptr, nullptr, nullptr, nullptr,
          *params->phCommandList, synch_corrid, result);
      kcexec1.push_back(std::move(rec));
      collector->acallback_(collector->callback_data_, kcexec1);
    }

    collector->DoCallbackOnGPUOperationCompletion(kcexec);
  }

  static void OnExitCommandListClose(ze_command_list_close_params_t* params, ze_result_t result,
                                     void* global_data, void** /*instance_data*/) {
    SPDLOG_TRACE("In {}, result {} ", __FUNCTION__, static_cast<uint32_t>(result));
    if (result == ZE_RESULT_SUCCESS) {
      auto* collector = static_cast<ZeCollector*>(global_data);
      ze_command_list_handle_t command_list = *(params->phCommandList);
      auto& info = collector->GetCommandListInfo(command_list);
      const std::lock_guard<std::shared_mutex> cl_list_lock(collector->command_list_map_mutex_);
      info.closed = true;
    }
  }

  static void OnExitEventQueryStatus(ze_event_query_status_params_t* params, ze_result_t result,
                                     void* global_data, void** /*instance_data*/,
                                     std::vector<uint64_t>* kids) {
    SPDLOG_TRACE("In {}, result {} event: {}", __FUNCTION__, static_cast<uint32_t>(result),
                 static_cast<const void*>(*(params->phEvent)));

    // this call-back is useful to see if we are re-entering to it via Tracing level
    // this should not happen when we are inside of Tracing layer..
    // but things can get weird..
    if (result == ZE_RESULT_SUCCESS) {
      ZeCollector* collector = static_cast<ZeCollector*>(global_data);
      collector->ProcessEventAndReturnCommandExecutionsRecordsToUser(*(params->phEvent), kids);
    }
  }

  static void OnExitFenceCreate(ze_fence_create_params_t* params,
                                [[maybe_unused]] ze_result_t result, void* global_data,
                                void** /*instance_data*/) {
    ZeCollector* collector = static_cast<ZeCollector*>(global_data);
    const std::lock_guard<std::mutex> lock(collector->lock_);
    ze_command_queue_handle_t fence_queue = *(params->phCommandQueue);
    ze_fence_handle_t* fence_h = *params->pphFence;
    collector->fence_queue_map_.insert({*fence_h, fence_queue});
    SPDLOG_TRACE("In {}, fence_h {}, queue_h {}", __FUNCTION__, static_cast<void*>(*fence_h),
                 static_cast<void*>(fence_queue));
  }

  static void OnExitFenceHostSynchronize(ze_fence_host_synchronize_params_t* params,
                                         ze_result_t result, void* global_data,
                                         void** /*instance_data*/, std::vector<uint64_t>* kids,
                                         uint64_t synch_corrid) {
    SPDLOG_TRACE("In {}, result {} ", __FUNCTION__, static_cast<uint32_t>(result));
    ZeCollector* collector = static_cast<ZeCollector*>(global_data);
    std::vector<ZeKernelCommandExecutionRecord> kcexec;
    if (result == ZE_RESULT_SUCCESS) {
      const std::lock_guard<std::mutex> lock(collector->lock_);
      PTI_ASSERT(*(params->phFence) != nullptr);
      collector->ProcessCallFence(*(params->phFence), kids, &kcexec);

      if (collector->cb_enabled_.acallback && collector->acallback_ != nullptr) {
        collector->acallback_(collector->callback_data_, kcexec);
      }
    }
    // Process generation of synch record even if result is not successful.
    if (collector->cb_enabled_.acallback && collector->options_.lz_enabled_views.synch_enabled &&
        collector->acallback_ != nullptr) {
      std::vector<ZeKernelCommandExecutionRecord> kcexec1;
      ze_fence_handle_t fence_h = *params->phFence;
      ze_context_handle_t ctxt_h = nullptr;
      ze_command_queue_handle_t queue_h = nullptr;
      auto it_fence = collector->fence_queue_map_.find(fence_h);
      if (it_fence != collector->fence_queue_map_.end()) {
        queue_h = it_fence->second;
        auto it = collector->command_queues_.find(it_fence->second);
        if (it != collector->command_queues_.end()) {
          ctxt_h = it->second.context_;
        }
      }
      auto rec = collector->MakeSyncRecord<zeFenceHostSynchronize_id>(
          "zeFenceHostSynchronize", nullptr, nullptr, ctxt_h, queue_h, nullptr, synch_corrid,
          result);
      kcexec1.push_back(std::move(rec));
      collector->acallback_(collector->callback_data_, kcexec1);
    }
    collector->DoCallbackOnGPUOperationCompletion(kcexec);
  }

  static void OnExitImageCreate(ze_image_create_params_t* params, ze_result_t result,
                                void* global_data, void** /*instance_data*/) {
    SPDLOG_TRACE("In {}, result {} ", __FUNCTION__, (uint32_t)result);
    if (result == ZE_RESULT_SUCCESS) {
      ZeCollector* collector = static_cast<ZeCollector*>(global_data);

      ze_image_desc_t image_desc = **(params->pdesc);
      size_t image_size = image_desc.width;
      switch (image_desc.type) {
        case ZE_IMAGE_TYPE_2D:
        case ZE_IMAGE_TYPE_2DARRAY:
          image_size *= image_desc.height;
          break;
        case ZE_IMAGE_TYPE_3D:
          image_size *= image_desc.height * image_desc.depth;
          break;
        default:
          break;
      }

      switch (image_desc.format.type) {
        case ZE_IMAGE_FORMAT_TYPE_UINT:
        case ZE_IMAGE_FORMAT_TYPE_UNORM:
        case ZE_IMAGE_FORMAT_TYPE_FORCE_UINT32:
          image_size *= sizeof(unsigned int);
          break;
        case ZE_IMAGE_FORMAT_TYPE_SINT:
        case ZE_IMAGE_FORMAT_TYPE_SNORM:
          image_size *= sizeof(int);
          break;
        case ZE_IMAGE_FORMAT_TYPE_FLOAT:
          image_size *= sizeof(float);
          break;
        default:
          break;
      }

      collector->AddImage(**(params->pphImage), image_size);
    }
  }

  static void OnExitImageDestroy(ze_image_destroy_params_t* params, ze_result_t result,
                                 void* global_data, void** /*instance_data*/) {
    SPDLOG_TRACE("In {}, result {} ", __FUNCTION__, (uint32_t)result);
    if (result == ZE_RESULT_SUCCESS) {
      ZeCollector* collector = static_cast<ZeCollector*>(global_data);
      collector->RemoveImage(*(params->phImage));
    }
  }

  static void PrepareToAppendKernelCommand(ZeCollector* collector,
                                           ze_command_list_handle_t command_list,
                                           KernelCommandType kernel_type,
                                           ze_event_handle_t& signal_event, void** instance_data) {
    PTI_ASSERT(command_list != nullptr);
    PTI_ASSERT(instance_data != nullptr);
    SPDLOG_TRACE("In {} Collection mode: {}, Cmdl: {}, signal_event: {}, kernel_type: {}",
                 __FUNCTION__, static_cast<uint32_t>(collector->collection_mode_),
                 static_cast<const void*>(command_list), static_cast<const void*>(signal_event),
                 static_cast<uint32_t>(kernel_type));

    auto& info = collector->GetCommandListInfo(command_list);
    {
      const std::lock_guard<std::shared_mutex> cl_list_lock(collector->command_list_map_mutex_);
      // we may have missed a call to CommandListReset.
      if (info.closed && !info.immediate) {
        collector->ResetCommandListInfo(info);
      }
    }

    ze_context_handle_t context = collector->GetCommandListContext(command_list);
    ze_device_handle_t device = collector->GetCommandListDevice(command_list);

    ZeKernelCommand* command = nullptr;
    ze_instance_data.corr_id = 0;

    try {
      command = new ZeKernelCommand;
    } catch (const std::exception&) {
      SPDLOG_ERROR("In {} failed to allocate ZeKernelCommand", __func__);
      collector->AbnormalStopTracing();
      return;
    }

    SPDLOG_TRACE("\tCreated New ZeKernelCommand: {}, passes via instance data",
                 static_cast<const void*>(command));
    PTI_ASSERT(command != nullptr);

    *instance_data = command;

    command->props.type = kernel_type;
    command->command_list = command_list;
    command->device = device;
    command->context = context;
    // Need kernel_id on Enter as it might be needed for Callback API
    command->kernel_id = UniKernelId::GetKernelId();
    // A GPU operation (kernel or memory) has the ID of the Level Zero call that appends it. Other
    // commands get their ID later (PostAppendKernelCommandCommon, the barrier callbacks).
    if (command->props.type == KernelCommandType::kKernel ||
        command->props.type == KernelCommandType::kMemory) {
      command->corr_id_ = CurrentZeCallCid();
    }
    ze_instance_data.corr_id = command->corr_id_;
    SPDLOG_TRACE("\tcontext: {}, device: {}", static_cast<const void*>(context),
                 static_cast<const void*>(device));

    if (signal_event == nullptr) {
      signal_event = collector->event_cache_.GetEvent(context);
      PTI_ASSERT(signal_event != nullptr);
      SPDLOG_DEBUG("\tIn {} No incoming Signal event, creating Signal event from Event_cache",
                   __func__);
      command->event_self = signal_event;
    } else {
      auto properties_opt = collector->event_pools_observer_.GetEventProperties(signal_event);

      bool event_regular =
          properties_opt.has_value() && properties_opt->type == EventPoolType::kRegular;
      bool event_timestamped =
          properties_opt && (properties_opt->flags & ZE_EVENT_POOL_FLAG_KERNEL_TIMESTAMP);
      bool event_host_visible =
          properties_opt && (properties_opt->flags & ZE_EVENT_POOL_FLAG_HOST_VISIBLE);
      SPDLOG_DEBUG(
          "\tIncoming Event properties: properties found: {}, regular: {},"
          " timestamped: {}, host_visible: {}",
          properties_opt.has_value(), event_regular ? "true" : "false (counter-based or unknown)",
          event_timestamped, event_host_visible);

      if (!event_regular || !event_timestamped || !event_host_visible) {
        // Make a swap event that takes the role of initial signal event.
        // While for the signal event - create regular event with Timestamped property,
        // so it can be requested on the GPU operation timing
        command->event_self = signal_event;  // save signal event
        if (command->event_swap.Empty()) {
          command->event_swap = collector->event_pool_manager_.AcquireEvent(context);
        }
        signal_event = command->event_swap.Get();

        SPDLOG_DEBUG(
            "\tIn {} Created Swap event from Event_pool_manager"
            " swap event: {}, self_event: {}",
            __func__, static_cast<const void*>(command->event_swap.Get()),
            static_cast<const void*>(command->event_self));
      } else {
        command->event_self = signal_event;
        SPDLOG_DEBUG("\tIn {} using Incoming Signal event as is", __func__);
      }
    }

    // Subscriber callback
    collector->DoCallbackOnGPUOperationAppended(command, PTI_CB_PHASE_API_ENTER, ZE_RESULT_SUCCESS);

    uint64_t host_timestamp = 0;
    uint64_t device_timestamp = 0;  // in ticks
    ze_result_t status = collector->GetDeviceTimestamps(device, &host_timestamp, &device_timestamp);
    PTI_ASSERT(status == ZE_RESULT_SUCCESS);

    ze_instance_data.timestamp_host = host_timestamp;
    ze_instance_data.timestamp_device = device_timestamp;
  }

  static void CleanUpFailedAppend(ZeCollector* collector, ze_event_handle_t signal_event,
                                  ze_result_t result, void** instance_data) {
    auto* command = static_cast<ZeKernelCommand*>(*instance_data);
    if (command != nullptr) {
      collector->DoCallbackOnGPUOperationAppended(command, PTI_CB_PHASE_API_EXIT, result);
    }
    collector->event_cache_.ReleaseEvent(signal_event);
    delete command;
    *instance_data = nullptr;
  }

  void PostAppendKernelCommandCommon(ZeKernelCommand* command, ze_event_handle_t& signal_event,
                                     ZeCommandListInfo& command_list_info,
                                     std::vector<uint64_t>* kids) {
    SPDLOG_TRACE("In {}, command: {}, kernel name {}", __FUNCTION__,
                 static_cast<const void*>(command), command->props.name.c_str());
    if (ZeCollectionState::kAbnormal == collection_state_) {
      return;
    }
    PTI_ASSERT(command != nullptr);

    PTI_ASSERT(signal_event != nullptr);
    command->tid = PidTidInfo::Get().tid;
    uint64_t host_timestamp = ze_instance_data.timestamp_host;
    command->append_time = host_timestamp;
    // Exit callbacks run after the call's start time is set, and the loader does not trace the
    // Level Zero calls made inside a callback, so nothing has overwritten it.
    command->api_start_time = ze_instance_data.start_time_host;
    command->device_timer_frequency_ = device_descriptors_[command->device].device_timer_frequency;
    command->device_timer_mask_ = device_descriptors_[command->device].device_timer_mask;
    if (command->props.type == KernelCommandType::kKernel) {
      command->sycl_node_id_ = std::exchange(sycl_data_kview.sycl_node_id_, 0);
      command->sycl_queue_id_ = std::exchange(sycl_data_kview.sycl_queue_id_, PTI_INVALID_QUEUE_ID);
      command->sycl_invocation_id_ = std::exchange(sycl_data_kview.sycl_invocation_id_, 0);
      command->sycl_task_begin_time_ = std::exchange(sycl_data_kview.sycl_task_begin_time_, 0);
      command->sycl_enqk_begin_time_ = std::exchange(sycl_data_kview.sycl_enqk_begin_time_, 0);
      sycl_data_kview.kid_ = command->kernel_id;
      command->source_file_name_ = sycl_data_kview.source_file_name_;
      command->source_line_number_ = sycl_data_kview.source_line_number_;
    } else if (command->props.type == KernelCommandType::kMemory) {
      sycl_data_mview.kid_ = command->kernel_id;
      command->sycl_node_id_ = std::exchange(sycl_data_mview.sycl_node_id_, 0);
      command->sycl_invocation_id_ = std::exchange(sycl_data_mview.sycl_invocation_id_, 0);
      command->sycl_task_begin_time_ = std::exchange(sycl_data_mview.sycl_task_begin_time_, 0);
      command->sycl_queue_id_ = std::exchange(sycl_data_mview.sycl_queue_id_, PTI_INVALID_QUEUE_ID);

      // Some memory operations come in as kernel ops from XPTI.
      // TODO: Work with XPTI team and investigate
      if (command->sycl_queue_id_ == PTI_INVALID_QUEUE_ID) {
        SPDLOG_TRACE("Missing SYCL queue id. Taking from kernel view.");
        command->sycl_queue_id_ =
            std::exchange(sycl_data_kview.sycl_queue_id_, PTI_INVALID_QUEUE_ID);
      }
      command->source_file_name_ = sycl_data_mview.source_file_name_;
      command->source_line_number_ = sycl_data_mview.source_line_number_;
    } else {
      if (!command
               ->corr_id_) {  // for synchronization activity commands the corrid is the api corrid.
        command->corr_id_ =
            UniCorrId::GetUniCorrId();  // setting here for non-synchronization activity corr_id.
      }
    }

    SPDLOG_TRACE("\tcorr_id: {}", command->corr_id_);

    // In most cases event_swap present for Local collection,
    // but with UR V2 in presence of counter-based events
    // - for Full mode the same event_swap mechanism is used
    if (command->event_swap.Get() != nullptr) {
      bool append_result = false;
      bool in_order = false;
      {
        std::shared_lock<std::shared_mutex> cl_lock(command_list_map_mutex_);
        in_order = IsInOrder(command_list_info);
      }
      if (in_order) {
        SPDLOG_DEBUG("Appending Signal event to command list {}, event: {}",
                     static_cast<const void*>(command->command_list),
                     static_cast<const void*>(command->event_self));
        append_result = A2AppendSignalEvent(command->command_list, command->event_self);
      } else {
        SPDLOG_DEBUG(
            "Appending Wait and Signal event to command list {}, signal event: {}, wait event: {}",
            static_cast<const void*>(command->command_list),
            static_cast<const void*>(command->event_self),
            static_cast<const void*>(command->event_swap.Get()));
        append_result = A2AppendWaitAndSignalEvent(command->command_list, command->event_self,
                                                   command->event_swap.Get());
      }
      PTI_ASSERT(append_result);
    }

    // A shared pointer is being created here because the lifetime of this GPU execution command is
    // shared between the command list info (append commands) and the submitted commands for
    // non-immediate command lists. For immediate command lists, the command will free itself after
    // querying timestamps. There is a refactoring opportunity here to use a unique_ptr and a
    // non-owning raw pointer. However, using a shared pointer requires fewer changes.

    std::shared_ptr<ZeKernelCommand> p_command(command);
    {
      // We need to keep this lock order (lock, cl_list_lock).
      // lock: protects submitted_commands_.
      // cl_list_lock: protects command_list_info (reference, locked in other places)
      const std::lock_guard<std::mutex> lock(lock_);  // submitted_commands_ lock
      const std::lock_guard<std::shared_mutex> cl_list_lock(command_list_map_mutex_);
      if (command_list_info.immediate) {
        command->submit_time = command->append_time;
        command->submit_time_device_ =
            ze_instance_data.timestamp_device;  // append time and submit time are the same
                                                //
        auto dev_desc = device_descriptors_.find(command_list_info.device);
        if (dev_desc != device_descriptors_.end()) {
          if (dev_desc->second.graph_exp.has_value()) {
            const auto capture_enabled_result =
                l0_wrapper_.w_zeCommandListIsGraphCaptureEnabledExt(command_list_info.command_list);
            // Drop the command if graph capture is enabled - avoids clashes with visitor extension.
            // The command will be picked up by the graph visitor extension and will be processed
            // there. Level Zero started returning ZE_RESULT_QUERY_TRUE for this API, however, older
            // versions (e.g., 26.27.39122.11) returned 0x7fff0000. This is vestigial from the
            // experimental API.
            constexpr static uint32_t kFormerZeResultQueryTrue = 0x7fff0000;
            if (capture_enabled_result == ZE_RESULT_QUERY_TRUE ||
                static_cast<uint32_t>(capture_enabled_result) == kFormerZeResultQueryTrue) {
              SPDLOG_DEBUG(
                  "In {} Graph capture is enabled for command list {}, skipping kernel command "
                  "creation",
                  __func__, static_cast<const void*>(command_list_info.command_list));
              return;
            }
          }
        }

        command->queue = reinterpret_cast<ze_command_queue_handle_t>(command->command_list);
        submitted_commands_.push_back(std::move(p_command));
        SPDLOG_TRACE("\tImmediate CmdList, command: {} pushed to submitted_commands_, queue: {}",
                     static_cast<void*>(command), static_cast<const void*>(command->queue));
        kids->push_back(command->kernel_id);
      } else {
        // Note: Since we're using the user's command list, we cannot guarantee it isn't constructed
        // using the copy engine. However, in that case, AppendQueryKernelTimestamps will crash.
        // Therefore, we only append the timestamp query for kernel operations (compute command
        // lists).
        if (command->props.type == KernelCommandType::kKernel) {
          if (command->timestamp_query_event.Empty()) {
            command->timestamp_query_event = event_pool_manager_.AcquireEvent(command->context);
          }
          if (!command->timestamp) {
            // TODO(PTI-362): Should we create a memory pool for timestamps instead?
            command->timestamp = utils::ze::MakeTimestampBuffer(command->context, 1);
          }
          ze_result_t result = ZE_RESULT_FORCE_UINT32;
          if (command->timestamp && !command_list_info.closed) {
            auto* event_to_query =
                command->event_swap.Empty() ? command->event_self : command->event_swap.Get();
            overhead::ScopedOverheadCollector overhead_collector(
                zeCommandListAppendQueryKernelTimestamps_id);
            result = zeCommandListAppendQueryKernelTimestamps(
                command->command_list, 1, &event_to_query, command->timestamp.get(), nullptr,
                command->timestamp_query_event.Get(), 1, &event_to_query);
          }
          if (result != ZE_RESULT_SUCCESS) {
            command->timestamp_query_event = ZeEventView<ZeEventPool>();
            command->timestamp.reset(nullptr);
            SPDLOG_DEBUG(
                "Failed to append query kernel timestamps {:x}. Falling back to event timestamps.",
                static_cast<uint32_t>(result));
          }
        }
        command_list_info.appended_commands.push_back(std::move(p_command));
        SPDLOG_TRACE("\tcommand: {} pushed to command_list_info",
                     static_cast<const void*>(command));
      }
    }
  }

  void PostAppendKernel(ZeCollector* collector, ze_kernel_handle_t kernel,
                        const ze_group_count_t* group_count, ze_event_handle_t& signal_event,
                        ze_command_list_handle_t command_list, ze_result_t result,
                        void** instance_data, std::vector<uint64_t>* kids,
                        const ze_group_size_t* launch_group_size = nullptr) {
    PTI_ASSERT(command_list != nullptr);
    PTI_ASSERT(kernel != nullptr);
    SPDLOG_TRACE("In {}", __FUNCTION__);

    ZeKernelCommand* command = static_cast<ZeKernelCommand*>(*instance_data);

    command->props.name = kernel_name_cache_.GetKernelName(kernel, options_.demangle);
    command->props.type = KernelCommandType::kKernel;
    const auto kernel_props = GetKernelProperties(kernel);
    command->props.simd_width = kernel_props.max_subgroup_size;
    command->props.local_mem_size = kernel_props.local_mem_size;
    command->props.private_mem_size = kernel_props.private_mem_size;
    command->props.spill_mem_size = kernel_props.spill_mem_size;
    command->props.registers_per_hw_thread = kernel_props.registers_per_hw_thread;
    command->props.bytes_transferred = 0;

    // APIs that take the work-group size per launch carry it in launch_group_size, and the driver
    // keeps it as the kernel's group size for later launches. The others use the size an earlier
    // zeKernelSetGroupSize left in kernel state; there is no call to read it back, so it is known
    // only if PTI traced that call, or if the kernel requires a fixed size.
    ZeKernelGroupSize group_size{};
    if (launch_group_size != nullptr) {
      group_size = {launch_group_size->groupSizeX, launch_group_size->groupSizeY,
                    launch_group_size->groupSizeZ};
      if (result == ZE_RESULT_SUCCESS) AddKernelGroupSize(kernel, group_size);
    } else {
      const std::lock_guard<std::mutex> lock(lock_);
      if (kernel_group_size_map_.count(kernel) == 0) {
        const auto& required = kernel_props.required_group_size;
        group_size = {required[0], required[1], required[2]};
      } else {
        group_size = kernel_group_size_map_[kernel];
      }
    }

    command->props.group_size[0] = group_size.x;
    command->props.group_size[1] = group_size.y;
    command->props.group_size[2] = group_size.z;

    // Null for indirect launches: their group count is in device-readable memory that may not be
    // host-accessible and is read by the device only when the kernel starts.
    if (group_count != nullptr) {
      command->props.group_count[0] = group_count->groupCountX;
      command->props.group_count[1] = group_count->groupCountY;
      command->props.group_count[2] = group_count->groupCountZ;
    }

    ZeCommandListInfo& command_list_info = GetCommandListInfo(command_list);

    // Subscriber callback
    collector->DoCallbackOnGPUOperationAppended(command, PTI_CB_PHASE_API_EXIT, result);

    if (result == ZE_RESULT_SUCCESS) {
      PostAppendKernelCommandCommon(command, signal_event, command_list_info, kids);
    }
  }

  void PostAppendMemoryCommand(ZeCollector* collector, std::string_view command_name,
                               size_t bytes_transferred, const void* src, const void* dst,
                               ze_event_handle_t& signal_event,
                               ze_command_list_handle_t command_list, ze_result_t result,
                               void** instance_data, std::vector<uint64_t>* kids,
                               size_t pattern_size = 0) {
    SPDLOG_TRACE(
        "In: {}, CmdList: {}, Signal event: {}, dst: {}, src: {}, \
                 bytes_transferred: {}, pattern_size: {}",
        __FUNCTION__, (void*)command_list, (void*)signal_event, dst, src, bytes_transferred,
        pattern_size);
    if (ZeCollectionState::kAbnormal == collection_state_) {
      return;
    }
    PTI_ASSERT(command_list != nullptr);

    ZeCommandListInfo& command_list_info = GetCommandListInfo(command_list);

    ze_context_handle_t context = command_list_info.context;
    PTI_ASSERT(context != nullptr);

    ZeKernelCommand* command = static_cast<ZeKernelCommand*>(*instance_data);
    command->props = GetTransferProps(command_name, bytes_transferred, (src ? context : nullptr),
                                      src, (dst ? context : nullptr), dst, pattern_size);

    // Subscriber callback
    collector->DoCallbackOnGPUOperationAppended(command, PTI_CB_PHASE_API_EXIT, result);

    PostAppendKernelCommandCommon(command, signal_event, command_list_info, kids);
  }

  void AppendMemoryCommandContext(std::string_view command_name, size_t bytes_transferred,
                                  ze_context_handle_t src_context, const void* src,
                                  ze_context_handle_t dst_context, const void* dst,
                                  ze_event_handle_t& signal_event,
                                  ze_command_list_handle_t command_list, void** instance_data,
                                  std::vector<uint64_t>* kids) {
    SPDLOG_TRACE("In {}", __FUNCTION__);
    PTI_ASSERT(command_list != nullptr);
    // TODO: How to protect command_list_info reference?
    ZeCommandListInfo& command_list_info = GetCommandListInfo(command_list);

    ze_context_handle_t context = command_list_info.context;
    PTI_ASSERT(context != nullptr);

    ZeKernelCommand* command = static_cast<ZeKernelCommand*>(*instance_data);
    command->props = GetTransferProps(command_name, bytes_transferred, src_context, src,
                                      (dst_context ? dst_context : context), dst);

    // Subscriber callback
    DoCallbackOnGPUOperationAppended(command, PTI_CB_PHASE_API_EXIT, ZE_RESULT_SUCCESS);

    PostAppendKernelCommandCommon(command, signal_event, command_list_info, kids);
  }

  void AppendImageMemoryCopyCommand(std::string_view command_name, ze_image_handle_t image,
                                    const void* src, const void* dst,
                                    ze_event_handle_t& signal_event,
                                    ze_command_list_handle_t command_list, void** instance_data,
                                    std::vector<uint64_t>* kids) {
    SPDLOG_TRACE("In {}", __FUNCTION__);
    if (ZeCollectionState::kAbnormal == collection_state_) {
      return;
    }
    PTI_ASSERT(command_list != nullptr);

    ZeCommandListInfo& command_list_info = GetCommandListInfo(command_list);
    ze_context_handle_t context = command_list_info.context;
    PTI_ASSERT(context != nullptr);

    size_t bytes_transferred = GetImageSize(image);

    ZeKernelCommand* command = static_cast<ZeKernelCommand*>(*instance_data);
    command->props = GetTransferProps(command_name, bytes_transferred, context, src, context, dst);

    // Subscriber callback
    DoCallbackOnGPUOperationAppended(command, PTI_CB_PHASE_API_EXIT, ZE_RESULT_SUCCESS);

    PostAppendKernelCommandCommon(command, signal_event, command_list_info, kids);
  }

  void PostAppendCommand(std::string command_name, ze_event_handle_t& signal_event,
                         ze_command_list_handle_t command_list, void** instance_data,
                         std::vector<uint64_t>* kids) {
    SPDLOG_TRACE("In {}", __FUNCTION__);
    if (ZeCollectionState::kAbnormal == collection_state_) {
      return;
    }
    PTI_ASSERT(command_list != nullptr);

    ZeCommandListInfo& command_list_info = GetCommandListInfo(command_list);

    ze_context_handle_t context = command_list_info.context;
    PTI_ASSERT(context != nullptr);

    ZeKernelCommand* command = static_cast<ZeKernelCommand*>(*instance_data);
    command->props.name = std::move(command_name);
    command->props.type = KernelCommandType::kCommand;

    PostAppendKernelCommandCommon(command, signal_event, command_list_info, kids);
  }

  static void OnEnterCommandListAppendLaunchKernel(
      ze_command_list_append_launch_kernel_params_t* params, void* global_data,
      void** instance_data) {
    SPDLOG_TRACE("In {} --->", __FUNCTION__);
    auto* collector = static_cast<ZeCollector*>(global_data);
    PrepareToAppendKernelCommand(collector, *(params->phCommandList), KernelCommandType::kKernel,
                                 *(params->phSignalEvent), instance_data);
  }

  static void OnExitCommandListAppendLaunchKernel(
      ze_command_list_append_launch_kernel_params_t* params, ze_result_t result, void* global_data,
      void** instance_data, std::vector<uint64_t>* kids) {
    SPDLOG_TRACE("In {}, result: {}", __FUNCTION__, (uint32_t)result);
    auto* collector = static_cast<ZeCollector*>(global_data);
    auto* command = static_cast<ZeKernelCommand*>(*instance_data);
    command->callback_id_ = zeCommandListAppendLaunchKernel_id;
    collector->PostAppendKernel(collector, *(params->phKernel), *(params->ppLaunchFuncArgs),
                                *(params->phSignalEvent), *(params->phCommandList), result,
                                instance_data, kids);
    if (result != ZE_RESULT_SUCCESS) {
      collector->event_cache_.ReleaseEvent(*(params->phSignalEvent));
    }
  }

  static void OnEnterCommandListAppendLaunchCooperativeKernel(
      ze_command_list_append_launch_cooperative_kernel_params_t* params, void* global_data,
      void** instance_data) {
    SPDLOG_TRACE("In {} --->", __FUNCTION__);
    auto* collector = static_cast<ZeCollector*>(global_data);
    PrepareToAppendKernelCommand(collector, *(params->phCommandList), KernelCommandType::kKernel,
                                 *(params->phSignalEvent), instance_data);
  }

  static void OnExitCommandListAppendLaunchCooperativeKernel(
      ze_command_list_append_launch_cooperative_kernel_params_t* params, ze_result_t result,
      void* global_data, void** instance_data, std::vector<uint64_t>* kids) {
    SPDLOG_TRACE("In {}, result: {}", __FUNCTION__, (uint32_t)result);
    auto* collector = static_cast<ZeCollector*>(global_data);
    auto* command = static_cast<ZeKernelCommand*>(*instance_data);
    command->callback_id_ = zeCommandListAppendLaunchCooperativeKernel_id;
    collector->PostAppendKernel(collector, *(params->phKernel), *(params->ppLaunchFuncArgs),
                                *(params->phSignalEvent), *(params->phCommandList), result,
                                instance_data, kids);
    if (result != ZE_RESULT_SUCCESS) {
      collector->event_cache_.ReleaseEvent(*(params->phSignalEvent));
    }
  }

  static void OnEnterCommandListAppendLaunchKernelIndirect(
      ze_command_list_append_launch_kernel_indirect_params_t* params, void* global_data,
      void** instance_data) {
    SPDLOG_TRACE("In {} --->", __FUNCTION__);
    auto* collector = static_cast<ZeCollector*>(global_data);
    PrepareToAppendKernelCommand(collector, *(params->phCommandList), KernelCommandType::kKernel,
                                 *(params->phSignalEvent), instance_data);
  }

  static void OnExitCommandListAppendLaunchKernelIndirect(
      ze_command_list_append_launch_kernel_indirect_params_t* params, ze_result_t result,
      void* global_data, void** instance_data, std::vector<uint64_t>* kids) {
    SPDLOG_TRACE("In {}, result: {}", __FUNCTION__, (uint32_t)result);
    auto* collector = static_cast<ZeCollector*>(global_data);
    auto* command = static_cast<ZeKernelCommand*>(*instance_data);
    command->callback_id_ = zeCommandListAppendLaunchKernelIndirect_id;
    collector->PostAppendKernel(collector, *(params->phKernel), nullptr, *(params->phSignalEvent),
                                *(params->phCommandList), result, instance_data, kids);
    if (result != ZE_RESULT_SUCCESS) {
      collector->event_cache_.ReleaseEvent(*(params->phSignalEvent));
    }
  }

  static void OnEnterCommandListAppendLaunchKernelWithArguments(
      ze_command_list_append_launch_kernel_with_arguments_params_t* params, void* global_data,
      void** instance_data) {
    SPDLOG_TRACE("In {} --->", __FUNCTION__);
    auto* collector = static_cast<ZeCollector*>(global_data);
    PrepareToAppendKernelCommand(collector, *(params->phCommandList), KernelCommandType::kKernel,
                                 *(params->phSignalEvent), instance_data);
  }

  static void OnExitCommandListAppendLaunchKernelWithArguments(
      ze_command_list_append_launch_kernel_with_arguments_params_t* params, ze_result_t result,
      void* global_data, void** instance_data, std::vector<uint64_t>* kids) {
    SPDLOG_TRACE("In {}, result: {}", __FUNCTION__, static_cast<uint32_t>(result));
    auto* collector = static_cast<ZeCollector*>(global_data);
    auto* command = static_cast<ZeKernelCommand*>(*instance_data);
    command->callback_id_ = zeCommandListAppendLaunchKernelWithArguments_id;
    collector->PostAppendKernel(collector, *(params->phKernel), params->pgroupCounts,
                                *(params->phSignalEvent), *(params->phCommandList), result,
                                instance_data, kids, params->pgroupSizes);
    if (result != ZE_RESULT_SUCCESS) {
      collector->event_cache_.ReleaseEvent(*(params->phSignalEvent));
    }
  }

  static void OnEnterCommandListAppendLaunchKernelWithParameters(
      ze_command_list_append_launch_kernel_with_parameters_params_t* params, void* global_data,
      void** instance_data) {
    SPDLOG_TRACE("In {} --->", __FUNCTION__);
    auto* collector = static_cast<ZeCollector*>(global_data);
    PrepareToAppendKernelCommand(collector, *(params->phCommandList), KernelCommandType::kKernel,
                                 *(params->phSignalEvent), instance_data);
  }

  static void OnExitCommandListAppendLaunchKernelWithParameters(
      ze_command_list_append_launch_kernel_with_parameters_params_t* params, ze_result_t result,
      void* global_data, void** instance_data, std::vector<uint64_t>* kids) {
    SPDLOG_TRACE("In {}, result: {}", __FUNCTION__, static_cast<uint32_t>(result));
    auto* collector = static_cast<ZeCollector*>(global_data);
    auto* command = static_cast<ZeKernelCommand*>(*instance_data);
    command->callback_id_ = zeCommandListAppendLaunchKernelWithParameters_id;
    collector->PostAppendKernel(collector, *(params->phKernel), *(params->ppGroupCounts),
                                *(params->phSignalEvent), *(params->phCommandList), result,
                                instance_data, kids);
    if (result != ZE_RESULT_SUCCESS) {
      collector->event_cache_.ReleaseEvent(*(params->phSignalEvent));
    }
  }

  static void OnEnterCommandListAppendMemoryCopy(
      ze_command_list_append_memory_copy_params_t* params, void* global_data,
      void** instance_data) {
    SPDLOG_TRACE("In {} --->", __FUNCTION__);
    auto* collector = static_cast<ZeCollector*>(global_data);
    PrepareToAppendKernelCommand(collector, *(params->phCommandList), KernelCommandType::kMemory,
                                 *(params->phSignalEvent), instance_data);
    SPDLOG_TRACE("In {}, new (swapped)  signal event: {}", __FUNCTION__,
                 (void*)(*(params->phSignalEvent)));
  }

  static void OnExitCommandListAppendMemoryCopy(ze_command_list_append_memory_copy_params_t* params,
                                                ze_result_t result, void* global_data,
                                                void** instance_data, std::vector<uint64_t>* kids) {
    SPDLOG_TRACE("In {}, result: {}", __FUNCTION__, (uint32_t)result);
    auto* collector = static_cast<ZeCollector*>(global_data);
    auto* command = static_cast<ZeKernelCommand*>(*instance_data);
    if (result != ZE_RESULT_SUCCESS) {
      CleanUpFailedAppend(collector, *(params->phSignalEvent), result, instance_data);
      return;
    }
    if (command == nullptr) {
      return;
    }
    command->callback_id_ = zeCommandListAppendMemoryCopy_id;
    collector->PostAppendMemoryCommand(collector, "zeCommandListAppendMemoryCopy", *(params->psize),
                                       *(params->psrcptr), *(params->pdstptr),
                                       *(params->phSignalEvent), *(params->phCommandList), result,
                                       instance_data, kids);
  }

  static void OnEnterCommandListAppendMemoryFill(
      ze_command_list_append_memory_fill_params_t* params, void* global_data,
      void** instance_data) {
    SPDLOG_TRACE("In {} --->", __FUNCTION__);
    auto* collector = static_cast<ZeCollector*>(global_data);
    PrepareToAppendKernelCommand(collector, *(params->phCommandList), KernelCommandType::kMemory,
                                 *(params->phSignalEvent), instance_data);
  }

  static void OnExitCommandListAppendMemoryFill(ze_command_list_append_memory_fill_params_t* params,
                                                ze_result_t result, void* global_data,
                                                void** instance_data, std::vector<uint64_t>* kids) {
    SPDLOG_TRACE("In {}, result: {}", __FUNCTION__, (uint32_t)result);
    auto* collector = static_cast<ZeCollector*>(global_data);
    auto* command = static_cast<ZeKernelCommand*>(*instance_data);
    if (result != ZE_RESULT_SUCCESS) {
      CleanUpFailedAppend(collector, *(params->phSignalEvent), result, instance_data);
      return;
    }
    if (command == nullptr) {
      return;
    }
    command->callback_id_ = zeCommandListAppendMemoryFill_id;
    collector->PostAppendMemoryCommand(collector, "zeCommandListAppendMemoryFill", *(params->psize),
                                       *(params->ppattern), *(params->pptr),
                                       *(params->phSignalEvent), *(params->phCommandList), result,
                                       instance_data, kids, *(params->ppattern_size));
  }

  static void OnEnterCommandListAppendMemoryCopyWithParameters(
      ze_command_list_append_memory_copy_with_parameters_params_t* params, void* global_data,
      void** instance_data) {
    SPDLOG_TRACE("In {} --->", __FUNCTION__);
    auto* collector = static_cast<ZeCollector*>(global_data);
    PrepareToAppendKernelCommand(collector, *(params->phCommandList), KernelCommandType::kMemory,
                                 *(params->phSignalEvent), instance_data);
  }

  static void OnExitCommandListAppendMemoryCopyWithParameters(
      ze_command_list_append_memory_copy_with_parameters_params_t* params, ze_result_t result,
      void* global_data, void** instance_data, std::vector<uint64_t>* kids) {
    SPDLOG_TRACE("In {}, result: {}", __FUNCTION__, static_cast<uint32_t>(result));
    auto* collector = static_cast<ZeCollector*>(global_data);
    auto* command = static_cast<ZeKernelCommand*>(*instance_data);
    if (result != ZE_RESULT_SUCCESS) {
      CleanUpFailedAppend(collector, *(params->phSignalEvent), result, instance_data);
      return;
    }
    if (command == nullptr) {
      return;
    }
    command->callback_id_ = zeCommandListAppendMemoryCopyWithParameters_id;
    collector->PostAppendMemoryCommand(collector, "zeCommandListAppendMemoryCopyWithParameters",
                                       *(params->psize), *(params->psrcptr), *(params->pdstptr),
                                       *(params->phSignalEvent), *(params->phCommandList), result,
                                       instance_data, kids);
  }

  static void OnEnterCommandListAppendMemoryFillWithParameters(
      ze_command_list_append_memory_fill_with_parameters_params_t* params, void* global_data,
      void** instance_data) {
    SPDLOG_TRACE("In {} --->", __FUNCTION__);
    auto* collector = static_cast<ZeCollector*>(global_data);
    PrepareToAppendKernelCommand(collector, *(params->phCommandList), KernelCommandType::kMemory,
                                 *(params->phSignalEvent), instance_data);
  }

  static void OnExitCommandListAppendMemoryFillWithParameters(
      ze_command_list_append_memory_fill_with_parameters_params_t* params, ze_result_t result,
      void* global_data, void** instance_data, std::vector<uint64_t>* kids) {
    SPDLOG_TRACE("In {}, result: {}", __FUNCTION__, static_cast<uint32_t>(result));
    auto* collector = static_cast<ZeCollector*>(global_data);
    auto* command = static_cast<ZeKernelCommand*>(*instance_data);
    if (result != ZE_RESULT_SUCCESS) {
      CleanUpFailedAppend(collector, *(params->phSignalEvent), result, instance_data);
      return;
    }
    if (command == nullptr) {
      return;
    }
    command->callback_id_ = zeCommandListAppendMemoryFillWithParameters_id;
    collector->PostAppendMemoryCommand(collector, "zeCommandListAppendMemoryFillWithParameters",
                                       *(params->psize), *(params->ppattern), *(params->pptr),
                                       *(params->phSignalEvent), *(params->phCommandList), result,
                                       instance_data, kids, *(params->ppattern_size));
  }

  static void OnEnterCommandListAppendBarrier(ze_command_list_append_barrier_params_t* params,
                                              void* global_data, void** instance_data) {
    SPDLOG_TRACE("In {} --->", __FUNCTION__);
    auto* collector = static_cast<ZeCollector*>(global_data);
    PrepareToAppendKernelCommand(collector, *(params->phCommandList), KernelCommandType::kCommand,
                                 *(params->phSignalEvent), instance_data);
  }

  static void OnExitCommandListAppendBarrier(ze_command_list_append_barrier_params_t* params,
                                             ze_result_t result, void* global_data,
                                             void** instance_data, std::vector<uint64_t>* kids,
                                             uint64_t synch_corrid) {
    SPDLOG_TRACE("In {}, result: {}", __FUNCTION__, (uint32_t)result);
    auto* collector = static_cast<ZeCollector*>(global_data);
    auto* command = static_cast<ZeKernelCommand*>(*instance_data);
    if (result == ZE_RESULT_SUCCESS) {
      command->corr_id_ = synch_corrid;
      command->num_wait_events = *params->pnumWaitEvents;
      command->callback_id_ = zeCommandListAppendBarrier_id;
      command->result_ = result;
      collector->PostAppendCommand("zeCommandListAppendBarrier", *(params->phSignalEvent),
                                   *(params->phCommandList), instance_data, kids);
    } else {
      // Process generation of synch record even if result is not successful.
      // TODO barrier sync based on api start/end times here if needed.  For now no gen if result
      // shows unsuccessful. rec.name_ = "zeCommandListAppendBarrier";
      collector->event_cache_.ReleaseEvent(*(params->phSignalEvent));
    }
  }

  static void OnEnterCommandListAppendMemoryRangesBarrier(
      ze_command_list_append_memory_ranges_barrier_params_t* params, void* global_data,
      void** instance_data) {
    SPDLOG_TRACE("In {} --->", __FUNCTION__);
    auto* collector = static_cast<ZeCollector*>(global_data);
    PrepareToAppendKernelCommand(collector, *(params->phCommandList), KernelCommandType::kCommand,
                                 *(params->phSignalEvent), instance_data);
  }

  static void OnExitCommandListAppendMemoryRangesBarrier(
      ze_command_list_append_memory_ranges_barrier_params_t* params, ze_result_t result,
      void* global_data, void** instance_data, std::vector<uint64_t>* kids, uint64_t synch_corrid) {
    auto* collector = static_cast<ZeCollector*>(global_data);
    auto* command = static_cast<ZeKernelCommand*>(*instance_data);
    if (result == ZE_RESULT_SUCCESS) {
      command->corr_id_ = synch_corrid;
      command->num_wait_events = *params->pnumWaitEvents;
      command->callback_id_ = zeCommandListAppendMemoryRangesBarrier_id;
      command->result_ = result;
      collector->PostAppendCommand("zeCommandListAppendMemoryRangesBarrier",
                                   *(params->phSignalEvent), *(params->phCommandList),
                                   instance_data, kids);
    } else {
      // Process generation of synch record even if result is not successful.
      // TODO barrier sync based on api start/end times here if needed.  For now no gen if result
      // shows unsuccessful. rec.name_ = "zeCommandListAppendMemoryRangesBarrier";
      collector->event_cache_.ReleaseEvent(*(params->phSignalEvent));
    }
  }

  // TODO -- uncomment this method and corresponding gen portion, for support of context barriers.
  /*
    static void OnExitContextTodoSystemBarrier(ze_context_system_barrier_params_t* params,
                                           ze_result_t result, void* global_data,
                                           void** instance_data, uint64_t synch_corrid) {
      SPDLOG_TRACE("In {}, result {} ", __FUNCTION__, static_cast<uint32_t>(result));
      if (result == ZE_RESULT_SUCCESS) {
        PTI_ASSERT(*(params->phContext) != nullptr);
        ZeCollector* collector = static_cast<ZeCollector*>(global_data);
        std::vector<ZeKernelCommandExecutionRecord> kcexec;

        if (collector->cb_enabled_.acallback && collector->acallback_ != nullptr) {
          ZeKernelCommandExecutionRecord rec = {};
          ze_context_handle_t ctxt = *params->phContext;
          rec.name_ = "zeContextSystemBarrier";
          rec.tid_ = PidTidInfo::Get().tid;
          rec.start_time_ = ze_instance_data.start_time_host;
          rec.end_time_ = ze_instance_data.end_time_host;
          rec.context_ = ctxt;
          rec.cid_ = synch_corrid;
          rec.callback_id_ = zeContextSystemBarrier_id;
          SPDLOG_TRACE("In {}, context_h {}, corrId {}", __FUNCTION__, static_cast<void*>(ctxt),
                       rec.cid_);
          kcexec.push_back(rec);
          collector->acallback_(collector->callback_data_, kcexec);
        }
      }
    }
  */

  static void OnEnterCommandListAppendMemoryCopyRegion(
      ze_command_list_append_memory_copy_region_params_t* params, void* global_data,
      void** instance_data) {
    SPDLOG_TRACE("In {} --->", __FUNCTION__);
    auto* collector = static_cast<ZeCollector*>(global_data);
    PrepareToAppendKernelCommand(collector, *(params->phCommandList), KernelCommandType::kMemory,
                                 *(params->phSignalEvent), instance_data);
  }

  static void OnExitCommandListAppendMemoryCopyRegion(
      ze_command_list_append_memory_copy_region_params_t* params, ze_result_t result,
      void* global_data, void** instance_data, std::vector<uint64_t>* kids) {
    SPDLOG_TRACE("In {}, result: {}", __FUNCTION__, static_cast<uint32_t>(result));
    auto* collector = static_cast<ZeCollector*>(global_data);
    auto* command = static_cast<ZeKernelCommand*>(*instance_data);
    if (result != ZE_RESULT_SUCCESS) {
      CleanUpFailedAppend(collector, *(params->phSignalEvent), result, instance_data);
      return;
    }
    if (command == nullptr) {
      return;
    }
    size_t bytes_transferred = 0;
    const ze_copy_region_t* region = *(params->psrcRegion);

    if (region != nullptr) {
      bytes_transferred = region->width * region->height * (*(params->psrcPitch));
      if (region->depth != 0) {
        bytes_transferred *= region->depth;
      }
    }
    command->callback_id_ = zeCommandListAppendMemoryCopyRegion_id;
    collector->PostAppendMemoryCommand(collector, "zeCommandListAppendMemoryCopyRegion",
                                       bytes_transferred, *(params->psrcptr), *(params->pdstptr),
                                       *(params->phSignalEvent), *(params->phCommandList), result,
                                       instance_data, kids);
  }

  static void OnEnterCommandListAppendMemoryCopyFromContext(
      ze_command_list_append_memory_copy_from_context_params_t* params, void* global_data,
      void** instance_data) {
    SPDLOG_TRACE("In {} --->", __FUNCTION__);
    auto* collector = static_cast<ZeCollector*>(global_data);
    PrepareToAppendKernelCommand(collector, *(params->phCommandList), KernelCommandType::kMemory,
                                 *(params->phSignalEvent), instance_data);
  }

  static void OnExitCommandListAppendMemoryCopyFromContext(
      ze_command_list_append_memory_copy_from_context_params_t* params, ze_result_t result,
      void* global_data, void** instance_data, std::vector<uint64_t>* kids) {
    SPDLOG_TRACE("In {}, result: {}", __FUNCTION__, static_cast<uint32_t>(result));
    auto* collector = static_cast<ZeCollector*>(global_data);
    auto* command = static_cast<ZeKernelCommand*>(*instance_data);
    if (result != ZE_RESULT_SUCCESS) {
      CleanUpFailedAppend(collector, *(params->phSignalEvent), result, instance_data);
      return;
    }
    if (command == nullptr) {
      return;
    }
    ze_context_handle_t src_context = *(params->phContextSrc);
    // ze_context_handle_t dst_context = nullptr;
    command->callback_id_ = zeCommandListAppendMemoryCopyFromContext_id;
    collector->AppendMemoryCommandContext("zeCommandListAppendMemoryCopyFromContext",
                                          *(params->psize), src_context, *(params->psrcptr),
                                          nullptr, *(params->pdstptr), *(params->phSignalEvent),
                                          *(params->phCommandList), instance_data, kids);
  }

  static void OnEnterCommandListAppendImageCopy(ze_command_list_append_image_copy_params_t* params,
                                                void* global_data, void** instance_data) {
    SPDLOG_TRACE("In {} --->", __FUNCTION__);
    auto* collector = static_cast<ZeCollector*>(global_data);
    PrepareToAppendKernelCommand(collector, *(params->phCommandList), KernelCommandType::kMemory,
                                 *(params->phSignalEvent), instance_data);
  }

  static void OnExitCommandListAppendImageCopy(ze_command_list_append_image_copy_params_t* params,
                                               ze_result_t result, void* global_data,
                                               void** instance_data, std::vector<uint64_t>* kids) {
    SPDLOG_TRACE("In {}, result: {}", __FUNCTION__, static_cast<uint32_t>(result));
    auto* collector = static_cast<ZeCollector*>(global_data);
    if (result != ZE_RESULT_SUCCESS) {
      CleanUpFailedAppend(collector, *(params->phSignalEvent), result, instance_data);
      return;
    }
    if (*instance_data == nullptr) {
      return;
    }
    collector->AppendImageMemoryCopyCommand("zeCommandListAppendImageCopy", *(params->phSrcImage),
                                            nullptr, nullptr, *(params->phSignalEvent),
                                            *(params->phCommandList), instance_data, kids);
  }

  static void OnEnterCommandListAppendImageCopyRegion(
      ze_command_list_append_image_copy_region_params_t* params, void* global_data,
      void** instance_data) {
    SPDLOG_TRACE("In {} --->", __FUNCTION__);
    auto* collector = static_cast<ZeCollector*>(global_data);
    PrepareToAppendKernelCommand(collector, *(params->phCommandList), KernelCommandType::kMemory,
                                 *(params->phSignalEvent), instance_data);
  }

  static void OnExitCommandListAppendImageCopyRegion(
      ze_command_list_append_image_copy_region_params_t* params, ze_result_t result,
      void* global_data, void** instance_data, std::vector<uint64_t>* kids) {
    SPDLOG_TRACE("In {}, result: {}", __FUNCTION__, static_cast<uint32_t>(result));
    auto* collector = static_cast<ZeCollector*>(global_data);
    if (result != ZE_RESULT_SUCCESS) {
      CleanUpFailedAppend(collector, *(params->phSignalEvent), result, instance_data);
      return;
    }
    if (*instance_data == nullptr) {
      return;
    }
    collector->AppendImageMemoryCopyCommand(
        "zeCommandListAppendImageCopyRegion", *(params->phSrcImage), nullptr, nullptr,
        *(params->phSignalEvent), *(params->phCommandList), instance_data, kids);
  }

  static void OnEnterCommandListAppendImageCopyToMemory(
      ze_command_list_append_image_copy_to_memory_params_t* params, void* global_data,
      void** instance_data) {
    SPDLOG_TRACE("In {} --->", __FUNCTION__);
    auto* collector = static_cast<ZeCollector*>(global_data);
    PrepareToAppendKernelCommand(collector, *(params->phCommandList), KernelCommandType::kMemory,
                                 *(params->phSignalEvent), instance_data);
  }

  static void OnExitCommandListAppendImageCopyToMemory(
      ze_command_list_append_image_copy_to_memory_params_t* params, ze_result_t result,
      void* global_data, void** instance_data, std::vector<uint64_t>* kids) {
    SPDLOG_TRACE("In {}, result: {}", __FUNCTION__, static_cast<uint32_t>(result));
    auto* collector = static_cast<ZeCollector*>(global_data);
    auto* command = static_cast<ZeKernelCommand*>(*instance_data);
    if (result != ZE_RESULT_SUCCESS) {
      CleanUpFailedAppend(collector, *(params->phSignalEvent), result, instance_data);
      return;
    }
    if (command == nullptr) {
      return;
    }
    command->callback_id_ = zeCommandListAppendImageCopyToMemory_id;
    collector->AppendImageMemoryCopyCommand(
        "zeCommandListAppendImageCopyToMemory", *(params->phSrcImage), nullptr, *(params->pdstptr),
        *(params->phSignalEvent), *(params->phCommandList), instance_data, kids);
  }

  static void OnEnterCommandListAppendImageCopyFromMemory(
      ze_command_list_append_image_copy_from_memory_params_t* params, void* global_data,
      void** instance_data) {
    SPDLOG_TRACE("In {} --->", __FUNCTION__);
    auto* collector = static_cast<ZeCollector*>(global_data);
    PrepareToAppendKernelCommand(collector, *(params->phCommandList), KernelCommandType::kMemory,
                                 *(params->phSignalEvent), instance_data);
  }

  static void OnExitCommandListAppendImageCopyFromMemory(
      ze_command_list_append_image_copy_from_memory_params_t* params, ze_result_t result,
      void* global_data, void** instance_data, std::vector<uint64_t>* kids) {
    SPDLOG_TRACE("In {}, result: {}", __FUNCTION__, static_cast<uint32_t>(result));
    auto* collector = static_cast<ZeCollector*>(global_data);
    auto* command = static_cast<ZeKernelCommand*>(*instance_data);
    if (result != ZE_RESULT_SUCCESS) {
      CleanUpFailedAppend(collector, *(params->phSignalEvent), result, instance_data);
      return;
    }
    if (command == nullptr) {
      return;
    }

    size_t bytes_transferred = 0;
    const ze_image_region_t* region = *(params->ppDstRegion);

    if (region != nullptr) {
      bytes_transferred = region->width * region->height;
      if (region->depth != 0) {
        bytes_transferred *= region->depth;
      }
    }

    command->callback_id_ = zeCommandListAppendImageCopyFromMemory_id;
    collector->PostAppendMemoryCommand(
        collector, "zeCommandListAppendImageCopyFromMemory", bytes_transferred, *(params->psrcptr),
        nullptr, *(params->phSignalEvent), *(params->phCommandList), result, instance_data, kids);
  }

  static void OnExitCommandListCreate(ze_command_list_create_params_t* params, ze_result_t result,
                                      void* global_data, void** /*instance_data*/) {
    SPDLOG_TRACE("In {}, result: {}", __FUNCTION__, static_cast<uint32_t>(result));
    if (result == ZE_RESULT_SUCCESS) {
      PTI_ASSERT(**params->pphCommandList != nullptr);
      ZeCollector* collector = static_cast<ZeCollector*>(global_data);

      // dummy pair
      std::pair<uint32_t, uint32_t> oi(-1, -1);
      collector->CreateCommandListInfo(**(params->pphCommandList), *(params->phContext),
                                       *(params->phDevice), oi, false);
    }
  }

  static void OnExitCommandListCreateImmediate(ze_command_list_create_immediate_params_t* params,
                                               ze_result_t result, void* global_data,
                                               void** /*instance_data*/) {
    SPDLOG_TRACE("In {}, result: {}", __FUNCTION__, static_cast<uint32_t>(result));
    if (result == ZE_RESULT_SUCCESS) {
      PTI_ASSERT(**params->pphCommandList != nullptr);
      ZeCollector* collector = static_cast<ZeCollector*>(global_data);
      ze_device_handle_t* device_handle = params->phDevice;
      if (device_handle == nullptr) {
        return;
      }

      const ze_command_queue_desc_t* clq_desc = *params->paltdesc;
      if (clq_desc == nullptr) {
        return;
      }

      ze_command_list_handle_t* command_list = *params->pphCommandList;
      if (command_list == nullptr) {
        return;
      }

      std::pair<uint32_t, uint32_t> oi(clq_desc->ordinal, clq_desc->index);

      collector->CreateCommandListInfo(**(params->pphCommandList), *(params->phContext),
                                       *(params->phDevice), oi, true);
    }
  }

  static void OnExitCommandListDestroy(ze_command_list_destroy_params_t* params, ze_result_t result,
                                       void* global_data, void** /*instance_data*/) {
    SPDLOG_TRACE("In {}, result: {}", __FUNCTION__, static_cast<uint32_t>(result));
    if (result == ZE_RESULT_SUCCESS) {
      PTI_ASSERT(*params->phCommandList != nullptr);
      ZeCollector* collector = static_cast<ZeCollector*>(global_data);
      std::vector<ZeKernelCommandExecutionRecord> kcexec;
      {
        const std::lock_guard<std::mutex> lock(collector->lock_);
        collector->ProcessCalls(nullptr, &kcexec, nullptr);
      }

      if (collector->cb_enabled_.acallback && collector->acallback_ != nullptr) {
        collector->acallback_(collector->callback_data_, kcexec);
      }
      collector->DestroyCommandList(*params->phCommandList);
    }
  }

  static void OnExitCommandListReset(ze_command_list_reset_params_t* params, ze_result_t result,
                                     void* global_data, void** /*instance_data*/) {
    SPDLOG_TRACE("In {}, result: {:x}", __FUNCTION__, static_cast<uint32_t>(result));
    if (result != ZE_RESULT_SUCCESS) {
      return;
    }
    ZeCollector* collector = static_cast<ZeCollector*>(global_data);
    std::vector<ZeKernelCommandExecutionRecord> kcexec;
    {
      // collector->ResetCommandList(*params->phCommandList);
      const std::lock_guard<std::mutex> lock(collector->lock_);
      collector->ProcessCalls(nullptr, &kcexec, nullptr);
    }

    if (collector->cb_enabled_.acallback && collector->acallback_ != nullptr) {
      collector->acallback_(collector->callback_data_, kcexec);
    }
    collector->DoCallbackOnGPUOperationCompletion(kcexec);
    collector->ResetCommandList(*params->phCommandList);
  }

  static void OnEnterCommandQueueExecuteCommandLists(
      ze_command_queue_execute_command_lists_params_t* params, void* global_data,
      void** instance_data) {
    SPDLOG_TRACE("In {}", __FUNCTION__);
    ZeCollector* collector = static_cast<ZeCollector*>(global_data);

    uint32_t command_list_count = *params->pnumCommandLists;
    if (command_list_count == 0) {
      return;
    }

    ze_command_list_handle_t* command_lists = *params->pphCommandLists;
    if (command_lists == nullptr) {
      return;
    }
    collector->CollectOrdinalAndIndex(*(params->phCommandQueue));
    collector->PrepareToExecuteCommandLists(command_lists, command_list_count,
                                            *(params->phCommandQueue), *(params->phFence));
    (collector->*collector->swap_cmd_lists_func_)(*params->pphCommandLists, command_list_count,
                                                  instance_data, params->pphCommandLists);
  }

  static void OnExitCommandQueueExecuteCommandLists(
      ze_command_queue_execute_command_lists_params_t* params, ze_result_t result,
      void* global_data, void** instance_data, std::vector<uint64_t>* kids) {
    SPDLOG_TRACE("In {}, result: {}", __FUNCTION__, static_cast<uint32_t>(result));
    const uint64_t api_start_time = ze_instance_data.start_time_host;

    // Restore the original command list array (if we swapped it on enter) so
    // downstream tracking uses the user's handles.
    ze_command_list_handle_t* swapped_lists = nullptr;
    if (*instance_data != nullptr) {
      swapped_lists = *params->pphCommandLists;
      *params->pphCommandLists = static_cast<ze_command_list_handle_t*>(*instance_data);
    }

    if (result == ZE_RESULT_SUCCESS) {
      ZeCollector* collector = static_cast<ZeCollector*>(global_data);
      uint32_t command_list_count = *params->pnumCommandLists;
      if (command_list_count != 0) {
        ze_command_list_handle_t* command_lists = *params->pphCommandLists;
        if (command_lists != nullptr) {
          collector->PostSubmitKernelCommands(command_lists, command_list_count, kids,
                                              api_start_time);
        }
      }
    }

    delete[] swapped_lists;
  }

  static void OnExitCommandQueueSynchronize(
      [[maybe_unused]] ze_command_queue_synchronize_params_t* params, ze_result_t result,
      void* global_data, void** /*instance_data*/, std::vector<uint64_t>* kids,
      [[maybe_unused]] uint64_t synch_corrid) {
    SPDLOG_TRACE("In {}, result: {}", __FUNCTION__, static_cast<uint32_t>(result));
    ZeCollector* collector = static_cast<ZeCollector*>(global_data);
    std::vector<ZeKernelCommandExecutionRecord> kcexec;
    {
      if (result == ZE_RESULT_SUCCESS) {
        {
          const std::lock_guard<std::mutex> lock(collector->lock_);
          collector->ProcessCalls(kids, &kcexec, nullptr);
        }
        if (collector->cb_enabled_.acallback && collector->acallback_ != nullptr) {
          collector->acallback_(collector->callback_data_, kcexec);
        }
      }

      // Process generation of synch record even if result is not successful.
      if (collector->cb_enabled_.acallback && collector->options_.lz_enabled_views.synch_enabled &&
          collector->acallback_ != nullptr) {
        std::vector<ZeKernelCommandExecutionRecord> kcexec1;
        ze_command_queue_handle_t queue_h = *params->phCommandQueue;
        ze_context_handle_t ctxt_h = nullptr;
        auto it = collector->command_queues_.find(queue_h);
        if (it != collector->command_queues_.end()) {
          ctxt_h = it->second.context_;
        }
        auto rec = collector->MakeSyncRecord<zeCommandQueueSynchronize_id>(
            "zeCommandQueueSynchronize", nullptr, nullptr, ctxt_h, queue_h, nullptr, synch_corrid,
            result);
        kcexec1.push_back(std::move(rec));
        collector->acallback_(collector->callback_data_, kcexec1);
      }
    }
    collector->DoCallbackOnGPUOperationCompletion(kcexec);
  }

  static void OnExitDeviceSynchronize([[maybe_unused]] ze_device_synchronize_params_t* params,
                                      ze_result_t result, void* global_data,
                                      void** /*instance_data*/, uint64_t synch_corrid) {
    SPDLOG_TRACE("In {}, result: {}", __FUNCTION__, static_cast<uint32_t>(result));
    ZeCollector* collector = static_cast<ZeCollector*>(global_data);
    std::vector<ZeKernelCommandExecutionRecord> kcexec;
    if (result == ZE_RESULT_SUCCESS) {
      {
        const std::lock_guard<std::mutex> lock(collector->lock_);
        collector->ProcessCalls(nullptr, &kcexec, nullptr);
      }
      if (collector->cb_enabled_.acallback && collector->acallback_ != nullptr) {
        collector->acallback_(collector->callback_data_, kcexec);
      }
    }
    if (collector->cb_enabled_.acallback && collector->options_.lz_enabled_views.synch_enabled &&
        collector->acallback_ != nullptr) {
      std::vector<ZeKernelCommandExecutionRecord> kcexec1{
          collector->MakeSyncRecord<zeDeviceSynchronize_id>("zeDeviceSynchronize", nullptr, nullptr,
                                                            nullptr, nullptr, nullptr, synch_corrid,
                                                            result)};
      collector->acallback_(collector->callback_data_, kcexec1);
    }
    collector->DoCallbackOnGPUOperationCompletion(kcexec);
  }

  static void OnExitCommandQueueCreate(ze_command_queue_create_params_t* params,
                                       [[maybe_unused]] ze_result_t result, void* global_data,
                                       void** /*instance_data*/) {
    SPDLOG_TRACE("In {}, result: {}", __FUNCTION__, static_cast<uint32_t>(result));
    ZeCollector* collector = static_cast<ZeCollector*>(global_data);
    ze_device_handle_t* device = params->phDevice;
    if (device == nullptr) {
      return;
    }
    const ze_command_queue_desc_t* queue_desc = *params->pdesc;
    if (queue_desc == nullptr) {
      return;
    }
    ze_command_queue_handle_t* command_queue = *params->pphCommandQueue;
    if (command_queue == nullptr) {
      return;
    }

    const std::lock_guard<std::mutex> lock(collector->lock_);
    if (collector->queue_ordinal_index_map_.count(*command_queue) == 0) {
      collector->queue_ordinal_index_map_[*command_queue] =
          std::make_pair(queue_desc->ordinal, queue_desc->index);
    }

    ZeCommandQueue desc{};
    desc.queue_ = *command_queue;
    desc.context_ = *(params->phContext);
    desc.device_ = *device;
    desc.engine_ordinal_ = queue_desc->ordinal;
    desc.engine_index_ = queue_desc->index;

    collector->command_queues_.erase(*command_queue);
    collector->command_queues_.insert({*command_queue, std::move(desc)});
  }

  static void OnExitCommandQueueDestroy(ze_command_queue_destroy_params_t* params,
                                        ze_result_t result, void* global_data,
                                        void** /*instance_data*/) {
    SPDLOG_TRACE("In {}, result: {}", __FUNCTION__, static_cast<uint32_t>(result));
    if (result == ZE_RESULT_SUCCESS) {
      ZeCollector* collector = static_cast<ZeCollector*>(global_data);
      std::vector<ZeKernelCommandExecutionRecord> kcexec;
      {
        const std::lock_guard<std::mutex> lock(collector->lock_);
        collector->ProcessCalls(nullptr, &kcexec, nullptr);
        collector->queue_ordinal_index_map_.erase(*params->phCommandQueue);
        collector->command_queues_.erase(*params->phCommandQueue);
      }

      if (collector->cb_enabled_.acallback && collector->acallback_ != nullptr) {
        collector->acallback_(collector->callback_data_, kcexec);
      }
      collector->DoCallbackOnGPUOperationCompletion(kcexec);
    }
  }

  static void OnEnterExecutableGraphDestroyExt(ze_executable_graph_destroy_ext_params_t* params,
                                               void* global_data, void** /*instance_data*/) {
    SPDLOG_TRACE("In {}", __FUNCTION__);
    auto* const collector = static_cast<ZeCollector*>(global_data);
    collector->ProcessCommandsAndReturnCommandExecutionsRecordsToUser(nullptr, nullptr);
    auto removed_instrumented_graph = collector->graph_storage_.Remove(*params->phGraph);
    if (removed_instrumented_graph) {
      collector->ReleaseInstrumentedGraph(*removed_instrumented_graph);
    }
  }

  static void OnExitKernelSetGroupSize(ze_kernel_set_group_size_params_t* params,
                                       ze_result_t result, void* global_data,
                                       void** /*instance_data*/) {
    SPDLOG_TRACE("In {}, result: {}", __FUNCTION__, static_cast<uint32_t>(result));
    if (result == ZE_RESULT_SUCCESS) {
      ZeCollector* collector = static_cast<ZeCollector*>(global_data);
      ZeKernelGroupSize group_size{*(params->pgroupSizeX), *(params->pgroupSizeY),
                                   *(params->pgroupSizeZ)};
      collector->AddKernelGroupSize(*(params->phKernel), group_size);
    }
  }

  static void OnEnterModuleCreate([[maybe_unused]] ze_module_create_params_t* params,
                                  [[maybe_unused]] void* global_data, void** /*instance_data*/) {
    SPDLOG_TRACE("In {}", __FUNCTION__);
    // No need to do anything here now
  }

  static void OnExitModuleCreate(ze_module_create_params_t* params, ze_result_t result,
                                 void* global_data, void** /*instance_data*/) {
    SPDLOG_TRACE("In {}, result: {}", __FUNCTION__, static_cast<uint32_t>(result));
    if (result != ZE_RESULT_SUCCESS) {
      return;
    }
    ZeCollector* collector = static_cast<ZeCollector*>(global_data);
    ze_module_handle_t module_handle =
        (params && params->pphModule && *(params->pphModule)) ? **(params->pphModule) : nullptr;
    ze_device_handle_t device = (params && params->phDevice) ? *(params->phDevice) : nullptr;
    if (module_handle != nullptr && device != nullptr) {
      std::unique_lock<std::shared_mutex> lock(collector->module_to_device_map_lock_);
      collector->module_to_device_map_[module_handle] = device;
    }
  }

  static void OnEnterModuleDestroy([[maybe_unused]] ze_module_destroy_params_t* params,
                                   void* global_data, void** /*instance_data*/) {
    SPDLOG_TRACE("In {}", __FUNCTION__);
    ZeCollector* collector = static_cast<ZeCollector*>(global_data);
    ze_module_handle_t module_handle = (params && params->phModule) ? *(params->phModule) : nullptr;
    if (module_handle != nullptr) {
      std::unique_lock<std::shared_mutex> lock(collector->module_to_device_map_lock_);
      collector->module_to_device_map_.erase(module_handle);
    }
  }

  static void OnExitModuleDestroy([[maybe_unused]] ze_module_destroy_params_t* params,
                                  [[maybe_unused]] ze_result_t result,
                                  [[maybe_unused]] void* global_data, void** /*instance_data*/) {
    SPDLOG_TRACE("In {}, result: {}", __FUNCTION__, static_cast<uint32_t>(result));
  }

  static void OnEnterKernelCreate(ze_kernel_create_params_t* params, void* global_data,
                                  void** /*instance_data*/) {
    SPDLOG_TRACE("In {}", __FUNCTION__);
    ZeCollector* collector = static_cast<ZeCollector*>(global_data);
    ze_device_handle_t device = nullptr;
    if (collector->IsCallbackDomainEnabled(PTI_CB_DOMAIN_DRIVER_KERNEL_CREATED,
                                           PTI_CB_PHASE_API_ENTER)) {
      const ze_kernel_desc_t* desc = (params && params->pdesc) ? *(params->pdesc) : nullptr;
      const char* kname = (desc != nullptr) ? desc->pKernelName : nullptr;
      ze_module_handle_t module_handle =
          (params && params->phModule) ? *(params->phModule) : nullptr;
      {
        std::shared_lock<std::shared_mutex> lock(collector->module_to_device_map_lock_);
        auto device_handle_it = collector->module_to_device_map_.find(module_handle);
        if (device_handle_it != collector->module_to_device_map_.end()) {
          device = device_handle_it->second;
        }
      }
      collector->DoCallbackOnKernelLifecycle(
          PTI_CB_DOMAIN_DRIVER_KERNEL_CREATED, PTI_CB_PHASE_API_ENTER,
          /*context*/ nullptr,
          /*kernel*/ nullptr, module_handle, device, kname, ZE_RESULT_SUCCESS, zeKernelCreate_id);
    }
  }

  static void OnExitKernelCreate(ze_kernel_create_params_t* params, ze_result_t result,
                                 void* global_data, void** /*instance_data*/) {
    SPDLOG_TRACE("In {}, result: {}", __FUNCTION__, static_cast<uint32_t>(result));
    ZeCollector* collector = static_cast<ZeCollector*>(global_data);
    if (collector->IsCallbackDomainEnabled(PTI_CB_DOMAIN_DRIVER_KERNEL_CREATED,
                                           PTI_CB_PHASE_API_EXIT)) {
      const ze_kernel_desc_t* desc = (params && params->pdesc) ? *(params->pdesc) : nullptr;
      const char* kname = (desc != nullptr) ? desc->pKernelName : nullptr;
      ze_module_handle_t module_handle =
          (params && params->phModule) ? *(params->phModule) : nullptr;
      ze_kernel_handle_t kernel = nullptr;
      if (result == ZE_RESULT_SUCCESS && params && params->pphKernel && *(params->pphKernel)) {
        kernel = **(params->pphKernel);
      }
      ze_device_handle_t device = nullptr;
      {
        std::shared_lock<std::shared_mutex> lock(collector->module_to_device_map_lock_);
        auto device_handle_it = collector->module_to_device_map_.find(module_handle);
        if (device_handle_it != collector->module_to_device_map_.end()) {
          device = device_handle_it->second;
        }
      }
      collector->DoCallbackOnKernelLifecycle(
          PTI_CB_DOMAIN_DRIVER_KERNEL_CREATED, PTI_CB_PHASE_API_EXIT,
          /*context*/ nullptr, kernel, module_handle, device, kname, result, zeKernelCreate_id);
    }
  }

  static void OnEnterKernelDestroy(ze_kernel_destroy_params_t* params, void* global_data,
                                   void** /*instance_data*/) {
    SPDLOG_TRACE("In {}", __FUNCTION__);
    ZeCollector* collector = static_cast<ZeCollector*>(global_data);
    if (collector->IsCallbackDomainEnabled(PTI_CB_DOMAIN_DRIVER_KERNEL_DESTROYED,
                                           PTI_CB_PHASE_API_ENTER)) {
      ze_kernel_handle_t kernel = (params && params->phKernel) ? *(params->phKernel) : nullptr;
      collector->DoCallbackOnKernelLifecycle(PTI_CB_DOMAIN_DRIVER_KERNEL_DESTROYED,
                                             PTI_CB_PHASE_API_ENTER,
                                             /*context*/ nullptr, kernel, nullptr, nullptr, nullptr,
                                             ZE_RESULT_SUCCESS, zeKernelDestroy_id);
    }
  }

  static void OnExitKernelDestroy(ze_kernel_destroy_params_t* params, ze_result_t result,
                                  void* global_data, void** /*instance_data*/) {
    SPDLOG_TRACE("In {}, result: {}", __FUNCTION__, static_cast<uint32_t>(result));
    ZeCollector* collector = static_cast<ZeCollector*>(global_data);
    if (result == ZE_RESULT_SUCCESS) {
      collector->RemoveKernelGroupSize(*(params->phKernel));
      collector->kernel_name_cache_.RemoveKernel(*(params->phKernel));
    }
    if (collector->IsCallbackDomainEnabled(PTI_CB_DOMAIN_DRIVER_KERNEL_DESTROYED,
                                           PTI_CB_PHASE_API_EXIT)) {
      ze_kernel_handle_t kernel = (params && params->phKernel) ? *(params->phKernel) : nullptr;
      collector->DoCallbackOnKernelLifecycle(
          PTI_CB_DOMAIN_DRIVER_KERNEL_DESTROYED, PTI_CB_PHASE_API_EXIT,
          /*context*/ nullptr, kernel, nullptr, nullptr, nullptr, result, zeKernelDestroy_id);
    }
  }

  static void OnEnterContextDestroy(ze_context_destroy_params_t* params, void* global_data,
                                    void** /*instance_data*/) {
    SPDLOG_TRACE("In {}", __FUNCTION__);
    auto* const ctx = *(params->phContext);
    if (!ctx) {
      return;
    }
    auto* const collector = static_cast<ZeCollector*>(global_data);
    for (const auto& graph_info : collector->graph_storage_.RemoveContext(ctx)) {
      collector->ReleaseInstrumentedGraph(*graph_info);
    }
    collector->ProcessCommandsAndReturnCommandExecutionsRecordsToUser(nullptr, nullptr);
    collector->event_cache_.ReleaseContext(*(params->phContext));
    collector->event_pool_manager_.Clear(*(params->phContext));
  }

  static void OnExitContextDestroy(ze_context_destroy_params_t* params, ze_result_t result,
                                   void* global_data, void** /*instance_data*/) {
    SPDLOG_TRACE("In {}, result: {}", __FUNCTION__, static_cast<uint32_t>(result));
    if (result == ZE_RESULT_SUCCESS) {
      ZeCollector* collector = static_cast<ZeCollector*>(global_data);
      collector->event_pools_observer_.ClearContext(*(params->phContext));
    }
  }

  static void OnEnterCommandListImmediateAppendCommandListsExp(
      ze_command_list_immediate_append_command_lists_exp_params_t* params, void* global_data,
      void** instance_data) {
    SPDLOG_TRACE("In {}", __FUNCTION__);
    PrepareToImmediateAppendCommandLists(params, global_data, instance_data);
  }

  static void OnExitCommandListImmediateAppendCommandListsExp(
      ze_command_list_immediate_append_command_lists_exp_params_t* params, ze_result_t result,
      void* global_data, void** instance_data) {
    SPDLOG_TRACE("In {}, result: {}", __FUNCTION__, static_cast<uint32_t>(result));
    PostImmediateAppendCommandLists(params, result, global_data, instance_data);
  }

  static void OnEnterCommandListImmediateAppendCommandListsWithParameters(
      ze_command_list_immediate_append_command_lists_with_parameters_params_t* params,
      void* global_data, void** instance_data) {
    SPDLOG_TRACE("In {}", __FUNCTION__);
    PrepareToImmediateAppendCommandLists(params, global_data, instance_data);
  }

  static void OnExitCommandListImmediateAppendCommandListsWithParameters(
      ze_command_list_immediate_append_command_lists_with_parameters_params_t* params,
      ze_result_t result, void* global_data, void** instance_data) {
    SPDLOG_TRACE("In {}, result: {}", __FUNCTION__, static_cast<uint32_t>(result));
    PostImmediateAppendCommandLists(params, result, global_data, instance_data);
  }

  template <typename Params>
  static void PrepareToImmediateAppendCommandLists(Params* params, void* global_data,
                                                   void** instance_data) {
    ZeCollector* collector = static_cast<ZeCollector*>(global_data);

    auto command_list_count = *params->pnumCommandLists;
    if (command_list_count == 0) {
      return;
    }

    auto* command_lists = *params->pphCommandLists;
    if (command_lists == nullptr) {
      return;
    }

    auto imm_command_list = *(params->phCommandListImmediate);

    collector->CollectOrdinalAndIndex(imm_command_list);
    collector->PrepareToExecuteCommandLists(
        command_lists, command_list_count,
        reinterpret_cast<ze_command_queue_handle_t>(imm_command_list), nullptr);
    (collector->*collector->swap_cmd_lists_func_)(command_lists, command_list_count, instance_data,
                                                  params->pphCommandLists);
  }

  template <typename Params>
  static void PostImmediateAppendCommandLists(Params* params, ze_result_t result, void* global_data,
                                              void** instance_data) {
    ze_command_list_handle_t* swapped_lists = nullptr;
    if (*instance_data != nullptr) {
      swapped_lists = *params->pphCommandLists;
      *params->pphCommandLists = static_cast<ze_command_list_handle_t*>(*instance_data);
      *instance_data = nullptr;
    }

    if (result == ZE_RESULT_SUCCESS) {
      auto* collector = static_cast<ZeCollector*>(global_data);
      uint32_t command_list_count = *params->pnumCommandLists;
      if (command_list_count != 0 && *params->pphCommandLists != nullptr) {
        collector->PostSubmitKernelCommands(*params->pphCommandLists, command_list_count, nullptr,
                                            ze_instance_data.start_time_host);
      }
    }
    delete[] swapped_lists;
  }

  // PTI_GRAPH_SYNC_TIMEOUT_MS: timeout for waiting on the previous replay of a graph.
  // Default 10000 ms; a negative value means wait forever.
  static uint64_t GetGraphExecutionTimeoutNs() {
    static const uint64_t timeout_ns = []() -> uint64_t {
      constexpr uint64_t kDefaultNs =
          std::chrono::nanoseconds(std::chrono::milliseconds(10000)).count();
      const std::string env = utils::GetEnv("PTI_GRAPH_SYNC_TIMEOUT_MS");
      if (env.empty()) {
        return kDefaultNs;
      }
      try {
        std::size_t parsed = 0;
        const long long ms = std::stoll(env, &parsed);
        if (parsed != env.size()) {
          return kDefaultNs;
        }
        constexpr uint64_t kNsPerMs = 1000000ULL;
        if (ms < 0 ||
            static_cast<uint64_t>(ms) > (std::numeric_limits<uint64_t>::max)() / kNsPerMs) {
          return (std::numeric_limits<uint64_t>::max)();
        }
        return static_cast<uint64_t>(ms) * kNsPerMs;
      } catch (...) {
        return kDefaultNs;
      }
    }();
    return timeout_ns;
  }

  std::pair<ze_event_handle_t, bool> SynchronizePreviousExecution(ZeGraphInfo* graph_info) {
    const auto kExecutionTimeout = GetGraphExecutionTimeoutNs();
    auto& execution = graph_info->execution;
    if (!execution.graph_execution_event || execution.graph_execution_event->Empty()) {
      SPDLOG_TRACE("No previous execution of graph {} to synchronize",
                   static_cast<const void*>(graph_info->graph));
      return {nullptr, true};
    }

    if (!execution.graph_execution_event->Ready()) {
      if (execution.sync_timeout) {
        SPDLOG_WARN(
            "Previous execution of graph {} has already timed out. Skipping synchronization.",
            static_cast<const void*>(graph_info->graph));
        return {execution.graph_execution_event->Get(), false};
      }
      SPDLOG_INFO("Waiting for completion of previous execution of graph {}",
                  static_cast<const void*>(graph_info->graph));
      overhead::ScopedOverheadCollector overhead_collector{zeEventHostSynchronize_id};
      const auto result =
          zeEventHostSynchronize(execution.graph_execution_event->Get(), kExecutionTimeout);
      if (result != ZE_RESULT_SUCCESS) {
        execution.sync_timeout = true;
        SPDLOG_ERROR(
            "Failed to synchronize completion event {} for graph {}, result: {:x}. Timeout {} ns",
            static_cast<const void*>(execution.graph_execution_event->Get()),
            static_cast<const void*>(graph_info->graph), static_cast<uint32_t>(result),
            kExecutionTimeout);
        return {execution.graph_execution_event->Get(), false};
      }
    }
    execution.sync_timeout = false;
    return {execution.graph_execution_event->Get(), true};
  }

  bool InstrumentGraph(ZeGraphInfo& graph_info) {
    if (graph_info.execution.instrumented_executable_graph != nullptr) {
      return true;
    }

    auto dev_it = device_descriptors_.find(graph_info.device);
    if (dev_it == device_descriptors_.end() || !dev_it->second.visit.has_value()) {
      return false;
    }

    if (graph_info.execution.instrumented_graph == nullptr) {
      overhead::ScopedOverheadCollector overhead_collector{zeGraphCreateExt_id};
      auto result = l0_wrapper_.w_zeGraphCreateExt(graph_info.context, nullptr,
                                                   &graph_info.execution.instrumented_graph);
      if (result != ZE_RESULT_SUCCESS) {
        SPDLOG_ERROR("Failed to create instrumented graph for graph {}, result: {:x}",
                     static_cast<const void*>(graph_info.graph), static_cast<uint32_t>(result));
        return false;
      }
    }

    // Record a new "instrumented" graph into the primary command list with the visitor feature.
    // This enables us to clone a graph and insert our own instrumentation.
    {
      overhead::ScopedOverheadCollector overhead_collector{
          zeCommandListBeginCaptureIntoGraphExt_id};
      auto result = l0_wrapper_.w_zeCommandListBeginCaptureIntoGraphExt(
          graph_info.primary_command_list, graph_info.execution.instrumented_graph, nullptr);
      if (result != ZE_RESULT_SUCCESS) {
        SPDLOG_ERROR("Failed to begin capture into instrumented graph for graph {}, result: {:x}",
                     static_cast<const void*>(graph_info.graph), static_cast<uint32_t>(result));
        return false;
      }
    }

    std::vector<std::shared_ptr<ZeKernelCommand>> commands;
    auto visit_result = ZE_RESULT_SUCCESS;
    try {
      auto visitor = ZeCommandVisitor{*dev_it->second.visit, &event_pool_manager_};
      std::tie(commands, visit_result) =
          visitor.GraphVisit(dev_it->second, graph_info, graph_info.graph);
    } catch (const std::exception& e) {
      SPDLOG_ERROR("Exception occurred during graph visit for graph {}: {}",
                   static_cast<const void*>(graph_info.graph), e.what());
      visit_result = ZE_RESULT_ERROR_UNKNOWN;
    } catch (...) {
      SPDLOG_ERROR("Unknown exception occurred during graph visit for graph {}",
                   static_cast<const void*>(graph_info.graph));
      visit_result = ZE_RESULT_ERROR_UNKNOWN;
    }

    ze_graph_handle_t captured_graph = nullptr;
    {
      overhead::ScopedOverheadCollector overhead_collector{zeCommandListEndGraphCaptureExt_id};
      auto end_result = l0_wrapper_.w_zeCommandListEndGraphCaptureExt(
          graph_info.primary_command_list, nullptr, &captured_graph);
      if (end_result != ZE_RESULT_SUCCESS) {
        SPDLOG_ERROR("Failed to end capture into instrumented graph for graph {}, result: {:x}",
                     static_cast<const void*>(graph_info.graph), static_cast<uint32_t>(end_result));
        return false;
      }
    }

    if (visit_result != ZE_RESULT_SUCCESS) {
      SPDLOG_ERROR("Failed to visit graph {}, result: {:x}",
                   static_cast<const void*>(graph_info.graph), static_cast<uint32_t>(visit_result));
      return false;
    }

    PTI_ASSERT(captured_graph == graph_info.execution.instrumented_graph);
    SPDLOG_INFO(
        "Capturing graph {} into instrumented graph {} is done. This graph contains {} commands.",
        static_cast<const void*>(graph_info.graph),
        static_cast<const void*>(graph_info.execution.instrumented_graph), commands.size());

    {
      overhead::ScopedOverheadCollector overhead_collector{zeGraphInstantiateExt_id};
      auto inst_result =
          l0_wrapper_.w_zeGraphInstantiateExt(graph_info.execution.instrumented_graph, nullptr,
                                              &graph_info.execution.instrumented_executable_graph);
      if (inst_result != ZE_RESULT_SUCCESS) {
        SPDLOG_ERROR("Failed to instantiate instrumented graph for graph {}, result: {:x}",
                     static_cast<const void*>(graph_info.graph),
                     static_cast<uint32_t>(inst_result));
        return false;
      }
    }
    SPDLOG_INFO("Finished generating instrumented executable graph {} from instrumented graph {}",
                static_cast<const void*>(graph_info.execution.instrumented_executable_graph),
                static_cast<const void*>(graph_info.execution.instrumented_graph));

    graph_info.execution.graph_commands = std::move(commands);
    return true;
  }

  void ReleaseInstrumentedGraph(ZeGraphInfo& graph_info) {
    const std::lock_guard<std::mutex> lock(graph_info.execution_mutex);
    auto& execution = graph_info.execution;
    if (!execution.instrumented_graph && !execution.instrumented_executable_graph) {
      return;
    }

    if (!SynchronizePreviousExecution(&graph_info).second) {
      SPDLOG_WARN("Leaking instrumented graphs of graph {}: previous execution did not complete",
                  static_cast<const void*>(graph_info.graph));
      return;
    }

    if (execution.instrumented_executable_graph) {
      overhead::ScopedOverheadCollector overhead_collector{zeExecutableGraphDestroyExt_id};
      auto result =
          l0_wrapper_.w_zeExecutableGraphDestroyExt(execution.instrumented_executable_graph);
      if (result != ZE_RESULT_SUCCESS) {
        SPDLOG_ERROR("Failed to destroy instrumented executable graph {}, result: {:x}",
                     static_cast<const void*>(execution.instrumented_executable_graph),
                     static_cast<uint32_t>(result));
        return;
      }
      execution.instrumented_executable_graph = nullptr;
    }

    if (execution.instrumented_graph) {
      overhead::ScopedOverheadCollector overhead_collector{zeGraphDestroyExt_id};
      auto result = l0_wrapper_.w_zeGraphDestroyExt(execution.instrumented_graph);
      if (result != ZE_RESULT_SUCCESS) {
        SPDLOG_ERROR("Failed to destroy instrumented graph {}, result: {:x}",
                     static_cast<const void*>(execution.instrumented_graph),
                     static_cast<uint32_t>(result));
        return;
      }
      execution.instrumented_graph = nullptr;
    }
  }

  static void OnEnterCommandListAppendGraphExt(ze_command_list_append_graph_ext_params_t* params,
                                               void* global_data, void** instance_data) {
    SPDLOG_TRACE("In {}", __FUNCTION__);
    auto* const collector = static_cast<ZeCollector*>(global_data);

    const auto graph_info = collector->graph_storage_.GetInfo(*params->phGraph);
    if (!graph_info) {
      SPDLOG_ERROR("Failed to get graph info");
      return;
    }

    auto* const app_signal_event = *params->phSignalEvent;
    ze_event_handle_t completion_event = nullptr;

    const std::lock_guard<std::mutex> replay_lock(graph_info->execution_mutex);
    // TODO(PTI): We are serializing graph execution to simplify the
    // implementation. We should consider parallelizing this in the future e.g., create another
    // instrumented graph for overlapping executions. Executions records should be processed again
    // to make sure all timestamps are collected.
    // Check graph
    auto [graph_completion_event, success] =
        collector->SynchronizePreviousExecution(graph_info.get());
    if (!success) {
      SPDLOG_WARN(
          "Skipping replay trace due to failed synchronization of previous execution of graph {} "
          "with completion event {}",
          static_cast<const void*>(graph_info->graph),
          static_cast<const void*>(graph_completion_event));
      return;
    }
    collector->ProcessCommandsAndReturnCommandExecutionsRecordsToUser(nullptr,
                                                                      graph_completion_event);
    if (!collector->InstrumentGraph(*graph_info)) {
      return;
    }
    if (!graph_info->execution.graph_execution_event ||
        graph_info->execution.graph_execution_event->Empty()) {
      graph_info->execution.graph_execution_event = std::make_shared<ZeEventView<ZeEventPool>>(
          collector->event_pool_manager_.AcquireEvent(graph_info->context));
    }
    graph_info->execution.graph_execution_event->ResetSignal();
    completion_event = graph_info->execution.graph_execution_event->Get();

    uint64_t host_timestamp = 0;
    uint64_t device_timestamp = 0;  // in ticks
    auto status =
        collector->GetDeviceTimestamps(graph_info->device, &host_timestamp, &device_timestamp);
    PTI_ASSERT(status == ZE_RESULT_SUCCESS);
    ze_instance_data.timestamp_host = host_timestamp;
    ze_instance_data.timestamp_device = device_timestamp;

    // The GPU operations of the Graph execution have the ID of the Level Zero call that appends
    // the Graph (as for a single append, PrepareToAppendKernelCommand)
    const uint64_t graph_cid = CurrentZeCallCid();
    *params->phGraph = graph_info->execution.instrumented_executable_graph;
    *params->phSignalEvent = completion_event;
    SPDLOG_TRACE(
        "Replacing user graph {} with instrumented graph {} and user event {} with swap event {}",
        static_cast<const void*>(graph_info->graph),
        static_cast<const void*>(graph_info->execution.instrumented_executable_graph),
        static_cast<const void*>(app_signal_event), static_cast<const void*>(completion_event));
    try {
      auto graph_data = std::make_unique<ZeGraphAppendInstanceData>(
          ZeGraphAppendInstanceData{graph_info, app_signal_event, completion_event, host_timestamp,
                                    device_timestamp, graph_cid});
      *instance_data = graph_data.release();
    } catch (const std::bad_alloc&) {
      SPDLOG_ERROR("Failed to allocate ZeGraphAppendInstanceData");
      *instance_data = nullptr;
    }
  }
  static void OnExitCommandListAppendGraphExt(ze_command_list_append_graph_ext_params_t* params,
                                              ze_result_t result, void* global_data,
                                              void** instance_data) {
    SPDLOG_TRACE("In {}, result: {:x}", __FUNCTION__, static_cast<uint32_t>(result));
    const uint64_t api_start_time = ze_instance_data.start_time_host;
    auto* const graph_append_data = static_cast<ZeGraphAppendInstanceData*>(*instance_data);
    if (!graph_append_data) {
      return;
    }
    std::unique_ptr<ZeGraphAppendInstanceData> graph_data(graph_append_data);
    if (result != ZE_RESULT_SUCCESS) {
      const std::lock_guard<std::mutex> exec_lock(graph_data->graph_info->execution_mutex);
      graph_append_data->graph_info->execution.sync_timeout = false;
      graph_append_data->graph_info->execution.graph_execution_event.reset();
      SPDLOG_WARN("User graph append failed: {:x}", static_cast<uint32_t>(result));
      return;
    }
    auto* const collector = static_cast<ZeCollector*>(global_data);
    if (graph_append_data->user_graph_signal_event) {
      SPDLOG_TRACE("Chaining user graph completion signal {} with swap event {}",
                   static_cast<const void*>(graph_append_data->user_graph_signal_event),
                   static_cast<const void*>(graph_append_data->graph_completion_event));
      auto cmd_list = *params->phCommandList;
      const bool success =
          collector->IsCommandListInOrder(cmd_list)
              ? A2AppendSignalEvent(cmd_list, graph_append_data->user_graph_signal_event)
              : A2AppendWaitAndSignalEvent(cmd_list, graph_append_data->user_graph_signal_event,
                                           graph_append_data->graph_completion_event);
      if (!success) {
        SPDLOG_ERROR("Failed to chain user graph completion signal with user's events");
      }
    }

    {
      const std::lock_guard<std::mutex> graph_lock(graph_data->graph_info->execution_mutex);
      const std::lock_guard<std::mutex> collector_lock(collector->lock_);
      collector->submitted_commands_.emplace_back(
          std::make_unique<ZeBatchedExecution>(ZeBatchedExecution{
              graph_append_data->graph_info->execution.graph_execution_event,
              graph_append_data->user_graph_signal_event,
              graph_append_data->submit_time_host,
              graph_append_data->submit_time_device,
              graph_append_data->graph_correlation_id,
              graph_data->graph_info->execution.graph_commands,
              api_start_time,
          }));
    }
  }

  using SwapCmdListsFn = void (ZeCollector::*)(ze_command_list_handle_t* old_command_lists,
                                               uint32_t command_list_count, void** instance_data,
                                               ze_command_list_handle_t** executed_command_lists);

  using DeviceSubmission =
      std::variant<std::shared_ptr<ZeKernelCommand>, std::unique_ptr<ZeBatchedExecution>>;

  zel_tracer_handle_t tracer_ = nullptr;
  CollectorOptions options_ = {};
  bool driver_introspection_capable_ = false;
  bool driver_supports_counter_events_ = false;
  // Enabled if any driver on the system supports the visitor extension. In that case, we can
  // support swapping the user's command list with an instrumented command list to capture all GPU
  // activity.
  SwapCmdListsFn swap_cmd_lists_func_ =
      &ZeCollector::DisabledSwapCommandListsWithInstrumentedCommandLists;
  bool loader_dynamic_tracing_capable_ = false;
  CallbacksEnabled cb_enabled_ = {};
  OnZeKernelFinishCallback acallback_ = nullptr;
  OnZeApiCallsFinishCallback fcallback_ = nullptr;
  void* callback_data_ = nullptr;
  std::mutex lock_;
  // Devices whose large sync skew was reported; guarded by lock_. A handful at most.
  std::vector<ze_device_handle_t> large_skew_reported_;

#include <tracing.gen>  // Auto-generated callbacks

  // mode=0 implies full apis; mode=2 is Local
  ZeCollectionMode collection_mode_ = ZeCollectionMode::kFull;

  // Owns swap events. To ensure proper destruction order, event_pool_manager_ should be declared
  // before other members that may use it, so they can release the events
  // event_pool_manager_ owns.
  ZeEventPoolManager event_pool_manager_;

  Level0Wrapper l0_wrapper_;

  ZeGraphStorage graph_storage_;

  // ZeKernelCommand objects are shared w/ ZeCommandListInfo
  std::list<DeviceSubmission> submitted_commands_;
  // keep track of destroyed events, not request their status
  // CCL workloads often destroy events
  std::unordered_set<ze_event_handle_t> destroyed_events_;

  mutable std::shared_mutex command_list_map_mutex_;
  ZeCommandListMap command_list_map_;
  ZeImageSizeMap image_size_map_;
  ZeKernelGroupSizeMap kernel_group_size_map_;
  ZeKernelNameCache<> kernel_name_cache_;
  ZeDeviceMap device_map_;
  std::unordered_map<ze_device_handle_t, ZeDeviceDescriptor> device_descriptors_;
  std::unordered_map<ze_module_handle_t, ze_device_handle_t> module_to_device_map_;
  std::shared_mutex module_to_device_map_lock_;

  ZeEventCache event_cache_;

  std::map<ze_command_queue_handle_t, std::pair<uint32_t, uint32_t>> queue_ordinal_index_map_;

  std::map<ze_command_queue_handle_t, ZeCommandQueue> command_queues_;
  std::map<ze_fence_handle_t, ze_command_queue_handle_t> fence_queue_map_;

  // Keeps track of EventPools in Full collection mode,
  // queries event pools in Local mode -
  // all is to find out if GPU operation event is regular or counter-based, and
  // if regular - may be already has timestamp property
  ZeEventPoolsObserver event_pools_observer_;

  // Multiple subscribers support with subscriber handle-based access
  // important that container is ordered, callbacks should be called in an order

  SubscribersCollection cb_subscribers_collection_;
  mutable std::shared_mutex subscribers_mutex_;

  std::atomic<ZeCollectionState> collection_state_ = ZeCollectionState::kNormal;

  // pointer to state of an object that created ZeCollector
  // a way to communicate abnormal situations
  std::atomic<pti_result>* parent_state_ = nullptr;

  class ZeStartStopModeChanger {
   public:
    explicit ZeStartStopModeChanger(ZeCollector* collector)
        : ref_count(0), parent_collector_(collector) {}

    // switches to fully start tracing mode - only if we are not already in start mode.  Else
    // records another view_kind active in region.
    inline uint64_t ToStartTracing() {
      const std::lock_guard<std::mutex> lock(ss_lock_);
      if (ref_count) {
        ref_count++;
        return ref_count;
      }
      if (parent_collector_->options_.disabled_mode) {
        ze_result_t status = parent_collector_->l0_wrapper_.w_zelEnableTracingLayer();
        if (ZE_RESULT_SUCCESS == status) {
          PTI_ASSERT(global_ref_count == 0);
          global_ref_count++;
          SPDLOG_DEBUG(" --- In {}, Tracing ON, tid: {}", __FUNCTION__, PidTidInfo::Get().tid);
        }
      }
      parent_collector_->cb_enabled_.acallback = true;
      parent_collector_->cb_enabled_.fcallback = true;
      ref_count++;
      return ref_count;
    }

    // switches to fully stopped tracing mode - only if all previously active view_kinds are
    // disabled across all threads(ref_count drops to 0). Else records another view_kind deactivated
    // in region.
    inline uint64_t ToStopTracing() {
      SPDLOG_TRACE("In {}", __FUNCTION__);
      const std::lock_guard<std::mutex> lock(ss_lock_);
      if (ref_count > 0) ref_count--;
      if (ref_count) {
        return ref_count;
      }

      // ref_count hit 0 -- we need to ensure tracing is fully disabled
      if (parent_collector_->options_.disabled_mode) {
        // no any collector ProcessCalls or similar here -
        // all finished tasks data should be captured and handled by proper callbacks by this point
        ze_result_t status = parent_collector_->l0_wrapper_.w_zelDisableTracingLayer();
        // Clear observed event pools info as tracing is being disabled
        // even it will be further enabled - collector is blind to what happen in-between
        parent_collector_->event_pools_observer_.ClearAll();
        // Likewise for work-group sizes: zeKernelSetGroupSize calls made while tracing is off
        // are not seen, so a remembered size could be stale by the next launch.
        parent_collector_->ClearKernelGroupSizes();

        if (ZE_RESULT_SUCCESS == status) {
          global_ref_count--;
          PTI_ASSERT(global_ref_count == 0);
          SPDLOG_DEBUG(" --- In {}, Tracing OFF, tid: {}", __FUNCTION__, PidTidInfo::Get().tid);
        }
      }
      parent_collector_->cb_enabled_.fcallback = false;
      if (ZeCollectionMode::kFull != parent_collector_->collection_mode_) {
        // In Local mode, there's a chance that the graph will be destroyed and the
        // handle re-used while tracing is off. This alleviates this issue by
        // clearing the stored commands to prevents to prevent stale command
        // list and graph handles from being used.
        parent_collector_->ClearCommandListMap();
        for (const auto& [executable_graph, graph_info] :
             parent_collector_->graph_storage_.RemoveAll()) {
          parent_collector_->ReleaseInstrumentedGraph(*graph_info);
        }
      }
      return ref_count;
    }

    inline bool IsTracingOn() const { return (ref_count > 0); }

   private:
    // Track enable/disable tracing layer calls on a global basis - in order to swap apis.
    // zelEnableTracingLayer and zelDisableTracingLayer are not thread specific -- and act globally.
    //      We use ref_count to track how many L0 view_kinds are enabled/disabled on a global basis.

    std::atomic<uint64_t> ref_count = 0;
    ZeCollector* parent_collector_;
    std::mutex ss_lock_;
  };
  ZeStartStopModeChanger startstop_mode_changer;
};

#endif  // PTI_TOOLS_PTI_LEVEL_ZERO_COLLECTOR_H_
