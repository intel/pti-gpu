//==============================================================
// Copyright (C) Intel Corporation
//
// SPDX-License-Identifier: MIT
// =============================================================

// Test case: Split the same communicator twice with overlapping color values
// This reproduces the issue found in TorchComms DeviceMeshTest
#include "oneapi/ccl.h"

#include <algorithm>
#include <iostream>
#include <mpi.h>
#include <sycl/sycl.hpp>
#include <vector>

#if defined(USE_PTI_VIEW)
#include <cstdlib>
#include <mutex>

#include "samples_utils.h"

namespace {
constexpr size_t kBufferSize = 1000;
constexpr size_t kExpectedCommsRecords = 2;  // One TP and one DP AllReduce.
std::vector<pti_view_record_comms_v2> comms_vector;
std::mutex buffer_mutex;
bool record_error = false;

void CheckPti(pti_result result, const char *operation, int rank) {
    if (result != PTI_SUCCESS) {
        std::cerr << "[Rank " << rank << "] PTI call " << operation
                  << " failed: " << ptiResultTypeToString(result) << '\n';
        MPI_Abort(MPI_COMM_WORLD, 1);
        std::abort();
    }
}

void ProvideBuffer(unsigned char **buf, size_t *buf_size) {
    *buf = samples_utils::AlignedAlloc<unsigned char>(kBufferSize);
    if (!*buf) {
        std::cerr << "Unable to allocate buffer for PTI tracing\n";
        MPI_Abort(MPI_COMM_WORLD, 1);
        std::abort();
    }
    *buf_size = kBufferSize;
}

void ParseBuffer(unsigned char *buf, size_t buf_size, size_t valid_buf_size) {
    if (!buf || !buf_size || !valid_buf_size) {
        if (buf) samples_utils::AlignedDealloc(buf);
        return;
    }

    std::lock_guard<std::mutex> lock(buffer_mutex);
    pti_view_record_base *record = nullptr;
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
        comms_vector.push_back(*reinterpret_cast<pti_view_record_comms_v2 *>(record));
    }
    samples_utils::AlignedDealloc(buf);
}

bool DumpCollectedRecords(int rank) {
    std::lock_guard<std::mutex> lock(buffer_mutex);
    std::cout << "\nMPI rank " << rank << ": " << comms_vector.size()
              << " communication records\n";
    for (size_t i = 0; i < comms_vector.size(); ++i) {
        std::cout << "\nRecord #" << i + 1 << ":\n";
        samples_utils::DumpRecord(&comms_vector[i]);
    }
    if (comms_vector.size() != kExpectedCommsRecords) {
        std::cerr << "MPI rank " << rank << ": expected " << kExpectedCommsRecords
                  << " communication records, collected " << comms_vector.size() << '\n';
        record_error = true;
    }
    std::cout.flush();
    return !record_error;
}
}  // namespace
#endif

// This example runs on one node and assigns a GPU to each MPI rank.
static std::vector<sycl::device> get_gpu_devices() {
    for (const auto &platform : sycl::platform::get_platforms()) {
        if (platform.get_backend() == sycl::backend::ext_oneapi_level_zero) {
            return platform.get_devices(sycl::info::device_type::gpu);
        }
    }
    return {};
}

static bool ValidateReduction(const std::vector<int> &values, int expected,
                              const char *communicator, int rank) {
    const auto mismatch = std::find_if(values.begin(), values.end(),
                                      [expected](int value) { return value != expected; });
    if (mismatch == values.end()) {
        return true;
    }
    std::cerr << "[Rank " << rank << "] " << communicator
              << " AllReduce mismatch at element " << (mismatch - values.begin())
              << ": expected " << expected << ", got " << *mismatch << '\n';
    return false;
}

