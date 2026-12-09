// ==============================================================
// Copyright (C) Intel Corporation
//
// SPDX-License-Identifier: MIT
// =============================================================
#ifndef SRC_CLOCK_CONVERTER_H_
#define SRC_CLOCK_CONVERTER_H_

#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <optional>
#include <type_traits>
#include <utility>

#include "utils/circular_buffer.h"
#include "utils/utils.h"

// OutOfRange indicates that a converted timestamp cannot be represented as uint64_t.
enum class ClockConversionStatus { Success, OutOfRange };

// Timestamp in nanoseconds; failure returns zero, which can also be a successful result.
struct ClockConversionResult {
  uint64_t timestamp_ns;
  ClockConversionStatus status;
};

// kOffset adds the offset of the latest calibration to every timestamp (default). kRateSegments
// maps through retained calibration anchors with a rate per segment, see the PTI clock conversion
// improvement overview in the wiki.
enum class ClockConversionMode { kOffset, kRateSegments };

// PTI_CONV_CLOCK_SEGMENTS=1 selects kRateSegments.
inline ClockConversionMode ClockConversionModeFromEnv() {
  return utils::GetEnv("PTI_CONV_CLOCK_SEGMENTS") == "1" ? ClockConversionMode::kRateSegments
                                                         : ClockConversionMode::kOffset;
}

// User clock reading paired with the midpoint of the shortest RAW bracket around it.
struct ClockSample {
  uint64_t raw_ns;
  uint64_t user_ns;
  uint64_t bracket_ns;
};

namespace clock_converter_detail {
struct MonotonicRawClock {
  uint64_t operator()() const { return utils::GetMonotonicRawTime(); }
};

ClockConversionResult ConvertWithOffset(uint64_t timestamp, int64_t time_shift);

// Piecewise-linear RAW-to-user mapping. Each anchor starts a segment with its own rate; a probe
// that the open segment predicts within the tolerance leaves the mapping unchanged.
class SegmentMapping {
 public:
  static constexpr std::size_t kMaxAnchors = 64;
  static constexpr double kToleranceNs = 250;  // T, allowed prediction error of a probe
  static constexpr double kUserGapNs = 500;    // G_user, target gap between kernels
  // Lower bound of a fitted rate: a user clock stepped back is followed by slowing down until it
  // catches up, so converted times never decrease.
  static constexpr double kMinRate = 0.1;

  void Reset();
  void AddSample(const ClockSample& sample);
  [[nodiscard]] ClockConversionResult Convert(uint64_t raw_ns) const;
  // Records a provisional result on the open segment. Its revision is budgeted up to the last
  // match; results after it may move by up to about T + U at the next split.
  void NotePublished(uint64_t raw_ns);
  [[nodiscard]] std::size_t AnchorCount() const { return anchors_.size(); }

  // B: pairing uncertainty of a sample in user nanoseconds.
  [[nodiscard]] static double PairingUncertainty(uint64_t bracket_ns, double rate);

 private:
  struct Anchor {
    uint64_t raw_ns;
    uint64_t user_ns;
    double rate;
  };
  struct Match {
    ClockSample sample;
    double residual_ns;
  };

  [[nodiscard]] double OpenRate() const { return anchors_.empty() ? 1.0 : anchors_.back().rate; }
  void Split(const ClockSample& miss);

  pti::CircularBuffer<Anchor, kMaxAnchors> anchors_;
  std::optional<Match> last_match_;
  double previous_pairing_ns_ = 0;
  double latest_pairing_ns_ = 0;
  std::optional<uint64_t> published_raw_max_;
  double published_budget_ns_ = 0;
};
}  // namespace clock_converter_detail

template <typename RawReader, typename UserReader>
inline ClockSample MeasureClockSample(RawReader&& read_raw, UserReader&& read_user) {
  (void)read_user();
  (void)read_raw();
  constexpr int kNumberOfIterations = 50;
  uint64_t shortest = 0;
  uint64_t selected_raw = 0;
  uint64_t selected_user = 0;
  for (int sample = 0; sample < kNumberOfIterations; ++sample) {
    const uint64_t start = read_raw();
    const uint64_t user = read_user();
    const uint64_t width = read_raw() - start;
    if (sample == 0 || width < shortest) {
      shortest = width;
      selected_raw = start + width / 2;
      selected_user = user;
    }
  }
  return {selected_raw, selected_user, shortest};
}

