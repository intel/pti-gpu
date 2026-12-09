//==============================================================
// Copyright © Intel Corporation
// SPDX-License-Identifier: MIT
// =============================================================
// Based on Vector Add example from OneAPI samples
//==============================================================
#include <fmt/format.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <iostream>
#include <string>
#include <sycl/ext/oneapi/backend/level_zero.hpp>
#include <sycl/sycl.hpp>
#include <vector>

#include "pti/pti_view.h"
#include "samples_utils.h"
#include "utils.h"
#include "utils/sycl_config_info.h"
#include "utils/test_helpers.h"
#include "utils/ze_utils.h"

#define A_VALUE 0.128f
#define B_VALUE 0.256f
#define MAX_EPS 1.0e-4f

namespace {

struct ClassTestData {
  bool event_host_synch_rec_present = false;
  bool ze_kernel_rec_present = false;
  bool ur_event_wait_rec_present = false;
  bool ur_mem_write_rec_present = false;
  bool ur_mem_read_rec_present = false;
  bool ur_kernel_rec_present = false;
  bool zecall_present = false;
  bool zecall_command_list_append_memory_copy_present = false;
  bool zecall_command_list_append_memory_fill_present = false;
  bool zecall_command_list_append_launch_kernel_present = false;
  bool zecall_command_queue_execute_command_lists_present = false;
  bool zecall_host_synch_class_rec_present = false;
  uint64_t zecall_count = 0;
  bool urcall_present = false;
  uint64_t urcall_count = 0;
  std::array<uint8_t, PTI_MAX_DEVICE_UUID_SIZE> device_uuid_test = {};
  pti_backend_queue_t queue_test = nullptr;

  static ClassTestData& Get() {
    static ClassTestData instance{};
    return instance;
  }

  void Reset() {
    event_host_synch_rec_present = false;
    ze_kernel_rec_present = false;
    ur_event_wait_rec_present = false;
    ur_mem_write_rec_present = false;
    ur_mem_read_rec_present = false;
    ur_kernel_rec_present = false;
    zecall_present = false;
    zecall_count = 0;
    urcall_present = false;
    urcall_count = 0;
    zecall_command_list_append_memory_copy_present = false;
    zecall_command_list_append_memory_fill_present = false;
    zecall_command_list_append_launch_kernel_present = false;
    zecall_command_queue_execute_command_lists_present = false;
    zecall_host_synch_class_rec_present = false;
    std::fill_n(device_uuid_test.begin(), device_uuid_test.size(), 0);
    queue_test = nullptr;
  }

 private:
  ClassTestData() = default;
  ~ClassTestData() = default;
};

float Check(const std::vector<float>& a, float value) {
  PTI_ASSERT(value > MAX_EPS);

  float eps = 0.0f;
  for (size_t i = 0; i < a.size(); ++i) {
    eps += std::fabs((a[i] - value) / value);
  }

  return eps / a.size();
}

void GEMM(const float* a, const float* b, float* c, unsigned size, sycl::id<2> id) {
  int i = id.get(0);
  int j = id.get(1);
  float sum = 0.0f;
  for (unsigned k = 0; k < size; ++k) {
    sum += a[i * size + k] * b[k * size + j];
  }
  c[i * size + j] = sum;
}

float RunAndCheck(sycl::queue queue, const std::vector<float>& a, const std::vector<float>& b,
                  std::vector<float>& c, unsigned size, float expected_result) {
  PTI_ASSERT(size > 0);
  PTI_ASSERT(a.size() == size * size);
  PTI_ASSERT(b.size() == size * size);
  PTI_ASSERT(c.size() == size * size);

  try {
    sycl::buffer<float, 1> a_buf(a.data(), a.size());
    sycl::buffer<float, 1> b_buf(b.data(), b.size());
    sycl::buffer<float, 1> c_buf(c.data(), c.size());

    sycl::event event = queue.submit([&](sycl::handler& cgh) {
      auto a_acc = a_buf.get_access<sycl::access::mode::read>(cgh);
      auto b_acc = b_buf.get_access<sycl::access::mode::read>(cgh);
      auto c_acc = c_buf.get_access<sycl::access::mode::write>(cgh);

      cgh.parallel_for<class __GEMM>(sycl::range<2>(size, size), [=](sycl::id<2> id) {
        auto a_acc_ptr = a_acc.get_multi_ptr<sycl::access::decorated::no>();
        auto b_acc_ptr = b_acc.get_multi_ptr<sycl::access::decorated::no>();
        auto c_acc_ptr = c_acc.get_multi_ptr<sycl::access::decorated::no>();
        GEMM(a_acc_ptr.get(), b_acc_ptr.get(), c_acc_ptr.get(), size, id);
      });
    });
    queue.wait_and_throw();
  } catch (const sycl::exception& e) {
    std::cerr << "[ERROR] " << e.what() << std::endl;
  }

  return Check(c, expected_result);
}

void Compute(sycl::queue queue, const std::vector<float>& a, const std::vector<float>& b,
             std::vector<float>& c, unsigned size, unsigned repeat_count, float expected_result) {
  for (unsigned i = 0; i < repeat_count; ++i) {
    [[maybe_unused]] volatile float eps = RunAndCheck(queue, a, b, c, size, expected_result);
  }
}
}  // namespace

class ClassApiFixtureTest : public ::testing::TestWithParam<std::tuple<bool, bool, bool>> {
 protected:
  void SetUp() override {  // Called right after constructor before each test
    ClassTestData::Get().Reset();
    try {
      dev_ = sycl::device(sycl::gpu_selector_v);
      auto* device_l0_test = sycl::get_native<sycl::backend::ext_oneapi_level_zero>(dev_);
      if (device_l0_test) {
        ASSERT_TRUE(
            utils::ze::GetDeviceUuid(device_l0_test, ClassTestData::Get().device_uuid_test.data()));
        samples_utils::PrintUuid(ClassTestData::Get().device_uuid_test.data(),
                                 "Test Device UUID: ");
      } else {
        FAIL() << "PTI doesn't support this backend yet. Backend is not Level Zero";
      }

    } catch (const sycl::exception& e) {
      FAIL() << "Unable to select valid device to run tests on. Check your hardware, driver "
                "install, or system configuration.";
    }
  }

  void TearDown() override {
    // Called right before destructor after each test
  }

  static void BufferRequested(unsigned char** buf, size_t* buf_size) {
    *buf_size = pti::test::utils::SizeOfLargestViewRecord();
    void* ptr = ::operator new(*buf_size);
    ptr = std::align(8, sizeof(unsigned char), ptr, *buf_size);
    *buf = static_cast<unsigned char*>(ptr);
    if (!*buf) {
      std::abort();
    }
  }

