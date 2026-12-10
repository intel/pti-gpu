//==============================================================
// Copyright (C) Intel Corporation
//
// SPDX-License-Identifier: MIT
// =============================================================

//
// Based on dpc_gemm sample. Added multithreading
//

#include <stdarg.h>
#include <string.h>

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <iomanip>
#include <memory>
#include <sycl/sycl.hpp>
#include <thread>

#if !defined(NO_PTI)
#include "pti/pti_metrics_scope.h"
#include "pti/pti_view.h"
#include "samples_utils.h"
#include "utils.h"
#include "utils/test_helpers.h"
#endif

#define A_VALUE 0.128f
#define B_VALUE 0.256f
#define MAX_EPS 1.0e-4f

static bool verbose = false;

static float Check(const std::vector<float>& a, float value) {
  assert(value > MAX_EPS);

  float eps = 0.0f;
  for (size_t i = 0; i < a.size(); ++i) {
    eps += std::fabs((a[i] - value) / value);
  }

  return eps / a.size();
}

void GEMM(const float* a, const float* b, float* c, unsigned size, sycl::id<2> id) {
  int i = id.get(0);
  int j = id.get(1);
  float sum = 0.0f;
  for (unsigned k = 0; k < size; ++k) {
    sum += a[i * size + k] * b[k * size + j];
  }
  c[i * size + j] = sum;
}

static float RunAndCheck(sycl::queue queue, const std::vector<float>& a,
                         const std::vector<float>& b, std::vector<float>& c, unsigned size,
                         float expected_result) {
  assert(size > 0);
  assert(a.size() == size * size);
  assert(b.size() == size * size);
  assert(c.size() == size * size);

  double time = 0.0;

  try {
    sycl::buffer<float, 1> a_buf(a.data(), a.size());
    sycl::buffer<float, 1> b_buf(b.data(), b.size());
    sycl::buffer<float, 1> c_buf(c.data(), c.size());

    sycl::event event = queue.submit([&](sycl::handler& cgh) {
      auto a_acc = a_buf.get_access<sycl::access::mode::read>(cgh);
      auto b_acc = b_buf.get_access<sycl::access::mode::read>(cgh);
      auto c_acc = c_buf.get_access<sycl::access::mode::write>(cgh);

      cgh.parallel_for<class __GEMM>(sycl::range<2>(size, size), [=](sycl::id<2> id) {
        auto a_acc_ptr = a_acc.get_multi_ptr<sycl::access::decorated::no>();
        auto b_acc_ptr = b_acc.get_multi_ptr<sycl::access::decorated::no>();
        auto c_acc_ptr = c_acc.get_multi_ptr<sycl::access::decorated::no>();
        GEMM(a_acc_ptr.get(), b_acc_ptr.get(), c_acc_ptr.get(), size, id);
      });
    });
    queue.wait_and_throw();
  } catch (const sycl::exception& e) {
    std::cerr << "[ERROR] " << e.what() << std::endl;
    throw;
  }

  if (verbose) {
    std::cout << "\tMatrix multiplication time: " << time << " sec" << std::endl;
  }

  return Check(c, expected_result);
}

static void Compute(sycl::queue queue, const std::vector<float>& a, const std::vector<float>& b,
                    std::vector<float>& c, unsigned size, unsigned repeat_count,
                    float expected_result) {
  for (unsigned i = 0; i < repeat_count; ++i) {
    float eps = RunAndCheck(queue, a, b, c, size, expected_result);
    if (eps > MAX_EPS) {
      std::cerr << "[ERROR] Results are " << "INCORRECT with accuracy: " << eps
                << "while expected less than " << MAX_EPS << std::endl;
    }
    if (verbose) {
      std::cout << "Results are " << ((eps < MAX_EPS) ? "" : "IN")
                << "CORRECT with accuracy: " << eps << std::endl;
    }
  }
}

#if !defined(NO_PTI)

