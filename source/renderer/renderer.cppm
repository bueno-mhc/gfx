/// @file renderer.cppm
/// @brief The renderer (docs/render-design.md, `import gfx.renderer;`): a GPU-driven renderer on the render graph. A Scene holds
///        meshes, materials and instances; views look at it; each frame the Renderer declares its passes on the application's
///        graph: GPU scene uploads, culling (frustum, two-phase occlusion), a visibility buffer, a resolve into a thin G-buffer and
///        the shaded color or a debug view, and an output pass.
///
/// It depends on the graphics library, the render graph and the camera library only (checked by gfx_require_decoupled and an
/// import scan); assets, physics, animation, water and the UI reach it through bridges (R13).
export module gfx.renderer;

export import gfx.renderer.enums;
export import gfx.renderer.handles;
export import gfx.renderer.errors;
export import :records;
export import :culling;
export import :scene;
export import :views;
