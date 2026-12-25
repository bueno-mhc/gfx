/// @file gpu_records.cppm
/// @brief GPU-visible records described once (asset-manager-design.md §8, answer 19; moved to core for the renderer,
///        render-design.md R5): a record is a list of fields — a name, a type as shaders read it, a byte offset and, for fields
///        packed into a word, a shift and a width. The C++ readers and writers take their offsets from these descriptions, and
///        build-time tools (gfx_asset_shader_records, gfx_renderer_shader_records) write GLSL from the same descriptions
///        (gpu_record_glsl(): a #define per record and field, a struct per record and a loader reading it from a word buffer),
///        so the two cannot drift.
export module gfx.core.gpu_records;

import std;
export import gfx.core.enums;

export namespace gfx
{

/// @brief A field of a GPU-visible record.
struct GpuRecordField
{
    std::string_view name{};                     ///< Its name (snake_case; the GLSL struct member and the #define's suffix).
    GpuFieldType type = GpuFieldType::UINT;      ///< How shaders read it.
    std::uint32_t offset = 0;                    ///< Byte offset of the word (vectors: the first) from the record's start.
    std::uint32_t shift = 0;                     ///< First bit within the word (UINT only).
    std::uint32_t bits = 32;                     ///< Width in bits (UINT only; 32: the whole word).
    std::string_view description{};              ///< What it is (a comment in the GLSL).

    /// @brief Byte offset of the field itself (for fields packed on byte boundaries: the word's offset plus shift / 8).
    [[nodiscard]] constexpr auto byte_offset() const noexcept -> std::uint32_t
    {
        return offset + shift / 8U;
    }

    /// @brief Words the field covers.
    [[nodiscard]] constexpr auto words() const noexcept -> std::uint32_t
    {
        switch (type)
        {
            case GpuFieldType::FLOAT_2:
                return 2U;
            case GpuFieldType::FLOAT_3:
                return 3U;
            case GpuFieldType::FLOAT_4:
                return 4U;
            default:
                return 1U;
        }
    }
};

/// @brief A GPU-visible record: its fields, in order.
struct GpuRecordLayout
{
    std::string_view name{};                      ///< Its name (snake_case, e.g. "geometry_group": GfxGeometryGroup, gfx_geometry_load_group()).
    std::uint32_t bytes = 0;                      ///< Its size (a multiple of 4).
    std::span<const GpuRecordField> fields{};     ///< Its fields.
    std::string_view description{};               ///< What it is.

    /// @brief The field named @p field_name (a compile-time error in constant evaluation when there is none).
    [[nodiscard]] constexpr auto field(std::string_view field_name) const -> const GpuRecordField&
    {
        for (const GpuRecordField& candidate : fields)
        {
            if (candidate.name == field_name)
            {
                return candidate;
            }
        }
        throw std::logic_error{"no such field in the GPU record"};
    }

    /// @brief Whether the description is consistent: size a multiple of 4, fields word-aligned, inside the record, packed
    ///        fields within their word, no two fields sharing bits.
    [[nodiscard]] constexpr auto valid() const noexcept -> bool
    {
        if (bytes == 0 || bytes % 4 != 0 || name.empty())
        {
            return false;
        }
        for (std::size_t index = 0; index < fields.size(); ++index)
        {
            const GpuRecordField& field = fields[index];
            if (field.name.empty() || field.offset % 4 != 0 || field.offset + 4 * field.words() > bytes || field.bits == 0 ||
                field.shift + field.bits > 32 || (field.type != GpuFieldType::UINT && (field.shift != 0 || field.bits != 32)))
            {
                return false;
            }
            for (std::size_t other = 0; other < index; ++other)
            {
                const GpuRecordField& before = fields[other];
                if (before.name == field.name)
                {
                    return false;
                }
                for (std::uint32_t word = 0; word < field.words(); ++word)
                {
                    for (std::uint32_t before_word = 0; before_word < before.words(); ++before_word)
                    {
                        if (field.offset + 4 * word == before.offset + 4 * before_word && field.shift < before.shift + before.bits &&
                            before.shift < field.shift + field.bits)
                        {
                            return false;
                        }
                    }
                }
            }
        }
        return true;
    }
};

/// @brief Reads field @p field of the record at @p record (a little-endian word read, then its bits): the raw 32-bit value
///        (floats as their bits; vectors: the first component, @p component selects another).
[[nodiscard]] auto read_gpu_field(std::span<const std::byte> bytes,
                                  std::size_t record,
                                  const GpuRecordField& field,
                                  std::uint32_t component = 0) noexcept -> std::uint32_t;

/// @brief Writes @p value into field @p field of the record at @p record (the word's other bits kept).
void write_gpu_field(std::span<std::byte> bytes,
                     std::size_t record,
                     const GpuRecordField& field,
                     std::uint32_t value,
                     std::uint32_t component = 0) noexcept;

/// @brief The GLSL of @p records: per record a #define of its bytes and words (GFX_<NAME>_BYTES, _WORDS), a #define per field
///        of its word (GFX_<NAME>_<FIELD>_WORD; packed fields also _SHIFT and _BITS), a struct Gfx<Name> and a loader
///        gfx_load_<name>(uint source, uint word) reading a record that starts at word `word` of buffer `source` through the
///        macro @p word_macro (`<word_macro>(source, word)`), which the including file defines first (`buffer` is a GLSL keyword).
[[nodiscard]] auto gpu_record_glsl(std::span<const GpuRecordLayout> records,
                                   std::string_view word_macro) -> std::string;

} // namespace gfx
