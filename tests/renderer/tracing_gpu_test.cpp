// The renderer's tracer (render-design.md R10b) on every GPU of the machine, with the validation layers and synchronization
// validation: rays traced by the software tracer (every GPU) and by ray queries (devices with DeviceFeature::RAY_QUERY) against exact
// casts on the CPU — the nearest hit's instance, triangle, distance, barycentric weights and side, the nearest shadow caster, whether
// any is hit — over instances rotated and scaled 2 km from the world's origin, before and after instances move, leave and arrive and
// the frame's origin moves; meshes' acceleration structures built a few a frame; and what the renderer rebuilds when (statistics).
#include <gtest/gtest.h>

#include "tracing_test_support.hpp"

namespace
{

using namespace gfx::tests::renderer_gpu;
using namespace gfx::tests::renderer_tracing;

constexpr Extent EXTENT{.width = 64, .height = 64, .depth = 1};
// How far a float tracer's hit may stray from the exact one, per meter of the ray's distance from the frame's origin plus its length,
// divided by the cosine between the ray and the triangle's normal (the error across the ray is stretched along the plane by 1/cos).
constexpr double POSITION_TOLERANCE = 5.0e-7;
// Rays meeting a triangle at a cosine below this are grazing: never a clear verdict.
constexpr double GRAZING_COSINE = 1.0e-3;

using Double3 = std::array<double, 3>;

auto
sub(const Double3& a,
    const Double3& b) -> Double3
{
    return {a[0] - b[0], a[1] - b[1], a[2] - b[2]};
}

auto
cross(const Double3& a,
      const Double3& b) -> Double3
{
    return {a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]};
}

auto
dot(const Double3& a,
    const Double3& b) -> double
{
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}

auto
length(const Double3& a) -> double
{
    return std::sqrt(dot(a, a));
}

/// What the CPU's double-precision casts make of a ray among some instances: the nearest hit certainly inside its triangle and its
/// range, and whether it is clear — no other triangle within the margins could be the nearest (shared edges, ties, grazing rays, hits
/// at the range's ends).
struct CpuCast
{
    bool found = false;      // a hit certainly inside (its triangle and the ray's range)
    bool possible = false;   // a hit possibly inside (within the margins)
    bool clear = true;       // the nearest is unambiguous (or a certain miss)
    double t = 0.0;
    std::uint32_t instance = 0;
    std::uint32_t triangle = 0;
    double u = 0.0;
    double v = 0.0;
    bool front = true;
    Double3 point{};         // the hit
    Double3 corner{};        // its triangle's first corner and edges (a float tracer's weights are judged by the point they give)
    Double3 edge_1{};
    Double3 edge_2{};
    double tolerance = 0.0;  // how far a float tracer's hit may be from it
};

/// A ray against a triangle in double precision, with the margins a float tracer's verdict may need.
struct TriangleCast
{
    bool parallel = true;
    double u = 0.0;
    double v = 0.0;
    double t = 0.0;
    double determinant = 0.0;
    double tolerance = 0.0;                        // position tolerance at the hit (meters)
    std::array<double, 3> weight_margins{};        // the tolerance in each barycentric weight (u, v, 1 − u − v)
    bool grazing = false;
};

auto
cast_triangle(const Double3& origin,
              const Double3& direction,
              const Double3& a,
              const Double3& b,
              const Double3& c) -> TriangleCast
{
    TriangleCast cast{};
    const Double3 edge_1 = sub(b, a);
    const Double3 edge_2 = sub(c, a);
    const Double3 p = cross(direction, edge_2);
    cast.determinant = dot(edge_1, p);
    const double area = length(cross(edge_1, edge_2)); // twice the area
    if (area == 0.0 || std::abs(cast.determinant) < 1.0e-12 * area * length(direction))
    {
        return cast;
    }
    cast.parallel = false;
    const Double3 s = sub(origin, a);
    cast.u = dot(s, p) / cast.determinant;
    const Double3 q = cross(s, edge_1);
    cast.v = dot(direction, q) / cast.determinant;
    cast.t = dot(edge_2, q) / cast.determinant;
    const double cosine = std::abs(cast.determinant) / (area * length(direction));
    cast.grazing = cosine < GRAZING_COSINE;
    cast.tolerance = POSITION_TOLERANCE * (length(origin) + std::abs(cast.t) * length(direction) + 1.0) / std::max(cosine, GRAZING_COSINE);
    // A weight's margin: the tolerance over the height of the corner it weighs.
    cast.weight_margins = {cast.tolerance * length(edge_2) / area, cast.tolerance * length(edge_1) / area, cast.tolerance * length(sub(c, b)) / area};
    return cast;
}

