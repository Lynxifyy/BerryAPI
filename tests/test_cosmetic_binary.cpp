// Host tests for the `.caramelcos` (`CMCS`) binary path: the bounds-checked
// decoder, the built-in cape slab, the material policy and the C ABI entry.
#include "berry/cosmetic_assets.h"
#include "berry/cosmetic_c.h"
#include "berry/cosmetic_device.h"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

using namespace Berry;

static int g_fail = 0;
#define CHECK(cond) do { if (!(cond)) { \
  printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); ++g_fail; } } while (0)

static bool Near(f32 a, f32 b, f32 eps = 1e-4f) {
  return std::fabs(a - b) <= eps;
}

namespace {

struct Writer {
  std::vector<u8> b;
  void U8(u8 v) { b.push_back(v); }
  void U16(u16 v) { b.push_back((u8)(v & 0xff)); b.push_back((u8)(v >> 8)); }
  void I16(i16 v) { U16((u16)v); }
  void U32(u32 v) {
    for (int i = 0; i < 4; ++i) b.push_back((u8)((v >> (8 * i)) & 0xff));
  }
  void F32(f32 v) {
    u32 bits = 0;
    std::memcpy(&bits, &v, sizeof(bits));
    U32(bits);
  }
  void Bytes(const void* p, size_t n) {
    const u8* q = (const u8*)p;
    b.insert(b.end(), q, q + n);
  }
};

// Header offsets, so a test can corrupt one field without knowing the layout.
constexpr size_t kOffVersion = 4;
constexpr size_t kOffSlot = 6;
constexpr size_t kOffVertexCount = 16;
constexpr size_t kOffIndexCount = 20;
constexpr size_t kOffTextureLength = 28;

void PutU16(std::vector<u8>* b, size_t off, u16 v) {
  (*b)[off] = (u8)(v & 0xff);
  (*b)[off + 1] = (u8)(v >> 8);
}
void PutU32(std::vector<u8>* b, size_t off, u32 v) {
  for (int i = 0; i < 4; ++i) (*b)[off + i] = (u8)((v >> (8 * i)) & 0xff);
}

/// A minimal valid `CMCS`: one triangle, one bone, one material and a 2x2 raw
/// texture.
std::vector<u8> BuildTriangle(u8 slot = 1, u8 textureFormat = 1,
                              u32 texW = 2, u32 texH = 2,
                              bool withTexture = true) {
  Writer w;
  w.Bytes("CMCS", 4);
  w.U16(1);                 // version
  w.U8(slot);
  w.U8(0);                  // header flags
  w.U16(1);                 // bones
  w.U16(1);                 // materials
  w.U16(0);                 // clips
  w.U8(textureFormat);
  w.U8(0);                  // reserved
  w.U32(3);                 // vertices
  w.U32(3);                 // indices
  w.U16((u16)texW);
  w.U16((u16)texH);
  const std::vector<u8> tex = withTexture ? std::vector<u8>(16, 0x7f)
                                          : std::vector<u8>();
  w.U32((u32)tex.size());
  // One bone: name hash, root parent (-1), zero pivot/rest.
  w.U32(0x39c67f87u);       // FNV-1a("cape_panel")
  w.I16(-1);
  for (int i = 0; i < 3; ++i) w.F32(0);
  for (int i = 0; i < 3; ++i) w.F32(0);
  // Three vertices.
  for (int i = 0; i < 3; ++i) {
    w.F32((f32)i); w.F32(0); w.F32(0);
    w.F32(0); w.F32(0); w.F32(1);
    w.F32((f32)i); w.F32(0);
    w.U16(0);   // bone
    w.U16(0);   // material
  }
  w.U32(0); w.U32(1); w.U32(2);
  // One material: gold, emissive + double-sided.
  w.U8(255); w.U8(200); w.U8(40); w.U8(255);
  w.U8(0b011); w.U8(0); w.U8(0); w.U8(0);
  w.Bytes(tex.data(), tex.size());
  return w.b;
}

// A 2x2 RGBA PNG: red, green, blue, translucent yellow.
const u8 kPng2x2[] = {
    0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a, 0x00, 0x00, 0x00, 0x0d,
    0x49, 0x48, 0x44, 0x52, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0x02,
    0x08, 0x06, 0x00, 0x00, 0x00, 0x72, 0xb6, 0x0d, 0x24, 0x00, 0x00, 0x00,
    0x14, 0x49, 0x44, 0x41, 0x54, 0x78, 0x9c, 0x63, 0xf8, 0xcf, 0xc0, 0xf0,
    0x1f, 0x0c, 0x81, 0x34, 0x10, 0x30, 0x34, 0x00, 0x00, 0x47, 0x4b, 0x08,
    0x79, 0x13, 0xf1, 0x60, 0xd0, 0x00, 0x00, 0x00, 0x00, 0x49, 0x45, 0x4e,
    0x44, 0xae, 0x42, 0x60, 0x82};

std::string TriangleMeshJson() {
  return R"({
    "format": 1,
    "name": "cape",
    "vertices": [
      {"x": 0, "y": 0, "z": 0, "nx": 0, "ny": 0, "nz": 1, "u": 0, "v": 0},
      {"x": 1, "y": 0, "z": 0, "nx": 0, "ny": 0, "nz": 1, "u": 1, "v": 0},
      {"x": 0, "y": 1, "z": 0, "nx": 0, "ny": 0, "nz": 1, "u": 0, "v": 1}
    ],
    "indices": [0, 1, 2]
  })";
}

