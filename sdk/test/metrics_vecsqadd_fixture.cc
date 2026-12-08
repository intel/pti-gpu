//==============================================================
// Copyright © Intel Corporation
// SPDX-License-Identifier: MIT
// =============================================================
// Based on Vector Add example from OneAPI samples
//==============================================================

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <map>
#include <new>
#include <optional>
#include <sstream>
#include <string>
#include <sycl/ext/oneapi/backend/level_zero.hpp>
#include <sycl/sycl.hpp>
#include <thread>
#include <utility>
#include <vector>

#include "metrics/metrics_time_sync.h"
#include "metrics_utils.h"
#include "pti/pti_metrics.h"
#include "pti/pti_view.h"
#include "samples_utils.h"
#include "utils.h"
#include "utils/test_helpers.h"

namespace {

enum class TestType {
  kRunAll = 0,
};

constexpr size_t kVectorSize = 5000;

std::vector<pti_device_properties_t> devices;
std::vector<pti_metrics_group_properties_t> metric_groups;

//************************************
// Vector square in SYCL on device: modifies each input vector
//************************************
template <typename T>
void VecSq(sycl::queue &q, const std::vector<T> &a_vector, const std::vector<T> &b_vector) {
  sycl::range<1> num_items{a_vector.size()};
  sycl::buffer a_buf(a_vector);
  sycl::buffer b_buf(b_vector);

  q.submit([&](sycl::handler &h) {
    sycl::accessor a(a_buf, h, sycl::read_write);
    sycl::accessor b(b_buf, h, sycl::read_write);
    h.parallel_for(num_items, [=](auto i) {
      a[i] = a[i] * a[i];
      b[i] = b[i] * b[i];
    });
  });
  q.wait();
}

template <typename T>
void VecPassThroughToVecSq(sycl::queue &q, const std::vector<T> &a_vector,
                           const std::vector<T> &b_vector) {
  // This external id(21) is ignored due to overriding push in the VecSq call it precedes.
  VecSq(q, a_vector, b_vector);
}

//************************************
// Vector add in SYCL on device: returns sum in 4th parameter "sq_add".
//************************************
template <typename T>
void VecAdd(sycl::queue &q, const std::vector<T> &a_vector, const std::vector<T> &b_vector,
            std::vector<T> &sq_add) {
  sycl::range<1> num_items{a_vector.size()};
  sycl::buffer a_buf(a_vector);
  sycl::buffer b_buf(b_vector);
  sycl::buffer sum_buf(sq_add.data(), num_items);

  q.submit([&](sycl::handler &h) {
    sycl::accessor a(a_buf, h, sycl::read_only);
    sycl::accessor b(b_buf, h, sycl::read_only);
    sycl::accessor sum(sum_buf, h, sycl::write_only, sycl::no_init);
    h.parallel_for(num_items, [=](auto i) { sum[i] = a[i] + b[i]; });
  });
  q.wait();
}

template <typename T>
void PrintResults(const std::vector<T> &sq_add, int n) {
  double sum = 0;
  for (int i = 0; i < n; i++) sum += sq_add[i];
  printf("final result: %f\n", sum / n);
}

template <typename T>
void RunExternalTest(sycl::queue &q, const std::vector<T> &a, const std::vector<T> &b,
                     const std::vector<T> &c, const std::vector<T> &d, std::vector<T> &sq_add,
                     std::vector<T> &sq_add2) {
  VecPassThroughToVecSq(q, a, b);
  VecAdd(q, a, b, sq_add);
  PrintResults(sq_add, kVectorSize);

  VecAdd(q, a, b, sq_add);
  PrintResults(sq_add, kVectorSize);

  VecAdd(q, c, d, sq_add2);
  PrintResults(sq_add2, 2 * kVectorSize);
}

template <typename T>
void VecSqAddRouter(sycl::queue &sycl_queue, TestType a_test_type) {
  std::vector<T> a(kVectorSize);
  std::vector<T> b(kVectorSize);
  std::vector<T> c(2 * kVectorSize);
  std::vector<T> d(2 * kVectorSize);
  std::vector<T> sq_add(kVectorSize);
  std::vector<T> sq_add2(2 * kVectorSize);

  for (size_t i = 0; i < kVectorSize; i++) {
    a[i] = std::sin(i);
    b[i] = std::cos(i);
    c[2 * i] = std::sin(i) * std::sin(i);
    c[2 * i + 1] = std::sin(i);
    d[2 * i] = std::cos(i) * std::cos(i);
    d[2 * i + 1] = std::cos(i);
  }

  if (a_test_type == TestType::kRunAll) {
    RunExternalTest(sycl_queue, a, b, c, d, sq_add, sq_add2);
  }
}

void RunVecsqadd(TestType a_test_type, const sycl::device &device) {
  sycl::property_list prop{sycl::property::queue::in_order()};
  sycl::queue q(device, prop);

  if (q.get_device().has(sycl::aspect::fp64)) {
    VecSqAddRouter<double>(q, a_test_type);
  } else {
    VecSqAddRouter<float>(q, a_test_type);
  }
}

void RunVecsqadd(TestType a_test_type) {
  RunVecsqadd(a_test_type, sycl::device(sycl::gpu_selector_v));
}

// The SYCL device of a metrics device
std::optional<sycl::device> FindSyclDevice(pti_device_handle_t device_handle) {
  for (const auto &properties : devices) {
    if (properties._handle != device_handle) {
      continue;
    }
    for (const auto &device : sycl::device::get_devices(sycl::info::device_type::gpu)) {
      if (device.get_backend() == sycl::backend::ext_oneapi_level_zero &&
          device.has(sycl::aspect::ext_intel_device_info_uuid)) {
        const auto uuid = device.get_info<sycl::ext::intel::info::device::uuid>();
        if (std::equal(uuid.begin(), uuid.end(), properties._uuid)) {
          return device;
        }
      }
    }
  }
  return std::nullopt;
}

}  // namespace

class VecsqaddMetricsFixtureTest : public ::testing::Test {
 protected:
  void SetUp() override {
    if (utils::GetEnv("ZET_ENABLE_METRICS") != "1") {
      pti_result status = ptiMetricsEnable(nullptr);
      if (status == PTI_ERROR_METRICS_RUNTIME_ENABLE_UNSUPPORTED ||
          status == PTI_ERROR_NOT_IMPLEMENTED) {
        GTEST_SKIP() << "zetDeviceEnableMetricsExp not supported by driver, skipping test";
      }
      ASSERT_EQ(status, PTI_SUCCESS) << "Failed to enable metrics, error: " << status;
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
      // just get groups for the first device
      uint32_t group_count = 0;
      uint32_t device_idx = 0;
      result = ptiMetricsGetMetricGroups(devices[device_idx]._handle, nullptr, &group_count);
      if (result != PTI_SUCCESS) {
        std::cout << "Failed to get metric group count" << std::endl;
      }

      metric_groups.resize(group_count);
      result = ptiMetricsGetMetricGroups(devices[device_idx]._handle, metric_groups.data(),
                                         &group_count);
      if (result != PTI_SUCCESS) {
        std::cout << "Failed to get metric groups" << std::endl;
      }
    }

    // Initialize metrics utils instance
    if (!metrics_utils::MetricsProfiler::MetricsProfilerInstance().InitializeMetricsCollection()) {
      std::cout << "Failed to get initialize metrics collection" << std::endl;
    }

    // Configure collection
    std::string group_name = "ComputeBasic";
    pti_metrics_group_type group_type = PTI_METRIC_GROUP_TYPE_TIME_BASED;
    bool log_data = true;
    std::string filename = group_name + "MetricsFixtureTest_LIB.json";

    // test configure metric groups
    if (!metrics_utils::MetricsProfiler::MetricsProfilerInstance().ConfigureMetricGroups(
            group_name, group_type, log_data, std::move(filename))) {
      std::cout << "Failed to configure metrics collection" << std::endl;
    }
  }

  void TearDown() override {
    // Stop any running collection for all devices before disabling metrics
    for (const auto &device : devices) {
      ptiMetricsStopCollection(device._handle);  // Ignore errors - may already be stopped
    }
    ptiMetricsDisable(nullptr);
    devices.clear();
    metric_groups.clear();
  }
};

TEST_F(VecsqaddMetricsFixtureTest, GetDevices) {
  uint32_t device_count = 0;
  EXPECT_EQ(ptiMetricsGetDevices(nullptr, &device_count), PTI_SUCCESS);
  EXPECT_NE(device_count, static_cast<uint32_t>(0));

  devices.resize(device_count);
  EXPECT_EQ(ptiMetricsGetDevices(devices.data(), &device_count), PTI_SUCCESS);
  EXPECT_NE(devices.empty(), true);
}

TEST_F(VecsqaddMetricsFixtureTest, GetMetricGroups) {
  for (size_t i = 0; i < devices.size(); i++) {
    uint32_t group_count = 0;
    EXPECT_EQ(ptiMetricsGetMetricGroups(devices[i]._handle, nullptr, &group_count), PTI_SUCCESS);
    EXPECT_NE(group_count, static_cast<uint32_t>(0));

    metric_groups.resize(group_count);
    EXPECT_EQ(ptiMetricsGetMetricGroups(devices[i]._handle, metric_groups.data(), &group_count),
              PTI_SUCCESS);
    EXPECT_NE(metric_groups.empty(), true);
  }
}

TEST_F(VecsqaddMetricsFixtureTest, GetMetricGroupsNullDeviceHandle) {
  uint32_t group_count = 0;
  EXPECT_EQ(ptiMetricsGetMetricGroups(nullptr, nullptr, &group_count), PTI_ERROR_BAD_ARGUMENT);
}

TEST_F(VecsqaddMetricsFixtureTest, GetMetricGroupsInvalidDeviceHandle) {
  uint32_t group_count = 0;
  pti_device_handle_t device_handle =
      metric_groups.size() > 0 ? metric_groups[0]._handle
                               : reinterpret_cast<pti_device_handle_t>(
                                     0xDEADBEEF);  // set to a metric group handle instead of device
                                                   // handle of random value
  EXPECT_EQ(ptiMetricsGetMetricGroups(device_handle, nullptr, &group_count),
            PTI_ERROR_BAD_ARGUMENT);
}

TEST_F(VecsqaddMetricsFixtureTest, GetMetrics) {
  for (size_t i = 0; i < devices.size(); i++) {
    for (size_t j = 0; j < metric_groups.size(); j++) {
      uint32_t metric_count = metric_groups[j]._metric_count;
      EXPECT_NE(metric_count, static_cast<uint32_t>(0));

      std::vector<pti_metric_properties_t> metric_properties(metric_count);
      metric_groups[j]._metric_properties = metric_properties.data();

      EXPECT_EQ(ptiMetricsGetMetricsProperties(metric_groups[j]._handle,
                                               metric_groups[j]._metric_properties),
                PTI_SUCCESS);
      EXPECT_NE(metric_groups[j]._metric_properties, nullptr);
    }
  }
}

