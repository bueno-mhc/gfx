/// @file scene.cpp
/// @brief The Scene: slots with generations, a first-fit range allocator per geometry buffer, dirty lists, and the per-frame
///        planning of geometry copies and record uploads.
module gfx.renderer;

import std;
import gfx.core.math;
import gfx.core.types;
import gfx.renderer.enums;
import gfx.renderer.errors;
import gfx.renderer.handles;

namespace gfx::renderer
{

namespace
{

/// A pool of slots: free slots reused last in, first out; new slots from the high-water mark.
class SlotPool
{
public:
    explicit SlotPool(std::uint32_t capacity)
        : m_capacity{capacity}
    {
        m_free.reserve(capacity);
    }

    [[nodiscard]] auto acquire() -> std::optional<std::uint32_t>
    {
        if (!m_free.empty())
        {
            const std::uint32_t slot = m_free.back();
            m_free.pop_back();
            return slot;
        }
        if (m_high_water < m_capacity)
        {
            return m_high_water++;
        }
        return std::nullopt;
    }

    void release(std::uint32_t slot)
    {
        m_free.push_back(slot);
    }

    [[nodiscard]] auto high_water() const noexcept -> std::uint32_t
    {
        return m_high_water;
    }

private:
    std::uint32_t m_capacity{0};
    std::uint32_t m_high_water{0};
    std::vector<std::uint32_t> m_free{};
};

/// A first-fit allocator of element ranges, free ranges sorted by offset and merged when released.
class RangeAllocator
{
public:
    explicit RangeAllocator(std::uint32_t capacity)
    {
        m_free.reserve(64);
        m_free.push_back({.offset = 0, .count = capacity});
    }

    [[nodiscard]] auto allocate(std::uint32_t count) -> std::optional<std::uint32_t>
    {
        for (std::size_t index = 0; index < m_free.size(); ++index)
        {
            Range& range = m_free[index];
            if (range.count >= count)
            {
                const std::uint32_t offset = range.offset;
                range.offset += count;
                range.count -= count;
                if (range.count == 0)
                {
                    m_free.erase(m_free.begin() + static_cast<std::ptrdiff_t>(index));
                }
                return offset;
            }
        }
        return std::nullopt;
    }

    void release(std::uint32_t offset,
                 std::uint32_t count)
    {
        const auto place = std::ranges::lower_bound(m_free, offset, {}, &Range::offset);
        const auto at = m_free.insert(place, {.offset = offset, .count = count});
        const std::size_t index = static_cast<std::size_t>(at - m_free.begin());
        // Merge with the next range, then with the previous one.
        if (index + 1 < m_free.size() && m_free[index].offset + m_free[index].count == m_free[index + 1].offset)
        {
            m_free[index].count += m_free[index + 1].count;
            m_free.erase(m_free.begin() + static_cast<std::ptrdiff_t>(index + 1));
        }
        if (index > 0 && m_free[index - 1].offset + m_free[index - 1].count == m_free[index].offset)
        {
            m_free[index - 1].count += m_free[index].count;
            m_free.erase(m_free.begin() + static_cast<std::ptrdiff_t>(index));
        }
    }

private:
    struct Range
    {
        std::uint32_t offset{0};
        std::uint32_t count{0};
    };
    std::vector<Range> m_free{};
};

/// The next generation of a slot (1 to MAXIMUM_HANDLE_GENERATION, wrapping).
[[nodiscard]] auto
next_generation(std::uint32_t generation) noexcept -> std::uint32_t
{
    return generation >= MAXIMUM_HANDLE_GENERATION ? 1U : generation + 1U;
}

[[nodiscard]] auto
finite(Vector3 value) noexcept -> bool
{
    return std::isfinite(value.x) && std::isfinite(value.y) && std::isfinite(value.z);
}

} // namespace

struct Scene::State
{
    struct MeshSlot
    {
        std::uint32_t generation{0};
        bool live{false};
        bool dirty{false};
        GpuMesh record{};
        std::vector<GpuVertex> vertices{}; // until planned whole
        std::vector<std::uint32_t> indices{};
        std::uint32_t vertices_planned{0};
        std::uint32_t indices_planned{0};
        std::uint32_t index_count{0};
        std::uint32_t references{0};
        std::string name{};
    };

