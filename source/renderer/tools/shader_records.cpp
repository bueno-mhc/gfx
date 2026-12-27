// gfx_renderer_shader_records — writes the GLSL of the renderer's GPU records and of the constants its shaders use
// (docs/render-design.md A25): the build runs it to make gfx/renderer/records.glsl from the C++ descriptions (gfx.renderer.records)
// and constants (gfx.renderer.enums), which gfx/renderer/scene.glsl includes. The file is rewritten only when its text changes.
//
//   gfx_renderer_shader_records <output directory>
import std;
import gfx.renderer.records;

namespace
{

using namespace gfx;
using namespace gfx::renderer;

/// Writes @p text to @p path unless it already holds it: false on failure.
auto
write_if_changed(const std::filesystem::path& path,
                 std::string_view text) -> bool
{
    {
        std::ifstream existing{path, std::ios::binary};
        if (existing)
        {
            const std::string held{std::istreambuf_iterator<char>{existing}, std::istreambuf_iterator<char>{}};
            if (held == text)
            {
                return true;
            }
        }
    }
    std::error_code error;
    std::filesystem::create_directories(path.parent_path(), error);
    std::ofstream file{path, std::ios::binary | std::ios::trunc};
    file.write(text.data(), static_cast<std::streamsize>(text.size()));
    return static_cast<bool>(file);
}

/// A #define of an unsigned constant.
void
define(std::string& text,
       std::string_view name,
       std::uint32_t value)
{
    std::format_to(std::back_inserter(text), "#define {} {}u\n", name, value);
}

/// A #define of a floating-point constant (shortest decimal that reads back to the same float).
void
define(std::string& text,
       std::string_view name,
       double value)
{
    std::format_to(std::back_inserter(text), "#define {} {}\n", name, static_cast<float>(value));
}

/// A #define per enumerator of @p Enumeration, named PREFIX_ENUMERATOR (bitmask enumerations: their bit values).
template<class Enumeration>
void
define_enumerators(std::string& text,
                   std::string_view prefix)
{
    std::format_to(std::back_inserter(text), "\n// {}\n", prefix);
    for (const auto& enumerator : EnumerationTraits<Enumeration>::NAMES)
    {
        std::format_to(std::back_inserter(text), "#define {}_{} {}u\n", prefix, enumerator.name,
                       static_cast<std::uint32_t>(std::to_underlying(enumerator.value)));
    }
}

[[nodiscard]] auto
records_glsl() -> std::string
{
    std::string text = "// Written by gfx_renderer_shader_records from gfx.renderer.records and gfx.renderer.enums: do not edit.\n"
                       "// Define GFX_RENDERER_WORD(source, word) before including it (gfx/renderer/scene.glsl does).\n"
                       "#ifndef GFX_RENDERER_RECORDS_GLSL\n#define GFX_RENDERER_RECORDS_GLSL\n\n";
    for (const auto& [name, value] : std::array<std::pair<std::string_view, std::uint32_t>, 144>{{
             {"RENDERER_VERTEX_WORDS", RENDERER_VERTEX_WORDS},
             {"RENDERER_MESH_WORDS", RENDERER_MESH_WORDS},
             {"RENDERER_MATERIAL_WORDS", RENDERER_MATERIAL_WORDS},
             {"RENDERER_TEXTURE_SLOT_WORDS", RENDERER_TEXTURE_SLOT_WORDS},
             {"RENDERER_MATERIAL_TEXTURES_WORD", RENDERER_MATERIAL_TEXTURES_WORD},
             {"RENDERER_MATERIAL_EXTENSION_WORD", RENDERER_MATERIAL_EXTENSION_WORD},
             {"RENDERER_MATERIAL_EXTENSION_TEXTURES_WORD", RENDERER_MATERIAL_EXTENSION_TEXTURES_WORD},
             {"RENDERER_INSTANCE_WORDS", RENDERER_INSTANCE_WORDS},
             {"RENDERER_VIEW_WORDS", RENDERER_VIEW_WORDS},
             {"RENDERER_LIGHT_WORDS", RENDERER_LIGHT_WORDS},
             {"RENDERER_DRAW_WORDS", RENDERER_DRAW_WORDS},
             {"RENDERER_DRAW_LISTS", RENDERER_DRAW_LISTS},
             {"RENDERER_COUNTER_WORDS", RENDERER_COUNTER_WORDS},
             {"RENDERER_LIST_COUNTERS", RENDERER_LIST_COUNTERS},
             {"RENDERER_TRANSPARENT_LISTS", RENDERER_TRANSPARENT_LISTS},
             {"RENDERER_TRANSPARENT_LIST_COUNTERS", RENDERER_TRANSPARENT_LIST_COUNTERS},
             {"RENDERER_MAXIMUM_TRANSPARENCY_LAYERS", RENDERER_MAXIMUM_TRANSPARENCY_LAYERS},
             {"RENDERER_GEOMETRY_CLUSTER_WORDS", RENDERER_GEOMETRY_CLUSTER_WORDS},
             {"RENDERER_CANDIDATE_HEADER_WORDS", RENDERER_CANDIDATE_HEADER_WORDS},
             {"RENDERER_GEOMETRY_LIST_HEADER_WORDS", RENDERER_GEOMETRY_LIST_HEADER_WORDS},
             {"RENDERER_GEOMETRY_RETRY_HEADER_WORDS", RENDERER_GEOMETRY_RETRY_HEADER_WORDS},
             {"RENDERER_GEOMETRY_DRAW_HEADER_WORDS", RENDERER_GEOMETRY_DRAW_HEADER_WORDS},
             {"RENDERER_GEOMETRY_MESH_TASKS_WORD", RENDERER_GEOMETRY_MESH_TASKS_WORD},
             {"RENDERER_GEOMETRY_SOFTWARE_WORD", RENDERER_GEOMETRY_SOFTWARE_WORD},
             {"RENDERER_MAXIMUM_SOFTWARE_CLUSTERS", RENDERER_MAXIMUM_SOFTWARE_CLUSTERS},
             {"RENDERER_VIRTUAL_TEXTURE_TABLE_HEADER_WORDS", RENDERER_VIRTUAL_TEXTURE_TABLE_HEADER_WORDS},
             {"RENDERER_VIRTUAL_TEXTURE_POOL_WORDS", RENDERER_VIRTUAL_TEXTURE_POOL_WORDS},
             {"RENDERER_VIRTUAL_TEXTURE_POOL_IMAGES_WORD", RENDERER_VIRTUAL_TEXTURE_POOL_IMAGES_WORD},
             {"RENDERER_VIRTUAL_TEXTURE_RECORD_WORDS", RENDERER_VIRTUAL_TEXTURE_RECORD_WORDS},
             {"RENDERER_VIRTUAL_TEXTURE_LEVELS_WORD", RENDERER_VIRTUAL_TEXTURE_LEVELS_WORD},
             {"RENDERER_VIRTUAL_TEXTURE_BORDER", RENDERER_VIRTUAL_TEXTURE_BORDER},
             {"RENDERER_VIRTUAL_PAGE_VALID", RENDERER_VIRTUAL_PAGE_VALID},
             {"RENDERER_VIRTUAL_PAGE_LEVEL_SHIFT", RENDERER_VIRTUAL_PAGE_LEVEL_SHIFT},
             {"RENDERER_VIRTUAL_PAGE_SLOT_MASK", RENDERER_VIRTUAL_PAGE_SLOT_MASK},
             {"RENDERER_VIRTUAL_TEXTURE_ADDRESS_WRAP", RENDERER_VIRTUAL_TEXTURE_ADDRESS_WRAP},
             {"RENDERER_FEEDBACK_HEADER_WORDS", RENDERER_FEEDBACK_HEADER_WORDS},
             {"RENDERER_FEEDBACK_GEOMETRY_TAG", RENDERER_FEEDBACK_GEOMETRY_TAG},
             {"RENDERER_TEXTURE_VIRTUAL", RENDERER_TEXTURE_VIRTUAL},
             {"RENDERER_VIRTUAL_TEXTURE_LAYER_SHIFT", RENDERER_VIRTUAL_TEXTURE_LAYER_SHIFT},
             {"RENDERER_VIRTUAL_TEXTURE_LAYERS", RENDERER_VIRTUAL_TEXTURE_LAYERS},
             {"RENDERER_MAXIMUM_VIRTUAL_TEXTURES", RENDERER_MAXIMUM_VIRTUAL_TEXTURES},
             {"RENDERER_MAXIMUM_ANISOTROPY", RENDERER_MAXIMUM_ANISOTROPY},
             {"RENDERER_ANISOTROPY_TOLERANCE_256THS", RENDERER_ANISOTROPY_TOLERANCE_256THS},
             {"RENDERER_FEEDBACK_PERIOD", RENDERER_FEEDBACK_PERIOD},
             {"RENDERER_TEXTURE_UDIM", RENDERER_TEXTURE_UDIM},
             {"RENDERER_UDIM_TABLE_HEADER_WORDS", RENDERER_UDIM_TABLE_HEADER_WORDS},
             {"RENDERER_UDIM_SET_WORDS", RENDERER_UDIM_SET_WORDS},
             {"RENDERER_TEXTURE_RUNTIME", RENDERER_TEXTURE_RUNTIME},
             {"RENDERER_MAXIMUM_CLUSTER_TRIANGLES", RENDERER_MAXIMUM_CLUSTER_TRIANGLES},
             {"RENDERER_VISIBILITY_GEOMETRY_BIT", RENDERER_VISIBILITY_GEOMETRY_BIT},
             {"GPU_MESH_VIRTUALIZED", GPU_MESH_VIRTUALIZED},
             {"RENDERER_CULLING_WORKGROUP", RENDERER_CULLING_WORKGROUP},
             {"RENDERER_IMAGE_WORKGROUP", RENDERER_IMAGE_WORKGROUP},
             {"RENDERER_OCCLUSION_TEXELS", RENDERER_OCCLUSION_TEXELS},
             {"RENDERER_DEBUG_DEPTH_LEVEL", RENDERER_DEBUG_DEPTH_LEVEL},
             {"RENDERER_DFG_SIZE", RENDERER_DFG_SIZE},
             {"RENDERER_DFG_SAMPLES", RENDERER_DFG_SAMPLES},
             {"RENDERER_SHEEN_ALBEDO_STEPS", RENDERER_SHEEN_ALBEDO_STEPS},
             {"RENDERER_CLUSTER_COLUMNS", RENDERER_CLUSTER_COLUMNS},
             {"RENDERER_CLUSTER_ROWS", RENDERER_CLUSTER_ROWS},
             {"RENDERER_CLUSTER_SLICES", RENDERER_CLUSTER_SLICES},
             {"RENDERER_CLUSTER_LIGHTS", RENDERER_CLUSTER_LIGHTS},
             {"RENDERER_CLUSTER_WORDS", RENDERER_CLUSTER_WORDS},
             {"RENDERER_LIGHT_WORKGROUP", RENDERER_LIGHT_WORKGROUP},
             {"RENDERER_SHADING_MODELS", RENDERER_SHADING_MODELS},
             {"RENDERER_TILE_HEADER_WORDS", RENDERER_TILE_HEADER_WORDS},
             {"IES_TABLE_VERTICAL", IES_TABLE_VERTICAL},
             {"IES_TABLE_HORIZONTAL", IES_TABLE_HORIZONTAL},
             {"NO_TEXTURE", NO_TEXTURE},
             {"NO_IES_PROFILE", NO_IES_PROFILE},
             {"RENDERER_EXPOSURE_BINS", RENDERER_EXPOSURE_BINS},
             {"RENDERER_EXPOSURE_WORDS", RENDERER_EXPOSURE_WORDS},
             {"RENDERER_ATMOSPHERE_WORDS", RENDERER_ATMOSPHERE_WORDS},
             {"RENDERER_TRANSMITTANCE_WIDTH", RENDERER_TRANSMITTANCE_WIDTH},
             {"RENDERER_TRANSMITTANCE_HEIGHT", RENDERER_TRANSMITTANCE_HEIGHT},
             {"RENDERER_TRANSMITTANCE_STEPS", RENDERER_TRANSMITTANCE_STEPS},
             {"RENDERER_MULTIPLE_SCATTERING_SIZE", RENDERER_MULTIPLE_SCATTERING_SIZE},
             {"RENDERER_MULTIPLE_SCATTERING_DIRECTION_SIDE", RENDERER_MULTIPLE_SCATTERING_DIRECTION_SIDE},
             {"RENDERER_MULTIPLE_SCATTERING_DIRECTIONS", RENDERER_MULTIPLE_SCATTERING_DIRECTIONS},
             {"RENDERER_MULTIPLE_SCATTERING_STEPS", RENDERER_MULTIPLE_SCATTERING_STEPS},
             {"RENDERER_SKY_VIEW_WIDTH", RENDERER_SKY_VIEW_WIDTH},
             {"RENDERER_SKY_VIEW_HEIGHT", RENDERER_SKY_VIEW_HEIGHT},
             {"RENDERER_SKY_VIEW_STEPS", RENDERER_SKY_VIEW_STEPS},
             {"RENDERER_AERIAL_PERSPECTIVE_SIZE", RENDERER_AERIAL_PERSPECTIVE_SIZE},
             {"RENDERER_AERIAL_PERSPECTIVE_SLICES", RENDERER_AERIAL_PERSPECTIVE_SLICES},
             {"RENDERER_AERIAL_PERSPECTIVE_SEGMENT_STEPS", RENDERER_AERIAL_PERSPECTIVE_SEGMENT_STEPS},
             {"RENDERER_ENVIRONMENT_SIZE", RENDERER_ENVIRONMENT_SIZE},
             {"RENDERER_ENVIRONMENT_LEVELS", RENDERER_ENVIRONMENT_LEVELS},
             {"RENDERER_SPECULAR_LEVELS", RENDERER_SPECULAR_LEVELS},
             {"RENDERER_PREFILTER_SAMPLES", RENDERER_PREFILTER_SAMPLES},
             {"RENDERER_IRRADIANCE_LEVEL", RENDERER_IRRADIANCE_LEVEL},
             {"RENDERER_SH_COEFFICIENTS", RENDERER_SH_COEFFICIENTS},
             {"RENDERER_IRRADIANCE_WORDS", RENDERER_IRRADIANCE_WORDS},
             {"RENDERER_IRRADIANCE_WORKGROUP", RENDERER_IRRADIANCE_WORKGROUP},
             {"RENDERER_REFLECTION_PROBE_SIZE", RENDERER_REFLECTION_PROBE_SIZE},
             {"RENDERER_REFLECTION_PROBE_LEVELS", RENDERER_REFLECTION_PROBE_LEVELS},
             {"RENDERER_REFLECTION_PROBE_WORDS", RENDERER_REFLECTION_PROBE_WORDS},
             {"NO_LIGHT", NO_LIGHT},
             {"GPU_SKY_ATMOSPHERE", GPU_SKY_ATMOSPHERE},
             {"GPU_SKY_AERIAL_PERSPECTIVE", GPU_SKY_AERIAL_PERSPECTIVE},
             {"GPU_SKY_SUN_DISK", GPU_SKY_SUN_DISK},
             {"GPU_PROBE_CAPTURED", GPU_PROBE_CAPTURED},
             {"RENDERER_MAXIMUM_CASCADES", RENDERER_MAXIMUM_CASCADES},
             {"RENDERER_SHADOW_WORDS", RENDERER_SHADOW_WORDS},
             {"RENDERER_SHADOW_CASCADE_WORDS", RENDERER_SHADOW_CASCADE_WORDS},
             {"RENDERER_SHADOW_FILTER_TAPS", RENDERER_SHADOW_FILTER_TAPS},
             {"RENDERER_CONTACT_SHADOW_STEPS", RENDERER_CONTACT_SHADOW_STEPS},
             {"GPU_SHADOW_ENABLED", GPU_SHADOW_ENABLED},
             {"GPU_SHADOW_CONTACT", GPU_SHADOW_CONTACT},
             {"GPU_SHADOW_VIRTUAL", GPU_SHADOW_VIRTUAL},
             {"RENDERER_VIRTUAL_PAGE_TEXELS", RENDERER_VIRTUAL_PAGE_TEXELS},
             {"RENDERER_VIRTUAL_LEVEL_PAGES", RENDERER_VIRTUAL_LEVEL_PAGES},
             {"RENDERER_VIRTUAL_LEVEL_ENTRIES", RENDERER_VIRTUAL_LEVEL_ENTRIES},
             {"RENDERER_VIRTUAL_POOL_PAGES_ACROSS", RENDERER_VIRTUAL_POOL_PAGES_ACROSS},
             {"RENDERER_VIRTUAL_POOL_PAGES", RENDERER_VIRTUAL_POOL_PAGES},
             {"RENDERER_MAXIMUM_VIRTUAL_LEVELS", RENDERER_MAXIMUM_VIRTUAL_LEVELS},
             {"RENDERER_VIRTUAL_BLOCK_PAGES", RENDERER_VIRTUAL_BLOCK_PAGES},
             {"RENDERER_VIRTUAL_LEVEL_BLOCKS", RENDERER_VIRTUAL_LEVEL_BLOCKS},
             {"RENDERER_VIRTUAL_INVALIDATIONS", RENDERER_VIRTUAL_INVALIDATIONS},
             {"RENDERER_VIRTUAL_LIST_DRAWS", RENDERER_VIRTUAL_LIST_DRAWS},
             {"RENDERER_VIRTUAL_PAGE_WORDS", RENDERER_VIRTUAL_PAGE_WORDS},
             {"RENDERER_VIRTUAL_SHADOW_WORDS", RENDERER_VIRTUAL_SHADOW_WORDS},
             {"RENDERER_VIRTUAL_LEVEL_WORDS", RENDERER_VIRTUAL_LEVEL_WORDS},
             {"GPU_VIRTUAL_PAGE_PHYSICAL_MASK", GPU_VIRTUAL_PAGE_PHYSICAL_MASK},
             {"GPU_VIRTUAL_PAGE_MAPPED", GPU_VIRTUAL_PAGE_MAPPED},
             {"GPU_VIRTUAL_PAGE_RENDER", GPU_VIRTUAL_PAGE_RENDER},
             {"GPU_VIRTUAL_PAGE_DIRTY", GPU_VIRTUAL_PAGE_DIRTY},
             {"GPU_VIRTUAL_PAGE_REQUESTED", GPU_VIRTUAL_PAGE_REQUESTED},
             {"GPU_VIRTUAL_RESET", GPU_VIRTUAL_RESET},
             {"GPU_VIRTUAL_LEVEL_RESET", GPU_VIRTUAL_LEVEL_RESET},
             {"RENDERER_VIRTUAL_STATE_FREE", RENDERER_VIRTUAL_STATE_FREE},
             {"RENDERER_VIRTUAL_STATE_TAKEN", RENDERER_VIRTUAL_STATE_TAKEN},
             {"RENDERER_VIRTUAL_STATE_REQUESTS", RENDERER_VIRTUAL_STATE_REQUESTS},
             {"RENDERER_VIRTUAL_STATE_RENDERS", RENDERER_VIRTUAL_STATE_RENDERS},
             {"RENDERER_VIRTUAL_STATE_SHORT", RENDERER_VIRTUAL_STATE_SHORT},
             {"RENDERER_VIRTUAL_STATE_COUNTERS", RENDERER_VIRTUAL_STATE_COUNTERS},
             {"RENDERER_VIRTUAL_STATE_CLEAR_DRAW", RENDERER_VIRTUAL_STATE_CLEAR_DRAW},
             {"RENDERER_VIRTUAL_STATE_LIST_COUNTS", RENDERER_VIRTUAL_STATE_LIST_COUNTS},
             {"RENDERER_VIRTUAL_STATE_HEADER_WORDS", RENDERER_VIRTUAL_STATE_HEADER_WORDS},
             {"RENDERER_VIRTUAL_STATE_FREE_STACK", RENDERER_VIRTUAL_STATE_FREE_STACK},
             {"RENDERER_VIRTUAL_STATE_REQUEST_LIST", RENDERER_VIRTUAL_STATE_REQUEST_LIST},
             {"RENDERER_VIRTUAL_STATE_RENDER_LIST", RENDERER_VIRTUAL_STATE_RENDER_LIST},
             {"RENDERER_VIRTUAL_STATE_MASKS", RENDERER_VIRTUAL_STATE_MASKS},
             {"RENDERER_VIRTUAL_DRAW_INFO_WORDS", RENDERER_VIRTUAL_DRAW_INFO_WORDS},
         }})
    {
        define(text, name, value);
    }
    define(text, "GPU_INSTANCE_LIVE", GPU_INSTANCE_LIVE);
    define(text, "GPU_INSTANCE_FLAG_SHIFT", GPU_INSTANCE_FLAG_SHIFT);
    define(text, "GPU_VIEW_HISTORY_VALID", GPU_VIEW_HISTORY_VALID);
    define(text, "GPU_VIEW_ORTHOGRAPHIC", GPU_VIEW_ORTHOGRAPHIC);
    define(text, "GPU_VIEW_SKY", GPU_VIEW_SKY);
    define(text, "GPU_VIEW_CAPTURE", GPU_VIEW_CAPTURE);
    define(text, "GPU_VIEW_SHADOW", GPU_VIEW_SHADOW);
    define(text, "RENDERER_CONTACT_SHADOW_THICKNESS", static_cast<double>(RENDERER_CONTACT_SHADOW_THICKNESS));
    define(text, "RENDERER_AO_SLICES", RENDERER_AO_SLICES);
    define(text, "RENDERER_AO_STEPS", RENDERER_AO_STEPS);
    define(text, "RENDERER_SSR_ITERATIONS", RENDERER_SSR_ITERATIONS);
    define(text, "RENDERER_SSR_ROUGHNESS_START", static_cast<double>(RENDERER_SSR_ROUGHNESS_START));
    define(text, "RENDERER_SSR_ROUGHNESS_END", static_cast<double>(RENDERER_SSR_ROUGHNESS_END));
    define(text, "RENDERER_SSR_THICKNESS", static_cast<double>(RENDERER_SSR_THICKNESS));
    define(text, "RENDERER_SSR_THICKNESS_SLOPE", static_cast<double>(RENDERER_SSR_THICKNESS_SLOPE));
    define(text, "RENDERER_SSR_EDGE_FADE", static_cast<double>(RENDERER_SSR_EDGE_FADE));
    define(text, "RENDERER_SSR_MAXIMUM_DISTANCE", static_cast<double>(RENDERER_SSR_MAXIMUM_DISTANCE));
    define(text, "RENDERER_TRACED_OCCLUSION_RAYS", RENDERER_TRACED_OCCLUSION_RAYS);
    define(text, "RENDERER_MAXIMUM_PROBE_RAYS", RENDERER_MAXIMUM_PROBE_RAYS);
    define(text, "RENDERER_PROBE_IRRADIANCE_TEXELS", RENDERER_PROBE_IRRADIANCE_TEXELS);
    define(text, "RENDERER_PROBE_DISTANCE_TEXELS", RENDERER_PROBE_DISTANCE_TEXELS);
    define(text, "RENDERER_PROBE_ATLAS_COLUMNS", RENDERER_PROBE_ATLAS_COLUMNS);
    define(text, "RENDERER_PROBE_DISTANCE_EXPONENT", static_cast<double>(RENDERER_PROBE_DISTANCE_EXPONENT));
    define(text, "RENDERER_PROBE_BACKFACE_FRACTION", static_cast<double>(RENDERER_PROBE_BACKFACE_FRACTION));
    define(text, "RENDERER_TEMPORAL_BLEND", static_cast<double>(RENDERER_TEMPORAL_BLEND));
    define(text, "RENDERER_TEMPORAL_CLIP_GAMMA", static_cast<double>(RENDERER_TEMPORAL_CLIP_GAMMA));
    define(text, "RENDERER_TEMPORAL_FILTER_DEVIATION", static_cast<double>(RENDERER_TEMPORAL_FILTER_DEVIATION));
    define(text, "RENDERER_TEMPORAL_RESAMPLED_BLEND", static_cast<double>(RENDERER_TEMPORAL_RESAMPLED_BLEND));
    define(text, "RENDERER_TEMPORAL_REACTIVE_SHARE", static_cast<double>(RENDERER_TEMPORAL_REACTIVE_SHARE));
    define(text, "RENDERER_TRANSPARENCY_MOTION_COVERAGE", static_cast<double>(RENDERER_TRANSPARENCY_MOTION_COVERAGE));
    define(text, "PQ_MAXIMUM_LUMINANCE", static_cast<double>(PQ_MAXIMUM_LUMINANCE));
    define(text, "SCRGB_REFERENCE_WHITE", static_cast<double>(SCRGB_REFERENCE_WHITE));
    define(text, "RENDERER_DEPTH_OF_FIELD_TILE", RENDERER_DEPTH_OF_FIELD_TILE);
    define(text, "RENDERER_DEPTH_OF_FIELD_SAMPLES", RENDERER_DEPTH_OF_FIELD_SAMPLES);
    define(text, "RENDERER_DEPTH_OF_FIELD_DEPTH_MARGIN", static_cast<double>(RENDERER_DEPTH_OF_FIELD_DEPTH_MARGIN));
    define(text, "RENDERER_DEPTH_OF_FIELD_FAR", static_cast<double>(RENDERER_DEPTH_OF_FIELD_FAR));
    define(text, "RENDERER_MOTION_BLUR_TILE", RENDERER_MOTION_BLUR_TILE);
    define(text, "RENDERER_MOTION_BLUR_SAMPLES", RENDERER_MOTION_BLUR_SAMPLES);
    define(text, "RENDERER_MOTION_BLUR_DEPTH_EXTENT", static_cast<double>(RENDERER_MOTION_BLUR_DEPTH_EXTENT));
    define(text, "RENDERER_PROBE_MISS", static_cast<double>(RENDERER_PROBE_MISS));
    define(text, "RENDERER_PROBE_VOLUME_WORDS", RENDERER_PROBE_VOLUME_WORDS);
    define(text, "GPU_PROBE_VOLUME_LIVE", GPU_PROBE_VOLUME_LIVE);
    define(text, "GPU_PROBE_VOLUME_FRESH", GPU_PROBE_VOLUME_FRESH);
    define(text, "RENDERER_PATH_BOUNCES", RENDERER_PATH_BOUNCES);
    define(text, "RENDERER_PATH_ROULETTE_BOUNCES", RENDERER_PATH_ROULETTE_BOUNCES);
    define(text, "RENDERER_RAY_OFFSET", static_cast<double>(RENDERER_RAY_OFFSET));
    define(text, "RENDERER_RAY_OFFSET_SLOPE", static_cast<double>(RENDERER_RAY_OFFSET_SLOPE));
    define(text, "RENDERER_TANGENT_PLANE_TOLERANCE", static_cast<double>(RENDERER_TANGENT_PLANE_TOLERANCE));
    define(text, "RENDERER_BVH_NODE_WORDS", RENDERER_BVH_NODE_WORDS);
    define(text, "RENDERER_BVH_STACK", RENDERER_BVH_STACK);
    define(text, "RENDERER_BVH_ROBUST_SCALE", static_cast<double>(RENDERER_BVH_ROBUST_SCALE));
    define(text, "RENDERER_TRACE_HEADER_WORDS", RENDERER_TRACE_HEADER_WORDS);
    define(text, "RENDERER_TRACE_RECORD_WORDS", RENDERER_TRACE_RECORD_WORDS);
    define(text, "RENDERER_TRACE_MASK_ALL", RENDERER_TRACE_MASK_ALL);
    define(text, "RENDERER_TRACE_MASK_SHADOW", RENDERER_TRACE_MASK_SHADOW);
    define(text, "GPU_PROBE_LIVE", GPU_PROBE_LIVE);
    define(text, "RENDERER_AERIAL_PERSPECTIVE_DEPTH", RENDERER_AERIAL_PERSPECTIVE_DEPTH);
    define(text, "RENDERER_PLANET_RADIUS_OFFSET", RENDERER_PLANET_RADIUS_OFFSET);
    define(text, "RENDERER_NEAR_W", static_cast<double>(RENDERER_NEAR_W));
    define(text, "RENDERER_MINIMUM_ROUGHNESS", RENDERER_MINIMUM_ROUGHNESS);
    define(text, "RENDERER_MINIMUM_COSINE", RENDERER_MINIMUM_COSINE);
    define(text, "RENDERER_CLEARCOAT_F0", RENDERER_CLEARCOAT_F0);
    define(text, "RENDERER_DISPERSION_SPREAD", RENDERER_DISPERSION_SPREAD);
    define(text, "RENDERER_MINIMUM_LIGHT_DISTANCE", RENDERER_MINIMUM_LIGHT_DISTANCE);
    define(text, "RENDERER_SPECULAR_ANTIALIASING_VARIANCE", RENDERER_SPECULAR_ANTIALIASING_VARIANCE);
    define(text, "RENDERER_SPECULAR_ANTIALIASING_THRESHOLD", RENDERER_SPECULAR_ANTIALIASING_THRESHOLD);
    define_enumerators<DebugView>(text, "DEBUG_VIEW");
    define_enumerators<CullingMode>(text, "CULLING");
    define_enumerators<InstanceFlag>(text, "INSTANCE_FLAG");
    define_enumerators<RendererCounter>(text, "COUNTER");
    define_enumerators<VirtualShadowCounter>(text, "VIRTUAL_COUNTER");
    define_enumerators<ShadingModel>(text, "SHADING_MODEL");
    define_enumerators<AlphaMode>(text, "ALPHA_MODE");
    define_enumerators<TextureSlot>(text, "TEXTURE_SLOT");
    define_enumerators<ExtensionTextureSlot>(text, "EXTENSION_SLOT");
    define_enumerators<MaterialExtension>(text, "MATERIAL_EXTENSION");
    define_enumerators<LightKind>(text, "LIGHT_KIND");
    // The depth-of-field gather's disk: the CPU's floats, shortest decimals that read back to them.
    text += "\nconst vec2 RENDERER_DEPTH_OF_FIELD_DISK[RENDERER_DEPTH_OF_FIELD_SAMPLES] = vec2[](";
    const auto disk = depth_of_field_disk();
    for (std::size_t index = 0; index < disk.size(); ++index)
    {
        std::format_to(std::back_inserter(text), "{}\n    vec2({}, {})", index == 0 ? "" : ",", disk[index][0], disk[index][1]);
    }
    text += ");\n";
    text += gpu_record_glsl(records::ALL, "GFX_RENDERER_WORD");
    text += "\n#endif\n";
    return text;
}

} // namespace

auto
main(int argument_count,
     char** arguments) -> int
{
    if (argument_count != 2)
    {
        std::println(std::cerr, "usage: gfx_renderer_shader_records <output directory>");
        return 2;
    }
    const std::filesystem::path path = std::filesystem::path{arguments[1]} / "gfx" / "renderer" / "records.glsl";
    if (!write_if_changed(path, records_glsl()))
    {
        std::println(std::cerr, "gfx_renderer_shader_records: cannot write {}", path.string());
        return 1;
    }
    return 0;
}
