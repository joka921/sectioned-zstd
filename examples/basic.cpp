// Copyright 2026 The sectioned-zstd Authors, in particular:
//
// 2026 Johannes Kalmbach <kalmbach@cs.uni-freiburg.de>, UFR
//
// UFR = University of Freiburg, Chair of Algorithms and Data Structures
//
// SPDX-License-Identifier: Apache-2.0

// A tour of the basic API: write a sectioned frame, read it with plain ZSTD,
// read a single section, and look at the index.

#include <zstd.h>

#include <cstdio>
#include <string>
#include <vector>

#include "sectioned_zstd/SectionedFrame.h"

int main() {
  using namespace sectioned_zstd;

  // The data consists of three natural parts, which become the sections.
  std::string header = "my-format v1\n";
  std::string table;
  for (int i = 0; i < 100'000; ++i) {
    table += std::to_string(i * 7) + ',';
  }
  std::string notes = "Sections can have any size, also zero.";
  std::string data = header + table + notes;
  std::vector<uint64_t> sectionSizes{header.size(), table.size(), notes.size()};

  // Compress. The result is one ordinary ZSTD frame plus a skippable frame
  // with the index.
  auto compressed = compressSectioned(data, sectionSizes, 3);
  if (!compressed) {
    std::fprintf(stderr, "error: %s\n", compressed.error().message_.c_str());
    return 1;
  }
  std::printf("%zu bytes compressed to %zu bytes\n", data.size(),
              compressed->size());

  // Every ZSTD decompressor reads it (here: the plain one-shot API).
  std::string decompressed(
      ZSTD_getFrameContentSize(compressed->data(), compressed->size()), '\0');
  size_t size = ZSTD_decompress(decompressed.data(), decompressed.size(),
                                compressed->data(), compressed->size());
  std::printf("plain ZSTD_decompress: %zu bytes, %s\n", size,
              decompressed == data ? "equal" : "DIFFERENT");

  // With the index, a single section can be read without decompressing the
  // others.
  auto frame = SectionedFrame::read(*compressed);
  if (!frame) {
    std::fprintf(stderr, "error: %s\n", frame.error().message_.c_str());
    return 1;
  }
  auto notesSection = frame->decompressSection(2);
  std::printf("section 2: \"%s\"\n",
              std::string(notesSection->begin(), notesSection->end()).c_str());

  // The index: the sections with their sizes and hashes, and the independent
  // units of compressed blocks.
  for (size_t i = 0; i < frame->numSections(); ++i) {
    std::printf("section %zu: %llu bytes, SHA-256 %s...\n", i,
                static_cast<unsigned long long>(frame->section(i).size_),
                toHex(frame->section(i).hash_).substr(0, 16).c_str());
  }
  for (size_t u = 0; u < frame->numUnits(); ++u) {
    std::printf(
        "unit %zu: %llu section(s), %zu compressed bytes%s\n", u,
        static_cast<unsigned long long>(frame->unit(u).numSections_),
        frame->unitBlocks(u).size(),
        frame->unit(u).endsInStartState_ ? ", ends in the start state" : "");
  }
  return 0;
}
