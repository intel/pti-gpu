//==============================================================
// Copyright (C) Intel Corporation
//
// SPDX-License-Identifier: MIT
// =============================================================

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdlib>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#ifndef _WIN32
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "pc_sampling/pti_pc_sampling_internal.h"
#include "pc_sampling/pti_pc_sampling_raw_data_file.h"
#include "pti/pti_pc_sampling.h"
#include "utils/pti_filesystem.h"

namespace {

class ScopedKernelHandleSourceEnvironment {
 public:
  ScopedKernelHandleSourceEnvironment() {
#if defined(_WIN32)
    char* value = nullptr;
    if (_dupenv_s(&value, nullptr, kName) != 0) {
      throw std::runtime_error("Failed to read PC sampling kernel handle source environment");
    }
    std::unique_ptr<char, decltype(&std::free)> value_buffer(value, &std::free);
    if (value_buffer != nullptr) {
      saved_value_ = value_buffer.get();
    }
#else
    const char* value = std::getenv(kName);
    if (value != nullptr) {
      saved_value_ = value;
    }
#endif
  }

  ~ScopedKernelHandleSourceEnvironment() { Set(saved_value_ ? saved_value_->c_str() : nullptr); }

  void Set(const char* value) {
#if defined(_WIN32)
    EXPECT_EQ(_putenv_s(kName, value == nullptr ? "" : value), 0);
#else
    EXPECT_EQ(value == nullptr ? unsetenv(kName) : setenv(kName, value, 1), 0);
#endif
  }

 private:
  static constexpr const char* kName = "PTI_PC_SAMPLING_KERNEL_HANDLE_SOURCE";
  std::optional<std::string> saved_value_;
};

#ifdef _WIN32
class ScopedWindowsEnvironmentVariable {
 public:
  explicit ScopedWindowsEnvironmentVariable(const wchar_t* name) : name_(name) {
    const DWORD capacity = GetEnvironmentVariableW(name_, nullptr, 0);
    if (capacity != 0) {
      saved_value_.emplace(capacity, L'\0');
      const DWORD length = GetEnvironmentVariableW(name_, saved_value_->data(), capacity);
      if (length >= capacity) {
        throw std::runtime_error("Failed to read temporary directory environment");
      }
      saved_value_->resize(length);
    }
  }

  ~ScopedWindowsEnvironmentVariable() noexcept { (void)Restore(); }

  ScopedWindowsEnvironmentVariable(const ScopedWindowsEnvironmentVariable&) = delete;
  ScopedWindowsEnvironmentVariable& operator=(const ScopedWindowsEnvironmentVariable&) = delete;

  BOOL Restore() const noexcept {
    return SetEnvironmentVariableW(name_, saved_value_ ? saved_value_->c_str() : nullptr);
  }

 private:
  const wchar_t* name_;
  std::optional<std::wstring> saved_value_;
};
#endif

}  // namespace

TEST(PcSamplingBasicTest, KernelHandleTrackingModeParsesEnvironmentAndResolvesDefault) {
  using pti::pc_sampling::KernelHandleTrackingMode;
  struct ModeCase {
    const char* value;
    KernelHandleTrackingMode requested;
    KernelHandleTrackingMode effective;
    const char* name;
  };
  const ModeCase cases[] = {
      {nullptr, KernelHandleTrackingMode::kAutomatic, KernelHandleTrackingMode::kTrackAsCreated,
       "auto"},
      {"", KernelHandleTrackingMode::kAutomatic, KernelHandleTrackingMode::kTrackAsCreated, "auto"},
      {"auto", KernelHandleTrackingMode::kAutomatic, KernelHandleTrackingMode::kTrackAsCreated,
       "auto"},
      {"track_as_created", KernelHandleTrackingMode::kTrackAsCreated,
       KernelHandleTrackingMode::kTrackAsCreated, "track_as_created"},
      {"track_as_called", KernelHandleTrackingMode::kTrackAsCalled,
       KernelHandleTrackingMode::kTrackAsCalled, "track_as_called"},
      {"invalid", KernelHandleTrackingMode::kAutomatic, KernelHandleTrackingMode::kTrackAsCreated,
       "auto"},
  };
  ScopedKernelHandleSourceEnvironment environment;
  for (const auto& test_case : cases) {
    SCOPED_TRACE(test_case.value == nullptr ? "<unset>" : test_case.value);
    environment.Set(test_case.value);
    const auto requested = pti::pc_sampling::GetKernelHandleTrackingMode();
    EXPECT_EQ(requested, test_case.requested);
    EXPECT_EQ(pti::pc_sampling::GetEffectiveKernelHandleTrackingMode(requested),
              test_case.effective);
    EXPECT_STREQ(pti::pc_sampling::KernelHandleTrackingModeToString(requested), test_case.name);
  }
}

