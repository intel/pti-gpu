//==============================================================
// Copyright (C) 2026 Intel Corporation
//
// SPDX-License-Identifier: MIT
// =============================================================

// Device timestamp extrapolation for Level Zero submissions. Depends only on the Level Zero
// headers, so it can be unit tested without the loader (test/cpp_test/timestamp_anchor).

#ifndef VTUNE_LITE_UTILS_ZE_TIMESTAMP_H_
#define VTUNE_LITE_UTILS_ZE_TIMESTAMP_H_

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <string>

#include <level_zero/ze_api.h>

#include "utils/utils.h"
#include "utils/utils_host.h"

// zeDeviceGetGlobalTimestamps() is a kernel driver query (on xe it force-wakes the GT and reads MMIO)
// that costs >10 us. Submissions only need a host/device timestamp pair in the same time base, so each
// thread keeps a per-device anchor and extrapolates the device time from the host clock, re-anchoring
// every VTUNE_LITE_TimestampResyncInterval microseconds (0 queries the driver on every call).
struct ZeTimestampAnchor {
  ze_device_handle_t device_;
  uint64_t host_time_;          // in ns
  uint64_t device_time_;        // in ticks
  uint64_t calib_host_time_;    // start of the current rate measurement, in ns
  uint64_t calib_device_time_;  // in ticks
  double ticks_per_ns_;
  double nominal_ticks_per_ns_;
  double half_wrap_ns_;         // half of the device timer period, in ns
  uint64_t mask_;
  uint32_t bad_rate_count_;     // consecutive implausible rates observed between anchors
  bool disabled_;               // query the driver on every call
  uint64_t min_query_ns_;       // fastest driver query seen, in ns
  bool restart_calib_;          // start the next rate measurement at the next driver query
  bool confirmed_;              // a second driver query agreed with the anchor, so it can be extrapolated
  uint64_t rate_span_ns_;       // host time over which ticks_per_ns_ was measured, 0 for the nominal rate
};

// A single implausible rate can come from the driver being preempted between reading the host and
// the device time, so only this many in a row turn extrapolation off. One bad pair can fail two
// checks: when it is compared with the anchor, and when the next pair is compared with it.
constexpr uint32_t kMaxBadTimestampRates = 4;

// The device timer may deviate from its nominal frequency by at most this fraction.
constexpr double kMaxTimestampRateError = 0.001;

// A host/device pair confirms an anchor if its device time differs from the one extrapolated from the
// anchor by at most this much (plus the possible rate error over the gap between them).
constexpr uint64_t kMaxTimestampPairErrorNs = 10000;

// A driver query that takes this much longer than the fastest one was likely preempted between
// reading the host and the device time, so its pair is used for that call only.
constexpr uint64_t kMaxTimestampQueryDelayNs = 50000;

// Devices beyond this number per thread query the driver on every call.
constexpr uint32_t kMaxTimestampAnchors = 16;

// The rate is measured over at least this long, also across resyncs that are closer together, so the
// host/device pairing error of the driver (a few microseconds) does not dominate it.
constexpr uint64_t kMinTimestampRateIntervalNs = 1000000;

inline uint64_t GetTimestampResyncInterval() {
  static const uint64_t interval = [] {
    uint64_t ns = 0;
    std::string env = utils::GetEnv("VTUNE_LITE_TimestampResyncInterval");
    if (!ParseTimestampResyncInterval(env, ns)) {
      std::cerr << "[WARNING] Invalid VTUNE_LITE_TimestampResyncInterval " << env << ": expected 0 to "
                << kMaxTimestampResyncIntervalUs << " microseconds, using " << kDefaultTimestampResyncIntervalUs << std::endl;
    }
    return ns;
  }();
  return interval;
}

// How much a submit time may exceed the start of its command: extrapolation error stays far below the
// resync interval, and the driver's own host/device pairing is off by at most a few microseconds.
inline uint64_t GetSubmitTimeTolerance(uint64_t interval) {
  return (std::max)(interval, kMinTimestampRateIntervalNs);  // in ns
}

// Reported once per process: without extrapolation, device profiling has the overhead of a driver query per submission.
inline void WarnTimestampExtrapolationDisabled(const char* reason) {
  static std::atomic<bool> warned(false);
  if (!warned.exchange(true)) {
    std::cerr << "[WARNING] Device timestamps cannot be extrapolated (" << reason
              << "). The driver is queried on every submission, which increases device profiling overhead." << std::endl;
  }
}

