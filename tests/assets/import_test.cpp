// The import side (AM4): every importer through a shared conformance harness (its corpus imported, probed, deterministic,
// thread-safe, cancellable, within limits, safe on truncated and mutated input); texture.stb_image on PNG (8 and 16 bits, gray,
// RGB), TGA, BMP and Radiance HDR images written here byte by byte; shader.glslang (bindings with names, push constants,
// specialization constants, workgroup size, includes through the FileSource and refused outside its root, compiler errors,
// HLSL); blob.json made canonical; the registry's choices; the cooked formats round-tripped, refused when damaged, and loaded
// by the AssetManager. Textures (AM4.2): KTX2 written and read back in every shape and refused when damaged; texture.directxtex
// (DDS, TGA, HDR) and texture.ktx through the harness; DDS levels, faces, slices and blocks in the asset order; the swap test
// against stb_image; mip levels filtered in linear light; every BC encoder within its error; normal maps renormalized; the
// cooked bytes the same on one thread or eight; cooked textures uploaded by the AssetManager band by band.
#include "exr_writer.hpp"

#include <gtest/gtest.h>

import std;
import gfx.core.binary;
import gfx.core.jobs;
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
            ASSERT_TRUE(acceptable(result)) << "truncated to " << length << ": " << to_string(result.error().code) << " " << result.error().message;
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
            ASSERT_TRUE(acceptable(result)) << "mutation " << mutation << ": " << to_string(result.error().code) << " " << result.error().message;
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
    EXPECT_EQ(registry.importers().size(), 7U);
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

// ================================================================================================= Textures (AM4.2)

/// A DDS file with a DX10 header: @p items images (cube: 6 per cube) of @p levels levels in DXGI format @p dxgi, @p data in
/// DDS order (each item its levels, each level its slices).
auto
write_dds(std::uint32_t width,
          std::uint32_t height,
          std::uint32_t depth,
          std::uint32_t items,
          std::uint32_t levels,
          bool cube,
          std::uint32_t dxgi,
          std::span<const std::byte> data) -> std::vector<std::byte>
{
    std::vector<std::byte> dds(4 + 124 + 20);
    dds[0] = std::byte{'D'};
    dds[1] = std::byte{'D'};
    dds[2] = std::byte{'S'};
    dds[3] = std::byte{' '};
    store_little_endian<std::uint32_t>(dds, 4, 124);
    store_little_endian<std::uint32_t>(dds, 8, 0x1U | 0x2U | 0x4U | 0x1000U | 0x20000U | (depth > 1 ? 0x800000U : 0U));
    store_little_endian<std::uint32_t>(dds, 12, height);
    store_little_endian<std::uint32_t>(dds, 16, width);
    store_little_endian<std::uint32_t>(dds, 24, depth);
    store_little_endian<std::uint32_t>(dds, 28, levels);
    store_little_endian<std::uint32_t>(dds, 76, 32);
    store_little_endian<std::uint32_t>(dds, 80, 0x4);
    dds[84] = std::byte{'D'};
    dds[85] = std::byte{'X'};
    dds[86] = std::byte{'1'};
    dds[87] = std::byte{'0'};
    store_little_endian<std::uint32_t>(dds, 108, 0x1000U | (levels > 1 ? 0x400008U : 0U));
    store_little_endian<std::uint32_t>(dds, 112, cube ? 0xFE00U : (depth > 1 ? 0x200000U : 0U));
    store_little_endian<std::uint32_t>(dds, 128, dxgi);
    store_little_endian<std::uint32_t>(dds, 132, depth > 1 ? 4U : 3U);
    store_little_endian<std::uint32_t>(dds, 136, cube ? 4U : 0U);
    store_little_endian<std::uint32_t>(dds, 140, cube ? items / 6 : items);
    dds.insert(dds.end(), data.begin(), data.end());
    return dds;
}

/// A legacy DDS (no DX10 header) of one BC1 level ("DXT1").
auto
write_dxt1(std::uint32_t width,
           std::uint32_t height,
           std::span<const std::byte> blocks) -> std::vector<std::byte>
{
    std::vector<std::byte> dds(4 + 124);
    dds[0] = std::byte{'D'};
    dds[1] = std::byte{'D'};
    dds[2] = std::byte{'S'};
    dds[3] = std::byte{' '};
    store_little_endian<std::uint32_t>(dds, 4, 124);
    store_little_endian<std::uint32_t>(dds, 8, 0x1U | 0x2U | 0x4U | 0x1000U | 0x80000U);
    store_little_endian<std::uint32_t>(dds, 12, height);
    store_little_endian<std::uint32_t>(dds, 16, width);
    store_little_endian<std::uint32_t>(dds, 20, static_cast<std::uint32_t>(blocks.size()));
    store_little_endian<std::uint32_t>(dds, 76, 32);
    store_little_endian<std::uint32_t>(dds, 80, 0x4);
    dds[84] = std::byte{'D'};
    dds[85] = std::byte{'X'};
    dds[86] = std::byte{'T'};
    dds[87] = std::byte{'1'};
    store_little_endian<std::uint32_t>(dds, 108, 0x1000);
    dds.insert(dds.end(), blocks.begin(), blocks.end());
    return dds;
}

/// A texture of @p format and shape whose texels are a pattern of @p seed.
auto
make_texture(TextureFormat format,
             std::uint32_t width,
             std::uint32_t height,
             std::uint32_t depth,
             std::uint32_t layers,
             std::uint32_t faces,
             std::uint32_t levels,
             std::uint32_t seed) -> TextureAsset
{
    TextureAsset texture{};
    texture.format = format;
    texture.width = width;
    texture.height = height;
    texture.depth = depth;
    texture.layers = layers;
    texture.faces = faces;
    texture.mip_levels = levels;
    texture.texels = pattern(static_cast<std::size_t>(texture.total_bytes()), seed);
    return texture;
}

