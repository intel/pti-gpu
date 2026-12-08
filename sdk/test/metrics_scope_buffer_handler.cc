//==============================================================
// Copyright © Intel Corporation
// SPDX-License-Identifier: MIT
// =============================================================
// Unit tests for PtiMetricsScopeBufferHandler.
// White-box tests against the templated handler via MockBuffer.
// No SYCL, no GPU, no PTI runtime needed.
//==============================================================

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <future>
#include <iostream>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <thread>
#include <vector>

#include "metrics/pti_metrics_scope_buffer.h"
#include "metrics/pti_metrics_scope_buffer_handler.h"
#include "metrics/pti_metrics_scope_helper.h"
#include "pti/pti.h"

// Mock buffer for testing without real GPU resources
struct MockBuffer {
  size_t capacity;
  pti_device_handle_t device_handle;
  size_t record_count = 0;

  MockBuffer(size_t cap, pti_device_handle_t dev) : capacity(cap), device_handle(dev) {}

  MockBuffer(const MockBuffer&) = delete;
  MockBuffer& operator=(const MockBuffer&) = delete;

  void* GetHandle() const { return const_cast<MockBuffer*>(this); }
  size_t GetCapacity() const { return capacity; }
  pti_device_handle_t GetDeviceHandle() const { return device_handle; }
  size_t GetRecordCount() const { return record_count; }

  void Reset(size_t cap) {
    capacity = cap;
    record_count = 0;
  }
  void AddMockRecord() { record_count++; }
};

/**
 * @brief Test fixture for BufferHandler Tests
 */
class BufferHandlerTest : public ::testing::Test {
 protected:
  void SetUp() override {
    buffer_manager_ = std::make_unique<PtiMetricsScopeBufferHandler<MockBuffer>>();
    device1_ = reinterpret_cast<pti_device_handle_t>(0x1000);
    device2_ = reinterpret_cast<pti_device_handle_t>(0x2000);
    device3_ = reinterpret_cast<pti_device_handle_t>(0x3000);
  }

  void TearDown() override { buffer_manager_.reset(); }

  std::unique_ptr<PtiMetricsScopeBufferHandler<MockBuffer>> buffer_manager_;
  pti_device_handle_t device1_;
  pti_device_handle_t device2_;
  pti_device_handle_t device3_;
};

TEST_F(BufferHandlerTest, RegisterDevice_SingleDevice) {
  buffer_manager_->RegisterDevice(device1_);

  pti_result result = buffer_manager_->CreateBuffer(1024, device1_);
  EXPECT_EQ(result, PTI_SUCCESS);

  auto* buffer = buffer_manager_->GetDeviceBuffer(device1_);
  EXPECT_NE(buffer, nullptr);
  EXPECT_EQ(buffer->GetDeviceHandle(), device1_);
}

TEST_F(BufferHandlerTest, RegisterDevice_MultipleDevices) {
  buffer_manager_->RegisterDevice(device1_);
  buffer_manager_->RegisterDevice(device2_);
  buffer_manager_->RegisterDevice(device3_);

  EXPECT_EQ(buffer_manager_->CreateBuffer(1024, device1_), PTI_SUCCESS);
  EXPECT_EQ(buffer_manager_->CreateBuffer(2048, device2_), PTI_SUCCESS);
  EXPECT_EQ(buffer_manager_->CreateBuffer(4096, device3_), PTI_SUCCESS);

  EXPECT_NE(buffer_manager_->GetDeviceBuffer(device1_), nullptr);
  EXPECT_NE(buffer_manager_->GetDeviceBuffer(device2_), nullptr);
  EXPECT_NE(buffer_manager_->GetDeviceBuffer(device3_), nullptr);
}

TEST_F(BufferHandlerTest, DuplicateDeviceRegistration) {
  buffer_manager_->RegisterDevice(device1_);
  buffer_manager_->RegisterDevice(device1_);
  buffer_manager_->RegisterDevice(device1_);

  EXPECT_EQ(PTI_SUCCESS, buffer_manager_->CreateBuffer(1024, device1_));
  buffer_manager_->GetDeviceBuffer(device1_)->AddMockRecord();

  EXPECT_EQ(1, buffer_manager_->GetBufferCount());

  int visible_count = 0;
  for (size_t i = 0; i < 10; i++) {
    if (buffer_manager_->GetBuffer(i) != nullptr) {
      visible_count++;
    }
  }

  EXPECT_EQ(1, visible_count) << "Duplicate registration caused buffer to appear " << visible_count
                              << " times!";
}

