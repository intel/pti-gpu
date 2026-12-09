//
// TODO(juf): need to put our own license here
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//
#ifndef PTI_TOOLS_SYCL_COLLECTOR_H_
#define PTI_TOOLS_SYCL_COLLECTOR_H_
#include <spdlog/spdlog.h>

#include <array>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <map>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>
#include <xpti/xpti_trace_framework.hpp>

#include "library_loader.h"
#include "platform_strings.h"
#include "pti/pti_runtime_sycl_api_ids.h"
#include "pti/pti_sycl_api_ids.h"
#include "pti_api_ids_state_maps.h"
#include "sycl_core_apis.h"
#include "unikernel.h"
#include "utils.h"

inline static constexpr std::string_view kStashedSymbolName = "xptiGetStashedTuple";
inline static constexpr std::string_view kUnknownFunctionName = "<unknown>";

using StashedFuncPtr = decltype(&xptiGetStashedTuple);

inline constexpr auto kMaxFuncNameLen = static_cast<std::size_t>(2048);
static_assert(
    kUnknownFunctionName.size() < kMaxFuncNameLen,
    "Placeholder function name size must be less than the size of the max function name length");
inline constexpr uint64_t kDefaultQueueId = PTI_INVALID_QUEUE_ID;

using OnSyclRuntimeViewCallback = void (*)(void* data, ZeKernelCommandExecutionRecord& kcexec);

enum class SyclImpl { kPi, kUr };

inline thread_local std::map<uint64_t, uint64_t> node_q_map = {};
struct SyclUrFuncT {
  std::array<char, kMaxFuncNameLen> func_name;
  uint32_t func_pid;
  uint32_t func_tid;
};

inline thread_local bool framework_finalized = false;

// An open SYCL host operation of PTI_VIEW_SYCL_API on this thread: from its XPTI begin point to its
// end point. The spans make a stack, because they can nest (a wait inside a host task...).
struct SyclSpan {
  const void* key = nullptr;  // XPTI event of the span; the end point must have the same one
  uint64_t start_time = 0;    // host time, ns
  uint32_t api_id = 0;        // pti_api_id_sycl
  bool memory_op_by_ur_call = false;  // a memcpy, memset or fill: the UR call inside tells which
};

// A FixedStack (unikernel.h), not a std::vector: it must stay usable after the thread_local
// destructors ran (at process exit)
inline constexpr size_t kMaxSpanNestingLevel = 8;
inline thread_local FixedStack<SyclSpan, kMaxSpanNestingLevel> sycl_spans;

// Naming: the older Sycl* names of this collector (SyclCollector, sycl_data_kview...) are for the
// Unified Runtime level. SyclSpan, sycl_spans and sycl_api_* are for the SYCL level
// (PTI_VIEW_SYCL_API).

inline constexpr static std::array<const char* const, 13> kSTraceType = {
    "TaskBegin",           "TaskEnd",     "Signal",    "NodeCreate", "FunctionWithArgsBegin",
    "FunctionWithArgsEnd", "Metadata",    "WaitBegin", "WaitEnd",    "FunctionBegin",
    "FunctionEnd",         "QueueCreate", "Other"};

inline const char* GetTracePointTypeString(xpti::trace_point_type_t trace_type) {
  switch (trace_type) {
    case xpti::trace_point_type_t::task_begin:
      return kSTraceType[0];
    case xpti::trace_point_type_t::task_end:
      return kSTraceType[1];
    case xpti::trace_point_type_t::signal:
      return kSTraceType[2];
    case xpti::trace_point_type_t::node_create:
      return kSTraceType[3];
    case xpti::trace_point_type_t::function_with_args_begin:
      return kSTraceType[4];
    case xpti::trace_point_type_t::function_with_args_end:
      return kSTraceType[5];
    case xpti::trace_point_type_t::metadata:
      return kSTraceType[6];
    case xpti::trace_point_type_t::wait_begin:
      return kSTraceType[7];
    case xpti::trace_point_type_t::wait_end:
      return kSTraceType[8];
    case xpti::trace_point_type_t::function_begin:
      return kSTraceType[9];
    case xpti::trace_point_type_t::function_end:
      return kSTraceType[10];
    case xpti::trace_point_type_t::queue_create:
      return kSTraceType[11];
    default:
      return kSTraceType[12];
  }
}

