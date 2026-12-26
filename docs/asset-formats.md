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

## Virtual textures (`VirtualTextureAsset` and its tile data)

A virtual texture is two pack entries: its **head** (type `VirtualTexture`, under the sidecar's GUID: small, loaded whole as a
`VirtualTextureAsset` and kept resident while the texture is used) and its **tile data** (type `VirtualTextureTiles`, under
`derive_asset_guid(GUID, "virtual_texture/tiles")`: stored as it is and read by ranges, tile by tile, never loaded whole). The
head names its tile data; the pack lists no dependency between them.

**Tiles.** Every level is cut into square tiles of `tile size` core texels (a power of two from 64 to 256; 128 by default)
plus `VIRTUAL_TEXTURE_BORDER` (4) texels of border on each side — 136 × 136 texels stored by default — holding the
neighbors' texels, so a tile is filtered on its own. At the texture's edges, the border (and a partial tile's core past the
edge) holds the edge texels repeated (`CLAMP`) or the opposite edge's texels (`WRAP`, a tiling texture). Levels are halved
(rounded down, at least one texel) down to the first level that fits in a single tile: the **tail**, which providers keep
resident. A level is made from the level above by a 2 × 2 box (rows and columns clamped at odd edges; sRGB layers averaged in
linear light; normal maps of three or four channels renormalized).

**Layers.** One to `MAXIMUM_VIRTUAL_TEXTURE_LAYERS` (4) layers — albedo, normal, roughness-metal-occlusion, ... — share the
tiles (one page-table entry, one read). A tile holds each layer in its own `TextureFormat` (raw GPU blocks of 1 × 1 or
4 × 4 texels: the border is whole blocks, BC tiles need no transcoding), each compressed alone with the head's compression
(zstd, LZ4) — or stored as it is when compression does not shrink it —, the layers of a tile one after the other.

**Order on disk.** Within a level, tiles are written in groups of `VIRTUAL_TEXTURE_ORDER_GROUP` × 8 along a Hilbert curve
(from the group's first tile to the last tile of its first row, so it ends beside the next group's start), group after group
along each band of 8 tile rows; the directory is indexed by level, row and column, so the order is free.

The head, little-endian. A 64-byte header:

| Offset | Type | Field |
|---|---|---|
| 0 | char[4] | magic `GVTX` |
| 4 | u16 | version (1) |
| 6 | u8 | address (`VirtualTextureAddress`: `CLAMP` 0, `WRAP` 1) |
| 7 | u8 | compression (`CompressionKind`: `NONE` 0, `ZSTD` 1, `LZ4` 2) |
| 8 | u32 | width (level 0; at most `MAXIMUM_VIRTUAL_TEXTURE_SIZE`, 262 144) |
| 12 | u32 | height (level 0) |
| 16 | u16 | tile size (core texels) |
| 18 | u16 | border (4) |
| 20 | u8 | layers (1 to 4) |
| 21 | u8 | levels (the tail last) |
| 22 | u16 | reserved (0) |
| 24 | u32 | tiles (every level's) |
| 28 | u32 | reserved (0) |
| 32 | u64 × 2 | the tile data's GUID (high, low) |
| 48 | u32 | the tile data's variant |
| 52 | u32 | reserved (0) |
| 56 | u64 | bytes of tile data |

then a 16-byte record per layer — format (u32, a `TextureFormat`), bytes of one tile of it decompressed (u32), reserved (u64,
0) —, a 16-byte record per level — width (u32), height (u32), tiles across (u16), tiles down (u16), the directory index of its
tile (0, 0) (u32) —, then the directory: for each tile (level after level, row after row, column after column), for each
layer, 16 bytes — offset in the tile data (u64), bytes stored (u32: the layer's tile bytes when stored as they are, fewer when
compressed), checksum (u32: the low 32 bits of the XXH3-64 of the stored bytes).

`VirtualTextureView::parse()` checks a head whole once: magic, version (0 is damage, a newer one is refused as such), the
address and compression, the size (at most 262 144 a side), the border, reserved fields, the layer count, the levels and
tiles against those the size and tile size make, a tile data named, the head's exact size, each layer's format and tile bytes,
and every directory entry within the tile data (a tile's layers one after the other); lookups need no checks after that.
`read_virtual_tile()` checks one tile's stored bytes (size, checksum) before decompressing them. `validate_virtual_texture()`
reads every tile and compares every seam — a tile's border against its neighbors' cores, block by block (BC blocks are encoded
alone: the same texels give the same blocks), across the edges too under `WRAP` when the level is whole tiles —, and the tail.
`export_virtual_texture()` rebuilds a layer's levels from the tiles' cores, as a `TextureAsset` written as KTX2 by
`write_texture()`.

**Cooking** (`cook_virtual_texture()`, gfx::asset_import): the sources are read in bands of whole rows
(`TiledImageSource`, `VIRTUAL_TEXTURE_SOURCE_ROWS` at a time) and each level keeps only the rows its next tile row and the
level below still need, so memory depends on the width, not the height; each tile is quantized to the source's format,
encoded to the layer's cooked format (as `cooked_texture_format()` chooses: BC7, BC5, BC4, BC6H, or kept) and compressed on
the application's jobs, each tile on its own: the same bytes on any number of threads. Packs store the tile data uncompressed
(its tiles are compressed one by one) and the head with zstd.

## Virtual-texture page tables (GPU memory, `VirtualTextureProvider`)

Not stored in files: the layout a `VirtualTextureProvider` writes into its page-table storage buffers and its pools, which
the shaders read through `gfx/assets/virtual_texture.glsl` (the include's constants are checked against the library's by a
test). The provider keeps one copy of the buffer per frame in flight; update number *n* writes copy *n* mod copies, read by
that frame. All words are 32-bit, little-endian.

| Words | Content |
|---|---|
| 0–15 | header: [0] maximum textures, [1] pools, [2] first pool record word (16), [3] first texture record word, [4] first entry word, [5] mip bias, [6] copies, the rest 0 |
| 16 – 16 + 8 × 16 − 1 | `MAXIMUM_VIRTUAL_TEXTURE_POOLS` (8) pool records of 16 words: slots across, slots down, array layers, stored tile size (core + 2 × border), core tile size, layers, atlas width, atlas height, then from word 8 (`VIRTUAL_TEXTURE_POOL_RECORD_IMAGES_WORD`) each layer's texture array as shaders reach it (`GpuSink::shader_index()`: the graphics sink's bindless sampled-image index), the rest 0 (0 for pools that do not exist) |
| then | maximum textures × 32 words of texture records (all 0 while no texture holds the index): width, height, tile size, levels, pool, address, layers, its first entry word, then from word 8 one word per level: the entry word of the level's tile (0, 0) |
| then | the entries: one word per tile per level of each texture, in the head's directory order (level, row, column), at the words its record names |

**Entries.** `VIRTUAL_PAGE_VALID` (bit 31) set when the entry maps a tile; bits 24–28 the level of the tile it maps; bits
0–23 the pool slot. An entry maps its own tile when resident, else its finest resident ancestor — for tile (x, y) of level
*l*, the tile (`virtual_tile_ancestor(x, l, m, width, tile)`, the same for y) of level *m*: x >> (m − l), clamped to the
tiles of level *m* (levels are halved rounded down, so a level's last tiles may lie past the next level's). Every entry of a
READY texture is valid: its tail is always resident.

**Slots.** Slot *s* of a pool is at array layer *s* / (across × down), row (*s* mod (across × down)) / across, column *s* mod
across: its stored tile (core plus border) occupies texels [column × stored, (column + 1) × stored) × [row × stored, (row + 1)
× stored) of that array layer of each of the pool's textures (one texture array per layer, in the pool's formats). A tile's
core texel (u, v) at its level is texel (border + u, border + v) of the slot.