TEST_F(BufferHandlerTest, CreateBuffer_UnregisteredDevice) {
  // No RegisterDevice() call before CreateBuffer - REJECT
  EXPECT_EQ(buffer_manager_->CreateBuffer(1024, device1_), PTI_ERROR_BAD_ARGUMENT);

  // No buffer should have been created
  EXPECT_EQ(buffer_manager_->GetDeviceBuffer(device1_), nullptr);
  EXPECT_EQ(buffer_manager_->GetBufferCount(), 0);
  EXPECT_EQ(buffer_manager_->GetBuffer(0), nullptr);

  // After registering, CreateBuffer succeeds
  buffer_manager_->RegisterDevice(device1_);
  EXPECT_EQ(buffer_manager_->CreateBuffer(1024, device1_), PTI_SUCCESS);
  EXPECT_NE(buffer_manager_->GetDeviceBuffer(device1_), nullptr);
}

TEST_F(BufferHandlerTest, CreateBuffer_Success) {
  buffer_manager_->RegisterDevice(device1_);

  pti_result result = buffer_manager_->CreateBuffer(1024, device1_);
  EXPECT_EQ(result, PTI_SUCCESS);

  auto* buffer = buffer_manager_->GetDeviceBuffer(device1_);
  ASSERT_NE(buffer, nullptr);
  EXPECT_EQ(buffer->GetCapacity(), 1024);
}

TEST_F(BufferHandlerTest, GetBufferCount_EmptyManager) {
  EXPECT_EQ(buffer_manager_->GetBufferCount(), 0);
}

TEST_F(BufferHandlerTest, GetBufferCount_IncludesEmptyBuffers) {
  buffer_manager_->RegisterDevice(device1_);
  buffer_manager_->RegisterDevice(device2_);

  buffer_manager_->CreateBuffer(1024, device1_);
  buffer_manager_->CreateBuffer(1024, device2_);

  EXPECT_EQ(buffer_manager_->GetBufferCount(), 2);
}

TEST_F(BufferHandlerTest, GetBuffer_InvalidIndex_ReturnsNull) {
  buffer_manager_->RegisterDevice(device1_);
  buffer_manager_->CreateBuffer(1024, device1_);
  buffer_manager_->GetDeviceBuffer(device1_)->AddMockRecord();

  // Only 1 buffer exists
  EXPECT_NE(buffer_manager_->GetBuffer(0), nullptr);
  EXPECT_EQ(buffer_manager_->GetBuffer(1), nullptr);
  EXPECT_EQ(buffer_manager_->GetBuffer(999), nullptr);
}

TEST_F(BufferHandlerTest, GetBuffer_ByGlobalIndex) {
  buffer_manager_->RegisterDevice(device1_);
  buffer_manager_->RegisterDevice(device2_);

  buffer_manager_->CreateBuffer(1024, device1_);
  buffer_manager_->CreateBuffer(2048, device2_);

  buffer_manager_->GetDeviceBuffer(device1_)->AddMockRecord();
  buffer_manager_->GetDeviceBuffer(device2_)->AddMockRecord();

  auto* buffer0 = buffer_manager_->GetBuffer(0);
  auto* buffer1 = buffer_manager_->GetBuffer(1);

  ASSERT_NE(buffer0, nullptr);
  ASSERT_NE(buffer1, nullptr);
  EXPECT_EQ(buffer0->GetDeviceHandle(), device1_);
  EXPECT_EQ(buffer1->GetDeviceHandle(), device2_);
}

TEST_F(BufferHandlerTest, GetBuffer_IncludesEmptyBufferSkipsDeviceWithoutOne) {
  buffer_manager_->RegisterDevice(device1_);
  buffer_manager_->RegisterDevice(device2_);
  buffer_manager_->RegisterDevice(device3_);

  // device2 has an empty buffer; device3 has none at all
  buffer_manager_->CreateBuffer(1024, device1_);
  buffer_manager_->CreateBuffer(1024, device2_);
  buffer_manager_->GetDeviceBuffer(device1_)->AddMockRecord();

  EXPECT_EQ(buffer_manager_->GetBufferCount(), 2);
  auto* buffer_at_1 = buffer_manager_->GetBuffer(1);
  ASSERT_NE(buffer_at_1, nullptr);
  EXPECT_EQ(buffer_at_1->GetDeviceHandle(), device2_);
  EXPECT_EQ(buffer_manager_->GetBuffer(2), nullptr);
}

TEST_F(BufferHandlerTest, FindBufferByHandle_FindsDeviceBuffer) {
  buffer_manager_->RegisterDevice(device1_);
  buffer_manager_->CreateBuffer(1024, device1_);

  auto* buffer = buffer_manager_->GetDeviceBuffer(device1_);

  EXPECT_EQ(buffer_manager_->FindBufferByHandle(buffer->GetHandle()), buffer);
}

TEST_F(BufferHandlerTest, FindBufferByHandle_UnknownHandleReturnsNull) {
  buffer_manager_->RegisterDevice(device1_);
  buffer_manager_->CreateBuffer(1024, device1_);
  int not_a_buffer = 0;

  EXPECT_EQ(buffer_manager_->FindBufferByHandle(&not_a_buffer), nullptr);
}