  static void BufferCompleted(unsigned char* buf, size_t buf_size, size_t used_bytes) {
    if (!buf || !used_bytes || !buf_size) {
      std::cerr << "Received empty buffer" << '\n';
      ::operator delete(buf);
      return;
    }

    pti_view_record_base* ptr = nullptr;
    while (true) {
      auto buf_status = ptiViewGetNextRecord(buf, used_bytes, &ptr);
      if (buf_status == pti_result::PTI_STATUS_END_OF_BUFFER) {
        break;
      }
      if (buf_status != pti_result::PTI_SUCCESS) {
        std::cerr << "Found Error Parsing Records from PTI" << '\n';
        break;
      }
      switch (ptr->_view_kind) {
        case pti_view_kind::PTI_VIEW_INVALID: {
          std::cout << "Found Invalid Record" << '\n';
          break;
        }
        case pti_view_kind::PTI_VIEW_EXTERNAL_CORRELATION: {
          break;
        }
        case pti_view_kind::PTI_VIEW_COLLECTION_OVERHEAD: {
          break;
        }
        case pti_view_kind::PTI_VIEW_DEVICE_GPU_MEM_COPY: {
          break;
        }
        case pti_view_kind::PTI_VIEW_DEVICE_GPU_MEM_FILL: {
          break;
        }
        case pti_view_kind::PTI_VIEW_DRIVER_API: {
          auto* rec = reinterpret_cast<pti_view_record_api*>(ptr);
          if (rec->_api_group != pti_api_group_id::PTI_API_GROUP_LEVELZERO) {
            std::cerr << "Unexpected API group in PTI_VIEW_DRIVER_API: "
                         "expected PTI_API_GROUP_LEVELZERO, got "
                      << rec->_api_group << '\n';
          }
          ClassTestData::Get().zecall_present = true;
          ClassTestData::Get().zecall_count++;
          const char* api_name = nullptr;
          auto status = ptiViewGetApiIdName(rec->_api_group, rec->_api_id, &api_name);
          PTI_ASSERT(status == PTI_SUCCESS);
          std::string function_name(api_name);
          if ((function_name.find("zeEventHostSynchronize") != std::string::npos)) {
            ClassTestData::Get().event_host_synch_rec_present = true;
          }
          if ((function_name.find("zeCommandListAppendMemoryCopy") != std::string::npos)) {
            ClassTestData::Get().zecall_command_list_append_memory_copy_present = true;
          }
          if ((function_name.find("zeCommandListAppendMemoryFill") != std::string::npos)) {
            ClassTestData::Get().zecall_command_list_append_memory_fill_present = true;
          }
          if ((function_name.find("zeCommandListAppendLaunchKernel") != std::string::npos)) {
            ClassTestData::Get().zecall_command_list_append_launch_kernel_present = true;
          }
          if ((function_name.find("zeCommandQueueExecuteCommandLists") != std::string::npos)) {
            ClassTestData::Get().zecall_command_queue_execute_command_lists_present = true;
          }
          // Any member of kPtiClassLzHostSynchOpApis. Which one an in-order queue waits on varies
          // by runtime, so all of them count.
          if ((function_name.find("zeEventHostSynchronize") != std::string::npos) ||
              (function_name.find("zeFenceHostSynchronize") != std::string::npos) ||
              (function_name.find("zeCommandQueueSynchronize") != std::string::npos) ||
              (function_name.find("zeCommandListHostSynchronize") != std::string::npos) ||
              (function_name.find("zeDeviceSynchronize") != std::string::npos)) {
            ClassTestData::Get().zecall_host_synch_class_rec_present = true;
          }
          break;
        }
        case pti_view_kind::PTI_VIEW_RUNTIME_API: {
          auto* rec = reinterpret_cast<pti_view_record_api*>(ptr);
          if (rec->_api_group != pti_api_group_id::PTI_API_GROUP_SYCL) {
            std::cerr << "Unexpected API group in PTI_VIEW_RUNTIME_API: "
                      << "expected PTI_API_GROUP_SYCL, got " << rec->_api_group << '\n';
          }
          ClassTestData::Get().urcall_present = true;
          ClassTestData::Get().urcall_count++;
          const char* api_name = nullptr;
          auto status = ptiViewGetApiIdName(rec->_api_group, rec->_api_id, &api_name);
          PTI_ASSERT(status == PTI_SUCCESS);
          std::string function_name(api_name);
          if ((function_name.find("urEventWait") != std::string::npos)) {
            ClassTestData::Get().ur_event_wait_rec_present = true;
          }
          if ((function_name.find("urEnqueueMemBufferWrite") != std::string::npos)) {
            ClassTestData::Get().ur_mem_write_rec_present = true;
          }
          if ((function_name.find("urEnqueueKernelLaunch") != std::string::npos)) {
            ClassTestData::Get().ur_kernel_rec_present = true;
          }
          if ((function_name.find("urEnqueueMemBufferRead") != std::string::npos)) {
            ClassTestData::Get().ur_mem_read_rec_present = true;
          }
          break;
        }
        case pti_view_kind::PTI_VIEW_DEVICE_GPU_KERNEL: {
          ClassTestData::Get().ze_kernel_rec_present = true;
          break;
        }
        default: {
          std::cerr << "This shouldn't happen" << '\n';
          break;
        }
      }
    }
    ::operator delete(buf);
  }

  // Non-immediate is a hint only: the adapter may ignore it, so callers must confirm what they got.
  void RunGemmNoTrace(bool use_immediate_command_list = true) {
    sycl::property_list prop =
        use_immediate_command_list
            ? sycl::property_list{sycl::property::queue::in_order(),
                                  sycl::property::queue::enable_profiling(),
                                  sycl::ext::intel::property::queue::immediate_command_list()}
            : sycl::property_list{sycl::property::queue::in_order(),
                                  sycl::property::queue::enable_profiling(),
                                  sycl::ext::intel::property::queue::no_immediate_command_list()};

    sycl::queue queue(dev_, sycl::async_handler{}, prop);

    auto sycl_context = queue.get_context();

    std::cout << "DPC++ Matrix Multiplication (matrix size: " << size_ << " x " << size_
              << ", repeats " << repeat_count_ << " times)" << std::endl;
    std::cout << "Target device: "
              << queue.get_info<sycl::info::queue::device>().get_info<sycl::info::device::name>()
              << std::endl;

    ClassTestData::Get().queue_test = pti::test::utils::GetLevelZeroBackendQueue(queue);
    if (ClassTestData::Get().queue_test == nullptr) {
      FAIL() << "Underlying level zero queue handle could not be obtained.";
    }
    std::cout << " == Native Queue reported by Sycl: " << ClassTestData::Get().queue_test
              << std::endl;

    std::vector<float> a(size_ * size_, A_VALUE);
    std::vector<float> b(size_ * size_, B_VALUE);
    std::vector<float> c(size_ * size_, 0.0f);

    auto start = std::chrono::steady_clock::now();
    float expected_result = A_VALUE * B_VALUE * size_;
    Compute(std::move(queue), a, b, c, size_, repeat_count_, expected_result);
    auto end = std::chrono::steady_clock::now();
    std::chrono::duration<float> time = end - start;

    std::cout << "Total execution time: " << time.count() << " sec" << std::endl;
  }

  // Class members commonly used by all tests in the test suite for ClassApiFixtureTest
  sycl::device dev_;
  unsigned size_ = 1024;
  unsigned repeat_count_ = 1;
};

void EnableIndividualApis(bool is_for_driver, pti_api_group_id pti_group) {
  // Depending on GPU device/UR/L0 - one or more of these APIs will be present
  if (is_for_driver) {
    PTI_CHECK_SUCCESS(ptiViewEnableDriverApi(
        1, pti_group, pti_api_id_driver_levelzero::zeCommandListAppendLaunchKernel_id));
    PTI_CHECK_SUCCESS(ptiViewEnableDriverApi(
        1, pti_group,
        pti_api_id_driver_levelzero::zeCommandListAppendLaunchKernelWithParameters_id));
    PTI_CHECK_SUCCESS(ptiViewEnableDriverApi(
        1, pti_group,
        pti_api_id_driver_levelzero::zeCommandListAppendLaunchKernelWithArguments_id));
  } else {
    PTI_CHECK_SUCCESS(
        ptiViewEnableRuntimeApi(1, pti_group, pti_api_id_runtime_sycl::urEnqueueKernelLaunch_id));
    PTI_CHECK_SUCCESS(ptiViewEnableRuntimeApi(
        1, pti_group, pti_api_id_runtime_sycl::urEnqueueKernelLaunchWithArgsExp_id));
  }
}

void DisableSyclOpsClassApis(bool useAllGroups = true) {
  if (useAllGroups) {
    PTI_CHECK_SUCCESS(ptiViewEnableRuntimeApiClass(
        0, pti_api_class::PTI_API_CLASS_GPU_OPERATION_CORE, pti_api_group_id::PTI_API_GROUP_ALL));
  } else {
    PTI_CHECK_SUCCESS(ptiViewEnableRuntimeApiClass(
        0, pti_api_class::PTI_API_CLASS_GPU_OPERATION_CORE, pti_api_group_id::PTI_API_GROUP_SYCL));
  }
}

void EnableClassApis(bool is_for_driver, pti_api_class pti_class, pti_api_group_id pti_group) {
  if (is_for_driver) {
    PTI_CHECK_SUCCESS(ptiViewEnableDriverApiClass(1, pti_class, pti_group));
  } else {
    PTI_CHECK_SUCCESS(ptiViewEnableRuntimeApiClass(1, pti_class, pti_group));
  }
}

TEST_F(ClassApiFixtureTest, EnableGPUCoreApisViaClassForLevelZero) {
  EXPECT_EQ(ptiViewSetCallbacks(BufferRequested, BufferCompleted), pti_result::PTI_SUCCESS);
  ASSERT_EQ(ptiViewEnable(PTI_VIEW_DRIVER_API), pti_result::PTI_SUCCESS);
  EnableClassApis(true, pti_api_class::PTI_API_CLASS_GPU_OPERATION_CORE,
                  pti_api_group_id::PTI_API_GROUP_LEVELZERO);
  RunGemmNoTrace();
  ASSERT_EQ(ptiViewDisable(PTI_VIEW_DRIVER_API), pti_result::PTI_SUCCESS);
  ASSERT_EQ(ptiFlushAllViews(), pti_result::PTI_SUCCESS);
  EXPECT_EQ(ClassTestData::Get().urcall_present, false);
  EXPECT_EQ(ClassTestData::Get().zecall_present, true);
  EXPECT_GE(ClassTestData::Get().zecall_count, 1ULL);
  EXPECT_EQ(ClassTestData::Get().zecall_command_list_append_memory_copy_present, true);
  EXPECT_EQ(ClassTestData::Get().zecall_command_list_append_launch_kernel_present, true);
}

