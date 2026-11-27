//==============================================================
// Copyright (C) Intel Corporation
//
// SPDX-License-Identifier: MIT
// =============================================================
#ifndef SRC_VIEW_RECORD_INFO_
#define SRC_VIEW_RECORD_INFO_

#include <array>
#include <cstddef>

#include "pti/pti_view.h"

inline constexpr auto kReserved = 0;
// Number of pti_view_kind values: one place for this number. When you add a view kind, set
// the new last kind here, and add its line at the end of kViewSizeLookupTable below.
inline constexpr std::size_t kPtiViewKindCount = static_cast<std::size_t>(PTI_VIEW_SYCL_API) + 1;

// kViewSizeLookUpTable
//
// Table of view record enum identifiers to their size. The spot in the
// array corresponds to the underlying value of a member of the
// pti_view_kind enum, so the table has one entry for each view kind.
// Several kinds can share one record type: PTI_VIEW_DRIVER_API,
// PTI_VIEW_RUNTIME_API and PTI_VIEW_SYCL_API all use pti_view_record_api.
// GetViewSize() and list_of_api_view_state (view_helpers.h) are indexed by
// the kind value, so each kind needs its own entry.
//
// clang-format off
inline constexpr std::array<std::size_t, kPtiViewKindCount> kViewSizeLookupTable{
    kReserved,                                        // PTI_VIEW_INVALID
    sizeof(pti_view_record_kernel_v2),                // PTI_VIEW_DEVICE_GPU_KERNEL
    kReserved,                                        // PTI_VIEW_DEVICE_CPU_KERNEL
    sizeof(pti_view_record_api),                      // PTI_VIEW_DRIVER_API
    kReserved,                                        // PTI_VIEW_RESERVED
    sizeof(pti_view_record_overhead),                 // PTI_VIEW_COLLECTION_OVERHEAD
    sizeof(pti_view_record_api),                      // PTI_VIEW_RUNTIME_API
    sizeof(pti_view_record_external_correlation),     // PTI_VIEW_EXTERNAL_CORRELATION
    sizeof(pti_view_record_memory_copy_v2),           // PTI_VIEW_DEVICE_GPU_MEM_COPY
    sizeof(pti_view_record_memory_fill_v2),           // PTI_VIEW_DEVICE_GPU_MEM_FILL
    sizeof(pti_view_record_memory_copy_p2p_v3),       // PTI_VIEW_DEVICE_GPU_MEM_COPY_P2P
    sizeof(pti_view_record_synchronization),          // PTI_VIEW_DEVICE_SYNCHRONIZATION
    sizeof(pti_view_record_comms_v2),                 // PTI_VIEW_COMMUNICATION
    sizeof(pti_view_record_api),                      // PTI_VIEW_SYCL_API
};
// clang-format on

// A std::array with fewer values than its size compiles, and fills the rest with 0
// (kReserved). Stop the build if the line of the last kind is missing.
static_assert(kViewSizeLookupTable.back() != kReserved,
              "kViewSizeLookupTable: a view is missing in the views size lookup table.");

// SizeOfLargestViewRecord()
//
// Calculated at compile time (since we know all the records and their sizes)
//
// @return size of largest view record
inline constexpr auto SizeOfLargestViewRecord() {
  auto largest_record_size = kViewSizeLookupTable.front();

  for (const auto& record_size : kViewSizeLookupTable) {
    if (largest_record_size < record_size) {
      largest_record_size = record_size;
    }
  }
  return largest_record_size;
}

// GetViewSize()
//
// Convert pti_view_kind enum to actual size of record.
//
// @param view_kind pti_view_kind enum value
// @return size of record corresponding to view_kind
inline auto GetViewSize(pti_view_kind view_kind) {
  const auto view_kind_index = static_cast<std::size_t>(view_kind);
  if (view_kind_index >= std::size(kViewSizeLookupTable)) {
    return SIZE_MAX;
  }

  const auto view_size = kViewSizeLookupTable[view_kind_index];
  if (view_size == kReserved) {
    return SIZE_MAX;
  }

  return view_size;
}

// IsPtiViewKindValid()
//
// Returns true when view_kind has a positive record size,
// i.e. it is a view kind that can be enabled/disabled.
//
// @param view_kind pti_view_kind enum value
// @return true if view_kind is valid and enabled-able
inline bool IsPtiViewKindValid(pti_view_kind view_kind) {
  return GetViewSize(view_kind) != SIZE_MAX;
}

#endif  // SRC_VIEW_RECORD_INFO_
