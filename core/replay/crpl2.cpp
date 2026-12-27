/**
 * @file crpl2.cpp
 * @brief Writer and reader for the CRPL2 packet-replay container (Replay P0).
 *
 * The layout is documented in `berry/crpl2.h`. This file is the only place
 * that knows the byte offsets; everything above it works in ticks, records and
 * opaque payloads. A read verifies the file checksum, then each segment's
 * checksum, then parses the records with a bounds-checked cursor. A write
 * validates every input before it lays out the tables, so a `Finish` that
 * succeeds always produces a file `Read` accepts.
 */

#include "berry/crpl2.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>
#include <utility>

namespace Berry::Crpl2 {
namespace {

constexpr std::size_t kFixedHeaderBytes = 44;
constexpr std::size_t kSegmentEntryBytes = 40;
constexpr std::size_t kSnapshotEntryBytes = 32;
constexpr std::size_t kRecordHeaderBytes = 16;
constexpr std::size_t kFooterBytes = 16;
constexpr u32 kMaxTickRate = 1000000;

constexpr std::array<char, 4> kFooterMagic{'C', 'R', 'P', 'E'};

void PutU8(std::string& out, u8 v) {
  out.push_back(static_cast<char>(v));
}

void PutU16(std::string& out, u16 v) {
  for (int i = 0; i < 2; ++i) {
    out.push_back(static_cast<char>((v >> (8 * i)) & 0xFFu));
  }
}

void PutU32(std::string& out, u32 v) {
  for (int i = 0; i < 4; ++i) {
    out.push_back(static_cast<char>((v >> (8 * i)) & 0xFFu));
  }
}

void PutU64(std::string& out, u64 v) {
  for (int i = 0; i < 8; ++i) {
    out.push_back(static_cast<char>((v >> (8 * i)) & 0xFFu));
  }
}

/// A bounds-checked cursor. Every read fails rather than returning a partial
/// value, and no offset arithmetic can overflow.
class Cursor {
 public:
  explicit Cursor(std::string_view bytes) : bytes_(bytes) {}

  bool U8(u8& v) {
    if (offset_ >= bytes_.size()) return false;
    v = static_cast<u8>(static_cast<unsigned char>(bytes_[offset_]));
    ++offset_;
    return true;
  }

  bool U16(u16& v) {
    if (bytes_.size() - offset_ < 2) return false;
    v = 0;
    for (int i = 0; i < 2; ++i) {
      v |= static_cast<u16>(static_cast<unsigned char>(bytes_[offset_ + i]))
           << (8 * i);
    }
    offset_ += 2;
    return true;
  }

  bool U32(u32& v) {
    if (bytes_.size() - offset_ < 4) return false;
    v = 0;
    for (int i = 0; i < 4; ++i) {
      v |= static_cast<u32>(static_cast<unsigned char>(bytes_[offset_ + i]))
           << (8 * i);
    }
    offset_ += 4;
    return true;
  }

  bool U64(u64& v) {
    if (bytes_.size() - offset_ < 8) return false;
    v = 0;
    for (int i = 0; i < 8; ++i) {
      v |= static_cast<u64>(static_cast<unsigned char>(bytes_[offset_ + i]))
           << (8 * i);
    }
    offset_ += 8;
    return true;
  }

  bool Bytes(std::size_t count, std::string_view& v) {
    if (count > bytes_.size() - offset_) return false;
    v = bytes_.substr(offset_, count);
    offset_ += count;
    return true;
  }

  bool Tag(std::string_view tag) {
    std::string_view v;
    return Bytes(tag.size(), v) && v == tag;
  }

  std::size_t offset() const { return offset_; }

