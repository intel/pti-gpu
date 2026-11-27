//==============================================================
// Copyright (C) Intel Corporation
//
// SPDX-License-Identifier: MIT
// =============================================================

#ifndef PTI_SRC_SYCL_API_NAMES_H_
#define PTI_SRC_SYCL_API_NAMES_H_

#include <cstdint>
#include <unordered_map>

#include "pti/pti_sycl_api_ids.h"

// Names of the SYCL host operations of PTI_VIEW_SYCL_API (pti_api_id_sycl).
// Written by hand, as pti_sycl_api_ids.h. The names follow the SYCL runtime names.
inline const std::unordered_map<uint32_t, const char*> kSyclApiNames = {
    {pti_api_id_sycl::sycl_submit_id, "queue.submit"},
    {pti_api_id_sycl::sycl_queue_wait_id, "queue.wait"},
    {pti_api_id_sycl::sycl_event_wait_id, "event.wait"},
    {pti_api_id_sycl::sycl_barrier_id, "queue.barrier"},
    {pti_api_id_sycl::sycl_host_task_id, "host_task"},
    {pti_api_id_sycl::sycl_memcpy_id, "queue.memcpy"},
    {pti_api_id_sycl::sycl_memset_id, "queue.memset"},
    {pti_api_id_sycl::sycl_fill_id, "queue.fill"},
    {pti_api_id_sycl::sycl_prefetch_id, "queue.prefetch"},
    {pti_api_id_sycl::sycl_internal_wait_id, "internal_wait"},
};

// True for an ID of pti_sycl_api_ids.h (a SYCL host operation of PTI_VIEW_SYCL_API). False for a
// Unified Runtime ID, and for a value above PTI_API_ID_SYCL_START that is not a defined ID.
// The table above is the one list of all IDs, so a new ID needs only a new line there.
inline bool IsSyclApiId(uint32_t api_id) { return kSyclApiNames.count(api_id) != 0; }

#endif  // PTI_SRC_SYCL_API_NAMES_H_
