#pragma once
// CRPL2: the packet-replay container for Replay P0.
//
// The existing `berry/replay_format.h` (BRPL) is a keyframe/delta container.
// CRPL2 is the packet-stream container the native recorder will write: a
// tick-indexed sequence of opaque packets, split into independently checksummed
// segments, with a snapshot table that lets a player seek without decoding the
// whole file.
//
// The format is little-endian and deliberately simple. There is no compression
// yet (the `flags` field reserves room for it), no game memory, and no hook.
// Every byte is validated on read, so the module is host-testable and safe to
// feed untrusted files. Nothing here is wired to the game: Replay P0 is the
// container and its tests only.
//
// Feature flag: `BERRY_FEATURE_REPLAY_CRPL2` (default 0). When it is 0 every
// entry point refuses with `Error::Disabled`, so an unfinished format cannot be
// used by accident. Host tests compile with the flag on; the shipping library
// and the Android build leave it off.
//
// Layout, little-endian:
// @code
//   0  "CRP2" | version u16 | flags u16          (flags reserved, must be 0)
//   8  buildId u32 | protocolVersion u32 | tickRate u32
//   20 startUnixMillis u64
//   28 segmentCount u32 | snapshotCount u32 | labelBytes u32 | reserved u32
//   44 label[labelBytes]
//      segment table: { startTick u64 | endTick u64 | recordCount u32 |
//                       flags u32 | dataOffset u64 | dataBytes u32 |
//                       crc32 u32 } * segmentCount
//      snapshot table: { tick u64 | segmentIndex u32 | reserved u32 |
//                        dataOffset u64 | dataBytes u32 | crc32 u32 } *
//                       snapshotCount
//      segment blocks, then snapshot blobs (in table order)
//      "CRPE" | fileCrc u32 | fileBytes u64
// @endcode
//
// A segment block is `{ tick u64 | kind u16 | dir u8 | reserved u8 |
// payloadBytes u32 | payload[payloadBytes] } * recordCount`. The segment CRC
// covers the whole block; the file CRC covers every byte before the footer
// magic. `fileBytes` is the total file size, so truncation and trailing bytes
// are both refused.

#include "berry/types.h"

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

#ifndef BERRY_FEATURE_REPLAY_CRPL2
#define BERRY_FEATURE_REPLAY_CRPL2 0
#endif

