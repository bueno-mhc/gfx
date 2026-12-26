// Virtualized geometry as cooked: the head's layout (docs/asset-formats.md "Virtualized geometry"), its writer and checked view,
// page decoding, the CPU traversal, the validator and the binary glTF export.
module;

#include "mesh_codec.hpp"
#include "dgf_codec.hpp"

module gfx.assets.types;

import std;
import gfx.core.enums;
import gfx.core.binary;
import gfx.assets.enums;
import gfx.assets.errors;
import gfx.assets.handles;
import gfx.assets.core;
import gfx.assets.storage;

namespace gfx::assets
{

namespace
{

// Offsets in bytes of the fields shaders read too, from their descriptions (GEOMETRY_GPU_RECORDS: the GLSL is written from
// the same descriptions); the CPU's own fields after them.
[[nodiscard]] consteval auto
offset_of(const GpuRecordLayout& record,
          std::string_view field) -> std::size_t
{
    return record.field(field).byte_offset();
}

/// Whether @p field of @p record is the bits [shift, shift + bits) of its word (what the code below assumes).
[[nodiscard]] consteval auto
packed_as(const GpuRecordLayout& record,
          std::string_view field,
          std::uint32_t shift,
          std::uint32_t bits) -> bool
{
    return record.field(field).shift == shift && record.field(field).bits == bits;
}

// Header fields.
constexpr std::size_t MAGIC = offset_of(GEOMETRY_HEADER_RECORD, "magic");
constexpr std::size_t VERSION = offset_of(GEOMETRY_HEADER_RECORD, "version");
constexpr std::size_t WIDTH = offset_of(GEOMETRY_HEADER_RECORD, "hierarchy_width");
constexpr std::size_t COMPRESSION = offset_of(GEOMETRY_HEADER_RECORD, "compression");
constexpr std::size_t ATTRIBUTES = offset_of(GEOMETRY_HEADER_RECORD, "attributes");
constexpr std::size_t HIERARCHY_DEPTH = offset_of(GEOMETRY_HEADER_RECORD, "hierarchy_depth");
constexpr std::size_t CLUSTER_TRIANGLES = offset_of(GEOMETRY_HEADER_RECORD, "cluster_triangles");
constexpr std::size_t SECTION_COUNT = offset_of(GEOMETRY_HEADER_RECORD, "section_count");
constexpr std::size_t MESH_COUNT = offset_of(GEOMETRY_HEADER_RECORD, "meshes");
constexpr std::size_t NODE_COUNT = offset_of(GEOMETRY_HEADER_RECORD, "nodes");
constexpr std::size_t GROUP_COUNT = offset_of(GEOMETRY_HEADER_RECORD, "groups");
constexpr std::size_t CLUSTER_COUNT = offset_of(GEOMETRY_HEADER_RECORD, "clusters");
constexpr std::size_t PAGE_COUNT = offset_of(GEOMETRY_HEADER_RECORD, "pages");
constexpr std::size_t ROOT_PAGE_COUNT = offset_of(GEOMETRY_HEADER_RECORD, "root_pages");
constexpr std::size_t DEPENDENCY_COUNT = offset_of(GEOMETRY_HEADER_RECORD, "dependencies");
constexpr std::size_t PAGE_BYTES = offset_of(GEOMETRY_HEADER_RECORD, "page_bytes");
constexpr std::size_t ORIGIN = offset_of(GEOMETRY_HEADER_RECORD, "origin");
constexpr std::size_t STEP = offset_of(GEOMETRY_HEADER_RECORD, "step");
static_assert(packed_as(GEOMETRY_HEADER_RECORD, "version", 0, 16) && packed_as(GEOMETRY_HEADER_RECORD, "hierarchy_width", 16, 8)
              && packed_as(GEOMETRY_HEADER_RECORD, "compression", 24, 8) && packed_as(GEOMETRY_HEADER_RECORD, "attributes", 0, 8)
              && packed_as(GEOMETRY_HEADER_RECORD, "hierarchy_depth", 8, 8) && packed_as(GEOMETRY_HEADER_RECORD, "cluster_triangles", 16, 16));
constexpr std::size_t PAGES_GUID_HIGH = 64;
constexpr std::size_t PAGES_GUID_LOW = 72;
constexpr std::size_t PAGES_VARIANT = 80;
constexpr std::size_t CODEC = 84;
constexpr std::size_t HEADER_RESERVED_0 = 85;
constexpr std::size_t PAGES_BYTES = 88;
constexpr std::size_t FOOTER_OFFSET = 96;
constexpr std::size_t HEADER_RESERVED_1 = 104;

// Section table entry fields.
constexpr std::size_t SECTION_KIND = offset_of(GEOMETRY_SECTION_RECORD, "kind");
constexpr std::size_t SECTION_FLAGS = offset_of(GEOMETRY_SECTION_RECORD, "flags");
constexpr std::size_t SECTION_OFFSET = offset_of(GEOMETRY_SECTION_RECORD, "offset");
constexpr std::size_t SECTION_SIZE = offset_of(GEOMETRY_SECTION_RECORD, "bytes");
constexpr std::uint32_t SECTION_REQUIRED = 1;
constexpr std::uint32_t MAXIMUM_SECTIONS = 16;
constexpr std::uint32_t KNOWN_SECTIONS = 7;

// Mesh record fields.
constexpr std::size_t MESH_ROOT_NODE = offset_of(GEOMETRY_MESH_RECORD, "root_node");
constexpr std::size_t MESH_MATERIAL = offset_of(GEOMETRY_MESH_RECORD, "material");
constexpr std::size_t MESH_TRIANGLES = offset_of(GEOMETRY_MESH_RECORD, "triangles");
constexpr std::size_t MESH_FINEST_CLUSTERS = offset_of(GEOMETRY_MESH_RECORD, "finest_clusters");
constexpr std::size_t MESH_GROUPS = offset_of(GEOMETRY_MESH_RECORD, "groups");
constexpr std::size_t MESH_CLUSTERS = offset_of(GEOMETRY_MESH_RECORD, "clusters");
constexpr std::size_t MESH_LEVELS = offset_of(GEOMETRY_MESH_RECORD, "levels");
constexpr std::size_t MESH_MINIMUM = offset_of(GEOMETRY_MESH_RECORD, "minimum");
constexpr std::size_t MESH_MAXIMUM = offset_of(GEOMETRY_MESH_RECORD, "maximum");

// Node frame fields (then a 16-byte child record per slot: qx | qy << 16, qz | qr << 16, code | count << 16 | kind << 24, index).
constexpr std::size_t FRAME_ORIGIN = offset_of(GEOMETRY_NODE_FRAME_RECORD, "origin");
constexpr std::size_t FRAME_SCALE = offset_of(GEOMETRY_NODE_FRAME_RECORD, "scale");
constexpr std::size_t CHILD_CENTER_XY = GEOMETRY_NODE_CHILD_RECORD.field("x").offset;
constexpr std::size_t CHILD_CENTER_Z_RADIUS = GEOMETRY_NODE_CHILD_RECORD.field("z").offset;
constexpr std::size_t CHILD_PACKED = GEOMETRY_NODE_CHILD_RECORD.field("error_code").offset;
constexpr std::size_t CHILD_INDEX = offset_of(GEOMETRY_NODE_CHILD_RECORD, "index");
static_assert(packed_as(GEOMETRY_NODE_CHILD_RECORD, "x", 0, 16) && packed_as(GEOMETRY_NODE_CHILD_RECORD, "y", 16, 16)
              && packed_as(GEOMETRY_NODE_CHILD_RECORD, "z", 0, 16) && packed_as(GEOMETRY_NODE_CHILD_RECORD, "radius", 16, 16)
              && packed_as(GEOMETRY_NODE_CHILD_RECORD, "error_code", 0, 16) && packed_as(GEOMETRY_NODE_CHILD_RECORD, "count", 16, 8)
              && packed_as(GEOMETRY_NODE_CHILD_RECORD, "kind", 24, 8) && GEOMETRY_NODE_CHILD_RECORD.field("y").offset == CHILD_CENTER_XY
              && GEOMETRY_NODE_CHILD_RECORD.field("radius").offset == CHILD_CENTER_Z_RADIUS
              && GEOMETRY_NODE_CHILD_RECORD.field("count").offset == CHILD_PACKED && GEOMETRY_NODE_CHILD_RECORD.field("kind").offset == CHILD_PACKED);

// Group record fields.
constexpr std::size_t GROUP_CENTER = offset_of(GEOMETRY_GROUP_RECORD, "center");
constexpr std::size_t GROUP_RADIUS = offset_of(GEOMETRY_GROUP_RECORD, "radius");
constexpr std::size_t GROUP_ERROR = offset_of(GEOMETRY_GROUP_RECORD, "error");
constexpr std::size_t GROUP_FIRST_CLUSTER = offset_of(GEOMETRY_GROUP_RECORD, "first_cluster");
constexpr std::size_t GROUP_PAGE = offset_of(GEOMETRY_GROUP_RECORD, "page");
constexpr std::size_t GROUP_COUNTS = GEOMETRY_GROUP_RECORD.field("cluster_count").offset; // cluster count u8, level u8, mesh u16
static_assert(packed_as(GEOMETRY_GROUP_RECORD, "cluster_count", 0, 8) && packed_as(GEOMETRY_GROUP_RECORD, "level", 8, 8)
              && packed_as(GEOMETRY_GROUP_RECORD, "mesh", 16, 16) && GEOMETRY_GROUP_RECORD.field("level").offset == GROUP_COUNTS
              && GEOMETRY_GROUP_RECORD.field("mesh").offset == GROUP_COUNTS);

// Cluster record fields.
constexpr std::size_t CLUSTER_CENTER = offset_of(GEOMETRY_CLUSTER_RECORD, "center");
constexpr std::size_t CLUSTER_RADIUS = offset_of(GEOMETRY_CLUSTER_RECORD, "radius");
constexpr std::size_t CLUSTER_REFINED = offset_of(GEOMETRY_CLUSTER_RECORD, "refined");
constexpr std::size_t CLUSTER_GROUP = offset_of(GEOMETRY_CLUSTER_RECORD, "group");
constexpr std::size_t CLUSTER_TRIANGLE_COUNT = offset_of(GEOMETRY_CLUSTER_RECORD, "triangles");
constexpr std::size_t CLUSTER_VERTEX_COUNT = offset_of(GEOMETRY_CLUSTER_RECORD, "vertices");
constexpr std::size_t CLUSTER_CONE = offset_of(GEOMETRY_CLUSTER_RECORD, "cone");
static_assert(packed_as(GEOMETRY_CLUSTER_RECORD, "triangles", 0, 16) && packed_as(GEOMETRY_CLUSTER_RECORD, "vertices", 16, 16));

// Page record fields (the offset is a 64-bit value in two words).
constexpr std::size_t PAGE_OFFSET = offset_of(GEOMETRY_PAGE_RECORD, "offset_low");
constexpr std::size_t PAGE_STORED = offset_of(GEOMETRY_PAGE_RECORD, "stored");
constexpr std::size_t PAGE_ENCODED = offset_of(GEOMETRY_PAGE_RECORD, "encoded");
constexpr std::size_t PAGE_DECODED = offset_of(GEOMETRY_PAGE_RECORD, "decoded");
constexpr std::size_t PAGE_CHECKSUM = offset_of(GEOMETRY_PAGE_RECORD, "checksum");
constexpr std::size_t PAGE_FIRST_GROUP = offset_of(GEOMETRY_PAGE_RECORD, "first_group");
constexpr std::size_t PAGE_GROUP_COUNT = offset_of(GEOMETRY_PAGE_RECORD, "group_count");
constexpr std::size_t PAGE_FIRST_CLUSTER = offset_of(GEOMETRY_PAGE_RECORD, "first_cluster");
constexpr std::size_t PAGE_CLUSTER_COUNT = offset_of(GEOMETRY_PAGE_RECORD, "cluster_count");
constexpr std::size_t PAGE_FIRST_DEPENDENCY = offset_of(GEOMETRY_PAGE_RECORD, "first_dependency");
constexpr std::size_t PAGE_DEPENDENCY_COUNT = offset_of(GEOMETRY_PAGE_RECORD, "dependency_count");
static_assert(offset_of(GEOMETRY_PAGE_RECORD, "offset_high") == PAGE_OFFSET + 4);

// Decoded page fields (the pool's layout).
constexpr std::size_t DECODED_CLUSTERS = offset_of(GEOMETRY_DECODED_PAGE_RECORD, "clusters");
constexpr std::size_t DECODED_VERTICES = offset_of(GEOMETRY_DECODED_PAGE_RECORD, "vertices");
constexpr std::size_t DECODED_TRIANGLES = offset_of(GEOMETRY_DECODED_PAGE_RECORD, "triangles");
constexpr std::size_t DECODED_STRIDE = offset_of(GEOMETRY_DECODED_PAGE_RECORD, "stride");
constexpr std::size_t DECODED_FIRST_VERTEX = offset_of(GEOMETRY_DECODED_CLUSTER_RECORD, "first_vertex");
constexpr std::size_t DECODED_CLUSTER_VERTICES = offset_of(GEOMETRY_DECODED_CLUSTER_RECORD, "vertices");
constexpr std::size_t DECODED_FIRST_TRIANGLE = offset_of(GEOMETRY_DECODED_CLUSTER_RECORD, "first_triangle");
constexpr std::size_t DECODED_CLUSTER_TRIANGLES = offset_of(GEOMETRY_DECODED_CLUSTER_RECORD, "triangles");

// Encoded page fields (GeometryCodec::MESHOPTIMIZER): clusters u32, vertices u32, triangles u32, encoded vertex bytes u32, then
// a {vertices u16, triangles u16} per cluster, the encoded vertices, the encoded indices (page-wide, three per triangle).
constexpr std::size_t ENCODED_HEADER_BYTES = 16;
constexpr std::size_t ENCODED_CLUSTER_BYTES = 4;

// Encoded page fields (GeometryCodec::DGF): clusters, vertices, triangles, blocks, vertex-table bytes, attribute stream bytes,
// fallback vertex stream bytes, fallback index stream bytes (u32 each), then a {vertices u16, triangles u16, blocks u16 (0: in
// the fallback streams), 0 u16} per cluster, the blocks, the vertex tables (a cluster vertex per block vertex), the attribute
// stream (every vertex's attribute words), the fallback vertex stream (u32 grid coordinates) and index stream (indices into it).
constexpr std::size_t DGF_HEADER_BYTES = 32;
constexpr std::size_t DGF_CLUSTER_BYTES = 8;

/// The smallest encoded page of @p clusters clusters a codec makes (its header and cluster table).
[[nodiscard]] constexpr auto
encoded_minimum(GeometryCodec codec,
                std::uint64_t clusters) noexcept -> std::uint64_t
{
    return codec == GeometryCodec::DGF ? DGF_HEADER_BYTES + DGF_CLUSTER_BYTES * clusters : ENCODED_HEADER_BYTES + ENCODED_CLUSTER_BYTES * clusters;
}

/// The scratch read_geometry_page() uses for a page: its encoded bytes (decompressed), then the page-wide indices (a
/// meshoptimizer page), or the attribute words, the fallback clusters' grid coordinates and indices (a DGF page).
[[nodiscard]] constexpr auto
page_scratch_bytes(GeometryCodec codec,
                   std::uint64_t encoded,
                   std::uint64_t vertices,
                   std::uint64_t triangles,
                   std::uint32_t stride) noexcept -> std::uint64_t
{
    if (codec == GeometryCodec::DGF)
    {
        return align_up(encoded, 16) + align_up(std::uint64_t{stride - 12U} * vertices, 16) + align_up(12U * vertices, 16) + 12U * triangles;
    }
    return align_up(encoded, 16) + 12U * triangles;
}

// Trailer fields.
constexpr std::size_t TRAILER_FOOTER_OFFSET = 0;
constexpr std::size_t TRAILER_FOOTER_BYTES = 8;
constexpr std::size_t TRAILER_CHECKSUM = 12;
constexpr std::size_t TRAILER_MAGIC = 16;

template<class Value>
[[nodiscard]] auto
load(std::span<const std::byte> bytes,
     std::size_t offset) noexcept -> Value
{
    return load_little_endian<Value>(bytes, offset);
}

[[nodiscard]] auto
corrupt(std::string_view message) noexcept -> std::unexpected<AssetError>
{
    return std::unexpected(AssetError{.code = AssetErrorCode::CORRUPT, .message = message});
}

[[nodiscard]] auto
finite(float value) noexcept -> bool
{
    return std::isfinite(value);
}

[[nodiscard]] auto
finite_sphere(const GeometrySphere& sphere) noexcept -> bool
{
    return finite(sphere.center[0]) && finite(sphere.center[1]) && finite(sphere.center[2]) && finite(sphere.radius) && sphere.radius >= 0.0F;
}

[[nodiscard]] auto
load_vector(std::span<const std::byte> bytes,
            std::size_t offset) noexcept -> std::array<float, 3>
{
    return {load<float>(bytes, offset), load<float>(bytes, offset + 4), load<float>(bytes, offset + 8)};
}

void
store_vector(std::span<std::byte> bytes,
             std::size_t offset,
             const std::array<float, 3>& vector) noexcept
{
    store_little_endian(bytes, offset, vector[0]);
    store_little_endian(bytes, offset + 4, vector[1]);
    store_little_endian(bytes, offset + 8, vector[2]);
}

/// Whether bit @p page of @p resident is set (every page is resident when it is empty).
[[nodiscard]] auto
resident_page(std::span<const std::uint64_t> resident,
              std::uint32_t page) noexcept -> bool
{
    if (resident.empty())
    {
        return true;
    }
    const std::size_t word = page / 64U;
    return word < resident.size() && ((resident[word] >> (page % 64U)) & 1U) != 0;
}

/// The exact distance between two points (double).
[[nodiscard]] auto
distance(const std::array<float, 3>& first,
         const std::array<float, 3>& second) noexcept -> double
{
    const double x = static_cast<double>(first[0]) - static_cast<double>(second[0]);
    const double y = static_cast<double>(first[1]) - static_cast<double>(second[1]);
    const double z = static_cast<double>(first[2]) - static_cast<double>(second[2]);
    return std::sqrt(x * x + y * y + z * z);
}

/// Whether @p outer contains @p inner (exactly, in double).
[[nodiscard]] auto
contains(const GeometrySphere& outer,
         const GeometrySphere& inner) noexcept -> bool
{
    return distance(outer.center, inner.center) + static_cast<double>(inner.radius) <= static_cast<double>(outer.radius);
}

/// An octahedral snorm16 × 2 word decoded to a unit vector.
[[nodiscard]] auto
octahedral_vector(std::uint32_t word) noexcept -> std::array<float, 3>
{
    const float x = std::max(static_cast<float>(static_cast<std::int16_t>(word & 0xFFFFU)) / 32767.0F, -1.0F);
    const float y = std::max(static_cast<float>(static_cast<std::int16_t>(word >> 16U)) / 32767.0F, -1.0F);
    float z = 1.0F - std::abs(x) - std::abs(y);
    float u = x;
    float v = y;
    if (z < 0.0F)
    {
        u = (1.0F - std::abs(y)) * (x >= 0.0F ? 1.0F : -1.0F);
        v = (1.0F - std::abs(x)) * (y >= 0.0F ? 1.0F : -1.0F);
        z = -z;
    }
    const float length = std::sqrt(u * u + v * v + z * z);
    return length > 0.0F ? std::array{u / length, v / length, z / length} : std::array{0.0F, 0.0F, 1.0F};
}

/// A float16 × 2 word decoded.
[[nodiscard]] auto
half_pair(std::uint32_t word) noexcept -> std::array<float, 2>
{
    return {static_cast<float>(std::bit_cast<std::float16_t>(static_cast<std::uint16_t>(word & 0xFFFFU))),
            static_cast<float>(std::bit_cast<std::float16_t>(static_cast<std::uint16_t>(word >> 16U)))};
}

} // namespace

// =================================================================================================
// Decisions, positions, error codes
// =================================================================================================

auto
geometry_lod_ok(const GeometrySphere& sphere,
                float error,
                const GeometryLodView& view) noexcept -> bool
{
    // t ≤ max(d − r, near) as t ≤ near or (t + r)² ≤ d² (t > near ≥ 0 makes both sides non-negative): adds, multiplies and
    // comparisons only, each correctly rounded on the CPU and on the GPU (no contraction: -ffp-contract=off here, `precise`
    // there), in the same order.
    const float threshold = error * view.lod_scale;
    if (!(threshold < std::numeric_limits<float>::infinity()))
    {
        return false; // an infinite error (or one whose threshold overflows) is never small enough, even infinitely far
    }
    if (threshold <= view.near_distance)
    {
        return true;
    }
    const float x = sphere.center[0] - view.camera[0];
    const float y = sphere.center[1] - view.camera[1];
    const float z = sphere.center[2] - view.camera[2];
    const float squared = (x * x + y * y) + z * z;
    const float reach = threshold + sphere.radius;
    return reach * reach <= squared;
}

auto
geometry_position(float origin,
                  float step,
                  std::uint32_t quantized) noexcept -> float
{
    return static_cast<float>(std::fma(static_cast<double>(quantized), static_cast<double>(step), static_cast<double>(origin)));
}

auto
geometry_error_value(std::uint32_t code) noexcept -> float
{
    if (code == 0)
    {
        return 0.0F;
    }
    if (code >= GEOMETRY_ERROR_INFINITE)
    {
        return std::numeric_limits<float>::infinity();
    }
    // A mantissa of [1, 2) rounded once, scaled by an exact power of two (subnormal results rounded once more).
    const auto mantissa = static_cast<float>(std::exp2(static_cast<double>(code % GEOMETRY_ERROR_STEPS) / GEOMETRY_ERROR_STEPS));
    return std::ldexp(mantissa, static_cast<int>(code / GEOMETRY_ERROR_STEPS) - static_cast<int>(GEOMETRY_ERROR_OFFSET));
}

auto
geometry_error_code(float error) noexcept -> std::uint32_t
{
    if (!(error > 0.0F))
    {
        return 0;
    }
    if (!std::isfinite(error))
    {
        return GEOMETRY_ERROR_INFINITE;
    }
    // Rounded up on the scale, one step more (a GPU's exp2 may be a little low), then checked against the decoder.
    const double position = (std::log2(static_cast<double>(error)) + GEOMETRY_ERROR_OFFSET) * GEOMETRY_ERROR_STEPS;
    double code = std::ceil(std::max(position, 0.0)) + 1.0;
    if (code >= GEOMETRY_ERROR_INFINITE)
    {
        return GEOMETRY_ERROR_INFINITE;
    }
    auto result = static_cast<std::uint32_t>(code);
    while (result < GEOMETRY_ERROR_INFINITE && geometry_error_value(result) < error)
    {
        ++result;
    }
    return result;
}

auto
geometry_child_sphere(const std::array<float, 3>& origin,
                      float scale,
                      const std::array<std::uint32_t, 3>& center,
                      std::uint32_t radius) noexcept -> GeometrySphere
{
    GeometrySphere sphere{};
    for (std::size_t axis = 0; axis < 3; ++axis)
    {
        sphere.center[axis] = origin[axis] + static_cast<float>(center[axis]) * scale;
    }
    sphere.radius = static_cast<float>(radius) * scale;
    return sphere;
}

// =================================================================================================
// Writer
// =================================================================================================

auto
write_geometry_head(const GeometryHeadDescription& description) -> std::expected<std::vector<std::byte>, AssetError>
{
    const auto refused = [](std::string_view message) { return std::unexpected(AssetError{.code = AssetErrorCode::DECODE_FAILED, .message = message}); };
    if (description.hierarchy_width < 2 || description.hierarchy_width > MAXIMUM_GEOMETRY_HIERARCHY_WIDTH)
    {
        return refused("a virtualized geometry's hierarchy width is out of range");
    }
    if (std::to_underlying(description.codec) > std::to_underlying(GeometryCodec::DGF))
    {
        return refused("a virtualized geometry's codec is unknown");
    }
    const std::uint32_t node_bytes = GEOMETRY_NODE_ENTRY_BYTES * (1U + description.hierarchy_width);
    if (description.nodes.size() % node_bytes != 0 || description.meshes.empty() || description.groups.empty() || description.clusters.empty()
        || description.pages_records.empty() || description.root_page_count == 0 || description.root_page_count > description.pages_records.size())
    {
        return refused("a virtualized geometry's description is inconsistent");
    }

    // Sections, each at a GEOMETRY_SECTION_ALIGNMENT boundary after the header and the section table.
    const std::array<std::uint64_t, KNOWN_SECTIONS> sizes{
        description.meshes.size() * std::uint64_t{GEOMETRY_MESH_BYTES},
        description.nodes.size(),
        description.groups.size() * std::uint64_t{GEOMETRY_GROUP_BYTES},
        description.clusters.size() * std::uint64_t{GEOMETRY_CLUSTER_BYTES},
        description.pages_records.size() * std::uint64_t{GEOMETRY_PAGE_RECORD_BYTES},
        description.dependencies.size() * std::uint64_t{4},
        description.root_pages.size()};
    std::array<std::uint64_t, KNOWN_SECTIONS> offsets{};
    std::uint64_t end = GEOMETRY_HEADER_BYTES + std::uint64_t{KNOWN_SECTIONS} * GEOMETRY_SECTION_ENTRY_BYTES;
    for (std::size_t section = 0; section < KNOWN_SECTIONS; ++section)
    {
        offsets[section] = align_up(end, GEOMETRY_SECTION_ALIGNMENT);
        end = offsets[section] + sizes[section];
    }
    if (end > std::numeric_limits<std::uint32_t>::max())
    {
        return refused("a virtualized geometry's head is larger than 4 GiB");
    }
    std::vector<std::byte> head(static_cast<std::size_t>(end));
    const std::span<std::byte> out{head};

    // The header.
    std::ranges::copy(std::as_bytes(std::span{GEOMETRY_MAGIC}), out.begin());
    store_little_endian(out, VERSION, GEOMETRY_FORMAT_VERSION);
    store_little_endian(out, WIDTH, static_cast<std::uint8_t>(description.hierarchy_width));
    store_little_endian(out, COMPRESSION, std::to_underlying(description.compression));
    store_little_endian(out, ATTRIBUTES, std::to_underlying(description.attributes));
    store_little_endian(out, HIERARCHY_DEPTH, static_cast<std::uint8_t>(description.hierarchy_depth));
    store_little_endian(out, CLUSTER_TRIANGLES, static_cast<std::uint16_t>(description.cluster_triangles));
    store_little_endian(out, SECTION_COUNT, KNOWN_SECTIONS);
    store_little_endian(out, MESH_COUNT, static_cast<std::uint32_t>(description.meshes.size()));
    store_little_endian(out, NODE_COUNT, static_cast<std::uint32_t>(description.nodes.size() / node_bytes));
    store_little_endian(out, GROUP_COUNT, static_cast<std::uint32_t>(description.groups.size()));
    store_little_endian(out, CLUSTER_COUNT, static_cast<std::uint32_t>(description.clusters.size()));
    store_little_endian(out, PAGE_COUNT, static_cast<std::uint32_t>(description.pages_records.size()));
    store_little_endian(out, ROOT_PAGE_COUNT, description.root_page_count);
    store_little_endian(out, DEPENDENCY_COUNT, static_cast<std::uint32_t>(description.dependencies.size()));
    store_little_endian(out, PAGE_BYTES, description.page_bytes);
    store_vector(out, ORIGIN, description.origin);
    store_little_endian(out, STEP, description.step);
    store_little_endian(out, PAGES_GUID_HIGH, description.pages.guid.high());
    store_little_endian(out, PAGES_GUID_LOW, description.pages.guid.low());
    store_little_endian(out, PAGES_VARIANT, description.pages.variant);
    store_little_endian(out, CODEC, std::to_underlying(description.codec));
    store_little_endian(out, PAGES_BYTES, description.pages_bytes);
    store_little_endian(out, FOOTER_OFFSET, description.footer_offset);

    // The section table.
    for (std::uint32_t section = 0; section < KNOWN_SECTIONS; ++section)
    {
        const std::size_t entry = GEOMETRY_HEADER_BYTES + std::size_t{section} * GEOMETRY_SECTION_ENTRY_BYTES;
        store_little_endian(out, entry + SECTION_KIND, section);
        store_little_endian(out, entry + SECTION_FLAGS, SECTION_REQUIRED);
        store_little_endian(out, entry + SECTION_OFFSET, static_cast<std::uint32_t>(offsets[section]));
        store_little_endian(out, entry + SECTION_SIZE, static_cast<std::uint32_t>(sizes[section]));
    }

    // Meshes.
    for (std::size_t index = 0; index < description.meshes.size(); ++index)
    {
        const GeometryMesh& mesh = description.meshes[index];
        const std::size_t at = static_cast<std::size_t>(offsets[0]) + index * GEOMETRY_MESH_BYTES;
        store_little_endian(out, at + MESH_ROOT_NODE, mesh.root_node);
        store_little_endian(out, at + MESH_MATERIAL, mesh.material);
        store_little_endian(out, at + MESH_TRIANGLES, mesh.triangles);
        store_little_endian(out, at + MESH_FINEST_CLUSTERS, mesh.finest_clusters);
        store_little_endian(out, at + MESH_GROUPS, mesh.groups);
        store_little_endian(out, at + MESH_CLUSTERS, mesh.clusters);
        store_little_endian(out, at + MESH_LEVELS, mesh.levels);
        store_vector(out, at + MESH_MINIMUM, mesh.minimum);
        store_vector(out, at + MESH_MAXIMUM, mesh.maximum);
    }

    // Nodes as they are.
    std::ranges::copy(description.nodes, head.begin() + static_cast<std::ptrdiff_t>(offsets[1]));

    // Groups.
    for (std::size_t index = 0; index < description.groups.size(); ++index)
    {
        const GeometryGroup& group = description.groups[index];
        if (group.cluster_count > MAXIMUM_GEOMETRY_GROUP_CLUSTERS || group.level > MAXIMUM_GEOMETRY_LEVELS || group.mesh > MAXIMUM_GEOMETRY_MESHES)
        {
            return refused("a virtualized geometry's group is out of range");
        }
        const std::size_t at = static_cast<std::size_t>(offsets[2]) + index * GEOMETRY_GROUP_BYTES;
        store_vector(out, at + GROUP_CENTER, group.sphere.center);
        store_little_endian(out, at + GROUP_RADIUS, group.sphere.radius);
        store_little_endian(out, at + GROUP_ERROR, group.error);
        store_little_endian(out, at + GROUP_FIRST_CLUSTER, group.first_cluster);
        store_little_endian(out, at + GROUP_PAGE, group.page);
        store_little_endian(out, at + GROUP_COUNTS, group.cluster_count | group.level << 8U | group.mesh << 16U);
    }

    // Clusters.
    for (std::size_t index = 0; index < description.clusters.size(); ++index)
    {
        const GeometryCluster& cluster = description.clusters[index];
        if (cluster.triangles > MAXIMUM_GEOMETRY_CLUSTER_TRIANGLES || cluster.vertices > MAXIMUM_GEOMETRY_CLUSTER_TRIANGLES)
        {
            return refused("a virtualized geometry's cluster is out of range");
        }
        const std::size_t at = static_cast<std::size_t>(offsets[3]) + index * GEOMETRY_CLUSTER_BYTES;
        store_vector(out, at + CLUSTER_CENTER, cluster.sphere.center);
        store_little_endian(out, at + CLUSTER_RADIUS, cluster.sphere.radius);
        store_little_endian(out, at + CLUSTER_REFINED, cluster.refined);
        store_little_endian(out, at + CLUSTER_GROUP, cluster.group);
        store_little_endian(out, at + CLUSTER_TRIANGLE_COUNT, static_cast<std::uint16_t>(cluster.triangles));
        store_little_endian(out, at + CLUSTER_VERTEX_COUNT, static_cast<std::uint16_t>(cluster.vertices));
        store_little_endian(out, at + CLUSTER_CONE, cluster.cone);
    }

    // Pages and their dependencies.
    for (std::size_t index = 0; index < description.pages_records.size(); ++index)
    {
        const GeometryPage& page = description.pages_records[index];
        const std::size_t at = static_cast<std::size_t>(offsets[4]) + index * GEOMETRY_PAGE_RECORD_BYTES;
        store_little_endian(out, at + PAGE_OFFSET, page.offset);
        store_little_endian(out, at + PAGE_STORED, page.stored);
        store_little_endian(out, at + PAGE_ENCODED, page.encoded);
        store_little_endian(out, at + PAGE_DECODED, page.decoded);
        store_little_endian(out, at + PAGE_CHECKSUM, page.checksum);
        store_little_endian(out, at + PAGE_FIRST_GROUP, page.first_group);
        store_little_endian(out, at + PAGE_GROUP_COUNT, page.group_count);
        store_little_endian(out, at + PAGE_FIRST_CLUSTER, page.first_cluster);
        store_little_endian(out, at + PAGE_CLUSTER_COUNT, page.cluster_count);
        store_little_endian(out, at + PAGE_FIRST_DEPENDENCY, page.first_dependency);
        store_little_endian(out, at + PAGE_DEPENDENCY_COUNT, page.dependency_count);
    }
    for (std::size_t index = 0; index < description.dependencies.size(); ++index)
    {
        store_little_endian(out, static_cast<std::size_t>(offsets[5]) + index * 4U, description.dependencies[index]);
    }
    std::ranges::copy(description.root_pages, head.begin() + static_cast<std::ptrdiff_t>(offsets[6]));

    // What the writer wrote must be what the reader accepts.
    if (!GeometryView::parse(head))
    {
        return refused("a virtualized geometry's description is inconsistent");
    }
    return head;
}

auto
geometry_trailer(std::uint64_t footer_offset,
                 std::uint32_t footer_bytes,
                 std::uint32_t checksum) -> std::array<std::byte, GEOMETRY_TRAILER_BYTES>
{
    std::array<std::byte, GEOMETRY_TRAILER_BYTES> trailer{};
    const std::span<std::byte> out{trailer};
    store_little_endian(out, TRAILER_FOOTER_OFFSET, footer_offset);
    store_little_endian(out, TRAILER_FOOTER_BYTES, footer_bytes);
    store_little_endian(out, TRAILER_CHECKSUM, checksum);
    std::ranges::copy(std::as_bytes(std::span{GEOMETRY_FOOTER_MAGIC}), trailer.begin() + TRAILER_MAGIC);
    return trailer;
}

// =================================================================================================
// View
// =================================================================================================

auto
GeometryView::parse(std::span<const std::byte> head) noexcept -> std::expected<GeometryView, AssetError>
{
    // The header.
    if (head.size() < GEOMETRY_HEADER_BYTES)
    {
        return corrupt("a virtualized geometry's head is shorter than its header");
    }
    if (!std::ranges::equal(head.first(4), std::as_bytes(std::span{GEOMETRY_MAGIC})))
    {
        return corrupt("not a virtualized geometry (magic)");
    }
    const auto version = load<std::uint16_t>(head, VERSION);
    if (version == 0)
    {
        return corrupt("a virtualized geometry's version is 0");
    }
    if (version > GEOMETRY_FORMAT_VERSION)
    {
        return std::unexpected(AssetError{.code = AssetErrorCode::DECODE_FAILED, .message = "a virtualized geometry of a newer format version"});
    }
    GeometryView view{};
    view.m_width = load<std::uint8_t>(head, WIDTH);
    const auto compression = load<std::uint8_t>(head, COMPRESSION);
    const auto attributes = load<std::uint8_t>(head, ATTRIBUTES);
    view.m_hierarchy_depth = load<std::uint8_t>(head, HIERARCHY_DEPTH);
    view.m_cluster_triangles = load<std::uint16_t>(head, CLUSTER_TRIANGLES);
    const auto section_count = load<std::uint32_t>(head, SECTION_COUNT);
    view.m_mesh_count = load<std::uint32_t>(head, MESH_COUNT);
    view.m_node_count = load<std::uint32_t>(head, NODE_COUNT);
    view.m_group_count = load<std::uint32_t>(head, GROUP_COUNT);
    view.m_cluster_count = load<std::uint32_t>(head, CLUSTER_COUNT);
    view.m_page_count = load<std::uint32_t>(head, PAGE_COUNT);
    view.m_root_page_count = load<std::uint32_t>(head, ROOT_PAGE_COUNT);
    view.m_dependency_count = load<std::uint32_t>(head, DEPENDENCY_COUNT);
    view.m_page_bytes = load<std::uint32_t>(head, PAGE_BYTES);
    view.m_origin = load_vector(head, ORIGIN);
    view.m_step = load<float>(head, STEP);
    view.m_pages = AssetKey{.guid = AssetGuid{load<std::uint64_t>(head, PAGES_GUID_HIGH), load<std::uint64_t>(head, PAGES_GUID_LOW)},
                            .variant = load<std::uint32_t>(head, PAGES_VARIANT)};
    view.m_pages_bytes = load<std::uint64_t>(head, PAGES_BYTES);
    view.m_footer_offset = load<std::uint64_t>(head, FOOTER_OFFSET);
    if (view.m_width < 2 || view.m_width > MAXIMUM_GEOMETRY_HIERARCHY_WIDTH || compression > std::to_underlying(CompressionKind::LZ4) || attributes > 3U
        || view.m_hierarchy_depth == 0 || view.m_hierarchy_depth > MAXIMUM_GEOMETRY_HIERARCHY_DEPTH)
    {
        return corrupt("a virtualized geometry's width, compression, attributes or hierarchy depth is out of range");
    }
    view.m_compression = static_cast<CompressionKind>(compression);
    view.m_attributes = static_cast<GeometryAttribute>(attributes);
    if (view.m_cluster_triangles < MINIMUM_GEOMETRY_CLUSTER_TRIANGLES || view.m_cluster_triangles > MAXIMUM_GEOMETRY_CLUSTER_TRIANGLES
        || view.m_page_bytes < MINIMUM_GEOMETRY_PAGE_BYTES || view.m_page_bytes > MAXIMUM_GEOMETRY_PAGE_BYTES || !finite(view.m_origin[0])
        || !finite(view.m_origin[1]) || !finite(view.m_origin[2]) || !finite(view.m_step) || !(view.m_step > 0.0F))
    {
        return corrupt("a virtualized geometry's cluster size, page size or position grid is out of range");
    }
    const auto codec = load<std::uint8_t>(head, CODEC);
    if (codec > std::to_underlying(GeometryCodec::DGF))
    {
        return corrupt("a virtualized geometry's codec is unknown");
    }
    view.m_codec = static_cast<GeometryCodec>(codec);
    if (std::ranges::any_of(head.subspan(HEADER_RESERVED_0, PAGES_BYTES - HEADER_RESERVED_0), [](std::byte value) { return value != std::byte{0}; })
        || std::ranges::any_of(head.subspan(HEADER_RESERVED_1, GEOMETRY_HEADER_BYTES - HEADER_RESERVED_1), [](std::byte value) { return value != std::byte{0}; }))
    {
        return corrupt("a virtualized geometry's reserved fields are not zero");
    }
    if (view.m_mesh_count == 0 || view.m_mesh_count > MAXIMUM_GEOMETRY_MESHES || view.m_node_count == 0 || view.m_group_count == 0
        || view.m_cluster_count == 0 || view.m_page_count == 0 || view.m_root_page_count == 0 || view.m_root_page_count > view.m_page_count)
    {
        return corrupt("a virtualized geometry's counts are out of range");
    }
    if (view.m_footer_offset > view.m_pages_bytes || view.m_pages_bytes - view.m_footer_offset != head.size() + std::uint64_t{GEOMETRY_TRAILER_BYTES})
    {
        return corrupt("a virtualized geometry's footer does not end its page data");
    }

    // The section table: known sections once each, aligned, in order, within the head; unknown required ones refused.
    if (section_count == 0 || section_count > MAXIMUM_SECTIONS || head.size() < GEOMETRY_HEADER_BYTES + std::size_t{section_count} * GEOMETRY_SECTION_ENTRY_BYTES)
    {
        return corrupt("a virtualized geometry's section table is out of range");
    }
    std::array<bool, KNOWN_SECTIONS> seen{};
    std::uint64_t previous_end = GEOMETRY_HEADER_BYTES + std::uint64_t{section_count} * GEOMETRY_SECTION_ENTRY_BYTES;
    for (std::uint32_t entry = 0; entry < section_count; ++entry)
    {
        const std::size_t at = GEOMETRY_HEADER_BYTES + std::size_t{entry} * GEOMETRY_SECTION_ENTRY_BYTES;
        const auto kind = load<std::uint32_t>(head, at + SECTION_KIND);
        const auto flags = load<std::uint32_t>(head, at + SECTION_FLAGS);
        const auto offset = load<std::uint32_t>(head, at + SECTION_OFFSET);
        const auto size = load<std::uint32_t>(head, at + SECTION_SIZE);
        if ((flags & ~SECTION_REQUIRED) != 0 || offset % GEOMETRY_SECTION_ALIGNMENT != 0 || offset < previous_end || std::uint64_t{offset} + size > head.size())
        {
            return corrupt("a virtualized geometry's section is misplaced");
        }
        previous_end = std::uint64_t{offset} + size;
        if (kind >= KNOWN_SECTIONS)
        {
            if ((flags & SECTION_REQUIRED) != 0)
            {
                return std::unexpected(AssetError{.code = AssetErrorCode::DECODE_FAILED, .message = "a virtualized geometry with a required section this build does not know"});
            }
            continue;
        }
        if (seen[kind])
        {
            return corrupt("a virtualized geometry's section appears twice");
        }
        seen[kind] = true;
        view.m_offsets[kind] = offset;
        view.m_sizes[kind] = size;
    }
    if (!std::ranges::all_of(seen, [](bool value) { return value; }))
    {
        return corrupt("a virtualized geometry lacks a section");
    }
    const auto expected_sizes = std::array<std::uint64_t, KNOWN_SECTIONS - 1>{
        std::uint64_t{view.m_mesh_count} * GEOMETRY_MESH_BYTES, std::uint64_t{view.m_node_count} * view.node_bytes(),
        std::uint64_t{view.m_group_count} * GEOMETRY_GROUP_BYTES, std::uint64_t{view.m_cluster_count} * GEOMETRY_CLUSTER_BYTES,
        std::uint64_t{view.m_page_count} * GEOMETRY_PAGE_RECORD_BYTES, std::uint64_t{view.m_dependency_count} * 4U};
    for (std::size_t section = 0; section < expected_sizes.size(); ++section)
    {
        if (view.m_sizes[section] != expected_sizes[section])
        {
            return corrupt("a virtualized geometry's section size disagrees with its count");
        }
    }
    view.m_head = head;

    // Meshes: hierarchy roots in order, mesh 0's first.
    for (std::uint32_t index = 0; index < view.m_mesh_count; ++index)
    {
        const GeometryMesh mesh = view.mesh(index);
        const std::uint32_t next = index + 1 < view.m_mesh_count ? view.mesh(index + 1).root_node : view.m_node_count;
        if ((index == 0 && mesh.root_node != 0) || mesh.root_node >= next || mesh.levels == 0 || mesh.levels > MAXIMUM_GEOMETRY_LEVELS
            || !std::ranges::all_of(mesh.minimum, finite) || !std::ranges::all_of(mesh.maximum, finite))
        {
            return corrupt("a virtualized geometry's mesh record is out of range");
        }

        // Its hierarchy: a tree in breadth-first order (each node's NODE children are the next nodes not yet reached), no
        // deeper than the header says, its GROUP children within the groups.
        std::uint32_t reached = mesh.root_node + 1;
        std::uint32_t level_end = mesh.root_node + 1;
        std::uint32_t depth = 1;
        for (std::uint32_t node = mesh.root_node; node < next; ++node)
        {
            if (node == level_end)
            {
                ++depth;
                level_end = reached;
            }
            if (node >= reached)
            {
                return corrupt("a virtualized geometry's hierarchy node is not reached");
            }
            const std::size_t frame = view.m_offsets[1] + std::size_t{node} * view.node_bytes();
            const std::array<float, 3> origin = load_vector(head, frame + FRAME_ORIGIN);
            const float scale = load<float>(head, frame + FRAME_SCALE);
            if (!std::ranges::all_of(origin, finite) || !finite(scale) || scale < 0.0F)
            {
                return corrupt("a virtualized geometry's hierarchy frame is not finite");
            }
            for (std::uint32_t slot = 0; slot < view.m_width; ++slot)
            {
                const std::size_t record = frame + GEOMETRY_NODE_ENTRY_BYTES * (1U + slot);
                const auto packed = load<std::uint32_t>(head, record + CHILD_PACKED);
                const auto index_word = load<std::uint32_t>(head, record + CHILD_INDEX);
                const std::uint32_t kind = packed >> 24U;
                const std::uint32_t count = (packed >> 16U) & 0xFFU;
                if (kind == std::to_underlying(GeometryChildKind::NODE))
                {
                    if (index_word != reached || reached >= next)
                    {
                        return corrupt("a virtualized geometry's hierarchy is not a tree in breadth-first order");
                    }
                    ++reached;
                }
                else if (kind == std::to_underlying(GeometryChildKind::GROUP))
                {
                    if (count == 0 || std::uint64_t{index_word} + count > view.m_group_count)
                    {
                        return corrupt("a virtualized geometry's hierarchy names groups it does not have");
                    }
                }
                else if (kind != std::to_underlying(GeometryChildKind::EMPTY))
                {
                    return corrupt("a virtualized geometry's hierarchy child is of an unknown kind");
                }
            }
        }
        if (reached != next || depth > view.m_hierarchy_depth)
        {
            return corrupt("a virtualized geometry's hierarchy is deeper than its header says or leaves nodes unreached");
        }
    }

    // Groups and clusters: clusters group after group; each cluster names its group, a group it refines, counts in range.
    std::uint32_t next_cluster = 0;
    for (std::uint32_t index = 0; index < view.m_group_count; ++index)
    {
        const GeometryGroup group = view.group(index);
        if (!finite_sphere(group.sphere) || std::isnan(group.error) || group.error < 0.0F || group.cluster_count == 0 || group.first_cluster != next_cluster
            || group.first_cluster + std::uint64_t{group.cluster_count} > view.m_cluster_count || group.page >= view.m_page_count
            || group.mesh >= view.m_mesh_count)
        {
            return corrupt("a virtualized geometry's group record is out of range");
        }
        next_cluster += group.cluster_count;
        for (std::uint32_t cluster_index = group.first_cluster; cluster_index < next_cluster; ++cluster_index)
        {
            const GeometryCluster cluster = view.cluster(cluster_index);
            if (!finite_sphere(cluster.sphere) || cluster.group != index || (cluster.refined != GEOMETRY_NO_GROUP && cluster.refined >= view.m_group_count)
                || cluster.triangles == 0 || cluster.triangles > view.m_cluster_triangles || cluster.vertices < 3
                || cluster.vertices > MAXIMUM_GEOMETRY_CLUSTER_TRIANGLES || (version < 2 && cluster.cone != 0))
            {
                return corrupt("a virtualized geometry's cluster record is out of range");
            }
        }
    }
    if (next_cluster != view.m_cluster_count)
    {
        return corrupt("a virtualized geometry's groups do not hold every cluster");
    }

    // Pages: groups and clusters page after page, sizes as their clusters make them, root pages contiguous in their section,
    // the others within the page data, dependencies on earlier pages only (sorted).
    const std::uint32_t stride = view.vertex_stride();
    std::uint32_t next_group = 0;
    std::uint64_t root_end = 0;
    std::uint64_t scratch = 0;
    for (std::uint32_t index = 0; index < view.m_page_count; ++index)
    {
        const GeometryPage page = view.page(index);
        if (page.group_count == 0 || page.first_group != next_group || page.first_group + std::uint64_t{page.group_count} > view.m_group_count)
        {
            return corrupt("a virtualized geometry's page does not hold the next groups");
        }
        next_group += page.group_count;
        std::uint64_t vertices = 0;
        std::uint64_t triangles = 0;
        for (std::uint32_t group_index = page.first_group; group_index < next_group; ++group_index)
        {
            const GeometryGroup group = view.group(group_index);
            if (group.page != index)
            {
                return corrupt("a virtualized geometry's group names another page than the one holding it");
            }
            for (std::uint32_t cluster_index = group.first_cluster; cluster_index < group.first_cluster + group.cluster_count; ++cluster_index)
            {
                const GeometryCluster cluster = view.cluster(cluster_index);
                vertices += cluster.vertices;
                triangles += cluster.triangles;
            }
        }
        const GeometryGroup first = view.group(page.first_group);
        const GeometryGroup last = view.group(next_group - 1);
        if (page.first_cluster != first.first_cluster || page.cluster_count != last.first_cluster + last.cluster_count - first.first_cluster
            || vertices > view.m_page_bytes || triangles > view.m_page_bytes)
        {
            return corrupt("a virtualized geometry's page disagrees with its groups' clusters");
        }
        const GeometryPageLayout layout =
            geometry_page_layout(page.cluster_count, static_cast<std::uint32_t>(vertices), static_cast<std::uint32_t>(triangles), stride);
        if (page.decoded != layout.bytes || page.decoded > view.m_page_bytes || page.stored == 0 || page.stored > page.encoded
            || page.encoded < encoded_minimum(view.m_codec, page.cluster_count) || (view.m_compression == CompressionKind::NONE && page.stored != page.encoded))
        {
            return corrupt("a virtualized geometry's page sizes are inconsistent");
        }
        if (index < view.m_root_page_count)
        {
            if (page.offset != root_end || page.dependency_count != 0)
            {
                return corrupt("a virtualized geometry's root page is misplaced");
            }
            root_end += page.stored;
        }
        else if (page.offset > view.m_footer_offset || view.m_footer_offset - page.offset < page.stored)
        {
            return corrupt("a virtualized geometry's page lies outside its page data");
        }
        if (page.first_dependency + std::uint64_t{page.dependency_count} > view.m_dependency_count)
        {
            return corrupt("a virtualized geometry's page dependencies are out of range");
        }
        std::uint32_t previous = 0;
        for (std::uint32_t entry = 0; entry < page.dependency_count; ++entry)
        {
            const std::uint32_t dependency = view.dependency(page.first_dependency + entry);
            if (dependency >= index || (entry > 0 && dependency <= previous))
            {
                return corrupt("a virtualized geometry's page depends on a later page or lists one twice");
            }
            previous = dependency;
        }
        scratch = std::max(scratch, page_scratch_bytes(view.m_codec, page.encoded, vertices, triangles, stride));
    }
    if (next_group != view.m_group_count || root_end != view.m_sizes[6])
    {
        return corrupt("a virtualized geometry's pages do not hold every group, or its root pages their section");
    }
    view.m_scratch_bytes = static_cast<std::uint32_t>(scratch);
    return view;
}

auto
GeometryView::section(GeometrySection section) const noexcept -> std::pair<std::uint32_t, std::uint32_t>
{
    const auto index = static_cast<std::size_t>(std::to_underlying(section));
    return {m_offsets[index], m_sizes[index]};
}

auto
GeometryView::mesh(std::uint32_t index) const noexcept -> GeometryMesh
{
    const std::size_t at = m_offsets[0] + std::size_t{index} * GEOMETRY_MESH_BYTES;
    return GeometryMesh{.root_node = load<std::uint32_t>(m_head, at + MESH_ROOT_NODE),
                        .material = load<std::uint32_t>(m_head, at + MESH_MATERIAL),
                        .triangles = load<std::uint32_t>(m_head, at + MESH_TRIANGLES),
                        .finest_clusters = load<std::uint32_t>(m_head, at + MESH_FINEST_CLUSTERS),
                        .groups = load<std::uint32_t>(m_head, at + MESH_GROUPS),
                        .clusters = load<std::uint32_t>(m_head, at + MESH_CLUSTERS),
                        .levels = load<std::uint32_t>(m_head, at + MESH_LEVELS),
                        .minimum = load_vector(m_head, at + MESH_MINIMUM),
                        .maximum = load_vector(m_head, at + MESH_MAXIMUM)};
}

auto
GeometryView::group(std::uint32_t index) const noexcept -> GeometryGroup
{
    const std::size_t at = m_offsets[2] + std::size_t{index} * GEOMETRY_GROUP_BYTES;
    const auto counts = load<std::uint32_t>(m_head, at + GROUP_COUNTS);
    return GeometryGroup{.sphere = GeometrySphere{.center = load_vector(m_head, at + GROUP_CENTER), .radius = load<float>(m_head, at + GROUP_RADIUS)},
                         .error = load<float>(m_head, at + GROUP_ERROR),
                         .first_cluster = load<std::uint32_t>(m_head, at + GROUP_FIRST_CLUSTER),
                         .page = load<std::uint32_t>(m_head, at + GROUP_PAGE),
                         .cluster_count = counts & 0xFFU,
                         .level = (counts >> 8U) & 0xFFU,
                         .mesh = counts >> 16U};
}

auto
GeometryView::cluster(std::uint32_t index) const noexcept -> GeometryCluster
{
    const std::size_t at = m_offsets[3] + std::size_t{index} * GEOMETRY_CLUSTER_BYTES;
    return GeometryCluster{.sphere = GeometrySphere{.center = load_vector(m_head, at + CLUSTER_CENTER), .radius = load<float>(m_head, at + CLUSTER_RADIUS)},
                           .refined = load<std::uint32_t>(m_head, at + CLUSTER_REFINED),
                           .group = load<std::uint32_t>(m_head, at + CLUSTER_GROUP),
                           .triangles = load<std::uint16_t>(m_head, at + CLUSTER_TRIANGLE_COUNT),
                           .vertices = load<std::uint16_t>(m_head, at + CLUSTER_VERTEX_COUNT),
                           .cone = load<std::uint32_t>(m_head, at + CLUSTER_CONE)};
}

auto
GeometryView::page(std::uint32_t index) const noexcept -> GeometryPage
{
    const std::size_t at = m_offsets[4] + std::size_t{index} * GEOMETRY_PAGE_RECORD_BYTES;
    return GeometryPage{.offset = load<std::uint64_t>(m_head, at + PAGE_OFFSET),
                        .stored = load<std::uint32_t>(m_head, at + PAGE_STORED),
                        .encoded = load<std::uint32_t>(m_head, at + PAGE_ENCODED),
                        .decoded = load<std::uint32_t>(m_head, at + PAGE_DECODED),
                        .checksum = load<std::uint32_t>(m_head, at + PAGE_CHECKSUM),
                        .first_group = load<std::uint32_t>(m_head, at + PAGE_FIRST_GROUP),
                        .group_count = load<std::uint32_t>(m_head, at + PAGE_GROUP_COUNT),
                        .first_cluster = load<std::uint32_t>(m_head, at + PAGE_FIRST_CLUSTER),
                        .cluster_count = load<std::uint32_t>(m_head, at + PAGE_CLUSTER_COUNT),
                        .first_dependency = load<std::uint32_t>(m_head, at + PAGE_FIRST_DEPENDENCY),
                        .dependency_count = load<std::uint32_t>(m_head, at + PAGE_DEPENDENCY_COUNT)};
}

auto
GeometryView::dependency(std::uint32_t index) const noexcept -> std::uint32_t
{
    return load<std::uint32_t>(m_head, m_offsets[5] + std::size_t{index} * 4U);
}

auto
GeometryView::child(std::uint32_t node,
                    std::uint32_t slot) const noexcept -> GeometryChild
{
    const std::size_t frame = m_offsets[1] + std::size_t{node} * node_bytes();
    const std::size_t record = frame + GEOMETRY_NODE_ENTRY_BYTES * (1U + slot);
    const auto first = load<std::uint32_t>(m_head, record + CHILD_CENTER_XY);
    const auto second = load<std::uint32_t>(m_head, record + CHILD_CENTER_Z_RADIUS);
    const auto packed = load<std::uint32_t>(m_head, record + CHILD_PACKED);
    GeometryChild child{};
    child.kind = static_cast<GeometryChildKind>(packed >> 24U);
    child.sphere = geometry_child_sphere(load_vector(m_head, frame + FRAME_ORIGIN), load<float>(m_head, frame + FRAME_SCALE),
                                         {first & 0xFFFFU, first >> 16U, second & 0xFFFFU}, second >> 16U);
    child.error = geometry_error_value(packed & 0xFFFFU);
    child.count = (packed >> 16U) & 0xFFU;
    child.index = load<std::uint32_t>(m_head, record + CHILD_INDEX);
    return child;
}

auto
GeometryView::root_page(std::uint32_t page) const noexcept -> std::span<const std::byte>
{
    const GeometryPage record = this->page(page);
    return m_head.subspan(m_offsets[6] + static_cast<std::size_t>(record.offset), record.stored);
}

// =================================================================================================
// Pages
// =================================================================================================

namespace
{

/// Writes a decoded page's header and cluster record @p index (first vertex, vertices, first triangle, triangles).
void
store_decoded_cluster(std::span<std::byte> decoded,
                      const GeometryPageLayout& layout,
                      std::uint32_t index,
                      std::uint32_t first_vertex,
                      std::uint32_t vertices,
                      std::uint32_t first_triangle,
                      std::uint32_t triangles) noexcept
{
    const std::size_t table = layout.clusters + std::size_t{index} * GEOMETRY_DECODED_CLUSTER_BYTES;
    store_little_endian(decoded, table + DECODED_FIRST_VERTEX, first_vertex);
    store_little_endian(decoded, table + DECODED_CLUSTER_VERTICES, vertices);
    store_little_endian(decoded, table + DECODED_FIRST_TRIANGLE, first_triangle);
    store_little_endian(decoded, table + DECODED_CLUSTER_TRIANGLES, triangles);
}

/// Writes a decoded page's header.
void
store_decoded_header(std::span<std::byte> decoded,
                     std::uint32_t clusters,
                     std::uint32_t vertices,
                     std::uint32_t triangles,
                     std::uint32_t stride) noexcept
{
    store_little_endian(decoded, DECODED_CLUSTERS, clusters);
    store_little_endian(decoded, DECODED_VERTICES, vertices);
    store_little_endian(decoded, DECODED_TRIANGLES, triangles);
    store_little_endian(decoded, DECODED_STRIDE, stride);
}

/// A meshoptimizer page (GeometryCodec::MESHOPTIMIZER) decoded.
[[nodiscard]] auto
decode_meshoptimizer_page(const GeometryView& view,
                          const GeometryPage& record,
                          std::span<const std::byte> encoded,
                          std::span<std::byte> decoded,
                          std::span<std::byte> scratch) noexcept -> AssetErrorCode
{
    const auto clusters = load<std::uint32_t>(encoded, 0);
    const auto vertices = load<std::uint32_t>(encoded, 4);
    const auto triangles = load<std::uint32_t>(encoded, 8);
    const auto vertex_bytes = load<std::uint32_t>(encoded, 12);
    const std::uint32_t stride = view.vertex_stride();
    const GeometryPageLayout layout = geometry_page_layout(clusters, vertices, triangles, stride);
    const std::uint64_t table_end = ENCODED_HEADER_BYTES + ENCODED_CLUSTER_BYTES * std::uint64_t{clusters};
    if (clusters != record.cluster_count || layout.bytes != record.decoded || table_end + vertex_bytes > encoded.size()
        || page_scratch_bytes(GeometryCodec::MESHOPTIMIZER, record.encoded, vertices, triangles, stride) > scratch.size())
    {
        return AssetErrorCode::CORRUPT;
    }

    // The clusters' counts, as their records say.
    std::uint32_t vertex_total = 0;
    std::uint32_t triangle_total = 0;
    for (std::uint32_t index = 0; index < clusters; ++index)
    {
        const GeometryCluster cluster = view.cluster(record.first_cluster + index);
        if (load<std::uint16_t>(encoded, ENCODED_HEADER_BYTES + ENCODED_CLUSTER_BYTES * index) != cluster.vertices
            || load<std::uint16_t>(encoded, ENCODED_HEADER_BYTES + ENCODED_CLUSTER_BYTES * index + 2) != cluster.triangles)
        {
            return AssetErrorCode::CORRUPT;
        }
        vertex_total += cluster.vertices;
        triangle_total += cluster.triangles;
    }
    if (vertex_total != vertices || triangle_total != triangles)
    {
        return AssetErrorCode::CORRUPT;
    }

    // Vertices straight into the page, positions turned from grid coordinates into floats in place.
    std::ranges::fill(decoded, std::byte{0});
    const std::span<std::byte> vertex_out = decoded.subspan(layout.vertices, std::size_t{vertices} * stride);
    const auto encoded_vertices = encoded.subspan(static_cast<std::size_t>(table_end), vertex_bytes);
    if (gfx_mesh_decode_vertices(vertex_out.data(), vertices, stride, reinterpret_cast<const unsigned char*>(encoded_vertices.data()), encoded_vertices.size()) != 0)
    {
        return AssetErrorCode::CORRUPT;
    }
    const std::array<float, 3> origin = view.origin();
    for (std::uint32_t vertex = 0; vertex < vertices; ++vertex)
    {
        const std::size_t at = std::size_t{vertex} * stride;
        for (std::size_t axis = 0; axis < 3; ++axis)
        {
            const auto quantized = load<std::uint32_t>(vertex_out, at + axis * 4U);
            store_little_endian(vertex_out, at + axis * 4U, geometry_position(origin[axis], view.step(), quantized));
        }
    }

    // Indices (page-wide) into the scratch, then each cluster's triangles as three 8-bit indices into its own vertices.
    const std::span<std::byte> indices = scratch.subspan(static_cast<std::size_t>(align_up(record.encoded, 16)), std::size_t{triangles} * 12U);
    const auto encoded_indices = encoded.subspan(static_cast<std::size_t>(table_end) + vertex_bytes);
    if (gfx_mesh_decode_indices(indices.data(), std::uint64_t{triangles} * 3U, 4, reinterpret_cast<const unsigned char*>(encoded_indices.data()), encoded_indices.size()) != 0)
    {
        return AssetErrorCode::CORRUPT;
    }
    std::uint32_t first_vertex = 0;
    std::uint32_t first_triangle = 0;
    for (std::uint32_t index = 0; index < clusters; ++index)
    {
        const auto cluster_vertices = load<std::uint16_t>(encoded, ENCODED_HEADER_BYTES + ENCODED_CLUSTER_BYTES * index);
        const auto cluster_triangles = load<std::uint16_t>(encoded, ENCODED_HEADER_BYTES + ENCODED_CLUSTER_BYTES * index + 2);
        store_decoded_cluster(decoded, layout, index, first_vertex, cluster_vertices, first_triangle, cluster_triangles);
        for (std::uint32_t triangle = first_triangle; triangle < first_triangle + cluster_triangles; ++triangle)
        {
            std::uint32_t word = 0;
            for (std::uint32_t corner = 0; corner < 3; ++corner)
            {
                const auto vertex = load<std::uint32_t>(indices, (std::size_t{triangle} * 3U + corner) * 4U);
                if (vertex < first_vertex || vertex - first_vertex >= cluster_vertices)
                {
                    return AssetErrorCode::CORRUPT;
                }
                word |= (vertex - first_vertex) << (8U * corner);
            }
            store_little_endian(decoded, layout.triangles + std::size_t{triangle} * 4U, word);
        }
        first_vertex += cluster_vertices;
        first_triangle += cluster_triangles;
    }
    store_decoded_header(decoded, clusters, vertices, triangles, stride);
    return AssetErrorCode::NONE;
}

/// A DGF page (GeometryCodec::DGF) decoded: clusters in blocks through their vertex tables, the others through the fallback
/// streams, every vertex's attributes from the attribute stream.
[[nodiscard]] auto
decode_dgf_page(const GeometryView& view,
                const GeometryPage& record,
                std::span<const std::byte> encoded,
                std::span<std::byte> decoded,
                std::span<std::byte> scratch) noexcept -> AssetErrorCode
{
    if (encoded.size() < DGF_HEADER_BYTES)
    {
        return AssetErrorCode::CORRUPT;
    }
    const auto clusters = load<std::uint32_t>(encoded, 0);
    const auto vertices = load<std::uint32_t>(encoded, 4);
    const auto triangles = load<std::uint32_t>(encoded, 8);
    const auto blocks = load<std::uint32_t>(encoded, 12);
    const auto table_bytes = load<std::uint32_t>(encoded, 16);
    const auto attribute_bytes = load<std::uint32_t>(encoded, 20);
    const auto fallback_vertex_bytes = load<std::uint32_t>(encoded, 24);
    const auto fallback_index_bytes = load<std::uint32_t>(encoded, 28);
    const std::uint32_t stride = view.vertex_stride();
    const std::uint32_t attribute_stride = stride - 12U;
    const GeometryPageLayout layout = geometry_page_layout(clusters, vertices, triangles, stride);
    const std::uint64_t blocks_at = DGF_HEADER_BYTES + DGF_CLUSTER_BYTES * std::uint64_t{clusters};
    const std::uint64_t tables_at = blocks_at + std::uint64_t{GEOMETRY_DGF_BLOCK_BYTES} * blocks;
    const std::uint64_t attributes_at = tables_at + table_bytes;
    const std::uint64_t fallback_vertices_at = attributes_at + attribute_bytes;
    const std::uint64_t fallback_indices_at = fallback_vertices_at + fallback_vertex_bytes;
    if (clusters != record.cluster_count || layout.bytes != record.decoded || fallback_indices_at + fallback_index_bytes != encoded.size()
        || page_scratch_bytes(GeometryCodec::DGF, record.encoded, vertices, triangles, stride) > scratch.size()
        || (attribute_stride == 0) != (attribute_bytes == 0))
    {
        return AssetErrorCode::CORRUPT;
    }

    // The clusters' counts, as their records say; what the fallback streams hold.
    std::uint32_t vertex_total = 0;
    std::uint32_t triangle_total = 0;
    std::uint64_t block_total = 0;
    std::uint32_t fallback_vertices = 0;
    std::uint32_t fallback_triangles = 0;
    for (std::uint32_t index = 0; index < clusters; ++index)
    {
        const GeometryCluster cluster = view.cluster(record.first_cluster + index);
        const std::size_t at = DGF_HEADER_BYTES + DGF_CLUSTER_BYTES * index;
        const auto cluster_blocks = load<std::uint16_t>(encoded, at + 4);
        if (load<std::uint16_t>(encoded, at) != cluster.vertices || load<std::uint16_t>(encoded, at + 2) != cluster.triangles
            || load<std::uint16_t>(encoded, at + 6) != 0)
        {
            return AssetErrorCode::CORRUPT;
        }
        vertex_total += cluster.vertices;
        triangle_total += cluster.triangles;
        block_total += cluster_blocks;
        if (cluster_blocks == 0)
        {
            fallback_vertices += cluster.vertices;
            fallback_triangles += cluster.triangles;
        }
    }
    if (vertex_total != vertices || triangle_total != triangles || block_total != blocks || (fallback_vertices == 0) != (fallback_vertex_bytes == 0)
        || (fallback_triangles == 0) != (fallback_index_bytes == 0))
    {
        return AssetErrorCode::CORRUPT;
    }

    // The streams into the scratch: attribute words, the fallback clusters' grid coordinates and indices.
    std::ranges::fill(decoded, std::byte{0});
    std::size_t scratch_at = static_cast<std::size_t>(align_up(record.encoded, 16));
    const std::span<std::byte> attribute_words = scratch.subspan(scratch_at, std::size_t{attribute_stride} * vertices);
    scratch_at += static_cast<std::size_t>(align_up(std::uint64_t{attribute_stride} * vertices, 16));
    const std::span<std::byte> fallback_positions = scratch.subspan(scratch_at, std::size_t{fallback_vertices} * 12U);
    scratch_at += static_cast<std::size_t>(align_up(12U * std::uint64_t{vertices}, 16));
    const std::span<std::byte> fallback_indices = scratch.subspan(scratch_at, std::size_t{fallback_triangles} * 12U);
    const auto stream = [&](std::uint64_t at) { return reinterpret_cast<const unsigned char*>(encoded.data()) + at; };
    if (attribute_stride != 0
        && gfx_mesh_decode_vertices(attribute_words.data(), vertices, attribute_stride, stream(attributes_at), attribute_bytes) != 0)
    {
        return AssetErrorCode::CORRUPT;
    }
    if (fallback_vertices != 0
        && (gfx_mesh_decode_vertices(fallback_positions.data(), fallback_vertices, 12, stream(fallback_vertices_at), fallback_vertex_bytes) != 0
            || gfx_mesh_decode_indices(fallback_indices.data(), std::uint64_t{fallback_triangles} * 3U, 4, stream(fallback_indices_at),
                                       fallback_index_bytes) != 0))
    {
        return AssetErrorCode::CORRUPT;
    }

    // Clusters: positions turned from grid coordinates into floats, triangles as three 8-bit indices into the cluster's vertices.
    const std::array<float, 3> origin = view.origin();
    const float step = view.step();
    const std::span<std::byte> vertex_out = decoded.subspan(layout.vertices, std::size_t{vertices} * stride);
    const auto store_position = [&](std::uint32_t vertex, std::size_t axis, std::uint32_t quantized)
    { store_little_endian(vertex_out, std::size_t{vertex} * stride + axis * 4U, geometry_position(origin[axis], step, quantized)); };
    const auto tables = encoded.subspan(static_cast<std::size_t>(tables_at), table_bytes);
    std::uint32_t first_vertex = 0;
    std::uint32_t first_triangle = 0;
    std::uint32_t block = 0;
    std::uint32_t table_cursor = 0;
    std::uint32_t fallback_vertex = 0;
    std::uint32_t fallback_triangle = 0;
    for (std::uint32_t index = 0; index < clusters; ++index)
    {
        const std::size_t at = DGF_HEADER_BYTES + DGF_CLUSTER_BYTES * index;
        const auto cluster_vertices = load<std::uint16_t>(encoded, at);
        const auto cluster_triangles = load<std::uint16_t>(encoded, at + 2);
        const auto cluster_blocks = load<std::uint16_t>(encoded, at + 4);
        store_decoded_cluster(decoded, layout, index, first_vertex, cluster_vertices, first_triangle, cluster_triangles);
        if (cluster_blocks == 0)
        {
            // Through meshoptimizer's codecs (a cluster too wide for DGF's offsets).
            for (std::uint32_t vertex = 0; vertex < cluster_vertices; ++vertex)
            {
                for (std::size_t axis = 0; axis < 3; ++axis)
                {
                    store_position(first_vertex + vertex, axis, load<std::uint32_t>(fallback_positions, (std::size_t{fallback_vertex + vertex} * 3U + axis) * 4U));
                }
            }
            for (std::uint32_t triangle = 0; triangle < cluster_triangles; ++triangle)
            {
                std::uint32_t word = 0;
                for (std::uint32_t corner = 0; corner < 3; ++corner)
                {
                    const auto vertex = load<std::uint32_t>(fallback_indices, (std::size_t{fallback_triangle + triangle} * 3U + corner) * 4U);
                    if (vertex < fallback_vertex || vertex - fallback_vertex >= cluster_vertices)
                    {
                        return AssetErrorCode::CORRUPT;
                    }
                    word |= (vertex - fallback_vertex) << (8U * corner);
                }
                store_little_endian(decoded, layout.triangles + std::size_t{first_triangle + triangle} * 4U, word);
            }
            fallback_vertex += cluster_vertices;
            fallback_triangle += cluster_triangles;
        }
        else
        {
            // Block after block: each block vertex is the cluster vertex its table entry names; every cluster vertex in a block.
            std::array<std::uint64_t, 4> covered{};
            std::uint32_t written = 0;
            for (std::uint32_t local_block = 0; local_block < cluster_blocks; ++local_block, ++block)
            {
                std::array<int, 3 * GEOMETRY_DGF_BLOCK_TRIANGLES> positions{};
                std::array<unsigned char, 3 * GEOMETRY_DGF_BLOCK_TRIANGLES> local{};
                unsigned block_vertices = 0;
                unsigned block_triangles = 0;
                const auto* bytes = reinterpret_cast<const unsigned char*>(encoded.data()) + blocks_at + std::size_t{block} * GEOMETRY_DGF_BLOCK_BYTES;
                if (gfx_dgf_decode_block(bytes, positions.data(), local.data(), &block_vertices, &block_triangles) != 0
                    || std::uint64_t{table_cursor} + block_vertices > table_bytes || written + block_triangles > cluster_triangles)
                {
                    return AssetErrorCode::CORRUPT;
                }
                for (std::uint32_t vertex = 0; vertex < block_vertices; ++vertex)
                {
                    const auto target = std::to_integer<std::uint32_t>(tables[table_cursor + vertex]);
                    if (target >= cluster_vertices)
                    {
                        return AssetErrorCode::CORRUPT;
                    }
                    for (std::size_t axis = 0; axis < 3; ++axis)
                    {
                        const std::int64_t quantized = std::int64_t{positions[3U * vertex + axis]} + GEOMETRY_DGF_POSITION_BIAS;
                        if (quantized < 0 || quantized >= (std::int64_t{1} << MAXIMUM_GEOMETRY_POSITION_BITS))
                        {
                            return AssetErrorCode::CORRUPT;
                        }
                        store_position(first_vertex + target, axis, static_cast<std::uint32_t>(quantized));
                    }
                    covered[target / 64U] |= std::uint64_t{1} << (target % 64U);
                }
                for (std::uint32_t triangle = 0; triangle < block_triangles; ++triangle)
                {
                    std::uint32_t word = 0;
                    for (std::uint32_t corner = 0; corner < 3; ++corner)
                    {
                        word |= std::to_integer<std::uint32_t>(tables[table_cursor + local[3U * triangle + corner]]) << (8U * corner);
                    }
                    store_little_endian(decoded, layout.triangles + std::size_t{first_triangle + written + triangle} * 4U, word);
                }
                written += block_triangles;
                table_cursor += block_vertices;
            }
            std::uint32_t covered_count = 0;
            for (const std::uint64_t bits : covered)
            {
                covered_count += static_cast<std::uint32_t>(std::popcount(bits));
            }
            if (written != cluster_triangles || covered_count != cluster_vertices)
            {
                return AssetErrorCode::CORRUPT;
            }
        }
        first_vertex += cluster_vertices;
        first_triangle += cluster_triangles;
    }
    if (table_cursor != table_bytes)
    {
        return AssetErrorCode::CORRUPT;
    }

    // Every vertex's attribute words after its position.
    if (attribute_stride != 0)
    {
        for (std::uint32_t vertex = 0; vertex < vertices; ++vertex)
        {
            std::ranges::copy(attribute_words.subspan(std::size_t{vertex} * attribute_stride, attribute_stride), vertex_out.begin() + std::size_t{vertex} * stride + 12U);
        }
    }
    store_decoded_header(decoded, clusters, vertices, triangles, stride);
    return AssetErrorCode::NONE;
}

} // namespace

auto
read_geometry_page(const GeometryView& view,
                   std::uint32_t page,
                   std::span<const std::byte> stored,
                   std::span<std::byte> decoded,
                   std::span<std::byte> scratch) noexcept -> AssetErrorCode
{
    const GeometryPage record = view.page(page);
    if (stored.size() != record.stored || decoded.size() != record.decoded || scratch.size() < view.scratch_bytes()
        || static_cast<std::uint32_t>(xxh3_64(stored)) != record.checksum)
    {
        return AssetErrorCode::CORRUPT;
    }

    // The encoded clusters: as stored, or decompressed into the scratch.
    std::span<const std::byte> encoded;
    if (record.stored == record.encoded)
    {
        encoded = stored;
    }
    else
    {
        const std::span<std::byte> target = scratch.first(record.encoded);
        if (!decompress(view.compression(), stored, target))
        {
            return AssetErrorCode::CORRUPT;
        }
        encoded = target;
    }
    if (view.codec() == GeometryCodec::DGF)
    {
        return decode_dgf_page(view, record, encoded, decoded, scratch);
    }
    return decode_meshoptimizer_page(view, record, encoded, decoded, scratch);
}

auto
MemoryGeometryPageReader::read(std::uint64_t offset,
                               std::span<std::byte> bytes) noexcept -> bool
{
    if (offset > m_data.size() || m_data.size() - offset < bytes.size())
    {
        return false;
    }
    std::ranges::copy(m_data.subspan(static_cast<std::size_t>(offset), bytes.size()), bytes.begin());
    return true;
}

auto
recover_geometry_head(GeometryPageReader& data,
                      std::uint64_t pages_bytes) -> std::expected<std::vector<std::byte>, AssetError>
{
    // The trailer: the footer's place, size and checksum.
    std::array<std::byte, GEOMETRY_TRAILER_BYTES> trailer{};
    if (pages_bytes < GEOMETRY_TRAILER_BYTES || !data.read(pages_bytes - GEOMETRY_TRAILER_BYTES, trailer))
    {
        return corrupt("a virtualized geometry's trailer cannot be read");
    }
    const std::span<const std::byte> bytes{trailer};
    const auto footer_offset = load<std::uint64_t>(bytes, TRAILER_FOOTER_OFFSET);
    const auto footer_bytes = load<std::uint32_t>(bytes, TRAILER_FOOTER_BYTES);
    if (!std::ranges::equal(bytes.subspan(TRAILER_MAGIC, 4), std::as_bytes(std::span{GEOMETRY_FOOTER_MAGIC})) || footer_bytes == 0
        || footer_offset > pages_bytes - GEOMETRY_TRAILER_BYTES || pages_bytes - GEOMETRY_TRAILER_BYTES - footer_offset != footer_bytes)
    {
        return corrupt("a virtualized geometry's trailer does not name a footer before it");
    }

    // The footer: its checksum, then a head whose page data is this one.
    std::vector<std::byte> footer(footer_bytes);
    if (!data.read(footer_offset, footer) || static_cast<std::uint32_t>(xxh3_64(footer)) != load<std::uint32_t>(bytes, TRAILER_CHECKSUM))
    {
        return corrupt("a virtualized geometry's footer is damaged (checksum)");
    }
    const std::expected<GeometryView, AssetError> view = GeometryView::parse(footer);
    if (!view)
    {
        return std::unexpected(view.error());
    }
    if (view->pages_bytes() != pages_bytes || view->footer_offset() != footer_offset)
    {
        return corrupt("a virtualized geometry's footer names other page data");
    }
    return footer;
}

auto
decode_geometry_page(const GeometryView& view,
                     GeometryPageReader& data,
                     std::uint32_t page) -> std::expected<std::vector<std::byte>, AssetError>
{
    const GeometryPage record = view.page(page);
    std::vector<std::byte> stored;
    std::span<const std::byte> bytes;
    if (page < view.root_page_count())
    {
        bytes = view.root_page(page);
    }
    else
    {
        stored.resize(record.stored);
        if (!data.read(record.offset, stored))
        {
            return corrupt("a virtualized geometry's page could not be read");
        }
        bytes = stored;
    }
    std::vector<std::byte> decoded(record.decoded);
    std::vector<std::byte> scratch(view.scratch_bytes());
    if (read_geometry_page(view, page, bytes, decoded, scratch) != AssetErrorCode::NONE)
    {
        return corrupt("a virtualized geometry's page does not decode");
    }
    return decoded;
}

// =================================================================================================
// Traversal
// =================================================================================================

auto
select_geometry_clusters(const GeometryView& view,
                         std::uint32_t mesh,
                         const GeometryLodView& lod,
                         std::span<const std::uint64_t> resident,
                         std::vector<std::uint32_t>& clusters,
                         GeometryTraversalStatistics* statistics) noexcept -> void
{
    // Depth first from the mesh's root: a child whose sphere and error are small enough holds no group to draw (every group
    // below is coarse enough), so it is skipped; parse() bounded the depth, so the stack never overflows.
    std::array<std::uint32_t, MAXIMUM_GEOMETRY_HIERARCHY_DEPTH * MAXIMUM_GEOMETRY_HIERARCHY_WIDTH> stack{};
    std::size_t size = 0;
    stack[size++] = view.mesh(mesh).root_node;
    GeometryTraversalStatistics counted{};
    while (size > 0)
    {
        const std::uint32_t node = stack[--size];
        ++counted.nodes;
        for (std::uint32_t slot = 0; slot < view.hierarchy_width(); ++slot)
        {
            const GeometryChild child = view.child(node, slot);
            if (child.kind == GeometryChildKind::EMPTY || geometry_lod_ok(child.sphere, child.error, lod))
            {
                continue;
            }
            if (child.kind == GeometryChildKind::NODE)
            {
                stack[size++] = child.index;
                continue;
            }
            for (std::uint32_t index = child.index; index < child.index + child.count; ++index)
            {
                // A group is drawn from when it is not coarse enough (its page resident, its error too large); each of its
                // clusters, when the group it refines is coarse enough (or it refines none).
                ++counted.groups;
                const GeometryGroup group = view.group(index);
                if (!resident_page(resident, group.page) || geometry_lod_ok(group.sphere, group.error, lod))
                {
                    continue;
                }
                for (std::uint32_t cluster_index = group.first_cluster; cluster_index < group.first_cluster + group.cluster_count; ++cluster_index)
                {
                    const GeometryCluster cluster = view.cluster(cluster_index);
                    if (cluster.refined != GEOMETRY_NO_GROUP)
                    {
                        const GeometryGroup refined = view.group(cluster.refined);
                        if (resident_page(resident, refined.page) && !geometry_lod_ok(refined.sphere, refined.error, lod))
                        {
                            continue;
                        }
                    }
                    clusters.push_back(cluster_index);
                    ++counted.clusters;
                }
            }
        }
    }
    if (statistics != nullptr)
    {
        *statistics = counted;
    }
}

auto
select_geometry_groups(const GeometryView& view,
                       std::uint32_t mesh,
                       const GeometryLodView& lod,
                       std::vector<std::uint32_t>& groups,
                       GeometryTraversalStatistics* statistics) noexcept -> void
{
    // The traversal of select_geometry_clusters() without residency: groups whose error is too large from the view.
    std::array<std::uint32_t, MAXIMUM_GEOMETRY_HIERARCHY_DEPTH * MAXIMUM_GEOMETRY_HIERARCHY_WIDTH> stack{};
    std::size_t size = 0;
    stack[size++] = view.mesh(mesh).root_node;
    GeometryTraversalStatistics counted{};
    while (size > 0)
    {
        const std::uint32_t node = stack[--size];
        ++counted.nodes;
        for (std::uint32_t slot = 0; slot < view.hierarchy_width(); ++slot)
        {
            const GeometryChild child = view.child(node, slot);
            if (child.kind == GeometryChildKind::EMPTY || geometry_lod_ok(child.sphere, child.error, lod))
            {
                continue;
            }
            if (child.kind == GeometryChildKind::NODE)
            {
                stack[size++] = child.index;
                continue;
            }
            for (std::uint32_t index = child.index; index < child.index + child.count; ++index)
            {
                ++counted.groups;
                const GeometryGroup group = view.group(index);
                if (!geometry_lod_ok(group.sphere, group.error, lod))
                {
                    groups.push_back(index);
                }
            }
        }
    }
    if (statistics != nullptr)
    {
        *statistics = counted;
    }
}

auto
select_geometry_level(const GeometryView& view,
                      std::uint32_t mesh,
                      std::uint32_t level,
                      std::vector<std::uint32_t>& clusters) -> void
{
    for (std::uint32_t index = 0; index < view.group_count(); ++index)
    {
        const GeometryGroup group = view.group(index);
        if (group.mesh == mesh && (group.level == level || (group.level < level && std::isinf(group.error))))
        {
            for (std::uint32_t cluster = group.first_cluster; cluster < group.first_cluster + group.cluster_count; ++cluster)
            {
                clusters.push_back(cluster);
            }
        }
    }
}

// =================================================================================================
// Validator
// =================================================================================================

auto
validate_geometry(const GeometryView& view,
                  GeometryPageReader& data,
                  std::uint32_t limit) -> std::vector<std::string>
{
    std::vector<std::string> problems;
    const auto report = [&](std::string problem) -> bool {
        if (problems.size() < limit)
        {
            problems.push_back(std::move(problem));
        }
        return problems.size() < limit;
    };

    // The footer: a copy of the head, found by the trailer, its checksum right.
    std::array<std::byte, GEOMETRY_TRAILER_BYTES> trailer{};
    if (view.pages_bytes() < GEOMETRY_TRAILER_BYTES || !data.read(view.pages_bytes() - GEOMETRY_TRAILER_BYTES, trailer))
    {
        report("the page data's trailer cannot be read");
    }
    else
    {
        const std::span<const std::byte> bytes{trailer};
        std::vector<std::byte> footer(view.head().size());
        if (!std::ranges::equal(bytes.subspan(TRAILER_MAGIC, 4), std::as_bytes(std::span{GEOMETRY_FOOTER_MAGIC}))
            || load<std::uint64_t>(bytes, TRAILER_FOOTER_OFFSET) != view.footer_offset() || load<std::uint32_t>(bytes, TRAILER_FOOTER_BYTES) != view.head().size())
        {
            report("the page data's trailer does not name the footer");
        }
        else if (!data.read(view.footer_offset(), footer) || static_cast<std::uint32_t>(xxh3_64(footer)) != load<std::uint32_t>(bytes, TRAILER_CHECKSUM)
                 || !std::ranges::equal(footer, view.head()))
        {
            report("the page data's footer is not a copy of the head");
        }
    }

    // Every page decodes; every cluster's sphere holds its vertices.
    const std::uint32_t stride = view.vertex_stride();
    for (std::uint32_t page = 0; page < view.page_count(); ++page)
    {
        const std::expected<std::vector<std::byte>, AssetError> decoded = decode_geometry_page(view, data, page);
        if (!decoded)
        {
            if (!report(std::format("page {}: {}", page, decoded.error().message)))
            {
                return problems;
            }
            continue;
        }
        const GeometryPage record = view.page(page);
        const GeometryPageLayout layout = geometry_page_layout(record.cluster_count, load<std::uint32_t>(*decoded, DECODED_VERTICES),
                                                               load<std::uint32_t>(*decoded, DECODED_TRIANGLES), stride);
        for (std::uint32_t index = 0; index < record.cluster_count; ++index)
        {
            const GeometryCluster cluster = view.cluster(record.first_cluster + index);
            const auto first_vertex = load<std::uint32_t>(*decoded, layout.clusters + std::size_t{index} * 16U);
            const double tolerance = 1e-5 * (static_cast<double>(cluster.sphere.radius) + std::abs(static_cast<double>(cluster.sphere.center[0]))
                                             + std::abs(static_cast<double>(cluster.sphere.center[1])) + std::abs(static_cast<double>(cluster.sphere.center[2])))
                                     + static_cast<double>(view.step());
            for (std::uint32_t vertex = 0; vertex < cluster.vertices; ++vertex)
            {
                const std::array<float, 3> position = load_vector(*decoded, layout.vertices + std::size_t{first_vertex + vertex} * stride);
                if (distance(position, cluster.sphere.center) > static_cast<double>(cluster.sphere.radius) + tolerance)
                {
                    if (!report(std::format("cluster {}: vertex {} lies outside its sphere", record.first_cluster + index, vertex)))
                    {
                        return problems;
                    }
                    break;
                }
            }

            // Its backface cone holds every triangle's normal: seen along any direction the cone culls, each triangle faces away
            // (the axis as decoded, of length L: the culled directions are within asin(cutoff / L) of the axis's complement).
            if (cluster.cone == 0)
            {
                continue;
            }
            const auto snorm8 = [](std::uint32_t bits) { return static_cast<double>(static_cast<std::int8_t>(static_cast<std::uint8_t>(bits))) / 127.0; };
            const std::array<double, 3> axis{snorm8(cluster.cone), snorm8(cluster.cone >> 8U), snorm8(cluster.cone >> 16U)};
            const double cutoff = snorm8(cluster.cone >> 24U);
            const double axis_length = std::sqrt(axis[0] * axis[0] + axis[1] * axis[1] + axis[2] * axis[2]);
            if (!(axis_length > 0.0) || cutoff >= axis_length)
            {
                continue;
            }
            const double widest = std::asin(std::max(cutoff, 0.0) / axis_length);
            const auto first_triangle = load<std::uint32_t>(*decoded, layout.clusters + std::size_t{index} * 16U + 8U);
            for (std::uint32_t triangle = 0; triangle < cluster.triangles; ++triangle)
            {
                const auto word = load<std::uint32_t>(*decoded, layout.triangles + std::size_t{first_triangle + triangle} * 4U);
                std::array<std::array<double, 3>, 3> corners{};
                for (std::uint32_t corner = 0; corner < 3; ++corner)
                {
                    const std::uint32_t local = (word >> (8U * corner)) & 0xFFU;
                    const std::array<float, 3> position = load_vector(*decoded, layout.vertices + std::size_t{first_vertex + local} * stride);
                    corners[corner] = {position[0], position[1], position[2]};
                }
                const std::array<double, 3> u{corners[1][0] - corners[0][0], corners[1][1] - corners[0][1], corners[1][2] - corners[0][2]};
                const std::array<double, 3> v{corners[2][0] - corners[0][0], corners[2][1] - corners[0][1], corners[2][2] - corners[0][2]};
                const std::array<double, 3> normal{u[1] * v[2] - u[2] * v[1], u[2] * v[0] - u[0] * v[2], u[0] * v[1] - u[1] * v[0]};
                const double length = std::sqrt(normal[0] * normal[0] + normal[1] * normal[1] + normal[2] * normal[2]);
                if (!(length > 0.0))
                {
                    continue;
                }
                const double cosine = (normal[0] * axis[0] + normal[1] * axis[1] + normal[2] * axis[2]) / (length * axis_length);
                if (std::acos(std::clamp(cosine, -1.0, 1.0)) > widest + 1e-3)
                {
                    if (!report(std::format("cluster {}: triangle {} faces outside its backface cone", record.first_cluster + index, triangle)))
                    {
                        return problems;
                    }
                    break;
                }
            }
        }
    }

    // Monotonic spheres and errors from each group to the groups made of its simplification; levels increase; meshes agree;
    // the pages of those groups are dependencies of its page; terminal groups exactly in the root pages.
    for (std::uint32_t index = 0; index < view.cluster_count(); ++index)
    {
        const GeometryCluster cluster = view.cluster(index);
        if (cluster.refined == GEOMETRY_NO_GROUP)
        {
            continue;
        }
        const GeometryGroup group = view.group(cluster.group);
        const GeometryGroup refined = view.group(cluster.refined);
        if (!contains(group.sphere, refined.sphere) || !(group.error >= refined.error) || refined.level >= group.level || refined.mesh != group.mesh)
        {
            if (!report(std::format("group {} is not monotonic over group {} (cluster {})", cluster.group, cluster.refined, index)))
            {
                return problems;
            }
        }
        if (group.page != refined.page)
        {
            const GeometryPage page = view.page(refined.page);
            bool listed = false;
            for (std::uint32_t entry = 0; entry < page.dependency_count && !listed; ++entry)
            {
                listed = view.dependency(page.first_dependency + entry) == group.page;
            }
            if (!listed && !report(std::format("page {} does not depend on page {} (cluster {})", refined.page, group.page, index)))
            {
                return problems;
            }
        }
    }
    for (std::uint32_t index = 0; index < view.group_count(); ++index)
    {
        const GeometryGroup group = view.group(index);
        if (std::isinf(group.error) != (group.page < view.root_page_count())
            && !report(std::format("group {} is {} but in a {} page", index, std::isinf(group.error) ? "terminal" : "not terminal", group.page < view.root_page_count() ? "root" : "streamed")))
        {
            return problems;
        }
    }

    // Each hierarchy: every child covers everything below it (each group checked against every child on its path); every
    // group of the mesh reached once.
    std::vector<std::uint8_t> reached(view.group_count(), 0);
    for (std::uint32_t mesh = 0; mesh < view.mesh_count(); ++mesh)
    {
        struct Visit
        {
            std::uint32_t node = 0;
            std::uint32_t depth = 0;
            std::array<GeometryChild, MAXIMUM_GEOMETRY_HIERARCHY_DEPTH + 1> path{}; // the children leading to it
        };
        std::vector<Visit> pending{{.node = view.mesh(mesh).root_node, .depth = 0}};
        while (!pending.empty())
        {
            Visit visit = std::move(pending.back());
            pending.pop_back();
            for (std::uint32_t slot = 0; slot < view.hierarchy_width(); ++slot)
            {
                const GeometryChild child = view.child(visit.node, slot);
                if (child.kind == GeometryChildKind::EMPTY)
                {
                    continue;
                }
                visit.path[visit.depth] = child;
                if (child.kind == GeometryChildKind::NODE)
                {
                    Visit next{.node = child.index, .depth = visit.depth + 1, .path = visit.path};
                    pending.push_back(next);
                    continue;
                }
                for (std::uint32_t index = child.index; index < child.index + child.count; ++index)
                {
                    const GeometryGroup group = view.group(index);
                    ++reached[index];
                    bool covered = group.mesh == mesh;
                    for (std::uint32_t level = 0; level <= visit.depth && covered; ++level)
                    {
                        covered = contains(visit.path[level].sphere, group.sphere) && visit.path[level].error >= group.error;
                    }
                    if (!covered && !report(std::format("group {} is not covered by the hierarchy of mesh {} above it", index, mesh)))
                    {
                        return problems;
                    }
                }
            }
        }
    }
    for (std::uint32_t index = 0; index < view.group_count(); ++index)
    {
        if (reached[index] != 1 && !report(std::format("group {} is reached {} times by the hierarchies", index, reached[index])))
        {
            return problems;
        }
    }
    return problems;
}

// =================================================================================================
// Binary glTF export
// =================================================================================================

auto
decode_geometry_clusters(const GeometryView& view,
                         GeometryPageReader& data,
                         std::span<const std::uint32_t> clusters,
                         bool weld) -> std::expected<GeometryTriangles, AssetError>
{
    // Each page decoded once; with welding, a vertex per position (its bits: borders decode to the same floats).
    std::map<std::uint32_t, std::vector<std::byte>> pages;
    std::unordered_map<std::uint64_t, std::vector<std::uint32_t>> welded;
    const auto position_key = [](const std::array<float, 3>& position) -> std::uint64_t
    {
        return xxhash64(std::as_bytes(std::span{position}), 0);
    };
    GeometryTriangles result{};
    const std::uint32_t stride = view.vertex_stride();
    const bool normals = has_any(view.attributes(), GeometryAttribute::NORMAL);
    const bool uvs = has_any(view.attributes(), GeometryAttribute::UV0);
    std::vector<std::uint32_t> remap;
    for (const std::uint32_t index : clusters)
    {
        if (index >= view.cluster_count())
        {
            return corrupt("a virtualized geometry's decoding names a cluster it does not have");
        }
        const GeometryCluster cluster = view.cluster(index);
        const GeometryGroup group = view.group(cluster.group);
        auto found = pages.find(group.page);
        if (found == pages.end())
        {
            std::expected<std::vector<std::byte>, AssetError> decoded = decode_geometry_page(view, data, group.page);
            if (!decoded)
            {
                return std::unexpected(decoded.error());
            }
            found = pages.emplace(group.page, std::move(*decoded)).first;
        }
        const std::vector<std::byte>& page = found->second;
        const GeometryPage record = view.page(group.page);
        const GeometryPageLayout layout = geometry_page_layout(record.cluster_count, load<std::uint32_t>(page, DECODED_VERTICES),
                                                               load<std::uint32_t>(page, DECODED_TRIANGLES), stride);
        const std::size_t table = layout.clusters + std::size_t{index - record.first_cluster} * GEOMETRY_DECODED_CLUSTER_BYTES;
        const auto first_vertex = load<std::uint32_t>(page, table + DECODED_FIRST_VERTEX);
        const auto first_triangle = load<std::uint32_t>(page, table + DECODED_FIRST_TRIANGLE);
        remap.assign(cluster.vertices, 0);
        for (std::uint32_t vertex = 0; vertex < cluster.vertices; ++vertex)
        {
            const std::size_t at = layout.vertices + std::size_t{first_vertex + vertex} * stride;
            const std::array<float, 3> position = load_vector(page, at);
            if (weld)
            {
                std::vector<std::uint32_t>& same = welded[position_key(position)];
                const auto existing = std::ranges::find_if(same, [&](std::uint32_t other) { return result.positions[other] == position; });
                if (existing != same.end())
                {
                    remap[vertex] = *existing;
                    continue;
                }
                same.push_back(static_cast<std::uint32_t>(result.positions.size()));
            }
            remap[vertex] = static_cast<std::uint32_t>(result.positions.size());
            result.positions.push_back(position);
            std::size_t word = at + 12;
            if (normals)
            {
                result.normals.push_back(octahedral_vector(load<std::uint32_t>(page, word)));
                word += 4;
            }
            if (uvs)
            {
                result.uvs.push_back(half_pair(load<std::uint32_t>(page, word)));
            }
        }
        for (std::uint32_t triangle = 0; triangle < cluster.triangles; ++triangle)
        {
            const auto word = load<std::uint32_t>(page, layout.triangles + std::size_t{first_triangle + triangle} * 4U);
            for (std::uint32_t corner = 0; corner < 3; ++corner)
            {
                result.indices.push_back(remap[(word >> (8U * corner)) & 0xFFU]);
            }
        }
    }
    return result;
}

auto
geometry_clusters_error(const GeometryView& view,
                        std::span<const std::uint32_t> clusters) noexcept -> float
{
    float error = 0.0F;
    for (const std::uint32_t index : clusters)
    {
        const GeometryCluster cluster = view.cluster(index);
        if (cluster.refined != GEOMETRY_NO_GROUP)
        {
            error = std::max(error, view.group(cluster.refined).error);
        }
    }
    return error;
}

auto
export_geometry_gltf(const GeometryView& view,
                     GeometryPageReader& data,
                     std::span<const std::uint32_t> clusters) -> std::expected<std::vector<std::byte>, AssetError>
{
    // Each mesh's clusters, in the order given, decoded together.
    std::map<std::uint32_t, std::vector<std::uint32_t>> mesh_clusters;
    for (const std::uint32_t index : clusters)
    {
        if (index >= view.cluster_count())
        {
            return corrupt("a virtualized geometry's export names a cluster it does not have");
        }
        mesh_clusters[view.group(view.cluster(index).group).mesh].push_back(index);
    }
    struct Primitive
    {
        std::vector<float> positions{};
        std::vector<float> normals{};
        std::vector<float> uvs{};
        std::vector<std::uint32_t> indices{};
        std::array<float, 3> minimum{std::numeric_limits<float>::max(), std::numeric_limits<float>::max(), std::numeric_limits<float>::max()};
        std::array<float, 3> maximum{std::numeric_limits<float>::lowest(), std::numeric_limits<float>::lowest(), std::numeric_limits<float>::lowest()};
    };
    std::map<std::uint32_t, Primitive> meshes;
    const bool normals = has_any(view.attributes(), GeometryAttribute::NORMAL);
    const bool uvs = has_any(view.attributes(), GeometryAttribute::UV0);
    for (const auto& [mesh, indices] : mesh_clusters)
    {
        std::expected<GeometryTriangles, AssetError> triangles = decode_geometry_clusters(view, data, indices, false);
        if (!triangles)
        {
            return std::unexpected(triangles.error());
        }
        Primitive& primitive = meshes[mesh];
        for (const std::array<float, 3>& position : triangles->positions)
        {
            for (std::size_t axis = 0; axis < 3; ++axis)
            {
                primitive.positions.push_back(position[axis]);
                primitive.minimum[axis] = std::min(primitive.minimum[axis], position[axis]);
                primitive.maximum[axis] = std::max(primitive.maximum[axis], position[axis]);
            }
        }
        for (const std::array<float, 3>& normal : triangles->normals)
        {
            primitive.normals.insert(primitive.normals.end(), normal.begin(), normal.end());
        }
        for (const std::array<float, 2>& uv : triangles->uvs)
        {
            primitive.uvs.insert(primitive.uvs.end(), uv.begin(), uv.end());
        }
        primitive.indices = std::move(triangles->indices);
    }

    // The binary chunk (positions, normals, texture coordinates, indices of each mesh) and the JSON describing it.
    std::vector<std::byte> binary;
    std::string views;
    std::string accessors;
    std::string mesh_json;
    std::string nodes;
    const auto append = [&](std::span<const std::byte> bytes, std::uint32_t target) -> std::size_t {
        const auto view_index = static_cast<std::size_t>(std::ranges::count(views, '{'));
        views += std::format("{}{{\"buffer\":0,\"byteOffset\":{},\"byteLength\":{},\"target\":{}}}", views.empty() ? "" : ",", binary.size(), bytes.size(), target);
        binary.insert(binary.end(), bytes.begin(), bytes.end());
        binary.resize(static_cast<std::size_t>(align_up(binary.size(), 4)));
        return view_index;
    };
    std::size_t accessor_count = 0;
    const auto accessor = [&](std::size_t buffer_view, std::size_t count, std::string_view type, std::uint32_t component, std::string_view extra) -> std::size_t {
        accessors += std::format("{}{{\"bufferView\":{},\"componentType\":{},\"count\":{},\"type\":\"{}\"{}}}", accessors.empty() ? "" : ",", buffer_view, component,
                                 count, type, extra);
        return accessor_count++;
    };
    std::size_t mesh_index = 0;
    for (const auto& [mesh, primitive] : meshes)
    {
        const std::size_t vertices = primitive.positions.size() / 3;
        const std::size_t position = accessor(append(std::as_bytes(std::span{primitive.positions}), 34962), vertices, "VEC3", 5126,
                                              std::format(",\"min\":[{},{},{}],\"max\":[{},{},{}]", primitive.minimum[0], primitive.minimum[1], primitive.minimum[2],
                                                          primitive.maximum[0], primitive.maximum[1], primitive.maximum[2]));
        std::string attributes = std::format("\"POSITION\":{}", position);
        if (normals)
        {
            attributes += std::format(",\"NORMAL\":{}", accessor(append(std::as_bytes(std::span{primitive.normals}), 34962), vertices, "VEC3", 5126, ""));
        }
        if (uvs)
        {
            attributes += std::format(",\"TEXCOORD_0\":{}", accessor(append(std::as_bytes(std::span{primitive.uvs}), 34962), vertices, "VEC2", 5126, ""));
        }
        const std::size_t indices = accessor(append(std::as_bytes(std::span{primitive.indices}), 34963), primitive.indices.size(), "SCALAR", 5125, "");
        mesh_json += std::format("{}{{\"name\":\"mesh{}\",\"primitives\":[{{\"attributes\":{{{}}},\"indices\":{},\"mode\":4}}]}}", mesh_json.empty() ? "" : ",", mesh,
                                 attributes, indices);
        nodes += std::format("{}{{\"mesh\":{}}}", nodes.empty() ? "" : ",", mesh_index);
        ++mesh_index;
    }
    std::string scene_nodes;
    for (std::size_t index = 0; index < mesh_index; ++index)
    {
        scene_nodes += std::format("{}{}", index == 0 ? "" : ",", index);
    }
    std::string json = std::format("{{\"asset\":{{\"version\":\"2.0\",\"generator\":\"gfx assets\"}},\"scene\":0,\"scenes\":[{{\"nodes\":[{}]}}],\"nodes\":[{}],"
                                   "\"meshes\":[{}],\"buffers\":[{{\"byteLength\":{}}}],\"bufferViews\":[{}],\"accessors\":[{}]}}",
                                   scene_nodes, nodes, mesh_json, binary.size(), views, accessors);
    json.resize(static_cast<std::size_t>(align_up(json.size(), 4)), ' ');

    // The container: header, JSON chunk, binary chunk.
    std::vector<std::byte> glb(12 + 8 + json.size() + 8 + binary.size());
    const std::span<std::byte> out{glb};
    store_little_endian(out, 0, std::uint32_t{0x46546C67});
    store_little_endian(out, 4, std::uint32_t{2});
    store_little_endian(out, 8, static_cast<std::uint32_t>(glb.size()));
    store_little_endian(out, 12, static_cast<std::uint32_t>(json.size()));
    store_little_endian(out, 16, std::uint32_t{0x4E4F534A});
    std::ranges::copy(std::as_bytes(std::span{json}), glb.begin() + 20);
    const std::size_t chunk = 20 + json.size();
    store_little_endian(out, chunk, static_cast<std::uint32_t>(binary.size()));
    store_little_endian(out, chunk + 4, std::uint32_t{0x004E4942});
    std::ranges::copy(binary, glb.begin() + static_cast<std::ptrdiff_t>(chunk + 8));
    return glb;
}

// =================================================================================================
// The asset
// =================================================================================================

auto
GeometryAsset::decode(const DecodeInput& input) -> std::expected<GeometryAsset, AssetError>
{
    GeometryAsset asset{};
    asset.bytes.assign(input.bytes.begin(), input.bytes.end());
    std::expected<GeometryView, AssetError> view = GeometryView::parse(asset.bytes);
    if (!view)
    {
        return std::unexpected(view.error());
    }
    asset.view = *view;
    asset.materials.assign(input.dependencies.begin(), input.dependencies.end());
    for (std::uint32_t mesh = 0; mesh < asset.view.mesh_count() && !asset.materials.empty(); ++mesh)
    {
        if (asset.view.mesh(mesh).material >= asset.materials.size())
        {
            return corrupt("a virtualized geometry's mesh names a material slot it has no dependency for");
        }
    }
    return asset;
}

auto
GeometryAsset::placeholder() -> GeometryAsset
{
    return GeometryAsset{};
}

} // namespace gfx::assets