std::string TwoByTwoTextureJson() {
  return R"({
    "format": 1,
    "name": "checker",
    "width": 2,
    "height": 2,
    "rgba": "AAECAwQFBgcICQoLDA0ODw=="
  })";
}

}  // namespace

//----------------------------------------------------------------------------
// FNV-1a
//----------------------------------------------------------------------------

static void TestNameHash() {
  // Constants computed independently (and matching the Rust `stage-core`
  // implementation), so a change on either side is caught.
  CHECK(CosmeticNameHash("body") == 0xdbaa7975u);
  CHECK(CosmeticNameHash(std::string("cape_panel")) == 0x39c67f87u);
  CHECK(CosmeticNameHash("builtin.cape.flap") == 0x80f2afe2u);
  CHECK(CosmeticNameHash("") == 0x811c9dc5u);
}

//----------------------------------------------------------------------------
// CMCS decoding
//----------------------------------------------------------------------------

static void TestBinaryHappyPath() {
  const std::vector<u8> blob = BuildTriangle();
  CHECK(CosmeticAssetLoader::IsBinaryAsset(blob.data(), blob.size()));
  CHECK(!CosmeticAssetLoader::IsBinaryAsset((const u8*)"{\"format\":1}", 11));

  MeshData m;
  TextureData t;
  std::string detail;
  CHECK(CosmeticAssetLoader::ParseBinary(blob.data(), blob.size(), &m, &t, &detail) ==
        AssetLoadError::Ok);
  CHECK(m.vertices.size() == 3);
  CHECK(m.indices.size() == 3);
  CHECK(m.triangleCount() == 1);
  CHECK(m.materialFlags == 0b011);   // emissive + double-sided, from the material
  CHECK(m.baseColor[0] == 255 && m.baseColor[1] == 200 && m.baseColor[2] == 40);
  CHECK(t.valid());
  CHECK(t.width == 2 && t.height == 2);
  CHECK(t.rgba.size() == 16);
  CHECK(t.rgba[0] == 0x7f && t.rgba[15] == 0x7f);
  CHECK(Near(m.bounds.min.x, 0.0f) && Near(m.bounds.max.x, 2.0f));

  // The same bytes parse identically twice (no hidden state).
  MeshData m2;
  TextureData t2;
  CHECK(CosmeticAssetLoader::ParseBinary(blob.data(), blob.size(), &m2, &t2) ==
        AssetLoadError::Ok);
  CHECK(m2.vertices.size() == m.vertices.size());
  CHECK(m2.indices == m.indices);
  CHECK(m2.materialFlags == m.materialFlags);
}

