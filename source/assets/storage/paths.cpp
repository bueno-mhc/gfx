// Path normalization: one pass over the bytes (UTF-8 checked, separators unified, segments checked and joined, ASCII
// letters lowered), written into the caller's buffer.
module gfx.assets.storage;

import std;
import gfx.assets.enums;

namespace gfx::assets
{

namespace
{

/// The length of the UTF-8 sequence starting at @p position (0 when invalid: overlong, surrogate, beyond U+10FFFF,
/// truncated).
auto
utf8_length(std::string_view text,
            std::size_t position) noexcept -> std::size_t
{
    const auto lead = static_cast<std::uint8_t>(text[position]);
    std::size_t length = 0;
    std::uint32_t value = 0;
    if (lead < 0x80U)
    {
        return 1;
    }
    if ((lead & 0xE0U) == 0xC0U)
    {
        length = 2;
        value = lead & 0x1FU;
    }
    else if ((lead & 0xF0U) == 0xE0U)
    {
        length = 3;
        value = lead & 0x0FU;
    }
    else if ((lead & 0xF8U) == 0xF0U)
    {
        length = 4;
        value = lead & 0x07U;
    }
    else
    {
        return 0;
    }
    if (position + length > text.size())
    {
        return 0;
    }
    for (std::size_t index = 1; index < length; ++index)
    {
        const auto continuation = static_cast<std::uint8_t>(text[position + index]);
        if ((continuation & 0xC0U) != 0x80U)
        {
            return 0;
        }
        value = (value << 6U) | (continuation & 0x3FU);
    }
    constexpr std::array<std::uint32_t, 5> SMALLEST{0, 0, 0x80, 0x800, 0x10000};
    if (value < SMALLEST[length] || value > 0x10FFFFU || (value >= 0xD800U && value <= 0xDFFFU))
    {
        return 0;
    }
    return length;
}

/// Whether @p character may not appear in a path.
constexpr auto
forbidden(char character) noexcept -> bool
{
    const auto code = static_cast<std::uint8_t>(character);
    return code < 0x20U || code == 0x7FU || character == '<' || character == '>' || character == ':' || character == '"' || character == '|'
           || character == '?' || character == '*';
}

} // namespace

auto
normalize_path(std::string_view path,
               std::span<char> output) noexcept -> std::expected<std::size_t, PathProblem>
{
    // Rooted paths and drive letters first (their own reasons), then segment by segment.
    if (!path.empty() && (path.front() == '/' || path.front() == '\\'))
    {
        return std::unexpected(PathProblem::ROOTED);
    }
    if (path.size() >= 2 && path[1] == ':' && ((path[0] >= 'a' && path[0] <= 'z') || (path[0] >= 'A' && path[0] <= 'Z')))
    {
        return std::unexpected(PathProblem::DRIVE_LETTER);
    }
    std::size_t written = 0;
    std::size_t position = 0;
    while (position < path.size())
    {
        // One segment: up to the next separator.
        std::size_t end = position;
        while (end < path.size() && path[end] != '/' && path[end] != '\\')
        {
            ++end;
        }
        const std::string_view segment = path.substr(position, end - position);
        position = end + 1;
        if (segment.empty() || segment == ".")
        {
            continue;
        }
        if (segment == "..")
        {
            return std::unexpected(PathProblem::PARENT_REFERENCE);
        }

        // Its bytes checked, lowered and appended (after a separator unless first).
        const std::size_t needed = written + (written != 0 ? 1 : 0) + segment.size();
        if (needed > MAXIMUM_ASSET_PATH_BYTES || needed > output.size())
        {
            return std::unexpected(PathProblem::TOO_LONG);
        }
        if (written != 0)
        {
            output[written++] = '/';
        }
        for (std::size_t index = 0; index < segment.size();)
        {
            const std::size_t length = utf8_length(segment, index);
            if (length == 0)
            {
                return std::unexpected(PathProblem::INVALID_UTF8);
            }
            if (length == 1)
            {
                const char character = segment[index];
                if (forbidden(character))
                {
                    return std::unexpected(PathProblem::CONTROL_CHARACTER);
                }
                output[written++] = character >= 'A' && character <= 'Z' ? static_cast<char>(character - 'A' + 'a') : character;
            }
            else
            {
                for (std::size_t byte = 0; byte < length; ++byte)
                {
                    output[written++] = segment[index + byte];
                }
            }
            index += length;
        }
    }
    if (written == 0)
    {
        return std::unexpected(PathProblem::EMPTY);
    }
    return written;
}

auto
normalize_path(std::string_view path) -> std::expected<std::string, PathProblem>
{
    std::array<char, MAXIMUM_ASSET_PATH_BYTES> buffer{};
    return normalize_path(path, buffer).transform([&](std::size_t length) { return std::string{buffer.data(), length}; });
}

auto
path_hash(std::string_view normalized) noexcept -> std::uint64_t
{
    return xxh3_64(std::as_bytes(std::span{normalized.data(), normalized.size()}));
}

} // namespace gfx::assets