/// @p texture as an imported texture.
auto
imported_from(const TextureAsset& texture) -> ImportedTexture
{
    const bool srgb = texture.format == TextureFormat::R8G8B8A8_SRGB || texture.format == TextureFormat::BC7_SRGB_BLOCK ||
                      texture.format == TextureFormat::BC1_RGBA_SRGB_BLOCK || texture.format == TextureFormat::BC3_SRGB_BLOCK;
    return ImportedTexture{.width = texture.width,
                           .height = texture.height,
                           .depth = texture.depth,
                           .layers = texture.layers,
                           .faces = texture.faces,
                           .mip_levels = texture.mip_levels,
                           .format = texture.format,
                           .color_space = srgb ? TextureColorSpace::SRGB : TextureColorSpace::LINEAR,
                           .texels = texture.texels};
}

/// A smooth RGBA8 image: red across, green down, blue diagonal, alpha a slow wave.
auto
gradient(std::uint32_t width,
         std::uint32_t height,
         TextureFormat format = TextureFormat::R8G8B8A8_SRGB) -> ImportedTexture
{
    ImportedTexture texture{.width = width, .height = height, .format = format};
    texture.color_space = format == TextureFormat::R8G8B8A8_SRGB ? TextureColorSpace::SRGB : TextureColorSpace::LINEAR;
    texture.texels.resize(std::size_t{width} * height * 4);
    for (std::uint32_t y = 0; y < height; ++y)
    {
        for (std::uint32_t x = 0; x < width; ++x)
        {
            std::byte* texel = texture.texels.data() + (std::size_t{y} * width + x) * 4;
            texel[0] = static_cast<std::byte>(x * 255 / std::max(1U, width - 1));
            texel[1] = static_cast<std::byte>(y * 255 / std::max(1U, height - 1));
            texel[2] = static_cast<std::byte>((x + y) * 255 / std::max(1U, width + height - 2));
            texel[3] = static_cast<std::byte>(128 + static_cast<int>(100.0 * std::sin(static_cast<double>(x + 2 * y) * 0.1)));
        }
    }
    return texture;
}

TEST(TextureAssetTest, KtxTexturesRoundTripThroughTheirWriterAndReader)
{
    // Every shape — levels, layers, a cube, a volume, blocks — written with and without zstd, read back as written; the same
    // bytes for the same texture.
    const std::array textures{
        make_texture(TextureFormat::R8G8B8A8_SRGB, 13, 7, 1, 1, 1, 1, 1),
        make_texture(TextureFormat::R16G16B16A16_SFLOAT, 16, 16, 1, 3, 1, 5, 2),
        make_texture(TextureFormat::R8G8B8A8_UNORM, 8, 8, 1, 1, 6, 4, 3),
        make_texture(TextureFormat::R8_UNORM, 8, 4, 4, 1, 1, 4, 4),
        make_texture(TextureFormat::BC7_SRGB_BLOCK, 16, 12, 1, 2, 1, 2, 5),
        make_texture(TextureFormat::BC1_RGBA_UNORM_BLOCK, 9, 5, 1, 1, 1, 4, 6),
        make_texture(TextureFormat::R32G32_SFLOAT, 3, 5, 1, 1, 1, 3, 7),
    };
    for (const TextureAsset& texture : textures)
    {
        SCOPED_TRACE(to_string(texture.format));
        ASSERT_TRUE(texture.consistent());
        for (const int level : {0, TEXTURE_SUPERCOMPRESSION_LEVEL})
        {
            const std::expected<std::vector<std::byte>, AssetError> bytes = write_texture(texture, level);
            ASSERT_TRUE(bytes) << bytes.error().message;
            EXPECT_EQ(*write_texture(texture, level), *bytes);
            const std::expected<TextureAsset, AssetError> read = TextureAsset::decode(DecodeInput{.bytes = *bytes});
            ASSERT_TRUE(read) << read.error().message;
            EXPECT_EQ(read->format, texture.format);
            EXPECT_EQ(read->width, texture.width);
            EXPECT_EQ(read->height, texture.height);
            EXPECT_EQ(read->depth, texture.depth);
            EXPECT_EQ(read->layers, texture.layers);
            EXPECT_EQ(read->faces, texture.faces);
            EXPECT_EQ(read->mip_levels, texture.mip_levels);
            EXPECT_EQ(read->texels, texture.texels);
        }
    }

    // Shapes and texels that disagree are not written.
    TextureAsset short_one = textures[0];
    short_one.texels.pop_back();
    EXPECT_FALSE(write_texture(short_one));
    TextureAsset too_many_levels = textures[0];
    too_many_levels.mip_levels = 9;
    EXPECT_FALSE(write_texture(too_many_levels));
}

