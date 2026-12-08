//==============================================================
// Copyright (C) Intel Corporation
//
// SPDX-License-Identifier: MIT
// =============================================================
#ifndef PC_SAMPLING_H_
#define PC_SAMPLING_H_

#include <cstddef>
#include <cstdint>
#include <iostream>

#include "pti/pti.h"

// Initialize PTI view subsystem required for profiling.
// Must be called before EnablePcSampling().
// Note: This is a temporary requirement which will be removed in future when
//  PC sampling can be enabled without enabling kernel view from the app.
bool InitializeProfilingEnvironment(std::ostream& output = std::cout);

// Enable PC sampling and create a collection handle.
// This corresponds to ptiPcSamplingEnable().
// Must be called before ConfigurePcSampling() and StartPcSamplingCollection().
pti_result EnablePcSampling(std::ostream& output = std::cout);

// Configure PC sampling with device selection and sampling period.
// Parameters:
//   devices: Array of device handles to profile, or nullptr to profile all available devices.
//   device_count: Number of devices in the array, or 0 when devices is nullptr.
//   sampling_period_ns: Sampling period in nanoseconds (e.g., 50000 for 50µs).
// This corresponds to ptiPcSamplingConfigure().
// Optional: skip it to collect with the PTI defaults. When used, it must be called after
// EnablePcSampling() and before StartPcSamplingCollection().
pti_result ConfigurePcSampling(const pti_device_handle_t* devices, size_t device_count,
                               uint32_t sampling_period_ns, std::ostream& output = std::cout);

// Set the collection-buffer size (ptiPcSamplingSetCollectionBufferSize).
// Optional: PTI uses its default size otherwise. A valid PTI_PC_SAMPLING_COLLECTION_BUFFER_SIZE
// environment variable takes precedence; that case is reported but not treated as a failure.
// Must be called after EnablePcSampling() and before StartPcSamplingCollection().
pti_result SetPcSamplingCollectionBufferSize(size_t buffer_size, std::ostream& output = std::cout);

// Query and print the collection-buffer size resolved by PTI.
// Must be called after EnablePcSampling() and before StartPcSamplingCollection().
bool PrintPcSamplingCollectionBufferSize(std::ostream& output = std::cout);

// Start PC sampling collection.
// This corresponds to ptiPcSamplingStartCollection().
// Must be called after EnablePcSampling(). Applies the default configuration when
// ConfigurePcSampling() was not called.
bool StartPcSamplingCollection(std::ostream& output = std::cout);

// Stop PC sampling collection.
// This corresponds to ptiPcSamplingStopCollection().
// Must be called after StartPcSamplingCollection() and before DisablePcSampling().
bool StopPcSamplingCollection(std::ostream& output = std::cout);

// Disable PC sampling and free resources.
// This corresponds to ptiPcSamplingDisable().
// Must be called after StopPcSamplingCollection().
bool DisablePcSampling(std::ostream& output = std::cout);

// Retrieve and print PC sampling data collected during the last sampling session.
// Must be called after StopPcSamplingCollection() and before DisablePcSampling().
// Prints stall reason descriptions, per-device collection statistics, per-kernel
// aggregated stall counts, and per-instruction stall breakdowns.
bool PrintPcSamplingData(std::ostream& output = std::cout);

// Returns true when at least one kernel has sampled instructions.
bool HasObservedPcSamplingKernels();

// Cleanup PTI view subsystem.
// Should be called at the end of the program.
void CleanupProfilingEnvironment(std::ostream& output = std::cout);

void CleanupAfterProfilingFailure();

#endif  // PC_SAMPLING_H_
