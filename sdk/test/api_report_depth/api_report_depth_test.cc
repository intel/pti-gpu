//==============================================================
// Copyright (C) Intel Corporation
//
// SPDX-License-Identifier: MIT
// =============================================================
//
// API report depth (ptiViewSetApiReportDepth, PTI-449): which API records PTI reports for each
// depth, and that every GPU and synchronization record keeps the correlation ID of a reported
// API record. The tests run the SYCL workload of sycl_api_records_fixture.h and skip with no
// Level Zero GPU.

#include <optional>
#include <ostream>

#include "sycl_api/sycl_api_records_fixture.h"

namespace {

const std::vector<pti_view_kind> kDepthViews = {
    PTI_VIEW_SYCL_API,           PTI_VIEW_RUNTIME_API,
    PTI_VIEW_DRIVER_API,         PTI_VIEW_DEVICE_SYNCHRONIZATION,
    PTI_VIEW_DEVICE_GPU_KERNEL,  PTI_VIEW_DEVICE_GPU_MEM_COPY,
    PTI_VIEW_DEVICE_GPU_MEM_FILL};

// What a SYCL record is linked to by its correlation ID
enum class LinkTarget { kGpuOperation, kDriverApi };

// A SYCL record and the name of the first record of the target with the same ID (none: no link)
struct SyclLink {
  std::string sycl;
  std::optional<std::string> linked;
  bool operator==(const SyclLink& other) const {
    return sycl == other.sycl && linked == other.linked;
  }
};

// For readable failure messages: "queue.submit -> zeCommandListAppendLaunchKernel"
void PrintTo(const SyclLink& link, std::ostream* os) {
  *os << link.sycl << " -> " << link.linked.value_or("(none)");
}

// The links of SyclLinks(), grouped by SYCL operation name, in time order
std::map<std::string, std::vector<SyclLink>> LinksByName(const std::vector<SyclLink>& links) {
  std::map<std::string, std::vector<SyclLink>> by_name;
  for (const auto& link : links) {
    by_name[link.sycl].push_back(link);
  }
  return by_name;
}

// The number of SYCL records that have a linked record
size_t CountLinked(const std::vector<SyclLink>& links) {
  return static_cast<size_t>(
      std::count_if(links.begin(), links.end(), [](const SyclLink& link) { return link.linked; }));
}

bool IsApiKind(pti_view_kind kind) {
  return kind == PTI_VIEW_SYCL_API || kind == PTI_VIEW_RUNTIME_API || kind == PTI_VIEW_DRIVER_API;
}

// A GPU operation record: kernel, memory copy or memory fill (no synchronization)
bool IsGpuOperationKind(pti_view_kind kind) {
  return kind == PTI_VIEW_DEVICE_GPU_KERNEL || kind == PTI_VIEW_DEVICE_GPU_MEM_COPY ||
         kind == PTI_VIEW_DEVICE_GPU_MEM_FILL;
}

bool IsGpuKind(pti_view_kind kind) {
  return kind == PTI_VIEW_DEVICE_GPU_KERNEL || kind == PTI_VIEW_DEVICE_GPU_MEM_COPY ||
         kind == PTI_VIEW_DEVICE_GPU_MEM_FILL || kind == PTI_VIEW_DEVICE_SYNCHRONIZATION;
}

}  // namespace

// Runs the SYCL workload with an API report depth (0 = no limit), then checks the trace
class ApiReportDepthTest : public SyclApiViewRecordsTest {
 protected:
  // The depth is set after ptiViewEnable of the views (it can also be set before: it is global).
  // It stays after RunWith disables the views; the run resets it to 0 at the end.
  void RunWithDepth(const std::vector<pti_view_kind>& views, uint32_t depth,
                    bool with_level_zero = true, const std::function<void()>& filter = nullptr) {
    record_storage_.Reset();
    trace_.clear();
    enabled_views_.clear();
    RunWith(views, with_level_zero, [&] {
      EXPECT_EQ(ptiViewSetApiReportDepth(depth), PTI_SUCCESS);
      if (filter) {
        filter();
      }
    });
    uint32_t depth_after = 0;
    EXPECT_EQ(ptiViewGetApiReportDepth(&depth_after), PTI_SUCCESS);
    EXPECT_EQ(depth_after, depth) << "the depth stays after the views are disabled";
    EXPECT_EQ(ptiViewSetApiReportDepth(0), PTI_SUCCESS);
  }

