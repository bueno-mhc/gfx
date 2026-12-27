/// @file enums.cppm
/// @brief Every enumeration and constant of the gfx physics and camera libraries (the camera's live here too: one
///        file for both). No other file of either library defines either; the enumeration machinery (traits,
///        verification, bitmask operators, spelling and parsing) comes from gfx.core.enums, which this module
///        re-exports.
///
/// Conventions: enumerators and constants use SCREAMING_SNAKE_CASE and full words; names that platform headers
/// define as macros are avoided (NEAR_PLANE, FAR_PLANE), which a CTest test checks.
export module gfx.physics.enums;

import std;
export import gfx.core.enums;

export namespace gfx::physics
{

// The bitmask operators and helpers of gfx, found by argument-dependent lookup for the bitmask
// enumerations of this namespace too.
using gfx::operator|;
using gfx::operator&;
using gfx::operator^;
using gfx::operator~;
using gfx::operator|=;
using gfx::operator&=;
using gfx::operator^=;
using gfx::has_all;
using gfx::has_any;
using gfx::is_empty;
using gfx::to_string;

// =================================================================================================
// Enumerations
// =================================================================================================

/// @brief A physics backend: what create_physics_world() builds a world on. Errors name it ("[gfx::physics::BOX3D] ...").
enum class PhysicsBackendKind : std::uint8_t
{
    BOX3D,        ///< Box3D (Erin Catto, MIT): rigid bodies, joints, sensors, queries; soft bodies through the abstraction.
    REFERENCE,    ///< The abstraction's own components: spatial broad phase, GJK/EPA, sequential impulses, integrators.
    NULL_BACKEND, ///< A world that throws BackendCapabilityError for everything: the template of custom backends.
    CUSTOM,       ///< The backend of GFX_PHYSICS_CUSTOM_BACKEND_TARGET (module gfx.physics.backends.custom).
    GPU_XPBD,     ///< Extended position-based dynamics on the GPU, through the graphics library's compute (option
                  ///< GFX_PHYSICS_BACKEND_GPU_XPBD; module gfx.physics.gpu_xpbd for the application's own device).
};

/// @brief How the GPU backend chooses between a pass that uses an optional GPU feature and its portable variant
///        (GpuXpbdVariants).
enum class GpuVariantChoice : std::uint8_t
{
    AUTOMATIC, ///< The variant using the feature when the device has it, the portable one otherwise.
    PORTABLE,  ///< The portable variant, whatever the device has (shared memory instead of subgroups; no 64-bit
               ///< atomics on the factory's device): what a device without the feature runs.
};

/// @brief The state of a body on the GPU backend: the bits of its flags word, which the backend's shaders receive as
///        specialization constants (its motion locks follow, MotionLock's bits shifted by GPU_XPBD_BODY_LOCK_SHIFT).
///        Bitmask.
enum class GpuBodyFlag : std::uint32_t
{
    NONE      = 0,        ///< No bit: a free slot.
    SIMULATED = 1U << 0,  ///< A live body (static unless DYNAMIC or KINEMATIC).
    DYNAMIC   = 1U << 1,  ///< Moved by gravity, forces, impulses and constraints.
    KINEMATIC = 1U << 2,  ///< Moved by its velocity only.
    AWAKE     = 1U << 3,  ///< Simulated (asleep bodies keep their pose and have no velocity).
    SLEEPS    = 1U << 4,  ///< May fall asleep (the world's sleep enabled and the body's allow_sleep).
};

/// @brief How the GPU backend projects its contact constraints (GpuXpbdDescription::solver_mode).
enum class GpuSolverMode : std::uint8_t
{
    GRAPH_COLORING, ///< Gauss-Seidel by colors (Jones-Plassmann every step); constraints left without a color solved
                    ///< Jacobi-style after the colors.
    JACOBI,         ///< Every constraint from the same positions, each body's corrections averaged in a fixed order.
};

/// @brief A part of a joint as the GPU backend solves it: each joint becomes a list of parts (an XPBD constraint each,
///        measured in the joint's two frames), whose kinds the backend's shaders receive as specialization constants.
enum class GpuJointPartKind : std::uint8_t
{
    ANCHORS,       ///< The anchors' separation along each axis of the first frame within bounds (0 for a locked axis).
    DISTANCE,      ///< The anchors' distance within bounds.
    ALIGNED_AXIS,  ///< An axis of the two frames kept aligned (a hinge's).
    ORIENTATION,   ///< The two frames' orientations kept equal.
    ANGLE,         ///< The second frame's angle about an axis of the first within bounds (limits, locks, springs).
    SWING,         ///< The angle between the two frames' z axes at most a limit (a cone).
    LINEAR_MOTOR,  ///< The anchors' relative speed along an axis of the first frame driven, with at most a force.
    ANGULAR_MOTOR, ///< The relative angular speed about an axis of the first frame driven, with at most a torque.
    PIN,           ///< The anchors together with an XPBD compliance (a soft body's particle held to a body or the world).
};

/// @brief The state of a joint on the GPU backend: the bits of its flags word and of its step's result, which the
///        backend's shaders receive as specialization constants. Bitmask.
enum class GpuJointFlag : std::uint32_t
{
    NONE   = 0,       ///< No bit: a free slot, a disabled or broken joint.
    ACTIVE = 1U << 0, ///< Solved whenever it moves a body.
    SOLVED = 1U << 1, ///< A result: solved in the step (its force and torque are the step's).
    BROKEN = 1U << 2, ///< A result: its force or torque passed its threshold in the step.
};

/// @brief The nodes a BVH of the GPU backend is traversed by (GpuBvhDescription::layout).
enum class GpuBvhLayout : std::uint8_t
{
    BINARY,    ///< Karras's binary radix tree, as built.
    FOUR_WIDE, ///< The binary tree collapsed into nodes of four children (the largest children opened first).
};

/// @brief What a BVH of the GPU backend reports in its header (GpuBvhHeader::flags). Bitmask.
enum class GpuBvhFlag : std::uint32_t
{
    NONE           = 0,       ///< Nothing to report.
    STACK_OVERFLOW = 1U << 0, ///< A traversal (or the four-wide pass's walk to the root) went deeper than
                              ///< GPU_XPBD_BVH_STACK_SIZE: its results are incomplete.
};

/// @brief The GPU backend's optimizations (GpuXpbdDescription::optimizations; docs/profiler-performance-design.md §A10):
///        each changes where or when work happens, not what a step computes. NONE runs the backend as it was before them
///        (the baseline the benchmarks compare with). Bitmask.
enum class GpuOptimization : std::uint32_t
{
    NONE                = 0,       ///< The baseline.
    INCREMENTAL_LAYOUTS = 1U << 0, ///< Colliders, joints and soft bodies laid out again only when an edit or a step changed
                                   ///< what their layout holds (else last step's is kept, as it is on the GPU).
    SHARED_PIPELINES    = 1U << 1, ///< The compute pipelines made once per device and shared by its worlds, through a
                                   ///< pipeline cache read from and written to GpuXpbdDescription::pipeline_cache_path.
    CHUNKED_GATHER      = 1U << 2, ///< The Jacobi gathers read lists of the overflow set's entries made once per step, a
                                   ///< heavy node's in chunks of GPU_XPBD_GATHER_CHUNK summed in parallel (after a step
                                   ///< that had an overflow set): the same bits for nodes of at most one chunk.
    NODE_MAXIMA_COLORING = 1U << 3, ///< The coloring's rounds compare each uncolored constraint with its bodies' maxima
                                   ///< (atomic maxima of the uncolored constraints' priorities, then indices, and the
                                   ///< colors taken, per body) instead of scanning its bodies' constraints: the same colors,
                                   ///< in passes no body's constraint count lengthens.
    RECORDED_PASSES_BY_USE = 1U << 4, ///< The solver's passes recorded for what the previous step used: the colors
                                   ///< of each kind of constraint (joints, contacts) and two more, instead of the colors
                                   ///< either used and two more, at least GPU_XPBD_INITIAL_COLORS; the overflow set's
                                   ///< passes and gathers only after a step that had one; the coloring's rounds those the
                                   ///< previous step decided constraints in and two more, not GPU_XPBD_COLORING_ROUNDS; the
                                   ///< islands' rounds those the previous step changed labels in and two more. The
                                   ///< overflow set's passes and the most rounds stay recorded for GPU_XPBD_PASS_HOLD_STEPS
                                   ///< steps after the last step that needed them. Fewer empty dispatches and barriers; a
                                   ///< step that needs more replays, as before (the same bits).
    REACH_BOXES         = 1U << 5, ///< The broad phase's trees bound each collider by its box grown by its own reach in the
                                   ///< step (its speed, its turn, gravity's pull) and half the world's speculative distance,
                                   ///< not by the step's speculative distance (the farthest any body gets): the pairs the
                                   ///< filter keeps are the same, the trees stop finding the others (one fast body no longer
                                   ///< makes every box overlap its neighbors'). The trees' leaves are placed as before; the
                                   ///< order the pairs are found in may differ (other bits, the same pairs).
    COMPACT_READBACK    = 1U << 6, ///< A step reads back only the bodies whose state may have changed (awake or kinematic,
                                   ///< woken, fallen asleep, patched), compacted on the GPU, and only the contact reports
                                   ///< the step wrote (the last step's count and a margin, the rest copied after when more
                                   ///< were written): a world whose bodies sleep reads back almost nothing. The same bits.
    RESTING_STEPS       = 1U << 7, ///< A step of a world at rest — nothing moved in the last step (every dynamic body
                                   ///< asleep, no kinematic body awake), no edit since, no particle, no trigger — runs
                                   ///< nothing on the GPU: it would change nothing (every pair carried over, no event).
                                   ///< When a body wakes, its contacts warm-start from the last step that ran (other
                                   ///< bits than running every step on the GPU; the same for the same steps).
    BVH_REFIT           = 1U << 8, ///< The moving colliders' tree keeps its hierarchy from step to step and only its boxes
                                   ///< are computed again (a refit), while the moving colliders are the same ones: built
                                   ///< again every GPU_XPBD_REFIT_STEPS steps (its boxes grow looser as bodies move apart).
                                   ///< The pairs are the same; the order they are found in differs (other bits).
    KERNEL_FUSION       = 1U << 9, ///< Passes that do not depend on each other run as one dispatch: a substep's velocity
                                   ///< update of the bodies and of the particles (worlds with soft bodies). The same bits.
    PARTIAL_SUBMISSIONS = 1U << 10, ///< The step's commands are submitted in parts as they are recorded (the detection,
                                    ///< then the substeps, each part once it holds GPU_XPBD_PART_DISPATCHES dispatches):
                                    ///< the GPU runs a part while the next is recorded, instead of waiting for the whole
                                    ///< step's recording. The same commands, the same bits.
    REACHABLE_CONTACTS  = 1U << 11, ///< A contact none of whose points can meet within the step — each point's gap wider
                                    ///< than the two points' speeds and gravity's pull close in the step, and not within
                                    ///< LINEAR_SLOP — is no constraint (as an empty manifold). The narrow phase keeps points
                                    ///< within the step's speculative distance, the farthest any body gets, so one fast body
                                    ///< made every nearby pair a constraint: the pair filter's reach test, on the points'
                                    ///< own gaps. Fewer constraints, colors and overflow constraints (other bits).
    RELATIVE_SPEED_COLORING = 1U << 12, ///< Only the contacts that can meet at their points' relative speed (each point's gap
                                        ///< closed by the relative velocity of its two points and gravity's pull within the
                                        ///< step, or within LINEAR_SLOP) are colored; the others (which could meet only if a
                                        ///< body were stopped by something else) are solved in the overflow set (Jacobi). Links
                                        ///< of chains swinging side by side and bodies falling together no longer add colors:
                                        ///< fewer passes a solver iteration (other bits).
    OVERFLOW_NEW_COLORS = 1U << 13, ///< With RECORDED_PASSES_BY_USE, in a step that records the overflow set's passes (the
                                    ///< previous step had an overflow set): the colors recorded are exactly those of each
                                    ///< kind the previous step used (not two more), and a constraint the coloring gives a
                                    ///< color beyond them joins the overflow set (Jacobi) instead of the step replaying.
                                    ///< Other steps as without it. Two passes fewer a solver iteration where chains of
                                    ///< joints or piles keep an overflow set (other bits in the steps whose colors grow).
    PUSHED_CONTACT_CACHE = 1U << 14, ///< The contact cache matches a manifold's points only with the previous step's
                                     ///< manifolds whose contact pushed (CONTACT_PUSHED, listed at the end of each step):
                                     ///< the only ones whose friction anchors static friction held. The next step sorts
                                     ///< that list (a handful in swinging chains, one pass) instead of every speculative
                                     ///< manifold (two radix sorts). A contact that never pushed no longer passes on the
                                     ///< anchors it was first found with (other bits).
    SWEPT_PAIRS = 1U << 15, ///< The narrow phase searches a pair's triangles and compound children, and keeps its speculative
                            ///< points, within the pair's own motion: the box of one side swept by the two bodies' relative
                            ///< displacement over the step, grown by their turns at their radii, gravity's pull and the
                            ///< world's speculative distance — not grown in every direction by the farthest any body of the
                            ///< world gets in the step. Without it, one fast body (a ball, a kinematic part following an
                            ///< animation that snaps) made every pair against a mesh test hundreds of triangles a step, each
                            ///< merged by one invocation (other bits).
    HIT_CHECKED_CONTACTS = 1U << 16, ///< With SWEPT_PAIRS: a pair's points beyond the world's speculative distance (kept for
                                     ///< its motion alone) stay only when conservative advancement along the pieces'
                                     ///< displacement over the step (their turns and gravity's pull bounded) brings them
                                     ///< within that distance before the step ends (GPU_XPBD_ADVANCEMENT_STEPS steps at most,
                                     ///< then kept). A contact's normal is fixed for the step: a fast body passing a corner or
                                     ///< a sphere a few centimeters aside had a contact along the line between their closest
                                     ///< points, and the solver threw it aside (a ball at 20 m/s, 3–12 cm from a post or a
                                     ///< sphere, metres off its line). Hits keep the start's points. Fewer constraints (other
                                     ///< bits).
};

/// @brief A part of the physics library that is not a backend: errors of the abstraction's own components name it
///        ("[gfx::physics::SPATIAL] Bvh::remove: ...").
enum class PhysicsSubsystem : std::uint8_t
{
    GEOMETRY,     ///< Primitives, shapes, convex hulls.
    SPATIAL,      ///< Spatial structures and broad phases.
    NARROW_PHASE, ///< GJK, EPA, manifolds, analytic tests.
    DYNAMICS,     ///< Solvers, constraints, integrators.
    SOFT_BODIES,  ///< Particles, XPBD, cloth, ropes, volumes.
    WORLD,        ///< Worlds, their objects, stepping, queries, events.
};

/// @brief A capability a physics backend may lack: the capability a BackendCapabilityError names.
enum class PhysicsCapability : std::uint8_t
{
    SOFT_BODIES,                   ///< Particle-based soft bodies (cloth, ropes).
    VOLUMETRIC_SOFT_BODIES,        ///< Tetrahedral soft bodies.
    SIX_DEGREES_OF_FREEDOM_JOINTS, ///< Generic joints with each of the six axes free, limited or locked.
    DYNAMIC_TRIANGLE_MESHES,       ///< Triangle meshes on kinematic or dynamic bodies.
    DYNAMIC_HEIGHT_FIELDS,         ///< Height fields on kinematic or dynamic bodies.
    DYNAMIC_COMPOUNDS,             ///< Baked compound shapes on kinematic or dynamic bodies.
    CYLINDER_SHAPES,               ///< Exact cylinders (not hull approximations).
    CONE_SHAPES,                   ///< Exact cones (not hull approximations).
    SEPARATE_STATIC_FRICTION,      ///< A static friction coefficient different from the dynamic one.
    CUSTOM_BROAD_PHASE,            ///< Replacing the world's broad phase.
    CUSTOM_NARROW_PHASE,           ///< Replacing the world's narrow phase or adding collision algorithms.
    CUSTOM_SOLVER,                 ///< Replacing the world's constraint solver.
    CUSTOM_INTEGRATOR,             ///< Replacing the world's integration of rigid bodies.
    CONTINUOUS_COLLISION,          ///< Continuous collision detection for fast bodies.
    LARGE_WORLDS,                  ///< Positions in double precision.
    WORLD_OBJECTS,                 ///< Anything a world does: worlds of the null backend have none.
    ROUNDED_HULLS,                 ///< Boxes and hulls rounded by a radius.
    LARGE_HULLS,                   ///< Hulls of more vertices than the backend holds (Box3D: 128; cylinders and cones of more than 64 sides).
    POSED_HEIGHT_FIELDS,           ///< Height fields at a pose other than their body's frame.
    WIDE_JOINT_LIMITS,             ///< Hinge and twist limits beyond the backend's range (Box3D: ±0.99π).
    USER_CONSTRAINTS,              ///< Constraints the application defines (UserConstraint).
    WATER,                         ///< Rivers and lakes (gpu_xpbd::create_water()).
};

/// @brief How a rigid body moves.
enum class BodyKind : std::uint8_t
{
    STATIC,    ///< Never moves; infinite mass.
    KINEMATIC, ///< Moves by its velocity only (set by the application); pushes dynamic bodies, never pushed.
    DYNAMIC,   ///< Moved by forces, impulses, contacts and joints.
};

/// @brief The geometry of a shape.
enum class ShapeKind : std::uint8_t
{
    SPHERE,        ///< A center and a radius.
    CAPSULE,       ///< A segment and a radius (rounded ends).
    CYLINDER,      ///< An axis, a half height and a radius.
    CONE,          ///< An axis, a height and a base radius.
    BOX,           ///< Half extents about a center.
    CONVEX_HULL,   ///< The convex hull of points.
    TRIANGLE_MESH, ///< Triangles, with a bounding volume hierarchy.
    HEIGHT_FIELD,  ///< A grid of heights.
    COMPOUND,      ///< Child shapes with their own poses.
};

/// @brief A joint between two bodies (or a body and the world).
enum class JointKind : std::uint8_t
{
    DISTANCE,               ///< Keeps two points at a distance (DistanceMode: rod, spring, rope, stub).
    HINGE,                  ///< One rotational degree of freedom about an axis.
    BALL_AND_SOCKET,        ///< Three rotational degrees of freedom about a point.
    SLIDER,                 ///< One translational degree of freedom along an axis (prismatic).
    FIXED,                  ///< No degree of freedom (weld).
    CONE_TWIST,             ///< A ball and socket with a swing cone and a twist range.
    SIX_DEGREES_OF_FREEDOM, ///< Each of the three translations and rotations free, limited or locked.
};

/// @brief How a distance joint holds its distance.
enum class DistanceMode : std::uint8_t
{
    ROD,    ///< Exactly (rigid).
    SPRING, ///< Softly: a stiffness and a damping.
    ROPE,   ///< At most (slack when shorter).
    STUB,   ///< At zero: the two points held together (a zero-length rod).
};

/// @brief What a constraint the solver orders comes from.
enum class ConstraintKind : std::uint8_t
{
    CONTACT,    ///< A contact point of a manifold.
    JOINT,      ///< A joint.
    ATTACHMENT, ///< A soft-body particle pinned to the world or a rigid body.
    USER,       ///< A constraint of the application (reference backend).
};

/// @brief What a row of a joint or of a user constraint keeps (ConstraintRow).
enum class ConstraintRowKind : std::uint8_t
{
    EQUALITY,   ///< Its error at 0 (a point held, an axis aligned).
    INEQUALITY, ///< Its error at least 0 (a limit; approaching it is allowed until it is reached).
    MOTOR,      ///< Its velocity at a target speed, with at most a force (no position).
    SPRING,     ///< Its error pulled toward 0 softly, at a frequency with a damping ratio.
};

/// @brief How constraints are solved.
enum class SolverKind : std::uint8_t
{
    SEQUENTIAL_IMPULSE, ///< Sequential impulses with warm starting and position correction (the reference).
    SOFT_STEP,          ///< Box3D's sub-stepped soft-constraint solver.
    XPBD,               ///< Extended position-based dynamics (soft bodies).
};

/// @brief How states advance in time.
enum class IntegratorKind : std::uint8_t
{
    SEMI_IMPLICIT_EULER, ///< Velocity first, then position from the new velocity (symplectic Euler).
    VERLET,              ///< Position Verlet: from the current and the previous positions.
    RUNGE_KUTTA_4,       ///< Classical fourth-order Runge-Kutta (four force evaluations per step).
    XPBD,                ///< Prediction and velocity update around constraint projection.
};

/// @brief A spatial acceleration structure.
enum class SpatialStructureKind : std::uint8_t
{
    BVH,             ///< Dynamic bounding volume hierarchy (an AABB tree).
    OCTREE,          ///< Loose octree.
    QUADTREE,        ///< Loose quadtree over two axes.
    BSP,             ///< Binary space partitioning by planes.
    UNIFORM_GRID,    ///< Hashed grid of uniform cells.
    SWEEP_AND_PRUNE, ///< Sorted interval endpoints along axes.
};

/// @brief What finds candidate pairs.
enum class BroadPhaseKind : std::uint8_t
{
    BVH,             ///< A spatial broad phase on a BVH.
    OCTREE,          ///< A spatial broad phase on an octree.
    QUADTREE,        ///< A spatial broad phase on a quadtree.
    BSP,             ///< A spatial broad phase on a BSP tree.
    UNIFORM_GRID,    ///< A spatial broad phase on a uniform grid.
    SWEEP_AND_PRUNE, ///< A spatial broad phase on sweep and prune.
    BRUTE_FORCE,     ///< Every pair (tests and tiny scenes).
    BACKEND,         ///< The backend's own (Box3D: its dynamic tree).
};

/// @brief What computes contacts of candidate pairs.
enum class NarrowPhaseKind : std::uint8_t
{
    GJK_EPA, ///< The abstraction's: GJK, EPA, clipping, analytic fast paths.
    BACKEND, ///< The backend's own.
};

/// @brief How a body's motion is checked for collisions.
enum class MotionQuality : std::uint8_t
{
    DISCRETE,   ///< At the end of each step.
    CONTINUOUS, ///< Along the path of the step (no tunneling through thin geometry).
};

/// @brief What a trigger event reports.
enum class TriggerEventKind : std::uint8_t
{
    ENTER, ///< A collider began to overlap the trigger.
    STAY,  ///< A collider still overlaps the trigger (reported every step).
    EXIT,  ///< A collider stopped overlapping the trigger (or was destroyed).
};

/// @brief Why a query has no result.
enum class QueryFailureKind : std::uint8_t
{
    NO_HIT,            ///< Nothing was hit or found.
    INVALID_HANDLE,    ///< A handle names no live object.
    STEP_IN_PROGRESS,  ///< The world is stepping: the query returns at once; ask again after wait_step().
    UNSUPPORTED,       ///< The backend cannot answer it (QueryFailure::capability names what it lacks).
    CAPACITY_EXCEEDED, ///< More results than the output holds.
};

/// @brief Where a volume is with respect to a frustum.
enum class FrustumIntersection : std::uint8_t
{
    OUTSIDE,      ///< Entirely outside (culled).
    INTERSECTING, ///< Partly inside (or not provably outside).
    INSIDE,       ///< Entirely inside.
};

/// @brief The planes of a frustum, in the order of Frustum::planes.
enum class FrustumPlane : std::uint8_t
{
    LEFT,       ///< Left.
    RIGHT,      ///< Right.
    BOTTOM,     ///< Bottom.
    TOP,        ///< Top.
    NEAR_PLANE, ///< Near (NEAR is a Windows macro).
    FAR_PLANE,  ///< Far (FAR is a Windows macro).
};

/// @brief Where a volume is with respect to a plane.
enum class PlaneSide : std::uint8_t
{
    FRONT,        ///< Entirely on the side the normal points to.
    BACK,         ///< Entirely on the other side.
    INTERSECTING, ///< On both sides.
};

/// @brief The clip-space depth range of a projection matrix.
enum class DepthRange : std::uint8_t
{
    ZERO_TO_ONE,         ///< Vulkan, Direct3D, Metal, WebGPU.
    NEGATIVE_ONE_TO_ONE, ///< OpenGL.
};

/// @brief What GJK found about two convex cores.
enum class GjkStatus : std::uint8_t
{
    SEPARATED,   ///< The cores are apart: GjkResult::distance and the closest points hold.
    OVERLAPPING, ///< The cores touch or overlap: EPA gives the penetration.
};

/// @brief How EPA ended.
enum class EpaStatus : std::uint8_t
{
    CONVERGED,        ///< The penetration depth is within the tolerance.
    ITERATION_LIMIT,  ///< The iterations ran out: the best face found so far.
    CAPACITY_REACHED, ///< The polytope filled its fixed storage: the best face found so far.
    DEGENERATE,       ///< The cores only touch, or the polytope collapsed: depth 0 along the best normal known.
};

/// @brief What computed a contact manifold.
enum class ContactAlgorithm : std::uint8_t
{
    SPHERE_SPHERE,     ///< Two spheres (analytic).
    SPHERE_CAPSULE,    ///< A sphere and a capsule (analytic).
    CAPSULE_CAPSULE,   ///< Two capsules (analytic: closest points of their segments).
    SPHERE_BOX,        ///< A sphere and a box (analytic).
    BOX_BOX,           ///< Two boxes (separating axis test, face clipping).
    TRIANGLE_TRIANGLE, ///< Two triangles of meshes or height fields (separating axis test).
    GJK,               ///< Any two convex shapes apart or touching: GJK distance, face clipping.
    EPA,               ///< Any two convex shapes whose cores overlap: GJK then EPA, face clipping.
};

/// @brief An axis of a joint's relative motion (the joint's frame): its translations, then its rotations.
enum class JointAxis : std::uint8_t
{
    LINEAR_X,  ///< Translation along x.
    LINEAR_Y,  ///< Translation along y.
    LINEAR_Z,  ///< Translation along z.
    ANGULAR_X, ///< Rotation about x (twist, for cone-twist joints).
    ANGULAR_Y, ///< Rotation about y.
    ANGULAR_Z, ///< Rotation about z.
};

/// @brief How a joint lets an axis move.
enum class AxisMotion : std::uint8_t
{
    FREE,    ///< Freely.
    LIMITED, ///< Between limits.
    LOCKED,  ///< Not at all.
};

/// @brief Who answers a world query.
enum class QueryEngine : std::uint8_t
{
    BACKEND,     ///< The backend's own queries (Box3D's).
    ABSTRACTION, ///< The abstraction's: its spatial structure and narrow phase (GJK).
};

/// @brief What a contact event reports.
enum class ContactEventKind : std::uint8_t
{
    BEGIN, ///< Two colliders started touching.
    END,   ///< They stopped touching (or one was destroyed).
    HIT,   ///< They hit each other faster than the world's hit threshold.
};

/// @brief What a joint event reports.
enum class JointEventKind : std::uint8_t
{
    BROKEN, ///< Its force or torque passed its threshold: the joint is disabled (its object stays valid).
};

/// @brief What a sleep event reports.
enum class SleepEventKind : std::uint8_t
{
    FELL_ASLEEP, ///< The body (with its island) stopped moving and sleeps.
    WOKE_UP,     ///< The body moves again.
};

/// @brief A phase of a world step (StepStatistics times each).
enum class StepPhase : std::uint8_t
{
    EDITS,        ///< Applying the edits recorded since the last step.
    BROAD_PHASE,  ///< Finding candidate pairs.
    NARROW_PHASE, ///< Computing contacts.
    SOLVER,       ///< Solving constraints and integrating rigid bodies.
    SOFT_BODIES,  ///< Simulating soft bodies.
    EVENTS,       ///< Gathering events and the state getters show.
    WATER,        ///< Simulating water (gpu_xpbd::Water; 0 on the other backends).
};

/// @brief What moves the water of a region (gpu_xpbd::WaterRegionDescription).
enum class WaterRegionMode : std::uint8_t
{
    LAKE,  ///< Gravity, the bed's friction and the wind.
    RIVER, ///< Pulled too toward a velocity: its flow map's, else the one its slope gives it.
};

/// @brief What a boundary of a water does along its segment (gpu_xpbd::WaterBoundaryDescription).
enum class WaterBoundaryKind : std::uint8_t
{
    INFLOW_DISCHARGE, ///< Gives a discharge (an inlet on the domain's edge, a spring inside it).
    INFLOW_LEVEL,     ///< Water outside at a level, running in at a velocity; inside the domain: the water held at the level.
    OUTFLOW_LEVEL,    ///< Water outside at a level; inside the domain: a drain of what is above the level.
    OUTFLOW_FREE,     ///< What reaches it leaves (a fall at the domain's edge, a hole inside it).
    WEIR,             ///< A wall the water passes over, by the discharge of a weir.
};

/// @brief How the GPU backend's water (gpu_xpbd::Water) computes what passes between two cells.
enum class WaterFlux : std::uint8_t
{
    HLL,     ///< Harten, Lax and van Leer's two waves with Einfeldt's speeds.
    RUSANOV, ///< One wave of the fastest speed both ways: more diffusive (comparisons, debugging).
};

/// @brief What a water of the GPU backend shows of itself (gpu_xpbd::Water::set_debug_view()): heatmaps over its surface (one at a
///        time: the first in this order), lines, figures. None changes the simulation.
enum class WaterDebugView : std::uint64_t
{
    NONE = 0, ///< No bit.
    QUADTREE = 1ULL << 0, ///< Lines: the edges of the tiles, a color per level (dry tiles: darker).
    LOD_LEVELS = 1ULL << 1, ///< Heatmap: the tiles' levels.
    LOD_SEAMS = 1ULL << 2, ///< Lines: the edges of tiles beside coarser ones.
    LOD_REFINEMENT_TRIGGERS = 1ULL << 3, ///< Lines: what asks for finer tiles: moving bodies' ways, obstacles, the tiles at the water's edge.
    TILE_ACTIVITY = 1ULL << 4, ///< Lines: the tiles that came (green) and went (red) in the last moments, those that are still (gray).
    OBSTACLE_FLAGS = 1ULL << 5, ///< Heatmap: what the cells are (WaterCellClass).
    POROSITY = 1ULL << 6, ///< Heatmap: the share of the cells open to water.
    FORM_DRAG = 1ULL << 7, ///< Heatmap: the speed posts take from the water, in m/s per second.
    VERTICAL_OVERLAP = 1ULL << 8, ///< Lines: obstacles and moving bodies above the surface (gray), through it (orange), under it (blue).
    FLOOD_ENVELOPE = 1ULL << 9, ///< Lines: the ground water may rise to, whose tiles stay while dry.
    HEIGHT = 1ULL << 10, ///< Heatmap: the water's depth.
    SURFACE = 1ULL << 11, ///< Heatmap: the surface's height.
    VELOCITY = 1ULL << 12, ///< Lines (made on the GPU): the water's velocity, an arrow per 4 x 4 cells.
    FROUDE = 1ULL << 13, ///< Heatmap: the water's speed over that of its waves (above 1 it shoots).
    WET_DRY = 1ULL << 14, ///< Heatmap: wet cells (1), films (one half), dry ones (0).
    BOUNDARY_CONDITIONS = 1ULL << 15, ///< Lines: the boundaries (inflow green, outflow red, weir yellow) and their sponges.
    CFL = 1ULL << 16, ///< Heatmap: the share of a cell water and waves cross in an update.
    BUOYANCY_FORCES = 1ULL << 17, ///< Lines: what lifts each body (green), drags it (red), both together (white).
    SUBMERGED_VOLUME = 1ULL << 18, ///< Lines: balls of each body's volume and of its volume under the surface.
    BODY_SOURCES = 1ULL << 19, ///< Heatmap: the height bodies take up in the cells' water.
    ADDED_MASS = 1ULL << 20, ///< Lines: a ball of the water moving with each body.
    MASS_CONSERVATION = 1ULL << 21, ///< Figures: the water's volume and what each step changes of it (WaterStatistics).
    LEVEL_SEAM_FLUX = 1ULL << 22, ///< Lines (made on the GPU): what passes the seams between levels, red where their sides differ.
    WELL_BALANCED_RESIDUAL = 1ULL << 23, ///< Heatmap: how fast the depth of water at rest changes: 0, or the solver is at fault.
    NAN_OVERLAY = 1ULL << 24, ///< Heatmap: the cells whose state is not a number.
    RIPPLES = 1ULL << 25, ///< Heatmap: how fast the surface rises or falls (the waves; 0 over water that only flows). Lines: a box around each body in the water, the brighter the faster it moves through it, and an arrow along that motion.
};

/// @brief What a cell of water is (WaterDebugView::OBSTACLE_FLAGS).
enum class WaterCellClass : std::uint8_t
{
    DRY, ///< Ground above the water.
    WET, ///< Water over the bed.
    SUBMERGED, ///< Water over an obstacle.
    PIERCED, ///< An obstacle that stands out of the water.
    NARROWED, ///< Posts, a gate or an underside leave a part of it open.
};

/// @brief A constraint between soft-body particles.
enum class SoftBodyConstraintKind : std::uint8_t
{
    STRETCH,  ///< Keeps two particles at their rest distance (cloth's structural edges, a rope's segments).
    SHEAR,    ///< A distance across a cloth's cells.
    BENDING,  ///< A distance across neighboring segments or cells (a rope's every other particle, a cloth's).
    VOLUME,   ///< Keeps a tetrahedron's volume (four particles).
    DIHEDRAL, ///< Keeps the angle between two triangles sharing an edge (four particles: the edge's, then the two others).
    TETHER,   ///< Keeps a particle within its rest distance of another (a long-range attachment to a pinned particle).
};

/// @brief A plane of two coordinate axes (a quadtree's).
enum class AxisPlane : std::uint8_t
{
    XY, ///< X and Y (Z ignored).
    XZ, ///< X and Z (Y ignored): flat worlds with +Y up.
    YZ, ///< Y and Z (X ignored).
};

/// @brief The axes along or about which a rigid body may not move (world axes).
enum class MotionLock : std::uint8_t
{
    NONE = 0, ///< No bit.
    LINEAR_X  = 1U << 0, ///< No translation along x.
    LINEAR_Y  = 1U << 1, ///< No translation along y.
    LINEAR_Z  = 1U << 2, ///< No translation along z.
    ANGULAR_X = 1U << 3, ///< No rotation about x.
    ANGULAR_Y = 1U << 4, ///< No rotation about y.
    ANGULAR_Z = 1U << 5, ///< No rotation about z.
};

/// @brief Collision layers (64 bits): what a collider belongs to and what it collides with (CollisionFilter).
enum class LayerMask : std::uint64_t
{
    NONE = 0, ///< No bit.
    LAYER_0  = 1ULL << 0, ///< Layer 0.
    LAYER_1  = 1ULL << 1, ///< Layer 1.
    LAYER_2  = 1ULL << 2, ///< Layer 2.
    LAYER_3  = 1ULL << 3, ///< Layer 3.
    LAYER_4  = 1ULL << 4, ///< Layer 4.
    LAYER_5  = 1ULL << 5, ///< Layer 5.
    LAYER_6  = 1ULL << 6, ///< Layer 6.
    LAYER_7  = 1ULL << 7, ///< Layer 7.
    LAYER_8  = 1ULL << 8, ///< Layer 8.
    LAYER_9  = 1ULL << 9, ///< Layer 9.
    LAYER_10 = 1ULL << 10, ///< Layer 10.
    LAYER_11 = 1ULL << 11, ///< Layer 11.
    LAYER_12 = 1ULL << 12, ///< Layer 12.
    LAYER_13 = 1ULL << 13, ///< Layer 13.
    LAYER_14 = 1ULL << 14, ///< Layer 14.
    LAYER_15 = 1ULL << 15, ///< Layer 15.
    LAYER_16 = 1ULL << 16, ///< Layer 16.
    LAYER_17 = 1ULL << 17, ///< Layer 17.
    LAYER_18 = 1ULL << 18, ///< Layer 18.
    LAYER_19 = 1ULL << 19, ///< Layer 19.
    LAYER_20 = 1ULL << 20, ///< Layer 20.
    LAYER_21 = 1ULL << 21, ///< Layer 21.
    LAYER_22 = 1ULL << 22, ///< Layer 22.
    LAYER_23 = 1ULL << 23, ///< Layer 23.
    LAYER_24 = 1ULL << 24, ///< Layer 24.
    LAYER_25 = 1ULL << 25, ///< Layer 25.
    LAYER_26 = 1ULL << 26, ///< Layer 26.
    LAYER_27 = 1ULL << 27, ///< Layer 27.
    LAYER_28 = 1ULL << 28, ///< Layer 28.
    LAYER_29 = 1ULL << 29, ///< Layer 29.
    LAYER_30 = 1ULL << 30, ///< Layer 30.
    LAYER_31 = 1ULL << 31, ///< Layer 31.
    LAYER_32 = 1ULL << 32, ///< Layer 32.
    LAYER_33 = 1ULL << 33, ///< Layer 33.
    LAYER_34 = 1ULL << 34, ///< Layer 34.
    LAYER_35 = 1ULL << 35, ///< Layer 35.
    LAYER_36 = 1ULL << 36, ///< Layer 36.
    LAYER_37 = 1ULL << 37, ///< Layer 37.
    LAYER_38 = 1ULL << 38, ///< Layer 38.
    LAYER_39 = 1ULL << 39, ///< Layer 39.
    LAYER_40 = 1ULL << 40, ///< Layer 40.
    LAYER_41 = 1ULL << 41, ///< Layer 41.
    LAYER_42 = 1ULL << 42, ///< Layer 42.
    LAYER_43 = 1ULL << 43, ///< Layer 43.
    LAYER_44 = 1ULL << 44, ///< Layer 44.
    LAYER_45 = 1ULL << 45, ///< Layer 45.
    LAYER_46 = 1ULL << 46, ///< Layer 46.
    LAYER_47 = 1ULL << 47, ///< Layer 47.
    LAYER_48 = 1ULL << 48, ///< Layer 48.
    LAYER_49 = 1ULL << 49, ///< Layer 49.
    LAYER_50 = 1ULL << 50, ///< Layer 50.
    LAYER_51 = 1ULL << 51, ///< Layer 51.
    LAYER_52 = 1ULL << 52, ///< Layer 52.
    LAYER_53 = 1ULL << 53, ///< Layer 53.
    LAYER_54 = 1ULL << 54, ///< Layer 54.
    LAYER_55 = 1ULL << 55, ///< Layer 55.
    LAYER_56 = 1ULL << 56, ///< Layer 56.
    LAYER_57 = 1ULL << 57, ///< Layer 57.
    LAYER_58 = 1ULL << 58, ///< Layer 58.
    LAYER_59 = 1ULL << 59, ///< Layer 59.
    LAYER_60 = 1ULL << 60, ///< Layer 60.
    LAYER_61 = 1ULL << 61, ///< Layer 61.
    LAYER_62 = 1ULL << 62, ///< Layer 62.
    LAYER_63 = 1ULL << 63, ///< Layer 63.
};

// =================================================================================================
// Constants
// =================================================================================================

/// @brief Every collision layer.
inline constexpr LayerMask ALL_LAYERS = static_cast<LayerMask>(~std::uint64_t{0});

/// @brief Contact points a manifold holds at most.
inline constexpr std::uint32_t MAXIMUM_MANIFOLD_POINTS = 4;

/// @brief Default approach speed (units per second) under which contacts do not bounce.
inline constexpr float DEFAULT_RESTITUTION_THRESHOLD = 1.0F;

/// @brief Tolerance of geometric tests (parallel directions, degenerate segments, plane distances), in units.
inline constexpr float GEOMETRIC_TOLERANCE = 1.0e-6F;

/// @brief A triangle's supporting face along a direction within this cosine of its plane is its front: an edge-on contact
///        (a box beside a floor's triangle), whose normal's tilt is rounding, always names the same face in its features.
inline constexpr float TRIANGLE_FACE_TOLERANCE = 1.0e-3F;

/// @brief Vertices a supporting face (a polygon used to build contact manifolds) holds at most.
inline constexpr std::uint32_t MAXIMUM_FACE_VERTICES = 32;

/// @brief The sub-shape of a shape that has none (a convex shape): ContactManifold::sub_shape_first and _second.
inline constexpr std::uint32_t NO_SUB_SHAPE = 0xFFFFFFFFU;

/// @brief GJK iterations at most (smooth shapes converge linearly; polytopes in a few iterations).
inline constexpr std::uint32_t MAXIMUM_GJK_ITERATIONS = 64;

/// @brief Vertices an EPA polytope holds at most.
inline constexpr std::uint32_t MAXIMUM_EPA_VERTICES = 64;

/// @brief Faces an EPA polytope holds at most.
inline constexpr std::uint32_t MAXIMUM_EPA_FACES = 128;

/// @brief When GJK leaves the origin on the boundary of EPA's start and the axes' octahedron does not hold it, EPA measures
///        from a point moved into the start toward its centroid by this fraction of the start's extent (the depth found is
///        the origin's: exact for faces resting on faces, within twice the move otherwise).
inline constexpr float EPA_ORIGIN_SHIFT = 1.0e-3F;

/// @brief EPA's deepest points are its best face's barycentric combination of the support points; weights further than
///        this outside [0, 1] look for a face in the same plane holding the projection (EPA_COPLANAR_COSINE), else take
///        the best face's closest point.
inline constexpr float EPA_WEIGHT_TOLERANCE = 1.0e-3F;

/// @brief Faces of EPA's polytope whose normals' cosine is at least this, at the same distance within EPA's tolerance, are
///        in one plane: a flat side of the difference split into triangles, or a curved side's thin faces.
inline constexpr float EPA_COPLANAR_COSINE = 0.999F;

/// @brief Mesh triangles that meet within about 5° are flat for active edges (TriangleMeshDescription::active_edge_cosine).
inline constexpr float DEFAULT_ACTIVE_EDGE_COSINE = 0.996F;

/// @brief Standard gravity, in meters per second squared (PhysicsWorldDescription::gravity is -STANDARD_GRAVITY along y).
inline constexpr float STANDARD_GRAVITY = 9.80665F;

/// @brief Rows of a joint or of a user constraint at most (a six-degrees-of-freedom joint: three per axis).
inline constexpr std::uint32_t MAXIMUM_CONSTRAINT_ROWS = 18;

/// @brief A SolverJoint's second body when it holds to the world.
inline constexpr std::uint32_t NO_SOLVER_BODY = 0xFFFFFFFFU;

/// @brief The overlap and the joint error, in meters, position correction leaves (contacts rest there without jitter).
inline constexpr float LINEAR_SLOP = 0.005F;

/// @brief How far the framework's query tree grows each collider's box (meters): a leaf moves in the tree only when its
///        collider's box leaves the grown one (Box2D's AABB margin), so bodies at rest or moving slowly cost nothing.
inline constexpr float QUERY_TREE_MARGIN = 0.1F;

/// @brief How long a query waiting for another to update the framework's query tree spins (yielding) before it sleeps on
///        the tree's lock: the update takes tens of microseconds, a sleeping waiter woke 0.15-0.2 ms later.
inline constexpr std::chrono::microseconds QUERY_TREE_SPIN{500};

/// @brief Elements a task of the library's CPU loops takes at least (the framework's boxes and published copies, the GPU
///        backend's contacts read back).
inline constexpr std::uint32_t FRAMEWORK_PARALLEL_RANGE = 1024;

/// @brief The angular joint error, in radians (2°), position correction leaves.
inline constexpr float ANGULAR_SLOP = 0.034906585F;

/// @brief How far, in meters, a position correction moves a body at most in one iteration.
inline constexpr float MAXIMUM_LINEAR_CORRECTION = 0.2F;

/// @brief How far, in radians (8°), a position correction turns a body at most in one iteration.
inline constexpr float MAXIMUM_ANGULAR_CORRECTION = 0.13962634F;

/// @brief The fraction of a position error a correction iteration removes (non-linear Gauss–Seidel).
inline constexpr float POSITION_CORRECTION_FACTOR = 0.2F;

/// @brief Invocations per workgroup of every pass of the GPU backend (given to its shaders as a specialization
///        constant; every Vulkan device runs workgroups of at least 128).
inline constexpr std::uint32_t GPU_XPBD_WORKGROUP_SIZE = 64;

/// @brief Where a body's motion locks (MotionLock's six bits) start in its flags word on the GPU backend (GpuBodyFlag).
inline constexpr std::uint32_t GPU_XPBD_BODY_LOCK_SHIFT = 8;

/// @brief Bytes of shared memory a workgroup of the GPU backend uses at most (Vulkan's guaranteed minimum).
inline constexpr std::uint32_t GPU_XPBD_SHARED_MEMORY_SIZE = 16384;

/// @brief Bytes of a storage buffer the GPU backend needs its shaders to address (Vulkan's guaranteed minimum, 128 MiB).
inline constexpr std::uint64_t GPU_XPBD_STORAGE_BUFFER_RANGE = std::uint64_t{1} << 27U;

/// @brief Bindless storage buffers a world of the GPU backend needs free in its device's table.
inline constexpr std::uint32_t GPU_XPBD_STORAGE_BUFFERS = 192;

/// @brief Elements each invocation of the GPU backend's scans, reductions and sorts handles: a workgroup's tile holds
///        GPU_XPBD_WORKGROUP_SIZE times as many.
inline constexpr std::uint32_t GPU_XPBD_ITEMS_PER_INVOCATION = 8;

/// @brief Elements of a workgroup's tile in the GPU backend's scans, reductions and sorts.
inline constexpr std::uint32_t GPU_XPBD_TILE_SIZE = GPU_XPBD_WORKGROUP_SIZE * GPU_XPBD_ITEMS_PER_INVOCATION;

/// @brief Elements a primitive of the GPU backend processes at most (a tile per workgroup, 65535 workgroups: the
///        dispatch size every Vulkan device allows).
inline constexpr std::uint32_t GPU_XPBD_MAXIMUM_ELEMENTS = 65535 * GPU_XPBD_TILE_SIZE;

/// @brief Bits of a key each pass of the GPU backend's radix sort orders (2⁸ digits).
inline constexpr std::uint32_t GPU_XPBD_RADIX_BITS = 8;

/// @brief Keys up to which the GPU backend sorts by rank (each key counts the keys before it: one pass) instead of by radix.
inline constexpr std::uint32_t GPU_XPBD_RANK_SORT_LIMIT = 4096;

/// @brief The smallest subgroup the GPU backend's subgroup variant runs with (the subgroups of a workgroup are scanned by
///        one subgroup: at most as many as it has invocations).
inline constexpr std::uint32_t GPU_XPBD_MINIMUM_SUBGROUP_SIZE = 8;

/// @brief Bits per axis of the Morton codes the GPU backend's BVHs sort their boxes' centers by (three axes interleaved:
///        30-bit codes).
inline constexpr std::uint32_t GPU_XPBD_MORTON_BITS = 10;

/// @brief The bit marking a child of a GPU backend's BVH node as a leaf (the other bits: the leaf's position in the
///        sorted order).
inline constexpr std::uint32_t GPU_XPBD_BVH_LEAF_FLAG = 1U << 31U;

/// @brief Entries of a GPU backend's BVH traversal stack, and nodes of the four-wide pass's walk to the root (a Karras tree
///        is at most 63 internal nodes deep: its prefix lengths grow strictly from 0 to 62).
inline constexpr std::uint32_t GPU_XPBD_BVH_STACK_SIZE = 64;

/// @brief Leaves of a treelet the GPU backend's BVH restructures (Karras and Aila 2013): every topology over them is
///        weighed (2⁷ subsets).
inline constexpr std::uint32_t GPU_XPBD_TREELET_LEAVES = 7;

/// @brief The surface area heuristic's cost of an internal node of a GPU backend's BVH, per unit of area (a traversal
///        step), relative to GPU_XPBD_BVH_LEAF_COST.
inline constexpr float GPU_XPBD_BVH_INTERNAL_COST = 1.2F;

/// @brief The surface area heuristic's cost of a leaf of a GPU backend's BVH, per unit of area (a box test of a primitive).
inline constexpr float GPU_XPBD_BVH_LEAF_COST = 1.0F;

/// @brief Compounds the GPU backend's narrow phase descends at most on each side of a pair: a compound holds compounds at most
///        this deep (a compound of convex shapes is 1 deep).
inline constexpr std::uint32_t GPU_XPBD_COMPOUND_DEPTH = 4;

/// @brief Colors the GPU backend gives the contact constraints of a step at most (Jones-Plassmann); constraints needing
///        more are solved Jacobi-style after the colors.
inline constexpr std::uint32_t MAXIMUM_GPU_XPBD_COLORS = 32;

/// @brief Jones-Plassmann rounds of the GPU backend's coloring per step: constraints still uncolored after them are solved
///        Jacobi-style after the colors.
inline constexpr std::uint32_t GPU_XPBD_COLORING_ROUNDS = 24;

/// @brief Colors the GPU backend records the solver's passes for in a world's first step (later steps: the colors the
///        previous step used, and a replay when a step needs more).
inline constexpr std::uint32_t GPU_XPBD_INITIAL_COLORS = 8;

/// @brief Times the GPU backend replays a step at most when its buffers or recorded passes overflowed (each replay with
///        room for what the previous attempt counted).
inline constexpr std::uint32_t GPU_XPBD_MAXIMUM_REPLAYS = 4;

/// @brief The steps the GPU backend gives contact and pair buffers room for beyond what they hold (a fraction more).
inline constexpr float GPU_XPBD_CAPACITY_HEADROOM = 0.5F;

/// @brief GPU scopes the GPU backend times in a step at most (its phases always, its passes while a profiler records them;
///        two timestamps each): later ones are recorded untimed (DROPPED).
inline constexpr std::uint32_t GPU_XPBD_TIMED_SCOPES = 2048;

/// @brief The GPU backend's optimizations by default (GpuXpbdDescription::optimizations): every one that passed its
///        checks (the conformance suite, the determinism tests, the benchmark). A cast: the bitmask operators are
///        declared after the enumerations' traits.
inline constexpr GpuOptimization DEFAULT_GPU_OPTIMIZATIONS =
    static_cast<GpuOptimization>(std::to_underlying(GpuOptimization::INCREMENTAL_LAYOUTS) | std::to_underlying(GpuOptimization::SHARED_PIPELINES) |
                                 std::to_underlying(GpuOptimization::CHUNKED_GATHER) | std::to_underlying(GpuOptimization::NODE_MAXIMA_COLORING) |
                                 std::to_underlying(GpuOptimization::RECORDED_PASSES_BY_USE) | std::to_underlying(GpuOptimization::REACH_BOXES) |
                                 std::to_underlying(GpuOptimization::COMPACT_READBACK) | std::to_underlying(GpuOptimization::RESTING_STEPS) |
                                 std::to_underlying(GpuOptimization::BVH_REFIT) | std::to_underlying(GpuOptimization::KERNEL_FUSION) |
                                 std::to_underlying(GpuOptimization::PARTIAL_SUBMISSIONS) | std::to_underlying(GpuOptimization::REACHABLE_CONTACTS) |
                                 std::to_underlying(GpuOptimization::RELATIVE_SPEED_COLORING) | std::to_underlying(GpuOptimization::OVERFLOW_NEW_COLORS) |
                                 std::to_underlying(GpuOptimization::PUSHED_CONTACT_CACHE) | std::to_underlying(GpuOptimization::SWEPT_PAIRS) |
                                 std::to_underlying(GpuOptimization::HIT_CHECKED_CONTACTS));

/// @brief Steps the GPU backend refits its moving colliders' tree before building it again (GpuOptimization::BVH_REFIT).
inline constexpr std::uint32_t GPU_XPBD_REFIT_STEPS = 30;

/// @brief Steps the passes recorded by use stay recorded after the last step that needed them
///        (GpuOptimization::RECORDED_PASSES_BY_USE: the overflow set's passes, and the coloring rounds the steps since
///        needed at most): an overflow set that comes and goes, or rounds that grow and shrink, would replay a step each
///        time they come back.
inline constexpr std::uint32_t GPU_XPBD_PASS_HOLD_STEPS = 16;

/// @brief Conservative advancement steps a far speculative contact's hit check takes at most before keeping the contact
///        (GpuOptimization::HIT_CHECKED_CONTACTS).
inline constexpr std::uint32_t GPU_XPBD_ADVANCEMENT_STEPS = 8;

/// @brief Bodies a world of the GPU backend holds at least before a step lists the bodies it reads back
///        (GpuOptimization::COMPACT_READBACK; and only when at most half of them may have changed in the last step):
///        listing them costs passes that reading every body back does not, a loss in smaller or busier worlds.
inline constexpr std::uint32_t GPU_XPBD_COMPACT_READBACK_BODIES = 4096;

/// @brief Dispatches a part of the GPU backend's step holds at least before it is submitted (GpuOptimization::
///        PARTIAL_SUBMISSIONS): a submission costs tens of microseconds, about what recording this many passes does.
inline constexpr std::uint32_t GPU_XPBD_PART_DISPATCHES = 64;

/// @brief Dispatches the first part of the GPU backend's step (the uploads and the broad phase) holds at least before it
///        is submitted once the broad phase is recorded (GpuOptimization::PARTIAL_SUBMISSIONS): the GPU starts the step
///        while the narrow phase and the constraints are recorded (0.16 ms of recording for a world of 7 684 links).
inline constexpr std::uint32_t GPU_XPBD_FIRST_PART_DISPATCHES = 16;

/// @brief Overflow entries a chunk of the GPU backend's Jacobi gather holds (GpuOptimization::CHUNKED_GATHER): a node with
///        more is gathered chunk by chunk, the chunks summed in parallel.
inline constexpr std::uint32_t GPU_XPBD_GATHER_CHUNK = 32;

/// @brief Colliders a query of the GPU backend (QueryEngine::BACKEND) tests at most (more: the abstraction answers).
inline constexpr std::uint32_t GPU_XPBD_QUERY_PAIRS = 4096;

/// @brief Pieces (convex shapes, compound children, triangles) a query of the GPU backend tests at most (more: the
///        abstraction answers).
inline constexpr std::uint32_t GPU_XPBD_QUERY_PIECES = 16384;

/// @brief Requests a GPU world's query batch holds at most (gpu_xpbd::GpuQueryBatchDescription::capacity).
inline constexpr std::uint32_t GPU_XPBD_MAXIMUM_BATCH = 4096;

/// @brief Bytes of a query batch's header (its request count, then padding), of a request and of a result.
inline constexpr std::uint32_t GPU_XPBD_BATCH_HEADER_BYTES = 16;
inline constexpr std::uint32_t GPU_XPBD_BATCH_REQUEST_BYTES = 64;
inline constexpr std::uint32_t GPU_XPBD_BATCH_RESULT_BYTES = 48;

/// @brief Colliders a query batch's request meets on average, at most (its pairs: this times its capacity; past them, hits are
///        missed).
inline constexpr std::uint32_t GPU_XPBD_BATCH_PAIRS_PER_REQUEST = 8;

/// @brief Bodies a GPU world's body feed drives at most (gpu_xpbd::GpuBodyFeedDescription::capacity).
inline constexpr std::uint32_t GPU_XPBD_MAXIMUM_FEED = 4096;

/// @brief Bytes of a body feed's header (its entry count, then padding), of an entry and of an exported state.
inline constexpr std::uint32_t GPU_XPBD_FEED_HEADER_BYTES = 16;
inline constexpr std::uint32_t GPU_XPBD_FEED_ENTRY_BYTES = 128;
inline constexpr std::uint32_t GPU_XPBD_FEED_STATE_BYTES = 64;

/// @brief Cells along a side of a tile of the GPU backend's water (gpu_xpbd::Water), whatever its level.
inline constexpr std::uint32_t WATER_TILE_CELLS = 32;

/// @brief Ghost cells beyond each side of a water tile (what a second-order flux through its last face reads).
inline constexpr std::uint32_t WATER_HALO_CELLS = 2;

/// @brief Invocations of a workgroup of the water's passes (a quarter of a tile's cells); devices without workgroups this
///        large cannot run water.
inline constexpr std::uint32_t WATER_WORKGROUP_SIZE = 256;

/// @brief The coarsest level of a water's tiles at most (cells 2^7 times the finest).
inline constexpr std::uint32_t WATER_MAXIMUM_LEVEL = 7;

/// @brief Tiles of a water's pool at most (its largest buffer within GPU_XPBD_STORAGE_BUFFER_RANGE).
inline constexpr std::uint32_t WATER_MAXIMUM_TILES = 6144;

/// @brief Depth, in meters, up to which a water cell is dry by default: its water does not flow.
inline constexpr float WATER_DEFAULT_DRY_DEPTH = 0.001F;

/// @brief What a water's bed and fills are rounded to, in meters (2^-12): depth = level - bed and back are then exact, so a
///        lake filled at rest stays at rest to the last bit.
inline constexpr float WATER_BED_QUANTUM = 1.0F / 4096.0F;

/// @brief The CFL number a water's updates are planned for: the share of a cell the fastest water and waves cross in an
///        update, summed over both axes (up to one half, no cell gives more water than it has).
inline constexpr float WATER_PLANNED_CFL = 0.45F;

/// @brief How much faster than in the last step water may get before its plan is too coarse.
inline constexpr float WATER_CFL_GROWTH = 1.25F;

/// @brief The CFL number above which a step is replayed with more water updates.
inline constexpr float WATER_MAXIMUM_CFL = 0.9F;

/// @brief Water updates in a substep of the world at most (beyond: PhysicsError; cells far too small for the depth).
inline constexpr std::uint32_t WATER_MAXIMUM_UPDATES = 32;

/// @brief Tiles of the finest level a water's domain holds at most (the CPU's quadtree lists them all).
inline constexpr std::uint32_t WATER_MAXIMUM_FINEST_TILES = 1U << 22U;

/// @brief Cells beside a tile's edge in which water counts as running toward the ground beyond: that ground gets a tile at
///        the next step (at 30 m/s water crosses two cells of 0.25 m in a step of 1/60 s).
inline constexpr std::uint32_t WATER_FRONT_CELLS = 4;

/// @brief Regions of a water at most.
inline constexpr std::uint32_t WATER_MAXIMUM_REGIONS = 255;

/// @brief Boundaries of a water at most (weirs included).
inline constexpr std::uint32_t WATER_MAXIMUM_BOUNDARIES = 255;

/// @brief The discharge coefficient of a broad crest, (2/3)^(3/2): a weir passes C √g H^(3/2) m³/s per meter, H the head
///        above its crest (a sharp crest: about 0.6).
inline constexpr float WATER_WEIR_COEFFICIENT = 0.544F;

/// @brief What posts in a cell of water leave open of its width at least, short of closing it.
inline constexpr float WATER_MINIMUM_OPEN_SHARE = 0.05F;

/// @brief How far above the water a kinematic obstacle raises the bed at most, in meters: the water it takes the place of is
///        pushed out around it, not lifted over it.
inline constexpr float WATER_OBSTACLE_FREEBOARD = 0.5F;

/// @brief The density of fresh water, in kg/m³.
inline constexpr float WATER_DENSITY = 1000.0F;

/// @brief The speed of a rising or falling surface, in m/s, at which the range of WaterDebugView::RIPPLES ends (so that a
///        waterfall does not hide the small waves beside it).
inline constexpr float WATER_RIPPLE_SPEED = 0.1F;

/// @brief The length, in cells of the tile it is in, of the ripple gpu_xpbd::WaterParameters::ripple_reach is about: shorter ones
///        fade sooner (with the square of their length), longer ones later.
inline constexpr std::uint32_t WATER_RIPPLE_CELLS = 16;

/// @brief The speed, in m/s, below which a body's drag in water falls no more: what floats comes to rest.
inline constexpr float WATER_SLOW_DRAG_SPEED = 0.1F;

/// @brief How much of the critical damping the bobbing and rolling of what floats has by default, beside the waves it makes.
inline constexpr float WATER_BOB_DAMPING = 0.2F;

/// @brief How far, in meters, a body may stray in a step from where its velocity takes it: the cells around it that much
///        farther still give it its place in the water.
inline constexpr float WATER_BODY_MARGIN = 0.25F;

/// @brief The speed, in m/s, under which a tile of water counts as still (gpu_xpbd::WaterDescription::still_speed): that of a
///        ripple half a millimeter high in three meters of water,
inline constexpr float WATER_STILL_SPEED = 0.001F;
/// @brief and the seconds after which still tiles among still tiles are no longer simulated.
inline constexpr float WATER_STILL_SECONDS = 0.5F;

/// @brief The speed, in m/s, at which a body that falls into a water or leaps out of it has the finest cells around it however
///        far from the water's viewers it is (gpu_xpbd::Water::set_viewers()): what falls 12 cm. What floats or drifts is slower.
inline constexpr float WATER_PLUNGE_SPEED = 1.5F;

/// @brief The change of the acceleration water gives a sleeping body, in m/s², that wakes it (half a centimeter of water for a
///        body a quarter of a meter deep in it),
inline constexpr float WATER_WAKE_ACCELERATION = 0.2F;
/// @brief and of the angular acceleration, in rad/s².
inline constexpr float WATER_WAKE_ANGULAR_ACCELERATION = 0.5F;

/// @brief Words of what a water gives a renderer (gfx/physics/water.glsl): a tile, a vertex of its surface,
inline constexpr std::uint32_t WATER_RENDER_TILE_WORDS = 8;
inline constexpr std::uint32_t WATER_VERTEX_WORDS = 5;
/// @brief a curtain (water falling over an edge one cell wide; the pieces it is drawn in), a vertex of the debug lines.
inline constexpr std::uint32_t WATER_CURTAIN_WORDS = 12;
inline constexpr std::uint32_t WATER_CURTAIN_SEGMENTS = 8;
inline constexpr std::uint32_t WATER_LINE_WORDS = 4;

/// @brief Curtains a water draws at most (the others are left out).
inline constexpr std::uint32_t WATER_MAXIMUM_CURTAINS = 16384;

/// @brief Places a water's query batch, or the samples a step answers, hold at most.
inline constexpr std::uint32_t WATER_MAXIMUM_QUERIES = 16384;

/// @brief Bytes of a water query batch's header (its request count, then padding), of a request and of a result.
inline constexpr std::uint32_t WATER_QUERY_HEADER_BYTES = 16;
inline constexpr std::uint32_t WATER_QUERY_REQUEST_BYTES = 16;
inline constexpr std::uint32_t WATER_QUERY_RESULT_BYTES = 32;

/// @brief Bindless storage buffers a water needs free in its device's table.
inline constexpr std::uint32_t WATER_STORAGE_BUFFERS = 48;

} // namespace gfx::physics