TEST(PcSamplingBasicTest, TrackAsCalledEnableRejectsWithoutPublishingHandle) {
  ASSERT_EQ(ptiPcSamplingEnable(nullptr), PTI_ERROR_BAD_ARGUMENT);

  ScopedKernelHandleSourceEnvironment environment;
  environment.Set("track_as_called");
  pti_pc_sampling_handle_t handle = nullptr;
  EXPECT_EQ(ptiPcSamplingEnable(&handle), PTI_ERROR_NOT_IMPLEMENTED);
  EXPECT_EQ(handle, nullptr);
  if (handle != nullptr) {
    EXPECT_EQ(ptiPcSamplingDisable(handle), PTI_SUCCESS);
  }
}

TEST(PcSamplingBasicTest, KernelHandleResolverRejectsTrackAsCalled) {
  pti::pc_sampling::KernelHandleResolver resolver;
  EXPECT_EQ(resolver.Start(pti::pc_sampling::KernelHandleTrackingMode::kTrackAsCalled),
            PTI_ERROR_NOT_IMPLEMENTED);
  EXPECT_EQ(resolver.Stop(), PTI_SUCCESS);
}

TEST(PcSamplingBasicTest, EnableRejectsNullHandle) {
  EXPECT_EQ(ptiPcSamplingEnable(nullptr), PTI_ERROR_BAD_ARGUMENT);
}

TEST(PcSamplingBasicTest, IsConfiguredDeviceRejectsNullHandle) {
  EXPECT_FALSE(pti::pc_sampling::IsConfiguredDevice(nullptr, nullptr));
}

TEST(PcSamplingBasicTest, IsConfiguredDeviceRejectsNullDevice) {
  _pti_pc_sampling_handle_t handle_storage;
  pti_pc_sampling_handle_t handle = &handle_storage;

  EXPECT_FALSE(pti::pc_sampling::IsConfiguredDevice(handle, nullptr));
}

TEST(PcSamplingBasicTest, RejectsForeignHandle) {
  _pti_pc_sampling_handle_t foreign_handle;

  EXPECT_EQ(ptiPcSamplingConfigure(&foreign_handle, nullptr, 0, 0), PTI_ERROR_BAD_ARGUMENT);
  EXPECT_EQ(ptiPcSamplingStartCollection(&foreign_handle), PTI_ERROR_BAD_ARGUMENT);
  EXPECT_EQ(ptiPcSamplingDisable(&foreign_handle), PTI_ERROR_BAD_ARGUMENT);
}

TEST(PcSamplingBasicTest, ValidateStartableHandleRejectsNullAndForeignHandles) {
  using pti::pc_sampling::PcSamplingState;

  EXPECT_EQ(pti::pc_sampling::ValidateStartableHandle(nullptr), PTI_ERROR_BAD_ARGUMENT);

  _pti_pc_sampling_handle_t foreign_handle;
  EXPECT_EQ(pti::pc_sampling::ValidateStartableHandle(&foreign_handle), PTI_ERROR_BAD_ARGUMENT);

  // A rejected handle must not pick up the default configuration that
  // ptiPcSamplingStartCollection applies when ptiPcSamplingConfigure was skipped.
  EXPECT_EQ(ptiPcSamplingStartCollection(&foreign_handle), PTI_ERROR_BAD_ARGUMENT);
  EXPECT_EQ(foreign_handle.state_, PcSamplingState::kEnabled);
  EXPECT_TRUE(foreign_handle.configured_devices_.empty());
}

