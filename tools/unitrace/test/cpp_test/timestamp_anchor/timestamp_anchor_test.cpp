//==============================================================
// Copyright (C) 2026 Intel Corporation
//
// SPDX-License-Identifier: MIT
// =============================================================

// Unit test of the device timestamp extrapolation in utils_ze_timestamp.h
// (ZeTimestampExtrapolator, GetSubmitToStartTicks()) with a fake host
// clock and device timer.

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <iostream>

#include "utils_ze_timestamp.h"

static int failures = 0;

#define CHECK(cond)                                                              \
  do {                                                                           \
    if (!(cond)) {                                                               \
      std::cerr << "[FAILED] " << __FILE__ << ":" << __LINE__ << ": " #cond      \
                << std::endl;                                                    \
      ++failures;                                                                \
    }                                                                            \
  } while (0)

// A device whose timer ticks at actual_ticks_per_ns, while its properties report nominal_ticks_per_ns.
// The platform functions are static, so the device under test is a global.
struct FakeDevice {
  double nominal_ticks_per_ns;
  double actual_ticks_per_ns;
  uint64_t mask;
  uint64_t interval = 10000000;     // in ns
  uint64_t now = 1000000000000ull;  // host time, in ns
  uint32_t queries = 0;
  uint64_t stall = 0;         // host time that passes between the driver's device and host reads, in ns
  uint64_t pair_error = 0;    // ticks added to the device time of the next query only

  uint64_t Ticks(uint64_t host) const {
    return static_cast<uint64_t>(static_cast<double>(host) * actual_ticks_per_ns) & mask;
  }
};

static FakeDevice dev{1.0, 1.0, 0};

struct FakePlatform {
  static uint64_t HostTime() { return dev.now; }
  static uint64_t ResyncInterval() { return dev.interval; }
  static ze_result_t GlobalTimestamps(ze_device_handle_t, uint64_t* host, uint64_t* ticks) {
    ++dev.queries;
    *ticks = (dev.Ticks(dev.now) + dev.pair_error) & dev.mask;
    dev.now += dev.stall;
    *host = dev.now;
    dev.pair_error = 0;
    return ZE_RESULT_SUCCESS;
  }
  static bool TimerProperties(ze_device_handle_t, double& ticks_per_ns, uint64_t& mask) {
    ticks_per_ns = dev.nominal_ticks_per_ns;
    mask = dev.mask;
    return true;
  }
};

static ZeTimestampExtrapolator<FakePlatform> extrapolator;
static const ze_device_handle_t kDevice = reinterpret_cast<ze_device_handle_t>(&dev);

static void Reset(double nominal, double actual, uint64_t mask, uint64_t interval) {
  dev = FakeDevice{nominal, actual, mask, interval};
  extrapolator = ZeTimestampExtrapolator<FakePlatform>();
}

static uint64_t Get(uint64_t& host, uint64_t& device) {
  CHECK(extrapolator.GetGlobalTimestamps(kDevice, host, device) == ZE_RESULT_SUCCESS);
  return device;
}

static const ZeTimestampAnchor& Anchor() { return *extrapolator.GetAnchor(kDevice); }

constexpr uint64_t kMask56 = (uint64_t(1) << 56) - 1;
constexpr double k19_2MHz = 0.0192;  // ticks per ns of a 19.2 MHz timer

// Extrapolated and true device times differ by rounding, at most a couple of ticks.
static bool Near(uint64_t a, uint64_t b, uint64_t mask) {
  return (((a - b) & mask) <= 2) || (((b - a) & mask) <= 2);
}

// Submits every 100 us until extrapolation has warmed up to the full resync interval.
static void WarmUp() {
  uint64_t host = 0, device = 0;
  for (int i = 0; i < 100000; i++) {
    Get(host, device);
    const ZeTimestampAnchor* anchor = extrapolator.GetAnchor(kDevice);
    if ((anchor != nullptr) && anchor->confirmed_ && (2 * anchor->rate_span_ns_ >= dev.interval)) {
      return;
    }
    dev.now += 100000;
  }
  CHECK(false);
}

static void TestSubmitToStartTicks() {
  const uint64_t mask = 0xffffffffull;  // 32-bit timer at 20 ns per tick: wraps every ~85.9 s
  const double ns_per_cycle = 20.0;
  const uint64_t tolerance = 1000000;   // 1 ms

  CHECK(GetSubmitToStartTicks(100, 200, mask, ns_per_cycle, tolerance) == 100);
  CHECK(GetSubmitToStartTicks(200, 200, mask, ns_per_cycle, tolerance) == 0);
  // A command that starts after the timer wrapped.
  CHECK(GetSubmitToStartTicks(0xfffffff0ull, 0x10, mask, ns_per_cycle, tolerance) == 0x20);
  // A submit time slightly after the start is clamped...
  CHECK(GetSubmitToStartTicks(300, 280, mask, ns_per_cycle, tolerance) == 0);
  // ...also when the timer wrapped between them (400 ns).
  CHECK(GetSubmitToStartTicks(10, 0xfffffff6ull, mask, ns_per_cycle, tolerance) == 0);
  // A gap beyond the tolerance is a rollover.
  uint64_t beyond_tolerance = tolerance / 20 + 1;
  CHECK(GetSubmitToStartTicks(1000 + beyond_tolerance, 1000, mask, ns_per_cycle, tolerance) == ((1000 - (1000 + beyond_tolerance)) & mask));
}

