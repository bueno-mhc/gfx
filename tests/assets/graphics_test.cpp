// GraphicsGpuSink (AM3) on every GPU of the machine, copies on a transfer queue and on the graphics queue, with the Vulkan
// validation layers: meshes and textures (every mip level and layer) uploaded through the asset manager and read back
// exactly; staging reused only once its copies completed (uploads spread over frames when it runs out); objects of evicted
// assets destroyed once the GPU is done; and the whole path — a pack on disk read asynchronously, decoded on workers,
// uploaded — ending in GPU memory. AM4.2: TextureAsset (KTX2) in every shape — BC7 blocks with their mip chain, a cube, a
// volume, an array of half floats — uploaded band by band and read back byte for byte. AM5.1: MeshAsset's vertex and index
// buffers uploaded in parts and read back byte for byte.
#include "vulkan_test.hpp"

import std;
import gfx;
import gfx.core.binary;
import gfx.assets.graphics;
import gfx.tests.assets_support;

namespace
{

using namespace gfx;
using namespace gfx::assets;
using gfx::tests::guid;
using gfx::tests::TestMesh;

/// A texture asset: cooked as five 32-bit words (width, height, layers, mip levels, seed); its texels a function of the
/// seed, level, layer and position; uploaded level after level, layer after layer, in bands of rows no larger than the
/// sink's staging (DEFERRED when the frame's staging runs out).
struct TestTexture
{
    static constexpr std::string_view ASSET_TYPE_NAME = "TestTexture";

    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint32_t layers = 1;
    std::uint32_t mip_levels = 1;
    std::uint32_t seed = 0;
    std::uint32_t uploaded = 0;
    std::uint32_t row = 0;
    GpuTextureHandle texture{};

    /// The texel at (@p x, @p y) of @p level and @p layer of the texture of @p seed, as a little-endian RGBA8 word.
    [[nodiscard]] static constexpr auto texel(std::uint32_t seed,
                                              std::uint32_t level,
                                              std::uint32_t layer,
                                              std::uint32_t x,
                                              std::uint32_t y) noexcept -> std::uint32_t
    {
        std::uint32_t value = seed * 0x9E3779B1U ^ (level << 24U) ^ (layer << 16U) ^ (x * 0x85EBCA6BU) ^ (y * 0xC2B2AE35U);
        value ^= value >> 15U;
        value *= 0x2C1B3C6DU;
        return value ^ (value >> 12U);
    }

    static auto decode(const DecodeInput& input) -> std::expected<TestTexture, AssetError>
    {
        if (input.bytes.size() != 20)
        {
            return std::unexpected(AssetError{.code = AssetErrorCode::CORRUPT, .message = "a test texture is 20 bytes"});
        }
        TestTexture texture{};
        texture.width = load_little_endian<std::uint32_t>(input.bytes, 0);
        texture.height = load_little_endian<std::uint32_t>(input.bytes, 4);
        texture.layers = load_little_endian<std::uint32_t>(input.bytes, 8);
        texture.mip_levels = load_little_endian<std::uint32_t>(input.bytes, 12);
        texture.seed = load_little_endian<std::uint32_t>(input.bytes, 16);
        return texture;
    }

    static auto placeholder() -> TestTexture
    {
        return TestTexture{};
    }

    auto upload(GpuUploadContext& context) noexcept -> UploadResult
    {
        if (!texture)
        {
            const auto created = context.create_texture({.width = width,
                                                         .height = height,
                                                         .layers = layers,
                                                         .mip_levels = mip_levels,
                                                         .format = TextureFormat::R8G8B8A8_UNORM,
                                                         .name = "TestTexture"});
            if (!created)
            {
                return UploadResult{.status = UploadStatus::FAILURE, .error = created.error()};
            }
            texture = *created;
        }
        while (uploaded < mip_levels * layers)
        {
            const std::uint32_t level = uploaded / layers;
            const std::uint32_t layer = uploaded % layers;
            const std::uint32_t level_width = std::max(1U, width >> level);
            const std::uint32_t level_height = std::max(1U, height >> level);
            const auto band = static_cast<std::uint32_t>(std::min<std::uint64_t>(level_height - row, context.largest_staging() / (std::uint64_t{level_width} * 4)));
            const std::optional<StagingAllocation> staging = band == 0 ? std::nullopt : context.allocate_staging(std::uint64_t{level_width} * band * 4, 16);
            if (!staging)
            {
                return UploadResult{.status = band == 0 ? UploadStatus::FAILURE : UploadStatus::DEFERRED, .gpu_bytes = bytes()};
            }
            for (std::uint32_t y = 0; y < band; ++y)
            {
                for (std::uint32_t x = 0; x < level_width; ++x)
                {
                    store_little_endian<std::uint32_t>(staging->bytes, (std::size_t{y} * level_width + x) * 4, texel(seed, level, layer, x, row + y));
                }
            }
            context.copy_to_texture(*staging, texture, {.mip_level = level, .layer = layer, .y = row, .width = level_width, .height = band});
            row += band;
            if (row == level_height)
            {
                row = 0;
                ++uploaded;
            }
        }
        return UploadResult{.status = UploadStatus::DONE, .gpu_bytes = bytes()};
    }