TEST(PcSamplingBasicTest, ResultTypeToStringSupportsPcSamplingSpecificErrors) {
  EXPECT_STREQ(ptiResultTypeToString(PTI_ERROR_PC_SAMPLING_ALREADY_ENABLED),
               "PTI_ERROR_PC_SAMPLING_ALREADY_ENABLED");
  EXPECT_STREQ(ptiResultTypeToString(PTI_ERROR_PC_SAMPLING_ALREADY_CONFIGURED),
               "PTI_ERROR_PC_SAMPLING_ALREADY_CONFIGURED");
  EXPECT_STREQ(ptiResultTypeToString(PTI_ERROR_PC_SAMPLING_NOT_CONFIGURED),
               "PTI_ERROR_PC_SAMPLING_NOT_CONFIGURED");
  EXPECT_STREQ(ptiResultTypeToString(PTI_ERROR_PC_SAMPLING_ALREADY_STARTED),
               "PTI_ERROR_PC_SAMPLING_ALREADY_STARTED");
  EXPECT_STREQ(ptiResultTypeToString(PTI_ERROR_PC_SAMPLING_NOT_STARTED),
               "PTI_ERROR_PC_SAMPLING_NOT_STARTED");
  EXPECT_STREQ(ptiResultTypeToString(PTI_ERROR_PC_SAMPLING_ALREADY_STOPPED),
               "PTI_ERROR_PC_SAMPLING_ALREADY_STOPPED");
  EXPECT_STREQ(ptiResultTypeToString(PTI_ERROR_PC_SAMPLING_NOT_STOPPED),
               "PTI_ERROR_PC_SAMPLING_NOT_STOPPED");
  EXPECT_STREQ(ptiResultTypeToString(PTI_ERROR_PC_SAMPLING_CONFIGURATION_FAIL),
               "PTI_ERROR_PC_SAMPLING_CONFIGURATION_FAIL");
  EXPECT_STREQ(ptiResultTypeToString(PTI_WARN_PC_SAMPLING_NO_DATA_COLLECTED),
               "PTI_WARN_PC_SAMPLING_NO_DATA_COLLECTED");
  EXPECT_STREQ(ptiResultTypeToString(PTI_WARN_PC_SAMPLING_BUFFER_SIZE_OVERRIDDEN_BY_ENV),
               "PTI_WARN_PC_SAMPLING_BUFFER_SIZE_OVERRIDDEN_BY_ENV");
}

TEST(PcSamplingBasicTest, PcSamplingStateToStringReturnsCorrectStrings) {
  using pti::pc_sampling::PcSamplingState;
  using pti::pc_sampling::PcSamplingStateToString;

  EXPECT_STREQ(PcSamplingStateToString(PcSamplingState::kEnabled), "ENABLED");
  EXPECT_STREQ(PcSamplingStateToString(PcSamplingState::kConfigured), "CONFIGURED");
  EXPECT_STREQ(PcSamplingStateToString(PcSamplingState::kStarted), "STARTED");
  EXPECT_STREQ(PcSamplingStateToString(PcSamplingState::kStopped), "STOPPED");
  EXPECT_STREQ(PcSamplingStateToString(PcSamplingState::kForceUint32), "FORCE_UINT32");
}

TEST(PcSamplingBasicTest, TempRawDataFileRoundTrips) {
  pti::pc_sampling::TempRawDataFile raw_data;
  EXPECT_FALSE(raw_data.IsReadable());
  EXPECT_FALSE(raw_data.Finalize());
  EXPECT_FALSE(raw_data.ReadRange(0, 0, nullptr));

  ASSERT_TRUE(raw_data.OpenTemp());
  ASSERT_TRUE(raw_data.IsOpen());
  constexpr std::array<uint8_t, 4> expected_data = {1, 2, 3, 4};
  ASSERT_TRUE(raw_data.Append(expected_data.data(), expected_data.size()));
  EXPECT_EQ(raw_data.size(), expected_data.size());

  ASSERT_TRUE(raw_data.Finalize());
  EXPECT_FALSE(raw_data.IsOpen());
  EXPECT_TRUE(raw_data.Finalize());
  EXPECT_FALSE(raw_data.Append(expected_data.data(), expected_data.size()));

  std::vector<uint8_t> actual_data;
  ASSERT_TRUE(raw_data.ReadAll(&actual_data));
  EXPECT_EQ(actual_data.size(), expected_data.size());
  EXPECT_TRUE(std::equal(actual_data.begin(), actual_data.end(), expected_data.begin()));

  raw_data.Reset();
  EXPECT_FALSE(raw_data.IsOpen());
  EXPECT_EQ(raw_data.size(), 0U);
  EXPECT_FALSE(raw_data.ReadAll(&actual_data));
  EXPECT_FALSE(raw_data.Finalize());

  ASSERT_TRUE(raw_data.OpenTemp());
  ASSERT_TRUE(raw_data.Finalize());
  EXPECT_TRUE(raw_data.ReadAll(&actual_data));
  EXPECT_TRUE(actual_data.empty());
}

