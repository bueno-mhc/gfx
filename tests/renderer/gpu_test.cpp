// The renderer on every GPU of the machine, with the validation layers and synchronization validation: culling changes no pixel;
// the GPU's culling decisions, counters and depth pyramid against the CPU reference; the visibility buffer against ray casts;
// large worlds and moving origins; scenes that change; several views; frames with and without history; every debug view against
// its reference picture.
#include <gtest/gtest.h>

#include "renderer_test_support.hpp"

import render_graph_examples.image;

namespace
{

using namespace gfx::tests::renderer_gpu;
using render_graph_examples::RgbaImage;

constexpr Extent SMALL_EXTENT{.width = 240, .height = 135, .depth = 1};

/// The camera's place at frame @p frame of the tests' moving camera (the scene's wall hides the grid behind it).
auto
moving_eye(std::uint32_t frame) -> Vector3
{
    const auto f = static_cast<float>(frame);
    return {.x = 2.5F * std::sin(0.2F * f), .y = 2.0F + 0.3F * std::sin(0.13F * f), .z = 6.0F - 0.1F * f};
}

constexpr Vector3 TARGET{.x = 0.0F, .y = 1.2F, .z = -5.0F};

auto
view_at(Vector3 eye,
        Extent extent,
        CullingMode culling,
        DebugView debug_view = DebugView::SHADED,
        WorldPoint origin = {},
        Vector3 target = TARGET) -> ViewDescription
{
    // The screen-space effects' debug views show them: those views turn them on.
    return {.camera = test_camera(eye, target, static_cast<float>(extent.width) / static_cast<float>(extent.height)),
            .camera_origin = origin,
            .extent = extent,
            .debug_view = debug_view,
            .culling = culling,
            .ambient_occlusion = debug_view == DebugView::AMBIENT_OCCLUSION ? AmbientOcclusionMethod::SCREEN_SPACE : AmbientOcclusionMethod::NONE,
            .reflections = debug_view == DebugView::SCREEN_SPACE_REFLECTIONS ? ReflectionMethod::SCREEN_SPACE : ReflectionMethod::ENVIRONMENT,
            .debug_name = "test view"};
}

/// Pixels whose visibility words differ between two read-backs.
auto
visibility_differences(const ViewReadback& first,
                       const ViewReadback& second) -> std::size_t
{
    std::size_t differences = 0;
    for (std::size_t word = 0; word < first.visibility.size(); word += 2)
    {
        differences += first.visibility[word] != second.visibility[word] || first.visibility[word + 1] != second.visibility[word + 1] ? 1U : 0U;
    }
    return differences;
}

/// The instance slots a read-back shows (instance + 1 in the visibility's first word).
auto
shown_slots(const ViewReadback& readback) -> std::set<std::uint32_t>
{
    std::set<std::uint32_t> slots{};
    for (std::size_t word = 0; word < readback.visibility.size(); word += 2)
    {
        if (readback.visibility[word] != 0)
        {
            slots.insert(readback.visibility[word] - 1);
        }
    }
    return slots;
}

auto
bit(const std::vector<std::uint32_t>& bits,
    std::uint32_t slot) -> bool
{
    return (bits[slot / 32] >> (slot % 32) & 1U) != 0;
}

class RendererTest : public RendererGpuTest
{
protected:
    [[nodiscard]] auto required_features() const -> std::vector<DeviceFeature> override
    {
        return {DeviceFeature::DRAW_INDIRECT_COUNT, DeviceFeature::MULTI_DRAW_INDIRECT, DeviceFeature::DRAW_INDIRECT_FIRST_INSTANCE,
                DeviceFeature::GEOMETRY_SHADER, DeviceFeature::DEPTH_CLAMP, DeviceFeature::SHADER_CLIP_DISTANCE};
    }
};

TEST_P(RendererTest, CullingChangesNoPixel)
{
    Renderer renderer{*m_device, renderer_description()};
    TestScene scene{};
    scene.build(renderer.scene());
    std::array<ViewHandle, 3> views{};
    std::vector<std::unique_ptr<ViewReader>> readers{};
    std::vector<std::pair<ViewHandle, ViewReader*>> reads{};
    for (std::size_t view = 0; view < views.size(); ++view)
    {
        views[view] = renderer.add_view(view_at(moving_eye(0), SMALL_EXTENT, static_cast<CullingMode>(view)));
        readers.push_back(std::make_unique<ViewReader>(*m_device, SMALL_EXTENT, 256));
        reads.emplace_back(views[view], readers.back().get());
    }
    FrameRunner runner{*m_device, SMALL_EXTENT};
    ViewCounters totals{};
    for (std::uint32_t frame = 0; frame < 16; ++frame)
    {
        for (std::size_t view = 0; view < views.size(); ++view)
        {
            renderer.update_view(views[view], view_at(moving_eye(frame), SMALL_EXTENT, static_cast<CullingMode>(view)));
        }
        renderer.scene().set_transform(scene.mover, TestScene::mover_transform(frame));
        const std::uint64_t ran = runner.run(renderer, reads);
        const ViewReadback none = readers[0]->read(ran);
        for (std::size_t view = 1; view < views.size(); ++view)
        {
            const ViewReadback culled = readers[view]->read(ran);
            ASSERT_EQ(visibility_differences(none, culled), 0U) << "frame " << ran << ", " << to_string(static_cast<CullingMode>(view));
            ASSERT_EQ(none.output, culled.output) << "frame " << ran << ", " << to_string(static_cast<CullingMode>(view));
        }
        EXPECT_GT(shown_slots(none).size(), 6U);
        const ViewCounters counters = renderer.counters(views[2], ran).value();
        totals.first_phase_draws += counters.first_phase_draws;
        totals.second_phase_draws += counters.second_phase_draws;
        totals.frustum_culled += counters.frustum_culled;
        totals.occlusion_culled += counters.occlusion_culled;
        const ViewCounters frustum = renderer.counters(views[1], ran).value();
        EXPECT_GT(frustum.frustum_culled, 0U);
        EXPECT_EQ(frustum.occlusion_culled, 0U);
        EXPECT_EQ(renderer.counters(views[0], ran).value().frustum_culled, 0U);
    }
    // Culling did cull: the instances behind the camera and to the side, and the grid behind the wall.
    EXPECT_GT(totals.frustum_culled, 16U * 10U);
    EXPECT_GT(totals.occlusion_culled, 16U * 10U);
    EXPECT_GT(totals.first_phase_draws, totals.second_phase_draws);
}

/// The CPU's decision for an instance, with perturbations to tell decisions on an edge (rounding may decide them either way).
struct Decision
{
    bool in_frustum{false};
    bool visible{false};
};

auto
decide(const GpuInstance& instance,
       const GpuMesh& mesh,
       const GpuView& view,
       const ViewReadback& readback,
       float perturbation) -> Decision
{
    CullingSphere sphere = instance_sphere(instance, mesh);
    sphere.radius *= 1.0F + perturbation;
    Decision decision{.in_frustum = sphere_in_frustum(view.planes, sphere)};
    if (!decision.in_frustum)
    {
        return decision;
    }
    if (((instance.flags >> GPU_INSTANCE_FLAG_SHIFT) & static_cast<std::uint32_t>(InstanceFlag::NO_OCCLUSION_CULLING)) != 0)
    {
        decision.visible = true;
        return decision;
    }
    ProjectedBox box = project_box(view.view_projection, instance, mesh);
    box.nearest_depth *= 1.0F + perturbation;
    box.minimum_u -= perturbation;
    box.minimum_v -= perturbation;
    box.maximum_u += perturbation;
    box.maximum_v += perturbation;
    decision.visible = !occluded(box, readback.extent.width, readback.extent.height, readback.levels,
                                 [&](std::uint32_t level, std::uint32_t x, std::uint32_t y) { return readback.depth(level, x, y) * (1.0F - perturbation); });
    return decision;
}

TEST_P(RendererTest, CullingDecisionsCountersAndTheDepthPyramidMatchTheCpu)
{
    Renderer renderer{*m_device, renderer_description()};
    TestScene scene{};
    scene.build(renderer.scene());
    // An odd extent: the pyramid's levels round down and their last rows and columns take three texels.
    constexpr Extent EXTENT{.width = 237, .height = 133, .depth = 1};
    const ViewHandle view = renderer.add_view(view_at(moving_eye(0), EXTENT, CullingMode::FRUSTUM_AND_OCCLUSION));
    ViewReader reader{*m_device, EXTENT, 256};
    const std::array reads{std::pair{view, &reader}};
    FrameRunner runner{*m_device, EXTENT};
    std::vector<std::uint32_t> previous_bits{};
    std::uint32_t borderline = 0;
    std::uint32_t decisions = 0;
    for (std::uint32_t frame = 0; frame < 12; ++frame)
    {
        renderer.update_view(view, view_at(moving_eye(frame * 2), EXTENT, CullingMode::FRUSTUM_AND_OCCLUSION));
        renderer.scene().set_transform(scene.mover, TestScene::mover_transform(frame));
        const std::uint64_t ran = runner.run(renderer, reads);
        const ViewReadback readback = reader.read(ran);
        ASSERT_EQ(readback.levels, 8U);

        // The pyramid: each level the minimum of the texels of the level above it covers (exact).
        for (std::uint32_t level = 1; level < readback.levels; ++level)
        {
            const std::uint32_t width = level_size(EXTENT.width, level);
            const std::uint32_t height = level_size(EXTENT.height, level);
            const std::uint32_t source_width = level_size(EXTENT.width, level - 1);
            const std::uint32_t source_height = level_size(EXTENT.height, level - 1);
            for (std::uint32_t y = 0; y < height; ++y)
            {
                for (std::uint32_t x = 0; x < width; ++x)
                {
                    const std::uint32_t last_x = x * 2 + (x + 1 == width && source_width % 2 == 1 ? 2 : 1);
                    const std::uint32_t last_y = y * 2 + (y + 1 == height && source_height % 2 == 1 ? 2 : 1);
                    float farthest = std::numeric_limits<float>::max();
                    for (std::uint32_t source_y = y * 2; source_y <= last_y; ++source_y)
                    {
                        for (std::uint32_t source_x = x * 2; source_x <= last_x; ++source_x)
                        {
                            farthest = std::min(farthest, readback.depth(level - 1, std::min(source_x, source_width - 1), std::min(source_y, source_height - 1)));
                        }
                    }
                    ASSERT_EQ(readback.depth(level, x, y), farthest) << "level " << level << " texel " << x << ", " << y;
                }
            }
        }

        // Every live instance's decision, and the counters.
        const GpuView& constants = renderer.view_constants(view);
        std::uint32_t live = 0;
        std::uint32_t cpu_frustum_culled = 0;
        std::uint32_t frame_borderline = 0;
        std::uint32_t first_phase = 0;
        std::uint32_t second_phase = 0;
        for (const TestScene::Placed& placed : scene.instances)
        {
            const GpuInstance record = renderer.scene().instance_record(placed.handle, renderer.origin());
            const GpuMesh mesh = renderer.scene().mesh_record(scene.meshes[placed.mesh]);
            const std::uint32_t slot = renderer.scene().slot(placed.handle);
            ++live;
            const Decision decision = decide(record, mesh, constants, readback, 0.0F);
            const bool edge = decide(record, mesh, constants, readback, 1.0e-4F).visible != decide(record, mesh, constants, readback, -1.0e-4F).visible ||
                              decide(record, mesh, constants, readback, 1.0e-4F).in_frustum != decide(record, mesh, constants, readback, -1.0e-4F).in_frustum;
            frame_borderline += edge ? 1U : 0U;
            cpu_frustum_culled += decision.in_frustum ? 0 : 1;
            ++decisions;
            if (!edge)
            {
                EXPECT_EQ(bit(readback.bits, slot), decision.visible) << "frame " << ran << ", instance slot " << slot;
            }
            if (!previous_bits.empty())
            {
                first_phase += bit(previous_bits, slot) && decision.in_frustum ? 1U : 0U;
                second_phase += bit(readback.bits, slot) && !bit(previous_bits, slot) ? 1U : 0U;
            }
        }
        borderline += frame_borderline;
        const ViewCounters counters = renderer.counters(view, ran).value();
        EXPECT_EQ(counters.tested, live);
        EXPECT_EQ(counters.visible, static_cast<std::uint32_t>(std::ranges::fold_left(readback.bits, 0, [](int sum, std::uint32_t word) { return sum + std::popcount(word); })));
        EXPECT_EQ(counters.tested, counters.frustum_culled + counters.occlusion_culled + counters.visible);
        EXPECT_LE(std::abs(static_cast<int>(counters.frustum_culled) - static_cast<int>(cpu_frustum_culled)), static_cast<int>(frame_borderline));
        if (frame_borderline == 0 && !previous_bits.empty())
        {
            EXPECT_EQ(counters.first_phase_draws, first_phase) << "frame " << ran;
            EXPECT_EQ(counters.second_phase_draws, second_phase) << "frame " << ran;
        }
        if (previous_bits.empty())
        {
            EXPECT_EQ(counters.first_phase_draws, 0U) << "the first frame has no history";
        }
        previous_bits = readback.bits;
    }
    EXPECT_LT(borderline * 20, decisions) << borderline << " of " << decisions << " decisions on an edge";
}

/// A 4×4 matrix in doubles, inverted by Gauss-Jordan elimination with partial pivoting.
auto
inverted(const std::array<float, 16>& column_major) -> std::array<double, 16>
{
    std::array<std::array<double, 8>, 4> rows{};
    for (std::size_t row = 0; row < 4; ++row)
    {
        for (std::size_t column = 0; column < 4; ++column)
        {
            rows[row][column] = column_major[column * 4 + row];
        }
        rows[row][4 + row] = 1.0;
    }
    for (std::size_t column = 0; column < 4; ++column)
    {
        std::size_t pivot = column;
        for (std::size_t row = column + 1; row < 4; ++row)
        {
            pivot = std::abs(rows[row][column]) > std::abs(rows[pivot][column]) ? row : pivot;
        }
        std::swap(rows[column], rows[pivot]);
        const double scale = rows[column][column];
        for (double& value : rows[column])
        {
            value /= scale;
        }
        for (std::size_t row = 0; row < 4; ++row)
        {
            if (row != column)
            {
                const double factor = rows[row][column];
                for (std::size_t entry = 0; entry < 8; ++entry)
                {
                    rows[row][entry] -= factor * rows[column][entry];
                }
            }
        }
    }
    std::array<double, 16> inverse{}; // row-major
    for (std::size_t row = 0; row < 4; ++row)
    {
        for (std::size_t column = 0; column < 4; ++column)
        {
            inverse[row * 4 + column] = rows[row][4 + column];
        }
    }
    return inverse;
}

struct Point
{
    double x{0};
    double y{0};
    double z{0};
};

auto
operator-(Point a,
          Point b) -> Point
{
    return {.x = a.x - b.x, .y = a.y - b.y, .z = a.z - b.z};
}

auto
cross(Point a,
      Point b) -> Point
{
    return {.x = a.y * b.z - a.z * b.y, .y = a.z * b.x - a.x * b.z, .z = a.x * b.y - a.y * b.x};
}

auto
dot(Point a,
    Point b) -> double
{
    return a.x * b.x + a.y * b.y + a.z * b.z;
}

TEST_P(RendererTest, TheVisibilityBufferNamesWhatRaysThroughThePixelsHitFirst)
{
    Renderer renderer{*m_device, renderer_description()};
    TestScene scene{};
    scene.build(renderer.scene());
    constexpr Extent EXTENT{.width = 192, .height = 108, .depth = 1};
    const ViewHandle view = renderer.add_view(view_at(moving_eye(3), EXTENT, CullingMode::FRUSTUM_AND_OCCLUSION));
    ViewReader reader{*m_device, EXTENT, 256};
    const std::array reads{std::pair{view, &reader}};
    FrameRunner runner{*m_device, EXTENT};
    std::uint64_t ran = 0;
    for (std::uint32_t frame = 0; frame < 3; ++frame)
    {
        ran = runner.run(renderer, reads);
    }
    const ViewReadback readback = reader.read(ran);

    // The instances' triangles placed as the GPU places them (the records' rows, relative to the origin).
    struct Placed
    {
        std::uint32_t slot{0};
        std::vector<Point> positions{};
        const std::vector<std::uint32_t>* indices{nullptr};
        Point center{};
        double radius{0};
    };
    std::vector<Placed> placed{};
    for (const TestScene::Placed& instance : scene.instances)
    {
        const GpuInstance record = renderer.scene().instance_record(instance.handle, renderer.origin());
        const GpuMesh mesh = renderer.scene().mesh_record(scene.meshes[instance.mesh]);
        Placed entry{.slot = renderer.scene().slot(instance.handle), .indices = &scene.data[instance.mesh].indices};
        for (const MeshVertex& vertex : scene.data[instance.mesh].vertices)
        {
            const Vector3 position = apply_model_rows(record.model, vertex.position);
            entry.positions.push_back({.x = position.x, .y = position.y, .z = position.z});
        }
        const CullingSphere sphere = instance_sphere(record, mesh);
        entry.center = {.x = sphere.center.x, .y = sphere.center.y, .z = sphere.center.z};
        entry.radius = sphere.radius * 1.001 + 1e-4;
        placed.push_back(std::move(entry));
    }

    const std::array<double, 16> inverse = inverted(renderer.view_constants(view).view_projection);
    const auto unproject = [&inverse](double x, double y, double depth)
    {
        const std::array<double, 4> clip{x, y, depth, 1.0};
        std::array<double, 4> point{};
        for (std::size_t row = 0; row < 4; ++row)
        {
            for (std::size_t column = 0; column < 4; ++column)
            {
                point[row] += inverse[row * 4 + column] * clip[column];
            }
        }
        return Point{.x = point[0] / point[3], .y = point[1] / point[3], .z = point[2] / point[3]};
    };
    std::vector<std::array<std::uint32_t, 2>> cast(std::size_t{EXTENT.width} * EXTENT.height);
    for (std::uint32_t y = 0; y < EXTENT.height; ++y)
    {
        for (std::uint32_t x = 0; x < EXTENT.width; ++x)
        {
            const double ndc_x = (x + 0.5) / EXTENT.width * 2.0 - 1.0;
            const double ndc_y = (y + 0.5) / EXTENT.height * 2.0 - 1.0;
            const Point origin = unproject(ndc_x, ndc_y, 1.0);
            const Point direction = unproject(ndc_x, ndc_y, 0.5) - origin;
            double nearest = std::numeric_limits<double>::infinity();
            std::array<std::uint32_t, 2> hit{0, 0};
            for (const Placed& instance : placed)
            {
                // Rays missing the bounding sphere miss every triangle.
                const Point offset = origin - instance.center;
                const double b = dot(offset, direction);
                const double c = dot(offset, offset) - instance.radius * instance.radius;
                if (b * b - dot(direction, direction) * c < 0.0)
                {
                    continue;
                }
                for (std::size_t triangle = 0; triangle * 3 < instance.indices->size(); ++triangle)
                {
                    const Point a = instance.positions[(*instance.indices)[triangle * 3]];
                    const Point e1 = instance.positions[(*instance.indices)[triangle * 3 + 1]] - a;
                    const Point e2 = instance.positions[(*instance.indices)[triangle * 3 + 2]] - a;
                    if (dot(cross(e1, e2), direction) >= 0.0)
                    {
                        continue; // back face: culled
                    }
                    const Point p = cross(direction, e2);
                    const double determinant = dot(e1, p);
                    const Point t_vector = origin - a;
                    const double u = dot(t_vector, p) / determinant;
                    const Point q = cross(t_vector, e1);
                    const double v = dot(direction, q) / determinant;
                    const double t = dot(e2, q) / determinant;
                    if (u >= 0.0 && v >= 0.0 && u + v <= 1.0 && t > 0.0 && t < nearest)
                    {
                        nearest = t;
                        hit = {instance.slot + 1, static_cast<std::uint32_t>(triangle)};
                    }
                }
            }
            cast[std::size_t{y} * EXTENT.width + x] = hit;
        }
    }

    // Equal, but for pixels beside an edge of the GPU's picture (rounding decides those).
    std::size_t matches = 0;
    std::size_t covered = 0;
    const auto gpu = [&readback](std::int64_t x, std::int64_t y)
    {
        const std::size_t pixel = static_cast<std::size_t>(y) * readback.extent.width + static_cast<std::size_t>(x);
        return std::array<std::uint32_t, 2>{readback.visibility[pixel * 2], readback.visibility[pixel * 2 + 1]};
    };
    for (std::int64_t y = 0; y < EXTENT.height; ++y)
    {
        for (std::int64_t x = 0; x < EXTENT.width; ++x)
        {
            const std::array<std::uint32_t, 2> here = gpu(x, y);
            covered += here[0] != 0 ? 1U : 0U;
            if (here == cast[static_cast<std::size_t>(y) * EXTENT.width + static_cast<std::size_t>(x)])
            {
                ++matches;
                continue;
            }
            bool edge = false;
            for (std::int64_t dy = -1; dy <= 1; ++dy)
            {
                for (std::int64_t dx = -1; dx <= 1; ++dx)
                {
                    const std::int64_t nx = std::clamp<std::int64_t>(x + dx, 0, EXTENT.width - 1);
                    const std::int64_t ny = std::clamp<std::int64_t>(y + dy, 0, EXTENT.height - 1);
                    edge = edge || gpu(nx, ny) != here;
                }
            }
            EXPECT_TRUE(edge) << "pixel " << x << ", " << y << ": GPU instance " << here[0] << " triangle " << here[1] << ", ray "
                              << cast[static_cast<std::size_t>(y) * EXTENT.width + static_cast<std::size_t>(x)][0] << " triangle "
                              << cast[static_cast<std::size_t>(y) * EXTENT.width + static_cast<std::size_t>(x)][1];
        }
    }
    const std::size_t pixels = std::size_t{EXTENT.width} * EXTENT.height;
    EXPECT_GE(matches * 1000, pixels * 995) << matches << " of " << pixels << " pixels match";
    EXPECT_GT(covered * 2, pixels) << "the scene covers most of the picture";
}

TEST_P(RendererTest, LargeWorldsAndMovingOriginsGiveTheSamePictures)
{
    // The same scene near the world's origin and 2^20 m away (x and z): the same visibility to the bit.
    constexpr double FAR = 1048576.0;
    const WorldPoint far_offset{.x = FAR, .y = 0.0, .z = -FAR};
    Renderer near_renderer{*m_device, renderer_description()};
    Renderer far_renderer{*m_device, renderer_description()};
    TestScene near_scene{};
    TestScene far_scene{};
    near_scene.build(near_renderer.scene());
    far_scene.build(far_renderer.scene(), far_offset);
    const ViewHandle near_view = near_renderer.add_view(view_at(moving_eye(0), SMALL_EXTENT, CullingMode::FRUSTUM_AND_OCCLUSION));
    const ViewHandle far_view = far_renderer.add_view(view_at(moving_eye(0), SMALL_EXTENT, CullingMode::FRUSTUM_AND_OCCLUSION, DebugView::SHADED, far_offset));
    ViewReader near_reader{*m_device, SMALL_EXTENT, 256};
    ViewReader far_reader{*m_device, SMALL_EXTENT, 256};
    const std::array near_reads{std::pair{near_view, &near_reader}};
    const std::array far_reads{std::pair{far_view, &far_reader}};
    FrameRunner near_runner{*m_device, SMALL_EXTENT};
    FrameRunner far_runner{*m_device, SMALL_EXTENT};
    for (std::uint32_t frame = 0; frame < 5; ++frame)
    {
        near_renderer.update_view(near_view, view_at(moving_eye(frame), SMALL_EXTENT, CullingMode::FRUSTUM_AND_OCCLUSION));
        far_renderer.update_view(far_view, view_at(moving_eye(frame), SMALL_EXTENT, CullingMode::FRUSTUM_AND_OCCLUSION, DebugView::SHADED, far_offset));
        near_renderer.scene().set_transform(near_scene.mover, TestScene::mover_transform(frame));
        far_renderer.scene().set_transform(far_scene.mover, TestScene::mover_transform(frame, far_offset));
        const std::uint64_t near_frame = near_runner.run(near_renderer, near_reads);
        const std::uint64_t far_frame = far_runner.run(far_renderer, far_reads);
        const ViewReadback near_readback = near_reader.read(near_frame);
        const ViewReadback far_readback = far_reader.read(far_frame);
        ASSERT_EQ(visibility_differences(near_readback, far_readback), 0U) << "frame " << frame;
        EXPECT_EQ(near_readback.output, far_readback.output) << "frame " << frame;
    }
    EXPECT_EQ(far_renderer.origin(), far_offset);

    // A camera crossing a cell of the origin's grid: the origin moves, every instance is uploaded again relative to it, and the
    // picture equals a renderer's that started there.
    const WorldPoint cell_offset{.x = RENDERER_ORIGIN_GRID / 2.0, .y = 0.0, .z = 0.0};
    Renderer moving{*m_device, renderer_description()};
    Renderer settled{*m_device, renderer_description()};
    TestScene moving_scene{};
    TestScene settled_scene{};
    moving_scene.build(moving.scene(), cell_offset);
    settled_scene.build(settled.scene(), cell_offset);
    const auto crossing_view = [&](float x)
    {
        return view_at({.x = x, .y = 2.0F, .z = 6.0F}, SMALL_EXTENT, CullingMode::FRUSTUM_AND_OCCLUSION, DebugView::SHADED, cell_offset, TARGET);
    };
    const ViewHandle moving_view = moving.add_view(crossing_view(-0.5F));
    const ViewHandle settled_view = settled.add_view(crossing_view(0.5F));
    ViewReader moving_reader{*m_device, SMALL_EXTENT, 256};
    ViewReader settled_reader{*m_device, SMALL_EXTENT, 256};
    const std::array moving_reads{std::pair{moving_view, &moving_reader}};
    const std::array settled_reads{std::pair{settled_view, &settled_reader}};
    FrameRunner moving_runner{*m_device, SMALL_EXTENT};
    FrameRunner settled_runner{*m_device, SMALL_EXTENT};
    (void)moving_runner.run(moving, moving_reads);
    EXPECT_EQ(moving.origin(), WorldPoint{});
    moving.update_view(moving_view, crossing_view(0.5F));
    const std::uint64_t moved_frame = moving_runner.run(moving, moving_reads);
    const std::uint64_t settled_frame = settled_runner.run(settled, settled_reads);
    EXPECT_EQ(moving.origin(), (WorldPoint{.x = RENDERER_ORIGIN_GRID, .y = 0.0, .z = 0.0}));
    EXPECT_EQ(moving.statistics().origin_moves, 1U);
    EXPECT_EQ(visibility_differences(moving_reader.read(moved_frame), settled_reader.read(settled_frame)), 0U);
}

TEST_P(RendererTest, InstancesAddedAndRemovedAppearAndLeaveAtOnce)
{
    Renderer renderer{*m_device, renderer_description()};
    TestScene scene{};
    scene.build(renderer.scene());
    const ViewHandle everything = renderer.add_view(view_at(moving_eye(0), SMALL_EXTENT, CullingMode::NONE));
    const ViewHandle culled = renderer.add_view(view_at(moving_eye(0), SMALL_EXTENT, CullingMode::FRUSTUM_AND_OCCLUSION));
    ViewReader everything_reader{*m_device, SMALL_EXTENT, 256};
    ViewReader culled_reader{*m_device, SMALL_EXTENT, 256};
    const std::array reads{std::pair{everything, &everything_reader}, std::pair{culled, &culled_reader}};
    FrameRunner runner{*m_device, SMALL_EXTENT};
    std::vector<std::uint32_t> removed{};
    InstanceHandle added{};
    for (std::uint32_t frame = 0; frame < 12; ++frame)
    {
        if (frame == 3)
        {
            // The front objects leave (the torus, two spheres and a cube in front of the wall).
            for (std::size_t index = 26; index < 30; ++index)
            {
                removed.push_back(renderer.scene().slot(scene.instances[index].handle));
                renderer.scene().remove_instance(scene.instances[index].handle);
            }
        }
        if (frame == 5)
        {
            // A large sphere in front: it takes a slot freed at frame 3.
            added = renderer.scene().add_instance({.mesh = scene.meshes[TestScene::SPHERE],
                                                   .material = scene.materials[0],
                                                   .transform = {.translation = {.x = -0.5, .y = 1.6, .z = -1.0}, .scale = {.x = 2.0F, .y = 2.0F, .z = 2.0F}}});
            EXPECT_TRUE(std::ranges::contains(removed, renderer.scene().slot(added)));
            std::erase(removed, renderer.scene().slot(added));
        }
        if (frame == 7)
        {
            // The wall leaves: the grid behind it, hidden until now, must appear at once.
            removed.push_back(renderer.scene().slot(scene.instances[1].handle));
            renderer.scene().remove_instance(scene.instances[1].handle);
        }
        const std::uint64_t ran = runner.run(renderer, reads);
        const ViewReadback all = everything_reader.read(ran);
        const ViewReadback culling = culled_reader.read(ran);
        ASSERT_EQ(visibility_differences(all, culling), 0U) << "frame " << ran;
        const std::set<std::uint32_t> shown = shown_slots(culling);
        for (const std::uint32_t slot : removed)
        {
            EXPECT_FALSE(shown.contains(slot)) << "frame " << ran << ": removed slot " << slot << " drawn";
        }
        if (frame >= 5)
        {
            EXPECT_TRUE(shown.contains(renderer.scene().slot(added))) << "frame " << ran;
        }
        // The grid's last two rows (instances 14 to 25): hidden by the wall, shown once it left.
        std::uint32_t rear_rows_shown = 0;
        for (std::size_t index = 14; index < 26; ++index)
        {
            rear_rows_shown += shown.contains(renderer.scene().slot(scene.instances[index].handle)) ? 1U : 0U;
        }
        if (frame >= 7)
        {
            EXPECT_GT(rear_rows_shown, 3U) << "frame " << ran << ": the grid behind the wall";
        }
        else
        {
            EXPECT_EQ(rear_rows_shown, 0U) << "frame " << ran;
        }
    }
}

TEST_P(RendererTest, ViewsRenderedTogetherEqualViewsRenderedAlone)
{
    constexpr std::array<Extent, 3> EXTENTS{SMALL_EXTENT, Extent{.width = 160, .height = 160, .depth = 1}, Extent{.width = 200, .height = 120, .depth = 1}};
    const std::array<Vector3, 3> EYES{moving_eye(0), Vector3{.x = -6.0F, .y = 4.0F, .z = 2.0F}, Vector3{.x = 5.0F, .y = 1.5F, .z = 1.0F}};
    const std::array<DebugView, 3> DEBUG_VIEWS{DebugView::SHADED, DebugView::NORMALS, DebugView::SHADED};
    Renderer together{*m_device, renderer_description()};
    Renderer alone{*m_device, renderer_description()};
    TestScene together_scene{};
    TestScene alone_scene{};
    together_scene.build(together.scene());
    alone_scene.build(alone.scene());
    std::array<ViewHandle, 3> views{};
    std::vector<std::unique_ptr<ViewReader>> readers{};
    std::vector<std::pair<ViewHandle, ViewReader*>> reads{};
    for (std::size_t view = 0; view < 3; ++view)
    {
        views[view] = together.add_view(view_at(EYES[view], EXTENTS[view], CullingMode::FRUSTUM_AND_OCCLUSION, DEBUG_VIEWS[view]));
        readers.push_back(std::make_unique<ViewReader>(*m_device, EXTENTS[view], 256));
        reads.emplace_back(views[view], readers.back().get());
    }
    const ViewHandle single = alone.add_view(view_at(EYES[1], EXTENTS[1], CullingMode::FRUSTUM_AND_OCCLUSION, DEBUG_VIEWS[1]));
    ViewReader single_reader{*m_device, EXTENTS[1], 256};
    const std::array single_reads{std::pair{single, &single_reader}};
    FrameRunner together_runner{*m_device, SMALL_EXTENT};
    FrameRunner alone_runner{*m_device, SMALL_EXTENT};
    for (std::uint32_t frame = 0; frame < 4; ++frame)
    {
        together.scene().set_transform(together_scene.mover, TestScene::mover_transform(frame));
        alone.scene().set_transform(alone_scene.mover, TestScene::mover_transform(frame));
        const std::uint64_t together_frame = together_runner.run(together, reads);
        const std::uint64_t alone_frame = alone_runner.run(alone, single_reads);
        const ViewReadback shared = readers[1]->read(together_frame);
        const ViewReadback own = single_reader.read(alone_frame);
        ASSERT_EQ(visibility_differences(shared, own), 0U) << "frame " << frame;
        EXPECT_EQ(shared.output, own.output) << "frame " << frame;
        EXPECT_NE(readers[0]->read(together_frame).visibility, readers[2]->read(together_frame).visibility);
    }
    EXPECT_EQ(together.statistics().views, 3U);
}

TEST_P(RendererTest, FramesWithAndWithoutHistoryAgree)
{
    Renderer renderer{*m_device, renderer_description()};
    TestScene scene{};
    scene.build(renderer.scene());
    const ViewHandle view = renderer.add_view(view_at(moving_eye(2), SMALL_EXTENT, CullingMode::FRUSTUM_AND_OCCLUSION));
    ViewReader reader{*m_device, SMALL_EXTENT, 256};
    const std::array reads{std::pair{view, &reader}};
    FrameRunner runner{*m_device, SMALL_EXTENT};
    const std::uint64_t first = runner.run(renderer, reads);
    const ViewReadback without_history = reader.read(first);
    const ViewCounters first_counters = renderer.counters(view, first).value();
    (void)runner.run(renderer, reads);
    const std::uint64_t third = runner.run(renderer, reads);
    const ViewReadback with_history = reader.read(third);
    const ViewCounters third_counters = renderer.counters(view, third).value();
    EXPECT_EQ(visibility_differences(without_history, with_history), 0U);
    EXPECT_EQ(first_counters.first_phase_draws, 0U);
    EXPECT_EQ(first_counters.second_phase_draws, first_counters.visible);
    // Nothing changed: what was visible is drawn first, nothing is left for the second phase.
    EXPECT_EQ(third_counters.first_phase_draws, third_counters.visible);
    EXPECT_EQ(third_counters.second_phase_draws, 0U);
}

TEST_P(RendererTest, EveryDebugViewMatchesItsReferencePicture)
{
    constexpr Extent EXTENT{.width = 320, .height = 180, .depth = 1};
    Renderer renderer{*m_device, renderer_description(static_cast<std::uint32_t>(ENUMERATOR_COUNT<DebugView>))};
    TestScene scene{};
    scene.build(renderer.scene());
    std::vector<ViewHandle> views{};
    std::vector<std::unique_ptr<ViewReader>> readers{};
    std::vector<std::pair<ViewHandle, ViewReader*>> reads{};
    for (std::uint32_t debug = 0; debug < ENUMERATOR_COUNT<DebugView>; ++debug)
    {
        views.push_back(renderer.add_view(view_at(moving_eye(5), EXTENT, CullingMode::FRUSTUM_AND_OCCLUSION, static_cast<DebugView>(debug))));
        readers.push_back(std::make_unique<ViewReader>(*m_device, EXTENT, 256));
        reads.emplace_back(views.back(), readers.back().get());
    }
    FrameRunner runner{*m_device, EXTENT};
    std::uint64_t ran = 0;
    for (std::uint32_t frame = 0; frame < 4; ++frame)
    {
        // The camera and the mover move: the CULLING_PHASE view shows instances of both phases.
        for (std::uint32_t debug = 0; debug < ENUMERATOR_COUNT<DebugView>; ++debug)
        {
            renderer.update_view(views[debug], view_at(moving_eye(frame * 5), EXTENT, CullingMode::FRUSTUM_AND_OCCLUSION, static_cast<DebugView>(debug)));
        }
        renderer.scene().set_transform(scene.mover, TestScene::mover_transform(frame * 3));
        if (frame == 3)
        {
            // Not visible last frame: drawn by the second phase (the CULLING_PHASE view's other color).
            (void)renderer.scene().add_instance({.mesh = scene.meshes[TestScene::SPHERE],
                                                 .material = scene.materials[3],
                                                 .transform = {.translation = {.x = -1.6, .y = 0.75, .z = -1.5}, .scale = {.x = 1.2F, .y = 1.2F, .z = 1.2F}}});
        }
        ran = runner.run(renderer, reads);
    }
    const char* const pictures = std::getenv("GFX_TEST_PICTURE_DIRECTORY");
    for (std::uint32_t debug = 0; debug < ENUMERATOR_COUNT<DebugView>; ++debug)
    {
        const ViewReadback readback = readers[debug]->read(ran);
        const RgbaImage picture{.extent = EXTENT, .rgba = readback.output};
        std::string name{to_string(static_cast<DebugView>(debug))};
        std::ranges::transform(name, name.begin(), [](char character) { return static_cast<char>(std::tolower(static_cast<unsigned char>(character))); });
        if (pictures != nullptr)
        {
            render_graph_examples::write_file(std::filesystem::path{pictures} / std::format("renderer_{}_device{}.png", name, GetParam()),
                                              render_graph_examples::encode_png(picture));
        }
        const std::filesystem::path reference_path = std::filesystem::path{GFX_RENDERER_TEST_REFERENCES} / std::format("{}.png", name);
        if (!std::filesystem::exists(reference_path))
        {
            ADD_FAILURE() << "no reference picture " << reference_path;
            continue;
        }
        const RgbaImage reference = render_graph_examples::decode_png(render_graph_examples::read_file(reference_path));
        ASSERT_EQ(reference.extent.width, EXTENT.width);
        ASSERT_EQ(reference.extent.height, EXTENT.height);
        const render_graph_examples::ImageComparison comparison = render_graph_examples::compare_images(picture, reference);
        std::println("{}: against the reference, CIEDE2000 mean {:.3f}, 99th percentile {:.3f}, largest {:.2f}; SSIM {:.4f}", name,
                     comparison.mean_delta_e, comparison.p99_delta_e, comparison.maximum_delta_e, comparison.mean_ssim);
        constexpr render_graph_examples::ImageTolerance TOLERANCE{.p99_delta_e = 1.5, .mean_ssim = 0.99};
        EXPECT_TRUE(render_graph_examples::within(comparison, TOLERANCE))
            << name << ": CIEDE2000 mean " << comparison.mean_delta_e << ", 99th percentile " << comparison.p99_delta_e << ", largest "
            << comparison.maximum_delta_e << "; SSIM " << comparison.mean_ssim;
    }
}

TEST_P(RendererTest, AFieldOfTenThousandInstancesIsMeasured)
{
    // 10 000 instances (cubes, spheres and tori, 3.4 million triangles; every tenth row has walls 8 m wide with 4 m gaps) seen
    // at 1920 × 1080 from 3 m above the ground: the GPU time of each pass (validation layers on: they cost the CPU, not the GPU's
    // passes); a second view drawing everything gives the same picture.
    constexpr Extent EXTENT{.width = 1920, .height = 1080, .depth = 1};
    RendererDescription description = renderer_description();
    description.scene.maximum_instances = 16384;
    Renderer renderer{*m_device, description};
    TestScene scene{};
    scene.build(renderer.scene());
    // Only the scene's meshes and materials: its instances (the wall would hide the field) leave.
    for (const TestScene::Placed& placed : scene.instances)
    {
        renderer.scene().remove_instance(placed.handle);
    }
    std::uint32_t added = 0;
    for (std::uint32_t row = 0; row < 100 && added < 10000; ++row)
    {
        for (std::uint32_t column = 0; column < 100 && added < 10000; ++column, ++added)
        {
            const auto mesh = static_cast<TestScene::Mesh>(row % 5 == 0 ? TestScene::CUBE : (row + column) % 2 == 0 ? TestScene::SPHERE : TestScene::TORUS);
            const bool wall = row % 10 == 5 && column % 4 == 0;
            (void)renderer.scene().add_instance({.mesh = scene.meshes[wall ? TestScene::CUBE : mesh],
                                                 .material = scene.materials[(row + column) % scene.materials.size()],
                                                 .transform = {.translation = {.x = -150.0 + 3.0 * column, .y = wall ? 2.0 : 0.8, .z = -20.0 - 3.0 * row},
                                                               .scale = wall ? Vector3{.x = 8.0F, .y = 4.0F, .z = 0.5F} : Vector3{.x = 1.2F, .y = 1.2F, .z = 1.2F}}});
        }
    }
    const ViewHandle view = renderer.add_view(view_at({.y = 3.0F, .z = 0.0F}, EXTENT, CullingMode::FRUSTUM_AND_OCCLUSION, DebugView::SHADED, {},
                                                      {.y = 1.0F, .z = -60.0F}));
    // A second view drawing everything: the culled picture must equal it at this scale too.
    ViewDescription everything = renderer.view(view);
    everything.culling = CullingMode::NONE;
    everything.debug_name = "reference view";
    const ViewHandle reference = renderer.add_view(everything);
    ViewReader reader{*m_device, EXTENT, description.scene.maximum_instances};
    ViewReader reference_reader{*m_device, EXTENT, description.scene.maximum_instances};
    const std::array reads{std::pair{view, &reader}, std::pair{reference, &reference_reader}};
    FrameRunner runner{*m_device, EXTENT};
    std::map<std::string, double> totals{};
    std::uint32_t timed = 0;
    std::uint64_t last = 0;
    for (std::uint32_t frame = 0; frame < 24; ++frame)
    {
        last = runner.run(renderer, reads, false);
        const std::span<const PassTiming> timings = runner.graph().pass_timings();
        if (frame >= 8 && !timings.empty())
        {
            ++timed;
            for (const PassTiming& timing : timings)
            {
                totals[std::string{timing.name}] += timing.milliseconds;
            }
        }
    }
    runner.graph().wait_idle();
    const ViewReadback culled = reader.read(last);
    const ViewReadback drawn = reference_reader.read(last);
    EXPECT_EQ(visibility_differences(culled, drawn), 0U);
    std::println("{} instances shown in the picture", shown_slots(drawn).size());
    const ViewCounters counters = renderer.counters(view, last).value();
    std::println("{}: {} instances, {} drawn in the first phase, {} in the second, {} frustum culled, {} occlusion culled", m_physical_device->properties().name,
                 counters.tested, counters.first_phase_draws, counters.second_phase_draws, counters.frustum_culled, counters.occlusion_culled);
    double whole = 0.0;
    for (const auto& [name, milliseconds] : totals)
    {
        std::println("  {:<48} {:8.3f} ms", name, milliseconds / timed);
        whole += milliseconds / timed;
    }
    std::println("  {:<48} {:8.3f} ms", "every pass (both views)", whole);
    EXPECT_EQ(counters.tested, 10000U);
    EXPECT_GT(counters.occlusion_culled, 1000U);
    EXPECT_GT(timed, 0U);
}

TEST_P(RendererTest, ViewsOfEveryCullingModeShareAFrame)
{
    // A view with occlusion culling followed by a frustum-culled one and one drawing everything: their transients reuse each other's
    // memory (the planner aliases images of identical descriptions), and each view's picture equals the same view rendered alone.
    // Found by the allocation test: the Vulkan backend gave aliased images VK_IMAGE_CREATE_ALIAS_BIT, which made two such images
    // share one layout, and validation reported the other view's layouts (render-design.md §E R5).
    Renderer together{*m_device, renderer_description()};
    TestScene scene{};
    scene.build(together.scene());
    constexpr std::array<CullingMode, 3> MODES{CullingMode::FRUSTUM_AND_OCCLUSION, CullingMode::FRUSTUM, CullingMode::NONE};
    std::vector<ViewHandle> views{};
    std::vector<std::unique_ptr<ViewReader>> readers{};
    std::vector<std::pair<ViewHandle, ViewReader*>> reads{};
    for (const CullingMode mode : MODES)
    {
        views.push_back(together.add_view(view_at(moving_eye(4), SMALL_EXTENT, mode)));
        readers.push_back(std::make_unique<ViewReader>(*m_device, SMALL_EXTENT, 256));
        reads.emplace_back(views.back(), readers.back().get());
    }
    FrameRunner runner{*m_device, SMALL_EXTENT};
    std::uint64_t ran = 0;
    for (std::uint32_t frame = 0; frame < 3; ++frame)
    {
        ran = runner.run(together, reads);
    }
    for (std::size_t index = 0; index < MODES.size(); ++index)
    {
        Renderer alone{*m_device, renderer_description()};
        TestScene alone_scene{};
        alone_scene.build(alone.scene());
        const ViewHandle view = alone.add_view(view_at(moving_eye(4), SMALL_EXTENT, MODES[index]));
        ViewReader reader{*m_device, SMALL_EXTENT, 256};
        const std::array alone_reads{std::pair{view, &reader}};
        FrameRunner alone_runner{*m_device, SMALL_EXTENT};
        std::uint64_t alone_ran = 0;
        for (std::uint32_t frame = 0; frame < 3; ++frame)
        {
            alone_ran = alone_runner.run(alone, alone_reads);
        }
        EXPECT_EQ(readers[index]->read(ran).output, reader.read(alone_ran).output) << to_string(MODES[index]);
    }
}

INSTANTIATE_TEST_SUITE_P(Gpu, RendererTest, testing::ValuesIn(gfx::tests::usable_physical_devices()),
                         [](const testing::TestParamInfo<std::size_t>& information) { return std::format("Device{}", information.param); });

} // namespace
