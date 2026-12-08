// ==============================================================
// Copyright (C) Intel Corporation
//
// SPDX-License-Identifier: MIT
// =============================================================
#ifndef SRC_CLOCK_CONVERTER_H_
#define SRC_CLOCK_CONVERTER_H_

#include <cstdint>
#include <initializer_list>
#include <optional>
#include <type_traits>
#include <utility>

#include "utils/utils.h"

// OutOfRange indicates that a converted timestamp cannot be represented as uint64_t.
enum class ClockConversionStatus { Success, OutOfRange };

// Timestamp in nanoseconds; failure returns zero, which can also be a successful result.
struct ClockConversionResult {
  uint64_t timestamp_ns;
  ClockConversionStatus status;
};

namespace clock_converter_detail {
struct MonotonicRawClock {
  uint64_t operator()() const { return utils::GetMonotonicRawTime(); }
};

ClockConversionResult ConvertWithOffset(uint64_t timestamp, int64_t time_shift);
}  // namespace clock_converter_detail

template <typename RawReader, typename UserReader>
inline int64_t MeasureClockCalibration(RawReader&& read_raw, UserReader&& read_user) {
  read_user();
  read_raw();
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
  return selected_user >= selected_raw
             ? static_cast<int64_t>(selected_user - selected_raw)
             : -1 - static_cast<int64_t>(selected_raw - selected_user - 1);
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
                          RawClock raw_clock = {})
      : raw_clock_(std::move(raw_clock)), refresh_interval_ns_(refresh_interval_ns) {}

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
    last_refresh_ns_ = raw_clock_();
    Update();
  }

  // Incorporate a calibration without resetting or moving the refresh deadline. Requires a user
  // clock.
  void Update() {
    PTI_ASSERT(user_clock_.has_value());
    time_shift_ = MeasureClockCalibration(raw_clock_, *user_clock_);
  }

  // Convert using current state without sampling; RAW zero is preserved with Success status.
  [[nodiscard]] ClockConversionResult Convert(uint64_t raw_timestamp_ns) const {
    return clock_converter_detail::ConvertWithOffset(raw_timestamp_ns, time_shift_);
  }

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
      }
    }
    return status;
  }

 private:
  int64_t time_shift_ = 0;
  std::optional<UserClock> user_clock_;
  RawClock raw_clock_;
  uint64_t refresh_interval_ns_ = 0;
  uint64_t last_refresh_ns_ = 0;
};

#endif  // SRC_CLOCK_CONVERTER_H_
