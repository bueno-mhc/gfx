// The virtual-texture provider (AM6.2) on a simulated GPU that keeps what is copied into its buffers and textures: after every
// update, every copy of the page table maps every entry of a READY texture to a pool slot holding exactly the tile the entry
// names (its own, or the ancestor the shaders' formula gives) — streamed coarse to fine from feedback, evicted from small
// pools, read from mapped and unbuffered packs, inline and on jobs; damaged tiles retried then given up; removed textures'
// slots, indices and entries given back after every copy; memory pressure evicting and raising the mip bias, then relaxing;
// what cannot be streamed refused; a sink shared with the AssetManager.
#include <gtest/gtest.h>

import std;
import gfx.core.jobs;
import gfx.core.log;
import gfx.assets;
import gfx.tests.assets_support;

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

/// The test's name, for scratch directories.
auto
test_name() -> std::string
{
    const testing::TestInfo* information = testing::UnitTest::GetInstance()->current_test_info();
    return std::format("{}_{}", information->test_suite_name(), information->name());
}

/// UTF-8 text of @p path ('/' separators).
auto
utf8(const std::filesystem::path& path) -> std::string
{
    const std::u8string text = path.generic_u8string();
    return std::string{text.begin(), text.end()};
}

/// Tiles of 64 texels; two layers of different blocks (texels and 4 × 4 blocks).
constexpr std::uint32_t TILE = 64;

auto
formats() -> std::vector<TextureFormat>
{
    return {TextureFormat::R8G8B8A8_UNORM, TextureFormat::BC1_RGBA_UNORM_BLOCK};
}

auto
pool(std::uint32_t across,
     std::uint32_t down,
     std::uint32_t layers) -> VirtualTexturePoolDescription
{
    return VirtualTexturePoolDescription{.tile_size = TILE, .formats = formats(), .slots_across = across, .slots_down = down, .array_layers = layers};
}

/// A simulated GPU keeping buffers' and textures' contents.
auto
kept_sink(std::uint32_t frames_in_flight = 2) -> SimulatedGpuSinkDescription
{
    return SimulatedGpuSinkDescription{.frames_in_flight = frames_in_flight, .keep_buffer_contents = true, .keep_texture_contents = true};
}

/// A texture of the provider's tests, with the seed its tiles' bytes come from.
struct Streamed
{
    std::uint32_t seed = 0;
    TestVirtualTexture texture{};
    VirtualTextureView view{};
    VirtualTextureHandle handle{};
};

auto
make(std::uint32_t seed,
     std::uint32_t width,
     std::uint32_t height) -> Streamed
{
    Streamed streamed{.seed = seed, .texture = make_test_virtual_texture(seed, width, height, TILE, formats())};
    return streamed;
}

/// Parses the heads (after the textures stopped moving) and adds them to @p provider.
void
add_all(VirtualTextureProvider& provider,
        std::span<Streamed> textures)
{
    for (Streamed& streamed : textures)
    {
        const std::expected<VirtualTextureView, AssetError> view = VirtualTextureView::parse(streamed.texture.head);
        ASSERT_TRUE(view) << view.error().message;
        streamed.view = *view;
        const std::expected<VirtualTextureHandle, AssetError> handle = provider.add_texture(streamed.view);
        ASSERT_TRUE(handle) << handle.error().message;
        streamed.handle = *handle;
    }
}

/// The heads and tile data of @p textures written into a pack and mounted.
void
pack(const std::filesystem::path& path,
     std::span<const Streamed> textures,
     VirtualFilesystem& filesystem,
     MountAccess access)
{
    std::vector<TestVirtualTexture> written;
    for (const Streamed& streamed : textures)
    {
        written.push_back(streamed.texture);
    }
    write_virtual_texture_pack(path, written);
    ASSERT_TRUE(filesystem.mount({.path = utf8(path), .access = access}));
}

/// The words of page-table copy @p table as the sink holds them.
auto
words_of(const SimulatedGpuSink& sink,
         GpuBufferHandle table) -> std::vector<std::uint32_t>
{
    const std::span<const std::byte> bytes = sink.contents(table);
    std::vector<std::uint32_t> words(bytes.size() / sizeof(std::uint32_t));
    std::memcpy(words.data(), bytes.data(), words.size() * sizeof(std::uint32_t));
    return words;
}

/// The feedback entry for tile (@p x, @p y) of level @p level of @p streamed.
auto
feedback(const VirtualTextureProvider& provider,
         const Streamed& streamed,
         std::uint32_t level,
         std::uint32_t x,
         std::uint32_t y) -> VirtualTextureFeedback
{
    return make_virtual_texture_feedback(VirtualTileName{.texture = provider.information(streamed.handle)->index, .level = level, .x = x, .y = y});
}

/// Whether slot @p slot of pool @p pool_index holds tile @p tile of @p streamed, every layer: every @p stride-th byte of each
/// row of blocks and its last byte (a tile's bytes are runs of 64 named by the tile, so a sample tells tiles apart).
auto
slot_holds(const VirtualTextureProvider& provider,
           const SimulatedGpuSink& sink,
           const VirtualTexturePoolDescription& pool_description,
           std::uint32_t pool_index,
           std::uint32_t slot,
           const Streamed& streamed,
           std::uint32_t tile,
           std::uint32_t stride) -> bool
{
    const std::uint32_t stored = pool_description.tile_size + 2 * VIRTUAL_TEXTURE_BORDER;
    const std::uint32_t per_layer = pool_description.slots_across * pool_description.slots_down;
    const std::uint32_t array_layer = slot / per_layer;
    const std::uint32_t column = slot % pool_description.slots_across;
    const std::uint32_t row = (slot % per_layer) / pool_description.slots_across;
    for (std::uint32_t layer = 0; layer < pool_description.formats.size(); ++layer)
    {
        const TextureFormat format = pool_description.formats[layer];
        const std::span<const std::byte> contents = sink.contents(provider.pool_texture(pool_index, layer));
        const TextureFormatBlock block = texture_format_block(format);
        const std::uint32_t atlas_width = pool_description.slots_across * stored;
        const std::uint64_t layer_bytes = texture_level_bytes(format, atlas_width, pool_description.slots_down * stored);
        const std::uint64_t blocks_across = atlas_width / block.width;
        const std::uint32_t row_bytes = stored / block.width * block.bytes;
        if (contents.size() < layer_bytes * pool_description.array_layers)
        {
            return false;
        }
        for (std::uint32_t block_row = 0; block_row < stored / block.height; ++block_row)
        {
            const std::uint64_t at = array_layer * layer_bytes + ((std::uint64_t{row} * stored / block.height + block_row) * blocks_across + column * stored / block.width) * block.bytes;
            const auto holds = [&](std::uint32_t byte)
            {
                return contents[static_cast<std::size_t>(at + byte)] == virtual_tile_byte(streamed.seed, tile, layer, block_row * row_bytes + byte);
            };
            for (std::uint32_t byte = 0; byte < row_bytes; byte += stride)
            {
                if (!holds(byte))
                {
                    return false;
                }
            }
            if (!holds(row_bytes - 1))
            {
                return false;
            }
        }
    }
    return true;
}