    struct MaterialSlot
    {
        std::uint32_t generation{0};
        bool live{false};
        bool dirty{false};
        GpuMaterial record{};
        std::uint32_t references{0};
    };

    struct InstanceSlot
    {
        std::uint32_t generation{0};
        bool live{false};
        bool dirty{false};
        std::uint32_t mesh{0};
        std::uint32_t material{0};
        InstanceTransform current{};
        InstanceTransform last_frame{};
        InstanceFlag flags{InstanceFlag::NONE};
    };

    SceneDescription description{};
    std::vector<MeshSlot> meshes{};
    std::vector<MaterialSlot> materials{};
    std::vector<InstanceSlot> instances{};
    SlotPool mesh_slots;
    SlotPool material_slots;
    SlotPool instance_slots;
    RangeAllocator vertex_ranges;
    RangeAllocator index_ranges;
    std::vector<std::uint32_t> dirty_meshes{};
    std::vector<std::uint32_t> dirty_materials{};
    std::vector<std::uint32_t> dirty_instances{};
    std::vector<std::uint32_t> pending_meshes{}; // geometry not planned whole, in order of addition
    std::vector<std::uint32_t> carried{};        // scratch: dirty entries kept for the next frame
    std::uint32_t live_meshes{0};
    std::uint32_t live_materials{0};
    std::uint32_t live_instances{0};
    std::uint32_t used_vertices{0};
    std::uint32_t used_indices{0};

    explicit State(const SceneDescription& scene)
        : description{scene}
        , mesh_slots{scene.maximum_meshes}
        , material_slots{scene.maximum_materials}
        , instance_slots{scene.maximum_instances}
        , vertex_ranges{scene.maximum_vertices}
        , index_ranges{scene.maximum_indices}
    {
        meshes.resize(scene.maximum_meshes);
        materials.resize(scene.maximum_materials);
        instances.resize(scene.maximum_instances);
        dirty_meshes.reserve(scene.maximum_meshes);
        dirty_materials.reserve(scene.maximum_materials);
        dirty_instances.reserve(scene.maximum_instances);
        pending_meshes.reserve(scene.maximum_meshes);
        carried.reserve(std::max({scene.maximum_meshes, scene.maximum_materials, scene.maximum_instances}));
    }

    // ------------------------------------------------------------------------------------------------- handles

    template<class Tag, class Slot>
    auto resolve(std::vector<Slot>& slots,
                 Handle<Tag> handle,
                 std::string_view operation) -> std::uint32_t
    {
        if (!handle.is_valid())
        {
            throw_invalid_handle(RendererSubsystem::SCENE, operation, Tag::NAME, "the handle is null");
        }
        const std::uint32_t index = handle.index(handle_key());
        if (index >= slots.size() || !slots[index].live || slots[index].generation != handle.generation(handle_key()))
        {
            throw_invalid_handle(RendererSubsystem::SCENE, operation, Tag::NAME,
                                 std::format("{} names no live object of this scene (removed, or made by another scene)", handle));
        }
        return index;
    }

    template<class Tag, class Slot>
    [[nodiscard]] auto alive(const std::vector<Slot>& slots,
                             Handle<Tag> handle) const noexcept -> bool
    {
        if (!handle.is_valid())
        {
            return false;
        }
        const std::uint32_t index = handle.index(handle_key());
        return index < slots.size() && slots[index].live && slots[index].generation == handle.generation(handle_key());
    }

    template<class Tag>
    [[nodiscard]] static auto make(std::uint32_t index,
                                   std::uint32_t generation) noexcept -> Handle<Tag>
    {
        return Handle<Tag>::create(handle_key(), index, generation);
    }

