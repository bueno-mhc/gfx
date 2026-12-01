// The import side (AM4): every importer through a shared conformance harness (its corpus imported, probed, deterministic,
// thread-safe, cancellable, within limits, safe on truncated and mutated input); texture.stb_image on PNG (8 and 16 bits, gray,
// RGB), TGA, BMP and Radiance HDR images written here byte by byte; shader.glslang (bindings with names, push constants,
// specialization constants, workgroup size, includes through the FileSource and refused outside its root, compiler errors,
// HLSL); blob.json made canonical; the registry's choices; the cooked formats round-tripped, refused when damaged, and loaded
// by the AssetManager.
#include <gtest/gtest.h>

import std;
import gfx.core.binary;
import gfx.assets.import;
import gfx.tests.assets_support;

namespace
{

using namespace gfx;
using namespace gfx::assets;
using gfx::tests::guid;
using gfx::tests::ScratchDirectory;

auto
test_name() -> std::string
{
    const ::testing::TestInfo* info = ::testing::UnitTest::GetInstance()->current_test_info();
    return std::format("{}_{}", info->test_suite_name(), info->name());
}

auto
bytes_of(std::string_view text) -> std::vector<std::byte>
{
    const auto* first = reinterpret_cast<const std::byte*>(text.data());
    return {first, first + text.size()};
}

// ================================================================================================= Image writers

/// CRC-32 (PNG chunks).
auto
crc32(std::span<const std::byte> bytes) -> std::uint32_t
{
    std::uint32_t crc = 0xFFFFFFFFU;
    for (const std::byte byte : bytes)
    {
        crc ^= std::to_integer<std::uint32_t>(byte);
        for (int bit = 0; bit < 8; ++bit)
        {
            crc = (crc >> 1U) ^ (0xEDB88320U & (0U - (crc & 1U)));
        }
    }
    return ~crc;
}

void
put_big_endian(std::vector<std::byte>& out,
               std::uint32_t value)
{
    for (int shift = 24; shift >= 0; shift -= 8)
    {
        out.push_back(static_cast<std::byte>((value >> static_cast<unsigned>(shift)) & 0xFFU));
    }
}

/// A PNG of @p width × @p height with @p channels (1 gray, 2 gray+alpha, 3 RGB, 4 RGBA) of @p bit_depth (8 or 16), from
/// @p samples (big-endian for 16 bits, rows top first): zlib with stored (uncompressed) deflate blocks.
auto
write_png(std::uint32_t width,
          std::uint32_t height,
          std::uint32_t channels,
          std::uint32_t bit_depth,
          std::span<const std::byte> samples) -> std::vector<std::byte>
{
    const std::uint32_t row_bytes = width * channels * bit_depth / 8;
    std::vector<std::byte> raw;
    for (std::uint32_t row = 0; row < height; ++row)
    {
        raw.push_back(std::byte{0});
        raw.insert(raw.end(), samples.begin() + static_cast<std::ptrdiff_t>(row * row_bytes), samples.begin() + static_cast<std::ptrdiff_t>((row + 1) * row_bytes));
    }
    std::vector<std::byte> zlib{std::byte{0x78}, std::byte{0x01}};
    for (std::size_t first = 0; first < raw.size() || first == 0; first += 65535)
    {
        const std::size_t length = std::min<std::size_t>(65535, raw.size() - first);
        const bool last = first + length >= raw.size();
        zlib.push_back(std::byte{static_cast<unsigned char>(last ? 1 : 0)});
        zlib.push_back(static_cast<std::byte>(length & 0xFFU));
        zlib.push_back(static_cast<std::byte>(length >> 8U));
        zlib.push_back(static_cast<std::byte>(~length & 0xFFU));
        zlib.push_back(static_cast<std::byte>((~length >> 8U) & 0xFFU));
        zlib.insert(zlib.end(), raw.begin() + static_cast<std::ptrdiff_t>(first), raw.begin() + static_cast<std::ptrdiff_t>(first + length));
        if (last)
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
    put_big_endian(zlib, (b << 16U) | a);

    std::vector<std::byte> png = bytes_of("\x89PNG\r\n\x1A\n");
    const auto chunk = [&](std::string_view type, std::span<const std::byte> data)
    {
        put_big_endian(png, static_cast<std::uint32_t>(data.size()));
        std::vector<std::byte> checked = bytes_of(type);
        checked.insert(checked.end(), data.begin(), data.end());
        png.insert(png.end(), checked.begin(), checked.end());
        put_big_endian(png, crc32(checked));
    };
    std::vector<std::byte> header;
    put_big_endian(header, width);
    put_big_endian(header, height);
    constexpr std::array<std::uint8_t, 5> COLOR_TYPES{0, 0, 4, 2, 6};
    header.push_back(static_cast<std::byte>(bit_depth));
    header.push_back(static_cast<std::byte>(COLOR_TYPES[channels]));
    header.push_back(std::byte{0});
    header.push_back(std::byte{0});
    header.push_back(std::byte{0});
    chunk("IHDR", header);
    chunk("IDAT", zlib);
    chunk("IEND", {});
    return png;
}

/// A 32-bit TGA (uncompressed, top-left origin) of BGRA @p bgra.
auto
write_tga(std::uint16_t width,
          std::uint16_t height,
          std::span<const std::byte> bgra) -> std::vector<std::byte>
{
    std::vector<std::byte> tga(18);
    tga[2] = std::byte{2};
    store_little_endian<std::uint16_t>(tga, 12, width);
    store_little_endian<std::uint16_t>(tga, 14, height);
    tga[16] = std::byte{32};
    tga[17] = std::byte{0x28};
    tga.insert(tga.end(), bgra.begin(), bgra.end());
    return tga;
}

/// A 24-bit BMP (bottom-up rows, padded to 4 bytes) of RGB @p rgb (rows top first).
auto
write_bmp(std::uint32_t width,
          std::uint32_t height,
          std::span<const std::byte> rgb) -> std::vector<std::byte>
{
    const std::uint32_t row = (width * 3 + 3) / 4 * 4;
    std::vector<std::byte> bmp(54 + std::size_t{row} * height);
    bmp[0] = std::byte{'B'};
    bmp[1] = std::byte{'M'};
    store_little_endian<std::uint32_t>(bmp, 2, static_cast<std::uint32_t>(bmp.size()));
    store_little_endian<std::uint32_t>(bmp, 10, 54);
    store_little_endian<std::uint32_t>(bmp, 14, 40);
    store_little_endian<std::int32_t>(bmp, 18, static_cast<std::int32_t>(width));
    store_little_endian<std::int32_t>(bmp, 22, static_cast<std::int32_t>(height));
    store_little_endian<std::uint16_t>(bmp, 26, 1);
    store_little_endian<std::uint16_t>(bmp, 28, 24);
    for (std::uint32_t y = 0; y < height; ++y)
    {
        for (std::uint32_t x = 0; x < width; ++x)
        {
            const std::size_t source = (std::size_t{y} * width + x) * 3;
            const std::size_t target = 54 + std::size_t{height - 1 - y} * row + std::size_t{x} * 3;
            bmp[target] = rgb[source + 2];
            bmp[target + 1] = rgb[source + 1];
            bmp[target + 2] = rgb[source];
        }
    }
    return bmp;
}

/// A Radiance HDR image (flat RGBE scanlines) of RGB floats @p rgb.
auto
write_hdr(std::uint32_t width,
          std::uint32_t height,
          std::span<const float> rgb) -> std::vector<std::byte>
{
    std::vector<std::byte> hdr = bytes_of(std::format("#?RADIANCE\nFORMAT=32-bit_rle_rgbe\n\n-Y {} +X {}\n", height, width));
    for (std::size_t texel = 0; texel < std::size_t{width} * height; ++texel)
    {
        const float largest = std::max({rgb[texel * 3], rgb[texel * 3 + 1], rgb[texel * 3 + 2]});
        int exponent = 0;
        const float mantissa = std::frexp(largest, &exponent);
        const float scale = largest > 1e-32F ? mantissa * 256.0F / largest : 0.0F;
        for (std::size_t channel = 0; channel < 3; ++channel)
        {
            hdr.push_back(static_cast<std::byte>(static_cast<std::uint8_t>(rgb[texel * 3 + channel] * scale)));
        }
        hdr.push_back(static_cast<std::byte>(largest > 1e-32F ? exponent + 128 : 0));
    }
    return hdr;
}

/// @p count bytes of a pattern of @p seed.
auto
pattern(std::size_t count,
        std::uint32_t seed) -> std::vector<std::byte>
{
    std::vector<std::byte> bytes(count);
    std::uint32_t value = seed * 2654435761U + 1;
    for (std::byte& byte : bytes)
    {
        value = value * 1103515245U + 12345U;
        byte = static_cast<std::byte>((value >> 16U) & 0xFFU);
    }
    return bytes;
}

// ================================================================================================= Conformance

/// The conformance harness every importer passes: each source of @p corpus imports, is probed as its importer's, imports
/// the same twice and on eight threads at once, stops when cancelled, refuses a source one byte over the byte limit, and on
/// 48 truncations and 300 single-byte mutations of each source returns a result or an error of the expected codes (never a
/// crash, never an exception).
template<class Imported, class Settings>
void
check_conformance(const Importer<Imported, Settings>& importer,
                  std::span<const std::pair<std::string, std::vector<std::byte>>> corpus,
                  const Settings& settings,
                  const FileSource* files = nullptr)
{
    const ImporterInformation& information = importer.information();
    SCOPED_TRACE(information.identifier);
    EXPECT_FALSE(information.identifier.empty());
    EXPECT_FALSE(information.license.empty());
    EXPECT_FALSE(information.extensions.empty());
    for (const auto& [path, bytes] : corpus)
    {
        SCOPED_TRACE(path);
        const ByteSource source{.bytes = bytes, .path = path};
        const ImportContext context{.files = files};
        ASSERT_NE(importer.probe(bytes, path), ProbeResult::NOT_THIS_FORMAT);
        const std::expected<Imported, ImportError> first = importer.import(source, settings, context);
        ASSERT_TRUE(first) << first.error().message;
        const std::expected<Imported, ImportError> second = importer.import(source, settings, context);
        ASSERT_TRUE(second);
        EXPECT_TRUE(*first == *second) << "not deterministic";

        // Eight threads at once (thread-safe importers).
        if (has_any(information.capabilities, ImporterCapability::THREAD_SAFE))
        {
            std::array<std::optional<Imported>, 8> results{};
            {
                std::vector<std::jthread> threads;
                for (std::size_t thread = 0; thread < results.size(); ++thread)
                {
                    threads.emplace_back([&, thread]
                                         {
                                             std::expected<Imported, ImportError> imported = importer.import(source, settings, context);
                                             if (imported)
                                             {
                                                 results[thread] = std::move(*imported);
                                             }
                                         });
                }
            }
            for (const std::optional<Imported>& result : results)
            {
                ASSERT_TRUE(result.has_value());
                EXPECT_TRUE(*result == *first);
            }
        }

        // Cancelled; over the byte limit.
        std::stop_source stop;
        stop.request_stop();
        const std::expected<Imported, ImportError> cancelled = importer.import(source, settings, ImportContext{.files = files, .cancel = stop.get_token()});
        ASSERT_FALSE(cancelled);
        EXPECT_EQ(cancelled.error().code, ImportErrorCode::CANCELLED);
        const std::expected<Imported, ImportError> limited =
            importer.import(source, settings, ImportContext{.files = files, .limits = {.maximum_bytes = bytes.size() - 1}});
        ASSERT_FALSE(limited);
        EXPECT_EQ(limited.error().code, ImportErrorCode::LIMIT_EXCEEDED);

        // Truncated and mutated: a result or an error of the expected codes.
        const auto acceptable = [](const std::expected<Imported, ImportError>& result)
        {
            if (result)
            {
                return true;
            }
            const ImportErrorCode code = result.error().code;
            return code == ImportErrorCode::TRUNCATED || code == ImportErrorCode::CORRUPT || code == ImportErrorCode::NOT_THIS_FORMAT
                   || code == ImportErrorCode::INVALID_CONTENT || code == ImportErrorCode::UNSUPPORTED || code == ImportErrorCode::LIMIT_EXCEEDED
                   || code == ImportErrorCode::INPUT_OUTPUT;
        };
        for (std::size_t step = 0; step < 48; ++step)
        {
            const std::size_t length = bytes.size() * step / 48;
            const ByteSource truncated{.bytes = std::span{bytes}.first(length), .path = path};
            const std::expected<Imported, ImportError> result = importer.import(truncated, settings, context);
            ASSERT_TRUE(acceptable(result)) << "truncated to " << length << ": " << to_string(result.error().code);
        }
        std::mt19937 random{42};
        std::vector<std::byte> mutated = bytes;
        for (std::size_t mutation = 0; mutation < 300 && !bytes.empty(); ++mutation)
        {
            mutated = bytes;
            const std::size_t at = random() % mutated.size();
            mutated[at] = static_cast<std::byte>(random() & 0xFFU);
            if (mutation % 3 == 0)
            {
                mutated[random() % mutated.size()] = static_cast<std::byte>(random() & 0xFFU);
            }
            const std::expected<Imported, ImportError> result = importer.import(ByteSource{.bytes = mutated, .path = path}, settings, context);
            ASSERT_TRUE(acceptable(result)) << "mutation " << mutation << ": " << to_string(result.error().code);
        }
    }
}

// ================================================================================================= Textures

/// A corpus of images: RGBA, RGB, gray and 16-bit PNGs, a TGA, a BMP, an HDR.
auto
image_corpus() -> std::vector<std::pair<std::string, std::vector<std::byte>>>
{
    std::vector<std::pair<std::string, std::vector<std::byte>>> corpus;
    corpus.emplace_back("rgba.png", write_png(13, 7, 4, 8, pattern(13 * 7 * 4, 1)));
    corpus.emplace_back("rgb.png", write_png(9, 9, 3, 8, pattern(9 * 9 * 3, 2)));
    corpus.emplace_back("gray.png", write_png(16, 4, 1, 8, pattern(16 * 4, 3)));
    corpus.emplace_back("deep.png", write_png(5, 6, 4, 16, pattern(5 * 6 * 8, 4)));
    corpus.emplace_back("picture.tga", write_tga(7, 5, pattern(7 * 5 * 4, 5)));
    corpus.emplace_back("picture.bmp", write_bmp(6, 3, pattern(6 * 3 * 3, 6)));
    std::vector<float> light(4 * 4 * 3);
    for (std::size_t index = 0; index < light.size(); ++index)
    {
        light[index] = 0.25F + static_cast<float>(index) * 0.5F;
    }
    corpus.emplace_back("light.hdr", write_hdr(4, 4, light));
    return corpus;
}

TEST(AssetImportTest, TheImageImporterPassesTheConformanceHarness)
{
    const std::unique_ptr<TextureImporter> importer = make_stb_image_importer();
    const auto corpus = image_corpus();
    check_conformance(*importer, std::span{corpus}, TextureImportSettings{});
}

TEST(AssetImportTest, ImagesAreReadTexelForTexelTopRowFirst)
{
    const std::unique_ptr<TextureImporter> importer = make_stb_image_importer();
    const ImportContext context{};

    // RGBA PNG: the samples as written, sRGB by default, linear when asked.
    const std::vector<std::byte> samples = pattern(13 * 7 * 4, 1);
    const std::vector<std::byte> png = write_png(13, 7, 4, 8, samples);
    std::expected<ImportedTexture, ImportError> texture = importer->import({.bytes = png, .path = "a.png"}, {}, context);
    ASSERT_TRUE(texture) << texture.error().message;
    EXPECT_EQ(texture->width, 13U);
    EXPECT_EQ(texture->height, 7U);
    EXPECT_EQ(texture->format, TextureFormat::R8G8B8A8_SRGB);
    EXPECT_EQ(texture->color_space, TextureColorSpace::SRGB);
    EXPECT_EQ(texture->texels, samples);
    texture = importer->import({.bytes = png, .path = "a.png"}, {.color_space = TextureColorSpace::LINEAR}, context);
    ASSERT_TRUE(texture);
    EXPECT_EQ(texture->format, TextureFormat::R8G8B8A8_UNORM);

    // Gray: RGBA with the value repeated and alpha 255; or R8 kept.
    const std::vector<std::byte> gray = pattern(16 * 4, 3);
    const std::vector<std::byte> gray_png = write_png(16, 4, 1, 8, gray);
    texture = importer->import({.bytes = gray_png, .path = "g.png"}, {}, context);
    ASSERT_TRUE(texture);
    for (std::size_t texel = 0; texel < gray.size(); ++texel)
    {
        ASSERT_EQ(texture->texels[texel * 4], gray[texel]);
        ASSERT_EQ(texture->texels[texel * 4 + 3], std::byte{255});
    }
    texture = importer->import({.bytes = gray_png, .path = "g.png"}, {.keep_channels = true}, context);
    ASSERT_TRUE(texture);
    EXPECT_EQ(texture->format, TextureFormat::R8_UNORM);
    EXPECT_EQ(texture->texels, gray);

    // 16-bit: big-endian samples become native 16-bit values.
    const std::vector<std::byte> deep = pattern(5 * 6 * 8, 4);
    texture = importer->import({.bytes = write_png(5, 6, 4, 16, deep), .path = "d.png"}, {}, context);
    ASSERT_TRUE(texture);
    EXPECT_EQ(texture->format, TextureFormat::R16G16B16A16_UNORM);
    for (std::size_t sample = 0; sample < deep.size() / 2; ++sample)
    {
        const auto expected = static_cast<std::uint16_t>((std::to_integer<std::uint16_t>(deep[sample * 2]) << 8U) | std::to_integer<std::uint16_t>(deep[sample * 2 + 1]));
        ASSERT_EQ(load_little_endian<std::uint16_t>(texture->texels, sample * 2), expected);
    }

    // TGA (top-left origin, BGRA) and BMP (bottom-up BGR): top row first, RGBA.
    const std::vector<std::byte> bgra = pattern(7 * 5 * 4, 5);
    texture = importer->import({.bytes = write_tga(7, 5, bgra), .path = "t.tga"}, {}, context);
    ASSERT_TRUE(texture) << texture.error().message;
    for (std::size_t texel = 0; texel < 35; ++texel)
    {
        ASSERT_EQ(texture->texels[texel * 4], bgra[texel * 4 + 2]);
        ASSERT_EQ(texture->texels[texel * 4 + 2], bgra[texel * 4]);
        ASSERT_EQ(texture->texels[texel * 4 + 3], bgra[texel * 4 + 3]);
    }
    const std::vector<std::byte> rgb = pattern(6 * 3 * 3, 6);
    texture = importer->import({.bytes = write_bmp(6, 3, rgb), .path = "b.bmp"}, {}, context);
    ASSERT_TRUE(texture);
    for (std::size_t texel = 0; texel < 18; ++texel)
    {
        ASSERT_EQ(texture->texels[texel * 4], rgb[texel * 3]);
        ASSERT_EQ(texture->texels[texel * 4 + 1], rgb[texel * 3 + 1]);
        ASSERT_EQ(texture->texels[texel * 4 + 3], std::byte{255});
    }

    // HDR: linear floats within RGBE's precision.
    std::vector<float> light(4 * 4 * 3);
    for (std::size_t index = 0; index < light.size(); ++index)
    {
        light[index] = 0.25F + static_cast<float>(index) * 0.5F;
    }
    texture = importer->import({.bytes = write_hdr(4, 4, light), .path = "l.hdr"}, {}, context);
    ASSERT_TRUE(texture);
    EXPECT_EQ(texture->format, TextureFormat::R32G32B32A32_SFLOAT);
    EXPECT_EQ(texture->color_space, TextureColorSpace::LINEAR);
    for (std::size_t texel = 0; texel < 16; ++texel)
    {
        for (std::size_t channel = 0; channel < 3; ++channel)
        {
            const float read = std::bit_cast<float>(load_little_endian<std::uint32_t>(texture->texels, (texel * 4 + channel) * 4));
            EXPECT_NEAR(read, light[texel * 3 + channel], light[texel * 3 + channel] / 64.0F + 0.02F);
        }
    }
}

TEST(AssetImportTest, ImagesOverTheLimitsAreRefusedBeforeDecoding)
{
    const std::unique_ptr<TextureImporter> importer = make_stb_image_importer();
    const std::vector<std::byte> png = write_png(64, 32, 4, 8, pattern(64 * 32 * 4, 9));
    const auto refused = [&](ImportLimits limits)
    {
        const std::expected<ImportedTexture, ImportError> texture = importer->import({.bytes = png, .path = "big.png"}, {}, ImportContext{.limits = limits});
        return !texture && texture.error().code == ImportErrorCode::LIMIT_EXCEEDED;
    };
    EXPECT_TRUE(refused({.maximum_dimension = 63}));
    EXPECT_TRUE(refused({.maximum_pixels = 64 * 32 - 1}));
    EXPECT_FALSE(refused({.maximum_pixels = 64 * 32}));

    // Not an image at all: not this format; a damaged PNG: corrupt or truncated.
    const std::vector<std::byte> text = bytes_of("hello, this is not an image");
    const std::expected<ImportedTexture, ImportError> other = importer->import({.bytes = text, .path = "x.png"}, {}, {});
    ASSERT_FALSE(other);
    EXPECT_EQ(other.error().code, ImportErrorCode::NOT_THIS_FORMAT);
    const std::expected<ImportedTexture, ImportError> cut = importer->import({.bytes = std::span{png}.first(40), .path = "big.png"}, {}, {});
    ASSERT_FALSE(cut);
    EXPECT_TRUE(cut.error().code == ImportErrorCode::TRUNCATED || cut.error().code == ImportErrorCode::CORRUPT) << to_string(cut.error().code);
}

// ================================================================================================= Shaders

constexpr std::string_view COMPUTE_SHADER = R"glsl(#version 460
layout(local_size_x = 8, local_size_y = 4, local_size_z = 1) in;
layout(constant_id = 3) const uint ITERATIONS = 7;
layout(constant_id = 1) const float SCALE = 2.5;
layout(set = 0, binding = 1) buffer Values { float values[]; } values;
layout(set = 1, binding = 0) uniform sampler2D albedo;
layout(set = 0, binding = 0, rgba8) uniform writeonly image2D target;
layout(push_constant) uniform Constants { uint count; float bias; } constants;
void main()
{
    uint index = gl_GlobalInvocationID.x;
    float sum = 0.0;
    for (uint step = 0; step < ITERATIONS; ++step)
    {
        sum += values.values[index] * SCALE + constants.bias;
    }
    values.values[index] = sum + texture(albedo, vec2(0.5)).r;
    imageStore(target, ivec2(index, 0), vec4(sum));
}
)glsl";

TEST(AssetImportTest, ComputeShadersCompileWithTheirInterface)
{
    const std::unique_ptr<ShaderImporter> importer = make_glslang_importer();
    const std::vector<std::byte> source = bytes_of(COMPUTE_SHADER);
    const std::expected<ImportedShader, ImportError> imported = importer->import({.bytes = source, .path = "blur.comp"}, {}, {});
    ASSERT_TRUE(imported) << imported.error().message;
    const ShaderAsset& shader = imported->shader;
    EXPECT_EQ(shader.stage, ShaderAssetStage::COMPUTE);
    EXPECT_EQ(shader.entry_point, "main");
    EXPECT_EQ(shader.spirv.front(), 0x07230203U);
    EXPECT_EQ(shader.workgroup_size, (std::array<std::uint32_t, 3>{8, 4, 1}));
    EXPECT_EQ(shader.push_constant_bytes, 8U);
    ASSERT_EQ(shader.bindings.size(), 3U);
    EXPECT_EQ(shader.bindings[0], (ShaderBinding{.set = 0, .binding = 0, .kind = ShaderBindingKind::STORAGE_IMAGE, .count = 1, .name = "target"}));
    EXPECT_EQ(shader.bindings[1], (ShaderBinding{.set = 0, .binding = 1, .kind = ShaderBindingKind::STORAGE_BUFFER, .count = 1, .name = "values"}));
    EXPECT_EQ(shader.bindings[2], (ShaderBinding{.set = 1, .binding = 0, .kind = ShaderBindingKind::COMBINED_IMAGE_SAMPLER, .count = 1, .name = "albedo"}));
    ASSERT_EQ(shader.constants.size(), 2U);
    EXPECT_EQ(shader.constants[0], (ShaderConstant{.id = 1, .kind = ShaderConstantKind::FLOAT, .default_value = std::bit_cast<std::uint32_t>(2.5F), .name = "SCALE"}));
    EXPECT_EQ(shader.constants[1], (ShaderConstant{.id = 3, .kind = ShaderConstantKind::UNSIGNED, .default_value = 7, .name = "ITERATIONS"}));

    // Cooked and read back: the same shader.
    const std::vector<std::byte> cooked = cook_shader(*imported);
    const std::expected<ShaderAsset, AssetError> decoded = ShaderAsset::decode({.bytes = cooked});
    ASSERT_TRUE(decoded) << decoded.error().message;
    EXPECT_EQ(*decoded, shader);
}

TEST(AssetImportTest, ShadersIncludeFilesThroughTheirFileSourceOnly)
{
    // A vertex shader including a file next to it and one from a search directory; a file outside the root refused.
    const ScratchDirectory directory{test_name()};
    std::filesystem::create_directories(directory.path() / "shaders" / "include");
    gfx::tests::write_file(directory.file("shaders/common.glsl"), bytes_of("#define SCALE 3.0\n"));
    gfx::tests::write_file(directory.file("shaders/include/transform.glsl"), bytes_of("vec4 transform(vec3 p) { return vec4(p * SCALE, 1.0); }\n"));
    gfx::tests::write_file(directory.file("secret.glsl"), bytes_of("#error leaked\n"));
    const std::string vertex = R"glsl(#version 460
#extension GL_GOOGLE_include_directive : require
#include "common.glsl"
#include <transform.glsl>
layout(location = 0) in vec3 position;
void main() { gl_Position = transform(position); }
)glsl";
    gfx::tests::write_file(directory.file("shaders/mesh.vert"), bytes_of(vertex));
    FileSource files{directory.file("shaders")};
    files.add_search_directory(directory.file("shaders/include"));
    const std::unique_ptr<ShaderImporter> importer = make_glslang_importer();
    const std::vector<std::byte> source = bytes_of(vertex);
    std::expected<ImportedShader, ImportError> imported = importer->import({.bytes = source, .path = directory.file("shaders/mesh.vert")}, {}, ImportContext{.files = &files});
    ASSERT_TRUE(imported) << imported.error().message;
    EXPECT_EQ(imported->shader.stage, ShaderAssetStage::VERTEX);
    ASSERT_EQ(imported->included_files.size(), 2U);
    EXPECT_TRUE(imported->included_files[0].ends_with("shaders/common.glsl"));
    EXPECT_TRUE(imported->included_files[1].ends_with("shaders/include/transform.glsl"));
    EXPECT_EQ(files.files_read().size(), 2U);

