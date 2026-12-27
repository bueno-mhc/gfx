// WaterSimulation: waters stepped on their own, and the bodies in them (floating.cpp). A step is recorded into one command buffer,
// submitted and waited for; when a water got too fast for its updates, it is recorded and run again from the same start.
module;

#include <gfx/profiler.hpp>

module gfx.water;

import gfx.profiler;
import gfx.profiler.graphics;

import std;
import gfx.core.math;
import gfx.enums;
import gfx.handles;
import gfx.interface;
import gfx.physics.enums;
import gfx.physics.gpu_common;
import gfx.physics.interface;
import gfx.physics.shapes;
import gfx.water.enums;
import gfx.water.errors;
import gfx.water.handles;
import :floating;
import :shared;
import :solver;
import :simulation;
import :water;

namespace gfx::water
{

using namespace physics::gpu_common;

namespace
{

/// A step's work on the GPU, timed in every build.
constexpr profiler::ProfileSite STEP_SITE{"Water: step", profiler::ProfilerCategory::GPU};

/// @p description, checked.
[[nodiscard]] auto
checked(const WaterSimulationDescription& description) -> const WaterSimulationDescription&
{
    if (!std::isfinite(description.gravity) || description.gravity < 0.0F || description.substeps == 0)
    {
        throw WaterError({.operation = "WaterSimulation::WaterSimulation",
                          .problem = std::format("a gravity of {} m/s², {} substeps", description.gravity, description.substeps),
                          .suggestion = "give a gravity that is finite and not negative (it pulls down), and at least a substep"});
    }
    return description;
}

/// An obstacle of a simulation.
struct Standing
{
    WaterObstacleDescription description{};
    float radius = 0.0F;                 ///< How far it reaches from its origin.
    Vector3 stepped{};                   ///< Where the last step had it.
    std::optional<Vector3> velocity{};   ///< In the next step, when the application gave it.
};

/// The queue type of @p device the steps go to.
[[nodiscard]] auto
step_queue_type(Device& device) -> QueueType
{
    for (const QueueType type : {QueueType::COMPUTE, QueueType::GRAPHICS})
    {
        if (device.queue_count(type) > 0 && has_all(device.queue(type).capabilities(), QueueCapability::COMPUTE))
        {
            return type;
        }
    }
    throw_unsupported(WaterSubsystem::SIMULATION, "WaterSimulation::WaterSimulation", "COMPUTE",
                      std::format("the device made on '{}' has no queue that computes", device.physical_device().properties().name),
                      "request a COMPUTE queue (DeviceDescription::queues), or a GRAPHICS queue that computes");
}

[[nodiscard]] auto
is_finite(const Transform& pose) noexcept -> bool
{
    const auto finite = [](std::initializer_list<float> values) { return std::ranges::all_of(values, [](float value) { return std::isfinite(value); }); };
    return finite({pose.position.x, pose.position.y, pose.position.z, pose.orientation.x, pose.orientation.y, pose.orientation.z, pose.orientation.w});
}

/// Throws the WaterError of @p operation on a pose that is not finite.
void
require_finite(std::string_view operation,
               const Transform& pose)
{
    if (!is_finite(pose))
    {
        throw WaterError({.operation = std::string{operation}, .problem = "a pose or a velocity that is not finite", .suggestion = "give finite values and a unit quaternion"});
    }
}

/// Whether @p shape is convex, or a compound whose children are.
[[nodiscard]] auto
is_made_of_convex_shapes(const physics::Shape& shape) -> bool
{
    if (const auto* compound = shape.get_if<physics::CompoundShape>())
    {
        return std::ranges::all_of(compound->children(), [](const physics::CompoundChild& child) { return is_made_of_convex_shapes(*child.shape); });
    }
    return shape.is_convex();
}

/// The place of @p shape in @p shapes, added when it is not there yet.
[[nodiscard]] auto
place_of(const std::shared_ptr<const physics::Shape>& shape,
         GpuShapeTable& shapes,
         std::unordered_map<std::shared_ptr<const physics::Shape>, std::uint32_t>& known) -> std::uint32_t
{
    const auto found = known.find(shape);
    return found != known.end() ? found->second : known.emplace(shape, shapes.add(*shape)).first->second;
}

[[nodiscard]] auto
is_finite(Vector3 vector) noexcept -> bool
{
    return std::isfinite(vector.x) && std::isfinite(vector.y) && std::isfinite(vector.z);
}

[[nodiscard]] auto
is_finite(const physics::RigidBodyState& state) noexcept -> bool
{
    return is_finite(state.pose) && is_finite(state.linear_velocity) && is_finite(state.angular_velocity);
}

/// What is wrong with @p body (empty: nothing).
[[nodiscard]] auto
problems_of(const WaterBodyDescription& body) -> std::string
{
    std::string problems;
    const auto add = [&problems](std::string_view problem) { problems += std::format("{}{}", problems.empty() ? "" : "; ", problem); };
    if (body.parts.empty())
    {
        add("no part");
    }
    for (const WaterBodyPart& part : body.parts)
    {
        if (part.shape == nullptr)
        {
            add("a part without a shape");
        }
        else if (!is_made_of_convex_shapes(*part.shape))
        {
            add("a triangle mesh or a height field");
        }
        if (!is_finite(part.pose))
        {
            add("a part's pose that is not finite");
        }
    }
    const physics::MassProperties& mass = body.mass;
    const Matrix3 inverse_inertia = inverse(mass.inertia);
    if (!std::isfinite(mass.mass) || mass.mass <= 0.0F || !is_finite(mass.center_of_mass))
    {
        add(std::format("a mass of {} kg", mass.mass));
    }
    if (determinant(mass.inertia) <= 0.0F || !std::ranges::all_of(inverse_inertia.columns, [](Vector3 column) { return is_finite(column); }))
    {
        add("an inertia that is not positive about every axis");
    }
    if (!std::isfinite(body.gravity_scale) || !is_finite(body.state))
    {
        add("a gravity scale, a pose or a velocity that is not finite");
    }
    return problems;
}

/// Throws the WaterError of @p operation on a handle that names no body.
[[noreturn]] void
throw_unknown_body(std::string_view operation)
{
    throw WaterError({.operation = std::string{operation}, .problem = "the simulation has no such body", .suggestion = "use the handle add_body() returned, until remove_body()"});
}

/// Throws the WaterError of @p operation on a handle that names no obstacle.
[[noreturn]] void
throw_unknown_obstacle(std::string_view operation)
{
    throw WaterError({.operation = std::string{operation},
                      .problem = "the simulation has no such obstacle",
                      .suggestion = "use the handle add_obstacle() returned, until remove_obstacle()"});
}

} // namespace

struct WaterSimulation::State
{
    State(Device& target,
          const WaterSimulationDescription& described)
        : description{checked(described)}
        , device{target}
        , queue_type{step_queue_type(target)}
        , queue{&target.queue(queue_type)}
        , library{GpuPipelineLibrary::of(target, described.pipeline_cache_path)}
        , pool{target.create_command_pool({.queue_type = queue_type, .debug_name = std::format("{}: steps", described.debug_name)})}
        , commands{pool->allocate(CommandBufferLevel::PRIMARY, std::format("{}: step", described.debug_name))}
        , reading_pool{target.create_command_pool({.queue_type = queue_type, .debug_name = std::format("{}: between steps", described.debug_name)})}
        , reading_commands{reading_pool->allocate(CommandBufferLevel::PRIMARY, std::format("{}: between steps", described.debug_name))}
        , timeline{target.create_timeline_semaphore({.initial_value = 0, .debug_name = std::format("{}: steps", described.debug_name)})}
        , shapes{target, std::format("{}: shapes", described.debug_name)}
        , floating{target, described.debug_name}
        , timer{target,
                {.queue = queue_type,
                 .frames_in_flight = 2,
                 .scopes_per_frame = WATER_TIMED_SCOPES,
                 .name = std::format("Water: {} {}", target.physical_device().properties().name, queue_type)}}
    {
        passes.set(&timer);
    }

