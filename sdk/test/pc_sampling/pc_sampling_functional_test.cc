//==============================================================
// Copyright (C) Intel Corporation
//
// SPDX-License-Identifier: MIT
// =============================================================
//
// Public-API functional tests for PC Sampling.
//
// =============================================================

#include <cstdlib>
#include <limits>
#include <memory>
#include <random>
#include <stdexcept>
#include <string>
#include <sycl/sycl.hpp>

#include "pc_sampling_test_fixture.h"

namespace {

constexpr size_t kElementCount = 1 << 22;
constexpr uint32_t kKernelLaunchCount = 256;
constexpr uint32_t kInnerIterations = 64;
constexpr uint32_t kSamplingPeriodNs = 10'000;

class PcSamplingCollectionKernel;
class PcSamplingCollectionKernelAlt;

class ScopedCollectionBufferSizeEnvironment {
 public:
  ScopedCollectionBufferSizeEnvironment() {
#if defined(_WIN32)
    char* value = nullptr;
    if (_dupenv_s(&value, nullptr, kName) != 0) {
      throw std::runtime_error("Failed to read PC sampling collection buffer environment");
    }
    std::unique_ptr<char, decltype(&std::free)> value_buffer(value, &std::free);
    if (value_buffer != nullptr) {
      saved_value_ = value_buffer.get();
      was_set_ = true;
    }
#else
    const char* value = std::getenv(kName);
    if (value != nullptr) {
      saved_value_ = value;
      was_set_ = true;
    }
#endif
  }

  ~ScopedCollectionBufferSizeEnvironment() {
    if (was_set_) {
      Set(saved_value_.c_str());
    } else {
      Unset();
    }
  }

  void Set(const char* value) {
#if defined(_WIN32)
    _putenv_s(kName, value);
#else
    setenv(kName, value, 1);
#endif
  }

  void Unset() {
#if defined(_WIN32)
    // An empty value removes the variable on Windows.
    _putenv_s(kName, "");
#else
    unsetenv(kName);
#endif
  }

 private:
  static constexpr const char* kName = "PTI_PC_SAMPLING_COLLECTION_BUFFER_SIZE";

  std::string saved_value_;
  bool was_set_ = false;
};

// Odd, so repeated multiplication never collapses the value to zero.
uint32_t RuntimeMultiplier() { return static_cast<uint32_t>(std::random_device{}()) | 1u; }

// These workloads are only intended to run long enough to generate PC samples.
void RunLargeKernelWorkload(sycl::queue& queue) {
  const uint32_t multiplier = RuntimeMultiplier();
  std::vector<uint32_t> values(kElementCount);
  for (size_t i = 0; i < values.size(); ++i) {
    values[i] = static_cast<uint32_t>(i + 1);
  }

  {
    sycl::buffer<uint32_t, 1> values_buffer(values.data(), sycl::range<1>(values.size()));
    for (uint32_t launch_index = 0; launch_index < kKernelLaunchCount; ++launch_index) {
      queue.submit([&](sycl::handler& cgh) {
        auto values_acc = values_buffer.get_access<sycl::access::mode::read_write>(cgh);
        cgh.parallel_for<PcSamplingCollectionKernel>(
            sycl::range<1>(values.size()), [=](sycl::id<1> index) {
              uint32_t value = values_acc[index];
              const uint32_t lane = static_cast<uint32_t>(index[0]);
              for (uint32_t iteration = 0; iteration < kInnerIterations; ++iteration) {
                // Some arbitrary arithmetic to generate PC samples.
                value = value * 1664525u + 1013904223u + lane + iteration;
                value ^= value >> 15;
                value *= multiplier;
              }
              values_acc[index] = value;
            });
      });
    }
  }

  queue.wait();
}

void RunAlternateKernelWorkload(sycl::queue& queue) {
  const uint32_t multiplier = RuntimeMultiplier();
  std::vector<uint32_t> values(kElementCount);
  for (size_t i = 0; i < values.size(); ++i) {
    values[i] = static_cast<uint32_t>((i % 97) + 3);
  }

  {
    sycl::buffer<uint32_t, 1> values_buffer(values.data(), sycl::range<1>(values.size()));
    for (uint32_t launch_index = 0; launch_index < kKernelLaunchCount; ++launch_index) {
      queue.submit([&](sycl::handler& cgh) {
        auto values_acc = values_buffer.get_access<sycl::access::mode::read_write>(cgh);
        cgh.parallel_for<PcSamplingCollectionKernelAlt>(
            sycl::range<1>(values.size()), [=](sycl::id<1> index) {
              uint32_t value = values_acc[index];
              const uint32_t lane = static_cast<uint32_t>(index[0]);
              for (uint32_t iteration = 0; iteration < kInnerIterations; ++iteration) {
                // Some arbitrary arithmetic to generate PC samples.
                value += (lane ^ iteration) + 0x9e3779b9u;
                value = (value << 7) | (value >> 25);
                value ^= lane * 40503u + iteration;
                value *= multiplier;
              }
              values_acc[index] = value;
            });
      });
    }
  }

  queue.wait();
}

}  // namespace

TEST_F(PcSamplingTest, EnableRejectsSecondLiveHandle) {
  pti_pc_sampling_handle_t first_handle = nullptr;
  ASSERT_PC_SAMPLING_ENABLE_EQ_OR_SKIP(&first_handle, PTI_SUCCESS);

  pti_pc_sampling_handle_t second_handle = nullptr;
  ASSERT_PC_SAMPLING_ENABLE_EQ_OR_SKIP(&second_handle, PTI_ERROR_PC_SAMPLING_ALREADY_ENABLED);
  EXPECT_EQ(second_handle, nullptr);

  EXPECT_EQ(ptiPcSamplingDisable(first_handle), PTI_SUCCESS);

  ASSERT_PC_SAMPLING_ENABLE_EQ_OR_SKIP(&second_handle, PTI_SUCCESS);
  EXPECT_NE(second_handle, nullptr);
  EXPECT_EQ(ptiPcSamplingDisable(second_handle), PTI_SUCCESS);
}

