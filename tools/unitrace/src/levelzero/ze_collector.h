//==============================================================
// Copyright (C) Intel Corporation
//
// SPDX-License-Identifier: MIT
// =============================================================

#ifndef PTI_TOOLS_UNITRACE_LEVEL_ZERO_COLLECTOR_H_
#define PTI_TOOLS_UNITRACE_LEVEL_ZERO_COLLECTOR_H_

#include <chrono>
#include <atomic>
#include <iomanip>
#include <iostream>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <set>
#include <string>
#include <type_traits>
#include <vector>
#include <cmath>
#include <fstream>
#include <sstream>

#if !defined(_WIN32) && (defined(__gnu_linux__) || defined(__unix__))
#include <dlfcn.h>
#endif /* !defined(_WIN32) && (defined(__gnu_linux__) || defined(__unix__)) */

#include <level_zero/ze_api.h>
#include <level_zero/layers/zel_tracing_api.h>
#include <level_zero/layers/zel_tracing_register_cb.h>

#include "utils/utils.h"
#include "ze_event_cache.h"
#include "utils_ze.h"
#include "collector_options.h"
#include "unikernel.h"
#include "unitimer.h"
#include "unicontrol.h"
#include "unimemory.h"

#include "ze_loader.h"
#include "common_header.gen"
#include "logger_factory.h"
#include "ze_metrics_config.h"

struct ZeMetricQueryPoolKey {
  ze_context_handle_t context_;
  ze_device_handle_t device_;
  zet_metric_group_handle_t group_;
};

struct ZeMetricQueryPoolKeyCompare {
  bool operator()(const ZeMetricQueryPoolKey& lhs, const ZeMetricQueryPoolKey& rhs) const {
    if (lhs.context_ < rhs.context_) {
      return true;
    }
    if (lhs.context_ == rhs.context_) {
      if (lhs.device_ < rhs.device_) {
        return true;
      }
      if (lhs.device_ == rhs.device_) {
        return (lhs.group_ < rhs.group_);
      }
    }
    return false;
  }
};

struct ZeMetricQueryPools {
  // 64 rather than 128, to save memory
  constexpr static uint32_t pool_size_ = 64;
  std::mutex query_pool_mutex_;
  std::map<zet_metric_query_handle_t, ZeMetricQueryPoolKey> query_pool_map_;
  std::map<ZeMetricQueryPoolKey, std::vector<zet_metric_query_handle_t>, ZeMetricQueryPoolKeyCompare> free_pool_;
  std::vector<zet_metric_query_pool_handle_t> pools_;

  ZeMetricQueryPools() {}

  ZeMetricQueryPools(const struct ZeMetricQueryPools& that) = delete;

  ZeMetricQueryPools& operator=(const struct ZeMetricQueryPools& that) = delete;

  ~ZeMetricQueryPools() {
#ifdef _WIN32
    // on Windows, it is very possible that L0 has been unloaded or is being unloaded at this point and L0 calls may have undefined behavior
    // hence skipping all destroy calls and returning early.
    return;
#else /* _WIN32 */
    ze_result_t status;

    const std::lock_guard<std::mutex> lock(query_pool_mutex_);
    for (auto it = query_pool_map_.begin(); it != query_pool_map_.end(); it++) {
      status = ZE_FUNC(zetMetricQueryDestroy)(it->first);
      if (status != ZE_RESULT_SUCCESS) {
        std::cerr << "[WARNING] Failed to destroy metric query (status = 0x" << std::hex << status << std::dec << ")" << std::endl;
      }
    }
    query_pool_map_.clear();

    for (auto it = pools_.begin(); it != pools_.end(); it++) {
      status = ZE_FUNC(zetMetricQueryPoolDestroy)(*it);
      if (status != ZE_RESULT_SUCCESS) {
        std::cerr << "[WARNING] Failed to destroy metric query pool (status = 0x" << std::hex << status << std::dec << ")" << std::endl;
      }
    }

    pools_.clear();

    free_pool_.clear();
#endif /* _WIN32 */
  }

  zet_metric_query_handle_t
  GetQuery(ze_context_handle_t context, ze_device_handle_t device, zet_metric_group_handle_t group) {
    ze_result_t status;
    zet_metric_query_handle_t query;

    const std::lock_guard<std::mutex> lock(query_pool_mutex_);
    auto it = free_pool_.find({context, device, group});
    if (it == free_pool_.end()) {
      // no pools created

      zet_metric_query_pool_desc_t desc = {ZET_STRUCTURE_TYPE_METRIC_QUERY_POOL_DESC, nullptr, ZET_METRIC_QUERY_POOL_TYPE_PERFORMANCE, pool_size_};
      zet_metric_query_pool_handle_t pool;

      status = ZE_FUNC(zetMetricQueryPoolCreate)(context, device, group, &desc, &pool);
      if (status != ZE_RESULT_SUCCESS) {
        std::cerr << "[ERROR] Failed to create metric query pool (status = 0x" << std::hex << status << std::dec << ")" << std::endl;
        _Exit(-1);  // immediately exit
      }
      pools_.push_back(pool);

      std::vector<zet_metric_query_handle_t> queries;
      for (uint32_t i = 0; i < pool_size_ - 1; i++) {
        status = ZE_FUNC(zetMetricQueryCreate)(pool, i, &query);
        if (status != ZE_RESULT_SUCCESS) {
          std::cerr << "[ERROR] Failed to create metric query (status = 0x" << std::hex << status << std::dec << ")" << std::endl;
          _Exit(-1);  // exit immediately
        }
        queries.push_back(query);
        query_pool_map_.insert({query, {context, device, group}});
      }
      status = ZE_FUNC(zetMetricQueryCreate)(pool, pool_size_ - 1, &query);
      if (status != ZE_RESULT_SUCCESS) {
        std::cerr << "[ERROR] Failed to create metric query (status = 0x" << std::hex << status << std::dec << ")" << std::endl;
        _Exit(-1);  // exit immediately
      }
      query_pool_map_.insert({query, {context, device, group}});

      free_pool_.insert({{context, device, group}, std::move(queries)});
    }
    else {
      if (it->second.size() == 0) {
        // no free queries, create a new pool

        zet_metric_query_pool_desc_t desc = {ZET_STRUCTURE_TYPE_METRIC_QUERY_POOL_DESC, nullptr, ZET_METRIC_QUERY_POOL_TYPE_PERFORMANCE, pool_size_};
        zet_metric_query_pool_handle_t pool;

        status = ZE_FUNC(zetMetricQueryPoolCreate)(context, device, group, &desc, &pool);
        if (status != ZE_RESULT_SUCCESS) {
          std::cerr << "[ERROR] Failed to create metric query pool (status = 0x" << std::hex << status << std::dec << ")" << std::endl;
          _Exit(-1);  // immediately exit
        }
        pools_.push_back(pool);

        for (uint32_t i = 0; i < pool_size_ - 1; i++) {
          status = ZE_FUNC(zetMetricQueryCreate)(pool, i, &query);
          if (status != ZE_RESULT_SUCCESS) {
            std::cerr << "[ERROR] Failed to create metric query (status = 0x" << std::hex << status << std::dec << ")" << std::endl;
            _Exit(-1);  // exit immediately
          }
          it->second.push_back(query);
          query_pool_map_.insert({query, {context, device, group}});
        }
        status = ZE_FUNC(zetMetricQueryCreate)(pool, pool_size_ - 1, &query);
        if (status != ZE_RESULT_SUCCESS) {
          std::cerr << "[ERROR] Failed to create metric query (status = 0x" << std::hex << status << std::dec << ")" << std::endl;
          _Exit(-1);  // exit immediately
        }
        query_pool_map_.insert({query, {context, device, group}});
      }
      else {
        query = it->second.back();
        it->second.pop_back();
      }
    }

    return query;
  }

  void
  PutQuery(zet_metric_query_handle_t query) {
    if (query == nullptr) {
      return;
    }

    const std::lock_guard<std::mutex> lock(query_pool_mutex_);
    auto it = query_pool_map_.find(query);
    if (it == query_pool_map_.end()) {
      return;
    }
    auto it2 = free_pool_.find(it->second);
    UNITRACE_ASSERT(it2 != free_pool_.end());
    it2->second.push_back(query);
  }

  void
  ResetQuery(zet_metric_query_handle_t query) {
    const std::lock_guard<std::mutex> lock(query_pool_mutex_);
    if (query_pool_map_.find(query) == query_pool_map_.end()) {
      return;
    }
    ze_result_t status = ZE_FUNC(zetMetricQueryReset)(query);
    if (status != ZE_RESULT_SUCCESS) {
      std::cerr << "[ERROR] Failed to reset metric query (status = 0x" << std::hex << status << std::dec << ")" << std::endl;
      _Exit(-1);  // exit immediately
    }
  }
};

struct ZeInstanceData {
  uint64_t start_time_host;  // in ns
  uint64_t timestamp_host;  // in ns
  uint64_t timestamp_device;  // in ticks
  uint64_t kid;  // passing kid from enter callback to exit callback

  // These used in Append commands
  zet_metric_query_handle_t query_; // Appended command query handle
  ze_event_handle_t in_order_counter_event_;  // Appended command event counter based event or null
  bool instrument_;                 // false if command should be skipped
};

thread_local ZeInstanceData ze_instance_data;

struct ZeFunctionTime {
  uint64_t total_time_;
  uint64_t min_time_;
  uint64_t max_time_;
  uint64_t call_count_;

  bool operator>(const ZeFunctionTime& r) const {
    if (total_time_ != r.total_time_) {
      return total_time_ > r.total_time_;
    }
    return call_count_ > r.call_count_;
  }

  bool operator!=(const ZeFunctionTime& r) const {
    if (total_time_ == r.total_time_) {
      return call_count_ != r.call_count_;
    }
    return true;
  }
};

struct ZeKernelGroupSize {
  uint32_t x;
  uint32_t y;
  uint32_t z;
};

enum ZeKernelCommandType {
  KERNEL_COMMAND_TYPE_INVALID = 0,
  KERNEL_COMMAND_TYPE_COMPUTE = 1,
  KERNEL_COMMAND_TYPE_MEMORY = 2,
  KERNEL_COMMAND_TYPE_COMMAND = 3
};

enum ZeDeviceCommandHandle {
  MemoryCopy = 0,
  MemoryCopyH2H = MemoryCopy,
  MemoryCopyH2D,
  MemoryCopyH2M,
  MemoryCopyH2S,
  MemoryCopyD2H,
  MemoryCopyD2D,
  MemoryCopyD2M,
  MemoryCopyD2S,
  MemoryCopyM2H,
  MemoryCopyM2D,
  MemoryCopyM2M,
  MemoryCopyM2S,
  MemoryCopyS2H,
  MemoryCopyS2D,
  MemoryCopyS2M,
  MemoryCopyS2S,
  MemoryCopyRegion,
  MemoryCopyRegionH2H = MemoryCopyRegion,
  MemoryCopyRegionH2D,
  MemoryCopyRegionH2M,
  MemoryCopyRegionH2S,
  MemoryCopyRegionD2H,
  MemoryCopyRegionD2D,
  MemoryCopyRegionD2M,
  MemoryCopyRegionD2S,
  MemoryCopyRegionM2H,
  MemoryCopyRegionM2D,
  MemoryCopyRegionM2M,
  MemoryCopyRegionM2S,
  MemoryCopyRegionS2H,
  MemoryCopyRegionS2D,
  MemoryCopyRegionS2M,
  MemoryCopyRegionS2S,
  MemoryCopyFromContext,
  MemoryCopyFromContextH2H = MemoryCopyFromContext,
  MemoryCopyFromContextH2D,
  MemoryCopyFromContextH2M,
  MemoryCopyFromContextH2S,
  MemoryCopyFromContextD2H,
  MemoryCopyFromContextD2D,
  MemoryCopyFromContextD2M,
  MemoryCopyFromContextD2S,
  MemoryCopyFromContextM2H,
  MemoryCopyFromContextM2D,
  MemoryCopyFromContextM2M,
  MemoryCopyFromContextM2S,
  MemoryCopyFromContextS2H,
  MemoryCopyFromContextS2D,
  MemoryCopyFromContextS2M,
  MemoryCopyFromContextS2S,
  ImageCopy,
  ImageCopyH2H = ImageCopy,
  ImageCopyH2D,
  ImageCopyH2M,
  ImageCopyH2S,
  ImageCopyD2H,
  ImageCopyD2D,
  ImageCopyD2M,
  ImageCopyD2S,
  ImageCopyM2H,
  ImageCopyM2D,
  ImageCopyM2M,
  ImageCopyM2S,
  ImageCopyS2H,
  ImageCopyS2D,
  ImageCopyS2M,
  ImageCopyS2S,
  ImageCopyRegion,
  ImageCopyRegionH2H = ImageCopyRegion,
  ImageCopyRegionH2D,
  ImageCopyRegionH2M,
  ImageCopyRegionH2S,
  ImageCopyRegionD2H,
  ImageCopyRegionD2D,
  ImageCopyRegionD2M,
  ImageCopyRegionD2S,
  ImageCopyRegionM2H,
  ImageCopyRegionM2D,
  ImageCopyRegionM2M,
  ImageCopyRegionM2S,
  ImageCopyRegionS2H,
  ImageCopyRegionS2D,
  ImageCopyRegionS2M,
  ImageCopyRegionS2S,
  ImageCopyFromMemory,
  ImageCopyFromMemoryH2H = ImageCopyFromMemory,
  ImageCopyFromMemoryH2D,
  ImageCopyFromMemoryH2M,
  ImageCopyFromMemoryH2S,
  ImageCopyFromMemoryD2H,
  ImageCopyFromMemoryD2D,
  ImageCopyFromMemoryD2M,
  ImageCopyFromMemoryD2S,
  ImageCopyFromMemoryM2H,
  ImageCopyFromMemoryM2D,
  ImageCopyFromMemoryM2M,
  ImageCopyFromMemoryM2S,
  ImageCopyFromMemoryS2H,
  ImageCopyFromMemoryS2D,
  ImageCopyFromMemoryS2M,
  ImageCopyFromMemoryS2S,
  ImageCopyToMemory,
  ImageCopyToMemoryH2H = ImageCopyToMemory,
  ImageCopyToMemoryH2D,
  ImageCopyToMemoryH2M,
  ImageCopyToMemoryH2S,
  ImageCopyToMemoryD2H,
  ImageCopyToMemoryD2D,
  ImageCopyToMemoryD2M,
  ImageCopyToMemoryD2S,
  ImageCopyToMemoryM2H,
  ImageCopyToMemoryM2D,
  ImageCopyToMemoryM2M,
  ImageCopyToMemoryM2S,
  ImageCopyToMemoryS2H,
  ImageCopyToMemoryS2D,
  ImageCopyToMemoryS2M,
  ImageCopyToMemoryS2S,
  MemoryFill,
  MemoryFillH = MemoryFill,
  MemoryFillD,
  MemoryFillM,
  MemoryFillS,
  Barrier,
  MemoryRangesBarrier,
  EventReset,
  LastCommand = EventReset
};

static const char *device_command_names[] = {
  "zeCommandListAppendMemoryCopy(H2H)",
  "zeCommandListAppendMemoryCopy(H2D)",
  "zeCommandListAppendMemoryCopy(H2M)",
  "zeCommandListAppendMemoryCopy(H2S)",
  "zeCommandListAppendMemoryCopy(D2H)",
  "zeCommandListAppendMemoryCopy(D2D)",
  "zeCommandListAppendMemoryCopy(D2M)",
  "zeCommandListAppendMemoryCopy(D2S)",
  "zeCommandListAppendMemoryCopy(M2H)",
  "zeCommandListAppendMemoryCopy(M2D)",
  "zeCommandListAppendMemoryCopy(M2M)",
  "zeCommandListAppendMemoryCopy(M2S)",
  "zeCommandListAppendMemoryCopy(S2H)",
  "zeCommandListAppendMemoryCopy(S2D)",
  "zeCommandListAppendMemoryCopy(S2M)",
  "zeCommandListAppendMemoryCopy(S2S)",
  "zeCommandListAppendMemoryCopyRegion(H2H)",
  "zeCommandListAppendMemoryCopyRegion(H2D)",
  "zeCommandListAppendMemoryCopyRegion(H2M)",
  "zeCommandListAppendMemoryCopyRegion(H2S)",
  "zeCommandListAppendMemoryCopyRegion(D2H)",
  "zeCommandListAppendMemoryCopyRegion(D2D)",
  "zeCommandListAppendMemoryCopyRegion(D2M)",
  "zeCommandListAppendMemoryCopyRegion(D2S)",
  "zeCommandListAppendMemoryCopyRegion(M2H)",
  "zeCommandListAppendMemoryCopyRegion(M2D)",
  "zeCommandListAppendMemoryCopyRegion(M2M)",
  "zeCommandListAppendMemoryCopyRegion(M2S)",
  "zeCommandListAppendMemoryCopyRegion(S2H)",
  "zeCommandListAppendMemoryCopyRegion(S2D)",
  "zeCommandListAppendMemoryCopyRegion(S2M)",
  "zeCommandListAppendMemoryCopyRegion(S2S)",
  "zeCommandListAppendMemoryCopyFromContext(H2H)",
  "zeCommandListAppendMemoryCopyFromContext(H2D)",
  "zeCommandListAppendMemoryCopyFromContext(H2M)",
  "zeCommandListAppendMemoryCopyFromContext(H2S)",
  "zeCommandListAppendMemoryCopyFromContext(D2H)",
  "zeCommandListAppendMemoryCopyFromContext(D2D)",
  "zeCommandListAppendMemoryCopyFromContext(D2M)",
  "zeCommandListAppendMemoryCopyFromContext(D2S)",
  "zeCommandListAppendMemoryCopyFromContext(M2H)",
  "zeCommandListAppendMemoryCopyFromContext(M2D)",
  "zeCommandListAppendMemoryCopyFromContext(M2M)",
  "zeCommandListAppendMemoryCopyFromContext(M2S)",
  "zeCommandListAppendMemoryCopyFromContext(S2H)",
  "zeCommandListAppendMemoryCopyFromContext(S2D)",
  "zeCommandListAppendMemoryCopyFromContext(S2M)",
  "zeCommandListAppendMemoryCopyFromContext(S2S)",
  "zeCommandListAppendImageCopy(H2H)",
  "zeCommandListAppendImageCopy(H2D)",
  "zeCommandListAppendImageCopy(H2M)",
  "zeCommandListAppendImageCopy(H2S)",
  "zeCommandListAppendImageCopy(D2H)",
  "zeCommandListAppendImageCopy(D2D)",
  "zeCommandListAppendImageCopy(D2M)",
  "zeCommandListAppendImageCopy(D2S)",
  "zeCommandListAppendImageCopy(M2H)",
  "zeCommandListAppendImageCopy(M2D)",
  "zeCommandListAppendImageCopy(M2M)",
  "zeCommandListAppendImageCopy(M2S)",
  "zeCommandListAppendImageCopy(S2H)",
  "zeCommandListAppendImageCopy(S2D)",
  "zeCommandListAppendImageCopy(S2M)",
  "zeCommandListAppendImageCopy(S2S)",
  "zeCommandListAppendImageCopyRegion(H2H)",
  "zeCommandListAppendImageCopyRegion(H2D)",
  "zeCommandListAppendImageCopyRegion(H2M)",
  "zeCommandListAppendImageCopyRegion(H2S)",
  "zeCommandListAppendImageCopyRegion(D2H)",
  "zeCommandListAppendImageCopyRegion(D2D)",
  "zeCommandListAppendImageCopyRegion(D2M)",
  "zeCommandListAppendImageCopyRegion(D2S)",
  "zeCommandListAppendImageCopyRegion(M2H)",
  "zeCommandListAppendImageCopyRegion(M2D)",
  "zeCommandListAppendImageCopyRegion(M2M)",
  "zeCommandListAppendImageCopyRegion(M2S)",
  "zeCommandListAppendImageCopyRegion(S2H)",
  "zeCommandListAppendImageCopyRegion(S2D)",
  "zeCommandListAppendImageCopyRegion(S2M)",
  "zeCommandListAppendImageCopyRegion(S2S)",
  "zeCommandListAppendImageCopyFromMemory(H2H)",
  "zeCommandListAppendImageCopyFromMemory(H2D)",
  "zeCommandListAppendImageCopyFromMemory(H2M)",
  "zeCommandListAppendImageCopyFromMemory(H2S)",
  "zeCommandListAppendImageCopyFromMemory(D2H)",
  "zeCommandListAppendImageCopyFromMemory(D2D)",
  "zeCommandListAppendImageCopyFromMemory(D2M)",
  "zeCommandListAppendImageCopyFromMemory(D2S)",
  "zeCommandListAppendImageCopyFromMemory(M2H)",
  "zeCommandListAppendImageCopyFromMemory(M2D)",
  "zeCommandListAppendImageCopyFromMemory(M2M)",
  "zeCommandListAppendImageCopyFromMemory(M2S)",
  "zeCommandListAppendImageCopyFromMemory(S2H)",
  "zeCommandListAppendImageCopyFromMemory(S2D)",
  "zeCommandListAppendImageCopyFromMemory(S2M)",
  "zeCommandListAppendImageCopyFromMemory(S2S)",
  "zeCommandListAppendImageCopyToMemory(H2H)",
  "zeCommandListAppendImageCopyToMemory(H2D)",
  "zeCommandListAppendImageCopyToMemory(H2M)",
  "zeCommandListAppendImageCopyToMemory(H2S)",
  "zeCommandListAppendImageCopyToMemory(D2H)",
  "zeCommandListAppendImageCopyToMemory(D2D)",
  "zeCommandListAppendImageCopyToMemory(D2M)",
  "zeCommandListAppendImageCopyToMemory(D2S)",
  "zeCommandListAppendImageCopyToMemory(M2H)",
  "zeCommandListAppendImageCopyToMemory(M2D)",
  "zeCommandListAppendImageCopyToMemory(M2M)",
  "zeCommandListAppendImageCopyToMemory(M2S)",
  "zeCommandListAppendImageCopyToMemory(S2H)",
  "zeCommandListAppendImageCopyToMemory(S2D)",
  "zeCommandListAppendImageCopyToMemory(S2M)",
  "zeCommandListAppendImageCopyToMemory(S2S)",
  "zeCommandListAppendMemoryFill(H)",
  "zeCommandListAppendMemoryFill(D)",
  "zeCommandListAppendMemoryFill(M)",
  "zeCommandListAppendMemoryFill(S)",
  "zeCommandListAppendBarrier",
  "zeCommandListAppendMemoryRangesBarrier",
  "zeCommandListAppendEventReset"
};

struct ZeKernelCommandTime {
  uint64_t append_time_;
  uint64_t submit_time_;
  uint64_t execute_time_;
  uint64_t min_time_;
  uint64_t max_time_;
  uint64_t call_count_;

  bool operator>(const ZeKernelCommandTime& r) const {
    if (execute_time_ != r.execute_time_) {
      return execute_time_ > r.execute_time_;
    }
    return call_count_ > r.call_count_;
  }

  bool operator!=(const ZeKernelCommandTime& r) const {
    if (execute_time_ == r.execute_time_) {
      return call_count_ != r.call_count_;
    }
    return true;
  }
};

struct ZeKernelCommandNameKey {
  uint64_t kernel_command_id_;
  uint64_t mem_size_;
  int tile_;
  ze_group_count_t group_count_;

  bool operator>(const ZeKernelCommandNameKey& r) const {
    if (kernel_command_id_ != r.kernel_command_id_) {
      return kernel_command_id_ > r.kernel_command_id_;
    }
    if (mem_size_ != r.mem_size_) {
      return mem_size_ > r.mem_size_;
    }
    if (tile_ != r.tile_) {
      return tile_ > r.tile_;
    }

    if (group_count_.groupCountX != r.group_count_.groupCountX) {
      return (group_count_.groupCountX > r.group_count_.groupCountX);
    }

    if (group_count_.groupCountY != r.group_count_.groupCountY) {
      return (group_count_.groupCountY > r.group_count_.groupCountY);
    }

    return (group_count_.groupCountZ > r.group_count_.groupCountZ);
  }

  bool operator!=(const ZeKernelCommandNameKey& r) const {
    if (kernel_command_id_ == r.kernel_command_id_) {
      if (mem_size_ == r.mem_size_) {
        if (tile_ == r.tile_) {
          return ((group_count_.groupCountX != r.group_count_.groupCountX) ||
              (group_count_.groupCountY != r.group_count_.groupCountY) || (group_count_.groupCountZ != r.group_count_.groupCountZ));
        }
      }
    }

    return true;
  }
};

struct ZeKernelCommandNameKeyCompare {
  bool operator()(const ZeKernelCommandNameKey& lhs, const ZeKernelCommandNameKey& rhs) const {
    if (lhs.kernel_command_id_ != rhs.kernel_command_id_) {
      return (lhs.kernel_command_id_ < rhs.kernel_command_id_);
    }
    if (lhs.mem_size_ != rhs.mem_size_) {
      return (lhs.mem_size_ < rhs.mem_size_);
    }
    if (lhs.tile_ != rhs.tile_) {
      return (lhs.tile_ < rhs.tile_);
    }
    if (lhs.group_count_.groupCountX != rhs.group_count_.groupCountX) {
      return (lhs.group_count_.groupCountX < rhs.group_count_.groupCountX);
    }
    if (lhs.group_count_.groupCountY != rhs.group_count_.groupCountY) {
      return (lhs.group_count_.groupCountY < rhs.group_count_.groupCountY);
    }
    if (lhs.group_count_.groupCountZ != rhs.group_count_.groupCountZ) {
      return (lhs.group_count_.groupCountZ < rhs.group_count_.groupCountZ);
    }
    return false;
  }
};

struct ZeKernelProfileTimestamps {
  uint64_t metric_start;
  uint64_t metric_end;
  int32_t subdevice_id;
};

struct ZeKernelProfileRecord {
  ze_device_handle_t device_ = nullptr;
  std::vector<ZeKernelProfileTimestamps> timestamps_;
  uint64_t kernel_command_id_;
  uint64_t instance_id_;
  ze_group_count_t group_count_;
  size_t mem_size_;
  std::shared_ptr<std::vector<uint8_t>> metrics_;
};

using ZeKernelProfiles = std::map<uint64_t, ZeKernelProfileRecord>;

struct ZeCommand;
struct ZeCommandMetricQuery;

struct ZeGraph {
  // Captured command descriptors and metric queries, cloned on each
  // graph execution.
  std::vector<ZeCommand *> commands_;
  std::vector<ZeCommandMetricQuery *> metric_queries_;

  // Maps each captured signal event to the cmdlist that signaled it.
  // Used for fork detection (a non-capturing cmdlist waits on one of these)
  // and join detection (primary cmdlist waits on a forked cmdlist's event).
  std::map<ze_event_handle_t, ze_command_list_handle_t> event_to_cmdlist_;

  // The cmdlist that initiated capture (BeginGraphCapture / BeginCaptureIntoGraph).
  ze_command_list_handle_t primary_command_list_ = nullptr;

  // Cmdlists that auto-entered capture via fork detection.
  // Cleaned up on EndGraphCapture if not already joined.
  std::set<ze_command_list_handle_t> forked_command_lists_;

  // Set when the graph is executed while collection is paused. Those
  // executions leave the graph's collector-owned events signaled; the first
  // collected execution afterwards must wait for them and reset them.
  std::atomic<bool> executed_while_paused_{false};

  // Completion markers of executions while paused, appended after each one
  // and waited on by the first collected execution. Guarded by graphs_mutex_.
  // In-order immediate command lists: a collector-owned counter-based event
  // per list, signaled after each execution; it tracks the latest one.
  std::map<ze_command_list_handle_t, ze_event_handle_t> paused_counter_events_;
  // Other immediate command lists: an event-cache event per execution,
  // signaled by a barrier appended after it; released once signaled.
  std::vector<ze_event_handle_t> paused_markers_;
  // Immediate command lists where appending a marker after an execution
  // failed, with their descriptor generation; the first collected execution
  // synchronizes on these instead, if they are still alive.
  std::map<ze_command_list_handle_t, uintptr_t> paused_unmarked_lists_;
};

// Global graph tracking data structures
static std::shared_mutex graphs_mutex_;
static std::map<ze_graph_handle_t, ZeGraph*> graphs_;

// Map from executable graph to source graph (for looking up captured commands on execution)
static std::shared_mutex executable_graphs_mutex_;
static std::map<ze_executable_graph_handle_t, ZeGraph*> executable_to_source_graph_;

static std::mutex global_kernel_profiles_mutex_;
static ZeKernelProfiles global_kernel_profiles_;

void SweepKernelProfiles(ZeKernelProfiles& profiles) {
  const std::lock_guard<std::mutex> lock(global_kernel_profiles_mutex_);
  global_kernel_profiles_.insert(profiles.begin(), profiles.end());
}

static std::mutex global_device_time_stats_mutex_;
static std::map<ZeKernelCommandNameKey, ZeKernelCommandTime, ZeKernelCommandNameKeyCompare> *global_device_time_stats_ = nullptr;

void SweepKernelCommandTimeStats(std::map<ZeKernelCommandNameKey, ZeKernelCommandTime, ZeKernelCommandNameKeyCompare>& stats) {
  global_device_time_stats_mutex_.lock();
  if (global_device_time_stats_ == nullptr) {
    global_device_time_stats_ = new std::map<ZeKernelCommandNameKey, ZeKernelCommandTime, ZeKernelCommandNameKeyCompare>;
    UniMemory::ExitIfOutOfMemory((void *)(global_device_time_stats_));
  }
  for (auto it = stats.begin(); it != stats.end(); it++) {
    auto it2 = global_device_time_stats_->find(it->first);
    if (it2 == global_device_time_stats_->end()) {
      ZeKernelCommandTime stat;
      stat.append_time_ = it->second.append_time_;
      stat.submit_time_ = it->second.submit_time_;
      stat.execute_time_ = it->second.execute_time_;
      stat.min_time_ = it->second.min_time_;
      stat.max_time_ = it->second.max_time_;
      stat.call_count_ = it->second.call_count_;
      global_device_time_stats_->insert({it->first, std::move(stat)});
    }
    else {
      it2->second.append_time_ += it->second.append_time_;
      it2->second.submit_time_ +=  it->second.submit_time_;
      it2->second.execute_time_ += it->second.execute_time_;
      if (it->second.max_time_ > it2->second.max_time_) {
        it2->second.max_time_ = it->second.max_time_;
      }
      if (it->second.min_time_ < it2->second.min_time_) {
        it2->second.min_time_ = it->second.min_time_;
      }
      it2->second.call_count_ += it->second.call_count_;
    }
  }
  global_device_time_stats_mutex_.unlock();
}

static std::mutex global_host_time_stats_mutex_;
static std::map<uint32_t, ZeFunctionTime> *global_host_time_stats_ = nullptr;

void SweepHostFunctionTimeStats(std::map<uint32_t, ZeFunctionTime>& stats) {
  global_host_time_stats_mutex_.lock();
  if (global_host_time_stats_ == nullptr) {
    global_host_time_stats_ = new std::map<uint32_t, ZeFunctionTime>;
    UniMemory::ExitIfOutOfMemory((void *)(global_host_time_stats_));
  }
  for (auto it = stats.begin(); it != stats.end(); it++) {
    auto it2 = global_host_time_stats_->find(it->first);
    if (it2 == global_host_time_stats_->end()) {
      ZeFunctionTime stat;
      stat.total_time_ = it->second.total_time_;
      stat.min_time_ = it->second.min_time_;
      stat.max_time_ = it->second.max_time_;
      stat.call_count_ = it->second.call_count_;
      global_host_time_stats_->insert({it->first, std::move(stat)});
    }
    else {
      it2->second.total_time_ += it->second.total_time_;
      if (it->second.max_time_ > it2->second.max_time_) {
        it2->second.max_time_ = it->second.max_time_;
      }
      if (it->second.min_time_ < it2->second.min_time_) {
        it2->second.min_time_ = it->second.min_time_;
      }
      it2->second.call_count_ += it->second.call_count_;
    }
  }
  global_host_time_stats_mutex_.unlock();
}

struct ZeCommandMetricQuery {
  uint64_t instance_id_;        // unique kernel or command instance identifier
  zet_metric_query_handle_t metric_query_;
  ze_event_handle_t metric_query_event_;
  ze_device_handle_t device_;
  ZeKernelCommandType type_;
  bool immediate_;
};

struct ZeCommand {
  uint64_t kernel_command_id_;  // kernel or command identifier
  uint64_t instance_id_;        // unique kernel or command instance identifier
  ze_event_handle_t event_;
  ze_event_handle_t timestamp_event_;
  ze_event_handle_t in_order_counter_event_;
  ze_device_handle_t device_;
  uint64_t host_time_origin_;   // in ns
  uint64_t device_timer_frequency_;
  uint64_t device_timer_mask_;
  double device_ns_per_cycle_;
  uint64_t append_time_;
  uint64_t submit_time_;        // in ns
  uint64_t submit_time_device_; // in ticks
  ze_command_list_handle_t command_list_;
  ze_command_queue_handle_t queue_;
  ze_fence_handle_t fence_;
  uint64_t tid_;
  uint64_t mem_size_;           // memory copy/fill size
  ZeCommandMetricQuery *command_metric_query_;
  uint32_t engine_ordinal_;
  uint32_t engine_index_;
  ZeKernelGroupSize group_size_;
  ze_group_count_t group_count_;
  ZeKernelCommandType type_;
  std::vector<ze_kernel_timestamp_result_t *> *timestamps_on_event_reset_;  // points to timestamps_on_event_reset_ in the command list
  ze_kernel_timestamp_result_t **timestamps_on_commands_completion_;  // points to timestamps_on_commands_completion_ in command list
  uint64_t *device_global_timestamps_;  // points to device_global_timestamps_
  int timestamp_seq_;  // sequence number in the command list for timestamps
  std::vector<int> *index_timestamps_on_commands_completion_;  // indices to timestamps_on_commands_completion_
  std::vector<int> *index_timestamps_on_event_reset_;  // indices to timestamps_on_event_reset_
  bool implicit_scaling_;
  bool immediate_;
  bool graph_command_;  // true if this command is part of a graph execution (event is owned by graph)
  uintptr_t command_list_generation_;  // graph replay clones: generation of command_list_'s descriptor
};


struct ZeDeviceSubmissions;
std::shared_mutex global_device_submissions_mutex_;
std::set<ZeDeviceSubmissions *> *global_device_submissions_ = nullptr;

struct ZeDeviceSubmissions {
  std::list<ZeCommand *> commands_submitted_;
  std::list<ZeCommand *> commands_staged_;
  std::list<ZeCommand *> commands_free_pool_;
  std::list<ZeCommandMetricQuery *> metric_queries_submitted_;
  std::list<ZeCommandMetricQuery *> metric_queries_staged_;
  std::list<ZeCommandMetricQuery *> metric_queries_free_pool_;
  std::map<ZeKernelCommandNameKey, ZeKernelCommandTime, ZeKernelCommandNameKeyCompare> device_time_stats_;
  std::map<uint32_t, ZeFunctionTime> host_time_stats_;
  ZeKernelProfiles kernel_profiles_;
  std::atomic<bool> finalized_;

  ZeDeviceSubmissions() {
    finalized_.store(false, std::memory_order_release);

    ZeCommand *command = new ZeCommand;

    UniMemory::ExitIfOutOfMemory((void *)(command));

    commands_free_pool_.push_back(command);
    global_device_submissions_mutex_.lock();
    if (global_device_submissions_ == nullptr) {
      global_device_submissions_ = new std::set<ZeDeviceSubmissions *>;
      UniMemory::ExitIfOutOfMemory((void *)(global_device_submissions_));
    }

    global_device_submissions_->insert(this);
    global_device_submissions_mutex_.unlock();
  }

  ~ZeDeviceSubmissions() {
    global_device_submissions_mutex_.lock();
    if (!finalized_.exchange(true)) {
      // finalize if not finalized
      SweepKernelCommandTimeStats(device_time_stats_);
      SweepHostFunctionTimeStats(host_time_stats_);
      SweepKernelProfiles(kernel_profiles_);
    }
    global_device_submissions_->erase(this);
    // These queues own host descriptors, not the driver handles they reference.
    for (auto command : commands_submitted_) delete command;
    for (auto command : commands_staged_) delete command;
    for (auto command : commands_free_pool_) delete command;
    for (auto query : metric_queries_submitted_) delete query;
    for (auto query : metric_queries_staged_) delete query;
    for (auto query : metric_queries_free_pool_) delete query;
    global_device_submissions_mutex_.unlock();
  }

  ZeDeviceSubmissions(const struct ZeDeviceSubmissions& that) = delete;

  ZeDeviceSubmissions& operator=(const struct ZeDeviceSubmissions& that) = delete;

  inline void SubmitKernelCommand(ZeCommand *command) {
    if (!IsFinalized()) {
      commands_submitted_.push_back(command);
    }
    else {
      commands_free_pool_.push_back(command);
    }
  }

  inline void StageKernelCommand(ZeCommand *command) {
    commands_staged_.push_back(command);
  }

  inline ZeCommand *GetKernelCommand(void) {
    ZeCommand *command;

    if (commands_free_pool_.empty()) {
      command = new ZeCommand;
      UniMemory::ExitIfOutOfMemory((void *)(command));
    }
    else {
      command = commands_free_pool_.front();
      commands_free_pool_.pop_front();
    }

    // Explicitly initialize ZeCommand members.
    command->instance_id_ = 0;
    command->event_ = nullptr;
    command->in_order_counter_event_ = nullptr;
    command->device_ = nullptr;
    command->append_time_ = 0;
    command->submit_time_ = 0;
    command->submit_time_device_ = 0;
    command->command_list_ = nullptr;
    command->queue_ = nullptr;
    command->mem_size_ = 0;

    command->timestamp_seq_ = -1;
    command->timestamp_event_ = nullptr;
    command->timestamps_on_event_reset_ = nullptr;  // points to timestamps_on_event_reset_ in the command list
    command->timestamps_on_commands_completion_ = nullptr;    // points to timestamps_on_commands_completion_ in command list
    command->device_global_timestamps_ = nullptr;
    command->index_timestamps_on_commands_completion_ = nullptr;   // indices to timestamps_on_commands_completion_
    command->index_timestamps_on_event_reset_ = nullptr;
    command->graph_command_ = false;
    command->command_list_generation_ = 0;

    return command;
  }

