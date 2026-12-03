//==============================================================
// Copyright (C) Intel Corporation
//
// SPDX-License-Identifier: MIT
// =============================================================
// Adapted from oneccl-v2/examples/split/split.cpp.
#include <mpi.h>

#include <algorithm>
#include <iostream>
#include <sycl/sycl.hpp>
#include <vector>

#include "oneapi/ccl.h"

#if defined(USE_PTI_VIEW)
#include <cstdlib>
#include <mutex>

#include "samples_utils.h"

namespace {
constexpr size_t kBufferSize = 1000;
std::vector<pti_view_record_comms_v2> comms_vector;
std::mutex buffer_mutex;
bool record_error = false;

void ProvideBuffer(unsigned char** buf, size_t* buf_size) {
  *buf = samples_utils::AlignedAlloc<unsigned char>(kBufferSize);
  if (!*buf) {
    std::cerr << "Unable to allocate buffer for PTI tracing\n";
    std::abort();
  }
  *buf_size = kBufferSize;
}

void ParseBuffer(unsigned char* buf, size_t buf_size, size_t valid_buf_size) {
  if (!buf || !buf_size || !valid_buf_size) {
    if (buf) samples_utils::AlignedDealloc(buf);
    return;
  }

  std::lock_guard<std::mutex> lock(buffer_mutex);
  pti_view_record_base* record = nullptr;
  pti_result result;
  while ((result = ptiViewGetNextRecord(buf, valid_buf_size, &record)) !=
         PTI_STATUS_END_OF_BUFFER) {
    if (result != PTI_SUCCESS) {
      std::cerr << "Error retrieving the next PTI record: " << result << '\n';
      record_error = true;
      break;
    }
    if (record->_view_kind != PTI_VIEW_COMMUNICATION) {
      std::cerr << "Unexpected PTI record type: " << record->_view_kind << '\n';
      record_error = true;
      continue;
    }
    comms_vector.push_back(*reinterpret_cast<pti_view_record_comms_v2*>(record));
  }
  samples_utils::AlignedDealloc(buf);
}

bool DumpCollectedRecords(int rank, int split_rank, size_t expected_records) {
  std::lock_guard<std::mutex> lock(buffer_mutex);
  std::cout << "\nMPI rank " << rank << ": " << comms_vector.size() << " communication records\n";
  for (size_t i = 0; i < comms_vector.size(); ++i) {
    std::cout << "\nRecord #" << i + 1 << ":\n";
    samples_utils::DumpRecord(&comms_vector[i]);
    if (comms_vector[i]._end_timestamp <= comms_vector[i]._start_timestamp) {
      std::cerr << "Record #" << i + 1 << " has invalid timestamps\n";
      record_error = true;
    }
    // The first record is from the parent; split sequence IDs start again at 1.
    const size_t expected_sequence = i == 0 ? 1 : i;
    if (comms_vector[i]._sequence_number != expected_sequence) {
      std::cerr << "Record #" << i + 1 << " has sequence number "
                << comms_vector[i]._sequence_number << ", expected " << expected_sequence << '\n';
      record_error = true;
    }
    if (i > 0 && comms_vector[i]._communicator_id != comms_vector[1]._communicator_id) {
      std::cerr << "Record #" << i + 1 << " belongs to an unexpected communicator\n";
      record_error = true;
    }
    const uint64_t expected_parent = i == 0 ? 0 : comms_vector.front()._communicator_id;
    if (comms_vector[i]._communicator_id == 0 ||
        comms_vector[i]._parent_communicator_id != expected_parent ||
        (i > 0 && comms_vector[i]._communicator_id == expected_parent)) {
      std::cerr << "Record #" << i + 1 << " has an invalid parent communicator relationship\n";
      record_error = true;
    }
    const uint64_t expected_rank = static_cast<uint64_t>(i == 0 ? rank : split_rank);
    if (comms_vector[i]._rank != expected_rank) {
      std::cerr << "Record #" << i + 1 << " has rank " << comms_vector[i]._rank << ", expected "
                << expected_rank << '\n';
      record_error = true;
    }
  }
  if (comms_vector.size() != expected_records) {
    std::cerr << "MPI rank " << rank << ": expected " << expected_records
              << " communication records, collected " << comms_vector.size() << '\n';
    record_error = true;
  }
  std::cout.flush();
  return !record_error;
}
}  // namespace
#endif

