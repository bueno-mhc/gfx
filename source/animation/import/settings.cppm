/// @file settings.cppm
/// @brief What the asset compiler is told beyond the sources: the scale, the influences per vertex, how keys are stored and
///        reduced, and per clip its name, loop mode, root motion, events and float curves. Read from a JSON file next to
///        the sources (docs/animation-design.md §2.4); every problem reported with its JSON path. Errors of importers and
///        of the compiler are values (ImportError): a bad file is a normal outcome for an importer.
/// @code
/// {
///   "scale": 1.0, "maximum_influences": 4, "encoding": "QUANTIZED", "tolerance": 0.0001, "tolerance_distance": 1.0,
///   "skeleton": "hero",
///   "clips": {
///     "Armature|Walk": { "name": "walk", "loop": "LOOP", "root_motion": "TRANSLATION_AND_YAW", "root_joint": "pelvis",
///                        "events": [ { "time": 0.25, "name": "footstep", "payload": 1 } ],
///                        "curves": [ { "name": "foot_contact_l", "interpolation": "STEP", "keys": [[0.0, 1.0], [0.5, 0.0]] } ] }
///   }
/// }
/// @endcode
export module gfx.animation.import:settings;

import std;
import gfx.animation;

export namespace gfx::animation
{

/// @brief Why an import or a compilation failed: the source, where in it, what, and what to do instead.
struct ImportError
{
    std::string source{};     ///< The file or name concerned.
    std::string location{};   ///< Where in it (a JSON path, a node, a line), may be empty.
    std::string problem{};    ///< What is wrong.
    std::string suggestion{}; ///< What to do instead, may be empty.
};

/// @brief "<source>[ (<location>)]: <problem>[ — <suggestion>]".
[[nodiscard]] auto describe_import_error(const ImportError& error) -> std::string;

/// @brief An event a clip gets.
struct EventSettings
{
    float time = 0.0F;         ///< Seconds.
    std::string name{};        ///< Its name.
    std::uint32_t payload = 0; ///< The application's value.
};

/// @brief A float curve a clip gets.
struct CurveSettings
{
    std::string name{};                                  ///< Its name.
    Interpolation interpolation = Interpolation::LINEAR; ///< STEP or LINEAR.
    std::vector<float> times{};                          ///< Increasing.
    std::vector<float> values{};                         ///< One per time.
};

/// @brief What a source clip becomes.
struct ClipSettings
{
    std::string source{};                         ///< The clip's name in the sources.
    std::string name{};                           ///< Its name in the asset (empty: the source's).
    bool skip = false;                            ///< Left out of the asset.
    std::optional<LoopMode> loop{};               ///< Its loop mode (empty: AssetSettings::loop).
    std::optional<float> duration{};              ///< Its duration (empty: its last key's time).
    RootMotionMode root_motion = RootMotionMode::NONE; ///< What to extract.
    std::string root_joint{};                     ///< The joint root motion is taken from (empty: the first root).
    std::vector<EventSettings> events{};          ///< Its events.
    std::vector<CurveSettings> curves{};          ///< Its float curves.
};

/// @brief What the compiler does with the sources.
struct AssetSettings
{
    float scale = 1.0F;                           ///< Times the sources' units (after their own unit scale): meters.
    std::uint32_t maximum_influences = 4;         ///< 4 or 8: the largest kept, renormalized.
    KeyEncoding encoding = KeyEncoding::QUANTIZED; ///< How clips store their keys.
    float tolerance = 1.0e-4F;                    ///< Keyframe reduction: meters of error allowed (0: keep every key).
    float tolerance_distance = 1.0F;              ///< Rotations and scales are judged at least this far from their joint.
    float maximum_rotation_step = 0.26179939F;    ///< Radians between rotation keys before keys are inserted (normalized
                                                  ///< linear interpolation follows the source's spherical one within it).
    LoopMode loop = LoopMode::LOOP;               ///< Clips' loop mode unless their settings say.
    std::string skeleton{};                       ///< The skeleton's name in the asset (empty: the first source's file name).
    bool meshes = true;                           ///< Whether meshes and skins are compiled.
    bool clips = true;                            ///< Whether clips are compiled.
    std::vector<ClipSettings> clip_settings{};    ///< Per source clip.

    /// @brief The settings of the source clip @p source, or nullptr.
    [[nodiscard]] auto find_clip(std::string_view source) const noexcept -> const ClipSettings*;
};

/// @brief The settings of the JSON text @p json (the format above; unknown keys are errors, with their path).
[[nodiscard]] auto read_asset_settings(std::string_view json,
                                       std::string_view source = "settings") -> std::expected<AssetSettings, ImportError>;

} // namespace gfx::animation