/// Every page-table copy against the pool: each entry of @p streamed is valid, maps its own level or a coarser one, and its slot
/// holds the tile it names (the entry's coordinates moved to that level as the shaders move them); a slot names one tile per
/// copy (slots compared every @p stride-th byte: 1 compares them whole). The problems found (the first few reported).
auto
check_copies(const VirtualTextureProvider& provider,
             const SimulatedGpuSink& sink,
             const Streamed& streamed,
             const VirtualTexturePoolDescription& pool_description,
             std::uint32_t stride = 1) -> std::uint32_t
{
    const std::optional<VirtualTextureInformation> information = provider.information(streamed.handle);
    if (!information)
    {
        ADD_FAILURE() << "the texture is gone";
        return 1;
    }
    const VirtualTextureView& view = streamed.view;
    std::uint32_t problems = 0;
    const auto report = [&](std::string text)
    {
        if (++problems <= 5)
        {
            ADD_FAILURE() << text;
        }
    };
    for (std::uint32_t copy = 0; copy < provider.copies(); ++copy)
    {
        const std::vector<std::uint32_t> words = words_of(sink, provider.page_table(copy));
        std::map<std::uint32_t, std::uint32_t> claimed;
        for (std::uint32_t level = 0; level < view.level_count(); ++level)
        {
            const VirtualTextureLevel record = view.level(level);
            for (std::uint32_t y = 0; y < record.tiles_y; ++y)
            {
                for (std::uint32_t x = 0; x < record.tiles_x; ++x)
                {
                    const std::uint32_t page = words[information->first_entry + record.first_tile + y * record.tiles_x + x];
                    const std::uint32_t mapped = virtual_page_level(page);
                    if (!virtual_page_valid(page) || mapped < level || mapped >= view.level_count())
                    {
                        report(std::format("copy {} level {} tile ({}, {}): entry {:#x}", copy, level, x, y, page));
                        continue;
                    }
                    const std::uint32_t tile = view.tile_index(mapped,
                                                               virtual_tile_ancestor(x, level, mapped, view.width(), view.tile_size()),
                                                               virtual_tile_ancestor(y, level, mapped, view.height(), view.tile_size()));
                    const auto [found, inserted] = claimed.emplace(virtual_page_slot(page), tile);
                    if (!inserted && found->second != tile)
                    {
                        report(std::format("copy {}: slot {} named as tiles {} and {}", copy, found->first, found->second, tile));
                    }
                }
            }
        }
        for (const auto& [slot, tile] : claimed)
        {
            if (!slot_holds(provider, sink, pool_description, information->pool, slot, streamed, tile, stride))
            {
                report(std::format("copy {}: slot {} does not hold tile {}", copy, slot, tile));
            }
        }
    }
    return problems;
}

/// Whether tile (@p x, @p y) of level @p level of @p streamed is resident.
auto
resident(const VirtualTextureProvider& provider,
         const Streamed& streamed,
         std::uint32_t level,
         std::uint32_t x,
         std::uint32_t y) -> bool
{
    const std::uint32_t page = provider.page(streamed.handle, level, x, y);
    return virtual_page_valid(page) && virtual_page_level(page) == level;
}

TEST(VirtualTextureProviderTest, EntriesFeedbackAndAncestorsFollowTheirFormulas)
{
    // Feedback entries and page-table entries round trip their fields; a level's tiles and an ancestor's coordinates follow
    // the levels virtual_texture_levels() makes, clamped where a level's last tiles lie past the next level's.
    constexpr VirtualTileName TILE_NAME{.texture = 65535, .level = 12, .x = 4095, .y = 17};
    static_assert(virtual_texture_feedback_tile(make_virtual_texture_feedback(TILE_NAME)) == TILE_NAME);
    static_assert(make_virtual_texture_feedback(TILE_NAME) == VirtualTextureFeedback{.texture_level = 65535U | (12U << 16U), .tile = 4095U | (17U << 16U)});
    static_assert(virtual_page_valid(make_virtual_page(0, 0)) && !virtual_page_valid(0));
    static_assert(virtual_page_slot(make_virtual_page(VIRTUAL_PAGE_SLOT_MASK, 13)) == VIRTUAL_PAGE_SLOT_MASK);
    static_assert(virtual_page_level(make_virtual_page(VIRTUAL_PAGE_SLOT_MASK, 13)) == 13);
    // 257 texels in tiles of 64: 5, 2 (128 texels), 1 tiles; tile 4's parent is clamped to 1, its grandparent to 0.
    static_assert(virtual_level_tiles(257, 64, 0) == 5 && virtual_level_tiles(257, 64, 1) == 2 && virtual_level_tiles(257, 64, 2) == 1);
    static_assert(virtual_tile_ancestor(4, 0, 1, 257, 64) == 1 && virtual_tile_ancestor(3, 0, 1, 257, 64) == 1 && virtual_tile_ancestor(4, 0, 2, 257, 64) == 0);
    static_assert(virtual_tile_ancestor(7, 3, 3, 1U << 18U, 64) == 7);
    for (const auto& [width, height] : {std::pair{257U, 300U}, std::pair{1000U, 64U}, std::pair{4097U, 129U}, std::pair{1U << 18U, 3U}})
    {
        const std::optional<std::vector<VirtualTextureLevel>> made = virtual_texture_levels(width, height, TILE);
        ASSERT_TRUE(made) << width << " × " << height;
        const std::vector<VirtualTextureLevel>& levels = *made;
        for (std::uint32_t level = 0; level < levels.size(); ++level)
        {
            EXPECT_EQ(virtual_level_tiles(width, TILE, level), levels[level].tiles_x) << width << " level " << level;
            EXPECT_EQ(virtual_level_tiles(height, TILE, level), levels[level].tiles_y) << height << " level " << level;
            for (std::uint32_t x = 0; x < levels[level].tiles_x; x += std::max(1U, levels[level].tiles_x / 64))
            {
                for (std::uint32_t above = level; above < levels.size(); ++above)
                {
                    // Within the level above; and the texels the tile shows are within a texel of the ancestor's core.
                    const std::uint32_t ancestor = virtual_tile_ancestor(x, level, above, width, TILE);
                    ASSERT_LT(ancestor, levels[above].tiles_x);
                    const double scale = static_cast<double>(levels[above].width) / levels[level].width;
                    EXPECT_GE(x * TILE * scale - ancestor * TILE, -1.0 - 1e-9) << width << " " << level << " " << above << " " << x;
                    EXPECT_LE(std::min<double>((x + 1.0) * TILE, levels[level].width) * scale - ancestor * TILE, TILE + 1.0 + 1e-9) << width << " " << level << " " << above << " " << x;
                }
            }
        }
    }
}

