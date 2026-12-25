/// @file ies.cpp
/// @brief IES LM-63 photometric files read from bytes, and resampled into the table the light shaders sample.
module gfx.renderer;

import std;
import gfx.renderer.records;

namespace gfx::renderer
{

namespace
{

/// The file's lines and the numbers after TILT, read as a stream of tokens.
class IesReader
{
public:
    explicit IesReader(std::string_view text)
        : m_text{text}
    {
    }

    /// The next line (without its end), or nullopt at the end.
    [[nodiscard]] auto line() -> std::optional<std::string_view>
    {
        if (m_position >= m_text.size())
        {
            return std::nullopt;
        }
        const std::size_t end = std::min(m_text.find('\n', m_position), m_text.size());
        std::string_view result = m_text.substr(m_position, end - m_position);
        if (!result.empty() && result.back() == '\r')
        {
            result.remove_suffix(1);
        }
        m_position = end + 1;
        ++m_line;
        return result;
    }

    /// The next number (numbers may be split over lines in any way), or nullopt when the file ends or holds something else.
    [[nodiscard]] auto number() -> std::optional<double>
    {
        while (m_position < m_text.size())
        {
            const char character = m_text[m_position];
            if (character == '\n')
            {
                ++m_line;
                ++m_position;
            }
            else if (character == ' ' || character == '\t' || character == '\r' || character == ',')
            {
                ++m_position;
            }
            else
            {
                break;
            }
        }
        if (m_position >= m_text.size())
        {
            return std::nullopt;
        }
        double value = 0.0;
        const char* const first = m_text.data() + m_position;
        const char* const last = m_text.data() + m_text.size();
        const std::from_chars_result result = std::from_chars(first, last, value);
        if (result.ec != std::errc{})
        {
            return std::nullopt;
        }
        m_position += static_cast<std::size_t>(result.ptr - first);
        return value;
    }

