/// @file settings_json.hpp
/// @brief A std-free interface to the JSON reader of the asset settings (settings_json.cpp, a plain translation unit:
///        nlohmann/json's headers cannot share a unit with `import std`). The document is walked depth first and every leaf
///        reported with its path: keys and array indices joined by PATH_SEPARATOR (a byte no key contains).
#pragma once

namespace gfx::animation::settings_json
{

/// Sizes.
using Size = decltype(sizeof(0));

/// Between the parts of a leaf's path.
inline constexpr char PATH_SEPARATOR = '\x1F';

/// Receives the leaves of a document.
class Visitor
{
public:
    virtual ~Visitor() = default;

    /// A number at @p path.
    virtual void number(const char* path,
                        Size path_size,
                        double value) = 0;

    /// A string at @p path.
    virtual void text(const char* path,
                      Size path_size,
                      const char* value,
                      Size value_size) = 0;

    /// A boolean at @p path.
    virtual void boolean(const char* path,
                         Size path_size,
                         bool value) = 0;

    /// A null, or an empty object or array, at @p path.
    virtual void empty(const char* path,
                       Size path_size) = 0;
};

/// Parses the @p size bytes of @p text, reporting every leaf to @p visitor (whose exceptions propagate). On a syntax error
/// returns false with a message in @p error (at most @p error_capacity bytes with the terminator).
bool parse(const char* text,
           Size size,
           Visitor& visitor,
           char* error,
           Size error_capacity);

} // namespace gfx::animation::settings_json
