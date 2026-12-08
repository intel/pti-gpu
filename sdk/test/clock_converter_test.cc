//==============================================================
// Copyright (C) Intel Corporation
//
// SPDX-License-Identifier: MIT
// =============================================================
#include "clock_converter.h"

#include <gtest/gtest.h>

#include <string>

#include "utils/utils.h"
#include "view_helpers.h"

namespace {

uint64_t RecordConversionResult(ClockConversionResult result) {
  ::ApplyClockConversion(result.status);
  return result.timestamp_ns;
}

std::string ExpectedCalibrationReads() {
  std::string reads = "UR";
  for (int sample = 0; sample < 50; ++sample) {
    reads += "RUR";
  }
  return reads;
}

struct TestClock {
  TestClock(uint64_t raw = 100, int64_t offset = 1'000) : raw_ns(raw), offset_ns(offset) {}

  uint64_t raw_ns;
  int64_t offset_ns;
  uint64_t raw_step = 0;
  uint64_t raw_count = 0;
  uint64_t user_count = 0;
  std::string reads;

  auto Raw() {
    return [this] {
      reads += 'R';
      ++raw_count;
      const auto value = raw_ns;
      raw_ns += raw_step;
      return value;
    };
  }

  auto User() {
    return [this] {
      reads += 'U';
      ++user_count;
      return raw_ns + static_cast<uint64_t>(offset_ns);
    };
  }
};

using TestClockConverter = ClockConverter<decltype(std::declval<TestClock&>().Raw()),
                                          decltype(std::declval<TestClock&>().User())>;

}  // namespace

class ClockConversionAdapterTest : public ::testing::Test {
 protected:
  void SetUp() override { ViewStateInstance().SetState(pti_result::PTI_SUCCESS); }