  inline void SubmitCommandMetricQuery(ZeCommandMetricQuery *query) {
    if (!IsFinalized()) {
      metric_queries_submitted_.push_back(query);
    }
    else {
      metric_queries_free_pool_.push_back(query);
    }
  }

  inline void StageCommandMetricQuery(ZeCommandMetricQuery *query) {
    metric_queries_staged_.push_back(query);
  }

  inline void SubmitStagedKernelCommandAndMetricQueries(ZeEventCache& event_cache, std::vector<uint64_t> *kids) {
    auto cit = commands_staged_.begin();
    auto mit = metric_queries_staged_.begin();
    for (; cit != commands_staged_.end(); cit++, mit++) {
      ZeCommand *cmd = *cit;
      ZeCommandMetricQuery *cmd_query = *mit;

      // back fill kernel instance id and reset event
      cmd->instance_id_ = UniKernelInstanceId::GetKernelInstanceId();
      // Do not reset cmd->event_ here: the command may have completed and signaled it.
      // ProcessCommandSubmitted() resets it.

      if (kids) {
        kids->push_back(cmd->instance_id_);
      }
      SubmitKernelCommand(cmd);

      if (cmd_query != nullptr) {
        cmd_query->instance_id_ = cmd->instance_id_;
        SubmitCommandMetricQuery(cmd_query);
      }
    }
    commands_staged_.clear();
    metric_queries_staged_.clear();
  }

  inline void RevertStagedKernelCommandAndMetricQueries(void) {
    auto cit = commands_staged_.begin();
    auto mit = metric_queries_staged_.begin();
    for (; cit != commands_staged_.end(); cit++, mit++) {
      ZeCommand *cmd = *cit;
      ZeCommandMetricQuery *cmd_query = *mit;

      commands_free_pool_.push_back(cmd);
      if (cmd_query != nullptr) {
        metric_queries_free_pool_.push_back(cmd_query);
      }
    }
    commands_staged_.clear();
    metric_queries_staged_.clear();
  }

  inline void RevertStagedKernelCommandAndMetricQueriesForEvent(ze_event_handle_t event) {
    auto cit = commands_staged_.begin();
    auto mit = metric_queries_staged_.begin();
    while (cit != commands_staged_.end()) {
      ZeCommand *cmd = *cit;
      ZeCommandMetricQuery *cmd_query = *mit;

      if (cmd->event_ != event) {
        cit++;
        mit++;
        continue;
      }

      // remove from staged lists
      cit = commands_staged_.erase(cit);
      mit = metric_queries_staged_.erase(mit);

      commands_free_pool_.push_back(cmd);
      if (cmd_query != nullptr) {
        metric_queries_free_pool_.push_back(cmd_query);
      }
    }
  }

  inline ZeCommandMetricQuery *GetCommandMetricQuery(void) {
    ZeCommandMetricQuery *query;

    if (metric_queries_free_pool_.empty()) {
      query = new ZeCommandMetricQuery;
      UniMemory::ExitIfOutOfMemory((void *)(query));
    }
    else {
      query = metric_queries_free_pool_.front();
      metric_queries_free_pool_.pop_front();
    }

    query->instance_id_ = 0;
    query->metric_query_ = nullptr;
    query->metric_query_event_ = nullptr;
    query->device_ = nullptr;

    return query;
  }

  inline void CollectHostFunctionTimeStats(uint32_t id, uint64_t host_time) {
    auto it = host_time_stats_.find(id);
    if (it == host_time_stats_.end()){
      ZeFunctionTime stat;
      stat.total_time_ = host_time;
      stat.min_time_ = host_time;
      stat.max_time_ = host_time;
      stat.call_count_ = 1;
      host_time_stats_.insert({id, std::move(stat)});
    }
    else {
      it->second.total_time_ += host_time;
      if (host_time > it->second.max_time_) {
        it->second.max_time_ = host_time;
      }
      if (host_time < it->second.min_time_) {
        it->second.min_time_ = host_time;
      }
      it->second.call_count_ += 1;
    }
  }

  inline void CollectKernelCommandTimeStats(const ZeCommand *command, uint64_t kernel_start, uint64_t kernel_end, int tile) {
    ZeKernelCommandNameKey key {command->kernel_command_id_, command->mem_size_, tile, command->group_count_};
    uint64_t kernel_time = kernel_end - kernel_start;
    auto it = device_time_stats_.find(key);
    if (it == device_time_stats_.end()){
      ZeKernelCommandTime stat;
      stat.append_time_ = command->submit_time_ - command->append_time_;
      stat.submit_time_ = kernel_start - command->submit_time_;
      stat.execute_time_ = kernel_time;
      stat.min_time_ = kernel_time;
      stat.max_time_ = kernel_time;
      stat.call_count_ = 1;
      device_time_stats_.insert({std::move(key), std::move(stat)});
    }
    else {
      it->second.append_time_ += (command->submit_time_ - command->append_time_);
      it->second.submit_time_ +=  (kernel_start - command->submit_time_);
      it->second.execute_time_ += kernel_time;
      if (kernel_time > it->second.max_time_) {
        it->second.max_time_ = kernel_time;
      }
      if (kernel_time < it->second.min_time_) {
        it->second.min_time_ = kernel_time;
      }
      it->second.call_count_ += 1;
    }
  }

  inline bool IsFinalized(void) {
    return finalized_.load(std::memory_order_acquire);
  }

  inline void Finalize(void) {
    // caller holds exclusive global_device_submissions_mutex_ lock
    finalized_.store(true, std::memory_order_release);
    SweepKernelCommandTimeStats(device_time_stats_);
    SweepHostFunctionTimeStats(host_time_stats_);
    SweepKernelProfiles(kernel_profiles_);
  }
};

// First use on a thread constructs this and takes global_device_submissions_mutex_
// exclusively: never first-touch it while holding that lock (the IsFinalized()
// guards at the call sites do the first touch before any lock is taken).
thread_local ZeDeviceSubmissions local_device_submissions_;

struct ZeKernelCommandProperties {
  uint64_t id_;    // unique identifier
  uint64_t kernel_id_ = KERNEL_ID_INVALID;  // id_ at first creation, the stall data uses it
  uint64_t base_addr_;  // kernel base address
  ze_device_handle_t device_;
  int32_t device_id_;
  uint32_t simd_width_;  // SIMD
  uint32_t nargs_;  // number of kernel arguments
  uint32_t nsubgrps_;  // maximal number of subgroups
  uint32_t slmsize_;  // SLM size
  uint32_t private_mem_size_;  // private memory size for each thread
  uint32_t spill_mem_size_;  // spill memory size for each thread
  ZeKernelGroupSize group_size_;  // group size
  ZeKernelCommandType type_;
  uint32_t regsize_;  // GRF size per thread
  bool aot_;    // AOT or JIT
  std::string name_;  // kernel or command name
  bool skip_;  // skip this kernel in the trace
};

// these will not go away when ZeCollector is destructed
static std::shared_mutex kernel_command_properties_mutex_;
static std::map<uint64_t, ZeKernelCommandProperties> *kernel_command_properties_ = nullptr;
static std::map<ze_kernel_handle_t, ZeKernelCommandProperties> *active_kernel_properties_ = nullptr;
static std::map<uint64_t, ZeKernelCommandProperties> *active_command_properties_ = nullptr;
// The kernel id the stall data knows a kernel by: that of its first creation, keyed by module id
// and base address as the stall reader keys kernels (ZeMetricProfiler::ReadModuleAndKernelProps).
static std::map<std::pair<uint32_t, uint64_t>, uint64_t> *stall_kernel_ids_ = nullptr;

struct ZeModule {
  ze_device_handle_t device_;
  bool aot_;  // AOT or JIT
  // From UniModuleId, never 0. Identifies the module within the process and names its
  // dumped binary (LoggerFactory::GetModuleBinaryFileName). The binary itself is not
  // kept, so it does not stay resident for the whole run.
  uint32_t id_;
};

static std::shared_mutex modules_on_devices_mutex_;
static std::map<ze_module_handle_t, ZeModule> modules_on_devices_; //module to ZeModule map

enum ZeQueueEngineType {
  ZE_QUEUE_COMPUTE_ENGINE,
  ZE_QUEUE_COPY_ENGINE,
  // Add any new engine type
  ZE_QUEUE_UNKNOWN_ENGINE
};

struct ZeDevice {
  ze_device_handle_t device_;
  ze_device_handle_t parent_device_;
  uint64_t host_time_origin_;  // in ns
  uint64_t device_timer_frequency_;
  uint64_t device_timer_mask_;
  double device_ns_per_cycle_;
  ze_driver_handle_t driver_;
  ze_context_handle_t context_;
  zet_metric_group_handle_t metric_group_;
  int32_t id_;
  int32_t parent_id_;
  int32_t subdevice_id_;
  int32_t num_subdevices_;
  ze_pci_ext_properties_t pci_properties_;
  std::string device_name_;
  std::vector<ZeQueueEngineType> queue_engine_prop_;
};

// these will not go away when ZeCollector is destructed
static std::shared_mutex devices_mutex_;
static std::map<ze_device_handle_t, ZeDevice> *devices_ = nullptr;

struct ZeCommandQueue {
  ze_command_queue_handle_t queue_;
  ze_context_handle_t context_;
  ze_device_handle_t device_;
  uint32_t engine_ordinal_;
  uint32_t engine_index_;
};


constexpr static int number_timestamps_per_slice_ = 128;
constexpr static int cache_line_size_ = 64;

// Coordinates host synchronization on a command list handle with its
// destruction, per command list. Shared by the descriptor and any thread
// synchronizing on the handle, so it outlives the descriptor if needed.
struct ZeCommandListLifetime {
  std::shared_mutex mutex_;
  // Set under mutex_ held exclusively by the enter callback of
  // zeCommandListDestroy, before the native handle is destroyed.
  bool destroying_ = false;
};

struct ZeCommandList {
  ZeCommandList() = default;
  ZeCommandList(const ZeCommandList&) = delete;
  ZeCommandList& operator=(const ZeCommandList&) = delete;

  ~ZeCommandList() {
    ClearCommands();
  }

  void ClearCommands() {
    for (auto command : commands_) delete command;
    commands_.clear();
    for (auto query : metric_queries_) delete query;
    metric_queries_.clear();
  }

  ze_command_list_handle_t cmdlist_;
  uintptr_t generation_ = 0;
  ze_context_handle_t context_;
  ze_device_handle_t device_;
  uint64_t host_time_origin_;  // in ns
  uint64_t device_timer_frequency_;
  uint64_t device_timer_mask_;
  double device_ns_per_cycle_;
  uint32_t engine_ordinal_;  // valid if immediate command list
  uint32_t engine_index_;  // valid if immediate command list
  bool immediate_;
  bool implicit_scaling_;
  bool in_order_;
  std::vector<ZeCommand *> commands_;  // if non-immediate command list
  std::vector<ZeCommandMetricQuery *> metric_queries_;  // if non-immediate command list
  std::vector<ze_kernel_timestamp_result_t *> timestamps_on_event_reset_; // timestamps queried on event reset
  ze_kernel_timestamp_result_t *timestamps_on_commands_completion_; // timestamps queried on commands completion
  int num_timestamps_;  // total number of timestamps
  int num_timestamps_on_event_reset_;  // total number of timestamps queried on event reset
  std::map<ze_event_handle_t, int> event_to_timestamp_seq_; // map event to timestamp sequence in command list
  std::vector<int> index_timestamps_on_commands_completion_;  // indices to timestamps_on_commands_completion_ for each command
  std::vector<int> index_timestamps_on_event_reset_;  // indices to timestamps_on_event_reset_ for each command
  std::vector<uint64_t *> device_global_timestamps_;  // device timestamps on host
  int num_device_global_timestamps_;
  ze_event_handle_t timestamp_event_to_signal_;
  bool graph_capturing_ = false;
  ZeGraph* graph_capture_target_ = nullptr;
  ZeGraph* pending_graph_capture_ = nullptr;  // Heap-allocated for BeginGraphCaptureExp path
  // Set when the command list is executed while collection is paused. Those
  // executions leave the command list's collector-owned events signaled; the
  // first collected execution afterwards must wait for and reset them. Each
  // execution while paused resets timestamp_event_to_signal_ first, so it
  // marks the completion of the latest one.
  std::atomic<bool> executed_while_paused_{false};
  // A thread synchronizing on the handle holds lifetime_->mutex_ shared during
  // the wait, so the destroy, which takes it exclusively first, waits for it.
  std::shared_ptr<ZeCommandListLifetime> lifetime_ = std::make_shared<ZeCommandListLifetime>();
};

typedef void (*OnZeFunctionFinishCallback)(std::vector<uint64_t> *kids, FLOW_DIR flow_dir, API_TRACING_ID api_id, uint64_t started, uint64_t ended);

typedef void (*OnZeKernelFinishCallback)(uint64_t kid, uint64_t tid, uint64_t start, uint64_t end, uint32_t ordinal, uint32_t index, int32_t tile, const ze_device_handle_t device, const uint64_t kernel_command_id, bool implicit_scaling, const ze_group_count_t& group_count, size_t mem_size);

ze_result_t (*ZexKernelGetBaseAddress)(ze_kernel_handle_t hKernel, uint64_t *baseAddress) = nullptr;

inline std::string GetZeKernelCommandName(uint64_t id, const ze_group_count_t& group_count, size_t size, bool detailed = true) {
  std::string str;
  kernel_command_properties_mutex_.lock_shared();
  auto it = kernel_command_properties_->find(id);
  if (it != kernel_command_properties_->end()) {
    str = "\"";
    str += std::move(utils::Demangle(it->second.name_.c_str()));  // quote kernel name which may contain ","
    if (detailed) {
      if (it->second.type_ == KERNEL_COMMAND_TYPE_COMPUTE) {
        if (it->second.simd_width_ > 0) {
          str += "[SIMD";
          if (it->second.simd_width_ == 1) {
            str += "_ANY";
          } else {
            str += std::to_string(it->second.simd_width_);
          }
        }
        str = str + " {" +
          std::to_string(group_count.groupCountX) + "; " +
          std::to_string(group_count.groupCountY) + "; " +
          std::to_string(group_count.groupCountZ) + "} {" +
          std::to_string(it->second.group_size_.x) + "; " +
          std::to_string(it->second.group_size_.y) + "; " +
          std::to_string(it->second.group_size_.z) + "}]";
      }
      else if ((it->second.type_ == KERNEL_COMMAND_TYPE_MEMORY) && (size > 0)) {
        str = str + "[" + std::to_string(size) + "]";
      }
    }
    str += "\"";  // quote kernel name
  }

  kernel_command_properties_mutex_.unlock_shared();

  return str;
}

inline std::string GetZeKernelCommandName(uint64_t id, ze_group_count_t& group_count, size_t size, bool detailed = true) {
  const ze_group_count_t& gcount = group_count;
  return GetZeKernelCommandName(id, gcount, size, detailed);
}

inline uint64_t GetZeKernelId(uint64_t id) {
  uint64_t kId = KERNEL_ID_INVALID;
  kernel_command_properties_mutex_.lock_shared();
  auto it = kernel_command_properties_->find(id);
  if (it != kernel_command_properties_->end()) {
    kId = it->second.kernel_id_;
  }
  kernel_command_properties_mutex_.unlock_shared();
  return kId;
}

inline std::string GetZeDeviceName(ze_device_handle_t device) {
  std::string device_name = "";
  devices_mutex_.lock_shared();
  if (devices_ != nullptr) {
    auto it = devices_->find(device);
    if (it != devices_->end()) {
      device_name = it->second.device_name_;
    }
  }
  devices_mutex_.unlock_shared();
  return device_name;
}

inline std::string GetZeEngineName(ze_device_handle_t device, uint32_t ordinal) {
  std::string engine_name = "";
  devices_mutex_.lock_shared();
  if (devices_ != nullptr) {
    auto it = devices_->find(device);
    if (it != devices_->end()) {
      if (it->second.queue_engine_prop_[ordinal] == ZE_QUEUE_COMPUTE_ENGINE) {
        engine_name = "L0 Compute Engine";
      } else if (it->second.queue_engine_prop_[ordinal] == ZE_QUEUE_COPY_ENGINE) {
        engine_name = "L0 Copy Engine";
      } else {
        engine_name = "L0 Engine";
      }
    }
  }
  devices_mutex_.unlock_shared();
  return engine_name;
}

inline ze_pci_ext_properties_t *GetZeDevicePciPropertiesAndId(ze_device_handle_t device, int32_t *parent_device_id, int32_t *device_id, int32_t *subdevice_id){
  devices_mutex_.lock_shared();
  ze_pci_ext_properties_t *props = nullptr;

  if (devices_) {
    auto it = devices_->find(device);
    if (it != devices_->end()) {
      if (parent_device_id) {
        *parent_device_id = it->second.parent_id_;
      }
      if (device_id) {
        *device_id = it->second.id_;
      }
      if (subdevice_id) {
        *subdevice_id = it->second.subdevice_id_;
      }

      props = &(it->second.pci_properties_);
    }
  }
  devices_mutex_.unlock_shared();

  return props;

}

// ---------------------------------------------------------------------------
// Kernel filter lists (--include-kernels[-file], --exclude-kernels[-file])
// ---------------------------------------------------------------------------

// Splits one line of a kernel filter list into its items and appends them to out.
//   line  one line of --include-kernels/--exclude-kernels (or of their -file form)
//   out   receives the items, in order
// Items are separated by commas. An item in double quotes may contain commas, and
// \" inside it stands for a quote; an unterminated quoted item runs to the end of
// the line. Spaces around an item are trimmed and empty items are dropped, so any
// line, however malformed, yields a (possibly empty) list and never throws.
inline void SplitFilterLine(const std::string& line, std::vector<std::string>& out) {
  size_t i = 0;
  while (i < line.size()) {
    while (i < line.size() && isspace(static_cast<unsigned char>(line[i]))) ++i;
    if (i >= line.size()) break;
    std::string item;
    if (line[i] == '"') {
      ++i;
      while (i < line.size()) {
        if (line[i] == '"') {
          ++i;
          break;
        }
        if (line[i] == '\\' && i + 1 < line.size() && line[i + 1] == '"') {
          item += '"';
          i += 2;
          continue;
        }
        item += line[i++];
      }
    } else {
      while (i < line.size() && line[i] != ',') {
        item += line[i++];
      }
    }
    size_t start = 0, end = item.size();
    while (start < end && isspace(static_cast<unsigned char>(item[start]))) ++start;
    while (end > start && isspace(static_cast<unsigned char>(item[end - 1]))) --end;
    if (start < end) out.push_back(item.substr(start, end - start));
    if (i < line.size() && line[i] == ',') ++i;
  }
}

// The kernel names of a filter: every line of file, then the filter string.
//   file    the opened --include-kernels-file/--exclude-kernels-file, or nullptr
//   filter  the --include-kernels/--exclude-kernels value, possibly empty
// Returns the items of all lines, split by SplitFilterLine(). Free of Level Zero,
// so fuzz_kernel_filter calls it as the collector does (ZeCollector::Create()
// through ZeCollector::ParseFilterList()).
inline std::vector<std::string> ParseFilterList(std::istream* file, const std::string& filter) {
  std::vector<std::string> result;
  if (file != nullptr) {
    std::string line;
    while (std::getline(*file, line)) {
      SplitFilterLine(line, result);
    }
  }
  if (!filter.empty()) {
    SplitFilterLine(filter, result);
  }
  return result;
}

// Forward declaration for global collector pointer
class ZeCollector;

// Global collector pointer for extension API wrappers
static ZeCollector* s_global_ze_collector_ = nullptr;

// Recursion guard. When set on a thread, every generated tracing callback
// returns immediately, so L0 calls made by the collector itself are not traced.
// Needed where L0's own ZE_HANDLE_TRACER_RECURSION does not apply: extension
// API wrappers (they bypass the tracing layer) and FlushData() when it runs
// outside any callback (session-stop watcher, __itt_detach(), teardown).
// Could be replaced by ZE_HANDLE_TRACER_RECURSION if L0 exposes
// tracing_layer::tracingInProgress publicly.
static thread_local bool s_extension_api_tracing_in_progress_ = false;

// Sets the guard for the enclosing scope and restores the previous value.
class ZeScopedTracingReentrancyGuard {
 public:
  ZeScopedTracingReentrancyGuard() : saved_(s_extension_api_tracing_in_progress_) {
    s_extension_api_tracing_in_progress_ = true;
  }
  ~ZeScopedTracingReentrancyGuard() { s_extension_api_tracing_in_progress_ = saved_; }
  ZeScopedTracingReentrancyGuard(const ZeScopedTracingReentrancyGuard&) = delete;
  ZeScopedTracingReentrancyGuard& operator=(const ZeScopedTracingReentrancyGuard&) = delete;

 private:
  bool saved_;
};

static void SetGlobalZeCollector(ZeCollector* collector) {
  if (collector != nullptr && s_global_ze_collector_ != nullptr) {
    std::cerr << "[ERROR] SetGlobalZeCollector: global pointer is already set. "
              << "Only one ZeCollector per process is supported." << std::endl;
    return;
  }
  s_global_ze_collector_ = collector;
}

class ZeCollector {
 private:
    // Helpers
    static bool SampleThisRank() {
      std::set<int> ranks_to_sample;
      GetZeRanksToSample(ranks_to_sample);

      // Check if rank is specified for tracing in MPI environment
      if (ranks_to_sample.size() > 0) {
        const auto &my_MPI_rank = (utils::GetEnv("PMI_RANK").empty()) ? utils::GetEnv("PMIX_RANK") : utils::GetEnv("PMI_RANK");
        if (!my_MPI_rank.empty()) {
            int my_rank = -1;
            if (!ToInt(my_MPI_rank, my_rank) || ranks_to_sample.find(my_rank) == ranks_to_sample.end()) {
              std::cout << "[INFO] MPI rank " << my_rank << " is not enabled for tracing or profiling" << std::endl;
              return false;
            }
        }
      }
      return true;
    }

    static bool SampleThisDevice(ze_driver_handle_t driver) {
      std::set<int> devices_to_sample;
      GetZeDevicesToSample(devices_to_sample);

      if (devices_to_sample.size() != 0) {
        int global_dev_cnt = 0;
        auto devices = GetDeviceList(driver);
        for (auto device : devices) {
          if (!devices_to_sample.empty()) {
            if (devices_to_sample.find(global_dev_cnt) != devices_to_sample.end()) {
              break;
            }
          }
          global_dev_cnt++;
        }
        if (global_dev_cnt == static_cast<int>(devices.size())) {
          std::cout << "[INFO] Device or devices visible to process " << utils::GetPid() << " are not enabled for tracing or profiling" << std::endl;
          return false;
        }
      }
      return true;
    }
 public: // Interface

  static ZeCollector* Create(
      CollectorOptions options,
      OnZeKernelFinishCallback kcallback = nullptr,
      OnZeFunctionFinishCallback fcallback = nullptr,
      void* callback_data = nullptr) {
    ze_api_version_t version = GetZeVersion();
    UNITRACE_ASSERT(
        ZE_MAJOR_VERSION(version) >= 1 &&
        ZE_MINOR_VERSION(version) >= 2);

    if (!SampleThisRank()) {
      return nullptr;
    }

    ze_driver_handle_t driver;
    uint32_t count = 1;
    if (ZE_FUNC(zeDriverGet)(&count, &driver) == ZE_RESULT_SUCCESS) {
      if (!SampleThisDevice(driver)) {
        return nullptr;
      }
      if (ZE_FUNC(zeDriverGetExtensionFunctionAddress)(driver, "zexKernelGetBaseAddress", (void **)&ZexKernelGetBaseAddress) != ZE_RESULT_SUCCESS) {
        ZexKernelGetBaseAddress = nullptr;
      }
    }
    else {
      std::cerr << "[ERROR] Unable to get Level Zero driver" << std::endl;
      return nullptr;
  }

    std::string data_dir_name = utils::GetEnv("UNITRACE_DataDir");
    bool reset_event_on_device = true;
    std::string reset_event_env = utils::GetEnv("UNITRACE_ResetEventOnDevice");
    if (!reset_event_env.empty() && reset_event_env == "0") {
      reset_event_on_device = false;
    }

    std::vector<std::string> include_kernels_vec = ParseFilterList(
        utils::GetEnv("UNITRACE_IncludeKernelsFile"),
        utils::GetEnv("UNITRACE_IncludeKernels")
    );
    std::vector<std::string> exclude_kernels_vec = ParseFilterList(
        utils::GetEnv("UNITRACE_ExcludeKernelsFile"),
        utils::GetEnv("UNITRACE_ExcludeKernels")
    );

    ZeCollector* collector = new ZeCollector(
      options, kcallback, fcallback, callback_data, data_dir_name, reset_event_on_device, include_kernels_vec, exclude_kernels_vec);

    UniMemory::ExitIfOutOfMemory((void *)(collector));

    ze_result_t status = ZE_RESULT_SUCCESS;
    zel_tracer_desc_t tracer_desc = {
        ZEL_STRUCTURE_TYPE_TRACER_EXP_DESC, nullptr, collector};
    zel_tracer_handle_t tracer = nullptr;
    status = ZE_FUNC(zelTracerCreate)(&tracer_desc, &tracer);
    if (status != ZE_RESULT_SUCCESS) {
      std::cerr << "[WARNING] Unable to create Level Zero tracer" << std::endl;
      delete collector;
      return nullptr;
    }

    collector->EnableTracing(tracer);

    collector->tracer_ = tracer;

    // Initialize extension API tracing (graph APIs, etc.)
    SetGlobalZeCollector(collector);

    return collector;
  }

  ZeCollector(const ZeCollector& that) = delete;
  ZeCollector& operator=(const ZeCollector& that) = delete;
  ZeCollector(ZeCollector&&) = delete;
  ZeCollector& operator=(ZeCollector&&) = delete;

  void FlushData() {
    // May run outside any tracing callback; a traced zeEventQueryStatus would
    // re-lock global_device_submissions_mutex_ on this thread.
    const ZeScopedTracingReentrancyGuard reentrancy_guard;

    ProcessAllCommandsSubmitted(nullptr);

    global_device_submissions_mutex_.lock();
    if (global_device_submissions_) {
      for (auto it = global_device_submissions_->begin(); it != global_device_submissions_->end();) {
        (*it)->Finalize();
        it = global_device_submissions_->erase(it);
      }
    }
    global_device_submissions_mutex_.unlock();

    DumpKernelProfiles();
  }

  void Finalize() {
    // The data is best effort at teardown; the tracer and the global collector
    // state below must be released even if writing it fails.
    try {
      FlushData();
    } catch (const std::exception& e) {
      std::cerr << "[WARNING] Failed to flush the collected data: " << e.what() << std::endl;
    }

#ifndef _WIN32
    // Not done on Windows: the process randomly dies inside zelTracerDestroy().
    // Teardown runs from DllMain(DLL_PROCESS_DETACH) at process exit, and the call
    // intermittently never returns -- it takes the process down before the trace is
    // closed, silently truncating the output. Only a fraction of runs are affected,
    // which is what made it look like malformed JSON rather than a crash.
    // Also skipped in a fork()-without-exec child: the tracing layer waits for
    // in-flight callbacks copied from the parent's other threads, which never
    // drain here, so zelTracerDestroy() would spin forever at exit.
    if (tracer_ != nullptr && !in_forked_child_) {
      ze_result_t status = ZE_FUNC(zelTracerDestroy)(tracer_);
      if (status != ZE_RESULT_SUCCESS) {
        std::cerr << "[WARNING] Failed to destroy tracer (status = 0x" << std::hex << status << std::dec << ")" << std::endl;
      }
    }
#endif /* _WIN32 */

    // Reset the global collector pointer for extension API tracing
    SetGlobalZeCollector(nullptr);

#ifndef _WIN32
    {
      const std::lock_guard<std::shared_mutex> lock(command_lists_mutex_);
      ReleaseRetiredCommandLists();
    }
#endif

    if (options_.metric_query) {
      for (auto it = metric_activations_.begin(); it != metric_activations_.end(); it++) {
        auto status = ZE_FUNC(zetContextActivateMetricGroups)(it->first, it->second, 0, nullptr);
        if (status != ZE_RESULT_SUCCESS) {
#ifndef _WIN32
          // on Windows, it is very possible that L0 has been unloaded or is being unloaded at this point and L0 calls may fail safely
          // so ignore the error
          std::cerr << "[WARNING] Failed to deactivate metric groups (status = 0x" << std::hex << status << std::dec << ")" << std::endl;
#endif /* _WIN32 */
        }
      }
      metric_activations_.clear();
      for (auto& context : metric_contexts_) {
        auto status = ZE_FUNC(zeContextDestroy)(context);
        if (status != ZE_RESULT_SUCCESS) {
#ifndef _WIN32
          // on Windows, it is very possible that L0 has been unloaded or is being unloaded at this point and L0 calls may fail safely
          // so ignore the error
          std::cerr << "[WARNING] Failed to destroy context for metrics query (status = 0x" << std::hex << status << std::dec << ")" << std::endl;
#endif /* _WIN32 */
        }
      }
      metric_contexts_.clear();

      for (ZeMetricsManager *mng: metricsManagers_) {
        delete mng;
      }
      metricsManagers_.clear();
    }
  }

  uint64_t CalculateTotalKernelTime() const {
    uint64_t total_time = 0;

    global_device_time_stats_mutex_.lock();
    if (global_device_time_stats_) {
      for (auto it = global_device_time_stats_->begin(); it != global_device_time_stats_->end(); it++) {
        total_time += it->second.execute_time_;
      }
    }
    global_device_time_stats_mutex_.unlock();

    return total_time;
  }

  void PrintKernelsTable(std::shared_ptr<UniLogger> logger) const {
    uint64_t total_time = 0;
    std::vector<std::string> knames;
    size_t max_name_size = 0;
    global_device_time_stats_mutex_.lock();

    AggregateDeviceTimeStats();

    std::set<std::pair<ZeKernelCommandNameKey, ZeKernelCommandTime>, utils::Comparator> sorted_list(
        global_device_time_stats_->begin(), global_device_time_stats_->end());

    for (auto& it : sorted_list) {
      total_time += it.second.execute_time_;
      std::string kname;
      if (it.first.tile_ >= 0) {
        kname = "Tile #" + std::to_string(it.first.tile_) + ": " + GetZeKernelCommandName(it.first.kernel_command_id_, it.first.group_count_, it.first.mem_size_, options_.verbose);
      }
      else {
        kname = GetZeKernelCommandName(it.first.kernel_command_id_, it.first.group_count_, it.first.mem_size_, options_.verbose);
      }
      if (kname.size() > max_name_size) {
        max_name_size = kname.size();
      }
      knames.push_back(kname);
    }

    if (total_time != 0) {
      // sizeof("Kernel") is 7, not 6
      std::string str(std::max(int(max_name_size - sizeof("Kernel") + 1), 0), ' ');
      str += "Kernel, " +
      std::string(std::max(int(kCallsLength - sizeof("Calls") + 1), 0), ' ') + "Calls, " +
      std::string(std::max(int(kTimeLength - sizeof("Time (ns)") + 1), 0), ' ') + "Time (ns), " +
        "    Time (%), " +
      std::string(std::max(int(kTimeLength - sizeof("Average (ns)") + 1), 0), ' ') + "Average (ns), " +
      std::string(std::max(int(kTimeLength - sizeof("Min (ns)") + 1), 0), ' ') + "Min (ns), " +
      std::string(std::max(int(kTimeLength - sizeof("Max (ns)") + 1), 0), ' ') + "Max (ns)\n";
      logger->Log(str);
      int i = 0;
      for (auto& it : sorted_list) {
        uint64_t call_count = it.second.call_count_;
        uint64_t time = it.second.execute_time_;
        uint64_t avg_time = time / call_count;
        uint64_t min_time = it.second.min_time_;
        uint64_t max_time = it.second.max_time_;
        float percent_time = (100.0f * time / total_time);

        str = std::string(std::max(int(max_name_size - knames[i].length()), 0), ' ');
        str += knames[i] + ", " +
        std::string(std::max(int(kCallsLength - std::to_string(call_count).length()), 0), ' ') +  std::to_string(call_count) + ", " +
        std::string(std::max(int(kTimeLength - std::to_string(time).length()), 0), ' ') + std::to_string(time) + ", " +
        std::string(std::max(int(sizeof("   Time (%)") - std::to_string(percent_time).length()), 0), ' ') +
        std::to_string(percent_time) + ", " +
        std::string(std::max(int(kTimeLength - std::to_string(avg_time).length()), 0), ' ') + std::to_string(avg_time) + ", " +
        std::string(std::max(int(kTimeLength - std::to_string(min_time).length()), 0), ' ') + std::to_string(min_time) + ", " +
        std::string(std::max(int(kTimeLength - std::to_string(max_time).length()), 0), ' ') + std::to_string(max_time) + "\n";
        logger->Log(str);
        i++;
      }

      str = "\n\n=== Kernel Properties ===\n\n";
      str = str + std::string(std::max(int(max_name_size - sizeof("Kernel") + 1), 0), ' ') +
        "Kernel, Compiled, SIMD, Number of Arguments, SLM Per Work Group, Private Memory Per Thread, Spill Memory Per Thread, Register File Size Per Thread\n";
      logger->Log(str);

      i = -1;
      kernel_command_properties_mutex_.lock_shared();

      for (auto& it : sorted_list) {
        ++i;
        auto kit = kernel_command_properties_->find(it.first.kernel_command_id_);
        if (kit == kernel_command_properties_->end()) {
          continue;
        }
        if (kit->second.type_ != KERNEL_COMMAND_TYPE_COMPUTE) {
          continue;
        }

        str = std::string(std::max(int(max_name_size - knames[i].length()), 0), ' ');
        str = str + knames[i] + "," +
          std::string(sizeof("Compiled") - sizeof("AOT") + 1, ' ') +
          (kit->second.aot_ ? "AOT" : "JIT") + "," +
          std::string(std::max(int(sizeof("SIMD") - ((kit->second.simd_width_ != 1) ? std::to_string(kit->second.simd_width_).length() : sizeof("ANY") - 1)), 0), ' ') +
          ((kit->second.simd_width_ != 1) ? std::to_string(kit->second.simd_width_) : "ANY") + "," +
          std::string(std::max(int(sizeof("Number of Arguments") - std::to_string(kit->second.nargs_).length()), 0), ' ') +
          std::to_string(kit->second.nargs_) + "," +
          std::string(std::max(int(sizeof("SLM Per Work Group") - std::to_string(kit->second.slmsize_).length()), 0), ' ') +
          std::to_string(kit->second.slmsize_) + "," +
          std::string(std::max(int(sizeof("Private Memory Per Thread") - std::to_string(kit->second.private_mem_size_).length()), 0), ' ') +
          std::to_string(kit->second.private_mem_size_) + "," +
          std::string(std::max(int(sizeof("Spill Memory Per Thread") - std::to_string(kit->second.spill_mem_size_).length()), 0), ' ') +
          std::to_string(kit->second.spill_mem_size_) + ",";
        if (kit->second.regsize_) {
          // report size if size is available
          str += std::string(std::max(int(sizeof("Register File Size Per Thread") - std::to_string(kit->second.regsize_).length()), 0), ' ') +
                 std::to_string(kit->second.regsize_) + "\n";
          }
        else {
          // report "unknown" otherwise
          str += std::string(sizeof("Register File Size Per Thread") - sizeof("unknown") + 1, ' ') +
                 "unknown\n";
        }
        logger->Log(str);
      }
      kernel_command_properties_mutex_.unlock_shared();
    }

    global_device_time_stats_mutex_.unlock();

  }