  // The SYCL records of the application thread, in time order, each with the name of the first
  // record of the target that has the same correlation ID. Two runs of the workload give the same
  // list when the IDs follow the same rules.
  std::vector<SyclLink> SyclLinks(LinkTarget target) const {
    uint32_t app_thread = 0;
    for (const auto& rec : trace_) {
      if (rec.kind == PTI_VIEW_SYCL_API && StartsWith(rec.name, "queue.submit")) {
        app_thread = rec.thread_id;
        break;
      }
    }
    std::vector<SyclLink> links;
    for (const auto& sycl : trace_) {
      if (sycl.kind != PTI_VIEW_SYCL_API || sycl.thread_id != app_thread) continue;
      SyclLink link{sycl.name, std::nullopt};
      for (const auto& rec : trace_) {
        const bool target_kind = target == LinkTarget::kGpuOperation
                                     ? IsGpuOperationKind(rec.kind)
                                     : rec.kind == PTI_VIEW_DRIVER_API;
        if (target_kind && rec.correlation_id == sycl.correlation_id) {
          link.linked = rec.name;
          break;
        }
      }
      links.push_back(link);
    }
    return links;
  }

  // No orphan: every GPU record (kernel, copy, fill) and every DEVICE_SYNCHRONIZATION record has
  // the correlation ID of a reported API record
  // The number of GPU records (kernel, copy, fill) and DEVICE_SYNCHRONIZATION records that have
  // the correlation ID of no reported API record; first gets the description of the first one
  size_t CountOrphans(std::string* first = nullptr) const {
    std::set<uint32_t> api_ids;
    for (const auto& rec : trace_) {
      if (IsApiKind(rec.kind)) api_ids.insert(rec.correlation_id);
    }
    size_t orphans = 0;
    for (const auto& rec : trace_) {
      if (!IsGpuKind(rec.kind) || api_ids.count(rec.correlation_id) != 0) continue;
      if (orphans++ == 0 && first != nullptr) {
        *first = std::string(KindName(rec.kind)) + " " + rec.name + " " +
                 std::to_string(rec.correlation_id);
      }
    }
    return orphans;
  }

  // No orphan: every GPU record (kernel, copy, fill) and every DEVICE_SYNCHRONIZATION record has
  // the correlation ID of a reported API record
  void ExpectNoOrphans() const {
    const bool has_gpu = std::any_of(trace_.begin(), trace_.end(),
                                     [](const TraceRecord& rec) { return IsGpuKind(rec.kind); });
    EXPECT_TRUE(has_gpu) << "no GPU records";
    std::string first;
    EXPECT_EQ(CountOrphans(&first), 0u)
        << "GPU records with the ID of no reported API record, first: " << first;
  }

  // The number of correlation IDs that 2 or more GPU records share
  size_t SharedGpuIds() const {
    std::map<uint32_t, size_t> gpu_per_id;
    for (const auto& rec : trace_) {
      if (IsGpuKind(rec.kind)) ++gpu_per_id[rec.correlation_id];
    }
    return static_cast<size_t>(std::count_if(gpu_per_id.begin(), gpu_per_id.end(),
                                             [](const auto& item) { return item.second >= 2; }));
  }
};