template <typename RawReader, typename UserReader>
inline int64_t MeasureClockCalibration(RawReader&& read_raw, UserReader&& read_user) {
  const auto sample = MeasureClockSample(read_raw, read_user);
  return sample.user_ns >= sample.raw_ns
             ? static_cast<int64_t>(sample.user_ns - sample.raw_ns)
             : -1 - static_cast<int64_t>(sample.raw_ns - sample.user_ns - 1);
}

// RAW input and output destination; the referenced output must remain valid during the batch.
struct ClockTimestamp {
  uint64_t raw_ns;
  uint64_t& user_ns;
};

// Maps RAW timestamps to user time. Callers must synchronize mutations with all other access.
// Mutating calls may change the mapping of previously converted timestamps.
template <typename RawClock = clock_converter_detail::MonotonicRawClock,
          typename UserClock = uint64_t (*)()>
class ClockConverter {
 public:
  static constexpr uint64_t kDefaultRefreshIntervalNs = 1'000'000;

  // Configure without sampling; the default RAW reader uses PTI's platform clock.
  // Conversion is identity until a user clock is set. The refresh interval is in nanoseconds.
  explicit ClockConverter(uint64_t refresh_interval_ns = kDefaultRefreshIntervalNs,
                          RawClock raw_clock = {},
                          ClockConversionMode mode = ClockConversionMode::kOffset)
      : raw_clock_(std::move(raw_clock)), refresh_interval_ns_(refresh_interval_ns), mode_(mode) {}

  // Store the user reader and reset/recalibrate, retaining the RAW reader and interval.
  template <typename Reader>
  void SetUserClock(Reader&& user_clock) {
    user_clock_.emplace(std::forward<Reader>(user_clock));
    if constexpr (std::is_pointer_v<UserClock>) {
      PTI_ASSERT(*user_clock_ != nullptr);
    }
    Reset();
  }

  // Clear mapping state and recalibrate, restarting refresh timing. Requires a user clock.
  void Reset() {
    segments_.Reset();
    last_refresh_ns_ = raw_clock_();
    Update();
  }

  // Incorporate a calibration without resetting or moving the refresh deadline. Requires a user
  // clock.
  void Update() {
    PTI_ASSERT(user_clock_.has_value());
    if (mode_ == ClockConversionMode::kRateSegments) {
      segments_.AddSample(MeasureClockSample(raw_clock_, *user_clock_));
    } else {
      time_shift_ = MeasureClockCalibration(raw_clock_, *user_clock_);
    }
  }

  // Convert using current state without sampling; RAW zero is preserved with Success status.
  [[nodiscard]] ClockConversionResult Convert(uint64_t raw_timestamp_ns) const {
    if (mode_ == ClockConversionMode::kRateSegments) {
      return segments_.Convert(raw_timestamp_ns);
    }
    return clock_converter_detail::ConvertWithOffset(raw_timestamp_ns, time_shift_);
  }

  [[nodiscard]] ClockConversionMode Mode() const { return mode_; }

  // Refresh once if due, then write all outputs using one mapping state, even if some fail.
  // Returns OutOfRange if any conversion fails; an empty batch succeeds without reading clocks.
  [[nodiscard]] ClockConversionStatus ConvertTimestamps(
      std::initializer_list<ClockTimestamp> timestamps) {
    if (timestamps.size() == 0) {
      return ClockConversionStatus::Success;
    }
    if (user_clock_ && raw_clock_() - last_refresh_ns_ > refresh_interval_ns_) {
      last_refresh_ns_ = raw_clock_();
      Update();
    }
    auto status = ClockConversionStatus::Success;
    for (const auto& timestamp : timestamps) {
      const auto result = Convert(timestamp.raw_ns);
      timestamp.user_ns = result.timestamp_ns;
      if (result.status == ClockConversionStatus::OutOfRange) {
        status = result.status;
      } else if (mode_ == ClockConversionMode::kRateSegments) {
        segments_.NotePublished(timestamp.raw_ns);
      }
    }
    return status;
  }

 private:
  int64_t time_shift_ = 0;
  clock_converter_detail::SegmentMapping segments_;
  std::optional<UserClock> user_clock_;
  RawClock raw_clock_;
  uint64_t refresh_interval_ns_ = 0;
  uint64_t last_refresh_ns_ = 0;
  ClockConversionMode mode_ = ClockConversionMode::kOffset;
};

#endif  // SRC_CLOCK_CONVERTER_H_
