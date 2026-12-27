// Mutation fuzzing for the CRPL2 container parser (berry/crpl2.h).
//
// A replay is untrusted input, and the file checksum is not a security
// boundary: an attacker can recompute it. So the mutations here repair the
// checksum they invalidate, which is what makes the fuzzer reach the header,
// table and record parsers instead of stopping at the first CRC mismatch. The
// invariants are:
//
//   * the reader never crashes, reads out of bounds, or hangs;
//   * a file it accepts is internally consistent (ordered ticks, records inside
//     their segment, snapshots pointing at the segment that contains them);
//   * the summary reader agrees with the full reader when both accept.
//
// Run under ASan+UBSan: a single out-of-bounds read in the parser is a hard
// failure, so the corpus is the proof that the bounds checks actually bound.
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

/// xorshift64*: deterministic, so a failure reproduces from its seed.
struct Rng {
  u64 s;
  explicit Rng(u64 seed) : s(seed ? seed : 0x9e3779b97f4a7c15ull) {}
  u64 Next() {
    s ^= s >> 12;
    s ^= s << 25;
    s ^= s >> 27;
    return s * 0x2545f4914f6cdd1dull;
  }
  u32 Below(u32 n) { return n == 0 ? 0 : static_cast<u32>(Next() % n); }
};

u32 ReadU32(const std::string& bytes, std::size_t offset) {
  u32 v = 0;
  for (int i = 0; i < 4; ++i) {
    v |= static_cast<u32>(static_cast<unsigned char>(bytes[offset + i])) << (8 * i);
  }
  return v;
}

