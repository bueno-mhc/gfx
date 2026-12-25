/// @file gpu_records.cppm
/// @brief GPU-visible records described once: core's description (gfx.core.gpu_records), named in the asset manager's namespace,
///        and the asset manager's GLSL (records read through the macro GFX_ASSET_WORD).
export module gfx.assets.core:gpu_records;

import std;
export import gfx.core.gpu_records;

export namespace gfx::assets
{

using gfx::GpuRecordField;
using gfx::GpuRecordLayout;
using gfx::read_gpu_field;
using gfx::write_gpu_field;

/// @brief The GLSL of @p records read through the macro GFX_ASSET_WORD(source, word), which the including file defines first
///        (gfx::gpu_record_glsl()).
[[nodiscard]] inline auto
gpu_record_glsl(std::span<const GpuRecordLayout> records) -> std::string
{
    return gfx::gpu_record_glsl(records, "GFX_ASSET_WORD");
}

} // namespace gfx::assets
