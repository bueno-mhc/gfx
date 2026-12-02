// OpenEXR for texture.openexr (see openexr_codec.hpp): files read from memory through an IStream over the caller's bytes,
// the first part's color channels into 32-bit float RGBA. A plain translation unit: OpenEXR's headers stay out of modules.
#include "openexr_codec.hpp"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <exception>
#include <limits>
#include <mutex>
#include <new>

#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wconversion"
#pragma GCC diagnostic ignored "-Wsign-conversion"
#pragma GCC diagnostic ignored "-Wshadow"
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
#endif
#include <Iex.h>
#include <ImfChannelList.h>
#include <ImfFrameBuffer.h>
#include <ImfHeader.h>
#include <ImfIO.h>
#include <ImfInputFile.h>
#include <ImfPartType.h>
#include <ImfTileDescriptionAttribute.h>
#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

namespace
{

constexpr unsigned char EXR_MAGIC[4] = {0x76, 0x2F, 0x31, 0x01};

/// The largest image OpenEXR may allocate for while reading a header (a damaged one must not ask for gigabytes).
constexpr int MAXIMUM_SIDE = 65536;

/// The caller's bytes as an OpenEXR input stream.
class MemoryStream final : public Imf::IStream
{
public:
    MemoryStream(const unsigned char* bytes,
                 unsigned long long size)
        : Imf::IStream("memory")
        , m_bytes(bytes)
        , m_size(size)
    {
    }

    auto isMemoryMapped() const -> bool override
    {
        return true;
    }

    auto read(char characters[],
              int count) -> bool override
    {
        if (count < 0 || static_cast<unsigned long long>(count) > m_size - m_position)
        {
            throw IEX_NAMESPACE::InputExc("Unexpected end of file.");
        }
        std::memcpy(characters, m_bytes + m_position, static_cast<std::size_t>(count));
        m_position += static_cast<unsigned long long>(count);
        return m_position < m_size;
    }

    auto readMemoryMapped(int count) -> char* override
    {
        if (count < 0 || static_cast<unsigned long long>(count) > m_size - m_position)
        {
            throw IEX_NAMESPACE::InputExc("Unexpected end of file.");
        }
        char* data = const_cast<char*>(reinterpret_cast<const char*>(m_bytes + m_position));
        m_position += static_cast<unsigned long long>(count);
        return data;
    }

    auto tellg() -> std::uint64_t override
    {
        return m_position;
    }

    void seekg(std::uint64_t position) override
    {
        m_position = std::min<unsigned long long>(position, m_size);
    }

    auto size() -> std::int64_t override
    {
        return static_cast<std::int64_t>(m_size);
    }

private:
    const unsigned char* m_bytes = nullptr;
    unsigned long long m_size = 0;
    unsigned long long m_position = 0;
};

/// Writes @p text into @p message (when it is not null) and returns @p status.
auto
fail(char* message,
     unsigned long long capacity,
     int status,
     const char* text) noexcept -> int
{
    if (message != nullptr && capacity > 0)
    {
        const std::size_t length = std::min<std::size_t>(std::strlen(text), static_cast<std::size_t>(capacity - 1));
        std::memcpy(message, text, length);
        message[length] = '\0';
    }
    return status;
}

/// OpenEXR's own limits on what a header may ask for, set once.
void
limit_header_sizes() noexcept
{
    static std::once_flag once;
    std::call_once(once, [] {
        Imf::Header::setMaxImageSize(MAXIMUM_SIDE, MAXIMUM_SIDE);
        Imf::Header::setMaxTileSize(MAXIMUM_SIDE, MAXIMUM_SIDE);
    });
}

/// The information of @p header.
auto
information_of(const Imf::Header& header,
               GfxExrInformation* information) -> int
{
    const Imath::Box2i window = header.dataWindow();
    const long long width = static_cast<long long>(window.max.x) - window.min.x + 1;
    const long long height = static_cast<long long>(window.max.y) - window.min.y + 1;
    if (width <= 0 || height <= 0 || width > MAXIMUM_SIDE || height > MAXIMUM_SIDE)
    {
        return GFX_EXR_CORRUPT;
    }
    if (header.hasType() && Imf::isDeepData(header.type()))
    {
        return GFX_EXR_UNSUPPORTED;
    }
    information->width = static_cast<unsigned>(width);
    information->height = static_cast<unsigned>(height);
    information->channels = 0;
    information->half = 1;
    constexpr const char* NAMES[5] = {"R", "G", "B", "A", "Y"};
    for (unsigned index = 0; index < 5; ++index)
    {
        const Imf::Channel* channel = header.channels().findChannel(NAMES[index]);
        if (channel != nullptr)
        {
            if (channel->xSampling != 1 || channel->ySampling != 1)
            {
                return GFX_EXR_UNSUPPORTED;
            }
            information->channels |= 1U << index;
            information->half = information->half != 0 && channel->type == Imf::HALF ? 1 : 0;
        }
    }
    if ((information->channels & 0x17U) == 0)
    {
        return GFX_EXR_UNSUPPORTED;
    }
    information->tiled = header.hasTileDescription() ? 1 : 0;
    return GFX_EXR_OK;
}

} // namespace