static void TestExtrapolatesWithinInterval(uint64_t mask) {
  Reset(k19_2MHz, k19_2MHz, mask, 10000000);
  WarmUp();
  uint64_t host = 0, device = 0;
  dev.now += 10000000;
  Get(host, device);
  uint32_t queries = dev.queries;
  dev.now += 5000000;
  Get(host, device);
  CHECK(dev.queries == queries);
  CHECK(host == dev.now);
  CHECK(Near(device, dev.Ticks(dev.now), mask));
  dev.now += 6000000;
  Get(host, device);
  CHECK(dev.queries == queries + 1);
  dev.now += 5000000;
  Get(host, device);
  CHECK(dev.queries == queries + 1);
  CHECK(Near(device, dev.Ticks(dev.now), mask));
  CHECK(Anchor().half_wrap_ns_ > 0);
}

// After a resync, extrapolation uses the measured rate, not the nominal one.
static void TestExtrapolatesWithCalibratedRate() {
  Reset(k19_2MHz, k19_2MHz * (1.0 + 500e-6), kMask56, 100000000);  // 500 ppm fast, 100 ms interval
  WarmUp();
  uint64_t host = 0, device = 0;
  dev.now += 101000000;
  Get(host, device);  // resync: measures the rate over 101 ms
  uint32_t queries = dev.queries;
  dev.now += 90000000;
  Get(host, device);
  CHECK(dev.queries == queries);
  // The nominal rate would be ~864 ticks off here.
  CHECK(Near(device, dev.Ticks(dev.now), kMask56));
}

static void TestNoExtrapolationWithZeroInterval() {
  Reset(1.0, 1.0, kMask56, 0);
  uint64_t host = 0, device = 0;
  for (int i = 0; i < 5; i++) {
    Get(host, device);
  }
  CHECK(dev.queries == 5);
  CHECK(extrapolator.GetAnchorCount() == 0);
}

// Resyncs closer together than the minimal rate measurement still learn the drift.
static void TestLearnsDriftWithShortInterval() {
  Reset(1.0, 1.0 + 50e-6, kMask56, 100000);
  uint64_t host = 0, device = 0;
  for (int i = 0; i < 100; i++) {  // 15 ms, resync every 150 us
    Get(host, device);
    dev.now += 150000;
  }
  CHECK(!Anchor().disabled_);
  CHECK(std::abs(Anchor().ticks_per_ns_ - dev.actual_ticks_per_ns) < 2e-6);
}

// A timer far from its nominal frequency turns extrapolation off, also with resyncs closer
// together than the minimal rate measurement.
static void TestDisablesOnBadRate(uint64_t interval, uint64_t step) {
  Reset(1.0, 1.01, kMask56, interval);
  uint64_t host = 0, device = 0;
  for (int i = 0; i < 200; i++) {
    Get(host, device);
    dev.now += step;
  }
  CHECK(Anchor().disabled_);
  uint32_t queries = dev.queries;
  Get(host, device);
  CHECK(dev.queries == queries + 1);
  CHECK(device == dev.Ticks(dev.now));
}

// A driver query preempted between its device and host reads is used for that call only: it neither
// becomes the anchor nor counts against the rate.
static void TestIgnoresPreemptedQuery() {
  Reset(k19_2MHz, k19_2MHz, kMask56, 10000000);
  uint64_t host = 0, device = 0;
  Get(host, device);
  dev.now += 11000000;
  Get(host, device);
  dev.now += 11000000;
  dev.stall = 3000000;
  Get(host, device);
  dev.stall = 0;
  CHECK(dev.queries == 3);
  dev.now += 1000;
  Get(host, device);  // queries again instead of extrapolating from the preempted pair
  CHECK(dev.queries == 4);
  dev.now += 5000000;
  Get(host, device);
  CHECK(dev.queries == 4);
  CHECK(Near(device, dev.Ticks(dev.now), kMask56));
  CHECK(Anchor().bad_rate_count_ == 0);
}

