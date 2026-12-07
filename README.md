# sectioned-zstd

**Incrementally updatable ZSTD files: rsync-style diffs that are applied on
the compressed data, inside a single, ordinary ZSTD frame.**

You publish a large ZSTD-compressed file (a "blob") that changes only a little
from version to version. Your consumers want to update their copy with a small
diff instead of downloading the whole blob again, and applying that diff
should be cheap. Normally, it is not: a patch works on the *uncompressed*
data, so the consumer has to decompress everything, apply the patch, and
compress everything again.

sectioned-zstd divides the content of the blob into **sections** and
compresses them such that the compressed bytes of each section can be
**copied verbatim** into another ZSTD frame. The sections are either chosen by
you, along the natural parts of your data, or **automatically** by
content-defined chunking with a given average size (like rsync), so that an
insertion or deletion only changes the one or two sections around it. A diff
then consists of:

* **copies** of unchanged sections: the consumer copies their *compressed*
  bytes (no decompression, no compression), and
* **patches** of changed sections (`zstd --patch-from` relative to the
  corresponding old sections): only these are decompressed, patched, and
  compressed again.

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

// Alternatively: automatic sections with an average size of 64 KiB (within the
// natural sections, which is optional).
std::vector<char> week1Auto =
    compressWithAutomaticSections(content1, ChunkingOptions{64 * 1024}, 3,
                                  nullptr, sizes).value();
```

Complete programs are in [`examples/`](examples): [`basic.cpp`](examples/basic.cpp)
(writing, reading, inspecting), [`weekly_updates.cpp`](examples/weekly_updates.cpp)
(producer and consumer over several versions),
[`evaluate_sections.cpp`](examples/evaluate_sections.cpp) (measure automatic
sections on your own data), and a command-line tool:

```sh
sectioned-zstd compress  v1.bin v1.szst --sections 13,32000016,16000000
sectioned-zstd compress  v2.bin v2.szst --sections 13,32000016,16000000 --base v1.szst
sectioned-zstd diff      v1.szst v2.szst v1-to-v2.diff
sectioned-zstd apply     v1.szst v1-to-v2.diff v2-applied.szst   # == v2.szst
sectioned-zstd info      v2.szst                                  # sections, units, hashes
zstd -d v2-applied.szst                                           # any ZSTD tool reads it
sectioned-zstd compress  v1.bin v1.szst --auto 64K                # automatic sections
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
* **Verified results.** A diff identifies its base by a fingerprint of the
  sizes and SHA-256 hashes of all its sections; every patched section is
  checked against its SHA-256 hash. Applying a diff to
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
1.5.5, level 3, a single run on a loaded machine, so take the numbers as rough
indications): a blob of 48 MB (10 MB compressed) with a 32 MB dictionary
section and a 16 MB payload section (natural sections), 100 random inserts and
deletes per week.

| Week | Diff size | Copied | Apply the diff | Compress everything (for comparison) |
|---|---|---|---|---|
| payload changed | 3.5 KB | 32 MB | 110–125 ms | 213–254 ms |
| payload and dictionary changed | 6.6 KB | 0 MB | 311–326 ms | 235–281 ms |

Applying a diff costs roughly *decompressing the reference sections + applying
the patches + hashing and compressing the changed sections*; the copied
sections cost almost nothing. If every section changed, applying the diff is
somewhat slower than compressing everything from scratch (but the consumer
still only downloads a few KB). Computing a diff is expensive (it decompresses
the changed sections and compresses the patches at level 19 with
long-distance matching, here 13–63 s), which is fine for a producer that does it
once per version. With large changed sections, as here, use automatic sections
(below) to make both cheaper.

## Switching existing ZSTD files

The base of a diff may also be an ordinary ZSTD frame (for example, written by
`ZSTD_compress` or the `zstd` tool). It is treated as a single section, so the
first diff to a sectioned frame patches everything relative to it (and has to
decompress it, also when it is applied). Consumers of existing ZSTD files can
thus switch to sectioned frames with an ordinary diff, and all later diffs copy
the unchanged sections.

## Automatic sections

