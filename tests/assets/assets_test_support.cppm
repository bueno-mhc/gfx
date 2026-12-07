/// @file assets_test_support.cppm
/// @brief Test asset types and helpers of the asset manager's tests.
///
/// - TestNumber: cooked as 8 little-endian bytes; refuses other sizes (CORRUPT); placeholder 0xDEAD. Allocates nothing.
/// - TestBlob: up to 64 bytes kept inline; a first byte 0xFF is refused (DECODE_FAILED), 0xFE makes the decoder throw.
///   Allocates nothing.
/// - TestMesh: up to 4 KiB kept inline, uploaded into a GPU buffer of its size in parts of at most 1 KiB (DEFERRED when the
///   frame's staging runs out); a first byte 0xEE fails the upload. Keeps the dependency handles its decoder got.
///   Allocates nothing.
/// - Guids: GUIDs made from small numbers (number(7) → 00000000-0000-0007-...).
/// - TestVirtualTexture: a virtual texture made without the cooker (its tiles' bytes name them), written into packs.
export module gfx.tests.assets_support;

import std;
import gfx.core.binary;
import gfx.assets;

export namespace gfx::tests
{

/// @brief A number asset.
struct TestNumber
{
    static constexpr std::string_view ASSET_TYPE_NAME = "TestNumber";

    std::uint64_t value = 0;

    static auto decode(const gfx::assets::DecodeInput& input) -> std::expected<TestNumber, gfx::assets::AssetError>
    {
        if (input.bytes.size() != sizeof(std::uint64_t))
        {
            return std::unexpected(gfx::assets::AssetError{.code = gfx::assets::AssetErrorCode::CORRUPT, .message = "a number is 8 bytes"});
        }
        std::uint64_t value = 0;
        for (std::size_t index = 0; index < sizeof(std::uint64_t); ++index)
        {
            value |= static_cast<std::uint64_t>(std::to_integer<std::uint8_t>(input.bytes[index])) << (8U * index);
        }
        return TestNumber{.value = value};
    }

    static auto placeholder() -> TestNumber
    {
        return TestNumber{.value = 0xDEAD};
    }
};

/// @brief A small blob asset.
struct TestBlob
{
    static constexpr std::string_view ASSET_TYPE_NAME = "TestBlob";

    std::array<std::byte, 64> bytes{};
    std::uint32_t size = 0;

    static auto decode(const gfx::assets::DecodeInput& input) -> std::expected<TestBlob, gfx::assets::AssetError>
    {
        if (!input.bytes.empty() && input.bytes.front() == std::byte{0xFE})
        {
            throw std::runtime_error{"a decoder that throws"};
        }
        if (input.bytes.empty() || input.bytes.front() == std::byte{0xFF} || input.bytes.size() > 64)
        {
            return std::unexpected(gfx::assets::AssetError{.code = gfx::assets::AssetErrorCode::DECODE_FAILED, .message = "refused"});
        }
        TestBlob blob{};
        std::ranges::copy(input.bytes, blob.bytes.begin());
        blob.size = static_cast<std::uint32_t>(input.bytes.size());
        return blob;
    }

    static auto placeholder() -> TestBlob
    {
        return TestBlob{};
    }
};

/// @brief A mesh-like asset with a GPU part.
struct TestMesh
{
    static constexpr std::string_view ASSET_TYPE_NAME = "TestMesh";
    static constexpr std::uint32_t CAPACITY = 4096;
    static constexpr std::uint32_t PART = 1024;

    std::array<std::byte, CAPACITY> bytes{};
    std::uint32_t size = 0;
    std::uint32_t uploaded = 0;
    std::uint32_t upload_calls = 0;
    gfx::assets::GpuBufferHandle buffer{};
    std::array<gfx::assets::UntypedAssetHandle, 8> dependencies{};
    std::uint32_t dependency_count = 0;

