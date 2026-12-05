# gfx asset formats

The cooked formats of the asset libraries (docs/asset-manager-design.md). Standard formats are used wherever one exists
(KTX2 textures, SPIR-V shaders, Ogg audio, meshopt streams); the formats below exist because none does, and stay minimal:
fixed-size little-endian records, 64-bit offsets, explicit versions, checksums, layouts that can be mapped and read with
unbuffered IO.

Every reader validates a file once — sizes, offsets, order, references, limits, checksums — and trusts it afterwards (no
check per access). A damaged or hostile file is refused with the problem found, never read out of bounds: the readers are
under a mutation fuzzer (`gfx_assets_fuzz_tests`).

## Asset packs (`.gfxpack`)

A pack holds cooked assets ("entries"), each split into chunks compressed independently.

```text
offset 0            header (64 bytes)
offset 64           data: each entry's chunks, contiguous, the entry's first chunk aligned (4 KiB by default),
                    entries in the order the writer was given (the streaming order)
metadata_offset     metadata (64-aligned): section table, then the sections (each 64-aligned)
file_size           end
```

### Header (64 bytes)

| Offset | Type | Field |
|---|---|---|
| 0 | char[8] | magic `GFXPACK\0` |
| 8 | u16 | major version (1): a reader refuses other majors |
| 10 | u16 | minor version (1): compatible additions |
| 12 | u32 | endianness tag `0x01020304` |
| 16 | u64 | file size |
| 24 | u64 | metadata offset |
| 32 | u64 | metadata size |
| 40 | u32 | section count |
| 44 | u32 | flags (0) |
| 48 | u64 | XXH3-64 of the metadata |
| 56 | u64 | XXH3-64 of bytes [0, 56) |

### Section table (32 bytes per section, at the start of the metadata)

| Offset | Type | Field |
|---|---|---|
| 0 | u32 | kind (`PackSection`) |
| 4 | u32 | flags (`PackSectionFlag`: `REQUIRED` = 1) |
| 8 | u64 | offset from the metadata's start |
| 16 | u64 | size in bytes |
| 24 | u64 | count of records |

A reader skips sections of kinds it does not know unless they are `REQUIRED`, which it refuses: optional sections can be
added in a minor version without breaking older readers. Each kind appears at most once.

| Kind | Name | Required | Content |
|---|---|---|---|
| 0 | `ENTRIES` | yes | entry records, sorted by GUID then variant (strictly: each key once) |
| 1 | `CHUNKS` | yes | chunk records, each entry's chunks consecutive |
| 2 | `PATHS` | no | source paths: at an entry's path offset, a u16 length then that many UTF-8 bytes (normalized) |
| 3 | `PATH_INDEX` | no | path-index records sorted by hash |
| 4 | `DEPENDENCIES` | no | dependency records, entry after entry (minor version 1) |
| 5 | `DEPENDENCY_RANGES` | no | one dependency range per entry, in the entries' order (minor version 1) |

### Entry (64 bytes)

