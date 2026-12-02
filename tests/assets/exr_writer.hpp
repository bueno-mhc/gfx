// OpenEXR files written for the tests (exr_writer.cpp, a plain translation unit over OpenEXR's writer). C types only.
#pragma once

/// Writes a width × height EXR image of @p rgba (four floats a texel, rows top to bottom) with channels @p channels ("RGBA",
/// "RGB", "Y"), HALF (@p half_values) or FLOAT values, compression @p compression (OpenEXR's Compression numbers: 0 none, 1 RLE,
/// 2 ZIPS, 3 ZIP, 4 PIZ, ...) and 16 × 16 tiles when @p tiled, its data window starting at (@p x, @p y); the bytes through
/// @p output. Returns 0 on success.
int gfx_test_write_exr(unsigned width,
                       unsigned height,
                       const float* rgba,
                       const char* channels,
                       int half_values,
                       int compression,
                       int tiled,
                       int x,
                       int y,
                       void* context,
                       void (*output)(void* context, const char* bytes, unsigned long long count));
