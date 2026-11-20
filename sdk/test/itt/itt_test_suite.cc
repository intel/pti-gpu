//==============================================================
// Copyright (C) Intel Corporation
//
// SPDX-License-Identifier: MIT
// =============================================================

// Exercises PTI's oneCCL ITT collector: domain filtering, metadata, nested
// tasks, enable/disable behavior, and multithreaded record consistency.

#include <dlfcn.h>
#include <gmock/gmock.h>
#include <gtest/gtest.h>
#include <ittnotify.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <iterator>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <sycl/sycl.hpp>
#include <thread>
#include <vector>
#ifdef __linux__
#include <unistd.h>
#endif

#include "pti/pti.h"
#include "pti/pti_view.h"
#include "samples_utils.h"
#include "utils.h"

namespace {

struct DlCloser {
  void operator()(void *handle) const noexcept {
    if (handle != nullptr) {
      (void)dlclose(handle);
    }
  }
};

void ExpectTrivialCollectorTaskCounts(const char *ccl_domain, const char *trivial_domain) {
  const auto collector_path = ::utils::GetEnv("INTEL_LIBITTNOTIFY64");
  ASSERT_FALSE(collector_path.empty());

  // Clear any existing errors
  dlerror();

  void *raw_handle = dlopen(collector_path.c_str(), RTLD_NOW | RTLD_NOLOAD);
  ASSERT_NE(raw_handle, nullptr) << "ittnotify did not load the configured collector: "
                                 << dlerror();
  auto handle = std::unique_ptr<void, DlCloser>(raw_handle);

  using Count = std::uint64_t (*)(const char *);
  constexpr std::uint64_t kExpectedTaskCount = 1;
  auto task_begin_count =
      reinterpret_cast<Count>(dlsym(handle.get(), "IttTrivialCollectorGetTaskBeginCount"));
  ASSERT_NE(task_begin_count, nullptr);
  auto task_end_count =
      reinterpret_cast<Count>(dlsym(handle.get(), "IttTrivialCollectorGetTaskEndCount"));
  ASSERT_NE(task_end_count, nullptr);

  EXPECT_EQ(task_begin_count(ccl_domain), kExpectedTaskCount);
  EXPECT_EQ(task_end_count(ccl_domain), kExpectedTaskCount);
  EXPECT_EQ(task_begin_count(trivial_domain), kExpectedTaskCount);
  EXPECT_EQ(task_end_count(trivial_domain), kExpectedTaskCount);
}

}  // namespace

// Test-specific assertion macro that uses GoogleTest instead of exit()
#define ASSERT_PTI_SUCCESS(X)                                                         \
  do {                                                                                \
    pti_result result = (X);                                                          \
    ASSERT_EQ(result, pti_result::PTI_SUCCESS)                                        \
        << "PTI CALL FAILED: " #X << " WITH ERROR " << ptiResultTypeToString(result); \
  } while (0)

class IttTest : public ::testing::Test {
 protected:
  static inline std::vector<pti_view_record_comms> *comms_vector_ = nullptr;
  static inline std::vector<pti_view_record_comms_v2> *comms_v2_vector_ = nullptr;
  static inline std::mutex buffer_mutex_;
  static inline constexpr std::string_view kCclDomain = "oneCCL::API";
  static inline constexpr std::string_view kTrivialDomain = "trivial::API";
  static constexpr uint32_t kSleepTimeMs = 5;

  void SetUp() override {
    comms_vector_ = nullptr;
    comms_v2_vector_ = nullptr;
  }

  // Functions for PTI buffer management

  // Buffer completion callback. Also works for multi-threaded tests
  // Collects records with mutex protection, actual verification done in test body
  static void BufferCompletedMultiThreaded(unsigned char *buf, std::size_t buf_size,
                                           std::size_t valid_buf_size) {
    if (!buf || !valid_buf_size || !buf_size) {
      std::cerr << "Received empty buffer" << '\n';
      if (buf) {
        samples_utils::AlignedDealloc(buf);
      }
      return;
    }

    std::lock_guard<std::mutex> lock(buffer_mutex_);

    // Check comms_vector_ validity - use non-fatal ADD_FAILURE to avoid leak
    if (!comms_vector_ && !comms_v2_vector_) {
      ADD_FAILURE() << __FUNCTION__ << " CommsVector is null";
      samples_utils::AlignedDealloc(buf);
      return;
    }

    pti_view_record_base *ptr = nullptr;
    pti_result result = pti_result::PTI_SUCCESS;
    bool has_error = false;

    // Collect all records in the order they appear in the buffer
    while (pti_result::PTI_STATUS_END_OF_BUFFER !=
           (result = ptiViewGetNextRecord(buf, valid_buf_size, &ptr))) {
      if (result != pti_result::PTI_SUCCESS) {
        ADD_FAILURE() << "Error retrieving the next record: " << ptiResultTypeToString(result);
        has_error = true;
        break;
      }
      switch (ptr->_view_kind) {
        case pti_view_kind::PTI_VIEW_INVALID: {
          ADD_FAILURE() << __FUNCTION__ << " Received an invalid record";
          has_error = true;
          break;
        }
        case pti_view_kind::PTI_VIEW_COMMUNICATION: {
          if (comms_vector_) {
            comms_vector_->push_back(*reinterpret_cast<pti_view_record_comms *>(ptr));
          }
          if (comms_v2_vector_) {
            comms_v2_vector_->push_back(*reinterpret_cast<pti_view_record_comms_v2 *>(ptr));
          }
          break;
        }
        default: {
          ADD_FAILURE() << "Unexpected record type: " << std::hex << ptr->_view_kind;
          has_error = true;
          break;
        }
      }
      if (has_error) break;
    }

    // Always deallocate buffer, even on error
    samples_utils::AlignedDealloc(buf);
  }

  static void ProvideBuffer(unsigned char **buf, std::size_t *buf_size) {
    *buf = samples_utils::AlignedAlloc<unsigned char>(1000);
    if (!*buf) {
      std::cerr << "Unable to allocate buffer for PTI tracing " << '\n';
      std::abort();
    }
    *buf_size = 1000;
  }

  // Utility function to dump communication records vector
  [[maybe_unused]] static void DumpRecordsVector(
      const std::vector<pti_view_record_comms> &records) {
    std::cout << "\n=== Dumping local_records_vector (" << records.size() << " records) ===\n";
    for (size_t i = 0; i < records.size(); ++i) {
      const auto &rec = records[i];
      std::cout << "Record[" << i << "]:\n";
      std::cout << "  name: " << (rec._name ? rec._name : "NULL") << "\n";
      std::cout << "  start_timestamp: " << rec._start_timestamp << "\n";
      std::cout << "  end_timestamp: " << rec._end_timestamp << "\n";
      std::cout << "  process_id: " << rec._process_id << "\n";
      std::cout << "  thread_id: " << rec._thread_id << "\n";
      std::cout << "  send_size: " << rec._send_size << "\n";
      std::cout << "  recv_size: " << rec._recv_size << "\n";
      std::cout << "  communicator_id: " << rec._communicator_id << "\n";
    }
    std::cout << "=== End dump ===\n\n";
  }

  // Collection Start and Stop helpers to avoid repetition in test bodies

