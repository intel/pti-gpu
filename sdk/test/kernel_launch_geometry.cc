//==============================================================
// Copyright (C) Intel Corporation
//
// SPDX-License-Identifier: MIT
// =============================================================

#include <gtest/gtest.h>
#include <level_zero/ze_api.h>

#include <array>
#include <cstdint>
#include <memory>
#include <string>
#include <sycl/ext/oneapi/backend/level_zero.hpp>
#include <sycl/sycl.hpp>
#include <vector>

#include "pti/pti_view.h"
#include "utils.h"
#include "utils/test_helpers.h"
#include "utils/ze_register_file_helper.h"

namespace {

constexpr std::size_t kGlobalSize1D = 1024;
constexpr std::size_t kGroupSize1D = 128;
constexpr std::size_t kGlobalSizeX2D = 32;
constexpr std::size_t kGlobalSizeY2D = 16;
constexpr std::size_t kGroupSizeX2D = 8;
constexpr std::size_t kGroupSizeY2D = 4;
// Below and above the driver's allocation granularity of dynamic local memory (1 KiB on
// Battlemage), so the second launch needs more than the first.
constexpr std::size_t kSmallLocalAccessorItems = kGroupSize1D;
constexpr std::size_t kLargeLocalAccessorItems = 16 * kGroupSize1D;

struct KernelGeometry {
  std::array<uint32_t, 3> group_count;
  std::array<uint32_t, 3> group_size;
  uint32_t max_subgroup_size;
  uint32_t static_local_mem_size;
  uint32_t dynamic_local_mem_size;
  uint32_t private_mem_size;
  uint32_t spill_mem_size;
  uint32_t registers_per_hw_thread;
};

std::vector<KernelGeometry> geometries;

void BufferRequested(unsigned char** buf, std::size_t* buf_size) {
  *buf_size = pti::test::utils::SizeOfLargestViewRecord() * 1024;
  *buf = static_cast<unsigned char*>(::operator new(*buf_size, std::align_val_t{8}));
}

void BufferCompleted(unsigned char* buf, std::size_t buf_size, std::size_t used_bytes) {
  if (buf == nullptr || used_bytes == 0 || buf_size == 0) {
    ::operator delete(buf, std::align_val_t{8});
    return;
  }

  pti_view_record_base* ptr = nullptr;
  while (ptiViewGetNextRecord(buf, used_bytes, &ptr) == pti_result::PTI_SUCCESS) {
    if (ptr->_view_kind != pti_view_kind::PTI_VIEW_DEVICE_GPU_KERNEL) {
      continue;
    }
    const auto* record = reinterpret_cast<const pti_view_record_kernel_type*>(ptr);
    geometries.push_back(
        {{record->_group_count[0], record->_group_count[1], record->_group_count[2]},
         {record->_group_size[0], record->_group_size[1], record->_group_size[2]},
         record->_max_subgroup_size,
         record->_static_local_mem_size,
         record->_dynamic_local_mem_size,
         record->_private_mem_size,
         record->_spill_mem_size,
         record->_registers_per_hw_thread});
  }
  ::operator delete(buf, std::align_val_t{8});
}

// A work-group size the runtime picks for us is unknown up front, so only the launches with an
// explicit nd_range can be checked field by field.
void RunNdRange1D(sycl::queue& queue, int* data) {
  queue.submit([&](sycl::handler& handler) {
    handler.parallel_for(
        sycl::nd_range<1>{sycl::range<1>{kGlobalSize1D}, sycl::range<1>{kGroupSize1D}},
        [=](sycl::nd_item<1> item) {
          const auto id = item.get_global_id(0);
          data[id] = static_cast<int>(id);
        });
  });
  queue.wait_and_throw();
}

class LocalMemoryKernel;

void RunLocalMemoryKernel(sycl::queue& queue, int* data, std::size_t local_items) {
  queue.submit([&](sycl::handler& handler) {
    sycl::local_accessor<int, 1> scratch{sycl::range<1>{local_items}, handler};
    handler.parallel_for<LocalMemoryKernel>(
        sycl::nd_range<1>{sycl::range<1>{kGlobalSize1D}, sycl::range<1>{kGroupSize1D}},
        [=](sycl::nd_item<1> item) {
          const auto local_id = item.get_local_id(0);
          scratch[local_id] = static_cast<int>(local_id);
          sycl::group_barrier(item.get_group());
          data[item.get_global_id(0)] = scratch[local_id];
        });
  });
  queue.wait_and_throw();
}

void RunNdRange2D(sycl::queue& queue, int* data) {
  queue.submit([&](sycl::handler& handler) {
    handler.parallel_for(sycl::nd_range<2>{sycl::range<2>{kGlobalSizeX2D, kGlobalSizeY2D},
                                           sycl::range<2>{kGroupSizeX2D, kGroupSizeY2D}},
                         [=](sycl::nd_item<2> item) {
                           const auto id =
                               item.get_global_id(0) * kGlobalSizeY2D + item.get_global_id(1);
                           data[id] = static_cast<int>(id);
                         });
  });
  queue.wait_and_throw();
}

class KernelLaunchGeometryFixture : public ::testing::Test {
 protected:
  void SetUp() override {
    geometries.clear();
    ASSERT_EQ(ptiViewSetCallbacks(BufferRequested, BufferCompleted), pti_result::PTI_SUCCESS);
    ASSERT_EQ(ptiViewEnable(PTI_VIEW_DEVICE_GPU_KERNEL), pti_result::PTI_SUCCESS);
  }

