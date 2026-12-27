/// @file handles.cppm
/// @brief The renderer's typed handles: MeshHandle, MaterialHandle, InstanceHandle, LightHandle, IesProfileHandle, ReflectionProbeHandle and ViewHandle
///        name what a Scene or a
///        Renderer made. Each is a gfx::Handle (a slot index and a generation, null by default); only the renderer creates
///        them, handles of different kinds do not mix, and a handle whose object was removed is refused with a descriptive
///        error.
export module gfx.renderer.handles;

import std;
export import gfx.core.handles;

export namespace gfx::renderer
{

/// @brief Tag of MeshHandle.
struct MeshTag
{
    static constexpr std::string_view NAME = "Mesh";
};

/// @brief Tag of MaterialHandle.
struct MaterialTag
{
    static constexpr std::string_view NAME = "Material";
};

/// @brief Tag of InstanceHandle.
struct InstanceTag
{
    static constexpr std::string_view NAME = "Instance";
};

/// @brief Tag of ViewHandle.
struct ViewTag
{
    static constexpr std::string_view NAME = "View";
};

/// @brief Tag of LightHandle.
struct LightTag
{
    static constexpr std::string_view NAME = "Light";
};

/// @brief Tag of IesProfileHandle.
struct IesProfileTag
{
    static constexpr std::string_view NAME = "IesProfile";
};

/// @brief Tag of ReflectionProbeHandle.
struct ReflectionProbeTag
{
    static constexpr std::string_view NAME = "ReflectionProbe";
};

/// @brief Tag of ProbeVolumeHandle.
struct ProbeVolumeTag
{
    static constexpr std::string_view NAME = "ProbeVolume";
};

/// @brief Tag of GradingLutHandle.
struct GradingLutTag
{
    static constexpr std::string_view NAME = "GradingLut";
};

/// @brief Tag of RuntimeTextureHandle.
struct RuntimeTextureTag
{
    static constexpr std::string_view NAME = "RuntimeTexture";
};

/// @brief Geometry in the renderer's pool: vertices, triangles and bounds.
using MeshHandle = Handle<MeshTag>;

/// @brief A surface's appearance.
using MaterialHandle = Handle<MaterialTag>;

/// @brief A mesh drawn with a material at a place of the world.
using InstanceHandle = Handle<InstanceTag>;

/// @brief A camera and what the renderer draws for it.
using ViewHandle = Handle<ViewTag>;

/// @brief A light of the scene.
using LightHandle = Handle<LightTag>;

/// @brief A photometric profile (an IES file's intensity distribution) lights may use.
using IesProfileHandle = Handle<IesProfileTag>;

/// @brief A reflection probe: the surroundings captured at a point, lighting the reflections inside a box.
using ReflectionProbeHandle = Handle<ReflectionProbeTag>;
using ProbeVolumeHandle = Handle<ProbeVolumeTag>;

/// @brief A grading LUT views may grade their colors with (Scene::add_grading_lut()).
using GradingLutHandle = Handle<GradingLutTag>;

/// @brief A runtime virtual texture: tiles rendered on the GPU when views sample them (Renderer::add_runtime_texture()).
using RuntimeTextureHandle = Handle<RuntimeTextureTag>;

/// @brief Any handle of the renderer.
template<class Type>
concept RendererHandle = std::same_as<Type, MeshHandle> || std::same_as<Type, MaterialHandle> || std::same_as<Type, InstanceHandle> ||
                         std::same_as<Type, ViewHandle> || std::same_as<Type, LightHandle> || std::same_as<Type, IesProfileHandle> ||
                         std::same_as<Type, ReflectionProbeHandle> || std::same_as<Type, ProbeVolumeHandle> ||
                         std::same_as<Type, RuntimeTextureHandle> || std::same_as<Type, GradingLutHandle>;

} // namespace gfx::renderer

// Every renderer handle instantiated here, once, so that the modules using them share these instantiations (GCC 16 fails to
// merge a handle instantiated by several modules: §6.13 of the project memory).
template class gfx::Handle<gfx::renderer::MeshTag>;
template class gfx::Handle<gfx::renderer::MaterialTag>;
template class gfx::Handle<gfx::renderer::InstanceTag>;
template class gfx::Handle<gfx::renderer::ViewTag>;
template class gfx::Handle<gfx::renderer::LightTag>;
template class gfx::Handle<gfx::renderer::IesProfileTag>;
template class gfx::Handle<gfx::renderer::ReflectionProbeTag>;
template class gfx::Handle<gfx::renderer::ProbeVolumeTag>;
template class gfx::Handle<gfx::renderer::RuntimeTextureTag>;
template class gfx::Handle<gfx::renderer::GradingLutTag>;