TEST(TextureAssetTest, DamagedKtxFilesAreRefusedNeverCrash)
{
    // Truncations and mutations of cooked KTX2 files: an error or a texture, never a crash; plain garbage is CORRUPT.
    for (const int level : {0, TEXTURE_SUPERCOMPRESSION_LEVEL})
    {
        const std::vector<std::byte> bytes = *write_texture(make_texture(TextureFormat::BC7_UNORM_BLOCK, 32, 16, 1, 2, 1, 6, 9), level);
        for (std::size_t step = 0; step < 64; ++step)
        {
            const std::size_t length = bytes.size() * step / 64;
            const std::expected<TextureAsset, AssetError> read = TextureAsset::decode(DecodeInput{.bytes = std::span{bytes}.first(length)});
            EXPECT_FALSE(read) << "truncated to " << length;
        }
        std::mt19937 random{7};
        for (std::size_t mutation = 0; mutation < 5000; ++mutation)
        {
            std::vector<std::byte> mutated = bytes;
            mutated[random() % mutated.size()] = static_cast<std::byte>(random() & 0xFFU);
            if (mutation % 2 == 0)
            {
                mutated[random() % std::min<std::size_t>(mutated.size(), 256)] = static_cast<std::byte>(random() & 0xFFU);
            }
            const std::expected<TextureAsset, AssetError> read = TextureAsset::decode(DecodeInput{.bytes = mutated});
            if (read)
            {
                EXPECT_TRUE(read->consistent());
            }
            else
            {
                EXPECT_TRUE(read.error().code == AssetErrorCode::CORRUPT || read.error().code == AssetErrorCode::DECODE_FAILED ||
                            read.error().code == AssetErrorCode::LIMIT_EXCEEDED || read.error().code == AssetErrorCode::OUT_OF_MEMORY)
                    << to_string(read.error().code);
            }
        }
    }
    const std::vector<std::byte> garbage = pattern(4096, 3);
    const std::expected<TextureAsset, AssetError> read = TextureAsset::decode(DecodeInput{.bytes = garbage});
    ASSERT_FALSE(read);
    EXPECT_EQ(read.error().code, AssetErrorCode::CORRUPT);
}

/// DDS files of several shapes, with the textures the importer must make of them.
auto
dds_corpus() -> std::vector<std::pair<std::string, std::vector<std::byte>>>
{
    std::vector<std::pair<std::string, std::vector<std::byte>>> corpus;
    // RGBA8 with three levels; BC7 sRGB cube with two levels (DDS order: each face its levels); a BC1 legacy file.
    corpus.emplace_back("levels.dds", write_dds(8, 4, 1, 1, 3, false, 28, pattern((8 * 4 + 4 * 2 + 2 * 1) * 4, 11)));
    corpus.emplace_back("cube.dds", write_dds(8, 8, 1, 6, 2, true, 99, pattern(6 * (4 + 1) * 16, 12)));
    corpus.emplace_back("legacy.dds", write_dxt1(8, 8, pattern(4 * 8, 13)));
    corpus.emplace_back("volume.dds", write_dds(4, 4, 4, 1, 3, false, 61, pattern(4 * 4 * 4 + 2 * 2 * 2 + 1, 14)));
    corpus.emplace_back("picture.tga", write_tga(7, 5, pattern(7 * 5 * 4, 5)));
    std::vector<float> light(4 * 4 * 3);
    for (std::size_t index = 0; index < light.size(); ++index)
    {
        light[index] = 0.25F + static_cast<float>(index) * 0.5F;
    }
    corpus.emplace_back("light.hdr", write_hdr(4, 4, light));
    return corpus;
}

TEST(TextureImportTest, TheDirectXTexAndKtxImportersPassTheConformanceHarness)
{
    const auto corpus = dds_corpus();
    check_conformance(*make_directxtex_importer(), std::span{corpus}, TextureImportSettings{});
    std::vector<std::pair<std::string, std::vector<std::byte>>> ktx;
    ktx.emplace_back("plain.ktx2", *write_texture(make_texture(TextureFormat::R8G8B8A8_SRGB, 13, 7, 1, 1, 1, 1, 21), 0));
    ktx.emplace_back("blocks.ktx2", *write_texture(make_texture(TextureFormat::BC7_UNORM_BLOCK, 16, 16, 1, 1, 1, 5, 22)));
    ktx.emplace_back("cube.ktx2", *write_texture(make_texture(TextureFormat::R16G16B16A16_SFLOAT, 4, 4, 1, 2, 6, 3, 23)));
    check_conformance(*make_ktx_importer(), std::span{ktx}, TextureImportSettings{});
}

TEST(TextureImportTest, DdsFilesKeepTheirLevelsLayersFacesAndBlocks)
{
    const std::unique_ptr<TextureImporter> importer = make_directxtex_importer();
    const ImportContext context{};

    // RGBA8 levels: one item, so DDS order is the asset order; UNORM stays linear, unless sRGB is asked for.
    const std::vector<std::byte> levels = pattern((8 * 4 + 4 * 2 + 2 * 1) * 4, 11);
    std::expected<ImportedTexture, ImportError> texture = importer->import({.bytes = write_dds(8, 4, 1, 1, 3, false, 28, levels), .path = "l.dds"}, {}, context);
    ASSERT_TRUE(texture) << texture.error().message;
    EXPECT_EQ(texture->format, TextureFormat::R8G8B8A8_UNORM);
    EXPECT_EQ(texture->color_space, TextureColorSpace::LINEAR);
    EXPECT_EQ(texture->mip_levels, 3U);
    EXPECT_EQ(texture->texels, levels);
    texture = importer->import({.bytes = write_dds(8, 4, 1, 1, 3, false, 28, levels), .path = "l.dds"}, {.color_space = TextureColorSpace::SRGB}, context);
    ASSERT_TRUE(texture);
    EXPECT_EQ(texture->format, TextureFormat::R8G8B8A8_SRGB);

    // A BC7 sRGB cube of two levels: DDS keeps each face's levels together; the asset order is level, then face.
    const std::vector<std::byte> cube = pattern(6 * (4 + 1) * 16, 12);
    texture = importer->import({.bytes = write_dds(8, 8, 1, 6, 2, true, 99, cube), .path = "c.dds"}, {}, context);
    ASSERT_TRUE(texture) << texture.error().message;
    EXPECT_EQ(texture->format, TextureFormat::BC7_SRGB_BLOCK);
    EXPECT_EQ(texture->faces, 6U);
    EXPECT_EQ(texture->layers, 1U);
    EXPECT_EQ(texture->mip_levels, 2U);
    std::vector<std::byte> expected;
    for (std::size_t level = 0; level < 2; ++level)
    {
        for (std::size_t face = 0; face < 6; ++face)
        {
            const std::size_t offset = face * 5 * 16 + (level == 0 ? 0 : 4 * 16);
            const std::size_t size = level == 0 ? 4 * 16 : 16;
            expected.insert(expected.end(), cube.begin() + static_cast<std::ptrdiff_t>(offset), cube.begin() + static_cast<std::ptrdiff_t>(offset + size));
        }
    }
    EXPECT_EQ(texture->texels, expected);

    // A legacy DXT1 file: BC1 blocks as they are; a volume of R8 slices.
    const std::vector<std::byte> blocks = pattern(4 * 8, 13);
    texture = importer->import({.bytes = write_dxt1(8, 8, blocks), .path = "d.dds"}, {}, context);
    ASSERT_TRUE(texture) << texture.error().message;
    EXPECT_EQ(texture->format, TextureFormat::BC1_RGBA_UNORM_BLOCK);
    EXPECT_EQ(texture->texels, blocks);
    const std::vector<std::byte> slices = pattern(4 * 4 * 4 + 2 * 2 * 2 + 1, 14);
    texture = importer->import({.bytes = write_dds(4, 4, 4, 1, 3, false, 61, slices), .path = "v.dds"}, {}, context);
    ASSERT_TRUE(texture) << texture.error().message;
    EXPECT_EQ(texture->format, TextureFormat::R8_UNORM);
    EXPECT_EQ(texture->depth, 4U);
    EXPECT_EQ(texture->texels, slices);

    // BGRA becomes RGBA (a format TextureFormat lacks, converted).
    const std::vector<std::byte> bgra = pattern(4 * 2 * 4, 15);
    texture = importer->import({.bytes = write_dds(4, 2, 1, 1, 1, false, 87, bgra), .path = "b.dds"}, {}, context);
    ASSERT_TRUE(texture) << texture.error().message;
    EXPECT_EQ(texture->format, TextureFormat::R8G8B8A8_UNORM);
    for (std::size_t texel = 0; texel < 8; ++texel)
    {
        EXPECT_EQ(texture->texels[texel * 4], bgra[texel * 4 + 2]);
        EXPECT_EQ(texture->texels[texel * 4 + 1], bgra[texel * 4 + 1]);
        EXPECT_EQ(texture->texels[texel * 4 + 2], bgra[texel * 4]);
        EXPECT_EQ(texture->texels[texel * 4 + 3], bgra[texel * 4 + 3]);
    }
}

