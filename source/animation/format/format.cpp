// The run-time half of the `.gfxanim` format: typed spans read in place (the bytes parse() validated become arrays of the
// runtime's types), error descriptions, and the writer.
module gfx.animation.format;

import std;
import gfx.core.binary;
import gfx.core.enums;
import gfx.core.math;
import gfx.animation.enums;
import gfx.animation.errors;
import gfx.animation.handles;
import gfx.animation.runtime;

namespace gfx::animation
{

namespace
{

/// The @p count values of type @p Value at @p offset of @p blob, read in place: parse() checked the bounds and the
/// alignment, and the format's little-endian layout is the host's (the endianness tag matched).
template<class Value>
auto
in_place(std::span<const std::byte> blob,
         std::uint64_t offset,
         std::size_t count) noexcept -> std::span<const Value>
{
    if (count == 0)
    {
        return {};
    }
    return {std::start_lifetime_as_array<Value>(static_cast<const void*>(blob.data() + offset), count), count};
}

/// Bytes padding @p blob to a multiple of the alignment.
void
pad(std::vector<std::byte>& blob)
{
    blob.resize(static_cast<std::size_t>(align_up(blob.size(), ANIMATION_ASSET_ALIGNMENT)));
}

/// Appends @p value little-endian.
template<StoredValue Value>
void
append(std::vector<std::byte>& blob,
       Value value)
{
    const std::size_t at = blob.size();
    blob.resize(at + sizeof(Value));
    store_little_endian(std::span{blob}, at, value);
}

/// Stores @p value little-endian at @p offset.
template<StoredValue Value>
void
put(std::vector<std::byte>& blob,
    std::size_t offset,
    Value value)
{
    store_little_endian(std::span{blob}, offset, value);
}

} // namespace

auto
AnimationAssetView::name(std::uint32_t index) const noexcept -> std::string_view
{
    const std::uint64_t entry = m_names + asset_layout::Names::ENTRIES + std::uint64_t{index} * asset_layout::Names::ENTRY_SIZE;
    const std::uint32_t offset = load_little_endian<std::uint32_t>(m_blob, static_cast<std::size_t>(entry));
    const std::uint32_t size = load_little_endian<std::uint32_t>(m_blob, static_cast<std::size_t>(entry + 4));
    return {reinterpret_cast<const char*>(m_blob.data() + m_name_characters + offset), size};
}

auto
AnimationAssetView::skeleton(std::uint32_t index) const noexcept -> SkeletonView
{
    // The record's arrays as typed spans; the names through the NAMES section's entries and characters.
    using asset_layout::SkeletonRecord;
    const std::size_t record = skeleton_record(index);
    const std::uint32_t joints = load_little_endian<std::uint32_t>(m_blob, record + SkeletonRecord::JOINT_COUNT);
    const std::uint64_t section = m_skeletons;
    const std::uint32_t characters = load_little_endian<std::uint32_t>(m_blob, static_cast<std::size_t>(m_names + asset_layout::Names::CHARACTER_BYTES));
    const NameTable names{in_place<std::uint32_t>(m_blob, m_names + asset_layout::Names::ENTRIES, std::size_t{m_name_count} * 2),
                          std::span<const char>{reinterpret_cast<const char*>(m_blob.data() + m_name_characters), characters}};
    const auto offset = [&](std::size_t field) { return section + load_little_endian<std::uint32_t>(m_blob, record + field); };
    return SkeletonView{SkeletonView::Parts{
        .name = names.name(load_little_endian<std::uint32_t>(m_blob, record + SkeletonRecord::NAME)),
        .parents = in_place<JointIndex>(m_blob, offset(SkeletonRecord::PARENTS), joints),
        .rest_pose = in_place<SoaJointTransform>(m_blob, offset(SkeletonRecord::REST_POSE), soa_group_count(joints)),
        .joint_names = in_place<JointNameRecord>(m_blob, offset(SkeletonRecord::JOINT_NAMES), joints),
        .names = names,
        .hash = load_little_endian<std::uint64_t>(m_blob, record + SkeletonRecord::HASH)}};
}

auto
AnimationAssetView::find_skeleton(std::string_view name) const noexcept -> std::optional<std::uint32_t>
{
    for (std::uint32_t index = 0; index < m_skeleton_count; ++index)
    {
        if (skeleton(index).name() == name)
        {
            return index;
        }
    }
    return std::nullopt;
}

auto
AnimationAssetView::name_table() const noexcept -> NameTable
{
    if (m_names == 0)
    {
        return {};
    }
    const std::uint32_t characters = load_little_endian<std::uint32_t>(m_blob, static_cast<std::size_t>(m_names + asset_layout::Names::CHARACTER_BYTES));
    return NameTable{in_place<std::uint32_t>(m_blob, m_names + asset_layout::Names::ENTRIES, std::size_t{m_name_count} * 2),
                     std::span<const char>{reinterpret_cast<const char*>(m_blob.data() + m_name_characters), characters}};
}

auto
AnimationAssetView::clip(std::uint32_t index) const noexcept -> ClipView
{
    // The record's scalars and arrays as typed spans; the clip's, events' and curves' names in NAMES.
    using asset_layout::ClipRecord;
    const std::size_t record = record_at(m_clips, index, ClipRecord::SIZE);
    const auto word = [&](std::size_t field) { return load_little_endian<std::uint32_t>(m_blob, record + field); };
    const auto offset = [&](std::size_t field) { return m_clips + word(field); };
    const NameTable names = name_table();
    return ClipView{ClipView::Parts{
        .name = names.name(word(ClipRecord::NAME)),
        .duration = load_little_endian<float>(m_blob, record + ClipRecord::DURATION),
        .loop = static_cast<LoopMode>(load_little_endian<std::uint8_t>(m_blob, record + ClipRecord::LOOP)),
        .root_motion = static_cast<RootMotionMode>(load_little_endian<std::uint8_t>(m_blob, record + ClipRecord::ROOT_MOTION)),
        .flags = static_cast<ClipFlag>(word(ClipRecord::FLAGS)),
        .skeleton_hash = load_little_endian<std::uint64_t>(m_blob, record + ClipRecord::SKELETON_HASH),
        .joint_count = word(ClipRecord::JOINT_COUNT),
        .morph_target_count = word(ClipRecord::MORPH_TARGET_COUNT),
        .tracks = in_place<ClipTrack>(m_blob, offset(ClipRecord::TRACKS), word(ClipRecord::TRACK_COUNT)),
        .times = in_place<float>(m_blob, offset(ClipRecord::TIMES), word(ClipRecord::TIME_COUNT)),
        .values = in_place<float>(m_blob, offset(ClipRecord::VALUES), word(ClipRecord::VALUE_COUNT)),
        .words = in_place<std::uint16_t>(m_blob, offset(ClipRecord::WORDS), word(ClipRecord::WORD_COUNT)),
        .ranges = in_place<TrackRange>(m_blob, offset(ClipRecord::RANGES), word(ClipRecord::RANGE_COUNT)),
        .events = in_place<ClipEventRecord>(m_blob, offset(ClipRecord::EVENTS), word(ClipRecord::EVENT_COUNT)),
        .curves = in_place<CurveRecord>(m_blob, offset(ClipRecord::CURVES), word(ClipRecord::CURVE_COUNT)),
        .names = names,
        .root_translation_track = word(ClipRecord::ROOT_TRANSLATION_TRACK),
        .root_rotation_track = word(ClipRecord::ROOT_ROTATION_TRACK)}};
}

auto
AnimationAssetView::find_clip(std::string_view name) const noexcept -> std::optional<std::uint32_t>
{
    const NameTable names = name_table();
    for (std::uint32_t index = 0; index < m_clip_count; ++index)
    {
        if (names.name(load_little_endian<std::uint32_t>(m_blob, record_at(m_clips, index, asset_layout::ClipRecord::SIZE) + asset_layout::ClipRecord::NAME)) == name)
        {
            return index;
        }
    }
    return std::nullopt;
}

auto
AnimationAssetView::skin(std::uint32_t index) const noexcept -> SkinView
{
    using asset_layout::SkinRecord;
    const std::size_t record = record_at(m_skins, index, SkinRecord::SIZE);
    const auto word = [&](std::size_t field) { return load_little_endian<std::uint32_t>(m_blob, record + field); };
    return SkinView{SkinView::Parts{.name = name_table().name(word(SkinRecord::NAME)),
                                    .skeleton_hash = load_little_endian<std::uint64_t>(m_blob, record + SkinRecord::SKELETON_HASH),
                                    .joints = in_place<JointIndex>(m_blob, m_skins + word(SkinRecord::JOINTS), word(SkinRecord::JOINT_COUNT)),
                                    .inverse_bind = in_place<AffineMatrix>(m_blob, m_skins + word(SkinRecord::INVERSE_BIND), word(SkinRecord::JOINT_COUNT))}};
}

auto
AnimationAssetView::mesh(std::uint32_t index) const noexcept -> SkinnedMeshView
{
    using asset_layout::MeshRecord;
    const std::size_t record = record_at(m_meshes, index, MeshRecord::SIZE);
    const auto word = [&](std::size_t field) { return load_little_endian<std::uint32_t>(m_blob, record + field); };
    const auto offset = [&](std::size_t field) { return m_meshes + word(field); };
    const std::uint32_t vertices = word(MeshRecord::VERTEX_COUNT);
    const std::size_t skinned = std::size_t{vertices} * word(MeshRecord::INFLUENCES);
    const bool morphed = word(MeshRecord::MORPH_TARGET_COUNT) != 0;
    return SkinnedMeshView{SkinnedMeshView::Parts{
        .name = name_table().name(word(MeshRecord::NAME)),
        .vertex_count = vertices,
        .influences = word(MeshRecord::INFLUENCES),
        .palette_size = word(MeshRecord::PALETTE_SIZE),
        .morph_target_count = word(MeshRecord::MORPH_TARGET_COUNT),
        .positions = in_place<Vector3>(m_blob, offset(MeshRecord::POSITIONS), vertices),
        .normals = in_place<std::uint32_t>(m_blob, offset(MeshRecord::NORMALS), vertices),
        .tangents = in_place<std::uint32_t>(m_blob, offset(MeshRecord::TANGENTS), vertices),
        .uvs = in_place<Vector2>(m_blob, offset(MeshRecord::UVS), (word(MeshRecord::FLAGS) & asset_layout::MESH_HAS_UVS) != 0 ? vertices : 0U),
        .joints = in_place<std::uint8_t>(m_blob, offset(MeshRecord::JOINTS), skinned),
        .weights = in_place<std::uint16_t>(m_blob, offset(MeshRecord::WEIGHTS), skinned),
        .indices = in_place<std::uint32_t>(m_blob, offset(MeshRecord::INDICES), word(MeshRecord::INDEX_COUNT)),
        .morph_offsets = in_place<std::uint32_t>(m_blob, offset(MeshRecord::MORPH_OFFSETS), morphed ? std::size_t{vertices} + 1 : 0U),
        .morph_deltas = in_place<MorphDelta>(m_blob, offset(MeshRecord::MORPH_DELTAS), word(MeshRecord::MORPH_DELTA_COUNT))}};
}

auto
AnimationAssetView::find_mesh(std::string_view name) const noexcept -> std::optional<std::uint32_t>
{
    const NameTable names = name_table();
    for (std::uint32_t index = 0; index < m_mesh_count; ++index)
    {
        if (names.name(load_little_endian<std::uint32_t>(m_blob, record_at(m_meshes, index, asset_layout::MeshRecord::SIZE) + asset_layout::MeshRecord::NAME)) == name)
        {
            return index;
        }
    }
    return std::nullopt;
}

auto
describe_asset_error(const AssetReadError& error) -> std::string
{
    // "<problem> [in <section>[, skeleton i][, joint j]] at byte <offset>[: <detail>] (expected <e>, found <a>)".
    std::string text{to_string(error.problem)};
    if (error.section)
    {
        text += std::format(" in section {}", to_string(*error.section));
    }
    if (error.item)
    {
        text += std::format(", record {}", *error.item);
    }
    if (error.joint)
    {
        text += std::format(", joint {}", *error.joint);
    }
    text += std::format(" at byte {}", error.offset);
    if (!error.detail.empty())
    {
        text += std::format(": {}", error.detail);
    }
    if (error.expected != 0 || error.actual != 0)
    {
        text += std::format(" (expected {}, found {})", error.expected, error.actual);
    }
    if (error.problem == AssetProblem::UNSUPPORTED_VERSION)
    {
        text += std::format("; this reader reads version {}: import the sources again", ANIMATION_ASSET_VERSION_MAJOR);
    }
    return text;
}

auto
AnimationAssetWriter::add_name(std::string_view text) -> std::uint32_t
{
    if (const auto found = std::ranges::find(m_names, text); found != m_names.end())
    {
        return static_cast<std::uint32_t>(found - m_names.begin());
    }
    m_names.emplace_back(text);
    return static_cast<std::uint32_t>(m_names.size() - 1);
}

auto
AnimationAssetWriter::add_skeleton(const SkeletonView& skeleton) -> std::uint32_t
{
    // The arrays copied, the names re-indexed into this asset's NAMES.
    StoredSkeleton stored{.name = add_name(skeleton.name()),
                          .parents = {skeleton.parents().begin(), skeleton.parents().end()},
                          .joint_names = {},
                          .rest_pose = {skeleton.rest_pose().begin(), skeleton.rest_pose().end()},
                          .hash = skeleton.hash()};
    for (std::uint32_t joint = 0; joint < skeleton.joint_count(); ++joint)
    {
        stored.joint_names.push_back({.hash = skeleton.joint_name_hash(static_cast<JointIndex>(joint)),
                                      .name = add_name(skeleton.joint_name(static_cast<JointIndex>(joint)))});
    }
    m_skeletons.push_back(std::move(stored));
    return static_cast<std::uint32_t>(m_skeletons.size() - 1);
}

auto
AnimationAssetWriter::add_clip(std::uint32_t skeleton,
                               const ClipView& clip) -> std::uint32_t
{
    // The skeleton must be the clip's; the arrays copied, the names re-indexed into this asset's NAMES.
    const ClipView::Parts& parts = clip.parts();
    if (skeleton >= m_skeletons.size() || m_skeletons[skeleton].hash != parts.skeleton_hash || m_skeletons[skeleton].parents.size() != parts.joint_count)
    {
        throw AnimationError({.subsystem = AnimationSubsystem::ASSETS,
                              .operation = "AnimationAssetWriter::add_clip",
                              .problems = {std::format("clip '{}' does not animate skeleton {} of the asset", parts.name, skeleton)},
                              .suggestion = "add the skeleton the clip was built for first and pass its index"});
    }
    if (parts.tracks.empty())
    {
        throw AnimationError({.subsystem = AnimationSubsystem::ASSETS,
                              .operation = "AnimationAssetWriter::add_clip",
                              .problems = {std::format("clip '{}' has no track (the reader refuses such clips)", parts.name)},
                              .suggestion = "leave out clips that animate nothing"});
    }
    StoredClip stored{.name = add_name(parts.name),
                      .skeleton = skeleton,
                      .scalars = parts,
                      .tracks = {parts.tracks.begin(), parts.tracks.end()},
                      .times = {parts.times.begin(), parts.times.end()},
                      .values = {parts.values.begin(), parts.values.end()},
                      .words = {parts.words.begin(), parts.words.end()},
                      .ranges = {parts.ranges.begin(), parts.ranges.end()},
                      .events = {parts.events.begin(), parts.events.end()},
                      .curves = {parts.curves.begin(), parts.curves.end()}};
    for (ClipEventRecord& event : stored.events)
    {
        event.name = add_name(parts.names.name(event.name));
    }
    for (CurveRecord& curve : stored.curves)
    {
        curve.name = add_name(parts.names.name(curve.name));
    }
    m_clips.push_back(std::move(stored));
    return static_cast<std::uint32_t>(m_clips.size() - 1);
}

auto
AnimationAssetWriter::add_skin(std::uint32_t skeleton,
                               const SkinView& skin) -> std::uint32_t
{
    const SkinView::Parts& parts = skin.parts();
    if (skeleton >= m_skeletons.size() || m_skeletons[skeleton].hash != parts.skeleton_hash)
    {
        throw AnimationError({.subsystem = AnimationSubsystem::ASSETS,
                              .operation = "AnimationAssetWriter::add_skin",
                              .problems = {std::format("skin '{}' does not bind to skeleton {} of the asset", parts.name, skeleton)},
                              .suggestion = "add the skeleton the skin was built for first and pass its index"});
    }
    m_skins.push_back({.name = add_name(parts.name),
                       .skeleton = skeleton,
                       .skeleton_hash = parts.skeleton_hash,
                       .joints = {parts.joints.begin(), parts.joints.end()},
                       .inverse_bind = {parts.inverse_bind.begin(), parts.inverse_bind.end()}});
    return static_cast<std::uint32_t>(m_skins.size() - 1);
}

auto
AnimationAssetWriter::add_mesh(std::uint32_t skin,
                               const SkinnedMeshView& mesh) -> std::uint32_t
{
    const SkinnedMeshView::Parts& parts = mesh.parts();
    const bool fits = parts.influences == 0 ? skin == NO_SKIN : skin < m_skins.size() && parts.palette_size <= m_skins[skin].joints.size();
    if (!fits)
    {
        throw AnimationError({.subsystem = AnimationSubsystem::ASSETS,
                              .operation = "AnimationAssetWriter::add_mesh",
                              .problems = {std::format("mesh '{}' ({} influences, palette of {}) cannot be bound with skin {}", parts.name, parts.influences,
                                                       parts.palette_size, skin)},
                              .suggestion = "pass NO_SKIN for a static mesh, else the index of the skin it was bound with (added first)"});
    }
    if (parts.indices.size() % 3 != 0)
    {
        throw AnimationError({.subsystem = AnimationSubsystem::ASSETS,
                              .operation = "AnimationAssetWriter::add_mesh",
                              .problems = {std::format("mesh '{}' has {} indices: not whole triangles (the reader refuses it)", parts.name, parts.indices.size())},
                              .suggestion = "triangulate the mesh and drop partial triangles"});
    }
    m_meshes.push_back({.name = add_name(parts.name),
                        .skin = skin,
                        .scalars = parts,
                        .positions = {parts.positions.begin(), parts.positions.end()},
                        .normals = {parts.normals.begin(), parts.normals.end()},
                        .tangents = {parts.tangents.begin(), parts.tangents.end()},
                        .uvs = {parts.uvs.begin(), parts.uvs.end()},
                        .joints = {parts.joints.begin(), parts.joints.end()},
                        .weights = {parts.weights.begin(), parts.weights.end()},
                        .indices = {parts.indices.begin(), parts.indices.end()},
                        .morph_offsets = {parts.morph_offsets.begin(), parts.morph_offsets.end()},
                        .morph_deltas = {parts.morph_deltas.begin(), parts.morph_deltas.end()}});
    return static_cast<std::uint32_t>(m_meshes.size() - 1);
}

void
AnimationAssetWriter::set_source_hash(std::uint64_t hash) noexcept
{
    m_source_hash = hash;
}

void
AnimationAssetWriter::set_importer_version(std::uint32_t version) noexcept
{
    m_importer_version = version;
}

auto
AnimationAssetWriter::write() const -> std::vector<std::byte>
{
    using asset_layout::Header;
    using asset_layout::SectionEntry;

    // The sections' contents, each starting at 0 (offsets inside are from the section's start).
    struct Section
    {
        AnimationAssetSection kind{};
        std::vector<std::byte> bytes{};
    };
    std::vector<Section> sections;
    if (!m_names.empty())
    {
        std::vector<std::byte> bytes;
        std::uint32_t characters = 0;
        append(bytes, static_cast<std::uint32_t>(m_names.size()));
        append(bytes, std::uint32_t{0});
        for (const std::string& text : m_names)
        {
            append(bytes, characters);
            append(bytes, static_cast<std::uint32_t>(text.size()));
            characters += static_cast<std::uint32_t>(text.size());
        }
        put(bytes, asset_layout::Names::CHARACTER_BYTES, characters);
        for (const std::string& text : m_names)
        {
            for (const char character : text)
            {
                bytes.push_back(static_cast<std::byte>(character));
            }
        }
        sections.push_back({.kind = AnimationAssetSection::NAMES, .bytes = std::move(bytes)});
    }
    if (!m_skeletons.empty())
    {
        using asset_layout::SkeletonRecord;
        std::vector<std::byte> bytes;
        append(bytes, static_cast<std::uint32_t>(m_skeletons.size()));
        append(bytes, std::uint32_t{0});
        bytes.resize(asset_layout::Skeletons::RECORDS + m_skeletons.size() * SkeletonRecord::SIZE);
        for (std::size_t item = 0; item < m_skeletons.size(); ++item)
        {
            // The arrays, each aligned, then the record pointing at them.
            const StoredSkeleton& skeleton = m_skeletons[item];
            const std::size_t record = asset_layout::Skeletons::RECORDS + item * SkeletonRecord::SIZE;
            pad(bytes);
            const auto parents = static_cast<std::uint32_t>(bytes.size());
            for (const JointIndex parent : skeleton.parents)
            {
                append(bytes, std::uint16_t{parent});
            }
            pad(bytes);
            const auto joint_names = static_cast<std::uint32_t>(bytes.size());
            for (const JointNameRecord& name : skeleton.joint_names)
            {
                append(bytes, name.hash);
                append(bytes, name.name);
            }
            pad(bytes);
            const auto rest_pose = static_cast<std::uint32_t>(bytes.size());
            for (const SoaJointTransform& group : skeleton.rest_pose)
            {
                for (const std::array<float, SOA_JOINTS>* lane : {&group.translation_x, &group.translation_y, &group.translation_z, &group.rotation_x,
                                                                  &group.rotation_y, &group.rotation_z, &group.rotation_w, &group.scale_x, &group.scale_y,
                                                                  &group.scale_z})
                {
                    for (const float value : *lane)
                    {
                        append(bytes, value);
                    }
                }
            }
            put(bytes, record + SkeletonRecord::JOINT_COUNT, static_cast<std::uint32_t>(skeleton.parents.size()));
            put(bytes, record + SkeletonRecord::NAME, skeleton.name);
            put(bytes, record + SkeletonRecord::PARENTS, parents);
            put(bytes, record + SkeletonRecord::JOINT_NAMES, joint_names);
            put(bytes, record + SkeletonRecord::REST_POSE, rest_pose);
            put(bytes, record + SkeletonRecord::HASH, skeleton.hash);
        }
        sections.push_back({.kind = AnimationAssetSection::SKELETONS, .bytes = std::move(bytes)});
    }

    // Clips, skins and meshes: records first, then each record's arrays (aligned), the record pointing at them.
    const auto vector3 = [](std::vector<std::byte>& bytes, const Vector3& value) {
        append(bytes, value.x);
        append(bytes, value.y);
        append(bytes, value.z);
    };
    const auto array_start = [](std::vector<std::byte>& bytes) {
        pad(bytes);
        return static_cast<std::uint32_t>(bytes.size());
    };
    if (!m_clips.empty())
    {
        using asset_layout::ClipRecord;
        std::vector<std::byte> bytes;
        append(bytes, static_cast<std::uint32_t>(m_clips.size()));
        append(bytes, std::uint32_t{0});
        bytes.resize(asset_layout::Records::RECORDS + m_clips.size() * ClipRecord::SIZE);
        for (std::size_t item = 0; item < m_clips.size(); ++item)
        {
            const StoredClip& clip = m_clips[item];
            const std::size_t record = asset_layout::Records::RECORDS + item * ClipRecord::SIZE;
            const std::uint32_t tracks = array_start(bytes);
            for (const ClipTrack& track : clip.tracks)
            {
                append(bytes, track.target_index);
                append(bytes, static_cast<std::uint8_t>(std::to_underlying(track.target)));
                append(bytes, static_cast<std::uint8_t>(std::to_underlying(track.interpolation)));
                append(bytes, static_cast<std::uint8_t>(std::to_underlying(track.encoding)));
                append(bytes, std::uint8_t{0});
                append(bytes, track.key_count);
                append(bytes, track.first_time);
                append(bytes, track.first_value);
                append(bytes, track.range);
            }
            const std::uint32_t times = array_start(bytes);
            for (const float time : clip.times)
            {
                append(bytes, time);
            }
            const std::uint32_t values = array_start(bytes);
            for (const float value : clip.values)
            {
                append(bytes, value);
            }
            const std::uint32_t words = array_start(bytes);
            for (const std::uint16_t word : clip.words)
            {
                append(bytes, word);
            }
            const std::uint32_t ranges = array_start(bytes);
            for (const TrackRange& range : clip.ranges)
            {
                vector3(bytes, range.minimum);
                vector3(bytes, range.extent);
            }
            const std::uint32_t events = array_start(bytes);
            for (const ClipEventRecord& event : clip.events)
            {
                append(bytes, event.time);
                append(bytes, event.hash);
                append(bytes, event.name);
                append(bytes, event.payload);
            }
            const std::uint32_t curves = array_start(bytes);
            for (const CurveRecord& curve : clip.curves)
            {
                append(bytes, curve.hash);
                append(bytes, curve.name);
            }
            const ClipView::Parts& scalars = clip.scalars;
            put(bytes, record + ClipRecord::NAME, clip.name);
            put(bytes, record + ClipRecord::SKELETON, clip.skeleton);
            put(bytes, record + ClipRecord::DURATION, scalars.duration);
            put(bytes, record + ClipRecord::LOOP, static_cast<std::uint8_t>(std::to_underlying(scalars.loop)));
            put(bytes, record + ClipRecord::ROOT_MOTION, static_cast<std::uint8_t>(std::to_underlying(scalars.root_motion)));
            put(bytes, record + ClipRecord::FLAGS, std::to_underlying(scalars.flags));
            put(bytes, record + ClipRecord::JOINT_COUNT, scalars.joint_count);
            put(bytes, record + ClipRecord::SKELETON_HASH, scalars.skeleton_hash);
            put(bytes, record + ClipRecord::MORPH_TARGET_COUNT, scalars.morph_target_count);
            put(bytes, record + ClipRecord::ROOT_TRANSLATION_TRACK, scalars.root_translation_track);
            put(bytes, record + ClipRecord::ROOT_ROTATION_TRACK, scalars.root_rotation_track);
            put(bytes, record + ClipRecord::TRACKS, tracks);
            put(bytes, record + ClipRecord::TRACK_COUNT, static_cast<std::uint32_t>(clip.tracks.size()));
            put(bytes, record + ClipRecord::TIMES, times);
            put(bytes, record + ClipRecord::TIME_COUNT, static_cast<std::uint32_t>(clip.times.size()));
            put(bytes, record + ClipRecord::VALUES, values);
            put(bytes, record + ClipRecord::VALUE_COUNT, static_cast<std::uint32_t>(clip.values.size()));
            put(bytes, record + ClipRecord::WORDS, words);
            put(bytes, record + ClipRecord::WORD_COUNT, static_cast<std::uint32_t>(clip.words.size()));
            put(bytes, record + ClipRecord::RANGES, ranges);
            put(bytes, record + ClipRecord::RANGE_COUNT, static_cast<std::uint32_t>(clip.ranges.size()));
            put(bytes, record + ClipRecord::EVENTS, events);
            put(bytes, record + ClipRecord::EVENT_COUNT, static_cast<std::uint32_t>(clip.events.size()));
            put(bytes, record + ClipRecord::CURVES, curves);
            put(bytes, record + ClipRecord::CURVE_COUNT, static_cast<std::uint32_t>(clip.curves.size()));
        }
        pad(bytes);
        sections.push_back({.kind = AnimationAssetSection::CLIPS, .bytes = std::move(bytes)});
    }
    if (!m_skins.empty())
    {
        using asset_layout::SkinRecord;
        std::vector<std::byte> bytes;
        append(bytes, static_cast<std::uint32_t>(m_skins.size()));
        append(bytes, std::uint32_t{0});
        bytes.resize(asset_layout::Records::RECORDS + m_skins.size() * SkinRecord::SIZE);
        for (std::size_t item = 0; item < m_skins.size(); ++item)
        {
            const StoredSkin& skin = m_skins[item];
            const std::size_t record = asset_layout::Records::RECORDS + item * SkinRecord::SIZE;
            const std::uint32_t joints = array_start(bytes);
            for (const JointIndex joint : skin.joints)
            {
                append(bytes, std::uint16_t{joint});
            }
            const std::uint32_t inverse_bind = array_start(bytes);
            for (const AffineMatrix& matrix : skin.inverse_bind)
            {
                for (const Vector4& row : matrix.rows)
                {
                    append(bytes, row.x);
                    append(bytes, row.y);
                    append(bytes, row.z);
                    append(bytes, row.w);
                }
            }
            put(bytes, record + SkinRecord::NAME, skin.name);
            put(bytes, record + SkinRecord::SKELETON, skin.skeleton);
            put(bytes, record + SkinRecord::SKELETON_HASH, skin.skeleton_hash);
            put(bytes, record + SkinRecord::JOINT_COUNT, static_cast<std::uint32_t>(skin.joints.size()));
            put(bytes, record + SkinRecord::JOINTS, joints);
            put(bytes, record + SkinRecord::INVERSE_BIND, inverse_bind);
        }
        pad(bytes);
        sections.push_back({.kind = AnimationAssetSection::SKINS, .bytes = std::move(bytes)});
    }
    if (!m_meshes.empty())
    {
        using asset_layout::MeshRecord;
        std::vector<std::byte> bytes;
        append(bytes, static_cast<std::uint32_t>(m_meshes.size()));
        append(bytes, std::uint32_t{0});
        bytes.resize(asset_layout::Records::RECORDS + m_meshes.size() * MeshRecord::SIZE);
        for (std::size_t item = 0; item < m_meshes.size(); ++item)
        {
            const StoredMesh& mesh = m_meshes[item];
            const std::size_t record = asset_layout::Records::RECORDS + item * MeshRecord::SIZE;
            const auto words = [&](const std::vector<std::uint32_t>& values) {
                const std::uint32_t start = array_start(bytes);
                for (const std::uint32_t value : values)
                {
                    append(bytes, value);
                }
                return start;
            };
            const std::uint32_t positions = array_start(bytes);
            for (const Vector3& position : mesh.positions)
            {
                vector3(bytes, position);
            }
            const std::uint32_t normals = words(mesh.normals);
            const std::uint32_t tangents = words(mesh.tangents);
            const std::uint32_t uvs = array_start(bytes);
            for (const Vector2& uv : mesh.uvs)
            {
                append(bytes, uv.x);
                append(bytes, uv.y);
            }
            const std::uint32_t joints = array_start(bytes);
            for (const std::uint8_t joint : mesh.joints)
            {
                append(bytes, joint);
            }
            const std::uint32_t weights = array_start(bytes);
            for (const std::uint16_t weight : mesh.weights)
            {
                append(bytes, weight);
            }
            const std::uint32_t indices = words(mesh.indices);
            const std::uint32_t morph_offsets = words(mesh.morph_offsets);
            const std::uint32_t morph_deltas = array_start(bytes);
            for (const MorphDelta& delta : mesh.morph_deltas)
            {
                append(bytes, delta.target);
                vector3(bytes, delta.position);
                vector3(bytes, delta.normal);
                vector3(bytes, delta.tangent);
            }
            const SkinnedMeshView::Parts& scalars = mesh.scalars;
            put(bytes, record + MeshRecord::NAME, mesh.name);
            put(bytes, record + MeshRecord::SKIN, mesh.skin);
            put(bytes, record + MeshRecord::VERTEX_COUNT, scalars.vertex_count);
            put(bytes, record + MeshRecord::INFLUENCES, scalars.influences);
            put(bytes, record + MeshRecord::PALETTE_SIZE, scalars.palette_size);
            put(bytes, record + MeshRecord::MORPH_TARGET_COUNT, scalars.morph_target_count);
            put(bytes, record + MeshRecord::INDEX_COUNT, static_cast<std::uint32_t>(mesh.indices.size()));
            put(bytes, record + MeshRecord::MORPH_DELTA_COUNT, static_cast<std::uint32_t>(mesh.morph_deltas.size()));
            put(bytes, record + MeshRecord::FLAGS, mesh.uvs.empty() ? 0U : asset_layout::MESH_HAS_UVS);
            put(bytes, record + MeshRecord::POSITIONS, positions);
            put(bytes, record + MeshRecord::NORMALS, normals);
            put(bytes, record + MeshRecord::TANGENTS, tangents);
            put(bytes, record + MeshRecord::UVS, uvs);
            put(bytes, record + MeshRecord::JOINTS, joints);
            put(bytes, record + MeshRecord::WEIGHTS, weights);
            put(bytes, record + MeshRecord::INDICES, indices);
            put(bytes, record + MeshRecord::MORPH_OFFSETS, morph_offsets);
            put(bytes, record + MeshRecord::MORPH_DELTAS, morph_deltas);
        }
        pad(bytes);
        sections.push_back({.kind = AnimationAssetSection::MESHES, .bytes = std::move(bytes)});
    }

    // Header, section table, sections (aligned); checksums last.
    std::vector<std::byte> blob(Header::SIZE + sections.size() * SectionEntry::SIZE);
    pad(blob);
    for (std::size_t index = 0; index < sections.size(); ++index)
    {
        const std::size_t entry = Header::SIZE + index * SectionEntry::SIZE;
        pad(blob);
        const std::size_t offset = blob.size();
        blob.insert(blob.end(), sections[index].bytes.begin(), sections[index].bytes.end());
        put(blob, entry + SectionEntry::KIND, static_cast<std::uint32_t>(std::to_underlying(sections[index].kind)));
        put(blob, entry + SectionEntry::OFFSET, static_cast<std::uint64_t>(offset));
        put(blob, entry + SectionEntry::BYTES, static_cast<std::uint64_t>(sections[index].bytes.size()));
        put(blob, entry + SectionEntry::CHECKSUM, xxhash64(std::span<const std::byte>{blob}.subspan(offset, sections[index].bytes.size())));
    }
    pad(blob);
    for (std::size_t index = 0; index < ANIMATION_ASSET_MAGIC.size(); ++index)
    {
        blob[index] = static_cast<std::byte>(ANIMATION_ASSET_MAGIC[index]);
    }
    put(blob, Header::VERSION_MAJOR, ANIMATION_ASSET_VERSION_MAJOR);
    put(blob, Header::VERSION_MINOR, ANIMATION_ASSET_VERSION_MINOR);
    put(blob, Header::ENDIANNESS, ANIMATION_ASSET_ENDIANNESS_TAG);
    put(blob, Header::SECTION_COUNT, static_cast<std::uint32_t>(sections.size()));
    put(blob, Header::TOTAL_SIZE, static_cast<std::uint64_t>(blob.size()));
    put(blob, Header::SOURCE_HASH, m_source_hash);
    put(blob, Header::IMPORTER_VERSION, m_importer_version);
    put(blob, Header::SECTION_TABLE_OFFSET, static_cast<std::uint32_t>(Header::SIZE));
    put(blob, Header::CHECKSUM, xxhash64(std::span<const std::byte>{blob}.subspan(Header::SIZE)));
    return blob;
}

} // namespace gfx::animation
