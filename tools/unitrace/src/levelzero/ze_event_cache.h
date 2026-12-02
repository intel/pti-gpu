//==============================================================
// Copyright (C) Intel Corporation
//
// SPDX-License-Identifier: MIT
// =============================================================

#ifndef PTI_TOOLS_ZE_TRACER_ZE_EVENT_CACHE_H_
#define PTI_TOOLS_ZE_TRACER_ZE_EVENT_CACHE_H_

#include <map>
#include <mutex>
#include <shared_mutex>
#include <vector>

#include "ze_loader.h"

#define EVENT_POOL_SIZE  1024

struct ZeEventInfo {
  ze_event_pool_handle_t pool;
  ze_context_handle_t context;
};

class ZeEventCache {
 public:
  ZeEventCache(ze_event_pool_flags_t flags) : flags_(flags) {}

  ZeEventCache(const ZeEventCache& that) = delete;

  ZeEventCache& operator=(const ZeEventCache& that) = delete;

  ~ZeEventCache() {
#ifdef _WIN32
    // on Windows, it is very possible that L0 has been unloaded or is being unloaded at this point and L0 calls may have undefined behavior
    // hence skipping all destroy calls and returning early.
    return;
#else /* _WIN32 */
    bool destroyed = true;
    const std::lock_guard<std::shared_mutex> lock(lock_);

    for (auto& value : event_map_) {
      for (auto event : value.second) {
        ze_result_t status = ZE_RESULT_SUCCESS;
        status = ZE_FUNC(zeEventDestroy)(event);
        if (status != ZE_RESULT_SUCCESS) {
          destroyed = false;
        }
      }
    }
    for (auto& value : cb_free_events_) {
      for (auto event : value.second) {
        if (ZE_FUNC(zeEventDestroy)(event) != ZE_RESULT_SUCCESS) {
          destroyed = false;
        }
      }
    }
    for (auto& value : cb_in_use_events_) {
      if (ZE_FUNC(zeEventDestroy)(value.first) != ZE_RESULT_SUCCESS) {
        destroyed = false;
      }
    }
    if (!destroyed) {
      std::cerr << "[WARNING] Event in event cache is not destroyed" << std::endl;
    }
    destroyed = true;
    for (auto& value : event_pools_) {
      for (auto pool : value.second) {
        ze_result_t status = ZE_FUNC(zeEventPoolDestroy)(pool);
        if (status != ZE_RESULT_SUCCESS) {
          destroyed = false;
        }
      }
    }
    if (!destroyed) {
      std::cerr << "[WARNING] Event pool in event cache is not destroyed" << std::endl;
    }
#endif /* _WIN32 */
  }

  bool QueryEvent(ze_event_handle_t event) {
    if (event == nullptr) {
      return false;
    }

    // True if the event was allocated from this cache's event pools.
    std::shared_lock<std::shared_mutex> lock(lock_);
    return event_info_map_.find(event) != event_info_map_.end();
  }


