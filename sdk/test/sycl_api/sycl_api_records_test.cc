//==============================================================
// Copyright (C) Intel Corporation
//
// SPDX-License-Identifier: MIT
// =============================================================
//
// Step 1 of the PTI_VIEW_SYCL_API work: which API records PTI reports today for SYCL host
// operations (submit, event.wait, queue.wait, barrier, host task, wait_and_throw) and for
// direct Level Zero calls in the same process.
//
// Each test runs the same workload with the Driver API, Runtime API, synchronization, kernel
// and memory copy views, then checks the links between the levels (correlation IDs).
// PrintsAllRecords prints all records in time order. The tests skip with no Level Zero GPU.

#include <gtest/gtest.h>
#include <level_zero/ze_api.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <sycl/ext/oneapi/backend/level_zero.hpp>
#include <sycl/sycl.hpp>
#include <vector>

#include "pti/pti_view.h"
#include "utils/pti_record_collection_fixture.h"

namespace {

constexpr size_t kElements = 1024;

// One line of the trace: the record fields that the checks need
struct TraceRecord {
  pti_view_kind kind = PTI_VIEW_INVALID;
  uint64_t start = 0;
  uint64_t end = 0;
  uint32_t correlation_id = 0;
  uint32_t thread_id = 0;
  std::string name;    // API name, kernel name or copy name
  std::string detail;  // group or other short text
};

std::string ApiName(pti_api_group_id group, uint32_t api_id) {
  const char* name = nullptr;
  if (ptiViewGetApiIdName(group, api_id, &name) == PTI_SUCCESS && name != nullptr) {
    return name;
  }
  return "<api id " + std::to_string(api_id) + ">";
}

const char* GroupName(pti_api_group_id group) {
  switch (group) {
    case PTI_API_GROUP_LEVELZERO:
      return "L0";
    case PTI_API_GROUP_SYCL:
      return "SYCL";
    case PTI_API_GROUP_OPENCL:
      return "OCL";
    default:
      return "?";
  }
}

const char* KindName(pti_view_kind kind) {
  switch (kind) {
    case PTI_VIEW_DRIVER_API:
      return "DRIVER_API";
    case PTI_VIEW_RUNTIME_API:
      return "RUNTIME_API";
    case PTI_VIEW_SYCL_API:
      return "SYCL_API";
    case PTI_VIEW_DEVICE_SYNCHRONIZATION:
      return "SYNC";
    case PTI_VIEW_DEVICE_GPU_KERNEL:
      return "KERNEL";
    case PTI_VIEW_DEVICE_GPU_MEM_COPY:
      return "MEM_COPY";
    default:
      return "?";
  }
}

bool StartsWith(const std::string& text, const char* prefix) { return text.rfind(prefix, 0) == 0; }

std::string Join(const std::set<uint32_t>& ids) {
  std::string text;
  for (uint32_t id : ids) {
    text += (text.empty() ? "" : ",") + std::to_string(id);
  }
  return "{" + text + "}";
}

bool Intersect(const std::set<uint32_t>& a, const std::set<uint32_t>& b) {
  return std::any_of(a.begin(), a.end(), [&b](uint32_t id) { return b.count(id) != 0; });
}

// --- Workloads ---------------------------------------------------------------------

void RunSyclOperations(sycl::queue& queue, float* device_data, std::vector<float>& host_data) {
  // 0. memset, fill, prefetch and a handler barrier
  queue.memset(device_data, 0, kElements * sizeof(float));
  queue.submit([&](sycl::handler& cgh) { cgh.memset(device_data, 0, kElements * sizeof(float)); });
  queue.fill(device_data, 1.0f, kElements);
  queue.prefetch(device_data, kElements * sizeof(float));
  queue.submit([&](sycl::handler& cgh) { cgh.ext_oneapi_barrier(); });
  queue.wait();

  // 1. submit a kernel, then event.wait
  sycl::event kernel_event = queue.submit([&](sycl::handler& cgh) {
    cgh.parallel_for<class SyclApiRecordsKernel>(sycl::range<1>(kElements), [=](sycl::id<1> idx) {
      device_data[idx] = static_cast<float>(idx[0]) * 2.0f;
    });
  });
  kernel_event.wait();

  // 2. memory copy, then queue.wait
  queue.memcpy(host_data.data(), device_data, kElements * sizeof(float));
  queue.wait();

  // 3. barrier
  queue.ext_oneapi_submit_barrier();
  queue.wait();

  // 4. host task
  queue.submit([&](sycl::handler& cgh) { cgh.host_task([]() {}); });
  queue.wait();

  // 5. wait_and_throw
  queue.memcpy(device_data, host_data.data(), kElements * sizeof(float));
  queue.wait_and_throw();

  // 7. a buffer: its destructor waits for the write-back (a wait of the SYCL runtime itself)
  {
    sycl::buffer<float, 1> buffer(host_data.data(), sycl::range<1>(kElements));
    queue.submit([&](sycl::handler& cgh) {
      sycl::accessor acc(buffer, cgh, sycl::write_only);
      cgh.parallel_for<class SyclApiRecordsBufferKernel>(
          sycl::range<1>(kElements),
          [=](sycl::id<1> idx) { acc[idx] = static_cast<float>(idx[0]) * 2.0f; });
    });
  }
}

bool RunLevelZeroOperations(sycl::queue& queue, float* device_data, std::vector<float>& host_data) {
  auto context = sycl::get_native<sycl::backend::ext_oneapi_level_zero>(queue.get_context());
  auto device = sycl::get_native<sycl::backend::ext_oneapi_level_zero>(queue.get_device());
  ze_command_queue_desc_t queue_desc = {
      ZE_STRUCTURE_TYPE_COMMAND_QUEUE_DESC, nullptr, 0, 0, 0, ZE_COMMAND_QUEUE_MODE_SYNCHRONOUS,
      ZE_COMMAND_QUEUE_PRIORITY_NORMAL};
  ze_command_list_handle_t command_list = nullptr;
  if (zeCommandListCreateImmediate(context, device, &queue_desc, &command_list) !=
      ZE_RESULT_SUCCESS) {
    return false;
  }
  bool ok = zeCommandListAppendMemoryCopy(command_list, host_data.data(), device_data,
                                          kElements * sizeof(float), nullptr, 0,
                                          nullptr) == ZE_RESULT_SUCCESS;
  ok = ok && zeCommandListHostSynchronize(command_list, UINT64_MAX) == ZE_RESULT_SUCCESS;
  ok = (zeCommandListDestroy(command_list) == ZE_RESULT_SUCCESS) && ok;
  return ok;
}

// A queue on a Level Zero GPU, or nothing when the machine has none. The selector accepts only
// Level Zero GPUs: gpu_selector_v can select an OpenCL GPU of the same device.
std::optional<sycl::queue> MakeLevelZeroGpuQueue() {
  auto level_zero_gpu = [](const sycl::device& device) {
    return (device.is_gpu() && device.get_backend() == sycl::backend::ext_oneapi_level_zero) ? 1
                                                                                             : -1;
  };
  try {
    return sycl::queue(level_zero_gpu);
  } catch (const sycl::exception&) {
    return std::nullopt;
  }
}

}  // namespace