// PTI_API_CLASS_GPU_OPERATION_CORE has to cover the command queue submission API, not just the
// append APIs: with a non-immediate command list the appends only build the list, and the work
// does not reach the GPU until zeCommandQueueExecuteCommandLists.
TEST_F(ClassApiFixtureTest, GPUCoreApiClassForLevelZeroReportsCommandQueueExecute) {
  EXPECT_EQ(ptiViewSetCallbacks(BufferRequested, BufferCompleted), pti_result::PTI_SUCCESS);

  // Pass 1, control: every Level Zero API traced. Confirms this device really does submit through
  // a command queue. Without this pass, pass 2 would pass vacuously instead of failing.
  ASSERT_EQ(ptiViewEnable(PTI_VIEW_DRIVER_API), pti_result::PTI_SUCCESS);
  ASSERT_EQ(ptiViewEnableDriverApiClass(1, pti_api_class::PTI_API_CLASS_ALL,
                                        pti_api_group_id::PTI_API_GROUP_LEVELZERO),
            pti_result::PTI_SUCCESS);
  RunGemmNoTrace(false);
  ASSERT_EQ(ptiViewDisable(PTI_VIEW_DRIVER_API), pti_result::PTI_SUCCESS);
  ASSERT_EQ(ptiFlushAllViews(), pti_result::PTI_SUCCESS);

  // Without this, a regression that emitted no driver records at all would take the skip below and
  // report green, blaming the device.
  ASSERT_EQ(ClassTestData::Get().zecall_present, true) << "pass 1 produced no driver API records";

  if (!ClassTestData::Get().zecall_command_queue_execute_command_lists_present) {
    GTEST_SKIP() << "Non-immediate command list hint not honored on this device";
  }

  // The host synchronization APIs are a different class, so their disappearance in pass 2 is the
  // witness that tracing was narrowed rather than inherited from pass 1. Captured before the reset
  // below clears it, and only usable if pass 1 saw one.
  const bool host_synch_reported_with_all_apis =
      ClassTestData::Get().zecall_host_synch_class_rec_present;

  // Pass 2, subject: only the GPU operation core class. ptiViewEnable(PTI_VIEW_DRIVER_API) below
  // unsets granularity, so EnableClassApis resets every Level Zero API to disabled before enabling
  // the class, which also keeps the result independent of the order tests run in.
  ClassTestData::Get().Reset();
  ASSERT_EQ(ptiViewEnable(PTI_VIEW_DRIVER_API), pti_result::PTI_SUCCESS);
  EnableClassApis(true, pti_api_class::PTI_API_CLASS_GPU_OPERATION_CORE,
                  pti_api_group_id::PTI_API_GROUP_LEVELZERO);
  RunGemmNoTrace(false);
  ASSERT_EQ(ptiViewDisable(PTI_VIEW_DRIVER_API), pti_result::PTI_SUCCESS);
  ASSERT_EQ(ptiFlushAllViews(), pti_result::PTI_SUCCESS);

  // Sanity: the class enable took effect.
  EXPECT_EQ(ClassTestData::Get().zecall_present, true);
  EXPECT_EQ(ClassTestData::Get().zecall_command_list_append_launch_kernel_present, true);
  // Confirms the subject assertion is about the core class, not tracing left over from pass 1.
  if (host_synch_reported_with_all_apis) {
    EXPECT_EQ(ClassTestData::Get().zecall_host_synch_class_rec_present, false)
        << "host synchronization APIs still reported under PTI_API_CLASS_GPU_OPERATION_CORE -- "
           "tracing was not narrowed, so the zeCommandQueueExecuteCommandLists check is vacuous";
  }
  EXPECT_EQ(ClassTestData::Get().zecall_command_queue_execute_command_lists_present, true)
      << "expected a zeCommandQueueExecuteCommandLists record under "
         "PTI_API_CLASS_GPU_OPERATION_CORE";
}

// API report depth: a global setting. Set and Get work in any state, and the depth stays across
// ptiViewEnable / ptiViewDisable (the records are tested in api_report_depth/)
TEST_F(ClassApiFixtureTest, ApiReportDepthCalls) {
  uint32_t depth = 1;
  EXPECT_EQ(ptiViewGetApiReportDepth(nullptr), pti_result::PTI_ERROR_BAD_ARGUMENT);
  EXPECT_EQ(ptiViewGetApiReportDepth(&depth), pti_result::PTI_SUCCESS);
  EXPECT_EQ(depth, 0u) << "default: no limit";
  EXPECT_EQ(ptiViewSetApiReportDepth(2), pti_result::PTI_SUCCESS) << "before ptiViewEnable";

  EXPECT_EQ(ptiViewSetCallbacks(BufferRequested, BufferCompleted), pti_result::PTI_SUCCESS);
  ASSERT_EQ(ptiViewEnable(PTI_VIEW_DRIVER_API), pti_result::PTI_SUCCESS);
  EXPECT_EQ(ptiViewGetApiReportDepth(&depth), pti_result::PTI_SUCCESS);
  EXPECT_EQ(depth, 2u) << "kept by ptiViewEnable";
  ASSERT_EQ(ptiViewDisable(PTI_VIEW_DRIVER_API), pti_result::PTI_SUCCESS);
  ASSERT_EQ(ptiFlushAllViews(), pti_result::PTI_SUCCESS);
  EXPECT_EQ(ptiViewGetApiReportDepth(&depth), pti_result::PTI_SUCCESS);
  EXPECT_EQ(depth, 2u) << "kept by ptiViewDisable of the last API view";

  EXPECT_EQ(ptiViewSetApiReportDepth(0), pti_result::PTI_SUCCESS);
  EXPECT_EQ(ptiViewGetApiReportDepth(&depth), pti_result::PTI_SUCCESS);
  EXPECT_EQ(depth, 0u);
}

TEST_F(ClassApiFixtureTest, EnableRuntimeApisViaClassSpecificGroup) {
  EXPECT_EQ(ptiViewSetCallbacks(BufferRequested, BufferCompleted), pti_result::PTI_SUCCESS);
  ASSERT_EQ(ptiViewEnable(PTI_VIEW_RUNTIME_API), pti_result::PTI_SUCCESS);
  EnableClassApis(false, pti_api_class::PTI_API_CLASS_GPU_OPERATION_CORE,
                  pti_api_group_id::PTI_API_GROUP_SYCL);
  RunGemmNoTrace();
  ASSERT_EQ(ptiViewDisable(PTI_VIEW_RUNTIME_API), pti_result::PTI_SUCCESS);
  ASSERT_EQ(ptiFlushAllViews(), pti_result::PTI_SUCCESS);
  EXPECT_EQ(ClassTestData::Get().urcall_present, true);
}

TEST_F(ClassApiFixtureTest, EnableThenDisableRuntimeApisViaClass) {
  EXPECT_EQ(ptiViewSetCallbacks(BufferRequested, BufferCompleted), pti_result::PTI_SUCCESS);
  ASSERT_EQ(ptiViewEnable(PTI_VIEW_RUNTIME_API), pti_result::PTI_SUCCESS);
  EnableClassApis(false, pti_api_class::PTI_API_CLASS_GPU_OPERATION_CORE,
                  pti_api_group_id::PTI_API_GROUP_SYCL);
  DisableSyclOpsClassApis();
  RunGemmNoTrace();
  ASSERT_EQ(ptiViewDisable(PTI_VIEW_RUNTIME_API), pti_result::PTI_SUCCESS);
  ASSERT_EQ(ptiFlushAllViews(), pti_result::PTI_SUCCESS);
  EXPECT_EQ(ClassTestData::Get().urcall_present, false);
}

