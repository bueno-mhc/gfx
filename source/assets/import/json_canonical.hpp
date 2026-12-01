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
