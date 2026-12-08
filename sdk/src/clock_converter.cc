// ==============================================================
// Copyright (C) Intel Corporation
//
// SPDX-License-Identifier: MIT
// =============================================================
#include "clock_converter.h"

#include <spdlog/spdlog.h>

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

}  // namespace clock_converter_detail
