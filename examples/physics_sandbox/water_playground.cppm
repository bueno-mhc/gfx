/// @file water_playground.cppm
/// @brief The water playground's scene: a pond with a deep end and a beach, a river that runs in from a spring and falls over a
///        weir into it, a reservoir held back by a gate above a spillway, a wave machine, an outlet; a row of blocks of known
///        densities roped above the deep end, a boat, things the river carries — and what the character throws. Its stress
///        layout adds hundreds of floating bodies, three more wave machines, a field of posts and a rain of thrown things, with
///        the gate opening and closing by itself — in a GPU physics world (gfx.physics.gpu_xpbd), the only backend with water.
export module physics_sandbox.water_playground;

import std;
export import gfx.physics.gpu_xpbd;
export import physics_sandbox.scene;

export namespace physics_sandbox
{

/// What the character throws, from the lightest to the heaviest.
enum class Throwable : std::uint8_t
{
    BEACH_BALL, ///< A sphere of 60 kg/m³: rides on the water.
    FOAM_BLOCK, ///< A cube of 150 kg/m³.
    CRATE,      ///< A wooden cube of 450 kg/m³: half under water.
    BARREL,     ///< A cylinder of 300 kg/m³: rolls in the current.
    LOG,        ///< A capsule of 650 kg/m³.
    ICE,        ///< A cube of 917 kg/m³: a tenth of it above the water.
    BRICK,      ///< A box of 1800 kg/m³: sinks.
    STONE,      ///< A rock of 2600 kg/m³: sinks fast.
};

/// How many kinds of throwable there are.
inline constexpr std::size_t THROWABLE_COUNT = 8;

/// What a throwable is.
struct ThrowableInformation
{
    std::string_view name{};
    float density = 0.0F; ///< In kg/m³.
    float air_drag = 0.0F; ///< Its linear damping, per second: light things slow down in the air (the world has no air).
};

/// @brief The name and density of @p throwable.
[[nodiscard]] auto throwable_information(Throwable throwable) noexcept -> ThrowableInformation;

/// The character's own layer: its rays (ground, camera, aim) skip it.
inline constexpr gfx::physics::LayerMask CHARACTER_LAYER = gfx::physics::LayerMask::LAYER_3;

/// The spring's discharge, in m³/s, and a flood's.
inline constexpr float SPRING_DISCHARGE = 6.0F;
inline constexpr float FLOOD_DISCHARGE = 24.0F;

/// The pond's level (the world's y = 0) and the reservoir's.
inline constexpr float POND_LEVEL = 0.0F;
inline constexpr float RESERVOIR_LEVEL = 3.0F;

/// Which scene.
enum class PlaygroundLayout : std::uint8_t
{
    PLAYGROUND, ///< The stations, a few bodies.
    STRESS,     ///< The stations, hundreds of bodies, four wave machines, a field of posts, a rain of things, the gate cycling.
};

/// What drives the water: the panel's, the script's.
struct PlaygroundSettings
{
    float discharge = SPRING_DISCHARGE;                                                              ///< What the spring gives, in m³/s;
    float crest = 1.05F;                                                                             ///< the weir's crest;
    gfx::physics::gpu_xpbd::WaterParameters pond{.manning_coefficient = 0.03F, .ripple_reach = 4.0F}; ///< the pond's bed and ripples,
    gfx::physics::gpu_xpbd::WaterParameters river{.manning_coefficient = 0.035F};                     ///< the river's;
    gfx::physics::gpu_xpbd::WaterCoupling coupling{};                                                ///< what bodies and water do to each other;
    bool gate_open = false;                                                                          ///< whether the reservoir's gate is up;
    bool waves = false;                                                                              ///< whether the wave machine runs,
    float wave_period = 2.2F;                                                                        ///< in seconds,
    float wave_amplitude = 0.6F;                                                                     ///< and meters of travel either way.

    bool operator==(const PlaygroundSettings&) const = default;
};

/// A block of a known density, roped to the pond's bed below it.
struct DensityBlock
{
    gfx::physics::RigidBodyHandle body{};
    float density = 0.0F; ///< In kg/m³.
    float size = 0.0F;    ///< Its edge, in meters.
};

/// How finely the playground's water is simulated around its player (WaterPlayground::seen_from()).
struct PlaygroundWater
{
    std::uint32_t refined = 0; ///< Cells halved so many times there (0: 25 cm; 1: 12.5 cm, 2: 6.25 cm),
    float focus_radius = 4.0F; ///< within so many meters.
    float radius = 12.0F;      ///< Cells of 25 cm (or finer) within so many meters of the player, twice as large each time the distance
                               ///< doubles from there. 0: 25 cm wherever something moves or the water ends, however far.
};

/// The playground: its ground, its water, its stations and what floats. Made in a scene whose world is the GPU backend's;
/// destroyed before it.
class WaterPlayground
{
public:
    /// @throws gfx::BackendCapabilityError if the scene's world is not the GPU backend's, or its device lacks what water needs.
    WaterPlayground(Scene& scene,
                    PlaygroundLayout layout,
                    const PlaygroundWater& finer = {});

    WaterPlayground(const WaterPlayground&) = delete;
    auto operator=(const WaterPlayground&) -> WaterPlayground& = delete;

    /// @brief Between steps: tells the water what changed in @p settings, moves the gate and the wave machines for the next
    ///        step, rains things on the stress layout, puts back what left the playground.
    void update(const PlaygroundSettings& settings);

    /// @brief Throws a @p throwable from @p at at @p velocity; the oldest thrown thing goes when too many are.
    auto throw_object(Throwable throwable,
                      gfx::Vector3 at,
                      gfx::Vector3 velocity) -> gfx::physics::RigidBodyHandle;

