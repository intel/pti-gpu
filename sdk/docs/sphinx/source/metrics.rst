PTI Metrics API Reference
##########################

This section provides API documentation for the PTI Metrics API (device-level metrics sampling).

.. note::
   This page documents the **Metrics API** for device-level time-based and event-based metrics sampling. For per-kernel metrics collection, see :doc:`metrics_scope`.

Overview
========

The **Metrics API** provides time-based and event-based sampling of hardware performance metrics across application runtime. This API provides system-level performance monitoring without kernel-level granularity.

The API includes:

* **Enable/Disable Functions** - Turn metrics collection on and off on the devices at runtime
* **Device Discovery Functions** - Enumerate devices that support metrics collection
* **Metric Discovery Functions** - Discover available metric groups and individual metrics
* **Collection Control Functions** - Configure, start, stop, pause, and resume collection
* **Data Retrieval Functions** - Retrieve calculated metrics data
* **Structures** - Device properties, metric properties, and collection parameters
* **Enumerators** - Metric group types, metric types, and value types

----

Detailed API Documentation
===========================

Enable/Disable Functions
------------------------

Metrics must be enabled before any other Metrics API function is called, either by calling
``ptiMetricsEnable`` or by setting the ``ZET_ENABLE_METRICS=1`` environment variable before the process
starts. ``ptiMetricsEnable`` works only if the installed driver supports enabling metrics at runtime;
otherwise it returns ``PTI_ERROR_METRICS_RUNTIME_ENABLE_UNSUPPORTED`` and the environment variable must
be used instead (this is the case with LTS drivers).

Calls are reference counted per device, so every ``ptiMetricsEnable`` call must be matched with a
``ptiMetricsDisable`` call. Metrics are disabled on a device only once its last reference is released.

.. doxygenfunction:: ptiMetricsEnable

.. doxygenfunction:: ptiMetricsDisable

Device Discovery Functions
--------------------------

.. doxygenfunction:: ptiMetricsGetDevices

Metric Discovery Functions
--------------------------

.. doxygenfunction:: ptiMetricsGetMetricGroups

.. doxygenfunction:: ptiMetricsGetMetricsProperties

Collection Control Functions
----------------------------

.. doxygenfunction:: ptiMetricsConfigureCollection

.. doxygenfunction:: ptiMetricsStartCollection

.. doxygenfunction:: ptiMetricsStartCollectionPaused

.. doxygenfunction:: ptiMetricsPauseCollection

.. doxygenfunction:: ptiMetricsResumeCollection

.. doxygenfunction:: ptiMetricsStopCollection

Data Retrieval Functions
-------------------------

.. doxygenfunction:: ptiMetricsGetCalculatedData

Sample time
^^^^^^^^^^^

Each sample of a time-based metric group (``PTI_METRIC_GROUP_TYPE_TIME_BASED``) has a timestamp, the
``QueryBeginTime`` metric (type ``PTI_METRIC_TYPE_TIMESTAMP``, in nanoseconds):

* **It marks the end of the sample interval**, despite its name. The values of a sample describe the
  interval ``[QueryBeginTime - GpuTime, QueryBeginTime]``, where ``GpuTime`` is the length of the sample
  interval in nanoseconds, reported as a metric of the same sample. During a continuous collection
  the samples are normally back to back: a sample starts where the previous one ends, to within a
  few microseconds. The description of the metric returned by ``ptiMetricsGetMetricsProperties``,
  "The measurement begin time", is not correct for time-based samples. The driver team is aware of
  it, so the description may change, for example with a new metric of a correct name as an alias.
* **It is reported in the same clock as PTI View records**: the clock set with
  ``ptiViewSetTimestampCallback``, real time by default. Samples can be placed on one timeline with
  kernels and API calls without any conversion. Set the callback before the collection is started
  and do not change it during the collection: samples taken up to about 10 ms after a change can
  still be reported in the previous clock.
* **A timestamp of 0 means that PTI could not convert the sample time to the user clock**, for
  example when no time synchronization between the device and the host succeeded after the last
  start or resume of the collection.

Only the timestamp is converted to the user clock: ``GpuTime`` is a duration measured with the device
timer. The interval ``[QueryBeginTime - GpuTime, QueryBeginTime]`` and the back to back samples are
therefore very close for a user clock that advances at the rate of real time, as the default one
does; the default user clock, real time, can run a little faster or slower than the device timer.
With a user clock that runs 0.1% fast, the start of a 1 ms sample computed this way is 1 microsecond
late.

Pause and resume take effect asynchronously. The device is sampled until shortly after
``ptiMetricsPauseCollection`` returns, and sampling starts again shortly after
``ptiMetricsResumeCollection`` returns. If the collection is resumed very soon after it is paused,
sampling may not stop at all. The ``GpuTime`` of the first sample after a resume may reach back to
the last sample before the pause.

Use ``GpuTime``, not the requested ``_sampling_interval``, as the length of a sample:

* The driver can change the requested period to the nearest supported value. On an Intel Arc
  B-series GPU it rounds down, to about half of the requested period at most: 1 ms gives samples of
  853.3 microseconds, 5 ms gives 3.41 ms and 10 ms gives 6.83 ms.
* A sample can be shorter than the period, for example when the device writes an extra report at a
  context switch. It still starts where the previous sample ends.

The samples cover the collection only approximately. The first sample starts within about one
sampling period of the moment ``ptiMetricsStartCollection`` returns, before or after it. The last
sample can end up to three sampling periods before ``ptiMetricsStopCollection`` is called, and the
device activity after it is not reported. To cover a region of interest, start the collection at
least one sampling period before the region and stop it at least three sampling periods after it.

For example, to find the samples that overlap a kernel reported by PTI View, compare
``[QueryBeginTime - GpuTime, QueryBeginTime]`` of each sample with ``[_start_timestamp, _end_timestamp]``
of the ``pti_view_record_kernel`` record.

Structures
----------

.. doxygenstruct:: pti_device_properties_t
   :members:

.. doxygenstruct:: pti_pci_properties_t
   :members:

.. doxygenstruct:: pti_metric_properties_t
   :members:

.. doxygenstruct:: pti_metrics_group_properties_t
   :members:

.. doxygenstruct:: pti_metrics_group_collection_params_t
   :members:

.. doxygenunion:: pti_value_t

Enumerators
-----------

.. doxygenenum:: pti_metrics_group_type

.. doxygenenum:: pti_metric_type

.. doxygenenum:: pti_metric_value_type

Type Definitions
----------------

.. doxygentypedef:: pti_device_handle_t

.. doxygentypedef:: pti_metrics_group_handle_t