    [[nodiscard]] auto line_number() const noexcept -> std::size_t
    {
        return m_line;
    }

private:
    std::string_view m_text;
    std::size_t m_position{0};
    std::size_t m_line{1};
};

} // namespace

auto
read_ies_profile(std::span<const std::byte> bytes) -> std::expected<IesProfile, IesError>
{
    const std::string_view text{reinterpret_cast<const char*>(bytes.data()), bytes.size()};
    IesReader reader{text};
    const auto failure = [&reader](std::string message) { return std::unexpected{IesError{.line = reader.line_number(), .message = std::move(message)}}; };

    // Header lines up to TILT=; keywords are kept for the caller's information only.
    IesProfile profile{};
    bool tilt_found = false;
    while (const std::optional<std::string_view> line = reader.line())
    {
        std::string_view trimmed = *line;
        while (!trimmed.empty() && (trimmed.front() == ' ' || trimmed.front() == '\t'))
        {
            trimmed.remove_prefix(1);
        }
        if (trimmed.starts_with("TILT"))
        {
            std::string_view tilt = trimmed.substr(4);
            while (!tilt.empty() && (tilt.front() == ' ' || tilt.front() == '='))
            {
                tilt.remove_prefix(1);
            }
            while (!tilt.empty() && (tilt.back() == ' ' || tilt.back() == '\t'))
            {
                tilt.remove_suffix(1);
            }
            if (tilt == "NONE")
            {
                tilt_found = true;
                break;
            }
            if (tilt == "INCLUDE")
            {
                // The lamp-to-luminaire geometry, then the tilt angles and their multipliers: read, then ignored (a tilt applies
                // to lamps that are not vertical; the profile is used as measured).
                const std::optional<double> geometry = reader.number();
                const std::optional<double> count = reader.number();
                if (!geometry || !count || *count < 0.0 || *count > 10000.0)
                {
                    return failure("TILT=INCLUDE is not followed by a lamp geometry and a number of tilt angles");
                }
                for (std::uint32_t value = 0; value < 2U * static_cast<std::uint32_t>(*count); ++value)
                {
                    if (!reader.number())
                    {
                        return failure("TILT=INCLUDE lists fewer tilt angles and multipliers than it announces");
                    }
                }
                tilt_found = true;
                break;
            }
            return failure(std::format("TILT={} names another file: profiles are read from their own bytes only", tilt));
        }
        if (trimmed.starts_with("[") && profile.keywords.size() < MAXIMUM_IES_KEYWORDS)
        {
            profile.keywords.emplace_back(trimmed);
        }
    }
    if (!tilt_found)
    {
        return failure("no TILT= line: not an IES LM-63 file");
    }

    // The photometric description.
    std::array<double, 13> header{};
    for (std::size_t index = 0; index < header.size(); ++index)
    {
        const std::optional<double> value = reader.number();
        if (!value || !std::isfinite(*value))
        {
            return failure(std::format("the photometric description has {} of its 13 numbers", index));
        }
        header[index] = *value;
    }
    const double lumens_per_lamp = header[1];
    const double multiplier = header[2];
    const auto vertical_count = static_cast<std::int64_t>(header[3]);
    const auto horizontal_count = static_cast<std::int64_t>(header[4]);
    const auto photometric_type = static_cast<std::int64_t>(header[5]);
    if (vertical_count < 2 || vertical_count > MAXIMUM_IES_ANGLES || horizontal_count < 1 || horizontal_count > MAXIMUM_IES_ANGLES)
    {
        return failure(std::format("{} vertical and {} horizontal angles: between 2 and {} vertical and 1 and {} horizontal angles are read",
                                   vertical_count, horizontal_count, MAXIMUM_IES_ANGLES, MAXIMUM_IES_ANGLES));
    }
    if (photometric_type != 1)
    {
        return failure(std::format("photometric type {} (only type C, 1, the type of building luminaires, is read)", photometric_type));
    }
    const double ballast = header[10] * header[11];
    profile.lumens = lumens_per_lamp > 0.0 ? lumens_per_lamp * header[0] : 0.0;

    // Angles, then candela values horizontal angle after horizontal angle.
    const auto read_angles = [&reader](std::vector<double>& angles, std::int64_t count, double low, double high) -> std::optional<std::string>
    {
        angles.resize(static_cast<std::size_t>(count));
        for (std::size_t index = 0; index < angles.size(); ++index)
        {
            const std::optional<double> angle = reader.number();
            if (!angle || !std::isfinite(*angle))
            {
                return std::format("{} of {} angles", index, count);
            }
            if (*angle < low || *angle > high || (index > 0 && *angle <= angles[index - 1]))
            {
                return std::format("angle {} is {} (the angles must increase within [{}, {}])", index, *angle, low, high);
            }
            angles[index] = *angle;
        }
        return std::nullopt;
    };
    if (const std::optional<std::string> problem = read_angles(profile.vertical_angles, vertical_count, 0.0, 180.0))
    {
        return failure("vertical angles: " + *problem);
    }
    if (const std::optional<std::string> problem = read_angles(profile.horizontal_angles, horizontal_count, 0.0, 360.0))
    {
        return failure("horizontal angles: " + *problem);
    }
    const double last_horizontal = profile.horizontal_angles.back();
    if (profile.horizontal_angles.front() != 0.0 ||
        (horizontal_count > 1 && last_horizontal != 90.0 && last_horizontal != 180.0 && last_horizontal != 360.0))
    {
        return failure(std::format("horizontal angles from {} to {}: type C files start at 0 and end at 0, 90, 180 or 360 (their symmetry)",
                                   profile.horizontal_angles.front(), last_horizontal));
    }
    profile.candela.resize(static_cast<std::size_t>(vertical_count * horizontal_count));
    for (std::size_t index = 0; index < profile.candela.size(); ++index)
    {
        const std::optional<double> value = reader.number();
        if (!value || !std::isfinite(*value) || *value < 0.0)
        {
            return failure(std::format("candela value {} of {} is missing or not a non-negative number", index, profile.candela.size()));
        }
        profile.candela[index] = *value * multiplier * ballast;
    }
    profile.maximum_candela = std::ranges::max(profile.candela);
    if (profile.maximum_candela <= 0.0)
    {
        return failure("every candela value is 0");
    }
    return profile;
}

auto
IesProfile::intensity(double vertical,
                      double horizontal) const noexcept -> double
{
    // Symmetry: one horizontal angle = the same in every direction; 90 = quadrants mirrored; 180 = the two halves mirrored.
    const double last = horizontal_angles.back();
    double around = std::fmod(std::fmod(horizontal, 360.0) + 360.0, 360.0);
    if (horizontal_angles.size() == 1)
    {
        around = 0.0;
    }
    else if (last == 90.0)
    {
        around = around > 270.0 ? 360.0 - around : around > 180.0 ? around - 180.0 : around > 90.0 ? 180.0 - around : around;
    }
    else if (last == 180.0)
    {
        around = around > 180.0 ? 360.0 - around : around;
    }
    // Bilinear interpolation in the table (vertical angles past the last one: 0, light does not reach there).
    const auto bracket = [](const std::vector<double>& angles, double angle) -> std::pair<std::size_t, double>
    {
        if (angles.size() == 1 || angle <= angles.front())
        {
            return {0, 0.0};
        }
        if (angle >= angles.back())
        {
            return {angles.size() - 2, 1.0};
        }
        const auto upper = std::ranges::upper_bound(angles, angle);
        const auto index = static_cast<std::size_t>(upper - angles.begin()) - 1;
        return {index, (angle - angles[index]) / (angles[index + 1] - angles[index])};
    };
    if (vertical < vertical_angles.front() || vertical > vertical_angles.back())
    {
        return 0.0;
    }
    const std::size_t columns = vertical_angles.size();
    const auto [v, v_weight] = bracket(vertical_angles, vertical);
    const auto [h, h_weight] = bracket(horizontal_angles, around);
    const std::size_t h_next = horizontal_angles.size() == 1 ? h : h + 1;
    const auto at = [&](std::size_t row, std::size_t column) { return candela[row * columns + column]; };
    const double low = at(h, v) * (1.0 - v_weight) + at(h, v + 1) * v_weight;
    const double high = at(h_next, v) * (1.0 - v_weight) + at(h_next, v + 1) * v_weight;
    return low * (1.0 - h_weight) + high * h_weight;
}

auto
IesProfile::resampled() const -> std::vector<float>
{
    // A table of IES_TABLE_VERTICAL × IES_TABLE_HORIZONTAL values over [0°, 180°] × [0°, 360°), divided by the largest value
    // (the light's intensity in candela scales it): what the shaders sample with bilinear interpolation.
    std::vector<float> table(IES_TABLE_VALUES);
    for (std::uint32_t row = 0; row < IES_TABLE_HORIZONTAL; ++row)
    {
        const double horizontal = 360.0 * row / IES_TABLE_HORIZONTAL;
        for (std::uint32_t column = 0; column < IES_TABLE_VERTICAL; ++column)
        {
            const double vertical = 180.0 * column / (IES_TABLE_VERTICAL - 1);
            table[std::size_t{row} * IES_TABLE_VERTICAL + column] = static_cast<float>(intensity(vertical, horizontal) / maximum_candela);
        }
    }
    return table;
}

auto
ies_table_lookup(std::span<const float> table,
                 double vertical,
                 double horizontal) noexcept -> double
{
    // As ies_intensity() of gfx/renderer/shading.glsl.
    const double x = std::clamp(vertical, 0.0, 180.0) / 180.0 * (IES_TABLE_VERTICAL - 1);
    const double around = std::fmod(std::fmod(horizontal, 360.0) + 360.0, 360.0);
    const double y = around / 360.0 * IES_TABLE_HORIZONTAL;
    const auto column = std::min(static_cast<std::uint32_t>(x), IES_TABLE_VERTICAL - 2);
    const auto row = std::min(static_cast<std::uint32_t>(y), IES_TABLE_HORIZONTAL - 1);
    const std::uint32_t next_row = row + 1 == IES_TABLE_HORIZONTAL ? 0 : row + 1;
    const double s = std::clamp(x - column, 0.0, 1.0);
    const double t = std::clamp(y - row, 0.0, 1.0);
    const auto at = [&table](std::uint32_t r, std::uint32_t c) { return static_cast<double>(table[std::size_t{r} * IES_TABLE_VERTICAL + c]); };
    const double low = at(row, column) + (at(row, column + 1) - at(row, column)) * s;
    const double high = at(next_row, column) + (at(next_row, column + 1) - at(next_row, column)) * s;
    return low + (high - low) * t;
}

} // namespace gfx::renderer
