//==============================================================
// Copyright (C) Intel Corporation
//
// SPDX-License-Identifier: MIT
// =============================================================

#include <level_zero/driver_experimental/zex_graph.h>

#include <chrono>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <string>
#include <utility>
#include <vector>

#include "utils/shared_library.h"
#include "utils/ze_utils.h"

// Test configuration constants
constexpr int GRAPH_EXECUTION_COUNT = 3;
constexpr int MIN_CLI_ARGS = 2;  // program name + optional graph exec count
constexpr int DATA_SIZE = 64;    // number of int elements

// Optional modes (after the graph exec count):
//   --in-order   in-order command lists with counter-based fork/join events, as
//                the SYCL Level Zero V2 adapter (PyTorch) creates them
//   --sync-each  host-synchronize after every graph replay and verify its output
//   --rounds N   capture, replay and destroy the graph N times
//   --eager      append the same commands directly for every execution instead
//                of capturing and replaying a graph (needs --in-order)
struct TestOptions {
  bool in_order = false;
  bool sync_each = false;
  bool eager = false;
  int rounds = 1;
};

typedef ze_result_t(ZE_APICALL* pfn_zeEventCounterBasedCreate)(ze_context_handle_t, ze_device_handle_t,
                                                               const ze_event_counter_based_desc_t*,
                                                               ze_event_handle_t*);

// Graph extension function pointer typedefs
typedef ze_result_t(ZE_APICALL* pfn_zeGraphCreateExp)(ze_context_handle_t, ze_graph_handle_t*,
                                                      void*);
typedef ze_result_t(ZE_APICALL* pfn_zeGraphDestroyExp)(ze_graph_handle_t);
typedef ze_result_t(ZE_APICALL* pfn_zeExecutableGraphDestroyExp)(ze_executable_graph_handle_t);
typedef ze_result_t(ZE_APICALL* pfn_zeCommandListBeginCaptureIntoGraphExp)(ze_command_list_handle_t,
                                                                           ze_graph_handle_t,
                                                                           void*);
typedef ze_result_t(ZE_APICALL* pfn_zeCommandListEndGraphCaptureExp)(ze_command_list_handle_t,
                                                                     ze_graph_handle_t*, void*);
typedef ze_result_t(ZE_APICALL* pfn_zeCommandListInstantiateGraphExp)(ze_graph_handle_t,
                                                                      ze_executable_graph_handle_t*,
                                                                      void*);
typedef ze_result_t(ZE_APICALL* pfn_zeCommandListAppendGraphExp)(ze_command_list_handle_t,
                                                                 ze_executable_graph_handle_t,
                                                                 void*, ze_event_handle_t, uint32_t,
                                                                 ze_event_handle_t*);

// Global function pointers for graph extension
static pfn_zeGraphCreateExp p_zeGraphCreateExp = nullptr;
static pfn_zeGraphDestroyExp p_zeGraphDestroyExp = nullptr;
static pfn_zeExecutableGraphDestroyExp p_zeExecutableGraphDestroyExp = nullptr;
static pfn_zeCommandListBeginCaptureIntoGraphExp p_zeCommandListBeginCaptureIntoGraphExp = nullptr;
static pfn_zeCommandListEndGraphCaptureExp p_zeCommandListEndGraphCaptureExp = nullptr;
static pfn_zeCommandListInstantiateGraphExp p_zeCommandListInstantiateGraphExp = nullptr;
static pfn_zeCommandListAppendGraphExp p_zeCommandListAppendGraphExp = nullptr;

#define ZE_CHECK(call)                                                               \
  do {                                                                               \
    ze_result_t _res = (call);                                                       \
    if (_res != ZE_RESULT_SUCCESS) {                                                 \
      std::cerr << "ERROR: " << #call << " failed with error 0x" << std::hex << _res \
                << std::dec << std::endl;                                            \
      return false;                                                                  \
    }                                                                                \
  } while (0)

