/// @file fluid.cppm
/// @brief Fluid: what acts on the bodies of a world inside its steps — water they float in, wind, a gas — whatever the backend.
///
/// A world calls the fluids added to it (PhysicsWorld::add_fluid()) once in each step, on the thread that steps, after the step's
/// changes were applied and before anything moves: they see every body and collider, and give the forces that act on the
/// bodies during the step, as an application's own forces would. The library's water is one (gfx.water.physics).
export module gfx.physics.interface:fluid;

import std;
import gfx.core.math;
import gfx.physics.enums;
import gfx.physics.handles;
import gfx.physics.shapes;
import :descriptions;

export namespace gfx::physics
{

/// @brief A body as a fluid finds it at a step's start.
struct FluidBody
{
    RigidBodyHandle body{};            ///< Which.
    BodyKind kind = BodyKind::STATIC;  ///< Forces act on the dynamic ones only.
    RigidBodyState state{};            ///< Where it is and how it moves (the impulses recorded for this step included).
    MassProperties mass{};             ///< In its frame (zero unless dynamic).
    float gravity_scale = 1.0F;        ///< How much of the gravity pulls it.
    MotionLock locks = MotionLock::NONE; ///< The world axes it does not move along or about.
    Vector3 force{};                   ///< What else acts on it in this step, at its center of mass, beside the gravity and the fluids:
                                       ///< the forces recorded for it, and what its contacts and joints did in both of the last
                                       ///< two steps it was in a fluid (theirs in this one are not known yet).
    Vector3 torque{};                  ///< The same about its center of mass.
};

/// @brief A collider as a fluid finds it.
struct FluidCollider
{
    ColliderHandle collider{};            ///< Which.
    RigidBodyHandle body{};               ///< Its body.
    std::shared_ptr<const Shape> shape{}; ///< Its shape.
    Transform pose{};                     ///< In its body's frame.
    LayerMask layers = LayerMask::NONE;   ///< Its category.
};

/// @brief A step of a world, as a fluid finds it. What it refers to lives until act() returns.
struct FluidStep
{
    float seconds = 0.0F;                       ///< Its duration.
    Vector3 gravity{};                          ///< The world's.
    std::span<const FluidBody> bodies{};        ///< Every body, in slot order.
    std::span<const FluidCollider> colliders{}; ///< Every collider, in slot order.
    std::uint64_t layout = 0;                   ///< Another number whenever a body or a collider was made, destroyed or changed (a
                                                ///< shape, its place on its body, its layers, a kind, a mass): while it is the same,
                                                ///< so are the colliders, and the bodies but for their states and forces.
};

/// @brief What a fluid does to a dynamic body during a step.
struct FluidLoad
{
    RigidBodyHandle body{};
    Vector3 force{};   ///< At its center of mass, held for the step.
    Vector3 torque{};  ///< About its center of mass, world axes.
    float added_mass = 0.0F; ///< The mass of the fluid that moves with it, in kg: during the step it answers every force, its contacts and
                             ///< joints too, as if it were heavier by that and its inertia larger in proportion. It weighs no more, and
                             ///< its mass properties stay what they are for the application.
    bool wake = false; ///< Wakes it if it sleeps. (Without it, what acts on a sleeping body is ignored: it goes on sleeping.)
};

/// @brief Something the bodies of a world move in.
class Fluid
{
public:
    virtual ~Fluid() = default;

    /// @brief Acts for a step: appends what it does to the bodies to @p loads (those of the same body add up). Called on the thread
    ///        that steps the world, by one thread at a time. What it throws, the step throws.
    virtual void act(const FluidStep& step,
                     std::vector<FluidLoad>& loads) = 0;

protected:
    Fluid() = default;
    Fluid(const Fluid&) = default;
    auto operator=(const Fluid&) -> Fluid& = default;
};

} // namespace gfx::physics
