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
  the section with 16 zero bytes always provides the three matches.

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

## Diffs

`computeDiff` matches the sections of the target with the sections of the base
by size and SHA-256 hash. A matched section becomes a *copy*. It prefers the
section that follows the previous copy, then the section at the same position,
so that complete multi-section units can be copied. Every other section
becomes a *patch*: the section compressed at a high level with the base section
at the same position as a reference (like `zstd --patch-from`).

`applyDiff` rebuilds the target with a `SectionedFrameBuilder`:

* A run of copies that covers a complete unit of the base (in order) copies
  that unit's compressed blocks.
* A copy of a section that is only a part of a base unit decompresses that unit
  (once) and compresses the section again.
* A patch decompresses the reference section (its unit), applies the patch,
  checks the SHA-256 hash of the result, and compresses it.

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

**Smaller sections.** Making a changed section cheap to recompress needs small
sections, so that an edit touches little data. Measurements on arrays of 64-bit
integers show that independently compressed chunks of 64 KiB (as separate
frames) cost less than 1 % of compression ratio at level 1–3, because such data
has few long-range matches. Within a single frame, however, a chunk can only
end where the data has the three repetitions (see above), which rules out
arbitrary chunk boundaries. A content-defined chunking within sections, whose
boundaries are placed right after such positions, with rsync-style matching of
chunks in the diff producer, is the main item of the roadmap. A variant of the
diff could then even ship the compressed blocks of the changed chunks, so that
applying it involves no compression at all.
