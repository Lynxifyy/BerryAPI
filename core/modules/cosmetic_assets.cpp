// Cosmetic asset data: mesh and texture loader. See include/berry/cosmetic_assets.h.
#include "berry/cosmetic_assets.h"
#include "berry/inflate.h"
#include "berry/logger.h"
#include "../script/json_min.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <set>

namespace Berry {

using detail::json::Parse;
using detail::json::Value;

//----------------------------------------------------------------------------
// Error names
//----------------------------------------------------------------------------

const char* AssetLoadErrorName(AssetLoadError e) {
  switch (e) {
    case AssetLoadError::Ok: return "ok";
    case AssetLoadError::Unreadable: return "asset unreadable";
    case AssetLoadError::BadJson: return "invalid JSON";
    case AssetLoadError::BadFormat: return "unsupported asset format";
    case AssetLoadError::MissingName: return "asset has no name";
    case AssetLoadError::BadMesh: return "invalid mesh";
    case AssetLoadError::BadTexture: return "invalid texture";
    case AssetLoadError::BadBinary: return "invalid .caramelcos binary";
    case AssetLoadError::TooLarge: return "asset too large";
    case AssetLoadError::StoreFull: return "asset store full";
  }
  return "unknown";
}

u32 CosmeticNameHash(const char* name, size_t length) {
  u32 h = 0x811c9dc5u;
  if (!name) return h;
  for (size_t i = 0; i < length; ++i) {
    h ^= (u32)(u8)name[i];
    h *= 0x01000193u;
  }
  return h;
}

u32 CosmeticNameHash(const std::string& name) {
  return CosmeticNameHash(name.data(), name.size());
}

namespace {

//----------------------------------------------------------------------------
// Strict base64 (standard alphabet, '=' padding). Fail closed: an unknown
// character, a misplaced pad, or a length that is not a multiple of four is an
// error, never a best-effort decode that would corrupt pixels.
//----------------------------------------------------------------------------
bool Base64Decode(const std::string& in, std::vector<u8>* out,
                  std::string* detail) {
  auto val = [](unsigned char c) -> int {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
  };
  if (in.size() % 4 != 0) {
    if (detail) *detail = "base64 length is not a multiple of 4";
    return false;
  }
  out->clear();
  out->reserve(in.size() / 4 * 3);
  for (size_t i = 0; i < in.size(); i += 4) {
    const int a = val((unsigned char)in[i]);
    const int b = val((unsigned char)in[i + 1]);
    const bool pad2 = in[i + 2] == '=';
    const bool pad3 = in[i + 3] == '=';
    const int c = pad2 ? 0 : val((unsigned char)in[i + 2]);
    const int d = pad3 ? 0 : val((unsigned char)in[i + 3]);
    if (a < 0 || b < 0 || c < 0 || d < 0) {
      if (detail) *detail = "base64 has an invalid character";
      return false;
    }
    // A pad may only appear in the last group, and only as described.
    if ((pad2 || pad3) && i + 4 != in.size()) {
      if (detail) *detail = "base64 pad before the final group";
      return false;
    }
    if (pad2 && pad3) {   // "==" : one byte
      if (b & 0x0f) {
        if (detail) *detail = "base64 has non-zero trailing bits";
        return false;
      }
      out->push_back((u8)((a << 2) | (b >> 4)));
    } else if (pad3) {    // "=" : two bytes
      if (c & 0x03) {
        if (detail) *detail = "base64 has non-zero trailing bits";
        return false;
      }
      out->push_back((u8)((a << 2) | (b >> 4)));
      out->push_back((u8)(((b & 0x0f) << 4) | (c >> 2)));
    } else {              // three bytes
      out->push_back((u8)((a << 2) | (b >> 4)));
      out->push_back((u8)(((b & 0x0f) << 4) | (c >> 2)));
      out->push_back((u8)(((c & 0x03) << 6) | d));
    }
  }
  return true;
}

/// Printable, non-empty, bounded text (a name that appears in a log line).
bool SafeText(const std::string& s, size_t maxLen) {
  if (s.empty() || s.size() > maxLen) return false;
  for (char ch : s) {
    const unsigned char c = (unsigned char)ch;
    if (c < 0x20 || c == 0x7f) return false;
  }
  return true;
}

bool OnlyKeys(const Value& obj, const std::set<std::string>& allowed,
              std::string* detail) {
  for (const auto& kv : obj.object) {
    if (allowed.find(kv.first) == allowed.end()) {
      if (detail) *detail = "unknown key '" + kv.first + "'";
      return false;
    }
  }
  return true;
}

bool ReadFinite(const Value& obj, const char* key, f64* out) {
  const Value* v = obj.Get(key);
  if (!v) return false;
  if (!v->IsNumber() || !std::isfinite(v->number)) return false;
  *out = v->number;
  return true;
}

bool ReadU32Field(const Value& obj, const char* key, u32* out) {
  const Value* v = obj.Get(key);
  if (!v) return false;
  if (!v->IsNumber() || !std::isfinite(v->number)) return false;
  if (v->number < 0 || v->number > 4294967295.0) return false;
  if (v->number != std::floor(v->number)) return false;
  *out = (u32)v->number;
  return true;
}

const std::set<std::string>& MeshKeys() {
  static const std::set<std::string> k = {"format", "name", "vertices", "indices"};
  return k;
}
const std::set<std::string>& VertexKeys() {
  static const std::set<std::string> k = {"x", "y", "z", "nx", "ny", "nz", "u", "v"};
  return k;
}
const std::set<std::string>& TextureKeys() {
  static const std::set<std::string> k = {"format", "name", "width", "height", "rgba"};
  return k;
}

bool EndsWith(const std::string& s, const std::string& suffix) {
  return s.size() >= suffix.size() &&
         s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
}

//----------------------------------------------------------------------------
// `.caramelcos` (`CMCS`) decoding
//----------------------------------------------------------------------------
//
// The layout is mirrored byte-for-byte by CaramelClient's `stage-core`
// (`cosmetics/cmesh_codec.rs`) and emitted by `cos-pack`. See
// `docs/COSMETIC_BINARY_FORMAT.md` for the offset table; every read below goes
// through BinReader, which marks the stream bad on the first short read, so a
// truncated blob is refused rather than reading the bytes after the buffer.

struct BinReader {
  const u8* data = nullptr;
  size_t size = 0;
  size_t pos = 0;
  bool bad = false;