TEST_F(VecsqaddMetricsFixtureTest, GetMetricsNullMetricGroupHandle) {
  for (size_t i = 0; i < devices.size(); i++) {
    for (size_t j = 0; j < metric_groups.size(); j++) {
      uint32_t metric_count = metric_groups[j]._metric_count;
      EXPECT_NE(metric_count, static_cast<uint32_t>(0));

      std::vector<pti_metric_properties_t> metric_properties(metric_count);
      metric_groups[j]._metric_properties = metric_properties.data();

      EXPECT_EQ(ptiMetricsGetMetricsProperties(nullptr, metric_groups[j]._metric_properties),
                PTI_ERROR_BAD_ARGUMENT);
    }
  }
}

TEST_F(VecsqaddMetricsFixtureTest, GetMetricsInvalidMetricGroupHandle) {
  // test the first device and the first metric group in that device
  uint32_t device_idx = 0;
  uint32_t metric_group_idx = 0;
  if (devices.size() > 0) {
    if (metric_groups.size() > 0) {
      uint32_t metric_count = metric_groups[metric_group_idx]._metric_count;
      EXPECT_NE(metric_count, static_cast<uint32_t>(0));

      std::vector<pti_metric_properties_t> metric_properties(metric_count);
      metric_groups[metric_group_idx]._metric_properties = metric_properties.data();

      // user device handle instead of metric group handle
      EXPECT_EQ(ptiMetricsGetMetricsProperties(devices[device_idx]._handle,
                                               metric_groups[metric_group_idx]._metric_properties),
                PTI_ERROR_BAD_ARGUMENT);
      EXPECT_NE(metric_groups[metric_group_idx]._metric_properties, nullptr);
    }
  }
}

TEST_F(VecsqaddMetricsFixtureTest, ConfigureNullMetricGroupCollectionParameters) {
  pti_device_handle_t device_handle = devices.size() > 0 ? devices[0]._handle : nullptr;

  // test null metric groups collection parameters
  EXPECT_EQ(ptiMetricsConfigureCollection(device_handle, nullptr, 1), PTI_ERROR_BAD_ARGUMENT);
}

TEST_F(VecsqaddMetricsFixtureTest, ConfigureEmptyMetricGroup) {
  pti_device_handle_t device_handle = devices.size() > 0 ? devices[0]._handle : nullptr;

  // test empty metric groups collection parameters
  std::vector<pti_metrics_group_collection_params_t> config_collection_params_buffer;
  EXPECT_EQ(ptiMetricsConfigureCollection(device_handle, config_collection_params_buffer.data(), 1),
            PTI_ERROR_BAD_ARGUMENT);
}

TEST_F(VecsqaddMetricsFixtureTest, ConfigurNullMetricGroupHandle) {
  pti_device_handle_t device_handle = devices.size() > 0 ? devices[0]._handle : nullptr;

  // test null metric group handle
  pti_metrics_group_collection_params_t config_collection_params{};
  config_collection_params._struct_size = sizeof(pti_metrics_group_collection_params_t);
  config_collection_params._group_handle = nullptr;
  config_collection_params._sampling_interval = 100000;  // ns
  std::vector<pti_metrics_group_collection_params_t> config_collection_params_buffer = {
      config_collection_params};
  EXPECT_EQ(ptiMetricsConfigureCollection(device_handle, config_collection_params_buffer.data(), 1),
            PTI_ERROR_BAD_ARGUMENT);
}

TEST_F(VecsqaddMetricsFixtureTest, ConfigureInvalidMetricGroupHandle) {
  pti_device_handle_t device_handle = devices.size() > 0 ? devices[0]._handle : nullptr;

  // test invalid metric group handle
  pti_metrics_group_collection_params_t config_collection_params{};
  config_collection_params._struct_size = sizeof(pti_metrics_group_collection_params_t);
  config_collection_params._group_handle = device_handle;  // use the device handle;
  config_collection_params._sampling_interval = 100000;    // ns
  std::vector<pti_metrics_group_collection_params_t> config_collection_params_buffer = {
      config_collection_params};
  EXPECT_EQ(ptiMetricsConfigureCollection(device_handle, config_collection_params_buffer.data(), 1),
            PTI_ERROR_BAD_ARGUMENT);
}

TEST_F(VecsqaddMetricsFixtureTest, Configure0MetricGroups) {
  pti_device_handle_t device_handle = devices.size() > 0 ? devices[0]._handle : nullptr;
  pti_metrics_group_handle_t metric_group_handle =
      metric_groups.size() > 0 ? metric_groups[0]._handle : nullptr;

  // test 0 metric groups
  pti_metrics_group_collection_params_t config_collection_params{};
  config_collection_params._struct_size = sizeof(pti_metrics_group_collection_params_t);
  config_collection_params._group_handle = metric_group_handle;  // valid metric group
  config_collection_params._sampling_interval = 100000;          // ns
  std::vector<pti_metrics_group_collection_params_t> config_collection_params_buffer = {
      config_collection_params};
  EXPECT_EQ(ptiMetricsConfigureCollection(device_handle, config_collection_params_buffer.data(), 0),
            PTI_ERROR_BAD_ARGUMENT);
}

TEST_F(VecsqaddMetricsFixtureTest, Configure2MetricGroups) {
  pti_device_handle_t device_handle = devices.size() > 0 ? devices[0]._handle : nullptr;
  pti_metrics_group_handle_t metric_group_handle =
      metric_groups.size() > 0 ? metric_groups[0]._handle : nullptr;

  // test more than 1 metric groups
  pti_metrics_group_collection_params_t config_collection_params{};
  config_collection_params._struct_size = sizeof(pti_metrics_group_collection_params_t);
  config_collection_params._group_handle = metric_group_handle;  // valid metric group
  config_collection_params._sampling_interval = 100000;          // ns

  // Add first one
  std::vector<pti_metrics_group_collection_params_t> config_collection_params_buffer = {
      config_collection_params};

  // Add second one
  pti_metrics_group_handle_t metric_group_handle_2 =
      metric_groups.size() > 1 ? metric_groups[1]._handle : nullptr;
  config_collection_params._group_handle = metric_group_handle_2;  // valid metric group 2
  config_collection_params_buffer.push_back(config_collection_params);

  // Test 2 metric groups collection parameters in the buffer
  EXPECT_EQ(ptiMetricsConfigureCollection(device_handle, config_collection_params_buffer.data(), 2),
            PTI_ERROR_NOT_IMPLEMENTED);
}

TEST_F(VecsqaddMetricsFixtureTest, InitializeMetricsCollection) {
  EXPECT_EQ(metrics_utils::MetricsProfiler::MetricsProfilerInstance().InitializeMetricsCollection(),
            true);
}

TEST_F(VecsqaddMetricsFixtureTest, ConfigureGoodMetricGroup) {
  std::string group_name = "ComputeBasic";
  pti_metrics_group_type group_type = PTI_METRIC_GROUP_TYPE_TIME_BASED;
  bool log_data = true;
  std::string filename = group_name + "MetricsFixtureTest_LIB.json";

  // test configure metric groups
  EXPECT_EQ(metrics_utils::MetricsProfiler::MetricsProfilerInstance().ConfigureMetricGroups(
                group_name, group_type, log_data, filename),
            true);

  // test multiple configure metric groups calls
  EXPECT_EQ(metrics_utils::MetricsProfiler::MetricsProfilerInstance().ConfigureMetricGroups(
                group_name, group_type, log_data, std::move(filename)),
            true);
}

TEST_F(VecsqaddMetricsFixtureTest, ConfigureAlreadyConfiguredMetricGroup) {
  std::string group_name = "ComputeBasic";
  pti_metrics_group_type group_type = PTI_METRIC_GROUP_TYPE_TIME_BASED;
  bool log_data = true;
  std::string filename = group_name + "MetricsFixtureTest_LIB.json";

  // test multiple configure metric groups calls
  EXPECT_EQ(metrics_utils::MetricsProfiler::MetricsProfilerInstance().ConfigureMetricGroups(
                group_name, group_type, log_data, std::move(filename)),
            true);
}

TEST_F(VecsqaddMetricsFixtureTest, StartCollectionAndStop) {
  pti_device_handle_t device =
      metrics_utils::MetricsProfiler::MetricsProfilerInstance().GetConfiguredDeviceHandle();
  // start collection
  EXPECT_EQ(ptiMetricsStartCollection(device), PTI_SUCCESS);

  // stop collection
  EXPECT_EQ(ptiMetricsStopCollection(device), PTI_SUCCESS);
}

TEST_F(VecsqaddMetricsFixtureTest, StartCollectionNullDevice) {
  // start collection with null device
  EXPECT_EQ(ptiMetricsStartCollection(nullptr), PTI_ERROR_BAD_ARGUMENT);
}

TEST_F(VecsqaddMetricsFixtureTest, StartCollectionInvalidDevice) {
  // use metric group handle instead of device handle
  pti_device_handle_t device = static_cast<pti_device_handle_t>(
      metrics_utils::MetricsProfiler::MetricsProfilerInstance().GetConfiguredMetricGroupHandle());

  // start collection with invalid device
  EXPECT_EQ(ptiMetricsStartCollection(device), PTI_ERROR_BAD_ARGUMENT);
}

TEST_F(VecsqaddMetricsFixtureTest, StartAlreadyStartedCollection) {
  pti_device_handle_t device =
      metrics_utils::MetricsProfiler::MetricsProfilerInstance().GetConfiguredDeviceHandle();
  // start collection
  EXPECT_EQ(ptiMetricsStartCollection(device), PTI_SUCCESS);

  // test start already started collection
  EXPECT_EQ(ptiMetricsStartCollection(device), PTI_ERROR_METRICS_COLLECTION_ALREADY_ENABLED);

  // stop collection
  EXPECT_EQ(ptiMetricsStopCollection(device), PTI_SUCCESS);
}

TEST_F(VecsqaddMetricsFixtureTest, StartPausedAlreadyStartedCollection) {
  pti_device_handle_t device =
      metrics_utils::MetricsProfiler::MetricsProfilerInstance().GetConfiguredDeviceHandle();
  // start collection
  EXPECT_EQ(ptiMetricsStartCollection(device), PTI_SUCCESS);

  // test start paused already running collection
  EXPECT_EQ(ptiMetricsStartCollectionPaused(device), PTI_ERROR_METRICS_COLLECTION_ALREADY_ENABLED);

  // stop collection
  EXPECT_EQ(ptiMetricsStopCollection(device), PTI_SUCCESS);
}

TEST_F(VecsqaddMetricsFixtureTest, StartCollectionPausedAndStop) {
  pti_device_handle_t device =
      metrics_utils::MetricsProfiler::MetricsProfilerInstance().GetConfiguredDeviceHandle();
  // start collection in paused mode
  EXPECT_EQ(ptiMetricsStartCollectionPaused(device), PTI_SUCCESS);

  // stop collection
  EXPECT_EQ(ptiMetricsStopCollection(device), PTI_SUCCESS);
}

TEST_F(VecsqaddMetricsFixtureTest, StartCollectionPausedNullDevice) {
  // start collection paused with null device
  EXPECT_EQ(ptiMetricsStartCollectionPaused(nullptr), PTI_ERROR_BAD_ARGUMENT);
}

TEST_F(VecsqaddMetricsFixtureTest, StartCollectionPausedInvalidDevice) {
  // use metric group handle instead of device handle
  pti_device_handle_t device = static_cast<pti_device_handle_t>(
      metrics_utils::MetricsProfiler::MetricsProfilerInstance().GetConfiguredMetricGroupHandle());

  // start collection paused with invalid device
  EXPECT_EQ(ptiMetricsStartCollection(device), PTI_ERROR_BAD_ARGUMENT);
}

