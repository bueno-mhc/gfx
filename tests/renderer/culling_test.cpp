// The culling's CPU reference (gfx.renderer:culling) and the records' packing; the GLSL include's constants against the C++ ones.
#include <gtest/gtest.h>

import std;
import gfx;
import gfx.core.math;
import gfx.camera.interface;
import gfx.renderer;

namespace
{

using namespace gfx;
using namespace gfx::renderer;

/// A view's planes and view-projection for a camera at the origin looking down -Z (the renderer's clip conventions).
struct TestView
{
    std::array<float, 16> view_projection{};
    std::array<float, 24> planes{};
};

auto
test_view(float far_plane = 100.0F) -> TestView
{
    const camera::CameraDescription description{
        .projection = camera::PerspectiveProjection{.vertical_field_of_view = 1.0F, .aspect_ratio = 1.5F, .near_plane = 0.1F, .far_plane = far_plane},
        .clip = {.depth_range = physics::DepthRange::ZERO_TO_ONE, .reversed_depth = true, .y_axis = camera::NormalizedDeviceYAxis::DOWN}};
    const Matrix4 view_projection = camera::view_projection_matrix(description);
    const physics::Frustum frustum = camera::camera_frustum(view_projection, description.clip);
    TestView view{.view_projection = matrix_array(view_projection)};
    for (std::size_t plane = 0; plane < 6; ++plane)
    {
        view.planes[plane * 4] = frustum.planes[plane].normal.x;
        view.planes[plane * 4 + 1] = frustum.planes[plane].normal.y;
        view.planes[plane * 4 + 2] = frustum.planes[plane].normal.z;
        view.planes[plane * 4 + 3] = -frustum.planes[plane].distance;
    }
    return view;
}

/// An instance at @p position (scale 1) and a unit mesh (box ±0.5, sphere radius √0.75).
auto
instance_at(Vector3 position) -> GpuInstance
{
    return GpuInstance{.model = model_rows({.translation = {.x = position.x, .y = position.y, .z = position.z}}, {}), .flags = GPU_INSTANCE_LIVE};
}

constexpr GpuMesh UNIT_MESH{.index_count = 36,
                            .center = {0.0F, 0.0F, 0.0F},
                            .radius = 0.8660254F,
                            .box_minimum = {-0.5F, -0.5F, -0.5F},
                            .box_maximum = {0.5F, 0.5F, 0.5F}};

TEST(RecordPackingTest, OctahedralNormalsAndHalvesRoundTrip)
{
    std::mt19937 generator{7};
    std::normal_distribution<float> gaussian{};
    float largest = 0.0F;
    for (std::uint32_t sample = 0; sample < 20000; ++sample)
    {
        const Vector3 normal = normalized(Vector3{.x = gaussian(generator), .y = gaussian(generator), .z = gaussian(generator)});
        const Vector3 decoded = unpack_octahedral_normal(pack_octahedral_normal(normal));
        largest = std::max(largest, length(decoded - normal));
    }
    EXPECT_LT(largest, 1.0e-4F);
    for (const Vector3 axis : {Vector3{.x = 1}, Vector3{.y = -1}, Vector3{.z = 1}, Vector3{.z = -1}})
    {
        EXPECT_LT(length(unpack_octahedral_normal(pack_octahedral_normal(axis)) - axis), 1.0e-6F);
    }
    EXPECT_EQ(pack_half_pair({.x = 1.0F, .y = -2.0F}), 0x3C00U | (0xC000U << 16U));
}

TEST(CullingTest, SpheresWhollyBehindAPlaneAreCulled)
{
    const TestView view = test_view();
    const auto visible = [&view](Vector3 position) { return sphere_in_frustum(view.planes, instance_sphere(instance_at(position), UNIT_MESH)); };
    EXPECT_TRUE(visible({.z = -10.0F}));
    EXPECT_FALSE(visible({.z = 10.0F}));         // behind the camera
    EXPECT_FALSE(visible({.z = -200.0F}));       // past the far plane
    EXPECT_FALSE(visible({.x = 40.0F, .z = -10.0F}));
    EXPECT_TRUE(visible({.x = 8.6F, .z = -10.0F})); // straddling the right plane
    // Scale grows the sphere.
    GpuInstance large = instance_at({.x = 9.5F, .z = -10.0F});
    EXPECT_FALSE(sphere_in_frustum(view.planes, instance_sphere(large, UNIT_MESH)));
    large.maximum_scale = 3.0F;
    EXPECT_TRUE(sphere_in_frustum(view.planes, instance_sphere(large, UNIT_MESH)));
    // An infinite far plane culls nothing far away.
    const TestView infinite = test_view(camera::INFINITE_FAR_PLANE);
    EXPECT_TRUE(sphere_in_frustum(infinite.planes, instance_sphere(instance_at({.z = -1.0e6F}), UNIT_MESH)));
}

TEST(CullingTest, OcclusionRegionsCoverTheBoxWithAtMostTwoTexelsPerAxis)
{
    const TestView view = test_view();
    constexpr std::uint32_t WIDTH = 480;
    constexpr std::uint32_t HEIGHT = 270;
    const std::uint32_t levels = hierarchical_depth_levels(WIDTH, HEIGHT);
    EXPECT_EQ(levels, 9U);
    EXPECT_EQ(hierarchical_depth_levels(1, 1), 1U);
    EXPECT_EQ(hierarchical_depth_levels(1024, 1), 11U);
    std::mt19937 generator{11};
    std::uniform_real_distribution<float> lateral{-20.0F, 20.0F};
    std::uniform_real_distribution<float> depth{-80.0F, -2.0F};
    std::uint32_t tested = 0;
    for (std::uint32_t sample = 0; sample < 5000; ++sample)
    {
        const ProjectedBox box = project_box(view.view_projection, instance_at({.x = lateral(generator), .y = lateral(generator) * 0.5F, .z = depth(generator)}), UNIT_MESH);
        const std::optional<OcclusionRegion> region = occlusion_region(box, WIDTH, HEIGHT, levels);
        if (!region)
        {
            continue;
        }
        ++tested;
        EXPECT_LE(region->maximum_x - region->minimum_x, 1U);
        EXPECT_LE(region->maximum_y - region->minimum_y, 1U);
        // Every level-0 texel the clamped rectangle touches lies in the region at its level.
        const auto texel = [](float coordinate, std::uint32_t size)
        {
            const auto index = static_cast<std::uint32_t>(std::clamp(coordinate, 0.0F, 1.0F) * static_cast<float>(size));
            return std::min(index, size - 1);
        };
        for (const std::uint32_t x : {texel(box.minimum_u, WIDTH), texel(box.maximum_u, WIDTH)})
        {
            for (const std::uint32_t y : {texel(box.minimum_v, HEIGHT), texel(box.maximum_v, HEIGHT)})
            {
                const std::uint32_t level_x = std::min(x >> region->level, level_size(WIDTH, region->level) - 1);
                const std::uint32_t level_y = std::min(y >> region->level, level_size(HEIGHT, region->level) - 1);
                EXPECT_TRUE(level_x >= region->minimum_x && level_x <= region->maximum_x && level_y >= region->minimum_y && level_y <= region->maximum_y);
            }
        }
    }
    EXPECT_GT(tested, 2000U);
}

TEST(CullingTest, BoxesAreOccludedOnlyBehindTheFarthestDepthOfTheirRegion)
{
    const TestView view = test_view();
    constexpr std::uint32_t WIDTH = 64;
    constexpr std::uint32_t HEIGHT = 64;
    const std::uint32_t levels = hierarchical_depth_levels(WIDTH, HEIGHT);
    const GpuInstance instance = instance_at({.z = -20.0F});
    const ProjectedBox box = project_box(view.view_projection, instance, UNIT_MESH);
    ASSERT_TRUE(box.in_front);
    EXPECT_GT(box.nearest_depth, 0.0F);
    // A wall nearer than the box everywhere: occluded; farther, or a hole: not.
    EXPECT_TRUE(occluded(box, WIDTH, HEIGHT, levels, [&](std::uint32_t, std::uint32_t, std::uint32_t) { return box.nearest_depth * 2.0F; }));
    EXPECT_FALSE(occluded(box, WIDTH, HEIGHT, levels, [&](std::uint32_t, std::uint32_t, std::uint32_t) { return box.nearest_depth * 0.5F; }));
    const OcclusionRegion region = occlusion_region(box, WIDTH, HEIGHT, levels).value();
    EXPECT_FALSE(occluded(box, WIDTH, HEIGHT, levels, [&](std::uint32_t, std::uint32_t x, std::uint32_t y)
                          { return x == region.minimum_x && y == region.minimum_y ? 0.0F : 1.0F; }));
    // A box reaching behind the camera is never occluded.
    const ProjectedBox behind = project_box(view.view_projection, instance_at({.z = 0.2F}), UNIT_MESH);
    EXPECT_FALSE(behind.in_front);
    EXPECT_FALSE(occluded(behind, WIDTH, HEIGHT, levels, [](std::uint32_t, std::uint32_t, std::uint32_t) { return 1.0F; }));
}

/// The #define values of the renderer's GLSL include.
auto
glsl_defines() -> std::map<std::string, std::string>
{
    std::ifstream file{GFX_RENDERER_RECORDS_GLSL};
    std::map<std::string, std::string> defines{};
    std::string line{};
    while (std::getline(file, line))
    {
        std::istringstream words{line};
        std::string directive{};
        std::string name{};
        std::string value{};
        if (words >> directive >> name >> value && directive == "#define")
        {
            defines[name] = value;
        }
    }
    return defines;
}

TEST(RendererShaderTest, TheIncludeDefinesTheLibrarysConstants)
{
    const std::map<std::string, std::string> defines = glsl_defines();
    ASSERT_FALSE(defines.empty()) << GFX_RENDERER_RECORDS_GLSL;
    const auto expect = [&defines](std::string_view name, std::uint32_t value)
    {
        const auto found = defines.find(std::string{name});
        ASSERT_NE(found, defines.end()) << name;
        EXPECT_EQ(found->second, std::format("{}u", value)) << name;
    };
    expect("RENDERER_VERTEX_WORDS", RENDERER_VERTEX_WORDS);
    expect("RENDERER_MESH_WORDS", RENDERER_MESH_WORDS);
    expect("RENDERER_MATERIAL_WORDS", RENDERER_MATERIAL_WORDS);
    expect("RENDERER_INSTANCE_WORDS", RENDERER_INSTANCE_WORDS);
    expect("RENDERER_VIEW_WORDS", RENDERER_VIEW_WORDS);
    expect("RENDERER_DRAW_WORDS", RENDERER_DRAW_WORDS);
    expect("RENDERER_COUNTER_WORDS", RENDERER_COUNTER_WORDS);
    expect("RENDERER_CULLING_WORKGROUP", RENDERER_CULLING_WORKGROUP);
    expect("RENDERER_IMAGE_WORKGROUP", RENDERER_IMAGE_WORKGROUP);
    expect("RENDERER_OCCLUSION_TEXELS", RENDERER_OCCLUSION_TEXELS);
    expect("RENDERER_DEBUG_DEPTH_LEVEL", RENDERER_DEBUG_DEPTH_LEVEL);
    expect("GPU_INSTANCE_LIVE", GPU_INSTANCE_LIVE);
    expect("GPU_INSTANCE_FLAG_SHIFT", GPU_INSTANCE_FLAG_SHIFT);
    expect("GPU_VIEW_HISTORY_VALID", GPU_VIEW_HISTORY_VALID);
    expect("INSTANCE_FLAG_NO_OCCLUSION_CULLING", static_cast<std::uint32_t>(InstanceFlag::NO_OCCLUSION_CULLING));
    for (std::uint32_t counter = 0; counter < ENUMERATOR_COUNT<RendererCounter>; ++counter)
    {
        expect(std::format("COUNTER_{}", to_string(static_cast<RendererCounter>(counter))), counter);
    }
    for (std::uint32_t view = 0; view < ENUMERATOR_COUNT<DebugView>; ++view)
    {
        expect(std::format("DEBUG_VIEW_{}", to_string(static_cast<DebugView>(view))), view);
    }
    for (std::uint32_t mode = 0; mode < ENUMERATOR_COUNT<CullingMode>; ++mode)
    {
        expect(std::format("CULLING_{}", to_string(static_cast<CullingMode>(mode))), mode);
    }
    for (std::uint32_t model = 0; model < ENUMERATOR_COUNT<ShadingModel>; ++model)
    {
        expect(std::format("SHADING_MODEL_{}", to_string(static_cast<ShadingModel>(model))), model);
    }
    for (std::uint32_t mode = 0; mode < ENUMERATOR_COUNT<AlphaMode>; ++mode)
    {
        expect(std::format("ALPHA_MODE_{}", to_string(static_cast<AlphaMode>(mode))), mode);
    }
    for (std::uint32_t slot = 0; slot < ENUMERATOR_COUNT<TextureSlot>; ++slot)
    {
        expect(std::format("TEXTURE_SLOT_{}", to_string(static_cast<TextureSlot>(slot))), slot);
    }
    for (std::uint32_t kind = 0; kind < ENUMERATOR_COUNT<LightKind>; ++kind)
    {
        expect(std::format("LIGHT_KIND_{}", to_string(static_cast<LightKind>(kind))), kind);
    }
    expect("RENDERER_LIGHT_WORDS", RENDERER_LIGHT_WORDS);
    expect("RENDERER_TEXTURE_SLOT_WORDS", RENDERER_TEXTURE_SLOT_WORDS);
    expect("RENDERER_MATERIAL_TEXTURES_WORD", RENDERER_MATERIAL_TEXTURES_WORD);
    expect("RENDERER_DRAW_LISTS", RENDERER_DRAW_LISTS);
    expect("RENDERER_LIST_COUNTERS", RENDERER_LIST_COUNTERS);
    expect("RENDERER_TRANSPARENT_LISTS", RENDERER_TRANSPARENT_LISTS);
    expect("RENDERER_TRANSPARENT_LIST_COUNTERS", RENDERER_TRANSPARENT_LIST_COUNTERS);
    expect("RENDERER_MAXIMUM_TRANSPARENCY_LAYERS", RENDERER_MAXIMUM_TRANSPARENCY_LAYERS);
    expect("RENDERER_DFG_SIZE", RENDERER_DFG_SIZE);
    expect("RENDERER_DFG_SAMPLES", RENDERER_DFG_SAMPLES);
    expect("RENDERER_SHEEN_ALBEDO_STEPS", RENDERER_SHEEN_ALBEDO_STEPS);
    expect("RENDERER_MATERIAL_EXTENSION_WORD", RENDERER_MATERIAL_EXTENSION_WORD);
    expect("RENDERER_MATERIAL_EXTENSION_TEXTURES_WORD", RENDERER_MATERIAL_EXTENSION_TEXTURES_WORD);
    expect("RENDERER_CLUSTER_COLUMNS", RENDERER_CLUSTER_COLUMNS);
    expect("RENDERER_CLUSTER_ROWS", RENDERER_CLUSTER_ROWS);
    expect("RENDERER_CLUSTER_SLICES", RENDERER_CLUSTER_SLICES);
    expect("RENDERER_CLUSTER_LIGHTS", RENDERER_CLUSTER_LIGHTS);
    expect("RENDERER_CLUSTER_WORDS", RENDERER_CLUSTER_WORDS);
    expect("RENDERER_SHADING_MODELS", RENDERER_SHADING_MODELS);
    expect("RENDERER_TILE_HEADER_WORDS", RENDERER_TILE_HEADER_WORDS);
    expect("IES_TABLE_VERTICAL", IES_TABLE_VERTICAL);
    expect("IES_TABLE_HORIZONTAL", IES_TABLE_HORIZONTAL);
    expect("NO_TEXTURE", NO_TEXTURE);
    expect("NO_IES_PROFILE", NO_IES_PROFILE);
    expect("GPU_VIEW_ORTHOGRAPHIC", GPU_VIEW_ORTHOGRAPHIC);

    // The tuning constants the shaders read as floats: written to the float's value (parsed back, the same float).
    const auto expect_float = [&defines](std::string_view name, float value)
    {
        const auto found = defines.find(std::string{name});
        ASSERT_NE(found, defines.end()) << name;
        EXPECT_EQ(static_cast<float>(std::stod(found->second)), value) << name << " = " << found->second;
    };
    expect_float("RENDERER_CONTACT_SHADOW_THICKNESS", RENDERER_CONTACT_SHADOW_THICKNESS);
    expect_float("RENDERER_CLEARCOAT_F0", static_cast<float>(RENDERER_CLEARCOAT_F0));
    expect_float("RENDERER_DISPERSION_SPREAD", static_cast<float>(RENDERER_DISPERSION_SPREAD));
    expect_float("RENDERER_SSR_ROUGHNESS_START", RENDERER_SSR_ROUGHNESS_START);
    expect_float("RENDERER_SSR_ROUGHNESS_END", RENDERER_SSR_ROUGHNESS_END);
    expect_float("RENDERER_SSR_THICKNESS", RENDERER_SSR_THICKNESS);
    expect_float("RENDERER_SSR_THICKNESS_SLOPE", RENDERER_SSR_THICKNESS_SLOPE);
    expect_float("RENDERER_SSR_EDGE_FADE", RENDERER_SSR_EDGE_FADE);
    expect_float("RENDERER_SSR_MAXIMUM_DISTANCE", RENDERER_SSR_MAXIMUM_DISTANCE);
    expect_float("RENDERER_PROBE_DISTANCE_EXPONENT", RENDERER_PROBE_DISTANCE_EXPONENT);
    expect_float("RENDERER_PROBE_BACKFACE_FRACTION", RENDERER_PROBE_BACKFACE_FRACTION);
    expect_float("RENDERER_TEMPORAL_BLEND", RENDERER_TEMPORAL_BLEND);
    expect_float("RENDERER_TEMPORAL_CLIP_GAMMA", RENDERER_TEMPORAL_CLIP_GAMMA);
    expect_float("RENDERER_TEMPORAL_FILTER_DEVIATION", RENDERER_TEMPORAL_FILTER_DEVIATION);
    expect_float("RENDERER_TEMPORAL_RESAMPLED_BLEND", RENDERER_TEMPORAL_RESAMPLED_BLEND);
    expect_float("RENDERER_TEMPORAL_REACTIVE_SHARE", RENDERER_TEMPORAL_REACTIVE_SHARE);
    expect_float("RENDERER_TRANSPARENCY_MOTION_COVERAGE", RENDERER_TRANSPARENCY_MOTION_COVERAGE);
    expect_float("RENDERER_PROBE_MISS", RENDERER_PROBE_MISS);
    expect_float("RENDERER_RAY_OFFSET", RENDERER_RAY_OFFSET);
    expect_float("RENDERER_RAY_OFFSET_SLOPE", RENDERER_RAY_OFFSET_SLOPE);
    expect_float("RENDERER_TANGENT_PLANE_TOLERANCE", RENDERER_TANGENT_PLANE_TOLERANCE);
    expect_float("RENDERER_BVH_ROBUST_SCALE", RENDERER_BVH_ROBUST_SCALE);
    expect_float("RENDERER_NEAR_W", RENDERER_NEAR_W);
    expect_float("PQ_MAXIMUM_LUMINANCE", PQ_MAXIMUM_LUMINANCE);
    expect_float("SCRGB_REFERENCE_WHITE", SCRGB_REFERENCE_WHITE);
    expect_float("RENDERER_DEPTH_OF_FIELD_DEPTH_MARGIN", RENDERER_DEPTH_OF_FIELD_DEPTH_MARGIN);
    expect_float("RENDERER_DEPTH_OF_FIELD_FAR", RENDERER_DEPTH_OF_FIELD_FAR);
    expect_float("RENDERER_MOTION_BLUR_DEPTH_EXTENT", RENDERER_MOTION_BLUR_DEPTH_EXTENT);
    expect("RENDERER_EXPOSURE_BINS", RENDERER_EXPOSURE_BINS);
    expect("RENDERER_EXPOSURE_WORDS", RENDERER_EXPOSURE_WORDS);
    expect("RENDERER_DEPTH_OF_FIELD_TILE", RENDERER_DEPTH_OF_FIELD_TILE);
    expect("RENDERER_DEPTH_OF_FIELD_SAMPLES", RENDERER_DEPTH_OF_FIELD_SAMPLES);
    expect("RENDERER_MOTION_BLUR_TILE", RENDERER_MOTION_BLUR_TILE);
    expect("RENDERER_MOTION_BLUR_SAMPLES", RENDERER_MOTION_BLUR_SAMPLES);

    // The depth-of-field disk (render-design.md R11c): the CPU's floats, each written so that it reads back to the same float.
    {
        std::ifstream file{GFX_RENDERER_RECORDS_GLSL};
        const std::string text{std::istreambuf_iterator<char>{file}, std::istreambuf_iterator<char>{}};
        const std::size_t start = text.find("RENDERER_DEPTH_OF_FIELD_DISK[RENDERER_DEPTH_OF_FIELD_SAMPLES] = vec2[](");
        ASSERT_NE(start, std::string::npos);
        const std::size_t end = text.find(");", start);
        ASSERT_NE(end, std::string::npos);
        std::vector<float> values{};
        for (std::size_t place = text.find("vec2(", start + 70); place < end; place = text.find("vec2(", place + 5))
        {
            const std::size_t comma = text.find(',', place);
            const std::size_t close = text.find(')', place);
            values.push_back(static_cast<float>(std::stod(text.substr(place + 5, comma - place - 5))));
            values.push_back(static_cast<float>(std::stod(text.substr(comma + 1, close - comma - 1))));
        }
        const auto disk = depth_of_field_disk();
        ASSERT_EQ(values.size(), disk.size() * 2);
        for (std::size_t index = 0; index < disk.size(); ++index)
        {
            EXPECT_EQ(values[index * 2], disk[index][0]) << index;
            EXPECT_EQ(values[index * 2 + 1], disk[index][1]) << index;
            const float radius = std::hypot(disk[index][0], disk[index][1]);
            EXPECT_NEAR(radius, std::sqrt((static_cast<double>(index) + 0.5) / RENDERER_DEPTH_OF_FIELD_SAMPLES), 1.0e-6) << index;
        }
    }

    // Every field of every record: its word as described (the descriptions mirror the C++ structures: static_asserted).
    for (const GpuRecordLayout& record : records::ALL)
    {
        std::string upper = std::format("GFX_{}", record.name);
        std::ranges::transform(upper, upper.begin(), [](char character) { return static_cast<char>(std::toupper(static_cast<unsigned char>(character))); });
        expect(std::format("{}_WORDS", upper), record.bytes / 4);
        for (const GpuRecordField& field : record.fields)
        {
            std::string name = std::format("{}_{}_WORD", upper, field.name);
            std::ranges::transform(name, name.begin(), [](char character) { return static_cast<char>(std::toupper(static_cast<unsigned char>(character))); });
            expect(name, field.offset / 4);
        }
    }
    // Spot checks of the descriptions against the structures' members, in words.
    expect("GFX_RENDERER_VIEW_INVERSE_VIEW_PROJECTION_0_WORD", static_cast<std::uint32_t>(offsetof(GpuView, inverse_view_projection) / 4));
    expect("GFX_RENDERER_VIEW_TILE_ROWS_WORD", static_cast<std::uint32_t>(offsetof(GpuView, tile_rows) / 4));
    expect("GFX_RENDERER_MATERIAL_SPECULAR_FACTOR_WORD", static_cast<std::uint32_t>(offsetof(GpuMaterial, specular_factor) / 4));
    expect("GFX_RENDERER_LIGHT_HALF_HEIGHT_WORD", static_cast<std::uint32_t>(offsetof(GpuLight, half_height) / 4));
}

} // namespace