**Feedback** (written by the shaders, read back by the application, given to `submit_feedback()`): two words per entry — the
texture's index (bits 0–15) and the level wanted (bits 16–23); the tile's column (bits 0–15) and row (bits 16–31) at that
level.

## Virtual-texture feedback buffers (GPU memory, `VirtualTextureFeedbackReadback`)

The storage buffer `gfx_virtual_texture_feedback()` appends to, one per frame in flight, copied whole into a host-readable
buffer after the frame's shaders: 32-bit words.

| Words | Content |
|---|---|
| 0 | entries appended this frame (an atomic counter: also those past the capacity, which are not written) |
| 1 | the capacity (entries the buffer holds; written by `record_reset()` with the count's 0) |
| 2–3 | reserved (0) |
| 4 + 2 *i*, 5 + 2 *i* | entry *i* (below the capacity): as **Feedback** above |

## The GLSL include (`gfx/assets/virtual_texture.glsl`)

Shaders add `GFX_ASSETS_SHADER_INCLUDE_DIRECTORY` to their include directories and `#include "gfx/assets/virtual_texture.glsl"`
(`GL_GOOGLE_include_directive`); it declares aliases of the graphics library's bindless bindings (set 0: binding 0 as
`texture2DArray`, 2 samplers, 3 the page table read-only and the feedback buffers) and enables `GL_EXT_nonuniform_qualifier`.