  void PrintSubmissionTable(std::shared_ptr<UniLogger> logger) const {
    uint64_t total_submit_time = 0;
    uint64_t total_append_time = 0;
    uint64_t total_device_time = 0;
    std::vector<std::string> knames;
    size_t max_name_size = 0;
    global_device_time_stats_mutex_.lock();

    AggregateDeviceTimeStats();

    std::set<std::pair<ZeKernelCommandNameKey, ZeKernelCommandTime>, utils::Comparator> sorted_list(
        global_device_time_stats_->begin(), global_device_time_stats_->end());

    for (auto& it : sorted_list) {
      total_device_time += it.second.execute_time_;
      total_append_time += it.second.append_time_;
      total_submit_time += it.second.submit_time_;
      std::string kname;
      if (it.first.tile_ >= 0) {
        kname = "Tile #" + std::to_string(it.first.tile_) + ": " + GetZeKernelCommandName(it.first.kernel_command_id_, it.first.group_count_, it.first.mem_size_, options_.verbose);
      }
      else {
        kname = GetZeKernelCommandName(it.first.kernel_command_id_, it.first.group_count_, it.first.mem_size_, options_.verbose);
      }
      if (kname.size() > max_name_size) {
        max_name_size = kname.size();
      }
      knames.push_back(std::move(kname));
    }

    if (total_device_time != 0) {

      //sizeof("Kernel") is 7, not 6
      std::string str(std::max(int(max_name_size - sizeof("Kernel") + 1), 0), ' ');

      str += "Kernel, " + std::string(std::max(int(kCallsLength - sizeof("Calls") + 1), 0), ' ') +
             "Calls, " + std::string(std::max(int(kTimeLength - sizeof("Append (ns)") + 1), 0), ' ') +
             "Append (ns),  Append (%), " +
             std::string(std::max(int(kTimeLength - sizeof("Submit (ns)") + 1), 0), ' ') +
             "Submit (ns),  Submit (%), " +
             std::string(std::max(int(kTimeLength - sizeof("Execute (ns)") + 1), 0), ' ') +
             "Execute (ns),  Execute (%)\n";

      logger->Log(str);

      int i = 0;
      for (auto& it : sorted_list) {
        uint64_t call_count = it.second.call_count_;
        float append_percent = 100.0f * it.second.append_time_ / total_append_time;
        float submit_percent = 100.0f * it.second.submit_time_ / total_submit_time;
        float device_percent = 100.0f * it.second.execute_time_ / total_device_time;
        str = std::string(std::max(int(max_name_size - knames[i].length()), 0), ' ') + knames[i] + ", ";
        str += std::string(std::max(int(kCallsLength - std::to_string(call_count).length()), 0), ' ') + std::to_string(call_count) + ", " +
               std::string(std::max(int(kTimeLength - std::to_string(it.second.append_time_).length()), 0), ' ') +
               std::to_string(it.second.append_time_) + ", " +
               std::string(std::max(int(sizeof("Append (%)") - std::to_string(append_percent).length()), 0), ' ') +
               std::to_string(append_percent) + ", " +
               std::string(std::max(int(kTimeLength - std::to_string(it.second.submit_time_).length()), 0), ' ') +
               std::to_string(it.second.submit_time_) + ", " +
               std::string(std::max(int(sizeof("Submit (%)") - std::to_string(submit_percent).length()), 0), ' ') +
               std::to_string(submit_percent) + ", " +
               std::string(std::max(int(kTimeLength - std::to_string(it.second.execute_time_).length()), 0), ' ') +
               std::to_string(it.second.execute_time_) + ", " +
               std::string(std::max(int(sizeof("Execute (%)") - std::to_string(device_percent).length()), 0), ' ') +
               std::to_string(device_percent) + "\n";
        logger->Log(str);
        i++;
      }
    }

    global_device_time_stats_mutex_.unlock();

  }

#ifndef _WIN32
  // Called from the atfork child handler (see tracer.cc).
  void MarkForkedChild() { in_forked_child_ = true; }
#endif /* _WIN32 */

  void DisableTracing() {
    // For Windows, level-zero might have been unloaded hence calling zelTracerSetEnabled may have undefined behavior, so skip calling it.
#ifndef _WIN32
    ze_result_t status = ZE_FUNC(zelTracerSetEnabled)(tracer_, false);
    UNITRACE_ASSERT(status == ZE_RESULT_SUCCESS);
#endif /* _WIN32 */
  }

  uint64_t CalculateTotalFunctionTime() const {
    global_host_time_stats_mutex_.lock();

    uint64_t total_time = 0;
    for (auto it = global_host_time_stats_->begin(); it != global_host_time_stats_->end(); it++) {
      total_time += it->second.total_time_;
    }

    global_host_time_stats_mutex_.unlock();

    return total_time;
  }

  void PrintFunctionsTable(std::shared_ptr<UniLogger> logger) const {
    global_host_time_stats_mutex_.lock();
    std::set<std::pair<uint32_t, ZeFunctionTime>, utils::Comparator> sorted_list(
      global_host_time_stats_->begin(), global_host_time_stats_->end());

    uint64_t total_time = 0;
    size_t max_name_size = 0;
    for (auto& stat : sorted_list) {
      total_time += stat.second.total_time_;
      if (get_symbol(API_TRACING_ID(stat.first)).size() > max_name_size) {
        max_name_size = get_symbol(API_TRACING_ID(stat.first)).size();
      }
    }

    if (total_time != 0) {
      std::string str(std::max(int(max_name_size - sizeof("Function") + 1), 0), ' ');
      str += "Function, " + std::string(std::max(int(kCallsLength - sizeof("Calls") + 1), 0), ' ') +
             "Calls, " + std::string(std::max(int(kTimeLength - sizeof("Time (ns)") + 1), 0), ' ') +
             "Time (ns),      Time (%), " + std::string(std::max(int(kTimeLength - sizeof("Average (ns)") + 1), 0), ' ') +
             "Average (ns), " + std::string(std::max(int(kTimeLength - sizeof("Min (ns)") + 1), 0), ' ') +
             "Min (ns), " + std::string(std::max(int(kTimeLength - sizeof("Max (ns)") + 1), 0), ' ') +
             "Max (ns)\n";
      logger->Log(str);
      for (auto& stat : sorted_list) {
        const std::string function = get_symbol(API_TRACING_ID(stat.first));
        uint64_t time = stat.second.total_time_;
        uint64_t call_count = stat.second.call_count_;
        uint64_t avg_time = time / call_count;
        uint64_t min_time = stat.second.min_time_;
        uint64_t max_time = stat.second.max_time_;
        float percent_time = 100.0f * time / total_time;
        str = std::string(std::max(int(max_name_size - function.length()), 0), ' ') + function + ", " +
              std::string(std::max(int(kCallsLength - std::to_string(call_count).length()), 0), ' ') + std::to_string(call_count) + ", " +
              std::string(std::max(int(kTimeLength - std::to_string(time).length()), 0), ' ') + std::to_string(time) + ", " +
              std::string(std::max(int(sizeof("    Time (%)") - std::to_string(percent_time).length()), 0), ' ') +
              std::to_string(percent_time) + ", " +
              std::string(std::max(int(kTimeLength - std::to_string(avg_time).length()), 0), ' ') + std::to_string(avg_time) + ", " +
              std::string(std::max(int(kTimeLength - std::to_string(min_time).length()), 0), ' ') + std::to_string(min_time) + ", " +
              std::string(std::max(int(kTimeLength - std::to_string(max_time).length()), 0), ' ') + std::to_string(max_time) + "\n";
        logger->Log(str);
      }
    }
    global_host_time_stats_mutex_.unlock();
  }

  void ProcessCommandsSubmitted(std::vector<uint64_t> *kids) {

    if (local_device_submissions_.IsFinalized()) {
      return;
    }

    global_device_submissions_mutex_.lock_shared();
    auto it = local_device_submissions_.commands_submitted_.begin();
    while (it != local_device_submissions_.commands_submitted_.end()) {
      ZeCommand *command = *it;

      bool processed = false;
      if ((command->device_global_timestamps_ != nullptr) || (command->timestamps_on_event_reset_!= nullptr)) {
        if (ZE_FUNC(zeEventQueryStatus)(command->timestamp_event_) == ZE_RESULT_SUCCESS) {
          ProcessCommandSubmitted(local_device_submissions_, command, kids, false);
          processed = true;
        }
      }
      else {
        if (ZE_FUNC(zeEventQueryStatus)(command->event_) == ZE_RESULT_SUCCESS) {
          ProcessCommandSubmitted(local_device_submissions_, command, kids, true);
          processed = true;
        }
      }
      if (processed) {
        // event_cache_.ReleaseEvent(command->event_) or event_cache_.ResetEvent(command->event_) is already called inside ProcessCommandSubmitted()
        local_device_submissions_.commands_free_pool_.push_back(command);
        it = local_device_submissions_.commands_submitted_.erase(it);
        continue;
      }
      ++it;
    }
    if (options_.metric_query) {
      ProcessCommandMetricQueriesSubmitted(local_device_submissions_);
    }
    global_device_submissions_mutex_.unlock_shared();
  }

  void ProcessAllCommandsSubmitted(std::vector<uint64_t> *kids) {
    if (local_device_submissions_.IsFinalized()) {
      return;
    }

    global_device_submissions_mutex_.lock();
    if (global_device_submissions_) {
      for (auto s : *global_device_submissions_) {
        auto& local_submissions = *s;
        auto it = local_submissions.commands_submitted_.begin();
        while (it != local_submissions.commands_submitted_.end()) {
          ZeCommand *command = *it;

          bool processed = false;
          if ((command->device_global_timestamps_ != nullptr) || (command->timestamps_on_event_reset_ != nullptr)) {
            if (ZE_FUNC(zeEventQueryStatus)(command->timestamp_event_) == ZE_RESULT_SUCCESS) {
              ProcessCommandSubmitted(local_submissions, command, kids, false);
              processed = true;
            }
          }
          else {
            if (ZE_FUNC(zeEventQueryStatus)(command->event_) == ZE_RESULT_SUCCESS) {
              ProcessCommandSubmitted(local_submissions, command, kids, true);
              processed = true;
            }
          }
          if (processed) {
            // event_cache_.ReleaseEvent(command->event_) or event_cache_.ResetEvent(command->event_) is already called inside ProcessCommandSubmitted()
            local_submissions.commands_free_pool_.push_back(command);
            it = local_submissions.commands_submitted_.erase(it);
            continue;
          }
          ++it;
        }
        if (options_.metric_query) {
          ProcessCommandMetricQueriesSubmitted(local_submissions);
        }
      }
    }
    global_device_submissions_mutex_.unlock();
  }

  void FinalizeDeviceSubmissions(std::vector<uint64_t> *kids) {

    // Do not acquire any locks!
    auto it = local_device_submissions_.commands_submitted_.begin();
    while (it != local_device_submissions_.commands_submitted_.end()) {
      ZeCommand *command = *it;

      bool processed = false;
      if ((command->device_global_timestamps_ != nullptr) || (command->timestamps_on_event_reset_ != nullptr)) {
        if (ZE_FUNC(zeEventQueryStatus)(command->timestamp_event_) == ZE_RESULT_SUCCESS) {
          ProcessCommandSubmitted(local_device_submissions_, command, kids, false);
          processed = true;
        }
      }
      else {
        if (ZE_FUNC(zeEventQueryStatus)(command->event_) == ZE_RESULT_SUCCESS) {
          ProcessCommandSubmitted(local_device_submissions_, command, kids, true);
          processed = true;
        }
      }
      if (processed) {
        // event_cache_.ReleaseEvent(command->event_) or event_cache_.ResetEvent(command->event_) is already called inside ProcessCommandSubmitted()
        local_device_submissions_.commands_free_pool_.push_back(command);
        it = local_device_submissions_.commands_submitted_.erase(it);
        continue;
      }
      ++it;
    }
    if (options_.metric_query) {
      ProcessCommandMetricQueriesSubmitted(local_device_submissions_);
    }
  }

 private: // Implementation

  ZeCollector(
      CollectorOptions options,
      OnZeKernelFinishCallback kcallback,
      OnZeFunctionFinishCallback fcallback,
      void* /* callback_data */,
      std::string& data_dir_name,
      bool reset_event_on_device,
      const std::vector<std::string>& include_kernels = {},
      const std::vector<std::string>& exclude_kernels = {})
      : logger_factory_(LoggerFactory::Create()),
        options_(options),
        kcallback_(kcallback),
        fcallback_(fcallback),
        reset_event_on_device_(reset_event_on_device),
        event_cache_(ZE_EVENT_POOL_FLAG_KERNEL_TIMESTAMP),
        include_kernels_(include_kernels),
        exclude_kernels_(exclude_kernels) {
    data_dir_name_ = data_dir_name;
    // Create loggers using the factory
    if (options_.call_logging) {
      logger_ = logger_factory_->GetLogger(LOGGER_TYPE_TRACE_CALL_LOGGING);
    }
    if (options_.device_timeline) {
      logger_device_timeline_ = logger_factory_->GetLogger(LOGGER_TYPE_TRACE_DEVICE_TIMELINE);
    }
    EnumerateAndSetupDevices();
    counter_based_event_devices_ = CounterBasedEventDevices();
    InitializeKernelCommandProperties();
  }

  void InitializeKernelCommandProperties(void) {
    kernel_command_properties_mutex_.lock();
    if (active_command_properties_ == nullptr) {
      active_command_properties_ = new std::map<uint64_t, ZeKernelCommandProperties>;
      UniMemory::ExitIfOutOfMemory((void *)(active_command_properties_));
    }
    if (active_kernel_properties_ == nullptr) {
      active_kernel_properties_ = new std::map<ze_kernel_handle_t, ZeKernelCommandProperties>;
      UniMemory::ExitIfOutOfMemory((void *)(active_kernel_properties_));
    }
    if (kernel_command_properties_ == nullptr) {
      kernel_command_properties_ = new std::map<uint64_t, ZeKernelCommandProperties>;
      UniMemory::ExitIfOutOfMemory((void *)(kernel_command_properties_));
    }
    if (stall_kernel_ids_ == nullptr) {
      stall_kernel_ids_ = new std::map<std::pair<uint32_t, uint64_t>, uint64_t>;
      UniMemory::ExitIfOutOfMemory((void *)(stall_kernel_ids_));
    }

    for (uint32_t i = 0; i <= uint32_t(ZeDeviceCommandHandle::LastCommand); i++) {
      ZeKernelCommandProperties desc{};

      desc.name_ = device_command_names[i];
      desc.id_ = UniKernelId::GetKernelId();
      desc.kernel_id_ = desc.id_;
      if (i < uint32_t(ZeDeviceCommandHandle::Barrier)) {
        desc.type_ = KERNEL_COMMAND_TYPE_MEMORY;
      }
      else {
        desc.type_ = KERNEL_COMMAND_TYPE_COMMAND;
      }

      ZeKernelCommandProperties desc2;
      desc2 = desc;

      active_command_properties_->insert({uint64_t(i), std::move(desc)});
      kernel_command_properties_->insert({desc2.id_, std::move(desc2)});
    }
    kernel_command_properties_mutex_.unlock();
  }

  // Commands appended to in-order immediate command lists, directly or captured
  // into a graph, are timed with counter-based events (DEVICE_TIMESTAMP |
  // GRAPH_EXTERNAL). Their timestamps are read cheaply from the host, while
  // regular events can live in device memory and cost microseconds per read,
  // stalling the next submission or graph replay (UNITRACEI-256).
  // Graph capture and GRAPH_EXTERNAL are Level Zero 1.17. Drivers built before
  // GRAPH_EXTERNAL was honored in graphs (compute-runtime, September 2026) accept
  // the flag but ignore it: the host then reads graph-internal events, which
  // loses records, and some older drivers hang. So the device's driver must
  // report Level Zero 1.17 and be an Intel GPU driver of at least build 40092,
  // the first build verified to work. The decision is per device: another
  // Level Zero driver on the host (e.g. an NPU driver) must not disable it.
  // UNITRACE_CounterBasedEvents=0 keeps regular events.
  // Must be called after EnumerateAndSetupDevices().
  std::set<ze_device_handle_t> CounterBasedEventDevices() {
    // Intel GPU driver: driverVersion is 0x01030000 + the compute-runtime build number.
    constexpr uint32_t kIntelGpuDriverVersionBase = 0x01030000;
    constexpr uint32_t kMinIntelGpuDriverBuild = 40092;
    constexpr uint32_t kIntelVendorId = 0x8086;

    std::set<ze_device_handle_t> supported;
    if (utils::GetEnv("UNITRACE_CounterBasedEvents") == "0") {
      return supported;
    }
    if (!ZE_HAVE_FUNC(zeEventCounterBasedCreate) || !ZE_HAVE_FUNC(zeDriverGetApiVersion) ||
        !ZE_HAVE_FUNC(zeDriverGetProperties)) {
      return supported;
    }

    std::map<ze_driver_handle_t, bool> driver_supported;
    auto is_driver_supported = [&](ze_driver_handle_t driver) {
      auto it = driver_supported.find(driver);
      if (it != driver_supported.end()) {
        return it->second;
      }
      bool ok = false;
      ze_api_version_t version;
      ze_driver_properties_t properties{ZE_STRUCTURE_TYPE_DRIVER_PROPERTIES};
      if (ZE_FUNC(zeDriverGetApiVersion)(driver, &version) == ZE_RESULT_SUCCESS &&
          static_cast<uint32_t>(version) >= static_cast<uint32_t>(ZE_MAKE_VERSION(1, 17)) &&
          ZE_FUNC(zeDriverGetProperties)(driver, &properties) == ZE_RESULT_SUCCESS &&
          properties.driverVersion >= kIntelGpuDriverVersionBase + kMinIntelGpuDriverBuild) {
        ok = true;
      }
      driver_supported[driver] = ok;
      return ok;
    };

    devices_mutex_.lock_shared();
    for (auto& [device, desc] : *devices_) {
      ze_device_properties_t props{ZE_STRUCTURE_TYPE_DEVICE_PROPERTIES};
      if (ZE_FUNC(zeDeviceGetProperties)(device, &props) != ZE_RESULT_SUCCESS ||
          props.type != ZE_DEVICE_TYPE_GPU || props.vendorId != kIntelVendorId) {
        continue;
      }
      if (desc.driver_ != nullptr && is_driver_supported(desc.driver_)) {
        supported.insert(device);
      }
    }
    devices_mutex_.unlock_shared();
    return supported;
  }

  void EnumerateAndSetupDevices() {
    if (devices_ == nullptr) {
      devices_ = new std::map<ze_device_handle_t, ZeDevice>;
      UniMemory::ExitIfOutOfMemory((void *)(devices_));
    }

    ze_result_t status = ZE_RESULT_SUCCESS;
    uint32_t num_drivers = 0;
    status = ZE_FUNC(zeDriverGet)(&num_drivers, nullptr);
    if (status != ZE_RESULT_SUCCESS) {
      std::cerr << "[ERROR] Unable to get driver" << std::endl;
      exit(-1);
    }

    if (num_drivers > 0) {
      int32_t did = 0;
      std::vector<ze_driver_handle_t> drivers(num_drivers);
      std::vector<ze_context_handle_t> contexts;
      status = ZE_FUNC(zeDriverGet)(&num_drivers, drivers.data());
      if (status != ZE_RESULT_SUCCESS) {
        std::cerr << "[ERROR] Unable to get driver" << std::endl;
        exit(-1);
      }

      for (auto driver : drivers) {
        ze_context_handle_t context = nullptr;
        if (options_.metric_query) {
          ze_context_desc_t cdesc = {ZE_STRUCTURE_TYPE_CONTEXT_DESC, nullptr, 0};

          status = ZE_FUNC(zeContextCreate)(driver, &cdesc, &context);
          if (status != ZE_RESULT_SUCCESS) {
            std::cerr << "[ERROR] Unable to create context for metrics" << std::endl;
            exit(-1);
          }
          metric_contexts_.push_back(context);
        }

        uint32_t num_devices = 0;
        status = ZE_FUNC(zeDeviceGet)(driver, &num_devices, nullptr);
        if (status != ZE_RESULT_SUCCESS) {
          std::cerr << "[WARNING] Unable to get device" << std::endl;
          num_devices = 0;
        }
        if (num_devices) {
          std::vector<ze_device_handle_t> devices(num_devices);
          status = ZE_FUNC(zeDeviceGet)(driver, &num_devices, devices.data());
          if (status != ZE_RESULT_SUCCESS) {
            std::cerr << "[WARNING] Unable to get device" << std::endl;
            devices.clear();
          }
          for (auto device : devices) {
            ZeDevice desc;

            desc.device_ = device;
            desc.id_ = did;
            desc.parent_id_ = -1;  // no parent
            desc.parent_device_ = nullptr;
            desc.subdevice_id_ = -1;  // not a subdevice

            ze_device_properties_t props{ZE_STRUCTURE_TYPE_DEVICE_PROPERTIES_1_2};
            ze_result_t status = ZE_FUNC(zeDeviceGetProperties)(device, &props);
            UNITRACE_ASSERT(status == ZE_RESULT_SUCCESS);
            UNITRACE_ASSERT(props.timerResolution != 0);

            desc.device_timer_frequency_ = props.timerResolution;
            desc.device_timer_mask_ = (props.kernelTimestampValidBits == 64) ? (std::numeric_limits<uint64_t>::max)() : ((1ull << props.kernelTimestampValidBits) - 1ull);
            desc.device_ns_per_cycle_ = static_cast<double>(NSEC_IN_SEC) / static_cast<double>(props.timerResolution);

            ze_pci_ext_properties_t pci_device_properties;
            status = ZE_FUNC(zeDevicePciGetPropertiesExt)(device, &pci_device_properties);
            if (status != ZE_RESULT_SUCCESS) {
              std::cerr << "[WARNING] Unable to get device PCI properties" << std::endl;
              memset(&pci_device_properties, 0, sizeof(pci_device_properties));  // dummy device properties
            }
            desc.pci_properties_ = pci_device_properties;

            desc.driver_ = driver;
            desc.context_ = context;

            uint32_t num_sub_devices = 0;
            status = ZE_FUNC(zeDeviceGetSubDevices)(device, &num_sub_devices, nullptr);

            if (status != ZE_RESULT_SUCCESS) {
              std::cerr << "[WARNING] Unable to get sub-devices" << std::endl;
              desc.num_subdevices_ = 0;
            }
            else {
              desc.num_subdevices_ = num_sub_devices;
            }

            if (options_.metric_query) {
              zet_metric_group_handle_t group = nullptr;
              ZeMetricsManager* metricsManager = ZeMetricsManager::CreateMetricGroups(device, ZET_METRIC_GROUP_SAMPLING_TYPE_FLAG_EVENT_BASED, utils::GetEnv("UNITRACE_MetricConfig"), utils::GetEnv("UNITRACE_MetricGroup"));

              if (metricsManager != nullptr && metricsManager->GetMetricGroups() != nullptr) {
                group = metricsManager->GetMetricGroups()[0];
              }

              if (group == nullptr) {
                std::cerr << "[ERROR] Unable to get metric group. Please make sure the metric group is valid and supported" << std::endl;
                exit(-1);
              }

              metricsManagers_.push_back(metricsManager);

              status = ZE_FUNC(zetContextActivateMetricGroups)(context, device, 1, &group);
              if (status != ZE_RESULT_SUCCESS) {
                std::cerr << "[ERROR] Unable to activate metric groups" << std::endl;
                exit(-1);
              }
              metric_activations_.insert({context, device});

              desc.metric_group_ = group;
            }
            else {
              desc.metric_group_ = nullptr;
            }

            uint64_t host_time;
            uint64_t ticks;

            status = ZE_FUNC(zeDeviceGetGlobalTimestamps)(device, &host_time, &ticks);
            if (status != ZE_RESULT_SUCCESS) {
              std::cerr << "[ERROR] Unable to get global timestamps" << std::endl;
              exit(-1);
            }

            desc.host_time_origin_ = host_time;

            // Get device name
            ze_device_properties_t device_properties = {};
            device_properties.stype = ZE_STRUCTURE_TYPE_DEVICE_PROPERTIES;
            status = ZE_FUNC(zeDeviceGetProperties)(device, &device_properties);
            if (status == ZE_RESULT_SUCCESS) {
              desc.device_name_ = std::move(std::string(device_properties.name));
            } else {
              desc.device_name_ = "";
              std::cerr << "[WARNING] zeDeviceGetProperties failed with error code : " << status << std::endl;
            }

            // query group ordinal
            uint32_t count = 0;
            status = ZE_FUNC(zeDeviceGetCommandQueueGroupProperties)(device, &count, nullptr);
            if (status != ZE_RESULT_SUCCESS || count == 0) {
              std::cerr << "[WARNING] zeDeviceGetCommandQueueGroupProperties failed with error code : " << status << std::endl;
            } else {
              std::vector<ze_command_queue_group_properties_t> props(count);
              status = ZE_FUNC(zeDeviceGetCommandQueueGroupProperties)(device, &count, props.data());
              if (status != ZE_RESULT_SUCCESS) {
                std::cerr << "[WARNING] zeDeviceGetCommandQueueGroupProperties failed with error code : " << status << std::endl;
              } else {
                desc.queue_engine_prop_.resize(count);
                for (uint32_t i = 0; i < count; ++i) {
                  if (props[i].flags & ZE_COMMAND_QUEUE_GROUP_PROPERTY_FLAG_COMPUTE) {
                    desc.queue_engine_prop_[i] = ZE_QUEUE_COMPUTE_ENGINE;
                  } else if (props[i].flags & ZE_COMMAND_QUEUE_GROUP_PROPERTY_FLAG_COPY) {
                    desc.queue_engine_prop_[i] = ZE_QUEUE_COPY_ENGINE;
                  } else {
                    desc.queue_engine_prop_[i] = ZE_QUEUE_UNKNOWN_ENGINE;
                  }
                }
              }
            }

            devices_->insert({device, std::move(desc)});

            if (num_sub_devices > 0) {
              std::vector<ze_device_handle_t> sub_devices(num_sub_devices);

              status = ZE_FUNC(zeDeviceGetSubDevices)(device, &num_sub_devices, sub_devices.data());
              if (status != ZE_RESULT_SUCCESS) {
                std::cerr << "[WARNING] Unable to get sub-devices" << std::endl;
                num_sub_devices = 0;
              }

              for (uint32_t j = 0; j < num_sub_devices; j++) {
                ZeDevice sub_desc;

                sub_desc.device_ = sub_devices[j];
                sub_desc.parent_id_ = did;
                sub_desc.parent_device_ = device;
                sub_desc.num_subdevices_ = 0;
                sub_desc.subdevice_id_ = j;
                sub_desc.id_ = did;  // take parent device's id

                ze_device_properties_t props{ZE_STRUCTURE_TYPE_DEVICE_PROPERTIES_1_2};
                ze_result_t status = ZE_FUNC(zeDeviceGetProperties)(sub_devices[j], &props);
                UNITRACE_ASSERT(status == ZE_RESULT_SUCCESS);
                UNITRACE_ASSERT(props.timerResolution != 0);

                sub_desc.device_timer_frequency_ = props.timerResolution;
                sub_desc.device_timer_mask_ = (props.kernelTimestampValidBits == 64) ? (std::numeric_limits<uint64_t>::max)() : ((1ull << props.kernelTimestampValidBits) - 1ull);
                sub_desc.device_ns_per_cycle_ = static_cast<double>(NSEC_IN_SEC) / static_cast<double>(props.timerResolution);

                ze_pci_ext_properties_t pci_device_properties;
                status = ZE_FUNC(zeDevicePciGetPropertiesExt)(sub_devices[j], &pci_device_properties);
                if (status != ZE_RESULT_SUCCESS) {
                  std::cerr << "[WARNING] Unable to get device PCI properties" << std::endl;
                  memset(&pci_device_properties, 0, sizeof(pci_device_properties)); // dummy device properties
                }
                sub_desc.pci_properties_ = pci_device_properties;

                uint64_t ticks;
                uint64_t host_time;
                status = ZE_FUNC(zeDeviceGetGlobalTimestamps)(sub_devices[j], &host_time, &ticks);
                if (status != ZE_RESULT_SUCCESS) {
                  std::cerr << "[ERROR] Unable to get global timestamps" << std::endl;
                  exit(-1);
                }

                sub_desc.host_time_origin_ = host_time;

                sub_desc.driver_ = driver;
                sub_desc.context_ = context;

                sub_desc.metric_group_ = nullptr;

                // Get sub-device name
                ze_device_properties_t device_properties = {};
                device_properties.stype = ZE_STRUCTURE_TYPE_DEVICE_PROPERTIES;
                status = ZE_FUNC(zeDeviceGetProperties)(sub_devices[j], &device_properties);
                if (status == ZE_RESULT_SUCCESS) {
                  sub_desc.device_name_ = std::move(std::string(device_properties.name));
                } else {
                  sub_desc.device_name_ = "";
                  std::cerr << "[WARNING] zeDeviceGetProperties failed with error code : " << status << std::endl;
                }

                // query group ordinal
                count = 0;
                status = ZE_FUNC(zeDeviceGetCommandQueueGroupProperties)(sub_devices[j], &count, nullptr);
                if (status != ZE_RESULT_SUCCESS || count == 0) {
                  std::cerr << "[WARNING] zeDeviceGetCommandQueueGroupProperties failed with error code : " << status << std::endl;
                } else {
                  std::vector<ze_command_queue_group_properties_t> props(count);
                  status = ZE_FUNC(zeDeviceGetCommandQueueGroupProperties)(sub_devices[j], &count, props.data());
                  if (status != ZE_RESULT_SUCCESS) {
                    std::cerr << "[WARNING] zeDeviceGetCommandQueueGroupProperties failed with error code : " << status << std::endl;
                  } else {
                    sub_desc.queue_engine_prop_.resize(count);
                    for (uint32_t i = 0; i < count; ++i) {
                      if (props[i].flags & ZE_COMMAND_QUEUE_GROUP_PROPERTY_FLAG_COMPUTE) {
                        sub_desc.queue_engine_prop_[i] = ZE_QUEUE_COMPUTE_ENGINE;
                      } else if (props[i].flags & ZE_COMMAND_QUEUE_GROUP_PROPERTY_FLAG_COPY) {
                        sub_desc.queue_engine_prop_[i] = ZE_QUEUE_COPY_ENGINE;
                      } else {
                        sub_desc.queue_engine_prop_[i] = ZE_QUEUE_UNKNOWN_ENGINE;
                      }
                    }
                  }
                }

                devices_->insert({sub_devices[j], std::move(sub_desc)});
              }
            }
            did++;
          }
        }
      }
    }
  }

  static std::string PrintTypedValue(const zet_typed_value_t& typed_value) {
    switch (typed_value.type) {
      case ZET_VALUE_TYPE_UINT32:
        return std::to_string(typed_value.value.ui32);
      case ZET_VALUE_TYPE_UINT64:
        return std::to_string(typed_value.value.ui64);
      case ZET_VALUE_TYPE_FLOAT32:
        return std::to_string(typed_value.value.fp32);
      case ZET_VALUE_TYPE_FLOAT64:
        return std::to_string(typed_value.value.fp64);
      case ZET_VALUE_TYPE_BOOL8:
        return std::to_string(static_cast<uint32_t>(typed_value.value.b8));
      default:
        UNITRACE_ASSERT(0);
        break;
    }
    return "";   //in case of error returns empty string.
  }

  inline static std::string GetMetricUnits(const char* units) {
    UNITRACE_ASSERT(units != nullptr);

    std::string result = units;
    if (result.find("null") != std::string::npos) {
      result = "";
    } else if (result.find("percent") != std::string::npos) {
      result = "%";
    }

    return result;
  }

  static uint32_t GetMetricCount(zet_metric_group_handle_t group) {
    UNITRACE_ASSERT(group != nullptr);

    zet_metric_group_properties_t group_props{};
    group_props.stype = ZET_STRUCTURE_TYPE_METRIC_GROUP_PROPERTIES;
    ze_result_t status = ZE_FUNC(zetMetricGroupGetProperties)(group, &group_props);
    if (status != ZE_RESULT_SUCCESS) {
      std::cerr << "[ERROR] Failed to get metric group properties (status = 0x" << std::hex << status << std::dec << ")." << std::endl;
      exit(-1);
    }

    return group_props.metricCount;
  }

  static std::vector<std::string> GetMetricNames(zet_metric_group_handle_t group) {
    UNITRACE_ASSERT(group != nullptr);

    uint32_t metric_count = GetMetricCount(group);
    UNITRACE_ASSERT(metric_count > 0);

    std::vector<zet_metric_handle_t> metrics(metric_count);
    ze_result_t status = ZE_FUNC(zetMetricGet)(group, &metric_count, metrics.data());
    UNITRACE_ASSERT(status == ZE_RESULT_SUCCESS);
    UNITRACE_ASSERT(metric_count == metrics.size());

    std::vector<std::string> names;
    for (auto metric : metrics) {
      zet_metric_properties_t metric_props{
          ZET_STRUCTURE_TYPE_METRIC_PROPERTIES, };
      status = ZE_FUNC(zetMetricGetProperties)(metric, &metric_props);
      UNITRACE_ASSERT(status == ZE_RESULT_SUCCESS);

      std::string units = GetMetricUnits(metric_props.resultUnits);
      std::string name = metric_props.name;
      if (!units.empty()) {
        name += "[" + units + "]";
      }
      names.push_back(std::move(name));
    }

    return names;
  }

  bool QueryKernelCommandMetrics(ZeDeviceSubmissions& submissions, ZeCommandMetricQuery *command_metric_query, bool collect_data) {

    ze_result_t status;
    if ((status = ZE_FUNC(zeEventQueryStatus)(command_metric_query->metric_query_event_)) == ZE_RESULT_SUCCESS) {

      auto it = submissions.kernel_profiles_.find(command_metric_query->instance_id_);
      if (it != submissions.kernel_profiles_.end()) {
        if (collect_data) {
          size_t size = 0;
          status = ZE_FUNC(zetMetricQueryGetData)(command_metric_query->metric_query_, &size, nullptr);
          if ((status == ZE_RESULT_SUCCESS) && (size > 0)) {

            auto kmetrics = std::make_shared<std::vector<uint8_t>>(size);
            size_t size2 = size;
            status = ZE_FUNC(zetMetricQueryGetData)(command_metric_query->metric_query_, &size2, kmetrics->data());
            if (size2 == size) {
              it->second.metrics_ = std::move(kmetrics);
            }
          }
        }
      } else {
        return false;
      }
      event_cache_.ResetEvent(command_metric_query->metric_query_event_);
      query_pools_.ResetQuery(command_metric_query->metric_query_);
      if (command_metric_query->immediate_) {
        event_cache_.ReleaseEvent(command_metric_query->metric_query_event_);
        query_pools_.PutQuery(command_metric_query->metric_query_);
      }
      command_metric_query->metric_query_event_ = nullptr;
      command_metric_query->metric_query_ = nullptr;

      return true;
    }
    else {
      return false;
    }
  }

  void ProcessCommandMetricQueriesSubmitted(ZeDeviceSubmissions& submissions) {
    // This runs while a caller (ProcessAllCommandsSubmitted/ProcessCommandsSubmitted)
    // holds global_device_submissions_mutex_. Querying the collection state must
    // not synchronously fire the session-stopped flush here: OnSessionStopped() ->
    // UniTracer::Flush() -> FlushData() -> ProcessAllCommandsSubmitted() would
    // re-enter the collector and deadlock on that non-recursive mutex
    // (std::system_error / EDEADLK). Defer the notification so it fires from a safe
    // top-level call site (the next OnEnter*Append* callback) instead.
    bool collect_data = UniController::IsCollectionEnabled(/*defer_callback=*/true);
    for (auto it = submissions.metric_queries_submitted_.begin(); it != submissions.metric_queries_submitted_.end();) {
      if (QueryKernelCommandMetrics(submissions, *it, collect_data)) {
          submissions.metric_queries_free_pool_.push_back(*it);
          it = submissions.metric_queries_submitted_.erase(it);
      }
      else {
        it++;
      }
    }
  }

