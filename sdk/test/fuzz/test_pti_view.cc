//==============================================================
// Copyright (C) Intel Corporation
//
// SPDX-License-Identifier: MIT
// =============================================================

#include <fuzzer/FuzzedDataProvider.h>
#include <level_zero/ze_api.h>
#include <pti/pti_view.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>

#include "utils/test_helpers.h"

namespace {

constexpr std::size_t kMaxOperationsPerInput = 32;
constexpr uint8_t kMaxCallsPerOperation = 32;
// PTI rejects a first buffer that cannot hold its largest record.
constexpr std::size_t kBufferSize = 4 * std::max({
                                            sizeof(pti_view_record_kernel_v3),
                                            sizeof(pti_view_record_api),
                                            sizeof(pti_view_record_overhead),
                                            sizeof(pti_view_record_external_correlation),
                                            sizeof(pti_view_record_memory_copy_v2),
                                            sizeof(pti_view_record_memory_fill_v2),
                                            sizeof(pti_view_record_memory_copy_p2p_v3),
                                            sizeof(pti_view_record_synchronization),
                                            sizeof(pti_view_record_comms_v2),
                                        });

// Stops the fuzzer when a check fails. libFuzzer saves the input as a crash.
void Require(bool condition, const char* what) {
  if (!condition) {
    std::fprintf(stderr, "PTI fuzz check failed: %s\n", what);
    std::abort();
  }
}

void SkipIf(bool condition, const char* what) {
  if (condition) {
    std::fprintf(stderr, "PTI fuzz skipped: %s\n", what);
    std::exit(pti::test::utils::kSkipReturnCode);
  }
}

std::atomic<bool>& NullBuffers() {
  static std::atomic<bool> null_buffers{false};
  return null_buffers;
}

ze_driver_handle_t& Driver() {
  static ze_driver_handle_t driver = nullptr;
  return driver;
}

void BufferRequested(unsigned char** buffer, std::size_t* buffer_size) {
  // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
  try {
    *buffer = NullBuffers() ? nullptr : new unsigned char[kBufferSize];
    *buffer_size = kBufferSize;
  } catch (...) {
    *buffer = nullptr;
    *buffer_size = 0;
  }
}

std::atomic<std::size_t>& DeliveredBytes() {
  static std::atomic<std::size_t> delivered_bytes{0};
  return delivered_bytes;
}

// NOLINTNEXTLINE(readability-non-const-parameter): the type ptiViewSetCallbacks takes
void BufferCompleted(unsigned char* buffer, std::size_t /*buffer_size*/, std::size_t used_bytes) {
  DeliveredBytes() += used_bytes;
  delete[] buffer;  // NOLINT(cppcoreguidelines-owning-memory)
}

enum class Operation : uint8_t {
  kSetNullBuffers = 0,
  kZeDeviceGet = 1,
  kMaxValue = kZeDeviceGet,
};

}  // namespace

extern "C" {
int LLVMFuzzerInitialize(int* /*argc*/, char*** /*argv*/) {
  pti::test::utils::SetEnvIfUnset("PTILOG_LEVEL", "critical");
  // Look for a driver before the first PTI call, because PTI aborts in ptiViewSetCallbacks when
  // no Level Zero driver is installed.
  uint32_t count = 1;
  ze_init_driver_type_desc_t driver_type{
      ZE_STRUCTURE_TYPE_INIT_DRIVER_TYPE_DESC,
      nullptr,
      ZE_INIT_DRIVER_TYPE_FLAG_GPU,
  };
  const auto driver_result = zeInitDrivers(&count, &Driver(), &driver_type);
  SkipIf(driver_result == ZE_RESULT_ERROR_UNINITIALIZED, "No Level Zero driver found");
  Require(driver_result == ZE_RESULT_SUCCESS && count == 1, "zeInitDrivers failed");

  const auto result = ptiViewSetCallbacks(BufferRequested, BufferCompleted);
  Require(result != PTI_ERROR_NOT_IMPLEMENTED, "libpti did not load");
  Require(result == PTI_SUCCESS, "ptiViewSetCallbacks failed");
  Require(ptiViewEnable(PTI_VIEW_DRIVER_API) == PTI_SUCCESS, "ptiViewEnable failed");

  // Checks that PTI delivers records. Otherwise every input would pass without testing anything.
  uint32_t device_count = 0;
  Require(zeDeviceGet(Driver(), &device_count, nullptr) == ZE_RESULT_SUCCESS, "zeDeviceGet failed");
  Require(ptiFlushAllViews() == PTI_SUCCESS, "ptiFlushAllViews failed");
  Require(DeliveredBytes() > 0, "PTI delivered no driver API records");
  return 0;
}

int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  FuzzedDataProvider fuzzed_data(data, size);
  for (std::size_t operations = 0;
       operations < kMaxOperationsPerInput && fuzzed_data.remaining_bytes() > 0; ++operations) {
    switch (fuzzed_data.ConsumeEnum<Operation>()) {
      case Operation::kSetNullBuffers:
        NullBuffers() = fuzzed_data.ConsumeBool();
        break;
      case Operation::kZeDeviceGet: {
        const auto calls = fuzzed_data.ConsumeIntegralInRange<uint8_t>(1, kMaxCallsPerOperation);
        for (uint8_t call = 0; call < calls; ++call) {
          uint32_t device_count = 0;
          Require(zeDeviceGet(Driver(), &device_count, nullptr) == ZE_RESULT_SUCCESS,
                  "zeDeviceGet failed");
        }
        break;
      }
    }
  }
  NullBuffers() = false;
  Require(ptiFlushAllViews() == PTI_SUCCESS, "ptiFlushAllViews failed");
  return 0;
}
}
