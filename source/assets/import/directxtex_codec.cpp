// DirectXTex for the texture importer (DDS, TGA, HDR) and the texture cooker (mip levels, BC encoding, conversions): see
// directxtex_codec.hpp. A plain translation unit: DirectXTex's header includes <windows.h>.
#include "directxtex_codec.hpp"

#include <cstring>
#include <new>

#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wignored-attributes"
#pragma GCC diagnostic ignored "-Wconversion"
#pragma GCC diagnostic ignored "-Wsign-conversion"
#pragma GCC diagnostic ignored "-Wshadow"
#pragma GCC diagnostic ignored "-Wold-style-cast"
#pragma GCC diagnostic ignored "-Wuseless-cast"
#pragma GCC diagnostic ignored "-Wdouble-promotion"
#endif
#include <DirectXTex.h>
#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

namespace
{

using namespace DirectX;

/// A Vulkan format number and the DXGI format it is.
struct FormatPair
{
    unsigned vulkan;
    DXGI_FORMAT dxgi;
};

constexpr FormatPair FORMATS[] = {
    {9, DXGI_FORMAT_R8_UNORM},
    {16, DXGI_FORMAT_R8G8_UNORM},
    {37, DXGI_FORMAT_R8G8B8A8_UNORM},
    {43, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB},
    {70, DXGI_FORMAT_R16_UNORM},
    {76, DXGI_FORMAT_R16_FLOAT},
    {77, DXGI_FORMAT_R16G16_UNORM},
    {83, DXGI_FORMAT_R16G16_FLOAT},
    {91, DXGI_FORMAT_R16G16B16A16_UNORM},
    {97, DXGI_FORMAT_R16G16B16A16_FLOAT},
    {100, DXGI_FORMAT_R32_FLOAT},
    {103, DXGI_FORMAT_R32G32_FLOAT},
    {109, DXGI_FORMAT_R32G32B32A32_FLOAT},
    {133, DXGI_FORMAT_BC1_UNORM},
    {134, DXGI_FORMAT_BC1_UNORM_SRGB},
    {135, DXGI_FORMAT_BC2_UNORM},
    {136, DXGI_FORMAT_BC2_UNORM_SRGB},
    {137, DXGI_FORMAT_BC3_UNORM},
    {138, DXGI_FORMAT_BC3_UNORM_SRGB},
    {139, DXGI_FORMAT_BC4_UNORM},
    {140, DXGI_FORMAT_BC4_SNORM},
    {141, DXGI_FORMAT_BC5_UNORM},
    {142, DXGI_FORMAT_BC5_SNORM},
    {143, DXGI_FORMAT_BC6H_UF16},
    {144, DXGI_FORMAT_BC6H_SF16},
    {145, DXGI_FORMAT_BC7_UNORM},
    {146, DXGI_FORMAT_BC7_UNORM_SRGB},
};

/// The DXGI format of Vulkan format @p vulkan (UNKNOWN when it has none here).
auto
to_dxgi(unsigned vulkan) noexcept -> DXGI_FORMAT
{
    for (const FormatPair& pair : FORMATS)
    {
        if (pair.vulkan == vulkan)
        {
            return pair.dxgi;
        }
    }
    return DXGI_FORMAT_UNKNOWN;
}

/// The Vulkan format of DXGI format @p dxgi (0 when it has none here).
auto
to_vulkan(DXGI_FORMAT dxgi) noexcept -> unsigned
{
    for (const FormatPair& pair : FORMATS)
    {
        if (pair.dxgi == dxgi)
        {
            return pair.vulkan;
        }
    }
    return 0;
}

/// Sets *@p reason (when it is not null) and returns @p status.
auto
fail(const char** reason,
     int status,
     const char* text) noexcept -> int
{
    if (reason != nullptr)
    {
        *reason = text;
    }
    return status;
}

/// The status a failed DirectXTex call becomes when it read a file.
auto
file_status(HRESULT result) noexcept -> int
{
    if (result == E_OUTOFMEMORY)
    {
        return GFX_DIRECTXTEX_OUT_OF_MEMORY;
    }
    if (result == HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED))
    {
        return GFX_DIRECTXTEX_UNSUPPORTED;
    }
    return GFX_DIRECTXTEX_CORRUPT;
}

/// The status a failed DirectXTex call becomes when it processed texels.
auto
process_status(HRESULT result) noexcept -> int
{
    return result == E_OUTOFMEMORY ? GFX_DIRECTXTEX_OUT_OF_MEMORY : GFX_DIRECTXTEX_FAILED;
}

