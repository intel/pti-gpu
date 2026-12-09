//==============================================================
// Copyright (C) Intel Corporation
//
// SPDX-License-Identifier: MIT
// =============================================================
#include "utils/circular_buffer.h"

#include <gtest/gtest.h>

#include <utility>

TEST(CircularBufferTest, KeepsNewestEntriesInInsertionOrderAcrossWraps) {
  pti::CircularBuffer<int, 3> buffer;
  EXPECT_TRUE(buffer.empty());
  for (int value = 1; value <= 8; ++value) buffer.push_back(value);
  ASSERT_EQ(buffer.size(), 3U);
  EXPECT_FALSE(buffer.empty());
  EXPECT_EQ(buffer[0], 6);
  EXPECT_EQ(buffer[1], 7);
  EXPECT_EQ(buffer.back(), 8);
  buffer.back() = 9;
  EXPECT_EQ(buffer[2], 9);
  EXPECT_EQ(std::as_const(buffer).back(), 9);
  buffer.clear();
  EXPECT_TRUE(buffer.empty());
  buffer.push_back(42);
  ASSERT_EQ(buffer.size(), 1U);
  EXPECT_EQ(buffer[0], 42);
}

// Asserts only in debug builds; release builds just run the statement.
TEST(CircularBufferDeathTest, OutOfBoundsAccessAssertsInDebug) {
  pti::CircularBuffer<int, 3> buffer;
  EXPECT_DEBUG_DEATH((void)buffer.back(), "");
  buffer.push_back(1);
  EXPECT_DEBUG_DEATH((void)buffer[1], "");
}