export namespace gfx::camera
{

// The bitmask operators and helpers of gfx, found by argument-dependent lookup for the bitmask
// enumerations of this namespace too.
using gfx::operator|;
using gfx::operator&;
using gfx::operator^;
using gfx::operator~;
using gfx::operator|=;
using gfx::operator&=;
using gfx::operator^=;
using gfx::has_all;
using gfx::has_any;
using gfx::is_empty;
using gfx::to_string;

// =================================================================================================
// Enumerations
// =================================================================================================

/// @brief A camera implementation: what create_camera() builds. Errors name it ("[gfx::camera::STANDARD] ...").
enum class CameraBackendKind : std::uint8_t
{
    STANDARD, ///< The library's camera: symmetric perspective and orthographic projections, every clip convention.
    CUSTOM,   ///< An application's camera (a class derived from Camera, constructed directly).
};

/// @brief The kind of a camera projection (the alternative a CameraProjection holds).
enum class CameraProjectionKind : std::uint8_t
{
    PERSPECTIVE,  ///< Perspective: a vertical field of view and an aspect ratio.
    ORTHOGRAPHIC, ///< Orthographic: the bounds of a box seen along -Z.
};

/// @brief A camera controller (the alternative a CameraControllerDescription holds).
enum class CameraControllerKind : std::uint8_t
{
    FREE_FLY,     ///< Six degrees of freedom: turns about the camera's own axes, moves along them.
    FIRST_PERSON, ///< Yaw about the world's up axis, clamped pitch, no roll; moves on the horizontal plane.
    ORBIT,        ///< Turns around a target at a distance; zooms the distance, pans the target.
};

/// @brief Where +Y points in normalized device coordinates (what a projection matrix produces).
enum class NormalizedDeviceYAxis : std::uint8_t
{
    UP,   ///< +Y up: Direct3D, Metal, WebGPU, OpenGL, Vulkan with a negative-height viewport.
    DOWN, ///< +Y down: Vulkan with a positive-height viewport.
};

/// @brief The frame a rotation axis or a movement is given in.
enum class ReferenceFrame : std::uint8_t
{
    WORLD, ///< World space.
    LOCAL, ///< The camera's own axes: +X right, +Y up, -Z forward.
};

// =================================================================================================
// Constants
// =================================================================================================

/// @brief A far plane at infinity (PerspectiveProjection::far_plane): the projection maps it to the far depth.
inline constexpr float INFINITE_FAR_PLANE = std::numeric_limits<float>::infinity();

} // namespace gfx::camera

