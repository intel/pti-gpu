//==============================================================
// Copyright © 2020 Intel Corporation
//
// SPDX-License-Identifier: MIT
// =============================================================

// ISO3DFD: Data Parallel C++ Language Basics Using 3D-Finite-Difference-Wave
// Propagation
//
// ISO3DFD is a finite difference stencil kernel for solving the 3D acoustic
// isotropic wave equation. Kernels in this sample are implemented as 16th order
// in space, 2nd order in time scheme without boundary conditions. Using Data
// Parallel C++, the sample can explicitly run on the GPU and/or CPU to
// calculate a result.  If successful, the output will print the device name
// where the SYCL code ran along with the grid computation metrics - flops
// and effective throughput
//
// For comprehensive instructions regarding SYCL Programming, go to
// https://software.intel.com/en-us/oneapi-programming-guide
// and search based on relevant terms noted in the comments.
//
// SYCL material used in this code sample:
//
// SYCL Queues (including device selectors and exception handlers)
// SYCL Buffers and accessors (communicate data between the host and the
// device)
// SYCL Kernels (including parallel_for function and nd-range<3>
// objects)
// Shared Local Memory (SLM) optimizations (SYCL)
// SYCL Basic synchronization (barrier function)
//
#include "iso3dfd.h"

#include <cctype>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <dpc_common.hpp>
#include <exception>
#include <iostream>
#include <mutex>
#include <stdexcept>
#include <string>
#include <vector>

#include "pti/pti_view.h"
#include "samples_utils.h"

std::mutex global_cout_mtx;

namespace oneapi {}
using namespace oneapi;

// The GPU views need a Level Zero GPU: enable them only if the SYCL device is a GPU
void StartTracing(bool gpu_views) {
  if (gpu_views) {
    PTI_THROW(ptiViewEnable(PTI_VIEW_DEVICE_GPU_KERNEL));
    PTI_THROW(ptiViewEnable(PTI_VIEW_DEVICE_GPU_MEM_COPY));
    PTI_THROW(ptiViewEnable(PTI_VIEW_DEVICE_GPU_MEM_FILL));
  }
  PTI_THROW(ptiViewEnable(PTI_VIEW_RUNTIME_API));
}

void StopTracing(bool gpu_views) {
  if (gpu_views) {
    PTI_THROW(ptiViewDisable(PTI_VIEW_DEVICE_GPU_KERNEL));
    PTI_THROW(ptiViewDisable(PTI_VIEW_DEVICE_GPU_MEM_COPY));
    PTI_THROW(ptiViewDisable(PTI_VIEW_DEVICE_GPU_MEM_FILL));
  }
  PTI_THROW(ptiViewDisable(PTI_VIEW_RUNTIME_API));
}

/*
 * Host-Code
 * Function used for initialization
 */
void Initialize(float* ptr_prev, float* ptr_next, float* ptr_vel, size_t n1,
                size_t n2, size_t n3) {
  {
    const std::lock_guard<std::mutex> cout_lock(global_cout_mtx);
    std::cout << "Initializing ... \n";
  }
  size_t dim2 = n2 * n1;

  for (size_t i = 0; i < n3; i++) {
    for (size_t j = 0; j < n2; j++) {
      size_t offset = i * dim2 + j * n1;
#pragma omp simd
      for (size_t k = 0; k < n1; k++) {
        ptr_prev[offset + k] = 0.0f;
        ptr_next[offset + k] = 0.0f;
        ptr_vel[offset + k] =
            2250000.0f * dt * dt;  // Integration of the v*v and dt*dt
      }
    }
  }
  // Add a source to initial wavefield as an initial condition
  float val = 1.f;
  for (int s = 5; s >= 0; s--) {
    for (size_t i = n3 / 2 - s; i < n3 / 2 + s; i++) {
      for (size_t j = n2 / 4 - s; j < n2 / 4 + s; j++) {
        size_t offset = i * dim2 + j * n1;
        for (size_t k = n1 / 4 - s; k < n1 / 4 + s; k++) {
          ptr_prev[offset + k] = val;
        }
      }
    }
    val *= 10;
  }
}

/*
 * Host-Code
 * OpenMP implementation for single iteration of iso3dfd kernel.
 * This function is used as reference implementation for verification and
 * also to compare performance of OpenMP and SYCL on CPU
 * Additional Details:
 * https://software.intel.com/en-us/articles/eight-optimizations-for-3-dimensional-finite-difference-3dfd-code-with-an-isotropic-iso
 */
