//==============================================================
// Copyright (C) Intel Corporation
//
// SPDX-License-Identifier: MIT
// =============================================================

#ifndef PTI_TOOLS_UNITRACE_XPTI_COLLECTOR_H_
#define PTI_TOOLS_UNITRACE_XPTI_COLLECTOR_H_

#include "unicontrol.h"
#include "unievent.h"
#include "utils/utils.h"
#include "xpti/xpti_trace_framework.h"

#if defined(_WIN32)
#include <windows.h>
#else
#include <dlfcn.h>
#endif

#include <chrono>
#include <cstdio>
#include <iostream>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>

// The dispatcher entry points this collector calls, resolved at run time from
// the dispatcher that loaded us (XPTI_SUBSCRIBERS) instead of linking
// libxptifw: its SONAME changed between oneAPI releases (libxptifw.so ->
// libxptifw.so.1 in 2026.2), and a link-time NEEDED on it tied the collector
// to one release.
struct XptiFramework {
  decltype(&xptiRegisterStream) RegisterStream = nullptr;
  decltype(&xptiRegisterCallback) RegisterCallback = nullptr;

  bool Loaded() const { return RegisterStream && RegisterCallback; }

  static const XptiFramework& Get() {
    static const XptiFramework fw = Resolve();
    return fw;
  }

 private:
  // Handle of the already-loaded dispatcher, without loading anything new.
  // XPTI_FRAMEWORK_DISPATCHER is the name the SYCL runtime loaded it under;
  // the default names cover a process that was set up without it.
  static void* DispatcherHandle() {
    std::string env = utils::GetEnv("XPTI_FRAMEWORK_DISPATCHER");
#if defined(_WIN32)
    const char* names[] = {env.c_str(), "xptifw.dll"};
    for (const char* name : names) {
      if (name[0] == '\0') continue;
      HMODULE h = GetModuleHandleA(name);
      if (h) return reinterpret_cast<void*>(h);
    }
#else
    const char* names[] = {env.c_str(), "libxptifw.so.1", "libxptifw.so"};
    for (const char* name : names) {
      if (name[0] == '\0') continue;
      void* h = dlopen(name, RTLD_LAZY | RTLD_NOLOAD);
      if (h) return h;
    }
#endif
    return nullptr;
  }

  template <typename F>
  static F Sym(void* handle, const char* name) {
#if defined(_WIN32)
    FARPROC p = GetProcAddress(reinterpret_cast<HMODULE>(handle), name);
    return reinterpret_cast<F>(p);
#else
    return reinterpret_cast<F>(dlsym(handle, name));
#endif
  }

  static XptiFramework Resolve() {
    XptiFramework fw;
    void* h = DispatcherHandle();
    if (!h) {
      std::cerr << "[WARNING] XPTI dispatcher is not loaded; SYCL runtime tracing is disabled" << std::endl;
      return fw;
    }
    fw.RegisterStream = Sym<decltype(fw.RegisterStream)>(h, "xptiRegisterStream");
    fw.RegisterCallback = Sym<decltype(fw.RegisterCallback)>(h, "xptiRegisterCallback");
#if !defined(_WIN32)
    dlclose(h);  // drops only the reference RTLD_NOLOAD took; the dispatcher stays loaded
#endif
    if (!fw.Loaded()) {
      std::cerr << "[WARNING] XPTI dispatcher does not export the expected entry points; SYCL runtime tracing is disabled" << std::endl;
    }
    return fw;
  }
};

XPTI_CALLBACK_API void xptiTraceFinish(const char* stream_name);
XPTI_CALLBACK_API void tpCallback(uint16_t TraceType,
    xpti::trace_event_data_t* Parent,
    xpti::trace_event_data_t* Event,
    uint64_t Instance, const void* UserData);
XPTI_CALLBACK_API void xptiTraceInit(unsigned int major_version,
    unsigned int minor_version,
    const char* version_str,
    const char* stream_name);

typedef void (*OnXptiLoggingCallback)(EVENT_TYPE etype, const char *name, uint64_t start_ts, uint64_t end_ts);

class XptiCollector {
 public: // Interface

  static XptiCollector *Create(OnXptiLoggingCallback xcallback = nullptr) {
    XptiCollector* collector = new XptiCollector(xcallback);

    if (collector == nullptr) {
      std::cerr << "[WARNING] Unable to create XPTI tracer" << std::endl;
    }

    return collector;
  }

  XptiCollector(const XptiCollector& that) = delete;

  XptiCollector& operator=(const XptiCollector& that) = delete;

  ~XptiCollector() {
  }

