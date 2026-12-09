//==============================================================
// Copyright (C) Intel Corporation
//
// SPDX-License-Identifier: MIT
// =============================================================

#ifndef PTI_SRC_EXTERNAL_MAPPED_IDS_H_
#define PTI_SRC_EXTERNAL_MAPPED_IDS_H_

#include <cstddef>
#include <cstdint>

#include "unikernel.h"

// The correlation IDs that got external correlation records last on this thread. The SYCL, UR and
// Level Zero records of 1 operation can share 1 ID (see unikernel.h), and each of them asks for the
// external correlation records of that ID: only the first one makes them. The records of 1
// operation come on the same thread within a short time, so a small ring is enough. A plain array:
// thread_local state that PTI callbacks write must have no destructor.
inline constexpr size_t kRecentExternalMappedIds = 16;
inline thread_local uint32_t recent_external_mapped_ids[kRecentExternalMappedIds] = {};
inline thread_local size_t recent_external_mapped_next = 0;

// True when the external correlation records of this ID were made already on this thread; else
// remembers the ID and returns false. The record of a closed SYCL or UR call passes the flag of its
// frame (frame_mapped, from PopApiFrame), exact for any number of Level Zero calls inside the
// call; the ring covers the records outside frames.
inline bool ExternalCorrelationAlreadyMapped(uint32_t cid, bool frame_mapped = false) {
  if (frame_mapped) {
    return true;
  }
  for (uint32_t id : recent_external_mapped_ids) {
    if (id == cid) {
      return true;
    }
  }
  recent_external_mapped_ids[recent_external_mapped_next] = cid;
  recent_external_mapped_next = (recent_external_mapped_next + 1) % kRecentExternalMappedIds;
  return false;
}

#endif  // PTI_SRC_EXTERNAL_MAPPED_IDS_H_
