//==============================================================
// Copyright (C) Intel Corporation
//
// SPDX-License-Identifier: MIT
// =============================================================
#ifndef SRC_API_VIEW_HANDLER_H_
#define SRC_API_VIEW_HANDLER_H_

#include <spdlog/cfg/env.h>
#include <spdlog/common.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>

#include "consumer_thread.h"
#include "default_buffer_callbacks.h"
#include "pti/pti_view.h"
#include "pti_api_ids_state_maps.h"
#include "sycl/sycl_core_apis.h"

#if defined(PTI_TRACE_SYCL)
#include "sycl_collector.h"
#endif

#include "itt_collector.h"
#include "overhead_kinds.h"
#include "pti_string_pool.h"
#include "unikernel.h"
#include "utils.h"
#include "view_buffer.h"
#include "view_helpers.h"
#include "view_record_info.h"
#include "ze_collector.h"

using AskForBufferEvent = std::function<void(unsigned char**, size_t*)>;
using ReturnBufferEvent = std::function<void(unsigned char*, size_t, size_t)>;

inline void BarrierExecEvent(void* data, const ZeKernelCommandExecutionRecord& rec);

inline void BarrierMemEvent(void* data, const ZeKernelCommandExecutionRecord& rec);

inline void FenceSynchEvent(void* data, const ZeKernelCommandExecutionRecord& rec);

inline void EventSynchEvent(void* data, const ZeKernelCommandExecutionRecord& rec);

inline void CommandListSynchEvent(void* data, const ZeKernelCommandExecutionRecord& rec);

inline void CommandQueueSynchEvent(void* data, const ZeKernelCommandExecutionRecord& rec);

inline void DeviceSynchEvent(void* data, const ZeKernelCommandExecutionRecord& rec);

inline void UnknownSynchEvent(void* data, const ZeKernelCommandExecutionRecord& rec);

inline void ZeDriverEvent(void* data, const ZeKernelCommandExecutionRecord& rec);

inline void SyclRuntimeEvent(void* data, const ZeKernelCommandExecutionRecord& rec);

inline void OverheadCollectionEvent(void* data, const ZeKernelCommandExecutionRecord& rec);

inline void ZeKernelStagesCallback(void* data,
                                   std::vector<ZeKernelCommandExecutionRecord>& kcexecrec);

inline void ZeApiCallsCallback(void* data, ZeKernelCommandExecutionRecord& rec);
inline void CommunicationEvent(void* data, CommunicationRecord& rec);

inline void SyclRuntimeViewCallback(void* data, ZeKernelCommandExecutionRecord& rec);
inline void SyclApiViewCallback(void* data, ZeKernelCommandExecutionRecord& rec);
inline void OverheadCollectionCallback(void* data, ZeKernelCommandExecutionRecord& rec);

inline void GetDeviceId(char* buf, const ze_pci_ext_properties_t& pci_prop_);

enum class InternalResult {
  kStatusSuccess = 0,
  kStatusViewNotEnabled = 1,  //!< status due to a pti_view_kind not enabled
};

inline static constexpr std::array kPtiClassLzHostSynchOpApis{
    pti_api_id_driver_levelzero::zeFenceHostSynchronize_id,
    pti_api_id_driver_levelzero::zeEventHostSynchronize_id,
    pti_api_id_driver_levelzero::zeCommandQueueSynchronize_id,
    pti_api_id_driver_levelzero::zeCommandListHostSynchronize_id,
    pti_api_id_driver_levelzero::zeDeviceSynchronize_id,
};

inline static constexpr std::array kPtiClassLzGpuOpsCoreApis{
    pti_api_id_driver_levelzero::zeCommandListAppendBarrier_id,
    pti_api_id_driver_levelzero::zeCommandListAppendMemoryRangesBarrier_id,
    pti_api_id_driver_levelzero::zeCommandListAppendMemoryCopy_id,
    pti_api_id_driver_levelzero::zeCommandListAppendMemoryFill_id,
    pti_api_id_driver_levelzero::zeCommandListAppendMemoryCopyWithParameters_id,
    pti_api_id_driver_levelzero::zeCommandListAppendMemoryFillWithParameters_id,
    pti_api_id_driver_levelzero::zeCommandListAppendMemoryCopyRegion_id,
    pti_api_id_driver_levelzero::zeCommandListAppendMemoryCopyFromContext_id,
    pti_api_id_driver_levelzero::zeCommandListAppendImageCopy_id,
    pti_api_id_driver_levelzero::zeCommandListAppendImageCopyRegion_id,
    pti_api_id_driver_levelzero::zeCommandListAppendImageCopyToMemory_id,
    pti_api_id_driver_levelzero::zeCommandListAppendImageCopyToMemoryExt_id,
    pti_api_id_driver_levelzero::zeCommandListAppendImageCopyFromMemory_id,
    pti_api_id_driver_levelzero::zeCommandListAppendImageCopyFromMemoryExt_id,
    pti_api_id_driver_levelzero::zeCommandListAppendLaunchKernel_id,
    pti_api_id_driver_levelzero::zeCommandListAppendLaunchKernelWithArguments_id,
    pti_api_id_driver_levelzero::zeCommandListAppendLaunchKernelWithParameters_id,
    pti_api_id_driver_levelzero::zeCommandListAppendLaunchCooperativeKernel_id,
    pti_api_id_driver_levelzero::zeCommandListAppendLaunchKernelIndirect_id,
    pti_api_id_driver_levelzero::zeCommandListAppendLaunchMultipleKernelsIndirect_id,
    pti_api_id_driver_levelzero::zeCommandListImmediateAppendCommandListsExp_id,
    pti_api_id_driver_levelzero::zeCommandListImmediateAppendCommandListsWithParameters_id,
    pti_api_id_driver_levelzero::zeCommandListAppendGraphExt_id,
    pti_api_id_driver_levelzero::zeCommandQueueExecuteCommandLists_id,
};

template <typename T, typename M>
inline void EnableAllIndividualApis(M& mtx, T& map) {
  const std::lock_guard<std::mutex> lock(mtx);
  for (auto& [k, v] : map) {
    v = 1;
  }
}

template <typename T, typename M>
inline void DisableAllIndividualApis(M& mtx, T& map) {
  const std::lock_guard<std::mutex> lock(mtx);
  for (auto& [k, v] : map) {
    v = 0;
  }
}

inline void ResetTracingStateToAllDisabled(pti_api_group_id type) {
  SPDLOG_DEBUG("In {}, pti_group:  {}", __func__, static_cast<uint32_t>(type));
  switch (type) {
    case pti_api_group_id::PTI_API_GROUP_SYCL: {
      DisableAllIndividualApis(sycl_set_granularity_map_mtx, pti_api_id_runtime_sycl_state);
      break;
    }
    case pti_api_group_id::PTI_API_GROUP_LEVELZERO: {
      DisableAllIndividualApis(levelzero_set_granularity_map_mtx,
                               pti_api_id_driver_levelzero_state);
      break;
    }
    case pti_api_group_id::PTI_API_GROUP_OPENCL:
    case pti_api_group_id::PTI_API_GROUP_ALL:  // for now no internal call for clearing all
                                               // groups is needed.
    case pti_api_group_id::PTI_API_GROUP_HYBRID_SYCL_LEVELZERO:
    case pti_api_group_id::PTI_API_GROUP_HYBRID_SYCL_OPENCL:
    case pti_api_group_id::PTI_API_GROUP_RESERVED:
    default: {
      break;
    }
  }
}

// Non-class specific: Enable/Disable specific API specified by api_id within the api_group_id.
// Only specific types reach here -- group_all has already been accounted for in the caller.
inline pti_result SetApiTracingState(pti_api_group_id type, uint32_t api_id, uint32_t enable) {
  uint32_t new_value = (enable ? 1 : 0);
  try {
    switch (type) {
      case pti_api_group_id::PTI_API_GROUP_SYCL: {
        SPDLOG_DEBUG("In Sycl {}, pti_group:  {}, api_id: {}, enable?: {}", __FUNCTION__,
                     static_cast<uint32_t>(type), static_cast<uint32_t>(api_id), new_value);
        const std::lock_guard<std::mutex> lock(sycl_set_granularity_map_mtx);
        if (pti_api_id_runtime_sycl_state.find(api_id) != pti_api_id_runtime_sycl_state.end()) {
          pti_api_id_runtime_sycl_state[api_id] = new_value;
        } else {
          return pti_result::PTI_ERROR_BAD_API_ID;
        }
      }; break;
      case pti_api_group_id::PTI_API_GROUP_LEVELZERO: {
        SPDLOG_DEBUG("In Lz {}, pti_group:  {}, api_id: {}, enable?: {}", __FUNCTION__,
                     static_cast<uint32_t>(type), static_cast<uint32_t>(api_id), new_value);
        const std::lock_guard<std::mutex> lock(levelzero_set_granularity_map_mtx);
        if (pti_api_id_driver_levelzero_state.find(api_id) !=
            pti_api_id_driver_levelzero_state.end()) {
          pti_api_id_driver_levelzero_state[api_id] = new_value;
        } else {
          return pti_result::PTI_ERROR_BAD_API_ID;
        }
      }; break;
      case pti_api_group_id::PTI_API_GROUP_OPENCL: {
        return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
      }; break;
      case pti_api_group_id::PTI_API_GROUP_ALL:  // keep compiler happy -- if this cause of error
                                                 // check caller.
      case pti_api_group_id::PTI_API_GROUP_HYBRID_SYCL_LEVELZERO:
      case pti_api_group_id::PTI_API_GROUP_HYBRID_SYCL_OPENCL:
      case pti_api_group_id::PTI_API_GROUP_RESERVED: {
        return pti_result::PTI_ERROR_BAD_ARGUMENT;
      }; break;
    }
  } catch (const std::out_of_range&) {
    return pti_result::PTI_ERROR_BAD_ARGUMENT;
  } catch (const std::exception& e) {
    SPDLOG_ERROR("Unknown exception caught in {}: {}", __FUNCTION__, e.what());
    return pti_result::PTI_ERROR_BAD_ARGUMENT;
  }
  return PTI_SUCCESS;
}