    // Outside the root: refused (not read).
    const std::vector<std::byte> escaping = bytes_of("#version 460\n#extension GL_GOOGLE_include_directive : require\n#include \"../secret.glsl\"\nvoid main() {}\n");
    imported = importer->import({.bytes = escaping, .path = directory.file("shaders/escape.vert")}, {}, ImportContext{.files = &files});
    ASSERT_FALSE(imported);
    EXPECT_EQ(imported.error().code, ImportErrorCode::INPUT_OUTPUT);

    // Without a FileSource: includes refused.
    imported = importer->import({.bytes = source, .path = directory.file("shaders/mesh.vert")}, {}, {});
    ASSERT_FALSE(imported);
    EXPECT_EQ(imported.error().code, ImportErrorCode::INPUT_OUTPUT);
}

TEST(AssetImportTest, ShaderErrorsAndHlslAndTheShaderConformance)
{
    const std::unique_ptr<ShaderImporter> importer = make_glslang_importer();

    // A compiler error: INVALID_CONTENT with glslang's log; no stage: UNSUPPORTED.
    const std::vector<std::byte> broken = bytes_of("#version 460\nvoid main() { undefined_function(); }\n");
    std::expected<ImportedShader, ImportError> imported = importer->import({.bytes = broken, .path = "broken.frag"}, {}, {});
    ASSERT_FALSE(imported);
    EXPECT_EQ(imported.error().code, ImportErrorCode::INVALID_CONTENT);
    EXPECT_NE(imported.error().message.find("undefined_function"), std::string::npos) << imported.error().message;
    imported = importer->import({.bytes = broken, .path = "broken.glsl"}, {}, {});
    ASSERT_FALSE(imported);
    EXPECT_EQ(imported.error().code, ImportErrorCode::UNSUPPORTED);

    // HLSL with its own entry point; a definition reaching the source.
    const std::vector<std::byte> hlsl = bytes_of(R"hlsl(
RWStructuredBuffer<float> output : register(u0);
[numthreads(WIDTH, 1, 1)]
void fill(uint3 id : SV_DispatchThreadID) { output[id.x] = id.x; }
)hlsl");
    imported = importer->import({.bytes = hlsl, .path = "fill.hlsl"},
                                {.stage = ShaderAssetStage::COMPUTE, .entry_point = "fill", .definitions = {{.name = "WIDTH", .value = "64"}}}, {});
    ASSERT_TRUE(imported) << imported.error().message;
    EXPECT_EQ(imported->shader.entry_point, "fill");
    EXPECT_EQ(imported->shader.workgroup_size[0], 64U);
    ASSERT_EQ(imported->shader.bindings.size(), 1U);
    EXPECT_EQ(imported->shader.bindings[0].kind, ShaderBindingKind::STORAGE_BUFFER);

    // The harness.
    std::vector<std::pair<std::string, std::vector<std::byte>>> corpus;
    corpus.emplace_back("blur.comp", bytes_of(COMPUTE_SHADER));
    corpus.emplace_back("plain.frag", bytes_of("#version 460\nlayout(location = 0) out vec4 color;\nvoid main() { color = vec4(1.0); }\n"));
    check_conformance(*importer, std::span{corpus}, ShaderImportSettings{});
}