class SyclApiRecordsTest : public pti::test::utils::RecordCollectionFixture {
 protected:
  void SetUp() override {
    // No default-constructed queue: it selects a device, and it throws when there is none.
    queue_ = MakeLevelZeroGpuQueue();
    if (!queue_) {
      GTEST_SKIP() << "no Level Zero GPU device";
    }
    RunWorkloadAndCollect();
  }

  // Runs the SYCL and the Level Zero workload with the views on, then makes trace_.
  void RunWorkloadAndCollect() {
    InitCollection();
    // ptiViewEnable alone reports all API IDs of both API views. Do not call
    // ptiViewEnableRuntimeApiClass(1, PTI_API_CLASS_ALL, ...) here: PTI handles CLASS_ALL like
    // PTI_API_CLASS_GPU_OPERATION_CORE (pti_view.cc), so the call removes urQueueFinish,
    // urEventWait and the other non-core UR calls from the records.
    EnableViews(PTI_VIEW_DRIVER_API, PTI_VIEW_RUNTIME_API, PTI_VIEW_DEVICE_SYNCHRONIZATION,
                PTI_VIEW_DEVICE_GPU_KERNEL, PTI_VIEW_DEVICE_GPU_MEM_COPY);

    sycl::queue& queue = *queue_;
    host_data_.assign(kElements, 0.0f);
    // No ASSERT_* here: it returns only from this function, and the views must be disabled on
    // every path. FinalizeCollection() runs after a failure too.
    float* device_data = sycl::malloc_device<float>(kElements, queue);
    if (device_data == nullptr) {
      ADD_FAILURE() << "sycl::malloc_device failed";
    } else {
      try {
        RunSyclOperations(queue, device_data, host_data_);
        ze_ok_ = RunLevelZeroOperations(queue, device_data, host_data_);
      } catch (const std::exception& e) {  // sycl::exception too
        ADD_FAILURE() << "exception: " << e.what();
      }
      sycl::free(device_data, queue);
    }

    FinalizeCollection();
    MakeTrace();
  }