inline static std::atomic<bool> external_collection_enabled = false;

struct PtiViewRecordHandler {
 public:
  using ViewBuffer = pti::view::utilities::ViewBuffer;
  using ViewBufferQueue = pti::view::utilities::ViewBufferQueue;
  using ViewBufferTable = pti::view::utilities::ViewBufferTable<uint32_t>;

  PtiViewRecordHandler()
      : get_new_buffer_(pti::view::defaults::DefaultBufferAllocation),
        deliver_buffer_(pti::view::defaults::DefaultRecordParser),
        user_provided_ts_func_ptr_(utils::GetRealTime) {
    // initially set logging level to warn
    // need to use warnings very carefully, only when absolutely necessary
    // as on Windows encountered it is INFO (taken from compiler define) by default (?)
    spdlog::set_level(spdlog::level::warn);
    // Read Logging level required
    // set environment variable PTILOG_LEVEL=<level>, where level=TRACE/DEBUG/INFO..
    // Logs appear only when PTI_ENABLE_LOGGING=ON => SPDLOG_ACTIVE_LEVEL=SPDLOG_LEVEL_TRACE
    auto env_string = utils::GetEnv("PTILOG_LEVEL");
    if (!env_string.empty()) {
      spdlog::cfg::helpers::load_levels(env_string);
    }
    utils::SetGlobalSpdLogPattern();

    if (!collector_) {
      CollectorOptions collector_options{};
      // TODO(PTI): Implement this better:
      // this line here is from the beginning,
      // and it is wrong as for simple API tracing - no need to trace GPU ops
      // (too much overhead)
      // However, dealing with it requires cross-thread synchronization
      collector_options.kernel_tracing = true;
      collector_ = ZeCollector::Create(&view_state_.state_, collector_options,
                                       ZeKernelStagesCallback, ZeApiCallsCallback, nullptr);
#if defined(PTI_CCL_ITT_COMPILE)
      IttCollector::Instance().SetCallback(CommunicationEvent);
#endif  // PTI_CCL_ITT_COMPILE

      overhead::SetOverheadCallback(OverheadCollectionCallback);
      // Get timevalue in nanoseconds for frequency of sync between clock sources
      // (clock_monotonic_raw and by default clock_realtime)
      //   Default is 1millisecond --- we allow any value closely bounded by 1second to
      //   1microsecond.
      const auto sync_env_string = utils::GetEnv("PTI_CONV_CLOCK_SYNC_TIME_NS");
      if (!sync_env_string.empty()) {
        try {
          const int64_t sync_env_value = std::stoi(sync_env_string);
          if (sync_env_value >= NSEC_IN_USEC &&
              sync_env_value <= NSEC_IN_SEC) {    // are we within 1micro to 1sec bounds?
            sync_clocks_every_ = sync_env_value;  // reset it.
          }

        } catch (std::invalid_argument const& /*ex*/) {
          sync_clocks_every_ = kDefaultSyncTime;  // default conversion sync time -- 1 ms.
        } catch (std::out_of_range const& /*ex*/) {
          sync_clocks_every_ = kDefaultSyncTime;  // default conversion sync time -- 1 ms.
        }
      }
      timestamp_of_last_ts_shift_ = utils::GetTime();  // CLOCK_MONOTONIC_RAW or equivalent
      SPDLOG_INFO("\tClock Sync time (ns) set at: {}", sync_clocks_every_);
      ts_shift_ = utils::ConversionFactorMonotonicRawToUnknownClock(user_provided_ts_func_ptr_);
    }
  }

  PtiViewRecordHandler(const PtiViewRecordHandler&) = delete;
  PtiViewRecordHandler& operator=(const PtiViewRecordHandler&) = delete;
  PtiViewRecordHandler(PtiViewRecordHandler&&) = delete;
  PtiViewRecordHandler& operator=(PtiViewRecordHandler&&) = delete;

  void CleanUp() {
    if (!deinit_) {
      try {
        overhead::overhead_collection_enabled = false;
        DisableTracing();
      } catch ([[maybe_unused]] const std::exception& e) {
        SPDLOG_ERROR("Exception caught in {}: {}", __FUNCTION__, e.what());
      } catch (...) {
        SPDLOG_ERROR("Unknown Exception in {}", __FUNCTION__);
      }
      if (collector_) {
#if !defined(_WIN32)
        collector_->DisableTracer();
#endif
        // TODO(PTI-446): Add a public function to manually release the collector and reset any PTI
        // resources. E.g., ptiViewShutdown, ptiShutdown, or something like that.
        // Use static pointer to avoid leak detectors complaining.
        [[maybe_unused]] static auto* const released_collector = collector_.release();
      }
      deinit_ = true;
    }
  }

  virtual ~PtiViewRecordHandler() { CleanUp(); }

  inline pti_result FlushBuffers() {
    auto result = consumer_.Push([this]() mutable {
      view_buffers_.ForEach([this](const auto&, auto&& buffer) {
        if (!buffer.IsNull()) {
          DeliverBuffer(std::move(buffer));
        }
      });
    });

    result.wait();

    return PTI_SUCCESS;
  }

  template <typename T>
  inline void InsertRecord(const T& view_record, uint32_t thread_id) {
    static_assert(std::is_trivially_copyable<T>::value,
                  "One can only insert trivially copyable types into the "
                  "ViewBuffer (view records)");
    const std::lock_guard<std::mutex> lock(insert_record_mtx_);
    auto& buffer = view_buffers_[thread_id];

    // If buffer is null, or if buffer does not have space for at least one record of the largest
    if (buffer.IsNull()) {
      RequestNewBuffer(buffer);
    }

    if (buffer.FreeBytes() >= sizeof(T)) {
      buffer.Insert(view_record);
    } else {
      // This should never happen since we ensure the buffer can at least fit the largest record,
      // but just in case.
      SPDLOG_ERROR(
          "Record of size {} bytes is large to fit in the buffer of size {} bytes. Record "
          "dropped.",
          sizeof(T), buffer.FreeBytes());
    }

    static_assert(SizeOfLargestViewRecord() != 0, "Largest record not available at compile time");
    if (buffer.FreeBytes() >= SizeOfLargestViewRecord()) {
      // There's space to insert more records. No need for swap.
      return;
    }
    // Per-flush atomic provides the release/acquire happens-before edge between the
    // producer's buffer writes and the consumer's reads. Each flush gets its own instance
    // so concurrent flushes from different threads are independent. The queue mutex alone
    // does not cover the buffer memory, which is accessed via a pointer copied independently
    // into the lambda.
    auto handoff = std::make_unique<std::atomic<unsigned char*>>(nullptr);
    handoff->store(buffer.GetBuffer(), std::memory_order_release);
    consumer_.PushAndForget(
        [this, buffer = std::move(buffer), handoff = std::move(handoff)]() mutable {
          (void)handoff->load(std::memory_order_acquire);
          if (!buffer.IsNull()) {
            DeliverBuffer(std::move(buffer));
          }
        });
  }

  inline pti_result RegisterTimestampCallback(pti_fptr_get_timestamp get_timestamp) {
    if (!get_timestamp) return pti_result::PTI_ERROR_BAD_ARGUMENT;
    const std::lock_guard<std::mutex> lock(timestamp_api_mtx_);
    user_provided_ts_func_ptr_ = get_timestamp;
    timestamp_of_last_ts_shift_ = utils::GetTime();  // CLOCK_MONOTONIC_RAW or equivalent
    ts_shift_ = utils::ConversionFactorMonotonicRawToUnknownClock(user_provided_ts_func_ptr_);
    return pti_result::PTI_SUCCESS;
  }

  inline pti_result RegisterBufferCallbacks(AskForBufferEvent&& get_new_buf,
                                            ReturnBufferEvent&& return_new_buf) {
    pti_result result = pti_result::PTI_ERROR_BAD_ARGUMENT;
    auto get_new_buffer = std::move(get_new_buf);
    auto deliver_buffer = std::move(return_new_buf);
    if (!get_new_buffer || !deliver_buffer) {
      // Keep using default callbacks
      return result;
    }

    unsigned char* raw_buffer = nullptr;
    std::size_t raw_buffer_size = 0;
    get_new_buffer(&raw_buffer, &raw_buffer_size);

    if (raw_buffer_size < SizeOfLargestViewRecord() || !raw_buffer) {
      // Keep using default callbacks
      result = pti_result::PTI_ERROR_BAD_ARGUMENT;
      deliver_buffer(raw_buffer, raw_buffer_size, 0);
    } else {
      // User callback is fine, keep memory they gave us
      result = pti_result::PTI_SUCCESS;
    }

    if (result == pti_result::PTI_SUCCESS) {
      // Use user-defined callbacks
      {
        std::lock_guard<std::mutex> cb_lock(get_new_buffer_mtx_);
        get_new_buffer_ = std::move(get_new_buffer);
      }
      {
        std::lock_guard<std::mutex> cb_lock(deliver_buffer_mtx_);
        deliver_buffer_ = std::move(deliver_buffer);
      }
    } else {
      get_new_buffer_(&raw_buffer, &raw_buffer_size);
    }

    uint32_t tid = utils::GetTid();
    auto buffer_to_replace = view_buffers_.TryTakeElement(tid);

    if (buffer_to_replace) {
      DeliverBuffer(std::move(*buffer_to_replace));
    }

    view_buffers_[tid].Refresh(raw_buffer, raw_buffer_size);
    callbacks_set_ = true;

    return result;
  }