    /// Submits @p recorded and waits for it.
    void run(CommandBuffer& recorded)
    {
        const std::array command_buffers{recorded.handle()};
        const std::array signals{TimelineSemaphoreSignal{.semaphore = timeline->handle(), .value = submitted + 1}};
        const std::array waits{next_step_wait.value_or(TimelineSemaphoreWait{})};
        const std::array batches{SubmitDescription{.command_buffers = command_buffers,
                                                   .timeline_waits = std::span{waits}.first(next_step_wait ? 1U : 0U),
                                                   .timeline_signals = signals}};
        next_step_wait.reset();
        {
            PROFILE_SCOPE("Water: submit");
            queue->submit(batches);
        }
        ++submitted;
        PROFILE_SCOPE("Water: wait for the GPU");
        if (timeline->wait(submitted) != WaitStatus::SIGNALED)
        {
            throw WaterError({.operation = "WaterSimulation::step", .problem = "the GPU did not complete", .suggestion = {}});
        }
    }

    /// Runs what @p record records, between steps.
    void run_between_steps(const std::function<void(ComputeRecorder&)>& record)
    {
        reading_pool->reset();
        {
            ComputeRecorder recorder{*reading_commands};
            record(recorder);
        }
        run(*reading_commands);
    }

    /// The obstacles as the waters take them: those that stand still, then those that move.
    void list_obstacles()
    {
        listed.clear();
        for (const bool kinematic : {false, true})
        {
            obstacles.visit([&](WaterObstacleHandle, const Standing& obstacle) {
                const WaterObstacleDescription& described = obstacle.description;
                if (described.kinematic == kinematic)
                {
                    append_obstacles(shapes, *described.shape, shape_indices.at(described.shape), described.pose, kinematic, described.layers, listed);
                }
            });
        }
    }