TEST_F(BufferHandlerTest, Multithread_ConcurrentRegisterDevice) {
  // Concurrent device registration from multiple threads must not corrupt the map

  constexpr int kNumThreads = 4;
  std::vector<std::thread> threads;
  std::atomic<int> ready_count{0};
  std::atomic<bool> start_flag{false};

  std::vector<pti_device_handle_t> devices;
  for (int i = 0; i < kNumThreads; ++i) {
    devices.push_back(reinterpret_cast<pti_device_handle_t>(0x1000 + i * 0x1000));
  }

  for (int i = 0; i < kNumThreads; ++i) {
    threads.emplace_back([this, &ready_count, &start_flag, device = devices[i]]() {
      ready_count++;
      while (!start_flag.load()) {
        std::this_thread::yield();
      }
      buffer_manager_->RegisterDevice(device);
    });
  }

  while (ready_count.load() < kNumThreads) {
    std::this_thread::yield();
  }
  start_flag.store(true);

  for (auto& t : threads) {
    t.join();
  }

  for (const auto& device : devices) {
    EXPECT_EQ(buffer_manager_->CreateBuffer(1024, device), PTI_SUCCESS);
    EXPECT_NE(buffer_manager_->GetDeviceBuffer(device), nullptr);
  }
}

TEST_F(BufferHandlerTest, Multithread_ConcurrentCreateBufferDifferentDevices) {
  constexpr int kNumThreads = 3;
  constexpr int kRecordsPerThread = 10;

  buffer_manager_->RegisterDevice(device1_);
  buffer_manager_->RegisterDevice(device2_);
  buffer_manager_->RegisterDevice(device3_);

  const std::array devices{device1_, device2_, device3_};
  std::vector<std::thread> threads;
  std::atomic<bool> start_flag{false};
  std::atomic<int> ready_count{0};

  // Each thread works with its own device
  for (int i = 0; i < kNumThreads; ++i) {
    threads.emplace_back([this, &start_flag, &ready_count, device = devices[i]]() {
      ready_count++;
      while (!start_flag.load()) {
        std::this_thread::yield();
      }

      for (int j = 0; j < kRecordsPerThread; ++j) {
        buffer_manager_->CreateBuffer(1024, device);
        auto* buffer = buffer_manager_->GetDeviceBuffer(device);
        if (buffer) {
          buffer->AddMockRecord();
        }
      }
    });
  }

  while (ready_count.load() < kNumThreads) {
    std::this_thread::yield();
  }
  start_flag.store(true);

  for (auto& t : threads) {
    t.join();
  }

  EXPECT_EQ(buffer_manager_->GetBufferCount(), static_cast<size_t>(kNumThreads));
  for (auto device : devices) {
    EXPECT_EQ(buffer_manager_->GetDeviceBuffer(device)->GetRecordCount(),
              static_cast<size_t>(kRecordsPerThread));
  }
}

TEST_F(BufferHandlerTest, Multithread_ReadersAndWriters_DataIntegrity) {
  // Concurrent readers (GetBuffer, GetBufferCount) and a writer (CreateBuffer)
  // must not crash or see corrupted data

  buffer_manager_->RegisterDevice(device1_);
  buffer_manager_->RegisterDevice(device2_);

  std::atomic<bool> stop_flag{false};
  std::atomic<int> reader_iterations{0};
  std::atomic<int> writer_iterations{0};

  std::thread writer([this, &stop_flag, &writer_iterations]() {
    uint64_t iteration = 0;
    while (!stop_flag.load()) {
      auto device = (iteration % 2 == 0) ? device1_ : device2_;
      buffer_manager_->CreateBuffer(1024, device);
      iteration++;
      writer_iterations++;
      std::this_thread::sleep_for(std::chrono::microseconds(100));
    }
  });

  std::vector<std::thread> readers;
  for (int i = 0; i < 3; ++i) {
    readers.emplace_back([this, &stop_flag, &reader_iterations]() {
      while (!stop_flag.load()) {
        size_t count = buffer_manager_->GetBufferCount();
        for (size_t idx = 0; idx < count; ++idx) {
          auto* buffer = buffer_manager_->GetBuffer(idx);
          if (buffer) {
            volatile void* ptr = buffer->GetHandle();
            (void)ptr;
          }
        }
        buffer_manager_->FindBufferByHandle(nullptr);
        reader_iterations++;
        std::this_thread::yield();
      }
    });
  }

  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  stop_flag.store(true);

  writer.join();
  for (auto& r : readers) {
    r.join();
  }

  EXPECT_GT(reader_iterations.load(), 0);
  EXPECT_GT(writer_iterations.load(), 0);
  EXPECT_NE(buffer_manager_->GetDeviceBuffer(device1_), nullptr);
  EXPECT_NE(buffer_manager_->GetDeviceBuffer(device2_), nullptr);
}

