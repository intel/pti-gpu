// Copyright (C) Intel Corporation
// SPDX-License-Identifier: MIT

#include <algorithm>
#include <cstddef>
#include <cstdint>

#include "levelzero/ze_collector.h"
#include "tracer.h"
#include "collector_cleanup_regression.h"

// Exercise ownership without a GPU; lifecycle callbacks use a stubbed driver.
extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  if (size == 0) return 0;
  utils::SetEnv("UNITRACE_ChromeEventBufferSize", "4");
  static const bool cleanup_checked = [] {
    collector_cleanup_regression::Run();
    return true;
  }();
  (void)cleanup_checked;
  {
    TraceBuffer buffer;
    if (data[0] & 1) {
      buffer.Finalize();
      buffer.Finalize();
    }
  }
#if BUILD_WITH_OPENCL
  {
    ClTraceBuffer buffer;
    if (data[0] & 1) {
      buffer.Finalize();
      buffer.Finalize();
    }
  }
#endif
  const size_t registered = global_device_submissions_ ? global_device_submissions_->size() : 0;
  constexpr uint64_t profile_id = UINT64_MAX;
  {
    ZeDeviceSubmissions submissions;
    ZeKernelProfileRecord profile{};
    profile.instance_id_ = profile_id;
    // Also compile against the old raw-pointer field to reproduce the baseline leak.
    profile.metrics_ = decltype(profile.metrics_)(
        new std::vector<uint8_t>(data, data + std::min(size, size_t{64})));
    submissions.kernel_profiles_.emplace(profile_id, std::move(profile));
    if (data[0] & 1) {
      const std::lock_guard<std::shared_mutex> lock(global_device_submissions_mutex_);
      submissions.Finalize();
    }

    // Recorded descriptors own their queries; submitted copies only borrow that pointer.
    ZeCommandList recorded;
    for (size_t i = 0; i < std::min(size, size_t{32}); ++i) {
      auto* original = new ZeCommand{};
      auto* query = (data[i] & 8) ? new ZeCommandMetricQuery{} : nullptr;
      original->command_metric_query_ = query;
      recorded.commands_.push_back(original);
      if (query) recorded.metric_queries_.push_back(query);
      auto* command_copy = submissions.GetKernelCommand();
      *command_copy = *original;
      auto* query_copy = query ? submissions.GetCommandMetricQuery() : nullptr;
      if (query_copy) *query_copy = *query;
      switch (data[i] % 3) {
        case 0:
          submissions.StageKernelCommand(command_copy);
          submissions.StageCommandMetricQuery(query_copy);
          break;
        case 1:
          submissions.SubmitKernelCommand(command_copy);
          if (query_copy) submissions.SubmitCommandMetricQuery(query_copy);
          break;
        default:
          submissions.commands_free_pool_.push_back(command_copy);
          if (query_copy) submissions.metric_queries_free_pool_.push_back(query_copy);
          break;
      }
    }
    if (data[0] & 4) submissions.RevertStagedKernelCommandAndMetricQueries();
  }
  if (global_device_submissions_->size() != registered) __builtin_trap();
  auto profile = global_kernel_profiles_.find(profile_id);
  if (profile == global_kernel_profiles_.end() || !profile->second.metrics_ ||
      profile->second.metrics_->empty() || profile->second.metrics_->front() != data[0]) {
    __builtin_trap();
  }
  // LeakSanitizer checks that erasing the last profile copy releases its payload.
  global_kernel_profiles_.erase(profile);
  return 0;
}
