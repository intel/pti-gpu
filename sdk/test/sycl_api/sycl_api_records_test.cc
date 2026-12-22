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

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <sys/syscall.h>
#include <unistd.h>
#endif

#include "sycl_api_records_fixture.h"

namespace {

// The ID of the calling thread, as PTI reports it in _thread_id
uint32_t OsThreadId() {
#if defined(_WIN32)
  return static_cast<uint32_t>(GetCurrentThreadId());
#else
  return static_cast<uint32_t>(syscall(SYS_gettid));
#endif
}

}  // namespace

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

// PTI-590: the Unified Runtime record of sycl::malloc_device (urUSMDeviceAlloc, a memory call that
// appends no GPU operation) has the ID of the thread that made the call, and no API record has
// thread ID 0. SetUp ran the workload on this thread.
TEST_F(SyclApiRecordsTest, UsmAllocRecordHasTheCallerThreadId) {
  const uint32_t this_thread = OsThreadId();
  size_t device_allocs = 0;
  for (const auto& rec : trace_) {
    if (rec.kind != PTI_VIEW_RUNTIME_API && rec.kind != PTI_VIEW_DRIVER_API) continue;
    EXPECT_NE(rec.thread_id, 0u) << KindName(rec.kind) << " " << rec.name;
    if (rec.kind == PTI_VIEW_RUNTIME_API && rec.name == "urUSMDeviceAlloc") {
      ++device_allocs;
      EXPECT_EQ(rec.thread_id, this_thread) << "urUSMDeviceAlloc of sycl::malloc_device";
    }
  }
  EXPECT_GE(device_allocs, 1u) << "no RUNTIME_API urUSMDeviceAlloc record";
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