  void DumpKernelProfiles(void) {

    const std::lock_guard<std::mutex> lock(global_kernel_profiles_mutex_);
    if (global_kernel_profiles_.size() == 0) {
      return;
    }

    if (options_.metric_stream) {
      devices_mutex_.lock_shared();
      std::map<int32_t, std::vector<ZeKernelProfileRecord *>> device_kprofiles; // kernel profiles by device;
      for (auto it = global_kernel_profiles_.begin(); it != global_kernel_profiles_.end(); it++) {
        int32_t device_id = -1;
        auto dit = devices_->find(it->second.device_);
        if (dit != devices_->end()) {
          device_id = dit->second.id_;
        }
        if (device_id == -1) {
          continue;
        }
        auto dpit = device_kprofiles.find(device_id);
        if (dpit == device_kprofiles.end()) {
          std::vector<ZeKernelProfileRecord *> kprofiles;
          kprofiles.push_back(&(it->second));
          device_kprofiles.insert({device_id, std::move(kprofiles)});
        }
        else {
          dpit->second.push_back(&(it->second));
        }
      }
      devices_mutex_.unlock_shared();

      for (auto& profiles : device_kprofiles) {
        std::shared_ptr<UniLogger> ktime_logger = logger_factory_->GetDeviceLogger(LOGGER_TYPE_KTIME, profiles.first, true, true);
        if (ktime_logger == nullptr) {
              std::cerr << "[ERROR] Failed to create kernel times data file" << std::endl;
              exit(-1);
        }
        for (auto& prof : profiles.second) {
          for (auto& ts : prof->timestamps_) {
            std::string kname = GetZeKernelCommandName(prof->kernel_command_id_, prof->group_count_, prof->mem_size_);
            ktime_logger->Log(std::to_string(ts.subdevice_id) + "\n");
            ktime_logger->Log(std::to_string(prof->instance_id_) + "\n");
            ktime_logger->Log(std::to_string(ts.metric_start) + "\n");
            ktime_logger->Log(std::to_string(ts.metric_end) + "\n");
            ktime_logger->Log(kname + "\n");
          }
        }
        ktime_logger->Flush();
      }

      return;
    }

    if (!options_.metric_query) {
      return;
    }

    // metric query

#ifdef _WIN32
    // On Windows, L0 may be unloaded by now, so the metric data is saved to
    // <data_dir>/.metrics.<pid>.q and computed in the parent process. Each entry: device id
    // (int32_t), kernel name size (size_t), kernel name, instance id (uint64_t), metric
    // data size (uint64_t), metric data.

    std::string fpath = logger_factory_->GenerateLogFileName(LOGGER_TYPE_METRICS_QUERY_TEMP);
    // Append: FlushData() can run more than once (an explicit flush and again
    // from Finalize()); entries are erased from global_kernel_profiles_ once
    // written, so appending never duplicates data, while truncation would
    // discard everything dumped by an earlier flush.
    std::ofstream mf(fpath, std::ios::binary | std::ios::app);

    if (!mf) {
        std::cerr << "[ERROR] Failed to create metric data file" << std::endl;
        exit(-1);
    }

    while (1) {
      if (global_kernel_profiles_.empty()) {
        break;  // done
      }
      ze_device_handle_t device = nullptr;
      int32_t did = -1;
      for (auto it = global_kernel_profiles_.begin(); it != global_kernel_profiles_.end();) {
        if ((it->second.metrics_ == nullptr) || it->second.metrics_->empty() || (it->second.device_ == nullptr)) {
          // skip empty entries
          it = global_kernel_profiles_.erase(it);
          continue;
        }

        if (device == nullptr) {
          devices_mutex_.lock_shared();
          auto it2 = devices_->find(it->second.device_);

          if (it2 == devices_->end()) {
            devices_mutex_.unlock_shared();
            // should never get here
            it = global_kernel_profiles_.erase(it);
            continue;
          }

          device = it->second.device_;
          did = it2->second.id_;
          devices_mutex_.unlock_shared();
        }
        else {
          if (it->second.device_ != device) {
            it++;  // different device, dump later
            continue;
          }
        }

        std::string kname = GetZeKernelCommandName(it->second.kernel_command_id_, it->second.group_count_, it->second.mem_size_);
        if (kname.empty()) {
          // skip invalid kernels; should never get here
          it = global_kernel_profiles_.erase(it);
          continue;
        }

        mf.write(reinterpret_cast<char *>(&did), sizeof(int32_t));
        size_t kname_size = kname.size();
        mf.write(reinterpret_cast<char *>(&(kname_size)), sizeof(size_t));
        mf.write(kname.c_str(), kname_size);
        mf.write(reinterpret_cast<char *>(&(it->second.instance_id_)), sizeof(uint64_t));
        uint64_t metrics_size =  it->second.metrics_->size();
        mf.write(reinterpret_cast<char *>(&(metrics_size)), sizeof(uint64_t));
        mf.write(reinterpret_cast<char *>(it->second.metrics_->data()), it->second.metrics_->size());
        it = global_kernel_profiles_.erase(it);
      }
    }

    mf.close();

#else /* LINUX */

    std::shared_ptr<UniLogger> metric_logger = nullptr;

    std::cerr << "[INFO] Post-processing metric data is in progress. "
              << "This may take a while, please do not interrupt." << std::endl;
    while (1) {
      if (global_kernel_profiles_.empty()) {
        break;  // done
      }
      ze_device_handle_t device = nullptr;
      int did = -1;
      zet_metric_group_handle_t group = nullptr;
      std::vector<std::string> metric_names;
      std::string counter_header;
      for (auto it = global_kernel_profiles_.begin(); it != global_kernel_profiles_.end();) {
        if ((it->second.metrics_ == nullptr) || it->second.metrics_->empty()) {
          it = global_kernel_profiles_.erase(it);
          continue;
        }

        if (it->second.device_ == nullptr) {
          // should never get here
          it = global_kernel_profiles_.erase(it);
          continue;
        }

        if (device == nullptr) {
          devices_mutex_.lock_shared();
          auto it2 = devices_->find(it->second.device_);

          if (it2 == devices_->end()) {
            devices_mutex_.unlock_shared();
            // should never get here
            it = global_kernel_profiles_.erase(it);
            continue;
          }

          device = it->second.device_;
          did = it2->second.id_;
          group = it2->second.metric_group_;
          metric_names = GetMetricNames(it2->second.metric_group_);
          devices_mutex_.unlock_shared();
          UNITRACE_ASSERT(!metric_names.empty());

          metric_logger = logger_factory_->GetDeviceLogger(LOGGER_TYPE_METRICS_QUERY, did, true, true);
          if (metric_logger == nullptr) {
            std::cerr << "[ERROR] Failed to create metric query data file" << std::endl;
            exit(-1);
          }

          if (logger_factory_->IsLegacy()) {
            metric_logger->Log("\n=== Device #" + std::to_string(did) + " Metrics ===\n");
          }

          // Query metrics are written as a self-contained section per kernel-instance, the
          // shape time-based sampling also uses, less the SubDeviceId column:
          //   Kernel, GlobalInstanceId              <- section label, naming the identity
          //   "<name>", <instance id>                  the section carries
          //   [SubDeviceId, ]<counter names...>     <- column header: the sub-device, then
          //   [<sub-device>, ]<counter values...>      all metrics in metric_names order;
          //                                            one row per sub-device
          // SubDeviceId is written only when there is more than one sub-device.
          // The counter names are the same for every section, so build them once.
          counter_header.clear();
          for (size_t i = 0; i < metric_names.size(); i++) {
            if (i > 0) {
              counter_header += ", ";
            }
            counter_header += metric_names[i];
          }
          counter_header += "\n";
        }
        else {
          if (it->second.device_ != device) {
            it++;  // different device, dump later
            continue;
          }
        }

        std::string kname = GetZeKernelCommandName(it->second.kernel_command_id_, it->second.group_count_, it->second.mem_size_);
        uint32_t num_samples = 0;
        uint32_t num_metrics = 0;
        ze_result_t status = ZE_FUNC(zetMetricGroupCalculateMultipleMetricValuesExp)(
          group, ZET_METRIC_GROUP_CALCULATION_TYPE_METRIC_VALUES,
          it->second.metrics_->size(), it->second.metrics_->data(), &num_samples, &num_metrics,
          nullptr, nullptr);

        if ((status == ZE_RESULT_SUCCESS) && (num_samples > 0) && (num_metrics > 0)) {
          std::vector<uint32_t> samples(num_samples);
          std::vector<zet_typed_value_t> metrics(num_metrics);

          status = ZE_FUNC(zetMetricGroupCalculateMultipleMetricValuesExp)(
            group, ZET_METRIC_GROUP_CALCULATION_TYPE_METRIC_VALUES,
            it->second.metrics_->size(), it->second.metrics_->data(), &num_samples, &num_metrics,
            samples.data(), metrics.data());

          if (status == ZE_RESULT_SUCCESS) {
            const bool with_sub_device = (num_samples > 1);
            // The leading newline puts a blank line before every section.
            std::string str = "\nKernel, GlobalInstanceId\n" + kname + ", " +
                              std::to_string(it->second.instance_id_) + "\n" +
                              (with_sub_device ? "SubDeviceId, " : "") + counter_header;
            for (uint32_t i = 0; i < num_samples; ++i) {
              uint32_t size = samples[i];
              UNITRACE_ASSERT(size == metric_names.size());

              // A sample per sub-device, i being the sub-device
              if (with_sub_device) {
                str += std::to_string(i) + ", ";
              }
              const zet_typed_value_t *value = metrics.data() + i * size;
              for (uint32_t j = 0; j < size; ++j) {
                if (j > 0) {
                  str += ", ";
                }
                str += PrintTypedValue(value[j]);
              }
              str += "\n";
            }
            metric_logger->Log(str);
          }
          else {
            std::cerr << "[WARNING] Not able to calculate metrics" << std::endl;
          }
        }
        else {
          std::cerr << "[WARNING] Not able to calculate metrics" << std::endl;
        }
        it = global_kernel_profiles_.erase(it);
        metric_logger->Flush();
      }
    }
    std::cerr << "[INFO] Post-processing metric data is complete." << std::endl;

    if (logger_factory_->IsLegacy() && metric_logger && metric_logger->IsLogToFile()) {
      std::cerr << "[INFO] Kernel metrics are stored in " << metric_logger->GetLogFileName() << std::endl;
    }
#endif /* _WIN32 */
  }

  void ProcessCommandsSubmittedOnSignaledEvent(ze_event_handle_t event, std::vector<uint64_t> *kids) {
    if (local_device_submissions_.IsFinalized()) {
      return;
    }
    global_device_submissions_mutex_.lock_shared();
    for (auto it = local_device_submissions_.commands_submitted_.begin(); it != local_device_submissions_.commands_submitted_.end();) {
      ZeCommand *command = *it;

      if (command->event_ == event || command->in_order_counter_event_ == event) {
        ProcessCommandSubmitted(local_device_submissions_, command, kids, true);
        // event_cache_.ReleaseEvent(command->event_) or event_cache_.ResetEvent(command->event_) is already called inside ProcessCommandSubmitted()
        local_device_submissions_.commands_free_pool_.push_back(command);
        it = local_device_submissions_.commands_submitted_.erase(it);
        continue;
      }
      else {
        bool processed = false;
        if ((command->device_global_timestamps_ != nullptr) || (command->timestamps_on_event_reset_ != nullptr)) {
          if (ZE_FUNC(zeEventQueryStatus)(command->timestamp_event_) == ZE_RESULT_SUCCESS) {
            ProcessCommandSubmitted(local_device_submissions_, command, nullptr, false);
            processed = true;
          }
        }
        else {
          if (ZE_FUNC(zeEventQueryStatus)(command->event_) == ZE_RESULT_SUCCESS) {
            ProcessCommandSubmitted(local_device_submissions_, command, nullptr, true);
            processed = true;
          }
        }
        if (processed) {
          // event_cache_.ReleaseEvent(command->event_) or event_cache_.ResetEvent(command->event_) is already called inside ProcessCommandSubmitted()
          local_device_submissions_.commands_free_pool_.push_back(command);
          it = local_device_submissions_.commands_submitted_.erase(it);
          continue;
        }
      }
      it++;
    }

    if (options_.metric_query) {
      ProcessCommandMetricQueriesSubmitted(local_device_submissions_);
    }
    global_device_submissions_mutex_.unlock_shared();
  }

  void ProcessCommandsSubmittedOnFenceSynchronization(ze_fence_handle_t fence, std::vector<uint64_t> *kids) {

    if (local_device_submissions_.IsFinalized()) {
      return;
    }

    global_device_submissions_mutex_.lock_shared();
    for (auto it = local_device_submissions_.commands_submitted_.begin(); it != local_device_submissions_.commands_submitted_.end();) {
      ZeCommand *command = *it;
      if ((command->fence_ != nullptr) && (command->fence_ == fence)) {
        ProcessCommandSubmitted(local_device_submissions_, command, kids, true);
        // event_cache_.ReleaseEvent(command->event_) or event_cache_.ResetEvent(command->event_) is already called inside ProcessCommandSubmitted()
        local_device_submissions_.commands_free_pool_.push_back(command);
        it = local_device_submissions_.commands_submitted_.erase(it);
        continue;
      }
      else {
        bool processed = false;
        if ((command->device_global_timestamps_ != nullptr) || (command->timestamps_on_event_reset_ != nullptr)) {
          if (ZE_FUNC(zeEventQueryStatus)(command->timestamp_event_) == ZE_RESULT_SUCCESS) {
            ProcessCommandSubmitted(local_device_submissions_, command, nullptr, false);
            processed = true;
          }
        }
        else {
          if (ZE_FUNC(zeEventQueryStatus)(command->event_) == ZE_RESULT_SUCCESS) {
            ProcessCommandSubmitted(local_device_submissions_, command, nullptr, true);
            processed = true;
          }
        }
        if (processed) {
          // event_cache_.ReleaseEvent(command->event_) or event_cache_.ResetEvent(command->event_) is already called inside ProcessCommandSubmitted()
          local_device_submissions_.commands_free_pool_.push_back(command);
          it = local_device_submissions_.commands_submitted_.erase(it);
          continue;
        }
      }
      it++;
    }
    if (options_.metric_query) {
      ProcessCommandMetricQueriesSubmitted(local_device_submissions_);
    }
    global_device_submissions_mutex_.unlock_shared();
  }

  inline uint64_t ComputeDuration(uint64_t start, uint64_t end, uint64_t freq, uint64_t mask, double ns_per_cycle) {
    uint64_t duration = 0;
    if (start <= end) {
      duration = static_cast<double>(end - start) * ns_per_cycle;
    } else { // Timer Overflow
      duration = static_cast<double>(mask - start + 1 + end) * ns_per_cycle;
    }
    return duration;
  }

  inline void GetHostTime(const ZeCommand *command, const ze_kernel_timestamp_result_t& ts, uint64_t& start, uint64_t& end) {
    uint64_t device_freq = command->device_timer_frequency_;
    uint64_t device_mask = command->device_timer_mask_;
    double ns_per_cycle = command->device_ns_per_cycle_;

    uint64_t device_start = ts.global.kernelStart & device_mask;
    uint64_t device_end = ts.global.kernelEnd & device_mask;

    uint64_t device_submit_time = (command->submit_time_device_ & device_mask);

    uint64_t time_shift = static_cast<double>(GetSubmitToStartTicks(device_submit_time, device_start, device_mask, ns_per_cycle,
                                                                    GetSubmitTimeTolerance(GetTimestampResyncInterval()))) * ns_per_cycle;

    uint64_t duration = ComputeDuration(device_start, device_end, device_freq, device_mask, ns_per_cycle);

    start = command->submit_time_ + time_shift;
    end = start + duration;
  }

  void PrintCommandCompleted(const ZeCommand *command, uint64_t kernel_start, uint64_t kernel_end) {
    std::string str("Thread ");
    str += std::to_string(command->tid_) + " Device " + std::to_string(reinterpret_cast<uintptr_t>(command->device_)) +
      " : " + GetZeKernelCommandName(command->kernel_command_id_, command->group_count_, command->mem_size_) + " [ns] " +
      std::to_string(command->append_time_) + " (append) " +
      std::to_string(command->submit_time_) + " (submit) " +
      std::to_string(kernel_start) + " (start) " +
      std::to_string(kernel_end) + " (end)\n";
    logger_device_timeline_->Log(str);
  }

  inline void LogCommandCompleted(const ZeCommand *command, const ze_kernel_timestamp_result_t& timestamp, int tile) {

    uint64_t kernel_start = 0, kernel_end = 0;
    GetHostTime(command, timestamp, kernel_start, kernel_end);

    UNITRACE_ASSERT(kernel_start <= kernel_end);

    if (options_.device_timing || options_.kernel_submission) {
      local_device_submissions_.CollectKernelCommandTimeStats(command, kernel_start, kernel_end, tile);
    }

    if (options_.device_timeline) {
      PrintCommandCompleted(command, kernel_start, kernel_end);
    }

    if (kcallback_) {
      bool implicit_scaling = ((tile >= 0) && command->implicit_scaling_);

      kcallback_(command->instance_id_, command->tid_, kernel_start, kernel_end, command->engine_ordinal_, command->engine_index_, tile, command->device_, command->kernel_command_id_, implicit_scaling, command->group_count_, command->mem_size_);
    }
  }

  inline void ProcessCommandSubmitted(ZeDeviceSubmissions& submissions, ZeCommand *command, std::vector<uint64_t> *kids, bool on_event) {

    if (kids) {
        kids->push_back(command->instance_id_);
    }

    ze_kernel_timestamp_result_t timestamp{};
    if (!on_event) {
      if (command->device_global_timestamps_) {
        timestamp.global.kernelStart = command->device_global_timestamps_[0];
        timestamp.global.kernelEnd = command->device_global_timestamps_[1];
      }
      else {
        if (command->timestamps_on_event_reset_) {
          int slot = command->index_timestamps_on_commands_completion_->at(command->timestamp_seq_);
          if (slot == -1) {
            slot = command->index_timestamps_on_event_reset_->at(command->timestamp_seq_);
            ze_kernel_timestamp_result_t *ts = command->timestamps_on_event_reset_->at(slot / number_timestamps_per_slice_);
            timestamp = ts[slot % number_timestamps_per_slice_];
          }
          else {
            timestamp = (*(command->timestamps_on_commands_completion_))[slot];
          }
        }
        else {
          std::cerr << "[ERROR] Failed to get timestamps on device" << std::endl;
          return;
        }
      }
      if (timestamp.global.kernelStart == timestamp.global.kernelEnd) {
        std::cerr << "[WARNING] Kernel starting timestamp and ending timestamp on the device are the same (" << timestamp.global.kernelStart << ")" << std::endl;
        if (command->event_ != nullptr) {
          ze_result_t status;
          status = ZE_FUNC(zeEventQueryStatus)(command->event_);
          if (status == ZE_RESULT_SUCCESS) {
            std::cerr << "[WARNING] Trying to query event for timestamps" << std::endl;
            status = ZE_FUNC(zeEventQueryKernelTimestamp)(command->event_, &timestamp);
            if (status != ZE_RESULT_SUCCESS) {
              // do not panic
              std::cerr << "[WARNING] Unable to query event for timestamps" << std::endl;
            }
          }
        }
      }
    }
    else {
      if (command->event_ != nullptr) {
        ze_result_t status = ZE_FUNC(zeEventQueryKernelTimestamp)(command->event_, &timestamp);
        if (status != ZE_RESULT_SUCCESS) {
          std::cerr << "[ERROR] Unable to query event for timestamps" << std::endl;
          return;
        }
      }
    }

    ZeKernelProfileRecord r{};

    if (options_.metric_query || options_.metric_stream) {
      r.device_ = command->device_;
      r.instance_id_ = command->instance_id_;
      r.kernel_command_id_ = command->kernel_command_id_;
      r.group_count_ = command->group_count_;
      r.mem_size_ = command->mem_size_;
    }

    if (options_.kernels_per_tile && (command->type_ == KERNEL_COMMAND_TYPE_COMPUTE)) {
      if (command->implicit_scaling_) { // Implicit Scaling
        uint32_t count = 0;
        ze_result_t status = ZE_FUNC(zeEventQueryTimestampsExp)(command->event_, command->device_, &count, nullptr);
        UNITRACE_ASSERT(status == ZE_RESULT_SUCCESS);
        UNITRACE_ASSERT(count > 0);

        std::vector<ze_kernel_timestamp_result_t> timestamps(count);
        status = ZE_FUNC(zeEventQueryTimestampsExp)(command->event_, command->device_, &count, timestamps.data());
        UNITRACE_ASSERT(status == ZE_RESULT_SUCCESS);

        if (options_.metric_query || options_.metric_stream) {
          for (uint32_t i = 0; i < count; i++) {
            ZeKernelProfileTimestamps ts{};

            ts.subdevice_id = i;

            ts.metric_start = timestamps[i].global.kernelStart;
            ts.metric_end = timestamps[i].global.kernelEnd;

            r.timestamps_.push_back(std::move(ts));
          }

          submissions.kernel_profiles_.insert({command->instance_id_, std::move(r)});
        }

        if (count == 1) { // First tile is used only
          LogCommandCompleted(command, timestamps[0], 0);
        } else {
          for (uint32_t i = 0; i < count; ++i) {
            LogCommandCompleted(command, timestamps[i], static_cast<int>(i));
          }
        }
      } else { // Explicit Scaling
        auto it = devices_->find(command->device_);
        if (it != devices_->end()) {
          LogCommandCompleted(command, timestamp, -1);
        }

        if (options_.metric_query || options_.metric_stream) {
          ZeKernelProfileTimestamps ts{};

          ts.metric_start = timestamp.global.kernelStart;
          ts.metric_end = timestamp.global.kernelEnd;

          ts.subdevice_id = -1;

          r.timestamps_.push_back(std::move(ts));

          submissions.kernel_profiles_.insert({command->instance_id_, std::move(r)});
        }
      }
    } else {
      if (options_.metric_query || options_.metric_stream) {
        ZeKernelProfileTimestamps ts{};

        ts.metric_start = timestamp.global.kernelStart;
        ts.metric_end = timestamp.global.kernelEnd;

        ts.subdevice_id = -1;
        r.timestamps_.push_back(std::move(ts));

        submissions.kernel_profiles_.insert({command->instance_id_, std::move(r)});
      }

      LogCommandCompleted(command, timestamp, -1);
    }

    // Graph commands are reused across executions.
    if (command->immediate_ && !command->graph_command_) {
      event_cache_.ReleaseEvent(command->event_);
    } else {
      event_cache_.ResetEvent(command->event_);
    }
    command->event_ = nullptr;
    command->in_order_counter_event_ = nullptr;
  }

  void CreateCommandList( ze_command_list_handle_t command_list,
    ze_context_handle_t context,
    ze_device_handle_t device,
    uint32_t ordinal,
    uint32_t index,
    bool immediate,
    bool in_order) {

    const std::lock_guard<std::shared_mutex> lock(command_lists_mutex_);
    ReleaseRetiredCommandLists();
    auto it = command_lists_.find(command_list);
    if (it != command_lists_.end()) {
      std::unique_ptr<ZeCommandList> old(it->second);
      command_lists_.erase(it);
      // The handle was reused before the old destroy callback ran: drop the
      // graph state still referring to the old command list.
      if (old->immediate_) {
        ForgetPausedImmediateList(command_list);
      }
      if (!ReleaseCommandListResources(*old, 0)) {
        // Keep timestamp storage alive for submissions still borrowing it.
        std::cerr << "[WARNING] Deferring cleanup of reused command-list state" << std::endl;
        retired_command_lists_.push_back(std::move(old));
      }
    }

    auto* desc = new ZeCommandList{};
    UniMemory::ExitIfOutOfMemory((void *)(desc));
    if (++command_list_generation_ == 0) ++command_list_generation_;
    desc->generation_ = command_list_generation_;
    desc->cmdlist_ = command_list;
    desc->context_ = context;
    desc->device_ = device;
    desc->immediate_ = immediate;
    desc->in_order_ = in_order;
    desc->engine_ordinal_ = ordinal;  // valid if immediate command list
    desc->engine_index_ = index;;  // valid if immediate command list

    if (immediate == false) {
      desc->timestamp_event_to_signal_ = event_cache_.GetEvent(context);
      // set to signal state to unblock first ZE_FUNC(zeCommandQueueExecuteCommandLists)() call
      auto status = ZE_FUNC(zeEventHostSignal)(desc->timestamp_event_to_signal_);
      if (status != ZE_RESULT_SUCCESS) {
        std::cerr << "[ERROR] Failed to signal timestamp event in command list" << std::endl;
        exit(-1);
      }
    }
    else {
      desc->timestamp_event_to_signal_ = nullptr;
    }

    devices_mutex_.lock_shared();
    auto it2 = devices_->find(device);
    if (it2 != devices_->end()) {
      desc->host_time_origin_ = it2->second.host_time_origin_;
      desc->device_timer_frequency_ = it2->second.device_timer_frequency_;
      desc->device_timer_mask_ = it2->second.device_timer_mask_;
      desc->device_ns_per_cycle_ = it2->second.device_ns_per_cycle_;
      desc->implicit_scaling_ = (it2->second.num_subdevices_ != 0);
    }
    devices_mutex_.unlock_shared();

    command_lists_.insert({command_list, desc});
  }

  void ReleaseRecordedCommands(std::vector<ZeCommand*>& commands,
                               std::vector<ZeCommandMetricQuery*>& queries) {
    for (auto* command : commands) {
      if (command != nullptr) {
        event_cache_.ReleaseEvent(command->event_);
        delete command;
      }
    }
    for (auto* query : queries) {
      if (query != nullptr) {
        event_cache_.ReleaseEvent(query->metric_query_event_);
        query_pools_.PutQuery(query->metric_query_);
        delete query;
      }
    }
    commands.clear();
    queries.clear();
  }

  // Executions of a command list or graph while collection is paused are not
  // tracked, so the collector-owned events they signal stay signaled. That is
  // harmless while paused (the application never references these events),
  // but the first collected execution afterwards needs them unsignaled, or
  // their status and timestamps would come from the paused executions.
  // Resets the owned events used by the recorded commands. The caller has
  // already waited for the paused executions to complete and processed the
  // pending submissions, so there is no wait here: processing may have reset
  // some of these events already, and waiting on those would never return.
  void ResetEventsUsedWhilePaused(const std::vector<ZeCommand*>& commands,
                                  const std::vector<ZeCommandMetricQuery*>& queries) {
    std::set<ze_event_handle_t> events;
    for (auto* command : commands) {
      if (command != nullptr && event_cache_.QueryEvent(command->event_)) {
        events.insert(command->event_);
      }
    }
    for (auto* query : queries) {
      if (query == nullptr) {
        continue;
      }
      if (event_cache_.QueryEvent(query->metric_query_event_)) {
        events.insert(query->metric_query_event_);
      }
      // The paused executions also completed the metric query; reset it as
      // QueryKernelCommandMetrics() does after reading its data.
      if (query->metric_query_ != nullptr) {
        query_pools_.ResetQuery(query->metric_query_);
      }
    }
    for (auto event : events) {
      event_cache_.ResetEvent(event);
    }
  }

  // Called at enter of an execution of non-immediate command lists while
  // collection is paused. Executions of a command list do not overlap, so the
  // previous one has completed and its end-of-list event is signaled. Reset
  // it, without waiting, so only this execution signals it: the first
  // collected execution can then wait on it for the latest paused execution.
  // Before the first execution while paused, process the submissions of
  // earlier collected executions, whose events this one will signal again.
  void PrepareToExecuteCommandListsWhilePaused(const ze_command_list_handle_t* cmdlists, uint32_t count) {
    if (cmdlists == nullptr) {
      return;
    }
    std::shared_lock<std::shared_mutex> lock(command_lists_mutex_);
    for (uint32_t i = 0; i < count; i++) {
      auto it = command_lists_.find(cmdlists[i]);
      if (it != command_lists_.end() && !it->second->immediate_ &&
          !it->second->executed_while_paused_.load(std::memory_order_acquire)) {
        ProcessAllCommandsSubmitted(nullptr);
        break;
      }
    }
    for (uint32_t i = 0; i < count; i++) {
      auto it = command_lists_.find(cmdlists[i]);
      if (it == command_lists_.end() || it->second->immediate_ ||
          it->second->timestamp_event_to_signal_ == nullptr) {
        continue;
      }
      if (ZE_FUNC(zeEventHostReset)(it->second->timestamp_event_to_signal_) != ZE_RESULT_SUCCESS) {
        std::cerr << "[ERROR] Failed to reset timestamp event" << std::endl;
      }
    }
  }

  // Called at exit of a failed execution. Its enter callback reset the
  // end-of-list events, which nothing will signal now; signal them again,
  // as there is no execution in flight, so the next execution's wait on them
  // returns.
  void RestoreEndOfListEvents(const ze_command_list_handle_t* cmdlists, uint32_t count) {
    if (cmdlists == nullptr) {
      return;
    }
    std::shared_lock<std::shared_mutex> lock(command_lists_mutex_);
    for (uint32_t i = 0; i < count; i++) {
      auto it = command_lists_.find(cmdlists[i]);
      if (it == command_lists_.end() || it->second->immediate_ ||
          it->second->timestamp_event_to_signal_ == nullptr) {
        continue;
      }
      if (ZE_FUNC(zeEventHostSignal)(it->second->timestamp_event_to_signal_) != ZE_RESULT_SUCCESS) {
        std::cerr << "[ERROR] Failed to signal timestamp event" << std::endl;
      }
    }
  }

  // Called at exit of a successful execution that is not collected: flags the
  // non-immediate command lists so the next collected execution resets their
  // events.
  void MarkCommandListsExecutedWhilePaused(const ze_command_list_handle_t* cmdlists, uint32_t count) {
    if (cmdlists == nullptr) {
      return;
    }
    std::shared_lock<std::shared_mutex> lock(command_lists_mutex_);
    for (uint32_t i = 0; i < count; i++) {
      auto it = command_lists_.find(cmdlists[i]);
      if (it != command_lists_.end() && !it->second->immediate_) {
        it->second->executed_while_paused_.store(true, std::memory_order_release);
      }
    }
  }

  ZeGraph* FindExecutableGraphSource(ze_executable_graph_handle_t exec_graph) {
    std::shared_lock<std::shared_mutex> lock(executable_graphs_mutex_);
    auto it = executable_to_source_graph_.find(exec_graph);
    return it == executable_to_source_graph_.end() ? nullptr : it->second;
  }

  // Replays of a graph reuse the same physical events. Waits for every command
  // list that has an in-flight collected replay of this graph, then processes
  // the drained commands, so another replay can signal the events again.
  void DrainCollectedGraphReplays(ZeGraph* graph_info) {
    std::set<ze_event_handle_t> graph_events;
    graphs_mutex_.lock_shared();
    for (auto cmd : graph_info->commands_) {
      if (cmd->event_ != nullptr) {
        graph_events.insert(cmd->event_);
      }
    }
    graphs_mutex_.unlock_shared();

    std::map<ze_command_list_handle_t, uintptr_t> lists_to_wait;
    global_device_submissions_mutex_.lock_shared();
    for (auto cmd : local_device_submissions_.commands_submitted_) {
      if (cmd->command_list_ != nullptr && graph_events.count(cmd->event_)) {
        lists_to_wait[cmd->command_list_] = cmd->command_list_generation_;
      }
    }
    global_device_submissions_mutex_.unlock_shared();

    // Skips command lists destroyed, being destroyed, or whose handle was reused.
    for (auto& [list, generation] : lists_to_wait) {
      HostSynchronizeLiveImmediateList(list, generation);
    }
    ProcessAllCommandsSubmitted(nullptr);
  }

  // Called at enter of a graph execution while collection is paused. Before
  // the first one, drain the collected replays, whose events it will signal
  // again.
  void PrepareGraphExecutionWhilePaused(ze_executable_graph_handle_t exec_graph) {
    if (local_device_submissions_.IsFinalized()) {
      return;
    }
    ZeGraph* graph_info = FindExecutableGraphSource(exec_graph);
    if (graph_info != nullptr && !graph_info->executed_while_paused_.load(std::memory_order_acquire)) {
      DrainCollectedGraphReplays(graph_info);
    }
  }

  // Called at exit of a successful graph execution that is not collected.
  // Flags the graph, and appends a completion marker after the execution,
  // which the next collected execution waits on before resetting the graph's
  // events: waiting on the events themselves would return as soon as an
  // earlier execution signaled them, as they are not reset while paused.
  void MarkGraphExecutedWhilePaused(ze_command_list_handle_t command_list,
                                    ze_executable_graph_handle_t exec_graph) {
    ZeGraph* graph_info = FindExecutableGraphSource(exec_graph);
    if (graph_info == nullptr) {
      return;
    }

    bool found = false;
    bool immediate = false;
    bool in_order = false;
    uintptr_t generation = 0;
    ze_context_handle_t context = nullptr;
    ze_device_handle_t device = nullptr;
    command_lists_mutex_.lock_shared();
    auto it = command_lists_.find(command_list);
    if (it != command_lists_.end()) {
      found = true;
      generation = it->second->generation_;
      immediate = it->second->immediate_;
      in_order = it->second->in_order_;
      context = it->second->context_;
      device = it->second->device_;
    }
    command_lists_mutex_.unlock_shared();
    // A graph appended to a non-immediate command list runs when that list is
    // executed, not here; graph replays are only tracked on immediate lists.
    if (!found || !immediate) {
      return;
    }

    std::lock_guard<std::shared_mutex> graph_lock(graphs_mutex_);
    bool marked = false;
    if (in_order && ZE_HAVE_FUNC(zeEventCounterBasedCreate)) {
      // A counter-based event signaled on an in-order list completes with the
      // latest signal, so one event per list tracks the latest execution and
      // never needs a reset.
      ze_event_handle_t& event = graph_info->paused_counter_events_[command_list];
      const bool created = (event == nullptr);
      if (created) {
        ze_event_counter_based_desc_t desc = {
            ZE_STRUCTURE_TYPE_EVENT_COUNTER_BASED_DESC, nullptr,
            ZE_EVENT_COUNTER_BASED_FLAG_IMMEDIATE | ZE_EVENT_COUNTER_BASED_FLAG_HOST_VISIBLE,
            ZE_EVENT_SCOPE_FLAG_HOST, ZE_EVENT_SCOPE_FLAG_HOST};
        if (ZE_FUNC(zeEventCounterBasedCreate)(context, device, &desc, &event) != ZE_RESULT_SUCCESS) {
          event = nullptr;
        }
      }
      if (event != nullptr) {
        marked = (ZE_FUNC(zeCommandListAppendSignalEvent)(command_list, event) == ZE_RESULT_SUCCESS);
        if (!marked && created) {
          // Never signaled: waiting on it would never return. An existing
          // event is kept, as it tracks an earlier execution.
          ZE_FUNC(zeEventDestroy)(event);
          event = nullptr;
        }
      }
      if (event == nullptr) {
        graph_info->paused_counter_events_.erase(command_list);
      }
    }
    if (!marked) {
      // Release the markers of executions that have completed.
      auto& markers = graph_info->paused_markers_;
      for (auto mit = markers.begin(); mit != markers.end();) {
        if (ZE_FUNC(zeEventQueryStatus)(*mit) == ZE_RESULT_SUCCESS) {
          event_cache_.ReleaseEvent(*mit);
          mit = markers.erase(mit);
        } else {
          ++mit;
        }
      }
      // A barrier signals its event after all earlier commands in the list
      // complete, on in-order and out-of-order lists alike.
      ze_event_handle_t marker = event_cache_.GetEvent(context);
      if (marker != nullptr &&
          ZE_FUNC(zeCommandListAppendBarrier)(command_list, marker, 0, nullptr) == ZE_RESULT_SUCCESS) {
        markers.push_back(marker);
        marked = true;
      } else {
        event_cache_.ReleaseEvent(marker);
      }
    }
    if (!marked) {
      // Without a marker, the first collected execution synchronizes on the
      // whole command list to wait for this execution.
      std::cerr << "[WARNING] Failed to mark graph execution while collection is paused" << std::endl;
      graph_info->paused_unmarked_lists_[command_list] = generation;
    }
    graph_info->executed_while_paused_.store(true, std::memory_order_release);
  }

  // Synchronizes on an immediate command list recorded earlier, unless it has
  // been destroyed, is being destroyed, or its handle now belongs to another
  // command list (generation mismatch): a destroyed list has no work left,
  // and a reused handle runs unrelated work. Holds the command list's own
  // lifetime lock shared during the wait, so only a destroy of this command
  // list waits for it; command_lists_mutex_ is released before the wait.
  bool HostSynchronizeLiveImmediateList(ze_command_list_handle_t command_list, uintptr_t generation) {
    std::shared_ptr<ZeCommandListLifetime> lifetime;
    {
      std::shared_lock<std::shared_mutex> lock(command_lists_mutex_);
      auto it = command_lists_.find(command_list);
      if (it == command_lists_.end() || it->second->generation_ != generation) {
        return true;
      }
      lifetime = it->second->lifetime_;
    }
    // The destroy may have started after the lookup: it sets destroying_
    // before the native destroy, and this checks it under the same lock.
    std::shared_lock<std::shared_mutex> list_lock(lifetime->mutex_);
    if (lifetime->destroying_) {
      return true;
    }
    return ZE_FUNC(zeCommandListHostSynchronize)(command_list, UINT64_MAX) == ZE_RESULT_SUCCESS;
  }

  // Finds the lifetime of a command list, by handle and optional generation.
  std::shared_ptr<ZeCommandListLifetime> FindCommandListLifetime(ze_command_list_handle_t command_list,
                                                                 uintptr_t* generation) {
    std::shared_lock<std::shared_mutex> lock(command_lists_mutex_);
    auto it = command_lists_.find(command_list);
    if (it == command_lists_.end()) {
      return nullptr;
    }
    if (*generation == 0) {
      *generation = it->second->generation_;
    } else if (*generation != it->second->generation_) {
      return nullptr;
    }
    return it->second->lifetime_;
  }

  // Waits on the completion markers of the graph's executions while paused.
  // Takes the markers out of the graph first, so a concurrent destroy of an
  // immediate command list cannot destroy a counter-based event being waited
  // on; the next execution while paused creates new ones. Returns false if a
  // wait failed; the markers whose wait failed are then put back, so the next
  // collected execution waits on them again instead of finding none.
  bool WaitForGraphExecutionsWhilePaused(ZeGraph* graph_info) {
    // Counter-based events, with the generation of the list each was created
    // for, to tell on put-back whether that list is still alive.
    std::map<ze_command_list_handle_t, std::pair<ze_event_handle_t, uintptr_t>> counter_events;
    std::vector<ze_event_handle_t> markers;
    std::map<ze_command_list_handle_t, uintptr_t> unmarked_lists;
    {
      // command_lists_mutex_ before graphs_mutex_, as in DestroyCommandList().
      // The destroy of a list forgets its counter-based event under both
      // locks, so each event left belongs to the list's current generation.
      std::shared_lock<std::shared_mutex> list_lock(command_lists_mutex_);
      std::lock_guard<std::shared_mutex> graph_lock(graphs_mutex_);
      for (auto& [list, event] : graph_info->paused_counter_events_) {
        auto it = command_lists_.find(list);
        counter_events[list] = {event, it == command_lists_.end() ? 0 : it->second->generation_};
      }
      graph_info->paused_counter_events_.clear();
      markers.swap(graph_info->paused_markers_);
      unmarked_lists.swap(graph_info->paused_unmarked_lists_);
    }

    std::map<ze_command_list_handle_t, uintptr_t> failed_lists;
    std::map<ze_command_list_handle_t, std::pair<ze_event_handle_t, uintptr_t>> failed_counter_events;
    std::vector<ze_event_handle_t> failed_markers;
    for (auto& [list, generation] : unmarked_lists) {
      if (!HostSynchronizeLiveImmediateList(list, generation)) {
        failed_lists.emplace(list, generation);
      }
    }
    for (auto& [list, entry] : counter_events) {
      if (ZE_FUNC(zeEventHostSynchronize)(entry.first, UINT64_MAX) == ZE_RESULT_SUCCESS) {
        ZE_FUNC(zeEventDestroy)(entry.first);
      } else {
        failed_counter_events.emplace(list, entry);
      }
    }
    for (auto marker : markers) {
      if (ZE_FUNC(zeEventHostSynchronize)(marker, UINT64_MAX) == ZE_RESULT_SUCCESS) {
        event_cache_.ReleaseEvent(marker);
      } else {
        failed_markers.push_back(marker);
      }
    }
    if (failed_lists.empty() && failed_counter_events.empty() && failed_markers.empty()) {
      return true;
    }

    std::cerr << "[ERROR] Failed to wait for graph executed while collection was paused" << std::endl;
    std::shared_lock<std::shared_mutex> list_lock(command_lists_mutex_);
    std::lock_guard<std::shared_mutex> graph_lock(graphs_mutex_);
    for (auto& [list, entry] : failed_counter_events) {
      auto it = command_lists_.find(list);
      const bool alive = it != command_lists_.end() && it->second->generation_ == entry.second;
      // Not put back if the list was destroyed, as its work is done, or if an
      // event was created meanwhile for the same in-order list, as that one
      // completes after this one.
      if (alive && graph_info->paused_counter_events_.emplace(list, entry.first).second) {
        continue;
      }
      ZE_FUNC(zeEventDestroy)(entry.first);
    }
    auto& paused_markers = graph_info->paused_markers_;
    paused_markers.insert(paused_markers.end(), failed_markers.begin(), failed_markers.end());
    // A stale generation is harmless: HostSynchronizeLiveImmediateList() skips
    // it. An entry recorded meanwhile for the same handle is kept.
    graph_info->paused_unmarked_lists_.insert(failed_lists.begin(), failed_lists.end());
    return false;
  }