enum class CollectionType : uint8_t {
  kNone = 0x00,
  kGpu = 0x01,
  kOverheadL0 = 0x02,
  kSyclMin = 0x04,
  kScope = 0x08,
};

inline CollectionType operator|(CollectionType left, CollectionType right) {
  return static_cast<CollectionType>(static_cast<std::underlying_type_t<CollectionType>>(left) |
                                     static_cast<std::underlying_type_t<CollectionType>>(right));
}

inline constexpr bool operator&(CollectionType left, CollectionType right) {
  return static_cast<std::underlying_type_t<CollectionType>>(left) &
         static_cast<std::underlying_type_t<CollectionType>>(right);
}

std::ostream& operator<<(std::ostream& os, CollectionType type) {
  std::string collect_string;
  if (type & CollectionType::kGpu) {
    collect_string += "Gpu_Ops";
  }
  if (type & CollectionType::kSyclMin) {
    collect_string += " Sycl_Min";
  }
  if (type & CollectionType::kOverheadL0) {
    collect_string += " Overhead_L0";
  }
  if (type & CollectionType::kScope) {
    collect_string += " Metrics_Scope";
  }
  return os << collect_string;
}

CollectionType collection_type = CollectionType::kGpu;

constexpr auto kRequestedRecordCount = 1'000ULL;
constexpr auto kRequestedBufferSize = kRequestedRecordCount * sizeof(pti_view_record_kernel);

std::atomic<uint64_t> g_record_count{0};

[[maybe_unused]] std::atomic<uint64_t> overhead_time_ns{0};

void EnableIndividualRuntimeApis() {
  PTI_CHECK_SUCCESS(ptiViewEnableRuntimeApi(1, pti_api_group_id::PTI_API_GROUP_SYCL,
                                            pti_api_id_runtime_sycl::urEnqueueUSMFill_id));
  PTI_CHECK_SUCCESS(ptiViewEnableRuntimeApi(1, pti_api_group_id::PTI_API_GROUP_SYCL,
                                            pti_api_id_runtime_sycl::urEnqueueUSMFill2D_id));
  PTI_CHECK_SUCCESS(ptiViewEnableRuntimeApi(1, pti_api_group_id::PTI_API_GROUP_SYCL,
                                            pti_api_id_runtime_sycl::urEnqueueUSMMemcpy_id));
  PTI_CHECK_SUCCESS(ptiViewEnableRuntimeApi(1, pti_api_group_id::PTI_API_GROUP_SYCL,
                                            pti_api_id_runtime_sycl::urEnqueueUSMMemcpy2D_id));

  PTI_CHECK_SUCCESS(ptiViewEnableRuntimeApi(1, pti_api_group_id::PTI_API_GROUP_SYCL,
                                            pti_api_id_runtime_sycl::urEnqueueMemBufferFill_id));
  PTI_CHECK_SUCCESS(ptiViewEnableRuntimeApi(1, pti_api_group_id::PTI_API_GROUP_SYCL,
                                            pti_api_id_runtime_sycl::urEnqueueMemBufferRead_id));
  PTI_CHECK_SUCCESS(ptiViewEnableRuntimeApi(1, pti_api_group_id::PTI_API_GROUP_SYCL,
                                            pti_api_id_runtime_sycl::urEnqueueMemBufferWrite_id));
  PTI_CHECK_SUCCESS(ptiViewEnableRuntimeApi(1, pti_api_group_id::PTI_API_GROUP_SYCL,
                                            pti_api_id_runtime_sycl::urEnqueueMemBufferCopy_id));
  PTI_CHECK_SUCCESS(ptiViewEnableRuntimeApi(1, pti_api_group_id::PTI_API_GROUP_SYCL,
                                            pti_api_id_runtime_sycl::urUSMHostAlloc_id));
  PTI_CHECK_SUCCESS(ptiViewEnableRuntimeApi(1, pti_api_group_id::PTI_API_GROUP_SYCL,
                                            pti_api_id_runtime_sycl::urUSMSharedAlloc_id));
  PTI_CHECK_SUCCESS(ptiViewEnableRuntimeApi(1, pti_api_group_id::PTI_API_GROUP_SYCL,
                                            pti_api_id_runtime_sycl::urUSMDeviceAlloc_id));

  PTI_CHECK_SUCCESS(ptiViewEnableRuntimeApi(1, pti_api_group_id::PTI_API_GROUP_SYCL,
                                            pti_api_id_runtime_sycl::urEnqueueKernelLaunch_id));
  PTI_CHECK_SUCCESS(
      ptiViewEnableRuntimeApi(1, pti_api_group_id::PTI_API_GROUP_SYCL,
                              pti_api_id_runtime_sycl::urEnqueueKernelLaunchCustomExp_id));
  PTI_CHECK_SUCCESS(
      ptiViewEnableRuntimeApi(1, pti_api_group_id::PTI_API_GROUP_SYCL,
                              pti_api_id_runtime_sycl::urEnqueueCooperativeKernelLaunchExp_id));
}

