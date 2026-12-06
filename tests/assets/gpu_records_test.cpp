// GPU-visible records described once (AM7.3): fields read and written where their descriptions say, every description of the
// geometry's and the page table's records consistent, inconsistent ones found; the GLSL the build generated
// (gfx/assets/geometry_records.glsl) is the library's text; and the decisions shaders copy operation for operation — error
// codes decoded as scaled mantissas, the level-of-detail test without a square root — agree with their definitions.
#include <gtest/gtest.h>

import std;
import gfx.core.binary;
import gfx.assets;

namespace
{

using namespace gfx;
using namespace gfx::assets;

TEST(GpuRecordsTest, FieldsAreReadAndWrittenWhereTheirDescriptionsSay)
{
    // Whole words, packed fields (the word's other bits kept) and the components of a vector, at a record's offset.
    std::vector<std::byte> bytes(64 + GEOMETRY_GROUP_BYTES, std::byte{0xEE});
    const std::size_t record = 64;
    const GpuRecordLayout& group = GEOMETRY_GROUP_RECORD;
    write_gpu_field(bytes, record, group.field("first_cluster"), 0x12345678U);
    write_gpu_field(bytes, record, group.field("cluster_count"), 0xAB);
    write_gpu_field(bytes, record, group.field("level"), 7);
    write_gpu_field(bytes, record, group.field("mesh"), 0xBEEF);
    write_gpu_field(bytes, record, group.field("center"), std::bit_cast<std::uint32_t>(2.5F), 2);
    EXPECT_EQ(read_gpu_field(bytes, record, group.field("first_cluster")), 0x12345678U);
    EXPECT_EQ(read_gpu_field(bytes, record, group.field("cluster_count")), 0xABU);
    EXPECT_EQ(read_gpu_field(bytes, record, group.field("level")), 7U);
    EXPECT_EQ(read_gpu_field(bytes, record, group.field("mesh")), 0xBEEFU);
    EXPECT_EQ(std::bit_cast<float>(read_gpu_field(bytes, record, group.field("center"), 2)), 2.5F);
    EXPECT_EQ(load_little_endian<std::uint32_t>(std::span<const std::byte>{bytes}, record + 28), 0xBEEF07ABU);
    EXPECT_EQ(load_little_endian<std::uint32_t>(std::span<const std::byte>{bytes}, record + 8), std::bit_cast<std::uint32_t>(2.5F));
    EXPECT_EQ(bytes[record - 1], std::byte{0xEE}) << "nothing written before the record";
    EXPECT_EQ(group.field("level").byte_offset(), 29U);
    EXPECT_EQ(group.field("center").words(), 3U);
}

TEST(GpuRecordsTest, EveryDescriptionIsConsistentAndInconsistentOnesAreFound)
{
    for (const GpuRecordLayout& record : GEOMETRY_GPU_RECORDS)
    {
        EXPECT_TRUE(record.valid()) << record.name;
    }
    for (const GpuRecordLayout& record : GEOMETRY_TABLE_GPU_RECORDS)
    {
        EXPECT_TRUE(record.valid()) << record.name;
    }
    EXPECT_EQ(GEOMETRY_TABLE_RECORD_RECORD.field("flags").offset / 4, GEOMETRY_RECORD_WORDS - 1) << "the flags word is written last";

    const auto valid = [](std::initializer_list<GpuRecordField> fields, std::uint32_t bytes = 16)
    {
        const std::vector<GpuRecordField> stored{fields};
        return GpuRecordLayout{.name = "test", .bytes = bytes, .fields = stored}.valid();
    };
    EXPECT_TRUE(valid({GpuRecordField{.name = "a", .offset = 0, .shift = 0, .bits = 16}, GpuRecordField{.name = "b", .offset = 0, .shift = 16, .bits = 16}}));
    EXPECT_FALSE(valid({GpuRecordField{.name = "a", .offset = 0, .shift = 0, .bits = 16}, GpuRecordField{.name = "b", .offset = 0, .shift = 8, .bits = 16}}))
        << "bits shared";
    EXPECT_FALSE(valid({GpuRecordField{.name = "a", .offset = 2}})) << "not on a word";
    EXPECT_FALSE(valid({GpuRecordField{.name = "a", .type = GpuFieldType::FLOAT_3, .offset = 8}})) << "past the record";
    EXPECT_FALSE(valid({GpuRecordField{.name = "a", .offset = 0, .shift = 24, .bits = 16}})) << "past its word";
    EXPECT_FALSE(valid({GpuRecordField{.name = "a", .type = GpuFieldType::FLOAT, .offset = 0, .shift = 0, .bits = 16}})) << "a packed float";
    EXPECT_FALSE(valid({GpuRecordField{.name = "a", .offset = 0}, GpuRecordField{.name = "a", .offset = 4}})) << "a name twice";
    EXPECT_FALSE(valid({GpuRecordField{.name = "a", .type = GpuFieldType::FLOAT_3, .offset = 0}, GpuRecordField{.name = "b", .offset = 8}})) << "inside a vector";
    EXPECT_FALSE(valid({GpuRecordField{.name = "a", .offset = 0}}, 18)) << "a size not of words";
}

TEST(GpuRecordsTest, TheGeneratedGlslIsTheLibrarys)
{
    // The build writes the file with gfx_asset_shader_records from the same descriptions: the text must be today's.
    const std::filesystem::path path{GFX_TEST_GEOMETRY_RECORDS_GLSL};
    std::ifstream file{path, std::ios::binary};
    ASSERT_TRUE(file) << path.string();
    const std::string generated{std::istreambuf_iterator<char>{file}, std::istreambuf_iterator<char>{}};
    const std::string expected = geometry_records_glsl();
    EXPECT_EQ(generated, expected);
    // What shaders rely on is there: loaders, the page table's flags, the mantissas.
    for (const std::string_view text : {"GfxGeometryGroup gfx_load_geometry_group(uint source, uint word)", "#define GFX_GEOMETRY_RECORD_LIVE 0x00000001u",
                                        "#define GFX_GEOMETRY_TABLE_RECORD_FLAGS_WORD 7u", "const uint GFX_GEOMETRY_ERROR_MANTISSAS[256]",
                                        "#define GFX_GEOMETRY_NODE_CHILD_KIND_SHIFT 24"})
    {
        EXPECT_NE(expected.find(text), std::string::npos) << text;
    }
}

TEST(GeometryDecisionTest, ErrorCodesDecodeAsScaledMantissas)
{
    // Shaders decode a code as ldexp(mantissa[code % steps], code / steps − offset) with the mantissas of one power of two:
    // the same float as the CPU for every code, and the scale is increasing.
    std::array<float, GEOMETRY_ERROR_STEPS> mantissas{};
    for (std::uint32_t step = 0; step < GEOMETRY_ERROR_STEPS; ++step)
    {
        mantissas[step] = geometry_error_value(GEOMETRY_ERROR_OFFSET * GEOMETRY_ERROR_STEPS + step);
        ASSERT_GE(mantissas[step], 1.0F);
        ASSERT_LT(mantissas[step], 2.0F);
    }
    EXPECT_EQ(geometry_error_value(0), 0.0F);
    EXPECT_TRUE(std::isinf(geometry_error_value(GEOMETRY_ERROR_INFINITE)));
    float previous = 0.0F;
    for (std::uint32_t code = 1; code < GEOMETRY_ERROR_INFINITE; ++code)
    {
        const float value = geometry_error_value(code);
        const float scaled = std::ldexp(mantissas[code % GEOMETRY_ERROR_STEPS], static_cast<int>(code / GEOMETRY_ERROR_STEPS) - static_cast<int>(GEOMETRY_ERROR_OFFSET));
        ASSERT_EQ(std::bit_cast<std::uint32_t>(value), std::bit_cast<std::uint32_t>(scaled)) << "code " << code;
        if (std::isnormal(previous) && std::isnormal(value))
        {
            ASSERT_GT(value, previous) << "code " << code;
        }
        previous = value;
        // A code covers the errors it stands for, rounded up (one step more).
        if (std::isnormal(value) && code + 2 < GEOMETRY_ERROR_INFINITE && std::isnormal(geometry_error_value(code - 1)))
        {
            ASSERT_GE(geometry_error_value(geometry_error_code(value)), value) << "code " << code;
        }
    }
}

TEST(GeometryDecisionTest, TheDecisionWithoutASquareRootAgreesWithTheDistanceForm)
{
    // geometry_lod_ok() as t ≤ near or (t + r)² ≤ d² decides as e × scale ≤ max(|d| − r, near) evaluated exactly, except
    // within rounding of the boundary; the near distance and infinite errors as defined.
    std::mt19937 random{20261206};
    std::uniform_real_distribution<float> coordinate{-50.0F, 50.0F};
    std::uniform_real_distribution<float> exponent{-12.0F, 4.0F};
    std::uint32_t near_boundary = 0;
    std::uint32_t decided = 0;
    for (std::uint32_t sample = 0; sample < 200000; ++sample)
    {
        const GeometrySphere sphere{.center = {coordinate(random), coordinate(random), coordinate(random)}, .radius = std::exp2(exponent(random))};
        GeometryLodView view{.camera = {coordinate(random), coordinate(random), coordinate(random)}, .lod_scale = 810.0F, .near_distance = 0.05F};
        double squared = 0.0;
        for (std::size_t axis = 0; axis < 3; ++axis)
        {
            const double difference = static_cast<double>(sphere.center[axis]) - view.camera[axis];
            squared += difference * difference;
        }
        // Errors around the boundary half the time.
        const double distance = std::max(std::sqrt(squared) - sphere.radius, static_cast<double>(view.near_distance));
        float error = std::exp2(exponent(random)) * 0.01F;
        if (sample % 2 == 0)
        {
            error = static_cast<float>(distance / view.lod_scale * (1.0 + 1e-3 * coordinate(random) / 50.0));
        }
        const double threshold = static_cast<double>(error) * view.lod_scale;
        const bool exact = threshold <= distance;
        if (std::abs(threshold - distance) <= 1e-5 * std::max(distance, threshold))
        {
            ++near_boundary;
            continue;
        }
        ++decided;
        ASSERT_EQ(geometry_lod_ok(sphere, error, view), exact) << "sample " << sample;
    }
    EXPECT_GT(decided, 150000U);
    EXPECT_GT(near_boundary, 0U);
    const GeometrySphere sphere{.center = {0.0F, 0.0F, 0.0F}, .radius = 1.0F};
    const GeometryLodView inside{.camera = {0.5F, 0.0F, 0.0F}, .lod_scale = 100.0F, .near_distance = 0.25F};
    EXPECT_TRUE(geometry_lod_ok(sphere, 0.0025F, inside)) << "within the near distance";
    EXPECT_FALSE(geometry_lod_ok(sphere, 0.0026F, inside));
    EXPECT_FALSE(geometry_lod_ok(sphere, std::numeric_limits<float>::infinity(), inside));
    EXPECT_FALSE(geometry_lod_ok(sphere, std::numeric_limits<float>::infinity(), GeometryLodView{.camera = {1e30F, 0.0F, 0.0F}}));
}

} // namespace
