//==============================================================
// Copyright (C) Intel Corporation
//
// SPDX-License-Identifier: MIT
// =============================================================

#ifndef PTI_LEVELZERO_ZE_KERNEL_PROPERTIES_H_
#define PTI_LEVELZERO_ZE_KERNEL_PROPERTIES_H_

#include <level_zero/driver_experimental/zex_module.h>
#include <level_zero/ze_api.h>
#include <level_zero/ze_stypes.h>

#include <array>
#include <cstdint>
#include <cstring>

#include "overhead_kinds.h"
#include "pti_assert.h"

// Per-kernel properties reported by zeKernelGetProperties. The local memory size includes the
// dynamic local memory set through kernel arguments, so it holds for the launch appended next.
struct ZeKernelProperties {
  uint32_t max_subgroup_size = 0;
  uint32_t local_mem_size = 0;
  uint32_t private_mem_size = 0;
  uint32_t spill_mem_size = 0;
  uint32_t registers_per_hw_thread = 0;
  std::array<uint32_t, 3> required_group_size = {};  // reqd_work_group_size, 0 if none
};

inline ZeKernelProperties GetKernelProperties(ze_kernel_handle_t kernel) {
  PTI_ASSERT(kernel != nullptr);
  zex_kernel_register_file_size_exp_t register_file_size;
  std::memset(&register_file_size, 0, sizeof(register_file_size));
  register_file_size.stype = ZEX_STRUCTURE_KERNEL_REGISTER_FILE_SIZE_EXP;
  ze_kernel_properties_t props;
  std::memset(&props, 0, sizeof(props));
  props.stype = ZE_STRUCTURE_TYPE_KERNEL_PROPERTIES;
  // Drivers ignore extended structures they don't support, so without the query the size stays 0.
  props.pNext = &register_file_size;
  overhead::Init();
  ze_result_t status = zeKernelGetProperties(kernel, &props);
  overhead_fini(zeKernelGetProperties_id);
  PTI_ASSERT(status == ZE_RESULT_SUCCESS);
  return {props.maxSubgroupSize,
          props.localMemSize,
          props.privateMemSize,
          props.spillMemSize,
          register_file_size.registerFileSize,
          {props.requiredGroupSizeX, props.requiredGroupSizeY, props.requiredGroupSizeZ}};
}

#endif  // PTI_LEVELZERO_ZE_KERNEL_PROPERTIES_H_