  ze_event_handle_t GetEvent(ze_context_handle_t context) {
    if (context == nullptr) {
      return nullptr;
    }

    ze_event_handle_t event = nullptr;

    const std::lock_guard<std::shared_mutex> lock(lock_);

    auto result = event_map_.find(context);
    if (result == event_map_.end()) {
      result = event_map_.emplace(
          std::make_pair(context, std::vector<ze_event_handle_t>())).first;
    }

    if (result->second.empty()) {
      ze_result_t status = ZE_RESULT_SUCCESS;

      ze_event_pool_flags_t flags = ZE_EVENT_POOL_FLAG_HOST_VISIBLE | flags_;
      ze_event_pool_desc_t pool_desc = {
          ZE_STRUCTURE_TYPE_EVENT_POOL_DESC,
          nullptr, flags, EVENT_POOL_SIZE};
      ze_event_pool_handle_t pool = nullptr;
      status = ZE_FUNC(zeEventPoolCreate)(context, &pool_desc, 0, nullptr, &pool);
      UNITRACE_ASSERT(status == ZE_RESULT_SUCCESS);

      auto pool_iter = event_pools_.find(context);
      if (pool_iter == event_pools_.end()) {
        pool_iter = event_pools_.emplace(std::make_pair(context, std::vector<ze_event_pool_handle_t>())).first;
      }
      pool_iter->second.push_back(pool);

      for (uint32_t i = 0; i < EVENT_POOL_SIZE; i++) {
        ze_event_desc_t event_desc = {
            ZE_STRUCTURE_TYPE_EVENT_DESC,
            nullptr,
            i,
            ZE_EVENT_SCOPE_FLAG_HOST,
            ZE_EVENT_SCOPE_FLAG_HOST};
        status = ZE_FUNC(zeEventCreate)(pool, &event_desc, &event);
        UNITRACE_ASSERT(status == ZE_RESULT_SUCCESS);

        UNITRACE_ASSERT(event_info_map_.count(event) == 0);
        event_info_map_.insert({event, std::make_pair(context, i)});
        result->second.push_back(event);
      }
    }

    event = result->second.back();
    result->second.pop_back();

    //UNITRACE_ASSERT(ZE_FUNC(zeEventQueryStatus)(event) == ZE_RESULT_NOT_READY);

    return event;
  }

  // Returns a counter-based event with device timestamps for a command on an
  // in-order immediate list, or nullptr if it cannot be created. Unlike regular
  // events, its timestamps can be read from the host cheaply, also after a graph
  // replay, and it never needs a reset. GRAPH_EXTERNAL is required to query it
  // from the host when the command is captured into a graph.
  ze_event_handle_t GetCounterBasedEvent(ze_context_handle_t context, ze_device_handle_t device) {
    if (context == nullptr || device == nullptr) {
      return nullptr;
    }

    const std::lock_guard<std::shared_mutex> lock(lock_);

    auto& free_events = cb_free_events_[{context, device}];
    if (!free_events.empty()) {
      ze_event_handle_t event = free_events.back();
      free_events.pop_back();
      cb_in_use_events_.insert({event, {context, device}});
      return event;
    }

    ze_event_counter_based_desc_t desc = {
        ZE_STRUCTURE_TYPE_EVENT_COUNTER_BASED_DESC,
        nullptr,
        ZE_EVENT_COUNTER_BASED_FLAG_IMMEDIATE | ZE_EVENT_COUNTER_BASED_FLAG_NON_IMMEDIATE |
            ZE_EVENT_COUNTER_BASED_FLAG_HOST_VISIBLE | ZE_EVENT_COUNTER_BASED_FLAG_DEVICE_TIMESTAMP |
            ZE_EVENT_COUNTER_BASED_FLAG_GRAPH_EXTERNAL,
        ZE_EVENT_SCOPE_FLAG_HOST,
        ZE_EVENT_SCOPE_FLAG_HOST};
    ze_event_handle_t event = nullptr;
    if (ZE_FUNC(zeEventCounterBasedCreate)(context, device, &desc, &event) != ZE_RESULT_SUCCESS) {
      return nullptr;
    }
    cb_in_use_events_.insert({event, {context, device}});
    return event;
  }

  void ResetEvent(ze_event_handle_t event) {
    if (event == nullptr) {
      return;
    }

    const std::lock_guard<std::shared_mutex> lock(lock_);

    // Counter-based events cannot be reset and do not need it.
    if (cb_in_use_events_.count(event) != 0) {
      return;
    }

    auto info = event_info_map_.find(event);
    if (info != event_info_map_.end()) {
      ze_result_t status = ZE_FUNC(zeEventHostReset)(event);
      UNITRACE_ASSERT(status == ZE_RESULT_SUCCESS);
    }
  }