int
gfx_openexr_information(const unsigned char* bytes,
                        unsigned long long size,
                        GfxExrInformation* information,
                        char* message,
                        unsigned long long capacity)
{
    if (size < sizeof(EXR_MAGIC) || std::memcmp(bytes, EXR_MAGIC, sizeof(EXR_MAGIC)) != 0)
    {
        return fail(message, capacity, GFX_EXR_NOT_EXR, "no EXR signature");
    }
    limit_header_sizes();
    try
    {
        MemoryStream stream{bytes, size};
        Imf::InputFile file{stream, 0};
        const int status = information_of(file.header(), information);
        return status == GFX_EXR_OK ? status : fail(message, capacity, status, "deep data, subsampled channels or no R, G, B, A or Y channel");
    }
    catch (const std::bad_alloc&)
    {
        return fail(message, capacity, GFX_EXR_OUT_OF_MEMORY, "out of memory");
    }
    catch (const std::exception& exception)
    {
        return fail(message, capacity, GFX_EXR_CORRUPT, exception.what());
    }
    catch (...)
    {
        return fail(message, capacity, GFX_EXR_CORRUPT, "OpenEXR failed");
    }
}

int
gfx_openexr_load(const unsigned char* bytes,
                 unsigned long long size,
                 float* rgba,
                 unsigned long long floats,
                 char* message,
                 unsigned long long capacity)
{
    if (size < sizeof(EXR_MAGIC) || std::memcmp(bytes, EXR_MAGIC, sizeof(EXR_MAGIC)) != 0)
    {
        return fail(message, capacity, GFX_EXR_NOT_EXR, "no EXR signature");
    }
    limit_header_sizes();
    try
    {
        MemoryStream stream{bytes, size};
        Imf::InputFile file{stream, 0};
        GfxExrInformation information{};
        const int status = information_of(file.header(), &information);
        if (status != GFX_EXR_OK)
        {
            return fail(message, capacity, status, "deep data, subsampled channels or no R, G, B, A or Y channel");
        }
        if (floats != static_cast<unsigned long long>(information.width) * information.height * 4)
        {
            return fail(message, capacity, GFX_EXR_CORRUPT, "the output does not hold the image");
        }
        // Every texel's four channels: missing color 0, missing alpha 1; luminance read into red, then repeated.
        const Imath::Box2i window = file.header().dataWindow();
        const std::size_t x_stride = 4 * sizeof(float);
        const std::size_t y_stride = x_stride * information.width;
        const bool luminance = (information.channels & 0x7U) == 0;
        Imf::FrameBuffer frame;
        constexpr const char* NAMES[4] = {"R", "G", "B", "A"};
        for (std::size_t channel = 0; channel < 4; ++channel)
        {
            const char* name = luminance && channel == 0 ? "Y" : NAMES[channel];
            frame.insert(name, Imf::Slice::Make(Imf::FLOAT, rgba + channel, window, x_stride, y_stride, 1, 1, channel == 3 ? 1.0 : 0.0));
        }
        file.setFrameBuffer(frame);
        file.readPixels(window.min.y, window.max.y);
        if (luminance)
        {
            for (unsigned long long texel = 0; texel < floats / 4; ++texel)
            {
                rgba[texel * 4 + 1] = rgba[texel * 4];
                rgba[texel * 4 + 2] = rgba[texel * 4];
            }
        }
        return GFX_EXR_OK;
    }
    catch (const std::bad_alloc&)
    {
        return fail(message, capacity, GFX_EXR_OUT_OF_MEMORY, "out of memory");
    }
    catch (const std::exception& exception)
    {
        return fail(message, capacity, GFX_EXR_CORRUPT, exception.what());
    }
    catch (...)
    {
        return fail(message, capacity, GFX_EXR_CORRUPT, "OpenEXR failed");
    }
}