  inline void PtiProlog() {
    ASSERT_EQ(ptiViewSetCallbacks(IttTest::ProvideBuffer, IttTest::BufferCompletedMultiThreaded),
              pti_result::PTI_SUCCESS);

    ASSERT_EQ(ptiViewEnable(PTI_VIEW_COMMUNICATION), pti_result::PTI_SUCCESS);
  }

  inline void PtiEpilog() {
    ASSERT_PTI_SUCCESS(ptiViewDisable(PTI_VIEW_COMMUNICATION));
    ASSERT_PTI_SUCCESS(ptiFlushAllViews());
  }

  void RunPtiCollectorScenario(std::string_view task_name) {
    constexpr int kExpectedRecords = 1;
    std::vector<pti_view_record_comms> local_records_vector;
    comms_vector_ = &local_records_vector;

    PtiProlog();

    auto domain = __itt_domain_create(kCclDomain.data());
    auto task = __itt_string_handle_create(task_name.data());
    __itt_task_begin(domain, __itt_null, __itt_null, task);
    std::this_thread::sleep_for(std::chrono::milliseconds(kSleepTimeMs));
    __itt_task_end(domain);

    PtiEpilog();

    ASSERT_EQ(local_records_vector.size(), kExpectedRecords)
        << "Expected " << kExpectedRecords << " record, collected " << local_records_vector.size();
    ASSERT_STREQ(local_records_vector[0]._name, task_name.data());
    ASSERT_GT(local_records_vector[0]._end_timestamp, local_records_vector[0]._start_timestamp);
    ASSERT_EQ(local_records_vector[0]._process_id, utils::GetPid()) << "PID mismatch in ITT record";
    ASSERT_EQ(local_records_vector[0]._thread_id, utils::GetTid()) << "TID mismatch in ITT record";
  }

  void RunExternalTrivialCollectorScenario() {
    constexpr std::string_view task_name = "ExternalIttCollectorTask";
    constexpr std::string_view trivial_task_name = "TrivialCollectorTask";
    std::vector<pti_view_record_comms> local_records_vector;
    comms_vector_ = &local_records_vector;

    ASSERT_PTI_SUCCESS(
        ptiViewSetCallbacks(IttTest::ProvideBuffer, IttTest::BufferCompletedMultiThreaded));
    ASSERT_EQ(ptiViewEnable(PTI_VIEW_COMMUNICATION), pti_result::PTI_ERROR_COLLECTOR_UNAVAILABLE);

    auto domain = __itt_domain_create(kCclDomain.data());
    auto task = __itt_string_handle_create(task_name.data());
    auto trivial_domain = __itt_domain_create(kTrivialDomain.data());
    auto trivial_task = __itt_string_handle_create(trivial_task_name.data());

    __itt_task_begin(domain, __itt_null, __itt_null, task);
    std::this_thread::sleep_for(std::chrono::milliseconds(kSleepTimeMs));
    __itt_task_end(domain);

    __itt_task_begin(trivial_domain, __itt_null, __itt_null, trivial_task);
    std::this_thread::sleep_for(std::chrono::milliseconds(kSleepTimeMs));
    __itt_task_end(trivial_domain);

    ExpectTrivialCollectorTaskCounts(kCclDomain.data(), kTrivialDomain.data());

    PtiEpilog();

    EXPECT_TRUE(local_records_vector.empty())
        << "collected " << local_records_vector.size()
        << " oneCCL record(s) although INTEL_LIBITTNOTIFY64 was configured externally";
  }
};

TEST_F(IttTest, Task_Handlecreate_Begin_End) {
  RunPtiCollectorScenario("Task_Handlecreate_Begin_End");
}

// CTest configures INTEL_LIBITTNOTIFY64 before PTI initialization; otherwise
// the collector decision has already latched before GoogleTest main().
TEST_F(IttTest, PreconfiguredPtiCollectorEnablesPtiTracing) {
  if (::utils::GetEnv("PTI_TEST_EXPECT_PRECONFIGURED_PTI_COLLECTOR").empty()) {
    GTEST_SKIP() << "requires CTest to preconfigure INTEL_LIBITTNOTIFY64 with PTI";
  }

  RunPtiCollectorScenario("PreconfiguredPtiCollector");
}

TEST_F(IttTest, ExternalTrivialCollectorDisablesPtiTracing) {
  if (::utils::GetEnv("PTI_TEST_EXPECT_NO_ITT_COLLECTION").empty()) {
    GTEST_SKIP() << "requires ctest to configure INTEL_LIBITTNOTIFY64 externally";
  }

  RunExternalTrivialCollectorScenario();
}

TEST_F(IttTest, UnavailableCollectorRejectsCommunicationView) {
  if (::utils::GetEnv("PTI_TEST_EXPECT_UNAVAILABLE_ITT_COLLECTOR").empty()) {
    GTEST_SKIP() << "requires CTest to configure an unavailable ITT collector";
  }

  std::vector<pti_view_record_comms> local_records_vector;
  comms_vector_ = &local_records_vector;
  // The interface has already saved the load-time decision. Changing the
  // environment before loading the core must not replace that decision.
  const auto configured_collector = ::utils::GetEnv("INTEL_LIBITTNOTIFY64");
  const auto pti_collector = ::utils::GetEnv("PTI_TEST_PTI_VIEW_PATH");
  ASSERT_FALSE(pti_collector.empty());
  ::utils::SetEnv("INTEL_LIBITTNOTIFY64", pti_collector.c_str());
  ASSERT_PTI_SUCCESS(
      ptiViewSetCallbacks(IttTest::ProvideBuffer, IttTest::BufferCompletedMultiThreaded));
  EXPECT_EQ(ptiViewEnable(PTI_VIEW_COMMUNICATION), pti_result::PTI_ERROR_COLLECTOR_UNAVAILABLE);
  ::utils::SetEnv("INTEL_LIBITTNOTIFY64", configured_collector.c_str());

  // Failure to enable communication must not prevent other views from working.
  ASSERT_PTI_SUCCESS(ptiViewEnable(PTI_VIEW_EXTERNAL_CORRELATION));
  ASSERT_PTI_SUCCESS(ptiViewDisable(PTI_VIEW_EXTERNAL_CORRELATION));
  PtiEpilog();
  EXPECT_TRUE(local_records_vector.empty());
}

