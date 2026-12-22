//==============================================================
// Copyright (C) Intel Corporation
//
// SPDX-License-Identifier: MIT
// =============================================================
#ifndef INCLUDE_PTI_VIEW_H_
#define INCLUDE_PTI_VIEW_H_

#include <stddef.h>
#include <stdint.h>

#include "pti/pti.h"
#include "pti/pti_driver_levelzero_api_ids.h"
#include "pti/pti_export.h"
#include "pti/pti_runtime_sycl_api_ids.h"
#include "pti/pti_sycl_api_ids.h"

/* clang-format off */
#if defined(__cplusplus)
extern "C" {
#endif

/**
 * @brief const defines.
 */
#define PTI_MAX_PCI_ADDRESS_SIZE 16                         //!< Size of pci address array.
#define PTI_INVALID_QUEUE_ID (0xFFFFFFFFFFFFFFFF-1)         //!< Indicates a missing sycl queue id. UINT64_MAX-1

/**
 * @brief Kinds of software and hardware operations to be tracked and viewed,
 * passed to ptiViewEnable/ptiViewDisable
 */
typedef enum _pti_view_kind {
  PTI_VIEW_INVALID = 0,                      //!< Invalid
  PTI_VIEW_DEVICE_GPU_KERNEL = 1,            //!< Device kernels
  PTI_VIEW_DEVICE_CPU_KERNEL = 2,            //!< Host (CPU) kernels; not implemented,
                                             //!< ptiViewEnable returns PTI_ERROR_NOT_IMPLEMENTED
  PTI_VIEW_DRIVER_API = 3,                   //!< Driver (aka back-end) API tracing
  PTI_VIEW_RESERVED = 4,                     //!< For future use
  PTI_VIEW_COLLECTION_OVERHEAD = 5,          //!< Collection overhead
  PTI_VIEW_RUNTIME_API = 6,                  //!< Runtime(Sycl, other) API tracing
  PTI_VIEW_EXTERNAL_CORRELATION = 7,         //!< Correlation of external operations
  PTI_VIEW_DEVICE_GPU_MEM_COPY = 8,          //!< Memory copies between Host and Device
  PTI_VIEW_DEVICE_GPU_MEM_FILL = 9,          //!< Device memory fills
  PTI_VIEW_DEVICE_GPU_MEM_COPY_P2P = 10,     //!< Peer to Peer Memory copies between Devices.
  PTI_VIEW_DEVICE_SYNCHRONIZATION = 11,      //!< Synchronization operations on host and GPU.
  PTI_VIEW_COMMUNICATION = 12,               //!< Communication records via oneCCL. Only for Linux.
  PTI_VIEW_SYCL_API = 13,                    //!< SYCL host operations (submit, wait, barrier, host task).
                                             //!< Record: pti_view_record_api, _api_group PTI_API_GROUP_SYCL,
                                             //!< _api_id from pti_api_id_sycl (pti_sycl_api_ids.h).
  PTI_VIEW_KIND_FORCE_UINT32 = 0x7fffffff
} pti_view_kind;

PTI_STATIC_ASSERT(sizeof(pti_view_kind) == sizeof(uint32_t), "pti_view_kind enum should be equal to size of uint32_t");

/**
 * @page pti_correlation_ids Correlation IDs
 *
 * The _correlation_id field links the API records (SYCL, Unified Runtime, Level Zero) with the GPU
 * records (kernels, memory copies, ...) and the synchronization records that they cause.
 *
 * - A GPU or synchronization record has the ID of the Level Zero call that caused it.
 * - A SYCL or Unified Runtime record has the ID of one Level Zero call inside it, preferably one
 *   that creates GPU work. When one call makes several GPU operations, the others keep their own
 *   IDs: a tool links them by thread and time.
 * - With an API report depth (ptiViewSetApiReportDepth()), the GPU and synchronization records of
 *   calls that are not reported have the ID of a reported API record around them, when there is
 *   one.
 * - Graphs: each execution of a native Graph has a new ID, shared by its records.
 *
 * The way PTI selects the ID inside an API call can change between releases.
 */

/**
 * @brief Synchronization types:
 *                             Type marked as *_GPU_* note the synchronization start/complete on device (e.g Barriers).
 *                             Type marked as *_HOST_* note the synchronization start/end on host (e.g. Fence).
 */
typedef enum _pti_view_synchronization_type {
  PTI_VIEW_SYNCHRONIZATION_TYPE_UNKNOWN = 0,                  //!< Unknown synchronization type
  PTI_VIEW_SYNCHRONIZATION_TYPE_GPU_BARRIER_EXECUTION = 1,    //!< Barrier execution and global memory synchronization type
  PTI_VIEW_SYNCHRONIZATION_TYPE_GPU_BARRIER_MEMORY = 2,       //!< Barrier memory range coherency synchronization type
  PTI_VIEW_SYNCHRONIZATION_TYPE_HOST_FENCE = 3,               //!< Fence coarse grain execution synchronization type
  PTI_VIEW_SYNCHRONIZATION_TYPE_HOST_EVENT = 4,               //!< Event host synchronization type
  PTI_VIEW_SYNCHRONIZATION_TYPE_HOST_COMMAND_LIST = 5,        //!< Commandlist host synchronization type
  PTI_VIEW_SYNCHRONIZATION_TYPE_HOST_COMMAND_QUEUE = 6,       //!< CommandQueue host synchronization type
  PTI_VIEW_SYNCHRONIZATION_TYPE_HOST_DEVICE = 7,              //!< Device host synchronization type
  PTI_VIEW_SYNCHRONIZATION_TYPE_FORCE_UINT32 = 0x7fffffff
} pti_view_synchronization_type;
PTI_STATIC_ASSERT(sizeof(pti_view_synchronization_type) == sizeof(uint32_t), "pti_view_synchronization_type enum should be equal to size of uint32_t");

/**
 * @brief Memory types
 */
typedef enum _pti_view_memory_type {
  PTI_VIEW_MEMORY_TYPE_MEMORY = 0,  //!< Unknown or host memory (user allocated)
  PTI_VIEW_MEMORY_TYPE_HOST = 1,    //!< Host memory (driver allocated)
  PTI_VIEW_MEMORY_TYPE_DEVICE = 2,  //!< Device memory
  PTI_VIEW_MEMORY_TYPE_SHARED = 3,  //!< Shared memory
  PTI_VIEW_MEMORY_TYPE_FORCE_UINT32 = 0x7fffffff
} pti_view_memory_type;

PTI_STATIC_ASSERT(sizeof(pti_view_memory_type) == sizeof(uint32_t), "pti_view_memory_type enum should be equal to size of uint32_t");

/**
 * @brief Memory copy types
 * where M=Memory, D=Device, H=Host, S=Shared
 */
typedef enum _pti_view_memcpy_type {
  PTI_VIEW_MEMCPY_TYPE_M2M = 0,     //!< Memory to Memory type
  PTI_VIEW_MEMCPY_TYPE_M2H = 1,     //!< Memory to Host type
  PTI_VIEW_MEMCPY_TYPE_M2D = 2,     //!< Memory to Device type
  PTI_VIEW_MEMCPY_TYPE_M2S = 3,     //!< Memory to Shared type

  PTI_VIEW_MEMCPY_TYPE_H2M = 4,     //!< Host to Memory type
  PTI_VIEW_MEMCPY_TYPE_H2H = 5,     //!< Host to Host type
  PTI_VIEW_MEMCPY_TYPE_H2D = 6,     //!< Host to Device type
  PTI_VIEW_MEMCPY_TYPE_H2S = 7,     //!< Host to Shared type

  PTI_VIEW_MEMCPY_TYPE_D2M = 8,     //!< Device to Memory type
  PTI_VIEW_MEMCPY_TYPE_D2H = 9,     //!< Device to Host type
  PTI_VIEW_MEMCPY_TYPE_D2D = 10,    //!< Device to Device type
  PTI_VIEW_MEMCPY_TYPE_D2S = 11,    //!< Device to Shared type

  PTI_VIEW_MEMCPY_TYPE_S2M = 12,    //!< Shared to Memory type
  PTI_VIEW_MEMCPY_TYPE_S2H = 13,    //!< Shared to Host type
  PTI_VIEW_MEMCPY_TYPE_S2D = 14,    //!< Shared to Device type
  PTI_VIEW_MEMCPY_TYPE_S2S = 15,    //!< Shared to Shared type

  PTI_VIEW_MEMCPY_TYPE_FORCE_UINT32 = 0x7fffffff
} pti_view_memcpy_type;

PTI_STATIC_ASSERT(sizeof(pti_view_memcpy_type) == sizeof(uint32_t), "pti_view_memcpy_type enum should be equal to size of uint32_t");

/**
 *  @brief External correlation kinds
 */
typedef enum _pti_view_external_kind {
  PTI_VIEW_EXTERNAL_KIND_INVALID = 0,   //!< Invalid external kind
  PTI_VIEW_EXTERNAL_KIND_UNKNOWN = 1,   //!< Unknown external kind
  PTI_VIEW_EXTERNAL_KIND_CUSTOM_0 = 2,  //!< Custom external kind
  PTI_VIEW_EXTERNAL_KIND_CUSTOM_1 = 3,  //!< Custom external kind
  PTI_VIEW_EXTERNAL_KIND_CUSTOM_2 = 4,  //!< Custom external kind
  PTI_VIEW_EXTERNAL_KIND_CUSTOM_3 = 5,  //!< Custom external kind
  PTI_VIEW_EXTERNAL_KIND_FORCE_UINT32 = 0x7fffffff
} pti_view_external_kind;

PTI_STATIC_ASSERT(sizeof(pti_view_external_kind) == sizeof(uint32_t), "pti_view_external_kind enum should be equal to size of uint32_t");

/**
 *  @brief Collection Overhead kinds; currently only PTI_VIEW_OVERHEAD_KIND_TIME is reported
 */
typedef enum _pti_view_overhead_kind {
  PTI_VIEW_OVERHEAD_KIND_INVALID = 0,        //!< Invalid overhead kind
  PTI_VIEW_OVERHEAD_KIND_UNKNOWN = 1,        //!< Unknown overhead kind
  PTI_VIEW_OVERHEAD_KIND_RESOURCE = 2,       //!< Overhead due to a resource
  PTI_VIEW_OVERHEAD_KIND_BUFFER_FLUSH = 3,   //!< Overhead due to a buffer flush
  PTI_VIEW_OVERHEAD_KIND_DRIVER = 4,         //!< Overhead due to driver
  PTI_VIEW_OVERHEAD_KIND_TIME = 5,           //!< Overhead due to instrumentation: time spent
                                             //!< in PTI tracing code around Level Zero API calls
  PTI_VIEW_OVERHEAD_KIND_FORCE_UINT32 = 0x7fffffff
} pti_view_overhead_kind;

PTI_STATIC_ASSERT(sizeof(pti_view_overhead_kind) == sizeof(uint32_t), "pti_view_overhead_kind enum should be equal to size of uint32_t");

/**
 * @brief api_group types
 */
typedef enum _pti_api_group_id {
  PTI_API_GROUP_RESERVED              = 0,
  PTI_API_GROUP_LEVELZERO             = 1,   // Belongs to Driver super-group
  PTI_API_GROUP_OPENCL                = 2,   // Belongs to Driver super-group
  PTI_API_GROUP_SYCL                  = 3,   // Belongs to Runtime super-group
  PTI_API_GROUP_HYBRID_SYCL_LEVELZERO = 4,   // Sycl api_group, L0 api_id, only for output
  PTI_API_GROUP_HYBRID_SYCL_OPENCL    = 5,   // Sycl api_group, OCL api_id, only for output
  PTI_API_GROUP_ALL                   = 0x7fffffff // all groups, used as input only
                                                   // Be careful using GROUP_ALL in api calls
                                                   // -- you will get all *groups* now and in the *future*!
} pti_api_group_id;

PTI_STATIC_ASSERT(sizeof(pti_api_group_id) == sizeof(uint32_t), "pti_api_group_id enum should be equal to size of uint32_t");

/**
 * @brief API Classes across API groups, used for coarse-grain filtering of traced APIs,
 *                   serve only as input to PTI functions
 */
 typedef enum _pti_api_class {
  PTI_API_CLASS_RESERVED = 0,
  PTI_API_CLASS_GPU_OPERATION_CORE = 1,                    //!< any memory or kernel APIs submitting some work to GPU:
                                                           //!< SYCL runtime mem/kernel APIs, and Level Zero append APIs,
                                                           //!< zeCommandListImmediateAppendCommandListsExp,
                                                           //!< zeCommandListImmediateAppendCommandListsWithParameters,
                                                           //!< zeCommandListAppendGraphExt and
                                                           //!< zeCommandQueueExecuteCommandLists
  PTI_API_CLASS_HOST_OPERATION_SYNCHRONIZATION = 2,        //!< Host synchronization APIs (no barriers)
                                                           //!< -- only LZ synch apis covered for now.
  PTI_API_CLASS_ALL = 0x7fffffff,                          //!< all APIs, makes all valid values positive numbers
                                                           //!< Be careful using CLASS_ALL in api calls
                                                           //!< -- you will get all classes *now* and in the *future*!
 } pti_api_class;

 PTI_STATIC_ASSERT(sizeof(pti_api_class) == sizeof(uint32_t), "pti_api_class enum should be equal to size of uint32_t");

/**
 * @brief Base View record type
 */
typedef struct pti_view_record_base {
  pti_view_kind _view_kind;                   //!< Record View kind
} pti_view_record_base;

/**
 * @note about the timestamps in the all records below:
 * in case PTI collection was not able to determine the timestamp
 * for a particular event in the life of a kernel, data transfer, a call, etc.,
 * the timestamp value will be zero
 */

/**
 * @brief Device Compute kernel View record type
 */
typedef struct pti_view_record_kernel {
  pti_view_record_base _view_kind;                  //!< Base record
  pti_backend_queue_t _queue_handle;                //!< Device back-end queue handle
  pti_backend_ctx_t _context_handle;                //!< Context handle
  const char* _name;                                //!< Kernel name
  const char* _source_file_name;                    //!< Kernel source file,
                                                    //!< empty string if no information
  uint64_t _source_line_number;                     //!< Kernel beginning source line number,
                                                    //!< 0 if no information
  uint64_t _kernel_id;                              //!< Kernel instance ID,
                                                    //!< unique among all device kernel instances
  uint32_t _correlation_id;                         //!< ID that correlates this record with records
                                                    //!< of other Views
  uint32_t _thread_id;                              //!< Thread ID of Function call
  char _pci_address[PTI_MAX_PCI_ADDRESS_SIZE];      //!< Device pci_address
  uint8_t _device_uuid[PTI_MAX_DEVICE_UUID_SIZE];   //!< Device uuid
  uint64_t _append_timestamp;                       //!< Timestamp of kernel appending to
                                                    //!< back-end command list, ns
  uint64_t _start_timestamp;                        //!< Timestamp of kernel start on device, ns
  uint64_t _end_timestamp;                          //!< Timestamp of kernel completion on device, ns
  uint64_t _submit_timestamp;                       //!< Timestamp of kernel command list submission
                                                    //!< of device, ns
  uint64_t _sycl_task_begin_timestamp;              //!< Timestamp of kernel submission from SYCL layer,
                                                    //!< ns
  uint64_t _sycl_enqk_begin_timestamp;              //!< Timestamp of enqueue kernel from SYCL layer, ns
  uint64_t _sycl_node_id;                           //!< SYCL Node ID
  uint64_t _sycl_queue_id;                          //!< Device front-end queue id
  uint32_t _sycl_invocation_id;                     //!< SYCL Invocation ID
} pti_view_record_kernel;

typedef struct pti_view_record_kernel_v2 {
  pti_view_record_base _view_kind;                  //!< Base record
  pti_backend_queue_t _queue_handle;                //!< Device back-end queue handle
  pti_backend_ctx_t _context_handle;                //!< Context handle
  const char* _name;                                //!< Kernel name
  const char* _source_file_name;                    //!< Kernel source file,
                                                    //!< empty string if no information
  uint64_t _source_line_number;                     //!< Kernel beginning source line number,
                                                    //!< 0 if no information
  uint64_t _kernel_id;                              //!< Kernel instance ID,
                                                    //!< unique among all device kernel instances
  uint32_t _correlation_id;                         //!< ID that correlates this record with records
                                                    //!< of other Views
  uint32_t _thread_id;                              //!< Thread ID of Function call
  char _pci_address[PTI_MAX_PCI_ADDRESS_SIZE];      //!< Device pci_address
  uint8_t _device_uuid[PTI_MAX_DEVICE_UUID_SIZE];   //!< Device uuid
  uint64_t _append_timestamp;                       //!< Timestamp of kernel appending to
                                                    //!< back-end command list, ns
  uint64_t _start_timestamp;                        //!< Timestamp of kernel start on device, ns
  uint64_t _end_timestamp;                          //!< Timestamp of kernel completion on device, ns
  uint64_t _submit_timestamp;                       //!< Timestamp of kernel command list submission
                                                    //!< of device, ns
  uint64_t _sycl_task_begin_timestamp;              //!< Timestamp of kernel submission from SYCL layer,
                                                    //!< ns
  uint64_t _sycl_enqk_begin_timestamp;              //!< Timestamp of enqueue kernel from SYCL layer, ns
  uint64_t _sycl_node_id;                           //!< SYCL Node ID
  uint64_t _sycl_queue_id;                          //!< Device front-end queue id
  uint32_t _sycl_invocation_id;                     //!< SYCL Invocation ID
  pti_device_handle_t _device_handle;               //!< Device handle on which kernel was executed
  uint32_t _engine_ordinal;                         //!< Device engine ordinal on which kernel was executed
  uint32_t _engine_index;                           //!< Device engine index on which kernel was executed
} pti_view_record_kernel_v2;

PTI_STATIC_ASSERT(offsetof(pti_view_record_kernel_v2, _device_handle) == sizeof(pti_view_record_kernel),
     "pti_view_record_kernel_v2 must be an extension of pti_view_record_kernel");

/**
 * @brief Device Compute kernel View version3 record type
 *
 * Adds the launch geometry (work-group count and size) and the resources the kernel was
 * compiled with (sub-group width, local, private and spill memory, registers per hardware
 * thread).
 * Available since PTI 1.3.
 */
typedef struct pti_view_record_kernel_v3 {
  pti_view_record_base _view_kind;                  //!< Base record
  pti_backend_queue_t _queue_handle;                //!< Device back-end queue handle
  pti_backend_ctx_t _context_handle;                //!< Context handle
  const char* _name;                                //!< Kernel name
  const char* _source_file_name;                    //!< Kernel source file,
                                                    //!< null if no information
  uint64_t _source_line_number;                     //!< Kernel beginning source line number,
                                                    //!< 0 if no information
  uint64_t _kernel_id;                              //!< Kernel instance ID,
                                                    //!< unique among all device kernel instances
  uint32_t _correlation_id;                         //!< ID that correlates this record with records
                                                    //!< of other Views
  uint32_t _thread_id;                              //!< Thread ID of Function call
  char _pci_address[PTI_MAX_PCI_ADDRESS_SIZE];      //!< Device pci_address
  uint8_t _device_uuid[PTI_MAX_DEVICE_UUID_SIZE];   //!< Device uuid
  uint64_t _append_timestamp;                       //!< Timestamp of kernel appending to
                                                    //!< back-end command list, ns
  uint64_t _start_timestamp;                        //!< Timestamp of kernel start on device, ns
  uint64_t _end_timestamp;                          //!< Timestamp of kernel completion on device, ns
  uint64_t _submit_timestamp;                       //!< Timestamp of kernel command list submission
                                                    //!< of device, ns
  uint64_t _sycl_task_begin_timestamp;              //!< Timestamp of kernel submission from SYCL layer,
                                                    //!< ns
  uint64_t _sycl_enqk_begin_timestamp;              //!< Timestamp of enqueue kernel from SYCL layer, ns
  uint64_t _sycl_node_id;                           //!< SYCL Node ID
  uint64_t _sycl_queue_id;                          //!< Device front-end queue id
  uint32_t _sycl_invocation_id;                     //!< SYCL Invocation ID
  pti_device_handle_t _device_handle;               //!< Device handle on which kernel was executed
  uint32_t _engine_ordinal;                         //!< Device engine ordinal on which kernel was executed
  uint32_t _engine_index;                           //!< Device engine index on which kernel was executed
  uint32_t _group_count[3];                         //!< Number of work-groups (x, y, z) this kernel
                                                    //!< instance was launched with,
                                                    //!< 0 if no information
  uint32_t _group_size[3];                          //!< Work-group size (x, y, z) in work-items this
                                                    //!< kernel instance was launched with,
                                                    //!< 0 if no information
  uint32_t _max_subgroup_size;                      //!< Largest sub-group (SIMD) width the kernel was
                                                    //!< compiled for, 0 if no information
  uint32_t _static_local_mem_size;                  //!< Local (shared) memory of one work-group,
                                                    //!< bytes; for now the total the driver
                                                    //!< allocates, static plus dynamic.
                                                    //!< _static_local_mem_size +
                                                    //!< _dynamic_local_mem_size is the total
                                                    //!< local memory of one work-group, now and
                                                    //!< after PTI reports the two parts
                                                    //!< separately
  uint32_t _dynamic_local_mem_size;                 //!< Dynamic local memory of one work-group set
                                                    //!< through kernel arguments, bytes; for now
                                                    //!< 0, as _static_local_mem_size holds the
                                                    //!< total
  uint32_t _private_mem_size;                       //!< Private memory the compiler allocated per
                                                    //!< hardware thread (one sub-group), bytes
  uint32_t _spill_mem_size;                         //!< Spill memory the compiler allocated per
                                                    //!< hardware thread (one sub-group), bytes
  uint32_t _registers_per_hw_thread;                //!< General registers allocated to each
                                                    //!< hardware thread for this kernel, from its
                                                    //!< GRF mode (e.g. 128 or 256); not the number
                                                    //!< of registers that the kernel uses;
                                                    //!< 0 if no information
} pti_view_record_kernel_v3;

PTI_STATIC_ASSERT(offsetof(pti_view_record_kernel_v3, _group_count) == sizeof(pti_view_record_kernel_v2),
     "pti_view_record_kernel_v3 must be an extension of pti_view_record_kernel_v2");

/**
 * @brief Synchronization View record type
 */
typedef struct pti_view_record_synchronization {
  pti_view_record_base _view_kind;                  //!< Base record
  pti_view_synchronization_type _synch_type;        //!< Synchronization type
  pti_backend_ctx_t _context_handle;                //!< Context handle, null if not applicable or not available.
  pti_backend_queue_t _queue_handle;                //!< Queue handle, null if not applicable or not
                                                    //!< available.
  pti_backend_evt_t _event_handle;                  //!< Event handle the synchronization API is called with;
                                                    //!< null if not applicable or not available.
  uint64_t _start_timestamp;                        //!< For host synchronization types: function enter timestamp
                                                    //!< For gpu synchronization types: synch start timestamp on device
  uint64_t _end_timestamp;                          //!< For host synchronization types: function exit timestamp
                                                    //!< For gpu synchronization types: synch complete timestamp on device
  uint32_t _thread_id;                              //!< Thread ID of function call
  uint32_t _correlation_id;                         //!< ID that correlates this record with records of other Views
  uint32_t _number_wait_events;                     //!< For relevant event synch types (eg. Barriers)
  uint32_t _return_code;                            //!< L0/OCL synch api onexit return type - cast to specific driver code type
  uint32_t _api_id;                                 //!< Id of this synch api call
  pti_api_group_id _api_group;                      //!< Defines api api_group this record was collected in (L0,Sycl,OCL, etc).
} pti_view_record_synchronization;

/**
 * @brief Memory Copy Operation View record type
 */
typedef struct pti_view_record_memory_copy {
  pti_view_record_base _view_kind;                  //!< Base record
  pti_view_memcpy_type _memcpy_type;                //!< Memory copy type
  pti_view_memory_type _mem_src;                    //!< Memory type
  pti_view_memory_type _mem_dst;                    //!< Memory type
  pti_backend_queue_t _queue_handle;                //!< Device back-end queue handle
  pti_backend_ctx_t _context_handle;                //!< Context handle
  const char* _name;                                //!< Back-end API name making a memory copy
  char _pci_address[PTI_MAX_PCI_ADDRESS_SIZE];      //!< PCI address of the executing device
  uint8_t _device_uuid[PTI_MAX_DEVICE_UUID_SIZE];   //!< Uuid of the executing device
  uint64_t _mem_op_id;                              //!< Memory operation ID, unique among
                                                    //!< all memory operations instances
  uint32_t _correlation_id;                         //!< ID that correlates this record with records
                                                    //!< of other Views
  uint32_t _thread_id;                              //!< Thread ID from which operation submitted
  uint64_t _append_timestamp;                       //!< Timestamp of memory copy appending to
                                                    //!< back-end command list, ns
  uint64_t _start_timestamp;                        //!< Timestamp of memory copy start on device, ns
  uint64_t _end_timestamp;                          //!< Timestamp of memory copy completion on device, ns
  uint64_t _submit_timestamp;                       //!< Timestamp of memory copy command list submission
                                                    //!< to device, ns
  uint64_t _bytes;                                  //!< number of bytes copied
  uint64_t _sycl_queue_id;                          //!< Device front-end queue id
} pti_view_record_memory_copy;

/**
 * @brief Memory Copy Operation View version2 record type
 */
typedef struct pti_view_record_memory_copy_v2 {
  pti_view_record_base _view_kind;                  //!< Base record
  pti_view_memcpy_type _memcpy_type;                //!< Memory copy type
  pti_view_memory_type _mem_src;                    //!< Memory type
  pti_view_memory_type _mem_dst;                    //!< Memory type
  pti_backend_queue_t _queue_handle;                //!< Device back-end queue handle
  pti_backend_ctx_t _context_handle;                //!< Context handle
  const char* _name;                                //!< Back-end API name making a memory copy
  char _pci_address[PTI_MAX_PCI_ADDRESS_SIZE];      //!< PCI address of the executing device
  uint8_t _device_uuid[PTI_MAX_DEVICE_UUID_SIZE];   //!< Uuid of the executing device
  uint64_t _mem_op_id;                              //!< Memory operation ID, unique among
                                                    //!< all memory operations instances
  uint32_t _correlation_id;                         //!< ID that correlates this record with records
                                                    //!< of other Views
  uint32_t _thread_id;                              //!< Thread ID from which operation submitted
  uint64_t _append_timestamp;                       //!< Timestamp of memory copy appending to
                                                    //!< back-end command list, ns
  uint64_t _start_timestamp;                        //!< Timestamp of memory copy start on device, ns
  uint64_t _end_timestamp;                          //!< Timestamp of memory copy completion on device, ns
  uint64_t _submit_timestamp;                       //!< Timestamp of memory copy command list submission
                                                    //!< to device, ns
  uint64_t _bytes;                                  //!< number of bytes copied
  uint64_t _sycl_queue_id;                          //!< Device front-end queue id
  pti_device_handle_t _device_handle;               //!< Device handle on which copy was executed
  uint32_t _engine_ordinal;                         //!< Device engine ordinal on which copy was executed
  uint32_t _engine_index;                           //!< Device engine index on which copy was executed
} pti_view_record_memory_copy_v2;

PTI_STATIC_ASSERT(offsetof(pti_view_record_memory_copy_v2, _device_handle) == sizeof(pti_view_record_memory_copy),
     "pti_view_record_memory_copy_v2 must be an extension of pti_view_record_memory_copy");

/**
 * @brief Peer to Peer Memory Copy Operation View record type
 */
typedef struct pti_view_record_memory_copy_p2p {
  pti_view_record_base _view_kind;                  //!< Base record
  pti_view_memcpy_type _memcpy_type;                //!< Memory copy type
  pti_view_memory_type _mem_src;                    //!< Memory type
  pti_view_memory_type _mem_dst;                    //!< Memory type
  pti_backend_queue_t _queue_handle;                //!< Device back-end queue handle
  pti_backend_ctx_t _context_handle;                //!< Context handle
  const char* _name;                                //!< Back-end API name making a memory copy
  char _src_pci_address[PTI_MAX_PCI_ADDRESS_SIZE];  //!< Source Device pci_address
  char _dst_pci_address[PTI_MAX_PCI_ADDRESS_SIZE];  //!< Destination Device pci_address
  uint8_t _src_uuid[PTI_MAX_DEVICE_UUID_SIZE];      //!< Source Device uuid
  uint8_t _dst_uuid[PTI_MAX_DEVICE_UUID_SIZE];      //!< Destination Device uuid
  uint64_t _mem_op_id;                              //!< Memory operation ID, unique among
                                                    //!< all memory operations instances
  uint32_t _correlation_id;                         //!< ID that correlates this record with records
                                                    //!< of other Views
  uint32_t _thread_id;                              //!< Thread ID from which operation submitted
  uint64_t _append_timestamp;                       //!< Timestamp of memory copy appending to
                                                    //!< back-end command list, ns
  uint64_t _start_timestamp;                        //!< Timestamp of memory copy start on device, ns
  uint64_t _end_timestamp;                          //!< Timestamp of memory copy completion on device, ns
  uint64_t _submit_timestamp;                       //!< Timestamp of memory copy command list submission
                                                    //!< to device, ns
  uint64_t _bytes;                                  //!< number of bytes copied
  uint64_t _sycl_queue_id;                          //!< Device front-end queue id
} pti_view_record_memory_copy_p2p;

/**
 * @brief Peer to Peer Memory Copy Operation View version2 record type
 */
typedef struct pti_view_record_memory_copy_p2p_v2 {
  pti_view_record_base _view_kind;                  //!< Base record
  pti_view_memcpy_type _memcpy_type;                //!< Memory copy type
  pti_view_memory_type _mem_src;                    //!< Memory type
  pti_view_memory_type _mem_dst;                    //!< Memory type
  pti_backend_queue_t _queue_handle;                //!< Device back-end queue handle
  pti_backend_ctx_t _context_handle;                //!< Context handle
  const char* _name;                                //!< Back-end API name making a memory copy
  char _src_pci_address[PTI_MAX_PCI_ADDRESS_SIZE];  //!< Source Device pci_address
  char _dst_pci_address[PTI_MAX_PCI_ADDRESS_SIZE];  //!< Destination Device pci_address
  uint8_t _src_uuid[PTI_MAX_DEVICE_UUID_SIZE];      //!< Source Device uuid
  uint8_t _dst_uuid[PTI_MAX_DEVICE_UUID_SIZE];      //!< Destination Device uuid
  uint64_t _mem_op_id;                              //!< Memory operation ID, unique among
                                                    //!< all memory operations instances
  uint32_t _correlation_id;                         //!< ID that correlates this record with records
                                                    //!< of other Views
  uint32_t _thread_id;                              //!< Thread ID from which operation submitted
  uint64_t _append_timestamp;                       //!< Timestamp of memory copy appending to
                                                    //!< back-end command list, ns
  uint64_t _start_timestamp;                        //!< Timestamp of memory copy start on device, ns
  uint64_t _end_timestamp;                          //!< Timestamp of memory copy completion on device, ns
  uint64_t _submit_timestamp;                       //!< Timestamp of memory copy command list submission
                                                    //!< to device, ns
  uint64_t _bytes;                                  //!< number of bytes copied
  uint64_t _sycl_queue_id;                          //!< Device front-end queue id
  pti_device_handle_t _src_device_handle;           //!< Device handle of source memory
  pti_device_handle_t _dst_device_handle;           //!< Device handle of destination memory
  uint32_t _engine_ordinal;                         //!< Engine ordinal, on the device that executed the copy
  uint32_t _engine_index;                           //!< Engine index, on the device that executed the copy
} pti_view_record_memory_copy_p2p_v2;

PTI_STATIC_ASSERT(offsetof(pti_view_record_memory_copy_p2p_v2, _src_device_handle) == sizeof(pti_view_record_memory_copy_p2p),
     "pti_view_record_memory_copy_p2p_v2 must be an extension of pti_view_record_memory_copy_p2p");

/**
 * @brief Peer to Peer Memory Copy Operation View version3 record type
 *
 * Adds the device that executed the copy. That is the device of the queue the copy was
 * submitted to, which is the destination device when it pulls the data from its peer,
 * and the source device when it pushes them.
 */
typedef struct pti_view_record_memory_copy_p2p_v3 {
  pti_view_record_base _view_kind;                  //!< Base record
  pti_view_memcpy_type _memcpy_type;                //!< Memory copy type
  pti_view_memory_type _mem_src;                    //!< Memory type
  pti_view_memory_type _mem_dst;                    //!< Memory type
  pti_backend_queue_t _queue_handle;                //!< Device back-end queue handle
  pti_backend_ctx_t _context_handle;                //!< Context handle
  const char* _name;                                //!< Back-end API name making a memory copy
  char _src_pci_address[PTI_MAX_PCI_ADDRESS_SIZE];  //!< Source Device pci_address
  char _dst_pci_address[PTI_MAX_PCI_ADDRESS_SIZE];  //!< Destination Device pci_address
  uint8_t _src_uuid[PTI_MAX_DEVICE_UUID_SIZE];      //!< Source Device uuid
  uint8_t _dst_uuid[PTI_MAX_DEVICE_UUID_SIZE];      //!< Destination Device uuid
  uint64_t _mem_op_id;                              //!< Memory operation ID, unique among
                                                    //!< all memory operations instances
  uint32_t _correlation_id;                         //!< ID that correlates this record with records
                                                    //!< of other Views
  uint32_t _thread_id;                              //!< Thread ID from which operation submitted
  uint64_t _append_timestamp;                       //!< Timestamp of memory copy appending to
                                                    //!< back-end command list, ns
  uint64_t _start_timestamp;                        //!< Timestamp of memory copy start on device, ns
  uint64_t _end_timestamp;                          //!< Timestamp of memory copy completion on device, ns
  uint64_t _submit_timestamp;                       //!< Timestamp of memory copy command list submission
                                                    //!< to device, ns
  uint64_t _bytes;                                  //!< number of bytes copied
  uint64_t _sycl_queue_id;                          //!< Device front-end queue id
  pti_device_handle_t _src_device_handle;           //!< Device handle of source memory
  pti_device_handle_t _dst_device_handle;           //!< Device handle of destination memory
  uint32_t _engine_ordinal;                         //!< Engine ordinal, on the device that executed the copy
  uint32_t _engine_index;                           //!< Engine index, on the device that executed the copy
  pti_device_handle_t _device_handle;               //!< Device handle on which copy was executed
  uint8_t _device_uuid[PTI_MAX_DEVICE_UUID_SIZE];   //!< Uuid of device on which copy was executed
} pti_view_record_memory_copy_p2p_v3;

PTI_STATIC_ASSERT(offsetof(pti_view_record_memory_copy_p2p_v3, _device_handle) == sizeof(pti_view_record_memory_copy_p2p_v2),
     "pti_view_record_memory_copy_p2p_v3 must be an extension of pti_view_record_memory_copy_p2p_v2");

/**
 * @brief Device Memory Fill operation View record type
 */
typedef struct pti_view_record_memory_fill {
  pti_view_record_base _view_kind;                  //!< Base record
  pti_view_memory_type _mem_type;                   //!< Type of memory filled
  pti_backend_queue_t _queue_handle;                //!< Device back-end queue handle
  pti_backend_ctx_t _context_handle;                //!< Context handle
  const char* _name;                                //!< Back-end API name making a memory fill
  char _pci_address[PTI_MAX_PCI_ADDRESS_SIZE];      //!< PCI address of the executing device
  uint8_t _device_uuid[PTI_MAX_DEVICE_UUID_SIZE];   //!< Uuid of the executing device
  uint64_t _mem_op_id;                              //!< Memory operation ID,
                                                    //!< unique among all memory operations instances
  uint32_t _correlation_id;                         //!< ID that correlates this record with records of other Views
  uint32_t _thread_id;                              //!< Thread ID from which operation submitted
  uint64_t _append_timestamp;                       //!< Timestamp of memory fill appending
                                                    //!< to back-end command list, ns
  uint64_t _start_timestamp;                        //!< Timestamp of memory fill start on device, ns
  uint64_t _end_timestamp;                          //!< Timestamp of memory fill completion on device, ns
  uint64_t _submit_timestamp;                       //!< Timestamp of memory fill command list submission
                                                    //!< to device, ns
  uint64_t _bytes;                                  //!< Number of bytes filled
  uint64_t _value_for_set;                          //!< Value filled
  uint64_t _sycl_queue_id;                          //!< Device front-end queue id
} pti_view_record_memory_fill;

/**
 * @brief Device Memory Fill operation View version2 record type
 */
typedef struct pti_view_record_memory_fill_v2 {
  pti_view_record_base _view_kind;                  //!< Base record
  pti_view_memory_type _mem_type;                   //!< Type of memory filled
  pti_backend_queue_t _queue_handle;                //!< Device back-end queue handle
  pti_backend_ctx_t _context_handle;                //!< Context handle
  const char* _name;                                //!< Back-end API name making a memory fill
  char _pci_address[PTI_MAX_PCI_ADDRESS_SIZE];      //!< PCI address of the executing device
  uint8_t _device_uuid[PTI_MAX_DEVICE_UUID_SIZE];   //!< Uuid of the executing device
  uint64_t _mem_op_id;                              //!< Memory operation ID,
                                                    //!< unique among all memory operations instances
  uint32_t _correlation_id;                         //!< ID that correlates this record with records of other Views
  uint32_t _thread_id;                              //!< Thread ID from which operation submitted
  uint64_t _append_timestamp;                       //!< Timestamp of memory fill appending
                                                    //!< to back-end command list, ns
  uint64_t _start_timestamp;                        //!< Timestamp of memory fill start on device, ns
  uint64_t _end_timestamp;                          //!< Timestamp of memory fill completion on device, ns
  uint64_t _submit_timestamp;                       //!< Timestamp of memory fill command list submission
                                                    //!< to device, ns
  uint64_t _bytes;                                  //!< Number of bytes filled
  uint64_t _value_for_set;                          //!< Value filled
  uint64_t _sycl_queue_id;                          //!< Device front-end queue id
  pti_device_handle_t _device_handle;               //!< Device handle on which fill was executed
  uint32_t _engine_ordinal;                         //!< Device engine ordinal on which fill was performed
  uint32_t _engine_index;                           //!< Device engine index on which fill was performed
} pti_view_record_memory_fill_v2;

PTI_STATIC_ASSERT(offsetof(pti_view_record_memory_fill_v2, _device_handle) == sizeof(pti_view_record_memory_fill),
     "pti_view_record_memory_fill_v2 must be an extension of pti_view_record_memory_fill");

/**
 * @brief External Correlation View record type
 */
typedef struct pti_view_record_external_correlation {
  pti_view_record_base _view_kind;          //!< Base record
  uint32_t _correlation_id;                 //!< ID that correlates this record with records
                                            //!< of other Views
  uint64_t _external_id;                    //!< ID provided by user, marking an external
                                            //!< to PTI operation
  pti_view_external_kind _external_kind;    //!< External correlation kind
} pti_view_record_external_correlation;


/**
 * @brief Overhead View record type
 */
typedef struct pti_view_record_overhead {
  pti_view_record_base _view_kind;          //!< Base record
  uint64_t _overhead_start_timestamp_ns;    //!< Overhead observation start timestamp, ns
  uint64_t _overhead_end_timestamp_ns;      //!< Overhead observation end timestamp, ns
  uint32_t _overhead_thread_id;             //!< Thread ID of where the overhead observed
  uint32_t _api_id;                         //!< API id of the overhead
  uint64_t _overhead_count;                 //!< number of views in the overhead region
  uint64_t _overhead_duration_ns;           //!< Cumulative duration of the overhead over
                                            //!< the observation region, could be less than
                                            //!< interval between the observation region
                                            //!< start and the end
  pti_view_overhead_kind  _overhead_kind;   //!< Type of overhead
} pti_view_record_overhead;

/**
 * @brief API Calls View record type
 */
typedef struct pti_view_record_api {
  pti_view_record_base _view_kind; //!< Base record
  uint64_t _start_timestamp;       //!< Function call start timestamp, ns
  uint64_t _end_timestamp;         //!< Function call end timestamp, ns
  pti_api_group_id _api_group;     //!< Defines the API group this record was collected in (L0, SYCL, OCL, etc).
  uint32_t _api_id;                //!< Id of this api call
  uint32_t _process_id;            //!< Process ID of where the API call observed
  uint32_t _thread_id;             //!< Thread ID of where the API call observed
  uint32_t _correlation_id;        //!< Id correlating this call with other views, eg: memfill, memcpy and kernel GPU activity
  uint32_t _return_code;           //!< Applicable only for PTI_VIEW_DRIVER_API, type cast to specific driver code type
} pti_view_record_api;

/**
 * @brief Communication View record type,
 *        communication provided by oneCCL, supported only for Linux
 */
typedef struct pti_view_record_comms {
  pti_view_record_base _view_kind; //!< Base record
  uint64_t _start_timestamp;       //!< Operation start timestamp, ns
  uint64_t _end_timestamp;         //!< Operation end timestamp, ns
  uint32_t _process_id;            //!< Process ID of where the operation observed
  uint32_t _thread_id;             //!< Thread ID of where the operation observed
  uint64_t _send_size;             //!< Send buffer size of the communication operation
  uint64_t _recv_size;             //!< Receive buffer size of the communication operation
  uint64_t _communicator_id;       //!< Communicator ID of the operation
  const char *_name;               //!< Operation name
} pti_view_record_comms;

/**
 * @brief Communication View record type v2, emitted for PTI_VIEW_COMMUNICATION,
 *        communication provided by oneCCL, supported only for Linux.
 *        Extends pti_view_record_comms; its leading fields have identical layout.
 */
typedef struct pti_view_record_comms_v2 {
  pti_view_record_base _view_kind;  //!< Base record
  uint64_t _start_timestamp;        //!< Operation start timestamp, ns
  uint64_t _end_timestamp;          //!< Operation end timestamp, ns
  uint32_t _process_id;             //!< Process ID of where the operation observed
  uint32_t _thread_id;              //!< Thread ID of where the operation observed
  uint64_t _send_size;              //!< Send buffer size of the communication operation
  uint64_t _recv_size;              //!< Receive buffer size of the communication operation
  uint64_t _communicator_id;        //!< Communicator ID of the operation
  const char *_name;                //!< Operation name
  uint64_t _parent_communicator_id; //!< Parent communicator ID, 0 if absent
  uint64_t _rank;                   //!< Rank within the communicator, UINT64_MAX if unavailable
  uint64_t _sequence_number;        //!< oneCCL task count per task name, communicator, and rank; 0 if unavailable
} pti_view_record_comms_v2;

PTI_STATIC_ASSERT(offsetof(pti_view_record_comms_v2, _parent_communicator_id) == sizeof(pti_view_record_comms),
     "pti_view_record_comms_v2 must be an extension of pti_view_record_comms");

/**
 * @brief Function pointer for buffer completed
 *
 * @param buffer
 * @param buffer_size_in_bytes
 * @param used_bytes
 * @return void
 */

typedef void (*pti_fptr_buffer_completed)(unsigned char* buffer,
                                             size_t buffer_size_in_bytes,
                                             size_t used_bytes);


/**
 * @brief Function pointer for buffer requested
 *
 * @param buffer_ptr
 * @param buffer_size_in_bytes
 * @return void
 */
typedef void (*pti_fptr_buffer_requested)(unsigned char** buffer_ptr,
                                             size_t* buffer_size_in_bytes);


/**
 * @brief Sets callback to user buffer management functions implemented
 * by a user
 *
 * @param fptr_bufferRequested
 * @param fptr_bufferCompleted
 * @return pti_result
 */
pti_result PTI_EXPORT
ptiViewSetCallbacks(pti_fptr_buffer_requested fptr_bufferRequested,
                       pti_fptr_buffer_completed fptr_bufferCompleted);

/**
 * @brief Enables View of specific group of operations
 *
 * Communication tracing requires PTI to be selected as the ITT collector when
 * the PTI interface library loads. If another collector is selected, its path
 * does not exist, a bare collector name cannot be identified among loaded
 * modules, or configuration fails, enabling PTI_VIEW_COMMUNICATION returns
 * PTI_ERROR_COLLECTOR_UNAVAILABLE.
 *
 * @param view_kind
 * @return pti_result
 */
pti_result PTI_EXPORT ptiViewEnable(pti_view_kind view_kind);

/**
 * @brief Disables View of specific group of operations
 *
 * @param view_kind
 * @return pti_result
 */
pti_result PTI_EXPORT ptiViewDisable(pti_view_kind view_kind);

/**
 * @brief Returns if GPU Local view is supported by the installed driver
 *
 * @return pti_result
*/
pti_result PTI_EXPORT ptiViewGPULocalAvailable(void);

/**
 * @brief Flushes all view records by calling bufferCompleted callback
 *
 * @return pti_result
 */
pti_result PTI_EXPORT ptiFlushAllViews(void);

/**
 * @brief Gets next view record in buffer.
 *
 * @param buffer The buffer initially provided by pti_fptr_buffer_requested
 * user function and now passed to pti_fptr_buffer_completed
 * @param valid_bytes Size of portion of the buffer filled with view records
 * @param record Current view record
 * @return pti_result
 */
pti_result PTI_EXPORT
ptiViewGetNextRecord(uint8_t* buffer, size_t valid_bytes,
                       pti_view_record_base** record);

/**
 * @brief Pushes ExternalCorrelationId kind and id for generation of external correlation records
 *
 * The ID applies only to the calling thread: each thread has its own stack of IDs for each
 * external_kind, and the ID on top of the stack labels the API calls that the thread makes. GPU
 * work submitted by another thread does not get the ID, so push it on the thread that submits the
 * work.
 *
 * PTI_VIEW_EXTERNAL_CORRELATION records are generated together with API records: each one links
 * the ID to the _correlation_id of a reported PTI_VIEW_SYCL_API, PTI_VIEW_RUNTIME_API or
 * PTI_VIEW_DRIVER_API record, which links to GPU records as described in the Correlation IDs
 * section at the top of this header. Enable at least one of these API views. With only GPU views
 * and PTI_VIEW_EXTERNAL_CORRELATION enabled, no external correlation records are generated; the
 * push and pop calls still return PTI_SUCCESS.
 *
 * @param external_kind
 * @param external_id
 * @return pti_result
 */
pti_result PTI_EXPORT
ptiViewPushExternalCorrelationId(pti_view_external_kind external_kind, uint64_t external_id);

/**
 * @brief Pops ExternalCorrelationId kind and id for generation of external correlation records
 *
 * Pops from the stack of the calling thread (see ptiViewPushExternalCorrelationId()), so call it
 * on the thread that pushed the ID.
 *
 * @param external_kind
 * @param p_external_id
 * @return pti_result
 * - PTI_SUCCESS
 * - PTI_ERROR_EXTERNAL_ID_QUEUE_EMPTY if the calling thread has no ID of external_kind pushed
 * - PTI_ERROR_NOT_IMPLEMENTED when the loaded PTI library does not have this function
 */
pti_result PTI_EXPORT
ptiViewPopExternalCorrelationId(pti_view_external_kind external_kind, uint64_t* p_external_id);

/**
 * @brief Helper function to return stringified enum types for pti_view_overhead_kind.
 *
 * @return const char*
 */
PTI_EXPORT const char*
ptiViewOverheadKindToString( pti_view_overhead_kind type );

/**
 * @brief Helper function to return stringified enum types for pti_view_memory_type.
 *
 * @return const char*
 */
PTI_EXPORT const char*
ptiViewMemoryTypeToString( pti_view_memory_type type );

/**
 * @brief Helper function to return stringified enum types for pti_view_memcpy_type.
 *
 * @return const char*
 */
PTI_EXPORT const char*
ptiViewMemcpyTypeToString( pti_view_memcpy_type type );

/**
 * @brief Returns current Intel(R) PTI host timestamp in nanoseconds. The timestamp is in the same time domain as view records timestamps.
 *
 * @return uint64_t
 */
PTI_EXPORT uint64_t
ptiViewGetTimestamp(void);


/**
 * @brief User provided timestamping function.
 *        This will be used to obtain host timestamps when user registers using the ptiViewSetTimestampCallback.
 *        It is expected that this function will return timestamps in nano seconds.
 */
typedef uint64_t (*pti_fptr_get_timestamp)( void );

/**
 * @brief Sets callback to user provided timestamping function.  This will replace the default Intel(R) PTI host timestamper.
 *        Multiple callbacks that set differing timestamp function, through the session; will result in differing
 *        time domains in the view record buffer.
 *
 * @return pti_result
 */
pti_result PTI_EXPORT
ptiViewSetTimestampCallback(pti_fptr_get_timestamp fptr_timestampRequested);

/**
 * @brief Gets api name for api id to user -- the api is embedded in the pti_view_record_api.
 * Sample usage -  const char* pName = nullptr;
 *              -  pti_result status = ptiViewGetApiIdName(PTI_API_GROUP_LEVELZERO, rec._api_id, &pName);
 *
 * @return pti_result
 */
pti_result PTI_EXPORT
ptiViewGetApiIdName(pti_api_group_id type, uint32_t unique_id, const char** name);

/**
 * @brief Enable/Disable driver specific API specified by api_id within the api_group_id.
 *
 * @return pti_result
 */
pti_result PTI_EXPORT
ptiViewEnableDriverApi(uint32_t enable, pti_api_group_id api_group_id, uint32_t api_id);

/**
 * @brief Enable/Disable runtime specific API specified by api_id within the api_group_id.
 *
 * @return pti_result
 */
pti_result PTI_EXPORT
ptiViewEnableRuntimeApi(uint32_t enable, pti_api_group_id api_group_id, uint32_t api_id);

/**
 * @brief Enable/Disable driver APIs tracing specified by api_class across specified api group(s).
 *        Use for the coarse-grain control of the Driver APIs tracing.
 *
 * @return pti_result
 */
pti_result  PTI_EXPORT
ptiViewEnableDriverApiClass(uint32_t enable, pti_api_class api_class, pti_api_group_id group);

/**
 * @brief Enable/Disable runtime APIs tracing specified by api_class across specified api group(s).
 *        Use for the coarse-grain control of the Runtime APIs tracing.
 *
 * @return pti_result
 */
pti_result  PTI_EXPORT
ptiViewEnableRuntimeApiClass(uint32_t enable, pti_api_class api_class, pti_api_group_id group);

/**
 * @brief Report only the outermost API levels of each call stack (API report depth).
 *
 * A call stack has up to 3 API levels, from the top: a SYCL call (PTI_VIEW_SYCL_API), the
 * Unified Runtime calls inside it (PTI_VIEW_RUNTIME_API) and the Level Zero calls inside those
 * (PTI_VIEW_DRIVER_API). PTI counts the levels from the top, among the enabled API views, and
 * reports only the first @p depth levels of each stack.
 *
 * The outermost level is the first API call that PTI sees in a stack, so it is not always a
 * SYCL call. With depth 1:
 * - a stack that starts with a SYCL call gives only the SYCL record;
 * - a stack with no SYCL call (for example a direct Unified Runtime call) gives only its
 *   Unified Runtime record;
 * - a stack with no SYCL and no Unified Runtime call (a direct Level Zero call) gives its
 *   Level Zero record.
 *
 * Only enabled API calls count as levels: if PTI_VIEW_SYCL_API is not enabled, or an API class
 * filter (ptiViewEnableRuntimeApiClass(), ptiViewEnableDriverApiClass()) removes a call, the
 * next reported call below it is the outermost level of the stack.
 *
 * - Depth 0 (the default) has no limit: PTI reports all API levels.
 * - A depth equal to or more than the number of enabled API views also reports all levels.
 * - To stop the records of an API level completely, disable its view (ptiViewDisable()).
 *
 * GPU records (kernels, memory copies, ...) are always reported: their own views control them.
 * When the stack of a GPU record has a reported API record, the GPU record has the correlation ID
 * of one of them, so the link from the API call to the GPU work stays complete.
 *
 * The depth is a global setting, not per thread, and independent of ptiViewEnable() and
 * ptiViewDisable(): it can be set before or after them, and it stays until the next call, also
 * across profiling sessions. With no API view enabled, it has no effect.
 *
 * Other threads can make SYCL, Unified Runtime or Level Zero calls at the same time. The new depth
 * applies to the call stacks that start after the call; stacks already open keep the old depth.
 *
 * @param depth  the number of the outermost API levels to report: 1, 2, ...; 0 = no limit
 * @return pti_result
 * - PTI_SUCCESS
 * - PTI_ERROR_NOT_IMPLEMENTED when the loaded PTI library does not have this function
 */
pti_result PTI_EXPORT
ptiViewSetApiReportDepth(uint32_t depth);

/**
 * @brief Return the API report depth set by ptiViewSetApiReportDepth() (0 = no limit).
 *
 * On an error, @p depth is not changed.
 *
 * @param depth  [out] the current depth
 * @return pti_result
 * - PTI_SUCCESS
 * - PTI_ERROR_BAD_ARGUMENT when @p depth is nullptr
 * - PTI_ERROR_NOT_IMPLEMENTED when the loaded PTI library does not have this function
 */
pti_result PTI_EXPORT
ptiViewGetApiReportDepth(uint32_t* depth);

#if defined(__cplusplus)
}
#endif

#endif  // INCLUDE_PTI_VIEW_H_
