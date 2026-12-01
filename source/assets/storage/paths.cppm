/// @file paths.cppm
/// @brief Paths of the virtual filesystem: normalized once, then compared and hashed as bytes.
///
/// A normalized path is UTF-8, relative to its mount, with '/' separators, no empty, "." or ".." segment, and ASCII letters
/// in lower case: lookups ignore the case of ASCII letters on every platform (other letters compare as written: no Unicode
/// case folding). Refused (untrusted input — mods, downloaded packs — must not leave their mount): rooted paths ("/a",
/// "\\server"), drive letters ("C:"), "..", control characters and < > : " | ? *, invalid UTF-8, more than
/// MAXIMUM_ASSET_PATH_BYTES bytes.
export module gfx.assets.storage:paths;

import std;
import gfx.assets.enums;

export namespace gfx::assets
{

/// @brief Normalizes @p path into @p output (at least MAXIMUM_ASSET_PATH_BYTES bytes); the length written, or why the
///        path is refused. Allocates nothing.
[[nodiscard]] auto normalize_path(std::string_view path,
                                  std::span<char> output) noexcept -> std::expected<std::size_t, PathProblem>;

/// @brief Normalizes @p path into a string.
[[nodiscard]] auto normalize_path(std::string_view path) -> std::expected<std::string, PathProblem>;

/// @brief The hash a pack's path index stores for a normalized path (XXH3, 64 bits).
[[nodiscard]] auto path_hash(std::string_view normalized) noexcept -> std::uint64_t;

} // namespace gfx::assets
