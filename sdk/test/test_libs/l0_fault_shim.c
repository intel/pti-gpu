/*==============================================================
 * Copyright (C) Intel Corporation
 *
 * SPDX-License-Identifier: MIT
 * =============================================================
 *
 * Test-only Level Zero fault injection: shadows the loader's symbols (linked
 * first or LD_PRELOADed), fails the call selected by PtiL0FaultShimSetFailingCall()
 * or PTI_TEST_FAIL_L0_CALL, and forwards the rest. PTI_TEST_FAIL_L0_CALL_COUNT=N
 * fails only the first N matching calls.
 */

#define _GNU_SOURCE
#include <dlfcn.h>
#include <level_zero/zet_api.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Hidden by default in this project; these must interpose. */
#define SHIM_EXPORT __attribute__((visibility("default")))

/* 0x78000004 */
static const ze_result_t kInjectedResult = ZE_RESULT_ERROR_INVALID_ARGUMENT;

static const char* failing_call = NULL;
static unsigned hit_count = 0;
static unsigned match_count = 0;

SHIM_EXPORT void PtiL0FaultShimSetFailingCall(const char* call) {
  __atomic_store_n(&hit_count, 0, __ATOMIC_SEQ_CST);
  __atomic_store_n(&match_count, 0, __ATOMIC_SEQ_CST);
  __atomic_store_n(&failing_call, call, __ATOMIC_SEQ_CST);
}

SHIM_EXPORT unsigned PtiL0FaultShimHitCount(void) {
  return __atomic_load_n(&hit_count, __ATOMIC_SEQ_CST);
}

static int ShouldFail(const char* call) {
  const char* selected = __atomic_load_n(&failing_call, __ATOMIC_SEQ_CST);
  if (selected == NULL) {
    selected = getenv("PTI_TEST_FAIL_L0_CALL");
  }
  if (selected == NULL || strcmp(selected, call) != 0) {
    return 0;
  }
  const char* limit = getenv("PTI_TEST_FAIL_L0_CALL_COUNT");
  unsigned seen = __atomic_fetch_add(&match_count, 1, __ATOMIC_SEQ_CST);
  if (limit != NULL && seen >= strtoul(limit, NULL, 10)) {
    return 0;
  }
  __atomic_fetch_add(&hit_count, 1, __ATOMIC_SEQ_CST);
  /* stdout keeps it ordered with the sample's output. */
  printf("[l0_fault_shim] failing %s\n", call);
  fflush(stdout);
  return 1;
}

SHIM_EXPORT ze_result_t ZE_APICALL zetMetricQueryPoolCreate(
    zet_context_handle_t context, zet_device_handle_t device,
    zet_metric_group_handle_t metric_group, const zet_metric_query_pool_desc_t* desc,
    zet_metric_query_pool_handle_t* query_pool) {
  if (ShouldFail(__func__)) {
    return kInjectedResult;
  }
  typedef ze_result_t (*Fn)(zet_context_handle_t, zet_device_handle_t, zet_metric_group_handle_t,
                            const zet_metric_query_pool_desc_t*, zet_metric_query_pool_handle_t*);
  Fn next = (Fn)dlsym(RTLD_NEXT, __func__);
  return next ? next(context, device, metric_group, desc, query_pool)
              : ZE_RESULT_ERROR_UNINITIALIZED;
}

SHIM_EXPORT ze_result_t ZE_APICALL
zetContextActivateMetricGroups(zet_context_handle_t context, zet_device_handle_t device,
                               uint32_t count, zet_metric_group_handle_t* metric_groups) {
  /* Count 0 is teardown's deactivation; failing it would fake a start-path hit. */
  if (count > 0 && ShouldFail(__func__)) {
    return kInjectedResult;
  }
  typedef ze_result_t (*Fn)(zet_context_handle_t, zet_device_handle_t, uint32_t,
                            zet_metric_group_handle_t*);
  Fn next = (Fn)dlsym(RTLD_NEXT, __func__);
  return next ? next(context, device, count, metric_groups) : ZE_RESULT_ERROR_UNINITIALIZED;
}

SHIM_EXPORT ze_result_t ZE_APICALL zetMetricGroupGetProperties(
    zet_metric_group_handle_t metric_group, zet_metric_group_properties_t* properties) {
  if (ShouldFail(__func__)) {
    return kInjectedResult;
  }
  typedef ze_result_t (*Fn)(zet_metric_group_handle_t, zet_metric_group_properties_t*);
  Fn next = (Fn)dlsym(RTLD_NEXT, __func__);
  return next ? next(metric_group, properties) : ZE_RESULT_ERROR_UNINITIALIZED;
}

SHIM_EXPORT ze_result_t ZE_APICALL zeEventPoolCreate(ze_context_handle_t context,
                                                     const ze_event_pool_desc_t* desc,
                                                     uint32_t num_devices,
                                                     ze_device_handle_t* devices,
                                                     ze_event_pool_handle_t* event_pool) {
  if (ShouldFail(__func__)) {
    return kInjectedResult;
  }
  typedef ze_result_t (*Fn)(ze_context_handle_t, const ze_event_pool_desc_t*, uint32_t,
                            ze_device_handle_t*, ze_event_pool_handle_t*);
  Fn next = (Fn)dlsym(RTLD_NEXT, __func__);
  return next ? next(context, desc, num_devices, devices, event_pool)
              : ZE_RESULT_ERROR_UNINITIALIZED;
}