inline std::string Truncate(const std::string& name) {
  size_t pos = name.find_last_of(":");
  if (pos != std::string::npos) {
    return name.substr(pos + 1);
  }
  return name;
}

// Metadata key classification enum and cache
enum class MetadataKeyType : uint8_t { kUnknown = 0, kKernel = 1, kMemory = 2 };
inline thread_local std::unordered_map<xpti::string_id_t, MetadataKeyType> metadata_key_type_cache;

inline MetadataKeyType ClassifyMetadataKey(xpti::string_id_t xpti_metadata_key) {
  auto it = metadata_key_type_cache.find(xpti_metadata_key);
  if (it != metadata_key_type_cache.end()) {
    return it->second;
  }

  const auto* const xpti_metadata_name = xptiLookupString(xpti_metadata_key);
  MetadataKeyType type = MetadataKeyType::kUnknown;

  if (std::strcmp(xpti_metadata_name, "kernel_name") == 0) {
    type = MetadataKeyType::kKernel;
  } else if (std::strstr(xpti_metadata_name, "memory") != nullptr) {
    type = MetadataKeyType::kMemory;
  }

  metadata_key_type_cache[xpti_metadata_key] = type;
  return type;
}

inline bool IsMemoryOperation(xpti::string_id_t xpti_metadata_key) {
  return ClassifyMetadataKey(xpti_metadata_key) == MetadataKeyType::kMemory;
}

inline bool IsKernelOperation(xpti::string_id_t xpti_metadata_key) {
  return ClassifyMetadataKey(xpti_metadata_key) == MetadataKeyType::kKernel;
}

class SyclCollector {
 public:
  // Variables to indicate the presence of a foreign subscriber to XPTI.
  // To be set via call to ptiSetXPTIEnvironmentDetails before SyclCollector created
  static inline bool foreign_subscriber_ = false;
  static inline bool likely_unitrace_subscriber_ = false;

  static auto& Instance() {
    static SyclCollector sycl_collector{nullptr};
    return sycl_collector;
  }

  void EnableTracing() {
    // Do not change the behaviour here depending on foreign_subscriber_!
    // The current behavior ensures that in the absence of XPTI subscription (and Sycl records)
    // PTI generates to-called Special Records
    // About Special Records: see comments in unitrace.h
    enabled_ = true;
    xptiForceSetTraceEnabled(enabled_);
  }

  void DisableTracing() {
    enabled_ = false;
    if (streams_found_) {
      // Don't allow the collector to be disabled unless all the xpti streams we require are found.
      xptiForceSetTraceEnabled(enabled_);
    }
  }

  bool Enabled() const { return enabled_; }

  void StreamsInitialized() { streams_found_ = true; }

  //  For compiler versions < 2024.1.1. Manually load xptiGetStashedTuple.
  inline static StashedFuncPtr GetStashedFuncPtrFromSharedObject() {
    StashedFuncPtr xptiGetStashedTuple = nullptr;  // NOLINT
    try {
      auto xpti_lib = LibraryLoader{pti::strings::kXptiLibName};
      xptiGetStashedTuple = xpti_lib.GetSymbol<StashedFuncPtr>(kStashedSymbolName.data());
    } catch ([[maybe_unused]] const std::runtime_error& e) {
      xptiGetStashedTuple = nullptr;
      SPDLOG_ERROR("exception caught while trying to get {}: {}", kStashedSymbolName, e.what());
    } catch (...) {
      xptiGetStashedTuple = nullptr;
      SPDLOG_ERROR("unknown exception caught while trying to get {}", kStashedSymbolName);
    }
    return xptiGetStashedTuple;
  }

  void SetCallback(const OnSyclRuntimeViewCallback callback) { acallback_ = callback; }

  // The callback that receives the records of PTI_VIEW_SYCL_API
  void SetSyclApiCallback(const OnSyclRuntimeViewCallback callback) {
    sycl_api_callback_ = callback;
  }

  // The collector makes the SYCL operation spans (and their correlation IDs) only when
  // PTI_VIEW_SYCL_API is on
  void SetSyclApiEnabled(bool enabled) { sycl_api_enabled_ = enabled; }