/// The format @p format is read as: itself when TextureFormat has it, else the nearest wider one (0: none).
auto
readable_format(DXGI_FORMAT format) noexcept -> DXGI_FORMAT
{
    if (to_vulkan(format) != 0)
    {
        return format;
    }
    if (IsPlanar(format) || IsVideo(format) || IsTypeless(format) || IsPalettized(format) || IsCompressed(format) || format == DXGI_FORMAT_UNKNOWN)
    {
        return DXGI_FORMAT_UNKNOWN;
    }
    if (IsSRGB(format))
    {
        return DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
    }
    const size_t bits = BitsPerColor(format);
    if (bits > 16)
    {
        return DXGI_FORMAT_R32G32B32A32_FLOAT;
    }
    if (bits > 8)
    {
        return FormatDataType(format) == FORMAT_TYPE_FLOAT ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_R16G16B16A16_UNORM;
    }
    return DXGI_FORMAT_R8G8B8A8_UNORM;
}

/// Reads the metadata of the file in @p bytes.
auto
read_metadata(const unsigned char* bytes,
              unsigned long long size,
              int container,
              TexMetadata& metadata) noexcept -> HRESULT
{
    switch (container)
    {
        case GFX_DIRECTXTEX_DDS:
            return GetMetadataFromDDSMemory(bytes, static_cast<size_t>(size), DDS_FLAGS_NONE, metadata);
        case GFX_DIRECTXTEX_TGA:
            return GetMetadataFromTGAMemory(bytes, static_cast<size_t>(size), TGA_FLAGS_NONE, metadata);
        case GFX_DIRECTXTEX_HDR:
            return GetMetadataFromHDRMemory(bytes, static_cast<size_t>(size), metadata);
        default:
            return E_INVALIDARG;
    }
}

/// The shape of @p metadata read as @p format; false when it is not a shape the asset libraries hold.
auto
shape_of(const TexMetadata& metadata,
         DXGI_FORMAT format,
         GfxTextureShape* shape) noexcept -> bool
{
    if (metadata.width == 0 || metadata.height == 0 || metadata.depth == 0 || metadata.arraySize == 0 || metadata.mipLevels == 0 ||
        metadata.width > 0xFFFFFFFFULL || metadata.height > 0xFFFFFFFFULL || metadata.depth > 0xFFFFFFFFULL)
    {
        return false;
    }
    const bool cube = metadata.IsCubemap();
    if (cube && metadata.arraySize % 6 != 0)
    {
        return false;
    }
    shape->format = to_vulkan(format);
    shape->width = static_cast<unsigned>(metadata.width);
    shape->height = static_cast<unsigned>(metadata.height);
    shape->depth = metadata.dimension == TEX_DIMENSION_TEXTURE3D ? static_cast<unsigned>(metadata.depth) : 1U;
    shape->faces = cube ? 6U : 1U;
    shape->layers = static_cast<unsigned>(metadata.arraySize / shape->faces);
    shape->levels = static_cast<unsigned>(metadata.mipLevels);
    return true;
}

/// Bytes of the rows of one 2D image of @p width × @p height in @p format, tightly packed (blocks for BC formats).
auto
image_bytes(DXGI_FORMAT format,
            size_t width,
            size_t height,
            size_t* row_bytes,
            size_t* rows) noexcept -> unsigned long long
{
    size_t pitch = 0;
    size_t slice = 0;
    if (FAILED(ComputePitch(format, width, height, pitch, slice, CP_FLAGS_NONE)))
    {
        return 0;
    }
    *row_bytes = pitch;
    *rows = ComputeScanlines(format, height);
    return static_cast<unsigned long long>(slice);
}

