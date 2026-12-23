//
//==============================================================
// Copyright (C) Intel Corporation
//
// SPDX-License-Identifier: MIT
// =============================================================

#ifndef PTI_TOOLS_ZE_TIMER_HELPER_H_
#define PTI_TOOLS_ZE_TIMER_HELPER_H_

#include <level_zero/ze_api.h>

#include <algorithm>
#include <cstdint>
#include <limits>

#include "pti_assert.h"

struct CPUGPUTimeInterpolationHelper {
  constexpr static uint64_t kSyncDeltaDefault = 300000;  // 300000 ns == 300 us == 0.3 ms
  constexpr static uint64_t kNsecInSec = 1'000'000'000;

  struct StartShift {
    uint64_t ns;  // host-time offset of the start from the sync point
    bool skew;    // the start reads as before the sync point, or implausibly far after it
  };

  // Longest wait from a command's sync point to its start that is read as a wait, on a counter
  // narrower than 64 bits.
  constexpr static uint64_t kMaxStartDelaySec = 3600;

  // Largest span TicksToNs returns, ~146 years: a host time below 2^62 ns (until about 2116)
  // plus a shift plus a duration of at most this much each cannot overflow. Only corrupt
  // readings come near it.
  constexpr static uint64_t kMaxNs = (std::numeric_limits<uint64_t>::max)() / 4;

  // Ticks to nanoseconds without the overflow of ticks * 1e9: exact below the saturation point,
  // floor(kMaxNs / kNsecInSec) whole seconds, and kMaxNs from there on.
  constexpr static uint64_t TicksToNs(uint64_t ticks, uint64_t freq_hz) {
    if (ticks / freq_hz >= kMaxNs / kNsecInSec) {
      return kMaxNs;
    }
    return ((ticks / freq_hz) * kNsecInSec) + (((ticks % freq_hz) * kNsecInSec) / freq_hz);
  }

  // A command's duration. An end below the start means the timer wrapped, except on a 64-bit
  // counter, which does not wrap: there such a reading is corrupt, as is one TicksToNs saturates
  // on, and the duration is 0, as ShiftFromSyncPoint gives a corrupt start no shift.
  constexpr static uint64_t DurationNs(uint64_t start, uint64_t end, uint64_t mask,
                                       uint64_t freq_hz) {
    const uint64_t span_ns = TicksToNs((end - start) & mask, freq_hz);
    if (mask == (std::numeric_limits<uint64_t>::max)() && (end < start || span_ns == kMaxNs)) {
      return 0;
    }
    return span_ns;
  }

  // The sync point's device time is extrapolated from the last calibration (see
  // ZeCollector::GetDeviceTimestamps), so it can run ahead of the device: by a lot on a device
  // whose timer runs slower than the host, such as a simulator. The start then reads as before
  // the sync point. A 64-bit counter does not wrap, so there a start before the sync point is
  // skew, and one at or after it is a wait of exactly that distance, unless TicksToNs saturates on
  // it: that reading is corrupt, and counts as skew too. On a narrower counter the
  // readings cannot show whether it wrapped, so only the distances round the counter decide:
  //  1. a start under a second (at most 1/16 of the period) before the sync point is skew, even
  //     when a wait of nearly a full period would explain it as well;
  //  2. otherwise a start up to kMaxStartDelaySec after the sync point, going round the counter
  //     if it wrapped, is a wait;
  //  3. any other reading is skew, as no command waits longer than that to start.
  // So on a narrower counter a skew of a second or more reads as a wait whenever going forward
  // round it reaches the start within kMaxStartDelaySec; with a period under that, it always does.
  // Skew starts the command at its sync point, since it cannot start before it was submitted.
  // That drops the device's spacing between commands: one that shares the sync point, or was
  // submitted while an earlier one still ran, can overlap the earlier one in the trace.
  static StartShift ShiftFromSyncPoint(uint64_t device_start, uint64_t device_sync,
                                       uint64_t device_mask, uint64_t freq_hz) {
    if (device_mask == (std::numeric_limits<uint64_t>::max)()) {
      if (device_start >= device_sync) {
        const uint64_t wait_ns = TicksToNs(device_start - device_sync, freq_hz);
        if (wait_ns < kMaxNs) {
          return {wait_ns, false};
        }
      }
      return {0, true};
    }
    // Both are modulo the timer period.
    const uint64_t forward = (device_start - device_sync) & device_mask;
    const uint64_t backward = (device_sync - device_start) & device_mask;
    const uint64_t period_ticks = device_mask + 1;
    const uint64_t max_skew = (std::min)(freq_hz, period_ticks / 16);
    if ((backward != 0 && backward < max_skew) || forward > kMaxStartDelaySec * freq_hz) {
      return {0, true};
    }
    return {TicksToNs(forward, freq_hz), false};
  }

  // How far a start that ShiftFromSyncPoint read as skew lies before its sync point, modulo the
  // timer period.
  constexpr static uint64_t SkewNs(uint64_t device_start, uint64_t device_sync,
                                   uint64_t device_mask, uint64_t freq_hz) {
    return TicksToNs((device_sync - device_start) & device_mask, freq_hz);
  }

  ze_device_handle_t device_;

  // It is not GPU core or any other clock frequency,
  // this is the frequency of the GPU timer used for profiling needs,
  // expected that it is several MHz, e.g 12.5 MHz on PVC.
  // It is not expected to be higher than 500 MHz
  uint32_t gpu_timer_freq_hz_;
  uint64_t gpu_timer_mask_;
  uint64_t cpu_timestamp_;
  uint64_t gpu_timestamp_;
  uint64_t delta_ = kSyncDeltaDefault;
  uint64_t nsec_in_gpu_timer_tick_;
  CPUGPUTimeInterpolationHelper(ze_device_handle_t device, uint32_t gpu_timer_freq_hz,
                                uint64_t gpu_timer_mask, uint64_t sync_delta)
      : device_(device),
        gpu_timer_freq_hz_(gpu_timer_freq_hz),
        gpu_timer_mask_(gpu_timer_mask),
        cpu_timestamp_(0),
        gpu_timestamp_(0) {
    PTI_ASSERT(device_ != nullptr);
    PTI_ASSERT(gpu_timer_freq_hz != 0ULL);
    PTI_ASSERT(gpu_timer_mask != 0ULL);
    if (sync_delta != 0ULL) {
      delta_ = sync_delta;
    }
    nsec_in_gpu_timer_tick_ = kNsecInSec / gpu_timer_freq_hz_;
  }
  uint64_t GetNsecInGPUTimerTick() const { return nsec_in_gpu_timer_tick_; }
};

#endif  // PTI_TOOLS_ZE_TIMER_HELPER_H_