  void ReleaseEvent(ze_event_handle_t event) {
    if (event == nullptr) {
      return;
    }

    const std::lock_guard<std::shared_mutex> lock(lock_);

    auto cb_in_use = cb_in_use_events_.find(event);
    if (cb_in_use != cb_in_use_events_.end()) {
      cb_free_events_[cb_in_use->second].push_back(event);
      cb_in_use_events_.erase(cb_in_use);
      return;
    }

    auto info = event_info_map_.find(event);
    if (info == event_info_map_.end()) {
      return;
    }

    auto result = event_map_.find(info->second.first);
    UNITRACE_ASSERT(result != event_map_.end());
    if (result != event_map_.end()) {
      // Workaround for a Level Zero bug in the V2 adapter.
      // Idea is to create new event from same event pool at same index. Destroy the old event and update the map.

      // Find event pool and index where old event was create
      uint32_t event_pool_index = info->second.second;
      auto context = info->second.first;

      ze_event_pool_handle_t pool;
      auto status = ZE_FUNC(zeEventGetEventPool)(event, &pool);
      UNITRACE_ASSERT(status == ZE_RESULT_SUCCESS);

      // destroy old event
      status = ZE_FUNC(zeEventDestroy)(event);
      UNITRACE_ASSERT(status == ZE_RESULT_SUCCESS);

      // create new event
      ze_event_handle_t new_event;
      ze_event_desc_t event_desc = {
          ZE_STRUCTURE_TYPE_EVENT_DESC,
          nullptr,
          event_pool_index,
          ZE_EVENT_SCOPE_FLAG_HOST,
          ZE_EVENT_SCOPE_FLAG_HOST};
      status = ZE_FUNC(zeEventCreate)(pool, &event_desc, &new_event);
      UNITRACE_ASSERT(status == ZE_RESULT_SUCCESS);

      // Update event info map
      event_info_map_.erase(event);
      event_info_map_.insert({new_event,std::make_pair(context, event_pool_index)});
      result->second.push_back(new_event);
    }
  }

  void ReleaseContext(ze_context_handle_t context) {
    if (context == nullptr) {
      return;
    }

    const std::lock_guard<std::shared_mutex> lock(lock_);

    // Free counter-based events of the context are not referenced by any
    // command and can be destroyed. Events still in use are destroyed once
    // they are released, or by the destructor.
    for (auto it = cb_free_events_.begin(); it != cb_free_events_.end();) {
      if (it->first.first != context) {
        ++it;
        continue;
      }
      for (auto event : it->second) {
        ze_result_t status = ZE_FUNC(zeEventDestroy)(event);
        UNITRACE_ASSERT(status == ZE_RESULT_SUCCESS);
      }
      it = cb_free_events_.erase(it);
    }

    // all events in the context should already be released
    auto result = event_map_.find(context);
    if (result != event_map_.end()) {
      auto iter = event_pools_.find(context);
      if (iter != event_pools_.end()) {
        if (result->second.size() == (EVENT_POOL_SIZE * iter->second.size())) {
          for (auto event : result->second) {
            ze_result_t status = ZE_RESULT_SUCCESS;
            status = ZE_FUNC(zeEventDestroy)(event);
            UNITRACE_ASSERT(status == ZE_RESULT_SUCCESS);
            event_info_map_.erase(event);
          }

          event_map_.erase(result);

          for (auto pool: iter->second) {
            ze_result_t status = ZE_RESULT_SUCCESS;
            status = ZE_FUNC(zeEventPoolDestroy)(pool);
            UNITRACE_ASSERT(status == ZE_RESULT_SUCCESS);
          }
          event_pools_.erase(iter);
        }
      }
    }
  }


 private:
  ze_event_pool_flags_t flags_ = 0;
  std::map<ze_context_handle_t, std::vector<ze_event_handle_t> > event_map_;
  std::map<ze_event_handle_t, std::pair<ze_context_handle_t, uint32_t>> event_info_map_;
  std::map<ze_context_handle_t, std::vector<ze_event_pool_handle_t> > event_pools_;
  // Counter-based timing events: free ones per (context, device), and in-use
  // ones with the (context, device) they return to when released.
  std::map<std::pair<ze_context_handle_t, ze_device_handle_t>, std::vector<ze_event_handle_t>> cb_free_events_;
  std::map<ze_event_handle_t, std::pair<ze_context_handle_t, ze_device_handle_t>> cb_in_use_events_;
  std::shared_mutex lock_;
};

#endif // PTI_TOOLS_ZE_TRACER_ZE_EVENT_CACHE_H_