| Function | What it does |
|---|---|
| `gfx_virtual_texture_locate(table, texture, uv, level)` | The tile wanted (level clamped to the texture's levels, uv wrapped or clamped by its address mode), its entry followed to the slot of the tile it maps (its own or the finest resident ancestor, `gfx_virtual_tile_ancestor()` = `virtual_tile_ancestor()`), the position read in it |
| `gfx_virtual_texture_locate_texel(table, texture, texel, level)` | The same for an integer texel (clamped to the level; an ancestor's texel = the texel halved per level, clamped) |
| `gfx_virtual_texture_sample_tile(table, tile, layer, sampler)` | Bilinear sample of a layer at a located tile (`textureLod` of the pool's array at level 0); 0 when nothing is mapped |
| `gfx_virtual_texture_fetch(table, tile, layer, sampler)` | `texelFetch` at a located texel |
| `gfx_virtual_texture_lod(table, texture, dFdx(uv), dFdy(uv))` | log2 of the larger footprint in level 0's texels, plus the provider's mip bias (header word 5) |
| `gfx_virtual_texture_sample(table, texture, layer, sampler, uv, lod, out wanted)` | Trilinear between the levels below and above `lod` (bilinear on a whole level); `wanted` = the finer level's tile |
| `gfx_virtual_texture_feedback(buffer, tile)` | Appends the tile wanted (counted always, written below the capacity) |
| `gfx_virtual_texture_feedback_turn(pixel, frame, period)` | One pixel of each period × period square per frame, each in turn |

The sampler filters linearly with CLAMP_TO_EDGE addressing and no mip levels: filtering never leaves a slot (the border holds
what it reads past the core). No anisotropic filtering.

## Virtualized geometry (`GeometryAsset` and its page data)

A virtualized geometry is a set of meshes (one material each) stored as graphs of clusters at every level of detail, streamed
in pages. Two pack entries: its **head** (type `Geometry`, small, loaded whole as a `GeometryAsset` and kept resident while the
geometry is used: every record a traversal reads, and the root pages' bytes — a coarse mesh in one read) and its **page data**
(type `GeometryPages`, stored as it is and read by ranges, page by page, never loaded whole). The head names its page data; the
pack lists no dependency between them. A scene's mesh cooked as geometry is `geometry/<mesh>` (the head, depending on the
materials of its primitives, each once, in its material slots' order) and `geometry/<mesh>/pages` (under
`derive_asset_guid(scene GUID, "geometry/<mesh>/pages")`); a geometry cooked alone names `GEOMETRY_PAGES_KEY`
(`"geometry/pages"`).

**Clusters and groups.** Each mesh's triangles are cut into clusters of at most `cluster triangles` triangles and as many
vertices (16 to 256; 128 by default); clusters are grouped (about 16 a group, fewer when pages are small), each group
simplified to about half its triangles and cut into the clusters of the next level, whose groups are simplified in turn, until
a group cannot be simplified further (a **terminal** group). meshoptimizer's `clusterlod.h` builds the graph; group borders keep
their vertices (no cracks between groups), open borders of the source (an edge of one triangle) are locked at every level, and
texture seams are protected. A group's record holds the sphere and error of **its simplified version** (+infinity for a
terminal group); a cluster's names the group it was made by simplifying (`GEOMETRY_NO_GROUP` at the finest level).

**Decisions.** For a view (`GeometryLodView`: camera, `lod_scale` = cotangent × height / 2 / threshold pixels, near distance),
a group is **coarse enough** when `geometry_lod_ok(sphere, error, view)` — error × lod_scale ≤ max(|camera − center| − radius,
near distance) — or when its page is not resident. A cluster is drawn when its group is not coarse enough and the group it
refines (if any) is. The cooker makes spheres and errors grow monotonically from a group to the groups made of its
simplification (each contains, and is above, every group it was made from, with relative margins `GEOMETRY_RADIUS_MARGIN`
2^-12 and `GEOMETRY_ERROR_MARGIN` 2^-10 against rounding), and a page needs the pages of the groups made from its groups (the
coarser ones: smaller indices) resident first, so any view and any set of resident pages closed under dependencies draws each
part of every surface exactly once, at one level: no holes, cracks or overlaps. Terminal groups are in the **root pages**,
which every resident set includes.

**Positions** are on a grid over the geometry's box (`position bits` per axis, 18 by default; `origin + q × step`, decoded with
one rounding by `geometry_position()`), so a vertex shared by clusters of several levels decodes to the same float everywhere.

**Order.** Groups are ordered terminal first, then level from coarse to fine, then along a 3D Hilbert curve (16 bits an axis)
over their centers, then mesh; pages hold whole groups in that order, at most `page bytes` decoded each (128 KiB by default,
16 KiB to 1 MiB: the slot of a GPU page pool), terminal groups in pages of their own (the root pages, the first pages).
Page numbers are topological: a page's dependencies have smaller numbers.

**Hierarchy.** Per mesh, a tree over its groups: a subtree over its terminal groups and one over each level's groups (in
order, `hierarchy width` children a node, 4 by default, 2 to 8), joined under a top tree; nodes laid out breadth first, mesh
after mesh (`MAXIMUM_GEOMETRY_HIERARCHY_DEPTH` 32). A child's sphere contains, and its error is at least, every group's below
it: a traversal skips a child that is coarse enough (no group below it draws a cluster).

The head, little-endian. A 128-byte header:

