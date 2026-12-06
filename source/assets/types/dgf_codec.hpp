// AMD's DGF block decoder (DGFLib) behind a header free of the standard library, for virtualized geometry's GeometryCodec::DGF
// pages (read_geometry_page()) and the cooker's check of what it encoded. C types only.
#pragma once

/// Decodes the 128-byte DGF block at @p block: its vertices' grid coordinates (three signed integers each: the block's anchor
/// plus each offset, shifted by the block's exponent) into @p positions (room for 64 vertices) and its triangles (three
/// block-local vertex indices each, in the block's order and winding) into @p indices (room for 64 triangles). The block is read
/// from a padded copy, and its header must describe what gfx writes (no opacity micromaps, no user data, one geometry
/// identifier, an exponent of 0 to 24 and a front buffer within the block). Allocates nothing. Returns 0, or -1 when the block
/// is damaged (an index past its vertices included, or an assertion of DGFLib's).
int gfx_dgf_decode_block(const unsigned char* block,
                         int* positions,
                         unsigned char* indices,
                         unsigned* vertex_count,
                         unsigned* triangle_count);

/// Makes DGFLib's assertions count a failure for the calling thread and return, instead of raising SIGTRAP (once a process;
/// gfx_dgf_decode_block() calls it).
void gfx_dgf_install_assertion_delegate(void);

/// Assertions DGFLib reported on the calling thread since the last call (the count starts again at 0).
unsigned gfx_dgf_take_assertions(void);

/// Whether DGFLib's assertions on the calling thread throw a C++ exception (deriving from std::exception) once counted, rather
/// than return: for the cooker's encoding (DGFBaker), never for decoding.
void gfx_dgf_throw_assertions(int throw_them);
