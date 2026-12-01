// TextureAsset: KTX2 read and written through libktx (ktx_codec.hpp), uploaded through the GpuSink in bands of block rows.
module;

#include "ktx_codec.hpp"

module gfx.assets.types;

import std;
import gfx.assets.enums;
import gfx.assets.handles;
import gfx.assets.errors;
import gfx.assets.core;

namespace gfx::assets
{

namespace
{

/// Whether @p value is a format of TextureFormat (UNDEFINED excluded).
[[nodiscard]] auto
known_format(std::uint32_t value) noexcept -> bool
{
    return value != 0 && std::ranges::any_of(EnumerationTraits<TextureFormat>::NAMES,
                                             [value](const auto& name) { return std::to_underlying(name.value) == value; });
}

/// The error a reader status becomes.
[[nodiscard]] auto
read_error(int status) noexcept -> AssetError
{
    switch (status)
    {
        case GFX_KTX_NOT_KTX:
            return AssetError{.code = AssetErrorCode::CORRUPT, .message = "not a KTX file"};
        case GFX_KTX_CORRUPT:
            return AssetError{.code = AssetErrorCode::CORRUPT, .message = "a damaged or inconsistent KTX2 file"};
        case GFX_KTX_UNSUPPORTED:
            return AssetError{.code = AssetErrorCode::DECODE_FAILED,
                              .message = "a KTX file this build does not read (KTX1, Basis Universal, no Vulkan format)"};
        case GFX_KTX_OUT_OF_MEMORY:
            return AssetError{.code = AssetErrorCode::OUT_OF_MEMORY, .message = "out of memory reading a KTX2 file"};
        default:
            return AssetError{.code = AssetErrorCode::DECODE_FAILED, .message = "libktx failed reading a KTX2 file"};
    }
}

/// Grows the vector @p context points to to @p bytes and returns its memory.
auto
allocate_vector(void* context,
                unsigned long long bytes) -> unsigned char*
{
    auto* output = static_cast<std::vector<std::byte>*>(context);
    try
    {
        output->resize(static_cast<std::size_t>(bytes));
    }
    catch (...)
    {
        return nullptr;
    }
    return reinterpret_cast<unsigned char*>(output->data());
}

/// The number of mip levels a full chain of @p width × @p height × @p depth has.
[[nodiscard]] constexpr auto
full_chain(std::uint32_t width,
           std::uint32_t height,
           std::uint32_t depth) noexcept -> std::uint32_t
{
    return static_cast<std::uint32_t>(std::bit_width(std::max({width, height, depth})));
}

/// Why the shape of @p texture is refused, or NONE.
[[nodiscard]] auto
shape_error(const TextureAsset& texture) noexcept -> AssetError
{
    if (!known_format(std::to_underlying(texture.format)))
    {
        return AssetError{.code = AssetErrorCode::DECODE_FAILED, .message = "a texture format outside TextureFormat"};
    }
    if (texture.width == 0 || texture.height == 0 || texture.depth == 0 || texture.layers == 0 || texture.mip_levels == 0 ||
        (texture.faces != 1 && texture.faces != 6))
    {
        return AssetError{.code = AssetErrorCode::CORRUPT, .message = "a texture without texels, or with 2 to 5 faces"};
    }
    if (texture.faces == 6 && (texture.width != texture.height || texture.depth != 1))
    {
        return AssetError{.code = AssetErrorCode::CORRUPT, .message = "a cube texture whose faces are not square, or deeper than one slice"};
    }
    if (texture.depth > 1 && texture.layers > 1)
    {
        return AssetError{.code = AssetErrorCode::CORRUPT, .message = "a volume texture with array layers"};
    }
    if (texture.mip_levels > full_chain(texture.width, texture.height, texture.depth))
    {
        return AssetError{.code = AssetErrorCode::CORRUPT, .message = "more mip levels than the texture's size allows"};
    }
    if (texture.width > MAXIMUM_TEXTURE_DIMENSION || texture.height > MAXIMUM_TEXTURE_DIMENSION || texture.depth > MAXIMUM_TEXTURE_DIMENSION ||
        texture.layers > MAXIMUM_TEXTURE_LAYERS)
    {
        return AssetError{.code = AssetErrorCode::LIMIT_EXCEEDED, .message = "a texture larger than MAXIMUM_TEXTURE_DIMENSION or MAXIMUM_TEXTURE_LAYERS"};
    }
    if (texture.total_bytes() > MAXIMUM_TEXTURE_BYTES)
    {
        return AssetError{.code = AssetErrorCode::LIMIT_EXCEEDED, .message = "a texture of more than MAXIMUM_TEXTURE_BYTES"};
    }
    return AssetError{};
}

} // namespace

auto
TextureAsset::decode(const DecodeInput& input) -> std::expected<TextureAsset, AssetError>
{
    // The header and metadata first; the texels only once the shape is accepted.
    GfxKtxReader* reader = nullptr;
    GfxKtxShape shape{};
    const int opened = gfx_ktx_open(reinterpret_cast<const unsigned char*>(input.bytes.data()), input.bytes.size(), &reader, &shape, nullptr);
    if (opened != GFX_KTX_OK)
    {
        return std::unexpected(read_error(opened));
    }
    const std::unique_ptr<GfxKtxReader, decltype(&gfx_ktx_close)> closer{reader, &gfx_ktx_close};
    TextureAsset texture{};
    texture.width = shape.width;
    texture.height = shape.height;
    texture.depth = shape.depth;
    texture.layers = shape.layers;
    texture.faces = shape.faces;
    texture.mip_levels = shape.levels;
    texture.format = static_cast<TextureFormat>(shape.format);
    if (const AssetError error = shape_error(texture))
    {
        return std::unexpected(error);
    }
    if (allocate_vector(&texture.texels, texture.total_bytes()) == nullptr)
    {
        return std::unexpected(AssetError{.code = AssetErrorCode::OUT_OF_MEMORY, .message = "out of memory for a texture's texels"});
    }
    const int loaded = gfx_ktx_load(reader, reinterpret_cast<unsigned char*>(texture.texels.data()), texture.texels.size(), nullptr);
    if (loaded != GFX_KTX_OK)
    {
        return std::unexpected(read_error(loaded));
    }
    return texture;
}

auto
TextureAsset::placeholder() -> TextureAsset
{
    TextureAsset texture{};
    texture.texels = {std::byte{0xFF}, std::byte{0x00}, std::byte{0xFF}, std::byte{0xFF}};
    return texture;
}

auto
TextureAsset::upload(GpuUploadContext& context) noexcept -> UploadResult
{
    // The texture made once, then image after image in bands of whole block rows (the last band of an image may be
    // shorter); an image too large for one frame's staging continues in the next frames.
    const std::uint64_t gpu_bytes = total_bytes();
    if (texels.empty())
    {
        return UploadResult{.status = UploadStatus::DONE};
    }
    if (!texture)
    {
        GpuTextureFlag flags = GpuTextureFlag::NONE;
        if (faces == 6)
        {
            flags = flags | GpuTextureFlag::CUBE;
        }
        if (depth > 1)
        {
            flags = flags | GpuTextureFlag::VOLUME;
        }
        const std::expected<GpuTextureHandle, AssetError> created = context.create_texture({.width = width,
                                                                                            .height = height,
                                                                                            .depth = depth,
                                                                                            .layers = layers,
                                                                                            .mip_levels = mip_levels,
                                                                                            .format = format,
                                                                                            .flags = flags,
                                                                                            .name = ASSET_TYPE_NAME});
        if (!created)
        {
            return UploadResult{.status = UploadStatus::FAILURE, .error = created.error()};
        }
        texture = *created;
    }
    const TextureFormatBlock block = texture_format_block(format);
    for (std::uint32_t level = 0; level < mip_levels; ++level)
    {
        const std::uint32_t level_width = std::max(1U, width >> level);
        const std::uint32_t level_height = std::max(1U, height >> level);
        const std::uint32_t slices = level_depth(level);
        const std::uint32_t images = layers * faces * slices;
        const std::uint64_t row_bytes = (std::uint64_t{level_width} + block.width - 1) / block.width * block.bytes;
        const std::uint32_t block_rows = (level_height + block.height - 1) / block.height;
        // Images of earlier levels are done: count them out.
        std::uint32_t first_image = 0;
        for (std::uint32_t earlier = 0; earlier < level; ++earlier)
        {
            first_image += layers * faces * level_depth(earlier);
        }
        while (uploaded_images < first_image + images)
        {
            const std::uint32_t index = uploaded_images - first_image;
            const std::uint32_t slice = index % slices;
            const std::uint32_t array_layer = index / slices;
            const auto band = static_cast<std::uint32_t>(std::min<std::uint64_t>(block_rows - uploaded_rows, context.largest_staging() / row_bytes));
            if (band == 0)
            {
                return UploadResult{.status = UploadStatus::FAILURE,
                                    .gpu_bytes = gpu_bytes,
                                    .error = AssetError{.code = AssetErrorCode::UPLOAD_FAILED, .message = "one block row is larger than a frame's staging"}};
            }
            const std::optional<StagingAllocation> staging = context.allocate_staging(row_bytes * band, 16);
            if (!staging)
            {
                return UploadResult{.status = UploadStatus::DEFERRED, .gpu_bytes = gpu_bytes};
            }
            const std::span<const std::byte> source = image(level, array_layer / faces, array_layer % faces, slice).subspan(
                static_cast<std::size_t>(row_bytes * uploaded_rows), static_cast<std::size_t>(row_bytes * band));
            std::ranges::copy(source, staging->bytes.begin());
            const std::uint32_t first_row = uploaded_rows * block.height;
            const std::uint32_t last_row = std::min(level_height, (uploaded_rows + band) * block.height);
            context.copy_to_texture(*staging, texture, {.mip_level = level,
                                                        .layer = array_layer,
                                                        .y = first_row,
                                                        .z = slice,
                                                        .width = level_width,
                                                        .height = last_row - first_row,
                                                        .depth = 1});
            uploaded_rows += band;
            if (uploaded_rows == block_rows)
            {
                uploaded_rows = 0;
                ++uploaded_images;
            }
        }
    }
    return UploadResult{.status = UploadStatus::DONE, .gpu_bytes = gpu_bytes};
}

void
TextureAsset::release_gpu(GpuSink& sink) noexcept
{
    if (texture)
    {
        sink.destroy(texture);
        texture = {};
    }
    uploaded_images = 0;
    uploaded_rows = 0;
}

auto
TextureAsset::consistent() const noexcept -> bool
{
    return !shape_error(*this) && texels.size() == total_bytes();
}

auto
write_texture(const TextureAsset& texture,
              int supercompression_level) -> std::expected<std::vector<std::byte>, AssetError>
{
    if (!texture.consistent())
    {
        return std::unexpected(AssetError{.code = AssetErrorCode::DECODE_FAILED, .message = "a texture whose shape and texels disagree"});
    }
    const GfxKtxShape shape{.format = std::to_underlying(texture.format),
                            .width = texture.width,
                            .height = texture.height,
                            .depth = texture.depth,
                            .layers = texture.layers,
                            .faces = texture.faces,
                            .levels = texture.mip_levels};
    std::vector<std::byte> bytes;
    const std::string writer{TEXTURE_WRITER};
    const int written = gfx_ktx_write(&shape, reinterpret_cast<const unsigned char*>(texture.texels.data()), texture.texels.size(),
                                      supercompression_level, writer.c_str(), &allocate_vector, &bytes, nullptr);
    if (written != GFX_KTX_OK)
    {
        return std::unexpected(written == GFX_KTX_OUT_OF_MEMORY
                                   ? AssetError{.code = AssetErrorCode::OUT_OF_MEMORY, .message = "out of memory writing a KTX2 file"}
                                   : AssetError{.code = AssetErrorCode::DECODE_FAILED, .message = "libktx failed writing a KTX2 file"});
    }
    return bytes;
}

} // namespace gfx::assets