  // Releases the completion markers of a graph's executions while paused.
  // Caller holds graphs_mutex_; the graph is no longer executing.
  void ReleasePausedExecutionMarkers(ZeGraph& graph_info) {
    for (auto& [list, event] : graph_info.paused_counter_events_) {
      ZE_FUNC(zeEventDestroy)(event);
    }
    graph_info.paused_counter_events_.clear();
    for (auto marker : graph_info.paused_markers_) {
      event_cache_.ReleaseEvent(marker);
    }
    graph_info.paused_markers_.clear();
    graph_info.paused_unmarked_lists_.clear();
  }

  // Called when an immediate command list is destroyed, so it has no work in
  // flight: destroys the counter-based events created for it, and forgets it
  // as a list to synchronize on, so a reused handle is never synchronized on.
  // Caller holds command_lists_mutex_.
  void ForgetPausedImmediateList(ze_command_list_handle_t command_list) {
    std::lock_guard<std::shared_mutex> graph_lock(graphs_mutex_);
    for (auto& [handle, graph] : graphs_) {
      auto it = graph->paused_counter_events_.find(command_list);
      if (it != graph->paused_counter_events_.end()) {
        ZE_FUNC(zeEventDestroy)(it->second);
        graph->paused_counter_events_.erase(it);
      }
      graph->paused_unmarked_lists_.erase(command_list);
    }
  }

  // Caller holds command_lists_mutex_; a failed wait leaves all storage intact.
  bool ReleaseCommandListResources(ZeCommandList& desc, uint64_t timeout) {
    if (desc.timestamp_event_to_signal_ != nullptr) {
      if (ZE_FUNC(zeEventHostSynchronize)(desc.timestamp_event_to_signal_, timeout) != ZE_RESULT_SUCCESS) {
        return false;
      }
      ProcessAllCommandsSubmitted(nullptr);
    }
    ReleaseRecordedCommands(desc.commands_, desc.metric_queries_);
    auto free_timestamp = [&](void* memory) {
      if (memory != nullptr) {
        auto status = ZE_FUNC(zeMemFree)(desc.context_, memory);
        if (status != ZE_RESULT_SUCCESS) {
          std::cerr << "[WARNING] Failed to free command-list timestamp memory (status = 0x"
                    << std::hex << status << std::dec << ")" << std::endl;
        }
      }
    };
    for (auto memory : desc.timestamps_on_event_reset_) free_timestamp(memory);
    for (auto memory : desc.device_global_timestamps_) free_timestamp(memory);
    free_timestamp(desc.timestamps_on_commands_completion_);
    desc.timestamps_on_event_reset_.clear();
    desc.device_global_timestamps_.clear();
    desc.timestamps_on_commands_completion_ = nullptr;
    desc.event_to_timestamp_seq_.clear();
    desc.index_timestamps_on_commands_completion_.clear();
    desc.index_timestamps_on_event_reset_.clear();
    desc.num_timestamps_ = 0;
    desc.num_timestamps_on_event_reset_ = 0;
    desc.num_device_global_timestamps_ = 0;
    event_cache_.ReleaseEvent(desc.timestamp_event_to_signal_);
    desc.timestamp_event_to_signal_ = nullptr;

    {
      // The graph capture state of a command list is read and written under graphs_mutex_
      // everywhere else.
      const std::lock_guard<std::shared_mutex> graph_lock(graphs_mutex_);
      if (desc.pending_graph_capture_ != nullptr) {
        auto* pending = desc.pending_graph_capture_;
        for (auto& [handle, list] : command_lists_) {
          if (list->graph_capture_target_ == pending) {
            list->graph_capturing_ = false;
            list->graph_capture_target_ = nullptr;
            list->pending_graph_capture_ = nullptr;
          }
        }
        ReleaseGraphResources(*pending);
        delete pending;
        desc.pending_graph_capture_ = nullptr;
      }
      desc.graph_capturing_ = false;
      desc.graph_capture_target_ = nullptr;
    }
    return true;
  }

  void ReleaseRetiredCommandLists() {
    for (auto it = retired_command_lists_.begin(); it != retired_command_lists_.end();) {
      if (ReleaseCommandListResources(**it, 0)) {
        it = retired_command_lists_.erase(it);
      } else {
        ++it;
      }
    }
  }

  void DestroyCommandList(ze_command_list_handle_t command_list, uintptr_t generation) {
    const std::lock_guard<std::shared_mutex> lock(command_lists_mutex_);
    ReleaseRetiredCommandLists();
    auto it = command_lists_.find(command_list);
    if (it != command_lists_.end() && it->second->generation_ == generation) {
      // The native command list is already destroyed: drop the descriptor and
      // the graph state referring to it even if its resources cannot be
      // released yet.
      std::unique_ptr<ZeCommandList> desc(it->second);
      command_lists_.erase(it);
      if (desc->immediate_) {
        ForgetPausedImmediateList(command_list);
      }
      if (!ReleaseCommandListResources(*desc, UINT64_MAX)) {
        std::cerr << "[ERROR] Timestamp event is not signaled" << std::endl;
        // Keep timestamp storage alive for submissions still borrowing it;
        // ReleaseRetiredCommandLists() retries the release later.
        retired_command_lists_.push_back(std::move(desc));
      }
    }
  }

  void ResetCommandList(ze_command_list_handle_t command_list) {

    command_lists_mutex_.lock();
    ReleaseRetiredCommandLists();

    auto it = command_lists_.find(command_list);
    if (it != command_lists_.end()) {
      if (!it->second->immediate_) {
        if (it->second->timestamp_event_to_signal_) {
          auto status = ZE_FUNC(zeEventHostSynchronize)(it->second->timestamp_event_to_signal_, UINT64_MAX);
          if (status != ZE_RESULT_SUCCESS) {
            std::cerr << "[ERROR] Timestamp event is not signaled" << std::endl;
            command_lists_mutex_.unlock();
            return;
          }
          ProcessAllCommandsSubmitted(nullptr);  // make sure commands submitted already are processed
        }
        ReleaseRecordedCommands(it->second->commands_, it->second->metric_queries_);
        // The released events are recreated unsignaled; nothing is left to reset.
        it->second->executed_while_paused_.store(false, std::memory_order_relaxed);
        it->second->event_to_timestamp_seq_.clear();
        it->second->num_timestamps_ = 0;
        it->second->num_timestamps_on_event_reset_ = 0;
        it->second->index_timestamps_on_commands_completion_.clear();
        it->second->index_timestamps_on_event_reset_.clear();
        if (it->second->timestamps_on_commands_completion_ != nullptr) {
          ze_result_t status;
          status = ZE_FUNC(zeMemFree)(it->second->context_, it->second->timestamps_on_commands_completion_);
          if (status != ZE_RESULT_SUCCESS) {
            std::cerr << "[WARNING] Failed to free command timestamp memory (status = 0x" << std::hex << status << std::dec << ")" << std::endl;
          }
          it->second->timestamps_on_commands_completion_ = nullptr;
        }
        it->second->num_device_global_timestamps_ = 0;
      }
    }

    command_lists_mutex_.unlock();
  }

  void PrepareToExecuteCommandLists(
    ze_command_list_handle_t *cmdlists, uint32_t count, ze_command_queue_handle_t queue, ze_fence_handle_t fence) {

    command_queues_mutex_.lock_shared();
    auto qit = command_queues_.find(queue);
    if (qit != command_queues_.end()) {
      command_lists_mutex_.lock_shared();
      PrepareToExecuteCommandListsLocked(cmdlists, count, qit->second.device_, qit->second.engine_ordinal_, qit->second.engine_index_, fence);
      command_lists_mutex_.unlock_shared();
    }
    command_queues_mutex_.unlock_shared();
  }

  void PrepareToExecuteCommandListsLocked(
    ze_command_list_handle_t *cmdlists, uint32_t count, ze_device_handle_t device,
    uint32_t engine_ordinal, uint32_t engine_index, ze_fence_handle_t fence) {

    for (uint32_t i = 0; i < count; i++) {
      ze_command_list_handle_t cmdlist = cmdlists[i];

      auto it = command_lists_.find(cmdlist);

      if (it == command_lists_.end()) {
        std::cerr << "[ERROR] Command list (" << cmdlist << ") is not found to execute." << std::endl;
        continue;
      }

      if (!it->second->immediate_) {
        // After executions while paused, the wait on the end-of-list event
        // below waits for the latest of them (each one reset it first).
        const bool executed_while_paused = it->second->executed_while_paused_.load(std::memory_order_acquire);
        if (it->second->timestamp_event_to_signal_) {
          auto status = ZE_FUNC(zeEventHostSynchronize)(it->second->timestamp_event_to_signal_, UINT64_MAX);
          if (status != ZE_RESULT_SUCCESS) {
            std::cerr << "[ERROR] Timestamp event is not signaled" << std::endl;
            return;
          }
          ProcessAllCommandsSubmitted(nullptr);  // make sure commands submitted last time are processed
          if (ZE_FUNC(zeEventHostReset)(it->second->timestamp_event_to_signal_) != ZE_RESULT_SUCCESS) {    // reset event
            std::cerr << "[ERROR] Failed to reset timestamp event" << std::endl;
            return;
          }
        }
        // Now reset the command events the paused executions left signaled.
        if (executed_while_paused) {
          ResetEventsUsedWhilePaused(it->second->commands_, it->second->metric_queries_);
          it->second->executed_while_paused_.store(false, std::memory_order_relaxed);
        }
      }
    }

    uint64_t host_timestamp;
    uint64_t device_timestamp;

    GetExtrapolatedDeviceTimestamps(device, host_timestamp, device_timestamp);

    for (uint32_t i = 0; i < count; i++) {
      ze_command_list_handle_t cmdlist = cmdlists[i];
      auto it = command_lists_.find(cmdlist);
      if (it == command_lists_.end()) {
        std::cerr << "[ERROR] Command list (" << cmdlist << ") is not found to execute." << std::endl;
        continue;
      }

      if (!it->second->immediate_) {
        for (auto command : it->second->commands_) {
          ZeCommand *cmd = nullptr;
          ZeCommandMetricQuery *cmd_query = nullptr;

          cmd = local_device_submissions_.GetKernelCommand();

          if (command->command_metric_query_ != nullptr) {
            cmd_query = local_device_submissions_.GetCommandMetricQuery();
          }
          *cmd = *command;

          cmd->engine_ordinal_ = engine_ordinal;
          cmd->engine_index_ = engine_index;
          cmd->submit_time_ = host_timestamp;    //in ns
          cmd->submit_time_device_ = device_timestamp;  //in ticks
          cmd->tid_ = utils::GetTid();;
          cmd->fence_ = fence;
          // Exit callback will reset cmd->event_ and backfill cmd->instance_id_
          local_device_submissions_.StageKernelCommand(cmd);

          if (cmd_query) {
            *cmd_query = *(command->command_metric_query_);
            // Exit callback will reset cmd_query->metric_query_event_ and backfill cmd_query->instance_id_
            local_device_submissions_.StageCommandMetricQuery(cmd_query);
          }
          else {
            local_device_submissions_.StageCommandMetricQuery(nullptr);
          }
        }
      }
    }
  }

  void CreateImage(ze_image_handle_t image, size_t size) {
    images_mutex_.lock();
    if (images_.find(image) != images_.end()) {
      images_.erase(image);
    }
    images_.insert({image, size});
    images_mutex_.unlock();
  }

  void DestroyImage(ze_image_handle_t image) {
    images_mutex_.lock();
    images_.erase(image);
    images_mutex_.unlock();
  }

  size_t GetImageSize(ze_image_handle_t image) {
    size_t size;

    images_mutex_.lock_shared();
    auto it = images_.find(image);
    if (it != images_.end()) {
      size = it->second;
    }
    else {
      size = 0;
    }
    images_mutex_.unlock_shared();

    return size;
  }

 private: // Callbacks

  #include <tracing.gen.types> // Auto-generated types for callbacks

  static void OnEnterEventPoolCreate(ze_event_pool_create_params_t *params, void * /* global_data */, void **instance_data) {
    const ze_event_pool_desc_t* desc = *(params->pdesc);
    if (desc == nullptr) {
      return;
    }
    if (desc->flags & ZE_EVENT_POOL_FLAG_IPC) {
      return;
    }

    // Do not override flags if counter based pool
    const void *pNext = desc->pNext;
    while (pNext) {
      if (((ze_base_cb_params_t *)pNext)->stype == ZE_STRUCTURE_TYPE_COUNTER_BASED_EVENT_POOL_EXP_DESC) {
        return;
      }
      pNext = ((ze_base_cb_params_t *)pNext)->pNext;
    }

    ze_event_pool_desc_t* profiling_desc = new ze_event_pool_desc_t;
    UniMemory::ExitIfOutOfMemory((void *)(profiling_desc));
    UNITRACE_ASSERT(profiling_desc != nullptr);
    profiling_desc->stype = desc->stype;
    profiling_desc->pNext = desc->pNext;
    profiling_desc->flags = desc->flags;
    profiling_desc->flags |= ZE_EVENT_POOL_FLAG_KERNEL_TIMESTAMP;
    profiling_desc->flags |= ZE_EVENT_POOL_FLAG_HOST_VISIBLE;
    profiling_desc->count = desc->count;

    *(params->pdesc) = profiling_desc;
    *instance_data = profiling_desc;
  }

  static void OnExitEventPoolCreate(ze_event_pool_create_params_t *params,
                                    ze_result_t result,
                                    void *global_data,
                                    void **instance_data) {

    if (result == ZE_RESULT_SUCCESS && params->pphEventPool && *params->pphEventPool) {
      const ze_event_pool_desc_t* desc = *(params->pdesc);
      const void *pNext = desc ? desc->pNext : nullptr;
      while (pNext) {
        if (((ze_base_cb_params_t *)pNext)->stype == ZE_STRUCTURE_TYPE_COUNTER_BASED_EVENT_POOL_EXP_DESC) {
          ZeCollector* collector = reinterpret_cast<ZeCollector*>(global_data);
          collector->events_mutex_.lock();
          collector->counter_based_pools_.insert(**params->pphEventPool);
          collector->events_mutex_.unlock();
          break;
        }
        pNext = ((ze_base_cb_params_t *)pNext)->pNext;
      }
    }

    ze_event_pool_desc_t* desc = static_cast<ze_event_pool_desc_t*>(*instance_data);
    if (desc != nullptr) {
      delete desc;
    }
  }

  static void OnExitEventPoolDestroy(ze_event_pool_destroy_params_t *params,
                                ze_result_t result,
                                void* global_data,
                                void** /* instance_data */) {
    if (result == ZE_RESULT_SUCCESS) {
      ZeCollector* collector = reinterpret_cast<ZeCollector*>(global_data);
      collector->events_mutex_.lock();
      collector->counter_based_pools_.erase(*params->phEventPool);
      collector->events_mutex_.unlock();
    }
  }

  static void OnExitEventCreate(ze_event_create_params_t* params,
                                ze_result_t result,
                                void* global_data,
                                void** /* instance_data */) {
    if (result == ZE_RESULT_SUCCESS && params->pphEvent && *params->pphEvent) {
      ZeCollector* collector = reinterpret_cast<ZeCollector*>(global_data);
      collector->events_mutex_.lock();
      if (collector->counter_based_pools_.find(*params->phEventPool) != collector->counter_based_pools_.end()) {
        collector->counter_based_events_.insert(**params->pphEvent);
      }
      collector->events_mutex_.unlock();
    }
  }

  static void OnExitCounterBasedEventCreate2(
      ze_x_counter_based_event_create2_params_t *params,
      ze_result_t result,
      void* global_data,
      void** /* instance_data */) {
    if (result == ZE_RESULT_SUCCESS && params->pphEvent && *params->pphEvent) {
      ZeCollector* collector = reinterpret_cast<ZeCollector*>(global_data);
      collector->events_mutex_.lock();
      collector->counter_based_events_.insert(**params->pphEvent);
      collector->events_mutex_.unlock();
    }
  }

  static void OnExitEventCounterBasedCreate(
      ze_event_counter_based_create_params_t *params,
      ze_result_t result,
      void* global_data,
      void** /* instance_data */) {
    if (result == ZE_RESULT_SUCCESS && params->pphEvent && *params->pphEvent) {
      ZeCollector* collector = reinterpret_cast<ZeCollector*>(global_data);
      collector->events_mutex_.lock();
      collector->counter_based_events_.insert(**params->pphEvent);
      collector->events_mutex_.unlock();
    }
  }

  static void OnEnterEventDestroy(
      ze_event_destroy_params_t *params,
      void *global_data, void ** /* instance_data */, std::vector<uint64_t> *kids) {

    if (*(params->phEvent) != nullptr) {
      ZeCollector* collector = reinterpret_cast<ZeCollector*>(global_data);
      if (ZE_FUNC(zeEventQueryStatus)(*(params->phEvent)) == ZE_RESULT_SUCCESS) {
        collector->ProcessCommandsSubmittedOnSignaledEvent(*(params->phEvent), kids);
      }
      else {
        // Event is not signaled on destroy, removing associated commands
        if (!local_device_submissions_.IsFinalized()) {  // also the first touch; see local_device_submissions_
          global_device_submissions_mutex_.lock_shared();
          // discard event associated staged commands
          local_device_submissions_.RevertStagedKernelCommandAndMetricQueriesForEvent(*(params->phEvent));
          // discard event associated submitted commands
          auto it_cmd = local_device_submissions_.commands_submitted_.begin();
          while (it_cmd != local_device_submissions_.commands_submitted_.end()) {
            ZeCommand *command = *it_cmd;
            if (command->event_ == *(params->phEvent)) {
              std::cerr << "[INFO] Remove command from submitted commands on event destroy" << std::endl;
              local_device_submissions_.commands_free_pool_.push_back(command);
              it_cmd = local_device_submissions_.commands_submitted_.erase(it_cmd);
              continue;
            }
            ++it_cmd;
          }
          global_device_submissions_mutex_.unlock_shared();
        }
        // Non immediate command list
        collector->command_lists_mutex_.lock();
        auto it = collector->command_lists_.begin();
        while (it != collector->command_lists_.end()) {
          auto cmd_it = it->second->commands_.begin();
          while (cmd_it != it->second->commands_.end()) {
            ZeCommand *command = *cmd_it;
            if (command->event_ == *(params->phEvent)) {
              std::cerr << "[INFO] Remove command from command list on event destroy" << std::endl;
              cmd_it = it->second->commands_.erase(cmd_it);
              continue;
            }
            ++cmd_it;
          }
          ++it;
        }
        collector->command_lists_mutex_.unlock();
      }
    }
  }

  static void OnExitEventDestroy(
      ze_event_destroy_params_t *params, ze_result_t result,
      void *global_data, void ** /* instance_data */) {
    if (result == ZE_RESULT_SUCCESS) {
      ZeCollector* collector = reinterpret_cast<ZeCollector*>(global_data);
      collector->events_mutex_.lock();
      collector->counter_based_events_.erase(*params->phEvent);
      collector->events_mutex_.unlock();
    }
  }

  static void OnEnterEventHostReset(
      ze_event_host_reset_params_t *params,
      void *global_data, void ** /* instance_data */, std::vector<uint64_t> *kids) {
    if (*(params->phEvent) != nullptr) {
      ZeCollector* collector = reinterpret_cast<ZeCollector*>(global_data);
      if (ZE_FUNC(zeEventQueryStatus)(*(params->phEvent)) == ZE_RESULT_SUCCESS) {
        collector->ProcessCommandsSubmittedOnSignaledEvent(*(params->phEvent), kids);
      }
    }
  }

  static void OnExitEventHostSynchronize(
      ze_event_host_synchronize_params_t *params,
      ze_result_t result, void *global_data, void ** /* instance_data */, std::vector<uint64_t> *kids) {
    if (result == ZE_RESULT_SUCCESS) {
      ZeCollector* collector = reinterpret_cast<ZeCollector*>(global_data);
      collector->ProcessCommandsSubmittedOnSignaledEvent(*(params->phEvent), kids);
    }
  }

  static void OnExitCommandListHostSynchronize(
      ze_command_list_host_synchronize_params_t * /* params */,
      ze_result_t result, void *global_data, void ** /* instance_data */, std::vector<uint64_t> *kids) {
    if (result == ZE_RESULT_SUCCESS) {
      ZeCollector* collector = reinterpret_cast<ZeCollector*>(global_data);
      collector->ProcessAllCommandsSubmitted(kids);
    }
  }

  static void OnExitEventQueryStatus(
      ze_event_query_status_params_t *params,
      ze_result_t result, void *global_data, void ** /* instance_data */, std::vector<uint64_t> *kids) {
    if (result == ZE_RESULT_SUCCESS) {
      ZeCollector* collector = reinterpret_cast<ZeCollector*>(global_data);
      collector->ProcessCommandsSubmittedOnSignaledEvent(*(params->phEvent), kids);
    }
  }

  static void OnExitFenceHostSynchronize(
      ze_fence_host_synchronize_params_t *params,
      ze_result_t result, void *global_data, void ** /* instance_data */, std::vector<uint64_t> *kids) {
    if (result == ZE_RESULT_SUCCESS) {
      UNITRACE_ASSERT(*(params->phFence) != nullptr);
      ZeCollector* collector = reinterpret_cast<ZeCollector*>(global_data);
      collector->ProcessCommandsSubmittedOnFenceSynchronization(*(params->phFence), kids);
    }
  }

  static void OnExitImageCreate(
      ze_image_create_params_t *params, ze_result_t result,
      void *global_data, void ** /* instance_data */) {
    if (result == ZE_RESULT_SUCCESS) {
      ZeCollector* collector = reinterpret_cast<ZeCollector*>(global_data);

      ze_image_desc_t image_desc = **(params->pdesc);
      size_t image_size = image_desc.width;
      switch (image_desc.type) {
        case ZE_IMAGE_TYPE_2D:
        case ZE_IMAGE_TYPE_2DARRAY:
          image_size *= image_desc.height;
          break;
        case ZE_IMAGE_TYPE_3D:
          image_size *= image_desc.height * image_desc.depth;
          break;
        default:
          break;
      }

      switch (image_desc.format.type) {
        case ZE_IMAGE_FORMAT_TYPE_UINT:
        case ZE_IMAGE_FORMAT_TYPE_UNORM:
        case ZE_IMAGE_FORMAT_TYPE_FORCE_UINT32:
          image_size *= sizeof(unsigned int);
          break;
        case ZE_IMAGE_FORMAT_TYPE_SINT:
        case ZE_IMAGE_FORMAT_TYPE_SNORM:
          image_size *= sizeof(int);
          break;
        case ZE_IMAGE_FORMAT_TYPE_FLOAT:
          image_size *= sizeof(float);
          break;
      }

      collector->CreateImage(**(params->pphImage), image_size);
    }
  }

  static void OnExitImageDestroy(
      ze_image_destroy_params_t *params, ze_result_t result,
      void *global_data, void ** /* instance_data */) {
    if (result == ZE_RESULT_SUCCESS) {
      ZeCollector* collector = reinterpret_cast<ZeCollector*>(global_data);
      collector->DestroyImage(*(params->phImage));
    }
  }

  static void PrepareToAppendKernelCommand(
    ZeCollector* collector,
    ze_event_handle_t& signal_event,
    ze_command_list_handle_t command_list,
    bool iskernel,
    ze_kernel_handle_t kernel = nullptr,
    uint32_t num_wait_events = 0,
    ze_event_handle_t* wait_events = nullptr) {

    ze_context_handle_t context = nullptr;
    ze_device_handle_t device = nullptr;
    bool in_order = false;
    bool immediate = false;
    bool implicit_scaling = false;

    ze_instance_data.query_ = nullptr;
    ze_instance_data.in_order_counter_event_ = nullptr;
    ze_instance_data.instrument_ = true;

    if (iskernel) {
      if (kernel == nullptr) {
        std::cerr << "[ERROR] Kernel handle is null for kernel command." << std::endl;
        ze_instance_data.instrument_ = false;
        return;
      }
      kernel_command_properties_mutex_.lock_shared();
      auto kit = active_kernel_properties_->find(kernel);
      if (kit != active_kernel_properties_->end()) {
          if (kit->second.skip_) {
            ze_instance_data.instrument_ = false;
            kernel_command_properties_mutex_.unlock_shared();
            return;
          }
      }
      kernel_command_properties_mutex_.unlock_shared();
    }

    collector->command_lists_mutex_.lock_shared();

    auto it = collector->command_lists_.find(command_list);
    if (it != collector->command_lists_.end()) {
      context = it->second->context_;
      device = it->second->device_;
      in_order = it->second->in_order_;
      immediate = it->second->immediate_;
      implicit_scaling = it->second->implicit_scaling_;
    }

    collector->command_lists_mutex_.unlock_shared();

    if ((context == nullptr) || (device == nullptr)) {
      // should never get here
      std::cerr << "[ERROR] Command list (" << command_list << ") is not found for appending." << std::endl;
      ze_instance_data.instrument_ = true;
      return;
    }

    // Check if this append triggers a fork transition
    // (i.e., this cmdlist waits on an event from an active graph capture)
    if (num_wait_events > 0 && wait_events != nullptr) {
      collector->CheckAndApplyForkTransition(command_list, num_wait_events, wait_events);
    }

    // Commands on in-order immediate lists, whether executed directly or captured
    // into a graph, get a counter-based event (see CounterBasedEventDevices).
    // Such events require an in-order list. Regular command lists keep regular
    // events, as does implicit scaling with per-tile timestamps, which needs
    // zeEventQueryTimestampsExp.
    bool use_counter_based_event = in_order && immediate &&
                                   collector->counter_based_event_devices_.count(device) != 0 &&
                                   !(implicit_scaling && collector->options_.kernels_per_tile);
    auto get_timing_event = [&]() {
      ze_event_handle_t event = nullptr;
      if (use_counter_based_event) {
        event = collector->event_cache_.GetCounterBasedEvent(context, device);
      }
      if (event == nullptr) {
        event = collector->event_cache_.GetEvent(context);
      }
      return event;
    };

    if (signal_event == nullptr) {
      signal_event = get_timing_event();
      UNITRACE_ASSERT(signal_event != nullptr);
    } else {
      collector->events_mutex_.lock();
      if (collector->counter_based_events_.find(signal_event) != collector->counter_based_events_.end()) {
        if (in_order) {
          ze_instance_data.in_order_counter_event_ = signal_event;
          signal_event = get_timing_event();
        } else {
          // This is an error that should never happen since counter based events can be
          // used only in in-order command lists.
          std::cerr << "[ERROR] Counter based events are used in non immediate command list - command will not be instrumented" << std::endl;
          ze_instance_data.instrument_ = false;
          collector->events_mutex_.unlock();
          return;
        }
      }
      collector->events_mutex_.unlock();
    }

    ze_result_t status;
    if (collector->options_.metric_query && iskernel) {
      devices_mutex_.lock_shared();

      auto it2 = devices_->find(device);

      UNITRACE_ASSERT(it2 != devices_->end());
      ze_instance_data.query_ = collector->query_pools_.GetQuery(context, device, it2->second.metric_group_);

      devices_mutex_.unlock_shared();

      status = ZE_FUNC(zetCommandListAppendMetricQueryBegin)(command_list, ze_instance_data.query_);
      UNITRACE_ASSERT(status == ZE_RESULT_SUCCESS);
    }

    uint64_t host_timestamp;
    uint64_t device_timestamp;  // in ticks

    GetExtrapolatedDeviceTimestamps(device, host_timestamp, device_timestamp);

    ze_instance_data.timestamp_host = host_timestamp;
    ze_instance_data.timestamp_device = device_timestamp;
  }

  static void PrepareToAppendKernelCommand(ZeCommandList *cl) {
    uint64_t host_timestamp;
    uint64_t device_timestamp;  // in ticks

    GetExtrapolatedDeviceTimestamps(cl->device_, host_timestamp, device_timestamp);

    ze_instance_data.timestamp_host = host_timestamp;
    ze_instance_data.timestamp_device = device_timestamp;
  }

  void AppendLaunchKernel(
    ze_kernel_handle_t kernel,
    const ze_group_count_t *group_count,
    ze_event_handle_t& event_to_signal,
    zet_metric_query_handle_t& query,
    ze_command_list_handle_t command_list,
    std::vector<uint64_t> *kids) {

    uint64_t kernel_id;
    ZeKernelGroupSize group_size;
    bool found = false;

    if (local_device_submissions_.IsFinalized()) {
      return;
    }

    kernel_command_properties_mutex_.lock_shared();
    auto kit = active_kernel_properties_->find(kernel);
    if (kit != active_kernel_properties_->end()) {
      kernel_id = kit->second.id_;
      group_size = kit->second.group_size_;
      found = true;
    }
    kernel_command_properties_mutex_.unlock_shared();

    if (!found) {
      std::cerr << "[ERROR] Kernel (" << kernel << ") is not found." << std::endl;
      return;
    }

    command_lists_mutex_.lock_shared();

    auto it = command_lists_.find(command_list);

    if (it != command_lists_.end()) {
      ZeCommand *desc = nullptr;
      ZeCommandMetricQuery *desc_query = nullptr;

      desc = local_device_submissions_.GetKernelCommand();

      desc->type_ = KERNEL_COMMAND_TYPE_COMPUTE;
      desc->kernel_command_id_ = kernel_id;
      desc->group_size_ = group_size;
      desc->group_count_ = *group_count;
      desc->engine_ordinal_ = it->second->engine_ordinal_;
      desc->engine_index_ = it->second->engine_index_;
      desc->host_time_origin_ = it->second->host_time_origin_;  // in ns
      desc->device_timer_frequency_ = it->second->device_timer_frequency_;
      desc->device_timer_mask_ = it->second->device_timer_mask_;
      desc->device_ns_per_cycle_ = it->second->device_ns_per_cycle_;
      desc->implicit_scaling_ = it->second->implicit_scaling_;
      desc->device_ = it->second->device_;
      ze_context_handle_t context = it->second->context_;

      desc->mem_size_ = 0;
      desc->event_ = event_to_signal;
      desc->in_order_counter_event_ = ze_instance_data.in_order_counter_event_;
      desc->command_list_ = command_list;
      desc->queue_ = nullptr;
      desc->tid_ = utils::GetTid();

      desc->device_global_timestamps_ = nullptr;
      desc->timestamps_on_event_reset_ = nullptr;
      desc->timestamps_on_commands_completion_ = nullptr;
      desc->timestamp_event_ = nullptr;
      desc->timestamp_seq_ = -1;
      desc->index_timestamps_on_commands_completion_ = nullptr;
      desc->index_timestamps_on_event_reset_ = nullptr;

      // Read the command-list state before releasing the lock: the map entry may be
      // erased by another thread once the lock is gone, so it->second is not touched
      // again until the lock is re-taken.
      bool graph_capturing = it->second->graph_capturing_;
      bool in_order = it->second->in_order_;
      bool immediate = it->second->immediate_;
      ze_device_handle_t device = it->second->device_;

      command_lists_mutex_.unlock_shared();

      if (ze_instance_data.in_order_counter_event_ && in_order) {
        ze_result_t status = ZE_FUNC(zeCommandListAppendSignalEvent)(command_list, ze_instance_data.in_order_counter_event_);
        UNITRACE_ASSERT(status == ZE_RESULT_SUCCESS);
      }

      if (query != nullptr) {
        desc_query = local_device_submissions_.GetCommandMetricQuery();

        ze_event_handle_t metric_query_event = event_cache_.GetEvent(context);
        ze_result_t status = ZE_FUNC(zetCommandListAppendMetricQueryEnd)(command_list, query, metric_query_event, 0, nullptr);
        UNITRACE_ASSERT(status == ZE_RESULT_SUCCESS);
        desc_query->metric_query_event_ = metric_query_event;
        desc_query->metric_query_ = query;
        desc_query->device_ = device;
      }

      uint64_t host_timestamp = ze_instance_data.timestamp_host;

      // In graph capture mode the command goes into the capture target; the
      // target is re-read under the locks in StoreCommandInGraph (capture may
      // have ended since graph_capturing was read).
      if (graph_capturing && StoreCommandInGraph(command_list, desc, desc_query, host_timestamp, event_to_signal)) {
      } else if (immediate) {
        desc->immediate_ = true;
        desc->instance_id_ = UniKernelInstanceId::GetKernelInstanceId();
        desc->append_time_ = host_timestamp;
        desc->submit_time_ = host_timestamp;
        desc->submit_time_device_ = ze_instance_data.timestamp_device;  // append time and submit time are the same
        desc->command_metric_query_ = nullptr;    // don't care metric query in case of immediate command list
        local_device_submissions_.SubmitKernelCommand(desc);
        kids->push_back(desc->instance_id_);

        if (query != nullptr) {
          desc_query->instance_id_ = desc->instance_id_;
          desc_query->immediate_ = true;
          local_device_submissions_.SubmitCommandMetricQuery(desc_query);
        }
      }
      else {
        desc->append_time_ = host_timestamp;
        desc->immediate_ = false;
        desc->command_metric_query_ = desc_query;  // need metric query upon submission

        command_lists_mutex_.lock();

        if (reset_event_on_device_) {
          int seq = it->second->num_timestamps_++;
          it->second->index_timestamps_on_commands_completion_.push_back(-1);
          it->second->index_timestamps_on_event_reset_.push_back(-1);
          it->second->event_to_timestamp_seq_.insert({event_to_signal, seq});

          desc->timestamp_seq_ = seq;
          desc->timestamps_on_event_reset_ = &(it->second->timestamps_on_event_reset_);
          desc->timestamps_on_commands_completion_ = &(it->second->timestamps_on_commands_completion_);
          desc->index_timestamps_on_commands_completion_ = &(it->second->index_timestamps_on_commands_completion_);
          desc->index_timestamps_on_event_reset_ = &(it->second->index_timestamps_on_event_reset_);
        }

        desc->timestamp_event_ = it->second->timestamp_event_to_signal_;

        it->second->commands_.push_back(desc);
        if (query != nullptr) {
          desc_query->immediate_ = false;
          it->second->metric_queries_.push_back(desc_query);
        }

        command_lists_mutex_.unlock();
      }
    }
    else {
      command_lists_mutex_.unlock_shared();
    }
  }

  void AppendMemoryCommand(
    ZeDeviceCommandHandle handle,
    size_t size,
    const void* src,
    const void* dst,
    ze_event_handle_t& event_to_signal,
    zet_metric_query_handle_t& query,
    ze_command_list_handle_t command_list,
    std::vector<uint64_t> *kids) {

    if (local_device_submissions_.IsFinalized()) {
      return;
    }

    ze_context_handle_t context = nullptr;
    command_lists_mutex_.lock_shared();
    auto it = command_lists_.find(command_list);
    if (it != command_lists_.end()) {
      context = it->second->context_;
    }

    int mtype = GetMemoryTransferType(context, src, context, dst);
    if (mtype != -1) {
      handle = ZeDeviceCommandHandle(int(handle) + mtype);
    }

    uint64_t command_id;
    bool found = false;

    kernel_command_properties_mutex_.lock_shared();
    auto kit = active_command_properties_->find(handle);
    if (kit != active_command_properties_->end()) {
      command_id = kit->second.id_;
      found = true;
    }
    kernel_command_properties_mutex_.unlock_shared();

    if (found && (it != command_lists_.end())) {
      ZeCommand *desc = nullptr;
      ZeCommandMetricQuery *desc_query = nullptr;

      desc = local_device_submissions_.GetKernelCommand();

      desc->type_ = KERNEL_COMMAND_TYPE_MEMORY;
      desc->kernel_command_id_ = command_id;;
      desc->engine_ordinal_ = it->second->engine_ordinal_;
      desc->engine_index_ = it->second->engine_index_;
      desc->host_time_origin_ = it->second->host_time_origin_;  // in ns
      desc->device_timer_frequency_ = it->second->device_timer_frequency_;
      desc->device_timer_mask_ = it->second->device_timer_mask_;
      desc->device_ns_per_cycle_ = it->second->device_ns_per_cycle_;
      desc->event_ = event_to_signal;
      desc->in_order_counter_event_ = ze_instance_data.in_order_counter_event_;
      desc->device_ = it->second->device_;
      ze_context_handle_t context = it->second->context_;

      // Read the command-list state before releasing the lock: the map entry may be
      // erased by another thread once the lock is gone, so it->second is not touched
      // again until the lock is re-taken.
      bool graph_capturing = it->second->graph_capturing_;
      bool in_order = it->second->in_order_;
      bool immediate = it->second->immediate_;
      ze_device_handle_t device = it->second->device_;

      command_lists_mutex_.unlock_shared();

      desc->group_count_ = {0, 0, 0};
      desc->command_list_ = command_list;
      desc->queue_ = nullptr;
      desc->mem_size_ = size;
      desc->tid_ = utils::GetTid();

      desc->device_global_timestamps_ = nullptr;
      desc->timestamps_on_event_reset_ = nullptr;
      desc->timestamps_on_commands_completion_ = nullptr;
      desc->timestamp_event_ = nullptr;
      desc->timestamp_seq_ = -1;
      desc->index_timestamps_on_commands_completion_ = nullptr;
      desc->index_timestamps_on_event_reset_ = nullptr;

      if (ze_instance_data.in_order_counter_event_ && in_order) {
        ze_result_t status = ZE_FUNC(zeCommandListAppendSignalEvent)(command_list, ze_instance_data.in_order_counter_event_);
        UNITRACE_ASSERT(status == ZE_RESULT_SUCCESS);
      }

      if (query != nullptr) {
        desc_query = local_device_submissions_.GetCommandMetricQuery();

        ze_event_handle_t metric_query_event = event_cache_.GetEvent(context);
        ze_result_t status = ZE_FUNC(zetCommandListAppendMetricQueryEnd)(command_list, query, metric_query_event, 0, nullptr);
        UNITRACE_ASSERT(status == ZE_RESULT_SUCCESS);
        desc_query->metric_query_event_ = metric_query_event;
        desc_query->metric_query_ = query;
        desc_query->device_ = device;
      }

      uint64_t host_timestamp = ze_instance_data.timestamp_host;

      // In graph capture mode the command goes into the capture target; the
      // target is re-read under the locks in StoreCommandInGraph (capture may
      // have ended since graph_capturing was read).
      if (graph_capturing && StoreCommandInGraph(command_list, desc, desc_query, host_timestamp, event_to_signal)) {
      } else if (immediate) {
        desc->immediate_ = true;
        desc->instance_id_ = UniKernelInstanceId::GetKernelInstanceId();
        desc->append_time_ = host_timestamp;
        desc->submit_time_ = host_timestamp;
        desc->submit_time_device_ = ze_instance_data.timestamp_device;  // append time and submit time are the same
        desc->command_metric_query_ = nullptr;  // do not care metric query in case of immediate command list

        local_device_submissions_.SubmitKernelCommand(desc);

        kids->push_back(desc->instance_id_);

        if (query != nullptr) {
          desc_query->instance_id_ = desc->instance_id_;
          desc_query->immediate_ = true;
          local_device_submissions_.SubmitCommandMetricQuery(desc_query);
        }
      }
      else {
        desc->append_time_ = host_timestamp;
        desc->immediate_ = false;
        desc->command_metric_query_ = desc_query;

        command_lists_mutex_.lock();

        it->second->commands_.push_back(desc);
        if (query != nullptr) {
          desc_query->immediate_ = false;
          it->second->metric_queries_.push_back(desc_query);
        }

        command_lists_mutex_.unlock();
      }
    }
    else {
      command_lists_mutex_.unlock_shared();
    }
  }

