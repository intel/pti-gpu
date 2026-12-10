//==============================================================
// Copyright © Intel Corporation

// SPDX-License-Identifier: MIT
// =============================================================
// GEMM Metrics Scope Test Fixture
//==============================================================

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <functional>
#include <initializer_list>
#include <iomanip>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <sycl/ext/oneapi/backend/level_zero.hpp>
#include <sycl/sycl.hpp>
#include <thread>
#include <vector>

#include "metrics/metrics_handler.h"
#include "metrics_utils.h"
#include "pti/pti_metrics_scope.h"
#include "utils.h"
#include "utils/test_helpers.h"

struct OverheadTestStats {
  uint64_t total_overhead_ns = 0;
  uint64_t total_count = 0;
  std::vector<pti_view_record_overhead> overhead_records;

  size_t kernel_record_count = 0;
  size_t mem_copy_record_count = 0;
  size_t runtime_api_record_count = 0;
  size_t invalid_record_count = 0;

  void Reset() {
    total_overhead_ns = 0;
    total_count = 0;
    overhead_records.clear();
    kernel_record_count = 0;
    mem_copy_record_count = 0;
    runtime_api_record_count = 0;
    invalid_record_count = 0;
  }
};

// Forward declarations for callback functions
void ProcessViewBufferWithOverhead(unsigned char* buf, std::size_t buf_size,
                                   std::size_t used_bytes);
void ProvideBufferWithOverhead(unsigned char** buf, std::size_t* buf_size);

