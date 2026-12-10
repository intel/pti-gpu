#include "view_buffer.h"

#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
#include <future>
#include <memory>
#include <system_error>
#include <thread>
#include <vector>

#include "consumer_thread.h"
#include "pti/pti_view.h"
#include "utils/test_helpers.h"
#include "view_record_info.h"

namespace {

constexpr auto kNumOfMemRecordsInBuffer = 2;
constexpr auto kNumOfKernelRecordsInBuffer = 1;
constexpr auto kNumOfRecordsInBuffer = kNumOfMemRecordsInBuffer + kNumOfKernelRecordsInBuffer;
constexpr auto kSizeOfTestBuffer = kNumOfRecordsInBuffer * SizeOfLargestViewRecord();
constexpr auto kDefaultBufferFillValue = 0;
constexpr const auto* const kDefaultKernelName = "ReallyComplicated_KernelName_SomeOp";

std::size_t FillBuffer(pti::view::utilities::ViewBuffer& a_buffer) {
  std::size_t bytes_inserted = 0;
  auto number_of_memory_records_left = kNumOfMemRecordsInBuffer;
  auto number_of_kernel_records_left = kNumOfKernelRecordsInBuffer;
  auto keep_inserting = true;
  for (auto i = 0; i < kNumOfRecordsInBuffer && keep_inserting; i++) {
    using pti::test::utils::CreateRecord;
    if (number_of_memory_records_left) {
      EXPECT_EQ(keep_inserting, true);
      a_buffer.Insert(CreateRecord<pti_view_record_memory_copy_type>());
      // check if we can insert a kernel record after
      keep_inserting = !a_buffer.BufferFull<pti_view_record_kernel_type>();
      bytes_inserted += sizeof(pti_view_record_memory_copy_type);
      number_of_memory_records_left--;
    }
    if (number_of_kernel_records_left) {
      EXPECT_EQ(keep_inserting, true);
      auto record = CreateRecord<pti_view_record_kernel_type>();
      record._name = kDefaultKernelName;
      a_buffer.Insert(record);
      // check if we can insert a memory record after
      keep_inserting = !a_buffer.BufferFull<pti_view_record_memory_copy_type>();
      bytes_inserted += sizeof(pti_view_record_kernel_type);
      number_of_kernel_records_left--;
    }
  }
  return bytes_inserted;
}

std::error_code FutureError(std::future<void>& result) {
  try {
    result.get();
  } catch (const std::future_error& e) {
    return e.code();
  }
  return {};
}

}  // namespace

class ViewBufferFixtureTest : public ::testing::Test {
 protected:
  void SetUp() override {
    standard_buffer_.Refresh(underlying_buffer_.data(), underlying_buffer_.size());

    bytes_inserted_ = FillBuffer(standard_buffer_);
  }

  void TearDown() override {
    std::fill(underlying_buffer_.begin(), underlying_buffer_.end(), kDefaultBufferFillValue);
    bytes_inserted_ = 0;
  }
  std::vector<unsigned char> underlying_buffer_ =
      std::vector<unsigned char>(kSizeOfTestBuffer, kDefaultBufferFillValue);
  pti::view::utilities::ViewBuffer standard_buffer_ = {};
  std::size_t bytes_inserted_ = 0;
};

TEST_F(ViewBufferFixtureTest, MoveConstructor) {
  EXPECT_EQ(standard_buffer_.IsNull(), false);
  EXPECT_EQ(standard_buffer_.GetValidBytes(), bytes_inserted_);
  auto destination_buffer{std::move(standard_buffer_)};
  EXPECT_EQ(destination_buffer.IsNull(), false);
  EXPECT_EQ(destination_buffer.GetValidBytes(), bytes_inserted_);
}

