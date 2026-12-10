//==============================================================
// Copyright (C) Intel Corporation
//
// SPDX-License-Identifier: MIT
// =============================================================

#include <fmt/core.h>
#include <fmt/format.h>
#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <array>
#include <chrono>
#include <cstddef>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <sycl/sycl.hpp>
#include <vector>

#include "graph_dotproduct_workload_info.h"
#include "graph_record_validation.h"
#include "pti/pti_view.h"
#include "sycl_graph_test_kernels.h"
#include "sycl_graph_workloads.h"
#include "utils/pti_record_collection_fixture.h"
#include "utils/sycl_config_info.h"
#include "utils/sycl_usm_helper.h"
#include "utils/test_helpers.h"

class SyclGraphTestSuite : public pti::test::utils::RecordCollectionFixture {
 protected:
  void SetUp() override {
    try {
      auto graph_selector = [](const sycl::device& dev) {
        if (dev.has(sycl::aspect::ext_oneapi_graph)) {
          return 2;
        }
        if (dev.has(sycl::aspect::ext_oneapi_limited_graph)) {
          return 1;
        }

        return -1;
      };
      queue_ = sycl::queue{graph_selector, {sycl::property::queue::in_order()}};
    } catch (const sycl::exception& e) {
      GTEST_SKIP() << "SYCL exception during setup: " << e.what();
    } catch (...) {
      FAIL() << "Unknown exception during SYCL queue setup.";
    }
  }

  using Workload = DotProductWorkload<float>;

  // The graph kernels are 1-D range launches over `range` work-items, and CalculateDotProduct is
  // a single task. The runtime picks the work-group size of a range launch, and Level Zero runs
  // only whole work-groups, so the groups cover the range exactly. PTI doesn't know a size the
  // runtime set with zeKernelSetGroupSize in a command list it didn't see recorded, and reports 0.
  void ValidateKernelGeometry(std::size_t range) const {
    for (const auto* record : record_storage_.kernel_records) {
      const auto* kernel = reinterpret_cast<const pti_view_record_kernel_type*>(record);
      const std::string_view name = kernel->_name;
      const std::size_t work_items =
          name.find("CalculateDotProduct") == std::string_view::npos ? range : 1;
      EXPECT_THAT(pti::test::utils::ToArray(kernel->_group_count),
                  ::testing::ElementsAre(::testing::Gt(0U), 1U, 1U))
          << "Kernel: " << name;
      if (kernel->_group_size[0] == 0) {
        EXPECT_THAT(pti::test::utils::ToArray(kernel->_group_size), ::testing::Each(0U))
            << "Kernel: " << name;
      } else {
        EXPECT_THAT(pti::test::utils::ToArray(kernel->_group_size),
                    ::testing::ElementsAre(::testing::Gt(0U), 1U, 1U))
            << "Kernel: " << name;
        EXPECT_EQ(std::size_t{kernel->_group_count[0]} * kernel->_group_size[0], work_items)
            << "Kernel: " << name;
      }
    }
  }

  sycl::queue queue_;
};