  void TearDown() override {
    EXPECT_EQ(ptiViewDisable(PTI_VIEW_DEVICE_GPU_KERNEL), pti_result::PTI_SUCCESS);
    EXPECT_EQ(ptiFlushAllViews(), pti_result::PTI_SUCCESS);
  }
};

TEST_F(KernelLaunchGeometryFixture, NdRange1DIsReportedAsLaunched) {
  sycl::queue queue{sycl::default_selector_v};
  auto* data = sycl::malloc_device<int>(kGlobalSize1D, queue);
  ASSERT_NE(data, nullptr);

  RunNdRange1D(queue, data);
  sycl::free(data, queue);

  ASSERT_EQ(ptiFlushAllViews(), pti_result::PTI_SUCCESS);
  ASSERT_EQ(geometries.size(), 1ULL);
  // SYCL's fastest-growing dimension is the last one, Level Zero's is X, so a 1D range maps
  // straight onto X and leaves Y and Z at 1.
  EXPECT_EQ(geometries[0].group_size[0], kGroupSize1D);
  EXPECT_EQ(geometries[0].group_size[1], 1U);
  EXPECT_EQ(geometries[0].group_size[2], 1U);
  EXPECT_EQ(geometries[0].group_count[0], kGlobalSize1D / kGroupSize1D);
  EXPECT_EQ(geometries[0].group_count[1], 1U);
  EXPECT_EQ(geometries[0].group_count[2], 1U);
}

TEST_F(KernelLaunchGeometryFixture, NdRange2DCoversAllWorkItems) {
  sycl::queue queue{sycl::default_selector_v};
  auto* data = sycl::malloc_device<int>(kGlobalSizeX2D * kGlobalSizeY2D, queue);
  ASSERT_NE(data, nullptr);

  RunNdRange2D(queue, data);
  sycl::free(data, queue);

  ASSERT_EQ(ptiFlushAllViews(), pti_result::PTI_SUCCESS);
  ASSERT_EQ(geometries.size(), 1ULL);
  // Per-dimension assertions would encode the SYCL-to-Level-Zero dimension reversal, so check
  // the invariant instead: the work-groups cover exactly the requested global range.
  const auto& geometry = geometries[0];
  const auto work_group_items =
      geometry.group_size[0] * geometry.group_size[1] * geometry.group_size[2];
  const auto work_groups =
      geometry.group_count[0] * geometry.group_count[1] * geometry.group_count[2];
  EXPECT_EQ(work_group_items, kGroupSizeX2D * kGroupSizeY2D);
  EXPECT_EQ(work_groups * work_group_items, kGlobalSizeX2D * kGlobalSizeY2D);
}

// SYCL keeps one kernel object per kernel and launches it with the arguments of each submission,
// so the driver's properties of that object, read after each launch, are what PTI saw at it.
TEST_F(KernelLaunchGeometryFixture, StaticKernelPropertiesAreReported) {
  sycl::queue queue{sycl::default_selector_v};
  if (queue.get_backend() != sycl::backend::ext_oneapi_level_zero) {
    GTEST_SKIP() << "the expected values come from Level Zero";
  }
  auto* data = sycl::malloc_device<int>(kGlobalSize1D, queue);
  ASSERT_NE(data, nullptr);
  const auto bundle = sycl::get_kernel_bundle<sycl::bundle_state::executable>(
      queue.get_context(), {sycl::get_kernel_id<LocalMemoryKernel>()});
  const auto kernel = sycl::get_native<sycl::backend::ext_oneapi_level_zero>(
      bundle.get_kernel(sycl::get_kernel_id<LocalMemoryKernel>()));

  std::vector<ze_kernel_properties_t> expected;
  for (const auto local_items : {kSmallLocalAccessorItems, kLargeLocalAccessorItems}) {
    RunLocalMemoryKernel(queue, data, local_items);
    ze_kernel_properties_t props{};
    props.stype = ZE_STRUCTURE_TYPE_KERNEL_PROPERTIES;
    ASSERT_EQ(zeKernelGetProperties(kernel, &props), ZE_RESULT_SUCCESS);
    expected.push_back(props);
  }
  sycl::free(data, queue);

  ASSERT_EQ(ptiFlushAllViews(), pti_result::PTI_SUCCESS);
  ASSERT_EQ(geometries.size(), expected.size());
  for (std::size_t i = 0; i < expected.size(); ++i) {
    SCOPED_TRACE("launch " + std::to_string(i));
    EXPECT_EQ(geometries[i].max_subgroup_size, expected[i].maxSubgroupSize);
    // The driver reports only the total, which PTI reports as static.
    EXPECT_EQ(geometries[i].static_local_mem_size, expected[i].localMemSize);
    EXPECT_EQ(geometries[i].dynamic_local_mem_size, 0U);
    EXPECT_EQ(geometries[i].private_mem_size, expected[i].privateMemSize);
    EXPECT_EQ(geometries[i].spill_mem_size, expected[i].spillMemSize);
    // 0 on a driver without the register file size query, and PTI must report the same.
    EXPECT_EQ(geometries[i].registers_per_hw_thread,
              pti::test::utils::level_zero::QueryRegistersPerHwThread(kernel));
  }
  // The total follows the local_accessor of each launch.
  EXPECT_GE(geometries[0].static_local_mem_size, kSmallLocalAccessorItems * sizeof(int));
  EXPECT_GE(geometries[1].static_local_mem_size, kLargeLocalAccessorItems * sizeof(int));
}

}  // namespace
