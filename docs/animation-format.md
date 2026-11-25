# The `.gfxanim` runtime format

Version **1.0** (`ANIMATION_ASSET_VERSION_MAJOR` 1, `ANIMATION_ASSET_VERSION_MINOR` 0). Written by `AnimationAssetWriter`
(the asset compiler of `gfx::animation_import` uses it from phase A2 on), read in place by `AnimationAssetView::parse()`
(`gfx.animation.format`). Design: [animation-design.md](animation-design.md) §2.3.

A `.gfxanim` blob holds what the animation runtime reads at run time — skeletons now; clips, skins, meshes, morph targets
and baked textures in later phases — laid out so that the runtime **reads it in place**: arrays have the runtime's own
layout and alignment, so loading an asset is a validation pass and spans into the blob, with no parsing work, no copies
and no allocation. The same validation runs **in constant expressions**, so an asset embedded in a program (`#embed`) is
checked by a `static_assert`.

## General rules

- **Little-endian** everywhere; the header's endianness tag reads `0x01020304` only when it was written little-endian (a
  big-endian reader would refuse it: `WRONG_ENDIANNESS`).
- **Alignment**: the blob's size, the section table, every section and every array read in place start at a multiple of
  `ANIMATION_ASSET_ALIGNMENT` (16) — and the blob itself must be 16-byte aligned in memory (checked at run time:
  `MISALIGNED_BLOB`). Padding bytes are 0.
- **Offsets**: in the header and the section table, from the start of the blob; inside a section, from the start of that
  section.
- **Versions**: a reader refuses another major version (`UNSUPPORTED_VERSION`: assets are build products, import the
  sources again); a newer minor version may add sections of new kinds, which older readers skip.
- **Kinds of sections** are the values of `AnimationAssetSection`, stored in files and never renumbered; unknown kinds are
  skipped; a known kind appears at most once (`DUPLICATE_SECTION`).
- **Reserved** fields and flags are 0; non-zero flags are refused (`MALFORMED_SECTION`), so that a later version can give
  them a meaning.

## Hashes

| Hash | Of | Used for |
|---|---|---|
| xxHash64, seed 0 (`gfx::xxhash64`, `gfx.core.binary`) | the bytes after the header; each section's bytes | the header's and the sections' checksums (`AssetVerification::CHECKSUMS`) |
| FNV-1a 32 (`gfx::name_hash`: 0 for an empty name, 1 when the hash is 0) | a joint's name (UTF-8 bytes) | `JointName` identifiers (`"foot_l"_joint`): lookups without strings |
| FNV-1a 64 (`skeleton_hash()`) | the joint count (4 bytes), then per joint its parent (2 bytes) and name hash (4 bytes), little-endian | a skeleton's compatibility: poses, clips and skins made for one skeleton fit any other of the same hash |

## Header (64 bytes)

| Offset | Type | Field |
|---|---|---|
| 0 | 8 bytes | magic `GFXANIMA` |
| 8 | uint16 | major version (1) |
| 10 | uint16 | minor version (0) |
| 12 | uint32 | endianness tag `0x01020304` |
| 16 | uint32 | flags (0) |
| 20 | uint32 | section count |
| 24 | uint64 | total size of the blob (a multiple of 16) |
| 32 | uint64 | checksum: xxHash64 of bytes 64 to the end |
| 40 | uint64 | source hash: the importer's hash of the sources and settings (0 when written by code) |
| 48 | uint32 | importer version (0 when written by code) |
| 52 | uint32 | offset of the section table (aligned, at least 64) |
| 56 | 8 bytes | reserved (0) |

## Section table (32 bytes per entry)

| Offset | Type | Field |
|---|---|---|
| 0 | uint32 | kind (`AnimationAssetSection`) |
| 4 | uint32 | flags (0) |
| 8 | uint64 | offset of the section (aligned, after the table) |
| 16 | uint64 | size of the section in bytes |
| 24 | uint64 | checksum: xxHash64 of the section's bytes |

## `NAMES` (kind 0)

UTF-8 names referred to by index (joints and skeletons now; clips, events, curves later). The writer stores each text once.

| Offset | Type | Field |
|---|---|---|
| 0 | uint32 | count |
| 4 | uint32 | bytes of characters |
| 8 | count × (uint32, uint32) | each name's offset and size in the characters |
| 8 + 8 × count | bytes | the characters (no terminators) |

Checked: the entries and characters fit the section; every name lies within the characters.

## `SKELETONS` (kind 1)

Requires `NAMES` (`MISSING_SECTION` otherwise).

| Offset | Type | Field |
|---|---|---|
| 0 | uint32 | count |
| 4 | uint32 | reserved (0) |
| 8 | count × 48 bytes | skeleton records |
| … | | the records' arrays, each 16-byte aligned |

A **skeleton record** (offsets of its arrays are from the start of the section and point after the records):