TEST(VirtualTextureProviderTest, TexturesAreReadyOnceTheirTailIsInEveryCopy)
{
    // A texture's tail is read at the first update; the texture is READY once each of the three copies was written after it,
    // every entry of every copy then mapping the tail, which the pool holds byte for byte; the buffer's header and records.
    ScratchDirectory scratch{test_name()};
    std::array textures{make(1, 300, 200)};
    ThreadPoolIoBackend io{2};
    VirtualFilesystem filesystem{io};
    pack(scratch.path() / "textures.gfxpack", textures, filesystem, MountAccess::MAPPED);
    SimulatedGpuSink sink{kept_sink(3)};
    const VirtualTexturePoolDescription pool_description = pool(4, 4, 1);
    VirtualTextureProvider provider{{.filesystem = &filesystem, .sink = &sink, .pools = {pool_description}, .maximum_textures = 4, .page_table_entries = 4096}};
    EXPECT_EQ(provider.copies(), 3U);
    EXPECT_EQ(provider.pool_count(), 1U);
    EXPECT_TRUE(sink.exists(provider.pool_texture(0, 0)));
    EXPECT_TRUE(sink.exists(provider.pool_texture(0, 1)));
    EXPECT_FALSE(provider.pool_texture(0, 2));
    add_all(provider, textures);
    const Streamed& streamed = textures[0];
    std::optional<VirtualTextureInformation> information = provider.information(streamed.handle);
    ASSERT_TRUE(information);
    EXPECT_EQ(information->index, 0U);
    EXPECT_EQ(information->levels, 4U); // 300 × 200, 150 × 100, 75 × 50, 37 × 25
    EXPECT_EQ(information->tiles, 29U);
    EXPECT_EQ(information->state, VirtualTextureState::LOADING);

    provider.update(1);
    EXPECT_EQ(provider.statistics().loads_started, 1U);
    EXPECT_EQ(provider.statistics().tiles_uploaded, 1U);
    EXPECT_EQ(provider.state(streamed.handle), VirtualTextureState::LOADING) << "one copy of three written";
    provider.update(2);
    EXPECT_EQ(provider.state(streamed.handle), VirtualTextureState::LOADING);
    provider.update(3);
    EXPECT_EQ(provider.state(streamed.handle), VirtualTextureState::READY);
    EXPECT_EQ(check_copies(provider, sink, streamed, pool_description), 0U);
    for (std::uint32_t copy = 0; copy < provider.copies(); ++copy)
    {
        const std::vector<std::uint32_t> words = words_of(sink, provider.page_table(copy));
        ASSERT_EQ(words.size() * sizeof(std::uint32_t), provider.page_table_bytes());
        for (std::uint32_t entry = 0; entry < 29; ++entry)
        {
            EXPECT_EQ(virtual_page_level(words[information->first_entry + entry]), 3U) << "copy " << copy << " entry " << entry;
        }
        // Header: textures, pools, where pool records, texture records and entries begin, bias, copies.
        EXPECT_EQ(words[0], 4U);
        EXPECT_EQ(words[1], 1U);
        EXPECT_EQ(words[2], VIRTUAL_TEXTURE_TABLE_HEADER_WORDS);
        const std::uint32_t records = words[3];
        EXPECT_EQ(records, VIRTUAL_TEXTURE_TABLE_HEADER_WORDS + MAXIMUM_VIRTUAL_TEXTURE_POOLS * VIRTUAL_TEXTURE_POOL_RECORD_WORDS);
        EXPECT_EQ(words[4], records + 4 * VIRTUAL_TEXTURE_RECORD_WORDS);
        EXPECT_EQ(words[5], 0U);
        EXPECT_EQ(words[6], 3U);
        // The pool's record, the texture's record.
        const std::uint32_t pool_record = VIRTUAL_TEXTURE_TABLE_HEADER_WORDS;
        EXPECT_EQ((std::array{words[pool_record], words[pool_record + 1], words[pool_record + 2], words[pool_record + 3], words[pool_record + 4], words[pool_record + 5]}),
                  (std::array{4U, 4U, 1U, 72U, 64U, 2U}));
        for (std::uint32_t layer = 0; layer < 2; ++layer)
        {
            // Each layer's texture array, as the sink names it to shaders.
            const std::uint32_t image = words[pool_record + VIRTUAL_TEXTURE_POOL_RECORD_IMAGES_WORD + layer];
            EXPECT_NE(image, 0U) << layer;
            EXPECT_EQ(image, sink.shader_index(provider.pool_texture(0, layer))) << layer;
        }
        EXPECT_EQ(words[pool_record + VIRTUAL_TEXTURE_POOL_RECORD_IMAGES_WORD + 2], 0U);
        EXPECT_EQ((std::array{words[records], words[records + 1], words[records + 2], words[records + 3], words[records + 4], words[records + 6]}),
                  (std::array{300U, 200U, 64U, 4U, 0U, 2U}));
        EXPECT_EQ(words[records + VIRTUAL_TEXTURE_RECORD_LEVELS_WORD + 1], information->first_entry + 20);
        EXPECT_EQ(words[records + VIRTUAL_TEXTURE_RECORD_LEVELS_WORD + 3], information->first_entry + 28);
    }
    EXPECT_TRUE(std::ranges::equal(words_of(sink, provider.current_page_table()), provider.page_table_words()));
    EXPECT_EQ(provider.statistics().resident_tiles, 1U);
    EXPECT_EQ(provider.statistics().capacity_tiles, 16U);
    EXPECT_EQ(provider.usage(MemoryTier::GPU), provider.statistics().resident_bytes);
    EXPECT_EQ(provider.statistics().resident_bytes, 72U * 72U * 4U + 18U * 18U * 8U);
    EXPECT_GT(provider.usage(MemoryTier::CPU), provider.page_table_bytes());
    EXPECT_EQ(provider.residency_name(), "virtual textures");
}