    void release_gpu(GpuSink& sink) noexcept
    {
        if (texture)
        {
            sink.destroy(texture);
            texture = {};
        }
    }

    [[nodiscard]] auto bytes() const noexcept -> std::uint64_t
    {
        std::uint64_t total = 0;
        for (std::uint32_t level = 0; level < mip_levels; ++level)
        {
            total += std::uint64_t{std::max(1U, width >> level)} * std::max(1U, height >> level) * 4 * layers;
        }
        return total;
    }
};

/// The cooked bytes of a test texture.
auto
texture_bytes(std::uint32_t width,
              std::uint32_t height,
              std::uint32_t layers,
              std::uint32_t mip_levels,
              std::uint32_t seed) -> std::array<std::byte, 20>
{
    std::array<std::byte, 20> bytes{};
    store_little_endian<std::uint32_t>(bytes, 0, width);
    store_little_endian<std::uint32_t>(bytes, 4, height);
    store_little_endian<std::uint32_t>(bytes, 8, layers);
    store_little_endian<std::uint32_t>(bytes, 12, mip_levels);
    store_little_endian<std::uint32_t>(bytes, 16, seed);
    return bytes;
}

/// A device on one GPU and a GraphicsGpuSink copying on its transfer or graphics queue.
class AssetGraphicsTest : public tests::VulkanDeviceTest,
                          public testing::WithParamInterface<std::tuple<std::size_t, QueueType>>
{
protected:
    [[nodiscard]] auto physical_device() -> PhysicalDevice& override
    {
        return m_instance->physical_device(std::get<0>(GetParam()));
    }

    void release_device_objects() override
    {
        m_manager.reset();
        m_sink.reset();
    }

    /// The sink (staging @p staging_bytes a frame, two frames) and a manager over @p source on @p jobs.
    void make(AssetSource& source,
              std::uint64_t staging_bytes,
              JobScheduler* jobs = nullptr,
              AssetManagerConfiguration configuration = {})
    {
        m_sink = std::make_unique<GraphicsGpuSink>(GraphicsGpuSinkDescription{.device = m_device.get(),
                                                                              .queue_type = std::get<1>(GetParam()),
                                                                              .staging_bytes_per_frame = staging_bytes,
                                                                              .frames_in_flight = 2,
                                                                              .maximum_objects = 1024});
        m_manager = std::make_unique<AssetManager>(AssetManagerDescription{.configuration = configuration, .source = &source, .jobs = jobs, .gpu = m_sink.get()});
        m_manager->register_type<TestMesh>();
        m_manager->register_type<TestTexture>();
        m_manager->register_type<TextureAsset>();
    }

    /// Pumps until @p done() (each frame yields to the GPU); false when @p frames passed first.
    template<class Done>
    auto pump_until(Done&& done,
                    std::uint32_t frames = 20000) -> bool
    {
        for (std::uint32_t pumped = 0; pumped < frames && !done(); ++pumped)
        {
            m_manager->pump(++m_frame);
            std::this_thread::yield();
        }
        return done();
    }

    /// @p size bytes of @p buffer, read on the graphics queue after waiting for the sink's uploads (or @p wait).
    auto read_bytes(const Buffer& buffer,
                    std::uint64_t size,
                    std::optional<TimelineSemaphoreWait> wait = {}) -> std::vector<std::byte>
    {
        std::unique_ptr<Buffer> readback =
            m_device->create_buffer({.size = size, .usage = BufferUsage::TRANSFER_DESTINATION, .location = MemoryLocation::HOST_READBACK, .bindless = false});
        submit_after_uploads([&](GraphicsRecorder& recorder)
        {
            const std::array regions{BufferCopyRegion{.size = size}};
            recorder.copy_buffer(buffer.handle(), readback->handle(), regions);
            const std::array after{buffer_barrier(readback->handle(), ResourceState::TRANSFER_DESTINATION, ResourceState::HOST_READ)};
            recorder.barrier({.buffer_barriers = after});
        }, wait);
        readback->invalidate_mapped_range();
        const std::span<std::byte> bytes = readback->mapped_memory();
        return {bytes.begin(), bytes.begin() + static_cast<std::ptrdiff_t>(size)};
    }

    /// The texels of @p level and @p layer of @p image (RGBA8, left in SHADER_SAMPLED_READ), after the sink's uploads.
    auto read_texels(const Image& image,
                     std::uint32_t level,
                     std::uint32_t layer) -> std::vector<std::uint32_t>
    {
        const std::uint32_t width = std::max(1U, image.extent().width >> level);
        const std::uint32_t height = std::max(1U, image.extent().height >> level);
        const std::uint64_t size = std::uint64_t{width} * height * 4;
        std::unique_ptr<Buffer> readback =
            m_device->create_buffer({.size = size, .usage = BufferUsage::TRANSFER_DESTINATION, .location = MemoryLocation::HOST_READBACK, .bindless = false});
        const ImageSubresourceRange range{.base_mip_level = level, .mip_level_count = 1, .base_array_layer = layer, .array_layer_count = 1};
        submit_after_uploads([&](GraphicsRecorder& recorder)
        {
            const std::array before{image_barrier(image.handle(), ResourceState::SHADER_SAMPLED_READ, ResourceState::TRANSFER_SOURCE, range)};
            recorder.barrier({.image_barriers = before});
            const std::array regions{BufferImageCopyRegion{.image_subresource = {.mip_level = level, .base_array_layer = layer},
                                                           .image_extent = Extent{.width = width, .height = height}}};
            recorder.copy_image_to_buffer(image.handle(), ImageLayout::TRANSFER_SOURCE, readback->handle(), regions);
            const std::array after{image_barrier(image.handle(), ResourceState::TRANSFER_SOURCE, ResourceState::SHADER_SAMPLED_READ, range)};
            const std::array readable{buffer_barrier(readback->handle(), ResourceState::TRANSFER_DESTINATION, ResourceState::HOST_READ)};
            recorder.barrier({.buffer_barriers = readable, .image_barriers = after});
        });
        readback->invalidate_mapped_range();
        const std::span<std::uint32_t> words = readback->mapped_elements<std::uint32_t>();
        return {words.begin(), words.begin() + static_cast<std::ptrdiff_t>(std::uint64_t{width} * height)};
    }

    /// The bytes of @p level and array layer @p layer of @p image in @p format (every depth slice; blocks tightly packed),
    /// left in SHADER_SAMPLED_READ, after the sink's uploads.
    auto read_image_bytes(const Image& image,
                          TextureFormat format,
                          std::uint32_t level,
                          std::uint32_t layer) -> std::vector<std::byte>
    {
        const std::uint32_t width = std::max(1U, image.extent().width >> level);
        const std::uint32_t height = std::max(1U, image.extent().height >> level);
        const std::uint32_t depth = std::max(1U, image.extent().depth >> level);
        const std::uint64_t size = texture_level_bytes(format, width, height, depth);
        std::unique_ptr<Buffer> readback =
            m_device->create_buffer({.size = size, .usage = BufferUsage::TRANSFER_DESTINATION, .location = MemoryLocation::HOST_READBACK, .bindless = false});
        const ImageSubresourceRange range{.base_mip_level = level, .mip_level_count = 1, .base_array_layer = layer, .array_layer_count = 1};
        submit_after_uploads([&](GraphicsRecorder& recorder)
        {
            const std::array before{image_barrier(image.handle(), ResourceState::SHADER_SAMPLED_READ, ResourceState::TRANSFER_SOURCE, range)};
            recorder.barrier({.image_barriers = before});
            const std::array regions{BufferImageCopyRegion{.image_subresource = {.mip_level = level, .base_array_layer = layer},
                                                           .image_extent = Extent{.width = width, .height = height, .depth = depth}}};
            recorder.copy_image_to_buffer(image.handle(), ImageLayout::TRANSFER_SOURCE, readback->handle(), regions);
            const std::array after{image_barrier(image.handle(), ResourceState::TRANSFER_SOURCE, ResourceState::SHADER_SAMPLED_READ, range)};
            const std::array readable{buffer_barrier(readback->handle(), ResourceState::TRANSFER_DESTINATION, ResourceState::HOST_READ)};
            recorder.barrier({.buffer_barriers = readable, .image_barriers = after});
        });
        readback->invalidate_mapped_range();
        const std::span<std::byte> bytes = readback->mapped_memory();
        return {bytes.begin(), bytes.begin() + static_cast<std::ptrdiff_t>(size)};
    }

    /// Records @p recording on the graphics queue, submits it waiting for the sink's uploads (or @p wait), waits for it.
    template<class Recording>
    void submit_after_uploads(Recording&& recording,
                              std::optional<TimelineSemaphoreWait> wait = {})
    {
        std::unique_ptr<CommandPool> pool = m_device->create_command_pool({.queue_type = QueueType::GRAPHICS, .debug_name = "readback pool"});
        std::unique_ptr<CommandBuffer> command_buffer = pool->allocate(CommandBufferLevel::PRIMARY, "readback");
        {
            GraphicsRecorder recorder{*command_buffer};
            recording(recorder);
        }
        std::unique_ptr<Fence> fence = m_device->create_fence({.debug_name = "readback fence"});
        const std::array command_buffers{command_buffer->handle()};
        const std::array waits{wait.value_or(m_sink->uploads_wait())};
        const std::array batches{SubmitDescription{.command_buffers = command_buffers, .timeline_waits = waits}};
        m_device->queue(QueueType::GRAPHICS).submit(batches, fence->handle());
        ASSERT_EQ(fence->wait(tests::GPU_WORK_TIMEOUT), WaitStatus::SIGNALED);
    }

    std::unique_ptr<GraphicsGpuSink> m_sink;
    std::unique_ptr<AssetManager> m_manager;
    std::uint64_t m_frame = 0;
};

TEST_P(AssetGraphicsTest, MeshesAreUploadedAndReadBackExactly)
{
    // Twenty meshes of 1 000 to 4 000 bytes through 8 KiB of staging a frame: uploaded in parts over frames, each buffer
    // holding its mesh's bytes.
    MemoryAssetSource source;
    for (std::uint64_t number = 0; number < 20; ++number)
    {
        gfx::tests::add_mesh(source, number, static_cast<std::uint32_t>(1000 + number * 150));
    }
    make(source, 8 * 1024);
    std::vector<AssetReference<TestMesh>> meshes;
    for (std::uint64_t number = 0; number < 20; ++number)
    {
        meshes.push_back(m_manager->request<TestMesh>(guid(number)));
    }
    ASSERT_TRUE(pump_until([&] { return m_manager->statistics().ready == 20; }));
    for (std::uint64_t number = 0; number < 20; ++number)
    {
        const TestMesh& mesh = m_manager->get(meshes[number]);
        const Buffer* buffer = m_sink->buffer(mesh.buffer);
        ASSERT_NE(buffer, nullptr);
        const std::vector<std::byte> bytes = read_bytes(*buffer, mesh.size);
        ASSERT_TRUE(std::ranges::equal(bytes, std::span{mesh.bytes}.first(mesh.size))) << number;
    }
    const GpuSinkStatistics statistics = m_sink->statistics();
    EXPECT_EQ(statistics.buffers_created, 20U);
    EXPECT_EQ(statistics.live_buffers, 20U);
    EXPECT_GT(statistics.staging_refusals, 0U) << "8 KiB a frame: some uploads waited";
    EXPECT_GT(m_manager->statistics().upload_deferrals, 0U);
    EXPECT_EQ(statistics.misuses, 0U);
    EXPECT_EQ(m_manager->statistics().gpu_bytes, statistics.live_bytes);
}

TEST_P(AssetGraphicsTest, TexturesAreUploadedWithEveryMipLevelAndLayer)
{
    // A 64 × 32 texture with seven levels and three layers, and a 256 × 256 one with one level (256 KiB: uploaded in bands of
    // rows through 128 KiB of staging a frame): every level and layer read back texel for texel.
    MemoryAssetSource source;
    const std::array small = texture_bytes(64, 32, 3, 7, 11);
    const std::array large = texture_bytes(256, 256, 1, 1, 12);
    source.add<TestTexture>({.guid = guid(1)}, small);
    source.add<TestTexture>({.guid = guid(2)}, large);
    make(source, 128 * 1024);
    AssetReference<TestTexture> first = m_manager->request<TestTexture>(guid(1));
    AssetReference<TestTexture> second = m_manager->request<TestTexture>(guid(2));
    ASSERT_TRUE(pump_until([&] { return m_manager->statistics().ready == 2; }));
    for (const AssetReference<TestTexture>* reference : {&first, &second})
    {
        const TestTexture& texture = m_manager->get(*reference);
        const Image* image = m_sink->image(texture.texture);
        ASSERT_NE(image, nullptr);
        ASSERT_NE(m_sink->view(texture.texture), nullptr);
        EXPECT_TRUE(m_sink->view(texture.texture)->sampled_index().is_valid());
        EXPECT_EQ(image->mip_level_count(), texture.mip_levels);
        EXPECT_EQ(image->array_layer_count(), texture.layers);
        for (std::uint32_t level = 0; level < texture.mip_levels; ++level)
        {
            for (std::uint32_t layer = 0; layer < texture.layers; ++layer)
            {
                const std::vector<std::uint32_t> texels = read_texels(*image, level, layer);
                const std::uint32_t width = std::max(1U, texture.width >> level);
                for (std::size_t index = 0; index < texels.size(); ++index)
                {
                    ASSERT_EQ(texels[index], TestTexture::texel(texture.seed, level, layer, static_cast<std::uint32_t>(index % width),
                                                                static_cast<std::uint32_t>(index / width)))
                        << "level " << level << " layer " << layer << " texel " << index;
                }
            }
        }
    }
    EXPECT_EQ(m_sink->statistics().textures_created, 2U);
    EXPECT_EQ(m_sink->statistics().misuses, 0U);
}

TEST_P(AssetGraphicsTest, KtxTexturesAreUploadedByteForByte)
{
    // Cooked KTX2 textures of every shape through 4 KiB of staging a frame (bands of block rows over many frames): every
    // level, layer, face and slice read back as the file held it.
    const auto texture = [](TextureFormat format,
                            std::uint32_t width,
                            std::uint32_t height,
                            std::uint32_t depth,
                            std::uint32_t layers,
                            std::uint32_t faces,
                            std::uint32_t levels,
                            std::uint32_t seed)
    {
        TextureAsset asset{};
        asset.format = format;
        asset.width = width;
        asset.height = height;
        asset.depth = depth;
        asset.layers = layers;
        asset.faces = faces;
        asset.mip_levels = levels;
        asset.texels.resize(static_cast<std::size_t>(asset.total_bytes()));
        std::uint32_t value = seed;
        for (std::byte& byte : asset.texels)
        {
            value = value * 1664525U + 1013904223U;
            byte = static_cast<std::byte>(value >> 24U);
        }
        return asset;
    };
    const std::array textures{
        texture(TextureFormat::BC7_SRGB_BLOCK, 64, 48, 1, 1, 1, 7, 1),
        texture(TextureFormat::R8G8B8A8_UNORM, 16, 16, 1, 1, 6, 5, 2),
        texture(TextureFormat::R8_UNORM, 8, 8, 8, 1, 1, 4, 3),
        texture(TextureFormat::R16G16B16A16_SFLOAT, 20, 12, 1, 3, 1, 3, 4),
        texture(TextureFormat::BC1_RGBA_UNORM_BLOCK, 13, 9, 1, 2, 1, 4, 5),
    };
    MemoryAssetSource source;
    for (std::size_t index = 0; index < textures.size(); ++index)
    {
        const std::expected<std::vector<std::byte>, AssetError> bytes = write_texture(textures[index]);
        ASSERT_TRUE(bytes) << bytes.error().message;
        source.add<TextureAsset>({.guid = guid(static_cast<std::uint32_t>(index + 1))}, *bytes);
    }
    make(source, 4 * 1024);
    std::vector<AssetReference<TextureAsset>> references;
    for (std::size_t index = 0; index < textures.size(); ++index)
    {
        references.push_back(m_manager->request<TextureAsset>(guid(static_cast<std::uint32_t>(index + 1))));
    }
    ASSERT_TRUE(pump_until([&] { return m_manager->statistics().ready == textures.size(); }));
    for (std::size_t index = 0; index < textures.size(); ++index)
    {
        const TextureAsset& expected = textures[index];
        SCOPED_TRACE(to_string(expected.format));
        const TextureAsset& loaded = m_manager->get(references[index]);
        ASSERT_EQ(loaded.texels, expected.texels);
        const Image* image = m_sink->image(loaded.texture);
        ASSERT_NE(image, nullptr);
        EXPECT_EQ(image->mip_level_count(), expected.mip_levels);
        EXPECT_EQ(image->array_layer_count(), expected.layers * expected.faces);
        for (std::uint32_t level = 0; level < expected.mip_levels; ++level)
        {
            for (std::uint32_t layer = 0; layer < expected.layers; ++layer)
            {
                for (std::uint32_t face = 0; face < expected.faces; ++face)
                {
                    std::vector<std::byte> stored;
                    for (std::uint32_t slice = 0; slice < expected.level_depth(level); ++slice)
                    {
                        const std::span<const std::byte> part = expected.image(level, layer, face, slice);
                        stored.insert(stored.end(), part.begin(), part.end());
                    }
                    ASSERT_EQ(read_image_bytes(*image, expected.format, level, layer * expected.faces + face), stored)
                        << "level " << level << " layer " << layer << " face " << face;
                }
            }
        }
    }
    EXPECT_EQ(m_sink->statistics().textures_created, textures.size());
    EXPECT_EQ(m_sink->statistics().misuses, 0U);
}

TEST_P(AssetGraphicsTest, CookedMeshesAreUploadedByteForByte)
{
    // MeshAssets (every attribute: 48-byte vertices; 32-bit and 16-bit indices) through 4 KiB of staging a frame: the vertex
    // and index buffers read back as the cooked mesh held them.
    const auto mesh = [](std::uint32_t vertices,
                         std::uint32_t index_bytes,
                         std::uint32_t seed)
    {
        MeshAsset asset{};
        asset.attributes = MeshAttribute::POSITION | MeshAttribute::NORMAL | MeshAttribute::TANGENT | MeshAttribute::UV0 | MeshAttribute::UV1
                           | MeshAttribute::COLOR | MeshAttribute::SKIN;
        asset.vertex_count = vertices;
        asset.index_bytes = index_bytes;
        asset.vertices.resize(std::size_t{vertices} * asset.stride());
        std::uint32_t value = seed;
        for (std::byte& byte : asset.vertices)
        {
            value = value * 1664525U + 1013904223U;
            byte = static_cast<std::byte>(value >> 24U);
        }
        // Positions finite (the decoder checks the bounds against them).
        for (std::uint32_t vertex = 0; vertex < vertices; ++vertex)
        {
            for (std::size_t axis = 0; axis < 3; ++axis)
            {
                store_little_endian<float>(asset.vertices, std::size_t{vertex} * asset.stride() + axis * 4, static_cast<float>((vertex * 7 + axis * 3) % 101));
            }
        }
        asset.bounds_minimum = {0, 0, 0};
        asset.bounds_maximum = {100, 100, 100};
        const std::uint32_t triangles = vertices * 2;
        asset.indices.resize(std::size_t{triangles} * 3 * index_bytes);
        for (std::uint32_t at = 0; at < triangles * 3; ++at)
        {
            const std::uint32_t index = (at * 2654435761U + seed) % vertices;
            if (index_bytes == 2)
            {
                store_little_endian<std::uint16_t>(asset.indices, std::size_t{at} * 2, static_cast<std::uint16_t>(index));
            }
            else
            {
                store_little_endian<std::uint32_t>(asset.indices, std::size_t{at} * 4, index);
            }
        }
        asset.submeshes = {{.first_index = 0, .index_count = triangles * 3, .material = 0}};
        return asset;
    };
    const std::array meshes{mesh(1500, 4, 1), mesh(300, 2, 2)};
    MemoryAssetSource source;
    for (std::size_t index = 0; index < meshes.size(); ++index)
    {
        const std::expected<std::vector<std::byte>, AssetError> bytes = write_mesh(meshes[index]);
        ASSERT_TRUE(bytes) << bytes.error().message;
        source.add<MeshAsset>({.guid = guid(static_cast<std::uint32_t>(index + 1))}, *bytes);
    }
    make(source, 4 * 1024);
    m_manager->register_type<MeshAsset>();
    std::vector<AssetReference<MeshAsset>> references;
    for (std::size_t index = 0; index < meshes.size(); ++index)
    {
        references.push_back(m_manager->request<MeshAsset>(guid(static_cast<std::uint32_t>(index + 1))));
    }
    ASSERT_TRUE(pump_until([&] { return m_manager->statistics().ready == meshes.size(); }));
    for (std::size_t index = 0; index < meshes.size(); ++index)
    {
        const MeshAsset& loaded = m_manager->get(references[index]);
        ASSERT_EQ(loaded.vertices, meshes[index].vertices);
        ASSERT_EQ(loaded.index_count(), meshes[index].index_count());
        // The triangles as cooked (the index codec may rotate a triangle's corners).
        const auto triangles = [](const MeshAsset& asset)
        {
            std::vector<std::array<std::uint32_t, 3>> list;
            for (std::uint32_t at = 0; at < asset.index_count(); at += 3)
            {
                std::array<std::uint32_t, 3> triangle{asset.index(at), asset.index(at + 1), asset.index(at + 2)};
                std::ranges::rotate(triangle, std::ranges::min_element(triangle));
                list.push_back(triangle);
            }
            return list;
        };
        EXPECT_EQ(triangles(loaded), triangles(meshes[index]));
        const Buffer* vertices = m_sink->buffer(loaded.vertex_buffer);
        const Buffer* indices = m_sink->buffer(loaded.index_buffer);
        ASSERT_NE(vertices, nullptr);
        ASSERT_NE(indices, nullptr);
        EXPECT_EQ(read_bytes(*vertices, loaded.vertices.size()), loaded.vertices);
        EXPECT_EQ(read_bytes(*indices, loaded.indices.size()), loaded.indices);
    }
    EXPECT_EQ(m_sink->statistics().buffers_created, 2 * meshes.size());
    EXPECT_EQ(m_sink->statistics().misuses, 0U);
}

TEST_P(AssetGraphicsTest, CopiesJustSubmittedAreReadThroughTheSubmissionsWait)
{
    // What the providers do each frame: copies recorded and submitted, then read at once by a submission of the graphics
    // queue waiting on submissions_wait() — the sink's last submission, done or not — which sees every byte of each round.
    // uploads_wait() names only what was seen completed.
    MemoryAssetSource source;
    make(source, 1U << 20U);
    constexpr std::uint64_t SIZE = 512 * 1024;
    const std::expected<GpuBufferHandle, AssetError> buffer = m_sink->create_buffer({.size = SIZE, .usage = GpuBufferUsage::STORAGE, .name = "rewritten"});
    ASSERT_TRUE(buffer);
    for (std::uint32_t round = 0; round < 6; ++round)
    {
        m_sink->begin_frame(++m_frame);
        const std::optional<StagingAllocation> staging = m_sink->allocate_staging(SIZE, 16);
        ASSERT_TRUE(staging.has_value());
        for (std::size_t index = 0; index < SIZE; ++index)
        {
            staging->bytes[index] = static_cast<std::byte>((index * 7 + round * 31) & 0xFFU);
        }
        m_sink->copy_to_buffer(*staging, *buffer, 0);
        const GpuFence fence = m_sink->submit();
        const TimelineSemaphoreWait wait = m_sink->submissions_wait(PipelineStage::TRANSFER);
        EXPECT_EQ(wait.value, fence.value);
        EXPECT_EQ(wait.value, m_sink->submitted().value);
        EXPECT_EQ(wait.stages, PipelineStage::TRANSFER);
        EXPECT_LE(m_sink->uploads_wait().value, m_sink->completed().value);
        const std::vector<std::byte> bytes = read_bytes(*m_sink->buffer(*buffer), SIZE, wait);
        std::size_t wrong = 0;
        for (std::size_t index = 0; index < SIZE; ++index)
        {
            wrong += bytes[index] != static_cast<std::byte>((index * 7 + round * 31) & 0xFFU) ? 1U : 0U;
        }
        EXPECT_EQ(wrong, 0U) << "round " << round;
    }
    m_sink->destroy(*buffer);
}

TEST_P(AssetGraphicsTest, EvictedAssetsReleaseTheirObjectsOnceTheGpuIsDone)
{
    MemoryAssetSource source;
    gfx::tests::add_mesh(source, 1, 2048);
    source.add<TestTexture>({.guid = guid(2)}, texture_bytes(32, 32, 1, 6, 3));
    make(source, 64 * 1024);
    AssetReference<TestMesh> mesh = m_manager->request<TestMesh>(guid(1));
    AssetReference<TestTexture> texture = m_manager->request<TestTexture>(guid(2));
    ASSERT_TRUE(pump_until([&] { return m_manager->statistics().ready == 2; }));
    const GpuBufferHandle buffer = m_manager->get(mesh).buffer;
    const GpuTextureHandle image = m_manager->get(texture).texture;
    ASSERT_NE(m_sink->buffer(buffer), nullptr);

    // Shader indices of buffers (geometry page tables name pools and heads by them): a storage buffer's bindless index; none
    // for a buffer shaders do not read, or one that does not exist.
    const std::expected<GpuBufferHandle, AssetError> storage = m_sink->create_buffer({.size = 256, .usage = GpuBufferUsage::STORAGE, .name = "storage"});
    const std::expected<GpuBufferHandle, AssetError> vertices = m_sink->create_buffer({.size = 256, .usage = GpuBufferUsage::VERTICES, .name = "vertices"});
    ASSERT_TRUE(storage && vertices);
    ASSERT_TRUE(m_sink->buffer(*storage)->bindless_index());
    EXPECT_EQ(m_sink->shader_index(*storage), m_sink->buffer(*storage)->bindless_index().value());
    EXPECT_FALSE(m_sink->buffer(*vertices)->bindless_index());
    EXPECT_EQ(m_sink->shader_index(*vertices), 0U);
    EXPECT_EQ(m_sink->shader_index(GpuBufferHandle{}), 0U);
    m_sink->destroy(*storage);
    m_sink->destroy(*vertices);

    mesh.reset();
    texture.reset();
    m_manager->pump(++m_frame);
    EXPECT_EQ(m_manager->evict_unreferenced(10), 2U);
    ASSERT_TRUE(pump_until([&] { return m_sink->buffer(buffer) == nullptr && m_sink->image(image) == nullptr && m_sink->buffer(*storage) == nullptr; }, 1000));
    const GpuSinkStatistics statistics = m_sink->statistics();
    EXPECT_EQ(statistics.live_buffers + statistics.live_textures, 0U);
    EXPECT_EQ(statistics.buffers_destroyed + statistics.textures_destroyed, 4U);
    EXPECT_EQ(statistics.live_bytes, 0U);
    EXPECT_EQ(m_manager->statistics().gpu_bytes, 0U);
}

TEST_P(AssetGraphicsTest, AsynchronousPacksLoadStraightToTheGpu)
{
    // The whole path: a pack on disk (meshes compressed and stored, and textures), read through a completion port by the
    // IO thread in merged reads, decoded on four workers, uploaded on the sink's queue, read back from GPU memory.
    const gfx::tests::ScratchDirectory directory{std::format("AssetGraphicsTest_{}_{}", std::get<0>(GetParam()), to_string(std::get<1>(GetParam())))};
    std::vector<std::vector<std::byte>> contents;
    {
        const std::string path = directory.file("gpu.gfxpack");
        PackWriter writer{std::filesystem::path{std::u8string{path.begin(), path.end()}}};
        for (std::uint64_t number = 0; number < 64; ++number)
        {
            contents.push_back(number % 2 == 0 ? gfx::tests::prose(500 + number * 50, number) : gfx::tests::noise(500 + number * 50, number));
            writer.add({.guid = guid(number), .type = asset_type_id<TestMesh>(), .compression = number % 4 == 0 ? CompressionKind::NONE : CompressionKind::ZSTD,
                        .bytes = contents.back()});
        }
        for (std::uint32_t number = 0; number < 8; ++number)
        {
            const std::array bytes = texture_bytes(16 << (number % 3), 16, 1 + number % 2, 3, 100 + number);
            writer.add({.guid = guid(100 + number), .type = asset_type_id<TestTexture>(), .bytes = bytes});
        }
        static_cast<void>(writer.finish());
    }
    CompletionPortIoBackend io{32};
    VirtualFilesystem filesystem{io};
    ASSERT_TRUE(filesystem.mount({.path = directory.file("gpu.gfxpack")}));
    PackAssetSource packs{filesystem};
    ThreadJobScheduler scheduler{4};
    make(packs, 256 * 1024, &scheduler, {.fetches_in_flight = 32});
    std::vector<AssetReference<TestMesh>> meshes;
    for (std::uint64_t number = 0; number < 64; ++number)
    {
        meshes.push_back(m_manager->request<TestMesh>(guid(number)));
    }
    std::vector<AssetReference<TestTexture>> textures;
    for (std::uint64_t number = 0; number < 8; ++number)
    {
        textures.push_back(m_manager->request<TestTexture>(guid(100 + number)));
    }
    ASSERT_TRUE(pump_until([&] { return m_manager->statistics().ready + m_manager->statistics().failed == 72; }));
    EXPECT_EQ(m_manager->statistics().failed, 0U);
    for (std::uint64_t number = 0; number < 64; ++number)
    {
        const TestMesh& mesh = m_manager->get(meshes[number]);
        ASSERT_EQ(mesh.size, contents[number].size());
        const std::vector<std::byte> bytes = read_bytes(*m_sink->buffer(mesh.buffer), mesh.size);
        ASSERT_TRUE(std::ranges::equal(bytes, contents[number])) << number;
    }
    for (const AssetReference<TestTexture>& reference : textures)
    {
        const TestTexture& texture = m_manager->get(reference);
        const std::vector<std::uint32_t> texels = read_texels(*m_sink->image(texture.texture), 1, texture.layers - 1);
        const std::uint32_t width = std::max(1U, texture.width >> 1);
        for (std::size_t index = 0; index < texels.size(); ++index)
        {
            ASSERT_EQ(texels[index], TestTexture::texel(texture.seed, 1, texture.layers - 1, static_cast<std::uint32_t>(index % width),
                                                        static_cast<std::uint32_t>(index / width)));
        }
    }
    EXPECT_GT(packs.statistics().merged_entries, 0U);
    EXPECT_GT(m_manager->latency(LatencyStage::UPLOAD).count, 0U);
}

/// Every usable GPU with copies on its transfer queue and on its graphics queue.
auto
parameters() -> std::vector<std::tuple<std::size_t, QueueType>>
{
    std::vector<std::tuple<std::size_t, QueueType>> found;
    for (const std::size_t device : tests::usable_physical_devices())
    {
        found.emplace_back(device, QueueType::TRANSFER);
        found.emplace_back(device, QueueType::GRAPHICS);
    }
    return found;
}

INSTANTIATE_TEST_SUITE_P(Gpu,
                         AssetGraphicsTest,
                         testing::ValuesIn(parameters()),
                         [](const testing::TestParamInfo<std::tuple<std::size_t, QueueType>>& parameter)
                         { return std::format("Device{}_{}", std::get<0>(parameter.param), to_string(std::get<1>(parameter.param))); });
GTEST_ALLOW_UNINSTANTIATED_PARAMETERIZED_TEST(AssetGraphicsTest);

TEST(GraphicsGpuSinkTest, ADescriptionWithoutADeviceIsRefused)
{
    EXPECT_THROW(static_cast<void>(GraphicsGpuSink{GraphicsGpuSinkDescription{}}), AssetManagerError);
}

} // namespace

// The test texture's handle instantiated once (CLAUDE.md §6, defect 13).
template class gfx::Handle<gfx::assets::AssetTag<TestTexture>>;
