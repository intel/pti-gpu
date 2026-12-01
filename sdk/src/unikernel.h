//==============================================================
// Copyright (C) Intel Corporation
//
// SPDX-License-Identifier: MIT
// =============================================================

#ifndef PTI_TOOLS_UNITRACE_UNIKERNEL_H
#define PTI_TOOLS_UNITRACE_UNIKERNEL_H

#include <level_zero/layers/zel_tracing_api.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <map>
#include <stack>
#include <string>
#include <vector>

#include "pti/pti_view.h"
#include "pti_memory_route.h"
#include "utils.h"

class UniCorrId {
 public:
  static uint32_t GetUniCorrId(void) {
    return unique_id_.fetch_add(1, std::memory_order::memory_order_relaxed);
  }

 private:
  inline static std::atomic<uint32_t> unique_id_ = 1;  // start with 1
};

class UniKernelId {
 public:
  static uint64_t GetKernelId(void) {
    return kernel_id_.fetch_add(1, std::memory_order::memory_order_relaxed);
  }

 private:
  inline static std::atomic<uint64_t> kernel_id_ = 1;  // start with 1
};

enum class KernelCommandType { kInvalid = 0, kKernel = 1, kMemory = 2, kCommand = 3 };

struct ZeKernelCommandExecutionRecord {
  uint64_t sycl_node_id_;
  uint64_t sycl_queue_id_ = PTI_INVALID_QUEUE_ID;
  uint32_t sycl_invocation_id_;
  uint64_t sycl_task_begin_time_;
  uint64_t sycl_enqk_begin_time_;
  std::string source_file_name_;
  const char* sycl_function_name_ = nullptr;
  uint32_t source_line_number_;

  KernelCommandType command_type_;
  uint64_t kid_;  // kernel id
  uint32_t cid_;  // correlation id
  uint32_t tid_;
  uint32_t pid_;
  int32_t tile_;
  uint64_t append_time_;
  uint64_t submit_time_;
  uint64_t start_time_;
  uint64_t end_time_;
  ze_pci_ext_properties_t pci_prop_;
  uint32_t engine_ordinal_;
  uint32_t engine_index_;

  std::array<uint32_t, 3> group_count_ = {};  // work-groups the kernel was launched with
  std::array<uint32_t, 3> group_size_ = {};   // work-group size in work-items
  uint32_t max_subgroup_size_ = 0;
  uint32_t local_mem_size_ = 0;
  uint32_t private_mem_size_ = 0;
  uint32_t spill_mem_size_ = 0;
  uint32_t registers_per_hw_thread_ = 0;

  ze_command_queue_handle_t queue_ = nullptr;
  ze_device_handle_t device_ = nullptr;    // in case of memcpy -- represents source
  ze_context_handle_t context_ = nullptr;  // in case of memcpy -- represents source
  ze_event_handle_t event_ = nullptr;      // event used for host synchronization.

  PtiMemoryCommandRoute memory_route_;
  ze_device_handle_t dst_device_;  // in case of memcpy -- represents destination (nullptr else)
  ze_pci_ext_properties_t dst_pci_prop_;  // in case of memcpy -- represents destination

  uint8_t src_device_uuid[PTI_MAX_DEVICE_UUID_SIZE];
  uint8_t dst_device_uuid[PTI_MAX_DEVICE_UUID_SIZE];

  // Device of the queue a memory command was submitted to (unset for other commands).
  ze_device_handle_t exec_device_ = nullptr;
  uint8_t exec_device_uuid[PTI_MAX_DEVICE_UUID_SIZE]{};

  bool implicit_scaling_;
  std::string name_;
  const char* sycl_func_name_;
  size_t bytes_xfered_;
  size_t value_set_;

  uint32_t callback_id_;
  uint64_t api_start_time_;
  uint64_t api_end_time_;
  uint64_t num_wait_events_ = 0;  // tracks wait event count for synchronization activity commands
  uint32_t result_ = 0;
};

struct CommunicationRecord {
  pti_view_external_kind external_kind_;
  uint32_t pid_;
  uint32_t tid_;
  uint64_t start_time_;
  uint64_t end_time_;
  uint64_t send_size_;
  uint64_t recv_size_;
  uint64_t communicator_id_;
  const char* name_;
  uint64_t parent_communicator_id_;
  uint64_t rank_;
  uint64_t sequence_number_;
};

// This structure enables collectors to avoid retrieving pid and tid multiple times.
// Especially taking into account that getting tid is syscall and thus expensive.
// Collectors use PidTidInfo::Get() to access thread-local cached pid and tid.
struct PidTidInfo {
  uint32_t pid;
  uint32_t tid;

  static const PidTidInfo& Get() {
    thread_local const PidTidInfo pid_tid_info = {utils::GetPid(), utils::GetTid()};
    return pid_tid_info;
  }
};

