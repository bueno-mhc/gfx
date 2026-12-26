// Runtime virtual textures (render-design.md R9c) on every GPU of the machine, with the validation layers and synchronization
// validation: tiles rendered by a compute producer when the views ask for them (coarse first, every tile's parent resident), sampled by
// the resolve as streamed virtual textures are (every pixel of the G-buffer's base color against the CPU's sampling of the content's
// levels); a region invalidated: exactly the resident tiles reading it rendered again, the picture the new content's; textures read at
// the world's x and z near the origin and a million meters away; least recently used tiles evicted when the pool is short; refusals.
#include <gtest/gtest.h>

#include "lit_reader.hpp"
#include "runtime_test_support.hpp"

namespace
{

using namespace gfx::tests::renderer_gpu;
using namespace gfx::tests::renderer_lit;
using namespace gfx::tests::renderer_runtime;

constexpr Extent PLANE_EXTENT{.width = 256, .height = 128, .depth = 1};
constexpr auto TIME_LIMIT = std::chrono::seconds{60};

/// A 16 × 8 m quad facing +Z, texture coordinates over [0, 1]² (v down).
auto
quad_mesh() -> MeshData
{
    MeshData mesh{};
    mesh.vertices = {MeshVertex{.position = {.x = -8, .y = -4}, .normal = {.z = 1}, .uv = {.x = 0, .y = 1}},
                     MeshVertex{.position = {.x = 8, .y = -4}, .normal = {.z = 1}, .uv = {.x = 1, .y = 1}},
                     MeshVertex{.position = {.x = 8, .y = 4}, .normal = {.z = 1}, .uv = {.x = 1, .y = 0}},
                     MeshVertex{.position = {.x = -8, .y = 4}, .normal = {.z = 1}, .uv = {.x = 0, .y = 0}}};
    mesh.indices = {0, 1, 2, 0, 2, 3};
    return mesh;
}

/// A 16 × 8 m quad lying in the x-z plane facing +Y, its texture coordinates all zero (read at the world's x and z only).
auto
ground_mesh() -> MeshData
{
    MeshData mesh{};
    mesh.vertices = {MeshVertex{.position = {.x = -8, .z = -4}, .normal = {.y = 1}}, MeshVertex{.position = {.x = 8, .z = -4}, .normal = {.y = 1}},
                     MeshVertex{.position = {.x = 8, .z = 4}, .normal = {.y = 1}}, MeshVertex{.position = {.x = -8, .z = 4}, .normal = {.y = 1}}};
    mesh.indices = {0, 2, 1, 0, 3, 2}; // counterclockwise seen from above: the front faces +Y
    return mesh;
}

/// An orthographic view of the quad at x = @p x, looking along -Z (a pixel = 1/16 m).
auto
plane_view(double x) -> ViewDescription
{
    return {.camera = {.projection = camera::OrthographicProjection{.left = -8.0F, .right = 8.0F, .bottom = -4.0F, .top = 4.0F, .near_plane = 0.1F, .far_plane = 100.0F},
                       .position = {.x = static_cast<float>(x), .z = 10.0F}},
            .extent = PLANE_EXTENT,
            .culling = CullingMode::NONE,
            .debug_name = "test plane view"};
}

/// The same looking straight down at the ground at (@p x, 0, @p z): screen right = +X, screen down = +Z.
auto
above_view(float x,
           float z) -> ViewDescription
{
    return {.camera = {.projection = camera::OrthographicProjection{.left = -8.0F, .right = 8.0F, .bottom = -4.0F, .top = 4.0F, .near_plane = 0.1F, .far_plane = 100.0F},
                       .position = {.x = x, .y = 10.0F, .z = z},
                       .orientation = {.x = -0.70710678F, .y = 0.0F, .z = 0.0F, .w = 0.70710678F}},
            .extent = PLANE_EXTENT,
            .culling = CullingMode::NONE,
            .debug_name = "test view from above"};
}

/// The texture coordinates' transform applied as scene.glsl's slot_uv() does (in double).
auto
transformed(const TextureTransform& transform,
            std::array<double, 2> uv,
            bool translate) -> std::array<double, 2>
{
    const double cosine = std::cos(static_cast<double>(transform.rotation));
    const double sine = std::sin(static_cast<double>(transform.rotation));
    const double sx = transform.scale.x;
    const double sy = transform.scale.y;
    return {cosine * sx * uv[0] + sine * sy * uv[1] + (translate ? transform.offset.x : 0.0),
            -sine * sx * uv[0] + cosine * sy * uv[1] + (translate ? transform.offset.y : 0.0)};
}

/// A tile of a level.
struct TileKey
{
    std::uint32_t level = 0;
    std::uint32_t x = 0;
    std::uint32_t y = 0;

