/// @file types.cppm
/// @brief The asset types the asset libraries ship (layer "types" of docs/asset-manager-design.md): their CPU sides, cooked
///        formats (docs/asset-formats.md), decoders (for the AssetManager) and writers (for the cooker).
///
/// - BlobAsset: bytes of a schema the application knows (a JSON document made canonical, a binary table), with the
///   schema's id (blob_schema(): FNV-1a of its name).
/// - ShaderAsset: a shader compiled to SPIR-V with its interface — stage, entry point, descriptor bindings (with names),
///   specialization constants, push-constant bytes, workgroup size.
/// - MeshAsset: interleaved, quantized vertices and indices compressed with meshoptimizer's codecs, submeshes naming material
///   slots (its dependencies); a GPU asset (a vertex and an index buffer). MaterialAsset: metallic-roughness PBR parameters
///   and texture slots naming its dependencies.
/// - TextureAsset: a texture cooked as KTX2 (libktx), with its mip levels, layers, faces or slices, uncompressed or in BC
///   blocks; a GPU asset (uploaded through the GpuSink in bands of block rows).
///
/// Readers validate a whole cooked asset before accepting it (sizes, counts, names, enumerations, the SPIR-V magic); writers
/// are deterministic.
export module gfx.assets.types;

export import :blob;
export import :shader;
export import :texture;
export import :mesh;
