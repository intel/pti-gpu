//==============================================================
// Copyright (C) Intel Corporation
//
// SPDX-License-Identifier: MIT
// =============================================================

#ifndef UTILS_PTI_FILESYSTEM_H_
#define UTILS_PTI_FILESYSTEM_H_

#ifdef _WIN32
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/auxv.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <string>
#include <system_error>
#include <vector>
#ifdef _WIN32
#include <random>
#endif

#include "platform_config.h"

#if defined(PTI_EXPERIMENTAL_FILESYSTEM)
#include <experimental/filesystem>
#else
#include <filesystem>
#endif

namespace pti {
namespace utils {
#if defined(PTI_EXPERIMENTAL_FILESYSTEM)
namespace filesystem = std::experimental::filesystem;
#else
namespace filesystem = std::filesystem;
#endif

inline filesystem::path AbsolutePath(const filesystem::path& path, std::error_code& error) {
#if defined(PTI_EXPERIMENTAL_FILESYSTEM)
  return filesystem::system_complete(path, error);
#else
  return filesystem::absolute(path, error);
#endif
}

// Callers must stop the writer before reading, and must not reset or destroy
// the file while a read is in progress. Concurrent reads are supported.
class TempFile {
#ifdef _WIN32
  using File = HANDLE;
  using FileOffset = int64_t;
  static File InvalidFile() { return INVALID_HANDLE_VALUE; }
#else
  using File = int;
  using FileOffset = off_t;
  static File InvalidFile() { return -1; }
#endif

 public:
  TempFile() = default;
  ~TempFile() { Reset(); }

  TempFile(const TempFile&) = delete;
  TempFile& operator=(const TempFile&) = delete;

  TempFile(TempFile&&) = delete;
  TempFile& operator=(TempFile&&) = delete;

  bool OpenTemp() {
    Reset();
    const auto temp_dir = GetTempDirectory();
    if (temp_dir.empty() || !CreateTemp(temp_dir)) {
      failed_ = true;
      return false;
    }
    writing_ = true;
    return true;
  }

  bool Append(const void* data, size_t data_size) {
    if (!writing_ || failed_ || (data == nullptr && data_size != 0)) {
      return false;
    }
    if (data_size > (std::numeric_limits<size_t>::max)() - size_ ||
        static_cast<uintmax_t>(size_ + data_size) >
            static_cast<uintmax_t>((std::numeric_limits<FileOffset>::max)())) {
      return FailWrite();
    }

    const auto* bytes = static_cast<const uint8_t*>(data);
    size_t written = 0;
    while (written < data_size) {
      const size_t chunk = (std::min)(data_size - written, MaxTransferSize());
      size_t count = 0;
      if (!WriteChunk(bytes + written, chunk, &count) || count == 0) {
        return FailWrite();
      }
      written += count;
      size_ += count;
    }
    return true;
  }

  bool Finalize() {
    writing_ = false;
    return IsReadable();
  }

  bool ReadAll(std::vector<uint8_t>* data) const {
    if (data == nullptr) {
      return false;
    }
    data->clear();
    if (!IsReadable()) {
      return false;
    }
    data->resize(size_);
    if (!ReadRange(0, size_, data->data())) {
      data->clear();
      return false;
    }
    return true;
  }

  bool ReadRange(size_t offset, size_t data_size, void* out) const {
    if (!IsReadable() || offset > size_ || data_size > size_ - offset ||
        (out == nullptr && data_size != 0)) {
      return false;
    }
    if (data_size == 0) {
      return true;
    }

    auto* bytes = static_cast<uint8_t*>(out);
    size_t completed = 0;
    while (completed < data_size) {
      const size_t chunk = (std::min)(data_size - completed, MaxTransferSize());
      size_t count = 0;
      if (!ReadChunk(offset + completed, bytes + completed, chunk, &count) || count == 0) {
        return false;
      }
      completed += count;
    }
    return true;
  }

  void Reset() noexcept {
    if (file_ != InvalidFile()) {
      CloseFile();
      file_ = InvalidFile();
    }
    size_ = 0;
    writing_ = false;
    failed_ = false;
  }

  bool IsOpen() const { return writing_; }
  bool IsReadable() const { return file_ != InvalidFile() && !writing_ && !failed_; }
  bool IsUnopened() const { return file_ == InvalidFile() && !failed_; }
  bool HasFailed() const { return failed_; }
  size_t size() const { return size_; }

 private:
  bool FailWrite() {
    Reset();
    failed_ = true;
    return false;
  }

#ifdef _WIN32
  static filesystem::path GetTempDirectory() {
    const auto kernel32 = GetModuleHandleW(L"kernel32.dll");
    const auto symbol = reinterpret_cast<void*>(GetProcAddress(kernel32, "GetTempPath2W"));
    const auto get_temp_path2 = reinterpret_cast<decltype(&GetTempPathW)>(symbol);
    const auto get_temp_path = get_temp_path2 != nullptr ? get_temp_path2 : GetTempPathW;

    std::wstring path(MAX_PATH + 1, L'\0');
    const DWORD length = get_temp_path(static_cast<DWORD>(path.size()), path.data());
    if (length == 0 || length >= path.size()) {
      return {};
    }
    path.resize(length);
    return filesystem::path(path);
  }