    static auto decode(const gfx::assets::DecodeInput& input) -> std::expected<TestMesh, gfx::assets::AssetError>
    {
        if (input.bytes.size() > CAPACITY)
        {
            return std::unexpected(gfx::assets::AssetError{.code = gfx::assets::AssetErrorCode::CORRUPT, .message = "a mesh holds at most 4 KiB"});
        }
        TestMesh mesh{};
        std::ranges::copy(input.bytes, mesh.bytes.begin());
        mesh.size = static_cast<std::uint32_t>(input.bytes.size());
        mesh.dependency_count = static_cast<std::uint32_t>(std::min(input.dependencies.size(), mesh.dependencies.size()));
        std::ranges::copy(input.dependencies.first(mesh.dependency_count), mesh.dependencies.begin());
        return mesh;
    }

    static auto placeholder() -> TestMesh
    {
        return TestMesh{};
    }

    auto upload(gfx::assets::GpuUploadContext& context) noexcept -> gfx::assets::UploadResult
    {
        // The buffer once, then the bytes in parts while the frame's staging lasts.
        ++upload_calls;
        if (size == 0)
        {
            return {};
        }
        if (bytes[0] == std::byte{0xEE})
        {
            return gfx::assets::UploadResult{.status = gfx::assets::UploadStatus::FAILURE, .error = {.code = gfx::assets::AssetErrorCode::UPLOAD_FAILED, .message = "refused"}};
        }
        if (!buffer)
        {
            const auto created = context.create_buffer({.size = size, .usage = gfx::assets::GpuBufferUsage::VERTICES, .name = "TestMesh"});
            if (!created)
            {
                return gfx::assets::UploadResult{.status = gfx::assets::UploadStatus::FAILURE, .error = created.error()};
            }
            buffer = *created;
        }
        while (uploaded < size)
        {
            const std::uint32_t piece = std::min(size - uploaded, PART);
            const std::optional<gfx::assets::StagingAllocation> staging = context.allocate_staging(piece);
            if (!staging)
            {
                return gfx::assets::UploadResult{.status = gfx::assets::UploadStatus::DEFERRED, .gpu_bytes = size};
            }
            std::ranges::copy(std::span{bytes}.subspan(uploaded, piece), staging->bytes.begin());
            context.copy_to_buffer(*staging, buffer, uploaded);
            uploaded += piece;
        }
        return gfx::assets::UploadResult{.status = gfx::assets::UploadStatus::DONE, .gpu_bytes = size};
    }

    void release_gpu(gfx::assets::GpuSink& sink) noexcept
    {
        if (buffer)
        {
            sink.destroy(buffer);
            buffer = {};
        }
    }