  bool Need(size_t n) {
    if (bad || n > size || pos > size - n) {
      bad = true;
      return false;
    }
    return true;
  }
  const u8* Take(size_t n) {
    if (!Need(n)) return nullptr;
    const u8* p = data + pos;
    pos += n;
    return p;
  }
  u8 U8() { const u8* p = Take(1); return p ? p[0] : 0; }
  u16 U16() {
    const u8* p = Take(2);
    return p ? (u16)((u16)p[0] | ((u16)p[1] << 8)) : 0;
  }
  i16 I16() { return (i16)U16(); }
  u32 U32() {
    const u8* p = Take(4);
    if (!p) return 0;
    return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24);
  }
  bool F32(f32* out) {
    const u32 bits = U32();
    if (bad) return false;
    f32 v = 0.0f;
    std::memcpy(&v, &bits, sizeof(v));
    if (!std::isfinite(v)) {
      bad = true;
      return false;
    }
    *out = v;
    return true;
  }
  void Skip(size_t n) { Take(n); }
};

constexpr size_t kCmcsHeaderBytes = 32;
constexpr size_t kCmcsBoneBytes = 30;
constexpr size_t kCmcsVertexBytes = 36;
constexpr size_t kCmcsMaterialBytes = 8;
constexpr size_t kCmcsKeyBytes = 20;

u32 ReadBe32(const u8* p) {
  return ((u32)p[0] << 24) | ((u32)p[1] << 16) | ((u32)p[2] << 8) | (u32)p[3];
}

u8 Paeth(u8 a, u8 b, u8 c) {
  const int p = (int)a + (int)b - (int)c;
  const int pa = std::abs(p - (int)a);
  const int pb = std::abs(p - (int)b);
  const int pc = std::abs(p - (int)c);
  if (pa <= pb && pa <= pc) return a;
  if (pb <= pc) return b;
  return c;
}

/// Decodes a non-interlaced 8-bit PNG into RGBA8. Supports colour types 0
/// (grey), 2 (RGB), 4 (grey+alpha) and 6 (RGBA), which covers what Blockbench
/// exports. Palette and 16-bit images are refused rather than guessed.
bool DecodePngRgba8(const u8* png, size_t len, std::vector<u8>* out, u32* outW,
                    u32* outH, std::string* detail) {
  auto fail = [&](const char* why) {
    if (detail) *detail = why;
    return false;
  };
  static const u8 kSig[8] = {0x89, 'P', 'N', 'G', 0x0d, 0x0a, 0x1a, 0x0a};
  if (!png || len < 8 || std::memcmp(png, kSig, 8) != 0) {
    return fail("texture is not a PNG");
  }
  size_t pos = 8;
  bool haveHeader = false;
  u32 width = 0, height = 0;
  u8 bitDepth = 0, colorType = 0, compression = 0, filterMethod = 0, interlace = 0;
  std::string idat;
  while (pos + 8 <= len) {
    const u32 chunkLen = ReadBe32(png + pos);
    pos += 4;
    if (chunkLen > len || pos + 4 > len || pos + 4 + (size_t)chunkLen + 4 > len) {
      return fail("truncated PNG chunk");
    }
    const char* type = (const char*)(png + pos);
    pos += 4;
    const u8* chunk = png + pos;
    if (std::memcmp(type, "IHDR", 4) == 0) {
      if (chunkLen != 13) return fail("bad PNG header");
      width = ReadBe32(chunk);
      height = ReadBe32(chunk + 4);
      bitDepth = chunk[8];
      colorType = chunk[9];
      compression = chunk[10];
      filterMethod = chunk[11];
      interlace = chunk[12];
      haveHeader = true;
    } else if (std::memcmp(type, "IDAT", 4) == 0) {
      idat.append((const char*)chunk, chunkLen);
    } else if (std::memcmp(type, "IEND", 4) == 0) {
      pos += (size_t)chunkLen + 4;
      break;
    }
    pos += (size_t)chunkLen + 4;   // skip the chunk CRC
  }
  if (!haveHeader) return fail("PNG has no IHDR");
  if (width == 0 || height == 0) return fail("PNG has zero size");
  if (width > CosmeticAssetStore::kMaxTextureDim ||
      height > CosmeticAssetStore::kMaxTextureDim) {
    return fail("PNG dimensions over the cap");
  }
  if (bitDepth != 8 || compression != 0 || filterMethod != 0 || interlace != 0) {
    return fail("unsupported PNG (need 8-bit, non-interlaced)");
  }
  u32 channels = 0;
  switch (colorType) {
    case 0: channels = 1; break;   // grey
    case 2: channels = 3; break;   // RGB
    case 4: channels = 2; break;   // grey + alpha
    case 6: channels = 4; break;   // RGBA
    default: return fail("unsupported PNG colour type");
  }
  if (idat.empty()) return fail("PNG has no image data");
  const size_t stride = (size_t)width * channels;
  const size_t expected = (stride + 1) * height;
  std::string raw;
  if (!InflateAuto((const u8*)idat.data(), idat.size(), &raw, expected)) {
    return fail("PNG image data does not inflate");
  }
  if (raw.size() != expected) return fail("PNG image data is the wrong size");

  std::vector<u8> pixels(stride * height);
  const size_t bpp = channels;
  for (u32 y = 0; y < height; ++y) {
    const u8 filterType = (u8)raw[y * (stride + 1)];
    const u8* src = (const u8*)raw.data() + y * (stride + 1) + 1;
    u8* dst = pixels.data() + (size_t)y * stride;
    const u8* prev = y > 0 ? pixels.data() + (size_t)(y - 1) * stride : nullptr;
    for (size_t x = 0; x < stride; ++x) {
      const u8 a = x >= bpp ? dst[x - bpp] : 0;
      const u8 b = prev ? prev[x] : 0;
      const u8 c = (prev && x >= bpp) ? prev[x - bpp] : 0;
      u8 v = src[x];
      switch (filterType) {
        case 0: break;
        case 1: v = (u8)(v + a); break;
        case 2: v = (u8)(v + b); break;
        case 3: v = (u8)(v + ((int)a + (int)b) / 2); break;
        case 4: v = (u8)(v + Paeth(a, b, c)); break;
        default: return fail("bad PNG filter type");
      }
      dst[x] = v;
    }
  }

  out->resize((size_t)width * height * 4u);
  for (size_t i = 0, n = (size_t)width * height; i < n; ++i) {
    const u8* px = pixels.data() + i * channels;
    u8 r = 255, g = 255, b = 255, a = 255;
    switch (colorType) {
      case 0: r = g = b = px[0]; break;
      case 2: r = px[0]; g = px[1]; b = px[2]; break;
      case 4: r = g = b = px[0]; a = px[1]; break;
      case 6: r = px[0]; g = px[1]; b = px[2]; a = px[3]; break;
    }
    u8* o = out->data() + i * 4u;
    o[0] = r; o[1] = g; o[2] = b; o[3] = a;
  }
  *outW = width;
  *outH = height;
  if (detail) detail->clear();
  return true;
}

}  // namespace