// ================================================================================================= Blobs, registry

TEST(AssetImportTest, JsonBlobsAreCanonical)
{
    const std::unique_ptr<BlobImporter> importer = make_json_blob_importer();
    const std::vector<std::byte> spaced = bytes_of("{ \"b\" : [1, 2,  3],\n  \"a\" : {\"z\": true, \"y\": null} }");
    const std::vector<std::byte> compact = bytes_of("{\"a\":{\"y\":null,\"z\":true},\"b\":[1,2,3]}");
    const std::expected<ImportedBlob, ImportError> first = importer->import({.bytes = spaced, .path = "a.json"}, {.schema = "level"}, {});
    const std::expected<ImportedBlob, ImportError> second = importer->import({.bytes = compact, .path = "b.json"}, {.schema = "level"}, {});
    ASSERT_TRUE(first && second);
    EXPECT_EQ(first->bytes, compact);
    EXPECT_EQ(first->bytes, second->bytes);
    EXPECT_EQ(first->schema, blob_schema("level"));

    // Too deep; not JSON.
    std::string deep;
    for (int level = 0; level < 100; ++level)
    {
        deep += "[";
    }
    for (int level = 0; level < 100; ++level)
    {
        deep += "]";
    }
    const std::vector<std::byte> deep_bytes = bytes_of(deep);
    std::expected<ImportedBlob, ImportError> refused = importer->import({.bytes = deep_bytes, .path = "deep.json"}, {}, {});
    ASSERT_FALSE(refused);
    EXPECT_EQ(refused.error().code, ImportErrorCode::LIMIT_EXCEEDED);
    const std::vector<std::byte> garbage = bytes_of("{\"a\": [1, 2");
    refused = importer->import({.bytes = garbage, .path = "bad.json"}, {}, {});
    ASSERT_FALSE(refused);
    EXPECT_EQ(refused.error().code, ImportErrorCode::CORRUPT);

    // Cooked and read back; the harness on JSON and binary blobs.
    const std::vector<std::byte> cooked = cook_blob(*first);
    const std::expected<BlobAsset, AssetError> decoded = BlobAsset::decode({.bytes = cooked});
    ASSERT_TRUE(decoded);
    EXPECT_EQ(decoded->schema, blob_schema("level"));
    EXPECT_EQ(decoded->bytes, compact);
    std::vector<std::pair<std::string, std::vector<std::byte>>> corpus;
    corpus.emplace_back("a.json", spaced);
    check_conformance(*importer, std::span{corpus}, BlobImportSettings{});
    std::vector<std::pair<std::string, std::vector<std::byte>>> binary_corpus;
    binary_corpus.emplace_back("table.bin", pattern(300, 7));
    check_conformance(*make_binary_blob_importer(), std::span{binary_corpus}, BlobImportSettings{.schema = "table"});
}

