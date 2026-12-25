/// @file imported.cppm
/// @brief What importers produce (the intermediate representations): plain values, no pointer into library memory,
///        normalized at the boundary — images with their top-left texel first and an explicit color space, shaders as SPIR-V
///        with their interface, blobs as canonical bytes — and the settings of each kind.
export module gfx.assets.import:imported;

import std;
import gfx.assets.enums;
import gfx.assets.handles;
import gfx.assets.core;
import gfx.assets.types;

export namespace gfx::assets
{

/// @brief An imported texture: its shape, format, color space and texels — level after level (level 0 first), each level
///        holding its layers in order, each layer its faces, each face its depth slices, rows top to bottom, tightly packed.
struct ImportedTexture
{
    std::uint32_t width = 0;                                   ///< Texels across (level 0).
    std::uint32_t height = 0;                                  ///< Texels down (level 0).
    std::uint32_t depth = 1;                                   ///< Slices (level 0; volume textures).
    std::uint32_t layers = 1;                                  ///< Array layers.
    std::uint32_t faces = 1;                                   ///< 1, or 6 for a cube.
    std::uint32_t mip_levels = 1;                              ///< Levels held.
    TextureFormat format = TextureFormat::UNDEFINED;           ///< Its texel format.
    TextureColorSpace color_space = TextureColorSpace::LINEAR; ///< How its color channels are encoded.
    std::vector<std::byte> texels{};                           ///< Its texels (see above).

    /// @brief Bytes of one face of level @p level (all its depth slices).
    [[nodiscard]] auto face_bytes(std::uint32_t level) const noexcept -> std::uint64_t
    {
        return texture_level_bytes(format, std::max(1U, width >> level), std::max(1U, height >> level), std::max(1U, depth >> level));
    }

    /// @brief Bytes of level @p level (every layer and face).
    [[nodiscard]] auto level_bytes(std::uint32_t level) const noexcept -> std::uint64_t
    {
        return face_bytes(level) * layers * faces;
    }

    /// @brief Where level @p level starts in texels.
    [[nodiscard]] auto level_offset(std::uint32_t level) const noexcept -> std::uint64_t
    {
        std::uint64_t offset = 0;
        for (std::uint32_t earlier = 0; earlier < level; ++earlier)
        {
            offset += level_bytes(earlier);
        }
        return offset;
    }

    /// @brief Bytes every level holds together (what texels must hold).
    [[nodiscard]] auto total_bytes() const noexcept -> std::uint64_t
    {
        return level_offset(mip_levels);
    }

    [[nodiscard]] auto operator==(const ImportedTexture&) const -> bool = default;
};

/// @brief How a texture is imported.
struct TextureImportSettings
{
    std::optional<TextureColorSpace> color_space{}; ///< Forced (else: sRGB for 8-bit color images, linear otherwise).
    bool keep_channels = false;                     ///< Keep one and two channels as R8 and R8G8 (else everything is RGBA).

    [[nodiscard]] auto operator==(const TextureImportSettings&) const -> bool = default;
};

/// @brief How an imported texture is cooked (process_texture(), cook_texture()).
struct TextureCookSettings
{
    TextureEncoding encoding = TextureEncoding::AUTOMATIC;               ///< The format it is cooked to.
    TextureContent content = TextureContent::COLOR;                      ///< What it holds (AUTOMATIC's choice, normal maps' mips).
    bool generate_mipmaps = true;                                        ///< Make the full chain when it has one level.
    MipmapFilter filter = MipmapFilter::BOX;                             ///< The filter making them (BOX on power-of-two sizes,
                                                                         ///< else LINEAR).
    BlockCompressionQuality quality = BlockCompressionQuality::HIGH;     ///< How long BC7 may take.
    int supercompression_level = TEXTURE_SUPERCOMPRESSION_LEVEL;         ///< zstd level of the KTX2 file (0: none).

    [[nodiscard]] auto operator==(const TextureCookSettings&) const -> bool = default;
};

/// @brief How a virtual texture is cut and stored (docs/asset-formats.md "Virtual textures"); each layer's encoding, content
///        and quality come from its own TextureCookSettings.
struct VirtualTextureCookSettings
{
    std::uint32_t tile_size = VIRTUAL_TEXTURE_TILE_SIZE;           ///< Core texels of a tile (a power of two, 64 to 256).
    VirtualTextureAddress address = VirtualTextureAddress::CLAMP;  ///< What the borders hold at the edges.
    CompressionKind compression = CompressionKind::ZSTD;           ///< How each tile is compressed (stored when it does not shrink).
    int compression_level = VIRTUAL_TEXTURE_COMPRESSION_LEVEL;     ///< zstd 1–22; LZ4 0 fast or 1–12 high compression.