TEST_F(VecsqaddMetricsFixtureTest, StartAlreadySartedInPauseModeCollection) {
  pti_device_handle_t device =
      metrics_utils::MetricsProfiler::MetricsProfilerInstance().GetConfiguredDeviceHandle();
  // start collection in paused mode
  EXPECT_EQ(ptiMetricsStartCollectionPaused(device), PTI_SUCCESS);

  // test start collection
  EXPECT_EQ(ptiMetricsStartCollection(device), PTI_ERROR_METRICS_COLLECTION_ALREADY_PAUSED);

  // stop collection
  EXPECT_EQ(ptiMetricsStopCollection(device), PTI_SUCCESS);
}

TEST_F(VecsqaddMetricsFixtureTest, StartInPausedModeAlreadySartedInPausedModeCollection) {
  pti_device_handle_t device =
      metrics_utils::MetricsProfiler::MetricsProfilerInstance().GetConfiguredDeviceHandle();
  // start collection in paused mode
  EXPECT_EQ(ptiMetricsStartCollectionPaused(device), PTI_SUCCESS);

  // test start collection in paused mode
  EXPECT_EQ(ptiMetricsStartCollectionPaused(device), PTI_ERROR_METRICS_COLLECTION_ALREADY_PAUSED);

  // stop collection
  EXPECT_EQ(ptiMetricsStopCollection(device), PTI_SUCCESS);
}

TEST_F(VecsqaddMetricsFixtureTest, ResumeAlreadyRunningCollection) {
  pti_device_handle_t device =
      metrics_utils::MetricsProfiler::MetricsProfilerInstance().GetConfiguredDeviceHandle();
  // start collection
  EXPECT_EQ(ptiMetricsStartCollection(device), PTI_SUCCESS);

  // test resume already running collection
  EXPECT_EQ(ptiMetricsResumeCollection(device), PTI_ERROR_METRICS_COLLECTION_ALREADY_ENABLED);

  // stop collection
  EXPECT_EQ(ptiMetricsStopCollection(device), PTI_SUCCESS);
}

TEST_F(VecsqaddMetricsFixtureTest, ResumeNotStartedCollection) {
  pti_device_handle_t device =
      metrics_utils::MetricsProfiler::MetricsProfilerInstance().GetConfiguredDeviceHandle();

  // test resume not started collection
  EXPECT_EQ(ptiMetricsResumeCollection(device), PTI_ERROR_METRICS_COLLECTION_NOT_PAUSED);
}

TEST_F(VecsqaddMetricsFixtureTest, ResumeCollectionNullDevice) {
  // Resume collection with null device
  EXPECT_EQ(ptiMetricsResumeCollection(nullptr), PTI_ERROR_BAD_ARGUMENT);
}

TEST_F(VecsqaddMetricsFixtureTest, ResumeCollectionInvalidDevice) {
  // use metric group handle instead of device handle
  pti_device_handle_t device = static_cast<pti_device_handle_t>(
      metrics_utils::MetricsProfiler::MetricsProfilerInstance().GetConfiguredMetricGroupHandle());

  // resume collection with invalid device
  EXPECT_EQ(ptiMetricsResumeCollection(device), PTI_ERROR_BAD_ARGUMENT);
}

TEST_F(VecsqaddMetricsFixtureTest, ResumePausedCollection) {
  pti_device_handle_t device =
      metrics_utils::MetricsProfiler::MetricsProfilerInstance().GetConfiguredDeviceHandle();

  // start collection
  EXPECT_EQ(ptiMetricsStartCollectionPaused(device), PTI_SUCCESS);

  // test resume already started collection
  EXPECT_EQ(ptiMetricsResumeCollection(device), PTI_SUCCESS);

  // stop collection
  EXPECT_EQ(ptiMetricsStopCollection(device), PTI_SUCCESS);
}

TEST_F(VecsqaddMetricsFixtureTest, StopNotStartedCollection) {
  pti_device_handle_t device =
      metrics_utils::MetricsProfiler::MetricsProfilerInstance().GetConfiguredDeviceHandle();

  // test stop not started collection
  EXPECT_EQ(ptiMetricsResumeCollection(device), PTI_ERROR_METRICS_COLLECTION_NOT_PAUSED);
}

TEST_F(VecsqaddMetricsFixtureTest, StopCollectionNullDevice) {
  // stop collection with null device
  EXPECT_EQ(ptiMetricsStopCollection(nullptr), PTI_ERROR_BAD_ARGUMENT);
}

TEST_F(VecsqaddMetricsFixtureTest, StopCollectionInvalidDevice) {
  // use metric group handle instead of device handle
  pti_device_handle_t device = static_cast<pti_device_handle_t>(
      metrics_utils::MetricsProfiler::MetricsProfilerInstance().GetConfiguredMetricGroupHandle());

  // stop collection with invalid device
  EXPECT_EQ(ptiMetricsStopCollection(device), PTI_ERROR_BAD_ARGUMENT);
}

TEST_F(VecsqaddMetricsFixtureTest, StopAlreadyStoppedCollection) {
  pti_device_handle_t device =
      metrics_utils::MetricsProfiler::MetricsProfilerInstance().GetConfiguredDeviceHandle();

  // start collection
  EXPECT_EQ(ptiMetricsStartCollection(device), PTI_SUCCESS);

  // stop collection
  EXPECT_EQ(ptiMetricsStopCollection(device), PTI_SUCCESS);

  // stop already stopped collection
  EXPECT_EQ(ptiMetricsStopCollection(device), PTI_ERROR_METRICS_COLLECTION_NOT_ENABLED);
}

TEST_F(VecsqaddMetricsFixtureTest, StopPausedCollection) {
  pti_device_handle_t device =
      metrics_utils::MetricsProfiler::MetricsProfilerInstance().GetConfiguredDeviceHandle();

  // start collection
  EXPECT_EQ(ptiMetricsStartCollectionPaused(device), PTI_SUCCESS);

  // stop paused collection
  EXPECT_EQ(ptiMetricsStopCollection(device), PTI_SUCCESS);
}

TEST_F(VecsqaddMetricsFixtureTest, CalculateNotStartedCollection) {
  pti_device_handle_t device =
      metrics_utils::MetricsProfiler::MetricsProfilerInstance().GetConfiguredDeviceHandle();
  pti_metrics_group_handle_t group =
      metrics_utils::MetricsProfiler::MetricsProfilerInstance().GetConfiguredMetricGroupHandle();

  // test calculate on not started collection
  uint32_t metrics_values_count;

  EXPECT_EQ(ptiMetricsGetCalculatedData(device, group, nullptr, &metrics_values_count),
            PTI_ERROR_METRICS_NO_DATA_COLLECTED);
}

TEST_F(VecsqaddMetricsFixtureTest, CalculateWith0BufferSize) {
  pti_device_handle_t device =
      metrics_utils::MetricsProfiler::MetricsProfilerInstance().GetConfiguredDeviceHandle();
  pti_metrics_group_handle_t group =
      metrics_utils::MetricsProfiler::MetricsProfilerInstance().GetConfiguredMetricGroupHandle();

  // test calculate with 0 buffer size
  uint32_t metrics_values_count = 0;
  pti_value_t dummy = pti_value_t();
  std::vector<pti_value_t> metrics_values_buffer = {dummy};

  EXPECT_EQ(ptiMetricsGetCalculatedData(device, group, metrics_values_buffer.data(),
                                        &metrics_values_count),
            PTI_ERROR_BAD_ARGUMENT);
}

TEST_F(VecsqaddMetricsFixtureTest, CalculateWithNullDevice) {
  // test calculate with null device
  uint32_t metrics_values_count;
  pti_metrics_group_handle_t group =
      metrics_utils::MetricsProfiler::MetricsProfilerInstance().GetConfiguredMetricGroupHandle();

  EXPECT_EQ(ptiMetricsGetCalculatedData(nullptr, group, nullptr, &metrics_values_count),
            PTI_ERROR_BAD_ARGUMENT);
}

TEST_F(VecsqaddMetricsFixtureTest, CalculateWithInvalidDevice) {
  // test calculate with invalid device, use group handle instead of device handle
  uint32_t metrics_values_count;
  pti_metrics_group_handle_t group =
      metrics_utils::MetricsProfiler::MetricsProfilerInstance().GetConfiguredMetricGroupHandle();

  EXPECT_EQ(ptiMetricsGetCalculatedData(static_cast<pti_device_handle_t>(group), group, nullptr,
                                        &metrics_values_count),
            PTI_ERROR_BAD_ARGUMENT);
}

TEST_F(VecsqaddMetricsFixtureTest, CalculateWithNullMetricGroup) {
  pti_device_handle_t device =
      metrics_utils::MetricsProfiler::MetricsProfilerInstance().GetConfiguredDeviceHandle();

  // test calculate on not started collection
  uint32_t metrics_values_count;
  EXPECT_EQ(ptiMetricsGetCalculatedData(device, nullptr, nullptr, &metrics_values_count),
            PTI_ERROR_BAD_ARGUMENT);
}

TEST_F(VecsqaddMetricsFixtureTest, CalculateWithInvalidMetricGroup) {
  pti_device_handle_t device =
      metrics_utils::MetricsProfiler::MetricsProfilerInstance().GetConfiguredDeviceHandle();

  // test calculate with invalid metric group, use device handle instead of metric group handle
  uint32_t metrics_values_count;
  EXPECT_EQ(ptiMetricsGetCalculatedData(device, static_cast<pti_metrics_group_handle_t>(device),
                                        nullptr, &metrics_values_count),
            PTI_ERROR_BAD_ARGUMENT);
}

TEST_F(VecsqaddMetricsFixtureTest, CalculateEnabledCollection) {
  pti_device_handle_t device =
      metrics_utils::MetricsProfiler::MetricsProfilerInstance().GetConfiguredDeviceHandle();

  // start collection
  EXPECT_EQ(ptiMetricsStartCollection(device), PTI_SUCCESS);

  // Test calculate on enabled collection
  uint32_t metrics_values_count;
  pti_metrics_group_handle_t group =
      metrics_utils::MetricsProfiler::MetricsProfilerInstance().GetConfiguredMetricGroupHandle();
  EXPECT_EQ(ptiMetricsGetCalculatedData(device, group, nullptr, &metrics_values_count),
            PTI_ERROR_METRICS_COLLECTION_NOT_DISABLED);
}

TEST_F(VecsqaddMetricsFixtureTest, CalculatePausedCollection) {
  pti_device_handle_t device =
      metrics_utils::MetricsProfiler::MetricsProfilerInstance().GetConfiguredDeviceHandle();

  // start collection paused
  EXPECT_EQ(ptiMetricsStartCollectionPaused(device), PTI_SUCCESS);

  // Test calculate on paused collection
  uint32_t metrics_values_count;
  pti_metrics_group_handle_t group =
      metrics_utils::MetricsProfiler::MetricsProfilerInstance().GetConfiguredMetricGroupHandle();
  EXPECT_EQ(ptiMetricsGetCalculatedData(device, group, nullptr, &metrics_values_count),
            PTI_ERROR_METRICS_COLLECTION_NOT_DISABLED);
}