  void AppendMemoryCommandContext(
      ZeDeviceCommandHandle handle,
      size_t size,
      ze_context_handle_t src_context,
      const void* src,
      ze_context_handle_t dst_context,
      const void* dst,
      ze_event_handle_t& event_to_signal,
      zet_metric_query_handle_t& query,
      ze_command_list_handle_t command_list,
      std::vector<uint64_t> *kids) {

    if (local_device_submissions_.IsFinalized()) {
      return;
    }

    command_lists_mutex_.lock_shared();
    auto it = command_lists_.find(command_list);

    int mtype = GetMemoryTransferType(src_context, src, dst_context, dst);
    if (mtype != -1) {
      handle = ZeDeviceCommandHandle(int(handle) + mtype);
    }

    uint64_t command_id;
    bool found = false;

    kernel_command_properties_mutex_.lock_shared();
    auto kit = active_command_properties_->find(handle);
    if (kit != active_command_properties_->end()) {
      command_id = kit->second.id_;
      found = true;
    }
    kernel_command_properties_mutex_.unlock_shared();

    if (found && (it != command_lists_.end())) {
      ZeCommand *desc = nullptr;
      ZeCommandMetricQuery *desc_query = nullptr;

      desc = local_device_submissions_.GetKernelCommand();

      desc->type_ = KERNEL_COMMAND_TYPE_MEMORY;
      desc->kernel_command_id_ = command_id;;
      desc->engine_ordinal_ = it->second->engine_ordinal_;
      desc->engine_index_ = it->second->engine_index_;
      desc->host_time_origin_ = it->second->host_time_origin_;  // in ns
      desc->device_timer_frequency_ = it->second->device_timer_frequency_;
      desc->device_timer_mask_ = it->second->device_timer_mask_;
      desc->device_ns_per_cycle_ = it->second->device_ns_per_cycle_;
      desc->event_ = event_to_signal;
      desc->in_order_counter_event_ = ze_instance_data.in_order_counter_event_;
      desc->device_ = it->second->device_;
      ze_context_handle_t context = it->second->context_;

      // Read the command-list state before releasing the lock: the map entry may be
      // erased by another thread once the lock is gone, so it->second is not touched
      // again until the lock is re-taken.
      bool graph_capturing = it->second->graph_capturing_;
      bool in_order = it->second->in_order_;
      bool immediate = it->second->immediate_;

      command_lists_mutex_.unlock_shared();

      desc->group_count_ = {0, 0, 0};
      desc->command_list_ = command_list;
      desc->queue_ = nullptr;
      desc->mem_size_ = size;
      desc->tid_ = utils::GetTid();

      desc->device_global_timestamps_ = nullptr;
      desc->timestamps_on_event_reset_ = nullptr;
      desc->timestamps_on_commands_completion_ = nullptr;
      desc->timestamp_event_ = nullptr;
      desc->timestamp_seq_ = -1;
      desc->index_timestamps_on_commands_completion_ = nullptr;
      desc->index_timestamps_on_event_reset_ = nullptr;

      if (ze_instance_data.in_order_counter_event_ && in_order) {
        ze_result_t status = ZE_FUNC(zeCommandListAppendSignalEvent)(command_list, ze_instance_data.in_order_counter_event_);
        UNITRACE_ASSERT(status == ZE_RESULT_SUCCESS);
      }

      if (query != nullptr) {
        desc_query = local_device_submissions_.GetCommandMetricQuery();

        ze_event_handle_t metric_query_event = event_cache_.GetEvent(context);
        ze_result_t status = ZE_FUNC(zetCommandListAppendMetricQueryEnd)(command_list, query, metric_query_event, 0, nullptr);
        UNITRACE_ASSERT(status == ZE_RESULT_SUCCESS);
        desc_query->metric_query_ = query;
        desc_query->metric_query_event_ = metric_query_event;
      }

      uint64_t host_timestamp = ze_instance_data.timestamp_host;

      // In graph capture mode the command goes into the capture target; the
      // target is re-read under the locks in StoreCommandInGraph (capture may
      // have ended since graph_capturing was read).
      if (graph_capturing && StoreCommandInGraph(command_list, desc, desc_query, host_timestamp, event_to_signal)) {
      } else if (immediate) {
        desc->immediate_ = true;
        desc->instance_id_ = UniKernelInstanceId::GetKernelInstanceId();
        desc->append_time_ = host_timestamp;
        desc->submit_time_ = host_timestamp;
        desc->submit_time_device_ = ze_instance_data.timestamp_device;  // append time and submit time are the same
        desc->command_metric_query_ = nullptr;

        local_device_submissions_.SubmitKernelCommand(desc);

        kids->push_back(desc->instance_id_);
        if (query != nullptr) {
          desc_query->instance_id_ = desc->instance_id_;
          desc_query->immediate_ = true;
          local_device_submissions_.SubmitCommandMetricQuery(desc_query);
        }
      }
      else {
        desc->append_time_ = host_timestamp;
        desc->immediate_ = false;
        desc->command_metric_query_ = desc_query;

        command_lists_mutex_.lock();

        it->second->commands_.push_back(desc);
        if (query != nullptr) {
          desc_query->immediate_ = false;
          it->second->metric_queries_.push_back(desc_query);
        }

        command_lists_mutex_.unlock();
      }
    }
    else {
      command_lists_mutex_.unlock_shared();
    }
  }

  void AppendImageMemoryCopyCommand(
    ZeDeviceCommandHandle handle,
    ze_image_handle_t image,
    const void* src,
    const void* dst,
    ze_event_handle_t& event_to_signal,
    zet_metric_query_handle_t& query,
    ze_command_list_handle_t command_list,
    std::vector<uint64_t> *kids) {

    if (local_device_submissions_.IsFinalized()) {
      return;
    }

    ze_context_handle_t context = nullptr;
    command_lists_mutex_.lock_shared();
    auto it = command_lists_.find(command_list);
    if (it != command_lists_.end()) {
      context = it->second->context_;
    }

    int mtype = GetMemoryTransferType(context, src, context, dst);
    if (mtype != -1) {
      handle = ZeDeviceCommandHandle(int(handle) + mtype);
    }

    size_t size = GetImageSize(image);

    uint64_t command_id;
    bool found = false;

    kernel_command_properties_mutex_.lock_shared();
    auto kit = active_command_properties_->find(handle);
    if (kit != active_command_properties_->end()) {
      command_id = kit->second.id_;
      found = true;
    }
    kernel_command_properties_mutex_.unlock_shared();

    if (found && (it != command_lists_.end())) {
      ZeCommand *desc = nullptr;
      ZeCommandMetricQuery *desc_query = nullptr;

      desc = local_device_submissions_.GetKernelCommand();

      desc->type_ = KERNEL_COMMAND_TYPE_MEMORY;
      desc->kernel_command_id_ = command_id;;
      desc->engine_ordinal_ = it->second->engine_ordinal_;
      desc->engine_index_ = it->second->engine_index_;
      desc->host_time_origin_ = it->second->host_time_origin_;  // in ns
      desc->device_timer_frequency_ = it->second->device_timer_frequency_;
      desc->device_timer_mask_ = it->second->device_timer_mask_;
      desc->device_ns_per_cycle_ = it->second->device_ns_per_cycle_;
      desc->device_ = it->second->device_;
      ze_context_handle_t context = it->second->context_;

      // Read the command-list state before releasing the lock: the map entry may be
      // erased by another thread once the lock is gone, so it->second is not touched
      // again until the lock is re-taken.
      bool graph_capturing = it->second->graph_capturing_;
      bool in_order = it->second->in_order_;
      bool immediate = it->second->immediate_;

      command_lists_mutex_.unlock_shared();

      desc->group_count_ = {0, 0, 0};
      desc->event_ = event_to_signal;
      desc->in_order_counter_event_ = ze_instance_data.in_order_counter_event_;
      desc->command_list_ = command_list;
      desc->mem_size_ = size;
      desc->queue_ = nullptr;
      desc->tid_ = utils::GetTid();

      desc->device_global_timestamps_ = nullptr;
      desc->timestamps_on_event_reset_ = nullptr;
      desc->timestamps_on_commands_completion_ = nullptr;
      desc->timestamp_event_ = nullptr;
      desc->timestamp_seq_ = -1;
      desc->index_timestamps_on_commands_completion_ = nullptr;
      desc->index_timestamps_on_event_reset_ = nullptr;

      if (ze_instance_data.in_order_counter_event_ && in_order) {
        ze_result_t status = ZE_FUNC(zeCommandListAppendSignalEvent)(command_list, ze_instance_data.in_order_counter_event_);
        UNITRACE_ASSERT(status == ZE_RESULT_SUCCESS);
      }

      if (query != nullptr) {
        desc_query = local_device_submissions_.GetCommandMetricQuery();

        ze_event_handle_t metric_query_event = event_cache_.GetEvent(context);
        ze_result_t status = ZE_FUNC(zetCommandListAppendMetricQueryEnd)(command_list, query, metric_query_event, 0, nullptr);
        UNITRACE_ASSERT(status == ZE_RESULT_SUCCESS);
        desc_query->metric_query_ = query;
        desc_query->metric_query_event_ = metric_query_event;
      }

      uint64_t host_timestamp = ze_instance_data.timestamp_host;

      // In graph capture mode the command goes into the capture target; the
      // target is re-read under the locks in StoreCommandInGraph (capture may
      // have ended since graph_capturing was read).
      if (graph_capturing && StoreCommandInGraph(command_list, desc, desc_query, host_timestamp, event_to_signal)) {
      } else if (immediate) {
        desc->immediate_ = true;
        desc->instance_id_ = UniKernelInstanceId::GetKernelInstanceId();
        desc->append_time_ = host_timestamp;
        desc->submit_time_ = host_timestamp;
        desc->submit_time_device_ = ze_instance_data.timestamp_device;  // append time and submit time are the same
        desc->command_metric_query_ = nullptr;

        local_device_submissions_.SubmitKernelCommand(desc);

        kids->push_back(desc->instance_id_);
        if (query != nullptr) {
          desc_query->instance_id_ = desc->instance_id_;
          desc_query->immediate_ = true;
          local_device_submissions_.SubmitCommandMetricQuery(desc_query);
        }
      }
      else {
        desc->append_time_ = host_timestamp;
        desc->immediate_ = false;
        desc->command_metric_query_ = desc_query;

        command_lists_mutex_.lock();

        it->second->commands_.push_back(desc);
        if (query != nullptr) {
          desc_query->immediate_ = false;
          it->second->metric_queries_.push_back(desc_query);
        }

        command_lists_mutex_.unlock();
      }
    }
    else {
      command_lists_mutex_.unlock_shared();
    }
  }

  void AppendCommand(
      ZeDeviceCommandHandle handle,
      ze_event_handle_t& event_to_signal,
      zet_metric_query_handle_t& query,
      ze_command_list_handle_t command_list,
      std::vector<uint64_t> *kids) {

    if (local_device_submissions_.IsFinalized()) {
      return;
    }

    command_lists_mutex_.lock_shared();

    uint64_t command_id;
    bool found = false;

    kernel_command_properties_mutex_.lock_shared();
    auto kit = active_command_properties_->find(handle);
    if (kit != active_command_properties_->end()) {
      command_id = kit->second.id_;
      found = true;
    }
    kernel_command_properties_mutex_.unlock_shared();

    auto it = command_lists_.find(command_list);
    if (found && (it != command_lists_.end())) {
      ZeCommand *desc = nullptr;
      ZeCommandMetricQuery *desc_query = nullptr;

      desc = local_device_submissions_.GetKernelCommand();

      desc->type_ = KERNEL_COMMAND_TYPE_COMMAND;
      desc->kernel_command_id_ = command_id;;
      desc->engine_ordinal_ = it->second->engine_ordinal_;
      desc->engine_index_ = it->second->engine_index_;
      desc->host_time_origin_ = it->second->host_time_origin_;  // in ns
      desc->device_timer_frequency_ = it->second->device_timer_frequency_;
      desc->device_timer_mask_ = it->second->device_timer_mask_;
      desc->device_ns_per_cycle_ = it->second->device_ns_per_cycle_;
      desc->device_ = it->second->device_;
      ze_context_handle_t context = it->second->context_;

      // Read the command-list state before releasing the lock: the map entry may be
      // erased by another thread once the lock is gone, so it->second is not touched
      // again until the lock is re-taken.
      bool graph_capturing = it->second->graph_capturing_;
      bool in_order = it->second->in_order_;
      bool immediate = it->second->immediate_;

      command_lists_mutex_.unlock_shared();

      desc->group_count_ = {0, 0, 0};
      desc->mem_size_ = 0;
      desc->event_ = event_to_signal;
      desc->in_order_counter_event_ = ze_instance_data.in_order_counter_event_;
      desc->command_list_ = command_list;
      desc->queue_ = nullptr;
      desc->tid_ = utils::GetTid();

      desc->device_global_timestamps_ = nullptr;
      desc->timestamp_seq_ = -1;
      desc->timestamps_on_event_reset_ = nullptr;
      desc->timestamps_on_commands_completion_ = nullptr;
      desc->timestamp_event_ = nullptr;
      desc->index_timestamps_on_commands_completion_ = nullptr;
      desc->index_timestamps_on_event_reset_ = nullptr;

      if (ze_instance_data.in_order_counter_event_ && in_order) {
        ze_result_t status = ZE_FUNC(zeCommandListAppendSignalEvent)(command_list, ze_instance_data.in_order_counter_event_);
        UNITRACE_ASSERT(status == ZE_RESULT_SUCCESS);
      }

      if (query != nullptr) {
        desc_query = local_device_submissions_.GetCommandMetricQuery();

        ze_event_handle_t metric_query_event = event_cache_.GetEvent(context);
        desc_query->metric_query_ = query;
        desc_query->metric_query_event_ = metric_query_event;
        ze_result_t status = ZE_FUNC(zetCommandListAppendMetricQueryEnd)(command_list, query, metric_query_event, 0, nullptr);
        UNITRACE_ASSERT(status == ZE_RESULT_SUCCESS);
      }

      uint64_t host_timestamp = ze_instance_data.timestamp_host;

      // In graph capture mode the command goes into the capture target; the
      // target is re-read under the locks in StoreCommandInGraph (capture may
      // have ended since graph_capturing was read).
      if (graph_capturing && StoreCommandInGraph(command_list, desc, desc_query, host_timestamp, event_to_signal)) {
      } else if (immediate) {
        desc->immediate_ = true;
        desc->instance_id_ = UniKernelInstanceId::GetKernelInstanceId();
        desc->append_time_ = host_timestamp;
        desc->submit_time_ = host_timestamp;
        desc->submit_time_device_ = ze_instance_data.timestamp_device;  // append time and submit time are the same
        desc->command_metric_query_ = nullptr;

        local_device_submissions_.SubmitKernelCommand(desc);
        kids->push_back(desc->instance_id_);
        if (query != nullptr) {
          desc_query->instance_id_ = desc->instance_id_;
          desc_query->immediate_ = true;
          local_device_submissions_.SubmitCommandMetricQuery(desc_query);
        }
      }
      else {
        // TODO: what happens if an event associated with a barrier gets reset?
        desc->append_time_ = host_timestamp;
        desc->immediate_ = false;
        desc->command_metric_query_ = desc_query;

        command_lists_mutex_.lock();

        it->second->commands_.push_back(desc);
        if (query != nullptr) {
          desc_query->immediate_ = false;
          it->second->metric_queries_.push_back(desc_query);
        }

        command_lists_mutex_.unlock();
      }
    }
    else {
      command_lists_mutex_.unlock_shared();
    }
  }

  void AppendCommand(ZeDeviceCommandHandle handle, ZeCommandList *cl, std::vector<uint64_t> *kids, uint64_t *dts) {

    if (local_device_submissions_.IsFinalized()) {
      return;
    }

    if (dts == nullptr) {
      std::cerr << "[WARNING] Invalid timestamp slot" << std::endl;
      return;  // ignore this command
    }

    uint64_t command_id;
    bool found = false;

    kernel_command_properties_mutex_.lock_shared();
    auto kit = active_command_properties_->find(handle);
    if (kit != active_command_properties_->end()) {
      command_id = kit->second.id_;
      found = true;
    }
    kernel_command_properties_mutex_.unlock_shared();

    if (found) {
      ZeCommand *desc = nullptr;

      desc = local_device_submissions_.GetKernelCommand();

      desc->type_ = KERNEL_COMMAND_TYPE_COMMAND;
      desc->kernel_command_id_ = command_id;;
      desc->engine_ordinal_ = cl->engine_ordinal_;
      desc->engine_index_ = cl->engine_index_;
      desc->host_time_origin_ = cl->host_time_origin_;  // in ns
      desc->device_timer_frequency_ = cl->device_timer_frequency_;
      desc->device_timer_mask_ = cl->device_timer_mask_;
      desc->device_ns_per_cycle_ = cl->device_ns_per_cycle_;
      desc->device_ = cl->device_;

      desc->group_count_ = {0, 0, 0};
      desc->mem_size_ = 0;
      desc->event_ = nullptr;
      desc->in_order_counter_event_ = ze_instance_data.in_order_counter_event_;
      desc->command_list_ = cl->cmdlist_;
      desc->queue_ = nullptr;
      desc->tid_ = utils::GetTid();

      desc->timestamp_seq_ = -1;
      desc->timestamps_on_event_reset_ = nullptr;
      desc->timestamps_on_commands_completion_ = nullptr;
      desc->index_timestamps_on_commands_completion_ = nullptr;
      desc->index_timestamps_on_event_reset_ = nullptr;

      // dts points to end timestamp but we need start timestamp too which is immediately followed by end timestamp
      // hence dts - 1
      desc->device_global_timestamps_ = dts - 1;  // dts points to end timestamp but start timestamp is needed also which immediately
      desc->timestamp_event_ = cl->timestamp_event_to_signal_;

      uint64_t host_timestamp = ze_instance_data.timestamp_host;
      if (cl->immediate_) {
        desc->immediate_ = true;
        desc->instance_id_ = UniKernelInstanceId::GetKernelInstanceId();
        desc->append_time_ = host_timestamp;
        desc->submit_time_ = host_timestamp;
        desc->submit_time_device_ = ze_instance_data.timestamp_device;  // append time and submit time are the same
        desc->command_metric_query_ = nullptr;

        local_device_submissions_.SubmitKernelCommand(desc);
        kids->push_back(desc->instance_id_);
      }
      else {
        desc->append_time_ = host_timestamp;
        desc->immediate_ = false;
        desc->command_metric_query_ = nullptr;
        cl->commands_.push_back(desc);
      }
    }
  }

  // Stores a command into the graph that command_list is capturing into and
  // tracks the signal event. The capture target is read here, under
  // command_lists_mutex_ (shared) and graphs_mutex_ (graph contents, always taken
  // after command_lists_mutex_), so it cannot change or be destroyed between the
  // check and the store. Returns false if the command list is no longer
  // capturing; the caller then handles the command as a regular one.
  bool StoreCommandInGraph(ze_command_list_handle_t command_list, ZeCommand* desc,
                           ZeCommandMetricQuery* desc_query, uint64_t host_timestamp,
                           ze_event_handle_t signal_event) {
    std::shared_lock<std::shared_mutex> cmd_lock(command_lists_mutex_);
    std::lock_guard<std::shared_mutex> graph_lock(graphs_mutex_);
    auto it = command_lists_.find(command_list);
    if (it == command_lists_.end() || !it->second->graph_capturing_ ||
        it->second->graph_capture_target_ == nullptr) {
      return false;
    }
    ZeGraph* graph = it->second->graph_capture_target_;

    desc->immediate_ = true;
    desc->graph_command_ = true;
    desc->append_time_ = host_timestamp;
    desc->command_metric_query_ = desc_query;

    graph->commands_.push_back(desc);
    if (desc_query != nullptr) {
      desc_query->immediate_ = false;
      graph->metric_queries_.push_back(desc_query);
    }

    // Track signal event for fork detection and join handling
    if (signal_event != nullptr) {
      graph->event_to_cmdlist_[signal_event] = command_list;
    }
    // The application's counter-based event was replaced by our timing event
    // and is signaled after the command; other command lists wait on it.
    if (desc->in_order_counter_event_ != nullptr) {
      graph->event_to_cmdlist_[desc->in_order_counter_event_] = command_list;
    }
    return true;
  }

  // Detects fork and join transitions during graph capture.
  //
  // Fork: when a non-capturing cmdlist waits on an event signaled during an
  //   active graph capture, it auto-transitions into capture mode.
  // Join: when the primary cmdlist waits on an event signaled by a forked
  //   cmdlist, capture ends on that fork. Per spec each fork must join back
  //   to the primary cmdlist (no nested forks).
  void CheckAndApplyForkTransition(
      ze_command_list_handle_t command_list,
      uint32_t num_wait_events, ze_event_handle_t* wait_events) {
    if (wait_events == nullptr || num_wait_events == 0) return;

    // Cheap shared-lock pass first; the common case is no match
    ZeGraph* target = FindForkSourceGraph(num_wait_events, wait_events);
    if (target == nullptr) return;

    // Decide and apply under both exclusive locks: the search above released
    // its locks, so re-check that the graph is still tracked and still matches
    // a wait event, and read the command list state here.
    std::lock_guard<std::shared_mutex> cmd_lock(command_lists_mutex_);
    std::lock_guard<std::shared_mutex> graph_lock(graphs_mutex_);
    auto clit = command_lists_.find(command_list);
    if (clit == command_lists_.end()) {
      return;
    }
    const bool already_capturing = clit->second->graph_capturing_;
    ZeGraph* const existing_target = clit->second->graph_capture_target_;
    bool target_matches = false;
    for (auto& [gh, ginfo] : graphs_) {
      if (ginfo == target) {
        for (uint32_t i = 0; i < num_wait_events; ++i) {
          if (target->event_to_cmdlist_.count(wait_events[i])) {
            target_matches = true;
            break;
          }
        }
        break;
      }
    }
    if (!target_matches) return;

    // --- Join: primary waits on fork events → end capture on those forks ---
    if (already_capturing && command_list == target->primary_command_list_) {
      for (uint32_t i = 0; i < num_wait_events; ++i) {
        auto evt_it = target->event_to_cmdlist_.find(wait_events[i]);
        if (evt_it == target->event_to_cmdlist_.end()) continue;
        ze_command_list_handle_t fork_cl = evt_it->second;
        if (fork_cl == target->primary_command_list_) continue;
        auto fit = command_lists_.find(fork_cl);
        if (fit != command_lists_.end() && fit->second->graph_capturing_) {
          fit->second->graph_capturing_ = false;
          fit->second->graph_capture_target_ = nullptr;
        }
        target->forked_command_lists_.erase(fork_cl);
      }
      return;
    }

    // Already capturing into the same graph — nothing to do
    if (already_capturing && existing_target == target) return;

    // Cross-graph merge prevention
    if (already_capturing && existing_target != nullptr && existing_target != target) {
      std::cerr << "[ERROR] Cross-graph merge detected: command list " << command_list
                << " is already capturing into a different graph." << std::endl;
      return;
    }

    // --- Fork: auto-transition this cmdlist into capture mode ---
    if (!already_capturing) {
      clit->second->graph_capturing_ = true;
      clit->second->graph_capture_target_ = target;
    }
    target->forked_command_lists_.insert(command_list);
  }

  // Called when zeGraphDestroyExp succeeds - cleanup graph tracking
  void OnGraphDestroy(ze_graph_handle_t graph) {
    std::lock_guard<std::shared_mutex> cmd_lock(command_lists_mutex_);
    std::lock_guard<std::shared_mutex> graph_lock(graphs_mutex_);
    auto git = graphs_.find(graph);
    if (git != graphs_.end()) {
      ZeGraph* g = git->second;
      if (g != nullptr) {
        // Reset any command lists still referencing this graph
        for (auto& [cl_handle, cl] : command_lists_) {
          if (cl->graph_capture_target_ == g) {
            cl->graph_capturing_ = false;
            cl->graph_capture_target_ = nullptr;
            cl->pending_graph_capture_ = nullptr;
          }
        }
        ReleaseGraphResources(*g);
        delete g;
      }
      graphs_.erase(git);
    }
  }

  // True if the cmdlist is currently inside a graph capture. Used so the
  // append callbacks keep capturing into the graph even when collection is
  // paused.
  bool IsCommandListGraphCapturing(ze_command_list_handle_t command_list) {
    std::shared_lock<std::shared_mutex> lock(command_lists_mutex_);
    auto it = command_lists_.find(command_list);
    return (it != command_lists_.end() && it->second->graph_capturing_);
  }

  // True if any wait event is a fork-signal of an active graph capture.
  // Lets the very first append on a fork cmdlist through while collection
  // is paused, before its graph_capturing_ flag has been flipped.
  bool WouldTriggerGraphCapture(uint32_t num_wait_events,
                                ze_event_handle_t* wait_events) {
    return FindForkSourceGraph(num_wait_events, wait_events) != nullptr;
  }

  // Returns the graph whose captured signal events include one of the wait
  // events, or nullptr. Takes the same locks, in the same order, as the
  // writers of event_to_cmdlist_ (command_lists_mutex_, then graphs_mutex_),
  // both shared. The result is only a hint: callers that act on it must
  // re-check under the exclusive locks.
  ZeGraph* FindForkSourceGraph(uint32_t num_wait_events,
                               ze_event_handle_t* wait_events) {
    if (wait_events == nullptr || num_wait_events == 0) return nullptr;
    std::shared_lock<std::shared_mutex> cmd_lock(command_lists_mutex_);
    std::shared_lock<std::shared_mutex> graph_lock(graphs_mutex_);
    for (auto& [gh, ginfo] : graphs_) {
      for (uint32_t i = 0; i < num_wait_events; ++i) {
        if (ginfo->event_to_cmdlist_.count(wait_events[i])) {
          return ginfo;
        }
      }
    }
    return nullptr;
  }

  // Whether an append on this command list should be instrumented. Always
  // true when collection is enabled; while paused, still true if the list is
  // mid graph-capture, so the captured graph is populated for later replay.
  bool ShouldCaptureAppend(ze_command_list_handle_t command_list,
                           uint32_t num_wait_events,
                           ze_event_handle_t* wait_events) {
    return UniController::IsCollectionEnabled() ||
           IsCommandListGraphCapturing(command_list) ||
           WouldTriggerGraphCapture(num_wait_events, wait_events);
  }

  // Release all resources owned by a ZeGraph (events, metric queries, commands)
  void ReleaseGraphResources(ZeGraph& graph_info) {
    ReleaseRecordedCommands(graph_info.commands_, graph_info.metric_queries_);
    ReleasePausedExecutionMarkers(graph_info);
  }

  // Called when zeExecutableGraphDestroyExp succeeds - cleanup executable graph mapping
  void OnExecutableGraphDestroy(ze_executable_graph_handle_t exec_graph) {
    std::lock_guard<std::shared_mutex> lock(executable_graphs_mutex_);
    executable_to_source_graph_.erase(exec_graph);
  }

  // Called when zeCommandListBeginGraphCaptureExp succeeds (no graph handle yet).
  // Allocates a temporary ZeGraph so that Append* methods can capture commands
  // into it.  OnEndGraphCapture will adopt this into graphs_ under the real handle.
  void OnBeginGraphCaptureNoGraph(ze_command_list_handle_t command_list) {
    std::lock_guard<std::shared_mutex> lock(command_lists_mutex_);
    // The new graph becomes reachable through graph_capture_target_; its
    // contents are guarded by graphs_mutex_ like every other graph's.
    std::lock_guard<std::shared_mutex> graph_lock(graphs_mutex_);
    auto it = command_lists_.find(command_list);
    if (it == command_lists_.end()) {
      return;
    }

    // Allocate a temporary graph info to accumulate captured commands
    ZeGraph* pending = new ZeGraph();
    pending->primary_command_list_ = command_list;

    it->second->graph_capturing_ = true;
    it->second->graph_capture_target_ = pending;
    it->second->pending_graph_capture_ = pending;  // Ownership tracked here
  }

  // Called when zeCommandListBeginCaptureIntoGraphExp succeeds - start tracking captures
  void OnBeginGraphCapture(ze_command_list_handle_t command_list, ze_graph_handle_t graph) {
    // One critical section, so the command list cannot go away and the graph
    // cannot be reset or destroyed between the check and the update.
    std::lock_guard<std::shared_mutex> cmd_lock(command_lists_mutex_);
    std::lock_guard<std::shared_mutex> graph_lock(graphs_mutex_);
    auto it = command_lists_.find(command_list);
    if (it == command_lists_.end()) {
      return;
    }

    // Create or update the graph entry and reset capture state
    auto git = graphs_.try_emplace(graph, nullptr).first;
    if (git->second == nullptr) {
      git->second = new ZeGraph();
    }
    ZeGraph* graph_info = git->second;
    graph_info->commands_.clear();
    graph_info->metric_queries_.clear();
    graph_info->primary_command_list_ = command_list;
    graph_info->forked_command_lists_.clear();
    graph_info->event_to_cmdlist_.clear();
    graph_info->executed_while_paused_.store(false, std::memory_order_relaxed);

    // Mark command list as in graph capture mode with pointer to graph in graphs_ map
    it->second->graph_capturing_ = true;
    it->second->graph_capture_target_ = graph_info;
  }

  // Called when zeCommandListEndGraphCaptureExp succeeds - stop tracking captures
  void OnEndGraphCapture(ze_command_list_handle_t command_list, ze_graph_handle_t graph) {
    // Get pending capture (if any) and reset capture state on command list
    ZeGraph* pending = nullptr;

    // One critical section: the target graph's fork and event sets are graph
    // contents (graphs_mutex_), and the pending graph is adopted atomically.
    std::lock_guard<std::shared_mutex> cmd_lock(command_lists_mutex_);
    std::lock_guard<std::shared_mutex> graph_lock(graphs_mutex_);

    // Reset capture state on primary and all forked command lists
    {
      auto it = command_lists_.find(command_list);
      if (it != command_lists_.end()) {
        pending = it->second->pending_graph_capture_;
        ZeGraph* target = it->second->graph_capture_target_;
        it->second->graph_capturing_ = false;
        it->second->graph_capture_target_ = nullptr;
        it->second->pending_graph_capture_ = nullptr;

        // End capture on all forked command lists
        if (target != nullptr) {
          for (auto forked_cl : target->forked_command_lists_) {
            auto fit = command_lists_.find(forked_cl);
            if (fit != command_lists_.end()) {
              fit->second->graph_capturing_ = false;
              fit->second->graph_capture_target_ = nullptr;
            }
          }
          // Clear event tracking data now that capture is complete.
          // Prevents stale events from triggering false fork matches
          // in CheckAndApplyForkTransition during a later capture.
          target->event_to_cmdlist_.clear();
          target->forked_command_lists_.clear();
        }
      }
    }

    {
      auto git = graphs_.find(graph);
      if (git == graphs_.end()) {
        // BeginGraphCaptureExp path: adopt the pending capture into graphs_
        if (pending != nullptr) {
          graphs_.insert({graph, pending});
        }
      } else {
        // BeginCaptureIntoGraphExp path: graph already exists with captured commands.
        // If there was somehow a pending capture, clean it up.
        if (pending != nullptr) {
          ReleaseGraphResources(*pending);
          delete pending;
        }
      }
    }
  }

  // Called when zeCommandListInstantiateGraphExp succeeds - map executable to source graph
  void OnInstantiateGraph(ze_graph_handle_t graph, ze_executable_graph_handle_t exec_graph) {
    // Map executable graph directly to source graph's ZeGraph
    ZeGraph* graph_info = nullptr;
    {
      // Same lock order as every other graphs_ access.
      std::shared_lock<std::shared_mutex> cmd_lock(command_lists_mutex_);
      std::shared_lock<std::shared_mutex> lock(graphs_mutex_);
      auto git = graphs_.find(graph);
      if (git != graphs_.end()) {
        graph_info = git->second;
      }
    }

    if (graph_info != nullptr) {
      std::lock_guard<std::shared_mutex> lock(executable_graphs_mutex_);
      executable_to_source_graph_.insert({exec_graph, graph_info});
    }
  }

  // Called from Enter callback for zeCommandListAppendGraphExp.
  // Prepares timing entries for all captured kernels in the graph.
  // Mirrors the pattern in OnEnterCommandListImmediateAppendCommandListsExp.
  void PrepareGraphExecution(
      ze_command_list_handle_t command_list,
      ze_executable_graph_handle_t exec_graph) {

    if (local_device_submissions_.IsFinalized()) {
      return;
    }

    // Look up source graph info directly from executable graph
    ZeGraph* graph_info = nullptr;
    executable_graphs_mutex_.lock_shared();
    auto eit = executable_to_source_graph_.find(exec_graph);
    if (eit != executable_to_source_graph_.end()) {
      graph_info = eit->second;
    }
    executable_graphs_mutex_.unlock_shared();

    if (graph_info == nullptr) {
      return;  // Graph not tracked
    }

    // Get command list info for execution context
    ze_device_handle_t device = nullptr;
    uint32_t engine_ordinal = 0;
    uint32_t engine_index = 0;
    uintptr_t generation = 0;

    command_lists_mutex_.lock_shared();
    auto clit = command_lists_.find(command_list);
    if (clit != command_lists_.end()) {
      device = clit->second->device_;
      engine_ordinal = clit->second->engine_ordinal_;
      engine_index = clit->second->engine_index_;
      generation = clit->second->generation_;
    }
    command_lists_mutex_.unlock_shared();

    if (device == nullptr) {
      return;
    }

    // The graph's captured commands reuse the same physical events on every
    // replay. If a previous replay's clones are still in flight, this replay
    // would reset those events before their timestamps are read, dropping the
    // prior replay's records. A previous replay may have been appended to a
    // different command list, so wait on every command list that currently
    // has an in-flight clone carrying one of this graph's events,
    // then process the drained commands before staging this replay.
    DrainCollectedGraphReplays(graph_info);

    // First collected execution after executions while paused: wait for the
    // latest of them on their completion markers, then reset the events they
    // left signaled.
    if (graph_info->executed_while_paused_.load(std::memory_order_acquire)) {
      if (!WaitForGraphExecutionsWhilePaused(graph_info)) {
        return;
      }
      ProcessAllCommandsSubmitted(nullptr);
      std::vector<ZeCommand*> commands;
      std::vector<ZeCommandMetricQuery*> queries;
      graphs_mutex_.lock_shared();
      commands = graph_info->commands_;
      queries = graph_info->metric_queries_;
      graphs_mutex_.unlock_shared();
      ResetEventsUsedWhilePaused(commands, queries);
      graph_info->executed_while_paused_.store(false, std::memory_order_relaxed);
    }

    // Get timestamp for submit time
    uint64_t host_timestamp = 0;
    uint64_t device_timestamp = 0;

    GetExtrapolatedDeviceTimestamps(device, host_timestamp, device_timestamp);

    // Get graph captured commands and clone them for this execution
    graphs_mutex_.lock_shared();
    if (graph_info->commands_.empty()) {
      graphs_mutex_.unlock_shared();
      return;
    }

    // Clone each captured command for this execution (similar to PrepareToExecuteCommandListsLocked)
    for (auto command : graph_info->commands_) {
      ZeCommand* cmd = local_device_submissions_.GetKernelCommand();
      ZeCommandMetricQuery* cmd_query = nullptr;

      if (command->command_metric_query_ != nullptr) {
        cmd_query = local_device_submissions_.GetCommandMetricQuery();
      }
      *cmd = *command;

      cmd->instance_id_ = UniKernelInstanceId::GetKernelInstanceId();
      cmd->engine_ordinal_ = engine_ordinal;
      cmd->engine_index_ = engine_index;
      cmd->submit_time_ = host_timestamp;		//in ns
      cmd->submit_time_device_ = device_timestamp;	//in ticks
      cmd->tid_ = utils::GetTid();
      // Record the command list this replay runs on, so a later replay can
      // host-synchronize on it before reusing the shared captured events.
      cmd->command_list_ = command_list;
      cmd->command_list_generation_ = generation;

      local_device_submissions_.StageKernelCommand(cmd);

      if (cmd_query) {
        *cmd_query = *(command->command_metric_query_);
        cmd_query->instance_id_ = cmd->instance_id_;
        local_device_submissions_.StageCommandMetricQuery(cmd_query);
      }
      else {
        local_device_submissions_.StageCommandMetricQuery(nullptr);
      }
    }

    graphs_mutex_.unlock_shared();
  }

