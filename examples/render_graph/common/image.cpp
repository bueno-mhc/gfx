/// @file image.cpp
/// @brief PNG files and the perceptual comparison of images.
module render_graph_examples.image;

import std;
import gfx.core;
import gfx.platform;

namespace render_graph_examples
{

namespace
{

// ------------------------------------------------------------------------------------------------------------- PNG

/// The CRC-32 of PNG chunks (polynomial 0xEDB88320), table made at compile time.
constexpr auto CRC_TABLE = []
{
    std::array<std::uint32_t, 256> table{};
    for (std::uint32_t index = 0; index < 256; ++index)
    {
        std::uint32_t value = index;
        for (int bit = 0; bit < 8; ++bit)
        {
            value = (value & 1U) != 0 ? 0xEDB88320U ^ (value >> 1U) : value >> 1U;
        }
        table[index] = value;
    }
    return table;
}();

auto
crc32(std::span<const std::byte> bytes) -> std::uint32_t
{
    std::uint32_t crc = 0xFFFFFFFFU;
    for (const std::byte byte : bytes)
    {
        crc = CRC_TABLE[(crc ^ std::to_integer<std::uint32_t>(byte)) & 0xFFU] ^ (crc >> 8U);
    }
    return crc ^ 0xFFFFFFFFU;
}

void
append_big_endian(std::vector<std::byte>& out,
                  std::uint32_t value)
{
    for (int shift = 24; shift >= 0; shift -= 8)
    {
        out.push_back(static_cast<std::byte>((value >> shift) & 0xFFU));
    }
}

void
append_chunk(std::vector<std::byte>& out,
             std::string_view type,
             std::span<const std::byte> data)
{
    append_big_endian(out, static_cast<std::uint32_t>(data.size()));
    const std::size_t start = out.size();
    for (const char character : type)
    {
        out.push_back(static_cast<std::byte>(character));
    }
    out.insert(out.end(), data.begin(), data.end());
    append_big_endian(out, crc32(std::span{out}.subspan(start)));
}

// ------------------------------------------------------------------------------------------------- color science

/// sRGB-encoded byte to linear.
auto
linear_of(std::byte value) -> double
{
    const double encoded = std::to_integer<int>(value) / 255.0;
    return encoded <= 0.04045 ? encoded / 12.92 : std::pow((encoded + 0.055) / 1.055, 2.4);
}

struct Lab
{
    double l = 0.0;
    double a = 0.0;
    double b = 0.0;
};

/// Linear sRGB (D65) to CIELAB.
auto
lab_of(double red,
       double green,
       double blue) -> Lab
{
    const double x = (0.4124564 * red + 0.3575761 * green + 0.1804375 * blue) / 0.95047;
    const double y = 0.2126729 * red + 0.7151522 * green + 0.0721750 * blue;
    const double z = (0.0193339 * red + 0.1191920 * green + 0.9503041 * blue) / 1.08883;
    const auto f = [](double t) { return t > 216.0 / 24389.0 ? std::cbrt(t) : (24389.0 / 27.0 * t + 16.0) / 116.0; };
    return {.l = 116.0 * f(y) - 16.0, .a = 500.0 * (f(x) - f(y)), .b = 200.0 * (f(y) - f(z))};
}

/// The CIEDE2000 color difference (Sharma, Wu and Dalal 2005).
auto
ciede2000(const Lab& first,
          const Lab& second) -> double
{
    constexpr double PI = std::numbers::pi;
    const double c1 = std::hypot(first.a, first.b);
    const double c2 = std::hypot(second.a, second.b);
    const double c_mean = (c1 + c2) / 2.0;
    const double c_mean7 = std::pow(c_mean, 7.0);
    const double g = 0.5 * (1.0 - std::sqrt(c_mean7 / (c_mean7 + 6103515625.0)));
    const double a1 = (1.0 + g) * first.a;
    const double a2 = (1.0 + g) * second.a;
    const double c1_prime = std::hypot(a1, first.b);
    const double c2_prime = std::hypot(a2, second.b);
    const auto hue = [](double b, double a)
    {
        if (a == 0.0 && b == 0.0)
        {
            return 0.0;
        }
        const double angle = std::atan2(b, a);
        return angle >= 0.0 ? angle : angle + 2.0 * PI;
    };
    const double h1 = hue(first.b, a1);
    const double h2 = hue(second.b, a2);

    const double delta_l = second.l - first.l;
    const double delta_c = c2_prime - c1_prime;
    double delta_h_angle = 0.0;
    if (c1_prime * c2_prime != 0.0)
    {
        delta_h_angle = h2 - h1;
        if (delta_h_angle > PI)
        {
            delta_h_angle -= 2.0 * PI;
        }
        else if (delta_h_angle < -PI)
        {
            delta_h_angle += 2.0 * PI;
        }
    }
    const double delta_h = 2.0 * std::sqrt(c1_prime * c2_prime) * std::sin(delta_h_angle / 2.0);

    const double l_mean = (first.l + second.l) / 2.0;
    const double c_prime_mean = (c1_prime + c2_prime) / 2.0;
    double h_mean = h1 + h2;
    if (c1_prime * c2_prime != 0.0)
    {
        if (std::abs(h1 - h2) <= PI)
        {
            h_mean = (h1 + h2) / 2.0;
        }
        else
        {
            h_mean = h1 + h2 < 2.0 * PI ? (h1 + h2 + 2.0 * PI) / 2.0 : (h1 + h2 - 2.0 * PI) / 2.0;
        }
    }
    const double t = 1.0 - 0.17 * std::cos(h_mean - PI / 6.0) + 0.24 * std::cos(2.0 * h_mean) + 0.32 * std::cos(3.0 * h_mean + PI / 30.0) -
                     0.20 * std::cos(4.0 * h_mean - 63.0 * PI / 180.0);
    const double delta_theta = 30.0 * PI / 180.0 * std::exp(-std::pow((h_mean * 180.0 / PI - 275.0) / 25.0, 2.0));
    const double c_prime_mean7 = std::pow(c_prime_mean, 7.0);
    const double r_c = 2.0 * std::sqrt(c_prime_mean7 / (c_prime_mean7 + 6103515625.0));
    const double l_offset = (l_mean - 50.0) * (l_mean - 50.0);
    const double s_l = 1.0 + 0.015 * l_offset / std::sqrt(20.0 + l_offset);
    const double s_c = 1.0 + 0.045 * c_prime_mean;
    const double s_h = 1.0 + 0.015 * c_prime_mean * t;
    const double r_t = -std::sin(2.0 * delta_theta) * r_c;
    const double terms_l = delta_l / s_l;
    const double terms_c = delta_c / s_c;
    const double terms_h = delta_h / s_h;
    return std::sqrt(terms_l * terms_l + terms_c * terms_c + terms_h * terms_h + r_t * terms_c * terms_h);
}

/// A plane of doubles.
struct Plane
{
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::vector<double> values{};