void StartTracing() {
  if (collection_type & CollectionType::kGpu) {
    PTI_THROW(ptiViewEnable(PTI_VIEW_DEVICE_GPU_KERNEL));
    PTI_THROW(ptiViewEnable(PTI_VIEW_DEVICE_GPU_MEM_COPY));
    PTI_THROW(ptiViewEnable(PTI_VIEW_DEVICE_GPU_MEM_FILL));
  }
  if (collection_type & CollectionType::kSyclMin) {
    PTI_THROW(ptiViewEnable(PTI_VIEW_RUNTIME_API));
    // This is what we are doing in PyTorch/Kineto  - so lets' measure overhead on this typical flow
    EnableIndividualRuntimeApis();
  }
  if (collection_type & CollectionType::kOverheadL0) {
    PTI_THROW(ptiViewEnable(PTI_VIEW_COLLECTION_OVERHEAD));
  }
}

void StopTracing() {
  if (collection_type & CollectionType::kGpu) {
    PTI_THROW(ptiViewDisable(PTI_VIEW_DEVICE_GPU_KERNEL));
    PTI_THROW(ptiViewDisable(PTI_VIEW_DEVICE_GPU_MEM_COPY));
    PTI_THROW(ptiViewDisable(PTI_VIEW_DEVICE_GPU_MEM_FILL));
  }
  if (collection_type & CollectionType::kSyclMin) {
    PTI_THROW(ptiViewDisable(PTI_VIEW_RUNTIME_API));
  }
  if (collection_type & CollectionType::kOverheadL0) {
    PTI_THROW(ptiViewDisable(PTI_VIEW_COLLECTION_OVERHEAD));
  }
}

constexpr int kSkipReturnCode = 77;

// Statuses meaning HW metrics are not available on this host; any other failure is a test failure.
bool IsScopeUnavailable(pti_result status) {
  switch (status) {
    case PTI_ERROR_DRIVER:
    case PTI_ERROR_METRICS_RUNTIME_ENABLE_UNSUPPORTED:
    case PTI_ERROR_METRICS_SCOPE_METRIC_NOT_FOUND:
    case PTI_ERROR_METRICS_SCOPE_NOT_A_SINGLE_GROUP:
    case PTI_ERROR_METRICS_SCOPE_DEVICE_TYPE_NOT_UNIFORM:
      return true;
    default:
      return false;
  }
}