class SyclUsmGraphExecutionTestSuite : public SyclGraphTestSuite,
                                       public testing::WithParamInterface<std::tuple<std::size_t>> {
 protected:
  using UnderlyingType = Workload::DefaultVectorDataType;
  using FloatVec = pti::test::utils::SyclUsmVector<UnderlyingType>;
  using FinalizedGraphType = sycl::ext::oneapi::experimental::command_graph<
      sycl::ext::oneapi::experimental::graph_state::executable>;
  static constexpr std::size_t kExpectedKernelsPerExecution = Workload::kDefaultKernelNumber;
  // Given that a timestamp conversion is being done after record generation and before buffer
  // insertion, some tolerance is needed due to timestamp drift.
  // This could be mitigated in the environment with PTI_CONV_CLOCK_SYNC_TIME_NS=1000000000.
  // However, that is fragile as well.
  static constexpr auto kTimestampEqualityTolerance = std::chrono::nanoseconds(40);

  SyclUsmGraphExecutionTestSuite() : replays_(std::get<0>(GetParam())) {}

  void InitializeTracing() {
    ASSERT_EQ(ptiViewSetCallbacks(ProvideBuffer, MarkBuffer), pti_result::PTI_SUCCESS);
  }

  void EnableTracing() {
    for (const auto view : kEnableViews) {
      ASSERT_EQ(ptiViewEnable(view), pti_result::PTI_SUCCESS);
    }
  }

  void FinalizeTracing() {
    for (const auto view : kEnableViews) {
      ASSERT_EQ(ptiViewDisable(view), pti_result::PTI_SUCCESS);
    }
    ASSERT_EQ(ptiFlushAllViews(), pti_result::PTI_SUCCESS);
    ParseAllBuffers();
  }

  void SetUp() override {
    SyclGraphTestSuite::SetUp();
    std::tie(dot_product_, x_vector_, y_vector_, z_vector_) =
        CreateUsmDotProductVectors<UnderlyingType>(queue_, Workload::kDefaultVectorSize);
  }

  void TearDown() override { SyclGraphTestSuite::TearDown(); }

  void ValidateGraphReplayTimestamps() {
    // clang-format off
    // First, sort kernels by submission (unless they're the same, then sort by
    // append time). We replay the graph N + 1 times. We want to validate all
    // kernels in a given submission and compare to subsequent submissions.
    //
    //  Let's say we have three graph submissions. This tests executes them sequentially.
    //  Append Time:         A_1 <  A_2 < A_3 < A_4   A_1 < A_2 < A_3 < A_4  A_1 < A_2 < A_3 < A_4
    //                        /     /    /     /      /    /     /    /      /    /    /     /
    //  Graph Submissions:  (K1 -  K2 - K3 - K4) -> (K1 - K2 - K3 - K4) -> (K1 - K2 - K3 - K4)
    //                       /                     /                      /
    //  Submit Time:       S_1       <           S_2        <           S_3
    //
    //  A_1(_1) == A_1(_2)
    //  Ks_4_1 < Ks_4_2 < Ks_4_3 (Ks = Kernel start time)
    //  Ks_4_1 < Ks_1_2
    // clang-format on
    std::sort(record_storage_.kernel_records.begin(), record_storage_.kernel_records.end(),
              [](const auto* first_record, const auto* second_record) {
                if (first_record->_submit_timestamp != second_record->_submit_timestamp) {
                  return first_record->_submit_timestamp < second_record->_submit_timestamp;
                }
                return first_record->_append_timestamp < second_record->_append_timestamp;
              });

    ValidateViewTimestamps(record_storage_.kernel_records);
    ValidateGraphSubmitTimestamps();
    ValidateGraphAppendTimestamps();
  }

  void ValidateGraphSubmitTimestamps() {
    for (std::size_t i = 0; i < std::size(record_storage_.kernel_records);
         i += kExpectedKernelsPerExecution) {
      const auto* prev_kernel_in_submission = record_storage_.kernel_records.at(i);
      const std::size_t next_submission_idx = i + kExpectedKernelsPerExecution;
      // Validate that all kernels in the same submission have the same submit timestamp.
      for (std::size_t j = i + 1; j < next_submission_idx; ++j) {
        const auto* curr_kernel_record = record_storage_.kernel_records.at(j);
        const uint64_t submit_diff =
            curr_kernel_record->_submit_timestamp > prev_kernel_in_submission->_submit_timestamp
                ? curr_kernel_record->_submit_timestamp -
                      prev_kernel_in_submission->_submit_timestamp
                : prev_kernel_in_submission->_submit_timestamp -
                      curr_kernel_record->_submit_timestamp;
        EXPECT_LE(submit_diff, kTimestampEqualityTolerance.count())
            << "Kernels in the same submission have different submit timestamps. Previous kernel:\n"
            << FormatRecord(prev_kernel_in_submission)
            << "\nCurrent kernel: " << FormatRecord(curr_kernel_record);
        EXPECT_LT(curr_kernel_record->_append_timestamp, curr_kernel_record->_submit_timestamp)
            << "Append timestamp should be before submit timestamp. Current kernel:\n"
            << FormatRecord(curr_kernel_record);
        prev_kernel_in_submission = curr_kernel_record;
      }

      // Validate that each submission happens after the previous one and that the kernel timestamps
      // reflect that too. Each graph submission is sequential (perhaps not the kernel execution,
      // given the diamond shape graph). We're comparing _submissions_.
      if (next_submission_idx < std::size(record_storage_.kernel_records)) {
        const auto* next_submission_kernel = record_storage_.kernel_records.at(next_submission_idx);
        EXPECT_LT(prev_kernel_in_submission->_submit_timestamp,
                  next_submission_kernel->_submit_timestamp)
            << "Next submission starts before the previous one. Previous kernel: "
            << FormatRecord(prev_kernel_in_submission)
            << "\nNext kernel: " << FormatRecord(next_submission_kernel);
        EXPECT_LT(prev_kernel_in_submission->_start_timestamp,
                  next_submission_kernel->_start_timestamp);
        EXPECT_LT(prev_kernel_in_submission->_end_timestamp,
                  next_submission_kernel->_end_timestamp);
      }
    }
  }

  void ValidateGraphAppendTimestamps() {
    // Special handling of append timestamps is needed because our graph isn't strictly linear,
    // we initially submit K1 then K2 and K3 can execute in any order, then K4 executes after K2 and
    // K3 are done.
    constexpr std::size_t kLastKernelIndex = kExpectedKernelsPerExecution - 1;
    for (std::size_t i = 0; i < std::size(record_storage_.kernel_records);
         i += kExpectedKernelsPerExecution) {
      const auto* curr_kernel_record = record_storage_.kernel_records.at(i);
      const auto* last_kernel_record = record_storage_.kernel_records.at(i + kLastKernelIndex);
      const std::size_t first_kernel_next_submission_idx = i + kExpectedKernelsPerExecution;
      const std::size_t last_kernel_next_submission_idx =
          i + kLastKernelIndex + kExpectedKernelsPerExecution;
      if (last_kernel_next_submission_idx < std::size(record_storage_.kernel_records)) {
        const auto* first_kernel_next_submission =
            record_storage_.kernel_records.at(first_kernel_next_submission_idx);
        const auto* last_kernel_next_submission =
            record_storage_.kernel_records.at(last_kernel_next_submission_idx);
        EXPECT_STREQ(curr_kernel_record->_name, first_kernel_next_submission->_name)
            << "Kernels being compared should be the same across submissions. Previous kernel:\n"
            << FormatRecord(curr_kernel_record)
            << "\nNext submission's kernel: " << FormatRecord(first_kernel_next_submission);
        uint64_t append_diff =
            first_kernel_next_submission->_append_timestamp > curr_kernel_record->_append_timestamp
                ? first_kernel_next_submission->_append_timestamp -
                      curr_kernel_record->_append_timestamp
                : curr_kernel_record->_append_timestamp -
                      first_kernel_next_submission->_append_timestamp;
        EXPECT_LE(append_diff, kTimestampEqualityTolerance.count())
            << "Kernels in subsequent submissions have different append timestamps. Previous "
               "kernel:\n"
            << FormatRecord(curr_kernel_record)
            << "\nNext submission's same kernel: " << FormatRecord(first_kernel_next_submission);
        EXPECT_STREQ(last_kernel_record->_name, last_kernel_next_submission->_name)
            << "Kernels being compared should be the same across submissions. Previous kernel:\n"
            << FormatRecord(last_kernel_record)
            << "\nNext submission's kernel: " << FormatRecord(last_kernel_next_submission);

        append_diff =
            last_kernel_next_submission->_append_timestamp > last_kernel_record->_append_timestamp
                ? last_kernel_next_submission->_append_timestamp -
                      last_kernel_record->_append_timestamp
                : last_kernel_record->_append_timestamp -
                      last_kernel_next_submission->_append_timestamp;

        EXPECT_LE(append_diff, kTimestampEqualityTolerance.count())
            << "Kernels in subsequent submissions have different append timestamps. Previous "
               "kernel:\n"
            << FormatRecord(last_kernel_record)
            << "\nNext submission's same kernel: " << FormatRecord(last_kernel_next_submission);
      }
    }
  }

  constexpr static std::array kEnableViews = {PTI_VIEW_DEVICE_GPU_KERNEL, PTI_VIEW_RUNTIME_API};
  std::size_t replays_ = 0;
  FloatVec dot_product_ = nullptr;
  FloatVec x_vector_ = nullptr;
  FloatVec y_vector_ = nullptr;
  FloatVec z_vector_ = nullptr;
  std::optional<FinalizedGraphType> graph_;
};