//
// TODO -- refactor 2nd level callbacks so that callbacks are not bound to
// ZeKernelCommandExecutionRecord but flexible to handle various smaller structures -- for now
// side-back smaller structures via void*data in the callbacks.
//
inline thread_local ZeKernelCommandExecutionRecord
    overhead_data;  // Placeholder till we refactor the 2nd level callbacks.

struct ExternalCorrIdKey {
  pti_view_external_kind _external_kind;
};

struct ExternalKeyCompare {
  bool operator()(const ExternalCorrIdKey& lhs, const ExternalCorrIdKey& rhs) const {
    return lhs._external_kind < rhs._external_kind;
  }
};

struct OverheadKindKey {
  pti_view_overhead_kind _overhead_kind;
};

struct OverheadKeyCompare {
  bool operator()(const OverheadKindKey& lhs, const OverheadKindKey& rhs) const {
    return (std::memcmp((char*)(&lhs), (char*)(&rhs), sizeof(OverheadKindKey)) < 0);
  }
};

inline thread_local ZeKernelCommandExecutionRecord sycl_data_mview;
inline thread_local ZeKernelCommandExecutionRecord sycl_data_kview;

// Correlation IDs (PTI-592), "bottom-up":
// - Each Level Zero call has its own ID. The GPU operations that it submits (kernels, memory copies
//   and fills, a Graph execution) and its synchronization records have the same ID.
// - A record of an upper level (a SYCL operation, a Unified Runtime call) takes the ID of a Level
//   Zero operation inside it, in this priority (ZeOperationPriority):
//   1. the first call that submits a kernel, a memory copy or a memory fill (or a Graph, or
//      command lists);
//   2. else the first host synchronization (zeEventHostSynchronize,
//   zeCommandListHostSynchronize...);
//   3. else the first GPU-side synchronization (barrier, wait on events, signal or reset event,
//      external semaphore);
//   4. else the first other append (prefetch, memory advice, kernel timestamps, host function);
//   5. else the ID of the first upper call inside it (a UR call in a SYCL operation).
// - An upper call with none of these inside takes the ID that a call around it already has (a UR
//   call in a SYCL operation that has an ID). Else it makes its own ID at its end, and gives it to
//   the calls around it (priority 5). So a SYCL operation and its UR calls with no Level Zero
//   operation share 1 ID.
// So the Level Zero and GPU IDs do not depend on the enabled views.

// Priority of a Level Zero call as the source of the ID of the upper call around it (1 is the
// highest). kNone: the call is not a Level Zero operation.
enum class ZeOperationPriority : uint8_t {
  kNone = 0,
  kGpuOperation = 1,
  kSynchronization = 2,
  kGpuSynchronization = 3,
  kOtherAppend = 4,
  kUpperCall = 5,
};

// Own correlation ID of the traced Level Zero call that runs on this thread, 0 when none runs. The
// enter callback sets it, the GPU operations of the call use it, and the exit callback reports it.
// 1 variable is enough: traced Level Zero calls do not nest on a thread. The Level Zero tracing
// layer (ZE_HANDLE_TRACER_RECURSION, source/layers/tracing/tracing_imp.h of the loader) calls the
// driver directly, with no callbacks, for a Level Zero call made during a traced call, for
// example by the PTI callbacks.
inline thread_local uint32_t ze_call_cid = 0;

// The correlation ID of the Level Zero call of this thread, or a new ID when none runs
inline uint32_t CurrentZeCallCid() {
  return (ze_call_cid != 0) ? ze_call_cid : UniCorrId::GetUniCorrId();
}

// An open upper call on this thread: a SYCL operation or a Unified Runtime call
struct ApiFrame {
  bool sycl = false;  // a SYCL operation (else a UR call)
  uint32_t cid = 0;   // ID taken from a Level Zero operation inside, 0 for none
  ZeOperationPriority priority = ZeOperationPriority::kNone;  // priority of the source of cid
};

// A stack with a fixed capacity and no destructor. PTI callbacks can still run on a thread after
// its thread_local objects with destructors are destroyed (at process exit, the SYCL runtime
// releases its queues and programs after the main thread's thread_local objects are gone). A
// thread_local std::vector would then be written after its destruction and damage the heap. This
// stack has trivial storage, so it stays usable. When it is full, push_back() only counts the
// extra entries, and pop_back() removes them first, so push and pop stay balanced.
template <typename T, size_t kCapacity>
struct FixedStack {
  T items[kCapacity];
  size_t size = 0;
  size_t overflow = 0;  // entries that did not fit

