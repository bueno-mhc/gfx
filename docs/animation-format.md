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

## Reading and writing

```cpp
gfx::animation::AnimationAssetWriter writer;
writer.add_skeleton(skeleton);                        // a Skeleton built in code, or any SkeletonView
const std::vector<std::byte> blob = writer.write();   // header, table, NAMES, SKELETONS, checksums

const auto asset = gfx::animation::AnimationAssetView::parse(blob);   // std::expected<AnimationAssetView, AssetReadError>
if (!asset)
{
    throw std::runtime_error{gfx::animation::describe_asset_error(asset.error())};
}
const gfx::animation::SkeletonView skeleton = asset->skeleton(0);      // spans into the blob, which must outlive them
```

An embedded asset is checked by the compiler:

```cpp
alignas(gfx::animation::ANIMATION_ASSET_ALIGNMENT) constexpr std::array<std::byte, N> HERO = { /* #embed "hero.gfxanim" */ };
static_assert(gfx::animation::AnimationAssetView::parse(HERO).has_value());
```

`AssetReadError` names the problem (`AssetProblem`), the section, the record and joint concerned, the byte, what was
expected and what was found, and what the check was; `describe_asset_error()` prints it, e.g.
`MALFORMED_SECTION in section SKELETONS, record 1, joint 5 at byte 400: a joint's parent does not come before it
(expected 5, found 9)`.

## Sections planned

Later phases add (values to be confirmed when each is built, appended after `SKELETONS`): clips (tracks, quantized keys,
events, curves, root motion), skins (palettes and inverse bind matrices), meshes (vertex, skin and index streams laid out
for upload), morph targets (per-vertex lists), bone matrix textures, vertex animation textures, morph-target textures and
metadata (source paths, settings).