| Offset | Type | Field |
|---|---|---|
| 0 | char[4] | magic `GGEO` |
| 4 | u16 | version (2; version 1, whose clusters have no backface cone, is still read) |
| 6 | u8 | hierarchy width (2 to 8) |
| 7 | u8 | compression (`CompressionKind`: `NONE` 0, `ZSTD` 1, `LZ4` 2) |
| 8 | u8 | attributes (`GeometryAttribute`: `NORMAL` 1, `UV0` 2) |
| 9 | u8 | hierarchy depth (the deepest mesh's levels, 1 to 32) |
| 10 | u16 | triangles of a cluster at most |
| 12 | u32 | entries of the section table (7) |
| 16 | u32 × 7 | meshes, nodes, groups, clusters, pages, root pages, dependency entries |
| 44 | u32 | bytes a decoded page takes at most |
| 48 | f32 × 3 | the position grid's origin |
| 60 | f32 | the position grid's step |
| 64 | u64 × 2 | the page data's GUID (high, low) |
| 80 | u32 | the page data's variant |
| 84 | u8 | codec (`GeometryCodec`: `MESHOPTIMIZER` 0, `DGF` 1): how pages encode their clusters |
| 85 | u8[3] | reserved (0) |
| 88 | u64 | bytes of page data (the footer and trailer included) |
| 96 | u64 | where the footer starts in the page data |
| 104 | 24 bytes | reserved (0) |

then the section table, 16 bytes an entry — kind (u32, `GeometrySection`), flags (u32: bit 0 required; a required kind this
build does not know is refused), offset in the head (u32), bytes (u32) — and the sections, each on a
`GEOMETRY_SECTION_ALIGNMENT` (256-byte) boundary, in this order (any range can be bound as a storage buffer as it is):

- `MESHES` (0), 64 bytes a mesh: root node, material slot, triangles of its finest level, clusters of its finest level, groups,
  clusters, levels (u32 each), reserved (u32), its box's minimum and maximum (f32 × 3 each), reserved (8 bytes).
- `NODES` (1), 16 × (1 + width) bytes a node: a frame — origin (f32 × 3), scale (f32) — then a child record per slot, as four
  u32: x | y << 16, z | radius << 16 (the sphere quantized to 16 bits an axis in the frame: center = origin + q × scale, radius
  = q × scale; centers rounded to nearest, radii rounded up until the decoded sphere contains what is below, checked with
  `geometry_child_sphere()`), error code | count << 16 | kind << 24 (`GeometryChildKind`: `EMPTY` 0, `NODE` 1, `GROUP` 2; the
  error on a 16-bit logarithmic scale: code c stands for 2^(c / 256 − 128), rounded up a step more, 65 535 infinite), index (a
  node, or a group; a `GROUP` child holds one group).
- `GROUPS` (2), 32 bytes a group: center (f32 × 3), radius (f32), error (f32, +infinity terminal), first cluster (u32), page
  (u32), cluster count (u8) | level (u8, 0 finest) << 8 | mesh (u16) << 16.
- `CLUSTERS` (3), 32 bytes a cluster, group after group: its culling sphere's center (f32 × 3) and radius (f32), the group it
  refines (u32, `0xFFFFFFFF` none), its group (u32), triangles (u16), vertices (u16), its backface cone (u32; version 2, 0 in
  version 1): the axis's x, y, z as snorm8 in bits 0-7, 8-15, 16-23 and the cutoff as snorm8 in bits 24-31 (value / 127),
  meshoptimizer's `meshopt_computeClusterBounds()` over the decoded positions, quantized conservatively. Seen from a point p, the
  cluster is wholly back-facing when dot(center − p, axis) ≥ cutoff × |center − p| + radius (along a direction d: when
  dot(d, axis) ≥ cutoff × |d|); 0 (no cone) and a cutoff of 127 (normals over more than a hemisphere) never cull.
  `validate_geometry()` checks that every triangle's normal lies within the cone.
- `PAGES` (4), 48 bytes a page: offset of its stored bytes (u64: within the `ROOT_PAGES` section for a root page, within the
  page data otherwise), bytes stored (u32), bytes encoded (u32: once decompressed), bytes decoded (u32: the GPU layout),
  checksum (u32: low 32 bits of the XXH3-64 of the stored bytes), first group, groups, first cluster, clusters, first
  dependency entry, dependency entries (u32 each).
- `PAGE_DEPENDENCIES` (5): u32 page numbers, each page's after the other.
- `ROOT_PAGES` (6): the root pages' stored bytes, one after the other.

**A page as stored**: its encoded bytes, compressed alone with the head's compression, or as they are when that does not
shrink them (stored = encoded). **Encoded with `MESHOPTIMIZER`**: clusters, vertices, triangles, bytes of the vertex stream
(u32 each), a {vertices u16, triangles u16} per cluster, meshoptimizer's vertex codec over the page's vertices (stride = 12 + 4
per attribute: positions as u32 grid coordinates, a normal as octahedral snorm16 × 2, a texture coordinate as float16 × 2),
meshoptimizer's index codec over the page's 32-bit indices (three a triangle, into the page's vertices).

**Encoded with `DGF`** (AMD's Dense Geometry Format, DGF SDK 1.2.0: 128-byte blocks of at most 64 triangles and 64 vertices,
positions as offsets of up to 16 bits an axis from a signed 24-bit anchor, scaled by a power of two): a 32-byte header —
clusters, vertices, triangles, blocks, bytes of the vertex tables, of the attribute stream, of the fallback vertex stream, of
the fallback index stream (u32 each) —, an 8-byte record per cluster {vertices u16, triangles u16, blocks u16 (0: the cluster
is in the fallback streams), 0 u16}, then the blocks (`GEOMETRY_DGF_BLOCK_BYTES` 128 each, cluster after cluster), the vertex
tables (a u8 per block vertex: the cluster vertex it is, block after block), meshoptimizer's vertex codec over the attribute
words of every vertex of the page (stride − 12; absent without attributes), meshoptimizer's vertex codec over the fallback
clusters' positions (u32 grid coordinates × 3) and its index codec over their indices (into the fallback vertices, cluster
after cluster). A block's positions are the grid coordinates minus `GEOMETRY_DGF_POSITION_BIAS` (2^23), encoded exactly (the
block exponent is 127 + the bits the block's offsets share as trailing zeros): the decoder adds the bias back and decodes
the grid coordinate as the meshoptimizer codec does — both codecs decode to the same bytes. A cluster spanning 2^16 grid steps
or more on an axis (DGF's offsets cannot reach), or one DGF's packer refuses, goes through the fallback streams. The decoder
checks each block's header (no opacity micromaps or user data, constant geometry identifier, counts, offset widths and
exponent in range), every index, and that each cluster vertex appears in a block and each triangle once.

**Decoded** (`read_geometry_page()`,
the layout GPU page pools hold; `geometry_page_layout()`): a 16-byte header {clusters, vertices, triangles, stride}, a uvec4 per
cluster {first vertex, vertices, first triangle, triangles}, the vertices (positions as f32 × 3, then the attribute words), and
from the next 16-byte boundary a word per triangle (three 8-bit indices into its cluster's vertices, the fourth byte 0).

**The page data**: the pages that are not root pages, in page order, then the **footer** (a copy of the head) and a 24-byte
trailer: the footer's offset (u64), its bytes (u32), the low 32 bits of its XXH3-64 (u32), magic `GGEF`, reserved (u32, 0) —
the head can be recovered from the page data alone: `recover_geometry_head(pages, size)` reads the trailer, checks the
footer's checksum and that it parses into a view of this page data, and returns the head's bytes (CORRUPT otherwise).

`GeometryView::parse()` checks a head whole once: magic, version (0 is damage, a newer one refused as such), ranges of every
header field, reserved fields, the section table (known sections once each, aligned, in order, within the head), counts against
section sizes, every record's ranges (meshes' roots, nodes' children, groups' clusters and pages, clusters' groups, pages'
groups/clusters/dependencies — dependencies before the page, listed once —, each page holding the next groups, root pages
within their section and the others before the footer, sizes consistent and decoded sizes within the page size), the
hierarchy a tree in breadth-first order and finite; lookups and traversals need no checks after that. `read_geometry_page()` checks a page's stored bytes (size, checksum)
and its counts against the cluster records before decoding, without allocating. `select_geometry_clusters()` is the CPU's
traversal (a bit per page for residency); `select_geometry_level()` the cut a whole level makes. `validate_geometry()` decodes
every page and checks clusters' spheres against their vertices, monotonic spheres and errors after quantization (a group
against every group it was made from, hierarchy children against what is below them, every group reached once), dependencies
(complete and before), root pages, and the footer. `export_geometry_gltf()` writes any set of clusters as a binary glTF.

**Cooking** (`cook_geometry()`, gfx::asset_import): positions snapped to the grid; each mesh's graph built on the application's
jobs (a job a mesh), then monotonic; groups ordered and packed into pages; pages encoded and compressed a job each (the same
bytes on any number of threads); hierarchies built and quantized; the head's size predicted (the page data's length is in it),
the head written and copied after the pages. Packs store the page data uncompressed (its pages are compressed one by one).