// =================================================================================================
// Enumeration descriptions
// =================================================================================================
export namespace gfx
{

template<>
struct EnumerationTraits<physics::PhysicsBackendKind>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::string_view BACKEND_LIBRARY = "gfx::physics"; ///< Errors name these "gfx::physics::<NAME>".
    static constexpr std::array NAMES{
        EnumeratorName{physics::PhysicsBackendKind::BOX3D, "BOX3D"},
        EnumeratorName{physics::PhysicsBackendKind::REFERENCE, "REFERENCE"},
        EnumeratorName{physics::PhysicsBackendKind::NULL_BACKEND, "NULL_BACKEND"},
        EnumeratorName{physics::PhysicsBackendKind::CUSTOM, "CUSTOM"},
        EnumeratorName{physics::PhysicsBackendKind::GPU_XPBD, "GPU_XPBD"},
    };
};

template<>
struct EnumerationTraits<physics::GpuVariantChoice>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{physics::GpuVariantChoice::AUTOMATIC, "AUTOMATIC"},
        EnumeratorName{physics::GpuVariantChoice::PORTABLE, "PORTABLE"},
    };
};

template<>
struct EnumerationTraits<physics::GpuBodyFlag>
{
    static constexpr bool IS_BITMASK = true;
    static constexpr std::array NAMES{
        EnumeratorName{physics::GpuBodyFlag::SIMULATED, "SIMULATED"},
        EnumeratorName{physics::GpuBodyFlag::DYNAMIC, "DYNAMIC"},
        EnumeratorName{physics::GpuBodyFlag::KINEMATIC, "KINEMATIC"},
        EnumeratorName{physics::GpuBodyFlag::AWAKE, "AWAKE"},
        EnumeratorName{physics::GpuBodyFlag::SLEEPS, "SLEEPS"},
    };
};