TEST_F(ViewBufferFixtureTest, MoveAssignment) {
  EXPECT_EQ(standard_buffer_.IsNull(), false);
  EXPECT_EQ(standard_buffer_.GetValidBytes(), bytes_inserted_);
  EXPECT_EQ(standard_buffer_.GetBuffer(), underlying_buffer_.data());

  auto plain_buffer = std::vector<unsigned char>(kSizeOfTestBuffer);
  pti::view::utilities::ViewBuffer destination_buffer{plain_buffer.data(), plain_buffer.size(), 0};
  auto valid_bytes = FillBuffer(destination_buffer);
  EXPECT_EQ(destination_buffer.GetValidBytes(), valid_bytes);
  destination_buffer = std::move(standard_buffer_);

  EXPECT_EQ(destination_buffer.IsNull(), false);
  EXPECT_EQ(destination_buffer.GetValidBytes(), bytes_inserted_);
  EXPECT_EQ(destination_buffer.GetBuffer(), underlying_buffer_.data());
}

TEST_F(ViewBufferFixtureTest, QueuePush) {
  pti::view::utilities::ViewBufferQueue buf_queue;
  buf_queue.Push(std::move(standard_buffer_));
  EXPECT_EQ(buf_queue.Size(), static_cast<std::size_t>(1));
}

TEST_F(ViewBufferFixtureTest, QueuePop) {
  pti::view::utilities::ViewBufferQueue buf_queue;
  buf_queue.Push(std::move(standard_buffer_));
  EXPECT_EQ(buf_queue.Size(), static_cast<std::size_t>(1));
  auto consume_buffer = buf_queue.Pop();
  ASSERT_TRUE(consume_buffer.has_value());
  EXPECT_EQ(consume_buffer->IsNull(), false);
  EXPECT_EQ(consume_buffer->GetValidBytes(), bytes_inserted_);
  EXPECT_EQ(consume_buffer->GetBuffer(), underlying_buffer_.data());
}

TEST_F(ViewBufferFixtureTest, QueueMultithreadedPopPush) {
  pti::view::utilities::ViewBufferQueue buf_queue;

  std::thread pop_thread([this, &buf_queue] {
    auto consume_buffer = buf_queue.Pop();
    EXPECT_EQ(buf_queue.Size(), static_cast<std::size_t>(0));
    ASSERT_TRUE(consume_buffer.has_value());
    EXPECT_EQ(consume_buffer->IsNull(), false);
    EXPECT_EQ(consume_buffer->GetValidBytes(), bytes_inserted_);
    EXPECT_EQ(consume_buffer->GetBuffer(), underlying_buffer_.data());
  });

  buf_queue.Push(std::move(standard_buffer_));
  pop_thread.join();
  EXPECT_EQ(buf_queue.Size(), static_cast<std::size_t>(0));
}

TEST_F(ViewBufferFixtureTest, QueueMultithreadedPushPop) {
  constexpr std::size_t kBufferQueueSize = 3UL;
  pti::view::utilities::ViewBufferQueue buf_queue(kBufferQueueSize);

  std::thread push_thread([this, &buf_queue, kBufferQueueSize] {
    buf_queue.Push(pti::view::utilities::ViewBuffer{});
    buf_queue.Push(pti::view::utilities::ViewBuffer{});
    buf_queue.Push(pti::view::utilities::ViewBuffer{});
    buf_queue.Push(std::move(standard_buffer_));
    EXPECT_LE(buf_queue.Size(), kBufferQueueSize);
  });

  // Pop the first buffer
  auto consume_buffer = buf_queue.Pop();
  ASSERT_TRUE(consume_buffer.has_value());
  EXPECT_EQ(consume_buffer->IsNull(), true);
  EXPECT_EQ(consume_buffer->GetValidBytes(), static_cast<std::size_t>(0));
  EXPECT_EQ(consume_buffer->GetBuffer(), nullptr);
  consume_buffer = buf_queue.Pop();
  consume_buffer = buf_queue.Pop();

  // Pop the last buffer
  consume_buffer = buf_queue.Pop();
  push_thread.join();
  ASSERT_TRUE(consume_buffer.has_value());
  EXPECT_EQ(consume_buffer->IsNull(), false);
  EXPECT_EQ(consume_buffer->GetValidBytes(), bytes_inserted_);
  EXPECT_EQ(consume_buffer->GetBuffer(), underlying_buffer_.data());
  EXPECT_EQ(buf_queue.Size(), static_cast<std::size_t>(0));
}