// Returns nullptr when HW metrics are unavailable, so the caller can skip.
pti_scope_collection_handle_t StartScope(size_t expected_kernels) {
  pti_scope_collection_handle_t scope_handle = nullptr;
  pti_result status = ptiMetricsScopeEnable(&scope_handle);
  if (IsScopeUnavailable(status)) {
    return nullptr;
  }
  PTI_THROW(status);
  const char* metric_names[] = {"XVE_ACTIVE"};
  status = ptiMetricsScopeConfigure(scope_handle, PTI_METRICS_SCOPE_AUTO_KERNEL, nullptr, 0,
                                    metric_names, 1);
  if (status != PTI_SUCCESS) {
    PTI_THROW(ptiMetricsScopeDisable(scope_handle));
    if (IsScopeUnavailable(status)) {
      return nullptr;
    }
    PTI_THROW(status);
  }
  size_t buffer_size = 0;
  PTI_THROW(ptiMetricsScopeQueryCollectionBufferSize(scope_handle, expected_kernels, &buffer_size));
  PTI_THROW(ptiMetricsScopeSetCollectionBufferSize(scope_handle, buffer_size));
  PTI_THROW(ptiMetricsScopeStartCollection(scope_handle));
  return scope_handle;
}

size_t CountScopeRecordsAndDisable(pti_scope_collection_handle_t scope_handle) {
  size_t buffer_count = 0;
  PTI_THROW(ptiMetricsScopeGetCollectionBuffersCount(scope_handle, &buffer_count));
  size_t record_count = 0;
  for (size_t i = 0; i < buffer_count; ++i) {
    void* buffer = nullptr;
    size_t buffer_size = 0;
    PTI_THROW(ptiMetricsScopeGetCollectionBuffer(scope_handle, i, &buffer, &buffer_size));
    pti_metrics_scope_collection_buffer_properties_t props{};
    props._struct_size = sizeof(props);
    PTI_THROW(ptiMetricsScopeGetCollectionBufferProperties(scope_handle, buffer, &props));
    record_count += props._num_scopes;
  }
  PTI_THROW(ptiMetricsScopeDisable(scope_handle));
  return record_count;
}