// All 3 API views on, with the kernel, copy, fill and synchronization views: no limit (depth 0,
// the reference) and depths 1, 2 and 3. Each SYCL record that links to GPU work at depth 0 links
// to GPU work at every depth, and depth 3 (all levels reported) gives the same IDs as depth 0.
TEST_F(ApiReportDepthTest, LevelsWithAllViews) {
  std::map<std::string, std::vector<SyclLink>> gpu_links_at_0;
  std::map<std::string, std::vector<SyclLink>> driver_links_at_0;
  for (const uint32_t depth : {0u, 1u, 2u, 3u}) {
    SCOPED_TRACE("depth " + std::to_string(depth));
    RunWithDepth(kDepthViews, depth);
    ExpectNoOrphans();

    // Compared per SYCL operation name: some waits run a different number of times in each run
    const auto gpu_links = LinksByName(SyclLinks(LinkTarget::kGpuOperation));
    const auto driver_links = LinksByName(SyclLinks(LinkTarget::kDriverApi));
    if (depth == 0) {
      gpu_links_at_0 = gpu_links;
      driver_links_at_0 = driver_links;
    }
    for (const auto& [name, links] : gpu_links_at_0) {
      const auto it = gpu_links.find(name);
      EXPECT_EQ(it != gpu_links.end() ? CountLinked(it->second) : 0u, CountLinked(links))
          << name << ": records that link to GPU work (as with no limit)";
    }
    if (depth == 3) {
      for (const auto& [name, links] : driver_links_at_0) {
        const auto it = driver_links.find(name);
        if (it == driver_links.end() || it->second.size() != links.size()) continue;  // a wait
        EXPECT_EQ(it->second, links)
            << name << ": depth 3 reports all levels, so the IDs are the same as with no limit";
      }
    }

    const size_t ur_in_sycl = CountInside(PTI_VIEW_RUNTIME_API, "", PTI_VIEW_SYCL_API);
    const size_t ze_in_sycl = CountInside(PTI_VIEW_DRIVER_API, "", PTI_VIEW_SYCL_API);
    const size_t ze_in_ur =
        CountInside(PTI_VIEW_DRIVER_API, "", PTI_VIEW_SYCL_API, PTI_VIEW_RUNTIME_API);
    EXPECT_GT(Count(PTI_VIEW_SYCL_API, "queue.submit"), 0u);
    // The records with no SYCL operation around them are reported at every level
    EXPECT_GT(Count(PTI_VIEW_DRIVER_API, "zeCommandListAppendMemoryCopy"), 0u) << "direct L0 call";
    EXPECT_GT(Count(PTI_VIEW_RUNTIME_API, ""), ur_in_sycl) << "UR calls with no SYCL around";
    if (depth == 0 || depth >= 3) {
      EXPECT_GT(ur_in_sycl, 0u);
      EXPECT_GT(ze_in_ur, 0u);
    } else if (depth == 2) {
      EXPECT_GT(ur_in_sycl, 0u);
      EXPECT_EQ(ze_in_ur, 0u) << "L0 call in a UR call in a SYCL operation is level 3";
    } else {
      EXPECT_EQ(ur_in_sycl, 0u);
      EXPECT_EQ(ze_in_sycl, 0u);
      EXPECT_GT(SharedGpuIds(), 0u) << "GPU operations of 1 SYCL operation share its ID";
    }
  }
}