  void EnableAllRuntimeApisWithoutGranularity() {
    const std::lock_guard<std::mutex> lock(map_granularity_set_mtx_);
    EnableAllIndividualApis(sycl_set_granularity_map_mtx, pti_api_id_runtime_sycl_state);
    map_granularity_set_[pti_api_group_id::PTI_API_GROUP_SYCL] = false;
  }

  void EnableAllDriverApisWithoutGranularity() {
    const std::lock_guard<std::mutex> lock(map_granularity_set_mtx_);
    EnableAllIndividualApis(levelzero_set_granularity_map_mtx, pti_api_id_driver_levelzero_state);
    map_granularity_set_[pti_api_group_id::PTI_API_GROUP_LEVELZERO] = false;
    map_granularity_set_[pti_api_group_id::PTI_API_GROUP_OPENCL] = false;
  }

  inline bool IsValidViewKind(pti_view_kind view_kind) {
    bool valid = true;
    if ((view_kind == pti_view_kind::PTI_VIEW_INVALID) ||
        (view_kind == pti_view_kind::PTI_VIEW_RESERVED) ||
        (static_cast<uint32_t>(view_kind) >= kPtiViewKindCount)) {
      valid = false;
    }
    return valid;
  }

  inline pti_result Enable(pti_view_kind type) {
    if (!callbacks_set_) {
      return pti_result::PTI_ERROR_NO_CALLBACKS_SET;
    }
    auto result = pti_result::PTI_SUCCESS;
    bool collection_enabled = collection_enabled_;
    bool l0_collection_type = ((type == pti_view_kind::PTI_VIEW_DEVICE_GPU_KERNEL) ||
                               (type == pti_view_kind::PTI_VIEW_DEVICE_GPU_MEM_FILL) ||
                               (type == pti_view_kind::PTI_VIEW_DEVICE_GPU_MEM_COPY) ||
                               (type == pti_view_kind::PTI_VIEW_DRIVER_API) ||
                               (type == pti_view_kind::PTI_VIEW_DEVICE_SYNCHRONIZATION) ||
                               (type == pti_view_kind::PTI_VIEW_DEVICE_GPU_MEM_COPY_P2P));

    //
    // TBD --- implement and remove the checks for below pti_view_kinds
    //
    if (type == pti_view_kind::PTI_VIEW_DEVICE_CPU_KERNEL) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }

    if (type == pti_view_kind::PTI_VIEW_COLLECTION_OVERHEAD) {
      overhead::overhead_collection_enabled = true;
    }

    if (type == pti_view_kind::PTI_VIEW_EXTERNAL_CORRELATION) {
      external_collection_enabled = true;
    }

    if (!IsValidViewKind(type)) {
      return pti_result::PTI_ERROR_BAD_ARGUMENT;
    }

    if (type == pti_view_kind::PTI_VIEW_RUNTIME_API) {
#if defined(PTI_TRACE_SYCL)
      if (GetApiViewState(pti_view_kind::PTI_VIEW_RUNTIME_API) == false) {
        SyclCollector::Instance().SetCallback(SyclRuntimeViewCallback);
        EnableAllRuntimeApisWithoutGranularity();
        SyclCollector::Instance().SetRuntimeApiEnabled(true);
        SyclCollector::Instance().EnableTracing();
        collection_enabled = true;
      }
#else
      SPDLOG_DEBUG(
          "Sycl tracing activated, but the library has not been compiled with "
          "-DPTI_TRACE_SYCL");
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
#endif
    }

    if (type == pti_view_kind::PTI_VIEW_SYCL_API) {
#if !defined(PTI_TRACE_SYCL)
      SPDLOG_DEBUG("PTI_VIEW_SYCL_API needs a library compiled with -DPTI_TRACE_SYCL");
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
#endif
#if defined(PTI_TRACE_SYCL)
      if (GetApiViewState(pti_view_kind::PTI_VIEW_SYCL_API) == false) {
        // SyclRuntimeViewCallback ends the UR calls of the collector. It makes records only when
        // PTI_VIEW_RUNTIME_API is on.
        SyclCollector::Instance().SetCallback(SyclRuntimeViewCallback);
        SyclCollector::Instance().SetSyclApiCallback(SyclApiViewCallback);
        SyclCollector::Instance().SetSyclApiEnabled(true);
        SyclCollector::Instance().SetRuntimeApiEnabled(true);
        SyclCollector::Instance().EnableTracing();
        collection_enabled = true;
      }
#endif
    }

#if defined(PTI_CCL_ITT_COMPILE)
    if (type == pti_view_kind::PTI_VIEW_COMMUNICATION) {
      if (!IttCollector::Instance().IsAvailable()) {
        return pti_result::PTI_ERROR_COLLECTOR_UNAVAILABLE;
      }
      IttCollector::Instance().SetCallback(CommunicationEvent);
      IttCollector::Instance().EnableTrace();
      collection_enabled = true;
    }
#endif  // PTI_CCL_ITT_COMPILE

    if (collector_) {
      collection_enabled = true;
      if (l0_collection_type) {
        auto it = map_view_kind_enabled.find(type);
        // We need to ensure we have enabled all to fire since we will be EnableTracing() for
        // collector in this scope
        if ((type == pti_view_kind::PTI_VIEW_DRIVER_API) &&
            (it == map_view_kind_enabled.cend() || !map_view_kind_enabled[type])) {
          EnableAllDriverApisWithoutGranularity();
        }
        if (it == map_view_kind_enabled.cend() || !map_view_kind_enabled[type]) {
          map_view_kind_enabled[type] = true;
          collector_->EnableTracing();
        }
        if (type == pti_view_kind::PTI_VIEW_DEVICE_SYNCHRONIZATION) {
          collector_->SetCollectorOptionSynchronization();
        }
        if (type == pti_view_kind::PTI_VIEW_DRIVER_API) {
          collector_->SetCollectorOptionApiCalls();
        }
      }
    }

    collection_enabled_ = collection_enabled;

    if (!collection_enabled_) {
      return pti_result::PTI_ERROR_NOT_IMPLEMENTED;
    }