| Offset | Type | Field |
|---|---|---|
| 0 | uint32 | joint count, 1 to `MAXIMUM_JOINTS` (256) |
| 4 | uint32 | the skeleton's name (index in `NAMES`) |
| 8 | uint32 | parents: joint count × uint16 (`NO_PARENT_JOINT` 0xFFFF for a root) |
| 12 | uint32 | joint names: joint count × (uint32 name hash, uint32 name index) — `JointNameRecord` |
| 16 | uint32 | rest pose: ⌈joint count / 4⌉ SoA groups of 160 bytes — `SoaJointTransform` |
| 20 | uint32 | flags (0) |
| 24 | uint64 | `skeleton_hash()` of the parents and name hashes |
| 32 | 16 bytes | reserved (0) |

A **SoA group** holds four joints (lane *i* = joint 4*g* + *i*): ten arrays of four floats, in this order — translation x,
y, z; rotation x, y, z, w (Hamilton quaternion, unit length); scale x, y, z. Lanes past the last joint hold the identity
(translation 0, rotation (0, 0, 0, 1), scale 1).

Checked for every skeleton: the joint count; the name index; the flags; every array aligned, after the records and within
the section; **each parent before its child**; every joint name present, not empty, its stored hash equal to the name's
FNV-1a hash, and no two joints with the same hash; the stored hierarchy hash equal to `skeleton_hash()`; every rest
transform finite with a rotation whose squared length is within `ROTATION_LENGTH_TOLERANCE` (10⁻³) of 1; the padding
lanes exactly the identity.

## `CLIPS` (kind 2), `SKINS` (kind 3), `MESHES` (kind 4)

Each starts like `SKELETONS`: a uint32 count, a reserved uint32 (0), the records, then each record's arrays, every array
16-byte aligned, after the records and within the section; offsets in records are from the start of the section. A
section that refers to another needs it (`MISSING_SECTION` otherwise): clips need `NAMES` and `SKELETONS`, skins `NAMES`
and `SKELETONS`, meshes `NAMES` (and `SKINS` for skinned meshes). Every record's reserved bytes are 0. The arrays hold the
runtime's records byte for byte, so `clip()`, `skin()` and `mesh()` hand out typed spans into the blob.

A **clip record** (112 bytes; `ClipView::Parts`):

| Offset | Type | Field |
|---|---|---|
| 0 | uint32 | the clip's name (index in `NAMES`) |
| 4 | uint32 | the skeleton it animates (index in `SKELETONS`) |
| 8 | float | duration in seconds (positive) |
| 12 | uint8 | `LoopMode` |
| 13 | uint8 | `RootMotionMode` |
| 14 | uint16 | reserved (0) |
| 16 | uint32 | `ClipFlag` (bit 0: additive) |
| 20 | uint32 | the skeleton's joint count |
| 24 | uint64 | the skeleton's `skeleton_hash()` |
| 32 | uint32 | morph target count (weights its `MORPH_WEIGHT` tracks animate) |
| 36 | uint32 | its `ROOT_TRANSLATION` track, or `NO_TRACK` (0xFFFFFFFF) |
| 40 | uint32 | its `ROOT_ROTATION` track, or `NO_TRACK` |
| 44 | uint32 | reserved (0) |
| 48, 52 | uint32, uint32 | tracks: offset, count (24 bytes each, below) |
| 56, 60 | uint32, uint32 | key times: offset, count (floats) |
| 64, 68 | uint32, uint32 | `EXACT` key values: offset, count (floats) |
| 72, 76 | uint32, uint32 | `QUANTIZED` key words: offset, count (uint16) |
| 80, 84 | uint32, uint32 | ranges of quantized translations and scales: offset, count (six floats: minimum x, y, z, extent x, y, z) |
| 88, 92 | uint32, uint32 | events: offset, count (16 bytes each: float time, uint32 name hash, uint32 name index, uint32 payload) |
| 96, 100 | uint32, uint32 | curves: offset, count (8 bytes each: uint32 name hash, uint32 name index) |
| 104 | 8 bytes | reserved (0) |