// PTI_VIEW_DRIVER_API off: a Level Zero call has no record of its own, so with a depth set its GPU
// work takes the ID of its reported frame, as for a hidden call. The orphans that remain are the
// calls with no reported API record around them at all (for example buffer copies outside a SYCL
// operation): their number does not change with the depth.
TEST_F(ApiReportDepthTest, DriverViewOff) {
  const std::vector<std::vector<pti_view_kind>> view_sets = {
      {PTI_VIEW_SYCL_API, PTI_VIEW_DEVICE_SYNCHRONIZATION, PTI_VIEW_DEVICE_GPU_KERNEL,
       PTI_VIEW_DEVICE_GPU_MEM_COPY, PTI_VIEW_DEVICE_GPU_MEM_FILL},
      {PTI_VIEW_SYCL_API, PTI_VIEW_RUNTIME_API, PTI_VIEW_DEVICE_SYNCHRONIZATION,
       PTI_VIEW_DEVICE_GPU_KERNEL, PTI_VIEW_DEVICE_GPU_MEM_COPY, PTI_VIEW_DEVICE_GPU_MEM_FILL}};
  for (size_t set = 0; set < view_sets.size(); ++set) {
    SCOPED_TRACE(set == 0 ? "SYCL_API only" : "SYCL_API and RUNTIME_API");
    RunWithDepth(view_sets[set], 1, false);
    const size_t orphans_at_1 = CountOrphans();
    for (const uint32_t depth : {2u, 3u}) {
      SCOPED_TRACE("depth " + std::to_string(depth));
      RunWithDepth(view_sets[set], depth, false);
      std::string first;
      EXPECT_EQ(CountOrphans(&first), orphans_at_1)
          << "GPU records with no reported API record, more than at depth 1; first: " << first;
      EXPECT_GT(Count(PTI_VIEW_DEVICE_GPU_KERNEL, ""), 0u);
    }
  }
}

// --- Depth x enabled API views (parameterized) -------------------------------------------------
//
// Each case enables a subset of the 3 API views (always with the GPU and synchronization views),
// runs the SYCL workload and the direct Level Zero calls with one depth, and checks the rules of
// ptiViewSetApiReportDepth that follow from the parameters:
//   1. The layers count from the top among the enabled API views only: with PTI_VIEW_SYCL_API off,
//      UR is level 1; with PTI_VIEW_RUNTIME_API off, Level Zero is level 2 (UR does not count).
//   2. A disabled API view makes no records at any depth.
//   3. A layer within the depth is reported (it has records); a layer deeper than the depth has no
//      record inside a record of the top layer. Direct Level Zero calls (no SYCL or UR call
//      around them) are level 1, so they are always reported.
//   4. A depth equal to or more than the number of enabled layers reports all of them.
//   5. No orphan: every GPU and synchronization record has the ID of a reported API record (the
//      workload has no GPU work outside a reported call in these view sets).
// The ID comparisons with depth 0 are in LevelsWithAllViews, not repeated here.

// The API views of a case: which of the 3 API layers are enabled
enum class ApiViewSet { kAll, kNoSycl, kNoRuntime };

struct DepthCase {
  ApiViewSet views;
  uint32_t depth;
};

class ApiReportDepthMatrixTest : public ApiReportDepthTest,
                                 public ::testing::WithParamInterface<DepthCase> {
 protected:
  // The enabled API layers of a view set, from the top
  static std::vector<pti_view_kind> ApiLayers(ApiViewSet views) {
    switch (views) {
      case ApiViewSet::kNoSycl:
        return {PTI_VIEW_RUNTIME_API, PTI_VIEW_DRIVER_API};
      case ApiViewSet::kNoRuntime:
        return {PTI_VIEW_SYCL_API, PTI_VIEW_DRIVER_API};
      case ApiViewSet::kAll:
      default:
        return {PTI_VIEW_SYCL_API, PTI_VIEW_RUNTIME_API, PTI_VIEW_DRIVER_API};
    }
  }

  // A record name of each layer that the workload always makes inside the layer above it
  static const char* TypicalName(pti_view_kind layer) {
    switch (layer) {
      case PTI_VIEW_SYCL_API:
        return "queue.submit";
      case PTI_VIEW_RUNTIME_API:
        return "urEnqueueKernelLaunch";
      default:
        return "zeCommandListAppendLaunchKernel";
    }
  }
};