//----------------------------------------------------------------------------
// Store
//----------------------------------------------------------------------------

CosmeticAssetStore& CosmeticAssetStore::Instance() {
  static CosmeticAssetStore instance;
  return instance;
}

GeometryId CosmeticAssetStore::AddMesh(const MeshData& m) {
  if (!m.valid()) return 0;
  if (m.vertices.size() > kMaxVertices || m.indices.size() > kMaxIndices) return 0;
  std::lock_guard<std::mutex> lk(mutex_);
  if (meshes_.size() >= kMaxMeshes) return 0;
  const GeometryId id = nextMesh_++;
  meshes_[id] = m;
  return id;
}

TextureId CosmeticAssetStore::AddTexture(const TextureData& t) {
  if (!t.valid()) return 0;
  if (t.width > kMaxTextureDim || t.height > kMaxTextureDim) return 0;
  std::lock_guard<std::mutex> lk(mutex_);
  if (textures_.size() >= kMaxTextures) return 0;
  const TextureId id = nextTexture_++;
  textures_[id] = t;
  return id;
}

bool CosmeticAssetStore::Mesh(GeometryId id, MeshData* out) const {
  if (id == 0) return false;
  std::lock_guard<std::mutex> lk(mutex_);
  auto it = meshes_.find(id);
  if (it == meshes_.end()) return false;
  if (out) *out = it->second;
  return true;
}

bool CosmeticAssetStore::Texture(TextureId id, TextureData* out) const {
  if (id == 0) return false;
  std::lock_guard<std::mutex> lk(mutex_);
  auto it = textures_.find(id);
  if (it == textures_.end()) return false;
  if (out) *out = it->second;
  return true;
}

bool CosmeticAssetStore::HasMesh(GeometryId id) const {
  if (id == 0) return false;
  std::lock_guard<std::mutex> lk(mutex_);
  return meshes_.find(id) != meshes_.end();
}

bool CosmeticAssetStore::HasTexture(TextureId id) const {
  if (id == 0) return false;
  std::lock_guard<std::mutex> lk(mutex_);
  return textures_.find(id) != textures_.end();
}

size_t CosmeticAssetStore::meshCount() const {
  std::lock_guard<std::mutex> lk(mutex_);
  return meshes_.size();
}

size_t CosmeticAssetStore::textureCount() const {
  std::lock_guard<std::mutex> lk(mutex_);
  return textures_.size();
}

void CosmeticAssetStore::Clear() {
  std::lock_guard<std::mutex> lk(mutex_);
  meshes_.clear();
  textures_.clear();
  builtinGeometry_.clear();
  builtinTextures_.clear();
}

//----------------------------------------------------------------------------
// Procedural built-in geometry
//----------------------------------------------------------------------------

