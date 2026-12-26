#pragma once
// The runtime virtual texture tests' support (runtime_texture_gpu_test.cpp, allocation_test.cpp): a procedural content (shaders/
// runtime_tiles.comp computes the same texels), its CPU sampling (gfx/renderer/virtual_texture.glsl's operations on every level), and
// the tile producer declaring the shader's pass. Include after renderer_test_support.hpp.

import gfx.tests.renderer_shaders;

namespace gfx::tests::renderer_runtime
{

using namespace gfx::tests::renderer_gpu;

/// Words of a tile's record for the producer's shader.
inline constexpr std::uint32_t TILE_WORDS = 12;

/// A painted rectangle of level-0 texels: [x0, x1) × [y0, y1) (empty by default).
struct Paint
{
    std::int32_t x0 = 0;
    std::int32_t y0 = 0;
    std::int32_t x1 = 0;
    std::int32_t y1 = 0;
};

/// shaders/runtime_tiles.comp's content_hash().
[[nodiscard]] constexpr auto
content_hash(std::uint32_t x,
             std::uint32_t y,
             std::uint32_t level,
             std::uint32_t seed) noexcept -> std::uint32_t
{
    std::uint32_t h = (x * 0x8DA6B343U) ^ (y * 0xD8163841U) ^ (level * 0xCB1AB31FU) ^ seed;
    h ^= h >> 16U;
    h *= 0x7FEB352DU;
    h ^= h >> 15U;
    h *= 0x846CA68BU;
    h ^= h >> 16U;
    return h;
}

/// A procedural texture: its size, address mode, seeds and painted rectangle.
struct Content
{
    std::uint32_t width = 1024;
    std::uint32_t height = 1024;
    std::uint32_t tile_size = 64;
    bool wrap = true;
    std::uint32_t seed = 1;
    std::uint32_t painted_seed = 2;
    Paint paint{};

    [[nodiscard]] auto levels() const noexcept -> std::uint32_t
    {
        for (std::uint32_t level = 0;; ++level)
        {
            const std::uint32_t across = (level_width(level) + tile_size - 1) / tile_size;
            const std::uint32_t down = (level_height(level) + tile_size - 1) / tile_size;
            if (across == 1 && down == 1)
            {
                return level + 1;
            }
        }
    }

    [[nodiscard]] auto level_width(std::uint32_t level) const noexcept -> std::uint32_t
    {
        return std::max(1U, width >> level);
    }

    [[nodiscard]] auto level_height(std::uint32_t level) const noexcept -> std::uint32_t
    {
        return std::max(1U, height >> level);
    }

    /// Channel @p channel of level @p level's texel (x, y) through the address mode, in [0, 1].
    [[nodiscard]] auto texel(std::uint32_t level,
                             std::int64_t x,
                             std::int64_t y,
                             std::uint32_t channel) const noexcept -> double
    {
        const std::int64_t w = level_width(level);
        const std::int64_t h = level_height(level);
        x = wrap ? ((x % w) + w) % w : std::clamp<std::int64_t>(x, 0, w - 1);
        y = wrap ? ((y % h) + h) % h : std::clamp<std::int64_t>(y, 0, h - 1);
        const std::int64_t scaled_x = x << level;
        const std::int64_t scaled_y = y << level;
        const bool painted = scaled_x >= paint.x0 && scaled_x < paint.x1 && scaled_y >= paint.y0 && scaled_y < paint.y1;
        const std::uint32_t hash = content_hash(static_cast<std::uint32_t>(x), static_cast<std::uint32_t>(y), level, painted ? painted_seed : seed);
        return channel == 3 ? 1.0 : static_cast<double>((hash >> (8 * channel)) & 0xFFU) / 255.0;
    }

    /// Level @p level bilinear at (@p u, @p v).
    [[nodiscard]] auto bilinear(std::uint32_t level,
                                double u,
                                double v) const noexcept -> std::array<double, 4>
    {
        if (wrap)
        {
            u -= std::floor(u);
            v -= std::floor(v);
        }
        else
        {
            u = std::clamp(u, 0.0, 1.0);
            v = std::clamp(v, 0.0, 1.0);
        }
        const double x = u * level_width(level) - 0.5;
        const double y = v * level_height(level) - 0.5;
        const double left = std::floor(x);
        const double top = std::floor(y);
        const double fx = x - left;
        const double fy = y - top;
        const auto column = static_cast<std::int64_t>(left);
        const auto row = static_cast<std::int64_t>(top);
        std::array<double, 4> color{};
        for (std::uint32_t channel = 0; channel < 4; ++channel)
        {
            const double upper = texel(level, column, row, channel) * (1 - fx) + texel(level, column + 1, row, channel) * fx;
            const double lower = texel(level, column, row + 1, channel) * (1 - fx) + texel(level, column + 1, row + 1, channel) * fx;
            color[channel] = upper * (1 - fy) + lower * fy;
        }
        return color;
    }

