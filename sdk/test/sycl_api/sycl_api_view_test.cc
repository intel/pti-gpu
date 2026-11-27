//==============================================================
// Copyright (C) Intel Corporation
//
// SPDX-License-Identifier: MIT
// =============================================================
//
// Public API of PTI_VIEW_SYCL_API: the view kind, the API IDs of pti_sycl_api_ids.h and their
// names. The records of the view are tested in sycl_api_records_test.cc.

#include <gtest/gtest.h>

#include <cstdint>
#include <string>

#include "pti/pti_view.h"
#include "sycl_api_names.h"
#include "utils/pti_record_collection_fixture.h"

namespace {

std::string Name(uint32_t api_id) {
  const char* name = nullptr;
  if (ptiViewGetApiIdName(PTI_API_GROUP_SYCL, api_id, &name) != PTI_SUCCESS || name == nullptr) {
    return "";
  }
  return name;
}

}  // namespace

// The fixture gives the PTI buffer callbacks (ProvideBuffer / MarkBuffer).
class SyclApiViewTest : public pti::test::utils::RecordCollectionFixture {};

// The SYCL API IDs, their names, and the Unified Runtime IDs of the same API group
TEST_F(SyclApiViewTest, IdsAndNames) {
  // Names of the SYCL host operations
  EXPECT_EQ(Name(sycl_submit_id), "queue.submit");
  EXPECT_EQ(Name(sycl_queue_wait_id), "queue.wait");
  EXPECT_EQ(Name(sycl_event_wait_id), "event.wait");
  EXPECT_EQ(Name(sycl_barrier_id), "queue.barrier");
  EXPECT_EQ(Name(sycl_host_task_id), "host_task");
  EXPECT_EQ(Name(sycl_memcpy_id), "queue.memcpy");
  EXPECT_EQ(Name(sycl_memset_id), "queue.memset");
  EXPECT_EQ(Name(sycl_fill_id), "queue.fill");
  EXPECT_EQ(Name(sycl_prefetch_id), "queue.prefetch");
  EXPECT_EQ(Name(sycl_internal_wait_id), "internal_wait");

  // The Unified Runtime names of PTI_API_GROUP_SYCL do not change
  EXPECT_EQ(Name(urContextCreate_id), "urContextCreate");
  EXPECT_EQ(Name(urQueueFinish_id), "urQueueFinish");

  // An ID in the SYCL range that is not defined has no name
  const char* name = nullptr;
  EXPECT_EQ(ptiViewGetApiIdName(PTI_API_GROUP_SYCL, PTI_API_ID_SYCL_START, &name),
            PTI_ERROR_BAD_ARGUMENT)
      << "the reserved start value";
  EXPECT_EQ(ptiViewGetApiIdName(PTI_API_GROUP_SYCL, PTI_API_ID_SYCL_START + 999, &name),
            PTI_ERROR_BAD_ARGUMENT)
      << "an ID in the range, not defined";

  // IsSyclApiId accepts only the defined IDs
  for (uint32_t id :
       {sycl_submit_id, sycl_queue_wait_id, sycl_event_wait_id, sycl_barrier_id, sycl_host_task_id,
        sycl_memcpy_id, sycl_memset_id, sycl_fill_id, sycl_prefetch_id, sycl_internal_wait_id}) {
    EXPECT_TRUE(IsSyclApiId(id)) << "defined ID " << id;
  }
  EXPECT_FALSE(IsSyclApiId(PTI_API_ID_SYCL_START)) << "the reserved start value";
  EXPECT_FALSE(IsSyclApiId(PTI_API_ID_SYCL_START + 999)) << "an ID in the range, not defined";
  EXPECT_FALSE(IsSyclApiId(urQueueFinish_id)) << "a Unified Runtime ID";
}

// ptiViewEnable / ptiViewDisable of the new kind, and a kind value after the last one
TEST_F(SyclApiViewTest, EnableAndDisable) {
  InitCollection();
  EXPECT_EQ(ptiViewEnable(static_cast<pti_view_kind>(PTI_VIEW_SYCL_API + 1)),
            PTI_ERROR_BAD_ARGUMENT)
      << "a kind after the last one must be refused";

  const pti_result result = ptiViewEnable(PTI_VIEW_SYCL_API);
  if (result == PTI_ERROR_NOT_IMPLEMENTED) {
    GTEST_SKIP() << "PTI is built without SYCL tracing (PTI_TRACE_SYCL)";
  }
  EXPECT_EQ(result, PTI_SUCCESS);
  EXPECT_EQ(ptiViewDisable(PTI_VIEW_SYCL_API), PTI_SUCCESS);
  EXPECT_EQ(ptiFlushAllViews(), PTI_SUCCESS);
}