TEST(AssetImportTest, TheRegistryChoosesByProbeAndPin)
{
    const ImporterRegistry registry = ImporterRegistry::with_builtins();
    EXPECT_EQ(registry.importers().size(), 4U);
    Diagnostics diagnostics;
    const ImportContext context{.diagnostics = &diagnostics};
    const std::vector<std::byte> png = write_png(4, 4, 4, 8, pattern(64, 1));

    // By signature, whatever the extension; by extension (TGA); nothing recognizes text as a texture.
    EXPECT_TRUE(registry.import_texture({.bytes = png, .path = "named.whatever"}, {}, context));
    EXPECT_EQ(registry.kind_of({.bytes = png, .path = "x"}), ImportKind::TEXTURE);
    EXPECT_TRUE(registry.import_texture({.bytes = write_tga(2, 2, pattern(16, 2)), .path = "x.tga"}, {}, context));
    const std::vector<std::byte> text = bytes_of("plain text");
    const auto none = registry.import_texture({.bytes = text, .path = "notes.txt"}, {}, context);
    ASSERT_FALSE(none);
    EXPECT_EQ(none.error().code, ImportErrorCode::NOT_THIS_FORMAT);
    EXPECT_EQ(registry.kind_of({.bytes = text, .path = "notes.txt"}), std::nullopt);
    EXPECT_EQ(registry.kind_of({.bytes = bytes_of("{}"), .path = "x.json"}), ImportKind::BLOB);
    EXPECT_EQ(registry.kind_of({.bytes = bytes_of("void main() {}"), .path = "x.frag"}), ImportKind::SHADER);

    // Pinned: that importer only; an unknown pin: UNSUPPORTED.
    EXPECT_TRUE(registry.import_blob({.bytes = text, .path = "notes.txt"}, {}, context, "blob.binary"));
    const auto unknown = registry.import_blob({.bytes = text, .path = "notes.txt"}, {}, context, "blob.missing");
    ASSERT_FALSE(unknown);
    EXPECT_EQ(unknown.error().code, ImportErrorCode::UNSUPPORTED);
    EXPECT_GT(diagnostics.count(LogSeverity::INFORMATION), 0U) << "choices are noted";
}