  // Copies the collected records into trace_, in time order
  void MakeTrace() {
    for (const auto* api : record_storage_.api_records) {
      trace_.push_back({api->_view_kind._view_kind, api->_start_timestamp, api->_end_timestamp,
                        api->_correlation_id, api->_thread_id,
                        ApiName(api->_api_group, api->_api_id), GroupName(api->_api_group)});
    }
    for (const auto* sync : record_storage_.sync_records) {
      trace_.push_back({PTI_VIEW_DEVICE_SYNCHRONIZATION, sync->_start_timestamp,
                        sync->_end_timestamp, sync->_correlation_id, sync->_thread_id,
                        ApiName(sync->_api_group, sync->_api_id),
                        "type " + std::to_string(static_cast<int>(sync->_synch_type))});
    }
    for (const auto* kernel : record_storage_.kernel_records) {
      trace_.push_back({PTI_VIEW_DEVICE_GPU_KERNEL, kernel->_start_timestamp,
                        kernel->_end_timestamp, kernel->_correlation_id, kernel->_thread_id,
                        kernel->_name != nullptr ? kernel->_name : "<kernel>", "GPU"});
    }
    for (const auto* copy : record_storage_.memcpy_records) {
      trace_.push_back({PTI_VIEW_DEVICE_GPU_MEM_COPY, copy->_start_timestamp, copy->_end_timestamp,
                        copy->_correlation_id, copy->_thread_id,
                        copy->_name != nullptr ? copy->_name : "<memcpy>", "GPU"});
    }
    std::stable_sort(trace_.begin(), trace_.end(),
                     [](const TraceRecord& a, const TraceRecord& b) { return a.start < b.start; });
  }

  // Correlation IDs of the records of one kind, optionally only names with a prefix
  std::set<uint32_t> CorrIds(pti_view_kind kind, const char* name_prefix = nullptr) const {
    std::set<uint32_t> ids;
    for (const auto& rec : trace_) {
      if (rec.kind == kind && (name_prefix == nullptr || StartsWith(rec.name, name_prefix))) {
        ids.insert(rec.correlation_id);
      }
    }
    return ids;
  }

  void PrintTrace() const {
    const uint64_t t0 = trace_.empty() ? 0 : trace_.front().start;
    std::printf("%-11s %-6s %-44s %8s %10s %12s %10s\n", "kind", "group", "name", "corr_id",
                "thread", "start_us", "dur_us");
    for (const auto& rec : trace_) {
      std::printf("%-11s %-6s %-44.44s %8u %10u %12.3f %10.3f\n", KindName(rec.kind),
                  rec.detail.c_str(), rec.name.c_str(), rec.correlation_id, rec.thread_id,
                  static_cast<double>(rec.start - t0) / 1000.0,
                  static_cast<double>(rec.end - rec.start) / 1000.0);
    }
    std::printf("total records: %zu\n", trace_.size());
  }

  std::optional<sycl::queue> queue_;
  std::vector<float> host_data_;
  bool ze_ok_ = false;
  std::vector<TraceRecord> trace_;
};

TEST_F(SyclApiRecordsTest, PrintsAllRecords) {
  PrintTrace();
  EXPECT_FALSE(trace_.empty());
}

TEST_F(SyclApiRecordsTest, WorkloadRunsCorrectly) {
  EXPECT_TRUE(ze_ok_) << "a direct Level Zero call failed";
  EXPECT_EQ(host_data_[kElements - 1], static_cast<float>(kElements - 1) * 2.0f)
      << "wrong kernel result";
}

