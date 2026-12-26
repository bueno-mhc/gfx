#pragma once
// The renderer's tracer tests' support (tracing_gpu_test.cpp, traced_gpu_test.cpp, allocation_test.cpp): rays traced in a frame of the
// renderer's graph by the probe shader (tests/renderer/shaders/trace_probe.glsl, a module with the software tracer and one with ray
// queries) and read back; the same rays cast exactly on the CPU (CpuScene).
// Include after gtest.
#include "renderer_test_support.hpp"

import gfx.tests.renderer_shaders;

namespace gfx::tests::renderer_tracing
{

using namespace gfx::tests::renderer_gpu;

constexpr std::uint32_t RAY_COUNT = 4096;
constexpr std::uint32_t RESULT_WORDS = 16;
constexpr std::uint32_t RAY_FLOATS = 8;

struct Ray
{
    std::array<float, 3> origin{};
    float t_min = 0.0F;
    std::array<float, 3> direction{};
    float t_max = 0.0F;
};

/// A hit as the probe wrote it.
struct GpuHit
{
    bool found = false;
    float t = 0.0F;
    std::uint32_t instance = 0;
    std::uint32_t triangle = 0;
    float u = 0.0F;
    float v = 0.0F;
};

struct GpuResult
{
    GpuHit nearest{};
    bool front = false;
    std::uint32_t mesh = 0; // the nearest hit's traced mesh
    GpuHit shadow{};
    bool any_shadow = false;
};

/// Traces rays through the renderer's tracer in a frame of its graph and reads the results back.
class TraceProbe
{
public:
    TraceProbe(Device& device,
               bool hardware)
        : m_hardware{hardware}
        , m_module{device.create_shader_module(hardware ? gfx::tests::renderer_shaders::trace_probe_hardware_comp
                                                        : gfx::tests::renderer_shaders::trace_probe_software_comp)}
        , m_pipeline{device.create_compute_pipeline({.shader = m_module->handle(), .debug_name = "test: trace probe"})}
        , m_rays{device.create_buffer({.size = std::uint64_t{RAY_COUNT} * RAY_FLOATS * 4,
                                       .usage = BufferUsage::STORAGE,
                                       .location = MemoryLocation::HOST_UPLOAD,
                                       .debug_name = "test: rays"})}
        , m_results{device.create_buffer({.size = std::uint64_t{RAY_COUNT} * RESULT_WORDS * 4,
                                          .usage = BufferUsage::TRANSFER_DESTINATION,
                                          .location = MemoryLocation::HOST_READBACK,
                                          .bindless = false,
                                          .debug_name = "test: trace results"})}
    {
    }

    void set_rays(std::span<const Ray> rays)
    {
        std::memcpy(m_rays->mapped_memory().data(), rays.data(), rays.size_bytes());
        m_rays->flush_mapped_range();
        m_count = static_cast<std::uint32_t>(rays.size());
    }

    void declare(RenderGraph& graph,
                 const TraceInputs& inputs)
    {
        ImportedBuffer rays = ImportedBuffer::of(*m_rays);
        rays.initial_state = ResourceState::SHADER_STORAGE_READ;
        rays.final_state = ResourceState::SHADER_STORAGE_READ;
        ImportedBuffer results = ImportedBuffer::of(*m_results);
        results.initial_state = ResourceState::UNDEFINED;
        results.final_state = ResourceState::HOST_READ;
        struct Probe
        {
            TraceInputs inputs{};
            GraphBuffer rays{};
            GraphBuffer written{};
        };
        const Probe& probe = graph.add_compute_pass<Probe>(
            "test: trace probe",
            [&](PassBuilder& pass, Probe& data)
            {
                data.inputs = inputs;
                data.rays = graph.import_buffer(rays);
                pass.read(data.rays, ResourceState::SHADER_STORAGE_READ);
                if (m_hardware)
                {
                    pass.read(data.inputs.structure, ResourceState::ACCELERATION_STRUCTURE_READ);
                }
                else
                {
                    pass.read(data.inputs.scene, ResourceState::SHADER_STORAGE_READ);
                    pass.read(data.inputs.pool, ResourceState::SHADER_STORAGE_READ);
                    pass.read(data.inputs.vertices, ResourceState::SHADER_STORAGE_READ);
                    pass.read(data.inputs.indices, ResourceState::SHADER_STORAGE_READ);
                }
                data.written = pass.write(pass.create_buffer({.size = std::uint64_t{RAY_COUNT} * RESULT_WORDS * 4, .debug_name = "test: trace results"}),
                                          ResourceState::COMPUTE_SHADER_STORAGE_WRITE);
            },
            [this](const Probe& data, PassContext& context, ComputeRecorder& recorder)
            {
                struct Push
                {
                    std::uint32_t scene = 0;
                    std::uint32_t pool = 0;
                    std::uint32_t vertices = 0;
                    std::uint32_t indices = 0;
                    std::uint32_t structure = 0;
                    std::uint32_t rays = 0;
                    std::uint32_t results = 0;
                    std::uint32_t count = 0;
                };
                Push push{.rays = context.storage_index(data.rays).value(), .results = context.storage_index(data.written).value(), .count = m_count};
                if (m_hardware)
                {
                    push.structure = data.inputs.structure_index.value();
                }
                else
                {
                    push.scene = context.storage_index(data.inputs.scene).value();
                    push.pool = context.storage_index(data.inputs.pool).value();
                    push.vertices = context.storage_index(data.inputs.vertices).value();
                    push.indices = context.storage_index(data.inputs.indices).value();
                }
                recorder.bind_pipeline(m_pipeline->handle());
                recorder.push_constants(push);
                recorder.dispatch((m_count + 63) / 64, 1, 1);
            });
        struct Copy
        {
            GraphBuffer written{};
            GraphBuffer results{};
        };
        graph.add_transfer_pass<Copy>(
            "test: trace results read back",
            [&](PassBuilder& pass, Copy& data)
            {
                data.written = probe.written;
                pass.read(data.written, ResourceState::TRANSFER_SOURCE);
                data.results = pass.write(graph.import_buffer(results), ResourceState::TRANSFER_DESTINATION);
            },
            [](const Copy& data, PassContext& context, TransferRecorder& recorder)
            {
                const std::array region{BufferCopyRegion{.size = std::uint64_t{RAY_COUNT} * RESULT_WORDS * 4}};
                recorder.copy_buffer(context.buffer(data.written), context.buffer(data.results), region);
            });
    }