    [[nodiscard]] auto operator==(const VirtualTextureCookSettings&) const -> bool = default;
};

/// @brief How virtualized geometry is cooked (docs/asset-formats.md "Virtualized geometry").
struct GeometryCookSettings
{
    std::uint32_t cluster_triangles = GEOMETRY_CLUSTER_TRIANGLES; ///< Triangles (and vertices) of a cluster at most (16 to 256).
    std::uint32_t position_bits = GEOMETRY_POSITION_BITS;         ///< Bits of each axis of the position grid over the box (8 to 24).
    std::uint32_t page_bytes = GEOMETRY_PAGE_BYTES;               ///< The most bytes a decoded page takes (a GPU pool's slot).
    std::uint32_t hierarchy_width = GEOMETRY_HIERARCHY_WIDTH;     ///< Children of a hierarchy node (2 to 8).
    CompressionKind compression = CompressionKind::ZSTD;          ///< How each page is compressed (stored when it does not shrink).
    int compression_level = GEOMETRY_COMPRESSION_LEVEL;           ///< zstd 1–22; LZ4 0 fast or 1–12 high compression.
    GeometryCodec codec = GeometryCodec::MESHOPTIMIZER;           ///< How pages encode their clusters before compression (both lossless).
    float normal_weight = 0.5F;                                   ///< How much normals count against positions when simplifying.
    float uv_weight = 0.5F;                                       ///< How much texture coordinates count (their seams are kept).

    [[nodiscard]] auto operator==(const GeometryCookSettings&) const -> bool = default;
};

/// @brief Which of a scene's meshes become virtualized geometry, and how (smaller ones stay MeshAssets).
struct SceneGeometrySettings
{
    std::uint32_t minimum_triangles = GEOMETRY_SCENE_MINIMUM_TRIANGLES; ///< Meshes with at least this many triangles.
    GeometryCookSettings cook{};                                        ///< How they are cooked.

    [[nodiscard]] auto operator==(const SceneGeometrySettings&) const -> bool = default;
};

/// @brief How a scene cooks as a world streamed in cells (the sidecar's "scene": {"world": {...}}): its instances placed in square
///        cells over X and Z, a manifest per cell, the world listing them, the pack ordered cell by cell.
struct SceneWorldSettings
{
    float cell_size = WORLD_CELL_SIZE;                ///< A cell's side in meters.
    std::string layer{WORLD_DEFAULT_LAYER};           ///< The data layer its cells go in (1 to MAXIMUM_WORLD_LAYER_NAME_BYTES bytes).

    [[nodiscard]] auto operator==(const SceneWorldSettings&) const -> bool = default;
};

/// @brief No index (a node without a parent or mesh, a primitive without a material, a slot without an image).
inline constexpr std::uint32_t NO_IMPORTED_INDEX = 0xFFFFFFFFU;

/// @brief An image a scene holds or references: its bytes (read from the scene, or from the file it names through the
///        FileSource), for the texture importers.
struct ImportedImage
{
    std::string name{};             ///< As the source names it, or the file it came from.
    std::string mime_type{};        ///< "image/png", "image/jpeg", "image/ktx2" ... (may be empty).
    std::vector<std::byte> bytes{}; ///< Its file's bytes.

    [[nodiscard]] auto operator==(const ImportedImage&) const -> bool = default;
};

/// @brief A material's use of an image.
struct ImportedMaterialTexture
{
    std::uint32_t image = NO_IMPORTED_INDEX; ///< The scene's image (or none).
    std::uint32_t texcoord = 0;              ///< The texture coordinates it reads (0 or 1; KHR_texture_transform's override applied).
    MaterialTextureTransform transform{};    ///< KHR_texture_transform.

    [[nodiscard]] auto operator==(const ImportedMaterialTexture&) const -> bool = default;
};

/// @brief A metallic-roughness PBR material (glTF's).
struct ImportedMaterial
{
    std::string name{};                                       ///< As the source names it.
    std::array<float, 4> base_color{1.0F, 1.0F, 1.0F, 1.0F}; ///< Linear RGBA factor.
    std::array<float, 3> emissive{0.0F, 0.0F, 0.0F};          ///< Linear RGB factor.
    float emissive_strength = 1.0F;                           ///< KHR_materials_emissive_strength.
    float metallic = 1.0F;                                    ///< Factor.
    float roughness = 1.0F;                                   ///< Factor.
    float normal_scale = 1.0F;                                ///< The normal texture's scale.
    float occlusion_strength = 1.0F;                          ///< The occlusion texture's strength.
    float alpha_cutoff = 0.5F;                                ///< MASK's threshold.
    MaterialAlphaMode alpha_mode = MaterialAlphaMode::SOLID;  ///< How alpha is used.
    MaterialFlag flags = MaterialFlag::NONE;                  ///< Double-sided, unlit.
    MaterialExtension extensions = MaterialExtension::NONE;   ///< The glTF material extensions it uses.
    MaterialExtensionFactors factors{};                       ///< Their values.
    std::array<ImportedMaterialTexture, MATERIAL_TEXTURE_SLOTS> textures{}; ///< By MaterialTexture.

