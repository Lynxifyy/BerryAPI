# `.caramelcos` (`CMCS`) binary format

`CMCS` is the one-file cosmetic format BerryAPI owns: a bone tree, a
pre-triangulated mesh, materials, optional keyframe clips and an embedded
texture, all in a single little-endian blob. The launcher's `cos-pack` compiles a
Blockbench `.geo.json` + a PNG into it, the launcher's Rust `stage-core` decodes
it for the character stage, and BerryAPI decodes the exact same bytes here so a
cosmetic looks the same in game and in the launcher.

The Rust decoder (`stage-core/src/cosmetics/cmesh_codec.rs`) and the C++ decoder
(`core/modules/cosmetic_assets.cpp`) are byte-compatible. If you change one,
change the other and bump `version`.

## Byte layout

All integers are little-endian. `f32` is IEEE-754 binary32.

### Header (32 bytes, fixed)

| offset | size | field | notes |
| ---: | ---: | --- | --- |
| 0 | 4 | magic | ASCII `CMCS` |
| 4 | 2 | `version` | must be `1` |
| 6 | 1 | `slot` | `0` cape, `1` hat, `2` face, `3` wings, `4` back, `5` pet, `6` aura |
| 7 | 1 | `flags` | bit0 emissive, bit1 double-sided, bit2 translucent/alpha-cutout |
| 8 | 2 | `bone_count` | ≤ 256 |
| 10 | 2 | `material_count` | ≤ 64 |
| 12 | 2 | `clip_count` | ≤ 256 |
| 14 | 1 | `texture_format` | `0` PNG, `1` raw RGBA8 |
| 15 | 1 | reserved | must be written `0`; ignored on read |
| 16 | 4 | `vertex_count` | ≤ 1,000,000 and > 0 |
| 20 | 4 | `index_count` | ≤ 3,000,000, > 0, multiple of 3 |
| 24 | 2 | `texture_width` | PNG: may be 0 (take it from the PNG) |
| 26 | 2 | `texture_height` | PNG: may be 0 (take it from the PNG) |
| 28 | 4 | `texture_len` | ≤ 64 MiB |

### Bone table (`bone_count` × 30 bytes)

| size | field |
| ---: | --- |
| 4 | `name_hash` (FNV-1a 32 of the bone name) |
| 2 | `parent` (i16; `-1` = root, otherwise `0..bone_count-1`) |
| 12 | `pivot [f32;3]` |
| 12 | `rest_rotation [f32;3]` |

### Vertex table (`vertex_count` × 36 bytes)

| size | field |
| ---: | --- |
| 12 | `position [f32;3]` |
| 12 | `normal [f32;3]` |
| 8 | `uv [f32;2]` |
| 2 | `bone` (u16, `< bone_count` when any bones exist, else 0) |
| 2 | `material` (u16, `< material_count` when any materials exist, else 0) |

### Indices (`index_count` × 4 bytes)

`u32` triangle-list indices, each `< vertex_count`.

### Materials (`material_count` × 8 bytes)

| size | field |
| ---: | --- |
| 4 | `rgba [u8;4]` base colour |
| 1 | `flags` (same bit meanings as the header flags) |
| 3 | reserved |

### Clips (`clip_count` entries)

Each clip:

| size | field |
| ---: | --- |
| 4 | `name_hash` |
| 2 | `key_count` |
| … | `key_count` × key |

Each key (20 bytes):

| size | field |
| ---: | --- |
| 4 | `time_ms` |
| 2 | `bone` |
| 1 | `kind` (`0` rotation, `1` position) |
| 1 | reserved |
| 12 | `value [f32;3]` |

### Texture (`texture_len` bytes)

* `texture_format == 1`: raw RGBA8, `texture_width * texture_height * 4` bytes
  exactly (both dimensions must be non-zero).
* `texture_format == 0`: a PNG. BerryAPI decodes non-interlaced 8-bit PNGs of
  colour type 0/2/4/6 (grey, RGB, grey+alpha, RGBA) with the tree's own
  `InflateAuto`. Palette and 16-bit images are refused. If the header declares a
  non-zero width/height it must match the PNG's.

## Validation (fail closed)

A blob is refused, and the store is left unchanged, when any of these holds:

* magic is not `CMCS`, `version != 1`, or `slot > 6`;
* a count exceeds its cap, `vertex_count == 0`, or `index_count` is zero or not
  a multiple of 3;
