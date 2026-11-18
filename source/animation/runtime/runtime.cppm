/// @file runtime.cppm
/// @brief The animation runtime's data and its CPU algorithms: joint transforms and SoA groups (:transform), skeletons
///        (:skeleton), poses, masks and local-to-model (:pose), clips and their sampling, root motion (:clip), blending
///        (:blending), events (:events), skins, meshes and CPU skinning (:skinning). Depends on core only (and the
///        profiler): no graphics, no physics.
export module gfx.animation.runtime;

export import :transform;
export import :skeleton;
export import :pose;
export import :clip;
export import :blending;
export import :events;
export import :skinning;