u64 ReadU64(const std::string& bytes, std::size_t offset) {
  u64 v = 0;
  for (int i = 0; i < 8; ++i) {
    v |= static_cast<u64>(static_cast<unsigned char>(bytes[offset + i])) << (8 * i);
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

void PatchFileCrc(std::string& file) {
  const std::size_t footer = file.size() - 16;
  WriteU32(file, footer + 4, Crc32ForTest(std::string_view(file.data(), footer)));
}

Header SampleHeader() {
  Header header;
  header.buildId = 77;
  header.protocolVersion = 748;
  header.tickRate = 20;
  header.startUnixMillis = 1700000000000ull;
  header.buildLabel = "fuzz";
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
  CHECK_EQ(writer.AddSegment(10, 11,
                             {Rec(10, Kind::Packet, 0, "alpha"),
                              Rec(11, Kind::Chunk, 0, "chunk-data")}),
           Error::Ok);
  CHECK_EQ(writer.AddSegment(12, 13,
                             {Rec(12, Kind::EntityMove, 0, "move"),
                              Rec(13, Kind::Event, 0, "event")}),
           Error::Ok);
  CHECK_EQ(writer.AddSnapshot(10, 0, "snapshot-zero"), Error::Ok);
  std::string file;
  CHECK_EQ(writer.Finish(file), Error::Ok);
  return file;
}

std::size_t SegmentTableOffset(const std::string& file) {
  return 44 + ReadU32(file, 36);
}

std::size_t SnapshotTableOffset(const std::string& file) {
  return SegmentTableOffset(file) + ReadU32(file, 28) * 40;
}

void Validate(const Container& container) {
  for (std::size_t i = 0; i < container.segments.size(); ++i) {
    const Segment& segment = container.segments[i];
    CHECK(segment.endTick >= segment.startTick);
    if (i > 0) CHECK(segment.startTick >= container.segments[i - 1].endTick);
    u64 previous = 0;
    bool first = true;
    for (const Record& record : segment.records) {
      CHECK(record.tick >= segment.startTick);
      CHECK(record.tick <= segment.endTick);
      if (!first) CHECK(record.tick >= previous);
      previous = record.tick;
      first = false;
      CHECK(record.payload.size() <= Limits{}.maxPayloadBytes);
    }
  }
  for (std::size_t i = 0; i < container.snapshots.size(); ++i) {
    const Snapshot& snapshot = container.snapshots[i];
    CHECK(snapshot.segmentIndex < container.segments.size());
    if (snapshot.segmentIndex < container.segments.size()) {
      const Segment& segment = container.segments[snapshot.segmentIndex];
      CHECK(snapshot.tick >= segment.startTick);
      CHECK(snapshot.tick <= segment.endTick);
    }
    if (i > 0) CHECK(snapshot.tick >= container.snapshots[i - 1].tick);
  }
}

/// Repairs a body mutation's checksums so the parser proceeds. Every mutation
/// is in the body (not the footer); `fileBytes` is left untouched.
void RepairFileCrc(std::string& file) {
  PatchFileCrc(file);
}

void MutateBody(std::string& file, Rng& rng) {
  const std::size_t footer = file.size() - 16;
  const std::size_t offset = rng.Below(static_cast<u32>(footer));
  const u8 delta = static_cast<u8>(1 + rng.Below(255));
  file[offset] = static_cast<char>(file[offset] ^ delta);
  RepairFileCrc(file);
}

void MutateSegment(std::string& file, Rng& rng) {
  const std::size_t table = SegmentTableOffset(file);
  const u64 dataOffset = ReadU64(file, table + 24);
  const u32 dataBytes = ReadU32(file, table + 32);
  if (dataBytes == 0) return;
  const std::size_t offset = static_cast<std::size_t>(dataOffset) + rng.Below(dataBytes);
  const u8 delta = static_cast<u8>(1 + rng.Below(255));
  file[offset] = static_cast<char>(file[offset] ^ delta);
  const u32 segmentCrc =
      Crc32ForTest(std::string_view(file.data() + dataOffset, dataBytes));
  WriteU32(file, table + 36, segmentCrc);
  RepairFileCrc(file);
}

void MutateSnapshot(std::string& file, Rng& rng) {
  const std::size_t table = SnapshotTableOffset(file);
  const u64 dataOffset = ReadU64(file, table + 16);
  const u32 dataBytes = ReadU32(file, table + 24);
  if (dataBytes == 0) return;
  const std::size_t offset = static_cast<std::size_t>(dataOffset) + rng.Below(dataBytes);
  const u8 delta = static_cast<u8>(1 + rng.Below(255));
  file[offset] = static_cast<char>(file[offset] ^ delta);
  const u32 snapshotCrc =
      Crc32ForTest(std::string_view(file.data() + dataOffset, dataBytes));
  WriteU32(file, table + 28, snapshotCrc);
  RepairFileCrc(file);
}

void TestMutations() {
  const std::string sample = BuildSample();
  Rng rng(0x123456789abcdefull);
  std::size_t accepted = 0;
  for (int i = 0; i < 3000; ++i) {
    std::string file = sample;
    switch (rng.Below(3)) {
      case 0: MutateBody(file, rng); break;
      case 1: MutateSegment(file, rng); break;
      default: MutateSnapshot(file, rng); break;
    }

    Container container;
    Error error = Error::Ok;
    const bool ok = Read(file, container, Limits{}, &error);
    if (!ok) {
      CHECK(error != Error::Ok);
      continue;
    }
    ++accepted;
    Validate(container);

    Summary summary;
    Error summaryError = Error::Ok;
    if (ReadSummary(file, summary, Limits{}, &summaryError)) {
      CHECK_EQ(summary.segmentCount, container.segments.size());
      CHECK_EQ(summary.snapshotCount, container.snapshots.size());
      CHECK_EQ(summary.totalBytes, file.size());
    }
  }
  // A repaired file checksum must let some mutations through, otherwise the
  // fuzzer is only exercising the first guard.
  CHECK(accepted > 0);
}

void TestTruncation() {
  const std::string sample = BuildSample();
  for (std::size_t length = 0; length < sample.size(); ++length) {
    Container container;
    Error error = Error::Ok;
    CHECK(!Read(std::string_view(sample.data(), length), container, Limits{},
                &error));
    CHECK(error != Error::Ok);
  }
  std::string appended = sample;
  appended.append(8, 'x');
  Container container;
  Error error = Error::Ok;
  CHECK(!Read(appended, container, Limits{}, &error));
  CHECK(error != Error::Ok);
}

}  // namespace

int main() {
  CHECK(kEnabled);
  TestMutations();
  TestTruncation();
  if (g_fail == 0) printf("Crpl2FuzzTest: all checks passed\n");
  return g_fail == 0 ? 0 : 1;
}
