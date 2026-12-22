==============
What's New
==============

Version 1.3.0
---------------

*Current release*

**Updates in this release:**

* Add the ``PTI_VIEW_SYCL_API`` view for SYCL host operations: ``queue.submit()`` and the queue shortcuts, queue and event waits, barriers, host tasks, ``memcpy``, ``memset``, ``fill`` and ``prefetch``, and the internal waits of the SYCL runtime (for a buffer write-back or a host accessor). Enable it with ``ptiViewEnable(PTI_VIEW_SYCL_API)``. Its records are ``pti_view_record_api`` with ``_api_group`` = ``PTI_API_GROUP_SYCL`` and ``_api_id`` from the new ``pti_api_id_sycl`` enum (``pti_sycl_api_ids.h``); ``ptiViewGetApiIdName`` returns their names. A SYCL record has the correlation ID of a Level Zero call inside it, the same ID as the Unified Runtime record of ``PTI_VIEW_RUNTIME_API`` and the GPU records of that call.
* Add ``ptiViewSetApiReportDepth`` and ``ptiViewGetApiReportDepth`` to report only the outermost API levels of each call stack (SYCL, Unified Runtime, Level Zero), for less reporting overhead and smaller traces. GPU records stay linked to the reported API records by correlation ID. The depth is a global setting, kept across profiling sessions.
* Extend ``pti_view_record_comms`` with parent communicator ID, communicator-local rank, and sequence number in the new ``pti_view_record_comms_v2`` structure, now emitted for ``PTI_VIEW_COMMUNICATION``. The legacy record fields retain their layout; applications reading the new fields require PTI 1.3 or later.
* **Behavior change:** ``ptiViewEnable(PTI_VIEW_COMMUNICATION)`` now returns the new ``PTI_ERROR_COLLECTOR_UNAVAILABLE`` result code and logs a descriptive warning when ``INTEL_LIBITTNOTIFY64`` selects another collector, the configured collector path does not exist, a bare collector name cannot be identified among loaded modules, or collector configuration fails. Previously, enabling the view returned ``PTI_SUCCESS`` even though PTI could not collect communication records. Callers that require successful enablement, including the oneCCL tracing samples, now fail at enablement. API signatures and the ABI are unchanged.
* Implement ``ptiPcSamplingQueryCollectionBufferSize`` and ``ptiPcSamplingSetCollectionBufferSize`` to query and configure the PC Sampling collection buffer. Sizes must be multiples of 64 bytes from 64 bytes through 64 MiB. The ``PTI_PC_SAMPLING_COLLECTION_BUFFER_SIZE`` environment variable overrides the API setting when valid; in that case, the setter returns ``PTI_WARN_PC_SAMPLING_BUFFER_SIZE_OVERRIDDEN_BY_ENV``.
* Extend the ``pti_view_record_kernel_v2`` record with the launch geometry and the resources of the kernel, defined as the new ``pti_view_record_kernel_v3`` record structure, which ``PTI_VIEW_DEVICE_GPU_KERNEL`` now emits. The new fields are the work-group count and size of the launch, the largest sub-group size, the static and dynamic local memory per work-group (their sum is the total local memory of one work-group; for now the static field holds the total the driver allocates, including dynamic local memory, and the dynamic field is 0), the private and spill memory per hardware thread, and the general registers allocated to each hardware thread by the kernel's GRF mode (not the number of registers the kernel uses). Launches that do not pass a work-group size report the size from the last traced ``zeKernelSetGroupSize`` or ``zeCommandListAppendLaunchKernelWithArguments`` call for the kernel, or the size the kernel requires; otherwise the size is 0. The previous records remain compatible with the new one.
* Fix a crash in ``zeCommandListAppendLaunchKernelIndirect``: PTI read the group count from the launch arguments buffer on the host, which is usually device memory. Kernel records of indirect launches now report a group count of 0.
* Extend the ``pti_view_record_memory_copy_p2p_v2`` record with the handle and UUID of the device that executed the copy, defined as the new ``pti_view_record_memory_copy_p2p_v3`` record structure, which ``PTI_VIEW_DEVICE_GPU_MEM_COPY_P2P`` now emits. That is the device of the queue the copy was submitted to: the destination device when it pulls the data from its peer, and the source device when it pushes them. The ``_engine_ordinal`` and ``_engine_index`` fields refer to the same device; their documentation said the source device before. The previous records remain compatible with the new one.
* Report GPU operation records for the Level Zero ``zeCommandListAppendMemoryCopyWithParameters``, ``zeCommandListAppendMemoryFillWithParameters`` and ``zeCommandListImmediateAppendCommandListsWithParameters`` APIs.
* **Behavior change:** Add ``zeCommandListAppendMemoryCopyWithParameters``, ``zeCommandListAppendMemoryFillWithParameters``, ``zeCommandListImmediateAppendCommandListsWithParameters`` and ``zeCommandListAppendGraphExt`` to the ``PTI_API_CLASS_GPU_OPERATION_CORE`` API class. Applications that enable this class with ``ptiViewEnableDriverApiClass`` now receive ``PTI_VIEW_DRIVER_API`` records for these calls.
* **Behavior change:** ``_device_handle`` in ``PTI_VIEW_DEVICE_GPU_MEM_COPY`` and ``PTI_VIEW_DEVICE_GPU_MEM_FILL`` records now reports the device that executed the operation, matching its documentation in ``pti_view.h``. Previously it reported the device of the source allocation (or fill pattern), which was ``nullptr`` when that pointer resided in host memory.
* **Behavior change:** ``_device_uuid`` and ``_pci_address`` in ``PTI_VIEW_DEVICE_GPU_MEM_COPY`` and ``PTI_VIEW_DEVICE_GPU_MEM_FILL`` records now name the device that executed the operation, the same device as ``_device_handle``, ``_engine_ordinal`` and ``_engine_index``. Previously they named the device of the source or destination memory, all zeros for a fill of host memory, so a copy or fill that a device runs on another device's memory was attributed to the device that owns the memory.
* **Behavior change:** ``_thread_id`` in ``PTI_VIEW_RUNTIME_API`` records of ``urUSMDeviceAlloc``, ``urUSMHostAlloc`` and ``urUSMSharedAlloc`` now reports the thread that made the call, as in every other API record. Previously it was 0 for these calls and for any other Unified Runtime memory call that appended no GPU operation.
* Fix a hang with Level Zero image copies in local collection mode: their signal events were never signaled. Also fix an abort when an image created before tracing started is destroyed while tracing.
* Enable PC Sampling on CRI.
* Bound the memory that MetricsScope uses for collected data. ``ptiMetricsScopeSetCollectionBufferSize`` now sets a limit per device: when a device's collection buffer is full, the oldest stored records are overwritten, in the order in which PTI processes kernel completions. Previously PTI allocated another buffer each time one filled up. **Behavior change:** the default size, used when ``ptiMetricsScopeSetCollectionBufferSize`` is not called, is now about 1 MB per device, which holds about 1000 kernels on Intel(R) Data Center GPU Max Series; previously the default of 2048 bytes was the size of each of an unlimited number of buffers. The new ``ptiMetricsScopeCalculateMetrics2`` API calculates like ``ptiMetricsScopeCalculateMetrics`` and also reports how many records were lost on the buffer's device during the last collection. ``ptiMetricsScopeQueryCollectionBufferSize`` no longer limits the scope count to 10000; the estimate is capped at 1 GB, the maximum buffer size.
* **Behavior change:** each ``ptiMetricsScopeStartCollection`` now begins a new collection and clears the data of the previous one, and so does ``ptiMetricsScopeConfigure``. Call ``ptiMetricsScopeCalculateMetrics`` after each ``ptiMetricsScopeStopCollection``; PTI logs a warning when a start discards data that was never calculated. MetricsScope keeps one collection buffer per profiled device, created at start, so a buffer can hold 0 records and ``ptiMetricsScopeGetCollectionBuffersCount`` returns the number of profiled devices, not the number of devices with data; a buffer always holds at least 1 record. ``ptiMetricsScopeCalculateMetrics`` on an empty buffer returns the new ``PTI_WARN_METRICS_SCOPE_EMPTY_BUFFER`` warning, or ``PTI_ERROR_METRICS_ENABLE_FAILED`` if collection could not start on the device. ``ptiMetricsScopeGetCollectionBuffersCount``, ``ptiMetricsScopeGetCollectionBuffer``, ``ptiMetricsScopeGetCollectionBufferProperties``, ``ptiMetricsScopeQueryMetricsBufferSize`` and the Calculate functions return the new ``PTI_ERROR_METRICS_SCOPE_COLLECTION_NOT_STOPPED`` result code while a collection is active; ``ptiMetricsScopeGetCollectionBuffersCount`` previously returned ``PTI_ERROR_METRICS_COLLECTION_NOT_DISABLED``. ``ptiMetricsScopeGetCollectionBuffer`` returns an opaque handle that must not be dereferenced and is valid until the next start, configure or disable.
* Fix ``_kernel_name`` in MetricsScope records becoming invalid before ``ptiMetricsScopeDisable``, and a process abort when a collection buffer held more than 10000 records.
* **Behavior change:** The ``QueryBeginTime`` timestamp of time-based metric samples returned by ``ptiMetricsGetCalculatedData`` is now reported in the same clock as PTI View records (the clock set with ``ptiViewSetTimestampCallback``, real time by default), so samples can be placed on one timeline with kernels and API calls. Previously it was the raw GPU timer value. Code that converted this timestamp to host time itself must be updated.
* Improve the diagnostics of MetricsScope when it cannot start collection on a device: the warning now names the failing Level Zero call and its result.

