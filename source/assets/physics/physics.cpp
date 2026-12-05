// PhysicsAsset: cooked physics data built into the physics library's shapes (see physics.cppm).
module gfx.assets.physics;

import std;
import gfx.core.errors;

namespace gfx::assets
{

namespace
{

// The stored kinds follow the physics library's for the shapes it has.
static_assert(std::to_underlying(PhysicsShapeKind::SPHERE) == std::to_underlying(physics::ShapeKind::SPHERE));
static_assert(std::to_underlying(PhysicsShapeKind::CAPSULE) == std::to_underlying(physics::ShapeKind::CAPSULE));
static_assert(std::to_underlying(PhysicsShapeKind::CYLINDER) == std::to_underlying(physics::ShapeKind::CYLINDER));
static_assert(std::to_underlying(PhysicsShapeKind::CONE) == std::to_underlying(physics::ShapeKind::CONE));
static_assert(std::to_underlying(PhysicsShapeKind::BOX) == std::to_underlying(physics::ShapeKind::BOX));
static_assert(std::to_underlying(PhysicsShapeKind::CONVEX_HULL) == std::to_underlying(physics::ShapeKind::CONVEX_HULL));
static_assert(std::to_underlying(PhysicsShapeKind::TRIANGLE_MESH) == std::to_underlying(physics::ShapeKind::TRIANGLE_MESH));
static_assert(std::to_underlying(PhysicsShapeKind::HEIGHT_FIELD) == std::to_underlying(physics::ShapeKind::HEIGHT_FIELD));
static_assert(std::to_underlying(PhysicsShapeKind::COMPOUND) == std::to_underlying(physics::ShapeKind::COMPOUND));

[[nodiscard]] auto
to_vector(const std::array<float, 3>& point) noexcept -> Vector3
{
    return Vector3{.x = point[0], .y = point[1], .z = point[2]};
}

[[nodiscard]] auto
to_vectors(std::span<const std::array<float, 3>> points) -> std::vector<Vector3>
{
    std::vector<Vector3> vectors;
    vectors.reserve(points.size());
    for (const std::array<float, 3>& point : points)
    {
        vectors.push_back(to_vector(point));
    }
    return vectors;
}

} // namespace

auto
make_physics_shape(const PhysicsShapeData& data) -> std::shared_ptr<const physics::Shape>
{
    const std::array<float, 4>& p = data.parameters;
    switch (data.kind)
    {
        case PhysicsShapeKind::SPHERE:
            return physics::make_shape(physics::SphereShape{.radius = p[0]});
        case PhysicsShapeKind::CAPSULE:
            return physics::make_shape(physics::CapsuleShape{.half_height = p[0], .radius = p[1]});
        case PhysicsShapeKind::CYLINDER:
            return physics::make_shape(physics::CylinderShape{.half_height = p[0], .radius = p[1]});
        case PhysicsShapeKind::CONE:
            return physics::make_shape(physics::ConeShape{.half_height = p[0], .radius = p[1]});
        case PhysicsShapeKind::BOX:
            return physics::make_shape(physics::BoxShape{.half_extents = {.x = p[0], .y = p[1], .z = p[2]}, .radius = p[3]});
        case PhysicsShapeKind::CONVEX_HULL:
        {
            const std::vector<Vector3> points = to_vectors(data.points);
            return physics::make_shape(physics::HullShape::from_points(points, p[0]));
        }
        case PhysicsShapeKind::TRIANGLE_MESH:
        {
            const std::vector<Vector3> vertices = to_vectors(data.points);
            return physics::make_shape(physics::TriangleMeshShape{physics::TriangleMeshDescription{.vertices = vertices, .triangles = data.triangles, .two_sided = data.two_sided}});
        }
        case PhysicsShapeKind::HEIGHT_FIELD:
        {
            const std::mdspan<const float, std::dextents<std::size_t, 2>> heights{data.heights.data(), std::size_t{data.rows}, std::size_t{data.columns}};
            return physics::make_shape(physics::HeightFieldShape{physics::HeightFieldDescription{.heights = heights, .scale = {.x = p[0], .y = p[1], .z = p[2]}}});
        }
        case PhysicsShapeKind::COMPOUND:
        {
            std::vector<physics::CompoundChild> children;
            children.reserve(data.children.size());
            for (const PhysicsShapeChild& child : data.children)
            {
                children.push_back(physics::CompoundChild{
                    .shape = make_physics_shape(child.shape),
                    .pose = Transform{.position = to_vector(child.position),
                                      .orientation = Quaternion{.x = child.rotation[0], .y = child.rotation[1], .z = child.rotation[2], .w = child.rotation[3]}}});
            }
            return physics::make_shape(physics::CompoundShape{std::move(children)});
        }
        default:
            throw InvalidUsageError({.backend = BackendIdentity{AssetSubsystem::CORE},
                                    .operation = "make_physics_shape",
                                    .problem = "a tetrahedral mesh is not a collision shape",
                                    .suggestion = "read it with make_tetrahedral_mesh()"});
    }
}

auto
make_tetrahedral_mesh(const PhysicsShapeData& data) -> physics::TetrahedralMesh
{
    if (data.kind != PhysicsShapeKind::TETRAHEDRAL_MESH)
    {
        throw InvalidUsageError({.backend = BackendIdentity{AssetSubsystem::CORE},
                                .operation = "make_tetrahedral_mesh",
                                .problem = "the physics data is a collision shape",
                                .suggestion = "read it with make_physics_shape()"});
    }
    return physics::TetrahedralMesh{.positions = to_vectors(data.points), .tetrahedra = data.tetrahedra};
}

auto
PhysicsAsset::decode(const DecodeInput& input) -> std::expected<PhysicsAsset, AssetError>
{
    const std::expected<PhysicsShapeData, AssetError> data = read_physics_shape(input.bytes);
    if (!data)
    {
        return std::unexpected(data.error());
    }
    try
    {
        PhysicsAsset asset{};
        if (data->kind == PhysicsShapeKind::TETRAHEDRAL_MESH)
        {
            asset.volume = std::make_shared<const physics::TetrahedralMesh>(make_tetrahedral_mesh(*data));
        }
        else
        {
            asset.shape = make_physics_shape(*data);
        }
        return asset;
    }
    catch (const std::bad_alloc&)
    {
        return std::unexpected(AssetError{.code = AssetErrorCode::OUT_OF_MEMORY, .message = "no memory for the physics data"});
    }
    catch (const Error&)
    {
        return std::unexpected(AssetError{.code = AssetErrorCode::DECODE_FAILED, .message = "the physics library refused the geometry"});
    }
}

} // namespace gfx::assets