    [[nodiscard]] auto at(std::int64_t x,
                          std::int64_t y) const -> double
    {
        x = std::clamp<std::int64_t>(x, 0, width - 1);
        y = std::clamp<std::int64_t>(y, 0, height - 1);
        return values[static_cast<std::size_t>(y) * width + static_cast<std::size_t>(x)];
    }
};

/// A separable Gaussian blur of @p plane (edges clamped).
auto
blurred(const Plane& plane,
        double sigma) -> Plane
{
    if (sigma <= 0.0)
    {
        return plane;
    }
    const int radius = static_cast<int>(std::ceil(3.0 * sigma));
    std::vector<double> weights(static_cast<std::size_t>(2 * radius + 1));
    double total = 0.0;
    for (int offset = -radius; offset <= radius; ++offset)
    {
        weights[static_cast<std::size_t>(offset + radius)] = std::exp(-0.5 * offset * offset / (sigma * sigma));
        total += weights[static_cast<std::size_t>(offset + radius)];
    }
    for (double& weight : weights)
    {
        weight /= total;
    }
    Plane horizontal{.width = plane.width, .height = plane.height, .values = std::vector<double>(plane.values.size())};
    for (std::uint32_t y = 0; y < plane.height; ++y)
    {
        for (std::uint32_t x = 0; x < plane.width; ++x)
        {
            double sum = 0.0;
            for (int offset = -radius; offset <= radius; ++offset)
            {
                sum += weights[static_cast<std::size_t>(offset + radius)] * plane.at(std::int64_t{x} + offset, y);
            }
            horizontal.values[std::size_t{y} * plane.width + x] = sum;
        }
    }
    Plane result{.width = plane.width, .height = plane.height, .values = std::vector<double>(plane.values.size())};
    for (std::uint32_t y = 0; y < plane.height; ++y)
    {
        for (std::uint32_t x = 0; x < plane.width; ++x)
        {
            double sum = 0.0;
            for (int offset = -radius; offset <= radius; ++offset)
            {
                sum += weights[static_cast<std::size_t>(offset + radius)] * horizontal.at(x, std::int64_t{y} + offset);
            }
            result.values[std::size_t{y} * plane.width + x] = sum;
        }
    }
    return result;
}

/// The linear red, green or blue plane of @p image.
auto
channel(const RgbaImage& image,
        std::uint32_t component) -> Plane
{
    Plane plane{.width = image.extent.width, .height = image.extent.height};
    plane.values.resize(std::size_t{plane.width} * plane.height);
    for (std::size_t pixel = 0; pixel < plane.values.size(); ++pixel)
    {
        plane.values[pixel] = linear_of(image.rgba[pixel * 4 + component]);
    }
    return plane;
}

/// The mean SSIM of two luminance planes (Wang et al. 2004: Gaussian window σ 1.5, K1 0.01, K2 0.03, dynamic range 1).
auto
mean_ssim(const Plane& first,
          const Plane& second) -> double
{
    constexpr double C1 = 0.01 * 0.01;
    constexpr double C2 = 0.03 * 0.03;
    Plane first_squared = first;
    Plane second_squared = second;
    Plane product = first;
    for (std::size_t index = 0; index < first.values.size(); ++index)
    {
        first_squared.values[index] = first.values[index] * first.values[index];
        second_squared.values[index] = second.values[index] * second.values[index];
        product.values[index] = first.values[index] * second.values[index];
    }
    const Plane mean_first = blurred(first, 1.5);
    const Plane mean_second = blurred(second, 1.5);
    const Plane mean_first_squared = blurred(first_squared, 1.5);
    const Plane mean_second_squared = blurred(second_squared, 1.5);
    const Plane mean_product = blurred(product, 1.5);
    double sum = 0.0;
    for (std::size_t index = 0; index < first.values.size(); ++index)
    {
        const double mu1 = mean_first.values[index];
        const double mu2 = mean_second.values[index];
        const double variance1 = mean_first_squared.values[index] - mu1 * mu1;
        const double variance2 = mean_second_squared.values[index] - mu2 * mu2;
        const double covariance = mean_product.values[index] - mu1 * mu2;
        sum += ((2.0 * mu1 * mu2 + C1) * (2.0 * covariance + C2)) / ((mu1 * mu1 + mu2 * mu2 + C1) * (variance1 + variance2 + C2));
    }
    return first.values.empty() ? 1.0 : sum / static_cast<double>(first.values.size());
}

} // namespace

auto
encode_png(const RgbaImage& image) -> std::vector<std::byte>
{
    const std::uint32_t width = image.extent.width;
    const std::uint32_t height = image.extent.height;

    // The scanlines, each after its filter byte (0: none).
    std::vector<std::byte> raw;
    raw.reserve((std::size_t{width} * 4 + 1) * height);
    for (std::uint32_t y = 0; y < height; ++y)
    {
        raw.push_back(std::byte{0});
        const auto row = std::span{image.rgba}.subspan(std::size_t{y} * width * 4, std::size_t{width} * 4);
        raw.insert(raw.end(), row.begin(), row.end());
    }

    // A zlib stream of stored blocks (65 535 bytes at most each), then the Adler-32 of the data.
    std::vector<std::byte> zlib{std::byte{0x78}, std::byte{0x01}};
    for (std::size_t offset = 0; offset < raw.size() || offset == 0; offset += 65535)
    {
        const std::size_t length = std::min<std::size_t>(65535, raw.size() - offset);
        const bool last = offset + length >= raw.size();
        zlib.push_back(std::byte{last ? std::uint8_t{1} : std::uint8_t{0}});
        zlib.push_back(static_cast<std::byte>(length & 0xFFU));
        zlib.push_back(static_cast<std::byte>(length >> 8U));
        zlib.push_back(static_cast<std::byte>(~length & 0xFFU));
        zlib.push_back(static_cast<std::byte>((~length >> 8U) & 0xFFU));
        zlib.insert(zlib.end(), raw.begin() + static_cast<std::ptrdiff_t>(offset), raw.begin() + static_cast<std::ptrdiff_t>(offset + length));
        if (raw.empty())
        {
            break;
        }
    }
    std::uint32_t a = 1;
    std::uint32_t b = 0;
    for (const std::byte byte : raw)
    {
        a = (a + std::to_integer<std::uint32_t>(byte)) % 65521U;
        b = (b + a) % 65521U;
    }
    append_big_endian(zlib, (b << 16U) | a);

    std::vector<std::byte> png{std::byte{0x89}, std::byte{'P'}, std::byte{'N'}, std::byte{'G'},
                               std::byte{0x0D}, std::byte{0x0A}, std::byte{0x1A}, std::byte{0x0A}};
    std::vector<std::byte> header;
    append_big_endian(header, width);
    append_big_endian(header, height);
    header.insert(header.end(), {std::byte{8}, std::byte{6}, std::byte{0}, std::byte{0}, std::byte{0}}); // 8-bit RGBA
    append_chunk(png, "IHDR", header);
    append_chunk(png, "IDAT", zlib);
    append_chunk(png, "IEND", {});
    return png;
}

auto
decode_png(std::span<const std::byte> png) -> RgbaImage
{
    gfx::platform::DecodedImage decoded = gfx::platform::decode_image(gfx::platform::ImageData::from_png(png), "decode_png");
    return {.extent = decoded.size, .rgba = std::move(decoded.rgba)};
}

void
write_file(const std::filesystem::path& path,
           std::span<const std::byte> bytes)
{
    if (path.has_parent_path())
    {
        std::filesystem::create_directories(path.parent_path());
    }
    std::ofstream file{path, std::ios::binary | std::ios::trunc};
    file.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    if (!file)
    {
        throw std::runtime_error{std::format("cannot write {}", path.string())};
    }
}

auto
read_file(const std::filesystem::path& path) -> std::vector<std::byte>
{
    std::ifstream file{path, std::ios::binary | std::ios::ate};
    if (!file)
    {
        throw std::runtime_error{std::format("cannot read {}", path.string())};
    }
    std::vector<std::byte> bytes(static_cast<std::size_t>(file.tellg()));
    file.seekg(0);
    file.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    return bytes;
}

auto
compare_images(const RgbaImage& first,
               const RgbaImage& second,
               double blur_sigma) -> ImageComparison
{
    if (first.extent.width != second.extent.width || first.extent.height != second.extent.height)
    {
        throw std::invalid_argument{std::format("images of {}x{} and {}x{} pixels cannot be compared", first.extent.width, first.extent.height,
                                                second.extent.width, second.extent.height)};
    }

    // Each image's linear channels, blurred, then CIELAB and CIEDE2000 per pixel.
    std::array<Plane, 3> first_channels{};
    std::array<Plane, 3> second_channels{};
    for (std::uint32_t component = 0; component < 3; ++component)
    {
        first_channels[component] = blurred(channel(first, component), blur_sigma);
        second_channels[component] = blurred(channel(second, component), blur_sigma);
    }
    const std::size_t pixels = first_channels[0].values.size();
    std::vector<double> differences(pixels);
    double sum = 0.0;
    for (std::size_t pixel = 0; pixel < pixels; ++pixel)
    {
        const Lab a = lab_of(first_channels[0].values[pixel], first_channels[1].values[pixel], first_channels[2].values[pixel]);
        const Lab b = lab_of(second_channels[0].values[pixel], second_channels[1].values[pixel], second_channels[2].values[pixel]);
        differences[pixel] = ciede2000(a, b);
        sum += differences[pixel];
    }
    ImageComparison comparison{};
    if (pixels > 0)
    {
        comparison.mean_delta_e = sum / static_cast<double>(pixels);
        comparison.maximum_delta_e = std::ranges::max(differences);
        const std::size_t rank = std::min(pixels - 1, static_cast<std::size_t>(0.99 * static_cast<double>(pixels)));
        std::ranges::nth_element(differences, differences.begin() + static_cast<std::ptrdiff_t>(rank));
        comparison.p99_delta_e = differences[rank];
    }

    // Structure: the luma of the encoded values (as SSIM is used on pictures), unblurred.
    const auto luminance = [](const RgbaImage& image)
    {
        Plane luma{.width = image.extent.width, .height = image.extent.height};
        luma.values.resize(std::size_t{luma.width} * luma.height);
        for (std::size_t pixel = 0; pixel < luma.values.size(); ++pixel)
        {
            luma.values[pixel] = (0.2126 * std::to_integer<int>(image.rgba[pixel * 4]) + 0.7152 * std::to_integer<int>(image.rgba[pixel * 4 + 1]) +
                                  0.0722 * std::to_integer<int>(image.rgba[pixel * 4 + 2])) / 255.0;
        }
        return luma;
    };
    comparison.mean_ssim = mean_ssim(luminance(first), luminance(second));
    return comparison;
}

} // namespace render_graph_examples