TEST_F(VecsqaddMetricsFixtureTest, CalculateEmptyCollection) {
  pti_device_handle_t device =
      metrics_utils::MetricsProfiler::MetricsProfilerInstance().GetConfiguredDeviceHandle();

  // start collection
  EXPECT_EQ(ptiMetricsStartCollectionPaused(device), PTI_SUCCESS);

  // stop paused collection
  EXPECT_EQ(ptiMetricsStopCollection(device), PTI_SUCCESS);

  // calculate on stopped collection before any data is collected
  uint32_t metrics_values_count;
  pti_metrics_group_handle_t group =
      metrics_utils::MetricsProfiler::MetricsProfilerInstance().GetConfiguredMetricGroupHandle();
  EXPECT_EQ(ptiMetricsGetCalculatedData(device, group, nullptr, &metrics_values_count),
            PTI_ERROR_METRICS_NO_DATA_COLLECTED);

  // test empty calculate on no data collected
  EXPECT_EQ(metrics_values_count, static_cast<uint32_t>(0));
}

TEST_F(VecsqaddMetricsFixtureTest, StartCollectionPausedAndResumeAndCalculateBeforeStop) {
  pti_device_handle_t device =
      metrics_utils::MetricsProfiler::MetricsProfilerInstance().GetConfiguredDeviceHandle();

  // start collection in paused mode
  EXPECT_EQ(ptiMetricsStartCollectionPaused(device), PTI_SUCCESS);

  // test resume collection
  EXPECT_EQ(ptiMetricsResumeCollection(device), PTI_SUCCESS);

  // test calculate with no stop
  uint32_t metrics_values_count;
  pti_metrics_group_handle_t group =
      metrics_utils::MetricsProfiler::MetricsProfilerInstance().GetConfiguredMetricGroupHandle();
  EXPECT_EQ(ptiMetricsGetCalculatedData(device, group, nullptr, &metrics_values_count),
            PTI_ERROR_METRICS_COLLECTION_NOT_DISABLED);

  // stop collection
  EXPECT_EQ(ptiMetricsStopCollection(device), PTI_ERROR_METRICS_COLLECTION_NOT_ENABLED);
}

TEST_F(VecsqaddMetricsFixtureTest, StartCollectionPausedAndResumeAndStopAndCalculate) {
  std::string group_name = "ComputeBasic";
  pti_metrics_group_type group_type = PTI_METRIC_GROUP_TYPE_TIME_BASED;
  bool log_data = true;
  std::string filename = group_name + "MetricsFixtureTest_LIB.json";

  // test configure metric groups
  EXPECT_EQ(metrics_utils::MetricsProfiler::MetricsProfilerInstance().ConfigureMetricGroups(
                group_name, group_type, log_data, std::move(filename)),
            true);

  pti_device_handle_t device =
      metrics_utils::MetricsProfiler::MetricsProfilerInstance().GetConfiguredDeviceHandle();

  // start collection in paused mode
  EXPECT_EQ(ptiMetricsStartCollectionPaused(device), PTI_SUCCESS);

  // test start in paused mode already started collection
  EXPECT_EQ(ptiMetricsResumeCollection(device), PTI_SUCCESS);

  // run workload
  RunVecsqadd(TestType::kRunAll);

  // stop collection
  EXPECT_EQ(ptiMetricsStopCollection(device), PTI_SUCCESS);

  std::string sample_filename = group_name + "MetricsFixtureTest_TEST.json";
  EXPECT_EQ(metrics_utils::MetricsProfiler::MetricsProfilerInstance().GetCalculatedData(
                log_data, std::move(sample_filename)),
            true);

  // Add small sleep to wait for the output files to be written
  std::this_thread::sleep_for(std::chrono::seconds(1));

  // Compare LIB generated file vs TEST generated file
  std::string file1 = group_name + "MetricsFixtureTest_LIB.json";
  std::string file2 = group_name + "MetricsFixtureTest_TEST.json";

  EXPECT_EQ(metrics_utils::CompareFiles(file1, file2), true);

  metrics_utils::DeleteFile(file1);
  metrics_utils::DeleteFile(file2);

  // Validate the data
  EXPECT_EQ(metrics_utils::MetricsProfiler::MetricsProfilerInstance().ValidateData(), true);
}

namespace {

std::string ReadTextFile(const std::string &name) {
  std::ifstream stream(name, std::ifstream::binary);
  std::ostringstream content;
  content << stream.rdbuf();
  return content.str();
}

// Positions of the samples in a JSON file of calculated metrics
std::vector<size_t> FindJsonSamples(const std::string &json) {
  constexpr const char *kSampleBegin = " {\n\t\t\"args\"";
  std::vector<size_t> positions;
  for (size_t pos = json.find(kSampleBegin); pos != std::string::npos;
       pos = json.find(kSampleBegin, pos + 1)) {
    positions.push_back(pos);
  }
  return positions;
}

size_t CountSubstrings(const std::string &text, const std::string &substring) {
  size_t count = 0;
  for (size_t pos = text.find(substring); pos != std::string::npos;
       pos = text.find(substring, pos + substring.size())) {
    ++count;
  }
  return count;
}

}  // namespace

// Samples are collected before and after a pause. They are calculated per metric streamer,
// which is closed when the collection is paused, and are logged as one list.
TEST_F(VecsqaddMetricsFixtureTest, StartCollectionAndPauseAndResumeAndStopAndCalculate) {
  std::string group_name = "ComputeBasic";
  bool log_data = true;
  // Names of this test only: other tests write and delete the files of the base fixture
  const std::string file1 = group_name + "PauseResumeMetricsFixtureTest_LIB.json";
  const std::string file2 = group_name + "PauseResumeMetricsFixtureTest_TEST.json";

  ASSERT_TRUE(metrics_utils::MetricsProfiler::MetricsProfilerInstance().ConfigureMetricGroups(
      group_name, PTI_METRIC_GROUP_TYPE_TIME_BASED, log_data, file1));
  pti_device_handle_t device =
      metrics_utils::MetricsProfiler::MetricsProfilerInstance().GetConfiguredDeviceHandle();
  // The workload has to run on the device that metrics are collected on
  const std::optional<sycl::device> sycl_device = FindSyclDevice(device);
  if (!sycl_device) {
    GTEST_SKIP() << "The device that metrics are collected on is not found among SYCL devices";
  }

  // start collection
  EXPECT_EQ(ptiMetricsStartCollection(device), PTI_SUCCESS);

  // run workload
  RunVecsqadd(TestType::kRunAll, *sycl_device);

  // pause and resume collection; the profiling thread closes the metric streamer and opens a
  // new one some time after the calls
  EXPECT_EQ(ptiMetricsPauseCollection(device), PTI_SUCCESS);
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  EXPECT_EQ(ptiMetricsResumeCollection(device), PTI_SUCCESS);
  std::this_thread::sleep_for(std::chrono::milliseconds(200));

  // run workload
  RunVecsqadd(TestType::kRunAll, *sycl_device);

  // stop collection
  EXPECT_EQ(ptiMetricsStopCollection(device), PTI_SUCCESS);

  EXPECT_EQ(
      metrics_utils::MetricsProfiler::MetricsProfilerInstance().GetCalculatedData(log_data, file2),
      true);

  // Add small sleep to wait for the output files to be written
  std::this_thread::sleep_for(std::chrono::seconds(1));

  // Compare LIB generated file vs TEST generated file
  const std::string lib_json = ReadTextFile(file1);
  std::string test_json = ReadTextFile(file2);
  metrics_utils::DeleteFile(file1);
  metrics_utils::DeleteFile(file2);
  ASSERT_FALSE(lib_json.empty()) << file1 << " was not written or is empty";
  ASSERT_FALSE(test_json.empty()) << file2 << " was not written or is empty";

  // The values count of ptiMetricsGetCalculatedData includes the samples that PTI skips (context
  // switch reports that repeat the previous timestamp), which PTI does not log or fill in. The
  // test writes them as the samples with all values 0 at the end.
  const size_t lib_samples = FindJsonSamples(lib_json).size();
  const std::vector<size_t> test_samples = FindJsonSamples(test_json);
  ASSERT_GT(lib_samples, 0U) << "No samples are logged";
  ASSERT_GE(test_samples.size(), lib_samples) << file1 << " has more samples than " << file2;
  if (test_samples.size() > lib_samples) {
    const size_t skipped_begin = test_samples[lib_samples] - 1;  // at the separator
    const size_t skipped_end = test_json.rfind("\n\t]\n}");
    ASSERT_EQ(test_json[skipped_begin], ',');
    ASSERT_NE(skipped_end, std::string::npos);
    ASSERT_GT(skipped_end, skipped_begin);
    const size_t skipped = test_samples.size() - lib_samples;
    EXPECT_EQ(CountSubstrings(test_json.substr(skipped_begin, skipped_end - skipped_begin),
                              "\"ts\": 0\n"),
              skipped)
        << "Only the samples skipped by PTI, which are not filled in, are missing from " << file1;
    test_json.erase(skipped_begin, skipped_end - skipped_begin);
  }
  EXPECT_TRUE(lib_json == test_json) << file1 << " and " << file2 << " differ";
}

//************************************
// Time of time-based samples.
// The QueryBeginTime metric of a sample is the time when the sample ends, in the same clock as
// PTI View records (the user clock). A sample covers [QueryBeginTime - GpuTime, QueryBeginTime].
//************************************

namespace {

constexpr uint64_t kNsecInMsec = 1'000'000;
constexpr uint64_t kNsecInSec = 1'000'000'000;

// Tolerance of the sample time checks. Samples are about 1 ms long.
constexpr uint64_t kSampleTimeToleranceNs = 2 * kNsecInMsec;

struct MetricSample {
  uint64_t begin = 0;  // user clock, ns
  uint64_t end = 0;    // user clock, ns
  double busy = 0;     // execution units activity
};

struct KernelTime {
  uint64_t start = 0;  // user clock, ns
  uint64_t end = 0;    // user clock, ns
};

std::vector<KernelTime> traced_kernels;

void ViewBufferRequested(unsigned char **buf, size_t *buf_size) {
  *buf_size = 64 * sizeof(pti_view_record_kernel);
  *buf = samples_utils::AlignedAlloc<unsigned char>(*buf_size);
}

void ViewBufferCompleted(unsigned char *buf, size_t /*buf_size*/, size_t valid_buf_size) {
  pti_view_record_base *record = nullptr;
  while (ptiViewGetNextRecord(buf, valid_buf_size, &record) == PTI_SUCCESS) {
    if (record->_view_kind == PTI_VIEW_DEVICE_GPU_KERNEL) {
      const auto *kernel = reinterpret_cast<pti_view_record_kernel *>(record);
      traced_kernels.push_back({kernel->_start_timestamp, kernel->_end_timestamp});
    }
  }
  samples_utils::AlignedDealloc(buf);
}

// A user clock that runs twice as fast as the host clock: its offset from the host clock grows
// by 1 ms every 1 ms. That is far above the tolerance of the checks, so a sample converted
// with an offset taken at another time is caught.
uint64_t FastUserClock() {
  static const uint64_t origin = utils::GetTime();
  const uint64_t now = utils::GetTime();
  return now + (now - origin);
}

double MsecBetween(uint64_t from, uint64_t to) {
  return (static_cast<double>(to) - static_cast<double>(from)) / static_cast<double>(kNsecInMsec);
}

// For the messages of failed checks: the samples as "[begin, end] busy", in ms from the origin
std::string DescribeSamples(const std::vector<MetricSample> &samples, uint64_t origin) {
  std::ostringstream description;
  description << std::fixed << std::setprecision(3) << samples.size() << " samples:";
  for (const MetricSample &sample : samples) {
    description << " [" << MsecBetween(origin, sample.begin) << ", "
                << MsecBetween(origin, sample.end) << "] " << sample.busy << ";";
  }
  return description.str();
}

// A kernel that keeps the device busy for about 40 ms. The vecsqadd kernels are too short to be
// seen in samples of 1 ms.
class BusyKernel {
 public:
  explicit BusyKernel(const sycl::device &device)
      : queue_(device), data_(sycl::malloc_device<float>(kSize, queue_)) {
    if (data_ == nullptr) {
      throw std::bad_alloc();
    }
    queue_.fill(data_, 0.0f, kSize).wait();
    Run(1);  // the first run compiles the kernel
    // The time of a short run is mostly the overhead of its launch, so every pass gets closer
    double iterations = 20000;
    for (int pass = 0; pass < 5; ++pass) {
      const auto begin = std::chrono::steady_clock::now();
      Run(static_cast<int>(iterations));
      const double msec =
          std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - begin)
              .count();
      iterations = std::clamp(iterations * 40.0 / (std::max)(msec, 0.1), 1000.0, 1e9);
    }
    iterations_ = static_cast<int>(iterations);
  }