  // The collector gives a UR wait call and its Level Zero calls one correlation ID only when
  // PTI_VIEW_RUNTIME_API or PTI_VIEW_SYCL_API is on
  void SetRuntimeApiEnabled(bool enabled) { runtime_api_enabled_ = enabled; }

  static XPTI_CALLBACK_API void TpCallback(uint16_t TraceType, xpti::trace_event_data_t* /*Parent*/,
                                           xpti::trace_event_data_t* Event, uint64_t /*instance*/,
                                           const void* user_data) {
    const auto trace_type = static_cast<xpti::trace_point_type_t>(TraceType);

    switch (trace_type) {
      case xpti::trace_point_type_t::function_with_args_begin:
        HandleFunctionWithArgsBegin(user_data);
        break;
      case xpti::trace_point_type_t::function_with_args_end:
        HandleFunctionWithArgsEnd(user_data);
        break;
      case xpti::trace_point_type_t::task_begin:
        HandleTaskBegin(Event);
        break;
      case xpti::trace_point_type_t::node_create:
        HandleNodeCreate(Event);
        break;
      case xpti::trace_point_type_t::task_end:
        HandleSpanEnd(Event, utils::GetTime());
        break;
      case xpti::trace_point_type_t::wait_begin:
        HandleWaitBegin(Event, user_data);
        break;
      case xpti::trace_point_type_t::barrier_begin:
        HandleSpanBegin(Event, utils::GetTime(), pti_api_id_sycl::sycl_barrier_id);
        break;
      case xpti::trace_point_type_t::wait_end:
      case xpti::trace_point_type_t::barrier_end:
        HandleSpanEnd(Event, utils::GetTime());
        break;
      case xpti::trace_point_type_t::queue_create:
      default:
        break;
    }
  }

 private:
  // True when no API class filter removes this UR call (PTI_VIEW_RUNTIME_API records)
  static bool UrCallPassesClassFilter(uint32_t function_id) {
    const std::lock_guard<std::mutex> lock(sycl_set_granularity_map_mtx);
    const int32_t trace_all = SyclCollector::Instance().trace_all_env_value_;
    return (trace_all > 0) || ((trace_all < 0) && pti_api_id_runtime_sycl_state[function_id] != 0);
  }

  static void HandleFunctionWithArgsBegin(const void* user_data) {
    const auto* args = static_cast<const xpti::function_with_args_t*>(user_data);
    const auto api_id =
        args ? static_cast<pti_api_id_runtime_sycl>(args->function_id) : pti_api_id_runtime_sycl{};

    // The UR call takes the ID of the first Level Zero operation inside it (see unikernel.h). XPTI
    // gives the args for this event; the nullptr checks are defensive. The frame is pushed (and
    // popped in HandleFunctionWithArgsEnd) before these checks, so that begin and end stay
    // balanced in every case.
    // With a depth set, a UR call counts as an API level only when its record is reported
    // (PTI_VIEW_RUNTIME_API on, and no class filter removes it). The frame is pushed first, so
    // that the flags come from the settings of this call stack (captured at its outermost call).
    // The filter is read once here and kept in the frame for HandleFunctionWithArgsEnd.
    PushApiFrame(false);
    if (ApiFrame* frame = InnermostApiFrame(); frame != nullptr && CurrentApiReportDepth() != 0) {
      const bool keeps = args && UrCallPassesClassFilter(args->function_id);
      frame->filter = keeps ? ApiFilterState::kKeeps : ApiFilterState::kRemoves;
      frame->counts_for_level = keeps && (CurrentApiViews() & kApiViewRuntimeBit) != 0;
    }
    if (args && sycl_spans.Stored() && sycl_spans.Back().memory_op_by_ur_call) {
      if (api_id == pti_api_id_runtime_sycl::urEnqueueUSMFill_id) {
        // A 1-byte pattern is a memset, a longer one is a fill
        sycl_spans.Back().api_id = (UsmFillPatternSize(args) > 1) ? pti_api_id_sycl::sycl_fill_id
                                                                  : pti_api_id_sycl::sycl_memset_id;
        sycl_spans.Back().memory_op_by_ur_call = false;
      } else if (api_id == pti_api_id_runtime_sycl::urEnqueueUSMFill2D_id) {
        sycl_spans.Back().api_id = pti_api_id_sycl::sycl_fill_id;
        sycl_spans.Back().memory_op_by_ur_call = false;
      } else if (api_id == pti_api_id_runtime_sycl::urEnqueueUSMMemcpy_id ||
                 api_id == pti_api_id_runtime_sycl::urEnqueueUSMMemcpy2D_id) {
        sycl_spans.Back().memory_op_by_ur_call = false;
      }
    }

    if (!user_data) {
      return;
    }

    auto& runtime_rec = SyclCollector::Instance().sycl_runtime_rec_;
    runtime_rec.pid_ = PidTidInfo::Get().pid;
    runtime_rec.tid_ = PidTidInfo::Get().tid;
    runtime_rec.callback_id_ = args->function_id;

    const ApiType api_type = GetApiType(api_id);

    runtime_rec.start_time_ = utils::GetTime();
    if (api_type == ApiType::kKernel) {
      sycl_data_kview.sycl_enqk_begin_time_ = runtime_rec.start_time_;
    } else if (api_type == ApiType::kMemory) {
      sycl_data_mview.sycl_task_begin_time_ = runtime_rec.start_time_;
    } else if (api_type == ApiType::kGraph) {
      sycl_data_kview.sycl_task_begin_time_ = runtime_rec.start_time_;
      sycl_data_mview.sycl_task_begin_time_ = runtime_rec.start_time_;
      sycl_data_kview.sycl_enqk_begin_time_ = runtime_rec.start_time_;
      sycl_data_mview.sycl_enqk_begin_time_ = runtime_rec.start_time_;
    }
  }