namespace {

/// A flat, subdivided quad in the XY plane spanning [-w/2, w/2] x [-h/2, h/2],
/// facing +Z. `nx`/`ny` subdivide it so a trailing sway deforms smoothly.
MeshData MakePlane(f32 w, f32 h, u32 nx, u32 ny) {
  MeshData m;
  m.name = "builtin.plane";
  m.materialFlags = kMaterialDoubleSided;   // wings / billboards read both sides
  m.vertices.reserve((size_t)(nx + 1) * (ny + 1));
  for (u32 y = 0; y <= ny; ++y) {
    for (u32 x = 0; x <= nx; ++x) {
      MeshVertex v;
      const f32 u = (f32)x / (f32)nx;
      const f32 t = (f32)y / (f32)ny;
      v.position = Vec3((u - 0.5f) * w, (t - 0.5f) * h, 0);
      v.normal = Vec3(0, 0, 1);
      v.uv = Vec2(u, t);
      m.vertices.push_back(v);
    }
  }
  for (u32 y = 0; y < ny; ++y) {
    for (u32 x = 0; x < nx; ++x) {
      const u32 i = y * (nx + 1) + x;
      m.indices.push_back(i);
      m.indices.push_back(i + 1);
      m.indices.push_back(i + nx + 1);
      m.indices.push_back(i + 1);
      m.indices.push_back(i + nx + 2);
      m.indices.push_back(i + nx + 1);
    }
  }
  m.bounds = Aabb(Vec3(-w * 0.5f, -h * 0.5f, 0), Vec3(w * 0.5f, h * 0.5f, 0));
  return m;
}

/// A unit cube centred on the origin, with per-face normals and UVs.
MeshData MakeBox(f32 sx, f32 sy, f32 sz) {
  MeshData m;
  m.name = "builtin.box";
  m.materialFlags = kMaterialDoubleSided;   // keep the old unculled visibility
  const f32 hx = sx * 0.5f, hy = sy * 0.5f, hz = sz * 0.5f;
  struct Face { Vec3 n; Vec3 c[4]; };
  const Face faces[6] = {
      {Vec3(0, 0, 1), {Vec3(-hx, -hy, hz), Vec3(hx, -hy, hz), Vec3(hx, hy, hz), Vec3(-hx, hy, hz)}},
      {Vec3(0, 0, -1), {Vec3(hx, -hy, -hz), Vec3(-hx, -hy, -hz), Vec3(-hx, hy, -hz), Vec3(hx, hy, -hz)}},
      {Vec3(1, 0, 0), {Vec3(hx, -hy, hz), Vec3(hx, -hy, -hz), Vec3(hx, hy, -hz), Vec3(hx, hy, hz)}},
      {Vec3(-1, 0, 0), {Vec3(-hx, -hy, -hz), Vec3(-hx, -hy, hz), Vec3(-hx, hy, hz), Vec3(-hx, hy, -hz)}},
      {Vec3(0, 1, 0), {Vec3(-hx, hy, hz), Vec3(hx, hy, hz), Vec3(hx, hy, -hz), Vec3(-hx, hy, -hz)}},
      {Vec3(0, -1, 0), {Vec3(-hx, -hy, -hz), Vec3(hx, -hy, -hz), Vec3(hx, -hy, hz), Vec3(-hx, -hy, hz)}},
  };
  const Vec2 uv[4] = {Vec2(0, 0), Vec2(1, 0), Vec2(1, 1), Vec2(0, 1)};
  for (const Face& f : faces) {
    const u32 base = (u32)m.vertices.size();
    for (int i = 0; i < 4; ++i) {
      MeshVertex v;
      v.position = f.c[i];
      v.normal = f.n;
      v.uv = uv[i];
      m.vertices.push_back(v);
    }
    m.indices.push_back(base);
    m.indices.push_back(base + 1);
    m.indices.push_back(base + 2);
    m.indices.push_back(base);
    m.indices.push_back(base + 2);
    m.indices.push_back(base + 3);
  }
  m.bounds = Aabb(Vec3(-hx, -hy, -hz), Vec3(hx, hy, hz));
  return m;
}

// The official 64x32 cape sheet, in top-left pixel coordinates. These are the
// same rectangles as CaramelClient's CapeAtlas.java. The panel a viewer sees
// from behind is the x=12..21 one, not x=1..11: see
// docs/COSMETIC_BINARY_FORMAT.md for the unwrap reasoning.
struct CapeUvRect { u16 x, y, w, h; };
constexpr CapeUvRect kCapeOuter{12, 1, 10, 16};
constexpr CapeUvRect kCapeInner{1, 1, 10, 16};
constexpr CapeUvRect kCapeLeft{0, 1, 1, 16};
constexpr CapeUvRect kCapeRight{11, 1, 1, 16};
constexpr CapeUvRect kCapeTop{1, 0, 10, 1};
constexpr CapeUvRect kCapeBottom{11, 0, 10, 1};
constexpr f32 kCapeSheetW = 64.0f;
constexpr f32 kCapeSheetH = 32.0f;

/// A rigid `10x16x1`-pixel cape slab in block units: the top edge sits at y=0
/// (the shoulder hinge) and the hem one block below, so the bone transform is
/// the hinge. All six faces are UV-mapped from the official 64x32 unwrap, with
/// the real 1px edge strips on the sides/top/bottom, so an authored sheet wraps
/// the silhouette instead of sampling one tint. Double-sided: a slab this thin
/// is seen from both sides.
MeshData MakeCape(f32 w, f32 h, f32 t) {
  MeshData m;
  m.name = "builtin.cape";
  m.materialFlags = kMaterialDoubleSided;
  const f32 hx = w * 0.5f, hz = t * 0.5f;
  const f32 top = 0.0f, bot = -h;

  auto addFace = [&](Vec3 n, Vec3 p0, Vec3 p1, Vec3 p2, Vec3 p3, CapeUvRect rect) {
    const f32 u0 = (f32)rect.x / kCapeSheetW;
    const f32 v0 = (f32)rect.y / kCapeSheetH;
    const f32 u1 = (f32)(rect.x + rect.w) / kCapeSheetW;
    const f32 v1 = (f32)(rect.y + rect.h) / kCapeSheetH;
    const Vec3 pos[4] = {p0, p1, p2, p3};
    const Vec2 uv[4] = {Vec2(u0, v0), Vec2(u1, v0), Vec2(u1, v1), Vec2(u0, v1)};
    const u32 base = (u32)m.vertices.size();
    for (int i = 0; i < 4; ++i) {
      MeshVertex v;
      v.position = pos[i];
      v.normal = n;
      v.uv = uv[i];
      m.vertices.push_back(v);
    }
    m.indices.push_back(base);
    m.indices.push_back(base + 1);
    m.indices.push_back(base + 2);
    m.indices.push_back(base);
    m.indices.push_back(base + 2);
    m.indices.push_back(base + 3);
  };

  // Inner panel (+z, against the back): the art's top-left is world -x.
  addFace(Vec3(0, 0, 1),
          Vec3(-hx, top, hz), Vec3(hx, top, hz), Vec3(hx, bot, hz), Vec3(-hx, bot, hz),
          kCapeInner);
  // Outer panel (-z, seen from behind): mirrored across x so the art reads.
  addFace(Vec3(0, 0, -1),
          Vec3(hx, top, -hz), Vec3(-hx, top, -hz), Vec3(-hx, bot, -hz), Vec3(hx, bot, -hz),
          kCapeOuter);
  // The 1px edge strips.
  addFace(Vec3(-1, 0, 0),
          Vec3(-hx, top, hz), Vec3(-hx, top, -hz), Vec3(-hx, bot, -hz), Vec3(-hx, bot, hz),
          kCapeLeft);
  addFace(Vec3(1, 0, 0),
          Vec3(hx, top, -hz), Vec3(hx, top, hz), Vec3(hx, bot, hz), Vec3(hx, bot, -hz),
          kCapeRight);
  addFace(Vec3(0, 1, 0),
          Vec3(-hx, top, -hz), Vec3(hx, top, -hz), Vec3(hx, top, hz), Vec3(-hx, top, hz),
          kCapeTop);
  addFace(Vec3(0, -1, 0),
          Vec3(-hx, bot, hz), Vec3(hx, bot, hz), Vec3(hx, bot, -hz), Vec3(-hx, bot, -hz),
          kCapeBottom);

  m.bounds = Aabb(Vec3(-hx, bot, -hz), Vec3(hx, top, hz));
  return m;
}

}  // namespace