#ifdef _WIN32
TEST(PcSamplingBasicTest, TempRawDataFileIsExclusiveAndDeletedOnClose) {
  namespace fs = pti::utils::filesystem;
  const auto name = L"pti_temp_file_test_" + std::to_wstring(GetCurrentProcessId()) + L"_" +
                    std::to_wstring(GetTickCount64());
  const auto directory = fs::temp_directory_path() / name;
  ASSERT_TRUE(fs::create_directory(directory));
  const struct DirectoryCleanup {
    const fs::path& path;
    ~DirectoryCleanup() {
      std::error_code error;
      fs::remove_all(path, error);
      EXPECT_FALSE(error) << error.message();
    }
  } remove_directory{directory};

  // GetTempPath2W uses SYSTEMTEMP for SYSTEM and TMP for regular accounts.
  const ScopedWindowsEnvironmentVariable tmp(L"TMP");
  const ScopedWindowsEnvironmentVariable system_temp(L"SYSTEMTEMP");
  ASSERT_NE(SetEnvironmentVariableW(L"TMP", directory.c_str()), FALSE);
  ASSERT_NE(SetEnvironmentVariableW(L"SYSTEMTEMP", directory.c_str()), FALSE);

  pti::pc_sampling::TempRawDataFile raw_data;
  ASSERT_TRUE(raw_data.OpenTemp());
  const uint8_t sample = 1;
  ASSERT_TRUE(raw_data.Append(&sample, sizeof(sample)));
  ASSERT_TRUE(raw_data.Finalize());

  auto entry = fs::directory_iterator(directory);
  ASSERT_NE(entry, fs::directory_iterator{});
  const auto path = entry->path();
  ++entry;
  ASSERT_EQ(entry, fs::directory_iterator{});

  // Allow the existing handle's access so only its sharing mode can deny this read.
  constexpr DWORD share_mode = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
  const HANDLE reader = CreateFileW(path.c_str(), GENERIC_READ, share_mode, nullptr, OPEN_EXISTING,
                                    FILE_ATTRIBUTE_NORMAL, nullptr);
  const DWORD open_error = GetLastError();
  if (reader != INVALID_HANDLE_VALUE) {
    CloseHandle(reader);
  }
  EXPECT_EQ(reader, INVALID_HANDLE_VALUE);
  EXPECT_EQ(open_error, static_cast<DWORD>(ERROR_SHARING_VIOLATION));

  raw_data.Reset();
  const DWORD attributes = GetFileAttributesW(path.c_str());
  const DWORD attributes_error = GetLastError();
  EXPECT_EQ(attributes, INVALID_FILE_ATTRIBUTES);
  EXPECT_EQ(attributes_error, static_cast<DWORD>(ERROR_FILE_NOT_FOUND));

  EXPECT_NE(system_temp.Restore(), FALSE);
  EXPECT_NE(tmp.Restore(), FALSE);
}
#endif

#ifndef _WIN32
static std::set<int> OpenRegularFileDescriptors() {
  std::set<int> descriptors;
  for (const auto& entry : pti::utils::filesystem::directory_iterator("/proc/self/fd")) {
    const int fd = std::stoi(entry.path().filename().string());
    struct stat attributes {};
    // Exclude the directory iterator's own descriptor.
    if (fstat(fd, &attributes) == 0 && S_ISREG(attributes.st_mode)) {
      descriptors.insert(fd);
    }
  }
  return descriptors;
}