TEST_F(PcSamplingTest, RejectsDisabledHandleAfterRegistryRemoval) {
  pti_pc_sampling_handle_t handle = nullptr;
  ASSERT_PC_SAMPLING_ENABLE_EQ_OR_SKIP(&handle, PTI_SUCCESS);

  ASSERT_EQ(ptiPcSamplingDisable(handle), PTI_SUCCESS);

  EXPECT_EQ(ptiPcSamplingStartCollection(handle), PTI_ERROR_BAD_ARGUMENT);
  EXPECT_EQ(ptiPcSamplingDisable(handle), PTI_ERROR_BAD_ARGUMENT);
}

TEST_F(PcSamplingTest, IsConfiguredDeviceMatchesOnlyConfiguredDevice) {
  pti_pc_sampling_handle_t handle = nullptr;
  ASSERT_PC_SAMPLING_ENABLE_EQ_OR_SKIP(&handle, PTI_SUCCESS);

  ASSERT_EQ(ptiPcSamplingDisable(handle), PTI_SUCCESS);

  EXPECT_EQ(ptiPcSamplingStartCollection(handle), PTI_ERROR_BAD_ARGUMENT);
  EXPECT_EQ(ptiPcSamplingDisable(handle), PTI_ERROR_BAD_ARGUMENT);
}

TEST_F(PcSamplingTest, QueryApisReturnSpecificLifecycleErrors) {
  pti_pc_sampling_handle_t handle = nullptr;
  ASSERT_PC_SAMPLING_ENABLE_EQ_OR_SKIP(&handle, PTI_SUCCESS);
  ASSERT_NE(handle, nullptr);

  ASSERT_EQ(ptiPcSamplingConfigure(handle, nullptr, 0, 0), PTI_SUCCESS);

  size_t kernel_count = 0;
  EXPECT_EQ(ptiPcSamplingGetObservedKernelHandles(handle, nullptr, nullptr, &kernel_count),
            PTI_ERROR_PC_SAMPLING_NOT_STOPPED);

  pti_pc_sampling_kernel_info_t kernel_info{};
  kernel_info._struct_size = sizeof(kernel_info);
  EXPECT_EQ(ptiPcSamplingGetObservedKernelInfo(handle, nullptr, 1, &kernel_info),
            PTI_ERROR_PC_SAMPLING_NOT_STOPPED);
  EXPECT_EQ(ptiPcSamplingGetSamplesPerInstruction(handle, nullptr, 1, nullptr, 0, nullptr, 0),
            PTI_ERROR_PC_SAMPLING_NOT_STOPPED);

  ASSERT_EQ(ptiPcSamplingStartCollection(handle), PTI_SUCCESS);

  EXPECT_EQ(ptiPcSamplingGetObservedKernelHandles(handle, nullptr, nullptr, &kernel_count),
            PTI_ERROR_PC_SAMPLING_NOT_STOPPED);
  EXPECT_EQ(ptiPcSamplingGetObservedKernelInfo(handle, nullptr, 1, &kernel_info),
            PTI_ERROR_PC_SAMPLING_NOT_STOPPED);
  EXPECT_EQ(ptiPcSamplingGetSamplesPerInstruction(handle, nullptr, 1, nullptr, 0, nullptr, 0),
            PTI_ERROR_PC_SAMPLING_NOT_STOPPED);

  EXPECT_EQ(ptiPcSamplingDisable(handle), PTI_SUCCESS);
}

//-----------------------------------------------------------------------------
// Empty Query Tests
//-----------------------------------------------------------------------------

TEST_F(PcSamplingTest, LifecycleSupportsEmptyQueries) {
  ScopedCollectionBufferSizeEnvironment environment;
  environment.Unset();

  pti_pc_sampling_handle_t handle = nullptr;
  ASSERT_PC_SAMPLING_ENABLE_EQ_OR_SKIP(&handle, PTI_SUCCESS);

  size_t buffer_size = 0;
  EXPECT_EQ(ptiPcSamplingQueryCollectionBufferSize(handle, nullptr), PTI_ERROR_BAD_ARGUMENT);
  ASSERT_EQ(ptiPcSamplingQueryCollectionBufferSize(handle, &buffer_size), PTI_SUCCESS);
  EXPECT_GT(buffer_size, 0u);
  EXPECT_EQ(ptiPcSamplingSetCollectionBufferSize(handle, buffer_size), PTI_SUCCESS);

  size_t device_count = devices_.size() > 0 ? 1 : 0;
  pti_device_handle_t device_handle[1] = {
      (devices_.size() > 0) ? reinterpret_cast<pti_device_handle_t>(devices_[0]) : nullptr};
  ASSERT_EQ(ptiPcSamplingConfigure(handle, device_handle, device_count, 0), PTI_SUCCESS);
  EXPECT_EQ(ptiPcSamplingSetCollectionBufferSize(handle, buffer_size), PTI_SUCCESS);
  // No kernels profiled, we expect a valid, empty results.
  ASSERT_EQ(ptiPcSamplingStartCollection(handle), PTI_SUCCESS);
  EXPECT_EQ(ptiPcSamplingSetCollectionBufferSize(handle, buffer_size),
            PTI_ERROR_PC_SAMPLING_ALREADY_STARTED);
  ASSERT_TRUE(IsStopSuccess(ptiPcSamplingStopCollection(handle)));
  EXPECT_EQ(ptiPcSamplingSetCollectionBufferSize(handle, buffer_size),
            PTI_ERROR_PC_SAMPLING_ALREADY_STOPPED);

  // After a real collection the stall-reason table is derived from the
  // EuStallSampling metric group and must be non-empty.
  size_t reason_count = 0;
  EXPECT_EQ(ptiPcSamplingGetStallReasons(handle, nullptr, &reason_count), PTI_SUCCESS);
  EXPECT_GT(reason_count, 0u);

  size_t profiled_device_count = 0;
  ASSERT_EQ(ptiPcSamplingGetProfiledDevices(handle, nullptr, &profiled_device_count), PTI_SUCCESS);
  ASSERT_EQ(profiled_device_count, 1u);

  size_t kernel_count = 1;
  EXPECT_EQ(ptiPcSamplingGetObservedKernelHandles(handle, device_handle[0], nullptr, &kernel_count),
            PTI_SUCCESS);
  EXPECT_EQ(kernel_count, 0u);

  pti_pc_sampling_device_status_t device_status{};
  device_status._struct_size = sizeof(device_status);
  EXPECT_EQ(ptiPcSamplingGetDeviceStatus(handle, device_handle[0], &device_status), PTI_SUCCESS);
  EXPECT_EQ(device_status._device, device_handle[0]);
  EXPECT_EQ(device_status._samples_dropped, 0u);
  EXPECT_EQ(device_status._total_sample_count, 0u);
  EXPECT_EQ(device_status._total_pc_count, 0u);

  kernel_count = 10;
  EXPECT_EQ(ptiPcSamplingGetObservedKernelHandles(handle, device_handle[0], nullptr, &kernel_count),
            PTI_SUCCESS);
  EXPECT_EQ(kernel_count, 0u);

  EXPECT_EQ(ptiPcSamplingDisable(handle), PTI_SUCCESS);
}