/// The traced scene on the CPU: each traced instance's triangles in the frame's space (its model rows, as the GPU reads them).
class CpuScene
{
public:
    /// @p casts_shadow: whether the instance at a place (the model's translation, relative to the frame's origin) casts shadows, as the
    /// test made it (the masks the scene lists are checked against it, not trusted).
    template<class CastsShadow>
    void build(std::span<const TracedInstance> traced,
               const std::map<std::uint32_t, const MeshData*>& meshes_by_first_index,
               CastsShadow&& casts_shadow)
    {
        m_instances.clear();
        for (const TracedInstance& instance : traced)
        {
            Placed& placed = m_instances.emplace_back();
            placed.slot = instance.slot;
            placed.mask = RENDERER_TRACE_MASK_ALL | (casts_shadow(instance.model[3], instance.model[7], instance.model[11]) ? RENDERER_TRACE_MASK_SHADOW : 0U);
            EXPECT_EQ(instance.mask, placed.mask) << "instance in slot " << instance.slot;
            const MeshData& mesh = *meshes_by_first_index.at(instance.first_index);
            const auto row = [&instance](std::size_t r, std::size_t c) { return static_cast<double>(instance.model[r * 4 + c]); };
            for (const MeshVertex& vertex : mesh.vertices)
            {
                const Double3 local{vertex.position.x, vertex.position.y, vertex.position.z};
                placed.positions.push_back({row(0, 0) * local[0] + row(0, 1) * local[1] + row(0, 2) * local[2] + row(0, 3),
                                            row(1, 0) * local[0] + row(1, 1) * local[1] + row(1, 2) * local[2] + row(1, 3),
                                            row(2, 0) * local[0] + row(2, 1) * local[1] + row(2, 2) * local[2] + row(2, 3)});
            }
            placed.indices = mesh.indices;
            for (const Double3& position : placed.positions)
            {
                for (std::size_t axis = 0; axis < 3; ++axis)
                {
                    placed.center[axis] += position[axis] / static_cast<double>(placed.positions.size());
                }
            }
            for (const Double3& position : placed.positions)
            {
                placed.radius = std::max(placed.radius, length(sub(position, placed.center)));
            }
        }
    }

    [[nodiscard]] auto cast(const Ray& ray,
                            std::uint32_t mask) const -> CpuCast
    {
        const Double3 origin{ray.origin[0], ray.origin[1], ray.origin[2]};
        const Double3 direction{ray.direction[0], ray.direction[1], ray.direction[2]};
        CpuCast result{};
        result.t = std::numeric_limits<double>::infinity();
        // Every triangle the ray possibly meets in its range (with the margins), the certain ones among them.
        m_possible.clear();
        for (const Placed& placed : m_instances)
        {
            if ((placed.mask & mask) == 0 || !reaches(placed, origin, direction, ray))
            {
                continue;
            }
            for (std::size_t triangle = 0; triangle < placed.indices.size() / 3; ++triangle)
            {
                const Double3& a = placed.positions[placed.indices[triangle * 3]];
                const Double3& b = placed.positions[placed.indices[triangle * 3 + 1]];
                const Double3& c = placed.positions[placed.indices[triangle * 3 + 2]];
                const TriangleCast cast = cast_triangle(origin, direction, a, b, c);
                if (cast.parallel)
                {
                    continue;
                }
                const double w = 1.0 - cast.u - cast.v;
                const auto& m = cast.weight_margins;
                const double t_margin = cast.tolerance / length(direction);
                if (!(cast.u > -m[0] && cast.v > -m[1] && w > -m[2] && cast.t > ray.t_min - t_margin && cast.t < ray.t_max + t_margin))
                {
                    continue;
                }
                result.possible = true;
                m_possible.emplace_back(cast.t, t_margin, placed.slot, static_cast<std::uint32_t>(triangle), cast.grazing);
                const bool certain = !cast.grazing && cast.u > m[0] && cast.v > m[1] && w > m[2] && cast.t > ray.t_min + t_margin && cast.t < ray.t_max - t_margin;
                if (certain && cast.t < result.t)
                {
                    result.found = true;
                    result.t = cast.t;
                    result.instance = placed.slot;
                    result.triangle = static_cast<std::uint32_t>(triangle);
                    result.u = cast.u;
                    result.v = cast.v;
                    result.front = cast.determinant > 0.0;
                    result.corner = a;
                    result.edge_1 = sub(b, a);
                    result.edge_2 = sub(c, a);
                    result.tolerance = cast.tolerance;
                    result.point = {origin[0] + cast.t * direction[0], origin[1] + cast.t * direction[1], origin[2] + cast.t * direction[2]};
                }
            }
        }
        if (!result.found)
        {
            result.clear = !result.possible; // a certain miss, or nothing to say
            return result;
        }
        // Clear when no other possible hit could be as near (within both margins), and the nearest is not grazing.
        for (const auto& [t, margin, instance, triangle, grazing] : m_possible)
        {
            const bool same = instance == result.instance && triangle == result.triangle;
            if ((same && grazing) || (!same && t - margin < result.t + result.tolerance / length(direction)))
            {
                result.clear = false;
                break;
            }
        }
        return result;
    }

private:
    struct Placed
    {
        std::uint32_t slot = 0;
        std::uint32_t mask = 0;
        std::vector<Double3> positions{};
        std::vector<std::uint32_t> indices{};
        Double3 center{};
        double radius = 0.0;
    };