    try {
      if (type != pti_view_kind::PTI_VIEW_EXTERNAL_CORRELATION) {
        SetApiViewState(type, true);

        // Note: at this point EnableTracing on collector may be on and we maybe in granular mode.
        // We hit the below reset of granular enables in case we have in Multithread scenario where
        // the overall flow is:
        //    --- start off with enable pti_view_driver_api --- setup granularity to override all
        //    --- some thread later resets to all via enable driver_api
        if (type == pti_view_kind::PTI_VIEW_DRIVER_API) {
          EnableAllDriverApisWithoutGranularity();
        }
      }
    } catch (const std::out_of_range&) {
      result = pti_result::PTI_ERROR_BAD_ARGUMENT;
    }
    return result;
  }

  inline pti_result Disable(pti_view_kind type) {
    pti_result result = pti_result::PTI_SUCCESS;
    bool l0_collection_type = ((type == pti_view_kind::PTI_VIEW_DEVICE_GPU_KERNEL) ||
                               (type == pti_view_kind::PTI_VIEW_DEVICE_GPU_MEM_FILL) ||
                               (type == pti_view_kind::PTI_VIEW_DEVICE_GPU_MEM_COPY) ||
                               (type == pti_view_kind::PTI_VIEW_DRIVER_API) ||
                               (type == pti_view_kind::PTI_VIEW_DEVICE_SYNCHRONIZATION) ||
                               (type == pti_view_kind::PTI_VIEW_DEVICE_GPU_MEM_COPY_P2P));

    if (type == pti_view_kind::PTI_VIEW_COLLECTION_OVERHEAD) {
      overhead::overhead_collection_enabled = false;
    }
    if (type == pti_view_kind::PTI_VIEW_EXTERNAL_CORRELATION) {
      external_collection_enabled = false;
    }

    if (type == pti_view_kind::PTI_VIEW_RUNTIME_API) {
#if defined(PTI_TRACE_SYCL)
      // The collector stays on for PTI_VIEW_SYCL_API
      SyclCollector::Instance().SetRuntimeApiEnabled(
          GetApiViewState(pti_view_kind::PTI_VIEW_SYCL_API));
      if (!GetApiViewState(pti_view_kind::PTI_VIEW_SYCL_API)) {
        SyclCollector::Instance().DisableTracing();
      }
#endif
    }
    if (type == pti_view_kind::PTI_VIEW_SYCL_API) {
#if defined(PTI_TRACE_SYCL)
      SyclCollector::Instance().SetSyclApiEnabled(false);
      if (!GetApiViewState(pti_view_kind::PTI_VIEW_RUNTIME_API)) {
        SyclCollector::Instance().SetRuntimeApiEnabled(false);
        SyclCollector::Instance().DisableTracing();
      }
#endif
    }
#if defined(PTI_CCL_ITT_COMPILE)
    if (type == pti_view_kind::PTI_VIEW_COMMUNICATION) {
      IttCollector::Instance().DisableTrace();
    }
#endif  // PTI_CCL_ITT_COMPILE
    if (type == pti_view_kind::PTI_VIEW_INVALID) {
      return pti_result::PTI_ERROR_BAD_ARGUMENT;
    }
    if (collector_) {
      if (l0_collection_type) {
        auto it = map_view_kind_enabled.find(type);
        if (it != map_view_kind_enabled.cend() && map_view_kind_enabled[type]) {
          map_view_kind_enabled[type] = false;
          collector_->DisableTracing();
        }
        if (type == pti_view_kind::PTI_VIEW_DEVICE_SYNCHRONIZATION) {
          collector_->UnSetCollectorOptionSynchronization();
        }
        if (type == pti_view_kind::PTI_VIEW_DRIVER_API) {
          collector_->UnSetCollectorOptionApiCalls();
        }
      }
    }

    try {
      if (type != pti_view_kind::PTI_VIEW_EXTERNAL_CORRELATION) {
        SetApiViewState(type, false);
      }
    } catch (const std::out_of_range&) {
      result = pti_result::PTI_ERROR_BAD_ARGUMENT;
    }
    if (!IsAnyViewEnabled()) {
      DisableTracing();
    }
    return result;
  }

  inline pti_result PushExternalKindId(pti_view_external_kind external_kind, uint64_t external_id) {
    pti_result result = pti_result::PTI_SUCCESS;
    SPDLOG_TRACE("In {}, ext_id: {}, ext_kind: {}", __FUNCTION__, external_id,
                 static_cast<uint32_t>(external_kind));

    pti_view_record_external_correlation record{};
    record._external_id = external_id;
    record._external_kind = external_kind;
    thread_local_map_ext_corrid_vectors[{external_kind}].push(record);

    return result;
  }

  inline pti_result PopExternalKindId(pti_view_external_kind external_kind,
                                      uint64_t* p_external_id) {
    auto result = pti_result::PTI_SUCCESS;
    auto it = thread_local_map_ext_corrid_vectors.find({external_kind});
    if (it != thread_local_map_ext_corrid_vectors.cend()) {
      // Optimization: Only copy full record if we'll need it for deferred_erase (rare case)
      // Check before pop if stack will be empty AND we're in subscriber callback
      const bool will_need_full_record =
          (it->second.size() == 1) && thread_local_is_within_subscriber_callback;

      if (will_need_full_record) {
        // RARE case: Make full copy for deferred_erase
        const auto ext_record = it->second.top();
        SPDLOG_TRACE("In {}, ext_id: {} ext_kind: {}", __FUNCTION__, ext_record._external_id,
                     static_cast<uint32_t>(external_kind));
        if (p_external_id != nullptr) {
          *p_external_id = ext_record._external_id;
        }
        it->second.pop();
        SPDLOG_TRACE("In {}, Deferring erase of External Kind: {}, id: {}", __func__,
                     static_cast<uint32_t>(external_kind), ext_record._external_id);
        thread_local_map_ext_corrid_vectors_deferred_erase[{external_kind}].push(ext_record);
        thread_local_map_ext_corrid_vectors.erase(it);
      } else {
        // TYPICAL case: Only extract the ID field we need (avoids copying full record)
        const uint64_t external_id = it->second.top()._external_id;
        SPDLOG_TRACE("In {}, ext_id: {} ext_kind: {}", __FUNCTION__, external_id,
                     static_cast<uint32_t>(external_kind));
        if (p_external_id != nullptr) {
          *p_external_id = external_id;
        }
        it->second.pop();
        if (it->second.empty()) {
          thread_local_map_ext_corrid_vectors.erase(it);
        }
      }
    } else {
      SPDLOG_TRACE("In {}, External ID Queue is empty", __FUNCTION__);
      result = pti_result::PTI_ERROR_EXTERNAL_ID_QUEUE_EMPTY;
    }
    return result;
  }

  inline const char* InsertKernel(const std::string& name) {
    // Store each distinct name once, return a stable pointer.
    return kernel_name_storage_.Get(name);
  }

  // Given enable or disable new value; the array of apis in class - class_ops; and the state_map.
  //   -- set the state of the api to the new_value for all apis in the class_ops array.
  template <typename T, size_t N>
  inline void SetGranularApis(uint32_t new_value, const std::array<T, N>& class_ops,
                              std::unordered_map<uint32_t, uint32_t>& state_map,
                              std::string_view class_name) {
    for (const auto& id : class_ops) {
      auto it = state_map.find(id);
      if (it != state_map.end()) {
        it->second = new_value;
      } else {
        SPDLOG_WARN(
            "SetGranularApis: class '{}' contains api_id {} not defined in the overall API list",
            class_name, static_cast<uint32_t>(id));
      }
    }
  }

  // Overload for SyclCoreApi arrays — extracts the id field from each entry.
  template <size_t N>
  inline void SetGranularApis(uint32_t new_value, const std::array<SyclCoreApi, N>& class_ops,
                              std::unordered_map<uint32_t, uint32_t>& state_map,
                              std::string_view class_name) {
    for (const auto& entry : class_ops) {
      const auto id = static_cast<uint32_t>(entry.id);
      auto it = state_map.find(id);
      if (it != state_map.end()) {
        it->second = new_value;
      } else {
        SPDLOG_WARN(
            "SetGranularApis: class '{}' contains api_id {} not defined in the overall API list",
            class_name, id);
      }
    }
  }

  // TODO - Assumes only Sycl runtime frontend -- extend this as we add more runtimes.
  // enables/disables (per new_value) class specific apis as defined by pti_class for tracing.
  inline pti_result SetRuntimeClassSpecificGranularIds(uint32_t new_value,
                                                       pti_api_class pti_class) {
    SPDLOG_TRACE("In {}, class: {}", __FUNCTION__, static_cast<uint32_t>(pti_class));
    switch (pti_class) {
      case pti_api_class::PTI_API_CLASS_GPU_OPERATION_CORE: {
        const std::lock_guard<std::mutex> lock{sycl_set_granularity_map_mtx};
        SetGranularApis(new_value, kSyclCoreApis, pti_api_id_runtime_sycl_state,
                        "PTI_API_CLASS_GPU_OPERATION_CORE");
        break;
      }
      case pti_api_class::PTI_API_CLASS_HOST_OPERATION_SYNCHRONIZATION:  // Does not apply to
                                                                         // runtime
      case pti_api_class::PTI_API_CLASS_ALL:
      default:
        break;
    }
    return PTI_SUCCESS;
  }

  // TODO - Assumes only Lz backend -- extend this as we add more backends.
  // enables/disables (per new_value) class specific apis as defined by pti_class for tracing.
  inline pti_result SetDriverClassSpecificGranularIds(uint32_t new_value, pti_api_class pti_class) {
    SPDLOG_TRACE("In {}, class: {}", __FUNCTION__, static_cast<uint32_t>(pti_class));
    switch (pti_class) {
      case pti_api_class::PTI_API_CLASS_HOST_OPERATION_SYNCHRONIZATION: {
        const std::lock_guard<std::mutex> lock(levelzero_set_granularity_map_mtx);
        SetGranularApis(new_value, kPtiClassLzHostSynchOpApis, pti_api_id_driver_levelzero_state,
                        "PTI_API_CLASS_HOST_OPERATION_SYNCHRONIZATION");
        break;
      }
      case pti_api_class::PTI_API_CLASS_GPU_OPERATION_CORE: {
        const std::lock_guard<std::mutex> lock(levelzero_set_granularity_map_mtx);
        SetGranularApis(new_value, kPtiClassLzGpuOpsCoreApis, pti_api_id_driver_levelzero_state,
                        "PTI_API_CLASS_GPU_OPERATION_CORE");
        break;
      }
      case pti_api_class::PTI_API_CLASS_ALL:
      default:
        break;
    }
    return PTI_SUCCESS;
  }

  inline void CheckAndSetGranularity(pti_api_group_id pti_group) {
    // TODO: potentially long scope of lock, could cause errors.
    const std::lock_guard<std::mutex> lock(map_granularity_set_mtx_);

    auto granularity_set_it = map_granularity_set_.find(pti_group);

    if (granularity_set_it == map_granularity_set_.end() || !granularity_set_it->second) {
      ResetTracingStateToAllDisabled(pti_group);
      map_granularity_set_[pti_group] = true;
    }
  }

  inline pti_result CheckGranularityAndSetState(pti_api_group_id pti_group, uint32_t api_id,
                                                uint32_t enable) {
    CheckAndSetGranularity(pti_group);
    return SetApiTracingState(pti_group, api_id, enable);
  }

  //  Resets the granularity if not set, then sets state for this group per class apis input.
  inline pti_result ProcessGroupForDriverPerClass(pti_api_group_id& pti_group, uint32_t new_value,
                                                  pti_api_class& pti_class) {
    SPDLOG_DEBUG("In {}, pti_group:  {}, pti_class: {}", __FUNCTION__,
                 static_cast<uint32_t>(pti_group), static_cast<uint32_t>(pti_class));
    CheckAndSetGranularity(pti_group);
    return SetDriverClassSpecificGranularIds(new_value, pti_class);
  }

  //  Resets the granularity if not set, then sets state for this group per class apis input.
  inline pti_result ProcessGroupForRuntimePerClass(pti_api_group_id& pti_group, uint32_t new_value,
                                                   pti_api_class& pti_class) {
    SPDLOG_DEBUG("In {}, pti_group:  {}, pti_class: {}", __FUNCTION__,
                 static_cast<uint32_t>(pti_group), static_cast<uint32_t>(pti_class));
    CheckAndSetGranularity(pti_group);
    return SetRuntimeClassSpecificGranularIds(new_value, pti_class);
  }

  inline pti_result GetState() { return view_state_.GetState(); }
  inline void SetState(pti_result new_state) { view_state_.SetState(new_state); }

  inline pti_result GPULocalAvailable() {
    if (collector_) {
      if (collector_->IsIntrospectionCapable() && collector_->IsDynamicTracingCapable()) {
        return pti_result::PTI_SUCCESS;
      }
      return pti_result::PTI_ERROR_L0_LOCAL_PROFILING_NOT_SUPPORTED;
    }
    return pti_result::PTI_ERROR_INTERNAL;
  }
  inline uint64_t GetUserTimestamp() { return (*user_provided_ts_func_ptr_.load())(); }

  inline int64_t GetTimeShift() {
    const std::lock_guard<std::mutex> lock(timestamp_api_mtx_);

    uint64_t now = utils::GetTime();  // CLOCK_MONOTONIC_RAW or equivalent
    if ((now - timestamp_of_last_ts_shift_) > sync_clocks_every_) {
      timestamp_of_last_ts_shift_ = utils::GetTime();  // CLOCK_MONOTONIC_RAW or equivalent
      ts_shift_ = utils::ConversionFactorMonotonicRawToUnknownClock(user_provided_ts_func_ptr_);
    }
    return ts_shift_;
  }

  // Callback API
  // Multiple subscriber support with ID-based management
  inline pti_result CallbackSubscribe(pti_callback_subscriber_handle* subscriber,
                                      pti_callback_function callback, void* user_data) {
    if (subscriber == nullptr || callback == nullptr) {
      return PTI_ERROR_BAD_ARGUMENT;
    }
    // Limitation (hopefully temporal) Callbacks only supported when kernel tracing is ON
    if (collector_ && collector_->IsTracingOn() &&
        collector_->GetCollectorOptions().kernel_tracing) {
      auto subscriber_handle = collector_->AddCallbackSubscriber(callback, user_data);
      if (subscriber_handle == nullptr) {
        SPDLOG_ERROR("Failed to add callback subscriber");
        return PTI_ERROR_INTERNAL;
      }
      *subscriber = subscriber_handle;
      return PTI_SUCCESS;
    }
    return PTI_ERROR_NO_GPU_VIEWS_ENABLED;
  }

  inline pti_result CallbackUnsubscribe(pti_callback_subscriber_handle subscriber_handle) {
    if (subscriber_handle == nullptr) {
      return PTI_ERROR_BAD_ARGUMENT;
    }
    if (collector_) {
      auto result = collector_->RemoveCallbackSubscriber(subscriber_handle);
      if (result != pti_result::PTI_SUCCESS) {
        SPDLOG_ERROR("Failed to unsubscribe callback: {}", static_cast<uint32_t>(result));
        return result;
      }
      return PTI_SUCCESS;
    }
    return PTI_ERROR_INTERNAL;
  }

  inline pti_result CallbackEnableDomain(pti_callback_subscriber_handle subscriber,
                                         pti_callback_domain domain, uint32_t enter_cb,
                                         uint32_t exit_cb) {
    if (collector_) {
      auto result = collector_->EnableCallbackDomain(subscriber, domain, enter_cb, exit_cb);
      if (result != pti_result::PTI_SUCCESS) {
        SPDLOG_ERROR("Failed to enable domain: {}", static_cast<uint32_t>(result));
        return result;
      }
      return PTI_SUCCESS;
    }
    return PTI_ERROR_INTERNAL;
  }

  inline pti_result CallbackDisableDomain(pti_callback_subscriber_handle subscriber,
                                          pti_callback_domain domain) {
    if (collector_) {
      auto result = collector_->DisableCallbackDomain(subscriber, domain);
      if (result != pti_result::PTI_SUCCESS) {
        SPDLOG_ERROR("Failed to disable domain: {}", static_cast<uint32_t>(result));
        return result;
      }
      return PTI_SUCCESS;
    }
    return PTI_ERROR_INTERNAL;
  }

  inline pti_result CallbackDisableAllDomains(pti_callback_subscriber_handle subscriber) {
    if (collector_) {
      auto result = collector_->DisableAllCallbackDomains(subscriber);
      if (result != pti_result::PTI_SUCCESS) {
        SPDLOG_ERROR("Failed to disable all domains: {}", static_cast<uint32_t>(result));
        return result;
      }
      return PTI_SUCCESS;
    }
    return PTI_ERROR_INTERNAL;
  }

 private:
  inline void RequestNewBuffer(pti::view::utilities::ViewBuffer& buffer) {
    unsigned char* raw_buffer = nullptr;
    std::size_t buffer_size = 0;
    {
      std::lock_guard<std::mutex> cb_lock(get_new_buffer_mtx_);
      get_new_buffer_(&raw_buffer, &buffer_size);
    }
    buffer.Refresh(raw_buffer, buffer_size);
  }

  inline void DeliverBuffer(pti::view::utilities::ViewBuffer&& buffer) {
    auto buffer_to_deliver = std::move(buffer);
    {
      std::lock_guard<std::mutex> cb_lock(deliver_buffer_mtx_);
      if (buffer_to_deliver.GetBuffer()) {
        deliver_buffer_(buffer_to_deliver.GetBuffer(), buffer_to_deliver.GetBufferSize(),
                        buffer_to_deliver.GetValidBytes());
      }
    }
  }

  inline void DisableTracing() {
#if defined(PTI_TRACE_SYCL)
    SyclCollector::Instance().DisableTracing();
#endif
    collection_enabled_ = false;
  }
  std::unique_ptr<ZeCollector> collector_ = nullptr;
  std::atomic<bool> collection_enabled_ = false;
  // Internal PTI state.
  // If abnormal situation happens - this variable will be set the corresponding value
  ViewState& view_state_ = ViewStateInstance();
  std::atomic<bool> callbacks_set_ = false;
  AskForBufferEvent get_new_buffer_;
  ReturnBufferEvent deliver_buffer_;
  mutable std::mutex get_new_buffer_mtx_;
  mutable std::mutex deliver_buffer_mtx_;
  mutable std::mutex timestamp_api_mtx_;
  mutable std::mutex insert_record_mtx_;  // protecting writing to buffers, as different threads
                                          // might be writing to the same buffer
  mutable std::mutex map_granularity_set_mtx_;

  StringPool kernel_name_storage_;
  ViewBufferTable view_buffers_;
  pti::view::BufferConsumer consumer_ = {};  // Starts thread
  std::atomic<pti_fptr_get_timestamp> user_provided_ts_func_ptr_ = nullptr;
  int64_t ts_shift_ = 0;  // conversion factor for switching from default clock to user provided
                          // one(defaults to monotonic raw)
  uint64_t timestamp_of_last_ts_shift_ = 0;  // every 1 second we recalculate time_shift_
  inline static constexpr auto kDefaultSyncTime = 1'000'000ULL;
  uint64_t sync_clocks_every_ =
      kDefaultSyncTime;  // time in nanoseconds, sync every millisecond by default --- this can be
                         // overridden by the env variable PTI_CONV_CLOCK_SYNC_TIME_NS.
  std::atomic<bool> deinit_ = false;

  std::map<pti_api_group_id, std::atomic<bool>>
      map_granularity_set_;  // Are we in granular (individual api) mode for this api_group?
};