TEST_F(SyclApiRecordsTest, KernelSharesCorrelationIdWithItsLaunchCalls) {
  const auto ur_launch = CorrIds(PTI_VIEW_RUNTIME_API, "urEnqueueKernelLaunch");
  const auto ze_launch = CorrIds(PTI_VIEW_DRIVER_API, "zeCommandListAppendLaunchKernel");
  const auto kernels = CorrIds(PTI_VIEW_DEVICE_GPU_KERNEL);
  ASSERT_FALSE(ur_launch.empty()) << "no RUNTIME_API urEnqueueKernelLaunch* record";
  ASSERT_FALSE(ze_launch.empty()) << "no DRIVER_API zeCommandListAppendLaunchKernel* record";
  EXPECT_TRUE(Intersect(ur_launch, kernels))
      << "UR launch IDs " << Join(ur_launch) << ", kernel IDs " << Join(kernels);
  EXPECT_TRUE(Intersect(ze_launch, kernels))
      << "L0 launch IDs " << Join(ze_launch) << ", kernel IDs " << Join(kernels);
}

TEST_F(SyclApiRecordsTest, CopySharesCorrelationIdWithItsUrCall) {
  const auto ur_copy = CorrIds(PTI_VIEW_RUNTIME_API, "urEnqueueUSMMemcpy");
  const auto copies = CorrIds(PTI_VIEW_DEVICE_GPU_MEM_COPY);
  ASSERT_FALSE(ur_copy.empty()) << "no RUNTIME_API urEnqueueUSMMemcpy record";
  EXPECT_TRUE(Intersect(ur_copy, copies))
      << "UR copy IDs " << Join(ur_copy) << ", copy IDs " << Join(copies);
}

TEST_F(SyclApiRecordsTest, WaitCallsAreReported) {
  EXPECT_FALSE(CorrIds(PTI_VIEW_RUNTIME_API, "urQueueFinish").empty() &&
               CorrIds(PTI_VIEW_RUNTIME_API, "urEventWait").empty())
      << "no RUNTIME_API wait call (urQueueFinish or urEventWait)";
  EXPECT_FALSE(CorrIds(PTI_VIEW_DEVICE_SYNCHRONIZATION).empty())
      << "no DEVICE_SYNCHRONIZATION record";
}

TEST_F(SyclApiRecordsTest, DirectLevelZeroCopyHasItsOwnCorrelationId) {
  // The direct Level Zero copy has no UR call around it: at least one L0 copy has an ID that
  // no RUNTIME_API record has.
  const auto ze_copy = CorrIds(PTI_VIEW_DRIVER_API, "zeCommandListAppendMemoryCopy");
  const auto all_ur = CorrIds(PTI_VIEW_RUNTIME_API);
  EXPECT_TRUE(std::any_of(ze_copy.begin(), ze_copy.end(),
                          [&all_ur](uint32_t id) { return all_ur.count(id) == 0; }))
      << "L0 copy IDs " << Join(ze_copy) << " are all also UR IDs";
}

// --- Records of PTI_VIEW_SYCL_API ------------------------------------------------------

namespace {

// How the records of one kind sit inside the records of another kind on the same thread
struct Nesting {
  size_t inside = 0;        // inner records that run inside an outer record
  size_t other_id = 0;      // of them, the ones that have a different correlation ID
  std::string first_other;  // description of the first one, for the failure message
};

}  // namespace

// Each test of this class runs the SYCL workload once, with the views that it chooses
class SyclApiViewRecordsTest : public SyclApiRecordsTest {
 protected:
  void SetUp() override {
    queue_ = MakeLevelZeroGpuQueue();
    if (!queue_) {
      GTEST_SKIP() << "no Level Zero GPU device";
    }
  }