    /// The ways of those that move, over the next @p ahead seconds, in a step of @p seconds.
    void list_ways(float ahead,
                   float seconds)
    {
        ways.clear();
        obstacles.visit([&](WaterObstacleHandle, const Standing& obstacle) {
            const Vector3 position = obstacle.description.pose.position;
            if (obstacle.description.kinematic)
            {
                ways.push_back(way_of(position, obstacle.velocity.value_or((position - obstacle.stepped) / seconds), obstacle.radius, ahead));
            }
        });
    }

    /// The GPU seconds of the attempts timed since the frame began.
    [[nodiscard]] auto timed_seconds() const -> double
    {
        double seconds = 0.0;
        for (const profiler::GpuScopeRecord& scope : timer.latest())
        {
            if (scope.site == &STEP_SITE && scope.status == profiler::GpuScopeStatus::TIMED)
            {
                seconds += static_cast<double>(scope.end - scope.begin) * 1.0e-9;
            }
        }
        return seconds;
    }

    WaterSimulationDescription description;
    Device& device;
    QueueType queue_type;
    Queue* queue;
    std::shared_ptr<GpuPipelineLibrary> library;
    std::unique_ptr<CommandPool> pool;
    std::unique_ptr<CommandBuffer> commands;
    std::unique_ptr<CommandPool> reading_pool;
    std::unique_ptr<CommandBuffer> reading_commands;
    std::unique_ptr<TimelineSemaphore> timeline;
    std::uint64_t submitted = 0;                              ///< Submissions so far: the timeline's value once they completed.
    std::optional<TimelineSemaphoreWait> next_step_wait{};
    GpuShapeTable shapes;
    std::unordered_map<std::shared_ptr<const physics::Shape>, std::uint32_t> shape_indices{}; ///< In the table (kept: shapes come back).
    Described<Standing, WaterObstacleTag> obstacles{};
    FloatingBodies floating;
    std::vector<std::uint32_t> left{};                        ///< The slots of the bodies that were in waters let go.
    std::vector<WaterObstacle> listed{};                      ///< This step's,
    std::vector<WaterTrigger> ways{};                         ///< and the ways of those that move, for one water.
    std::vector<std::shared_ptr<WaterSolver>> waters{};       ///< Those whose Water lives (dropped at the step after it goes).
    std::vector<std::unique_ptr<Buffer>> retired{};           ///< Buffers replaced by larger ones while the step was recorded.
    profiler::GpuTimer timer;
    PassTimer passes{};
    double gpu_seconds = 0.0;                                 ///< Of the last step.
};

WaterSimulation::WaterSimulation(Device& device,
                                 const WaterSimulationDescription& description)
    : m_state{std::make_unique<State>(device, description)}
{
}

WaterSimulation::~WaterSimulation()
{
    // The last step's buffers stay alive until the GPU is done with them; destructors never throw.
    try
    {
        if (m_state->submitted > 0)
        {
            (void)m_state->timeline->wait(m_state->submitted);
        }
    }
    catch (...)
    {
        // A lost device: nothing waits any more.
    }
    for (const std::shared_ptr<WaterSolver>& water : m_state->waters)
    {
        water->detach();
    }
}

auto
WaterSimulation::description() const noexcept -> const WaterSimulationDescription&
{
    return m_state->description;
}

void
WaterSimulation::set_gravity(float gravity)
{
    if (!std::isfinite(gravity) || gravity < 0.0F)
    {
        throw WaterError({.operation = "WaterSimulation::set_gravity", .problem = std::format("a gravity of {} m/s²", gravity), .suggestion = "give one that is finite and not negative (it pulls down)"});
    }
    m_state->description.gravity = gravity;
}

auto
WaterSimulation::water_count() const noexcept -> std::size_t
{
    return m_state->waters.size();
}

auto
WaterSimulation::create_water(const WaterDescription& description) -> std::unique_ptr<Water>
{
    State& state = *m_state;
    PipelineLibraryScope library{state.library.get()};
    auto water = std::make_shared<WaterSolver>(state.device, description,
                                               [&state](const std::function<void(ComputeRecorder&)>& record) { state.run_between_steps(record); });
    library.end();
    state.library->save();
    water->set_timer(&state.timer);
    state.waters.push_back(water);
    return std::make_unique<Water>(std::move(water));
}

auto
WaterSimulation::add_obstacle(const WaterObstacleDescription& obstacle) -> WaterObstacleHandle
{
    constexpr std::string_view OPERATION = "WaterSimulation::add_obstacle";
    State& state = *m_state;
    if (obstacle.shape == nullptr || !is_made_of_convex_shapes(*obstacle.shape))
    {
        throw WaterError({.operation = std::string{OPERATION},
                          .problem = obstacle.shape == nullptr ? "no shape" : "a triangle mesh or a height field",
                          .suggestion = "give a convex shape or a compound of them; ground is a bed (Water::set_bathymetry())"});
    }
    require_finite(OPERATION, obstacle.pose);
    (void)place_of(obstacle.shape, state.shapes, state.shape_indices);
    return state.obstacles.add({.description = obstacle, .radius = reach_of(*obstacle.shape), .stepped = obstacle.pose.position});
}

void
WaterSimulation::move_obstacle(WaterObstacleHandle handle,
                               const Transform& pose,
                               std::optional<Vector3> velocity)
{
    constexpr std::string_view OPERATION = "WaterSimulation::move_obstacle";
    require_finite(OPERATION, pose);
    require_finite(OPERATION, {.position = velocity.value_or(Vector3{})});
    Standing* obstacle = m_state->obstacles.find(handle);
    if (obstacle == nullptr)
    {
        throw_unknown_obstacle(OPERATION);
    }
    obstacle->description.pose = pose;
    obstacle->velocity = velocity;
}

void
WaterSimulation::remove_obstacle(WaterObstacleHandle handle)
{
    if (m_state->obstacles.find(handle) == nullptr)
    {
        throw_unknown_obstacle("WaterSimulation::remove_obstacle");
    }
    m_state->obstacles.remove(handle);
}

auto
WaterSimulation::add_body(const WaterBodyDescription& body) -> WaterBodyHandle
{
    if (std::string problems = problems_of(body); !problems.empty())
    {
        throw WaterError({.operation = "WaterSimulation::add_body",
                          .problem = std::move(problems),
                          .suggestion = "give convex shapes or compounds of them, and the mass and the inertia of what they are made of (Shape::mass_properties())"});
    }
    State& state = *m_state;
    std::vector<std::uint32_t> places;
    for (const WaterBodyPart& part : body.parts)
    {
        places.push_back(place_of(part.shape, state.shapes, state.shape_indices));
    }
    PipelineLibraryScope library{state.library.get()};
    return state.floating.add(body, std::move(places));
}

void
WaterSimulation::move_body(WaterBodyHandle handle,
                           const WaterBodyMotion& motion)
{
    constexpr std::string_view OPERATION = "WaterSimulation::move_body";
    if (!m_state->floating.holds(handle))
    {
        throw_unknown_body(OPERATION);
    }
    if (!is_finite(motion.state) || !is_finite(motion.force) || !is_finite(motion.torque))
    {
        throw WaterError({.operation = std::string{OPERATION}, .problem = "a pose, a velocity or a force that is not finite", .suggestion = "give finite values and a unit quaternion"});
    }
    m_state->floating.move(handle, motion);
}

auto
WaterSimulation::body_load(WaterBodyHandle handle) const -> WaterBodyLoad
{
    if (!m_state->floating.holds(handle))
    {
        throw_unknown_body("WaterSimulation::body_load");
    }
    return m_state->floating.load(handle);
}

auto
WaterSimulation::body_state(WaterBodyHandle handle) const -> physics::RigidBodyState
{
    if (!m_state->floating.holds(handle))
    {
        throw_unknown_body("WaterSimulation::body_state");
    }
    return m_state->floating.description(handle).state;
}

void
WaterSimulation::remove_body(WaterBodyHandle handle)
{
    if (!m_state->floating.holds(handle))
    {
        throw_unknown_body("WaterSimulation::remove_body");
    }
    m_state->floating.remove(handle);
}

void
WaterSimulation::step(float seconds)
{
    PROFILE_SCOPE("Water: step");
    if (!std::isfinite(seconds) || seconds <= 0.0F)
    {
        throw WaterError({.operation = "WaterSimulation::step", .problem = std::format("a step of {} s", seconds), .suggestion = "step by a positive time"});
    }
    State& state = *m_state;
    if constexpr (profiler::PROFILER_ENABLED)
    {
        // The current profiler (if any) collects the step's GPU scopes.
        profiler::attach_to_current_profiler(state.timer);
    }
    state.left.clear();
    std::erase_if(state.waters, [&state](const std::shared_ptr<WaterSolver>& water) {
        const bool gone = water->released();
        if (gone)
        {
            state.left.append_range(water->coupled_bodies());
        }
        return gone;
    });
    state.gpu_seconds = 0.0;
    if (state.waters.empty() && state.floating.count() == 0)
    {
        return;
    }

    // What each water does in it.
    const std::uint32_t substeps = state.description.substeps;
    const float substep_seconds = seconds / static_cast<float>(substeps);
    const float gravity = state.description.gravity;
    const bool several_waters = state.waters.size() > 1;
    const bool floats = state.floating.count() > 0;
    {
        PROFILE_SCOPE("Water: plan the step");
        state.list_obstacles();
        state.floating.begin_step(state.shapes);
        state.floating.wake(state.left);
        for (const std::shared_ptr<WaterSolver>& water : state.waters)
        {
            state.list_ways(water->description().look_ahead, seconds);
            state.floating.append_ways(water->description().look_ahead, gravity, state.ways);
            water->begin_step(substep_seconds, substeps, gravity,
                              {.triggers = state.ways,
                               .obstacles = state.listed,
                               .bodies = state.floating.bodies(),
                               .pieces = state.floating.pieces(),
                               .shape_tables = state.shapes.index(),
                               .several_waters = several_waters});
        }
        for (const std::shared_ptr<WaterSolver>& water : state.waters)
        {
            state.floating.wake(water->wakes());
        }
    }

    // Its passes, run until every water's updates were short enough.
    for (bool replay = false, accepted = false; !accepted; replay = true)
    {
        state.pool->reset();
        {
            PROFILE_SCOPE("Water: record the step");
            ComputeRecorder recorder{*state.commands};
            state.timer.begin_frame(recorder);
            const profiler::GpuScopeToken token = state.timer.begin_scope(recorder, STEP_SITE, profiler::GpuScopeTiming::ALWAYS);
            state.shapes.upload(recorder, state.passes);
            if (floats)
            {
                state.floating.record_start(recorder, state.retired);
            }
            const WaterBodyArrays arrays = floats ? state.floating.arrays(gravity) : WaterBodyArrays{};
            for (const std::shared_ptr<WaterSolver>& water : state.waters)
            {
                water->record_begin(recorder, replay, arrays, state.retired);
            }
            for (std::uint32_t substep = 0; substep < substeps; ++substep)
            {
                if (floats && several_waters && substep > 0)
                {
                    state.floating.record_clear(recorder);
                }
                for (const std::shared_ptr<WaterSolver>& water : state.waters)
                {
                    water->record_substep(recorder, substep == 0);
                }
                if (floats)
                {
                    state.floating.record_carry(recorder, substep_seconds, gravity, state.passes);
                }
            }
            for (const std::shared_ptr<WaterSolver>& water : state.waters)
            {
                water->record_end(recorder, state.retired);
            }
            if (floats)
            {
                state.floating.record_end(recorder);
            }
            state.timer.end_scope(recorder, token);
        }
        state.run(*state.commands);
        state.timer.finish_frame();
        state.gpu_seconds += state.timed_seconds();

        // (Every water's figures are read: each may need more updates.)
        accepted = true;
        for (const std::shared_ptr<WaterSolver>& water : state.waters)
        {
            accepted = water->accept_step() && accepted;
        }
    }
    for (const std::shared_ptr<WaterSolver>& water : state.waters)
    {
        water->complete_step();
    }
    if (floats)
    {
        state.floating.end_step(seconds);
        for (const std::shared_ptr<WaterSolver>& water : state.waters)
        {
            state.floating.add_moving_water(water->bodies());
        }
    }
    state.obstacles.visit([](WaterObstacleHandle, Standing& obstacle) {
        obstacle.stepped = obstacle.description.pose.position;
        obstacle.velocity.reset();
    });
    state.retired.clear();
    (void)state.device.deleter().collect();
}

void
WaterSimulation::wait_before_next_step(TimelineSemaphoreHandle semaphore,
                                       std::uint64_t value) noexcept
{
    m_state->next_step_wait = TimelineSemaphoreWait{.semaphore = semaphore, .value = value};
}

auto
WaterSimulation::step_signal() const noexcept -> TimelineSemaphoreWait
{
    return {.semaphore = m_state->timeline->handle(), .value = m_state->submitted};
}

auto
WaterSimulation::gpu_seconds() const noexcept -> double
{
    return m_state->gpu_seconds;
}

} // namespace gfx::water