TEST_F(IttTest, IttCallsBeforeViewInitAndNonStandardDomain) {
  constexpr std::string_view some_domain1 = "someDomain1";
  constexpr std::string_view some_domain2 = "someDomain2";
  constexpr std::string_view task_name1 = "IttCallsBeforeViewInit_Task1";
  constexpr std::string_view task_name2 = "IttCallsAfterViewInit_Task2";
  constexpr std::string_view task_name3 = "IttCallsAfterViewInit_Task3";

  constexpr int kExpectedRecords = 2;  // Only two records should be generated for this test
  std::vector<pti_view_record_comms> local_records_vector;

  comms_vector_ = &local_records_vector;

  auto some_domain_handle1 = __itt_domain_create(some_domain1.data());
  // Purposely creating CCL domain before ptiViewEnable
  auto ccl_domain_handle = __itt_domain_create(kCclDomain.data());

  // This task will be handled by default itt implementation
  auto task2 = __itt_string_handle_create(task_name2.data());

  // Here ITT would call __itt_api_init - on the first task_begin
  __itt_task_begin(some_domain_handle1, __itt_null, __itt_null, task2);
  std::this_thread::sleep_for(std::chrono::milliseconds(kSleepTimeMs));
  __itt_task_end(some_domain_handle1);

  auto task1 = __itt_string_handle_create(task_name1.data());

  __itt_task_begin(ccl_domain_handle, __itt_null, __itt_null, task1);
  std::this_thread::sleep_for(std::chrono::milliseconds(kSleepTimeMs));
  __itt_task_end(ccl_domain_handle);

  // this domain doesn't satisfy Key invariant (see itt_adapter.cc)
  // but its tasks should not be captued by PTI anyway
  auto some_domain_handle2 = __itt_domain_create(some_domain2.data());

  PtiProlog();

  auto task3 = __itt_string_handle_create(task_name3.data());

  // Only these two tasks should be captured by PTI as they are in CCL domain
  __itt_task_begin(ccl_domain_handle, __itt_null, __itt_null, task2);
  std::this_thread::sleep_for(std::chrono::milliseconds(kSleepTimeMs));
  __itt_task_end(ccl_domain_handle);

  __itt_task_begin(ccl_domain_handle, __itt_null, __itt_null, task3);
  std::this_thread::sleep_for(std::chrono::milliseconds(kSleepTimeMs));
  __itt_task_end(ccl_domain_handle);

  // This task indeed should not appear in PTI records
  __itt_task_begin(some_domain_handle1, __itt_null, __itt_null, task3);
  std::this_thread::sleep_for(std::chrono::milliseconds(kSleepTimeMs));
  __itt_task_end(some_domain_handle1);

  __itt_task_begin(some_domain_handle2, __itt_null, __itt_null, task3);
  std::this_thread::sleep_for(std::chrono::milliseconds(kSleepTimeMs));
  __itt_task_end(some_domain_handle2);

  PtiEpilog();

  ASSERT_EQ(local_records_vector.size(), kExpectedRecords)
      << "Expected " << kExpectedRecords << " records, collected " << local_records_vector.size();
  EXPECT_STREQ(local_records_vector[0]._name, task_name2.data());
  EXPECT_GT(local_records_vector[0]._end_timestamp, local_records_vector[0]._start_timestamp);

  EXPECT_STREQ(local_records_vector[1]._name, task_name3.data());
  EXPECT_GT(local_records_vector[1]._end_timestamp, local_records_vector[1]._start_timestamp);
  // Validate PID/TID fields
  EXPECT_EQ(local_records_vector[0]._process_id, utils::GetPid()) << "PID mismatch in ITT record";
  EXPECT_EQ(local_records_vector[0]._thread_id, utils::GetTid()) << "TID mismatch in ITT record";
  EXPECT_EQ(local_records_vector[1]._process_id, utils::GetPid()) << "PID mismatch in ITT record";
  EXPECT_EQ(local_records_vector[1]._thread_id, utils::GetTid()) << "TID mismatch in ITT record";
}

TEST_F(IttTest, IttCallsBeforeViewInit_CclFirst) {
  constexpr std::string_view some_domain1 = "someDomain1";
  constexpr std::string_view task_name1 = "IttCallsBeforeViewInit_CclFirst_Task1";
  constexpr std::string_view task_name2 = "IttCallsAfterViewInit_Task2";
  constexpr std::string_view task_name3 = "IttCallsAfterViewInit_Task3";

  constexpr int kExpectedRecords = 1;  // Only one record should be generated for this test
  std::vector<pti_view_record_comms> local_records_vector;

  comms_vector_ = &local_records_vector;

  // Create CCL domain first, before any other domain
  auto ccl_domain_handle = __itt_domain_create(kCclDomain.data());

  auto task1 = __itt_string_handle_create(task_name1.data());

  // This task is on CCL domain but before ptiViewEnable, so it should NOT be captured
  __itt_task_begin(ccl_domain_handle, __itt_null, __itt_null, task1);
  std::this_thread::sleep_for(std::chrono::milliseconds(kSleepTimeMs));
  __itt_task_end(ccl_domain_handle);

  // Now create a stray domain after CCL domain
  auto some_domain_handle1 = __itt_domain_create(some_domain1.data());

  auto task2 = __itt_string_handle_create(task_name2.data());

  // This task will be handled by default itt implementation (stray domain, before view init)
  __itt_task_begin(some_domain_handle1, __itt_null, __itt_null, task2);
  std::this_thread::sleep_for(std::chrono::milliseconds(kSleepTimeMs));
  __itt_task_end(some_domain_handle1);

  PtiProlog();

  auto task3 = __itt_string_handle_create(task_name3.data());

  // Only this task should be captured by PTI as it is in CCL domain
  __itt_task_begin(ccl_domain_handle, __itt_null, __itt_null, task2);
  std::this_thread::sleep_for(std::chrono::milliseconds(kSleepTimeMs));
  __itt_task_end(ccl_domain_handle);

  // This task indeed should not appear in PTI records
  __itt_task_begin(some_domain_handle1, __itt_null, __itt_null, task3);
  std::this_thread::sleep_for(std::chrono::milliseconds(kSleepTimeMs));
  __itt_task_end(some_domain_handle1);

  PtiEpilog();

  ASSERT_EQ(local_records_vector.size(), kExpectedRecords)
      << "Expected " << kExpectedRecords << " records, collected " << local_records_vector.size();
  EXPECT_STREQ(local_records_vector[0]._name, task_name2.data());
  EXPECT_GT(local_records_vector[0]._end_timestamp, local_records_vector[0]._start_timestamp);

  // Validate PID/TID fields
  EXPECT_EQ(local_records_vector[0]._process_id, utils::GetPid()) << "PID mismatch in ITT record";
  EXPECT_EQ(local_records_vector[0]._thread_id, utils::GetTid()) << "TID mismatch in ITT record";
}

