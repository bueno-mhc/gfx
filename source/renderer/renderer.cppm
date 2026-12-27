/// @file renderer.cppm
/// @brief The renderer (docs/render-design.md, `import gfx.renderer;`): a GPU-driven renderer on the render graph. A Scene holds
///        meshes, materials, instances, lights and photometric profiles; views look at it; each frame the Renderer declares its
///        passes on the application's graph: GPU scene uploads, culling (frustum, two-phase occlusion), a visibility buffer, the
///        lights' clusters, a resolve into a thin G-buffer that classifies tiles by shading model, one shading dispatch per model
///        (metallic-roughness, unlit, background) or a debug view, and an output pass. A scene's sky adds a physical atmosphere
///        (its tables, a sky-view table and an aerial perspective volume per view), image-based lighting from the environment
///        captured around the first view, and reflection probes captured from six views each.
///
/// It depends on the graphics library, the render graph and the camera library only (checked by gfx_require_decoupled and an
/// import scan); assets, physics, animation, water and the UI reach it through bridges (R13).
export module gfx.renderer;

export import gfx.renderer.enums;
export import gfx.renderer.handles;
export import gfx.renderer.errors;
export import gfx.renderer.records;
export import :culling;
export import :ies;
export import :shading;
export import :atmosphere;
export import :environment;
export import :shadowing;
export import :runtime_textures;
export import :screen_space;
export import :post;
export import :tracing;
export import :probes;
export import :scene;
export import :views;