/// Copies every image of @p image (its metadata @p metadata) in the asset libraries' order into the memory @p allocate
/// returns.
auto
copy_out(const ScratchImage& image,
         const TexMetadata& metadata,
         GfxDirectXTexAllocate allocate,
         void* context,
         const char** reason) noexcept -> int
{
    const bool volume = metadata.dimension == TEX_DIMENSION_TEXTURE3D;
    unsigned long long total = 0;
    for (size_t level = 0; level < metadata.mipLevels; ++level)
    {
        const size_t width = metadata.width >> level == 0 ? 1 : metadata.width >> level;
        const size_t height = metadata.height >> level == 0 ? 1 : metadata.height >> level;
        const size_t depth = volume ? (metadata.depth >> level == 0 ? 1 : metadata.depth >> level) : 1;
        size_t row_bytes = 0;
        size_t rows = 0;
        total += image_bytes(metadata.format, width, height, &row_bytes, &rows) * depth * (volume ? 1 : metadata.arraySize);
    }
    unsigned char* output = allocate(context, total);
    if (output == nullptr)
    {
        return fail(reason, GFX_DIRECTXTEX_OUT_OF_MEMORY, "out of memory");
    }
    unsigned long long written = 0;
    for (size_t level = 0; level < metadata.mipLevels; ++level)
    {
        const size_t width = metadata.width >> level == 0 ? 1 : metadata.width >> level;
        const size_t height = metadata.height >> level == 0 ? 1 : metadata.height >> level;
        const size_t depth = volume ? (metadata.depth >> level == 0 ? 1 : metadata.depth >> level) : 1;
        size_t row_bytes = 0;
        size_t rows = 0;
        image_bytes(metadata.format, width, height, &row_bytes, &rows);
        const size_t items = volume ? 1 : metadata.arraySize;
        for (size_t item = 0; item < items; ++item)
        {
            for (size_t slice = 0; slice < depth; ++slice)
            {
                const Image* source = image.GetImage(level, item, slice);
                if (source == nullptr || source->rowPitch < row_bytes)
                {
                    return fail(reason, GFX_DIRECTXTEX_FAILED, "DirectXTex holds no such image");
                }
                for (size_t row = 0; row < rows; ++row)
                {
                    std::memcpy(output + written, source->pixels + row * source->rowPitch, row_bytes);
                    written += row_bytes;
                }
            }
        }
    }
    return written == total ? GFX_DIRECTXTEX_OK : fail(reason, GFX_DIRECTXTEX_FAILED, "the images' sizes disagree");
}

} // namespace

int
gfx_directxtex_information(const unsigned char* bytes,
                           unsigned long long size,
                           int container,
                           GfxTextureShape* shape,
                           const char** reason)
{
    TexMetadata metadata{};
    const HRESULT read = read_metadata(bytes, size, container, metadata);
    if (FAILED(read))
    {
        return fail(reason, file_status(read), "DirectXTex could not read the header");
    }
    const DXGI_FORMAT format = readable_format(metadata.format);
    if (format == DXGI_FORMAT_UNKNOWN)
    {
        return fail(reason, GFX_DIRECTXTEX_UNSUPPORTED, "a planar, video, typeless or palettized format");
    }
    if (!shape_of(metadata, format, shape))
    {
        return fail(reason, GFX_DIRECTXTEX_CORRUPT, "a texture without texels, or a cube without six faces per layer");
    }
    return GFX_DIRECTXTEX_OK;
}

int
gfx_directxtex_load(const unsigned char* bytes,
                    unsigned long long size,
                    int container,
                    GfxTextureShape* shape,
                    GfxDirectXTexAllocate allocate,
                    void* context,
                    const char** reason)
{
    // Read, converted when its format is not one TextureFormat holds, copied out in the asset libraries' order.
    const int informed = gfx_directxtex_information(bytes, size, container, shape, reason);
    if (informed != GFX_DIRECTXTEX_OK)
    {
        return informed;
    }
    try
    {
        TexMetadata metadata{};
        ScratchImage image;
        HRESULT loaded = E_INVALIDARG;
        switch (container)
        {
            case GFX_DIRECTXTEX_DDS:
                loaded = LoadFromDDSMemory(bytes, static_cast<size_t>(size), DDS_FLAGS_NONE, &metadata, image);
                break;
            case GFX_DIRECTXTEX_TGA:
                loaded = LoadFromTGAMemory(bytes, static_cast<size_t>(size), TGA_FLAGS_NONE, &metadata, image);
                break;
            case GFX_DIRECTXTEX_HDR:
                loaded = LoadFromHDRMemory(bytes, static_cast<size_t>(size), &metadata, image);
                break;
            default:
                break;
        }
        if (FAILED(loaded))
        {
            return fail(reason, file_status(loaded), "DirectXTex could not read the file");
        }
        const DXGI_FORMAT format = readable_format(metadata.format);
        if (format != metadata.format)
        {
            ScratchImage converted;
            const HRESULT result = Convert(image.GetImages(), image.GetImageCount(), metadata, format, TEX_FILTER_FORCE_NON_WIC, TEX_THRESHOLD_DEFAULT, converted);
            if (FAILED(result))
            {
                return fail(reason, process_status(result), "DirectXTex could not convert the texels");
            }
            metadata = converted.GetMetadata();
            image = std::move(converted);
        }
        return copy_out(image, metadata, allocate, context, reason);
    }
    catch (const std::bad_alloc&)
    {
        return fail(reason, GFX_DIRECTXTEX_OUT_OF_MEMORY, "out of memory");
    }
    catch (...)
    {
        return fail(reason, GFX_DIRECTXTEX_FAILED, "DirectXTex threw");
    }
}

