// Asset settings from JSON: the plain reader reports each leaf with its path; this unit gives each path its meaning, and
// every problem (an unknown key, a value of the wrong type or out of range) is listed with its path.
module;

#include "settings_json.hpp"

module gfx.animation.import;

import std;
import gfx.animation;

namespace gfx::animation
{

namespace
{

/// The parts of a path (split at the reader's separator).
auto
split(std::string_view path) -> std::vector<std::string_view>
{
    std::vector<std::string_view> parts;
    for (const auto part : std::views::split(path, settings_json::PATH_SEPARATOR))
    {
        parts.emplace_back(part.begin(), part.end());
    }
    return parts;
}

/// A path as messages show it: "clips.Walk.events[0].time".
auto
display(std::span<const std::string_view> parts) -> std::string
{
    std::string text;
    for (const std::string_view part : parts)
    {
        const bool index = !part.empty() && std::ranges::all_of(part, [](char character) { return character >= '0' && character <= '9'; });
        text += index ? std::format("[{}]", part) : text.empty() ? std::string{part} : std::format(".{}", part);
    }
    return text;
}

/// A leaf's value.
using Leaf = std::variant<std::monostate, double, std::string, bool>;

/// Collects the leaves in document order.
class Collector final : public settings_json::Visitor
{
public:
    void number(const char* path, settings_json::Size path_size, double value) override
    {
        m_leaves.emplace_back(std::string{path, path_size}, Leaf{value});
    }

    void text(const char* path, settings_json::Size path_size, const char* value, settings_json::Size value_size) override
    {
        m_leaves.emplace_back(std::string{path, path_size}, Leaf{std::string{value, value_size}});
    }

    void boolean(const char* path, settings_json::Size path_size, bool value) override
    {
        m_leaves.emplace_back(std::string{path, path_size}, Leaf{value});
    }

    void empty(const char* path, settings_json::Size path_size) override
    {
        m_leaves.emplace_back(std::string{path, path_size}, Leaf{});
    }

    [[nodiscard]] auto leaves() const noexcept -> const std::vector<std::pair<std::string, Leaf>>&
    {
        return m_leaves;
    }

private:
    std::vector<std::pair<std::string, Leaf>> m_leaves{};
};

/// Fills settings from leaves, listing what it cannot use.
class Reader
{
public:
    explicit Reader(AssetSettings& settings)
        : m_settings{settings}
    {
    }

    void read(std::string_view path, const Leaf& value)
    {
        const std::vector<std::string_view> parts = split(path);
        if (parts.empty())
        {
            return;
        }
        m_path = display(parts);
        const std::string_view key = parts[0];
        if (parts.size() == 1)
        {
            if (std::holds_alternative<std::monostate>(value) && key.empty())
            {
                return; // an empty document
            }
            if (key == "scale") m_settings.scale = positive(value);
            else if (key == "maximum_influences") m_settings.maximum_influences = influences(value);
            else if (key == "encoding") m_settings.encoding = enumerator<KeyEncoding>(value);
            else if (key == "tolerance") m_settings.tolerance = non_negative(value);
            else if (key == "tolerance_distance") m_settings.tolerance_distance = positive(value);
            else if (key == "maximum_rotation_step_degrees") m_settings.maximum_rotation_step = positive(value) * std::numbers::pi_v<float> / 180.0F;
            else if (key == "loop") m_settings.loop = enumerator<LoopMode>(value);
            else if (key == "skeleton") m_settings.skeleton = text(value);
            else if (key == "import_meshes") m_settings.meshes = flag(value);
            else if (key == "import_clips") m_settings.clips = flag(value);
            else if (key == "clips" && std::holds_alternative<std::monostate>(value)) return;
            else unknown();
            return;
        }
        if (key != "clips")
        {
            unknown();
            return;
        }
        read_clip(parts, value);
    }

    [[nodiscard]] auto problems() const noexcept -> const std::vector<std::string>&
    {
        return m_problems;
    }

private:
    void read_clip(std::span<const std::string_view> parts, const Leaf& value)
    {
        // The clip's entry (made at its first leaf), then its field.
        const std::string source{parts[1]};
        auto clip = std::ranges::find(m_settings.clip_settings, source, &ClipSettings::source);
        if (clip == m_settings.clip_settings.end())
        {
            m_settings.clip_settings.push_back({.source = source});
            clip = m_settings.clip_settings.end() - 1;
        }
        if (parts.size() < 3)
        {
            return; // an empty object
        }
        const std::string_view field = parts[2];
        if (parts.size() == 3)
        {
            if (field == "name") clip->name = text(value);
            else if (field == "skip") clip->skip = flag(value);
            else if (field == "loop") clip->loop = enumerator<LoopMode>(value);
            else if (field == "duration") clip->duration = positive(value);
            else if (field == "root_motion") clip->root_motion = enumerator<RootMotionMode>(value);
            else if (field == "root_joint") clip->root_joint = text(value);
            else if ((field == "events" || field == "curves") && std::holds_alternative<std::monostate>(value)) return;
            else unknown();
            return;
        }
        const std::size_t index = position(parts[3]);
        if (field == "events" && parts.size() == 5)
        {
            if (clip->events.size() <= index)
            {
                clip->events.resize(index + 1);
            }
            EventSettings& event = clip->events[index];
            if (parts[4] == "time") event.time = non_negative(value);
            else if (parts[4] == "name") event.name = text(value);
            else if (parts[4] == "payload") event.payload = static_cast<std::uint32_t>(non_negative(value));
            else unknown();
            return;
        }
        if (field == "curves" && parts.size() >= 5)
        {
            if (clip->curves.size() <= index)
            {
                clip->curves.resize(index + 1);
            }
            CurveSettings& curve = clip->curves[index];
            if (parts.size() == 5 && parts[4] == "name") curve.name = text(value);
            else if (parts.size() == 5 && parts[4] == "interpolation") curve.interpolation = enumerator<Interpolation>(value);
            else if (parts.size() == 7 && parts[4] == "keys" && (parts[6] == "0" || parts[6] == "1"))
            {
                const std::size_t key = position(parts[5]);
                std::vector<float>& values = parts[6] == "0" ? curve.times : curve.values;
                if (values.size() <= key)
                {
                    values.resize(key + 1);
                }
                values[key] = number(value);
            }
            else unknown();
            return;
        }
        unknown();
    }