// GetParam() - Tuple values correspond to (from left to right) whether we enable the
// use_class_api, use_all_classes, use_all_groups
TEST_P(ClassApiFixtureTest, ClassApiCallsCoarseGranularity) {
  auto [use_class_api, use_all_classes, use_all_groups] = GetParam();
  EXPECT_EQ(ptiViewSetCallbacks(BufferRequested, BufferCompleted), pti_result::PTI_SUCCESS);
  if (!use_class_api) {
    if (use_all_groups) {
      // Test individual granular case -- no class but all groups.
      EnableIndividualApis(false, pti_api_group_id::PTI_API_GROUP_ALL);
      ASSERT_EQ(ptiViewEnable(PTI_VIEW_RUNTIME_API), pti_result::PTI_SUCCESS);
      ASSERT_EQ(ptiViewEnable(PTI_VIEW_DRIVER_API), pti_result::PTI_SUCCESS);
      EnableIndividualApis(true, pti_api_group_id::PTI_API_GROUP_ALL);
      RunGemmNoTrace();
      ASSERT_EQ(ptiViewDisable(PTI_VIEW_RUNTIME_API), pti_result::PTI_SUCCESS);
      ASSERT_EQ(ptiViewDisable(PTI_VIEW_DRIVER_API), pti_result::PTI_SUCCESS);
      ASSERT_EQ(ptiFlushAllViews(), pti_result::PTI_SUCCESS);
      EXPECT_EQ(ClassTestData::Get().zecall_present, true);
      EXPECT_EQ(ClassTestData::Get().urcall_present, true);
    } else {
      // Test individual granular case -- no class and specific group.
      EnableIndividualApis(false, pti_api_group_id::PTI_API_GROUP_SYCL);
      ASSERT_EQ(ptiViewEnable(PTI_VIEW_RUNTIME_API), pti_result::PTI_SUCCESS);
      ASSERT_EQ(ptiViewEnable(PTI_VIEW_DRIVER_API), pti_result::PTI_SUCCESS);
      EnableIndividualApis(true, pti_api_group_id::PTI_API_GROUP_LEVELZERO);
      RunGemmNoTrace();
      ASSERT_EQ(ptiViewDisable(PTI_VIEW_RUNTIME_API), pti_result::PTI_SUCCESS);
      ASSERT_EQ(ptiViewDisable(PTI_VIEW_DRIVER_API), pti_result::PTI_SUCCESS);
      ASSERT_EQ(ptiFlushAllViews(), pti_result::PTI_SUCCESS);
      EXPECT_EQ(ClassTestData::Get().zecall_present, true);
      EXPECT_EQ(ClassTestData::Get().zecall_count, 1ULL);
      EXPECT_EQ(ClassTestData::Get().urcall_present, true);
      EXPECT_GT(ClassTestData::Get().urcall_count, 2ULL);
    }
  } else if (use_all_classes && use_all_groups) {
    // Test with use_all_classes and use_all_groups --- class level apis
    ASSERT_EQ(ptiViewEnable(PTI_VIEW_DRIVER_API), pti_result::PTI_SUCCESS);
    EnableClassApis(true, pti_api_class::PTI_API_CLASS_ALL, pti_api_group_id::PTI_API_GROUP_ALL);
    RunGemmNoTrace();
    ASSERT_EQ(ptiViewDisable(PTI_VIEW_RUNTIME_API), pti_result::PTI_SUCCESS);
    ASSERT_EQ(ptiViewDisable(PTI_VIEW_DRIVER_API), pti_result::PTI_SUCCESS);
    ASSERT_EQ(ptiFlushAllViews(), pti_result::PTI_SUCCESS);
    EXPECT_EQ(ClassTestData::Get().zecall_present, true);
    EXPECT_EQ(ClassTestData::Get().urcall_present, false);
    EXPECT_GT(ClassTestData::Get().zecall_count, 1ULL);
    EXPECT_EQ(ClassTestData::Get().urcall_count, 0ULL);
    EXPECT_EQ(ClassTestData::Get().event_host_synch_rec_present, true);
    EXPECT_EQ(ClassTestData::Get().ze_kernel_rec_present, false);
  } else if (!use_all_classes && use_all_groups) {  // any valid class and use_all_groups
    // Test with specific class but use_all_groups --- class level apis
    ASSERT_EQ(ptiViewEnable(PTI_VIEW_RUNTIME_API), pti_result::PTI_SUCCESS);
    EnableClassApis(false, pti_api_class::PTI_API_CLASS_GPU_OPERATION_CORE,
                    pti_api_group_id::PTI_API_GROUP_ALL);
    RunGemmNoTrace();
    ASSERT_EQ(ptiViewDisable(PTI_VIEW_RUNTIME_API), pti_result::PTI_SUCCESS);
    ASSERT_EQ(ptiFlushAllViews(), pti_result::PTI_SUCCESS);
    EXPECT_EQ(ClassTestData::Get().urcall_present, true);
    if (!pti::test::utils::IsIntegratedGraphics(dev_)) {
      EXPECT_GT(ClassTestData::Get().urcall_count, 2ULL);
      EXPECT_EQ(ClassTestData::Get().ur_mem_write_rec_present, true);
    }

    EXPECT_EQ(ClassTestData::Get().ur_event_wait_rec_present, false);
    EXPECT_EQ(ClassTestData::Get().ur_mem_read_rec_present, true);
    EXPECT_EQ(ClassTestData::Get().ur_kernel_rec_present, true);
    EXPECT_EQ(ClassTestData::Get().event_host_synch_rec_present, false);
  } else if (use_all_classes && !use_all_groups) {  // use_all_classes and any valid group
    // Test with all classes but use specific groups --- class level apis
    ASSERT_EQ(ptiViewEnable(PTI_VIEW_DRIVER_API), pti_result::PTI_SUCCESS);
    EnableClassApis(true, pti_api_class::PTI_API_CLASS_ALL,
                    pti_api_group_id::PTI_API_GROUP_LEVELZERO);
    RunGemmNoTrace();
    ASSERT_EQ(ptiViewDisable(PTI_VIEW_DRIVER_API), pti_result::PTI_SUCCESS);
    ASSERT_EQ(ptiFlushAllViews(), pti_result::PTI_SUCCESS);
    EXPECT_EQ(ClassTestData::Get().zecall_present, true);
    EXPECT_GT(ClassTestData::Get().zecall_count, 1ULL);
    EXPECT_EQ(ClassTestData::Get().event_host_synch_rec_present, true);
    EXPECT_EQ(ClassTestData::Get().ze_kernel_rec_present, false);
  } else {
    // any specific class with any specific group
    ASSERT_EQ(ptiViewEnable(PTI_VIEW_RUNTIME_API), pti_result::PTI_SUCCESS);
    EnableClassApis(false, pti_api_class::PTI_API_CLASS_GPU_OPERATION_CORE,
                    pti_api_group_id::PTI_API_GROUP_SYCL);
    RunGemmNoTrace();
    ASSERT_EQ(ptiViewDisable(PTI_VIEW_RUNTIME_API), pti_result::PTI_SUCCESS);
    ASSERT_EQ(ptiFlushAllViews(), pti_result::PTI_SUCCESS);
    EXPECT_EQ(ClassTestData::Get().urcall_present, true);
    EXPECT_EQ(ClassTestData::Get().zecall_present, false);
    if (!pti::test::utils::IsIntegratedGraphics(dev_)) {
      EXPECT_GT(ClassTestData::Get().urcall_count, 2ULL);
      EXPECT_EQ(ClassTestData::Get().ur_mem_write_rec_present, true);
    }
    EXPECT_EQ(ClassTestData::Get().zecall_count, 0ULL);
    EXPECT_EQ(ClassTestData::Get().ur_event_wait_rec_present, false);
    EXPECT_EQ(ClassTestData::Get().ur_mem_read_rec_present, true);
    EXPECT_EQ(ClassTestData::Get().ur_kernel_rec_present, true);
    EXPECT_EQ(ClassTestData::Get().event_host_synch_rec_present, false);
  }
}

TEST_F(ClassApiFixtureTest, ValidateClassApiSyclOpsEnableSuccessful) {
  PTI_CHECK_SUCCESS(ptiViewEnableRuntimeApiClass(1, pti_api_class::PTI_API_CLASS_GPU_OPERATION_CORE,
                                                 pti_api_group_id::PTI_API_GROUP_SYCL));
  PTI_CHECK_SUCCESS(ptiViewEnableRuntimeApiClass(1, pti_api_class::PTI_API_CLASS_ALL,
                                                 pti_api_group_id::PTI_API_GROUP_SYCL));
}