int main() {
    int rank;
    int world_size;
    int version;
    int provided;
    int reductions_valid = 1;
    int records_valid = 1;

    onecclComm_t global_comm;
    onecclComm_t tp_comm;  // Tensor Parallel communicator
    onecclComm_t dp_comm;  // Data Parallel communicator
    onecclUniqueId uid;
    onecclResult_t result;

    MPI_Init_thread(nullptr, nullptr, MPI_THREAD_MULTIPLE, &provided);
    MPI_Comm_rank(MPI_COMM_WORLD, &rank);
    MPI_Comm_size(MPI_COMM_WORLD, &world_size);

    result = onecclGetVersion(&version);
    if (result != onecclSuccess) {
        std::cerr << "[Rank " << rank << "] Failed to query oneCCL version.\n";
        MPI_Abort(MPI_COMM_WORLD, 1);
        return 1;
    }
    std::cout << "oneCCL version: " << version << std::endl;

    if (world_size != 8) {
        if (rank == 0) {
            std::cerr << "This test requires exactly 8 ranks. Got " << world_size << std::endl;
        }
        MPI_Finalize();
        return 1;
    }

    const auto gpu_devices = get_gpu_devices();
    int gpu_count = static_cast<int>(gpu_devices.size());
    MPI_Allreduce(MPI_IN_PLACE, &gpu_count, 1, MPI_INT, MPI_MIN, MPI_COMM_WORLD);
    if (gpu_count < world_size) {
        if (rank == 0) {
            std::cerr << "WARNING: Skipping test_multiple_split_2: requires "
                      << world_size << " visible Level-Zero GPUs per rank; "
                      << "minimum found: " << gpu_count << '\n';
        }
        MPI_Finalize();
        return PTI_CCL_TEST_SKIP_RETURN_CODE;
    }

#if defined(USE_PTI_VIEW)
    const auto runtime_version = ptiVersion();
    int supports_comms_v2 = runtime_version._major > 1 ||
                           (runtime_version._major == 1 && runtime_version._minor >= 3);
    MPI_Allreduce(MPI_IN_PLACE, &supports_comms_v2, 1, MPI_INT, MPI_MIN, MPI_COMM_WORLD);
    if (!supports_comms_v2) {
        if (rank == 0) {
            std::cerr << "WARNING: Skipping test_multiple_split_2: v2 communication records "
                         "require PTI 1.3 or later on every rank.\n";
        }
        MPI_Finalize();
        return PTI_CCL_TEST_SKIP_RETURN_CODE;
    }
    CheckPti(ptiViewSetCallbacks(ProvideBuffer, ParseBuffer), "ptiViewSetCallbacks", rank);
    CheckPti(ptiViewEnable(PTI_VIEW_COMMUNICATION), "ptiViewEnable", rank);
#endif

    if (rank == 0) {
        result = onecclGetUniqueId(&uid);
        if (result != onecclSuccess) {
            std::cerr << "[Rank " << rank << "] Failed to get communicator ID.\n";
            MPI_Abort(MPI_COMM_WORLD, 1);
            return 1;
        }
    }
    MPI_Bcast(&uid, sizeof(uid), MPI_BYTE, 0, MPI_COMM_WORLD);

    sycl::queue compute_queue(gpu_devices.at(rank),
                              {sycl::property::queue::in_order{},
                               sycl::property::queue::enable_profiling{}});
    std::cout << "[Rank " << rank << "] Queue created\n" << std::flush;

    result = onecclSetDevice(rank);
    std::cout << "[Rank " << rank << "] Device set, result=" << result << "\n" << std::flush;
    if (result != onecclSuccess) {
        std::cerr << "[Rank " << rank << "] Failed to set device.\n";
        MPI_Abort(MPI_COMM_WORLD, 1);
        return 1;
    }

    // Initialize global communicator
    result = onecclCommInitRank(&global_comm, world_size, uid, rank);
    if (result != onecclSuccess) {
        std::cerr << "[Rank " << rank << "] Failed to initialize global communicator.\n";
        MPI_Abort(MPI_COMM_WORLD, 1);
        return 1;
    }
    std::cout << "[Rank " << rank << "] Global communicator initialized\n";

    // Simulate DeviceMeshTest.test_2_d_parallel:
    // TP groups: [0,1,2,3] and [4,5,6,7]
    // DP groups: [0,4], [1,5], [2,6], [3,7]
    
    // First split: Create TP communicators
    // Ranks 0-3: color=0 (min of [0,1,2,3])
    // Ranks 4-7: color=4 (min of [4,5,6,7])
    int tp_color = (rank < 4) ? 0 : 4;
    int tp_key = rank % 4;  // Position within TP group
    
    std::cout << "[Rank " << rank << "] First split (TP): color=" << tp_color 
              << ", key=" << tp_key << std::endl;
    
    result = onecclCommSplit(global_comm, tp_color, tp_key, &tp_comm, nullptr);
    if (result != onecclSuccess) {
        std::cerr << "[Rank " << rank << "] Failed to create TP communicator. Error: " 
                  << result << std::endl;
        MPI_Abort(MPI_COMM_WORLD, 1);
        return 1;
    }
    std::cout << "[Rank " << rank << "] TP communicator created successfully\n";

    // Second split: Create DP communicators from the SAME global_comm
    // Rank 0: group [0,4], color=0 (min)
    // Rank 1: group [1,5], color=1 (min)
    // Rank 2: group [2,6], color=2 (min)
    // Rank 3: group [3,7], color=3 (min)
    // Rank 4: group [0,4], color=0 (min)
    // Rank 5: group [1,5], color=1 (min)
    // etc.
    
    int dp_color = rank % 4;  // 0, 1, 2, 3, 0, 1, 2, 3
    int dp_key = rank / 4;    // Position within DP group (0 or 1)
    
    std::cout << "[Rank " << rank << "] Second split (DP): color=" << dp_color 
              << ", key=" << dp_key << std::endl;
    
    // THIS IS WHERE THE BUG HAPPENS: oneCCL may reject this because
    // color values 0,1,2,3 overlap with the first split's color values
    result = onecclCommSplit(global_comm, dp_color, dp_key, &dp_comm, nullptr);
    if (result != onecclSuccess) {
        std::cerr << "[Rank " << rank << "] Failed to create DP communicator. Error: " 
                  << result << std::endl;
        std::cerr << "[Rank " << rank << "] ERROR: oneCCL rejected second split with overlapping color!\n";
        MPI_Abort(MPI_COMM_WORLD, 1);
        return 1;
    }
    std::cout << "[Rank " << rank << "] DP communicator created successfully\n";

    // Test that both communicators work
    constexpr int kCount = 1024;
    int *sendbuff = static_cast<int *>(
        sycl::malloc_device(kCount * sizeof(int), compute_queue));
    int *recvbuff = static_cast<int *>(
        sycl::malloc_device(kCount * sizeof(int), compute_queue));

    // Initialize sendbuff
    compute_queue.submit([&](sycl::handler &h) {
        h.parallel_for<class init_kernel>(
            sycl::range<1>(kCount),
            [=](sycl::id<1> idx) { sendbuff[idx] = rank; });
    }).wait();

    // Test TP communicator (should have 4 ranks per group)
    result = onecclAllReduce(sendbuff, recvbuff, kCount, onecclInt, onecclSum,
                            tp_comm, &compute_queue);
    if (result != onecclSuccess) {
        std::cerr << "[Rank " << rank << "] AllReduce on TP comm failed\n";
        MPI_Abort(MPI_COMM_WORLD, 1);
        return 1;
    }
    compute_queue.wait();

    std::vector<int> tp_result(kCount);
    compute_queue.memcpy(tp_result.data(), recvbuff, kCount * sizeof(int)).wait();
    
    int expected_tp_sum = (rank < 4) ? (0+1+2+3) : (4+5+6+7);
    std::cout << "[Rank " << rank << "] TP AllReduce result: " << tp_result[0] 
              << " (expected: " << expected_tp_sum << ")\n";
    reductions_valid = ValidateReduction(tp_result, expected_tp_sum, "TP", rank);

    // Test DP communicator (should have 2 ranks per group)
    compute_queue.submit([&](sycl::handler &h) {
        h.parallel_for<class reinit_kernel>(
            sycl::range<1>(kCount),
            [=](sycl::id<1> idx) { sendbuff[idx] = rank; });
    }).wait();

    result = onecclAllReduce(sendbuff, recvbuff, kCount, onecclInt, onecclSum,
                            dp_comm, &compute_queue);
    if (result != onecclSuccess) {
        std::cerr << "[Rank " << rank << "] AllReduce on DP comm failed\n";
        MPI_Abort(MPI_COMM_WORLD, 1);
        return 1;
    }
    compute_queue.wait();

    std::vector<int> dp_result(kCount);
    compute_queue.memcpy(dp_result.data(), recvbuff, kCount * sizeof(int)).wait();
    
    int expected_dp_sum = 2 * (rank % 4) + 4;  // Sum of ranks c and c + 4 in each DP group.
    std::cout << "[Rank " << rank << "] DP AllReduce result: " << dp_result[0] 
              << " (expected: " << expected_dp_sum << ")\n";
    if (!ValidateReduction(dp_result, expected_dp_sum, "DP", rank)) {
        reductions_valid = 0;
    }

#if defined(USE_PTI_VIEW)
    CheckPti(ptiViewDisable(PTI_VIEW_COMMUNICATION), "ptiViewDisable", rank);
    CheckPti(ptiFlushAllViews(), "ptiFlushAllViews", rank);

    // Print complete record dumps in MPI rank order.
    for (int output_rank = 0; output_rank < world_size; ++output_rank) {
        MPI_Barrier(MPI_COMM_WORLD);
        if (rank == output_rank) {
            records_valid = DumpCollectedRecords(rank);
        }
    }
#endif

    int test_valid = reductions_valid && records_valid;
    MPI_Allreduce(MPI_IN_PLACE, &test_valid, 1, MPI_INT, MPI_MIN, MPI_COMM_WORLD);

    // Cleanup
    sycl::free(sendbuff, compute_queue);
    sycl::free(recvbuff, compute_queue);

    result = onecclCommDestroy(dp_comm);
    if (result != onecclSuccess) {
        std::cerr << "[Rank " << rank << "] Destroy DP comm failed\n";
        MPI_Abort(MPI_COMM_WORLD, 1);
        return 1;
    }

    result = onecclCommDestroy(tp_comm);
    if (result != onecclSuccess) {
        std::cerr << "[Rank " << rank << "] Destroy TP comm failed\n";
        MPI_Abort(MPI_COMM_WORLD, 1);
        return 1;
    }

    result = onecclCommDestroy(global_comm);
    if (result != onecclSuccess) {
        std::cerr << "[Rank " << rank << "] Destroy global comm failed\n";
        MPI_Abort(MPI_COMM_WORLD, 1);
        return 1;
    }

    if (rank == 0 && test_valid) {
        std::cout << "\n========================================\n";
        std::cout << "TEST PASSED: Multiple splits with overlapping colors work!\n";
        std::cout << "========================================\n";
    }

    MPI_Finalize();
    return test_valid ? 0 : 1;
}

 
