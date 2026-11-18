// Copyright (C) Intel Corporation
// SPDX-License-Identifier: MIT

#pragma once

#include <cstdlib>
#include <map>
#include <set>

namespace collector_cleanup_regression {

inline void Check(bool condition, const char* message) {
  if (!condition) {
    std::cerr << "[ERROR] collector cleanup regression: " << message << std::endl;
    __builtin_trap();
  }
}

struct State {
  uintptr_t next = 0x10000;
  std::map<ze_event_handle_t, ze_event_pool_handle_t> events;
  std::set<ze_event_pool_handle_t> pools;
  std::set<zet_metric_query_handle_t> queries;
  std::map<void*, ze_context_handle_t> allocations;
  ze_event_handle_t blocked = nullptr;
};

inline State* active = nullptr;

template <typename T>
struct Override {
  T& slot;
  T original;
  Override(T& slot, T replacement) : slot(slot), original(slot) { slot = replacement; }
  Override(const Override&) = delete;
  Override& operator=(const Override&) = delete;
  Override(Override&&) = delete;
  Override& operator=(Override&&) = delete;
  ~Override() { slot = original; }
};

inline ze_result_t zeDriverGet(uint32_t* count, ze_driver_handle_t*) {
  *count = 0;
  return ZE_RESULT_SUCCESS;
}
inline ze_result_t zeEventCreate(ze_event_pool_handle_t pool, const ze_event_desc_t*,
                                 ze_event_handle_t* event) {
  Check(active->pools.count(pool), "event created in an unknown pool");
  *event = reinterpret_cast<ze_event_handle_t>(++active->next);
  active->events.emplace(*event, pool);
  return ZE_RESULT_SUCCESS;
}
inline ze_result_t zeEventDestroy(ze_event_handle_t event) {
  Check(active->events.erase(event) == 1, "event released twice");
  return ZE_RESULT_SUCCESS;
}
inline ze_result_t zeEventPoolDestroy(ze_event_pool_handle_t pool) {
  Check(active->pools.erase(pool) == 1, "pool released twice");
  return ZE_RESULT_SUCCESS;
}
inline ze_result_t zeEventGetEventPool(ze_event_handle_t event, ze_event_pool_handle_t* pool) {
  Check(active->events.count(event), "access to a retired event");
  *pool = active->events.at(event);
  return ZE_RESULT_SUCCESS;
}
inline ze_result_t zeEventHostSignal(ze_event_handle_t event) {
  Check(active->events.count(event), "signal of a retired event");
  return ZE_RESULT_SUCCESS;
}
inline ze_result_t zeEventHostReset(ze_event_handle_t event) {
  Check(active->events.count(event), "reset of a retired event");
  return ZE_RESULT_SUCCESS;
}
inline ze_result_t zeEventHostSynchronize(ze_event_handle_t event, uint64_t) {
  Check(active->events.count(event), "wait on a retired event");
  return event == active->blocked ? ZE_RESULT_NOT_READY : ZE_RESULT_SUCCESS;
}
inline ze_result_t zeMemFree(ze_context_handle_t context, void* memory) {
  auto it = active->allocations.find(memory);
  Check(it != active->allocations.end() && it->second == context,
        "timestamp memory freed twice or with the replacement context");
  active->allocations.erase(it);
  std::free(memory);
  return ZE_RESULT_SUCCESS;
}
inline ze_result_t zetMetricQueryDestroy(zet_metric_query_handle_t query) {
  Check(active->queries.erase(query) == 1, "query destroyed twice");
  return ZE_RESULT_SUCCESS;
}

struct Hooks {
#define HOOK(name) Override<decltype(ZE_FUNC(name))> name##_hook{ZE_FUNC(name), &name}
  HOOK(zeDriverGet);
  HOOK(zeEventCreate);
  HOOK(zeEventDestroy);
  HOOK(zeEventPoolDestroy);
  HOOK(zeEventGetEventPool);
  HOOK(zeEventHostSignal);
  HOOK(zeEventHostReset);
  HOOK(zeEventHostSynchronize);
  HOOK(zeMemFree);
  HOOK(zetMetricQueryDestroy);
#undef HOOK
};

inline void SeedContext(ZeCollector& collector, ze_context_handle_t context) {
  auto pool = reinterpret_cast<ze_event_pool_handle_t>(++active->next);
  active->pools.insert(pool);
  collector.event_cache_.event_pools_[context].push_back(pool);
  for (uint32_t i = 0; i < 16; ++i) {
    ze_event_handle_t event;
    collector_cleanup_regression::zeEventCreate(pool, nullptr, &event);
    collector.event_cache_.event_info_map_[event] = {context, i};
    collector.event_cache_.event_map_[context].push_back(event);
  }
}

inline void* AllocateTimestamp(ze_context_handle_t context) {
  void* memory = std::calloc(1, sizeof(ze_kernel_timestamp_result_t));
  Check(memory != nullptr, "timestamp allocation failed");
  active->allocations.emplace(memory, context);
  return memory;
}

inline zet_metric_query_handle_t SeedRecorded(ZeCollector& collector, ZeCommandList& list) {
  auto* command = new ZeCommand{};
  command->event_ = collector.event_cache_.GetEvent(list.context_);
  list.commands_.push_back(command);
  auto* query = new ZeCommandMetricQuery{};
  query->metric_query_event_ = collector.event_cache_.GetEvent(list.context_);
  query->metric_query_ = reinterpret_cast<zet_metric_query_handle_t>(++active->next);
  active->queries.insert(query->metric_query_);
  ZeMetricQueryPoolKey key{list.context_, list.device_, nullptr};
  collector.query_pools_.query_pool_map_[query->metric_query_] = key;
  collector.query_pools_.free_pool_.try_emplace(key);
  list.metric_queries_.push_back(query);
  list.timestamps_on_event_reset_.push_back(
      static_cast<ze_kernel_timestamp_result_t*>(AllocateTimestamp(list.context_)));
  list.device_global_timestamps_.push_back(
      static_cast<uint64_t*>(AllocateTimestamp(list.context_)));
  list.timestamps_on_commands_completion_ =
      static_cast<ze_kernel_timestamp_result_t*>(AllocateTimestamp(list.context_));
  list.num_timestamps_ = 1;
  list.num_timestamps_on_event_reset_ = 1;
  list.num_device_global_timestamps_ = 1;
  list.index_timestamps_on_event_reset_.push_back(0);
  list.index_timestamps_on_commands_completion_.push_back(0);
  return query->metric_query_;
}

inline void Run() {
  State state;
  active = &state;
  {
    Hooks hooks;
    CollectorOptions options{};
    options.kernel_tracing = true;
    std::string directory;
    {
      ZeCollector collector(options, nullptr, nullptr, nullptr, directory, false);
      auto old_context = reinterpret_cast<ze_context_handle_t>(1);
      auto new_context = reinterpret_cast<ze_context_handle_t>(2);
      auto device = reinterpret_cast<ze_device_handle_t>(3);
      auto handle = reinterpret_cast<ze_command_list_handle_t>(4);
      SeedContext(collector, old_context);
      SeedContext(collector, new_context);

      auto create = [&](ze_command_list_handle_t h, ze_context_handle_t context) {
        collector.CreateCommandList(h, context, device, 0, 0, false, false);
      };
      auto enter_destroy = [&](ze_command_list_handle_t h, void*& cookie) {
        ze_command_list_destroy_params_t params{&h};
        ZeCollector::zeCommandListDestroyOnEnter(&params, ZE_RESULT_SUCCESS, &collector, &cookie);
      };
      auto exit_destroy = [&](ze_command_list_handle_t h, void*& cookie, ze_result_t result) {
        ze_command_list_destroy_params_t params{&h};
        ZeCollector::zeCommandListDestroyOnExit(&params, result, &collector, &cookie);
      };
      auto destroy = [&](ze_command_list_handle_t h) {
        void* cookie = nullptr;
        enter_destroy(h, cookie);
        exit_destroy(h, cookie, ZE_RESULT_SUCCESS);
      };

      create(handle, old_context);
      auto* old = collector.command_lists_.at(handle);
      auto query = SeedRecorded(collector, *old);
      auto old_event = old->commands_.front()->event_;
      old->pending_graph_capture_ = new ZeGraph;
      old->pending_graph_capture_->commands_.push_back(new ZeCommand{});
      old->graph_capture_target_ = old->pending_graph_capture_;
      old->graph_capturing_ = true;
      void* old_destroy = nullptr;
      enter_destroy(handle, old_destroy);

      // Reuse can be observed before the old native destroy's exit callback.
      create(handle, new_context);
      auto* replacement = collector.command_lists_.at(handle);
      Check(replacement->commands_.empty() && replacement->metric_queries_.empty(),
            "reused handle retained recorded descriptors");
      Check(state.allocations.empty() && !state.events.count(old_event),
            "reused handle retained timestamp memory or an event");
      Check(!replacement->graph_capturing_ && replacement->graph_capture_target_ == nullptr &&
                replacement->pending_graph_capture_ == nullptr, "capture state survived reuse");
      auto& returned = collector.query_pools_.free_pool_.at({old_context, device, nullptr});
      Check(std::count(returned.begin(), returned.end(), query) == 1, "query not returned exactly once");
      exit_destroy(handle, old_destroy, ZE_RESULT_SUCCESS);
      Check(collector.command_lists_.count(handle) == 1, "old destroy erased replacement");

      void* failed_destroy = nullptr;
      enter_destroy(handle, failed_destroy);
      exit_destroy(handle, failed_destroy, ZE_RESULT_ERROR_UNKNOWN);
      Check(collector.command_lists_.at(handle) == replacement, "failed destroy erased live state");
      SeedRecorded(collector, *replacement);
      collector.ResetCommandList(handle);
      Check(replacement->commands_.empty() && replacement->metric_queries_.empty(),
            "reset retained recorded descriptors");
      Check(state.allocations.size() == 2 && replacement->device_global_timestamps_.size() == 1,
            "reset lost ownership of cached timestamp slices");
      destroy(handle);
      Check(state.allocations.empty(), "destroy leaked cached timestamp slices");

      create(handle, old_context);
      old = collector.command_lists_.at(handle);
      SeedRecorded(collector, *old);
      state.blocked = old->timestamp_event_to_signal_;
      create(handle, new_context);
      Check(old->context_ == old_context && state.allocations.size() == 3,
            "pending old state was overwritten or freed");
      state.blocked = nullptr;
      auto other = reinterpret_cast<ze_command_list_handle_t>(5);
      create(other, new_context);
      Check(state.allocations.empty(), "completed retired state was not reclaimed");
      destroy(handle);
      destroy(other);
    }
    Check(state.events.empty() && state.pools.empty() && state.queries.empty(),
          "native resource cache retained or duplicated handles");
  }
  active = nullptr;
}

}  // namespace collector_cleanup_regression