    auto operator<=>(const TileKey&) const = default;
};

/// Checks texture @p index's entries in @p words: each maps to its own tile or to a resident ancestor (whose entry maps to itself);
/// returns the resident tiles.
auto
check_page_table(std::span<const std::uint32_t> words,
                 std::uint32_t index,
                 const Content& content) -> std::vector<TileKey>
{
    std::vector<TileKey> resident{};
    const std::uint32_t record = words[3] + index * RENDERER_VIRTUAL_TEXTURE_RECORD_WORDS;
    const std::uint32_t levels = words[record + 3];
    EXPECT_EQ(levels, content.levels());
    const auto tiles = [&content](std::uint32_t size, std::uint32_t level) { return (std::max(1U, size >> level) + content.tile_size - 1) / content.tile_size; };
    std::uint32_t bad = 0;
    for (std::uint32_t level = 0; level < levels; ++level)
    {
        const std::uint32_t across = tiles(content.width, level);
        const std::uint32_t down = tiles(content.height, level);
        const std::uint32_t first = words[record + RENDERER_VIRTUAL_TEXTURE_LEVELS_WORD + level];
        for (std::uint32_t y = 0; y < down; ++y)
        {
            for (std::uint32_t x = 0; x < across; ++x)
            {
                const std::uint32_t page = words[first + y * across + x];
                const std::uint32_t mapped = (page >> RENDERER_VIRTUAL_PAGE_LEVEL_SHIFT) & 0x1FU;
                bool good = (page & RENDERER_VIRTUAL_PAGE_VALID) != 0 && mapped >= level && mapped < levels;
                if (good)
                {
                    const std::uint32_t shift = mapped - level;
                    const std::uint32_t ancestor_x = std::min(x >> shift, tiles(content.width, mapped) - 1);
                    const std::uint32_t ancestor_y = std::min(y >> shift, tiles(content.height, mapped) - 1);
                    const std::uint32_t ancestor_first = words[record + RENDERER_VIRTUAL_TEXTURE_LEVELS_WORD + mapped];
                    good = words[ancestor_first + ancestor_y * tiles(content.width, mapped) + ancestor_x] == page;
                }
                if (!good && bad++ < 5)
                {
                    ADD_FAILURE() << "texture " << index << ": tile " << level << "/" << x << "/" << y << " maps to page 0x" << std::hex << page;
                }
                if (good && mapped == level)
                {
                    resident.push_back({.level = level, .x = x, .y = y});
                }
            }
        }
    }
    // A tile is resident only while its parent is (the coarsest tile always is): an entry falls back to the finest resident
    // ancestor, and an eviction of a parent before its children would leave them without one to fall back to once evicted.
    const auto is_resident = [&resident](std::uint32_t level, std::uint32_t x, std::uint32_t y)
    { return std::ranges::any_of(resident, [&](const TileKey& key) { return key.level == level && key.x == x && key.y == y; }); };
    EXPECT_TRUE(is_resident(levels - 1, 0, 0)) << "texture " << index << ": the coarsest tile is not resident";
    for (const TileKey& key : resident)
    {
        if (key.level + 1 < levels)
        {
            const std::uint32_t parent_x = std::min(key.x / 2, tiles(content.width, key.level + 1) - 1);
            const std::uint32_t parent_y = std::min(key.y / 2, tiles(content.height, key.level + 1) - 1);
            EXPECT_TRUE(is_resident(key.level + 1, parent_x, parent_y))
                << "texture " << index << ": tile " << key.level << "/" << key.x << "/" << key.y << " is resident without its parent";
        }
    }
    return resident;
}

class RuntimeTextureTest : public RendererGpuTest
{
protected:
    [[nodiscard]] auto required_features() const -> std::vector<DeviceFeature> override
    {
        return {DeviceFeature::DRAW_INDIRECT_COUNT, DeviceFeature::MULTI_DRAW_INDIRECT, DeviceFeature::DRAW_INDIRECT_FIRST_INSTANCE,
                DeviceFeature::GEOMETRY_SHADER, DeviceFeature::DEPTH_CLAMP, DeviceFeature::SHADER_CLIP_DISTANCE};
    }

    /// One frame: declared, read back, executed, waited for.
    void frame(RenderGraph& graph,
               Renderer& renderer,
               std::span<const std::pair<ViewHandle, LitReader*>> reads)
    {
        ++m_frame;
        graph.begin_frame(m_frame);
        renderer.declare(graph);
        for (const auto& [view, reader] : reads)
        {
            reader->declare(graph, renderer.outputs(view));
        }
        graph.execute();
        graph.wait_idle();
    }