void ProvideBuffer(unsigned char** buf, std::size_t* buf_size) {
  *buf = samples_utils::AlignedAlloc<unsigned char>(kRequestedBufferSize);
  if (!*buf) {
    std::cerr << "Unable to allocate buffer for PTI tracing " << '\n';
    std::abort();
  }
  *buf_size = kRequestedBufferSize;
}
void ParseBuffer(unsigned char* buf, std::size_t buf_size, std::size_t valid_buf_size) {
  if (!buf || !valid_buf_size || !buf_size) {
    std::cout << "Received empty buffer" << '\n';
    samples_utils::AlignedDealloc(buf);
    return;
  }
  pti_view_record_base* ptr = nullptr;

  while (true) {
    auto buf_status = ptiViewGetNextRecord(buf, valid_buf_size, &ptr);
    if (buf_status == pti_result::PTI_STATUS_END_OF_BUFFER) {
#if defined(RECORD_PARSE_AND_PRINT)
      std::cout << "Reached End of buffer" << '\n';
#endif
      break;
    }
    g_record_count++;
    if (buf_status != pti_result::PTI_SUCCESS) {
      std::cerr << "Found Error Parsing Records from PTI" << '\n';
      break;
    }
    switch (ptr->_view_kind) {
      case pti_view_kind::PTI_VIEW_COLLECTION_OVERHEAD: {
        pti_view_record_overhead* record = reinterpret_cast<pti_view_record_overhead*>(ptr);
        overhead_time_ns += record->_overhead_duration_ns;
        // Keep commented lines around for the purpose of reviewing latency of L0 calls
        // std::cout << " ======== Overhead Time: " << std::setw(7) << std::right
        //           << record->_overhead_duration_ns << " ns"
        //           << "\t API Id: " << record->_api_id << '\n';
        break;
      }
#if defined(RECORD_PARSE_AND_PRINT)
      case pti_view_kind::PTI_VIEW_INVALID: {
        std::cout << "Found Invalid Record" << '\n';
        break;
      }
      case pti_view_kind::PTI_VIEW_RUNTIME_API: {
        std::cout << "---------------------------------------------------"
                     "-----------------------------"
                  << '\n';
        std::cout << "Found Sycl Runtime Record" << '\n';
        samples_utils::DumpRecord(reinterpret_cast<pti_view_record_api*>(ptr));
        break;
      }
      case pti_view_kind::PTI_VIEW_EXTERNAL_CORRELATION: {
        std::cout << "---------------------------------------------------"
                     "-----------------------------"
                  << '\n';
        samples_utils::DumpRecord(reinterpret_cast<pti_view_record_external_correlation*>(ptr));
        break;
      }
      case pti_view_kind::PTI_VIEW_DEVICE_GPU_MEM_COPY: {
        std::cout << "---------------------------------------------------"
                     "-----------------------------"
                  << '\n';
        std::cout << "Found Memory Record" << '\n';

        pti_view_record_memory_copy_type* p_memory_rec =
            reinterpret_cast<pti_view_record_memory_copy_type*>(ptr);
        samples_utils::DumpRecord(p_memory_rec);
        std::cout << "---------------------------------------------------"
                     "-----------------------------"
                  << '\n';
        auto issues = samples_utils::ValidateTimestamps(
            p_memory_rec->_append_timestamp, p_memory_rec->_submit_timestamp,
            p_memory_rec->_start_timestamp, p_memory_rec->_end_timestamp);
        if (issues) {
          std::cerr << "Memcopy Timestamp error on line: " << __LINE__ << '\n';
          std::exit(EXIT_FAILURE);
        }
        break;
      }
      case pti_view_kind::PTI_VIEW_DEVICE_GPU_MEM_FILL: {
        std::cout << "---------------------------------------------------"
                     "-----------------------------"
                  << '\n';
        std::cout << "Found Memory Record" << '\n';

        pti_view_record_memory_fill_type* p_memory_rec =
            reinterpret_cast<pti_view_record_memory_fill_type*>(ptr);
        samples_utils::DumpRecord(p_memory_rec);
        std::cout << "---------------------------------------------------"
                     "-----------------------------"
                  << '\n';
        auto issues = samples_utils::ValidateTimestamps(
            p_memory_rec->_append_timestamp, p_memory_rec->_submit_timestamp,
            p_memory_rec->_start_timestamp, p_memory_rec->_end_timestamp);
        if (issues) {
          std::cerr << "Memfill Timestamp error on line: " << __LINE__ << '\n';
          std::exit(EXIT_FAILURE);
        }
        break;
      }
      case pti_view_kind::PTI_VIEW_DEVICE_GPU_KERNEL: {
        std::cout << "---------------------------------------------------"
                     "-----------------------------"
                  << '\n';
        std::cout << "Found Kernel Record" << '\n';

        pti_view_record_kernel_type* p_kernel_rec =
            reinterpret_cast<pti_view_record_kernel_type*>(ptr);
        samples_utils::DumpRecord(p_kernel_rec);
        std::cout << "---------------------------------------------------"
                     "-----------------------------"
                  << '\n';
        auto issues = samples_utils::ValidateTimestamps(
            p_kernel_rec->_sycl_task_begin_timestamp, p_kernel_rec->_sycl_enqk_begin_timestamp,
            p_kernel_rec->_append_timestamp, p_kernel_rec->_submit_timestamp,
            p_kernel_rec->_start_timestamp, p_kernel_rec->_end_timestamp);
        if (issues) {
          std::cerr << "Kernel Timestamp error on line: " << __LINE__ << '\n';
          std::exit(EXIT_FAILURE);
        }
        break;
      }
#endif  // RECORD_PARSE_AND_PRINT
      default: {
        break;
      }
    }
  }
  samples_utils::AlignedDealloc(buf);
}
#endif

const unsigned max_thread_count = 64;
const unsigned max_size = 8192;
const unsigned min_size = 32;

const unsigned default_size = 1024;
const unsigned default_thread_count = 2;
// Upper limits for the -r and -w values (the perf tests use up to 1200 repetitions)
const unsigned max_repetition_per_thread = 100000;
const unsigned max_warmup_per_thread = 100000;
const unsigned default_repetition_per_thread = 4;
const unsigned default_warmup_per_thread = 1;