TEST(TextureImportTest, DirectXTexAndStbImageReadTheSameImages)
{
    // The swap test: TGA identical texel for texel; Radiance HDR within one step of RGBE's 8-bit mantissas.
    const ImportContext context{};
    const std::vector<std::byte> tga = write_tga(7, 5, pattern(7 * 5 * 4, 5));
    const std::expected<ImportedTexture, ImportError> stb_tga = make_stb_image_importer()->import({.bytes = tga, .path = "p.tga"}, {}, context);
    const std::expected<ImportedTexture, ImportError> dxtex_tga = make_directxtex_importer()->import({.bytes = tga, .path = "p.tga"}, {}, context);
    ASSERT_TRUE(stb_tga);
    ASSERT_TRUE(dxtex_tga) << dxtex_tga.error().message;
    EXPECT_EQ(*stb_tga, *dxtex_tga);

    std::vector<float> light(5 * 3 * 3);
    for (std::size_t index = 0; index < light.size(); ++index)
    {
        light[index] = 0.01F + static_cast<float>(index * index) * 0.37F;
    }
    const std::vector<std::byte> hdr = write_hdr(5, 3, light);
    const std::expected<ImportedTexture, ImportError> stb_hdr = make_stb_image_importer()->import({.bytes = hdr, .path = "l.hdr"}, {}, context);
    const std::expected<ImportedTexture, ImportError> dxtex_hdr = make_directxtex_importer()->import({.bytes = hdr, .path = "l.hdr"}, {}, context);
    ASSERT_TRUE(stb_hdr);
    ASSERT_TRUE(dxtex_hdr) << dxtex_hdr.error().message;
    ASSERT_EQ(dxtex_hdr->format, TextureFormat::R32G32B32A32_SFLOAT);
    ASSERT_EQ(dxtex_hdr->texels.size(), stb_hdr->texels.size());
    for (std::size_t texel = 0; texel < 15; ++texel)
    {
        for (std::size_t channel = 0; channel < 4; ++channel)
        {
            float stb = 0.0F;
            float dxtex = 0.0F;
            std::memcpy(&stb, stb_hdr->texels.data() + (texel * 4 + channel) * 4, 4);
            std::memcpy(&dxtex, dxtex_hdr->texels.data() + (texel * 4 + channel) * 4, 4);
            const float largest = std::max({light[texel * 3], light[texel * 3 + 1], light[texel * 3 + 2], 1.0F});
            EXPECT_NEAR(stb, dxtex, largest / 128.0F) << "texel " << texel << " channel " << channel;
        }
    }
}

