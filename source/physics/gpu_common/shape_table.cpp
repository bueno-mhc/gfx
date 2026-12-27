// GpuShapeTable: records, vertices, hull faces and corners, mesh triangles, the CPU's static hierarchies, height field samples
// and active edges, compound children, built on the CPU and uploaded through a staging buffer, the arrays' bindless indices
// in a table buffer the shaders read (shape_table.glsl).
module;

#include <gfx/profiler.hpp>

module gfx.physics.gpu_common;

import gfx.profiler;

import std;
import gfx.core.math;
import gfx.enums;
import gfx.handles;
import gfx.interface;
import gfx.physics.enums;
import gfx.physics.primitives;
import gfx.physics.shapes;

namespace gfx::physics::gpu_common
{

namespace
{

/// A shape of the table (six vectors: shape_table.glsl's ShapeRecord).
struct GpuShapeRecord
{
    std::uint32_t kind = 0;         ///< ShapeKind's value.
    std::uint32_t flags = 0;        ///< Bit 0: a two-sided mesh.
    std::uint32_t depth = 0;        ///< A compound's nesting (1: of other shapes).
    std::uint32_t reserved = 0;
    std::uint32_t first = 0;        ///< Hull, mesh: first vertex; height field: first sample; compound: first child.
    std::uint32_t count = 0;        ///< Vertices; rows; children.
    std::uint32_t second_first = 0; ///< Hull: first face; mesh: first triangle; height field: first active-edge word.
    std::uint32_t second_count = 0; ///< Faces; triangles; columns.
    std::uint32_t first_node = 0;   ///< A mesh's or compound's static hierarchy: its first node,
    std::uint32_t first_item = 0;   ///< first item,
    std::uint32_t first_box = 0;    ///< and first item box.
    std::uint32_t reserved_hierarchy = 0;
    std::array<float, 3> size{};    ///< Sphere: radius; capsule, cylinder, cone: half height, radius; box: half extents; height field: scale.
    float margin = 0.0F;            ///< The radius around the core.
    std::array<float, 4> bounds_minimum{}; ///< Its box in its own frame.
    std::array<float, 4> bounds_maximum{};
};

/// A hull's face: its plane, then its first corner in the corner array and its corners.
struct GpuHullFace
{
    std::array<float, 4> plane{};
    std::uint32_t first = 0;
    std::uint32_t count = 0;
    std::array<std::uint32_t, 2> reserved{};
};

/// A node of a static hierarchy (the CPU's StaticBvhNode): its box, its first child or item (absolute), its items.
struct GpuStaticNode
{
    std::array<float, 3> minimum{};
    std::uint32_t first = 0;
    std::array<float, 3> maximum{};
    std::uint32_t count = 0;
};

/// A compound's child: its pose in the compound's frame, its shape.
struct GpuChild
{
    std::array<float, 3> position{};
    std::uint32_t shape = 0;
    std::array<float, 4> orientation{};
};
static_assert(sizeof(GpuShapeRecord) == 96 && sizeof(GpuHullFace) == 32 && sizeof(GpuStaticNode) == 32 && sizeof(GpuChild) == 32);

/// The uploads of the shape table, before the passes read it.
constexpr GlobalMemoryBarrier TRANSFER_TO_COMPUTE{.source_stages = PipelineStage::TRANSFER,
                                                  .source_access = MemoryAccess::TRANSFER_WRITE,
                                                  .destination_stages = PipelineStage::COMPUTE_SHADER,
                                                  .destination_access = MemoryAccess::SHADER_STORAGE_READ};

/// The table's arrays, in the order of the table buffer's words (shape_table.glsl's load_tables()).
enum TableArray : std::size_t
{
    RECORDS,
    VERTICES,
    HULL_FACES,
    HULL_INDICES,
    TRIANGLES,
    NODES,
    ITEMS,
    BOXES,
    HEIGHTS,
    EDGES,
    CHILDREN,
    TABLE_ARRAYS,
};

[[nodiscard]] auto
vector_of(Vector3 vector) noexcept -> std::array<float, 4>
{
    return {vector.x, vector.y, vector.z, 0.0F};
}

} // namespace

struct GpuShapeTable::State
{
    State(Device& target,
          std::string_view named)
        : device{target}
        , name{named}
        , tables{buffer(3 * sizeof(GpuVector), "tables")}
    {
        for (std::unique_ptr<Buffer>& array : arrays)
        {
            array = buffer(16, "shape table");
        }
    }

    /// A device-local storage buffer of @p bytes (at least a vector).
    [[nodiscard]] auto buffer(std::uint64_t bytes,
                              std::string_view part) const -> std::unique_ptr<Buffer>
    {
        return device.create_buffer({.size = std::max<std::uint64_t>(bytes, 16),
                                     .usage = BufferUsage::STORAGE | BufferUsage::TRANSFER_DESTINATION | BufferUsage::TRANSFER_SOURCE,
                                     .debug_name = std::format("{}: {}", name, part)});
    }

