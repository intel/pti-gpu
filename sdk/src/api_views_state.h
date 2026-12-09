//==============================================================
// Copyright (C) Intel Corporation
//
// SPDX-License-Identifier: MIT
// =============================================================

#ifndef PTI_SRC_API_VIEWS_STATE_H_
#define PTI_SRC_API_VIEWS_STATE_H_

#include <atomic>
#include <cstdint>

#include "pti/pti_view.h"

inline constexpr uint8_t kApiViewSyclBit = 1;     // PTI_VIEW_SYCL_API
inline constexpr uint8_t kApiViewRuntimeBit = 2;  // PTI_VIEW_RUNTIME_API
inline constexpr uint8_t kApiViewDriverBit = 4;   // PTI_VIEW_DRIVER_API

// A consistent copy of the API report settings
struct ApiReportState {
  uint32_t depth = 0;     // 0 = no limit
  uint8_t api_views = 0;  // kApiView*Bit
  // The depth that applies: 0 (no limit, nothing to do) when no API view is enabled
  uint32_t EffectiveDepth() const { return api_views != 0 ? depth : 0; }
};

// The global API report settings: the depth (ptiViewSetApiReportDepth) and the enabled API views.
// Both are packed in 1 atomic, so that a call stack reads a consistent pair with 1 load. The depth
// is independent of the views; with no API view enabled it has no effect.
class ApiReportSettings {
 public:
  ApiReportState Load(std::memory_order order = std::memory_order_acquire) const {
    const uint64_t packed = packed_.load(order);
    return {static_cast<uint32_t>(packed & kDepthMask),
            static_cast<uint8_t>((packed & kApiViewsMask) >> kApiViewsShift)};
  }

  // Changes the depth and keeps the views (a concurrent view change is not lost)
  void SetDepth(uint32_t depth) {
    uint64_t packed = packed_.load(std::memory_order_acquire);
    while (!packed_.compare_exchange_weak(packed, (packed & kApiViewsMask) | depth,
                                          std::memory_order_acq_rel)) {
    }
  }

  // Sets or clears the bit of one API view and keeps the rest
  void SetApiView(uint8_t bit, bool enabled) {
    const uint64_t shifted = static_cast<uint64_t>(bit) << kApiViewsShift;
    if (enabled) {
      packed_.fetch_or(shifted, std::memory_order_acq_rel);
    } else {
      packed_.fetch_and(~shifted, std::memory_order_acq_rel);
    }
  }

  // Replaces the whole state (unit tests)
  void Store(ApiReportState state) {
    packed_.store((static_cast<uint64_t>(state.api_views) << kApiViewsShift) | state.depth,
                  std::memory_order_release);
  }

 private:
  // Layout of packed_ (64 bits):
  //   bits 63..40  unused (always 0)
  //   bits 39..32  enabled API views: kApiViewSyclBit, kApiViewRuntimeBit, kApiViewDriverBit
  //   bits 31..0   API report depth (0 = no limit)
  static constexpr unsigned kApiViewsShift = 32;                    // first bit of the API views
  static constexpr uint64_t kApiViewsMask = 0xFFFFFFFF00000000ULL;  // bits 63..32: the API views
  static constexpr uint64_t kDepthMask = 0x00000000FFFFFFFFULL;     // bits 31..0: the depth
  std::atomic<uint64_t> packed_{0};
};

inline ApiReportSettings api_report_settings;

inline uint8_t ApiViewBit(pti_view_kind kind) {
  switch (kind) {
    case pti_view_kind::PTI_VIEW_SYCL_API:
      return kApiViewSyclBit;
    case pti_view_kind::PTI_VIEW_RUNTIME_API:
      return kApiViewRuntimeBit;
    case pti_view_kind::PTI_VIEW_DRIVER_API:
      return kApiViewDriverBit;
    default:
      return 0;
  }
}

#endif  // PTI_SRC_API_VIEWS_STATE_H_