  static void OnEnterCommandListAppendLaunchKernel(
      ze_command_list_append_launch_kernel_params_t* params,
      void* global_data, void** instance_data) {
    // Snapshot the collection-enabled decision here, at enter, into the
    // thread-local instance state so the matching OnExit acts on this snapshot.
    // If OnExit instead re-checked UniController::IsCollectionEnabled() and a
    // session was stopped between enter and exit, it would destroy the
    // profiling event already appended into the command list and corrupt the
    // in-flight GPU submission (seen as UR_RESULT_ERROR_UNKNOWN on queue wait).
    ze_instance_data.instrument_ = false;
    ze_instance_data.query_ = nullptr;
    ZeCollector* collector = reinterpret_cast<ZeCollector*>(global_data);
    if (collector->ShouldCaptureAppend(*(params->phCommandList),
                                       *(params->pnumWaitEvents),
                                       *(params->pphWaitEvents))) {
      PrepareToAppendKernelCommand(collector, *(params->phSignalEvent), *(params->phCommandList), true, *(params->phKernel),
          *(params->pnumWaitEvents), *(params->pphWaitEvents));
    }
    else {
      *instance_data = nullptr;
    }
  }

  static void OnExitCommandListAppendLaunchKernel(
    ze_command_list_append_launch_kernel_params_t* params,
    ze_result_t result, void* global_data, void** /* instance_data */, std::vector<uint64_t> *kids) {

    ZeCollector* collector = reinterpret_cast<ZeCollector*>(global_data);
    // Act on the enter-time snapshot (ze_instance_data.instrument_), not a
    // fresh IsCollectionEnabled() check: if the session was stopped between
    // enter and exit, re-checking here would release (zeEventDestroy) the
    // profiling event already queued on the GPU and crash the app's wait.
    if ((result == ZE_RESULT_SUCCESS) && ze_instance_data.instrument_) {
      collector->AppendLaunchKernel(
        *(params->phKernel),
        *(params->ppLaunchFuncArgs),
        *(params->phSignalEvent),
        ze_instance_data.query_,
        *(params->phCommandList),
        kids);
    }
    else {
      collector->query_pools_.PutQuery(ze_instance_data.query_);
      collector->event_cache_.ReleaseEvent(*(params->phSignalEvent));
    }
  }

  static void OnEnterCommandListAppendLaunchKernelWithArguments(
      ze_command_list_append_launch_kernel_with_arguments_params_t* params,
      void* global_data, void** instance_data) {
    ze_instance_data.instrument_ = false;
    ze_instance_data.query_ = nullptr;
    ZeCollector* collector = reinterpret_cast<ZeCollector*>(global_data);
    if (collector->ShouldCaptureAppend(*(params->phCommandList),
                                       *(params->pnumWaitEvents),
                                       *(params->pphWaitEvents))) {
      PrepareToAppendKernelCommand(collector, *(params->phSignalEvent), *(params->phCommandList), true, *(params->phKernel),
          *(params->pnumWaitEvents), *(params->pphWaitEvents));
    }
    else {
      *instance_data = nullptr;
    }
  }

  static void OnExitCommandListAppendLaunchKernelWithArguments(
      ze_command_list_append_launch_kernel_with_arguments_params_t* params,
      ze_result_t result, void* global_data, void** /* instance_data */, std::vector<uint64_t> *kids) {
    ZeCollector* collector = reinterpret_cast<ZeCollector*>(global_data);
    if (result == ZE_RESULT_SUCCESS) {
      // The group size comes with the launch rather than from zeKernelSetGroupSize (e.g. the
      // OpenMP offload runtime), and the driver keeps it as kernel state. Record it before the
      // command is, so the command gets the right group size and kernel command id.
      const ze_group_size_t* gs = params->pgroupSizes;
      UpdateKernelGroupSize(*(params->phKernel), ZeKernelGroupSize{gs->groupSizeX, gs->groupSizeY, gs->groupSizeZ});
    }
    if ((result == ZE_RESULT_SUCCESS) && ze_instance_data.instrument_) {
        collector->AppendLaunchKernel(
          *(params->phKernel),
          params->pgroupCounts,
          *(params->phSignalEvent),
          ze_instance_data.query_,
          *(params->phCommandList),
          kids);
    }
    else {
      collector->query_pools_.PutQuery(ze_instance_data.query_);
      collector->event_cache_.ReleaseEvent(*(params->phSignalEvent));
    }
  }

  static void OnEnterCommandListAppendLaunchKernelWithParameters(
      ze_command_list_append_launch_kernel_with_parameters_params_t* params,
      void* global_data, void** instance_data) {
    ze_instance_data.instrument_ = false;
    ze_instance_data.query_ = nullptr;
    ZeCollector* collector = reinterpret_cast<ZeCollector*>(global_data);
    if (collector->ShouldCaptureAppend(*(params->phCommandList),
                                       *(params->pnumWaitEvents),
                                       *(params->pphWaitEvents))) {
      PrepareToAppendKernelCommand(collector, *(params->phSignalEvent), *(params->phCommandList), true, *(params->phKernel),
          *(params->pnumWaitEvents), *(params->pphWaitEvents));
    }
    else {
      *instance_data = nullptr;
    }
  }

  static void OnExitCommandListAppendLaunchKernelWithParameters(
      ze_command_list_append_launch_kernel_with_parameters_params_t* params,
      ze_result_t result, void* global_data, void** /* instance_data */, std::vector<uint64_t> *kids) {
    ZeCollector* collector = reinterpret_cast<ZeCollector*>(global_data);
    if ((result == ZE_RESULT_SUCCESS) && ze_instance_data.instrument_) {
        collector->AppendLaunchKernel(
          *(params->phKernel),
          *(params->ppGroupCounts),
          *(params->phSignalEvent),
          ze_instance_data.query_,
          *(params->phCommandList),
          kids);
    }
    else {
      collector->query_pools_.PutQuery(ze_instance_data.query_);
      collector->event_cache_.ReleaseEvent(*(params->phSignalEvent));
    }
  }

  static void OnEnterCommandListAppendLaunchCooperativeKernel(
      ze_command_list_append_launch_cooperative_kernel_params_t* params,
      void* global_data, void** /* instance_data */) {
    ze_instance_data.instrument_ = false;
    ze_instance_data.query_ = nullptr;
    ZeCollector* collector = reinterpret_cast<ZeCollector*>(global_data);
    if (collector->ShouldCaptureAppend(*(params->phCommandList),
                                       *(params->pnumWaitEvents),
                                       *(params->pphWaitEvents))) {
      PrepareToAppendKernelCommand(collector, *(params->phSignalEvent), *(params->phCommandList), true, *(params->phKernel),
          *(params->pnumWaitEvents), *(params->pphWaitEvents));
    }
  }

  static void OnExitCommandListAppendLaunchCooperativeKernel(
      ze_command_list_append_launch_cooperative_kernel_params_t* params,
      ze_result_t result, void* global_data, void** /* instance_data */, std::vector<uint64_t> *kids) {
    ZeCollector* collector = reinterpret_cast<ZeCollector*>(global_data);
    if ((result == ZE_RESULT_SUCCESS) && ze_instance_data.instrument_) {
        collector->AppendLaunchKernel(
          *(params->phKernel),
          *(params->ppLaunchFuncArgs),
          *(params->phSignalEvent),
          ze_instance_data.query_,
          *(params->phCommandList),
          kids);
    }
    else {
      collector->query_pools_.PutQuery(ze_instance_data.query_);
      collector->event_cache_.ReleaseEvent(*(params->phSignalEvent));
    }
  }

  static void OnEnterCommandListAppendLaunchKernelIndirect(
      ze_command_list_append_launch_kernel_indirect_params_t* params,
      void* global_data, void** /* instance_data */) {
    ze_instance_data.instrument_ = false;
    ze_instance_data.query_ = nullptr;
    ZeCollector* collector = reinterpret_cast<ZeCollector*>(global_data);
    if (collector->ShouldCaptureAppend(*(params->phCommandList),
                                       *(params->pnumWaitEvents),
                                       *(params->pphWaitEvents))) {
      PrepareToAppendKernelCommand(collector, *(params->phSignalEvent), *(params->phCommandList), true, *(params->phKernel),
          *(params->pnumWaitEvents), *(params->pphWaitEvents));
    }
  }

  static void OnExitCommandListAppendLaunchKernelIndirect(
      ze_command_list_append_launch_kernel_indirect_params_t* params,
      ze_result_t result, void* global_data, void** /* instance_data */, std::vector<uint64_t> *kids) {
    ZeCollector* collector = reinterpret_cast<ZeCollector*>(global_data);
    if ((result == ZE_RESULT_SUCCESS) && ze_instance_data.instrument_) {
        collector->AppendLaunchKernel(
          *(params->phKernel),
          *(params->ppLaunchArgumentsBuffer),
          *(params->phSignalEvent),
          ze_instance_data.query_,
          *(params->phCommandList),
          kids);
    }
    else {
      collector->query_pools_.PutQuery(ze_instance_data.query_);
      collector->event_cache_.ReleaseEvent(*(params->phSignalEvent));
    }
  }

  int GetMemoryTransferType(ze_context_handle_t src_context, const void *src) {

    int stype = -1;

    if (src_context != nullptr && src != nullptr) {
      ze_memory_allocation_properties_t props{ZE_STRUCTURE_TYPE_MEMORY_ALLOCATION_PROPERTIES,};
      ze_result_t status = ZE_FUNC(zeMemGetAllocProperties)(src_context, src, &props, nullptr);
      UNITRACE_ASSERT(status == ZE_RESULT_SUCCESS);

      switch (props.type) {
        case ZE_MEMORY_TYPE_HOST:
          stype = 0;
          break;
        case ZE_MEMORY_TYPE_DEVICE:
          stype = 1;
          break;
        case ZE_MEMORY_TYPE_UNKNOWN:
          stype = 2;
          break;
        case ZE_MEMORY_TYPE_SHARED:
          stype = 3;
          break;
        case ZE_MEMORY_TYPE_HOST_IMPORTED:
          stype = 0;
          break;
        default:
          break;
      }
    }
    return stype;
  }

  int GetMemoryTransferType(ze_context_handle_t src_context, const void *src, ze_context_handle_t dst_context, const void *dst) {

    int stype = -1;
    int dtype = -1;

    if (src_context != nullptr && src != nullptr) {
      ze_memory_allocation_properties_t props{ZE_STRUCTURE_TYPE_MEMORY_ALLOCATION_PROPERTIES,};
      ze_result_t status = ZE_FUNC(zeMemGetAllocProperties)(src_context, src, &props, nullptr);
      UNITRACE_ASSERT(status == ZE_RESULT_SUCCESS);

      switch (props.type) {
        case ZE_MEMORY_TYPE_HOST:
          stype = 0;
          break;
        case ZE_MEMORY_TYPE_DEVICE:
          stype = 1;
          break;
        case ZE_MEMORY_TYPE_UNKNOWN:
          stype = 2;
          break;
        case ZE_MEMORY_TYPE_SHARED:
          stype = 3;
          break;
        case ZE_MEMORY_TYPE_HOST_IMPORTED:
          stype = 0;
          break;
        default:
          break;
      }
    }

    if (dst_context != nullptr && dst != nullptr) {
      ze_memory_allocation_properties_t props{ZE_STRUCTURE_TYPE_MEMORY_ALLOCATION_PROPERTIES,};
      ze_result_t status = ZE_FUNC(zeMemGetAllocProperties)(dst_context, dst, &props, nullptr);
      UNITRACE_ASSERT(status == ZE_RESULT_SUCCESS);

      switch (props.type) {
        case ZE_MEMORY_TYPE_HOST:
          dtype = 0;
          break;
        case ZE_MEMORY_TYPE_DEVICE:
          dtype = 1;
          break;
        case ZE_MEMORY_TYPE_UNKNOWN:
          dtype = 2;
          break;
        case ZE_MEMORY_TYPE_SHARED:
          dtype = 3;
          break;
        case ZE_MEMORY_TYPE_HOST_IMPORTED:
          dtype = 0;
          break;
        default:
          break;
      }
    }

    if ((stype != -1) && (dtype != -1)) {
      return (stype << 2 | dtype);
    }
    else {
      return stype;
    }
  }

  static void OnEnterCommandListAppendMemoryCopy(
      ze_command_list_append_memory_copy_params_t* params,
      void* global_data, void** /* instance_data */) {
    ze_instance_data.instrument_ = false;
    ze_instance_data.query_ = nullptr;
    ZeCollector* collector = reinterpret_cast<ZeCollector*>(global_data);
    if (collector->ShouldCaptureAppend(*(params->phCommandList),
                                       *(params->pnumWaitEvents),
                                       *(params->pphWaitEvents))) {
      PrepareToAppendKernelCommand(collector, *(params->phSignalEvent), *(params->phCommandList), false,
          nullptr, *(params->pnumWaitEvents), *(params->pphWaitEvents));
    }
  }

  static void OnExitCommandListAppendMemoryCopy(
      ze_command_list_append_memory_copy_params_t* params,
      ze_result_t result, void* global_data, void** /* instance_data */, std::vector<uint64_t> *kids) {
    ZeCollector* collector = reinterpret_cast<ZeCollector*>(global_data);
    if ((result == ZE_RESULT_SUCCESS) && ze_instance_data.instrument_) {
      collector->AppendMemoryCommand(MemoryCopy, *(params->psize),
          *(params->psrcptr), *(params->pdstptr), *(params->phSignalEvent), ze_instance_data.query_,
          *(params->phCommandList), kids);
    }
    else {
      collector->query_pools_.PutQuery(ze_instance_data.query_);
      collector->event_cache_.ReleaseEvent(*(params->phSignalEvent));
    }
  }

  static void OnEnterCommandListAppendMemoryFill(
      ze_command_list_append_memory_fill_params_t* params,
      void* global_data, void** /* instance_data */) {
    ze_instance_data.instrument_ = false;
    ze_instance_data.query_ = nullptr;
    ZeCollector* collector = reinterpret_cast<ZeCollector*>(global_data);
    if (collector->ShouldCaptureAppend(*(params->phCommandList),
                                       *(params->pnumWaitEvents),
                                       *(params->pphWaitEvents))) {
      PrepareToAppendKernelCommand(collector, *(params->phSignalEvent), *(params->phCommandList), false,
          nullptr, *(params->pnumWaitEvents), *(params->pphWaitEvents));
    }
  }

  static void OnExitCommandListAppendMemoryFill(
      ze_command_list_append_memory_fill_params_t* params,
      ze_result_t result, void* global_data, void** /* instance_data */, std::vector<uint64_t> *kids) {
    ZeCollector* collector = reinterpret_cast<ZeCollector*>(global_data);
    if ((result == ZE_RESULT_SUCCESS) && ze_instance_data.instrument_) {
      collector->AppendMemoryCommand(MemoryFill, *(params->psize),
          *(params->pptr), nullptr, *(params->phSignalEvent), ze_instance_data.query_,
          *(params->phCommandList), kids);
    }
    else {
      collector->query_pools_.PutQuery(ze_instance_data.query_);
      collector->event_cache_.ReleaseEvent(*(params->phSignalEvent));
    }
  }

  static void OnEnterCommandListAppendBarrier(
      ze_command_list_append_barrier_params_t* params,
      void* global_data, void** /* instance_data */) {
    ze_instance_data.instrument_ = false;
    ze_instance_data.query_ = nullptr;
    ZeCollector* collector = reinterpret_cast<ZeCollector*>(global_data);
    if (collector->ShouldCaptureAppend(*(params->phCommandList),
                                       *(params->pnumWaitEvents),
                                       *(params->pphWaitEvents))) {
      PrepareToAppendKernelCommand(collector, *(params->phSignalEvent), *(params->phCommandList), false,
          nullptr, *(params->pnumWaitEvents), *(params->pphWaitEvents));
    }
  }

  static void OnExitCommandListAppendBarrier(
      ze_command_list_append_barrier_params_t* params,
      ze_result_t result, void* global_data, void** /* instance_data */, std::vector<uint64_t> *kids) {
    ZeCollector* collector = reinterpret_cast<ZeCollector*>(global_data);

    if ((result == ZE_RESULT_SUCCESS) && ze_instance_data.instrument_) {
      collector->AppendCommand(Barrier, *(params->phSignalEvent), ze_instance_data.query_,
          *(params->phCommandList), kids);
    }
    else {
      collector->query_pools_.PutQuery(ze_instance_data.query_);
      collector->event_cache_.ReleaseEvent(*(params->phSignalEvent));
    }
  }

  static void OnEnterCommandListAppendMemoryRangesBarrier(
      ze_command_list_append_memory_ranges_barrier_params_t* params,
      void* global_data, void** /* instance_data */) {
    ze_instance_data.instrument_ = false;
    ze_instance_data.query_ = nullptr;
    ZeCollector* collector = reinterpret_cast<ZeCollector*>(global_data);
    if (collector->ShouldCaptureAppend(*(params->phCommandList),
                                       *(params->pnumWaitEvents),
                                       *(params->pphWaitEvents))) {
      PrepareToAppendKernelCommand(collector, *(params->phSignalEvent), *(params->phCommandList), false,
          nullptr, *(params->pnumWaitEvents), *(params->pphWaitEvents));
    }
  }

  static void OnExitCommandListAppendMemoryRangesBarrier(
      ze_command_list_append_memory_ranges_barrier_params_t* params,
      ze_result_t result, void* global_data, void** /* instance_data */, std::vector<uint64_t> *kids) {
    ZeCollector* collector = reinterpret_cast<ZeCollector*>(global_data);
    if ((result == ZE_RESULT_SUCCESS) && ze_instance_data.instrument_) {
      collector->AppendCommand(MemoryRangesBarrier, *(params->phSignalEvent), ze_instance_data.query_,
          *(params->phCommandList), kids);
    }
    else {
      collector->query_pools_.PutQuery(ze_instance_data.query_);
      collector->event_cache_.ReleaseEvent(*(params->phSignalEvent));
    }
  }

  static void OnEnterCommandListAppendMemoryCopyRegion(
      ze_command_list_append_memory_copy_region_params_t* params,
      void* global_data, void** /* instance_data */) {
    ze_instance_data.instrument_ = false;
    ze_instance_data.query_ = nullptr;
    ZeCollector* collector = reinterpret_cast<ZeCollector*>(global_data);
    if (collector->ShouldCaptureAppend(*(params->phCommandList),
                                       *(params->pnumWaitEvents),
                                       *(params->pphWaitEvents))) {
      PrepareToAppendKernelCommand(collector, *(params->phSignalEvent), *(params->phCommandList), false,
          nullptr, *(params->pnumWaitEvents), *(params->pphWaitEvents));
    }
  }

  static void OnExitCommandListAppendMemoryCopyRegion(
      ze_command_list_append_memory_copy_region_params_t* params,
      ze_result_t result, void* global_data, void** /* instance_data */, std::vector<uint64_t> *kids) {
    ZeCollector* collector = reinterpret_cast<ZeCollector*>(global_data);
    if ((result == ZE_RESULT_SUCCESS) && ze_instance_data.instrument_) {
      size_t bytes_transferred = 0;
      const ze_copy_region_t* region = *(params->psrcRegion);

      if (region != nullptr) {
        if (region->depth != 0) {
          bytes_transferred *= region->depth;
        }
      }

      collector->AppendMemoryCommand(MemoryCopyRegion, bytes_transferred,
        *(params->psrcptr), *(params->pdstptr), *(params->phSignalEvent), ze_instance_data.query_,
         *(params->phCommandList), kids);
    }
    else {
      collector->query_pools_.PutQuery(ze_instance_data.query_);
      collector->event_cache_.ReleaseEvent(*(params->phSignalEvent));
    }
  }

  static void OnEnterCommandListAppendMemoryCopyFromContext(
      ze_command_list_append_memory_copy_from_context_params_t* params,
      void* global_data, void** /* instance_data */) {
    ze_instance_data.instrument_ = false;
    ze_instance_data.query_ = nullptr;
    ZeCollector* collector = reinterpret_cast<ZeCollector*>(global_data);
    if (collector->ShouldCaptureAppend(*(params->phCommandList),
                                       *(params->pnumWaitEvents),
                                       *(params->pphWaitEvents))) {
      PrepareToAppendKernelCommand(collector, *(params->phSignalEvent), *(params->phCommandList), false,
          nullptr, *(params->pnumWaitEvents), *(params->pphWaitEvents));
    }
  }

  static void OnExitCommandListAppendMemoryCopyFromContext(
      ze_command_list_append_memory_copy_from_context_params_t* params,
      ze_result_t result, void* global_data, void** /* instance_data */, std::vector<uint64_t> *kids) {
    ZeCollector* collector = reinterpret_cast<ZeCollector*>(global_data);
    if ((result == ZE_RESULT_SUCCESS) && ze_instance_data.instrument_) {
      ze_context_handle_t src_context = *(params->phContextSrc);
      collector->AppendMemoryCommandContext(MemoryCopyFromContext, *(params->psize),
        src_context, *(params->psrcptr), nullptr, *(params->pdstptr), *(params->phSignalEvent), ze_instance_data.query_,
        *(params->phCommandList), kids);
    }
    else {
      collector->query_pools_.PutQuery(ze_instance_data.query_);
      collector->event_cache_.ReleaseEvent(*(params->phSignalEvent));
    }
  }

  static void OnEnterCommandListAppendImageCopy(
      ze_command_list_append_image_copy_params_t* params,
      void* global_data, void** /* instance_data */) {
    ze_instance_data.instrument_ = false;
    ze_instance_data.query_ = nullptr;
    ZeCollector* collector = reinterpret_cast<ZeCollector*>(global_data);
    if (collector->ShouldCaptureAppend(*(params->phCommandList),
                                       *(params->pnumWaitEvents),
                                       *(params->pphWaitEvents))) {
      PrepareToAppendKernelCommand(collector, *(params->phSignalEvent), *(params->phCommandList), false,
          nullptr, *(params->pnumWaitEvents), *(params->pphWaitEvents));
    }
  }

  static void OnExitCommandListAppendImageCopy(
      ze_command_list_append_image_copy_params_t* params,
      ze_result_t result, void* global_data, void** /* instance_data */, std::vector<uint64_t> *kids) {
    ZeCollector* collector = reinterpret_cast<ZeCollector*>(global_data);
    if ((result == ZE_RESULT_SUCCESS) && ze_instance_data.instrument_) {
      collector->AppendImageMemoryCopyCommand(ImageCopy, *(params->phSrcImage),
        nullptr, nullptr, *(params->phSignalEvent), ze_instance_data.query_,
        *(params->phCommandList), kids);
    }
    else {
      collector->query_pools_.PutQuery(ze_instance_data.query_);
      collector->event_cache_.ReleaseEvent(*(params->phSignalEvent));
    }
  }

  static void OnEnterCommandListAppendImageCopyRegion(
      ze_command_list_append_image_copy_region_params_t* params,
      void* global_data, void** /* instance_data */) {
    ze_instance_data.instrument_ = false;
    ze_instance_data.query_ = nullptr;
    ZeCollector* collector = reinterpret_cast<ZeCollector*>(global_data);
    if (collector->ShouldCaptureAppend(*(params->phCommandList),
                                       *(params->pnumWaitEvents),
                                       *(params->pphWaitEvents))) {
      PrepareToAppendKernelCommand(collector, *(params->phSignalEvent), *(params->phCommandList), false,
          nullptr, *(params->pnumWaitEvents), *(params->pphWaitEvents));
    }
  }

  static void OnExitCommandListAppendImageCopyRegion(
      ze_command_list_append_image_copy_region_params_t* params,
      ze_result_t result, void* global_data, void** /* instance_data */, std::vector<uint64_t> *kids) {
    ZeCollector* collector = reinterpret_cast<ZeCollector*>(global_data);
    if ((result == ZE_RESULT_SUCCESS) && ze_instance_data.instrument_) {
      collector->AppendImageMemoryCopyCommand(ImageCopyRegion, *(params->phSrcImage),
        nullptr, nullptr, *(params->phSignalEvent), ze_instance_data.query_,
        *(params->phCommandList), kids);
    }
    else {
      collector->query_pools_.PutQuery(ze_instance_data.query_);
      collector->event_cache_.ReleaseEvent(*(params->phSignalEvent));
    }
  }

  static void OnEnterCommandListAppendImageCopyToMemory(
      ze_command_list_append_image_copy_to_memory_params_t* params,
      void* global_data, void** /* instance_data */) {
    ze_instance_data.instrument_ = false;
    ze_instance_data.query_ = nullptr;
    ZeCollector* collector = reinterpret_cast<ZeCollector*>(global_data);
    if (collector->ShouldCaptureAppend(*(params->phCommandList),
                                       *(params->pnumWaitEvents),
                                       *(params->pphWaitEvents))) {
      PrepareToAppendKernelCommand(collector, *(params->phSignalEvent), *(params->phCommandList), false,
          nullptr, *(params->pnumWaitEvents), *(params->pphWaitEvents));
    }
  }

  static void OnExitCommandListAppendImageCopyToMemory(
      ze_command_list_append_image_copy_to_memory_params_t* params,
      ze_result_t result, void* global_data, void** /* instance_data */, std::vector<uint64_t> *kids) {
    ZeCollector* collector = reinterpret_cast<ZeCollector*>(global_data);
    if ((result == ZE_RESULT_SUCCESS) && ze_instance_data.instrument_) {
      collector->AppendImageMemoryCopyCommand(ImageCopyToMemory, *(params->phSrcImage),
        nullptr, *(params->pdstptr), *(params->phSignalEvent), ze_instance_data.query_,
        *(params->phCommandList), kids);
    }
    else {
      collector->query_pools_.PutQuery(ze_instance_data.query_);
      collector->event_cache_.ReleaseEvent(*(params->phSignalEvent));
    }
  }

  static void OnEnterCommandListAppendImageCopyFromMemory(
      ze_command_list_append_image_copy_from_memory_params_t* params,
      void* global_data, void** /* instance_data */) {
    ze_instance_data.instrument_ = false;
    ze_instance_data.query_ = nullptr;
    ZeCollector* collector = reinterpret_cast<ZeCollector*>(global_data);
    if (collector->ShouldCaptureAppend(*(params->phCommandList),
                                       *(params->pnumWaitEvents),
                                       *(params->pphWaitEvents))) {
      PrepareToAppendKernelCommand(collector, *(params->phSignalEvent), *(params->phCommandList), false,
          nullptr, *(params->pnumWaitEvents), *(params->pphWaitEvents));
    }
  }

  static void OnExitCommandListAppendImageCopyFromMemory(
      ze_command_list_append_image_copy_from_memory_params_t* params,
      ze_result_t result, void* global_data, void** /* instance_data */, std::vector<uint64_t> *kids) {
    ZeCollector* collector = reinterpret_cast<ZeCollector*>(global_data);
    if ((result == ZE_RESULT_SUCCESS) && ze_instance_data.instrument_) {
      size_t bytes_transferred = 0;
      const ze_image_region_t* region = *(params->ppDstRegion);

      if (region != nullptr) {
        bytes_transferred = region->width * region->height;
        if (region->depth != 0) {
          bytes_transferred *= region->depth;
        }
      }

      collector->AppendMemoryCommand(ImageCopyFromMemory, bytes_transferred,
        *(params->psrcptr), nullptr, *(params->phSignalEvent), ze_instance_data.query_,
        *(params->phCommandList), kids);
    }
    else {
      collector->query_pools_.PutQuery(ze_instance_data.query_);
      collector->event_cache_.ReleaseEvent(*(params->phSignalEvent));
    }
  }

  static void OnEnterCommandListAppendEventReset(ze_command_list_append_event_reset_params_t* params, void* global_data, void** instance_data) {

    ZeCollector* collector = reinterpret_cast<ZeCollector*>(global_data);

    if (!(collector->reset_event_on_device_)) {
      return;
    }
    // First touch before any lock; see local_device_submissions_.
    const bool thread_finalized = local_device_submissions_.IsFinalized();

    collector->command_lists_mutex_.lock();
    auto it = collector->command_lists_.find(*(params->phCommandList));
    if (it != collector->command_lists_.end() && it->second->immediate_) {
      if (thread_finalized) {
        collector->command_lists_mutex_.unlock();
        return;
      }
      if (!it->second->in_order_) {
        std::cerr << "[WARNING] Event reset in out-of-order immediate command list" << std::endl;
      }
      // Immediate command list: if a submitted command on this list signals the
      // event, wait for it and process the submitted commands. The scan takes
      // the shared lock briefly; the wait and the processing run with no lock
      // held, so other threads can still submit work (and signal the event),
      // and ProcessCommandsSubmitted() takes the shared lock itself.
      collector->command_lists_mutex_.unlock();
      bool event_in_use = false;
      global_device_submissions_mutex_.lock_shared();
      for (ZeCommand *command : local_device_submissions_.commands_submitted_) {
        if (command->command_list_ == *(params->phCommandList) && command->event_ == *(params->phEvent)) {
          event_in_use = true;
          break;
        }
      }
      global_device_submissions_mutex_.unlock_shared();
      if (event_in_use) {
        auto status = ZE_FUNC(zeEventHostSynchronize)(*(params->phEvent), UINT64_MAX);
        if (status != ZE_RESULT_SUCCESS) {
          std::cerr << "[ERROR] Failed to synchronize event when tracing event reset on device" << std::endl;
        } else {
          collector->ProcessCommandsSubmitted(nullptr);
        }
      }
      return;
    }

    if ((it != collector->command_lists_.end()) && !(it->second->immediate_)) {
      auto it2 = it->second->event_to_timestamp_seq_.find(*(params->phEvent));
      if (it2 != it->second->event_to_timestamp_seq_.end()) {
        int slot = it->second->num_timestamps_on_event_reset_++;
        it->second->index_timestamps_on_event_reset_[it2->second] = slot;
        ze_kernel_timestamp_result_t *ts = nullptr;
        size_t slice = slot / number_timestamps_per_slice_;
        if (it->second->timestamps_on_event_reset_.size() <= slice) {
          ze_host_mem_alloc_desc_t host_alloc_desc = {ZE_STRUCTURE_TYPE_HOST_MEM_ALLOC_DESC, nullptr, 0};
          auto status = ZE_FUNC(zeMemAllocHost)(it->second->context_, &host_alloc_desc, number_timestamps_per_slice_ * sizeof(ze_kernel_timestamp_result_t), cache_line_size_, (void **)&ts);
          UniMemory::ExitIfOutOfMemory((void *)(ts));
          if (status != ZE_RESULT_SUCCESS) {
            std::cerr << "[ERROR] Failed to allocate host memory for timestamps (status = 0x" << std::hex << status << std::dec << ")" << std::endl;
            exit(-1);
          }
          it->second->timestamps_on_event_reset_.push_back(ts);
        }
        else {
          ts = it->second->timestamps_on_event_reset_[slice];
        }
        int idx = slot % number_timestamps_per_slice_;
        auto status = ZE_FUNC(zeCommandListAppendQueryKernelTimestamps)(*(params->phCommandList), 1, (ze_event_handle_t *)(params->phEvent), (void *)&(ts[idx]), nullptr, nullptr, 1, (ze_event_handle_t *)(params->phEvent));
        if (status != ZE_RESULT_SUCCESS) {
          std::cerr << "[ERROR] Failed to get kernel timestamps (status = 0x" << std::hex << status << std::dec << ")" << std::endl;
          exit(-1);
        }
        it->second->event_to_timestamp_seq_.erase(it2);
      }

      if (UniController::IsCollectionEnabled()) {
        // each command or kernel needs two slots: one for start and one for end
        uint64_t *dts = nullptr;
        size_t slice = it->second->num_device_global_timestamps_ / (2 * number_timestamps_per_slice_);
        if (it->second->device_global_timestamps_.size() <= slice) {
          ze_host_mem_alloc_desc_t host_alloc_desc = {ZE_STRUCTURE_TYPE_HOST_MEM_ALLOC_DESC, nullptr, 0};
          auto status = ZE_FUNC(zeMemAllocHost)(it->second->context_, &host_alloc_desc, number_timestamps_per_slice_ * sizeof(uint64_t) * 2, cache_line_size_, (void **)&dts);
          UniMemory::ExitIfOutOfMemory((void *)(dts));
          if (status != ZE_RESULT_SUCCESS) {
            std::cerr << "[ERROR] Failed to allocate host memory for timestamps (status = 0x" << std::hex << status << std::dec << ")" << std::endl;
            exit(-1);
          }
          it->second->device_global_timestamps_.push_back(dts);
        }
        else {
          dts = it->second->device_global_timestamps_.at(slice);
        }
        int idx = it->second->num_device_global_timestamps_ % (2 * number_timestamps_per_slice_);
        auto status = ZE_FUNC(zeCommandListAppendWriteGlobalTimestamp)(*(params->phCommandList), (uint64_t *)&(dts[idx]), nullptr, 0, nullptr);
        if (status != ZE_RESULT_SUCCESS) {
          std::cerr << "[ERROR] Failed to get device global timestamps (status = 0x" << std::hex << status << std::dec << ")" << std::endl;
          exit(-1);
        }

        collector->PrepareToAppendKernelCommand(it->second);

        *instance_data = reinterpret_cast<void *>(&(dts[idx]) + 1);
        it->second->num_device_global_timestamps_ += 2; // start timestamp and end timestamp
      }
      else {
        *instance_data = nullptr;
      }
    }
    collector->command_lists_mutex_.unlock();
  }

  static void OnExitCommandListAppendEventReset(
      ze_command_list_append_event_reset_params_t* params, ze_result_t result, void* global_data,
      void** instance_data, std::vector<uint64_t> *kids) {

    if (result == ZE_RESULT_SUCCESS) {
      ZeCollector* collector = reinterpret_cast<ZeCollector*>(global_data);

      if (!(collector->reset_event_on_device_)) {
        return;
      }

      collector->command_lists_mutex_.lock();
      auto it = collector->command_lists_.find(*(params->phCommandList));
      if ((it != collector->command_lists_.end()) && !(it->second->immediate_)) {
        // TODO: handle immediate command list?
        uint64_t *dts = (*((uint64_t **)instance_data));
        if (dts != nullptr) {
          auto status = ZE_FUNC(zeCommandListAppendWriteGlobalTimestamp)(*(params->phCommandList), (uint64_t *)(dts), nullptr, 0, nullptr);
          if (status != ZE_RESULT_SUCCESS) {
            std::cerr << "[ERROR] Failed to get device global timestamps (status = 0x" << std::hex << status << std::dec << ")" << std::endl;
            exit(-1);
          }
          collector->AppendCommand(EventReset, it->second, kids, dts);
        }
      }
      collector->command_lists_mutex_.unlock();
    }
  }

  static void OnExitCommandListAppendSignalEvent(
      ze_command_list_append_signal_event_params_t* params,
      ze_result_t /* result */, void* global_data, void** /* instance_data */) {
    ZeCollector* collector = reinterpret_cast<ZeCollector*>(global_data);
    if (UniController::IsCollectionEnabled() ||
        collector->IsCommandListGraphCapturing(*(params->phCommandList))) {
      // Track this as a potential fork signal event during graph capture
      std::shared_lock<std::shared_mutex> lock(collector->command_lists_mutex_);
      auto it = collector->command_lists_.find(*(params->phCommandList));
      if (it != collector->command_lists_.end() && it->second->graph_capturing_) {
        // The capture target is read under graphs_mutex_ like everywhere else
        std::lock_guard<std::shared_mutex> graph_lock(graphs_mutex_);
        ZeGraph* graph = it->second->graph_capture_target_;
        if (graph != nullptr) {
          graph->event_to_cmdlist_[*(params->phEvent)] = *(params->phCommandList);
        }
      }
    }
  }

  static void OnEnterCommandListAppendWaitOnEvents(
      ze_command_list_append_wait_on_events_params_t* params,
      void* global_data, void** /* instance_data */) {
    ZeCollector* collector = reinterpret_cast<ZeCollector*>(global_data);
    if (collector->ShouldCaptureAppend(*(params->phCommandList),
                                       *(params->pnumEvents),
                                       *(params->pphEvents))) {
      // Check for fork/join transitions based on wait events
      collector->CheckAndApplyForkTransition(
          *(params->phCommandList),
          *(params->pnumEvents),
          *(params->pphEvents));
    }
  }

  static void OnExitCommandListCreate(
      ze_command_list_create_params_t* params,
      ze_result_t result,
      void* global_data,
      void** /* instance_data */) {
    if (result == ZE_RESULT_SUCCESS) {
      ZeCollector* collector = reinterpret_cast<ZeCollector*>(global_data);

      // dummy engine ordinal and index
      bool in_order = ((*(params->pdesc))->flags & ZE_COMMAND_LIST_FLAG_IN_ORDER) != 0;
      collector->CreateCommandList( **(params->pphCommandList), *(params->phContext), *(params->phDevice), -1, -1, false, in_order);
    }
  }

