//==============================================================
// Copyright (C) Intel Corporation
//
// SPDX-License-Identifier: MIT
// =============================================================

#ifndef PTI_METRICS_METRICS_TIME_SYNC_H_
#define PTI_METRICS_METRICS_TIME_SYNC_H_

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "clock_converter.h"
#include "utils/utils.h"

// Conversion of time-based sample timestamps from the metric timer to the user clock, the clock
// of view records. All times are in ns. A metric timer narrower than 64 bits wraps around every
// timer_span ns; timer_span is 0 for a timer that does not wrap around.

namespace pti {
namespace metrics {

// Measures the shift of the user clock from CLOCK_MONOTONIC_RAW and its generation. The user
// function is called without the registry lock, so a registration during the measurement is
// detected and the measurement repeated. False if the clock is registered again every time.
inline bool MeasureUserClockShift(int64_t& shift, uint64_t& generation) {
  constexpr int kMaxAttempts = 3;
  for (int attempt = 0; attempt < kMaxAttempts; ++attempt) {
    const auto user_clock = ::utils::GetUserClock();
    const int64_t measured =
        MeasureClockCalibration(::utils::GetMonotonicRawTime, user_clock.function);
    if (::utils::GetUserClock().generation == user_clock.generation) {
      shift = measured;
      generation = user_clock.generation;
      return true;
    }
  }
  return false;
}

enum class TimeSyncPointKind {
  kStreamerOpen,
  kPeriodic,
  kStreamerClosed,
};

struct TimeSyncPoint {
  uint64_t host_time = 0;              // CLOCK_MONOTONIC_RAW or equivalent
  uint64_t metric_time = 0;            // unwrapped: does not decrease on wraparound
  int64_t user_time_shift = 0;         // user clock - host_time
  uint64_t user_clock_generation = 0;  // utils::UserClock::generation user_time_shift is for
  uint64_t raw_data_offset = 0;        // raw data captured before the point
  TimeSyncPointKind kind = TimeSyncPointKind::kPeriodic;
  // False if the times could not be read: a kStreamerOpen point still marks where its period starts
  bool has_time = true;
};

inline uint64_t MetricTicksToNs(uint64_t ticks, uint64_t frequency) {
  constexpr uint64_t kNsecInSec = 1'000'000'000ULL;
  // Split to avoid overflowing ticks * kNsecInSec
  return (ticks / frequency) * kNsecInSec + (ticks % frequency) * kNsecInSec / frequency;
}

// Ticks of a timer to the ticks of another timer of the same origin, e.g. of the device timer to
// those of the metric timer, as Metrics Discovery converts them
inline uint64_t ConvertTicks(uint64_t ticks, uint64_t from_frequency, uint64_t to_frequency) {
  if (from_frequency == to_frequency || from_frequency == 0) {
    return ticks;
  }
  // Split to avoid overflowing ticks * to_frequency
  return (ticks / from_frequency) * to_frequency +
         (ticks % from_frequency) * to_frequency / from_frequency;
}

// Time between wraparounds of a timer, 0 if it does not wrap around in decades: unwrapped times
// are kept below a few spans, so they do not overflow
inline uint64_t TimerSpan(uint64_t mask, uint64_t frequency) {
  constexpr uint64_t kNsecInSec = 1'000'000'000ULL;
  constexpr uint64_t kMaxSpan = UINT64_MAX / 8;  // 73 years
  if (frequency == 0 || mask == UINT64_MAX || mask / frequency >= kMaxSpan / kNsecInSec) {
    return 0;
  }
  const uint64_t span = MetricTicksToNs(mask + 1, frequency);
  return (span <= kMaxSpan) ? span : 0;
}

// value + delta; false if the result is out of the range of uint64_t
inline bool AddTimeDelta(uint64_t value, int64_t delta, uint64_t& result) {
  if (delta < 0) {
    const uint64_t magnitude = static_cast<uint64_t>(-(delta + 1)) + 1;
    if (magnitude > value) {
      return false;
    }
    result = value - magnitude;
  } else {
    const auto magnitude = static_cast<uint64_t>(delta);
    if (magnitude > UINT64_MAX - value) {
      return false;
    }
    result = value + magnitude;
  }
  return true;
}

// The smallest time not earlier than base that the wrapped timestamp can stand for
inline uint64_t UnwrapMetricTime(uint64_t wrapped_time, uint64_t base, uint64_t timer_span) {
  return base + (wrapped_time % timer_span + timer_span - base % timer_span) % timer_span;
}

// point.metric_time is as read from the device. It is unwrapped with the host time elapsed since
// the previous point, so points may be more than timer_span apart (e.g. across a pause). The first
// point is put one span later, so that the samples a little earlier than it are not negative.
inline void AppendTimeSyncPoint(std::vector<TimeSyncPoint>& points, TimeSyncPoint point,
                                uint64_t timer_span) {
  if (timer_span != 0 && point.has_time) {
    const auto previous = std::find_if(points.rbegin(), points.rend(),
                                       [](const TimeSyncPoint& p) { return p.has_time; });
    if (previous == points.rend()) {
      point.metric_time = point.metric_time % timer_span + timer_span;
    } else {
      const uint64_t expected = previous->metric_time + (point.host_time - previous->host_time);
      const uint64_t base = (expected > timer_span / 2) ? expected - timer_span / 2 : 0;
      point.metric_time = UnwrapMetricTime(point.metric_time, base, timer_span);
    }
  }
  points.push_back(point);
}

// Raw data captured from one streamer open to the following close
struct StreamerPeriod {
  static constexpr size_t kNoSyncPoint = static_cast<size_t>(-1);
  size_t open_point = kNoSyncPoint;  // index of the kStreamerOpen sync point of the period
  uint64_t raw_data_begin = 0;
  uint64_t raw_data_end = 0;
};

// Empty periods are left out. Without kStreamerOpen points all data is one period.
inline std::vector<StreamerPeriod> GetStreamerPeriods(const std::vector<TimeSyncPoint>& points,
                                                      uint64_t raw_data_size) {
  std::vector<StreamerPeriod> periods;
  StreamerPeriod current;
  for (size_t i = 0; i < points.size(); ++i) {
    if (points[i].kind != TimeSyncPointKind::kStreamerOpen) {
      continue;
    }
    const uint64_t offset =
        (points[i].raw_data_offset < raw_data_size) ? points[i].raw_data_offset : raw_data_size;
    if (offset < current.raw_data_begin) {
      continue;
    }
    current.raw_data_end = offset;
    if (current.raw_data_end > current.raw_data_begin) {
      periods.push_back(current);
    }
    current = {i, offset, offset};
  }
  current.raw_data_end = raw_data_size;
  if (current.raw_data_end > current.raw_data_begin) {
    periods.push_back(current);
  }
  return periods;
}

// Converts sample timestamps of one collection; samples must be passed in time order. Refers to
// points, which must outlive the converter and not change while it is used.
class SampleTimeConverter {
 public:
  // Reported for a sample that cannot be converted, as in the rest of PTI
  static constexpr uint64_t kInvalidTime = 0;

