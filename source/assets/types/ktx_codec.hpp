// libktx behind a header free of the standard library and of libktx's own headers, for module units (`import std`): the
// KTX2 reader of TextureAsset and its writer for the cooker. Levels are exchanged in the asset libraries' order: level 0
// first, each level its layers, each layer its faces, each face its depth slices, rows top to bottom, tightly packed.
#pragma once

/// The shape of a texture: its format (a Vulkan format number), size, layers, faces (1 or 6) and mip levels.
struct GfxKtxShape
{
    unsigned format;
    unsigned width;
    unsigned height;
    unsigned depth;
    unsigned layers;
    unsigned faces;
    unsigned levels;
};

/// What reading or writing gave.
enum GfxKtxStatus
{
    GFX_KTX_OK = 0,            ///< Done.
    GFX_KTX_NOT_KTX = 1,       ///< Not a KTX file (no KTX1 or KTX2 identifier).
    GFX_KTX_CORRUPT = 2,       ///< A KTX file that is damaged, truncated or inconsistent.
    GFX_KTX_UNSUPPORTED = 3,   ///< A valid KTX file this build does not read (KTX1, Basis Universal, no Vulkan format).
    GFX_KTX_OUT_OF_MEMORY = 4, ///< Memory ran out.
    GFX_KTX_FAILED = 5,        ///< libktx failed otherwise (a defect).
};

/// An open KTX file (its header and metadata read, its texels not yet).
struct GfxKtxReader;

/// Opens the KTX file in @p bytes (which must outlive the reader): its shape into @p shape. @p reason (may be null)
/// receives a static text on failure. Returns a GfxKtxStatus; on success *reader must be closed.
int gfx_ktx_open(const unsigned char* bytes,
                 unsigned long long size,
                 GfxKtxReader** reader,
                 GfxKtxShape* shape,
                 const char** reason);

/// Reads the texels of @p reader — inflated when supercompressed with zstd or zlib — into @p texels, which holds exactly
/// @p texel_bytes: what the shape holds (CORRUPT when libktx's level sizes say otherwise). Returns a GfxKtxStatus.
int gfx_ktx_load(GfxKtxReader* reader,
                 unsigned char* texels,
                 unsigned long long texel_bytes,
                 const char** reason);

/// Closes @p reader (null: nothing).
void gfx_ktx_close(GfxKtxReader* reader);

/// Memory for @p bytes bytes, or nullptr.
typedef unsigned char* (*GfxKtxAllocate)(void* context, unsigned long long bytes);

/// Writes a KTX2 file of @p shape holding @p texels (@p texel_bytes: exactly what the shape holds), supercompressed with zstd
/// at @p zstd_level (0: not supercompressed), its KTXwriter @p writer (libktx appends its version), into the memory
/// @p allocate returns. The bytes depend only on the arguments. Returns a GfxKtxStatus.
int gfx_ktx_write(const GfxKtxShape* shape,
                  const unsigned char* texels,
                  unsigned long long texel_bytes,
                  int zstd_level,
                  const char* writer,
                  GfxKtxAllocate allocate,
                  void* context,
                  const char** reason);
