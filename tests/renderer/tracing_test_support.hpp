#pragma once
// The renderer's tracer tests' support (tracing_gpu_test.cpp, allocation_test.cpp): rays traced in a frame of the renderer's graph by
// the probe shader (tests/renderer/shaders/trace_probe.glsl, a module with the software tracer and one with ray queries) and read back.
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
            results[ray] = {.nearest = hit(first), .front = word(first + 6) != 0, .shadow = hit(first + 8), .any_shadow = word(first + 14) != 0};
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

} // namespace gfx::tests::renderer_tracing
