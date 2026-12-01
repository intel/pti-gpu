//==============================================================
// Copyright (C) Intel Corporation
//
// SPDX-License-Identifier: MIT
// =============================================================
#ifndef TEST_UTILS_ZE_REGISTER_FILE_HELPER_H_
#define TEST_UTILS_ZE_REGISTER_FILE_HELPER_H_

#include <gtest/gtest.h>
#include <level_zero/driver_experimental/zex_module.h>
#include <level_zero/ze_api.h>
#include <level_zero/ze_stypes.h>

#include <cstdint>

namespace pti::test::utils::level_zero {

// The registers each hardware thread of the kernel gets, from its GRF mode. The query has no
// extension name or capability to check, and drivers ignore extended structures they don't
// support, so a driver without it leaves the size at 0. One that has it reports the GRF count the
// kernel was compiled for, which is never 0.
inline uint32_t QueryRegistersPerHwThread(ze_kernel_handle_t kernel) {
  zex_kernel_register_file_size_exp_t register_file_size = {};
  register_file_size.stype = ZEX_STRUCTURE_KERNEL_REGISTER_FILE_SIZE_EXP;
  ze_kernel_properties_t properties = {};
  properties.stype = ZE_STRUCTURE_TYPE_KERNEL_PROPERTIES;
  properties.pNext = &register_file_size;
  EXPECT_EQ(zeKernelGetProperties(kernel, &properties), ZE_RESULT_SUCCESS);
  return register_file_size.registerFileSize;
}

}  // namespace pti::test::utils::level_zero

#endif  // TEST_UTILS_ZE_REGISTER_FILE_HELPER_H_