TEST(VirtualTextureProviderTest, FeedbackStreamsTilesCoarseToFineIntoEveryCopy)
{
    // Every level-0 tile of a texture whose sizes clamp ancestors (257 texels across) asked for each update, read through an
    // unbuffered pack on four job threads: each copy stays valid after every update while the tiles arrive coarse to fine,
    // until every tile is resident; hits, misses, fallback levels and frames to resolve counted.
    ScratchDirectory scratch{test_name()};
    std::array textures{make(2, 257, 300)};
    ThreadPoolIoBackend io{2};
    VirtualFilesystem filesystem{io};
    pack(scratch.path() / "textures.gfxpack", textures, filesystem, MountAccess::READ);
    SimulatedGpuSink sink{kept_sink()};
    ThreadJobScheduler scheduler{4};
    const VirtualTexturePoolDescription pool_description = pool(6, 6, 1);
    VirtualTextureProvider provider{{.filesystem = &filesystem,
                                     .sink = &sink,
                                     .scheduler = &scheduler,
                                     .pools = {pool_description},
                                     .maximum_textures = 2,
                                     .page_table_entries = 1024,
                                     .loads_per_frame = 4}};
    add_all(provider, textures);
    const Streamed& streamed = textures[0];
    const VirtualTextureLevel finest = streamed.view.level(0);
    ASSERT_EQ(finest.tiles_x, 5U);
    ASSERT_EQ(streamed.view.tile_count(), 25U + 6U + 2U + 1U);
    std::vector<VirtualTextureFeedback> entries;
    std::uint64_t frame = 0;
    bool all_resident = false;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{10}; // reads take real time; updates run unpaced
    while (!all_resident && std::chrono::steady_clock::now() < deadline)
    {
        entries.clear();
        for (std::uint32_t y = 0; y < finest.tiles_y; ++y)
        {
            for (std::uint32_t x = 0; x < finest.tiles_x; ++x)
            {
                entries.push_back(feedback(provider, streamed, 0, x, y));
                entries.push_back(feedback(provider, streamed, 0, x, y)); // coverage
            }
        }
        provider.submit_feedback(entries);
        provider.update(++frame);
        if (provider.state(streamed.handle) == VirtualTextureState::READY)
        {
            ASSERT_EQ(check_copies(provider, sink, streamed, pool_description), 0U) << "frame " << frame;
        }
        all_resident = provider.information(streamed.handle)->resident_tiles == streamed.view.tile_count();
        if (frame == 1)
        {
            EXPECT_EQ(provider.statistics().feedback_entries, 50U);
            EXPECT_EQ(provider.statistics().unique_tiles, 25U);
            EXPECT_EQ(provider.statistics().misses, 25U);
        }
    }
    ASSERT_TRUE(all_resident) << "after " << frame << " updates";
    for (std::uint32_t y = 0; y < finest.tiles_y; ++y)
    {
        for (std::uint32_t x = 0; x < finest.tiles_x; ++x)
        {
            EXPECT_TRUE(resident(provider, streamed, 0, x, y)) << x << ", " << y;
        }
    }
    // Every copy converges to the CPU's words once written at its turn.
    for (std::uint32_t turn = 0; turn < provider.copies(); ++turn)
    {
        provider.submit_feedback(entries);
        provider.update(++frame);
    }
    EXPECT_EQ(check_copies(provider, sink, streamed, pool_description), 0U);
    for (std::uint32_t copy = 0; copy < provider.copies(); ++copy)
    {
        EXPECT_TRUE(std::ranges::equal(words_of(sink, provider.page_table(copy)), provider.page_table_words())) << "copy " << copy;
    }
    const VirtualTextureStatistics& statistics = provider.statistics();
    EXPECT_EQ(statistics.hits, 25U);
    EXPECT_EQ(statistics.misses, 0U);
    EXPECT_EQ(statistics.total_uploaded, 34U);
    EXPECT_EQ(statistics.total_evicted, 0U);
    EXPECT_EQ(statistics.total_failures, 0U);
    EXPECT_GT(statistics.total_misses, 0U);
    EXPECT_GT(statistics.hit_rate(), 0.0);
    EXPECT_LT(statistics.hit_rate(), 1.0);
    EXPECT_GT(statistics.fallback_levels[0], 0U);
    EXPECT_GT(statistics.fallback_levels[1] + statistics.fallback_levels[2] + statistics.fallback_levels[3], 0U);
    std::uint64_t resolved = 0;
    for (const std::uint64_t count : statistics.frames_to_resolve)
    {
        resolved += count;
    }
    EXPECT_EQ(resolved, streamed.view.tile_count()) << "every tile was demanded (the tail with the rest at the first update)";
    EXPECT_GT(statistics.resolve_percentile(1.0), 0U) << "level 0 tiles wait for their ancestors";
    EXPECT_EQ(statistics.requests, 0U);
    EXPECT_EQ(statistics.loads_in_flight, 0U);
}