TEST(TextureCookTest, MipLevelsAreMadeAndFilteredInLinearLight)
{
    // A 2 × 2 black-and-white checker: its 1 × 1 level is mid-gray in linear light (sRGB 188), 128 when linear.
    const std::vector<std::byte> checker{std::byte{0}, std::byte{0}, std::byte{0}, std::byte{255}, std::byte{255}, std::byte{255}, std::byte{255}, std::byte{255},
                                         std::byte{255}, std::byte{255}, std::byte{255}, std::byte{255}, std::byte{0}, std::byte{0}, std::byte{0}, std::byte{255}};
    const TextureCookSettings keep{.encoding = TextureEncoding::KEEP};
    ImportedTexture srgb{.width = 2, .height = 2, .format = TextureFormat::R8G8B8A8_SRGB, .color_space = TextureColorSpace::SRGB, .texels = checker};
    std::expected<TextureAsset, ImportError> processed = process_texture(srgb, keep);
    ASSERT_TRUE(processed) << processed.error().message;
    ASSERT_EQ(processed->mip_levels, 2U);
    EXPECT_NEAR(std::to_integer<int>(processed->image(1)[0]), 188, 1);
    EXPECT_EQ(std::to_integer<int>(processed->image(1)[3]), 255);
    ImportedTexture linear = srgb;
    linear.format = TextureFormat::R8G8B8A8_UNORM;
    processed = process_texture(linear, keep);
    ASSERT_TRUE(processed);
    EXPECT_NEAR(std::to_integer<int>(processed->image(1)[0]), 128, 1);

    // A full chain whatever the size (13 × 7: four levels), down to 1 × 1; none made when asked not to or already there.
    processed = process_texture(gradient(13, 7), keep);
    ASSERT_TRUE(processed);
    EXPECT_EQ(processed->mip_levels, 4U);
    EXPECT_TRUE(processed->consistent());
    processed = process_texture(gradient(13, 7), TextureCookSettings{.encoding = TextureEncoding::KEEP, .generate_mipmaps = false});
    ASSERT_TRUE(processed);
    EXPECT_EQ(processed->mip_levels, 1U);
    for (const MipmapFilter filter : {MipmapFilter::BOX, MipmapFilter::LINEAR, MipmapFilter::CUBIC})
    {
        processed = process_texture(gradient(64, 32), TextureCookSettings{.encoding = TextureEncoding::KEEP, .filter = filter});
        ASSERT_TRUE(processed) << to_string(filter) << ": " << processed.error().message;
        EXPECT_EQ(processed->mip_levels, 7U);
    }

    // Arrays, cubes and volumes keep their images apart.
    processed = process_texture(imported_from(make_texture(TextureFormat::R8G8B8A8_UNORM, 8, 8, 1, 2, 6, 1, 31)), keep);
    ASSERT_TRUE(processed) << processed.error().message;
    EXPECT_EQ(processed->mip_levels, 4U);
    EXPECT_EQ(processed->faces, 6U);
    EXPECT_EQ(processed->layers, 2U);
    processed = process_texture(imported_from(make_texture(TextureFormat::R32G32B32A32_SFLOAT, 8, 8, 8, 1, 1, 1, 32)), keep);
    ASSERT_TRUE(processed) << processed.error().message;
    EXPECT_EQ(processed->mip_levels, 4U);
    EXPECT_EQ(processed->level_depth(1), 4U);
}

TEST(TextureCookTest, BlockEncodersStayCloseToTheirSources)
{
    // Each encoder on a smooth image, decoded again: errors within what its format can hold.
    const auto encoded_error = [](const ImportedTexture& source,
                                  TextureEncoding encoding,
                                  BlockCompressionQuality quality,
                                  std::size_t channel,
                                  std::size_t stride) -> int
    {
        const std::expected<TextureAsset, ImportError> processed =
            process_texture(source, TextureCookSettings{.encoding = encoding, .generate_mipmaps = false, .quality = quality});
        EXPECT_TRUE(processed) << processed.error().message;
        if (!processed)
        {
            return 1000;
        }
        const std::expected<ImportedTexture, ImportError> decoded = decode_texture_blocks(imported_from(*processed));
        EXPECT_TRUE(decoded) << decoded.error().message;
        if (!decoded)
        {
            return 1000;
        }
        // Sources of other widths compared channel to channel through the decoded format's stride.
        const std::size_t decoded_stride = texture_format_block(decoded->format).bytes;
        int largest = 0;
        for (std::size_t texel = 0; texel < std::size_t{source.width} * source.height; ++texel)
        {
            largest = std::max(largest, std::abs(std::to_integer<int>(decoded->texels[texel * decoded_stride + channel]) -
                                                 std::to_integer<int>(source.texels[texel * stride + channel])));
        }
        return largest;
    };
    const ImportedTexture color = gradient(64, 64);
    for (std::size_t channel = 0; channel < 4; ++channel)
    {
        SCOPED_TRACE(channel);
        EXPECT_LE(encoded_error(color, TextureEncoding::BC7, BlockCompressionQuality::HIGH, channel, 4), 12);
        EXPECT_LE(encoded_error(color, TextureEncoding::BC7, BlockCompressionQuality::FAST, channel, 4), 12);
        EXPECT_LE(encoded_error(color, TextureEncoding::BC3, BlockCompressionQuality::HIGH, channel, 4), channel == 3 ? 8 : 20);
    }
    // BC1's alpha is one bit (texels under half transparent black): an opaque image.
    ImportedTexture opaque = color;
    for (std::size_t texel = 0; texel < opaque.texels.size() / 4; ++texel)
    {
        opaque.texels[texel * 4 + 3] = std::byte{255};
    }
    for (std::size_t channel = 0; channel < 4; ++channel)
    {
        EXPECT_LE(encoded_error(opaque, TextureEncoding::BC1, BlockCompressionQuality::HIGH, channel, 4), 20) << channel;
    }
    ImportedTexture single{.width = 32, .height = 32, .format = TextureFormat::R8_UNORM};
    ImportedTexture pair{.width = 32, .height = 32, .format = TextureFormat::R8G8_UNORM};
    for (std::uint32_t texel = 0; texel < 32 * 32; ++texel)
    {
        single.texels.push_back(static_cast<std::byte>((texel % 32) * 8));
        pair.texels.push_back(static_cast<std::byte>((texel % 32) * 8));
        pair.texels.push_back(static_cast<std::byte>((texel / 32) * 8));
    }
    EXPECT_LE(encoded_error(single, TextureEncoding::BC4, BlockCompressionQuality::HIGH, 0, 1), 4);
    EXPECT_LE(encoded_error(pair, TextureEncoding::BC5, BlockCompressionQuality::HIGH, 0, 2), 4);
    EXPECT_LE(encoded_error(pair, TextureEncoding::BC5, BlockCompressionQuality::HIGH, 1, 2), 4);

    // BC6H: smooth light within 10 % (one line through RGB per block: red changing across and green down cannot both be
    // followed exactly).
    ImportedTexture light{.width = 16, .height = 16, .format = TextureFormat::R32G32B32A32_SFLOAT};
    for (std::uint32_t texel = 0; texel < 16 * 16; ++texel)
    {
        const float x = static_cast<float>(texel % 16);
        const float y = static_cast<float>(texel / 16);
        const std::array<float, 4> values{0.5F + x * 0.05F, 1.0F + y * 0.3F, 2.0F + (x + y) * 0.02F, 1.0F};
        const auto* bytes = reinterpret_cast<const std::byte*>(values.data());
        light.texels.insert(light.texels.end(), bytes, bytes + 16);
    }
    const std::expected<TextureAsset, ImportError> hdr = process_texture(light, TextureCookSettings{.generate_mipmaps = false});
    ASSERT_TRUE(hdr) << hdr.error().message;
    EXPECT_EQ(hdr->format, TextureFormat::BC6H_UFLOAT_BLOCK);
    const std::expected<ImportedTexture, ImportError> decoded = decode_texture_blocks(imported_from(*hdr));
    ASSERT_TRUE(decoded);
    for (std::size_t value = 0; value < 16 * 16 * 4; ++value)
    {
        if (value % 4 == 3)
        {
            continue;
        }
        float original = 0.0F;
        float result = 0.0F;
        std::memcpy(&original, light.texels.data() + value * 4, 4);
        std::memcpy(&result, decoded->texels.data() + value * 4, 4);
        EXPECT_NEAR(result, original, 0.01F + original * 0.1F) << value;
    }
}

