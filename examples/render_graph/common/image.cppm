/// @file image.cppm
/// @brief Images of the render graph examples: PNG files written (stored deflate: no compression library) and read (the
///        platform library's decoder), and a perceptual comparison of two images (render-design.md A32): per-pixel CIEDE2000
///        color differences of the images blurred by a Gaussian standing for the eye's contrast sensitivity, and the mean
///        structural similarity (SSIM) of their luminance.
export module render_graph_examples.image;

import std;
import gfx.core;

export namespace render_graph_examples
{

/// @brief An RGBA8 image, rows top to bottom (sRGB-encoded colors).
struct RgbaImage
{
    gfx::Extent extent{};          ///< Pixels.
    std::vector<std::byte> rgba{}; ///< extent.width × extent.height × 4 bytes.
};

/// @brief How two images differ.
struct ImageComparison
{
    double mean_delta_e = 0.0;    ///< Mean CIEDE2000 difference.
    double p99_delta_e = 0.0;     ///< 99th percentile.
    double maximum_delta_e = 0.0; ///< Largest.
    double mean_ssim = 1.0;       ///< Mean SSIM of the luminance (1: the same structure).
};

/// @brief The largest differences a test accepts.
struct ImageTolerance
{
    double p99_delta_e = 2.0; ///< Largest 99th percentile of the CIEDE2000 differences.
    double mean_ssim = 0.98;  ///< Smallest mean SSIM.
};

/// @brief Whether @p comparison is within @p tolerance.
[[nodiscard]] constexpr auto
within(const ImageComparison& comparison,
       const ImageTolerance& tolerance) noexcept -> bool
{
    return comparison.p99_delta_e <= tolerance.p99_delta_e && comparison.mean_ssim >= tolerance.mean_ssim;
}

/// @brief A PNG file of @p image (8-bit RGBA, stored deflate blocks).
[[nodiscard]] auto encode_png(const RgbaImage& image) -> std::vector<std::byte>;

/// @brief The pixels of the PNG file @p png (any PNG the platform library's decoder reads).
/// @throws gfx::InvalidUsageError when it is not a PNG it can decode.
[[nodiscard]] auto decode_png(std::span<const std::byte> png) -> RgbaImage;

/// @brief Writes @p bytes into the file @p path.
/// @throws std::runtime_error naming the file when it cannot be written.
void write_file(const std::filesystem::path& path,
                std::span<const std::byte> bytes);

/// @brief The bytes of the file @p path.
/// @throws std::runtime_error naming the file when it cannot be read.
[[nodiscard]] auto read_file(const std::filesystem::path& path) -> std::vector<std::byte>;

/// @brief How @p first and @p second (the same size) differ, after a Gaussian blur of @p blur_sigma pixels.
[[nodiscard]] auto compare_images(const RgbaImage& first,
                                  const RgbaImage& second,
                                  double blur_sigma = 1.0) -> ImageComparison;

} // namespace render_graph_examples
