/// @file content.cpp
/// @brief The asset examples' content: PNG and glTF writers, generated meshes, cooking into a pack, mounting it.
module asset_examples.content;

import std;

namespace asset_examples
{

namespace
{

/// A value of [0, 1] at each integer point of space.
auto
lattice(std::int32_t x,
        std::int32_t y,
        std::int32_t z) noexcept -> float
{
    std::uint32_t hash = static_cast<std::uint32_t>(x) * 374761393U + static_cast<std::uint32_t>(y) * 668265263U + static_cast<std::uint32_t>(z) * 2147483647U;
    hash = (hash ^ (hash >> 13U)) * 1274126177U;
    return static_cast<float>((hash ^ (hash >> 16U)) & 0xFFFFFFU) / 16777215.0F;
}

/// Value noise in space: the lattice interpolated smoothly.
auto
value_noise(float x,
            float y,
            float z) noexcept -> float
{
    const std::array<float, 3> floors{std::floor(x), std::floor(y), std::floor(z)};
    const std::array<std::int32_t, 3> cell{static_cast<std::int32_t>(floors[0]), static_cast<std::int32_t>(floors[1]), static_cast<std::int32_t>(floors[2])};
    std::array<float, 3> t{x - floors[0], y - floors[1], z - floors[2]};
    for (float& value : t)
    {
        value = value * value * (3.0F - 2.0F * value);
    }
    const auto at = [&](std::int32_t dx, std::int32_t dy, std::int32_t dz) { return lattice(cell[0] + dx, cell[1] + dy, cell[2] + dz); };
    const float x00 = std::lerp(at(0, 0, 0), at(1, 0, 0), t[0]);
    const float x10 = std::lerp(at(0, 1, 0), at(1, 1, 0), t[0]);
    const float x01 = std::lerp(at(0, 0, 1), at(1, 0, 1), t[0]);
    const float x11 = std::lerp(at(0, 1, 1), at(1, 1, 1), t[0]);
    return std::lerp(std::lerp(x00, x10, t[1]), std::lerp(x01, x11, t[1]), t[2]);
}

/// Octaves of value noise (about 0 to 1).
auto
fractal_noise(float x,
              float y,
              float z,
              std::uint32_t octaves) noexcept -> float
{
    float sum = 0.0F;
    float amplitude = 0.5F;
    for (std::uint32_t octave = 0; octave < octaves; ++octave)
    {
        sum += amplitude * value_noise(x, y, z);
        x = x * 2.03F + 17.0F;
        y = y * 2.03F + 31.0F;
        z = z * 2.03F + 47.0F;
        amplitude *= 0.5F;
    }
    return sum;
}

} // namespace

namespace
{

using gfx::assets::AssetCooker;
using gfx::assets::CookedAsset;
using gfx::assets::DerivedDataCache;
using gfx::assets::ImportError;

/// CRC-32 (PNG's) of @p bytes, continuing @p crc.
auto
crc32(std::span<const std::byte> bytes,
      std::uint32_t crc = 0) -> std::uint32_t
{
    // A table of the 256 byte values, made once.
    static const std::array<std::uint32_t, 256> TABLE = []
    {
        std::array<std::uint32_t, 256> table{};
        for (std::uint32_t value = 0; value < 256; ++value)
        {
            std::uint32_t c = value;
            for (int bit = 0; bit < 8; ++bit)
            {
                c = (c & 1U) != 0 ? 0xEDB88320U ^ (c >> 1U) : c >> 1U;
            }
            table[value] = c;
        }
        return table;
    }();
    crc = ~crc;
    for (const std::byte byte : bytes)
    {
        crc = TABLE[(crc ^ std::to_integer<std::uint32_t>(byte)) & 0xFFU] ^ (crc >> 8U);
    }
    return ~crc;
}

/// Appends @p value big-endian.
void
append_big_endian(std::vector<std::byte>& out,
                  std::uint32_t value)
{
    for (int shift = 24; shift >= 0; shift -= 8)
    {
        out.push_back(static_cast<std::byte>((value >> static_cast<std::uint32_t>(shift)) & 0xFFU));
    }
}

/// Appends a PNG chunk.
void
append_chunk(std::vector<std::byte>& out,
             std::string_view type,
             std::span<const std::byte> data)
{
    // Length, type, data, CRC of type and data.
    append_big_endian(out, static_cast<std::uint32_t>(data.size()));
    const std::size_t typed = out.size();
    for (const char c : type)
    {
        out.push_back(static_cast<std::byte>(c));
    }
    out.insert(out.end(), data.begin(), data.end());
    append_big_endian(out, crc32(std::span{out}.subspan(typed)));
}

/// @p text as UTF-8 bytes.
auto
as_bytes(std::string_view text) -> std::span<const std::byte>
{
    return std::as_bytes(std::span{text.data(), text.size()});
}

/// Base64 of @p bytes.
auto
base64(std::span<const std::byte> bytes) -> std::string
{
    static constexpr std::string_view DIGITS = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string text{};
    text.reserve((bytes.size() + 2) / 3 * 4);
    for (std::size_t i = 0; i < bytes.size(); i += 3)
    {
        // Three bytes (zeros past the end) into four digits, '=' for the missing ones.
        const std::size_t count = std::min<std::size_t>(3, bytes.size() - i);
        std::uint32_t word = 0;
        for (std::size_t k = 0; k < 3; ++k)
        {
            word = (word << 8U) | (k < count ? std::to_integer<std::uint32_t>(bytes[i + k]) : 0U);
        }
        for (std::size_t k = 0; k < 4; ++k)
        {
            text.push_back(k <= count ? DIGITS[(word >> (18U - 6U * static_cast<std::uint32_t>(k))) & 0x3FU] : '=');
        }
    }
    return text;
}

/// Appends @p values' bytes to @p buffer (4-byte aligned first) and returns where they start.
template<class T>
auto
append_values(std::vector<std::byte>& buffer,
              std::span<const T> values) -> std::size_t
{
    while (buffer.size() % 4 != 0)
    {
        buffer.push_back(std::byte{0});
    }
    const std::size_t offset = buffer.size();
    const std::span<const std::byte> bytes = std::as_bytes(values);
    buffer.insert(buffer.end(), bytes.begin(), bytes.end());
    return offset;
}

/// A float as JSON (shortest text that reads back the same).
auto
json_number(float value) -> std::string
{
    return std::format("{}", value);
}

/// Normalized @p v.
auto
normalized(std::array<float, 3> v) -> std::array<float, 3>
{
    const float length = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
    return length > 0.0F ? std::array{v[0] / length, v[1] / length, v[2] / length} : std::array{0.0F, 1.0F, 0.0F};
}

/// A failure of the cooker as an exception.
[[noreturn]] void
throw_import_error(std::string_view what,
                   const ImportError& error)
{
    throw std::runtime_error{std::format("{}: {} ({}){}{}", what, error.message, gfx::to_string(error.code),
                                         error.path.empty() ? "" : " in ", error.path)};
}

} // namespace

auto
encode_png(std::uint32_t width,
           std::uint32_t height,
           std::uint32_t channels,
           std::span<const std::byte> samples) -> std::vector<std::byte>
{
    // Rows behind a filter byte 0, in stored deflate blocks of at most 65 535 bytes, zlib's header and Adler-32 around them.
    if (channels < 1 || channels > 4 || samples.size() != std::size_t{width} * height * channels)
    {
        throw std::invalid_argument{"encode_png: the samples do not match the size"};
    }
    std::vector<std::byte> raw{};
    raw.reserve((std::size_t{width} * channels + 1) * height);
    for (std::uint32_t row = 0; row < height; ++row)
    {
        raw.push_back(std::byte{0});
        const auto line = samples.subspan(std::size_t{row} * width * channels, std::size_t{width} * channels);
        raw.insert(raw.end(), line.begin(), line.end());
    }
    std::vector<std::byte> zlib{std::byte{0x78}, std::byte{0x01}};
    for (std::size_t offset = 0; offset < raw.size() || offset == 0;)
    {
        const std::size_t length = std::min<std::size_t>(65535, raw.size() - offset);
        const bool last = offset + length == raw.size();
        zlib.push_back(std::byte{static_cast<std::uint8_t>(last ? 1 : 0)});
        zlib.push_back(static_cast<std::byte>(length & 0xFFU));
        zlib.push_back(static_cast<std::byte>(length >> 8U));
        zlib.push_back(static_cast<std::byte>(~length & 0xFFU));
        zlib.push_back(static_cast<std::byte>((~length >> 8U) & 0xFFU));
        zlib.insert(zlib.end(), raw.begin() + static_cast<std::ptrdiff_t>(offset), raw.begin() + static_cast<std::ptrdiff_t>(offset + length));
        offset += length;
        if (last)
        {
            break;
        }
    }
    std::uint32_t a = 1;
    std::uint32_t b = 0;
    for (const std::byte byte : raw)
    {
        a = (a + std::to_integer<std::uint32_t>(byte)) % 65521U;
        b = (b + a) % 65521U;
    }
    append_big_endian(zlib, (b << 16U) | a);

    static constexpr std::array<std::uint8_t, 5> COLOR_TYPES{0, 0, 4, 2, 6};
    std::vector<std::byte> header{};
    append_big_endian(header, width);
    append_big_endian(header, height);
    header.push_back(std::byte{8});
    header.push_back(std::byte{COLOR_TYPES[channels]});
    header.push_back(std::byte{0});
    header.push_back(std::byte{0});
    header.push_back(std::byte{0});

    std::vector<std::byte> png{std::byte{0x89}, std::byte{'P'}, std::byte{'N'}, std::byte{'G'},
                               std::byte{0x0D}, std::byte{0x0A}, std::byte{0x1A}, std::byte{0x0A}};
    append_chunk(png, "IHDR", header);
    append_chunk(png, "IDAT", zlib);
    append_chunk(png, "IEND", {});
    return png;
}

void
write_file(const std::filesystem::path& path,
           std::span<const std::byte> bytes)
{
    // Its directories, then the bytes.
    if (path.has_parent_path())
    {
        std::filesystem::create_directories(path.parent_path());
    }
    std::ofstream file{path, std::ios::binary | std::ios::trunc};
    file.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    if (!file)
    {
        throw std::runtime_error{std::format("cannot write '{}'", path_text(path))};
    }
}

void
write_file(const std::filesystem::path& path,
           std::string_view text)
{
    write_file(path, as_bytes(text));
}

void
write_sidecar(const std::filesystem::path& source,
              const gfx::assets::AssetMeta& meta)
{
    write_file(std::filesystem::path{source}.concat(".meta"), gfx::assets::format_meta(meta));
}

auto
path_text(const std::filesystem::path& path) -> std::string
{
    const std::u8string text = path.generic_u8string();
    return std::string{text.begin(), text.end()};
}

auto
box_mesh(std::string name,
         std::array<float, 3> half,
         float uv_scale) -> GeneratedMesh
{
    // Six faces of four vertices, each face's texture coordinates its size in meters.
    GeneratedMesh mesh{.name = std::move(name)};
    for (int axis = 0; axis < 3; ++axis)
    {
        for (const float sign : {1.0F, -1.0F})
        {
            const int u_axis = (axis + 1) % 3;
            const int v_axis = (axis + 2) % 3;
            std::array<float, 3> normal{};
            normal[static_cast<std::size_t>(axis)] = sign;
            const auto first = static_cast<std::uint32_t>(mesh.positions.size());
            for (int corner = 0; corner < 4; ++corner)
            {
                const float u = (corner == 1 || corner == 2) ? 1.0F : -1.0F;
                const float v = corner >= 2 ? 1.0F : -1.0F;
                std::array<float, 3> position{};
                position[static_cast<std::size_t>(axis)] = sign * half[static_cast<std::size_t>(axis)];
                position[static_cast<std::size_t>(u_axis)] = u * half[static_cast<std::size_t>(u_axis)];
                position[static_cast<std::size_t>(v_axis)] = v * half[static_cast<std::size_t>(v_axis)];
                mesh.positions.push_back(position);
                mesh.normals.push_back(normal);
                mesh.uvs.push_back({(u + 1.0F) * half[static_cast<std::size_t>(u_axis)] * uv_scale,
                                    (v + 1.0F) * half[static_cast<std::size_t>(v_axis)] * uv_scale});
            }
            // u × v is +axis: counter-clockwise from outside for the positive face, reversed for the negative one.
            if (sign > 0.0F)
            {
                mesh.indices.insert(mesh.indices.end(), {first, first + 1, first + 2, first, first + 2, first + 3});
            }
            else
            {
                mesh.indices.insert(mesh.indices.end(), {first, first + 2, first + 1, first, first + 3, first + 2});
            }
        }
    }
    return mesh;
}

auto
plane_mesh(std::string name,
           float size,
           std::uint32_t cells,
           float uv_repeat) -> GeneratedMesh
{
    // A grid of (cells + 1)² vertices in XZ, facing +Y.
    GeneratedMesh mesh{.name = std::move(name)};
    const std::uint32_t side = cells + 1;
    for (std::uint32_t z = 0; z < side; ++z)
    {
        for (std::uint32_t x = 0; x < side; ++x)
        {
            const float u = static_cast<float>(x) / static_cast<float>(cells);
            const float v = static_cast<float>(z) / static_cast<float>(cells);
            mesh.positions.push_back({(u - 0.5F) * size, 0.0F, (v - 0.5F) * size});
            mesh.normals.push_back({0.0F, 1.0F, 0.0F});
            mesh.uvs.push_back({u * uv_repeat, v * uv_repeat});
        }
    }
    for (std::uint32_t z = 0; z < cells; ++z)
    {
        for (std::uint32_t x = 0; x < cells; ++x)
        {
            // Seen from above (+Y), +Z toward the viewer's bottom: (x, z), (x, z + 1), (x + 1, z + 1) turns counter-clockwise.
            const std::uint32_t a = z * side + x;
            const std::uint32_t b = a + side;
            mesh.indices.insert(mesh.indices.end(), {a, b, b + 1, a, b + 1, a + 1});
        }
    }
    return mesh;
}

auto
sphere_mesh(std::string name,
            float radius,
            std::uint32_t segments,
            std::uint32_t rings) -> GeneratedMesh
{
    // Rings from the north pole down, each a seam-duplicated circle.
    GeneratedMesh mesh{.name = std::move(name)};
    for (std::uint32_t ring = 0; ring <= rings; ++ring)
    {
        const float polar = std::numbers::pi_v<float> * static_cast<float>(ring) / static_cast<float>(rings);
        for (std::uint32_t segment = 0; segment <= segments; ++segment)
        {
            const float azimuth = 2.0F * std::numbers::pi_v<float> * static_cast<float>(segment) / static_cast<float>(segments);
            const std::array<float, 3> normal{std::sin(polar) * std::cos(azimuth), std::cos(polar), -std::sin(polar) * std::sin(azimuth)};
            mesh.positions.push_back({normal[0] * radius, normal[1] * radius, normal[2] * radius});
            mesh.normals.push_back(normal);
            mesh.uvs.push_back({static_cast<float>(segment) / static_cast<float>(segments) * 4.0F,
                                static_cast<float>(ring) / static_cast<float>(rings) * 2.0F});
        }
    }
    const std::uint32_t row = segments + 1;
    for (std::uint32_t ring = 0; ring < rings; ++ring)
    {
        for (std::uint32_t segment = 0; segment < segments; ++segment)
        {
            const std::uint32_t a = ring * row + segment;
            const std::uint32_t b = a + row;
            if (ring != 0)
            {
                mesh.indices.insert(mesh.indices.end(), {a, b, a + 1});
            }
            if (ring + 1 != rings)
            {
                mesh.indices.insert(mesh.indices.end(), {a + 1, b, b + 1});
            }
        }
    }
    return mesh;
}

auto
torus_mesh(std::string name,
           float major,
           float minor,
           std::uint32_t segments,
           std::uint32_t sides) -> GeneratedMesh
{
    // A circle of tube sections around Y.
    GeneratedMesh mesh{.name = std::move(name)};
    for (std::uint32_t segment = 0; segment <= segments; ++segment)
    {
        const float around = 2.0F * std::numbers::pi_v<float> * static_cast<float>(segment) / static_cast<float>(segments);
        const std::array<float, 3> outward{std::cos(around), 0.0F, -std::sin(around)};
        for (std::uint32_t side = 0; side <= sides; ++side)
        {
            const float tube = 2.0F * std::numbers::pi_v<float> * static_cast<float>(side) / static_cast<float>(sides);
            const std::array<float, 3> normal = normalized({outward[0] * std::cos(tube), std::sin(tube), outward[2] * std::cos(tube)});
            mesh.positions.push_back({outward[0] * major + normal[0] * minor, normal[1] * minor, outward[2] * major + normal[2] * minor});
            mesh.normals.push_back(normal);
            mesh.uvs.push_back({static_cast<float>(segment) / static_cast<float>(segments) * 8.0F,
                                static_cast<float>(side) / static_cast<float>(sides) * 2.0F});
        }
    }
    const std::uint32_t row = sides + 1;
    for (std::uint32_t segment = 0; segment < segments; ++segment)
    {
        for (std::uint32_t side = 0; side < sides; ++side)
        {
            const std::uint32_t a = segment * row + side;
            const std::uint32_t b = a + row;
            mesh.indices.insert(mesh.indices.end(), {a, a + 1, b + 1, a, b + 1, b});
        }
    }
    return mesh;
}

auto
gltf_text(std::span<const GeneratedMesh> meshes,
          std::span<const GeneratedMaterial> materials) -> std::string
{
    // A node per mesh at the origin.
    std::vector<GeneratedNode> nodes;
    nodes.reserve(meshes.size());
    for (std::size_t index = 0; index < meshes.size(); ++index)
    {
        nodes.push_back({.name = meshes[index].name, .mesh = static_cast<std::uint32_t>(index)});
    }
    return gltf_text(meshes, materials, nodes);
}

auto
gltf_text(std::span<const GeneratedMesh> meshes,
          std::span<const GeneratedMaterial> materials,
          std::span<const GeneratedNode> placed) -> std::string
{
    // One buffer holding every mesh's attributes and indices; an accessor and a buffer view each.
    std::vector<std::byte> buffer{};
    std::string views{};
    std::string accessors{};
    std::string mesh_entries{};
    std::string nodes{};
    std::string node_list{};
    std::uint32_t accessor = 0;
    const auto add_accessor = [&](std::size_t offset, std::size_t bytes, std::size_t count, std::string_view type,
                                  std::uint32_t component, std::uint32_t target, std::string_view extra)
    {
        views += std::format("{}{{\"buffer\":0,\"byteOffset\":{},\"byteLength\":{},\"target\":{}}}", accessor == 0 ? "" : ",",
                             offset, bytes, target);
        accessors += std::format("{}{{\"bufferView\":{},\"componentType\":{},\"count\":{},\"type\":\"{}\"{}}}",
                                 accessor == 0 ? "" : ",", accessor, component, count, type, extra);
        return accessor++;
    };
    for (std::size_t index = 0; index < meshes.size(); ++index)
    {
        const GeneratedMesh& mesh = meshes[index];
        std::array<float, 3> low{std::numeric_limits<float>::max(), std::numeric_limits<float>::max(), std::numeric_limits<float>::max()};
        std::array<float, 3> high{-low[0], -low[1], -low[2]};
        for (const auto& position : mesh.positions)
        {
            for (std::size_t axis = 0; axis < 3; ++axis)
            {
                low[axis] = std::min(low[axis], position[axis]);
                high[axis] = std::max(high[axis], position[axis]);
            }
        }
        const std::size_t positions = append_values(buffer, std::span{mesh.positions});
        const std::uint32_t position_accessor = add_accessor(
            positions, mesh.positions.size() * 12, mesh.positions.size(), "VEC3", 5126, 34962,
            std::format(",\"min\":[{},{},{}],\"max\":[{},{},{}]", json_number(low[0]), json_number(low[1]), json_number(low[2]),
                        json_number(high[0]), json_number(high[1]), json_number(high[2])));
        const std::size_t normals = append_values(buffer, std::span{mesh.normals});
        const std::uint32_t normal_accessor = add_accessor(normals, mesh.normals.size() * 12, mesh.normals.size(), "VEC3", 5126, 34962, "");
        const std::size_t uvs = append_values(buffer, std::span{mesh.uvs});
        const std::uint32_t uv_accessor = add_accessor(uvs, mesh.uvs.size() * 8, mesh.uvs.size(), "VEC2", 5126, 34962, "");
        const std::size_t indices = append_values(buffer, std::span{mesh.indices});
        const std::uint32_t index_accessor = add_accessor(indices, mesh.indices.size() * 4, mesh.indices.size(), "SCALAR", 5125, 34963, "");
        mesh_entries += std::format("{}{{\"name\":\"{}\",\"primitives\":[{{\"attributes\":{{\"POSITION\":{},\"NORMAL\":{},"
                                    "\"TEXCOORD_0\":{}}},\"indices\":{}{}}}]}}",
                                    index == 0 ? "" : ",", mesh.name, position_accessor, normal_accessor, uv_accessor, index_accessor,
                                    mesh.material >= 0 ? std::format(",\"material\":{}", mesh.material) : std::string{});
    }

    // The nodes: translation, rotation and scale written when they are not the identity's.
    for (std::size_t index = 0; index < placed.size(); ++index)
    {
        const GeneratedNode& node = placed[index];
        std::string transform{};
        if (node.translation != std::array{0.0F, 0.0F, 0.0F})
        {
            transform += std::format(",\"translation\":[{},{},{}]", json_number(node.translation[0]), json_number(node.translation[1]),
                                     json_number(node.translation[2]));
        }
        if (node.rotation != std::array{0.0F, 0.0F, 0.0F, 1.0F})
        {
            transform += std::format(",\"rotation\":[{},{},{},{}]", json_number(node.rotation[0]), json_number(node.rotation[1]),
                                     json_number(node.rotation[2]), json_number(node.rotation[3]));
        }
        if (node.scale != 1.0F)
        {
            transform += std::format(",\"scale\":[{0},{0},{0}]", json_number(node.scale));
        }
        nodes += std::format("{}{{\"name\":\"{}\",\"mesh\":{}{}}}", index == 0 ? "" : ",", node.name, node.mesh, transform);
        node_list += std::format("{}{}", index == 0 ? "" : ",", index);
    }

    // Materials, their textures and images (one image per distinct file).
    std::vector<std::string> images{};
    std::string material_entries{};
    for (std::size_t index = 0; index < materials.size(); ++index)
    {
        const GeneratedMaterial& material = materials[index];
        std::string texture{};
        if (!material.base_color_image.empty())
        {
            auto found = std::ranges::find(images, material.base_color_image);
            if (found == images.end())
            {
                images.push_back(material.base_color_image);
                found = images.end() - 1;
            }
            texture = std::format(",\"baseColorTexture\":{{\"index\":{}}}", found - images.begin());
        }
        material_entries += std::format(
            "{}{{\"name\":\"{}\",\"pbrMetallicRoughness\":{{\"baseColorFactor\":[{},{},{},{}]{},\"metallicFactor\":{},"
            "\"roughnessFactor\":{}}}}}",
            index == 0 ? "" : ",", material.name, json_number(material.base_color[0]), json_number(material.base_color[1]),
            json_number(material.base_color[2]), json_number(material.base_color[3]), texture, json_number(material.metallic),
            json_number(material.roughness));
    }
    std::string image_entries{};
    std::string texture_entries{};
    for (std::size_t index = 0; index < images.size(); ++index)
    {
        image_entries += std::format("{}{{\"uri\":\"{}\"}}", index == 0 ? "" : ",", images[index]);
        texture_entries += std::format("{}{{\"source\":{},\"sampler\":0}}", index == 0 ? "" : ",", index);
    }

    std::string text = std::format(
        "{{\"asset\":{{\"version\":\"2.0\",\"generator\":\"gfx asset examples\"}},\"scene\":0,\"scenes\":[{{\"nodes\":[{}]}}],"
        "\"nodes\":[{}],\"meshes\":[{}],\"accessors\":[{}],\"bufferViews\":[{}],"
        "\"buffers\":[{{\"byteLength\":{},\"uri\":\"data:application/octet-stream;base64,{}\"}}]",
        node_list, nodes, mesh_entries, accessors, views, buffer.size(), base64(buffer));
    if (!materials.empty())
    {
        text += std::format(",\"materials\":[{}]", material_entries);
    }
    if (!images.empty())
    {
        text += std::format(",\"images\":[{}],\"textures\":[{}],"
                            "\"samplers\":[{{\"magFilter\":9729,\"minFilter\":9987,\"wrapS\":10497,\"wrapT\":10497}}]",
                            image_entries, texture_entries);
    }
    text += "}\n";
    return text;
}

auto
cooker_description(const std::filesystem::path& directory,
                   DerivedDataCache& cache,
                   gfx::JobScheduler* scheduler) -> gfx::assets::CookerDescription
{
    return gfx::assets::CookerDescription{.cache = &cache, .scheduler = scheduler, .root = path_text(directory)};
}

auto
cook_pack(const std::filesystem::path& directory,
          std::span<const std::string> sources,
          const std::filesystem::path& pack,
          const std::filesystem::path& cache_directory,
          gfx::JobScheduler* scheduler) -> CookReport
{
    // Every source's variants through the cache, then one pack of them all.
    const auto start = std::chrono::steady_clock::now();
    DerivedDataCache cache{path_text(cache_directory)};
    AssetCooker cooker{cooker_description(directory, cache, scheduler)};
    std::vector<CookedAsset> assets{};
    for (const std::string& source : sources)
    {
        std::expected<std::vector<CookedAsset>, ImportError> cooked = cooker.cook(path_text(directory / source));
        if (!cooked)
        {
            throw_import_error(std::format("cooking '{}'", source), cooked.error());
        }
        std::ranges::move(*cooked, std::back_inserter(assets));
    }
    if (const std::expected<void, ImportError> written = gfx::assets::write_asset_pack(assets, path_text(pack)); !written)
    {
        throw_import_error(std::format("writing the pack '{}'", path_text(pack)), written.error());
    }
    const gfx::assets::CookerStatistics statistics = cooker.statistics();
    return CookReport{.assets = static_cast<std::uint32_t>(assets.size()),
                      .cooked = statistics.cooked,
                      .cached = statistics.cached,
                      .bytes = std::filesystem::file_size(pack),
                      .seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count()};
}

MountedPack::MountedPack(const std::filesystem::path& pack,
                         std::uint32_t io_threads)
    : m_io{io_threads}
    , m_filesystem{m_io}
    , m_source{m_filesystem}
{
    mount(pack);
}

void
MountedPack::mount(const std::filesystem::path& pack)
{
    // The pack read around the operating system's cache, as games ship them.
    const auto mounted = m_filesystem.mount({.path = path_text(pack), .access = gfx::assets::MountAccess::READ, .unbuffered = true});
    if (!mounted)
    {
        throw std::runtime_error{std::format("cannot mount '{}': {} {}", path_text(pack), gfx::to_string(mounted.error().code),
                                             mounted.error().detail)};
    }
}

void
compute_normals(GeneratedMesh& mesh)
{
    std::vector<std::array<double, 3>> sums(mesh.positions.size(), {0.0, 0.0, 0.0});
    for (std::size_t triangle = 0; triangle + 2 < mesh.indices.size(); triangle += 3)
    {
        const auto& a = mesh.positions[mesh.indices[triangle]];
        const auto& b = mesh.positions[mesh.indices[triangle + 1]];
        const auto& c = mesh.positions[mesh.indices[triangle + 2]];
        const std::array<double, 3> u{b[0] - a[0], b[1] - a[1], b[2] - a[2]};
        const std::array<double, 3> v{c[0] - a[0], c[1] - a[1], c[2] - a[2]};
        const std::array<double, 3> n{u[1] * v[2] - u[2] * v[1], u[2] * v[0] - u[0] * v[2], u[0] * v[1] - u[1] * v[0]};
        for (std::size_t corner = 0; corner < 3; ++corner)
        {
            for (std::size_t axis = 0; axis < 3; ++axis)
            {
                sums[mesh.indices[triangle + corner]][axis] += n[axis];
            }
        }
    }
    mesh.normals.resize(mesh.positions.size());
    for (std::size_t vertex = 0; vertex < sums.size(); ++vertex)
    {
        const auto& s = sums[vertex];
        const double length = std::sqrt(s[0] * s[0] + s[1] * s[1] + s[2] * s[2]);
        mesh.normals[vertex] = length > 0.0 ? std::array{static_cast<float>(s[0] / length), static_cast<float>(s[1] / length), static_cast<float>(s[2] / length)}
                                            : std::array{0.0F, 1.0F, 0.0F};
    }
}

auto
rock_mesh(std::string name,
          std::uint32_t segments,
          std::uint32_t rings,
          float radius,
          std::uint32_t seed) -> GeneratedMesh
{
    GeneratedMesh mesh{.name = std::move(name)};
    // Each seed reads the noise elsewhere (seed 0: where the first rock was made).
    const float offset = 37.0F * static_cast<float>(seed);
    const auto displaced = [offset, radius](float x, float y, float z) {
        const float bumps = fractal_noise(x * 1.6F + 3.0F + offset, y * 1.6F + 5.0F, z * 1.6F + 7.0F, 7);
        const float ridges = 1.0F - std::abs(2.0F * value_noise(x * 5.0F + offset, y * 5.0F, z * 5.0F) - 1.0F);
        const float scale = (0.72F + 0.55F * bumps + 0.05F * ridges) * radius;
        return std::array{x * scale, y * scale * 0.8F, z * scale};
    };
    mesh.positions.push_back(displaced(0.0F, 1.0F, 0.0F));
    mesh.uvs.push_back({0.5F, 0.0F});
    for (std::uint32_t ring = 1; ring < rings; ++ring)
    {
        const float theta = std::numbers::pi_v<float> * static_cast<float>(ring) / static_cast<float>(rings);
        for (std::uint32_t segment = 0; segment < segments; ++segment)
        {
            const float phi = 2.0F * std::numbers::pi_v<float> * static_cast<float>(segment) / static_cast<float>(segments);
            mesh.positions.push_back(displaced(std::sin(theta) * std::cos(phi), std::cos(theta), std::sin(theta) * std::sin(phi)));
            mesh.uvs.push_back({static_cast<float>(segment) / static_cast<float>(segments), static_cast<float>(ring) / static_cast<float>(rings)});
        }
    }
    mesh.positions.push_back(displaced(0.0F, -1.0F, 0.0F));
    mesh.uvs.push_back({0.5F, 1.0F});
    const auto ring_vertex = [segments](std::uint32_t ring, std::uint32_t segment) { return 1 + (ring - 1) * segments + segment % segments; };
    const std::uint32_t south = static_cast<std::uint32_t>(mesh.positions.size() - 1);
    for (std::uint32_t segment = 0; segment < segments; ++segment)
    {
        mesh.indices.insert(mesh.indices.end(), {0U, ring_vertex(1, segment + 1), ring_vertex(1, segment)});
        mesh.indices.insert(mesh.indices.end(), {south, ring_vertex(rings - 1, segment), ring_vertex(rings - 1, segment + 1)});
    }
    for (std::uint32_t ring = 1; ring + 1 < rings; ++ring)
    {
        for (std::uint32_t segment = 0; segment < segments; ++segment)
        {
            const std::uint32_t a = ring_vertex(ring, segment);
            const std::uint32_t b = ring_vertex(ring, segment + 1);
            const std::uint32_t c = ring_vertex(ring + 1, segment);
            const std::uint32_t d = ring_vertex(ring + 1, segment + 1);
            mesh.indices.insert(mesh.indices.end(), {a, b, c, c, b, d});
        }
    }
    compute_normals(mesh);
    return mesh;
}

} // namespace asset_examples