  static void HandleFunctionWithArgsEnd(const void* user_data) {
    // TODO(PTI): we may want to split this into a separate callback for
    // function start/end to avoid measuring callback overhead.
    const auto time = utils::GetTime();

    const ClosedApiFrame closed = PopApiFrame();
    SyclCollector::Instance().sycl_runtime_rec_.cid_ = closed.cid;
    SyclCollector::Instance().sycl_runtime_rec_.frame_external_mapped_ = closed.external_mapped;

    if (!user_data) {
      return;
    }

    const auto* args = static_cast<const xpti::function_with_args_t*>(user_data);
    const auto api_id = static_cast<pti_api_id_runtime_sycl>(args->function_id);

    const ApiType api_type = GetApiType(api_id);
    auto& runtime_rec = SyclCollector::Instance().sycl_runtime_rec_;

    if (api_type == ApiType::kKernel) {
      runtime_rec.kid_ = sycl_data_kview.kid_;
    } else if (api_type == ApiType::kMemory) {
      runtime_rec.kid_ = sycl_data_mview.kid_;
      runtime_rec.tid_ = sycl_data_mview.tid_;
    }
    if (args->ret_data) {
      runtime_rec.result_ = *static_cast<uint32_t*>(args->ret_data);
    }
    runtime_rec.end_time_ = time;

    // Check callback and invoke if needed
    auto& instance = SyclCollector::Instance();
    if (instance.acallback_ != nullptr) {
      const bool passes_filter = (closed.filter != ApiFilterState::kNotRead)
                                     ? (closed.filter == ApiFilterState::kKeeps)
                                     : UrCallPassesClassFilter(args->function_id);
      if (passes_filter) {
        if (instance.enabled_ && !framework_finalized) {
          (instance.acallback_.load())(nullptr, runtime_rec);
        }
      }

      // Reset state
      runtime_rec.kid_ = 0;
      sycl_data_kview.kid_ = 0;
      sycl_data_kview.tid_ = 0;
      sycl_data_mview.kid_ = 0;
      sycl_data_mview.tid_ = 0;
    }
  }