TEST(VirtualTextureProviderTest, EvictionUnderASmallPoolKeepsEveryCopyValid)
{
    // Two textures share a pool of 16 slots while their feedback sweeps across tiles in 40 windows: tiles nothing finer needs
    // are evicted (least recently used first), slots reused only once every copy stopped mapping them — every copy checked
    // after every update —, and each window's tiles resident before the window moves on: within its 12 updates when tiles are
    // read on the caller's thread; on jobs, whose reads take real time while updates run unpaced, within 5 seconds.
    for (const bool jobs : {false, true})
    {
        SCOPED_TRACE(jobs ? "on jobs" : "inline");
        ScratchDirectory scratch{std::format("{}_{}", test_name(), jobs)};
        std::array textures{make(3, 257, 300), make(4, 300, 200)};
        ThreadPoolIoBackend io{2};
        VirtualFilesystem filesystem{io};
        pack(scratch.path() / "textures.gfxpack", textures, filesystem, jobs ? MountAccess::READ : MountAccess::MAPPED);
        SimulatedGpuSink sink{kept_sink()};
        ThreadJobScheduler scheduler{3};
        const VirtualTexturePoolDescription pool_description = pool(4, 2, 2);
        VirtualTextureProvider provider{{.filesystem = &filesystem,
                                         .sink = &sink,
                                         .scheduler = jobs ? &scheduler : nullptr,
                                         .pools = {pool_description},
                                         .maximum_textures = 4,
                                         .page_table_entries = 4096,
                                         .loads_per_frame = 4,
                                         .prefetch = false}};
        add_all(provider, textures);
        const Streamed& first = textures[0];
        const Streamed& second = textures[1];
        constexpr std::uint32_t WINDOWS = 40;
        constexpr std::uint32_t WINDOW = 12;
        std::uint32_t resolved_windows = 0;
        std::uint32_t largest_resident = 0;
        std::uint64_t frame = 0;
        std::vector<VirtualTextureFeedback> entries;
        std::string trace; // the window's updates, reported when it ends unresolved
        for (std::uint32_t window = 0; window < WINDOWS; ++window)
        {
            const std::uint32_t x = window * 3 % 5;
            const std::uint32_t y = window * 2 % 5;
            const std::uint32_t second_x = window % 5;
            const std::uint32_t second_y = window % 4;
            const auto resolved = [&]
            {
                return resident(provider, first, 0, x, y) && resident(provider, first, 0, (x + 1) % 5, y) && resident(provider, second, 0, second_x, second_y);
            };
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{5};
            for (std::uint32_t update = 1; ; ++update)
            {
                ++frame;
                entries.clear();
                entries.push_back(feedback(provider, first, 0, x, y));
                entries.push_back(feedback(provider, first, 0, (x + 1) % 5, y));
                entries.push_back(feedback(provider, second, 0, second_x, second_y));
                provider.submit_feedback(entries);
                provider.update(frame);
                const VirtualTextureStatistics& statistics = provider.statistics();
                largest_resident = std::max(largest_resident, statistics.resident_tiles);
                trace += std::format("  update {}: wanted {}{}{}, resident {}, loads {} (+{} started, {} uploaded, {} waiting), evicted {}, requests {}{}\n",
                                     frame,
                                     resident(provider, first, 0, x, y) ? 'R' : '-',
                                     resident(provider, first, 0, (x + 1) % 5, y) ? 'R' : '-',
                                     resident(provider, second, 0, second_x, second_y) ? 'R' : '-',
                                     statistics.resident_tiles,
                                     statistics.loads_in_flight,
                                     statistics.loads_started,
                                     statistics.tiles_uploaded,
                                     statistics.uploads_waiting,
                                     statistics.tiles_evicted,
                                     statistics.requests,
                                     statistics.pool_exhausted ? ", pool exhausted" : "");
                for (const Streamed& streamed : textures)
                {
                    if (provider.state(streamed.handle) == VirtualTextureState::READY)
                    {
                        ASSERT_EQ(check_copies(provider, sink, streamed, pool_description, 17), 0U) << "frame " << frame;
                    }
                }
                if (update >= WINDOW && (resolved() || !jobs || std::chrono::steady_clock::now() > deadline))
                {
                    break;
                }
            }
            if (resolved())
            {
                ++resolved_windows;
            }
            else
            {
                ADD_FAILURE() << "window " << window << " unresolved (its last updates):\n"
                              << (trace.size() > 6000 ? trace.substr(trace.size() - 6000) : trace);
            }
            trace.clear();
        }
        EXPECT_EQ(resolved_windows, WINDOWS);
        EXPECT_LE(largest_resident, 16U);
        EXPECT_GT(provider.statistics().total_evicted, 20U);
        EXPECT_EQ(provider.statistics().total_failures, 0U);
        EXPECT_EQ(sink.statistics().misuses, 0U);
    }
}

TEST(VirtualTextureProviderTest, DamagedTilesAreRetriedThenGivenUp)
{
    // A damaged level-0 tile fails its checksum when read, is read again VIRTUAL_TEXTURE_RETRY_FRAMES later, and given up after
    // VIRTUAL_TEXTURE_MAXIMUM_FAILURES failures, its entry mapping its parent all along; a texture whose tail is damaged
    // becomes TAIL_FAILED and its feedback is ignored.
    ScratchDirectory scratch{test_name()};
    std::array textures{make(5, 300, 200), make(6, 300, 200)};
    const auto damage = [](Streamed& streamed, std::uint32_t level, std::uint32_t x, std::uint32_t y, std::uint32_t layer)
    {
        const VirtualTextureView view = *VirtualTextureView::parse(streamed.texture.head);
        const VirtualTextureTile tile = view.tile(view.tile_index(level, x, y), layer);
        streamed.texture.data[static_cast<std::size_t>(tile.offset + tile.stored / 2)] ^= std::byte{0x5A};
    };
    damage(textures[0], 0, 1, 1, 1);
    damage(textures[1], 3, 0, 0, 0);
    ThreadPoolIoBackend io{2};
    VirtualFilesystem filesystem{io};
    pack(scratch.path() / "textures.gfxpack", textures, filesystem, MountAccess::MAPPED);
    SimulatedGpuSink sink{kept_sink()};
    const VirtualTexturePoolDescription pool_description = pool(4, 4, 1);
    VirtualTextureProvider provider{{.filesystem = &filesystem, .sink = &sink, .pools = {pool_description}, .maximum_textures = 2, .page_table_entries = 4096, .prefetch = false}};
    add_all(provider, textures);
    std::uint64_t failures = 0;
    for (std::uint64_t frame = 1; frame <= 4 * VIRTUAL_TEXTURE_RETRY_FRAMES; ++frame)
    {
        const std::array entries{feedback(provider, textures[0], 0, 1, 1), feedback(provider, textures[1], 0, 0, 0)};
        provider.submit_feedback(entries);
        provider.update(frame);
        failures += provider.statistics().load_failures;
        if (provider.state(textures[0].handle) == VirtualTextureState::READY)
        {
            ASSERT_EQ(check_copies(provider, sink, textures[0], pool_description, 17), 0U) << "frame " << frame;
        }
    }
    EXPECT_EQ(failures, 2U * VIRTUAL_TEXTURE_MAXIMUM_FAILURES);
    EXPECT_EQ(provider.statistics().total_failures, 2U * VIRTUAL_TEXTURE_MAXIMUM_FAILURES);
    EXPECT_EQ(provider.state(textures[0].handle), VirtualTextureState::READY);
    EXPECT_EQ(provider.state(textures[1].handle), VirtualTextureState::TAIL_FAILED);
    EXPECT_FALSE(resident(provider, textures[0], 0, 1, 1));
    EXPECT_TRUE(resident(provider, textures[0], 1, 0, 0)) << "its parent, demanded with it";
    EXPECT_EQ(virtual_page_level(provider.page(textures[0].handle, 0, 1, 1)), 1U);
    EXPECT_EQ(provider.information(textures[1].handle)->resident_tiles, 0U);
    EXPECT_EQ(provider.statistics().requests, 0U) << "given up, not tracked";
}

