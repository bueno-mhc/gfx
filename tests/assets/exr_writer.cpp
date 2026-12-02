// EXR files for the tests: OpenEXR's writers (scanlines or tiles) into memory. See exr_writer.hpp.
#include "exr_writer.hpp"

#include <cstdint>
#include <cstring>
#include <exception>
#include <string>
#include <vector>

#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wconversion"
#pragma GCC diagnostic ignored "-Wsign-conversion"
#pragma GCC diagnostic ignored "-Wshadow"
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
#endif
#include <half.h>
#include <ImfChannelList.h>
#include <ImfFrameBuffer.h>
#include <ImfHeader.h>
#include <ImfIO.h>
#include <ImfOutputFile.h>
#include <ImfTiledOutputFile.h>
#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

namespace
{

/// Bytes written into a vector.
class MemoryOutput final : public Imf::OStream
{
public:
    MemoryOutput()
        : Imf::OStream("memory")
    {
    }

    void write(const char characters[],
               int count) override
    {
        if (m_position + static_cast<std::size_t>(count) > m_bytes.size())
        {
            m_bytes.resize(m_position + static_cast<std::size_t>(count));
        }
        std::memcpy(m_bytes.data() + m_position, characters, static_cast<std::size_t>(count));
        m_position += static_cast<std::size_t>(count);
    }

    auto tellp() -> std::uint64_t override
    {
        return m_position;
    }

    void seekp(std::uint64_t position) override
    {
        m_position = static_cast<std::size_t>(position);
    }

    std::vector<char> m_bytes;
    std::size_t m_position = 0;
};

} // namespace

int
gfx_test_write_exr(unsigned width,
                   unsigned height,
                   const float* rgba,
                   const char* channels,
                   int half_values,
                   int compression,
                   int tiled,
                   int x,
                   int y,
                   void* context,
                   void (*output)(void* context, const char* bytes, unsigned long long count))
{
    try
    {
        const std::string names{channels};
        const Imf::PixelType type = half_values != 0 ? Imf::HALF : Imf::FLOAT;
        const Imath::Box2i window{Imath::V2i{x, y}, Imath::V2i{x + static_cast<int>(width) - 1, y + static_cast<int>(height) - 1}};
        Imf::Header header{window, window};
        header.compression() = static_cast<Imf::Compression>(compression);
        if (tiled != 0)
        {
            header.setTileDescription(Imf::TileDescription{16, 16, Imf::ONE_LEVEL});
        }
        // The values as the file's type, one plane a channel.
        std::vector<std::vector<float>> floats(names.size(), std::vector<float>(std::size_t{width} * height));
        std::vector<std::vector<Imath::half>> halves(names.size(), std::vector<Imath::half>(std::size_t{width} * height));
        Imf::FrameBuffer frame;
        for (std::size_t channel = 0; channel < names.size(); ++channel)
        {
            const char name[2] = {names[channel], '\0'};
            const std::size_t source = names[channel] == 'Y' ? 0 : std::string{"RGBA"}.find(names[channel]);
            for (std::size_t texel = 0; texel < std::size_t{width} * height; ++texel)
            {
                floats[channel][texel] = rgba[texel * 4 + source];
                halves[channel][texel] = Imath::half{rgba[texel * 4 + source]};
            }
            header.channels().insert(name, Imf::Channel{type});
            char* base = half_values != 0 ? reinterpret_cast<char*>(halves[channel].data()) : reinterpret_cast<char*>(floats[channel].data());
            const std::size_t size = half_values != 0 ? sizeof(Imath::half) : sizeof(float);
            frame.insert(name, Imf::Slice::Make(type, base, window, size, size * width));
        }
        MemoryOutput stream;
        if (tiled != 0)
        {
            Imf::TiledOutputFile file{stream, header, 0};
            file.setFrameBuffer(frame);
            file.writeTiles(0, file.numXTiles() - 1, 0, file.numYTiles() - 1);
        }
        else
        {
            Imf::OutputFile file{stream, header, 0};
            file.setFrameBuffer(frame);
            file.writePixels(static_cast<int>(height));
        }
        output(context, stream.m_bytes.data(), stream.m_bytes.size());
        return 0;
    }
    catch (const std::exception&)
    {
        return 1;
    }
}
