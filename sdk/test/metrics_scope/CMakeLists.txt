# ==============================================================
# Copyright (C) Intel Corporation
#
# SPDX-License-Identifier: MIT
# ==============================================================
#
# Metrics Scope tests that run the metrics_scope sample once and check its exit code and
# output. The sample is referenced as a target, so these tests check the shipped sample.

include(${CMAKE_CURRENT_SOURCE_DIR}/../cmake/pti_add_sample_check.cmake)
set(PTI_SAMPLE_CHECK_REJECT "Error: Exception" "Error: Unknown exception" "PTI CALL FAILED")
set(PTI_TWO_GPU_SKIP "out of range \\(have 1 device|PTI_ERROR_METRICS_SCOPE_DEVICE_TYPE_NOT_UNIFORM")

if(TARGET metrics_scope)
  # Devices 0 and 1 are profiled, but kernels run only on device 1. Device 0's buffer stays
  # empty, which is not an error: the sample must still report device 1's records and exit 0.
  pti_add_sample_check(run-metrics-scope-idle-device
    SAMPLE metrics_scope
    ARGS --devices 0,1 --workload 1 --size 64 --repeat 2
    EXPECT_RC 0
    REQUIRE "No records collected on this device" "Calculated records: 2([^0-9]|$)"
            "Example completed successfully"
    REJECT ${PTI_SAMPLE_CHECK_REJECT}
    SKIP "${PTI_TWO_GPU_SKIP}"
    LABELS functional samples metrics hw-metrics-scope
    PROPERTIES ${PTI_METRIC_TEST_PROPS})
endif()

# The error-path tests below inject a Level Zero failure through l0_fault_shim. They are not
# labeled "samples": the sanitizer jobs run that label, and ASan aborts when an LD_PRELOADed
# library loads before its runtime.
if(TARGET metrics_scope AND TARGET l0_fault_shim)
  set(PTI_POOL_FAILURE_ENV
    "LD_PRELOAD=$<TARGET_FILE:l0_fault_shim>" "PTI_TEST_FAIL_L0_CALL=zetMetricQueryPoolCreate")
  set(PTI_POOL_FAILURE_REQUIRE
    "\\[l0_fault_shim\\] failing zetMetricQueryPoolCreate"
    "metrics collection could not start on this device"
    "no metrics were collected")

  # Query pool creation fails on the only profiled device, so its kernels run but nothing is
  # collected. The sample must say so and exit 1, not report success; a failing PTI call or a
  # workload exception must not stand in for that exit code.
  pti_add_sample_check(run-metrics-scope-no-data
    SAMPLE metrics_scope
    ARGS --devices 0 --workload 0 --size 64 --repeat 2
    ENV ${PTI_POOL_FAILURE_ENV}
    EXPECT_RC 1
    REQUIRE ${PTI_POOL_FAILURE_REQUIRE}
    REJECT "Example completed successfully" ${PTI_SAMPLE_CHECK_REJECT}
    LABELS functional metrics hw-metrics-scope error-path
    PROPERTIES ${PTI_METRIC_TEST_PROPS})

  # Query pool creation fails on device 0 only. Device 1 must still collect its 2 records,
  # and the sample must still exit 1 for device 0.
  pti_add_sample_check(run-metrics-scope-one-device-no-data
    SAMPLE metrics_scope
    ARGS --devices 0,1 --workload 0,1 --size 64 --repeat 2
    ENV ${PTI_POOL_FAILURE_ENV} PTI_TEST_FAIL_L0_CALL_COUNT=1
    EXPECT_RC 1
    REQUIRE ${PTI_POOL_FAILURE_REQUIRE} "Number of collection buffers: 2" "Calculated records: 2([^0-9]|$)"
    REJECT "Example completed successfully" ${PTI_SAMPLE_CHECK_REJECT}
    SKIP "${PTI_TWO_GPU_SKIP}"
    LABELS functional metrics hw-metrics-scope error-path
    PROPERTIES ${PTI_METRIC_TEST_PROPS})
endif()
