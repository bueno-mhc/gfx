/// @file errors.cppm
/// @brief Errors of the asset libraries.
///
/// Two kinds, as in every gfx library (docs/asset-manager-design.md Q3):
/// - **AssetError** (a value): why an asset failed or a source could not serve it. Loading failures are never thrown: the
///   asset's state becomes LOAD_FAILED, its consumers get the type's placeholder, and AssetManager::error() returns this value.
///   Readers, decoders and sources return std::expected<..., AssetError>. Its message is static text (a string literal),
///   so failing allocates nothing.
/// - **AssetManagerError** (an exception, a gfx::Error): misuse at setup — registering a type twice, requesting a type
///   never registered, a configuration that cannot work — naming the subsystem, the operation, every problem found and a
///   suggestion. gfx::BackendCapabilityError (core) for what a device or backend lacks (throw_unsupported()).
/// @code
/// [gfx::assets::CORE] AssetManager::register_type: 'Texture' is registered already
///   Suggestion: register each asset type once, before the first request.
///   Location: source/assets/core/manager.cpp:410 (register_type_operations)
/// @endcode
export module gfx.assets.errors;

import std;
export import gfx.core.errors;
import gfx.assets.enums;
import gfx.assets.handles;

export namespace gfx::assets
{

/// @brief Why an asset failed, as a value.
struct AssetError
{
    AssetErrorCode code = AssetErrorCode::NONE; ///< What went wrong (NONE: nothing).
    std::string_view message{};                 ///< Static text saying more (a literal: it outlives every manager).
    AssetGuid guid{};                           ///< The asset concerned (nil when none).

    /// @brief Whether this says something went wrong.
    [[nodiscard]] constexpr explicit operator bool() const noexcept
    {
        return code != AssetErrorCode::NONE;
    }
};

/// @brief Describes a misuse of the asset libraries.
struct AssetManagerErrorDescription
{
    AssetSubsystem subsystem = AssetSubsystem::CORE; ///< The part of the libraries that refused.
    std::string operation{};                         ///< The operation, e.g. "AssetManager::register_type".
    std::vector<std::string> problems{};             ///< Every problem found (at least one).
    std::string suggestion{};                        ///< What to do instead; may be empty.
};

/// @brief Thrown when an operation of the asset libraries is misused (setup and configuration, never loading).
class AssetManagerError : public Error
{
public:
    /// @param description What failed, why, and what to do instead.
    /// @param location    Where the error was raised (defaults to the caller).
    explicit AssetManagerError(AssetManagerErrorDescription description,
                               std::source_location location = std::source_location::current());

    /// @brief The subsystem that refused.
    [[nodiscard]] auto subsystem() const noexcept -> AssetSubsystem;

    /// @brief Every problem found.
    [[nodiscard]] auto problems() const noexcept -> std::span<const std::string>;

    /// @brief What to do instead; may be empty.
    [[nodiscard]] auto suggestion() const noexcept -> std::string_view;

private:
    AssetSubsystem m_subsystem{};
    std::vector<std::string> m_problems{};
    std::string m_suggestion{};
};

/// @brief Throws gfx::BackendCapabilityError: @p subsystem cannot do @p capability for @p operation.
[[noreturn]] void throw_unsupported(AssetSubsystem subsystem,
                                    std::string_view operation,
                                    std::string_view capability,
                                    std::string_view reason,
                                    std::string_view suggestion,
                                    std::source_location location = std::source_location::current());

} // namespace gfx::assets