Version 1.2.0
---------------

**Updates in this release:**

* Add the new ``ptiMetricsEnable`` and ``ptiMetricsDisable`` APIs, which enable metrics collection at runtime and remove the need to set the ``ZET_ENABLE_METRICS=1`` environment variable before the process starts. Calls are reference counted per device and must be matched. ``ptiMetricsEnable`` returns the new ``PTI_ERROR_METRICS_RUNTIME_ENABLE_UNSUPPORTED`` result code when the installed driver does not support runtime enabling, in which case the environment variable is still required; other driver failures of both APIs are reported as ``PTI_ERROR_DRIVER``. The new ``PTI_ERROR_METRICS_ENABLE_FAILED`` result code is also added, for metrics that could not be enabled on all devices.
* Make ``ptiPcSamplingConfigure`` optional. If it is not called, ``ptiPcSamplingStartCollection`` applies the default configuration (the first device that supports PC sampling, sampling period of 100000 ns). Configuration failures are now reported with the new ``PTI_ERROR_PC_SAMPLING_CONFIGURATION_FAIL`` result code; ``PTI_ERROR_PC_SAMPLING_NOT_CONFIGURED`` is kept for backward compatibility.
* **Behavior change:** ``libpti_view.so`` now registers itself as the ITT collector at load time, so oneCCL communication tracing works without extra environment setup. When ``INTEL_LIBITTNOTIFY64`` is unset, a static initializer sets it to the absolute path of ``libpti_view.so`` before ``main()``. As a result, ITT is loaded in every process that loads ``libpti_view.so``, even if ``PTI_VIEW_COMMUNICATION`` is never enabled, and child processes (for example ``torchrun`` or ``mpirun`` workers) inherit the variable. To opt out, set the variable to another collector before the process starts; PTI then leaves it unchanged and disables its own oneCCL tracing. See :doc:`knownissues`.
* Significantly reduce tracing overhead for Level Zero native graph execution (about 40% lower in internal measurements) by gathering the timestamps of the whole graph in one batched submission and removing an unnecessary wait on in-order command lists. The first graph execution under device tracing is still slow; see :doc:`knownissues`.
* **Behavior change:** Add ``zeCommandQueueExecuteCommandLists`` to the ``PTI_API_CLASS_GPU_OPERATION_CORE`` API class, covering applications that submit work through non-immediate command lists. Applications that enable this class with ``ptiViewEnableDriverApiClass`` now receive additional ``PTI_VIEW_DRIVER_API`` records (and the associated overhead) for these calls.
* **Behavior change:** ``ptiViewOverheadKindToString`` now returns ``"Instrumentation"`` for ``PTI_VIEW_OVERHEAD_KIND_TIME`` (previously ``"BUFFER_TIME"``). Code that compares the returned string must be updated; compare the enum value where possible.
* Fix a stale external correlation ID being reported alongside the live one when an ID is popped inside a ``ptiCallback`` subscriber callback.
* Fix duplicate kernel records when tracing Level Zero graph creation with compute-runtime 26.31 and later.
* Add build support for the open-source DPC++/DPCLang compiler (DPC++ 7.0), Rocky Linux 8, and building PTI as a CMake subproject, and fix compilation errors with the Intel oneAPI Compiler 2026.2.