class SyclUsmGraphVisitorTestSuite : public SyclUsmGraphExecutionTestSuite {
 protected:
  void SetUp() override {
    if (!pti::test::utils::CommandListVisitAvailable()) {
      GTEST_SKIP() << "Command list visit extension unavailable. It requires a supporting driver "
                      "and NEOReadDebugKeys=1 ExperimentalFlatCommandListApiRecording=1 to be set "
                      "in the environment.";
    }
    SyclUsmGraphExecutionTestSuite::SetUp();
  }
};

class SyclUsmNativeGraphVisitorTestSuite : public SyclUsmGraphExecutionTestSuite {
 protected:
  void SetUp() override {
    if (!pti::test::utils::NativeGraphApisAvailable()) {
      GTEST_SKIP() << "Command list visit extension unavailable. It requires a supporting driver "
                      "and NEOReadDebugKeys=1 ExperimentalFlatCommandListApiRecording=1 to be set "
                      "in the environment.";
    }

    SyclUsmGraphExecutionTestSuite::SetUp();
  }
};

TEST_F(SyclGraphTestSuite, TestSyclUsmGraphExecution) {
  using UnderlyingType = Workload::DefaultVectorDataType;
  auto [dot_product, x_vector, y_vector, z_vector] =
      CreateUsmDotProductVectors<UnderlyingType>(queue_, Workload::kDefaultVectorSize);

  ASSERT_EQ(ptiViewSetCallbacks(ProvideBuffer, MarkBuffer), pti_result::PTI_SUCCESS);
  ASSERT_EQ(ptiViewEnable(PTI_VIEW_DEVICE_GPU_KERNEL), pti_result::PTI_SUCCESS);

  auto graph = CreateUsmDotProductGraph(queue_, Workload::kDefaultVectorSize, dot_product.get(),
                                        x_vector.get(), y_vector.get(), z_vector.get());

  const auto exec = graph.finalize();
  queue_.ext_oneapi_graph(exec).wait_and_throw();
  EXPECT_FLOAT_EQ(*dot_product, Workload::Result());
  ASSERT_EQ(ptiViewDisable(PTI_VIEW_DEVICE_GPU_KERNEL), pti_result::PTI_SUCCESS);
  ASSERT_EQ(ptiFlushAllViews(), pti_result::PTI_SUCCESS);
  ParseAllBuffers();
  EXPECT_EQ(std::size(record_storage_.kernel_records), std::size_t{Workload::kDefaultKernelNumber});
  ValidateViewTimestamps(record_storage_.kernel_records);
  ValidateKernelGeometry(Workload::kDefaultVectorSize);
}