    /// Whether the ray's range passes through the instance's bounding sphere (grown by a millimeter).
    [[nodiscard]] static auto reaches(const Placed& placed,
                                      const Double3& origin,
                                      const Double3& direction,
                                      const Ray& ray) -> bool
    {
        const Double3 to_center = sub(placed.center, origin);
        const double squared = dot(direction, direction);
        const double along = dot(to_center, direction) / squared;
        const double radius = placed.radius + 1.0e-3;
        const double across = dot(to_center, to_center) - along * along * squared;
        if (across > radius * radius)
        {
            return false;
        }
        const double half = std::sqrt((radius * radius - std::max(across, 0.0)) / squared);
        return along + half > ray.t_min && along - half < ray.t_max;
    }

    std::vector<Placed> m_instances{};
    mutable std::vector<std::tuple<double, double, std::uint32_t, std::uint32_t, bool>> m_possible{};
};

/// The tracer tests' world: meshes of several sizes, instances rotated and scaled around a camera 2 km from the world's origin.
struct TraceWorld
{
    static constexpr WorldPoint CENTER{.x = 3000.25, .y = 1.5, .z = -2000.75};

    std::vector<MeshData> meshes{};
    std::vector<MeshHandle> handles{};
    std::vector<InstanceHandle> instances{};
    std::vector<std::pair<WorldPoint, bool>> casters{}; // each instance's place and whether it casts shadows
    MaterialHandle material{};

    void build(Scene& scene,
               std::uint32_t seed)
    {
        meshes = {cube_mesh(), sphere_mesh(24, 12), plane_mesh(2.0F, 4), torus_mesh(0.8F, 0.25F, 24, 8), sphere_mesh(64, 32)};
        for (const MeshData& mesh : meshes)
        {
            handles.push_back(scene.add_mesh({.vertices = mesh.vertices, .indices = mesh.indices}));
        }
        material = scene.add_material({});
        std::mt19937 random{seed};
        std::uniform_real_distribution<float> unit{-1.0F, 1.0F};
        std::uniform_real_distribution<float> size{0.5F, 3.0F};
        for (std::uint32_t index = 0; index < 48; ++index)
        {
            const Quaternion rotation = normalized(Quaternion{.x = unit(random), .y = unit(random), .z = unit(random), .w = unit(random)});
            const InstanceTransform transform{.translation = CENTER + Vector3{.x = 20.0F * unit(random), .y = 4.0F * unit(random), .z = 20.0F * unit(random)},
                                              .rotation = rotation,
                                              .scale = {.x = size(random), .y = size(random), .z = size(random)}};
            const InstanceFlag flags = index % 5 == 0 ? InstanceFlag::CASTS_NO_SHADOW : index % 11 == 3 ? InstanceFlag::HIDDEN : InstanceFlag::NONE;
            instances.push_back(scene.add_instance({.mesh = handles[index % handles.size()], .material = material, .transform = transform, .flags = flags}));
            casters.emplace_back(transform.translation, flags != InstanceFlag::CASTS_NO_SHADOW);
        }
    }