static void TestBinaryPngTexture() {
  std::vector<u8> blob = BuildTriangle(/*slot=*/1, /*textureFormat=*/0);
  // Replace the raw 16-byte texture with the PNG and fix the header length.
  const size_t texStart = blob.size() - 16;
  blob.resize(texStart);
  blob.insert(blob.end(), kPng2x2, kPng2x2 + sizeof(kPng2x2));
  PutU32(&blob, kOffTextureLength, (u32)sizeof(kPng2x2));
  PutU16(&blob, 24, 2);   // width
  PutU16(&blob, 26, 2);   // height

  MeshData m;
  TextureData t;
  std::string detail;
  CHECK(CosmeticAssetLoader::ParseBinary(blob.data(), blob.size(), &m, &t, &detail) ==
        AssetLoadError::Ok);
  CHECK(t.valid());
  CHECK(t.width == 2 && t.height == 2);
  CHECK(t.rgba.size() == 16);
  CHECK(t.rgba[0] == 255 && t.rgba[1] == 0 && t.rgba[2] == 0 && t.rgba[3] == 255);
  CHECK(t.rgba[4] == 0 && t.rgba[5] == 255 && t.rgba[6] == 0);
  CHECK(t.rgba[12] == 255 && t.rgba[13] == 255 && t.rgba[14] == 0 && t.rgba[15] == 128);
}

static void TestBinaryRejections() {
  MeshData m;
  TextureData t;
  std::string detail;

  {
    std::vector<u8> b = BuildTriangle();
    b[0] = 'X';
    CHECK(CosmeticAssetLoader::ParseBinary(b.data(), b.size(), &m, &t, &detail) ==
          AssetLoadError::BadBinary);
  }
  {
    std::vector<u8> b = BuildTriangle();
    PutU16(&b, kOffVersion, 2);
    CHECK(CosmeticAssetLoader::ParseBinary(b.data(), b.size(), &m, &t, &detail) ==
          AssetLoadError::BadBinary);
  }
  {
    std::vector<u8> b = BuildTriangle();
    b[kOffSlot] = 9;
    CHECK(CosmeticAssetLoader::ParseBinary(b.data(), b.size(), &m, &t, &detail) ==
          AssetLoadError::BadBinary);
  }
  {
    std::vector<u8> b = BuildTriangle();
    PutU32(&b, kOffVertexCount, 5000000u);   // over the format cap
    CHECK(CosmeticAssetLoader::ParseBinary(b.data(), b.size(), &m, &t, &detail) ==
          AssetLoadError::TooLarge);
  }
  {
    std::vector<u8> b = BuildTriangle();
    PutU32(&b, kOffVertexCount, 1000u);      // in-cap count, but larger than the buffer
    CHECK(CosmeticAssetLoader::ParseBinary(b.data(), b.size(), &m, &t, &detail) ==
          AssetLoadError::BadBinary);
  }
  {
    std::vector<u8> b = BuildTriangle();
    b.resize(20);                            // truncated header
    CHECK(CosmeticAssetLoader::ParseBinary(b.data(), b.size(), &m, &t, &detail) ==
          AssetLoadError::BadBinary);
  }
  {
    std::vector<u8> b = BuildTriangle();
    b.resize(b.size() - 4);                  // truncated body
    CHECK(CosmeticAssetLoader::ParseBinary(b.data(), b.size(), &m, &t, &detail) ==
          AssetLoadError::BadBinary);
  }
  {
    std::vector<u8> b = BuildTriangle();
    b.push_back(0);                          // trailing garbage
    CHECK(CosmeticAssetLoader::ParseBinary(b.data(), b.size(), &m, &t, &detail) ==
          AssetLoadError::BadBinary);
  }
  {
    std::vector<u8> b = BuildTriangle();
    const size_t firstVertex = 32 + 30;      // header + one bone
    PutU32(&b, firstVertex, 0x7fc00000u);    // NaN position
    CHECK(CosmeticAssetLoader::ParseBinary(b.data(), b.size(), &m, &t, &detail) ==
          AssetLoadError::BadBinary);
  }
  {
    std::vector<u8> b = BuildTriangle();
    const size_t indices = 32 + 30 + 3 * 36;
    PutU32(&b, indices, 3);                  // index == vertex count
    CHECK(CosmeticAssetLoader::ParseBinary(b.data(), b.size(), &m, &t, &detail) ==
          AssetLoadError::BadBinary);
  }
  {
    std::vector<u8> b = BuildTriangle(/*slot=*/1, /*textureFormat=*/1,
                                      /*texW=*/3, /*texH=*/3);   // 16 bytes vs 36
    CHECK(CosmeticAssetLoader::ParseBinary(b.data(), b.size(), &m, &t, &detail) ==
          AssetLoadError::BadBinary);
  }
  {
    std::vector<u8> b = BuildTriangle();
    PutU32(&b, kOffIndexCount, 4);           // not a multiple of 3
    CHECK(CosmeticAssetLoader::ParseBinary(b.data(), b.size(), &m, &t, &detail) ==
          AssetLoadError::BadBinary);
  }
}

