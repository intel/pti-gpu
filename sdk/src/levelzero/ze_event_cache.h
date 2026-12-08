//==============================================================
// Copyright (C) Intel Corporation
//
// SPDX-License-Identifier: MIT
// =============================================================

#ifndef PTI_TOOLS_ZE_TRACER_ZE_EVENT_CACHE_H_
#define PTI_TOOLS_ZE_TRACER_ZE_EVENT_CACHE_H_

#include <level_zero/ze_api.h>
#include <spdlog/spdlog.h>

#include <map>
#include <mutex>
#include <vector>

#include "overhead_kinds.h"
#include "pti_assert.h"

#define EVENT_POOL_SIZE 1024

struct ZeEventInfo {
  ze_event_pool_handle_t pool;
  ze_context_handle_t context;
};

class ZeEventCache {
 public:
  explicit ZeEventCache(ze_event_pool_flags_t flags) : flags_(flags) {}

  ZeEventCache(const ZeEventCache&) = delete;
  ZeEventCache& operator=(const ZeEventCache&) = delete;
  ZeEventCache(ZeEventCache&&) = delete;
  ZeEventCache& operator=(ZeEventCache&&) = delete;

  virtual ~ZeEventCache() {
    // A destructor must not throw: an exception here would call std::terminate(). The lock can
    // throw std::system_error, and the logger can throw from its own error handling.
    try {
      const std::lock_guard<std::mutex> lock(lock_);
      for (auto& value : event_map_) {
        for (auto* event : value.second) {
          ze_result_t status = ZE_RESULT_SUCCESS;
          {
            overhead::ScopedOverheadCollector overhead(zeEventDestroy_id);
            status = zeEventDestroy(event);
          }
          if (status != ZE_RESULT_SUCCESS) {
            SPDLOG_INFO("zeEventDestroy failed with status: {:x}", static_cast<uint32_t>(status));
          }
        }
      }
      for (auto& value : event_pools_) {
        for (auto* pool : value.second) {
          ze_result_t status = ZE_RESULT_SUCCESS;
          {
            overhead::ScopedOverheadCollector overhead(zeEventPoolDestroy_id);
            status = zeEventPoolDestroy(pool);
          }
          if (status != ZE_RESULT_SUCCESS) {
            SPDLOG_INFO("zeEventPoolDestroy failed with status: {:x}",
                        static_cast<uint32_t>(status));
          }
        }
      }
    } catch (...) {
      // Nothing to do: PTI is a library, so it does not print to the application's output, and the
      // logger itself may be the cause. A failed destroy is logged in the try block above.
    }
  }

  bool QueryEvent(ze_event_handle_t event) {
    if (event == nullptr) {
      return false;
    }

    const std::lock_guard<std::mutex> lock(lock_);
    auto info = event_info_map_.find(event);
    if (info == event_info_map_.end()) {
      return false;
    }

    return true;
  }