    [[nodiscard]] auto operator==(const ImportedMaterial&) const -> bool = default;
};

/// @brief Triangles drawn with one material: vertex attributes (each empty or one per vertex) and indices.
struct ImportedPrimitive
{
    std::vector<std::array<float, 3>> positions{};          ///< Positions (always).
    std::vector<std::array<float, 3>> normals{};            ///< Unit normals.
    std::vector<std::array<float, 4>> tangents{};           ///< Unit tangents, w = handedness (±1).
    std::vector<std::array<float, 2>> uv0{};                ///< First texture coordinates.
    std::vector<std::array<float, 2>> uv1{};                ///< Second texture coordinates.
    std::vector<std::array<float, 4>> colors{};             ///< Linear RGBA.
    std::vector<std::array<std::uint16_t, 4>> joints{};     ///< Skin joints.
    std::vector<std::array<float, 4>> weights{};            ///< Skin weights.
    std::vector<std::uint32_t> indices{};                   ///< Triangles (a multiple of 3).
    std::uint32_t material = NO_IMPORTED_INDEX;             ///< The scene's material (or none).

    [[nodiscard]] auto operator==(const ImportedPrimitive&) const -> bool = default;
};

/// @brief A mesh: its primitives.
struct ImportedMeshData
{
    std::string name{};                          ///< As the source names it.
    std::vector<ImportedPrimitive> primitives{}; ///< At least one.

    [[nodiscard]] auto operator==(const ImportedMeshData&) const -> bool = default;
};

/// @brief A node of a scene's hierarchy.
struct ImportedSceneNode
{
    std::string name{};                                         ///< As the source names it.
    std::uint32_t parent = NO_IMPORTED_INDEX;                   ///< Its parent node.
    std::array<float, 3> translation{};                         ///< Relative to its parent.
    std::array<float, 4> rotation{0.0F, 0.0F, 0.0F, 1.0F};      ///< Quaternion x, y, z, w.
    std::array<float, 3> scale{1.0F, 1.0F, 1.0F};               ///< Relative to its parent.
    std::uint32_t mesh = NO_IMPORTED_INDEX;                     ///< The mesh it carries.

    [[nodiscard]] auto operator==(const ImportedSceneNode&) const -> bool = default;
};

/// @brief An imported scene: nodes, meshes, materials and images — right-handed, Y up, meters, counter-clockwise front faces.
struct ImportedScene
{
    std::vector<ImportedSceneNode> nodes{};      ///< Its hierarchy.
    std::vector<ImportedMeshData> meshes{};      ///< Its meshes.
    std::vector<ImportedMaterial> materials{};   ///< Its materials.
    std::vector<ImportedImage> images{};         ///< Its images.

    [[nodiscard]] auto operator==(const ImportedScene&) const -> bool = default;
};

/// @brief How a scene is imported.
struct SceneImportSettings
{
    float scale = 1.0F; ///< Multiplies positions and translations (the source's units to meters).

    [[nodiscard]] auto operator==(const SceneImportSettings&) const -> bool = default;
};

/// @brief How a scene's meshes and textures are cooked.
struct SceneCookSettings
{
    bool optimize = true;                                            ///< Vertex cache, overdraw and vertex fetch order.
    float overdraw_threshold = 1.05F;                                ///< How much vertex cache efficiency overdraw may cost.
    TextureCookSettings textures{};                                  ///< How its images are cooked (content set by their use).
    std::optional<PhysicsShapeKind> collision{};                     ///< TRIANGLE_MESH or CONVEX_HULL: a collision shape per mesh too.
    std::optional<SceneGeometrySettings> geometry{};                 ///< Large meshes cooked as virtualized geometry.
    std::optional<SceneWorldSettings> world{};                       ///< The scene cooked as a world streamed in cells too.
    AssetGuid guid{};                                                ///< The scene's GUID: virtualized geometry names its page data
                                                                     ///< by the GUID derived from it ("geometry/<mesh>/pages"), a
                                                                     ///< world its cells and their assets.

    [[nodiscard]] auto operator==(const SceneCookSettings&) const -> bool = default;
};

/// @brief An imported sound: its samples as floats, its loop region and comments; an Ogg Opus or Vorbis source's stream kept
///        (AudioEncoding::KEEP stores it as it is).
struct ImportedAudio
{
    std::uint32_t channels = 0;               ///< Interleaved channels.
    std::uint32_t sample_rate = 0;            ///< Frames a second.
    std::vector<float> samples{};             ///< frames × channels, interleaved, nominally in [-1, 1].
    std::uint64_t loop_start = 0;             ///< The first frame of its loop region.
    std::uint64_t loop_end = 0;               ///< One past its loop region (no region when not past loop_start).
    std::vector<std::string> tags{};          ///< Its comments, "KEY=value" (Vorbis comment style), in order.
    std::optional<AudioCodec> stream_codec{}; ///< OPUS or VORBIS when the source is such an Ogg stream.
    std::vector<std::byte> stream{};          ///< That stream's bytes.

