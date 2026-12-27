// Host tests for the CRPL2 packet-replay container (berry/crpl2.h).
//
// Two jobs, like the other replay-container suite: round-trip a well-formed
// file exactly (including its per-segment checksums and snapshot index), and
// prove a malformed file is refused rather than trusted. The container is
// untrusted input: it is a file another player can hand you and it feeds the
// game's packet parsers once playback exists.
#include "berry/crpl2.h"

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

using namespace Berry;
using namespace Berry::Crpl2;

static int g_fail = 0;
#define CHECK(cond) do { if (!(cond)) { \
  printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); ++g_fail; } } while (0)
#define CHECK_EQ(a, b) do { auto _a = (a); auto _b = (b); if (!(_a == _b)) { \
  printf("FAIL %s:%d: %s == %s\n", __FILE__, __LINE__, #a, #b); ++g_fail; } } while (0)

namespace {

u32 ReadU32(const std::string& bytes, std::size_t offset) {
  u32 v = 0;
  for (int i = 0; i < 4; ++i) {
    v |= static_cast<u32>(static_cast<unsigned char>(bytes[offset + i])) << (8 * i);
  }
  return v;
}

void WriteU32(std::string& bytes, std::size_t offset, u32 v) {
  for (int i = 0; i < 4; ++i) {
    bytes[offset + i] = static_cast<char>((v >> (8 * i)) & 0xFFu);
  }
}

u32 Crc32ForTest(std::string_view bytes) {
  static u32 table[256];
  static bool ready = false;
  if (!ready) {
    for (u32 i = 0; i < 256; ++i) {
      u32 c = i;
      for (int k = 0; k < 8; ++k) c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
      table[i] = c;
    }
    ready = true;
  }
  u32 crc = 0xFFFFFFFFu;
  for (const char ch : bytes) {
    crc = table[(crc ^ static_cast<u8>(static_cast<unsigned char>(ch))) & 0xFFu] ^
          (crc >> 8);
  }
  return crc ^ 0xFFFFFFFFu;
}

/// Rewrites the footer checksum after a deliberate body edit, so a test can
/// reach the segment/snapshot checks or the structural validation instead of
/// stopping at the file checksum.
void PatchFileCrc(std::string& file) {
  const std::size_t footer = file.size() - 16;
  WriteU32(file, footer + 4, Crc32ForTest(std::string_view(file.data(), footer)));
}

Header SampleHeader() {
  Header header;
  header.buildId = 4242;
  header.protocolVersion = 748;
  header.tickRate = 20;
  header.startUnixMillis = 1700000000000ull;
  header.buildLabel = "1.26.60.4";
  return header;
}

Record Rec(u64 tick, Kind kind, u8 dir, std::string payload) {
  Record record;
  record.tick = tick;
  record.kind = static_cast<u16>(kind);
  record.dir = dir;
  record.payload = std::move(payload);
  return record;
}

std::string BuildSample() {
  Writer writer(SampleHeader());

  Segment first;
  first.startTick = 100;
  first.endTick = 101;
  first.records.push_back(Rec(100, Kind::Packet, 0, "packet-a"));
  first.records.push_back(Rec(100, Kind::Chunk, 0, "chunk-a"));
  first.records.push_back(Rec(101, Kind::EntityMove, 0, "move-a"));
  CHECK_EQ(writer.AddSegment(first.startTick, first.endTick,
                             std::move(first.records)), Error::Ok);

  Segment second;
  second.startTick = 102;
  second.endTick = 103;
  second.records.push_back(Rec(102, Kind::Packet, 1, "packet-out"));
  second.records.push_back(Rec(103, Kind::Event, 0, ""));
  CHECK_EQ(writer.AddSegment(second.startTick, second.endTick,
                             std::move(second.records)), Error::Ok);

  Segment third;
  third.startTick = 200;
  third.endTick = 200;
  third.records.push_back(Rec(200, Kind::RunSeed, 0, "seed-bytes"));
  CHECK_EQ(writer.AddSegment(third.startTick, third.endTick,
                             std::move(third.records)), Error::Ok);

  CHECK_EQ(writer.AddSnapshot(100, 0, "snapshot-at-100"), Error::Ok);
  CHECK_EQ(writer.AddSnapshot(200, 2, "snapshot-at-200"), Error::Ok);

  std::string file;
  CHECK_EQ(writer.Finish(file), Error::Ok);
  return file;
}

/// The absolute offset of the first segment's data block, derived from the
/// header the test itself wrote.
std::size_t SegmentTableOffset(const std::string& file) {
  return 44 + ReadU32(file, 36);
}

std::size_t DataStart(const std::string& file) {
  const u32 segments = ReadU32(file, 28);
  const u32 snapshots = ReadU32(file, 32);
  return SegmentTableOffset(file) + segments * 40 + snapshots * 32;
}

void TestRoundTrip() {
  const std::string file = BuildSample();
  Container container;
  Error error = Error::BadMagic;
  CHECK(Read(file, container, Limits{}, &error));
  CHECK_EQ(error, Error::Ok);

  CHECK_EQ(container.header.buildId, 4242u);
  CHECK_EQ(container.header.protocolVersion, 748u);
  CHECK_EQ(container.header.tickRate, 20u);
  CHECK_EQ(container.header.startUnixMillis, 1700000000000ull);
  CHECK(container.header.buildLabel == "1.26.60.4");

  CHECK_EQ(container.segments.size(), 3u);
  CHECK_EQ(container.segments[0].startTick, 100ull);
  CHECK_EQ(container.segments[0].endTick, 101ull);
  CHECK_EQ(container.segments[0].records.size(), 3u);
  CHECK_EQ(container.segments[0].records[0].kind,
           static_cast<u16>(Kind::Packet));
  CHECK(container.segments[0].records[0].payload == "packet-a");
  CHECK_EQ(container.segments[1].records[0].dir, 1);
  CHECK(container.segments[1].records[1].payload.empty());
  CHECK_EQ(container.segments[2].records[0].kind,
           static_cast<u16>(Kind::RunSeed));

  CHECK_EQ(container.snapshots.size(), 2u);
  CHECK_EQ(container.snapshots[0].tick, 100ull);
  CHECK_EQ(container.snapshots[0].segmentIndex, 0u);
  CHECK(container.snapshots[0].payload == "snapshot-at-100");
  CHECK_EQ(container.snapshots[1].tick, 200ull);
  CHECK_EQ(container.snapshots[1].segmentIndex, 2u);

  Summary summary;
  CHECK(ReadSummary(file, summary, Limits{}, &error));
  CHECK_EQ(summary.segmentCount, 3u);
  CHECK_EQ(summary.snapshotCount, 2u);
  CHECK_EQ(summary.firstTick, 100ull);
  CHECK_EQ(summary.lastTick, 200ull);
  CHECK_EQ(summary.recordCount, 6ull);
  CHECK_EQ(summary.totalBytes, file.size());

  CHECK(FindSnapshotAtOrBefore(container, 99) == nullptr);
  const Snapshot* at100 = FindSnapshotAtOrBefore(container, 100);
  CHECK(at100 != nullptr && at100->payload == "snapshot-at-100");
  const Snapshot* at199 = FindSnapshotAtOrBefore(container, 199);
  CHECK(at199 != nullptr && at199->tick == 100);
  const Snapshot* at200 = FindSnapshotAtOrBefore(container, 200);
  CHECK(at200 != nullptr && at200->payload == "snapshot-at-200");
  const Snapshot* at999 = FindSnapshotAtOrBefore(container, 999);
  CHECK(at999 != nullptr && at999->tick == 200);
}

void TestEmpty() {
  Writer writer(SampleHeader());
  std::string file;
  CHECK_EQ(writer.Finish(file), Error::Ok);

  Container container;
  Error error = Error::Ok;
  CHECK(Read(file, container, Limits{}, &error));
  CHECK(container.segments.empty());
  CHECK(container.snapshots.empty());

  Summary summary;
  CHECK(ReadSummary(file, summary, Limits{}, &error));
  CHECK_EQ(summary.segmentCount, 0u);
  CHECK_EQ(summary.recordCount, 0ull);
  CHECK_EQ(summary.firstTick, 0ull);
  CHECK_EQ(summary.lastTick, 0ull);
}

void TestMalformed() {
  const std::string good = BuildSample();
  Container container;
  Error error = Error::Ok;

  {
    std::string file = good;
    file[0] ^= 0x5A;
    CHECK(!Read(file, container, Limits{}, &error));
    CHECK_EQ(error, Error::BadMagic);
  }
  {
    std::string file = good;
    file[4] = 3;
    file[5] = 0;
    CHECK(!Read(file, container, Limits{}, &error));
    CHECK_EQ(error, Error::BadVersion);
  }
  {
    std::string file = good;
    file.append("x");
    CHECK(!Read(file, container, Limits{}, &error));
    CHECK(error != Error::Ok);
  }
  for (std::size_t length = 0; length < good.size(); ++length) {
    Container cut;
    Error cutError = Error::Ok;
    CHECK(!Read(std::string_view(good.data(), length), cut, Limits{}, &cutError));
    CHECK(cutError != Error::Ok);
  }
  {
    std::string file = good;
    file[DataStart(file)] ^= 0x01;
    PatchFileCrc(file);
    CHECK(!Read(file, container, Limits{}, &error));
    CHECK_EQ(error, Error::BadCrc);
  }
  {
    std::string file = good;
    const std::size_t footer = file.size() - 16;
    file[footer - 1] ^= 0x01;
    PatchFileCrc(file);
    CHECK(!Read(file, container, Limits{}, &error));
    CHECK_EQ(error, Error::BadCrc);
  }
  {
    std::string file = good;
    file[SegmentTableOffset(file) + 24] ^= 0x01;
    CHECK(!Read(file, container, Limits{}, &error));
    CHECK_EQ(error, Error::BadCrc);
  }
  {
    std::string file = good;
    WriteU32(file, SegmentTableOffset(file) + 24, 0xFFFFFFFFu);
    PatchFileCrc(file);
    CHECK(!Read(file, container, Limits{}, &error));
    CHECK_EQ(error, Error::BadOffset);
  }
  {
    std::string file = good;
    WriteU32(file, 28, 0xFFFFFFFFu);
    PatchFileCrc(file);
    CHECK(!Read(file, container, Limits{}, &error));
    CHECK(error == Error::TooLarge || error == Error::BadTable);
  }
  {
    std::string file = good;
    WriteU32(file, 36, 0xFFFFFFFFu);
    PatchFileCrc(file);
    CHECK(!Read(file, container, Limits{}, &error));
    CHECK(error != Error::Ok);
  }
}

void TestWriterValidation() {
  Writer writer(SampleHeader());
  CHECK_EQ(writer.AddSegment(10, 9, {}), Error::TickOrder);
  CHECK_EQ(writer.AddSegment(10, 10, {Rec(9, Kind::Packet, 0, "x")}),
           Error::BadRecord);
  CHECK_EQ(writer.AddSegment(10, 12,
                             {Rec(11, Kind::Packet, 0, "x"),
                              Rec(10, Kind::Packet, 0, "y")}),
           Error::TickOrder);
  CHECK_EQ(writer.AddSegment(10, 11, {Rec(10, Kind::Packet, 0, "x")}),
           Error::Ok);
  CHECK_EQ(writer.AddSegment(10, 12, {}), Error::TickOrder);
  CHECK_EQ(writer.AddSegment(12, 12, {}), Error::Ok);
  CHECK_EQ(writer.AddSnapshot(10, 2, "bad-index"), Error::BadRecord);
  CHECK_EQ(writer.AddSnapshot(13, 1, "outside"), Error::BadRecord);
  CHECK_EQ(writer.AddSnapshot(10, 0, "one"), Error::Ok);
  CHECK_EQ(writer.AddSnapshot(9, 0, "before-the-span"), Error::BadRecord);

  Writer order(SampleHeader());
  CHECK_EQ(order.AddSegment(10, 12, {}), Error::Ok);
  CHECK_EQ(order.AddSnapshot(12, 0, "last"), Error::Ok);
  CHECK_EQ(order.AddSnapshot(11, 0, "backwards"), Error::TickOrder);

  std::string file;
  CHECK_EQ(writer.Finish(file), Error::Ok);
  CHECK_EQ(writer.AddSegment(13, 13, {}), Error::IoError);
  CHECK_EQ(writer.AddSnapshot(13, 1, "x"), Error::IoError);
  CHECK_EQ(writer.Finish(file), Error::IoError);

  Limits limits;
  limits.maxLabelBytes = 2;
  Header longLabel = SampleHeader();
  longLabel.buildLabel = "long";
  Writer labelWriter(longLabel, limits);
  CHECK_EQ(labelWriter.Finish(file), Error::TooLarge);

  Limits payloadLimits;
  payloadLimits.maxPayloadBytes = 2;
  Writer payloadWriter(SampleHeader(), payloadLimits);
  CHECK_EQ(payloadWriter.AddSegment(1, 1, {Rec(1, Kind::Packet, 0, "abc")}),
           Error::TooLarge);

  Limits snapshotLimits;
  snapshotLimits.maxSnapshotBytes = 2;
  Writer snapshotWriter(SampleHeader(), snapshotLimits);
  CHECK_EQ(snapshotWriter.AddSegment(1, 1, {}), Error::Ok);
  CHECK_EQ(snapshotWriter.AddSnapshot(1, 0, "abc"), Error::TooLarge);

  Limits segmentLimits;
  segmentLimits.maxSegments = 1;
  Writer segmentWriter(SampleHeader(), segmentLimits);
  CHECK_EQ(segmentWriter.AddSegment(1, 1, {}), Error::Ok);
  CHECK_EQ(segmentWriter.AddSegment(2, 2, {}), Error::TooLarge);

  Header badRate = SampleHeader();
  badRate.tickRate = 2000000;
  Writer rateWriter(badRate);
  CHECK_EQ(rateWriter.Finish(file), Error::BadHeader);
}

}  // namespace

int main() {
  CHECK(kEnabled);
  TestRoundTrip();
  TestEmpty();
  TestMalformed();
  TestWriterValidation();
  if (g_fail == 0) printf("Crpl2Test: all checks passed\n");
  return g_fail == 0 ? 0 : 1;
}
