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
| 2 | version of the index format: 1, or 2 for entry-independent units (see below) |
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

**Version 2: entry-independent units.** The index has the same layout, but the
units are *entry independent* (see
[`EntryIndependence.h`](../include/sectioned_zstd/EntryIndependence.h)): they
decode to the same content in every state of the decoder, so they can end
anywhere and follow each other in any order. Their "ends in the start state"
byte is always `1`. The frame is still an ordinary ZSTD frame. Units of the
versions 1 and 2 are never mixed in one frame.

## Diff

A diff consists of a header, a list of entries, and the payloads of the
patches. Each entry produces one or more consecutive sections of the target,
in order: a **copy** of consecutive sections of the base, or a **patch** with
the content of consecutive sections of the target. The size of a diff is
therefore proportional to the number of changes, not to the number of
sections.

| Size | Field |
|---|---|
| 8 | magic bytes `SZSTDIFF` |
| 2 | version of the diff format: 1, or 2 if the target has entry-independent units (see below) |
| 4 | ZSTD compression level of the target (signed), used for the sections that are compressed while applying the diff |
| 32 | fingerprint of the base: the SHA-256 hash of the sizes (8 bytes each) and SHA-256 hashes of all sections of the base, in order (the same bytes as the per-section part of its index) |
| 8 | number of entries *E* |
| | *E* entries, see below |
| | the payloads of the patches, in the order of the entries |

A copy (25 bytes):

| Size | Field |
|---|---|
| 1 | kind: `0` |
| 8 | index of the first copied section of the base |
| 8 | number of copied sections (at least 1) |
| 8 | total size of the content of the copied sections |

A patch (33 bytes + 40 bytes per section):

| Size | Field |
|---|---|
| 1 | kind: `1` |
| 8 | index of the first section of the base in the reference |
| 8 | number of sections of the base in the reference (`0` for no reference) |
| 8 | number of sections of the target in the patch *P* (at least 1) |
| 8 | size of the payload |
| 40 × *P* | per section of the target: size of its content (8), SHA-256 hash of its content (32) |

**Version 2** (the target has entry-independent units) differs in two ways, so
that applying the diff reproduces the units of the target exactly:

- Each copy consists of complete units of the base (which must have
  entry-independent units as well), which are copied as they are.
- Each patch consists of complete units of the target: each of its sections has
  a 41st byte that is `1` iff a unit of the target ends with it, which is the
  case for the last section of each patch.

The payload of a patch is a regular ZSTD frame (with content size and checksum)
of the concatenated content of its sections, which was compressed with the
concatenated content of the reference sections as a prefix
(`ZSTD_CCtx_refPrefix`, like `zstd --patch-from`), see
[`PatchFrom.h`](../include/sectioned_zstd/PatchFrom.h). Its window may be
larger than the default limit of decompressors, so it has to be decompressed
with a raised `ZSTD_d_windowLogMax`.

`applyDiff` checks the fingerprint (a diff only applies to its base), that all
indices and sizes of the entries match the base, and the SHA-256 hash of every
patched section. The sections and hashes of the copied sections are taken from
the index of the base.