namespace Berry::Crpl2 {

/// True when the module is enabled in the translation unit that includes this
/// header. The codec itself is always compiled (it is pure, allocation-bounded
/// code); the flag gates its use until Replay P0 is verified.
inline constexpr bool kEnabled = BERRY_FEATURE_REPLAY_CRPL2 != 0;

/// The four bytes at the front of a CRPL2 file: "CRP2".
inline constexpr char kMagic[4] = {'C', 'R', 'P', '2'};

/// The version this build writes and accepts. A different version is refused,
/// never guessed at.
inline constexpr u16 kVersion = 2;

/// What a record carries. The container does not interpret the payload; the
/// kind only routes it. Unknown values are preserved on read, so an older
/// reader can copy a newer file without losing records it does not understand.
enum class Kind : u16 {
  Unknown = 0,
  Packet = 1,
  Chunk = 2,
  EntitySpawn = 3,
  EntityMove = 4,
  EntityMetadata = 5,
  Equipment = 6,
  Skin = 7,
  TimeWeather = 8,
  PlayerInput = 9,
  Event = 10,
  EntityLeave = 11,
  RunSeed = 12,
};

/// Why a file was refused. Every failure leaves the caller's container empty.
enum class Error : u32 {
  Ok = 0,
  Disabled,    // the feature flag is off in this build
  BadMagic,    // not a CRPL2 file
  BadVersion,  // a version or reserved flag this build does not know
  Truncated,   // a read ran past the end of the file
  BadHeader,   // a header field is out of range
  BadTable,    // a table count or size is inconsistent with the file
  BadOffset,   // a segment/snapshot offset is outside the data area
  BadCrc,      // a segment, snapshot or file checksum does not match
  BadRecord,   // a record inside a segment is malformed
  TickOrder,   // ticks are not monotonic
  TooLarge,    // a declared count or size exceeds a cap
  IoError,     // the writer was already finished
};

const char* ErrorName(Error error);

/// The identity of the build a replay was recorded against. Packet ids and
/// struct layouts are a property of the build, so a player refuses a mismatch.
struct Header {
  u32 buildId = 0;
  u32 protocolVersion = 0;
  u32 tickRate = 20;
  u64 startUnixMillis = 0;
  std::string buildLabel;
};

/// One opaque packet (or marker) at a tick. `dir` is 0 for inbound and 1 for
/// outbound; the container stores it as a byte and does not interpret it.
struct Record {
  u64 tick = 0;
  u16 kind = static_cast<u16>(Kind::Unknown);
  u8 dir = 0;
  std::string payload;
};

/// A contiguous, independently checksummed span of records.
struct Segment {
  u64 startTick = 0;
  u64 endTick = 0;
  std::vector<Record> records;
};

/// A world snapshot at a tick, stored as an opaque blob. `segmentIndex` names
/// the segment whose span contains `tick`, which is what the seek index uses.
struct Snapshot {
  u64 tick = 0;
  u32 segmentIndex = 0;
  std::string payload;
};

struct Container {
  Header header;
  std::vector<Segment> segments;
  std::vector<Snapshot> snapshots;
};

/// The header and counts, without the segment or snapshot payloads.
struct Summary {
  Header header;
  u32 segmentCount = 0;
  u32 snapshotCount = 0;
  u64 firstTick = 0;
  u64 lastTick = 0;
  u64 recordCount = 0;
  u64 totalBytes = 0;
};

/// Caps enforced before any allocation or seek. A replay is untrusted input.
struct Limits {
  u32 maxSegments = 1000000;
  u32 maxSnapshots = 1000000;
  u32 maxRecordsPerSegment = 1000000;
  u32 maxPayloadBytes = 8u * 1024u * 1024u;
  u32 maxSnapshotBytes = 64u * 1024u * 1024u;
  u64 maxSegmentBytes = 64ull * 1024ull * 1024ull;
  u64 maxFileBytes = 512ull * 1024ull * 1024ull;
  u32 maxLabelBytes = 256;
};

/// Builds a container in memory. `AddSegment`/`AddSnapshot` validate their
/// input; `Finish` lays out the tables and data, computes every checksum, and
/// serializes the file. A writer may not append after `Finish`.
class Writer {
 public:
  explicit Writer(Header header, Limits limits = {});

  Error AddSegment(u64 startTick, u64 endTick, std::vector<Record> records);
  Error AddSnapshot(u64 tick, u32 segmentIndex, std::string_view payload);

  /// Serializes the file into `out`. On failure `out` is left unchanged.
  Error Finish(std::string& out);

  const Header& header() const { return header_; }
  std::size_t segmentCount() const { return segments_.size(); }
  std::size_t snapshotCount() const { return snapshots_.size(); }
  bool finished() const { return finished_; }

 private:
  Header header_;
  Limits limits_;
  std::vector<Segment> segments_;
  std::vector<Snapshot> snapshots_;
  bool finished_{false};
};

/// Parses and verifies a complete file. On failure `out` is empty and `*error`
/// (when non-null) says why.
bool Read(std::string_view bytes, Container& out, const Limits& limits = {},
          Error* error = nullptr);

/// Reads the header, counts, tick range and total size without materializing
/// the segment or snapshot payloads. Still verifies the file checksum and the
/// table bounds; per-segment checksums are checked by `Read`, not here.
bool ReadSummary(std::string_view bytes, Summary& out, const Limits& limits = {},
                 Error* error = nullptr);

/// The last snapshot at or before `tick`, or null when there is none.
const Snapshot* FindSnapshotAtOrBefore(const Container& container, u64 tick);

}  // namespace Berry::Crpl2
