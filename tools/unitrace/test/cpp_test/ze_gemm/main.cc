//==============================================================
// Copyright (C) Intel Corporation
//
// SPDX-License-Identifier: MIT
// =============================================================

#include <math.h>
#include <string.h>

#include <chrono>
#include <cstdlib>
#include <future>
#include <iostream>

#include "utils/ze_utils.h"

#if defined(_WIN32)
#include <windows.h>
#else
#include <dlfcn.h>
#endif

#define ALIGN 64

#define A_VALUE 0.128f
#define B_VALUE 0.256f
#define MAX_EPS 1.0e-4f

enum class CleanupMode { Local, CrossThreadReset, CrossThreadDestroy };

static void RequireSuccess(ze_result_t status, const char* operation) {
  if (status != ZE_RESULT_SUCCESS) {
    std::cerr << "[ERROR] " << operation << " failed: " << status << std::endl;
    std::_Exit(1);
  }
}

// zeCommandListAppendLaunchKernelWithArguments and ze_group_size_t are Level Zero spec
// v1.14+. They are not taken from the headers, and the function is not linked: it is looked
// up at run time in the loader, so the test also builds and runs with older Level Zero.
struct GroupSize {  // same layout as ze_group_size_t
  uint32_t x;
  uint32_t y;
  uint32_t z;
};

typedef ze_result_t (ZE_APICALL *LaunchKernelWithArgumentsFn)(
    ze_command_list_handle_t, ze_kernel_handle_t, const ze_group_count_t, const GroupSize,
    void**, const void*, ze_event_handle_t, uint32_t, ze_event_handle_t*);

// nullptr if the loader does not provide the function.
static LaunchKernelWithArgumentsFn GetLaunchKernelWithArguments() {
  const char* name = "zeCommandListAppendLaunchKernelWithArguments";
#if defined(_WIN32)
  HMODULE loader = GetModuleHandleA("ze_loader.dll");  // already loaded, no search
  return (loader == nullptr) ? nullptr :
      reinterpret_cast<LaunchKernelWithArgumentsFn>(GetProcAddress(loader, name));
#else
  return reinterpret_cast<LaunchKernelWithArgumentsFn>(dlsym(RTLD_DEFAULT, name));
#endif
}

static float Check(const std::vector<float>& a, float value) {

  float eps = 0.0f;
  for (size_t i = 0; i < a.size(); ++i) {
    eps += fabs((a[i] - value) / value);
  }

  return eps / a.size();
}

