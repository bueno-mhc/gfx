/// @file assets.cppm
/// @brief `import gfx.assets;` — the asset manager: one loading path for every asset type, typed generation-checked handles,
///        requests that never block the caller, placeholders until data arrives. Design and plan:
///        docs/asset-manager-design.md. This module re-exports core (handles, errors, the job scheduler a manager runs on)
///        and every module of the runtime.
export module gfx.assets;

export import gfx.core;
export import gfx.core.jobs;
export import gfx.assets.enums;
export import gfx.assets.handles;
export import gfx.assets.errors;
export import gfx.assets.foundation;
export import gfx.assets.core;
export import gfx.assets.storage;
export import gfx.assets.types;
export import gfx.assets.virtual_texture;
export import gfx.assets.geometry;
export import gfx.assets.world;