TEST(VirtualTextureProviderTest, RemovedTexturesGiveBackTheirSlotsIndicesAndEntries)
{
    // A removed texture's tiles are evicted at once and its record cleared; its index and entries are reused only once every
    // copy was written after the removal (a texture added before that gets others); feedback naming it is dropped; the other
    // texture stays valid throughout.
    ScratchDirectory scratch{test_name()};
    std::array textures{make(7, 300, 200), make(8, 300, 200), make(9, 300, 200), make(10, 300, 200)};
    ThreadPoolIoBackend io{2};
    VirtualFilesystem filesystem{io};
    pack(scratch.path() / "textures.gfxpack", textures, filesystem, MountAccess::MAPPED);
    SimulatedGpuSink sink{kept_sink()};
    const VirtualTexturePoolDescription pool_description = pool(8, 8, 1);
    VirtualTextureProvider provider{{.filesystem = &filesystem, .sink = &sink, .pools = {pool_description}, .maximum_textures = 4, .page_table_entries = 4096}};
    add_all(provider, std::span{textures}.first(2));
    Streamed& removed = textures[0];
    const Streamed& kept = textures[1];
    std::uint64_t frame = 0;
    while (frame < 10)
    {
        std::vector<VirtualTextureFeedback> entries;
        for (std::uint32_t y = 0; y < 4; ++y)
        {
            for (std::uint32_t x = 0; x < 5; ++x)
            {
                entries.push_back(feedback(provider, removed, 0, x, y));
                entries.push_back(feedback(provider, kept, 0, x, y));
            }
        }
        provider.submit_feedback(entries);
        provider.update(++frame);
    }
    const VirtualTextureInformation before = *provider.information(removed.handle);
    ASSERT_EQ(before.resident_tiles, 29U);
    ASSERT_EQ(provider.statistics().resident_tiles, 58U);

    const VirtualTextureFeedback stale = feedback(provider, removed, 0, 0, 0);
    provider.remove_texture(removed.handle);
    provider.remove_texture(removed.handle); // stale: ignored
    EXPECT_FALSE(provider.information(removed.handle));
    EXPECT_EQ(provider.state(removed.handle), VirtualTextureState::LOADING);
    const std::uint32_t record = provider.page_table_words()[3] + before.index * VIRTUAL_TEXTURE_RECORD_WORDS;
    EXPECT_TRUE(std::ranges::all_of(provider.page_table_words().subspan(record, VIRTUAL_TEXTURE_RECORD_WORDS), [](std::uint32_t word) { return word == 0; }));

    // Added before every copy was written: another index and other entries.
    std::expected<VirtualTextureView, AssetError> view = VirtualTextureView::parse(textures[2].texture.head);
    textures[2].view = *view;
    textures[2].handle = *provider.add_texture(textures[2].view);
    EXPECT_NE(provider.information(textures[2].handle)->index, before.index);
    EXPECT_NE(provider.information(textures[2].handle)->first_entry, before.first_entry);
    provider.submit_feedback(std::span{&stale, 1});
    provider.update(++frame);
    EXPECT_EQ(provider.statistics().feedback_dropped, 1U);
    EXPECT_EQ(provider.statistics().resident_tiles, 29U + 1U) << "the kept texture's tiles and the new tail";
    for (std::uint32_t turn = 0; turn < provider.copies(); ++turn)
    {
        provider.update(++frame);
        ASSERT_EQ(check_copies(provider, sink, kept, pool_description), 0U);
    }

    // After every copy: the index and the entries again.
    view = VirtualTextureView::parse(textures[3].texture.head);
    textures[3].view = *view;
    textures[3].handle = *provider.add_texture(textures[3].view);
    EXPECT_EQ(provider.information(textures[3].handle)->index, before.index);
    EXPECT_EQ(provider.information(textures[3].handle)->first_entry, before.first_entry);
    for (std::uint32_t turn = 0; turn < 4; ++turn)
    {
        provider.update(++frame);
    }
    for (const std::size_t index : {1U, 2U, 3U})
    {
        EXPECT_EQ(provider.state(textures[index].handle), VirtualTextureState::READY);
        EXPECT_EQ(check_copies(provider, sink, textures[index], pool_description), 0U) << index;
    }
    EXPECT_EQ(sink.statistics().misuses, 0U);
}

