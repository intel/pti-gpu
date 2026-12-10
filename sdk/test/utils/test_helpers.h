#ifndef TEST_UTILS_TEST_HELPERS_H_
#define TEST_UTILS_TEST_HELPERS_H_

#include <stdlib.h>

#include <algorithm>
#include <array>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <initializer_list>
#include <iostream>
#include <memory>
#include <ostream>
#include <type_traits>
#include <vector>

#include "pti/pti_version.h"
#include "pti/pti_view.h"

// Use V2 record types when PTI version > 0.17
#if (PTI_VERSION_MAJOR > 0) || (PTI_VERSION_MAJOR == 0 && PTI_VERSION_MINOR > 17)
using pti_view_record_memory_copy_type = pti_view_record_memory_copy_v2;
using pti_view_record_memory_fill_type = pti_view_record_memory_fill_v2;
using pti_view_record_memory_copy_p2p_type = pti_view_record_memory_copy_p2p_v2;
#else
using pti_view_record_memory_copy_type = pti_view_record_memory_copy;
using pti_view_record_memory_fill_type = pti_view_record_memory_fill;
using pti_view_record_memory_copy_p2p_type = pti_view_record_memory_copy_p2p;
#endif

// The kernel record gained the launch geometry in 1.3 and the engine ids in 0.18
#if (PTI_VERSION_MAJOR > 1) || (PTI_VERSION_MAJOR == 1 && PTI_VERSION_MINOR > 2)
using pti_view_record_kernel_type = pti_view_record_kernel_v3;
#elif (PTI_VERSION_MAJOR > 0) || (PTI_VERSION_MAJOR == 0 && PTI_VERSION_MINOR > 17)
using pti_view_record_kernel_type = pti_view_record_kernel_v2;
#else
using pti_view_record_kernel_type = pti_view_record_kernel;
#endif

// Needs to be in the same namespace as pti_result so leave it outside.
inline std::ostream& operator<<(std::ostream& out, pti_result result_val) {
  out << ptiResultTypeToString(result_val);
  return out;
}

inline std::ostream& operator<<(std::ostream& out, pti_view_kind view_kind) {
  switch (view_kind) {
    case pti_view_kind::PTI_VIEW_INVALID: {
      out << "PTI_VIEW_INVALID";
      break;
    }
    case pti_view_kind::PTI_VIEW_DEVICE_GPU_KERNEL: {
      out << "PTI_VIEW_DEVICE_GPU_KERNEL";
      break;
    }
    case pti_view_kind::PTI_VIEW_DEVICE_CPU_KERNEL: {
      out << "PTI_VIEW_DEVICE_CPU_KERNEL";
      break;
    }
    case pti_view_kind::PTI_VIEW_DEVICE_GPU_MEM_COPY: {
      out << "PTI_VIEW_DEVICE_GPU_MEM_COPY";
      break;
    }
    case pti_view_kind::PTI_VIEW_DEVICE_GPU_MEM_COPY_P2P: {
      out << "PTI_VIEW_DEVICE_GPU_MEM_COPY_P2P";
      break;
    }
    case pti_view_kind::PTI_VIEW_COLLECTION_OVERHEAD: {
      out << "PTI_VIEW_COLLECTION_OVERHEAD";
      break;
    }
    case pti_view_kind::PTI_VIEW_DEVICE_GPU_MEM_FILL: {
      out << "PTI_VIEW_DEVICE_GPU_MEM_FILL";
      break;
    }
    case pti_view_kind::PTI_VIEW_DRIVER_API: {
      out << "PTI_VIEW_DRIVER_API";
      break;
    }
    case pti_view_kind::PTI_VIEW_RUNTIME_API: {
      out << "PTI_VIEW_RUNTIME_API";
      break;
    }
    case pti_view_kind::PTI_VIEW_RESERVED: {
      out << "PTI_VIEW_RESERVED";
      break;
    }
    case pti_view_kind::PTI_VIEW_DEVICE_SYNCHRONIZATION: {
      out << "PTI_VIEW_DEVICE_SYNCHRONIZATION";
      break;
    }
    case pti_view_kind::PTI_VIEW_EXTERNAL_CORRELATION: {
      out << "PTI_VIEW_EXTERNAL_CORRELATION";
      break;
    }
    default: {
      out << "UNKNOWN_VIEW";
      break;
    }
  }
  return out;
}

