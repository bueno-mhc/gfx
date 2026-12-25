// Core's GPU record descriptions: vectors of two and four floats, their words, their GLSL and their reads and writes.
#include <gtest/gtest.h>

import std;
import gfx.core.gpu_records;

namespace
{

using namespace gfx;

constexpr std::array VECTOR_FIELDS{
    GpuRecordField{.name = "flags", .type = GpuFieldType::UINT, .offset = 0, .shift = 4, .bits = 8, .description = "some bits"},
    GpuRecordField{.name = "offset", .type = GpuFieldType::FLOAT_2, .offset = 4, .description = "a vec2"},
    GpuRecordField{.name = "row", .type = GpuFieldType::FLOAT_4, .offset = 12, .description = "a vec4"},
    GpuRecordField{.name = "scale", .type = GpuFieldType::FLOAT, .offset = 28, .description = "a float"},
};
constexpr GpuRecordLayout VECTOR_RECORD{.name = "test_vectors", .bytes = 32, .fields = VECTOR_FIELDS, .description = "A test record"};
static_assert(VECTOR_RECORD.valid());
static_assert(VECTOR_RECORD.field("row").words() == 4 && VECTOR_RECORD.field("offset").words() == 2);

TEST(GpuRecordsTest, VectorsOfTwoAndFourFloatsCoverTheirWords)
{
    // A field overlapping the vec4's last word is refused; one just after it is accepted.
    constexpr std::array OVERLAPPING{GpuRecordField{.name = "row", .type = GpuFieldType::FLOAT_4, .offset = 0},
                                     GpuRecordField{.name = "last", .type = GpuFieldType::UINT, .offset = 12}};
    constexpr std::array AFTER{GpuRecordField{.name = "row", .type = GpuFieldType::FLOAT_4, .offset = 0},
                               GpuRecordField{.name = "next", .type = GpuFieldType::UINT, .offset = 16}};
    EXPECT_FALSE((GpuRecordLayout{.name = "overlapping", .bytes = 16, .fields = OVERLAPPING}.valid()));
    EXPECT_TRUE((GpuRecordLayout{.name = "after", .bytes = 20, .fields = AFTER}.valid()));
    EXPECT_FALSE((GpuRecordLayout{.name = "short", .bytes = 12, .fields = std::span{AFTER}.first(1)}.valid()));

    // Components are read and written where the description says.
    std::array<std::byte, 64> bytes{};
    write_gpu_field(bytes, 32, VECTOR_RECORD.field("row"), std::bit_cast<std::uint32_t>(2.5F), 3);
    write_gpu_field(bytes, 32, VECTOR_RECORD.field("flags"), 0xAB);
    EXPECT_EQ(std::bit_cast<float>(read_gpu_field(bytes, 32, VECTOR_RECORD.field("row"), 3)), 2.5F);
    EXPECT_EQ(read_gpu_field(bytes, 32, VECTOR_RECORD.field("flags")), 0xABU);
    EXPECT_EQ(bytes[32 + 24], std::byte{0x00}); // 2.5F = 0x40200000, little-endian at bytes 24..27 of the record
    EXPECT_EQ(bytes[32 + 27], std::byte{0x40});
}

TEST(GpuRecordsTest, TheGlslReadsVectorsThroughTheGivenMacro)
{
    const std::string glsl = gpu_record_glsl(std::span{&VECTOR_RECORD, 1}, "READ_WORD");
    for (const std::string_view expected :
         {"#define GFX_TEST_VECTORS_BYTES 32u", "#define GFX_TEST_VECTORS_ROW_WORD 3u", "#define GFX_TEST_VECTORS_FLAGS_SHIFT 4",
          "struct GfxTestVectors", "    vec2 offset; // a vec2", "    vec4 row; // a vec4",
          "record.offset = uintBitsToFloat(uvec2(READ_WORD(source, word + 1u), READ_WORD(source, word + 2u)));",
          "record.row = uintBitsToFloat(uvec4(READ_WORD(source, word + 3u), READ_WORD(source, word + 4u), READ_WORD(source, word + 5u), "
          "READ_WORD(source, word + 6u)));",
          "record.flags = bitfieldExtract(READ_WORD(source, word), 4, 8);", "GfxTestVectors gfx_load_test_vectors(uint source, uint word)"})
    {
        EXPECT_NE(glsl.find(expected), std::string::npos) << expected << "\n" << glsl;
    }
}

} // namespace
