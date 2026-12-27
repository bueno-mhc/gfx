// The GPU backend's resources: its phases' timing, the compute pipelines of its passes.
module gfx.physics.gpu_xpbd;

import std;
import gfx.enums;
import gfx.handles;
import gfx.interface;
import gfx.profiler.graphics;
import gfx.physics.enums;
import gfx.physics.gpu_xpbd.shaders;
import :resources;

namespace gfx::physics::gpu_xpbd
{

// ===================================================================================================== PhaseTimer

PhaseTimer::PhaseTimer(profiler::GpuTimer& timer) noexcept
    : m_timer{&timer}
{
}

auto
PhaseTimer::enabled() const noexcept -> bool
{
    return m_timer->alignment() != profiler::GpuClockAlignment::UNAVAILABLE;
}

void
PhaseTimer::mark(ComputeRecorder& recorder,
                 StepPhase phase)
{
    if (m_phase == phase)
    {
        return;
    }
    end(recorder);
    m_token = m_timer->begin_scope(recorder, PHASE_SITES[std::to_underlying(phase)], profiler::GpuScopeTiming::ALWAYS);
    m_phase = phase;
}

void
PhaseTimer::end(ComputeRecorder& recorder)
{
    if (m_phase)
    {
        m_timer->end_scope(recorder, m_token);
        m_phase.reset();
    }
}

void
PhaseTimer::read(std::span<double, ENUMERATOR_COUNT<StepPhase>> seconds)
{
    // Each phase's timed scopes summed.
    m_scopes.clear();
    m_timer->latest(m_scopes);
    std::array<bool, ENUMERATOR_COUNT<StepPhase>> marked{};
    for (const profiler::GpuScopeRecord& scope : m_scopes)
    {
        for (std::size_t phase = 0; phase < PHASE_SITES.size(); ++phase)
        {
            if (scope.site != &PHASE_SITES[phase] || scope.status != profiler::GpuScopeStatus::TIMED)
            {
                continue;
            }
            if (!marked[phase])
            {
                seconds[phase] = 0.0;
                marked[phase] = true;
            }
            seconds[phase] += static_cast<double>(scope.end - scope.begin) * 1.0e-9;
        }
    }
}

// ===================================================================================================== GpuPipelines

GpuPipelines::GpuPipelines(Device& device)
    : m_device{&device}
    , m_library{gpu_common::current_pipeline_library(device)}
    , m_patch_bodies{make_pipeline(device, shaders::patch_bodies_comp, m_modules)}
    , m_integrate{make_pipeline(device, shaders::xpbd_integrate_comp, m_modules)}
    , m_update_velocities{make_pipeline(device, shaders::xpbd_velocity_update_comp, m_modules)}
{
}

auto
GpuPipelines::patch_bodies() const noexcept -> ComputePipelineHandle
{
    return m_patch_bodies->handle();
}

auto
GpuPipelines::integrate() const noexcept -> ComputePipelineHandle
{
    return m_integrate->handle();
}

auto
GpuPipelines::update_velocities() const noexcept -> ComputePipelineHandle
{
    return m_update_velocities->handle();
}

auto
GpuPipelines::readback_compact() -> ComputePipelineHandle
{
    if (m_readback_compact == nullptr)
    {
        m_readback_compact = make(shaders::readback_compact_comp);
    }
    return m_readback_compact->handle();
}

auto
GpuPipelines::body_feed() -> ComputePipelineHandle
{
    if (m_body_feed == nullptr)
    {
        m_body_feed = make(shaders::body_feed_comp);
    }
    return m_body_feed->handle();
}

auto
GpuPipelines::update_velocities_fused() -> ComputePipelineHandle
{
    if (m_update_velocities_fused == nullptr)
    {
        m_update_velocities_fused = make(shaders::velocity_update_fused_comp);
    }
    return m_update_velocities_fused->handle();
}

auto
GpuPipelines::make(const ShaderModuleDescription& description) -> std::shared_ptr<ComputePipeline>
{
    const PipelineLibraryScope scope{m_library};
    return make_pipeline(*m_device, description, m_modules);
}

} // namespace gfx::physics::gpu_xpbd
