//==============================================================
// Copyright (C) Intel Corporation
//
// SPDX-License-Identifier: MIT
// =============================================================
#ifndef TEST_GRAPH_GRAPH_RECORD_VALIDATION_H_
#define TEST_GRAPH_GRAPH_RECORD_VALIDATION_H_

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <limits>
#include <ostream>
#include <set>
#include <string>
#include <vector>

#include "graph_record_format.h"
#include "pti/pti_view.h"

template <typename T>
inline void ValidateView(const T* record) {
  EXPECT_NE(record->_start_timestamp,
            (std::numeric_limits<decltype(record->_start_timestamp)>::min)())
      << "Failing record: " << FormatRecord(record);
  EXPECT_NE(record->_start_timestamp,
            (std::numeric_limits<decltype(record->_start_timestamp)>::max)())
      << "Failing record: " << FormatRecord(record);
  EXPECT_NE(record->_end_timestamp, (std::numeric_limits<decltype(record->_end_timestamp)>::min)())
      << "Failing record: " << FormatRecord(record);
  EXPECT_NE(record->_end_timestamp, (std::numeric_limits<decltype(record->_end_timestamp)>::max)())
      << "Failing record: " << FormatRecord(record);
  EXPECT_LT(record->_start_timestamp, record->_end_timestamp)
      << "Failing record: " << FormatRecord(record);
}

template <typename T>
inline void ValidateViewTimestamps(const std::vector<T*>& records) {
  for (const auto* record : records) {
    ValidateView(record);
  }
}

// When a test records its Graph: before ptiViewEnable (on-demand profiling; PTI reads the Graph
// at its first execution) or while the views are enabled (PTI traces the recording).
enum class GraphRecorded { kBeforeEnable, kWhileCollecting };

inline const char* ToString(GraphRecorded recorded) {
  return recorded == GraphRecorded::kBeforeEnable ? "RecordedBeforeEnable"
                                                  : "RecordedWhileCollecting";
}

// Lets gtest and ctest show the case name instead of the raw bytes of the value.
inline void PrintTo(GraphRecorded recorded, std::ostream* os) { *os << ToString(recorded); }

// An API call that each Graph execution must report with the correlation ID of its kernels.
struct GraphExecutionCall {
  pti_api_group_id group;
  uint32_t api_id;
  const char* name;  // for failure messages
};

// Checks the correlation IDs of `execution_count` executions of one Graph:
//  1. all kernel records of one execution have the same ID;
//  2. each call in `calls` has, in each execution, a record with this ID;
//  3. each execution has its own ID.
// The test waits for each execution, so the records of an execution all come before the records of
// the next one: kernels and API records are matched to executions in time order. API records that
// start before `executions_start` (for example the SYCL submits of a Graph recording) are ignored.
// Today the Level Zero test passes 1 call (zeCommandListAppendGraphExt), and no record starts
// before `executions_start`. `calls` and `executions_start` are there for the SYCL-level test
// (PTI-672), which will also check the SYCL record of each execution and must ignore the recording.
inline void ValidateGraphExecutionCorrelationIds(
    std::vector<const pti_view_record_kernel*> kernels,
    const std::vector<const pti_view_record_api*>& api_records, std::size_t kernels_per_execution,
    std::size_t execution_count, const std::vector<GraphExecutionCall>& calls,
    uint64_t executions_start) {
  ASSERT_EQ(kernels.size(), kernels_per_execution * execution_count) << "Kernel records";
  std::sort(kernels.begin(), kernels.end(), [](const auto* left, const auto* right) {
    return left->_start_timestamp < right->_start_timestamp;
  });

  // 1. One ID for all kernels of an execution.
  std::vector<uint32_t> execution_ids;
  for (std::size_t execution = 0; execution < execution_count; ++execution) {
    const auto* first = kernels[execution * kernels_per_execution];
    for (std::size_t i = 0; i < kernels_per_execution; ++i) {
      const auto* kernel = kernels[(execution * kernels_per_execution) + i];
      EXPECT_EQ(kernel->_correlation_id, first->_correlation_id)
          << "Execution " << execution << ": kernel " << kernel->_name
          << " has another ID than kernel " << first->_name;
    }
    EXPECT_NE(first->_correlation_id, 0U)
        << "Execution " << execution << ": kernel " << first->_name << " has no correlation ID";
    execution_ids.push_back(first->_correlation_id);
  }

  // 2. The API records of an execution have the ID of its kernels.
  for (const auto& call : calls) {
    std::vector<const pti_view_record_api*> records;
    std::copy_if(api_records.begin(), api_records.end(), std::back_inserter(records),
                 [&](const auto* record) {
                   return record->_api_group == call.group && record->_api_id == call.api_id &&
                          record->_start_timestamp >= executions_start;
                 });
    std::sort(records.begin(), records.end(), [](const auto* left, const auto* right) {
      return left->_start_timestamp < right->_start_timestamp;
    });
    ASSERT_EQ(records.size(), execution_count) << call.name << " records";
    for (std::size_t execution = 0; execution < execution_count; ++execution) {
      // Checks the time-order match: the call of an execution starts before its first kernel.
      const auto* first_kernel = kernels[execution * kernels_per_execution];
      EXPECT_LE(records[execution]->_start_timestamp, first_kernel->_start_timestamp)
          << "Execution " << execution << ": the " << call.name
          << " record starts after the first kernel " << first_kernel->_name
          << ", so records and executions are not matched correctly";
      EXPECT_EQ(records[execution]->_correlation_id, execution_ids[execution])
          << "Execution " << execution << ": the " << call.name
          << " record has another ID than the kernels of the execution";
    }
  }

  // 3. Each execution has its own ID.
  const std::set<uint32_t> unique_ids(execution_ids.begin(), execution_ids.end());
  std::string ids;
  for (const auto id : execution_ids) {
    ids += (ids.empty() ? "" : ", ") + std::to_string(id);
  }
  EXPECT_EQ(unique_ids.size(), execution_count)
      << "Executions share a correlation ID; each execution should have its own. IDs by execution: "
      << ids;
}

#endif  // TEST_GRAPH_GRAPH_RECORD_VALIDATION_H_