void Usage(const char* name) {
  std::cout << " Calculating floating point matrix multiply on gpu, submitting the work from many "
               "CPU threads\n"
            << "  Usage " << name << "  [ options ]" << std::endl;
  std::cout << "--threads [-t]  integer        "
            << "Threads number, default: " << default_thread_count << std::endl;
  std::cout << "--size [-s]     integer        " << "Matrix size, default: " << default_size
            << std::endl;
  std::cout << "--repeat [-r]   integer        "
            << "Repetition number per thread, default: " << default_repetition_per_thread
            << ", max: " << max_repetition_per_thread << std::endl;
  std::cout << "--warmup [-w]   integer        "
            << "Untimed warm-up iterations per thread before the measurement, default: "
            << default_warmup_per_thread << ", max: " << max_warmup_per_thread << std::endl;
  std::cout << "--verbose [-v]                 "
            << "Enable verbose mode to report the app progress, default: off" << std::endl;
#if !defined(NO_PTI)
  std::cout << "--collect [-c]  string         "
            << "Enable PTI profiling. Could be passed several times with <gpu|overhead|sycl>,"
               " default: gpu"
            << std::endl;
#endif
}

// Joins all started threads when it leaves its scope, also when a later thread cannot start
// (std::system_error): destroying a joinable std::thread would call std::terminate().
struct JoinThreads {
  std::vector<std::thread>& threads;
  ~JoinThreads() {
    for (auto& th : threads) {
      if (th.joinable()) {
        th.join();
      }
    }
  }
};