    /// Frames until no texture asked for, rendered or waited to render again a tile for QUIET_FRAMES frames (every pixel reported its
    /// tiles: one in RENDERER_FEEDBACK_PERIOD² a frame).
    void settle(RenderGraph& graph,
                Renderer& renderer,
                std::span<const RuntimeTextureHandle> textures,
                std::span<const std::pair<ViewHandle, LitReader*>> reads)
    {
        constexpr std::uint32_t QUIET_FRAMES = RENDERER_FEEDBACK_PERIOD * RENDERER_FEEDBACK_PERIOD + 8;
        const auto start = std::chrono::steady_clock::now();
        std::uint32_t quiet = 0;
        while (quiet < QUIET_FRAMES)
        {
            ASSERT_LT(std::chrono::steady_clock::now() - start, TIME_LIMIT) << "the tiles did not settle";
            frame(graph, renderer, reads);
            bool still = true;
            for (const RuntimeTextureHandle texture : textures)
            {
                const RuntimeTextureStatistics statistics = renderer.runtime_texture_statistics(texture);
                still = still && statistics.requests == 0 && statistics.produced == 0 && statistics.invalid_tiles == 0;
            }
            quiet = still ? quiet + 1 : 0;
        }
    }

    /// Every pixel's base color against @p expected(x, y) (the CPU's sampling): largest and mean differences in 8-bit steps.
    template<class Expected>
    void compare(const LitReadback& readback,
                 std::string_view name,
                 Expected&& expected)
    {
        double largest = 0.0;
        double total = 0.0;
        std::uint32_t reported = 0;
        for (std::uint32_t y = 0; y < readback.extent.height; ++y)
        {
            for (std::uint32_t x = 0; x < readback.extent.width; ++x)
            {
                const std::array<double, 4> wanted = expected(x, y);
                for (std::size_t channel = 0; channel < 3; ++channel)
                {
                    const double error = std::abs(readback.base_color[readback.pixel(x, y) * 4 + channel] - wanted[channel] * 255.0);
                    largest = std::max(largest, error);
                    total += error;
                    if (error > 2.5 && reported++ < 5)
                    {
                        ADD_FAILURE() << name << ": pixel " << x << ", " << y << " channel " << channel << " is "
                                      << static_cast<int>(readback.base_color[readback.pixel(x, y) * 4 + channel]) << ", the CPU's sample "
                                      << wanted[channel] * 255.0;
                    }
                }
            }
        }
        const double mean = total / (3.0 * readback.extent.width * readback.extent.height);
        std::println("{}: largest difference {:.3f} / 255, mean {:.3f} / 255", name, largest, mean);
        EXPECT_LE(largest, 2.5) << name;
        EXPECT_LE(mean, 0.6) << name;
    }

    /// The plane view's pixels against @p content sampled through @p transform (mesh coordinates).
    void compare_plane(const LitReadback& readback,
                       std::string_view name,
                       const Content& content,
                       const TextureTransform& transform)
    {
        const std::array<double, 2> uv_dx = transformed(transform, {1.0 / PLANE_EXTENT.width, 0.0}, false);
        const std::array<double, 2> uv_dy = transformed(transform, {0.0, 1.0 / PLANE_EXTENT.height}, false);
        compare(readback, name,
                [&](std::uint32_t x, std::uint32_t y)
                {
                    const std::array<double, 2> uv =
                        transformed(transform, {(x + 0.5) / PLANE_EXTENT.width, (y + 0.5) / PLANE_EXTENT.height}, true);
                    return content.sample(uv, uv_dx, uv_dy);
                });
    }