  static void HandleTaskBegin(xpti::trace_event_data_t* Event) {
    if (!Event) {
      return;
    }

    const uint64_t ID = Event->unique_id;
    const uint64_t Instance_ID = Event->instance_id;
    const auto* metadata = xptiQueryMetadata(Event);
    auto time = utils::GetTime();

    if (SyclCollector::Instance().sycl_api_enabled_.load(std::memory_order_relaxed)) {
      const uint32_t api_id = ClassifyTask(Event, metadata);
      if (api_id == kMemoryOpByUrCall || api_id == kFillUsmByUrCall) {
        // The UR call inside the span refines the type (see HandleFunctionWithArgsBegin)
        HandleSpanBegin(Event, time,
                        (api_id == kFillUsmByUrCall) ? pti_api_id_sycl::sycl_memset_id
                                                     : pti_api_id_sycl::sycl_memcpy_id);
        if (sycl_spans.Stored() && sycl_spans.Back().key == Event) {
          sycl_spans.Back().memory_op_by_ur_call = true;
        }
      } else if (api_id != 0) {
        HandleSpanBegin(Event, time, api_id);
      }
    }

    for (const auto& item : *metadata) {
      if (IsKernelOperation(item.first)) {
        const auto* payload = xptiQueryPayload(Event);
        if (payload) {
          if (payload->source_file) {
            sycl_data_kview.source_file_name_ = std::string{payload->source_file};
          }
          sycl_data_kview.source_line_number_ = payload->line_no;
        }

        sycl_data_kview.sycl_node_id_ = ID;
        const auto queue_id_loc = node_q_map.find(ID);
        sycl_data_kview.sycl_queue_id_ =
            (queue_id_loc != std::end(node_q_map)) ? queue_id_loc->second : kDefaultQueueId;
        sycl_data_kview.sycl_invocation_id_ = static_cast<uint32_t>(Instance_ID);
        sycl_data_kview.sycl_task_begin_time_ = time;
        return;
      }

      if (IsMemoryOperation(item.first)) {
        const auto queue_id_loc = node_q_map.find(ID);
        sycl_data_mview.sycl_queue_id_ =
            (queue_id_loc != std::end(node_q_map)) ? queue_id_loc->second : kDefaultQueueId;
        sycl_data_mview.sycl_task_begin_time_ = time;
        return;
      }
    }
  }

  // The SYCL operation of a task (pti_api_id_sycl), or 0 for a task that PTI does not report.
  // The rules follow the XPTI events of the SYCL runtime (oneAPI 2026.2):
  // - the runtime tasks of buffers (allocation, transfer, deallocation, host accessor): 0;
  // - payload name "host task": host task;
  // - kernel_name "copy usm", "copy acc to ...", "copy ptr to acc": memcpy; "fill usm": memset or
  //   fill, by the pattern size of the UR call inside;
  //   "prefetch usm": prefetch; "barrier": barrier; a handler::fill kernel: fill;
  //   any other kernel_name (a kernel, a Graph execution): submit;
  // - no kernel_name: value_set means memset, src_memory_ptr means memcpy. PTI asks for the BASIC
  //   detail level of the sycl stream, which gives only memory_size: then the UR call inside the
  //   span tells memcpy from memset (see HandleFunctionWithArgsBegin).
  static uint32_t ClassifyTask(xpti::trace_event_data_t* Event, const xpti::metadata_t* metadata) {
    const auto* payload = xptiQueryPayload(Event);
    if (payload && payload->name) {
      if (IsSyclRuntimeTask(payload->name)) {
        return 0;
      }
      if (std::strcmp(payload->name, "host task") == 0) {
        return pti_api_id_sycl::sycl_host_task_id;
      }
    }
    if (!metadata) {
      return 0;
    }
    uint32_t api_id = 0;
    for (const auto& item : *metadata) {
      const char* key = xptiLookupString(item.first);
      if (!key) {
        continue;
      }
      if (std::strcmp(key, "kernel_name") == 0) {
        return ClassifyKernelName(MetadataString(item.second));
      }
      if (std::strcmp(key, "value_set") == 0) {
        api_id = pti_api_id_sycl::sycl_memset_id;
      } else if (std::strcmp(key, "src_memory_ptr") == 0 && api_id == 0) {
        api_id = pti_api_id_sycl::sycl_memcpy_id;
      } else if (std::strcmp(key, "memory_size") == 0 && api_id == 0) {
        api_id = kMemoryOpByUrCall;
      }
    }
    return api_id;
  }

  // A memcpy or a memset task with only memory_size: the UR call inside the span tells which
  static constexpr uint32_t kMemoryOpByUrCall = 1;
  // A "fill usm" task: a memset or (on some runtimes) a queue.fill; the UR call tells which
  static constexpr uint32_t kFillUsmByUrCall = 2;