static int RunTest(int argc, char* argv[]) {
  int exit_code = EXIT_SUCCESS;
  unsigned thread_count = default_thread_count;
  unsigned repeat_count = default_repetition_per_thread;
  unsigned warmup_count = default_warmup_per_thread;
  unsigned size = default_size;

  try {
    // Options that take a value must not be the last argument: argv[argc] is null.
    auto value_missing = [argc, argv](int option_index) {
      if (option_index + 1 < argc) {
        return false;
      }
      std::cerr << "Missing value for option " << argv[option_index] << '\n';
      Usage(argv[0]);
      return true;
    };

    for (int i = 1; i < argc; i++) {
      if (strcmp(argv[i], "-s") == 0 || strcmp(argv[i], "--size") == 0) {
        if (value_missing(i)) {
          return EXIT_FAILURE;
        }
        i++;
        auto temp = std::stoul(argv[i]);
        size = (temp < min_size) ? min_size : (temp > max_size) ? max_size : temp;
      } else if (strcmp(argv[i], "-t") == 0 || strcmp(argv[i], "--threads") == 0) {
        if (value_missing(i)) {
          return EXIT_FAILURE;
        }
        i++;
        auto temp = std::stoul(argv[i]);
        thread_count = (temp < 1) ? 1 : (temp > max_thread_count) ? max_thread_count : temp;
      } else if (strcmp(argv[i], "-r") == 0 || strcmp(argv[i], "--repeat") == 0) {
        if (value_missing(i)) {
          return EXIT_FAILURE;
        }
        i++;
        auto temp = std::stoul(argv[i]);
        repeat_count = (temp < 1)                           ? 1
                       : (temp > max_repetition_per_thread) ? max_repetition_per_thread
                                                            : static_cast<unsigned>(temp);
      } else if (strcmp(argv[i], "-w") == 0 || strcmp(argv[i], "--warmup") == 0) {
        if (value_missing(i)) {
          return EXIT_FAILURE;
        }
        i++;
        auto temp = std::stoul(argv[i]);
        warmup_count =
            (temp > max_warmup_per_thread) ? max_warmup_per_thread : static_cast<unsigned>(temp);
      } else if (strcmp(argv[i], "-v") == 0 || strcmp(argv[i], "--verbose") == 0) {
        // verbosity off makes minimal the sample self output -
        // so profiling output won't be intermixed with the sample output
        // and could be analyzed by tests
        verbose = true;
#if !defined(NO_PTI)
      } else if (strcmp(argv[i], "-c") == 0 || strcmp(argv[i], "--collect") == 0) {
        if (value_missing(i)) {
          return EXIT_FAILURE;
        }
        i++;
        auto temp = std::string(argv[i]);
        if (temp.find("gpu") != std::string::npos) {
          collection_type = collection_type | CollectionType::kGpu;
        } else if (temp.find("over") != std::string::npos) {
          collection_type = collection_type | CollectionType::kOverheadL0;
        } else if (temp.find("sycl") != std::string::npos) {
          collection_type = collection_type | CollectionType::kSyclMin;
        } else if (temp.find("scope") != std::string::npos) {
          collection_type = collection_type | CollectionType::kScope;
        } else {
          std::cerr << "Unknown collection type (ignoring): " << temp << '\n';
          Usage(argv[0]);
          return EXIT_FAILURE;
        }
#endif
      } else {
        Usage(argv[0]);
        return EXIT_SUCCESS;
      }
    }
  } catch (...) {
    Usage(argv[0]);
    return EXIT_FAILURE;
  }

  try {
#if !defined(NO_PTI)
    PTI_THROW(ptiViewSetCallbacks(ProvideBuffer, ParseBuffer));

    StartTracing();

    // The warm-up iterations of each thread are collected too.
    const size_t expected_kernels =
        static_cast<size_t>(thread_count) * (repeat_count + warmup_count);
    pti_scope_collection_handle_t scope_handle = nullptr;
    if (collection_type & CollectionType::kScope) {
      scope_handle = StartScope(expected_kernels);
      if (scope_handle == nullptr) {
        std::cerr << "HW metrics scope collection unavailable, skipping" << '\n';
        return kSkipReturnCode;
      }
    }
#endif
    sycl::device dev;
    dev = sycl::device(sycl::gpu_selector_v);
    sycl::property_list prop_list{sycl::property::queue::in_order()};
    sycl::queue queue(dev, sycl::async_handler{}, prop_list);

    float expected_result = A_VALUE * B_VALUE * size;

    auto threadFunction = [&queue](unsigned _size, unsigned _repeat_count, float _expected_result) {
      std::vector<float> a(_size * _size, A_VALUE);
      std::vector<float> b(_size * _size, B_VALUE);
      std::vector<float> c(_size * _size, 0.0f);

      auto start = std::chrono::steady_clock::now();
      Compute(queue, a, b, c, _size, _repeat_count, _expected_result);
      auto end = std::chrono::steady_clock::now();
      std::chrono::duration<float> time = end - start;

      if (verbose) {
        std::cout << "\t-- Total execution time: " << time.count() << " sec" << std::endl;
      }
    };

    std::cout << "DPC++ Matrix Multiplication (CPU threads: " << thread_count
              << ", matrix size: " << size << " x " << size << ", repeats: " << repeat_count
              << " times, preceded by " << warmup_count << " warm-up iteration(s))" << std::endl;
    std::cout << "Target device: "
              << queue.get_info<sycl::info::queue::device>().get_info<sycl::info::device::name>()
              << std::endl
              << std::flush;

    auto start = std::chrono::steady_clock::now();

    // Deliver the records of the warm-up iterations before the timed interval starts, so that
    // their processing is not charged to the measured throughput of the profiled run (the
    // baseline has nothing to flush). The final flush below handles the measured records.
    // The record count and the summed overhead time then restart from zero, so that, like the
    // total execution time, they cover only the timed iterations.
    [[maybe_unused]] auto flush_warm_up_records = []() {
#if !defined(NO_PTI)
      PTI_THROW(ptiFlushAllViews());
      g_record_count = 0;
      overhead_time_ns = 0;
#endif
    };

    // Runs threadFunction in thread_count threads, with `iterations` iterations each. An
    // exception that leaves a thread would call std::terminate(), so each thread keeps its
    // exception, and it is rethrown here after all threads end: the catch blocks of main()
    // then report it.
    auto run_in_threads = [&](unsigned iterations) {
      std::vector<std::thread> threads;
      std::vector<std::exception_ptr> errors(thread_count);
      threads.reserve(thread_count);
      {
        JoinThreads join_at_scope_exit{threads};
        for (unsigned i = 0; i < thread_count; i++) {
          threads.emplace_back([&, i]() {
            try {
              threadFunction(size, iterations, expected_result);
            } catch (...) {
              errors[i] = std::current_exception();
            }
          });
        }
      }  // all started threads are joined here
      for (const auto& error : errors) {
        if (error) {
          std::rethrow_exception(error);
        }
      }
    };

    if (thread_count > 1) {
      // Warm-up phase: warmup_count iterations per thread - to warm up caches, JIT, the GPU
      // clock and the driver/runtime pools, so that the measurement sees the steady state
      if (warmup_count > 0) {
        run_in_threads(warmup_count);
      }
      flush_warm_up_records();

      // Measurement phase: actual repeat_count iterations per thread
      start = std::chrono::steady_clock::now();
      run_in_threads(repeat_count);
    } else {
      // Warm-up for single-threaded case
      if (warmup_count > 0) {
        threadFunction(size, warmup_count, expected_result);
      }
      flush_warm_up_records();

      // Measurement phase
      start = std::chrono::steady_clock::now();
      threadFunction(size, repeat_count, expected_result);
    }

#if defined(NO_PTI)
    auto end = std::chrono::steady_clock::now();
    std::chrono::duration<float> time = end - start;
    auto gemm_count = thread_count * repeat_count;
#endif /* NO_PTI */

#if !defined(NO_PTI)
    StopTracing();
    PTI_THROW(ptiFlushAllViews());
    if (collection_type & CollectionType::kScope) {
      PTI_THROW(ptiMetricsScopeStopCollection(scope_handle));
    }
    auto end = std::chrono::steady_clock::now();
    std::chrono::duration<float> time = end - start;
    auto gemm_count = thread_count * repeat_count;
    std::cout << "-- PTI tracing was enabled (" << collection_type
              << "), Record count: " << g_record_count << '\n';
    if (collection_type & CollectionType::kOverheadL0) {
      std::cout << "-- Summed from Overhead View records Overhead time: "
                << static_cast<float>(overhead_time_ns) / static_cast<float>(NSEC_IN_SEC) << " sec"
                << '\n';
    }
    if (collection_type & CollectionType::kScope) {
      std::cout << "-- Scope records: " << CountScopeRecordsAndDisable(scope_handle) << '\n';
      std::cout << "-- Scope kernels: " << expected_kernels << '\n';
    }
#endif /* ! NO_PTI */

    std::cout << "-- Total execution time: " << time.count() << " sec" << std::endl;
    std::cout << "-- Throughput: "
              << static_cast<int>(static_cast<float>(gemm_count) / time.count())
              << " gemms of size " << size << "x" << size << " in sec" << std::endl;

  } catch (const sycl::exception& e) {
    std::cerr << "Error: Exception while executing SYCL " << e.what() << '\n';
    std::cerr << "\tError code: " << e.code().value() << "\n\tCategory: " << e.category().name()
              << "\n\tMessage: " << e.code().message() << '\n';
    exit_code = EXIT_FAILURE;
  } catch (const std::exception& e) {
    std::cerr << "Error: Exception caught " << e.what() << '\n';
    exit_code = EXIT_FAILURE;
  } catch (...) {
    std::cerr << "Error: Unknown exception caught." << '\n';
    exit_code = EXIT_FAILURE;
  }
  return exit_code;
}

int main(int argc, char* argv[]) {
  try {
    return RunTest(argc, argv);
  } catch (const std::exception& e) {
    std::fprintf(stderr, "Error: exception: %s\n", e.what());
  } catch (...) {
    std::fputs("Error: unknown exception\n", stderr);
  }
  return EXIT_FAILURE;
}