int
gfx_directxtex_generate_mipmaps(const GfxTextureShape* shape,
                                const unsigned char* texels,
                                int filter,
                                unsigned levels,
                                GfxDirectXTexAllocate allocate,
                                void* context,
                                const char** reason)
{
    // The one-level images described in place, the chain made by DirectXTex's own filters (never WIC: thread-safe, and
    // sRGB formats filtered in linear light), copied out.
    const DXGI_FORMAT format = to_dxgi(shape->format);
    if (format == DXGI_FORMAT_UNKNOWN || IsCompressed(format) || shape->levels != 1)
    {
        return fail(reason, GFX_DIRECTXTEX_UNSUPPORTED, "mip levels are made from one level of uncompressed texels");
    }
    const bool volume = shape->depth > 1;
    const bool power_of_two = (shape->width & (shape->width - 1)) == 0 && (shape->height & (shape->height - 1)) == 0 &&
                              (shape->depth & (shape->depth - 1)) == 0;
    TEX_FILTER_FLAGS flags = TEX_FILTER_FORCE_NON_WIC;
    switch (filter)
    {
        case GFX_DIRECTXTEX_BOX:
            flags |= power_of_two ? TEX_FILTER_BOX : (volume ? TEX_FILTER_TRIANGLE : TEX_FILTER_LINEAR);
            break;
        case GFX_DIRECTXTEX_CUBIC:
            flags |= TEX_FILTER_CUBIC;
            break;
        default:
            flags |= volume ? TEX_FILTER_TRIANGLE : TEX_FILTER_LINEAR;
            break;
    }
    try
    {
        size_t row_bytes = 0;
        size_t rows = 0;
        const unsigned long long bytes = image_bytes(format, shape->width, shape->height, &row_bytes, &rows);
        const size_t images = volume ? shape->depth : static_cast<size_t>(shape->layers) * shape->faces;
        Image* sources = new Image[images];
        for (size_t index = 0; index < images; ++index)
        {
            sources[index] = Image{.width = shape->width,
                                   .height = shape->height,
                                   .format = format,
                                   .rowPitch = row_bytes,
                                   .slicePitch = static_cast<size_t>(bytes),
                                   .pixels = const_cast<uint8_t*>(texels + index * bytes)};
        }
        ScratchImage chain;
        HRESULT made = E_FAIL;
        if (volume)
        {
            made = GenerateMipMaps3D(sources, images, flags, levels, chain);
        }
        else
        {
            TexMetadata metadata{};
            metadata.width = shape->width;
            metadata.height = shape->height;
            metadata.depth = 1;
            metadata.arraySize = images;
            metadata.mipLevels = 1;
            metadata.miscFlags = shape->faces == 6 ? static_cast<uint32_t>(TEX_MISC_TEXTURECUBE) : 0U;
            metadata.format = format;
            metadata.dimension = TEX_DIMENSION_TEXTURE2D;
            made = GenerateMipMaps(sources, images, metadata, flags, levels, chain);
        }
        delete[] sources;
        if (FAILED(made))
        {
            return fail(reason, process_status(made), "DirectXTex could not make the mip levels");
        }
        return copy_out(chain, chain.GetMetadata(), allocate, context, reason);
    }
    catch (const std::bad_alloc&)
    {
        return fail(reason, GFX_DIRECTXTEX_OUT_OF_MEMORY, "out of memory");
    }
    catch (...)
    {
        return fail(reason, GFX_DIRECTXTEX_FAILED, "DirectXTex threw");
    }
}