TEST_F(PcSamplingTest, RejectsInvalidOrdering) {
  pti_pc_sampling_handle_t handle = nullptr;
  ASSERT_PC_SAMPLING_ENABLE_EQ_OR_SKIP(&handle, PTI_SUCCESS);

  // Configuration is optional, so only stopping is invalid on a freshly enabled handle.
  EXPECT_EQ(ptiPcSamplingStopCollection(handle), PTI_ERROR_PC_SAMPLING_NOT_STARTED);

  pti_device_handle_t device_handle[1] = {reinterpret_cast<pti_device_handle_t>(devices_.front())};
  EXPECT_EQ(ptiPcSamplingConfigure(handle, device_handle, 0, 0), PTI_ERROR_BAD_ARGUMENT);

  ASSERT_EQ(ptiPcSamplingConfigure(handle, device_handle, 1, 0), PTI_SUCCESS);

  size_t device_count = 0;
  EXPECT_EQ(ptiPcSamplingGetProfiledDevices(handle, nullptr, &device_count),
            PTI_ERROR_PC_SAMPLING_NOT_STOPPED);

  EXPECT_EQ(ptiPcSamplingConfigure(handle, device_handle, 1, 0),
            PTI_ERROR_PC_SAMPLING_ALREADY_CONFIGURED);

  ASSERT_EQ(ptiPcSamplingStartCollection(handle), PTI_SUCCESS);
  EXPECT_EQ(ptiPcSamplingConfigure(handle, nullptr, 0, 0),
            PTI_ERROR_PC_SAMPLING_ALREADY_CONFIGURED);
  EXPECT_EQ(ptiPcSamplingStartCollection(handle), PTI_ERROR_PC_SAMPLING_ALREADY_STARTED);
  EXPECT_EQ(ptiPcSamplingGetProfiledDevices(handle, nullptr, &device_count),
            PTI_ERROR_PC_SAMPLING_NOT_STOPPED);

  ASSERT_TRUE(IsStopSuccess(ptiPcSamplingStopCollection(handle)));
  EXPECT_EQ(ptiPcSamplingStopCollection(handle), PTI_ERROR_PC_SAMPLING_ALREADY_STOPPED);
  EXPECT_EQ(ptiPcSamplingConfigure(handle, nullptr, 0, 0),
            PTI_ERROR_PC_SAMPLING_ALREADY_CONFIGURED);
  EXPECT_EQ(ptiPcSamplingStartCollection(handle), PTI_ERROR_PC_SAMPLING_ALREADY_STOPPED);

  EXPECT_EQ(ptiPcSamplingDisable(handle), PTI_SUCCESS);
}

//-----------------------------------------------------------------------------
// Optional Configuration Tests
//-----------------------------------------------------------------------------

TEST_F(PcSamplingTest, StartAppliesDefaultConfigurationWhenConfigureSkipped) {
  pti_pc_sampling_handle_t handle = nullptr;
  ASSERT_PC_SAMPLING_ENABLE_EQ_OR_SKIP(&handle, PTI_SUCCESS);
  ASSERT_NE(handle, nullptr);

  // enable -> start, without any ptiPcSamplingConfigure call.
  ASSERT_EQ(ptiPcSamplingStartCollection(handle), PTI_SUCCESS);

  // The implicit configuration owns the handle from now on, exactly like an explicit one.
  EXPECT_EQ(ptiPcSamplingConfigure(handle, nullptr, 0, 0),
            PTI_ERROR_PC_SAMPLING_ALREADY_CONFIGURED);
  EXPECT_EQ(ptiPcSamplingStartCollection(handle), PTI_ERROR_PC_SAMPLING_ALREADY_STARTED);

  ASSERT_TRUE(IsStopSuccess(ptiPcSamplingStopCollection(handle)));
  EXPECT_EQ(ptiPcSamplingConfigure(handle, nullptr, 0, 0),
            PTI_ERROR_PC_SAMPLING_ALREADY_CONFIGURED);

  // Results queries must be valid on the default configuration, the same way they are
  // after an explicitly configured collection.
  size_t reason_count = 0;
  EXPECT_EQ(ptiPcSamplingGetStallReasons(handle, nullptr, &reason_count), PTI_SUCCESS);
  EXPECT_GT(reason_count, 0u);

  size_t profiled_device_count = 0;
  ASSERT_EQ(ptiPcSamplingGetProfiledDevices(handle, nullptr, &profiled_device_count), PTI_SUCCESS);
  ASSERT_EQ(profiled_device_count, 1u);
  pti_device_handle_t profiled_device = nullptr;
  ASSERT_EQ(ptiPcSamplingGetProfiledDevices(handle, &profiled_device, &profiled_device_count),
            PTI_SUCCESS);
  ASSERT_NE(profiled_device, nullptr);

  // No workload ran, so a valid and empty result set is expected.
  size_t kernel_count = 0;
  EXPECT_EQ(ptiPcSamplingGetObservedKernelHandles(handle, profiled_device, nullptr, &kernel_count),
            PTI_SUCCESS);
  EXPECT_EQ(kernel_count, 0u);

  EXPECT_EQ(ptiPcSamplingDisable(handle), PTI_SUCCESS);
}

