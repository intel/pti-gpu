//==============================================================
// Copyright (C) Intel Corporation
//
// SPDX-License-Identifier: MIT
// =============================================================

#ifndef PTI_PC_SAMPLING_KERNEL_HANDLE_RESOLVER_H_
#define PTI_PC_SAMPLING_KERNEL_HANDLE_RESOLVER_H_

#include <level_zero/ze_api.h>
#include <spdlog/spdlog.h>

#include <string>

#include "pti/pti_callback.h"
#include "utils/utils.h"

namespace pti::pc_sampling {

// Controls when PC sampling kernel handles become available. Automatic selects the default
// behavior (currently tracking handles as kernels are created); TrackAsCreated explicitly selects
// that behavior, while TrackAsCalled reserves tracking handles when kernels are called
// (unimplemented).
enum class KernelHandleTrackingMode {
  kAutomatic,
  kTrackAsCreated,
  kTrackAsCalled,
};

inline KernelHandleTrackingMode GetKernelHandleTrackingMode() {
  const std::string mode = ::utils::GetEnv("PTI_PC_SAMPLING_KERNEL_HANDLE_SOURCE");
  if (mode.empty() || mode == "auto") {
    return KernelHandleTrackingMode::kAutomatic;
  }
  if (mode == "track_as_created") {
    return KernelHandleTrackingMode::kTrackAsCreated;
  }
  if (mode == "track_as_called") {
    return KernelHandleTrackingMode::kTrackAsCalled;
  }

  SPDLOG_INFO("Unknown PTI_PC_SAMPLING_KERNEL_HANDLE_SOURCE value '{}'; using automatic", mode);
  return KernelHandleTrackingMode::kAutomatic;
}

inline const char* KernelHandleTrackingModeToString(KernelHandleTrackingMode mode) {
  switch (mode) {
    case KernelHandleTrackingMode::kAutomatic:
      return "auto";
    case KernelHandleTrackingMode::kTrackAsCreated:
      return "track_as_created";
    case KernelHandleTrackingMode::kTrackAsCalled:
      return "track_as_called";
  }
  return "unknown";
}

inline KernelHandleTrackingMode GetEffectiveKernelHandleTrackingMode(
    KernelHandleTrackingMode requested_mode) {
  return requested_mode == KernelHandleTrackingMode::kAutomatic
             ? KernelHandleTrackingMode::kTrackAsCreated
             : requested_mode;
}

// Defined in pti_pc_sampling_internal.h.
inline void RecordKernelInfo(ze_kernel_handle_t kernel, ze_module_handle_t module,
                             ze_device_handle_t device);

/**
 * @brief Records kernel metadata from the kernel-created callback.
 */
class KernelHandleResolver {
 public:
  pti_result Start(KernelHandleTrackingMode mode) {
    mode_ = mode;
    if (mode_ == KernelHandleTrackingMode::kTrackAsCalled) {
      SPDLOG_ERROR("{}: tracking kernel handles when called is not implemented", __FUNCTION__);
      return PTI_ERROR_NOT_IMPLEMENTED;
    }
    callback_domain_ = PTI_CB_DOMAIN_DRIVER_KERNEL_CREATED;
    SPDLOG_INFO("{}: PC sampling kernel handle tracking mode is {}", __FUNCTION__,
                KernelHandleTrackingModeToString(mode_));
    SPDLOG_INFO("{}: tracking handles as kernels are created", __FUNCTION__);

    pti_result result =
        ptiCallbackSubscribe(&callback_subscriber_, &KernelCreatedCallback, nullptr);
    if (result != PTI_SUCCESS) {
      SPDLOG_ERROR("{}: ptiCallbackSubscribe failed with result {}", __FUNCTION__,
                   static_cast<uint32_t>(result));
      Reset();
      return result;
    }

    result = ptiCallbackEnableDomain(callback_subscriber_, callback_domain_, 0, 1);
    if (result != PTI_SUCCESS) {
      SPDLOG_ERROR("{}: ptiCallbackEnableDomain failed with result {}", __FUNCTION__,
                   static_cast<uint32_t>(result));
      const pti_result unsubscribe_result = ptiCallbackUnsubscribe(callback_subscriber_);
      if (unsubscribe_result != PTI_SUCCESS) {
        SPDLOG_ERROR("{}: ptiCallbackUnsubscribe failed with result {}", __FUNCTION__,
                     static_cast<uint32_t>(unsubscribe_result));
      }
      callback_subscriber_ = nullptr;
      Reset();
    }
    return result;
  }

  pti_result Stop() {
    pti_result result = PTI_SUCCESS;
    if (callback_subscriber_ != nullptr) {
      result = ptiCallbackDisableDomain(callback_subscriber_, callback_domain_);
      if (result != PTI_SUCCESS) {
        SPDLOG_ERROR("{}: ptiCallbackDisableDomain failed with result {}", __FUNCTION__,
                     static_cast<uint32_t>(result));
      }

      const pti_result unsubscribe_result = ptiCallbackUnsubscribe(callback_subscriber_);
      if (unsubscribe_result != PTI_SUCCESS) {
        SPDLOG_ERROR("{}: ptiCallbackUnsubscribe failed with result {}", __FUNCTION__,
                     static_cast<uint32_t>(unsubscribe_result));
        if (result == PTI_SUCCESS) {
          result = unsubscribe_result;
        }
      }
      callback_subscriber_ = nullptr;
    }
    Reset();
    return result;
  }

 private:
  static void KernelCreatedCallback(pti_callback_domain domain, pti_api_group_id /*api_group*/,
                                    uint32_t /*api_id*/, pti_backend_ctx_t /*ctx*/, void* cb_data,
                                    void* /*user_data*/, void** /*instance_user_data*/) {
    if (domain != PTI_CB_DOMAIN_DRIVER_KERNEL_CREATED) {
      return;
    }

    auto* data = static_cast<pti_callback_kernel_data*>(cb_data);
    if (data == nullptr) {
      SPDLOG_ERROR("{}: callback data is null", __FUNCTION__);
      return;
    }

    if (data->_phase != PTI_CB_PHASE_API_EXIT || data->_return_code != ZE_RESULT_SUCCESS) {
      return;
    }

    const auto kernel_handle = reinterpret_cast<ze_kernel_handle_t>(data->_device_kernel_handle);
    auto module_handle = reinterpret_cast<ze_module_handle_t>(data->_module_handle);
    auto device_handle = reinterpret_cast<ze_device_handle_t>(data->_device_handle);

    RecordKernelInfo(kernel_handle, module_handle, device_handle);
  }

  void Reset() {
    mode_ = KernelHandleTrackingMode::kAutomatic;
    callback_domain_ = PTI_CB_DOMAIN_INVALID;
  }

  KernelHandleTrackingMode mode_ = KernelHandleTrackingMode::kAutomatic;
  pti_callback_subscriber_handle callback_subscriber_ = nullptr;
  pti_callback_domain callback_domain_ = PTI_CB_DOMAIN_INVALID;
};

}  // namespace pti::pc_sampling

#endif  // PTI_PC_SAMPLING_KERNEL_HANDLE_RESOLVER_H_