  // Runs the SYCL workload with these views, and optionally the direct Level Zero workload, then
  // makes trace_. The views are disabled on every path.
  // after_enable runs after the views are enabled, before the workload (for example a filter)
  void RunWith(const std::vector<pti_view_kind>& views, bool with_level_zero = false,
               const std::function<void()>& after_enable = nullptr) {
    InitCollection();
    for (const auto view : views) {
      EnableViews(view);
    }
    if (after_enable) {
      after_enable();
    }
    sycl::queue& queue = *queue_;
    host_data_.assign(kElements, 0.0f);
    float* device_data = sycl::malloc_device<float>(kElements, queue);
    if (device_data == nullptr) {
      ADD_FAILURE() << "sycl::malloc_device failed";
    } else {
      try {
        RunSyclOperations(queue, device_data, host_data_);
        if (with_level_zero) {
          EXPECT_TRUE(RunLevelZeroOperations(queue, device_data, host_data_));
        }
      } catch (const std::exception& e) {  // sycl::exception too
        ADD_FAILURE() << "exception: " << e.what();
      }
      sycl::free(device_data, queue);
    }
    FinalizeCollection();
    MakeTrace();
  }

  size_t Count(pti_view_kind kind, const char* name_prefix) const {
    return static_cast<size_t>(std::count_if(trace_.begin(), trace_.end(), [&](const auto& rec) {
      return rec.kind == kind && StartsWith(rec.name, name_prefix);
    }));
  }

  // The records (inner_kind, inner_prefix) that run inside a record (outer_kind, outer_prefix) of
  // the same thread
  Nesting NestedIn(pti_view_kind inner_kind, const char* inner_prefix, pti_view_kind outer_kind,
                   const char* outer_prefix) const {
    Nesting nesting;
    for (const auto& inner : trace_) {
      if (inner.kind != inner_kind || !StartsWith(inner.name, inner_prefix)) continue;
      for (const auto& outer : trace_) {
        if (outer.kind != outer_kind || !StartsWith(outer.name, outer_prefix) ||
            outer.thread_id != inner.thread_id || inner.start < outer.start ||
            inner.end > outer.end) {
          continue;
        }
        ++nesting.inside;
        if (inner.correlation_id != outer.correlation_id) {
          if (nesting.other_id++ == 0) {
            nesting.first_other = inner.name + " " + std::to_string(inner.correlation_id) + " in " +
                                  outer.name + " " + std::to_string(outer.correlation_id);
          }
        }
        break;
      }
    }
    return nesting;
  }

  // At least one inner record is inside an outer one, and all of them have its correlation ID
  void ExpectSameId(pti_view_kind inner_kind, const char* inner_prefix, pti_view_kind outer_kind,
                    const char* outer_prefix) const {
    const Nesting nesting = NestedIn(inner_kind, inner_prefix, outer_kind, outer_prefix);
    EXPECT_GT(nesting.inside, 0u) << inner_prefix << " is never inside " << outer_prefix;
    EXPECT_EQ(nesting.other_id, 0u) << "different ID: " << nesting.first_other;
  }

  // Correlation IDs are bottom-up: an upper record takes the ID of the first Level Zero operation
  // inside it. So for each outer record with inner records, at least one inner record has its ID.
  void ExpectOneSameId(pti_view_kind inner_kind, const char* inner_prefix, pti_view_kind outer_kind,
                       const char* outer_prefix) const {
    size_t outers_with_inner = 0;
    size_t outers_without_match = 0;
    std::string first_bad;
    for (const auto& outer : trace_) {
      if (outer.kind != outer_kind || !StartsWith(outer.name, outer_prefix)) continue;
      bool any_inner = false;
      bool match = false;
      for (const auto& inner : trace_) {
        if (inner.kind != inner_kind || !StartsWith(inner.name, inner_prefix) ||
            inner.thread_id != outer.thread_id || inner.start < outer.start ||
            inner.end > outer.end) {
          continue;
        }
        any_inner = true;
        match = match || inner.correlation_id == outer.correlation_id;
      }
      if (!any_inner) continue;
      ++outers_with_inner;
      if (!match && outers_without_match++ == 0) {
        first_bad = outer.name + " " + std::to_string(outer.correlation_id);
      }
    }
    EXPECT_GT(outers_with_inner, 0u) << inner_prefix << " is never inside " << outer_prefix;
    EXPECT_EQ(outers_without_match, 0u)
        << "no inner " << inner_prefix << " has the ID of " << first_bad;
  }

  void PrintSyclRecordNames() const {
    std::map<std::string, size_t> counts;
    for (const auto& rec : trace_) {
      if (rec.kind == PTI_VIEW_SYCL_API) ++counts[rec.name];
    }
    std::printf("SYCL records of this run:\n");
    for (const auto& [name, count] : counts) {
      std::printf("  %-16s %zu\n", name.c_str(), count);
    }
    std::printf("GPU kernels of this run:\n");
    for (const auto& rec : trace_) {
      if (rec.kind == PTI_VIEW_DEVICE_GPU_KERNEL) std::printf("  %s\n", rec.name.c_str());
    }
  }