    /// Appends @p hierarchy (nodes with absolute children and items, items, item boxes) for @p record.
    void append_hierarchy(const StaticBvh& hierarchy,
                          GpuShapeRecord& record)
    {
        record.first_node = static_cast<std::uint32_t>(nodes.size());
        record.first_item = static_cast<std::uint32_t>(items.size());
        record.first_box = static_cast<std::uint32_t>(boxes.size() / 2);
        for (const StaticBvhNode& node : hierarchy.nodes())
        {
            nodes.push_back({.minimum = {node.bounds.minimum.x, node.bounds.minimum.y, node.bounds.minimum.z},
                             .first = (node.is_leaf() ? record.first_item : record.first_node) + node.first,
                             .maximum = {node.bounds.maximum.x, node.bounds.maximum.y, node.bounds.maximum.z},
                             .count = node.count});
        }
        items.insert(items.end(), hierarchy.items().begin(), hierarchy.items().end());
        for (const Aabb& box : hierarchy.boxes())
        {
            boxes.push_back(vector_of(box.minimum));
            boxes.push_back(vector_of(box.maximum));
        }
    }

    /// Adds @p shape (its children first; shapes met before in this addition stored once).
    auto add(const Shape& shape,
             std::unordered_map<const Shape*, std::uint32_t>& added) -> std::uint32_t
    {
        if (const auto known = added.find(&shape); known != added.end())
        {
            return known->second;
        }
        const Aabb local = shape.bounds();
        GpuShapeRecord record{.kind = std::to_underlying(shape.kind()), .bounds_minimum = vector_of(local.minimum), .bounds_maximum = vector_of(local.maximum)};
        std::visit(
            [&](const auto& geometry) {
                using Geometry = std::remove_cvref_t<decltype(geometry)>;
                if constexpr (std::same_as<Geometry, SphereShape>)
                {
                    record.size = {geometry.radius, 0.0F, 0.0F};
                    record.margin = geometry.radius;
                }
                else if constexpr (std::same_as<Geometry, CapsuleShape>)
                {
                    record.size = {geometry.half_height, geometry.radius, 0.0F};
                    record.margin = geometry.radius;
                }
                else if constexpr (std::same_as<Geometry, CylinderShape> || std::same_as<Geometry, ConeShape>)
                {
                    record.size = {geometry.half_height, geometry.radius, 0.0F};
                }
                else if constexpr (std::same_as<Geometry, BoxShape>)
                {
                    record.size = {geometry.half_extents.x, geometry.half_extents.y, geometry.half_extents.z};
                    record.margin = geometry.radius;
                }
                else if constexpr (std::same_as<Geometry, HullShape>)
                {
                    // Vertices, faces with their planes and first corner, corners (vertices of the hull).
                    const HullView hull = geometry.view();
                    record.margin = hull.radius;
                    record.first = static_cast<std::uint32_t>(vertices.size());
                    record.count = static_cast<std::uint32_t>(hull.vertices.size());
                    record.second_first = static_cast<std::uint32_t>(hull_faces.size());
                    record.second_count = static_cast<std::uint32_t>(hull.faces.size());
                    const auto first_index = static_cast<std::uint32_t>(hull_indices.size());
                    for (const Vector3 vertex : hull.vertices)
                    {
                        vertices.push_back(vector_of(vertex));
                    }
                    for (std::size_t face = 0; face < hull.faces.size(); ++face)
                    {
                        const Plane& plane = hull.planes[face];
                        hull_faces.push_back({.plane = {plane.normal.x, plane.normal.y, plane.normal.z, plane.distance},
                                              .first = first_index + hull.faces[face].first,
                                              .count = hull.faces[face].count});
                    }
                    hull_indices.insert(hull_indices.end(), hull.face_vertices.begin(), hull.face_vertices.end());
                }
                else if constexpr (std::same_as<Geometry, TriangleMeshShape>)
                {
                    // Vertices, triangles (absolute vertices, active edges), the static hierarchy.
                    record.flags = geometry.two_sided() ? 1U : 0U;
                    record.first = static_cast<std::uint32_t>(vertices.size());
                    record.count = static_cast<std::uint32_t>(geometry.vertices().size());
                    record.second_first = static_cast<std::uint32_t>(triangles.size());
                    record.second_count = geometry.triangle_count();
                    for (const Vector3 vertex : geometry.vertices())
                    {
                        vertices.push_back(vector_of(vertex));
                    }
                    for (std::uint32_t index = 0; index < geometry.triangle_count(); ++index)
                    {
                        const std::array<std::uint32_t, 3>& corners = geometry.triangles()[index];
                        triangles.push_back({record.first + corners[0], record.first + corners[1], record.first + corners[2], geometry.active_edges(index)});
                    }
                    append_hierarchy(geometry.bvh(), record);
                }
                else if constexpr (std::same_as<Geometry, HeightFieldShape>)
                {
                    // Samples as given (row by row), each triangle's active edges, the scale.
                    record.first = static_cast<std::uint32_t>(heights.size());
                    record.count = geometry.rows();
                    record.second_first = static_cast<std::uint32_t>(edges.size());
                    record.second_count = geometry.columns();
                    record.size = {geometry.scale().x, geometry.scale().y, geometry.scale().z};
                    const auto samples = geometry.heights();
                    for (std::size_t row = 0; row < samples.extent(0); ++row)
                    {
                        for (std::size_t column = 0; column < samples.extent(1); ++column)
                        {
                            heights.push_back(samples[row, column]);
                        }
                    }
                    for (std::uint32_t index = 0; index < geometry.triangle_count(); ++index)
                    {
                        edges.push_back(geometry.active_edges(index));
                    }
                }
                else
                {
                    // A compound: its children's shapes, then its children (their shapes and poses), its hierarchy.
                    std::vector<std::uint32_t> child_shapes;
                    std::uint32_t deepest = 0;
                    for (const CompoundChild& child : geometry.children())
                    {
                        child_shapes.push_back(add(*child.shape, added));
                        deepest = std::max(deepest, shape_records[child_shapes.back()].depth);
                    }
                    record.depth = deepest + 1;
                    record.first = static_cast<std::uint32_t>(children.size());
                    record.count = static_cast<std::uint32_t>(geometry.children().size());
                    for (std::size_t index = 0; index < geometry.children().size(); ++index)
                    {
                        const Transform& pose = geometry.children()[index].pose;
                        children.push_back({.position = {pose.position.x, pose.position.y, pose.position.z},
                                            .shape = child_shapes[index],
                                            .orientation = {pose.orientation.x, pose.orientation.y, pose.orientation.z, pose.orientation.w}});
                    }
                    append_hierarchy(geometry.bvh(), record);
                }
            },
            shape.geometry());
        shape_records.push_back(record);
        const auto index = static_cast<std::uint32_t>(shape_records.size() - 1);
        added.emplace(&shape, index);
        return index;
    }

