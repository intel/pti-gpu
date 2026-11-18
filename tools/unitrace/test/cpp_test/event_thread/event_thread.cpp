//==============================================================
// Copyright (C) Intel Corporation
//
// SPDX-License-Identifier: MIT
// =============================================================

// A thread whose very first Level Zero call touches an event that the
// collector tracks: zeEventDestroy of an unsignaled event (default), or
// zeCommandListAppendEventReset on an immediate command list (-r). Both are
// intercepted by the collector before that thread has any per-thread state.
// The main thread gives the worker a deadline, so a deadlock in the collector
// fails the run instead of hanging it.

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <future>

#include <level_zero/ze_api.h>

#define CHECK(call)                                                   \
  do {                                                                \
    ze_result_t r_ = (call);                                          \
    if (r_ != ZE_RESULT_SUCCESS) {                                    \
      fprintf(stderr, "[ERROR] %s failed: 0x%x\n", #call, r_);        \
      return 1;                                                       \
    }                                                                 \
  } while (0)

int main(int argc, char* argv[]) {
  if (argc > 2 || (argc == 2 && strcmp(argv[1], "-r") != 0)) {
    fprintf(stderr, "[ERROR] usage: event_thread [-r]\n");
    return 1;
  }
  const bool reset_mode = (argc == 2);

  CHECK(zeInit(ZE_INIT_FLAG_GPU_ONLY));
  uint32_t n = 1;
  ze_driver_handle_t driver = nullptr;
  CHECK(zeDriverGet(&n, &driver));
  n = 1;
  ze_device_handle_t device = nullptr;
  CHECK(zeDeviceGet(driver, &n, &device));
  ze_context_desc_t cdesc = {ZE_STRUCTURE_TYPE_CONTEXT_DESC, nullptr, 0};
  ze_context_handle_t context = nullptr;
  CHECK(zeContextCreate(driver, &cdesc, &context));

  ze_event_pool_desc_t pdesc = {ZE_STRUCTURE_TYPE_EVENT_POOL_DESC, nullptr,
                                ZE_EVENT_POOL_FLAG_HOST_VISIBLE, 1};
  ze_event_pool_handle_t pool = nullptr;
  CHECK(zeEventPoolCreate(context, &pdesc, 1, &device, &pool));
  ze_event_desc_t edesc = {ZE_STRUCTURE_TYPE_EVENT_DESC, nullptr, 0,
                           ZE_EVENT_SCOPE_FLAG_HOST, ZE_EVENT_SCOPE_FLAG_HOST};
  ze_event_handle_t event = nullptr;
  CHECK(zeEventCreate(pool, &edesc, &event));

  ze_command_list_handle_t list = nullptr;
  if (reset_mode) {
    ze_command_queue_desc_t qdesc = {ZE_STRUCTURE_TYPE_COMMAND_QUEUE_DESC, nullptr, 0, 0, 0,
                                     ZE_COMMAND_QUEUE_MODE_DEFAULT, ZE_COMMAND_QUEUE_PRIORITY_NORMAL};
    CHECK(zeCommandListCreateImmediate(context, device, &qdesc, &list));
  }

  // First Level Zero call on a fresh thread; the deadline turns a collector
  // deadlock into a failure instead of a hang.
  std::future<ze_result_t> worker = std::async(std::launch::async, [&] {
    return reset_mode ? zeCommandListAppendEventReset(list, event) : zeEventDestroy(event);
  });
  if (worker.wait_for(std::chrono::seconds(60)) != std::future_status::ready) {
    fprintf(stderr, "[ERROR] the worker thread's first Level Zero call did not return within 60 s (deadlock)\n");
    fflush(stderr);
    std::_Exit(1);
  }
  const ze_result_t worker_result = worker.get();
  if (worker_result != ZE_RESULT_SUCCESS) {
    fprintf(stderr, "[ERROR] worker call failed: 0x%x\n", worker_result);
    return 1;
  }

  if (reset_mode) {
    CHECK(zeCommandListHostSynchronize(list, UINT64_MAX));
    CHECK(zeEventDestroy(event));
    CHECK(zeCommandListDestroy(list));
  }
  CHECK(zeEventPoolDestroy(pool));
  CHECK(zeContextDestroy(context));
  printf("event_thread %s: ok\n", reset_mode ? "reset" : "destroy");
  return 0;
}