TEST_F(PcSamplingTest, CollectsDataWhenConfigureSkipped) {
  sycl::queue queue = sycl::queue(sycl::gpu_selector_v, sycl::property::queue::in_order{});

  pti_pc_sampling_handle_t handle = nullptr;
  ASSERT_PC_SAMPLING_ENABLE_EQ_OR_SKIP(&handle, PTI_SUCCESS);
  ASSERT_NE(handle, nullptr);

  ASSERT_EQ(ptiPcSamplingStartCollection(handle), PTI_SUCCESS);
  RunLargeKernelWorkload(queue);
  ASSERT_PC_SAMPLING_STOP_SUCCESS(handle);

  size_t device_count = 0;
  ASSERT_EQ(ptiPcSamplingGetProfiledDevices(handle, nullptr, &device_count), PTI_SUCCESS);
  ASSERT_EQ(device_count, 1u);
  std::vector<pti_device_handle_t> profiled_devices(device_count);
  ASSERT_EQ(ptiPcSamplingGetProfiledDevices(handle, profiled_devices.data(), &device_count),
            PTI_SUCCESS);
  pti_device_handle_t device = profiled_devices[0];

  size_t reason_count = 0;
  ASSERT_EQ(ptiPcSamplingGetStallReasons(handle, nullptr, &reason_count), PTI_SUCCESS);
  ASSERT_GT(reason_count, 0u);

  pti_pc_sampling_device_status_t device_status{};
  device_status._struct_size = sizeof(device_status);
  ASSERT_EQ(ptiPcSamplingGetDeviceStatus(handle, device, &device_status), PTI_SUCCESS);
  EXPECT_GT(device_status._total_sample_count, 0u);
  EXPECT_GT(device_status._total_pc_count, 0u);

  size_t kernel_count = 0;
  ASSERT_EQ(ptiPcSamplingGetObservedKernelHandles(handle, device, nullptr, &kernel_count),
            PTI_SUCCESS);
  ASSERT_EQ(kernel_count, 1u);
  std::vector<uint64_t> kernel_handles(kernel_count);
  ASSERT_EQ(
      ptiPcSamplingGetObservedKernelHandles(handle, device, kernel_handles.data(), &kernel_count),
      PTI_SUCCESS);

  pti_pc_sampling_kernel_info_t kernel_info{};
  kernel_info._struct_size = sizeof(kernel_info);
  std::vector<uint64_t> kernel_aggregated_samples(reason_count, 0);
  kernel_info._aggregated_samples = kernel_aggregated_samples.data();
  ASSERT_EQ(ptiPcSamplingGetObservedKernelInfo(handle, device, kernel_handles[0], &kernel_info),
            PTI_SUCCESS);
  EXPECT_EQ(kernel_info._reason_count, reason_count);
  EXPECT_NE(kernel_info._kernel_name, nullptr);
  EXPECT_GT(kernel_info._instructions_with_samples_count, 0u);
  EXPECT_TRUE(std::any_of(kernel_aggregated_samples.begin(), kernel_aggregated_samples.end(),
                          [](uint64_t value) { return value != 0; }));

  EXPECT_EQ(ptiPcSamplingDisable(handle), PTI_SUCCESS);
}

TEST_F(PcSamplingTest, CollectsDataWithEnvironmentConfiguredCollectionBuffer) {
  sycl::queue queue = sycl::queue(sycl::gpu_selector_v, sycl::property::queue::in_order{});

  ScopedCollectionBufferSizeEnvironment environment;
  environment.Set("2048");

  pti_pc_sampling_handle_t handle = nullptr;
  ASSERT_PC_SAMPLING_ENABLE_EQ_OR_SKIP(&handle, PTI_SUCCESS);

  size_t effective_buffer_size = 0;
  ASSERT_EQ(ptiPcSamplingQueryCollectionBufferSize(handle, &effective_buffer_size), PTI_SUCCESS);
  ASSERT_EQ(effective_buffer_size, 2048u);
  ASSERT_EQ(ptiPcSamplingConfigure(handle, nullptr, 0, 0), PTI_SUCCESS);

  ASSERT_EQ(ptiPcSamplingStartCollection(handle), PTI_SUCCESS);
  RunLargeKernelWorkload(queue);
  ASSERT_EQ(ptiPcSamplingStopCollection(handle), PTI_SUCCESS);

  size_t device_count = 0;
  ASSERT_EQ(ptiPcSamplingGetProfiledDevices(handle, nullptr, &device_count), PTI_SUCCESS);
  ASSERT_EQ(device_count, 1u);
  pti_device_handle_t device = nullptr;
  ASSERT_EQ(ptiPcSamplingGetProfiledDevices(handle, &device, &device_count), PTI_SUCCESS);
  ASSERT_NE(device, nullptr);

  pti_pc_sampling_device_status_t device_status{};
  device_status._struct_size = sizeof(device_status);
  ASSERT_EQ(ptiPcSamplingGetDeviceStatus(handle, device, &device_status), PTI_SUCCESS);
  EXPECT_GT(device_status._total_sample_count, 0u);
  EXPECT_GT(device_status._total_pc_count, 0u);

  size_t reason_count = 0;
  ASSERT_EQ(ptiPcSamplingGetStallReasons(handle, nullptr, &reason_count), PTI_SUCCESS);
  ASSERT_GT(reason_count, 0u);

  size_t kernel_count = 0;
  ASSERT_EQ(ptiPcSamplingGetObservedKernelHandles(handle, device, nullptr, &kernel_count),
            PTI_SUCCESS);
  ASSERT_EQ(kernel_count, 1u);
  uint64_t kernel_handle = 0;
  ASSERT_EQ(ptiPcSamplingGetObservedKernelHandles(handle, device, &kernel_handle, &kernel_count),
            PTI_SUCCESS);

  pti_pc_sampling_kernel_info_t kernel_info{};
  kernel_info._struct_size = sizeof(kernel_info);
  std::vector<uint64_t> aggregated_samples(reason_count, 0);
  kernel_info._aggregated_samples = aggregated_samples.data();
  ASSERT_EQ(ptiPcSamplingGetObservedKernelInfo(handle, device, kernel_handle, &kernel_info),
            PTI_SUCCESS);
  ASSERT_GT(kernel_info._instructions_with_samples_count, 0u);
  EXPECT_TRUE(std::any_of(aggregated_samples.begin(), aggregated_samples.end(),
                          [](uint64_t value) { return value != 0; }));

  std::vector<pti_pc_sampling_instruction_t> instructions(
      kernel_info._instructions_with_samples_count);
  std::vector<uint64_t> samples(kernel_info._instructions_with_samples_count * reason_count, 0);
  ASSERT_EQ(
      ptiPcSamplingGetSamplesPerInstruction(handle, device, kernel_handle, instructions.data(),
                                            instructions.size(), samples.data(), samples.size()),
      PTI_SUCCESS);
  EXPECT_TRUE(
      std::any_of(samples.begin(), samples.end(), [](uint64_t value) { return value != 0; }));

  EXPECT_EQ(ptiPcSamplingDisable(handle), PTI_SUCCESS);
}