    /// Whether the instance at @p x, @p y, @p z relative to @p origin casts shadows (the nearest place the world holds).
    [[nodiscard]] auto casts_shadow(const WorldPoint& origin) const
    {
        return [this, origin](float x, float y, float z)
        {
            const auto distance = [&](const std::pair<WorldPoint, bool>& caster)
            { return std::hypot(caster.first.x - origin.x - x, caster.first.y - origin.y - y, caster.first.z - origin.z - z); };
            return std::ranges::min(casters, {}, distance).second;
        };
    }

    /// Moves instance @p index (its place remembered).
    void move(Scene& scene,
              std::size_t index,
              const InstanceTransform& transform)
    {
        scene.set_transform(instances[index], transform);
        casters[index].first = transform.translation;
    }

    [[nodiscard]] auto meshes_by_first_index(const Scene& scene) const -> std::map<std::uint32_t, const MeshData*>
    {
        std::map<std::uint32_t, const MeshData*> found{};
        for (std::size_t index = 0; index < handles.size(); ++index)
        {
            found[scene.mesh_record(handles[index]).first_index] = &meshes[index];
        }
        return found;
    }
};

/// Rays through the world: from places around it, half aimed at an instance, a quarter with a finite range.
auto
make_rays(const Scene& scene,
          std::span<const TracedInstance> traced,
          std::uint32_t seed) -> std::vector<Ray>
{
    static_cast<void>(scene);
    std::mt19937 random{seed};
    std::uniform_real_distribution<float> unit{-1.0F, 1.0F};
    std::uniform_real_distribution<float> range{1.0F, 30.0F};
    std::vector<Ray> rays(RAY_COUNT);
    // The world's center relative to the frame's origin: the traced instances' mean place.
    std::array<float, 3> center{};
    for (const TracedInstance& instance : traced)
    {
        for (std::size_t axis = 0; axis < 3; ++axis)
        {
            center[axis] += instance.model[axis * 4 + 3] / static_cast<float>(traced.size());
        }
    }
    for (std::uint32_t index = 0; index < RAY_COUNT; ++index)
    {
        Ray& ray = rays[index];
        for (std::size_t axis = 0; axis < 3; ++axis)
        {
            ray.origin[axis] = center[axis] + 25.0F * unit(random);
        }
        if (index % 2 == 0)
        {
            const TracedInstance& target = traced[index / 2 % traced.size()];
            for (std::size_t axis = 0; axis < 3; ++axis)
            {
                ray.direction[axis] = target.model[axis * 4 + 3] + 0.6F * unit(random) - ray.origin[axis];
            }
        }
        else
        {
            ray.direction = {unit(random), unit(random), unit(random)};
        }
        const float norm = std::hypot(ray.direction[0], ray.direction[1], ray.direction[2]);
        for (float& component : ray.direction)
        {
            component /= norm;
        }
        ray.t_min = 1.0e-3F;
        ray.t_max = index % 4 == 1 ? range(random) : 1.0e30F;
    }
    return rays;
}