#if defined(PTI_TEST_NATIVE_GRAPH_RECORDING_API_AVAILABLE)
TEST_F(SyclGraphTestSuite, TestSyclUsmGraphExecutionWithRecordingApi) {
  using UnderlyingType = Workload::DefaultVectorDataType;
  auto [dot_product, x_vector, y_vector, z_vector] =
      CreateUsmDotProductVectors<UnderlyingType>(queue_, Workload::kDefaultVectorSize);

  ASSERT_EQ(ptiViewSetCallbacks(ProvideBuffer, MarkBuffer), pti_result::PTI_SUCCESS);
  ASSERT_EQ(ptiViewEnable(PTI_VIEW_DEVICE_GPU_KERNEL), pti_result::PTI_SUCCESS);

  try {
    auto graph = CreateUsmDotProductGraphWithRecording(queue_, Workload::kDefaultVectorSize,
                                                       dot_product.get(), x_vector.get(),
                                                       y_vector.get(), z_vector.get());

    const auto exec = graph.finalize();
    queue_.ext_oneapi_graph(exec).wait_and_throw();
  } catch (const sycl::exception& e) {
    EXPECT_EQ(ptiViewDisable(PTI_VIEW_DEVICE_GPU_KERNEL), pti_result::PTI_SUCCESS);
    EXPECT_EQ(ptiFlushAllViews(), pti_result::PTI_SUCCESS);
    if (e.code() == sycl::errc::feature_not_supported) {
      GTEST_SKIP()
          << "SYCL exception during graph execution, likely due to unsupported recording API: "
          << e.what();
    }
    FAIL() << "SYCL exception during graph execution: " << e.what();
  } catch (...) {
    EXPECT_EQ(ptiViewDisable(PTI_VIEW_DEVICE_GPU_KERNEL), pti_result::PTI_SUCCESS);
    EXPECT_EQ(ptiFlushAllViews(), pti_result::PTI_SUCCESS);
    FAIL() << "Unknown exception during SYCL graph execution.";
  }

  EXPECT_FLOAT_EQ(*dot_product, Workload::Result());
  ASSERT_EQ(ptiViewDisable(PTI_VIEW_DEVICE_GPU_KERNEL), pti_result::PTI_SUCCESS);
  ASSERT_EQ(ptiFlushAllViews(), pti_result::PTI_SUCCESS);
  ParseAllBuffers();
  EXPECT_EQ(std::size(record_storage_.kernel_records), std::size_t{Workload::kDefaultKernelNumber});
  ValidateViewTimestamps(record_storage_.kernel_records);
  ValidateKernelGeometry(Workload::kDefaultVectorSize);
}