    std::uint64_t m_frame{0};
};

INSTANTIATE_TEST_SUITE_P(Gpu,
                         RuntimeTextureTest,
                         testing::ValuesIn(gfx::tests::usable_physical_devices()),
                         [](const testing::TestParamInfo<std::size_t>& information) { return std::format("Device{}", information.param); });

TEST_P(RuntimeTextureTest, RuntimeTexturesShadeAsTheirTilesFilteredOnTheCpu)
{
    const Content repeating{.width = 1024, .height = 1024, .tile_size = 64, .wrap = true, .seed = 11};
    const Content clamped{.width = 600, .height = 400, .tile_size = 64, .wrap = false, .seed = 23};
    TestProducer repeating_producer{*m_device, repeating};
    TestProducer clamped_producer{*m_device, clamped};
    Renderer renderer{*m_device, renderer_description(4)};
    const RuntimeTextureHandle first = renderer.add_runtime_texture(
        {.width = 1024, .height = 1024, .tile_size = 64, .wrap = true, .slots = 512, .producer = &repeating_producer, .debug_name = "test: repeating"});
    const RuntimeTextureHandle second = renderer.add_runtime_texture(
        {.width = 600, .height = 400, .tile_size = 64, .wrap = false, .slots = 128, .producer = &clamped_producer, .debug_name = "test: clamped"});
    EXPECT_EQ(renderer.runtime_texture_statistics(first).levels, repeating.levels());
    EXPECT_EQ(renderer.runtime_texture_statistics(second).levels, clamped.levels());
    EXPECT_EQ(renderer.runtime_texture_statistics(second).tiles, 70U + 20U + 6U + 2U + 1U);

    // Four quads seen by four orthographic views: isotropic at a fractional level, anisotropic and rotated, close up at level 0,
    // a clamped texture of a size no power of two past its edges.
    struct Case
    {
        RuntimeTextureHandle texture{};
        const Content* content = nullptr;
        TextureTransform transform{};
        std::string_view name{};
    };
    const std::array cases{
        Case{.texture = first, .content = &repeating, .transform = {.scale = {.x = 1.1F, .y = 1.1F}}, .name = "isotropic"},
        Case{.texture = first, .content = &repeating, .transform = {.rotation = 0.5F, .scale = {.x = 5.3F, .y = 0.9F}}, .name = "rotated anisotropic"},
        Case{.texture = first, .content = &repeating, .transform = {.offset = {.x = 0.3F, .y = 0.6F}, .scale = {.x = 0.25F, .y = 0.25F}}, .name = "close up"},
        Case{.texture = second, .content = &clamped, .transform = {.offset = {.x = -0.1F, .y = -0.1F}, .scale = {.x = 1.25F, .y = 1.25F}}, .name = "clamped"},
    };
    Scene& scene = renderer.scene();
    const MeshData quad = quad_mesh();
    const MeshHandle mesh = scene.add_mesh({.vertices = quad.vertices, .indices = quad.indices, .debug_name = "quad"});
    std::vector<std::unique_ptr<LitReader>> readers;
    std::vector<std::pair<ViewHandle, LitReader*>> reads;
    for (std::size_t index = 0; index < cases.size(); ++index)
    {
        MaterialDescription material{.shading_model = ShadingModel::UNLIT};
        material.textures[std::to_underlying(TextureSlot::BASE_COLOR)] = renderer.runtime_material_texture(cases[index].texture, cases[index].transform);
        const double x = 40.0 * static_cast<double>(index);
        scene.add_instance({.mesh = mesh, .material = scene.add_material(material), .transform = {.translation = {.x = static_cast<float>(x)}}});
        readers.push_back(std::make_unique<LitReader>(*m_device, PLANE_EXTENT));
        reads.emplace_back(renderer.add_view(plane_view(x)), readers.back().get());
    }
    RenderGraph graph{*m_device, {.frames_in_flight = 2, .reference_extent = PLANE_EXTENT, .debug_name = "test graph"}};

    // The first frame renders each texture's coarsest tile: every texel has a tile to fall back to from then on.
    frame(graph, renderer, reads);
    EXPECT_EQ(renderer.runtime_texture_statistics(first).produced, 1U);
    EXPECT_EQ(renderer.runtime_texture_statistics(first).resident_tiles, 1U);

    // The pools are sampled through indices in the page table, which synchronization validation cannot follow: the plan itself
    // must order each frame's tile passes before the resolves, with a barrier making the tiles' writes visible to sampling.
    {
        const CompiledGraph& plan = graph.compiled();
        const auto pool = std::ranges::find(plan.resources, std::string{"test: repeating"}, &PlannedResource::name);
        ASSERT_NE(pool, plan.resources.end());
        const auto pool_index = static_cast<std::uint32_t>(pool - plan.resources.begin());
        const auto position = [&plan](std::string_view suffix)
        {
            const auto found = std::ranges::find_if(plan.passes, [suffix](const PlannedPass& pass) { return pass.name.ends_with(suffix); });
            return static_cast<std::uint32_t>(found - plan.passes.begin());
        };
        const std::uint32_t tiles = position("test: runtime tiles");
        const std::uint32_t resolve = position(": resolve");
        ASSERT_LT(tiles, plan.passes.size()) << "no tile pass this frame";
        ASSERT_LT(resolve, plan.passes.size());
        EXPECT_LT(tiles, resolve) << "the resolve may run before the tiles it samples";
        bool waited = false;
        for (std::uint32_t at = tiles + 1; at <= resolve && at < plan.passes.size(); ++at)
        {
            const PlannedPass& pass = plan.passes[at];
            for (std::uint32_t barrier = pass.first_barrier; barrier < pass.first_barrier + pass.barrier_count; ++barrier)
            {
                waited = waited || (plan.barriers[barrier].resource == pool_index && plan.barriers[barrier].kind == GraphResourceKind::TEXTURE &&
                                    plan.barriers[barrier].new_layout == ImageLayout::SHADER_READ_ONLY);
            }
        }
        EXPECT_TRUE(waited) << "no barrier makes the tiles' writes visible to the resolve's sampling";
    }
    const std::array textures{first, second};
    settle(graph, renderer, textures, reads);
    ASSERT_FALSE(HasFatalFailure());
    for (std::size_t index = 0; index < cases.size(); ++index)
    {
        compare_plane(readers[index]->read(), cases[index].name, *cases[index].content, cases[index].transform);
    }
    const std::uint32_t first_index = renderer.runtime_material_texture(first).virtual_texture.texture;
    const std::uint32_t second_index = renderer.runtime_material_texture(second).virtual_texture.texture;
    const std::vector<TileKey> first_resident = check_page_table(renderer.runtime_texture_page_table(), first_index, repeating);
    const std::vector<TileKey> second_resident = check_page_table(renderer.runtime_texture_page_table(), second_index, clamped);
    const RuntimeTextureStatistics statistics = renderer.runtime_texture_statistics(first);
    std::println("repeating: {} of {} tiles resident, {} rendered, {} feedback entries; clamped: {} resident", statistics.resident_tiles, statistics.tiles,
                 statistics.total_produced, statistics.feedback_entries, second_resident.size());
    EXPECT_EQ(first_resident.size(), statistics.resident_tiles);
    EXPECT_EQ(statistics.total_produced, statistics.resident_tiles) << "a tile rendered twice without an eviction or an invalidation";
    EXPECT_EQ(statistics.total_evicted, 0U);
    EXPECT_LT(statistics.resident_tiles, statistics.tiles) << "tiles no view asked for were rendered";
    EXPECT_EQ(repeating_producer.produced(), statistics.total_produced);
}

TEST_P(RuntimeTextureTest, InvalidatedRegionsAreRenderedAgainAndNothingElse)
{
    Content content{.width = 1024, .height = 1024, .tile_size = 64, .wrap = true, .seed = 31, .painted_seed = 77};
    TestProducer producer{*m_device, content};
    Renderer renderer{*m_device, renderer_description(4)};
    const RuntimeTextureHandle texture =
        renderer.add_runtime_texture({.width = 1024, .height = 1024, .tile_size = 64, .wrap = true, .slots = 512, .producer = &producer, .debug_name = "test: painted"});
    const TextureTransform transform{.scale = {.x = 0.25F, .y = 0.25F}};
    Scene& scene = renderer.scene();
    const MeshData quad = quad_mesh();
    MaterialDescription material{.shading_model = ShadingModel::UNLIT};
    material.textures[std::to_underlying(TextureSlot::BASE_COLOR)] = renderer.runtime_material_texture(texture, transform);
    scene.add_instance({.mesh = scene.add_mesh({.vertices = quad.vertices, .indices = quad.indices, .debug_name = "quad"}), .material = scene.add_material(material)});
    LitReader reader{*m_device, PLANE_EXTENT};
    const std::array reads{std::pair{renderer.add_view(plane_view(0.0)), &reader}};
    const std::array textures{texture};
    RenderGraph graph{*m_device, {.frames_in_flight = 2, .reference_extent = PLANE_EXTENT, .debug_name = "test graph"}};
    settle(graph, renderer, textures, reads);
    ASSERT_FALSE(HasFatalFailure());
    compare_plane(reader.read(), "before", content, transform);
    const std::uint32_t index = renderer.runtime_material_texture(texture).virtual_texture.texture;
    const std::vector<TileKey> resident = check_page_table(renderer.runtime_texture_page_table(), index, content);

    // A rectangle painted, starting on a level-0 tile's edge (the tile left of it reads its first column through its border): the
    // resident tiles whose stored texels read the region's texels at each level are rendered again, the others not.
    content.paint = {.x0 = 64, .y0 = 32, .x1 = 160, .y1 = 96};
    const Vector2 minimum{.x = 64.0F / 1024.0F, .y = 32.0F / 1024.0F};
    const Vector2 maximum{.x = 160.0F / 1024.0F, .y = 96.0F / 1024.0F};
    std::uint64_t expected = 0;
    const auto border = static_cast<std::int64_t>(RENDERER_VIRTUAL_TEXTURE_BORDER);
    const auto tile = static_cast<std::int64_t>(content.tile_size);
    const auto floor_division = [](std::int64_t value, std::int64_t divisor) { return value >= 0 ? value / divisor : -((-value + divisor - 1) / divisor); };
    for (const TileKey& key : resident)
    {
        const auto reads_region = [&](double low, double high, std::uint32_t size, std::uint32_t coordinate)
        {
            const auto first_texel = static_cast<std::int64_t>(std::floor(low * size));
            const std::int64_t last_texel = std::max(first_texel + 1, static_cast<std::int64_t>(std::ceil(high * size)));
            return std::int64_t{coordinate} >= floor_division(first_texel - border, tile) && std::int64_t{coordinate} <= floor_division(last_texel + border - 1, tile);
        };
        expected += reads_region(minimum.x, maximum.x, content.level_width(key.level), key.x) && reads_region(minimum.y, maximum.y, content.level_height(key.level), key.y)
                        ? 1U
                        : 0U;
    }
    const RuntimeTextureStatistics before = renderer.runtime_texture_statistics(texture);
    renderer.invalidate_runtime_texture(texture, minimum, maximum);
    EXPECT_EQ(renderer.runtime_texture_statistics(texture).invalid_tiles, expected);
    settle(graph, renderer, textures, reads);
    ASSERT_FALSE(HasFatalFailure());
    const RuntimeTextureStatistics after = renderer.runtime_texture_statistics(texture);
    std::println("{} resident tiles, {} read the painted region: {} rendered again", resident.size(), expected, after.total_produced - before.total_produced);
    EXPECT_GT(expected, 0U);
    EXPECT_LT(expected, resident.size()) << "the region reaches some of the resident tiles only";
    EXPECT_EQ(after.total_produced - before.total_produced, expected);
    EXPECT_EQ(after.total_invalidated - before.total_invalidated, expected);
    compare_plane(reader.read(), "painted", content, transform);

    // Refusals: a region not finite or not ordered.
    EXPECT_THROW(renderer.invalidate_runtime_texture(texture, {.x = 0.5F, .y = 0.5F}, {.x = 0.25F, .y = 0.75F}), InvalidUsageError);
    EXPECT_THROW(renderer.invalidate_runtime_texture(texture, {.x = std::numeric_limits<float>::quiet_NaN()}, {.x = 1.0F}), InvalidUsageError);
}

TEST_P(RuntimeTextureTest, WorldMappedTexturesFollowTheWorldsXAndZAnywhere)
{
    const Content content{.width = 1024, .height = 1024, .tile_size = 64, .wrap = true, .seed = 51};
    TestProducer producer{*m_device, content};
    Renderer renderer{*m_device, renderer_description(4)};
    const RuntimeTextureHandle texture =
        renderer.add_runtime_texture({.width = 1024, .height = 1024, .tile_size = 64, .wrap = true, .slots = 512, .producer = &producer, .debug_name = "test: ground"});
    const TextureTransform transform{.offset = {.x = 0.1F, .y = 0.2F}, .rotation = 0.3F, .scale = {.x = 1.0F / 32.0F, .y = 1.0F / 32.0F}};
    Scene& scene = renderer.scene();
    const MeshData ground = ground_mesh();
    MaterialDescription material{.shading_model = ShadingModel::UNLIT, .double_sided = true};
    material.textures[std::to_underlying(TextureSlot::BASE_COLOR)] = renderer.runtime_material_texture(texture, transform, TextureCoordinates::WORLD_XZ);
    // The same texture as a normal map at the world's x and z: the tangent where u grows (a, 0, b), the bitangent cross(N, T) on the
    // side where v decreases.
    material.textures[std::to_underlying(TextureSlot::NORMAL)] = renderer.runtime_material_texture(texture, transform, TextureCoordinates::WORLD_XZ);
    const MaterialHandle mapped = scene.add_material(material);
    const MeshHandle mesh = scene.add_mesh({.vertices = ground.vertices, .indices = ground.indices, .debug_name = "ground"});

    // Near the origin, then a million meters away (the frame's origin follows the first view: the material's offsets are made relative
    // to it in double precision, reduced to a turn of the repeating texture).
    struct Place
    {
        double x = 0.0;
        double z = 0.0;
        std::string_view name{};
    };
    for (const Place place : {Place{.x = 5.25, .z = 3.5, .name = "near the origin"}, Place{.x = 1000003.25, .z = -200001.75, .name = "a million meters away"}})
    {
        const InstanceHandle instance =
            scene.add_instance({.mesh = mesh, .material = mapped, .transform = {.translation = WorldPoint{.x = place.x, .z = place.z}}});
        LitReader reader{*m_device, PLANE_EXTENT};
        ViewDescription description = above_view(0.0F, 0.0F);
        description.camera.position = {};
        description.camera_origin = WorldPoint{.x = place.x, .y = 10.0, .z = place.z};
        const ViewHandle view = renderer.add_view(description);
        const std::array reads{std::pair{view, &reader}};
        const std::array textures{texture};
        RenderGraph graph{*m_device, {.frames_in_flight = 2, .reference_extent = PLANE_EXTENT, .debug_name = "test graph"}};
        settle(graph, renderer, textures, reads);
        ASSERT_FALSE(HasFatalFailure());
        // A pixel's world point: x = place.x − 8 + (px + ½) / 16, z = place.z − 4 + (py + ½) / 16.
        const std::array<double, 2> uv_dx = transformed(transform, {1.0 / 16.0, 0.0}, false);
        const std::array<double, 2> uv_dy = transformed(transform, {0.0, 1.0 / 16.0}, false);
        const LitReadback readback = reader.read();
        compare(readback, place.name,
                [&](std::uint32_t px, std::uint32_t py)
                {
                    const double x = place.x - 8.0 + (px + 0.5) / 16.0;
                    const double z = place.z - 4.0 + (py + 0.5) / 16.0;
                    return content.sample(transformed(transform, {x, z}, true), uv_dx, uv_dy);
                });
        const double cosine = std::cos(double{transform.rotation});
        const double sine = std::sin(double{transform.rotation});
        const std::array<double, 3> tangent = [&]
        {
            const double tx = cosine * transform.scale.x;
            const double tz = sine * transform.scale.y;
            const double length = std::hypot(tx, tz);
            return std::array{tx / length, 0.0, tz / length};
        }();
        const std::array<double, 3> bitangent{tangent[2], 0.0, -tangent[0]}; // cross(+Y, T)
        // Texels whose vector is short (gray: n near 0) are left out: normalizing amplifies their 8-bit rounding.
        double largest_normal = 0.0;
        double total_normal = 0.0;
        std::uint32_t normals = 0;
        for (std::uint32_t py = 0; py < PLANE_EXTENT.height; ++py)
        {
            for (std::uint32_t px = 0; px < PLANE_EXTENT.width; ++px)
            {
                const double x = place.x - 8.0 + (px + 0.5) / 16.0;
                const double z = place.z - 4.0 + (py + 0.5) / 16.0;
                const std::array<double, 4> texel = content.sample(transformed(transform, {x, z}, true), uv_dx, uv_dy);
                const std::array<double, 3> n{texel[0] * 2.0 - 1.0, texel[1] * 2.0 - 1.0, texel[2] * 2.0 - 1.0};
                std::array<double, 3> expected{tangent[0] * n[0] + bitangent[0] * n[1], n[2], tangent[2] * n[0] + bitangent[2] * n[1]};
                const double length = std::hypot(expected[0], expected[1], expected[2]);
                if (length < 0.5)
                {
                    continue;
                }
                ++normals;
                for (std::size_t axis = 0; axis < 3; ++axis)
                {
                    const double error = std::abs(readback.normal[readback.pixel(px, py) * 4 + axis] - expected[axis] / length);
                    largest_normal = std::max(largest_normal, error);
                    total_normal += error / 3.0;
                }
            }
        }
        std::println("{}: {} normals within {:.4f}, mean {:.5f}", place.name, normals, largest_normal, total_normal / normals);
        EXPECT_GT(normals, PLANE_EXTENT.width * PLANE_EXTENT.height / 2);
        EXPECT_LT(largest_normal, 0.03) << place.name;
        EXPECT_LT(total_normal / normals, 0.003) << place.name;
        graph.wait_idle();
        renderer.remove_view(view);
        scene.remove_instance(instance);
    }

    // A MASK material's base color is tested with the mesh's coordinates: neither the world's nor a runtime texture there.
    MaterialDescription masked{.shading_model = ShadingModel::UNLIT, .alpha_mode = AlphaMode::MASK};
    masked.textures[std::to_underlying(TextureSlot::BASE_COLOR)] = renderer.runtime_material_texture(texture, transform);
    EXPECT_THROW(static_cast<void>(scene.add_material(masked)), InvalidUsageError);
    masked.textures[std::to_underlying(TextureSlot::EMISSIVE)] = masked.textures[std::to_underlying(TextureSlot::BASE_COLOR)];
    masked.textures[std::to_underlying(TextureSlot::BASE_COLOR)] = {};
    EXPECT_NO_THROW(static_cast<void>(scene.add_material(masked)));
}

TEST_P(RuntimeTextureTest, LeastRecentlyUsedTilesMakeRoomWhenThePoolIsShort)
{
    const Content content{.width = 1024, .height = 1024, .tile_size = 64, .wrap = true, .seed = 41};
    TestProducer producer{*m_device, content};
    Renderer renderer{*m_device, renderer_description(4)};
    constexpr std::uint32_t SLOTS = 32; // a region's tiles fit, two regions' do not
    const RuntimeTextureHandle texture =
        renderer.add_runtime_texture({.width = 1024, .height = 1024, .tile_size = 64, .wrap = true, .slots = SLOTS, .producer = &producer, .debug_name = "test: short"});
    Scene& scene = renderer.scene();
    const MeshData quad = quad_mesh();
    MaterialDescription material{.shading_model = ShadingModel::UNLIT};
    const auto at = [&](float u, float v) -> TextureTransform { return {.offset = {.x = u, .y = v}, .scale = {.x = 0.25F, .y = 0.25F}}; };
    material.textures[std::to_underlying(TextureSlot::BASE_COLOR)] = renderer.runtime_material_texture(texture, at(0.0F, 0.0F));
    const MaterialHandle handle = scene.add_material(material);
    scene.add_instance({.mesh = scene.add_mesh({.vertices = quad.vertices, .indices = quad.indices, .debug_name = "quad"}), .material = handle});
    LitReader reader{*m_device, PLANE_EXTENT};
    const std::array reads{std::pair{renderer.add_view(plane_view(0.0)), &reader}};
    const std::array textures{texture};
    RenderGraph graph{*m_device, {.frames_in_flight = 2, .reference_extent = PLANE_EXTENT, .debug_name = "test graph"}};
    const std::uint32_t index = renderer.runtime_material_texture(texture).virtual_texture.texture;

    // One region, another (its tiles take the first one's slots), the first again.
    for (const auto& [u, v, name] : {std::tuple{0.0F, 0.0F, "first region"}, std::tuple{0.5F, 0.5F, "second region"}, std::tuple{0.0F, 0.0F, "first region again"}})
    {
        material.textures[std::to_underlying(TextureSlot::BASE_COLOR)] = renderer.runtime_material_texture(texture, at(u, v));
        scene.update_material(handle, material);
        settle(graph, renderer, textures, reads);
        ASSERT_FALSE(HasFatalFailure());
        compare_plane(reader.read(), name, content, at(u, v));
        const std::vector<TileKey> resident = check_page_table(renderer.runtime_texture_page_table(), index, content);
        const RuntimeTextureStatistics statistics = renderer.runtime_texture_statistics(texture);
        std::println("{}: {} tiles resident, {} rendered, {} evicted", name, statistics.resident_tiles, statistics.total_produced, statistics.total_evicted);
        EXPECT_LE(statistics.resident_tiles, SLOTS);
        EXPECT_EQ(resident.size(), statistics.resident_tiles);
    }
    const RuntimeTextureStatistics statistics = renderer.runtime_texture_statistics(texture);
    EXPECT_GT(statistics.total_evicted, 0U);
    EXPECT_EQ(statistics.total_produced - statistics.total_evicted, statistics.resident_tiles);
}

TEST_P(RuntimeTextureTest, RuntimeTexturesRefuseWhatTheyCannotHold)
{
    const Content content{};
    TestProducer producer{*m_device, content};
    RendererDescription description = renderer_description(1);
    description.maximum_runtime_textures = 2;
    Renderer renderer{*m_device, description};
    EXPECT_TRUE(renderer.runtime_texture_page_table().empty());

    // Every problem at once: no producer, a size past the limit, a tile too small, no usage, no tile a frame.
    try
    {
        static_cast<void>(renderer.add_runtime_texture({.width = RENDERER_MAXIMUM_RUNTIME_TEXTURE_SIZE + 1, .tile_size = 8, .usage = ImageUsage::NONE,
                                                        .tiles_per_frame = 0}));
        ADD_FAILURE() << "an impossible runtime texture was accepted";
    }
    catch (const InvalidUsageError& error)
    {
        const std::string message = error.what();
        for (const std::string_view part : {"no producer", "size", "tile size", "usage", "tiles_per_frame"})
        {
            EXPECT_NE(message.find(part), std::string::npos) << part << " missing from: " << message;
        }
    }
    // A pool too small for a tile and every ancestor.
    EXPECT_THROW(static_cast<void>(renderer.add_runtime_texture({.slots = 2, .producer = &producer})), InvalidUsageError);
    const RuntimeTextureHandle first = renderer.add_runtime_texture({.slots = 32, .producer = &producer});
    const RuntimeTextureHandle second = renderer.add_runtime_texture({.slots = 32, .producer = &producer});
    EXPECT_THROW(static_cast<void>(renderer.add_runtime_texture({.slots = 32, .producer = &producer})), InvalidUsageError) << "past maximum_runtime_textures";
    renderer.remove_runtime_texture(first);
    EXPECT_THROW(static_cast<void>(renderer.runtime_texture_statistics(first)), InvalidHandleError);
    EXPECT_THROW(renderer.remove_runtime_texture(first), InvalidHandleError);
    const RuntimeTextureHandle third = renderer.add_runtime_texture({.slots = 32, .producer = &producer});
    EXPECT_NE(third, first) << "a reused slot has a new generation";
    EXPECT_EQ(renderer.runtime_material_texture(third).virtual_texture.texture, 0U) << "the index is reused";
    static_cast<void>(second);

    // A slot naming a runtime texture as a UDIM set or with a layer.
    MaterialDescription material{};
    material.textures[0] = renderer.runtime_material_texture(third);
    material.textures[0].virtual_texture.udim = true;
    EXPECT_THROW(static_cast<void>(renderer.scene().add_material(material)), InvalidUsageError);
    material.textures[0].virtual_texture.udim = false;
    material.textures[0].virtual_texture.layer = 1;
    EXPECT_THROW(static_cast<void>(renderer.scene().add_material(material)), InvalidUsageError);

    // A renderer without runtime textures refuses them.
    RendererDescription none = renderer_description(1);
    none.maximum_runtime_textures = 0;
    Renderer without{*m_device, none};
    EXPECT_THROW(static_cast<void>(without.add_runtime_texture({.producer = &producer})), InvalidUsageError);
    EXPECT_THROW(static_cast<void>(without.runtime_material_texture(first)), InvalidHandleError);
}

} // namespace
