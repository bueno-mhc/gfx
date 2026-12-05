// Physics data (AM5.3): the cooked format (GPHY) in every kind round-tripped, refused when damaged, its problems named;
// gfx::assets_physics building the physics library's shapes and tetrahedral meshes from it; physics.tetgen through the
// conformance harness and cooked into a pack, loaded by the AssetManager and made into a soft-body volume; scenes cooked with
// collision shapes per mesh.
#include <gtest/gtest.h>

import std;
import gfx.core.binary;
import gfx.assets.physics;
import gfx.assets.import;
import gfx.tests.assets_support;

#include "import_conformance.hpp"
#include "bridge_test_support.hpp"

namespace
{

using namespace gfx;
using namespace gfx::assets;
using gfx::tests::ScratchDirectory;
using gfx::tests::text_bytes;

auto
test_name() -> std::string
{
    const testing::TestInfo* information = testing::UnitTest::GetInstance()->current_test_info();
    return std::format("{}_{}", information->test_suite_name(), information->name());
}

/// A box's eight corners (half extent 0.5).
auto
cube_corners() -> std::vector<std::array<float, 3>>
{
    std::vector<std::array<float, 3>> corners;
    for (int corner = 0; corner < 8; ++corner)
    {
        corners.push_back({(corner & 1) != 0 ? 0.5F : -0.5F, (corner & 2) != 0 ? 0.5F : -0.5F, (corner & 4) != 0 ? 0.5F : -0.5F});
    }
    return corners;
}

/// One shape of every kind (named by their kind's index).
auto
all_kinds() -> std::vector<PhysicsShapeData>
{
    std::vector<PhysicsShapeData> shapes;
    shapes.push_back(PhysicsShapeData{.kind = PhysicsShapeKind::SPHERE, .parameters = {0.5F}});
    shapes.push_back(PhysicsShapeData{.kind = PhysicsShapeKind::CAPSULE, .parameters = {0.4F, 0.2F}});
    shapes.push_back(PhysicsShapeData{.kind = PhysicsShapeKind::CYLINDER, .parameters = {0.5F, 0.3F}});
    shapes.push_back(PhysicsShapeData{.kind = PhysicsShapeKind::CONE, .parameters = {0.6F, 0.4F}});
    shapes.push_back(PhysicsShapeData{.kind = PhysicsShapeKind::BOX, .parameters = {0.5F, 1.0F, 1.5F, 0.05F}});
    PhysicsShapeData hull{.kind = PhysicsShapeKind::CONVEX_HULL, .points = cube_corners()};
    hull.points.push_back({0.0F, 0.0F, 0.0F});
    shapes.push_back(hull);
    shapes.push_back(PhysicsShapeData{.kind = PhysicsShapeKind::TRIANGLE_MESH,
                                      .two_sided = true,
                                      .points = {{0, 0, 0}, {1, 0, 0}, {1, 0, 1}, {0, 0, 1}},
                                      .triangles = {{0, 2, 1}, {0, 3, 2}}});
    PhysicsShapeData field{.kind = PhysicsShapeKind::HEIGHT_FIELD, .parameters = {1.0F, 2.0F, 0.5F}, .rows = 3, .columns = 4};
    for (std::uint32_t at = 0; at < 12; ++at)
    {
        field.heights.push_back(static_cast<float>(at % 5) * 0.25F);
    }
    shapes.push_back(field);
    const PhysicsShapeData inner{.kind = PhysicsShapeKind::COMPOUND, .children = {{.position = {0, 1, 0}, .shape = shapes[0]}}};
    shapes.push_back(PhysicsShapeData{.kind = PhysicsShapeKind::COMPOUND,
                                      .children = {{.position = {1, 0, 0}, .shape = shapes[4]},
                                                   {.position = {-1, 0, 0}, .rotation = {0, 0, 0.6F, 0.8F}, .shape = inner}}});
    shapes.push_back(PhysicsShapeData{.kind = PhysicsShapeKind::TETRAHEDRAL_MESH,
                                      .points = {{0, 0, 0}, {1, 0, 0}, {0, 1, 0}, {0, 0, 1}},
                                      .tetrahedra = {{0, 1, 2, 3}}});
    return shapes;
}

TEST(PhysicsDataTest, EveryKindRoundTripsAndDamagedBytesAreRefused)
{
    for (const PhysicsShapeData& shape : all_kinds())
    {
        SCOPED_TRACE(to_string(shape.kind));
        const std::expected<std::vector<std::byte>, AssetError> bytes = write_physics_shape(shape);
        ASSERT_TRUE(bytes) << bytes.error().message;
        EXPECT_EQ(*write_physics_shape(shape), *bytes) << "deterministic";
        const std::expected<PhysicsShapeData, AssetError> read = read_physics_shape(*bytes);
        ASSERT_TRUE(read) << read.error().message;
        EXPECT_EQ(*read, shape);
        // Truncated: refused; mutated: refused, or read and built (to a shape or a refusal), never a crash.
        for (std::size_t length = 0; length < bytes->size(); ++length)
        {
            EXPECT_FALSE(read_physics_shape(std::span{*bytes}.first(length))) << length;
        }
        std::mt19937 random{static_cast<std::uint32_t>(shape.kind) + 1};
        for (int mutation = 0; mutation < 500; ++mutation)
        {
            std::vector<std::byte> damaged = *bytes;
            damaged[random() % damaged.size()] = static_cast<std::byte>(random() & 0xFFU);
            if (read_physics_shape(damaged))
            {
                (void)PhysicsAsset::decode({.bytes = damaged});
            }
        }
    }
}

TEST(PhysicsDataTest, InvalidGeometryIsRefusedWithItsReason)
{
    const std::vector<PhysicsShapeData> shapes = all_kinds();
    std::vector<std::pair<PhysicsShapeData, std::string_view>> wrong;
    wrong.emplace_back(PhysicsShapeData{.kind = PhysicsShapeKind::SPHERE, .parameters = {-1.0F}}, "sphere");
    wrong.emplace_back(PhysicsShapeData{.kind = PhysicsShapeKind::CONVEX_HULL, .points = {{0, 0, 0}, {1, 0, 0}, {0, 1, 0}}}, "convex hull");
    PhysicsShapeData mesh = shapes[6];
    mesh.triangles[1][2] = 7;
    wrong.emplace_back(mesh, "triangle mesh");
    PhysicsShapeData field = shapes[7];
    field.heights.pop_back();
    wrong.emplace_back(field, "height field");
    wrong.emplace_back(PhysicsShapeData{.kind = PhysicsShapeKind::COMPOUND}, "compound");
    wrong.emplace_back(PhysicsShapeData{.kind = PhysicsShapeKind::COMPOUND, .children = {{.shape = shapes[9]}}}, "tetrahedral mesh is not");
    PhysicsShapeData deep = shapes[0];
    for (int level = 0; level < 9; ++level)
    {
        deep = PhysicsShapeData{.kind = PhysicsShapeKind::COMPOUND, .children = {{.shape = deep}}};
    }
    wrong.emplace_back(deep, "nested");
    wrong.emplace_back(PhysicsShapeData{.kind = PhysicsShapeKind::COMPOUND, .children = {{.rotation = {0, 0, 0, 2}, .shape = shapes[0]}}}, "unit quaternion");
    PhysicsShapeData not_finite = shapes[5];
    not_finite.points[3][1] = std::numeric_limits<float>::quiet_NaN();
    wrong.emplace_back(not_finite, "not finite");
    for (const auto& [shape, reason] : wrong)
    {
        const std::expected<std::vector<std::byte>, AssetError> bytes = write_physics_shape(shape);
        ASSERT_FALSE(bytes) << reason;
        EXPECT_NE(bytes.error().message.find(reason), std::string_view::npos) << bytes.error().message;
    }
}

TEST(PhysicsAssetTest, CookedDataBuildsThePhysicsLibrarysShapes)
{
    const std::vector<PhysicsShapeData> shapes = all_kinds();
    std::vector<PhysicsAsset> assets;
    for (const PhysicsShapeData& shape : shapes)
    {
        const std::vector<std::byte> bytes = *write_physics_shape(shape);
        std::expected<PhysicsAsset, AssetError> asset = PhysicsAsset::decode({.bytes = bytes});
        ASSERT_TRUE(asset) << to_string(shape.kind) << ": " << asset.error().message;
        assets.push_back(std::move(*asset));
    }
    EXPECT_EQ(assets[0].shape->get_if<physics::SphereShape>()->radius, 0.5F);
    EXPECT_EQ(assets[1].shape->get_if<physics::CapsuleShape>()->half_height, 0.4F);
    EXPECT_EQ(assets[2].shape->get_if<physics::CylinderShape>()->radius, 0.3F);
    EXPECT_EQ(assets[3].shape->get_if<physics::ConeShape>()->half_height, 0.6F);
    const physics::BoxShape* box = assets[4].shape->get_if<physics::BoxShape>();
    ASSERT_NE(box, nullptr);
    EXPECT_EQ(box->half_extents.z, 1.5F);
    EXPECT_EQ(box->radius, 0.05F);
    EXPECT_EQ(assets[5].shape->get_if<physics::HullShape>()->view().vertices.size(), 8U) << "the center is inside";
    const physics::TriangleMeshShape* mesh = assets[6].shape->get_if<physics::TriangleMeshShape>();
    ASSERT_NE(mesh, nullptr);
    EXPECT_EQ(mesh->triangles().size(), 2U);
    EXPECT_TRUE(mesh->two_sided());
    const physics::HeightFieldShape* field = assets[7].shape->get_if<physics::HeightFieldShape>();
    ASSERT_NE(field, nullptr);
    EXPECT_EQ(field->rows(), 3U);
    EXPECT_EQ(field->columns(), 4U);
    const physics::CompoundShape* compound = assets[8].shape->get_if<physics::CompoundShape>();
    ASSERT_NE(compound, nullptr);
    ASSERT_EQ(compound->children().size(), 2U);
    EXPECT_EQ(compound->children()[0].pose.position.x, 1.0F);
    EXPECT_EQ(compound->children()[1].pose.orientation.z, 0.6F);
    EXPECT_EQ(compound->children()[1].shape->kind(), physics::ShapeKind::COMPOUND);
    EXPECT_EQ(assets[9].shape, nullptr);
    ASSERT_NE(assets[9].volume, nullptr);
    EXPECT_EQ(assets[9].volume->tetrahedra.size(), 1U);
    EXPECT_EQ(physics::volume_preset(*assets[9].volume).particles.size(), 4U);

    // Points that make no hull (all in a plane): the physics library refuses them when the asset loads.
    const PhysicsShapeData flat{.kind = PhysicsShapeKind::CONVEX_HULL, .points = {{0, 0, 0}, {1, 0, 0}, {0, 0, 1}, {1, 0, 1}}};
    const std::expected<PhysicsAsset, AssetError> refused = PhysicsAsset::decode({.bytes = *write_physics_shape(flat)});
    ASSERT_FALSE(refused);
    EXPECT_EQ(refused.error().code, AssetErrorCode::DECODE_FAILED);
}

/// TetGen's files for @p mesh (1-based indices, an attribute and a marker column, comments; every other tetrahedron's corners
/// given the other way round).
auto
tetgen_files(const physics::TetrahedralMesh& mesh) -> std::pair<std::string, std::string>
{
    std::string node = std::format("# a box\n{} 3 1 1\n", mesh.positions.size());
    for (std::size_t at = 0; at < mesh.positions.size(); ++at)
    {
        node += std::format("  {} {} {} {} 7 0  # vertex\n", at + 1, mesh.positions[at].x, mesh.positions[at].y, mesh.positions[at].z);
    }
    std::string element = std::format("{} 4 0\n", mesh.tetrahedra.size());
    for (std::size_t at = 0; at < mesh.tetrahedra.size(); ++at)
    {
        std::array<std::uint32_t, 4> corners = mesh.tetrahedra[at];
        if (at % 2 == 1)
        {
            std::swap(corners[0], corners[1]);
        }
        element += std::format("{} {} {} {} {}\n", at + 1, corners[0] + 1, corners[1] + 1, corners[2] + 1, corners[3] + 1);
    }
    return {node, element};
}

/// A tetrahedron's corners in order (orientation aside).
auto
sorted_corners(std::span<const std::array<std::uint32_t, 4>> tetrahedra) -> std::vector<std::array<std::uint32_t, 4>>
{
    std::vector<std::array<std::uint32_t, 4>> sorted;
    for (std::array<std::uint32_t, 4> corners : tetrahedra)
    {
        std::ranges::sort(corners);
        sorted.push_back(corners);
    }
    std::ranges::sort(sorted);
    return sorted;
}

TEST(PhysicsAssetTest, TetGenMeshesCookIntoVolumes)
{
    const ScratchDirectory directory{test_name()};
    const physics::TetrahedralMesh box = physics::tetrahedral_box({.cells = {2, 2, 2}});
    const auto [node, element] = tetgen_files(box);
    gfx::tests::write_file(directory.file("box.node"), text_bytes(node));
    gfx::tests::write_file(directory.file("box.ele"), text_bytes(element));
    const physics::TetrahedralMesh reference = physics::read_tetgen_mesh(node, element);

    // The importer through the harness (its .ele read through the FileSource), and its refusals.
    const FileSource files{directory.file("")};
    std::vector<std::pair<std::string, std::vector<std::byte>>> corpus;
    corpus.emplace_back(directory.file("box.node"), text_bytes(node));
    gfx::tests::check_conformance(*make_tetgen_importer(), std::span{corpus}, PhysicsImportSettings{}, &files);
    const std::unique_ptr<PhysicsImporter> importer = make_tetgen_importer();
    const std::vector<std::byte> node_bytes = text_bytes(node);
    const std::expected<ImportedPhysics, ImportError> alone = importer->import({.bytes = node_bytes, .path = directory.file("lonely.node")}, {}, ImportContext{.files = &files});
    ASSERT_FALSE(alone);
    EXPECT_EQ(alone.error().code, ImportErrorCode::INPUT_OUTPUT);
    gfx::tests::write_file(directory.file("broken.ele"), text_bytes("1 4 0\n1 1 2 3 999\n"));
    const std::expected<ImportedPhysics, ImportError> broken = importer->import({.bytes = node_bytes, .path = directory.file("broken.node")}, {}, ImportContext{.files = &files});
    ASSERT_FALSE(broken);
    EXPECT_EQ(broken.error().code, ImportErrorCode::CORRUPT);
    EXPECT_NE(broken.error().message.find(".ele line 2"), std::string::npos) << broken.error().message;

    // Sidecars: the physics scale and a scene's collision shapes round-trip; a collision kind other than a mesh or a hull is named.
    AssetMeta sidecar{.guid = generate_asset_guid()};
    sidecar.physics.scale = 2.0F;
    sidecar.scene_collision = PhysicsShapeKind::CONVEX_HULL;
    const std::string sidecar_text = format_meta(sidecar);
    EXPECT_EQ(parse_meta(sidecar_text), sidecar) << sidecar_text;
    std::string sphere_text = sidecar_text;
    sphere_text.replace(sphere_text.find("CONVEX_HULL"), 11, "SPHERE");
    const std::expected<AssetMeta, ImportError> sphere_meta = parse_meta(sphere_text);
    ASSERT_FALSE(sphere_meta);
    EXPECT_NE(sphere_meta.error().message.find("scene/collision"), std::string::npos) << sphere_meta.error().message;

    // Cooked with a scale, packed, loaded: the reference's mesh at twice the size, every tetrahedron oriented positively.
    AssetMeta meta{.guid = generate_asset_guid()};
    meta.physics.scale = 2.0F;
    gfx::tests::write_sidecar(directory, "box.node", meta);
    gfx::tests::cook_into_pack(directory, {"box.node"}, "volumes.gfxpack");
    gfx::tests::PackManager packs{directory.file("volumes.gfxpack")};
    AssetManager& manager = packs.manager();
    manager.register_type<PhysicsAsset>();
    AssetReference<PhysicsAsset> volume = manager.request<PhysicsAsset>(meta.guid);
    ASSERT_EQ(packs.settle(volume), AssetState::READY) << manager.error(volume).message;
    const physics::TetrahedralMesh& loaded = *manager.get(volume).volume;
    ASSERT_EQ(loaded.positions.size(), reference.positions.size());
    for (std::size_t at = 0; at < loaded.positions.size(); ++at)
    {
        EXPECT_FLOAT_EQ(loaded.positions[at].x, 2.0F * reference.positions[at].x);
        EXPECT_FLOAT_EQ(loaded.positions[at].z, 2.0F * reference.positions[at].z);
    }
    EXPECT_EQ(sorted_corners(loaded.tetrahedra), sorted_corners(reference.tetrahedra));
    for (const std::array<std::uint32_t, 4>& tetrahedron : loaded.tetrahedra)
    {
        const Vector3 a = loaded.positions[tetrahedron[0]];
        const Vector3 b = loaded.positions[tetrahedron[1]] - a;
        const Vector3 c = loaded.positions[tetrahedron[2]] - a;
        const Vector3 d = loaded.positions[tetrahedron[3]] - a;
        EXPECT_GT(dot(b, cross(c, d)), 0.0F);
    }
    EXPECT_EQ(physics::volume_preset(loaded).particles.size(), loaded.positions.size());
}

TEST(PhysicsAssetTest, ScenesCookCollisionShapesPerMesh)
{
    // A box mesh (8 corners, 12 triangles): its collision shape as a hull of its positions, or as its triangles.
    ImportedPrimitive box{};
    for (const std::array<float, 3>& corner : cube_corners())
    {
        box.positions.push_back(corner);
    }
    box.indices = {0, 2, 1, 1, 2, 3, 4, 5, 6, 5, 7, 6, 0, 1, 4, 1, 5, 4, 2, 6, 3, 3, 6, 7, 0, 4, 2, 2, 4, 6, 1, 3, 5, 3, 7, 5};
    ImportedScene scene{};
    scene.meshes.push_back(ImportedMeshData{.name = "crate", .primitives = {box}});
    const ImporterRegistry registry = ImporterRegistry::with_builtins();
    const auto collision_of = [&](PhysicsShapeKind kind) -> PhysicsAsset {
        const std::expected<CookedScene, ImportError> cooked = cook_scene(scene, SceneCookSettings{.collision = kind}, registry, {});
        EXPECT_TRUE(cooked);
        const auto part = std::ranges::find(cooked->assets, std::string{"collision/0"}, &CookedSceneAsset::key);
        EXPECT_NE(part, cooked->assets.end());
        EXPECT_EQ(part->type, AssetTypeId::from_name(PHYSICS_ASSET_TYPE_NAME));
        EXPECT_EQ(part->name, "crate");
        return *PhysicsAsset::decode({.bytes = part->bytes});
    };
    EXPECT_EQ(collision_of(PhysicsShapeKind::CONVEX_HULL).shape->get_if<physics::HullShape>()->view().vertices.size(), 8U);
    EXPECT_EQ(collision_of(PhysicsShapeKind::TRIANGLE_MESH).shape->get_if<physics::TriangleMeshShape>()->triangles().size(), 12U);
    const std::expected<CookedScene, ImportError> sphere = cook_scene(scene, SceneCookSettings{.collision = PhysicsShapeKind::SPHERE}, registry, {});
    ASSERT_FALSE(sphere);
    EXPECT_EQ(sphere.error().code, ImportErrorCode::INVALID_CONTENT);
    const std::expected<CookedScene, ImportError> none = cook_scene(scene, SceneCookSettings{}, registry, {});
    ASSERT_TRUE(none);
    EXPECT_EQ(std::ranges::count(none->assets, std::string{"collision/0"}, &CookedSceneAsset::key), 0);
}

} // namespace