| Offset | Type | Field |
|---|---|---|
| 0 | u64 | GUID, high 64 bits |
| 8 | u64 | GUID, low 64 bits |
| 16 | u32 | variant |
| 20 | u32 | flags (0) |
| 24 | u64 | type id (FNV-1a 64 of the asset type's name) |
| 32 | u16 | cooked format version |
| 34 | u16 | reserved (0) |
| 36 | u32 | first chunk |
| 40 | u32 | chunk count |
| 44 | u32 | path offset in `PATHS` (`0xFFFFFFFF`: none) |
| 48 | u64 | size, uncompressed (the sum of its chunks') |
| 56 | u64 | prefetch bytes (a hint for a first read; 0: all) |

### Chunk (32 bytes)

| Offset | Type | Field |
|---|---|---|
| 0 | u64 | offset of its stored bytes in the pack |
| 8 | u32 | stored bytes |
| 12 | u32 | bytes once decompressed (≤ 16 MiB) |
| 16 | u64 | XXH3-64 of the stored bytes |
| 24 | u8 | compression (`CompressionKind`: 0 none, 1 zstd, 2 LZ4) |
| 25 | u8[7] | reserved (0) |

A chunk's stored bytes lie in the data region; stored chunks need equal sizes; a compressed chunk may expand at most 255
times (a decompression bomb is refused before anything is decompressed). The writer stores a chunk uncompressed when
compression does not shrink it. Chunks default to 128 KiB uncompressed (64–256 KiB recommended: reads can be partial,
decompression parallel).

### Path index (16 bytes)

| Offset | Type | Field |
|---|---|---|
| 0 | u64 | XXH3-64 of the normalized path |
| 8 | u32 | entry |
| 12 | u32 | reserved (0) |

Each record's hash must be its entry's path's hash. Paths are normalized: UTF-8, `/` separators, no empty, `.` or `..`
segment, ASCII letters in lower case, at most 1 024 bytes; lookups normalize the query first.

### Dependencies (minor version 1)

What an entry needs, as compressed sparse rows: `DEPENDENCY_RANGES` holds one range per entry (in the entries' order), each
starting where the previous one ends; `DEPENDENCIES` holds the records. Both sections or neither; a writer adds them only when
an entry declares a dependency.

Dependency record (32 bytes):

| Offset | Type | Field |
|---|---|---|
| 0 | u64 | GUID, high 64 bits (with the low bits: not nil) |
| 8 | u64 | GUID, low 64 bits |
| 16 | u32 | variant |
| 20 | u32 | flags (`AssetDependencyFlag`: `HARD` = 1 — the entry is usable only once it is; 0 — soft: requested, not awaited) |
| 24 | u64 | reserved (0) |

Dependency range (8 bytes):

| Offset | Type | Field |
|---|---|---|
| 0 | u32 | first dependency record |
| 4 | u32 | count (≤ 64, `MAXIMUM_ASSET_DEPENDENCIES`) |

A reader refuses ranges that are not consecutive, exceed the records or the limit, records with a nil GUID or unknown flags,
and an entry depending on itself. Cycles over several entries are the cooker's to refuse; the asset manager also fails them at
run time (`DEPENDENCY_DEPTH`).

### Versioning

- A change readers of the same major version can ignore (a new optional section) bumps the minor version.
- Anything else (a record's layout, a new compression kind — older readers refuse unknown kinds) bumps the major version;
  readers refuse it and the assets are cooked again.
- Writers are deterministic: the same entries in the same order give the same bytes.

## Cooked blobs (`BlobAsset`)

Bytes of a schema the application knows (canonical JSON from `blob.json`, any bytes from `blob.binary`).

| Offset | Type | Field |
|---|---|---|
| 0 | char[4] | magic `GBLB` |
| 4 | u16 | version (1) |
| 6 | u16 | flags (0) |
| 8 | u64 | schema id: FNV-1a 64 of the schema's name (`blob_schema()`; 0: none) |
| 16 | u64 | size of the bytes that follow (the rest of the asset exactly) |
| 24 | | the bytes |

## Cooked shaders (`ShaderAsset`)

A shader compiled to SPIR-V with its interface; the application makes its graphics `ShaderModule` from the words and checks
its pipeline layout against the bindings.

| Offset | Type | Field |
|---|---|---|
| 0 | char[4] | magic `GSHD` |
| 4 | u16 | version (1) |
| 6 | u8 | stage (`ShaderAssetStage`) |
| 7 | u8 | reserved (0) |
| 8 | u32 | SPIR-V words (at least 5; the first is the SPIR-V magic `0x07230203`) |
| 12 | u32 | binding records |
| 16 | u32 | specialization-constant records |
| 20 | u32 | push-constant bytes read (from offset 0) |
| 24 | u32[3] | workgroup size (compute, task and mesh shaders; else 0) |
| 36 | u32 | entry point's length (its name is at offset 0 of the names) |
| 40 | u32 | bytes of the names |
| 44 | u32 | reserved (0) |
| 48 | u32[] | the SPIR-V words |
| | 24 B each | bindings, by set then binding: set u32 (0), binding u32 (4), kind u8 (8, `ShaderBindingKind`), reserved[3], element count u32 (12; 0: runtime-sized), name offset u32 (16), name length u32 (20) |
| | 16 B each | constants, by id: constant_id u32 (0), kind u8 (4, `ShaderConstantKind`), reserved[3], default u32 (8; a float's bits), name offset u16 (12), name length u16 (14) |
| | | the names (UTF-8, no terminators; each at most 256 bytes, all at most 64 KiB) |

The asset is exactly as long as its sections; a reader refuses anything else (counts, names out of the names, unknown kinds
or stage, a missing SPIR-V magic).

## Cooked textures (`TextureAsset`): KTX2

Textures are cooked as standard **KTX 2.0** files (Khronos), written and read by libktx 4.4.0:

- `vkFormat`: one of `TextureFormat` (Vulkan format numbers: 8-, 16- and 32-bit uncompressed formats, BC1–BC7, ASTC 4×4);
  no Basis Universal (`vkFormat` 0) and no KTX1 (refused by its identifier).
- Levels, array layers, cube faces (`faceCount` 6) or depth slices (`pixelDepth` > 1: a volume, without layers), as the
  specification lays them out; the runtime holds them level after level, each level its layers, each layer its faces, each
  face its slices, rows top to bottom, tightly packed.
- Supercompression: zstd at `TEXTURE_SUPERCOMPRESSION_LEVEL` (10) by default, none, or zlib (read only).
- `KTXwriter`: `gfx asset cooker / libktx v4.4.0`. The bytes depend only on the texture and the level (no time stamps).

The reader checks, before libktx parses anything, that every range of the header (data format descriptor, key/value data,
supercompression global data) and of the level index lies within the file after the level index, the levels in the
specification's order (smallest first, each after the one before); then that each level's uncompressed size is its shape's
(and its stored size too, uncompressed). It refuses textures larger than `MAXIMUM_TEXTURE_DIMENSION` (65 536) a side,
`MAXIMUM_TEXTURE_LAYERS` (2 048) layers or `MAXIMUM_TEXTURE_BYTES` (4 GiB), more levels than the size allows, cubes that are
not square, and 2 to 5 faces.

## Cooked meshes (`MeshAsset`)

A mesh is a 64-byte header, its submeshes, then two meshoptimizer streams (meshoptimizer 1.1: its vertex codec over the
interleaved vertices, its index codec over 32-bit indices). Little-endian:

| Offset | Type | Field |
|---|---|---|
| 0 | char[4] | magic `GMSH` |
| 4 | u16 | version (1) |
| 6 | u16 | attributes (`MeshAttribute` bits: what a vertex holds) |
| 8 | u32 | vertices (at most `MAXIMUM_MESH_VERTICES`, 2²⁶) |
| 12 | u32 | indices (a multiple of 3; at most `MAXIMUM_MESH_INDICES`, 2²⁸) |
| 16 | u8 | bytes per index on the GPU (2 or 4; 2 only with at most 65 536 vertices) |
| 17 | u8[3] | reserved (0) |
| 20 | u32 | vertex stride (the attributes' sizes summed) |
| 24 | u32 | submeshes |
| 28 | u32 | material slots (one more than the largest submesh's slot) |
| 32 | f32 × 3 | bounds: minimum position |
| 44 | f32 × 3 | bounds: maximum position |
| 56 | u32 | bytes of the encoded vertices |
| 60 | u32 | bytes of the encoded indices |
| 64 | 16 × submeshes | first index u32, index count u32 (a multiple of 3), material slot u32, reserved u32 — in index order, contiguous, covering every index |

A vertex holds its attributes in bit order, each at the offset the smaller bits leave:

| Attribute | Bytes | Encoding |
|---|---|---|
| `POSITION` (always) | 12 | float32 × 3 |
| `NORMAL` | 4 | octahedral, snorm16 × 2 |
| `TANGENT` | 8 | octahedral snorm16 × 2, then the bitangent's sign (±32 767) and 0 as snorm16 |
| `UV0`, `UV1` | 4 each | float16 × 2 |
| `COLOR` | 4 | unorm8 × 4, linear RGBA |
| `SKIN` | 12 | joints uint16 × 4, then weights unorm8 × 4 summing to 255 |

The reader checks the header and the sizes it names before decoding anything (meshoptimizer asserts its preconditions —
a stride a multiple of 4 up to 256, an index count a multiple of 3 —: a damaged mesh never reaches them), then the decoded
mesh whole: every index below the vertex count, the submeshes contiguous, the positions finite and within the bounds.
**The index codec may rotate a triangle's corners** (its winding kept, its provoking vertex not): decoded, the triangles are
the cooked ones, their first corners may differ. The asset's dependencies are its material slots, in order (a mesh decoded
alone has none). On the GPU: a vertex buffer and an index buffer (both also storage buffers), copied in parts no larger than
the frame's staging.

## Cooked materials (`MaterialAsset`)

A material is 128 bytes, little-endian; its dependencies are its textures (`TextureAsset`), each named once:

| Offset | Type | Field |
|---|---|---|
| 0 | char[4] | magic `GMAT` |
| 4 | u16 | version (1) |
| 6 | u16 | flags (`MaterialFlag`: `DOUBLE_SIDED` 1, `UNLIT` 2) |
| 8 | u8 | alpha mode (`MaterialAlphaMode`: `SOLID` 0, `MASK` 1, `BLEND` 2) |
| 9 | u8[3] | reserved (0) |
| 12 | f32 × 4 | base color factor (linear RGBA) |
| 28 | f32 × 3 | emissive factor (linear RGB) |
| 40 | f32 | emissive strength (KHR_materials_emissive_strength) |
| 44 | f32 × 6 | metallic, roughness, normal scale, occlusion strength, alpha cutoff |
| 64 | 8 × 5 | texture slots by `MaterialTexture` (base color, metallic-roughness, normal, occlusion, emissive): the dependency holding it u32 (`NO_MATERIAL_TEXTURE` 0xFFFFFFFF: none), the texture coordinates it reads u32 (0 or 1) |
| 104 | | reserved (0) to 128 |

Every factor must be finite; a slot must name an existing dependency.

## Cooked scenes

A scene source (glTF 2.0: `.gltf`, `.glb`) cooks into several assets, all from its one sidecar:

- **Its parts**, each under a GUID derived from the sidecar's: `derive_asset_guid(guid, key)` = the XXH3-128 of
  `"<guid>|<key>"` with the version bits set to 8 (RFC 9562's custom version) and the variant bits to RFC 4122's. Keys:
  `texture/<image>/<COLOR|NORMAL|DATA>` (an image once per use: color textures sRGB, normal maps BC5, the rest linear),
  `material/<index>`, `material/default` (for primitives without one), `mesh/<index>` (its primitives as submeshes). A
  part's path in the pack is `<source path>/<key>`; its dependencies are written with it (a mesh's materials, a material's
  textures; all hard).
- **Its contents**, under the sidecar's GUID: a `BlobAsset` of schema `blob_schema("gfx.scene.contents")`, canonical JSON
  `{"assets": [{"guid": "...", "key": "...", "name": "...", "type": "MeshAsset"}, ...]}` in cooking order. It has no
  dependencies: loading it loads no part.

Meshes are cooked from the primitives' triangles: attributes are the union of the primitives' (missing ones defaulted: normal +Z, tangent +X, UVs 0, color white, no joints), vertices
deduplicated (`meshopt_generateVertexRemap` over the quantized vertices), each submesh's triangles reordered for the vertex
cache and overdraw, vertices for fetch order; 16-bit indices when the vertices allow.

## Cooked sounds (`AudioAsset`)

A sound is a 48-byte header, then its data. Little-endian:

| Offset | Type | Field |
|---|---|---|
| 0 | char[4] | magic `GAUD` |
| 4 | u16 | version (1) |
| 6 | u8 | codec (`AudioCodec`: `PCM16` 0, `OPUS` 1, `VORBIS` 2) |
| 7 | u8 | channels (1 to 8, interleaved; above 2 in Vorbis order) |
| 8 | u32 | sample rate (8 to 192 kHz; 48 000 for Opus) |
| 12 | u32 | reserved (0) |
| 16 | u64 | frames (samples per channel) |
| 24 | u64 | loop start (its first frame) |
| 32 | u64 | loop end (one past its last frame; no loop region when not past the start) |
| 40 | u64 | bytes of data (the rest of the asset) |
| 48 | | the data: PCM16 — frames × channels signed 16-bit samples (x / 32768); OPUS or VORBIS — a whole Ogg stream of one link |

The reader checks the header and, for Ogg streams, opens the stream (opusfile, stb_vorbis) and checks its channels, rate and
length against the header. Opus streams the cooker writes follow RFC 7845: OpusHead alone on the first page (version 1,
pre-skip = the encoder's lookahead, the source's rate, mapping family 0 for one or two channels, 1 — surround streams in
Vorbis order — above), OpusTags (libopus' version as the vendor, the source's comments) on the next, then 20 ms packets; the
last page's granule position trims the padding, so the stream decodes to exactly `frames` frames. The Ogg serial number is
fixed and the encoder runs without run-time CPU dispatch: the same input gives the same bytes on any x86-64 machine. Packs
store Opus and Vorbis sounds as they are, PCM16 sounds with zstd.

## Cooked physics data (`PhysicsAsset`)

The geometry of a collision shape or a soft-body volume, plain values the asset runtime reads without the physics library
(gfx::assets_physics builds the physics library's shapes from them at load). Little-endian. A 16-byte header:

| Offset | Type | Field |
|---|---|---|
| 0 | char[4] | magic `GPHY` |
| 4 | u16 | version (1) |
| 6 | u16 | reserved (0) |
| 8 | u32 | nodes (every shape, compound children included) |
| 12 | u32 | reserved (0) |

then the root node. A node (48 bytes, then its arrays):

| Offset | Type | Field |
|---|---|---|
| 0 | u8 | kind (`PhysicsShapeKind`: `SPHERE` 0, `CAPSULE` 1, `CYLINDER` 2, `CONE` 3, `BOX` 4, `CONVEX_HULL` 5, `TRIANGLE_MESH` 6, `HEIGHT_FIELD` 7, `COMPOUND` 8, `TETRAHEDRAL_MESH` 9; the first nine follow gfx::physics::ShapeKind) |
| 1 | u8 | flags (bit 0: a two-sided triangle mesh) |
| 2 | u16 | reserved (0) |
| 4 | f32 × 4 | parameters: sphere radius; capsule, cylinder and cone half height then radius; box half extents then rounding; hull rounding; height field column spacing, height factor, row spacing |
| 20 | u32 × 6 | points, triangles, tetrahedra, rows, columns, children |
| 44 | u32 | reserved (0) |
| 48 | | the points (f32 × 3), the triangles (u32 × 3, counter-clockwise around the front), the tetrahedra (u32 × 4), the heights (rows × columns f32, row after row); then each child: its position (f32 × 3), its rotation (a unit quaternion x, y, z, w) and its node |

The reader checks every count against what remains before allocating, then the geometry: finite values, positive sizes, a hull
of at least four points, indices in range, a height field of at least 2 × 2 heights, compounds with children nested at most
`MAXIMUM_PHYSICS_COMPOUND_DEPTH` (8) deep, unit rotations, a tetrahedral mesh only at the root. Hulls are stored as their
points and built (quickhull) when the asset loads; meshes' and compounds' hierarchies are built then too.

## Precooked files

Files another gfx tool already writes in a runtime format are stored in packs as they are, under their runtime type:
`.gfxanim` (gfx_animation_importer; docs/animation-format.md) as `AnimationAsset` (gfx::assets_animation), `.uiatlas`
(gfx_ui_atlas_builder; docs/ui-atlas-format.md) as `UiAtlasAsset` (gfx::assets_ui). The cooker recognizes them by their magic
(and a `.gfxanim` by the size its header states); their own readers check everything, checksums included, when they load.

## Sidecars (`<source>.meta`)

Each source the cooker reads has a sidecar beside it: JSON, written by hand or once by `gfx_asset_cooker --create-meta`,
committed with the source (it moves with it, so the GUID survives renames). Fields (only `format`, `version` and `guid`
are required; enumerations by their enumerators' names; unknown fields are errors):

| Field | Value |
|---|---|
| `format` | `"gfx.asset.meta"` |
| `version` | `1` |
| `guid` | the asset's GUID, 8-4-4-4-12 hexadecimal digits (version 4 when made by the cooker) |
| `importer` | an importer to pin (`texture.directxtex`, ...); else probing chooses |
| `texture` | `color_space` (`LINEAR`, `SRGB`), `keep_channels` (boolean) |
| `cook` | textures: `encoding` (`KEEP`, `AUTOMATIC`, `BC1`, `BC3`, `BC4`, `BC5`, `BC6H`, `BC7`), `content` (`COLOR`, `NORMAL_MAP`, `DATA`), `generate_mipmaps` (boolean), `filter` (`BOX`, `LINEAR`, `CUBIC`), `quality` (`FAST`, `HIGH`), `supercompression_level` (0–22) |
| `shader` | `stage` (`VERTEX`, `FRAGMENT`, ...; else from the extension), `language` (`GLSL`, `HLSL`), `entry_point`, `definitions` (an object of macro names to values), `debug_information` (boolean) |
| `blob` | `schema` (the name whose `blob_schema()` is stored) |
| `scene` | `scale` (multiplies positions and translations; 1 by default), `collision` (`TRIANGLE_MESH` or `CONVEX_HULL`: a collision shape per mesh too, part `collision/<mesh>`); a scene's textures are cooked with `cook` (its `content` set by each image's use) |
| `physics` | `scale` (multiplies a TetGen mesh's positions; 1 by default) |
| `audio` | `downmix` (boolean: one channel), `encoding` (`AUTOMATIC`, `PCM16`, `OPUS`, `KEEP`), `bitrate` (Opus bits a second; 0: 64 000 a channel), `complexity` (0–10), `streaming_seconds` (AUTOMATIC streams sounds at least this long; 5) |
| `variants` | an array of `{"variant": n (1 and up, distinct), "source": "other file beside this one", "drop_mip_levels": k}`: variant 0 is the source itself |

## Derived-data cache entries (`<cache>/<xx>/<32 hex digits>.gddc`)

The key is the XXH3-128 of `gfx-derived-data-1|` + the source's own XXH3-128 + the length-prefixed fingerprint of the
importers of its kind (identifier, version, library and library version of each, in the order tried), the settings text of
its kind (every setting, defaults included) and the variant (number, levels dropped). The entry:

| Offset | Type | Field |
|---|---|---|
| 0 | char[4] | magic `GDDC` |
| 4 | u32 | version (1) |
| 8 | u32 | dependencies (files read while importing: includes) |
| 12 | u32 | reserved (0) |
| 16 | u64 | bytes of the cooked asset |
| 24 | u64 × 2 | XXH3-128 of the payload (high, low) |
| 40 | | the payload: each dependency (path length u32, UTF-8 path, its contents' XXH3-128 as high u64 then low u64), then the cooked bytes |

Entries are written to a temporary file in the same directory and renamed into place; a damaged entry is a miss and is
removed. A hit is used only while every dependency's contents still hash the same.
