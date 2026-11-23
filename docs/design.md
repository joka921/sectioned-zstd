# Design

This document explains why the compressed blocks of a section can be copied
into another ZSTD frame, how the library ensures it with only the stable ZSTD
API, and which alternatives were considered.

## The problem: blocks depend on the decoder state

A ZSTD frame consists of blocks. A compressed block may depend on what the
decoder has seen in the previous blocks of the same frame:

1. **The window**: a match copies bytes from earlier output.
2. **The entropy tables**: a block may reuse the Huffman and FSE tables of the
   previous block ("repeat" modes).
3. **The repeat offsets**: the three most recent match offsets, which later
   sequences can refer to by index. At the start of a frame, they are
   `{1, 4, 8}`.

So in general, a block cannot be moved to another frame or another position.

## Independent units

A sequence of blocks is an **independent unit** if it can be placed at any
position of a frame where the decoder is in the **start state** (repeat
offsets `{1, 4, 8}`), and it then decodes to the same content.

The blocks that a *fresh* ZSTD compressor (`ZSTD_compress`) produces for some
data satisfy this:

1. Their matches only refer to data that the compressor saw, i.e. to earlier
   bytes of the same unit.
2. The first block never reuses entropy tables.
3. They assume the repeat offsets of a frame start, `{1, 4, 8}`.

What a fresh compressor does **not** guarantee is the state *after* its
blocks: the repeat offsets are then whatever the last sequences used. So a unit
can be followed by another unit only if it **ends in the start state**.

## Ending in the start state with three hand-written matches

The repeat offsets after three matches with the explicit offsets `8`, `4`, and
`1` (in this order) are `{1, 4, 8}`, regardless of what came before.
Uncompressed ("raw") blocks do not change the repeat offsets. So a unit ends in
the start state if it ends like this:

```
 ┌──────────────────────────┬──────────┬──────┬──────────┬──────┬──────────┬──────┐
 │ blocks of ZSTD_compress  │ match    │ raw  │ match    │ raw  │ match    │ raw  │
 │ (data up to the 1st match)│ offset 8 │      │ offset 4 │      │ offset 1 │ tail │
 └──────────────────────────┴──────────┴──────┴──────────┴──────┴──────────┴──────┘
```

The three matches have length 3 (the minimum), so the data needs three 3-byte
repetitions with these periods close to its end: `x[p..p+2] == x[p-8..p-6]`,
then `x[q..q+2] == x[q-4..q-2]` for some `q > p`, then
`x[r..r+2] == x[r-1..r+1]` for some `r > q` (for example, a run of three equal
bytes). `IndependentUnit.cpp` searches for the latest such positions.
Everything after the first match (the *tail*) is stored in raw blocks, which
costs compression, so the tail may be at most 4 KiB or 5 % of the compressed
size of the rest of the unit, whichever is larger. A looser limit lets more
sections end in the start state, at a high price: with a limit of
`max(64 KiB, size / 16)`, sections of 64 KiB of integer data cost 25–30 % more
space, compared to 1–2 % with the current limit.

The stable ZSTD API cannot emit such blocks, so they are written by hand (see
[`HandWrittenBlocks.h`](../include/sectioned_zstd/HandWrittenBlocks.h)): a
compressed block with an empty raw literals section and a single sequence.
All three symbol tables use the "RLE" mode (a single symbol), which needs no
entropy coding and does not depend on previous tables. The bitstream only
contains the extra bits of the offset. Such a block is 10 bytes large.

**Verification.** Every hand-written tail is decoded by the installed ZSTD
together with compressed probes that use all three repeat offsets. If a
future version of ZSTD decoded it differently, the library would detect it and
treat the data as if it had no suitable matches. The results are therefore
always correct.

**Data without the three matches.**

* If storing the data uncompressed costs at most ~3 % more than compressing it
  (random data, already compressed data, short or empty sections), the unit
  consists of raw blocks only. Raw blocks do not change the decoder state at
  all, so such a unit always ends in the start state.