void Iso3dfdIteration(float* ptr_next_base, float* ptr_prev_base,
                      float* ptr_vel_base, float* coeff, const size_t n1,
                      const size_t n2, const size_t n3, const size_t n1_block,
                      const size_t n2_block, const size_t n3_block) {
  size_t dimn1n2 = n1 * n2;
  size_t n3End = n3 - kHalfLength;
  size_t n2End = n2 - kHalfLength;
  size_t n1End = n1 - kHalfLength;
  // Distances, in elements, between neighbours in y and in z
  const auto stride_y = static_cast<std::ptrdiff_t>(n1);
  const auto stride_z = static_cast<std::ptrdiff_t>(dimn1n2);

#pragma omp parallel default(shared)
#pragma omp for schedule(static) collapse(3)
  for (size_t bz = kHalfLength; bz < n3End;
       bz += n3_block) {  // start of cache blocking
    for (size_t by = kHalfLength; by < n2End; by += n2_block) {
      for (size_t bx = kHalfLength; bx < n1End; bx += n1_block) {
        size_t izEnd = std::min(bz + n3_block, n3End);
        size_t iyEnd = std::min(by + n2_block, n2End);
        size_t ixEnd = std::min(n1_block, n1End - bx);
        for (size_t iz = bz; iz < izEnd; iz++) {  // start of inner iterations
          for (size_t iy = by; iy < iyEnd; iy++) {
            float* ptr_next = ptr_next_base + iz * dimn1n2 + iy * n1 + bx;
            float* ptr_prev = ptr_prev_base + iz * dimn1n2 + iy * n1 + bx;
            float* ptr_vel = ptr_vel_base + iz * dimn1n2 + iy * n1 + bx;
#pragma omp simd
            for (size_t ix = 0; ix < ixEnd; ix++) {
              float value = 0.0;
              value += ptr_prev[ix] * coeff[0];
              // The neighbours are before and after the point: use signed offsets, so that
              // "point - r" does not wrap around as a size_t.
              const float* point = ptr_prev + ix;
#pragma unroll(kHalfLength)
              for (unsigned int ir = 1; ir <= kHalfLength; ir++) {
                const auto r = static_cast<std::ptrdiff_t>(ir);
                value += coeff[ir] * ((point[r] + point[-r]) +
                                      (point[r * stride_y] + point[-r * stride_y]) +
                                      (point[r * stride_z] + point[-r * stride_z]));
              }
              ptr_next[ix] =
                  2.0f * ptr_prev[ix] - ptr_next[ix] + value * ptr_vel[ix];
            }
          }
        }  // end of inner iterations
      }
    }
  }  // end of cache blocking
}

/*
 * Host-Code
 * Driver function for ISO3DFD OpenMP code
 * Uses ptr_next and ptr_prev as ping-pong buffers to achieve
 * accelerated wave propagation
 */
void Iso3dfd(float* ptr_next, float* ptr_prev, float* ptr_vel, float* coeff,
             const size_t n1, const size_t n2, const size_t n3,
             const unsigned int nreps, const size_t n1_block,
             const size_t n2_block, const size_t n3_block) {
  for (unsigned int it = 0; it < nreps; it += 1) {
    Iso3dfdIteration(ptr_next, ptr_prev, ptr_vel, coeff, n1, n2, n3, n1_block,
                     n2_block, n3_block);

    // here's where boundary conditions and halo exchanges happen
    // Swap previous & next between iterations
    it++;
    if (it < nreps)
      Iso3dfdIteration(ptr_prev, ptr_next, ptr_vel, coeff, n1, n2, n3, n1_block,
                       n2_block, n3_block);
  }  // time loop
}

/*
 * Host-Code
 * Main function to drive the sample application
 */
// Limits of the command-line values. The grid sizes bound the allocation of the 3 grids
// (n1 * n2 * n3 floats each, with the halo), so a bad value cannot ask for an unbounded size.
constexpr size_t kMaxGridSize = 512;       // per dimension, without the halo
constexpr size_t kMaxIterations = 100000;  // time steps

// Parses a whole positive integer in [1, max]; false for any other text (also negative numbers)
static bool ParseBounded(const char* text, size_t max, size_t* value) {
  if (text == nullptr || !std::isdigit(static_cast<unsigned char>(text[0]))) {  // no space, no sign
    return false;
  }
  try {
    size_t end = 0;
    const long long parsed = std::stoll(text, &end);
    if (text[end] != '\0' || parsed < 1 || static_cast<unsigned long long>(parsed) > max) {
      return false;
    }
    *value = static_cast<size_t>(parsed);
    return true;
  } catch (const std::exception&) {
    return false;
  }
}