TEST_F(PcSamplingTest, CollectsDataWithApiConfiguredCollectionBuffer) {
  sycl::queue queue = sycl::queue(sycl::gpu_selector_v, sycl::property::queue::in_order{});

  ScopedCollectionBufferSizeEnvironment environment;
  environment.Unset();

  pti_pc_sampling_handle_t handle = nullptr;
  ASSERT_PC_SAMPLING_ENABLE_EQ_OR_SKIP(&handle, PTI_SUCCESS);

  ASSERT_EQ(ptiPcSamplingSetCollectionBufferSize(handle, 2048), PTI_SUCCESS);
  size_t effective_buffer_size = 0;
  ASSERT_EQ(ptiPcSamplingQueryCollectionBufferSize(handle, &effective_buffer_size), PTI_SUCCESS);
  ASSERT_EQ(effective_buffer_size, 2048u);

  ASSERT_EQ(ptiPcSamplingStartCollection(handle), PTI_SUCCESS);
  environment.Set("1024");
  ASSERT_EQ(ptiPcSamplingQueryCollectionBufferSize(handle, &effective_buffer_size), PTI_SUCCESS);
  EXPECT_EQ(effective_buffer_size, 2048u);

  RunLargeKernelWorkload(queue);
  ASSERT_EQ(ptiPcSamplingStopCollection(handle), PTI_SUCCESS);
  ASSERT_EQ(ptiPcSamplingQueryCollectionBufferSize(handle, &effective_buffer_size), PTI_SUCCESS);
  EXPECT_EQ(effective_buffer_size, 2048u);

  size_t device_count = 0;
  ASSERT_EQ(ptiPcSamplingGetProfiledDevices(handle, nullptr, &device_count), PTI_SUCCESS);
  ASSERT_EQ(device_count, 1u);
  pti_device_handle_t device = nullptr;
  ASSERT_EQ(ptiPcSamplingGetProfiledDevices(handle, &device, &device_count), PTI_SUCCESS);
  ASSERT_NE(device, nullptr);

  pti_pc_sampling_device_status_t device_status{};
  device_status._struct_size = sizeof(device_status);
  ASSERT_EQ(ptiPcSamplingGetDeviceStatus(handle, device, &device_status), PTI_SUCCESS);
  EXPECT_GT(device_status._total_sample_count, 0u);
  EXPECT_GT(device_status._total_pc_count, 0u);

  EXPECT_EQ(ptiPcSamplingDisable(handle), PTI_SUCCESS);
}

TEST_F(PcSamplingTest, CollectionBufferEnvironmentControlsEffectiveSize) {
  ScopedCollectionBufferSizeEnvironment environment;
  environment.Unset();

  pti_pc_sampling_handle_t handle = nullptr;
  ASSERT_PC_SAMPLING_ENABLE_EQ_OR_SKIP(&handle, PTI_SUCCESS);

  size_t buffer_size = 0;
  ASSERT_EQ(ptiPcSamplingQueryCollectionBufferSize(handle, &buffer_size), PTI_SUCCESS);
  const size_t default_buffer_size = buffer_size;
  ASSERT_GT(default_buffer_size, 0u);

  // Invalid sizes are rejected and leave the effective size unchanged.
  EXPECT_EQ(ptiPcSamplingSetCollectionBufferSize(nullptr, 2048), PTI_ERROR_BAD_ARGUMENT);
  EXPECT_EQ(ptiPcSamplingSetCollectionBufferSize(handle, 0), PTI_ERROR_BAD_ARGUMENT);
  EXPECT_EQ(ptiPcSamplingSetCollectionBufferSize(handle, 63), PTI_ERROR_BAD_ARGUMENT);
  EXPECT_EQ(ptiPcSamplingSetCollectionBufferSize(handle, 65), PTI_ERROR_BAD_ARGUMENT);
  EXPECT_EQ(ptiPcSamplingSetCollectionBufferSize(handle, 1025), PTI_ERROR_BAD_ARGUMENT);
  EXPECT_EQ(ptiPcSamplingSetCollectionBufferSize(handle, 64 * 1024 * 1024 + 64),
            PTI_ERROR_BAD_ARGUMENT);
  EXPECT_EQ(ptiPcSamplingSetCollectionBufferSize(handle, (std::numeric_limits<size_t>::max)() - 63),
            PTI_ERROR_BAD_ARGUMENT);
  ASSERT_EQ(ptiPcSamplingQueryCollectionBufferSize(handle, &buffer_size), PTI_SUCCESS);
  EXPECT_EQ(buffer_size, default_buffer_size);

  // Without the environment variable, the API sets the effective size.
  ASSERT_EQ(ptiPcSamplingSetCollectionBufferSize(handle, 2048), PTI_SUCCESS);
  ASSERT_EQ(ptiPcSamplingQueryCollectionBufferSize(handle, &buffer_size), PTI_SUCCESS);
  EXPECT_EQ(buffer_size, 2048u);

  // A valid environment value overrides the API value.
  environment.Set("1024");
  ASSERT_EQ(ptiPcSamplingQueryCollectionBufferSize(handle, &buffer_size), PTI_SUCCESS);
  EXPECT_EQ(buffer_size, 1024u);

  ASSERT_EQ(ptiPcSamplingSetCollectionBufferSize(handle, 4096),
            PTI_WARN_PC_SAMPLING_BUFFER_SIZE_OVERRIDDEN_BY_ENV);
  ASSERT_EQ(ptiPcSamplingQueryCollectionBufferSize(handle, &buffer_size), PTI_SUCCESS);
  EXPECT_EQ(buffer_size, 1024u);

  environment.Set("67108864");
  ASSERT_EQ(ptiPcSamplingQueryCollectionBufferSize(handle, &buffer_size), PTI_SUCCESS);
  EXPECT_EQ(buffer_size, 64u * 1024 * 1024);

  environment.Set("64");
  ASSERT_EQ(ptiPcSamplingQueryCollectionBufferSize(handle, &buffer_size), PTI_SUCCESS);
  EXPECT_EQ(buffer_size, 64u);

  // Invalid environment values are ignored in favor of the API value.
  constexpr const char* kInvalidValues[] = {"",
                                            "0",
                                            "63",
                                            "1025",
                                            "67108928",
                                            "-1",
                                            " -64",
                                            "+1024",
                                            " 1024",
                                            "1024 ",
                                            "1k",
                                            "18446744073709551552",
                                            "99999999999999999999999"};
  for (const char* invalid_value : kInvalidValues) {
    SCOPED_TRACE(invalid_value);
    environment.Set(invalid_value);
    ASSERT_EQ(ptiPcSamplingQueryCollectionBufferSize(handle, &buffer_size), PTI_SUCCESS);
    EXPECT_EQ(buffer_size, 2048u);
  }

  ASSERT_EQ(ptiPcSamplingSetCollectionBufferSize(handle, 8192), PTI_SUCCESS);
  environment.Unset();
  ASSERT_EQ(ptiPcSamplingQueryCollectionBufferSize(handle, &buffer_size), PTI_SUCCESS);
  EXPECT_EQ(buffer_size, 8192u);

  ASSERT_EQ(ptiPcSamplingSetCollectionBufferSize(handle, 64), PTI_SUCCESS);
  ASSERT_EQ(ptiPcSamplingQueryCollectionBufferSize(handle, &buffer_size), PTI_SUCCESS);
  EXPECT_EQ(buffer_size, 64u);

  EXPECT_EQ(ptiPcSamplingDisable(handle), PTI_SUCCESS);
}