## Virtualized-geometry page tables (GPU memory, `GeometryPageProvider`)

Not stored in files: the layout a `GeometryPageProvider` writes into its page-table storage buffers and its pool, which a
traversal reads (the CPU's through `geometry_page_residency()`; the GPU include is AM7.3's). One copy of the buffer per frame in
flight; update number *n* writes copy *n* mod copies, read by that frame. All words are 32-bit, little-endian.

| Words | Content |
|---|---|
| 0–15 | header: [0] maximum geometries, [1] first record word (16), [2] first entry word, [3] bytes of a pool slot, [4] slots of the pool, [5] the pool as shaders reach it (`GpuSink::shader_index()`: the graphics sink's bindless storage-buffer index), [6] the level-of-detail scale factor (float bits, 2^−bias: multiply a view's `lod_scale` by it), [7] the bias, [8] copies, the rest 0 |
| 16 – 16 + 8 × maximum − 1 | a record of 8 words per geometry index: [0] its first entry word, [1] pages, [2] root pages, [3] meshes, [4] its head buffer as shaders reach it, [5] the head's bytes, [6] the bytes a page decodes to at most, [7] flags (bit 0: live; 0 while no geometry holds the index) |
| then | the entries: one word per page of each geometry, page *p* at word (first entry word + *p*) |

**Entries.** `GEOMETRY_PAGE_VALID` (bit 31) set when the page is resident; bits 0–23 (`GEOMETRY_PAGE_SLOT_MASK`) its pool slot.
A page that is not resident has entry 0: the traversal counts its groups as coarse enough (`geometry_lod_ok()` … or not
resident) and draws the coarser clusters, so a cut never waits and never holds a hole. **Every copy is closed under dependencies**:
a valid entry's page has every page it depends on valid in the same copy (the root pages are valid in every copy of a READY
geometry). A geometry's record is live once its other words are written and only its flags word is cleared when it is removed;
its entries are cleared before the index and entry range are given to another geometry.

**The pool**: slot *s* is bytes [*s* × slot bytes, (*s* + 1) × slot bytes) of the pool buffer, holding at its start the page's
decoded layout (`geometry_page_layout()`: a 16-byte header, a uvec4 per cluster, the vertices, the triangles). **The head
buffer**: a geometry's head as it is in its file.

**Writing order** (why every frame reads a closed copy whatever staging allowed): header and record words (a record's flags
last), then entries cleared from the finest page down, then entries set from the coarsest page up — a page set only once the copy
holds every page it depends on. Each run of neighboring words is one staging copy, written whole or not at all; changes that do not
fit are kept for the copy's next turn (every prefix of that order is closed). A slot, a geometry index or an entry range is reused
only once every copy was written after it was let go.

**Feedback** (`GeometryFeedback`, given to `submit_feedback()`): two words per entry — the geometry's index, the page — for the
pages of every group a traversal found not coarse enough for its view by its error alone (`select_geometry_groups()` +
`append_geometry_feedback()` on the CPU, `gfx_geometry_feedback()` on the GPU: written into a
`VirtualTextureFeedbackReadback`'s buffer — the same header and two words per entry — and read back with `geometry_entries()`).

## The GLSL of virtualized geometry (`gfx/assets/geometry.glsl`, `gfx/assets/geometry_records.glsl`)

Shaders add `GFX_ASSETS_SHADER_INCLUDE_DIRECTORIES` to their include directories (and `GFX_ASSETS_SHADER_DEPENDENCIES` to
`gfx_add_shaders()`'s `DEPENDS`) and `#include "gfx/assets/geometry.glsl"` (`GL_GOOGLE_include_directive`); it enables
`GL_EXT_nonuniform_qualifier`, declares aliases of the graphics library's bindless storage buffers (set 0, binding 3: words
read-only, feedback buffers, feedback marks) and includes **`gfx/assets/geometry_records.glsl`**, which the build writes with
`gfx_asset_shader_records` from the C++ descriptions of the records (`GpuRecordLayout`: `GEOMETRY_GPU_RECORDS` of the head's
records, `GEOMETRY_TABLE_GPU_RECORDS` of the page table's; the CPU's readers and writers take their offsets from the same
descriptions): per record `GFX_<NAME>_BYTES` and `_WORDS`, per field `GFX_<NAME>_<FIELD>_WORD` (packed fields also `_SHIFT`,
`_BITS`), a struct `Gfx<Name>` and a loader `gfx_load_<name>(uint source, uint word)`; the constants (`GFX_GEOMETRY_NO_GROUP`,
the error scale, `GFX_GEOMETRY_PAGE_VALID`, `_PAGE_SLOT_MASK`, `_RECORD_LIVE`, the child kinds, attributes and sections) and
`GFX_GEOMETRY_ERROR_MANTISSAS[256]`, the floats of one power of two of the error scale.

| Function | What it does |
|---|---|
| `gfx_geometry(table, index)` | Geometry `index` of a page-table copy: `live`, its first entry, pages, head buffer, the pool, slot words, hierarchy width, the head's section words, vertex words, the provider's scale factor |
| `gfx_geometry_view(geometry, camera, lod_scale, near_distance)` | A view with the provider's bias applied (lod_scale × 2^−bias, one rounding) |
| `gfx_geometry_error_value(code)` | `geometry_error_value()`: 0, infinity, or ldexp(mantissa[code % 256], code / 256 − 128) |
| `gfx_geometry_lod_ok(center, radius, error, view)` | `geometry_lod_ok()`, the same operations (`precise`): t = error × scale; not finite → false; t ≤ near → true; (t + r)² ≤ (x² + y²) + z² |
| `gfx_geometry_root_node(geometry, mesh)`, `gfx_geometry_child(geometry, node, slot)` | The hierarchy: a child's sphere (origin + q × scale, `precise`), error, kind, index, count — `GeometryView::child()`'s bits |
| `gfx_geometry_child_coarse_enough(child, view)` | An empty child, or one whose sphere and error are small enough: nothing to draw below it |
| `gfx_geometry_group(geometry, group)`, `gfx_geometry_cluster(…)`, `gfx_geometry_page(…)` | Records of the head |
| `gfx_geometry_page_entry(geometry, page)`, `gfx_geometry_resident(geometry, page)` | The page's entry (VALID bit, slot) |
| `gfx_geometry_group_wanted(group, view)` | Its error too large from the view: its page is fed back, whatever is resident |
| `gfx_geometry_group_coarse_enough(geometry, group, view)` | Its page not resident, or its error small enough |
| `gfx_geometry_cluster_drawn(geometry, cluster, view)` | A cluster of a group that is not coarse enough: it refines no group, or the group it refines is coarse enough |
| `gfx_geometry_cluster_data(geometry, cluster)` | Where a resident cluster's vertices and triangles are in the pool (`geometry_page_layout()` of its slot) |
| `gfx_geometry_position/normal/uv(geometry, data, vertex)`, `gfx_geometry_triangle(geometry, data, triangle)` | A vertex's decoded attributes (positions: the CPU's floats); a triangle's three vertices |
| `gfx_geometry_feedback(feedback, marks, frame, geometry, page)` | Appends (geometry index, page) once per frame: the mark word at the page's entry word swapped to `frame` (> 0) first |