TEST_F(BufferHandlerTest, Multithread_RegisterFromDifferentThreads_IndexOrderSortedByHandle) {
  // GetBuffer() indices follow device handle order regardless of which thread registered first

  constexpr int kNumThreads = 3;
  const std::array devices{device1_, device2_, device3_};

  std::atomic<bool> start_flag{false};
  std::atomic<int> ready_count{0};
  std::vector<std::thread> threads;

  // Artificial delays force reverse registration order
  for (int i = 0; i < kNumThreads; ++i) {
    threads.emplace_back([this, &start_flag, &ready_count, device = devices[i], thread_id = i]() {
      std::this_thread::sleep_for(std::chrono::microseconds((kNumThreads - 1 - thread_id) * 200));

      ready_count++;
      while (!start_flag.load()) {
        std::this_thread::yield();
      }

      buffer_manager_->RegisterDevice(device);
      buffer_manager_->CreateBuffer(1024, device);
      buffer_manager_->GetDeviceBuffer(device)->AddMockRecord();
    });
  }

  while (ready_count.load() < kNumThreads) {
    std::this_thread::yield();
  }
  start_flag.store(true);

  for (auto& t : threads) {
    t.join();
  }

  ASSERT_EQ(buffer_manager_->GetBufferCount(), 3);
  for (size_t i = 0; i < devices.size(); ++i) {
    auto* buffer = buffer_manager_->GetBuffer(i);
    ASSERT_NE(buffer, nullptr);
    EXPECT_EQ(buffer->GetDeviceHandle(), devices[i]);
  }
}

// ============================================================================
// PTI-397: per-device ring
// ============================================================================

TEST_F(BufferHandlerTest, OneBufferPerDeviceAcrossThreads) {
  buffer_manager_->RegisterDevice(device1_);
  ASSERT_EQ(PTI_SUCCESS, buffer_manager_->CreateBuffer(1024, device1_));
  MockBuffer* main_thread_buffer = buffer_manager_->GetDeviceBuffer(device1_);
  ASSERT_NE(main_thread_buffer, nullptr);

  constexpr int kNumThreads = 8;
  std::atomic<int> same_buffer{0};
  std::vector<std::thread> threads;
  for (int i = 0; i < kNumThreads; ++i) {
    threads.emplace_back([this, main_thread_buffer, &same_buffer]() {
      if (buffer_manager_->CreateBuffer(1024, device1_) == PTI_SUCCESS &&
          buffer_manager_->GetDeviceBuffer(device1_) == main_thread_buffer) {
        same_buffer++;
      }
    });
  }
  for (auto& t : threads) {
    t.join();
  }
  main_thread_buffer->AddMockRecord();

  EXPECT_EQ(same_buffer.load(), kNumThreads);
  EXPECT_EQ(buffer_manager_->GetBufferCount(), 1u);
}

TEST_F(BufferHandlerTest, CreateBufferKeepsExistingRing) {
  buffer_manager_->RegisterDevice(device1_);
  ASSERT_EQ(PTI_SUCCESS, buffer_manager_->CreateBuffer(1024, device1_));
  MockBuffer* buffer = buffer_manager_->GetDeviceBuffer(device1_);
  buffer->AddMockRecord();

  EXPECT_EQ(PTI_SUCCESS, buffer_manager_->CreateBuffer(1024, device1_));

  EXPECT_EQ(buffer_manager_->GetDeviceBuffer(device1_), buffer);
  EXPECT_EQ(buffer->GetRecordCount(), 1u);
}

namespace {

constexpr size_t kTestRawSize = 100;
// The deque entry is charged too
constexpr size_t kTestRecordCost =
    kTestRawSize + sizeof(KernelMetricData) + sizeof(std::unique_ptr<KernelMetricData>);

std::unique_ptr<KernelMetricData> MakeRecord(uint64_t kernel_id, size_t raw_size = kTestRawSize,
                                             const char* name = nullptr) {
  auto data = std::make_unique<KernelMetricData>();
  data->kernel_id = kernel_id;
  data->kernel_name = name;
  data->data_size = raw_size;
  data->raw_data = std::make_unique<uint8_t[]>(raw_size);
  return data;
}

}  // namespace

TEST(ScopeBufferRingTest, EvictsOldestWhenFull) {
  PtiMetricsScopeBuffer buffer(3 * kTestRecordCost, nullptr);

  for (uint64_t id = 0; id < 5; ++id) {
    EXPECT_TRUE(buffer.AddKernelRecord(MakeRecord(id)));
  }

  ASSERT_EQ(buffer.GetRecordCount(), 3u);
  EXPECT_EQ(buffer.GetRecord(0)->kernel_id, 2u);
  EXPECT_EQ(buffer.GetRecord(1)->kernel_id, 3u);
  EXPECT_EQ(buffer.GetRecord(2)->kernel_id, 4u);
  EXPECT_EQ(buffer.GetLostCount(), 2u);
  EXPECT_EQ(buffer.GetUsedSize(), 3 * kTestRecordCost);
}