TEST_F(PcSamplingTest, ReturnsEmptyAllDeviceQueryAfterStoppedCollection) {
  pti_pc_sampling_handle_t handle = nullptr;
  ASSERT_PC_SAMPLING_ENABLE_EQ_OR_SKIP(&handle, PTI_SUCCESS);
  ASSERT_NE(handle, nullptr);
  size_t device_count = devices_.size() > 0 ? 1 : 0;
  pti_device_handle_t device_handle[1] = {
      (devices_.size() > 0) ? reinterpret_cast<pti_device_handle_t>(devices_[0]) : nullptr};
  ASSERT_EQ(ptiPcSamplingConfigure(handle, device_handle, device_count, 0), PTI_SUCCESS);

  ASSERT_EQ(ptiPcSamplingStartCollection(handle), PTI_SUCCESS);
  ASSERT_TRUE(IsStopSuccess(ptiPcSamplingStopCollection(handle)));

  size_t profiled_device_count = 1;
  EXPECT_EQ(ptiPcSamplingGetProfiledDevices(handle, nullptr, &profiled_device_count), PTI_SUCCESS);
  EXPECT_EQ(profiled_device_count, 1u);

  EXPECT_EQ(ptiPcSamplingDisable(handle), PTI_SUCCESS);
}

TEST_F(PcSamplingTest, ReturnsConfiguredDeviceAfterStoppedCollection) {
  pti_pc_sampling_handle_t handle = nullptr;
  ASSERT_PC_SAMPLING_ENABLE_EQ_OR_SKIP(&handle, PTI_SUCCESS);

  pti_device_handle_t device_handle[1] = {reinterpret_cast<pti_device_handle_t>(devices_.front())};
  ASSERT_EQ(ptiPcSamplingConfigure(handle, device_handle, 1, 0), PTI_SUCCESS);
  ASSERT_EQ(ptiPcSamplingStartCollection(handle), PTI_SUCCESS);
  ASSERT_TRUE(IsStopSuccess(ptiPcSamplingStopCollection(handle)));

  size_t profiled_device_count = 1;
  EXPECT_EQ(ptiPcSamplingGetProfiledDevices(handle, nullptr, &profiled_device_count), PTI_SUCCESS);
  EXPECT_EQ(profiled_device_count, 1u);

  EXPECT_EQ(ptiPcSamplingDisable(handle), PTI_SUCCESS);
}

