// The texture importer's access to stb_image (stb_image_codec.cpp, a plain translation unit: stb_image's <stdio.h> cannot
// share a module unit with import std). C types only.
#pragma once

extern "C++" {

/// What an image holds, read from its header without decoding it.
struct GfxStbImageInformation
{
    int width;
    int height;
    int channels;    // in the file (1 to 4)
    int sixteen_bit; // a 16-bit PNG
    int hdr;         // a Radiance HDR image
};

/// Reads the header of the image in [@p bytes, @p bytes + @p size): 1 on success, 0 when stb_image does not read it.
auto gfx_stb_image_information(const unsigned char* bytes,
                               unsigned long long size,
                               GfxStbImageInformation* information) noexcept -> int;

/// Decodes the image into @p output (@p output_bytes = width × height × @p channels × the component size): components of
/// 8 bits (@p component 0), 16 bits (1) or 32-bit floats (2), top row first. 1 on success, 0 on failure.
auto gfx_stb_image_decode(const unsigned char* bytes,
                          unsigned long long size,
                          int channels,
                          int component,
                          void* output,
                          unsigned long long output_bytes) noexcept -> int;

/// stb_image's reason for this thread's last failure.
auto gfx_stb_image_failure() noexcept -> const char*;

/// Whether the bytes start like one of the formats built in (PNG, JPEG, TGA, BMP, HDR).
auto gfx_stb_image_recognizes(const unsigned char* bytes,
                              unsigned long long size) noexcept -> int;
}