TEST_P(ApiReportDepthMatrixTest, LayersFollowTheDepth) {
  const DepthCase& param = GetParam();
  const std::vector<pti_view_kind> layers = ApiLayers(param.views);
  std::vector<pti_view_kind> views = layers;
  views.insert(views.end(), {PTI_VIEW_DEVICE_SYNCHRONIZATION, PTI_VIEW_DEVICE_GPU_KERNEL,
                             PTI_VIEW_DEVICE_GPU_MEM_COPY, PTI_VIEW_DEVICE_GPU_MEM_FILL});
  RunWithDepth(views, param.depth);

  // Rule 5: no orphan
  ExpectNoOrphans();

  // Rule 2: a disabled API view makes no records
  for (const pti_view_kind api : {PTI_VIEW_SYCL_API, PTI_VIEW_RUNTIME_API, PTI_VIEW_DRIVER_API}) {
    if (std::find(layers.begin(), layers.end(), api) == layers.end()) {
      EXPECT_EQ(Count(api, ""), 0u) << KindName(api) << " is disabled";
    }
  }

  // Rules 1, 3 and 4: layer i (1 = top) is reported when i <= depth
  const pti_view_kind top = layers.front();
  for (size_t i = 0; i < layers.size(); ++i) {
    const uint32_t level = static_cast<uint32_t>(i) + 1;
    const pti_view_kind layer = layers[i];
    SCOPED_TRACE(std::string(KindName(layer)) + " is level " + std::to_string(level));
    if (level == 1) {
      EXPECT_GT(Count(layer, TypicalName(layer)), 0u) << "the top layer is always reported";
    } else if (level <= param.depth) {
      EXPECT_GT(CountInside(layer, TypicalName(layer), top), 0u)
          << "a layer within the depth is reported inside the top layer";
    } else {
      EXPECT_EQ(CountInside(layer, "", top), 0u)
          << "a layer deeper than the depth has no record inside the top layer";
    }
  }

  // Rule 3: direct Level Zero calls are level 1, reported at every depth
  EXPECT_GT(Count(PTI_VIEW_DRIVER_API, "zeCommandListAppendMemoryCopy"), 0u) << "direct L0 call";
}

std::string DepthCaseName(const ::testing::TestParamInfo<DepthCase>& info) {
  const char* views = info.param.views == ApiViewSet::kAll      ? "AllApiViews"
                      : info.param.views == ApiViewSet::kNoSycl ? "NoSyclApi"
                                                                : "NoRuntimeApi";
  return std::string(views) + "_Depth" + std::to_string(info.param.depth);
}

INSTANTIATE_TEST_SUITE_P(
    ViewsAndDepths, ApiReportDepthMatrixTest,
    ::testing::Values(DepthCase{ApiViewSet::kAll, 1}, DepthCase{ApiViewSet::kAll, 2},
                      DepthCase{ApiViewSet::kAll, 3}, DepthCase{ApiViewSet::kNoSycl, 1},
                      DepthCase{ApiViewSet::kNoSycl, 2}, DepthCase{ApiViewSet::kNoSycl, 3},
                      DepthCase{ApiViewSet::kNoRuntime, 1}, DepthCase{ApiViewSet::kNoRuntime, 2},
                      DepthCase{ApiViewSet::kNoRuntime, 3}),
    DepthCaseName);