With `compressWithAutomaticSections` (or `sectioned-zstd compress --auto`), the
sections are chosen by **content-defined chunking** with a given average size:
a rolling hash picks a candidate position, and the section ends at the next
position after it where a unit can end in the start state of the decoder (see
[`docs/design.md`](docs/design.md#automatic-sections)). The boundaries only
depend on the data close to them, so after insertions and deletions, all
sections except for the ones around the changes stay the same. `computeDiff`
finds the unchanged sections by their hashes (wherever they moved), copies
them, and patches each run of changed sections relative to the sections of
the base between the surrounding copies (rsync-style). So the cost of applying
a diff becomes proportional to the *number of changes* instead of the size of
the changed natural sections. The automatic sections can also be combined with
natural sections (each natural boundary stays a boundary). A natural section can also be kept
as a single section (`FixedSection{size, false}`, or a size prefixed by `=` in
`sectioned-zstd compress --sections`), for example a large dictionary that only
changes as a whole, while the payload after it is split automatically. (If
the data at the end of a fixed section does not allow its unit to end in the
start state, the section is split at the last position where it can, so that
almost all of it is still a unit of its own, see `FixedSection`.)

```cpp
std::vector<FixedSection> sections{{headerSize, false},
                                   {dictionarySize, false},
                                   {payloadSize, true}};
auto frame = compressWithAutomaticSections(content, ChunkingOptions{}, 3,
                                           &base, sections).value();
```

### Measurements

`examples/evaluate_sections` (and a variant of it) on 64 MB of different data,
with 10 random insertions and deletions of 8–64 bytes, ZSTD 1.5.5, level 3, on
an x86-64 server under heavy load (load average 40–50, the minimum of three
runs; take the times as rough indications). "Single" is the whole data as one
section (the patch is then relative to the whole old version), "compress
everything" is a plain `ZSTD_compress` of the new version, which is what a
consumer has to do without sectioned-zstd (after patching the uncompressed
data).

| Data (64 MB) | ZSTD ratio | Compress everything | Apply: single | 16 KiB | 64 KiB | 256 KiB | 1 MiB |
|---|---|---|---|---|---|---|---|
| 64-bit ID pairs (QLever ID map of dblp) | 6.9 | 332 ms | 440 ms | 69 ms | **59 ms** | 85 ms | 178 ms |
| RDF text (Turtle of dblp) | 14.3 | 51 ms | 270 ms | 21 ms | **18 ms** | 28 ms | 99 ms |
| random 64-bit integers below 2²⁴ | 2.3 | 481 ms | 602 ms | **40 ms** | 46 ms | 52 ms | 114 ms |
| already compressed (QLever permutation of dblp) | 1.3 | 153 ms | 461 ms | **98 ms** | 100 ms | 255 ms | 126 ms |
| sorted 64-bit integers (offsets) | 7.3 | 295 ms | 446 ms | 352 ms | **345 ms** | 643 ms | 401 ms |

The diffs are 1.4–1.8 KB with 64 KiB sections (6–37 KB for a single section,
whose patch is computed against the whole old version), and computing them
takes 0.1–0.3 s (15–63 s for a single section).

With **100 changes** (one per 640 KB on average), more sections change, and
applying a diff becomes about as expensive as compressing everything, but is
still faster than with a single section (diffs of 10–14 KB):

| Data (64 MB, 100 changes) | Compress everything | Apply: single | 16 KiB | 64 KiB | 256 KiB | 1 MiB |
|---|---|---|---|---|---|---|
| ID pairs | 136 ms | 389 ms | **314 ms** | 317 ms | 444 ms | 391 ms |
| RDF text | 57 ms | 292 ms | **65 ms** | 79 ms | 142 ms | 214 ms |
| random integers | 296 ms | 588 ms | 316 ms | **184 ms** | 273 ms | 462 ms |
| already compressed | 47 ms | 513 ms | 234 ms | **219 ms** | 274 ms | 380 ms |
| sorted integers | 159 ms | 439 ms | 409 ms | **384 ms** | 414 ms | 479 ms |

So automatic sections pay off most for few changes per version compared to
the size of the data, and smaller sections are better for more changes.

The **sorted integers** are the exception: a sorted array of 64-bit integers
never repeats with a period of 4 bytes, so none of its automatic sections can
end in the start state, and they are merged into a few large units (26 units
for 64 MB). The diffs are still small, but applying them decompresses and
compresses the large units around the changes. See [Limitations](#limitations).

### The cost of a section

Each automatic section costs compression:

1. **57 bytes in the index** (40 bytes for its size and SHA-256 hash, 17 bytes
   for its unit).
2. **The end of its unit**: three hand-written blocks of 10 bytes, up to three
   raw block headers of 3 bytes, and the uncompressed tail after the first of
   the three matches (at most 256 bytes, typically a few dozen).
3. **A fresh compressor**: the unit cannot refer to the data of the previous
   sections, and has its own entropy tables. This is the dominant and most
   data-dependent part: text loses a lot, binary data little. At level 1–3,
   ZSTD chooses different parameters for small inputs (up to 256 KiB), which
   can even make the sections *smaller* than one compressed frame. At high
   levels, which use large windows and find long-range matches, it is
   expensive at every section size.

In a diff, a run of copied sections costs 25 bytes, and a patch 33 bytes plus
40 bytes per patched section plus its payload.

Measured total overhead of automatic sections compared to a single
`ZSTD_compress` (32 MB of each data set; the actual average sizes are 1–2 times
the requested ones):

| Data | Level | 4 KiB | 16 KiB | 64 KiB | 256 KiB | 1 MiB |
|---|---|---|---|---|---|---|
| ID pairs | 1 | +8.6 % | +2.4 % | +0.6 % | +0.2 % | +0.1 % |
| ID pairs | 3 | +7.6 % | +1.5 % | −0.3 % | −0.5 % | −0.4 % |
| ID pairs | 19 | +22 % | +18 % | +17 % | +29 % | +25 % |
| RDF text | 1 | +43 % | +14 % | +5.7 % | +1.3 % | +0.3 % |
| RDF text | 3 | +35 % | +8.0 % | +1.5 % | −1.7 % | −1.0 % |
| RDF text | 19 | +61 % | +22 % | +10 % | +4.5 % | +1.7 % |
| random integers < 2²⁴ | 1 | +7.8 % | +6.0 % | +5.3 % | +2.4 % | +0.1 % |
| random integers < 2²⁴ | 3 | −1.1 % | −2.7 % | −3.0 % | −2.5 % | −1.1 % |
| random integers < 2²⁴ | 19 | +4.0 % | +2.6 % | +2.4 % | +2.1 % | +0.6 % |
| sorted integers | 3 | +7.2 % | +1.8 % | +0.4 % | +0.1 % | +0.0 % |
| already compressed | 3 | +1.6 % | +0.8 % | +0.6 % | +0.5 % | +0.3 % |

**Recommendations:**

* The default average size is **64 KiB**: at level 3, it costs at most about
  1.5 % on all data sets above, and gives the fastest updates.
* At level 1, prefer **256 KiB** for text and other data with long matches.
* Below 16 KiB, the index alone costs several percent for well-compressible
  data (7–20 % at 4 KiB), and text loses a lot of compression. 4 KiB is the
  smallest supported average size.
* High levels (with large windows) lose 10–30 % with any section size. Use
  natural sections, or low levels: the sections that are compressed again when
  a diff is applied are compressed at the level of the target anyway, so a low
  level also makes applying faster.
* Check your own data with `evaluate_sections <file>`, and how its sections
  were grouped into units with `sectioned-zstd info`.

## Entry-independent units (version 2)

The units of version 1 must end in the decoder's start state, which needs byte
repetitions with the periods 8, 4 and 1 near their end. Real data often lacks
them, so its units grow to 100–250 KB, and each scattered change costs that much
decompression and compression.

With `ChunkingOptions::entryIndependentUnits_` (or
`UnitOptions::entryIndependent_` for `compressSectioned`), each unit is instead
**entry independent**: it decodes to the same content in every decoder state,
so it can end anywhere and units can be copied in any order. A unit is
compressed with plain `ZSTD_compress`. Then its first block(s) are
**transcoded**: matches that use one of the inherited repeat offsets `{1, 4,
8}` get explicit offsets, until the repeat-offset history no longer depends on
the entry state (see
[`EntryIndependence.h`](include/sectioned_zstd/EntryIndependence.h)). The
literals and the sequences stay the same, so the compressed size equals that
of `ZSTD_compress` for the same unit (within a few bytes).

Consequently:

* Sections can be small (4–32 KiB): a change costs one small unit, not a large
  one.
* With a reusable base, consecutive **new** sections are **merged** into a
  single unit of at most `maxMergedUnitSize_` bytes, which saves the overhead
  of compressing many small units one by one. When one section of a merged
  unit changes later, its other sections become units of their own again.
  Large caps do not pay off: every later change in a merged unit compresses
  the whole unit again. About twice the average section size works best.
* Units are decompressed **in place**, from the frame itself, without copying
  them behind a new frame header (`ZSTD_decompressContinue`).
* A diff to such a frame (diff version 2) copies complete units and records the
  unit boundaries of its patches, so that applying it reproduces the target
  exactly.

Measured on a real 6.4 MB QLever blob at level 1, with random 8-byte edits. The
"apply" column gives the time to apply the diff:

| | size vs. `ZSTD_compress` | apply, 1 edit | 10 edits | 50 edits |
|---|---|---|---|---|
| version 1, 64 KiB sections | ±0.0 % | 5.4 ms | 8.1 ms | 15.5 ms |
| version 2, 32 KiB sections | −0.2 % | 0.23 ms | 1.8 ms | 8.1 ms |
| version 2, 16 KiB sections | +1.2 % | 0.24 ms | 0.9 ms | 4.3 ms |
| version 2, 8 KiB sections | +2.7 % | 0.15 ms | 0.7 ms | 2.6 ms |

Applying an ordinary `--patch-from` diff to the whole blob (decompress, patch,
compress) takes 12.7 ms.

Smaller sections cost compression: the index alone takes 57 bytes per section
(3.5 % of the compressed size at 4 KiB, 11 % at 1 KiB), and each unit loses
the matches into the previous ones (another 4 % at 4 KiB, 19 % at 1 KiB). Below
about 4 KiB, applying a diff gets no faster either, because the cost per unit
dominates. Over several versions of the same blob (one version that changes
half of it, then versions with 10 scattered changes each), the best trade-offs
were:

| sections, merge cap | rewrite | each later version | size |
|---|---|---|---|
| 8 KiB, 16 KiB | 11.1 ms | 0.67 ms | +1.4 % |
| 16 KiB, none | 11.1 ms | 0.95 ms | ±0 |
| 32 KiB, none | 9.7 ms | 1.75 ms | −1.2 % |

## Limitations

* **A section can only be copied on its own if its data allows it.** To make
  the compressed blocks of a section copyable, the decoder has to be back in
  its initial state after them. This is achieved with three hand-written 3-byte
  matches with the offsets 8, 4, and 1 close to the end of the section (see
  [`docs/design.md`](docs/design.md)), so the data needs such repetitions near
  its end. Random and already compressed data has none and is stored
  uncompressed instead (which costs nothing for such data). A section that
  compresses well but has none of the repetitions is merged with the next
  section into one unit, which can then only be copied as a whole. For
  *natural* sections, this depends a lot on the data (measured with fixed
  sections of 64 KiB / 1 MiB):

  | Data | Sections | Units |
  |---|---|---|
  | sorted 64-bit integers | 245 / 16 | 6 / 4 |
  | random 64-bit integers below 2²⁴ | 245 / 16 | 30 / 8 |
  | 64-bit IDs with a type tag in the high bits | 245 / 16 | 6 / 1 |
  | text (IRIs) | 156 / 10 | 1 / 1 |

  *Automatic* sections end where the data allows it, if possible, so most of
  them are units of their own (see the measurements above), except for data
  without any repetitions with a period of 4 bytes, like sorted arrays of
  64-bit integers. If you control the format, end each natural section with
  24 zero bytes (three zero 64-bit integers, for example, as padding), which
  always provides the three matches. `sectioned-zstd info` shows how the
  sections were grouped into units.
* **The granularity is a section.** A changed section is decompressed, patched,
  and compressed as a whole. Use automatic sections to make the sections small
  where the data changes.
* **Everything is in memory.** There is no streaming API yet.
* **Moved data within changed sections** is only found by a patch if it comes
  from the sections of the base between the copies around the changed sections
  (or, for large runs of changes, from the part of the base at the same
  relative position). Unchanged sections are found wherever they moved.
* **Speed of the producer.** The chunking runs at 100–600 MB/s, and SHA-256
  at about 1.4 GB/s with the SHA extensions of x86 processors (used
  automatically if the processor supports them) or at about 400 MB/s with the
  portable implementation (all other platforms). Compressing with automatic
  sections at level 1 therefore takes about twice as long as a plain
  `ZSTD_compress`. Applying a diff hashes every patched section, so on
  processors without the SHA extensions, a diff that patches most of the
  target can be slower to apply than decompressing, patching, and compressing
  an ordinary frame.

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
  function is documented. Start with `SectionedFrame.h`, `SectionedDiff.h`,
  and `Chunking.h` (automatic sections); the other headers are the building
  blocks.

## Roadmap

* **Diffs that contain the compressed blocks of changed sections**, so that the
  consumer does not decompress or compress anything at all (larger diffs,
  zero CPU on the consumer). With small automatic sections, the extra size is
  only the compressed size of the changed sections.
* Faster producers: SHA-256 with the ARMv8 cryptography extensions, a
  vectorized chunker, and parallel compression of the sections.
* A streaming API.

## Origin and license

sectioned-zstd was written for the incremental updates of the binary blobs of
[QLever](https://github.com/ad-freiburg/qlever) and is licensed under the
[Apache License 2.0](LICENSE).
