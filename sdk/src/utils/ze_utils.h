//==============================================================
// Copyright (C) Intel Corporation
//
// SPDX-License-Identifier: MIT
// =============================================================

#ifndef PTI_UTILS_ZE_UTILS_H_
#define PTI_UTILS_ZE_UTILS_H_

#include <level_zero/loader/ze_loader.h>
#include <level_zero/ze_api.h>
#include <level_zero/zet_api.h>
#include <pti/pti_driver_levelzero_api_ids.h>

#include <algorithm>
#include <array>
#include <cassert>
#include <cstring>
#include <iomanip>
#include <limits>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

#include "demangle.h"
#include "overhead_kinds.h"
#include "pti_assert.h"

namespace utils {
namespace ze {

inline constexpr static uint32_t kIntelVendorId = 0x8086;
inline constexpr static uint32_t kBmgIpVersion = 0x05004000;
inline constexpr static uint32_t kNvlPIpVersion = 0x08c28000;
inline constexpr static uint32_t kCriIpVersion = 0x08c2c000;
inline constexpr std::string_view kCounterEventExtensionName = ZE_EVENT_POOL_COUNTER_BASED_EXP_NAME;

struct MemDeleter;
using TimestampBuffer = std::unique_ptr<_ze_kernel_timestamp_result_t, MemDeleter>;

inline std::vector<ze_driver_handle_t> GetDriverList() {
  ze_result_t status = ZE_RESULT_SUCCESS;

  uint32_t driver_count = 0;
  overhead::Init();
  status = zeDriverGet(&driver_count, nullptr);
  overhead_fini(zeDriverGet_id);
  PTI_ASSERT(status == ZE_RESULT_SUCCESS);

  if (driver_count == 0) {
    return std::vector<ze_driver_handle_t>();
  }

  std::vector<ze_driver_handle_t> driver_list(driver_count);
  overhead::Init();
  status = zeDriverGet(&driver_count, driver_list.data());
  overhead_fini(zeDriverGet_id);
  PTI_ASSERT(status == ZE_RESULT_SUCCESS);

  return driver_list;
}

inline std::vector<ze_driver_extension_properties_t> GetDriverExtensions(
    ze_driver_handle_t driver) {
  PTI_ASSERT(driver != nullptr);
  ze_result_t status = ZE_RESULT_SUCCESS;

  uint32_t extension_count = 0;

  {
    overhead::ScopedOverheadCollector overhead_collector(zeDriverGetExtensionProperties_id);
    status = zeDriverGetExtensionProperties(driver, &extension_count, nullptr);
  }
  PTI_ASSERT(status == ZE_RESULT_SUCCESS);

  if (extension_count == 0) {
    return std::vector<ze_driver_extension_properties_t>();
  }

  std::vector<ze_driver_extension_properties_t> extension_list(extension_count);

  overhead::ScopedOverheadCollector overhead_collector(zeDriverGetExtensionProperties_id);
  status = zeDriverGetExtensionProperties(driver, &extension_count, extension_list.data());
  PTI_ASSERT(status == ZE_RESULT_SUCCESS);

  return extension_list;
}

inline bool IsDriverExtensionSupported(ze_driver_handle_t driver, std::string_view extension_name) {
  const auto extensions = GetDriverExtensions(driver);
  return std::any_of(extensions.cbegin(), extensions.cend(),
                     [&](const ze_driver_extension_properties_t& extension) {
                       return std::string_view(extension.name) == extension_name;
                     });
}

inline void* GetExtensionFunctionAddr(ze_driver_handle_t driver, const char* function_name) {
  PTI_ASSERT(driver != nullptr);
  PTI_ASSERT(function_name != nullptr);
  void* function_addr = nullptr;
  overhead::ScopedOverheadCollector overhead_collector(zeDriverGetExtensionFunctionAddress_id);
  ze_result_t status = zeDriverGetExtensionFunctionAddress(driver, function_name, &function_addr);
  if (status != ZE_RESULT_SUCCESS) {
    return nullptr;
  }
  return function_addr;
}

inline std::vector<ze_device_handle_t> GetDeviceList(ze_driver_handle_t driver) {
  PTI_ASSERT(driver != nullptr);
  ze_result_t status = ZE_RESULT_SUCCESS;

  uint32_t device_count = 0;
  overhead::Init();
  status = zeDeviceGet(driver, &device_count, nullptr);
  overhead_fini(zeDriverGet_id);
  PTI_ASSERT(status == ZE_RESULT_SUCCESS);

  if (device_count == 0) {
    return std::vector<ze_device_handle_t>();
  }

  std::vector<ze_device_handle_t> device_list(device_count);
  overhead::Init();
  status = zeDeviceGet(driver, &device_count, device_list.data());
  overhead_fini(zeDriverGet_id);
  PTI_ASSERT(status == ZE_RESULT_SUCCESS);

  return device_list;
}

inline std::vector<ze_device_handle_t> GetDeviceList(
    const std::vector<ze_driver_handle_t>& driver_list) {
  std::vector<ze_device_handle_t> device_list;
  for (auto* driver : driver_list) {
    for (auto* device : utils::ze::GetDeviceList(driver)) {
      device_list.push_back(device);
    }
  }
  return device_list;
}

inline std::vector<ze_device_handle_t> GetDeviceList() { return GetDeviceList(GetDriverList()); }

// Remove duplicate device handles while preserving discovery order (O(n) using unordered_set).
// The same physical device can be reported by more than one driver handle, so any code that
// enumerates devices across all drivers must deduplicate before using the result as a set.
inline void DedupDeviceList(std::vector<ze_device_handle_t>& device_list) {
  std::unordered_set<ze_device_handle_t> seen;
  auto end =
      std::remove_if(device_list.begin(), device_list.end(),
                     [&seen](ze_device_handle_t device) { return !seen.insert(device).second; });
  device_list.erase(end, device_list.end());
}

// Enumerate the devices of the given drivers with duplicates removed. Prefer this over calling
// GetDeviceList() followed by DedupDeviceList() -- callers that need a device *set* almost always
// want both steps, and returning by value keeps the deduplication from being forgotten.
inline std::vector<ze_device_handle_t> GetUniqueDeviceList(
    const std::vector<ze_driver_handle_t>& driver_list) {
  std::vector<ze_device_handle_t> device_list = GetDeviceList(driver_list);
  DedupDeviceList(device_list);
  return device_list;
}

inline std::vector<ze_device_handle_t> GetUniqueDeviceList() {
  return GetUniqueDeviceList(GetDriverList());
}

inline std::vector<ze_device_handle_t> GetSubDeviceList(ze_device_handle_t device) {
  PTI_ASSERT(device != nullptr);
  ze_result_t status = ZE_RESULT_SUCCESS;

  uint32_t sub_device_count = 0;
  overhead::Init();
  status = zeDeviceGetSubDevices(device, &sub_device_count, nullptr);
  overhead_fini(zeDeviceGetSubDevices_id);
  PTI_ASSERT(status == ZE_RESULT_SUCCESS);

  if (sub_device_count == 0) {
    return std::vector<ze_device_handle_t>();
  }

  std::vector<ze_device_handle_t> sub_device_list(sub_device_count);
  overhead::Init();
  status = zeDeviceGetSubDevices(device, &sub_device_count, sub_device_list.data());
  overhead_fini(zeDeviceGetSubDevices_id);
  PTI_ASSERT(status == ZE_RESULT_SUCCESS);

  return sub_device_list;
}

inline ze_driver_handle_t GetGpuDriver(std::size_t pti_device_id) {
  std::vector<ze_driver_handle_t> driver_list;

  for (auto* driver : GetDriverList()) {
    for (auto* device : GetDeviceList(driver)) {
      ze_device_properties_t props;
      std::memset(&props, 0, sizeof(props));
      props.stype = ZE_STRUCTURE_TYPE_DEVICE_PROPERTIES;
      props.pNext = nullptr;
      overhead::Init();
      ze_result_t status = zeDeviceGetProperties(device, &props);
      overhead_fini(zeDeviceGetProperties_id);
      PTI_ASSERT(status == ZE_RESULT_SUCCESS);
      if (props.type == ZE_DEVICE_TYPE_GPU) {
        driver_list.push_back(driver);
      }
    }
  }

  if (driver_list.empty()) {
    return nullptr;
  }

  if (pti_device_id >= driver_list.size()) {
    return nullptr;
  }

  return driver_list[pti_device_id];
}

inline ze_device_handle_t GetGpuDevice(std::size_t pti_device_id) {
  std::vector<ze_device_handle_t> device_list;

  for (auto* driver : GetDriverList()) {
    for (auto* device : GetDeviceList(driver)) {
      ze_device_properties_t props;
      std::memset(&props, 0, sizeof(props));
      props.stype = ZE_STRUCTURE_TYPE_DEVICE_PROPERTIES;
      props.pNext = nullptr;
      overhead::Init();
      ze_result_t status = zeDeviceGetProperties(device, &props);
      overhead_fini(zeDeviceGetProperties_id);
      PTI_ASSERT(status == ZE_RESULT_SUCCESS);
      if (props.type == ZE_DEVICE_TYPE_GPU) {
        device_list.push_back(device);
      }
    }
  }

  if (device_list.empty()) {
    return nullptr;
  }

  if (pti_device_id >= device_list.size()) {
    return nullptr;
  }

  return device_list[pti_device_id];
}

inline ze_device_handle_t GetGpuDevice(const std::vector<ze_driver_handle_t>& drivers,
                                       std::size_t pti_device_id) {
  std::vector<ze_device_handle_t> device_list;

  for (auto* driver : drivers) {
    for (auto* device : GetDeviceList(driver)) {
      ze_device_properties_t props;
      std::memset(&props, 0, sizeof(props));
      props.stype = ZE_STRUCTURE_TYPE_DEVICE_PROPERTIES;
      props.pNext = nullptr;
      overhead::Init();
      ze_result_t status = zeDeviceGetProperties(device, &props);
      overhead_fini(zeDeviceGetProperties_id);
      PTI_ASSERT(status == ZE_RESULT_SUCCESS);
      if (props.type == ZE_DEVICE_TYPE_GPU) {
        device_list.push_back(device);
      }
    }
  }

  if (device_list.empty()) {
    return nullptr;
  }

  if (pti_device_id >= device_list.size()) {
    return nullptr;
  }

  return device_list[pti_device_id];
}

inline ze_device_handle_t GetGpuDevice(std::size_t pti_device_id, std::size_t pti_sub_device_id) {
  auto* device_handle = GetGpuDevice(pti_device_id);

  if (!device_handle) {
    return nullptr;
  }

  std::vector<ze_device_handle_t> sub_device_list = GetSubDeviceList(device_handle);

  if (sub_device_list.empty()) {
    return device_handle;
  }

  if (pti_sub_device_id >= sub_device_list.size()) {
    return nullptr;
  }

  return sub_device_list[pti_sub_device_id];
}

inline ze_context_handle_t GetContext(ze_driver_handle_t driver) {
  PTI_ASSERT(driver != nullptr);

  ze_result_t status = ZE_RESULT_SUCCESS;
  ze_context_handle_t context = nullptr;
  ze_context_desc_t context_desc = {ZE_STRUCTURE_TYPE_CONTEXT_DESC, nullptr, 0};

  overhead::Init();
  status = zeContextCreate(driver, &context_desc, &context);
  overhead_fini(zeContextCreate_id);
  PTI_ASSERT(status == ZE_RESULT_SUCCESS);
  return context;
}

inline std::string GetDeviceName(ze_device_handle_t device) {
  PTI_ASSERT(device != nullptr);
  ze_result_t status = ZE_RESULT_SUCCESS;
  ze_device_properties_t props;
  std::memset(&props, 0, sizeof(props));
  props.stype = ZE_STRUCTURE_TYPE_DEVICE_PROPERTIES;
  props.pNext = nullptr;
  overhead::Init();
  status = zeDeviceGetProperties(device, &props);
  overhead_fini(zeDeviceGetProperties_id);
  PTI_ASSERT(status == ZE_RESULT_SUCCESS);
  return static_cast<char*>(props.name);
}

inline std::string GetMetricTypedValue(const zet_typed_value_t& typed_value,
                                       uint8_t precision = 2) {
  std::stringstream stream;
  switch (typed_value.type) {
    case ZET_VALUE_TYPE_UINT32:
      return std::to_string(typed_value.value.ui32);
    case ZET_VALUE_TYPE_UINT64:
      return std::to_string(typed_value.value.ui64);
    case ZET_VALUE_TYPE_FLOAT32:
      stream << std::fixed << std::setprecision(precision) << typed_value.value.fp32;
      return stream.str();
    case ZET_VALUE_TYPE_FLOAT64:
      stream << std::fixed << std::setprecision(precision) << typed_value.value.fp64;
      return stream.str();
    case ZET_VALUE_TYPE_BOOL8:
      return std::to_string(static_cast<uint32_t>(typed_value.value.b8));
    default:
      break;
  }
  return "UNKNOWN";
}

inline uint32_t GetMetricCount(zet_metric_group_handle_t group) {
  PTI_ASSERT(group != nullptr);

  zet_metric_group_properties_t group_props;
  std::memset(&group_props, 0, sizeof(group_props));
  group_props.stype = ZET_STRUCTURE_TYPE_METRIC_GROUP_PROPERTIES;
  ze_result_t status = zetMetricGroupGetProperties(group, &group_props);
  PTI_ASSERT(status == ZE_RESULT_SUCCESS);

  return group_props.metricCount;
}

inline std::string GetMetricUnits(const char* units) {
  PTI_ASSERT(units != nullptr);

  std::string result = units;
  if (result.find("null") != std::string::npos) {
    result = "";
  } else if (result.find("percent") != std::string::npos) {
    result = "%";
  }

  return result;
}

inline std::vector<std::string> GetMetricList(zet_metric_group_handle_t group,
                                              bool add_units = true) {
  PTI_ASSERT(group != nullptr);

  uint32_t metric_count = GetMetricCount(group);
  PTI_ASSERT(metric_count > 0);

  std::vector<zet_metric_handle_t> metric_list(metric_count);
  ze_result_t status = zetMetricGet(group, &metric_count, metric_list.data());
  PTI_ASSERT(status == ZE_RESULT_SUCCESS);
  PTI_ASSERT(metric_count == metric_list.size());

  std::vector<std::string> name_list;
  name_list.reserve(metric_list.size());
  for (auto metric : metric_list) {
    zet_metric_properties_t metric_props{};
    metric_props.stype = ZET_STRUCTURE_TYPE_METRIC_PROPERTIES;
    metric_props.pNext = nullptr;

    status = zetMetricGetProperties(metric, &metric_props);
    PTI_ASSERT(status == ZE_RESULT_SUCCESS);

    std::string name = static_cast<const char*>(metric_props.name);
    std::string units = GetMetricUnits(static_cast<const char*>(metric_props.resultUnits));
    if (add_units && !units.empty()) {
      name += "[" + units + "]";
    }
    name_list.emplace_back(std::move(name));
  }

  return name_list;
}

inline size_t GetMetricId(const std::vector<std::string>& metric_list,
                          const std::string_view metric_name) {
  PTI_ASSERT(!metric_list.empty());
  PTI_ASSERT(!metric_name.empty());

  for (size_t i = 0; i < metric_list.size(); ++i) {
    if (metric_list[i].find(metric_name) == 0) {
      return i;
    }
  }

  return metric_list.size();
}

/* Find all metric groups for given device regardless of type
 *
 * @param[in] device Target device
 * @param[out] metric_groups Vector of metric groups found
 */
inline void FindMetricGroups(ze_device_handle_t device,
                             std::vector<zet_metric_group_handle_t>& metric_groups) {
  PTI_ASSERT(device != nullptr);

  ze_result_t status = ZE_RESULT_SUCCESS;
  uint32_t group_count = 0;
  status = zetMetricGroupGet(device, &group_count, nullptr);
  PTI_ASSERT(status == ZE_RESULT_SUCCESS);
  if (group_count == 0) {
    return;
  }

  std::vector<zet_metric_group_handle_t> group_list(group_count, nullptr);
  status = zetMetricGroupGet(device, &group_count, group_list.data());
  PTI_ASSERT(status == ZE_RESULT_SUCCESS);

  for (uint32_t i = 0; i < group_count; ++i) {
    metric_groups.push_back(group_list[i]);
  }
}

inline std::string GetKernelName(ze_kernel_handle_t kernel, bool demangle = false) {
  PTI_ASSERT(kernel != nullptr);

  size_t size = 0;
  overhead::Init();
  ze_result_t status = zeKernelGetName(kernel, &size, nullptr);
  overhead_fini(zeKernelGetName_id);
  PTI_ASSERT(status == ZE_RESULT_SUCCESS);
  PTI_ASSERT(size > 0);

  std::vector<char> name(size);
  overhead::Init();
  status = zeKernelGetName(kernel, &size, name.data());
  overhead_fini(zeKernelGetName_id);
  PTI_ASSERT(status == ZE_RESULT_SUCCESS);
  PTI_ASSERT(name[size - 1] == '\0');

  if (demangle) {
    return utils::Demangle(name.data());
  }
  return std::string(name.begin(), name.end() - 1);
}

inline ze_result_t GetDeviceTimestamps(ze_device_handle_t device, uint64_t* host_timestamp,
                                       uint64_t* device_timestamp) {
  PTI_ASSERT(device != nullptr);
  PTI_ASSERT(host_timestamp != nullptr);
  PTI_ASSERT(device_timestamp != nullptr);
  overhead::Init();
  ze_result_t status = zeDeviceGetGlobalTimestamps(device, host_timestamp, device_timestamp);
  overhead_fini(zeDeviceGetGlobalTimestamps_id);
  return status;
}

inline uint64_t GetDeviceTimerFrequency(ze_device_handle_t device) {
  PTI_ASSERT(device != nullptr);
  ze_device_properties_t props;
  std::memset(&props, 0, sizeof(props));
  props.stype = ZE_STRUCTURE_TYPE_DEVICE_PROPERTIES_1_2;
  props.pNext = nullptr;
  overhead::Init();
  ze_result_t status = zeDeviceGetProperties(device, &props);
  overhead_fini(zeDeviceGetProperties_id);
  PTI_ASSERT(status == ZE_RESULT_SUCCESS);
  return props.timerResolution;
}

inline uint64_t GetDeviceTimestampMask(ze_device_handle_t device) {
  PTI_ASSERT(device != nullptr);
  ze_device_properties_t props;
  std::memset(&props, 0, sizeof(props));
  props.stype = ZE_STRUCTURE_TYPE_DEVICE_PROPERTIES_1_2;
  props.pNext = nullptr;
  overhead::Init();
  ze_result_t status = zeDeviceGetProperties(device, &props);
  overhead_fini(zeDeviceGetProperties_id);
  PTI_ASSERT(status == ZE_RESULT_SUCCESS);

  return ((props.kernelTimestampValidBits == 64)
              ? (std::numeric_limits<uint64_t>::max)()
              : ((1ULL << props.kernelTimestampValidBits) - 1ULL));
}

inline uint64_t GetMetricTimestampMask(ze_device_handle_t device) {
  ze_device_properties_t props;
  std::memset(&props, 0, sizeof(props));
  props.stype = ZE_STRUCTURE_TYPE_DEVICE_PROPERTIES_1_2;
  overhead::Init();
  ze_result_t status = zeDeviceGetProperties(device, &props);
  overhead_fini(zeDeviceGetProperties_id);
  PTI_ASSERT(status == ZE_RESULT_SUCCESS);
  uint32_t devicemask = (props.deviceId & 0xFF00);
  if ((devicemask == 0x5600) || (devicemask == 0x4F00) || (devicemask == 0x0B00)) {
    return (1ull << (props.kernelTimestampValidBits - 1)) - 1ull;
  } else {
    return ((props.kernelTimestampValidBits == 64)
                ? (std::numeric_limits<uint64_t>::max)()
                : ((1ull << props.kernelTimestampValidBits) - 1ull));
  }
}

// Frequency and timestamp mask of the metric timer of the group, the timer of the timestamps of its
// samples. Returns false, leaving frequency and mask unchanged, if the driver does not report them.
inline bool GetMetricGroupTimerProperties(zet_metric_group_handle_t group, uint64_t& frequency,
                                          uint64_t& mask) {
  PTI_ASSERT(group != nullptr);
  zet_metric_global_timestamps_resolution_exp_t timer_props;
  std::memset(&timer_props, 0, sizeof(timer_props));
  timer_props.stype = ZET_STRUCTURE_TYPE_METRIC_GLOBAL_TIMESTAMPS_RESOLUTION_EXP;
  zet_metric_group_properties_t group_props;
  std::memset(&group_props, 0, sizeof(group_props));
  group_props.stype = ZET_STRUCTURE_TYPE_METRIC_GROUP_PROPERTIES;
  group_props.pNext = &timer_props;
  ze_result_t status = zetMetricGroupGetProperties(group, &group_props);
  if (status != ZE_RESULT_SUCCESS || timer_props.timerResolution == 0 ||
      timer_props.timestampValidBits == 0 || timer_props.timestampValidBits > 64) {
    return false;
  }
  frequency = timer_props.timerResolution;
  mask = (timer_props.timestampValidBits == 64) ? (std::numeric_limits<uint64_t>::max)()
                                                : ((1ULL << timer_props.timestampValidBits) - 1ULL);
  return true;
}

inline std::optional<ze_api_version_t> GetDriverApiVersion(ze_driver_handle_t driver) {
  ze_api_version_t version = ZE_API_VERSION_FORCE_UINT32;
  overhead::ScopedOverheadCollector overhead_collector(zeDriverGetApiVersion_id);
  auto status = zeDriverGetApiVersion(driver, &version);
  if (status != ZE_RESULT_SUCCESS) {
    return std::nullopt;
  }
  return version;
}

inline ze_api_version_t GetDriverVersion(ze_driver_handle_t driver) {
  PTI_ASSERT(driver != nullptr);
  auto version = GetDriverApiVersion(driver);
  PTI_ASSERT(version.has_value());
  // PTI_ASSERT aborts on an empty optional, so value() cannot throw here.
  // coverity[fun_call_w_exception : FALSE]
  return version.value();
}

inline bool GetDeviceTimerFrequency_TimestampMask_UUID(ze_device_handle_t device,
                                                       uint64_t& timer_frequency,
                                                       uint64_t& timestamp_mask,
                                                       ze_device_uuid_t& uuid) {
  PTI_ASSERT(device != nullptr);

  ze_device_properties_t props;
  std::memset(&props, 0, sizeof(props));
  props.stype = ZE_STRUCTURE_TYPE_DEVICE_PROPERTIES_1_2;
  props.pNext = nullptr;
  overhead::Init();
  ze_result_t status = zeDeviceGetProperties(device, &props);
  overhead_fini(zeDeviceGetProperties_id);
  PTI_ASSERT(status == ZE_RESULT_SUCCESS);

  timer_frequency = props.timerResolution;
  timestamp_mask = (props.kernelTimestampValidBits == 64)
                       ? (std::numeric_limits<uint64_t>::max)()
                       : ((1ULL << props.kernelTimestampValidBits) - 1ULL);
  std::copy_n(props.uuid.id, ZE_MAX_DEVICE_UUID_SIZE, uuid.id);
  return true;
}

inline bool GetDeviceUuid(ze_device_handle_t device, uint8_t* uuid, bool measure_overhead = false) {
  PTI_ASSERT(device != nullptr);

  ze_device_properties_t props;
  std::memset(&props, 0, sizeof(props));
  props.stype = ZE_STRUCTURE_TYPE_DEVICE_PROPERTIES_1_2;
  props.pNext = nullptr;
  if (measure_overhead) {
    overhead::Init();
  }
  ze_result_t status = zeDeviceGetProperties(device, &props);
  if (measure_overhead) {
    overhead_fini(zeDeviceGetProperties_id);
  }
  if (status != ZE_RESULT_SUCCESS) {
    return false;
  }
  std::copy_n(props.uuid.id, ZE_MAX_DEVICE_UUID_SIZE, uuid);
  return true;
}

inline ze_api_version_t GetVersion(const std::vector<ze_driver_handle_t>& driver_list) {
  if (driver_list.empty()) {
    return ZE_API_VERSION_FORCE_UINT32;
  }
  return GetDriverVersion(driver_list.front());
}

inline ze_api_version_t GetVersion() {
  auto driver_list = GetDriverList();
  return GetVersion(driver_list);
}

inline std::optional<zel_version_t> GetLoaderVersion() {
  constexpr std::string_view kLoaderComponentName = "loader";
  size_t number_of_components = 0;
  auto status = zelLoaderGetVersions(&number_of_components, nullptr);
  if (number_of_components == 0 || status != ZE_RESULT_SUCCESS) {
    return std::nullopt;
  }

  std::vector<zel_component_version_t> versions(number_of_components);

  status = zelLoaderGetVersions(&number_of_components, versions.data());
  if (status != ZE_RESULT_SUCCESS) {
    return std::nullopt;
  }

  for (const auto& component_version : versions) {
    if (!std::strncmp(component_version.component_name, kLoaderComponentName.data(),
                      kLoaderComponentName.size())) {
      return component_version.component_lib_version;
    }
  }

  return std::nullopt;
}

inline std::optional<uint32_t> GetGpuDeviceIpVersion(ze_device_handle_t device) {
  ze_device_ip_version_ext_t ip_version_ext_props{};
  ip_version_ext_props.stype = ZE_STRUCTURE_TYPE_DEVICE_IP_VERSION_EXT;
  ip_version_ext_props.pNext = nullptr;

  ze_device_properties_t props{};
  props.stype = ZE_STRUCTURE_TYPE_DEVICE_PROPERTIES_1_2;
  props.pNext = &ip_version_ext_props;

  auto status = zeDeviceGetProperties(device, &props);
  if (status != ZE_RESULT_SUCCESS || props.type != ZE_DEVICE_TYPE_GPU ||
      props.vendorId != kIntelVendorId) {
    return std::nullopt;
  }

  return static_cast<ze_device_ip_version_ext_t*>(props.pNext)->ipVersion;
}

inline std::optional<ze_driver_properties_t> GetDriverProperties(ze_driver_handle_t driver) {
  ze_driver_properties_t properties{};
  properties.stype = ZE_STRUCTURE_TYPE_DRIVER_PROPERTIES;
  properties.pNext = nullptr;
  auto status = zeDriverGetProperties(driver, &properties);
  if (status != ZE_RESULT_SUCCESS) {
    return std::nullopt;
  }
  return properties;
}

inline bool ContainsDeviceWithAtLeastIpVersion(const std::vector<ze_driver_handle_t>& driver_list,
                                               uint32_t ip_version) {
  const auto device_list = GetDeviceList(driver_list);
  return std::any_of(std::cbegin(device_list), std::cend(device_list),
                     [ip_version](ze_device_handle_t device) {
                       const auto dev_ip_version = GetGpuDeviceIpVersion(device);
                       return dev_ip_version && *dev_ip_version >= ip_version;
                     });
}

struct MemDeleter {
  ze_context_handle_t ctx = nullptr;
  void operator()(void* ptr) const {
    if (ctx && ptr) {
      overhead::ScopedOverheadCollector overhead_collector(zeMemFree_id);
      zeMemFree(ctx, ptr);
    }
  }
};

inline TimestampBuffer MakeTimestampBuffer(ze_context_handle_t ctx, size_t count) {
  assert(ctx != nullptr);
  assert(count != 0);
  void* timestamps = nullptr;

  // Align to cache line. It must also be multiple of `ze_kernel_timestamp_result_t` size, according
  // to Level Zero specification
  constexpr size_t kAlignment = 64;
  static_assert(kAlignment % sizeof(ze_kernel_timestamp_result_t) == 0);

  const ze_host_mem_alloc_desc_t alloc_desc{ZE_STRUCTURE_TYPE_HOST_MEM_ALLOC_DESC, nullptr, 0};
  ze_result_t result = ZE_RESULT_SUCCESS;

  {
    overhead::ScopedOverheadCollector overhead_collector(zeMemAllocHost_id);
    result = zeMemAllocHost(ctx, &alloc_desc, count * sizeof(ze_kernel_timestamp_result_t),
                            kAlignment, &timestamps);
  }
  if (result == ZE_RESULT_SUCCESS) {
    return TimestampBuffer{static_cast<ze_kernel_timestamp_result_t*>(timestamps), MemDeleter{ctx}};
  }
  return TimestampBuffer{nullptr};
}

}  // namespace ze
}  // namespace utils

#endif  // PTI_UTILS_ZE_UTILS_H_
