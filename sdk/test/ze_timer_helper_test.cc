//==============================================================
// Copyright (C) Intel Corporation
//
// SPDX-License-Identifier: MIT
// =============================================================
#include "ze_timer_helper.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <limits>

namespace {

using Helper = CPUGPUTimeInterpolationHelper;

constexpr uint64_t kMask64 = (std::numeric_limits<uint64_t>::max)();
constexpr uint64_t kMask32 = 0xFFFFFFFFULL;
constexpr uint64_t kMask36 = (1ULL << 36) - 1;  // at 12.5 MHz a period of ~5,498 s
constexpr uint64_t k12MHz = 12'000'000;
constexpr uint64_t k12500kHz = 12'500'000;

}  // namespace

TEST(ZeTimerHelperTest, TicksToNsIsExactBelowOneSecond) {
  EXPECT_EQ(Helper::TicksToNs(0, k12500kHz), 0ULL);
  EXPECT_EQ(Helper::TicksToNs(1, k12500kHz), 80ULL);
  EXPECT_EQ(Helper::TicksToNs(12, k12MHz), 1'000ULL);
  EXPECT_EQ(Helper::TicksToNs(k12500kHz, k12500kHz), 1'000'000'000ULL);
}

TEST(ZeTimerHelperTest, TicksToNsDoesNotOverflowForLargeTickCounts) {
  // ticks * 1e9 overflows 64 bits above ~1.8e10 ticks: about 25 minutes at 12 MHz.
  const uint64_t one_hour = 3'600ULL * k12MHz;
  EXPECT_EQ(Helper::TicksToNs(one_hour, k12MHz), 3'600ULL * 1'000'000'000ULL);
  // 1e9 s, well past where ticks * 1e9 overflowed, plus a tick: exact to the ns.
  const uint64_t ticks = (1'000'000'000ULL * k12MHz) + 1;
  EXPECT_EQ(Helper::TicksToNs(ticks, k12MHz), 1'000'000'000'000'000'083ULL);
}

TEST(ZeTimerHelperTest, TicksToNsIsExactUpToItsSaturationPoint) {
  constexpr uint64_t kLastExactSec = (Helper::kMaxNs / Helper::kNsecInSec) - 1;
  constexpr uint64_t kFirstSaturated = (kLastExactSec + 1) * k12MHz;
  EXPECT_EQ(Helper::TicksToNs(kFirstSaturated - 1, k12MHz),
            (kLastExactSec * 1'000'000'000ULL) + 999'999'916ULL);
  EXPECT_EQ(Helper::TicksToNs(kFirstSaturated, k12MHz), Helper::kMaxNs);
  // A wait right below the saturation point is kept; one at it is corrupt.
  EXPECT_FALSE(
      Helper::ShiftFromSyncPoint(1'000 + kFirstSaturated - 1, 1'000, kMask64, k12MHz).skew);
  EXPECT_TRUE(Helper::ShiftFromSyncPoint(1'000 + kFirstSaturated, 1'000, kMask64, k12MHz).skew);
}

TEST(ZeTimerHelperTest, ADurationEndingBeforeItsStartIsAWrapOnlyOnANarrowTimer) {
  EXPECT_EQ(Helper::DurationNs(kMask32 - 99, 400, kMask32, k12500kHz), 40'000ULL);
  EXPECT_EQ(Helper::DurationNs(10'000, 9'000, kMask64, k12MHz), 0ULL);
  EXPECT_EQ(Helper::DurationNs(kMask64 - 10, 5, kMask64, k12MHz), 0ULL);
  EXPECT_EQ(Helper::DurationNs(9'000, 10'200, kMask64, k12MHz), 100'000ULL);
  EXPECT_EQ(Helper::DurationNs(9'000, 9'000, kMask64, k12MHz), 0ULL);
  EXPECT_EQ(Helper::DurationNs(9'000, 9'000, kMask32, k12500kHz), 0ULL);
}

TEST(ZeTimerHelperTest, ADurationTooLongForAHostTimeIsCorruptOnA64BitTimer) {
  EXPECT_EQ(Helper::DurationNs(1'000, 0xFFFF'FFFF'FFFF'0000ULL, kMask64, k12MHz), 0ULL);
  // One tick short of saturating is a real, if implausible, duration.
  constexpr uint64_t kFirstSaturated = (Helper::kMaxNs / Helper::kNsecInSec) * k12MHz;
  EXPECT_LT(Helper::DurationNs(0, kFirstSaturated - 1, kMask64, k12MHz), Helper::kMaxNs);
  EXPECT_GT(Helper::DurationNs(0, kFirstSaturated - 1, kMask64, k12MHz), 0ULL);
}

TEST(ZeTimerHelperTest, TicksToNsSaturatesWhereAHostTimeCouldOverflow) {
  // 1e10 s (~317 years) only comes from a corrupt reading.
  EXPECT_EQ(Helper::TicksToNs(10'000'000'000ULL * k12MHz, k12MHz), Helper::kMaxNs);
  EXPECT_EQ(Helper::TicksToNs((std::numeric_limits<uint64_t>::max)(), k12MHz), Helper::kMaxNs);
}

TEST(ZeTimerHelperTest, StartAfterSyncPointIsTheTickDistance) {
  const auto shift = Helper::ShiftFromSyncPoint(10'000, 9'000, kMask64, k12500kHz);
  EXPECT_FALSE(shift.skew);
  EXPECT_EQ(shift.ns, 80'000ULL);
}

TEST(ZeTimerHelperTest, StartAtSyncPointOnANarrowTimerIsNotAWrap) {
  const auto shift = Helper::ShiftFromSyncPoint(5'000, 5'000, kMask32, k12500kHz);
  EXPECT_FALSE(shift.skew);
  EXPECT_EQ(shift.ns, 0ULL);
}

TEST(ZeTimerHelperTest, AStartAFewTicksBeforeTheSyncPointOnA64BitTimerIsSkew) {
  // 500 ticks before the sync point: skew, so the command starts at its sync point.
  const auto shift = Helper::ShiftFromSyncPoint(9'000, 9'500, kMask64, k12500kHz);
  EXPECT_TRUE(shift.skew);
  EXPECT_EQ(shift.ns, 0ULL);
}

TEST(ZeTimerHelperTest, A32BitTimerThatWrappedIsAWrap) {
  // Sync point 100 ticks before the wrap, start 400 ticks after it: 500 ticks in all.
  const auto shift = Helper::ShiftFromSyncPoint(400, kMask32 - 99, kMask32, k12500kHz);
  EXPECT_FALSE(shift.skew);
  EXPECT_EQ(shift.ns, 40'000ULL);
}

TEST(ZeTimerHelperTest, AStartJustBeforeTheSyncPointOnA32BitTimerIsSkew) {
  // Read as a wrap, this would put the start a whole timer period (~5.7 min) later.
  const auto shift = Helper::ShiftFromSyncPoint(1'000'000, 1'000'500, kMask32, k12500kHz);
  EXPECT_TRUE(shift.skew);
  EXPECT_EQ(shift.ns, 0ULL);
}

TEST(ZeTimerHelperTest, ASyncPointAheadOfASlowDeviceIsSkewNotAWrap) {
  // A device whose timer runs slower than the host, such as a simulator: the sync point's
  // extrapolated device time is well ahead of the start. Read as a wrap of a 64-bit timer, it
  // put the start about 1,537 s after submit because ticks * 1e9 overflowed before division.
  const auto shift = Helper::ShiftFromSyncPoint(15'316, 725'891, kMask64, k12MHz);
  EXPECT_TRUE(shift.skew);
  EXPECT_EQ(shift.ns, 0ULL);
}

TEST(ZeTimerHelperTest, LargeTickValuesOnA64BitTimerDoNotOverflow) {
  const uint64_t sync = 1ULL << 62;
  const auto after = Helper::ShiftFromSyncPoint(sync + k12MHz, sync, kMask64, k12MHz);
  EXPECT_FALSE(after.skew);
  EXPECT_EQ(after.ns, 1'000'000'000ULL);
  const auto before = Helper::ShiftFromSyncPoint(sync - (2 * k12MHz), sync, kMask64, k12MHz);
  EXPECT_TRUE(before.skew);
  EXPECT_EQ(before.ns, 0ULL);
}

TEST(ZeTimerHelperTest, A32BitWrapLongAfterTheSyncPointIsStillAWrap) {
  // A command that starts 200 s after its sync point, across a wrap: more than half the
  // ~343 s period of a 32-bit timer at 12.5 MHz, still well within it.
  const uint64_t delay = 200ULL * k12500kHz;
  const uint64_t sync = kMask32 - 1'000;
  const uint64_t start = (sync + delay) & kMask32;
  const auto shift = Helper::ShiftFromSyncPoint(start, sync, kMask32, k12500kHz);
  EXPECT_FALSE(shift.skew);
  EXPECT_EQ(shift.ns, 200ULL * 1'000'000'000ULL);
}

TEST(ZeTimerHelperTest, SkewAcrossTheWrapOfA32BitTimerIsSkew) {
  // The sync point's device time has wrapped to 100, the start is 150 ticks before it.
  const auto shift = Helper::ShiftFromSyncPoint(kMask32 - 49, 100, kMask32, k12500kHz);
  EXPECT_TRUE(shift.skew);
  EXPECT_EQ(shift.ns, 0ULL);
}

TEST(ZeTimerHelperTest, AWaitPastTheOldOverflowIsKept) {
  // 30 min at 12 MHz is over the ~25 min at which ticks * 1e9 used to overflow.
  const uint64_t half_hour = 1'800ULL * k12MHz;
  const auto shift = Helper::ShiftFromSyncPoint(1'000 + half_hour, 1'000, kMask64, k12MHz);
  EXPECT_FALSE(shift.skew);
  EXPECT_EQ(shift.ns, 1'800ULL * 1'000'000'000ULL);
}

TEST(ZeTimerHelperTest, AWaitOfAnyLengthOnA64BitTimerIsKept) {
  // A 64-bit counter does not wrap, so the one-hour bound of narrower counters does not apply.
  const uint64_t two_hours = 7'200ULL * k12MHz;
  const auto shift = Helper::ShiftFromSyncPoint(1'000 + two_hours, 1'000, kMask64, k12MHz);
  EXPECT_FALSE(shift.skew);
  EXPECT_EQ(shift.ns, 7'200ULL * 1'000'000'000ULL);
}

TEST(ZeTimerHelperTest, SkewOfMoreThanASecondOnA64BitTimerIsSkew) {
  // A 64-bit timer does not wrap, so no distance before the sync point is a wrap.
  const uint64_t sync = 100ULL * k12MHz;
  const auto shift = Helper::ShiftFromSyncPoint(sync - (10 * k12MHz), sync, kMask64, k12MHz);
  EXPECT_TRUE(shift.skew);
  EXPECT_EQ(shift.ns, 0ULL);
}

TEST(ZeTimerHelperTest, CommandsSharingASkewedSyncPointShareItsStart) {
  // Known limit: under skew the offsets between commands of one submission are not kept.
  const uint64_t sync = 725'891;
  const auto first = Helper::ShiftFromSyncPoint(15'316, sync, kMask64, k12MHz);
  const auto second = Helper::ShiftFromSyncPoint(15'400, sync, kMask64, k12MHz);
  EXPECT_TRUE(first.skew);
  EXPECT_TRUE(second.skew);
  EXPECT_EQ(first.ns, second.ns);
}

TEST(ZeTimerHelperTest, AWrapOfATimerWithAPeriodOverAnHourIsAWrap) {
  // 100 ticks before the wrap of a 36-bit timer to 400 after it.
  const auto shift = Helper::ShiftFromSyncPoint(400, kMask36 - 99, kMask36, k12500kHz);
  EXPECT_FALSE(shift.skew);
  EXPECT_EQ(shift.ns, 40'000ULL);
}

TEST(ZeTimerHelperTest, UnderASecondBeforeTheSyncPointSkewWinsOverANearlyFullPeriodWait) {
  // The same 32-bit readings fit a wait of nearly a full period (~343 s at 12.5 MHz) and a short
  // skew. A start one second or more before the sync point reads as the wait; under a second,
  // as skew.
  constexpr uint64_t kSync = 20 * (k12500kHz / 1'000);
  constexpr uint64_t kPeriodTicks = 1ULL << 32;
  constexpr uint64_t kOneSecondShort = kPeriodTicks - k12500kHz;
  constexpr uint64_t kHalfSecondShort = kPeriodTicks - (k12500kHz / 2);
  static_assert(kSync + kHalfSecondShort <= kMask32);
  const auto shift = [=](uint64_t ticks) {
    return Helper::ShiftFromSyncPoint(kSync + ticks, kSync, kMask32, k12500kHz);
  };

  EXPECT_FALSE(shift(kOneSecondShort).skew);
  EXPECT_EQ(shift(kOneSecondShort).ns, 342'597'383'680ULL);
  EXPECT_TRUE(shift(kOneSecondShort + 1).skew);
  EXPECT_EQ(shift(kOneSecondShort + 1).ns, 0ULL);
  EXPECT_TRUE(shift(kHalfSecondShort).skew);
  EXPECT_EQ(shift(kHalfSecondShort).ns, 0ULL);
}

TEST(ZeTimerHelperTest, OnAFast32BitTimerSkewEndsAtASixteenthOfThePeriod) {
  // At 500 MHz a second is over 1/16 of a 32-bit period (~8.6 s), so the period bounds skew.
  constexpr uint64_t k500MHz = 500'000'000;
  constexpr uint64_t kSixteenth = (kMask32 + 1) / 16;
  constexpr uint64_t kSync = 1ULL << 30;
  static_assert(kSixteenth < k500MHz);
  const auto shift = [=](uint64_t ticks_before) {
    return Helper::ShiftFromSyncPoint(kSync - ticks_before, kSync, kMask32, k500MHz);
  };

  EXPECT_TRUE(shift(kSixteenth - 1).skew);
  EXPECT_EQ(shift(kSixteenth - 1).ns, 0ULL);
  EXPECT_FALSE(shift(kSixteenth).skew);
  EXPECT_EQ(shift(kSixteenth).ns, Helper::TicksToNs(kMask32 + 1 - kSixteenth, k500MHz));
}

TEST(ZeTimerHelperTest, SkewMovesEachStartToItsOwnSubmitSoOrderedKernelsCanOverlap) {
  // Documents a known limit; update the second expectation once skew keeps the device spacing.
  // Two kernels on one in-order queue, the second submitted 10 us after the first,
  // which runs 100 us; the device starts the second 1 us after the first ends. With an accurate
  // sync the trace keeps that 1 us gap. Under skew each start moves to its own submit, so the
  // reported gap is the submit gap minus the first duration: a 90 us overlap.
  constexpr uint64_t kFirstStart = 15'316;
  constexpr uint64_t kSkewedFirstSync = 725'891;
  constexpr uint64_t kNsPerUs = 1'000;
  constexpr uint64_t kTicksPerUs = k12MHz / 1'000'000;
  constexpr uint64_t kFirstDurationUs = 100;
  constexpr uint64_t kHostSubmitGapUs = 10;
  constexpr uint64_t kFirstEnd = kFirstStart + (kFirstDurationUs * kTicksPerUs);
  constexpr uint64_t kSecondStart = kFirstEnd + kTicksPerUs;

  const auto reported_gap_ns = [=](uint64_t first_sync) {
    const uint64_t second_sync = first_sync + (kHostSubmitGapUs * kTicksPerUs);
    const auto first = Helper::ShiftFromSyncPoint(kFirstStart, first_sync, kMask64, k12MHz);
    const auto second = Helper::ShiftFromSyncPoint(kSecondStart, second_sync, kMask64, k12MHz);
    const auto duration_ns = Helper::TicksToNs(kFirstEnd - kFirstStart, k12MHz);
    return static_cast<int64_t>((kHostSubmitGapUs * kNsPerUs) + second.ns) -
           static_cast<int64_t>(first.ns + duration_ns);
  };

  EXPECT_EQ(reported_gap_ns(kFirstStart - kTicksPerUs), 1'000);
  EXPECT_EQ(reported_gap_ns(kSkewedFirstSync), -90'000);
}

TEST(ZeTimerHelperTest, ATimerWithAPeriodOverAnHourDecidesByDistanceRoundTheCounter) {
  constexpr uint64_t kSync = 1'000;
  // A 4,000 s wait is over the hour, with a wrap or without.
  const auto wait =
      Helper::ShiftFromSyncPoint(kSync + (4'000 * k12500kHz), kSync, kMask36, k12500kHz);
  EXPECT_TRUE(wait.skew);
  constexpr uint64_t kNearWrap = kMask36 - 99;
  EXPECT_TRUE(Helper::ShiftFromSyncPoint((kNearWrap + (4'000 * k12500kHz)) & kMask36, kNearWrap,
                                         kMask36, k12500kHz)
                  .skew);
  // A 10 s skew is skew whether or not the sync point's reading wrapped past zero.
  EXPECT_TRUE(
      Helper::ShiftFromSyncPoint(kMask36 - (5 * k12500kHz), 5 * k12500kHz, kMask36, k12500kHz)
          .skew);
  // 10 s before the sync point is skew: as a wrap it would be a wait of ~5,488 s.
  const auto skew = Helper::ShiftFromSyncPoint(kSync + (100 * k12500kHz), kSync + (110 * k12500kHz),
                                               kMask36, k12500kHz);
  EXPECT_TRUE(skew.skew);
  EXPECT_EQ(skew.ns, 0ULL);
}

TEST(ZeTimerHelperTest, AWaitAcrossTheWrapIsKeptUpToAnHour) {
  constexpr uint64_t kHour = 3'600ULL * k12500kHz;
  constexpr uint64_t kNearWrap = kMask36 - 99;
  const auto hour =
      Helper::ShiftFromSyncPoint((kNearWrap + kHour) & kMask36, kNearWrap, kMask36, k12500kHz);
  EXPECT_FALSE(hour.skew);
  EXPECT_EQ(hour.ns, 3'600ULL * 1'000'000'000ULL);
  const auto past =
      Helper::ShiftFromSyncPoint((kNearWrap + kHour + 1) & kMask36, kNearWrap, kMask36, k12500kHz);
  EXPECT_TRUE(past.skew);
  // The ambiguity left: a skew of 2,000 s reads as a wait of ~3,498 s across the wrap.
  constexpr uint64_t kSync = 1'000;
  EXPECT_FALSE(
      Helper::ShiftFromSyncPoint(kSync, kSync + (2'000 * k12500kHz), kMask36, k12500kHz).skew);
}

TEST(ZeTimerHelperTest, AStartBeforeTheSyncPointOnA64BitTimerIsSkew) {
  const uint64_t sync = (1ULL << 63) + 5;
  const auto before = Helper::ShiftFromSyncPoint(1, sync, kMask64, k12MHz);
  EXPECT_TRUE(before.skew);
  EXPECT_EQ(before.ns, 0ULL);
}

TEST(ZeTimerHelperTest, ACorruptStartFarAboveTheSyncPointOnA64BitTimerIsSkew) {
  // ~12,000 years at 12 MHz: no wait, and no shift a host time can hold.
  const auto above = Helper::ShiftFromSyncPoint(1ULL << 62, 1'000, kMask64, k12MHz);
  EXPECT_TRUE(above.skew);
  EXPECT_EQ(above.ns, 0ULL);
}

TEST(ZeTimerHelperTest, SkewIsTheDistanceFromTheStartBackToTheSyncPoint) {
  // 12,000 ticks at 12 MHz: 1 ms, beyond the default 300 us sync interval.
  EXPECT_EQ(Helper::SkewNs(1'000, 13'000, kMask64, k12MHz), 1'000'000ULL);
  EXPECT_GT(Helper::SkewNs(1'000, 13'000, kMask64, k12MHz), Helper::kSyncDeltaDefault);
  // Across the wrap of a 32-bit timer: the sync point just after it, the start just before it.
  EXPECT_EQ(Helper::SkewNs(kMask32 - 99, 25, kMask32, k12500kHz), 10'000ULL);
}
