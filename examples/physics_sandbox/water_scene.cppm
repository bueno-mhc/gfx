/// @file water_scene.cppm
/// @brief The water example's scene: a river that runs in from the west between its banks, round rocks, under a bridge and
///        through a fence of thin posts, over a weir and down into a lake with an island and an outlet; a meadow beside it that
///        only a flood reaches; and fifty bodies that float, drift, sink or lie on the ground — in a GPU physics world
///        (gfx.physics.gpu_xpbd), the only backend with water.
export module physics_sandbox.water_scene;

import std;
export import gfx.physics.gpu_xpbd;
export import physics_sandbox.scene;

export namespace physics_sandbox
{

/// The river's discharge, in m³/s, and the flood's.
inline constexpr float RIVER_DISCHARGE = 14.0F;
inline constexpr float FLOOD_DISCHARGE = 60.0F;
/// The lake's level (the world's y = 0).
inline constexpr float LAKE_LEVEL = 0.0F;

/// What the water is told besides its scene: the panel's and the script's.
struct WaterSettings
{
    float discharge = RIVER_DISCHARGE;                    ///< What runs in, in m³/s,
    float crest = 2.0F;                                   ///< the height of the weir's crest,
    gfx::physics::gpu_xpbd::WaterParameters river{.manning_coefficient = 0.035F}; ///< the river's bed, posts and wind,
    gfx::physics::gpu_xpbd::WaterParameters lake{.manning_coefficient = 0.03F, .ripple_reach = 4.0F}; ///< and the lake's, whose ripples fade;
    gfx::physics::gpu_xpbd::WaterCoupling coupling{};     ///< what the bodies and the water do to each other.

    bool operator==(const WaterSettings&) const = default;
};

/// The valley: its ground, its water, what stands in it and what floats. Made in a scene whose world is the GPU backend's;
/// destroyed before it.
class WaterScene
{
public:
    /// @throws gfx::BackendCapabilityError if the scene's world is not the GPU backend's, or its device lacks what water needs.
    explicit WaterScene(Scene& scene);

    WaterScene(const WaterScene&) = delete;
    auto operator=(const WaterScene&) -> WaterScene& = delete;

    /// @brief Between steps: tells the water what changed in @p settings, steers the boat, and puts bodies the river carried
    ///        out of the lake back where it runs in.
    void update(const WaterSettings& settings);

    /// @brief Between steps: gives the water its finest cells where an eye looks; they grow with the distance from there.
    void seen_from(gfx::Vector3 eye,
                   gfx::Vector3 forward);

    [[nodiscard]] auto water() noexcept -> gfx::physics::gpu_xpbd::Water&
    {
        return *m_water;
    }
    [[nodiscard]] auto water() const noexcept -> const gfx::physics::gpu_xpbd::Water&
    {
        return *m_water;
    }

    /// @brief The ground's height at a place.
    [[nodiscard]] static auto ground(float x,
                                     float z) noexcept -> float;

    /// @brief The middle of the river along x.
    [[nodiscard]] static auto river_center(float x) noexcept -> float;

    /// @brief The middle of the meadow: dry but in a flood.
    [[nodiscard]] static auto meadow() noexcept -> gfx::physics::gpu_xpbd::WaterPoint;

    /// @brief A crate let go at the river's start, a ball half as heavy as water in the lake, a stone in it.
    [[nodiscard]] auto drifter() const noexcept -> gfx::physics::RigidBodyHandle
    {
        return m_drifter;
    }
    [[nodiscard]] auto buoy() const noexcept -> gfx::physics::RigidBodyHandle
    {
        return m_buoy;
    }
    [[nodiscard]] auto stone() const noexcept -> gfx::physics::RigidBodyHandle
    {
        return m_stone;
    }

    /// @brief A boat going around the lake's far half.
    [[nodiscard]] auto boat() const noexcept -> gfx::physics::RigidBodyHandle
    {
        return m_boat;
    }

    /// @brief Bodies put back upstream so far.
    [[nodiscard]] auto returned() const noexcept -> std::uint32_t
    {
        return m_returned;
    }

private:
    void make_ground();
    void make_obstacles();
    void make_water();
    void make_bodies();
    void steer_boat();
    [[nodiscard]] auto inflow(float discharge) const -> gfx::physics::gpu_xpbd::WaterBoundaryDescription;
    [[nodiscard]] auto weir(float crest) const -> gfx::physics::gpu_xpbd::WaterBoundaryDescription;
    [[nodiscard]] auto river(const gfx::physics::gpu_xpbd::WaterParameters& parameters) const -> gfx::physics::gpu_xpbd::WaterRegionDescription;
    [[nodiscard]] auto lake(const gfx::physics::gpu_xpbd::WaterParameters& parameters) const -> gfx::physics::gpu_xpbd::WaterRegionDescription;
    [[nodiscard]] auto flooded(const gfx::physics::gpu_xpbd::WaterParameters& parameters) const -> gfx::physics::gpu_xpbd::WaterRegionDescription;

    Scene* m_scene;
    std::vector<float> m_heights{};
    std::unique_ptr<gfx::physics::gpu_xpbd::Water> m_water{};
    gfx::physics::WaterBoundaryHandle m_inflow{};
    gfx::physics::WaterBoundaryHandle m_weir{};
    gfx::physics::WaterRegionHandle m_river{};
    gfx::physics::WaterRegionHandle m_lake{};
    gfx::physics::WaterRegionHandle m_meadow{};
    WaterSettings m_settings{};
    gfx::physics::RigidBodyHandle m_drifter{};
    gfx::physics::RigidBodyHandle m_buoy{};
    gfx::physics::RigidBodyHandle m_stone{};
    gfx::physics::RigidBodyHandle m_boat{};
    std::uint64_t m_steered_step = 0; ///< The last step the boat's thrust was given for.
    std::uint32_t m_returned = 0;
};

} // namespace physics_sandbox