TEST_F(PcSamplingTest, AggregatesPerKernelAndPerInstructionData) {
  sycl::queue queue = sycl::queue(sycl::gpu_selector_v, sycl::property::queue::in_order{});

  pti_pc_sampling_handle_t handle = nullptr;
  ASSERT_PC_SAMPLING_ENABLE_EQ_OR_SKIP(&handle, PTI_SUCCESS);
  ASSERT_NE(handle, nullptr);
  ASSERT_EQ(ptiPcSamplingConfigure(handle, nullptr, 0, kSamplingPeriodNs), PTI_SUCCESS);

  ASSERT_EQ(ptiPcSamplingStartCollection(handle), PTI_SUCCESS);
  RunLargeKernelWorkload(queue);
  ASSERT_PC_SAMPLING_STOP_SUCCESS(handle);

  // Profiled device.
  size_t device_count = 0;
  ASSERT_EQ(ptiPcSamplingGetProfiledDevices(handle, nullptr, &device_count), PTI_SUCCESS);
  ASSERT_EQ(device_count, 1u);
  std::vector<pti_device_handle_t> profiled_devices(device_count);
  ASSERT_EQ(ptiPcSamplingGetProfiledDevices(handle, profiled_devices.data(), &device_count),
            PTI_SUCCESS);
  pti_device_handle_t device = profiled_devices[0];

  // Stall reasons (two-call pattern).
  size_t reason_count = 0;
  ASSERT_EQ(ptiPcSamplingGetStallReasons(handle, nullptr, &reason_count), PTI_SUCCESS);
  ASSERT_GT(reason_count, 0u);
  std::vector<pti_pc_sampling_stall_reason_info_t> reasons(reason_count);
  for (auto& reason : reasons) {
    reason._struct_size = sizeof(pti_pc_sampling_stall_reason_info_t);
  }
  size_t filled_reason_count = reason_count;
  ASSERT_EQ(ptiPcSamplingGetStallReasons(handle, reasons.data(), &filled_reason_count),
            PTI_SUCCESS);
  EXPECT_EQ(filled_reason_count, reason_count);
  for (const auto& reason : reasons) {
    EXPECT_NE(reason._name, nullptr);
    EXPECT_NE(reason._description, nullptr);
  }

  // Device totals.
  pti_pc_sampling_device_status_t device_status{};
  device_status._struct_size = sizeof(device_status);
  ASSERT_EQ(ptiPcSamplingGetDeviceStatus(handle, device, &device_status), PTI_SUCCESS);
  ASSERT_GT(device_status._total_sample_count, 0u);
  ASSERT_GT(device_status._total_pc_count, 0u);

  // Observed kernels (two-call pattern).
  size_t kernel_count = 0;
  ASSERT_EQ(ptiPcSamplingGetObservedKernelHandles(handle, device, nullptr, &kernel_count),
            PTI_SUCCESS);
  ASSERT_EQ(kernel_count, 1u);
  std::vector<uint64_t> kernel_handles(kernel_count);
  size_t filled_kernel_count = kernel_count;
  ASSERT_EQ(ptiPcSamplingGetObservedKernelHandles(handle, device, kernel_handles.data(),
                                                  &filled_kernel_count),
            PTI_SUCCESS);
  EXPECT_EQ(filled_kernel_count, kernel_count);

  uint64_t device_total_pc_count = 0;
  uint64_t summed_kernel_samples = 0;
  std::vector<const char*> returned_kernel_names;
  std::vector<std::string> expected_kernel_names;
  for (uint64_t kernel_handle : kernel_handles) {
    pti_pc_sampling_kernel_info_t kernel_info{};
    kernel_info._struct_size = sizeof(kernel_info);
    std::vector<uint64_t> kernel_aggregated_samples(reason_count, 0);
    kernel_info._aggregated_samples = kernel_aggregated_samples.data();
    ASSERT_EQ(ptiPcSamplingGetObservedKernelInfo(handle, device, kernel_handle, &kernel_info),
              PTI_SUCCESS);
    EXPECT_EQ(kernel_info._device, device);
    EXPECT_EQ(kernel_info._kernel_handle, kernel_handle);
    ASSERT_NE(kernel_info._kernel_name, nullptr)
        << "Kernel name is null for kernel handle: " << kernel_handle;

    // Kernel name must end with the expected suffix and must be demangled.
    const std::string kernel_name = kernel_info._kernel_name;
    EXPECT_FALSE(kernel_name.empty())
        << "Kernel name is empty for kernel handle: " << kernel_handle;

    // TODO(PTI-358): Figure out if demangling can be supported on Windows.
#if !defined(_WIN32)
    constexpr char kExpectedKernelName[] = "PcSamplingCollectionKernel";
    constexpr size_t expected_kernel_name_length = sizeof(kExpectedKernelName) - 1;
    ASSERT_GE(kernel_name.size(), expected_kernel_name_length)
        << "Kernel name is shorter than expected suffix: " << kernel_name;
    const size_t expected_kernel_name_offset = kernel_name.size() - expected_kernel_name_length;
    const int suffix_compare_result = kernel_name.compare(
        expected_kernel_name_offset, expected_kernel_name_length, kExpectedKernelName);
    EXPECT_EQ(suffix_compare_result, 0)
        << "Kernel name does not end with expected suffix: " << kernel_name;
    EXPECT_NE(kernel_name.rfind("_Z", 0), 0u) << "Kernel name is not demangled: " << kernel_name;
#endif

    returned_kernel_names.push_back(kernel_info._kernel_name);
    expected_kernel_names.push_back(kernel_name);

    EXPECT_EQ(kernel_info._reason_count, reason_count);
    EXPECT_GT(kernel_info._instructions_with_samples_count, 0u);

    const uint64_t kernel_aggregate_total = std::accumulate(
        kernel_aggregated_samples.begin(), kernel_aggregated_samples.end(), uint64_t{0});
    summed_kernel_samples += kernel_aggregate_total;
    device_total_pc_count += kernel_info._instructions_with_samples_count;

    // Per-instruction data.
    const size_t instruction_count = kernel_info._instructions_with_samples_count;
    std::vector<pti_pc_sampling_instruction_t> instructions(instruction_count);
    std::vector<uint64_t> samples(instruction_count * reason_count, 0);
    ASSERT_EQ(
        ptiPcSamplingGetSamplesPerInstruction(handle, device, kernel_handle, instructions.data(),
                                              instructions.size(), samples.data(), samples.size()),
        PTI_SUCCESS);

    // Source correlation is currently not implemented.
    for (const auto& instruction : instructions) {
      EXPECT_EQ(instruction._source_info, nullptr);
    }

    // Per-instruction reason sums must equal the kernel aggregate per reason.
    std::vector<uint64_t> reconstructed(reason_count, 0);
    for (size_t i = 0; i < instruction_count; ++i) {
      bool has_non_zero_sample = false;
      for (size_t j = 0; j < reason_count; ++j) {
        const uint64_t sample_count = samples[i * reason_count + j];
        reconstructed[j] += sample_count;
        has_non_zero_sample = has_non_zero_sample || sample_count != 0;
      }
      EXPECT_TRUE(has_non_zero_sample);
    }
    for (size_t j = 0; j < reason_count; ++j) {
      EXPECT_EQ(reconstructed[j], kernel_aggregated_samples[j]);
    }
  }

  // Sum over kernels must match the device total sample count.
  EXPECT_EQ(summed_kernel_samples, device_status._total_sample_count);
  // Per-kernel instruction counts sum to the device unique-PC count (one bucket
  // per unique mapped PC).
  EXPECT_EQ(device_total_pc_count, device_status._total_pc_count);

  EXPECT_EQ(ptiPcSamplingDisable(handle), PTI_SUCCESS);

  ASSERT_EQ(returned_kernel_names.size(), expected_kernel_names.size());
  for (size_t index = 0; index < returned_kernel_names.size(); ++index) {
    ASSERT_NE(returned_kernel_names[index], nullptr)
        << "Kernel name at index " << index << " is null after ptiPcSamplingDisable";
    EXPECT_STREQ(returned_kernel_names[index], expected_kernel_names[index].c_str())
        << "Kernel name at index " << index
        << " does not match expected after ptiPcSamplingDisable";
  }
}