template<>
struct EnumerationTraits<physics::GpuSolverMode>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{physics::GpuSolverMode::GRAPH_COLORING, "GRAPH_COLORING"},
        EnumeratorName{physics::GpuSolverMode::JACOBI, "JACOBI"},
    };
};

template<>
struct EnumerationTraits<physics::GpuJointPartKind>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{physics::GpuJointPartKind::ANCHORS, "ANCHORS"},
        EnumeratorName{physics::GpuJointPartKind::DISTANCE, "DISTANCE"},
        EnumeratorName{physics::GpuJointPartKind::ALIGNED_AXIS, "ALIGNED_AXIS"},
        EnumeratorName{physics::GpuJointPartKind::ORIENTATION, "ORIENTATION"},
        EnumeratorName{physics::GpuJointPartKind::ANGLE, "ANGLE"},
        EnumeratorName{physics::GpuJointPartKind::SWING, "SWING"},
        EnumeratorName{physics::GpuJointPartKind::LINEAR_MOTOR, "LINEAR_MOTOR"},
        EnumeratorName{physics::GpuJointPartKind::ANGULAR_MOTOR, "ANGULAR_MOTOR"},
        EnumeratorName{physics::GpuJointPartKind::PIN, "PIN"},
    };
};

template<>
struct EnumerationTraits<physics::GpuJointFlag>
{
    static constexpr bool IS_BITMASK = true;
    static constexpr std::array NAMES{
        EnumeratorName{physics::GpuJointFlag::ACTIVE, "ACTIVE"},
        EnumeratorName{physics::GpuJointFlag::SOLVED, "SOLVED"},
        EnumeratorName{physics::GpuJointFlag::BROKEN, "BROKEN"},
    };
};