A **track** (24 bytes; `ClipTrack`): uint32 target index (joint, morph target or curve; 0 for root motion), uint8
`TrackTarget`, uint8 `Interpolation`, uint8 `KeyEncoding`, uint8 reserved (0), uint32 key count (at least 1), uint32 index
of its first time, uint32 index of its first float (`EXACT`) or word (`QUANTIZED`), uint32 its range (quantized
translations and scales). An `EXACT` key takes the target's components (3, rotations 4, weights and curves 1), three
times that for `CUBIC_SPLINE` (in-tangent, value, out-tangent). A `QUANTIZED` key takes three words (translations and
scales: each component over the track's range, minimum + word / 65535 × extent) or four (rotations: the three smaller
components × √2 in [−1, 1], then the largest one's index); only joint tracks without tangents are quantized.

Checked for every clip: name and skeleton present, the stored hash and joint count the skeleton's; duration finite and
positive, loop and root-motion modes and flags known; every array in place; values finite, range extents not negative;
for every track a known target, interpolation and encoding, at least one key, a target index in range (joints below the
joint count, morph weights below the morph target count, curves below the curve count), **tracks ordered** — joints by
joint (translation, rotation, scale), then morph weights, curves, root motion — with no target twice, keys within the
arrays, a quantized rotation's largest-component index at most 3, **times strictly increasing within [0, duration]**; the
root-motion tracks exactly the clip's `ROOT_*` tracks and present if and only if its root-motion mode is not `NONE`;
events by time within the clip, named, their hashes their names'; curves named, hashed likewise.

A **skin record** (32 bytes; `SkinView::Parts`): uint32 name, uint32 skeleton (index in `SKELETONS`), uint64 that
skeleton's hash, uint32 palette size (1 to 256), uint32 offset of the palette's joints (uint16 each), uint32 offset of the
inverse bind matrices (12 floats each: three rows of an affine matrix), 4 reserved bytes. Checked: name, skeleton and hash,
palette size, every joint a joint of the skeleton, every matrix finite.

A **mesh record** (80 bytes; `SkinnedMeshView::Parts`):

| Offset | Type | Field |
|---|---|---|
| 0 | uint32 | the mesh's name |
| 4 | uint32 | its skin (index in `SKINS`), or `NO_SKIN` (0xFFFFFFFF) for a static mesh |
| 8 | uint32 | vertex count |
| 12 | uint32 | influences per vertex: 0 (static), 4 or 8 |
| 16 | uint32 | palette size (at most its skin's, at most 256) |
| 20 | uint32 | morph target count |
| 24 | uint32 | index count (whole triangles) |
| 28 | uint32 | morph delta count |
| 32 | uint32 | flags: bit 0, the mesh has UVs |
| 36 | uint32 | positions: vertex count × three floats |
| 40 | uint32 | normals: vertex count × uint32 (`encode_direction()`: octahedral, 16 bits per coordinate) |
| 44 | uint32 | tangents: vertex count × uint32 (`encode_tangent()`: octahedral, the sign in the last bit) |
| 48 | uint32 | UVs: vertex count × two floats (with the flag) |
| 52 | uint32 | joints: vertex count × influences bytes (palette indices) |
| 56 | uint32 | weights: vertex count × influences uint16, each vertex's summing to exactly 65535 |
| 60 | uint32 | indices: index count × uint32 |
| 64 | uint32 | morph offsets: vertex count + 1 uint32 into the deltas (with morph targets) |
| 68 | uint32 | morph deltas: 40 bytes each (uint32 target, position, normal, tangent deltas as three floats each) |
| 72 | 8 bytes | reserved (0) |

Checked: name and flags; a static mesh has no skin and no palette, a skinned one 4 or 8 influences, a skin of the asset
and a palette within it; whole triangles; morph deltas only with morph targets (targets without deltas — every delta zero — are valid); every array in place;
positions and UVs finite; every joint within the palette and every vertex's weights summing to 65535; every index naming a
vertex; morph offsets from 0 to the delta count, never decreasing, each vertex's deltas in increasing target order, below
the target count, finite.

## Reading and writing

```cpp
gfx::animation::AnimationAssetWriter writer;
const std::uint32_t body = writer.add_skeleton(skeleton);   // a Skeleton built in code, or any SkeletonView
writer.add_clip(body, walk);                                  // an AnimationClip (or ClipView) of that skeleton
const std::uint32_t skin = writer.add_skin(body, body_skin);  // a Skin of that skeleton
writer.add_mesh(skin, body_mesh);                             // a SkinnedMesh bound with it (NO_SKIN: a static mesh)
const std::vector<std::byte> blob = writer.write();           // header, table, sections with content, checksums

const auto asset = gfx::animation::AnimationAssetView::parse(blob);   // std::expected<AnimationAssetView, AssetReadError>
if (!asset)
{
    throw std::runtime_error{gfx::animation::describe_asset_error(asset.error())};
}
const gfx::animation::SkeletonView skeleton = asset->skeleton(0);      // spans into the blob, which must outlive them
const gfx::animation::ClipView walk = asset->clip(*asset->find_clip("walk"));
const gfx::animation::SkinnedMeshView mesh = asset->mesh(0);           // bound with asset->skin(asset->mesh_skin(0))
```

Assets are usually made by the build: `gfx_add_animation_assets()` (`cmake/GfxAnimationAssets.cmake`) runs
`gfx_animation_importer` on the sources with their settings and can embed the result in a C++ module. An embedded asset
is checked by the compiler:

```cpp
alignas(gfx::animation::ANIMATION_ASSET_ALIGNMENT) constexpr std::array<std::byte, N> HERO = { /* #embed "hero.gfxanim" */ };
static_assert(gfx::animation::AnimationAssetView::parse(HERO).has_value());
```

`AssetReadError` names the problem (`AssetProblem`), the section, the record and joint concerned, the byte, what was
expected and what was found, and what the check was; `describe_asset_error()` prints it, e.g.
`MALFORMED_SECTION in section SKELETONS, record 1, joint 5 at byte 400: a joint's parent does not come before it
(expected 5, found 9)`.

## Sections planned

Later phases add (values to be confirmed when each is built, appended after `MESHES`): bone matrix textures, vertex
animation textures, morph-target textures and metadata (source paths, settings).
