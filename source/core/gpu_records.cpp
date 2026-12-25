/// @file gpu_records.cpp
/// @brief Reading and writing described fields, and their GLSL.
module gfx.core.gpu_records;

import std;
import gfx.core.binary;
import gfx.core.enums;

namespace gfx
{

namespace
{

/// The mask of a field's bits within its word.
[[nodiscard]] auto
field_mask(const GpuRecordField& field) noexcept -> std::uint32_t
{
    return field.bits >= 32 ? 0xFFFFFFFFU : ((1U << field.bits) - 1U) << field.shift;
}

/// "geometry_group" → "GeometryGroup".
[[nodiscard]] auto
pascal_case(std::string_view name) -> std::string
{
    std::string result;
    bool upper = true;
    for (const char character : name)
    {
        if (character == '_')
        {
            upper = true;
            continue;
        }
        result.push_back(upper ? static_cast<char>(std::toupper(static_cast<unsigned char>(character))) : character);
        upper = false;
    }
    return result;
}

/// "geometry_group" → "GEOMETRY_GROUP".
[[nodiscard]] auto
screaming_case(std::string_view name) -> std::string
{
    std::string result;
    for (const char character : name)
    {
        result.push_back(static_cast<char>(std::toupper(static_cast<unsigned char>(character))));
    }
    return result;
}

/// The GLSL expression reading word @p word of the record (relative to `word`) through @p macro.
[[nodiscard]] auto
macro_word(std::string_view macro,
                std::uint32_t word) -> std::string
{
    return word == 0 ? std::format("{}(source, word)", macro) : std::format("{}(source, word + {}u)", macro, word);
}

} // namespace

auto
read_gpu_field(std::span<const std::byte> bytes,
               std::size_t record,
               const GpuRecordField& field,
               std::uint32_t component) noexcept -> std::uint32_t
{
    const auto word = load_little_endian<std::uint32_t>(bytes, record + field.offset + 4U * component);
    return field.bits >= 32 ? word : (word >> field.shift) & ((1U << field.bits) - 1U);
}

void
write_gpu_field(std::span<std::byte> bytes,
                std::size_t record,
                const GpuRecordField& field,
                std::uint32_t value,
                std::uint32_t component) noexcept
{
    const std::size_t at = record + field.offset + 4U * component;
    if (field.bits >= 32)
    {
        store_little_endian<std::uint32_t>(bytes, at, value);
        return;
    }
    const std::uint32_t mask = field_mask(field);
    const auto word = load_little_endian<std::uint32_t>(bytes, at);
    store_little_endian<std::uint32_t>(bytes, at, (word & ~mask) | ((value << field.shift) & mask));
}

auto
gpu_record_glsl(std::span<const GpuRecordLayout> records,
                std::string_view word_macro) -> std::string
{
    const auto word_expression = [word_macro](std::uint32_t word) { return macro_word(word_macro, word); };
    std::string text;
    for (const GpuRecordLayout& record : records)
    {
        const std::string upper = std::format("GFX_{}", screaming_case(record.name));
        const std::string type = std::format("Gfx{}", pascal_case(record.name));
        std::format_to(std::back_inserter(text), "\n// {} ({} bytes).\n", record.description, record.bytes);
        std::format_to(std::back_inserter(text), "#define {}_BYTES {}u\n#define {}_WORDS {}u\n", upper, record.bytes, upper, record.bytes / 4);
        for (const GpuRecordField& field : record.fields)
        {
            const std::string name = std::format("{}_{}", upper, screaming_case(field.name));
            std::format_to(std::back_inserter(text), "#define {}_WORD {}u\n", name, field.offset / 4);
            if (field.bits < 32)
            {
                std::format_to(std::back_inserter(text), "#define {}_SHIFT {}\n#define {}_BITS {}\n", name, field.shift, name, field.bits);
            }
        }
        std::format_to(std::back_inserter(text), "struct {}\n{{\n", type);
        for (const GpuRecordField& field : record.fields)
        {
            const std::array<std::string_view, 5> types{"uint", "float", "vec3", "vec2", "vec4"};
            const std::string_view glsl_type = types[std::to_underlying(field.type)];
            std::format_to(std::back_inserter(text), "    {} {}; // {}\n", glsl_type, field.name, field.description);
        }
        std::format_to(std::back_inserter(text), "}};\n");
        std::format_to(std::back_inserter(text), "{} gfx_load_{}(uint source, uint word)\n{{\n    {} record;\n", type, record.name, type);
        for (const GpuRecordField& field : record.fields)
        {
            const std::uint32_t word = field.offset / 4;
            switch (field.type)
            {
                case GpuFieldType::UINT:
                    if (field.bits >= 32)
                    {
                        std::format_to(std::back_inserter(text), "    record.{} = {};\n", field.name, word_expression(word));
                    }
                    else
                    {
                        std::format_to(std::back_inserter(text), "    record.{} = bitfieldExtract({}, {}, {});\n", field.name, word_expression(word), field.shift, field.bits);
                    }
                    break;
                case GpuFieldType::FLOAT:
                    std::format_to(std::back_inserter(text), "    record.{} = uintBitsToFloat({});\n", field.name, word_expression(word));
                    break;
                case GpuFieldType::FLOAT_2:
                    std::format_to(std::back_inserter(text), "    record.{} = uintBitsToFloat(uvec2({}, {}));\n", field.name, word_expression(word),
                                   word_expression(word + 1));
                    break;
                case GpuFieldType::FLOAT_3:
                    std::format_to(std::back_inserter(text), "    record.{} = uintBitsToFloat(uvec3({}, {}, {}));\n", field.name, word_expression(word),
                                   word_expression(word + 1), word_expression(word + 2));
                    break;
                case GpuFieldType::FLOAT_4:
                    std::format_to(std::back_inserter(text), "    record.{} = uintBitsToFloat(uvec4({}, {}, {}, {}));\n", field.name, word_expression(word),
                                   word_expression(word + 1), word_expression(word + 2), word_expression(word + 3));
                    break;
            }
        }
        std::format_to(std::back_inserter(text), "    return record;\n}}\n");
    }
    return text;
}

} // namespace gfx