    // ------------------------------------------------------------------------------------------------- dirtiness

    void mark_instance(std::uint32_t slot)
    {
        if (!instances[slot].dirty)
        {
            instances[slot].dirty = true;
            dirty_instances.push_back(slot);
        }
    }

    void mark_material(std::uint32_t slot)
    {
        if (!materials[slot].dirty)
        {
            materials[slot].dirty = true;
            dirty_materials.push_back(slot);
        }
    }

    void mark_mesh(std::uint32_t slot)
    {
        if (!meshes[slot].dirty)
        {
            meshes[slot].dirty = true;
            dirty_meshes.push_back(slot);
        }
    }

    // ------------------------------------------------------------------------------------------------- records

    [[nodiscard]] auto instance_record(std::uint32_t slot,
                                       const WorldPoint& origin) const -> GpuInstance
    {
        const InstanceSlot& instance = instances[slot];
        GpuInstance record{};
        if (!instance.live)
        {
            return record;
        }
        record.model = model_rows(instance.current, origin);
        record.previous_model = model_rows(instance.last_frame, origin);
        record.mesh = instance.mesh;
        record.material = instance.material;
        const bool hidden = has_any(instance.flags, InstanceFlag::HIDDEN);
        record.flags = (hidden ? 0U : GPU_INSTANCE_LIVE) | (static_cast<std::uint32_t>(instance.flags) << GPU_INSTANCE_FLAG_SHIFT);
        const Vector3 scale = instance.current.scale;
        record.maximum_scale = std::max({std::abs(scale.x), std::abs(scale.y), std::abs(scale.z)});
        return record;
    }