int
gfx_directxtex_compress(unsigned source_format,
                        unsigned width,
                        unsigned rows,
                        const unsigned char* pixels,
                        unsigned long long row_pitch,
                        unsigned target_format,
                        int fast,
                        unsigned char* output,
                        unsigned long long output_bytes,
                        const char** reason)
{
    const DXGI_FORMAT source = to_dxgi(source_format);
    const DXGI_FORMAT target = to_dxgi(target_format);
    if (source == DXGI_FORMAT_UNKNOWN || IsCompressed(source) || target == DXGI_FORMAT_UNKNOWN || !IsCompressed(target))
    {
        return fail(reason, GFX_DIRECTXTEX_UNSUPPORTED, "BC encoding takes uncompressed texels to a BC format");
    }
    try
    {
        const Image image{.width = width,
                          .height = rows,
                          .format = source,
                          .rowPitch = static_cast<size_t>(row_pitch),
                          .slicePitch = static_cast<size_t>(row_pitch * rows),
                          .pixels = const_cast<uint8_t*>(pixels)};
        // No parallel flag: the cooker runs bands on its own jobs, so the bytes do not depend on the number of threads.
        const TEX_COMPRESS_FLAGS flags = fast != 0 ? TEX_COMPRESS_BC7_QUICK : TEX_COMPRESS_DEFAULT;
        ScratchImage encoded;
        const HRESULT result = Compress(image, target, flags, TEX_THRESHOLD_DEFAULT, encoded);
        if (FAILED(result))
        {
            return fail(reason, process_status(result), "DirectXTex could not encode the texels");
        }
        const Image* blocks = encoded.GetImage(0, 0, 0);
        size_t row_bytes = 0;
        size_t block_rows = 0;
        const unsigned long long bytes = image_bytes(target, width, rows, &row_bytes, &block_rows);
        if (blocks == nullptr || bytes != output_bytes)
        {
            return fail(reason, GFX_DIRECTXTEX_FAILED, "the encoded size disagrees with the band's");
        }
        for (size_t row = 0; row < block_rows; ++row)
        {
            std::memcpy(output + row * row_bytes, blocks->pixels + row * blocks->rowPitch, row_bytes);
        }
        return GFX_DIRECTXTEX_OK;
    }
    catch (const std::bad_alloc&)
    {
        return fail(reason, GFX_DIRECTXTEX_OUT_OF_MEMORY, "out of memory");
    }
    catch (...)
    {
        return fail(reason, GFX_DIRECTXTEX_FAILED, "DirectXTex threw");
    }
}

int
gfx_directxtex_convert(unsigned source_format,
                       unsigned width,
                       unsigned height,
                       const unsigned char* pixels,
                       unsigned target_format,
                       unsigned char* output,
                       unsigned long long output_bytes,
                       const char** reason)
{
    const DXGI_FORMAT source = to_dxgi(source_format);
    const DXGI_FORMAT target = to_dxgi(target_format);
    if (source == DXGI_FORMAT_UNKNOWN || target == DXGI_FORMAT_UNKNOWN || IsCompressed(target))
    {
        return fail(reason, GFX_DIRECTXTEX_UNSUPPORTED, "conversions go to an uncompressed format");
    }
    try
    {
        size_t row_bytes = 0;
        size_t rows = 0;
        const unsigned long long source_bytes = image_bytes(source, width, height, &row_bytes, &rows);
        const Image image{.width = width,
                          .height = height,
                          .format = source,
                          .rowPitch = row_bytes,
                          .slicePitch = static_cast<size_t>(source_bytes),
                          .pixels = const_cast<uint8_t*>(pixels)};
        ScratchImage converted;
        const HRESULT result = IsCompressed(source) ? Decompress(image, target, converted)
                                                    : Convert(image, target, TEX_FILTER_FORCE_NON_WIC, TEX_THRESHOLD_DEFAULT, converted);
        if (FAILED(result))
        {
            return fail(reason, process_status(result), "DirectXTex could not convert the texels");
        }
        const Image* result_image = converted.GetImage(0, 0, 0);
        size_t target_row_bytes = 0;
        size_t target_rows = 0;
        const unsigned long long bytes = image_bytes(target, width, height, &target_row_bytes, &target_rows);
        if (result_image == nullptr || bytes != output_bytes)
        {
            return fail(reason, GFX_DIRECTXTEX_FAILED, "the converted size disagrees with the image's");
        }
        for (size_t row = 0; row < target_rows; ++row)
        {
            std::memcpy(output + row * target_row_bytes, result_image->pixels + row * result_image->rowPitch, target_row_bytes);
        }
        return GFX_DIRECTXTEX_OK;
    }
    catch (const std::bad_alloc&)
    {
        return fail(reason, GFX_DIRECTXTEX_OUT_OF_MEMORY, "out of memory");
    }
    catch (...)
    {
        return fail(reason, GFX_DIRECTXTEX_FAILED, "DirectXTex threw");
    }
}