template<>
struct EnumerationTraits<physics::GpuBvhLayout>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{physics::GpuBvhLayout::BINARY, "BINARY"},
        EnumeratorName{physics::GpuBvhLayout::FOUR_WIDE, "FOUR_WIDE"},
    };
};

template<>
struct EnumerationTraits<physics::GpuBvhFlag>
{
    static constexpr bool IS_BITMASK = true;
    static constexpr std::array NAMES{
        EnumeratorName{physics::GpuBvhFlag::STACK_OVERFLOW, "STACK_OVERFLOW"},
    };
};

template<>
struct EnumerationTraits<physics::GpuOptimization>
{
    static constexpr bool IS_BITMASK = true;
    static constexpr std::array NAMES{
        EnumeratorName{physics::GpuOptimization::INCREMENTAL_LAYOUTS, "INCREMENTAL_LAYOUTS"},
        EnumeratorName{physics::GpuOptimization::SHARED_PIPELINES, "SHARED_PIPELINES"},
        EnumeratorName{physics::GpuOptimization::CHUNKED_GATHER, "CHUNKED_GATHER"},
        EnumeratorName{physics::GpuOptimization::NODE_MAXIMA_COLORING, "NODE_MAXIMA_COLORING"},
        EnumeratorName{physics::GpuOptimization::RECORDED_PASSES_BY_USE, "RECORDED_PASSES_BY_USE"},
        EnumeratorName{physics::GpuOptimization::REACH_BOXES, "REACH_BOXES"},
        EnumeratorName{physics::GpuOptimization::COMPACT_READBACK, "COMPACT_READBACK"},
        EnumeratorName{physics::GpuOptimization::RESTING_STEPS, "RESTING_STEPS"},
        EnumeratorName{physics::GpuOptimization::BVH_REFIT, "BVH_REFIT"},
        EnumeratorName{physics::GpuOptimization::KERNEL_FUSION, "KERNEL_FUSION"},
        EnumeratorName{physics::GpuOptimization::PARTIAL_SUBMISSIONS, "PARTIAL_SUBMISSIONS"},
        EnumeratorName{physics::GpuOptimization::REACHABLE_CONTACTS, "REACHABLE_CONTACTS"},
        EnumeratorName{physics::GpuOptimization::RELATIVE_SPEED_COLORING, "RELATIVE_SPEED_COLORING"},
        EnumeratorName{physics::GpuOptimization::OVERFLOW_NEW_COLORS, "OVERFLOW_NEW_COLORS"},
        EnumeratorName{physics::GpuOptimization::PUSHED_CONTACT_CACHE, "PUSHED_CONTACT_CACHE"},
        EnumeratorName{physics::GpuOptimization::SWEPT_PAIRS, "SWEPT_PAIRS"},
        EnumeratorName{physics::GpuOptimization::HIT_CHECKED_CONTACTS, "HIT_CHECKED_CONTACTS"},
    };
};