GeometryId CosmeticAssetStore::BuiltinGeometry(BuiltinShape shape) {
  const u32 key = (u32)shape;
  {
    std::lock_guard<std::mutex> lk(mutex_);
    auto it = builtinGeometry_.find(key);
    if (it != builtinGeometry_.end()) return it->second;
  }
  MeshData m;
  switch (shape) {
    case BuiltinShape::Plane: m = MakePlane(1.0f, 1.0f, 4, 6); break;
    case BuiltinShape::Box:   m = MakeBox(1.0f, 1.0f, 1.0f); break;
    case BuiltinShape::Quad:  m = MakePlane(1.0f, 1.0f, 1, 1); break;
    case BuiltinShape::Cape:  m = MakeCape(10.0f / 16.0f, 1.0f, 1.0f / 16.0f); break;
  }
  if (!m.valid()) return 0;
  std::lock_guard<std::mutex> lk(mutex_);
  auto it = builtinGeometry_.find(key);
  if (it != builtinGeometry_.end()) return it->second;   // raced; reuse
  if (meshes_.size() >= kMaxMeshes) return 0;
  const GeometryId id = nextMesh_++;
  meshes_[id] = std::move(m);
  builtinGeometry_[key] = id;
  return id;
}

TextureId CosmeticAssetStore::BuiltinTexture(u32 rgba) {
  {
    std::lock_guard<std::mutex> lk(mutex_);
    auto it = builtinTextures_.find(rgba);
    if (it != builtinTextures_.end()) return it->second;
  }
  TextureData t;
  t.name = "builtin.solid";
  t.width = 2;
  t.height = 2;
  const u8 r = (u8)((rgba >> 24) & 0xff);
  const u8 g = (u8)((rgba >> 16) & 0xff);
  const u8 b = (u8)((rgba >> 8) & 0xff);
  const u8 a = (u8)(rgba & 0xff);
  t.rgba = {r, g, b, a, r, g, b, a, r, g, b, a, r, g, b, a};
  if (!t.valid()) return 0;
  std::lock_guard<std::mutex> lk(mutex_);
  auto it = builtinTextures_.find(rgba);
  if (it != builtinTextures_.end()) return it->second;
  if (textures_.size() >= kMaxTextures) return 0;
  const TextureId id = nextTexture_++;
  textures_[id] = std::move(t);
  builtinTextures_[rgba] = id;
  return id;
}

//----------------------------------------------------------------------------
// Loader
//----------------------------------------------------------------------------

CosmeticAssetLoader::CosmeticAssetLoader(IScriptFileSystem* fs, std::string root)
    : fs_(fs), root_(std::move(root)) {}

AssetLoadError CosmeticAssetLoader::ParseMesh(const std::string& text,
                                              MeshData* out,
                                              std::string* detail) {
  auto fail = [&](AssetLoadError e, const std::string& why) {
    if (detail) *detail = why;
    return e;
  };
  if (!out) return fail(AssetLoadError::BadMesh, "no output");

  Value doc;
  std::string jerr;
  if (!Parse(text, &doc, &jerr)) return fail(AssetLoadError::BadJson, jerr);
  if (!doc.IsObject()) return fail(AssetLoadError::BadJson, "document is not an object");
  std::string kdetail;
  if (!OnlyKeys(doc, MeshKeys(), &kdetail)) return fail(AssetLoadError::BadJson, kdetail);

  u32 format = 0;
  if (!ReadU32Field(doc, "format", &format)) {
    return fail(AssetLoadError::BadFormat, "'format' must be an integer");
  }
  if (format != kFormatVersion) {
    return fail(AssetLoadError::BadFormat, "unsupported mesh format");
  }

  const Value* name = doc.Get("name");
  if (!name || !name->IsString() || !SafeText(name->str, 128)) {
    return fail(AssetLoadError::MissingName, "'name' must be a non-empty string");
  }

  const Value* verts = doc.Get("vertices");
  if (!verts || !verts->IsArray() || verts->array.empty()) {
    return fail(AssetLoadError::BadMesh, "'vertices' must be a non-empty array");
  }
  if (verts->array.size() > CosmeticAssetStore::kMaxVertices) {
    return fail(AssetLoadError::TooLarge, "too many vertices");
  }

  MeshData m;
  m.name = name->str;
  m.vertices.reserve(verts->array.size());
  for (const Value& v : verts->array) {
    if (!v.IsObject()) return fail(AssetLoadError::BadMesh, "each vertex must be an object");
    std::string vdetail;
    if (!OnlyKeys(v, VertexKeys(), &vdetail)) return fail(AssetLoadError::BadMesh, vdetail);
    f64 x = 0, y = 0, z = 0, nx = 0, ny = 1, nz = 0, u = 0, vv = 0;
    if (!ReadFinite(v, "x", &x) || !ReadFinite(v, "y", &y) || !ReadFinite(v, "z", &z)) {
      return fail(AssetLoadError::BadMesh, "vertex position must be three finite numbers");
    }
    const bool hasN = v.Get("nx") || v.Get("ny") || v.Get("nz");
    if (hasN && (!ReadFinite(v, "nx", &nx) || !ReadFinite(v, "ny", &ny) ||
                 !ReadFinite(v, "nz", &nz))) {
      return fail(AssetLoadError::BadMesh, "vertex normal must be three finite numbers");
    }
    const bool hasUv = v.Get("u") || v.Get("v");
    if (hasUv && (!ReadFinite(v, "u", &u) || !ReadFinite(v, "v", &vv))) {
      return fail(AssetLoadError::BadMesh, "vertex uv must be two finite numbers");
    }
    MeshVertex mv;
    mv.position = Vec3((f32)x, (f32)y, (f32)z);
    Vec3 n((f32)nx, (f32)ny, (f32)nz);
    mv.normal = n.LengthSq() > 1e-12f ? n.Normalized() : Vec3(0, 1, 0);
    mv.uv = Vec2((f32)u, (f32)vv);
    m.vertices.push_back(mv);
  }

  const Value* idx = doc.Get("indices");
  if (!idx || !idx->IsArray() || idx->array.empty()) {
    return fail(AssetLoadError::BadMesh, "'indices' must be a non-empty array");
  }
  if (idx->array.size() % 3 != 0) {
    return fail(AssetLoadError::BadMesh, "index count must be a multiple of 3");
  }
  if (idx->array.size() > CosmeticAssetStore::kMaxIndices) {
    return fail(AssetLoadError::TooLarge, "too many indices");
  }
  m.indices.reserve(idx->array.size());
  for (const Value& i : idx->array) {
    if (!i.IsNumber() || !std::isfinite(i.number) || i.number < 0 ||
        i.number != std::floor(i.number)) {
      return fail(AssetLoadError::BadMesh, "index must be a non-negative integer");
    }
    if (i.number >= (f64)m.vertices.size()) {
      return fail(AssetLoadError::BadMesh, "index out of range");
    }
    m.indices.push_back((u32)i.number);
  }

  // Local-space bounds, so the render path can cull a mesh without walking it.
  Vec3 mn = m.vertices[0].position, mx = m.vertices[0].position;
  for (const auto& v : m.vertices) {
    mn = mn.Min(v.position);
    mx = mx.Max(v.position);
  }
  m.bounds = Aabb(mn, mx);

  *out = std::move(m);
  if (detail) detail->clear();
  return AssetLoadError::Ok;
}