 private:
  std::string_view bytes_;
  std::size_t offset_{0};
};

/// CRC-32 (IEEE 802.3, reflected polynomial 0xEDB88320), the same checksum the
/// existing `.crpl` container uses. The table is initialized once.
const std::array<u32, 256>& CrcTable() {
  static const std::array<u32, 256> table = [] {
    std::array<u32, 256> t{};
    for (u32 i = 0; i < 256; ++i) {
      u32 c = i;
      for (int k = 0; k < 8; ++k) {
        c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
      }
      t[i] = c;
    }
    return t;
  }();
  return table;
}

u32 Crc32(std::string_view bytes) {
  const auto& table = CrcTable();
  u32 crc = 0xFFFFFFFFu;
  for (const char ch : bytes) {
    crc = table[(crc ^ static_cast<u8>(static_cast<unsigned char>(ch))) & 0xFFu] ^
          (crc >> 8);
  }
  return crc ^ 0xFFFFFFFFu;
}

struct SegmentEntry {
  u64 startTick = 0;
  u64 endTick = 0;
  u64 dataOffset = 0;
  u32 recordCount = 0;
  u32 flags = 0;
  u32 dataBytes = 0;
  u32 crc = 0;
};

struct SnapshotEntry {
  u64 tick = 0;
  u64 dataOffset = 0;
  u32 segmentIndex = 0;
  u32 reserved = 0;
  u32 dataBytes = 0;
  u32 crc = 0;
};

struct ParsedHead {
  Header header;
  std::vector<SegmentEntry> segments;
  std::vector<SnapshotEntry> snapshots;
  std::size_t footerOffset = 0;
  std::size_t dataStart = 0;
};

/// Parses the fixed header, the footer, the file checksum and the two tables.
/// It does not read record payloads or verify per-segment checksums; `Read`
/// does that after this returns.
bool ParseHead(std::string_view bytes, const Limits& limits, ParsedHead& head,
               Error& error) {
  head = ParsedHead{};
  error = Error::Ok;

  if (bytes.size() < kFixedHeaderBytes + kFooterBytes) {
    error = Error::Truncated;
    return false;
  }

  Cursor cursor(bytes);
  if (!cursor.Tag(std::string_view(kMagic, sizeof kMagic))) {
    error = Error::BadMagic;
    return false;
  }

  u16 version = 0;
  u16 flags = 0;
  if (!cursor.U16(version) || !cursor.U16(flags)) {
    error = Error::Truncated;
    return false;
  }
  if (version != kVersion || flags != 0) {
    error = Error::BadVersion;
    return false;
  }

  if (!cursor.U32(head.header.buildId) ||
      !cursor.U32(head.header.protocolVersion) ||
      !cursor.U32(head.header.tickRate) ||
      !cursor.U64(head.header.startUnixMillis)) {
    error = Error::Truncated;
    return false;
  }

  u32 segmentCount = 0;
  u32 snapshotCount = 0;
  u32 labelBytes = 0;
  u32 reserved = 0;
  if (!cursor.U32(segmentCount) || !cursor.U32(snapshotCount) ||
      !cursor.U32(labelBytes) || !cursor.U32(reserved)) {
    error = Error::Truncated;
    return false;
  }
  if (reserved != 0) {
    error = Error::BadHeader;
    return false;
  }
  if (cursor.offset() != kFixedHeaderBytes) {
    error = Error::BadHeader;
    return false;
  }
  if (head.header.tickRate > kMaxTickRate) {
    error = Error::BadHeader;
    return false;
  }
  if (segmentCount > limits.maxSegments || snapshotCount > limits.maxSnapshots ||
      labelBytes > limits.maxLabelBytes) {
    error = Error::TooLarge;
    return false;
  }

  const std::size_t footerOffset = bytes.size() - kFooterBytes;
  {
    Cursor footer(bytes.substr(footerOffset));
    std::string_view footerMagic;
    u32 fileCrc = 0;
    u64 fileBytes = 0;
    if (!footer.Tag(std::string_view(kFooterMagic.data(), kFooterMagic.size())) ||
        !footer.U32(fileCrc) || !footer.U64(fileBytes)) {
      error = Error::Truncated;
      return false;
    }
    if (fileBytes != bytes.size()) {
      error = Error::BadHeader;
      return false;
    }
    if (Crc32(bytes.substr(0, footerOffset)) != fileCrc) {
      error = Error::BadCrc;
      return false;
    }
  }

  if (labelBytes > footerOffset - kFixedHeaderBytes) {
    error = Error::Truncated;
    return false;
  }
  std::string_view label;
  if (!cursor.Bytes(labelBytes, label)) {
    error = Error::Truncated;
    return false;
  }
  head.header.buildLabel.assign(label);

  const std::size_t headerBytes = kFixedHeaderBytes + labelBytes;
  const std::size_t remaining = footerOffset - headerBytes;
  const u64 segmentTableBytes =
      static_cast<u64>(segmentCount) * kSegmentEntryBytes;
  const u64 snapshotTableBytes =
      static_cast<u64>(snapshotCount) * kSnapshotEntryBytes;
  if (segmentTableBytes > remaining ||
      snapshotTableBytes > remaining - segmentTableBytes) {
    error = Error::BadTable;
    return false;
  }
  const std::size_t dataStart = headerBytes +
                                static_cast<std::size_t>(segmentTableBytes) +
                                static_cast<std::size_t>(snapshotTableBytes);

  head.segments.reserve(segmentCount);
  u64 expectedData = dataStart;
  for (u32 i = 0; i < segmentCount; ++i) {
    SegmentEntry entry;
    if (!cursor.U64(entry.startTick) || !cursor.U64(entry.endTick) ||
        !cursor.U32(entry.recordCount) || !cursor.U32(entry.flags) ||
        !cursor.U64(entry.dataOffset) || !cursor.U32(entry.dataBytes) ||
        !cursor.U32(entry.crc)) {
      error = Error::Truncated;
      return false;
    }
    if (entry.flags != 0) {
      error = Error::BadHeader;
      return false;
    }
    if (entry.endTick < entry.startTick) {
      error = Error::TickOrder;
      return false;
    }
    if (entry.recordCount > limits.maxRecordsPerSegment ||
        entry.dataBytes > limits.maxSegmentBytes) {
      error = Error::TooLarge;
      return false;
    }
    if (entry.dataOffset < dataStart || entry.dataOffset > footerOffset ||
        entry.dataBytes > footerOffset - entry.dataOffset) {
      error = Error::BadOffset;
      return false;
    }
    if (entry.recordCount > entry.dataBytes / kRecordHeaderBytes) {
      error = Error::BadTable;
      return false;
    }
    if (i > 0 && entry.startTick < head.segments.back().endTick) {
      error = Error::TickOrder;
      return false;
    }
    if (entry.dataOffset < expectedData) {
      error = Error::BadOffset;
      return false;
    }
    expectedData = entry.dataOffset + entry.dataBytes;
    head.segments.push_back(entry);
  }

  head.snapshots.reserve(snapshotCount);
  for (u32 i = 0; i < snapshotCount; ++i) {
    SnapshotEntry entry;
    if (!cursor.U64(entry.tick) || !cursor.U32(entry.segmentIndex) ||
        !cursor.U32(entry.reserved) || !cursor.U64(entry.dataOffset) ||
        !cursor.U32(entry.dataBytes) || !cursor.U32(entry.crc)) {
      error = Error::Truncated;
      return false;
    }
    if (entry.reserved != 0) {
      error = Error::BadHeader;
      return false;
    }
    if (entry.segmentIndex >= segmentCount) {
      error = Error::BadRecord;
      return false;
    }
    const SegmentEntry& segment = head.segments[entry.segmentIndex];
    if (entry.tick < segment.startTick || entry.tick > segment.endTick) {
      error = Error::BadRecord;
      return false;
    }
    if (i > 0 && entry.tick < head.snapshots.back().tick) {
      error = Error::TickOrder;
      return false;
    }
    if (entry.dataBytes > limits.maxSnapshotBytes) {
      error = Error::TooLarge;
      return false;
    }
    if (entry.dataOffset < dataStart || entry.dataOffset > footerOffset ||
        entry.dataBytes > footerOffset - entry.dataOffset) {
      error = Error::BadOffset;
      return false;
    }
    if (entry.dataOffset < expectedData) {
      error = Error::BadOffset;
      return false;
    }
    expectedData = entry.dataOffset + entry.dataBytes;
    head.snapshots.push_back(entry);
  }

  if (cursor.offset() != dataStart) {
    error = Error::BadTable;
    return false;
  }

  head.footerOffset = footerOffset;
  head.dataStart = dataStart;
  return true;
}

bool Fail(Container& out, Error* error, Error value) {
  out = Container{};
  if (error != nullptr) *error = value;
  return false;
}

bool FailSummary(Summary& out, Error* error, Error value) {
  out = Summary{};
  if (error != nullptr) *error = value;
  return false;
}

/// Encodes one segment's records and computes its checksum. The caller has
/// already validated the record count and each payload length.
Error BuildSegmentBlock(const Segment& segment, const Limits& limits,
                        std::string& block, u32& crc) {
  u64 bytes = 0;
  for (const Record& record : segment.records) {
    bytes += kRecordHeaderBytes + record.payload.size();
    if (bytes > limits.maxSegmentBytes) return Error::TooLarge;
  }

  block.clear();
  block.reserve(static_cast<std::size_t>(bytes));
  for (const Record& record : segment.records) {
    PutU64(block, record.tick);
    PutU16(block, record.kind);
    PutU8(block, record.dir);
    PutU8(block, 0);
    PutU32(block, static_cast<u32>(record.payload.size()));
    block.append(record.payload);
  }
  crc = Crc32(std::string_view(block));
  return Error::Ok;
}

}  // namespace

const char* ErrorName(Error error) {
  switch (error) {
    case Error::Ok: return "ok";
    case Error::Disabled: return "feature-disabled";
    case Error::BadMagic: return "bad-magic";
    case Error::BadVersion: return "bad-version";
    case Error::Truncated: return "truncated";
    case Error::BadHeader: return "bad-header";
    case Error::BadTable: return "bad-table";
    case Error::BadOffset: return "bad-offset";
    case Error::BadCrc: return "bad-crc";
    case Error::BadRecord: return "bad-record";
    case Error::TickOrder: return "tick-order";
    case Error::TooLarge: return "too-large";
    case Error::IoError: return "io-error";
  }
  return "unknown";
}

Writer::Writer(Header header, Limits limits)
    : header_(std::move(header)), limits_(limits) {}

Error Writer::AddSegment(u64 startTick, u64 endTick,
                         std::vector<Record> records) {
  if (!kEnabled) return Error::Disabled;
  if (finished_) return Error::IoError;
  if (segments_.size() >= limits_.maxSegments) return Error::TooLarge;
  if (startTick > endTick) return Error::TickOrder;
  if (!segments_.empty() && startTick < segments_.back().endTick) {
    return Error::TickOrder;
  }
  if (records.size() > limits_.maxRecordsPerSegment) return Error::TooLarge;

  u64 previousTick = startTick;
  bool first = true;
  for (const Record& record : records) {
    if (record.payload.size() > limits_.maxPayloadBytes) return Error::TooLarge;
    if (record.tick < startTick || record.tick > endTick) return Error::BadRecord;
    if (!first && record.tick < previousTick) return Error::TickOrder;
    previousTick = record.tick;
    first = false;
  }

  Segment segment;
  segment.startTick = startTick;
  segment.endTick = endTick;
  segment.records = std::move(records);
  segments_.push_back(std::move(segment));
  return Error::Ok;
}

Error Writer::AddSnapshot(u64 tick, u32 segmentIndex,
                          std::string_view payload) {
  if (!kEnabled) return Error::Disabled;
  if (finished_) return Error::IoError;
  if (snapshots_.size() >= limits_.maxSnapshots) return Error::TooLarge;
  if (segmentIndex >= segments_.size()) return Error::BadRecord;
  if (payload.size() > limits_.maxSnapshotBytes) return Error::TooLarge;

  const Segment& segment = segments_[segmentIndex];
  if (tick < segment.startTick || tick > segment.endTick) {
    return Error::BadRecord;
  }
  if (!snapshots_.empty() && tick < snapshots_.back().tick) {
    return Error::TickOrder;
  }

  Snapshot snapshot;
  snapshot.tick = tick;
  snapshot.segmentIndex = segmentIndex;
  snapshot.payload.assign(payload);
  snapshots_.push_back(std::move(snapshot));
  return Error::Ok;
}

Error Writer::Finish(std::string& out) {
  if (!kEnabled) return Error::Disabled;
  if (finished_) return Error::IoError;
  if (header_.buildLabel.size() > limits_.maxLabelBytes) return Error::TooLarge;
  if (header_.tickRate > kMaxTickRate) return Error::BadHeader;
  if (segments_.size() > limits_.maxSegments ||
      snapshots_.size() > limits_.maxSnapshots) {
    return Error::TooLarge;
  }

  std::vector<std::string> blocks(segments_.size());
  std::vector<u32> segmentCrcs(segments_.size(), 0);
  for (std::size_t i = 0; i < segments_.size(); ++i) {
    const Error error =
        BuildSegmentBlock(segments_[i], limits_, blocks[i], segmentCrcs[i]);
    if (error != Error::Ok) return error;
  }

  const u64 labelBytes = header_.buildLabel.size();
  const u64 segmentCount = segments_.size();
  const u64 snapshotCount = snapshots_.size();
  u64 total = kFixedHeaderBytes;
  auto add = [&](u64 bytes) -> bool {
    if (bytes > limits_.maxFileBytes - total) return false;
    total += bytes;
    return true;
  };
  if (total > limits_.maxFileBytes) return Error::TooLarge;
  if (!add(labelBytes) ||
      !add(segmentCount * kSegmentEntryBytes) ||
      !add(snapshotCount * kSnapshotEntryBytes)) {
    return Error::TooLarge;
  }
  for (const std::string& block : blocks) {
    if (!add(block.size())) return Error::TooLarge;
  }
  for (const Snapshot& snapshot : snapshots_) {
    if (!add(snapshot.payload.size())) return Error::TooLarge;
  }
  if (!add(kFooterBytes)) return Error::TooLarge;

  const u64 segmentTableOffset = kFixedHeaderBytes + labelBytes;
  const u64 snapshotTableOffset =
      segmentTableOffset + segmentCount * kSegmentEntryBytes;
  u64 dataOffset =
      snapshotTableOffset + snapshotCount * kSnapshotEntryBytes;

  std::vector<u64> segmentOffsets(segments_.size(), 0);
  for (std::size_t i = 0; i < segments_.size(); ++i) {
    segmentOffsets[i] = dataOffset;
    dataOffset += blocks[i].size();
  }
  std::vector<u64> snapshotOffsets(snapshots_.size(), 0);
  for (std::size_t i = 0; i < snapshots_.size(); ++i) {
    snapshotOffsets[i] = dataOffset;
    dataOffset += snapshots_[i].payload.size();
  }
  const u64 footerOffset = dataOffset;
  if (footerOffset + kFooterBytes != total) return Error::IoError;

  std::string file;
  file.reserve(static_cast<std::size_t>(total));
  file.append(kMagic, sizeof kMagic);
  PutU16(file, kVersion);
  PutU16(file, 0);
  PutU32(file, header_.buildId);
  PutU32(file, header_.protocolVersion);
  PutU32(file, header_.tickRate);
  PutU64(file, header_.startUnixMillis);
  PutU32(file, static_cast<u32>(segmentCount));
  PutU32(file, static_cast<u32>(snapshotCount));
  PutU32(file, static_cast<u32>(labelBytes));
  PutU32(file, 0);
  file.append(header_.buildLabel);

  for (std::size_t i = 0; i < segments_.size(); ++i) {
    PutU64(file, segments_[i].startTick);
    PutU64(file, segments_[i].endTick);
    PutU32(file, static_cast<u32>(segments_[i].records.size()));
    PutU32(file, 0);
    PutU64(file, segmentOffsets[i]);
    PutU32(file, static_cast<u32>(blocks[i].size()));
    PutU32(file, segmentCrcs[i]);
  }

  for (std::size_t i = 0; i < snapshots_.size(); ++i) {
    PutU64(file, snapshots_[i].tick);
    PutU32(file, snapshots_[i].segmentIndex);
    PutU32(file, 0);
    PutU64(file, snapshotOffsets[i]);
    PutU32(file, static_cast<u32>(snapshots_[i].payload.size()));
    PutU32(file, Crc32(std::string_view(snapshots_[i].payload)));
  }

  for (const std::string& block : blocks) file.append(block);
  for (const Snapshot& snapshot : snapshots_) file.append(snapshot.payload);

  if (file.size() != footerOffset) return Error::IoError;
  const u64 totalBytes = static_cast<u64>(file.size()) + kFooterBytes;
  const u32 fileCrc = Crc32(std::string_view(file));
  file.append(kFooterMagic.data(), kFooterMagic.size());
  PutU32(file, fileCrc);
  PutU64(file, totalBytes);

  out = std::move(file);
  finished_ = true;
  return Error::Ok;
}

bool Read(std::string_view bytes, Container& out, const Limits& limits,
          Error* error) {
  if (!kEnabled) return Fail(out, error, Error::Disabled);

  Error parseError = Error::Ok;
  ParsedHead head;
  if (!ParseHead(bytes, limits, head, parseError)) {
    return Fail(out, error, parseError);
  }

  Container container;
  container.header = head.header;
  container.segments.reserve(head.segments.size());
  container.snapshots.reserve(head.snapshots.size());

  for (const SegmentEntry& entry : head.segments) {
    const std::string_view block =
        bytes.substr(static_cast<std::size_t>(entry.dataOffset),
                     static_cast<std::size_t>(entry.dataBytes));
    if (Crc32(block) != entry.crc) {
      return Fail(out, error, Error::BadCrc);
    }

    Segment segment;
    segment.startTick = entry.startTick;
    segment.endTick = entry.endTick;
    segment.records.reserve(entry.recordCount);

    Cursor cursor(block);
    u64 previousTick = entry.startTick;
    bool first = true;
    for (u32 i = 0; i < entry.recordCount; ++i) {
      u64 tick = 0;
      u16 kind = 0;
      u8 dir = 0;
      u8 reserved = 0;
      u32 payloadBytes = 0;
      if (!cursor.U64(tick) || !cursor.U16(kind) || !cursor.U8(dir) ||
          !cursor.U8(reserved) || !cursor.U32(payloadBytes)) {
        return Fail(out, error, Error::BadRecord);
      }
      if (reserved != 0) return Fail(out, error, Error::BadRecord);
      if (payloadBytes > limits.maxPayloadBytes) {
        return Fail(out, error, Error::TooLarge);
      }
      std::string_view payload;
      if (!cursor.Bytes(payloadBytes, payload)) {
        return Fail(out, error, Error::BadRecord);
      }
      if (tick < entry.startTick || tick > entry.endTick) {
        return Fail(out, error, Error::BadRecord);
      }
      if (!first && tick < previousTick) {
        return Fail(out, error, Error::TickOrder);
      }
      previousTick = tick;
      first = false;

      Record record;
      record.tick = tick;
      record.kind = kind;
      record.dir = dir;
      record.payload.assign(payload);
      segment.records.push_back(std::move(record));
    }
    if (cursor.offset() != block.size()) {
      return Fail(out, error, Error::BadRecord);
    }
    container.segments.push_back(std::move(segment));
  }

  for (const SnapshotEntry& entry : head.snapshots) {
    const std::string_view payload =
        bytes.substr(static_cast<std::size_t>(entry.dataOffset),
                     static_cast<std::size_t>(entry.dataBytes));
    if (Crc32(payload) != entry.crc) {
      return Fail(out, error, Error::BadCrc);
    }
    Snapshot snapshot;
    snapshot.tick = entry.tick;
    snapshot.segmentIndex = entry.segmentIndex;
    snapshot.payload.assign(payload);
    container.snapshots.push_back(std::move(snapshot));
  }

  out = std::move(container);
  if (error != nullptr) *error = Error::Ok;
  return true;
}

bool ReadSummary(std::string_view bytes, Summary& out, const Limits& limits,
                 Error* error) {
  if (!kEnabled) return FailSummary(out, error, Error::Disabled);

  Error parseError = Error::Ok;
  ParsedHead head;
  if (!ParseHead(bytes, limits, head, parseError)) {
    return FailSummary(out, error, parseError);
  }

  Summary summary;
  summary.header = head.header;
  summary.segmentCount = static_cast<u32>(head.segments.size());
  summary.snapshotCount = static_cast<u32>(head.snapshots.size());
  summary.totalBytes = bytes.size();
  if (!head.segments.empty()) {
    summary.firstTick = head.segments.front().startTick;
    summary.lastTick = head.segments.back().endTick;
  }
  for (const SegmentEntry& entry : head.segments) {
    summary.recordCount += entry.recordCount;
  }

  out = std::move(summary);
  if (error != nullptr) *error = Error::Ok;
  return true;
}

const Snapshot* FindSnapshotAtOrBefore(const Container& container, u64 tick) {
  const auto it = std::upper_bound(
      container.snapshots.begin(), container.snapshots.end(), tick,
      [](u64 value, const Snapshot& snapshot) { return value < snapshot.tick; });
  if (it == container.snapshots.begin()) return nullptr;
  return &*(it - 1);
}

}  // namespace Berry::Crpl2