TEST_F(IttTest, IttCclDomainLateCall) {
  constexpr std::string_view some_domain1 = "someDomain1";
  constexpr std::string_view task_name_donotcapture1 = "IttCalls_Wrong_Domain_DoNotCapture1";
  constexpr std::string_view task_name_donotcapture2 = "IttCalls_Before_ViewInit_DoNotCapture2";
  constexpr std::string_view task_name_donotcapture3 = "IttCalls_Wrong_Domain_DoNotCapture3";
  constexpr std::string_view task_name_donotcapture4 = "IttCalls_After_ViewInit_DoNotCapture4";
  constexpr std::string_view task_name_donotcapture5 =
      "IttCalls_After_ViewInit_Wrong_Domain_DoNotCapture5";
  constexpr std::string_view task_name1 = "IttCallsAfterViewInit_Task1";
  constexpr std::string_view task_name2 = "IttCallsAfterViewInit_Task2";

  constexpr int kExpectedRecords = 2;  // Only two records should be generated for this test
  std::vector<pti_view_record_comms> local_records_vector;

  comms_vector_ = &local_records_vector;

  auto some_domain_handle1 = __itt_domain_create(some_domain1.data());
  auto ccl_domain_handle = __itt_domain_create(kCclDomain.data());

  // This task will be handled by default itt implementation
  auto task_donotcapture1 = __itt_string_handle_create(task_name_donotcapture1.data());

  //
  // Section 1
  // No records should be generated because this domain is not CCL domain.
  // The collector will be loaded by PtiViewEnable.
  //
  PtiProlog();

  __itt_task_begin(some_domain_handle1, __itt_null, __itt_null, task_donotcapture1);
  std::this_thread::sleep_for(std::chrono::milliseconds(kSleepTimeMs));
  __itt_task_end(some_domain_handle1);

  PtiEpilog();

  //
  // Section 2
  // Purposely calling 1st task of CCL domain outside of PTI COMMUNICATION collection
  // The collector is loaded but we are outside the capture zone, so this task should not be
  // captured.
  //
  auto task_donotcapture2 = __itt_string_handle_create(task_name_donotcapture2.data());

  __itt_task_begin(ccl_domain_handle, __itt_null, __itt_null, task_donotcapture2);
  std::this_thread::sleep_for(std::chrono::milliseconds(kSleepTimeMs));
  __itt_task_end(ccl_domain_handle);

  //
  // Section 3
  // Normal operation, store some records!
  //
  auto task1 = __itt_string_handle_create(task_name1.data());
  auto task2 = __itt_string_handle_create(task_name2.data());
  auto task_donotcapture3 = __itt_string_handle_create(task_name_donotcapture3.data());

  PtiProlog();

  // Only these two tasks should be captured by PTI as they are in CCL domain
  __itt_task_begin(ccl_domain_handle, __itt_null, __itt_null, task1);
  std::this_thread::sleep_for(std::chrono::milliseconds(kSleepTimeMs));
  __itt_task_end(ccl_domain_handle);

  __itt_task_begin(ccl_domain_handle, __itt_null, __itt_null, task2);
  std::this_thread::sleep_for(std::chrono::milliseconds(kSleepTimeMs));
  __itt_task_end(ccl_domain_handle);

  // This task indeed SHOULD NOT appear in PTI records, wrong domain.
  __itt_task_begin(some_domain_handle1, __itt_null, __itt_null, task_donotcapture3);
  std::this_thread::sleep_for(std::chrono::milliseconds(kSleepTimeMs));
  __itt_task_end(some_domain_handle1);

  PtiEpilog();

  //
  // Section 4
  //
  auto task_donotcapture4 = __itt_string_handle_create(task_name_donotcapture4.data());
  auto task_donotcapture5 = __itt_string_handle_create(task_name_donotcapture5.data());

  // Wrong domain and outside capture zone. Should not be captured.
  __itt_task_begin(some_domain_handle1, __itt_null, __itt_null, task_donotcapture4);
  std::this_thread::sleep_for(std::chrono::milliseconds(kSleepTimeMs));
  __itt_task_end(some_domain_handle1);

  // Outside capture zone. Should not be captured.
  __itt_task_begin(ccl_domain_handle, __itt_null, __itt_null, task_donotcapture5);
  std::this_thread::sleep_for(std::chrono::milliseconds(kSleepTimeMs));
  __itt_task_end(ccl_domain_handle);

  //
  // Validation
  //
  ASSERT_EQ(local_records_vector.size(), kExpectedRecords)
      << "Expected " << kExpectedRecords << " records, collected " << local_records_vector.size();

  EXPECT_STREQ(local_records_vector[0]._name, task_name1.data());
  EXPECT_GT(local_records_vector[0]._end_timestamp, local_records_vector[0]._start_timestamp);

  EXPECT_STREQ(local_records_vector[1]._name, task_name2.data());
  EXPECT_GT(local_records_vector[1]._end_timestamp, local_records_vector[1]._start_timestamp);
  // Validate PID/TID fields
  EXPECT_EQ(local_records_vector[0]._process_id, utils::GetPid()) << "PID mismatch in ITT record";
  EXPECT_EQ(local_records_vector[0]._thread_id, utils::GetTid()) << "TID mismatch in ITT record";
  EXPECT_EQ(local_records_vector[1]._process_id, utils::GetPid()) << "PID mismatch in ITT record";
  EXPECT_EQ(local_records_vector[1]._thread_id, utils::GetTid()) << "TID mismatch in ITT record";
}

TEST_F(IttTest, StrayDomain_Filtered) {
  constexpr std::string_view kTaskName = "StrayDomain_Task";
  constexpr int kExpectedRecords = 0;
  std::vector<pti_view_record_comms> local_records_vector;
  comms_vector_ = &local_records_vector;

  PtiProlog();

  auto stray_domain = __itt_domain_create("Stray Domain");
  auto task = __itt_string_handle_create(kTaskName.data());
  __itt_task_begin(stray_domain, __itt_null, __itt_null, task);
  std::this_thread::sleep_for(std::chrono::milliseconds(kSleepTimeMs));
  __itt_task_end(stray_domain);

  PtiEpilog();

  ASSERT_EQ(local_records_vector.size(), kExpectedRecords)
      << "Expected " << kExpectedRecords << " record, collected " << local_records_vector.size();
}

//
// Interesting fact of this test if you add breakpoints to gdb.
// The first call to __itt_domain_create will not be hit.
// The next two will.
//
TEST_F(IttTest, ThreeDomainsAdded) {
  constexpr std::string_view kTaskName = "StrayDomain_Task";
  constexpr int kExpectedRecords = 1;
  std::vector<pti_view_record_comms> local_records_vector;
  comms_vector_ = &local_records_vector;

  PtiProlog();

  auto ccl_domain = __itt_domain_create(kCclDomain.data());
  auto task_stray = __itt_string_handle_create(kTaskName.data());
  auto stray_domain1 = __itt_domain_create("Stray Domain1");
  __itt_task_begin(stray_domain1, __itt_null, __itt_null, task_stray);
  std::this_thread::sleep_for(std::chrono::milliseconds(kSleepTimeMs));
  __itt_task_end(stray_domain1);

  auto stray_domain2 = __itt_domain_create("Stray Domain2");
  __itt_task_begin(stray_domain2, __itt_null, __itt_null, task_stray);
  std::this_thread::sleep_for(std::chrono::milliseconds(kSleepTimeMs));
  __itt_task_end(stray_domain2);

  constexpr std::string_view task_name = "ThreeDomainsAdded";
  auto task = __itt_string_handle_create(task_name.data());

  __itt_task_begin(ccl_domain, __itt_null, __itt_null, task);
  std::this_thread::sleep_for(std::chrono::milliseconds(kSleepTimeMs));
  __itt_task_end(ccl_domain);

  PtiEpilog();

  ASSERT_EQ(local_records_vector.size(), kExpectedRecords)
      << "Expected " << kExpectedRecords << " record, collected " << local_records_vector.size();
  ASSERT_STREQ(local_records_vector[0]._name, task_name.data())
      << "Expected task name to be '" << task_name << "'";
}