static float RunAndCheck(ze_kernel_handle_t kernel,
                         ze_device_handle_t device,
                         ze_context_handle_t context,
                         const std::vector<float>& a,
                         const std::vector<float>& b,
                         std::vector<float>& c,
                         unsigned size,
                         float expected_result,
                         CleanupMode cleanup) {

  ze_result_t status = ZE_RESULT_SUCCESS;

  uint32_t group_size[3] = { 0 };
  status = zeKernelSuggestGroupSize(kernel, size, size, 1,
    &(group_size[0]), &(group_size[1]), &(group_size[2]));

  if ((size % group_size[0]) != 0 || (size % group_size[1]) != 0) {
    std::cout << "Non-uniform workgroups are not supported" << std::endl;
    return 0.0f;
  }

  void* dev_a = nullptr;
  ze_device_mem_alloc_desc_t alloc_desc = {
      ZE_STRUCTURE_TYPE_DEVICE_MEM_ALLOC_DESC, nullptr, 0, 0};
  status = zeMemAllocDevice(context, &alloc_desc, size * size * sizeof(float),
                            ALIGN, device, &dev_a);
  void* dev_b = nullptr;
  status = zeMemAllocDevice(context, &alloc_desc, size * size * sizeof(float),
                            ALIGN, device, &dev_b);
  void* dev_c = nullptr;
  status = zeMemAllocDevice(context, &alloc_desc, size * size * sizeof(float),
                            ALIGN, device, &dev_c);

  // ZE_GEMM_LAUNCH_WITH_ARGUMENTS=1: pass the group size and the arguments with the launch
  // (zeCommandListAppendLaunchKernelWithArguments), without zeKernelSetGroupSize, as the
  // OpenMP offload runtime does.
  const char* with_arguments_env = std::getenv("ZE_GEMM_LAUNCH_WITH_ARGUMENTS");
  bool with_arguments = (with_arguments_env != nullptr) && (strcmp(with_arguments_env, "1") == 0);

  if (!with_arguments) {
    status = zeKernelSetGroupSize(
        kernel, group_size[0], group_size[1], group_size[2]);

    status = zeKernelSetArgumentValue(kernel, 0, sizeof(dev_a), &dev_a);
    status = zeKernelSetArgumentValue(kernel, 1, sizeof(dev_a), &dev_b);
    status = zeKernelSetArgumentValue(kernel, 2, sizeof(dev_a), &dev_c);
    status = zeKernelSetArgumentValue(kernel, 3, sizeof(size), &size);
  }

  ze_command_list_desc_t cmd_list_desc = {
      ZE_STRUCTURE_TYPE_COMMAND_LIST_DESC, nullptr, 0, 0};
  ze_command_list_handle_t cmd_list = nullptr;
  status = zeCommandListCreate(context, device, &cmd_list_desc, &cmd_list);

  status = zeCommandListAppendMemoryCopy(cmd_list, dev_a, a.data(),
                                         size * size * sizeof(float),
                                         nullptr, 0, nullptr);
  status = zeCommandListAppendMemoryCopy(cmd_list, dev_b, b.data(),
                                         size * size * sizeof(float),
                                         nullptr, 0, nullptr);

  status = zeCommandListAppendBarrier(cmd_list, nullptr, 0, nullptr);

  ze_event_pool_desc_t event_pool_desc = {
      ZE_STRUCTURE_TYPE_EVENT_POOL_DESC, nullptr,
      ZE_EVENT_POOL_FLAG_KERNEL_TIMESTAMP | ZE_EVENT_POOL_FLAG_HOST_VISIBLE,
      cleanup == CleanupMode::Local ? 1u : 2u};
  ze_event_pool_handle_t event_pool = nullptr;
  status = zeEventPoolCreate(context, &event_pool_desc,
                             0, nullptr, &event_pool);

  ze_event_desc_t event_desc = {
      ZE_STRUCTURE_TYPE_EVENT_DESC, nullptr, 0,
      ZE_EVENT_SCOPE_FLAG_HOST, ZE_EVENT_SCOPE_FLAG_HOST};
  ze_event_handle_t event = nullptr;
  zeEventCreate(event_pool, &event_desc, &event);

  ze_event_handle_t gate = nullptr;
  if (cleanup != CleanupMode::Local) {
    event_desc.index = 1;
    RequireSuccess(zeEventCreate(event_pool, &event_desc, &gate), "create submission gate");
    // Keep the kernel incomplete until the submitting thread has left its callback.
    RequireSuccess(zeCommandListAppendWaitOnEvents(cmd_list, 1, &gate), "append submission gate");
  }

  ze_group_count_t dim = { size / group_size[0],
                           size / group_size[1],
                           1 };
  bool launched = false;
  if (with_arguments) {
    LaunchKernelWithArgumentsFn launch_with_arguments = GetLaunchKernelWithArguments();
    if (launch_with_arguments != nullptr) {
      GroupSize sizes = { group_size[0], group_size[1], group_size[2] };
      void* kernel_args[] = { &dev_a, &dev_b, &dev_c, &size };
      status = launch_with_arguments(cmd_list, kernel, dim, sizes, kernel_args, nullptr, event, 0, nullptr);
      if (status == ZE_RESULT_SUCCESS) {
        launched = true;
      } else if (status != ZE_RESULT_ERROR_UNSUPPORTED_FEATURE) {
        RequireSuccess(status, "zeCommandListAppendLaunchKernelWithArguments");
      }
    }
    if (!launched) {
      // Older loader or driver: launch as usual, so the test still runs.
      std::cout << "[INFO] zeCommandListAppendLaunchKernelWithArguments is not supported, "
                   "launching with zeKernelSetGroupSize" << std::endl;
      status = zeKernelSetGroupSize(
          kernel, group_size[0], group_size[1], group_size[2]);
      status = zeKernelSetArgumentValue(kernel, 0, sizeof(dev_a), &dev_a);
      status = zeKernelSetArgumentValue(kernel, 1, sizeof(dev_a), &dev_b);
      status = zeKernelSetArgumentValue(kernel, 2, sizeof(dev_a), &dev_c);
      status = zeKernelSetArgumentValue(kernel, 3, sizeof(size), &size);
    }
  }
  if (!launched) {
    status = zeCommandListAppendLaunchKernel(cmd_list, kernel, &dim,
                                             event, 0, nullptr);
  }

  status = zeCommandListAppendBarrier(cmd_list, nullptr, 0, nullptr);

  status = zeCommandListAppendMemoryCopy(cmd_list, c.data(), dev_c,
                                         size * size * sizeof(float),
                                         nullptr, 0, nullptr);

  status = zeCommandListClose(cmd_list);

  ze_command_queue_desc_t cmd_queue_desc = {
      ZE_STRUCTURE_TYPE_COMMAND_QUEUE_DESC, nullptr, 0, 0, 0,
      ZE_COMMAND_QUEUE_MODE_ASYNCHRONOUS, ZE_COMMAND_QUEUE_PRIORITY_NORMAL};
  ze_command_queue_handle_t cmd_queue = nullptr;
  status = zeCommandQueueCreate(context, device, &cmd_queue_desc, &cmd_queue);

  if (cleanup == CleanupMode::Local) {
    status = zeCommandQueueExecuteCommandLists(cmd_queue, 1, &cmd_list, nullptr);
    status = zeCommandQueueSynchronize(cmd_queue, UINT32_MAX);
  } else {
    std::promise<ze_result_t> submitted;
    auto submitted_result = submitted.get_future();
    std::promise<void> cleaned;
    auto cleanup_finished = cleaned.get_future();
    auto worker = std::async(std::launch::async, [&] {
      submitted.set_value(zeCommandQueueExecuteCommandLists(cmd_queue, 1, &cmd_list, nullptr));
      // The owner must stay alive, without processing its own queries, until
      // another thread has drained them and retired the recorded resources.
      if (cleanup_finished.wait_for(std::chrono::seconds(60)) != std::future_status::ready) {
        std::cerr << "[ERROR] cross-thread command-list cleanup timed out" << std::endl;
        std::_Exit(1);
      }
    });
    if (submitted_result.wait_for(std::chrono::seconds(60)) != std::future_status::ready) {
      std::cerr << "[ERROR] cross-thread command-list submission timed out" << std::endl;
      std::_Exit(1);
    }
    RequireSuccess(submitted_result.get(), "submit command list on worker");
    RequireSuccess(zeEventHostSignal(gate), "open submission gate");
    RequireSuccess(zeCommandQueueSynchronize(cmd_queue, UINT64_C(60000000000)),
                   "synchronize worker submission");
    if (cleanup == CleanupMode::CrossThreadReset) {
      RequireSuccess(zeCommandListReset(cmd_list), "reset command list on other thread");
    } else {
      RequireSuccess(zeCommandListDestroy(cmd_list), "destroy command list on other thread");
      cmd_list = nullptr;
    }
    cleaned.set_value();
    if (worker.wait_for(std::chrono::seconds(60)) != std::future_status::ready) {
      std::cerr << "[ERROR] submitting thread teardown timed out" << std::endl;
      std::_Exit(1);
    }
    worker.get();
    RequireSuccess(zeEventDestroy(gate), "destroy submission gate");
  }

  status = zeCommandQueueDestroy(cmd_queue);

  if (cmd_list != nullptr) {
    status = zeCommandListDestroy(cmd_list);
  }

  status = zeMemFree(context, dev_a);
  status = zeMemFree(context, dev_b);
  status = zeMemFree(context, dev_c);

  ze_device_properties_t props{};
  props.stype = ZE_STRUCTURE_TYPE_DEVICE_PROPERTIES_1_2;
  status = zeDeviceGetProperties(device, &props);

  ze_kernel_timestamp_result_t timestamp{};
  status = zeEventQueryKernelTimestamp(event, &timestamp);
  status = zeEventDestroy(event);
  status = zeEventPoolDestroy(event_pool);

  double time = static_cast<double>(
      timestamp.global.kernelEnd - timestamp.global.kernelStart) /
      props.timerResolution;
  std::cout << "Matrix multiplication time: " << time <<
    " ns" << std::endl;

  return Check(c, expected_result);
}