TEST(TextureCookTest, AutomaticEncodingsFollowTheContent)
{
    const TextureCookSettings color{};
    EXPECT_EQ(cooked_texture_format(TextureFormat::R8G8B8A8_SRGB, color), TextureFormat::BC7_SRGB_BLOCK);
    EXPECT_EQ(cooked_texture_format(TextureFormat::R8G8B8A8_UNORM, color), TextureFormat::BC7_UNORM_BLOCK);
    EXPECT_EQ(cooked_texture_format(TextureFormat::R32G32B32A32_SFLOAT, color), TextureFormat::BC6H_UFLOAT_BLOCK);
    EXPECT_EQ(cooked_texture_format(TextureFormat::R8_UNORM, color), TextureFormat::BC4_UNORM_BLOCK);
    EXPECT_EQ(cooked_texture_format(TextureFormat::BC3_SRGB_BLOCK, color), TextureFormat::BC3_SRGB_BLOCK);
    EXPECT_EQ(cooked_texture_format(TextureFormat::R8G8B8A8_UNORM, {.content = TextureContent::NORMAL_MAP}), TextureFormat::BC5_UNORM_BLOCK);
    EXPECT_EQ(cooked_texture_format(TextureFormat::R8G8_UNORM, {.content = TextureContent::DATA}), TextureFormat::BC5_UNORM_BLOCK);
    EXPECT_EQ(cooked_texture_format(TextureFormat::R32_SFLOAT, {.content = TextureContent::DATA}), TextureFormat::R32_SFLOAT);
    EXPECT_EQ(cooked_texture_format(TextureFormat::R8G8B8A8_SRGB, {.encoding = TextureEncoding::KEEP}), TextureFormat::R8G8B8A8_SRGB);
    EXPECT_EQ(cooked_texture_format(TextureFormat::R8G8B8A8_SRGB, {.encoding = TextureEncoding::BC1}), TextureFormat::BC1_RGBA_SRGB_BLOCK);

    // A BC source that must change is decoded first; one that stays is copied as it is (blocks untouched).
    const ImportedTexture blocks = imported_from(make_texture(TextureFormat::BC7_SRGB_BLOCK, 8, 8, 1, 1, 1, 4, 41));
    const std::expected<TextureAsset, ImportError> kept = process_texture(blocks, color);
    ASSERT_TRUE(kept);
    EXPECT_EQ(kept->texels, blocks.texels);
    const std::expected<TextureAsset, ImportError> changed = process_texture(blocks, {.encoding = TextureEncoding::BC1});
    ASSERT_TRUE(changed) << changed.error().message;
    EXPECT_EQ(changed->format, TextureFormat::BC1_RGBA_SRGB_BLOCK);
    EXPECT_EQ(changed->mip_levels, 4U);

    // ASTC sources are not decoded here; damaged shapes are refused.
    const ImportedTexture astc = imported_from(make_texture(TextureFormat::ASTC_4x4_SRGB_BLOCK, 8, 8, 1, 1, 1, 1, 42));
    const std::expected<TextureAsset, ImportError> refused = process_texture(astc, {.encoding = TextureEncoding::BC7});
    ASSERT_FALSE(refused);
    EXPECT_EQ(refused.error().code, ImportErrorCode::UNSUPPORTED);
    ImportedTexture damaged = gradient(8, 8);
    damaged.texels.pop_back();
    ASSERT_FALSE(process_texture(damaged, color));
    EXPECT_EQ(process_texture(damaged, color).error().code, ImportErrorCode::INVALID_CONTENT);
}