  BusyKernel(const BusyKernel &) = delete;
  BusyKernel &operator=(const BusyKernel &) = delete;

  ~BusyKernel() { sycl::free(data_, queue_); }

  void Run() { Run(iterations_); }

 private:
  static constexpr size_t kSize = 1 << 16;

  void Run(int iterations) {
    float *data = data_;
    queue_
        .parallel_for(sycl::range<1>(kSize),
                      [=](sycl::id<1> i) {
                        float value = data[i];
                        for (int k = 0; k < iterations; ++k) {
                          value = value * 1.000001f + 0.5f;
                        }
                        data[i] = value;
                      })
        .wait();
  }

  sycl::queue queue_;
  float *data_ = nullptr;
  int iterations_ = 0;
};

}  // namespace

class MetricsSampleTimeTest : public VecsqaddMetricsFixtureTest {
 protected:
  void SetUp() override {
    VecsqaddMetricsFixtureTest::SetUp();
    if (IsSkipped() || HasFatalFailure()) {
      return;
    }
    auto &profiler = metrics_utils::MetricsProfiler::MetricsProfilerInstance();
    device_ = profiler.GetConfiguredDeviceHandle();
    group_ = profiler.GetConfiguredMetricGroupHandle();
    // A missing device is a failure where there is a GPU (GetDevices fails as well); a device may
    // lack the metric group
    if (device_ == nullptr && sycl::device::get_devices(sycl::info::device_type::gpu).empty()) {
      GTEST_SKIP() << "No GPU";
    }
    ASSERT_NE(device_, nullptr) << "No device to collect metrics on";
    if (group_ == nullptr) {
      GTEST_SKIP() << "The device has no time-based ComputeBasic metric group";
    }

    for (const auto &group : metric_groups) {
      if (group._handle == group_) {
        properties_.resize(group._metric_count);
      }
    }
    ASSERT_FALSE(properties_.empty());
    ASSERT_EQ(ptiMetricsGetMetricsProperties(group_, properties_.data()), PTI_SUCCESS);
    end_idx_ = FindMetric("QueryBeginTime");
    length_idx_ = FindMetric("GpuTime");
    busy_idx_ = FindMetric("XVE_ACTIVE");
    if (busy_idx_ == properties_.size()) {
      busy_idx_ = FindMetric("EuActive");
    }
    if (end_idx_ == properties_.size() || length_idx_ == properties_.size() ||
        busy_idx_ == properties_.size()) {
      GTEST_SKIP() << "ComputeBasic has no QueryBeginTime, GpuTime or execution units activity";
    }
    ASSERT_EQ(properties_[end_idx_]._value_type, PTI_METRIC_VALUE_TYPE_UINT64);
    ASSERT_EQ(properties_[length_idx_]._value_type, PTI_METRIC_VALUE_TYPE_UINT64);
    // Kernels have to run on the device that metrics are collected on
    sycl_device_ = FindSyclDevice(device_);
    if (!sycl_device_) {
      GTEST_SKIP() << "The device that metrics are collected on is not found among SYCL devices";
    }

    // The base fixture configures sampling every 100 us and logging of all samples to a file
    utils::SetEnv("PTI_LogToFile", "0");
    pti_metrics_group_collection_params_t params{};
    params._struct_size = sizeof(pti_metrics_group_collection_params_t);
    params._group_handle = group_;
    params._sampling_interval = 1'000'000;  // ns
    ASSERT_EQ(ptiMetricsConfigureCollection(device_, &params, 1), PTI_SUCCESS);
  }

  void TearDown() override {
    if (view_enabled_) {
      ptiViewDisable(PTI_VIEW_DEVICE_GPU_KERNEL);
    }
    if (user_clock_set_) {
      ptiViewSetTimestampCallback(utils::GetRealTime);  // the default
    }
    traced_kernels.clear();
    VecsqaddMetricsFixtureTest::TearDown();
  }

  // Returns properties_.size() if there is no such metric
  size_t FindMetric(const std::string &name) const {
    size_t idx = 0;
    while (idx < properties_.size() && name != properties_[idx]._name) {
      ++idx;
    }
    return idx;
  }

  // Samples of the stopped collection, in the order they are reported
  std::vector<MetricSample> GetSamples() const {
    std::vector<MetricSample> samples;
    uint32_t value_count = 0;
    EXPECT_EQ(ptiMetricsGetCalculatedData(device_, group_, nullptr, &value_count), PTI_SUCCESS);
    std::vector<pti_value_t> values(value_count);
    if (values.empty()) {
      return samples;
    }
    EXPECT_EQ(ptiMetricsGetCalculatedData(device_, group_, values.data(), &value_count),
              PTI_SUCCESS);
    for (size_t i = 0; i + properties_.size() <= value_count; i += properties_.size()) {
      const pti_value_t &busy = values[i + busy_idx_];
      MetricSample sample;
      sample.end = values[i + end_idx_].ui64;
      if (sample.end == 0) {
        // The count includes the samples that PTI skips (context switch reports that repeat
        // the previous timestamp), but they are not written: the end of the buffer is not set
        continue;
      }
      sample.begin = sample.end - values[i + length_idx_].ui64;
      switch (properties_[busy_idx_]._value_type) {
        case PTI_METRIC_VALUE_TYPE_FLOAT32:
          sample.busy = busy.fp32;
          break;
        case PTI_METRIC_VALUE_TYPE_FLOAT64:
          sample.busy = busy.fp64;
          break;
        case PTI_METRIC_VALUE_TYPE_UINT32:
          sample.busy = busy.ui32;
          break;
        default:
          sample.busy = static_cast<double>(busy.ui64);
          break;
      }
      samples.push_back(sample);
    }
    return samples;
  }

  // Samples are reported in time order and end between two readings of the user clock
  static void ExpectSamplesBetween(const std::vector<MetricSample> &samples, uint64_t from,
                                   uint64_t to) {
    ASSERT_FALSE(samples.empty()) << "No samples are reported";
    const auto ends_earlier = [](const MetricSample &left, const MetricSample &right) {
      return left.end < right.end;
    };
    EXPECT_TRUE(std::is_sorted(samples.begin(), samples.end(), ends_earlier));
    const auto [first, last] = std::minmax_element(samples.begin(), samples.end(), ends_earlier);
    EXPECT_GE(first->end + kSampleTimeToleranceNs, from)
        << "A sample ends " << MsecBetween(first->end, from) << " ms before the collection";
    EXPECT_LE(last->end, to + kSampleTimeToleranceNs)
        << "A sample ends " << MsecBetween(to, last->end) << " ms after the collection";
  }

  pti_device_handle_t device_ = nullptr;
  pti_metrics_group_handle_t group_ = nullptr;
  std::optional<sycl::device> sycl_device_;
  std::vector<pti_metric_properties_t> properties_;
  size_t end_idx_ = 0;
  size_t length_idx_ = 0;
  size_t busy_idx_ = 0;
  bool view_enabled_ = false;
  bool user_clock_set_ = false;
};

struct UserClock {
  const char *name;
  pti_fptr_get_timestamp function;  // nullptr: the user clock is not set, it is the real time
};

std::ostream &operator<<(std::ostream &stream, const UserClock &clock) {
  return stream << clock.name;
}

class MetricsSampleTimeUserClockTest : public MetricsSampleTimeTest,
                                       public ::testing::WithParamInterface<UserClock> {};

TEST_P(MetricsSampleTimeUserClockTest, SamplesAreInUserClock) {
  pti_fptr_get_timestamp clock = utils::GetRealTime;
  if (GetParam().function != nullptr) {
    clock = GetParam().function;
    ASSERT_EQ(ptiViewSetTimestampCallback(clock), PTI_SUCCESS);
    user_clock_set_ = true;
  }
  BusyKernel kernel(*sycl_device_);

  const uint64_t before_start = clock();
  ASSERT_EQ(ptiMetricsStartCollection(device_), PTI_SUCCESS);
  const uint64_t after_start = clock();
  // The device is kept busy for about 250 ms: on Windows few samples are reported for an idle
  // device
  for (int i = 0; i < 6; ++i) {
    kernel.Run();
  }
  const uint64_t before_stop = clock();
  ASSERT_EQ(ptiMetricsStopCollection(device_), PTI_SUCCESS);
  const uint64_t after_stop = clock();

  const std::vector<MetricSample> samples = GetSamples();
  SCOPED_TRACE(DescribeSamples(samples, before_start));
  ASSERT_GE(samples.size(), 20U) << "The device is sampled every 1 ms for about 250 ms";
  ASSERT_NO_FATAL_FAILURE(ExpectSamplesBetween(samples, before_start, after_stop));

  // The device is sampled from the start to the stop of the collection. With the fast user
  // clock a sample converted with the clock offset of the other end of the collection is about
  // 250 ms away.
  constexpr uint64_t kMaxDistanceNs = 50 * kNsecInMsec;
  EXPECT_LE(samples.front().end, after_start + kMaxDistanceNs)
      << "The first sample ends " << MsecBetween(after_start, samples.front().end)
      << " ms after the collection start";
  EXPECT_GE(samples.back().end + kMaxDistanceNs, before_stop)
      << "The last sample ends " << MsecBetween(samples.back().end, before_stop)
      << " ms before the collection stop";
}

INSTANTIATE_TEST_SUITE_P(UserClocks, MetricsSampleTimeUserClockTest,
                         ::testing::Values(UserClock{"Default", nullptr},
                                           UserClock{"MonotonicRaw", utils::GetTime},
                                           UserClock{"Fast", FastUserClock}),
                         ::testing::PrintToStringParamName());