    /// @brief Its length in frames.
    [[nodiscard]] auto frames() const noexcept -> std::uint64_t
    {
        return channels == 0 ? 0 : samples.size() / channels;
    }

    [[nodiscard]] auto operator==(const ImportedAudio&) const -> bool = default;
};

/// @brief How a sound is imported.
struct AudioImportSettings
{
    bool downmix = false; ///< Mix every channel into one (the source's stream is then not kept).

    [[nodiscard]] auto operator==(const AudioImportSettings&) const -> bool = default;
};

/// @brief How a sound is cooked.
struct AudioCookSettings
{
    AudioEncoding encoding = AudioEncoding::AUTOMATIC;           ///< What it is cooked to.
    std::uint32_t bitrate = 0;                                   ///< Opus bits a second (0: DEFAULT_OPUS_BITRATE_PER_CHANNEL each channel).
    std::uint32_t complexity = 10;                               ///< Opus' encoder complexity (0 to 10).
    double streaming_seconds = DEFAULT_AUDIO_STREAMING_SECONDS;   ///< AUTOMATIC: sounds at least this long are streamed.

    [[nodiscard]] auto operator==(const AudioCookSettings&) const -> bool = default;
};

/// @brief Imported physics data: the geometry to cook (gfx::assets_physics builds it into the physics library's shapes).
struct ImportedPhysics
{
    PhysicsShapeData shape{}; ///< What is cooked.

    [[nodiscard]] auto operator==(const ImportedPhysics&) const -> bool = default;
};

/// @brief How physics data is imported.
struct PhysicsImportSettings
{
    float scale = 1.0F; ///< Multiplies positions (the source's units to meters).

    [[nodiscard]] auto operator==(const PhysicsImportSettings&) const -> bool = default;
};

/// @brief A file another tool already wrote in a runtime format, stored as it is under its type.
struct ImportedPrecooked
{
    std::string type_name{};        ///< Its runtime type (ANIMATION_ASSET_TYPE_NAME, UI_ATLAS_ASSET_TYPE_NAME).
    std::vector<std::byte> bytes{}; ///< The file.

    [[nodiscard]] auto operator==(const ImportedPrecooked&) const -> bool = default;
};

/// @brief How a precooked file is imported (nothing to choose).
struct PrecookedImportSettings
{
    [[nodiscard]] auto operator==(const PrecookedImportSettings&) const -> bool = default;
};

/// @brief An imported shader: the cooked shader (SPIR-V and interface) and the files its source included.
struct ImportedShader
{
    ShaderAsset shader{};                    ///< What is cooked.
    std::vector<std::string> included_files{}; ///< Files the source included (resolved paths): it depends on them.

    [[nodiscard]] auto operator==(const ImportedShader&) const -> bool = default;
};

/// @brief A preprocessor definition.
struct ShaderDefinition
{
    std::string name{};  ///< The macro.
    std::string value{}; ///< Its value (may be empty).

    [[nodiscard]] auto operator==(const ShaderDefinition&) const -> bool = default;
};

/// @brief How a shader is imported.
struct ShaderImportSettings
{
    std::optional<ShaderAssetStage> stage{};                ///< Its stage (else from the extension: .vert, .frag, .comp, ...).
    ShaderSourceLanguage language = ShaderSourceLanguage::GLSL; ///< Its language (.hlsl: HLSL).
    std::string entry_point = "main";                       ///< Its entry point (GLSL: always main).
    std::vector<ShaderDefinition> definitions{};            ///< Preprocessor definitions.
    bool debug_information = false;                         ///< Keep line information and the source in the SPIR-V.

    [[nodiscard]] auto operator==(const ShaderImportSettings&) const -> bool = default;
};

/// @brief An imported blob: canonical bytes of a schema.
struct ImportedBlob
{
    std::uint64_t schema = 0;        ///< blob_schema() of its schema's name.
    std::vector<std::byte> bytes{}; ///< Its canonical bytes.

    [[nodiscard]] auto operator==(const ImportedBlob&) const -> bool = default;
};

/// @brief How a blob is imported.
struct BlobImportSettings
{
    std::string schema{}; ///< Its schema's name (blob_schema() makes the id cooked with it).

    [[nodiscard]] auto operator==(const BlobImportSettings&) const -> bool = default;
};

} // namespace gfx::assets