Version 1.1.0
---------------

**Updates in this release:**

* Add support for on-demand profiling of Level Zero native graphs, validated on Intel(R) Arc(TM) B-Series (BMG) with a single GPU. Requires Intel oneAPI DPC++/C++ Compiler 2026.1.1 and compute-runtime 1.15.39122+12 or newer.
* Update to Level Zero Loader version 1.32.0 and add the new Level Zero graph and SYCL Unified Runtime API IDs to ``pti_driver_levelzero_api_ids.h`` and ``pti_runtime_sycl_api_ids.h``.
* Intern kernel names to avoid unbounded memory growth in applications that launch many kernels.
* Keep demangled kernel names in aggregated ``ptiPcSampling`` results.
* Fix a data race on the buffer handoff between the thread producing records and the thread delivering buffers to the user.
* Remove the obsolete bridge kernel GPU tracing path; the ``PTI_FORCE_BRIDGE_COMMANDS`` environment variable no longer has any effect.
* Fix loading the PTI core library from the Python wheel: the dependencies it cannot find through its own RPATH are now pre-loaded by the PTI interface library. Fix builds with Intel oneAPI Compiler 2025.x and 2026.0.

Version 1.0.1
---------------

**Updates in this release:**

* Document that ``ptiPcSamplingEnable`` returns ``PTI_ERROR_PC_SAMPLING_UNSUPPORTED`` when PC sampling is not supported on the system.
* Fix undefined symbols when running with LTS drivers on Intel(R) Data Center GPU Max Series: Level Zero symbols newer than loader version 1.14.0 are loaded dynamically.
* Fix a crash on Windows when the PTI library is unloaded.
* Fix builds with newer Level Zero Loader headers and MSVC Debug builds, and reconfigure the build when the ``VERSION`` file changes.