// Required to access buffer from ze_collector callbacks
inline static auto& Instance() {
  static PtiViewRecordHandler data_container{};
  return data_container;
}

inline pti_result GetNextRecord(uint8_t* buffer, size_t valid_bytes,
                                pti_view_record_base** record) {
  if (!record) {
    return pti_result::PTI_ERROR_BAD_ARGUMENT;
  }

  pti::view::utilities::ViewBuffer view_buffer(buffer, valid_bytes, valid_bytes);

  if (view_buffer.IsNull() || !view_buffer.GetValidBytes()) {
    return pti_result::PTI_STATUS_END_OF_BUFFER;
  }

  auto* current_record = *record;

  // User passed a nullptr for the record. Give them the first record.
  if (!current_record) {
    *record = view_buffer.Peek<pti_view_record_base>();
    return pti_result::PTI_SUCCESS;
  }

  auto next_element_loc = GetViewSize(current_record->_view_kind);

  // Found invalid record
  if (next_element_loc == SIZE_MAX) {
    return pti_result::PTI_ERROR_BAD_ARGUMENT;
  }

  auto* next_element_ptr = view_buffer.Peek(*record, next_element_loc);

  if (!next_element_ptr) {
    return pti_result::PTI_STATUS_END_OF_BUFFER;
  }

  *record = next_element_ptr;

  return pti_result::PTI_SUCCESS;
}

