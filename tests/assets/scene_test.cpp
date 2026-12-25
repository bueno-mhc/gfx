// Scenes, meshes and materials (AM5.1): scene.cgltf on GLB, data-URI and external-file documents written here (materials,
// embedded images, node matrices decomposed, unindexed and normalized attributes, sparse accessors, Draco and meshopt
// compression), through the conformance harness; MeshAsset and MaterialAsset round-tripped and refused when damaged; scenes
// cooked into meshes, materials and textures (deterministic on any number of threads) and loaded through a pack and the
// AssetManager, a mesh's materials and a material's textures reached through their dependency handles.
#include "scene_writers.hpp"

#include <gtest/gtest.h>

import std;
import gfx.core.binary;
import gfx.core.jobs;
import gfx.assets.import;
import gfx.tests.assets_support;

#include "import_conformance.hpp"

namespace
{

using namespace gfx;
using namespace gfx::assets;
using gfx::tests::ScratchDirectory;
using gfx::tests::text_bytes;
using gfx::tests::write_png;

/// The test's name, for scratch directories.
auto
test_name() -> std::string
{
    const testing::TestInfo* information = testing::UnitTest::GetInstance()->current_test_info();
    return std::format("{}_{}", information->test_suite_name(), information->name());
}

/// Base64 of @p bytes.
auto
base64(std::span<const std::byte> bytes) -> std::string
{
    static constexpr std::string_view ALPHABET = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string text;
    for (std::size_t at = 0; at < bytes.size(); at += 3)
    {
        const std::uint32_t a = std::to_integer<std::uint32_t>(bytes[at]);
        const std::uint32_t b = at + 1 < bytes.size() ? std::to_integer<std::uint32_t>(bytes[at + 1]) : 0;
        const std::uint32_t c = at + 2 < bytes.size() ? std::to_integer<std::uint32_t>(bytes[at + 2]) : 0;
        const std::uint32_t word = (a << 16U) | (b << 8U) | c;
        text += ALPHABET[(word >> 18U) & 63U];
        text += ALPHABET[(word >> 12U) & 63U];
        text += at + 1 < bytes.size() ? ALPHABET[(word >> 6U) & 63U] : '=';
        text += at + 2 < bytes.size() ? ALPHABET[word & 63U] : '=';
    }
    return text;
}

/// The bytes of @p values.
auto
bytes_of(const std::ranges::contiguous_range auto& values) -> std::vector<std::byte>
{
    const std::span bytes = std::as_bytes(std::span{values});
    return {bytes.begin(), bytes.end()};
}

/// A glTF document under construction: one binary buffer, its views and accessors, and the rest as JSON fragments.
class GltfBuilder
{
public:
    /// A view of @p bytes appended to the buffer (4-byte aligned); its index.
    auto view(std::span<const std::byte> bytes,
              std::string extra = {}) -> std::size_t
    {
        while (m_binary.size() % 4 != 0)
        {
            m_binary.push_back(std::byte{0});
        }
        m_views.push_back(std::format(R"({{"buffer":0,"byteOffset":{},"byteLength":{}{}}})", m_binary.size(), bytes.size(), extra));
        m_binary.insert(m_binary.end(), bytes.begin(), bytes.end());
        return m_views.size() - 1;
    }

    /// An accessor; its index. @p view: -1 for none (Draco, sparse over zeros).
    auto accessor(int view,
                  int component_type,
                  std::size_t count,
                  std::string_view type,
                  std::string extra = {}) -> std::size_t
    {
        const std::string source = view >= 0 ? std::format(R"("bufferView":{},)", view) : std::string{};
        m_accessors.push_back(std::format(R"({{{}"componentType":{},"count":{},"type":"{}"{}}})", source, component_type, count, type, extra));
        return m_accessors.size() - 1;
    }

    std::vector<std::string> meshes{};
    std::vector<std::string> materials{};
    std::vector<std::string> nodes{};
    std::vector<std::string> images{};
    std::vector<std::string> textures{};
    std::string extensions{};

    /// The JSON, its buffer at @p uri (empty: the GLB's binary chunk).
    [[nodiscard]] auto json(std::string_view uri) const -> std::string
    {
        const auto list = [](const std::vector<std::string>& items)
        {
            std::string joined;
            for (const std::string& item : items)
            {
                joined += (joined.empty() ? "" : ",") + item;
            }
            return "[" + joined + "]";
        };
        const std::string buffer = uri.empty() ? std::format(R"({{"byteLength":{}}})", m_binary.size())
                                               : std::format(R"({{"byteLength":{},"uri":"{}"}})", m_binary.size(), uri);
        std::string text = std::format(R"({{"asset":{{"version":"2.0"}},"scene":0,"scenes":[{{"nodes":[0]}}],"buffers":[{}],"bufferViews":{},"accessors":{})", buffer,
                                       list(m_views), list(m_accessors));
        const auto add = [&](std::string_view name, const std::vector<std::string>& items)
        {
            if (!items.empty())
            {
                text += std::format(R"(,"{}":{})", name, list(items));
            }
        };
        add("meshes", meshes);
        add("materials", materials);
        add("nodes", nodes);
        add("images", images);
        add("textures", textures);
        text += extensions;
        return text + "}";
    }

    /// The document as a GLB.
    [[nodiscard]] auto glb() const -> std::vector<std::byte>
    {
        std::string text = json("");
        while (text.size() % 4 != 0)
        {
            text += ' ';
        }
        std::vector<std::byte> binary = m_binary;
        while (binary.size() % 4 != 0)
        {
            binary.push_back(std::byte{0});
        }
        std::vector<std::byte> glb(12);
        const auto put = [&](std::uint32_t value)
        {
            std::array<std::byte, 4> stored{};
            store_little_endian<std::uint32_t>(stored, 0, value);
            glb.insert(glb.end(), stored.begin(), stored.end());
        };
        glb[0] = std::byte{'g'};
        glb[1] = std::byte{'l'};
        glb[2] = std::byte{'T'};
        glb[3] = std::byte{'F'};
        store_little_endian<std::uint32_t>(glb, 4, 2);
        put(static_cast<std::uint32_t>(text.size()));
        put(0x4E4F534AU);
        const std::vector<std::byte> json_bytes = text_bytes(text);
        glb.insert(glb.end(), json_bytes.begin(), json_bytes.end());
        put(static_cast<std::uint32_t>(binary.size()));
        put(0x004E4942U);
        glb.insert(glb.end(), binary.begin(), binary.end());
        store_little_endian<std::uint32_t>(glb, 8, static_cast<std::uint32_t>(glb.size()));
        return glb;
    }

    /// The document as .gltf with its buffer in a data URI.
    [[nodiscard]] auto embedded() const -> std::vector<std::byte>
    {
        return text_bytes(json("data:application/octet-stream;base64," + base64(m_binary)));
    }

