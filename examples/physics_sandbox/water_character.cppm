/// @file water_character.cppm
/// @brief A character for the water playground and the camera behind it. The character is a dynamic capsule a little lighter
///        than water (it floats with its head out), its rotation locked, moved by forces toward the velocity asked for: it
///        walks on the ground, wades slower the deeper the water, swims when the water carries it, and jumps; the water lifts,
///        drags and carries it like any body, and it makes waves as it goes. The camera follows it from behind, turned by the
///        mouse, pulled in front of what stands between them and kept above the water around it.
export module physics_sandbox.water_character;

import std;
export import gfx.camera;
export import gfx.physics.gpu_xpbd;
export import physics_sandbox.scene;

export namespace physics_sandbox
{

/// The character's capsule: 1.8 m tall.
inline constexpr float CHARACTER_RADIUS = 0.25F;
inline constexpr float CHARACTER_HALF_HEIGHT = 0.65F; ///< Of its cylinder.
inline constexpr float CHARACTER_DENSITY = 950.0F;     ///< In kg/m³: it floats with a twentieth of it out of the water.

/// What the player asks the character for in a frame.
struct CharacterCommands
{
    gfx::Vector2 move{}; ///< x to the camera's right, y ahead; each in [-1, 1].
    bool run = false;    ///< Faster.
    bool jump = false;   ///< Pressed this frame: a jump (out of the water too).
    bool rise = false;   ///< Held: swim up.
    bool dive = false;   ///< Held: swim down.
};

/// How the character moves.
enum class CharacterMotion : std::uint8_t
{
    STANDING, ///< On the ground, still.
    WALKING,  ///< On the ground.
    WADING,   ///< On the ground in water a third of its height deep or more: slower the deeper.
    SWIMMING, ///< Carried by the water.
    FALLING,  ///< In the air.
};

/// @brief What @p motion is called.
[[nodiscard]] auto motion_name(CharacterMotion motion) noexcept -> std::string_view;

/// The character.
class WaterCharacter
{
public:
    /// @brief A character standing at @p at (its capsule's middle), in @p scene's world (outlives it).
    WaterCharacter(Scene& scene,
                   gfx::Vector3 at);

    /// @brief Between steps: the forces of the next step, from @p commands seen along the camera's @p camera_yaw, and the
    ///        water around it as @p water reports it; once a step (calls between the same two steps change nothing).
    void update(const CharacterCommands& commands,
                float camera_yaw,
                const gfx::physics::gpu_xpbd::Water& water);

    /// @brief Puts it back at @p at, still.
    void put(gfx::Vector3 at);

    [[nodiscard]] auto body() const noexcept -> gfx::physics::RigidBodyHandle
    {
        return m_body;
    }

    /// @brief Its capsule's middle and velocity after the last completed step.
    [[nodiscard]] auto position() const noexcept -> gfx::Vector3
    {
        return m_position;
    }
    [[nodiscard]] auto velocity() const noexcept -> gfx::Vector3
    {
        return m_velocity;
    }

    /// @brief The yaw it faces (radians about +y; 0: toward -z).
    [[nodiscard]] auto facing() const noexcept -> float
    {
        return m_facing;
    }

    [[nodiscard]] auto motion() const noexcept -> CharacterMotion
    {
        return m_motion;
    }

    /// @brief What the water did to it in the last step (empty: it is not in the water).
    [[nodiscard]] auto in_water() const noexcept -> const std::optional<gfx::physics::gpu_xpbd::WaterBodyState>&
    {
        return m_in_water;
    }

    /// @brief Its mass, in kg.
    [[nodiscard]] auto mass() const noexcept -> float
    {
        return m_mass;
    }

    /// @brief How far below it the ground is (from the capsule's bottom; empty: none within a meter).
    [[nodiscard]] auto ground_distance() const noexcept -> std::optional<float>
    {
        return m_ground_distance;
    }

private:
    Scene* m_scene;
    gfx::physics::RigidBodyHandle m_body{};
    gfx::Vector3 m_position{};
    gfx::Vector3 m_velocity{};
    float m_facing = 0.0F;
    float m_mass = 0.0F;
    CharacterMotion m_motion = CharacterMotion::STANDING;
    std::optional<gfx::physics::gpu_xpbd::WaterBodyState> m_in_water{};
    std::optional<float> m_ground_distance{};
    std::uint64_t m_updated_step = std::numeric_limits<std::uint64_t>::max();
};

/// The camera behind the character.
class ThirdPersonCamera
{
public:
    /// @brief Turns it by @p radians (x to the right, y up).
    void turn(gfx::Vector2 radians) noexcept;

    /// @brief Moves it closer (positive steps) or farther.
    void zoom(float steps) noexcept;

    /// @brief Looks at @p target (the character's head) from behind along its yaw and pitch, pulled in front of what
    ///        @p world has between them, above @p surface when given (the water around the character); @p seconds since the
    ///        last call smooth the target's motion.
    void update(gfx::camera::Camera& camera,
                const gfx::physics::PhysicsWorld& world,
                gfx::Vector3 target,
                std::optional<float> surface,
                float seconds);

    /// @brief Where the screen's middle points: the first thing @p world has along the camera's view within 80 m, else a
    ///        point 40 m ahead.
    [[nodiscard]] auto aim(const gfx::camera::Camera& camera,
                           const gfx::physics::PhysicsWorld& world) const noexcept -> gfx::Vector3;

    [[nodiscard]] auto yaw() const noexcept -> float
    {
        return m_yaw;
    }
    [[nodiscard]] auto pitch() const noexcept -> float
    {
        return m_pitch;
    }

    /// @brief Sets where it looks from (radians), for scripts.
    void set_angles(float yaw,
                    float pitch) noexcept;

    /// @brief Sets how far behind the character it is (at once), for scripts.
    void set_distance(float distance) noexcept;

private:
    float m_yaw = 0.0F;
    float m_pitch = -0.28F;
    float m_distance = 6.5F;
    float m_pulled = 6.5F; ///< The distance after what stands between, eased back out.
    std::optional<gfx::Vector3> m_target{};
};

/// @brief The velocity that throws from @p from to @p to at @p speed along the lower arc, or the higher one (a lob, which comes
///        down steeply); 45 degrees when it cannot reach.
[[nodiscard]] auto throwing_velocity(gfx::Vector3 from,
                                     gfx::Vector3 to,
                                     float speed,
                                     bool lob = false) noexcept -> gfx::Vector3;

} // namespace physics_sandbox