    /// Writes entries (slot, record words) of @p dirty into @p destination from @p word, as many as fit; the rest stay dirty.
    template<class Record, class MakeRecord, class Settled>
    auto write_table(std::span<std::uint32_t> destination,
                     std::uint32_t& word,
                     std::vector<std::uint32_t>& dirty,
                     MakeRecord&& make_record,
                     Settled&& settled) -> std::uint32_t
    {
        constexpr std::uint32_t ENTRY_WORDS = 1 + static_cast<std::uint32_t>(sizeof(Record) / 4);
        carried.clear();
        std::uint32_t count = 0;
        for (const std::uint32_t slot : dirty)
        {
            if (word + ENTRY_WORDS > destination.size())
            {
                carried.push_back(slot);
                continue;
            }
            const Record record = make_record(slot);
            destination[word] = slot;
            std::memcpy(destination.data() + word + 1, &record, sizeof(Record));
            word += ENTRY_WORDS;
            ++count;
            if (!settled(slot))
            {
                carried.push_back(slot); // uploaded again next frame
            }
        }
        dirty.assign(carried.begin(), carried.end());
        return count;
    }
};

// ===================================================================================================== Scene

Scene::Scene(const SceneDescription& description)
{
    if (description.maximum_instances == 0 || description.maximum_meshes == 0 || description.maximum_materials == 0 ||
        description.maximum_vertices == 0 || description.maximum_indices == 0)
    {
        throw_invalid_usage(RendererSubsystem::SCENE, "Scene::Scene", "a capacity of the scene description is 0",
                            "give every SceneDescription capacity a value of at least 1");
    }
    if (description.maximum_instances > MAXIMUM_HANDLE_INDEX + 1 || description.maximum_meshes > MAXIMUM_HANDLE_INDEX + 1 ||
        description.maximum_materials > MAXIMUM_HANDLE_INDEX + 1)
    {
        throw_invalid_usage(RendererSubsystem::SCENE, "Scene::Scene",
                            std::format("a capacity exceeds the {} slots a handle can name", MAXIMUM_HANDLE_INDEX + 1),
                            "lower maximum_instances, maximum_meshes or maximum_materials");
    }
    m_state = std::make_unique<State>(description);
}

Scene::~Scene() = default;
Scene::Scene(Scene&&) noexcept = default;
auto Scene::operator=(Scene&&) noexcept -> Scene& = default;

auto
Scene::add_mesh(const MeshDescription& description) -> MeshHandle
{
    constexpr std::string_view OPERATION = "Scene::add_mesh";
    State& state = *m_state;

    // Check the description whole, then reserve its slot and ranges.
    std::vector<std::string> problems{};
    if (description.vertices.empty())
    {
        problems.emplace_back("it has no vertices");
    }
    if (description.indices.empty() || description.indices.size() % 3 != 0)
    {
        problems.push_back(std::format("its {} indices are not a positive multiple of 3", description.indices.size()));
    }
    for (std::size_t index = 0; index < description.indices.size(); ++index)
    {
        if (description.indices[index] >= description.vertices.size())
        {
            problems.push_back(std::format("index {} is {}, past its {} vertices", index, description.indices[index], description.vertices.size()));
            break;
        }
    }
    for (std::size_t index = 0; index < description.vertices.size(); ++index)
    {
        if (!finite(description.vertices[index].position) || !finite(description.vertices[index].normal))
        {
            problems.push_back(std::format("vertex {} has a position or normal that is not finite", index));
            break;
        }
    }
    if (!problems.empty())
    {
        std::string text = std::format("mesh '{}' is refused:", description.debug_name);
        for (const std::string& problem : problems)
        {
            text += std::format(" {};", problem);
        }
        text.pop_back();
        throw_invalid_usage(RendererSubsystem::SCENE, OPERATION, std::move(text),
                            "give a mesh at least one triangle: three indices per triangle, each below the vertex count, finite positions and normals");
    }
    const auto vertex_count = static_cast<std::uint32_t>(description.vertices.size());
    const auto index_count = static_cast<std::uint32_t>(description.indices.size());
    const std::optional<std::uint32_t> slot = state.mesh_slots.acquire();
    if (!slot)
    {
        throw_invalid_usage(RendererSubsystem::SCENE, OPERATION, std::format("the scene holds its {} meshes already", state.description.maximum_meshes),
                            "remove meshes no longer drawn, or raise SceneDescription::maximum_meshes");
    }
    const std::optional<std::uint32_t> first_vertex = state.vertex_ranges.allocate(vertex_count);
    const std::optional<std::uint32_t> first_index = first_vertex ? state.index_ranges.allocate(index_count) : std::nullopt;
    if (!first_vertex || !first_index)
    {
        if (first_vertex)
        {
            state.vertex_ranges.release(*first_vertex, vertex_count);
        }
        state.mesh_slots.release(*slot);
        throw_invalid_usage(RendererSubsystem::SCENE, OPERATION,
                            std::format("mesh '{}' ({} vertices, {} indices) does not fit in the geometry pool ({} of {} vertices, {} of {} indices "
                                        "used, or too fragmented)",
                                        description.debug_name, vertex_count, index_count, state.used_vertices, state.description.maximum_vertices,
                                        state.used_indices, state.description.maximum_indices),
                            "remove meshes no longer drawn, or raise SceneDescription::maximum_vertices / maximum_indices");
    }

    // Bounds: the box of the positions, the sphere about its center through the farthest vertex.
    Vector3 minimum = description.vertices[0].position;
    Vector3 maximum = minimum;
    for (const MeshVertex& vertex : description.vertices)
    {
        minimum = component_minimum(minimum, vertex.position);
        maximum = component_maximum(maximum, vertex.position);
    }
    const Vector3 center = (minimum + maximum) * 0.5F;
    float radius = 0.0F;
    for (const MeshVertex& vertex : description.vertices)
    {
        radius = std::max(radius, length(vertex.position - center));
    }

    State::MeshSlot& mesh = state.meshes[*slot];
    mesh.live = true;
    mesh.generation = next_generation(mesh.generation);
    mesh.record = GpuMesh{.first_index = *first_index,
                          .index_count = 0,
                          .first_vertex = *first_vertex,
                          .vertex_count = vertex_count,
                          .center = {center.x, center.y, center.z},
                          .radius = radius,
                          .box_minimum = {minimum.x, minimum.y, minimum.z},
                          .box_maximum = {maximum.x, maximum.y, maximum.z}};
    mesh.index_count = index_count;
    mesh.vertices.resize(vertex_count);
    for (std::uint32_t index = 0; index < vertex_count; ++index)
    {
        const MeshVertex& vertex = description.vertices[index];
        mesh.vertices[index] = GpuVertex{.position = {vertex.position.x, vertex.position.y, vertex.position.z},
                                         .normal = pack_octahedral_normal(normalized(vertex.normal)),
                                         .uv = pack_half_pair(vertex.uv)};
    }
    mesh.indices.assign(description.indices.begin(), description.indices.end());
    mesh.vertices_planned = 0;
    mesh.indices_planned = 0;
    mesh.references = 0;
    mesh.name.assign(description.debug_name);
    state.pending_meshes.push_back(*slot);
    state.mark_mesh(*slot); // index count 0 until whole: written so a reused slot draws nothing meanwhile
    ++state.live_meshes;
    state.used_vertices += vertex_count;
    state.used_indices += index_count;
    return State::make<MeshTag>(*slot, mesh.generation);
}

void
Scene::remove_mesh(MeshHandle mesh)
{
    State& state = *m_state;
    const std::uint32_t slot = state.resolve(state.meshes, mesh, "Scene::remove_mesh");
    State::MeshSlot& record = state.meshes[slot];
    if (record.references != 0)
    {
        throw_invalid_usage(RendererSubsystem::SCENE, "Scene::remove_mesh",
                            std::format("mesh '{}' is drawn by {} instance(s)", record.name, record.references),
                            "remove the instances drawing it first");
    }
    state.vertex_ranges.release(record.record.first_vertex, record.record.vertex_count);
    state.index_ranges.release(record.record.first_index, record.index_count);
    state.used_vertices -= record.record.vertex_count;
    state.used_indices -= record.index_count;
    std::erase(state.pending_meshes, slot);
    std::erase(state.dirty_meshes, slot);
    record.dirty = false;
    record.live = false;
    record.vertices = {};
    record.indices = {};
    record.record = {};
    state.mesh_slots.release(slot);
    --state.live_meshes;
}

auto
Scene::mesh_bounds(MeshHandle mesh) const -> MeshBounds
{
    State& state = *m_state;
    const GpuMesh& record = state.meshes[state.resolve(state.meshes, mesh, "Scene::mesh_bounds")].record;
    return {.box_minimum = {.x = record.box_minimum[0], .y = record.box_minimum[1], .z = record.box_minimum[2]},
            .box_maximum = {.x = record.box_maximum[0], .y = record.box_maximum[1], .z = record.box_maximum[2]},
            .center = {.x = record.center[0], .y = record.center[1], .z = record.center[2]},
            .radius = record.radius};
}

auto
Scene::mesh_resident(MeshHandle mesh) const -> bool
{
    State& state = *m_state;
    return state.meshes[state.resolve(state.meshes, mesh, "Scene::mesh_resident")].record.index_count != 0;
}

namespace
{

[[nodiscard]] auto
material_record(const MaterialDescription& description,
                std::string_view operation) -> GpuMaterial
{
    const auto unit = [](float value) { return value >= 0.0F && value <= 1.0F; };
    if (!unit(description.metallic) || !unit(description.roughness) || !finite(to_vector3(description.base_color)) ||
        !std::isfinite(description.base_color.w) || !finite(description.emissive))
    {
        throw_invalid_usage(RendererSubsystem::SCENE, operation,
                            std::format("metallic {} or roughness {} is outside [0, 1], or a color is not finite", description.metallic, description.roughness),
                            "give metallic and roughness in [0, 1] and finite colors");
    }
    return GpuMaterial{.base_color = {description.base_color.x, description.base_color.y, description.base_color.z, description.base_color.w},
                       .emissive = {description.emissive.x, description.emissive.y, description.emissive.z},
                       .metallic = description.metallic,
                       .roughness = description.roughness};
}

} // namespace

auto
Scene::add_material(const MaterialDescription& description) -> MaterialHandle
{
    State& state = *m_state;
    const GpuMaterial record = material_record(description, "Scene::add_material");
    const std::optional<std::uint32_t> slot = state.material_slots.acquire();
    if (!slot)
    {
        throw_invalid_usage(RendererSubsystem::SCENE, "Scene::add_material",
                            std::format("the scene holds its {} materials already", state.description.maximum_materials),
                            "remove materials no longer used, or raise SceneDescription::maximum_materials");
    }
    State::MaterialSlot& material = state.materials[*slot];
    material.live = true;
    material.generation = next_generation(material.generation);
    material.record = record;
    material.references = 0;
    state.mark_material(*slot);
    ++state.live_materials;
    return State::make<MaterialTag>(*slot, material.generation);
}

void
Scene::update_material(MaterialHandle material,
                       const MaterialDescription& description)
{
    State& state = *m_state;
    const std::uint32_t slot = state.resolve(state.materials, material, "Scene::update_material");
    state.materials[slot].record = material_record(description, "Scene::update_material");
    state.mark_material(slot);
}

void
Scene::remove_material(MaterialHandle material)
{
    State& state = *m_state;
    const std::uint32_t slot = state.resolve(state.materials, material, "Scene::remove_material");
    if (state.materials[slot].references != 0)
    {
        throw_invalid_usage(RendererSubsystem::SCENE, "Scene::remove_material",
                            std::format("the material is used by {} instance(s)", state.materials[slot].references),
                            "remove the instances using it, or give them another material, first");
    }
    std::erase(state.dirty_materials, slot);
    state.materials[slot].dirty = false;
    state.materials[slot].live = false;
    state.material_slots.release(slot);
    --state.live_materials;
}

auto
Scene::add_instance(const InstanceDescription& description) -> InstanceHandle
{
    constexpr std::string_view OPERATION = "Scene::add_instance";
    State& state = *m_state;
    const std::uint32_t mesh = state.resolve(state.meshes, description.mesh, OPERATION);
    const std::uint32_t material = state.resolve(state.materials, description.material, OPERATION);
    const Vector3 scale = description.transform.scale;
    if (!(scale.x > 0.0F && scale.y > 0.0F && scale.z > 0.0F) || !finite(scale))
    {
        throw_invalid_usage(RendererSubsystem::SCENE, OPERATION, std::format("the scale ({}, {}, {}) is not positive", scale.x, scale.y, scale.z),
                            "give each scale factor a finite value greater than 0");
    }
    const std::optional<std::uint32_t> slot = state.instance_slots.acquire();
    if (!slot)
    {
        throw_invalid_usage(RendererSubsystem::SCENE, OPERATION,
                            std::format("the scene holds its {} instances already", state.description.maximum_instances),
                            "remove instances, or raise SceneDescription::maximum_instances");
    }
    State::InstanceSlot& instance = state.instances[*slot];
    instance.live = true;
    instance.generation = next_generation(instance.generation);
    instance.mesh = mesh;
    instance.material = material;
    instance.current = description.transform;
    instance.last_frame = description.transform;
    instance.flags = description.flags;
    ++state.meshes[mesh].references;
    ++state.materials[material].references;
    state.mark_instance(*slot);
    ++state.live_instances;
    return State::make<InstanceTag>(*slot, instance.generation);
}

void
Scene::set_transform(InstanceHandle instance,
                     const InstanceTransform& transform,
                     bool teleport)
{
    State& state = *m_state;
    const std::uint32_t slot = state.resolve(state.instances, instance, "Scene::set_transform");
    const Vector3 scale = transform.scale;
    if (!(scale.x > 0.0F && scale.y > 0.0F && scale.z > 0.0F) || !finite(scale))
    {
        throw_invalid_usage(RendererSubsystem::SCENE, "Scene::set_transform", std::format("the scale ({}, {}, {}) is not positive", scale.x, scale.y, scale.z),
                            "give each scale factor a finite value greater than 0");
    }
    state.instances[slot].current = transform;
    if (teleport)
    {
        state.instances[slot].last_frame = transform;
    }
    state.mark_instance(slot);
}

void
Scene::set_flags(InstanceHandle instance,
                 InstanceFlag flags)
{
    State& state = *m_state;
    const std::uint32_t slot = state.resolve(state.instances, instance, "Scene::set_flags");
    state.instances[slot].flags = flags;
    state.mark_instance(slot);
}

void
Scene::set_material(InstanceHandle instance,
                    MaterialHandle material)
{
    State& state = *m_state;
    const std::uint32_t slot = state.resolve(state.instances, instance, "Scene::set_material");
    const std::uint32_t material_slot = state.resolve(state.materials, material, "Scene::set_material");
    --state.materials[state.instances[slot].material].references;
    ++state.materials[material_slot].references;
    state.instances[slot].material = material_slot;
    state.mark_instance(slot);
}

void
Scene::remove_instance(InstanceHandle instance)
{
    State& state = *m_state;
    const std::uint32_t slot = state.resolve(state.instances, instance, "Scene::remove_instance");
    State::InstanceSlot& record = state.instances[slot];
    --state.meshes[record.mesh].references;
    --state.materials[record.material].references;
    record.live = false;
    state.mark_instance(slot); // uploads the dead record before the slot is reused
    state.instance_slots.release(slot);
    --state.live_instances;
}

auto
Scene::contains(InstanceHandle instance) const noexcept -> bool
{
    return m_state->alive(m_state->instances, instance);
}

auto
Scene::contains(MeshHandle mesh) const noexcept -> bool
{
    return m_state->alive(m_state->meshes, mesh);
}

auto
Scene::contains(MaterialHandle material) const noexcept -> bool
{
    return m_state->alive(m_state->materials, material);
}

auto
Scene::transform(InstanceHandle instance) const -> const InstanceTransform&
{
    State& state = *m_state;
    return state.instances[state.resolve(state.instances, instance, "Scene::transform")].current;
}

auto
Scene::slot(InstanceHandle instance) const -> std::uint32_t
{
    return m_state->resolve(m_state->instances, instance, "Scene::slot");
}

auto
Scene::slot(MeshHandle mesh) const -> std::uint32_t
{
    return m_state->resolve(m_state->meshes, mesh, "Scene::slot");
}

auto
Scene::slot(MaterialHandle material) const -> std::uint32_t
{
    return m_state->resolve(m_state->materials, material, "Scene::slot");
}

auto
Scene::description() const noexcept -> const SceneDescription&
{
    return m_state->description;
}

auto
Scene::statistics() const noexcept -> SceneStatistics
{
    const State& state = *m_state;
    return {.meshes = state.live_meshes,
            .meshes_pending = static_cast<std::uint32_t>(state.pending_meshes.size()),
            .materials = state.live_materials,
            .instances = state.live_instances,
            .instance_slots = state.instance_slots.high_water(),
            .vertices = state.used_vertices,
            .indices = state.used_indices,
            .dirty_records = static_cast<std::uint32_t>(state.dirty_meshes.size() + state.dirty_materials.size() + state.dirty_instances.size())};
}

auto
Scene::instance_slots() const noexcept -> std::uint32_t
{
    return m_state->instance_slots.high_water();
}

void
Scene::mark_instances_dirty() noexcept
{
    State& state = *m_state;
    for (std::uint32_t slot = 0; slot < state.instance_slots.high_water(); ++slot)
    {
        if (state.instances[slot].live)
        {
            state.mark_instance(slot);
        }
    }
}

void
Scene::plan_geometry(std::span<std::byte> staging,
                     std::vector<GeometryCopy>& copies)
{
    State& state = *m_state;
    std::uint64_t used = 0;
    std::size_t finished = 0;
    for (const std::uint32_t slot : state.pending_meshes)
    {
        State::MeshSlot& mesh = state.meshes[slot];
        // Vertices, then indices, each in as large a copy as the staging buffer still holds (whole elements).
        const auto plan = [&](auto& elements, std::uint32_t& planned, std::uint64_t first_element, bool indices) -> bool
        {
            using Element = std::remove_cvref_t<decltype(elements[0])>;
            const auto total = static_cast<std::uint32_t>(elements.size());
            const std::uint64_t room = (staging.size() - used) / sizeof(Element);
            const auto count = static_cast<std::uint32_t>(std::min<std::uint64_t>(total - planned, room));
            if (count != 0)
            {
                std::memcpy(staging.data() + used, elements.data() + planned, std::size_t{count} * sizeof(Element));
                copies.push_back({.indices = indices,
                                  .staging_offset = used,
                                  .destination_offset = (first_element + planned) * sizeof(Element),
                                  .size = std::uint64_t{count} * sizeof(Element)});
                used += std::uint64_t{count} * sizeof(Element);
                planned += count;
            }
            return planned == total;
        };
        const bool vertices_done = plan(mesh.vertices, mesh.vertices_planned, mesh.record.first_vertex, false);
        const bool indices_done = vertices_done && plan(mesh.indices, mesh.indices_planned, mesh.record.first_index, true);
        if (!indices_done)
        {
            break; // in order of addition: the next mesh waits
        }
        mesh.record.index_count = mesh.index_count;
        mesh.vertices = {};
        mesh.indices = {};
        state.mark_mesh(slot);
        ++finished;
    }
    state.pending_meshes.erase(state.pending_meshes.begin(), state.pending_meshes.begin() + static_cast<std::ptrdiff_t>(finished));
}

auto
Scene::write_records(std::span<std::byte> destination,
                     const WorldPoint& origin) -> RecordUploads
{
    State& state = *m_state;
    const std::span<std::uint32_t> words{reinterpret_cast<std::uint32_t*>(destination.data()), destination.size() / 4};
    RecordUploads uploads{};
    std::uint32_t word = 0;

    uploads.mesh_word = word;
    uploads.mesh_count = state.write_table<GpuMesh>(
        words, word, state.dirty_meshes, [&state](std::uint32_t slot) { return state.meshes[slot].record; },
        [&state](std::uint32_t slot)
        {
            state.meshes[slot].dirty = false;
            return true;
        });
    uploads.material_word = word;
    uploads.material_count = state.write_table<GpuMaterial>(
        words, word, state.dirty_materials, [&state](std::uint32_t slot) { return state.materials[slot].record; },
        [&state](std::uint32_t slot)
        {
            state.materials[slot].dirty = false;
            return true;
        });
    uploads.instance_word = word;
    uploads.instance_count = state.write_table<GpuInstance>(
        words, word, state.dirty_instances, [&state, &origin](std::uint32_t slot) { return state.instance_record(slot, origin); },
        [&state](std::uint32_t slot)
        {
            // An instance that moved is uploaded again next frame, with this frame's place as its last.
            State::InstanceSlot& instance = state.instances[slot];
            if (instance.live && !(instance.last_frame == instance.current))
            {
                instance.last_frame = instance.current;
                return false;
            }
            instance.dirty = false;
            return true;
        });
    // Entries not written because the destination was full stay dirty (their flags too).
    uploads.bytes = std::uint64_t{word} * 4;
    return uploads;
}

auto
Scene::instance_record(InstanceHandle instance,
                       const WorldPoint& origin) const -> GpuInstance
{
    State& state = *m_state;
    return state.instance_record(state.resolve(state.instances, instance, "Scene::instance_record"), origin);
}

auto
Scene::mesh_record(MeshHandle mesh) const -> GpuMesh
{
    State& state = *m_state;
    return state.meshes[state.resolve(state.meshes, mesh, "Scene::mesh_record")].record;
}

} // namespace gfx::renderer