template<>
struct EnumerationTraits<physics::PhysicsSubsystem>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::string_view BACKEND_LIBRARY = "gfx::physics"; ///< Errors name these "gfx::physics::<NAME>".
    static constexpr std::array NAMES{
        EnumeratorName{physics::PhysicsSubsystem::GEOMETRY, "GEOMETRY"},
        EnumeratorName{physics::PhysicsSubsystem::SPATIAL, "SPATIAL"},
        EnumeratorName{physics::PhysicsSubsystem::NARROW_PHASE, "NARROW_PHASE"},
        EnumeratorName{physics::PhysicsSubsystem::DYNAMICS, "DYNAMICS"},
        EnumeratorName{physics::PhysicsSubsystem::SOFT_BODIES, "SOFT_BODIES"},
        EnumeratorName{physics::PhysicsSubsystem::WORLD, "WORLD"},
    };
};

template<>
struct EnumerationTraits<physics::PhysicsCapability>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{physics::PhysicsCapability::SOFT_BODIES, "SOFT_BODIES"},
        EnumeratorName{physics::PhysicsCapability::VOLUMETRIC_SOFT_BODIES, "VOLUMETRIC_SOFT_BODIES"},
        EnumeratorName{physics::PhysicsCapability::SIX_DEGREES_OF_FREEDOM_JOINTS, "SIX_DEGREES_OF_FREEDOM_JOINTS"},
        EnumeratorName{physics::PhysicsCapability::DYNAMIC_TRIANGLE_MESHES, "DYNAMIC_TRIANGLE_MESHES"},
        EnumeratorName{physics::PhysicsCapability::DYNAMIC_HEIGHT_FIELDS, "DYNAMIC_HEIGHT_FIELDS"},
        EnumeratorName{physics::PhysicsCapability::DYNAMIC_COMPOUNDS, "DYNAMIC_COMPOUNDS"},
        EnumeratorName{physics::PhysicsCapability::CYLINDER_SHAPES, "CYLINDER_SHAPES"},
        EnumeratorName{physics::PhysicsCapability::CONE_SHAPES, "CONE_SHAPES"},
        EnumeratorName{physics::PhysicsCapability::SEPARATE_STATIC_FRICTION, "SEPARATE_STATIC_FRICTION"},
        EnumeratorName{physics::PhysicsCapability::CUSTOM_BROAD_PHASE, "CUSTOM_BROAD_PHASE"},
        EnumeratorName{physics::PhysicsCapability::CUSTOM_NARROW_PHASE, "CUSTOM_NARROW_PHASE"},
        EnumeratorName{physics::PhysicsCapability::CUSTOM_SOLVER, "CUSTOM_SOLVER"},
        EnumeratorName{physics::PhysicsCapability::CUSTOM_INTEGRATOR, "CUSTOM_INTEGRATOR"},
        EnumeratorName{physics::PhysicsCapability::CONTINUOUS_COLLISION, "CONTINUOUS_COLLISION"},
        EnumeratorName{physics::PhysicsCapability::LARGE_WORLDS, "LARGE_WORLDS"},
        EnumeratorName{physics::PhysicsCapability::WORLD_OBJECTS, "WORLD_OBJECTS"},
        EnumeratorName{physics::PhysicsCapability::ROUNDED_HULLS, "ROUNDED_HULLS"},
        EnumeratorName{physics::PhysicsCapability::LARGE_HULLS, "LARGE_HULLS"},
        EnumeratorName{physics::PhysicsCapability::POSED_HEIGHT_FIELDS, "POSED_HEIGHT_FIELDS"},
        EnumeratorName{physics::PhysicsCapability::WIDE_JOINT_LIMITS, "WIDE_JOINT_LIMITS"},
        EnumeratorName{physics::PhysicsCapability::USER_CONSTRAINTS, "USER_CONSTRAINTS"},
        EnumeratorName{physics::PhysicsCapability::WATER, "WATER"},
    };
};

template<>
struct EnumerationTraits<physics::BodyKind>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{physics::BodyKind::STATIC, "STATIC"},
        EnumeratorName{physics::BodyKind::KINEMATIC, "KINEMATIC"},
        EnumeratorName{physics::BodyKind::DYNAMIC, "DYNAMIC"},
    };
};

template<>
struct EnumerationTraits<physics::ShapeKind>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{physics::ShapeKind::SPHERE, "SPHERE"},
        EnumeratorName{physics::ShapeKind::CAPSULE, "CAPSULE"},
        EnumeratorName{physics::ShapeKind::CYLINDER, "CYLINDER"},
        EnumeratorName{physics::ShapeKind::CONE, "CONE"},
        EnumeratorName{physics::ShapeKind::BOX, "BOX"},
        EnumeratorName{physics::ShapeKind::CONVEX_HULL, "CONVEX_HULL"},
        EnumeratorName{physics::ShapeKind::TRIANGLE_MESH, "TRIANGLE_MESH"},
        EnumeratorName{physics::ShapeKind::HEIGHT_FIELD, "HEIGHT_FIELD"},
        EnumeratorName{physics::ShapeKind::COMPOUND, "COMPOUND"},
    };
};

template<>
struct EnumerationTraits<physics::JointKind>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{physics::JointKind::DISTANCE, "DISTANCE"},
        EnumeratorName{physics::JointKind::HINGE, "HINGE"},
        EnumeratorName{physics::JointKind::BALL_AND_SOCKET, "BALL_AND_SOCKET"},
        EnumeratorName{physics::JointKind::SLIDER, "SLIDER"},
        EnumeratorName{physics::JointKind::FIXED, "FIXED"},
        EnumeratorName{physics::JointKind::CONE_TWIST, "CONE_TWIST"},
        EnumeratorName{physics::JointKind::SIX_DEGREES_OF_FREEDOM, "SIX_DEGREES_OF_FREEDOM"},
    };
};

template<>
struct EnumerationTraits<physics::DistanceMode>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{physics::DistanceMode::ROD, "ROD"},
        EnumeratorName{physics::DistanceMode::SPRING, "SPRING"},
        EnumeratorName{physics::DistanceMode::ROPE, "ROPE"},
        EnumeratorName{physics::DistanceMode::STUB, "STUB"},
    };
};

template<>
struct EnumerationTraits<physics::ConstraintKind>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{physics::ConstraintKind::CONTACT, "CONTACT"},
        EnumeratorName{physics::ConstraintKind::JOINT, "JOINT"},
        EnumeratorName{physics::ConstraintKind::ATTACHMENT, "ATTACHMENT"},
        EnumeratorName{physics::ConstraintKind::USER, "USER"},
    };
};

template<>
struct EnumerationTraits<physics::ConstraintRowKind>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{physics::ConstraintRowKind::EQUALITY, "EQUALITY"},
        EnumeratorName{physics::ConstraintRowKind::INEQUALITY, "INEQUALITY"},
        EnumeratorName{physics::ConstraintRowKind::MOTOR, "MOTOR"},
        EnumeratorName{physics::ConstraintRowKind::SPRING, "SPRING"},
    };
};

template<>
struct EnumerationTraits<physics::SolverKind>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{physics::SolverKind::SEQUENTIAL_IMPULSE, "SEQUENTIAL_IMPULSE"},
        EnumeratorName{physics::SolverKind::SOFT_STEP, "SOFT_STEP"},
        EnumeratorName{physics::SolverKind::XPBD, "XPBD"},
    };
};

template<>
struct EnumerationTraits<physics::IntegratorKind>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{physics::IntegratorKind::SEMI_IMPLICIT_EULER, "SEMI_IMPLICIT_EULER"},
        EnumeratorName{physics::IntegratorKind::VERLET, "VERLET"},
        EnumeratorName{physics::IntegratorKind::RUNGE_KUTTA_4, "RUNGE_KUTTA_4"},
        EnumeratorName{physics::IntegratorKind::XPBD, "XPBD"},
    };
};

template<>
struct EnumerationTraits<physics::SpatialStructureKind>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{physics::SpatialStructureKind::BVH, "BVH"},
        EnumeratorName{physics::SpatialStructureKind::OCTREE, "OCTREE"},
        EnumeratorName{physics::SpatialStructureKind::QUADTREE, "QUADTREE"},
        EnumeratorName{physics::SpatialStructureKind::BSP, "BSP"},
        EnumeratorName{physics::SpatialStructureKind::UNIFORM_GRID, "UNIFORM_GRID"},
        EnumeratorName{physics::SpatialStructureKind::SWEEP_AND_PRUNE, "SWEEP_AND_PRUNE"},
    };
};

template<>
struct EnumerationTraits<physics::BroadPhaseKind>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{physics::BroadPhaseKind::BVH, "BVH"},
        EnumeratorName{physics::BroadPhaseKind::OCTREE, "OCTREE"},
        EnumeratorName{physics::BroadPhaseKind::QUADTREE, "QUADTREE"},
        EnumeratorName{physics::BroadPhaseKind::BSP, "BSP"},
        EnumeratorName{physics::BroadPhaseKind::UNIFORM_GRID, "UNIFORM_GRID"},
        EnumeratorName{physics::BroadPhaseKind::SWEEP_AND_PRUNE, "SWEEP_AND_PRUNE"},
        EnumeratorName{physics::BroadPhaseKind::BRUTE_FORCE, "BRUTE_FORCE"},
        EnumeratorName{physics::BroadPhaseKind::BACKEND, "BACKEND"},
    };
};

template<>
struct EnumerationTraits<physics::NarrowPhaseKind>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{physics::NarrowPhaseKind::GJK_EPA, "GJK_EPA"},
        EnumeratorName{physics::NarrowPhaseKind::BACKEND, "BACKEND"},
    };
};

template<>
struct EnumerationTraits<physics::MotionQuality>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{physics::MotionQuality::DISCRETE, "DISCRETE"},
        EnumeratorName{physics::MotionQuality::CONTINUOUS, "CONTINUOUS"},
    };
};

template<>
struct EnumerationTraits<physics::TriggerEventKind>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{physics::TriggerEventKind::ENTER, "ENTER"},
        EnumeratorName{physics::TriggerEventKind::STAY, "STAY"},
        EnumeratorName{physics::TriggerEventKind::EXIT, "EXIT"},
    };
};

template<>
struct EnumerationTraits<physics::QueryFailureKind>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{physics::QueryFailureKind::NO_HIT, "NO_HIT"},
        EnumeratorName{physics::QueryFailureKind::INVALID_HANDLE, "INVALID_HANDLE"},
        EnumeratorName{physics::QueryFailureKind::STEP_IN_PROGRESS, "STEP_IN_PROGRESS"},
        EnumeratorName{physics::QueryFailureKind::UNSUPPORTED, "UNSUPPORTED"},
        EnumeratorName{physics::QueryFailureKind::CAPACITY_EXCEEDED, "CAPACITY_EXCEEDED"},
    };
};

