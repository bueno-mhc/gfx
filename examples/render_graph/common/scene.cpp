/// @file scene.cpp
/// @brief The examples' meshes, their animation, their cameras and the frame's constants.
module render_graph_examples.scene;

import std;
import gfx;
import gfx.camera;

namespace render_graph_examples
{

namespace
{

using gfx::Matrix4;
using gfx::Quaternion;
using gfx::Vector3;
using gfx::Vector4;

constexpr float PI = std::numbers::pi_v<float>;

/// The meshes while they are built.
struct MeshBuilder
{
    std::vector<float> vertices{};
    std::vector<std::uint32_t> indices{};

    auto add_vertex(Vector3 position,
                    Vector3 normal) -> std::uint32_t
    {
        const auto index = static_cast<std::uint32_t>(vertices.size() / VERTEX_FLOATS);
        vertices.insert(vertices.end(), {position.x, position.y, position.z, normal.x, normal.y, normal.z});
        return index;
    }

    [[nodiscard]] auto position(std::uint32_t index) const -> Vector3
    {
        return {.x = vertices[index * VERTEX_FLOATS], .y = vertices[index * VERTEX_FLOATS + 1], .z = vertices[index * VERTEX_FLOATS + 2]};
    }

    [[nodiscard]] auto normal(std::uint32_t index) const -> Vector3
    {
        return {.x = vertices[index * VERTEX_FLOATS + 3], .y = vertices[index * VERTEX_FLOATS + 4], .z = vertices[index * VERTEX_FLOATS + 5]};
    }