    // ---------------------------------------------------------------------------------------- values

    void problem(std::string_view what)
    {
        m_problems.push_back(std::format("{}: {}", m_path, what));
    }

    void unknown()
    {
        problem("unknown setting");
    }

    auto number(const Leaf& value) -> float
    {
        if (const double* number = std::get_if<double>(&value))
        {
            return static_cast<float>(*number);
        }
        problem("a number is expected");
        return 0.0F;
    }

    auto non_negative(const Leaf& value) -> float
    {
        const float result = number(value);
        if (result < 0.0F)
        {
            problem("a number of at least 0 is expected");
        }
        return result;
    }

    auto positive(const Leaf& value) -> float
    {
        const float result = number(value);
        if (!(result > 0.0F))
        {
            problem("a positive number is expected");
        }
        return result;
    }

    auto influences(const Leaf& value) -> std::uint32_t
    {
        const float result = number(value);
        if (result != 4.0F && result != 8.0F)
        {
            problem("4 or 8 is expected");
            return 4;
        }
        return static_cast<std::uint32_t>(result);
    }

    auto text(const Leaf& value) -> std::string
    {
        if (const std::string* text = std::get_if<std::string>(&value))
        {
            return *text;
        }
        problem("a string is expected");
        return {};
    }

    auto flag(const Leaf& value) -> bool
    {
        if (const bool* flag = std::get_if<bool>(&value))
        {
            return *flag;
        }
        problem("true or false is expected");
        return false;
    }

    template<class Enumeration>
    auto enumerator(const Leaf& value) -> Enumeration
    {
        const std::string name = text(value);
        if (const std::optional<Enumeration> parsed = from_string<Enumeration>(name))
        {
            return *parsed;
        }
        if (!name.empty())
        {
            std::string names;
            for (const auto& entry : EnumerationTraits<Enumeration>::NAMES)
            {
                names += names.empty() ? std::string{entry.name} : std::format(", {}", entry.name);
            }
            problem(std::format("'{}' is not one of {}", name, names));
        }
        return Enumeration{};
    }

    auto position(std::string_view part) -> std::size_t
    {
        std::size_t index = 0;
        if (std::from_chars(part.data(), part.data() + part.size(), index).ec != std::errc{} || index > 100'000)
        {
            problem("an array is expected");
            return 0;
        }
        return index;
    }

    AssetSettings& m_settings;
    std::string m_path{};
    std::vector<std::string> m_problems{};
};

} // namespace

auto
describe_import_error(const ImportError& error) -> std::string
{
    std::string text = error.source;
    if (!error.location.empty())
    {
        text += std::format(" ({})", error.location);
    }
    text += std::format(": {}", error.problem);
    if (!error.suggestion.empty())
    {
        text += std::format(" — {}", error.suggestion);
    }
    return text;
}

auto
AssetSettings::find_clip(std::string_view source) const noexcept -> const ClipSettings*
{
    const auto found = std::ranges::find(clip_settings, source, &ClipSettings::source);
    return found == clip_settings.end() ? nullptr : &*found;
}

auto
read_asset_settings(std::string_view json,
                    std::string_view source) -> std::expected<AssetSettings, ImportError>
{
    // The leaves, then their meanings; curves' keys checked once whole.
    Collector collector;
    std::array<char, 512> error{};
    if (!settings_json::parse(json.data(), json.size(), collector, error.data(), error.size()))
    {
        return std::unexpected{ImportError{.source = std::string{source}, .problem = std::format("not JSON: {}", error.data())}};
    }
    AssetSettings settings;
    Reader reader{settings};
    for (const auto& [path, value] : collector.leaves())
    {
        reader.read(path, value);
    }
    std::vector<std::string> problems = reader.problems();
    for (const ClipSettings& clip : settings.clip_settings)
    {
        for (const CurveSettings& curve : clip.curves)
        {
            if (curve.name.empty() || curve.times.size() != curve.values.size() || curve.times.empty()
                || std::ranges::adjacent_find(curve.times, std::greater_equal{}) != curve.times.end())
            {
                problems.push_back(std::format("clips.{}.curves: curve '{}' needs a name and keys [time, value] at increasing times", clip.source, curve.name));
            }
        }
        for (const EventSettings& event : clip.events)
        {
            if (event.name.empty())
            {
                problems.push_back(std::format("clips.{}.events: every event needs a name", clip.source));
            }
        }
    }
    if (!problems.empty())
    {
        std::string text = problems.front();
        for (std::size_t index = 1; index < problems.size(); ++index)
        {
            text += std::format("; {}", problems[index]);
        }
        return std::unexpected{ImportError{.source = std::string{source}, .problem = std::move(text),
                                           .suggestion = "see the settings format in docs/animation-format.md"}};
    }
    return settings;
}

} // namespace gfx::animation