  SampleTimeConverter(const std::vector<TimeSyncPoint>& points, uint64_t timer_span)
      : points_(points), timer_span_(timer_span) {
    BeginStreamerPeriod(StreamerPeriod::kNoSyncPoint);
  }
  SampleTimeConverter(std::vector<TimeSyncPoint>&& points, uint64_t timer_span) = delete;

  // With a narrow timer, the timestamps of samples after a pause cannot tell how many times the
  // timer wrapped around during the pause; the open sync point of their period can. If its times
  // could not be read, the first point of the period with times is taken instead.
  void BeginStreamerPeriod(size_t open_point) {
    size_t anchor = (open_point == StreamerPeriod::kNoSyncPoint) ? 0 : open_point;
    while (anchor < points_.size() && !points_[anchor].has_time) {
      ++anchor;
      if (open_point != StreamerPeriod::kNoSyncPoint && anchor < points_.size() &&
          points_[anchor].kind == TimeSyncPointKind::kStreamerOpen) {
        anchor = points_.size();  // the next period begins
      }
    }
    period_has_time_ = anchor < points_.size();
    if (period_has_time_) {
      anchor_ = anchor;
      cursor_ = anchor;
      last_time_ = UnwrapBase(points_[anchor].metric_time);
    }
  }

  // raw_data_offset: where the sample is in the raw data, it may be estimated
  uint64_t ToUserTime(uint64_t sample_time, uint64_t raw_data_offset) {
    if (!period_has_time_) {
      return kInvalidTime;
    }
    uint64_t time = sample_time;
    if (timer_span_ != 0) {
      time = Unwrap(sample_time, raw_data_offset);
    }
    last_time_ = time;
    // The sync point with times at or before the sample, not before the period
    for (size_t next = NextWithTime(cursor_);
         next < points_.size() && points_[next].metric_time <= time; next = NextWithTime(cursor_)) {
      cursor_ = next;
    }
    while (cursor_ > anchor_ && points_[cursor_].metric_time > time) {
      do {
        --cursor_;
      } while (!points_[cursor_].has_time);
    }

    // Host time is interpolated between the sync points around the sample, so the conversion is
    // continuous at a sync point although the interval between them differs a little on the host
    // and on the metric timer. The user clock shift is interpolated to follow a drifting user
    // clock, but not across a registration of the user clock. A step of the clock within one
    // registration (e.g. NTP stepping CLOCK_REALTIME) is spread over at most one sync interval.
    const TimeSyncPoint& point = points_[cursor_];
    const int64_t elapsed = static_cast<int64_t>(time - point.metric_time);
    int64_t host_elapsed = elapsed;
    int64_t shift = point.user_time_shift;
    const size_t next_idx = NextWithTime(cursor_);
    if (elapsed > 0 && next_idx < points_.size()) {
      const TimeSyncPoint& next = points_[next_idx];
      const uint64_t interval = next.metric_time - point.metric_time;
      if (static_cast<uint64_t>(elapsed) < interval) {
        const double fraction = static_cast<double>(elapsed) / static_cast<double>(interval);
        host_elapsed =
            std::llround(static_cast<double>(next.host_time - point.host_time) * fraction);
        if (next.user_clock_generation == point.user_clock_generation) {
          shift += std::llround(static_cast<double>(next.user_time_shift - shift) * fraction);
        }
      }
    }
    // A user time before the epoch of the user clock or past the range is not valid
    uint64_t host_time = 0;
    uint64_t user_time = 0;
    if (!AddTimeDelta(point.host_time, host_elapsed, host_time) ||
        !AddTimeDelta(host_time, shift, user_time)) {
      return kInvalidTime;
    }
    return user_time;
  }