  // Each Level Zero call has its own correlation ID
  void ExpectUniqueLevelZeroIds() const {
    std::set<uint32_t> seen;
    size_t shared = 0;
    for (const auto& rec : trace_) {
      if (rec.kind == PTI_VIEW_DRIVER_API && !seen.insert(rec.correlation_id).second) ++shared;
    }
    EXPECT_FALSE(seen.empty());
    EXPECT_EQ(shared, 0u) << "Level Zero records that share an ID";
  }
};

// PTI_VIEW_SYCL_API on, with the UR, Level Zero, synchronization, kernel and copy views: a record
// for each kind of SYCL host operation, and one correlation ID from the SYCL record down to the
// Level Zero records.
TEST_F(SyclApiViewRecordsTest, SyclApiRecordsAndCorrelationIds) {
  RunWith({PTI_VIEW_SYCL_API, PTI_VIEW_RUNTIME_API, PTI_VIEW_DRIVER_API,
           PTI_VIEW_DEVICE_SYNCHRONIZATION, PTI_VIEW_DEVICE_GPU_KERNEL,
           PTI_VIEW_DEVICE_GPU_MEM_COPY});

  // The record fields
  size_t sycl_records = 0;
  for (const auto* api : record_storage_.api_records) {
    if (api->_view_kind._view_kind != PTI_VIEW_SYCL_API) continue;
    ++sycl_records;
    EXPECT_EQ(api->_api_group, PTI_API_GROUP_SYCL);
    EXPECT_TRUE(api->_api_id > PTI_API_ID_SYCL_START && api->_api_id <= sycl_internal_wait_id)
        << "api id " << api->_api_id;
    EXPECT_LE(api->_start_timestamp, api->_end_timestamp);
    EXPECT_NE(api->_correlation_id, 0u);
    EXPECT_NE(api->_thread_id, 0u);
  }
  EXPECT_GT(sycl_records, 0u);

  // One record for each kind of host operation of the workload
  EXPECT_GE(Count(PTI_VIEW_SYCL_API, "queue.submit"), 2u) << "2 kernels";
  EXPECT_GE(Count(PTI_VIEW_SYCL_API, "queue.memcpy"), 2u);
  EXPECT_GE(Count(PTI_VIEW_SYCL_API, "queue.memset"), 2u) << "queue.memset and handler.memset";
  EXPECT_GE(Count(PTI_VIEW_SYCL_API, "queue.fill"), 1u);
  EXPECT_GE(Count(PTI_VIEW_SYCL_API, "queue.prefetch"), 1u);
  EXPECT_GE(Count(PTI_VIEW_SYCL_API, "internal_wait"), 1u) << "buffer write-back";
  EXPECT_GE(Count(PTI_VIEW_SYCL_API, "queue.wait"), 4u) << "queue.wait and wait_and_throw";
  EXPECT_GE(Count(PTI_VIEW_SYCL_API, "event.wait"), 1u);
  if (HasFailure()) {
    PrintSyclRecordNames();  // to see how this runtime reports the operations
  }

  // handler.ext_oneapi_barrier() gives a barrier record. queue.ext_oneapi_submit_barrier() gives
  // none: the SYCL runtime (oneAPI 2026.2) sends no event for it, so its UR call is the outermost
  // call (see below).
  EXPECT_GE(Count(PTI_VIEW_SYCL_API, "queue.barrier"), 1u) << "handler barrier";
  EXPECT_GE(Count(PTI_VIEW_SYCL_API, "host_task"), 1u);

  // Submit: the SYCL record, the UR and Level Zero launch calls, and the kernel have one ID
  const auto submits = CorrIds(PTI_VIEW_SYCL_API, "queue.submit");
  EXPECT_TRUE(Intersect(submits, CorrIds(PTI_VIEW_DEVICE_GPU_KERNEL))) << "kernel";
  EXPECT_TRUE(Intersect(submits, CorrIds(PTI_VIEW_RUNTIME_API, "urEnqueueKernelLaunch")))
      << "UR launch";
  EXPECT_TRUE(Intersect(submits, CorrIds(PTI_VIEW_DRIVER_API, "zeCommandListAppendLaunchKernel")))
      << "Level Zero launch";
  EXPECT_TRUE(
      Intersect(CorrIds(PTI_VIEW_SYCL_API, "queue.memcpy"), CorrIds(PTI_VIEW_DEVICE_GPU_MEM_COPY)))
      << "copy";

  // Waits and barrier: the UR call and the Level Zero calls inside the SYCL span have its ID
  ExpectSameId(PTI_VIEW_RUNTIME_API, "urQueueFinish", PTI_VIEW_SYCL_API, "queue.wait");
  ExpectOneSameId(PTI_VIEW_DRIVER_API, "zeCommandListHostSynchronize", PTI_VIEW_SYCL_API,
                  "queue.wait");
  ExpectOneSameId(PTI_VIEW_DEVICE_SYNCHRONIZATION, "zeCommandListHostSynchronize",
                  PTI_VIEW_SYCL_API, "queue.wait");
  ExpectSameId(PTI_VIEW_RUNTIME_API, "urEventWait", PTI_VIEW_SYCL_API, "event.wait");
  ExpectOneSameId(PTI_VIEW_DRIVER_API, "zeEventHostSynchronize", PTI_VIEW_SYCL_API, "event.wait");
  ExpectOneSameId(PTI_VIEW_DRIVER_API, "", PTI_VIEW_RUNTIME_API, "urEnqueueEventsWaitWithBarrier");
}

