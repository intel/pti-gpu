// ==============================================================
// Copyright (C) Intel Corporation
//
// SPDX-License-Identifier: MIT
// =============================================================
#include "clock_converter.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cmath>

namespace clock_converter_detail {

ClockConversionResult ConvertWithOffset(uint64_t timestamp, int64_t time_shift) {
  if (timestamp == 0) {
    SPDLOG_DEBUG("Timestamp is 0 when shifting time domains: TS: {}, time_shift: {}", timestamp,
                 time_shift);
    return {0, ClockConversionStatus::Success};
  }
  if (time_shift < 0) {
    const uint64_t magnitude = 0ULL - static_cast<uint64_t>(time_shift);
    if (timestamp < magnitude) {
      SPDLOG_WARN(
          "Timestamp underflow detected when shifting time domains: TS: {}, "
          "time_shift: {}",
          timestamp, time_shift);
      return {0, ClockConversionStatus::OutOfRange};
    }
    return {timestamp - magnitude, ClockConversionStatus::Success};
  }
  if ((UINT64_MAX - timestamp) < static_cast<uint64_t>(time_shift)) {
    SPDLOG_WARN(
        "Timestamp overflow detected when shifting time domains: TS: {}, "
        "time_shift: {}",
        timestamp, time_shift);
    return {0, ClockConversionStatus::OutOfRange};
  }
  return {timestamp + static_cast<uint64_t>(time_shift), ClockConversionStatus::Success};
}

namespace {

double SignedDifference(uint64_t a, uint64_t b) {
  return a >= b ? static_cast<double>(a - b) : -static_cast<double>(b - a);
}

ClockConversionResult AddDelta(uint64_t base, double delta) {
  constexpr double kLimit = 9.2e18;  // below INT64_MAX, so llround is defined
  if (!std::isfinite(delta) || std::fabs(delta) >= kLimit) {
    return {0, ClockConversionStatus::OutOfRange};
  }
  const int64_t step = std::llround(delta);
  if (step < 0) {
    const uint64_t magnitude = 0ULL - static_cast<uint64_t>(step);
    if (base < magnitude) return {0, ClockConversionStatus::OutOfRange};
    return {base - magnitude, ClockConversionStatus::Success};
  }
  if (UINT64_MAX - base < static_cast<uint64_t>(step)) {
    return {0, ClockConversionStatus::OutOfRange};
  }
  return {base + static_cast<uint64_t>(step), ClockConversionStatus::Success};
}

}  // namespace

double SegmentMapping::PairingUncertainty(uint64_t bracket_ns, double rate) {
  const uint64_t half_bracket = bracket_ns / 2 + bracket_ns % 2;
  return std::ceil(std::fabs(rate) * static_cast<double>(half_bracket));
}

void SegmentMapping::Reset() {
  anchors_.clear();
  last_match_.reset();
  previous_pairing_ns_ = 0;
  latest_pairing_ns_ = 0;
  published_raw_max_.reset();
  published_budget_ns_ = 0;
}

void SegmentMapping::AddSample(const ClockSample& sample) {
  const double pairing = PairingUncertainty(sample.bracket_ns, OpenRate());
  if (anchors_.empty()) {
    // The first pair fixes the offset; the rate is 1 until a probe shows otherwise.
    anchors_.push_back({sample.raw_ns, sample.user_ns, 1.0});
    latest_pairing_ns_ = pairing;
    previous_pairing_ns_ = pairing;
    return;
  }
  const Anchor anchor = anchors_.back();
  // A sample not after the open anchor cannot test the mapping and is ignored.
  if (sample.raw_ns <= anchor.raw_ns) return;
  latest_pairing_ns_ = pairing;
  // d: user time measured minus user time predicted by the open segment
  const double residual = SignedDifference(sample.user_ns, anchor.user_ns) -
                          anchor.rate * SignedDifference(sample.raw_ns, anchor.raw_ns);
  const double noise = pairing + previous_pairing_ns_;  // U
  if (std::fabs(residual) + noise <= kToleranceNs) {
    last_match_ = Match{sample, residual};
  } else if (std::fabs(residual) - noise > kToleranceNs) {
    SPDLOG_DEBUG("Clock probe missed by {} ns (uncertainty {} ns), starting a new segment",
                 residual, noise);
    Split(sample);
  }
  // Otherwise inconclusive: the next probe decides, the last match is kept.
  previous_pairing_ns_ = pairing;
}

void SegmentMapping::Split(const ClockSample& miss) {
  Anchor start = anchors_.back();
  // Measured point the open rate is taken from, so a kept offset is not folded into the slope.
  ClockSample reference{start.raw_ns, start.user_ns, 0};
  if (last_match_) {
    const Match match = *last_match_;
    reference = match.sample;
    // Refit the closed segment to the measured match unless that revises published results by
    // more than their budget; then keep the closed segment's line through the match.
    uint64_t match_user = match.sample.user_ns;
    if (published_raw_max_ && *published_raw_max_ > start.raw_ns) {
      const double span = SignedDifference(match.sample.raw_ns, start.raw_ns);
      const double fraction =
          (std::min)(1.0, SignedDifference(*published_raw_max_, start.raw_ns) / span);
      if (std::fabs(match.residual_ns) * fraction > published_budget_ns_) {
        match_user = AddDelta(match.sample.user_ns, -match.residual_ns).timestamp_ns;
      }
    }
    anchors_.back().rate = SignedDifference(match_user, start.user_ns) /
                           SignedDifference(match.sample.raw_ns, start.raw_ns);
    start = {match.sample.raw_ns, match_user, anchors_.back().rate};
    anchors_.push_back(start);
  }
  last_match_.reset();
  published_raw_max_.reset();
  published_budget_ns_ = 0;
  if (miss.raw_ns <= start.raw_ns) return;

  const double rate = SignedDifference(miss.user_ns, reference.user_ns) /
                      SignedDifference(miss.raw_ns, reference.raw_ns);
  if (rate < kMinRate) {
    SPDLOG_DEBUG("Clock probe implies rate {}, limited to {}", rate, kMinRate);
    anchors_.back().rate = kMinRate;
    return;
  }
  anchors_.back().rate = rate;
  last_match_ = Match{miss, SignedDifference(miss.user_ns, start.user_ns) -
                                rate * SignedDifference(miss.raw_ns, start.raw_ns)};
}

ClockConversionResult SegmentMapping::Convert(uint64_t raw_ns) const {
  if (raw_ns == 0) {
    return {0, ClockConversionStatus::Success};
  }
  if (anchors_.empty()) {
    return {raw_ns, ClockConversionStatus::Success};
  }
  // Latest segment starting at or before the event; the earliest one extrapolates backward.
  std::size_t index = anchors_.size() - 1;
  while (index > 0 && anchors_[index].raw_ns > raw_ns) --index;
  const Anchor& anchor = anchors_[index];
  const auto result =
      AddDelta(anchor.user_ns, anchor.rate * SignedDifference(raw_ns, anchor.raw_ns));
  if (result.status == ClockConversionStatus::OutOfRange) {
    SPDLOG_WARN("Timestamp out of range when shifting time domains: TS: {}", raw_ns);
  }
  return result;
}

void SegmentMapping::NotePublished(uint64_t raw_ns) {
  if (raw_ns == 0 || anchors_.empty() || raw_ns <= anchors_.back().raw_ns) return;
  // E: a quarter of the target gap, or less for a precise calibration
  const double budget = (std::min)(4 * latest_pairing_ns_, kUserGapNs / 4);
  published_budget_ns_ = published_raw_max_ ? (std::min)(published_budget_ns_, budget) : budget;
  published_raw_max_ = published_raw_max_ ? (std::max)(*published_raw_max_, raw_ns) : raw_ns;
}

}  // namespace clock_converter_detail
