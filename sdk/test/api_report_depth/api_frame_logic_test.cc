//==============================================================
// Copyright (C) Intel Corporation
//
// SPDX-License-Identifier: MIT
// =============================================================
//
// Unit tests of the API frame logic of the correlation IDs (unikernel.h). No GPU needed.

#include <gtest/gtest.h>

#include <cstdint>
#include <string>

#include "external_mapped_ids.h"
#include "unikernel.h"
#include "view_helpers.h"

namespace {

// Sets the depth for a unit test, with all API views marked enabled so that the depth applies
// (depth 0 clears them again)
void SetTestDepth(uint32_t depth) {
  const uint8_t all_views = kApiViewSyclBit | kApiViewRuntimeBit | kApiViewDriverBit;
  api_report_settings.Store({depth, depth != 0 ? all_views : uint8_t{0}});
}

}  // namespace

// The frame flag external_mapped: the record of a closed frame sees that the external correlation
// records of its ID are made, for any number of Level Zero operations inside (the 16-entry ring of
// recent IDs does not decide).
TEST(ApiFrameLogic, ExternalMappedFlag) {
  PushApiFrame(false);
  uint32_t first_cid = 0;
  for (int i = 0; i < 17; ++i) {  // 17 operations of equal priority: the first one wins
    const uint32_t cid = EnterZeCallCid(ZeOperationPriority::kGpuOperation);
    first_cid = (i == 0) ? cid : first_cid;
    MarkFramesExternalMapped(cid);  // its record asks for the external correlation records
  }
  const ClosedApiFrame first = PopApiFrame();
  EXPECT_EQ(first.cid, first_cid);
  EXPECT_TRUE(first.external_mapped) << "the frame record needs no new records";

  // A new ID (an operation of a higher priority) resets the flag
  PushApiFrame(false);
  const uint32_t sync_cid = EnterZeCallCid(ZeOperationPriority::kSynchronization);
  MarkFramesExternalMapped(sync_cid);
  const uint32_t launch_cid = EnterZeCallCid(ZeOperationPriority::kGpuOperation);
  const ClosedApiFrame second = PopApiFrame();
  EXPECT_EQ(second.cid, launch_cid);
  EXPECT_FALSE(second.external_mapped) << "the new ID has no external correlation records yet";
}

// With a depth set, a frame upgrades its ID by the priorities when no hidden call uses it
// (depth 3 reports all levels): a SYCL operation that first took the ID of a UR call with no
// Level Zero work takes the ID of the kernel launch after it.
TEST(ApiFrameLogic, DepthKeepsPriorityUpgrade) {
  for (const uint32_t depth : {0u, 3u}) {
    SCOPED_TRACE("depth " + std::to_string(depth));
    SetTestDepth(depth);
    PushApiFrame(true);   // queue.submit
    PushApiFrame(false);  // urKernelSetArg: no Level Zero work
    const uint32_t upper_cid = PopApiFrame().cid;
    PushApiFrame(false);  // urEnqueueKernelLaunch
    const uint32_t launch_cid = EnterZeCallCid(ZeOperationPriority::kGpuOperation);
    EXPECT_NE(launch_cid, upper_cid);
    EXPECT_EQ(PopApiFrame().cid, launch_cid) << "UR record of the launch";
    EXPECT_EQ(PopApiFrame().cid, launch_cid) << "SYCL record takes the ID of its kernel launch";
  }
  SetTestDepth(0);
}

// The ring of recent IDs (records outside frames): the second request for an ID makes no records,
// and an ID leaves the ring after kRecentExternalMappedIds newer IDs. The record of a closed frame
// passes the frame flag instead.
TEST(ApiFrameLogic, ExternalMappedRing) {
  constexpr uint32_t kFirstId = 1000000;
  EXPECT_FALSE(ExternalCorrelationAlreadyMapped(kFirstId)) << "first request";
  EXPECT_TRUE(ExternalCorrelationAlreadyMapped(kFirstId)) << "second request";
  for (uint32_t i = 1; i <= kRecentExternalMappedIds; ++i) {
    EXPECT_FALSE(ExternalCorrelationAlreadyMapped(kFirstId + i));
  }
  EXPECT_FALSE(ExternalCorrelationAlreadyMapped(kFirstId))
      << "the ID left the ring after " << kRecentExternalMappedIds << " newer IDs";

  EXPECT_TRUE(ExternalCorrelationAlreadyMapped(kFirstId + 500, /*frame_mapped=*/true))
      << "frame flag, not in the ring";
}

