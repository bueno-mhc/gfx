// JSON made canonical with nlohmann/json: parsed (depth checked by the parser callback), dumped without whitespace with its
// object keys sorted (nlohmann's default object type is an ordered map), so the same document always cooks the same bytes.
// And JSON flattened into leaves (path, kind, value) for readers in module units (.meta sidecars).
#include "json_canonical.hpp"

#include <algorithm>
#include <cstring>
#include <string>

#include <nlohmann/json.hpp>

auto
gfx_canonical_json(const char* text,
                   unsigned long long length,
                   unsigned maximum_depth,
                   void* context,
                   void (*output)(void* context, const char* bytes, unsigned long long count),
                   char* error,
                   unsigned long long error_capacity) noexcept -> int
{
    const auto report = [&](const char* message)
    {
        if (error_capacity > 0)
        {
            const std::size_t copied = std::min<std::size_t>(std::strlen(message), static_cast<std::size_t>(error_capacity - 1));
            std::memcpy(error, message, copied);
            error[copied] = '\0';
        }
    };
    try
    {
        bool too_deep = false;
        const nlohmann::json::parser_callback_t depth_check = [&](int depth, nlohmann::json::parse_event_t /*event*/, nlohmann::json& /*parsed*/)
        {
            if (static_cast<unsigned>(depth) > maximum_depth)
            {
                too_deep = true;
                throw std::runtime_error{"nested too deep"};
            }
            return true;
        };
        nlohmann::json document;
        try
        {
            document = nlohmann::json::parse(text, text + length, depth_check);
        }
        catch (const std::runtime_error&)
        {
            if (too_deep)
            {
                report("nested deeper than the limit");
                return 2;
            }
            throw;
        }
        const std::string canonical = document.dump();
        output(context, canonical.data(), canonical.size());
        return 0;
    }
    catch (const nlohmann::json::exception& exception)
    {
        report(exception.what());
        return 1;
    }
    catch (...)
    {
        report("the JSON could not be read");
        return 1;
    }
}

namespace
{

/// Reports every leaf of @p value under @p path; false when a key cannot be part of a path.
auto
flatten(const nlohmann::json& value,
        std::string& path,
        void* context,
        void (*visit)(void*, const char*, unsigned long long, int, const char*, unsigned long long)) -> bool
{
    const auto report = [&](int kind, const std::string& text) { visit(context, path.data(), path.size(), kind, text.data(), text.size()); };
    if (value.is_object() || value.is_array())
    {
        if (value.empty())
        {
            report(GFX_JSON_EMPTY, value.is_object() ? "{}" : "[]");
            return true;
        }
        std::size_t index = 0;
        for (auto item = value.begin(); item != value.end(); ++item, ++index)
        {
            const std::string key = value.is_object() ? item.key() : std::to_string(index);
            if (key.empty() || key.find('/') != std::string::npos)
            {
                return false;
            }
            const std::size_t length = path.size();
            path += path.empty() ? key : "/" + key;
            if (!flatten(*item, path, context, visit))
            {
                return false;
            }
            path.resize(length);
        }
        return true;
    }
    if (value.is_null())
    {
        report(GFX_JSON_NULL, "");
    }
    else if (value.is_boolean())
    {
        report(GFX_JSON_BOOLEAN, value.get<bool>() ? "true" : "false");
    }
    else if (value.is_number_integer())
    {
        report(GFX_JSON_INTEGER, value.dump());
    }
    else if (value.is_number())
    {
        report(GFX_JSON_NUMBER, value.dump());
    }
    else
    {
        report(GFX_JSON_STRING, value.get<std::string>());
    }
    return true;
}

} // namespace

auto
gfx_flatten_json(const char* text,
                 unsigned long long length,
                 unsigned maximum_depth,
                 void* context,
                 void (*visit)(void* context, const char* path, unsigned long long path_length, int kind, const char* value,
                               unsigned long long value_length),
                 char* error,
                 unsigned long long error_capacity) noexcept -> int
{
    const auto report = [&](const char* message)
    {
        if (error_capacity > 0)
        {
            const std::size_t copied = std::min<std::size_t>(std::strlen(message), static_cast<std::size_t>(error_capacity - 1));
            std::memcpy(error, message, copied);
            error[copied] = '\0';
        }
    };
    try
    {
        bool too_deep = false;
        const nlohmann::json::parser_callback_t depth_check = [&](int depth, nlohmann::json::parse_event_t, nlohmann::json&)
        {
            if (static_cast<unsigned>(depth) > maximum_depth)
            {
                too_deep = true;
                throw std::runtime_error{"nested too deep"};
            }
            return true;
        };
        nlohmann::json document;
        try
        {
            document = nlohmann::json::parse(text, text + length, depth_check);
        }
        catch (const std::runtime_error&)
        {
            if (too_deep)
            {
                report("nested deeper than the limit");
                return 2;
            }
            throw;
        }
        // Object keys in sorted order, array items in theirs.
        std::string path;
        if (!flatten(document, path, context, visit))
        {
            report("an object key is empty or holds '/'");
            return 3;
        }
        return 0;
    }
    catch (const nlohmann::json::exception& exception)
    {
        report(exception.what());
        return 1;
    }
    catch (...)
    {
        report("the JSON could not be read");
        return 1;
    }
}
