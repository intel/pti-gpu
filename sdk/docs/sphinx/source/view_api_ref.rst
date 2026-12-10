PTI View API Reference
######################

This section provides API documentation for the PTI View API (tracing and profiling).

.. note::
   This page documents the **PTI View API** for tracing GPU activities. For hardware metrics collection, see :doc:`metrics_scope` and :doc:`metrics`.

Overview
========

The PTI View API provides tracing capabilities for GPU operations. The API includes:

* **Core Functions** - Enable/disable tracing, set callbacks, manage views
* **Helper Functions** - Utility functions for string conversion
* **Structures** - Data structures for profiling records
* **Enumerators** - View types, result codes, memory types
* **Function Pointers** - Callback function signatures

Core Functions
==============

* :ref:`ptiViewSetCallbacks <ptiViewSetCallbacks>` - Register callback functions
* :ref:`ptiViewEnable <ptiViewEnable>` - Enable a profiling view
* :ref:`ptiViewDisable <ptiViewDisable>` - Disable a profiling view
* :ref:`ptiViewGPULocalAvailable <ptiViewGPULocalAvailable>` - Check on-demand collection support
* :ref:`ptiFlushAllViews <ptiFlushAllViews>` - Flush all pending records
* :ref:`ptiViewGetNextRecord <ptiViewGetNextRecord>` - Retrieve next record
* :ref:`ptiViewPushExternalCorrelationId <ptiViewPushExternalCorrelationId>` - Push correlation ID
* :ref:`ptiViewPopExternalCorrelationId <ptiViewPopExternalCorrelationId>` - Pop correlation ID
* :ref:`ptiViewGetTimestamp <ptiViewGetTimestamp>` - Get current timestamp
* :ref:`ptiViewSetTimestampCallback <ptiViewSetTimestampCallback>` - Set custom timestamp function
* :ref:`ptiViewGetApiIdName <ptiViewGetApiIdName>` - Get API name from ID
* :ref:`ptiViewEnableDriverApi <ptiViewEnableDriverApi>` - Enable/disable specific driver API
* :ref:`ptiViewEnableRuntimeApi <ptiViewEnableRuntimeApi>` - Enable/disable specific runtime API
* :ref:`ptiViewEnableDriverApiClass <ptiViewEnableDriverApiClass>` - Enable/disable driver API class
* :ref:`ptiViewEnableRuntimeApiClass <ptiViewEnableRuntimeApiClass>` - Enable/disable runtime API class
* :ref:`ptiViewSetApiReportDepth <ptiViewSetApiReportDepth>` - Report only the outermost API levels of each call stack
* :ref:`ptiViewGetApiReportDepth <ptiViewGetApiReportDepth>` - Get the API report depth

Helper Functions
================

* :ref:`ptiViewOverheadKindToString <ptiViewOverheadKindToString>` - Convert overhead kind to string
* :ref:`ptiViewMemoryTypeToString <ptiViewMemoryTypeToString>` - Convert memory type to string
* :ref:`ptiViewMemcpyTypeToString <ptiViewMemcpyTypeToString>` - Convert memcpy type to string

Structures
==========

Record structures contain profiling data passed to callbacks:

* :ref:`pti_view_record_base <pti_view_record_base>` - Base record structure
* :ref:`pti_view_record_api <pti_view_record_api>` - API call record (SYCL, Unified Runtime, Level Zero)
* :ref:`pti_view_record_kernel <pti_view_record_kernel>` - GPU kernel record
* :ref:`pti_view_record_kernel_v2 <pti_view_record_kernel_v2>` - GPU kernel record v2 (extended)
* :ref:`pti_view_record_kernel_v3 <pti_view_record_kernel_v3>` - GPU kernel record v3 (adds the launch geometry and kernel resources)
* :ref:`pti_view_record_memory_copy <pti_view_record_memory_copy>` - Memory copy record
* :ref:`pti_view_record_memory_copy_v2 <pti_view_record_memory_copy_v2>` - Memory copy record v2 (extended)
* :ref:`pti_view_record_memory_copy_p2p <pti_view_record_memory_copy_p2p>` - Peer-to-peer copy record
* :ref:`pti_view_record_memory_copy_p2p_v2 <pti_view_record_memory_copy_p2p_v2>` - Peer-to-peer copy record v2 (extended)
* :ref:`pti_view_record_memory_copy_p2p_v3 <pti_view_record_memory_copy_p2p_v3>` - Peer-to-peer copy record v3 (adds the executing device)
* :ref:`pti_view_record_memory_fill <pti_view_record_memory_fill>` - Memory fill record
* :ref:`pti_view_record_memory_fill_v2 <pti_view_record_memory_fill_v2>` - Memory fill record v2 (extended)
* :ref:`pti_view_record_synchronization <pti_view_record_synchronization>` - Synchronization record
* :ref:`pti_view_record_external_correlation <pti_view_record_external_correlation>` - External correlation record
* :ref:`pti_view_record_overhead <pti_view_record_overhead>` - Overhead record
* :ref:`pti_view_record_comms <pti_view_record_comms>` - Communication record (oneCCL, Linux only)
* :ref:`pti_view_record_comms_v2 <pti_view_record_comms_v2>` - Communication record v2 (extended)