TEST(VirtualTextureProviderTest, ShrinkingEvictsRaisesTheBiasAndRelaxes)
{
    // Under a governor's GPU budget below what the tiles take, the provider evicts tiles unused for a few updates, keeps its
    // pool at that size and raises the mip bias (the header of every copy then says so); VIRTUAL_TEXTURE_RELAX_FRAMES updates
    // without pressure later the bias is back to 0 and the pool grows again.
    ScratchDirectory scratch{test_name()};
    std::array textures{make(11, 300, 200)};
    ThreadPoolIoBackend io{2};
    VirtualFilesystem filesystem{io};
    pack(scratch.path() / "textures.gfxpack", textures, filesystem, MountAccess::MAPPED);
    SimulatedGpuSink sink{kept_sink()};
    const VirtualTexturePoolDescription pool_description = pool(8, 8, 1);
    VirtualTextureProvider provider{{.filesystem = &filesystem, .sink = &sink, .pools = {pool_description}, .maximum_textures = 1, .page_table_entries = 64}};
    add_all(provider, textures);
    const Streamed& streamed = textures[0];
    std::uint64_t frame = 0;
    std::vector<VirtualTextureFeedback> entries;
    for (std::uint32_t y = 0; y < 4; ++y)
    {
        for (std::uint32_t x = 0; x < 5; ++x)
        {
            entries.push_back(feedback(provider, streamed, 0, x, y));
        }
    }
    for (std::uint32_t round = 0; round < 6; ++round)
    {
        provider.submit_feedback(entries);
        provider.update(++frame);
    }
    ASSERT_EQ(provider.statistics().resident_tiles, 29U);
    const std::uint64_t full = provider.usage(MemoryTier::GPU);

    // Within the protection window nothing goes; past it, the least recently used leaves.
    ResidencyGovernor governor{{.gpu_budget = full / 2}};
    governor.add(provider);
    ResidencyReport report = governor.update();
    EXPECT_EQ(report.tier(MemoryTier::GPU).pressure, ResidencyPressure::CRITICAL);
    EXPECT_EQ(report.tier(MemoryTier::GPU).freed, 0U);
    EXPECT_EQ(provider.mip_bias(), 1U);
    for (std::uint32_t round = 0; round < VIRTUAL_TEXTURE_PROTECTED_FRAMES; ++round)
    {
        provider.update(++frame);
    }
    report = governor.update();
    EXPECT_GT(report.tier(MemoryTier::GPU).freed, 0U);
    EXPECT_LE(provider.usage(MemoryTier::GPU), full / 2);
    EXPECT_EQ(provider.mip_bias(), 2U);
    const std::uint32_t shrunk = provider.statistics().capacity_tiles;
    EXPECT_EQ(shrunk, provider.statistics().resident_tiles) << "the pool kept at what it holds";
    EXPECT_LT(shrunk, 29U);
    for (std::uint32_t turn = 0; turn < provider.copies(); ++turn)
    {
        provider.update(++frame);
    }
    EXPECT_EQ(check_copies(provider, sink, streamed, pool_description), 0U);
    for (std::uint32_t copy = 0; copy < provider.copies(); ++copy)
    {
        EXPECT_EQ(words_of(sink, provider.page_table(copy))[5], 2U) << "copy " << copy;
    }

    // Asked again within the budget: tiles come back only up to the shrunk pool.
    for (std::uint32_t round = 0; round < 10; ++round)
    {
        provider.submit_feedback(entries);
        provider.update(++frame);
        EXPECT_LE(provider.statistics().resident_tiles, shrunk);
    }

    // No pressure for a while: the bias goes down one step per period and the pool grows back.
    governor.remove(provider);
    for (std::uint32_t round = 0; round < 2 * VIRTUAL_TEXTURE_RELAX_FRAMES; ++round)
    {
        provider.submit_feedback(entries);
        provider.update(++frame);
    }
    EXPECT_EQ(provider.mip_bias(), 0U);
    EXPECT_GT(provider.statistics().capacity_tiles, shrunk);
    EXPECT_EQ(words_of(sink, provider.current_page_table())[5], 0U);
    EXPECT_EQ(check_copies(provider, sink, streamed, pool_description), 0U);
}

TEST(VirtualTextureProviderTest, TexturesAndDescriptionsTheProviderCannotUseAreRefused)
{
    ScratchDirectory scratch{test_name()};
    ThreadPoolIoBackend io{2};
    VirtualFilesystem filesystem{io};
    SimulatedGpuSink sink{kept_sink()};

    // Descriptions.
    const auto refused = [&](VirtualTextureProviderDescription description, std::string_view why)
    {
        EXPECT_THROW(static_cast<void>(VirtualTextureProvider{std::move(description)}), AssetManagerError) << why;
    };
    refused({.sink = &sink, .pools = {pool(1, 1, 1)}}, "no filesystem");
    refused({.filesystem = &filesystem, .pools = {pool(1, 1, 1)}}, "no sink");
    refused({.filesystem = &filesystem, .sink = &sink}, "no pool");
    refused({.filesystem = &filesystem, .sink = &sink, .pools = std::vector(MAXIMUM_VIRTUAL_TEXTURE_POOLS + 1, pool(1, 1, 1))}, "too many pools");
    refused({.filesystem = &filesystem, .sink = &sink, .pools = {VirtualTexturePoolDescription{.tile_size = 100, .formats = formats()}}}, "tile size");
    refused({.filesystem = &filesystem, .sink = &sink, .pools = {VirtualTexturePoolDescription{.formats = {}}}}, "no format");
    refused({.filesystem = &filesystem, .sink = &sink, .pools = {VirtualTexturePoolDescription{.formats = {TextureFormat::UNDEFINED}}}}, "format");
    refused({.filesystem = &filesystem, .sink = &sink, .pools = {pool(0, 1, 1)}}, "no slots");
    refused({.filesystem = &filesystem, .sink = &sink, .pools = {pool(1, 1, 1)}, .maximum_textures = 0}, "no textures");
    refused({.filesystem = &filesystem, .sink = &sink, .pools = {pool(1, 1, 1)}, .demand_decay = 1.5F}, "decay");
    // 340 KiB: a 288 × 288 RGBA8 layer (324 KiB) fits, not with its BC1 layer; a 72 × 72 pool fits, not 4 MiB page tables.
    SimulatedGpuSink small{SimulatedGpuSinkDescription{.memory_bytes = 340 * 1024}};
    refused({.filesystem = &filesystem, .sink = &small, .pools = {pool(4, 4, 1)}}, "the sink cannot make the pool's second layer");
    small.begin_frame(1);
    refused({.filesystem = &filesystem, .sink = &small, .pools = {pool(1, 1, 1)}}, "the sink cannot make the page tables");
    for (std::uint64_t frame = 2; frame <= 4; ++frame)
    {
        small.begin_frame(frame);
    }
    EXPECT_EQ(small.statistics().textures_created, 3U);
    EXPECT_EQ(small.statistics().creation_failures, 2U);
    EXPECT_EQ(small.statistics().live_textures + small.statistics().live_buffers, 0U) << "what was made is destroyed";

    // Textures (the third's tiles are not compressed, so its pack's zstd shrinks its tile data).
    std::array textures{make(12, 300, 200), make(13, 300, 200), make(14, 300, 200)};
    textures[1].texture = make_test_virtual_texture(13, 300, 200, TILE, {TextureFormat::R8G8B8A8_UNORM});
    textures[2].texture = make_test_virtual_texture(14, 300, 200, TILE, formats(), CompressionKind::NONE);
    write_virtual_texture_pack(scratch.path() / "plain.gfxpack", std::span{&textures[0].texture, 1});
    write_virtual_texture_pack(scratch.path() / "compressed.gfxpack", std::span{&textures[2].texture, 1}, CompressionKind::ZSTD);
    TestVirtualTexture headless = make_test_virtual_texture(15, 300, 200, TILE, formats());
    write_virtual_texture_pack(scratch.path() / "headless.gfxpack", std::span{&headless, 1}, CompressionKind::NONE, true);
    for (const char* name : {"plain.gfxpack", "compressed.gfxpack", "headless.gfxpack"})
    {
        ASSERT_TRUE(filesystem.mount({.path = utf8(scratch.path() / name), .access = MountAccess::MAPPED}));
    }
    VirtualTextureProvider provider{{.filesystem = &filesystem, .sink = &sink, .pools = {pool(4, 4, 1)}, .maximum_textures = 1, .page_table_entries = 64}};
    const auto add = [&](const TestVirtualTexture& texture) { return provider.add_texture(*VirtualTextureView::parse(texture.head)); };
    EXPECT_EQ(provider.add_texture(VirtualTextureView{}).error().code, AssetErrorCode::CORRUPT);
    EXPECT_EQ(add(textures[1].texture).error().code, AssetErrorCode::WRONG_TYPE) << "one layer: no pool";
    EXPECT_EQ(add(headless).error().code, AssetErrorCode::NOT_FOUND) << "no tile data";
    EXPECT_EQ(add(textures[2].texture).error().code, AssetErrorCode::CORRUPT) << "tile data compressed in its pack";
    ASSERT_TRUE(add(textures[0].texture));
    EXPECT_EQ(add(textures[0].texture).error().code, AssetErrorCode::LIMIT_EXCEEDED) << "maximum_textures";
    VirtualTextureProvider cramped{{.filesystem = &filesystem, .sink = &sink, .pools = {pool(4, 4, 1)}, .maximum_textures = 2, .page_table_entries = 28}};
    EXPECT_EQ(cramped.add_texture(*VirtualTextureView::parse(textures[0].texture.head)).error().code, AssetErrorCode::LIMIT_EXCEEDED) << "29 entries";
    const VirtualTextureFeedback nothing = make_virtual_texture_feedback(VirtualTileName{.texture = 1, .level = 0, .x = 0, .y = 0});
    const VirtualTextureFeedback outside = make_virtual_texture_feedback(VirtualTileName{.texture = 0, .level = 0, .x = 5, .y = 0});
    const VirtualTextureFeedback too_fine = make_virtual_texture_feedback(VirtualTileName{.texture = 0, .level = 9, .x = 0, .y = 0});
    provider.submit_feedback(std::array{nothing, outside, too_fine});
    provider.update(1);
    EXPECT_EQ(provider.statistics().feedback_entries, 3U);
    EXPECT_EQ(provider.statistics().feedback_dropped, 3U);
    EXPECT_EQ(provider.statistics().unique_tiles, 0U);
}