    [[nodiscard]] auto results() const -> std::vector<GpuResult>
    {
        m_results->invalidate_mapped_range();
        const std::span<const std::byte> bytes = m_results->mapped_memory();
        std::vector<GpuResult> results(m_count);
        const auto word = [&bytes](std::size_t index)
        {
            std::uint32_t value = 0;
            std::memcpy(&value, bytes.data() + index * 4, 4);
            return value;
        };
        const auto hit = [&word](std::size_t first)
        {
            return GpuHit{.found = word(first) != 0,
                          .t = std::bit_cast<float>(word(first + 1)),
                          .instance = word(first + 2),
                          .triangle = word(first + 3),
                          .u = std::bit_cast<float>(word(first + 4)),
                          .v = std::bit_cast<float>(word(first + 5))};
        };
        for (std::size_t ray = 0; ray < m_count; ++ray)
        {
            const std::size_t first = ray * RESULT_WORDS;
            results[ray] = {.nearest = hit(first), .front = word(first + 6) != 0, .mesh = word(first + 7), .shadow = hit(first + 8), .any_shadow = word(first + 14) != 0};
        }
        return results;
    }

private:
    bool m_hardware{false};
    std::unique_ptr<ShaderModule> m_module{};
    std::unique_ptr<ComputePipeline> m_pipeline{};
    std::unique_ptr<Buffer> m_rays{};
    std::unique_ptr<Buffer> m_results{};
    std::uint32_t m_count{0};
};

// How far a float tracer's hit may stray from the exact one, per meter of the ray's distance from the frame's origin plus its length,
// divided by the cosine between the ray and the triangle's normal (the error across the ray is stretched along the plane by 1/cos).
constexpr double POSITION_TOLERANCE = 5.0e-7;
// Rays meeting a triangle at a cosine below this are grazing: never a clear verdict.
constexpr double GRAZING_COSINE = 1.0e-3;

using Double3 = std::array<double, 3>;

inline auto
sub(const Double3& a,
    const Double3& b) -> Double3
{
    return {a[0] - b[0], a[1] - b[1], a[2] - b[2]};
}

inline auto
cross(const Double3& a,
      const Double3& b) -> Double3
{
    return {a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]};
}

inline auto
dot(const Double3& a,
    const Double3& b) -> double
{
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}

inline auto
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
    std::uint32_t mesh = 0;  // the traced mesh's slot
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

/// @p origin_error, @p direction_error: how far the float tracer's ray may have started from @p origin (meters) and turned from
/// @p direction (radians), besides the tracer's own error.
inline auto
cast_triangle(const Double3& origin,
              const Double3& direction,
              const Double3& a,
              const Double3& b,
              const Double3& c,
              double origin_error = 0.0,
              double direction_error = 0.0) -> TriangleCast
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
    cast.tolerance = (POSITION_TOLERANCE * (length(origin) + std::abs(cast.t) * length(direction) + 1.0) + origin_error +
                      direction_error * std::abs(cast.t) * length(direction)) /
                     std::max(cosine, GRAZING_COSINE);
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
            placed.mesh = instance.mesh;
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

    /// @p origin_error, @p direction_error: as cast_triangle's (rays a float shader made from a reconstructed position).
    [[nodiscard]] auto cast(const Ray& ray,
                            std::uint32_t mask,
                            double origin_error = 0.0,
                            double direction_error = 0.0) const -> CpuCast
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
                const TriangleCast cast = cast_triangle(origin, direction, a, b, c, origin_error, direction_error);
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
                    result.mesh = placed.mesh;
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
        std::uint32_t mesh = 0;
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

} // namespace gfx::tests::renderer_tracing