  bool Empty() const { return size == 0 && overflow == 0; }
  // The innermost stored entry; valid only when Stored() is true
  T& Back() { return items[size - 1]; }
  bool Stored() const { return size > 0 && overflow == 0; }
  bool PushBack(const T& item) {
    if (size == kCapacity) {
      ++overflow;
      return false;
    }
    items[size++] = item;
    return true;
  }
  // Removes the innermost entry. Returns false for an entry that did not fit (nothing in *item).
  bool PopBack(T* item) {
    if (overflow > 0) {
      --overflow;
      return false;
    }
    if (size == 0) {
      return false;
    }
    *item = items[--size];
    return true;
  }
  void Clear() { size = overflow = 0; }
};

// The open upper calls of this thread, innermost last. Only SYCL operations and UR calls are
// frames; Level Zero calls are not (they never nest, see ze_call_cid). Measured depth: at most 2,
// a UR call inside a SYCL operation (PyTorch, a GEMM sample, and SYCL calls inside a host task:
// the host task span is on the thread that submits it, and the lambda runs on a worker thread with
// no span around it). A deeper stack gives a warning (PushApiFrame).
inline constexpr size_t kMaxExpectedApiFrames = 2;
inline constexpr size_t kApiFrameCapacity = 8;
inline thread_local FixedStack<ApiFrame, kApiFrameCapacity> api_frames;

// A deeper stack than kMaxExpectedApiFrames is not expected: end points of SYCL or UR calls were
// probably lost (for example tracing was disabled inside a call), and the correlation IDs of the
// SYCL and UR records of this thread can be wrong. PTI warns 1 time for each thread.
inline thread_local bool api_frames_depth_warned = false;

inline void PushApiFrame(bool sycl) {
  const size_t depth = api_frames.size + api_frames.overflow;
  if (depth >= kMaxExpectedApiFrames && !api_frames_depth_warned) {
    api_frames_depth_warned = true;
    SPDLOG_WARN(
        "{} open SYCL/UR calls on this thread, more than the expected {}: end points were probably "
        "lost; SYCL and UR correlation IDs of this thread can be wrong",
        depth + 1, kMaxExpectedApiFrames);
  }
  api_frames.PushBack({sycl, 0, ZeOperationPriority::kNone});
}

inline void AdoptOperationCid(uint32_t cid, ZeOperationPriority priority);

// Closes the innermost upper call and returns its correlation ID: the ID that it took from a
// Level Zero operation, or a new ID. A new ID goes to the calls around it (priority 5), so a SYCL
// operation and its UR call share the ID also with no Level Zero operation inside.
inline uint32_t PopApiFrame() {
  ApiFrame frame{};
  const bool stored = api_frames.PopBack(&frame);
  uint32_t cid = stored ? frame.cid : 0;
  if (cid == 0 && api_frames.overflow == 0) {
    for (size_t i = api_frames.size; i > 0 && cid == 0; --i) {
      cid = api_frames.items[i - 1].cid;
      if (api_frames.items[i - 1].sycl) {
        break;
      }
    }
  }
  if (cid == 0) {
    cid = UniCorrId::GetUniCorrId();
    if (stored) {
      AdoptOperationCid(cid, ZeOperationPriority::kUpperCall);
    }
  }
  return cid;
}

// A Level Zero operation with this ID runs: the innermost upper call takes the ID, and so do the
// calls around it, up to and including the innermost SYCL operation. The first operation of a
// priority wins; an operation of a higher priority replaces an ID of a lower priority. Nothing is
// adopted while the innermost calls did not fit in the stack.
inline void AdoptOperationCid(uint32_t cid, ZeOperationPriority priority) {
  if (api_frames.overflow > 0) {
    return;
  }
  for (size_t i = api_frames.size; i > 0; --i) {
    ApiFrame& frame = api_frames.items[i - 1];
    if (frame.priority == ZeOperationPriority::kNone || priority < frame.priority) {
      frame.cid = cid;
      frame.priority = priority;
    }
    if (frame.sycl) {
      break;
    }
  }
}

typedef std::map<ExternalCorrIdKey, std::stack<pti_view_record_external_correlation>,
                 ExternalKeyCompare>
    ExternalCorrelationIdMapType;

inline thread_local ExternalCorrelationIdMapType thread_local_map_ext_corrid_vectors;
inline thread_local ExternalCorrelationIdMapType thread_local_map_ext_corrid_vectors_deferred_erase;

inline thread_local bool thread_local_is_within_subscriber_callback = false;

inline thread_local std::map<OverheadKindKey, pti_view_record_overhead, OverheadKeyCompare>
    map_overhead_per_kind;

// Tracks on a per thread basis if a L0 view_kind has been activated/enabled.
inline thread_local std::map<pti_view_kind, bool> map_view_kind_enabled;
#endif  // PTI_TOOLS_UNITRACE_UNIKERNEL_H