//
// Test CCL domain when created first because it executes a different
// code path.
//
TEST_F(IttTest, ThreeDomainsAddedCclFirst) {
  constexpr std::string_view kTaskName = "CclFirst_Task";
  constexpr int kExpectedRecords = 1;
  std::vector<pti_view_record_comms> local_records_vector;
  comms_vector_ = &local_records_vector;

  PtiProlog();

  // Create CCL domain first
  auto ccl_domain = __itt_domain_create(kCclDomain.data());
  constexpr std::string_view ccl_task_name = "ThreeDomainsAddedCclFirst";
  auto ccl_task = __itt_string_handle_create(ccl_task_name.data());

  __itt_task_begin(ccl_domain, __itt_null, __itt_null, ccl_task);
  std::this_thread::sleep_for(std::chrono::milliseconds(kSleepTimeMs));
  __itt_task_end(ccl_domain);

  // Then create stray domains
  auto task_stray = __itt_string_handle_create(kTaskName.data());
  auto stray_domain1 = __itt_domain_create("Stray Domain1");
  __itt_task_begin(stray_domain1, __itt_null, __itt_null, task_stray);
  std::this_thread::sleep_for(std::chrono::milliseconds(kSleepTimeMs));
  __itt_task_end(stray_domain1);

  auto stray_domain2 = __itt_domain_create("Stray Domain2");
  __itt_task_begin(stray_domain2, __itt_null, __itt_null, task_stray);
  std::this_thread::sleep_for(std::chrono::milliseconds(kSleepTimeMs));
  __itt_task_end(stray_domain2);

  PtiEpilog();

  ASSERT_EQ(local_records_vector.size(), kExpectedRecords)
      << "Expected " << kExpectedRecords << " record, collected " << local_records_vector.size();
  ASSERT_STREQ(local_records_vector[0]._name, ccl_task_name.data())
      << "Expected task name to be '" << ccl_task_name << "'";
}

TEST_F(IttTest, StackedTasks) {
  constexpr std::string_view kTask1Name = "task1_should_finish_last";
  constexpr std::string_view kTask2Name = "task2_should_finish_first";
  constexpr int kExpectedRecords = 2;
  std::vector<pti_view_record_comms> local_records_vector;
  comms_vector_ = &local_records_vector;

  PtiProlog();

  auto domain = __itt_domain_create(kCclDomain.data());
  auto task1 = __itt_string_handle_create(kTask1Name.data());
  auto task2 = __itt_string_handle_create(kTask2Name.data());

  __itt_task_begin(domain, __itt_null, __itt_null, task1);
  __itt_task_begin(domain, __itt_null, __itt_null, task2);
  std::this_thread::sleep_for(std::chrono::milliseconds(kSleepTimeMs));
  __itt_task_end(domain);
  __itt_task_end(domain);

  PtiEpilog();

  ASSERT_EQ(local_records_vector.size(), kExpectedRecords)
      << "Expected " << kExpectedRecords << " records, collected " << local_records_vector.size();
  ASSERT_STREQ(local_records_vector[1]._name, kTask1Name.data());
  ASSERT_GT(local_records_vector[1]._end_timestamp, local_records_vector[0]._start_timestamp);
  ASSERT_STREQ(local_records_vector[0]._name, kTask2Name.data());
  ASSERT_GT(local_records_vector[0]._end_timestamp, local_records_vector[1]._start_timestamp);

  // Validate PID/TID fields - both records should have same PID/TID (same thread)
  uint32_t expected_pid = utils::GetPid();
  uint32_t expected_tid = utils::GetTid();
  for (const auto &rec : local_records_vector) {
    ASSERT_EQ(rec._process_id, expected_pid) << "PID mismatch in ITT record";
    ASSERT_EQ(rec._thread_id, expected_tid) << "TID mismatch in ITT record";
  }
}

TEST_F(IttTest, Task_Begin_Handlecreate_Addmetadata_End) {
  constexpr std::string_view kTaskName = "Task_Begin_Handlecreate_Addmetadata_End";
  uint64_t validate_metadata_expected_size = 0xdeadbeef;
  constexpr int kExpectedRecords = 1;
  std::vector<pti_view_record_comms> local_records_vector;
  comms_vector_ = &local_records_vector;

  PtiProlog();

  auto domain = __itt_domain_create(kCclDomain.data());
  auto task = __itt_string_handle_create(kTaskName.data());
  auto handle = __itt_string_handle_create("send_size");

  __itt_task_begin(domain, __itt_null, __itt_null, task);
  __itt_metadata_add(domain, __itt_null, handle, __itt_metadata_u64, 1,
                     &validate_metadata_expected_size);
  std::this_thread::sleep_for(std::chrono::milliseconds(kSleepTimeMs));
  __itt_task_end(domain);

  PtiEpilog();

  ASSERT_EQ(local_records_vector.size(), kExpectedRecords)
      << "Expected " << kExpectedRecords << " record, collected " << local_records_vector.size();
  ASSERT_STREQ(local_records_vector[0]._name, kTaskName.data());
  ASSERT_GT(local_records_vector[0]._end_timestamp, local_records_vector[0]._start_timestamp);
  ASSERT_EQ(local_records_vector[0]._send_size, validate_metadata_expected_size);

  // Validate PID/TID fields
  ASSERT_EQ(local_records_vector[0]._process_id, utils::GetPid()) << "PID mismatch in ITT record";
  ASSERT_EQ(local_records_vector[0]._thread_id, utils::GetTid()) << "TID mismatch in ITT record";
}

TEST_F(IttTest, Task_Metadata_MockedAllreduceV2) {
  std::vector<pti_view_record_comms_v2> records;
  comms_v2_vector_ = &records;
  PtiProlog();

  auto domain = __itt_domain_create(kCclDomain.data());
  auto task = __itt_string_handle_create("allreduce");
  struct Metadata {
    const char *key;
    uint64_t value;
  };
  for (uint64_t sequence : {1U, 2U}) {
    Metadata fields[] = {{"comm_id", 0x200},   {"parent_comm_id", 0x100}, {"rank", 2},
                         {"seq_id", sequence}, {"send_size", 4096},       {"recv_size", 4096}};
    __itt_task_begin(domain, __itt_null, __itt_null, task);
    for (auto &field : fields) {
      auto key = __itt_string_handle_create(field.key);
      __itt_metadata_add(domain, __itt_null, key, __itt_metadata_u64, 1, &field.value);
    }
    __itt_task_end(domain);
  }
  __itt_task_begin(domain, __itt_null, __itt_null, task);
  __itt_task_end(domain);
  PtiEpilog();

  ASSERT_EQ(records.size(), 3U);
  for (const auto &record : records) {
    EXPECT_EQ(record._view_kind._view_kind, PTI_VIEW_COMMUNICATION);
    EXPECT_STREQ(record._name, "allreduce");
    EXPECT_GT(record._end_timestamp, record._start_timestamp);
    EXPECT_EQ(record._process_id, utils::GetPid());
    EXPECT_EQ(record._thread_id, utils::GetTid());
  }
  for (std::size_t i = 0; i < 2; ++i) {
    const auto &record = records[i];
    EXPECT_EQ(record._communicator_id, 0x200U);
    EXPECT_EQ(record._parent_communicator_id, 0x100U);
    EXPECT_EQ(record._rank, 2U);
    EXPECT_EQ(record._sequence_number, i + 1);
    EXPECT_EQ(record._send_size, 4096U);
    EXPECT_EQ(record._recv_size, 4096U);
  }
  EXPECT_EQ(records.back()._parent_communicator_id, 0U);
  EXPECT_EQ(records.back()._rank, UINT64_MAX);
  EXPECT_EQ(records.back()._sequence_number, 0U);
}

