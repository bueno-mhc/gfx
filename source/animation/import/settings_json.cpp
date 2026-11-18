// The asset settings' JSON reader: nlohmann/json's document, walked depth first, each leaf reported with its path. A plain
// translation unit (nlohmann's headers cannot share one with `import std`).
#include "settings_json.hpp"

#include <cstring>
#include <string>

#include <nlohmann/json.hpp>

namespace gfx::animation::settings_json
{

namespace
{

/// Reports every leaf under @p value, whose path is @p path.
void
walk(const nlohmann::json& value,
     std::string& path,
     Visitor& visitor)
{
    const auto child = [&](const std::string& key, const nlohmann::json& item) {
        const std::size_t size = path.size();
        if (!path.empty())
        {
            path += PATH_SEPARATOR;
        }
        path += key;
        walk(item, path, visitor);
        path.resize(size);
    };
    switch (value.type())
    {
        case nlohmann::json::value_t::object:
            if (value.empty())
            {
                visitor.empty(path.data(), path.size());
            }
            for (const auto& [key, item] : value.items())
            {
                child(key, item);
            }
            break;
        case nlohmann::json::value_t::array:
            if (value.empty())
            {
                visitor.empty(path.data(), path.size());
            }
            for (std::size_t index = 0; index < value.size(); ++index)
            {
                child(std::to_string(index), value[index]);
            }
            break;
        case nlohmann::json::value_t::string:
        {
            const auto& text = value.get_ref<const std::string&>();
            visitor.text(path.data(), path.size(), text.data(), text.size());
            break;
        }
        case nlohmann::json::value_t::boolean:
            visitor.boolean(path.data(), path.size(), value.get<bool>());
            break;
        case nlohmann::json::value_t::number_integer:
        case nlohmann::json::value_t::number_unsigned:
        case nlohmann::json::value_t::number_float:
            visitor.number(path.data(), path.size(), value.get<double>());
            break;
        default:
            visitor.empty(path.data(), path.size());
            break;
    }
}

} // namespace

bool
parse(const char* text,
      Size size,
      Visitor& visitor,
      char* error,
      Size error_capacity)
{
    nlohmann::json document;
    try
    {
        document = nlohmann::json::parse(text, text + size);
    }
    catch (const nlohmann::json::parse_error& failure)
    {
        if (error_capacity > 0)
        {
            std::strncpy(error, failure.what(), error_capacity - 1);
            error[error_capacity - 1] = '\0';
        }
        return false;
    }
    std::string path;
    walk(document, path, visitor);
    return true;
}

} // namespace gfx::animation::settings_json