AssetLoadError CosmeticAssetLoader::ParseTexture(const std::string& text,
                                                 TextureData* out,
                                                 std::string* detail) {
  auto fail = [&](AssetLoadError e, const std::string& why) {
    if (detail) *detail = why;
    return e;
  };
  if (!out) return fail(AssetLoadError::BadTexture, "no output");

  Value doc;
  std::string jerr;
  if (!Parse(text, &doc, &jerr)) return fail(AssetLoadError::BadJson, jerr);
  if (!doc.IsObject()) return fail(AssetLoadError::BadJson, "document is not an object");
  std::string kdetail;
  if (!OnlyKeys(doc, TextureKeys(), &kdetail)) return fail(AssetLoadError::BadJson, kdetail);

  u32 format = 0;
  if (!ReadU32Field(doc, "format", &format)) {
    return fail(AssetLoadError::BadFormat, "'format' must be an integer");
  }
  if (format != kFormatVersion) {
    return fail(AssetLoadError::BadFormat, "unsupported texture format");
  }

  const Value* name = doc.Get("name");
  if (!name || !name->IsString() || !SafeText(name->str, 128)) {
    return fail(AssetLoadError::MissingName, "'name' must be a non-empty string");
  }

  u32 w = 0, h = 0;
  if (!ReadU32Field(doc, "width", &w) || !ReadU32Field(doc, "height", &h)) {
    return fail(AssetLoadError::BadTexture, "'width'/'height' must be integers");
  }
  if (w == 0 || h == 0) return fail(AssetLoadError::BadTexture, "zero-sized texture");
  if (w > CosmeticAssetStore::kMaxTextureDim ||
      h > CosmeticAssetStore::kMaxTextureDim) {
    return fail(AssetLoadError::TooLarge, "texture dimensions over the cap");
  }

  const Value* rgba = doc.Get("rgba");
  if (!rgba || !rgba->IsString()) {
    return fail(AssetLoadError::BadTexture, "'rgba' must be a base64 string");
  }
  std::vector<u8> pixels;
  std::string bdetail;
  if (!Base64Decode(rgba->str, &pixels, &bdetail)) {
    return fail(AssetLoadError::BadTexture, bdetail);
  }
  const size_t expected = (size_t)w * (size_t)h * 4u;
  if (pixels.size() != expected) {
    return fail(AssetLoadError::BadTexture,
                "rgba payload does not match width*height*4");
  }

  TextureData t;
  t.name = name->str;
  t.width = w;
  t.height = h;
  t.rgba = std::move(pixels);
  *out = std::move(t);
  if (detail) detail->clear();
  return AssetLoadError::Ok;
}

bool CosmeticAssetLoader::IsBinaryAsset(const u8* data, size_t size) {
  return data != nullptr && size >= 4 && data[0] == 'C' && data[1] == 'M' &&
         data[2] == 'C' && data[3] == 'S';
}

