//==============================================================
// Copyright (C) Intel Corporation
//
// SPDX-License-Identifier: MIT
// =============================================================
//
// Temporary raw byte buffer for PC sampling payloads.
// Stores exactly what callers append (no headers or record framing).
// Any semantic layout is defined by higher-level PC sampling code.
//
// =============================================================

#ifndef PTI_PC_SAMPLING_RAW_DATA_FILE_H_
#define PTI_PC_SAMPLING_RAW_DATA_FILE_H_

#include "utils/pti_filesystem.h"

namespace pti::pc_sampling {
using TempRawDataFile = pti::utils::TempFile;
}  // namespace pti::pc_sampling

#endif  // PTI_PC_SAMPLING_RAW_DATA_FILE_H_