static int RunSample(int argc, char* argv[]) {
  // Arrays used to update the wavefield, the wave velocity, and a copy of the results for the
  // comparison. std::vector frees them on every return path and on exceptions.
  std::vector<float> prev_buffer;
  std::vector<float> next_buffer;
  std::vector<float> vel_buffer;
  std::vector<float> temp_buffer;

  bool sycl = true;
  bool omp = true;
  bool error = false;
  bool is_gpu = false;  // gpu option
  bool is_cpu = false;  // cpu option
  bool tracing = false;    // PTI views enabled
  bool gpu_views = false;  // GPU views enabled

  size_t n1, n2, n3;
  size_t n1_block, n2_block, n3_block;
  unsigned int num_iterations;

  // Read Input Parameters: each value is checked against its limit before it is used
  size_t iterations = 0;
  if (argc < 8 || !ParseBounded(argv[1], kMaxGridSize, &n1) ||
      !ParseBounded(argv[2], kMaxGridSize, &n2) || !ParseBounded(argv[3], kMaxGridSize, &n3) ||
      !ParseBounded(argv[4], kMaxGridSize, &n1_block) ||
      !ParseBounded(argv[5], kMaxGridSize, &n2_block) ||
      !ParseBounded(argv[6], kMaxGridSize, &n3_block) ||
      !ParseBounded(argv[7], kMaxIterations, &iterations)) {
    std::cerr << "Error: grid and block sizes must be 1.." << kMaxGridSize << ", iterations 1.."
              << kMaxIterations << '\n';
    Usage(argv[0]);
    return 1;
  }
  n1 += 2 * kHalfLength;
  n2 += 2 * kHalfLength;
  n3 += 2 * kHalfLength;
  num_iterations = static_cast<unsigned int>(iterations);

  // Read optional arguments to select version and device
  for (auto arg = 8; arg < argc; arg++) {
    std::string arg_value = argv[arg];
    std::transform(arg_value.begin(), arg_value.end(), arg_value.begin(), ::tolower);

    if (arg_value == "omp") {
      omp = true;
      sycl = false;
    } else if (arg_value == "sycl") {
      omp = false;
      sycl = true;
    } else if (arg_value == "gpu") {
      is_gpu = true;
      is_cpu = false;
    } else if (arg_value == "cpu") {
      is_cpu = true;
      is_gpu = false;
    } else {
      Usage(argv[0]);
      return 1;
    }
  }

  // Validate input sizes for the grid and block dimensions
  if (CheckGridDimension(n1 - 2 * kHalfLength, n2 - 2 * kHalfLength, n3 - 2 * kHalfLength, n1_block,
                         n2_block, n3_block)) {
    Usage(argv[0]);
    return 1;
  }

  // Compute the total size of grid
  size_t nsize = n1 * n2 * n3;

  try {
    prev_buffer.resize(nsize);
    next_buffer.resize(nsize);
    vel_buffer.resize(nsize);
    if (omp && sycl) {
      temp_buffer.resize(nsize);
    }
  } catch (const std::bad_alloc& e) {
    std::cerr << "Error: While attempting to allocate space for grid, caught exception: "
              << e.what() << "." << '\n';
    return 1;
  }
  float* prev_base = prev_buffer.data();
  float* next_base = next_buffer.data();
  float* vel_base = vel_buffer.data();
  float* temp = temp_buffer.data();

  // Tracing starts after the argument checks and the allocations: their errors return before it
  // PTI traces only the SYCL run: the OpenMP-only run does not use PTI
  if (sycl) {
    PTI_THROW(ptiViewSetCallbacks(
        [](auto** buf, auto* buf_size) {
          *buf_size = sizeof(pti_view_record_kernel) * 100;
          void* ptr = ::operator new(*buf_size);
          ptr = std::align(8, sizeof(unsigned char), ptr, *buf_size);
          *buf = reinterpret_cast<unsigned char*>(ptr);
          if (!*buf) {
            std::abort();
          }
          return;
        },
        [](auto* buf, auto buf_size, auto valid_buf_size) {
          if (!buf_size || !valid_buf_size || !buf_size) {
            std::cerr << "Received empty buffer" << '\n';
            ::operator delete(buf);
            return;
          }
          pti_view_record_base* ptr = nullptr;
          while (true) {
            auto buf_status = ptiViewGetNextRecord(buf, valid_buf_size, &ptr);
            const std::lock_guard<std::mutex> cout_lock(global_cout_mtx);
            if (buf_status == pti_result::PTI_STATUS_END_OF_BUFFER) {
              std::cout << "Reached End of buffer" << '\n';
              break;
            }
            if (buf_status != pti_result::PTI_SUCCESS) {
              std::cerr << "Found Error Parsing Records from PTI" << '\n';
              break;
            }
            switch (ptr->_view_kind) {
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
              case pti_view_kind::PTI_VIEW_DEVICE_GPU_MEM_COPY: {
                std::cout << "---------------------------------------------------"
                             "-----------------------------"
                          << '\n';
                std::cout << "Found Memory Record" << '\n';
                samples_utils::DumpRecord(reinterpret_cast<pti_view_record_memory_copy*>(ptr));
                std::cout << "---------------------------------------------------"
                             "-----------------------------"
                          << '\n';
                break;
              }
              case pti_view_kind::PTI_VIEW_DEVICE_GPU_MEM_FILL: {
                std::cout << "---------------------------------------------------"
                             "-----------------------------"
                          << '\n';
                std::cout << "Found Memory Record" << '\n';
                samples_utils::DumpRecord(reinterpret_cast<pti_view_record_memory_fill*>(ptr));
                std::cout << "---------------------------------------------------"
                             "-----------------------------"
                          << '\n';
                break;
              }
              case pti_view_kind::PTI_VIEW_DEVICE_GPU_KERNEL: {
                pti_view_record_kernel* rec = reinterpret_cast<pti_view_record_kernel*>(ptr);
                std::cout << "---------------------------------------------------"
                             "-----------------------------"
                          << '\n';
                std::cout << "Found Kernel Record" << '\n';
                samples_utils::DumpRecord(rec);
                std::cout << "---------------------------------------------------"
                             "-----------------------------"
                          << '\n';
                if (samples_utils::ValidateTimestamps(
                        rec->_sycl_task_begin_timestamp, rec->_sycl_enqk_begin_timestamp,
                        rec->_append_timestamp, rec->_submit_timestamp, rec->_start_timestamp,
                        rec->_end_timestamp) == 0) {
                  std::cout << "------------>     All Monotonic" << std::endl;
                } else {
                  std::cout << "------------>     Something wrong: NOT All monotonic" << std::endl;
                }
                if (rec->_sycl_task_begin_timestamp == 0) {
                  std::cout << "------------>     Something wrong: Sycl Task Begin Time is 0"
                            << std::endl;
                }
                if (rec->_sycl_enqk_begin_timestamp == 0) {
                  std::cout << "------------>     Something wrong: Sycl Enq Launch Kernel Time is 0"
                            << std::endl;
                }
                break;
              }
              default: {
                std::cerr << "This shouldn't happen: " << ptr->_view_kind << '\n';
                break;
              }
            }
          }
          ::operator delete(buf);
        }));
  }

  // Compute coefficients to be used in wavefield update
  float coeff[kHalfLength + 1] = {-3.0548446,   +1.7777778,     -3.1111111e-1,
                                  +7.572087e-2, -1.76767677e-2, +3.480962e-3,
                                  -5.180005e-4, +5.074287e-5,   -2.42812e-6};

  // Apply the DX DY and DZ to coefficients
  coeff[0] = (3.0f * coeff[0]) / (dxyz * dxyz);
  for (unsigned int i = 1; i <= kHalfLength; i++) {
    coeff[i] = coeff[i] / (dxyz * dxyz);
  }

  {
    const std::lock_guard<std::mutex> cout_lock(global_cout_mtx);
    std::cout << "Grid Sizes: " << n1 - 2 * kHalfLength << " "
              << n2 - 2 * kHalfLength << " " << n3 - 2 * kHalfLength << "\n";
    std::cout << "Memory Usage: " << ((3 * nsize * sizeof(float)) / (1024 * 1024))
              << " MB\n";
  }

  // Check if running OpenMP OR Serial version on CPU
  if (omp) {
    {
      const std::lock_guard<std::mutex> cout_lock(global_cout_mtx);
#if defined(_OPENMP)
      std::cout << " ***** Running OpenMP variant *****\n";
#else
      std::cout << " ***** Running C++ Serial variant *****\n";
#endif
    }

    // Initialize arrays and introduce initial conditions (source)
    Initialize(prev_base, next_base, vel_base, n1, n2, n3);

    // Start timer
    dpc_common::TimeInterval t_ser;
    // Invoke the driver function to perform 3D wave propagation
    // using OpenMP/Serial version
    Iso3dfd(next_base, prev_base, vel_base, coeff, n1, n2, n3, num_iterations,
            n1_block, n2_block, n3_block);

    // End timer
    PrintStats(t_ser.Elapsed() * 1e3, n1, n2, n3, num_iterations);
  }

  // Check if running both OpenMP/Serial and SYCL version
  // Keeping a copy of output buffer from OpenMP version
  // for comparison
  if (omp && sycl) {
    if (num_iterations % 2)
      memcpy(temp, next_base, nsize * sizeof(float));
    else
      memcpy(temp, prev_base, nsize * sizeof(float));
  }

  // Check if running SYCL version
  if (sycl) {
    try {
      {
        const std::lock_guard<std::mutex> cout_lock(global_cout_mtx);
        std::cout << " ***** Running SYCL variant *****\n";
      }
      // Initialize arrays and introduce initial conditions (source)
      Initialize(prev_base, next_base, vel_base, n1, n2, n3);

      // Select the device by its type, not by a pattern in its name: a CPU name can
      // have the GPU pattern in it (for example "12th Gen Intel(R) Core(TM)").
      // gpu or cpu: only that device type. No option: the default selector, which
      // prefers a GPU and falls back to the CPU.
      sycl::device dev;
      if (is_gpu) {
        dev = sycl::device(sycl::gpu_selector_v);
      } else if (is_cpu) {
        dev = sycl::device(sycl::cpu_selector_v);
      } else {
        dev = sycl::device(sycl::default_selector_v);
      }
      queue q(dev);
      gpu_views = dev.is_gpu();
      StartTracing(gpu_views);
      tracing = true;

      // Validate if the block sizes selected are
      // within range for the selected SYCL device
      if (CheckBlockDimension(q, n1_block, n2_block)) {
        Usage(argv[0]);
        throw std::invalid_argument("block sizes out of range for the device");
      }

      // Start timer
      dpc_common::TimeInterval t_dpc;

      // Invoke the driver function to perform 3D wave propagation
      // using SYCL version on the selected device
      Iso3dfdDevice(q, next_base, prev_base, vel_base, coeff, n1, n2, n3,
                    n1_block, n2_block, n3_block, n3 - kHalfLength,
                    num_iterations);
      // Wait for the commands to complete. Enforce synchronization on the command
      // queue
      q.wait_and_throw();

      // End timer
      PrintStats(t_dpc.Elapsed() * 1e3, n1, n2, n3, num_iterations);
    } catch (const sycl::exception &e) {
      error = true;
      std::cerr << "Error: Exception while executing SYCL " << e.what() << '\n';
      std::cerr << "\tError code: " << e.code().value()
                << "\n\tCategory: " << e.category().name()
                << "\n\tMessage: " << e.code().message() << '\n';
    } catch (const std::exception &e) {
      error = true;
      std::cerr << "Error: Exception caught " << e.what() << '\n';
    } catch (...) {
      error = true;
      std::cerr << "Error: Unknown exception caught." << '\n';
    }
  }

  // If running both OpenMP/Serial and SYCL version
  // Comparing results (not after a failed SYCL run: a match must not hide the error)
  if (omp && sycl && !error) {
    if (num_iterations % 2) {
      error = WithinEpsilon(next_base, temp, n1, n2, n3, kHalfLength, 0, 0.1f);
    } else {
      error = WithinEpsilon(prev_base, temp, n1, n2, n3, kHalfLength, 0, 0.1f);
    }
    if (error) {
      std::cerr << "Final wavefields from SYCL device and CPU are not "
                << "equivalent: Fail\n";
    } else {
      const std::lock_guard<std::mutex> cout_lock(global_cout_mtx);
      std::cout << "Final wavefields from SYCL device and CPU are equivalent:"
                << " Success\n";
    }
    {
      const std::lock_guard<std::mutex> cout_lock(global_cout_mtx);
      std::cout << "--------------------------------------\n";
    }
  }

  if (tracing) {
    StopTracing(gpu_views);
    PTI_THROW(ptiFlushAllViews());
  }

  return error ? 1 : 0;
}

int main(int argc, char* argv[]) {
  try {
    return RunSample(argc, argv);
  } catch (const sycl::exception& e) {
    std::fprintf(stderr, "Error: SYCL exception: %s\n", e.what());
  } catch (const std::exception& e) {
    std::fprintf(stderr, "Error: exception: %s\n", e.what());
  } catch (...) {
    std::fputs("Error: unknown exception\n", stderr);
  }
  return EXIT_FAILURE;
}