* Otherwise, the section is merged with the next section into one unit. A
  merged unit can only be copied as a whole. The typical case is a sorted array
  of 64-bit integers: the high bytes of neighboring values are equal, so there
  are many repetitions with period 8 and 1, but never with period 4. Ending
  the section with 24 zero bytes (three zero 64-bit integers) always provides
  the three matches. (At least 17 zero bytes are needed: the matches must not
  overlap, and the first one refers to the 8 bytes before it.)
* While sections are merged, `SectionedFrameBuilder` only tries to end the
  merged unit after a new section if that section itself contains the three
  matches (`hasFinalMatchesNearEnd`). Otherwise, a long chain of merged
  sections (for example, many automatic sections of a sorted array) would be
  compressed again for every section, which takes quadratic time.

## Reading a single unit

The stable API can only decompress complete frames. To decompress one unit,
its blocks are copied behind a new 13-byte *single segment* frame header with
the content size of the unit, and its last block gets the last-block flag
(`SingleSegmentFrame::decompressBlocks`). The copy is cheap compared to the
decompression.

## Sectioned frames

A sectioned frame (see [`format.md`](format.md)) is a single segment frame
whose blocks are the units of the sections, followed by a skippable frame with
the index. The single segment flag is needed because the units come from
compressors with different window sizes: a single segment frame has no window
limit (the window is the whole content). One-shot decompression
(`ZSTD_decompress`) is not affected by this. A *streaming* decompressor has to
allow a window as large as the content (`ZSTD_d_windowLogMax`), as for any
large single segment frame.

The builder (`SectionedFrameBuilder`) compresses a section only when the next
one is added, because only then is it known whether the section has to end in
the start state. The last unit also ends in the start state if possible, so
that the compressed form of a unit only depends on its content: copying a unit
gives exactly the same bytes as compressing its content again. This makes the
result of applying a diff byte-identical to the producer's target (for the
same ZSTD version).

## Automatic sections

Copying units only pays off if the sections of two versions of the data are
the same where the data is the same. Fixed-size sections do not have this
property: a single inserted byte shifts all later boundaries. The automatic
sections (`Chunking.h`) are therefore *content-defined*, like the chunks of
rsync, restic, or FastCDC: a boundary only depends on the bytes close to it,
so after an insertion or deletion the boundaries resynchronize at the next
boundary, and all sections except for the one or two around the change keep
their content (and their SHA-256 hash).

The special requirement here is that a section should end where a unit can end
in the start state, which is right after the three repetitions with the
periods 8, 4, and 1. The chunker therefore works in two steps:

1. After a minimum size (a quarter of the average size), a rolling *gear* hash
   (`hash = (hash << 1) + table[byte]`, which depends on the last 64 bytes)
   marks the first *candidate*, with a probability per byte that yields the
   requested average size.
2. The section ends at the first position after the candidate where a unit can
   end in the start state: right after a 3-byte repetition with period 1,
   which follows (without overlap) a repetition with period 4, which follows
   one with period 8, the first of which starts at most `maxTail_` bytes
   (at most 256) before the end. Three run-length counters (bytes that are
   equal to the byte 1, 4, and 8 positions earlier) find these positions in a
   single pass. Such a position again only depends on the bytes close to it,
   and the uncompressed tail of the unit is small.

If there is no such position after the candidate until the maximum size (four
times the average), the section ends right after the candidate. Its unit is
then merged with the next one, but the boundary is still content-defined, so
diffs still identify the unchanged sections (copying a section that is only a
part of a unit costs a decompression and compression, though). A positional
fallback (for example, the last possible end before the maximum size) would
make the units independent, but shifts the boundaries after every change: in
the measurements (100 edits in 64 MB, sections of 16 and 64 KiB), it left only
42–82 % of the bytes in unchanged sections, compared to 76–96 % with the
content-defined fallback (and 83–96 % instead of 10–14 % for sorted integers).