// A pair that is off without a slow query shows as an implausible rate: one strike, and neither the
// pair nor the start of its measurement is used again.
static void TestBadPairIsOneStrike() {
  Reset(k19_2MHz, k19_2MHz, kMask56, 10000000);
  uint64_t host = 0, device = 0;
  Get(host, device);
  dev.now += 1000;
  Get(host, device);
  CHECK(Anchor().confirmed_);
  dev.now += 11000000;
  dev.pair_error = 1000;  // ~52 us, 0.5% over 11 ms
  Get(host, device);
  CHECK(Anchor().bad_rate_count_ == 1);
  dev.now += 1000;
  Get(host, device);  // queries again instead of extrapolating from the bad pair
  CHECK(dev.queries == 4);
  CHECK(Near(device, dev.Ticks(dev.now), kMask56));
  for (int i = 0; i < 3; i++) {
    dev.now += 11000000;
    Get(host, device);
    CHECK(Anchor().bad_rate_count_ <= 1);
  }
  CHECK(Anchor().bad_rate_count_ == 0);
  CHECK(!Anchor().disabled_);
}

// The first pair of a device is only extrapolated from once the next pair agrees with it.
static void TestFirstPairMustAgree() {
  Reset(k19_2MHz, k19_2MHz, kMask56, 10000000);
  uint64_t host = 0, device = 0;
  dev.pair_error = 1000;  // ~52 us
  Get(host, device);
  dev.now += 100000;
  Get(host, device);  // disagrees with the first pair
  CHECK(dev.queries == 2);
  CHECK(device == dev.Ticks(dev.now));
  dev.now += 100000;
  Get(host, device);  // agrees with the second pair
  CHECK(dev.queries == 3);
  CHECK(Anchor().confirmed_);
  dev.now += 100000;
  Get(host, device);
  CHECK(dev.queries == 3);
  CHECK(Near(device, dev.Ticks(dev.now), kMask56));
}

// After an implausible rate, the next pair is not adopted unless it agrees with the anchor.
static void TestPairAfterStrikeMustAgree() {
  Reset(k19_2MHz, k19_2MHz, kMask56, 10000000);
  uint64_t host = 0, device = 0;
  Get(host, device);
  dev.now += 100000;
  Get(host, device);
  dev.now += 11000000;
  dev.pair_error = 1000;
  Get(host, device);
  CHECK(Anchor().bad_rate_count_ == 1);
  dev.now += 1000000;
  dev.pair_error = 1000;
  Get(host, device);  // a second bad pair right after the strike
  CHECK(!Anchor().confirmed_);
  dev.now += 100000;
  Get(host, device);  // queries again instead of extrapolating from it
  CHECK(dev.queries == 5);
  CHECK(device == dev.Ticks(dev.now));
  dev.now += 100000;
  Get(host, device);
  CHECK(Anchor().confirmed_);
  CHECK(!Anchor().disabled_);
  dev.now += 100000;
  Get(host, device);
  CHECK(dev.queries == 6);
  CHECK(Near(device, dev.Ticks(dev.now), kMask56));
}

// With a long resync interval, the nominal rate is only extrapolated over a short window, and the
// window grows with the measured rate, so the drift never adds up to the long interval.
static void TestWarmUpBoundsDrift() {
  Reset(k19_2MHz, k19_2MHz * (1.0 + 50e-6), kMask56, 1000000000);  // 50 ppm fast, 1 s interval
  uint64_t host = 0, device = 0;
  uint64_t max_error = 0;
  for (int i = 0; i < 30000; i++) {  // 3 s, a submit every 100 us
    Get(host, device);
    uint64_t truth = dev.Ticks(dev.now);
    max_error = (std::max)(max_error, (std::min)((device - truth) & kMask56, (truth - device) & kMask56));
    dev.now += 100000;
  }
  CHECK(max_error <= 4);  // ticks; the nominal rate over 1 s would be ~960 off
  CHECK(dev.queries < 20);
}

int main() {
  TestSubmitToStartTicks();
  TestExtrapolatesWithinInterval(kMask56);
  TestExtrapolatesWithinInterval(~uint64_t(0));  // 64-bit timer: the wrap period must not overflow
  TestExtrapolatesWithCalibratedRate();
  TestNoExtrapolationWithZeroInterval();
  TestLearnsDriftWithShortInterval();
  TestIgnoresPreemptedQuery();
  TestBadPairIsOneStrike();
  TestFirstPairMustAgree();
  TestPairAfterStrikeMustAgree();
  TestWarmUpBoundsDrift();
  TestDisablesOnBadRate(100000, 150000);      // 100 us interval
  TestDisablesOnBadRate(10000000, 11000000);  // default 10 ms interval
  if (failures != 0) {
    std::cerr << "[FAILED] " << failures << " check(s)" << std::endl;
    return 1;
  }
  std::cout << "[PASSED] timestamp_anchor_test" << std::endl;
  return 0;
}