static void TestBinaryRegisters() {
  CosmeticAssetStore::Instance().Clear();
  const std::vector<u8> blob = BuildTriangle();
  GeometryId gid = 0;
  TextureId tid = 0;
  std::string detail;
  CHECK(CosmeticAssetLoader::LoadBinaryAsset(blob.data(), blob.size(), &gid, &tid,
                                             &detail) == AssetLoadError::Ok);
  CHECK(gid != 0);
  CHECK(tid != 0);
  CHECK(CosmeticAssetStore::Instance().meshCount() == 1);
  CHECK(CosmeticAssetStore::Instance().textureCount() == 1);
  MeshData stored;
  CHECK(CosmeticAssetStore::Instance().Mesh(gid, &stored));
  CHECK(stored.vertices.size() == 3);
  CosmeticAssetStore::Instance().Clear();
}

//----------------------------------------------------------------------------
// Built-in cape
//----------------------------------------------------------------------------

static void TestBuiltinCapeMesh() {
  CosmeticAssetStore::Instance().Clear();
  const GeometryId id = CosmeticAssetStore::Instance().BuiltinGeometry(BuiltinShape::Cape);
  CHECK(id != 0);
  MeshData m;
  CHECK(CosmeticAssetStore::Instance().Mesh(id, &m));
  CHECK(m.valid());
  CHECK(m.vertices.size() == 24);
  CHECK(m.indices.size() == 36);
  CHECK(m.triangleCount() == 12);   // six faces, two triangles each
  CHECK((m.materialFlags & kMaterialDoubleSided) != 0);

  // A 10x16x1-pixel slab in blocks.
  CHECK(Near(m.bounds.max.x - m.bounds.min.x, 10.0f / 16.0f, 1e-4f));
  CHECK(Near(m.bounds.max.y - m.bounds.min.y, 1.0f, 1e-4f));
  CHECK(Near(m.bounds.max.z - m.bounds.min.z, 1.0f / 16.0f, 1e-4f));
  // The hinge is the top edge (y=0), so the slab hangs below its origin.
  CHECK(Near(m.bounds.max.y, 0.0f, 1e-4f));
  CHECK(Near(m.bounds.min.y, -1.0f, 1e-4f));

  f32 uMin = 1e9f, uMax = -1e9f, vMin = 1e9f, vMax = -1e9f;
  for (const auto& v : m.vertices) {
    CHECK(v.uv.x >= 0.0f && v.uv.x <= 1.0f);
    CHECK(v.uv.y >= 0.0f && v.uv.y <= 1.0f);
    uMin = std::fmin(uMin, v.uv.x);
    uMax = std::fmax(uMax, v.uv.x);
    vMin = std::fmin(vMin, v.uv.y);
    vMax = std::fmax(vMax, v.uv.y);
  }
  // Left edge starts at x=0; outer panel ends at x=22 (12 + 10).
  CHECK(Near(uMin, 0.0f));
  CHECK(Near(uMax, 22.0f / 64.0f, 1e-4f));
  // Top edge starts at y=0; panels end at y=17 (1 + 16).
  CHECK(Near(vMin, 0.0f));
  CHECK(Near(vMax, 17.0f / 32.0f, 1e-4f));
  CosmeticAssetStore::Instance().Clear();
}

//----------------------------------------------------------------------------
// Material policy
//----------------------------------------------------------------------------