AssetLoadError CosmeticAssetLoader::ParseBinary(const u8* data, size_t size,
                                                MeshData* mesh,
                                                TextureData* texture,
                                                std::string* detail) {
  auto fail = [&](AssetLoadError e, const std::string& why) {
    if (detail) *detail = why;
    return e;
  };
  if (!data) return fail(AssetLoadError::BadBinary, "no data");
  if (!mesh) return fail(AssetLoadError::BadBinary, "no mesh output");

  BinReader r;
  r.data = data;
  r.size = size;

  const u8* magic = r.Take(4);
  if (!magic || std::memcmp(magic, "CMCS", 4) != 0) {
    return fail(AssetLoadError::BadBinary, "bad magic (want CMCS)");
  }
  const u16 version = r.U16();
  const u8 slot = r.U8();
  const u8 headerFlags = r.U8();
  const size_t boneCount = r.U16();
  const size_t materialCount = r.U16();
  const size_t clipCount = r.U16();
  const u8 textureFormat = r.U8();
  (void)r.U8();   // reserved
  const size_t vertexCount = r.U32();
  const size_t indexCount = r.U32();
  const u16 textureWidth = r.U16();
  const u16 textureHeight = r.U16();
  const size_t textureLength = r.U32();
  if (r.bad || r.pos != kCmcsHeaderBytes) {
    return fail(AssetLoadError::BadBinary, "truncated header");
  }
  if (version != kBinaryVersion) {
    return fail(AssetLoadError::BadBinary, "unsupported binary version");
  }
  if (slot > 6) return fail(AssetLoadError::BadBinary, "unknown slot");
  if (boneCount > kBinaryMaxBones || materialCount > kBinaryMaxMaterials ||
      clipCount > kBinaryMaxClips || vertexCount > kBinaryMaxVertices ||
      indexCount > kBinaryMaxIndices || textureLength > kBinaryMaxTextureBytes) {
    return fail(AssetLoadError::TooLarge, "binary counts over a cap");
  }
  if (textureFormat > 1) {
    return fail(AssetLoadError::BadBinary, "unknown texture format");
  }
  if (vertexCount == 0) return fail(AssetLoadError::BadBinary, "no vertices");
  if (indexCount == 0 || indexCount % 3 != 0) {
    return fail(AssetLoadError::BadBinary, "indices must be a non-empty multiple of 3");
  }

  // Refuse a blob whose header claims more bytes than the buffer can hold
  // before reserving anything proportional to those counts.
  const size_t fixedBytes = boneCount * kCmcsBoneBytes +
                            vertexCount * kCmcsVertexBytes +
                            indexCount * 4u + materialCount * kCmcsMaterialBytes +
                            textureLength;
  if (fixedBytes > r.size - r.pos) {
    return fail(AssetLoadError::BadBinary, "truncated (counts exceed the buffer)");
  }

  struct Bone { u32 nameHash; i16 parent; f32 pivot[3]; f32 rest[3]; };
  std::vector<Bone> bones;
  bones.reserve(boneCount);
  for (size_t i = 0; i < boneCount; ++i) {
    Bone b{};
    b.nameHash = r.U32();
    b.parent = r.I16();
    for (int k = 0; k < 3; ++k) if (!r.F32(&b.pivot[k])) break;
    for (int k = 0; k < 3; ++k) if (!r.F32(&b.rest[k])) break;
    if (r.bad) return fail(AssetLoadError::BadBinary, "truncated or non-finite bone");
    if (b.parent < -1 || (b.parent >= 0 && (size_t)b.parent >= boneCount)) {
      return fail(AssetLoadError::BadBinary, "bone parent out of range");
    }
    bones.push_back(b);
  }

  MeshData m;
  m.name = "caramelcos";
  m.vertices.reserve(vertexCount);
  for (size_t i = 0; i < vertexCount; ++i) {
    MeshVertex v;
    f32 p[3], n[3], uv[2];
    for (int k = 0; k < 3; ++k) if (!r.F32(&p[k])) break;
    for (int k = 0; k < 3; ++k) if (!r.F32(&n[k])) break;
    for (int k = 0; k < 2; ++k) if (!r.F32(&uv[k])) break;
    const u16 boneIndex = r.U16();
    const u16 materialIndex = r.U16();
    if (r.bad) return fail(AssetLoadError::BadBinary, "truncated or non-finite vertex");
    if (boneCount == 0 ? boneIndex != 0 : boneIndex >= boneCount) {
      return fail(AssetLoadError::BadBinary, "vertex bone index out of range");
    }
    if (materialCount == 0 ? materialIndex != 0 : materialIndex >= materialCount) {
      return fail(AssetLoadError::BadBinary, "vertex material index out of range");
    }
    v.position = Vec3(p[0], p[1], p[2]);
    Vec3 normal(n[0], n[1], n[2]);
    v.normal = normal.LengthSq() > 1e-12f ? normal.Normalized() : Vec3(0, 1, 0);
    v.uv = Vec2(uv[0], uv[1]);
    m.vertices.push_back(v);
  }

  m.indices.reserve(indexCount);
  for (size_t i = 0; i < indexCount; ++i) {
    const u32 index = r.U32();
    if (r.bad) return fail(AssetLoadError::BadBinary, "truncated index");
    if ((size_t)index >= vertexCount) {
      return fail(AssetLoadError::BadBinary, "triangle index out of range");
    }
    m.indices.push_back(index);
  }

  m.materialFlags = headerFlags & 0x07u;
  for (size_t i = 0; i < materialCount; ++i) {
    const u8* rgba = r.Take(4);
    const u8 flags = r.U8();
    r.Skip(3);
    if (r.bad || !rgba) return fail(AssetLoadError::BadBinary, "truncated material");
    if (i == 0) {
      m.baseColor[0] = rgba[0];
      m.baseColor[1] = rgba[1];
      m.baseColor[2] = rgba[2];
      m.baseColor[3] = rgba[3];
      m.materialFlags |= (u8)(flags & 0x07u);
    }
  }

  for (size_t i = 0; i < clipCount; ++i) {
    (void)r.U32();                       // clip name hash
    const u16 keyCount = r.U16();
    if (r.bad) return fail(AssetLoadError::BadBinary, "truncated clip");
    for (size_t k = 0; k < keyCount; ++k) {
      (void)r.U32();                     // time_ms
      const u16 boneIndex = r.U16();
      (void)r.U8();                      // kind
      r.Skip(1);                         // reserved
      f32 value[3];
      for (int j = 0; j < 3; ++j) if (!r.F32(&value[j])) break;
      if (r.bad) return fail(AssetLoadError::BadBinary, "truncated or non-finite keyframe");
      if (boneCount == 0 ? boneIndex != 0 : boneIndex >= boneCount) {
        return fail(AssetLoadError::BadBinary, "keyframe bone index out of range");
      }
    }
  }

  const u8* textureBytes = textureLength > 0 ? r.Take(textureLength) : nullptr;
  if (textureLength > 0 && !textureBytes) {
    return fail(AssetLoadError::BadBinary, "truncated texture");
  }
  if (r.bad || r.pos != size) {
    return fail(AssetLoadError::BadBinary, "trailing bytes or truncated blob");
  }

  Vec3 mn = m.vertices[0].position, mx = mn;
  for (const auto& v : m.vertices) {
    mn = mn.Min(v.position);
    mx = mx.Max(v.position);
  }
  m.bounds = Aabb(mn, mx);

  if (texture) {
    TextureData t;
    if (textureLength > 0) {
      t.name = m.name;
      if (textureFormat == 1) {   // raw RGBA8
        if (textureWidth == 0 || textureHeight == 0) {
          return fail(AssetLoadError::BadBinary, "raw texture has no dimensions");
        }
        const size_t expected = (size_t)textureWidth * (size_t)textureHeight * 4u;
        if (textureLength != expected) {
          return fail(AssetLoadError::BadBinary,
                      "raw RGBA length does not match width*height*4");
        }
        t.width = textureWidth;
        t.height = textureHeight;
        t.rgba.assign(textureBytes, textureBytes + textureLength);
      } else {                    // embedded PNG
        u32 pngW = 0, pngH = 0;
        std::string why;
        if (!DecodePngRgba8(textureBytes, textureLength, &t.rgba, &pngW, &pngH, &why)) {
          return fail(AssetLoadError::BadTexture, why);
        }
        if ((textureWidth != 0 && textureWidth != pngW) ||
            (textureHeight != 0 && textureHeight != pngH)) {
          return fail(AssetLoadError::BadBinary, "PNG size disagrees with the header");
        }
        t.width = pngW;
        t.height = pngH;
      }
      if (!t.valid()) return fail(AssetLoadError::BadTexture, "invalid embedded texture");
    }
    *texture = std::move(t);
  }

  if (!m.valid()) return fail(AssetLoadError::BadBinary, "mesh is not a triangle list");
  *mesh = std::move(m);
  if (detail) detail->clear();
  return AssetLoadError::Ok;
}