template <typename T>
inline void SetMemFillType(T& mem_record, const ZeKernelCommandExecutionRecord& rec) {
  SPDLOG_TRACE("In {}, memory route: {}", __FUNCTION__,
               rec.memory_route_.GetCompactStringForTypes());
  mem_record._mem_type = rec.memory_route_.dst_type;
}

template <typename T>
inline void SetMemCopyType(T& mem_record, const ZeKernelCommandExecutionRecord& rec) {
  mem_record._memcpy_type = rec.memory_route_.GetMemcpyType();
  mem_record._mem_src = rec.memory_route_.src_type;
  mem_record._mem_dst = rec.memory_route_.dst_type;
}

inline void GetDeviceId(char* buf, const ze_pci_ext_properties_t& pci_prop_) {
  // determined by pti_view_record_kernel _pci_address
  constexpr auto kMaxDeviceIdLength = PTI_MAX_PCI_ADDRESS_SIZE;
  std::snprintf(buf, kMaxDeviceIdLength, "%x:%x:%x.%x", pci_prop_.address.domain,
                pci_prop_.address.bus, pci_prop_.address.device, pci_prop_.address.function);
}

// The correlation IDs that got external correlation records last on this thread. The SYCL, UR and
// Level Zero records of 1 operation can share 1 ID (see unikernel.h), and each of them asks for the
// external correlation records of that ID: only the first one makes them. The records of 1
// operation come on the same thread within a short time, so a small ring is enough. A plain array:
// thread_local state that PTI callbacks write must have no destructor.
inline constexpr size_t kRecentExternalMappedIds = 16;
inline thread_local uint32_t recent_external_mapped_ids[kRecentExternalMappedIds] = {};
inline thread_local size_t recent_external_mapped_next = 0;

// True when the external correlation records of this ID were made already on this thread; else
// remembers the ID and returns false
inline bool ExternalCorrelationAlreadyMapped(uint32_t cid) {
  for (uint32_t id : recent_external_mapped_ids) {
    if (id == cid) {
      return true;
    }
  }
  recent_external_mapped_ids[recent_external_mapped_next] = cid;
  recent_external_mapped_next = (recent_external_mapped_next + 1) % kRecentExternalMappedIds;
  return false;
}

inline void GenerateExternalCorrelationRecords(const ZeKernelCommandExecutionRecord& rec) {
  if (rec.cid_ != 0 && ExternalCorrelationAlreadyMapped(rec.cid_)) {
    return;  // keep the deferred-erase stacks for the next operation
  }
  // Process active external correlation stacks
  for (const auto& kv : thread_local_map_ext_corrid_vectors) {
    const auto& stack = kv.second;
    auto ext_record = stack.top();  // copy for modification
    ext_record._correlation_id = rec.cid_;
    ext_record._view_kind._view_kind = pti_view_kind::PTI_VIEW_EXTERNAL_CORRELATION;
    Instance().InsertRecord(ext_record, rec.tid_);
  }

  // Process deferred-erase external correlation stacks
  for (const auto& kv : thread_local_map_ext_corrid_vectors_deferred_erase) {
    const auto& stack = kv.second;
    if (stack.empty()) {
      continue;
    }
    // PTI-457: a kind that has been given a live id again is already reported by
    // the loop above. Emitting the popped id as well labels one operation with
    // two conflicting external ids, and the consumer keeps an arbitrary one.
    if (thread_local_map_ext_corrid_vectors.count(kv.first) != 0) {
      continue;
    }
    auto ext_record = stack.top();  // copy for modification
    ext_record._correlation_id = rec.cid_;
    ext_record._view_kind._view_kind = pti_view_kind::PTI_VIEW_EXTERNAL_CORRELATION;
    SPDLOG_TRACE("In {}, processing deferred ext records pop - External Kind: {}, id: {}", __func__,
                 static_cast<uint32_t>(ext_record._external_kind), ext_record._external_id);
    Instance().InsertRecord(ext_record, rec.tid_);
  }
  thread_local_map_ext_corrid_vectors_deferred_erase.clear();
}

template <typename T>
inline void SetMemCpyIds(T& record, const ZeKernelCommandExecutionRecord& rec) {
  if (rec.device_ != nullptr) {
    GetDeviceId(record._pci_address, rec.pci_prop_);
    std::copy_n(rec.src_device_uuid, PTI_MAX_DEVICE_UUID_SIZE, record._device_uuid);
    SetMemCopyType<T>(record, rec);
    return;
  }

  if (rec.dst_device_ != nullptr) {
    GetDeviceId(record._pci_address, rec.dst_pci_prop_);
  } else {
    memset(record._pci_address, 0, PTI_MAX_PCI_ADDRESS_SIZE);
  }

  std::copy_n(rec.dst_device_uuid, PTI_MAX_DEVICE_UUID_SIZE, record._device_uuid);
  SetMemCopyType<T>(record, rec);
}

template <typename T>
inline void SetMemCpyIdsP2P(T& record, const ZeKernelCommandExecutionRecord& rec) {
  if (rec.device_ != nullptr)
    GetDeviceId(record._src_pci_address, rec.pci_prop_);
  else
    memset(record._src_pci_address, 0, PTI_MAX_PCI_ADDRESS_SIZE);
  if (rec.dst_device_ != nullptr)
    GetDeviceId(record._dst_pci_address, rec.dst_pci_prop_);
  else
    memset(record._dst_pci_address, 0, PTI_MAX_PCI_ADDRESS_SIZE);

  std::copy_n(rec.src_device_uuid, PTI_MAX_DEVICE_UUID_SIZE, record._src_uuid);
  std::copy_n(rec.dst_device_uuid, PTI_MAX_DEVICE_UUID_SIZE, record._dst_uuid);
  SetMemCopyType<T>(record, rec);
}

template <typename T>
inline void DoCommonMemCopy(T& record, const ZeKernelCommandExecutionRecord& rec) {
  utils::Zeroize(record);

  int64_t ts_shift = Instance().GetTimeShift();

  record._append_timestamp = ApplyTimeShift(rec.append_time_, ts_shift);
  record._start_timestamp = ApplyTimeShift(rec.start_time_, ts_shift);
  record._end_timestamp = ApplyTimeShift(rec.end_time_, ts_shift);
  record._submit_timestamp = ApplyTimeShift(rec.submit_time_, ts_shift);
  record._queue_handle = rec.queue_;
  record._sycl_queue_id = rec.sycl_queue_id_;
  record._context_handle = rec.context_;
  record._bytes = rec.bytes_xfered_;

  // We're storing it in a kernel map so this shouldn't go out of scope
  record._name = Instance().InsertKernel(rec.name_);
  record._thread_id = rec.tid_;
  record._mem_op_id = rec.kid_;
  record._correlation_id = rec.cid_;
  record._engine_ordinal = rec.engine_ordinal_;
  record._engine_index = rec.engine_index_;
}

inline void MemCopyP2PEvent(const ZeKernelCommandExecutionRecord& rec) {
  pti_view_record_memory_copy_p2p_v3 record{};
  DoCommonMemCopy(record, rec);
  SetMemCpyIdsP2P(record, rec);
  record._view_kind._view_kind = pti_view_kind::PTI_VIEW_DEVICE_GPU_MEM_COPY_P2P;
  record._src_device_handle = static_cast<pti_device_handle_t>(rec.device_);
  record._dst_device_handle = static_cast<pti_device_handle_t>(rec.dst_device_);
  record._device_handle = static_cast<pti_device_handle_t>(rec.exec_device_);
  std::copy_n(rec.exec_device_uuid, PTI_MAX_DEVICE_UUID_SIZE, record._device_uuid);
  Instance().InsertRecord(record, record._thread_id);
}

inline void MemCopyEvent(const ZeKernelCommandExecutionRecord& rec) {
  pti_view_record_memory_copy_v2 record;
  DoCommonMemCopy(record, rec);
  SetMemCpyIds(record, rec);
  record._view_kind._view_kind = pti_view_kind::PTI_VIEW_DEVICE_GPU_MEM_COPY;
  record._device_handle = static_cast<pti_device_handle_t>(rec.exec_device_);
  Instance().InsertRecord(record, record._thread_id);
}

inline void MemFillEvent(const ZeKernelCommandExecutionRecord& rec) {
  pti_view_record_memory_fill_v2 record;
  utils::Zeroize(record);

  int64_t ts_shift = Instance().GetTimeShift();

  record._append_timestamp = ApplyTimeShift(rec.append_time_, ts_shift);
  record._start_timestamp = ApplyTimeShift(rec.start_time_, ts_shift);
  record._end_timestamp = ApplyTimeShift(rec.end_time_, ts_shift);
  record._submit_timestamp = ApplyTimeShift(rec.submit_time_, ts_shift);
  record._queue_handle = rec.queue_;
  record._sycl_queue_id = rec.sycl_queue_id_;
  record._context_handle = rec.context_;
  record._bytes = rec.bytes_xfered_;
  record._value_for_set = rec.value_set_;

  // We're storing it in a kernel map so this shouldn't go out of scope
  record._name = Instance().InsertKernel(rec.name_);
  record._thread_id = rec.tid_;
  record._mem_op_id = rec.kid_;
  record._correlation_id = rec.cid_;

  record._view_kind._view_kind = pti_view_kind::PTI_VIEW_DEVICE_GPU_MEM_FILL;

  GetDeviceId(record._pci_address, rec.pci_prop_);
  SetMemFillType(record, rec);

  // for MemoryFill op the reported UUID is the destination device, where fill happens
  std::copy_n(rec.dst_device_uuid, PTI_MAX_DEVICE_UUID_SIZE, record._device_uuid);

  // the reported handle is the device that executed the fill
  record._device_handle = static_cast<pti_device_handle_t>(rec.exec_device_);
  record._engine_ordinal = rec.engine_ordinal_;
  record._engine_index = rec.engine_index_;
  Instance().InsertRecord(record, record._thread_id);
}

