//==============================================================
// Copyright (C) Intel Corporation
//
// SPDX-License-Identifier: MIT
// =============================================================

#ifndef UNITRACE_UTILS_UTILS_H_
#define UNITRACE_UTILS_UTILS_H_

#if defined(_WIN32)
#include <windows.h>
#else
#include <unistd.h>
#include <sys/syscall.h>
#endif

#include <stdint.h>

#include <fstream>
#include <string>
#include <vector>

#include "utils/unitrace_assert.h"

#ifdef _WIN32
#define PTI_EXPORT __declspec(dllexport)
#else
#define PTI_EXPORT __attribute__ ((visibility ("default")))
#endif

#define STRINGIFY(x) #x
#define TOSTRING(x) STRINGIFY(x)

#define MAX_STR_SIZE 1024

#define BYTES_IN_MBYTES (1024 * 1024)

#define NSEC_IN_USEC 1000
#define MSEC_IN_SEC  1000
#define NSEC_IN_MSEC 1000000
#define NSEC_IN_SEC  1000000000

namespace utils {

struct DeviceUUID {
  uint16_t vendorID;
  uint16_t deviceID;
  uint16_t revisionID;
  uint16_t pciDomain;
  uint8_t pciBus;
  uint8_t pciDevice;
  uint8_t pciFunction;
  uint8_t reserved[4];
  uint8_t subDeviceId;
};

struct Comparator {
  template<typename T>
  bool operator()(const T& left, const T& right) const {
    if (left.second != right.second) {
      return left.second > right.second;
    }
    return left.first > right.first;
  }
};

template<typename T>
struct ComparatorPciAddress {
  bool operator()(const T& left, const T& right) const {
    if (left.BusNumber != right.BusNumber) {
        return (left.BusNumber < right.BusNumber);
    }
    if (left.DeviceNumber != right.DeviceNumber) {
        return (left.DeviceNumber < right.DeviceNumber);
    }
    return left.FunctionNumber < right.FunctionNumber;
  }
};

#if defined(__gnu_linux__)

inline uint64_t GetTime(clockid_t id) {
  timespec ts{0,0};
  int status = clock_gettime(id, &ts);
  UNITRACE_ASSERT(status == 0);
  return ts.tv_sec * NSEC_IN_SEC + ts.tv_nsec;
}

inline uint64_t ConvertClockMonotonicToRaw(uint64_t clock_monotonic) {
  uint64_t raw = GetTime(CLOCK_MONOTONIC_RAW);
  uint64_t monotonic = GetTime(CLOCK_MONOTONIC);
  return (raw > monotonic) ?
    clock_monotonic + (raw - monotonic) :
    clock_monotonic - (monotonic - raw);
}

#endif

inline std::string GetFilePath(const std::string& filename) {
  UNITRACE_ASSERT(!filename.empty());

  size_t pos = filename.find_last_of("/\\");
  if (pos == std::string::npos) {
    return "";
  }

  return filename.substr(0, pos + 1);
}

// Full path of the running executable, NUL-terminated: readlink() does not
// terminate the buffer it fills.
inline std::string GetExecutableFullPath() {
  char buffer[MAX_STR_SIZE] = { 0 };
#if defined(_WIN32)
  DWORD status = GetModuleFileNameA(nullptr, buffer, MAX_STR_SIZE);
  UNITRACE_ASSERT(status > 0);
  return std::string(buffer);
#else
  ssize_t status = readlink("/proc/self/exe", buffer, MAX_STR_SIZE - 1);
  UNITRACE_ASSERT(status > 0);
  return std::string(buffer, static_cast<size_t>(status));
#endif
}

inline std::string GetExecutablePath() {
  return GetFilePath(GetExecutableFullPath());
}

inline std::string GetExecutableName() {
  std::string path = GetExecutableFullPath();
  return path.substr(path.find_last_of("/\\") + 1);
}

inline std::vector<uint8_t> LoadBinaryFile(const std::string& path) {
  std::vector<uint8_t> binary;
  std::ifstream stream(path, std::ios::in | std::ios::binary);
  if (!stream.good()) {
    return binary;
  }

  stream.seekg(0, std::ifstream::end);
  size_t size = stream.tellg();
  stream.seekg(0, std::ifstream::beg);
  if (size == 0) {
    return binary;
  }

  binary.resize(size);
  stream.read(reinterpret_cast<char *>(binary.data()), size);
  return binary;
}

inline void SetEnv(const char* name, const char* value) {
  UNITRACE_ASSERT(name != nullptr);
  UNITRACE_ASSERT(value != nullptr);

  int status = 0;
#if defined(_WIN32)
  std::string str = std::string(name) + "=" + value;
  status = _putenv(str.c_str());
  // _putenv only updates the CRT environment. Some consumers (and the static
  // ittnotify that reads INTEL_LIBITTNOTIFY64 via GetEnvironmentVariableA) read
  // the Win32 environment block, and CreateProcess inherits that block. Update
  // it too so the value reaches them and is inherited by child processes.
  SetEnvironmentVariableA(name, value);
#else
  status = setenv(name, value, 1);
#endif
  UNITRACE_ASSERT(status == 0);
}

inline std::string GetEnv(const char* name) {
  UNITRACE_ASSERT(name != nullptr);
#if defined(_WIN32)
  char* value = nullptr;
  errno_t status = _dupenv_s(&value, nullptr, name);
  UNITRACE_ASSERT(status == 0);
  if (value == nullptr) {
    return std::string();
  }
  std::string result(value);
  free(value);
  return result;
#else
  const char* value = getenv(name);
  if (value == nullptr) {
    return std::string();
  }
  return std::string(value);
#endif
}

inline uint32_t GetPid() {
#if defined(_WIN32)
  return GetCurrentProcessId();
#else
  return getpid();
#endif
}

inline uint32_t GetTid() {
#if defined(_WIN32)
  return (uint32_t)GetCurrentThreadId();
#else
#ifdef SYS_gettid
  long tid = syscall(SYS_gettid);
  return tid < 0 ? 0u : static_cast<uint32_t>(tid);
#else
  #error "SYS_gettid is unavailable on this system"
#endif
#endif
}

inline uint64_t GetSystemTime() {
#if defined(_WIN32)
  LARGE_INTEGER ticks{{0}};
  LARGE_INTEGER frequency{{0}};
  BOOL status = QueryPerformanceFrequency(&frequency);
  UNITRACE_ASSERT(status != 0);
  status = QueryPerformanceCounter(&ticks);
  UNITRACE_ASSERT(status != 0);
  return ticks.QuadPart * (NSEC_IN_SEC / frequency.QuadPart);
#else
  return GetTime(CLOCK_MONOTONIC_RAW);
#endif
}

inline size_t LowerBound(const std::vector<uint64_t>& data, uint64_t value) {
  size_t start = 0;
  size_t end = data.size();
  while (start < end) {
    size_t middle = (start + end) / 2;
    if (value <= data[middle]) {
      end = middle;
    } else {
      start = middle + 1;
    }
  }
  return start;
}

inline size_t UpperBound(const std::vector<uint64_t>& data, uint64_t value) {
  size_t start = 0;
  size_t end = data.size();
  while (start < end) {
    size_t middle = (start + end) / 2;
    if (value >= data[middle]) {
      start = middle + 1;
    } else {
      end = middle;
    }
  }
  return start;
}

inline std::vector<std::string> SplitString(const std::string& s, char delimiter) {
  std::vector<std::string> res;
  size_t start = 0;
  size_t end = 0;
  while ((end = s.find(delimiter, start)) != std::string::npos) {
    res.push_back(s.substr(start, end - start));
    start = end + 1;
  }
  res.push_back(s.substr(start));
  return res;
}

// Helpers that build the CreateProcess command line (unit-tested in
// test/cpp_test/windows_cmdline).

// Append arg to cmdline, quoted so the child's CommandLineToArgvW/CRT parser
// gets it back unchanged (CWE-88). code_page: code page of arg; 0 = CP_ACP.
// It is needed because a DBCS trail byte can be 0x5c and is not a backslash.
inline void AppendQuotedWindowsArg(const std::string& arg, std::string& cmdline,
                                   unsigned code_page = 0) {
  if (!arg.empty() && arg.find_first_of(" \t\n\v\"") == std::string::npos) {
    cmdline += arg;  // nothing the splitter treats specially, pass through as is
    return;
  }

  // Byte length of the character at arg[i].
  auto char_size = [&](size_t i) -> size_t {
#if defined(_WIN32)
    if (IsDBCSLeadByteEx(code_page, static_cast<BYTE>(arg[i])) && i + 1 < arg.size()) {
      return 2;
    }
#else
    (void)code_page;
    (void)i;
#endif
    return 1;
  };

  cmdline += '"';
  for (size_t i = 0;; i += char_size(i)) {
    size_t backslashes = 0;
    while (i < arg.size() && arg[i] == '\\') {
      ++i;
      ++backslashes;
    }

    if (i == arg.size()) {
      // Keep trailing backslashes from escaping the closing quote.
      cmdline.append(backslashes * 2, '\\');
      break;
    }

    if (arg[i] == '"') {
      // Double the backslashes and escape the quote.
      cmdline.append(backslashes * 2 + 1, '\\');
    } else {
      cmdline.append(backslashes, '\\');
    }
    cmdline.append(arg, i, char_size(i));
  }
  cmdline += '"';
}

// Build the CreateProcess command line from a null-terminated argv (as for
// execv()). Returns a writable buffer: CreateProcess may modify it in place.
inline std::vector<char> BuildWindowsCommandLine(const std::vector<char*>& args) {
  std::string cmdline;
  for (size_t i = 0; i < args.size() && args[i] != nullptr; ++i) {
    if (i != 0) {
      cmdline += ' ';
    }
    AppendQuotedWindowsArg(args[i], cmdline);
  }

  std::vector<char> buffer(cmdline.begin(), cmdline.end());
  buffer.push_back('\0');
  return buffer;
}

} // namespace utils

#endif // UNITRACE_UTILS_UTILS_H_