TEST_F(SyclGraphTestSuite, TestSyclUsmGraphExecutionWithNativeRecordingApi) {
  if (!pti::test::utils::NativeGraphApisAvailable()) {
    GTEST_SKIP()
        << "Native graph recording extension unavailable. It requires a supporting driver.";
  }
  using UnderlyingType = Workload::DefaultVectorDataType;
  auto [dot_product, x_vector, y_vector, z_vector] =
      CreateUsmDotProductVectors<UnderlyingType>(queue_, Workload::kDefaultVectorSize);

  ASSERT_EQ(ptiViewSetCallbacks(ProvideBuffer, MarkBuffer), pti_result::PTI_SUCCESS);
  ASSERT_EQ(ptiViewEnable(PTI_VIEW_DEVICE_GPU_KERNEL), pti_result::PTI_SUCCESS);
  try {
    auto graph =
        CreateNativeUsmDotProductGraph(queue_, Workload::kDefaultVectorSize, dot_product.get(),
                                       x_vector.get(), y_vector.get(), z_vector.get());

    const auto exec = graph.finalize();
    queue_.ext_oneapi_graph(exec).wait_and_throw();
  } catch (const sycl::exception& e) {
    EXPECT_EQ(ptiViewDisable(PTI_VIEW_DEVICE_GPU_KERNEL), pti_result::PTI_SUCCESS);
    EXPECT_EQ(ptiFlushAllViews(), pti_result::PTI_SUCCESS);
    if (e.code() == sycl::errc::feature_not_supported) {
      GTEST_SKIP() << "SYCL exception during graph execution, likely due to unsupported native "
                      "recording API: "
                   << e.what();
    }
    FAIL() << "SYCL exception during graph execution: " << e.what();
  } catch (...) {
    EXPECT_EQ(ptiViewDisable(PTI_VIEW_DEVICE_GPU_KERNEL), pti_result::PTI_SUCCESS);
    EXPECT_EQ(ptiFlushAllViews(), pti_result::PTI_SUCCESS);
    FAIL() << "Unknown exception during SYCL graph execution.";
  }
  EXPECT_FLOAT_EQ(*dot_product, Workload::Result());
  ASSERT_EQ(ptiViewDisable(PTI_VIEW_DEVICE_GPU_KERNEL), pti_result::PTI_SUCCESS);
  ASSERT_EQ(ptiFlushAllViews(), pti_result::PTI_SUCCESS);
  ParseAllBuffers();
  EXPECT_EQ(std::size(record_storage_.kernel_records), std::size_t{Workload::kDefaultKernelNumber});
  ValidateViewTimestamps(record_storage_.kernel_records);
  ValidateKernelGeometry(Workload::kDefaultVectorSize);
}
#endif  // PTI_TEST_NATIVE_GRAPH_RECORDING_API_AVAILABLE