TEST(ViewBufferQueueCloseTest, PopReturnsNothingOnceClosed) {
  pti::view::utilities::ViewBufferQueue buf_queue;
  buf_queue.Push(pti::view::utilities::ViewBuffer{});
  buf_queue.Close();
  // Queued elements are dropped once closed.
  EXPECT_FALSE(buf_queue.Pop().has_value());
}

TEST(ViewBufferQueueCloseTest, CloseWakesBlockedPop) {
  pti::view::utilities::ViewBufferQueue buf_queue;
  std::promise<void> waiting;
  auto popped = std::async(std::launch::async, [&buf_queue, &waiting] {
    waiting.set_value();
    return buf_queue.Pop().has_value();  // blocks: the queue is empty
  });
  waiting.get_future().wait();
  buf_queue.Close();
  EXPECT_FALSE(popped.get());
}

TEST(ViewBufferQueueCloseTest, CloseWakesPushBlockedOnFullQueue) {
  constexpr std::size_t kBufferQueueSize = 1UL;
  pti::view::utilities::ViewBufferQueue buf_queue(kBufferQueueSize);
  buf_queue.Push(pti::view::utilities::ViewBuffer{});
  std::promise<void> waiting;
  auto pushed = std::async(std::launch::async, [&buf_queue, &waiting] {
    waiting.set_value();
    buf_queue.Push(pti::view::utilities::ViewBuffer{});  // blocks: the queue is full
  });
  waiting.get_future().wait();
  buf_queue.Close();
  pushed.get();
  EXPECT_EQ(buf_queue.Size(), static_cast<std::size_t>(1));
}

TEST(BufferConsumerTest, RunsDeliveriesUntilDestroyed) {
  std::atomic<int> ran = 0;
  {
    pti::view::BufferConsumer consumer;
    consumer.PushAndForget([&ran] { ++ran; });
    consumer.Push([&ran] { ++ran; }).wait();
  }
  EXPECT_EQ(ran, 2);
}

TEST(BufferConsumerTest, PushAfterStopIsDropped) {
  pti::view::BufferConsumer consumer;
  consumer.Stop();
  auto delivered = consumer.Push([] {});
  ASSERT_EQ(delivered.wait_for(std::chrono::seconds(0)), std::future_status::ready);
  EXPECT_EQ(FutureError(delivered), std::make_error_code(std::future_errc::broken_promise));
}

TEST(BufferConsumerTest, DestroyWaitsForActiveDeliveryAndDropsQueued) {
  std::promise<void> started;
  auto started_future = started.get_future();
  std::promise<void> release;
  auto release_future = release.get_future();
  std::atomic<bool> active_done = false;
  std::atomic<bool> queued_ran = false;

  auto consumer = std::make_unique<pti::view::BufferConsumer>();
  consumer->PushAndForget([&started, &release_future, &active_done] {
    started.set_value();
    release_future.wait();
    active_done = true;
  });
  auto queued = consumer->Push([&queued_ran] { queued_ran = true; });
  started_future.wait();

  // Stop here so the queued delivery is always dropped, whatever the timing.
  consumer->Stop();
  auto destroyed = std::async(std::launch::async, [&consumer] { consumer.reset(); });
  // Destruction blocks while a delivery is still running.
  EXPECT_EQ(destroyed.wait_for(std::chrono::milliseconds(5)), std::future_status::timeout);

  release.set_value();
  destroyed.get();
  EXPECT_TRUE(active_done);
  EXPECT_FALSE(queued_ran);
  EXPECT_EQ(FutureError(queued), std::make_error_code(std::future_errc::broken_promise));
}

TEST(GuardedUnorderedMapTest, ForEach) {
  using pti::view::utilities::GuardedUnorderedMap;
  GuardedUnorderedMap<int, std::string> table = {};
  table[100] = "hello";
  table[101] = ",";
  table[102] = "world";
  table.ForEach([&](const auto& key, auto& value) {
    switch (key) {
      case 100:
        value = "world";
        break;
      case 101:
        value = ",";
        break;
      case 102:
        value = "hello";
        break;
      default:
        FAIL();
        break;
    }
  });

  EXPECT_EQ(table[100], "world");
  ASSERT_EQ(table[101], ",");
  ASSERT_EQ(table[102], "hello");
}
