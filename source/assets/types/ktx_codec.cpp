// libktx for TextureAsset (reading) and the cooker (writing): see ktx_codec.hpp. A plain translation unit: libktx's header
// stays out of the modules.
//
// libktx trusts a KTX2 file's ranges: a level index whose byte offset points past the file sends zstd reading far outside
// it (found by the damaged-file test). Every range of the header and the level index is checked here first, and the
// uncompressed size of each level against its shape before the texels are read; KTX1 files are refused by their identifier
// without being parsed.
#include "ktx_codec.hpp"

#include <climits>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <new>

#include <ktx.h>

struct GfxKtxReader
{
    ktxTexture2* texture = nullptr;
    const unsigned char* bytes = nullptr; ///< The file (outlives the reader).
    unsigned long long size = 0;
};

namespace
{

constexpr unsigned char KTX2_IDENTIFIER[12] = {0xAB, 'K', 'T', 'X', ' ', '2', '0', 0xBB, '\r', '\n', 0x1A, '\n'};
constexpr unsigned char KTX1_IDENTIFIER[12] = {0xAB, 'K', 'T', 'X', ' ', '1', '1', 0xBB, '\r', '\n', 0x1A, '\n'};
constexpr unsigned long long KTX2_HEADER_BYTES = 80;
constexpr unsigned long long KTX2_LEVEL_RECORD_BYTES = 24;
constexpr unsigned KTX2_MAXIMUM_LEVELS = 32;

/// The little-endian integer of @p count bytes at @p offset of @p bytes.
auto
load(const unsigned char* bytes,
     unsigned long long offset,
     unsigned count) noexcept -> unsigned long long
{
    unsigned long long value = 0;
    for (unsigned index = 0; index < count; ++index)
    {
        value |= static_cast<unsigned long long>(bytes[offset + index]) << (8 * index);
    }
    return value;
}

/// Whether [@p offset, @p offset + @p length) lies within @p size bytes (no overflow).
auto
within(unsigned long long offset,
       unsigned long long length,
       unsigned long long size) noexcept -> bool
{
    return offset <= size && length <= size - offset;
}

/// Whether the ranges of the KTX2 file in @p bytes — its descriptor, key/values, supercompression data and every level —
/// lie within it, after the level index, the levels in the specification's order (the smallest first, each after the one
/// before: libktx reads each level relative to the smallest one's offset).
auto
ranges_are_valid(const unsigned char* bytes,
                 unsigned long long size) noexcept -> bool
{
    if (size < KTX2_HEADER_BYTES)
    {
        return false;
    }
    const unsigned long long levels = load(bytes, 40, 4) == 0 ? 1 : load(bytes, 40, 4);
    if (levels > KTX2_MAXIMUM_LEVELS || !within(KTX2_HEADER_BYTES, levels * KTX2_LEVEL_RECORD_BYTES, size))
    {
        return false;
    }
    const unsigned long long index_end = KTX2_HEADER_BYTES + levels * KTX2_LEVEL_RECORD_BYTES;
    const auto section = [&](unsigned long long offset,
                             unsigned long long length) noexcept { return length == 0 || (offset >= index_end && within(offset, length, size)); };
    if (!section(load(bytes, 48, 4), load(bytes, 52, 4)) || !section(load(bytes, 56, 4), load(bytes, 60, 4)) ||
        !section(load(bytes, 64, 8), load(bytes, 72, 8)))
    {
        return false;
    }
    unsigned long long next = index_end;
    for (unsigned long long level = levels; level-- > 0;)
    {
        const unsigned long long record = KTX2_HEADER_BYTES + level * KTX2_LEVEL_RECORD_BYTES;
        const unsigned long long offset = load(bytes, record, 8);
        const unsigned long long length = load(bytes, record + 8, 8);
        if (length == 0 || offset < next || !within(offset, length, size))
        {
            return false;
        }
        next = offset + length;
    }
    return true;
}

/// The status a libktx result becomes.
auto
status_of(KTX_error_code code) noexcept -> int
{
    switch (code)
    {
        case KTX_SUCCESS:
            return GFX_KTX_OK;
        case KTX_UNKNOWN_FILE_FORMAT:
            return GFX_KTX_NOT_KTX;
        case KTX_OUT_OF_MEMORY:
            return GFX_KTX_OUT_OF_MEMORY;
        case KTX_UNSUPPORTED_TEXTURE_TYPE:
        case KTX_UNSUPPORTED_FEATURE:
        case KTX_LIBRARY_NOT_LINKED:
            return GFX_KTX_UNSUPPORTED;
        case KTX_FILE_DATA_ERROR:
        case KTX_FILE_OVERFLOW:
        case KTX_FILE_READ_ERROR:
        case KTX_FILE_SEEK_ERROR:
        case KTX_FILE_UNEXPECTED_EOF:
        case KTX_DECOMPRESS_LENGTH_ERROR:
        case KTX_DECOMPRESS_CHECKSUM_ERROR:
        case KTX_INVALID_VALUE:
            return GFX_KTX_CORRUPT;
        default:
            return GFX_KTX_FAILED;
    }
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

/// The bytes one level of @p texture holds in the asset libraries' order (libktx's image size: one 2D image).
auto
level_bytes(ktxTexture2* texture,
            unsigned level) noexcept -> unsigned long long
{
    const unsigned long long depth = texture->baseDepth >> level == 0 ? 1 : texture->baseDepth >> level;
    return static_cast<unsigned long long>(ktxTexture_GetImageSize(ktxTexture(texture), level)) * depth * texture->numLayers *
           texture->numFaces;
}

} // namespace

int
gfx_ktx_open(const unsigned char* bytes,
             unsigned long long size,
             GfxKtxReader** reader,
             GfxKtxShape* shape,
             const char** reason)
{
    // The header, level index and metadata read and checked by libktx (no texels yet: their sizes are checked first).
    *reader = nullptr;
    if (size > static_cast<unsigned long long>(SIZE_MAX))
    {
        return fail(reason, GFX_KTX_CORRUPT, "the file is larger than the address space");
    }
    if (size >= sizeof(KTX1_IDENTIFIER) && std::memcmp(bytes, KTX1_IDENTIFIER, sizeof(KTX1_IDENTIFIER)) == 0)
    {
        return fail(reason, GFX_KTX_UNSUPPORTED, "a KTX1 file (OpenGL formats): convert it to KTX2");
    }
    if (size < sizeof(KTX2_IDENTIFIER) || std::memcmp(bytes, KTX2_IDENTIFIER, sizeof(KTX2_IDENTIFIER)) != 0)
    {
        return fail(reason, GFX_KTX_NOT_KTX, "not a KTX2 file");
    }
    if (!ranges_are_valid(bytes, size))
    {
        return fail(reason, GFX_KTX_CORRUPT, "a range of the header or the level index lies outside the file");
    }
    ktxTexture* texture = nullptr;
    const KTX_error_code created = ktxTexture_CreateFromMemory(bytes, static_cast<ktx_size_t>(size), KTX_TEXTURE_CREATE_NO_FLAGS, &texture);
    if (created != KTX_SUCCESS)
    {
        return fail(reason, status_of(created), ktxErrorString(created));
    }
    // KTX2 only: KTX1 names OpenGL formats (cook it again into KTX2).
    if (texture->classId != ktxTexture2_c)
    {
        ktxTexture_Destroy(texture);
        return fail(reason, GFX_KTX_UNSUPPORTED, "a KTX1 file (OpenGL formats): convert it to KTX2");
    }
    ktxTexture2* texture2 = reinterpret_cast<ktxTexture2*>(texture);
    if (texture2->supercompressionScheme != KTX_SS_NONE && texture2->supercompressionScheme != KTX_SS_ZSTD &&
        texture2->supercompressionScheme != KTX_SS_ZLIB)
    {
        ktxTexture_Destroy(texture);
        return fail(reason, GFX_KTX_UNSUPPORTED, "Basis Universal or a vendor supercompression (not built: zstd and zlib only)");
    }
    if (ktxTexture2_NeedsTranscoding(texture2) || texture2->vkFormat == 0)
    {
        ktxTexture_Destroy(texture);
        return fail(reason, GFX_KTX_UNSUPPORTED, "a texture to transcode (Basis Universal) or without a Vulkan format");
    }
    shape->format = texture2->vkFormat;
    shape->width = texture2->baseWidth;
    shape->height = texture2->baseHeight == 0 ? 1 : texture2->baseHeight;
    shape->depth = texture2->baseDepth == 0 ? 1 : texture2->baseDepth;
    shape->layers = texture2->numLayers == 0 ? 1 : texture2->numLayers;
    shape->faces = texture2->numFaces;
    shape->levels = texture2->numLevels == 0 ? 1 : texture2->numLevels;
    *reader = new (std::nothrow) GfxKtxReader{texture2, bytes, size};
    if (*reader == nullptr)
    {
        ktxTexture_Destroy(texture);
        return fail(reason, GFX_KTX_OUT_OF_MEMORY, "out of memory");
    }
    return GFX_KTX_OK;
}

int
gfx_ktx_load(GfxKtxReader* reader,
             unsigned char* texels,
             unsigned long long texel_bytes,
             const char** reason)
{
    // libktx's sizes must agree with the shape's before it allocates what the level index declares.
    ktxTexture2* texture = reader->texture;
    unsigned long long total = 0;
    for (unsigned level = 0; level < texture->numLevels; ++level)
    {
        total += level_bytes(texture, level);
    }
    if (total != texel_bytes)
    {
        return fail(reason, GFX_KTX_CORRUPT, "the levels' sizes do not match the texture's format and size");
    }
    // Each level's declared size must be its shape's (zstd and zlib inflate into exactly that much), and an uncompressed
    // level stored as long as it is.
    for (unsigned level = 0; level < texture->numLevels; ++level)
    {
        const unsigned long long record = KTX2_HEADER_BYTES + level * KTX2_LEVEL_RECORD_BYTES;
        const unsigned long long stored = load(reader->bytes, record + 8, 8);
        const unsigned long long uncompressed = load(reader->bytes, record + 16, 8);
        if (uncompressed != level_bytes(texture, level) ||
            (texture->supercompressionScheme == KTX_SS_NONE && stored != uncompressed))
        {
            return fail(reason, GFX_KTX_CORRUPT, "a level's declared size is not its shape's");
        }
    }
    const KTX_error_code loaded = ktxTexture_LoadImageData(ktxTexture(texture), nullptr, 0);
    if (loaded != KTX_SUCCESS)
    {
        return fail(reason, status_of(loaded), ktxErrorString(loaded));
    }
    // Level by level into the asset libraries' order (libktx keeps the file's, smallest level first, aligned).
    unsigned long long written = 0;
    for (unsigned level = 0; level < texture->numLevels; ++level)
    {
        ktx_size_t offset = 0;
        const KTX_error_code found = ktxTexture_GetImageOffset(ktxTexture(texture), level, 0, 0, &offset);
        const unsigned long long bytes = level_bytes(texture, level);
        if (found != KTX_SUCCESS || offset + bytes > texture->dataSize)
        {
            return fail(reason, GFX_KTX_CORRUPT, "a level lies outside the texture's data");
        }
        std::memcpy(texels + written, texture->pData + offset, static_cast<std::size_t>(bytes));
        written += bytes;
    }
    return GFX_KTX_OK;
}

void
gfx_ktx_close(GfxKtxReader* reader)
{
    if (reader != nullptr)
    {
        ktxTexture_Destroy(ktxTexture(reader->texture));
        delete reader;
    }
}

int
gfx_ktx_write(const GfxKtxShape* shape,
              const unsigned char* texels,
              unsigned long long texel_bytes,
              int zstd_level,
              const char* writer,
              GfxKtxAllocate allocate,
              void* context,
              const char** reason)
{
    // A texture made with storage, filled image by image, supercompressed, written to memory, copied out.
    ktxTextureCreateInfo information{};
    information.vkFormat = shape->format;
    information.baseWidth = shape->width;
    information.baseHeight = shape->height;
    information.baseDepth = shape->depth;
    information.numDimensions = shape->depth > 1 ? 3 : 2;
    information.numLevels = shape->levels;
    information.numLayers = shape->layers;
    information.numFaces = shape->faces;
    information.isArray = shape->layers > 1 ? KTX_TRUE : KTX_FALSE;
    information.generateMipmaps = KTX_FALSE;
    ktxTexture2* texture = nullptr;
    const KTX_error_code created = ktxTexture2_Create(&information, KTX_TEXTURE_CREATE_ALLOC_STORAGE, &texture);
    if (created != KTX_SUCCESS)
    {
        return fail(reason, created == KTX_OUT_OF_MEMORY ? GFX_KTX_OUT_OF_MEMORY : GFX_KTX_FAILED, ktxErrorString(created));
    }
    unsigned long long read = 0;
    int status = GFX_KTX_OK;
    const char* text = nullptr;
    for (unsigned level = 0; level < shape->levels && status == GFX_KTX_OK; ++level)
    {
        const unsigned long long image = ktxTexture_GetImageSize(ktxTexture(texture), level);
        const unsigned depth = shape->depth >> level == 0 ? 1 : shape->depth >> level;
        for (unsigned layer = 0; layer < shape->layers && status == GFX_KTX_OK; ++layer)
        {
            for (unsigned face = 0; face < shape->faces && status == GFX_KTX_OK; ++face)
            {
                for (unsigned slice = 0; slice < depth && status == GFX_KTX_OK; ++slice)
                {
                    if (read + image > texel_bytes)
                    {
                        status = GFX_KTX_FAILED;
                        text = "fewer texels than the shape holds";
                        break;
                    }
                    const KTX_error_code set = ktxTexture_SetImageFromMemory(ktxTexture(texture), level, layer, shape->depth > 1 ? slice : face,
                                                                             texels + read, static_cast<ktx_size_t>(image));
                    if (set != KTX_SUCCESS)
                    {
                        status = GFX_KTX_FAILED;
                        text = ktxErrorString(set);
                    }
                    read += image;
                }
            }
        }
    }
    if (status == GFX_KTX_OK && read != texel_bytes)
    {
        status = GFX_KTX_FAILED;
        text = "more texels than the shape holds";
    }
    if (status == GFX_KTX_OK)
    {
        const unsigned length = static_cast<unsigned>(std::strlen(writer)) + 1;
        const KTX_error_code added = ktxHashList_AddKVPair(&texture->kvDataHead, KTX_WRITER_KEY, length, writer);
        if (added != KTX_SUCCESS)
        {
            status = GFX_KTX_FAILED;
            text = ktxErrorString(added);
        }
    }
    if (status == GFX_KTX_OK && zstd_level > 0)
    {
        const KTX_error_code deflated = ktxTexture2_DeflateZstd(texture, static_cast<ktx_uint32_t>(zstd_level));
        if (deflated != KTX_SUCCESS)
        {
            status = deflated == KTX_OUT_OF_MEMORY ? GFX_KTX_OUT_OF_MEMORY : GFX_KTX_FAILED;
            text = ktxErrorString(deflated);
        }
    }
    ktx_uint8_t* bytes = nullptr;
    ktx_size_t size = 0;
    if (status == GFX_KTX_OK)
    {
        const KTX_error_code written = ktxTexture_WriteToMemory(ktxTexture(texture), &bytes, &size);
        if (written != KTX_SUCCESS)
        {
            status = written == KTX_OUT_OF_MEMORY ? GFX_KTX_OUT_OF_MEMORY : GFX_KTX_FAILED;
            text = ktxErrorString(written);
        }
    }
    ktxTexture_Destroy(ktxTexture(texture));
    if (status != GFX_KTX_OK)
    {
        std::free(bytes);
        return fail(reason, status, text);
    }
    unsigned char* destination = allocate(context, size);
    if (destination == nullptr)
    {
        std::free(bytes);
        return fail(reason, GFX_KTX_OUT_OF_MEMORY, "out of memory");
    }
    std::memcpy(destination, bytes, size);
    std::free(bytes);
    return GFX_KTX_OK;
}
