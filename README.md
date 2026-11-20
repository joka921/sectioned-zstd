# sectioned-zstd

**Incrementally updatable ZSTD files: rsync-style diffs that are applied on
the compressed data, inside a single, ordinary ZSTD frame.**

You publish a large ZSTD-compressed file (a "blob") that changes only a little
from version to version. Your consumers want to update their copy with a small
diff instead of downloading the whole blob again, and applying that diff
should be cheap. Normally, it is not: a patch works on the *uncompressed*
data, so the consumer has to decompress everything, apply the patch, and
compress everything again.

sectioned-zstd divides the content of the blob into **sections** (chosen by
you, along the natural parts of your data) and compresses them such that the
compressed bytes of each section can be **copied verbatim** into another ZSTD
frame. A diff then consists of:

* **copies** of unchanged sections: the consumer copies their *compressed*
  bytes (no decompression, no compression), and
* **patches** of changed sections (`zstd --patch-from` relative to the old
  section): only these are decompressed, patched, and compressed again.

The trick: **the result is still one ordinary ZSTD frame.** Every ZSTD
decompressor, in every version, reads it with a plain `ZSTD_decompress` call.
The metadata (the sizes and SHA-256 hashes of the sections) is stored in a
skippable frame at the end, which every decompressor ignores. Existing readers
of your blobs need no changes.

```
 ┌──────────────┬───────────────────┬──────────────────┬─────┬──────────────────┐
 │ frame header │ unit 0            │ unit 1           │ ... │ skippable frame  │
 │              │ (section 0)       │ (section 1)      │     │ with the index   │
 └──────────────┴───────────────────┴──────────────────┴─────┴──────────────────┘
 ╰──────────── one ordinary ZSTD frame (all readers) ─────────╯╰ ignored by ZSTD ╯
```

## Example

```cpp
#include "sectioned_zstd/sectioned_zstd.h"
using namespace sectioned_zstd;

// Producer, week 1: compress the blob, with one section per natural part.
std::vector<uint64_t> sizes{headerSize, dictionarySize, payloadSize};
std::vector<char> week1 = compressSectioned(content1, sizes, 3).value();

// Producer, week 2: compress the new content (reusing the unchanged sections of
// week 1, which is much faster) and compute the diff.
auto base = SectionedFrame::read(week1).value();
std::vector<char> week2 = compressSectioned(content2, sizes2, 3, &base).value();
std::vector<char> diff = computeDiff(week1, week2).value();

// Consumer: has `week1`, receives `diff`.
Expected<std::vector<char>> updated = applyDiff(week1, diff);
if (!updated) {
  std::cerr << updated.error().message_ << '\n';  // A wrong base, corruption, ...
}
// `*updated == week2`, byte for byte.

// Any reader: it is an ordinary ZSTD frame.
ZSTD_decompress(out, ZSTD_getFrameContentSize(...), updated->data(), updated->size());
```

Complete programs are in [`examples/`](examples): [`basic.cpp`](examples/basic.cpp)
(writing, reading, inspecting), [`weekly_updates.cpp`](examples/weekly_updates.cpp)
(producer and consumer over several versions), and a command-line tool:

```sh
sectioned-zstd compress  v1.bin v1.szst --sections 13,32000016,16000000
sectioned-zstd compress  v2.bin v2.szst --sections 13,32000016,16000000 --base v1.szst
sectioned-zstd diff      v1.szst v2.szst v1-to-v2.diff
sectioned-zstd apply     v1.szst v1-to-v2.diff v2-applied.szst   # == v2.szst
sectioned-zstd info      v2.szst                                  # sections, units, hashes
zstd -d v2-applied.szst                                           # any ZSTD tool reads it
```

## Guarantees

* **Compatibility of the files.** A sectioned frame is one ZSTD frame (with the
  content size in its header) followed by a skippable frame. Every ZSTD
  decompressor reads it, with any API (one-shot, streaming, the `zstd` tool).
