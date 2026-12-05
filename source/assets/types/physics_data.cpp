// Physics data: its cooked format written and read (docs/asset-formats.md "Cooked physics data").
module gfx.assets.types;

import std;
import gfx.core.binary;
import gfx.assets.enums;
import gfx.assets.errors;

namespace gfx::assets
{

auto
PhysicsShapeData::operator==(const PhysicsShapeData&) const -> bool = default;

namespace
{

// Header (PHYSICS_HEADER_BYTES): magic[4] (0), version u16 (4), reserved u16 (6), nodes u32 (8), reserved u32 (12).
// Node (PHYSICS_NODE_BYTES): kind u8 (0), flags u8 (1; bit 0 two-sided), reserved u16 (2), parameters f32 × 4 (4),
// points u32 (20), triangles u32 (24), tetrahedra u32 (28), rows u32 (32), columns u32 (36), children u32 (40),
// reserved u32 (44); then the points (f32 × 3 each), the triangles (u32 × 3), the tetrahedra (u32 × 4), the heights
// (rows × columns f32); then each child: position f32 × 3, rotation f32 × 4 (PHYSICS_POSE_BYTES), and its node.

constexpr std::uint8_t TWO_SIDED_FLAG = 1;

[[nodiscard]] auto
finite(std::span<const float> values) noexcept -> bool
{
    return std::ranges::all_of(values, [](float value) { return std::isfinite(value); });
}

/// The problem of @p shape at nesting @p depth (0: the root).
[[nodiscard]] auto
problem_at(const PhysicsShapeData& shape,
           std::uint32_t depth) noexcept -> std::optional<std::string_view>
{
    if (std::to_underlying(shape.kind) > std::to_underlying(PhysicsShapeKind::TETRAHEDRAL_MESH))
    {
        return "unknown physics shape kind";
    }
    if (!finite(shape.parameters))
    {
        return "a physics shape's parameters are not finite";
    }
    const auto positive = [&](std::size_t count) { return std::all_of(shape.parameters.begin(), shape.parameters.begin() + static_cast<std::ptrdiff_t>(count), [](float value) { return value > 0.0F; }); };
    const auto in_range = [&](const auto& indices) {
        return std::ranges::all_of(indices, [&](const auto& item) { return std::ranges::all_of(item, [&](std::uint32_t index) { return index < shape.points.size(); }); });
    };
    for (const std::array<float, 3>& point : shape.points)
    {
        if (!finite(point))
        {
            return "a physics shape's point is not finite";
        }
    }
    switch (shape.kind)
    {
        case PhysicsShapeKind::SPHERE:
            return positive(1) ? std::nullopt : std::optional<std::string_view>{"a sphere's radius is positive"};
        case PhysicsShapeKind::CAPSULE:
            return shape.parameters[0] >= 0.0F && shape.parameters[1] > 0.0F ? std::nullopt
                                                                             : std::optional<std::string_view>{"a capsule's half height is 0 or more, its radius positive"};
        case PhysicsShapeKind::CYLINDER:
        case PhysicsShapeKind::CONE:
            return positive(2) ? std::nullopt : std::optional<std::string_view>{"a cylinder's or cone's half height and radius are positive"};
        case PhysicsShapeKind::BOX:
            return positive(3) && shape.parameters[3] >= 0.0F ? std::nullopt
                                                              : std::optional<std::string_view>{"a box's half extents are positive, its rounding 0 or more"};
        case PhysicsShapeKind::CONVEX_HULL:
            if (shape.points.size() < 4 || shape.parameters[0] < 0.0F)
            {
                return "a convex hull has 4 points or more and a rounding of 0 or more";
            }
            return std::nullopt;
        case PhysicsShapeKind::TRIANGLE_MESH:
            if (shape.points.empty() || shape.triangles.empty() || !in_range(shape.triangles))
            {
                return "a triangle mesh has points and triangles whose indices are in range";
            }
            return std::nullopt;
        case PhysicsShapeKind::HEIGHT_FIELD:
            if (shape.rows < 2 || shape.columns < 2 || shape.heights.size() != std::uint64_t{shape.rows} * shape.columns || !positive(3)
                || !finite(shape.heights))
            {
                return "a height field has at least 2 x 2 finite heights and positive spacings";
            }
            return std::nullopt;
        case PhysicsShapeKind::COMPOUND:
            if (shape.children.empty() || depth >= MAXIMUM_PHYSICS_COMPOUND_DEPTH)
            {
                return "a compound has children and is nested at most 8 deep";
            }
            for (const PhysicsShapeChild& child : shape.children)
            {
                const float length = std::hypot(child.rotation[0], child.rotation[1], child.rotation[2]);
                const float norm = std::sqrt(length * length + child.rotation[3] * child.rotation[3]);
                if (!finite(child.position) || !finite(child.rotation) || std::abs(norm - 1.0F) > 1e-3F)
                {
                    return "a compound child's pose is not finite or its rotation not a unit quaternion";
                }
                if (child.shape.kind == PhysicsShapeKind::TETRAHEDRAL_MESH)
                {
                    return "a tetrahedral mesh is not a compound's child";
                }
                if (const std::optional<std::string_view> problem = problem_at(child.shape, depth + 1))
                {
                    return problem;
                }
            }
            return std::nullopt;
        case PhysicsShapeKind::TETRAHEDRAL_MESH:
            if (shape.points.size() < 4 || shape.tetrahedra.empty() || !in_range(shape.tetrahedra))
            {
                return "a tetrahedral mesh has 4 points or more and tetrahedra whose indices are in range";
            }
            return std::nullopt;
    }
    return std::nullopt;
}

[[nodiscard]] auto
count_nodes(const PhysicsShapeData& shape) noexcept -> std::uint32_t
{
    std::uint32_t count = 1;
    for (const PhysicsShapeChild& child : shape.children)
    {
        count += count_nodes(child.shape);
    }
    return count;
}

void
put_u32(std::vector<std::byte>& bytes,
        std::uint32_t value)
{
    const std::size_t at = bytes.size();
    bytes.resize(at + 4);
    store_little_endian<std::uint32_t>(bytes, at, value);
}

void
put_f32(std::vector<std::byte>& bytes,
        float value)
{
    const std::size_t at = bytes.size();
    bytes.resize(at + 4);
    store_little_endian<float>(bytes, at, value);
}

void
write_node(const PhysicsShapeData& shape,
           std::vector<std::byte>& bytes)
{
    const std::size_t at = bytes.size();
    bytes.resize(at + PHYSICS_NODE_BYTES);
    bytes[at] = static_cast<std::byte>(std::to_underlying(shape.kind));
    bytes[at + 1] = static_cast<std::byte>(shape.two_sided ? TWO_SIDED_FLAG : 0);
    for (std::size_t index = 0; index < 4; ++index)
    {
        store_little_endian<float>(bytes, at + 4 + index * 4, shape.parameters[index]);
    }
    store_little_endian<std::uint32_t>(bytes, at + 20, static_cast<std::uint32_t>(shape.points.size()));
    store_little_endian<std::uint32_t>(bytes, at + 24, static_cast<std::uint32_t>(shape.triangles.size()));
    store_little_endian<std::uint32_t>(bytes, at + 28, static_cast<std::uint32_t>(shape.tetrahedra.size()));
    store_little_endian<std::uint32_t>(bytes, at + 32, shape.rows);
    store_little_endian<std::uint32_t>(bytes, at + 36, shape.columns);
    store_little_endian<std::uint32_t>(bytes, at + 40, static_cast<std::uint32_t>(shape.children.size()));
    for (const std::array<float, 3>& point : shape.points)
    {
        for (const float value : point)
        {
            put_f32(bytes, value);
        }
    }
    for (const std::array<std::uint32_t, 3>& triangle : shape.triangles)
    {
        for (const std::uint32_t index : triangle)
        {
            put_u32(bytes, index);
        }
    }
    for (const std::array<std::uint32_t, 4>& tetrahedron : shape.tetrahedra)
    {
        for (const std::uint32_t index : tetrahedron)
        {
            put_u32(bytes, index);
        }
    }
    for (const float height : shape.heights)
    {
        put_f32(bytes, height);
    }
    for (const PhysicsShapeChild& child : shape.children)
    {
        for (const float value : child.position)
        {
            put_f32(bytes, value);
        }
        for (const float value : child.rotation)
        {
            put_f32(bytes, value);
        }
        write_node(child.shape, bytes);
    }
}

/// Reads a node at @p offset (advanced past it); nothing on damaged bytes.
[[nodiscard]] auto
read_node(std::span<const std::byte> bytes,
          std::size_t& offset,
          std::uint32_t depth,
          std::uint32_t& nodes_left) -> std::optional<PhysicsShapeData>
{
    if (depth > MAXIMUM_PHYSICS_COMPOUND_DEPTH || nodes_left == 0 || bytes.size() - offset < PHYSICS_NODE_BYTES)
    {
        return std::nullopt;
    }
    --nodes_left;
    PhysicsShapeData shape{};
    const auto kind = std::to_integer<std::uint8_t>(bytes[offset]);
    const auto flags = std::to_integer<std::uint8_t>(bytes[offset + 1]);
    if (kind > std::to_underlying(PhysicsShapeKind::TETRAHEDRAL_MESH) || (flags & ~TWO_SIDED_FLAG) != 0 || load_little_endian<std::uint16_t>(bytes, offset + 2) != 0
        || load_little_endian<std::uint32_t>(bytes, offset + 44) != 0)
    {
        return std::nullopt;
    }
    shape.kind = static_cast<PhysicsShapeKind>(kind);
    shape.two_sided = (flags & TWO_SIDED_FLAG) != 0;
    for (std::size_t index = 0; index < 4; ++index)
    {
        shape.parameters[index] = load_little_endian<float>(bytes, offset + 4 + index * 4);
    }
    const std::uint64_t points = load_little_endian<std::uint32_t>(bytes, offset + 20);
    const std::uint64_t triangles = load_little_endian<std::uint32_t>(bytes, offset + 24);
    const std::uint64_t tetrahedra = load_little_endian<std::uint32_t>(bytes, offset + 28);
    shape.rows = load_little_endian<std::uint32_t>(bytes, offset + 32);
    shape.columns = load_little_endian<std::uint32_t>(bytes, offset + 36);
    const std::uint64_t children = load_little_endian<std::uint32_t>(bytes, offset + 40);
    offset += PHYSICS_NODE_BYTES;
    // The arrays must fit in what remains before anything is allocated.
    const std::uint64_t heights = std::uint64_t{shape.rows} * shape.columns;
    const std::uint64_t array_bytes = points * 12 + triangles * 12 + tetrahedra * 16 + heights * 4;
    if (array_bytes > bytes.size() - offset || children * (PHYSICS_POSE_BYTES + PHYSICS_NODE_BYTES) > bytes.size() - offset - array_bytes)
    {
        return std::nullopt;
    }
    shape.points.resize(static_cast<std::size_t>(points));
    for (std::array<float, 3>& point : shape.points)
    {
        for (float& value : point)
        {
            value = load_little_endian<float>(bytes, offset);
            offset += 4;
        }
    }
    shape.triangles.resize(static_cast<std::size_t>(triangles));
    for (std::array<std::uint32_t, 3>& triangle : shape.triangles)
    {
        for (std::uint32_t& index : triangle)
        {
            index = load_little_endian<std::uint32_t>(bytes, offset);
            offset += 4;
        }
    }
    shape.tetrahedra.resize(static_cast<std::size_t>(tetrahedra));
    for (std::array<std::uint32_t, 4>& tetrahedron : shape.tetrahedra)
    {
        for (std::uint32_t& index : tetrahedron)
        {
            index = load_little_endian<std::uint32_t>(bytes, offset);
            offset += 4;
        }
    }
    shape.heights.resize(static_cast<std::size_t>(heights));
    for (float& height : shape.heights)
    {
        height = load_little_endian<float>(bytes, offset);
        offset += 4;
    }
    shape.children.reserve(static_cast<std::size_t>(children));
    for (std::uint64_t index = 0; index < children; ++index)
    {
        if (bytes.size() - offset < PHYSICS_POSE_BYTES)
        {
            return std::nullopt;
        }
        PhysicsShapeChild child{};
        for (float& value : child.position)
        {
            value = load_little_endian<float>(bytes, offset);
            offset += 4;
        }
        for (float& value : child.rotation)
        {
            value = load_little_endian<float>(bytes, offset);
            offset += 4;
        }
        std::optional<PhysicsShapeData> node = read_node(bytes, offset, depth + 1, nodes_left);
        if (!node)
        {
            return std::nullopt;
        }
        child.shape = std::move(*node);
        shape.children.push_back(std::move(child));
    }
    return shape;
}

} // namespace

auto
physics_shape_problem(const PhysicsShapeData& shape) noexcept -> std::optional<std::string_view>
{
    return problem_at(shape, 0);
}

auto
write_physics_shape(const PhysicsShapeData& shape) -> std::expected<std::vector<std::byte>, AssetError>
{
    if (const std::optional<std::string_view> problem = physics_shape_problem(shape))
    {
        return std::unexpected(AssetError{.code = AssetErrorCode::DECODE_FAILED, .message = *problem});
    }
    std::vector<std::byte> bytes(PHYSICS_HEADER_BYTES);
    std::memcpy(bytes.data(), PHYSICS_MAGIC.data(), PHYSICS_MAGIC.size());
    store_little_endian<std::uint16_t>(bytes, 4, PHYSICS_FORMAT_VERSION);
    store_little_endian<std::uint32_t>(bytes, 8, count_nodes(shape));
    write_node(shape, bytes);
    return bytes;
}

auto
read_physics_shape(std::span<const std::byte> bytes) -> std::expected<PhysicsShapeData, AssetError>
{
    const auto corrupt = [](std::string_view message) { return std::unexpected(AssetError{.code = AssetErrorCode::CORRUPT, .message = message}); };
    if (bytes.size() < PHYSICS_HEADER_BYTES || std::memcmp(bytes.data(), PHYSICS_MAGIC.data(), PHYSICS_MAGIC.size()) != 0
        || load_little_endian<std::uint16_t>(bytes, 4) != PHYSICS_FORMAT_VERSION || load_little_endian<std::uint16_t>(bytes, 6) != 0
        || load_little_endian<std::uint32_t>(bytes, 12) != 0)
    {
        return corrupt("not cooked physics data (magic GPHY, version 1)");
    }
    std::uint32_t nodes = load_little_endian<std::uint32_t>(bytes, 8);
    std::size_t offset = PHYSICS_HEADER_BYTES;
    std::optional<PhysicsShapeData> shape = read_node(bytes, offset, 0, nodes);
    if (!shape || offset != bytes.size() || nodes != 0)
    {
        return corrupt("cooked physics data's sizes disagree with its header");
    }
    if (const std::optional<std::string_view> problem = physics_shape_problem(*shape))
    {
        return corrupt(*problem);
    }
    return std::move(*shape);
}

} // namespace gfx::assets