// No SYCL view. Each Level Zero call has its own ID, and its GPU operation has it. A UR call takes
// the ID of the first Level Zero operation inside it. A direct Level Zero call (no UR call around
// it) and its GPU copy have an ID that no UR record has.
TEST_F(SyclApiViewRecordsTest, BottomUpCorrelationIds) {
  RunWith({PTI_VIEW_RUNTIME_API, PTI_VIEW_DRIVER_API, PTI_VIEW_DEVICE_SYNCHRONIZATION,
           PTI_VIEW_DEVICE_GPU_KERNEL, PTI_VIEW_DEVICE_GPU_MEM_COPY},
          true);

  ExpectUniqueLevelZeroIds();
  ExpectOneSameId(PTI_VIEW_DRIVER_API, "zeCommandListAppend", PTI_VIEW_RUNTIME_API, "urEnqueue");
  ExpectOneSameId(PTI_VIEW_DRIVER_API, "zeCommandListHostSynchronize", PTI_VIEW_RUNTIME_API,
                  "urQueueFinish");
  ExpectOneSameId(PTI_VIEW_DEVICE_SYNCHRONIZATION, "zeCommandListHostSynchronize",
                  PTI_VIEW_RUNTIME_API, "urQueueFinish");

  // The direct copy has an ID that no UR record has, and its GPU copy has it
  const auto all_ur = CorrIds(PTI_VIEW_RUNTIME_API);
  const auto copies = CorrIds(PTI_VIEW_DEVICE_GPU_MEM_COPY);
  size_t direct_copies = 0;
  for (uint32_t id : CorrIds(PTI_VIEW_DRIVER_API, "zeCommandListAppendMemoryCopy")) {
    if (all_ur.count(id) != 0) continue;
    ++direct_copies;
    EXPECT_EQ(copies.count(id), 1u) << "direct Level Zero copy " << id << " has no GPU copy";
  }
  EXPECT_GE(direct_copies, 1u) << "no direct Level Zero copy";
}

// PTI_VIEW_SYCL_API off: no SYCL record and no SYCL correlation ID. With PTI_VIEW_RUNTIME_API on,
// a UR wait shares its ID with its first Level Zero synchronization.
TEST_F(SyclApiViewRecordsTest, ViewOffMakesNoSyclRecords) {
  RunWith({PTI_VIEW_RUNTIME_API, PTI_VIEW_DRIVER_API, PTI_VIEW_DEVICE_SYNCHRONIZATION});

  EXPECT_FALSE(trace_.empty());
  EXPECT_EQ(std::count_if(trace_.begin(), trace_.end(),
                          [](const auto& rec) { return rec.kind == PTI_VIEW_SYCL_API; }),
            0);

  ExpectOneSameId(PTI_VIEW_DRIVER_API, "zeCommandListHostSynchronize", PTI_VIEW_RUNTIME_API,
                  "urQueueFinish");
  ExpectOneSameId(PTI_VIEW_DEVICE_SYNCHRONIZATION, "zeCommandListHostSynchronize",
                  PTI_VIEW_RUNTIME_API, "urQueueFinish");
  ExpectOneSameId(PTI_VIEW_DRIVER_API, "zeEventHostSynchronize", PTI_VIEW_RUNTIME_API,
                  "urEventWait");
}