  void TearDown() override { ViewStateInstance().SetState(pti_result::PTI_SUCCESS); }
};

TEST(ClockConverterTest, ClockConverterMatchesOffsetConversion) {
  for (const int64_t offset :
       {-INT64_MAX, int64_t{-100}, int64_t{-1}, int64_t{0}, int64_t{1}, int64_t{100}, INT64_MAX}) {
    TestClock clock(offset < 0 ? static_cast<uint64_t>(-offset) : 0, offset);
    TestClockConverter converter(1'000, clock.Raw());
    converter.SetUserClock(clock.User());
    for (const uint64_t timestamp :
         {uint64_t{0}, uint64_t{1}, uint64_t{99}, uint64_t{100}, static_cast<uint64_t>(INT64_MAX),
          UINT64_MAX - 1, UINT64_MAX}) {
      SCOPED_TRACE(::testing::Message() << "offset=" << offset << " timestamp=" << timestamp);
      const bool out_of_range =
          timestamp != 0 && (offset < 0 ? timestamp < static_cast<uint64_t>(-offset)
                                        : UINT64_MAX - timestamp < static_cast<uint64_t>(offset));
      uint64_t expected = 0;
      if (timestamp != 0 && !out_of_range) {
        expected = offset < 0 ? timestamp - static_cast<uint64_t>(-offset)
                              : timestamp + static_cast<uint64_t>(offset);
      }
      const auto result = converter.Convert(timestamp);
      EXPECT_EQ(result.timestamp_ns, expected);
      EXPECT_EQ(result.status,
                out_of_range ? ClockConversionStatus::OutOfRange : ClockConversionStatus::Success);
      uint64_t batch_timestamp = 99;
      const auto batch_status = converter.ConvertTimestamps({{timestamp, batch_timestamp}});
      EXPECT_EQ(batch_timestamp, expected);
      EXPECT_EQ(batch_status, result.status);
    }
  }
}

TEST(ClockConverterTest, RejectsNullUserClockAtRegistration) {
  ClockConverter<> converter;
  EXPECT_DEATH_IF_SUPPORTED(converter.SetUserClock(nullptr),
                            "Condition \\*user_clock_ != nullptr Failed");
}

TEST(ClockConverterTest, ClockConverterAcceptsMinimumShift) {
  constexpr uint64_t origin = uint64_t{1} << 63;
  auto raw = [] { return origin; };
  auto user = [] { return uint64_t{0}; };
  EXPECT_EQ(MeasureClockCalibration(raw, user), INT64_MIN);
  ClockConverter converter(1'000, raw);
  converter.SetUserClock(user);
  EXPECT_EQ(converter.Convert(origin - 1).status, ClockConversionStatus::OutOfRange);
  const auto zero = converter.Convert(origin);
  EXPECT_EQ(zero.status, ClockConversionStatus::Success);
  EXPECT_EQ(zero.timestamp_ns, 0ULL);
  EXPECT_EQ(converter.Convert(origin + 1).timestamp_ns, 1ULL);
}

TEST(ClockConverterTest, ClockConverterPreservesRecordCopyAndUnitRate) {
  TestClock clock(1'000, 9'000);
  TestClockConverter converter(1'000, clock.Raw());
  EXPECT_EQ(converter.Convert(123).timestamp_ns, 123ULL);
  converter.SetUserClock(clock.User());
  const auto record_converter = converter;
  const auto begin = record_converter.Convert(1'100);
  clock.raw_ns = 2'000;
  clock.offset_ns = 7'000;
  converter.Update();
  const auto end = record_converter.Convert(1'200);
  EXPECT_EQ(begin.timestamp_ns, 10'100ULL);
  EXPECT_EQ(end.timestamp_ns - begin.timestamp_ns, 100ULL);
  EXPECT_EQ(converter.Convert(1'100).timestamp_ns, 8'100ULL);
  clock.raw_ns = 5'000;
  clock.offset_ns = -4'900;
  converter.Reset();
  EXPECT_EQ(converter.Convert(5'000).timestamp_ns, 100ULL);
  EXPECT_EQ(record_converter.Convert(1'100).timestamp_ns, begin.timestamp_ns);
}

TEST(ClockConverterTest, ClockConverterDistinguishesZeroAndRangeFailure) {
  TestClock clock(10, -10);
  TestClockConverter converter(1'000, clock.Raw());
  converter.SetUserClock(clock.User());
  for (const uint64_t timestamp : {0ULL, 10ULL}) {
    const auto result = converter.Convert(timestamp);
    EXPECT_EQ(result.timestamp_ns, 0ULL);
    EXPECT_EQ(result.status, ClockConversionStatus::Success);
  }
  const auto underflow = converter.Convert(9);
  EXPECT_EQ(underflow.timestamp_ns, 0ULL);
  EXPECT_EQ(underflow.status, ClockConversionStatus::OutOfRange);
  clock.raw_ns = 0;
  clock.offset_ns = 1;
  converter.Update();
  EXPECT_EQ(converter.Convert(UINT64_MAX - 1).timestamp_ns, UINT64_MAX);
  const auto overflow = converter.Convert(UINT64_MAX);
  EXPECT_EQ(overflow.timestamp_ns, 0ULL);
  EXPECT_EQ(overflow.status, ClockConversionStatus::OutOfRange);
}

TEST(ClockConverterTest, ClockCalibrationPreservesReadSequenceAndSelection) {
  struct CalibrationCase {
    uint64_t selected;
    uint64_t expected_delta;
  };
  for (const auto& test_case :
       {CalibrationCase{0, 1'000}, CalibrationCase{7, 1'693}, CalibrationCase{49, 5'851}}) {
    const auto selected = test_case.selected;
    for (const uint64_t user_origin : {uint64_t{0}, static_cast<uint64_t>(INT64_MAX)}) {
      SCOPED_TRACE(::testing::Message() << "selected=" << selected << " origin=" << user_origin);
      std::string reads;
      uint64_t user_count = 0;
      uint64_t raw_count = 0;
      auto user_clock = [&]() {
        reads += 'U';
        return user_origin + user_count++;
      };
      auto raw_clock = [&]() -> uint64_t {
        reads += 'R';
        const auto call = raw_count++;
        if (call < 2) {
          return 99'999;
        }
        const auto sample = (call - 2) / 2;
        const auto begin = 1'000 + sample * 100;
        const auto width = sample == selected || sample == selected + 1 ? 3 : 20;
        return (call - 2) % 2 == 0 ? begin : begin + width;
      };
      ClockConverter<decltype(raw_clock), decltype(user_clock)> converter(1'000, raw_clock);
      EXPECT_TRUE(reads.empty());
      converter.SetUserClock(user_clock);
      EXPECT_EQ(reads, "R" + ExpectedCalibrationReads());
      EXPECT_EQ(user_count, 51ULL);
      EXPECT_EQ(raw_count, 102ULL);
      const auto minimum = converter.Convert(1);
      EXPECT_EQ(minimum.timestamp_ns,
                user_origin == 0 ? 0 : user_origin - test_case.expected_delta + 1);
      EXPECT_EQ(minimum.status, user_origin == 0 ? ClockConversionStatus::OutOfRange
                                                 : ClockConversionStatus::Success);
      const auto middle = converter.Convert(10'000);
      EXPECT_EQ(middle.timestamp_ns, user_origin + 10'000 - test_case.expected_delta);
      EXPECT_EQ(middle.status, ClockConversionStatus::Success);
      const auto maximum = converter.Convert(UINT64_MAX);
      EXPECT_EQ(maximum.timestamp_ns, user_origin == 0 ? UINT64_MAX - test_case.expected_delta : 0);
      EXPECT_EQ(maximum.status, user_origin == 0 ? ClockConversionStatus::Success
                                                 : ClockConversionStatus::OutOfRange);
    }
  }
}

TEST(ClockConverterTest, ClockCalibrationMidpointDoesNotOverflow) {
  uint64_t raw_count = 0;
  auto user_clock = []() -> uint64_t { return UINT64_MAX - 17; };
  auto raw_clock = [&]() -> uint64_t {
    const auto call = raw_count++;
    return call < 2 || call % 2 == 0 ? UINT64_MAX - 5 : UINT64_MAX - 2;
  };
  ClockConverter<decltype(raw_clock), decltype(user_clock)> converter(1'000, raw_clock);
  converter.SetUserClock(user_clock);
  const auto result = converter.Convert(UINT64_MAX - 4);
  EXPECT_EQ(result.timestamp_ns, UINT64_MAX - 17);
  EXPECT_EQ(result.status, ClockConversionStatus::Success);
  EXPECT_EQ(raw_count, 102ULL);
}

TEST(ClockConverterTest, ClockCalibrationDefaultRawReaderPreservesCallbackCount) {
  uint64_t callback_count = 0;
  auto user_clock = [&]() -> uint64_t {
    ++callback_count;
    return 100'000;
  };
  ClockConverter<clock_converter_detail::MonotonicRawClock, decltype(user_clock)> converter;
  const auto before = utils::GetMonotonicRawTime();
  converter.SetUserClock(user_clock);
  const auto after = utils::GetMonotonicRawTime();
  EXPECT_EQ(callback_count, 51ULL);
  const auto result = converter.Convert(after);
  EXPECT_EQ(result.status, ClockConversionStatus::Success);
  EXPECT_GE(result.timestamp_ns, 100'000ULL);
  EXPECT_LE(result.timestamp_ns, 100'000 + after - before);
}

TEST_F(ClockConversionAdapterTest, ClockConversionAdapterPreservesErrorState) {
  TestClock clock(10, -10);
  TestClockConverter converter(1'000, clock.Raw());
  converter.SetUserClock(clock.User());
  EXPECT_EQ(RecordConversionResult(converter.Convert(10)), 0ULL);
  EXPECT_EQ(ViewStateInstance().GetState(), PTI_SUCCESS);
  const auto underflow = converter.Convert(9);
  EXPECT_EQ(ViewStateInstance().GetState(), PTI_SUCCESS);
  EXPECT_EQ(RecordConversionResult(underflow), 0ULL);
  EXPECT_EQ(ViewStateInstance().GetState(), PTI_ERROR_BAD_TIMESTAMP);
  const auto valid = converter.Convert(11);
  EXPECT_EQ(ViewStateInstance().GetState(), PTI_ERROR_BAD_TIMESTAMP);
  EXPECT_EQ(RecordConversionResult(valid), 1ULL);
  EXPECT_EQ(ViewStateInstance().GetState(), PTI_ERROR_BAD_TIMESTAMP);
}

TEST(ClockConverterTest, ClockBatchRefreshPreservesBoundaryAndReadSequence) {
  TestClock clock;
  TestClockConverter converter(1'000, clock.Raw());
  EXPECT_TRUE(clock.reads.empty());
  uint64_t unchanged = 0;
  EXPECT_EQ(converter.ConvertTimestamps({{7, unchanged}}), ClockConversionStatus::Success);
  EXPECT_EQ(unchanged, 7ULL);
  EXPECT_TRUE(clock.reads.empty());
  converter.SetUserClock(clock.User());
  const auto calibration_reads = ExpectedCalibrationReads();
  EXPECT_EQ(clock.reads, "R" + calibration_reads);
  EXPECT_EQ(clock.user_count, 51ULL);
  EXPECT_EQ(clock.raw_count, 102ULL);
  clock.reads.clear();
  uint64_t begin = 0;
  uint64_t end = 0;
  clock.raw_ns = 1'100;
  clock.offset_ns = 2'000;
  EXPECT_EQ(converter.ConvertTimestamps({{500, begin}, {600, end}}),
            ClockConversionStatus::Success);
  EXPECT_EQ(begin, 1'500ULL);
  EXPECT_EQ(end, 1'600ULL);
  EXPECT_EQ(clock.reads, "R");
  clock.reads.clear();
  clock.raw_ns = 1'101;
  EXPECT_EQ(converter.ConvertTimestamps({{500, begin}, {600, end}}),
            ClockConversionStatus::Success);
  EXPECT_EQ(clock.reads, "RR" + calibration_reads);
  EXPECT_EQ(clock.user_count, 102ULL);
  EXPECT_EQ(begin, 2'500ULL);
  EXPECT_EQ(end, 2'600ULL);
  clock.reads.clear();
  EXPECT_EQ(converter.Convert(500).timestamp_ns, begin);
  EXPECT_EQ(converter.ConvertTimestamps({}), ClockConversionStatus::Success);
  EXPECT_TRUE(clock.reads.empty());
  EXPECT_EQ(converter.ConvertTimestamps({{600, end}}), ClockConversionStatus::Success);
  EXPECT_EQ(clock.reads, "R");
}

TEST(ClockConverterTest, ClockBatchRefreshUsesPreSamplingBookkeeping) {
  TestClock clock;
  TestClockConverter converter(1'000, clock.Raw());
  converter.SetUserClock(clock.User());
  clock.raw_ns = 1'101;
  clock.raw_step = 10;
  uint64_t converted = 0;
  EXPECT_EQ(converter.ConvertTimestamps({{1'000, converted}}), ClockConversionStatus::Success);
  EXPECT_EQ(clock.user_count, 102ULL);
  clock.raw_step = 0;
  clock.reads.clear();
  EXPECT_EQ(converter.ConvertTimestamps({{1'000, converted}}), ClockConversionStatus::Success);
  EXPECT_EQ(clock.user_count, 153ULL);
  EXPECT_EQ(clock.reads.substr(0, 3), "RRU");
}

TEST(ClockConverterTest, ManualUpdateKeepsRefreshDeadline) {
  TestClock clock;
  TestClockConverter converter(1'000, clock.Raw());
  converter.SetUserClock(clock.User());
  clock.reads.clear();
  clock.raw_ns = 900;
  clock.offset_ns = 5'000;
  converter.Update();
  EXPECT_EQ(clock.reads, ExpectedCalibrationReads());
  EXPECT_EQ(clock.user_count, 102ULL);
  EXPECT_EQ(clock.raw_count, 203ULL);
  EXPECT_EQ(converter.Convert(10).timestamp_ns, 5'010ULL);
  uint64_t converted = 0;
  clock.raw_ns = 1'101;
  clock.offset_ns = 1'000;
  EXPECT_EQ(converter.ConvertTimestamps({{10, converted}}), ClockConversionStatus::Success);
  EXPECT_EQ(clock.user_count, 153ULL);
  EXPECT_EQ(converted, 1'010ULL);
}

TEST(ClockConverterTest, ResetRestartsRefreshDeadline) {
  TestClock clock;
  TestClockConverter converter(1'000, clock.Raw());
  converter.SetUserClock(clock.User());
  clock.raw_ns = 2'000;
  clock.offset_ns = 5'000;
  clock.reads.clear();
  converter.Reset();
  EXPECT_EQ(clock.reads, "R" + ExpectedCalibrationReads());
  clock.offset_ns = 6'000;
  uint64_t converted = 0;
  clock.raw_ns = 3'000;
  EXPECT_EQ(converter.ConvertTimestamps({{10, converted}}), ClockConversionStatus::Success);
  EXPECT_EQ(converted, 5'010ULL);
  EXPECT_EQ(clock.user_count, 102ULL);
  clock.raw_ns = 3'001;
  EXPECT_EQ(converter.ConvertTimestamps({{10, converted}}), ClockConversionStatus::Success);
  EXPECT_EQ(converted, 6'010ULL);
  EXPECT_EQ(clock.user_count, 153ULL);
}

TEST(ClockConverterTest, ReplacingUserClockRetainsRawClockAndRefreshInterval) {
  TestClock clock;
  TestClockConverter converter(1'000, clock.Raw());
  converter.SetUserClock(clock.User());
  TestClock replacement(10'000, 3'000);
  clock.raw_ns = 10'000;
  converter.SetUserClock(replacement.User());
  clock.raw_ns = 11'000;
  uint64_t converted = 0;
  EXPECT_EQ(converter.ConvertTimestamps({{10, converted}}), ClockConversionStatus::Success);
  EXPECT_EQ(converted, 3'010ULL);
  EXPECT_EQ(replacement.user_count, 51ULL);
  EXPECT_EQ(replacement.raw_count, 0ULL);
  EXPECT_EQ(clock.user_count, 51ULL);
  clock.raw_ns = 11'001;
  replacement.raw_ns = clock.raw_ns;
  EXPECT_EQ(converter.ConvertTimestamps({{10, converted}}), ClockConversionStatus::Success);
  EXPECT_EQ(converted, 3'010ULL);
  EXPECT_EQ(replacement.user_count, 102ULL);
  EXPECT_EQ(replacement.raw_count, 0ULL);
  EXPECT_EQ(clock.user_count, 51ULL);
}

TEST(ClockConverterTest, ClockBatchConvertsAllFieldsAndAggregatesErrors) {
  TestClock clock(10, -10);
  TestClockConverter converter(1'000, clock.Raw());
  converter.SetUserClock(clock.User());
  uint64_t missing = 99;
  uint64_t exact_zero = 99;
  uint64_t underflow = 99;
  uint64_t valid = 99;
  EXPECT_EQ(
      converter.ConvertTimestamps({{0, missing}, {9, underflow}, {10, exact_zero}, {11, valid}}),
      ClockConversionStatus::OutOfRange);
  EXPECT_EQ(missing, 0ULL);
  EXPECT_EQ(exact_zero, 0ULL);
  EXPECT_EQ(underflow, 0ULL);
  EXPECT_EQ(valid, 1ULL);
  clock.offset_ns = 1;
  converter.Update();
  uint64_t overflow = 99;
  EXPECT_EQ(converter.ConvertTimestamps({{UINT64_MAX, overflow}, {1, valid}}),
            ClockConversionStatus::OutOfRange);
  EXPECT_EQ(overflow, 0ULL);
  EXPECT_EQ(valid, 2ULL);
  EXPECT_EQ(converter.ConvertTimestamps({{valid, valid}}), ClockConversionStatus::Success);
  EXPECT_EQ(valid, 3ULL);
}

TEST_F(ClockConversionAdapterTest, ClockBatchAdapterPreservesErrorState) {
  TestClock clock(0, 1);
  TestClockConverter converter(1'000, clock.Raw());
  converter.SetUserClock(clock.User());
  uint64_t overflow = 99;
  uint64_t valid = 99;
  const auto failure = converter.ConvertTimestamps({{UINT64_MAX, overflow}, {1, valid}});
  EXPECT_EQ(ViewStateInstance().GetState(), PTI_SUCCESS);
  ApplyClockConversion(failure);
  EXPECT_EQ(ViewStateInstance().GetState(), PTI_ERROR_BAD_TIMESTAMP);
  EXPECT_EQ(valid, 2ULL);
  const auto success = converter.ConvertTimestamps({{1, valid}});
  EXPECT_EQ(ViewStateInstance().GetState(), PTI_ERROR_BAD_TIMESTAMP);
  ApplyClockConversion(success);
  EXPECT_EQ(ViewStateInstance().GetState(), PTI_ERROR_BAD_TIMESTAMP);
}