TEST(TextureCookTest, NormalMapsBecomeBc5WithRenormalizedMipLevels)
{
    // Normals alternating between +x and +y: their average shortens; the cooked level 1 is unit length again.
    ImportedTexture normals{.width = 8, .height = 8, .format = TextureFormat::R8G8B8A8_UNORM};
    for (std::uint32_t texel = 0; texel < 64; ++texel)
    {
        const bool along_x = (texel + texel / 8) % 2 == 0;
        normals.texels.push_back(std::byte{along_x ? std::uint8_t{255} : std::uint8_t{128}});
        normals.texels.push_back(std::byte{along_x ? std::uint8_t{128} : std::uint8_t{255}});
        normals.texels.push_back(std::byte{128});
        normals.texels.push_back(std::byte{255});
    }
    const std::expected<TextureAsset, ImportError> kept = process_texture(normals, {.encoding = TextureEncoding::KEEP, .content = TextureContent::NORMAL_MAP});
    ASSERT_TRUE(kept) << kept.error().message;
    for (std::uint32_t level = 1; level < kept->mip_levels; ++level)
    {
        const std::span<const std::byte> texels = kept->image(level);
        for (std::size_t texel = 0; texel < texels.size() / 4; ++texel)
        {
            const auto component = [&](std::size_t index) { return static_cast<float>(std::to_integer<int>(texels[texel * 4 + index])) / 127.5F - 1.0F; };
            const float length = std::sqrt(component(0) * component(0) + component(1) * component(1) + component(2) * component(2));
            EXPECT_NEAR(length, 1.0F, 0.02F) << "level " << level << " texel " << texel;
        }
    }
    const std::expected<TextureAsset, ImportError> cooked = process_texture(normals, {.content = TextureContent::NORMAL_MAP});
    ASSERT_TRUE(cooked) << cooked.error().message;
    EXPECT_EQ(cooked->format, TextureFormat::BC5_UNORM_BLOCK);
    EXPECT_EQ(cooked->mip_levels, 4U);
}

TEST(TextureCookTest, CookedBytesDoNotDependOnTheNumberOfThreads)
{
    // Bands encoded on one thread or eight: the same KTX2 bytes (sizes not multiples of the block or the band).
    const ImportedTexture source = gradient(301, 203);
    const TextureCookSettings settings{.quality = BlockCompressionQuality::FAST};
    const std::expected<std::vector<std::byte>, ImportError> alone = cook_texture(source, settings);
    ASSERT_TRUE(alone) << alone.error().message;
    ThreadJobScheduler scheduler{8};
    const std::expected<std::vector<std::byte>, ImportError> together = cook_texture(source, settings, &scheduler);
    ASSERT_TRUE(together) << together.error().message;
    EXPECT_EQ(*alone, *together);
    EXPECT_EQ(*cook_texture(source, settings, &scheduler), *alone);
    const std::expected<TextureAsset, AssetError> read = TextureAsset::decode(DecodeInput{.bytes = *alone});
    ASSERT_TRUE(read);
    EXPECT_EQ(read->format, TextureFormat::BC7_SRGB_BLOCK);
    EXPECT_EQ(read->mip_levels, 9U);
    EXPECT_LT(alone->size(), read->texels.size());
}

TEST(TextureCookTest, CookedTexturesAreLoadedAndUploadedByTheManager)
{
    // A BC7 texture with its chain and an RGBA cube, uploaded through 1 KiB of staging a frame: several frames, every byte
    // copied once, each image band by band; released, their textures destroyed.
    const std::expected<TextureAsset, ImportError> color = process_texture(gradient(64, 48), TextureCookSettings{.quality = BlockCompressionQuality::FAST});
    ASSERT_TRUE(color);
    const TextureAsset cube = make_texture(TextureFormat::R8G8B8A8_UNORM, 16, 16, 1, 1, 6, 5, 51);
    MemoryAssetSource memory;
    memory.add<TextureAsset>({.guid = guid(1)}, *write_texture(*color));
    memory.add<TextureAsset>({.guid = guid(2)}, *write_texture(cube));
    SimulatedGpuSink sink{{.staging_bytes_per_frame = 1024, .fence_latency_frames = 1}};
    AssetManager manager{AssetManagerDescription{.source = &memory, .gpu = &sink}};
    manager.register_type<TextureAsset>();
    AssetReference<TextureAsset> first = manager.request<TextureAsset>(guid(1));
    AssetReference<TextureAsset> second = manager.request<TextureAsset>(guid(2));
    std::uint64_t frame = 0;
    while ((manager.state(first) != AssetState::READY || manager.state(second) != AssetState::READY) && frame < 400)
    {
        manager.pump(++frame);
    }
    ASSERT_EQ(manager.state(first), AssetState::READY);
    ASSERT_EQ(manager.state(second), AssetState::READY);
    EXPECT_GE(frame, (color->total_bytes() + cube.total_bytes()) / 1024) << "at most 1 KiB of staging a frame";
    EXPECT_EQ(manager.get(first).texels, color->texels);
    EXPECT_EQ(manager.get(second).texels, cube.texels);
    EXPECT_TRUE(manager.get(first).texture);
    EXPECT_TRUE(manager.get(second).texture);
    const GpuSinkStatistics statistics = sink.statistics();
    EXPECT_EQ(statistics.textures_created, 2U);
    EXPECT_EQ(statistics.bytes_copied, color->total_bytes() + cube.total_bytes());
    EXPECT_EQ(statistics.misuses, 0U);
    EXPECT_EQ(manager.statistics().gpu_bytes, color->total_bytes() + cube.total_bytes());
    first.reset();
    second.reset();
    manager.pump(++frame);
    EXPECT_EQ(manager.evict_unreferenced(2), 2U);
    for (std::uint32_t extra = 0; extra < 4; ++extra)
    {
        manager.pump(++frame);
    }
    EXPECT_EQ(sink.statistics().live_textures, 0U);
    EXPECT_EQ(sink.statistics().misuses, 0U);
}

// ================================================================================================= OpenEXR (AM4.3)