  void Log(EVENT_TYPE etype, const char *name, uint64_t start_ts, uint64_t end_ts) {
    if (!UniController::IsCollectionEnabled()) {
      return;
    }
    if (xcallback_) {
      xcallback_(etype, name, start_ts, end_ts);
    }
  }
 private: // Implementation

  XptiCollector(OnXptiLoggingCallback xcallback) : xcallback_(xcallback) {
  }

 private: // Data
  OnXptiLoggingCallback xcallback_ = nullptr;
};

static XptiCollector *xpti_collector = nullptr;

XPTI_CALLBACK_API void tpCallback(uint16_t trace_type, xpti::trace_event_data_t *parent, xpti::trace_event_data_t *event, uint64_t instance, const void *user_data);

void xptiTraceInit(unsigned int /* major_version */, unsigned int /* minor_version */, const char * /* version_str */, const char *stream_name) {
  // SYCL runtime and Unified Runtime (UR) tracing are decoupled and controlled
  // by separate options. The SYCL runtime streams ("sycl", "sycl.pi",
  // "sycl.experimental.*") are registered only when SYCL runtime logging is
  // enabled; the Unified Runtime stream ("ur.call") only when UR logging is
  // enabled. UR is the implementation layer beneath the SYCL runtime.
  static const bool syclrt_logging =
      (utils::GetEnv("UNITRACE_ChromeSyclRuntimeLogging") == "1");
  static const bool ur_logging =
      (utils::GetEnv("UNITRACE_ChromeUrLogging") == "1");

  std::string stream(stream_name);
  bool is_syclrt_stream =
      (stream == "sycl") ||
      (stream == "sycl.pi") ||
      //(stream == "sycl.pi.debug") ||
      (stream == "sycl.experimental.buffer") ||
      (stream == "sycl.experimental.mem_alloc");
  bool is_ur_stream = (stream == "ur.call");

  if ((is_syclrt_stream && syclrt_logging) || (is_ur_stream && ur_logging)) {
    const XptiFramework& fw = XptiFramework::Get();
    if (!fw.Loaded()) {
      return;
    }
    uint8_t stream = fw.RegisterStream(stream_name);
    fw.RegisterCallback(stream, (uint16_t)xpti::trace_point_type_t::function_begin, tpCallback);
    fw.RegisterCallback(stream, (uint16_t)xpti::trace_point_type_t::function_end, tpCallback);
    fw.RegisterCallback(stream, (uint16_t)xpti::trace_point_type_t::function_with_args_begin, tpCallback);
    fw.RegisterCallback(stream, (uint16_t)xpti::trace_point_type_t::function_with_args_end, tpCallback);
    fw.RegisterCallback(stream, (uint16_t)xpti::trace_point_type_t::task_begin, tpCallback);
    fw.RegisterCallback(stream, (uint16_t)xpti::trace_point_type_t::task_end, tpCallback);
    fw.RegisterCallback(stream, (uint16_t)xpti::trace_point_type_t::wait_begin, tpCallback);
    fw.RegisterCallback(stream, (uint16_t)xpti::trace_point_type_t::wait_end, tpCallback);
    fw.RegisterCallback(stream, (uint16_t)xpti::trace_point_type_t::barrier_begin, tpCallback);
    fw.RegisterCallback(stream, (uint16_t)xpti::trace_point_type_t::barrier_end, tpCallback);

    fw.RegisterCallback(stream, (uint16_t)xpti::trace_point_type_t::graph_create, tpCallback);
    fw.RegisterCallback(stream, (uint16_t)xpti::trace_point_type_t::node_create, tpCallback);
    fw.RegisterCallback(stream, (uint16_t)xpti::trace_point_type_t::edge_create, tpCallback);

    fw.RegisterCallback(stream, (uint16_t)xpti::trace_point_type_t::region_begin, tpCallback);
    fw.RegisterCallback(stream, (uint16_t)xpti::trace_point_type_t::region_end, tpCallback);
    fw.RegisterCallback(stream, (uint16_t)xpti::trace_point_type_t::lock_begin, tpCallback);
    fw.RegisterCallback(stream, (uint16_t)xpti::trace_point_type_t::lock_end, tpCallback);
    fw.RegisterCallback(stream, (uint16_t)xpti::trace_point_type_t::transfer_begin, tpCallback);
    fw.RegisterCallback(stream, (uint16_t)xpti::trace_point_type_t::transfer_end, tpCallback);
    fw.RegisterCallback(stream, (uint16_t)xpti::trace_point_type_t::thread_begin, tpCallback);
    fw.RegisterCallback(stream, (uint16_t)xpti::trace_point_type_t::thread_end, tpCallback);
    fw.RegisterCallback(stream, (uint16_t)xpti::trace_point_type_t::signal, tpCallback);

    fw.RegisterCallback(stream, (uint16_t)xpti::trace_point_type_t::mem_alloc_begin, tpCallback);
    fw.RegisterCallback(stream, (uint16_t)xpti::trace_point_type_t::mem_alloc_end, tpCallback);
    fw.RegisterCallback(stream, (uint16_t)xpti::trace_point_type_t::mem_release_begin, tpCallback);
    fw.RegisterCallback(stream, (uint16_t)xpti::trace_point_type_t::mem_release_end, tpCallback);

  } else {
    // handle other streams;
  }
}

