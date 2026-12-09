//==============================================================
// Copyright (C) Intel Corporation
//
// SPDX-License-Identifier: MIT
// =============================================================
//
// Fixtures and helpers of the SYCL API record tests: a SYCL workload with Level Zero calls, run
// with chosen views, and a trace of the records in time order for the checks. Used by
// sycl_api_records_test.cc and the API report depth tests.

#ifndef PTI_TEST_SYCL_API_SYCL_API_RECORDS_FIXTURE_H_
#define PTI_TEST_SYCL_API_SYCL_API_RECORDS_FIXTURE_H_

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

namespace pti::test::sycl_api {

inline constexpr size_t kElements = 1024;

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

inline std::string ApiName(pti_api_group_id group, uint32_t api_id) {
  const char* name = nullptr;
  if (ptiViewGetApiIdName(group, api_id, &name) == PTI_SUCCESS && name != nullptr) {
    return name;
  }
  return "<api id " + std::to_string(api_id) + ">";
}

inline const char* GroupName(pti_api_group_id group) {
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

inline const char* KindName(pti_view_kind kind) {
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
    case PTI_VIEW_DEVICE_GPU_MEM_FILL:
      return "MEM_FILL";
    default:
      return "?";
  }
}

inline bool StartsWith(const std::string& text, const char* prefix) {
  return text.rfind(prefix, 0) == 0;
}

inline std::string Join(const std::set<uint32_t>& ids) {
  std::string text;
  for (uint32_t id : ids) {
    text += (text.empty() ? "" : ",") + std::to_string(id);
  }
  return "{" + text + "}";
}

inline bool Intersect(const std::set<uint32_t>& a, const std::set<uint32_t>& b) {
  return std::any_of(a.begin(), a.end(), [&b](uint32_t id) { return b.count(id) != 0; });
}

// --- Workloads ---------------------------------------------------------------------

inline void RunSyclOperations(sycl::queue& queue, float* device_data,
                              std::vector<float>& host_data) {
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

inline bool RunLevelZeroOperations(sycl::queue& queue, float* device_data,
                                   std::vector<float>& host_data) {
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
inline std::optional<sycl::queue> MakeLevelZeroGpuQueue() {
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

// How the records of one kind sit inside the records of another kind on the same thread
struct Nesting {
  size_t inside = 0;        // inner records that run inside an outer record
  size_t other_id = 0;      // of them, the ones that have a different correlation ID
  std::string first_other;  // description of the first one, for the failure message
};

}  // namespace pti::test::sycl_api

// The fixtures stay in the global namespace, so the test names do not change
using pti::test::sycl_api::ApiName;
using pti::test::sycl_api::GroupName;
using pti::test::sycl_api::Intersect;
using pti::test::sycl_api::Join;
using pti::test::sycl_api::kElements;
using pti::test::sycl_api::KindName;
using pti::test::sycl_api::MakeLevelZeroGpuQueue;
using pti::test::sycl_api::Nesting;
using pti::test::sycl_api::RunLevelZeroOperations;
using pti::test::sycl_api::RunSyclOperations;
using pti::test::sycl_api::StartsWith;
using pti::test::sycl_api::TraceRecord;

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
    for (const auto* fill : record_storage_.memfill_records) {
      trace_.push_back({PTI_VIEW_DEVICE_GPU_MEM_FILL, fill->_start_timestamp, fill->_end_timestamp,
                        fill->_correlation_id, fill->_thread_id,
                        fill->_name != nullptr ? fill->_name : "<memfill>", "GPU"});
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
  // True when record in runs inside record out, on the same thread
  static bool IsInside(const TraceRecord& in, const TraceRecord& out) {
    return in.thread_id == out.thread_id && in.start >= out.start && in.end <= out.end;
  }

  // The number of records of kind inner (name starts with inner_prefix) that are inside a record
  // of kind outer; with mid, inside a record of kind mid that is inside a record of kind outer
  size_t CountInside(pti_view_kind inner, const char* inner_prefix, pti_view_kind outer,
                     std::optional<pti_view_kind> mid = std::nullopt) const {
    auto inside_kind = [&](const TraceRecord& in, pti_view_kind kind) {
      return std::any_of(trace_.begin(), trace_.end(), [&](const TraceRecord& out) {
        return out.kind == kind && IsInside(in, out);
      });
    };
    size_t count = 0;
    for (const auto& rec : trace_) {
      if (rec.kind != inner || !StartsWith(rec.name, inner_prefix)) continue;
      const bool in_outer =
          !mid ? inside_kind(rec, outer)
               : std::any_of(trace_.begin(), trace_.end(), [&](const TraceRecord& m) {
                   return m.kind == *mid && IsInside(rec, m) && inside_kind(m, outer);
                 });
      count += in_outer ? 1 : 0;
    }
    return count;
  }

  Nesting NestedIn(pti_view_kind inner_kind, const char* inner_prefix, pti_view_kind outer_kind,
                   const char* outer_prefix) const {
    Nesting nesting;
    for (const auto& inner : trace_) {
      if (inner.kind != inner_kind || !StartsWith(inner.name, inner_prefix)) continue;
      for (const auto& outer : trace_) {
        if (outer.kind != outer_kind || !StartsWith(outer.name, outer_prefix) ||
            !IsInside(inner, outer)) {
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

#endif  // PTI_TEST_SYCL_API_SYCL_API_RECORDS_FIXTURE_H_