// Device ticks from the submit time of a command to its start, both masked to the device timer.
// The submit time can be slightly after the start (see ZeTimestampExtrapolator), also
// across a timer rollover; such a gap of at most tolerance_ns counts as 0 instead of as a rollover.
inline uint64_t GetSubmitToStartTicks(uint64_t submit, uint64_t start, uint64_t mask, double ns_per_cycle, uint64_t tolerance_ns) {
  uint64_t backward = (submit - start) & mask;
  if ((backward != 0) && (backward <= mask / 2) &&
      (static_cast<double>(backward) * ns_per_cycle <= static_cast<double>(tolerance_ns))) {
    return 0;
  }
  return (start - submit) & mask;
}

// Extrapolates device timestamps from per-device anchors of one thread. Platform supplies the clock
// and the driver (ZeTimestampPlatform in utils_ze.h; a fake one in test/cpp_test/timestamp_anchor):
//   static uint64_t HostTime();                                profiler host time, in ns
//   static uint64_t ResyncInterval();                          in ns, 0 queries the driver on every call
//   static ze_result_t GlobalTimestamps(device, host*, ticks*) zeDeviceGetGlobalTimestamps()
//   static bool TimerProperties(device, ticks_per_ns&, mask&)  nominal timer frequency and valid bits
// Instances are meant to be thread_local and zero-initialized.
template <typename Platform>
class ZeTimestampExtrapolator {
 public:
  // Returns a host timestamp (in the Platform::HostTime() time base) and the device timestamp at that time.
  ze_result_t GetGlobalTimestamps(ze_device_handle_t device, uint64_t& host_timestamp, uint64_t& device_timestamp) {
    uint64_t interval = Platform::ResyncInterval();
    ZeTimestampAnchor* anchor = nullptr;
    if (interval != 0) {
      anchor = Find(device);
      if ((anchor != nullptr) && !anchor->disabled_ && anchor->confirmed_) {
        uint64_t now = Platform::HostTime();
        if ((now >= anchor->host_time_) && (now - anchor->host_time_ < GetWindow(*anchor, interval))) {
          host_timestamp = now;
          device_timestamp = (anchor->device_time_ + static_cast<uint64_t>(static_cast<double>(now - anchor->host_time_) * anchor->ticks_per_ns_)) & anchor->mask_;
          return ZE_RESULT_SUCCESS;
        }
      }
    }

    uint64_t before = (interval != 0) ? Platform::HostTime() : 0;
    ze_result_t status = Platform::GlobalTimestamps(device, &host_timestamp, &device_timestamp);
    if ((interval == 0) || (status != ZE_RESULT_SUCCESS) || ((anchor != nullptr) && anchor->disabled_)) {
      return status;
    }

    // Extrapolation is only valid if the driver's host timestamp is in the same time base as
    // Platform::HostTime(). Otherwise, query the driver on every call for this device.
    uint64_t after = Platform::HostTime();
    bool same_clock = (host_timestamp + 1000 >= before) && (host_timestamp <= after + 1000);

    if (anchor == nullptr) {
      Add(device, host_timestamp, device_timestamp, same_clock, after - before);
      return status;
    }

    if (!same_clock) {
      anchor->disabled_ = true;
      WarnTimestampExtrapolationDisabled("the driver host time is not in the profiler time base");
      return status;
    }

    uint64_t duration = after - before;
    if (duration < anchor->min_query_ns_) {
      anchor->min_query_ns_ = duration;
    } else if (duration - anchor->min_query_ns_ > kMaxTimestampQueryDelayNs) {
      return status;  // the anchor has expired, so the next call queries the driver again
    }

    // A single pair can be off (the driver preempted between its host and device reads, without a
    // slow query), so a pair is only extrapolated from after the next one agrees with it.
    if (!anchor->confirmed_) {
      if (!Agrees(*anchor, host_timestamp, device_timestamp)) {
        Strike(*anchor);
        anchor->host_time_ = host_timestamp;
        anchor->device_time_ = device_timestamp;
        anchor->calib_host_time_ = host_timestamp;
        anchor->calib_device_time_ = device_timestamp;
        anchor->restart_calib_ = false;
        return status;
      }
      anchor->confirmed_ = true;
    }

    if (Recalibrate(*anchor, host_timestamp, device_timestamp)) {
      anchor->host_time_ = host_timestamp;
      anchor->device_time_ = device_timestamp;
    }
    return status;
  }

  // For tests.
  const ZeTimestampAnchor* GetAnchor(ze_device_handle_t device) const {
    return const_cast<ZeTimestampExtrapolator*>(this)->Find(device);
  }
  uint32_t GetAnchorCount() const { return count_; }

 private:
  ZeTimestampAnchor* Find(ze_device_handle_t device) {
    for (uint32_t i = 0; i < count_; i++) {
      if (anchors_[i].device_ == device) {
        return &anchors_[i];
      }
    }
    return nullptr;
  }