TEST(VirtualTextureProviderTest, SinksSharedWithTheAssetManagerKeepTheirFences)
{
    // A sink begins a frame once (a second begin_frame() of that frame keeps its staging), submitted() follows every user's
    // submissions; an AssetManager uploading meshes and a provider streaming tiles through one sink both finish, and the
    // manager sees no broken fence contract.
    {
        SimulatedGpuSink sink{SimulatedGpuSinkDescription{.staging_bytes_per_frame = 1000}};
        sink.begin_frame(1);
        ASSERT_TRUE(sink.allocate_staging(700, 16));
        sink.begin_frame(1);
        EXPECT_FALSE(sink.allocate_staging(700, 16)) << "the frame's staging is still in use";
        EXPECT_EQ(sink.submitted().value, 0U);
        NullGpuSink null;
        null.begin_frame(1);
        EXPECT_EQ(null.submitted().value, 0U);
    }
    ScratchDirectory scratch{test_name()};
    std::array textures{make(16, 300, 200)};
    ThreadPoolIoBackend io{2};
    VirtualFilesystem filesystem{io};
    pack(scratch.path() / "textures.gfxpack", textures, filesystem, MountAccess::MAPPED);
    SimulatedGpuSink sink{SimulatedGpuSinkDescription{.fence_latency_frames = 2, .keep_buffer_contents = true, .keep_texture_contents = true}};
    MemoryLogSink log{256};
    LogSink& previous = log_sink();
    set_log_sink(&log);
    MemoryAssetSource source;
    for (std::uint64_t number = 0; number < 8; ++number)
    {
        gfx::tests::add_mesh(source, number, 3000);
    }
    AssetManager manager{AssetManagerDescription{.source = &source, .gpu = &sink}};
    manager.register_type<gfx::tests::TestMesh>();
    std::vector<AssetReference<gfx::tests::TestMesh>> meshes;
    for (std::uint64_t number = 0; number < 8; ++number)
    {
        meshes.push_back(manager.request<gfx::tests::TestMesh>(guid(number)));
    }
    const VirtualTexturePoolDescription pool_description = pool(4, 4, 1);
    VirtualTextureProvider provider{{.filesystem = &filesystem, .sink = &sink, .pools = {pool_description}, .maximum_textures = 1, .page_table_entries = 64}};
    add_all(provider, textures);
    std::uint64_t frame = 0;
    std::uint64_t submissions = 0;
    const auto all_ready = [&] { return std::ranges::all_of(meshes, [&](const auto& mesh) { return manager.state(mesh) == AssetState::READY; }); };
    while ((!all_ready() || provider.state(textures[0].handle) != VirtualTextureState::READY) && frame < 1000)
    {
        ++frame;
        const std::uint64_t before = sink.submitted().value;
        provider.submit_feedback(std::array{feedback(provider, textures[0], 0, static_cast<std::uint32_t>(frame % 5), static_cast<std::uint32_t>(frame % 4))});
        provider.update(frame);
        manager.pump(frame);
        submissions += sink.submitted().value - before;
    }
    set_log_sink(&previous);
    ASSERT_TRUE(all_ready());
    for (std::uint64_t number = 0; number < 8; ++number)
    {
        EXPECT_TRUE(gfx::tests::mesh_matches(manager.get(meshes[number]), number, 3000));
    }
    EXPECT_EQ(provider.state(textures[0].handle), VirtualTextureState::READY);
    EXPECT_EQ(submissions, sink.statistics().submissions);
    for (const StoredLogRecord& record : log.records())
    {
        EXPECT_NE(record.severity, LogSeverity::CRITICAL) << record.text;
    }
    EXPECT_EQ(check_copies(provider, sink, textures[0], pool_description), 0U);
}

} // namespace