std::string truncate(std::string Name) {
  size_t Pos = Name.find_last_of(":");
  if (Pos != std::string::npos) {
    return Name.substr(Pos + 1);
  } else {
    return Name;
  }
}

void xptiTraceFinish(const char* /* stream_name */)
{
  // We do nothing here
}

enum XPTI_EVENT {
  XPTI_EVENT_FUNC,
  XPTI_EVENT_FUNC_WITH_ARGS,
  XPTI_EVENT_TASK,
  XPTI_EVENT_WAIT,
  XPTI_EVENT_BARRIER,
  XPTI_EVENT_MEM_ALLOC,
  XPTI_EVENT_MEM_RELEASE,
  XPTI_EVENT_REGION,
  XPTI_EVENT_LOCK,
  XPTI_EVENT_THREAD,
  XPTI_EVENT_TRANSFER,
  XPTI_EVENT_LAST
};

constexpr static int max_xpti_trace_nesting_level = 8;  // 8 layers should be sufficient for SYCL and runtime
static thread_local uint64_t xpti_event_start_ts[XPTI_EVENT_LAST][max_xpti_trace_nesting_level];
static thread_local int xpti_tracing_level = 0;

void tpCallback(uint16_t TraceType, xpti::trace_event_data_t * /* Parent */, xpti::trace_event_data_t * /* Event */, uint64_t /* Instance */, const void *UserData) {
  if (xpti_collector) {
    switch (TraceType) {
      case (uint16_t)xpti::trace_point_type_t::function_begin:
        xpti_event_start_ts[XPTI_EVENT_FUNC][xpti_tracing_level] = UniTimer::GetHostTimestamp();
        xpti_tracing_level++;
        break;
      case (uint16_t)xpti::trace_point_type_t::function_end:
        {
          uint64_t ts = UniTimer::GetHostTimestamp();
          const char *name = nullptr;
          if (UserData) {
            name = (const char *)UserData;
          }
          xpti_tracing_level--;
          xpti_collector->Log(EVENT_COMPLETE, (name ? name : "unknwon"), xpti_event_start_ts[XPTI_EVENT_FUNC][xpti_tracing_level], ts);
        }
        break;
      case (uint16_t)xpti::trace_point_type_t::function_with_args_begin:
        xpti_event_start_ts[XPTI_EVENT_FUNC_WITH_ARGS][xpti_tracing_level] = UniTimer::GetHostTimestamp();
        xpti_tracing_level++;
        break;
      case (uint16_t)xpti::trace_point_type_t::function_with_args_end:
        {
          uint64_t ts = UniTimer::GetHostTimestamp();
          const char *name = nullptr;
          if (UserData) {
            xpti::function_with_args_t *args = (xpti::function_with_args_t *)UserData;
            name = args->function_name;
          }
          xpti_tracing_level--;
          xpti_collector->Log(EVENT_COMPLETE, name ? name : "unknwon", xpti_event_start_ts[XPTI_EVENT_FUNC_WITH_ARGS][xpti_tracing_level], ts);
        }
        break;
      case (uint16_t)xpti::trace_point_type_t::task_begin:
        xpti_event_start_ts[XPTI_EVENT_TASK][xpti_tracing_level] = UniTimer::GetHostTimestamp();
        xpti_tracing_level++;
        break;
      case (uint16_t)xpti::trace_point_type_t::task_end:
        {
#if 0
          // TODO: get kernel information. name is always nullptr in current implementation
          const char *name = nullptr;
          xpti::metadata_t *Metadata = xptiQueryMetadata(Event);
          for (auto &item : *Metadata) {
            const char *key = xptiLookupString(item.first);
            if (!strcmp(key, "kernel_name") || !strcmp(key, "memory_object")) {
              name = xptiLookupString(item.second);
            }
          }
#endif /* 0 */
          uint64_t ts = UniTimer::GetHostTimestamp();
          xpti_tracing_level--;
          xpti_collector->Log(EVENT_COMPLETE, "submit", xpti_event_start_ts[XPTI_EVENT_TASK][xpti_tracing_level], ts);
        }
        break;
      case (uint16_t)xpti::trace_point_type_t::wait_begin:
        xpti_event_start_ts[XPTI_EVENT_WAIT][xpti_tracing_level] = UniTimer::GetHostTimestamp();
        xpti_tracing_level++;
        break;
      case (uint16_t)xpti::trace_point_type_t::wait_end:
        {
          uint64_t ts = UniTimer::GetHostTimestamp();
          const char *name = nullptr;
          if (UserData) {
            name = (const char *)UserData;
          }
          xpti_tracing_level--;
          xpti_collector->Log(EVENT_COMPLETE, (name ? name : "unknown"), xpti_event_start_ts[XPTI_EVENT_WAIT][xpti_tracing_level], ts);
        }
        break;
      case (uint16_t)xpti::trace_point_type_t::barrier_begin:
        xpti_event_start_ts[XPTI_EVENT_WAIT][xpti_tracing_level] = UniTimer::GetHostTimestamp();
        xpti_tracing_level++;
        break;
      case (uint16_t)xpti::trace_point_type_t::barrier_end:
        {
          uint64_t ts = UniTimer::GetHostTimestamp();
          const char *name = nullptr;
          if (UserData) {
            name = (const char *)UserData;
          }
          xpti_tracing_level--;
          xpti_collector->Log(EVENT_COMPLETE, (name ? name : "unknown"), xpti_event_start_ts[XPTI_EVENT_BARRIER][xpti_tracing_level], ts);
        }
        break;
      case (uint16_t)xpti::trace_point_type_t::graph_create:
        {
          uint64_t ts = UniTimer::GetHostTimestamp();
          xpti_collector->Log(EVENT_MARK, "graph_create", ts, 0 /* not used */);
        }
        break;
      case (uint16_t)xpti::trace_point_type_t::node_create:
        {
#if 0
          // TODO: get kernel information. name is always nullptr in current implementation
          const char *name = nullptr;
          xpti::metadata_t *Metadata = xptiQueryMetadata(Event);
          for (auto &item : *Metadata) {
            const char *key = xptiLookupString(item.first);
            if (!strcmp(key, "kernel_name") || !strcmp(key, "memory_object")) {
              name = xptiLookupString(item.second);
            }
          }
#endif /* 0 */

          uint64_t ts = UniTimer::GetHostTimestamp();
          xpti_collector->Log(EVENT_MARK, "node_create", ts, 0);
        }
        break;
      case (uint16_t)xpti::trace_point_type_t::edge_create:
        {
          uint64_t ts = UniTimer::GetHostTimestamp();
          xpti_collector->Log(EVENT_MARK, "edge_create", ts, 0);
        }
        break;
      case (uint16_t)xpti::trace_point_type_t::mem_alloc_begin:
        xpti_event_start_ts[XPTI_EVENT_MEM_ALLOC][xpti_tracing_level] = UniTimer::GetHostTimestamp();
        xpti_tracing_level++;
        break;
      case (uint16_t)xpti::trace_point_type_t::mem_alloc_end:
        {
          uint64_t ts = UniTimer::GetHostTimestamp();
          xpti_tracing_level--;
          xpti_collector->Log(EVENT_COMPLETE, "mem_alloc", xpti_event_start_ts[XPTI_EVENT_MEM_ALLOC][xpti_tracing_level], ts);
        }
        break;
      case (uint16_t)xpti::trace_point_type_t::mem_release_begin:
        xpti_event_start_ts[XPTI_EVENT_MEM_RELEASE][xpti_tracing_level] = UniTimer::GetHostTimestamp();
        xpti_tracing_level++;
        break;
      case (uint16_t)xpti::trace_point_type_t::mem_release_end:
        {
          uint64_t ts = UniTimer::GetHostTimestamp();
          xpti_tracing_level--;
          xpti_collector->Log(EVENT_COMPLETE, "mem_release", xpti_event_start_ts[XPTI_EVENT_MEM_RELEASE][xpti_tracing_level], ts);
        }
        break;

      case (uint16_t)xpti::trace_point_type_t::region_begin:
      case (uint16_t)xpti::trace_point_type_t::region_end:
      case (uint16_t)xpti::trace_point_type_t::lock_begin:
      case (uint16_t)xpti::trace_point_type_t::lock_end:
      case (uint16_t)xpti::trace_point_type_t::transfer_begin:
      case (uint16_t)xpti::trace_point_type_t::transfer_end:
      case (uint16_t)xpti::trace_point_type_t::thread_begin:
      case (uint16_t)xpti::trace_point_type_t::thread_end:
      case (uint16_t)xpti::trace_point_type_t::signal:
        break;

      default:
        break;
    }
  }
}

#endif // PTI_TOOLS_UNITRACE_XPTI_COLLECTOR_H_