static void OpenTempAndGetDescriptor(pti::pc_sampling::TempRawDataFile& raw_data, int& fd) {
  // Both tests modify the descriptor. Only use the one created by this OpenTemp().
  const auto before = OpenRegularFileDescriptors();
  ASSERT_TRUE(raw_data.OpenTemp());
  auto opened = OpenRegularFileDescriptors();
  for (int existing : before) {
    opened.erase(existing);
  }
  ASSERT_EQ(opened.size(), 1u);
  fd = *opened.begin();
}

TEST(PcSamplingBasicTest, TempRawDataFileIsPrivateUnlinkedAndDetectsShortReads) {
  pti::pc_sampling::TempRawDataFile raw_data;
  int file_descriptor = -1;
  ASSERT_NO_FATAL_FAILURE(OpenTempAndGetDescriptor(raw_data, file_descriptor));

  // Verify privacy before writing any profiling data.
  struct stat attributes {};
  ASSERT_EQ(fstat(file_descriptor, &attributes), 0);
  EXPECT_EQ(attributes.st_nlink, 0u);
  EXPECT_EQ(attributes.st_mode & 0077, 0);
  const int flags = fcntl(file_descriptor, F_GETFD);
  ASSERT_GE(flags, 0);
  EXPECT_NE(flags & FD_CLOEXEC, 0);

  const std::array<uint8_t, 4> data = {1, 2, 3, 4};
  ASSERT_TRUE(raw_data.Append(data.data(), data.size()));
  ASSERT_TRUE(raw_data.Finalize());
  ASSERT_EQ(ftruncate(file_descriptor, 2), 0);
  std::vector<uint8_t> actual;
  EXPECT_FALSE(raw_data.ReadAll(&actual));
  EXPECT_TRUE(actual.empty());
  raw_data.Reset();
  EXPECT_EQ(fcntl(file_descriptor, F_GETFD), -1);
}

TEST(PcSamplingBasicTest, TempRawDataFileRejectsReadsAfterWriteFailure) {
  pti::pc_sampling::TempRawDataFile raw_data;
  int file_descriptor = -1;
  ASSERT_NO_FATAL_FAILURE(OpenTempAndGetDescriptor(raw_data, file_descriptor));
  if (file_descriptor < 0) {
    ADD_FAILURE() << "Failed to obtain temporary raw data file descriptor";
    return;
  }
  const int full_device = open("/dev/full", O_WRONLY | O_CLOEXEC);
  if (full_device < 0) {
    ADD_FAILURE() << "Failed to open /dev/full";
    return;
  }
  const int result = dup3(full_device, file_descriptor, O_CLOEXEC);
  close(full_device);
  ASSERT_EQ(result, file_descriptor);

  const uint8_t data = 1;
  EXPECT_FALSE(raw_data.Append(&data, sizeof(data)));
  EXPECT_EQ(fcntl(file_descriptor, F_GETFD), -1);
  EXPECT_TRUE(raw_data.HasFailed());
  EXPECT_FALSE(raw_data.Finalize());
  std::vector<uint8_t> actual = {9};
  EXPECT_FALSE(raw_data.ReadAll(&actual));
  EXPECT_TRUE(actual.empty());
}
#endif

TEST(PcSamplingBasicTest, TempRawDataFileReadRangeReadsRequestedSlice) {
  pti::pc_sampling::TempRawDataFile raw_data;
  ASSERT_TRUE(raw_data.OpenTemp());

  constexpr std::array<uint8_t, 8> full = {5, 6, 7, 8, 9, 10, 11, 12};
  ASSERT_TRUE(raw_data.Append(full.data(), full.size()));
  ASSERT_TRUE(raw_data.Finalize());

  std::array<uint8_t, 3> slice = {};
  ASSERT_TRUE(raw_data.ReadRange(2, slice.size(), slice.data()));
  EXPECT_EQ(slice, (std::array<uint8_t, 3>{7, 8, 9}));

  EXPECT_TRUE(raw_data.ReadRange(full.size(), 0, nullptr));
  EXPECT_FALSE(raw_data.ReadRange(full.size() - 1, 2, slice.data()));
  EXPECT_FALSE(raw_data.ReadRange(0, 1, nullptr));
}

