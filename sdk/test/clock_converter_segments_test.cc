//==============================================================
// Copyright (C) Intel Corporation
//
// SPDX-License-Identifier: MIT
// =============================================================
#include <gtest/gtest.h>

#include <cstdint>
#include <utility>
#include <vector>

#include "clock_converter.h"
#include "utils/utils.h"

using clock_converter_detail::SegmentMapping;

namespace {

constexpr uint64_t kRaw0 = 1'000'000;
constexpr uint64_t kUser0 = 5'000'000;

// User clock on a q=1 line through (kRaw0, kUser0), off by deviation_ns.
ClockSample Probe(uint64_t elapsed_ns, int64_t deviation_ns, uint64_t bracket_ns) {
  return {kRaw0 + elapsed_ns, kUser0 + elapsed_ns + static_cast<uint64_t>(deviation_ns),
          bracket_ns};
}

uint64_t Converted(const SegmentMapping& mapping, uint64_t raw) {
  const auto result = mapping.Convert(raw);
  EXPECT_EQ(result.status, ClockConversionStatus::Success) << "raw=" << raw;
  return result.timestamp_ns;
}

}  // namespace

TEST(SegmentMappingTest, PairingUncertaintyRoundsHalfBracketUp) {
  EXPECT_EQ(SegmentMapping::PairingUncertainty(25, 1.0), 13);
  EXPECT_EQ(SegmentMapping::PairingUncertainty(20, 1.0), 10);
  EXPECT_EQ(SegmentMapping::PairingUncertainty(20, 1.25), 13);
  EXPECT_EQ(SegmentMapping::PairingUncertainty(0, 1.0), 0);
}