TEST_F(PcSamplingTest, DistinctKernelsEachExposeStallReasonData) {
  sycl::queue queue = sycl::queue(sycl::gpu_selector_v, sycl::property::queue::in_order{});

  ScopedCollectionBufferSizeEnvironment environment;
  environment.Unset();

  pti_pc_sampling_handle_t handle = nullptr;
  ASSERT_PC_SAMPLING_ENABLE_EQ_OR_SKIP(&handle, PTI_SUCCESS);
  ASSERT_EQ(ptiPcSamplingSetCollectionBufferSize(handle, 1024 * 1024), PTI_SUCCESS);
  ASSERT_EQ(ptiPcSamplingConfigure(handle, nullptr, 0, kSamplingPeriodNs), PTI_SUCCESS);

  ASSERT_EQ(ptiPcSamplingStartCollection(handle), PTI_SUCCESS);
  RunLargeKernelWorkload(queue);
  RunAlternateKernelWorkload(queue);
  ASSERT_PC_SAMPLING_STOP_SUCCESS(handle);

  size_t reason_count = 0;
  ASSERT_EQ(ptiPcSamplingGetStallReasons(handle, nullptr, &reason_count), PTI_SUCCESS);
  ASSERT_GT(reason_count, 0u);

  size_t device_count = 1;
  std::vector<pti_device_handle_t> profiled_devices(1);
  ASSERT_EQ(ptiPcSamplingGetProfiledDevices(handle, profiled_devices.data(), &device_count),
            PTI_SUCCESS);
  pti_device_handle_t device = profiled_devices[0];

  size_t kernel_count = 0;
  ASSERT_EQ(ptiPcSamplingGetObservedKernelHandles(handle, device, nullptr, &kernel_count),
            PTI_SUCCESS);
  ASSERT_EQ(kernel_count, 2u);

  std::vector<uint64_t> kernel_handles(kernel_count);
  ASSERT_EQ(
      ptiPcSamplingGetObservedKernelHandles(handle, device, kernel_handles.data(), &kernel_count),
      PTI_SUCCESS);
  ASSERT_EQ(kernel_count, 2u);
  ASSERT_NE(kernel_handles[0], kernel_handles[1]);

  struct KernelSamples {
    std::vector<uint64_t> offsets;
    std::vector<uint64_t> samples;
  };
  const auto read_kernel = [&](uint64_t kernel_handle, KernelSamples& data) {
    SCOPED_TRACE(kernel_handle);
    pti_pc_sampling_kernel_info_t kernel_info{};
    kernel_info._struct_size = sizeof(kernel_info);
    std::vector<uint64_t> kernel_aggregated_samples(reason_count, 0);
    kernel_info._aggregated_samples = kernel_aggregated_samples.data();

    ASSERT_EQ(ptiPcSamplingGetObservedKernelInfo(handle, device, kernel_handle, &kernel_info),
              PTI_SUCCESS);
    ASSERT_EQ(kernel_info._reason_count, reason_count);
    EXPECT_NE(kernel_info._kernel_name, nullptr);
    const size_t instruction_count = kernel_info._instructions_with_samples_count;
    ASSERT_GT(instruction_count, 0u);
    EXPECT_TRUE(std::any_of(kernel_aggregated_samples.begin(), kernel_aggregated_samples.end(),
                            [](uint64_t value) { return value != 0; }));

    std::vector<pti_pc_sampling_instruction_t> instructions(instruction_count);
    data.samples.resize(instruction_count * reason_count);
    ASSERT_EQ(ptiPcSamplingGetSamplesPerInstruction(handle, device, kernel_handle,
                                                    instructions.data(), instructions.size(),
                                                    data.samples.data(), data.samples.size()),
              PTI_SUCCESS);

    // Compare the file-backed samples with the independent in-memory totals.
    std::vector<uint64_t> totals(reason_count, 0);
    for (size_t i = 0; i < instruction_count; ++i) {
      data.offsets.push_back(instructions[i]._instruction_offset);
      for (size_t j = 0; j < reason_count; ++j) {
        totals[j] += data.samples[i * reason_count + j];
      }
    }
    EXPECT_EQ(totals, kernel_aggregated_samples);
  };

  // Read the first kernel again after accessing a different range in the same file.
  KernelSamples first, second, reread;
  ASSERT_NO_FATAL_FAILURE(read_kernel(kernel_handles[0], first));
  ASSERT_NO_FATAL_FAILURE(read_kernel(kernel_handles[1], second));
  ASSERT_NO_FATAL_FAILURE(read_kernel(kernel_handles[0], reread));
  EXPECT_EQ(reread.offsets, first.offsets);
  EXPECT_EQ(reread.samples, first.samples);

  EXPECT_EQ(ptiPcSamplingDisable(handle), PTI_SUCCESS);
}

TEST_F(PcSamplingTest, AggregationIsIdempotentAcrossRepeatedQueries) {
  sycl::queue queue = sycl::queue(sycl::gpu_selector_v, sycl::property::queue::in_order{});

  pti_pc_sampling_handle_t handle = nullptr;
  ASSERT_PC_SAMPLING_ENABLE_EQ_OR_SKIP(&handle, PTI_SUCCESS);
  ASSERT_EQ(ptiPcSamplingConfigure(handle, nullptr, 0, kSamplingPeriodNs), PTI_SUCCESS);

  ASSERT_EQ(ptiPcSamplingStartCollection(handle), PTI_SUCCESS);
  RunLargeKernelWorkload(queue);
  ASSERT_PC_SAMPLING_STOP_SUCCESS(handle);

  size_t device_count = 1;
  std::vector<pti_device_handle_t> profiled_devices(1);
  ASSERT_EQ(ptiPcSamplingGetProfiledDevices(handle, profiled_devices.data(), &device_count),
            PTI_SUCCESS);
  pti_device_handle_t device = profiled_devices[0];

  pti_pc_sampling_device_status_t first_status{};
  first_status._struct_size = sizeof(first_status);
  ASSERT_EQ(ptiPcSamplingGetDeviceStatus(handle, device, &first_status), PTI_SUCCESS);

  size_t first_kernel_count = 0;
  ASSERT_EQ(ptiPcSamplingGetObservedKernelHandles(handle, device, nullptr, &first_kernel_count),
            PTI_SUCCESS);

  // Repeated queries must return identical cached results (single aggregation).
  for (int repeat = 0; repeat < 3; ++repeat) {
    pti_pc_sampling_device_status_t status{};
    status._struct_size = sizeof(status);
    ASSERT_EQ(ptiPcSamplingGetDeviceStatus(handle, device, &status), PTI_SUCCESS);
    EXPECT_EQ(status._total_sample_count, first_status._total_sample_count);
    EXPECT_EQ(status._total_pc_count, first_status._total_pc_count);

    size_t kernel_count = 0;
    ASSERT_EQ(ptiPcSamplingGetObservedKernelHandles(handle, device, nullptr, &kernel_count),
              PTI_SUCCESS);
    EXPECT_EQ(kernel_count, first_kernel_count);
  }

  EXPECT_EQ(ptiPcSamplingDisable(handle), PTI_SUCCESS);
}
