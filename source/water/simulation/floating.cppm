/// @file floating.cppm
/// @brief The bodies of a WaterSimulation (internal): where they are kept, the arrays the waters' passes read them from, the pass that
///        moves them on within a step (water_carry.comp), and what the waters did to them read back.
module gfx.water:floating;

import std;
import gfx.core.handles;
import gfx.core.math;
import gfx.enums;
import gfx.interface;
import gfx.physics.enums;
import gfx.physics.gpu_common;
import gfx.physics.shapes;
import gfx.water.enums;
import gfx.water.handles;
import :simulation;
import :solver;

namespace gfx::water
{

/// The bodies of a WaterSimulation. A step: begin_step(), then for each attempt record_start(), the substeps' passes with
/// record_clear() before those after the first (several waters) and record_carry() after each, record_end(); end_step() once
/// the attempt is accepted.
class FloatingBodies : private HandleIssuer
{
public:
    /// @param name Names its GPU objects.
    FloatingBodies(Device& device,
                   std::string_view name);
    ~FloatingBodies();

    FloatingBodies(const FloatingBodies&) = delete;
    auto operator=(const FloatingBodies&) -> FloatingBodies& = delete;

    /// Adds @p description, its parts' shapes at @p shapes in the shape table.
    auto add(const WaterBodyDescription& description,
             std::vector<std::uint32_t> shapes) -> WaterBodyHandle;

    /// Whether @p handle names a body.
    [[nodiscard]] auto holds(WaterBodyHandle handle) const noexcept -> bool;

    /// What @p handle names (it names a body).
    [[nodiscard]] auto description(WaterBodyHandle handle) const noexcept -> const WaterBodyDescription&;
    [[nodiscard]] auto load(WaterBodyHandle handle) const noexcept -> WaterBodyLoad;
    void move(WaterBodyHandle handle,
              const WaterBodyMotion& motion);
    void remove(WaterBodyHandle handle);

    [[nodiscard]] auto count() const noexcept -> std::size_t;

    /// The step's bodies as the waters take them; the loads of the last one are dropped.
    void begin_step(const physics::gpu_common::GpuShapeTable& shapes);

    /// The bodies at @p slots, asleep in water that changed or went, move in the step begun: their loads say that they woke.
    void wake(std::span<const std::uint32_t> slots) noexcept;

    [[nodiscard]] auto bodies() const noexcept -> std::span<const WaterBody>;
    [[nodiscard]] auto pieces() const noexcept -> std::span<const WaterPiece>;

    /// Appends the ways of the bodies over the next @p ahead seconds, under @p gravity.
    void append_ways(float ahead,
                     float gravity,
                     std::vector<WaterTrigger>& ways) const;

    /// Where the waters' passes find them (after the first record_start()).
    [[nodiscard]] auto arrays(float gravity) const noexcept -> WaterBodyArrays;

    /// The step's start, on the GPU: the bodies as begin_step() found them, nothing done to them yet.
    void record_start(ComputeRecorder& recorder,
                      std::vector<std::unique_ptr<Buffer>>& retired);

    /// Clears what the waters did in the last substep (several waters add up theirs).
    void record_clear(ComputeRecorder& recorder) const;

    /// Moves them on by a substep of @p seconds.
    void record_carry(ComputeRecorder& recorder,
                      float seconds,
                      float gravity,
                      const physics::gpu_common::PassTimer& passes) const;

    /// Copies what end_step() reads.
    void record_end(ComputeRecorder& recorder) const;

    /// Reads where the accepted attempt left them and what the waters did to them in its @p seconds.
    void end_step(float seconds);

    /// What a water found of its bodies in the step that ended: the mass of it that moves with each.
    void add_moving_water(std::span<const WaterBodyState> states) noexcept;

private:
    struct State;
    std::unique_ptr<State> m_state;
};

} // namespace gfx::water