TEST(ScopeBufferRingTest, UsedSizeExcludesKernelName) {
  PtiMetricsScopeBuffer buffer(4096, nullptr);

  ASSERT_TRUE(buffer.AddKernelRecord(
      MakeRecord(0, kTestRawSize, "a_kernel_name_longer_than_the_small_string_buffer")));

  EXPECT_EQ(buffer.GetUsedSize(), kTestRecordCost);
}

TEST(ScopeBufferRingTest, CapacityBelowOneRecordIsRaisedToOneRecord) {
  PtiMetricsScopeBuffer buffer(kTestRecordCost / 2, nullptr);

  EXPECT_TRUE(buffer.AddKernelRecord(MakeRecord(0)));

  ASSERT_EQ(buffer.GetRecordCount(), 1u);
  EXPECT_EQ(buffer.GetLostCount(), 0u);
}

TEST(ScopeBufferRingTest, RecordLargerThanCapacityReplacesStoredRecords) {
  PtiMetricsScopeBuffer buffer(2 * kTestRecordCost, nullptr);
  ASSERT_TRUE(buffer.AddKernelRecord(MakeRecord(0)));

  EXPECT_TRUE(buffer.AddKernelRecord(MakeRecord(1, 2 * kTestRecordCost)));

  ASSERT_EQ(buffer.GetRecordCount(), 1u);
  EXPECT_EQ(buffer.GetRecord(0)->kernel_id, 1u);
  EXPECT_EQ(buffer.GetLostCount(), 1u);
}

TEST(ScopeBufferRingTest, ResetDiscardsRecordsAndLostCount) {
  PtiMetricsScopeBuffer buffer(3 * kTestRecordCost, nullptr);
  for (uint64_t id = 0; id < 5; ++id) {
    ASSERT_TRUE(buffer.AddKernelRecord(MakeRecord(id)));
  }

  buffer.Reset(3 * kTestRecordCost);

  EXPECT_EQ(buffer.GetRecordCount(), 0u);
  EXPECT_EQ(buffer.GetLostCount(), 0u);
  EXPECT_EQ(buffer.GetUsedSize(), 0u);
}

TEST(ScopeBufferRingTest, ResetAppliesNewCapacity) {
  PtiMetricsScopeBuffer buffer(3 * kTestRecordCost, nullptr);

  buffer.Reset(kTestRecordCost);
  ASSERT_TRUE(buffer.AddKernelRecord(MakeRecord(0)));
  ASSERT_TRUE(buffer.AddKernelRecord(MakeRecord(1)));

  ASSERT_EQ(buffer.GetRecordCount(), 1u);
  EXPECT_EQ(buffer.GetRecord(0)->kernel_id, 1u);
}

TEST(ScopeBufferRingTest, NewRecordsAreUncalculated) {
  PtiMetricsScopeBuffer buffer(3 * kTestRecordCost, nullptr);

  ASSERT_TRUE(buffer.AddKernelRecord(MakeRecord(0)));

  EXPECT_TRUE(buffer.HasUncalculatedRecords());
}

TEST(ScopeBufferRingTest, EmptyBufferHasNoUncalculatedRecords) {
  PtiMetricsScopeBuffer buffer(3 * kTestRecordCost, nullptr);

  EXPECT_FALSE(buffer.HasUncalculatedRecords());
}

TEST(ScopeBufferRingTest, MarkCalculatedClearsUncalculatedRecords) {
  PtiMetricsScopeBuffer buffer(3 * kTestRecordCost, nullptr);
  ASSERT_TRUE(buffer.AddKernelRecord(MakeRecord(0)));

  buffer.MarkCalculated(buffer.GetRecordCount());

  EXPECT_FALSE(buffer.HasUncalculatedRecords());
}

TEST(ScopeBufferRingTest, RecordsAfterResetAreUncalculatedAgain) {
  PtiMetricsScopeBuffer buffer(3 * kTestRecordCost, nullptr);
  ASSERT_TRUE(buffer.AddKernelRecord(MakeRecord(0)));
  buffer.MarkCalculated(buffer.GetRecordCount());

  buffer.Reset(3 * kTestRecordCost);
  ASSERT_TRUE(buffer.AddKernelRecord(MakeRecord(1)));

  EXPECT_TRUE(buffer.HasUncalculatedRecords());
}

TEST(ScopeBufferRingTest, PartialCalculationLeavesRecordsUncalculated) {
  PtiMetricsScopeBuffer buffer(3 * kTestRecordCost, nullptr);
  for (uint64_t id = 0; id < 3; ++id) {
    ASSERT_TRUE(buffer.AddKernelRecord(MakeRecord(id)));
  }

  buffer.MarkCalculated(1);

  EXPECT_TRUE(buffer.HasUncalculatedRecords());
}