    /// A triangle wound counterclockwise seen from outside (its vertices' normals say where outside is); none when degenerate.
    void add_triangle(std::uint32_t a,
                      std::uint32_t b,
                      std::uint32_t c)
    {
        const Vector3 face = gfx::cross(position(b) - position(a), position(c) - position(a));
        if (gfx::length_squared(face) < 1e-12F)
        {
            return;
        }
        const Vector3 outside = normal(a) + normal(b) + normal(c);
        if (gfx::dot(face, outside) < 0.0F)
        {
            std::swap(b, c);
        }
        indices.insert(indices.end(), {a, b, c});
    }
};

void
build_plane(MeshBuilder& builder)
{
    const Vector3 up{.y = 1.0F};
    const std::uint32_t a = builder.add_vertex({.x = -1.0F, .z = -1.0F}, up);
    const std::uint32_t b = builder.add_vertex({.x = 1.0F, .z = -1.0F}, up);
    const std::uint32_t c = builder.add_vertex({.x = 1.0F, .z = 1.0F}, up);
    const std::uint32_t d = builder.add_vertex({.x = -1.0F, .z = 1.0F}, up);
    builder.add_triangle(a, b, c);
    builder.add_triangle(a, c, d);
}

void
build_cube(MeshBuilder& builder)
{
    // Each face: its normal and two axes across it.
    const std::array<std::array<Vector3, 3>, 6> faces{{
        {Vector3{.x = 1.0F}, Vector3{.z = -1.0F}, Vector3{.y = 1.0F}},
        {Vector3{.x = -1.0F}, Vector3{.z = 1.0F}, Vector3{.y = 1.0F}},
        {Vector3{.y = 1.0F}, Vector3{.x = 1.0F}, Vector3{.z = -1.0F}},
        {Vector3{.y = -1.0F}, Vector3{.x = 1.0F}, Vector3{.z = 1.0F}},
        {Vector3{.z = 1.0F}, Vector3{.x = 1.0F}, Vector3{.y = 1.0F}},
        {Vector3{.z = -1.0F}, Vector3{.x = -1.0F}, Vector3{.y = 1.0F}},
    }};
    for (const auto& [normal, u, v] : faces)
    {
        const std::uint32_t a = builder.add_vertex(normal - u - v, normal);
        const std::uint32_t b = builder.add_vertex(normal + u - v, normal);
        const std::uint32_t c = builder.add_vertex(normal + u + v, normal);
        const std::uint32_t d = builder.add_vertex(normal - u + v, normal);
        builder.add_triangle(a, b, c);
        builder.add_triangle(a, c, d);
    }
}

void
build_sphere(MeshBuilder& builder)
{
    constexpr std::uint32_t RINGS = 24;
    constexpr std::uint32_t SEGMENTS = 48;
    const std::uint32_t first = static_cast<std::uint32_t>(builder.vertices.size() / VERTEX_FLOATS);
    for (std::uint32_t ring = 0; ring <= RINGS; ++ring)
    {
        const float theta = PI * static_cast<float>(ring) / RINGS;
        for (std::uint32_t segment = 0; segment <= SEGMENTS; ++segment)
        {
            const float phi = 2.0F * PI * static_cast<float>(segment) / SEGMENTS;
            const Vector3 point{.x = std::cos(phi) * std::sin(theta), .y = std::cos(theta), .z = std::sin(phi) * std::sin(theta)};
            (void)builder.add_vertex(point, point);
        }
    }
    for (std::uint32_t ring = 0; ring < RINGS; ++ring)
    {
        for (std::uint32_t segment = 0; segment < SEGMENTS; ++segment)
        {
            const std::uint32_t a = first + ring * (SEGMENTS + 1) + segment;
            const std::uint32_t b = a + SEGMENTS + 1;
            builder.add_triangle(a, b, b + 1);
            builder.add_triangle(a, b + 1, a + 1);
        }
    }
}

void
build_torus(MeshBuilder& builder)
{
    constexpr std::uint32_t RINGS = 48;
    constexpr std::uint32_t SIDES = 24;
    constexpr float TUBE = 0.35F;
    const std::uint32_t first = static_cast<std::uint32_t>(builder.vertices.size() / VERTEX_FLOATS);
    for (std::uint32_t ring = 0; ring <= RINGS; ++ring)
    {
        const float around = 2.0F * PI * static_cast<float>(ring) / RINGS;
        const Vector3 center{.x = std::cos(around), .z = std::sin(around)};
        for (std::uint32_t side = 0; side <= SIDES; ++side)
        {
            const float tube_angle = 2.0F * PI * static_cast<float>(side) / SIDES;
            const Vector3 normal = center * std::cos(tube_angle) + Vector3{.y = std::sin(tube_angle)};
            (void)builder.add_vertex(center + normal * TUBE, normal);
        }
    }
    for (std::uint32_t ring = 0; ring < RINGS; ++ring)
    {
        for (std::uint32_t side = 0; side < SIDES; ++side)
        {
            const std::uint32_t a = first + ring * (SIDES + 1) + side;
            const std::uint32_t b = a + SIDES + 1;
            builder.add_triangle(a, b, b + 1);
            builder.add_triangle(a, b + 1, a + 1);
        }
    }
}

/// The transform of a translation, a rotation and a scale.
auto
transform(Vector3 translation,
          const Quaternion& rotation,
          Vector3 scale) -> Matrix4
{
    return Matrix4::translation(translation) * Matrix4::rotation(rotation) * Matrix4::scaling(scale);
}

/// The instances at @p time (the order is the scene's: surfaces first, then the haze volume).
void
place_instances(std::vector<SceneInstance>& instances,
                float time,
                const SceneGeometry& geometry,
                const SceneOptions& options)
{
    const auto add = [&](const Matrix4& model, Vector4 color, Vector4 material, MeshKind mesh)
    {
        instances.push_back({.model = model, .previous_model = model, .color = color, .material = material, .mesh = geometry.mesh(mesh)});
    };
    const float dissolve = options.dissolve ? 0.45F + 0.3F * std::sin(time * 1.7F - 1.2F) : -1.0F;

    // The ground, checkered.
    add(transform({}, {}, {.x = 30.0F, .y = 1.0F, .z = 30.0F}), {.x = 0.55F, .y = 0.55F, .z = 0.52F}, {.x = -1.0F, .y = 1.0F}, MeshKind::PLANE);
    // A tumbling cube.
    add(transform({.x = -2.6F, .y = 1.0F, .z = 0.2F},
                  Quaternion::from_axis_angle(gfx::normalized(Vector3{.x = 1.0F, .y = 1.0F, .z = 0.3F}), time * 1.3F), {.x = 0.8F, .y = 0.8F, .z = 0.8F}),
        {.x = 0.95F, .y = 0.45F, .z = 0.12F}, {.x = dissolve, .z = 32.0F}, MeshKind::CUBE);
    // A glowing sphere: the bloom's source and the particles' emitter.
    add(transform({.x = 0.0F, .y = 1.0F, .z = -1.6F}, {}, {.x = 0.9F, .y = 0.9F, .z = 0.9F}), {.x = 1.0F, .y = 0.55F, .z = 0.2F},
        {.x = -1.0F, .z = 16.0F}, MeshKind::SPHERE);
    instances.back().color.w = 5.0F;
    // A spinning torus.
    add(transform({.x = 2.6F, .y = 1.1F, .z = 0.4F},
                  Quaternion::from_axis_angle({.y = 1.0F}, time * 0.9F) * Quaternion::from_axis_angle({.x = 1.0F}, 1.1F),
                  {.x = 0.85F, .y = 0.85F, .z = 0.85F}),
        {.x = 0.15F, .y = 0.7F, .z = 0.75F}, {.x = dissolve, .z = 64.0F}, MeshKind::TORUS);
    // A fast sphere sweeping across the front: the motion blur's subject.
    add(transform({.x = 4.0F * std::sin(time * 3.0F), .y = 0.55F, .z = 2.6F}, {}, {.x = 0.5F, .y = 0.5F, .z = 0.5F}),
        {.x = 0.9F, .y = 0.12F, .z = 0.15F}, {.x = -1.0F, .z = 48.0F}, MeshKind::SPHERE);
    // Pillars far behind: the depth of field's background.
    for (std::uint32_t pillar = 0; pillar < 7; ++pillar)
    {
        const float x = -7.5F + 2.5F * static_cast<float>(pillar);
        add(transform({.x = x, .y = 2.0F, .z = -8.0F - 0.6F * static_cast<float>(pillar % 2)}, {}, {.x = 0.35F, .y = 2.0F, .z = 0.35F}),
            {.x = 0.8F, .y = 0.78F, .z = 0.7F}, {.x = -1.0F, .z = 8.0F}, MeshKind::CUBE);
    }
    // Small spheres on a ring around the center.
    for (std::uint32_t ball = 0; ball < 10; ++ball)
    {
        const float angle = 2.0F * PI * static_cast<float>(ball) / 10.0F + time * 0.4F;
        const float hue = static_cast<float>(ball) / 10.0F;
        add(transform({.x = 5.2F * std::cos(angle), .y = 0.3F, .z = 5.2F * std::sin(angle) - 1.0F}, {}, {.x = 0.3F, .y = 0.3F, .z = 0.3F}),
            {.x = 0.5F + 0.5F * std::cos(6.28F * hue), .y = 0.5F + 0.5F * std::cos(6.28F * (hue - 0.33F)), .z = 0.5F + 0.5F * std::cos(6.28F * (hue - 0.67F))},
            {.x = -1.0F, .z = 24.0F}, MeshKind::SPHERE);
    }
}

/// The orbit camera at @p time.
auto
orbit_camera(float time,
             float aspect) -> gfx::camera::CameraDescription
{
    const float angle = 0.35F + time * 0.12F;
    const Vector3 eye{.x = 10.0F * std::sin(angle), .y = 4.2F, .z = 10.0F * std::cos(angle) - 1.0F};
    return {.projection = gfx::camera::PerspectiveProjection{.vertical_field_of_view = 0.85F, .aspect_ratio = aspect, .near_plane = 0.1F, .far_plane = 200.0F},
            .clip = {.reversed_depth = true, .y_axis = gfx::camera::NormalizedDeviceYAxis::DOWN},
            .position = eye,
            .orientation = gfx::camera::look_at_orientation(eye, {.y = 0.8F, .z = -1.0F}).value_or(Quaternion{})};
}

/// The four cameras of the multi-view: orbit, top (orthographic), side, chasing the fast sphere.
auto
view_camera(std::uint32_t view,
            float time,
            float aspect,
            Vector3 fast_sphere) -> gfx::camera::CameraDescription
{
    gfx::camera::CameraDescription camera = orbit_camera(time, aspect);
    switch (view)
    {
        case 1:
        {
            const Vector3 eye{.y = 25.0F, .z = -1.0F};
            camera.projection = gfx::camera::orthographic({.width = 16.0F * aspect, .height = 16.0F, .near_plane = 0.1F, .far_plane = 60.0F});
            camera.position = eye;
            camera.orientation = gfx::camera::look_at_orientation(eye, {.z = -1.0F}, {.z = -1.0F}).value_or(Quaternion{});
            break;
        }
        case 2:
        {
            const Vector3 eye{.x = 13.0F, .y = 1.5F, .z = -1.0F};
            camera.position = eye;
            camera.orientation = gfx::camera::look_at_orientation(eye, {.y = 1.0F, .z = -1.0F}).value_or(Quaternion{});
            break;
        }
        case 3:
        {
            const Vector3 eye = fast_sphere + Vector3{.x = -1.2F, .y = 1.2F, .z = 3.0F};
            camera.position = eye;
            camera.orientation = gfx::camera::look_at_orientation(eye, fast_sphere).value_or(Quaternion{});
            break;
        }
        default:
            break;
    }
    return camera;
}

void
store_float(std::span<std::byte> memory,
            std::uint64_t word,
            float value)
{
    std::memcpy(memory.data() + word * 4, &value, 4);
}

void
store_uint(std::span<std::byte> memory,
           std::uint64_t word,
           std::uint32_t value)
{
    std::memcpy(memory.data() + word * 4, &value, 4);
}

void
store_vector(std::span<std::byte> memory,
             std::uint64_t word,
             Vector4 value)
{
    store_float(memory, word, value.x);
    store_float(memory, word + 1, value.y);
    store_float(memory, word + 2, value.z);
    store_float(memory, word + 3, value.w);
}

void
store_matrix(std::span<std::byte> memory,
             std::uint64_t word,
             const Matrix4& matrix)
{
    for (std::uint32_t column = 0; column < 4; ++column)
    {
        store_vector(memory, word + column * 4, matrix.columns[column]);
    }
}

auto
point(Vector3 vector,
      float w = 0.0F) -> Vector4
{
    return {.x = vector.x, .y = vector.y, .z = vector.z, .w = w};
}

} // namespace

SceneGeometry::SceneGeometry(gfx::Device& device)
{
    MeshBuilder builder;
    const auto mesh = [&builder](auto build)
    {
        const auto first = static_cast<std::uint32_t>(builder.indices.size());
        build(builder);
        return SceneMesh{.first_index = first, .index_count = static_cast<std::uint32_t>(builder.indices.size()) - first};
    };
    m_meshes[std::to_underlying(MeshKind::PLANE)] = mesh(build_plane);
    m_meshes[std::to_underlying(MeshKind::CUBE)] = mesh(build_cube);
    m_meshes[std::to_underlying(MeshKind::SPHERE)] = mesh(build_sphere);
    m_meshes[std::to_underlying(MeshKind::TORUS)] = mesh(build_torus);

    // Host-visible storage buffers, written once (CPU-written memory is coherent).
    const auto make = [&device](std::span<const std::byte> bytes, std::string_view name)
    {
        std::unique_ptr<gfx::Buffer> buffer = device.create_buffer(
            {.size = bytes.size(), .usage = gfx::BufferUsage::STORAGE, .location = gfx::MemoryLocation::HOST_UPLOAD, .debug_name = name});
        std::ranges::copy(bytes, buffer->mapped_memory().begin());
        return buffer;
    };
    m_vertices = make(std::as_bytes(std::span{builder.vertices}), "example vertices");
    m_indices = make(std::as_bytes(std::span{builder.indices}), "example indices");
}

void
animate_scene(SceneFrame& frame_data,
              std::uint64_t frame,
              gfx::Extent extent,
              const SceneGeometry& geometry,
              const SceneOptions& options)
{
    frame_data.frame = frame;
    frame_data.time = static_cast<float>(frame) * FRAME_SECONDS;
    const float previous_time = frame == 0 ? frame_data.time : frame_data.time - FRAME_SECONDS;

    // This frame's instances; last frame's transforms from the same function at the time before.
    frame_data.instances.clear();
    place_instances(frame_data.instances, frame_data.time, geometry, options);
    const std::size_t count = frame_data.instances.size();
    place_instances(frame_data.instances, previous_time, geometry, options);
    for (std::size_t index = 0; index < count; ++index)
    {
        frame_data.instances[index].previous_model = frame_data.instances[count + index].model;
    }
    frame_data.instances.resize(count);
    frame_data.surface_count = static_cast<std::uint32_t>(count);

    // The heat haze's volume: a tall soft ellipsoid of air over the glowing sphere.
    const Matrix4 haze = transform({.y = 2.9F, .z = -1.6F}, {}, {.x = 1.1F, .y = 2.2F, .z = 1.1F});
    frame_data.instances.push_back({.model = haze, .previous_model = haze, .color = {}, .material = {.x = -1.0F}, .mesh = geometry.mesh(MeshKind::SPHERE)});
    frame_data.haze_instance = frame_data.surface_count;

    frame_data.emitter = {.y = 1.9F, .z = -1.6F};
    frame_data.emitter_radius = 0.1F;
    frame_data.sky = options.dusk ? Vector4{.x = 0.035F, .y = 0.045F, .z = 0.11F, .w = 0.6F} : Vector4{.x = 0.45F, .y = 0.6F, .z = 0.9F, .w = 0.55F};
    frame_data.light_intensity = options.dusk ? 0.35F : 3.0F;
    frame_data.fast_sphere = {.x = 4.0F * std::sin(frame_data.time * 3.0F), .y = 0.55F, .z = 2.6F};
    const Vector3 previous_fast_sphere{.x = 4.0F * std::sin(previous_time * 3.0F), .y = 0.55F, .z = 2.6F};

    // The views: one, or four in the quarters of the image.
    frame_data.view_count = options.multi_view ? MAXIMUM_VIEWS : 1;
    const gfx::Extent view_extent = options.multi_view
                                        ? gfx::Extent{.width = std::max(1U, extent.width / 2), .height = std::max(1U, extent.height / 2), .depth = 1}
                                        : extent;
    const float aspect = static_cast<float>(view_extent.width) / static_cast<float>(std::max(1U, view_extent.height));
    for (std::uint32_t view = 0; view < frame_data.view_count; ++view)
    {
        frame_data.views[view] = {.camera = view_camera(view, frame_data.time, aspect, frame_data.fast_sphere),
                                  .previous = view_camera(view, previous_time, aspect, previous_fast_sphere),
                                  .extent = view_extent};
    }
}

auto
constants_bytes(const SceneFrame& frame_data) noexcept -> std::uint64_t
{
    return (std::uint64_t{INSTANCES_WORD} + frame_data.instances.size() * INSTANCE_WORDS) * 4;
}

void
write_constants(const SceneFrame& frame_data,
                std::span<std::byte> memory)
{
    const Vector3 to_light = gfx::normalized(Vector3{.x = 0.5F, .y = 0.8F, .z = 0.35F});
    for (std::uint32_t view = 0; view < frame_data.view_count; ++view)
    {
        const SceneView& scene_view = frame_data.views[view];
        const std::uint64_t word = std::uint64_t{view} * VIEW_WORDS;
        store_matrix(memory, word, gfx::camera::view_projection_matrix(scene_view.camera));
        store_matrix(memory, word + 16, gfx::camera::view_projection_matrix(scene_view.previous));
        store_vector(memory, word + 32, point(scene_view.camera.position, frame_data.time));
        store_vector(memory, word + 36, point(to_light, frame_data.light_intensity));
        store_vector(memory, word + 40, point(gfx::rotate(scene_view.camera.orientation, {.x = 1.0F})));
        store_vector(memory, word + 44, point(gfx::rotate(scene_view.camera.orientation, {.y = 1.0F})));
        store_vector(memory, word + 48, frame_data.sky);
        store_uint(memory, word + 52, static_cast<std::uint32_t>(frame_data.frame));
        store_uint(memory, word + 53, static_cast<std::uint32_t>(frame_data.instances.size()));
        store_float(memory, word + 54, static_cast<float>(scene_view.extent.width));
        store_float(memory, word + 55, static_cast<float>(scene_view.extent.height));
        store_vector(memory, word + 56, {.x = 0.1F});
    }
    for (std::size_t index = 0; index < frame_data.instances.size(); ++index)
    {
        const SceneInstance& instance = frame_data.instances[index];
        const std::uint64_t word = INSTANCES_WORD + index * INSTANCE_WORDS;
        store_matrix(memory, word, instance.model);
        store_matrix(memory, word + 16, instance.previous_model);
        store_vector(memory, word + 32, instance.color);
        store_vector(memory, word + 36, instance.material);
        store_uint(memory, word + 40, instance.mesh.first_index);
        store_uint(memory, word + 41, instance.mesh.index_count);
        store_uint(memory, word + 42, 0);
        store_uint(memory, word + 43, 0);
    }
}

} // namespace render_graph_examples