// Validate that after regeneration ApiIds have not changed.
TEST_F(ClassApiFixtureTest, ValidateApiIdsNotChanged) {
  const char* api_name = nullptr;
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 1, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urContextCreate") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 2, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urContextRetain") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 3, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urContextRelease") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 4, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urContextGetInfo") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 5, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urContextGetNativeHandle") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 6, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urContextCreateWithNativeHandle") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 7, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urContextSetExtendedDeleter") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 8, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urDeviceGet") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 9, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urDeviceGetInfo") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 10, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urDeviceRetain") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 11, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urDeviceRelease") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 12, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urDevicePartition") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 13, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urDeviceSelectBinary") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 14, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urDeviceGetNativeHandle") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 15, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urDeviceCreateWithNativeHandle") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 16, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urDeviceGetGlobalTimestamps") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 17, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urEnqueueKernelLaunch") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 18, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urEnqueueEventsWait") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 19, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urEnqueueEventsWaitWithBarrier") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 20, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urEnqueueMemBufferRead") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 21, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urEnqueueMemBufferWrite") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 22, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urEnqueueMemBufferReadRect") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 23, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urEnqueueMemBufferWriteRect") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 24, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urEnqueueMemBufferCopy") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 25, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urEnqueueMemBufferCopyRect") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 26, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urEnqueueMemBufferFill") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 27, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urEnqueueMemImageRead") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 28, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urEnqueueMemImageWrite") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 29, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urEnqueueMemImageCopy") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 30, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urEnqueueMemBufferMap") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 31, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urEnqueueMemUnmap") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 32, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urEnqueueUSMFill") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 33, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urEnqueueUSMMemcpy") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 34, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urEnqueueUSMPrefetch") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 35, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urEnqueueUSMAdvise") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 38, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urEnqueueDeviceGlobalVariableWrite") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 39, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urEnqueueDeviceGlobalVariableRead") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 40, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urEventGetInfo") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 41, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urEventGetProfilingInfo") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 42, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urEventWait") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 43, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urEventRetain") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 44, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urEventRelease") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 45, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urEventGetNativeHandle") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 46, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urEventCreateWithNativeHandle") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 47, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urEventSetCallback") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 48, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urKernelCreate") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 49, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urKernelSetArgValue") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 50, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urKernelSetArgLocal") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 51, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urKernelGetInfo") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 52, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urKernelGetGroupInfo") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 53, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urKernelGetSubGroupInfo") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 54, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urKernelRetain") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 55, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urKernelRelease") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 56, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urKernelSetArgPointer") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 57, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urKernelSetExecInfo") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 58, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urKernelSetArgSampler") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 59, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urKernelSetArgMemObj") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 60, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urKernelSetSpecializationConstants") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 61, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urKernelGetNativeHandle") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 62, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urKernelCreateWithNativeHandle") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 63, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urMemImageCreate") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 64, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urMemBufferCreate") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 65, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urMemRetain") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 66, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urMemRelease") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 67, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urMemBufferPartition") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 68, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urMemGetNativeHandle") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 69, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urEnqueueReadHostPipe") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 70, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urMemGetInfo") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 71, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urMemImageGetInfo") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 72, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urPlatformGet") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 73, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urPlatformGetInfo") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 74, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urPlatformGetApiVersion") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 75, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urPlatformGetNativeHandle") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 76, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urPlatformCreateWithNativeHandle") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 78, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urProgramCreateWithIL") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 79, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urProgramCreateWithBinary") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 80, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urProgramBuild") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 81, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urProgramCompile") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 82, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urProgramLink") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 83, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urProgramRetain") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 84, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urProgramRelease") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 85, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urProgramGetFunctionPointer") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 86, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urProgramGetInfo") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 87, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urProgramGetBuildInfo") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 88, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urProgramSetSpecializationConstants") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 89, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urProgramGetNativeHandle") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 90, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urProgramCreateWithNativeHandle") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 91, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urQueueGetInfo") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 92, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urQueueCreate") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 93, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urQueueRetain") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 94, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urQueueRelease") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 95, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urQueueGetNativeHandle") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 96, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urQueueCreateWithNativeHandle") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 97, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urQueueFinish") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 98, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urQueueFlush") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 101, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urSamplerCreate") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 102, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urSamplerRetain") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 103, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urSamplerRelease") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 104, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urSamplerGetInfo") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 105, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urSamplerGetNativeHandle") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 106, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urSamplerCreateWithNativeHandle") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 107, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urUSMHostAlloc") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 108, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urUSMDeviceAlloc") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 109, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urUSMSharedAlloc") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 110, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urUSMFree") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 111, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urUSMGetMemAllocInfo") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 112, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urUSMPoolCreate") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 113, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urCommandBufferCreateExp") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 114, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urPlatformGetBackendOption") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 115, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urMemBufferCreateWithNativeHandle") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 116, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urMemImageCreateWithNativeHandle") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 117, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urEnqueueWriteHostPipe") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 118, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urUSMPoolRetain") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 119, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urUSMPoolRelease") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 120, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urUSMPoolGetInfo") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 121, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urCommandBufferRetainExp") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 122, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urCommandBufferReleaseExp") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 123, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urCommandBufferFinalizeExp") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 125, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urCommandBufferAppendKernelLaunchExp") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 128, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urCommandBufferEnqueueExp") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 132, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urUSMPitchedAllocExp") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 133, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urBindlessImagesUnsampledImageHandleDestroyExp") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 134, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urBindlessImagesSampledImageHandleDestroyExp") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 135, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urBindlessImagesImageAllocateExp") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 136, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urBindlessImagesImageFreeExp") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 137, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urBindlessImagesUnsampledImageCreateExp") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 138, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urBindlessImagesSampledImageCreateExp") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 139, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urBindlessImagesImageCopyExp") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 140, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urBindlessImagesImageGetInfoExp") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 141, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urBindlessImagesMipmapGetLevelExp") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 142, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urBindlessImagesMipmapFreeExp") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 144, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urBindlessImagesMapExternalArrayExp") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 147, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urBindlessImagesReleaseExternalSemaphoreExp") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 148, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urBindlessImagesWaitExternalSemaphoreExp") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 149, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urBindlessImagesSignalExternalSemaphoreExp") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 151, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urEnqueueUSMFill2D") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 152, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urEnqueueUSMMemcpy2D") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 153, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urVirtualMemGranularityGetInfo") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 154, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urVirtualMemReserve") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 155, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urVirtualMemFree") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 156, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urVirtualMemMap") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 157, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urVirtualMemUnmap") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 158, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urVirtualMemSetAccess") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 159, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urVirtualMemGetInfo") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 160, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urPhysicalMemCreate") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 161, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urPhysicalMemRetain") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 162, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urPhysicalMemRelease") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 163, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urUSMImportExp") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 164, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urUSMReleaseExp") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 165, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urUsmP2PEnablePeerAccessExp") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 166, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urUsmP2PDisablePeerAccessExp") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 167, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urUsmP2PPeerAccessGetInfoExp") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 172, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urLoaderConfigCreate") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 173, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urLoaderConfigRelease") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 174, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urLoaderConfigRetain") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 175, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urLoaderConfigGetInfo") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 176, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urLoaderConfigEnableLayer") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 177, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urAdapterRelease") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 178, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urAdapterGet") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 179, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urAdapterRetain") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 180, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urAdapterGetLastError") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 181, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urAdapterGetInfo") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 197, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urProgramBuildExp") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 198, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urProgramCompileExp") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 199, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urProgramLinkExp") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 200, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urLoaderConfigSetCodeLocationCallback") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 201, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urLoaderInit") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 202, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urLoaderTearDown") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 203, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urCommandBufferAppendUSMMemcpyExp") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 204, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urCommandBufferAppendUSMFillExp") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 205, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urCommandBufferAppendMemBufferCopyExp") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 206, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urCommandBufferAppendMemBufferWriteExp") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 207, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urCommandBufferAppendMemBufferReadExp") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 208, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urCommandBufferAppendMemBufferCopyRectExp") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 209, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urCommandBufferAppendMemBufferWriteRectExp") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 210, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urCommandBufferAppendMemBufferReadRectExp") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 211, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urCommandBufferAppendMemBufferFillExp") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 212, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urCommandBufferAppendUSMPrefetchExp") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 213, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urCommandBufferAppendUSMAdviseExp") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 214, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urEnqueueCooperativeKernelLaunchExp") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 215, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urKernelSuggestMaxCooperativeGroupCountExp") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 216, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urProgramGetGlobalVariablePointer") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 217, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urDeviceGetSelected") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 218, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urCommandBufferRetainCommandExp") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 219, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urCommandBufferReleaseCommandExp") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 220, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urCommandBufferUpdateKernelLaunchExp") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 221, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urCommandBufferGetInfoExp") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 222, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urCommandBufferCommandGetInfoExp") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 223, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urEnqueueTimestampRecordingExp") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 224, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urEnqueueKernelLaunchCustomExp") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 225, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urKernelGetSuggestedLocalWorkSize") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 226, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urBindlessImagesImportExternalMemoryExp") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 227, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urBindlessImagesImportExternalSemaphoreExp") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 228, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urEnqueueNativeCommandExp") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 229, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urLoaderConfigSetMockingEnabled") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 230, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "urBindlessImagesReleaseExternalMemoryExp") == 0), true);

  // Start using EXPECT_STREQ for string comparison TODO: Change above but for now keep to minimize
  // changes to existing tests (Perhaps even consider using an array).

  // Warning: API name for ID 231 changed in oneAPI 2025.1.
  // This is not supposed to happen (URT-967)
  // urBindlessImagesMapExternalLinearMemoryExp -> urCommandBufferAppendUSMMemcpyExp
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 231, &api_name));
  EXPECT_STREQ(api_name, "urCommandBufferAppendUSMMemcpyExp");
  /////////////////////////////////////////////////////////////////////////////////////////////
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 232, &api_name));
  EXPECT_STREQ(api_name, "urCommandBufferAppendUSMFillExp");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 233, &api_name));
  EXPECT_STREQ(api_name, "urCommandBufferAppendMemBufferCopyExp");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 234, &api_name));
  EXPECT_STREQ(api_name, "urCommandBufferAppendMemBufferWriteExp");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 235, &api_name));
  EXPECT_STREQ(api_name, "urCommandBufferAppendMemBufferReadExp");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 236, &api_name));
  EXPECT_STREQ(api_name, "urCommandBufferAppendMemBufferCopyRectExp");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 237, &api_name));
  EXPECT_STREQ(api_name, "urCommandBufferAppendMemBufferWriteRectExp");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 238, &api_name));
  EXPECT_STREQ(api_name, "urCommandBufferAppendMemBufferReadRectExp");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 239, &api_name));
  EXPECT_STREQ(api_name, "urCommandBufferAppendMemBufferFillExp");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 240, &api_name));
  EXPECT_STREQ(api_name, "urCommandBufferAppendUSMPrefetchExp");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 241, &api_name));
  EXPECT_STREQ(api_name, "urCommandBufferAppendUSMAdviseExp");
  // Warning: API name for ID 242 changed in oneAPI 2025.2.
  // This is not supposed to happen (URT-967)
  // urCommandBufferEnqueueExp -> urEnqueueCommandBufferExp
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 242, &api_name));
  EXPECT_STREQ(api_name, "urEnqueueCommandBufferExp");
  /////////////////////////////////////////////////////////////////////////////////////////////
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 243, &api_name));
  EXPECT_STREQ(api_name, "urCommandBufferUpdateSignalEventExp");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 244, &api_name));
  EXPECT_STREQ(api_name, "urCommandBufferUpdateWaitEventsExp");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 245, &api_name));
  EXPECT_STREQ(api_name, "urBindlessImagesMapExternalLinearMemoryExp");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 246, &api_name));
  EXPECT_STREQ(api_name, "urEnqueueEventsWaitWithBarrierExt");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 247, &api_name));
  EXPECT_STREQ(api_name, "urTensorMapEncodeIm2ColExp");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 248, &api_name));
  EXPECT_STREQ(api_name, "urTensorMapEncodeTiledExp");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 249, &api_name));
  EXPECT_STREQ(api_name, "urPhysicalMemGetInfo");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 250, &api_name));
  EXPECT_STREQ(api_name, "urEnqueueUSMDeviceAllocExp");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 251, &api_name));
  EXPECT_STREQ(api_name, "urEnqueueUSMSharedAllocExp");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 252, &api_name));
  EXPECT_STREQ(api_name, "urEnqueueUSMHostAllocExp");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 253, &api_name));
  EXPECT_STREQ(api_name, "urEnqueueUSMFreeExp");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 254, &api_name));
  EXPECT_STREQ(api_name, "urUSMPoolCreateExp");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 255, &api_name));
  EXPECT_STREQ(api_name, "urUSMPoolDestroyExp");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 256, &api_name));
  EXPECT_STREQ(api_name, "urUSMPoolSetThresholdExp");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 257, &api_name));
  EXPECT_STREQ(api_name, "urUSMPoolGetDefaultDevicePoolExp");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 259, &api_name));
  EXPECT_STREQ(api_name, "urUSMPoolSetDevicePoolExp");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 260, &api_name));
  EXPECT_STREQ(api_name, "urUSMPoolGetDevicePoolExp");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 261, &api_name));
  EXPECT_STREQ(api_name, "urUSMPoolTrimToExp");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 262, &api_name));
  EXPECT_STREQ(api_name, "urUSMPoolGetInfoExp");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 263, &api_name));
  EXPECT_STREQ(api_name, "urCommandBufferAppendNativeCommandExp");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 264, &api_name));
  EXPECT_STREQ(api_name, "urCommandBufferGetNativeHandleExp");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 265, &api_name));
  EXPECT_STREQ(api_name, "urUSMPoolSetInfoExp");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 266, &api_name));
  EXPECT_STREQ(api_name, "urAdapterSetLoggerCallback");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 267, &api_name));
  EXPECT_STREQ(api_name, "urAdapterSetLoggerCallbackLevel");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 268, &api_name));
  EXPECT_STREQ(api_name, "urBindlessImagesGetImageUnsampledHandleSupportExp");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 269, &api_name));
  EXPECT_STREQ(api_name, "urBindlessImagesGetImageSampledHandleSupportExp");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 270, &api_name));
  EXPECT_STREQ(api_name, "urBindlessImagesGetImageMemoryHandleTypeSupportExp");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 271, &api_name));
  EXPECT_STREQ(api_name, "urBindlessImagesFreeMappedLinearMemoryExp");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 272, &api_name));
  EXPECT_STREQ(api_name, "urKernelSuggestMaxCooperativeGroupCount");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 273, &api_name));
  EXPECT_STREQ(api_name, "urUSMContextMemcpyExp");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 285, &api_name));
  EXPECT_STREQ(api_name, "urMemoryExportAllocExportableMemoryExp");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 286, &api_name));
  EXPECT_STREQ(api_name, "urMemoryExportFreeExportableMemoryExp");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 287, &api_name));
  EXPECT_STREQ(api_name, "urMemoryExportExportMemoryHandleExp");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 288, &api_name));
  EXPECT_STREQ(api_name, "urBindlessImagesSupportsImportingHandleTypeExp");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 289, &api_name));
  EXPECT_STREQ(api_name, "urIPCGetMemHandleExp");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 290, &api_name));
  EXPECT_STREQ(api_name, "urIPCPutMemHandleExp");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 291, &api_name));
  EXPECT_STREQ(api_name, "urIPCOpenMemHandleExp");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 292, &api_name));
  EXPECT_STREQ(api_name, "urIPCCloseMemHandleExp");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 293, &api_name));
  EXPECT_STREQ(api_name, "urDeviceWaitExp");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 294, &api_name));
  EXPECT_STREQ(api_name, "urProgramDynamicLinkExp");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 295, &api_name));
  EXPECT_STREQ(api_name, "urEnqueueKernelLaunchWithArgsExp");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 296, &api_name));
  EXPECT_STREQ(api_name, "urGraphCreateExp");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 297, &api_name));
  EXPECT_STREQ(api_name, "urQueueBeginGraphCaptureExp");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 298, &api_name));
  EXPECT_STREQ(api_name, "urQueueBeginCaptureIntoGraphExp");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 299, &api_name));
  EXPECT_STREQ(api_name, "urQueueEndGraphCaptureExp");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 302, &api_name));
  EXPECT_STREQ(api_name, "urGraphDestroyExp");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 303, &api_name));
  EXPECT_STREQ(api_name, "urGraphExecutableGraphDestroyExp");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 304, &api_name));
  EXPECT_STREQ(api_name, "urQueueIsGraphCaptureEnabledExp");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 305, &api_name));
  EXPECT_STREQ(api_name, "urGraphIsEmptyExp");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 306, &api_name));
  EXPECT_STREQ(api_name, "urGraphDumpContentsExp");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 307, &api_name));
  EXPECT_STREQ(api_name, "urGraphInstantiateGraphExp");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 308, &api_name));
  EXPECT_STREQ(api_name, "urEnqueueGraphExp");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 309, &api_name));
  EXPECT_STREQ(api_name, "urEnqueueHostTaskExp");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 310, &api_name));
  EXPECT_STREQ(api_name, "urCommandBufferAppendKernelLaunchWithArgsExp");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 311, &api_name));
  EXPECT_STREQ(api_name, "urKernelGetSuggestedLocalWorkSizeWithArgs");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 312, &api_name));
  EXPECT_STREQ(api_name, "urUSMHostAllocRegisterExp");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 313, &api_name));
  EXPECT_STREQ(api_name, "urUSMHostAllocUnregisterExp");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 314, &api_name));
  EXPECT_STREQ(api_name, "urQueueGetGraphExp");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 315, &api_name));
  EXPECT_STREQ(api_name, "urGraphSetDestructionCallbackExp");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 316, &api_name));
  EXPECT_STREQ(api_name, "urIPCGetPhysMemHandleExp");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 317, &api_name));
  EXPECT_STREQ(api_name, "urIPCPutPhysMemHandleExp");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 318, &api_name));
  EXPECT_STREQ(api_name, "urIPCOpenPhysMemHandleExp");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 319, &api_name));
  EXPECT_STREQ(api_name, "urIPCClosePhysMemHandleExp");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 320, &api_name));
  EXPECT_STREQ(api_name, "urGraphGetNativeHandleExp");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 321, &api_name));
  EXPECT_STREQ(api_name, "urGraphExecutableGraphGetNativeHandleExp");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 322, &api_name));
  EXPECT_STREQ(api_name, "urEventCreateExp");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 323, &api_name));
  EXPECT_STREQ(api_name, "urIPCGetEventHandleExp");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 324, &api_name));
  EXPECT_STREQ(api_name, "urIPCPutEventHandleExp");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 325, &api_name));
  EXPECT_STREQ(api_name, "urIPCOpenEventHandleExp");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_SYCL, 326, &api_name));
  EXPECT_STREQ(api_name, "urGraphGetIdExp");

  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 1, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeInit") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 2, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeDriverGet") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 3, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeDriverGetApiVersion") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 4, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeDriverGetProperties") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 5, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeDriverGetIpcProperties") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 6, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeDriverGetExtensionProperties") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 7, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeDeviceGet") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 8, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeDeviceGetSubDevices") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 9, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeDeviceGetProperties") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 10, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeDeviceGetComputeProperties") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 11, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeDeviceGetModuleProperties") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 12, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeDeviceGetCommandQueueGroupProperties") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 13, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeDeviceGetMemoryProperties") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 14, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeDeviceGetMemoryAccessProperties") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 15, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeDeviceGetCacheProperties") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 16, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeDeviceGetImageProperties") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 17, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeDeviceGetExternalMemoryProperties") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 18, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeDeviceGetP2PProperties") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 19, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeDeviceCanAccessPeer") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 20, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeDeviceGetStatus") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 21, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeContextCreate") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 22, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeContextDestroy") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 23, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeContextGetStatus") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 24, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeContextSystemBarrier") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 25, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeContextMakeMemoryResident") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 26, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeContextEvictMemory") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 27, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeContextMakeImageResident") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 28, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeContextEvictImage") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 29, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeCommandQueueCreate") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 30, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeCommandQueueDestroy") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 31, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeCommandQueueExecuteCommandLists") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 32, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeCommandQueueSynchronize") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 33, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeCommandListCreate") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 34, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeCommandListCreateImmediate") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 35, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeCommandListDestroy") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 36, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeCommandListClose") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 37, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeCommandListReset") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 38, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeCommandListAppendWriteGlobalTimestamp") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 39, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeCommandListAppendBarrier") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 40, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeCommandListAppendMemoryRangesBarrier") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 41, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeCommandListAppendMemoryCopy") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 42, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeCommandListAppendMemoryFill") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 43, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeCommandListAppendMemoryCopyRegion") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 44, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeCommandListAppendMemoryCopyFromContext") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 45, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeCommandListAppendImageCopy") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 46, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeCommandListAppendImageCopyRegion") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 47, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeCommandListAppendImageCopyToMemory") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 48, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeCommandListAppendImageCopyFromMemory") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 49, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeCommandListAppendMemoryPrefetch") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 50, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeCommandListAppendMemAdvise") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 51, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeCommandListAppendSignalEvent") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 52, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeCommandListAppendWaitOnEvents") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 53, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeCommandListAppendEventReset") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 54, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeCommandListAppendQueryKernelTimestamps") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 55, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeCommandListAppendLaunchKernel") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 56, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeCommandListAppendLaunchCooperativeKernel") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 57, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeCommandListAppendLaunchKernelIndirect") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 58, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeCommandListAppendLaunchMultipleKernelsIndirect") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 59, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeImageGetProperties") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 60, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeImageCreate") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 61, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeImageDestroy") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 62, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeMemAllocShared") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 63, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeMemAllocDevice") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 64, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeMemAllocHost") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 65, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeMemFree") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 66, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeMemGetAllocProperties") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 67, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeMemGetAddressRange") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 68, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeMemGetIpcHandle") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 69, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeMemOpenIpcHandle") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 70, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeMemCloseIpcHandle") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 71, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeFenceCreate") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 72, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeFenceDestroy") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 73, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeFenceHostSynchronize") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 74, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeFenceQueryStatus") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 75, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeFenceReset") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 76, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeEventPoolCreate") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 77, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeEventPoolDestroy") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 78, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeEventPoolGetIpcHandle") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 79, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeEventPoolOpenIpcHandle") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 80, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeEventPoolCloseIpcHandle") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 81, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeEventCreate") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 82, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeEventDestroy") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 83, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeEventHostSignal") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 84, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeEventHostSynchronize") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 85, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeEventQueryStatus") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 86, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeEventHostReset") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 87, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeEventQueryKernelTimestamp") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 88, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeModuleCreate") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 89, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeModuleDestroy") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 90, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeModuleDynamicLink") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 91, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeModuleGetNativeBinary") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 92, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeModuleGetGlobalPointer") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 93, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeModuleGetKernelNames") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 94, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeModuleGetProperties") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 95, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeModuleGetFunctionPointer") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 96, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeModuleBuildLogDestroy") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 97, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeModuleBuildLogGetString") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 98, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeKernelCreate") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 99, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeKernelDestroy") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 100, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeKernelSetCacheConfig") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 101, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeKernelSetGroupSize") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 102, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeKernelSuggestGroupSize") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 103, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeKernelSuggestMaxCooperativeGroupCount") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 104, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeKernelSetArgumentValue") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 105, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeKernelSetIndirectAccess") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 106, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeKernelGetIndirectAccess") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 107, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeKernelGetSourceAttributes") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 108, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeKernelGetProperties") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 109, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeKernelGetName") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 110, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeSamplerCreate") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 111, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeSamplerDestroy") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 112, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zePhysicalMemCreate") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 113, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zePhysicalMemDestroy") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 114, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeVirtualMemReserve") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 115, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeVirtualMemFree") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 116, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeVirtualMemQueryPageSize") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 117, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeVirtualMemMap") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 118, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeVirtualMemUnmap") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 119, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeVirtualMemSetAccessAttribute") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 120, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeVirtualMemGetAccessAttribute") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 121, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeInitDrivers") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 122, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeRTASBuilderCreateExp") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 123, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeRTASBuilderGetBuildPropertiesExp") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 124, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeRTASBuilderBuildExp") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 125, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeRTASBuilderDestroyExp") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 126, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeRTASParallelOperationCreateExp") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 127, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeRTASParallelOperationGetPropertiesExp") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 128, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeRTASParallelOperationJoinExp") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 129, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeRTASParallelOperationDestroyExp") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 130, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeDriverGetExtensionFunctionAddress") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 131, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeDriverGetLastErrorDescription") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 132, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeDriverRTASFormatCompatibilityCheckExp") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 133, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeDeviceGetGlobalTimestamps") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 134, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeDeviceImportExternalSemaphoreExt") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 135, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeDeviceReleaseExternalSemaphoreExt") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 136, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeDeviceReserveCacheExt") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 137, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeDeviceSetCacheAdviceExt") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 138, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeDevicePciGetPropertiesExt") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 139, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeDeviceGetFabricVertexExp") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 140, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeDeviceGetRootDevice") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 141, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeContextCreateEx") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 142, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeCommandQueueGetOrdinal") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 143, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeCommandQueueGetIndex") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 144, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeCommandListGetNextCommandIdWithKernelsExp") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 145, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeCommandListUpdateMutableCommandKernelsExp") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 146, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeCommandListAppendSignalExternalSemaphoreExt") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 147, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeCommandListAppendWaitExternalSemaphoreExt") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 148, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeCommandListAppendImageCopyToMemoryExt") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 149, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeCommandListAppendImageCopyFromMemoryExt") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 150, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeCommandListHostSynchronize") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 151, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeCommandListCreateCloneExp") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 152, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeCommandListGetDeviceHandle") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 153, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeCommandListGetContextHandle") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 154, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeCommandListGetOrdinal") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 155, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeCommandListImmediateGetIndex") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 156, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeCommandListIsImmediate") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 157, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeCommandListImmediateAppendCommandListsExp") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 158, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeCommandListGetNextCommandIdExp") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 159, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeCommandListUpdateMutableCommandsExp") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 160, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeCommandListUpdateMutableCommandSignalEventExp") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 161, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeCommandListUpdateMutableCommandWaitEventsExp") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 162, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeEventQueryTimestampsExp") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 163, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeEventQueryKernelTimestampsExt") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 164, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeEventGetEventPool") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 165, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeEventGetSignalScope") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 166, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeEventGetWaitScope") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 167, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeEventPoolPutIpcHandle") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 168, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeEventPoolGetContextHandle") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 169, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeEventPoolGetFlags") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 170, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeImageGetMemoryPropertiesExp") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 171, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeImageViewCreateExp") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 172, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeImageGetAllocPropertiesExt") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 173, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeImageViewCreateExt") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 174, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeImageGetDeviceOffsetExp") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 175, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeKernelSetGlobalOffsetExp") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 176, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeKernelGetBinaryExp") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 177, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeKernelSchedulingHintExp") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 178, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeMemFreeExt") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 179, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeMemGetIpcHandleFromFileDescriptorExp") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 180, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeMemGetFileDescriptorFromIpcHandleExp") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 181, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeMemPutIpcHandle") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 182, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeMemSetAtomicAccessAttributeExp") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 183, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeMemGetAtomicAccessAttributeExp") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 184, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeMemGetPitchFor2dImage") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 185, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeModuleInspectLinkageExt") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 186, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeFabricEdgeGetExp") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 187, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeFabricEdgeGetVerticesExp") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 188, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeFabricEdgeGetPropertiesExp") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 189, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeFabricVertexGetExp") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 190, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeFabricVertexGetSubVerticesExp") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 191, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeFabricVertexGetPropertiesExp") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 192, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeFabricVertexGetDeviceExp") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 193, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zelTracerSetEnabled") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 194, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zelTracerCreate") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 195, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeRTASBuilderCreateExt") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 196, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeRTASBuilderGetBuildPropertiesExt") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 197, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeRTASBuilderBuildExt") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 198, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeRTASBuilderCommandListAppendCopyExt") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 199, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeRTASBuilderDestroyExt") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 200, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeRTASParallelOperationCreateExt") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 201, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeRTASParallelOperationGetPropertiesExt") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 202, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeRTASParallelOperationJoinExt") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 203, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeRTASParallelOperationDestroyExt") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 204, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeDriverRTASFormatCompatibilityCheckExt") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 205, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeDeviceGetVectorWidthPropertiesExt") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 206, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeDeviceSynchronize") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 207, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeDriverGetDefaultContext") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 208, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeCommandListAppendLaunchKernelWithParameters") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 209, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeCommandListAppendLaunchKernelWithArguments") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 210, &api_name));
  EXPECT_EQ((std::strcmp(api_name, "zeKernelGetAllocationPropertiesExp") == 0), true);
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 211, &api_name));
  EXPECT_STREQ(api_name, "zeDeviceGetAggregatedCopyOffloadIncrementValue");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 212, &api_name));
  EXPECT_STREQ(api_name, "zeEventCounterBasedCreate");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 213, &api_name));
  EXPECT_STREQ(api_name, "zeEventCounterBasedGetIpcHandle");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 214, &api_name));
  EXPECT_STREQ(api_name, "zeEventCounterBasedOpenIpcHandle");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 215, &api_name));
  EXPECT_STREQ(api_name, "zeEventCounterBasedCloseIpcHandle");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 216, &api_name));
  EXPECT_STREQ(api_name, "zeEventCounterBasedGetDeviceAddress");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 217, &api_name));
  EXPECT_STREQ(api_name, "zeMemGetIpcHandleWithProperties");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 218, &api_name));
  EXPECT_STREQ(api_name, "zePhysicalMemGetProperties");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 219, &api_name));
  EXPECT_STREQ(api_name, "zeDeviceGetRuntimeRequirements");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 220, &api_name));
  EXPECT_STREQ(api_name, "zeDeviceGetRuntimeRequirementsKey");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 221, &api_name));
  EXPECT_STREQ(api_name, "zeDeviceValidateRuntimeRequirements");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 222, &api_name));
  EXPECT_STREQ(api_name, "zeDeviceGetCounterBasedEventMaxValue");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 223, &api_name));
  EXPECT_STREQ(api_name, "zeCommandQueueGetFlags");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 224, &api_name));
  EXPECT_STREQ(api_name, "zeCommandQueueGetMode");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 225, &api_name));
  EXPECT_STREQ(api_name, "zeCommandQueueGetPriority");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 226, &api_name));
  EXPECT_STREQ(api_name, "zeCommandListAppendMemoryCopyWithParameters");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 227, &api_name));
  EXPECT_STREQ(api_name, "zeCommandListAppendMemoryFillWithParameters");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 228, &api_name));
  EXPECT_STREQ(api_name, "zeCommandListImmediateAppendCommandListsWithParameters");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 229, &api_name));
  EXPECT_STREQ(api_name, "zeCommandListGetFlags");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 230, &api_name));
  EXPECT_STREQ(api_name, "zeCommandListImmediateGetFlags");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 231, &api_name));
  EXPECT_STREQ(api_name, "zeCommandListImmediateGetMode");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 232, &api_name));
  EXPECT_STREQ(api_name, "zeCommandListImmediateGetPriority");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 233, &api_name));
  EXPECT_STREQ(api_name, "zeCommandListIsMutableExp");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 234, &api_name));
  EXPECT_STREQ(api_name, "zeCommandListBeginGraphCaptureExt");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 235, &api_name));
  EXPECT_STREQ(api_name, "zeCommandListBeginCaptureIntoGraphExt");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 236, &api_name));
  EXPECT_STREQ(api_name, "zeCommandListIsGraphCaptureEnabledExt");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 237, &api_name));
  EXPECT_STREQ(api_name, "zeCommandListEndGraphCaptureExt");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 238, &api_name));
  EXPECT_STREQ(api_name, "zeCommandListGetGraphExt");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 239, &api_name));
  EXPECT_STREQ(api_name, "zeCommandListAppendGraphExt");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 240, &api_name));
  EXPECT_STREQ(api_name, "zeCommandListAppendHostFunction");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 241, &api_name));
  EXPECT_STREQ(api_name, "zeEventGetCounterBasedFlags");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 242, &api_name));
  EXPECT_STREQ(api_name, "zeExecutableGraphGetSourceGraphExt");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 243, &api_name));
  EXPECT_STREQ(api_name, "zeExecutableGraphDestroyExt");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 244, &api_name));
  EXPECT_STREQ(api_name, "zeGraphCreateExt");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 245, &api_name));
  EXPECT_STREQ(api_name, "zeGraphGetPrimaryCommandListExt");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 246, &api_name));
  EXPECT_STREQ(api_name, "zeGraphSetDestructionCallbackExt");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 247, &api_name));
  EXPECT_STREQ(api_name, "zeGraphInstantiateExt");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 248, &api_name));
  EXPECT_STREQ(api_name, "zeGraphIsEmptyExt");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 249, &api_name));
  EXPECT_STREQ(api_name, "zeGraphDumpContentsExt");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 250, &api_name));
  EXPECT_STREQ(api_name, "zeGraphDestroyExt");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 251, &api_name));
  EXPECT_STREQ(api_name, "zeDeviceGetCompilerInfo");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 252, &api_name));
  EXPECT_STREQ(api_name, "zeDeviceGetCompilerInfoSupported");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 253, &api_name));
  EXPECT_STREQ(api_name, "zeCommandQueueSetPriorityExt");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 254, &api_name));
  EXPECT_STREQ(api_name, "zeCommandQueueSetQosExt");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 255, &api_name));
  EXPECT_STREQ(api_name, "zeCommandQueueGetQosExt");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 256, &api_name));
  EXPECT_STREQ(api_name, "zeCommandQueueSignalExternalSemaphoreExt");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 257, &api_name));
  EXPECT_STREQ(api_name, "zeCommandQueueWaitExternalSemaphoreExt");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 258, &api_name));
  EXPECT_STREQ(api_name, "zeCommandListAppendSignalEventWithParameters");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 259, &api_name));
  EXPECT_STREQ(api_name, "zeCommandListAppendWaitOnEventsWithParameters");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 260, &api_name));
  EXPECT_STREQ(api_name, "zeCommandListVisitExt");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 261, &api_name));
  EXPECT_STREQ(api_name, "zeCommandListGetNextCommandIdExt");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 262, &api_name));
  EXPECT_STREQ(api_name, "zeCommandListGetNextCommandIdWithKernelsExt");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 263, &api_name));
  EXPECT_STREQ(api_name, "zeCommandListUpdateMutableCommandsExt");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 264, &api_name));
  EXPECT_STREQ(api_name, "zeCommandListIsMutableExt");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 265, &api_name));
  EXPECT_STREQ(api_name, "zeCommandListUpdateMutableCommandSignalEventExt");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 266, &api_name));
  EXPECT_STREQ(api_name, "zeCommandListUpdateMutableCommandWaitEventsExt");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 267, &api_name));
  EXPECT_STREQ(api_name, "zeCommandListUpdateMutableCommandKernelsExt");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 268, &api_name));
  EXPECT_STREQ(api_name, "zeKernelGetModuleHandle");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 269, &api_name));
  EXPECT_STREQ(api_name, "zeModuleGetDeviceHandle");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 270, &api_name));
  EXPECT_STREQ(api_name, "zeGraphPauseCaptureExt");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 271, &api_name));
  EXPECT_STREQ(api_name, "zeGraphResumeCaptureExt");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 272, &api_name));
  EXPECT_STREQ(api_name, "zeGraphGetIdExt");
  PTI_CHECK_SUCCESS(ptiViewGetApiIdName(pti_api_group_id::PTI_API_GROUP_LEVELZERO, 273, &api_name));
  EXPECT_STREQ(api_name, "zeGraphVisitExt");
}