TEST(ScopeBufferRingTest, ResetGivesNewHandle) {
  PtiMetricsScopeBuffer buffer(3 * kTestRecordCost, nullptr);
  void* first_collection_handle = buffer.GetHandle();

  buffer.Reset(3 * kTestRecordCost);

  EXPECT_NE(buffer.GetHandle(), first_collection_handle);
}

TEST(ScopeBufferHandlerRingTest, HandleFromPreviousCollectionNotFound) {
  PtiMetricsScopeBufferHandler<PtiMetricsScopeBuffer> handler;
  auto device = reinterpret_cast<pti_device_handle_t>(0x1000);
  handler.RegisterDevice(device);
  ASSERT_EQ(PTI_SUCCESS, handler.CreateBuffer(3 * kTestRecordCost, device));
  void* first_collection_handle = handler.GetDeviceBuffer(device)->GetHandle();

  handler.StartNewCollection(3 * kTestRecordCost);

  EXPECT_EQ(handler.FindBufferByHandle(first_collection_handle), nullptr);
  EXPECT_NE(handler.FindBufferByHandle(handler.GetDeviceBuffer(device)->GetHandle()), nullptr);
}

TEST_F(BufferHandlerTest, StartNewCollectionResetsEveryBuffer) {
  buffer_manager_->RegisterDevice(device1_);
  buffer_manager_->RegisterDevice(device2_);
  buffer_manager_->CreateBuffer(1024, device1_);
  buffer_manager_->CreateBuffer(1024, device2_);
  buffer_manager_->GetDeviceBuffer(device1_)->AddMockRecord();
  buffer_manager_->GetDeviceBuffer(device2_)->AddMockRecord();

  buffer_manager_->StartNewCollection(4096);

  EXPECT_EQ(buffer_manager_->GetDeviceBuffer(device1_)->GetRecordCount(), 0u);
  EXPECT_EQ(buffer_manager_->GetDeviceBuffer(device2_)->GetRecordCount(), 0u);
  EXPECT_EQ(buffer_manager_->GetDeviceBuffer(device1_)->GetCapacity(), 4096u);
  EXPECT_EQ(buffer_manager_->GetDeviceBuffer(device2_)->GetCapacity(), 4096u);
}

// Handle-level locking. Fake devices make every handler return right after taking its lock:
// EXIT and Collect find no profiler, and ENTER fails lazy creation on the null group name
// without calling Level Zero.
class ScopeDeviceLockTest : public ::testing::Test {
 protected:
  static constexpr auto kBlockedWindow = std::chrono::milliseconds(200);
  static constexpr auto kFinishTimeout = std::chrono::seconds(10);

  void SetUp() override {
    handle_ = std::make_unique<_pti_scope_collection_handle_t>();
    device_a_ = reinterpret_cast<pti_device_handle_t>(0x1000);
    device_b_ = reinterpret_cast<pti_device_handle_t>(0x2000);
    device_c_ = reinterpret_cast<pti_device_handle_t>(0x3000);
    const std::array devices{device_a_, device_b_};
    InitDeviceSlots(handle_.get(),
                    std::vector<pti_device_handle_t>(devices.begin(), devices.end()));
    handle_->buffer_manager_ =
        std::make_unique<PtiMetricsScopeBufferHandler<PtiMetricsScopeBuffer>>();
    handle_->configured_buffer_size_ = kMinCollectionBufferSize;
    handle_->auto_detect_mode_ = true;
    handle_->is_configured_ = true;
  }

  std::shared_mutex& DeviceLock(pti_device_handle_t device) {
    return handle_->device_locks_.at(device).mutex_;
  }

  void Enter(pti_device_handle_t device) {
    pti_callback_gpu_op_data data{};
    data._phase = PTI_CB_PHASE_API_ENTER;
    HandleAppendEnter(handle_.get(), &data, nullptr, GpuOperationContext{}, device);
  }

  void Exit(pti_device_handle_t device) {
    pti_callback_gpu_op_data data{};
    data._phase = PTI_CB_PHASE_API_EXIT;
    HandleAppendExit(handle_.get(), &data, nullptr, GpuOperationContext{}, device);
  }

  void Collect(pti_device_handle_t device) {
    CollectQueryDataForKernel(handle_.get(), 1, "kernel", nullptr, device);
  }

  // Returns once the worker is running, so the blocked window measures the handler only.
  static std::future<void> Launch(std::function<void()> fn) {
    std::promise<void> started;
    std::future<void> started_future = started.get_future();
    std::future<void> done = std::async(
        std::launch::async, [fn = std::move(fn), started = std::move(started)]() mutable {
          started.set_value();
          fn();
        });
    started_future.wait();
    return done;
  }