    /// virtual_texture_trilinear() with every tile resident.
    [[nodiscard]] auto trilinear(double u,
                                 double v,
                                 double lod) const noexcept -> std::array<double, 4>
    {
        const std::uint32_t count = levels();
        const double clamped = std::max(lod, 0.0);
        const auto finer = static_cast<std::uint32_t>(std::floor(clamped));
        const double blend = clamped - std::floor(clamped);
        const std::array<double, 4> first = bilinear(std::min(finer, count - 1), u, v);
        if (blend == 0.0 || finer + 1 >= count)
        {
            return first;
        }
        const std::array<double, 4> second = bilinear(finer + 1, u, v);
        std::array<double, 4> mixed{};
        for (std::size_t channel = 0; channel < 4; ++channel)
        {
            mixed[channel] = first[channel] + (second[channel] - first[channel]) * blend;
        }
        return mixed;
    }

    /// virtual_texture_sample(): the footprint's anisotropic samples averaged; @p taken receives their count.
    [[nodiscard]] auto sample(std::array<double, 2> uv,
                              std::array<double, 2> uv_dx,
                              std::array<double, 2> uv_dy,
                              std::uint32_t* taken = nullptr) const noexcept -> std::array<double, 4>
    {
        const std::array<double, 2> dx{uv_dx[0] * width, uv_dx[1] * height};
        const std::array<double, 2> dy{uv_dy[0] * width, uv_dy[1] * height};
        const double length_x = dx[0] * dx[0] + dx[1] * dx[1];
        const double length_y = dy[0] * dy[0] + dy[1] * dy[1];
        const std::array<double, 2> major = length_x >= length_y ? uv_dx : uv_dy;
        const double major_length = std::sqrt(std::max(length_x, length_y));
        const double minor_length = std::sqrt(std::min(length_x, length_y));
        const double samples = std::clamp(std::ceil(major_length / std::max(minor_length, 1.0e-10) - RENDERER_ANISOTROPY_TOLERANCE_256THS / 256.0), 1.0, double{RENDERER_MAXIMUM_ANISOTROPY});
        const double lod = std::log2(std::max(major_length / samples, 1.0e-10));
        if (taken != nullptr)
        {
            *taken = static_cast<std::uint32_t>(samples);
        }
        std::array<double, 4> sum{};
        for (std::uint32_t index = 0; index < static_cast<std::uint32_t>(samples); ++index)
        {
            const double along = (index + 0.5) / samples - 0.5;
            const std::array<double, 4> one = trilinear(uv[0] + major[0] * along, uv[1] + major[1] * along, lod);
            for (std::size_t channel = 0; channel < 4; ++channel)
            {
                sum[channel] += one[channel] / samples;
            }
        }
        return sum;
    }
};

/// Renders a Content's tiles with shaders/runtime_tiles.comp: a host pass writing the tiles' records, a compute pass writing the pool.
class TestProducer final : public RuntimeTileProducer
{
public:
    TestProducer(Device& device,
                 const Content& content,
                 std::uint32_t maximum_tiles = 64)
        : m_content{&content}
        , m_maximum_tiles{maximum_tiles}
    {
        m_module = device.create_shader_module(gfx::tests::renderer_shaders::runtime_tiles_comp);
        m_pipeline = device.create_compute_pipeline({.shader = m_module->handle(), .debug_name = "test: runtime tiles"});
        m_records.reserve(std::size_t{maximum_tiles} * TILE_WORDS);
        m_last.reserve(maximum_tiles);
    }

    /// The content the next tiles are rendered from (the painted rectangle may change between frames).
    void set_content(const Content& content) noexcept
    {
        m_content = &content;
    }