// Force failure of granular api with incorrect api_ids and ensure error code returned.
TEST_F(ClassApiFixtureTest, ValidateSetApiTracingFailure) {
  constexpr auto kInvalidApiId = 3'000;
  pti_result status = ptiViewEnableRuntimeApi(1, pti_api_group_id::PTI_API_GROUP_SYCL,
                                              static_cast<pti_api_id_runtime_sycl>(kInvalidApiId));
  EXPECT_EQ(status, pti_result::PTI_ERROR_BAD_API_ID);
  status = ptiViewEnableDriverApi(1, pti_api_group_id::PTI_API_GROUP_LEVELZERO,
                                  static_cast<pti_api_id_driver_levelzero>(kInvalidApiId));
  EXPECT_EQ(status, pti_result::PTI_ERROR_BAD_API_ID);
  status = ptiViewEnableDriverApi(1, pti_api_group_id::PTI_API_GROUP_OPENCL,
                                  static_cast<pti_api_id_driver_levelzero>(kInvalidApiId));
  EXPECT_EQ(status, pti_result::PTI_ERROR_NOT_IMPLEMENTED);
}

INSTANTIATE_TEST_SUITE_P(
    ClassTests, ClassApiFixtureTest,
    ::testing::Values(std::make_tuple(true, true, true), std::make_tuple(true, true, false),
                      std::make_tuple(false, true, true), std::make_tuple(false, true, false),
                      std::make_tuple(true, false, true), std::make_tuple(true, false, false),
                      std::make_tuple(false, false, true), std::make_tuple(false, false, false)),

    [](const testing::TestParamInfo<ClassApiFixtureTest::ParamType>& info) {
      return fmt::format("Use_ClassAPI_{}_Use_All_Classes_{}_Use_All_Groups_{}",
                         std::get<0>(info.param) ? "On" : "Off",
                         std::get<1>(info.param) ? "On" : "Off",
                         std::get<2>(info.param) ? "On" : "Off");
    });