  // patternSize of a urEnqueueUSMFill call, or 0 when unknown. The layout of the first fields
  // follows ur_enqueue_usm_fill_params_t of ur_api.h (phQueue, ppMem, ppatternSize).
  static size_t UsmFillPatternSize(const xpti::function_with_args_t* args) {
    struct UsmFillParamsHead {
      void* ph_queue;
      void* pp_mem;
      const size_t* pp_pattern_size;
    };
    const auto* params = static_cast<const UsmFillParamsHead*>(args->args_data);
    return (params && params->pp_pattern_size) ? *params->pp_pattern_size : 0;
  }

  static std::string_view MetadataString(xpti::object_id_t value_id) {
    const xpti::object_data_t data = xptiLookupObject(value_id);
    if (data.data == nullptr) {
      return {};
    }
    return std::string_view(data.data, data.size);
  }

  static uint32_t ClassifyKernelName(std::string_view kernel_name) {
    if (kernel_name == "copy usm" || StartsWith(kernel_name, "copy acc to ") ||
        StartsWith(kernel_name, "copy ptr to acc")) {
      return pti_api_id_sycl::sycl_memcpy_id;
    }
    if (kernel_name == "fill usm") {
      return kFillUsmByUrCall;
    }
    if (kernel_name == "prefetch usm") {
      return pti_api_id_sycl::sycl_prefetch_id;
    }
    if (kernel_name == "barrier") {
      return pti_api_id_sycl::sycl_barrier_id;
    }
    if (kernel_name == "host task") {
      return pti_api_id_sycl::sycl_host_task_id;
    }
    // The fill kernel has the name of its lambda in handler::fill: demangled on Linux,
    // Itanium-mangled ("...7handler4fill...") on Windows
    if (kernel_name.find("handler::fill") != std::string_view::npos ||
        kernel_name.find("7handler4fill") != std::string_view::npos) {
      return pti_api_id_sycl::sycl_fill_id;
    }
    return pti_api_id_sycl::sycl_submit_id;
  }

  static bool StartsWith(std::string_view text, std::string_view prefix) {
    return text.substr(0, prefix.size()) == prefix;
  }

  // A task that the SYCL runtime makes for a buffer, not a call of the application. Its payload
  // name is the task kind and an address: "Memory Transfer (Copy)[...]".
  static bool IsSyclRuntimeTask(std::string_view name) {
    return StartsWith(name, "Memory Allocation") || StartsWith(name, "Memory Transfer") ||
           StartsWith(name, "Memory Deallocation") || StartsWith(name, "Host Accessor");
  }

  // Opens a span of a SYCL operation. At its end, the record takes the ID of the first Level Zero
  // operation inside it, or a new ID (see unikernel.h). A SYCL operation inside another one (a wait
  // inside a host task) has its own ID.
  static void HandleSpanBegin(const void* key, uint64_t start_time, uint32_t api_id) {
    if (!SyclCollector::Instance().sycl_api_enabled_.load(std::memory_order_relaxed)) {
      return;
    }
    if (sycl_spans.size == kMaxSpanNestingLevel) {
      return;  // too deep: no record for this span (not seen in practice); its end point finds no
               // matching span and does nothing
    }
    sycl_spans.PushBack({key, start_time, api_id, false});
    PushApiFrame(true);
  }

  // A wait: the name that the SYCL runtime sends as user data tells event.wait from queue.wait.
  static void HandleWaitBegin(xpti::trace_event_data_t* Event, const void* user_data) {
    if (!Event || !user_data ||
        !SyclCollector::Instance().sycl_api_enabled_.load(std::memory_order_relaxed)) {
      return;
    }
    const auto start_time = utils::GetTime();
    const char* name = static_cast<const char*>(user_data);
    if (std::strncmp(name, "queue.wait", 10) == 0) {
      HandleSpanBegin(Event, start_time, pti_api_id_sycl::sycl_queue_wait_id);
    } else if (std::strncmp(name, "event.wait", 10) == 0) {
      // The event of the wait gives the payload: a wait on a buffer task (write-back, host
      // accessor) is a wait of the SYCL runtime itself
      const auto* payload = xptiQueryPayload(Event);
      const bool internal = payload && payload->name && IsSyclRuntimeTask(payload->name);
      HandleSpanBegin(
          Event, start_time,
          internal ? pti_api_id_sycl::sycl_internal_wait_id : pti_api_id_sycl::sycl_event_wait_id);
    }
  }

