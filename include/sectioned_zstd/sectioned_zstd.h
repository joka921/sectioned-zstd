// Copyright 2026 The sectioned-zstd Authors, in particular:
//
// 2026 Johannes Kalmbach <kalmbach@cs.uni-freiburg.de>, UFR
//
// UFR = University of Freiburg, Chair of Algorithms and Data Structures
//
// SPDX-License-Identifier: Apache-2.0

#ifndef SECTIONED_ZSTD_SECTIONED_ZSTD_H
#define SECTIONED_ZSTD_SECTIONED_ZSTD_H

// The complete public API of sectioned-zstd. Most users only need
// `SectionedFrame.h` (writing and reading sectioned frames) and
// `SectionedDiff.h` (computing and applying diffs). The other headers expose
// the building blocks, which are documented for those who want to understand
// or extend the format. See `README.md` and `docs/` for an overview.

#include "sectioned_zstd/Buffer.h"
#include "sectioned_zstd/Chunking.h"
#include "sectioned_zstd/ContentHash.h"
#include "sectioned_zstd/Expected.h"
#include "sectioned_zstd/FrameBlocks.h"
#include "sectioned_zstd/FrameHeader.h"
#include "sectioned_zstd/HandWrittenBlocks.h"
#include "sectioned_zstd/IndependentUnit.h"
#include "sectioned_zstd/PatchFrom.h"
#include "sectioned_zstd/SectionedDiff.h"
#include "sectioned_zstd/SectionedFrame.h"
#include "sectioned_zstd/SkippableFrame.h"
#include "sectioned_zstd/Span.h"

#endif  // SECTIONED_ZSTD_SECTIONED_ZSTD_H
