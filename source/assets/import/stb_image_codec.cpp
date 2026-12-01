// stb_image for the texture importer: its implementation compiled here with static linkage (STB_IMAGE_STATIC: no clash with
// the platform library's own copy), the formats the importer serves only, reading from memory only, a thread-local failure
// reason.
#include "stb_image_codec.hpp"

#include <climits>
#include <cstring>

#define STB_IMAGE_STATIC
#define STB_IMAGE_IMPLEMENTATION
#define STBI_NO_STDIO
#define STBI_ONLY_PNG
#define STBI_ONLY_JPEG
#define STBI_ONLY_TGA
#define STBI_ONLY_BMP
#define STBI_ONLY_HDR
#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wconversion"
#pragma GCC diagnostic ignored "-Wsign-conversion"
#pragma GCC diagnostic ignored "-Wshadow"
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
#pragma GCC diagnostic ignored "-Wdouble-promotion"
#endif
#include <stb_image.h>
#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

auto
gfx_stb_image_information(const unsigned char* bytes,
                          unsigned long long size,
                          GfxStbImageInformation* information) noexcept -> int
{
    if (size > static_cast<unsigned long long>(INT_MAX))
    {
        return 0;
    }
    const int length = static_cast<int>(size);
    int width = 0;
    int height = 0;
    int channels = 0;
    if (stbi_info_from_memory(bytes, length, &width, &height, &channels) == 0)
    {
        return 0;
    }
    information->width = width;
    information->height = height;
    information->channels = channels;
    information->sixteen_bit = stbi_is_16_bit_from_memory(bytes, length);
    information->hdr = stbi_is_hdr_from_memory(bytes, length);
    return 1;
}

auto
gfx_stb_image_decode(const unsigned char* bytes,
                     unsigned long long size,
                     int channels,
                     int component,
                     void* output,
                     unsigned long long output_bytes) noexcept -> int
{
    // Decoded by stb_image, checked against the caller's size, copied, freed.
    if (size > static_cast<unsigned long long>(INT_MAX))
    {
        return 0;
    }
    const int length = static_cast<int>(size);
    int width = 0;
    int height = 0;
    int file_channels = 0;
    void* decoded = nullptr;
    unsigned long long component_bytes = 1;
    if (component == 2)
    {
        decoded = stbi_loadf_from_memory(bytes, length, &width, &height, &file_channels, channels);
        component_bytes = 4;
    }
    else if (component == 1)
    {
        decoded = stbi_load_16_from_memory(bytes, length, &width, &height, &file_channels, channels);
        component_bytes = 2;
    }
    else
    {
        decoded = stbi_load_from_memory(bytes, length, &width, &height, &file_channels, channels);
    }
    if (decoded == nullptr)
    {
        return 0;
    }
    const unsigned long long expected = static_cast<unsigned long long>(width) * static_cast<unsigned long long>(height) *
                                        static_cast<unsigned long long>(channels) * component_bytes;
    const int matches = expected == output_bytes ? 1 : 0;
    if (matches != 0)
    {
        std::memcpy(output, decoded, static_cast<std::size_t>(expected));
    }
    stbi_image_free(decoded);
    return matches;
}

auto
gfx_stb_image_failure() noexcept -> const char*
{
    const char* reason = stbi_failure_reason();
    return reason != nullptr ? reason : "unknown";
}

auto
gfx_stb_image_recognizes(const unsigned char* bytes,
                         unsigned long long size) noexcept -> int
{
    GfxStbImageInformation information{};
    return gfx_stb_image_information(bytes, size, &information);
}