// The settings of a call stack are read once, at its outermost SYCL or UR call: a change in the
// middle of the stack applies from the next outermost call
TEST(ApiFrameLogic, StackSettingsReadAtOutermostCall) {
  SetTestDepth(3);
  PushApiFrame(true);  // outermost: reads depth 3
  SetTestDepth(1);
  PushApiFrame(false);  // inner: keeps depth 3
  EXPECT_EQ(CurrentApiReportDepth(), 3u);
  PopApiFrame();
  PopApiFrame();
  EXPECT_EQ(CurrentApiReportDepth(), 1u) << "no open stack: the current depth";
  PushApiFrame(true);
  EXPECT_EQ(CurrentApiReportDepth(), 1u) << "next stack";
  PopApiFrame();
  SetTestDepth(0);
}

// The enabled API views are bits of the state: an enable and a disable of 2 views keep one set
TEST(ApiFrameLogic, ApiViewsBitmask) {
  EXPECT_EQ(api_report_settings.Load().api_views, 0u);
  SetApiViewState(PTI_VIEW_RUNTIME_API, true);
  SetApiViewState(PTI_VIEW_SYCL_API, true);
  SetApiViewState(PTI_VIEW_RUNTIME_API, false);
  EXPECT_EQ(api_report_settings.Load().api_views, kApiViewSyclBit) << "SYCL stays enabled";
  SetApiViewState(PTI_VIEW_DEVICE_GPU_KERNEL, true);
  EXPECT_EQ(api_report_settings.Load().api_views, kApiViewSyclBit) << "not an API view";
  SetApiViewState(PTI_VIEW_SYCL_API, false);
  EXPECT_EQ(api_report_settings.Load().api_views, 0u);
  SetApiViewState(PTI_VIEW_DEVICE_GPU_KERNEL, false);
}

// With a depth set, a frame whose ID a call with no record of its own uses keeps that ID (pinned):
// a filtered synchronization, then a reported kernel launch, in one reported UR call
TEST(ApiFrameLogic, PinnedFrameKeepsIdOfUnreportedCall) {
  SetTestDepth(3);      // all levels reported: only the filter removes the sync record
  PushApiFrame(true);   // queue.submit
  PushApiFrame(false);  // urEnqueueKernelLaunch, reported
  const uint32_t sync_cid =
      EnterZeCallCid(ZeOperationPriority::kSynchronization, /*own_record_reported=*/false);
  const uint32_t launch_cid = EnterZeCallCid(ZeOperationPriority::kGpuOperation);  // reported
  EXPECT_NE(launch_cid, sync_cid);
  EXPECT_EQ(PopApiFrame().cid, sync_cid) << "the UR record keeps the ID of the filtered sync";
  EXPECT_EQ(PopApiFrame().cid, launch_cid)
      << "the SYCL record is not pinned: it takes the kernel launch by priority";
  SetTestDepth(0);
}

// A SYCL call inside a SYCL call (a wait inside a wait) is the same API level, and both share the
// ID of a Level Zero operation inside, with and without a depth
TEST(ApiFrameLogic, NestedSyclCallsShareId) {
  for (const uint32_t depth : {0u, 1u}) {
    SCOPED_TRACE("depth " + std::to_string(depth));
    SetTestDepth(depth);
    PushApiFrame(true);  // queue.wait
    PushApiFrame(true);  // event.wait
    EXPECT_EQ(ApiRecordLevel(ApiLayer::kSycl), 1u) << "a layer counts once";
    // zeEventHostSynchronize: hidden at depth 1 (level 2)
    const uint32_t sync_cid = EnterZeCallCid(ZeOperationPriority::kSynchronization);
    EXPECT_EQ(PopApiFrame().cid, sync_cid) << "event.wait";
    EXPECT_EQ(PopApiFrame().cid, sync_cid) << "queue.wait";
  }
  SetTestDepth(0);
}

