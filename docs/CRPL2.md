# CRPL2 — the Replay P0 packet container

`berry/crpl2.h` and `core/replay/crpl2.cpp` are the first piece of the packet-based
game replay: the on-disk container only. There are no game hooks, no seam
lookups and no playback in this module yet. It is host-testable and pure.

The existing `berry/replay_format.h` (`BRPL`) is the keyframe/delta container.
CRPL2 is the packet-stream container a recorder will write: a tick-indexed
sequence of opaque packets, split into independently checksummed segments, with
a snapshot table for seeking.

## Feature flag

`BERRY_FEATURE_REPLAY_CRPL2` is **off by default** in the header. Every entry
point returns `Error::Disabled` when it is off. The host build enables it for
the tests and host tools (`-DBERRY_FEATURE_REPLAY_CRPL2=1` in `CXXFLAGS`,
`TEST_CXXFLAGS` and `SAN_CXXFLAGS`); `SHARED_CXXFLAGS` (the shipping library)
and the Android build do not define it. The module is therefore compiled but
inert outside the host until Replay P0 is verified.

## Layout (little-endian)

```
0   "CRP2" | version u16 (=2) | flags u16 (reserved, 0)
8   buildId u32 | protocolVersion u32 | tickRate u32
20  startUnixMillis u64
28  segmentCount u32 | snapshotCount u32 | labelBytes u32 | reserved u32
44  label[labelBytes]
    segment table:  { startTick u64 | endTick u64 | recordCount u32 |
                      flags u32 (0) | dataOffset u64 | dataBytes u32 |
                      crc32 u32 } * segmentCount
    snapshot table: { tick u64 | segmentIndex u32 | reserved u32 (0) |
                      dataOffset u64 | dataBytes u32 | crc32 u32 } *
                    snapshotCount
    segment blocks, then snapshot blobs (in table order)
    "CRPE" | fileCrc u32 | fileBytes u64
```

A segment block is `recordCount` copies of:

```
tick u64 | kind u16 | dir u8 | reserved u8 (0) | payloadBytes u32 | payload
```

* **Per-segment CRC-32** (IEEE, the same polynomial as `.crpl`) covers the whole
  segment block. A segment is decoded only after its CRC matches.
* **File CRC-32** covers every byte before the footer magic. `fileBytes` is the
  total file size, so truncation and trailing bytes are refused.
* **Snapshot index.** Each snapshot names the segment whose tick span contains
  its tick, and the table is sorted by tick. `FindSnapshotAtOrBefore` binary
  searches it, so a seek decodes one segment, not the file from the start.
* **Untrusted input.** Every count, offset and length is checked against a cap
  and against the bytes actually present before it is used. The reader never
  allocates from a count it has not bounded, and a failed read leaves the
  output container empty.

## Tests

`tests/test_crpl2.cpp` round-trips a multi-segment, multi-snapshot container and
proves malformed files are refused: bad magic/version, truncation at every
length, trailing bytes, a corrupted segment CRC (with the file CRC repaired so
the segment check is the one that fires), a corrupted snapshot CRC, a bad data
offset, and oversized counts. It also covers the writer's own validation
(backwards ticks, records outside their segment, snapshot ordering, limits).

`tests/test_crpl2_fuzz.cpp` mutates a well-formed file and **repairs the
checksums** the mutation invalidates, so the fuzzer reaches the header, table
and record parsers instead of stopping at the first CRC mismatch. It asserts
the reader never crashes, that an accepted file is internally consistent
(ordered ticks, records inside their segment, snapshots inside their segment),
and that `ReadSummary` agrees with `Read`. Run it under ASan+UBSan.

## What is deliberately not here

* No compression. `flags` reserves room for a compressed segment; P0 keeps the
  block format raw so the container and its tests are independent of a codec.
* No game hooks, packet serializer or playback. Those are R1+ and every offset
  is version-specific.
* No launcher wiring. The launcher still reads the existing `.crpl` files.
