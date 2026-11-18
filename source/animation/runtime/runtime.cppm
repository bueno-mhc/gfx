/// @file runtime.cppm
/// @brief The animation runtime's data and its CPU algorithms: joint transforms and SoA groups (:transform), skeletons
///        (:skeleton), poses, masks and local-to-model (:pose). Later phases add clips, sampling, blending and skinning.
///        Depends on core only (and the profiler): no graphics, no physics.
export module gfx.animation.runtime;

export import :transform;
export import :skeleton;
export import :pose;