// ================================================================================================= Cooked formats

TEST(AssetImportTest, DamagedCookedShadersAndBlobsAreRefused)
{
    const std::unique_ptr<ShaderImporter> importer = make_glslang_importer();
    const std::vector<std::byte> source = bytes_of(COMPUTE_SHADER);
    const std::expected<ImportedShader, ImportError> imported = importer->import({.bytes = source, .path = "blur.comp"}, {}, {});
    ASSERT_TRUE(imported);
    const std::vector<std::byte> cooked = cook_shader(*imported);
    for (std::size_t length = 0; length < cooked.size(); length += std::max<std::size_t>(1, cooked.size() / 97))
    {
        EXPECT_FALSE(ShaderAsset::decode({.bytes = std::span{cooked}.first(length)})) << length;
    }
    std::mt19937 random{5};
    for (std::size_t mutation = 0; mutation < 2000; ++mutation)
    {
        std::vector<std::byte> mutated = cooked;
        mutated[random() % mutated.size()] = static_cast<std::byte>(random() & 0xFFU);
        const std::expected<ShaderAsset, AssetError> decoded = ShaderAsset::decode({.bytes = mutated});
        if (!decoded)
        {
            EXPECT_TRUE(decoded.error().code == AssetErrorCode::CORRUPT || decoded.error().code == AssetErrorCode::UNSUPPORTED_VERSION);
        }
    }
    const std::vector<std::byte> blob = write_blob(9, pattern(40, 1));
    EXPECT_TRUE(BlobAsset::decode({.bytes = blob}));
    EXPECT_FALSE(BlobAsset::decode({.bytes = std::span{blob}.first(blob.size() - 1)}));
    std::vector<std::byte> wrong = blob;
    wrong[0] = std::byte{'X'};
    EXPECT_FALSE(BlobAsset::decode({.bytes = wrong}));
}