inline void OverheadCollectionEvent(void* data, const ZeKernelCommandExecutionRecord& /*rec*/) {
  int64_t ts_shift = Instance().GetTimeShift();
  auto* overhead_record = static_cast<pti_view_record_overhead*>(data);
  overhead_record->_overhead_start_timestamp_ns =
      ApplyTimeShift(overhead_record->_overhead_start_timestamp_ns, ts_shift);
  overhead_record->_overhead_end_timestamp_ns =
      ApplyTimeShift(overhead_record->_overhead_end_timestamp_ns, ts_shift);
  Instance().InsertRecord(*overhead_record, overhead_record->_overhead_thread_id);
}

inline void SyclRuntimeEvent(void* /*data*/, const ZeKernelCommandExecutionRecord& rec) {
  pti_view_record_api record{};
  record._view_kind._view_kind = pti_view_kind::PTI_VIEW_RUNTIME_API;
  record._api_group = pti_api_group_id::PTI_API_GROUP_SYCL;

  int64_t ts_shift = Instance().GetTimeShift();

  if (external_collection_enabled) {
    GenerateExternalCorrelationRecords(rec);
  }

  record._start_timestamp = ApplyTimeShift(rec.start_time_, ts_shift);
  record._end_timestamp = ApplyTimeShift(rec.end_time_, ts_shift);
  record._thread_id = rec.tid_;
  record._process_id = rec.pid_;
  record._correlation_id = rec.cid_;
  record._api_id = rec.callback_id_;
  record._return_code = rec.result_;
  // record._name = rec.sycl_func_name_;
  SPDLOG_TRACE("In {}, corr_id: {}", __FUNCTION__, record._correlation_id);
  Instance().InsertRecord(record, record._thread_id);
}

inline void SyclApiEvent(const ZeKernelCommandExecutionRecord& rec) {
  pti_view_record_api record{};
  record._view_kind._view_kind = pti_view_kind::PTI_VIEW_SYCL_API;
  record._api_group = pti_api_group_id::PTI_API_GROUP_SYCL;

  int64_t ts_shift = Instance().GetTimeShift();

  // Always: the UR record of the same operation can be filtered out, or have another ID. A second
  // request for the same ID makes no records (ExternalCorrelationAlreadyMapped).
  if (external_collection_enabled) {
    GenerateExternalCorrelationRecords(rec);
  }

  record._start_timestamp = ApplyTimeShift(rec.start_time_, ts_shift);
  record._end_timestamp = ApplyTimeShift(rec.end_time_, ts_shift);
  record._thread_id = rec.tid_;
  record._process_id = rec.pid_;
  record._correlation_id = rec.cid_;
  record._api_id = rec.callback_id_;
  record._return_code = 0;
  Instance().InsertRecord(record, record._thread_id);
}

inline void CommonSynchEvent(pti_view_record_synchronization& record,
                             const ZeKernelCommandExecutionRecord& rec) {
  int64_t ts_shift = Instance().GetTimeShift();

  record._api_group = pti_api_group_id::PTI_API_GROUP_LEVELZERO;
  record._start_timestamp = ApplyTimeShift(rec.start_time_, ts_shift);
  record._end_timestamp = ApplyTimeShift(rec.end_time_, ts_shift);
  record._thread_id = rec.tid_;
  record._correlation_id = rec.cid_;
  record._queue_handle = rec.queue_;
  record._context_handle = rec.context_;
  record._api_id = rec.callback_id_;
  record._event_handle = rec.event_;
  record._number_wait_events = rec.num_wait_events_;
  record._return_code = static_cast<uint32_t>(rec.result_);
  Instance().InsertRecord(record, record._thread_id);
}

inline void EventSynchEvent(void* /*data*/, const ZeKernelCommandExecutionRecord& rec) {
  SPDLOG_TRACE("In {}, corr_id: {}", __FUNCTION__, rec.cid_);
  pti_view_record_synchronization record;
  record._view_kind._view_kind = pti_view_kind::PTI_VIEW_DEVICE_SYNCHRONIZATION;
  record._synch_type = pti_view_synchronization_type::PTI_VIEW_SYNCHRONIZATION_TYPE_HOST_EVENT;
  CommonSynchEvent(record, rec);
}

inline void FenceSynchEvent(void* /*data*/, const ZeKernelCommandExecutionRecord& rec) {
  SPDLOG_TRACE("In {}, corr_id: {}", __FUNCTION__, rec.cid_);
  pti_view_record_synchronization record;
  record._view_kind._view_kind = pti_view_kind::PTI_VIEW_DEVICE_SYNCHRONIZATION;
  record._synch_type = pti_view_synchronization_type::PTI_VIEW_SYNCHRONIZATION_TYPE_HOST_FENCE;
  CommonSynchEvent(record, rec);
}

inline void CommandListSynchEvent(void* /*data*/, const ZeKernelCommandExecutionRecord& rec) {
  SPDLOG_TRACE("In {}, corr_id: {}", __FUNCTION__, rec.cid_);
  pti_view_record_synchronization record;
  record._view_kind._view_kind = pti_view_kind::PTI_VIEW_DEVICE_SYNCHRONIZATION;
  record._synch_type =
      pti_view_synchronization_type::PTI_VIEW_SYNCHRONIZATION_TYPE_HOST_COMMAND_LIST;
  CommonSynchEvent(record, rec);
}

inline void CommandQueueSynchEvent(void* /*data*/, const ZeKernelCommandExecutionRecord& rec) {
  SPDLOG_TRACE("In {}, corr_id: {}", __FUNCTION__, rec.cid_);
  pti_view_record_synchronization record;
  record._view_kind._view_kind = pti_view_kind::PTI_VIEW_DEVICE_SYNCHRONIZATION;
  record._synch_type =
      pti_view_synchronization_type::PTI_VIEW_SYNCHRONIZATION_TYPE_HOST_COMMAND_QUEUE;
  CommonSynchEvent(record, rec);
}

inline void DeviceSynchEvent(void* /*data*/, const ZeKernelCommandExecutionRecord& rec) {
  SPDLOG_TRACE("In {}, corr_id: {}", __FUNCTION__, rec.cid_);
  pti_view_record_synchronization record;
  record._view_kind._view_kind = pti_view_kind::PTI_VIEW_DEVICE_SYNCHRONIZATION;
  record._synch_type = pti_view_synchronization_type::PTI_VIEW_SYNCHRONIZATION_TYPE_HOST_DEVICE;
  CommonSynchEvent(record, rec);
}

inline void UnknownSynchEvent(void* /*data*/, const ZeKernelCommandExecutionRecord& rec) {
  SPDLOG_TRACE("In {}, corr_id: {}", __FUNCTION__, rec.cid_);
  pti_view_record_synchronization record;
  record._view_kind._view_kind = pti_view_kind::PTI_VIEW_DEVICE_SYNCHRONIZATION;
  record._synch_type = pti_view_synchronization_type::PTI_VIEW_SYNCHRONIZATION_TYPE_UNKNOWN;
  CommonSynchEvent(record, rec);
}

inline void BarrierExecEvent(void* /*data*/, const ZeKernelCommandExecutionRecord& rec) {
  SPDLOG_TRACE("In {}, corr_id: {}", __FUNCTION__, rec.cid_);
  pti_view_record_synchronization record;
  record._view_kind._view_kind = pti_view_kind::PTI_VIEW_DEVICE_SYNCHRONIZATION;
  record._synch_type =
      pti_view_synchronization_type::PTI_VIEW_SYNCHRONIZATION_TYPE_GPU_BARRIER_EXECUTION;
  CommonSynchEvent(record, rec);
}

inline void BarrierMemEvent(void* /*data*/, const ZeKernelCommandExecutionRecord& rec) {
  SPDLOG_TRACE("In {}, corr_id: {}", __FUNCTION__, rec.cid_);
  pti_view_record_synchronization record;
  record._view_kind._view_kind = pti_view_kind::PTI_VIEW_DEVICE_SYNCHRONIZATION;
  record._synch_type =
      pti_view_synchronization_type::PTI_VIEW_SYNCHRONIZATION_TYPE_GPU_BARRIER_MEMORY;
  CommonSynchEvent(record, rec);
}

