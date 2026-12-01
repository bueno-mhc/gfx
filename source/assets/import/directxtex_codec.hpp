// DirectXTex behind a header free of the standard library and of <windows.h> (DirectXTex's header includes it: CLAUDE.md §6,
// defect 2), for the texture importer and the texture cooker. Formats are exchanged as Vulkan format numbers (TextureFormat);
// texels in the asset libraries' order: level 0 first, each level its layers, each layer its faces, each face its depth
// slices, rows top to bottom, tightly packed (blocks for BC formats).
#pragma once

/// The shape of a texture: its format (a Vulkan format number), size, layers, faces (1 or 6) and mip levels.
struct GfxTextureShape
{
    unsigned format;
    unsigned width;
    unsigned height;
    unsigned depth;
    unsigned layers;
    unsigned faces;
    unsigned levels;
};

/// What a call gave.
enum GfxDirectXTexStatus
{
    GFX_DIRECTXTEX_OK = 0,            ///< Done.
    GFX_DIRECTXTEX_CORRUPT = 1,       ///< The file is damaged or truncated.
    GFX_DIRECTXTEX_UNSUPPORTED = 2,   ///< Valid, but a format or feature not read here (a planar or video format, a 1D texture).
    GFX_DIRECTXTEX_OUT_OF_MEMORY = 3, ///< Memory ran out (DirectXTex's, or the allocation callback returned nothing).
    GFX_DIRECTXTEX_FAILED = 4,        ///< DirectXTex failed otherwise.
};

/// The containers DirectXTex reads here.
enum GfxDirectXTexContainer
{
    GFX_DIRECTXTEX_DDS = 0, ///< DirectDraw Surface (legacy and DX10 headers).
    GFX_DIRECTXTEX_TGA = 1, ///< Truevision TGA.
    GFX_DIRECTXTEX_HDR = 2, ///< Radiance RGBE.
};

/// Mip filters (MipmapFilter's order).
enum GfxDirectXTexFilter
{
    GFX_DIRECTXTEX_BOX = 0,
    GFX_DIRECTXTEX_LINEAR = 1,
    GFX_DIRECTXTEX_CUBIC = 2,
};

/// Memory for @p bytes bytes, or nullptr.
typedef unsigned char* (*GfxDirectXTexAllocate)(void* context, unsigned long long bytes);

/// Reads the header of the file in @p bytes: its shape after loading (the format it will be read as). Returns a status.
int gfx_directxtex_information(const unsigned char* bytes,
                               unsigned long long size,
                               int container,
                               GfxTextureShape* shape,
                               const char** reason);

/// Reads the file in @p bytes: its shape into @p shape, its texels into the memory @p allocate returns. Formats outside
/// TextureFormat are converted (to R8G8B8A8, sRGB when the file's format is; R16G16B16A16_SFLOAT or R32G32B32A32_SFLOAT
/// for wider ones); BC blocks are kept. Returns a status.
int gfx_directxtex_load(const unsigned char* bytes,
                        unsigned long long size,
                        int container,
                        GfxTextureShape* shape,
                        GfxDirectXTexAllocate allocate,
                        void* context,
                        const char** reason);

/// Makes @p levels mip levels (level 0 included) of the one-level texture @p shape holding @p texels (an uncompressed
/// format) with @p filter (sRGB formats filtered in linear light), into the memory @p allocate returns. Returns a status.
int gfx_directxtex_generate_mipmaps(const GfxTextureShape* shape,
                                    const unsigned char* texels,
                                    int filter,
                                    unsigned levels,
                                    GfxDirectXTexAllocate allocate,
                                    void* context,
                                    const char** reason);

/// Encodes @p rows rows of @p width texels of @p source_format at @p pixels (rows @p row_pitch bytes apart) into the BC
/// format @p target_format at @p output (@p output_bytes: exactly the blocks of those rows). @p rows is a multiple of 4
/// unless the band ends the image. @p fast: BC7 in mode 6 only. Returns a status.
int gfx_directxtex_compress(unsigned source_format,
                            unsigned width,
                            unsigned rows,
                            const unsigned char* pixels,
                            unsigned long long row_pitch,
                            unsigned target_format,
                            int fast,
                            unsigned char* output,
                            unsigned long long output_bytes,
                            const char** reason);

/// Converts one 2D image of @p width × @p height texels from @p source_format (BC blocks or uncompressed) at @p pixels to
/// the uncompressed @p target_format at @p output (@p output_bytes: exactly that image). Returns a status.
int gfx_directxtex_convert(unsigned source_format,
                           unsigned width,
                           unsigned height,
                           const unsigned char* pixels,
                           unsigned target_format,
                           unsigned char* output,
                           unsigned long long output_bytes,
                           const char** reason);