    Device& device;
    std::string name{};

    // The shape table on the CPU, and on the GPU once uploaded (its arrays, their indices in the table buffer).
    std::vector<GpuShapeRecord> shape_records{};
    std::vector<GpuVector> vertices{};
    std::vector<GpuHullFace> hull_faces{};
    std::vector<std::uint32_t> hull_indices{};
    std::vector<std::array<std::uint32_t, 4>> triangles{};
    std::vector<GpuStaticNode> nodes{};
    std::vector<std::uint32_t> items{};
    std::vector<GpuVector> boxes{};
    std::vector<float> heights{};
    std::vector<std::uint32_t> edges{};
    std::vector<GpuChild> children{};
    bool pending_upload = false;
    std::array<std::unique_ptr<Buffer>, TABLE_ARRAYS> arrays{};
    std::unique_ptr<Buffer> tables{};
    std::unique_ptr<Buffer> staging{}; ///< The last upload's (its copies read it until they ran: the device's deleter).
};

GpuShapeTable::GpuShapeTable(Device& device,
                             std::string_view name)
    : m_state{std::make_unique<State>(device, name)}
{
}

GpuShapeTable::~GpuShapeTable() = default;

auto
GpuShapeTable::add(const Shape& shape) -> std::uint32_t
{
    std::unordered_map<const Shape*, std::uint32_t> added;
    const std::uint32_t index = m_state->add(shape, added);
    m_state->pending_upload = true;
    return index;
}

auto
GpuShapeTable::child(std::uint32_t compound,
                     std::uint32_t child) const noexcept -> std::uint32_t
{
    return m_state->children[m_state->shape_records[compound].first + child].shape;
}

auto
GpuShapeTable::count() const noexcept -> std::uint32_t
{
    return static_cast<std::uint32_t>(m_state->shape_records.size());
}

void
GpuShapeTable::upload(ComputeRecorder& recorder,
                      [[maybe_unused]] const PassTimer& passes)
{
    // The whole table again (shapes are few): new arrays, the table buffer naming them, one staging buffer, the copies.
    State& state = *m_state;
    if (!state.pending_upload)
    {
        return;
    }
    PROFILE_GPU_SCOPE("shape table upload", recorder, passes);
    const std::array<std::span<const std::byte>, TABLE_ARRAYS> parts{
        std::as_bytes(std::span{state.shape_records}), std::as_bytes(std::span{state.vertices}), std::as_bytes(std::span{state.hull_faces}),
        std::as_bytes(std::span{state.hull_indices}),  std::as_bytes(std::span{state.triangles}), std::as_bytes(std::span{state.nodes}),
        std::as_bytes(std::span{state.items}),         std::as_bytes(std::span{state.boxes}),     std::as_bytes(std::span{state.heights}),
        std::as_bytes(std::span{state.edges}),         std::as_bytes(std::span{state.children})};
    std::array<std::uint32_t, 12> indices{};
    for (std::size_t array = 0; array < TABLE_ARRAYS; ++array)
    {
        state.arrays[array] = state.buffer(parts[array].size(), "shape table");
        indices[array] = state.arrays[array]->bindless_index().value();
    }
    std::array<std::uint64_t, TABLE_ARRAYS + 1> offsets{};
    std::uint64_t total = 0;
    for (std::size_t array = 0; array <= TABLE_ARRAYS; ++array)
    {
        offsets[array] = total;
        total += ((array < TABLE_ARRAYS ? parts[array].size() : sizeof(indices)) + 15) / 16 * 16;
    }
    state.staging = state.device.create_buffer({.size = total,
                                                .usage = BufferUsage::TRANSFER_SOURCE,
                                                .location = MemoryLocation::HOST_UPLOAD,
                                                .debug_name = std::format("{}: shape staging", state.name)});
    const std::span<std::byte> mapped = state.staging->mapped_memory();
    for (std::size_t array = 0; array < TABLE_ARRAYS; ++array)
    {
        std::ranges::copy(parts[array], mapped.begin() + static_cast<std::ptrdiff_t>(offsets[array]));
    }
    std::ranges::copy(std::as_bytes(std::span{indices}), mapped.begin() + static_cast<std::ptrdiff_t>(offsets[TABLE_ARRAYS]));
    state.staging->flush_mapped_range();
    for (std::size_t array = 0; array < TABLE_ARRAYS; ++array)
    {
        if (!parts[array].empty())
        {
            const std::array regions{BufferCopyRegion{.source_offset = offsets[array], .size = parts[array].size()}};
            recorder.copy_buffer(state.staging->handle(), state.arrays[array]->handle(), regions);
        }
    }
    const std::array regions{BufferCopyRegion{.source_offset = offsets[TABLE_ARRAYS], .size = sizeof(indices)}};
    recorder.copy_buffer(state.staging->handle(), state.tables->handle(), regions);
    recorder.barrier({.memory_barriers = std::span{&TRANSFER_TO_COMPUTE, 1}});
    state.pending_upload = false;
}

auto
GpuShapeTable::uploaded() const noexcept -> bool
{
    return !m_state->pending_upload;
}

auto
GpuShapeTable::index() const noexcept -> std::uint32_t
{
    return m_state->tables->bindless_index().value();
}

auto
GpuShapeTable::write_primitive(ComputeRecorder& recorder,
                               std::uint32_t index,
                               const Shape& shape,
                               const Buffer& staging,
                               std::span<std::byte> mapped,
                               std::uint64_t offset) -> bool
{
    // The record as add() makes it for these shapes (sizes, margin, box), copied over the one at index.
    const State& state = *m_state;
    const Aabb local = shape.bounds();
    GpuShapeRecord record{.kind = std::to_underlying(shape.kind()), .bounds_minimum = vector_of(local.minimum), .bounds_maximum = vector_of(local.maximum)};
    if (const SphereShape* sphere = shape.get_if<SphereShape>())
    {
        record.size = {sphere->radius, 0.0F, 0.0F};
        record.margin = sphere->radius;
    }
    else if (const CapsuleShape* capsule = shape.get_if<CapsuleShape>())
    {
        record.size = {capsule->half_height, capsule->radius, 0.0F};
        record.margin = capsule->radius;
    }
    else if (const CylinderShape* cylinder = shape.get_if<CylinderShape>())
    {
        record.size = {cylinder->half_height, cylinder->radius, 0.0F};
    }
    else if (const ConeShape* cone = shape.get_if<ConeShape>())
    {
        record.size = {cone->half_height, cone->radius, 0.0F};
    }
    else if (const BoxShape* box = shape.get_if<BoxShape>())
    {
        record.size = {box->half_extents.x, box->half_extents.y, box->half_extents.z};
        record.margin = box->radius;
    }
    else
    {
        return false;
    }
    std::memcpy(mapped.data() + offset, &record, sizeof(record));
    const std::array regions{BufferCopyRegion{.source_offset = offset, .destination_offset = std::uint64_t{index} * sizeof(GpuShapeRecord), .size = sizeof(GpuShapeRecord)}};
    recorder.copy_buffer(staging.handle(), state.arrays[0]->handle(), regions);
    return true;
}

auto
GpuShapeTable::record_bytes() noexcept -> std::uint32_t
{
    return sizeof(GpuShapeRecord);
}

} // namespace gfx::physics::gpu_common
