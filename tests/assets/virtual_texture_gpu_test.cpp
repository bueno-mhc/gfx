// Virtual textures on the GPU (AM6.3), on every GPU of the machine with the Vulkan validation layers: a
// VirtualTextureProvider streaming into a GraphicsGpuSink (copies on the transfer queue) and a compute shader sampling through
// gfx/assets/virtual_texture.glsl — texels read exactly through the page table while tiles stream in, falling back to their
// ancestors; bilinear and trilinear samples of cooked textures seamless across tiles (against the CPU's filtering of the
// exported levels), in CLAMP and WRAP; feedback written by the shader, read back by VirtualTextureFeedbackReadback, given to
// the provider, until every pixel samples the level it wants; the mip bias followed; sparse images measured against the
// atlas pools. And the include's constants against the library's.
#include "vulkan_test.hpp"

import std;
import gfx;
import gfx.core.binary;
import gfx.assets.graphics;
import gfx.assets.import;
import gfx.tests.assets_support;
import gfx.tests.virtual_texture_shaders;

namespace
{

using namespace gfx;
using namespace gfx::assets;
using gfx::tests::guid;
using gfx::tests::make_test_virtual_texture;
using gfx::tests::ScratchDirectory;
using gfx::tests::TestVirtualTexture;
using gfx::tests::virtual_tile_byte;
using gfx::tests::write_virtual_texture_pack;

constexpr std::uint32_t TILE = 64;
constexpr std::uint32_t BORDER = VIRTUAL_TEXTURE_BORDER;
constexpr std::uint32_t STORED = TILE + 2 * BORDER;

/// The test's name, for scratch directories.
auto
test_name() -> std::string
{
    const testing::TestInfo* information = testing::UnitTest::GetInstance()->current_test_info();
    std::string name = std::format("{}_{}", information->test_suite_name(), information->name());
    std::ranges::replace(name, '/', '_');
    return name;
}

/// UTF-8 text of @p path ('/' separators).
auto
utf8(const std::filesystem::path& path) -> std::string
{
    const std::u8string text = path.generic_u8string();
    return std::string{text.begin(), text.end()};
}

/// The probe shader's push constants (virtual_texture_probe.comp).
struct ProbePush
{
    std::uint32_t table = 0;
    std::uint32_t probes = 0;
    std::uint32_t results = 0;
    std::uint32_t feedback = 0;
    std::uint32_t sampler_index = 0;
    std::uint32_t mode = 0;
    std::uint32_t count = 0;
    std::uint32_t frame = 0;
    std::uint32_t period = 1;
    std::uint32_t texture = 0;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    float lod = 0.0F;
    float scale = 1.0F;
    float offset_x = 0.0F;
    float offset_y = 0.0F;
};
static_assert(sizeof(ProbePush) == 64);

/// One probe: four words, read by modes 0, 1 and 3.
struct Probe
{
    std::uint32_t texture = 0;
    std::uint32_t level = 0;
    std::uint32_t x = 0;
    std::uint32_t y = 0;
};

/// A probe of a filtered sample: texture, level (or lod bits), u and v.
auto
sample_probe(std::uint32_t texture,
             std::uint32_t level_or_lod_bits,
             double u,
             double v) -> Probe
{
    return Probe{.texture = texture,
                 .level = level_or_lod_bits,
                 .x = std::bit_cast<std::uint32_t>(static_cast<float>(u)),
                 .y = std::bit_cast<std::uint32_t>(static_cast<float>(v))};
}

/// A procedural RGBA8 image: a hash per texel (neighbors unrelated, so any texel read from the wrong place shows).
class NoiseSource final : public TiledImageSource
{
public:
    NoiseSource(std::uint32_t width,
                std::uint32_t height,
                std::uint32_t seed) noexcept
        : m_width{width}
        , m_height{height}
        , m_seed{seed}
    {
    }

    [[nodiscard]] auto width() const noexcept -> std::uint32_t override
    {
        return m_width;
    }

    [[nodiscard]] auto height() const noexcept -> std::uint32_t override
    {
        return m_height;
    }

    [[nodiscard]] auto format() const noexcept -> TextureFormat override
    {
        return TextureFormat::R8G8B8A8_UNORM;
    }

    [[nodiscard]] auto read_rows(std::uint32_t first_row,
                                 std::uint32_t rows,
                                 std::span<std::byte> texels) -> std::expected<void, ImportError> override
    {
        for (std::uint32_t y = 0; y < rows; ++y)
        {
            for (std::uint32_t x = 0; x < m_width; ++x)
            {
                std::uint32_t value = m_seed * 0x9E3779B1U ^ (x * 0x85EBCA6BU) ^ ((first_row + y) * 0xC2B2AE35U);
                value ^= value >> 15U;
                value *= 0x2C1B3C6DU;
                value ^= value >> 12U;
                store_little_endian<std::uint32_t>(texels, (std::size_t{y} * m_width + x) * 4, value);
            }
        }
        return {};
    }

private:
    std::uint32_t m_width = 0;
    std::uint32_t m_height = 0;
    std::uint32_t m_seed = 0;
};

/// A virtual texture cooked from a NoiseSource (RGBA8 kept as it is) in tiles of TILE.
auto
cook_noise(std::uint32_t seed,
           std::uint32_t width,
           std::uint32_t height,
           VirtualTextureAddress address) -> TestVirtualTexture
{
    TestVirtualTexture texture{.guid = guid(2 * seed, 0x5A), .data_guid = guid(2 * seed + 1, 0x5A)};
    NoiseSource source{width, height, seed};
    const std::array layers{VirtualTextureLayerSource{.source = &source, .cook = {.encoding = TextureEncoding::KEEP, .content = TextureContent::DATA}}};
    MemoryTileWriter writer;
    const std::expected<std::vector<std::byte>, ImportError> head =
        cook_virtual_texture(layers, {.tile_size = TILE, .address = address}, AssetKey{.guid = texture.data_guid}, writer);
    EXPECT_TRUE(head) << (head ? std::string{} : head.error().message);
    if (head)
    {
        texture.head = *head;
    }
    texture.data = writer.take();
    return texture;
}

/// A level of a cooked texture, exported (RGBA8), filtered on the CPU as the GPU's sampler does.
struct LevelImage
{
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::vector<std::byte> texels{};