 private:
  // A sample may be a little earlier than the sync point before it, as the two are not read at
  // the same moment. A quarter of the span leaves room for that and for the first samples of a
  // period, which follow the open point within a sampling interval.
  static constexpr uint64_t kUnwrapMarginDivisor = 4;

  uint64_t UnwrapBase(uint64_t metric_time) const {
    const uint64_t margin = timer_span_ / kUnwrapMarginDivisor;
    return (metric_time > margin) ? metric_time - margin : 0;
  }

  size_t NextWithTime(size_t idx) const {
    do {
      ++idx;
    } while (idx < points_.size() && !points_[idx].has_time);
    return idx;
  }

  // A sample follows the previous one unless the sync points taken before and after its raw data
  // was captured tell otherwise, e.g. after a time without samples longer than the span
  uint64_t Unwrap(uint64_t sample_time, uint64_t raw_data_offset) const {
    uint64_t time = UnwrapMetricTime(sample_time, last_time_, timer_span_);
    const auto after = std::partition_point(
        points_.begin(), points_.end(),
        [raw_data_offset](const TimeSyncPoint& p) { return p.raw_data_offset <= raw_data_offset; });
    // The sample was captured after the points before, a little later than it was reported
    const auto before = std::find_if(std::make_reverse_iterator(after), points_.rend(),
                                     [](const TimeSyncPoint& p) { return p.has_time; });
    if (before != points_.rend()) {
      const uint64_t earliest = UnwrapBase(before->metric_time);
      if (time < earliest) {
        time = UnwrapMetricTime(sample_time, earliest, timer_span_);
      }
    }
    // The sample was reported before the points after were taken
    const auto first_after =
        std::find_if(after, points_.end(), [](const TimeSyncPoint& p) { return p.has_time; });
    if (first_after != points_.end()) {
      const uint64_t latest = first_after->metric_time + timer_span_ / kUnwrapMarginDivisor;
      if (time > latest) {
        time = UnwrapMetricTime(sample_time, latest + 1 - timer_span_, timer_span_);
      }
    }
    return time;
  }

  const std::vector<TimeSyncPoint>& points_;
  uint64_t timer_span_ = 0;
  size_t anchor_ = 0;       // the first sync point with times of the period
  size_t cursor_ = 0;       // a sync point with times
  uint64_t last_time_ = 0;  // unwrapped time of the previous sample
  bool period_has_time_ = false;
};

}  // namespace metrics
}  // namespace pti

#endif  // PTI_METRICS_METRICS_TIME_SYNC_H_