  static void ExpectBlocked(const char* what, std::future<void>& done) {
    EXPECT_EQ(done.wait_for(kBlockedWindow), std::future_status::timeout)
        << what << " did not wait";
  }

  static void ExpectFinishes(const char* what, std::future<void>& done) {
    EXPECT_EQ(done.wait_for(kFinishTimeout), std::future_status::ready)
        << what << " did not finish";
  }

  void ExpectSlotCounts(const char* what, size_t expected) {
    EXPECT_EQ(handle_->device_locks_.size(), expected) << what;
    EXPECT_EQ(handle_->query_profilers_.size(), expected) << what;
    EXPECT_EQ(handle_->metrics_group_handles_.size(), expected) << what;
    EXPECT_EQ(handle_->failed_devices_.size(), expected) << what;
  }

  std::unique_ptr<_pti_scope_collection_handle_t> handle_;
  pti_device_handle_t device_a_;
  pti_device_handle_t device_b_;
  pti_device_handle_t device_c_;
};

// In each step the pending calls are declared before the lock, so the lock is released before
// their futures wait for the workers, even when a check fails.
TEST_F(ScopeDeviceLockTest, CallbacksTakeOnlyTheirOwnDeviceLock) {
  {
    std::vector<std::future<void>> pending;
    std::shared_lock<std::shared_mutex> held(DeviceLock(device_a_));
    pending.push_back(Launch([this] { Exit(device_a_); }));
    ExpectFinishes("EXIT on A with A held shared", pending.back());
    pending.push_back(Launch([this] { Collect(device_a_); }));
    ExpectFinishes("Collect on A with A held shared", pending.back());
    pending.push_back(Launch([this] { Enter(device_a_); }));
    ExpectBlocked("lazy-creating ENTER on A with A held shared", pending.back());
    held.unlock();
    ExpectFinishes("lazy-creating ENTER on A after release", pending.back());
  }
  {
    // The failed lazy creation above marked A failed, so ENTER on A never creates a profiler.
    ASSERT_TRUE(handle_->failed_devices_.at(device_a_));
    std::vector<std::future<void>> pending;
    std::shared_lock<std::shared_mutex> held(DeviceLock(device_a_));
    pending.push_back(Launch([this] { Enter(device_a_); }));
    ExpectFinishes("ENTER on failed A with A held shared", pending.back());
  }
  {
    std::vector<std::future<void>> pending;
    std::unique_lock<std::shared_mutex> held(DeviceLock(device_a_));
    pending.push_back(Launch([this] { Enter(device_b_); }));
    ExpectFinishes("ENTER on B with A held exclusive", pending.back());
    pending.push_back(Launch([this] { Exit(device_b_); }));
    ExpectFinishes("EXIT on B with A held exclusive", pending.back());
    pending.push_back(Launch([this] { Collect(device_b_); }));
    ExpectFinishes("Collect on B with A held exclusive", pending.back());
    pending.push_back(Launch([this] { Exit(device_a_); }));
    ExpectBlocked("EXIT on A with A held exclusive", pending.back());
    pending.push_back(Launch([this] { Collect(device_a_); }));
    ExpectBlocked("Collect on A with A held exclusive", pending.back());
    held.unlock();
    ExpectFinishes("EXIT on A after release", pending[3]);
    ExpectFinishes("Collect on A after release", pending[4]);
  }
  {
    // Lets ENTER reach lazy creation, which reads handle-level state.
    handle_->failed_devices_.at(device_a_) = false;
    std::vector<std::future<void>> pending;
    std::unique_lock<std::mutex> held(handle_->handle_mutex_);
    pending.push_back(Launch([this] { Enter(device_a_); }));
    ExpectFinishes("ENTER with the handle mutex held", pending.back());
    pending.push_back(Launch([this] { Exit(device_a_); }));
    ExpectFinishes("EXIT with the handle mutex held", pending.back());
    pending.push_back(Launch([this] { Collect(device_a_); }));
    ExpectFinishes("Collect with the handle mutex held", pending.back());
  }
  {
    std::vector<std::future<void>> pending;
    std::unique_lock<std::mutex> handle_lock(handle_->handle_mutex_);
    auto all_locks = LockAllDevices(handle_.get());
    pending.push_back(Launch([this] { Exit(device_a_); }));
    ExpectBlocked("EXIT on A with every device locked", pending.back());
    pending.push_back(Launch([this] { Exit(device_b_); }));
    ExpectBlocked("EXIT on B with every device locked", pending.back());
    all_locks.clear();
    ExpectFinishes("EXIT on A after release", pending[0]);
    ExpectFinishes("EXIT on B after release", pending[1]);
  }
}

