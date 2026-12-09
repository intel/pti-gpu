//==============================================================
// Copyright (C) Intel Corporation
//
// SPDX-License-Identifier: MIT
// =============================================================
#ifndef SRC_VIEW_HELPERS_H_
#define SRC_VIEW_HELPERS_H_

#include <spdlog/spdlog.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>

#include "api_views_state.h"
#include "clock_converter.h"
#include "pti/pti_view.h"
#include "view_record_info.h"

struct ViewState {
  std::atomic<pti_result> state_{pti_result::PTI_SUCCESS};
  void SetState(pti_result s) { state_.store(s); }
  pti_result GetState() const { return state_.load(); }
};

inline ViewState& ViewStateInstance() {
  static ViewState inst;
  return inst;
}

inline std::array<std::atomic<bool>, kPtiViewKindCount> list_of_api_view_state{};

inline void SetApiViewState(pti_view_kind view_kind, bool enabled) {
  if (!IsPtiViewKindValid(view_kind)) {
    SPDLOG_WARN("Invalid or reserved view kind: {}", static_cast<uint32_t>(view_kind));
    return;
  }
  list_of_api_view_state[static_cast<uint32_t>(view_kind)].store(enabled,
                                                                 std::memory_order_release);
  if (const uint8_t bit = ApiViewBit(view_kind); bit != 0) {
    api_report_settings.SetApiView(bit, enabled);
  }
}

inline bool GetApiViewState(pti_view_kind view_kind) {
  if (!IsPtiViewKindValid(view_kind)) {
    SPDLOG_WARN("Invalid or reserved view kind: {}", static_cast<uint32_t>(view_kind));
    return false;
  }
  return list_of_api_view_state[static_cast<uint32_t>(view_kind)].load(std::memory_order_acquire);
}

inline bool IsAnyViewEnabled() {
  for (const auto& state : list_of_api_view_state) {
    if (state.load(std::memory_order_acquire)) {
      return true;
    }
  }
  return false;
}

// True when at least one API view (SYCL, Unified Runtime or Level Zero) is enabled

inline void ApplyClockConversion(ClockConversionStatus status) {
  if (status == ClockConversionStatus::OutOfRange) {
    ViewStateInstance().SetState(pti_result::PTI_ERROR_BAD_TIMESTAMP);
  }
}

#endif  // SRC_VIEW_HELPERS_H_
