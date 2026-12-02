// OpenEXR behind a header free of the standard library and of OpenEXR's own headers, for the texture importer
// (texture.openexr). C types only.
#pragma once

/// What an EXR file holds (its first part).
struct GfxExrInformation
{
    unsigned width;    ///< Texels across its data window.
    unsigned height;   ///< Texels down its data window.
    unsigned channels; ///< Color channels found: bit 0 R, 1 G, 2 B, 3 A, 4 Y (luminance).
    int tiled;         ///< Whether it is stored in tiles (else scanlines).
    int half;          ///< Whether every color channel is HALF (else FLOAT or UINT among them).
};

/// What a call gave.
enum GfxExrStatus
{
    GFX_EXR_OK = 0,            ///< Done.
    GFX_EXR_NOT_EXR = 1,       ///< No EXR signature.
    GFX_EXR_CORRUPT = 2,       ///< A damaged or truncated file (OpenEXR's text in the message).
    GFX_EXR_UNSUPPORTED = 3,   ///< Valid but not read here: deep data, no R, G, B, A or Y channel.
    GFX_EXR_OUT_OF_MEMORY = 4, ///< Memory ran out.
};

/// Reads the header of the EXR file in @p bytes. @p message (at most @p capacity bytes, terminated) receives OpenEXR's text
/// on failure. Returns a status.
int gfx_openexr_information(const unsigned char* bytes,
                            unsigned long long size,
                            GfxExrInformation* information,
                            char* message,
                            unsigned long long capacity);

/// Reads the color of the EXR file in @p bytes into @p rgba (@p floats: exactly width × height × 4), rows top to bottom:
/// R, G, B and A as 32-bit floats (missing color 0, missing alpha 1; luminance Y repeated into R, G and B). Returns a status.
int gfx_openexr_load(const unsigned char* bytes,
                     unsigned long long size,
                     float* rgba,
                     unsigned long long floats,
                     char* message,
                     unsigned long long capacity);