    /// The buffer's bytes.
    [[nodiscard]] auto binary() const -> const std::vector<std::byte>&
    {
        return m_binary;
    }

private:
    std::vector<std::byte> m_binary{};
    std::vector<std::string> m_views{};
    std::vector<std::string> m_accessors{};
};

constexpr int FLOAT = 5126;
constexpr int UNSIGNED_SHORT = 5123;
constexpr int UNSIGNED_INT = 5125;
constexpr int UNSIGNED_BYTE = 5121;

/// The 4 × 4 RGBA image the scenes embed.
auto
scene_image() -> std::vector<std::byte>
{
    std::vector<std::byte> samples(4 * 4 * 4);
    for (std::size_t at = 0; at < samples.size(); ++at)
    {
        samples[at] = static_cast<std::byte>(at * 13 % 256);
    }
    return write_png(4, 4, 4, 8, samples);
}

/// The scene of the tests: a textured quad (indexed, material 0) under a root node with a matrix, a colored triangle
/// (unindexed, normalized colors, no material) under a child with TRS.
auto
build_scene(GltfBuilder& builder) -> void
{
    const std::array<float, 12> positions{0, 0, 0, 1, 0, 0, 1, 1, 0, 0, 1, 0};
    const std::array<float, 12> normals{0, 0, 1, 0, 0, 1, 0, 0, 1, 0, 0, 1};
    const std::array<float, 8> uvs{0, 0, 1, 0, 1, 1, 0, 1};
    const std::array<std::uint16_t, 6> indices{0, 1, 2, 0, 2, 3};
    const auto position_view = static_cast<int>(builder.view(bytes_of(std::span{positions})));
    const auto normal_view = static_cast<int>(builder.view(bytes_of(std::span{normals})));
    const auto uv_view = static_cast<int>(builder.view(bytes_of(std::span{uvs})));
    const auto index_view = static_cast<int>(builder.view(bytes_of(std::span{indices})));
    const std::size_t position = builder.accessor(position_view, FLOAT, 4, "VEC3", R"(,"min":[0,0,0],"max":[1,1,0])");
    const std::size_t normal = builder.accessor(normal_view, FLOAT, 4, "VEC3");
    const std::size_t uv = builder.accessor(uv_view, FLOAT, 4, "VEC2");
    const std::size_t index = builder.accessor(index_view, UNSIGNED_SHORT, 6, "SCALAR");
    builder.meshes.push_back(std::format(R"({{"name":"quad","primitives":[{{"attributes":{{"POSITION":{},"NORMAL":{},"TEXCOORD_0":{}}},"indices":{},"material":0}}]}})",
                                         position, normal, uv, index));
    const std::array<float, 9> triangle{0, 0, 1, 1, 0, 1, 0, 1, 1};
    const std::array<std::uint8_t, 12> colors{255, 0, 0, 0, 0, 255, 0, 0, 0, 0, 255, 0};
    const std::size_t corner = builder.accessor(static_cast<int>(builder.view(bytes_of(std::span{triangle}))), FLOAT, 3, "VEC3", R"(,"min":[0,0,1],"max":[1,1,1])");
    const std::size_t color = builder.accessor(static_cast<int>(builder.view(bytes_of(std::span{colors}), R"(,"byteStride":4)")), UNSIGNED_BYTE, 3, "VEC3",
                                               R"(,"normalized":true)");
    builder.meshes.push_back(std::format(R"({{"name":"triangle","primitives":[{{"attributes":{{"POSITION":{},"COLOR_0":{}}}}}]}})", corner, color));
    const std::vector<std::byte> png = scene_image();
    const std::size_t image_view = builder.view(png);
    builder.images.push_back(std::format(R"({{"name":"albedo","bufferView":{},"mimeType":"image/png"}})", image_view));
    builder.textures.emplace_back(R"({"source":0})");
    builder.materials.emplace_back(
        R"({"name":"painted","pbrMetallicRoughness":{"baseColorFactor":[1,0.5,0.25,1],"baseColorTexture":{"index":0},"metallicFactor":0.25,"roughnessFactor":0.75},)"
        R"("normalTexture":{"index":0,"scale":0.5},"emissiveFactor":[0.1,0.2,0.3],"alphaMode":"MASK","alphaCutoff":0.4,"doubleSided":true,)"
        R"("extensions":{"KHR_materials_emissive_strength":{"emissiveStrength":2}}})");
    builder.nodes.emplace_back(R"({"name":"root","mesh":0,"children":[1],"matrix":[0,0,-2,0, 0,2,0,0, 2,0,0,0, 1,2,3,1]})");
    builder.nodes.emplace_back(R"({"name":"child","mesh":1,"translation":[0,1,0],"rotation":[0,0,0.6,0.8],"scale":[1,3,1]})");
    builder.extensions = R"(,"extensionsUsed":["KHR_materials_emissive_strength"])";
}

/// The triangles of @p primitive as position triples, each rotated to start at its smallest corner, sorted.
auto
triangles_of(const ImportedPrimitive& primitive) -> std::vector<std::array<std::array<float, 3>, 3>>
{
    std::vector<std::array<std::array<float, 3>, 3>> triangles;
    for (std::size_t at = 0; at + 2 < primitive.indices.size(); at += 3)
    {
        std::array<std::array<float, 3>, 3> triangle{primitive.positions[primitive.indices[at]], primitive.positions[primitive.indices[at + 1]],
                                                     primitive.positions[primitive.indices[at + 2]]};
        std::ranges::rotate(triangle, std::ranges::min_element(triangle));
        triangles.push_back(triangle);
    }
    std::ranges::sort(triangles);
    return triangles;
}

// ================================================================================================= Importing

TEST(SceneImportTest, GlbScenesAreReadWithTheirMaterialsImagesAndNodes)
{
    GltfBuilder builder;
    build_scene(builder);
    const std::vector<std::byte> glb = builder.glb();
    const std::unique_ptr<SceneImporter> importer = make_gltf_importer();
    EXPECT_EQ(importer->probe(glb, "x.bin"), ProbeResult::CERTAIN);
    const std::expected<ImportedScene, ImportError> scene = importer->import({.bytes = glb, .path = "scene.glb"}, {}, {});
    ASSERT_TRUE(scene) << scene.error().message;
    ASSERT_EQ(scene->meshes.size(), 2U);
    const ImportedPrimitive& quad = scene->meshes[0].primitives.at(0);
    EXPECT_EQ(scene->meshes[0].name, "quad");
    EXPECT_EQ(quad.positions, (std::vector<std::array<float, 3>>{{0, 0, 0}, {1, 0, 0}, {1, 1, 0}, {0, 1, 0}}));
    EXPECT_EQ(quad.normals.size(), 4U);
    EXPECT_EQ(quad.uv0[2], (std::array<float, 2>{1, 1}));
    EXPECT_EQ(quad.indices, (std::vector<std::uint32_t>{0, 1, 2, 0, 2, 3}));
    EXPECT_EQ(quad.material, 0U);
    const ImportedPrimitive& triangle = scene->meshes[1].primitives.at(0);
    EXPECT_EQ(triangle.indices, (std::vector<std::uint32_t>{0, 1, 2}));
    EXPECT_EQ(triangle.colors, (std::vector<std::array<float, 4>>{{1, 0, 0, 1}, {0, 1, 0, 1}, {0, 0, 1, 1}}));
    EXPECT_EQ(triangle.material, NO_IMPORTED_INDEX);

    // The material and its image.
    ASSERT_EQ(scene->materials.size(), 1U);
    const ImportedMaterial& material = scene->materials[0];
    EXPECT_EQ(material.base_color, (std::array<float, 4>{1, 0.5F, 0.25F, 1}));
    EXPECT_EQ(material.metallic, 0.25F);
    EXPECT_EQ(material.roughness, 0.75F);
    EXPECT_EQ(material.normal_scale, 0.5F);
    EXPECT_EQ(material.emissive_strength, 2.0F);
    EXPECT_EQ(material.alpha_mode, MaterialAlphaMode::MASK);
    EXPECT_EQ(material.alpha_cutoff, 0.4F);
    EXPECT_EQ(material.flags, MaterialFlag::DOUBLE_SIDED);
    EXPECT_EQ(material.textures[std::to_underlying(MaterialTexture::BASE_COLOR)].image, 0U);
    EXPECT_EQ(material.textures[std::to_underlying(MaterialTexture::NORMAL)].image, 0U);
    EXPECT_EQ(material.textures[std::to_underlying(MaterialTexture::EMISSIVE)].image, NO_IMPORTED_INDEX);
    ASSERT_EQ(scene->images.size(), 1U);
    EXPECT_EQ(scene->images[0].bytes, scene_image());
    EXPECT_EQ(scene->images[0].mime_type, "image/png");

    // Nodes: the matrix decomposed (90° about Y, scale 2), the child's TRS as given.
    ASSERT_EQ(scene->nodes.size(), 2U);
    const ImportedSceneNode& root = scene->nodes[0];
    EXPECT_EQ(root.translation, (std::array<float, 3>{1, 2, 3}));
    EXPECT_EQ(root.scale, (std::array<float, 3>{2, 2, 2}));
    EXPECT_NEAR(root.rotation[1], std::sqrt(0.5F), 1e-6F);
    EXPECT_NEAR(root.rotation[3], std::sqrt(0.5F), 1e-6F);
    EXPECT_NEAR(root.rotation[0], 0.0F, 1e-6F);
    EXPECT_EQ(root.mesh, 0U);
    EXPECT_EQ(scene->nodes[1].parent, 0U);
    EXPECT_EQ(scene->nodes[1].rotation, (std::array<float, 4>{0, 0, 0.6F, 0.8F}));
    EXPECT_EQ(scene->nodes[1].scale, (std::array<float, 3>{1, 3, 1}));

    // A scale applies to positions and translations.
    const std::expected<ImportedScene, ImportError> scaled = importer->import({.bytes = glb, .path = "scene.glb"}, {.scale = 0.5F}, {});
    ASSERT_TRUE(scaled);
    EXPECT_EQ(scaled->meshes[0].primitives[0].positions[2], (std::array<float, 3>{0.5F, 0.5F, 0}));
    EXPECT_EQ(scaled->nodes[0].translation, (std::array<float, 3>{0.5F, 1, 1.5F}));
}

TEST(SceneImportTest, ExternalBuffersAndImagesComeThroughTheFileSource)
{
    // A .gltf naming its buffer and an image as files beside it: read through the FileSource, refused without one or outside
    // its root.
    const ScratchDirectory directory{test_name()};
    GltfBuilder builder;
    build_scene(builder);
    builder.images[0] = R"({"uri":"textures/albedo%20map.png"})";
    const std::filesystem::path root = directory.path() / "project";
    std::filesystem::create_directories(root / "textures");
    gfx::tests::write_file(directory.file("project/scene.bin"), builder.binary());
    gfx::tests::write_file(directory.file("project/textures/albedo map.png"), scene_image());
    const std::vector<std::byte> text = text_bytes(builder.json("scene.bin"));
    const std::string path = directory.file("project/scene.gltf");
    const FileSource files{directory.file("project")};
    const std::unique_ptr<SceneImporter> importer = make_gltf_importer();
    EXPECT_EQ(importer->probe(text, path), ProbeResult::POSSIBLE);
    const std::expected<ImportedScene, ImportError> scene = importer->import({.bytes = text, .path = path}, {}, ImportContext{.files = &files});
    ASSERT_TRUE(scene) << scene.error().message;
    EXPECT_EQ(scene->images[0].bytes, scene_image());
    EXPECT_EQ(scene->meshes[0].primitives[0].indices.size(), 6U);
    EXPECT_EQ(files.files_read().size(), 2U);

    const std::expected<ImportedScene, ImportError> alone = importer->import({.bytes = text, .path = path}, {}, {});
    ASSERT_FALSE(alone);
    EXPECT_EQ(alone.error().code, ImportErrorCode::INPUT_OUTPUT);
    const std::vector<std::byte> escaping = text_bytes(builder.json("../outside.bin"));
    const std::expected<ImportedScene, ImportError> outside = importer->import({.bytes = escaping, .path = path}, {}, ImportContext{.files = &files});
    ASSERT_FALSE(outside);
    EXPECT_EQ(outside.error().code, ImportErrorCode::INPUT_OUTPUT);
}

TEST(SceneImportTest, SparseAccessorsAndDataUrisAreRead)
{
    // Positions as a sparse accessor over zeros (no buffer view), two of four replaced; the buffer in a data URI.
    GltfBuilder builder;
    const std::array<std::uint32_t, 2> sparse_indices{1, 3};
    const std::array<float, 6> sparse_values{4, 5, 6, 7, 8, 9};
    const std::size_t indices_view = builder.view(bytes_of(std::span{sparse_indices}));
    const std::size_t values_view = builder.view(bytes_of(std::span{sparse_values}));
    const std::size_t position = builder.accessor(-1, FLOAT, 4, "VEC3",
                                                  std::format(R"(,"min":[0,0,0],"max":[7,8,9],"sparse":{{"count":2,"indices":{{"bufferView":{},"componentType":{}}},"values":{{"bufferView":{}}}}})",
                                                              indices_view, UNSIGNED_INT, values_view));
    builder.meshes.push_back(std::format(R"({{"primitives":[{{"attributes":{{"POSITION":{}}},"mode":4}}]}})", position));
    builder.meshes.push_back(std::format(R"({{"primitives":[{{"attributes":{{"POSITION":{}}},"mode":1}},{{"attributes":{{"POSITION":{}}}}}]}})", position, position));
    builder.nodes.emplace_back(R"({"mesh":0})");
    const std::vector<std::byte> text = builder.embedded();
    Diagnostics diagnostics;
    const std::expected<ImportedScene, ImportError> scene = make_gltf_importer()->import({.bytes = text, .path = "sparse.gltf"}, {}, ImportContext{.diagnostics = &diagnostics});
    ASSERT_FALSE(scene) << "4 unindexed positions are not whole triangles";
    EXPECT_EQ(scene.error().code, ImportErrorCode::CORRUPT);

    // Three positions instead: whole; lines skipped with a warning.
    GltfBuilder three;
    const std::array<std::uint32_t, 1> one_index{1};
    const std::array<float, 3> one_value{4, 5, 6};
    const std::size_t index_view = three.view(bytes_of(std::span{one_index}));
    const std::size_t value_view = three.view(bytes_of(std::span{one_value}));
    const std::size_t corner = three.accessor(-1, FLOAT, 3, "VEC3",
                                              std::format(R"(,"min":[0,0,0],"max":[4,5,6],"sparse":{{"count":1,"indices":{{"bufferView":{},"componentType":{}}},"values":{{"bufferView":{}}}}})",
                                                          index_view, UNSIGNED_INT, value_view));
    three.meshes.push_back(std::format(R"({{"primitives":[{{"attributes":{{"POSITION":{}}},"mode":1}},{{"attributes":{{"POSITION":{}}}}}]}})", corner, corner));
    three.nodes.emplace_back(R"({"mesh":0})");
    const std::vector<std::byte> three_text = three.embedded();
    const std::expected<ImportedScene, ImportError> read = make_gltf_importer()->import({.bytes = three_text, .path = "sparse.gltf"}, {}, ImportContext{.diagnostics = &diagnostics});
    ASSERT_TRUE(read) << read.error().message;
    ASSERT_EQ(read->meshes[0].primitives.size(), 1U);
    EXPECT_EQ(read->meshes[0].primitives[0].positions, (std::vector<std::array<float, 3>>{{0, 0, 0}, {4, 5, 6}, {0, 0, 0}}));
    EXPECT_EQ(diagnostics.count(LogSeverity::WARNING), 1U);
}

/// A box of 8 corners and 12 triangles (with texture coordinates), compressed in the tests below.
constexpr std::array<float, 24> BOX_CORNERS{0, 0, 0, 1, 0, 0, 1, 1, 0, 0, 1, 0, 0, 0, 1, 1, 0, 1, 1, 1, 1, 0, 1, 1};
constexpr std::array<float, 16> BOX_UVS{0, 0, 1, 0, 1, 1, 0, 1, 0, 0.5F, 1, 0.5F, 0.25F, 0.75F, 0.5F, 0.5F};
constexpr std::array<std::uint32_t, 36> BOX_TRIANGLES{0, 2, 1, 0, 3, 2, 4, 5, 6, 4, 6, 7, 0, 1, 5, 0, 5, 4,
                                                      1, 2, 6, 1, 6, 5, 2, 3, 7, 2, 7, 6, 3, 0, 4, 3, 4, 7};

/// The box as an imported primitive.
auto
box_primitive() -> ImportedPrimitive
{
    ImportedPrimitive box;
    for (std::size_t at = 0; at < 8; ++at)
    {
        box.positions.push_back({BOX_CORNERS[at * 3], BOX_CORNERS[at * 3 + 1], BOX_CORNERS[at * 3 + 2]});
    }
    box.indices.assign(BOX_TRIANGLES.begin(), BOX_TRIANGLES.end());
    return box;
}

/// A GLB whose box is compressed with Draco (lossless, positions and texture coordinates); the Draco stream's size.
auto
draco_box_glb() -> std::pair<std::vector<std::byte>, std::size_t>
{
    std::vector<std::byte> draco;
    int position_id = -1;
    int uv_id = -1;
    const int encoded = gfx_test_draco_encode(BOX_CORNERS.data(), BOX_UVS.data(), 8, BOX_TRIANGLES.data(), 12, &position_id, &uv_id, &draco,
                                              [](void* context, const char* bytes, unsigned long long count)
                                              {
                                                  auto* output = static_cast<std::vector<std::byte>*>(context);
                                                  const auto* begin = reinterpret_cast<const std::byte*>(bytes);
                                                  output->insert(output->end(), begin, begin + count);
                                              });
    EXPECT_EQ(encoded, 0);
    GltfBuilder builder;
    const std::size_t draco_view = builder.view(draco);
    builder.accessor(-1, FLOAT, 8, "VEC3", R"(,"min":[0,0,0],"max":[1,1,1])");
    builder.accessor(-1, FLOAT, 8, "VEC2");
    builder.meshes.push_back(std::format(
        R"({{"primitives":[{{"attributes":{{"POSITION":0,"TEXCOORD_0":1}},"extensions":{{"KHR_draco_mesh_compression":{{"bufferView":{},"attributes":{{"POSITION":{},"TEXCOORD_0":{}}}}}}}}}]}})",
        draco_view, position_id, uv_id));
    builder.nodes.emplace_back(R"({"mesh":0})");
    builder.extensions = R"(,"extensionsUsed":["KHR_draco_mesh_compression"],"extensionsRequired":["KHR_draco_mesh_compression"])";
    return {builder.glb(), draco.size()};
}

/// A GLB whose box's positions and indices are EXT_meshopt_compression views (the encoded bytes first in the buffer, then
/// the zero-filled fallback regions the views name).
auto
meshopt_box_glb() -> std::vector<std::byte>
{
    std::vector<std::byte> vertices(gfx_test_meshopt_encode_vertices(nullptr, 0, BOX_CORNERS.data(), 8, 12));
    vertices.resize(gfx_test_meshopt_encode_vertices(reinterpret_cast<unsigned char*>(vertices.data()), vertices.size(), BOX_CORNERS.data(), 8, 12));
    std::vector<std::byte> indices(gfx_test_meshopt_encode_indices(nullptr, 0, BOX_TRIANGLES.data(), 36, 8));
    indices.resize(gfx_test_meshopt_encode_indices(reinterpret_cast<unsigned char*>(indices.data()), indices.size(), BOX_TRIANGLES.data(), 36, 8));
    GltfBuilder builder;
    builder.view(vertices);
    builder.view(indices);
    const std::size_t index_offset = (vertices.size() + 3) / 4 * 4;
    const auto vertex_view = static_cast<int>(builder.view(
        std::vector<std::byte>(8 * 12),
        std::format(R"(,"byteStride":12,"extensions":{{"EXT_meshopt_compression":{{"buffer":0,"byteOffset":0,"byteLength":{},"byteStride":12,"count":8,"mode":"ATTRIBUTES"}}}})",
                    vertices.size())));
    const auto index_view = static_cast<int>(builder.view(
        std::vector<std::byte>(36 * 4),
        std::format(R"(,"extensions":{{"EXT_meshopt_compression":{{"buffer":0,"byteOffset":{},"byteLength":{},"byteStride":4,"count":36,"mode":"TRIANGLES"}}}})",
                    index_offset, indices.size())));
    const std::size_t position = builder.accessor(vertex_view, FLOAT, 8, "VEC3", R"(,"min":[0,0,0],"max":[1,1,1])");
    const std::size_t index = builder.accessor(index_view, UNSIGNED_INT, 36, "SCALAR");
    builder.meshes.push_back(std::format(R"({{"primitives":[{{"attributes":{{"POSITION":{}}},"indices":{}}}]}})", position, index));
    builder.nodes.emplace_back(R"({"mesh":0})");
    builder.extensions = R"(,"extensionsUsed":["EXT_meshopt_compression"])";
    return builder.glb();
}

TEST(SceneImportTest, DracoAndMeshoptCompressedMeshesDecode)
{
    const ImportedPrimitive expected = box_primitive();
    const auto [draco_glb, draco_size] = draco_box_glb();
    const std::expected<ImportedScene, ImportError> decoded = make_gltf_importer()->import({.bytes = draco_glb, .path = "draco.glb"}, {}, {});
    ASSERT_TRUE(decoded) << decoded.error().message;
    const ImportedPrimitive& draco_primitive = decoded->meshes[0].primitives[0];
    EXPECT_EQ(triangles_of(draco_primitive), triangles_of(expected));
    EXPECT_EQ(draco_primitive.uv0.size(), draco_primitive.positions.size());

    const std::vector<std::byte> meshopt_glb = meshopt_box_glb();
    const std::expected<ImportedScene, ImportError> unpacked = make_gltf_importer()->import({.bytes = meshopt_glb, .path = "meshopt.glb"}, {}, {});
    ASSERT_TRUE(unpacked) << unpacked.error().message;
    EXPECT_EQ(unpacked->meshes[0].primitives[0].positions, expected.positions);
    EXPECT_EQ(triangles_of(unpacked->meshes[0].primitives[0]), triangles_of(expected)) << "the index codec may rotate a triangle's corners";

    // A damaged Draco stream: refused as CORRUPT, or decoded into something (Draco has no checksum), never a crash.
    std::vector<std::byte> damaged = draco_glb;
    for (std::size_t at = draco_glb.size() - draco_size + 8; at < draco_glb.size() - 4; at += 3)
    {
        damaged[at] ^= std::byte{0x5A};
    }
    const std::expected<ImportedScene, ImportError> refused = make_gltf_importer()->import({.bytes = damaged, .path = "draco.glb"}, {}, {});
    if (!refused)
    {
        EXPECT_EQ(refused.error().code, ImportErrorCode::CORRUPT);
    }
}

TEST(SceneImportTest, TheSceneImporterPassesTheConformanceHarness)
{
    GltfBuilder builder;
    build_scene(builder);
    std::vector<std::pair<std::string, std::vector<std::byte>>> corpus;
    corpus.emplace_back("scene.glb", builder.glb());
    corpus.emplace_back("scene.gltf", builder.embedded());
    corpus.emplace_back("draco.glb", draco_box_glb().first);
    corpus.emplace_back("meshopt.glb", meshopt_box_glb());
    gfx::tests::check_conformance(*make_gltf_importer(), std::span{corpus}, SceneImportSettings{});
}

// ================================================================================================= Meshes and materials

/// A mesh of two submeshes: a quad and a triangle (positions, normals, UV0), 16-bit indices.
auto
make_mesh() -> MeshAsset
{
    MeshAsset mesh{};
    mesh.attributes = MeshAttribute::POSITION | MeshAttribute::NORMAL | MeshAttribute::UV0;
    mesh.vertex_count = 7;
    mesh.index_bytes = 2;
    mesh.vertices.resize(std::size_t{mesh.vertex_count} * mesh.stride());
    for (std::uint32_t vertex = 0; vertex < mesh.vertex_count; ++vertex)
    {
        const std::size_t offset = std::size_t{vertex} * mesh.stride();
        store_little_endian<float>(mesh.vertices, offset, static_cast<float>(vertex));
        store_little_endian<float>(mesh.vertices, offset + 4, static_cast<float>(vertex % 3));
        store_little_endian<float>(mesh.vertices, offset + 8, -static_cast<float>(vertex) * 0.5F);
        store_little_endian<std::uint32_t>(mesh.vertices, offset + 12, 0x7FFF0000U + vertex);
        store_little_endian<std::uint32_t>(mesh.vertices, offset + 16, 0x3C003C00U - vertex);
    }
    const std::array<std::uint16_t, 9> indices{0, 1, 2, 0, 2, 3, 4, 5, 6};
    mesh.indices.resize(indices.size() * 2);
    for (std::size_t at = 0; at < indices.size(); ++at)
    {
        store_little_endian<std::uint16_t>(mesh.indices, at * 2, indices[at]);
    }
    mesh.submeshes = {{.first_index = 0, .index_count = 6, .material = 0}, {.first_index = 6, .index_count = 3, .material = 1}};
    mesh.bounds_minimum = {0, 0, -3};
    mesh.bounds_maximum = {6, 2, 0};
    return mesh;
}

TEST(MeshAssetTest, MeshesRoundTripAndDamagedOnesAreRefused)
{
    const MeshAsset mesh = make_mesh();
    const std::expected<std::vector<std::byte>, AssetError> bytes = write_mesh(mesh);
    ASSERT_TRUE(bytes) << bytes.error().message;
    EXPECT_EQ(*write_mesh(mesh), *bytes);
    const std::expected<MeshAsset, AssetError> read = MeshAsset::decode(DecodeInput{.bytes = *bytes});
    ASSERT_TRUE(read) << read.error().message;
    EXPECT_EQ(read->attributes, mesh.attributes);
    EXPECT_EQ(read->vertices, mesh.vertices);
    ASSERT_EQ(read->index_count(), mesh.index_count());
    for (std::uint32_t at = 0; at < mesh.index_count(); at += 3)
    {
        // The same triangle, maybe rotated by the index codec.
        std::array<std::uint32_t, 3> written{mesh.index(at), mesh.index(at + 1), mesh.index(at + 2)};
        std::array<std::uint32_t, 3> decoded{read->index(at), read->index(at + 1), read->index(at + 2)};
        std::ranges::rotate(written, std::ranges::min_element(written));
        std::ranges::rotate(decoded, std::ranges::min_element(decoded));
        EXPECT_EQ(decoded, written) << "triangle " << at / 3;
    }
    EXPECT_EQ(read->submeshes, mesh.submeshes);
    EXPECT_EQ(read->bounds_maximum, mesh.bounds_maximum);
    EXPECT_EQ(read->position(2), (std::array<float, 3>{2, 2, -1}));
    EXPECT_EQ(mesh_attribute_offset(mesh.attributes, MeshAttribute::UV0), 16U);
    EXPECT_EQ(mesh_vertex_stride(MeshAttribute::POSITION | MeshAttribute::SKIN | MeshAttribute::TANGENT), 32U);

    // Two material slots: two dependencies, or none (decoded alone); any other count is refused.
    const std::array dependencies{UntypedAssetHandle{}, UntypedAssetHandle{}};
    EXPECT_TRUE(MeshAsset::decode(DecodeInput{.bytes = *bytes, .dependencies = dependencies}));
    EXPECT_FALSE(MeshAsset::decode(DecodeInput{.bytes = *bytes, .dependencies = std::span{dependencies}.first(1)}));

    // Damaged: refused, never a crash.
    for (std::size_t length = 0; length < bytes->size(); length += 7)
    {
        EXPECT_FALSE(MeshAsset::decode(DecodeInput{.bytes = std::span{*bytes}.first(length)}));
    }
    std::mt19937 random{11};
    for (std::size_t mutation = 0; mutation < 3000; ++mutation)
    {
        std::vector<std::byte> mutated = *bytes;
        mutated[random() % mutated.size()] = static_cast<std::byte>(random() & 0xFFU);
        const std::expected<MeshAsset, AssetError> result = MeshAsset::decode(DecodeInput{.bytes = mutated});
        if (result)
        {
            EXPECT_TRUE(write_mesh(*result));
        }
    }

    // Inconsistent meshes are not written.
    MeshAsset outside = mesh;
    store_little_endian<std::uint16_t>(outside.indices, 0, 9);
    EXPECT_FALSE(write_mesh(outside));
    MeshAsset broken = mesh;
    broken.submeshes[1].first_index = 3;
    EXPECT_FALSE(write_mesh(broken));
}

TEST(MaterialAssetTest, MaterialsRoundTripAndDamagedOnesAreRefused)
{
    MaterialAsset material{};
    material.base_color = {0.5F, 0.25F, 1, 0.75F};
    material.emissive = {1, 2, 3};
    material.metallic = 0;
    material.alpha_mode = MaterialAlphaMode::BLEND;
    material.flags = MaterialFlag::DOUBLE_SIDED | MaterialFlag::UNLIT;
    material.textures[std::to_underlying(MaterialTexture::NORMAL)] = {.dependency = 1, .texcoord = 1};
    material.textures[std::to_underlying(MaterialTexture::BASE_COLOR)] = {.dependency = 0};
    const std::vector<std::byte> bytes = write_material(material);
    ASSERT_EQ(bytes.size(), MATERIAL_BYTES);
    const std::array dependencies{UntypedAssetHandle{}, UntypedAssetHandle{}};
    const std::expected<MaterialAsset, AssetError> read = MaterialAsset::decode(DecodeInput{.bytes = bytes, .dependencies = dependencies});
    ASSERT_TRUE(read) << read.error().message;
    EXPECT_EQ(read->base_color, material.base_color);
    EXPECT_EQ(read->emissive, material.emissive);
    EXPECT_EQ(read->alpha_mode, MaterialAlphaMode::BLEND);
    EXPECT_EQ(read->flags, material.flags);
    EXPECT_EQ(read->textures, material.textures);
    EXPECT_EQ(read->dependencies.size(), 2U);

    // A slot past the dependencies, an unknown alpha mode, a NaN factor, a wrong size: refused.
    EXPECT_FALSE(MaterialAsset::decode(DecodeInput{.bytes = bytes, .dependencies = std::span{dependencies}.first(1)}));
    std::vector<std::byte> mode = bytes;
    mode[8] = std::byte{7};
    EXPECT_FALSE(MaterialAsset::decode(DecodeInput{.bytes = mode}));
    std::vector<std::byte> nan = bytes;
    store_little_endian<float>(nan, 44, std::numeric_limits<float>::quiet_NaN());
    EXPECT_FALSE(MaterialAsset::decode(DecodeInput{.bytes = nan}));
    EXPECT_FALSE(MaterialAsset::decode(DecodeInput{.bytes = std::span{bytes}.first(127)}));
    EXPECT_FALSE(MaterialAsset::decode(DecodeInput{.bytes = std::span{bytes}.first(MATERIAL_VERSION_1_BYTES)})) << "version 2 is 768 bytes";
}

TEST(MaterialAssetTest, ExtensionsAndTextureTransformsRoundTripAndVersionOneIsStillRead)
{
    // Every extension factor and every slot's transform distinct, so a field stored in another's place shows.
    MaterialAsset material{};
    material.roughness = 0.375F;
    material.extensions = MaterialExtension::IOR | MaterialExtension::CLEARCOAT | MaterialExtension::DISPERSION | MaterialExtension::TEXTURE_TRANSFORM;
    material.factors = {.ior = 1.25F,
                        .specular = 0.5F,
                        .specular_color = {0.25F, 0.125F, 0.0625F},
                        .clearcoat = 0.75F,
                        .clearcoat_roughness = 0.1F,
                        .sheen_color = {0.2F, 0.3F, 0.4F},
                        .sheen_roughness = 0.6F,
                        .transmission = 0.7F,
                        .thickness = 0.8F,
                        .attenuation_distance = 3.0F,
                        .attenuation_color = {0.9F, 0.8F, 0.7F},
                        .anisotropy = 0.65F,
                        .anisotropy_rotation = 1.5F,
                        .iridescence = 0.55F,
                        .iridescence_ior = 1.45F,
                        .iridescence_thickness_minimum = 150.0F,
                        .iridescence_thickness_maximum = 350.0F,
                        .dispersion = 0.35F};
    for (std::uint32_t slot = 0; slot < MATERIAL_TEXTURE_SLOTS; ++slot)
    {
        const auto value = static_cast<float>(slot);
        material.textures[slot] = {.dependency = slot % 3 == 0 ? NO_MATERIAL_TEXTURE : slot % 2,
                                   .texcoord = slot % 2,
                                   .transform = {.offset = {value, -value}, .rotation = value * 0.25F, .scale = {1 + value, 2 + value}}};
    }
    const std::vector<std::byte> bytes = write_material(material);
    const std::array dependencies{UntypedAssetHandle{}, UntypedAssetHandle{}};
    const std::expected<MaterialAsset, AssetError> read = MaterialAsset::decode(DecodeInput{.bytes = bytes, .dependencies = dependencies});
    ASSERT_TRUE(read) << read.error().message;
    EXPECT_EQ(read->extensions, material.extensions);
    EXPECT_EQ(read->factors, material.factors);
    EXPECT_EQ(read->textures, material.textures);
    EXPECT_EQ(read->roughness, material.roughness);
    EXPECT_EQ(write_material(*read), bytes);

    // Version 1: the first 128 bytes, five slots, no extensions and no transforms.
    std::vector<std::byte> version_1(bytes.begin(), bytes.begin() + MATERIAL_VERSION_1_BYTES);
    store_little_endian<std::uint16_t>(version_1, 4, 1);
    const std::expected<MaterialAsset, AssetError> old = MaterialAsset::decode(DecodeInput{.bytes = version_1, .dependencies = dependencies});
    ASSERT_TRUE(old) << old.error().message;
    EXPECT_EQ(old->extensions, MaterialExtension::NONE);
    EXPECT_EQ(old->factors, MaterialExtensionFactors{});
    EXPECT_EQ(old->roughness, material.roughness);
    for (std::uint32_t slot = 0; slot < MATERIAL_TEXTURE_SLOTS; ++slot)
    {
        const MaterialTextureSlot expected = slot < MATERIAL_VERSION_1_TEXTURE_SLOTS
                                                 ? MaterialTextureSlot{.dependency = material.textures[slot].dependency, .texcoord = material.textures[slot].texcoord}
                                                 : MaterialTextureSlot{};
        EXPECT_EQ(old->textures[slot], expected) << "slot " << slot;
    }
    EXPECT_FALSE(MaterialAsset::decode(DecodeInput{.bytes = std::span{version_1}.first(127)}));

    // Damaged: an unknown extension, an index of refraction below 1, a NaN factor, a NaN transform, an extra slot past the
    // dependencies.
    const auto damaged = [&](std::size_t offset, auto value)
    {
        std::vector<std::byte> copy = bytes;
        store_little_endian<decltype(value)>(copy, offset, value);
        return !MaterialAsset::decode(DecodeInput{.bytes = copy, .dependencies = dependencies});
    };
    EXPECT_TRUE(damaged(128, std::uint32_t{1U << 20U}));
    EXPECT_TRUE(damaged(132, 0.5F));
    EXPECT_TRUE(damaged(132 + 4 * 23, std::numeric_limits<float>::infinity()));
    EXPECT_TRUE(damaged(352 + 24 * 16 + 8, std::numeric_limits<float>::quiet_NaN()));
    EXPECT_TRUE(damaged(256 + 8 * 11, std::uint32_t{2}));
    EXPECT_FALSE(damaged(256 + 8 * 11, std::uint32_t{1})) << "slot 16 naming dependency 1 is fine";
}

TEST(SceneImportTest, MaterialExtensionsAndTextureTransformsAreReadAndCooked)
{
    GltfBuilder builder;
    build_scene(builder);
    builder.materials.emplace_back(
        R"({"name":"layered","pbrMetallicRoughness":{"baseColorTexture":{"index":0,"extensions":{"KHR_texture_transform":)"
        R"({"offset":[0.25,0.5],"rotation":0.5,"scale":[2,3],"texCoord":1}}}},"extensions":{)"
        R"("KHR_materials_ior":{"ior":1.75},)"
        R"("KHR_materials_specular":{"specularFactor":0.875,"specularColorFactor":[0.75,0.5,0.25],"specularColorTexture":{"index":0}},)"
        R"("KHR_materials_clearcoat":{"clearcoatFactor":0.625,"clearcoatRoughnessFactor":0.125,"clearcoatNormalTexture":{"index":0}},)"
        R"("KHR_materials_sheen":{"sheenColorFactor":[0.375,0.25,0.125],"sheenRoughnessFactor":0.4375},)"
        R"("KHR_materials_transmission":{"transmissionFactor":0.5},)"
        R"("KHR_materials_volume":{"thicknessFactor":0.0625,"attenuationDistance":2,"attenuationColor":[0.875,0.5,0.25]},)"
        R"("KHR_materials_anisotropy":{"anisotropyStrength":0.6875,"anisotropyRotation":1.25},)"
        R"("KHR_materials_iridescence":{"iridescenceFactor":0.8125,"iridescenceIor":1.375,"iridescenceThicknessMinimum":120,"iridescenceThicknessMaximum":380},)"
        R"("KHR_materials_dispersion":{"dispersion":0.25}}})");
    builder.extensions = R"(,"extensionsUsed":["KHR_materials_emissive_strength","KHR_texture_transform","KHR_materials_ior","KHR_materials_specular",)"
                         R"("KHR_materials_clearcoat","KHR_materials_sheen","KHR_materials_transmission","KHR_materials_volume","KHR_materials_anisotropy",)"
                         R"("KHR_materials_iridescence","KHR_materials_dispersion"])";
    const std::vector<std::byte> glb = builder.glb();
    const std::expected<ImportedScene, ImportError> scene = make_gltf_importer()->import({.bytes = glb, .path = "scene.glb"}, {}, {});
    ASSERT_TRUE(scene) << scene.error().message;
    ASSERT_EQ(scene->materials.size(), 2U);
    EXPECT_EQ(scene->materials[0].extensions, MaterialExtension::NONE) << "emissive strength is a version 1 field";
    const ImportedMaterial& layered = scene->materials[1];
    EXPECT_EQ(layered.extensions, MaterialExtension::IOR | MaterialExtension::SPECULAR | MaterialExtension::CLEARCOAT | MaterialExtension::SHEEN |
                                      MaterialExtension::TRANSMISSION | MaterialExtension::VOLUME | MaterialExtension::ANISOTROPY |
                                      MaterialExtension::IRIDESCENCE | MaterialExtension::DISPERSION | MaterialExtension::TEXTURE_TRANSFORM);
    const MaterialExtensionFactors expected{.ior = 1.75F,
                                            .specular = 0.875F,
                                            .specular_color = {0.75F, 0.5F, 0.25F},
                                            .clearcoat = 0.625F,
                                            .clearcoat_roughness = 0.125F,
                                            .sheen_color = {0.375F, 0.25F, 0.125F},
                                            .sheen_roughness = 0.4375F,
                                            .transmission = 0.5F,
                                            .thickness = 0.0625F,
                                            .attenuation_distance = 2.0F,
                                            .attenuation_color = {0.875F, 0.5F, 0.25F},
                                            .anisotropy = 0.6875F,
                                            .anisotropy_rotation = 1.25F,
                                            .iridescence = 0.8125F,
                                            .iridescence_ior = 1.375F,
                                            .iridescence_thickness_minimum = 120.0F,
                                            .iridescence_thickness_maximum = 380.0F,
                                            .dispersion = 0.25F};
    EXPECT_EQ(layered.factors, expected);
    const ImportedMaterialTexture& base = layered.textures[std::to_underlying(MaterialTexture::BASE_COLOR)];
    EXPECT_EQ(base.texcoord, 1U) << "KHR_texture_transform's texCoord replaces the view's";
    EXPECT_EQ(base.transform, (MaterialTextureTransform{.offset = {0.25F, 0.5F}, .rotation = 0.5F, .scale = {2.0F, 3.0F}}));
    EXPECT_EQ(layered.textures[std::to_underlying(MaterialTexture::SPECULAR_COLOR)].image, 0U);
    EXPECT_EQ(layered.textures[std::to_underlying(MaterialTexture::CLEARCOAT_NORMAL)].image, 0U);
    EXPECT_EQ(layered.textures[std::to_underlying(MaterialTexture::CLEARCOAT_NORMAL)].transform, MaterialTextureTransform{});
    EXPECT_EQ(layered.textures[std::to_underlying(MaterialTexture::SHEEN_COLOR)].image, NO_IMPORTED_INDEX);

    // Cooked: the specular color read as a color texture, the coat's normals as a normal map; factors and transforms kept.
    const ImporterRegistry registry = ImporterRegistry::with_builtins();
    const std::expected<CookedScene, ImportError> cooked = cook_scene(*scene, SceneCookSettings{.textures = {.quality = BlockCompressionQuality::FAST}}, registry, {});
    ASSERT_TRUE(cooked) << cooked.error().message;
    const auto found = std::ranges::find(cooked->assets, std::string{"material/1"}, &CookedSceneAsset::key);
    ASSERT_NE(found, cooked->assets.end());
    std::vector<UntypedAssetHandle> handles(found->dependencies.size());
    const std::expected<MaterialAsset, AssetError> material = MaterialAsset::decode(DecodeInput{.bytes = found->bytes, .dependencies = handles});
    ASSERT_TRUE(material) << material.error().message;
    EXPECT_EQ(material->extensions, layered.extensions);
    EXPECT_EQ(material->factors, expected);
    EXPECT_EQ(material->textures[std::to_underlying(MaterialTexture::BASE_COLOR)].transform, base.transform);
    EXPECT_EQ(material->textures[std::to_underlying(MaterialTexture::BASE_COLOR)].texcoord, 1U);
    const auto key_of = [&](MaterialTexture slot)
    {
        const std::uint32_t dependency = material->textures[std::to_underlying(slot)].dependency;
        return dependency < found->dependencies.size() ? cooked->assets.at(found->dependencies[dependency]).key : std::string{};
    };
    EXPECT_EQ(key_of(MaterialTexture::BASE_COLOR), "texture/0/COLOR");
    EXPECT_EQ(key_of(MaterialTexture::SPECULAR_COLOR), "texture/0/COLOR");
    EXPECT_EQ(key_of(MaterialTexture::CLEARCOAT_NORMAL), "texture/0/NORMAL");
    EXPECT_EQ(key_of(MaterialTexture::SHEEN_COLOR), "");
}

// ================================================================================================= Cooking scenes

TEST(SceneCookTest, ScenesCookIntoMeshesMaterialsAndTextures)
{
    GltfBuilder builder;
    build_scene(builder);
    const std::vector<std::byte> glb = builder.glb();
    const std::expected<ImportedScene, ImportError> scene = make_gltf_importer()->import({.bytes = glb, .path = "scene.glb"}, {}, {});
    ASSERT_TRUE(scene);
    const ImporterRegistry registry = ImporterRegistry::with_builtins();
    const SceneCookSettings settings{.textures = {.quality = BlockCompressionQuality::FAST}};
    const std::expected<CookedScene, ImportError> cooked = cook_scene(*scene, settings, registry, {});
    ASSERT_TRUE(cooked) << cooked.error().message;
    std::vector<std::string> keys;
    for (const CookedSceneAsset& asset : cooked->assets)
    {
        keys.push_back(asset.key);
    }
    EXPECT_EQ(keys, (std::vector<std::string>{"texture/0/COLOR", "texture/0/NORMAL", "material/0", "mesh/0", "material/default", "mesh/1"}));

    // Textures: color as sRGB BC7, the normal map as BC5.
    EXPECT_EQ(TextureAsset::decode(DecodeInput{.bytes = cooked->assets[0].bytes})->format, TextureFormat::BC7_SRGB_BLOCK);
    EXPECT_EQ(TextureAsset::decode(DecodeInput{.bytes = cooked->assets[1].bytes})->format, TextureFormat::BC5_UNORM_BLOCK);

    // The material names both textures.
    EXPECT_EQ(cooked->assets[2].dependencies, (std::vector<std::uint32_t>{0, 1}));
    const std::array two{UntypedAssetHandle{}, UntypedAssetHandle{}};
    const std::expected<MaterialAsset, AssetError> material = MaterialAsset::decode(DecodeInput{.bytes = cooked->assets[2].bytes, .dependencies = two});
    ASSERT_TRUE(material);
    EXPECT_EQ(material->textures[std::to_underlying(MaterialTexture::BASE_COLOR)].dependency, 0U);
    EXPECT_EQ(material->textures[std::to_underlying(MaterialTexture::NORMAL)].dependency, 1U);
    EXPECT_EQ(material->alpha_mode, MaterialAlphaMode::MASK);

    // The quad: its triangles kept (positions exact), normals and UVs quantized; the triangle with its colors and the default
    // material.
    EXPECT_EQ(cooked->assets[3].dependencies, (std::vector<std::uint32_t>{2}));
    const std::expected<MeshAsset, AssetError> quad = MeshAsset::decode(DecodeInput{.bytes = cooked->assets[3].bytes});
    ASSERT_TRUE(quad) << quad.error().message;
    EXPECT_EQ(quad->attributes, MeshAttribute::POSITION | MeshAttribute::NORMAL | MeshAttribute::UV0);
    EXPECT_EQ(quad->vertex_count, 4U);
    EXPECT_EQ(quad->index_bytes, 2U);
    EXPECT_EQ(quad->bounds_maximum, (std::array<float, 3>{1, 1, 0}));
    ImportedPrimitive rebuilt;
    for (std::uint32_t vertex = 0; vertex < quad->vertex_count; ++vertex)
    {
        rebuilt.positions.push_back(quad->position(vertex));
        const std::size_t uv_offset = std::size_t{vertex} * quad->stride() + *mesh_attribute_offset(quad->attributes, MeshAttribute::UV0);
        const float u = static_cast<float>(load_little_endian<std::uint16_t>(quad->vertices, uv_offset) == 0x3C00 ? 1 : 0);
        const float v = static_cast<float>(load_little_endian<std::uint16_t>(quad->vertices, uv_offset + 2) == 0x3C00 ? 1 : 0);
        const std::array<float, 3> position = rebuilt.positions.back();
        EXPECT_EQ(u, position[0]) << "the UVs follow the positions";
        EXPECT_EQ(v, position[1]);
        const std::size_t normal_offset = std::size_t{vertex} * quad->stride() + 12;
        EXPECT_EQ(load_little_endian<std::int16_t>(quad->vertices, normal_offset), 0) << "+Z: octahedral (0, 0)";
        EXPECT_EQ(load_little_endian<std::int16_t>(quad->vertices, normal_offset + 2), 0);
    }
    for (std::uint32_t at = 0; at < quad->index_count(); ++at)
    {
        rebuilt.indices.push_back(quad->index(at));
    }
    EXPECT_EQ(triangles_of(rebuilt), triangles_of(scene->meshes[0].primitives[0]));
    const std::expected<MeshAsset, AssetError> triangle = MeshAsset::decode(DecodeInput{.bytes = cooked->assets[5].bytes});
    ASSERT_TRUE(triangle);
    EXPECT_EQ(triangle->attributes, MeshAttribute::POSITION | MeshAttribute::COLOR);
    EXPECT_EQ(cooked->assets[5].dependencies, (std::vector<std::uint32_t>{4}));

    // The same bytes on eight threads.
    ThreadJobScheduler scheduler{8};
    const std::expected<CookedScene, ImportError> again = cook_scene(*scene, settings, registry, {}, &scheduler);
    ASSERT_TRUE(again);
    EXPECT_EQ(*again, *cooked);
}

TEST(SceneCookTest, CookedScenesLoadThroughAPackAndTheManager)
{
    // A .glb with its sidecar cooked into a pack: the contents blob under the sidecar's GUID, the parts under derived GUIDs;
    // a mesh loaded, its material and the material's textures reached through their dependency handles.
    const ScratchDirectory directory{test_name()};
    GltfBuilder builder;
    build_scene(builder);
    const std::filesystem::path root = directory.path();
    gfx::tests::write_file(directory.file("scene.glb"), builder.glb());
    AssetMeta meta{.guid = generate_asset_guid()};
    meta.cook.quality = BlockCompressionQuality::FAST;
    const std::string sidecar = format_meta(meta);
    gfx::tests::write_file(directory.file("scene.glb.meta"), text_bytes(sidecar));
    AssetCooker cooker{CookerDescription{.root = directory.file("")}};
    const std::expected<std::vector<CookedAsset>, ImportError> cooked = cooker.cook(directory.file("scene.glb"));
    ASSERT_TRUE(cooked) << cooked.error().message;
    ASSERT_EQ(cooked->size(), 7U);
    EXPECT_EQ(cooked->front().guid, meta.guid);
    EXPECT_EQ((*cooked)[4].guid, derive_asset_guid(meta.guid, "mesh/0"));
    ASSERT_TRUE(write_asset_pack(*cooked, directory.file("scene.gfxpack")));

    ThreadPoolIoBackend io{2};
    VirtualFilesystem filesystem{io};
    ASSERT_TRUE(filesystem.mount({.path = directory.file("scene.gfxpack"), .unbuffered = false}));
    PackAssetSource packs{filesystem};
    AssetManager manager{AssetManagerDescription{.source = &packs}};
    manager.register_type<BlobAsset>();
    manager.register_type<MeshAsset>();
    manager.register_type<MaterialAsset>();
    manager.register_type<TextureAsset>();
    AssetReference<BlobAsset> contents = manager.request<BlobAsset>(meta.guid);
    AssetReference<MeshAsset> mesh = manager.request<MeshAsset>(derive_asset_guid(meta.guid, "mesh/0"));
    std::uint64_t frame = 0;
    while ((manager.state(mesh) != AssetState::READY || manager.state(contents) != AssetState::READY) && frame < 100000)
    {
        manager.pump(++frame);
    }
    ASSERT_EQ(manager.state(mesh), AssetState::READY) << manager.error(mesh).message;
    ASSERT_EQ(manager.state(contents), AssetState::READY);
    EXPECT_EQ(manager.get(contents).schema, blob_schema("gfx.scene.contents"));
    const std::string listing{reinterpret_cast<const char*>(manager.get(contents).bytes.data()), manager.get(contents).bytes.size()};
    EXPECT_NE(listing.find(std::format("{}", derive_asset_guid(meta.guid, "texture/0/NORMAL"))), std::string::npos) << listing;
    const MeshAsset& loaded = manager.get(mesh);
    ASSERT_EQ(loaded.materials.size(), 1U);
    const AssetHandle<MaterialAsset> material = manager.handle_as<MaterialAsset>(loaded.materials[0]);
    ASSERT_TRUE(material);
    EXPECT_FALSE(manager.handle_as<TextureAsset>(loaded.materials[0])) << "a material is not a texture";
    ASSERT_EQ(manager.state(material), AssetState::READY) << "a hard dependency is READY before its dependent";
    const AssetHandle<TextureAsset> texture = manager.handle_as<TextureAsset>(manager.get(material).texture(MaterialTexture::NORMAL));
    ASSERT_TRUE(texture);
    EXPECT_EQ(manager.state(texture), AssetState::READY);
    EXPECT_EQ(manager.get(texture).format, TextureFormat::BC5_UNORM_BLOCK);
}

/// A torus of @p around × @p tube quads around Y at @p x, as a primitive (positions, normals, texture coordinates, 32-bit
/// indices) of @p builder; the primitive's JSON (with @p material, or none).
auto
torus_primitive(GltfBuilder& builder,
                std::uint32_t around,
                std::uint32_t tube,
                float x,
                std::string_view material) -> std::string
{
    std::vector<float> positions;
    std::vector<float> normals;
    std::vector<float> uvs;
    std::vector<std::uint32_t> indices;
    constexpr float TAU = 6.283185307179586F;
    for (std::uint32_t i = 0; i <= around; ++i)
    {
        const float u = static_cast<float>(i % around) / static_cast<float>(around) * TAU;
        for (std::uint32_t j = 0; j <= tube; ++j)
        {
            const float v = static_cast<float>(j % tube) / static_cast<float>(tube) * TAU;
            const std::array<float, 3> normal{std::cos(u) * std::cos(v), std::sin(v), std::sin(u) * std::cos(v)};
            positions.insert(positions.end(), {x + std::cos(u) + normal[0] * 0.3F, normal[1] * 0.3F, std::sin(u) + normal[2] * 0.3F});
            normals.insert(normals.end(), normal.begin(), normal.end());
            uvs.insert(uvs.end(), {static_cast<float>(i) / static_cast<float>(around), static_cast<float>(j) / static_cast<float>(tube)});
        }
    }
    for (std::uint32_t i = 0; i < around; ++i)
    {
        for (std::uint32_t j = 0; j < tube; ++j)
        {
            const std::uint32_t a = i * (tube + 1) + j;
            const std::uint32_t b = (i + 1) * (tube + 1) + j;
            indices.insert(indices.end(), {a, a + 1, b, b, a + 1, b + 1});
        }
    }
    std::array<float, 3> minimum{std::numeric_limits<float>::max(), std::numeric_limits<float>::max(), std::numeric_limits<float>::max()};
    std::array<float, 3> maximum{std::numeric_limits<float>::lowest(), std::numeric_limits<float>::lowest(), std::numeric_limits<float>::lowest()};
    for (std::size_t at = 0; at < positions.size(); ++at)
    {
        minimum[at % 3] = std::min(minimum[at % 3], positions[at]);
        maximum[at % 3] = std::max(maximum[at % 3], positions[at]);
    }
    const std::size_t count = positions.size() / 3;
    const std::size_t position = builder.accessor(static_cast<int>(builder.view(bytes_of(positions))), FLOAT, count, "VEC3",
                                                  std::format(R"(,"min":[{},{},{}],"max":[{},{},{}])", minimum[0], minimum[1], minimum[2], maximum[0], maximum[1], maximum[2]));
    const std::size_t normal = builder.accessor(static_cast<int>(builder.view(bytes_of(normals))), FLOAT, count, "VEC3");
    const std::size_t uv = builder.accessor(static_cast<int>(builder.view(bytes_of(uvs))), FLOAT, count, "VEC2");
    const std::size_t index = builder.accessor(static_cast<int>(builder.view(bytes_of(indices))), UNSIGNED_INT, indices.size(), "SCALAR");
    return std::format(R"({{"attributes":{{"POSITION":{},"NORMAL":{},"TEXCOORD_0":{}}},"indices":{}{}}})", position, normal, uv, index, material);
}

TEST(SceneCookTest, LargeMeshesCookAsVirtualizedGeometryLoadedThroughAPack)
{
    // A mesh of two toruses (one with the scene's material, one without) and a quad: with "scene": {"geometry": ...} the
    // toruses become a virtualized geometry (a mesh per primitive), the quad stays a MeshAsset.
    const ScratchDirectory directory{test_name()};
    GltfBuilder builder;
    build_scene(builder);
    const std::string first = torus_primitive(builder, 64, 32, 0.0F, R"(,"material":0)");
    const std::string second = torus_primitive(builder, 48, 24, 3.0F, "");
    builder.meshes[1] = std::format(R"({{"name":"toruses","primitives":[{},{}]}})", first, second);
    gfx::tests::write_file(directory.file("scene.glb"), builder.glb());
    AssetMeta meta{.guid = generate_asset_guid()};
    meta.cook.quality = BlockCompressionQuality::FAST;
    meta.scene_geometry = SceneGeometrySettings{.minimum_triangles = 1000, .cook = {.cluster_triangles = 64, .page_bytes = 16U * 1024U}};
    const std::string sidecar = format_meta(meta);
    gfx::tests::write_file(directory.file("scene.glb.meta"), text_bytes(sidecar));

    // The sidecar round trips, writes only what differs, keeps {} for the defaults, refuses what is wrong; the settings text
    // names the GUID (the heads name their page data by GUIDs derived from it).
    EXPECT_TRUE(sidecar.contains(R"("geometry": {"minimum_triangles": 1000, "cluster_triangles": 64, "page_bytes": 16384})")) << sidecar;
    EXPECT_EQ(parse_meta(sidecar), meta);
    AssetMeta plain{.guid = meta.guid, .scene_geometry = SceneGeometrySettings{}};
    EXPECT_TRUE(format_meta(plain).contains(R"("geometry": {})"));
    EXPECT_EQ(parse_meta(format_meta(plain)), plain);
    EXPECT_TRUE(settings_text(meta, ImportKind::SCENE).contains(std::format("guid={}", meta.guid)));
    AssetMeta other_guid = meta;
    other_guid.guid = generate_asset_guid();
    EXPECT_NE(settings_text(meta, ImportKind::SCENE), settings_text(other_guid, ImportKind::SCENE));
    for (const std::string_view wrong : {R"("geometry": {"position_bits": 30})", R"("geometry": {"compression": "BROTLI"})", R"("geometry": {"lod": 1})",
                                         R"("geometry": 5)", R"("geometry": {"uv_weight": -1})"})
    {
        const std::expected<AssetMeta, ImportError> refused =
            parse_meta(std::format(R"({{"format": "gfx.asset.meta", "version": 1, "guid": "{}", "scene": {{{}}}}})", meta.guid, wrong));
        ASSERT_FALSE(refused) << wrong;
        EXPECT_EQ(refused.error().code, ImportErrorCode::INVALID_CONTENT) << wrong;
    }

    // Cooked: the head under "geometry/1" naming its materials, its page data under "geometry/1/pages".
    DerivedDataCache cache{directory.file("cache")};
    AssetCooker cooker{CookerDescription{.cache = &cache, .root = directory.file("")}};
    const std::expected<std::vector<CookedAsset>, ImportError> cooked = cooker.cook(directory.file("scene.glb"));
    ASSERT_TRUE(cooked) << cooked.error().message;
    const auto find = [](const std::vector<CookedAsset>& assets, AssetGuid guid) {
        return std::ranges::find(assets, guid, &CookedAsset::guid);
    };
    const AssetGuid head_guid = derive_asset_guid(meta.guid, "geometry/1");
    const AssetGuid pages_guid = derive_asset_guid(meta.guid, "geometry/1/pages");
    const auto head = find(*cooked, head_guid);
    const auto pages = find(*cooked, pages_guid);
    ASSERT_NE(head, cooked->end());
    ASSERT_NE(pages, cooked->end());
    EXPECT_NE(find(*cooked, derive_asset_guid(meta.guid, "mesh/0")), cooked->end()) << "the quad stays a mesh";
    EXPECT_EQ(find(*cooked, derive_asset_guid(meta.guid, "mesh/1")), cooked->end()) << "the toruses are no mesh";
    EXPECT_EQ(head->type, asset_type_id<GeometryAsset>());
    EXPECT_EQ(pages->type, AssetTypeId::from_name(GEOMETRY_PAGES_TYPE_NAME));
    ASSERT_EQ(head->dependencies.size(), 2U) << "the scene's material and the default one";
    EXPECT_EQ(head->dependencies[0].guid, derive_asset_guid(meta.guid, "material/0"));
    EXPECT_EQ(head->dependencies[1].guid, derive_asset_guid(meta.guid, "material/default"));
    EXPECT_TRUE(pages->dependencies.empty());
    const std::expected<GeometryView, AssetError> view = GeometryView::parse(head->bytes);
    ASSERT_TRUE(view) << view.error().message;
    EXPECT_EQ(view->pages(), (AssetKey{.guid = pages_guid}));
    EXPECT_EQ(view->mesh_count(), 2U);
    EXPECT_EQ(view->mesh(0).triangles, 64U * 32U * 2U);
    EXPECT_EQ(view->mesh(1).material, 1U);
    MemoryGeometryPageReader memory{pages->bytes};
    EXPECT_EQ(validate_geometry(*view, memory), std::vector<std::string>{});

    // The same source under another GUID, with the same cache: cooked again (not the first's entry), naming its own page data.
    gfx::tests::write_file(directory.file("copy.glb"), builder.glb());
    gfx::tests::write_file(directory.file("copy.glb.meta"), text_bytes(format_meta(other_guid)));
    const std::expected<std::vector<CookedAsset>, ImportError> copy = cooker.cook(directory.file("copy.glb"));
    ASSERT_TRUE(copy) << copy.error().message;
    EXPECT_FALSE(copy->front().cached);
    const auto copy_head = find(*copy, derive_asset_guid(other_guid.guid, "geometry/1"));
    ASSERT_NE(copy_head, copy->end());
    EXPECT_EQ(GeometryView::parse(copy_head->bytes)->pages().guid, derive_asset_guid(other_guid.guid, "geometry/1/pages"));
    const std::expected<std::vector<CookedAsset>, ImportError> again = cooker.cook(directory.file("scene.glb"));
    ASSERT_TRUE(again);
    EXPECT_TRUE(again->front().cached);
    EXPECT_EQ(find(*again, head_guid)->bytes, head->bytes);

    // Packed (the page data stored as it is), mounted and loaded: the head through the AssetManager with its materials, the
    // pages validated from the pack's mapped range.
    ASSERT_TRUE(write_asset_pack(*cooked, directory.file("scene.gfxpack")));
    ThreadPoolIoBackend io{2};
    VirtualFilesystem filesystem{io};
    ASSERT_TRUE(filesystem.mount({.path = directory.file("scene.gfxpack"), .access = MountAccess::MAPPED}));
    PackAssetSource packs{filesystem};
    AssetManager manager{AssetManagerDescription{.source = &packs}};
    manager.register_type<GeometryAsset>();
    manager.register_type<MaterialAsset>();
    manager.register_type<TextureAsset>();
    AssetReference<GeometryAsset> geometry = manager.request<GeometryAsset>(head_guid);
    std::uint64_t frame = 0;
    while (manager.state(geometry) != AssetState::READY && manager.state(geometry) != AssetState::LOAD_FAILED && frame < 100000)
    {
        manager.pump(++frame);
    }
    ASSERT_EQ(manager.state(geometry), AssetState::READY) << manager.error(geometry).message;
    const GeometryAsset& loaded = manager.get(geometry);
    ASSERT_TRUE(loaded.view.valid());
    ASSERT_EQ(loaded.materials.size(), 2U);
    EXPECT_TRUE(manager.handle_as<MaterialAsset>(loaded.materials[0]));
    const std::optional<VirtualEntry> entry = filesystem.find(loaded.view.pages());
    ASSERT_TRUE(entry);
    EXPECT_EQ(entry->size, loaded.view.pages_bytes());
    EXPECT_TRUE(filesystem.stored_uncompressed(*entry));
    const std::optional<StoredRange> range = filesystem.stored_range(*entry);
    ASSERT_TRUE(range);
    ASSERT_FALSE(range->mapped.empty());
    MemoryGeometryPageReader ranges{range->mapped.subspan(static_cast<std::size_t>(range->first), static_cast<std::size_t>(range->end - range->first))};
    EXPECT_EQ(validate_geometry(loaded.view, ranges), std::vector<std::string>{});
}

/// The bytes of the file @p path.
auto
read_whole_file(const std::string& path) -> std::vector<std::byte>
{
    std::ifstream file{std::filesystem::path{std::u8string{path.begin(), path.end()}}, std::ios::binary};
    std::vector<char> characters{std::istreambuf_iterator<char>{file}, std::istreambuf_iterator<char>{}};
    const std::span bytes = std::as_bytes(std::span{characters});
    return {bytes.begin(), bytes.end()};
}

TEST(SceneCookTest, WorldsCookIntoPacksWhoseCellsReadTheirOwnAssetsInOneRun)
{
    // A street of 4 × 4 cells of 16 m: a block of its own in each (meshes 0 to 15) and a lamp in each (mesh 16, shared), cooked
    // with "scene": {"world": {...}}: the world and a manifest per cell; a pack in which each cell's own entries make one run
    // (in GUID order they do not); loaded through the manager, world, cell and what the cell lists.
    const ScratchDirectory directory{test_name()};
    GltfBuilder builder;
    std::array<float, 24> corners{};
    for (std::size_t corner = 0; corner < 8; ++corner)
    {
        corners[corner * 3] = (corner & 1U) != 0 ? 1.0F : -1.0F;
        corners[corner * 3 + 1] = (corner & 2U) != 0 ? 1.0F : -1.0F;
        corners[corner * 3 + 2] = (corner & 4U) != 0 ? 1.0F : -1.0F;
    }
    const std::array<std::uint16_t, 36> faces{0, 2, 1, 1, 2, 3, 4, 5, 6, 5, 7, 6, 0, 1, 4, 1, 5, 4, 2, 6, 3, 3, 6, 7, 0, 4, 2, 2, 4, 6, 1, 3, 5, 3, 7, 5};
    const std::size_t position = builder.accessor(static_cast<int>(builder.view(bytes_of(std::span{corners}))), FLOAT, 8, "VEC3", R"(,"min":[-1,-1,-1],"max":[1,1,1])");
    const std::size_t index = builder.accessor(static_cast<int>(builder.view(bytes_of(std::span{faces}))), UNSIGNED_SHORT, 36, "SCALAR");
    std::string children;
    for (std::uint32_t mesh = 0; mesh <= 16; ++mesh)
    {
        builder.meshes.push_back(std::format(R"({{"name":"{}","primitives":[{{"attributes":{{"POSITION":{}}},"indices":{}}}]}})",
                                             mesh == 16 ? std::string{"lamp"} : std::format("block_{}", mesh), position, index));
    }
    builder.nodes.emplace_back();
    for (std::uint32_t cell = 0; cell < 16; ++cell)
    {
        const float x = static_cast<float>(cell % 4) * 16.0F;
        const float z = static_cast<float>(cell / 4) * 16.0F;
        builder.nodes.push_back(std::format(R"({{"name":"block","mesh":{},"translation":[{},1,{}]}})", cell, x + 8.0F, z + 8.0F));
        builder.nodes.push_back(std::format(R"({{"name":"lamp","mesh":16,"translation":[{},3,{}]}})", x + 2.0F, z + 2.0F));
        children += std::format("{}{},{}", children.empty() ? "" : ",", builder.nodes.size() - 2, builder.nodes.size() - 1);
    }
    builder.nodes[0] = std::format(R"({{"name":"street","children":[{}]}})", children);
    gfx::tests::write_file(directory.file("street.glb"), builder.glb());

    // The sidecar round trips, writes only what differs, keeps {} for the defaults, refuses what is wrong; the settings text
    // names the world and the GUID (the cells' GUIDs derive from it).
    AssetMeta meta{.guid = AssetGuid{0x5EED000000000001ULL, 0x8000000000000081ULL}};
    meta.scene_world = SceneWorldSettings{.cell_size = 16.0F, .layer = "streets"};
    const std::string sidecar = format_meta(meta);
    EXPECT_TRUE(sidecar.contains(R"("world": {"cell_size": 16, "layer": "streets"})")) << sidecar;
    EXPECT_EQ(parse_meta(sidecar), meta);
    AssetMeta plain{.guid = meta.guid, .scene_world = SceneWorldSettings{}};
    EXPECT_TRUE(format_meta(plain).contains(R"("world": {})"));
    EXPECT_EQ(parse_meta(format_meta(plain)), plain);
    EXPECT_TRUE(settings_text(meta, ImportKind::SCENE).contains(std::format(R"(world=cell_size:16,layer:"streets";guid={};)", meta.guid)));
    EXPECT_NE(settings_text(meta, ImportKind::SCENE), settings_text(plain, ImportKind::SCENE));
    for (const std::string_view wrong : {R"("world": {"cell_size": 0})", R"("world": {"cell_size": -4})", R"("world": {"layer": ""})",
                                         R"("world": {"layer": 5})", R"("world": {"size": 4})", R"("world": 3)"})
    {
        const std::expected<AssetMeta, ImportError> refused =
            parse_meta(std::format(R"({{"format": "gfx.asset.meta", "version": 1, "guid": "{}", "scene": {{{}}}}})", meta.guid, wrong));
        ASSERT_FALSE(refused) << wrong;
        EXPECT_EQ(refused.error().code, ImportErrorCode::INVALID_CONTENT) << wrong;
    }
    gfx::tests::write_file(directory.file("street.glb.meta"), text_bytes(sidecar));

    // Cooked: the contents, 17 meshes, the default material, 16 manifests, the world.
    DerivedDataCache cache{directory.file("cache")};
    AssetCooker cooker{CookerDescription{.cache = &cache, .root = directory.file("")}};
    const std::expected<std::vector<CookedAsset>, ImportError> cooked = cooker.cook(directory.file("street.glb"));
    ASSERT_TRUE(cooked) << cooked.error().message;
    ASSERT_EQ(cooked->size(), 1U + 17U + 1U + 16U + 1U);
    const AssetGuid world_guid = derive_asset_guid(meta.guid, WORLD_KEY);
    const auto world_asset = std::ranges::find(*cooked, world_guid, &CookedAsset::guid);
    ASSERT_NE(world_asset, cooked->end());
    EXPECT_EQ(world_asset->type, asset_type_id<WorldAsset>());
    EXPECT_TRUE(world_asset->dependencies.empty()) << "a streamer requests the cells";
    ASSERT_TRUE(write_asset_pack(*cooked, directory.file("street.gfxpack")));
    const std::vector<std::byte> pack = read_whole_file(directory.file("street.gfxpack"));

    // Each cell needs its manifest, its block, the lamp and the default material: its own two in one run, the shared two in
    // another (the last cell along the curve lies just before them: one run); in GUID order the cells' own entries scatter.
    const std::expected<WorldPackLayout, ImportError> layout = inspect_world_pack(pack);
    ASSERT_TRUE(layout) << layout.error().message;
    ASSERT_EQ(layout->cells.size(), 16U);
    for (const WorldCellLayout& cell : layout->cells)
    {
        EXPECT_EQ(cell.layer, 0U);
        EXPECT_EQ(cell.entries, 4U);
        EXPECT_EQ(cell.shared_entries, 2U);
        EXPECT_EQ(cell.own_runs, 1U) << cell.coordinates.x << ", " << cell.coordinates.z;
        EXPECT_EQ(cell.runs, &cell == &layout->cells.back() ? 1U : 2U);
        EXPECT_GT(cell.bytes, 0U);
    }
    EXPECT_EQ(layout->own_seeks, 0U);
    EXPECT_EQ(layout->seeks, 15U);
    std::vector<CookedAsset> unordered = *cooked;
    for (CookedAsset& asset : unordered)
    {
        asset.pack_order = 0;
    }
    ASSERT_TRUE(write_asset_pack(unordered, directory.file("unordered.gfxpack")));
    const std::expected<WorldPackLayout, ImportError> scattered = inspect_world_pack(read_whole_file(directory.file("unordered.gfxpack")));
    ASSERT_TRUE(scattered) << scattered.error().message;
    EXPECT_GT(scattered->own_seeks, 4U) << "GUID order puts few manifests beside their blocks";
    ASSERT_TRUE(write_asset_pack(std::span{*cooked}.first(1), directory.file("contents.gfxpack")));
    const std::expected<WorldPackLayout, ImportError> no_world = inspect_world_pack(read_whole_file(directory.file("contents.gfxpack")));
    ASSERT_FALSE(no_world);
    EXPECT_EQ(no_world.error().code, ImportErrorCode::INVALID_CONTENT);

    // Cooked again: every part from the cache, the same pack.
    AssetCooker again{CookerDescription{.cache = &cache, .root = directory.file("")}};
    const std::expected<std::vector<CookedAsset>, ImportError> cached = again.cook(directory.file("street.glb"));
    ASSERT_TRUE(cached) << cached.error().message;
    EXPECT_TRUE(cached->front().cached);
    ASSERT_TRUE(write_asset_pack(*cached, directory.file("again.gfxpack")));
    EXPECT_EQ(read_whole_file(directory.file("again.gfxpack")), pack);

    // Loaded: the world, a cell's manifest, the block it lists.
    ThreadPoolIoBackend io{2};
    VirtualFilesystem filesystem{io};
    ASSERT_TRUE(filesystem.mount({.path = directory.file("street.gfxpack"), .unbuffered = false}));
    PackAssetSource packs{filesystem};
    AssetManager manager{AssetManagerDescription{.source = &packs}};
    manager.register_type<WorldAsset>();
    manager.register_type<WorldCellAsset>();
    manager.register_type<MeshAsset>();
    manager.register_type<MaterialAsset>();
    AssetReference<WorldAsset> world = manager.request<WorldAsset>(world_guid);
    std::uint64_t frame = 0;
    while (manager.state(world) != AssetState::READY && manager.state(world) != AssetState::LOAD_FAILED && frame < 100000)
    {
        manager.pump(++frame);
    }
    ASSERT_EQ(manager.state(world), AssetState::READY) << manager.error(world).message;
    const WorldView& view = manager.get(world).view;
    ASSERT_EQ(view.cell_count(), 16U);
    EXPECT_EQ(view.cell_size(), 16.0F);
    EXPECT_EQ(view.layer(0).name, "streets");
    AssetReference<WorldCellAsset> cell = manager.request<WorldCellAsset>(view.cell(0).manifest);
    while (manager.state(cell) != AssetState::READY && manager.state(cell) != AssetState::LOAD_FAILED && frame < 200000)
    {
        manager.pump(++frame);
    }
    ASSERT_EQ(manager.state(cell), AssetState::READY) << manager.error(cell).message;
    const WorldCellView& listing = manager.get(cell).view;
    EXPECT_EQ(listing.coordinates(), view.cell(0).coordinates);
    ASSERT_EQ(listing.instance_count(), 2U);
    EXPECT_EQ(listing.instance(0).translation, (std::array{8.0F, 1.0F, 8.0F}));
    AssetReference<MeshAsset> block = manager.request<MeshAsset>(listing.asset(listing.instance(0).asset).guid);
    while (manager.state(block) != AssetState::READY && manager.state(block) != AssetState::LOAD_FAILED && frame < 300000)
    {
        manager.pump(++frame);
    }
    ASSERT_EQ(manager.state(block), AssetState::READY) << manager.error(block).message;
}

} // namespace