static void TestMaterialState() {
  MeshData m;
  m.materialFlags = 0b001;   // emissive only
  CosmeticMaterialState s = ResolveMaterialState(m, Vec3(0.5f, 0.5f, 0.5f));
  CHECK(!s.doubleSided);
  CHECK(!s.alphaCutout);
  CHECK(s.emissive);
  CHECK(Near(s.alphaCutoff, 0.0f));
  CHECK(s.emissiveColor.LengthSq() > 0.0f);
  CHECK(Near(s.tint.x, 0.5f));

  m.materialFlags = 0b010;   // double-sided only
  s = ResolveMaterialState(m, Vec3(1, 1, 1));
  CHECK(s.doubleSided);
  CHECK(!s.emissive);
  CHECK(Near(s.emissiveColor.LengthSq(), 0.0f));

  m.materialFlags = 0b100;   // alpha cutout
  s = ResolveMaterialState(m, Vec3(1, 1, 1));
  CHECK(s.alphaCutout);
  CHECK(Near(s.alphaCutoff, 0.5f));

  m.materialFlags = 0;
  m.baseColor[0] = 128; m.baseColor[1] = 64; m.baseColor[2] = 32; m.baseColor[3] = 255;
  s = ResolveMaterialState(m, Vec3(1, 1, 1));
  CHECK(Near(s.tint.x, 128.0f / 255.0f));
  CHECK(Near(s.tint.y, 64.0f / 255.0f));
  CHECK(Near(s.tint.z, 32.0f / 255.0f));
}

//----------------------------------------------------------------------------
// Legacy JSON path stays intact
//----------------------------------------------------------------------------

static void TestLegacyJsonStillWorks() {
  MeshData m;
  std::string detail;
  CHECK(CosmeticAssetLoader::ParseMesh(TriangleMeshJson(), &m, &detail) ==
        AssetLoadError::Ok);
  CHECK(m.vertices.size() == 3);
  CHECK(m.materialFlags == 0);   // JSON has no material block
  CHECK(m.baseColor[0] == 255);

  TextureData t;
  CHECK(CosmeticAssetLoader::ParseTexture(TwoByTwoTextureJson(), &t, &detail) ==
        AssetLoadError::Ok);
  CHECK(t.width == 2 && t.height == 2);
  CHECK(t.rgba.size() == 16);
}

//----------------------------------------------------------------------------
// C ABI
//----------------------------------------------------------------------------

static void TestCAbiLoad() {
  CosmeticAssetStore::Instance().Clear();
  const std::vector<u8> blob = BuildTriangle();
  uint64_t geo = 0, tex = 0;
  CHECK(BERRY_LoadCaramelCos(blob.data(), blob.size(), &geo, &tex) == BERRY_COSMETIC_OK);
  CHECK(geo != 0);
  CHECK(tex != 0);

  uint64_t badGeo = 7, badTex = 7;
  std::vector<u8> bad = blob;
  bad[0] = 'X';
  CHECK(BERRY_LoadCaramelCos(bad.data(), bad.size(), &badGeo, &badTex) ==
        BERRY_COSMETIC_BAD_ASSET);
  CHECK(badGeo == 0 && badTex == 0);

  uint64_t nullGeo = 9, nullTex = 9;
  CHECK(BERRY_LoadCaramelCos(nullptr, 0, &nullGeo, &nullTex) ==
        BERRY_COSMETIC_BAD_ARGUMENT);
  CHECK(nullGeo == 0 && nullTex == 0);

  // The status names cover the new code.
  CHECK(std::strcmp(BERRY_CosmeticStatusName(BERRY_COSMETIC_BAD_ASSET),
                    "bad cosmetic asset") == 0);
  CosmeticAssetStore::Instance().Clear();
}

int main() {
  TestNameHash();
  TestBinaryHappyPath();
  TestBinaryPngTexture();
  TestBinaryRejections();
  TestBinaryRegisters();
  TestBuiltinCapeMesh();
  TestMaterialState();
  TestLegacyJsonStillWorks();
  TestCAbiLoad();
  if (g_fail == 0) printf("test_cosmetic_binary: ALL OK\n");
  return g_fail;
}