The density of the possible ends decides how well this works:

* Binary data with small integers (many zero bytes), random integers below
  2²⁴, and tagged IDs have many of them: almost every section is its own unit.
* Text has some (runs of spaces, digits, or repeated characters): most sections
  of 64 KiB or more are their own units, smaller ones are often merged.
* Sorted arrays of 64-bit integers have none (no repetitions with period 4):
  all sections are merged into a few large units. The automatic sections still
  make diffs small, but applying them is not faster than compressing
  everything. Interleave such arrays with zero padding, or use natural sections
  that end with zeros.
* Random or already compressed data has none, but is stored in raw blocks,
  which always end in the start state.

## Diffs

`computeDiff` matches the sections of the target with the sections of the base
by size and SHA-256 hash. A matched section becomes a *copy*. It prefers the
section that follows the previous copy, then the section at the same position,
so that runs of consecutive sections (and complete multi-section units) are
copied. A run of copies of consecutive base sections is a single entry of the
diff, so the size of a diff only depends on the number of changes.

All other sections are grouped into maximal *runs* of consecutive changed
sections, which are split into *patches* of at most 16 MiB (`DiffOptions`). A
patch is the content of its sections compressed at a high level relative to a
*reference* (like `zstd --patch-from`). The reference is the *gap*: the sections
of the base between the copies before and after the run, which is where the
content of the run most likely comes from (in the case of an insertion, the gap
is empty, and in the case of a modification, it is the old version of the
modified sections). If the gap has as many sections as the run (sections
were modified in place, the typical case for natural sections), each patch
only refers to the corresponding sections of the gap. If the gap is larger
than 64 MiB (for example, if everything changed and sections were split or
merged), the part of the gap at the same relative position as the patch is
used, extended by the size of the patch on both sides. If the copies
around the run are in a different order than in the base, the sections of the
base at the same positions as the run are used.

A diff identifies its base by a *fingerprint*: the SHA-256 hash of the list of
the sizes and hashes of all sections of the base.

`applyDiff` rebuilds the target with a `SectionedFrameBuilder`:

* A copy of base sections copies the compressed blocks of all units that are
  completely contained in it. The other copied sections (parts of units)
  are decompressed (each unit at most once) and compressed again.
* A patch decompresses the units of its reference, applies the patch, checks
  the SHA-256 hash of each of its sections, and compresses them.

## Alternatives that were considered

**One ZSTD frame per section.** Frames are independent by definition, and
`ZSTD_decompress` decodes a concatenation of frames. This would remove all the
hand-written blocks and the merging. But many existing readers size their
output buffer from the content size of the *first* frame
(`ZSTD_getFrameContentSize`) and then fail on a multi-frame file. The content
size of a frame cannot be faked, because the decoder checks it. Keeping
"exactly one frame" is what makes sectioned frames readable by every existing
reader.

**Editing the compressed sequences.** An insert or delete in the uncompressed
data only invalidates the matches that reach back across it. One could decode
the dirty blocks into their sequences, fix the offsets, and entropy-code them
again, without a match search. This needs an entropy encoder, which is not part
of the stable ZSTD API. It would also only save the match search of the changed
sections.

**Fixed-size sections.** Small fixed-size sections would also make a changed
section cheap to compress again, but an insertion or deletion shifts all
later boundaries, so all later sections change. This is why the automatic
sections are content-defined (see above). With natural sections that never
change size (for example, a header), fixed sections are fine.

**Shipping compressed blocks in the diff.** Instead of a patch, a diff could
contain the compressed units of the changed sections, so that the consumer does
not decompress or compress anything at all. With small automatic sections, this
costs about the compressed size of the changed sections (instead of a few bytes
for each change), which can be a good trade-off for small sections and slow
consumers. It is not implemented yet.
