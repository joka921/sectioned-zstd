# File formats

All integers are **little endian**. "ZSTD frame", "block", "skippable frame",
and the field names refer to [RFC 8878](https://datatracker.ietf.org/doc/html/rfc8878);
the comment at the top of [`FrameHeader.h`](../include/sectioned_zstd/FrameHeader.h)
summarizes the parts that are relevant here.

## Sectioned frame

A sectioned frame is a regular ZSTD frame followed by one skippable frame:

```
┌─────────────────────────────── regular ZSTD frame ───────────────────────────────┐
│ frame header (13 bytes) │ blocks of unit 0 │ blocks of unit 1 │ ... │ unit n − 1 │
└──────────────────────────────────────────────────────────────────────────────────┘
┌──────────────────────── skippable frame (the index) ─────────────────────────────┐
│ magic 0x184D2A5B │ size (4 bytes) │ index content │ total frame size (4 bytes)   │
└──────────────────────────────────────────────────────────────────────────────────┘
```

### The regular frame

* **Frame header** (13 bytes): the magic number `0xFD2FB528`, the frame header
  descriptor `0xE0` (content size stored in 8 bytes, single segment, no
  checksum, no dictionary), and the content size (8 bytes). A *single segment*
  frame has no window descriptor: its window is the whole content, so blocks
  that were produced by compressors with different window sizes can be
  combined (see `SingleSegmentFrame` in
  [`FrameBlocks.h`](../include/sectioned_zstd/FrameBlocks.h)).
* **Units**: the blocks of the units follow each other directly. Each unit
  encodes one or more consecutive sections and consists of complete blocks.
  Only the last block of the last unit has the last-block flag set. All units
  except the last one end in the *start state* of the decoder (see
  [`design.md`](design.md)); the last one does so if its content allows it.
* There is no checksum: it would have to be recomputed from the whole content
  whenever units are copied. The integrity of the content is protected by the
  SHA-256 hashes of the sections instead.

### The index

The skippable frame uses the magic variant `0xB` (magic number `0x184D2A5B`).
Its ZSTD content size (the 4 bytes after the magic number) includes the
trailing total frame size, so ZSTD skips the whole frame. The trailing 4 bytes
contain the total size of the skippable frame, so that it can be found from the
end of the data.

The index content:

| Size | Field |
|---|---|
| 8 | magic bytes `SZSTDIDX` |
| 2 | version of the index format, currently 1 |
| 8 | number of sections *S* |
| 8 | number of units *U* |
| 4 | ZSTD compression level of the units (signed) |
| 40 × *S* | per section: size of its content (8), SHA-256 hash of its content (32) |
| 17 × *U* | per unit: number of sections (8), size of its compressed blocks (8), ends in the start state (1, `0` or `1`) |

`SectionedFrame::read` validates everything that can be validated without
decompressing: the sizes of the index, that the units cover exactly the
blocks of the frame and all sections, that the content size of the frame
header is the sum of the section sizes, that the blocks of each unit are
complete, and that only the last unit ends with the last block of the frame and
may fail to end in the start state.

## Diff

| Size | Field |
|---|---|
| 8 | magic bytes `SZSTDIFF` |
| 2 | version of the diff format, currently 1 |
| 4 | ZSTD compression level of the target (signed), used for the sections that are compressed while applying the diff |
| 8 | number of sections *S* of the target |
| 57 × *S* | per section of the target: see below |
| | the payloads of the patches, in the order of the sections |

Per section of the target:

| Size | Field |
|---|---|
| 8 | size of the content of the section |
| 32 | SHA-256 hash of the content of the section |
| 1 | kind: `0` = copy, `1` = patch |
| 8 | copy: index of the copied section of the base. Patch: index of the section of the base that is the reference of the patch, or `0xFFFFFFFFFFFFFFFF` for none |
| 8 | size of the payload (always `0` for a copy) |

The payload of a patch is a regular ZSTD frame (with content size and checksum)
that was compressed with the reference section as a prefix (`ZSTD_CCtx_refPrefix`,
like `zstd --patch-from`), see [`PatchFrom.h`](../include/sectioned_zstd/PatchFrom.h).
Its window may be larger than the default limit of decompressors, so it has to
be decompressed with a raised `ZSTD_d_windowLogMax`.
