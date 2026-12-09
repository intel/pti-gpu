// ==============================================================
// Copyright (C) Intel Corporation
//
// SPDX-License-Identifier: MIT
// =============================================================
#ifndef PTI_SRC_UTILS_CIRCULAR_BUFFER_H_
#define PTI_SRC_UTILS_CIRCULAR_BUFFER_H_

#include <array>
#include <cassert>
#include <cstddef>

namespace pti {

template <typename T, std::size_t Capacity>
class CircularBuffer {
  static_assert(Capacity > 0);

 public:
  void clear() { oldest_ = size_ = 0; }
  [[nodiscard]] bool empty() const { return size_ == 0; }
  [[nodiscard]] std::size_t size() const { return size_; }

  void push_back(const T& value) {
    entries_[(oldest_ + size_) % Capacity] = value;
    if (size_ == Capacity) {
      oldest_ = (oldest_ + 1) % Capacity;
    } else {
      ++size_;
    }
  }

  const T& operator[](std::size_t index) const {
    assert(index < size_);
    return entries_[(oldest_ + index) % Capacity];
  }
  T& back() {
    assert(!empty());
    return entries_[(oldest_ + size_ - 1) % Capacity];
  }
  const T& back() const {
    assert(!empty());
    return entries_[(oldest_ + size_ - 1) % Capacity];
  }

 private:
  std::array<T, Capacity> entries_{};
  std::size_t oldest_ = 0;
  std::size_t size_ = 0;
};

}  // namespace pti
#endif  // PTI_SRC_UTILS_CIRCULAR_BUFFER_H_