// The depth is global and independent of the views: the views do not change it, and with no API
// view enabled the effective depth (what a call stack uses) is 0
TEST(ApiFrameLogic, GlobalDepthAndEffectiveDepth) {
  api_report_settings.SetDepth(2);
  EXPECT_EQ(api_report_settings.Load().depth, 2u);
  EXPECT_EQ(api_report_settings.Load().EffectiveDepth(), 0u) << "no API view enabled";
  SetApiViewState(PTI_VIEW_DRIVER_API, true);
  EXPECT_EQ(api_report_settings.Load().EffectiveDepth(), 2u);
  PushApiFrame(false);
  EXPECT_EQ(CurrentApiReportDepth(), 2u) << "captured by the outermost frame";
  PopApiFrame();
  SetApiViewState(PTI_VIEW_DRIVER_API, false);
  EXPECT_EQ(api_report_settings.Load().depth, 2u) << "the last disable keeps the depth";
  EXPECT_EQ(CurrentApiReportDepth(), 0u) << "no API view: nothing to do";
  api_report_settings.SetDepth(0);
  SetApiViewState(static_cast<pti_view_kind>(0xFFFF), false);  // invalid kind: ignored
  EXPECT_EQ(api_report_settings.Load().api_views, 0u);
}

// With a depth set and more open frames than the stack holds, no record is hidden and a Level
// Zero call keeps its own ID (suggested by mschilling0)
TEST(ApiFrameLogic, DepthWithFrameOverflow) {
  SetTestDepth(1);
  for (size_t i = 0; i <= kApiFrameCapacity; ++i) {
    PushApiFrame(false);
  }
  EXPECT_FALSE(ApiRecordHidden(ApiLayer::kLevelZero));
  EXPECT_EQ(DepthReportedFrame(false), nullptr);
  for (size_t i = 0; i <= kApiFrameCapacity; ++i) {
    PopApiFrame();
  }
  SetTestDepth(0);
}

// A UR call inside a UR call is the same API level, as SYCL inside SYCL
TEST(ApiFrameLogic, NestedUrCallsAreOneLevel) {
  PushApiFrame(true);   // a SYCL call
  PushApiFrame(false);  // a UR call
  PushApiFrame(false);  // a UR call inside it
  EXPECT_EQ(ApiRecordLevel(ApiLayer::kUr), 2u) << "below SYCL, a UR layer counts once";
  EXPECT_EQ(ApiRecordLevel(ApiLayer::kLevelZero), 3u);
  PopApiFrame();
  PopApiFrame();
  PopApiFrame();
}

// With a depth set, hidden calls share an ID: a later operation of a higher priority with the
// same ID raises the frame's priority, so a later host synchronization cannot replace the ID
// that the kernel launch uses (review of #1423)
TEST(ApiFrameLogic, SameIdRaisesPriority) {
  SetTestDepth(2);
  PushApiFrame(true);   // queue.submit
  PushApiFrame(false);  // urEnqueueKernelLaunch (reported)
  const uint32_t wait_cid = EnterZeCallCid(ZeOperationPriority::kGpuSynchronization);  // hidden
  const uint32_t launch_cid = EnterZeCallCid(ZeOperationPriority::kGpuOperation);      // hidden
  EXPECT_EQ(launch_cid, wait_cid) << "hidden calls share the ID of their reported frame";
  EXPECT_EQ(PopApiFrame().cid, launch_cid);
  PushApiFrame(false);                                    // urQueueFinish (reported)
  EnterZeCallCid(ZeOperationPriority::kSynchronization);  // hidden host synchronization
  PopApiFrame();
  EXPECT_EQ(PopApiFrame().cid, launch_cid) << "queue.submit keeps the ID of its kernel launch";
  SetTestDepth(0);
}
