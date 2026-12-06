// AMD's DGF baker (DGFBaker) behind a header free of the standard library, for the virtualized-geometry cooker's
// GeometryCodec::DGF pages. C types only.
#pragma once

/// Packs one cluster into DGF blocks without loss: @p positions holds @p vertex_count vertices as three signed integers each
/// (grid coordinates minus GEOMETRY_DGF_POSITION_BIAS: within DGF's 24-bit anchors, and spanning less than 2^16 on every
/// axis), @p indices @p triangle_count triangles as three indices into them (1 to 256 each). Writes the blocks (128 bytes each)
/// into @p blocks (room for @p block_capacity blocks) and, for each block's vertices in order, the cluster vertex it holds into
/// @p table (room for @p table_capacity bytes). Exponent 0 (positions are integers; DGF raises a block's exponent only over
/// trailing zero bits), no vertex welding, triangles reordered and rotated by DGF's packer with their winding kept. Returns 0,
/// or -1 when DGF cannot (a triangle it dropped, an assertion of its own, too little room): the cooker then encodes the cluster
/// through meshoptimizer's codecs.
int gfx_dgf_encode_cluster(const int* positions,
                           unsigned vertex_count,
                           const unsigned char* indices,
                           unsigned triangle_count,
                           unsigned char* blocks,
                           unsigned block_capacity,
                           unsigned* block_count,
                           unsigned char* table,
                           unsigned table_capacity,
                           unsigned* table_count);