  static void OnExitCommandListCreateImmediate(
      ze_command_list_create_immediate_params_t* params,
      ze_result_t result,
      void* global_data,
      void** /* instance_data */) {
    if (result == ZE_RESULT_SUCCESS) {
      UNITRACE_ASSERT(**params->pphCommandList != nullptr);
      ZeCollector* collector = reinterpret_cast<ZeCollector*>(global_data);
      ze_device_handle_t* hDevice = params->phDevice;
      if (hDevice == nullptr) {
        return;
      }

      const ze_command_queue_desc_t* clq_desc = *params->paltdesc;
      if (clq_desc == nullptr) {
        return;
      }

      ze_command_list_handle_t*  command_list = *params->pphCommandList;
      if (command_list == nullptr) {
        return;
      }

      bool in_order = ((*(params->paltdesc))->flags & ZE_COMMAND_QUEUE_FLAG_IN_ORDER) != 0;
      collector->CreateCommandList(**(params->pphCommandList), *(params->phContext), *(params->phDevice), clq_desc->ordinal, clq_desc->index, true, in_order);
    }
  }

  static void OnEnterCommandListDestroy(
    ze_command_list_destroy_params_t* params, void* global_data, void** instance_data) {
    auto* collector = reinterpret_cast<ZeCollector*>(global_data);
    // Capture an opaque generation, not a pointer that creation could retire.
    uintptr_t generation = 0;
    auto lifetime = collector->FindCommandListLifetime(*params->phCommandList, &generation);
    *instance_data = lifetime ? reinterpret_cast<void*>(generation) : nullptr;
    if (lifetime) {
      // Exclusive: waits for threads synchronizing on this command list
      // (HostSynchronizeLiveImmediateList) before the native destroy.
      const std::lock_guard<std::shared_mutex> list_lock(lifetime->mutex_);
      lifetime->destroying_ = true;
    }
  }

  static void OnExitCommandListDestroy(
    ze_command_list_destroy_params_t* params,
    ze_result_t result, void* global_data, void** instance_data) {

    ZeCollector* collector = reinterpret_cast<ZeCollector*>(global_data);
    if (result == ZE_RESULT_SUCCESS) {
      UNITRACE_ASSERT(*params->phCommandList != nullptr);
      collector->ProcessCommandsSubmitted(nullptr);
      collector->DestroyCommandList(*params->phCommandList, reinterpret_cast<uintptr_t>(*instance_data));
    } else if (*instance_data != nullptr) {
      // The command list is still alive.
      uintptr_t generation = reinterpret_cast<uintptr_t>(*instance_data);
      auto lifetime = collector->FindCommandListLifetime(*params->phCommandList, &generation);
      if (lifetime) {
        const std::lock_guard<std::shared_mutex> list_lock(lifetime->mutex_);
        lifetime->destroying_ = false;
      }
    }
  }

  static void OnEnterCommandListClose(ze_command_list_close_params_t* params, void* global_data, void** /* instance_data */) {
    ZeCollector* collector = reinterpret_cast<ZeCollector*>(global_data);

    collector->command_lists_mutex_.lock();
    auto it = collector->command_lists_.find(*(params->phCommandList));
    if (it != collector->command_lists_.end()) {
      int num_events = it->second->event_to_timestamp_seq_.size();
      if (num_events) {
        std::vector<ze_event_handle_t> events(num_events);

        int i = 0;
        for (auto it2 = it->second->event_to_timestamp_seq_.begin(); it2 != it->second->event_to_timestamp_seq_.end(); it2++, i++) {
          events[i] = it2->first;
          it->second->index_timestamps_on_commands_completion_[it2->second] = i;
        }

        ze_kernel_timestamp_result_t *ts = nullptr;

        ze_host_mem_alloc_desc_t host_alloc_desc = {ZE_STRUCTURE_TYPE_HOST_MEM_ALLOC_DESC, nullptr, 0};
        auto status = ZE_FUNC(zeMemAllocHost)(it->second->context_, &host_alloc_desc, i * sizeof(ze_kernel_timestamp_result_t), cache_line_size_, (void **)&ts);
        UniMemory::ExitIfOutOfMemory((void *)(ts));
        if (status != ZE_RESULT_SUCCESS) {
          std::cerr << "[ERROR] Failed to allocate host memory for timestamps (status = 0x" << std::hex << status << std::dec << ")" << std::endl;
        }
        it->second->timestamps_on_commands_completion_ = ts;

        if (it->second->in_order_) {
          // WA for driver bug. If command list is in order avoid signaling event
          // in zeCommandListAppendQueryKernelTimestamps.
          status = ZE_FUNC(zeCommandListAppendQueryKernelTimestamps)(*(params->phCommandList), num_events, events.data(), (void *)it->second->timestamps_on_commands_completion_, nullptr, nullptr, num_events, events.data());
          if (status == ZE_RESULT_SUCCESS)
            status = ZE_FUNC(zeCommandListAppendSignalEvent)(*(params->phCommandList), it->second->timestamp_event_to_signal_);
        } else {
          status = ZE_FUNC(zeCommandListAppendQueryKernelTimestamps)(*(params->phCommandList), num_events, events.data(), (void *)it->second->timestamps_on_commands_completion_, nullptr, it->second->timestamp_event_to_signal_, num_events, events.data());
        }

        if (status != ZE_RESULT_SUCCESS){
          std::cerr << "[ERROR] Failed to get kernel timestamps (status = 0x" << std::hex << status << std::dec << ")" << std::endl;
        }
      }
      else {
        // signal event if events were reset earlier
        auto status = ZE_FUNC(zeCommandListAppendSignalEvent)(*(params->phCommandList), it->second->timestamp_event_to_signal_);
        if (status != ZE_RESULT_SUCCESS){
          std::cerr << "[ERROR] Failed to signal command list timestamps event (status = 0x" << std::hex << status << std::dec << ")" << std::endl;
        }
      }

      if (!it->second->event_to_timestamp_seq_.empty()) {
        it->second->event_to_timestamp_seq_.clear();
      }
    }
    collector->command_lists_mutex_.unlock();
  }

  static void OnExitCommandListReset(ze_command_list_reset_params_t* params, ze_result_t result, void* global_data, void** /* instance_data */) {
    if (result == ZE_RESULT_SUCCESS) {
      UNITRACE_ASSERT(*params->phCommandList != nullptr);
      ZeCollector* collector = reinterpret_cast<ZeCollector*>(global_data);
      collector->ProcessCommandsSubmitted(nullptr);
      collector->ResetCommandList(*params->phCommandList);
    }
  }

  // Collection state snapshot passed from the enter to the exit callback of an
  // execution through instance_data, so the exit acts on what the enter did,
  // even if collection was paused or resumed in between.
  static void* SnapshotCollectionState(void** instance_data) {
    *instance_data = UniController::IsCollectionEnabled() ? kExecutionCollected : kExecutionPaused;
    return *instance_data;
  }
  static inline void* const kExecutionCollected = reinterpret_cast<void*>(1);
  static inline void* const kExecutionPaused = reinterpret_cast<void*>(2);

  // Exit of an execution of non-immediate command lists, for both
  // zeCommandQueueExecuteCommandLists and
  // zeCommandListImmediateAppendCommandListsExp.
  void FinishExecuteCommandLists(const ze_command_list_handle_t* cmdlists, uint32_t count,
                                 ze_result_t result, void* enter_state, std::vector<uint64_t>* kids) {
    if (result != ZE_RESULT_SUCCESS) {
      local_device_submissions_.RevertStagedKernelCommandAndMetricQueries();
      RestoreEndOfListEvents(cmdlists, count);
      return;
    }
    if (enter_state == kExecutionCollected && UniController::IsCollectionEnabled()) {
      local_device_submissions_.SubmitStagedKernelCommandAndMetricQueries(event_cache_, kids);
      return;
    }
    // Not collected: paused at enter, or paused after a collected enter. The
    // execution is not tracked, so its events stay signaled.
    local_device_submissions_.RevertStagedKernelCommandAndMetricQueries();
    MarkCommandListsExecutedWhilePaused(cmdlists, count);
  }

  static void OnEnterCommandQueueExecuteCommandLists(
      ze_command_queue_execute_command_lists_params_t* params,
      void* global_data, void** instance_data) {

    ZeCollector* collector = reinterpret_cast<ZeCollector*>(global_data);

    if (SnapshotCollectionState(instance_data) == kExecutionCollected) {
      uint32_t count = *params->pnumCommandLists;
      if (count == 0) {
        return;
      }

      ze_command_list_handle_t* cmdlists = *params->pphCommandLists;
      if (cmdlists == nullptr) {
        return;
      }

      if (local_device_submissions_.IsFinalized()) {
        return;
      }

      ze_command_queue_handle_t queue = *(params->phCommandQueue);
      collector->PrepareToExecuteCommandLists(cmdlists, count, queue, *(params->phFence));
    } else {
      collector->PrepareToExecuteCommandListsWhilePaused(*params->pphCommandLists, *params->pnumCommandLists);
    }
  }

  static void OnExitCommandQueueExecuteCommandLists(
      ze_command_queue_execute_command_lists_params_t* params,
      ze_result_t result, void* global_data, void** instance_data, std::vector<uint64_t> *kids) {
    ZeCollector* collector = reinterpret_cast<ZeCollector*>(global_data);
    collector->FinishExecuteCommandLists(*params->pphCommandLists, *params->pnumCommandLists,
                                         result, *instance_data, kids);
  }

  static void OnExitCommandQueueSynchronize(
    ze_command_queue_synchronize_params_t* /* params */,
    ze_result_t result, void* global_data, void** /* instance_data */, std::vector<uint64_t> *kids) {
    if (result == ZE_RESULT_SUCCESS) {
      ZeCollector* collector = reinterpret_cast<ZeCollector*>(global_data);
      collector->ProcessAllCommandsSubmitted(kids);
    }
  }

  static void OnExitDeviceSynchronize(
    ze_device_synchronize_params_t* /* params */,
    ze_result_t result, void* global_data, void** /* instance_data */, std::vector<uint64_t> *kids) {
    if (result == ZE_RESULT_SUCCESS) {
      ZeCollector* collector = reinterpret_cast<ZeCollector*>(global_data);
      collector->ProcessAllCommandsSubmitted(kids);
    }
  }

  static void OnExitCommandQueueCreate(ze_command_queue_create_params_t* params, ze_result_t /* result */, void* global_data, void** /* instance_data */) {
    ZeCollector* collector = reinterpret_cast<ZeCollector*>(global_data);
    ze_device_handle_t* device = params->phDevice;
    if (device == nullptr) {
      return;
    }
    const ze_command_queue_desc_t* queue_desc = *params->pdesc;
    if (queue_desc == nullptr) {
      return;
    }
    ze_command_queue_handle_t*  command_queue = *params->pphCommandQueue;
    if (command_queue == nullptr) {
      return;
    }

    ZeCommandQueue desc;
    desc.queue_ = *command_queue;
    desc.context_ = *(params->phContext);
    desc.device_ = *device;
    desc.engine_ordinal_ = queue_desc->ordinal;
    desc.engine_index_ = queue_desc->index;;

    collector->command_queues_mutex_.lock();
    collector->command_queues_.erase(*command_queue);
    collector->command_queues_.insert({*command_queue, std::move(desc)});
    collector->command_queues_mutex_.unlock();
  }

  static void OnExitCommandQueueDestroy(ze_command_queue_destroy_params_t* params, ze_result_t result,
    void* global_data, void** /* instance_data */) {
    if (result == ZE_RESULT_SUCCESS) {
      ZeCollector* collector = reinterpret_cast<ZeCollector*>(global_data);
      collector->ProcessAllCommandsSubmitted(nullptr);
      collector->command_queues_mutex_.lock();
      collector->command_queues_.erase(*params->phCommandQueue);
      collector->command_queues_mutex_.unlock();
    }
  }

  static void OnExitModuleCreate(ze_module_create_params_t* params, ze_result_t result, void* global_data, void** /* instance_user_data */) {
    if (result == ZE_RESULT_SUCCESS) {
      ZeCollector* collector = reinterpret_cast<ZeCollector*>(global_data);
      ze_module_handle_t mod = **(params->pphModule);
      ze_device_handle_t device = *(params->phDevice);

      ZeModule m;

      m.device_ = device;
      m.aot_ = (*(params->pdesc))->format;
      // Every module gets an id, stall sampling or not; the binary below is named by it.
      m.id_ = UniModuleId::GetModuleId();

      // For stall sampling, write out the module's native binary now, for disassembly after
      // the run; the module handle is gone by then. It is written rather than kept, so no
      // binary stays resident, and not decoded, since only the reader knows which kernels
      // were sampled. No lock is held across the I/O.
      if (collector->options_.stall_sampling) {
        size_t binary_size = 0;
        if ((ZE_FUNC(zeModuleGetNativeBinary)(mod, &binary_size, nullptr) == ZE_RESULT_SUCCESS) &&
            (binary_size > 0)) {
          std::vector<uint8_t> native_binary(binary_size);
          if (ZE_FUNC(zeModuleGetNativeBinary)(mod, &binary_size, native_binary.data()) ==
              ZE_RESULT_SUCCESS) {
            // A failed write is not recorded: the reader finds no binary, and the
            // module's kernels match no sample.
            WriteOutModuleNativeBinary(collector->logger_factory_, collector->data_dir_name_,
                                       m.id_, native_binary.data(), native_binary.size());
          } else {
            std::cerr << "[WARNING] Unable to get native binary of module " << m.id_
                      << ", its kernels will not be disassembled" << std::endl;
          }
        }
      }

      modules_on_devices_mutex_.lock();
      modules_on_devices_.insert({mod, std::move(m)});
      modules_on_devices_mutex_.unlock();
    }
  }

  static void OnEnterModuleDestroy(ze_module_destroy_params_t* params, void* /* global_data */, void** /* instance_user_data */) {
    ze_module_handle_t mod = *(params->phModule);
    modules_on_devices_mutex_.lock();
    modules_on_devices_.erase(mod);
    modules_on_devices_mutex_.unlock();
  }

  static void OnEnterCommandListImmediateAppendCommandListsExp(
      ze_command_list_immediate_append_command_lists_exp_params_t* params,
      void* global_data, void** instance_data) {

    ZeCollector* collector = reinterpret_cast<ZeCollector*>(global_data);

    if (SnapshotCollectionState(instance_data) == kExecutionCollected) {
      collector->command_lists_mutex_.lock_shared();

      auto it = collector->command_lists_.find(*(params->phCommandListImmediate));
      if (it != collector->command_lists_.end()) {
        collector->PrepareToExecuteCommandListsLocked(*(params->pphCommandLists), *(params->pnumCommandLists),
                                                it->second->device_, it->second->engine_ordinal_, it->second->engine_index_, nullptr);
      }
      collector->command_lists_mutex_.unlock_shared();
    } else {
      collector->PrepareToExecuteCommandListsWhilePaused(*(params->pphCommandLists), *(params->pnumCommandLists));
    }
  }

  static void OnExitCommandListImmediateAppendCommandListsExp(
    ze_command_list_immediate_append_command_lists_exp_params_t* params,
    ze_result_t result,
    void* global_data,
    void** instance_data, std::vector<uint64_t> *kids) {
    ZeCollector* collector = reinterpret_cast<ZeCollector*>(global_data);
    collector->FinishExecuteCommandLists(*(params->pphCommandLists), *(params->pnumCommandLists),
                                         result, *instance_data, kids);
  }

#if !defined(ZEX_STRUCTURE_KERNEL_REGISTER_FILE_SIZE_EXP)

#define ZEX_STRUCTURE_KERNEL_REGISTER_FILE_SIZE_EXP (ze_structure_type_t)0x00030012
typedef struct _zex_kernel_register_file_size_exp_t {
    ze_structure_type_t stype = ZEX_STRUCTURE_KERNEL_REGISTER_FILE_SIZE_EXP; ///< [in] type of this structure
    const void *pNext = nullptr;                                             ///< [in, out][optional] pointer to extension-specific structure
    uint32_t registerFileSize;                                               ///< [out] Register file size used in kernel
} zex_kernel_register_file_size_exp_t;

#endif /* !defined(ZEX_STRUCTURE_KERNEL_REGISTER_FILE_SIZE_EXP) */

  static void OnExitKernelCreate(ze_kernel_create_params_t *params, ze_result_t result, void* global_data, void** /* instance_user_data */) {
    if (result == ZE_RESULT_SUCCESS) {
      ZeCollector* collector = reinterpret_cast<ZeCollector*>(global_data);
      ze_kernel_handle_t kernel = **(params->pphKernel);

      ze_module_handle_t mod = *(params->phModule);
      ze_device_handle_t device = nullptr;
      bool aot = false;
      // Id of the kernel's module; 0 if the module was created before tracing started.
      uint32_t module = 0;
      modules_on_devices_mutex_.lock_shared();
      auto mit = modules_on_devices_.find(mod);
      if (mit != modules_on_devices_.end()) {
        device = mit->second.device_;
        aot = mit->second.aot_;
        module = mit->second.id_;
      }
      modules_on_devices_mutex_.unlock_shared();

      int did = -1;
      if (device != nullptr) {
        devices_mutex_.lock_shared();
        auto dit = devices_->find(device);
        if (dit != devices_->end()) {
          did = dit->second.id_;
        }
        devices_mutex_.unlock_shared();
      }
      kernel_command_properties_mutex_.lock();

      auto it = active_kernel_properties_->find(kernel);
      if (it != active_kernel_properties_->end()) {
        active_kernel_properties_->erase(it);
      }

      ZeKernelCommandProperties desc;

      desc.type_ = KERNEL_COMMAND_TYPE_COMPUTE;
      desc.aot_ = aot;

      ze_result_t status;

      desc.id_ = UniKernelId::GetKernelId();
      desc.kernel_id_ = desc.id_;

      if ((*(params->pdesc) != nullptr) && ((*(params->pdesc))->pKernelName != nullptr)) {
        desc.name_ = std::string((*(params->pdesc))->pKernelName);
      }
      else {
        // try one more time
        size_t kname_size = 0;
        status = ZE_FUNC(zeKernelGetName)(kernel, &kname_size, nullptr);
        if ((status == ZE_RESULT_SUCCESS) && (kname_size > 0)) {
          char* kname = (char*) malloc(kname_size);
          if (kname != nullptr) {
            status = ZE_FUNC(zeKernelGetName)(kernel, &kname_size, kname);
            UNITRACE_ASSERT(status == ZE_RESULT_SUCCESS);
            desc.name_ = std::string(kname, strnlen(kname, kname_size));  // the driver may not terminate it
            free(kname);
          }
          else {
            desc.name_ = "UnknownKernel";
          }
        }
        else {
          desc.name_ = "UnknownKernel";
        }
      }

      desc.device_id_ = did;
      desc.device_ = device;

      ze_kernel_properties_t kprops{};

      zex_kernel_register_file_size_exp_t regsize{ZEX_STRUCTURE_KERNEL_REGISTER_FILE_SIZE_EXP, nullptr, 0};
      kprops.pNext = (void *)&regsize;

      status = ZE_FUNC(zeKernelGetProperties)(kernel, &kprops);
      UNITRACE_ASSERT(status == ZE_RESULT_SUCCESS);
      desc.simd_width_ = kprops.maxSubgroupSize;
      desc.nargs_ = kprops.numKernelArgs;
      desc.nsubgrps_ = kprops.maxNumSubgroups;
      desc.slmsize_ = kprops.localMemSize;
      desc.private_mem_size_ = kprops.privateMemSize;
      desc.spill_mem_size_ = kprops.spillMemSize;
      ZeKernelGroupSize group_size{kprops.requiredGroupSizeX, kprops.requiredGroupSizeY, kprops.requiredGroupSizeZ};
      desc.group_size_ = group_size;
      desc.regsize_ = regsize.registerFileSize;

      // for stall sampling
      uint64_t base_addr = 0;
      if (collector->options_.stall_sampling && (ZexKernelGetBaseAddress != nullptr)) {
        if (ZexKernelGetBaseAddress(kernel, &base_addr) != ZE_RESULT_SUCCESS) {
          // Should we warn here?
          base_addr = 0;
        }
      }

      desc.base_addr_ = base_addr;

      // A kernel created again (a second handle from the same module) keeps the id of its first
      // creation: the stall data has it under that id only, and the metrics link must match.
      if (base_addr != 0) {
        auto stall_id = stall_kernel_ids_->try_emplace({module, base_addr}, desc.kernel_id_);
        desc.kernel_id_ = stall_id.first->second;
      }

      // First, check include_kernels_ to see if the kernel should be included (if any match, skip=false).
      // Then, check exclude_kernels_ to see if the kernel should be excluded (if any match, skip=true).
      desc.skip_ = false;
      if (!collector->include_kernels_.empty() || !collector->exclude_kernels_.empty()) {
        std::string demangled_name = utils::Demangle(desc.name_.c_str());
        if (!collector->include_kernels_.empty()) {
          desc.skip_ = true;
          for (const auto& filter : collector->include_kernels_) {
            if (!filter.empty() && demangled_name.find(filter) != std::string::npos) {
              desc.skip_ = false;
              break;
            }
          }
        }

        if (!collector->exclude_kernels_.empty() && desc.skip_ == false) {
          for (const auto& filter : collector->exclude_kernels_) {
            if (!filter.empty() && demangled_name.find(filter) != std::string::npos) {
              desc.skip_ = true;
              break;
            }
          }
        }
      }

      // For stall sampling, write the kernel's record now: it is final here, so repeated
      // flushes need no special handling. The reader derives the rest from the module
      // binary (ZeMetricProfiler::ReadModuleAndKernelProps). Kernels skipped by
      // --include-kernels/--exclude-kernels get no record, so their samples are attributed
      // to no known kernel. A kernel created repeatedly writes identical records, which
      // the reader merges.
      if (collector->options_.stall_sampling && base_addr != 0 && !desc.skip_) {
        // Not lock-free: concurrent zeKernelCreate calls would splice records. Lazy flush:
        // an abnormal exit loses at most a partial last record, which the reader drops.
        std::shared_ptr<UniLogger> kprops_logger =
            collector->logger_factory_->GetDeviceLogger(LOGGER_TYPE_KPROPS, did, true, false);
        if (kprops_logger) {
          // One line each: quoted mangled name (which has no quote or newline to escape),
          // base address, kernel command id and module id. The pid is in the file name.
          kprops_logger->Log("\"" + desc.name_ + "\"\n" + std::to_string(base_addr) + "\n" +
                             std::to_string(desc.kernel_id_) + "\n" + std::to_string(module) + "\n");
          kprops_logger->Flush();
        } else {
          std::cerr << "[ERROR] Failed to create kernel properties data file, samples of kernel "
                    << desc.name_ << " will not be attributed" << std::endl;
        }
      }

      ZeKernelCommandProperties desc2 = desc;
      active_kernel_properties_->insert({kernel, std::move(desc)});
      kernel_command_properties_->insert({desc2.id_, std::move(desc2)});

      kernel_command_properties_mutex_.unlock();
    }
  }

  static bool SameGroupSize(const ZeKernelGroupSize& a, const ZeKernelGroupSize& b) {
    return (a.x == b.x) && (a.y == b.y) && (a.z == b.z);
  }

  // Record the group size now set on a kernel, by zeKernelSetGroupSize or by the groupSizes
  // argument of zeCommandListAppendLaunchKernelWithArguments (the driver keeps both as kernel
  // state). A new group size gets its own kernel command id, as the kernel name printed for a
  // command (with its group size) is looked up by that id.
  static void UpdateKernelGroupSize(ze_kernel_handle_t kernel, const ZeKernelGroupSize& group_size) {
    kernel_command_properties_mutex_.lock();

    auto it = active_kernel_properties_->find(kernel);
    if ((it != active_kernel_properties_->end()) && !SameGroupSize(it->second.group_size_, group_size)) {
      // new group size
      it->second.group_size_ = group_size;
      auto it2 = kernel_command_properties_->find(it->second.id_);
      if ((it2 != kernel_command_properties_->end()) && SameGroupSize(it2->second.group_size_, group_size)) {
        // group size was used before
        it->second.id_ = it2->second.id_;
      }
      else {
        // first time use the group size
        it->second.id_ = UniKernelId::GetKernelId();
        ZeKernelCommandProperties desc2 = it->second;
        kernel_command_properties_->insert({desc2.id_, std::move(desc2)});
      }
    }

    kernel_command_properties_mutex_.unlock();
  }

  static void OnExitKernelSetGroupSize(ze_kernel_set_group_size_params_t* params, ze_result_t result,
    void* /* global_data */, void** /* instance_data */) {
    if (result == ZE_RESULT_SUCCESS) {
      if (UniController::IsCollectionEnabled()) {
        UpdateKernelGroupSize(*(params->phKernel),
                              ZeKernelGroupSize{*(params->pgroupSizeX), *(params->pgroupSizeY), *(params->pgroupSizeZ)});
      }
    }
  }

  static void OnExitKernelDestroy(ze_kernel_destroy_params_t* params, ze_result_t result, void* /* global_data */, void** /* instance_data */) {
    if (result == ZE_RESULT_SUCCESS) {
      kernel_command_properties_mutex_.lock();
      active_kernel_properties_->erase(*(params->phKernel));
      kernel_command_properties_mutex_.unlock();
    }
  }

  static void OnExitContextDestroy(ze_context_destroy_params_t* params, ze_result_t result, void* global_data, void** /* instance_data */) {
    if (result == ZE_RESULT_SUCCESS) {
      ZeCollector* collector = reinterpret_cast<ZeCollector*>(global_data);
      collector->ProcessAllCommandsSubmitted(nullptr);
      collector->event_cache_.ReleaseContext(*(params->phContext));
    }
  }

  static void OnExitGraphCreateExp(
      ze_graph_create_exp_params_t* params,
      ze_result_t result, void* global_data, void** /* instance_data */) {
    // Graph tracking entry is created lazily in OnBeginGraphCapture.
  }

  static void OnExitGraphDestroyExp(
      ze_graph_destroy_exp_params_t* params,
      ze_result_t result, void* global_data, void** /* instance_data */) {
    if (result != ZE_RESULT_SUCCESS) return;
    ZeCollector* collector = reinterpret_cast<ZeCollector*>(global_data);
    collector->OnGraphDestroy(*(params->phGraph));
  }

  static void OnExitExecutableGraphDestroyExp(
      ze_executable_graph_destroy_exp_params_t* params,
      ze_result_t result, void* global_data, void** /* instance_data */) {
    if (result != ZE_RESULT_SUCCESS) return;
    ZeCollector* collector = reinterpret_cast<ZeCollector*>(global_data);
    collector->OnExecutableGraphDestroy(*(params->phGraph));
  }

  static void OnExitCommandListBeginGraphCaptureExp(
      ze_command_list_begin_graph_capture_exp_params_t* params,
      ze_result_t result, void* global_data, void** /* instance_data */) {
    if (result != ZE_RESULT_SUCCESS) return;
    ZeCollector* collector = reinterpret_cast<ZeCollector*>(global_data);
    collector->OnBeginGraphCaptureNoGraph(*(params->phCommandList));
  }

  static void OnExitCommandListBeginCaptureIntoGraphExp(
      ze_command_list_begin_capture_into_graph_exp_params_t* params,
      ze_result_t result, void* global_data, void** /* instance_data */) {
    if (result != ZE_RESULT_SUCCESS) return;
    ZeCollector* collector = reinterpret_cast<ZeCollector*>(global_data);
    collector->OnBeginGraphCapture(*(params->phCommandList), *(params->phGraph));
  }

  static void OnExitCommandListEndGraphCaptureExp(
      ze_command_list_end_graph_capture_exp_params_t* params,
      ze_result_t result, void* global_data, void** /* instance_data */) {
    if (result != ZE_RESULT_SUCCESS) return;
    ZeCollector* collector = reinterpret_cast<ZeCollector*>(global_data);
    collector->OnEndGraphCapture(*(params->phCommandList), **(params->pphGraph));
  }

  static void OnExitCommandListInstantiateGraphExp(
      ze_command_list_instantiate_graph_exp_params_t* params,
      ze_result_t result, void* global_data, void** /* instance_data */) {
    if (result != ZE_RESULT_SUCCESS) return;
    ZeCollector* collector = reinterpret_cast<ZeCollector*>(global_data);
    collector->OnInstantiateGraph(*(params->phGraph), **(params->pphExecutableGraph));
  }

  // Bodies shared by the Exp and Ext variants of zeCommandListAppendGraph.
  static void StageGraphExecution(void* global_data, ze_command_list_handle_t command_list,
                                  ze_executable_graph_handle_t graph, void** instance_data) {
    ZeCollector* collector = reinterpret_cast<ZeCollector*>(global_data);
    if (SnapshotCollectionState(instance_data) == kExecutionPaused) {
      collector->PrepareGraphExecutionWhilePaused(graph);
      return;
    }
    collector->PrepareGraphExecution(command_list, graph);
  }

  static void SubmitGraphExecution(ze_result_t result, void* global_data,
                                   ze_command_list_handle_t command_list,
                                   ze_executable_graph_handle_t graph,
                                   void* enter_state, std::vector<uint64_t> *kids) {
    ZeCollector* collector = reinterpret_cast<ZeCollector*>(global_data);
    if (result != ZE_RESULT_SUCCESS) {
      local_device_submissions_.RevertStagedKernelCommandAndMetricQueries();
      return;
    }
    if (enter_state != kExecutionCollected || !UniController::IsCollectionEnabled()) {
      // Not collected: paused at enter, or paused after a collected enter.
      // The execution is not tracked, so its events stay signaled.
      local_device_submissions_.RevertStagedKernelCommandAndMetricQueries();
      collector->MarkGraphExecutedWhilePaused(command_list, graph);
      return;
    }
    // kids let the host-side flow callback emit FLOW_H2D to each replayed kernel.
    local_device_submissions_.SubmitStagedKernelCommandAndMetricQueries(collector->event_cache_, kids);
  }

  static void OnEnterCommandListAppendGraphExp(
      ze_command_list_append_graph_exp_params_t* params,
      void* global_data, void** instance_data) {
    StageGraphExecution(global_data, *(params->phCommandList), *(params->phGraph), instance_data);
  }

  static void OnExitCommandListAppendGraphExp(
      ze_command_list_append_graph_exp_params_t* params,
      ze_result_t result, void* global_data, void** instance_data,
      std::vector<uint64_t> *kids) {
    SubmitGraphExecution(result, global_data, *(params->phCommandList), *(params->phGraph),
                         *instance_data, kids);
  }

  // Stable (Ext) graph APIs, which SYCL uses when the driver reports them. They
  // carry the same handles as the Exp ones, so they feed the same bookkeeping.

  static void OnExitCommandListBeginGraphCaptureExt(
      ze_command_list_begin_graph_capture_ext_params_t* params,
      ze_result_t result, void* global_data, void** /* instance_data */) {
    if (result != ZE_RESULT_SUCCESS) return;
    ZeCollector* collector = reinterpret_cast<ZeCollector*>(global_data);
    collector->OnBeginGraphCaptureNoGraph(*(params->phCommandList));
  }

  static void OnExitCommandListBeginCaptureIntoGraphExt(
      ze_command_list_begin_capture_into_graph_ext_params_t* params,
      ze_result_t result, void* global_data, void** /* instance_data */) {
    if (result != ZE_RESULT_SUCCESS) return;
    ZeCollector* collector = reinterpret_cast<ZeCollector*>(global_data);
    collector->OnBeginGraphCapture(*(params->phCommandList), *(params->phGraph));
  }

  static void OnExitCommandListEndGraphCaptureExt(
      ze_command_list_end_graph_capture_ext_params_t* params,
      ze_result_t result, void* global_data, void** /* instance_data */) {
    if (result != ZE_RESULT_SUCCESS) return;
    ZeCollector* collector = reinterpret_cast<ZeCollector*>(global_data);
    collector->OnEndGraphCapture(*(params->phCommandList), **(params->pphGraph));
  }

  static void OnExitGraphInstantiateExt(
      ze_graph_instantiate_ext_params_t* params,
      ze_result_t result, void* global_data, void** /* instance_data */) {
    if (result != ZE_RESULT_SUCCESS) return;
    ZeCollector* collector = reinterpret_cast<ZeCollector*>(global_data);
    collector->OnInstantiateGraph(*(params->phGraph), **(params->pphExecutableGraph));
  }

  static void OnExitGraphDestroyExt(
      ze_graph_destroy_ext_params_t* params,
      ze_result_t result, void* global_data, void** /* instance_data */) {
    if (result != ZE_RESULT_SUCCESS) return;
    ZeCollector* collector = reinterpret_cast<ZeCollector*>(global_data);
    collector->OnGraphDestroy(*(params->phGraph));
  }

  static void OnExitExecutableGraphDestroyExt(
      ze_executable_graph_destroy_ext_params_t* params,
      ze_result_t result, void* global_data, void** /* instance_data */) {
    if (result != ZE_RESULT_SUCCESS) return;
    ZeCollector* collector = reinterpret_cast<ZeCollector*>(global_data);
    collector->OnExecutableGraphDestroy(*(params->phGraph));
  }

  static void OnEnterCommandListAppendGraphExt(
      ze_command_list_append_graph_ext_params_t* params,
      void* global_data, void** instance_data) {
    StageGraphExecution(global_data, *(params->phCommandList), *(params->phGraph), instance_data);
  }

  static void OnExitCommandListAppendGraphExt(
      ze_command_list_append_graph_ext_params_t* params,
      ze_result_t result, void* global_data, void** instance_data,
      std::vector<uint64_t> *kids) {
    SubmitGraphExecution(result, global_data, *(params->phCommandList), *(params->phGraph),
                         *instance_data, kids);
  }

  #include <tracing.gen> // Auto-generated callbacks

  void CollectHostFunctionTimeStats(uint32_t id, uint64_t time) {
    local_device_submissions_.CollectHostFunctionTimeStats(id, time);
  }

  void AggregateDeviceTimeStats() const {
    // do not acquire global_device_time_stats_mutex_. caller does it.
    for (auto it = global_device_time_stats_->begin(); it != global_device_time_stats_->end(); it++) {
      std::string kname;
      if (it->first.tile_ >= 0) {
        kname = "Tile #" + std::to_string(it->first.tile_) + ": " + GetZeKernelCommandName(it->first.kernel_command_id_, it->first.group_count_, it->first.mem_size_, options_.verbose);
      }
      else {
        kname = GetZeKernelCommandName(it->first.kernel_command_id_, it->first.group_count_, it->first.mem_size_, options_.verbose);
      }

      auto it2 = it;
      it2++;

      for (; it2 != global_device_time_stats_->end();) {
        std::string kname2;
        if (it2->first.tile_ >= 0) {
          kname2 = "Tile #" + std::to_string(it2->first.tile_) + ": " + GetZeKernelCommandName(it2->first.kernel_command_id_, it2->first.group_count_, it2->first.mem_size_, options_.verbose);
        }
        else {
          kname2 = GetZeKernelCommandName(it2->first.kernel_command_id_, it2->first.group_count_, it2->first.mem_size_, options_.verbose);
        }

        if (kname2 == kname) {
          it->second.append_time_ += it2->second.append_time_;
          it->second.submit_time_ += it2->second.submit_time_;
          it->second.execute_time_ += it2->second.execute_time_;
          if (it->second.min_time_ > it2->second.min_time_) {
            it->second.min_time_ = it2->second.min_time_;
          }
          if (it->second.max_time_ < it2->second.max_time_) {
            it->second.max_time_ = it2->second.max_time_;
          }
          it->second.call_count_ += it2->second.call_count_;
          it2 = global_device_time_stats_->erase(it2);
        }
        else {
          it2++;
        }
      }
    }
  }

  // The kernel names of a filter given by path: opens file (if not empty and
  // readable) and hands it with filter to ::ParseFilterList(). A file that cannot be
  // opened is ignored, as before, so only filter is used.
  static std::vector<std::string> ParseFilterList(const std::string& file, const std::string& filter) {
    std::ifstream fin;
    if (!file.empty()) {
      fin.open(file);
    }
    return ::ParseFilterList((fin.is_open() && fin.good()) ? &fin : nullptr, filter);
  }

 private: // Data
  LoggerFactory* logger_factory_;
  std::shared_ptr<UniLogger> logger_;
  std::shared_ptr<UniLogger> logger_device_timeline_;
  CollectorOptions options_;
  OnZeKernelFinishCallback kcallback_ = nullptr;
  OnZeFunctionFinishCallback fcallback_ = nullptr;
  bool reset_event_on_device_; // support event reset on device
  // devices whose in-order immediate-list commands are timed with counter-based events; fixed after construction
  std::set<ze_device_handle_t> counter_based_event_devices_;
  ZeEventCache event_cache_;

  zel_tracer_handle_t tracer_ = nullptr;
  bool in_forked_child_ = false;  // set by the atfork child handler

  mutable std::shared_mutex images_mutex_;
  std::map<ze_image_handle_t, size_t> images_;


  mutable std::shared_mutex command_queues_mutex_;
  std::map<ze_command_queue_handle_t, ZeCommandQueue> command_queues_;

  mutable std::shared_mutex command_lists_mutex_;
  std::map<ze_command_list_handle_t, ZeCommandList *> command_lists_;
  uintptr_t command_list_generation_ = 0;
  std::vector<std::unique_ptr<ZeCommandList>> retired_command_lists_;

  std::set<std::pair<ze_context_handle_t, ze_device_handle_t>> metric_activations_;

  ZeMetricQueryPools query_pools_;

  std::vector<ze_context_handle_t> metric_contexts_;
  std::vector<ZeMetricsManager*> metricsManagers_;

  mutable std::shared_mutex events_mutex_;
  std::set<ze_event_pool_handle_t> counter_based_pools_;
  std::set<ze_event_handle_t> counter_based_events_;

  constexpr static size_t kCallsLength = 12;
  constexpr static size_t kTimeLength = 20;

  std::string data_dir_name_;
  std::vector<std::string> include_kernels_;
  std::vector<std::string> exclude_kernels_;

  // Module ids come from UniModuleId (unikernel.h), shared with the OpenCL collector,
  // whose module binaries go to the same directory under the same naming.
};

#endif // PTI_TOOLS_UNITRACE_LEVEL_ZERO_COLLECTOR_H_