namespace {

enum class TestType {
  kRunAll = 0,
};

#define A_VALUE 0.128f
#define B_VALUE 0.256f
#define MAX_EPS 1.0e-4f

const unsigned max_size = 8192;
const unsigned min_size = 32;

std::vector<pti_device_properties_t> devices;
std::vector<pti_metrics_group_properties_t> metric_groups;

static float Check(const std::vector<float>& a, float value) {
  assert(value > MAX_EPS);

  float eps = 0.0f;
  for (size_t i = 0; i < a.size(); ++i) {
    eps += std::fabs((a[i] - value) / value);
  }

  return eps / a.size();
}

// GEMM kernel function - exact copy from main_metrics_scope.cc
void GEMM(const float* a, const float* b, float* c, unsigned size, sycl::id<2> id) {
  int i = id.get(0);
  int j = id.get(1);
  float sum = 0.0f;
  for (unsigned k = 0; k < size; ++k) {
    sum += a[i * size + k] * b[k * size + j];
  }
  c[i * size + j] = sum;
}

static float RunAndCheck(sycl::queue& queue, const std::vector<float>& a,
                         const std::vector<float>& b, std::vector<float>& c, unsigned size,
                         float expected_result) {
  assert(size > 0);
  assert(a.size() == size * size);
  assert(b.size() == size * size);
  assert(c.size() == size * size);

  try {
    sycl::buffer<float, 1> a_buf(a.data(), a.size());
    sycl::buffer<float, 1> b_buf(b.data(), b.size());
    sycl::buffer<float, 1> c_buf(c.data(), c.size());

    [[maybe_unused]] sycl::event event = queue.submit([&](sycl::handler& cgh) {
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
    std::cout << "[ERROR] " << e.what() << std::endl;
    throw;
  }

  std::cout << "Matrix multiplication done. Checking result.." << std::endl;

  return Check(c, expected_result);
}

static void Compute(sycl::queue& queue, const std::vector<float>& a, const std::vector<float>& b,
                    std::vector<float>& c, unsigned size, unsigned repeat_count,
                    float expected_result) {
  for (unsigned i = 0; i < repeat_count; ++i) {
    float eps = RunAndCheck(queue, a, b, c, size, expected_result);
    std::cout << "Results are " << ((eps < MAX_EPS) ? "" : "IN") << "CORRECT with accuracy: " << eps
              << std::endl;
  }
}

void RunGemm(unsigned size = 1024, unsigned repeat_count = 1,
             const sycl::device* target_device = nullptr) {
  sycl::device dev;

  try {
    dev = (target_device != nullptr) ? *target_device : sycl::device(sycl::gpu_selector_v);

    // Clamp size to valid range
    size = (size < min_size) ? min_size : (size > max_size) ? max_size : size;
  } catch (...) {
    std::cerr << "Error: Failed to get GPU device" << std::endl;
    return;
  }

  sycl::property_list prop_list{sycl::property::queue::in_order()};
  sycl::queue queue(dev, sycl::async_handler{}, prop_list);

  std::cout << "DPC++ Matrix Multiplication (matrix size: " << size << " x " << size << ", repeats "
            << repeat_count << " times)" << std::endl;
  std::cout << "Target device: "
            << queue.get_info<sycl::info::queue::device>().get_info<sycl::info::device::name>()
            << std::endl;

  std::vector<float> a(size * size, A_VALUE);
  std::vector<float> b(size * size, B_VALUE);
  std::vector<float> c(size * size, 0.0f);

  try {
    auto start = std::chrono::steady_clock::now();
    float expected_result = A_VALUE * B_VALUE * size;
    Compute(queue, a, b, c, size, repeat_count, expected_result);
    auto end = std::chrono::steady_clock::now();
    std::chrono::duration<float> time = end - start;
    std::cout << "Total execution time: " << time.count() << " sec" << std::endl;

  } catch (const sycl::exception& e) {
    std::cerr << "Error: Exception while executing SYCL " << e.what() << '\n';
    std::cerr << "\tError code: " << e.code().value() << "\n\tCategory: " << e.category().name()
              << "\n\tMessage: " << e.code().message() << '\n';
    throw;
  } catch (const std::exception& e) {
    std::cerr << "Error: Exception caught " << e.what() << '\n';
    throw;
  } catch (...) {
    std::cerr << "Error: Unknown exception caught." << '\n';
    throw;
  }
}

zet_metric_group_handle_t FindEventBasedMetricGroup(ze_device_handle_t device) {
  uint32_t group_count = 0;
  if (zetMetricGroupGet(device, &group_count, nullptr) != ZE_RESULT_SUCCESS || group_count == 0) {
    return nullptr;
  }

  std::vector<zet_metric_group_handle_t> groups(group_count);
  if (zetMetricGroupGet(device, &group_count, groups.data()) != ZE_RESULT_SUCCESS) {
    return nullptr;
  }

  for (auto* group : groups) {
    zet_metric_group_properties_t props = {};
    props.stype = ZET_STRUCTURE_TYPE_METRIC_GROUP_PROPERTIES;
    if (zetMetricGroupGetProperties(group, &props) == ZE_RESULT_SUCCESS &&
        (props.samplingType & ZET_METRIC_GROUP_SAMPLING_TYPE_FLAG_EVENT_BASED) != 0) {
      return group;
    }
  }
  return nullptr;
}
}  // namespace

std::optional<sycl::device> FindSyclDeviceForPtiHandle(pti_device_handle_t pti_handle);

class GemmMetricsScopeFixtureTest : public ::testing::Test {
 public:
  inline static OverheadTestStats overhead_stats;

 protected:
  bool metrics_enabled_by_setup_ = false;

  void SetUp() override {
    // Enable metrics first - required before calling ptiMetricsGetDevices
    bool metrics_already_enabled = (utils::GetEnv("ZET_ENABLE_METRICS") == "1");
    if (!metrics_already_enabled) {
      auto status = ptiMetricsEnable(nullptr);
      if (status != PTI_SUCCESS) {
        GTEST_SKIP() << "Metrics cannot be enabled. ptiMetricsEnable() returned: " << status;
      }
      metrics_enabled_by_setup_ = true;
    }

    uint32_t device_count = 0;
    pti_result result = PTI_SUCCESS;
    result = ptiMetricsGetDevices(nullptr, &device_count);
    if (result != PTI_SUCCESS) {
      std::cout << "Failed to get devices count" << std::endl;
    }

    devices.resize(device_count);
    result = ptiMetricsGetDevices(devices.data(), &device_count);
    if (result != PTI_SUCCESS) {
      std::cout << "Failed to get devices" << std::endl;
    }

    if (devices.size() > 0) {
      // Get groups for the first device
      uint32_t group_count = 0;
      uint32_t device_idx = 0;
      result = ptiMetricsGetMetricGroups(devices.at(device_idx)._handle, nullptr, &group_count);
      if (result != PTI_SUCCESS) {
        std::cout << "Failed to get metric group count" << std::endl;
      }

      metric_groups.resize(group_count);
      result = ptiMetricsGetMetricGroups(devices.at(device_idx)._handle, metric_groups.data(),
                                         &group_count);
      if (result != PTI_SUCCESS) {
        std::cout << "Failed to get metric groups" << std::endl;
      }
    }

    EXPECT_EQ(ptiViewSetCallbacks(ProvideBufferWithOverhead, ProcessViewBufferWithOverhead),
              PTI_SUCCESS);

    EXPECT_EQ(ptiViewEnable(PTI_VIEW_DEVICE_GPU_KERNEL), PTI_SUCCESS);
    EXPECT_EQ(ptiViewEnable(PTI_VIEW_DEVICE_GPU_MEM_COPY), PTI_SUCCESS);
    EXPECT_EQ(ptiViewEnable(PTI_VIEW_RUNTIME_API), PTI_SUCCESS);
  }

  void TearDown() override {
    devices.clear();
    metric_groups.clear();

    EXPECT_EQ(ptiViewDisable(PTI_VIEW_DEVICE_GPU_KERNEL), PTI_SUCCESS);
    EXPECT_EQ(ptiViewDisable(PTI_VIEW_DEVICE_GPU_MEM_COPY), PTI_SUCCESS);
    EXPECT_EQ(ptiViewDisable(PTI_VIEW_RUNTIME_API), PTI_SUCCESS);
    EXPECT_EQ(ptiFlushAllViews(), PTI_SUCCESS);

    if (metrics_enabled_by_setup_) {
      ptiMetricsDisable(nullptr);
      metrics_enabled_by_setup_ = false;
    }
  }

  // Sets *configured to true only on success. Callers cannot use IsSkipped(): it is false once
  // the test has any failure, even after GTEST_SKIP().
  void ConfigureOrSkipIfNonUniformImpl(bool* configured, pti_scope_collection_handle_t scope_handle,
                                       pti_device_handle_t* device_handles, uint32_t device_count,
                                       const char** metric_names, uint32_t metric_count) {
    *configured = false;
    pti_result result =
        ptiMetricsScopeConfigure(scope_handle, PTI_METRICS_SCOPE_AUTO_KERNEL, device_handles,
                                 device_count, metric_names, metric_count);
    if (result == PTI_ERROR_METRICS_SCOPE_DEVICE_TYPE_NOT_UNIFORM) {
      EXPECT_EQ(PTI_SUCCESS, ptiMetricsScopeDisable(scope_handle));
      std::ostringstream oss;
      oss << "Devices not uniform on this host. Configured devices:";
      const uint32_t count =
          (device_handles == nullptr) ? static_cast<uint32_t>(devices.size()) : device_count;
      for (uint32_t i = 0; i < count; ++i) {
        pti_device_handle_t h =
            (device_handles == nullptr) ? devices.at(i)._handle : device_handles[i];
        const char* model = "<unknown>";
        for (const auto& d : devices) {
          if (d._handle == h) {
            model = d._model_name;
            break;
          }
        }
        oss << "\n  [" << i << "] handle=" << h << " model=" << model;
      }
      GTEST_SKIP() << oss.str();
    }
    ASSERT_EQ(PTI_SUCCESS, result) << "Configure failed: " << result;
    *configured = true;
  }

  void RunGemmThreadsPerDevice(int threads_per_device, int kernels_per_thread,
                               const std::vector<pti_device_handle_t>& target_devices) {
    const int num_threads = threads_per_device * static_cast<int>(target_devices.size());
    std::atomic<bool> all_ready{false};
    std::atomic<int> ready_count{0};
    std::vector<std::thread> workers;
    std::vector<std::exception_ptr> thread_exceptions(num_threads);

    for (int t = 0; t < num_threads; ++t) {
      pti_device_handle_t target_pti = target_devices.at(t / threads_per_device);
      auto match = FindSyclDeviceForPtiHandle(target_pti);
      ASSERT_TRUE(match.has_value())
          << "Could not map pti_device_handle to sycl::device for thread " << t;
      workers.emplace_back([&, t, sycl_dev = *match, kernels_per_thread]() {
        try {
          ready_count.fetch_add(1);
          while (!all_ready.load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
          }
          for (int k = 0; k < kernels_per_thread; ++k) {
            RunGemm(128, 1, &sycl_dev);
          }
        } catch (...) {
          thread_exceptions.at(t) = std::current_exception();
        }
      });
    }

    while (ready_count.load() < num_threads) {
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    all_ready.store(true);
    for (auto& w : workers) {
      w.join();
    }

    for (int t = 0; t < num_threads; ++t) {
      if (thread_exceptions.at(t)) {
        try {
          std::rethrow_exception(thread_exceptions.at(t));
        } catch (const std::exception& e) {
          ADD_FAILURE() << "Thread " << t << " threw: " << e.what();
        }
      }
    }
  }

  size_t IterateBuffersCheckDevices(pti_scope_collection_handle_t scope_handle,
                                    const std::set<pti_device_handle_t>& expected_devices,
                                    std::set<pti_device_handle_t>& seen_devices) {
    size_t buffer_count = 0;
    EXPECT_EQ(PTI_SUCCESS, ptiMetricsScopeGetCollectionBuffersCount(scope_handle, &buffer_count));

    size_t total_records = 0;
    for (size_t i = 0; i < buffer_count; ++i) {
      void* buffer = nullptr;
      size_t actual_size = 0;
      EXPECT_EQ(PTI_SUCCESS,
                ptiMetricsScopeGetCollectionBuffer(scope_handle, i, &buffer, &actual_size));
      pti_metrics_scope_collection_buffer_properties_t bprops;
      bprops._struct_size = sizeof(bprops);
      EXPECT_EQ(PTI_SUCCESS,
                ptiMetricsScopeGetCollectionBufferProperties(scope_handle, buffer, &bprops));
      // Every profiled device has a buffer; the workload may not have used all of them
      if (bprops._num_scopes == 0) {
        continue;
      }
      EXPECT_EQ(expected_devices.count(bprops._device_handle), 1u)
          << "Buffer " << i << " has unexpected device handle " << bprops._device_handle;
      seen_devices.insert(bprops._device_handle);
      EXPECT_GE(bprops._num_scopes, 1u);
      total_records += bprops._num_scopes;
    }
    return total_records;
  }
};

class GemmMetricsScopeMultiDeviceFixtureTest : public GemmMetricsScopeFixtureTest {
 protected:
  void SetUp() override {
    GemmMetricsScopeFixtureTest::SetUp();
    if (devices.size() < 2) {
      GTEST_SKIP() << "Need at least 2 devices";
    }
  }
};

// GTEST_SKIP() and ASSERT_*() only return from the helper, so the test body has to return too.
#define CONFIGURE_OR_SKIP_IF_NON_UNIFORM(...)                     \
  do {                                                            \
    bool configured_ok = false;                                   \
    ConfigureOrSkipIfNonUniformImpl(&configured_ok, __VA_ARGS__); \
    if (!configured_ok) {                                         \
      return;                                                     \
    }                                                             \
  } while (0)

// Overhead tracking Callbacks
void ProcessViewBufferWithOverhead(unsigned char* buf, std::size_t /*buf_size*/,
                                   std::size_t used_bytes) {
  if (!buf || used_bytes == 0) {
    if (buf) delete[] buf;
    return;
  }

  pti_view_record_base* record = nullptr;
  pti_result result = ptiViewGetNextRecord(buf, used_bytes, &record);

  while (result == PTI_SUCCESS) {
    if (record->_view_kind == PTI_VIEW_INVALID) {
      std::cerr << "ERROR: Received PTI_VIEW_INVALID record in callback" << std::endl;
      GemmMetricsScopeFixtureTest::overhead_stats.invalid_record_count++;
    } else if (record->_view_kind == PTI_VIEW_COLLECTION_OVERHEAD) {
      auto* overhead_rec = reinterpret_cast<pti_view_record_overhead*>(record);

      GemmMetricsScopeFixtureTest::overhead_stats.overhead_records.push_back(*overhead_rec);

      GemmMetricsScopeFixtureTest::overhead_stats.total_overhead_ns +=
          overhead_rec->_overhead_duration_ns;
      GemmMetricsScopeFixtureTest::overhead_stats.total_count += overhead_rec->_overhead_count;

    } else if (record->_view_kind == PTI_VIEW_DEVICE_GPU_KERNEL) {
      GemmMetricsScopeFixtureTest::overhead_stats.kernel_record_count++;
    } else if (record->_view_kind == PTI_VIEW_DEVICE_GPU_MEM_COPY) {
      GemmMetricsScopeFixtureTest::overhead_stats.mem_copy_record_count++;
    } else if (record->_view_kind == PTI_VIEW_RUNTIME_API) {
      GemmMetricsScopeFixtureTest::overhead_stats.runtime_api_record_count++;
    } else {
      std::cerr << "WARNING: Received unexpected record kind " << record->_view_kind
                << " in callback" << std::endl;
    }

    result = ptiViewGetNextRecord(buf, used_bytes, &record);
  }

  delete[] buf;
}

static std::size_t SizeOfLargestViewRecord() {
  return (std::max)((std::max)(sizeof(pti_view_record_overhead), sizeof(pti_view_record_kernel)),
                    (std::max)(sizeof(pti_view_record_memory_copy), sizeof(pti_view_record_api)));
}

void ProvideBufferWithOverhead(unsigned char** buf, std::size_t* buf_size) {
  std::size_t record_size = SizeOfLargestViewRecord();
  if (record_size == 0) {
    record_size = sizeof(pti_view_record_overhead);
  }
  *buf_size = record_size * 1000;
  *buf = new unsigned char[*buf_size];
  if (!*buf) {
    std::cerr << "Failed to allocate buffer of size " << *buf_size << " bytes" << std::endl;
    std::abort();
  }
}

// ============================================================================
// PARAMETERIZED TESTS
// ============================================================================

// Every public Metrics Scope API call must return PTI_ERROR_BAD_ARGUMENT when
// the scope handle (or its output handle pointer) is null.
TEST_F(GemmMetricsScopeFixtureTest, NullHandleAcrossApi) {
  EXPECT_EQ(ptiMetricsScopeEnable(nullptr), PTI_ERROR_BAD_ARGUMENT);
  EXPECT_EQ(ptiMetricsScopeDisable(nullptr), PTI_ERROR_BAD_ARGUMENT);
  EXPECT_EQ(ptiMetricsScopeStartCollection(nullptr), PTI_ERROR_BAD_ARGUMENT);
  EXPECT_EQ(ptiMetricsScopeStopCollection(nullptr), PTI_ERROR_BAD_ARGUMENT);
  EXPECT_EQ(ptiMetricsScopeSetCollectionBufferSize(nullptr, 1024), PTI_ERROR_BAD_ARGUMENT);

  void* dummy_collection_buffer = reinterpret_cast<void*>(0x1000);
  void* dummy_metrics_buffer = reinterpret_cast<void*>(0x2000);
  size_t size = 0;
  size_t count = 0;
  EXPECT_EQ(ptiMetricsScopeQueryMetricsBufferSize(nullptr, dummy_collection_buffer, &size, &count),
            PTI_ERROR_BAD_ARGUMENT);
  EXPECT_EQ(ptiMetricsScopeCalculateMetrics(nullptr, dummy_collection_buffer, dummy_metrics_buffer,
                                            1024, &count),
            PTI_ERROR_BAD_ARGUMENT);
}

// Helper functions to detect device types
bool hasPVCDevice() {
  for (const auto& device : devices) {
    std::string device_name = device._model_name;  // Assuming device has a name field
    if (device_name.find("Data Center GPU") != std::string::npos ||
        device_name.find("1100") != std::string::npos ||
        device_name.find("1500") != std::string::npos) {
      return true;
    }
  }
  return false;
}

bool hasBMGDevice() {
  for (const auto& device : devices) {
    std::string device_name = device._model_name;  // Assuming device has a name field
    if (device_name.find("B570") != std::string::npos ||
        device_name.find("B580") != std::string::npos) {
      return true;
    }
  }
  return false;
}

// Parameter structure for metric configuration tests
struct MetricConfigTestParam {
  std::vector<std::string> metric_names;
  std::vector<pti_result> expected_results;
  std::string test_description;
  std::string device_type;  // "PVC", "BMG", or "ANY"

  MetricConfigTestParam(std::vector<std::string> names, std::vector<pti_result> results,
                        std::string desc, std::string dev_type = "ANY")
      : metric_names(std::move(names)),
        expected_results(std::move(results)),
        test_description(std::move(desc)),
        device_type(std::move(dev_type)) {}
};

template <typename... Names>
std::vector<std::string> MetricNames(Names... names) {
  std::vector<std::string> list;
  (list.emplace_back(names), ...);
  return list;
}

void PrintTo(const MetricConfigTestParam& param, std::ostream* os) {
  *os << param.test_description;
}

class GemmMetricsScopeConfigureTest : public GemmMetricsScopeFixtureTest,
                                      public ::testing::WithParamInterface<MetricConfigTestParam> {
};

TEST_P(GemmMetricsScopeConfigureTest, ScopeConfigureWithVariousMetrics) {
  const auto& param = GetParam();

  // Skip device-specific tests if required devices not available
  if (param.device_type == "PVC" && !hasPVCDevice()) {
    GTEST_SKIP() << "Skipping PVC-specific test - no PVC devices available";
  }
  if (param.device_type == "BMG" && !hasBMGDevice()) {
    GTEST_SKIP() << "Skipping BMG-specific test - no BMG devices available";
  }

  pti_scope_collection_handle_t scope_handle = nullptr;
  EXPECT_EQ(ptiMetricsScopeEnable(&scope_handle), PTI_SUCCESS);

  pti_device_handle_t device = devices.size() > 0 ? devices.at(0)._handle : nullptr;

  // Convert string vector to const char* array
  std::vector<const char*> metric_names_cstr;
  metric_names_cstr.reserve(param.metric_names.size());
  for (const auto& name : param.metric_names) {
    metric_names_cstr.push_back(name.c_str());
  }

  pti_result result = ptiMetricsScopeConfigure(scope_handle, PTI_METRICS_SCOPE_AUTO_KERNEL, &device,
                                               1, metric_names_cstr.data(),
                                               static_cast<uint32_t>(metric_names_cstr.size()));

  // Check if result matches any of the expected results
  bool result_matches = std::find(param.expected_results.begin(), param.expected_results.end(),
                                  result) != param.expected_results.end();

  EXPECT_TRUE(result_matches) << "Test: " << param.test_description << "\nActual result: " << result
                              << "\nExpected one of: ";

  if (!result_matches) {
    for (size_t i = 0; i < param.expected_results.size(); ++i) {
      std::cout << param.expected_results[i];
      if (i < param.expected_results.size() - 1) std::cout << ", ";
    }
    std::cout << std::endl;
  }

  EXPECT_EQ(ptiMetricsScopeDisable(scope_handle), PTI_SUCCESS);
}

INSTANTIATE_TEST_SUITE_P(
    Configuration, GemmMetricsScopeConfigureTest,
    ::testing::Values(
        MetricConfigTestParam(MetricNames("InvalidMetricName"),
                              {PTI_ERROR_METRICS_SCOPE_METRIC_NOT_FOUND},
                              "Single invalid metric name"),
        MetricConfigTestParam(MetricNames("InvalidMetric1", "InvalidMetric2"),
                              {PTI_ERROR_METRICS_SCOPE_METRIC_NOT_FOUND},
                              "Multiple invalid metric names"),
        MetricConfigTestParam(MetricNames("SYSMEM_BYTE_READ", "SLM_BYTE_READ",
                                          "LOAD_STORE_CACHE_BYTE_WRITE"),
                              {PTI_ERROR_METRICS_SCOPE_NOT_A_SINGLE_GROUP},
                              "Metrics from different groups PVC", "PVC"),
        MetricConfigTestParam(MetricNames("RENDER_CACHE_HIT", "COMPRESSOR_INPUT", "URB_READ"),
                              {PTI_ERROR_METRICS_SCOPE_NOT_A_SINGLE_GROUP},
                              "Metrics from different groups BMG", "BMG"),
        MetricConfigTestParam(MetricNames("GpuTime", "GpuCoreClocks", "AvgGpuCoreFrequencyMHz",
                                          "XVE_INST_EXECUTED_ALU0_ALL_UTILIZATION", "XVE_ACTIVE",
                                          "XVE_STALL"),
                              {PTI_SUCCESS}, "Valid metrics from ComputeBasic group"),
        MetricConfigTestParam(MetricNames("GpuTime"), {PTI_SUCCESS}, "Single valid metric"),
        MetricConfigTestParam(MetricNames("GpuTime", "GpuCoreClocks", "AvgGpuCoreFrequencyMHz",
                                          "Counter5"),
                              {PTI_SUCCESS}, "Valid metrics from TestOa group PVC", "PVC"),
        MetricConfigTestParam(MetricNames("GpuTime", "GpuCoreClocks", "AvgGpuCoreFrequencyMHz",
                                          "TEST_EVENT1_CYCLES_AVERAGE"),
                              {PTI_SUCCESS}, "Valid metrics from TestOa group BMG", "BMG"),
        MetricConfigTestParam(MetricNames("GpuTime", "InvalidMetric"),
                              {PTI_ERROR_METRICS_SCOPE_METRIC_NOT_FOUND},
                              "Mix of valid and invalid metrics"),
        MetricConfigTestParam(MetricNames(""), {PTI_ERROR_BAD_ARGUMENT}, "Empty metric name"),
        MetricConfigTestParam(MetricNames("gputime", "gpuCoreclocks"),
                              {PTI_ERROR_METRICS_SCOPE_METRIC_NOT_FOUND}, "Case sensitivity test")),
    [](const ::testing::TestParamInfo<MetricConfigTestParam>& info) {
      std::string name = info.param.test_description;
      std::replace_if(name.begin(), name.end(), [](char c) { return !std::isalnum(c); }, '_');
      name.erase(std::unique(name.begin(), name.end(),
                             [](char a, char b) { return a == '_' && b == '_'; }),
                 name.end());
      if (!name.empty() && name.front() == '_') name.erase(0, 1);
      if (!name.empty() && name.back() == '_') name.pop_back();
      return name;
    });

// Parameter structure for buffer size tests
struct BufferSizeTestParam {
  size_t buffer_size;
  pti_result expected_result;
  std::string description;

  BufferSizeTestParam(size_t size, pti_result result, std::string desc)
      : buffer_size(size), expected_result(result), description(std::move(desc)) {}
};

void PrintTo(const BufferSizeTestParam& param, std::ostream* os) { *os << param.description; }

class GemmMetricsScopeBufferSizeTest : public GemmMetricsScopeFixtureTest,
                                       public ::testing::WithParamInterface<BufferSizeTestParam> {};

TEST_P(GemmMetricsScopeBufferSizeTest, ScopeSetBufferSizeVariations) {
  const auto& param = GetParam();

  pti_scope_collection_handle_t scope_handle = nullptr;
  EXPECT_EQ(ptiMetricsScopeEnable(&scope_handle), PTI_SUCCESS);

  // Configure with valid metrics first
  pti_device_handle_t device = devices.size() > 0 ? devices.at(0)._handle : nullptr;
  auto kMetricNames = std::array{"GpuTime", "GpuCoreClocks"};
  const auto metric_count = static_cast<uint32_t>(kMetricNames.size());

  pti_result config_result = ptiMetricsScopeConfigure(
      scope_handle, PTI_METRICS_SCOPE_AUTO_KERNEL, &device, 1, kMetricNames.data(), metric_count);

  if (config_result == PTI_SUCCESS) {
    pti_result result = ptiMetricsScopeSetCollectionBufferSize(scope_handle, param.buffer_size);
    EXPECT_EQ(result, param.expected_result)
        << "Buffer size test: " << param.description << " with size " << param.buffer_size;
  } else {
    std::cout << "Skipping buffer size test due to configuration failure" << std::endl;
  }

  EXPECT_EQ(ptiMetricsScopeDisable(scope_handle), PTI_SUCCESS);
}

INSTANTIATE_TEST_SUITE_P(
    BufferSize, GemmMetricsScopeBufferSizeTest,
    ::testing::Values(BufferSizeTestParam(0, PTI_SUCCESS, "Zero_buffer_size"),
                      BufferSizeTestParam(1, PTI_SUCCESS, "Minimum_buffer_size"),
                      BufferSizeTestParam(1024, PTI_SUCCESS, "Standard_buffer_size"),
                      BufferSizeTestParam(1024 * 1024, PTI_SUCCESS, "Large_buffer_size"),
                      BufferSizeTestParam(SIZE_MAX, PTI_SUCCESS, "SIZE_MAX_clamped_to_1GB")),
    [](const ::testing::TestParamInfo<BufferSizeTestParam>& info) {
      return info.param.description + "_" + std::to_string(info.param.buffer_size);
    });

// Public Metrics Scope API calls must return PTI_ERROR_BAD_ARGUMENT when
// the scope handle is non-null but bogus (not produced by ptiMetricsScopeEnable).
TEST_F(GemmMetricsScopeFixtureTest, InvalidHandleAcrossApi) {
  pti_scope_collection_handle_t invalid_handle =
      reinterpret_cast<pti_scope_collection_handle_t>(0xDEADBEEF);
  EXPECT_EQ(ptiMetricsScopeDisable(invalid_handle), PTI_ERROR_BAD_ARGUMENT);
  EXPECT_EQ(ptiMetricsScopeStartCollection(invalid_handle), PTI_ERROR_BAD_ARGUMENT);
  EXPECT_EQ(ptiMetricsScopeStopCollection(invalid_handle), PTI_ERROR_BAD_ARGUMENT);
}

// ============================================================================
// REGULAR TESTS (Non-parameterized)
// ============================================================================

TEST_F(GemmMetricsScopeFixtureTest, GetDevices) {
  // SetUp has already enabled metrics (and TearDown releases that single reference).
  // Enabling again here would take a reference that nothing releases, leaving metrics
  // enabled on the device for every later test in this binary.
  uint32_t device_count = 0;
  EXPECT_EQ(ptiMetricsGetDevices(nullptr, &device_count), PTI_SUCCESS);
  EXPECT_NE(device_count, static_cast<uint32_t>(0));

  devices.resize(device_count);
  EXPECT_EQ(ptiMetricsGetDevices(devices.data(), &device_count), PTI_SUCCESS);
  EXPECT_NE(devices.empty(), true);
}

TEST_F(GemmMetricsScopeFixtureTest, GetMetricGroups) {
  for (size_t i = 0; i < devices.size(); i++) {
    uint32_t group_count = 0;
    EXPECT_EQ(ptiMetricsGetMetricGroups(devices.at(i)._handle, nullptr, &group_count), PTI_SUCCESS);
    EXPECT_NE(group_count, static_cast<uint32_t>(0));

    metric_groups.resize(group_count);
    EXPECT_EQ(ptiMetricsGetMetricGroups(devices.at(i)._handle, metric_groups.data(), &group_count),
              PTI_SUCCESS);
    EXPECT_NE(metric_groups.empty(), true);
  }
}

TEST_F(GemmMetricsScopeFixtureTest, ScopeEnableDisable) {
  pti_scope_collection_handle_t scope_handle = nullptr;

  EXPECT_EQ(ptiMetricsScopeEnable(&scope_handle), PTI_SUCCESS);
  EXPECT_NE(scope_handle, nullptr);

  EXPECT_EQ(ptiMetricsScopeDisable(scope_handle), PTI_SUCCESS);
}

TEST_F(GemmMetricsScopeFixtureTest, ScopeConfigureNullDevice) {
  pti_scope_collection_handle_t scope_handle = nullptr;
  EXPECT_EQ(ptiMetricsScopeEnable(&scope_handle), PTI_SUCCESS);

  auto kMetricNames = std::array{"GpuTime"};
  const auto metric_count = static_cast<uint32_t>(kMetricNames.size());

  EXPECT_EQ(ptiMetricsScopeConfigure(scope_handle, PTI_METRICS_SCOPE_AUTO_KERNEL, nullptr, 1,
                                     kMetricNames.data(), metric_count),
            PTI_ERROR_BAD_ARGUMENT);

  EXPECT_EQ(ptiMetricsScopeDisable(scope_handle), PTI_SUCCESS);
}

TEST_F(GemmMetricsScopeFixtureTest, ScopeConfigureZeroDevices) {
  pti_scope_collection_handle_t scope_handle = nullptr;
  EXPECT_EQ(ptiMetricsScopeEnable(&scope_handle), PTI_SUCCESS);

  pti_device_handle_t device = devices.size() > 0 ? devices.at(0)._handle : nullptr;
  auto kMetricNames = std::array{"GpuTime"};
  const auto metric_count = static_cast<uint32_t>(kMetricNames.size());

  EXPECT_EQ(ptiMetricsScopeConfigure(scope_handle, PTI_METRICS_SCOPE_AUTO_KERNEL, &device, 0,
                                     kMetricNames.data(), metric_count),
            PTI_ERROR_BAD_ARGUMENT);

  EXPECT_EQ(ptiMetricsScopeDisable(scope_handle), PTI_SUCCESS);
}

TEST_F(GemmMetricsScopeFixtureTest, ScopeConfigureAutoDetect_NullMetricNames_Rejected) {
  // ValidateConfigurationArguments rejects metric_names == nullptr, including in
  // auto-detect mode (device_count=0).

  pti_scope_collection_handle_t scope_handle = nullptr;
  EXPECT_EQ(ptiMetricsScopeEnable(&scope_handle), PTI_SUCCESS);

  // Auto-detect mode: devices_to_profile=nullptr, device_count=0, metric_names=nullptr.
  EXPECT_EQ(ptiMetricsScopeConfigure(scope_handle, PTI_METRICS_SCOPE_AUTO_KERNEL,
                                     /*devices=*/nullptr, /*device_count=*/0,
                                     /*metric_names=*/nullptr, /*metric_count=*/1),
            PTI_ERROR_BAD_ARGUMENT);

  EXPECT_EQ(ptiMetricsScopeDisable(scope_handle), PTI_SUCCESS);
}

TEST_F(GemmMetricsScopeFixtureTest, ScopeConfigureAutoDetect_ZeroMetrics_Rejected) {
  // ValidateConfigurationArguments rejects metric_count == 0, including in
  // auto-detect mode (device_count=0).

  pti_scope_collection_handle_t scope_handle = nullptr;
  EXPECT_EQ(ptiMetricsScopeEnable(&scope_handle), PTI_SUCCESS);

  auto kMetricNames = std::array{"GpuTime"};

  // Auto-detect mode: devices=nullptr, device_count=0, metrics_count=0.
  EXPECT_EQ(ptiMetricsScopeConfigure(scope_handle, PTI_METRICS_SCOPE_AUTO_KERNEL,
                                     /*devices=*/nullptr, /*device_count=*/0, kMetricNames.data(),
                                     /*metric_count=*/0),
            PTI_ERROR_BAD_ARGUMENT);

  EXPECT_EQ(ptiMetricsScopeDisable(scope_handle), PTI_SUCCESS);
}

TEST_F(GemmMetricsScopeFixtureTest, ScopeConfigureUserMode) {
  pti_scope_collection_handle_t scope_handle = nullptr;
  EXPECT_EQ(ptiMetricsScopeEnable(&scope_handle), PTI_SUCCESS);

  pti_device_handle_t device = devices.size() > 0 ? devices.at(0)._handle : nullptr;
  auto kMetricNames = std::array{"GpuTime"};
  const auto metric_count = static_cast<uint32_t>(kMetricNames.size());

  EXPECT_EQ(ptiMetricsScopeConfigure(scope_handle, PTI_METRICS_SCOPE_USER, &device, 1,
                                     kMetricNames.data(), metric_count),
            PTI_ERROR_NOT_IMPLEMENTED);

  EXPECT_EQ(ptiMetricsScopeDisable(scope_handle), PTI_SUCCESS);
}

TEST_F(GemmMetricsScopeFixtureTest, ScopeQueryBufferSizeNotConfigured) {
  pti_scope_collection_handle_t scope_handle = nullptr;
  EXPECT_EQ(ptiMetricsScopeEnable(&scope_handle), PTI_SUCCESS);

  size_t buffer_size = 0;
  EXPECT_EQ(ptiMetricsScopeQueryCollectionBufferSize(scope_handle, 100, &buffer_size),
            PTI_ERROR_METRICS_BAD_COLLECTION_CONFIGURATION);

  EXPECT_EQ(ptiMetricsScopeDisable(scope_handle), PTI_SUCCESS);
}

TEST_F(GemmMetricsScopeFixtureTest, ScopeSetBufferSizeNotConfigured) {
  pti_scope_collection_handle_t scope_handle = nullptr;
  EXPECT_EQ(ptiMetricsScopeEnable(&scope_handle), PTI_SUCCESS);

  EXPECT_EQ(ptiMetricsScopeSetCollectionBufferSize(scope_handle, 1024),
            PTI_ERROR_METRICS_BAD_COLLECTION_CONFIGURATION);

  EXPECT_EQ(ptiMetricsScopeDisable(scope_handle), PTI_SUCCESS);
}

TEST_F(GemmMetricsScopeFixtureTest, ScopeStartCollectionNotConfigured) {
  pti_scope_collection_handle_t scope_handle = nullptr;
  EXPECT_EQ(ptiMetricsScopeEnable(&scope_handle), PTI_SUCCESS);

  EXPECT_EQ(ptiMetricsScopeStartCollection(scope_handle),
            PTI_ERROR_METRICS_BAD_COLLECTION_CONFIGURATION);

  EXPECT_EQ(ptiMetricsScopeDisable(scope_handle), PTI_SUCCESS);
}

TEST_F(GemmMetricsScopeFixtureTest, ScopeStopCollectionNotStarted) {
  pti_scope_collection_handle_t scope_handle = nullptr;
  EXPECT_EQ(ptiMetricsScopeEnable(&scope_handle), PTI_SUCCESS);

  EXPECT_EQ(ptiMetricsScopeStopCollection(scope_handle), PTI_ERROR_METRICS_COLLECTION_NOT_ENABLED);

  EXPECT_EQ(ptiMetricsScopeDisable(scope_handle), PTI_SUCCESS);
}

TEST_F(GemmMetricsScopeFixtureTest, ScopeGetBuffersCountWhileActive) {
  pti_scope_collection_handle_t scope_handle = nullptr;
  EXPECT_EQ(ptiMetricsScopeEnable(&scope_handle), PTI_SUCCESS);

  // Configure with ComputeBasic metrics like in client.cc
  pti_device_handle_t device = devices.size() > 0 ? devices.at(0)._handle : nullptr;
  auto kMetricNames = std::array{"GpuTime",
                                 "GpuCoreClocks",
                                 "AvgGpuCoreFrequencyMHz",
                                 "XVE_INST_EXECUTED_ALU0_ALL_UTILIZATION",
                                 "XVE_ACTIVE",
                                 "XVE_STALL"};
  const auto metric_count = static_cast<uint32_t>(kMetricNames.size());

  pti_result config_result = ptiMetricsScopeConfigure(
      scope_handle, PTI_METRICS_SCOPE_AUTO_KERNEL, &device, 1, kMetricNames.data(), metric_count);

  if (config_result == PTI_SUCCESS) {
    // Set buffer size
    EXPECT_EQ(ptiMetricsScopeSetCollectionBufferSize(scope_handle, 1024), PTI_SUCCESS);

    // Start collection
    EXPECT_EQ(ptiMetricsScopeStartCollection(scope_handle), PTI_SUCCESS);

    size_t buffer_count = 0;
    EXPECT_EQ(ptiMetricsScopeGetCollectionBuffersCount(scope_handle, &buffer_count),
              PTI_ERROR_METRICS_SCOPE_COLLECTION_NOT_STOPPED);

    EXPECT_EQ(ptiMetricsScopeStopCollection(scope_handle), PTI_SUCCESS);
  }

  EXPECT_EQ(ptiMetricsScopeDisable(scope_handle), PTI_SUCCESS);
}

TEST_F(GemmMetricsScopeFixtureTest, ScopeGetCollectionBufferNullParams) {
  pti_scope_collection_handle_t scope_handle = nullptr;
  EXPECT_EQ(ptiMetricsScopeEnable(&scope_handle), PTI_SUCCESS);

  void* buffer = nullptr;
  size_t buffer_size = 0;
  EXPECT_EQ(ptiMetricsScopeGetCollectionBuffer(nullptr, 0, &buffer, &buffer_size),
            PTI_ERROR_BAD_ARGUMENT);
  EXPECT_EQ(ptiMetricsScopeGetCollectionBuffer(scope_handle, 0, nullptr, &buffer_size),
            PTI_ERROR_BAD_ARGUMENT);
  EXPECT_EQ(ptiMetricsScopeGetCollectionBuffer(scope_handle, 0, &buffer, nullptr),
            PTI_ERROR_BAD_ARGUMENT);

  EXPECT_EQ(ptiMetricsScopeDisable(scope_handle), PTI_SUCCESS);
}

TEST_F(GemmMetricsScopeFixtureTest, ScopeGetBufferPropertiesNullParams) {
  pti_scope_collection_handle_t scope_handle = nullptr;
  EXPECT_EQ(ptiMetricsScopeEnable(&scope_handle), PTI_SUCCESS);

  void* buffer = reinterpret_cast<void*>(0x1000);
  pti_metrics_scope_collection_buffer_properties_t props;
  // indeed wrong value of _struct_size in purpose: smaller than any released version
  props._struct_size =
      offsetof(pti_metrics_scope_collection_buffer_properties_t, _metric_group_name);
  EXPECT_EQ(ptiMetricsScopeGetCollectionBufferProperties(nullptr, buffer, &props),
            PTI_ERROR_BAD_ARGUMENT);
  EXPECT_EQ(ptiMetricsScopeGetCollectionBufferProperties(scope_handle, nullptr, &props),
            PTI_ERROR_BAD_ARGUMENT);
  EXPECT_EQ(ptiMetricsScopeGetCollectionBufferProperties(scope_handle, buffer, nullptr),
            PTI_ERROR_BAD_ARGUMENT);
  EXPECT_EQ(ptiMetricsScopeGetCollectionBufferProperties(scope_handle, buffer, &props),
            PTI_ERROR_BAD_ARGUMENT);

  EXPECT_EQ(ptiMetricsScopeDisable(scope_handle), PTI_SUCCESS);
}

TEST_F(GemmMetricsScopeFixtureTest, ScopeQueryRecordsBufferSizeNullParams) {
  pti_scope_collection_handle_t scope_handle = nullptr;
  EXPECT_EQ(ptiMetricsScopeEnable(&scope_handle), PTI_SUCCESS);

  void* buffer = reinterpret_cast<void*>(0x1000);
  size_t required_size = 0;
  size_t records_count = 0;

  // Test null parameters
  EXPECT_EQ(ptiMetricsScopeQueryMetricsBufferSize(nullptr, buffer, &required_size, &records_count),
            PTI_ERROR_BAD_ARGUMENT);
  EXPECT_EQ(
      ptiMetricsScopeQueryMetricsBufferSize(scope_handle, nullptr, &required_size, &records_count),
      PTI_ERROR_BAD_ARGUMENT);
  EXPECT_EQ(ptiMetricsScopeQueryMetricsBufferSize(scope_handle, buffer, nullptr, &records_count),
            PTI_ERROR_BAD_ARGUMENT);
  EXPECT_EQ(ptiMetricsScopeQueryMetricsBufferSize(scope_handle, buffer, &required_size, nullptr),
            PTI_ERROR_BAD_ARGUMENT);

  EXPECT_EQ(ptiMetricsScopeDisable(scope_handle), PTI_SUCCESS);
}

TEST_F(GemmMetricsScopeFixtureTest, ScopeCalculateMetricsNullParams) {
  pti_scope_collection_handle_t scope_handle = nullptr;
  EXPECT_EQ(ptiMetricsScopeEnable(&scope_handle), PTI_SUCCESS);

  void* collection_buffer = reinterpret_cast<void*>(0x1000);
  void* metrics_buffer = reinterpret_cast<void*>(0x2000);
  size_t records_count = 0;

  EXPECT_EQ(ptiMetricsScopeCalculateMetrics(nullptr, collection_buffer, metrics_buffer, 1024,
                                            &records_count),
            PTI_ERROR_BAD_ARGUMENT);
  EXPECT_EQ(
      ptiMetricsScopeCalculateMetrics(scope_handle, nullptr, metrics_buffer, 1024, &records_count),
      PTI_ERROR_BAD_ARGUMENT);
  EXPECT_EQ(ptiMetricsScopeCalculateMetrics(scope_handle, collection_buffer, nullptr, 1024,
                                            &records_count),
            PTI_ERROR_BAD_ARGUMENT);
  EXPECT_EQ(ptiMetricsScopeCalculateMetrics(scope_handle, collection_buffer, metrics_buffer, 1024,
                                            nullptr),
            PTI_ERROR_BAD_ARGUMENT);
  EXPECT_EQ(ptiMetricsScopeDisable(scope_handle), PTI_SUCCESS);
}

// Verify a configured handle can be restarted after Stop without re-Configure.
TEST_F(GemmMetricsScopeFixtureTest, ScopeRestartAfterStop) {
  pti_scope_collection_handle_t scope_handle = nullptr;
  EXPECT_EQ(ptiMetricsScopeEnable(&scope_handle), PTI_SUCCESS);

  pti_device_handle_t device = devices.size() > 0 ? devices.at(0)._handle : nullptr;
  auto kMetricNames = std::array{"GpuTime", "GpuCoreClocks"};
  const auto metric_count = static_cast<uint32_t>(kMetricNames.size());

  pti_result config_result = ptiMetricsScopeConfigure(
      scope_handle, PTI_METRICS_SCOPE_AUTO_KERNEL, &device, 1, kMetricNames.data(), metric_count);

  if (config_result == PTI_SUCCESS) {
    EXPECT_EQ(ptiMetricsScopeSetCollectionBufferSize(scope_handle, 1024), PTI_SUCCESS);

    // First start/stop cycle.
    EXPECT_EQ(ptiMetricsScopeStartCollection(scope_handle), PTI_SUCCESS);
    EXPECT_EQ(ptiMetricsScopeStopCollection(scope_handle), PTI_SUCCESS);

    // Second start/stop cycle on the same handle.
    EXPECT_EQ(ptiMetricsScopeStartCollection(scope_handle), PTI_SUCCESS);
    EXPECT_EQ(ptiMetricsScopeStopCollection(scope_handle), PTI_SUCCESS);
  }

  EXPECT_EQ(ptiMetricsScopeDisable(scope_handle), PTI_SUCCESS);
}

TEST_F(GemmMetricsScopeFixtureTest, ScopeStartAlreadyStartedCollection) {
  pti_scope_collection_handle_t scope_handle = nullptr;
  EXPECT_EQ(ptiMetricsScopeEnable(&scope_handle), PTI_SUCCESS);

  // Configure with ComputeBasic metrics like in client.cc
  pti_device_handle_t device = devices.size() > 0 ? devices.at(0)._handle : nullptr;
  auto kMetricNames = std::array{"GpuTime",
                                 "GpuCoreClocks",
                                 "AvgGpuCoreFrequencyMHz",
                                 "XVE_INST_EXECUTED_ALU0_ALL_UTILIZATION",
                                 "XVE_ACTIVE",
                                 "XVE_STALL"};
  const auto metric_count = static_cast<uint32_t>(kMetricNames.size());

  pti_result config_result = ptiMetricsScopeConfigure(
      scope_handle, PTI_METRICS_SCOPE_AUTO_KERNEL, &device, 1, kMetricNames.data(), metric_count);

  if (config_result == PTI_SUCCESS) {
    // Set buffer size
    EXPECT_EQ(ptiMetricsScopeSetCollectionBufferSize(scope_handle, 1024), PTI_SUCCESS);

    // Start collection twice
    EXPECT_EQ(ptiMetricsScopeStartCollection(scope_handle), PTI_SUCCESS);
    EXPECT_EQ(ptiMetricsScopeStartCollection(scope_handle),
              PTI_ERROR_METRICS_COLLECTION_ALREADY_ENABLED);

    EXPECT_EQ(ptiMetricsScopeStopCollection(scope_handle), PTI_SUCCESS);
  }

  EXPECT_EQ(ptiMetricsScopeDisable(scope_handle), PTI_SUCCESS);
}

TEST_F(GemmMetricsScopeFixtureTest, ScopeSetBufferSizeWhileActive) {
  pti_scope_collection_handle_t scope_handle = nullptr;
  EXPECT_EQ(ptiMetricsScopeEnable(&scope_handle), PTI_SUCCESS);

  // Configure with ComputeBasic metrics like in client.cc
  pti_device_handle_t device = devices.size() > 0 ? devices.at(0)._handle : nullptr;
  auto kMetricNames = std::array{"GpuTime",
                                 "GpuCoreClocks",
                                 "AvgGpuCoreFrequencyMHz",
                                 "XVE_INST_EXECUTED_ALU0_ALL_UTILIZATION",
                                 "XVE_ACTIVE",
                                 "XVE_STALL"};
  const auto metric_count = static_cast<uint32_t>(kMetricNames.size());

  pti_result config_result = ptiMetricsScopeConfigure(
      scope_handle, PTI_METRICS_SCOPE_AUTO_KERNEL, &device, 1, kMetricNames.data(), metric_count);

  if (config_result == PTI_SUCCESS) {
    // Set buffer size and start collection
    EXPECT_EQ(ptiMetricsScopeSetCollectionBufferSize(scope_handle, 1024), PTI_SUCCESS);
    EXPECT_EQ(ptiMetricsScopeStartCollection(scope_handle), PTI_SUCCESS);

    // Try to set buffer size while active
    EXPECT_EQ(ptiMetricsScopeSetCollectionBufferSize(scope_handle, 2048),
              PTI_ERROR_METRICS_COLLECTION_ALREADY_ENABLED);

    EXPECT_EQ(ptiMetricsScopeStopCollection(scope_handle), PTI_SUCCESS);
  }

  EXPECT_EQ(ptiMetricsScopeDisable(scope_handle), PTI_SUCCESS);
}

TEST_F(GemmMetricsScopeFixtureTest, ScopeQueryBufferSizeValid) {
  pti_scope_collection_handle_t scope_handle = nullptr;
  EXPECT_EQ(ptiMetricsScopeEnable(&scope_handle), PTI_SUCCESS);

  // Configure with ComputeBasic metrics like in client.cc
  pti_device_handle_t device = devices.size() > 0 ? devices.at(0)._handle : nullptr;
  auto kMetricNames = std::array{"GpuTime",
                                 "GpuCoreClocks",
                                 "AvgGpuCoreFrequencyMHz",
                                 "XVE_INST_EXECUTED_ALU0_ALL_UTILIZATION",
                                 "XVE_ACTIVE",
                                 "XVE_STALL"};
  const auto metric_count = static_cast<uint32_t>(kMetricNames.size());

  pti_result config_result = ptiMetricsScopeConfigure(
      scope_handle, PTI_METRICS_SCOPE_AUTO_KERNEL, &device, 1, kMetricNames.data(), metric_count);

  if (config_result == PTI_SUCCESS) {
    // Query buffer size for different scope counts
    size_t buffer_size_10 = 0, buffer_size_100 = 0;
    EXPECT_EQ(ptiMetricsScopeQueryCollectionBufferSize(scope_handle, 10, &buffer_size_10),
              PTI_SUCCESS);
    EXPECT_EQ(ptiMetricsScopeQueryCollectionBufferSize(scope_handle, 100, &buffer_size_100),
              PTI_SUCCESS);

    // Buffer size should scale with scope count
    EXPECT_GT(buffer_size_100, buffer_size_10);
    EXPECT_GE(buffer_size_10, static_cast<size_t>(1024));  // At least 1KB minimum
  }

  EXPECT_EQ(ptiMetricsScopeDisable(scope_handle), PTI_SUCCESS);
}

TEST_F(GemmMetricsScopeFixtureTest, ScopeCalculateMetricsInsufficientBuffer) {
  pti_scope_collection_handle_t scope_handle = nullptr;
  EXPECT_EQ(ptiMetricsScopeEnable(&scope_handle), PTI_SUCCESS);

  // Configure with valid metrics
  pti_device_handle_t device = devices.size() > 0 ? devices.at(0)._handle : nullptr;
  auto kMetricNames = std::array{"GpuTime", "GpuCoreClocks"};
  const auto metric_count = static_cast<uint32_t>(kMetricNames.size());

  pti_result config_result = ptiMetricsScopeConfigure(
      scope_handle, PTI_METRICS_SCOPE_AUTO_KERNEL, &device, 1, kMetricNames.data(), metric_count);

  if (config_result == PTI_SUCCESS) {
    EXPECT_EQ(ptiMetricsScopeSetCollectionBufferSize(scope_handle, 1024), PTI_SUCCESS);
    EXPECT_EQ(ptiMetricsScopeStartCollection(scope_handle), PTI_SUCCESS);

    // Run a small workload on the profiled device
    try {
      auto match = FindSyclDeviceForPtiHandle(device);
      RunGemm(64, 1, match ? &(*match) : nullptr);
    } catch (...) {
      // Continue even if GEMM fails
    }

    EXPECT_EQ(ptiMetricsScopeStopCollection(scope_handle), PTI_SUCCESS);

    // Get first buffer
    size_t buffer_count = 0;
    EXPECT_EQ(ptiMetricsScopeGetCollectionBuffersCount(scope_handle, &buffer_count), PTI_SUCCESS);

    if (buffer_count > 0) {
      void* buffer_data = nullptr;
      size_t actual_buffer_size = 0;
      EXPECT_EQ(
          ptiMetricsScopeGetCollectionBuffer(scope_handle, 0, &buffer_data, &actual_buffer_size),
          PTI_SUCCESS);

      if (buffer_data != nullptr) {
        // Query required size
        size_t required_size = 0;
        size_t records_count = 0;
        EXPECT_EQ(ptiMetricsScopeQueryMetricsBufferSize(scope_handle, buffer_data, &required_size,
                                                        &records_count),
                  PTI_SUCCESS);

        if (required_size > 0) {
          // Allocate insufficient buffer
          size_t insufficient_size = required_size / 2;
          auto small_buffer = std::make_unique<uint8_t[]>(insufficient_size);
          ASSERT_NE(small_buffer, nullptr);

          // Should fail with insufficient buffer
          size_t actual_records = 0;
          pti_result result = ptiMetricsScopeCalculateMetrics(
              scope_handle, buffer_data, small_buffer.get(), insufficient_size, &actual_records);

          EXPECT_EQ(result, PTI_ERROR_METRICS_SCOPE_COLLECTION_BUFFER_TOO_SMALL);
        }
      }
    }
  }

  EXPECT_EQ(ptiMetricsScopeDisable(scope_handle), PTI_SUCCESS);
}

// Test exception handling in destructor paths
TEST_F(GemmMetricsScopeFixtureTest, ScopeHandleDestructorWithActiveCollection) {
  pti_scope_collection_handle_t scope_handle = nullptr;
  EXPECT_EQ(ptiMetricsScopeEnable(&scope_handle), PTI_SUCCESS);

  pti_device_handle_t device = devices.size() > 0 ? devices.at(0)._handle : nullptr;
  auto kMetricNames = std::array{"GpuTime", "GpuCoreClocks"};
  const auto metric_count = static_cast<uint32_t>(kMetricNames.size());

  if (ptiMetricsScopeConfigure(scope_handle, PTI_METRICS_SCOPE_AUTO_KERNEL, &device, 1,
                               kMetricNames.data(), metric_count) == PTI_SUCCESS) {
    EXPECT_EQ(ptiMetricsScopeSetCollectionBufferSize(scope_handle, 1024), PTI_SUCCESS);
    EXPECT_EQ(ptiMetricsScopeStartCollection(scope_handle), PTI_SUCCESS);

    // Don't stop collection - test destructor cleanup path
    // This tests the destructor warning paths in pti_metrics_scope_helper.h
  }

  EXPECT_EQ(ptiMetricsScopeDisable(scope_handle), PTI_SUCCESS);
}

// Collection must survive more kernels than the query slot pool holds.
TEST_F(GemmMetricsScopeFixtureTest, ScopeCollectsBeyondQueryPoolCapacity) {
  if (devices.empty()) {
    GTEST_SKIP() << "No devices available";
  }

  // Mirrors kMetricPoolEventCount in src/metrics/metrics_handler.h.
  constexpr size_t kQueryPoolCapacity = 1000;
  constexpr unsigned kKernelsToLaunch = 1200;
  static_assert(kKernelsToLaunch > kQueryPoolCapacity);

  pti_scope_collection_handle_t scope_handle = nullptr;
  ASSERT_EQ(ptiMetricsScopeEnable(&scope_handle), PTI_SUCCESS);

  pti_device_handle_t device = devices.at(0)._handle;
  auto kMetricNames = std::array{"GpuTime", "GpuCoreClocks"};
  CONFIGURE_OR_SKIP_IF_NON_UNIFORM(scope_handle, &device, 1, kMetricNames.data(),
                                   static_cast<uint32_t>(kMetricNames.size()));

  // Size the buffer to hold every record, so ring eviction is not a variable here.
  ASSERT_EQ(ptiMetricsScopeSetCollectionBufferSize(scope_handle, 8 * 1024 * 1024), PTI_SUCCESS);
  ASSERT_EQ(ptiMetricsScopeStartCollection(scope_handle), PTI_SUCCESS);

  auto match = FindSyclDeviceForPtiHandle(device);
  ASSERT_TRUE(match.has_value()) << "Could not map pti_device_handle to sycl::device";
  RunGemm(32, kKernelsToLaunch, &(*match));

  ASSERT_EQ(ptiMetricsScopeStopCollection(scope_handle), PTI_SUCCESS);

  std::set<pti_device_handle_t> expected_devices{device};
  std::set<pti_device_handle_t> seen_devices;
  const size_t total_records =
      IterateBuffersCheckDevices(scope_handle, expected_devices, seen_devices);

  std::cout << "Launched " << kKernelsToLaunch << " kernels, collected " << total_records
            << " metric records" << std::endl;
  EXPECT_GT(total_records, kQueryPoolCapacity)
      << "collection stopped at the query pool capacity (" << kQueryPoolCapacity << ")";

  EXPECT_EQ(ptiMetricsScopeDisable(scope_handle), PTI_SUCCESS);
}

// Metrics come from ZET_ENABLE_METRICS=1, which ctest sets only when the loader lacks
// on-demand enabling, or else from ptiMetricsEnable() for the test's lifetime.
class ScopedMetricsEnable {
 public:
  ScopedMetricsEnable() {
    if (utils::GetEnv("ZET_ENABLE_METRICS") == "1") {
      enabled_ = true;
      return;
    }
    enabled_by_api_ = (ptiMetricsEnable(nullptr) == PTI_SUCCESS);
    enabled_ = enabled_by_api_;
  }
  ~ScopedMetricsEnable() {
    if (enabled_by_api_) {
      ptiMetricsDisable(nullptr);
    }
  }
  ScopedMetricsEnable(const ScopedMetricsEnable&) = delete;
  ScopedMetricsEnable& operator=(const ScopedMetricsEnable&) = delete;
  bool Enabled() const { return enabled_; }

 private:
  bool enabled_ = false;
  bool enabled_by_api_ = false;
};

// The scope destroys a profiler without stopping it when a later setup step fails
TEST(QueryMetricsProfiler, QueryProfilerDestroyedWhileEnabled) {
  ScopedMetricsEnable metrics;
  if (!metrics.Enabled()) {
    GTEST_SKIP()
        << "Metrics cannot be enabled: neither ZET_ENABLE_METRICS=1 nor ptiMetricsEnable()";
  }
  ASSERT_EQ(zeInit(ZE_INIT_FLAG_GPU_ONLY), ZE_RESULT_SUCCESS);

  ze_device_handle_t device = utils::ze::GetGpuDevice(0);
  if (device == nullptr) {
    GTEST_SKIP() << "No GPU device available";
  }
  zet_metric_group_handle_t metric_group = FindEventBasedMetricGroup(device);
  if (metric_group == nullptr) {
    GTEST_SKIP() << "No event-based metric group on this device";
  }

  auto profiler = std::make_unique<PtiQueryMetricsProfiler>(
      static_cast<pti_device_handle_t>(device),
      static_cast<pti_metrics_group_handle_t>(metric_group));
  ASSERT_EQ(profiler->StartProfiling(false), PTI_SUCCESS);

  profiler.reset();
}

#if defined(__linux__)
// From l0_fault_shim.
extern "C" void PtiL0FaultShimSetFailingCall(const char* call);
extern "C" unsigned PtiL0FaultShimHitCount(void);

namespace {

constexpr const char* kInjectedResult = "0x78000004";

// Releases the capture on every exit path, including a throw from the workload.
class StdoutCapture {
 public:
  StdoutCapture() { testing::internal::CaptureStdout(); }
  ~StdoutCapture() {
    if (active_) {
      testing::internal::GetCapturedStdout();
    }
  }
  StdoutCapture(const StdoutCapture&) = delete;
  StdoutCapture& operator=(const StdoutCapture&) = delete;
  std::string Release() {
    active_ = false;
    return testing::internal::GetCapturedStdout();
  }

 private:
  bool active_ = true;
};

size_t CountLinesWithAll(const std::string& output, std::initializer_list<const char*> parts) {
  std::istringstream lines(output);
  std::string line;
  size_t count = 0;
  while (std::getline(lines, line)) {
    if (std::all_of(parts.begin(), parts.end(),
                    [&](const char* part) { return line.find(part) != std::string::npos; })) {
      ++count;
    }
  }
  return count;
}

}  // namespace
#endif  // defined(__linux__)

// A slot is released only once its kernel's data is collected, and nothing
// appended to this command list ever executes. Every acquisition therefore needs
// new capacity rather than reuse. Once the pools are full, a failed pool creation
// refuses each further request and is reported in one warning.
TEST(MetricsSlotPool, AcquiresMoreSlotsThanOnePoolHolds) {
  ScopedMetricsEnable metrics;
  if (!metrics.Enabled()) {
    GTEST_SKIP()
        << "Metrics cannot be enabled: neither ZET_ENABLE_METRICS=1 nor ptiMetricsEnable()";
  }
  ASSERT_EQ(zeInit(ZE_INIT_FLAG_GPU_ONLY), ZE_RESULT_SUCCESS);

  ze_driver_handle_t driver = utils::ze::GetGpuDriver(0);
  ze_device_handle_t device = utils::ze::GetGpuDevice(0);
  if (driver == nullptr || device == nullptr) {
    GTEST_SKIP() << "No GPU device available";
  }

  zet_metric_group_handle_t metric_group = FindEventBasedMetricGroup(device);
  if (metric_group == nullptr) {
    GTEST_SKIP() << "No event-based metric group on this device";
  }

  const ze_context_desc_t context_desc = {ZE_STRUCTURE_TYPE_CONTEXT_DESC, nullptr, 0};
  ze_context_handle_t context = nullptr;
  ASSERT_EQ(zeContextCreate(driver, &context_desc, &context), ZE_RESULT_SUCCESS);

  const ze_command_list_desc_t list_desc = {ZE_STRUCTURE_TYPE_COMMAND_LIST_DESC, nullptr, 0, 0};
  ze_command_list_handle_t cmd_list = nullptr;
  ASSERT_EQ(zeCommandListCreate(context, device, &list_desc, &cmd_list), ZE_RESULT_SUCCESS);

  constexpr uint64_t kSlotsToAcquire = 2ULL * kMetricPoolEventCount;
  uint64_t first_failure = kSlotsToAcquire;
  pti_result failure_result = PTI_SUCCESS;
#if defined(__linux__)
  constexpr uint64_t kRequestsWhilePoolCreateFails = 5;
  std::vector<pti_result> growth_results;
  std::string growth_output;
  unsigned growth_hits = 0;
#endif

  {
    PtiQueryMetricsProfiler profiler(static_cast<pti_device_handle_t>(device),
                                     static_cast<pti_metrics_group_handle_t>(metric_group));
    ASSERT_EQ(profiler.StartProfiling(false), PTI_SUCCESS);

    // Record rather than assert, so teardown below always runs.
    for (uint64_t operation_id = 0; operation_id < kSlotsToAcquire; ++operation_id) {
      const pti_result result = profiler.HandleKernelAppendEnter(cmd_list, device, operation_id);
      if (result != PTI_SUCCESS) {
        first_failure = operation_id;
        failure_result = result;
        break;
      }
    }

#if defined(__linux__)
    if (first_failure == kSlotsToAcquire) {
      PtiL0FaultShimSetFailingCall("zetMetricQueryPoolCreate");
      {
        StdoutCapture capture;
        for (uint64_t i = 0; i < kRequestsWhilePoolCreateFails; ++i) {
          growth_results.push_back(
              profiler.HandleKernelAppendEnter(cmd_list, device, kSlotsToAcquire + i));
        }
        growth_output = capture.Release();
      }
      growth_hits = PtiL0FaultShimHitCount();
      PtiL0FaultShimSetFailingCall(nullptr);
    }
#endif

    EXPECT_EQ(profiler.StopProfiling(), PTI_SUCCESS);

    // The command list references every query appended into it, so it has to go
    // before the profiler destroys them.
    EXPECT_EQ(zeCommandListDestroy(cmd_list), ZE_RESULT_SUCCESS);
    cmd_list = nullptr;
  }

  EXPECT_EQ(zeContextDestroy(context), ZE_RESULT_SUCCESS);

  EXPECT_EQ(first_failure, kSlotsToAcquire)
      << "slot acquisition failed at operation " << first_failure << " of " << kSlotsToAcquire
      << " with result " << static_cast<int>(failure_result) << "; a single pool holds "
      << kMetricPoolEventCount;

#if defined(__linux__)
  if (first_failure == kSlotsToAcquire) {
    ASSERT_GT(growth_hits, 0u) << "the profiler never tried to grow, so nothing was injected";
    ASSERT_EQ(growth_results.size(), kRequestsWhilePoolCreateFails);
    for (const pti_result result : growth_results) {
      EXPECT_EQ(result, PTI_ERROR_METRICS_BAD_COLLECTION_CONFIGURATION);
    }
    EXPECT_EQ(
        CountLinesWithAll(growth_output, {"warning", "zetMetricQueryPoolCreate", kInjectedResult}),
        1u)
        << "expected one warning naming zetMetricQueryPoolCreate and " << kInjectedResult
        << "; output:\n"
        << growth_output;
  }
#endif
}

#if defined(__linux__)

class MetricsScopeStartFailureTest : public GemmMetricsScopeFixtureTest,
                                     public ::testing::WithParamInterface<const char*> {
 protected:
  void TearDown() override {
    PtiL0FaultShimSetFailingCall(nullptr);
    GemmMetricsScopeFixtureTest::TearDown();
  }

  // What the scope reports for the device's buffer after the failed start.
  struct BufferReport {
    size_t buffer_count = 0;
    size_t records = 0;
    pti_result calculate_result = PTI_SUCCESS;
  };

  // Collects on device 0 while GetParam() fails; captures stdout.
  void CollectWhileCallFails(std::string* output, unsigned* hits, BufferReport* report) {
    pti_scope_collection_handle_t scope_handle = nullptr;
    ASSERT_EQ(ptiMetricsScopeEnable(&scope_handle), PTI_SUCCESS);

    pti_device_handle_t device = devices.at(0)._handle;
    auto metric_names = std::array{"GpuTime", "GpuCoreClocks"};
    EXPECT_EQ(
        ptiMetricsScopeConfigure(scope_handle, PTI_METRICS_SCOPE_AUTO_KERNEL, &device, 1,
                                 metric_names.data(), static_cast<uint32_t>(metric_names.size())),
        PTI_SUCCESS);
    auto match = FindSyclDeviceForPtiHandle(device);
    EXPECT_TRUE(match.has_value()) << "Could not map pti_device_handle to sycl::device";

    PtiL0FaultShimSetFailingCall(GetParam());
    pti_result start_result = PTI_SUCCESS;
    pti_result stop_result = PTI_SUCCESS;
    {
      // Assert only after release: failures would print into the capture.
      StdoutCapture capture;
      start_result = ptiMetricsScopeStartCollection(scope_handle);
      if (match.has_value()) {
        RunGemm(64, 2, &(*match));
      }
      stop_result = ptiMetricsScopeStopCollection(scope_handle);
      *output = capture.Release();
    }
    *hits = PtiL0FaultShimHitCount();
    PtiL0FaultShimSetFailingCall(nullptr);
    EXPECT_EQ(start_result, PTI_SUCCESS);
    EXPECT_EQ(stop_result, PTI_SUCCESS);
    EXPECT_EQ(ptiMetricsScopeGetCollectionBuffersCount(scope_handle, &report->buffer_count),
              PTI_SUCCESS);
    if (report->buffer_count == 1) {
      void* buffer = nullptr;
      size_t buffer_size = 0;
      EXPECT_EQ(ptiMetricsScopeGetCollectionBuffer(scope_handle, 0, &buffer, &buffer_size),
                PTI_SUCCESS);
      size_t required_size = 0;
      EXPECT_EQ(ptiMetricsScopeQueryMetricsBufferSize(scope_handle, buffer, &required_size,
                                                      &report->records),
                PTI_SUCCESS);
      size_t calculated = 0;
      report->calculate_result =
          ptiMetricsScopeCalculateMetrics(scope_handle, buffer, nullptr, 0, &calculated);
    }

    EXPECT_EQ(ptiMetricsScopeDisable(scope_handle), PTI_SUCCESS);
  }
};

TEST_P(MetricsScopeStartFailureTest, WarningNamesFailingCallAndResult) {
  if (devices.empty()) {
    GTEST_SKIP() << "No devices available";
  }
  std::string output;
  unsigned hits = 0;
  BufferReport report;
  CollectWhileCallFails(&output, &hits, &report);

  ASSERT_GT(hits, 0u) << GetParam() << " was never called, so nothing was injected";
  EXPECT_GT(CountLinesWithAll(output, {"-warning-", GetParam(), kInjectedResult}), 0u)
      << "no warning names " << GetParam() << " and " << kInjectedResult << "; output:\n"
      << output;
  EXPECT_EQ(output.find("likely held by another process"), std::string::npos) << output;
  // The profiled device keeps its (empty) buffer, which reports that collection could not start.
  ASSERT_EQ(report.buffer_count, 1u);
  EXPECT_EQ(report.records, 0u) << GetParam() << " failed, but " << report.records
                                << " records were collected";
  EXPECT_EQ(report.calculate_result, PTI_ERROR_METRICS_ENABLE_FAILED);
}

INSTANTIATE_TEST_SUITE_P(StartPathCalls, MetricsScopeStartFailureTest,
                         ::testing::Values("zetMetricQueryPoolCreate",
                                           "zetContextActivateMetricGroups"));

struct StartPathFailure {
  const char* call;
  pti_result expected;
};

// Without this, gtest prints the parameter as raw bytes.
void PrintTo(const StartPathFailure& failure, std::ostream* os) { *os << failure.call; }

class MetricsProfilerStartFailureTest : public ::testing::TestWithParam<StartPathFailure> {};

// No SYCL work runs here, so failing zeEventPoolCreate cannot break the runtime.
TEST_P(MetricsProfilerStartFailureTest, StartProfilingReportsFailingCall) {
  ScopedMetricsEnable metrics;
  if (!metrics.Enabled()) {
    GTEST_SKIP()
        << "Metrics cannot be enabled: neither ZET_ENABLE_METRICS=1 nor ptiMetricsEnable()";
  }
  ASSERT_EQ(zeInit(ZE_INIT_FLAG_GPU_ONLY), ZE_RESULT_SUCCESS);

  ze_device_handle_t device = utils::ze::GetGpuDevice(0);
  if (device == nullptr) {
    GTEST_SKIP() << "No GPU device available";
  }
  zet_metric_group_handle_t metric_group = FindEventBasedMetricGroup(device);
  if (metric_group == nullptr) {
    GTEST_SKIP() << "No event-based metric group on this device";
  }

  pti_result start_result = PTI_SUCCESS;
  std::string output;
  unsigned hits = 0;
  {
    // Constructed first: the constructor also calls zetMetricGroupGetProperties.
    PtiQueryMetricsProfiler profiler(static_cast<pti_device_handle_t>(device),
                                     static_cast<pti_metrics_group_handle_t>(metric_group));
    PtiL0FaultShimSetFailingCall(GetParam().call);
    {
      StdoutCapture capture;
      start_result = profiler.StartProfiling(false);
      output = capture.Release();
    }
    hits = PtiL0FaultShimHitCount();
    PtiL0FaultShimSetFailingCall(nullptr);
  }

  ASSERT_GT(hits, 0u) << GetParam().call << " was never called, so nothing was injected";
  EXPECT_EQ(start_result, GetParam().expected);
  EXPECT_EQ(CountLinesWithAll(output, {"warning", GetParam().call, kInjectedResult}), 1u)
      << "expected one warning naming " << GetParam().call << " and " << kInjectedResult
      << "; output:\n"
      << output;
}

INSTANTIATE_TEST_SUITE_P(
    StartPathCalls, MetricsProfilerStartFailureTest,
    ::testing::Values(StartPathFailure{"zetMetricGroupGetProperties",
                                       PTI_ERROR_METRICS_BAD_COLLECTION_CONFIGURATION},
                      StartPathFailure{"zetMetricQueryPoolCreate", PTI_ERROR_DRIVER},
                      StartPathFailure{"zeEventPoolCreate", PTI_ERROR_DRIVER},
                      StartPathFailure{"zetContextActivateMetricGroups",
                                       PTI_ERROR_METRICS_BAD_COLLECTION_CONFIGURATION}),
    [](const ::testing::TestParamInfo<StartPathFailure>& info) {
      return std::string(info.param.call);
    });
#endif  // defined(__linux__)

// Test buffer access with invalid indices
TEST_F(GemmMetricsScopeFixtureTest, ScopeInvalidBufferIndex) {
  pti_scope_collection_handle_t scope_handle = nullptr;
  EXPECT_EQ(ptiMetricsScopeEnable(&scope_handle), PTI_SUCCESS);

  pti_device_handle_t device = devices.size() > 0 ? devices.at(0)._handle : nullptr;
  auto kMetricNames = std::array{"GpuTime", "GpuCoreClocks"};
  const auto metric_count = static_cast<uint32_t>(kMetricNames.size());

  if (ptiMetricsScopeConfigure(scope_handle, PTI_METRICS_SCOPE_AUTO_KERNEL, &device, 1,
                               kMetricNames.data(), metric_count) == PTI_SUCCESS) {
    EXPECT_EQ(ptiMetricsScopeSetCollectionBufferSize(scope_handle, 1024), PTI_SUCCESS);
    EXPECT_EQ(ptiMetricsScopeStartCollection(scope_handle), PTI_SUCCESS);
    EXPECT_EQ(ptiMetricsScopeStopCollection(scope_handle), PTI_SUCCESS);

    size_t buffer_count = 0;
    EXPECT_EQ(ptiMetricsScopeGetCollectionBuffersCount(scope_handle, &buffer_count), PTI_SUCCESS);

    // Test accessing buffer beyond available count
    void* buffer = nullptr;
    size_t buffer_size = 0;
    EXPECT_EQ(
        ptiMetricsScopeGetCollectionBuffer(scope_handle, buffer_count + 10, &buffer, &buffer_size),
        PTI_ERROR_BAD_ARGUMENT);
  }

  EXPECT_EQ(ptiMetricsScopeDisable(scope_handle), PTI_SUCCESS);
}

// Re-calling ptiMetricsScopeConfigure on the same handle with a different
// metric_count (both shrinking and growing) must reset internal per-config
// state. Otherwise stale data or out-of-bounds writes occur.
TEST_F(GemmMetricsScopeFixtureTest, ScopeReconfigureMetricCount) {
  pti_scope_collection_handle_t scope_handle = nullptr;
  EXPECT_EQ(ptiMetricsScopeEnable(&scope_handle), PTI_SUCCESS);

  if (devices.empty()) {
    GTEST_SKIP() << "No devices available for metrics collection";
  }
  pti_device_handle_t device = devices.at(0)._handle;

  // Configure 1: 2 metrics.
  auto kTwoMetrics = std::array{"GpuTime", "GpuCoreClocks"};
  EXPECT_EQ(ptiMetricsScopeConfigure(scope_handle, PTI_METRICS_SCOPE_AUTO_KERNEL, &device, 1,
                                     kTwoMetrics.data(), static_cast<uint32_t>(kTwoMetrics.size())),
            PTI_SUCCESS);

  // Configure 2: shrink to 1 metric. Metadata should report 1.
  auto kOneMetric = std::array{"GpuTime"};
  EXPECT_EQ(ptiMetricsScopeConfigure(scope_handle, PTI_METRICS_SCOPE_AUTO_KERNEL, &device, 1,
                                     kOneMetric.data(), static_cast<uint32_t>(kOneMetric.size())),
            PTI_SUCCESS);
  pti_metrics_scope_record_metadata_t metadata = {};
  metadata._struct_size = sizeof(metadata);
  EXPECT_EQ(ptiMetricsScopeGetMetricsMetadata(scope_handle, &metadata), PTI_SUCCESS);
  EXPECT_EQ(metadata._metrics_count, 1u)
      << "After re-Configure with 1 metric, metadata still reports stale count";

  // Configure 3: grow back to 2 metrics. Metadata should report 2.
  EXPECT_EQ(ptiMetricsScopeConfigure(scope_handle, PTI_METRICS_SCOPE_AUTO_KERNEL, &device, 1,
                                     kTwoMetrics.data(), static_cast<uint32_t>(kTwoMetrics.size())),
            PTI_SUCCESS);
  metadata = {};
  metadata._struct_size = sizeof(metadata);
  EXPECT_EQ(ptiMetricsScopeGetMetricsMetadata(scope_handle, &metadata), PTI_SUCCESS);
  EXPECT_EQ(metadata._metrics_count, 2u)
      << "After re-Configure with 2 metrics, metadata reports wrong count";

  EXPECT_EQ(ptiMetricsScopeDisable(scope_handle), PTI_SUCCESS);
}

// Verify Configure is rejected while collection is active.
TEST_F(GemmMetricsScopeFixtureTest, ScopeConfigureWhileActiveRejected) {
  pti_scope_collection_handle_t scope_handle = nullptr;
  EXPECT_EQ(ptiMetricsScopeEnable(&scope_handle), PTI_SUCCESS);

  pti_device_handle_t device = devices.size() > 0 ? devices.at(0)._handle : nullptr;
  auto kMetricNames = std::array{"GpuTime", "GpuCoreClocks"};
  const auto metric_count = static_cast<uint32_t>(kMetricNames.size());

  pti_result config_result = ptiMetricsScopeConfigure(
      scope_handle, PTI_METRICS_SCOPE_AUTO_KERNEL, &device, 1, kMetricNames.data(), metric_count);

  if (config_result == PTI_SUCCESS) {
    EXPECT_EQ(ptiMetricsScopeSetCollectionBufferSize(scope_handle, 1024), PTI_SUCCESS);
    EXPECT_EQ(ptiMetricsScopeStartCollection(scope_handle), PTI_SUCCESS);

    // Attempt to reconfigure while collection is active.
    EXPECT_EQ(ptiMetricsScopeConfigure(scope_handle, PTI_METRICS_SCOPE_AUTO_KERNEL, &device, 1,
                                       kMetricNames.data(), metric_count),
              PTI_ERROR_METRICS_COLLECTION_ALREADY_ENABLED);

    EXPECT_EQ(ptiMetricsScopeStopCollection(scope_handle), PTI_SUCCESS);
  }

  EXPECT_EQ(ptiMetricsScopeDisable(scope_handle), PTI_SUCCESS);
}

// Test metadata with zero struct size
TEST_F(GemmMetricsScopeFixtureTest, ScopeMetadataZeroStructSize) {
  pti_scope_collection_handle_t scope_handle = nullptr;
  EXPECT_EQ(ptiMetricsScopeEnable(&scope_handle), PTI_SUCCESS);

  pti_device_handle_t device = devices.size() > 0 ? devices.at(0)._handle : nullptr;
  auto kMetricNames = std::array{"GpuTime", "GpuCoreClocks"};
  const auto metric_count = static_cast<uint32_t>(kMetricNames.size());

  if (ptiMetricsScopeConfigure(scope_handle, PTI_METRICS_SCOPE_AUTO_KERNEL, &device, 1,
                               kMetricNames.data(), metric_count) == PTI_SUCCESS) {
    pti_metrics_scope_record_metadata_t metadata;
    metadata._struct_size = 0;  // Invalid size

    EXPECT_EQ(ptiMetricsScopeGetMetricsMetadata(scope_handle, &metadata), PTI_ERROR_BAD_ARGUMENT);
  }

  EXPECT_EQ(ptiMetricsScopeDisable(scope_handle), PTI_SUCCESS);
}

// Test configuration with null metric name in array
TEST_F(GemmMetricsScopeFixtureTest, ScopeConfigureNullMetricInArray) {
  pti_scope_collection_handle_t scope_handle = nullptr;
  EXPECT_EQ(ptiMetricsScopeEnable(&scope_handle), PTI_SUCCESS);

  pti_device_handle_t device = devices.size() > 0 ? devices.at(0)._handle : nullptr;
  auto kMetricNames = std::array<const char*, 3>{"GpuTime", nullptr, "GpuCoreClocks"};
  const auto metric_count = static_cast<uint32_t>(kMetricNames.size());

  // Should fail due to null metric name in array
  EXPECT_EQ(ptiMetricsScopeConfigure(scope_handle, PTI_METRICS_SCOPE_AUTO_KERNEL, &device, 1,
                                     kMetricNames.data(), metric_count),
            PTI_ERROR_BAD_ARGUMENT);

  EXPECT_EQ(ptiMetricsScopeDisable(scope_handle), PTI_SUCCESS);
}

// Test query with invalid collection buffer pointer
TEST_F(GemmMetricsScopeFixtureTest, ScopeQueryInvalidCollectionBuffer) {
  pti_scope_collection_handle_t scope_handle = nullptr;
  EXPECT_EQ(ptiMetricsScopeEnable(&scope_handle), PTI_SUCCESS);

  pti_device_handle_t device = devices.size() > 0 ? devices.at(0)._handle : nullptr;
  auto kMetricNames = std::array{"GpuTime", "GpuCoreClocks"};
  const auto metric_count = static_cast<uint32_t>(kMetricNames.size());

  if (ptiMetricsScopeConfigure(scope_handle, PTI_METRICS_SCOPE_AUTO_KERNEL, &device, 1,
                               kMetricNames.data(), metric_count) == PTI_SUCCESS) {
    // Test with invalid buffer pointer
    void* invalid_buffer = reinterpret_cast<void*>(0xDEADBEEF);
    size_t required_size = 0;
    size_t records_count = 0;

    EXPECT_EQ(ptiMetricsScopeQueryMetricsBufferSize(scope_handle, invalid_buffer, &required_size,
                                                    &records_count),
              PTI_ERROR_BAD_ARGUMENT);
  }

  EXPECT_EQ(ptiMetricsScopeDisable(scope_handle), PTI_SUCCESS);
}

// Test query profiler creation failures
TEST_F(GemmMetricsScopeFixtureTest, ScopeQueryProfilerEdgeCases) {
  pti_scope_collection_handle_t scope_handle = nullptr;
  EXPECT_EQ(ptiMetricsScopeEnable(&scope_handle), PTI_SUCCESS);

  // Try to configure with a potentially invalid device
  pti_device_handle_t invalid_device = reinterpret_cast<pti_device_handle_t>(0x12345678);
  auto kMetricNames = std::array{"GpuTime"};
  const auto metric_count = static_cast<uint32_t>(kMetricNames.size());

  // This should fail during device validation
  EXPECT_NE(ptiMetricsScopeConfigure(scope_handle, PTI_METRICS_SCOPE_AUTO_KERNEL, &invalid_device,
                                     1, kMetricNames.data(), metric_count),
            PTI_SUCCESS);

  EXPECT_EQ(ptiMetricsScopeDisable(scope_handle), PTI_SUCCESS);
}

// Test double enable/disable
TEST_F(GemmMetricsScopeFixtureTest, ScopeDoubleEnableDisable) {
  pti_scope_collection_handle_t scope_handle1 = nullptr;
  pti_scope_collection_handle_t scope_handle2 = nullptr;

  // Test multiple enables
  EXPECT_EQ(ptiMetricsScopeEnable(&scope_handle1), PTI_SUCCESS);
  EXPECT_EQ(ptiMetricsScopeEnable(&scope_handle2), PTI_SUCCESS);

  EXPECT_NE(scope_handle1, scope_handle2);  // Should be different handles

  // Test disabling both
  EXPECT_EQ(ptiMetricsScopeDisable(scope_handle1), PTI_SUCCESS);
  EXPECT_EQ(ptiMetricsScopeDisable(scope_handle2), PTI_SUCCESS);

  // Test double disable (should fail)
  EXPECT_EQ(ptiMetricsScopeDisable(scope_handle1), PTI_ERROR_BAD_ARGUMENT);
}

TEST_F(GemmMetricsScopeFixtureTest, ScopeMultiThreadedDifferentKernels) {
  pti_scope_collection_handle_t scope_handle = nullptr;
  EXPECT_EQ(ptiMetricsScopeEnable(&scope_handle), PTI_SUCCESS);

  // Configure with ComputeBasic metrics
  pti_device_handle_t device = devices.size() > 0 ? devices.at(0)._handle : nullptr;
  auto kMetricNames = std::array{"GpuTime",
                                 "GpuCoreClocks",
                                 "AvgGpuCoreFrequencyMHz",
                                 "XVE_INST_EXECUTED_ALU0_ALL_UTILIZATION",
                                 "XVE_ACTIVE",
                                 "XVE_STALL"};
  const auto metric_count = static_cast<uint32_t>(kMetricNames.size());

  pti_result config_result = ptiMetricsScopeConfigure(
      scope_handle, PTI_METRICS_SCOPE_AUTO_KERNEL, &device, 1, kMetricNames.data(), metric_count);

  if (config_result != PTI_SUCCESS) {
    std::cerr << "Configuration failed with error: " << config_result
              << ", skipping multi-threaded test" << std::endl;
    EXPECT_EQ(ptiMetricsScopeDisable(scope_handle), PTI_SUCCESS);
    return;
  }

  // Get metadata once per scope (reusable for all buffers/records)
  pti_metrics_scope_record_metadata_t metadata;

  // Set struct size
  metadata._struct_size = sizeof(pti_metrics_scope_record_metadata_t);

  // Populate metadata
  EXPECT_EQ(ptiMetricsScopeGetMetricsMetadata(scope_handle, &metadata), PTI_SUCCESS);

  const auto default_precision = std::cout.precision();
  const auto default_fill = std::cout.fill();
  const auto default_flags = std::cout.flags();
  std::cout << "Metrics Metadata set to " << metadata._struct_size << " bytes\n\n";

  std::cout << "Metadata for all records:\n";
  std::cout << "  Metrics count per record: " << metadata._metrics_count << "\n";
  EXPECT_EQ(metadata._metrics_count, metric_count);  // Should match requested count

  for (uint32_t i = 0; i < metadata._metrics_count; ++i) {
    std::cout << "  [" << i << "] " << metadata._metric_names[i];
    if (metadata._metric_units[i]) {
      std::cout << " (" << metadata._metric_units[i] << ")";
    }
    std::cout << " - Type: " << metadata._value_types[i] << "\n";
  }

  // Set buffer size for multiple kernels
  size_t estimated_buffer_size = 0;
  EXPECT_EQ(ptiMetricsScopeQueryCollectionBufferSize(scope_handle, 50, &estimated_buffer_size),
            PTI_SUCCESS);
  EXPECT_EQ(ptiMetricsScopeSetCollectionBufferSize(scope_handle, estimated_buffer_size * 3),
            PTI_SUCCESS);

  std::cout << "\n=== Starting Multi-Threaded Metrics Collection ===" << std::endl;
  std::cout << "Buffer size set to: " << (estimated_buffer_size * 3) << " bytes" << std::endl;

  // Start collection
  EXPECT_EQ(ptiMetricsScopeStartCollection(scope_handle), PTI_SUCCESS);
  std::cout << "Metrics collection started successfully" << std::endl;

  // Create SYCL queue for GPU operations
  sycl::device dev;
  try {
    dev = sycl::device(sycl::gpu_selector_v);
    std::cout << "Using GPU device: " << dev.get_info<sycl::info::device::name>() << std::endl;
  } catch (...) {
    std::cout << "GPU device not available, skipping multi-threaded test" << std::endl;
    EXPECT_EQ(ptiMetricsScopeStopCollection(scope_handle), PTI_SUCCESS);
    EXPECT_EQ(ptiMetricsScopeDisable(scope_handle), PTI_SUCCESS);
    return;
  }

  sycl::property_list prop_list{sycl::property::queue::in_order()};
  sycl::queue queue(dev, sycl::async_handler{}, prop_list);

  // Thread synchronization
  std::atomic<int> threads_completed{0};
  std::atomic<bool> all_threads_ready{false};
  std::atomic<int> threads_ready{0};
  const int num_threads = 4;
  std::vector<std::thread> threads;
  std::vector<std::exception_ptr> thread_exceptions(num_threads);
  std::mutex print_mutex;  // For synchronized printing

  // Helper function to format metric value using metadata
  auto FormatMetricValue = [metadata](uint32_t metric_index,
                                      const pti_value_t& value) -> std::string {
    std::ostringstream oss;

    switch (metadata._value_types[metric_index]) {
      case PTI_METRIC_VALUE_TYPE_UINT32:
        oss << value.ui32;
        break;
      case PTI_METRIC_VALUE_TYPE_UINT64:
        oss << value.ui64;
        break;
      case PTI_METRIC_VALUE_TYPE_FLOAT32:
        oss << std::fixed << std::setprecision(3) << value.fp32;
        break;
      case PTI_METRIC_VALUE_TYPE_FLOAT64:
        oss << std::fixed << std::setprecision(3) << value.fp64;
        break;
      case PTI_METRIC_VALUE_TYPE_BOOL8:
        oss << (value.b8 ? "true" : "false");
        break;
      default:
        oss << "unknown";
        break;
    }

    if (metadata._metric_units[metric_index] && strlen(metadata._metric_units[metric_index]) > 0) {
      oss << " " << metadata._metric_units[metric_index];
    }

    return oss.str();
  };

  // Thread 1: GEMM kernels
  threads.emplace_back([&, thread_id = 0]() {
    try {
      threads_ready++;
      while (!all_threads_ready.load()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      }

      {
        std::lock_guard<std::mutex> lock(print_mutex);
        std::cout << "\n[Thread " << thread_id << "] Starting GEMM kernels..." << std::endl;
      }

      const unsigned size = 128;
      std::vector<float> a(size * size, A_VALUE);
      std::vector<float> b(size * size, B_VALUE);
      std::vector<float> c(size * size, 0.0f);

      // Run multiple GEMM operations
      for (int i = 0; i < 3; ++i) {
        try {
          sycl::buffer<float, 1> a_buf(a.data(), a.size());
          sycl::buffer<float, 1> b_buf(b.data(), b.size());
          sycl::buffer<float, 1> c_buf(c.data(), c.size());

          auto start_time = std::chrono::high_resolution_clock::now();

          queue.submit([&](sycl::handler& cgh) {
            auto a_acc = a_buf.get_access<sycl::access::mode::read>(cgh);
            auto b_acc = b_buf.get_access<sycl::access::mode::read>(cgh);
            auto c_acc = c_buf.get_access<sycl::access::mode::write>(cgh);

            cgh.parallel_for<class __GEMM_MT>(sycl::range<2>(size, size), [=](sycl::id<2> id) {
              auto a_acc_ptr = a_acc.get_multi_ptr<sycl::access::decorated::no>();
              auto b_acc_ptr = b_acc.get_multi_ptr<sycl::access::decorated::no>();
              auto c_acc_ptr = c_acc.get_multi_ptr<sycl::access::decorated::no>();
              GEMM(a_acc_ptr.get(), b_acc_ptr.get(), c_acc_ptr.get(), size, id);
            });
          });
          queue.wait_and_throw();

          auto end_time = std::chrono::high_resolution_clock::now();
          auto duration =
              std::chrono::duration_cast<std::chrono::microseconds>(end_time - start_time);

          {
            std::lock_guard<std::mutex> lock(print_mutex);
            std::cout << "[Thread " << thread_id << "] GEMM kernel " << (i + 1) << " completed in "
                      << duration.count() << " μs" << std::endl;
          }

          std::this_thread::sleep_for(std::chrono::milliseconds(10));
        } catch (const std::exception& e) {
          std::lock_guard<std::mutex> lock(print_mutex);
          std::cout << "[Thread " << thread_id << "] GEMM iteration " << i
                    << " failed: " << e.what() << std::endl;
        }
      }

      {
        std::lock_guard<std::mutex> lock(print_mutex);
        std::cout << "[Thread " << thread_id << "] All GEMM kernels completed" << std::endl;
      }
      threads_completed++;
    } catch (...) {
      thread_exceptions.at(thread_id) = std::current_exception();
      threads_completed++;
    }
  });

  // Thread 2: Vector operations
  threads.emplace_back([&, thread_id = 1]() {
    try {
      threads_ready++;
      while (!all_threads_ready.load()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      }

      {
        std::lock_guard<std::mutex> lock(print_mutex);
        std::cout << "\n[Thread " << thread_id << "] Starting vector operations..." << std::endl;
      }

      const size_t vector_size = 10000;
      std::vector<float> vec_a(vector_size, 2.0f);
      std::vector<float> vec_b(vector_size, 3.0f);
      std::vector<float> vec_c(vector_size, 0.0f);

      // Run vector addition kernels
      for (int i = 0; i < 4; ++i) {
        try {
          sycl::buffer<float, 1> a_buf(vec_a.data(), vec_a.size());
          sycl::buffer<float, 1> b_buf(vec_b.data(), vec_b.size());
          sycl::buffer<float, 1> c_buf(vec_c.data(), vec_c.size());

          auto start_time = std::chrono::high_resolution_clock::now();

          queue.submit([&](sycl::handler& cgh) {
            auto a_acc = a_buf.get_access<sycl::access::mode::read>(cgh);
            auto b_acc = b_buf.get_access<sycl::access::mode::read>(cgh);
            auto c_acc = c_buf.get_access<sycl::access::mode::write>(cgh);

            cgh.parallel_for<class __VectorAdd_MT>(
                sycl::range<1>(vector_size),
                [=](sycl::id<1> idx) { c_acc[idx] = a_acc[idx] + b_acc[idx]; });
          });
          queue.wait_and_throw();

          auto end_time = std::chrono::high_resolution_clock::now();
          auto duration =
              std::chrono::duration_cast<std::chrono::microseconds>(end_time - start_time);

          {
            std::lock_guard<std::mutex> lock(print_mutex);
            std::cout << "[Thread " << thread_id << "] VectorAdd kernel " << (i + 1)
                      << " completed in " << duration.count() << " μs" << std::endl;
          }

          std::this_thread::sleep_for(std::chrono::milliseconds(5));
        } catch (const std::exception& e) {
          std::lock_guard<std::mutex> lock(print_mutex);
          std::cout << "[Thread " << thread_id << "] Vector iteration " << i
                    << " failed: " << e.what() << std::endl;
        }
      }

      {
        std::lock_guard<std::mutex> lock(print_mutex);
        std::cout << "[Thread " << thread_id << "] All vector operations completed" << std::endl;
      }
      threads_completed++;
    } catch (...) {
      thread_exceptions.at(thread_id) = std::current_exception();
      threads_completed++;
    }
  });

  // Thread 3: Memory operations
  threads.emplace_back([&, thread_id = 2]() {
    try {
      threads_ready++;
      while (!all_threads_ready.load()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      }

      {
        std::lock_guard<std::mutex> lock(print_mutex);
        std::cout << "\n[Thread " << thread_id << "] Starting memory operations..." << std::endl;
      }

      const size_t mem_size = 8192;
      std::vector<int> data(mem_size, 42);

      // Run memory fill/copy operations
      for (int i = 0; i < 3; ++i) {
        try {
          sycl::buffer<int, 1> data_buf(data.data(), data.size());

          auto start_time = std::chrono::high_resolution_clock::now();

          // Memory fill operation
          queue.submit([&](sycl::handler& cgh) {
            auto acc = data_buf.get_access<sycl::access::mode::write>(cgh);
            cgh.parallel_for<class __MemFill_MT>(sycl::range<1>(mem_size), [=](sycl::id<1> idx) {
              acc[idx] = static_cast<int>(idx[0]) + i;
            });
          });
          queue.wait_and_throw();

          auto mid_time = std::chrono::high_resolution_clock::now();

          // Memory copy-like operation
          queue.submit([&](sycl::handler& cgh) {
            auto acc = data_buf.get_access<sycl::access::mode::read_write>(cgh);
            cgh.parallel_for<class __MemCopy_MT>(
                sycl::range<1>(mem_size / 2),
                [=](sycl::id<1> idx) { acc[idx + mem_size / 2] = acc[idx]; });
          });
          queue.wait_and_throw();

          auto end_time = std::chrono::high_resolution_clock::now();
          auto fill_duration =
              std::chrono::duration_cast<std::chrono::microseconds>(mid_time - start_time);
          auto copy_duration =
              std::chrono::duration_cast<std::chrono::microseconds>(end_time - mid_time);

          {
            std::lock_guard<std::mutex> lock(print_mutex);
            std::cout << "[Thread " << thread_id << "] Memory operations " << (i + 1)
                      << " - Fill: " << fill_duration.count()
                      << " μs, Copy: " << copy_duration.count() << " μs" << std::endl;
          }

          std::this_thread::sleep_for(std::chrono::milliseconds(8));
        } catch (const std::exception& e) {
          std::lock_guard<std::mutex> lock(print_mutex);
          std::cout << "[Thread " << thread_id << "] Memory iteration " << i
                    << " failed: " << e.what() << std::endl;
        }
      }

      {
        std::lock_guard<std::mutex> lock(print_mutex);
        std::cout << "[Thread " << thread_id << "] All memory operations completed" << std::endl;
      }
      threads_completed++;
    } catch (...) {
      thread_exceptions.at(thread_id) = std::current_exception();
      threads_completed++;
    }
  });

  // Thread 4: Reduction operations
  threads.emplace_back([&, thread_id = 3]() {
    try {
      threads_ready++;
      while (!all_threads_ready.load()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      }

      {
        std::lock_guard<std::mutex> lock(print_mutex);
        std::cout << "\n[Thread " << thread_id << "] Starting reduction operations..." << std::endl;
      }

      const size_t reduce_size = 16384;
      std::vector<float> input(reduce_size);
      std::vector<float> output(reduce_size / 256, 0.0f);

      // Initialize input data
      for (size_t i = 0; i < reduce_size; ++i) {
        input[i] = static_cast<float>(i % 100) / 100.0f;
      }

      // Run reduction kernels
      for (int i = 0; i < 2; ++i) {
        try {
          sycl::buffer<float, 1> input_buf(input.data(), input.size());
          sycl::buffer<float, 1> output_buf(output.data(), output.size());

          auto start_time = std::chrono::high_resolution_clock::now();

          queue.submit([&](sycl::handler& cgh) {
            auto input_acc = input_buf.get_access<sycl::access::mode::read>(cgh);
            auto output_acc = output_buf.get_access<sycl::access::mode::write>(cgh);

            // Local memory for reduction
            sycl::local_accessor<float, 1> local_mem(sycl::range<1>(256), cgh);

            cgh.parallel_for<class __Reduction_MT>(
                sycl::nd_range<1>(sycl::range<1>(reduce_size), sycl::range<1>(256)),
                [=](sycl::nd_item<1> item) {
                  size_t global_id = item.get_global_id(0);
                  size_t local_id = item.get_local_id(0);
                  size_t group_id = item.get_group(0);

                  // Load data into local memory
                  local_mem[local_id] = (global_id < reduce_size) ? input_acc[global_id] : 0.0f;
                  sycl::group_barrier(item.get_group());

                  // Reduction in local memory
                  for (size_t stride = 128; stride > 0; stride >>= 1) {
                    if (local_id < stride) {
                      local_mem[local_id] += local_mem[local_id + stride];
                    }
                    sycl::group_barrier(item.get_group());
                  }

                  // Write result
                  if (local_id == 0) {
                    output_acc[group_id] = local_mem[0];
                  }
                });
          });
          queue.wait_and_throw();

          auto end_time = std::chrono::high_resolution_clock::now();
          auto duration =
              std::chrono::duration_cast<std::chrono::microseconds>(end_time - start_time);

          {
            std::lock_guard<std::mutex> lock(print_mutex);
            std::cout << "[Thread " << thread_id << "] Reduction kernel " << (i + 1)
                      << " completed in " << duration.count() << " μs" << std::endl;
          }

          std::this_thread::sleep_for(std::chrono::milliseconds(12));
        } catch (const std::exception& e) {
          std::lock_guard<std::mutex> lock(print_mutex);
          std::cout << "[Thread " << thread_id << "] Reduction iteration " << i
                    << " failed: " << e.what() << std::endl;
        }
      }

      {
        std::lock_guard<std::mutex> lock(print_mutex);
        std::cout << "[Thread " << thread_id << "] All reduction operations completed" << std::endl;
      }
      threads_completed++;
    } catch (...) {
      thread_exceptions.at(thread_id) = std::current_exception();
      threads_completed++;
    }
  });

  // Wait for all threads to be ready
  while (threads_ready.load() < num_threads) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }

  std::cout << "\nAll threads ready, starting concurrent execution..." << std::endl;
  all_threads_ready = true;

  // Wait for all threads to complete with timeout
  auto start_time = std::chrono::steady_clock::now();
  const auto timeout = std::chrono::seconds(30);

  while (threads_completed.load() < num_threads) {
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    auto elapsed = std::chrono::steady_clock::now() - start_time;
    if (elapsed > timeout) {
      std::cout << "Timeout waiting for threads to complete" << std::endl;
      break;
    }
  }

  // Join all threads
  for (auto& thread : threads) {
    if (thread.joinable()) {
      thread.join();
    }
  }

  // Check for thread exceptions
  for (int i = 0; i < num_threads; ++i) {
    if (thread_exceptions.at(i)) {
      try {
        std::rethrow_exception(thread_exceptions.at(i));
      } catch (const std::exception& e) {
        std::cout << "[Thread " << i << "] Exception: " << e.what() << std::endl;
      }
    }
  }

  std::cout << "\n=== All threads completed, stopping collection ===" << std::endl;

  // Stop collection
  EXPECT_EQ(ptiMetricsScopeStopCollection(scope_handle), PTI_SUCCESS);

  // Process collected data with detailed metrics printing
  size_t buffer_count = 0;
  EXPECT_EQ(ptiMetricsScopeGetCollectionBuffersCount(scope_handle, &buffer_count), PTI_SUCCESS);

  std::cout << "\n=== METRICS COLLECTION RESULTS ===" << std::endl;
  std::cout << "Total collection buffers: " << buffer_count << std::endl;

  size_t total_records = 0;
  std::map<std::string, int> kernel_type_counts;
  std::map<std::string, std::vector<double>> metric_values_by_kernel;

  if (buffer_count > 0) {
    for (size_t i = 0; i < buffer_count; i++) {
      std::cout << "\n--- Processing Buffer " << i << " with User Buffer---" << std::endl;

      void* buffer = nullptr;
      size_t buffer_size = 0;
      EXPECT_EQ(ptiMetricsScopeGetCollectionBuffer(scope_handle, i, &buffer, &buffer_size),
                PTI_SUCCESS);

      if (buffer != nullptr) {
        pti_metrics_scope_collection_buffer_properties_t props;
        props._struct_size = sizeof(props);
        EXPECT_EQ(ptiMetricsScopeGetCollectionBufferProperties(scope_handle, buffer, &props),
                  PTI_SUCCESS);

        total_records += props._num_scopes;
        std::cout << "Buffer " << i << " properties:" << std::endl;
        std::cout << "  Device: " << reinterpret_cast<void*>(props._device_handle) << std::endl;
        std::cout << "  Records: " << props._num_scopes << std::endl;
        std::cout << "  Size: " << buffer_size << " bytes" << std::endl;

        // Query required buffer size for user buffer
        size_t required_buffer_size = 0;
        size_t records_count = 0;
        pti_result query_result = ptiMetricsScopeQueryMetricsBufferSize(
            scope_handle, buffer, &required_buffer_size, &records_count);

        if (query_result == PTI_SUCCESS && records_count > 0 && required_buffer_size > 0) {
          std::cout << "  Required user buffer size: " << required_buffer_size << " bytes"
                    << std::endl;
          std::cout << "  Records count: " << records_count << std::endl;

          // User allocates the buffer
          auto metrics_buffer = std::make_unique<uint8_t[]>(required_buffer_size);
          ASSERT_NE(metrics_buffer, nullptr) << "Failed to allocate user buffer";

          // Calculate metrics into user buffer for detailed analysis
          size_t actual_records_count = 0;
          pti_result calc_result =
              ptiMetricsScopeCalculateMetrics(scope_handle, buffer, metrics_buffer.get(),
                                              required_buffer_size, &actual_records_count);

          if (calc_result == PTI_SUCCESS && actual_records_count > 0) {
            std::cout << "  Successfully calculated metrics for " << actual_records_count
                      << " kernel records using user buffer" << std::endl;

            auto records = reinterpret_cast<pti_metrics_scope_record_t*>(metrics_buffer.get());

            // Process each kernel record
            for (size_t r = 0; r < actual_records_count; r++) {
              std::cout << "\n  === Kernel Record " << r << " ===" << std::endl;
              std::cout << "    Kernel ID: " << records[r]._kernel_id << std::endl;
              std::cout << "    Queue: " << reinterpret_cast<void*>(records[r]._queue) << std::endl;

              std::string kernel_name = "Unknown";
              if (records[r]._kernel_name) {
                kernel_name = std::string(records[r]._kernel_name);
                std::cout << "    Kernel Name: " << kernel_name << std::endl;
              }

              // Count kernel types
              std::string kernel_type = "Other";
              if (kernel_name.find("GEMM") != std::string::npos)
                kernel_type = "GEMM";
              else if (kernel_name.find("VectorAdd") != std::string::npos)
                kernel_type = "VectorAdd";
              else if (kernel_name.find("MemFill") != std::string::npos)
                kernel_type = "MemFill";
              else if (kernel_name.find("MemCopy") != std::string::npos)
                kernel_type = "MemCopy";
              else if (kernel_name.find("Reduction") != std::string::npos)
                kernel_type = "Reduction";

              kernel_type_counts[kernel_type]++;

              // Direct access to requested metrics using metadata
              std::cout << "    Metrics (" << metadata._metrics_count << " total):" << std::endl;

              // Validate that we have metric values
              EXPECT_NE(records[r]._metrics_values, nullptr);

              for (uint32_t m = 0; m < metadata._metrics_count; ++m) {
                std::string formatted_value = FormatMetricValue(m, records[r]._metrics_values[m]);
                std::cout << "      " << std::setw(25) << std::left << metadata._metric_names[m]
                          << ": " << std::setw(15) << std::right << formatted_value << std::endl;

                // Store metric values for summary
                std::string metric_key = kernel_type + "::" + metadata._metric_names[m];

                // Extract numeric value for averaging
                double numeric_value = 0.0;
                switch (metadata._value_types[m]) {
                  case PTI_METRIC_VALUE_TYPE_UINT32:
                    numeric_value = static_cast<double>(records[r]._metrics_values[m].ui32);
                    break;
                  case PTI_METRIC_VALUE_TYPE_UINT64:
                    numeric_value = static_cast<double>(records[r]._metrics_values[m].ui64);
                    break;
                  case PTI_METRIC_VALUE_TYPE_FLOAT32:
                    numeric_value = static_cast<double>(records[r]._metrics_values[m].fp32);
                    break;
                  case PTI_METRIC_VALUE_TYPE_FLOAT64:
                    numeric_value = records[r]._metrics_values[m].fp64;
                    break;
                  default:
                    numeric_value = 0.0;
                    break;
                }
                metric_values_by_kernel[metric_key].push_back(numeric_value);
              }
            }
          } else {
            std::cout << "  Failed to calculate metrics into user buffer (result: " << calc_result
                      << ")" << std::endl;
          }
        } else {
          std::cout << "  Failed to query buffer size (result: " << query_result << ")"
                    << std::endl;
        }
      }
    }

    // Print summary statistics
    std::cout << "\n=== SUMMARY STATISTICS ===" << std::endl;
    std::cout << "Total kernel records collected: " << total_records << std::endl;
    std::cout << "Kernel type distribution:" << std::endl;

    for (const auto& [kernel_type, count] : kernel_type_counts) {
      std::cout << "  " << std::setw(15) << std::left << kernel_type << ": " << count << " kernels"
                << std::endl;
    }

    if (!metric_values_by_kernel.empty()) {
      std::cout << "\nAverage metric values by kernel type:" << std::endl;

      std::map<std::string, std::map<std::string, double>> avg_metrics_by_type;

      for (const auto& [metric_key, values] : metric_values_by_kernel) {
        size_t pos = metric_key.find("::");
        if (pos != std::string::npos) {
          std::string kernel_type = metric_key.substr(0, pos);
          std::string metric_name = metric_key.substr(pos + 2);

          double sum = 0.0;
          for (double val : values) sum += val;
          double avg = values.empty() ? 0.0 : sum / values.size();

          avg_metrics_by_type[kernel_type][metric_name] = avg;
        }
      }

      for (const auto& [kernel_type, metrics] : avg_metrics_by_type) {
        std::cout << "\n  " << kernel_type << " kernels:" << std::endl;
        for (const auto& [metric_name, avg_value] : metrics) {
          std::cout << "    " << std::setw(25) << std::left << metric_name << ": " << std::setw(15)
                    << std::right << std::fixed << std::setprecision(3) << avg_value << std::endl;
        }
      }
    }

  } else {
    std::cout << "\nNo data collected. This might indicate:" << std::endl;
    std::cout << "  1. Callbacks were not triggered" << std::endl;
    std::cout << "  2. No GPU kernels were detected" << std::endl;
    std::cout << "  3. Query data collection failed" << std::endl;
    std::cout << "  4. Metric group not supported on this device" << std::endl;
  }

  std::cout << "\n=== MULTI-THREADED TEST SUMMARY ===" << std::endl;
  std::cout << "Threads completed: " << threads_completed.load() << "/" << num_threads << std::endl;
  std::cout << "Total kernel records: " << total_records << std::endl;
  std::cout << "Collection buffers used: " << buffer_count << std::endl;
  std::cout << "Unique kernel types detected: " << kernel_type_counts.size() << std::endl;

  // The test passes if:
  // 1. All threads completed without crashing
  // 2. Collection worked without errors
  // 3. We collected some data (even if callbacks didn't trigger, the API should work)
  EXPECT_EQ(threads_completed.load(), num_threads);

  EXPECT_EQ(ptiMetricsScopeDisable(scope_handle), PTI_SUCCESS);

  std::cout << "\n=== Multi-threaded metrics scope test completed successfully ===" << std::endl;
  std::cout << std::defaultfloat;
  std::cout.precision(default_precision);
  std::cout.flags(default_flags);
  std::cout.fill(default_fill);
}

TEST_F(GemmMetricsScopeFixtureTest, ScopeWithOverheadTracking) {
  GemmMetricsScopeFixtureTest::overhead_stats.Reset();

  EXPECT_EQ(ptiViewEnableRuntimeApiClass(1, PTI_API_CLASS_GPU_OPERATION_CORE, PTI_API_GROUP_ALL),
            PTI_SUCCESS);
  EXPECT_EQ(ptiViewEnable(PTI_VIEW_COLLECTION_OVERHEAD), PTI_SUCCESS);

  // Set up metrics scope collection
  pti_scope_collection_handle_t scope_handle = nullptr;
  EXPECT_EQ(ptiMetricsScopeEnable(&scope_handle), PTI_SUCCESS);

  // Configure with ComputeBasic metrics
  pti_device_handle_t device = devices.size() > 0 ? devices.at(0)._handle : nullptr;
  auto kMetricNames = std::array{"GpuTime",
                                 "GpuCoreClocks",
                                 "AvgGpuCoreFrequencyMHz",
                                 "XVE_INST_EXECUTED_ALU0_ALL_UTILIZATION",
                                 "XVE_ACTIVE",
                                 "XVE_STALL"};

  const auto metric_count = static_cast<uint32_t>(kMetricNames.size());
  pti_result config_result = ptiMetricsScopeConfigure(
      scope_handle, PTI_METRICS_SCOPE_AUTO_KERNEL, &device, 1, kMetricNames.data(), metric_count);

  if (config_result != PTI_SUCCESS) {
    std::cout << "Configuration failed with error: " << config_result << std::endl;
    EXPECT_EQ(ptiMetricsScopeDisable(scope_handle), PTI_SUCCESS);
    EXPECT_EQ(ptiViewDisable(PTI_VIEW_COLLECTION_OVERHEAD), PTI_SUCCESS);
    EXPECT_EQ(ptiViewDisable(PTI_VIEW_RUNTIME_API), PTI_SUCCESS);
    return;
  }

  // Query and set buffer size
  size_t estimated_buffer_size = 0;
  EXPECT_EQ(ptiMetricsScopeQueryCollectionBufferSize(scope_handle, 10, &estimated_buffer_size),
            PTI_SUCCESS);
  EXPECT_GT(estimated_buffer_size, static_cast<size_t>(0));

  EXPECT_EQ(ptiMetricsScopeSetCollectionBufferSize(scope_handle, estimated_buffer_size),
            PTI_SUCCESS);

  // Get metadata
  pti_metrics_scope_record_metadata_t metadata;
  metadata._struct_size = sizeof(pti_metrics_scope_record_metadata_t);
  EXPECT_EQ(ptiMetricsScopeGetMetricsMetadata(scope_handle, &metadata), PTI_SUCCESS);

  std::cout << "=== Testing Metrics Scope with Overhead Tracking ===" << std::endl;
  std::cout << "Metrics count per record: " << metadata._metrics_count << std::endl;

  // Start collection
  EXPECT_EQ(ptiMetricsScopeStartCollection(scope_handle), PTI_SUCCESS);

  // Run GEMM workload
  try {
    RunGemm(256, 2);  // Small matrix size, 2 iterations
  } catch (...) {
    std::cout << "GEMM workload failed, but continuing with test" << std::endl;
  }

  // Stop collection
  EXPECT_EQ(ptiMetricsScopeStopCollection(scope_handle), PTI_SUCCESS);

  // Get metrics scope buffer count
  size_t buffer_count = 0;
  EXPECT_EQ(ptiMetricsScopeGetCollectionBuffersCount(scope_handle, &buffer_count), PTI_SUCCESS);

  std::cout << "\n=== Metrics Scope Results ===" << std::endl;
  std::cout << "Number of collection buffers: " << buffer_count << std::endl;

  size_t total_metrics_records = 0;

  // Process metrics scope buffers
  if (buffer_count > 0) {
    for (size_t i = 0; i < buffer_count; i++) {
      void* buffer_data = nullptr;
      size_t actual_buffer_size = 0;
      EXPECT_EQ(
          ptiMetricsScopeGetCollectionBuffer(scope_handle, i, &buffer_data, &actual_buffer_size),
          PTI_SUCCESS);

      if (buffer_data != nullptr) {
        pti_metrics_scope_collection_buffer_properties_t props;
        props._struct_size = sizeof(props);
        EXPECT_EQ(ptiMetricsScopeGetCollectionBufferProperties(scope_handle, buffer_data, &props),
                  PTI_SUCCESS);

        std::cout << "  Buffer " << i << ": " << props._num_scopes << " scopes" << std::endl;

        // Query and calculate metrics
        size_t required_buffer_size = 0;
        size_t records_count = 0;

        pti_result query_result = ptiMetricsScopeQueryMetricsBufferSize(
            scope_handle, buffer_data, &required_buffer_size, &records_count);

        if (query_result == PTI_SUCCESS && records_count > 0) {
          auto metrics_buffer = std::make_unique<uint8_t[]>(required_buffer_size);
          size_t actual_records_count = 0;

          pti_result calc_result =
              ptiMetricsScopeCalculateMetrics(scope_handle, buffer_data, metrics_buffer.get(),
                                              required_buffer_size, &actual_records_count);

          if (calc_result == PTI_SUCCESS) {
            std::cout << "  Calculated " << actual_records_count << " metric records" << std::endl;
            total_metrics_records += actual_records_count;

            // Validate we can access the records
            auto records = reinterpret_cast<pti_metrics_scope_record_t*>(metrics_buffer.get());
            for (size_t r = 0; r < actual_records_count; r++) {
              EXPECT_NE(records[r]._metrics_values, nullptr);
              if (records[r]._kernel_name) {
                std::cout << "    Record " << r << ": " << records[r]._kernel_name << std::endl;
              }
            }
          }
        }
      }
    }
  }

  // Flush all views to ensure overhead records are captured
  EXPECT_EQ(ptiFlushAllViews(), PTI_SUCCESS);

  // Display overhead tracking results
  std::cout << "\n=== Overhead Tracking Results ===" << std::endl;
  std::cout << "Overhead records collected: "
            << GemmMetricsScopeFixtureTest::overhead_stats.overhead_records.size() << std::endl;

  std::cout << "\n=== View Records Summary ===" << std::endl;
  std::cout << "GPU Kernel records: "
            << GemmMetricsScopeFixtureTest::overhead_stats.kernel_record_count << std::endl;
  std::cout << "Memory Copy records: "
            << GemmMetricsScopeFixtureTest::overhead_stats.mem_copy_record_count << std::endl;
  std::cout << "Runtime API records: "
            << GemmMetricsScopeFixtureTest::overhead_stats.runtime_api_record_count << std::endl;
  std::cout << "Invalid records: "
            << GemmMetricsScopeFixtureTest::overhead_stats.invalid_record_count << std::endl;

  std::cout << "\n=== Test Validation ===" << std::endl;

  // Check metrics scope records
  ASSERT_GT(total_metrics_records, static_cast<size_t>(0))
      << "FAILURE: No metrics scope records collected. Expected at least 1 record.";
  std::cout << "PASS: Metrics scope records collected: " << total_metrics_records << std::endl;

  // Check overhead records
  ASSERT_GT(GemmMetricsScopeFixtureTest::overhead_stats.overhead_records.size(),
            static_cast<size_t>(0))
      << "FAILURE: No overhead records collected. Expected at least 1 overhead record when "
         "PTI_VIEW_COLLECTION_OVERHEAD is enabled.";
  std::cout << "PASS: Overhead records collected: "
            << GemmMetricsScopeFixtureTest::overhead_stats.overhead_records.size() << std::endl;

  // Check for invalid records (should be zero)
  ASSERT_EQ(GemmMetricsScopeFixtureTest::overhead_stats.invalid_record_count,
            static_cast<size_t>(0))
      << "FAILURE: Received " << GemmMetricsScopeFixtureTest::overhead_stats.invalid_record_count
      << " PTI_VIEW_INVALID records.";
  std::cout << "PASS: No invalid records received" << std::endl;

  // Check each view kind - all should have records
  ASSERT_GT(GemmMetricsScopeFixtureTest::overhead_stats.kernel_record_count, static_cast<size_t>(0))
      << "FAILURE: No PTI_VIEW_DEVICE_GPU_KERNEL records received. Expected at least 1.";
  std::cout << "PASS: GPU Kernel records received" << std::endl;

  ASSERT_GT(GemmMetricsScopeFixtureTest::overhead_stats.mem_copy_record_count,
            static_cast<size_t>(0))
      << "FAILURE: No PTI_VIEW_DEVICE_GPU_MEM_COPY records received. Expected at least 1.";
  std::cout << "PASS: Memory Copy records received" << std::endl;

  ASSERT_GT(GemmMetricsScopeFixtureTest::overhead_stats.runtime_api_record_count,
            static_cast<size_t>(0))
      << "FAILURE: No PTI_VIEW_RUNTIME_API records received. Expected at least 1.";
  std::cout << "PASS: Runtime API records received" << std::endl;

  std::cout << "\n=== TEST PASSED: All validations successful ===" << std::endl;

  // Cleanup
  EXPECT_EQ(ptiMetricsScopeDisable(scope_handle), PTI_SUCCESS);
  EXPECT_EQ(ptiViewDisable(PTI_VIEW_COLLECTION_OVERHEAD), PTI_SUCCESS);
  EXPECT_EQ(ptiViewDisable(PTI_VIEW_RUNTIME_API), PTI_SUCCESS);

  std::cout << "\n=== Overhead tracking test completed ===" << std::endl;
}

// ============================================================================
// Multi-Device Feature Tests
// ============================================================================

std::optional<sycl::device> FindSyclDeviceForPtiHandle(pti_device_handle_t pti_handle) {
  for (auto& platform : sycl::platform::get_platforms()) {
    if (platform.get_backend() != sycl::backend::ext_oneapi_level_zero) {
      continue;
    }
    for (auto& dev : platform.get_devices(sycl::info::device_type::gpu)) {
      auto* native = sycl::get_native<sycl::backend::ext_oneapi_level_zero>(dev);
      if (static_cast<pti_device_handle_t>(native) == pti_handle) {
        return dev;
      }
    }
  }
  return std::nullopt;
}

// Configuration argument validation for auto-detect mode.
// (The success path is covered by AutoDetectStartStop.)
TEST_F(GemmMetricsScopeFixtureTest, MultiDeviceConfigurationValidation) {
  if (devices.size() < 1) {
    GTEST_SKIP() << "Need at least 1 device";
  }

  pti_scope_collection_handle_t handle;
  ASSERT_EQ(PTI_SUCCESS, ptiMetricsScopeEnable(&handle));

  auto kMetricNames = std::array{"GpuTime"};

  // Invalid combination - auto-detect with non-null devices
  pti_device_handle_t device = devices.at(0)._handle;
  pti_result result =
      ptiMetricsScopeConfigure(handle, PTI_METRICS_SCOPE_AUTO_KERNEL, &device, 0,
                               kMetricNames.data(), static_cast<uint32_t>(kMetricNames.size()));
  EXPECT_EQ(PTI_ERROR_BAD_ARGUMENT, result)
      << "Auto-detect mode with non-null devices should return BAD_ARGUMENT";

  // Invalid combination - null devices with explicit count
  result =
      ptiMetricsScopeConfigure(handle, PTI_METRICS_SCOPE_AUTO_KERNEL, nullptr, 1,
                               kMetricNames.data(), static_cast<uint32_t>(kMetricNames.size()));
  EXPECT_EQ(PTI_ERROR_BAD_ARGUMENT, result)
      << "Null devices with explicit count should return BAD_ARGUMENT";

  ASSERT_EQ(PTI_SUCCESS, ptiMetricsScopeDisable(handle));
}

// Test 1: Smallest test that the multi-device collection block is removed.
// Configure 2 devices, set buffer size, start, stop. No GPU work submitted —
// keeps the failure surface focused on the StartCollection contract.
TEST_F(GemmMetricsScopeFixtureTest, StartStopCollection) {
  pti_scope_collection_handle_t handle = nullptr;
  ASSERT_EQ(PTI_SUCCESS, ptiMetricsScopeEnable(&handle));

  std::vector<pti_device_handle_t> device_handles;
  for (const auto& d : devices) {
    device_handles.push_back(d._handle);
  }
  auto kMetricNames = std::array{"GpuTime"};

  CONFIGURE_OR_SKIP_IF_NON_UNIFORM(handle, device_handles.data(),
                                   static_cast<uint32_t>(device_handles.size()),
                                   kMetricNames.data(), static_cast<uint32_t>(kMetricNames.size()));

  EXPECT_EQ(PTI_SUCCESS, ptiMetricsScopeSetCollectionBufferSize(handle, 1024));

  EXPECT_EQ(PTI_SUCCESS, ptiMetricsScopeStartCollection(handle));
  EXPECT_EQ(PTI_SUCCESS, ptiMetricsScopeStopCollection(handle));

  EXPECT_EQ(PTI_SUCCESS, ptiMetricsScopeDisable(handle));
}

// End-to-end collection. Submit GEMM serially to each configured device, verify
// per-device buffer attribution, and that metrics can be calculated for each
// buffer. Runs on every configured device (including a single-device host).
TEST_F(GemmMetricsScopeFixtureTest, CompleteWorkflowWithGemm) {
  pti_scope_collection_handle_t handle = nullptr;
  ASSERT_EQ(PTI_SUCCESS, ptiMetricsScopeEnable(&handle));

  std::vector<pti_device_handle_t> device_handles;
  for (const auto& d : devices) {
    device_handles.push_back(d._handle);
  }
  std::set<pti_device_handle_t> configured_handles(device_handles.begin(), device_handles.end());

  auto kMetricNames = std::array{"GpuTime",
                                 "GpuCoreClocks",
                                 "AvgGpuCoreFrequencyMHz",
                                 "XVE_INST_EXECUTED_ALU0_ALL_UTILIZATION",
                                 "XVE_ACTIVE",
                                 "XVE_STALL"};
  const auto metric_count = static_cast<uint32_t>(kMetricNames.size());

  CONFIGURE_OR_SKIP_IF_NON_UNIFORM(handle, device_handles.data(),
                                   static_cast<uint32_t>(device_handles.size()),
                                   kMetricNames.data(), metric_count);

  size_t buffer_size = 0;
  ASSERT_EQ(PTI_SUCCESS, ptiMetricsScopeQueryCollectionBufferSize(handle, 50, &buffer_size));
  ASSERT_EQ(PTI_SUCCESS, ptiMetricsScopeSetCollectionBufferSize(handle, buffer_size));

  ASSERT_EQ(PTI_SUCCESS, ptiMetricsScopeStartCollection(handle));

  // Submit one GEMM to each configured device.
  for (auto pti_handle : device_handles) {
    auto match = FindSyclDeviceForPtiHandle(pti_handle);
    ASSERT_TRUE(match.has_value()) << "Could not map pti_device_handle to sycl::device";
    try {
      RunGemm(128, 1, &(*match));
    } catch (const std::exception& e) {
      ADD_FAILURE() << "GEMM submission failed on device " << pti_handle << ": " << e.what();
    }
  }

  ASSERT_EQ(PTI_SUCCESS, ptiMetricsScopeStopCollection(handle));

  size_t buffer_count = 0;
  ASSERT_EQ(PTI_SUCCESS, ptiMetricsScopeGetCollectionBuffersCount(handle, &buffer_count));
  EXPECT_GE(buffer_count, device_handles.size()) << "Expected at least one buffer per device";

  std::set<pti_device_handle_t> seen_devices;
  for (size_t i = 0; i < buffer_count; ++i) {
    void* buffer = nullptr;
    size_t actual_size = 0;
    ASSERT_EQ(PTI_SUCCESS, ptiMetricsScopeGetCollectionBuffer(handle, i, &buffer, &actual_size));
    ASSERT_NE(buffer, nullptr);

    pti_metrics_scope_collection_buffer_properties_t bprops;
    bprops._struct_size = sizeof(bprops);
    ASSERT_EQ(PTI_SUCCESS, ptiMetricsScopeGetCollectionBufferProperties(handle, buffer, &bprops));

    EXPECT_EQ(configured_handles.count(bprops._device_handle), 1u)
        << "Buffer " << i << " has unexpected device handle " << bprops._device_handle;
    seen_devices.insert(bprops._device_handle);
    EXPECT_GE(bprops._num_scopes, 1u);

    size_t required = 0;
    size_t records = 0;
    ASSERT_EQ(PTI_SUCCESS,
              ptiMetricsScopeQueryMetricsBufferSize(handle, buffer, &required, &records));
    if (records > 0) {
      auto user_buf = std::make_unique<uint8_t[]>(required);
      size_t actual_records = 0;
      EXPECT_EQ(PTI_SUCCESS, ptiMetricsScopeCalculateMetrics(handle, buffer, user_buf.get(),
                                                             required, &actual_records));
      EXPECT_GE(actual_records, 1u);
    }
  }

  EXPECT_EQ(seen_devices.size(), device_handles.size())
      << "Expected every configured device to produce a buffer";

  EXPECT_EQ(PTI_SUCCESS, ptiMetricsScopeDisable(handle));
}

// Test 3: Auto-detect mode (devices=nullptr, count=0) reaches start/stop.
// The primary user-facing path for multi-device. Distinct from Test 1 in
// argument validation; doesn't duplicate end-to-end coverage from Test 2.
TEST_F(GemmMetricsScopeFixtureTest, AutoDetectStartStop) {
  pti_scope_collection_handle_t handle = nullptr;
  ASSERT_EQ(PTI_SUCCESS, ptiMetricsScopeEnable(&handle));

  auto kMetricNames = std::array{"GpuTime"};
  CONFIGURE_OR_SKIP_IF_NON_UNIFORM(handle, nullptr, 0, kMetricNames.data(),
                                   static_cast<uint32_t>(kMetricNames.size()));

  EXPECT_EQ(PTI_SUCCESS, ptiMetricsScopeSetCollectionBufferSize(handle, 1024));
  EXPECT_EQ(PTI_SUCCESS, ptiMetricsScopeStartCollection(handle));
  EXPECT_EQ(PTI_SUCCESS, ptiMetricsScopeStopCollection(handle));

  EXPECT_EQ(PTI_SUCCESS, ptiMetricsScopeDisable(handle));
}

// Test 4: Multi-threaded multi-device. 4 threads per device (8 total) each
// submit 20 GEMM kernels concurrently during an active collection. Exercises
// the per-device buffers shared by several threads under cross-device concurrency.
// ScopeMultiThreadedDifferentKernels covers the single-device case; this is the orthogonal
// multi-device case.
TEST_F(GemmMetricsScopeMultiDeviceFixtureTest, MultiDeviceMultiThreadedConcurrentSubmission) {
  pti_scope_collection_handle_t handle = nullptr;
  ASSERT_EQ(PTI_SUCCESS, ptiMetricsScopeEnable(&handle));

  std::vector<pti_device_handle_t> device_handles;
  device_handles.push_back(devices.at(0)._handle);
  device_handles.push_back(devices.at(1)._handle);
  auto kMetricNames = std::array{"GpuTime", "GpuCoreClocks"};
  const auto metric_count = static_cast<uint32_t>(kMetricNames.size());

  CONFIGURE_OR_SKIP_IF_NON_UNIFORM(handle, device_handles.data(), 2, kMetricNames.data(),
                                   metric_count);

  size_t buffer_size = 0;
  ASSERT_EQ(PTI_SUCCESS, ptiMetricsScopeQueryCollectionBufferSize(handle, 200, &buffer_size));
  ASSERT_EQ(PTI_SUCCESS, ptiMetricsScopeSetCollectionBufferSize(handle, buffer_size));

  ASSERT_EQ(PTI_SUCCESS, ptiMetricsScopeStartCollection(handle));

  constexpr int kThreadsPerDevice = 4;
  constexpr int kKernelsPerThread = 20;
  RunGemmThreadsPerDevice(kThreadsPerDevice, kKernelsPerThread, device_handles);

  ASSERT_EQ(PTI_SUCCESS, ptiMetricsScopeStopCollection(handle));

  std::set<pti_device_handle_t> expected_devices(device_handles.begin(), device_handles.end());
  std::set<pti_device_handle_t> seen_devices;
  const size_t total_records = IterateBuffersCheckDevices(handle, expected_devices, seen_devices);

  EXPECT_EQ(seen_devices.size(), 2u) << "Both devices should have produced buffers";
  const int num_threads = kThreadsPerDevice * static_cast<int>(device_handles.size());
  EXPECT_GE(total_records, static_cast<size_t>(num_threads * kKernelsPerThread))
      << "Total records should reflect roughly all submitted kernels";

  EXPECT_EQ(PTI_SUCCESS, ptiMetricsScopeDisable(handle));
}

// Test 5: Asymmetric load. 2 devices configured, kernel submitted only to
// device 0. Verifies stop/finalize doesn't hang on the idle device and no
// phantom buffers appear for the device that received no work.
TEST_F(GemmMetricsScopeMultiDeviceFixtureTest, MultiDeviceKernelOnlyOnOneDevice) {
  pti_scope_collection_handle_t handle = nullptr;
  ASSERT_EQ(PTI_SUCCESS, ptiMetricsScopeEnable(&handle));

  std::array device_handles{devices.at(0)._handle, devices.at(1)._handle};
  auto kMetricNames = std::array{"GpuTime"};

  CONFIGURE_OR_SKIP_IF_NON_UNIFORM(handle, device_handles.data(), 2, kMetricNames.data(),
                                   static_cast<uint32_t>(kMetricNames.size()));

  size_t buffer_size = 0;
  ASSERT_EQ(PTI_SUCCESS, ptiMetricsScopeQueryCollectionBufferSize(handle, 10, &buffer_size));
  ASSERT_EQ(PTI_SUCCESS, ptiMetricsScopeSetCollectionBufferSize(handle, buffer_size));

  ASSERT_EQ(PTI_SUCCESS, ptiMetricsScopeStartCollection(handle));

  // Submit only to device 0; device 1 stays idle.
  auto match = FindSyclDeviceForPtiHandle(devices.at(0)._handle);
  ASSERT_TRUE(match.has_value()) << "Could not map device 0 to sycl::device";
  try {
    RunGemm(128, 1, &(*match));
  } catch (const std::exception& e) {
    ADD_FAILURE() << "GEMM submission failed: " << e.what();
  }

  ASSERT_EQ(PTI_SUCCESS, ptiMetricsScopeStopCollection(handle));

  std::set<pti_device_handle_t> expected_devices = {devices.at(0)._handle};
  std::set<pti_device_handle_t> seen_devices;
  IterateBuffersCheckDevices(handle, expected_devices, seen_devices);
  EXPECT_EQ(seen_devices.size(), 1u);
  EXPECT_EQ(seen_devices.count(devices.at(0)._handle), 1u);
  EXPECT_EQ(seen_devices.count(devices.at(1)._handle), 0u);

  EXPECT_EQ(PTI_SUCCESS, ptiMetricsScopeDisable(handle));
}

// Test 6: Ring under pressure on both devices. Tiny buffer (~5 records) plus
// 20 kernels per device wraps each device's ring independently.
TEST_F(GemmMetricsScopeMultiDeviceFixtureTest, MultiDeviceRingWrapsBothDevices) {
  pti_scope_collection_handle_t handle = nullptr;
  ASSERT_EQ(PTI_SUCCESS, ptiMetricsScopeEnable(&handle));

  std::array device_handles{devices.at(0)._handle, devices.at(1)._handle};
  auto kMetricNames = std::array{"GpuTime"};

  CONFIGURE_OR_SKIP_IF_NON_UNIFORM(handle, device_handles.data(), 2, kMetricNames.data(),
                                   static_cast<uint32_t>(kMetricNames.size()));

  // Small buffer (~5 records) so 20 kernels per device wrap the ring.
  size_t small_buffer_size = 0;
  ASSERT_EQ(PTI_SUCCESS, ptiMetricsScopeQueryCollectionBufferSize(handle, 5, &small_buffer_size));
  ASSERT_EQ(PTI_SUCCESS, ptiMetricsScopeSetCollectionBufferSize(handle, small_buffer_size));

  ASSERT_EQ(PTI_SUCCESS, ptiMetricsScopeStartCollection(handle))
      << "Multi-device StartCollection should succeed once the block is removed";

  for (auto pti_handle : device_handles) {
    auto match = FindSyclDeviceForPtiHandle(pti_handle);
    ASSERT_TRUE(match.has_value());
    for (int k = 0; k < 20; ++k) {
      try {
        RunGemm(128, 1, &(*match));
      } catch (const std::exception& e) {
        ADD_FAILURE() << "GEMM submission failed: " << e.what();
      }
    }
  }

  ASSERT_EQ(PTI_SUCCESS, ptiMetricsScopeStopCollection(handle));

  size_t buffer_count = 0;
  ASSERT_EQ(PTI_SUCCESS, ptiMetricsScopeGetCollectionBuffersCount(handle, &buffer_count));
  EXPECT_EQ(buffer_count, 2u) << "Expected exactly one buffer per device";

  std::set<pti_device_handle_t> seen_devices;
  for (size_t i = 0; i < buffer_count; ++i) {
    void* buffer = nullptr;
    size_t actual_size = 0;
    ASSERT_EQ(PTI_SUCCESS, ptiMetricsScopeGetCollectionBuffer(handle, i, &buffer, &actual_size));
    pti_metrics_scope_collection_buffer_properties_t bprops;
    bprops._struct_size = sizeof(bprops);
    ASSERT_EQ(PTI_SUCCESS, ptiMetricsScopeGetCollectionBufferProperties(handle, buffer, &bprops));
    EXPECT_TRUE(bprops._device_handle == device_handles.at(0) ||
                bprops._device_handle == device_handles.at(1))
        << "Buffer " << i << " has unexpected device handle " << bprops._device_handle;
    size_t metrics_buffer_size = 0;
    size_t records_count = 0;
    ASSERT_EQ(PTI_SUCCESS, ptiMetricsScopeQueryMetricsBufferSize(
                               handle, buffer, &metrics_buffer_size, &records_count));
    std::vector<uint8_t> metrics_buffer(metrics_buffer_size);
    size_t lost_scopes = 0;
    ASSERT_EQ(PTI_SUCCESS, ptiMetricsScopeCalculateMetrics2(handle, buffer, metrics_buffer.data(),
                                                            metrics_buffer.size(), &records_count,
                                                            &lost_scopes));
    const size_t record_size = (records_count > 0) ? bprops._buffer_size / records_count : 0;
    EXPECT_GT(lost_scopes, 0u) << "20 kernels should wrap a ~5-record ring; record size "
                               << record_size << " B, buffer " << small_buffer_size << " B, kept "
                               << records_count;
    EXPECT_EQ(records_count + lost_scopes, 20u)
        << "device " << bprops._device_handle << ": record size " << record_size << " B, buffer "
        << small_buffer_size << " B, 20 kernels, kept " << records_count << ", lost "
        << lost_scopes;
    seen_devices.insert(bprops._device_handle);
  }
  EXPECT_EQ(seen_devices.size(), 2u);

  EXPECT_EQ(PTI_SUCCESS, ptiMetricsScopeDisable(handle));
}

// Test 7: Reconfigure shrinks device set from 2 to 1. Verifies no stale state
// from device 1's prior profiler bleeds into the second collection — every
// buffer from cycle 2 must belong to device 0.
TEST_F(GemmMetricsScopeMultiDeviceFixtureTest, MultiDeviceReconfigureAfterStop) {
  pti_scope_collection_handle_t handle = nullptr;
  ASSERT_EQ(PTI_SUCCESS, ptiMetricsScopeEnable(&handle));

  // Cycle 1: 2 devices, no GPU work submitted.
  std::array two_devices{devices.at(0)._handle, devices.at(1)._handle};
  auto kMetricNames = std::array{"GpuTime"};
  CONFIGURE_OR_SKIP_IF_NON_UNIFORM(handle, two_devices.data(), 2, kMetricNames.data(),
                                   static_cast<uint32_t>(kMetricNames.size()));
  ASSERT_EQ(PTI_SUCCESS, ptiMetricsScopeSetCollectionBufferSize(handle, 1024));
  ASSERT_EQ(PTI_SUCCESS, ptiMetricsScopeStartCollection(handle));
  ASSERT_EQ(PTI_SUCCESS, ptiMetricsScopeStopCollection(handle));

  // Cycle 2: reconfigure to 1 device (device 0 only), submit GEMM.
  pti_device_handle_t one_device = devices.at(0)._handle;
  ASSERT_EQ(PTI_SUCCESS, ptiMetricsScopeConfigure(handle, PTI_METRICS_SCOPE_AUTO_KERNEL,
                                                  &one_device, 1, kMetricNames.data(),
                                                  static_cast<uint32_t>(kMetricNames.size())))
      << "Cycle 2 reconfigure to single device failed";
  size_t buffer_size = 0;
  ASSERT_EQ(PTI_SUCCESS, ptiMetricsScopeQueryCollectionBufferSize(handle, 10, &buffer_size));
  ASSERT_EQ(PTI_SUCCESS, ptiMetricsScopeSetCollectionBufferSize(handle, buffer_size));
  ASSERT_EQ(PTI_SUCCESS, ptiMetricsScopeStartCollection(handle));

  auto match = FindSyclDeviceForPtiHandle(one_device);
  ASSERT_TRUE(match.has_value()) << "Could not map device 0 to sycl::device";
  try {
    RunGemm(128, 1, &(*match));
  } catch (const std::exception& e) {
    ADD_FAILURE() << "GEMM submission failed: " << e.what();
  }

  ASSERT_EQ(PTI_SUCCESS, ptiMetricsScopeStopCollection(handle));

  std::set<pti_device_handle_t> expected_devices = {one_device};
  std::set<pti_device_handle_t> seen_devices;
  IterateBuffersCheckDevices(handle, expected_devices, seen_devices);

  EXPECT_EQ(PTI_SUCCESS, ptiMetricsScopeDisable(handle));
}

// Auto-detect mode + multi-threaded stress test that scales to ALL devices on
// the host. kThreadsPerDevice threads per device, kKernelsPerThread kernels per
// thread, each thread bound to one device. Verifies auto-detect configures
// every device and that buffers/records are attributed to every device under
// cross-device cross-thread concurrency.
TEST_F(GemmMetricsScopeFixtureTest, AutoDetectMultiThreadedAllDevices) {
  pti_scope_collection_handle_t handle = nullptr;
  ASSERT_EQ(PTI_SUCCESS, ptiMetricsScopeEnable(&handle));

  auto kMetricNames = std::array{"GpuTime", "GpuCoreClocks"};
  const auto metric_count = static_cast<uint32_t>(kMetricNames.size());

  CONFIGURE_OR_SKIP_IF_NON_UNIFORM(handle, nullptr, 0, kMetricNames.data(), metric_count);

  std::vector<pti_device_handle_t> all_handles;
  for (const auto& d : devices) {
    all_handles.push_back(d._handle);
  }
  std::set<pti_device_handle_t> expected_devices(all_handles.begin(), all_handles.end());

  size_t buffer_size = 0;
  ASSERT_EQ(PTI_SUCCESS, ptiMetricsScopeQueryCollectionBufferSize(handle, 200, &buffer_size));
  ASSERT_EQ(PTI_SUCCESS, ptiMetricsScopeSetCollectionBufferSize(handle, buffer_size));

  ASSERT_EQ(PTI_SUCCESS, ptiMetricsScopeStartCollection(handle));

  constexpr int kThreadsPerDevice = 2;
  constexpr int kKernelsPerThread = 5;
  RunGemmThreadsPerDevice(kThreadsPerDevice, kKernelsPerThread, all_handles);

  ASSERT_EQ(PTI_SUCCESS, ptiMetricsScopeStopCollection(handle));

  std::set<pti_device_handle_t> seen_devices;
  const size_t total_records = IterateBuffersCheckDevices(handle, expected_devices, seen_devices);

  EXPECT_EQ(seen_devices.size(), expected_devices.size())
      << "Every auto-detected device should have produced buffers";
  const int num_threads = kThreadsPerDevice * static_cast<int>(all_handles.size());
  EXPECT_GE(total_records, static_cast<size_t>(num_threads * kKernelsPerThread))
      << "Total records should reflect roughly all submitted kernels";

  EXPECT_EQ(PTI_SUCCESS, ptiMetricsScopeDisable(handle));
}

// ============================================================================
// Per-device ring buffer
// ============================================================================

// Distinct kernel names, so a test can tell which records a full buffer kept
class RingOldKernel;
class RingNewKernel;

template <typename KernelName>
void RunNamedKernels(sycl::queue& queue, unsigned count) {
  for (unsigned i = 0; i < count; ++i) {
    queue.single_task<KernelName>([]() {});
  }
  queue.wait();
}

class GemmMetricsScopeRingTest : public GemmMetricsScopeFixtureTest {
 protected:
  void SetUp() override {
    GemmMetricsScopeFixtureTest::SetUp();
    if (devices.empty()) {
      GTEST_SKIP() << "No devices available";
    }
    device_ = devices.at(0)._handle;
    sycl_device_ = FindSyclDeviceForPtiHandle(device_);
    if (!sycl_device_.has_value()) {
      GTEST_SKIP() << "PTI device " << device_ << " is not visible to SYCL";
    }
    ASSERT_EQ(PTI_SUCCESS, ptiMetricsScopeEnable(&handle_));
  }

  void TearDown() override {
    if (handle_ != nullptr) {
      EXPECT_EQ(PTI_SUCCESS, ptiMetricsScopeDisable(handle_));
    }
    GemmMetricsScopeFixtureTest::TearDown();
  }

  void Configure(size_t buffer_size) {
    ASSERT_EQ(PTI_SUCCESS, ptiMetricsScopeConfigure(handle_, PTI_METRICS_SCOPE_AUTO_KERNEL,
                                                    &device_, 1, metric_names_.data(),
                                                    static_cast<uint32_t>(metric_names_.size())));
    ASSERT_EQ(PTI_SUCCESS, ptiMetricsScopeSetCollectionBufferSize(handle_, buffer_size));
  }

  void Collect(unsigned kernels) {
    ASSERT_EQ(PTI_SUCCESS, ptiMetricsScopeStartCollection(handle_));
    RunGemm(32, kernels, &(*sycl_device_));
    ASSERT_EQ(PTI_SUCCESS, ptiMetricsScopeStopCollection(handle_));
  }

  void GetOnlyBuffer(void** buffer, pti_metrics_scope_collection_buffer_properties_t* props) {
    size_t buffer_count = 0;
    ASSERT_EQ(PTI_SUCCESS, ptiMetricsScopeGetCollectionBuffersCount(handle_, &buffer_count));
    ASSERT_EQ(buffer_count, 1u);
    size_t buffer_size = 0;
    ASSERT_EQ(PTI_SUCCESS, ptiMetricsScopeGetCollectionBuffer(handle_, 0, buffer, &buffer_size));
    props->_struct_size = sizeof(*props);
    ASSERT_EQ(PTI_SUCCESS, ptiMetricsScopeGetCollectionBufferProperties(handle_, *buffer, props));
  }

  // Calculates the only buffer with ptiMetricsScopeCalculateMetrics2
  void CalculateOnlyBuffer(size_t* records_count, size_t* lost_scopes,
                           std::vector<uint8_t>* metrics_buffer) {
    void* buffer = nullptr;
    pti_metrics_scope_collection_buffer_properties_t props;
    ASSERT_NO_FATAL_FAILURE(GetOnlyBuffer(&buffer, &props));
    size_t metrics_buffer_size = 0;
    ASSERT_EQ(PTI_SUCCESS, ptiMetricsScopeQueryMetricsBufferSize(
                               handle_, buffer, &metrics_buffer_size, records_count));
    metrics_buffer->resize(std::max<size_t>(metrics_buffer_size, 1));
    pti_result result =
        ptiMetricsScopeCalculateMetrics2(handle_, buffer, metrics_buffer->data(),
                                         metrics_buffer->size(), records_count, lost_scopes);
    ASSERT_TRUE(result == PTI_SUCCESS || result == PTI_WARN_METRICS_SCOPE_EMPTY_BUFFER)
        << ptiResultTypeToString(result);
  }

  void GetLostScopes(size_t* lost_scopes) {
    size_t records_count = 0;
    std::vector<uint8_t> metrics_buffer;
    ASSERT_NO_FATAL_FAILURE(CalculateOnlyBuffer(&records_count, lost_scopes, &metrics_buffer));
  }

  // Configures a large buffer and returns the size one record takes on this GPU
  void MeasureRecordSize(size_t* record_size) {
    ASSERT_NO_FATAL_FAILURE(Configure(kLargeBufferSize));
    ASSERT_NO_FATAL_FAILURE(Collect(1));
    void* buffer = nullptr;
    pti_metrics_scope_collection_buffer_properties_t props;
    ASSERT_NO_FATAL_FAILURE(GetOnlyBuffer(&buffer, &props));
    ASSERT_EQ(props._num_scopes, 1u);
    ASSERT_GT(props._buffer_size, 0u);
    *record_size = props._buffer_size;
  }

  // Configures a large buffer and returns a kernel count that overflows the 2048-byte minimum,
  // derived from the record size this GPU reports
  void KernelsOverflowingMinimumBuffer(unsigned* kernels, size_t* record_size) {
    ASSERT_NO_FATAL_FAILURE(MeasureRecordSize(record_size));
    // Guards the divide by zero
    if (*record_size == 0) {
      FAIL() << "Measured a zero record size";
    }
    *kernels = static_cast<unsigned>(kMinBufferSize / *record_size) + 2;
  }

  // Calculates the only buffer into metrics_buffer and returns its first record's kernel name
  void CalculateFirstKernelName(std::vector<uint8_t>* metrics_buffer, const char** kernel_name) {
    void* buffer = nullptr;
    pti_metrics_scope_collection_buffer_properties_t props;
    ASSERT_NO_FATAL_FAILURE(GetOnlyBuffer(&buffer, &props));
    size_t metrics_buffer_size = 0;
    size_t records_count = 0;
    ASSERT_EQ(PTI_SUCCESS, ptiMetricsScopeQueryMetricsBufferSize(
                               handle_, buffer, &metrics_buffer_size, &records_count));
    ASSERT_GT(records_count, 0u);
    metrics_buffer->resize(metrics_buffer_size);
    ASSERT_EQ(PTI_SUCCESS, ptiMetricsScopeCalculateMetrics(handle_, buffer, metrics_buffer->data(),
                                                           metrics_buffer->size(), &records_count));
    *kernel_name =
        reinterpret_cast<pti_metrics_scope_record_t*>(metrics_buffer->data())->_kernel_name;
    ASSERT_NE(*kernel_name, nullptr);
  }

  std::array<const char*, 2> metric_names_ = {"GpuTime", "GpuCoreClocks"};
  static constexpr size_t kLargeBufferSize = 8 * 1024 * 1024;
  static constexpr size_t kMinBufferSize = 2048;
  pti_scope_collection_handle_t handle_ = nullptr;
  pti_device_handle_t device_ = nullptr;
  std::optional<sycl::device> sycl_device_;
};

TEST_F(GemmMetricsScopeRingTest, Calculate2ReportsLostRecords) {
  constexpr unsigned kKernels = 20;
  ASSERT_NO_FATAL_FAILURE(Configure(0));  // clamped to the 2048-byte minimum
  ASSERT_NO_FATAL_FAILURE(Collect(kKernels));
  {
    SCOPED_TRACE("null lost_records is rejected");
    void* buffer = nullptr;
    pti_metrics_scope_collection_buffer_properties_t props;
    ASSERT_NO_FATAL_FAILURE(GetOnlyBuffer(&buffer, &props));
    uint8_t metrics_buffer[1];
    size_t records_count = 0;

    EXPECT_EQ(PTI_ERROR_BAD_ARGUMENT,
              ptiMetricsScopeCalculateMetrics2(handle_, buffer, metrics_buffer,
                                               sizeof(metrics_buffer), &records_count, nullptr));
  }
  {
    SCOPED_TRACE("lost records are reported");
    size_t records_count = 0;
    size_t lost_scopes = 0;
    std::vector<uint8_t> metrics_buffer;

    ASSERT_NO_FATAL_FAILURE(CalculateOnlyBuffer(&records_count, &lost_scopes, &metrics_buffer));
    EXPECT_GT(lost_scopes, 0u) << kKernels << " kernels in a " << kMinBufferSize
                               << " B buffer: kept " << records_count << ", lost " << lost_scopes;
    EXPECT_EQ(records_count + lost_scopes, kKernels);
  }
}

struct DeviceSelectionParam {
  const char* name;
  bool auto_detect;
};

void PrintTo(const DeviceSelectionParam& param, std::ostream* os) { *os << param.name; }

class GemmMetricsScopeRingDeviceSelectionTest
    : public GemmMetricsScopeRingTest,
      public ::testing::WithParamInterface<DeviceSelectionParam> {};

TEST_P(GemmMetricsScopeRingDeviceSelectionTest, BufferCreatedAtStartForEveryProfiledDevice) {
  const bool auto_detect = GetParam().auto_detect;
  pti_result result = ptiMetricsScopeConfigure(
      handle_, PTI_METRICS_SCOPE_AUTO_KERNEL, auto_detect ? nullptr : &device_, auto_detect ? 0 : 1,
      metric_names_.data(), static_cast<uint32_t>(metric_names_.size()));
  // TearDown disables handle_, so skip without the fixture helper that disables it too
  if (result == PTI_ERROR_METRICS_SCOPE_DEVICE_TYPE_NOT_UNIFORM) {
    GTEST_SKIP() << "Devices not uniform on this host";
  }
  ASSERT_EQ(PTI_SUCCESS, result);
  ASSERT_EQ(PTI_SUCCESS, ptiMetricsScopeSetCollectionBufferSize(handle_, kLargeBufferSize));
  ASSERT_NO_FATAL_FAILURE(Collect(0));
  std::vector<pti_device_handle_t> expected_devices;
  if (auto_detect) {
    for (const auto& device : devices) {
      expected_devices.push_back(device._handle);
    }
  } else {
    expected_devices.push_back(device_);
  }
  size_t buffer_count = 0;
  std::vector<pti_device_handle_t> buffer_devices;

  ASSERT_EQ(PTI_SUCCESS, ptiMetricsScopeGetCollectionBuffersCount(handle_, &buffer_count));
  EXPECT_EQ(buffer_count, expected_devices.size());
  for (size_t i = 0; i < buffer_count; ++i) {
    SCOPED_TRACE("buffer " + std::to_string(i));
    void* buffer = nullptr;
    size_t buffer_size = 0;
    ASSERT_EQ(PTI_SUCCESS, ptiMetricsScopeGetCollectionBuffer(handle_, i, &buffer, &buffer_size));
    pti_metrics_scope_collection_buffer_properties_t props;
    props._struct_size = sizeof(props);
    ASSERT_EQ(PTI_SUCCESS, ptiMetricsScopeGetCollectionBufferProperties(handle_, buffer, &props));
    buffer_devices.push_back(props._device_handle);
    EXPECT_EQ(props._num_scopes, 0u);
  }
  // Sorted, so a duplicate or missing device fails regardless of buffer order
  std::sort(expected_devices.begin(), expected_devices.end(), std::less<>());
  std::sort(buffer_devices.begin(), buffer_devices.end(), std::less<>());
  EXPECT_EQ(buffer_devices, expected_devices);
}

INSTANTIATE_TEST_SUITE_P(DeviceSelection, GemmMetricsScopeRingDeviceSelectionTest,
                         ::testing::Values(DeviceSelectionParam{"ExplicitDevice", false},
                                           DeviceSelectionParam{"AutoDetect", true}),
                         [](const ::testing::TestParamInfo<DeviceSelectionParam>& info) {
                           return std::string(info.param.name);
                         });

TEST_F(GemmMetricsScopeRingTest, CalculateEmptyBufferReturnsWarning) {
  ASSERT_NO_FATAL_FAILURE(Configure(kLargeBufferSize));
  ASSERT_NO_FATAL_FAILURE(Collect(0));
  void* buffer = nullptr;
  pti_metrics_scope_collection_buffer_properties_t props;
  ASSERT_NO_FATAL_FAILURE(GetOnlyBuffer(&buffer, &props));
  // Every step resets the outputs to non-zero, so a call that writes nothing fails
  {
    SCOPED_TRACE("Query reports 0 bytes");
    size_t metrics_buffer_size = 1;
    size_t records_count = 1;

    EXPECT_EQ(PTI_SUCCESS, ptiMetricsScopeQueryMetricsBufferSize(
                               handle_, buffer, &metrics_buffer_size, &records_count));
    EXPECT_EQ(metrics_buffer_size, 0u);
    EXPECT_EQ(records_count, 0u);
  }
  {
    SCOPED_TRACE("Calculate2 with a metrics buffer");
    uint8_t metrics_buffer[1];
    size_t records_count = 1;
    size_t lost_scopes = 1;

    EXPECT_EQ(
        PTI_WARN_METRICS_SCOPE_EMPTY_BUFFER,
        ptiMetricsScopeCalculateMetrics2(handle_, buffer, metrics_buffer, sizeof(metrics_buffer),
                                         &records_count, &lost_scopes));
    EXPECT_EQ(records_count, 0u);
    EXPECT_EQ(lost_scopes, 0u);
  }
  {
    SCOPED_TRACE("Calculate2 without a metrics buffer");
    size_t records_count = 1;
    size_t lost_scopes = 1;

    EXPECT_EQ(PTI_WARN_METRICS_SCOPE_EMPTY_BUFFER,
              ptiMetricsScopeCalculateMetrics2(handle_, buffer, nullptr, 0, &records_count,
                                               &lost_scopes));
    EXPECT_EQ(records_count, 0u);
    EXPECT_EQ(lost_scopes, 0u);
  }
  {
    SCOPED_TRACE("Calculate without a metrics buffer");
    size_t records_count = 1;

    EXPECT_EQ(PTI_WARN_METRICS_SCOPE_EMPTY_BUFFER,
              ptiMetricsScopeCalculateMetrics(handle_, buffer, nullptr, 0, &records_count));
    EXPECT_EQ(records_count, 0u);
  }
}

TEST_F(GemmMetricsScopeRingTest, BufferCallsRejectedDuringCollection) {
  ASSERT_NO_FATAL_FAILURE(Configure(kLargeBufferSize));
  ASSERT_NO_FATAL_FAILURE(Collect(1));
  void* buffer = nullptr;
  pti_metrics_scope_collection_buffer_properties_t props;
  ASSERT_NO_FATAL_FAILURE(GetOnlyBuffer(&buffer, &props));
  ASSERT_EQ(PTI_SUCCESS, ptiMetricsScopeStartCollection(handle_));
  void* active_buffer = nullptr;
  size_t buffer_size = 0;
  size_t metrics_buffer_size = 0;
  size_t records_count = 0;
  size_t lost_scopes = 0;
  uint8_t metrics_buffer[1];
  size_t buffer_count = 0;

  EXPECT_EQ(PTI_ERROR_METRICS_SCOPE_COLLECTION_NOT_STOPPED,
            ptiMetricsScopeGetCollectionBuffersCount(handle_, &buffer_count));
  EXPECT_EQ(PTI_ERROR_METRICS_SCOPE_COLLECTION_NOT_STOPPED,
            ptiMetricsScopeGetCollectionBuffer(handle_, 0, &active_buffer, &buffer_size));
  EXPECT_EQ(PTI_ERROR_METRICS_SCOPE_COLLECTION_NOT_STOPPED,
            ptiMetricsScopeGetCollectionBufferProperties(handle_, buffer, &props));
  EXPECT_EQ(
      PTI_ERROR_METRICS_SCOPE_COLLECTION_NOT_STOPPED,
      ptiMetricsScopeQueryMetricsBufferSize(handle_, buffer, &metrics_buffer_size, &records_count));
  EXPECT_EQ(PTI_ERROR_METRICS_SCOPE_COLLECTION_NOT_STOPPED,
            ptiMetricsScopeCalculateMetrics(handle_, buffer, metrics_buffer, sizeof(metrics_buffer),
                                            &records_count));
  EXPECT_EQ(PTI_ERROR_METRICS_SCOPE_COLLECTION_NOT_STOPPED,
            ptiMetricsScopeCalculateMetrics2(handle_, buffer, metrics_buffer,
                                             sizeof(metrics_buffer), &records_count, &lost_scopes));

  EXPECT_EQ(PTI_SUCCESS, ptiMetricsScopeStopCollection(handle_));
}

TEST_F(GemmMetricsScopeRingTest, DefaultAndLargeBufferSizes) {
  {
    // The default applies only while no size was ever set on the handle, so this step goes first
    SCOPED_TRACE("default buffer size keeps 20 scopes");
    constexpr unsigned kKernels = 20;
    ASSERT_EQ(PTI_SUCCESS, ptiMetricsScopeConfigure(handle_, PTI_METRICS_SCOPE_AUTO_KERNEL,
                                                    &device_, 1, metric_names_.data(),
                                                    static_cast<uint32_t>(metric_names_.size())));
    ASSERT_NO_FATAL_FAILURE(Collect(kKernels));
    void* buffer = nullptr;
    pti_metrics_scope_collection_buffer_properties_t props;
    ASSERT_NO_FATAL_FAILURE(GetOnlyBuffer(&buffer, &props));

    EXPECT_EQ(props._num_scopes, kKernels);
  }
  {
    SCOPED_TRACE("more than 10000 records in one buffer");
    constexpr unsigned kKernels = 10100;
    ASSERT_EQ(PTI_SUCCESS, ptiMetricsScopeSetCollectionBufferSize(handle_, 32 * 1024 * 1024));
    ASSERT_NO_FATAL_FAILURE(Collect(kKernels));
    void* buffer = nullptr;
    pti_metrics_scope_collection_buffer_properties_t props;
    ASSERT_NO_FATAL_FAILURE(GetOnlyBuffer(&buffer, &props));
    ASSERT_GT(props._num_scopes, 10000u);

    size_t metrics_buffer_size = 0;
    size_t records_count = 0;
    EXPECT_EQ(PTI_SUCCESS, ptiMetricsScopeQueryMetricsBufferSize(
                               handle_, buffer, &metrics_buffer_size, &records_count));
    EXPECT_EQ(records_count, props._num_scopes);
  }
}

TEST_F(GemmMetricsScopeRingTest, LostCountCoversLastCollectionOnly) {
  constexpr unsigned kKernels = 20;
  {
    SCOPED_TRACE("first collection overflows the minimum buffer");
    ASSERT_NO_FATAL_FAILURE(Configure(0));  // clamped to the 2048-byte minimum
    ASSERT_NO_FATAL_FAILURE(Collect(kKernels));
    // Properties, not Calculate, so the next Start runs over uncalculated records
    void* buffer = nullptr;
    pti_metrics_scope_collection_buffer_properties_t props;
    ASSERT_NO_FATAL_FAILURE(GetOnlyBuffer(&buffer, &props));

    EXPECT_LT(props._num_scopes, kKernels);
  }
  {
    SCOPED_TRACE("lost count covers the last collection only");
    ASSERT_NO_FATAL_FAILURE(Collect(kKernels));
    void* buffer = nullptr;
    pti_metrics_scope_collection_buffer_properties_t props;
    ASSERT_NO_FATAL_FAILURE(GetOnlyBuffer(&buffer, &props));
    size_t lost_scopes = 0;
    ASSERT_NO_FATAL_FAILURE(GetLostScopes(&lost_scopes));

    EXPECT_EQ(props._num_scopes + lost_scopes, kKernels);
  }
  {
    SCOPED_TRACE("a discarded collection is not counted as lost");
    ASSERT_EQ(PTI_SUCCESS, ptiMetricsScopeSetCollectionBufferSize(handle_, kLargeBufferSize));
    ASSERT_NO_FATAL_FAILURE(Collect(3));
    ASSERT_NO_FATAL_FAILURE(Collect(2));
    size_t lost_scopes = 0xC0FFEE;
    ASSERT_NO_FATAL_FAILURE(GetLostScopes(&lost_scopes));

    EXPECT_EQ(lost_scopes, 0u);
  }
  {
    SCOPED_TRACE("lost count is 0 after reconfigure and a new collection");
    ASSERT_EQ(PTI_SUCCESS, ptiMetricsScopeSetCollectionBufferSize(handle_, 0));
    ASSERT_NO_FATAL_FAILURE(Collect(kKernels));
    size_t lost_scopes = 0;
    ASSERT_NO_FATAL_FAILURE(GetLostScopes(&lost_scopes));
    ASSERT_GT(lost_scopes, 0u);

    ASSERT_NO_FATAL_FAILURE(Configure(kLargeBufferSize));
    ASSERT_NO_FATAL_FAILURE(Collect(1));
    ASSERT_NO_FATAL_FAILURE(GetLostScopes(&lost_scopes));

    EXPECT_EQ(lost_scopes, 0u);
  }
}

TEST_F(GemmMetricsScopeRingTest, SetBufferSizeAppliesAtNextStart) {
  unsigned kernels = 0;
  size_t record_size = 0;
  // Leaves a 1-record collection in a large buffer
  ASSERT_NO_FATAL_FAILURE(KernelsOverflowingMinimumBuffer(&kernels, &record_size));
  {
    SCOPED_TRACE("Start clears the previous collection");
    ASSERT_NO_FATAL_FAILURE(Collect(kernels));
    void* buffer = nullptr;
    pti_metrics_scope_collection_buffer_properties_t props;
    ASSERT_NO_FATAL_FAILURE(GetOnlyBuffer(&buffer, &props));

    EXPECT_EQ(props._num_scopes, kernels);
  }
  {
    SCOPED_TRACE("a new size keeps the stopped collection");
    ASSERT_EQ(PTI_SUCCESS, ptiMetricsScopeSetCollectionBufferSize(handle_, 0));
    void* buffer = nullptr;
    pti_metrics_scope_collection_buffer_properties_t props;
    ASSERT_NO_FATAL_FAILURE(GetOnlyBuffer(&buffer, &props));

    EXPECT_EQ(props._num_scopes, kernels);
  }
  {
    SCOPED_TRACE("the new size applies at the next Start");
    ASSERT_NO_FATAL_FAILURE(Collect(kernels));
    void* buffer = nullptr;
    pti_metrics_scope_collection_buffer_properties_t props;
    ASSERT_NO_FATAL_FAILURE(GetOnlyBuffer(&buffer, &props));

    EXPECT_LT(props._num_scopes, kernels)
        << "record size " << record_size << " B, buffer " << kMinBufferSize << " B, " << kernels
        << " kernels, " << props._num_scopes << " kept";
  }
}

TEST_F(GemmMetricsScopeRingTest, StaleBufferHandleRejected) {
  ASSERT_NO_FATAL_FAILURE(Configure(kLargeBufferSize));
  ASSERT_NO_FATAL_FAILURE(Collect(1));
  void* first_collection_buffer = nullptr;
  pti_metrics_scope_collection_buffer_properties_t props;
  ASSERT_NO_FATAL_FAILURE(GetOnlyBuffer(&first_collection_buffer, &props));
  ASSERT_NO_FATAL_FAILURE(Collect(1));
  size_t metrics_buffer_size = 0;
  size_t records_count = 0;

  EXPECT_EQ(PTI_ERROR_BAD_ARGUMENT,
            ptiMetricsScopeQueryMetricsBufferSize(handle_, first_collection_buffer,
                                                  &metrics_buffer_size, &records_count));
}

TEST_F(GemmMetricsScopeRingTest, OneBufferPerDeviceMultiThreaded) {
  ASSERT_NO_FATAL_FAILURE(Configure(kLargeBufferSize));
  ASSERT_EQ(PTI_SUCCESS, ptiMetricsScopeStartCollection(handle_));
  RunGemmThreadsPerDevice(4, 5, {device_});
  ASSERT_EQ(PTI_SUCCESS, ptiMetricsScopeStopCollection(handle_));

  size_t buffer_count = 0;
  ASSERT_EQ(PTI_SUCCESS, ptiMetricsScopeGetCollectionBuffersCount(handle_, &buffer_count));
  EXPECT_EQ(buffer_count, 1u);
}

TEST_F(GemmMetricsScopeRingTest, QueryEstimateSizes) {
  ASSERT_NO_FATAL_FAILURE(Configure(kLargeBufferSize));
  {
    SCOPED_TRACE("estimate doubles from 10000 to 20000 scopes");
    size_t size_10000 = 0;
    size_t size_20000 = 0;

    EXPECT_EQ(PTI_SUCCESS, ptiMetricsScopeQueryCollectionBufferSize(handle_, 10000, &size_10000));
    EXPECT_EQ(PTI_SUCCESS, ptiMetricsScopeQueryCollectionBufferSize(handle_, 20000, &size_20000));
    EXPECT_GT(size_10000, kMinBufferSize);
    EXPECT_EQ(size_20000, 2 * size_10000);
  }
  {
    SCOPED_TRACE("estimate capped at the 1 GB maximum");
    constexpr size_t kMaxBufferSize = 1024 * 1024 * 1024;
    size_t estimated_size = 0;

    EXPECT_EQ(PTI_SUCCESS,
              ptiMetricsScopeQueryCollectionBufferSize(handle_, SIZE_MAX, &estimated_size));
    EXPECT_EQ(estimated_size, kMaxBufferSize);
  }
  {
    SCOPED_TRACE("estimate for 10 scopes keeps 10 kernels");
    constexpr unsigned kKernels = 10;
    size_t estimated_size = 0;
    ASSERT_EQ(PTI_SUCCESS,
              ptiMetricsScopeQueryCollectionBufferSize(handle_, kKernels, &estimated_size));
    ASSERT_EQ(PTI_SUCCESS, ptiMetricsScopeSetCollectionBufferSize(handle_, estimated_size));
    ASSERT_NO_FATAL_FAILURE(Collect(kKernels));
    void* buffer = nullptr;
    pti_metrics_scope_collection_buffer_properties_t props;
    ASSERT_NO_FATAL_FAILURE(GetOnlyBuffer(&buffer, &props));

    size_t lost_scopes = 0;
    ASSERT_NO_FATAL_FAILURE(GetLostScopes(&lost_scopes));
    const size_t record_size = (props._num_scopes > 0) ? props._buffer_size / props._num_scopes : 0;

    EXPECT_EQ(props._num_scopes + lost_scopes, kKernels);
    // Fails where a raw record is larger than the 960-byte estimate
    EXPECT_EQ(props._num_scopes, kKernels) << "record size " << record_size << " B, estimate "
                                           << estimated_size / kKernels << " B per scope";
    EXPECT_EQ(lost_scopes, 0u);
  }
}

TEST_F(GemmMetricsScopeRingTest, QueryBufferSizeBadArguments) {
  {
    // Must run before any Configure: afterwards the call fails on the unknown handle instead
    SCOPED_TRACE("QueryMetricsBufferSize before Configure");
    int not_a_buffer = 0;
    size_t metrics_buffer_size = 0;
    size_t records_count = 0;

    EXPECT_EQ(PTI_ERROR_BAD_ARGUMENT,
              ptiMetricsScopeQueryMetricsBufferSize(handle_, &not_a_buffer, &metrics_buffer_size,
                                                    &records_count));
  }
  {
    SCOPED_TRACE("QueryCollectionBufferSize with a null output");
    ASSERT_NO_FATAL_FAILURE(Configure(kLargeBufferSize));

    EXPECT_EQ(PTI_ERROR_BAD_ARGUMENT,
              ptiMetricsScopeQueryCollectionBufferSize(handle_, 10, nullptr));
  }
}

TEST_F(GemmMetricsScopeRingTest, CalculatePartialBufferStaysInBounds) {
  ASSERT_NO_FATAL_FAILURE(Configure(kLargeBufferSize));
  ASSERT_NO_FATAL_FAILURE(Collect(3));
  void* buffer = nullptr;
  pti_metrics_scope_collection_buffer_properties_t props;
  ASSERT_NO_FATAL_FAILURE(GetOnlyBuffer(&buffer, &props));
  size_t full_size = 0;
  size_t records_count = 0;
  ASSERT_EQ(PTI_SUCCESS,
            ptiMetricsScopeQueryMetricsBufferSize(handle_, buffer, &full_size, &records_count));
  ASSERT_EQ(records_count, 3u);
  std::vector<uint8_t> full(full_size);
  ASSERT_EQ(PTI_SUCCESS, ptiMetricsScopeCalculateMetrics(handle_, buffer, full.data(), full.size(),
                                                         &records_count));
  const size_t values_size = metric_names_.size() * sizeof(pti_value_t);
  const auto* full_first = reinterpret_cast<pti_metrics_scope_record_t*>(full.data());
  const std::vector<uint8_t> expected_values(
      reinterpret_cast<const uint8_t*>(full_first->_metrics_values),
      reinterpret_cast<const uint8_t*>(full_first->_metrics_values) + values_size);

  // TOO_SMALL returns before any record is marked calculated, so the steps share this collection
  {
    SCOPED_TRACE("buffer of 0 bytes");
    uint8_t metrics_buffer[1];
    size_t too_small_count = 1;

    EXPECT_EQ(
        PTI_ERROR_METRICS_SCOPE_COLLECTION_BUFFER_TOO_SMALL,
        ptiMetricsScopeCalculateMetrics(handle_, buffer, metrics_buffer, 0, &too_small_count));
    EXPECT_EQ(too_small_count, 0u);
  }
  {
    SCOPED_TRACE("buffer one byte short of a record");
    std::vector<uint8_t> short_buffer(full_size / 3 - 1);
    size_t too_small_count = 1;

    EXPECT_EQ(PTI_ERROR_METRICS_SCOPE_COLLECTION_BUFFER_TOO_SMALL,
              ptiMetricsScopeCalculateMetrics(handle_, buffer, short_buffer.data(),
                                              short_buffer.size(), &too_small_count));
    EXPECT_EQ(too_small_count, 0u);
  }

  // Exactly one record's share, so writing a second record would overrun the vector
  std::vector<uint8_t> partial(full_size / 3);
  EXPECT_EQ(PTI_WARN_METRICS_SCOPE_PARTIAL_BUFFER,
            ptiMetricsScopeCalculateMetrics(handle_, buffer, partial.data(), partial.size(),
                                            &records_count));

  ASSERT_EQ(records_count, 1u);
  const auto* partial_first = reinterpret_cast<pti_metrics_scope_record_t*>(partial.data());
  EXPECT_EQ(partial_first->_kernel_id, full_first->_kernel_id);
  EXPECT_EQ(0, std::memcmp(partial_first->_metrics_values, expected_values.data(), values_size));
}

TEST_F(GemmMetricsScopeRingTest, FullBufferKeepsNewestRecords) {
  constexpr unsigned kOldKernels = 40;
  constexpr unsigned kNewKernels = 20;
  constexpr size_t kRecordsToKeep = 5;
  size_t record_size = 0;
  ASSERT_NO_FATAL_FAILURE(MeasureRecordSize(&record_size));
  ASSERT_EQ(PTI_SUCCESS,
            ptiMetricsScopeSetCollectionBufferSize(handle_, kRecordsToKeep * record_size));
  sycl::queue queue(*sycl_device_, sycl::property::queue::in_order());

  ASSERT_EQ(PTI_SUCCESS, ptiMetricsScopeStartCollection(handle_));
  RunNamedKernels<RingOldKernel>(queue, kOldKernels);
  RunNamedKernels<RingNewKernel>(queue, kNewKernels);
  ASSERT_EQ(PTI_SUCCESS, ptiMetricsScopeStopCollection(handle_));
  size_t records_count = 0;
  size_t lost_scopes = 0;
  std::vector<uint8_t> metrics_buffer;
  ASSERT_NO_FATAL_FAILURE(CalculateOnlyBuffer(&records_count, &lost_scopes, &metrics_buffer));

  EXPECT_EQ(records_count + lost_scopes, kOldKernels + kNewKernels)
      << "record size " << record_size << " B: kept " << records_count << ", lost " << lost_scopes;
  ASSERT_GT(records_count, 0u);
  ASSERT_LE(records_count, kNewKernels) << "record size " << record_size << " B";
  const auto* records = reinterpret_cast<pti_metrics_scope_record_t*>(metrics_buffer.data());
  for (size_t i = 0; i < records_count; ++i) {
    ASSERT_NE(records[i]._kernel_name, nullptr);
    EXPECT_NE(std::strstr(records[i]._kernel_name, "RingNewKernel"), nullptr)
        << "record " << i << " is " << records[i]._kernel_name;
    if (i > 0) {
      EXPECT_GT(records[i]._kernel_id, records[i - 1]._kernel_id) << "record " << i;
    }
  }
}

TEST_F(GemmMetricsScopeRingTest, KernelNameSurvivesLaterCollectionAndReconfigure) {
  // The next Start discards this collection's records
  ASSERT_NO_FATAL_FAILURE(Configure(0));
  ASSERT_NO_FATAL_FAILURE(Collect(1));
  std::vector<uint8_t> metrics_buffer;
  const char* kernel_name = nullptr;
  ASSERT_NO_FATAL_FAILURE(CalculateFirstKernelName(&metrics_buffer, &kernel_name));
  const std::string expected_name = kernel_name;
  {
    SCOPED_TRACE("after a later collection");
    ASSERT_NO_FATAL_FAILURE(Collect(3));

    EXPECT_STREQ(kernel_name, expected_name.c_str());
  }
  {
    // Configure rebuilds the collection buffers
    SCOPED_TRACE("after reconfigure");
    ASSERT_NO_FATAL_FAILURE(Configure(kLargeBufferSize));

    EXPECT_STREQ(kernel_name, expected_name.c_str());
  }
}