TEST_F(IttTest, Task_Metadata_CapturesCommunicatorHierarchy) {
  constexpr std::string_view kOuterTaskName = "CommunicatorHierarchyOuter";
  constexpr std::string_view kInnerTaskName = "CommunicatorHierarchyInner";
  constexpr std::string_view kUnannotatedTaskName = "CommunicatorHierarchyUnannotated";
  constexpr uint64_t kSendSize = 0x2800000;
  constexpr uint64_t kRecvSize = 0x1400000;
  constexpr uint64_t kCommId = 0x91908c892bd02380;
  constexpr uint64_t kParentCommId = 0xfedcba9876543210;
  constexpr uint64_t kRank = 1;
  constexpr uint64_t kSequenceNumber = 0x123456789abcdef0;
  struct MetadataValue {
    const char *key;
    uint64_t outer_value;
    uint64_t inner_value;
  };
  MetadataValue metadata[] = {{"send_size", kSendSize, 0}, {"recv_size", kRecvSize, 0},
                              {"comm_id", kCommId, 0},     {"parent_comm_id", kParentCommId, 0},
                              {"rank", kRank, 0},          {"seq_id", kSequenceNumber, UINT64_MAX}};
  std::vector<pti_view_record_comms_v2> local_records_vector;
  std::vector<pti_view_record_comms> legacy_records_vector;
  comms_v2_vector_ = &local_records_vector;
  comms_vector_ = &legacy_records_vector;

  PtiProlog();

  auto domain = __itt_domain_create(kCclDomain.data());
  auto outer_task = __itt_string_handle_create(kOuterTaskName.data());
  auto inner_task = __itt_string_handle_create(kInnerTaskName.data());
  auto unannotated_task = __itt_string_handle_create(kUnannotatedTaskName.data());

  __itt_task_begin(domain, __itt_null, __itt_null, outer_task);
  for (auto &field : metadata) {
    auto key = __itt_string_handle_create(field.key);
    __itt_metadata_add(domain, __itt_null, key, __itt_metadata_u64, 1, &field.outer_value);
  }

  __itt_task_begin(domain, __itt_null, __itt_null, inner_task);
  for (auto &field : metadata) {
    auto key = __itt_string_handle_create(field.key);
    __itt_metadata_add(domain, __itt_null, key, __itt_metadata_u64, 1, &field.inner_value);
  }
  __itt_task_end(domain);
  __itt_task_end(domain);

  __itt_task_begin(domain, __itt_null, __itt_null, unannotated_task);
  __itt_task_end(domain);

  PtiEpilog();

  ASSERT_EQ(local_records_vector.size(), 3U);
  ASSERT_STREQ(local_records_vector[0]._name, kInnerTaskName.data());
  ASSERT_STREQ(local_records_vector[1]._name, kOuterTaskName.data());
  ASSERT_STREQ(local_records_vector[2]._name, kUnannotatedTaskName.data());

  ASSERT_EQ(legacy_records_vector.size(), local_records_vector.size());
  for (std::size_t record_index = 0; record_index < local_records_vector.size(); ++record_index) {
    const auto &legacy_record = legacy_records_vector[record_index];
    const auto &v2_record = local_records_vector[record_index];
    EXPECT_EQ(legacy_record._view_kind._view_kind, v2_record._view_kind._view_kind);
    EXPECT_EQ(legacy_record._start_timestamp, v2_record._start_timestamp);
    EXPECT_EQ(legacy_record._end_timestamp, v2_record._end_timestamp);
    EXPECT_EQ(legacy_record._process_id, v2_record._process_id);
    EXPECT_EQ(legacy_record._thread_id, v2_record._thread_id);
    EXPECT_EQ(legacy_record._send_size, v2_record._send_size);
    EXPECT_EQ(legacy_record._recv_size, v2_record._recv_size);
    EXPECT_EQ(legacy_record._communicator_id, v2_record._communicator_id);
    EXPECT_EQ(legacy_record._name, v2_record._name);
  }

  const auto &outer_record = local_records_vector[1];
  EXPECT_EQ(outer_record._send_size, kSendSize);
  EXPECT_EQ(outer_record._recv_size, kRecvSize);
  EXPECT_EQ(outer_record._communicator_id, kCommId);
  EXPECT_EQ(outer_record._parent_communicator_id, kParentCommId);
  EXPECT_EQ(outer_record._rank, kRank);
  EXPECT_EQ(outer_record._sequence_number, kSequenceNumber);

  for (const auto *record : {&local_records_vector[0], &local_records_vector[2]}) {
    EXPECT_EQ(record->_send_size, 0U);
    EXPECT_EQ(record->_recv_size, 0U);
    EXPECT_EQ(record->_communicator_id, 0U);
    EXPECT_EQ(record->_parent_communicator_id, 0U);
  }
  EXPECT_EQ(local_records_vector[0]._sequence_number, UINT64_MAX);
  EXPECT_EQ(local_records_vector[2]._sequence_number, 0U);
  EXPECT_EQ(local_records_vector[0]._rank, 0U);
  EXPECT_EQ(local_records_vector[2]._rank, UINT64_MAX);
}

TEST_F(IttTest, Task_Metadata_CapturesSequenceHandleBeforeEnable) {
  constexpr uint64_t kSequenceNumber = 0xfedcba9876543210;
  std::vector<pti_view_record_comms_v2> local_records_vector;
  comms_v2_vector_ = &local_records_vector;

  // Exercise an ITT handle that exists before the core collector is initialized.
  auto domain = __itt_domain_create(kCclDomain.data());
  auto seq_key = __itt_string_handle_create("seq_id");
  ASSERT_NE(seq_key, nullptr);

  PtiProlog();

  auto task = __itt_string_handle_create("SequenceHandleBeforeEnable");
  uint64_t sequence_number = kSequenceNumber;
  __itt_task_begin(domain, __itt_null, __itt_null, task);
  __itt_metadata_add(domain, __itt_null, seq_key, __itt_metadata_u64, 1, &sequence_number);
  __itt_task_end(domain);

  PtiEpilog();

  ASSERT_EQ(local_records_vector.size(), 1U);
  EXPECT_EQ(local_records_vector[0]._sequence_number, kSequenceNumber);
}

TEST_F(IttTest, Task_Metadata_PreservesSequenceIdsAcrossCommunicators) {
  struct ExpectedRecord {
    uint64_t communicator_id;
    uint64_t sequence_number;
  };
  ExpectedRecord expected[] = {
      {0x100, 1}, {0x200, 1}, {0x100, 2}, {0x200, UINT64_MAX}, {0x100, 0}, {0x200, 2},
  };
  std::vector<pti_view_record_comms_v2> local_records_vector;
  comms_v2_vector_ = &local_records_vector;

  PtiProlog();

  auto domain = __itt_domain_create(kCclDomain.data());
  auto other_domain = __itt_domain_create(kTrivialDomain.data());
  auto task = __itt_string_handle_create("SequenceIdsAcrossCommunicators");
  auto comm_key = __itt_string_handle_create("comm_id");
  auto seq_key = __itt_string_handle_create("seq_id");
  uint64_t stray_sequence_number = 0xdeadbeef;

  // Metadata outside a task must not leak into the next task.
  __itt_metadata_add(domain, __itt_null, seq_key, __itt_metadata_u64, 1, &stray_sequence_number);
  __itt_task_begin(domain, __itt_null, __itt_null, task);
  __itt_task_end(domain);

  for (auto &record : expected) {
    __itt_task_begin(domain, __itt_null, __itt_null, task);
    __itt_metadata_add(domain, __itt_null, comm_key, __itt_metadata_u64, 1,
                       &record.communicator_id);
    __itt_metadata_add(domain, __itt_null, seq_key, __itt_metadata_u64, 1, &record.sequence_number);
    // Another domain must not overwrite the active oneCCL task's sequence ID.
    __itt_metadata_add(other_domain, __itt_null, seq_key, __itt_metadata_u64, 1,
                       &stray_sequence_number);
    __itt_task_end(domain);
  }

  __itt_task_begin(domain, __itt_null, __itt_null, task);
  __itt_task_end(domain);

  PtiEpilog();

  ASSERT_EQ(local_records_vector.size(), std::size(expected) + 2);
  EXPECT_EQ(local_records_vector.front()._sequence_number, 0U);
  EXPECT_EQ(local_records_vector.back()._sequence_number, 0U);
  for (std::size_t i = 0; i < std::size(expected); ++i) {
    SCOPED_TRACE(i);
    EXPECT_EQ(local_records_vector[i + 1]._communicator_id, expected[i].communicator_id);
    EXPECT_EQ(local_records_vector[i + 1]._sequence_number, expected[i].sequence_number);
  }
}