    /// Channel @p channel of the texel at (@p x, @p y), addressed by @p address, in 0..1.
    [[nodiscard]] auto texel(std::int64_t x,
                             std::int64_t y,
                             std::uint32_t channel,
                             VirtualTextureAddress address) const -> double
    {
        const auto wrap = [](std::int64_t value, std::int64_t size) { return ((value % size) + size) % size; };
        const std::int64_t column = address == VirtualTextureAddress::WRAP ? wrap(x, width) : std::clamp<std::int64_t>(x, 0, width - 1);
        const std::int64_t row = address == VirtualTextureAddress::WRAP ? wrap(y, height) : std::clamp<std::int64_t>(y, 0, height - 1);
        return std::to_integer<std::uint32_t>(texels[static_cast<std::size_t>((row * width + column) * 4 + channel)]) / 255.0;
    }

    /// The bilinear sample at (@p u, @p v).
    [[nodiscard]] auto bilinear(double u,
                                double v,
                                VirtualTextureAddress address) const -> std::array<double, 4>
    {
        if (address == VirtualTextureAddress::WRAP)
        {
            u -= std::floor(u);
            v -= std::floor(v);
        }
        else
        {
            u = std::clamp(u, 0.0, 1.0);
            v = std::clamp(v, 0.0, 1.0);
        }
        const double x = u * width - 0.5;
        const double y = v * height - 0.5;
        const double left = std::floor(x);
        const double top = std::floor(y);
        const double fx = x - left;
        const double fy = y - top;
        const auto column = static_cast<std::int64_t>(left);
        const auto row = static_cast<std::int64_t>(top);
        std::array<double, 4> color{};
        for (std::uint32_t channel = 0; channel < 4; ++channel)
        {
            const double upper = texel(column, row, channel, address) * (1 - fx) + texel(column + 1, row, channel, address) * fx;
            const double lower = texel(column, row + 1, channel, address) * (1 - fx) + texel(column + 1, row + 1, channel, address) * fx;
            color[channel] = upper * (1 - fy) + lower * fy;
        }
        return color;
    }
};

/// Every level of layer 0 of the virtual texture @p texture, exported from its tiles.
auto
export_levels(const TestVirtualTexture& texture) -> std::vector<LevelImage>
{
    const std::expected<VirtualTextureView, AssetError> view = VirtualTextureView::parse(texture.head);
    EXPECT_TRUE(view);
    MemoryTileReader reader{texture.data};
    const std::expected<TextureAsset, AssetError> exported = export_virtual_texture(*view, reader, 0);
    EXPECT_TRUE(exported) << (exported ? std::string{} : exported.error().message);
    std::vector<LevelImage> levels;
    for (std::uint32_t level = 0; level < exported->mip_levels; ++level)
    {
        const std::uint32_t width = std::max(1U, exported->width >> level);
        const std::uint32_t height = std::max(1U, exported->height >> level);
        const auto offset = static_cast<std::ptrdiff_t>(exported->level_offset(level));
        levels.push_back(LevelImage{.width = width,
                                    .height = height,
                                    .texels = {exported->texels.begin() + offset, exported->texels.begin() + offset + std::ptrdiff_t{width} * height * 4}});
    }
    return levels;
}

/// A device on one GPU, a GraphicsGpuSink copying on its transfer queue, a VirtualTextureProvider over it, and the probe
/// shader.
class VirtualTextureGpuTest : public tests::VulkanDeviceTest,
                              public testing::WithParamInterface<std::size_t>
{
protected:
    [[nodiscard]] auto physical_device() -> PhysicalDevice& override
    {
        return m_instance->physical_device(GetParam());
    }

    void release_device_objects() override
    {
        m_provider.reset();
        m_pipeline.reset();
        m_module.reset();
        m_sampler.reset();
        m_sink.reset();
    }

    /// The sink, the sampler, the pipeline and a provider over @p filesystem with @p pools.
    void make(VirtualFilesystem& filesystem,
              std::vector<VirtualTexturePoolDescription> pools,
              bool prefetch = false)
    {
        m_sink = std::make_unique<GraphicsGpuSink>(GraphicsGpuSinkDescription{.device = m_device.get(), .queue_type = QueueType::TRANSFER, .frames_in_flight = 2});
        m_sampler = m_device->create_sampler({.mipmap_mode = SamplerMipmapMode::NEAREST,
                                              .address_mode_u = SamplerAddressMode::CLAMP_TO_EDGE,
                                              .address_mode_v = SamplerAddressMode::CLAMP_TO_EDGE,
                                              .address_mode_w = SamplerAddressMode::CLAMP_TO_EDGE,
                                              .maximum_level_of_detail = 0.0F,
                                              .debug_name = "virtual texture sampler"});
        m_module = m_device->create_shader_module(gfx::tests::virtual_texture_shaders::virtual_texture_probe_comp);
        m_pipeline = m_device->create_compute_pipeline({.shader = m_module->handle(), .debug_name = "virtual texture probe"});
        m_provider = std::make_unique<VirtualTextureProvider>(VirtualTextureProviderDescription{.filesystem = &filesystem,
                                                                                                .sink = m_sink.get(),
                                                                                                .pools = std::move(pools),
                                                                                                .maximum_textures = 4,
                                                                                                .page_table_entries = 4096,
                                                                                                .prefetch = prefetch,
                                                                                                .name = "virtual textures"});
    }

    /// Parses @p texture's head and adds it.
    auto add(const TestVirtualTexture& texture,
             VirtualTextureView& view) -> VirtualTextureHandle
    {
        const std::expected<VirtualTextureView, AssetError> parsed = VirtualTextureView::parse(texture.head);
        EXPECT_TRUE(parsed) << (parsed ? std::string{} : parsed.error().message);
        view = *parsed;
        const std::expected<VirtualTextureHandle, AssetError> handle = m_provider->add_texture(view);
        EXPECT_TRUE(handle) << (handle ? std::string{} : handle.error().message);
        return handle ? *handle : VirtualTextureHandle{};
    }

    /// The provider's next update.
    void update()
    {
        m_provider->update(++m_frame);
    }

    /// Runs the probe shader with @p push over @p probes (or push.count invocations), after the sink's uploads, on the
    /// graphics queue: @p words result words. With @p feedback: the frame's feedback buffer reset before and read back after.
    auto probe(ProbePush push,
               std::span<const Probe> probes,
               std::size_t words,
               VirtualTextureFeedbackReadback* feedback = nullptr) -> std::vector<std::uint32_t>
    {
        const std::span<const std::byte> bytes = std::as_bytes(probes);
        std::unique_ptr<Buffer> input = m_device->create_buffer(
            {.size = std::max<std::uint64_t>(bytes.size(), 16), .usage = BufferUsage::STORAGE, .location = MemoryLocation::HOST_UPLOAD, .debug_name = "probes"});
        std::ranges::copy(bytes, input->mapped_memory().begin());
        input->flush_mapped_range();
        std::unique_ptr<Buffer> output = m_device->create_buffer(
            {.size = std::max<std::uint64_t>(words * 4, 16), .usage = BufferUsage::STORAGE | BufferUsage::TRANSFER_SOURCE, .debug_name = "results"});
        push.table = m_sink->buffer(m_provider->current_page_table())->bindless_index().value();
        push.probes = input->bindless_index().value();
        push.results = output->bindless_index().value();
        push.sampler_index = m_sampler->bindless_index().value();
        push.frame = static_cast<std::uint32_t>(m_frame);
        if (feedback != nullptr)
        {
            push.feedback = feedback->shader_index(m_frame);
        }
        if (!probes.empty())
        {
            push.count = static_cast<std::uint32_t>(probes.size());
        }
        std::unique_ptr<CommandPool> pool = m_device->create_command_pool({.queue_type = QueueType::GRAPHICS, .debug_name = "probe pool"});
        std::unique_ptr<CommandBuffer> command_buffer = pool->allocate(CommandBufferLevel::PRIMARY, "probe");
        {
            GraphicsRecorder recorder{*command_buffer};
            if (feedback != nullptr)
            {
                feedback->record_reset(recorder, m_frame);
            }
            recorder.bind_pipeline(m_pipeline->handle());
            recorder.push_constants(push);
            recorder.dispatch((push.count + 63) / 64);
            if (feedback != nullptr)
            {
                feedback->record_readback(recorder, m_frame);
            }
        }
        std::unique_ptr<Fence> fence = m_device->create_fence({.debug_name = "probe fence"});
        const std::array command_buffers{command_buffer->handle()};
        const std::array waits{m_sink->submissions_wait()};
        const std::array batches{SubmitDescription{.command_buffers = command_buffers, .timeline_waits = waits}};
        m_device->queue(QueueType::GRAPHICS).submit(batches, fence->handle());
        EXPECT_EQ(fence->wait(tests::GPU_WORK_TIMEOUT), WaitStatus::SIGNALED);
        return read_buffer<std::uint32_t>(*output, words, ResourceState::COMPUTE_SHADER_STORAGE_WRITE);
    }

    /// Feedback naming every tile of every level of @p view (added as @p texture).
    auto every_tile(const VirtualTextureView& view,
                    VirtualTextureHandle texture) const -> std::vector<VirtualTextureFeedback>
    {
        std::vector<VirtualTextureFeedback> entries;
        const std::uint32_t index = m_provider->information(texture)->index;
        for (std::uint32_t level = 0; level < view.level_count(); ++level)
        {
            const VirtualTextureLevel shape = view.level(level);
            for (std::uint32_t y = 0; y < shape.tiles_y; ++y)
            {
                for (std::uint32_t x = 0; x < shape.tiles_x; ++x)
                {
                    entries.push_back(make_virtual_texture_feedback({.texture = index, .level = level, .x = x, .y = y}));
                }
            }
        }
        return entries;
    }

    std::unique_ptr<GraphicsGpuSink> m_sink;
    std::unique_ptr<Sampler> m_sampler;
    std::unique_ptr<ShaderModule> m_module;
    std::unique_ptr<ComputePipeline> m_pipeline;
    std::unique_ptr<VirtualTextureProvider> m_provider;
    std::uint64_t m_frame = 0;
};

TEST_P(VirtualTextureGpuTest, TexelsAreReadThroughThePageTableAsTilesStream)
{
    // A 300 × 200 texture of two layers (RGBA8, RG8) in tiles of 64 (29 tiles in four levels) in a pool of two array layers:
    // probes at every level — each tile's corners, random texels and texels past the level's edge — read after every update
    // while level 1, then level 0 stream in. Each read follows its entry to the slot and texel the CPU computes from the
    // provider's page table (its own tile or the ancestor holding it) and returns exactly that tile's bytes in both layers.
    constexpr std::uint32_t SEED = 3;
    ScratchDirectory scratch{test_name()};
    const std::array textures{make_test_virtual_texture(SEED, 300, 200, TILE, {TextureFormat::R8G8B8A8_UNORM, TextureFormat::R8G8_UNORM})};
    write_virtual_texture_pack(scratch.path() / "textures.gfxpack", textures);
    ThreadPoolIoBackend io{2};
    VirtualFilesystem filesystem{io};
    ASSERT_TRUE(filesystem.mount({.path = utf8(scratch.path() / "textures.gfxpack"), .access = MountAccess::MAPPED}));
    make(filesystem, {VirtualTexturePoolDescription{.tile_size = TILE,
                                                    .formats = {TextureFormat::R8G8B8A8_UNORM, TextureFormat::R8G8_UNORM},
                                                    .slots_across = 4,
                                                    .slots_down = 4,
                                                    .array_layers = 2}});
    VirtualTextureView view;
    const VirtualTextureHandle texture = add(textures[0], view);
    ASSERT_TRUE(texture);
    const std::uint32_t index = m_provider->information(texture)->index;

    // The probes.
    std::mt19937 random{42};
    std::vector<Probe> probes;
    for (std::uint32_t level = 0; level < view.level_count(); ++level)
    {
        const VirtualTextureLevel shape = view.level(level);
        for (std::uint32_t y = 0; y < shape.tiles_y; ++y)
        {
            for (std::uint32_t x = 0; x < shape.tiles_x; ++x)
            {
                const std::uint32_t right = std::min((x + 1) * TILE, shape.width) - 1;
                const std::uint32_t bottom = std::min((y + 1) * TILE, shape.height) - 1;
                for (const auto& [column, row] : {std::pair{x * TILE, y * TILE}, std::pair{right, y * TILE}, std::pair{x * TILE, bottom}, std::pair{right, bottom}})
                {
                    probes.push_back({.texture = index, .level = level, .x = column, .y = row});
                }
            }
        }
        for (std::uint32_t count = 0; count < 40; ++count)
        {
            probes.push_back({.texture = index, .level = level, .x = random() % shape.width, .y = random() % shape.height});
        }
        probes.push_back({.texture = index, .level = level, .x = shape.width + 7, .y = shape.height});
    }

    // Each read against the CPU's computation from the provider's entries.
    const auto check = [&](std::span<const std::uint32_t> results) -> std::uint32_t
    {
        std::uint32_t own_level = 0;
        for (std::size_t number = 0; number < probes.size(); ++number)
        {
            const Probe& probe = probes[number];
            const std::span<const std::uint32_t> result = results.subspan(number * 8, 8);
            const VirtualTextureLevel wanted = view.level(probe.level);
            const std::uint32_t texel_x = std::min(probe.x, wanted.width - 1);
            const std::uint32_t texel_y = std::min(probe.y, wanted.height - 1);
            const std::uint32_t page = m_provider->page(texture, probe.level, texel_x / TILE, texel_y / TILE);
            const std::string where = std::format("probe {} (level {}, texel {} {})", number, probe.level, probe.x, probe.y);
            if (!virtual_page_valid(page))
            {
                ADD_FAILURE() << where << ": the CPU's entry maps nothing";
                return own_level;
            }
            const std::uint32_t mapped = virtual_page_level(page);
            const VirtualTextureLevel shape = view.level(mapped);
            const std::uint32_t shift = mapped - probe.level;
            const std::uint32_t mapped_x = std::min(texel_x >> shift, shape.width - 1);
            const std::uint32_t mapped_y = std::min(texel_y >> shift, shape.height - 1);
            const std::uint32_t ancestor_x = virtual_tile_ancestor(texel_x / TILE, probe.level, mapped, view.width(), TILE);
            const std::uint32_t ancestor_y = virtual_tile_ancestor(texel_y / TILE, probe.level, mapped, view.height(), TILE);
            const std::uint32_t local_x = mapped_x - ancestor_x * TILE;
            const std::uint32_t local_y = mapped_y - ancestor_y * TILE;
            const std::uint32_t slot = virtual_page_slot(page);
            const std::uint32_t array_layer = slot / 16;
            const std::uint32_t corner_x = slot % 4 * STORED + BORDER;
            const std::uint32_t corner_y = slot % 16 / 4 * STORED + BORDER;
            EXPECT_EQ(result[0], 1U | (mapped << 8U) | (array_layer << 16U)) << where;
            EXPECT_EQ(result[1], corner_x | (corner_y << 16U)) << where;
            EXPECT_EQ(result[2], local_x | (local_y << 16U)) << where;
            EXPECT_EQ(result[5], texel_x / TILE | ((texel_y / TILE) << 16U)) << where;
            EXPECT_EQ(result[6], probe.level) << where;
            // The tile's bytes at the slot's texel (BORDER + local): RGBA8, then RG8 (blue 0, alpha 1).
            const std::uint32_t tile = shape.first_tile + ancestor_y * shape.tiles_x + ancestor_x;
            const std::uint32_t stored_texel = (BORDER + local_y) * STORED + BORDER + local_x;
            std::uint32_t rgba = 0;
            for (std::uint32_t channel = 0; channel < 4; ++channel)
            {
                rgba |= std::to_integer<std::uint32_t>(virtual_tile_byte(SEED, tile, 0, stored_texel * 4 + channel)) << (8 * channel);
            }
            const std::uint32_t rg = std::to_integer<std::uint32_t>(virtual_tile_byte(SEED, tile, 1, stored_texel * 2)) |
                                     (std::to_integer<std::uint32_t>(virtual_tile_byte(SEED, tile, 1, stored_texel * 2 + 1)) << 8U) | 0xFF000000U;
            EXPECT_EQ(result[3], rgba) << where << " tile " << tile;
            EXPECT_EQ(result[4], rg) << where << " tile " << tile;
            own_level += mapped == probe.level ? 1 : 0;
        }
        return own_level;
    };

    const std::vector<VirtualTextureFeedback> all = every_tile(view, texture);
    std::uint32_t own_level = 0;
    for (std::uint32_t round = 0; round < 400 && own_level < probes.size(); ++round)
    {
        // Feedback for level 2's tiles first, then level 1's, then everything.
        std::vector<VirtualTextureFeedback> feedback;
        for (const VirtualTextureFeedback& entry : all)
        {
            const std::uint32_t level = virtual_texture_feedback_tile(entry).level;
            if (level >= 2 || (round >= 3 && level >= 1) || round >= 6)
            {
                feedback.push_back(entry);
            }
        }
        if (round > 0)
        {
            m_provider->submit_feedback(feedback);
        }
        update();
        if (m_provider->state(texture) != VirtualTextureState::READY && round == 0)
        {
            continue; // the tail is in one copy of two: the current copy has it, the provider waits for the other
        }
        const std::vector<std::uint32_t> results = probe({.mode = 0}, probes, probes.size() * 8);
        own_level = check(results);
        if (HasFailure())
        {
            return;
        }
    }
    EXPECT_EQ(own_level, probes.size()) << "every tile resident: each probe reads its own level";
    EXPECT_EQ(m_provider->statistics().resident_tiles, 29U);
    EXPECT_EQ(m_sink->statistics().misuses, 0U);
}

TEST_P(VirtualTextureGpuTest, FilteredSamplesOfCookedTexturesAreSeamlessAcrossTiles)
{
    // Two cooked noise textures (neighboring texels unrelated, so a texel read from the wrong place shows): 300 × 200 in CLAMP
    // (partial tiles), 512 × 256 in WRAP. Bilinear samples at random places and at every tile seam (footprints straddling
    // tiles, the texture's edges) equal the CPU's bilinear filtering of the exported levels within the sampler's precision,
    // first with the tails alone (every sample falls back to the last level), then with every tile resident; trilinear
    // samples between levels too.
    ScratchDirectory scratch{test_name()};
    const std::array textures{cook_noise(11, 300, 200, VirtualTextureAddress::CLAMP), cook_noise(12, 512, 256, VirtualTextureAddress::WRAP)};
    ASSERT_FALSE(HasFailure());
    write_virtual_texture_pack(scratch.path() / "cooked.gfxpack", textures);
    ThreadPoolIoBackend io{2};
    VirtualFilesystem filesystem{io};
    ASSERT_TRUE(filesystem.mount({.path = utf8(scratch.path() / "cooked.gfxpack"), .access = MountAccess::READ}));
    make(filesystem, {VirtualTexturePoolDescription{.tile_size = TILE, .formats = {TextureFormat::R8G8B8A8_UNORM}, .slots_across = 8, .slots_down = 8, .array_layers = 2}});
    std::array<VirtualTextureView, 2> views;
    const std::array handles{add(textures[0], views[0]), add(textures[1], views[1])};
    const std::array levels{export_levels(textures[0]), export_levels(textures[1])};
    const std::array addresses{VirtualTextureAddress::CLAMP, VirtualTextureAddress::WRAP};
    ASSERT_FALSE(HasFailure());
    for (std::uint32_t round = 0; round < 100 && (m_provider->state(handles[0]) != VirtualTextureState::READY || m_provider->state(handles[1]) != VirtualTextureState::READY); ++round)
    {
        update();
    }
    ASSERT_EQ(m_provider->state(handles[0]), VirtualTextureState::READY);
    ASSERT_EQ(m_provider->state(handles[1]), VirtualTextureState::READY);

    // Samples: random places, and around every seam of every level (texel coordinates k × TILE + d) at the level's scale.
    struct Sample
    {
        std::uint32_t texture = 0;
        std::uint32_t level = 0;
        double u = 0.0;
        double v = 0.0;
    };
    std::mt19937 random{7};
    std::uniform_real_distribution<double> anywhere{-0.25, 1.25};
    std::vector<Sample> samples;
    for (std::uint32_t number = 0; number < 2; ++number)
    {
        for (std::uint32_t level = 0; level < views[number].level_count(); ++level)
        {
            const VirtualTextureLevel shape = views[number].level(level);
            for (std::uint32_t count = 0; count < 64; ++count)
            {
                samples.push_back({number, level, anywhere(random), anywhere(random)});
            }
            for (std::uint32_t seam = 0; seam <= shape.tiles_x; ++seam)
            {
                for (const double offset : {-0.75, -0.5, -0.25, 0.0, 0.25, 0.5, 0.75})
                {
                    const double u = (seam * TILE + offset) / shape.width;
                    samples.push_back({number, level, u, std::uniform_real_distribution<double>{0.0, 1.0}(random)});
                }
            }
            for (std::uint32_t seam = 0; seam <= shape.tiles_y; ++seam)
            {
                for (const double offset : {-0.75, -0.5, -0.25, 0.0, 0.25, 0.5, 0.75})
                {
                    const double v = (seam * TILE + offset) / shape.height;
                    samples.push_back({number, level, std::uniform_real_distribution<double>{0.0, 1.0}(random), v});
                }
            }
        }
    }
    std::vector<Probe> probes;
    for (const Sample& sample : samples)
    {
        probes.push_back(sample_probe(m_provider->information(handles[sample.texture])->index, sample.level, sample.u, sample.v));
    }

    // Each sample against the CPU's bilinear filtering of the level the GPU read.
    const auto compare = [&](std::span<const std::uint32_t> results,
                             bool fallback) -> double
    {
        double largest = 0.0;
        for (std::size_t number = 0; number < samples.size(); ++number)
        {
            const Sample& sample = samples[number];
            const std::span<const std::uint32_t> result = results.subspan(number * 8, 8);
            const std::uint32_t mapped = result[5];
            EXPECT_EQ(result[4], 1U) << number;
            EXPECT_EQ(mapped, fallback ? views[sample.texture].level_count() - 1 : sample.level) << number;
            if (mapped >= levels[sample.texture].size())
            {
                continue;
            }
            const std::array<double, 4> expected = levels[sample.texture][mapped].bilinear(sample.u, sample.v, addresses[sample.texture]);
            for (std::uint32_t channel = 0; channel < 4; ++channel)
            {
                const double error = std::abs(std::bit_cast<float>(result[channel]) - expected[channel]);
                largest = std::max(largest, error);
                EXPECT_LE(error, 3.0 / 255.0) << "sample " << number << " texture " << sample.texture << " level " << sample.level << " at " << sample.u << ", "
                                              << sample.v << " channel " << channel;
            }
        }
        return largest;
    };
    const double with_tails = compare(probe({.mode = 1}, probes, probes.size() * 8), true);
    ASSERT_FALSE(HasFailure());

    // Every tile resident.
    const std::vector<VirtualTextureFeedback> first = every_tile(views[0], handles[0]);
    const std::vector<VirtualTextureFeedback> second = every_tile(views[1], handles[1]);
    std::vector<VirtualTextureFeedback> all = first;
    all.insert(all.end(), second.begin(), second.end());
    for (std::uint32_t round = 0; round < 400 && m_provider->statistics().resident_tiles < all.size(); ++round)
    {
        m_provider->submit_feedback(all);
        update();
    }
    ASSERT_EQ(m_provider->statistics().resident_tiles, all.size());
    update(); // every copy holds every entry
    update();
    const double resident = compare(probe({.mode = 1}, probes, probes.size() * 8), false);

    // Trilinear: between each level and the next, against the CPU's mix of both levels.
    std::vector<Probe> trilinear;
    std::vector<std::pair<Sample, double>> blended;
    for (std::uint32_t number = 0; number < 2; ++number)
    {
        for (std::uint32_t level = 0; level + 1 < views[number].level_count(); ++level)
        {
            for (std::uint32_t count = 0; count < 32; ++count)
            {
                const double fraction = 0.125 + 0.75 * std::uniform_real_distribution<double>{0.0, 1.0}(random);
                const Sample sample{number, level, anywhere(random), anywhere(random)};
                const auto lod = static_cast<float>(level + fraction);
                trilinear.push_back(sample_probe(m_provider->information(handles[number])->index, std::bit_cast<std::uint32_t>(lod), sample.u, sample.v));
                blended.emplace_back(sample, static_cast<double>(lod) - level);
            }
        }
    }
    const std::vector<std::uint32_t> results = probe({.mode = 3}, trilinear, trilinear.size() * 8);
    double largest_trilinear = 0.0;
    for (std::size_t number = 0; number < blended.size(); ++number)
    {
        const auto& [sample, fraction] = blended[number];
        const std::array<double, 4> finer = levels[sample.texture][sample.level].bilinear(sample.u, sample.v, addresses[sample.texture]);
        const std::array<double, 4> coarser = levels[sample.texture][sample.level + 1].bilinear(sample.u, sample.v, addresses[sample.texture]);
        EXPECT_EQ(results[number * 8 + 5], sample.level) << number;
        for (std::uint32_t channel = 0; channel < 4; ++channel)
        {
            const double expected = finer[channel] + (coarser[channel] - finer[channel]) * fraction;
            const double error = std::abs(std::bit_cast<float>(results[number * 8 + channel]) - expected);
            largest_trilinear = std::max(largest_trilinear, error);
            EXPECT_LE(error, 3.0 / 255.0) << "trilinear " << number << " channel " << channel;
        }
    }
    std::cout << std::format("'{}': largest error (in 255ths) {:.3f} from the tails, {:.3f} resident, {:.3f} trilinear\n",
                             m_physical_device->properties().name, with_tails * 255.0, resident * 255.0, largest_trilinear * 255.0);
    EXPECT_EQ(m_sink->statistics().misuses, 0U);
}

TEST_P(VirtualTextureGpuTest, ShaderFeedbackStreamsWhatThePixelsSee)
{
    // A 512 × 384 texture (65 tiles in four levels) seen by a 512 × 384 grid of pixels at one texel a pixel (level 0): one pixel
    // of each 8 × 8 square writes feedback a frame (3072 entries), read back by VirtualTextureFeedbackReadback and given to the
    // provider the next frame; frames go on until every pixel samples level 0 (a pool of one array layer: sampled as an array). Then memory pressure raises the mip bias and
    // every pixel asks for level 1. A readback of 100 entries counts what it cannot hold.
    ScratchDirectory scratch{test_name()};
    const std::array textures{make_test_virtual_texture(5, 512, 384, TILE, {TextureFormat::R8G8B8A8_UNORM, TextureFormat::R8G8_UNORM})};
    write_virtual_texture_pack(scratch.path() / "textures.gfxpack", textures);
    ThreadPoolIoBackend io{2};
    VirtualFilesystem filesystem{io};
    ASSERT_TRUE(filesystem.mount({.path = utf8(scratch.path() / "textures.gfxpack"), .access = MountAccess::MAPPED}));
    make(filesystem,
         {VirtualTexturePoolDescription{.tile_size = TILE,
                                        .formats = {TextureFormat::R8G8B8A8_UNORM, TextureFormat::R8G8_UNORM},
                                        .slots_across = 9,
                                        .slots_down = 8,
                                        .array_layers = 1}},
         true);
    for (std::uint32_t layer = 0; layer < 2; ++layer)
    {
        // One array layer, viewed as an array all the same (GpuTextureFlag::ARRAY): the include samples texture2DArray.
        ASSERT_NE(m_sink->view(m_provider->pool_texture(0, layer)), nullptr);
        EXPECT_EQ(m_sink->view(m_provider->pool_texture(0, layer))->type(), ImageViewType::TWO_DIMENSIONAL_ARRAY);
    }
    VirtualTextureView view;
    const VirtualTextureHandle texture = add(textures[0], view);
    ASSERT_TRUE(texture);
    const std::uint32_t index = m_provider->information(texture)->index;
    VirtualTextureFeedbackReadback feedback{{.device = m_device.get(), .capacity = 4096, .frames_in_flight = 2}};
    EXPECT_EQ(feedback.buffer_bytes(), (4 + 2 * 4096) * 4U);
    constexpr std::uint32_t WIDTH = 512;
    constexpr std::uint32_t HEIGHT = 384;
    const ProbePush grid{.mode = 2, .count = WIDTH * HEIGHT, .period = 8, .texture = index, .width = WIDTH, .height = HEIGHT};

    // Frames until every pixel samples the level it wants.
    std::set<std::uint32_t> tiles_fed_back;
    std::uint32_t frames = 0;
    std::uint32_t settled = 0;
    for (; frames < 300; ++frames)
    {
        if (m_frame > 0)
        {
            const std::span<const VirtualTextureFeedback> entries = feedback.entries(m_frame);
            EXPECT_EQ(feedback.appended(m_frame), WIDTH * HEIGHT / 64);
            EXPECT_EQ(entries.size(), WIDTH * HEIGHT / 64);
            for (const VirtualTextureFeedback entry : entries)
            {
                const VirtualTileName tile = virtual_texture_feedback_tile(entry);
                EXPECT_EQ(tile.texture, index);
                EXPECT_EQ(tile.level, 0U);
                EXPECT_LT(tile.x, 8U);
                EXPECT_LT(tile.y, 6U);
                tiles_fed_back.insert(tile.y * 8 + tile.x);
            }
            m_provider->submit_feedback(entries);
            if (HasFailure())
            {
                return;
            }
        }
        update();
        const std::vector<std::uint32_t> pixels = probe(grid, {}, std::size_t{WIDTH} * HEIGHT, &feedback);
        settled = 0;
        for (const std::uint32_t pixel : pixels)
        {
            settled += (pixel & 0xFFU) == 1U && ((pixel >> 8U) & 0xFFU) == 0U && ((pixel >> 16U) & 0xFFU) == 0U ? 1 : 0;
        }
        if (settled == WIDTH * HEIGHT)
        {
            break;
        }
    }
    EXPECT_EQ(settled, WIDTH * HEIGHT) << "after " << frames << " frames";
    EXPECT_EQ(tiles_fed_back.size(), 48U);
    const VirtualTextureStatistics& statistics = m_provider->statistics();
    std::cout << std::format("'{}': every pixel at level 0 after {} frames; {} tiles resident, {} prefetched, hit rate {:.3f}, 90% of tiles in {} updates\n",
                             m_physical_device->properties().name, frames, statistics.resident_tiles, statistics.prefetches_started, statistics.hit_rate(),
                             statistics.resolve_percentile(0.9));
    EXPECT_LE(frames, 120U);

    // Memory pressure: the bias goes up by one, and the pixels ask for level 1.
    static_cast<void>(m_provider->shrink(MemoryTier::GPU, 1, ResidencyPressure::HIGH));
    update();
    EXPECT_EQ(m_provider->mip_bias(), 1U);
    const std::vector<std::uint32_t> biased = probe(grid, {}, std::size_t{WIDTH} * HEIGHT, &feedback);
    for (std::size_t pixel = 0; pixel < biased.size(); ++pixel)
    {
        ASSERT_EQ((biased[pixel] >> 16U) & 0xFFU, 1U) << pixel;
    }
    for (const VirtualTextureFeedback entry : feedback.entries(m_frame))
    {
        EXPECT_EQ(virtual_texture_feedback_tile(entry).level, 1U);
    }

    // A readback too small: every entry counted, the capacity written.
    VirtualTextureFeedbackReadback small{{.device = m_device.get(), .capacity = 100, .frames_in_flight = 1, .debug_name = "small feedback"}};
    static_cast<void>(probe(grid, {}, std::size_t{WIDTH} * HEIGHT, &small));
    EXPECT_EQ(small.appended(m_frame), WIDTH * HEIGHT / 64);
    EXPECT_EQ(small.entries(m_frame).size(), 100U);
    EXPECT_EQ(m_sink->statistics().misuses, 0U);
}

/// Every usable GPU.
auto
devices() -> std::vector<std::size_t>
{
    return tests::usable_physical_devices();
}

INSTANTIATE_TEST_SUITE_P(Gpu,
                         VirtualTextureGpuTest,
                         testing::ValuesIn(devices()),
                         [](const testing::TestParamInfo<std::size_t>& parameter) { return std::format("Device{}", parameter.param); });
GTEST_ALLOW_UNINSTANTIATED_PARAMETERIZED_TEST(VirtualTextureGpuTest);

/// A device with sparse binding and a sparse-binding queue on one GPU.
class VirtualTextureSparseMeasurementTest : public tests::VulkanDeviceTest,
                                            public testing::WithParamInterface<std::size_t>
{
protected:
    [[nodiscard]] auto physical_device() -> PhysicalDevice& override
    {
        return m_instance->physical_device(GetParam());
    }

    [[nodiscard]] auto required_features() const -> std::vector<DeviceFeature> override
    {
        return {DeviceFeature::SPARSE_BINDING};
    }

    [[nodiscard]] auto device_description() const -> DeviceDescription override
    {
        static constexpr std::array<QueueRequest, 2> QUEUES{
            QueueRequest{.type = QueueType::GRAPHICS, .count = 1, .priority = 1.0F},
            QueueRequest{.type = QueueType::SPARSE_BINDING, .count = 1, .priority = 1.0F},
        };
        return {.queues = QUEUES, .debug_name = "sparse device"};
    }
};

TEST_P(VirtualTextureSparseMeasurementTest, SparsePoolsAgainstAtlasPools)
{
    // What a pool of sparse texture arrays would cost against the atlas pools the provider uses: the sparse tile shape of
    // RGBA8 and BC7 arrays the size of a 16 × 16 pool of tiles of 128 (2176 × 2176 texels a layer, 4 layers), the pages a
    // stored tile (128 + 2 × 4 border = 136 texels) touches on average where slots are packed at 136 texels, and the time to
    // bind and unbind a layer's first 256 pages (fewer when the layer has fewer) on the sparse queue. Printed; docs/asset-manager-design.md "AM6.3 as built" records the
    // numbers and the decision.
    struct Case
    {
        Format format;
        TextureFormat texture_format;
        std::string_view name;
    };
    for (const Case& shape : {Case{Format::R8G8B8A8_UNORM, TextureFormat::R8G8B8A8_UNORM, "RGBA8"}, Case{Format::BC7_UNORM_BLOCK, TextureFormat::BC7_UNORM_BLOCK, "BC7"}})
    {
        constexpr std::uint32_t SLOTS = 16;
        constexpr std::uint32_t SLOT = 136;
        const ImageDescription description{.format = shape.format,
                                           .extent = {.width = SLOTS * SLOT, .height = SLOTS * SLOT},
                                           .array_layer_count = 4,
                                           .usage = ImageUsage::SAMPLED | ImageUsage::TRANSFER_DESTINATION,
                                           .options = ImageCreationOption::SPARSE_RESIDENCY,
                                           .debug_name = "sparse pool"};
        std::unique_ptr<Image> image = m_device->create_image(description);
        const SparseImageRequirements requirements = m_device->sparse_image_requirements(image->handle());
        ASSERT_GT(requirements.tile_extent.width, 0U);
        ASSERT_GT(requirements.tile_size, 0U);

        // The granularity in texels: some drivers report compressed formats' in blocks (the Intel driver: 64 x 64 BC7 blocks
        // for a 64 KiB page), which a page's bytes tell apart.
        const TextureFormatBlock block = texture_format_block(shape.texture_format);
        Extent tile = requirements.tile_extent;
        const std::uint64_t as_texels = std::uint64_t{tile.width} * tile.height / (block.width * block.height) * block.bytes;
        const bool in_blocks = block.width > 1 && as_texels != requirements.tile_size && std::uint64_t{tile.width} * tile.height * block.bytes == requirements.tile_size;
        if (in_blocks)
        {
            tile.width *= block.width;
            tile.height *= block.height;
        }

        // Pages touched per slot: the page rows and columns its 136 texels span, averaged over the slots of a layer.
        std::uint64_t pages = 0;
        for (std::uint32_t slot_y = 0; slot_y < SLOTS; ++slot_y)
        {
            for (std::uint32_t slot_x = 0; slot_x < SLOTS; ++slot_x)
            {
                const std::uint32_t columns = ((slot_x + 1) * SLOT - 1) / tile.width - slot_x * SLOT / tile.width + 1;
                const std::uint32_t rows = ((slot_y + 1) * SLOT - 1) / tile.height - slot_y * SLOT / tile.height + 1;
                pages += std::uint64_t{columns} * rows;
            }
        }
        const double pages_per_slot = static_cast<double>(pages) / (SLOTS * SLOTS);
        const std::uint64_t slot_bytes = texture_level_bytes(shape.texture_format, SLOT, SLOT);

        // Binding and unbinding 256 pages of the first layer's level 0.
        const MemoryRequirements memory_requirements = m_device->memory_requirements(description);
        const std::uint32_t across = (description.extent.width + tile.width - 1) / tile.width;
        const std::uint32_t down = (description.extent.height + tile.height - 1) / tile.height;
        const std::uint32_t BOUND = std::min(256U, across * down);
        std::unique_ptr<DeviceMemory> memory = m_device->allocate_memory({.size = requirements.tile_size * BOUND, .memory_type_bits = memory_requirements.memory_type_bits});
        std::vector<SparseImageBind> binds;
        std::vector<SparseImageBind> unbinds;
        for (std::uint32_t page = 0; page < BOUND; ++page)
        {
            const Offset offset{.x = static_cast<std::int32_t>(page % across * tile.width), .y = static_cast<std::int32_t>(page / across * tile.height)};
            const Extent extent{.width = std::min(tile.width, description.extent.width - static_cast<std::uint32_t>(offset.x)),
                                .height = std::min(tile.height, description.extent.height - static_cast<std::uint32_t>(offset.y))};
            binds.push_back({.image = image->handle(), .offset = offset, .extent = extent, .memory = memory->handle(), .memory_offset = page * requirements.tile_size});
            unbinds.push_back({.image = image->handle(), .offset = offset, .extent = extent});
        }
        std::unique_ptr<TimelineSemaphore> bound = m_device->create_timeline_semaphore({});
        const auto time = [&](std::span<const SparseImageBind> work, std::uint64_t value) -> double
        {
            const std::array signal{TimelineSemaphoreSignal{.semaphore = bound->handle(), .value = value}};
            const auto start = std::chrono::steady_clock::now();
            m_device->queue(QueueType::SPARSE_BINDING).bind_sparse({.image_binds = work, .timeline_signals = signal});
            EXPECT_EQ(bound->wait(value, tests::GPU_WORK_TIMEOUT), WaitStatus::SIGNALED);
            return std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - start).count();
        };
        const double bind_microseconds = time(binds, 1);
        const double unbind_microseconds = time(unbinds, 2);
        std::cout << std::format("'{}' {}: sparse tile {} x {} texels{} ({} bytes); a slot of {} texels ({} bytes) touches {:.2f} pages ({:.0f} bytes, {:.2f}x); "
                                 "binding {} pages {:.0f} us ({:.2f} us a page), unbinding {:.0f} us\n",
                                 m_physical_device->properties().name, shape.name, tile.width, tile.height,
                                 in_blocks ? std::format(" (reported in blocks: {} x {})", requirements.tile_extent.width, requirements.tile_extent.height) : std::string{},
                                 requirements.tile_size, SLOT, slot_bytes, pages_per_slot, pages_per_slot * static_cast<double>(requirements.tile_size),
                                 pages_per_slot * static_cast<double>(requirements.tile_size) / static_cast<double>(slot_bytes), BOUND, bind_microseconds,
                                 bind_microseconds / BOUND, unbind_microseconds);
        EXPECT_GE(pages_per_slot, 1.0);
        m_device->wait_idle();
    }
}