inline void KernelEvent(const ZeKernelCommandExecutionRecord& rec) {
  pti_view_record_kernel_v3 record;
  // Note: no need to call  GenerateExternalCorrelationRecords(rec)
  // as there records go only with runtime API records and not with GPU kernels, memory ops..
  record._view_kind._view_kind = pti_view_kind::PTI_VIEW_DEVICE_GPU_KERNEL;

  int64_t ts_shift = Instance().GetTimeShift();
  record._append_timestamp = ApplyTimeShift(rec.append_time_, ts_shift);
  record._start_timestamp = ApplyTimeShift(rec.start_time_, ts_shift);
  record._end_timestamp = ApplyTimeShift(rec.end_time_, ts_shift);
  record._submit_timestamp = ApplyTimeShift(rec.submit_time_, ts_shift);
  record._queue_handle = rec.queue_;
  record._context_handle = rec.context_;

  // We're storing it in a kernel map so this shouldn't go out of scope
  record._name = Instance().InsertKernel(rec.name_);
  record._thread_id = rec.tid_;
  record._kernel_id = rec.kid_;
  record._correlation_id = rec.cid_;

  // source file name and line info is collected when SYCL tracing is enabled
  record._source_file_name = Instance().InsertKernel(rec.source_file_name_);
  record._source_line_number =
      rec.source_line_number_ != UINT32_MAX ? rec.source_line_number_ : 0ULL;

  record._sycl_node_id = rec.sycl_node_id_;
  record._sycl_queue_id = rec.sycl_queue_id_;
  record._sycl_invocation_id = rec.sycl_invocation_id_;
  record._sycl_enqk_begin_timestamp = ApplyTimeShift(rec.sycl_enqk_begin_time_, ts_shift);
  record._sycl_task_begin_timestamp = ApplyTimeShift(rec.sycl_task_begin_time_, ts_shift);

  // Update PCI and UUID info here
  GetDeviceId(record._pci_address, rec.pci_prop_);
  std::copy_n(rec.src_device_uuid, PTI_MAX_DEVICE_UUID_SIZE, record._device_uuid);

  record._device_handle = static_cast<pti_device_handle_t>(rec.device_);
  record._engine_ordinal = rec.engine_ordinal_;
  record._engine_index = rec.engine_index_;

  std::copy(rec.group_count_.begin(), rec.group_count_.end(), std::begin(record._group_count));
  std::copy(rec.group_size_.begin(), rec.group_size_.end(), std::begin(record._group_size));
  record._max_subgroup_size = rec.max_subgroup_size_;
  // The driver reports only the total of static and dynamic local memory.
  record._static_local_mem_size = rec.local_mem_size_;
  record._dynamic_local_mem_size = 0;
  record._private_mem_size = rec.private_mem_size_;
  record._spill_mem_size = rec.spill_mem_size_;
  record._registers_per_hw_thread = rec.registers_per_hw_thread_;
  Instance().InsertRecord(record, record._thread_id);
}

inline void ZeDriverEvent(void* /*data*/, const ZeKernelCommandExecutionRecord& rec) {
  SPDLOG_TRACE("In {}, external_corr_enabled: {}, api_id: {}", __func__,
               external_collection_enabled.load(), rec.callback_id_);
  if (external_collection_enabled) {
    GenerateExternalCorrelationRecords(rec);
  }
  pti_view_record_api record;
  record._view_kind._view_kind = pti_view_kind::PTI_VIEW_DRIVER_API;

  int64_t ts_shift = Instance().GetTimeShift();

  record._api_group = pti_api_group_id::PTI_API_GROUP_LEVELZERO;
  record._start_timestamp = ApplyTimeShift(rec.start_time_, ts_shift);
  record._end_timestamp = ApplyTimeShift(rec.end_time_, ts_shift);
  record._thread_id = rec.tid_;
  record._process_id = rec.pid_;
  record._api_id = rec.callback_id_;
  record._return_code = static_cast<uint32_t>(rec.result_);
  record._correlation_id = rec.cid_;
  Instance().InsertRecord(record, record._thread_id);
}

inline void SyclRuntimeViewCallback(void* data, ZeKernelCommandExecutionRecord& rec) {
  if (GetApiViewState(pti_view_kind::PTI_VIEW_RUNTIME_API)) {
    SyclRuntimeEvent(data, rec);
  }
}

inline void SyclApiViewCallback(void* /*data*/, ZeKernelCommandExecutionRecord& rec) {
  if (GetApiViewState(pti_view_kind::PTI_VIEW_SYCL_API)) {
    SyclApiEvent(rec);
  }
}

inline void OverheadCollectionCallback(void* data, ZeKernelCommandExecutionRecord& rec) {
  if (GetApiViewState(pti_view_kind::PTI_VIEW_COLLECTION_OVERHEAD)) {
    OverheadCollectionEvent(data, rec);
  }
}

inline void ZeKernelRecordHandler(void* /*data*/, const ZeKernelCommandExecutionRecord& rec) {
  SPDLOG_TRACE("In {}, callback_id: {}, name: {}", __func__, rec.callback_id_, rec.name_);
  if (GetApiViewState(pti_view_kind::PTI_VIEW_DEVICE_GPU_KERNEL)) {
    KernelEvent(rec);
  }
}

inline void ZeMemRecordHandler(void* /*data*/, const ZeKernelCommandExecutionRecord& rec) {
  SPDLOG_TRACE("In {}, callback_id: {}, name: {}", __func__, rec.callback_id_, rec.name_);
  if (rec.callback_id_ == pti_api_id_driver_levelzero::zeCommandListAppendMemoryFill_id ||
      rec.callback_id_ ==
          pti_api_id_driver_levelzero::zeCommandListAppendMemoryFillWithParameters_id) {
    if (GetApiViewState(pti_view_kind::PTI_VIEW_DEVICE_GPU_MEM_FILL)) {
      MemFillEvent(rec);
    }
  } else {
    if (rec.name_.find("P2P)") != std::string::npos) {
      if (GetApiViewState(pti_view_kind::PTI_VIEW_DEVICE_GPU_MEM_COPY_P2P)) {
        MemCopyP2PEvent(rec);
      }
    } else {
      if (GetApiViewState(pti_view_kind::PTI_VIEW_DEVICE_GPU_MEM_COPY)) {
        MemCopyEvent(rec);
      }
    }
  }
}

inline void ZeCommandRecordHandler(void* data, const ZeKernelCommandExecutionRecord& rec) {
  if (!GetApiViewState(pti_view_kind::PTI_VIEW_DEVICE_SYNCHRONIZATION)) {
    // view is not enabled hence no processing is required.
    return;
  }
  switch (rec.callback_id_) {
    case pti_api_id_driver_levelzero::zeCommandListAppendBarrier_id:
      BarrierExecEvent(data, rec);
      break;
    case pti_api_id_driver_levelzero::zeCommandListAppendMemoryRangesBarrier_id:
      BarrierMemEvent(data, rec);
      break;
    case pti_api_id_driver_levelzero::zeFenceHostSynchronize_id:
      FenceSynchEvent(data, rec);
      break;
    case pti_api_id_driver_levelzero::zeEventHostSynchronize_id:
      EventSynchEvent(data, rec);
      break;
    case pti_api_id_driver_levelzero::zeCommandListHostSynchronize_id:
      CommandListSynchEvent(data, rec);
      break;
    case pti_api_id_driver_levelzero::zeCommandQueueSynchronize_id:
      CommandQueueSynchEvent(data, rec);
      break;
    case pti_api_id_driver_levelzero::zeDeviceSynchronize_id:
      DeviceSynchEvent(data, rec);
      break;
    default:
      UnknownSynchEvent(data, rec);
      break;
  }
}

inline void ZeKernelStagesCallback(void* data,
                                   std::vector<ZeKernelCommandExecutionRecord>& kcexecrec) {
  for (const auto& rec : kcexecrec) {
    switch (rec.command_type_) {
      case KernelCommandType::kMemory:
        ZeMemRecordHandler(data, rec);
        break;
      case KernelCommandType::kKernel:
        ZeKernelRecordHandler(data, rec);
        break;
      case KernelCommandType::kCommand:
        ZeCommandRecordHandler(data, rec);
        break;
      default:
        ZeKernelRecordHandler(data, rec);
        break;
    }
  }
}

inline void ZeApiCallsCallback([[maybe_unused]] void* data,
                               [[maybe_unused]] ZeKernelCommandExecutionRecord& rec) {
  if (GetApiViewState(pti_view_kind::PTI_VIEW_DRIVER_API)) {
    ZeDriverEvent(data, rec);
  }
}

#if defined(PTI_CCL_ITT_COMPILE)
inline void CommunicationEvent([[maybe_unused]] void* data, CommunicationRecord& rec) {
  pti_view_record_comms_v2 record_comms = {};
  record_comms._view_kind._view_kind = pti_view_kind::PTI_VIEW_COMMUNICATION;

  record_comms._process_id = rec.pid_;
  record_comms._thread_id = rec.tid_;

  int64_t ts_shift = Instance().GetTimeShift();
  record_comms._start_timestamp = ApplyTimeShift(rec.start_time_, ts_shift);
  record_comms._end_timestamp = ApplyTimeShift(rec.end_time_, ts_shift);

  record_comms._send_size = rec.send_size_;
  record_comms._recv_size = rec.recv_size_;
  record_comms._communicator_id = rec.communicator_id_;
  record_comms._parent_communicator_id = rec.parent_communicator_id_;
  record_comms._rank = rec.rank_;
  record_comms._sequence_number = rec.sequence_number_;

  record_comms._name = rec.name_;

  Instance().InsertRecord(record_comms, rec.tid_);
}
#endif  // PTI_CCL_ITT_COMPILE
#endif  // SRC_API_VIEW_HANDLER_H_