TEST_F(SyclGraphTestSuite, TestSyclBuffersGraphExecution) {
  // https://github.com/intel/llvm/blob/sycl/sycl/doc/syclgraph/SYCLGraphUsageGuide.md#code-examples
  ASSERT_EQ(ptiViewSetCallbacks(ProvideBuffer, MarkBuffer), pti_result::PTI_SUCCESS);
  ASSERT_EQ(ptiViewEnable(PTI_VIEW_DEVICE_GPU_KERNEL), pti_result::PTI_SUCCESS);
  ASSERT_EQ(ptiViewEnable(PTI_VIEW_DEVICE_GPU_MEM_COPY), pti_result::PTI_SUCCESS);
  constexpr std::size_t kNumberOfBuffers = 3;
  constexpr std::size_t kElements = 32;
  using UnderlyingType = int;
  std::vector<UnderlyingType> underlying_vec_a(kElements, 1);
  std::vector<UnderlyingType> underlying_vec_b(kElements, 2);
  std::vector<UnderlyingType> underlying_vec_c(kElements, 3);
  auto range = sycl::range<1>{kElements};
  sycl::buffer<UnderlyingType> sycl_buffer_a{underlying_vec_a.data(), range};
  sycl_buffer_a.set_write_back(false);
  sycl::buffer<UnderlyingType> sycl_buffer_b{underlying_vec_b.data(), range};
  sycl_buffer_b.set_write_back(false);
  sycl::buffer<UnderlyingType> sycl_buffer_c{underlying_vec_c.data(), range};
  sycl_buffer_c.set_write_back(false);

  {
    sycl::ext::oneapi::experimental::command_graph graph{
        queue_, {sycl::ext::oneapi::experimental::property::graph::assume_buffer_outlives_graph{}}};

    queue_.submit([&](sycl::handler& cgh) {
      auto data_ptr = sycl_buffer_a.get_access<sycl::access::mode::read_write>(cgh);
      cgh.parallel_for(range, IncrementBufferKernel{data_ptr});
    });

    queue_.submit([&](sycl::handler& cgh) {
      auto data_ptr1 = sycl_buffer_a.get_access<sycl::access::mode::read>(cgh);
      auto data_ptr2 = sycl_buffer_b.get_access<sycl::access::mode::read_write>(cgh);
      cgh.parallel_for(range, AddBuffersKernel{data_ptr1, data_ptr2});
    });

    queue_.submit([&](sycl::handler& cgh) {
      auto data_ptr1 = sycl_buffer_a.get_access<sycl::access::mode::read>(cgh);
      auto data_ptr2 = sycl_buffer_c.get_access<sycl::access::mode::read_write>(cgh);
      cgh.parallel_for(range, SubtractBuffersKernel{data_ptr1, data_ptr2});
    });

    queue_.submit([&](sycl::handler& cgh) {
      auto data_ptr1 = sycl_buffer_b.get_access<sycl::access::mode::read_write>(cgh);
      auto data_ptr2 = sycl_buffer_c.get_access<sycl::access::mode::read_write>(cgh);
      cgh.parallel_for(range, DecrementBuffersKernel{data_ptr1, data_ptr2});
    });

    graph.end_recording();

    auto exec_graph = graph.finalize();

    queue_.submit([&](sycl::handler& cgh) { cgh.ext_oneapi_graph(exec_graph); }).wait();
  }

  sycl::host_accessor data_access_a(sycl_buffer_a);
  sycl::host_accessor data_access_b(sycl_buffer_b);
  sycl::host_accessor data_access_c(sycl_buffer_c);

  for (std::size_t i = 0; i < kElements; ++i) {
    EXPECT_EQ(data_access_a[i], 2);
    EXPECT_EQ(data_access_b[i], 3);
    EXPECT_EQ(data_access_c[i], 0);
  }

  ASSERT_EQ(ptiViewDisable(PTI_VIEW_DEVICE_GPU_KERNEL), pti_result::PTI_SUCCESS);
  ASSERT_EQ(ptiViewDisable(PTI_VIEW_DEVICE_GPU_MEM_COPY), pti_result::PTI_SUCCESS);
  ASSERT_EQ(ptiFlushAllViews(), pti_result::PTI_SUCCESS);
  ParseAllBuffers();
  EXPECT_EQ(std::size(record_storage_.kernel_records), std::size_t{4});
  ValidateViewTimestamps(record_storage_.kernel_records);
  ValidateKernelGeometry(kElements);
  EXPECT_EQ(std::size(record_storage_.memcpy_records), std::size_t{6});
  ValidateViewTimestamps(record_storage_.memcpy_records);
  constexpr std::size_t kExpectedMemCopies = kNumberOfBuffers * 2;
  constexpr std::size_t kExpectedBytesPerCopy = sizeof(UnderlyingType) * kElements;
  for (std::size_t idx = 0; idx < kExpectedMemCopies; ++idx) {
    EXPECT_EQ(record_storage_.memcpy_records.at(idx)->_bytes, kExpectedBytesPerCopy);
  }
}