#define LOAD_GRAPH_EXTENSION_FUNCTION(driver, func_name) \
  ZE_CHECK(zeDriverGetExtensionFunctionAddress(driver, #func_name, (void**)(&p_##func_name)))

// Stable graph API: core entry points exported by the loader, so unlike the Exp
// ones they cannot be resolved with zeDriverGetExtensionFunctionAddress.
typedef ze_result_t(ZE_APICALL* pfn_zeGraphCreateExt)(ze_context_handle_t, const void*,
                                                      ze_graph_handle_t*);
typedef ze_result_t(ZE_APICALL* pfn_zeGraphDestroyExt)(ze_graph_handle_t);
typedef ze_result_t(ZE_APICALL* pfn_zeExecutableGraphDestroyExt)(ze_executable_graph_handle_t);
typedef ze_result_t(ZE_APICALL* pfn_zeCommandListBeginCaptureIntoGraphExt)(ze_command_list_handle_t,
                                                                           ze_graph_handle_t,
                                                                           const void*);
typedef ze_result_t(ZE_APICALL* pfn_zeCommandListEndGraphCaptureExt)(ze_command_list_handle_t,
                                                                     const void*,
                                                                     ze_graph_handle_t*);
typedef ze_result_t(ZE_APICALL* pfn_zeGraphInstantiateExt)(ze_graph_handle_t, const void*,
                                                           ze_executable_graph_handle_t*);
typedef ze_result_t(ZE_APICALL* pfn_zeCommandListAppendGraphExt)(ze_command_list_handle_t,
                                                                 ze_executable_graph_handle_t,
                                                                 const void*, ze_event_handle_t,
                                                                 uint32_t, ze_event_handle_t*);

static pfn_zeGraphCreateExt p_zeGraphCreateExt = nullptr;
static pfn_zeGraphDestroyExt p_zeGraphDestroyExt = nullptr;
static pfn_zeExecutableGraphDestroyExt p_zeExecutableGraphDestroyExt = nullptr;
static pfn_zeCommandListBeginCaptureIntoGraphExt p_zeCommandListBeginCaptureIntoGraphExt = nullptr;
static pfn_zeCommandListEndGraphCaptureExt p_zeCommandListEndGraphCaptureExt = nullptr;
static pfn_zeGraphInstantiateExt p_zeGraphInstantiateExt = nullptr;
static pfn_zeCommandListAppendGraphExt p_zeCommandListAppendGraphExt = nullptr;

#define STABLE_GRAPH_FUNCTION(func_name) \
  { #func_name, reinterpret_cast<void**>(&p_##func_name) }

/// True when the driver reports the stable graph extension, which is what makes
/// SYCL use it in preference to the experimental one.
static bool HasStableGraphExtension(ze_driver_handle_t driver) {
  // Spelled out, not ZE_RECORD_REPLAY_GRAPH_EXT_NAME, to keep building with older headers.
  const char* extension_name = "ZE_extension_record_replay_graph";

  uint32_t count = 0;
  if (zeDriverGetExtensionProperties(driver, &count, nullptr) != ZE_RESULT_SUCCESS) {
    return false;
  }
  std::vector<ze_driver_extension_properties_t> extensions(count);
  if (zeDriverGetExtensionProperties(driver, &count, extensions.data()) != ZE_RESULT_SUCCESS) {
    return false;
  }
  for (const auto& extension : extensions) {
    if (strcmp(extension.name, extension_name) == 0) {
      return true;
    }
  }
  return false;
}

/// Resolves the stable graph API from the Level Zero loader. Returns false when
/// the loader predates it, in which case the caller falls back to Exp.
static bool LoadStableGraphApi() {
  // Kept open for the process: the resolved pointers have to stay valid.
#if defined(_WIN32)
  static SharedLibrary* lib = SharedLibrary::Create("ze_loader.dll");
#else
  static SharedLibrary* lib = SharedLibrary::Create("libze_loader.so.1");
#endif
  if (lib == nullptr) {
    return false;
  }

  const std::pair<const char*, void**> functions[] = {
      STABLE_GRAPH_FUNCTION(zeGraphCreateExt),
      STABLE_GRAPH_FUNCTION(zeGraphDestroyExt),
      STABLE_GRAPH_FUNCTION(zeExecutableGraphDestroyExt),
      STABLE_GRAPH_FUNCTION(zeCommandListBeginCaptureIntoGraphExt),
      STABLE_GRAPH_FUNCTION(zeCommandListEndGraphCaptureExt),
      STABLE_GRAPH_FUNCTION(zeGraphInstantiateExt),
      STABLE_GRAPH_FUNCTION(zeCommandListAppendGraphExt)};

  bool complete = true;
  for (const auto& [name, address] : functions) {
    *address = lib->GetSym<void*>(name);
    complete = complete && (*address != nullptr);
  }

  if (!complete) {
    // Take the Exp path as a whole rather than mixing the two APIs.
    for (const auto& [name, address] : functions) {
      *address = nullptr;
    }
  }
  return complete;
}

/// Resolves zeEventCounterBasedCreate at run time, so the test still links with
/// loaders that predate it. Returns nullptr when unavailable.
static pfn_zeEventCounterBasedCreate LoadEventCounterBasedCreate() {
#if defined(_WIN32)
  static SharedLibrary* lib = SharedLibrary::Create("ze_loader.dll");
#else
  static SharedLibrary* lib = SharedLibrary::Create("libze_loader.so.1");
#endif
  if (lib == nullptr) {
    return nullptr;
  }
  return lib->GetSym<pfn_zeEventCounterBasedCreate>("zeEventCounterBasedCreate");
}

/// Loads graph function pointers, preferring the stable API over Exp.
static bool LoadGraphExtension(ze_driver_handle_t driver) {
  if (HasStableGraphExtension(driver) && LoadStableGraphApi()) {
    std::cout << "Stable graph API loaded successfully" << std::endl;
    return true;
  }

  LOAD_GRAPH_EXTENSION_FUNCTION(driver, zeGraphCreateExp);
  LOAD_GRAPH_EXTENSION_FUNCTION(driver, zeGraphDestroyExp);
  LOAD_GRAPH_EXTENSION_FUNCTION(driver, zeExecutableGraphDestroyExp);
  LOAD_GRAPH_EXTENSION_FUNCTION(driver, zeCommandListBeginCaptureIntoGraphExp);
  LOAD_GRAPH_EXTENSION_FUNCTION(driver, zeCommandListEndGraphCaptureExp);
  LOAD_GRAPH_EXTENSION_FUNCTION(driver, zeCommandListInstantiateGraphExp);
  LOAD_GRAPH_EXTENSION_FUNCTION(driver, zeCommandListAppendGraphExp);

  std::cout << "Graph extension loaded successfully" << std::endl;
  return true;
}

// Dispatch helpers: call whichever variant was loaded.

static ze_result_t GraphCreate(ze_context_handle_t context, ze_graph_handle_t* graph) {
  return (p_zeGraphCreateExt != nullptr) ? p_zeGraphCreateExt(context, nullptr, graph)
                                         : p_zeGraphCreateExp(context, graph, nullptr);
}

static ze_result_t BeginCaptureIntoGraph(ze_command_list_handle_t cmdlist,
                                         ze_graph_handle_t graph) {
  return (p_zeCommandListBeginCaptureIntoGraphExt != nullptr)
             ? p_zeCommandListBeginCaptureIntoGraphExt(cmdlist, graph, nullptr)
             : p_zeCommandListBeginCaptureIntoGraphExp(cmdlist, graph, nullptr);
}

static ze_result_t EndGraphCapture(ze_command_list_handle_t cmdlist, ze_graph_handle_t* graph) {
  return (p_zeCommandListEndGraphCaptureExt != nullptr)
             ? p_zeCommandListEndGraphCaptureExt(cmdlist, nullptr, graph)
             : p_zeCommandListEndGraphCaptureExp(cmdlist, graph, nullptr);
}

static ze_result_t GraphInstantiate(ze_graph_handle_t graph,
                                    ze_executable_graph_handle_t* exec_graph) {
  return (p_zeGraphInstantiateExt != nullptr)
             ? p_zeGraphInstantiateExt(graph, nullptr, exec_graph)
             : p_zeCommandListInstantiateGraphExp(graph, exec_graph, nullptr);
}

static ze_result_t AppendGraph(ze_command_list_handle_t cmdlist,
                               ze_executable_graph_handle_t exec_graph) {
  return (p_zeCommandListAppendGraphExt != nullptr)
             ? p_zeCommandListAppendGraphExt(cmdlist, exec_graph, nullptr, nullptr, 0, nullptr)
             : p_zeCommandListAppendGraphExp(cmdlist, exec_graph, nullptr, nullptr, 0, nullptr);
}

static ze_result_t GraphDestroy(ze_graph_handle_t graph) {
  return (p_zeGraphDestroyExt != nullptr) ? p_zeGraphDestroyExt(graph)
                                          : p_zeGraphDestroyExp(graph);
}

static ze_result_t ExecutableGraphDestroy(ze_executable_graph_handle_t exec_graph) {
  return (p_zeExecutableGraphDestroyExt != nullptr) ? p_zeExecutableGraphDestroyExt(exec_graph)
                                                    : p_zeExecutableGraphDestroyExp(exec_graph);
}

/// Appends the sequential fork/join pattern using 3 command lists.
/// Primary: H2D -> add_one -[fork1]-> wait[join1] -[fork2]-> wait[join2] -> multiply_two -> D2H
/// Fork1:   wait[fork1] -> D2D(dev->staging) -> D2D(staging->dev) -[join1]
/// Fork2:   wait[fork2] -> add_one(dev_buf) -[join2]
/// Both forks join back to primary (no nesting per spec).
/// Result: (i + 1 + 1) * 2 = 2i + 4
static bool AppendForkJoinCommands(
    ze_kernel_handle_t kernel_add_one,
    ze_kernel_handle_t kernel_multiply_two,
    ze_kernel_handle_t kernel_add_one_fork,
    ze_command_list_handle_t primary_cmdlist,
    ze_command_list_handle_t fork1_cmdlist,
    ze_command_list_handle_t fork2_cmdlist,
    void* dev_buf, void* host_input, void* staging_buf, void* host_output,
    size_t buf_size,
    ze_event_handle_t fork_event1, ze_event_handle_t join_event1,
    ze_event_handle_t fork_event2, ze_event_handle_t join_event2,
    uint32_t group_count_x) {
  // PRIMARY: H2D copy
  ZE_CHECK(zeCommandListAppendMemoryCopy(primary_cmdlist, dev_buf, host_input, buf_size,
                                         nullptr, 0, nullptr));

  // PRIMARY: add_one on dev_buf, signal fork_event1 (first fork point)
  ze_group_count_t dim = {group_count_x, 1, 1};
  ZE_CHECK(zeCommandListAppendLaunchKernel(primary_cmdlist, kernel_add_one, &dim,
                                           fork_event1, 0, nullptr));

  // FORK1: wait fork_event1, D2D round-trip (dev->staging->dev), signal join_event1
  ZE_CHECK(zeCommandListAppendMemoryCopy(fork1_cmdlist, staging_buf, dev_buf, buf_size,
                                         nullptr, 1, &fork_event1));
  ZE_CHECK(zeCommandListAppendMemoryCopy(fork1_cmdlist, dev_buf, staging_buf, buf_size,
                                         join_event1, 0, nullptr));

  // PRIMARY: wait join_event1 (join fork1), signal fork_event2 (second fork point)
  ZE_CHECK(zeCommandListAppendWaitOnEvents(primary_cmdlist, 1, &join_event1));
  ZE_CHECK(zeCommandListAppendSignalEvent(primary_cmdlist, fork_event2));

  // FORK2: wait fork_event2, add_one on dev_buf, signal join_event2
  ZE_CHECK(zeCommandListAppendLaunchKernel(fork2_cmdlist, kernel_add_one_fork, &dim,
                                           join_event2, 1, &fork_event2));

  // PRIMARY: wait join_event2 (join fork2), multiply_two, D2H copy
  ZE_CHECK(zeCommandListAppendLaunchKernel(primary_cmdlist, kernel_multiply_two, &dim,
                                           nullptr, 1, &join_event2));
  ZE_CHECK(zeCommandListAppendMemoryCopy(primary_cmdlist, host_output, dev_buf, buf_size,
                                         nullptr, 0, nullptr));
  return true;
}

/// Captures the fork/join pattern of AppendForkJoinCommands into a graph.
static bool CaptureGraphWithForks(
    ze_kernel_handle_t kernel_add_one,
    ze_kernel_handle_t kernel_multiply_two,
    ze_kernel_handle_t kernel_add_one_fork,
    ze_context_handle_t context,
    ze_command_list_handle_t primary_cmdlist,
    ze_command_list_handle_t fork1_cmdlist,
    ze_command_list_handle_t fork2_cmdlist,
    void* dev_buf, void* host_input, void* staging_buf, void* host_output,
    size_t buf_size,
    ze_event_handle_t fork_event1, ze_event_handle_t join_event1,
    ze_event_handle_t fork_event2, ze_event_handle_t join_event2,
    uint32_t group_count_x,
    ze_graph_handle_t& out_graph,
    ze_executable_graph_handle_t& out_exec_graph) {

  ze_graph_handle_t graph = nullptr;
  ZE_CHECK(GraphCreate(context, &graph));

  // Begin capture on primary cmdlist
  ZE_CHECK(BeginCaptureIntoGraph(primary_cmdlist, graph));

  if (!AppendForkJoinCommands(kernel_add_one, kernel_multiply_two, kernel_add_one_fork,
                              primary_cmdlist, fork1_cmdlist, fork2_cmdlist,
                              dev_buf, host_input, staging_buf, host_output, buf_size,
                              fork_event1, join_event1, fork_event2, join_event2,
                              group_count_x)) {
    return false;
  }

  // End capture on primary
  ZE_CHECK(EndGraphCapture(primary_cmdlist, &graph));

  // Instantiate executable graph
  ze_executable_graph_handle_t exec_graph = nullptr;
  ZE_CHECK(GraphInstantiate(graph, &exec_graph));

  out_graph = graph;
  out_exec_graph = exec_graph;
  return true;
}

/// Runs graph with fork/join pattern: 3 command lists (primary + 2 forks)
static bool RunGraphPipeline(ze_kernel_handle_t kernel_add_one,
                              ze_kernel_handle_t kernel_multiply_two,
                              ze_kernel_handle_t kernel_add_one_fork,
                              ze_context_handle_t context,
                              ze_device_handle_t device,
                              int graph_exec_count,
                              const TestOptions& options) {
  const size_t buf_size = DATA_SIZE * sizeof(int);

  // Allocate buffers
  void* host_input = nullptr;
  void* host_output = nullptr;
  void* dev_buf = nullptr;
  void* staging_buf = nullptr;

  ze_host_mem_alloc_desc_t host_desc = {ZE_STRUCTURE_TYPE_HOST_MEM_ALLOC_DESC, nullptr, 0};
  ze_device_mem_alloc_desc_t dev_desc = {ZE_STRUCTURE_TYPE_DEVICE_MEM_ALLOC_DESC, nullptr, 0, 0};

  ZE_CHECK(zeMemAllocHost(context, &host_desc, buf_size, 0, &host_input));
  ZE_CHECK(zeMemAllocHost(context, &host_desc, buf_size, 0, &host_output));
  ZE_CHECK(zeMemAllocDevice(context, &dev_desc, buf_size, 0, device, &dev_buf));
  ZE_CHECK(zeMemAllocDevice(context, &dev_desc, buf_size, 0, device, &staging_buf));

  // Initialize input data: [0, 1, 2, ..., DATA_SIZE-1]
  int* input = static_cast<int*>(host_input);
  for (int i = 0; i < DATA_SIZE; ++i) {
    input[i] = i;
  }
  memset(host_output, 0, buf_size);

  // Set kernel arguments - each kernel instance gets its own buffer binding
  int count = DATA_SIZE;
  ZE_CHECK(zeKernelSetArgumentValue(kernel_add_one, 0, sizeof(void*), &dev_buf));
  ZE_CHECK(zeKernelSetArgumentValue(kernel_add_one, 1, sizeof(int), &count));
  ZE_CHECK(zeKernelSetArgumentValue(kernel_multiply_two, 0, sizeof(void*), &dev_buf));
  ZE_CHECK(zeKernelSetArgumentValue(kernel_multiply_two, 1, sizeof(int), &count));
  // Fork2 kernel operates on dev_buf (sequential fork, runs after fork1 completes)
  ZE_CHECK(zeKernelSetArgumentValue(kernel_add_one_fork, 0, sizeof(void*), &dev_buf));
  ZE_CHECK(zeKernelSetArgumentValue(kernel_add_one_fork, 1, sizeof(int), &count));

  // Create 3 immediate command lists: primary + 2 forks
  ze_command_queue_desc_t cmd_queue_desc = {
      ZE_STRUCTURE_TYPE_COMMAND_QUEUE_DESC, nullptr, 0, 0,
      options.in_order ? static_cast<ze_command_queue_flags_t>(ZE_COMMAND_QUEUE_FLAG_IN_ORDER) : 0,
      ZE_COMMAND_QUEUE_MODE_ASYNCHRONOUS, ZE_COMMAND_QUEUE_PRIORITY_NORMAL};

  ze_command_list_handle_t primary_cmdlist = nullptr;
  ze_command_list_handle_t fork1_cmdlist = nullptr;
  ze_command_list_handle_t fork2_cmdlist = nullptr;

  ZE_CHECK(zeCommandListCreateImmediate(context, device, &cmd_queue_desc, &primary_cmdlist));
  ZE_CHECK(zeCommandListCreateImmediate(context, device, &cmd_queue_desc, &fork1_cmdlist));
  ZE_CHECK(zeCommandListCreateImmediate(context, device, &cmd_queue_desc, &fork2_cmdlist));

  // Create 4 events: fork1, join1, fork2, join2
  constexpr uint32_t EVENT_POOL_SIZE = 4;
  ze_event_pool_handle_t event_pool = nullptr;
  ze_event_handle_t events[EVENT_POOL_SIZE];
  if (options.in_order) {
    // Graph-internal counter-based events. Regular events would stay signaled
    // from the previous execution and could not order the forks of the next.
    auto counter_based_create = LoadEventCounterBasedCreate();
    if (counter_based_create == nullptr) {
      std::cerr << "ERROR: zeEventCounterBasedCreate is not available" << std::endl;
      return false;
    }
    ze_event_counter_based_desc_t cb_desc = {ZE_STRUCTURE_TYPE_EVENT_COUNTER_BASED_DESC, nullptr,
                                             ZE_EVENT_COUNTER_BASED_FLAG_IMMEDIATE |
                                                 ZE_EVENT_COUNTER_BASED_FLAG_NON_IMMEDIATE,
                                             0, 0};
    for (uint32_t i = 0; i < EVENT_POOL_SIZE; ++i) {
      ZE_CHECK(counter_based_create(context, device, &cb_desc, &events[i]));
    }
  } else {
    ze_event_pool_desc_t pool_desc = {ZE_STRUCTURE_TYPE_EVENT_POOL_DESC, nullptr,
                                      ZE_EVENT_POOL_FLAG_HOST_VISIBLE, EVENT_POOL_SIZE};
    ZE_CHECK(zeEventPoolCreate(context, &pool_desc, 1, &device, &event_pool));

    for (uint32_t i = 0; i < EVENT_POOL_SIZE; ++i) {
      ze_event_desc_t evt_desc = {ZE_STRUCTURE_TYPE_EVENT_DESC, nullptr, i,
                                  ZE_EVENT_SCOPE_FLAG_SUBDEVICE, ZE_EVENT_SCOPE_FLAG_SUBDEVICE};
      ZE_CHECK(zeEventCreate(event_pool, &evt_desc, &events[i]));
    }
  }

  ze_event_handle_t fork_event1 = events[0];
  ze_event_handle_t join_event1 = events[1];
  ze_event_handle_t fork_event2 = events[2];
  ze_event_handle_t join_event2 = events[3];

  // Capture graph with fork/join
  ze_graph_handle_t graph = nullptr;
  ze_executable_graph_handle_t exec_graph = nullptr;

  // Use group_size=1 so group_count=DATA_SIZE to ensure all work items execute
  // (some simulators don't support SIMD dispatch within a work group)
  uint32_t group_size_x = 1;
  ZE_CHECK(zeKernelSetGroupSize(kernel_add_one, group_size_x, 1, 1));
  ZE_CHECK(zeKernelSetGroupSize(kernel_multiply_two, group_size_x, 1, 1));
  ZE_CHECK(zeKernelSetGroupSize(kernel_add_one_fork, group_size_x, 1, 1));
  uint32_t group_count_x = DATA_SIZE / group_size_x;
  std::cout << "Kernel group size: " << group_size_x << ", group count: " << group_count_x << std::endl;

  if (options.eager) {
    std::cout << "Eager mode: appending the fork/join commands for every execution" << std::endl;
  } else {
    if (!CaptureGraphWithForks(kernel_add_one, kernel_multiply_two, kernel_add_one_fork,
                               context, primary_cmdlist, fork1_cmdlist, fork2_cmdlist,
                               dev_buf, host_input, staging_buf, host_output, buf_size,
                               fork_event1, join_event1, fork_event2, join_event2,
                               group_count_x, graph, exec_graph)) {
      std::cerr << "ERROR: Failed to capture graph with forks" << std::endl;
      return false;
    }
    std::cout << "Graph captured successfully with sequential forks: Fork1->Primary->Fork2->Primary" << std::endl;
  }

  // Expected after every execution: (i + 2) * 2 = 2i + 4
  // Steps: add_one(i)=i+1, fork1 D2D round-trip (no-op), fork2 add_one=(i+1)+1=i+2,
  //        multiply_two=(i+2)*2=2i+4. Each execution starts with the H2D copy of the input.
  int* output = static_cast<int*>(host_output);
  auto verify = [&]() {
    for (int i = 0; i < DATA_SIZE; ++i) {
      int expected = (i + 2) * 2;
      if (output[i] != expected) {
        std::cerr << "MISMATCH at [" << i << "]: expected=" << expected
                  << " got=" << output[i] << std::endl;
        return false;
      }
    }
    return true;
  };

  // Execute the graph (or, in eager mode, the commands) multiple times
  bool all_correct = true;
  for (int i = 0; i < graph_exec_count; ++i) {
    if (options.eager) {
      if (!AppendForkJoinCommands(kernel_add_one, kernel_multiply_two, kernel_add_one_fork,
                                  primary_cmdlist, fork1_cmdlist, fork2_cmdlist,
                                  dev_buf, host_input, staging_buf, host_output, buf_size,
                                  fork_event1, join_event1, fork_event2, join_event2,
                                  group_count_x)) {
        return false;
      }
    } else {
      ZE_CHECK(AppendGraph(primary_cmdlist, exec_graph));
    }
    if (options.sync_each) {
      ZE_CHECK(zeCommandListHostSynchronize(primary_cmdlist, UINT64_MAX));
      if (!verify()) {
        all_correct = false;
      }
      memset(host_output, 0, buf_size);
    }
  }

  // Synchronize
  ZE_CHECK(zeCommandListHostSynchronize(primary_cmdlist, UINT64_MAX));

  // Verify results for single iteration
  if (options.sync_each) {
    std::cout << "Result verification (every execution): " << (all_correct ? "PASSED" : "FAILED")
              << std::endl;
  } else if (graph_exec_count == 1) {
    // Debug: print first 8 values
    std::cout << "Output[0..7]: ";
    for (int i = 0; i < 8 && i < DATA_SIZE; ++i) {
      std::cout << output[i] << " ";
    }
    std::cout << std::endl;

    all_correct = verify();
    std::cout << "Result verification: " << (all_correct ? "PASSED" : "FAILED") << std::endl;
  } else {
    std::cout << "Result verification: skipped (multi-iteration)" << std::endl;
  }

  // Cleanup
  if (exec_graph != nullptr) {
    ExecutableGraphDestroy(exec_graph);
  }
  if (graph != nullptr) {
    GraphDestroy(graph);
  }

  for (uint32_t i = 0; i < EVENT_POOL_SIZE; ++i) {
    zeEventDestroy(events[i]);
  }
  if (event_pool != nullptr) {
    zeEventPoolDestroy(event_pool);
  }

  zeCommandListDestroy(fork2_cmdlist);
  zeCommandListDestroy(fork1_cmdlist);
  zeCommandListDestroy(primary_cmdlist);

  zeMemFree(context, staging_buf);
  zeMemFree(context, dev_buf);
  zeMemFree(context, host_output);
  zeMemFree(context, host_input);

  // In --sync-each mode every execution is verified; a mismatch fails the test.
  return !options.sync_each || all_correct;
}


/// Initializes Level Zero resources, loads kernels, and runs the graph pipeline.
static bool RunGraphTest(ze_device_handle_t device, ze_driver_handle_t driver,
                          int graph_exec_count, const TestOptions& options) {
  const std::string kernel_module = "graph_kernels.spv";
  std::string kernel_path = utils::GetExecutablePath();
  if (!kernel_path.empty() && kernel_path.back() != '/') {
    kernel_path += '/';
  }
  kernel_path += kernel_module;

  std::vector<uint8_t> binary = utils::LoadBinaryFile(kernel_path);
  if (binary.empty()) {
    std::cerr << "ERROR: Unable to load kernel module: " << kernel_path << std::endl;
    return false;
  }

  ze_context_handle_t context = utils::ze::GetContext(driver);
  if (context == nullptr) {
    std::cerr << "ERROR: Failed to get Level Zero context" << std::endl;
    return false;
  }

  // Create module from SPIR-V binary
  ze_module_desc_t module_desc = {ZE_STRUCTURE_TYPE_MODULE_DESC,
                                  nullptr,
                                  ZE_MODULE_FORMAT_IL_SPIRV,
                                  static_cast<uint32_t>(binary.size()),
                                  binary.data(),
                                  nullptr,
                                  nullptr};
  ze_module_handle_t module = nullptr;
  ZE_CHECK(zeModuleCreate(context, device, &module_desc, &module, nullptr));

  // Create add_one kernel (used on primary cmdlist)
  ze_kernel_desc_t kernel_desc_add = {ZE_STRUCTURE_TYPE_KERNEL_DESC, nullptr, 0, "add_one"};
  ze_kernel_handle_t kernel_add_one = nullptr;
  ZE_CHECK(zeKernelCreate(module, &kernel_desc_add, &kernel_add_one));

  // Create multiply_two kernel (used on primary cmdlist)
  ze_kernel_desc_t kernel_desc_mul = {ZE_STRUCTURE_TYPE_KERNEL_DESC, nullptr, 0, "multiply_two"};
  ze_kernel_handle_t kernel_multiply_two = nullptr;
  ZE_CHECK(zeKernelCreate(module, &kernel_desc_mul, &kernel_multiply_two));

  // Create separate add_one kernel instance for fork2 cmdlist
  // (separate handle avoids any kernel state sharing across cmdlists)
  ze_kernel_handle_t kernel_add_one_fork = nullptr;
  ZE_CHECK(zeKernelCreate(module, &kernel_desc_add, &kernel_add_one_fork));

  // Enable data collection
  utils::SetEnv("PTI_ENABLE_COLLECTION", "1");

  // Each round captures a new graph, so the tool's per-graph timing events are
  // released on destroy and reused by the next round.
  for (int round = 0; round < options.rounds; ++round) {
    if (!RunGraphPipeline(kernel_add_one, kernel_multiply_two, kernel_add_one_fork,
                          context, device, graph_exec_count, options)) {
      std::cerr << "ERROR: Graph pipeline failed" << std::endl;
      return false;
    }
  }

  // Disable data collection
  utils::SetEnv("PTI_ENABLE_COLLECTION", "");

  // Cleanup
  zeKernelDestroy(kernel_add_one_fork);
  zeKernelDestroy(kernel_multiply_two);
  zeKernelDestroy(kernel_add_one);
  zeModuleDestroy(module);
  zeContextDestroy(context);

  return true;
}

int main(int argc, char* argv[]) {
  if (zeInit(ZE_INIT_FLAG_GPU_ONLY) != ZE_RESULT_SUCCESS) {
    std::cerr << "ERROR: Failed to initialize Level Zero" << std::endl;
    return 1;
  }

  ze_device_handle_t device = utils::ze::GetGpuDevice();
  ze_driver_handle_t driver = utils::ze::GetGpuDriver();
  if (device == nullptr || driver == nullptr) {
    std::cerr << "ERROR: Unable to find GPU device" << std::endl;
    return 1;
  }

  int graph_exec_count = GRAPH_EXECUTION_COUNT;
  if (argc >= MIN_CLI_ARGS) {
    try {
      graph_exec_count = std::stoi(argv[1]);
      if (graph_exec_count <= 0) {
        std::cerr << "ERROR: Count must be positive" << std::endl;
        return 1;
      }
    } catch (const std::exception& e) {
      std::cerr << "ERROR: Invalid count: " << argv[1] << std::endl;
      return 1;
    }
  }

  TestOptions options;
  for (int i = MIN_CLI_ARGS; i < argc; ++i) {
    std::string arg = argv[i];
    if (arg == "--in-order") {
      options.in_order = true;
    } else if (arg == "--sync-each") {
      options.sync_each = true;
    } else if (arg == "--eager") {
      options.eager = true;
    } else if (arg == "--rounds" && i + 1 < argc) {
      try {
        options.rounds = std::stoi(argv[++i]);
      } catch (const std::exception& e) {
        options.rounds = 0;
      }
      if (options.rounds <= 0) {
        std::cerr << "ERROR: Invalid rounds: " << argv[i] << std::endl;
        return 1;
      }
    } else {
      std::cerr << "ERROR: Unknown option: " << arg << std::endl;
      return 1;
    }
  }
  if (options.eager && !options.in_order) {
    // Regular fork/join events stay signaled from the previous execution.
    std::cerr << "ERROR: --eager needs --in-order" << std::endl;
    return 1;
  }

  if (!options.eager && !LoadGraphExtension(driver)) {
    // Exit status 77: the test harness reports the test as skipped on this platform.
    std::cout << "Graph extension not available on this driver" << std::endl;
    return 77;
  }

  std::cout << "Level Zero Graph API Test (Sequential Fork/Join Pattern)" << std::endl;
  std::cout << "Target device: " << utils::ze::GetDeviceName(device) << std::endl;

  // Counter-based events inside graphs are reliable only with Level Zero 1.17
  // drivers (graph capture, GRAPH_EXTERNAL); older ones can lose the device.
  // The loader must also export zeEventCounterBasedCreate (resolved at run time).
  if (options.in_order) {
    ze_api_version_t api_version;
    if (zeDriverGetApiVersion(driver, &api_version) != ZE_RESULT_SUCCESS ||
        static_cast<uint32_t>(api_version) < static_cast<uint32_t>(ZE_MAKE_VERSION(1, 17))) {
      // Exit status 77: the test harness reports the test as skipped on this platform.
      std::cout << "In-order graph mode needs a Level Zero 1.17 driver" << std::endl;
      return 77;
    }
    if (LoadEventCounterBasedCreate() == nullptr) {
      // Exit status 77: the test harness reports the test as skipped on this platform.
      std::cout << "In-order graph mode needs zeEventCounterBasedCreate in the Level Zero loader" << std::endl;
      return 77;
    }
  }
  std::cout << "Graph executions: " << graph_exec_count << std::endl;
  std::cout << "Data size: " << DATA_SIZE << " elements" << std::endl;
  std::cout << "Pattern: Primary -> Fork1 -> Primary -> Fork2 -> Primary (sequential, both join to primary)" << std::endl;
  if (options.in_order || options.sync_each || options.rounds > 1) {
    std::cout << "Command lists: " << (options.in_order ? "in-order" : "out-of-order")
              << ", fork/join events: " << (options.in_order ? "counter-based" : "regular")
              << ", sync each execution: " << (options.sync_each ? "yes" : "no")
              << ", eager: " << (options.eager ? "yes" : "no")
              << ", rounds: " << options.rounds << std::endl;
  }

  auto start = std::chrono::steady_clock::now();
  bool success = RunGraphTest(device, driver, graph_exec_count, options);
  auto end = std::chrono::steady_clock::now();
  if (!success) {
    std::cerr << "ERROR: Graph test failed" << std::endl;
    return 1;
  }
  std::chrono::duration<float> elapsed = end - start;
  std::cout << "\nTotal execution time: " << elapsed.count() << " seconds" << std::endl;

  return 0;
}