* **Only the stable ZSTD API.** The library uses no experimental functions
  (`ZSTD_STATIC_LINKING_ONLY`) and works with ZSTD 1.4.0 and newer, for
  writing, reading, computing diffs, and applying diffs. The parts of the
  frame format that the stable API does not expose (block headers, skippable
  frames, three tiny hand-written blocks) are implemented here, following
  [RFC 8878](https://datatracker.ietf.org/doc/html/rfc8878), and every
  hand-written block is verified at runtime by decoding it with the installed
  ZSTD.
* **Verified results.** The hashes in the index identify the base of a diff;
  every patched section is checked against its SHA-256 hash. Applying a diff to
  the wrong base, or a corrupted diff, gives an error, never a wrong result.
  (The compressed bytes of copied sections are trusted, like any data that you
  decompress.)
* **Byte-identical results.** With the same version of ZSTD on both sides,
  `applyDiff(base, computeDiff(base, target)) == target`, and copying a unit
  gives the same bytes as compressing its content again. With different ZSTD
  versions, the content and the sections are the same (verified), but the
  compressed bytes may differ.
* **No exceptions for bad input.** All functions that parse data or call ZSTD
  return an `Expected<T>` (a value or an `Error` with an `ErrorCode` and a
  message). Exceptions only signal bugs (failed internal assertions) and
  out-of-memory.

## Performance

`examples/weekly_updates` on an x86-64 server (Release build, GCC 13, ZSTD
1.5.5, level 3, a single run, so take the numbers as rough indications): a blob of 48 MB (11 MB compressed) with a 32 MB dictionary
section and a 16 MB payload section, 100 random inserts and deletes per week.

| Week | Diff size | Copied | Apply the diff | Compress everything (for comparison) |
|---|---|---|---|---|
| payload changed | 3.5 KB | 32 MB | 105–115 ms | 205 ms |
| payload and dictionary changed | 6.5 KB | 0 MB | 265–275 ms | 205 ms |

Applying a diff costs roughly *decompressing the reference sections + applying
the patches + hashing and compressing the changed sections*; the copied
sections cost almost nothing. If every section changed, applying the diff is
somewhat slower than compressing everything from scratch (but the consumer
still only downloads a few KB). Computing a diff is expensive (it decompresses
both versions and compresses the patches at level 19 with long-distance
matching, here 5–18 s), which is fine for a producer that does it once per
version.

The sections cost little compression: independent units cannot refer back to
earlier sections, and each unit ends with a few uncompressed bytes (at most
4 KiB or 5 % of the compressed size of the unit, see `IndependentUnit.cpp`).
Measured on 48 MB of 64-bit integers: +0.1 % for 2 sections, +0.7–1.1 % for
1 MiB sections, +1.0–2.1 % for 64 KiB sections (level 3 and level 1).

## Limitations

* **A section can only be copied on its own if its data allows it.** To make
  the compressed blocks of a section copyable, the decoder has to be back in
  its initial state after them. This is achieved with three hand-written 3-byte
  matches with the offsets 8, 4, and 1 close to the end of the section (see
  [`docs/design.md`](docs/design.md)), so the data needs such repetitions near
  its end. Random and already compressed data has none and is stored
  uncompressed instead (which costs nothing for such data). A section that
  compresses well but has none of the repetitions is merged with the next
  section into one unit, which can then only be copied as a whole. This
  depends a lot on the data (measured with sections of 64 KiB / 1 MiB):

  | Data | Sections | Units |
  |---|---|---|
  | sorted 64-bit integers | 245 / 16 | 6 / 4 |
  | random 64-bit integers below 2²⁴ | 245 / 16 | 30 / 8 |
  | 64-bit IDs with a type tag in the high bits | 245 / 16 | 6 / 1 |
  | text (IRIs) | 156 / 10 | 1 / 1 |

  So the library works best with **a few large sections along the natural
  parts of the data, each of which ends with a run of zero bytes**. If you
  control the format, end each section with 16 zero bytes (for example, as
  padding), which always provides the three matches. `sectioned-zstd info`
  shows how the sections were grouped into units.
* **The granularity is a section.** A changed section is decompressed, patched,
  and compressed as a whole. Splitting large, frequently changing data into
  many small sections only helps if the data allows units to end at the
  section boundaries (see above).
* **Everything is in memory.** There is no streaming API yet.
* **The patch of a section refers to the section of the base at the same
  position** (or to none if the base has fewer sections). Sections that are
  only moved are copied, not patched.

## Building

Requirements: a C++17 compiler, CMake 3.16, ZSTD 1.4.0 or newer (the
development package, e.g. `libzstd-dev`). The tests use GoogleTest, which is
taken from the system or downloaded.

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build
```

To use the library from another CMake project:

```cmake
add_subdirectory(sectioned-zstd)   # or FetchContent
target_link_libraries(myTarget PRIVATE sectioned_zstd::sectioned_zstd)
```

If your project already has a CMake target for ZSTD, pass it via
`-DSECTIONED_ZSTD_ZSTD_TARGET=<target>`.

## Documentation

* [`docs/design.md`](docs/design.md): how it works, why it works, and the
  alternatives that were considered.
* [`docs/format.md`](docs/format.md): the byte-level formats of sectioned frames
  and diffs.
* The headers in [`include/sectioned_zstd/`](include/sectioned_zstd): every
  function is documented. Start with `SectionedFrame.h` and `SectionedDiff.h`;
  the other headers are the building blocks.

## Roadmap

* **Automatic, content-defined chunking within a section** and rsync-style
  matching of chunks in the diff producer, so that inserts and deletes in a
  large section only affect a few small chunks. The chunk boundaries can be
  chosen right after positions where a unit can end in the start state, which
  avoids the limitation above.
* **Diffs that contain the compressed blocks of changed chunks**, so that the
  consumer does not decompress or compress anything at all (larger diffs,
  zero CPU on the consumer).
* A streaming API.

## Origin and license

sectioned-zstd was written for the incremental updates of the binary blobs of
[QLever](https://github.com/ad-freiburg/qlever) and is licensed under the
[Apache License 2.0](LICENSE).