    [[nodiscard]] auto memory_bytes() const noexcept -> std::uint64_t
    {
        return sizeof(TestMesh);
    }
};

/// @brief The GUID numbered @p number (and @p series, to keep sets apart).
[[nodiscard]] constexpr auto
guid(std::uint64_t number,
     std::uint64_t series = 0) noexcept -> gfx::assets::AssetGuid
{
    return gfx::assets::AssetGuid{series, number + 1};
}

/// @brief The 8 little-endian bytes of @p value.
[[nodiscard]] constexpr auto
number_bytes(std::uint64_t value) noexcept -> std::array<std::byte, 8>
{
    std::array<std::byte, 8> bytes{};
    for (std::size_t index = 0; index < bytes.size(); ++index)
    {
        bytes[index] = static_cast<std::byte>((value >> (8U * index)) & 0xFFU);
    }
    return bytes;
}

/// @brief Adds numbers 0 .. @p count − 1 (series @p series) to @p source, each holding @p base + its number.
void
add_numbers(gfx::assets::MemoryAssetSource& source,
            std::uint64_t count,
            std::uint64_t base = 1000,
            std::uint64_t series = 0)
{
    for (std::uint64_t number = 0; number < count; ++number)
    {
        const std::array<std::byte, 8> bytes = number_bytes(base + number);
        source.add<TestNumber>({.guid = guid(number, series)}, bytes);
    }
}

/// @brief Adds mesh @p number (series @p series) to @p source: @p size bytes, byte i = (number + i) mod 233 (never 0xEE; first byte
///        @p first when given), depending on @p dependencies.
void
add_mesh(gfx::assets::MemoryAssetSource& source,
         std::uint64_t number,
         std::uint32_t size,
         std::span<const gfx::assets::AssetDependency> dependencies = {},
         std::uint64_t series = 0,
         std::optional<std::byte> first = std::nullopt)
{
    std::vector<std::byte> bytes(size);
    for (std::uint32_t index = 0; index < size; ++index)
    {
        bytes[index] = static_cast<std::byte>((number + index) % 233U);
    }
    if (first && size > 0)
    {
        bytes[0] = *first;
    }
    source.add<TestMesh>({.guid = guid(number, series)}, bytes, 0, dependencies);
}

/// @brief Whether @p mesh holds what add_mesh() put in mesh @p number.
[[nodiscard]] inline auto
mesh_matches(const TestMesh& mesh,
             std::uint64_t number,
             std::uint32_t size) -> bool
{
    if (mesh.size != size)
    {
        return false;
    }
    for (std::uint32_t index = 0; index < size; ++index)
    {
        if (mesh.bytes[index] != static_cast<std::byte>((number + index) % 233U))
        {
            return false;
        }
    }
    return true;
}

/// @brief A directory of its own for a test (made empty, removed with everything in it at the end).
class ScratchDirectory
{
public:
    /// @param name A name unique among the tests running at once (the test's).
    explicit ScratchDirectory(std::string_view name)
        : m_path{std::filesystem::current_path() / std::format("scratch_{}", name)}
    {
        std::error_code error;
        std::filesystem::remove_all(m_path, error);
        std::filesystem::create_directories(m_path);
    }

    ScratchDirectory(const ScratchDirectory&) = delete;
    auto operator=(const ScratchDirectory&) -> ScratchDirectory& = delete;

    ~ScratchDirectory()
    {
        std::error_code error;
        std::filesystem::remove_all(m_path, error);
    }

    /// @brief The directory.
    [[nodiscard]] auto path() const -> const std::filesystem::path&
    {
        return m_path;
    }