static void Compute(ze_device_handle_t device,
                    ze_driver_handle_t driver,
                    const std::vector<float>& a,
                    const std::vector<float>& b,
                    std::vector<float>& c,
                    unsigned size, unsigned repeat_count,
                    float expected_result, CleanupMode cleanup) {

  std::string module_name = "gemm.spv";
  std::vector<uint8_t> binary = utils::LoadBinaryFile(
    utils::GetExecutablePath() + module_name);
  if (binary.size() == 0) {
    std::cout << "Unable to find module " << module_name << std::endl;
    return;
  }

  ze_result_t status = ZE_RESULT_SUCCESS;
  ze_context_handle_t context = utils::ze::GetContext(driver);

  ze_module_desc_t module_desc = {
      ZE_STRUCTURE_TYPE_MODULE_DESC, nullptr,
      ZE_MODULE_FORMAT_IL_SPIRV, static_cast<uint32_t>(binary.size()),
      binary.data(), nullptr, nullptr};
  ze_module_handle_t module = nullptr;
  status = zeModuleCreate(context, device, &module_desc, &module, nullptr);

  ze_kernel_desc_t kernel_desc = {
      ZE_STRUCTURE_TYPE_KERNEL_DESC, nullptr, 0, "GEMM"};
  ze_kernel_handle_t kernel = nullptr;
  status = zeKernelCreate(module, &kernel_desc, &kernel);

  for (unsigned i = 0; i < repeat_count; ++i) {
    if (i == 0) { // Enable data collection for the first iteration
      utils::SetEnv("PTI_ENABLE_COLLECTION", "1");
    }

    float eps = RunAndCheck(kernel, device, context, a, b, c,
                            size, expected_result, cleanup);
    std::cout << "Results are " << ((eps < MAX_EPS) ? "" : "IN") <<
      "CORRECT with accuracy: " << eps << std::endl;
    if (cleanup != CleanupMode::Local && !(eps < MAX_EPS)) {
      std::cerr << "[ERROR] cross-thread GEMM result is incorrect" << std::endl;
      std::_Exit(1);
    }

    if (i == 0) { // Disable data collection for the rest iterations
      utils::SetEnv("PTI_ENABLE_COLLECTION", "");
    }
  }

  status = zeKernelDestroy(kernel);

  status = zeModuleDestroy(module);

  status = zeContextDestroy(context);
}

