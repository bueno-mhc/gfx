// The cooked formats of the blob and shader assets (docs/asset-formats.md): readers that validate everything once, writers
// that give the same bytes for the same asset.
module gfx.assets.types;

import std;
import gfx.core.binary;
import gfx.assets.enums;
import gfx.assets.handles;
import gfx.assets.errors;
import gfx.assets.core;

namespace gfx::assets
{

namespace
{

// Blob header (BLOB_HEADER_BYTES): magic[4] (0), version u16 (4), flags u16 (6), schema u64 (8), size u64 (16).
constexpr std::size_t BLOB_VERSION = 4;
constexpr std::size_t BLOB_FLAGS = 6;
constexpr std::size_t BLOB_SCHEMA = 8;
constexpr std::size_t BLOB_SIZE = 16;

// Shader header (SHADER_HEADER_BYTES): magic[4] (0), version u16 (4), stage u8 (6), reserved u8 (7), SPIR-V words u32 (8),
// bindings u32 (12), constants u32 (16), push-constant bytes u32 (20), workgroup x/y/z u32 (24, 28, 32), entry-point length
// u32 (36; the name at offset 0 of the names), names bytes u32 (40), reserved u32 (44). Then the SPIR-V words, the binding
// records — set u32 (0), binding u32 (4), kind u8 (8), reserved[3], count u32 (12), name offset u32 (16), name length u32
// (20) —, the constant records — id u32 (0), kind u8 (4), reserved[3], default u32 (8), name offset u16 (12), name length
// u16 (14) —, and the names.
constexpr std::size_t SHADER_VERSION = 4;
constexpr std::size_t SHADER_STAGE = 6;
constexpr std::size_t SHADER_WORDS = 8;
constexpr std::size_t SHADER_BINDINGS = 12;
constexpr std::size_t SHADER_CONSTANTS = 16;
constexpr std::size_t SHADER_PUSH_CONSTANTS = 20;
constexpr std::size_t SHADER_WORKGROUP = 24;
constexpr std::size_t SHADER_ENTRY_LENGTH = 36;
constexpr std::size_t SHADER_NAMES = 40;
constexpr std::size_t BINDING_SET = 0;
constexpr std::size_t BINDING_BINDING = 4;
constexpr std::size_t BINDING_KIND = 8;
constexpr std::size_t BINDING_COUNT = 12;
constexpr std::size_t BINDING_NAME_OFFSET = 16;
constexpr std::size_t BINDING_NAME_LENGTH = 20;
constexpr std::size_t CONSTANT_ID = 0;
constexpr std::size_t CONSTANT_KIND = 4;
constexpr std::size_t CONSTANT_DEFAULT = 8;
constexpr std::size_t CONSTANT_NAME_OFFSET = 12;
constexpr std::size_t CONSTANT_NAME_LENGTH = 14;

constexpr std::uint32_t SPIRV_MAGIC = 0x07230203;

auto
corrupt(std::string_view message,
        AssetGuid guid) -> std::unexpected<AssetError>
{
    return std::unexpected(AssetError{.code = AssetErrorCode::CORRUPT, .message = message, .guid = guid});
}

auto
magic_matches(std::span<const std::byte> bytes,
              const std::array<char, 4>& magic) noexcept -> bool
{
    for (std::size_t index = 0; index < magic.size(); ++index)
    {
        if (std::to_integer<char>(bytes[index]) != magic[index])
        {
            return false;
        }
    }
    return true;
}

void
put_magic(std::span<std::byte> bytes,
          const std::array<char, 4>& magic) noexcept
{
    for (std::size_t index = 0; index < magic.size(); ++index)
    {
        bytes[index] = static_cast<std::byte>(magic[index]);
    }
}

/// The text of [@p offset, @p offset + @p length) of @p names, if it lies inside and is short enough.
auto
name_in(std::span<const std::byte> names,
        std::uint64_t offset,
        std::uint64_t length) -> std::optional<std::string>
{
    if (length > MAXIMUM_SHADER_NAME_BYTES || offset > names.size() || length > names.size() - offset)
    {
        return std::nullopt;
    }
    const auto* first = reinterpret_cast<const char*>(names.data() + offset);
    return std::string{first, static_cast<std::size_t>(length)};
}

[[noreturn]] void
refuse_shader(std::string problem)
{
    throw AssetManagerError({.subsystem = AssetSubsystem::IMPORT,
                             .operation = "write_shader",
                             .problems = {std::move(problem)},
                             .suggestion = "give the shader SPIR-V and names of at most MAXIMUM_SHADER_NAME_BYTES bytes"});
}

} // namespace

// ================================================================================================= Blob

auto
BlobAsset::decode(const DecodeInput& input) -> std::expected<BlobAsset, AssetError>
{
    const std::span<const std::byte> bytes = input.bytes;
    if (bytes.size() < BLOB_HEADER_BYTES || !magic_matches(bytes, BLOB_MAGIC))
    {
        return corrupt("not a cooked blob", input.guid);
    }
    if (load_little_endian<std::uint16_t>(bytes, BLOB_VERSION) != BLOB_FORMAT_VERSION || load_little_endian<std::uint16_t>(bytes, BLOB_FLAGS) != 0)
    {
        return std::unexpected(AssetError{.code = AssetErrorCode::UNSUPPORTED_VERSION, .message = "another version of the blob format", .guid = input.guid});
    }
    if (load_little_endian<std::uint64_t>(bytes, BLOB_SIZE) != bytes.size() - BLOB_HEADER_BYTES)
    {
        return corrupt("the blob is not as long as its header says", input.guid);
    }
    return BlobAsset{.schema = load_little_endian<std::uint64_t>(bytes, BLOB_SCHEMA), .bytes = {bytes.begin() + BLOB_HEADER_BYTES, bytes.end()}};
}

auto
write_blob(std::uint64_t schema,
           std::span<const std::byte> bytes) -> std::vector<std::byte>
{
    std::vector<std::byte> written(BLOB_HEADER_BYTES + bytes.size());
    put_magic(written, BLOB_MAGIC);
    store_little_endian<std::uint16_t>(written, BLOB_VERSION, BLOB_FORMAT_VERSION);
    store_little_endian<std::uint16_t>(written, BLOB_FLAGS, 0);
    store_little_endian<std::uint64_t>(written, BLOB_SCHEMA, schema);
    store_little_endian<std::uint64_t>(written, BLOB_SIZE, bytes.size());
    std::ranges::copy(bytes, written.begin() + BLOB_HEADER_BYTES);
    return written;
}

// ================================================================================================= Shader

auto
ShaderAsset::decode(const DecodeInput& input) -> std::expected<ShaderAsset, AssetError>
{
    // The header, then every count against the size, every record's enumeration and name, the SPIR-V magic.
    const std::span<const std::byte> bytes = input.bytes;
    if (bytes.size() < SHADER_HEADER_BYTES || !magic_matches(bytes, SHADER_MAGIC))
    {
        return corrupt("not a cooked shader", input.guid);
    }
    if (load_little_endian<std::uint16_t>(bytes, SHADER_VERSION) != SHADER_FORMAT_VERSION)
    {
        return std::unexpected(AssetError{.code = AssetErrorCode::UNSUPPORTED_VERSION, .message = "another version of the shader format", .guid = input.guid});
    }
    const std::uint64_t words = load_little_endian<std::uint32_t>(bytes, SHADER_WORDS);
    const std::uint64_t binding_count = load_little_endian<std::uint32_t>(bytes, SHADER_BINDINGS);
    const std::uint64_t constant_count = load_little_endian<std::uint32_t>(bytes, SHADER_CONSTANTS);
    const std::uint64_t names_bytes = load_little_endian<std::uint32_t>(bytes, SHADER_NAMES);
    const std::uint64_t bindings_at = SHADER_HEADER_BYTES + words * 4;
    const std::uint64_t constants_at = bindings_at + binding_count * SHADER_BINDING_RECORD_BYTES;
    const std::uint64_t names_at = constants_at + constant_count * SHADER_CONSTANT_RECORD_BYTES;
    if (words < 5 || words > bytes.size() / 4 || binding_count > bytes.size() / SHADER_BINDING_RECORD_BYTES
        || constant_count > bytes.size() / SHADER_CONSTANT_RECORD_BYTES || names_at + names_bytes != bytes.size())
    {
        return corrupt("the shader's counts do not match its size", input.guid);
    }
    const auto stage = std::to_integer<std::uint8_t>(bytes[SHADER_STAGE]);
    if (stage >= ENUMERATOR_COUNT<ShaderAssetStage>)
    {
        return corrupt("the shader's stage is unknown", input.guid);
    }
    const std::span<const std::byte> names = bytes.subspan(static_cast<std::size_t>(names_at));
    ShaderAsset shader{.stage = static_cast<ShaderAssetStage>(stage),
                       .push_constant_bytes = load_little_endian<std::uint32_t>(bytes, SHADER_PUSH_CONSTANTS),
                       .workgroup_size = {load_little_endian<std::uint32_t>(bytes, SHADER_WORKGROUP), load_little_endian<std::uint32_t>(bytes, SHADER_WORKGROUP + 4),
                                          load_little_endian<std::uint32_t>(bytes, SHADER_WORKGROUP + 8)}};
    std::optional<std::string> entry = name_in(names, 0, load_little_endian<std::uint32_t>(bytes, SHADER_ENTRY_LENGTH));
    if (!entry || entry->empty())
    {
        return corrupt("the shader's entry point name is missing or out of bounds", input.guid);
    }
    shader.entry_point = std::move(*entry);
    shader.spirv.resize(static_cast<std::size_t>(words));
    for (std::size_t word = 0; word < shader.spirv.size(); ++word)
    {
        shader.spirv[word] = load_little_endian<std::uint32_t>(bytes, SHADER_HEADER_BYTES + word * 4);
    }
    if (shader.spirv.front() != SPIRV_MAGIC)
    {
        return corrupt("the shader's code is not SPIR-V", input.guid);
    }
    shader.bindings.reserve(static_cast<std::size_t>(binding_count));
    for (std::uint64_t index = 0; index < binding_count; ++index)
    {
        const std::span<const std::byte> record = bytes.subspan(static_cast<std::size_t>(bindings_at + index * SHADER_BINDING_RECORD_BYTES), SHADER_BINDING_RECORD_BYTES);
        const auto kind = std::to_integer<std::uint8_t>(record[BINDING_KIND]);
        std::optional<std::string> name =
            name_in(names, load_little_endian<std::uint32_t>(record, BINDING_NAME_OFFSET), load_little_endian<std::uint32_t>(record, BINDING_NAME_LENGTH));
        if (kind >= ENUMERATOR_COUNT<ShaderBindingKind> || !name)
        {
            return corrupt("a shader binding has an unknown kind or a name out of bounds", input.guid);
        }
        shader.bindings.push_back(ShaderBinding{.set = load_little_endian<std::uint32_t>(record, BINDING_SET),
                                                .binding = load_little_endian<std::uint32_t>(record, BINDING_BINDING),
                                                .kind = static_cast<ShaderBindingKind>(kind),
                                                .count = load_little_endian<std::uint32_t>(record, BINDING_COUNT),
                                                .name = std::move(*name)});
    }
    shader.constants.reserve(static_cast<std::size_t>(constant_count));
    for (std::uint64_t index = 0; index < constant_count; ++index)
    {
        const std::span<const std::byte> record = bytes.subspan(static_cast<std::size_t>(constants_at + index * SHADER_CONSTANT_RECORD_BYTES), SHADER_CONSTANT_RECORD_BYTES);
        const auto kind = std::to_integer<std::uint8_t>(record[CONSTANT_KIND]);
        std::optional<std::string> name =
            name_in(names, load_little_endian<std::uint16_t>(record, CONSTANT_NAME_OFFSET), load_little_endian<std::uint16_t>(record, CONSTANT_NAME_LENGTH));
        if (kind >= ENUMERATOR_COUNT<ShaderConstantKind> || !name)
        {
            return corrupt("a shader constant has an unknown kind or a name out of bounds", input.guid);
        }
        shader.constants.push_back(ShaderConstant{.id = load_little_endian<std::uint32_t>(record, CONSTANT_ID),
                                                  .kind = static_cast<ShaderConstantKind>(kind),
                                                  .default_value = load_little_endian<std::uint32_t>(record, CONSTANT_DEFAULT),
                                                  .name = std::move(*name)});
    }
    return shader;
}

auto
ShaderAsset::memory_bytes() const noexcept -> std::uint64_t
{
    std::uint64_t total = sizeof(ShaderAsset) + entry_point.capacity() + spirv.capacity() * sizeof(std::uint32_t);
    for (const ShaderBinding& binding : bindings)
    {
        total += sizeof(ShaderBinding) + binding.name.capacity();
    }
    for (const ShaderConstant& constant : constants)
    {
        total += sizeof(ShaderConstant) + constant.name.capacity();
    }
    return total;
}

auto
write_shader(const ShaderAsset& shader) -> std::vector<std::byte>
{
    // The names first (the entry point at offset 0), then the sections in order.
    if (shader.spirv.size() < 5 || shader.spirv.front() != SPIRV_MAGIC)
    {
        refuse_shader("the SPIR-V is missing or does not start with its magic number");
    }
    std::string names = shader.entry_point;
    const auto add_name = [&](const std::string& name) -> std::uint32_t
    {
        if (name.size() > MAXIMUM_SHADER_NAME_BYTES)
        {
            refuse_shader(std::format("the name '{}' is longer than {} bytes", name, MAXIMUM_SHADER_NAME_BYTES));
        }
        const auto offset = static_cast<std::uint32_t>(names.size());
        names += name;
        return offset;
    };
    if (shader.entry_point.empty() || shader.entry_point.size() > MAXIMUM_SHADER_NAME_BYTES)
    {
        refuse_shader("the entry point name is empty or too long");
    }
    std::vector<std::uint32_t> binding_names;
    for (const ShaderBinding& binding : shader.bindings)
    {
        binding_names.push_back(add_name(binding.name));
    }
    std::vector<std::uint32_t> constant_names;
    for (const ShaderConstant& constant : shader.constants)
    {
        constant_names.push_back(add_name(constant.name));
    }
    if (names.size() > std::numeric_limits<std::uint16_t>::max())
    {
        refuse_shader("the shader's names take more than 64 KiB");
    }
    const std::size_t bindings_at = SHADER_HEADER_BYTES + shader.spirv.size() * 4;
    const std::size_t constants_at = bindings_at + shader.bindings.size() * SHADER_BINDING_RECORD_BYTES;
    const std::size_t names_at = constants_at + shader.constants.size() * SHADER_CONSTANT_RECORD_BYTES;
    std::vector<std::byte> written(names_at + names.size());
    put_magic(written, SHADER_MAGIC);
    store_little_endian<std::uint16_t>(written, SHADER_VERSION, SHADER_FORMAT_VERSION);
    written[SHADER_STAGE] = static_cast<std::byte>(std::to_underlying(shader.stage));
    store_little_endian<std::uint32_t>(written, SHADER_WORDS, static_cast<std::uint32_t>(shader.spirv.size()));
    store_little_endian<std::uint32_t>(written, SHADER_BINDINGS, static_cast<std::uint32_t>(shader.bindings.size()));
    store_little_endian<std::uint32_t>(written, SHADER_CONSTANTS, static_cast<std::uint32_t>(shader.constants.size()));
    store_little_endian<std::uint32_t>(written, SHADER_PUSH_CONSTANTS, shader.push_constant_bytes);
    for (std::size_t axis = 0; axis < 3; ++axis)
    {
        store_little_endian<std::uint32_t>(written, SHADER_WORKGROUP + axis * 4, shader.workgroup_size[axis]);
    }
    store_little_endian<std::uint32_t>(written, SHADER_ENTRY_LENGTH, static_cast<std::uint32_t>(shader.entry_point.size()));
    store_little_endian<std::uint32_t>(written, SHADER_NAMES, static_cast<std::uint32_t>(names.size()));
    for (std::size_t word = 0; word < shader.spirv.size(); ++word)
    {
        store_little_endian<std::uint32_t>(written, SHADER_HEADER_BYTES + word * 4, shader.spirv[word]);
    }
    for (std::size_t index = 0; index < shader.bindings.size(); ++index)
    {
        const ShaderBinding& binding = shader.bindings[index];
        const std::span<std::byte> record = std::span{written}.subspan(bindings_at + index * SHADER_BINDING_RECORD_BYTES, SHADER_BINDING_RECORD_BYTES);
        store_little_endian<std::uint32_t>(record, BINDING_SET, binding.set);
        store_little_endian<std::uint32_t>(record, BINDING_BINDING, binding.binding);
        record[BINDING_KIND] = static_cast<std::byte>(std::to_underlying(binding.kind));
        store_little_endian<std::uint32_t>(record, BINDING_COUNT, binding.count);
        store_little_endian<std::uint32_t>(record, BINDING_NAME_OFFSET, binding_names[index]);
        store_little_endian<std::uint32_t>(record, BINDING_NAME_LENGTH, static_cast<std::uint32_t>(binding.name.size()));
    }
    for (std::size_t index = 0; index < shader.constants.size(); ++index)
    {
        const ShaderConstant& constant = shader.constants[index];
        const std::span<std::byte> record = std::span{written}.subspan(constants_at + index * SHADER_CONSTANT_RECORD_BYTES, SHADER_CONSTANT_RECORD_BYTES);
        store_little_endian<std::uint32_t>(record, CONSTANT_ID, constant.id);
        record[CONSTANT_KIND] = static_cast<std::byte>(std::to_underlying(constant.kind));
        store_little_endian<std::uint32_t>(record, CONSTANT_DEFAULT, constant.default_value);
        store_little_endian<std::uint16_t>(record, CONSTANT_NAME_OFFSET, static_cast<std::uint16_t>(constant_names[index]));
        store_little_endian<std::uint16_t>(record, CONSTANT_NAME_LENGTH, static_cast<std::uint16_t>(constant.name.size()));
    }
    std::ranges::copy(std::as_bytes(std::span{names}), written.begin() + static_cast<std::ptrdiff_t>(names_at));
    return written;
}

} // namespace gfx::assets