TEST_F(SyclGraphTestSuite, TestSyclUsmTwoGraphsReplay) {
  using UnderlyingType = Workload::DefaultVectorDataType;
  constexpr auto kNumberOfReplaysPerGraph = 2;
  constexpr auto kNumberOfGraphs = 2;

  ASSERT_EQ(ptiViewSetCallbacks(ProvideBuffer, MarkBuffer), pti_result::PTI_SUCCESS);
  ASSERT_EQ(ptiViewEnable(PTI_VIEW_DEVICE_GPU_KERNEL), pti_result::PTI_SUCCESS);

  auto [dot_product_a, x_vector_a, y_vector_a, z_vector_a] =
      CreateUsmDotProductVectors<UnderlyingType>(queue_, Workload::kDefaultVectorSize);
  auto graph_a = CreateUsmDotProductGraph(queue_, Workload::kDefaultVectorSize, dot_product_a.get(),
                                          x_vector_a.get(), y_vector_a.get(), z_vector_a.get());
  const auto exec_a = graph_a.finalize();

  auto [dot_product_b, x_vector_b, y_vector_b, z_vector_b] =
      CreateUsmDotProductVectors<UnderlyingType>(queue_, Workload::kDefaultVectorSize);
  auto graph_b = CreateUsmDotProductGraph(queue_, Workload::kDefaultVectorSize, dot_product_b.get(),
                                          x_vector_b.get(), y_vector_b.get(), z_vector_b.get());
  const auto exec_b = graph_b.finalize();

  queue_.ext_oneapi_graph(exec_a).wait_and_throw();
  queue_.ext_oneapi_graph(exec_b).wait_and_throw();
  queue_.ext_oneapi_graph(exec_a).wait_and_throw();
  queue_.ext_oneapi_graph(exec_b).wait_and_throw();

  const auto expected_per_graph = Workload::Result() * kNumberOfReplaysPerGraph;
  EXPECT_FLOAT_EQ(*dot_product_a, expected_per_graph);
  EXPECT_FLOAT_EQ(*dot_product_b, expected_per_graph);

  ASSERT_EQ(ptiViewDisable(PTI_VIEW_DEVICE_GPU_KERNEL), pti_result::PTI_SUCCESS);
  ASSERT_EQ(ptiFlushAllViews(), pti_result::PTI_SUCCESS);
  ParseAllBuffers();

  EXPECT_EQ(
      std::size(record_storage_.kernel_records),
      std::size_t{Workload::kDefaultKernelNumber * kNumberOfGraphs * kNumberOfReplaysPerGraph});
  ValidateViewTimestamps(record_storage_.kernel_records);
  ValidateKernelGeometry(Workload::kDefaultVectorSize);
}

TEST_P(SyclUsmGraphExecutionTestSuite, TestArbitraryReplays) {
  InitializeTracing();
  EnableTracing();
  auto graph = CreateUsmDotProductGraph(queue_, Workload::kDefaultVectorSize, dot_product_.get(),
                                        x_vector_.get(), y_vector_.get(), z_vector_.get());
  graph_.emplace(graph.finalize());

  queue_.ext_oneapi_graph(*graph_).wait_and_throw();
  for (std::size_t i = 0; i < replays_; ++i) {
    queue_.ext_oneapi_graph(*graph_).wait_and_throw();
  }
  FinalizeTracing();
  const auto expected_result =
      (Workload::Result() * static_cast<UnderlyingType>(replays_)) + Workload::Result();
  EXPECT_FLOAT_EQ(*dot_product_, expected_result);
  EXPECT_EQ(std::size(record_storage_.kernel_records),
            (replays_ + 1) * kExpectedKernelsPerExecution);
  ValidateGraphReplayTimestamps();
  ValidateKernelGeometry(Workload::kDefaultVectorSize);
}