int main(int argc, char* argv[]) {
  CleanupMode cleanup = CleanupMode::Local;
  if (argc > 3) {
    if (argc == 4 && strcmp(argv[3], "--cross-thread-reset") == 0) {
      cleanup = CleanupMode::CrossThreadReset;
    } else if (argc == 4 && strcmp(argv[3], "--cross-thread-destroy") == 0) {
      cleanup = CleanupMode::CrossThreadDestroy;
    } else {
      std::cerr << "[ERROR] usage: ze_gemm [size [repeats [--cross-thread-reset|--cross-thread-destroy]]]" << std::endl;
      return 1;
    }
  }
  ze_result_t status = ZE_RESULT_SUCCESS;
  status = zeInit(ZE_INIT_FLAG_GPU_ONLY);

  ze_device_handle_t device = utils::ze::GetGpuDevice();
  ze_driver_handle_t driver = utils::ze::GetGpuDriver();
  if (device == nullptr || driver == nullptr) {
      std::cout << "Unable to find GPU device" << std::endl;
      return 0;
  }

  unsigned size = 1024;
  if (argc > 1) {
    size = std::stoul(argv[1]);
  }

  unsigned repeat_count = 4;
  if (argc > 2) {
    repeat_count = std::stoul(argv[2]);
  }

  std::cout << "Level Zero Matrix Multiplication (matrix size: " << size <<
    " x " << size << ", repeats " << repeat_count << " times)" << std::endl;
  std::cout << "Target device: " << utils::ze::GetDeviceName(device) <<
    std::endl;

  std::vector<float> a(size * size, A_VALUE);
  std::vector<float> b(size * size, B_VALUE);
  std::vector<float> c(size * size, 0.0f);

  auto start = std::chrono::steady_clock::now();
  float expected_result = A_VALUE * B_VALUE * size;
  Compute(device, driver, a, b, c, size, repeat_count, expected_result, cleanup);
  auto end = std::chrono::steady_clock::now();
  std::chrono::duration<float> time = end - start;

  std::cout << "Total execution time: " << time.count() <<
    " ns" << std::endl;
  return 0;
}