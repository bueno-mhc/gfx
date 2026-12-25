/// @file ies.cppm
/// @brief Photometric profiles: IES LM-63 files (type C, the type of building luminaires) read from bytes — the asset manager or
///        the application reads the file — into the intensity distribution they measure, and its table as the light shaders sample
///        it (IES_TABLE_VERTICAL × IES_TABLE_HORIZONTAL values divided by the largest, the light's intensity scaling it).
export module gfx.renderer:ies;

import std;
import gfx.renderer.records;

export namespace gfx::renderer
{

/// @brief Why an IES file was refused: the line where reading stopped and what was wrong.
struct IesError
{
    std::size_t line = 0;    ///< 1-based line (0: before the first line).
    std::string message{};   ///< What was wrong.
};

/// @brief An IES file's intensity distribution (type C): candela values for each pair of a horizontal angle (around the
///        luminaire's axis, 0° to 360°, with the file's symmetry) and a vertical angle (from the nadir, 0°, to the zenith, 180°).
struct IesProfile
{
    std::vector<std::string> keywords{};       ///< The header's keyword lines ("[MANUFAC] ...", up to MAXIMUM_IES_KEYWORDS).
    double lumens = 0.0;                       ///< The lamps' rated lumens (0: absolute photometry).
    std::vector<double> vertical_angles{};     ///< Increasing, within [0, 180] degrees.
    std::vector<double> horizontal_angles{};   ///< Increasing, from 0 to 0, 90, 180 or 360 degrees (the file's symmetry).
    std::vector<double> candela{};             ///< Horizontal angle after horizontal angle, the vertical angles of each in order.
    double maximum_candela = 0.0;              ///< The largest value (the table's 1).

    /// @brief The intensity in candela toward the vertical angle @p vertical and horizontal angle @p horizontal (degrees),
    ///        interpolated bilinearly, the file's symmetry applied; 0 outside its vertical angles.
    [[nodiscard]] auto intensity(double vertical,
                                 double horizontal) const noexcept -> double;

    /// @brief The table the shaders sample: column c at vertical angle 180 c / (IES_TABLE_VERTICAL − 1), row r at horizontal
    ///        angle 360 r / IES_TABLE_HORIZONTAL, each value intensity / maximum_candela; IES_TABLE_VALUES values row after row.
    [[nodiscard]] auto resampled() const -> std::vector<float>;
};

/// @brief Reads an IES LM-63 file (any of its versions) from its bytes. TILT=NONE and TILT=INCLUDE are read (a tilt is ignored:
///        the profile is used as measured); TILT=<file> is refused (a profile is read from its own bytes only), as are photometric
///        types other than C, angles that do not increase or leave their range, and missing or negative values.
[[nodiscard]] auto read_ies_profile(std::span<const std::byte> bytes) -> std::expected<IesProfile, IesError>;

/// @brief The value of a profile's table (IesProfile::resampled()) toward the vertical and horizontal angles (degrees), interpolated
///        bilinearly as the light shaders do (vertical clamped, horizontal wrapping around).
[[nodiscard]] auto ies_table_lookup(std::span<const float> table,
                                    double vertical,
                                    double horizontal) noexcept -> double;

} // namespace gfx::renderer