    auto produce(RenderGraph& graph,
                 std::span<const RuntimeTile> tiles,
                 const RuntimeTexturePool& pool) -> GraphTexture override
    {
        // The tiles' records, kept until the host pass copies them (one frame is declared at a time).
        EXPECT_LE(tiles.size(), m_maximum_tiles);
        EXPECT_TRUE(pool.storage.is_valid());
        m_records.clear();
        m_last.clear();
        for (const RuntimeTile& tile : tiles)
        {
            EXPECT_EQ(tile.stored_size, m_content->tile_size + 2 * RENDERER_VIRTUAL_TEXTURE_BORDER);
            EXPECT_EQ(tile.wrap, m_content->wrap);
            m_records.insert(m_records.end(), {tile.level, static_cast<std::uint32_t>(tile.first_x), static_cast<std::uint32_t>(tile.first_y), tile.level_width,
                                               tile.level_height, static_cast<std::uint32_t>(tile.pool_offset.x),
                                               static_cast<std::uint32_t>(tile.pool_offset.y), tile.pool_layer, tile.stored_size, tile.wrap ? 1U : 0U, 0U, 0U});
            if (m_last.size() < m_last.capacity())
            {
                m_last.push_back(tile);
            }
        }
        m_produced += tiles.size();
        struct Upload
        {
            GraphBuffer records{};
        };
        const Upload& uploaded = graph.add_host_pass<Upload>(
            "test: runtime tile records",
            [&](PassBuilder& pass, Upload& data)
            {
                data.records = pass.write(pass.create_buffer({.size = std::uint64_t{m_maximum_tiles} * TILE_WORDS * 4, .location = MemoryLocation::HOST_UPLOAD,
                                                              .debug_name = "test: runtime tile records"}),
                                          ResourceState::HOST_WRITE);
            },
            [this](const Upload& data, PassContext& context)
            { std::memcpy(context.mapped_memory(data.records).data(), m_records.data(), m_records.size() * 4); });
        struct Render
        {
            GraphBuffer records{};
            GraphTexture pool{};
            std::uint32_t storage{0};
            std::uint32_t count{0};
            std::uint32_t stored{0};
            Content content{};
        };
        const Render& rendered = graph.add_compute_pass<Render>(
            "test: runtime tiles",
            [&](PassBuilder& pass, Render& data)
            {
                data.records = uploaded.records;
                pass.read(uploaded.records, ResourceState::COMPUTE_SHADER_STORAGE_READ);
                data.pool = pass.read_write(pool.texture, ResourceState::COMPUTE_SHADER_STORAGE_READ_WRITE, TextureRange::all());
                data.storage = pool.storage.value();
                data.count = static_cast<std::uint32_t>(tiles.size());
                data.stored = tiles.empty() ? 0 : tiles.front().stored_size;
                data.content = *m_content;
            },
            [this](const Render& data, PassContext& context, ComputeRecorder& recorder)
            {
                struct Push
                {
                    std::uint32_t pool{0};
                    std::uint32_t records{0};
                    std::uint32_t seed{0};
                    std::uint32_t painted_seed{0};
                    std::int32_t paint_x0{0};
                    std::int32_t paint_y0{0};
                    std::int32_t paint_x1{0};
                    std::int32_t paint_y1{0};
                };
                recorder.bind_pipeline(m_pipeline->handle());
                recorder.push_constants(Push{.pool = data.storage,
                                             .records = context.storage_index(data.records).value(),
                                             .seed = data.content.seed,
                                             .painted_seed = data.content.painted_seed,
                                             .paint_x0 = data.content.paint.x0,
                                             .paint_y0 = data.content.paint.y0,
                                             .paint_x1 = data.content.paint.x1,
                                             .paint_y1 = data.content.paint.y1});
                recorder.dispatch((data.stored + 7) / 8, (data.stored + 7) / 8, data.count);
            });
        return rendered.pool;
    }

    /// Tiles rendered in all.
    [[nodiscard]] auto produced() const noexcept -> std::uint64_t
    {
        return m_produced;
    }

    /// The last frame's tiles (the first maximum_tiles).
    [[nodiscard]] auto last() const noexcept -> std::span<const RuntimeTile>
    {
        return m_last;
    }

private:
    const Content* m_content;
    std::uint32_t m_maximum_tiles;
    std::unique_ptr<ShaderModule> m_module{};
    std::unique_ptr<ComputePipeline> m_pipeline{};
    std::vector<std::uint32_t> m_records{};
    std::vector<RuntimeTile> m_last{};
    std::uint64_t m_produced{0};
};

} // namespace gfx::tests::renderer_runtime