TEST(PcSamplingBasicTest, AggregateTempFileSupportsConcurrentReads) {
  pti::utils::TempFile file;
  ASSERT_TRUE(file.OpenTemp());
  constexpr std::array<uint8_t, 8> data = {5, 6, 7, 8, 9, 10, 11, 12};
  ASSERT_TRUE(file.Append(data.data(), 4));
  ASSERT_TRUE(file.Append(data.data() + 4, 4));
  ASSERT_TRUE(file.Finalize());
  EXPECT_FALSE(file.Append(data.data(), 1));

  std::atomic<bool> success{true};
  std::vector<std::thread> threads;
  for (size_t offset = 0; offset < data.size(); ++offset) {
    threads.emplace_back([&file, &data, &success, offset]() {
      for (int iteration = 0; iteration < 1000; ++iteration) {
        uint8_t value = 0;
        if (!file.ReadRange(offset, 1, &value) || value != data[offset]) {
          success.store(false);
          return;
        }
      }
    });
  }
  for (auto& thread : threads) {
    thread.join();
  }
  EXPECT_TRUE(success.load());
  std::array<uint8_t, 2> slice{};
  EXPECT_FALSE(file.ReadRange(data.size() - 1, slice.size(), slice.data()));
}

TEST(PcSamplingBasicTest, ResolveKernelNameReturnsUnknownForNullHandle) {
  EXPECT_STREQ(pti::pc_sampling::ResolveKernelName(nullptr), "<unknown>");
}

TEST(PcSamplingBasicTest, KernelAddressMaskUsesProductConfig) {
  using pti::pc_sampling::GetKernelAddressMask;

  EXPECT_EQ(GetKernelAddressMask(std::nullopt), std::nullopt);
  EXPECT_EQ(GetKernelAddressMask(0u), std::nullopt);
  EXPECT_EQ(GetKernelAddressMask(1u), 0xffffffffull);
  EXPECT_EQ(GetKernelAddressMask(utils::ze::kBmgIpVersion), 0xffffffffull);
  EXPECT_EQ(GetKernelAddressMask(utils::ze::kNvlPIpVersion - 1), 0xffffffffull);
  EXPECT_EQ(GetKernelAddressMask(utils::ze::kNvlPIpVersion), (1ull << 48) - 1);
  EXPECT_EQ(GetKernelAddressMask(utils::ze::kNvlPIpVersion + 1), (1ull << 48) - 1);
  EXPECT_EQ(GetKernelAddressMask(utils::ze::kCriIpVersion - 1), (1ull << 48) - 1);
  EXPECT_EQ(GetKernelAddressMask(utils::ze::kCriIpVersion), (std::numeric_limits<uint64_t>::max)());
  EXPECT_EQ(GetKernelAddressMask(utils::ze::kCriIpVersion + 1),
            (std::numeric_limits<uint64_t>::max)());
}

TEST(PcSamplingBasicTest, AddressNormalizationHandlesLimits) {
  using pti::pc_sampling::NormalizeInstructionPointer;
  using pti::pc_sampling::NormalizeKernelAddress;

  constexpr uint64_t full_mask = (std::numeric_limits<uint64_t>::max)();
  for (uint64_t address_mask :
       std::array<uint64_t, 3>{0xffffffffull, (1ull << 48) - 1, full_mask}) {
    SCOPED_TRACE(address_mask);
    EXPECT_EQ(NormalizeInstructionPointer(0, address_mask), 0u);
    EXPECT_EQ(NormalizeInstructionPointer(0x1fffffffffffffffull, address_mask),
              address_mask & ~7ull);
    EXPECT_EQ(NormalizeKernelAddress(full_mask, address_mask), address_mask);
  }
  EXPECT_EQ(NormalizeInstructionPointer(0x1fffffffull, 0xffffffffull), 0xfffffff8ull);
}

