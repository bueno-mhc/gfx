/// @file
/// @brief The CPU references of the renderer's post-processing (render-design.md R11b): tonemappers, transfer functions, the HDR
///        display mapping, the grading shaper, metering for automatic exposure and its adaptation — renderer_output.comp,
///        renderer_exposure.comp and renderer_bloom.comp operation by operation, so tests compare the GPU with them.
module;

export module gfx.renderer:post;

import std;
import gfx.renderer.enums;

export namespace gfx::renderer
{

/// @brief A linear RGB color (three floats).
using LinearColor = std::array<float, 3>;

/// @brief Narkowicz's fit of the ACES reference rendering and output transforms (2015): linear in, linear display out, in [0, 1].
[[nodiscard]] auto tonemap_aces_fitted(LinearColor color) noexcept -> LinearColor;

/// @brief AgX (Troy Sobotka's, as in Blender 4) through Wrensch's minimal fit (2023): the inset matrix, log2 encoding between
///        −12.47 and 4.03 stops, the default contrast curve's polynomial, the outset matrix and the 2.2 power back to linear.
[[nodiscard]] auto tonemap_agx(LinearColor color) noexcept -> LinearColor;

/// @brief The Khronos PBR Neutral tonemapper (2024): colors below 0.76 kept (less a small toe), brighter ones compressed toward 1
///        and desaturated by how much they were compressed.
[[nodiscard]] auto tonemap_pbr_neutral(LinearColor color) noexcept -> LinearColor;

/// @brief @p color through @p tonemapper (NONE: clamped to [0, 1]).
[[nodiscard]] auto tonemap(Tonemapper tonemapper,
                           LinearColor color) noexcept -> LinearColor;

/// @brief The sRGB transfer function (IEC 61966-2-1) of a linear value in [0, 1].
[[nodiscard]] auto encode_srgb(float linear) noexcept -> float;

/// @brief The SMPTE ST 2084 (PQ) transfer function of @p nits (0 to 10 000 cd/m²): its signal in [0, 1].
[[nodiscard]] auto encode_pq(float nits) noexcept -> float;

/// @brief The luminance PQ's signal @p signal stands for, in cd/m² (the inverse of encode_pq()).
[[nodiscard]] auto decode_pq(float signal) noexcept -> float;

/// @brief ITU-R BT.2390's EETF: the PQ signal @p signal (of content up to 10 000 cd/m²) brought within a display whose brightest
///        white is @p peak_nits: unchanged below the knee 1.5 PQ(peak) − 0.5, a Hermite spline from there to PQ(peak).
[[nodiscard]] auto display_mapping(float signal,
                                   float peak_nits) noexcept -> float;

/// @brief A BT.709 linear color converted to BT.2020 primaries (ITU-R BT.2087's matrix).
[[nodiscard]] auto bt709_to_bt2020(LinearColor color) noexcept -> LinearColor;

/// @brief What an output of @p encoding stores for @p exposed (the exposed scene-referred color, 1 = paper white), @p tonemapper
///        applying to SRGB only: SRGB → the tonemapper then the sRGB transfer function; HDR10 → nits, the display mapping of its
///        largest component (hue kept), BT.2020 primaries, PQ; SCRGB → nits, the display mapping, ÷ 80 (linear BT.709).
[[nodiscard]] auto encode_output(OutputEncoding encoding,
                                 Tonemapper tonemapper,
                                 LinearColor exposed,
                                 float paper_white,
                                 float peak_luminance) noexcept -> LinearColor;

/// @brief The log encoding of grading LUTs: (log2 x + 15) / 23, 2^−15 to 2^8 over [0, 1] (0 for values at or below 0; LUT lookups clamp
///        to [0, 1]). LUTs are indexed by it and hold the graded color in it.
[[nodiscard]] auto grading_shaper(float linear) noexcept -> float;

/// @brief The linear value of an encoded @p coordinate: 2^(23 c − 15) (the inverse of grading_shaper()).
[[nodiscard]] auto grading_unshaper(float coordinate) noexcept -> float;

/// @brief The entries of an identity grading LUT of @p size³ texels (red fastest, then green, then blue; three floats each): each
///        texel holds its own coordinates (the encoded color they stand for). A grading LUT holds, at each texel, the encoding
///        (grading_shaper()) of the graded color of the color its coordinates stand for.
[[nodiscard]] auto identity_grading_lut(std::uint32_t size) -> std::vector<float>;

/// @brief @p color graded by @p lut (size³ RGB texels as identity_grading_lut() lays them out): its encoded coordinates, clamped to
///        [0, 1], filtered trilinearly, decoded (an identity LUT gives @p color back between 2^−15 and 2^8, to rounding).
[[nodiscard]] auto graded(std::span<const float> lut,
                          std::uint32_t size,
                          LinearColor color) noexcept -> LinearColor;

/// @brief The vignetting factor at the center of pixel @p x, @p y of an output of @p width × @p height: cos⁴ of the angle whose tangent
///        is k × r (r: the distance from the center, 1 at the corners), k such that the corners keep 1 − @p vignette.
[[nodiscard]] auto vignette_factor(std::uint32_t x,
                                   std::uint32_t y,
                                   std::uint32_t width,
                                   std::uint32_t height,
                                   float vignette) noexcept -> float;

/// @brief The film grain's noise at pixel @p x, @p y in frame @p frame, in [0, 1): renderer_output.comp's hash.
[[nodiscard]] auto grain_noise(std::uint32_t x,
                               std::uint32_t y,
                               std::uint32_t frame) noexcept -> float;

/// @brief The luminance (BT.709) of a linear color.
[[nodiscard]] auto luminance(LinearColor color) noexcept -> float;

/// @brief The histogram bin a pixel of luminance @p value falls in, for metering over [@p minimum_log2, @p maximum_log2] of log2
///        luminance with RENDERER_EXPOSURE_BINS bins (below the range: bin 0; above: the last; 0 and non-finite: not counted, −1).
[[nodiscard]] auto exposure_bin(float value,
                                float minimum_log2,
                                float maximum_log2) noexcept -> std::int32_t;

/// @brief The mean log2 luminance of the pixels between the @p low and @p high fractions of @p histogram (RENDERER_EXPOSURE_BINS
///        counts; partial bins counted by their share), each bin standing for its center: what automatic exposure meters. NaN when
///        the histogram is empty.
[[nodiscard]] auto metered_log2_luminance(std::span<const std::uint32_t> histogram,
                                          float minimum_log2,
                                          float maximum_log2,
                                          float low,
                                          float high) noexcept -> float;

/// @brief The EV100 automatic exposure aims at for a metered mean log2 luminance: log2 L + log2(100 / 12.5) − @p compensation,
///        clamped to [@p minimum_ev100, @p maximum_ev100].
[[nodiscard]] auto target_ev100(float metered_log2,
                                float compensation,
                                float minimum_ev100,
                                float maximum_ev100) noexcept -> float;

/// @brief One frame of adaptation from @p current toward @p target EV100 over @p seconds: current + (target − current)(1 − e^(−rate ×
///        seconds)), the rate @p to_light when the target is higher (a brighter scene), @p to_dark otherwise.
[[nodiscard]] auto adapted_ev100(float current,
                                 float target,
                                 float seconds,
                                 float to_light,
                                 float to_dark) noexcept -> float;

/// @brief A lens's focal length from a camera's @p vertical_field_of_view (radians) and its sensor's @p sensor_height (meters): the
///        sensor's half height over the tangent of half the angle (render-design.md R11c).
[[nodiscard]] auto focal_length(float vertical_field_of_view,
                                float sensor_height) noexcept -> float;

/// @brief The thin lens's circle of confusion scale: f² / (N (F − f)) × @p pixels_per_meter (the shown picture's height over the
///        sensor's), the radius in pixels of a point infinitely far (renderer_depth_of_field.comp's push constant).
[[nodiscard]] auto circle_of_confusion_scale(float focal_length,
                                             float f_number,
                                             float focus_distance,
                                             float pixels_per_meter) noexcept -> float;

/// @brief The signed circle of confusion, in pixels, of a point at @p distance meters (at least RENDERER_DEPTH_OF_FIELD_FAR: the
///        background): @p scale × (distance − @p focus_distance) / distance (negative in front of the focus), clamped to
///        ±@p maximum_radius — renderer_depth_of_field.comp's mode 0 operation for operation.
[[nodiscard]] auto circle_of_confusion(float distance,
                                       float scale,
                                       float focus_distance,
                                       float maximum_radius) noexcept -> float;

} // namespace gfx::renderer