TEST_F(ScopeDeviceLockTest, LazyCreationFollowsFailedFlagAndRequestedDevices) {
  EXPECT_TRUE(ShouldLazyCreateProfiler(handle_.get(), device_a_)) << "fresh slot, auto mode";
  handle_->failed_devices_.at(device_a_) = true;
  EXPECT_FALSE(ShouldLazyCreateProfiler(handle_.get(), device_a_)) << "failed slot";
  handle_->failed_devices_.at(device_a_) = false;

  handle_->auto_detect_mode_ = false;
  handle_->requested_devices_ = {device_b_};
  EXPECT_TRUE(ShouldLazyCreateProfiler(handle_.get(), device_b_)) << "requested, explicit mode";
  EXPECT_FALSE(ShouldLazyCreateProfiler(handle_.get(), device_a_)) << "unrequested, explicit mode";
}

TEST_F(ScopeDeviceLockTest, StoresOnOneDeviceAreSerializedAndKeepEveryRecord) {
  constexpr int kThreads = 8;
  constexpr int kRecordsPerThread = 500;
  handle_->buffer_manager_->RegisterDevice(device_a_);
  ASSERT_EQ(handle_->buffer_manager_->CreateBuffer(64 * 1024 * 1024, device_a_), PTI_SUCCESS);
  auto* buffer = handle_->buffer_manager_->GetDeviceBuffer(device_a_);

  {
    std::vector<std::future<void>> pending;
    std::unique_lock<std::mutex> held(handle_->device_locks_.at(device_a_).store_mutex_);
    pending.push_back(Launch([this] { StoreKernelData(handle_.get(), device_a_, MakeRecord(0)); }));
    ExpectBlocked("store on A with A's store mutex held", pending.back());
    held.unlock();
    ExpectFinishes("store on A after release", pending.back());
  }
  EXPECT_EQ(buffer->GetRecordCount(), 1u);

  std::vector<std::thread> threads;
  for (int t = 0; t < kThreads; ++t) {
    threads.emplace_back([this, t] {
      for (int i = 0; i < kRecordsPerThread; ++i) {
        StoreKernelData(handle_.get(), device_a_,
                        MakeRecord(1 + static_cast<uint64_t>(t) * kRecordsPerThread + i));
      }
    });
  }
  for (auto& thread : threads) {
    thread.join();
  }
  EXPECT_EQ(buffer->GetRecordCount(), static_cast<size_t>(1 + kThreads * kRecordsPerThread));
  EXPECT_EQ(buffer->GetLostCount(), 0u);

  EXPECT_FALSE(StoreKernelData(handle_.get(), device_c_, MakeRecord(1))) << "unknown device";
  EXPECT_EQ(handle_->buffer_manager_->GetDeviceBuffer(device_c_), nullptr);
}

TEST_F(ScopeDeviceLockTest, DeviceSlotsKeepTheirKeysAfterTheFirstConfigure) {
  ExpectSlotCounts("after init", 2);
  for (pti_device_handle_t device : std::array{device_a_, device_b_}) {
    EXPECT_EQ(handle_->query_profilers_.at(device), nullptr);
    EXPECT_EQ(handle_->metrics_group_handles_.at(device), nullptr);
    EXPECT_FALSE(handle_->failed_devices_.at(device));
  }
  auto* lock_a = &handle_->device_locks_.at(device_a_);

  const std::array all_devices{device_a_, device_b_, device_c_};
  InitDeviceSlots(handle_.get(),
                  std::vector<pti_device_handle_t>(all_devices.begin(), all_devices.end()));
  ExpectSlotCounts("after a second init", 2);
  EXPECT_EQ(&handle_->device_locks_.at(device_a_), lock_a);

  Enter(device_a_);
  ExpectSlotCounts("after a failed lazy creation", 2);
  EXPECT_TRUE(handle_->failed_devices_.at(device_a_));
  EXPECT_FALSE(handle_->failed_devices_.at(device_b_));
  EXPECT_EQ(handle_->query_profilers_.at(device_a_), nullptr);

  Enter(device_c_);
  Exit(device_c_);
  Collect(device_c_);
  ExpectSlotCounts("after callbacks on an unknown device", 2);
  EXPECT_EQ(handle_->device_locks_.count(device_c_), 0u);
  EXPECT_EQ(handle_->buffer_manager_->GetDeviceBuffer(device_c_), nullptr);

  handle_->metrics_group_handles_.at(device_a_) =
      reinterpret_cast<pti_metrics_group_handle_t>(0x42);
  std::vector<std::unique_ptr<PtiQueryMetricsProfiler>> retired;
  ResetDeviceSlots(handle_.get(), retired);
  ExpectSlotCounts("after reset", 2);
  EXPECT_FALSE(handle_->failed_devices_.at(device_a_));
  EXPECT_EQ(handle_->metrics_group_handles_.at(device_a_), nullptr);
  EXPECT_TRUE(retired.empty());
  EXPECT_EQ(&handle_->device_locks_.at(device_a_), lock_a);
}