TEST(PcSamplingBasicTest, KernelLookupMatchesSamplingAddressFormats) {
  using pti::pc_sampling::KernelBinaryInfo;
  using pti::pc_sampling::NormalizeInstructionPointer;

  struct AddressCase {
    uint64_t mask;
    uint64_t sampled_ip;
    uint64_t expected_base;
  };
  constexpr std::array<AddressCase, 4> cases = {{
      {0xffffffffull, 0xff601880ull >> 3, 0xff601800ull},
      {(1ull << 48) - 1, 0xffff8000ff601880ull >> 3, 0x8000ff601800ull},
      {(std::numeric_limits<uint64_t>::max)(), 0x8000ff601880ull >> 3, 0x8000ff601800ull},
      {0xffffffffull, 0xff601880ull >> 3, 0xff601800ull},
  }};

  auto& storage = pti::pc_sampling::KernelInfoStorage::Instance();
  storage.Clear();
  KernelBinaryInfo kernel;
  kernel.kernel_base_address_ = 0x8000ff601800ull;
  kernel.kernel_binary_size_ = 0x100;
  storage.Add(kernel);

  for (const auto& test_case : cases) {
    SCOPED_TRACE(test_case.mask);
    storage.SetAddressMask(test_case.mask);
    EXPECT_EQ(storage.GetAddressMask(), test_case.mask);
    EXPECT_EQ(storage.Size(), 1u);

    const uint64_t ip = NormalizeInstructionPointer(test_case.sampled_ip, storage.GetAddressMask());
    EXPECT_EQ(ip, test_case.expected_base + 0x80);
    EXPECT_TRUE(storage.FindByIpAddress(ip).has_value());
    EXPECT_TRUE(storage.FindByIpAddress(test_case.expected_base).has_value());
    EXPECT_TRUE(storage.FindByIpAddress(test_case.expected_base + kernel.kernel_binary_size_ - 1)
                    .has_value());
    EXPECT_FALSE(storage.FindByIpAddress(test_case.expected_base - 1).has_value());
    EXPECT_FALSE(
        storage.FindByIpAddress(test_case.expected_base + kernel.kernel_binary_size_).has_value());
    if (test_case.expected_base != kernel.kernel_base_address_) {
      EXPECT_FALSE(storage.FindByIpAddress(kernel.kernel_base_address_ + 0x80).has_value());
    }
  }

  storage.Clear();
  EXPECT_EQ(storage.Size(), 0u);
  EXPECT_EQ(storage.GetAddressMask(), (std::numeric_limits<uint64_t>::max)());
  EXPECT_FALSE(storage.FindByIpAddress(cases.back().expected_base + 0x80).has_value());
  storage.Add(kernel);
  EXPECT_TRUE(storage.FindByIpAddress(kernel.kernel_base_address_).has_value());
  storage.Clear();
}

TEST(PcSamplingBasicTest, KernelLookupSnapshotSurvivesReplacementAndClear) {
  using pti::pc_sampling::KernelBinaryInfo;
  auto& storage = pti::pc_sampling::KernelInfoStorage::Instance();
  storage.Clear();
  storage.SetAddressMask(0xffffffffull);

  KernelBinaryInfo kernel;
  kernel.kernel_base_address_ = 0x8000ff601800ull;
  kernel.kernel_binary_size_ = 0x100;
  kernel.kernel_name_ = "original";
  storage.Add(kernel);
  const auto original = storage.FindByIpAddress(0xff601880ull);

  kernel.kernel_binary_size_ = 0x200;
  kernel.kernel_name_ = "replacement";
  storage.Add(kernel);
  EXPECT_EQ(storage.Size(), 1u);
  const auto replacement = storage.FindByIpAddress(0xff601980ull);
  storage.Clear();

  ASSERT_TRUE(original.has_value());
  EXPECT_EQ(original->kernel_base_address_, 0xff601800ull);
  EXPECT_EQ(original->kernel_binary_size_, 0x100u);
  EXPECT_STREQ(original->kernel_name_, "original");
  ASSERT_TRUE(replacement.has_value());
  EXPECT_EQ(replacement->kernel_base_address_, 0xff601800ull);
  EXPECT_EQ(replacement->kernel_binary_size_, 0x200u);
  EXPECT_STREQ(replacement->kernel_name_, "replacement");
}