AssetLoadError CosmeticAssetLoader::LoadBinaryAsset(const u8* data, size_t size,
                                                    GeometryId* outMesh,
                                                    TextureId* outTexture,
                                                    std::string* detail) {
  if (outMesh) *outMesh = 0;
  if (outTexture) *outTexture = 0;
  MeshData m;
  TextureData t;
  const AssetLoadError err = ParseBinary(data, size, &m, &t, detail);
  if (err != AssetLoadError::Ok) return err;

  if (m.vertices.size() > CosmeticAssetStore::kMaxVertices ||
      m.indices.size() > CosmeticAssetStore::kMaxIndices) {
    if (detail) *detail = "mesh over the store's vertex/index cap";
    return AssetLoadError::TooLarge;
  }
  CosmeticAssetStore& store = CosmeticAssetStore::Instance();
  const GeometryId gid = store.AddMesh(m);
  if (gid == 0) {
    if (detail) *detail = "store full or mesh over a cap";
    return AssetLoadError::StoreFull;
  }
  TextureId tid = 0;
  if (t.valid()) {
    if (t.width > CosmeticAssetStore::kMaxTextureDim ||
        t.height > CosmeticAssetStore::kMaxTextureDim) {
      if (detail) *detail = "texture over the store's dimension cap";
      return AssetLoadError::TooLarge;
    }
    tid = store.AddTexture(t);
    if (tid == 0) {
      if (detail) *detail = "store full or texture over a cap";
      return AssetLoadError::StoreFull;
    }
  }
  if (outMesh) *outMesh = gid;
  if (outTexture) *outTexture = tid;
  return AssetLoadError::Ok;
}

AssetLoadError CosmeticAssetLoader::LoadBinaryFile(const std::string& path,
                                                   GeometryId* outMesh,
                                                   TextureId* outTexture,
                                                   std::string* detail) {
  if (outMesh) *outMesh = 0;
  if (outTexture) *outTexture = 0;
  if (!fs_) {
    if (detail) *detail = "no filesystem seam";
    return AssetLoadError::Unreadable;
  }
  std::string bytes;
  if (!fs_->ReadFile(path, &bytes)) {
    if (detail) *detail = "cannot read file";
    return AssetLoadError::Unreadable;
  }
  return LoadBinaryAsset((const u8*)bytes.data(), bytes.size(), outMesh, outTexture,
                         detail);
}

AssetLoadError CosmeticAssetLoader::LoadMeshFile(const std::string& path,
                                                 GeometryId* out,
                                                 std::string* detail) {
  if (out) *out = 0;
  if (!fs_) {
    if (detail) *detail = "no filesystem seam";
    return AssetLoadError::Unreadable;
  }
  std::string text;
  if (!fs_->ReadFile(path, &text)) {
    if (detail) *detail = "cannot read file";
    return AssetLoadError::Unreadable;
  }
  if (IsBinaryAsset((const u8*)text.data(), text.size())) {
    return LoadBinaryAsset((const u8*)text.data(), text.size(), out, nullptr, detail);
  }
  MeshData m;
  const AssetLoadError err = ParseMesh(text, &m, detail);
  if (err != AssetLoadError::Ok) return err;
  const GeometryId id = CosmeticAssetStore::Instance().AddMesh(m);
  if (id == 0) {
    if (detail) *detail = "store full or mesh over a cap";
    return AssetLoadError::StoreFull;
  }
  if (out) *out = id;
  return AssetLoadError::Ok;
}

AssetLoadError CosmeticAssetLoader::LoadTextureFile(const std::string& path,
                                                    TextureId* out,
                                                    std::string* detail) {
  if (out) *out = 0;
  if (!fs_) {
    if (detail) *detail = "no filesystem seam";
    return AssetLoadError::Unreadable;
  }
  std::string text;
  if (!fs_->ReadFile(path, &text)) {
    if (detail) *detail = "cannot read file";
    return AssetLoadError::Unreadable;
  }
  TextureData t;
  const AssetLoadError err = ParseTexture(text, &t, detail);
  if (err != AssetLoadError::Ok) return err;
  const TextureId id = CosmeticAssetStore::Instance().AddTexture(t);
  if (id == 0) {
    if (detail) *detail = "store full or texture over a cap";
    return AssetLoadError::StoreFull;
  }
  if (out) *out = id;
  return AssetLoadError::Ok;
}

CosmeticAssetLoader::LoadReport CosmeticAssetLoader::LoadDirectory(
    const std::string& root) {
  LoadReport report;
  if (!fs_) return report;
  const std::string dir = root.empty() ? root_ : root;
  if (dir.empty()) return report;

  std::vector<std::string> names = fs_->ListDir(dir);
  // Deterministic order, so a load's handle assignment is reproducible.
  std::sort(names.begin(), names.end());

  size_t tried = 0;
  for (const std::string& name : names) {
    const bool isMesh = EndsWith(name, kMeshSuffix);
    const bool isTex = EndsWith(name, kTextureSuffix);
    const bool isBinary = EndsWith(name, kBinarySuffix);
    if (!isMesh && !isTex && !isBinary) continue;
    if (tried >= kMaxFilesPerLoad) {
      report.truncated = true;
      break;
    }
    ++tried;
    const std::string path = dir + "/" + name;
    std::string detail;
    if (isBinary) {
      GeometryId meshId = 0;
      TextureId texId = 0;
      if (LoadBinaryFile(path, &meshId, &texId, &detail) == AssetLoadError::Ok) {
        ++report.meshes;
        if (texId != 0) ++report.textures;
      } else {
        ++report.failed;
        Log::Warn("CosmeticAssetLoader: %s refused: %s", path.c_str(), detail.c_str());
      }
    } else if (isMesh) {
      GeometryId id = 0;
      if (LoadMeshFile(path, &id, &detail) == AssetLoadError::Ok) {
        ++report.meshes;
      } else {
        ++report.failed;
        Log::Warn("CosmeticAssetLoader: %s refused: %s", path.c_str(), detail.c_str());
      }
    } else {
      TextureId id = 0;
      if (LoadTextureFile(path, &id, &detail) == AssetLoadError::Ok) {
        ++report.textures;
      } else {
        ++report.failed;
        Log::Warn("CosmeticAssetLoader: %s refused: %s", path.c_str(), detail.c_str());
      }
    }
  }
  return report;
}

}  // namespace Berry