template<>
struct EnumerationTraits<physics::FrustumIntersection>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{physics::FrustumIntersection::OUTSIDE, "OUTSIDE"},
        EnumeratorName{physics::FrustumIntersection::INTERSECTING, "INTERSECTING"},
        EnumeratorName{physics::FrustumIntersection::INSIDE, "INSIDE"},
    };
};

template<>
struct EnumerationTraits<physics::FrustumPlane>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{physics::FrustumPlane::LEFT, "LEFT"},
        EnumeratorName{physics::FrustumPlane::RIGHT, "RIGHT"},
        EnumeratorName{physics::FrustumPlane::BOTTOM, "BOTTOM"},
        EnumeratorName{physics::FrustumPlane::TOP, "TOP"},
        EnumeratorName{physics::FrustumPlane::NEAR_PLANE, "NEAR_PLANE"},
        EnumeratorName{physics::FrustumPlane::FAR_PLANE, "FAR_PLANE"},
    };
};

template<>
struct EnumerationTraits<physics::PlaneSide>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{physics::PlaneSide::FRONT, "FRONT"},
        EnumeratorName{physics::PlaneSide::BACK, "BACK"},
        EnumeratorName{physics::PlaneSide::INTERSECTING, "INTERSECTING"},
    };
};

template<>
struct EnumerationTraits<physics::DepthRange>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{physics::DepthRange::ZERO_TO_ONE, "ZERO_TO_ONE"},
        EnumeratorName{physics::DepthRange::NEGATIVE_ONE_TO_ONE, "NEGATIVE_ONE_TO_ONE"},
    };
};

template<>
struct EnumerationTraits<physics::GjkStatus>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{physics::GjkStatus::SEPARATED, "SEPARATED"},
        EnumeratorName{physics::GjkStatus::OVERLAPPING, "OVERLAPPING"},
    };
};

template<>
struct EnumerationTraits<physics::EpaStatus>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{physics::EpaStatus::CONVERGED, "CONVERGED"},
        EnumeratorName{physics::EpaStatus::ITERATION_LIMIT, "ITERATION_LIMIT"},
        EnumeratorName{physics::EpaStatus::CAPACITY_REACHED, "CAPACITY_REACHED"},
        EnumeratorName{physics::EpaStatus::DEGENERATE, "DEGENERATE"},
    };
};

template<>
struct EnumerationTraits<physics::ContactAlgorithm>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{physics::ContactAlgorithm::SPHERE_SPHERE, "SPHERE_SPHERE"},
        EnumeratorName{physics::ContactAlgorithm::SPHERE_CAPSULE, "SPHERE_CAPSULE"},
        EnumeratorName{physics::ContactAlgorithm::CAPSULE_CAPSULE, "CAPSULE_CAPSULE"},
        EnumeratorName{physics::ContactAlgorithm::SPHERE_BOX, "SPHERE_BOX"},
        EnumeratorName{physics::ContactAlgorithm::BOX_BOX, "BOX_BOX"},
        EnumeratorName{physics::ContactAlgorithm::TRIANGLE_TRIANGLE, "TRIANGLE_TRIANGLE"},
        EnumeratorName{physics::ContactAlgorithm::GJK, "GJK"},
        EnumeratorName{physics::ContactAlgorithm::EPA, "EPA"},
    };
};

template<>
struct EnumerationTraits<physics::JointAxis>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{physics::JointAxis::LINEAR_X, "LINEAR_X"},
        EnumeratorName{physics::JointAxis::LINEAR_Y, "LINEAR_Y"},
        EnumeratorName{physics::JointAxis::LINEAR_Z, "LINEAR_Z"},
        EnumeratorName{physics::JointAxis::ANGULAR_X, "ANGULAR_X"},
        EnumeratorName{physics::JointAxis::ANGULAR_Y, "ANGULAR_Y"},
        EnumeratorName{physics::JointAxis::ANGULAR_Z, "ANGULAR_Z"},
    };
};

template<>
struct EnumerationTraits<physics::AxisMotion>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{physics::AxisMotion::FREE, "FREE"},
        EnumeratorName{physics::AxisMotion::LIMITED, "LIMITED"},
        EnumeratorName{physics::AxisMotion::LOCKED, "LOCKED"},
    };
};

template<>
struct EnumerationTraits<physics::QueryEngine>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{physics::QueryEngine::BACKEND, "BACKEND"},
        EnumeratorName{physics::QueryEngine::ABSTRACTION, "ABSTRACTION"},
    };
};

template<>
struct EnumerationTraits<physics::ContactEventKind>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{physics::ContactEventKind::BEGIN, "BEGIN"},
        EnumeratorName{physics::ContactEventKind::END, "END"},
        EnumeratorName{physics::ContactEventKind::HIT, "HIT"},
    };
};

template<>
struct EnumerationTraits<physics::JointEventKind>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{physics::JointEventKind::BROKEN, "BROKEN"},
    };
};

template<>
struct EnumerationTraits<physics::SleepEventKind>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{physics::SleepEventKind::FELL_ASLEEP, "FELL_ASLEEP"},
        EnumeratorName{physics::SleepEventKind::WOKE_UP, "WOKE_UP"},
    };
};

template<>
struct EnumerationTraits<physics::StepPhase>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{physics::StepPhase::EDITS, "EDITS"},
        EnumeratorName{physics::StepPhase::BROAD_PHASE, "BROAD_PHASE"},
        EnumeratorName{physics::StepPhase::NARROW_PHASE, "NARROW_PHASE"},
        EnumeratorName{physics::StepPhase::SOLVER, "SOLVER"},
        EnumeratorName{physics::StepPhase::SOFT_BODIES, "SOFT_BODIES"},
        EnumeratorName{physics::StepPhase::EVENTS, "EVENTS"},
        EnumeratorName{physics::StepPhase::WATER, "WATER"},
    };
};

template<>
struct EnumerationTraits<physics::WaterRegionMode>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{physics::WaterRegionMode::LAKE, "LAKE"},
        EnumeratorName{physics::WaterRegionMode::RIVER, "RIVER"},
    };
};

template<>
struct EnumerationTraits<physics::WaterBoundaryKind>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{physics::WaterBoundaryKind::INFLOW_DISCHARGE, "INFLOW_DISCHARGE"},
        EnumeratorName{physics::WaterBoundaryKind::INFLOW_LEVEL, "INFLOW_LEVEL"},
        EnumeratorName{physics::WaterBoundaryKind::OUTFLOW_LEVEL, "OUTFLOW_LEVEL"},
        EnumeratorName{physics::WaterBoundaryKind::OUTFLOW_FREE, "OUTFLOW_FREE"},
        EnumeratorName{physics::WaterBoundaryKind::WEIR, "WEIR"},
    };
};

template<>
struct EnumerationTraits<physics::WaterFlux>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{physics::WaterFlux::HLL, "HLL"},
        EnumeratorName{physics::WaterFlux::RUSANOV, "RUSANOV"},
    };
};

template<>
struct EnumerationTraits<physics::WaterDebugView>
{
    static constexpr bool IS_BITMASK = true;
    static constexpr std::array NAMES{
        EnumeratorName{physics::WaterDebugView::QUADTREE, "QUADTREE"},
        EnumeratorName{physics::WaterDebugView::LOD_LEVELS, "LOD_LEVELS"},
        EnumeratorName{physics::WaterDebugView::LOD_SEAMS, "LOD_SEAMS"},
        EnumeratorName{physics::WaterDebugView::LOD_REFINEMENT_TRIGGERS, "LOD_REFINEMENT_TRIGGERS"},
        EnumeratorName{physics::WaterDebugView::TILE_ACTIVITY, "TILE_ACTIVITY"},
        EnumeratorName{physics::WaterDebugView::OBSTACLE_FLAGS, "OBSTACLE_FLAGS"},
        EnumeratorName{physics::WaterDebugView::POROSITY, "POROSITY"},
        EnumeratorName{physics::WaterDebugView::FORM_DRAG, "FORM_DRAG"},
        EnumeratorName{physics::WaterDebugView::VERTICAL_OVERLAP, "VERTICAL_OVERLAP"},
        EnumeratorName{physics::WaterDebugView::FLOOD_ENVELOPE, "FLOOD_ENVELOPE"},
        EnumeratorName{physics::WaterDebugView::HEIGHT, "HEIGHT"},
        EnumeratorName{physics::WaterDebugView::SURFACE, "SURFACE"},
        EnumeratorName{physics::WaterDebugView::VELOCITY, "VELOCITY"},
        EnumeratorName{physics::WaterDebugView::FROUDE, "FROUDE"},
        EnumeratorName{physics::WaterDebugView::WET_DRY, "WET_DRY"},
        EnumeratorName{physics::WaterDebugView::BOUNDARY_CONDITIONS, "BOUNDARY_CONDITIONS"},
        EnumeratorName{physics::WaterDebugView::CFL, "CFL"},
        EnumeratorName{physics::WaterDebugView::BUOYANCY_FORCES, "BUOYANCY_FORCES"},
        EnumeratorName{physics::WaterDebugView::SUBMERGED_VOLUME, "SUBMERGED_VOLUME"},
        EnumeratorName{physics::WaterDebugView::BODY_SOURCES, "BODY_SOURCES"},
        EnumeratorName{physics::WaterDebugView::ADDED_MASS, "ADDED_MASS"},
        EnumeratorName{physics::WaterDebugView::MASS_CONSERVATION, "MASS_CONSERVATION"},
        EnumeratorName{physics::WaterDebugView::LEVEL_SEAM_FLUX, "LEVEL_SEAM_FLUX"},
        EnumeratorName{physics::WaterDebugView::WELL_BALANCED_RESIDUAL, "WELL_BALANCED_RESIDUAL"},
        EnumeratorName{physics::WaterDebugView::NAN_OVERLAY, "NAN_OVERLAY"},
        EnumeratorName{physics::WaterDebugView::RIPPLES, "RIPPLES"},
    };
};

template<>
struct EnumerationTraits<physics::WaterCellClass>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{physics::WaterCellClass::DRY, "DRY"},
        EnumeratorName{physics::WaterCellClass::WET, "WET"},
        EnumeratorName{physics::WaterCellClass::SUBMERGED, "SUBMERGED"},
        EnumeratorName{physics::WaterCellClass::PIERCED, "PIERCED"},
        EnumeratorName{physics::WaterCellClass::NARROWED, "NARROWED"},
    };
};

template<>
struct EnumerationTraits<physics::SoftBodyConstraintKind>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{physics::SoftBodyConstraintKind::STRETCH, "STRETCH"},
        EnumeratorName{physics::SoftBodyConstraintKind::SHEAR, "SHEAR"},
        EnumeratorName{physics::SoftBodyConstraintKind::BENDING, "BENDING"},
        EnumeratorName{physics::SoftBodyConstraintKind::VOLUME, "VOLUME"},
        EnumeratorName{physics::SoftBodyConstraintKind::DIHEDRAL, "DIHEDRAL"},
        EnumeratorName{physics::SoftBodyConstraintKind::TETHER, "TETHER"},
    };
};

template<>
struct EnumerationTraits<physics::AxisPlane>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{physics::AxisPlane::XY, "XY"},
        EnumeratorName{physics::AxisPlane::XZ, "XZ"},
        EnumeratorName{physics::AxisPlane::YZ, "YZ"},
    };
};

template<>
struct EnumerationTraits<physics::MotionLock>
{
    static constexpr bool IS_BITMASK = true;
    static constexpr std::array NAMES{
        EnumeratorName{physics::MotionLock::LINEAR_X, "LINEAR_X"},
        EnumeratorName{physics::MotionLock::LINEAR_Y, "LINEAR_Y"},
        EnumeratorName{physics::MotionLock::LINEAR_Z, "LINEAR_Z"},
        EnumeratorName{physics::MotionLock::ANGULAR_X, "ANGULAR_X"},
        EnumeratorName{physics::MotionLock::ANGULAR_Y, "ANGULAR_Y"},
        EnumeratorName{physics::MotionLock::ANGULAR_Z, "ANGULAR_Z"},
    };
};