  bool CreateTemp(const filesystem::path& temp_dir) {
    std::random_device random;
    for (int attempt = 0; attempt < 32; ++attempt) {
      const auto high = static_cast<uint64_t>(random());
      const auto low = static_cast<uint64_t>(random());
      const auto suffix = (high << 32) | low;
      const auto path = temp_dir / (L"pti_raw_" + std::to_wstring(GetCurrentProcessId()) + L"_" +
                                    std::to_wstring(suffix));
      file_ =
          CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE | DELETE, 0, nullptr, CREATE_NEW,
                      FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE | FILE_FLAG_OVERLAPPED |
                          FILE_FLAG_OPEN_REPARSE_POINT,
                      nullptr);
      if (file_ != InvalidFile()) {
        return true;
      }
      const DWORD error_code = GetLastError();
      if (error_code != ERROR_FILE_EXISTS && error_code != ERROR_ALREADY_EXISTS) {
        return false;
      }
    }
    return false;
  }

  static size_t MaxTransferSize() { return (std::numeric_limits<DWORD>::max)(); }

  bool WriteChunk(const uint8_t* data, size_t size, size_t* count) {
    DWORD transferred = 0;
    const bool success =
        Transfer(true, size_, const_cast<uint8_t*>(data), static_cast<DWORD>(size), &transferred);
    *count = transferred;
    return success;
  }

  bool ReadChunk(size_t offset, uint8_t* data, size_t size, size_t* count) const {
    DWORD transferred = 0;
    const bool success = Transfer(false, offset, data, static_cast<DWORD>(size), &transferred);
    *count = transferred;
    return success;
  }

  bool Transfer(bool write, size_t offset, void* data, DWORD size, DWORD* transferred) const {
    OVERLAPPED operation{};
    const uint64_t position = static_cast<uint64_t>(offset);
    operation.Offset = static_cast<DWORD>(position);
    operation.OffsetHigh = static_cast<DWORD>(position >> 32);
    operation.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (operation.hEvent == nullptr) {
      return false;
    }
    BOOL result = write ? WriteFile(file_, data, size, nullptr, &operation)
                        : ReadFile(file_, data, size, nullptr, &operation);
    if (result || GetLastError() == ERROR_IO_PENDING) {
      result = GetOverlappedResult(file_, &operation, transferred, TRUE);
    }
    CloseHandle(operation.hEvent);
    return result != FALSE;
  }

  void CloseFile() { CloseHandle(file_); }
#else
  static filesystem::path GetTempDirectory() {
    if (getauxval(AT_SECURE) != 0) {
      return "/tmp";
    }
    std::error_code error;
    return filesystem::temp_directory_path(error);
  }

  bool CreateTemp(const filesystem::path& temp_dir) {
#ifdef O_TMPFILE
    do {
      file_ = open(temp_dir.c_str(), O_TMPFILE | O_EXCL | O_RDWR | O_CLOEXEC, S_IRUSR | S_IWUSR);
    } while (file_ == InvalidFile() && errno == EINTR);
    if (file_ != InvalidFile()) {
      return true;
    }
    if (errno != EOPNOTSUPP && errno != EISDIR) {
      return false;
    }
#endif
    std::string path = (temp_dir / "pti_raw_XXXXXX").string();
    file_ = mkostemp(path.data(), O_CLOEXEC);
    if (file_ == InvalidFile()) {
      return false;
    }
    // No profiling data is written until the private file has been unlinked.
    if (unlink(path.c_str()) != 0) {
      Reset();
      return false;
    }
    return true;
  }

  static size_t MaxTransferSize() { return (std::numeric_limits<ssize_t>::max)(); }

  bool WriteChunk(const uint8_t* data, size_t size, size_t* count) {
    ssize_t result;
    do {
      result = write(file_, data, size);
    } while (result < 0 && errno == EINTR);
    if (result < 0) {
      return false;
    }
    *count = static_cast<size_t>(result);
    return true;
  }

  bool ReadChunk(size_t offset, uint8_t* data, size_t size, size_t* count) const {
    ssize_t result;
    do {
      result = pread(file_, data, size, static_cast<off_t>(offset));
    } while (result < 0 && errno == EINTR);
    if (result < 0) {
      return false;
    }
    *count = static_cast<size_t>(result);
    return true;
  }

  void CloseFile() { close(file_); }
#endif

  File file_ = InvalidFile();
  size_t size_ = 0;
  bool writing_ = false;
  bool failed_ = false;
};
}  // namespace utils
}  // namespace pti

#endif  // UTILS_PTI_FILESYSTEM_H_