INSTANTIATE_TEST_SUITE_P(Gpu,
                         VirtualTextureSparseMeasurementTest,
                         testing::ValuesIn(devices()),
                         [](const testing::TestParamInfo<std::size_t>& parameter) { return std::format("Device{}", parameter.param); });
GTEST_ALLOW_UNINSTANTIATED_PARAMETERIZED_TEST(VirtualTextureSparseMeasurementTest);

TEST(VirtualTextureShaderTest, TheIncludeDefinesTheLibrarysConstants)
{
    // gfx/assets/virtual_texture.glsl spells the page table's and the feedback's constants itself: each against the library's.
    std::ifstream file{GFX_TEST_VIRTUAL_TEXTURE_GLSL};
    ASSERT_TRUE(file) << GFX_TEST_VIRTUAL_TEXTURE_GLSL;
    std::map<std::string, std::uint32_t> defined;
    const std::regex definition{R"(^#define (GFX_[A-Z0-9_]+) (0x[0-9A-Fa-f]+|[0-9]+)u$)"};
    for (std::string line; std::getline(file, line);)
    {
        if (!line.empty() && line.back() == '\r')
        {
            line.pop_back();
        }
        std::smatch match;
        if (std::regex_match(line, match, definition))
        {
            defined[match[1].str()] = static_cast<std::uint32_t>(std::stoul(match[2].str(), nullptr, 0));
        }
    }
    const std::map<std::string, std::uint32_t> expected{
        {"GFX_VIRTUAL_TEXTURE_TABLE_HEADER_WORDS", VIRTUAL_TEXTURE_TABLE_HEADER_WORDS},
        {"GFX_VIRTUAL_TEXTURE_POOL_RECORD_WORDS", VIRTUAL_TEXTURE_POOL_RECORD_WORDS},
        {"GFX_VIRTUAL_TEXTURE_POOL_RECORD_IMAGES_WORD", VIRTUAL_TEXTURE_POOL_RECORD_IMAGES_WORD},
        {"GFX_VIRTUAL_TEXTURE_RECORD_WORDS", VIRTUAL_TEXTURE_RECORD_WORDS},
        {"GFX_VIRTUAL_TEXTURE_RECORD_LEVELS_WORD", VIRTUAL_TEXTURE_RECORD_LEVELS_WORD},
        {"GFX_VIRTUAL_TEXTURE_BORDER", VIRTUAL_TEXTURE_BORDER},
        {"GFX_VIRTUAL_PAGE_VALID", VIRTUAL_PAGE_VALID},
        {"GFX_VIRTUAL_PAGE_LEVEL_SHIFT", VIRTUAL_PAGE_LEVEL_SHIFT},
        {"GFX_VIRTUAL_PAGE_SLOT_MASK", VIRTUAL_PAGE_SLOT_MASK},
        {"GFX_VIRTUAL_TEXTURE_FEEDBACK_HEADER_WORDS", VIRTUAL_TEXTURE_FEEDBACK_HEADER_WORDS},
        {"GFX_VIRTUAL_TEXTURE_ADDRESS_WRAP", static_cast<std::uint32_t>(VirtualTextureAddress::WRAP)},
    };
    EXPECT_EQ(defined, expected);
}

} // namespace
