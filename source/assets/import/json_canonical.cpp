// JSON made canonical with nlohmann/json: parsed (depth checked by the parser callback), dumped without whitespace with its
// object keys sorted (nlohmann's default object type is an ordered map), so the same document always cooks the same bytes.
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