// Two kernels that keep the device busy with an idle time after each: the device is busy in
// the samples within the kernels and idle in the samples out of them.
TEST_F(MetricsSampleTimeTest, SamplesLineUpWithKernels) {
  ASSERT_EQ(ptiViewSetCallbacks(ViewBufferRequested, ViewBufferCompleted), PTI_SUCCESS);
  ASSERT_EQ(ptiViewEnable(PTI_VIEW_DEVICE_GPU_KERNEL), PTI_SUCCESS);
  view_enabled_ = true;
  BusyKernel busy_kernel(*sycl_device_);

  const uint64_t start = ptiViewGetTimestamp();
  ASSERT_EQ(ptiMetricsStartCollection(device_), PTI_SUCCESS);
  for (int i = 0; i < 2; ++i) {
    busy_kernel.Run();
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  ASSERT_EQ(ptiMetricsStopCollection(device_), PTI_SUCCESS);
  ASSERT_EQ(ptiViewDisable(PTI_VIEW_DEVICE_GPU_KERNEL), PTI_SUCCESS);
  view_enabled_ = false;
  ASSERT_EQ(ptiFlushAllViews(), PTI_SUCCESS);

  // The kernels launched during the collection; the launches of the calibration were before
  std::vector<KernelTime> kernels;
  for (const KernelTime &traced : traced_kernels) {
    if (traced.start >= start) {
      kernels.push_back(traced);
    }
  }
  ASSERT_EQ(kernels.size(), 2U) << "Two kernels are launched during the collection";
  // The last work-items of a kernel finish at different times, so the device is expected to
  // be busy in the first 80% of the kernel
  const auto busy_end = [](const KernelTime &kernel) {
    return kernel.start + (kernel.end - kernel.start) / 10 * 8;
  };
  const KernelTime &last_kernel = kernels.back();

  const std::vector<MetricSample> samples = GetSamples();
  SCOPED_TRACE(DescribeSamples(samples, start));
  SCOPED_TRACE("Kernels: [" + std::to_string(MsecBetween(start, kernels[0].start)) + ", " +
               std::to_string(MsecBetween(start, kernels[0].end)) + "] [" +
               std::to_string(MsecBetween(start, kernels[1].start)) + ", " +
               std::to_string(MsecBetween(start, kernels[1].end)) + "] ms");
  ASSERT_GE(samples.size(), 20U) << "The device is sampled every 1 ms for about 120 ms";
  double peak = 0;
  for (const MetricSample &sample : samples) {
    peak = (std::max)(peak, sample.busy);
  }
  ASSERT_GT(peak, 0.0) << "The device is not busy in any sample";
  const double busy_level = 0.3 * peak;
  const double idle_level = 0.05 * peak;

  uint64_t in_kernel_time = 0;  // total length of the samples within the kernels
  uint64_t in_kernel_busy_time = 0;
  uint64_t out_of_kernel_time = 0;
  uint64_t out_of_kernel_idle_time = 0;
  size_t not_adjacent = 0;
  const MetricSample *last_before_kernel = nullptr;
  const MetricSample *first_in_kernel = nullptr;
  for (size_t i = 0; i < samples.size(); ++i) {
    const MetricSample &sample = samples[i];
    const uint64_t length = sample.end - sample.begin;
    const bool in_kernel = std::any_of(kernels.begin(), kernels.end(), [&](const KernelTime &k) {
      return sample.begin >= k.start && sample.end <= busy_end(k);
    });
    const bool out_of_kernel = std::all_of(
        kernels.begin(), kernels.end(),
        [&](const KernelTime &k) { return sample.end <= k.start || sample.begin >= k.end; });
    if (in_kernel) {
      in_kernel_time += length;
      in_kernel_busy_time += (sample.busy >= busy_level) ? length : 0;
      if (first_in_kernel == nullptr && sample.begin >= last_kernel.start) {
        first_in_kernel = &sample;
      }
    } else if (out_of_kernel) {
      out_of_kernel_time += length;
      out_of_kernel_idle_time += (sample.busy <= idle_level) ? length : 0;
      if (sample.end <= last_kernel.start &&
          (last_before_kernel == nullptr || sample.end > last_before_kernel->end)) {
        last_before_kernel = &sample;
      }
    }
    if (i > 0) {
      // A sample begins where the previous one ends
      const uint64_t previous_end = samples[i - 1].end;
      const uint64_t gap =
          (sample.begin > previous_end) ? sample.begin - previous_end : previous_end - sample.begin;
      not_adjacent += (gap > 10'000 + length / 100) ? 1 : 0;
    }
  }

  // Loose limits: other activity on the device and the load of the host are not controlled
  ASSERT_GE(in_kernel_time, 10 * kNsecInMsec) << "Less than 10 ms is sampled within the kernels";
  ASSERT_GE(out_of_kernel_time, 10 * kNsecInMsec)
      << "Less than 10 ms is sampled out of the kernels";
  EXPECT_GT(in_kernel_busy_time * 2, in_kernel_time)
      << "The device is busy for " << MsecBetween(0, in_kernel_busy_time) << " of "
      << MsecBetween(0, in_kernel_time) << " ms sampled within the kernels";
  EXPECT_GT(out_of_kernel_idle_time * 2, out_of_kernel_time)
      << "The device is idle for " << MsecBetween(0, out_of_kernel_idle_time) << " of "
      << MsecBetween(0, out_of_kernel_time) << " ms sampled out of the kernels";
  EXPECT_LE(not_adjacent * 20, samples.size())
      << not_adjacent << " of " << samples.size()
      << " samples do not begin where the previous one ends";

  // QueryBeginTime is the end of the sample, not its beginning: the last sample stamped before
  // the start of the second kernel has not seen it, the first sample that begins in it has
  ASSERT_NE(last_before_kernel, nullptr);
  EXPECT_LE(last_before_kernel->busy, idle_level)
      << "The sample that ends " << MsecBetween(last_before_kernel->end, last_kernel.start)
      << " ms before the kernel start is busy";
  ASSERT_NE(first_in_kernel, nullptr);
  EXPECT_GE(first_in_kernel->busy, busy_level)
      << "The sample that begins " << MsecBetween(last_kernel.start, first_in_kernel->begin)
      << " ms after the kernel start is idle";
}

TEST_F(MetricsSampleTimeTest, NoSamplesWhileCollectionIsPaused) {
  BusyKernel kernel(*sycl_device_);

  // The device is kept busy before and after the pause: on Windows few samples are reported
  // for an idle device
  const uint64_t start = utils::GetRealTime();
  ASSERT_EQ(ptiMetricsStartCollection(device_), PTI_SUCCESS);
  kernel.Run();
  ASSERT_EQ(ptiMetricsPauseCollection(device_), PTI_SUCCESS);
  const uint64_t paused = utils::GetRealTime();
  std::this_thread::sleep_for(std::chrono::milliseconds(200));
  const uint64_t resumed = utils::GetRealTime();
  ASSERT_EQ(ptiMetricsResumeCollection(device_), PTI_SUCCESS);
  // The profiling thread opens the streamer some time after the collection is resumed
  std::this_thread::sleep_for(std::chrono::milliseconds(200));
  kernel.Run();
  ASSERT_EQ(ptiMetricsStopCollection(device_), PTI_SUCCESS);
  const uint64_t stop = utils::GetRealTime();

  const std::vector<MetricSample> samples = GetSamples();
  SCOPED_TRACE(DescribeSamples(samples, start));
  ASSERT_NO_FATAL_FAILURE(ExpectSamplesBetween(samples, start, stop));

  // The profiling thread closes the streamer some time after the collection is paused
  constexpr uint64_t kPauseDelayNs = 100 * kNsecInMsec;
  size_t before_pause = 0;
  size_t in_pause = 0;
  size_t after_pause = 0;
  for (const MetricSample &sample : samples) {
    if (sample.end <= paused + kPauseDelayNs) {
      ++before_pause;
    } else if (sample.end < resumed) {
      ++in_pause;
    } else {
      ++after_pause;
    }
  }
  EXPECT_GE(before_pause, 10U) << "The device is sampled before the pause";
  EXPECT_EQ(in_pause, 0U) << "The device is not sampled while the collection is paused";
  EXPECT_GE(after_pause, 10U) << "The device is sampled after the pause";
}

// A collection started again after a stop reports its own samples, not those of the previous one
TEST_F(MetricsSampleTimeTest, CollectionIsStartedAgain) {
  BusyKernel kernel(*sycl_device_);

  ASSERT_EQ(ptiMetricsStartCollection(device_), PTI_SUCCESS);
  kernel.Run();
  ASSERT_EQ(ptiMetricsStopCollection(device_), PTI_SUCCESS);
  std::this_thread::sleep_for(std::chrono::milliseconds(100));

  const uint64_t start = utils::GetRealTime();
  ASSERT_EQ(ptiMetricsStartCollection(device_), PTI_SUCCESS);
  kernel.Run();
  ASSERT_EQ(ptiMetricsStopCollection(device_), PTI_SUCCESS);
  const uint64_t stop = utils::GetRealTime();

  const std::vector<MetricSample> samples = GetSamples();
  SCOPED_TRACE(DescribeSamples(samples, start));
  ASSERT_GE(samples.size(), 10U) << "The device is sampled every 1 ms for about 40 ms";
  ASSERT_NO_FATAL_FAILURE(ExpectSamplesBetween(samples, start, stop));
}

//************************************
// Conversion of sample timestamps from the metric timer to the user clock
// (src/metrics/metrics_time_sync.h). The metric timer is simulated: no device is needed.
//************************************

namespace {

using pti::metrics::SampleTimeConverter;
using pti::metrics::StreamerPeriod;
using pti::metrics::TimeSyncPoint;
using pti::metrics::TimeSyncPointKind;

constexpr uint64_t kHostStart = 5'000 * kNsecInSec;               // host clock
constexpr uint64_t kTimerStart = 777 * kNsecInSec + 123'456'789;  // metric timer at kHostStart
constexpr int64_t kUserShift = 1'700'000'000 * static_cast<int64_t>(kNsecInSec);
// A 31-bit metric timer that runs at 19.2 MHz wraps around every 111.8 s
constexpr uint64_t kNarrowTimerSpan = (1ULL << 31) * kNsecInSec / 19'200'000;

TimeSyncPoint SyncPoint(uint64_t host_time, uint64_t metric_time, int64_t user_time_shift,
                        uint64_t user_clock_generation = 1) {
  TimeSyncPoint point;
  point.host_time = host_time;
  point.metric_time = metric_time;
  point.user_time_shift = user_time_shift;
  point.user_clock_generation = user_clock_generation;
  return point;
}

TimeSyncPoint StreamerOpenPoint(uint64_t raw_data_offset) {
  TimeSyncPoint point;
  point.raw_data_offset = raw_data_offset;
  point.kind = TimeSyncPointKind::kStreamerOpen;
  return point;
}

// A collection on a device with a simulated metric timer. Sync points are taken as the
// profiling thread takes them and the streamer reports a sample every sampling interval.
// One byte of raw data stands for one sample.
class SimulatedCollection {
 public:
  // timer_span is 0 for a 64-bit metric timer that does not wrap around. The metric timer
  // gains timer_gain_ppm microseconds per second of the host clock.
  explicit SimulatedCollection(uint64_t timer_span, int64_t timer_gain_ppm = 0)
      : timer_span_(timer_span), timer_gain_ppm_(timer_gain_ppm) {}

  // Opens the streamer, collects samples for the duration and closes the streamer
  void Collect(uint64_t duration, uint64_t sampling_interval = kNsecInMsec) {
    Open();
    Run(duration, sampling_interval);
    Close();
  }

  // open_point_has_time is false if the times of the open sync point cannot be read
  void Open(bool open_point_has_time = true) {
    AddSyncPoint(TimeSyncPointKind::kStreamerOpen, open_point_has_time);
    next_sync_ = host_time_ + kSyncInterval;
  }

  void Close() { AddSyncPoint(TimeSyncPointKind::kStreamerClosed); }

  // The streamer is open for the duration and reports a sample every sampling interval, or none
  // if it is 0
  void Run(uint64_t duration, uint64_t sampling_interval) {
    const uint64_t end = host_time_ + duration;
    for (uint64_t sample = host_time_ + sampling_interval; sampling_interval != 0 && sample <= end;
         sample += sampling_interval) {
      SyncBefore(sample);
      samples_.push_back(sample);
    }
    SyncBefore(end);
    host_time_ = end;
  }

  void Pause(uint64_t duration) { host_time_ += duration; }

  // Converts the samples as it is done when metrics are calculated. Returns the largest
  // difference between the converted and the true time of a sample, ns. Every sample has to be
  // converted, so that a sample left out is not taken for an error of 0.
  uint64_t MaxError() const {
    SampleTimeConverter converter(points_, timer_span_);
    uint64_t max_error = 0;
    size_t converted_count = 0;
    for (const StreamerPeriod &period :
         pti::metrics::GetStreamerPeriods(points_, samples_.size())) {
      converter.BeginStreamerPeriod(period.open_point);
      for (uint64_t i = period.raw_data_begin; i < period.raw_data_end; ++i) {
        const uint64_t expected = samples_[i] + static_cast<uint64_t>(kUserShift);
        const uint64_t converted = converter.ToUserTime(TimerValue(samples_[i]), i);
        max_error = (std::max)(
            max_error, (converted > expected) ? converted - expected : expected - converted);
        ++converted_count;
      }
    }
    EXPECT_GT(converted_count, 0U) << "No sample is converted";
    EXPECT_EQ(converted_count, samples_.size()) << "Samples are left out of the streamer periods";
    return max_error;
  }

 private:
  static constexpr uint64_t kSyncInterval = 10 * kNsecInMsec;

  // What the metric timer shows at the host time
  uint64_t TimerValue(uint64_t host_time) const {
    const auto elapsed = static_cast<int64_t>(host_time - kHostStart);
    const uint64_t value =
        kTimerStart + static_cast<uint64_t>(elapsed + elapsed * timer_gain_ppm_ / 1'000'000);
    return (timer_span_ != 0) ? value % timer_span_ : value;
  }

  void SyncBefore(uint64_t time) {
    for (; next_sync_ < time; next_sync_ += kSyncInterval) {
      host_time_ = next_sync_;
      AddSyncPoint(TimeSyncPointKind::kPeriodic);
    }
  }

  void AddSyncPoint(TimeSyncPointKind kind, bool has_time = true) {
    TimeSyncPoint point = SyncPoint(host_time_, TimerValue(host_time_), kUserShift);
    point.raw_data_offset = samples_.size();
    point.kind = kind;
    if (!has_time) {
      point = TimeSyncPoint{};
      point.raw_data_offset = samples_.size();
      point.kind = kind;
      point.has_time = false;
    }
    pti::metrics::AppendTimeSyncPoint(points_, point, timer_span_);
  }

  uint64_t timer_span_;
  int64_t timer_gain_ppm_;
  uint64_t host_time_ = kHostStart;
  uint64_t next_sync_ = kHostStart;
  std::vector<TimeSyncPoint> points_;
  std::vector<uint64_t> samples_;  // host time when the sample ends
};

}  // namespace

TEST(MetricsTimeSyncTest, UserClockShiftIsInterpolated) {
  // The user clock gains 10 us in the 10 ms between the sync points
  const std::vector<TimeSyncPoint> points = {
      SyncPoint(kHostStart, kTimerStart, 100'000),
      SyncPoint(kHostStart + 10 * kNsecInMsec, kTimerStart + 10 * kNsecInMsec, 110'000)};
  SampleTimeConverter converter(points, 0);
  EXPECT_EQ(converter.ToUserTime(kTimerStart + 5 * kNsecInMsec, 0),
            kHostStart + 5 * kNsecInMsec + 105'000);
  EXPECT_EQ(converter.ToUserTime(kTimerStart + 10 * kNsecInMsec, 0),
            kHostStart + 10 * kNsecInMsec + 110'000);
  EXPECT_EQ(converter.ToUserTime(kTimerStart + 12 * kNsecInMsec, 0),
            kHostStart + 12 * kNsecInMsec + 110'000);
}

TEST(MetricsTimeSyncTest, UserClockShiftIsNotInterpolatedAcrossClockChange) {
  // ptiViewSetTimestampCallback is called between the sync points. A sample is reported in
  // one of the clocks, not in between.
  const std::vector<TimeSyncPoint> points = {
      SyncPoint(kHostStart, kTimerStart, kUserShift, 1),
      SyncPoint(kHostStart + 10 * kNsecInMsec, kTimerStart + 10 * kNsecInMsec, 0, 2)};
  SampleTimeConverter converter(points, 0);
  EXPECT_EQ(converter.ToUserTime(kTimerStart + 5 * kNsecInMsec, 0),
            kHostStart + 5 * kNsecInMsec + static_cast<uint64_t>(kUserShift));
  EXPECT_EQ(converter.ToUserTime(kTimerStart + 12 * kNsecInMsec, 0), kHostStart + 12 * kNsecInMsec);
}

namespace {
std::atomic<uint64_t> test_clock_epoch{0};
uint64_t TestClock() { return utils::GetMonotonicRawTime() + test_clock_epoch.load(); }

// Records the sync point as the profiling thread does, at host time 0
TimeSyncPoint UserClockSyncPoint(uint64_t metric_time) {
  TimeSyncPoint point = SyncPoint(0, metric_time, 0);
  EXPECT_TRUE(
      pti::metrics::MeasureUserClockShift(point.user_time_shift, point.user_clock_generation));
  return point;
}

constexpr uint64_t kEpochStep = 1000 * kNsecInSec;
// Calls of ReregisteringClock until it steps its epoch and registers itself again, as an
// application thread may do while the profiling thread measures the clock; 0: never, -1: every call
std::atomic<int> calls_until_reregistration{0};

uint64_t ReregisteringClock() {
  const int calls = calls_until_reregistration.load();
  if (calls != 0) {
    if (calls > 0) {
      calls_until_reregistration = calls - 1;
    }
    if (calls == 1 || calls < 0) {
      test_clock_epoch += kEpochStep;
      utils::SetUserTimestampFunction(ReregisteringClock);
    }
  }
  return utils::GetMonotonicRawTime() + test_clock_epoch.load();
}
}  // namespace

TEST(MetricsTimeSyncTest, UserClockShiftIsNotInterpolatedAcrossReregistration) {
  // The same function is registered again after the epoch of its clock changed: the address
  // alone cannot tell the two clocks apart
  test_clock_epoch = 0;
  utils::SetUserTimestampFunction(TestClock);
  std::vector<TimeSyncPoint> points = {UserClockSyncPoint(0)};
  test_clock_epoch = kEpochStep;
  utils::SetUserTimestampFunction(TestClock);
  points.push_back(UserClockSyncPoint(10 * kNsecInMsec));
  points.back().host_time = 10 * kNsecInMsec;
  utils::SetUserTimestampFunction(utils::GetRealTime);

  ASSERT_NE(points[0].user_clock_generation, points[1].user_clock_generation);
  const int64_t old_shift = points[0].user_time_shift;
  ASSERT_GE(points[1].user_time_shift - old_shift, static_cast<int64_t>(kEpochStep - kNsecInMsec));
  SampleTimeConverter converter(points, 0);
  EXPECT_EQ(converter.ToUserTime(5 * kNsecInMsec, 0),
            5 * kNsecInMsec + static_cast<uint64_t>(old_shift));
}

TEST(MetricsTimeSyncTest, UserClockShiftIsMeasuredForOneRegistration) {
  // The clock is registered again in the middle of the measurement of its shift: the shift and
  // the generation of the sync point are of the clock registered last
  test_clock_epoch = 0;
  calls_until_reregistration = 0;
  utils::SetUserTimestampFunction(ReregisteringClock);
  const uint64_t first_generation = utils::GetUserClock().generation;
  calls_until_reregistration = 20;
  const TimeSyncPoint point = UserClockSyncPoint(0);
  EXPECT_EQ(point.user_clock_generation, first_generation + 1);
  EXPECT_GE(point.user_time_shift, static_cast<int64_t>(kEpochStep - kNsecInMsec));

  // The clock is registered again during every measurement: no shift is measured
  calls_until_reregistration = -1;
  int64_t shift = 0;
  uint64_t generation = 0;
  EXPECT_FALSE(pti::metrics::MeasureUserClockShift(shift, generation));
  calls_until_reregistration = 0;
  utils::SetUserTimestampFunction(utils::GetRealTime);
}

TEST(MetricsTimeSyncTest, SampleTimeIsInvalidWithoutSyncPoints) {
  const std::vector<TimeSyncPoint> points;
  SampleTimeConverter converter(points, kNarrowTimerSpan);
  converter.BeginStreamerPeriod(StreamerPeriod::kNoSyncPoint);
  EXPECT_EQ(converter.ToUserTime(kTimerStart, 0), SampleTimeConverter::kInvalidTime);
  EXPECT_EQ(SampleTimeConverter::kInvalidTime, 0U);
}

TEST(MetricsTimeSyncTest, UserTimeOutOfRangeIsInvalid) {
  constexpr uint64_t kInvalid = SampleTimeConverter::kInvalidTime;
  const auto host_start = static_cast<int64_t>(kHostStart);
  // The epoch of the user clock is 5 ns after the sync point: earlier samples are before it
  const std::vector<TimeSyncPoint> after_epoch = {
      SyncPoint(kHostStart, kTimerStart, -host_start - 5)};
  SampleTimeConverter converter(after_epoch, 0);
  EXPECT_EQ(converter.ToUserTime(kTimerStart + 4, 0), kInvalid);
  EXPECT_EQ(converter.ToUserTime(kTimerStart + 6, 0), 1U);
  // The epoch is 5 ns before the sync point and the sample is earlier than the point
  const std::vector<TimeSyncPoint> before_epoch = {
      SyncPoint(kHostStart, kTimerStart, -host_start + 5)};
  SampleTimeConverter before_converter(before_epoch, 0);
  EXPECT_EQ(before_converter.ToUserTime(kTimerStart - 4, 0), 1U);
  EXPECT_EQ(before_converter.ToUserTime(kTimerStart - 6, 0), kInvalid);
  // The user time or the host time reaches the end of the range 5 ns after the sync point
  for (const auto &[host_time, shift] :
       {std::pair<uint64_t, int64_t>{UINT64_MAX - 5 - INT64_MAX, INT64_MAX},
        std::pair<uint64_t, int64_t>{UINT64_MAX - 5, 0}}) {
    const std::vector<TimeSyncPoint> points = {SyncPoint(host_time, kTimerStart, shift)};
    SampleTimeConverter end_converter(points, 0);
    EXPECT_EQ(end_converter.ToUserTime(kTimerStart + 5, 0), UINT64_MAX) << "Shift " << shift;
    EXPECT_EQ(end_converter.ToUserTime(kTimerStart + 10, 0), kInvalid) << "Shift " << shift;
  }
}

TEST(MetricsTimeSyncTest, SampleTimeIsContinuousAtSyncPoint) {
  // The interval between two sync points is not the same on the host and on the metric timer,
  // here it is 3 us longer on the metric timer. The user clock gains 10 us in the interval.
  const std::vector<TimeSyncPoint> points = {
      SyncPoint(kHostStart, kTimerStart, 0),
      SyncPoint(kHostStart + 10 * kNsecInMsec, kTimerStart + 10 * kNsecInMsec + 3'000, 10'000)};
  SampleTimeConverter converter(points, 0);
  // 1 us before the second sync point and at it: the difference is 1 us of the metric timer,
  // which is 1 us on the host as well, and 1 ns that the user clock gains in it
  const uint64_t before = converter.ToUserTime(kTimerStart + 10 * kNsecInMsec + 2'000, 0);
  const uint64_t at = converter.ToUserTime(kTimerStart + 10 * kNsecInMsec + 3'000, 0);
  EXPECT_EQ(at, kHostStart + 10 * kNsecInMsec + 10'000);
  EXPECT_EQ(at - before, 1'001U);
}

TEST(MetricsTimeSyncTest, MetricTicksAreConvertedWithoutOverflow) {
  // 10^12 ticks of a 19.2 MHz timer: ticks * 10^9 does not fit into 64 bits
  EXPECT_EQ(pti::metrics::MetricTicksToNs(1'000'000'000'000, 19'200'000), 52'083'333'333'333U);
  EXPECT_EQ(pti::metrics::ConvertTicks(1'000'000'000'000, 19'200'000, 25'000'000),
            1'302'083'333'333U);
}

TEST(MetricsTimeSyncTest, DeviceTicksAreConvertedToTheMetricTimer) {
  // PVC: the device timer runs at 12.5 MHz, the metric timer at 25 MHz with 32 valid bits.
  // Metrics Discovery reports QueryBeginTime as the 32 bits of the metric timer in ns, so a
  // device timestamp converted to the metric timer and then to ns must give the same time,
  // also with bit 31 of the device timestamp set.
  constexpr uint64_t kDeviceFrequency = 12'500'000;
  constexpr uint64_t kMetricFrequency = 25'000'000;
  constexpr uint64_t kMetricMask = (1ULL << 32) - 1;
  for (uint64_t device_ticks : {uint64_t{0x0'1234'5678}, uint64_t{0xC'FEEB'B38F}}) {
    const uint64_t query_begin_time = ((device_ticks * 2) & kMetricMask) * 40;  // 40 ns per tick
    const uint64_t metric_ticks =
        pti::metrics::ConvertTicks(device_ticks, kDeviceFrequency, kMetricFrequency);
    EXPECT_EQ(pti::metrics::MetricTicksToNs(metric_ticks & kMetricMask, kMetricFrequency),
              query_begin_time)
        << "Device ticks " << device_ticks;
  }
  EXPECT_EQ(pti::metrics::ConvertTicks(0xC'FEEB'B38F, 19'200'000, 19'200'000), 0xC'FEEB'B38FU);
}

TEST(MetricsTimeSyncTest, MetricTimerAndHostClockRunAtDifferentRates) {
  // The metric timer gains or loses 50 us per second: 500 ns in the 10 ms between two sync
  // points. Host time is interpolated between the sync points, so samples are not off by it.
  for (int64_t timer_gain_ppm : {-50, 50}) {
    SimulatedCollection collection(kNarrowTimerSpan, timer_gain_ppm);
    collection.Collect(3 * kNarrowTimerSpan);
    EXPECT_LE(collection.MaxError(), 2U)
        << "The metric timer gains " << timer_gain_ppm << " us per second";
  }
}

TEST(MetricsTimeSyncTest, NarrowTimerWrapsAroundDuringCollection) {
  SimulatedCollection collection(kNarrowTimerSpan);
  collection.Collect(3 * kNarrowTimerSpan);
  EXPECT_EQ(collection.MaxError(), 0U);
}

TEST(MetricsTimeSyncTest, CollectionIsPaused) {
  // Pauses shorter and longer than the wraparound period of the narrow timer, and within 5 ms
  // of its multiple
  const uint64_t pauses[] = {3 * kNsecInSec,
                             70 * kNsecInSec,
                             130 * kNsecInSec,
                             1000 * kNsecInSec,
                             kNarrowTimerSpan + 5 * kNsecInMsec,
                             2 * kNarrowTimerSpan - 5 * kNsecInMsec};
  for (uint64_t timer_span : {uint64_t{0}, kNarrowTimerSpan}) {
    for (uint64_t pause : pauses) {
      SimulatedCollection collection(timer_span);
      collection.Collect(kNsecInSec);
      collection.Pause(pause);
      collection.Collect(kNsecInSec);
      EXPECT_EQ(collection.MaxError(), 0U)
          << "Timer span " << timer_span << " ns, pause " << pause << " ns";
    }
  }
}

TEST(MetricsTimeSyncTest, NarrowTimerWrapsAroundDuringPauseUnnoticed) {
  // The first sample after the pause has a higher timer value than the last sample before it,
  // as if the timer has not wrapped around in between. The simulated timer wraps around 5.8 s
  // after the start, which is not within these 3.8 s and 3.9 s.
  constexpr uint64_t kSamplingInterval = 950 * kNsecInMsec;
  SimulatedCollection collection(kNarrowTimerSpan);
  collection.Collect(4 * kNsecInSec, kSamplingInterval);    // the last sample is at 3.8 s
  collection.Pause(kNarrowTimerSpan - 1050 * kNsecInMsec);  // until the span + 2.95 s
  collection.Collect(2 * kNsecInSec, kSamplingInterval);    // the first sample is at +3.9 s
  EXPECT_EQ(collection.MaxError(), 0U);
}

TEST(MetricsTimeSyncTest, NarrowTimerSampleBeforeStreamerOpenPoint) {
  // The metric timer of a sample and the timer of a sync point are not read at the same
  // moment, so the first sample of a streamer period may be a little before its sync point,
  // also before a wraparound of the timer just before the sync point
  for (uint64_t open_time : {50 * kNsecInSec, uint64_t{1'000}}) {
    std::vector<TimeSyncPoint> points;
    TimeSyncPoint open = SyncPoint(kHostStart, open_time, kUserShift);
    open.kind = TimeSyncPointKind::kStreamerOpen;
    pti::metrics::AppendTimeSyncPoint(points, open, kNarrowTimerSpan);
    SampleTimeConverter converter(points, kNarrowTimerSpan);
    converter.BeginStreamerPeriod(0);
    EXPECT_EQ(converter.ToUserTime((open_time + kNarrowTimerSpan - 5'000) % kNarrowTimerSpan, 0),
              kHostStart - 5'000 + static_cast<uint64_t>(kUserShift))
        << "Open point at " << open_time << " ns";
    EXPECT_EQ(converter.ToUserTime(open_time + kNsecInMsec, 0),
              kHostStart + kNsecInMsec + static_cast<uint64_t>(kUserShift))
        << "Open point at " << open_time << " ns";
  }
}

TEST(MetricsTimeSyncTest, NarrowTimerNoSamplesForLongerThanSpan) {
  // The streamer stays open, but the device reports no samples for longer than the span (e.g.
  // an idle device on Windows): the sync points taken meanwhile place the next samples
  for (uint64_t gap : {kNarrowTimerSpan + 10 * kNsecInSec, 3 * kNarrowTimerSpan}) {
    SimulatedCollection collection(kNarrowTimerSpan);
    collection.Open();
    collection.Run(kNsecInSec, kNsecInMsec);
    collection.Run(gap, 0);
    collection.Run(kNsecInSec, kNsecInMsec);
    collection.Close();
    EXPECT_EQ(collection.MaxError(), 0U) << "No samples for " << gap << " ns";
  }
}

TEST(MetricsTimeSyncTest, NarrowTimerStreamerOpenPointWithoutTimes) {
  // The times of the open sync point after a pause longer than the span cannot be read: the
  // samples after the pause are still in a period of their own, placed by its next sync point
  SimulatedCollection collection(kNarrowTimerSpan);
  collection.Collect(kNsecInSec);
  collection.Pause(2 * kNarrowTimerSpan + 30 * kNsecInSec);
  collection.Open(false);
  collection.Run(kNsecInSec, kNsecInMsec);
  collection.Close();
  EXPECT_EQ(collection.MaxError(), 0U);
}

TEST(MetricsTimeSyncTest, TimerSpan) {
  EXPECT_EQ(pti::metrics::TimerSpan((1ULL << 31) - 1, 19'200'000), kNarrowTimerSpan);
  EXPECT_EQ(pti::metrics::TimerSpan(UINT64_MAX, 19'200'000), 0U);
  // Timers that wrap around in centuries (56 bits, as the metric group timer of Arc B580) and
  // whose span does not fit into 64 bits of ns (63 bits) do not wrap around
  EXPECT_EQ(pti::metrics::TimerSpan((1ULL << 56) - 1, 19'200'000), 0U);
  EXPECT_EQ(pti::metrics::TimerSpan((1ULL << 63) - 1, 19'200'000), 0U);
  EXPECT_EQ(
      pti::metrics::TimerSpan((1ULL << 40) - 1, 19'200'000),
      (1ULL << 40) / 19'200'000 * kNsecInSec + (1ULL << 40) % 19'200'000 * kNsecInSec / 19'200'000);
  EXPECT_EQ(pti::metrics::TimerSpan((1ULL << 31) - 1, 0), 0U);
}

TEST(MetricsTimeSyncTest, RawDataIsSplitIntoStreamerPeriods) {
  const auto expect_period = [](const StreamerPeriod &period, size_t open_point, uint64_t begin,
                                uint64_t end) {
    EXPECT_EQ(period.open_point, open_point);
    EXPECT_EQ(period.raw_data_begin, begin);
    EXPECT_EQ(period.raw_data_end, end);
  };

  // Without sync points all data is one period
  std::vector<StreamerPeriod> periods = pti::metrics::GetStreamerPeriods({}, 300);
  ASSERT_EQ(periods.size(), 1U);
  expect_period(periods[0], StreamerPeriod::kNoSyncPoint, 0, 300);

  // No data is captured in the second period, and the last sync point is past the data
  const TimeSyncPoint periodic;
  periods = pti::metrics::GetStreamerPeriods(
      {StreamerOpenPoint(0), periodic, StreamerOpenPoint(100), StreamerOpenPoint(100), periodic,
       StreamerOpenPoint(250), StreamerOpenPoint(400)},
      300);
  ASSERT_EQ(periods.size(), 3U);
  expect_period(periods[0], 0, 0, 100);
  expect_period(periods[1], 3, 100, 250);
  expect_period(periods[2], 5, 250, 300);
}