// This example runs on one node and assigns a device to each MPI rank.
static std::vector<sycl::device> get_gpu_devices() {
  for (const auto& platform : sycl::platform::get_platforms()) {
    if (platform.get_backend() == sycl::backend::ext_oneapi_level_zero) {
      return platform.get_devices(sycl::info::device_type::gpu);
    }
  }
  return {};
}

int main() {
  int rank;
  int world_size;
  int provided;
  constexpr int kCount = 8 * 1024 * 1024;
  constexpr int kIterations = 16;
  constexpr int kSkipReturnCode = PTI_CCL_TEST_SKIP_RETURN_CODE;

  onecclComm_t comm;
  onecclComm_t comm_split;
  onecclUniqueId uid;
  onecclResult_t result;

  MPI_Init_thread(nullptr, nullptr, MPI_THREAD_MULTIPLE, &provided);
  MPI_Comm_rank(MPI_COMM_WORLD, &rank);
  MPI_Comm_size(MPI_COMM_WORLD, &world_size);

#if defined(USE_PTI_VIEW)
  const auto runtime_version = ptiVersion();
  int supports_comms_v2 = runtime_version._major > 1 ||
                          (runtime_version._major == 1 && runtime_version._minor >= 3);
  MPI_Allreduce(MPI_IN_PLACE, &supports_comms_v2, 1, MPI_INT, MPI_MIN, MPI_COMM_WORLD);
  if (!supports_comms_v2) {
    if (rank == 0) {
      std::cerr << "WARNING: Skipping sycl_allreduce_split_test: v2 communication records "
                   "require PTI 1.3 or later on every rank.\n";
    }
    MPI_Finalize();
    return kSkipReturnCode;
  }
#endif

  const auto gpu_devices = get_gpu_devices();
  int gpu_count = static_cast<int>(gpu_devices.size());
  MPI_Allreduce(MPI_IN_PLACE, &gpu_count, 1, MPI_INT, MPI_MIN, MPI_COMM_WORLD);
  const int required_gpu_count = std::max(4, world_size);
  if (gpu_count < required_gpu_count) {
    if (rank == 0) {
      std::cerr << "WARNING: Skipping sycl_allreduce_split_test: requires at least "
                << required_gpu_count << " visible Level-Zero GPUs, found " << gpu_count << ".\n";
    }
    MPI_Finalize();
    return kSkipReturnCode;
  }

#if defined(USE_PTI_VIEW)
  PTI_CHECK_SUCCESS(ptiViewSetCallbacks(ProvideBuffer, ParseBuffer));
#endif

  int ccl_runtime_version = 0;
  if (onecclGetVersion(&ccl_runtime_version) != onecclSuccess) {
    std::cerr << "Failed to query oneCCL runtime version.\n";
    MPI_Abort(MPI_COMM_WORLD, 1);
    return 1;
  }
  MPI_Allreduce(MPI_IN_PLACE, &ccl_runtime_version, 1, MPI_INT, MPI_MIN, MPI_COMM_WORLD);
  if (ccl_runtime_version < ONECCL_VERSION(2022, 3, 0)) {
    if (rank == 0) {
      std::cerr << "WARNING: Skipping sycl_allreduce_split_test: requires oneCCL 2022.3 "
                   "or later on every rank.\n";
    }
    MPI_Finalize();
    return kSkipReturnCode;
  }

#if defined(USE_PTI_VIEW)
  PTI_CHECK_SUCCESS(ptiViewEnable(PTI_VIEW_COMMUNICATION));
#endif

  // Distribute the initialization ID to all ranks.
  if (rank == 0) {
    result = onecclGetUniqueId(&uid);
    if (result != onecclSuccess) {
      std::cerr << "Failed to get communicator ID.\n";
      MPI_Abort(MPI_COMM_WORLD, 1);
      return 1;
    }
  }
  MPI_Bcast(&uid, sizeof(uid), MPI_BYTE, 0, MPI_COMM_WORLD);

  sycl::queue compute_queue(gpu_devices.at(rank), {sycl::property::queue::in_order{},
                                                   sycl::property::queue::enable_profiling{}});
  result = onecclSetDevice(rank);
  if (result != onecclSuccess) {
    std::cerr << "Failed to set device.\n";
    MPI_Abort(MPI_COMM_WORLD, 1);
    return 1;
  }

  result = onecclCommInitRank(&comm, world_size, uid, rank);
  if (result != onecclSuccess) {
    std::cerr << "Failed to initialize communicator.\n";
    MPI_Abort(MPI_COMM_WORLD, 1);
    return 1;
  }

  // Create separate communicators for even and odd ranks.
  result = onecclCommSplit(comm, rank % 2, 0, &comm_split, nullptr);
  if (result != onecclSuccess) {
    std::cerr << "Failed to split communicator.\n";
    MPI_Abort(MPI_COMM_WORLD, 1);
    return 1;
  }

#if defined(USE_PTI_VIEW)
  int split_rank;
  result = onecclCommUserRank(comm_split, &split_rank);
  if (result != onecclSuccess) {
    std::cerr << "Failed to get split communicator rank.\n";
    MPI_Abort(MPI_COMM_WORLD, 1);
    return 1;
  }
#endif

  int* sendbuff = sycl::malloc_device<int>(kCount, compute_queue);
  int* recvbuff = sycl::malloc_device<int>(kCount, compute_queue);
  if (!sendbuff || !recvbuff) {
    std::cerr << "Failed to allocate device buffers.\n";
    MPI_Abort(MPI_COMM_WORLD, 1);
    return 1;
  }
  compute_queue.fill(sendbuff, 0, kCount);

#if defined(USE_PTI_VIEW)
  // Capture the parent's ID without depending on oneCCL's internal ID generation.
  result = onecclAllReduce(sendbuff, recvbuff, kCount, onecclInt, onecclSum, comm, &compute_queue);
  if (result != onecclSuccess) {
    std::cerr << "Parent AllReduce operation failed.\n";
    MPI_Abort(MPI_COMM_WORLD, 1);
    return 1;
  }
  compute_queue.wait();
#endif

  for (int i = 0; i < kIterations; i++) {
    compute_queue.submit([&](sycl::handler& h) {
      h.parallel_for<class compute_kernel_1>(sycl::range<1>(kCount),
                                             [=](sycl::id<1> idx) { sendbuff[idx] += rank + 1; });
    });

    result = onecclAllReduce(sendbuff, recvbuff, kCount, onecclInt, onecclSum, comm_split,
                             &compute_queue);
    if (result != onecclSuccess) {
      std::cerr << "AllReduce operation failed.\n";
      MPI_Abort(MPI_COMM_WORLD, 1);
      return 1;
    }

    compute_queue.submit([&](sycl::handler& h) {
      h.parallel_for<class compute_kernel_2>(
          sycl::range<1>(kCount), [=](sycl::id<1> idx) { sendbuff[idx] = recvbuff[idx] + 10000; });
    });
    compute_queue.wait();
  }

  std::vector<int> sendbuff_host(kCount);
  compute_queue.memcpy(sendbuff_host.data(), sendbuff, kCount * sizeof(int)).wait();
  for (size_t i = 0; i < std::min<size_t>(sendbuff_host.size(), 16); i++) {
    std::cout << sendbuff_host[i] << " ";
  }
  std::cout << std::endl;

#if defined(USE_PTI_VIEW)
  PTI_CHECK_SUCCESS(ptiViewDisable(PTI_VIEW_COMMUNICATION));
  PTI_CHECK_SUCCESS(ptiFlushAllViews());

  // Print each process's records in rank order to keep the output readable.
  bool records_valid = true;
  for (int output_rank = 0; output_rank < world_size; ++output_rank) {
    MPI_Barrier(MPI_COMM_WORLD);
    if (rank == output_rank) {
      records_valid = DumpCollectedRecords(rank, split_rank, kIterations + 1);
    }
  }
  MPI_Barrier(MPI_COMM_WORLD);
#endif

  sycl::free(sendbuff, compute_queue);
  sycl::free(recvbuff, compute_queue);

  result = onecclCommDestroy(comm_split);
  if (result != onecclSuccess) {
    std::cerr << "Destroy split communicator failed.\n";
    MPI_Abort(MPI_COMM_WORLD, 1);
    return 1;
  }
  result = onecclCommDestroy(comm);
  if (result != onecclSuccess) {
    std::cerr << "Destroy communicator failed.\n";
    MPI_Abort(MPI_COMM_WORLD, 1);
    return 1;
  }

  MPI_Finalize();
#if defined(USE_PTI_VIEW)
  return records_valid ? 0 : 1;
#else
  return 0;
#endif
}