* the declared counts need more bytes than remain (checked before allocating);
* any `f32` is NaN or infinite (`std::isfinite`);
* a bone `parent` is not `-1` and not `< bone_count`;
* a vertex's `bone`/`material` is out of range for a non-empty table (with an
  empty table the field must be 0);
* an index, or a keyframe `bone`, is out of range;
* the texture is truncated, a raw texture's length disagrees with `w*h*4`, or a
  PNG fails to decode;
* bytes remain after the texture (trailing garbage).

`LoadBinaryAsset` additionally refuses a mesh over the store's own vertex/index
cap (`TooLarge`) so the process-global store stays bounded.

## FNV-1a name hashes

`CosmeticNameHash` is FNV-1a 32-bit (offset basis `0x811c9dc5`, prime
`0x01000193`) over the UTF-8 bytes of a bone/clip name. Exposed so a pack author
and the loader can prove they agree; known values:

| name | hash |
| --- | --- |
| `body` | `0xdbaa7975` |
| `cape_panel` | `0x39c67f87` |
| `builtin.cape.flap` | `0x80f2afe2` |

## The cape UV layout, and which panel is `FACE_OUTER`

The built-in cape mesh is a rigid `10×16×1`-pixel slab modelled in blocks:
`10/16` wide, `1` tall, `1/16` deep, with its **top edge at y = 0** (the shoulder
hinge) and the hem at `y = -1`. It is double-sided.

All six faces sample the official 64×32 cape unwrap, in **top-left pixel
coordinates** (the same convention as the launcher's `CapeAtlas.java`):

| face | rect `(x, y, w, h)` | why |
| --- | --- | --- |
| `FACE_OUTER` (-z, seen from behind) | `(12, 1, 10, 16)` | the back panel of the unwrap |
| `FACE_INNER` (+z, against the body) | `(1, 1, 10, 16)` | the inside panel |
| `EDGE_LEFT` (-x) | `(0, 1, 1, 16)` | 1px left strip |
| `EDGE_RIGHT` (+x) | `(11, 1, 1, 16)` | 1px right strip |
| `EDGE_TOP` (+y) | `(1, 0, 10, 1)` | 1px shoulder seam |
| `EDGE_BOTTOM` (-y) | `(11, 0, 10, 1)` | 1px hem |

`FACE_OUTER` is **x = 12..21**, not x = 1..11. In the vanilla unwrap the
`1×16` strip at x=0, the `10×16` panel at x=1..10, the `1×16` strip at x=11 and
the `10×16` panel at x=12..21 are, left to right, the right edge, the inside
face, the left edge and the back face. The launcher's preview and the in-game
texture therefore agree: the art a viewer sees from behind is the x=12..21
panel. Getting this backwards mirrors or swaps the artwork, so
`tests/test_cosmetic_binary.cpp` pins the rects and
`tests/test_cosmetic_assets.cpp` covers the loader.

The outer panel's UVs are mirrored across x relative to the inner panel, so the
art reads (not reversed) when the camera orbits behind the player.

## Loading it

```cpp
// Register into the process-global store; handles are never reused.
Berry::GeometryId geometry = 0;
Berry::TextureId texture = 0;
std::string detail;
Berry::AssetLoadError e = Berry::CosmeticAssetLoader::LoadBinaryAsset(
    bytes.data(), bytes.size(), &geometry, &texture, &detail);
```

`LoadMeshFile` auto-detects the `CMCS` magic before trying JSON, and
`LoadDirectory` discovers `*.caramelcos` alongside the legacy
`*.mesh.json`/`*.tex.json`. From a preloader, the C ABI entry point is:

```c
uint64_t geometry = 0, texture = 0;
int32_t status = BERRY_LoadCaramelCos(bytes, len, &geometry, &texture);
```

The legacy JSON path (`json_min.h` + `Base64Decode`) stays for packs that have
not migrated; nothing in the binary path parses JSON or base64.

## Material flags in the render backend

`MeshData::materialFlags` carries the OR of the header and first-material flags,
and `ResolveMaterialState` turns them into the state the GLES backend applies:

* **double-sided** (`0b010`): disable `GL_CULL_FACE` (wings, ribbons, the cape).
  A single-sided mesh keeps back-face culling, and the engine's cull mode is
  saved/restored around the draw.
* **alpha-cutout** (`0b100`, the format's "translucent"): the fragment shader
  discards texels below an alpha cutoff of `0.5`, and the pass keeps blending.
* **emissive** (`0b001`): an `uEmissive` tint is added to the shaded colour.

All cosmetic textures are uploaded with `GL_NEAREST` (min and mag) so pixel art
stays crisp with no bleed.