  void Add(ze_device_handle_t device, uint64_t host_timestamp, uint64_t device_timestamp, bool same_clock, uint64_t query_ns) {
    double ticks_per_ns = 0;
    uint64_t mask = 0;
    if ((count_ >= kMaxTimestampAnchors) || !Platform::TimerProperties(device, ticks_per_ns, mask) || (ticks_per_ns <= 0)) {
      return;
    }
    // In double, so a 64-bit mask does not overflow to 0.
    double half_wrap_ns = (static_cast<double>(mask) + 1.0) / ticks_per_ns / 2;
    anchors_[count_++] = {device, host_timestamp, device_timestamp, host_timestamp, device_timestamp,
                          ticks_per_ns, ticks_per_ns, half_wrap_ns, mask, 0, !same_clock, query_ns, false, false, 0};
    if (!same_clock) {
      WarnTimestampExtrapolationDisabled("the driver host time is not in the profiler time base");
    }
  }

  // How long an anchor is extrapolated from. The error grows with the rate error times this time, and
  // the rate error with the driver's pairing error over the span the rate was measured over. So it
  // starts at kMinTimestampRateIntervalNs with the nominal rate, then at most doubles the measured span
  // until it reaches the resync interval.
  static uint64_t GetWindow(const ZeTimestampAnchor& anchor, uint64_t interval) {
    return (std::min)(interval, (std::max)(kMinTimestampRateIntervalNs, 2 * anchor.rate_span_ns_));
  }

  // Whether a pair agrees with the anchor at the anchor's rate.
  static bool Agrees(const ZeTimestampAnchor& anchor, uint64_t host_timestamp, uint64_t device_timestamp) {
    if (host_timestamp < anchor.host_time_) {
      return false;
    }
    double gap_ns = static_cast<double>(host_timestamp - anchor.host_time_);
    if (gap_ns >= anchor.half_wrap_ns_) {
      return false;
    }
    double ticks = static_cast<double>((device_timestamp - anchor.device_time_) & anchor.mask_);
    double error_ns = std::abs(ticks - gap_ns * anchor.ticks_per_ns_) / anchor.ticks_per_ns_;
    return error_ns <= static_cast<double>(kMaxTimestampPairErrorNs) + gap_ns * kMaxTimestampRateError;
  }

  static void Strike(ZeTimestampAnchor& anchor) {
    if (++anchor.bad_rate_count_ >= kMaxBadTimestampRates) {
      // An extrapolated submit time could exceed the start of its command by more than
      // GetSubmitTimeTolerance().
      anchor.disabled_ = true;
      WarnTimestampExtrapolationDisabled("the device timer does not match its nominal frequency, or the driver host and device times are inconsistent");
    }
  }

  // The device timer drifts from its nominal frequency (~50 ppm measured on BMG), so use the rate
  // observed since the start of the measurement if it is plausible. The measurement spans resyncs
  // until it is long enough, and restarts if the timer could have wrapped in between.
  // An implausible rate does not tell which of its two pairs is off, so neither is used again: the
  // pair is not adopted as the anchor, the next measurement starts at the next driver query, and
  // extrapolation waits until a pair agrees with the anchor again.
  // Returns whether the pair can become the anchor.
  static bool Recalibrate(ZeTimestampAnchor& anchor, uint64_t host_timestamp, uint64_t device_timestamp) {
    bool restart = anchor.restart_calib_ || (host_timestamp < anchor.calib_host_time_);
    uint64_t host_delta = restart ? 0 : (host_timestamp - anchor.calib_host_time_);
    if (static_cast<double>(host_delta) >= anchor.half_wrap_ns_) {
      restart = true;
    } else if (host_delta >= kMinTimestampRateIntervalNs) {
      uint64_t device_delta = (device_timestamp - anchor.calib_device_time_) & anchor.mask_;
      double rate = static_cast<double>(device_delta) / static_cast<double>(host_delta);
      if (std::abs(rate - anchor.nominal_ticks_per_ns_) >= anchor.nominal_ticks_per_ns_ * kMaxTimestampRateError) {
        Strike(anchor);
        anchor.restart_calib_ = true;
        anchor.confirmed_ = false;
        return false;
      }
      anchor.ticks_per_ns_ = rate;
      anchor.rate_span_ns_ = host_delta;
      anchor.bad_rate_count_ = 0;
      restart = true;
    }
    if (restart) {
      anchor.calib_host_time_ = host_timestamp;
      anchor.calib_device_time_ = device_timestamp;
      anchor.restart_calib_ = false;
    }
    return true;
  }

  ZeTimestampAnchor anchors_[kMaxTimestampAnchors];
  uint32_t count_;
};

#endif  // VTUNE_LITE_UTILS_ZE_TIMESTAMP_H_
