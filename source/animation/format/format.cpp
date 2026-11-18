// The run-time half of the `.gfxanim` format: typed spans read in place (the bytes parse() validated become arrays of the
// runtime's types), error descriptions, and the writer.
module gfx.animation.format;

import std;
import gfx.core.binary;
import gfx.core.enums;
import gfx.animation.enums;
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