    [[nodiscard]] auto water() noexcept -> gfx::physics::gpu_xpbd::Water&
    {
        return *m_water;
    }
    [[nodiscard]] auto water() const noexcept -> const gfx::physics::gpu_xpbd::Water&
    {
        return *m_water;
    }

    /// @brief The water's cells grow with the distance to @p at from the next step on (PlaygroundWater).
    void seen_from(gfx::Vector3 at);

    [[nodiscard]] auto layout() const noexcept -> PlaygroundLayout
    {
        return m_layout;
    }

    /// @brief The ground's height at a place.
    [[nodiscard]] static auto ground(float x,
                                     float z) noexcept -> float;

    /// @brief Where the character starts (on the beach), and the yaw it faces (radians about +y; 0: toward -z, the pond).
    [[nodiscard]] static auto start() noexcept -> gfx::Vector3;

    /// @brief Places the script and the panel look at: the deep end, the beach's waterline, the spillway's foot, the
    ///        reservoir, the river above the weir.
    [[nodiscard]] static auto deep_end() noexcept -> gfx::physics::gpu_xpbd::WaterPoint;
    [[nodiscard]] static auto waterline() noexcept -> gfx::physics::gpu_xpbd::WaterPoint;
    [[nodiscard]] static auto spillway_foot() noexcept -> gfx::physics::gpu_xpbd::WaterPoint;
    [[nodiscard]] static auto reservoir() noexcept -> gfx::physics::gpu_xpbd::WaterPoint;
    [[nodiscard]] static auto river() noexcept -> gfx::physics::gpu_xpbd::WaterPoint;

    /// @brief The row of blocks of known densities.
    [[nodiscard]] auto density_blocks() const noexcept -> std::span<const DensityBlock>
    {
        return m_blocks;
    }

    /// @brief A boat in the shallows.
    [[nodiscard]] auto boat() const noexcept -> gfx::physics::RigidBodyHandle
    {
        return m_boat;
    }

    /// @brief How far the gate is up: 0 closed, 1 open.
    [[nodiscard]] auto gate_opening() const noexcept -> float
    {
        return m_gate_opening;
    }

    /// @brief Things thrown so far, and those still there.
    [[nodiscard]] auto thrown_count() const noexcept -> std::uint64_t
    {
        return m_thrown_count;
    }
    [[nodiscard]] auto thrown() const noexcept -> const std::deque<gfx::physics::RigidBodyHandle>&
    {
        return m_thrown;
    }

    /// @brief The character's body: never put back at the spring (the program puts it back where it was).
    void set_character(gfx::physics::RigidBodyHandle character) noexcept
    {
        m_character = character;
    }

    /// @brief Bodies put back at the spring so far.
    [[nodiscard]] auto returned() const noexcept -> std::uint32_t
    {
        return m_returned;
    }

private:
    struct Paddle
    {
        gfx::physics::RigidBodyHandle body{};
        gfx::Vector3 center{};
        gfx::Vector3 axis{}; ///< Along which it moves (unit).
        float phase = 0.0F;  ///< Radians.
    };

    void make_ground();
    void make_obstacles();
    void make_water();
    void make_bodies();
    void move_gate(const PlaygroundSettings& settings,
                   double seconds);
    void move_paddles(const PlaygroundSettings& settings,
                      double seconds);
    void rain(double seconds);
    [[nodiscard]] auto inflow(float discharge) const -> gfx::physics::gpu_xpbd::WaterBoundaryDescription;
    [[nodiscard]] auto weir(float crest) const -> gfx::physics::gpu_xpbd::WaterBoundaryDescription;
    [[nodiscard]] auto river_region(const gfx::physics::gpu_xpbd::WaterParameters& parameters) const -> gfx::physics::gpu_xpbd::WaterRegionDescription;
    [[nodiscard]] auto pond_region(const gfx::physics::gpu_xpbd::WaterParameters& parameters) const -> gfx::physics::gpu_xpbd::WaterRegionDescription;
    [[nodiscard]] auto reservoir_region(const gfx::physics::gpu_xpbd::WaterParameters& parameters) const -> gfx::physics::gpu_xpbd::WaterRegionDescription;

    Scene* m_scene;
    PlaygroundLayout m_layout = PlaygroundLayout::PLAYGROUND;
    PlaygroundWater m_finer{};
    std::vector<float> m_heights{};
    std::unique_ptr<gfx::physics::gpu_xpbd::Water> m_water{};
    gfx::physics::WaterBoundaryHandle m_inflow{};
    gfx::physics::WaterBoundaryHandle m_weir{};
    gfx::physics::WaterRegionHandle m_river{};
    gfx::physics::WaterRegionHandle m_pond{};
    gfx::physics::WaterRegionHandle m_reservoir{};
    PlaygroundSettings m_settings{};
    std::vector<DensityBlock> m_blocks{};
    std::vector<Paddle> m_paddles{};
    gfx::physics::RigidBodyHandle m_gate{};
    gfx::physics::RigidBodyHandle m_boat{};
    gfx::physics::RigidBodyHandle m_character{};
    float m_gate_opening = 0.0F;
    std::array<std::shared_ptr<const gfx::physics::Shape>, THROWABLE_COUNT> m_throwables{};
    std::deque<gfx::physics::RigidBodyHandle> m_thrown{};
    std::uint64_t m_thrown_count = 0;
    std::uint64_t m_moved_step = 0; ///< The last step the gate and paddles were moved for.
    std::uint32_t m_returned = 0;
    std::mt19937 m_engine{20261221};
};

} // namespace physics_sandbox
