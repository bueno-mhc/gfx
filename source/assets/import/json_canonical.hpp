// The JSON blob importer's access to nlohmann/json (json_canonical.cpp, a plain translation unit: its headers cannot share
// a module unit with import std). C types only.
#pragma once

/// Parses the JSON text in [@p text, @p text + @p length) and writes its canonical form (keys sorted, no whitespace)
/// through @p output: 0 on success; 1 not JSON (the error in @p error, at most @p error_capacity bytes, terminated); 2
/// nested deeper than @p maximum_depth.
auto gfx_canonical_json(const char* text,
                        unsigned long long length,
                        unsigned maximum_depth,
                        void* context,
                        void (*output)(void* context, const char* bytes, unsigned long long count),
                        char* error,
                        unsigned long long error_capacity) noexcept -> int;

/// The kinds of values gfx_flatten_json() reports.
enum GfxJsonValueKind
{
    GFX_JSON_NULL = 0,    ///< null (the value is empty).
    GFX_JSON_BOOLEAN = 1, ///< true or false (the value is "true" or "false").
    GFX_JSON_INTEGER = 2, ///< An integer (decimal text).
    GFX_JSON_NUMBER = 3,  ///< Another number (its shortest text).
    GFX_JSON_STRING = 4,  ///< A string (its UTF-8 bytes, unescaped).
    GFX_JSON_EMPTY = 5,   ///< An empty object or array (the value is "{}" or "[]").
};

/// Parses the JSON text in [@p text, @p text + @p length) and reports each leaf through @p visit, in document order: its
/// path (object keys and array indices joined by '/', e.g. "variants/0/source") and value. 0 on success; 1 not JSON (the error
/// in @p error); 2 nested deeper than @p maximum_depth; 3 a key holding '/' (or empty).
auto gfx_flatten_json(const char* text,
                      unsigned long long length,
                      unsigned maximum_depth,
                      void* context,
                      void (*visit)(void* context, const char* path, unsigned long long path_length, int kind, const char* value,
                                    unsigned long long value_length),
                      char* error,
                      unsigned long long error_capacity) noexcept -> int;