/// Checks a probe's results against the CPU's casts; returns how many rays hit clearly.
auto
check_results(std::span<const Ray> rays,
              std::span<const GpuResult> results,
              const CpuScene& cpu,
              std::string_view tracer) -> std::uint32_t
{
    std::uint32_t clear_hits = 0;
    std::uint32_t clear_misses = 0;
    std::uint32_t unclear = 0;
    std::uint32_t wrong = 0;
    std::uint32_t front_faces = 0;
    double largest_error = 0.0;
    for (std::size_t index = 0; index < rays.size(); ++index)
    {
        const Ray& ray = rays[index];
        const GpuResult& result = results[index];
        const auto check = [&](const CpuCast& expected, const GpuHit& hit, bool front, bool check_front, std::string_view what)
        {
            if (!expected.clear)
            {
                ++unclear;
                return;
            }
            bool right = hit.found == expected.found;
            if (right && expected.found)
            {
                // The same triangle and side; the point its distance gives and the point its weights give near the exact hit.
                const Double3 along{ray.origin[0] + hit.t * static_cast<double>(ray.direction[0]), ray.origin[1] + hit.t * static_cast<double>(ray.direction[1]),
                                    ray.origin[2] + hit.t * static_cast<double>(ray.direction[2])};
                Double3 weighted = expected.corner;
                for (std::size_t axis = 0; axis < 3; ++axis)
                {
                    weighted[axis] += hit.u * expected.edge_1[axis] + hit.v * expected.edge_2[axis];
                }
                right = hit.instance == expected.instance && hit.triangle == expected.triangle && length(sub(along, expected.point)) <= expected.tolerance &&
                        length(sub(weighted, expected.point)) <= expected.tolerance && (!check_front || front == expected.front);
                largest_error = std::max({largest_error, length(sub(along, expected.point)) / expected.tolerance,
                                          length(sub(weighted, expected.point)) / expected.tolerance});
            }
            if (!right && wrong < 8)
            {
                ADD_FAILURE() << tracer << " ray " << index << " (" << what << "): expected " << (expected.found ? "a hit" : "no hit") << " instance "
                              << expected.instance << " triangle " << expected.triangle << " t " << expected.t << " u " << expected.u << " v " << expected.v
                              << " front " << expected.front << "; got " << (hit.found ? "a hit" : "no hit") << " instance " << hit.instance << " triangle "
                              << hit.triangle << " t " << hit.t << " u " << hit.u << " v " << hit.v << " front " << front;
            }
            wrong += right ? 0U : 1U;
            if (expected.found)
            {
                ++clear_hits;
                front_faces += check_front && expected.front ? 1U : 0U;
            }
            else
            {
                ++clear_misses;
            }
        };
        check(cpu.cast(ray, RENDERER_TRACE_MASK_ALL), result.nearest, result.front, true, "nearest");
        const CpuCast shadow = cpu.cast(ray, RENDERER_TRACE_MASK_SHADOW);
        check(shadow, result.shadow, false, false, "nearest shadow caster");
        // Anything casting shadows: hit when a hit is certain, missed when none is possible.
        if ((shadow.found && !result.any_shadow) || (!shadow.possible && result.any_shadow))
        {
            if (wrong < 8)
            {
                ADD_FAILURE() << tracer << " ray " << index << ": any shadow caster " << result.any_shadow << ", expected " << shadow.found;
            }
            ++wrong;
        }
    }
    std::println("{}: {} clear hits ({} of the nearest on front faces), {} clear misses, {} unclear, {} wrong; largest error {:.3f} of the "
                 "tolerance",
                 tracer, clear_hits, front_faces, clear_misses, unclear, wrong, largest_error);
    EXPECT_EQ(wrong, 0U) << tracer;
    EXPECT_LT(unclear, rays.size() / 20) << tracer << ": few rays sit on edges, ties or the range's ends";
    return clear_hits;
}

/// The fixture: a device on each GPU (with ray queries where the GPU has them).
class TracingGpuTest : public RendererGpuTest
{
protected:
    /// Ray queries requested where the GPU has them (the software tracer runs everywhere).
    [[nodiscard]] auto required_features() const -> std::vector<DeviceFeature> override
    {
        return m_physical_device->supports(DeviceFeature::RAY_QUERY) ? std::vector<DeviceFeature>{DeviceFeature::RAY_QUERY} : std::vector<DeviceFeature>{};
    }

    void SetUp() override
    {
        RendererGpuTest::SetUp();
        m_ray_queries = m_device != nullptr && m_device->enabled(DeviceFeature::RAY_QUERY);
    }

    [[nodiscard]] static auto tracing_description(TraceMethod method) -> RendererDescription
    {
        RendererDescription description = renderer_description(1);
        description.scene.maximum_trace_words = 1U << 20U;
        description.tracing = method;
        return description;
    }

    /// Runs frames of @p renderer (one view looking at the world), tracing @p rays in the last.
    auto trace(Renderer& renderer,
               FrameRunner& runner,
               TraceProbe& probe,
               std::span<const Ray> rays,
               std::uint32_t frames) -> std::vector<GpuResult>
    {
        probe.set_rays(rays);
        for (std::uint32_t frame = 0; frame < frames; ++frame)
        {
            ++m_frame;
            RenderGraph& graph = runner.graph();
            graph.begin_frame(m_frame);
            renderer.declare(graph);
            if (frame + 1 == frames)
            {
                probe.declare(graph, renderer.trace_inputs());
            }
            graph.execute();
            m_most_waiting = std::max(m_most_waiting, renderer.statistics().bottom_levels_waiting);
            m_most_built = std::max(m_most_built, renderer.statistics().bottom_levels_built);
        }
        runner.graph().wait_idle();
        return probe.results();
    }