TEST(AssetImportTest, CookedShadersAndBlobsLoadThroughTheManager)
{
    // Cooked by the import side, served from memory, loaded by the runtime.
    const std::vector<std::byte> source = bytes_of(COMPUTE_SHADER);
    const std::expected<ImportedShader, ImportError> shader = make_glslang_importer()->import({.bytes = source, .path = "blur.comp"}, {}, {});
    ASSERT_TRUE(shader);
    const std::vector<std::byte> json = bytes_of("{\"speed\": 4}");
    const std::expected<ImportedBlob, ImportError> blob = make_json_blob_importer()->import({.bytes = json, .path = "s.json"}, {.schema = "settings"}, {});
    ASSERT_TRUE(blob);
    MemoryAssetSource memory;
    memory.add<ShaderAsset>({.guid = guid(1)}, cook_shader(*shader));
    memory.add<BlobAsset>({.guid = guid(2)}, cook_blob(*blob));
    AssetManager manager{AssetManagerDescription{.source = &memory}};
    manager.register_type<ShaderAsset>();
    manager.register_type<BlobAsset>();
    AssetReference<ShaderAsset> loaded_shader = manager.request<ShaderAsset>(guid(1));
    AssetReference<BlobAsset> loaded_blob = manager.request<BlobAsset>(guid(2));
    manager.pump(1);
    ASSERT_EQ(manager.state(loaded_shader), AssetState::READY);
    ASSERT_EQ(manager.state(loaded_blob), AssetState::READY);
    EXPECT_EQ(manager.get(loaded_shader), shader->shader);
    EXPECT_EQ(manager.get(loaded_blob).bytes, bytes_of("{\"speed\":4}"));
    EXPECT_EQ(manager.get(loaded_blob).schema, blob_schema("settings"));
}

} // namespace
