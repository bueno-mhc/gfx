// The water playground's character and camera (water_character.cppm).
module physics_sandbox.water_character;

import std;
import gfx.core.math;
import gfx.camera;
import gfx.physics;
import gfx.physics.gpu_xpbd;
import physics_sandbox.scene;
import physics_sandbox.water_playground;

namespace physics_sandbox
{

using namespace gfx::physics;
using namespace gfx::water;
using gfx::Quaternion;
using gfx::Vector2;
using gfx::Vector3;
namespace gpu = gfx::physics::gpu_xpbd;

namespace
{

constexpr float WALK_SPEED = 3.5F;           ///< m/s.
constexpr float RUN_SPEED = 6.5F;
constexpr float SWIM_SPEED = 2.0F;
constexpr float SWIM_RUN_SPEED = 3.2F;
constexpr float RESPONSE = 8.0F;             ///< Per second: how soon it reaches the velocity asked for,
constexpr float GROUND_ACCELERATION = 18.0F; ///< with at most these accelerations (m/s²).
constexpr float WADING_ACCELERATION = 10.0F;
constexpr float SWIMMING_ACCELERATION = 5.0F;
constexpr float AIR_ACCELERATION = 3.0F;
constexpr float WADING_SHARE = 0.35F;        ///< Under water: wading from this share of it,
constexpr float WADING_SLOWDOWN = 0.6F;      ///< which takes up to this share of its speed.
constexpr float JUMP_SPEED = 5.0F;
constexpr float WATER_JUMP_SPEED = 3.0F;
constexpr float RISE_ACCELERATION = 4.0F;
constexpr float DIVE_ACCELERATION = 6.0F;
constexpr float TURN_RATE = 10.0F;           ///< Radians a second it turns toward where it goes.
constexpr float GROUND_REACH = 0.12F;        ///< Below its capsule: on the ground.
constexpr float PROBE_LENGTH = CHARACTER_HALF_HEIGHT + CHARACTER_RADIUS + 1.0F;

/// The world's rays as the character's: everything but itself, answered on the CPU (between steps, at once).
constexpr QueryOptions RAYS{.filter = {.category = ALL_LAYERS, .mask = ~CHARACTER_LAYER}, .engine = QueryEngine::ABSTRACTION};

/// The horizontal direction a yaw faces.
[[nodiscard]] auto
ahead(float yaw) noexcept -> Vector3
{
    return {-std::sin(yaw), 0.0F, -std::cos(yaw)};
}

/// @p value no longer than @p limit.
[[nodiscard]] auto
limited(Vector3 value,
        float limit) noexcept -> Vector3
{
    const float length = gfx::length(value);
    return length > limit ? value * (limit / length) : value;
}

} // namespace

auto
motion_name(CharacterMotion motion) noexcept -> std::string_view
{
    constexpr std::array<std::string_view, 5> NAMES{"standing", "walking", "wading", "swimming", "falling"};
    return NAMES[std::to_underlying(motion)];
}

WaterCharacter::WaterCharacter(Scene& scene,
                               Vector3 at)
    : m_scene{&scene}
    , m_position{at}
{
    const std::array colliders{ColliderSpecification{.shape = make_shape(CapsuleShape{.half_height = CHARACTER_HALF_HEIGHT, .radius = CHARACTER_RADIUS}),
                                                     .material = {.friction = {.static_coefficient = 0.2F, .dynamic_coefficient = 0.2F}},
                                                     .density = CHARACTER_DENSITY,
                                                     .filter = {.category = CHARACTER_LAYER}}};
    const SceneBody& body = scene.add_body({.pose = {.position = at},
                                            .angular_damping = 1.0F,
                                            .locks = MotionLock::ANGULAR_X | MotionLock::ANGULAR_Y | MotionLock::ANGULAR_Z,
                                            .allow_sleep = false},
                                           colliders, {.red = 230, .green = 120, .blue = 60});
    m_body = body.body->handle();
    // (The world computes its mass at its first step: from its capsule's volume here.)
    constexpr float PI = std::numbers::pi_v<float>;
    m_mass = CHARACTER_DENSITY * PI * CHARACTER_RADIUS * CHARACTER_RADIUS * (2.0F * CHARACTER_HALF_HEIGHT + 4.0F / 3.0F * CHARACTER_RADIUS);
}

void
WaterCharacter::put(Vector3 at)
{
    if (const SceneBody* body = m_scene->find(m_body); body != nullptr)
    {
        body->body->set_pose({.position = at});
        body->body->set_linear_velocity({});
    }
}

void
WaterCharacter::update(const CharacterCommands& commands,
                       float camera_yaw,
                       const Water& water)
{
    const SceneBody* body = m_scene->find(m_body);
    const std::uint64_t step = m_scene->world().statistics().step;
    if (body == nullptr || step == m_updated_step)
    {
        return;
    }
    m_updated_step = step;
    const RigidBodyState state = body->body->state();
    m_position = state.pose.position;
    m_velocity = state.linear_velocity;

    // Where it stands, and how deep in water.
    m_ground_distance.reset();
    const QueryResult<RayHit> below = m_scene->world().ray_cast({.origin = m_position, .direction = {0.0F, -1.0F, 0.0F}}, PROBE_LENGTH, RAYS);
    if (below)
    {
        m_ground_distance = below->distance - CHARACTER_HALF_HEIGHT - CHARACTER_RADIUS;
    }
    m_in_water.reset();
    for (const WaterBodyState& in_water : water.bodies())
    {
        if (in_water.body == m_body)
        {
            m_in_water = in_water;
        }
    }
    const float share = m_in_water ? m_in_water->submerged_share : 0.0F;
    const bool grounded = m_ground_distance && *m_ground_distance < GROUND_REACH;

    // The velocity asked for, along the camera's yaw.
    const Vector3 forward = ahead(camera_yaw);
    const Vector3 right{-forward.z, 0.0F, forward.x};
    Vector3 direction = right * commands.move.x + forward * commands.move.y;
    direction = limited(direction, 1.0F);
    const bool moving = gfx::length(direction) > 0.05F;
    float speed = commands.run ? RUN_SPEED : WALK_SPEED;
    float acceleration = GROUND_ACCELERATION;
    if (grounded && share < WADING_SHARE)
    {
        m_motion = moving ? CharacterMotion::WALKING : CharacterMotion::STANDING;
    }
    else if (grounded)
    {
        m_motion = CharacterMotion::WADING;
        speed *= 1.0F - WADING_SLOWDOWN * share;
        acceleration = WADING_ACCELERATION;
    }
    else if (share >= WADING_SHARE)
    {
        m_motion = CharacterMotion::SWIMMING;
        speed = commands.run ? SWIM_RUN_SPEED : SWIM_SPEED;
        acceleration = SWIMMING_ACCELERATION;
    }
    else
    {
        m_motion = CharacterMotion::FALLING;
        acceleration = AIR_ACCELERATION;
    }

    // Toward it, as a force (the water's lift and drag act beside it); a jump; up or down while swimming.
    const Vector3 horizontal{m_velocity.x, 0.0F, m_velocity.z};
    Vector3 force = limited((direction * speed - horizontal) * RESPONSE, acceleration) * m_mass;
    if (m_motion == CharacterMotion::SWIMMING)
    {
        force.y += (commands.rise ? RISE_ACCELERATION : 0.0F) * m_mass - (commands.dive ? DIVE_ACCELERATION : 0.0F) * m_mass;
    }
    body->body->apply_force(force);
    if (commands.jump && (grounded || m_motion == CharacterMotion::SWIMMING))
    {
        const float up = m_motion == CharacterMotion::SWIMMING || m_motion == CharacterMotion::WADING ? WATER_JUMP_SPEED : JUMP_SPEED;
        body->body->set_linear_velocity({m_velocity.x, std::max(m_velocity.y, up), m_velocity.z});
    }

    // It turns toward where it goes.
    if (moving)
    {
        const float wanted = std::atan2(-direction.x, -direction.z);
        const float difference = std::remainder(wanted - m_facing, 2.0F * std::numbers::pi_v<float>);
        m_facing += std::clamp(difference, -TURN_RATE * STEP, TURN_RATE * STEP);
    }
}

void
ThirdPersonCamera::turn(Vector2 radians) noexcept
{
    m_yaw = std::remainder(m_yaw - radians.x, 2.0F * std::numbers::pi_v<float>);
    m_pitch = std::clamp(m_pitch + radians.y, -1.35F, 0.9F);
}

void
ThirdPersonCamera::zoom(float steps) noexcept
{
    m_distance = std::clamp(m_distance * std::pow(0.88F, steps), 2.0F, 40.0F);
}

void
ThirdPersonCamera::set_angles(float yaw,
                              float pitch) noexcept
{
    m_yaw = yaw;
    m_pitch = pitch;
}

void
ThirdPersonCamera::set_distance(float distance) noexcept
{
    m_distance = std::clamp(distance, 2.0F, 40.0F);
    m_pulled = std::min(m_pulled, m_distance);
}

void
ThirdPersonCamera::update(gfx::camera::Camera& camera,
                          const PhysicsWorld& world,
                          Vector3 target,
                          std::optional<float> surface,
                          float seconds)
{
    // The target eased toward the character's head, over its right shoulder (it does not hide the screen's middle).
    const Vector3 shoulder{0.55F * std::cos(m_yaw), 0.35F, -0.55F * std::sin(m_yaw)};
    m_target = m_target ? *m_target + (target + shoulder - *m_target) * (1.0F - std::exp(-14.0F * seconds)) : target + shoulder;
    const Quaternion orientation = Quaternion::from_yaw_pitch_roll({.yaw = m_yaw, .pitch = m_pitch, .roll = 0.0F});
    const Vector3 back = gfx::rotate(orientation, {0.0F, 0.0F, 1.0F});

    // In front of what stands between (at once), back out slowly.
    float distance = m_distance;
    if (const QueryResult<RayHit> hit = world.ray_cast({.origin = *m_target, .direction = back}, m_distance, RAYS))
    {
        distance = std::max(0.6F, hit->distance - 0.3F);
    }
    m_pulled = distance < m_pulled ? distance : m_pulled + (distance - m_pulled) * (1.0F - std::exp(-3.0F * seconds));
    Vector3 position = *m_target + back * m_pulled;
    if (surface)
    {
        position.y = std::max(position.y, *surface + 0.3F);
    }
    camera.set_pose(position, orientation);
}

auto
ThirdPersonCamera::aim(const gfx::camera::Camera& camera,
                       const PhysicsWorld& world) const noexcept -> Vector3
{
    const Vector3 from = camera.position();
    const Vector3 forward = camera.forward();
    if (const QueryResult<RayHit> hit = world.ray_cast({.origin = from, .direction = forward}, 80.0F, RAYS))
    {
        return hit->point;
    }
    return from + forward * 40.0F;
}

auto
throwing_velocity(Vector3 from,
                  Vector3 to,
                  float speed,
                  bool lob) noexcept -> Vector3
{
    constexpr float GRAVITY = 9.81F;
    const float dx = to.x - from.x;
    const float dz = to.z - from.z;
    const float across = std::hypot(dx, dz);
    if (across < 0.05F)
    {
        return {0.0F, to.y > from.y ? speed : -speed, 0.0F};
    }
    const float height = to.y - from.y;
    const float squared = speed * speed;
    const float discriminant = squared * squared - GRAVITY * (GRAVITY * across * across + 2.0F * height * squared);
    const float root = lob ? -std::sqrt(std::max(discriminant, 0.0F)) : std::sqrt(std::max(discriminant, 0.0F));
    const float angle = discriminant >= 0.0F ? std::atan((squared - root) / (GRAVITY * across)) : 0.25F * std::numbers::pi_v<float>;
    return {dx / across * speed * std::cos(angle), speed * std::sin(angle), dz / across * speed * std::cos(angle)};
}

} // namespace physics_sandbox