    bool m_ray_queries{false};
    std::uint64_t m_frame{0};
    std::uint32_t m_most_waiting{0};
    std::uint32_t m_most_built{0};
};

TEST_P(TracingGpuTest, RaysMeetWhatTheCpuCastsMeet)
{
    std::vector<TraceMethod> methods{TraceMethod::SOFTWARE};
    if (m_ray_queries)
    {
        methods.push_back(TraceMethod::HARDWARE);
    }
    std::vector<std::vector<GpuResult>> by_method{};
    std::vector<Ray> rays{};
    for (const TraceMethod method : methods)
    {
        const std::string tracer{to_string(method)};
        // The hardware tracer builds one mesh's structure a frame (a scratch budget of a byte: the first build always fits).
        RendererDescription description = tracing_description(method);
        description.trace_build_scratch_bytes = 1;
        Renderer renderer{*m_device, description};
        m_most_waiting = 0;
        m_most_built = 0;
        ASSERT_EQ(renderer.statistics().tracing, method);
        TraceWorld world{};
        world.build(renderer.scene(), 7);
        const ViewHandle view = renderer.add_view({.camera = test_camera({.x = 0.0F, .y = 2.0F, .z = 30.0F}, {}, 1.0F),
                                                   .camera_origin = TraceWorld::CENTER,
                                                   .extent = EXTENT});
        static_cast<void>(view);
        FrameRunner runner{*m_device, EXTENT};
        TraceProbe probe{*m_device, method == TraceMethod::HARDWARE};

        // The first frames: every mesh whole, the instances traced (by ray queries once each mesh's structure is built).
        std::vector<GpuResult> results = trace(renderer, runner, probe, std::vector<Ray>(1), 8);
        if (method == TraceMethod::HARDWARE)
        {
            EXPECT_EQ(m_most_built, 1U);
            EXPECT_EQ(m_most_waiting, 4U) << "five meshes: one built in each of the first frames";
        }
        std::vector<TracedInstance> traced{};
        renderer.scene().traced_instances(renderer.origin(), traced);
        ASSERT_EQ(traced.size(), 48U - 4U) << "hidden instances are not traced";
        if (rays.empty())
        {
            rays = make_rays(renderer.scene(), traced, 11);
        }
        CpuScene cpu{};
        cpu.build(traced, world.meshes_by_first_index(renderer.scene()), world.casts_shadow(renderer.origin()));
        results = trace(renderer, runner, probe, rays, 1);
        EXPECT_GT(check_results(rays, results, cpu, tracer), RAY_COUNT / 4);
        by_method.push_back(results);

        // An instance moves: the next frame traces it at its new place.
        world.move(renderer.scene(), 0, {.translation = TraceWorld::CENTER + Vector3{.x = 2.0F, .y = 0.5F, .z = 3.0F}, .scale = {.x = 4.0F, .y = 4.0F, .z = 4.0F}});
        (void)trace(renderer, runner, probe, std::vector<Ray>(1), 1);
        EXPECT_TRUE(renderer.statistics().trace_scene_built);
        renderer.scene().traced_instances(renderer.origin(), traced);
        cpu.build(traced, world.meshes_by_first_index(renderer.scene()), world.casts_shadow(renderer.origin()));
        results = trace(renderer, runner, probe, rays, 1);
        EXPECT_GT(check_results(rays, results, cpu, tracer + " after a move"), RAY_COUNT / 4);

        // Instances leave and arrive (a mesh added now: traced once uploaded): the next frames trace the new world.
        world.casters[1].first = TraceWorld::CENTER + Vector3{.y = 1.0e6F}; // gone
        renderer.scene().remove_instance(world.instances[1]);
        const MeshData arriving = torus_mesh(1.5F, 0.4F, 32, 12);
        world.meshes.push_back(arriving);
        world.handles.push_back(renderer.scene().add_mesh({.vertices = arriving.vertices, .indices = arriving.indices}));
        world.instances.push_back(renderer.scene().add_instance(
            {.mesh = world.handles.back(), .material = world.material, .transform = {.translation = TraceWorld::CENTER + Vector3{.x = -4.0F, .z = 2.0F}}}));
        world.casters.emplace_back(TraceWorld::CENTER + Vector3{.x = -4.0F, .z = 2.0F}, true);
        (void)trace(renderer, runner, probe, std::vector<Ray>(1), 2);
        renderer.scene().traced_instances(renderer.origin(), traced);
        ASSERT_EQ(traced.size(), 48U - 4U) << "one left, one arrived";
        cpu.build(traced, world.meshes_by_first_index(renderer.scene()), world.casts_shadow(renderer.origin()));
        results = trace(renderer, runner, probe, rays, 1);
        EXPECT_GT(check_results(rays, results, cpu, tracer + " after changes"), RAY_COUNT / 4);

        // Steady frames rebuild nothing (the top level's copies once each after the change, then never).
        for (std::uint32_t frame = 0; frame < 4; ++frame)
        {
            (void)trace(renderer, runner, probe, rays, 1);
        }
        EXPECT_FALSE(renderer.statistics().trace_scene_built);
        EXPECT_FALSE(renderer.statistics().top_level_built);
        EXPECT_EQ(renderer.statistics().bottom_levels_built, 0U);

        // The frame's origin moves (the camera 1.5 km east): the instances are traced relative to the new one.
        const WorldPoint old_origin = renderer.origin();
        renderer.update_view(view, {.camera = test_camera({.x = 0.0F, .y = 2.0F, .z = 30.0F}, {}, 1.0F),
                                    .camera_origin = TraceWorld::CENTER + Vector3{.x = 1500.0F},
                                    .extent = EXTENT});
        (void)trace(renderer, runner, probe, std::vector<Ray>(1), 1);
        const WorldPoint new_origin = renderer.origin();
        ASSERT_FALSE(new_origin == old_origin);
        EXPECT_TRUE(renderer.statistics().trace_scene_built);
        std::vector<Ray> moved = rays;
        for (Ray& ray : moved)
        {
            ray.origin = {static_cast<float>(ray.origin[0] + (old_origin.x - new_origin.x)), static_cast<float>(ray.origin[1] + (old_origin.y - new_origin.y)),
                          static_cast<float>(ray.origin[2] + (old_origin.z - new_origin.z))};
        }
        renderer.scene().traced_instances(new_origin, traced);
        cpu.build(traced, world.meshes_by_first_index(renderer.scene()), world.casts_shadow(new_origin));
        results = trace(renderer, runner, probe, moved, 1);
        EXPECT_GT(check_results(moved, results, cpu, tracer + " after the origin moved"), RAY_COUNT / 4);
    }
    if (by_method.size() == 2)
    {
        // Ray queries and the software tracer agree on every ray both see clearly (the CPU's verdicts above), and on the side met.
        std::uint32_t same = 0;
        for (std::size_t index = 0; index < rays.size(); ++index)
        {
            const GpuResult& software = by_method[0][index];
            const GpuResult& hardware = by_method[1][index];
            if (software.nearest.found && hardware.nearest.found && software.nearest.instance == hardware.nearest.instance &&
                software.nearest.triangle == hardware.nearest.triangle)
            {
                ++same;
                EXPECT_EQ(software.front, hardware.front) << "ray " << index;
            }
        }
        std::println("hardware and software: {} rays met the same triangle", same);
        EXPECT_GT(same, RAY_COUNT / 4);
    }
}

TEST_P(TracingGpuTest, AutomaticTracingPicksRayQueriesWhereTheDeviceHasThem)
{
    Renderer renderer{*m_device, tracing_description(TraceMethod::AUTOMATIC)};
    EXPECT_EQ(renderer.statistics().tracing, m_ray_queries ? TraceMethod::HARDWARE : TraceMethod::SOFTWARE);
    if (!m_ray_queries)
    {
        try
        {
            Renderer refused{*m_device, tracing_description(TraceMethod::HARDWARE)};
            ADD_FAILURE() << "a hardware tracer was made without ray queries";
        }
        catch (const BackendCapabilityError& error)
        {
            EXPECT_NE(std::string_view{error.what()}.find("RAY_QUERY"), std::string_view::npos) << error.what();
        }
    }
}

INSTANTIATE_TEST_SUITE_P(Gpu, TracingGpuTest, testing::ValuesIn(gfx::tests::usable_physical_devices()),
                         [](const testing::TestParamInfo<std::size_t>& information) { return std::format("Device{}", information.param); });

} // namespace
