/// @file shader.cppm
/// @brief ShaderAsset: a shader compiled to SPIR-V with its interface. Cooked as a 48-byte header, the SPIR-V words, binding
///        records (24 bytes), specialization-constant records (16 bytes) and a table of names (docs/asset-formats.md).
///        The application makes its graphics ShaderModule from spirv and checks its pipeline layout against bindings.
export module gfx.assets.types:shader;

import std;
import gfx.assets.enums;
import gfx.assets.handles;
import gfx.assets.errors;
import gfx.assets.core;

export namespace gfx::assets
{

/// @brief A descriptor binding a shader uses.
struct ShaderBinding
{
    std::uint32_t set = 0;                                 ///< Its descriptor set.
    std::uint32_t binding = 0;                             ///< Its binding in the set.
    ShaderBindingKind kind = ShaderBindingKind::UNIFORM_BUFFER; ///< What it holds.
    std::uint32_t count = 1;                               ///< Array elements (0: a runtime-sized array).
    std::string name{};                                    ///< Its name in the source (may be empty).

    [[nodiscard]] auto operator==(const ShaderBinding&) const -> bool = default;
};

/// @brief A specialization constant of a shader.
struct ShaderConstant
{
    std::uint32_t id = 0;                                   ///< Its constant_id.
    ShaderConstantKind kind = ShaderConstantKind::UNSIGNED; ///< Its type.
    std::uint32_t default_value = 0;                        ///< Its default (a float's bits for FLOAT).
    std::string name{};                                     ///< Its name in the source (may be empty).

    [[nodiscard]] auto operator==(const ShaderConstant&) const -> bool = default;
};

/// @brief A shader compiled to SPIR-V with its interface.
struct ShaderAsset
{
    static constexpr std::string_view ASSET_TYPE_NAME = "Shader";

    ShaderAssetStage stage = ShaderAssetStage::COMPUTE; ///< Its stage.
    std::string entry_point = "main";                   ///< Its entry point.
    std::vector<std::uint32_t> spirv{};                 ///< Its SPIR-V words.
    std::vector<ShaderBinding> bindings{};              ///< Descriptor bindings it uses, by set then binding.
    std::vector<ShaderConstant> constants{};            ///< Its specialization constants, by id.
    std::uint32_t push_constant_bytes = 0;              ///< Bytes of push constants it reads (from offset 0).
    std::array<std::uint32_t, 3> workgroup_size{};      ///< Compute, task and mesh shaders' workgroup size (else 0).

    /// @brief Reads a cooked shader (CORRUPT when anything is inconsistent).
    static auto decode(const DecodeInput& input) -> std::expected<ShaderAsset, AssetError>;

    /// @brief An empty shader (no SPIR-V: the application must not make a module of it).
    static auto placeholder() -> ShaderAsset
    {
        return ShaderAsset{};
    }

    /// @brief The memory it holds.
    [[nodiscard]] auto memory_bytes() const noexcept -> std::uint64_t;

    [[nodiscard]] auto operator==(const ShaderAsset&) const -> bool = default;
};

/// @brief The cooked bytes of @p shader.
/// @throws AssetManagerError when a name is longer than MAXIMUM_SHADER_NAME_BYTES or the SPIR-V is empty.
[[nodiscard]] auto write_shader(const ShaderAsset& shader) -> std::vector<std::byte>;

} // namespace gfx::assets

// The type's handle instantiated once (CLAUDE.md §6, defect 13).
template class gfx::Handle<gfx::assets::AssetTag<gfx::assets::ShaderAsset>>;