// Class filters (CORE only) with no limit and with a depth: a filtered UR call does not count
// as a level, and a filtered view has only the CORE calls.
TEST_F(ApiReportDepthTest, ClassFilters) {
  for (const uint32_t depth : {0u, 2u, 3u}) {
    SCOPED_TRACE("depth " + std::to_string(depth));
    RunWithDepth(kDepthViews, depth, true, [] {
      EXPECT_EQ(
          ptiViewEnableRuntimeApiClass(1, PTI_API_CLASS_GPU_OPERATION_CORE, PTI_API_GROUP_SYCL),
          PTI_SUCCESS);
    });
    ExpectNoOrphans();
    EXPECT_EQ(Count(PTI_VIEW_RUNTIME_API, "urQueueFinish"), 0u);
    EXPECT_GT(Count(PTI_VIEW_RUNTIME_API, "urEnqueueKernelLaunch"), 0u);
    if (depth == 2) {
      EXPECT_GT(CountInside(PTI_VIEW_DRIVER_API, "zeCommandListHostSynchronize", PTI_VIEW_SYCL_API),
                0u)
          << "the L0 calls of a filtered UR call move up";
      EXPECT_EQ(CountInside(PTI_VIEW_DRIVER_API, "", PTI_VIEW_SYCL_API, PTI_VIEW_RUNTIME_API), 0u);
    }

    // No direct Level Zero call here: a filtered direct call has no frame and no API record, so
    // its synchronization record cannot link. With a depth, ExpectNoOrphans also checks the
    // DEVICE_SYNCHRONIZATION records of the filtered calls (depth 3: they are not hidden).
    RunWithDepth(kDepthViews, depth, false, [] {
      EXPECT_EQ(
          ptiViewEnableDriverApiClass(1, PTI_API_CLASS_GPU_OPERATION_CORE, PTI_API_GROUP_LEVELZERO),
          PTI_SUCCESS);
    });
    if (depth != 0) {  // with no limit, a filtered Level Zero call has an ID of its own
      EXPECT_GT(Count(PTI_VIEW_DEVICE_SYNCHRONIZATION, "zeCommandListHostSynchronize"), 0u)
          << "the check below needs synchronization records";
      ExpectNoOrphans();
    }
    EXPECT_EQ(Count(PTI_VIEW_DRIVER_API, "zeEventHostSynchronize"), 0u);
    if (depth == 0) {
      EXPECT_GT(Count(PTI_VIEW_DRIVER_API, "zeCommandListAppendLaunchKernel"), 0u);
    }
  }
}

// External correlation with a depth: each reported API record of the application thread gets
// exactly 1 external correlation record for the pushed ID. A hidden call makes none: its ID is the
// ID of a reported record.
TEST_F(ApiReportDepthTest, ExternalCorrelation) {
  constexpr uint64_t kExternalId = 778;
  ASSERT_EQ(ptiViewPushExternalCorrelationId(PTI_VIEW_EXTERNAL_KIND_CUSTOM_0, kExternalId),
            PTI_SUCCESS);
  std::vector<pti_view_kind> views = kDepthViews;
  views.push_back(PTI_VIEW_EXTERNAL_CORRELATION);
  for (const uint32_t depth : {1u, 2u, 3u}) {
    SCOPED_TRACE("depth " + std::to_string(depth));
    RunWithDepth(views, depth);
    std::map<uint32_t, size_t> external_per_id;
    for (const auto* ext : record_storage_.external_records) {
      if (ext->_external_kind == PTI_VIEW_EXTERNAL_KIND_CUSTOM_0 &&
          ext->_external_id == kExternalId) {
        ++external_per_id[ext->_correlation_id];
      }
    }
    std::set<uint32_t> api_ids;  // reported records of the application thread
    uint32_t app_thread = 0;
    for (const auto& rec : trace_) {
      if (rec.kind == PTI_VIEW_SYCL_API && StartsWith(rec.name, "queue.submit")) {
        app_thread = rec.thread_id;
        break;
      }
    }
    ASSERT_NE(app_thread, 0u);
    for (const auto& rec : trace_) {
      // (thread 0: a record that has no thread ID, for example urUSMDeviceAlloc)
      if (IsApiKind(rec.kind) && (rec.thread_id == app_thread || rec.thread_id == 0)) {
        api_ids.insert(rec.correlation_id);
      }
    }
    for (const uint32_t id : api_ids) {
      EXPECT_EQ(external_per_id[id], 1u) << "ID " << id << " of a reported record";
    }
    for (const auto& [id, count] : external_per_id) {
      EXPECT_EQ(count, 1u) << "ID " << id << ": duplicates";
      EXPECT_EQ(api_ids.count(id), 1u) << "ID " << id << " is not the ID of a reported record";
    }
  }
  uint64_t popped_id = 0;
  EXPECT_EQ(ptiViewPopExternalCorrelationId(PTI_VIEW_EXTERNAL_KIND_CUSTOM_0, &popped_id),
            PTI_SUCCESS);
}