template<>
struct EnumerationTraits<physics::LayerMask>
{
    static constexpr bool IS_BITMASK = true;
    static constexpr std::array NAMES{
        EnumeratorName{physics::LayerMask::LAYER_0, "LAYER_0"},
        EnumeratorName{physics::LayerMask::LAYER_1, "LAYER_1"},
        EnumeratorName{physics::LayerMask::LAYER_2, "LAYER_2"},
        EnumeratorName{physics::LayerMask::LAYER_3, "LAYER_3"},
        EnumeratorName{physics::LayerMask::LAYER_4, "LAYER_4"},
        EnumeratorName{physics::LayerMask::LAYER_5, "LAYER_5"},
        EnumeratorName{physics::LayerMask::LAYER_6, "LAYER_6"},
        EnumeratorName{physics::LayerMask::LAYER_7, "LAYER_7"},
        EnumeratorName{physics::LayerMask::LAYER_8, "LAYER_8"},
        EnumeratorName{physics::LayerMask::LAYER_9, "LAYER_9"},
        EnumeratorName{physics::LayerMask::LAYER_10, "LAYER_10"},
        EnumeratorName{physics::LayerMask::LAYER_11, "LAYER_11"},
        EnumeratorName{physics::LayerMask::LAYER_12, "LAYER_12"},
        EnumeratorName{physics::LayerMask::LAYER_13, "LAYER_13"},
        EnumeratorName{physics::LayerMask::LAYER_14, "LAYER_14"},
        EnumeratorName{physics::LayerMask::LAYER_15, "LAYER_15"},
        EnumeratorName{physics::LayerMask::LAYER_16, "LAYER_16"},
        EnumeratorName{physics::LayerMask::LAYER_17, "LAYER_17"},
        EnumeratorName{physics::LayerMask::LAYER_18, "LAYER_18"},
        EnumeratorName{physics::LayerMask::LAYER_19, "LAYER_19"},
        EnumeratorName{physics::LayerMask::LAYER_20, "LAYER_20"},
        EnumeratorName{physics::LayerMask::LAYER_21, "LAYER_21"},
        EnumeratorName{physics::LayerMask::LAYER_22, "LAYER_22"},
        EnumeratorName{physics::LayerMask::LAYER_23, "LAYER_23"},
        EnumeratorName{physics::LayerMask::LAYER_24, "LAYER_24"},
        EnumeratorName{physics::LayerMask::LAYER_25, "LAYER_25"},
        EnumeratorName{physics::LayerMask::LAYER_26, "LAYER_26"},
        EnumeratorName{physics::LayerMask::LAYER_27, "LAYER_27"},
        EnumeratorName{physics::LayerMask::LAYER_28, "LAYER_28"},
        EnumeratorName{physics::LayerMask::LAYER_29, "LAYER_29"},
        EnumeratorName{physics::LayerMask::LAYER_30, "LAYER_30"},
        EnumeratorName{physics::LayerMask::LAYER_31, "LAYER_31"},
        EnumeratorName{physics::LayerMask::LAYER_32, "LAYER_32"},
        EnumeratorName{physics::LayerMask::LAYER_33, "LAYER_33"},
        EnumeratorName{physics::LayerMask::LAYER_34, "LAYER_34"},
        EnumeratorName{physics::LayerMask::LAYER_35, "LAYER_35"},
        EnumeratorName{physics::LayerMask::LAYER_36, "LAYER_36"},
        EnumeratorName{physics::LayerMask::LAYER_37, "LAYER_37"},
        EnumeratorName{physics::LayerMask::LAYER_38, "LAYER_38"},
        EnumeratorName{physics::LayerMask::LAYER_39, "LAYER_39"},
        EnumeratorName{physics::LayerMask::LAYER_40, "LAYER_40"},
        EnumeratorName{physics::LayerMask::LAYER_41, "LAYER_41"},
        EnumeratorName{physics::LayerMask::LAYER_42, "LAYER_42"},
        EnumeratorName{physics::LayerMask::LAYER_43, "LAYER_43"},
        EnumeratorName{physics::LayerMask::LAYER_44, "LAYER_44"},
        EnumeratorName{physics::LayerMask::LAYER_45, "LAYER_45"},
        EnumeratorName{physics::LayerMask::LAYER_46, "LAYER_46"},
        EnumeratorName{physics::LayerMask::LAYER_47, "LAYER_47"},
        EnumeratorName{physics::LayerMask::LAYER_48, "LAYER_48"},
        EnumeratorName{physics::LayerMask::LAYER_49, "LAYER_49"},
        EnumeratorName{physics::LayerMask::LAYER_50, "LAYER_50"},
        EnumeratorName{physics::LayerMask::LAYER_51, "LAYER_51"},
        EnumeratorName{physics::LayerMask::LAYER_52, "LAYER_52"},
        EnumeratorName{physics::LayerMask::LAYER_53, "LAYER_53"},
        EnumeratorName{physics::LayerMask::LAYER_54, "LAYER_54"},
        EnumeratorName{physics::LayerMask::LAYER_55, "LAYER_55"},
        EnumeratorName{physics::LayerMask::LAYER_56, "LAYER_56"},
        EnumeratorName{physics::LayerMask::LAYER_57, "LAYER_57"},
        EnumeratorName{physics::LayerMask::LAYER_58, "LAYER_58"},
        EnumeratorName{physics::LayerMask::LAYER_59, "LAYER_59"},
        EnumeratorName{physics::LayerMask::LAYER_60, "LAYER_60"},
        EnumeratorName{physics::LayerMask::LAYER_61, "LAYER_61"},
        EnumeratorName{physics::LayerMask::LAYER_62, "LAYER_62"},
        EnumeratorName{physics::LayerMask::LAYER_63, "LAYER_63"},
    };
};

template<>
struct EnumerationTraits<camera::CameraBackendKind>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::string_view BACKEND_LIBRARY = "gfx::camera"; ///< Errors name these "gfx::camera::<NAME>".
    static constexpr std::array NAMES{
        EnumeratorName{camera::CameraBackendKind::STANDARD, "STANDARD"},
        EnumeratorName{camera::CameraBackendKind::CUSTOM, "CUSTOM"},
    };
};

template<>
struct EnumerationTraits<camera::CameraProjectionKind>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{camera::CameraProjectionKind::PERSPECTIVE, "PERSPECTIVE"},
        EnumeratorName{camera::CameraProjectionKind::ORTHOGRAPHIC, "ORTHOGRAPHIC"},
    };
};

template<>
struct EnumerationTraits<camera::CameraControllerKind>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{camera::CameraControllerKind::FREE_FLY, "FREE_FLY"},
        EnumeratorName{camera::CameraControllerKind::FIRST_PERSON, "FIRST_PERSON"},
        EnumeratorName{camera::CameraControllerKind::ORBIT, "ORBIT"},
    };
};

template<>
struct EnumerationTraits<camera::NormalizedDeviceYAxis>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{camera::NormalizedDeviceYAxis::UP, "UP"},
        EnumeratorName{camera::NormalizedDeviceYAxis::DOWN, "DOWN"},
    };
};

template<>
struct EnumerationTraits<camera::ReferenceFrame>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{camera::ReferenceFrame::WORLD, "WORLD"},
        EnumeratorName{camera::ReferenceFrame::LOCAL, "LOCAL"},
    };
};

} // namespace gfx

namespace gfx::enumeration_verification
{

static_assert(verify<physics::PhysicsBackendKind>(), "EnumerationTraits<physics::PhysicsBackendKind>::NAMES is out of sync with the enumeration");
static_assert(verify<physics::GpuVariantChoice>(), "EnumerationTraits<physics::GpuVariantChoice>::NAMES is out of sync with the enumeration");
static_assert(verify<physics::GpuBodyFlag>(), "EnumerationTraits<physics::GpuBodyFlag>::NAMES is out of sync with the enumeration");
static_assert(verify<physics::GpuSolverMode>(), "EnumerationTraits<physics::GpuSolverMode>::NAMES is out of sync with the enumeration");
static_assert(verify<physics::GpuJointPartKind>(), "EnumerationTraits<physics::GpuJointPartKind>::NAMES is out of sync with the enumeration");
static_assert(verify<physics::GpuJointFlag>(), "EnumerationTraits<physics::GpuJointFlag>::NAMES is out of sync with the enumeration");
static_assert(verify<physics::GpuBvhLayout>(), "EnumerationTraits<physics::GpuBvhLayout>::NAMES is out of sync with the enumeration");
static_assert(verify<physics::GpuBvhFlag>(), "EnumerationTraits<physics::GpuBvhFlag>::NAMES is out of sync with the enumeration");
static_assert(verify<physics::GpuOptimization>(), "EnumerationTraits<physics::GpuOptimization>::NAMES is out of sync with the enumeration");
static_assert(verify<physics::PhysicsSubsystem>(), "EnumerationTraits<physics::PhysicsSubsystem>::NAMES is out of sync with the enumeration");
static_assert(verify<physics::PhysicsCapability>(), "EnumerationTraits<physics::PhysicsCapability>::NAMES is out of sync with the enumeration");
static_assert(verify<physics::BodyKind>(), "EnumerationTraits<physics::BodyKind>::NAMES is out of sync with the enumeration");
static_assert(verify<physics::ShapeKind>(), "EnumerationTraits<physics::ShapeKind>::NAMES is out of sync with the enumeration");
static_assert(verify<physics::JointKind>(), "EnumerationTraits<physics::JointKind>::NAMES is out of sync with the enumeration");
static_assert(verify<physics::DistanceMode>(), "EnumerationTraits<physics::DistanceMode>::NAMES is out of sync with the enumeration");
static_assert(verify<physics::ConstraintKind>(), "EnumerationTraits<physics::ConstraintKind>::NAMES is out of sync with the enumeration");
static_assert(verify<physics::ConstraintRowKind>(), "EnumerationTraits<physics::ConstraintRowKind>::NAMES is out of sync with the enumeration");
static_assert(verify<physics::SolverKind>(), "EnumerationTraits<physics::SolverKind>::NAMES is out of sync with the enumeration");
static_assert(verify<physics::IntegratorKind>(), "EnumerationTraits<physics::IntegratorKind>::NAMES is out of sync with the enumeration");
static_assert(verify<physics::SpatialStructureKind>(), "EnumerationTraits<physics::SpatialStructureKind>::NAMES is out of sync with the enumeration");
static_assert(verify<physics::BroadPhaseKind>(), "EnumerationTraits<physics::BroadPhaseKind>::NAMES is out of sync with the enumeration");
static_assert(verify<physics::NarrowPhaseKind>(), "EnumerationTraits<physics::NarrowPhaseKind>::NAMES is out of sync with the enumeration");
static_assert(verify<physics::MotionQuality>(), "EnumerationTraits<physics::MotionQuality>::NAMES is out of sync with the enumeration");
static_assert(verify<physics::TriggerEventKind>(), "EnumerationTraits<physics::TriggerEventKind>::NAMES is out of sync with the enumeration");
static_assert(verify<physics::QueryFailureKind>(), "EnumerationTraits<physics::QueryFailureKind>::NAMES is out of sync with the enumeration");
static_assert(verify<physics::FrustumIntersection>(), "EnumerationTraits<physics::FrustumIntersection>::NAMES is out of sync with the enumeration");
static_assert(verify<physics::FrustumPlane>(), "EnumerationTraits<physics::FrustumPlane>::NAMES is out of sync with the enumeration");
static_assert(verify<physics::PlaneSide>(), "EnumerationTraits<physics::PlaneSide>::NAMES is out of sync with the enumeration");
static_assert(verify<physics::DepthRange>(), "EnumerationTraits<physics::DepthRange>::NAMES is out of sync with the enumeration");
static_assert(verify<physics::GjkStatus>(), "EnumerationTraits<physics::GjkStatus>::NAMES is out of sync with the enumeration");
static_assert(verify<physics::EpaStatus>(), "EnumerationTraits<physics::EpaStatus>::NAMES is out of sync with the enumeration");
static_assert(verify<physics::ContactAlgorithm>(), "EnumerationTraits<physics::ContactAlgorithm>::NAMES is out of sync with the enumeration");
static_assert(verify<physics::JointAxis>(), "EnumerationTraits<physics::JointAxis>::NAMES is out of sync with the enumeration");
static_assert(verify<physics::AxisMotion>(), "EnumerationTraits<physics::AxisMotion>::NAMES is out of sync with the enumeration");
static_assert(verify<physics::QueryEngine>(), "EnumerationTraits<physics::QueryEngine>::NAMES is out of sync with the enumeration");
static_assert(verify<physics::ContactEventKind>(), "EnumerationTraits<physics::ContactEventKind>::NAMES is out of sync with the enumeration");
static_assert(verify<physics::JointEventKind>(), "EnumerationTraits<physics::JointEventKind>::NAMES is out of sync with the enumeration");
static_assert(verify<physics::SleepEventKind>(), "EnumerationTraits<physics::SleepEventKind>::NAMES is out of sync with the enumeration");
static_assert(verify<physics::StepPhase>(), "EnumerationTraits<physics::StepPhase>::NAMES is out of sync with the enumeration");
static_assert(verify<physics::WaterRegionMode>(), "EnumerationTraits<physics::WaterRegionMode>::NAMES is out of sync with the enumeration");
static_assert(verify<physics::WaterBoundaryKind>(), "EnumerationTraits<physics::WaterBoundaryKind>::NAMES is out of sync with the enumeration");
static_assert(verify<physics::WaterFlux>(), "EnumerationTraits<physics::WaterFlux>::NAMES is out of sync with the enumeration");
static_assert(verify<physics::WaterDebugView>(), "EnumerationTraits<physics::WaterDebugView>::NAMES is out of sync with the enumeration");
static_assert(verify<physics::WaterCellClass>(), "EnumerationTraits<physics::WaterCellClass>::NAMES is out of sync with the enumeration");
static_assert(verify<physics::SoftBodyConstraintKind>(), "EnumerationTraits<physics::SoftBodyConstraintKind>::NAMES is out of sync with the enumeration");
static_assert(verify<physics::AxisPlane>(), "EnumerationTraits<physics::AxisPlane>::NAMES is out of sync with the enumeration");
static_assert(verify<physics::MotionLock>(), "EnumerationTraits<physics::MotionLock>::NAMES is out of sync with the enumeration");
static_assert(verify<physics::LayerMask>(), "EnumerationTraits<physics::LayerMask>::NAMES is out of sync with the enumeration");
static_assert(verify<camera::CameraBackendKind>(), "EnumerationTraits<camera::CameraBackendKind>::NAMES is out of sync with the enumeration");
static_assert(verify<camera::CameraProjectionKind>(), "EnumerationTraits<camera::CameraProjectionKind>::NAMES is out of sync with the enumeration");
static_assert(verify<camera::CameraControllerKind>(), "EnumerationTraits<camera::CameraControllerKind>::NAMES is out of sync with the enumeration");
static_assert(verify<camera::NormalizedDeviceYAxis>(), "EnumerationTraits<camera::NormalizedDeviceYAxis>::NAMES is out of sync with the enumeration");
static_assert(verify<camera::ReferenceFrame>(), "EnumerationTraits<camera::ReferenceFrame>::NAMES is out of sync with the enumeration");

} // namespace gfx::enumeration_verification