Enumerators
===========

* :ref:`pti_result <pti_result>` - Function return status codes
* :ref:`pti_view_kind <pti_view_kind>` - View type identifiers
* :ref:`pti_view_external_kind <pti_view_external_kind>` - External correlation types
* :ref:`pti_view_overhead_kind <pti_view_overhead_kind>` - Overhead types
* :ref:`pti_view_memory_type <pti_view_memory_type>` - Memory location types
* :ref:`pti_view_memcpy_type <pti_view_memcpy_type>` - Memory copy direction types
* :ref:`pti_view_synchronization_type <pti_view_synchronization_type>` - Synchronization operation types
* :ref:`pti_api_group_id <pti_api_group_id>` - API group identifiers (Level-Zero, SYCL, OpenCL)
* :ref:`pti_api_class <pti_api_class>` - API class categories for filtering

Function Pointer Typedefs
==========================

Callback function signatures:

* :ref:`pti_fptr_buffer_completed <pti_fptr_buffer_completed>` - Buffer completed callback
* :ref:`pti_fptr_buffer_requested <pti_fptr_buffer_requested>` - Buffer requested callback

----

Detailed API Documentation
===========================

Core Functions
--------------

.. _ptiViewSetCallbacks:
.. doxygenfunction:: ptiViewSetCallbacks

.. _ptiViewEnable:
.. doxygenfunction:: ptiViewEnable

.. _ptiViewDisable:
.. doxygenfunction:: ptiViewDisable

.. _ptiViewGPULocalAvailable:
.. doxygenfunction:: ptiViewGPULocalAvailable

.. _ptiFlushAllViews:
.. doxygenfunction:: ptiFlushAllViews

.. _ptiViewGetNextRecord:
.. doxygenfunction:: ptiViewGetNextRecord

.. _ptiViewPushExternalCorrelationId:
.. doxygenfunction:: ptiViewPushExternalCorrelationId

.. _ptiViewPopExternalCorrelationId:
.. doxygenfunction:: ptiViewPopExternalCorrelationId

.. _ptiViewGetTimestamp:
.. doxygenfunction:: ptiViewGetTimestamp

.. _ptiViewSetTimestampCallback:
.. doxygenfunction:: ptiViewSetTimestampCallback

.. _ptiViewGetApiIdName:
.. doxygenfunction:: ptiViewGetApiIdName

.. _ptiViewEnableDriverApi:
.. doxygenfunction:: ptiViewEnableDriverApi

.. _ptiViewEnableRuntimeApi:
.. doxygenfunction:: ptiViewEnableRuntimeApi

.. _ptiViewEnableDriverApiClass:
.. doxygenfunction:: ptiViewEnableDriverApiClass

.. _ptiViewEnableRuntimeApiClass:
.. doxygenfunction:: ptiViewEnableRuntimeApiClass

.. _ptiViewSetApiReportDepth:
.. doxygenfunction:: ptiViewSetApiReportDepth

.. _ptiViewGetApiReportDepth:
.. doxygenfunction:: ptiViewGetApiReportDepth

Helper Functions
----------------

.. _ptiViewOverheadKindToString:
.. doxygenfunction:: ptiViewOverheadKindToString

.. _ptiViewMemoryTypeToString:
.. doxygenfunction:: ptiViewMemoryTypeToString

.. _ptiViewMemcpyTypeToString:
.. doxygenfunction:: ptiViewMemcpyTypeToString

Structures
----------

.. _pti_view_record_base:
.. doxygenstruct::   pti_view_record_base
   :members:

.. _pti_view_record_api:
.. doxygenstruct::   pti_view_record_api
   :members:

.. _pti_view_record_kernel:
.. doxygenstruct::   pti_view_record_kernel
   :members:

.. _pti_view_record_kernel_v2:
.. doxygenstruct::   pti_view_record_kernel_v2
   :members:

.. _pti_view_record_kernel_v3:
.. doxygenstruct::   pti_view_record_kernel_v3
   :members:

.. _pti_view_record_memory_copy:
.. doxygenstruct::   pti_view_record_memory_copy
   :members:

.. _pti_view_record_memory_copy_v2:
.. doxygenstruct::   pti_view_record_memory_copy_v2
   :members:

.. _pti_view_record_memory_copy_p2p:
.. doxygenstruct::   pti_view_record_memory_copy_p2p
   :members:

.. _pti_view_record_memory_copy_p2p_v2:
.. doxygenstruct::   pti_view_record_memory_copy_p2p_v2
   :members:

.. _pti_view_record_memory_copy_p2p_v3:
.. doxygenstruct::   pti_view_record_memory_copy_p2p_v3
   :members:

.. _pti_view_record_memory_fill:
.. doxygenstruct::   pti_view_record_memory_fill
   :members:

.. _pti_view_record_memory_fill_v2:
.. doxygenstruct::   pti_view_record_memory_fill_v2
   :members:

.. _pti_view_record_synchronization:
.. doxygenstruct::   pti_view_record_synchronization
   :members:

.. _pti_view_record_external_correlation:
.. doxygenstruct::   pti_view_record_external_correlation
   :members:

.. _pti_view_record_overhead:
.. doxygenstruct::   pti_view_record_overhead
   :members:

.. _pti_view_record_comms:
.. doxygenstruct::   pti_view_record_comms
   :members:

.. _pti_view_record_comms_v2:
.. doxygenstruct::   pti_view_record_comms_v2
   :members:

Communication record metadata
-----------------------------

PTI emits ``pti_view_record_comms_v2`` for ``PTI_VIEW_COMMUNICATION``. Its
initial fields match the unchanged ``pti_view_record_comms`` layout, so
existing applications can continue reading the original fields and advancing
through buffers with ``ptiViewGetNextRecord``.

PTI populates the following ``pti_view_record_comms_v2`` fields from oneCCL
ITT metadata:

* ``_communicator_id``: the communicator ID, from ``comm_id``.
* ``_parent_communicator_id``: the parent communicator ID, from ``parent_comm_id``.
* ``_rank``: the process's rank within the communicator, from ``rank``.
* ``_sequence_number``: the collective or point-to-point sequence number, from ``seq_id``.

All four fields are unsigned 64-bit integers. If oneCCL does not provide the
corresponding metadata, the communicator ID fields and ``_sequence_number``
remain zero, and ``_rank`` is set to ``UINT64_MAX``. Zero remains a valid rank;
PTI also preserves a zero ``seq_id`` value when supplied by oneCCL.

Use ``pti_view_record_comms_v2`` and the updated PTI headers and library to
access the parent communicator ID and rank. Legacy consumers do not need
to change their record type.

``pti_view_record_comms_v2`` requires PTI 1.3 or later at runtime. Older PTI
libraries emit only the ``pti_view_record_comms`` fields, so reading the
extended fields would access memory beyond the end of the record. Because all
PTI 1.x releases share the ``libpti_view.so.1`` soname, the dynamic loader does
not detect this mismatch. Applications that may run against an older PTI
runtime should check ``ptiVersion()`` before reading the extended fields and
otherwise read only the ``pti_view_record_comms`` fields. The
``view_record_versioned`` sample demonstrates this pattern.

Enumerators
-----------

.. _pti_result:
.. doxygenenum:: pti_result

.. _pti_view_kind:
.. doxygenenum:: pti_view_kind

.. _pti_view_external_kind:
.. doxygenenum:: pti_view_external_kind

.. _pti_view_overhead_kind:
.. doxygenenum:: pti_view_overhead_kind

.. _pti_view_memory_type:
.. doxygenenum:: pti_view_memory_type

.. _pti_view_memcpy_type:
.. doxygenenum:: pti_view_memcpy_type

.. _pti_view_synchronization_type:
.. doxygenenum:: pti_view_synchronization_type

.. _pti_api_group_id:
.. doxygenenum:: pti_api_group_id

.. _pti_api_class:
.. doxygenenum:: pti_api_class

Function Pointer Typedefs
--------------------------

.. _pti_fptr_buffer_completed:
.. doxygentypedef:: pti_fptr_buffer_completed

.. _pti_fptr_buffer_requested:
.. doxygentypedef:: pti_fptr_buffer_requested
