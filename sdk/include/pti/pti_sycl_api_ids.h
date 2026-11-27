//==============================================================
// Copyright (C) Intel Corporation
//
// SPDX-License-Identifier: MIT
// =============================================================

#ifndef PTI_SYCL_API_IDS_H_
#define PTI_SYCL_API_IDS_H_

/**
 * @file pti_sycl_api_ids.h
 * @brief API IDs of SYCL host operations, reported in the PTI_VIEW_SYCL_API view.
 *
 * Written by hand, not generated.
 *
 * The records of PTI_VIEW_SYCL_API have _api_group = PTI_API_GROUP_SYCL, the same group as
 * the Unified Runtime calls of PTI_VIEW_RUNTIME_API (pti_api_id_runtime_sycl). The IDs of this
 * file are above PTI_API_ID_SYCL_START, and the Unified Runtime IDs are below it, so one
 * value of _api_id always identifies one API.
 */

/**
 * @brief IDs of SYCL host operations
 */
typedef enum _pti_api_id_sycl {
  // Public and frozen: never change PTI_API_ID_SYCL_START or the IDs below, as for the published
  // Level Zero and Unified Runtime API IDs. Add a new ID only at the end of this enum, with the
  // next value. The generated Unified Runtime IDs must stay below PTI_API_ID_SYCL_START:
  // src/gen_tracing_callbacks.py reads this value and stops the build if one does not.
  PTI_API_ID_SYCL_START = 1000000,  //!< Reserved; all Unified Runtime API IDs are below it
  sycl_submit_id = 1000001,         //!< queue.submit() and the queue shortcuts (parallel_for...)
  sycl_queue_wait_id = 1000002,     //!< queue.wait(), queue.wait_and_throw()
  sycl_event_wait_id = 1000003,     //!< event.wait(), event.wait_and_throw()
  sycl_barrier_id = 1000004,        //!< handler.ext_oneapi_barrier(). The SYCL runtime sends no
                                    //!< event for queue.ext_oneapi_submit_barrier(): PTI reports
                                    //!< only its Unified Runtime call
  sycl_host_task_id = 1000005,      //!< handler.host_task()
  sycl_memcpy_id = 1000006,    //!< queue.memcpy(), queue.copy(), handler.memcpy(), handler.copy()
  sycl_memset_id = 1000007,    //!< queue.memset(), handler.memset()
  sycl_fill_id = 1000008,      //!< queue.fill(), handler.fill()
  sycl_prefetch_id = 1000009,  //!< queue.prefetch(), handler.prefetch()
  sycl_internal_wait_id = 1000010,  //!< a wait of the SYCL runtime itself, not of the application:
                                    //!< for a buffer write-back or a host accessor
} pti_api_id_sycl;

#endif  // PTI_SYCL_API_IDS_H_