TEST_F(IttTest, Task_Metadata_IgnoresInvalidCommunicatorValues) {
  constexpr std::string_view kTaskName = "InvalidCommunicatorMetadata";
  constexpr uint64_t kValidSequenceNumber = 0x123456789abcdef0;
  uint64_t values[] = {1, 2};
  std::vector<pti_view_record_comms_v2> local_records_vector;
  comms_v2_vector_ = &local_records_vector;

  PtiProlog();

  auto domain = __itt_domain_create(kCclDomain.data());
  auto task = __itt_string_handle_create(kTaskName.data());
  auto parent_key = __itt_string_handle_create("parent_comm_id");
  auto rank_key = __itt_string_handle_create("rank");
  auto seq_key = __itt_string_handle_create("seq_id");
  auto unknown_key = __itt_string_handle_create("unknown_metadata");

  for (uint64_t sequence_number : {uint64_t{0}, kValidSequenceNumber}) {
    __itt_task_begin(domain, __itt_null, __itt_null, task);
    if (sequence_number != 0) {
      __itt_metadata_add(domain, __itt_null, seq_key, __itt_metadata_u64, 1, &sequence_number);
    }
    __itt_metadata_add(domain, __itt_null, parent_key, __itt_metadata_u32, 1, values);
    __itt_metadata_add(domain, __itt_null, rank_key, __itt_metadata_u64, 2, values);
    __itt_metadata_add(domain, __itt_null, seq_key, __itt_metadata_u32, 1, values);
    __itt_metadata_add(domain, __itt_null, seq_key, __itt_metadata_s64, 1, values);
    __itt_metadata_add(domain, __itt_null, seq_key, __itt_metadata_u64, 0, values);
    __itt_metadata_add(domain, __itt_null, seq_key, __itt_metadata_u64, 2, values);
    __itt_metadata_add(domain, __itt_null, seq_key, __itt_metadata_u64, 1, nullptr);
    __itt_metadata_add(domain, __itt_null, parent_key, __itt_metadata_u64, 1, nullptr);
    __itt_metadata_add(domain, __itt_null, nullptr, __itt_metadata_u64, 1, values);
    __itt_metadata_add(domain, __itt_null, unknown_key, __itt_metadata_u64, 1, values);
    __itt_task_end(domain);
  }

  PtiEpilog();

  ASSERT_EQ(local_records_vector.size(), 2U);
  for (const auto &record : local_records_vector) {
    EXPECT_EQ(record._send_size, 0U);
    EXPECT_EQ(record._recv_size, 0U);
    EXPECT_EQ(record._communicator_id, 0U);
    EXPECT_EQ(record._parent_communicator_id, 0U);
    EXPECT_EQ(record._rank, UINT64_MAX);
  }
  EXPECT_EQ(local_records_vector[0]._sequence_number, 0U);
  EXPECT_EQ(local_records_vector[1]._sequence_number, kValidSequenceNumber);
}

TEST_F(IttTest, EnableDisableTrace) {
  constexpr std::string_view kTaskName = "EnableDisableTrace";
  constexpr int kExpectedRecords = 1;  // Only the first task should be recorded
  std::vector<pti_view_record_comms> local_records_vector;

  comms_vector_ = &local_records_vector;

  PtiProlog();

  auto domain = __itt_domain_create(kCclDomain.data());
  auto task = __itt_string_handle_create(kTaskName.data());
  __itt_task_begin(domain, __itt_null, __itt_null, task);
  __itt_task_end(domain);

  // Split Epilog into 2 parts: 1st - disabling
  ASSERT_PTI_SUCCESS(ptiViewDisable(PTI_VIEW_COMMUNICATION));

  // Generate ITT traffic that SHOULD NOT BE RECORDED, but
  // for the __itt_string_handle that was created.
  auto no_more_itt_ops = __itt_string_handle_create("there_should_be_no_further_itt_ops");
  __itt_task_begin(domain, __itt_null, __itt_null, no_more_itt_ops);
  __itt_task_end(domain);

  // Split Epilog into 2 parts: 2nd - flushing records
  ASSERT_PTI_SUCCESS(ptiFlushAllViews());

  ASSERT_EQ(local_records_vector.size(), kExpectedRecords)
      << "Expected " << kExpectedRecords << " records, collected " << local_records_vector.size();
  ASSERT_STREQ(local_records_vector[0]._name, kTaskName.data())
      << "Expected task name to be '" << kTaskName << "'";

  // Validate PID/TID fields for the one recorded task
  ASSERT_EQ(local_records_vector[0]._process_id, utils::GetPid()) << "PID mismatch in ITT record";
  ASSERT_EQ(local_records_vector[0]._thread_id, utils::GetTid()) << "TID mismatch in ITT record";
}

TEST_F(IttTest, EnableDisableEnable) {
  constexpr std::string_view kFirstTaskName = "Task_First_Record";
  constexpr std::string_view kSecondTaskName = "Task_Second_Drop";
  constexpr std::string_view kThirdTaskName = "Task_Third_Record";
  constexpr int kExpectedRecords = 2;
  std::vector<pti_view_record_comms> local_records_vector;

  comms_vector_ = &local_records_vector;

  PtiProlog();

  auto domain = __itt_domain_create(kCclDomain.data());

  // First task to be recorded
  auto task1 = __itt_string_handle_create(kFirstTaskName.data());
  __itt_task_begin(domain, __itt_null, __itt_null, task1);
  __itt_task_end(domain);

  ASSERT_PTI_SUCCESS(ptiViewDisable(PTI_VIEW_COMMUNICATION));

  // Second task to be dropped
  auto task2 = __itt_string_handle_create(kSecondTaskName.data());
  __itt_task_begin(domain, __itt_null, __itt_null, task2);
  __itt_task_end(domain);

  ASSERT_PTI_SUCCESS(ptiViewEnable(PTI_VIEW_COMMUNICATION));

  // Third task to be recorded
  auto task3 = __itt_string_handle_create(kThirdTaskName.data());
  __itt_task_begin(domain, __itt_null, __itt_null, task3);
  __itt_task_end(domain);

  PtiEpilog();

  ASSERT_EQ(local_records_vector.size(), kExpectedRecords)
      << "Expected " << kExpectedRecords << " records, collected " << local_records_vector.size();

  // Verify specific task names are recorded in correct order
  ASSERT_STREQ(local_records_vector[0]._name, kFirstTaskName.data())
      << "First record should be " << kFirstTaskName.data();
  ASSERT_STREQ(local_records_vector[1]._name, kThirdTaskName.data())
      << "Second record should be " << kThirdTaskName.data();
}