A traversal selects exactly the clusters `select_geometry_clusters()` selects for the same view and residency, and reports the
pages `select_geometry_groups()` + `append_geometry_feedback()` report (every decision a correctly rounded add, multiply or
comparison in the CPU's order; error codes decoded through the CPU's own mantissas — codes below 2 × 256 stand for subnormal
floats, which a GPU may flush to zero: the same decision). The passes are the application's; tests/assets/shaders/
geometry_traversal.comp shows one: the requests' root nodes, a pass per hierarchy level appending the children that hold something
to draw to the next level's list (dispatched indirectly from the list's count), the groups' pass (feedback, clusters drawn), the
clusters' pass. Feedback marks: one word per page-table word, zero at first, in a storage buffer the application keeps.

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

A material is 768 bytes (version 2), little-endian; its dependencies are its textures (`TextureAsset`), each named once. The
first 128 bytes are version 1's layout, which is still read (as a material without extensions or texture transforms):

| Offset | Type | Field |
|---|---|---|
| 0 | char[4] | magic `GMAT` |
| 4 | u16 | version (2; 1 for the 128-byte layout) |
| 6 | u16 | flags (`MaterialFlag`: `DOUBLE_SIDED` 1, `UNLIT` 2) |
| 8 | u8 | alpha mode (`MaterialAlphaMode`: `SOLID` 0, `MASK` 1, `BLEND` 2) |
| 9 | u8[3] | reserved (0) |
| 12 | f32 × 4 | base color factor (linear RGBA) |
| 28 | f32 × 3 | emissive factor (linear RGB) |
| 40 | f32 | emissive strength (KHR_materials_emissive_strength) |
| 44 | f32 × 5 | metallic, roughness, normal scale, occlusion strength, alpha cutoff |
| 64 | 8 × 5 | texture slots 0 to 4 by `MaterialTexture` (base color, metallic-roughness, normal, occlusion, emissive): the dependency holding it u32 (`NO_MATERIAL_TEXTURE` 0xFFFFFFFF: none), the texture coordinates it reads u32 (0 or 1) |
| 104 | | reserved (0) to 128 |
| 128 | u32 | extensions used (`MaterialExtension`: `IOR` 1, `SPECULAR` 2, `CLEARCOAT` 4, `SHEEN` 8, `TRANSMISSION` 16, `VOLUME` 32, `ANISOTROPY` 64, `IRIDESCENCE` 128, `DISPERSION` 256, `TEXTURE_TRANSFORM` 512) |
| 132 | f32 × 24 | the extensions' values, each its extension's default when unused: ior (1.5, at least 1), specular (1), specular color × 3 (1), clearcoat (0), clearcoat roughness (0), sheen color × 3 (0), sheen roughness (0), transmission (0), thickness (0), attenuation distance (0 = none, glTF's infinity; not negative), attenuation color × 3 (1), anisotropy strength (0), anisotropy rotation (0, radians), iridescence (0), iridescence ior (1.3), iridescence thickness minimum (100 nm) and maximum (400 nm), dispersion (0) |
| 228 | | reserved (0) to 256 |
| 256 | 8 × 12 | texture slots 5 to 16 (`SPECULAR`, `SPECULAR_COLOR`, `CLEARCOAT`, `CLEARCOAT_ROUGHNESS`, `CLEARCOAT_NORMAL`, `SHEEN_COLOR`, `SHEEN_ROUGHNESS`, `TRANSMISSION`, `THICKNESS`, `ANISOTROPY`, `IRIDESCENCE`, `IRIDESCENCE_THICKNESS`), as slots 0 to 4 |
| 352 | 24 × 17 | each slot's texture transform (KHR_texture_transform): offset f32 × 2, rotation f32 (radians), scale f32 × 2, reserved u32; uv' = offset + R(rotation) (scale × uv), R mapping (u, v) to (cos r · u + sin r · v, −sin r · u + cos r · v) |
| 760 | | reserved (0) to 768 |

Every factor and transform must be finite; a slot must name an existing dependency. The glTF importer reads the extensions
cgltf parses (KHR_materials_ior, _specular, _clearcoat, _sheen, _transmission, _volume, _anisotropy, _iridescence,
_dispersion, _emissive_strength, _unlit, and KHR_texture_transform, whose `texCoord` replaces the view's); the
specular-glossiness model and KHR_materials_diffuse_transmission are not read. The scene cooker cooks the specular and sheen
colors as color textures, the clearcoat normals as a normal map, the rest as data.

## Cooked scenes

A scene source (glTF 2.0: `.gltf`, `.glb`) cooks into several assets, all from its one sidecar:

- **Its parts**, each under a GUID derived from the sidecar's: `derive_asset_guid(guid, key)` = the XXH3-128 of
  `"<guid>|<key>"` with the version bits set to 8 (RFC 9562's custom version) and the variant bits to RFC 4122's. Keys:
  `texture/<image>/<COLOR|NORMAL|DATA>` (an image once per use: color textures sRGB, normal maps BC5, the rest linear),
  `material/<index>`, `material/default` (for primitives without one), `mesh/<index>` (its primitives as submeshes), and for
  meshes of at least `scene.geometry.minimum_triangles` triangles (when the sidecar asks for geometry) `geometry/<index>` and
  `geometry/<index>/pages` instead of `mesh/<index>` (see "Virtualized geometry"), `collision/<mesh>` (collision shapes). A
  part's path in the pack is `<source path>/<key>`; its dependencies are written with it (a mesh's materials, a material's
  textures; all hard).
- **Its contents**, under the sidecar's GUID: a `BlobAsset` of schema `blob_schema("gfx.scene.contents")`, canonical JSON
  `{"assets": [{"guid": "...", "key": "...", "name": "...", "type": "MeshAsset"}, ...]}` in cooking order. It has no
  dependencies: loading it loads no part.
- **Its world**, when the sidecar asks for one (`scene.world`): the parts `cell/<layer>/<x>/<z>` (type `WorldCell`) and `world`
  (type `World`), and a pack order on every part (see "Worlds").

Meshes are cooked from the primitives' triangles: attributes are the union of the primitives' (missing ones defaulted: normal +Z, tangent +X, UVs 0, color white, no joints), vertices
deduplicated (`meshopt_generateVertexRemap` over the quantized vertices), each submesh's triangles reordered for the vertex
cache and overdraw, vertices for fetch order; 16-bit indices when the vertices allow.

## Worlds (`WorldAsset`) and their cells (`WorldCellAsset`)

A world is a grid of square cells over X and Z (`cell size` meters a side, `WORLD_CELL_SIZE` 128 by default, unbounded in Y) in
named **data layers**; a cell holds the instances whose bounds' centers fall in it. Positions anywhere in a world are a
`WorldPosition`: a 64-bit cell along each axis (Y included, cells of the same size) and a float offset in [0, cell size) from
the cell's corner — exact at any distance; `relative_position()` turns one into the floats graphics and physics use, relative
to an origin the application picks. Two kinds of assets, little-endian, written by `write_world()` / `write_world_cell()`
(deterministic) and read in place by `WorldView::parse()` / `WorldCellView::parse()`, which check everything before accepting
them (`CORRUPT`; a version newer than the build's `UNSUPPORTED_VERSION`). Cell coordinates are 32-bit in the files, at most
`MAXIMUM_WORLD_CELL_COORDINATE` (2^30 − 1) in magnitude.

**The world** (`GWLD`): a 64-byte header, the layers, the cells, the layers' names.

| Offset | Type | Field |
|---|---|---|
| 0 | char[4] | magic `GWLD` |
| 4 | u16 | version (`WORLD_FORMAT_VERSION`, 1) |
| 6 | u16 | reserved (0) |
| 8 | f32 | cell size in meters (positive) |
| 12 | u32 | layers (1 to `MAXIMUM_WORLD_LAYERS`, 64) |
| 16 | u32 | cells, every layer (1 to `MAXIMUM_WORLD_CELLS`, 2^22) |
| 20 | u32 | bytes of the names |
| 24 | i32 × 2 | the smallest cell coordinates (x, z) — exactly the cells' |
| 32 | i32 × 2 | the largest cell coordinates (x, z) — exactly the cells' |
| 40 | | reserved (0) to 64 |
| 64 | | the layers: 16 bytes each — name offset u32 (into the names), name length u32 (1 to 255 bytes, no NUL, unique), first cell u32, cells u32 (at least one; the layers' cells are contiguous and in order) |
| then | | the cells: 64 bytes each — x i32, z i32, layer u32 (the layer whose range holds it), flags u32 (0), the manifest's GUID (high u64, low u64; not nil), its instances' bounds relative to the cell's corner (x × size, 0, z × size): minimum f32 × 3, maximum f32 × 3 (finite, not inverted; they may reach past the cell), assets u32 (1 to 2^16), instances u32 (1 to 2^20). Two cells of one layer never share coordinates |
| then | | the names (UTF-8), the file's last bytes |

**A cell's manifest** (`GCEL`): a 64-byte header, then the assets it needs, then its instances.

| Offset | Type | Field |
|---|---|---|
| 0 | char[4] | magic `GCEL` |
| 4 | u16 | version (1) |
| 6 | u16 | reserved (0) |
| 8 | i32 × 2 | the cell's coordinates (x, z) |
| 16 | u32 | its layer (below `MAXIMUM_WORLD_LAYERS`) |
| 20 | u32 | assets (1 to `MAXIMUM_WORLD_CELL_ASSETS`, 2^16) |
| 24 | u32 | instances (1 to `MAXIMUM_WORLD_CELL_INSTANCES`, 2^20) |
| 28 | f32 | the world's cell size |
| 32 | f32 × 6 | the instances' bounds relative to the cell's corner (minimum, maximum) |
| 56 | u64 | reserved (0) |
| 64 | | the assets: 24 bytes each — GUID (high u64, low u64; not nil), variant u32, flags u32 (`WorldCellAssetFlag`: bit 0 `SHARED`, other cells list it too) |
| then | | the instances: 48 bytes each — asset u32 (an index into the assets: what it draws), collision u32 (an index into the assets, or `WORLD_NO_ASSET` 0xFFFFFFFF), translation f32 × 3 (meters from the cell's corner), rotation f32 × 4 (x, y, z, w; unit within 10^-3), scale f32 × 3 (finite) |

A manifest names its assets but does not depend on them in the pack: loading a manifest loads nothing else; a streamer requests
the assets it lists (their own dependencies — a mesh's materials, a material's textures — come with them).

**Cooking.** A scene whose sidecar has `"scene": {"world": {...}}` (see "Sidecars") cooks into a world of one data layer as
well as its parts: every node carrying a mesh is an instance, in the cell holding the center of its bounds (the mesh's box
placed by the node's world pose, composed parent by parent — a parent's non-uniform scale under a rotated child is kept per
axis, a lossy scale); it draws its mesh's part (`mesh/<index>` or `geometry/<index>`) and collides with `collision/<index>`
when collision shapes are cooked. The parts gain two kinds: `cell/<layer>/<x>/<z>` (a manifest; its assets in the order its
instances first use them, `SHARED` when another cell lists them too; bounds rounded outward to floats) and `world`
(`WORLD_KEY`: the world, its cells along a Hilbert curve over their range). Both under GUIDs derived from the sidecar's as
every part.

**Pack order.** Every cooked asset has a pack order; `write_asset_pack()` writes the entries' data by pack order, then GUID and
variant (the entry table stays sorted by GUID). Assets of no world have order 0 (the order of earlier versions: by GUID). A
world's parts: the world 0 (with the scene's contents); the cell of rank r along the curve `(r + 1) << 32` for its manifest,
then `(r + 1) << 32 | k` for the k-th asset only it needs (its listed assets, their dependencies, a virtualized geometry's page
data, depth first in listing order); after every cell `(cells + 1) << 32 | k` for the assets several cells need, in the order
the cells first need them; assets no cell needs last. A cell's own entries are then one contiguous run of the pack (entries
are aligned to the pack's entry alignment: a reader merging gaps below it reads them in one request), and the cells a streamer
loads one after another as it moves lie near each other. `inspect_world_pack(pack, merge gap)` reports, per cell, the entries
it needs, how many other cells need too, their bytes, and the runs they make (all and its own); the sums of runs beyond the
first are the seeks.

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
| `scene` | `scale` (multiplies positions and translations; 1 by default), `collision` (`TRIANGLE_MESH` or `CONVEX_HULL`: a collision shape per mesh too, part `collision/<mesh>`), `geometry` (even `{}`: meshes of at least `minimum_triangles` triangles (4096) cooked as virtualized geometry, with `cluster_triangles` (16–256; 128), `position_bits` (8–24; 18), `page_bytes` (16 KiB–1 MiB; 128 KiB), `hierarchy_width` (2–8; 4), `compression` (`NONE`, `ZSTD`, `LZ4`), `compression_level` (9), `codec` (`MESHOPTIMIZER` or `DGF`; `MESHOPTIMIZER`), `normal_weight` and `uv_weight` (how much normals and texture coordinates count against positions when simplifying: 0 or more; 0.5)), `world` (even `{}`: the scene also cooked as a world streamed in cells (see "Worlds"), with `cell_size` (meters, positive; 128) and `layer` (its cells' data layer, 1 to 255 bytes; `"default"`)); a scene's textures are cooked with `cook` (its `content` set by each image's use) |
| `physics` | `scale` (multiplies a TetGen mesh's positions; 1 by default) |
| `audio` | `downmix` (boolean: one channel), `encoding` (`AUTOMATIC`, `PCM16`, `OPUS`, `KEEP`), `bitrate` (Opus bits a second; 0: 64 000 a channel), `complexity` (0–10), `streaming_seconds` (AUTOMATIC streams sounds at least this long; 5) |
| `virtual_texture` | a texture source cooked as a virtual texture (even `{}`): `tile_size` (64, 128 or 256; 128), `address` (`CLAMP`, `WRAP`), `compression` (`NONE`, `ZSTD`, `LZ4`), `compression_level` (0–22; 9), `layers` (up to three `{"source": "file beside this one", "encoding", "content", "quality"}` after the source's own layer, which `cook` describes; imported linear unless their `content` is `COLOR`). Virtual textures have no variants yet (skipped with a warning) |
| `variants` | an array of `{"variant": n (1 and up, distinct), "source": "other file beside this one", "drop_mip_levels": k}`: variant 0 is the source itself |

## Derived-data cache entries (`<cache>/<xx>/<32 hex digits>.gddc`)

The key is the XXH3-128 of `gfx-derived-data-1|` + the source's own XXH3-128 + the length-prefixed fingerprint of the
importers of its kind (identifier, version, library and library version of each, in the order tried), the settings text of
its kind (every setting, defaults included; for virtual textures and scenes cooking geometry or a world also the sidecar's
GUID, which the cooked heads and manifests embed through their derived GUIDs) and the variant (number, levels dropped). The
entry:

| Offset | Type | Field |
|---|---|---|
| 0 | char[4] | magic `GDDC` |
| 4 | u32 | version (1) |
| 8 | u32 | dependencies (files read while importing: includes) |
| 12 | u32 | reserved (0) |
| 16 | u64 | bytes of the cooked asset |
| 24 | u64 × 2 | XXH3-128 of the payload (high, low) |
| 40 | | the payload: each dependency (path length u32, UTF-8 path, the XXH3-128 of the bytes the import read, as high u64 then low u64), then the cooked bytes |

A scene's cooked bytes are all its parts (magic `GSC2`: each part's key, name, type, dependencies, pack order and bytes; entries
of the earlier `GSCN` layout, without pack orders, are misses and are cooked again); a virtual texture's are its head and tile data: magic `GVTC`, the
head's bytes (u64), the head, the tile data. Entries are written to a temporary file in the same directory and renamed into
place; a damaged entry is a miss and is removed. A hit is used only while every dependency's contents still hash the same.
The hashes are of the bytes the import was given, not of the files read again afterwards (a file saved during a cook would
otherwise be stored next to output made from its previous bytes); a file read twice by one import with different contents
leaves no entry.