namespace pti::test::utils {

constexpr static inline int kSkipReturnCode = 77;

template <typename... T>
constexpr std::size_t ValidateTimestamps(T... args) {
  using TimestampType = std::common_type_t<T...>;
  constexpr auto count = sizeof...(args);
  static_assert(count > 1, "Must provide more than one timestamp to validate");
  std::size_t found_issues = 0;
  TimestampType prev_stamp = 0;
  (
      [&] {
        auto next_stamp = args;
        if (!(prev_stamp <= next_stamp)) {
          found_issues++;
        }
        prev_stamp = next_stamp;
      }(),
      ...);
  return found_issues;
}

constexpr auto SizeOfLargestViewRecord() {
  constexpr std::array kViewSizeLookupTable{
      sizeof(pti_view_record_kernel_v3),             // PTI_VIEW_DEVICE_GPU_KERNEL
      sizeof(pti_view_record_api),                   // PTI_VIEW_DRIVER_API
      sizeof(pti_view_record_overhead),              // PTI_VIEW_COLLECTION_OVERHEAD
      sizeof(pti_view_record_api),                   // PTI_VIEW_RUNTIME_API
      sizeof(pti_view_record_external_correlation),  // PTI_VIEW_EXTERNAL_CORRELATION
      sizeof(pti_view_record_memory_copy_v2),        // PTI_VIEW_DEVICE_GPU_MEM_COPY
      sizeof(pti_view_record_memory_fill_v2),        // PTI_VIEW_DEVICE_GPU_MEM_FILL
      sizeof(pti_view_record_memory_copy_p2p_v3),    // PTI_VIEW_DEVICE_GPU_MEM_COPY_P2P
      sizeof(pti_view_record_synchronization),       // PTI_VIEW_DEVICE_SYNCHRONIZATION
      sizeof(pti_view_record_comms_v2),              // PTI_VIEW_COMMUNICATION
      sizeof(pti_view_record_api),                   // PTI_VIEW_SYCL_API
  };
  return *std::max_element(kViewSizeLookupTable.begin(), kViewSizeLookupTable.end());
}

constexpr int ValidateNoBigGapBetweenTimestampsNs(uint64_t gap_in_ns,
                                                  std::initializer_list<uint64_t> stamps) {
  if (stamps.size() < 2) {
    return -1;
  }
  int found_issues = 0;
  auto it = stamps.begin();
  auto prev_stamp = *it;
  for (++it; it != stamps.end(); it++) {
    auto next_stamp = *it;
    if (next_stamp > prev_stamp + gap_in_ns) {
      std::cout << "prev_stamp: " << prev_stamp << "\n"
                << "next_stamp: " << next_stamp << std::endl;
      found_issues++;
    }
    prev_stamp = next_stamp;
  }
  return found_issues;
}

[[nodiscard]] inline std::string GetEnv(const char* name) {
  if (name == nullptr) {
    return std::string();
  }
#if defined(_WIN32)
  char* value = nullptr;
  size_t env_buf_size = 0;
  auto status = _dupenv_s(&value, &env_buf_size, name);
  std::unique_ptr<std::remove_pointer_t<decltype(value)>, decltype(&free)> value_buf(value, &free);
  if (status || value == nullptr || env_buf_size == 0) {
    return std::string();
  }
  auto result = std::string(value_buf.get(), env_buf_size - 1);
  return result;
#else
  const char* value = getenv(name);
  if (value == nullptr) {
    return std::string();
  }
  return std::string(value);
#endif
}

inline constexpr auto kDefaultPtiBufferAlignment = std::align_val_t{1};

template <typename T>
[[nodiscard]] inline T* AlignedAlloc(std::size_t size, std::align_val_t align) {
  try {
    return static_cast<T*>(::operator new(size, align));
  } catch (const std::bad_alloc& e) {
    std::cerr << "Alloc failed " << e.what() << '\n';
    return nullptr;
  }
}

template <typename T>
inline void AlignedDealloc(T* buf_ptr, std::align_val_t align) {
  try {
    ::operator delete(buf_ptr, align);
  } catch (...) {
    std::cerr << "DeAlloc failed, abort" << '\n';
    std::abort();
  }
}

template <typename T>
[[nodiscard]] inline T* AlignedAlloc(std::size_t size) {
  return AlignedAlloc<T>(size, kDefaultPtiBufferAlignment);
}

template <typename T>
inline void AlignedDealloc(T* buf_ptr) {
  return AlignedDealloc<T>(buf_ptr, kDefaultPtiBufferAlignment);
}

class PtiViewBuffer {
 public:
  using UnderlyingType = unsigned char;
  using BufferType = std::unique_ptr<UnderlyingType, std::function<void(UnderlyingType*)>>;

  PtiViewBuffer() = default;

  explicit PtiViewBuffer(size_t size) : size_(size) {
    UnderlyingType* pti_buffer = AlignedAlloc<UnderlyingType>(size);
    if (pti_buffer) {
      buffer_ = BufferType{pti_buffer, [](UnderlyingType* ptr) { AlignedDealloc(ptr); }};
    }
  }