  // Closes the innermost span, when it belongs to this event, and makes its record
  static void HandleSpanEnd(const void* key, uint64_t end_time) {
    if (!sycl_spans.Stored() || sycl_spans.Back().key != key) {
      return;  // PTI_VIEW_SYCL_API was off at the begin point, or PTI does not report this span
    }
    SyclSpan span;
    sycl_spans.PopBack(&span);
    const ClosedApiFrame closed = PopApiFrame();

    auto& instance = SyclCollector::Instance();
    if (!instance.sycl_api_enabled_.load(std::memory_order_relaxed) ||
        instance.sycl_api_callback_ == nullptr || !instance.enabled_ || framework_finalized) {
      return;
    }
    auto& rec = sycl_api_rec_;
    rec.callback_id_ = span.api_id;
    rec.start_time_ = span.start_time;
    rec.end_time_ = end_time;
    rec.pid_ = PidTidInfo::Get().pid;
    rec.tid_ = PidTidInfo::Get().tid;
    rec.cid_ = closed.cid;
    rec.frame_external_mapped_ = closed.external_mapped;
    rec.result_ = 0;
    (instance.sycl_api_callback_.load())(nullptr, rec);
  }

  static void HandleNodeCreate(xpti::trace_event_data_t* Event) {
    if (!Event) {
      return;
    }

    const uint64_t ID = Event->unique_id;
    char* stashed_key = nullptr;
    uint64_t stashed_value = 0;

    auto& instance = SyclCollector::Instance();
    if (instance.xptiGetStashedKV_ && (instance.xptiGetStashedKV_(&stashed_key, stashed_value) ==
                                       xpti::result_t::XPTI_RESULT_SUCCESS)) {
      if (std::strcmp(stashed_key, "queue_id") == 0) {
        node_q_map[ID] = stashed_value;
      }
    } else {
      node_q_map[ID] = kDefaultQueueId;
    }

    const uint64_t queue_id = node_q_map[ID];
    const auto* metadata = xptiQueryMetadata(Event);

    for (const auto& item : *metadata) {
      if (IsKernelOperation(item.first)) {
        sycl_data_kview.sycl_queue_id_ = queue_id;
        return;
      }
      if (IsMemoryOperation(item.first)) {
        sycl_data_mview.sycl_queue_id_ = queue_id;
        return;
      }
    }
  }

 private:
  static constexpr const char* const kWarnForeignSubscriber =
      "Another subscriber already subscribed to Sycl runtime events, "
      "so PTI will not subscribe to them. It will affect correctness of PTI profile: "
      "e.g. report zero XPU time for CPU callers of GPU kernels.";

  static constexpr const char* const kWarnLikelyUnitraceSubscriber =
      " Likely the application running under Unitrace. "
      "To get correct PTI profile - run without Unitrace.";

  explicit SyclCollector(OnSyclRuntimeViewCallback buffer_callback)
      : acallback_(buffer_callback), xptiGetStashedKV_(GetStashedFuncPtrFromSharedObject()) {
    if (foreign_subscriber_) {
      SPDLOG_WARN("{}{}", kWarnForeignSubscriber,
                  likely_unitrace_subscriber_ ? kWarnLikelyUnitraceSubscriber : "");
    }
  }

  int32_t trace_all_env_value_ = utils::IsSetEnv("PTI_VIEW_RUNTIME_API");
  inline static thread_local ZeKernelCommandExecutionRecord sycl_runtime_rec_;
  inline static thread_local ZeKernelCommandExecutionRecord sycl_api_rec_;
  std::atomic<OnSyclRuntimeViewCallback> acallback_ = nullptr;
  std::atomic<OnSyclRuntimeViewCallback> sycl_api_callback_ = nullptr;
  std::atomic<bool> sycl_api_enabled_ = false;
  std::atomic<bool> runtime_api_enabled_ = false;
  std::atomic<bool> enabled_ = false;
  std::atomic<bool> streams_found_ = false;
  StashedFuncPtr xptiGetStashedKV_ = nullptr;
};