  ze_event_handle_t GetEvent(ze_context_handle_t context) {
    PTI_ASSERT(context != nullptr);
    const std::lock_guard<std::mutex> lock(lock_);
    ze_event_handle_t event = nullptr;

    auto result = event_map_.find(context);
    if (result == event_map_.end()) {
      result = event_map_.emplace(std::make_pair(context, std::vector<ze_event_handle_t>())).first;
    }

    if (result->second.empty()) {
      ze_result_t status = ZE_RESULT_SUCCESS;

      ze_event_pool_flags_t flags = ZE_EVENT_POOL_FLAG_HOST_VISIBLE | flags_;
      ze_event_pool_desc_t pool_desc = {ZE_STRUCTURE_TYPE_EVENT_POOL_DESC, nullptr, flags,
                                        EVENT_POOL_SIZE};
      ze_event_pool_handle_t pool = nullptr;
      overhead::Init();
      status = zeEventPoolCreate(context, &pool_desc, 0, nullptr, &pool);
      overhead_fini(zeEventPoolCreate_id);
      PTI_ASSERT(status == ZE_RESULT_SUCCESS);

      auto pool_iter = event_pools_.find(context);
      if (pool_iter == event_pools_.end()) {
        pool_iter =
            event_pools_.emplace(std::make_pair(context, std::vector<ze_event_pool_handle_t>()))
                .first;
      }
      pool_iter->second.push_back(pool);

      for (uint32_t i = 0; i < EVENT_POOL_SIZE; i++) {
        ze_event_desc_t event_desc = {ZE_STRUCTURE_TYPE_EVENT_DESC, nullptr, i,
                                      ZE_EVENT_SCOPE_FLAG_HOST, ZE_EVENT_SCOPE_FLAG_HOST};
        overhead::Init();
        status = zeEventCreate(pool, &event_desc, &event);
        overhead_fini(zeEventCreate_id);
        PTI_ASSERT(status == ZE_RESULT_SUCCESS);

        PTI_ASSERT(event_info_map_.count(event) == 0);
        event_info_map_[event] = context;
        result->second.push_back(event);
      }
    }

    event = result->second.back();
    result->second.pop_back();
    /* on Windows with oneAPI 2025.3.1 zeEventQueryStatus returned ZE_SUCCESS - not sure why,
    // although this check is redundant and could be omitted
    overhead::Init();
    PTI_ASSERT(zeEventQueryStatus(event) == ZE_RESULT_NOT_READY);
    overhead_fini(zeEventQueryStatus_id);
    */
    return event;
  }

  void ResetEvent(ze_event_handle_t event) {
    if (event == nullptr) {
      return;
    }
    const std::lock_guard<std::mutex> lock(lock_);

    auto info = event_info_map_.find(event);
    if (info != event_info_map_.end()) {
      overhead::Init();
      ze_result_t status = zeEventHostReset(event);
      overhead_fini(zeEventHostReset_id);
      PTI_ASSERT(status == ZE_RESULT_SUCCESS);
    }
  }

  void ReleaseEvent(ze_event_handle_t event) {
    if (event == nullptr) {
      return;
    }
    const std::lock_guard<std::mutex> lock(lock_);

    // get context by event
    auto info = event_info_map_.find(event);
    if (info == event_info_map_.end()) {
      return;
    }

    // event vector by the context
    auto result = event_map_.find(info->second);
    PTI_ASSERT(result != event_map_.end());
    if (result != event_map_.end()) {
      overhead::Init();
      ze_result_t status = zeEventHostReset(event);
      overhead_fini(zeEventHostReset_id);
      PTI_ASSERT(status == ZE_RESULT_SUCCESS);
      // returning event to vector of available events
      result->second.push_back(event);
    }
  }

  void ReleaseContext(ze_context_handle_t context) {
    PTI_ASSERT(context != nullptr);
    const std::lock_guard<std::mutex> lock(lock_);

    // all events in the context should already be released
    auto result = event_map_.find(context);
    if (result != event_map_.end()) {
      auto iter = event_pools_.find(context);
      if (iter != event_pools_.end()) {
        if (result->second.size() == (EVENT_POOL_SIZE * iter->second.size())) {
          for (auto* event : result->second) {
            ze_result_t status = ZE_RESULT_SUCCESS;
            overhead::Init();
            status = zeEventDestroy(event);
            overhead_fini(zeEventDestroy_id);
            PTI_ASSERT(status == ZE_RESULT_SUCCESS);
            event_info_map_.erase(event);
          }

          event_map_.erase(result);

          for (auto* pool : iter->second) {
            ze_result_t status = ZE_RESULT_SUCCESS;
            overhead::Init();
            status = zeEventPoolDestroy(pool);
            overhead_fini(zeEventPoolDestroy_id);
            PTI_ASSERT(status == ZE_RESULT_SUCCESS);
          }
          event_pools_.erase(iter);
        }
      }
    }
  }

 private:
  ze_event_pool_flags_t flags_ = 0;
  std::map<ze_context_handle_t, std::vector<ze_event_handle_t> > event_map_;
  std::map<ze_event_handle_t, ze_context_handle_t> event_info_map_;
  std::map<ze_context_handle_t, std::vector<ze_event_pool_handle_t> > event_pools_;
  std::mutex lock_;
};

#endif  // PTI_TOOLS_ZE_TRACER_ZE_EVENT_CACHE_H_