  UnderlyingType* data() {  // NOLINT
    return buffer_.get();
  }

  size_t size() const {  // NOLINT
    return size_;
  }

  bool Valid() const { return buffer_ != nullptr; }

  void SetUsedBytes(std::size_t used_bytes) { used_bytes_ = used_bytes; }

  std::size_t UsedBytes() const { return used_bytes_; }

 private:
  std::size_t size_ = 0;
  std::size_t used_bytes_ = 0;
  BufferType buffer_ = nullptr;
};

// Convert C-style array to std::array. Useful for using C++ to test C-style API (e.g., arrays
// returned by PTI records)
template <typename T, std::size_t N>
inline std::array<T, N> ToArray(const T (&values)[N]) {
  std::array<T, N> converted{};
  std::copy(std::cbegin(values), std::cend(values), std::begin(converted));
  return converted;
}

///////////////////////////////////////////////////////////////////////////////
/// @brief Helper functions for creating "empty" view records.
template <typename T>
inline void Zeroize(T& item) {
  static_assert(std::is_trivially_copyable<T>::value,
                "Can't zeroize an object that's not trivially copyable");
  std::memset(&item, 0, sizeof(T));
}

template <typename T, pti_view_kind E>
inline auto CreateRecord() {
  T record = {};
  Zeroize(record);
  record._view_kind._view_kind = E;
  return record;
}

template <typename T>
inline T CreateRecord() {
  return CreateRecord<T, pti_view_kind::PTI_VIEW_INVALID>();
}

template <pti_view_kind E>
inline auto CreateRecord() {
  return CreateRecord<pti_view_record_kernel_type, E>();
}

template <>
inline pti_view_record_memory_copy_type CreateRecord() {
  return CreateRecord<pti_view_record_memory_copy_type,
                      pti_view_kind::PTI_VIEW_DEVICE_GPU_MEM_COPY>();
}

template <>
inline pti_view_record_memory_fill_type CreateRecord() {
  return CreateRecord<pti_view_record_memory_fill_type,
                      pti_view_kind::PTI_VIEW_DEVICE_GPU_MEM_FILL>();
}

template <>
inline pti_view_record_kernel_type CreateRecord() {
  return CreateRecord<pti_view_record_kernel_type, pti_view_kind::PTI_VIEW_DEVICE_GPU_KERNEL>();
}

template <>
inline pti_view_record_overhead CreateRecord() {
  return CreateRecord<pti_view_record_overhead, pti_view_kind::PTI_VIEW_COLLECTION_OVERHEAD>();
}

template <>
inline pti_view_record_api CreateRecord() {
  return CreateRecord<pti_view_record_api, pti_view_kind::PTI_VIEW_RUNTIME_API>();
}

template <>
inline pti_view_record_external_correlation CreateRecord() {
  return CreateRecord<pti_view_record_external_correlation,
                      pti_view_kind::PTI_VIEW_EXTERNAL_CORRELATION>();
}

///////////////////////////////////////////////////////////////////////////////
/// @brief Helper functions for creating buffers based on view record type.
template <typename T, std::size_t N>
struct RecordInserts {
  using Type = T;
  constexpr static std::size_t kNumber = N;
};

template <typename... RecordInsert>
inline std::vector<unsigned char> CreateEmptyBuffer() {
  std::size_t buffer_size = 0;
  ((buffer_size += (RecordInsert::kNumber * sizeof(typename RecordInsert::Type))), ...);
  return std::vector<unsigned char>(buffer_size);
}

template <typename... RecordInsert>
inline std::vector<unsigned char> CreateFullBuffer() {
  auto result_vec = CreateEmptyBuffer<RecordInsert...>();
  std::size_t buffer_pos = 0;
  (
      [&] {
        for (std::size_t i = 0; i < RecordInsert::kNumber; ++i) {
          const auto record = CreateRecord<typename RecordInsert::Type>();
          constexpr auto record_size = sizeof(typename RecordInsert::Type);
          std::memcpy(result_vec.data() + buffer_pos, &record, record_size);
          buffer_pos += record_size;
        }
      }(),
      ...);
  return result_vec;
}

inline void SetEnvIfUnset(const char* name, const char* value) {
#if defined(_WIN32)
  std::size_t size = 0;
  if (getenv_s(&size, nullptr, 0, name) == 0 && size > 0) {
    return;
  }
  const auto status = _putenv_s(name, value);
#else
  const auto status = setenv(name, value, /*overwrite=*/0);
#endif
  if (status != 0) {
    std::abort();
  }
}
}  // namespace pti::test::utils

#endif  // TEST_UTILS_TEST_HELPERS_H_
