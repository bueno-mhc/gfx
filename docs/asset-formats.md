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