Version 1.0.0
---------------

**Updates in this release:**

* Declare the ``ptiView`` API stable for the 1.0 release, with fixed 4-byte enum sizes for a stable ABI.
* Extend the ``pti_view_record_kernel``, ``pti_view_record_memory_copy``, ``pti_view_record_memory_copy_p2p``, and ``pti_view_record_memory_fill`` records with new device handle and engine (ordinal and index) fields, defined as the new ``_v2`` record structures ``pti_view_record_kernel_v2``, ``pti_view_record_memory_copy_v2``, ``pti_view_record_memory_copy_p2p_v2``, and ``pti_view_record_memory_fill_v2``. The previous records remain compatible with the new ones.
* Add a proof-of-concept of GPU PC Sampling via the new ``ptiPcSampling`` API (Experimental) for statistical per-instruction stall sampling on GPU kernels. The API is complete, but the functionality is not: specifically, "address to source line mapping" is not yet implemented and is expected in the next version.
* Add the new ``ptiCallback`` API (Experimental), providing synchronous notifications for GPU operation lifecycle events, with kernel handle context and driver/kernel callback domains.
* Extend ``ptiMetricsScope`` with multi-device support, including multi-process auto-mode collection running in parallel.
* Add an initial proof-of-concept for on-demand SYCL Graph profiling with reduced overhead for repeatedly executed graphs.
* Reduce host-side runtime collection overhead significantly, in part by switching to GPU-time interpolation. Further reduction is in progress.
* Fix device timestamp desynchronization that could produce incorrect kernel start/end times when the device submit time exceeded the device start time.
* Improve tracing of Intel(R) oneCCL library operations.
* Add compatibility with Intel oneAPI Compiler 2026.0 and 2026.1, the open-source DPC++ compiler, and newer Level Zero Loader headers, including the Level Zero driver extension headers.

Version 0.17.0
---------------

**Updates in this release:**

* Add support for tracing Intel(R) oneCCL library operations (via ``ptiViewEnable(PTI_VIEW_COMMUNICATION)``)
* Add tracing of SYCL Graph operations with capture of repeatedly executed command lists. Improvements of this capability are in progress.
* Add compatibility with Intel oneAPI Compiler 2026.
* Update to Level Zero Loader version 1.28.0.