    /// @brief @p name in the directory, as UTF-8.
    [[nodiscard]] auto file(std::string_view name) const -> std::string
    {
        const std::u8string text = (m_path / name).generic_u8string();
        return std::string{text.begin(), text.end()};
    }

private:
    std::filesystem::path m_path;
};

/// @brief Writes @p bytes to @p path (UTF-8).
inline void
write_file(const std::string& path,
           std::span<const std::byte> bytes)
{
    std::ofstream file{std::filesystem::path{std::u8string{path.begin(), path.end()}}, std::ios::binary | std::ios::trunc};
    file.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
}

/// @brief @p size bytes of a pattern that depends on @p seed and the position (incompressible).
inline auto
noise(std::size_t size,
      std::uint64_t seed) -> std::vector<std::byte>
{
    std::vector<std::byte> bytes(size);
    std::mt19937_64 random{seed};
    for (std::byte& byte : bytes)
    {
        byte = static_cast<std::byte>(random() & 0xFFU);
    }
    return bytes;
}

/// @brief @p size bytes of text-like data (compressible).
inline auto
prose(std::size_t size,
      std::uint64_t seed) -> std::vector<std::byte>
{
    static constexpr std::string_view WORDS[] = {"asset ", "pack ", "chunk ", "stream ", "texture ", "mesh ", "world ", "cell "};
    std::vector<std::byte> bytes;
    bytes.reserve(size);
    std::mt19937_64 random{seed};
    while (bytes.size() < size)
    {
        for (const char character : WORDS[random() % std::size(WORDS)])
        {
            if (bytes.size() < size)
            {
                bytes.push_back(static_cast<std::byte>(character));
            }
        }
    }
    return bytes;
}

/// @brief Recomputes a pack's metadata and header checksums after a test changed its metadata (so the structure checks,
///        not the checksums, judge the change). Offsets per docs/asset-formats.md.
inline void
reseal_pack(std::span<std::byte> pack)
{
    if (pack.size() < 64)
    {
        return;
    }
    const std::uint64_t metadata_offset = gfx::load_little_endian<std::uint64_t>(pack, 24);
    const std::uint64_t metadata_size = gfx::load_little_endian<std::uint64_t>(pack, 32);
    if (metadata_offset > pack.size() || metadata_size > pack.size() - metadata_offset)
    {
        return;
    }
    gfx::store_little_endian<std::uint64_t>(pack, 48, gfx::assets::xxh3_64(pack.subspan(metadata_offset, metadata_size)));
    gfx::store_little_endian<std::uint64_t>(pack, 56, gfx::assets::xxh3_64(pack.first(56)));
}

/// @brief Pumps @p manager until @p done() or @p frames frames; returns the frames pumped.
template<class Done>
auto
pump_until(gfx::assets::AssetManager& manager,
           std::uint64_t& frame,
           Done&& done,
           std::uint32_t frames = 1000) -> std::uint32_t
{
    std::uint32_t pumped = 0;
    while (!done() && pumped < frames)
    {
        manager.pump(++frame);
        ++pumped;
        if (!done())
        {
            std::this_thread::yield();
        }
    }
    return pumped;
}

/// @brief Pumps @p manager until @p done() or @p limit of wall time passed; returns the frames pumped. For waits on real IO
///        and jobs (asynchronous sources, thread pools): a count of pumps runs out sooner when the machine is loaded.
template<class Done>
auto
pump_until_time(gfx::assets::AssetManager& manager,
                std::uint64_t& frame,
                Done&& done,
                std::chrono::milliseconds limit = std::chrono::seconds{60}) -> std::uint32_t
{
    const auto end = std::chrono::steady_clock::now() + limit;
    std::uint32_t pumped = 0;
    while (!done() && std::chrono::steady_clock::now() < end)
    {
        manager.pump(++frame);
        ++pumped;
        if (!done())
        {
            std::this_thread::yield();
        }
    }
    return pumped;
}

/// @brief The bytes of @p text.
inline auto
text_bytes(std::string_view text) -> std::vector<std::byte>
{
    const auto* first = reinterpret_cast<const std::byte*>(text.data());
    return {first, first + text.size()};
}

/// CRC-32 (PNG chunks).
inline auto
crc32(std::span<const std::byte> bytes) -> std::uint32_t
{
    std::uint32_t crc = 0xFFFFFFFFU;
    for (const std::byte byte : bytes)
    {
        crc ^= std::to_integer<std::uint32_t>(byte);
        for (int bit = 0; bit < 8; ++bit)
        {
            crc = (crc >> 1U) ^ (0xEDB88320U & (0U - (crc & 1U)));
        }
    }
    return ~crc;
}

inline void
put_big_endian(std::vector<std::byte>& out,
               std::uint32_t value)
{
    for (int shift = 24; shift >= 0; shift -= 8)
    {
        out.push_back(static_cast<std::byte>((value >> static_cast<unsigned>(shift)) & 0xFFU));
    }
}

/// A PNG of @p width × @p height with @p channels (1 gray, 2 gray+alpha, 3 RGB, 4 RGBA) of @p bit_depth (8 or 16), from
/// @p samples (big-endian for 16 bits, rows top first): zlib with stored (uncompressed) deflate blocks.
inline auto
write_png(std::uint32_t width,
          std::uint32_t height,
          std::uint32_t channels,
          std::uint32_t bit_depth,
          std::span<const std::byte> samples) -> std::vector<std::byte>
{
    const std::uint32_t row_bytes = width * channels * bit_depth / 8;
    std::vector<std::byte> raw;
    for (std::uint32_t row = 0; row < height; ++row)
    {
        raw.push_back(std::byte{0});
        raw.insert(raw.end(), samples.begin() + static_cast<std::ptrdiff_t>(row * row_bytes), samples.begin() + static_cast<std::ptrdiff_t>((row + 1) * row_bytes));
    }
    std::vector<std::byte> zlib{std::byte{0x78}, std::byte{0x01}};
    for (std::size_t first = 0; first < raw.size() || first == 0; first += 65535)
    {
        const std::size_t length = std::min<std::size_t>(65535, raw.size() - first);
        const bool last = first + length >= raw.size();
        zlib.push_back(std::byte{static_cast<unsigned char>(last ? 1 : 0)});
        zlib.push_back(static_cast<std::byte>(length & 0xFFU));
        zlib.push_back(static_cast<std::byte>(length >> 8U));
        zlib.push_back(static_cast<std::byte>(~length & 0xFFU));
        zlib.push_back(static_cast<std::byte>((~length >> 8U) & 0xFFU));
        zlib.insert(zlib.end(), raw.begin() + static_cast<std::ptrdiff_t>(first), raw.begin() + static_cast<std::ptrdiff_t>(first + length));
        if (last)
        {
            break;
        }
    }
    std::uint32_t a = 1;
    std::uint32_t b = 0;
    for (const std::byte byte : raw)
    {
        a = (a + std::to_integer<std::uint32_t>(byte)) % 65521U;
        b = (b + a) % 65521U;
    }
    put_big_endian(zlib, (b << 16U) | a);

    std::vector<std::byte> png = text_bytes("\x89PNG\r\n\x1A\n");
    const auto chunk = [&](std::string_view type, std::span<const std::byte> data)
    {
        put_big_endian(png, static_cast<std::uint32_t>(data.size()));
        std::vector<std::byte> checked = text_bytes(type);
        checked.insert(checked.end(), data.begin(), data.end());
        png.insert(png.end(), checked.begin(), checked.end());
        put_big_endian(png, crc32(checked));
    };
    std::vector<std::byte> header;
    put_big_endian(header, width);
    put_big_endian(header, height);
    constexpr std::array<std::uint8_t, 5> COLOR_TYPES{0, 0, 4, 2, 6};
    header.push_back(static_cast<std::byte>(bit_depth));
    header.push_back(static_cast<std::byte>(COLOR_TYPES[channels]));
    header.push_back(std::byte{0});
    header.push_back(std::byte{0});
    header.push_back(std::byte{0});
    chunk("IHDR", header);
    chunk("IDAT", zlib);
    chunk("IEND", {});
    return png;
}

/// @brief A virtual texture made without the cooker (the provider's tests): its head, its tile data and their GUIDs.
struct TestVirtualTexture
{
    std::vector<std::byte> head{};       ///< The head (VirtualTextureView::parse() reads it).
    std::vector<std::byte> data{};       ///< The tile data.
    gfx::assets::AssetGuid guid{};       ///< The head's GUID.
    gfx::assets::AssetGuid data_guid{};  ///< The tile data's GUID.
};

/// @brief Byte @p at of layer @p layer of tile @p tile of test virtual texture @p seed: runs of 64 equal bytes (zstd shrinks
///        them), different for each tile and layer.
[[nodiscard]] constexpr auto
virtual_tile_byte(std::uint32_t seed,
                  std::uint32_t tile,
                  std::uint32_t layer,
                  std::uint32_t at) noexcept -> std::byte
{
    std::uint32_t hash = (seed * 0x9E3779B1U) ^ ((tile + 1U) * 0x85EBCA77U) ^ ((layer + 7U) * 0xC2B2AE3DU) ^ ((at / 64U) * 0x27D4EB2FU);
    hash ^= hash >> 15U;
    hash *= 0x2C1B3C6DU;
    hash ^= hash >> 13U;
    return static_cast<std::byte>(hash >> 24U);
}

/// @brief A @p width × @p height virtual texture in tiles of @p tile_size with layers of @p formats, every tile's bytes given by
///        virtual_tile_byte(@p seed, ...), each compressed with @p compression where that shrinks it.
inline auto
make_test_virtual_texture(std::uint32_t seed,
                          std::uint32_t width,
                          std::uint32_t height,
                          std::uint32_t tile_size,
                          const std::vector<gfx::assets::TextureFormat>& formats,
                          gfx::assets::CompressionKind compression = gfx::assets::CompressionKind::ZSTD) -> TestVirtualTexture
{
    using namespace gfx::assets;
    TestVirtualTexture texture{.guid = guid(2 * seed, 0x7E), .data_guid = guid(2 * seed + 1, 0x7E)};
    const std::vector<VirtualTextureLevel> levels = *virtual_texture_levels(width, height, tile_size);
    const std::uint32_t tiles = levels.back().first_tile + levels.back().tiles_x * levels.back().tiles_y;
    const std::uint32_t stored_size = tile_size + 2 * VIRTUAL_TEXTURE_BORDER;
    VirtualTextureHeadDescription description{.width = width,
                                              .height = height,
                                              .tile_size = tile_size,
                                              .compression = compression,
                                              .layers = formats,
                                              .data = AssetKey{.guid = texture.data_guid}};
    std::vector<std::byte> raw;
    std::vector<std::byte> packed;
    for (std::uint32_t tile = 0; tile < tiles; ++tile)
    {
        for (std::uint32_t layer = 0; layer < formats.size(); ++layer)
        {
            raw.resize(static_cast<std::size_t>(texture_level_bytes(formats[layer], stored_size, stored_size)));
            for (std::uint32_t at = 0; at < raw.size(); ++at)
            {
                raw[at] = virtual_tile_byte(seed, tile, layer, at);
            }
            std::size_t packed_size = 0;
            if (compression != CompressionKind::NONE)
            {
                packed.resize(compress_bound(compression, raw.size()));
                packed_size = compress(compression, 3, raw, packed);
            }
            const std::span<const std::byte> stored = packed_size != 0 && packed_size < raw.size() ? std::span<const std::byte>{packed}.first(packed_size)
                                                                                                    : std::span<const std::byte>{raw};
            description.tiles.push_back(VirtualTextureTile{.offset = texture.data.size(),
                                                           .stored = static_cast<std::uint32_t>(stored.size()),
                                                           .checksum = static_cast<std::uint32_t>(xxh3_64(stored))});
            texture.data.insert(texture.data.end(), stored.begin(), stored.end());
        }
    }
    description.data_bytes = texture.data.size();
    texture.head = *write_virtual_texture_head(description);
    return texture;
}

/// @brief Writes @p textures into a pack at @p path: heads with zstd, tile data with @p data_compression (NONE: as the cooker
///        writes it, read by ranges); @p without_data: the heads alone.
inline void
write_virtual_texture_pack(const std::filesystem::path& path,
                           std::span<const TestVirtualTexture> textures,
                           gfx::assets::CompressionKind data_compression = gfx::assets::CompressionKind::NONE,
                           bool without_data = false)
{
    using namespace gfx::assets;
    PackWriter writer{path};
    for (const TestVirtualTexture& texture : textures)
    {
        writer.add(PackEntryDescription{.guid = texture.guid,
                                        .type = AssetTypeId::from_name(VIRTUAL_TEXTURE_ASSET_TYPE_NAME),
                                        .version = VIRTUAL_TEXTURE_FORMAT_VERSION,
                                        .compression = CompressionKind::ZSTD,
                                        .bytes = texture.head});
        if (!without_data)
        {
            writer.add(PackEntryDescription{.guid = texture.data_guid,
                                            .type = AssetTypeId::from_name(VIRTUAL_TEXTURE_TILES_TYPE_NAME),
                                            .version = VIRTUAL_TEXTURE_FORMAT_VERSION,
                                            .compression = data_compression,
                                            .bytes = texture.data});
        }
    }
    static_cast<void>(writer.finish());
}

} // namespace gfx::tests

// The test types' handles instantiated once (CLAUDE.md §6, defect 13).
template class gfx::Handle<gfx::assets::AssetTag<gfx::tests::TestNumber>>;
template class gfx::Handle<gfx::assets::AssetTag<gfx::tests::TestBlob>>;
template class gfx::Handle<gfx::assets::AssetTag<gfx::tests::TestMesh>>;
