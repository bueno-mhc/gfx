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
/// - AudioAsset: a sound as 16-bit samples or an Ogg Opus or Vorbis stream with a loop region; AudioDecoder reads any of them
///   as float frames. AudioStreamer (:audio_stream) decodes playing sounds on its own thread into rings an application's
///   audio thread reads without locks, delivering them to an AudioStreamConsumer.
/// - PhysicsShapeData: cooked physics data (collision shapes, tetrahedral meshes) as plain values; gfx::assets_physics turns it
///   into gfx::physics shapes (PhysicsAsset).
/// - VirtualTextureAsset: a virtual texture's head (header, layers, levels, tile directory), kept resident; its tiles are
///   read by ranges from a tile-data entry (VirtualTextureView, read_virtual_tile(), validate_virtual_texture(),
///   export_virtual_texture()).
/// - GeometryAsset: a virtualized geometry's head (meshes, cluster groups and clusters at every level of detail, hierarchies,
///   pages), kept resident; its pages are read by ranges from a page-data entry (GeometryView, read_geometry_page(),
///   select_geometry_clusters(), validate_geometry(), export_geometry_gltf()).
/// - WorldAsset and WorldCellAsset: a world streamed in cells (its data layers, its cells' coordinates, bounds and manifests) and
///   each cell's manifest (the assets it needs, its instances relative to its corner); WorldPosition places anything exactly
///   at any distance from the origin (a 64-bit cell and a float offset).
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
export import :audio;
export import :audio_stream;
export import :physics_data;
export import :virtual_texture;
export import :geometry;
export import :world;