/// An EXR file of @p rgba (see gfx_test_write_exr()).
auto
write_exr(std::uint32_t width,
          std::uint32_t height,
          std::span<const float> rgba,
          const char* channels,
          bool half,
          int compression,
          bool tiled,
          int x = 0,
          int y = 0) -> std::vector<std::byte>
{
    std::vector<std::byte> bytes;
    const int written = gfx_test_write_exr(width, height, rgba.data(), channels, half ? 1 : 0, compression, tiled ? 1 : 0, x, y, &bytes,
                                           [](void* context, const char* data, unsigned long long count)
                                           {
                                               auto* output = static_cast<std::vector<std::byte>*>(context);
                                               const auto* begin = reinterpret_cast<const std::byte*>(data);
                                               output->insert(output->end(), begin, begin + count);
                                           });
    EXPECT_EQ(written, 0);
    return bytes;
}

/// Light whose values are exact in half precision (multiples of 1/64 up to 32).
auto
exr_light(std::uint32_t width,
          std::uint32_t height) -> std::vector<float>
{
    std::vector<float> rgba(std::size_t{width} * height * 4);
    for (std::size_t index = 0; index < rgba.size(); ++index)
    {
        rgba[index] = static_cast<float>((index * 37) % 2048) / 64.0F;
    }
    return rgba;
}

/// EXR files of several layouts and compressions.
auto
exr_corpus() -> std::vector<std::pair<std::string, std::vector<std::byte>>>
{
    std::vector<std::pair<std::string, std::vector<std::byte>>> corpus;
    const std::vector<float> light = exr_light(23, 17);
    corpus.emplace_back("plain.exr", write_exr(23, 17, light, "RGBA", false, 0, false));
    corpus.emplace_back("zip.exr", write_exr(23, 17, light, "RGB", true, 3, false));
    corpus.emplace_back("piz_tiles.exr", write_exr(23, 17, light, "RGBA", true, 4, true));
    corpus.emplace_back("luminance.exr", write_exr(23, 17, light, "Y", false, 2, false, 5, -3));
    return corpus;
}

TEST(TextureImportTest, OpenExrImagesAreReadInEveryLayoutAndCompression)
{
    const std::unique_ptr<TextureImporter> importer = make_openexr_importer();
    const ImportContext context{};
    const std::vector<float> light = exr_light(23, 17);
    struct Case
    {
        const char* channels;
        bool half;
        int compression;
        bool tiled;
        int x;
        int y;
    };
    for (const Case& layout : {Case{"RGBA", false, 0, false, 0, 0}, Case{"RGBA", true, 3, false, 0, 0}, Case{"RGBA", true, 4, true, 0, 0},
                               Case{"RGB", false, 1, true, 0, 0}, Case{"RGBA", false, 2, false, 7, 11}, Case{"Y", true, 3, false, -4, 2}})
    {
        SCOPED_TRACE(std::format("{} half {} compression {} tiled {}", layout.channels, layout.half, layout.compression, layout.tiled));
        const std::vector<std::byte> file = write_exr(23, 17, light, layout.channels, layout.half, layout.compression, layout.tiled, layout.x, layout.y);
        const std::expected<ImportedTexture, ImportError> texture = importer->import({.bytes = file, .path = "light.exr"}, {}, context);
        ASSERT_TRUE(texture) << texture.error().message;
        EXPECT_EQ(texture->width, 23U);
        EXPECT_EQ(texture->height, 17U);
        EXPECT_EQ(texture->format, TextureFormat::R32G32B32A32_SFLOAT);
        EXPECT_EQ(texture->color_space, TextureColorSpace::LINEAR);
        const std::string_view channels{layout.channels};
        for (std::size_t texel = 0; texel < 23 * 17; ++texel)
        {
            std::array<float, 4> read{};
            std::memcpy(read.data(), texture->texels.data() + texel * 16, 16);
            for (std::size_t channel = 0; channel < 4; ++channel)
            {
                float expected = light[texel * 4 + channel];
                if (channels == "Y")
                {
                    expected = channel == 3 ? 1.0F : light[texel * 4];
                }
                else if (channel == 3 && channels == "RGB")
                {
                    expected = 1.0F;
                }
                ASSERT_EQ(read[channel], expected) << "texel " << texel << " channel " << channel;
            }
        }
    }

    // Not EXR: NOT_THIS_FORMAT; truncated: CORRUPT; over the limits before decoding.
    const std::vector<std::byte> png = write_png(4, 4, 4, 8, pattern(64, 1));
    std::expected<ImportedTexture, ImportError> refused = importer->import({.bytes = png, .path = "a.exr"}, {}, context);
    ASSERT_FALSE(refused);
    EXPECT_EQ(refused.error().code, ImportErrorCode::NOT_THIS_FORMAT);
    const std::vector<std::byte> file = write_exr(23, 17, light, "RGBA", true, 3, false);
    refused = importer->import({.bytes = std::span{file}.first(file.size() / 2), .path = "a.exr"}, {}, context);
    ASSERT_FALSE(refused);
    EXPECT_EQ(refused.error().code, ImportErrorCode::CORRUPT);
    refused = importer->import({.bytes = file, .path = "a.exr"}, {}, ImportContext{.limits = {.maximum_dimension = 20}});
    ASSERT_FALSE(refused);
    EXPECT_EQ(refused.error().code, ImportErrorCode::LIMIT_EXCEEDED);

    // Through the harness, and cooked: BC6H by default.
    const auto corpus = exr_corpus();
    check_conformance(*importer, std::span{corpus}, TextureImportSettings{});
    const std::expected<ImportedTexture, ImportError> imported = importer->import({.bytes = corpus[1].second, .path = "zip.exr"}, {}, context);
    ASSERT_TRUE(imported);
    const std::expected<TextureAsset, ImportError> cooked = process_texture(*imported, TextureCookSettings{.quality = BlockCompressionQuality::FAST});
    ASSERT_TRUE(cooked) << cooked.error().message;
    EXPECT_EQ(cooked->format, TextureFormat::BC6H_UFLOAT_BLOCK);
    EXPECT_EQ(cooked->mip_levels, 5U);
}

} // namespace