// There is not a reliable way to enable this feature on Windows without a special driver build or
// proper command list descriptor.
#if defined(_WIN32)
TEST_P(SyclUsmGraphVisitorTestSuite, DISABLED_TestArbitraryReplaysWithGraphRecreation) {
#else
TEST_P(SyclUsmGraphVisitorTestSuite, TestArbitraryReplaysWithGraphRecreation) {
#endif
  auto graph = CreateUsmDotProductGraph(queue_, Workload::kDefaultVectorSize, dot_product_.get(),
                                        x_vector_.get(), y_vector_.get(), z_vector_.get());
  graph_.emplace(graph.finalize());

  InitializeTracing();
  EnableTracing();
  queue_.ext_oneapi_graph(*graph_).wait_and_throw();
  for (std::size_t i = 0; i < replays_; ++i) {
    queue_.ext_oneapi_graph(*graph_).wait_and_throw();
  }
  FinalizeTracing();
  const auto expected_result =
      (Workload::Result() * static_cast<UnderlyingType>(replays_)) + Workload::Result();
  EXPECT_FLOAT_EQ(*dot_product_, expected_result);
  EXPECT_EQ(std::size(record_storage_.kernel_records),
            (replays_ + 1) * kExpectedKernelsPerExecution);
  ValidateGraphReplayTimestamps();
  ValidateKernelGeometry(Workload::kDefaultVectorSize);
}

#if defined(PTI_TEST_NATIVE_GRAPH_RECORDING_API_AVAILABLE)
TEST_P(SyclUsmNativeGraphVisitorTestSuite, TestArbitraryReplaysWithGraphRecreation) {
  try {
    auto graph =
        CreateNativeUsmDotProductGraph(queue_, Workload::kDefaultVectorSize, dot_product_.get(),
                                       x_vector_.get(), y_vector_.get(), z_vector_.get());
    graph_.emplace(graph.finalize());
  } catch (const sycl::exception& e) {
    if (e.code() == sycl::errc::feature_not_supported) {
      GTEST_SKIP() << "SYCL exception during graph execution, likely due to unsupported native "
                      "recording API: "
                   << e.what();
    }
    FAIL() << "SYCL exception during graph execution: " << e.what();
  } catch (...) {
    FAIL() << "Unknown exception during SYCL graph execution.";
  }

  InitializeTracing();
  EnableTracing();
  queue_.ext_oneapi_graph(*graph_).wait_and_throw();
  for (std::size_t i = 0; i < replays_; ++i) {
    queue_.ext_oneapi_graph(*graph_).wait_and_throw();
  }
  FinalizeTracing();
  const auto expected_result =
      (Workload::Result() * static_cast<UnderlyingType>(replays_)) + Workload::Result();
  EXPECT_FLOAT_EQ(*dot_product_, expected_result);
  EXPECT_EQ(std::size(record_storage_.kernel_records),
            (replays_ + 1) * kExpectedKernelsPerExecution);
  ValidateGraphReplayTimestamps();
  ValidateKernelGeometry(Workload::kDefaultVectorSize);
}

INSTANTIATE_TEST_SUITE_P(SyclUsmNativeGraphVisitorReplayTests, SyclUsmNativeGraphVisitorTestSuite,
                         ::testing::Values(0, 1, 5, 10), [](const auto& info) {
                           return fmt::format("{}_Replays", std::get<0>(info.param));
                         });
#endif  // PTI_TEST_NATIVE_GRAPH_RECORDING_API_AVAILABLE

INSTANTIATE_TEST_SUITE_P(SyclUsmGraphExecutionReplayTests, SyclUsmGraphExecutionTestSuite,
                         ::testing::Values(0, 1, 5, 10), [](const auto& info) {
                           return fmt::format("{}_Replays", std::get<0>(info.param));
                         });

INSTANTIATE_TEST_SUITE_P(SyclUsmGraphVisitorReplayTests, SyclUsmGraphVisitorTestSuite,
                         ::testing::Values(0, 1, 5, 10), [](const auto& info) {
                           return fmt::format("{}_Replays", std::get<0>(info.param));
                         });