TEST_F(IttTest, StackPurgeOnDisable) {
  constexpr std::string_view kTask1Name = "IncompleteTask1";
  constexpr std::string_view kTask2Name = "IncompleteTask2";
  std::vector<pti_view_record_comms> local_records_vector;

  comms_vector_ = &local_records_vector;

  PtiProlog();

  auto domain = __itt_domain_create(kCclDomain.data());
  auto task1 = __itt_string_handle_create(kTask1Name.data());
  auto task2 = __itt_string_handle_create(kTask2Name.data());

  __itt_task_begin(domain, __itt_null, __itt_null, task1);
  __itt_task_begin(domain, __itt_null, __itt_null, task2);

  ASSERT_PTI_SUCCESS(ptiViewDisable(PTI_VIEW_COMMUNICATION));

  __itt_task_end(domain);
  __itt_task_end(domain);

  ASSERT_PTI_SUCCESS(ptiViewEnable(PTI_VIEW_COMMUNICATION));

  constexpr std::string_view kValidTaskName = "ValidTaskAfterPurge";
  auto valid_task = __itt_string_handle_create(kValidTaskName.data());
  __itt_task_begin(domain, __itt_null, __itt_null, valid_task);
  __itt_task_end(domain);

  PtiEpilog();

  ASSERT_EQ(local_records_vector.size(), 1)
      << "Expected 1 record after stack purge, collected " << local_records_vector.size();

  ASSERT_STREQ(local_records_vector[0]._name, kValidTaskName.data())
      << "Should only record the task created after stack purge";

  ASSERT_EQ(local_records_vector[0]._process_id, utils::GetPid()) << "PID mismatch in ITT record";
  ASSERT_EQ(local_records_vector[0]._thread_id, utils::GetTid()) << "TID mismatch in ITT record";
}

TEST_F(IttTest, MultiThreaded_PidTid_Validation) {
  constexpr int kNumThreads = 4;
  constexpr int kTasksPerThread = 2;
  constexpr int kExpectedRecords = kNumThreads * kTasksPerThread;

  constexpr uint64_t kSequenceBase = uint64_t{1} << 40;
  std::vector<pti_view_record_comms_v2> local_records_vector;
  local_records_vector.reserve(kExpectedRecords);
  comms_v2_vector_ = &local_records_vector;

  PtiProlog();

  auto domain = __itt_domain_create(kCclDomain.data());
  auto seq_key = __itt_string_handle_create("seq_id");
  std::vector<std::thread> threads;
  std::vector<uint32_t> thread_ids(kNumThreads);
  std::atomic<int> ready_threads{0};

  // Launch multiple threads
  for (int i = 0; i < kNumThreads; ++i) {
    threads.emplace_back([&, i]() {
      thread_ids[i] = utils::GetTid();  // Capture actual TID
      ++ready_threads;
      while (ready_threads.load() != kNumThreads) {
        std::this_thread::yield();
      }

      for (int j = 0; j < kTasksPerThread; ++j) {
        std::string task_name = "thread_" + std::to_string(i) + "_task_" + std::to_string(j);
        auto task = __itt_string_handle_create(task_name.c_str());
        __itt_task_begin(domain, __itt_null, __itt_null, task);
        uint64_t sequence_number = kSequenceBase + i * kTasksPerThread + j;
        __itt_metadata_add(domain, __itt_null, seq_key, __itt_metadata_u64, 1, &sequence_number);
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        __itt_task_end(domain);
      }
    });
  }

  // Join all threads with joinability check
  for (auto &t : threads) {
    if (t.joinable()) {
      t.join();
    }
  }

  PtiEpilog();

  // Verify we collected the expected number of records
  ASSERT_EQ(local_records_vector.size(), kExpectedRecords)
      << "Expected " << kExpectedRecords << " records, collected " << local_records_vector.size();

  // Validate: All records should have same PID but different TIDs
  uint32_t expected_pid = utils::GetPid();
  std::set<uint32_t> observed_tids;

  for (const auto &rec : local_records_vector) {
    ASSERT_EQ(rec._process_id, expected_pid) << "All records should have same PID";
    ASSERT_GT(rec._thread_id, 0) << "TID should be non-zero";
    observed_tids.insert(rec._thread_id);
  }

  // Should observe multiple different thread IDs
  ASSERT_GE(observed_tids.size(), kNumThreads)
      << "Should observe at least " << kNumThreads << " different TIDs, observed "
      << observed_tids.size();

  // Verify captured TIDs match recorded TIDs
  for (int i = 0; i < kNumThreads; ++i) {
    uint32_t tid = thread_ids[i];
    ASSERT_TRUE(observed_tids.find(tid) != observed_tids.end())
        << "Expected TID " << tid << " not found in records";
    std::vector<uint64_t> sequence_numbers;
    for (const auto &record : local_records_vector) {
      if (record._thread_id == tid) sequence_numbers.push_back(record._sequence_number);
    }
    uint64_t first_sequence = kSequenceBase + i * kTasksPerThread;
    EXPECT_THAT(sequence_numbers,
                ::testing::UnorderedElementsAre(first_sequence, first_sequence + 1));
  }
}

TEST_F(IttTest, PidTid_Consistency_ThreadLocal) {
  constexpr std::string_view kTaskName = "consistency_check";
  constexpr int kIterations = 100;
  std::vector<pti_view_record_comms> local_records_vector;
  local_records_vector.reserve(kIterations);
  comms_vector_ = &local_records_vector;

  PtiProlog();

  auto domain = __itt_domain_create(kCclDomain.data());
  auto task = __itt_string_handle_create(kTaskName.data());

  // Generate many ITT tasks in same thread
  for (int i = 0; i < kIterations; ++i) {
    __itt_task_begin(domain, __itt_null, __itt_null, task);
    __itt_task_end(domain);
  }

  PtiEpilog();

  // Verify we collected all expected records
  ASSERT_EQ(local_records_vector.size(), kIterations)
      << "Expected " << kIterations << " records, collected " << local_records_vector.size();

  // All records from same thread should have identical PID/TID
  uint32_t expected_pid = local_records_vector[0]._process_id;
  uint32_t expected_tid = local_records_vector[0]._thread_id;

  for (int i = 1; i < kIterations; ++i) {
    ASSERT_EQ(local_records_vector[i]._process_id, expected_pid)
        << "PID changed unexpectedly at iteration " << i;
    ASSERT_EQ(local_records_vector[i]._thread_id, expected_tid)
        << "TID changed unexpectedly at iteration " << i;
  }

  // Validate against system calls
  ASSERT_EQ(expected_pid, utils::GetPid()) << "Cached PID doesn't match current PID";
  ASSERT_EQ(expected_tid, utils::GetTid()) << "Cached TID doesn't match current TID";
}