TEST(SegmentMappingTest, StartupAnchorUsesUnitRate) {
  SegmentMapping mapping;
  EXPECT_EQ(Converted(mapping, 123), 123U);
  mapping.AddSample(Probe(0, 0, 20));
  EXPECT_EQ(mapping.AnchorCount(), 1U);
  EXPECT_EQ(Converted(mapping, kRaw0 + 1'000), kUser0 + 1'000);
  EXPECT_EQ(Converted(mapping, kRaw0 - 500), kUser0 - 500);
}

// The example of the wiki: T = 250 ns and U = 20 ns, P2 at +160 ns matches, P3 at +1200 ns misses.
TEST(SegmentMappingTest, MissSplitsAtLastMatch) {
  SegmentMapping mapping;
  mapping.AddSample(Probe(0, 0, 20));
  mapping.AddSample(Probe(2'000'000, 160, 20));
  EXPECT_EQ(mapping.AnchorCount(), 1U);
  EXPECT_EQ(Converted(mapping, kRaw0 + 500'000), kUser0 + 500'000);

  mapping.AddSample(Probe(3'000'000, 1'200, 20));
  EXPECT_EQ(mapping.AnchorCount(), 2U);
  // The refit to P2 changes event E, a quarter of the way to P2, by 40 ns
  EXPECT_EQ(Converted(mapping, kRaw0 + 500'000), kUser0 + 500'040);
  EXPECT_EQ(Converted(mapping, kRaw0 + 2'000'000), kUser0 + 2'000'160);
  EXPECT_EQ(Converted(mapping, kRaw0 + 3'000'000), kUser0 + 3'001'200);
  EXPECT_EQ(Converted(mapping, kRaw0 + 4'000'000), kUser0 + 4'002'240);
}

TEST(SegmentMappingTest, InconclusiveProbeKeepsLastMatch) {
  SegmentMapping mapping;
  mapping.AddSample(Probe(0, 0, 20));
  mapping.AddSample(Probe(2'000'000, 160, 20));
  // |d| + U = 260 > T, |d| - U = 220 <= T
  mapping.AddSample(Probe(2'500'000, 240, 20));
  EXPECT_EQ(mapping.AnchorCount(), 1U);
  mapping.AddSample(Probe(3'000'000, 1'200, 20));
  EXPECT_EQ(mapping.AnchorCount(), 2U);
  EXPECT_EQ(Converted(mapping, kRaw0 + 2'000'000), kUser0 + 2'000'160);
}

TEST(SegmentMappingTest, MissWithoutMatchRefitsOpenSegment) {
  SegmentMapping mapping;
  mapping.AddSample(Probe(0, 0, 20));
  mapping.AddSample(Probe(1'000'000, 500, 20));
  EXPECT_EQ(mapping.AnchorCount(), 1U);
  EXPECT_EQ(Converted(mapping, kRaw0 + 500'000), kUser0 + 500'250);
  EXPECT_EQ(Converted(mapping, kRaw0 + 1'000'000), kUser0 + 1'000'500);
}

// B = 5 ns gives a revision budget of 20 ns, less than the 40 ns refit at E.
TEST(SegmentMappingTest, RefitBeyondRevisionBudgetKeepsPublishedResult) {
  SegmentMapping mapping;
  mapping.AddSample(Probe(0, 0, 10));
  mapping.AddSample(Probe(2'000'000, 160, 10));
  const uint64_t event = kRaw0 + 500'000;
  const uint64_t published = Converted(mapping, event);
  mapping.NotePublished(event);
  mapping.AddSample(Probe(3'000'000, 1'200, 10));
  EXPECT_EQ(mapping.AnchorCount(), 2U);
  EXPECT_EQ(Converted(mapping, event), published);
  EXPECT_EQ(Converted(mapping, kRaw0 + 2'000'000), kUser0 + 2'000'000);
  // The open rate is measured from P2 to P3; the line keeps its 160 ns offset from the clock.
  EXPECT_EQ(Converted(mapping, kRaw0 + 3'000'000), kUser0 + 3'001'040);
  EXPECT_EQ(Converted(mapping, kRaw0 + 4'000'000), kUser0 + 4'002'080);
}

// B = 10 ns gives a revision budget of 40 ns, which allows the refit at E.
TEST(SegmentMappingTest, RefitWithinRevisionBudgetUsesMeasuredMatch) {
  SegmentMapping mapping;
  mapping.AddSample(Probe(0, 0, 20));
  mapping.AddSample(Probe(2'000'000, 160, 20));
  const uint64_t event = kRaw0 + 500'000;
  const uint64_t published = Converted(mapping, event);
  mapping.NotePublished(event);
  mapping.AddSample(Probe(3'000'000, 1'200, 20));
  EXPECT_EQ(Converted(mapping, event) - published, 40U);
}

// A wide bracket of a sample not after the anchor must not raise the 20 ns budget to 125 ns.
TEST(SegmentMappingTest, IgnoredSampleKeepsRevisionBudget) {
  SegmentMapping mapping;
  mapping.AddSample(Probe(0, 0, 10));
  mapping.AddSample(Probe(2'000'000, 160, 10));
  mapping.AddSample(Probe(0, 0, 1'000));
  const uint64_t event = kRaw0 + 500'000;
  const uint64_t published = Converted(mapping, event);
  mapping.NotePublished(event);
  mapping.AddSample(Probe(3'000'000, 1'200, 10));
  EXPECT_EQ(Converted(mapping, event), published);
}

// The user clock steps back 2.5 ms between the probes at 1 ms and 2 ms.
TEST(SegmentMappingTest, SteppedBackClockSlowsDownInsteadOfGoingBack) {
  constexpr uint64_t kMs = 1'000'000;
  constexpr int64_t kStep = -2'500'000;
  SegmentMapping mapping;
  mapping.AddSample(Probe(0, 0, 0));
  mapping.AddSample(Probe(1 * kMs, 0, 0));
  for (uint64_t probe = 2; probe <= 6; ++probe) {
    mapping.AddSample(Probe(probe * kMs, kStep, 0));
  }
  uint64_t previous = 0;
  for (uint64_t raw = kRaw0; raw <= kRaw0 + 6 * kMs; raw += 100'000) {
    const auto converted = Converted(mapping, raw);
    EXPECT_GT(converted, previous) << "raw=" << raw;
    previous = converted;
  }
  // Caught up; segments follow the stepped-back clock at its true rate.
  mapping.AddSample(Probe(7 * kMs, kStep, 0));
  EXPECT_EQ(Converted(mapping, kRaw0 + 7'500'000), kUser0 + 7'500'000 + kStep);
}

TEST(SegmentMappingTest, KeepsNewestAnchorsWhenFull) {
  SegmentMapping mapping;
  mapping.AddSample(Probe(0, 0, 0));
  uint64_t raw = kRaw0;
  for (std::size_t split = 0; split < SegmentMapping::kMaxAnchors + 6; ++split) {
    raw += 1'000'000;
    mapping.AddSample({raw, Converted(mapping, raw), 0});
    raw += 1'000'000;
    mapping.AddSample({raw, Converted(mapping, raw) + 1'000, 0});
  }
  EXPECT_EQ(mapping.AnchorCount(), SegmentMapping::kMaxAnchors);
  EXPECT_EQ(mapping.Convert(kRaw0).status, ClockConversionStatus::Success);
}

TEST(SegmentMappingTest, ZeroIsPreservedAndOverflowReported) {
  SegmentMapping mapping;
  mapping.AddSample({kRaw0, UINT64_MAX - 10, 0});
  EXPECT_EQ(Converted(mapping, 0), 0U);
  EXPECT_EQ(mapping.Convert(kRaw0 + 100).status, ClockConversionStatus::OutOfRange);
}

TEST(SegmentMappingTest, UnderflowReported) {
  SegmentMapping mapping;
  mapping.AddSample({1'000, 100, 0});
  EXPECT_EQ(mapping.Convert(500).status, ClockConversionStatus::OutOfRange);
}

TEST(SegmentMappingTest, DistantTimestampDoesNotWrapAround) {
  SegmentMapping mapping;
  mapping.AddSample({kRaw0, kUser0, 0});
  EXPECT_EQ(mapping.Convert(UINT64_MAX).status, ClockConversionStatus::OutOfRange);
}

// A miss earlier than the last match closes the segment at the match without a new rate.
TEST(SegmentMappingTest, OutOfOrderMissKeepsRateOfClosedSegment) {
  SegmentMapping mapping;
  mapping.AddSample(Probe(0, 0, 0));
  mapping.AddSample(Probe(2'000'000, 100, 0));
  mapping.AddSample(Probe(1'500'000, 1'000, 0));
  EXPECT_EQ(mapping.AnchorCount(), 2U);
  EXPECT_EQ(Converted(mapping, kRaw0 + 2'000'000), kUser0 + 2'000'100);
  EXPECT_EQ(Converted(mapping, kRaw0 + 3'000'000), kUser0 + 3'000'150);
}

// Steady +20 ppm skew, 1 ms probes and results published every 0.2 ms: refits are rejected by
// the 40 ns budget, and the rate must still settle instead of oscillating between splits.
TEST(SegmentMappingTest, SteadySkewWithContinuousPublicationSettles) {
  constexpr uint64_t kMs = 1'000'000;
  constexpr uint64_t kBracket = 20;
  const auto truth = [](uint64_t elapsed) { return kUser0 + elapsed + elapsed / 50'000; };
  SegmentMapping mapping;
  mapping.AddSample({kRaw0, kUser0, kBracket});
  std::vector<std::pair<uint64_t, uint64_t>> published;
  uint64_t previous = 0;
  for (uint64_t elapsed = 200'000; elapsed <= 200 * kMs; elapsed += 200'000) {
    if (elapsed % kMs == 0) mapping.AddSample({kRaw0 + elapsed, truth(elapsed), kBracket});
    const uint64_t raw = kRaw0 + elapsed - 1;
    const uint64_t converted = Converted(mapping, raw);
    mapping.NotePublished(raw);
    EXPECT_GT(converted, previous) << "elapsed=" << elapsed;
    // A miss is detected only once |d| - U > T, with U = 2B = kBracket.
    EXPECT_NEAR(converted, truth(elapsed - 1), SegmentMapping::kToleranceNs + 2 * kBracket)
        << "elapsed=" << elapsed;
    previous = converted;
    published.emplace_back(raw, converted);
    if (elapsed > 100 * kMs) {
      const uint64_t duration = converted - Converted(mapping, raw - kMs);
      EXPECT_NEAR(duration, truth(elapsed - 1) - truth(elapsed - 1 - kMs), 1)
          << "elapsed=" << elapsed;
    }
  }
  EXPECT_LE(mapping.AnchorCount(), 4U);
  // Results after the last match may move at a split, by less than T.
  for (const auto& [raw, first] : published) {
    EXPECT_NEAR(Converted(mapping, raw), first, SegmentMapping::kToleranceNs) << "raw=" << raw;
  }
}

TEST(SegmentMappingTest, ResetStartsFromUnitRate) {
  SegmentMapping mapping;
  mapping.AddSample(Probe(0, 0, 20));
  mapping.AddSample(Probe(1'000'000, 500, 20));
  mapping.Reset();
  EXPECT_EQ(mapping.AnchorCount(), 0U);
  mapping.AddSample({kRaw0, kUser0, 20});
  EXPECT_EQ(Converted(mapping, kRaw0 + 1'000'000), kUser0 + 1'000'000);
}

TEST(ClockConversionModeTest, SegmentsAreEnabledOnlyByEnvironment) {
  const auto saved = utils::GetEnv("PTI_CONV_CLOCK_SEGMENTS");
  utils::SetEnv("PTI_CONV_CLOCK_SEGMENTS", "");
  EXPECT_EQ(ClockConversionModeFromEnv(), ClockConversionMode::kOffset);
  utils::SetEnv("PTI_CONV_CLOCK_SEGMENTS", "0");
  EXPECT_EQ(ClockConversionModeFromEnv(), ClockConversionMode::kOffset);
  utils::SetEnv("PTI_CONV_CLOCK_SEGMENTS", "1");
  EXPECT_EQ(ClockConversionModeFromEnv(), ClockConversionMode::kRateSegments);
  utils::SetEnv("PTI_CONV_CLOCK_SEGMENTS", saved.c_str());
  EXPECT_EQ(ClockConverter<>().Mode(), ClockConversionMode::kOffset);
}

namespace {

constexpr uint64_t kMs = 1'000'000;

// User clock as a piecewise-linear function of RAW time, rate 1 outside the knots.
struct GroundTruthClock {
  std::vector<std::pair<int64_t, int64_t>> knots;  // (raw, user), raw increasing
  uint64_t raw_ns = 0;

  uint64_t At(uint64_t raw) const {
    const auto r = static_cast<int64_t>(raw);
    if (r <= knots.front().first) return knots.front().second - (knots.front().first - r);
    for (size_t i = 1; i < knots.size(); ++i) {
      const auto [r0, u0] = knots[i - 1];
      const auto [r1, u1] = knots[i];
      if (r <= r1) return u0 + (u1 - u0) * (r - r0) / (r1 - r0);
    }
    return knots.back().second + (r - knots.back().first);
  }

  auto Raw() {
    return [this] { return raw_ns; };
  }
  auto User() {
    return [this] { return At(raw_ns); };
  }
};

using GroundTruthConverter = ClockConverter<decltype(std::declval<GroundTruthClock&>().Raw()),
                                            decltype(std::declval<GroundTruthClock&>().User())>;

constexpr uint64_t kNoAutomaticRefresh = UINT64_MAX;

// Compares conversions with the true user time (conversion error e_c) and with earlier
// conversions of the same timestamp (repeatability error e_r).
class ClockConverterGroundTruthTest : public ::testing::TestWithParam<ClockConversionMode> {
 protected:
  // Registers the clock at the first RAW time and probes it at the others.
  void CalibrateAt(std::initializer_list<uint64_t> raw_times) {
    bool registered = false;
    for (const auto raw : raw_times) {
      clock_.raw_ns = raw;
      if (registered) {
        converter_.Update();
      } else {
        converter_.SetUserClock(clock_.User());
        registered = true;
      }
    }
  }

  uint64_t Convert(uint64_t raw) {
    uint64_t user = 0;
    EXPECT_EQ(converter_.ConvertTimestamps({{raw, user}}), ClockConversionStatus::Success);
    return user;
  }

  // Exact with rate segments; the offset of the latest probe can be off by the drift since.
  uint64_t Tolerance(uint64_t drift_ns) const {
    return GetParam() == ClockConversionMode::kRateSegments ? 0 : drift_ns;
  }

  GroundTruthClock clock_;
  GroundTruthConverter converter_{kNoAutomaticRefresh, clock_.Raw(), GetParam()};
};

}  // namespace

// The user clock runs 25% fast between RAW 1 ms and 9 ms.
TEST_P(ClockConverterGroundTruthTest, RecordDurationFollowsSpedUpUserClock) {
  clock_.knots = {{1 * kMs, 2 * kMs}, {9 * kMs, 12 * kMs}};
  CalibrateAt({1 * kMs, 2 * kMs, 3 * kMs, 4 * kMs});
  uint64_t start = 0;
  uint64_t end = 0;
  ASSERT_EQ(converter_.ConvertTimestamps({{1'200'000, start}, {3'800'000, end}}),
            ClockConversionStatus::Success);
  EXPECT_NEAR(start, clock_.At(1'200'000), Tolerance(750'000));
  EXPECT_NEAR(end, clock_.At(3'800'000), Tolerance(750'000));
  EXPECT_NEAR(end - start, clock_.At(3'800'000) - clock_.At(1'200'000), Tolerance(650'000));
}

// The user clock runs 25% slow between RAW 1 ms and 9 ms; the record spans a probe.
TEST_P(ClockConverterGroundTruthTest, RecordFieldsFollowSlowedUserClockAndKeepOrder) {
  clock_.knots = {{1 * kMs, 2 * kMs}, {9 * kMs, 8 * kMs}};
  CalibrateAt({1 * kMs, 2 * kMs, 3 * kMs});
  uint64_t append = 0;
  uint64_t submit = 0;
  uint64_t start = 0;
  uint64_t end = 0;
  ASSERT_EQ(converter_.ConvertTimestamps(
                {{1'800'000, append}, {1'900'000, submit}, {2'100'000, start}, {2'200'000, end}}),
            ClockConversionStatus::Success);
  EXPECT_LE(append, submit);
  EXPECT_LE(submit, start);
  EXPECT_LE(start, end);
  EXPECT_NEAR(append, clock_.At(1'800'000), Tolerance(300'000));
  EXPECT_NEAR(end, clock_.At(2'200'000), Tolerance(300'000));
}

TEST_P(ClockConverterGroundTruthTest, RateChangeSplitsAtLastMatchingProbe) {
  clock_.knots = {{1 * kMs, 2 * kMs}, {3 * kMs, 4 * kMs}, {9 * kMs, 11'500'000}};
  CalibrateAt({1 * kMs, 2 * kMs, 3 * kMs, 4 * kMs, 5 * kMs});
  for (const uint64_t raw : {1'500'000, 2'500'000, 3'500'000, 4'500'000}) {
    EXPECT_NEAR(Convert(raw), clock_.At(raw), Tolerance(1'000'000)) << "raw=" << raw;
  }
}

TEST_P(ClockConverterGroundTruthTest, ConversionIsRepeatableAcrossMatchingProbe) {
  clock_.knots = {{1 * kMs, 2 * kMs}, {9 * kMs, 12 * kMs}};
  CalibrateAt({1 * kMs, 2 * kMs, 3 * kMs});
  const auto before = Convert(3'500'000);
  clock_.raw_ns = 4 * kMs;
  converter_.Update();
  const auto after = Convert(3'500'000);
  if (GetParam() == ClockConversionMode::kRateSegments) {
    EXPECT_EQ(after, before);
    EXPECT_EQ(after, clock_.At(3'500'000));
  } else {
    // The offset of the later probe moves the earlier event: e_r = 250 us
    EXPECT_EQ(after - before, 250'000U);
  }
}

INSTANTIATE_TEST_SUITE_P(Modes, ClockConverterGroundTruthTest,
                         ::testing::Values(ClockConversionMode::kOffset,
                                           ClockConversionMode::kRateSegments),
                         [](const auto& info) {
                           return info.param == ClockConversionMode::kOffset ? "Offset"
                                                                             : "RateSegments";
                         });

TEST(ClockConverterSegmentsTest, BatchRefreshesWhenDue) {
  GroundTruthClock clock;
  clock.knots = {{1 * kMs, 2 * kMs}, {9 * kMs, 12 * kMs}};  // 25% fast
  GroundTruthConverter converter{kMs, clock.Raw(), ClockConversionMode::kRateSegments};
  clock.raw_ns = 1 * kMs;
  converter.SetUserClock(clock.User());
  uint64_t user = 0;
  // RAW 0 converts without publishing, so the refit below is not limited by a revision budget.
  clock.raw_ns = 1'500'000;
  ASSERT_EQ(converter.ConvertTimestamps({{0, user}}), ClockConversionStatus::Success);
  EXPECT_EQ(converter.Convert(1'400'000).timestamp_ns, 2'400'000U);
  // Due: the probe misses and the open segment follows the user clock.
  clock.raw_ns = 2'500'000;
  ASSERT_EQ(converter.ConvertTimestamps({{0, user}}), ClockConversionStatus::Success);
  EXPECT_EQ(converter.Convert(1'400'000).timestamp_ns, clock.At(1'400'000));
}

TEST(ClockConverterSegmentsTest, WithoutUserClockConversionIsIdentity) {
  ClockConverter<> converter{kNoAutomaticRefresh, {}, ClockConversionMode::kRateSegments};
  uint64_t user = 0;
  ASSERT_EQ(converter.ConvertTimestamps({{123, user}}), ClockConversionStatus::Success);
  EXPECT_EQ(user, 123U);
}

TEST(ClockConverterSegmentsTest, BatchWritesEveryFieldAndReportsFailure) {
  constexpr uint64_t kRaw = 1'000;
  const auto raw = [] { return kRaw; };
  const auto user = [] { return UINT64_MAX - 1'000; };
  ClockConverter<decltype(raw), decltype(user)> converter{kNoAutomaticRefresh, raw,
                                                          ClockConversionMode::kRateSegments};
  converter.SetUserClock(user);
  uint64_t zero = 1;
  uint64_t valid = 0;
  uint64_t overflow = 1;
  EXPECT_EQ(converter.ConvertTimestamps({{0, zero}, {kRaw + 500, valid}, {kRaw + 2'000, overflow}}),
            ClockConversionStatus::OutOfRange);
  EXPECT_EQ(zero, 0U);
  EXPECT_EQ(valid, UINT64_MAX - 500);
  EXPECT_EQ(overflow, 0U);
}

// Steady +20 ppm skew with a 20 ns bracket: records converted every 0.2 ms between automatic 1 ms
// refreshes keep their order, accuracy and durations.
TEST(ClockConverterSegmentsTest, SteadySkewWithAutomaticRefresh) {
  constexpr uint64_t kBracket = 20;
  constexpr uint64_t kStart = 1 * kMs;
  const auto truth = [](uint64_t raw) {
    return 2 * kMs + (raw - kStart) + (raw - kStart) / 50'000;
  };
  uint64_t now = kStart;
  // Each RAW read advances time, so a user read is bracketed by kBracket ns.
  const auto raw = [&now] {
    const uint64_t value = now;
    now += kBracket;
    return value;
  };
  const auto user = [&now, truth] { return truth(now); };
  ClockConverter<decltype(raw), decltype(user)> converter{kMs, raw,
                                                          ClockConversionMode::kRateSegments};
  converter.SetUserClock(user);
  std::vector<std::pair<uint64_t, uint64_t>> published;
  uint64_t previous = 0;
  for (uint64_t elapsed = 200'000; elapsed <= 200 * kMs; elapsed += 200'000) {
    now = kStart + elapsed;
    const uint64_t end_raw = now - 1;
    const uint64_t start_raw = end_raw - kMs;
    uint64_t start = 0;
    uint64_t end = 0;
    ASSERT_EQ(converter.ConvertTimestamps({{start_raw, start}, {end_raw, end}}),
              ClockConversionStatus::Success);
    EXPECT_GT(end, previous) << "elapsed=" << elapsed;
    EXPECT_NEAR(end, truth(end_raw), SegmentMapping::kToleranceNs + 2 * kBracket)
        << "elapsed=" << elapsed;
    if (elapsed > 100 * kMs) {
      EXPECT_NEAR(end - start, truth(end_raw) - truth(start_raw), 1) << "elapsed=" << elapsed;
    }
    previous = end;
    published.emplace_back(end_raw, end);
  }
  for (const auto& [raw_ns, first] : published) {
    EXPECT_NEAR(converter.Convert(raw_ns).timestamp_ns, first, SegmentMapping::kToleranceNs)
        << "raw=" << raw_ns;
  }
}