// PTI_VIEW_SYCL_API on, PTI_VIEW_RUNTIME_API off: the SYCL record and the Level Zero records
// share the ID, and the view makes no UR record.
TEST_F(SyclApiViewRecordsTest, SyclApiWithoutRuntimeApi) {
  RunWith({PTI_VIEW_SYCL_API, PTI_VIEW_DRIVER_API, PTI_VIEW_DEVICE_GPU_KERNEL});

  EXPECT_EQ(Count(PTI_VIEW_RUNTIME_API, ""), 0u);
  EXPECT_GE(Count(PTI_VIEW_SYCL_API, "queue.wait"), 4u);
  EXPECT_TRUE(
      Intersect(CorrIds(PTI_VIEW_SYCL_API, "queue.submit"), CorrIds(PTI_VIEW_DEVICE_GPU_KERNEL)));
  ExpectOneSameId(PTI_VIEW_DRIVER_API, "zeCommandListHostSynchronize", PTI_VIEW_SYCL_API,
                  "queue.wait");
}

// External correlation with the SYCL view: each SYCL record gets exactly 1 external correlation
// record for the pushed external ID, also when its UR call is filtered out (the class filter keeps
// only the core UR calls, so urQueueFinish has no record). No correlation ID gets 2 external
// correlation records, although the SYCL, UR and Level Zero records of 1 operation share 1 ID.
TEST_F(SyclApiViewRecordsTest, ExternalCorrelationForSyclRecords) {
  constexpr uint64_t kExternalId = 777;
  ASSERT_EQ(ptiViewPushExternalCorrelationId(PTI_VIEW_EXTERNAL_KIND_CUSTOM_0, kExternalId),
            PTI_SUCCESS);
  RunWith({PTI_VIEW_SYCL_API, PTI_VIEW_RUNTIME_API, PTI_VIEW_DRIVER_API,
           PTI_VIEW_EXTERNAL_CORRELATION, PTI_VIEW_DEVICE_GPU_KERNEL},
          false, [] {
            EXPECT_EQ(ptiViewEnableRuntimeApiClass(1, PTI_API_CLASS_GPU_OPERATION_CORE,
                                                   PTI_API_GROUP_SYCL),
                      PTI_SUCCESS);
          });
  uint64_t popped_id = 0;
  EXPECT_EQ(ptiViewPopExternalCorrelationId(PTI_VIEW_EXTERNAL_KIND_CUSTOM_0, &popped_id),
            PTI_SUCCESS);
  EXPECT_EQ(popped_id, kExternalId);

  // The filter removed urQueueFinish, but queue.wait has a record
  EXPECT_EQ(Count(PTI_VIEW_RUNTIME_API, "urQueueFinish"), 0u);
  EXPECT_GE(Count(PTI_VIEW_SYCL_API, "queue.wait"), 1u);

  std::map<uint32_t, size_t> external_per_id;
  for (const auto* ext : record_storage_.external_records) {
    if (ext->_external_kind == PTI_VIEW_EXTERNAL_KIND_CUSTOM_0 &&
        ext->_external_id == kExternalId) {
      ++external_per_id[ext->_correlation_id];
    }
  }
  ASSERT_FALSE(external_per_id.empty()) << "no external correlation records";

  size_t sycl_records = 0;
  for (const auto& rec : trace_) {
    if (rec.kind != PTI_VIEW_SYCL_API) continue;
    ++sycl_records;
    EXPECT_EQ(external_per_id[rec.correlation_id], 1u)
        << rec.name << " " << rec.correlation_id << ": external correlation records";
  }
  EXPECT_GT(sycl_records, 0u);
  for (const auto& [cid, count] : external_per_id) {
    EXPECT_EQ(count, 1u) << "correlation ID " << cid << " has " << count
                         << " external correlation records";
  }
}
