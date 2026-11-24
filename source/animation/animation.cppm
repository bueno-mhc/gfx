/// @file animation.cppm
/// @brief The gfx animation runtime (`import gfx.animation;`): enumerations and constants, handles and identifiers, errors,
///        the runtime's data and CPU algorithms (joint transforms, skeletons, poses, masks), and the `.gfxanim` format.
///        Depends on gfx.core only (math, handles, errors, jobs, log) and the profiler: no graphics, no physics. Design
///        and plan: docs/animation-design.md; format: docs/animation-format.md.
export module gfx.animation;

export import gfx.core;
export import gfx.core.math;
export import gfx.core.jobs;
export import gfx.core.log;
export import gfx.animation.enums;
export import gfx.animation.handles;
export import gfx.animation.errors;
export import gfx.animation.runtime;
export import gfx.animation.format;
export import gfx.animation.graph;
export import gfx.animation.system;
export import gfx.animation.inverse_kinematics;
export import gfx.animation.procedural;
