// The renderer's Scene on the CPU: handles, checks, geometry planned within its budget, record uploads with last frame's place,
// large worlds relative to the origin; and the Renderer refusing devices that lack what it needs.
#include <gtest/gtest.h>

import std;
import gfx;
import gfx.core.math;
import gfx.renderer;
import gfx.tests.fake_backend;

namespace
{

using namespace gfx;
using namespace gfx::renderer;

/// A unit cube's 24 vertices (4 per face) and 36 indices.
auto
cube_vertices() -> std::vector<MeshVertex>
{
    std::vector<MeshVertex> vertices{};
    const std::array<Vector3, 6> normals{Vector3{.x = 1}, Vector3{.x = -1}, Vector3{.y = 1}, Vector3{.y = -1}, Vector3{.z = 1}, Vector3{.z = -1}};
    for (const Vector3 normal : normals)
    {
        const Vector3 tangent = std::abs(normal.y) > 0.5F ? Vector3{.x = 1} : Vector3{.y = 1};
        const Vector3 bitangent = cross(normal, tangent);
        for (const auto [u, v] : std::array<std::pair<float, float>, 4>{{{-1, -1}, {1, -1}, {1, 1}, {-1, 1}}})
        {
            vertices.push_back({.position = (normal + tangent * u + bitangent * v) * 0.5F, .normal = normal, .uv = {.x = u, .y = v}});
        }
    }
    return vertices;
}

auto
cube_indices() -> std::vector<std::uint32_t>
{
    std::vector<std::uint32_t> indices{};
    for (std::uint32_t face = 0; face < 6; ++face)
    {
        const std::uint32_t base = face * 4;
        indices.insert(indices.end(), {base, base + 1, base + 2, base, base + 2, base + 3});
    }
    return indices;
}

constexpr SceneDescription SMALL{.maximum_instances = 64, .maximum_meshes = 8, .maximum_materials = 8, .maximum_vertices = 1024, .maximum_indices = 2048};

TEST(SceneTest, HandlesNameLiveObjectsOnly)
{
    Scene scene{SMALL};
    const std::vector<MeshVertex> vertices = cube_vertices();
    const std::vector<std::uint32_t> indices = cube_indices();
    const MeshHandle cube = scene.add_mesh({.vertices = vertices, .indices = indices, .debug_name = "cube"});
    const MaterialHandle material = scene.add_material({});
    const InstanceHandle first = scene.add_instance({.mesh = cube, .material = material});
    EXPECT_TRUE(scene.contains(first));
    scene.remove_instance(first);
    EXPECT_FALSE(scene.contains(first));
    EXPECT_THROW(scene.set_transform(first, {}), InvalidHandleError);
    EXPECT_THROW(scene.remove_instance(InstanceHandle{}), InvalidHandleError);

    // The slot is reused with another generation: the old handle still names nothing.
    const InstanceHandle second = scene.add_instance({.mesh = cube, .material = material});
    EXPECT_EQ(scene.slot(second), 0U);
    EXPECT_FALSE(scene.contains(first));
    EXPECT_TRUE(scene.contains(second));
    try
    {
        scene.set_flags(first, InstanceFlag::HIDDEN);
        FAIL() << "a removed instance's handle was accepted";
    }
    catch (const InvalidHandleError& error)
    {
        EXPECT_EQ(error.handle_type(), "Instance");
        EXPECT_NE(std::string_view{error.what()}.find("[gfx::renderer::SCENE]"), std::string_view::npos) << error.what();
    }
}

TEST(SceneTest, MeshesAreCheckedWhole)
{
    Scene scene{SMALL};
    const std::vector<MeshVertex> vertices = cube_vertices();
    const std::vector<std::uint32_t> indices = cube_indices();
    const auto refused = [&scene](const MeshDescription& description, std::string_view expected)
    {
        try
        {
            (void)scene.add_mesh(description);
            ADD_FAILURE() << "accepted: " << expected;
        }
        catch (const InvalidUsageError& error)
        {
            EXPECT_NE(error.problem().find(expected), std::string_view::npos) << error.problem();
        }
    };
    refused({.vertices = {}, .indices = indices}, "no vertices");
    refused({.vertices = vertices, .indices = std::span{indices}.first(4)}, "not a positive multiple of 3");
    std::vector<std::uint32_t> past = indices;
    past[5] = 99;
    refused({.vertices = vertices, .indices = past}, "index 5 is 99");
    std::vector<MeshVertex> broken = vertices;
    broken[3].position.y = std::numeric_limits<float>::quiet_NaN();
    refused({.vertices = broken, .indices = indices}, "vertex 3");

    // The pool: 1024 vertices hold 42 cubes of 24.
    for (std::uint32_t mesh = 0; mesh < SMALL.maximum_meshes; ++mesh)
    {
        (void)scene.add_mesh({.vertices = vertices, .indices = indices});
    }
    refused({.vertices = vertices, .indices = indices}, "holds its 8 meshes");
    EXPECT_EQ(scene.statistics().meshes, 8U);
    EXPECT_EQ(scene.statistics().vertices, 8U * 24U);
}

TEST(SceneTest, ObjectsInUseCannotBeRemoved)
{
    Scene scene{SMALL};
    const std::vector<MeshVertex> vertices = cube_vertices();
    const std::vector<std::uint32_t> indices = cube_indices();
    const MeshHandle cube = scene.add_mesh({.vertices = vertices, .indices = indices, .debug_name = "cube"});
    const MaterialHandle red = scene.add_material({.base_color = {.x = 1, .w = 1}});
    const MaterialHandle blue = scene.add_material({.base_color = {.z = 1, .w = 1}});
    const InstanceHandle instance = scene.add_instance({.mesh = cube, .material = red});
    EXPECT_THROW(scene.remove_mesh(cube), InvalidUsageError);
    EXPECT_THROW(scene.remove_material(red), InvalidUsageError);
    scene.set_material(instance, blue);
    scene.remove_material(red);
    EXPECT_THROW(scene.remove_material(blue), InvalidUsageError);
    EXPECT_THROW(scene.add_material({.roughness = 1.5F}), InvalidUsageError);
    EXPECT_THROW(scene.add_instance({.mesh = cube, .material = blue, .transform = {.scale = {.x = 1, .y = 0, .z = 1}}}), InvalidUsageError);
    scene.remove_instance(instance);
    scene.remove_mesh(cube);
    scene.remove_material(blue);
    EXPECT_EQ(scene.statistics().meshes, 0U);
    EXPECT_EQ(scene.statistics().vertices, 0U);
}

TEST(SceneTest, GeometryIsPlannedWithinTheBudgetAndDrawnWhenWhole)
{
    Scene scene{SMALL};
    const std::vector<MeshVertex> vertices = cube_vertices();
    const std::vector<std::uint32_t> indices = cube_indices();
    const MeshHandle cube = scene.add_mesh({.vertices = vertices, .indices = indices});
    const GpuMesh pending = scene.mesh_record(cube);
    EXPECT_EQ(pending.index_count, 0U);
    EXPECT_EQ(pending.vertex_count, 24U);
    EXPECT_FLOAT_EQ(pending.radius, std::sqrt(0.75F));

    // 24 vertices of 24 bytes and 36 indices of 4: 720 bytes, in budgets of 200 bytes (whole elements only).
    std::vector<std::byte> staging(200);
    std::vector<std::byte> uploaded_vertices(24 * sizeof(GpuVertex));
    std::vector<std::byte> uploaded_indices(36 * 4);
    std::uint32_t frames = 0;
    while (!scene.mesh_resident(cube))
    {
        std::vector<GeometryCopy> copies{};
        scene.plan_geometry(staging, copies);
        for (const GeometryCopy& copy : copies)
        {
            EXPECT_LE(copy.staging_offset + copy.size, staging.size());
            ASSERT_NE(copy.target, GeometryTarget::IES_TABLES);
            const bool indices_copy = copy.target == GeometryTarget::INDICES;
            std::vector<std::byte>& destination = indices_copy ? uploaded_indices : uploaded_vertices;
            const std::uint64_t base = indices_copy ? std::uint64_t{pending.first_index} * 4 : std::uint64_t{pending.first_vertex} * sizeof(GpuVertex);
            std::memcpy(destination.data() + (copy.destination_offset - base), staging.data() + copy.staging_offset, copy.size);
        }
        ++frames;
        ASSERT_LT(frames, 10U);
    }
    EXPECT_EQ(frames, 4U);
    EXPECT_EQ(scene.mesh_record(cube).index_count, 36U);
    EXPECT_EQ(std::memcmp(uploaded_indices.data(), indices.data(), uploaded_indices.size()), 0);
    for (std::uint32_t vertex = 0; vertex < 24; ++vertex)
    {
        GpuVertex packed{};
        std::memcpy(static_cast<void*>(&packed), uploaded_vertices.data() + vertex * sizeof(GpuVertex), sizeof(GpuVertex));
        EXPECT_EQ(packed.position[0], vertices[vertex].position.x);
        EXPECT_EQ(packed.normal, pack_octahedral_normal(vertices[vertex].normal));
    }
}

/// The instance entries of a record upload: slot → record.
auto
instance_entries(std::span<const std::byte> staging,
                 const RecordUploads& uploads) -> std::map<std::uint32_t, GpuInstance>
{
    std::map<std::uint32_t, GpuInstance> entries{};
    const auto* words = reinterpret_cast<const std::uint32_t*>(staging.data());
    for (std::uint32_t entry = 0; entry < uploads.instance_count; ++entry)
    {
        const std::uint32_t word = uploads.instance_word + entry * (1 + RENDERER_INSTANCE_WORDS);
        GpuInstance record{};
        std::memcpy(static_cast<void*>(&record), words + word + 1, sizeof(record));
        entries[words[word]] = record;
    }
    return entries;
}

TEST(SceneTest, InstancesCarryLastFramesPlaceUntilTheySettle)
{
    Scene scene{SMALL};
    const std::vector<MeshVertex> vertices = cube_vertices();
    const std::vector<std::uint32_t> indices = cube_indices();
    const MeshHandle cube = scene.add_mesh({.vertices = vertices, .indices = indices});
    const MaterialHandle material = scene.add_material({});
    const InstanceHandle box = scene.add_instance({.mesh = cube, .material = material, .transform = {.translation = {.x = 1.0}}});
    std::vector<std::byte> staging(64 * 1024);
    const WorldPoint origin{};

    // Added: uploaded once, last frame's place = its place.
    std::map<std::uint32_t, GpuInstance> entries = instance_entries(staging, scene.write_records(staging, origin));
    ASSERT_EQ(entries.size(), 1U);
    EXPECT_EQ(entries[0].model[3], 1.0F);
    EXPECT_EQ(entries[0].previous_model[3], 1.0F);
    EXPECT_EQ(entries[0].flags, GPU_INSTANCE_LIVE);
    EXPECT_TRUE(instance_entries(staging, scene.write_records(staging, origin)).empty());

    // Moved: this frame's record has both places; the next one settles; then nothing.
    scene.set_transform(box, {.translation = {.x = 2.0}});
    entries = instance_entries(staging, scene.write_records(staging, origin));
    ASSERT_EQ(entries.size(), 1U);
    EXPECT_EQ(entries[0].model[3], 2.0F);
    EXPECT_EQ(entries[0].previous_model[3], 1.0F);
    entries = instance_entries(staging, scene.write_records(staging, origin));
    ASSERT_EQ(entries.size(), 1U);
    EXPECT_EQ(entries[0].previous_model[3], 2.0F);
    EXPECT_TRUE(instance_entries(staging, scene.write_records(staging, origin)).empty());

    // Teleported: no motion, one upload.
    scene.set_transform(box, {.translation = {.x = 5.0}}, true);
    entries = instance_entries(staging, scene.write_records(staging, origin));
    ASSERT_EQ(entries.size(), 1U);
    EXPECT_EQ(entries[0].previous_model[3], 5.0F);
    EXPECT_TRUE(instance_entries(staging, scene.write_records(staging, origin)).empty());

    // Hidden: uploaded as not live; removed: uploaded as empty.
    scene.set_flags(box, InstanceFlag::HIDDEN);
    entries = instance_entries(staging, scene.write_records(staging, origin));
    EXPECT_EQ(entries[0].flags & GPU_INSTANCE_LIVE, 0U);
    scene.remove_instance(box);
    entries = instance_entries(staging, scene.write_records(staging, origin));
    EXPECT_EQ(entries[0].flags, 0U);
}

TEST(SceneTest, RecordUploadsThatDoNotFitWaitForTheNextFrame)
{
    Scene scene{SMALL};
    const std::vector<MeshVertex> vertices = cube_vertices();
    const std::vector<std::uint32_t> indices = cube_indices();
    const MeshHandle cube = scene.add_mesh({.vertices = vertices, .indices = indices});
    const MaterialHandle material = scene.add_material({});
    for (std::uint32_t instance = 0; instance < 20; ++instance)
    {
        (void)scene.add_instance({.mesh = cube, .material = material, .transform = {.translation = {.x = instance * 2.0}}});
    }
    // The mesh, the material and 6 instances fit in 1 KiB.
    std::vector<std::byte> staging(1024);
    std::set<std::uint32_t> uploaded{};
    std::uint32_t frames = 0;
    while (uploaded.size() < 20)
    {
        const RecordUploads uploads = scene.write_records(staging, {});
        EXPECT_LE(uploads.bytes, staging.size());
        for (const auto& [slot, record] : instance_entries(staging, uploads))
        {
            EXPECT_EQ(record.model[3], static_cast<float>(slot) * 2.0F);
            uploaded.insert(slot);
        }
        ++frames;
        ASSERT_LT(frames, 10U);
    }
    EXPECT_EQ(scene.statistics().dirty_records, 0U);
    EXPECT_GE(frames, 3U);
}

TEST(SceneTest, LargeWorldsUploadTheSameRecordsRelativeToTheirOrigin)
{
    // Translations made exactly representable in double: relative to an origin on the grid, the floats are the same bits.
    const Quaternion rotation = normalized(Quaternion{.x = 0.2F, .y = 0.7F, .z = -0.1F, .w = 0.68F});
    const InstanceTransform near{.translation = {.x = 3.25, .y = -1.5, .z = 17.125}, .rotation = rotation, .scale = {.x = 1.5F, .y = 0.5F, .z = 2.0F}};
    const WorldPoint far_origin = WorldPoint{.x = 3.0 * 1048576.0, .y = 0.0, .z = -2.0 * 1048576.0}.snapped(RENDERER_ORIGIN_GRID);
    InstanceTransform far = near;
    far.translation = {.x = near.translation.x + far_origin.x, .y = near.translation.y + far_origin.y, .z = near.translation.z + far_origin.z};
    EXPECT_EQ(model_rows(near, {}), model_rows(far, far_origin));
    EXPECT_EQ((WorldPoint{.x = 1536.4, .y = -511.0, .z = -2049.0}.snapped(1024.0)), (WorldPoint{.x = 2048.0, .y = -0.0, .z = -2048.0}));
    // The rows place the mesh as the transform says.
    const Vector3 placed = apply_model_rows(model_rows(near, {}), {.x = 1.0F});
    const Vector3 expected = rotate(rotation, Vector3{.x = 1.5F}) + Vector3{.x = 3.25F, .y = -1.5F, .z = 17.125F};
    EXPECT_NEAR(placed.x, expected.x, 1e-5F);
    EXPECT_NEAR(placed.y, expected.y, 1e-5F);
    EXPECT_NEAR(placed.z, expected.z, 1e-5F);
}

TEST(SceneTest, FreedGeometryIsReused)
{
    Scene scene{SMALL};
    const std::vector<MeshVertex> vertices = cube_vertices();
    const std::vector<std::uint32_t> indices = cube_indices();
    const MeshHandle first = scene.add_mesh({.vertices = vertices, .indices = indices});
    const MeshHandle second = scene.add_mesh({.vertices = vertices, .indices = indices});
    const std::uint32_t first_vertex = scene.mesh_record(first).first_vertex;
    EXPECT_EQ(scene.mesh_record(second).first_vertex, first_vertex + 24);
    scene.remove_mesh(first);
    const MeshHandle third = scene.add_mesh({.vertices = vertices, .indices = indices});
    EXPECT_EQ(scene.mesh_record(third).first_vertex, first_vertex);
    EXPECT_FALSE(scene.contains(first));
    EXPECT_TRUE(scene.contains(third));
}

TEST(RendererDeviceTest, DevicesLackingWhatTheRendererNeedsAreRefused)
{
    // Every feature the renderer needs but one: the error names that one.
    const std::array needed{DeviceFeature::DEPTH_CLAMP, DeviceFeature::SHADER_CLIP_DISTANCE, DeviceFeature::MULTI_DRAW_INDIRECT,
                            DeviceFeature::DRAW_INDIRECT_COUNT, DeviceFeature::DRAW_INDIRECT_FIRST_INSTANCE, DeviceFeature::GEOMETRY_SHADER};
    for (const DeviceFeature missing : {DeviceFeature::DRAW_INDIRECT_COUNT, DeviceFeature::DEPTH_CLAMP, DeviceFeature::SHADER_CLIP_DISTANCE})
    {
        std::vector<DeviceFeature> features{CORE_FEATURES.begin(), CORE_FEATURES.end()};
        std::ranges::copy_if(needed, std::back_inserter(features), [missing](DeviceFeature feature) { return feature != missing; });
        tests::FakePhysicalDevice physical{PhysicalDeviceType::DISCRETE_GPU, features};
        tests::FakeDevice device{physical};
        try
        {
            const Renderer renderer{device};
            ADD_FAILURE() << "a device without " << to_string(missing) << " was accepted";
        }
        catch (const BackendCapabilityError& error)
        {
            EXPECT_EQ(error.capability(), to_string(missing));
            EXPECT_NE(std::string_view{error.what()}.find("[gfx::renderer::DEVICE]"), std::string_view::npos) << error.what();
        }
    }
}

} // namespace