class XptiStreamRegistrationHandler {
 public:
  // We register two streams. One for "sycl" and another for the sycl implementation (e.g. plugin
  // interface or unified runtime)
  constexpr static size_t kNumberOfStreams = 2;

  static auto& Instance() {
    static XptiStreamRegistrationHandler handler{};
    return handler;
  }

  bool RegistrationComplete() const { return stream_count_ >= kNumberOfStreams; }

  void InitializeStream(unsigned int /*major_version*/, unsigned int /*minor_version*/,
                        [[maybe_unused]] const char* version_str, const char* stream_name) {
    SPDLOG_TRACE("XPTI Stream: Found --->: {} v{}", stream_name, version_str);
    if (std::strcmp(stream_name, "sycl") == 0) {  // SYCL Stream
      stream_id_ = xptiRegisterStream(stream_name);
      RegisterSyclCallbacks(stream_id_);
      SPDLOG_DEBUG("Registered callbacks for {}", stream_name);
      ++stream_count_;
    } else if (std::strcmp(stream_name, "ur.call") == 0 ||
               std::strcmp(stream_name, "ur") == 0) {  // UNIFIED
                                                       // RUNTIME
      stream_id_ = xptiRegisterStream(stream_name);
      RegisterImplCallbacks(stream_id_);
      SPDLOG_DEBUG("Registering callbacks for {}", stream_name);
      ++stream_count_;
    } else {
      SPDLOG_DEBUG("XPTI Stream: {} v{} no callbacks registered!", stream_name, version_str);
    }
    CheckAndDisableCollectorIfNotEnabled();
  }

 private:
  // Helper to register a single callback and check result
  static void RegisterCallback(uint8_t stream_id, xpti::trace_point_type_t trace_point) {
    const auto result = xptiRegisterCallback(stream_id, static_cast<uint16_t>(trace_point),
                                             SyclCollector::TpCallback);
    if (result != xpti::result_t::XPTI_RESULT_SUCCESS) {
      SPDLOG_ERROR("For XPTI Stream ID: {} Callback Registration for trace point {} returned: {}",
                   static_cast<int32_t>(stream_id), static_cast<int32_t>(trace_point),
                   static_cast<int32_t>(result));
    }
  }

  static void RegisterSyclCallbacks(uint8_t stream_id) {
    // Register callback to predefined trace point types
    // The wait and barrier points are for PTI_VIEW_SYCL_API: the callback returns at once, when
    // the view is off.
    constexpr std::array<xpti::trace_point_type_t, 7> trace_points = {
        xpti::trace_point_type_t::node_create, xpti::trace_point_type_t::task_begin,
        xpti::trace_point_type_t::task_end,    xpti::trace_point_type_t::wait_begin,
        xpti::trace_point_type_t::wait_end,    xpti::trace_point_type_t::barrier_begin,
        xpti::trace_point_type_t::barrier_end};

    for (const auto trace_point : trace_points) {
      RegisterCallback(stream_id, trace_point);
    }
  }

  static void RegisterImplCallbacks(uint8_t stream_id) {
    RegisterCallback(stream_id, xpti::trace_point_type_t::function_with_args_begin);
    RegisterCallback(stream_id, xpti::trace_point_type_t::function_with_args_end);
    RegisterCallback(stream_id, xpti::trace_point_type_t::metadata);
  }

  //  Until the user calls EnableTracing(), disable tracing when we are
  //  able to capture the sycl runtime streams sycl and sycl.pi
  //  Empirically, we found the sycl.pi stream gets emitted after the sycl
  //  stream.
  void CheckAndDisableCollectorIfNotEnabled() const {
    if (RegistrationComplete()) {
      SyclCollector::Instance().StreamsInitialized();
      if (!SyclCollector::Instance().Enabled()) {
        SyclCollector::Instance().DisableTracing();
        // To remove effects of first callbacks that Sycl collector gets
        // until all streams registered
        // Resetting the correlation ID state is particularly important for correlation_id fields
        // correctness
        sycl_data_kview.kid_ = 0;
        sycl_data_kview.tid_ = 0;
        sycl_data_mview.kid_ = 0;
        sycl_data_mview.tid_ = 0;
        api_frames.Clear();
      }
    }
  }

  uint8_t stream_id_ = 0;
  std::atomic<size_t> stream_count_ = 0;
};

#endif
