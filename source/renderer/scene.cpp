/// @file scene.cpp
/// @brief The Scene: slots with generations, a first-fit range allocator per geometry buffer, dirty lists, and the per-frame
///        planning of geometry copies and record uploads.
module gfx.renderer;

import std;
import gfx.core.math;
import gfx.core.types;
import gfx.interface;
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

[[nodiscard]] auto
finite(Vector4 value) noexcept -> bool
{
    return finite(to_vector3(value)) && std::isfinite(value.w);
}

/// Tangents of @p vertices from their positions and texture coordinates (Lengyel's per-triangle tangents, accumulated at each
/// corner weighted by its angle, made perpendicular to the normal): the tangent along +u, the bitangent sign so that
/// w × cross(normal, tangent) points toward decreasing v (the image's top: glTF's normal maps, green up). Not MikkTSpace bit for
/// bit (render-design.md §E R5). Triangles without texture area add nothing; vertices left without a tangent get one perpendicular
/// to their normal.
[[nodiscard]] auto
generate_tangents(std::span<const MeshVertex> vertices,
                  std::span<const std::uint32_t> indices) -> std::vector<Vector4>
{
    std::vector<Vector3> tangents(vertices.size());
    std::vector<Vector3> bitangents(vertices.size());
    for (std::size_t triangle = 0; triangle + 2 < indices.size(); triangle += 3)
    {
        const std::array corners{indices[triangle], indices[triangle + 1], indices[triangle + 2]};
        const Vector3 p0 = vertices[corners[0]].position;
        const Vector3 e1 = vertices[corners[1]].position - p0;
        const Vector3 e2 = vertices[corners[2]].position - p0;
        const Vector2 uv0 = vertices[corners[0]].uv;
        const float du1 = vertices[corners[1]].uv.x - uv0.x;
        const float dv1 = vertices[corners[1]].uv.y - uv0.y;
        const float du2 = vertices[corners[2]].uv.x - uv0.x;
        const float dv2 = vertices[corners[2]].uv.y - uv0.y;
        const float area = du1 * dv2 - du2 * dv1;
        if (std::abs(area) < 1e-20F)
        {
            continue;
        }
        const Vector3 tangent = (e1 * dv2 - e2 * dv1) / area;
        const Vector3 bitangent = (e2 * du1 - e1 * du2) / area;
        for (std::size_t corner = 0; corner < 3; ++corner)
        {
            const Vector3 at = vertices[corners[corner]].position;
            const Vector3 a = vertices[corners[(corner + 1) % 3]].position - at;
            const Vector3 b = vertices[corners[(corner + 2) % 3]].position - at;
            const float lengths = length(a) * length(b);
            const float angle = lengths > 0.0F ? std::acos(std::clamp(dot(a, b) / lengths, -1.0F, 1.0F)) : 0.0F;
            tangents[corners[corner]] = tangents[corners[corner]] + tangent * angle;
            bitangents[corners[corner]] = bitangents[corners[corner]] + bitangent * angle;
        }
    }
    std::vector<Vector4> result(vertices.size());
    for (std::size_t index = 0; index < vertices.size(); ++index)
    {
        const Vector3 normal = normalized(vertices[index].normal);
        Vector3 tangent = tangents[index] - normal * dot(normal, tangents[index]);
        tangent = length(tangent) > 1e-12F ? normalized(tangent) : normalized(gfx::any_perpendicular(normal));
        // Lengyel's bitangent points toward increasing v; glTF's normal maps want it toward the image's top (decreasing v).
        const float sign = dot(cross(normal, tangent), bitangents[index]) > 0.0F ? -1.0F : 1.0F;
        result[index] = Vector4{.x = tangent.x, .y = tangent.y, .z = tangent.z, .w = sign};
    }
    return result;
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
        std::vector<std::uint32_t> trace{};    // its hierarchy's nodes then order (SceneDescription::trace_hierarchies), until planned whole
        std::uint32_t trace_planned{0};
        std::uint32_t first_trace_word{0};
        std::uint32_t trace_words{0};
        std::uint32_t trace_nodes{0};
        std::uint32_t references{0};
        MeshHandle proxy{};             // a virtualized mesh's ray-tracing proxy
        std::uint32_t proxy_of{0};      // virtualized meshes this one is the proxy of
        std::string name{};
    };

    // A slot read at the world's x and z: its transform in double precision (u = a x + b z + c, v = d x + e z + f in absolute meters),
    // made relative to the frame's origin when the record is written.
    struct WorldMapping
    {
        std::array<double, 6> transform{};
        bool repeating{false};
    };

    struct MaterialSlot
    {
        std::uint32_t generation{0};
        bool live{false};
        bool dirty{false};
        bool changed{false}; // its content changed (not only the origin its world-mapped slots are relative to)
        bool blend{false};   // alpha mode BLEND: transparent (render-design.md R12a)
        bool extended{false}; // shaded by the EXTENDED model (render-design.md R12b)
        bool transmissive{false}; // lets light through (render-design.md R12b2; `blend` too: drawn by the transparency layers)
        GpuMaterial record{};
        std::uint32_t references{0};
        std::uint32_t world_mapped{0};
        std::array<WorldMapping, MATERIAL_TEXTURE_SLOTS> world{};
    };

    // A material's record for a frame whose origin is @p origin: world-mapped slots' offsets made relative to it in double.
    [[nodiscard]] auto material_record(std::uint32_t slot,
                                       const WorldPoint& origin) const noexcept -> GpuMaterial
    {
        const MaterialSlot& material = materials[slot];
        GpuMaterial record = material.record;
        for (std::uint32_t texture = 0; texture < MATERIAL_TEXTURE_SLOTS; ++texture)
        {
            if ((material.world_mapped & (1U << texture)) == 0)
            {
                continue;
            }
            const std::array<double, 6>& m = material.world[texture].transform;
            double u = m[0] * origin.x + m[1] * origin.z + m[2];
            double v = m[3] * origin.x + m[4] * origin.z + m[5];
            if (material.world[texture].repeating)
            {
                u -= std::floor(u);
                v -= std::floor(v);
            }
            record.textures[texture].transform_u[2] = static_cast<float>(u);
            record.textures[texture].transform_v[2] = static_cast<float>(v);
        }
        return record;
    }

    void set_world_mappings(MaterialSlot& material,
                            const MaterialDescription& material_description) noexcept
    {
        material.world_mapped = 0;
        for (std::uint32_t texture = 0; texture < MATERIAL_TEXTURE_SLOTS; ++texture)
        {
            const MaterialTexture& described = material_description.textures[texture];
            if (described.coordinates != TextureCoordinates::WORLD_XZ)
            {
                continue;
            }
            const TextureTransform& transform = described.transform;
            const double cosine = std::cos(double{transform.rotation});
            const double sine = std::sin(double{transform.rotation});
            material.world_mapped |= 1U << texture;
            material.world[texture] = {.transform = {cosine * transform.scale.x, sine * transform.scale.y, double{transform.offset.x},
                                                     -sine * transform.scale.x, cosine * transform.scale.y, double{transform.offset.y}},
                                       .repeating = described.virtual_texture.repeating};
        }
    }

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
        // What the last upload reported to the shadow maps (caster_changes): whether it cast shadows, and how.
        bool reported_casting{false};
        std::uint32_t reported_mesh{0};
        std::uint32_t reported_material{0};
        InstanceTransform reported{};
    };

    struct LightSlot
    {
        std::uint32_t generation{0};
        bool live{false};
        bool dirty{false};
        LightDescription description{};
        std::uint32_t profile{NO_IES_PROFILE};
    };

    struct ProbeSlot
    {
        std::uint32_t generation{0};
        bool live{false};
        bool captured{false};
        bool queued{false};
        ReflectionProbeDescription description{};
    };

    struct VolumeSlot
    {
        std::uint32_t generation{0};
        bool live{false};
        bool fresh{false}; // its probes start again in the next update
        std::uint32_t first_probe{0};
        std::uint32_t probes{0};
        ProbeVolumeDescription description{};
    };

    struct ProfileSlot
    {
        std::uint32_t generation{0};
        bool live{false};
        bool uploaded{false};
        std::vector<float> table{};
        std::uint32_t references{0};
    };

    struct GradingSlot
    {
        std::uint32_t generation{0};
        bool live{false};
        std::vector<float> entries{}; // kept until uploaded whole
        std::uint64_t uploaded_bytes{0};
    };

    SceneDescription description{};
    std::vector<MeshSlot> meshes{};
    std::vector<MaterialSlot> materials{};
    std::vector<InstanceSlot> instances{};
    std::vector<LightSlot> lights{};
    std::vector<ProfileSlot> profiles{};
    std::vector<GradingSlot> gradings{};
    std::vector<ProbeSlot> probes{};
    std::vector<VolumeSlot> volumes{};
    SkyDescription sky{};
    SlotPool mesh_slots;
    SlotPool material_slots;
    SlotPool instance_slots;
    SlotPool light_slots;
    SlotPool profile_slots;
    SlotPool grading_slots;
    SlotPool probe_slots;
    SlotPool volume_slots;
    RangeAllocator probe_ranges;
    RangeAllocator vertex_ranges;
    RangeAllocator index_ranges;
    RangeAllocator trace_ranges;
    // Scratch of the meshes' hierarchies' builds (reused).
    std::vector<std::array<float, 3>> trace_positions{};
    std::vector<BvhPrimitive> trace_primitives{};
    Bvh trace_build{};
    BvhScratch trace_scratch{};
    std::uint64_t trace_changes{0};
    std::uint32_t used_trace_words{0};
    std::vector<std::uint32_t> dirty_meshes{};
    std::vector<std::uint32_t> dirty_materials{};
    std::vector<std::uint32_t> dirty_instances{};
    std::vector<std::uint32_t> dirty_lights{};
    std::vector<std::uint32_t> pending_meshes{}; // geometry not planned whole, in order of addition
    std::vector<std::uint32_t> pending_profiles{}; // tables not uploaded yet
    std::vector<std::uint32_t> pending_gradings{}; // grading LUTs not uploaded whole yet, oldest first
    std::vector<std::uint32_t> probe_captures{};   // probe slots waiting for their capture, oldest first (reserved: no allocation)
    std::vector<std::uint32_t> carried{};        // scratch: dirty entries kept for the next frame
    std::vector<CasterChange> caster_changes{};  // the last upload's (reserved: RENDERER_VIRTUAL_INVALIDATIONS)
    bool casters_everything{false};
    std::uint32_t live_meshes{0};
    std::uint32_t live_virtualized_meshes{0};
    std::uint32_t live_materials{0};
    std::uint32_t extended_materials{0};
    std::uint32_t transmissive_materials{0};
    std::uint32_t live_instances{0};
    std::uint32_t live_lights{0};
    std::uint32_t live_profiles{0};
    std::uint32_t live_gradings{0};
    std::uint32_t live_probes{0};
    std::uint32_t used_vertices{0};
    std::uint32_t used_indices{0};

    explicit State(const SceneDescription& scene)
        : description{scene}
        , mesh_slots{scene.maximum_meshes}
        , material_slots{scene.maximum_materials}
        , instance_slots{scene.maximum_instances}
        , light_slots{scene.maximum_lights}
        , profile_slots{scene.maximum_ies_profiles}
        , grading_slots{scene.maximum_grading_luts}
        , probe_slots{scene.maximum_reflection_probes}
        , volume_slots{scene.maximum_probe_volumes}
        , probe_ranges{scene.maximum_probes}
        , vertex_ranges{scene.maximum_vertices}
        , index_ranges{scene.maximum_indices}
        , trace_ranges{scene.trace_hierarchies ? scene.maximum_trace_words : 0U}
    {
        meshes.resize(scene.maximum_meshes);
        materials.resize(scene.maximum_materials);
        instances.resize(scene.maximum_instances);
        lights.resize(scene.maximum_lights);
        profiles.resize(scene.maximum_ies_profiles);
        gradings.resize(scene.maximum_grading_luts);
        probes.resize(scene.maximum_reflection_probes);
        volumes.resize(scene.maximum_probe_volumes);
        dirty_meshes.reserve(scene.maximum_meshes);
        dirty_materials.reserve(scene.maximum_materials);
        dirty_instances.reserve(scene.maximum_instances);
        dirty_lights.reserve(scene.maximum_lights);
        pending_meshes.reserve(scene.maximum_meshes);
        pending_profiles.reserve(scene.maximum_ies_profiles);
        pending_gradings.reserve(scene.maximum_grading_luts);
        probe_captures.reserve(scene.maximum_reflection_probes);
        carried.reserve(std::max({scene.maximum_meshes, scene.maximum_materials, scene.maximum_instances, scene.maximum_lights}));
        caster_changes.reserve(RENDERER_VIRTUAL_INVALIDATIONS);
    }

    /// The bounding sphere of slot @p slot's mesh placed by @p transform.
    [[nodiscard]] auto caster_sphere(std::uint32_t mesh,
                                     const InstanceTransform& transform) const noexcept -> CasterChange
    {
        const GpuMesh& record = meshes[mesh].record;
        const Vector3 scale = transform.scale;
        const Vector3 center{.x = record.center[0] * scale.x, .y = record.center[1] * scale.y, .z = record.center[2] * scale.z};
        return {.center = transform.translation + gfx::rotate(transform.rotation, center),
                .radius = record.radius * std::max({std::abs(scale.x), std::abs(scale.y), std::abs(scale.z)})};
    }

    /// Reports what instance @p slot's upload changed of the shadow casters (its spheres before and after).
    void report_caster(std::uint32_t slot)
    {
        InstanceSlot& instance = instances[slot];
        const bool casting = instance.live && !has_any(instance.flags, InstanceFlag::HIDDEN | InstanceFlag::CASTS_NO_SHADOW);
        if (casting == instance.reported_casting &&
            (!casting || (instance.reported == instance.current && instance.reported_mesh == instance.mesh && instance.reported_material == instance.material)))
        {
            return;
        }
        const auto push = [this](const CasterChange& change)
        {
            if (caster_changes.size() == caster_changes.capacity())
            {
                casters_everything = true;
                return;
            }
            caster_changes.push_back(change);
        };
        if (instance.reported_casting)
        {
            push(caster_sphere(instance.reported_mesh, instance.reported));
        }
        if (casting)
        {
            push(caster_sphere(instance.mesh, instance.current));
        }
        instance.reported_casting = casting;
        instance.reported_mesh = instance.mesh;
        instance.reported_material = instance.material;
        instance.reported = instance.current;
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
        ++trace_changes; // what is traced may have changed
        if (!instances[slot].dirty)
        {
            instances[slot].dirty = true;
            dirty_instances.push_back(slot);
        }
    }

    // Refuses a transparent material on virtualized geometry (the transparency's layers draw traditional meshes only).
    void check_transparency(std::uint32_t mesh,
                            std::uint32_t material,
                            std::string_view operation) const
    {
        if (materials[material].blend && (meshes[mesh].record.flags & GPU_MESH_VIRTUALIZED) != 0)
        {
            throw_invalid_usage(RendererSubsystem::SCENE, operation,
                                std::format("mesh '{}' is virtualized geometry and the material is transparent (its alpha mode is BLEND or it "
                                            "is transmissive: transparency draws traditional meshes only, render-design.md R12a)",
                                            meshes[mesh].name),
                                "use a SOLID or MASK material on virtualized geometry, or an ordinary mesh for the transparent surface");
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

    void mark_light(std::uint32_t slot)
    {
        if (!lights[slot].dirty)
        {
            lights[slot].dirty = true;
            dirty_lights.push_back(slot);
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

    [[nodiscard]] auto light_record(std::uint32_t slot,
                                    const WorldPoint& origin) const -> GpuLight;

    /// Refuses @p light casting shadows while a light other than slot @p self (NO_LIGHT: none) does.
    void check_single_shadow(const LightDescription& light,
                             std::uint32_t self,
                             std::string_view operation) const
    {
        if (!light.shadow.enabled)
        {
            return;
        }
        for (std::uint32_t slot = 0; slot < lights.size(); ++slot)
        {
            if (slot != self && lights[slot].live && lights[slot].description.shadow.enabled)
            {
                throw_invalid_usage(RendererSubsystem::SHADOWS, operation,
                                    std::format("light slot {} casts shadows already: one directional light of a scene casts shadows at a time", slot),
                                    "turn the other light's shadows off first (update_light with LightShadow::enabled false)");
            }
        }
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
        description.maximum_vertices == 0 || description.maximum_indices == 0 || description.maximum_lights == 0 || description.maximum_ies_profiles == 0 ||
        description.maximum_reflection_probes == 0)
    {
        throw_invalid_usage(RendererSubsystem::SCENE, "Scene::Scene", "a capacity of the scene description is 0",
                            "give every SceneDescription capacity a value of at least 1");
    }
    if (description.maximum_instances > MAXIMUM_HANDLE_INDEX + 1 || description.maximum_meshes > MAXIMUM_HANDLE_INDEX + 1 ||
        description.maximum_materials > MAXIMUM_HANDLE_INDEX + 1 || description.maximum_lights > MAXIMUM_HANDLE_INDEX + 1 ||
        description.maximum_ies_profiles > MAXIMUM_HANDLE_INDEX + 1 || description.maximum_reflection_probes > MAXIMUM_HANDLE_INDEX + 1)
    {
        throw_invalid_usage(RendererSubsystem::SCENE, "Scene::Scene",
                            std::format("a capacity exceeds the {} slots a handle can name", MAXIMUM_HANDLE_INDEX + 1),
                            "lower maximum_instances, maximum_meshes, maximum_materials, maximum_lights, maximum_ies_profiles or maximum_reflection_probes");
    }
    if (description.grading_lut_size < 2 || description.grading_lut_size > MAXIMUM_GRADING_LUT_SIZE ||
        description.maximum_grading_luts > MAXIMUM_HANDLE_INDEX + 1)
    {
        throw_invalid_usage(RendererSubsystem::SCENE, "Scene::Scene",
                            std::format("grading LUTs of {}³ texels, {} of them", description.grading_lut_size, description.maximum_grading_luts),
                            std::format("give grading_lut_size 2 to {} and maximum_grading_luts at most {}", MAXIMUM_GRADING_LUT_SIZE, MAXIMUM_HANDLE_INDEX + 1));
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
    const bool generate = std::ranges::all_of(description.vertices, [](const MeshVertex& vertex)
                                              { return vertex.tangent.x == 0.0F && vertex.tangent.y == 0.0F && vertex.tangent.z == 0.0F && vertex.tangent.w == 0.0F; });
    for (std::size_t index = 0; index < description.vertices.size(); ++index)
    {
        const MeshVertex& vertex = description.vertices[index];
        if (!finite(vertex.position) || !finite(vertex.normal) || !std::isfinite(vertex.uv.x) || !std::isfinite(vertex.uv.y) || length(vertex.normal) <= 0.0F)
        {
            problems.push_back(std::format("vertex {} has a position, normal or texture coordinate that is not finite, or a zero normal", index));
            break;
        }
        if (!generate && (!finite(vertex.tangent) || length(to_vector3(vertex.tangent)) <= 0.0F || (vertex.tangent.w != 1.0F && vertex.tangent.w != -1.0F)))
        {
            problems.push_back(std::format("vertex {} has a tangent that is zero or not finite, or a bitangent sign other than ±1 (give every vertex a "
                                           "tangent, or none to have them generated)",
                                           index));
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
                            "give a mesh at least one triangle: three indices per triangle, each below the vertex count, finite positions, normals and "
                            "texture coordinates, and tangents on every vertex or on none");
    }
    const auto vertex_count = static_cast<std::uint32_t>(description.vertices.size());
    const auto index_count = static_cast<std::uint32_t>(description.indices.size());
    const std::optional<std::uint32_t> slot = state.mesh_slots.acquire();
    if (!slot)
    {
        throw_invalid_usage(RendererSubsystem::SCENE, OPERATION, std::format("the scene holds its {} meshes already", state.description.maximum_meshes),
                            "remove meshes no longer drawn, or raise SceneDescription::maximum_meshes");
    }
    // The software tracer's hierarchy of its triangles (built before its words are reserved: their count is the build's).
    std::uint32_t trace_words = 0;
    if (state.description.trace_hierarchies)
    {
        state.trace_positions.resize(description.vertices.size());
        for (std::size_t index = 0; index < description.vertices.size(); ++index)
        {
            const Vector3& position = description.vertices[index].position;
            state.trace_positions[index] = {position.x, position.y, position.z};
        }
        triangle_primitives(state.trace_positions, description.indices, state.trace_primitives);
        build_bvh(state.trace_primitives, RENDERER_BVH_LEAF_TRIANGLES, state.trace_build, state.trace_scratch);
        trace_words = static_cast<std::uint32_t>(state.trace_build.nodes.size()) * RENDERER_BVH_NODE_WORDS +
                      static_cast<std::uint32_t>(state.trace_build.order.size());
    }
    const std::optional<std::uint32_t> first_vertex = state.vertex_ranges.allocate(vertex_count);
    const std::optional<std::uint32_t> first_index = first_vertex ? state.index_ranges.allocate(index_count) : std::nullopt;
    const std::optional<std::uint32_t> first_trace_word =
        !first_index ? std::nullopt : trace_words == 0 ? std::optional<std::uint32_t>{0U} : state.trace_ranges.allocate(trace_words);
    if (first_index && !first_trace_word)
    {
        state.vertex_ranges.release(*first_vertex, vertex_count);
        state.index_ranges.release(*first_index, index_count);
        state.mesh_slots.release(*slot);
        throw_invalid_usage(RendererSubsystem::SCENE, OPERATION,
                            std::format("mesh '{}' ({} triangles: a hierarchy of {} words) does not fit in the trace pool ({} of {} words used, or too "
                                        "fragmented)",
                                        description.debug_name, index_count / 3, trace_words, state.used_trace_words, state.description.maximum_trace_words),
                            "remove meshes no longer drawn, or raise SceneDescription::maximum_trace_words");
    }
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
    const std::vector<Vector4> generated = generate ? generate_tangents(description.vertices, description.indices) : std::vector<Vector4>{};
    for (std::uint32_t index = 0; index < vertex_count; ++index)
    {
        const MeshVertex& vertex = description.vertices[index];
        const Vector4 tangent = generate ? generated[index] : vertex.tangent;
        mesh.vertices[index] = GpuVertex{.position = {vertex.position.x, vertex.position.y, vertex.position.z},
                                         .normal = pack_octahedral_normal(normalized(vertex.normal)),
                                         .tangent = pack_octahedral_tangent(normalized(to_vector3(tangent)), tangent.w),
                                         .uv = pack_half_pair(vertex.uv)};
    }
    mesh.indices.assign(description.indices.begin(), description.indices.end());
    mesh.vertices_planned = 0;
    mesh.indices_planned = 0;
    mesh.trace.resize(trace_words);
    mesh.trace_planned = 0;
    mesh.first_trace_word = *first_trace_word;
    mesh.trace_words = trace_words;
    mesh.trace_nodes = static_cast<std::uint32_t>(state.description.trace_hierarchies ? state.trace_build.nodes.size() : 0U);
    if (trace_words != 0)
    {
        const std::size_t node_words = std::size_t{mesh.trace_nodes} * RENDERER_BVH_NODE_WORDS;
        std::memcpy(mesh.trace.data(), state.trace_build.nodes.data(), node_words * 4);
        std::memcpy(mesh.trace.data() + node_words, state.trace_build.order.data(), state.trace_build.order.size() * 4);
    }
    mesh.references = 0;
    mesh.name.assign(description.debug_name);
    state.pending_meshes.push_back(*slot);
    state.mark_mesh(*slot); // index count 0 until whole: written so a reused slot draws nothing meanwhile
    ++state.live_meshes;
    state.used_vertices += vertex_count;
    state.used_indices += index_count;
    state.used_trace_words += trace_words;
    return State::make<MeshTag>(*slot, mesh.generation);
}

auto
Scene::add_virtualized_mesh(const VirtualizedMeshDescription& description) -> MeshHandle
{
    constexpr std::string_view OPERATION = "Scene::add_virtualized_mesh";
    State& state = *m_state;
    const MeshBounds& bounds = description.bounds;
    std::vector<std::string> problems{};
    if (!finite(bounds.box_minimum) || !finite(bounds.box_maximum) || !finite(bounds.center) || !std::isfinite(bounds.radius) || bounds.radius < 0.0F
        || bounds.box_minimum.x > bounds.box_maximum.x || bounds.box_minimum.y > bounds.box_maximum.y || bounds.box_minimum.z > bounds.box_maximum.z)
    {
        problems.emplace_back("its bounds are not finite, or its box is inverted, or its radius negative");
    }
    if (description.mesh >= (1U << 24U))
    {
        problems.push_back(std::format("its mesh index {} is 2^24 or more", description.mesh));
    }
    std::uint32_t proxy_slot = 0;
    if (description.proxy.is_valid())
    {
        proxy_slot = state.resolve(state.meshes, description.proxy, OPERATION);
        if ((state.meshes[proxy_slot].record.flags & GPU_MESH_VIRTUALIZED) != 0)
        {
            problems.push_back(std::format("its proxy '{}' is virtualized geometry (a proxy is an ordinary mesh)", state.meshes[proxy_slot].name));
        }
    }
    if (!problems.empty())
    {
        std::string text = std::format("virtualized mesh '{}' is refused:", description.debug_name);
        for (const std::string& problem : problems)
        {
            text += std::format(" {};", problem);
        }
        text.pop_back();
        throw_invalid_usage(RendererSubsystem::SCENE, OPERATION, std::move(text), "give the bounds of the geometry's mesh (GeometryView::mesh()'s box)");
    }
    const std::optional<std::uint32_t> slot = state.mesh_slots.acquire();
    if (!slot)
    {
        throw_invalid_usage(RendererSubsystem::SCENE, OPERATION, std::format("the scene holds its {} meshes already", state.description.maximum_meshes),
                            "remove meshes no longer drawn, or raise SceneDescription::maximum_meshes");
    }
    State::MeshSlot& mesh = state.meshes[*slot];
    mesh.live = true;
    mesh.generation = next_generation(mesh.generation);
    mesh.record = GpuMesh{.center = {bounds.center.x, bounds.center.y, bounds.center.z},
                          .radius = bounds.radius,
                          .box_minimum = {bounds.box_minimum.x, bounds.box_minimum.y, bounds.box_minimum.z},
                          .flags = GPU_MESH_VIRTUALIZED | description.mesh << 8U,
                          .box_maximum = {bounds.box_maximum.x, bounds.box_maximum.y, bounds.box_maximum.z},
                          .virtualized_geometry = description.geometry};
    mesh.index_count = 0;
    mesh.vertices = {};
    mesh.indices = {};
    mesh.vertices_planned = 0;
    mesh.indices_planned = 0;
    mesh.references = 0;
    mesh.proxy = description.proxy;
    mesh.proxy_of = 0;
    if (description.proxy.is_valid())
    {
        ++state.meshes[proxy_slot].proxy_of;
    }
    mesh.name.assign(description.debug_name);
    state.mark_mesh(*slot);
    ++state.live_meshes;
    ++state.live_virtualized_meshes;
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
    if (record.proxy_of != 0)
    {
        throw_invalid_usage(RendererSubsystem::SCENE, "Scene::remove_mesh",
                            std::format("mesh '{}' is the ray-tracing proxy of {} virtualized mesh(es)", record.name, record.proxy_of),
                            "remove the virtualized meshes it stands for first");
    }
    if ((record.record.flags & GPU_MESH_VIRTUALIZED) != 0)
    {
        --state.live_virtualized_meshes;
        if (record.proxy.is_valid())
        {
            --state.meshes[state.resolve(state.meshes, record.proxy, "Scene::remove_mesh")].proxy_of;
        }
        record.proxy = {};
    }
    else
    {
        state.vertex_ranges.release(record.record.first_vertex, record.record.vertex_count);
        state.index_ranges.release(record.record.first_index, record.index_count);
        state.used_vertices -= record.record.vertex_count;
        state.used_indices -= record.index_count;
        if (record.trace_words != 0)
        {
            state.trace_ranges.release(record.first_trace_word, record.trace_words);
            state.used_trace_words -= record.trace_words;
        }
        record.trace = {};
        record.trace_words = 0;
        record.trace_nodes = 0;
    }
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
Scene::ray_tracing_mesh(MeshHandle mesh) const -> MeshHandle
{
    State& state = *m_state;
    const State::MeshSlot& record = state.meshes[state.resolve(state.meshes, mesh, "Scene::ray_tracing_mesh")];
    return (record.record.flags & GPU_MESH_VIRTUALIZED) != 0 ? record.proxy : mesh;
}

auto
Scene::extended_materials() const noexcept -> std::uint32_t
{
    return m_state->extended_materials;
}

auto
Scene::transmissive_materials() const noexcept -> std::uint32_t
{
    return m_state->transmissive_materials;
}

auto
Scene::mesh_resident(MeshHandle mesh) const -> bool
{
    State& state = *m_state;
    const GpuMesh& record = state.meshes[state.resolve(state.meshes, mesh, "Scene::mesh_resident")].record;
    return record.index_count != 0 || (record.flags & GPU_MESH_VIRTUALIZED) != 0;
}

namespace
{

/// The slot of @p texture (an affine map from KHR_texture_transform: offset + rotation × (scale × uv)).
[[nodiscard]] auto
texture_slot(const MaterialTexture& texture) noexcept -> GpuTextureSlot
{
    GpuTextureSlot slot{};
    const bool is_virtual = texture.virtual_texture.texture != NO_VIRTUAL_TEXTURE;
    if (!texture.image.is_valid() && !is_virtual)
    {
        return slot;
    }
    const TextureTransform& transform = texture.transform;
    const float cosine = std::cos(transform.rotation);
    const float sine = std::sin(transform.rotation);
    slot.image_index = is_virtual ? RENDERER_TEXTURE_VIRTUAL | (texture.virtual_texture.udim ? RENDERER_TEXTURE_UDIM : 0U) |
                                        (texture.virtual_texture.runtime ? RENDERER_TEXTURE_RUNTIME : 0U) |
                                        texture.virtual_texture.layer << RENDERER_VIRTUAL_TEXTURE_LAYER_SHIFT | texture.virtual_texture.texture
                                  : texture.image.value();
    slot.sampler_index = texture.sampler.value();
    slot.transform_u = {cosine * transform.scale.x, sine * transform.scale.y, transform.offset.x};
    slot.transform_v = {-sine * transform.scale.x, cosine * transform.scale.y, transform.offset.y};
    return slot;
}

/// Whether a material's record lets light through (its extensions name TRANSMISSION).
[[nodiscard]] auto
is_transmissive(const GpuMaterial& record) noexcept -> bool
{
    const GpuRecordField& field = records::MATERIAL.field("extensions");
    return (((record.flags >> field.shift) & ((1U << field.bits) - 1U)) & std::to_underlying(MaterialExtension::TRANSMISSION)) != 0U;
}

/// The shading model a material's record names.
[[nodiscard]] auto
shading_model_of(const GpuMaterial& record) noexcept -> ShadingModel
{
    const GpuRecordField& field = records::MATERIAL.field("shading_model");
    return static_cast<ShadingModel>((record.flags >> field.shift) & ((1U << field.bits) - 1U));
}

[[nodiscard]] auto
make_material_record(const MaterialDescription& description,
                std::string_view operation) -> GpuMaterial
{
    // Every problem at once.
    std::vector<std::string> problems{};
    const auto unit = [](float value) { return value >= 0.0F && value <= 1.0F; };
    if (!unit(description.metallic) || !unit(description.roughness) || !unit(description.occlusion_strength) || !unit(description.specular_factor) ||
        !unit(description.alpha_cutoff))
    {
        problems.push_back(std::format("metallic {}, roughness {}, occlusion strength {}, specular factor {} and alpha cutoff {} must lie in [0, 1]",
                                       description.metallic, description.roughness, description.occlusion_strength, description.specular_factor,
                                       description.alpha_cutoff));
    }
    if (!finite(description.base_color) || !finite(description.emissive) || !finite(description.specular_color) ||
        !std::isfinite(description.emissive_strength) || !std::isfinite(description.normal_scale) || description.emissive_strength < 0.0F ||
        description.emissive.x < 0.0F || description.emissive.y < 0.0F || description.emissive.z < 0.0F)
    {
        problems.emplace_back("a color or factor is not finite, or an emission is negative");
    }
    if (!(description.ior >= 1.0F) || !std::isfinite(description.ior))
    {
        problems.push_back(std::format("the index of refraction {} is below 1", description.ior));
    }
    if (description.shading_model == ShadingModel::BACKGROUND || description.shading_model == ShadingModel::EXTENDED)
    {
        problems.push_back(std::format("{} is no material description's shading model (EXTENDED is given to STANDARD materials using extensions)",
                                       to_string(description.shading_model)));
    }
    // The extensions (render-design.md R12b).
    if (!unit(description.clearcoat.factor) || !unit(description.clearcoat.roughness) || !unit(description.sheen.roughness) ||
        !unit(description.sheen.color.x) || !unit(description.sheen.color.y) || !unit(description.sheen.color.z) || !unit(description.anisotropy.strength) ||
        !unit(description.iridescence.factor))
    {
        problems.emplace_back("the clearcoat's factor and roughness, the sheen's color and roughness, the anisotropy's strength and the "
                              "iridescence's factor must lie in [0, 1]");
    }
    // Transmission, volume, dispersion (render-design.md R12b2).
    const VolumeDescription& volume = description.volume;
    if (!unit(description.transmission) || !unit(volume.attenuation_color.x) || !unit(volume.attenuation_color.y) || !unit(volume.attenuation_color.z))
    {
        problems.emplace_back("the transmission and the volume's attenuation color must lie in [0, 1]");
    }
    if (!(volume.thickness >= 0.0F) || !std::isfinite(volume.thickness) || !(volume.attenuation_distance >= 0.0F) ||
        !std::isfinite(volume.attenuation_distance) || !(description.dispersion >= 0.0F) || !std::isfinite(description.dispersion))
    {
        problems.push_back(std::format("the volume's thickness {} and attenuation distance {} and the dispersion {} must be finite and at least 0",
                                       volume.thickness, volume.attenuation_distance, description.dispersion));
    }
    if (!std::isfinite(description.clearcoat.normal_scale) || !std::isfinite(description.anisotropy.rotation))
    {
        problems.emplace_back("the clearcoat's normal scale or the anisotropy's rotation is not finite");
    }
    if (!(description.iridescence.ior >= 1.0F) || !std::isfinite(description.iridescence.ior) || !(description.iridescence.thickness_minimum >= 0.0F) ||
        !(description.iridescence.thickness_maximum >= description.iridescence.thickness_minimum) || !std::isfinite(description.iridescence.thickness_maximum))
    {
        problems.push_back(std::format("the iridescence's index of refraction {} is below 1, or its thickness range [{}, {}] nm is not finite, "
                                       "negative or reversed",
                                       description.iridescence.ior, description.iridescence.thickness_minimum, description.iridescence.thickness_maximum));
    }
    for (std::size_t slot = 0; slot < description.extension_textures.size(); ++slot)
    {
        const MaterialTexture& texture = description.extension_textures[slot];
        const std::string_view name = to_string(static_cast<ExtensionTextureSlot>(slot));
        const VirtualTextureReference& reference = texture.virtual_texture;
        const bool is_virtual = reference.texture != NO_VIRTUAL_TEXTURE;
        const bool used = texture.image.is_valid() || is_virtual;
        if (used && !texture.sampler.is_valid())
        {
            problems.push_back(std::format("the {} extension texture has an image but no sampler", name));
        }
        if (is_virtual && texture.image.is_valid())
        {
            problems.push_back(std::format("the {} extension texture names both an image and a virtual texture", name));
        }
        if (is_virtual && (reference.texture >= RENDERER_MAXIMUM_VIRTUAL_TEXTURES || reference.layer >= RENDERER_VIRTUAL_TEXTURE_LAYERS ||
                           (reference.runtime && (reference.udim || reference.layer != 0))))
        {
            problems.push_back(std::format("the {} extension texture's virtual texture is out of range or a runtime texture with a layer or a UDIM set",
                                           name));
        }
        if (used && texture.coordinates == TextureCoordinates::WORLD_XZ)
        {
            problems.push_back(std::format("the {} extension texture is read at the world's x and z (extension textures follow the mesh's coordinates)",
                                           name));
        }
        if (!std::isfinite(texture.transform.rotation) || !std::isfinite(texture.transform.offset.x) || !std::isfinite(texture.transform.offset.y) ||
            !std::isfinite(texture.transform.scale.x) || !std::isfinite(texture.transform.scale.y))
        {
            problems.push_back(std::format("the {} extension texture's transform is not finite", name));
        }
    }
    for (std::size_t slot = 0; slot < description.textures.size(); ++slot)
    {
        const MaterialTexture& texture = description.textures[slot];
        const VirtualTextureReference& reference = texture.virtual_texture;
        const bool is_virtual = reference.texture != NO_VIRTUAL_TEXTURE;
        if ((texture.image.is_valid() || is_virtual) && !texture.sampler.is_valid())
        {
            problems.push_back(std::format("the {} texture has an image but no sampler", to_string(static_cast<TextureSlot>(slot))));
        }
        if (is_virtual && texture.image.is_valid())
        {
            problems.push_back(std::format("the {} texture names both an image and a virtual texture", to_string(static_cast<TextureSlot>(slot))));
        }
        if (is_virtual && (reference.texture >= RENDERER_MAXIMUM_VIRTUAL_TEXTURES || reference.layer >= RENDERER_VIRTUAL_TEXTURE_LAYERS))
        {
            problems.push_back(std::format("the {} texture's virtual texture {} layer {} is out of range (textures below {}, layers below {})",
                                           to_string(static_cast<TextureSlot>(slot)), reference.texture, reference.layer, RENDERER_MAXIMUM_VIRTUAL_TEXTURES,
                                           RENDERER_VIRTUAL_TEXTURE_LAYERS));
        }
        if (is_virtual && reference.runtime && (reference.udim || reference.layer != 0))
        {
            problems.push_back(std::format("the {} texture names a runtime virtual texture as a UDIM set or with a layer", to_string(static_cast<TextureSlot>(slot))));
        }
        if (slot == std::to_underlying(TextureSlot::BASE_COLOR) && description.alpha_mode == AlphaMode::MASK &&
            (texture.coordinates == TextureCoordinates::WORLD_XZ || (is_virtual && reference.runtime)))
        {
            problems.emplace_back("a MASK material's base color is read with the mesh's coordinates from images or streamed virtual textures "
                                  "only (the visibility and shadow passes test it): not at the world's x and z, not from a runtime texture");
        }
        if (!std::isfinite(texture.transform.rotation) || !std::isfinite(texture.transform.offset.x) || !std::isfinite(texture.transform.offset.y) ||
            !std::isfinite(texture.transform.scale.x) || !std::isfinite(texture.transform.scale.y))
        {
            problems.push_back(std::format("the {} texture's transform is not finite", to_string(static_cast<TextureSlot>(slot))));
        }
    }
    if (!problems.empty())
    {
        std::string text = "the material is refused:";
        for (const std::string& problem : problems)
        {
            text += std::format(" {};", problem);
        }
        text.pop_back();
        throw_invalid_usage(RendererSubsystem::SCENE, operation, std::move(text),
                            "give factors in their ranges, finite colors, an index of refraction of at least 1, a SOLID or MASK alpha mode and a "
                            "sampler with each image");
    }
    // KHR_materials_ior and _specular: F0 of the dielectric part = min(((ior − 1) / (ior + 1))² × color, 1) × factor, F90 = factor.
    const auto reflectance = static_cast<float>(shading::dielectric_reflectance(description.ior));
    GpuMaterial record{};
    record.base_color = {description.base_color.x, description.base_color.y, description.base_color.z, description.base_color.w};
    record.emissive = {description.emissive.x * description.emissive_strength, description.emissive.y * description.emissive_strength,
                       description.emissive.z * description.emissive_strength};
    record.alpha_cutoff = description.alpha_cutoff;
    record.metallic = description.metallic;
    record.roughness = description.roughness;
    record.normal_scale = description.normal_scale;
    record.occlusion_strength = description.occlusion_strength;
    record.dielectric_f0 = {std::min(reflectance * description.specular_color.x, 1.0F) * description.specular_factor,
                            std::min(reflectance * description.specular_color.y, 1.0F) * description.specular_factor,
                            std::min(reflectance * description.specular_color.z, 1.0F) * description.specular_factor};
    record.dielectric_f90 = description.specular_factor;
    record.ior = description.ior;
    record.specular_factor = description.specular_factor;
    // Flags placed where the record's description says (records::MATERIAL).
    const auto place = [](std::string_view field, std::uint32_t value)
    {
        const GpuRecordField& described = records::MATERIAL.field(field);
        return value << described.shift;
    };
    std::uint32_t world_mapped = 0;
    for (std::size_t slot = 0; slot < description.textures.size(); ++slot)
    {
        if (description.textures[slot].coordinates == TextureCoordinates::WORLD_XZ)
        {
            world_mapped |= 1U << slot;
        }
    }
    record.flags = place("shading_model", std::to_underlying(description.shading_model)) | place("alpha_mode", std::to_underlying(description.alpha_mode)) |
                   place("double_sided", description.double_sided ? 1U : 0U) | place("world_mapped", world_mapped);
    for (std::size_t slot = 0; slot < description.textures.size(); ++slot)
    {
        record.textures[slot] = texture_slot(description.textures[slot]);
    }
    // The extension block (render-design.md R12b): read by the resolve only for the extensions the flags name.
    const auto has_texture = [&description](ExtensionTextureSlot slot)
    {
        const MaterialTexture& texture = description.extension_textures[std::to_underlying(slot)];
        return texture.image.is_valid() || texture.virtual_texture.texture != NO_VIRTUAL_TEXTURE;
    };
    MaterialExtension extensions = MaterialExtension::NONE;
    if (has_texture(ExtensionTextureSlot::SPECULAR) || has_texture(ExtensionTextureSlot::SPECULAR_COLOR))
    {
        extensions |= MaterialExtension::SPECULAR;
    }
    if (description.shading_model == ShadingModel::STANDARD)
    {
        const SheenDescription& sheen = description.sheen;
        extensions |= (description.clearcoat.factor > 0.0F ? MaterialExtension::CLEARCOAT : MaterialExtension::NONE) |
                      (std::max({sheen.color.x, sheen.color.y, sheen.color.z}) > 0.0F ? MaterialExtension::SHEEN : MaterialExtension::NONE) |
                      (description.anisotropy.strength > 0.0F ? MaterialExtension::ANISOTROPY : MaterialExtension::NONE) |
                      (description.iridescence.factor > 0.0F ? MaterialExtension::IRIDESCENCE : MaterialExtension::NONE);
        if (description.transmission > 0.0F)
        {
            extensions |= MaterialExtension::TRANSMISSION | (description.volume.thickness > 0.0F ? MaterialExtension::VOLUME : MaterialExtension::NONE) |
                          (description.dispersion > 0.0F ? MaterialExtension::DISPERSION : MaterialExtension::NONE);
        }
    }
    const bool extended = (extensions & ~MaterialExtension::SPECULAR) != MaterialExtension::NONE;
    if (extensions != MaterialExtension::NONE)
    {
        GpuMaterialExtension& block = record.extension;
        block.specular_color = {description.specular_color.x, description.specular_color.y, description.specular_color.z};
        block.specular_reflectance = reflectance;
        block.clearcoat = description.clearcoat.factor;
        block.clearcoat_roughness = description.clearcoat.roughness;
        block.clearcoat_normal_scale = description.clearcoat.normal_scale;
        block.sheen_roughness = description.sheen.roughness;
        block.sheen_color = {description.sheen.color.x, description.sheen.color.y, description.sheen.color.z};
        block.anisotropy = description.anisotropy.strength;
        block.anisotropy_cosine = std::cos(description.anisotropy.rotation);
        block.anisotropy_sine = std::sin(description.anisotropy.rotation);
        block.iridescence = description.iridescence.factor;
        block.iridescence_ior = description.iridescence.ior;
        block.iridescence_thickness_minimum = description.iridescence.thickness_minimum;
        block.iridescence_thickness_maximum = description.iridescence.thickness_maximum;
        block.transmission = description.transmission;
        block.thickness = description.volume.thickness;
        block.attenuation_distance = description.volume.attenuation_distance;
        block.attenuation_color = {description.volume.attenuation_color.x, description.volume.attenuation_color.y, description.volume.attenuation_color.z};
        block.dispersion = description.dispersion;
        for (std::size_t slot = 0; slot < description.extension_textures.size(); ++slot)
        {
            block.textures[slot] = texture_slot(description.extension_textures[slot]);
        }
    }
    record.flags |= place("extensions", std::to_underlying(extensions));
    if (extended)
    {
        record.flags = (record.flags & ~(0xFFU << records::MATERIAL.field("shading_model").shift)) |
                       place("shading_model", std::to_underlying(ShadingModel::EXTENDED));
    }
    return record;
}

} // namespace

auto
Scene::add_material(const MaterialDescription& description) -> MaterialHandle
{
    State& state = *m_state;
    const GpuMaterial record = make_material_record(description, "Scene::add_material");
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
    material.changed = true;
    material.transmissive = is_transmissive(record);
    material.blend = description.alpha_mode == AlphaMode::BLEND || material.transmissive;
    material.extended = shading_model_of(record) == ShadingModel::EXTENDED;
    state.extended_materials += material.extended ? 1U : 0U;
    state.transmissive_materials += material.transmissive ? 1U : 0U;
    state.set_world_mappings(material, description);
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
    const GpuMaterial record = make_material_record(description, "Scene::update_material");
    const bool transmissive = is_transmissive(record);
    const bool blend = description.alpha_mode == AlphaMode::BLEND || transmissive;
    if (blend != state.materials[slot].blend)
    {
        // Transparent surfaces are drawn by the transparency's layers, which draw no virtualized geometry; they are not traced.
        if (blend)
        {
            for (std::uint32_t instance = 0; instance < state.instances.size(); ++instance)
            {
                if (state.instances[instance].live && state.instances[instance].material == slot &&
                    (state.meshes[state.instances[instance].mesh].record.flags & GPU_MESH_VIRTUALIZED) != 0)
                {
                    throw_invalid_usage(RendererSubsystem::SCENE, "Scene::update_material",
                                        "alpha mode BLEND for a material instances of virtualized geometry use (transparency draws traditional "
                                        "meshes only)",
                                        "give those instances another material first, or keep the material SOLID or MASK");
                }
            }
        }
        ++state.trace_changes;
    }
    const bool extended = shading_model_of(record) == ShadingModel::EXTENDED;
    state.extended_materials = state.extended_materials - (state.materials[slot].extended ? 1U : 0U) + (extended ? 1U : 0U);
    state.materials[slot].extended = extended;
    state.transmissive_materials = state.transmissive_materials - (state.materials[slot].transmissive ? 1U : 0U) + (transmissive ? 1U : 0U);
    state.materials[slot].transmissive = transmissive;
    state.materials[slot].record = record;
    state.materials[slot].blend = blend;
    state.materials[slot].changed = true;
    state.set_world_mappings(state.materials[slot], description);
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
    state.extended_materials -= state.materials[slot].extended ? 1U : 0U;
    state.materials[slot].extended = false;
    state.transmissive_materials -= state.materials[slot].transmissive ? 1U : 0U;
    state.materials[slot].transmissive = false;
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
    state.check_transparency(mesh, material, OPERATION);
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
    state.check_transparency(state.instances[slot].mesh, material_slot, "Scene::set_material");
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
Scene::add_ies_profile(const IesProfile& profile) -> IesProfileHandle
{
    State& state = *m_state;
    if (profile.vertical_angles.size() < 2 || profile.horizontal_angles.empty() ||
        profile.candela.size() != profile.vertical_angles.size() * profile.horizontal_angles.size() || !(profile.maximum_candela > 0.0))
    {
        throw_invalid_usage(RendererSubsystem::LIGHTS, "Scene::add_ies_profile",
                            "the profile has fewer than 2 vertical angles, no horizontal angle, a value count that is not their product, or no light",
                            "add profiles read by read_ies_profile()");
    }
    const std::optional<std::uint32_t> slot = state.profile_slots.acquire();
    if (!slot)
    {
        throw_invalid_usage(RendererSubsystem::LIGHTS, "Scene::add_ies_profile",
                            std::format("the scene holds its {} photometric profiles already", state.description.maximum_ies_profiles),
                            "remove profiles no longer used, or raise SceneDescription::maximum_ies_profiles");
    }
    State::ProfileSlot& record = state.profiles[*slot];
    record.live = true;
    record.generation = next_generation(record.generation);
    record.table = profile.resampled();
    record.uploaded = false;
    record.references = 0;
    state.pending_profiles.push_back(*slot);
    ++state.live_profiles;
    return State::make<IesProfileTag>(*slot, record.generation);
}

auto
Scene::add_grading_lut(std::span<const float> entries) -> GradingLutHandle
{
    State& state = *m_state;
    const std::uint32_t size = state.description.grading_lut_size;
    const std::size_t expected = std::size_t{size} * size * size * 3;
    if (entries.size() != expected || !std::ranges::all_of(entries, [](float value) { return std::isfinite(value); }))
    {
        throw_invalid_usage(RendererSubsystem::VIEWS, "Scene::add_grading_lut",
                            std::format("the LUT has {} values, {} expected ({}³ texels of three finite floats)", entries.size(), expected, size),
                            "make it as identity_grading_lut() lays out its entries, of SceneDescription::grading_lut_size");
    }
    const std::optional<std::uint32_t> slot = state.grading_slots.acquire();
    if (!slot)
    {
        throw_invalid_usage(RendererSubsystem::VIEWS, "Scene::add_grading_lut",
                            std::format("the scene holds its {} grading LUTs already", state.description.maximum_grading_luts),
                            "remove LUTs no longer used, or raise SceneDescription::maximum_grading_luts");
    }
    State::GradingSlot& record = state.gradings[*slot];
    record.live = true;
    record.generation = next_generation(record.generation);
    record.entries.assign(entries.begin(), entries.end());
    record.uploaded_bytes = 0;
    state.pending_gradings.push_back(*slot);
    ++state.live_gradings;
    return State::make<GradingLutTag>(*slot, record.generation);
}

void
Scene::remove_grading_lut(GradingLutHandle lut)
{
    State& state = *m_state;
    const std::uint32_t slot = state.resolve(state.gradings, lut, "Scene::remove_grading_lut");
    std::erase(state.pending_gradings, slot);
    state.gradings[slot].live = false;
    state.gradings[slot].entries = {};
    state.grading_slots.release(slot);
    --state.live_gradings;
}

auto
Scene::grading_lut_ready(GradingLutHandle lut) const -> bool
{
    const std::uint32_t slot = m_state->resolve(m_state->gradings, lut, "Scene::grading_lut_ready");
    return m_state->gradings[slot].entries.empty();
}

auto
Scene::contains(GradingLutHandle lut) const noexcept -> bool
{
    return m_state->alive(m_state->gradings, lut);
}

auto
Scene::slot(GradingLutHandle lut) const -> std::uint32_t
{
    return m_state->resolve(m_state->gradings, lut, "Scene::slot");
}

void
Scene::remove_ies_profile(IesProfileHandle profile)
{
    State& state = *m_state;
    const std::uint32_t slot = state.resolve(state.profiles, profile, "Scene::remove_ies_profile");
    if (state.profiles[slot].references != 0)
    {
        throw_invalid_usage(RendererSubsystem::LIGHTS, "Scene::remove_ies_profile",
                            std::format("the profile is used by {} light(s)", state.profiles[slot].references), "remove or change those lights first");
    }
    std::erase(state.pending_profiles, slot);
    state.profiles[slot].live = false;
    state.profiles[slot].table = {};
    state.profile_slots.release(slot);
    --state.live_profiles;
}

namespace
{

/// The checked copy of @p description (directions normalized, the axis made perpendicular where it must be), or an error naming
/// every problem; @p profile_live tells whether its profile handle names a live profile.
[[nodiscard]] auto
checked_light(const LightDescription& description,
              bool profile_live,
              std::string_view operation) -> LightDescription
{
    std::vector<std::string> problems{};
    LightDescription light = description;
    if (!finite(light.color) || light.color.x < 0.0F || light.color.y < 0.0F || light.color.z < 0.0F || !std::isfinite(light.intensity) ||
        light.intensity < 0.0F)
    {
        problems.emplace_back("its color and intensity must be finite and not negative");
    }
    if (!std::isfinite(light.range) || light.range < 0.0F || !std::isfinite(light.radius) || light.radius < 0.0F)
    {
        problems.emplace_back("its range and radius must be finite and not negative");
    }
    if (!finite(light.direction) || length(light.direction) <= 0.0F)
    {
        problems.emplace_back("its direction is zero or not finite");
    }
    else
    {
        light.direction = normalized(light.direction);
    }
    if (light.kind == LightKind::SPOT &&
        !(light.inner_cone_angle >= 0.0F && light.inner_cone_angle < light.outer_cone_angle && light.outer_cone_angle <= std::numbers::pi_v<float> / 2.0F))
    {
        problems.push_back(std::format("its cone angles {} and {} must satisfy 0 ≤ inner < outer ≤ π/2", light.inner_cone_angle, light.outer_cone_angle));
    }
    if (light.kind == LightKind::DIRECTIONAL && light.radius >= std::numbers::pi_v<float> / 4.0F)
    {
        problems.push_back(std::format("its angular radius {} is a quarter turn or more", light.radius));
    }
    if (light.kind == LightKind::TUBE && !(light.length >= 0.0F && std::isfinite(light.length)))
    {
        problems.emplace_back("a tube's length must be finite and not negative");
    }
    if (light.kind == LightKind::RECTANGLE && !(light.width > 0.0F && light.height > 0.0F && std::isfinite(light.width) && std::isfinite(light.height)))
    {
        problems.emplace_back("a rectangle needs a width and a height above 0");
    }
    if (light.kind == LightKind::DISK && !(light.radius > 0.0F))
    {
        problems.emplace_back("a disk needs a radius above 0");
    }
    if (light.shadow.enabled)
    {
        const LightShadow& shadow = light.shadow;
        if (light.kind != LightKind::DIRECTIONAL)
        {
            problems.emplace_back("only directional lights cast shadows");
        }
        if (shadow.cascades == 0 || shadow.cascades > RENDERER_MAXIMUM_CASCADES)
        {
            problems.push_back(std::format("its shadows' {} cascades are not 1 to {}", shadow.cascades, RENDERER_MAXIMUM_CASCADES));
        }
        if (shadow.resolution < 64 || shadow.resolution > 8192)
        {
            problems.push_back(std::format("its shadows' resolution {} is not 64 to 8192 texels", shadow.resolution));
        }
        if (!(std::isfinite(shadow.distance) && shadow.distance > 0.0F) || !(shadow.split_blend >= 0.0F && shadow.split_blend <= 1.0F))
        {
            problems.emplace_back("its shadows' distance must be finite and above 0, their split blend 0 to 1");
        }
        if (std::isfinite(shadow.depth_bias) && std::isfinite(shadow.normal_bias) &&
            4.0F * (shadow.filter_radius + shadow.depth_bias + shadow.normal_bias + 2.5F) > static_cast<float>(shadow.resolution))
        {
            problems.push_back(std::format("its shadows' filter radius and biases ({} texels with the rasterization's) leave less than half of "
                                           "the {} texels across a cascade",
                                           shadow.filter_radius + shadow.depth_bias + shadow.normal_bias + 2.5F, shadow.resolution));
        }
        if (shadow.method == ShadowMethod::VIRTUAL)
        {
            if (shadow.virtual_levels == 0 || shadow.virtual_levels > RENDERER_MAXIMUM_VIRTUAL_LEVELS)
            {
                problems.push_back(std::format("its virtual shadow map's {} levels are not 1 to {}", shadow.virtual_levels, RENDERER_MAXIMUM_VIRTUAL_LEVELS));
            }
            if (!(shadow.virtual_radius >= 0.25F && shadow.virtual_radius <= 4096.0F))
            {
                problems.emplace_back("its virtual shadow map's finest radius must be 0.25 to 4096 meters");
            }
            if (std::isfinite(shadow.depth_bias) && std::isfinite(shadow.normal_bias) &&
                shadow.filter_radius + shadow.depth_bias + shadow.normal_bias + 2.5F > static_cast<float>(RENDERER_VIRTUAL_PAGE_TEXELS) / 4.0F)
            {
                problems.push_back(std::format("its shadows' filter radius and biases ({} texels with the rasterization's) exceed a quarter of a "
                                               "virtual page ({} texels)",
                                               shadow.filter_radius + shadow.depth_bias + shadow.normal_bias + 2.5F, RENDERER_VIRTUAL_PAGE_TEXELS / 4));
            }
        }
        if (!(std::isfinite(shadow.depth_bias) && shadow.depth_bias >= 0.0F) || !(std::isfinite(shadow.normal_bias) && shadow.normal_bias >= 0.0F) ||
            !(shadow.filter_radius >= 0.0F && shadow.filter_radius <= 8.0F) || !(shadow.cascade_blend >= 0.0F && shadow.cascade_blend <= 0.5F) ||
            !(std::isfinite(shadow.contact_length) && shadow.contact_length >= 0.0F))
        {
            problems.emplace_back("its shadows' biases and contact length must be finite and not negative, the filter radius 0 to 8 texels, "
                                  "the cascade blend 0 to 0.5");
        }
    }
    if (light.ies_profile.is_valid())
    {
        if (light.kind != LightKind::POINT && light.kind != LightKind::SPOT)
        {
            problems.emplace_back("only point and spot lights take a photometric profile");
        }
        else if (!profile_live)
        {
            problems.emplace_back("its photometric profile was removed or made by another scene");
        }
    }
    // The axis: a tube's along its length; rectangles, disks and profiles need it perpendicular to the direction.
    const bool needs_axis = light.kind == LightKind::TUBE || light.kind == LightKind::RECTANGLE || light.kind == LightKind::DISK || light.ies_profile.is_valid();
    if (needs_axis && problems.empty())
    {
        Vector3 axis = light.axis;
        if (light.kind != LightKind::TUBE)
        {
            axis = axis - light.direction * dot(axis, light.direction);
        }
        if (!finite(axis) || length(axis) <= 1e-6F)
        {
            problems.emplace_back(light.kind == LightKind::TUBE ? "a tube's axis is zero" : "its axis is zero or parallel to its direction");
        }
        else
        {
            light.axis = normalized(axis);
        }
    }
    if (!problems.empty())
    {
        std::string text = std::format("the {} light is refused:", to_string(description.kind));
        for (const std::string& problem : problems)
        {
            text += std::format(" {};", problem);
        }
        text.pop_back();
        throw_invalid_usage(RendererSubsystem::LIGHTS, operation, std::move(text), "give the light values within the ranges LightDescription states");
    }
    return light;
}

/// Every problem of @p sky (@p sun_problem: why its sun is refused, if it is), or nothing.
[[nodiscard]] auto
sky_problems(const SkyDescription& sky,
             std::string_view sun_problem) -> std::vector<std::string>
{
    std::vector<std::string> problems{};
    if (!sun_problem.empty())
    {
        problems.emplace_back(sun_problem);
    }
    const AtmosphereDescription& air = sky.atmosphere;
    const auto non_negative = [](shading::Double3 value) { return std::isfinite(value.x) && std::isfinite(value.y) && std::isfinite(value.z) &&
                                                                  value.x >= 0.0 && value.y >= 0.0 && value.z >= 0.0; };
    if (!(air.bottom_radius > 0.0 && air.top_radius > air.bottom_radius && std::isfinite(air.top_radius)))
    {
        problems.push_back(std::format("the atmosphere's radii {} and {} km must satisfy 0 < bottom < top", air.bottom_radius, air.top_radius));
    }
    if (!non_negative(air.rayleigh_scattering) || !non_negative(air.mie_scattering) || !non_negative(air.mie_absorption) ||
        !non_negative(air.ozone_absorption) || !non_negative(air.ground_albedo))
    {
        problems.emplace_back("the atmosphere's coefficients and the ground's albedo must be finite and not negative");
    }
    if (!(air.rayleigh_scale_height > 0.0 && air.mie_scale_height > 0.0 && air.ozone_half_width > 0.0 && std::isfinite(air.rayleigh_scale_height) &&
          std::isfinite(air.mie_scale_height) && std::isfinite(air.ozone_half_width) && std::isfinite(air.ozone_center)))
    {
        problems.emplace_back("the atmosphere's scale heights and the ozone layer's half width must be finite and above 0");
    }
    if (!(air.mie_anisotropy > -1.0 && air.mie_anisotropy < 1.0) || !(air.multiple_scattering_factor >= 0.0 && std::isfinite(air.multiple_scattering_factor)))
    {
        problems.emplace_back("the Mie anisotropy must lie in (−1, 1) and the multiple-scattering factor be finite and not negative");
    }
    if (!finite(sky.constant_environment) || sky.constant_environment.x < 0.0F || sky.constant_environment.y < 0.0F || sky.constant_environment.z < 0.0F ||
        !(sky.environment_intensity >= 0.0F && std::isfinite(sky.environment_intensity)))
    {
        problems.emplace_back("the constant environment and the environment intensity must be finite and not negative");
    }
    return problems;
}

/// Every problem of @p probe.
[[nodiscard]] auto
probe_problems(const ReflectionProbeDescription& probe) -> std::vector<std::string>
{
    std::vector<std::string> problems{};
    const auto box = [](Vector3 minimum, Vector3 maximum)
    { return finite(minimum) && finite(maximum) && minimum.x < maximum.x && minimum.y < maximum.y && minimum.z < maximum.z; };
    if (!box(probe.influence_minimum, probe.influence_maximum))
    {
        problems.emplace_back("its influence box is empty or not finite");
    }
    if (!box(probe.parallax_minimum, probe.parallax_maximum))
    {
        problems.emplace_back("its parallax box is empty or not finite");
    }
    if (!(probe.blend_distance >= 0.0F && std::isfinite(probe.blend_distance)) || !(probe.intensity >= 0.0F && std::isfinite(probe.intensity)))
    {
        problems.emplace_back("its blend distance and intensity must be finite and not negative");
    }
    return problems;
}

auto
volume_problems(const ProbeVolumeDescription& volume) -> std::vector<std::string>
{
    std::vector<std::string> problems{};
    if (volume.counts[0] < 2 || volume.counts[1] < 2 || volume.counts[2] < 2)
    {
        problems.emplace_back(std::format("its counts ({}, {}, {}) are below 2 along an axis", volume.counts[0], volume.counts[1], volume.counts[2]));
    }
    if (!finite(volume.spacing) || !(volume.spacing.x > 0.0F && volume.spacing.y > 0.0F && volume.spacing.z > 0.0F))
    {
        problems.emplace_back("its spacing must be finite and positive along every axis");
    }
    if (!(volume.hysteresis >= 0.0F && volume.hysteresis < 1.0F))
    {
        problems.emplace_back(std::format("its hysteresis {} is outside [0, 1)", volume.hysteresis));
    }
    const auto valid = [](float value) { return value >= 0.0F && std::isfinite(value); };
    if (!valid(volume.normal_bias) || !valid(volume.view_bias) || !valid(volume.intensity) || !finite(volume.environment) ||
        volume.environment.x < 0.0F || volume.environment.y < 0.0F || volume.environment.z < 0.0F)
    {
        problems.emplace_back("its biases, intensity and environment must be finite and not negative");
    }
    return problems;
}

/// Throws the problems of a refused description.
[[noreturn]] void
refuse(RendererSubsystem subsystem,
       std::string_view operation,
       std::string_view what,
       const std::vector<std::string>& problems,
       std::string_view suggestion)
{
    std::string text = std::format("{} is refused:", what);
    for (const std::string& problem : problems)
    {
        text += std::format(" {};", problem);
    }
    text.pop_back();
    throw_invalid_usage(subsystem, operation, std::move(text), std::string{suggestion});
}

/// The range of @p light: its own, or where its peak (in candela, or the candela an area light sends straight ahead) falls to
/// RENDERER_LIGHT_CUTOFF lux.
[[nodiscard]] auto
light_range(const LightDescription& light) noexcept -> float
{
    if (light.range > 0.0F)
    {
        return light.range;
    }
    double peak = std::max({light.color.x, light.color.y, light.color.z}) * static_cast<double>(light.intensity);
    switch (light.kind)
    {
        case LightKind::TUBE:
            peak *= 2.0 * light.radius * light.length;
            break;
        case LightKind::RECTANGLE:
            peak *= static_cast<double>(light.width) * light.height;
            break;
        case LightKind::DISK:
            peak *= std::numbers::pi * light.radius * light.radius;
            break;
        default:
            break;
    }
    // From the center: the distance where the peak falls to the cutoff, plus the light's own half extent.
    const double extent = light.kind == LightKind::TUBE        ? 0.5 * light.length + light.radius
                          : light.kind == LightKind::RECTANGLE ? 0.5 * std::hypot(static_cast<double>(light.width), static_cast<double>(light.height))
                          : light.kind == LightKind::DISK      ? static_cast<double>(light.radius)
                                                               : static_cast<double>(light.radius);
    const double range = std::sqrt(peak / RENDERER_LIGHT_CUTOFF) + extent;
    return static_cast<float>(std::max(range, RENDERER_MINIMUM_LIGHT_DISTANCE));
}

} // namespace

auto
Scene::State::light_record(std::uint32_t slot,
                           const WorldPoint& origin) const -> GpuLight
{
    const LightSlot& entry = lights[slot];
    GpuLight record{};
    if (!entry.live)
    {
        // A dead slot: no light (zero intensity, a range the clusters skip).
        record.range = 0.0F;
        record.intensity = {};
        record.kind = std::to_underlying(LightKind::POINT);
        record.position = {0.0F, 0.0F, 0.0F};
        return record;
    }
    const LightDescription& light = entry.description;
    const Vector3 position = light.position.relative_to(origin);
    record.position = {position.x, position.y, position.z};
    record.range = light.kind == LightKind::DIRECTIONAL ? 0.0F : light_range(light);
    record.direction = {light.direction.x, light.direction.y, light.direction.z};
    record.kind = std::to_underlying(light.kind);
    record.intensity = {light.color.x * light.intensity, light.color.y * light.intensity, light.color.z * light.intensity};
    record.radius = light.radius;
    if (light.kind == LightKind::SPOT)
    {
        const auto [scale, offset] = shading::spot_scale_offset(light.inner_cone_angle, light.outer_cone_angle);
        record.spot_scale = static_cast<float>(scale);
        record.spot_offset = static_cast<float>(offset);
    }
    else
    {
        record.spot_scale = 0.0F;
        record.spot_offset = 1.0F;
    }
    // A profile whose table is not uploaded yet: the light shines without it meanwhile.
    record.ies_profile = entry.profile != NO_IES_PROFILE && profiles[entry.profile].uploaded ? entry.profile : NO_IES_PROFILE;
    record.axis = {light.axis.x, light.axis.y, light.axis.z};
    record.half_length = light.kind == LightKind::TUBE ? 0.5F * light.length : light.kind == LightKind::RECTANGLE ? 0.5F * light.width : 0.0F;
    record.half_height = light.kind == LightKind::RECTANGLE ? 0.5F * light.height : 0.0F;
    return record;
}

auto
Scene::add_light(const LightDescription& description) -> LightHandle
{
    constexpr std::string_view OPERATION = "Scene::add_light";
    State& state = *m_state;
    const LightDescription light = checked_light(description, state.alive(state.profiles, description.ies_profile), OPERATION);
    state.check_single_shadow(light, NO_LIGHT, OPERATION);
    const std::optional<std::uint32_t> slot = state.light_slots.acquire();
    if (!slot)
    {
        throw_invalid_usage(RendererSubsystem::LIGHTS, OPERATION, std::format("the scene holds its {} lights already", state.description.maximum_lights),
                            "remove lights no longer shining, or raise SceneDescription::maximum_lights");
    }
    State::LightSlot& record = state.lights[*slot];
    record.live = true;
    record.generation = next_generation(record.generation);
    record.description = light;
    record.profile = light.ies_profile.is_valid() ? light.ies_profile.index(handle_key()) : NO_IES_PROFILE;
    if (record.profile != NO_IES_PROFILE)
    {
        ++state.profiles[record.profile].references;
    }
    state.mark_light(*slot);
    ++state.live_lights;
    return State::make<LightTag>(*slot, record.generation);
}

void
Scene::update_light(LightHandle light,
                    const LightDescription& description)
{
    State& state = *m_state;
    const std::uint32_t slot = state.resolve(state.lights, light, "Scene::update_light");
    const LightDescription checked = checked_light(description, state.alive(state.profiles, description.ies_profile), "Scene::update_light");
    state.check_single_shadow(checked, slot, "Scene::update_light");
    State::LightSlot& record = state.lights[slot];
    if (record.profile != NO_IES_PROFILE)
    {
        --state.profiles[record.profile].references;
    }
    record.description = checked;
    record.profile = checked.ies_profile.is_valid() ? checked.ies_profile.index(handle_key()) : NO_IES_PROFILE;
    if (record.profile != NO_IES_PROFILE)
    {
        ++state.profiles[record.profile].references;
    }
    state.mark_light(slot);
}

void
Scene::remove_light(LightHandle light)
{
    State& state = *m_state;
    const std::uint32_t slot = state.resolve(state.lights, light, "Scene::remove_light");
    State::LightSlot& record = state.lights[slot];
    if (record.profile != NO_IES_PROFILE)
    {
        --state.profiles[record.profile].references;
    }
    record.live = false;
    record.profile = NO_IES_PROFILE;
    state.mark_light(slot); // uploads the dead record before the slot is reused
    state.light_slots.release(slot);
    --state.live_lights;
}

auto
Scene::light(LightHandle light) const -> const LightDescription&
{
    State& state = *m_state;
    return state.lights[state.resolve(state.lights, light, "Scene::light")].description;
}

auto
Scene::shadowed_light() const noexcept -> LightHandle
{
    const State& state = *m_state;
    for (std::uint32_t slot = 0; slot < state.lights.size(); ++slot)
    {
        const State::LightSlot& record = state.lights[slot];
        if (record.live && record.description.shadow.enabled)
        {
            return State::make<LightTag>(slot, record.generation);
        }
    }
    return {};
}

void
Scene::set_sky(const SkyDescription& sky)
{
    constexpr std::string_view OPERATION = "Scene::set_sky";
    State& state = *m_state;
    std::string_view sun_problem{};
    if (sky.sun.is_valid())
    {
        if (!state.alive(state.lights, sky.sun))
        {
            sun_problem = "its sun was removed or made by another scene";
        }
        else if (state.lights[state.resolve(state.lights, sky.sun, OPERATION)].description.kind != LightKind::DIRECTIONAL)
        {
            sun_problem = "its sun is not a directional light";
        }
    }
    const std::vector<std::string> problems = sky_problems(sky, sun_problem);
    if (!problems.empty())
    {
        refuse(RendererSubsystem::SKY, OPERATION, "the sky", problems, "give the sky values within the ranges SkyDescription states");
    }
    state.sky = sky;
}

auto
Scene::sky() const noexcept -> const SkyDescription&
{
    return m_state->sky;
}

auto
Scene::add_reflection_probe(const ReflectionProbeDescription& description) -> ReflectionProbeHandle
{
    constexpr std::string_view OPERATION = "Scene::add_reflection_probe";
    State& state = *m_state;
    const std::vector<std::string> problems = probe_problems(description);
    if (!problems.empty())
    {
        refuse(RendererSubsystem::SKY, OPERATION, "the reflection probe", problems, "give the probe values within the ranges ReflectionProbeDescription states");
    }
    const std::optional<std::uint32_t> slot = state.probe_slots.acquire();
    if (!slot)
    {
        throw_invalid_usage(RendererSubsystem::SKY, OPERATION,
                            std::format("the scene holds its {} reflection probes already", state.description.maximum_reflection_probes),
                            "remove probes no longer needed, or raise SceneDescription::maximum_reflection_probes");
    }
    State::ProbeSlot& probe = state.probes[*slot];
    probe.live = true;
    probe.generation = next_generation(probe.generation);
    probe.captured = false;
    probe.description = description;
    probe.queued = true;
    state.probe_captures.push_back(*slot);
    ++state.live_probes;
    return State::make<ReflectionProbeTag>(*slot, probe.generation);
}

void
Scene::update_reflection_probe(ReflectionProbeHandle probe,
                               const ReflectionProbeDescription& description)
{
    constexpr std::string_view OPERATION = "Scene::update_reflection_probe";
    State& state = *m_state;
    const std::uint32_t slot = state.resolve(state.probes, probe, OPERATION);
    const std::vector<std::string> problems = probe_problems(description);
    if (!problems.empty())
    {
        refuse(RendererSubsystem::SKY, OPERATION, "the reflection probe", problems, "give the probe values within the ranges ReflectionProbeDescription states");
    }
    state.probes[slot].description = description;
    recapture_reflection_probe(probe);
}

void
Scene::recapture_reflection_probe(ReflectionProbeHandle probe)
{
    State& state = *m_state;
    const std::uint32_t slot = state.resolve(state.probes, probe, "Scene::recapture_reflection_probe");
    if (!state.probes[slot].queued)
    {
        state.probes[slot].queued = true;
        state.probe_captures.push_back(slot);
    }
}

void
Scene::remove_reflection_probe(ReflectionProbeHandle probe)
{
    State& state = *m_state;
    const std::uint32_t slot = state.resolve(state.probes, probe, "Scene::remove_reflection_probe");
    State::ProbeSlot& record = state.probes[slot];
    record.live = false;
    record.captured = false;
    if (record.queued)
    {
        std::erase(state.probe_captures, slot);
        record.queued = false;
    }
    state.probe_slots.release(slot);
    --state.live_probes;
}

auto
Scene::reflection_probe(ReflectionProbeHandle probe) const -> const ReflectionProbeDescription&
{
    return m_state->probes[m_state->resolve(m_state->probes, probe, "Scene::reflection_probe")].description;
}

auto
Scene::reflection_probe_captured(ReflectionProbeHandle probe) const -> bool
{
    return m_state->probes[m_state->resolve(m_state->probes, probe, "Scene::reflection_probe_captured")].captured;
}

auto
Scene::contains(ReflectionProbeHandle probe) const noexcept -> bool
{
    return m_state->alive(m_state->probes, probe);
}

auto
Scene::slot(ReflectionProbeHandle probe) const -> std::uint32_t
{
    return m_state->resolve(m_state->probes, probe, "Scene::slot");
}

auto
Scene::add_probe_volume(const ProbeVolumeDescription& description) -> ProbeVolumeHandle
{
    constexpr std::string_view OPERATION = "Scene::add_probe_volume";
    State& state = *m_state;
    const std::vector<std::string> problems = volume_problems(description);
    if (!problems.empty())
    {
        refuse(RendererSubsystem::SKY, OPERATION, "the probe volume", problems, "give the volume values within the ranges ProbeVolumeDescription states");
    }
    const std::uint64_t probes = std::uint64_t{description.counts[0]} * description.counts[1] * description.counts[2];
    const std::optional<std::uint32_t> first = probes <= state.description.maximum_probes
                                                   ? state.probe_ranges.allocate(static_cast<std::uint32_t>(probes))
                                                   : std::nullopt;
    if (!first)
    {
        throw_invalid_usage(RendererSubsystem::SKY, OPERATION, std::format("the volume's {} probes do not fit the {} probes left", probes, state.description.maximum_probes),
                            "remove volumes no longer needed, use fewer probes, or raise SceneDescription::maximum_probes");
    }
    const std::optional<std::uint32_t> slot = state.volume_slots.acquire();
    if (!slot)
    {
        state.probe_ranges.release(*first, static_cast<std::uint32_t>(probes));
        throw_invalid_usage(RendererSubsystem::SKY, OPERATION, std::format("the scene holds its {} probe volumes already", state.description.maximum_probe_volumes),
                            "remove volumes no longer needed, or raise SceneDescription::maximum_probe_volumes");
    }
    State::VolumeSlot& volume = state.volumes[*slot];
    volume.live = true;
    volume.generation = next_generation(volume.generation);
    volume.fresh = true;
    volume.first_probe = *first;
    volume.probes = static_cast<std::uint32_t>(probes);
    volume.description = description;
    return State::make<ProbeVolumeTag>(*slot, volume.generation);
}

void
Scene::update_probe_volume(ProbeVolumeHandle volume,
                           const ProbeVolumeDescription& description)
{
    constexpr std::string_view OPERATION = "Scene::update_probe_volume";
    State& state = *m_state;
    const std::uint32_t slot = state.resolve(state.volumes, volume, OPERATION);
    const std::vector<std::string> problems = volume_problems(description);
    if (!problems.empty())
    {
        refuse(RendererSubsystem::SKY, OPERATION, "the probe volume", problems, "give the volume values within the ranges ProbeVolumeDescription states");
    }
    State::VolumeSlot& record = state.volumes[slot];
    const std::uint64_t probes = std::uint64_t{description.counts[0]} * description.counts[1] * description.counts[2];
    if (probes != record.probes)
    {
        state.probe_ranges.release(record.first_probe, record.probes);
        const std::optional<std::uint32_t> first = probes <= state.description.maximum_probes
                                                       ? state.probe_ranges.allocate(static_cast<std::uint32_t>(probes))
                                                       : std::nullopt;
        if (!first)
        {
            const std::optional<std::uint32_t> back = state.probe_ranges.allocate(record.probes);
            record.first_probe = back.value_or(record.first_probe);
            throw_invalid_usage(RendererSubsystem::SKY, OPERATION, std::format("the volume's {} probes do not fit the probes left", probes),
                                "use fewer probes, or raise SceneDescription::maximum_probes");
        }
        record.first_probe = *first;
        record.probes = static_cast<std::uint32_t>(probes);
    }
    record.description = description;
    record.fresh = true;
}

void
Scene::remove_probe_volume(ProbeVolumeHandle volume)
{
    State& state = *m_state;
    const std::uint32_t slot = state.resolve(state.volumes, volume, "Scene::remove_probe_volume");
    State::VolumeSlot& record = state.volumes[slot];
    record.live = false;
    state.probe_ranges.release(record.first_probe, record.probes);
    state.volume_slots.release(slot);
}

auto
Scene::probe_volume(ProbeVolumeHandle volume) const -> const ProbeVolumeDescription&
{
    return m_state->volumes[m_state->resolve(m_state->volumes, volume, "Scene::probe_volume")].description;
}

auto
Scene::contains(ProbeVolumeHandle volume) const noexcept -> bool
{
    return m_state->alive(m_state->volumes, volume);
}

auto
Scene::slot(ProbeVolumeHandle volume) const -> std::uint32_t
{
    return m_state->resolve(m_state->volumes, volume, "Scene::slot");
}

auto
Scene::first_probe(ProbeVolumeHandle volume) const -> std::uint32_t
{
    return m_state->volumes[m_state->resolve(m_state->volumes, volume, "Scene::first_probe")].first_probe;
}

auto
Scene::probe_volume_slots() const noexcept -> std::uint32_t
{
    return m_state->volume_slots.high_water();
}

auto
Scene::probe_count() const noexcept -> std::uint32_t
{
    std::uint32_t count = 0;
    for (const State::VolumeSlot& volume : m_state->volumes)
    {
        count = volume.live ? std::max(count, volume.first_probe + volume.probes) : count;
    }
    return count;
}

auto
Scene::probe_volume_record(std::uint32_t volume_slot,
                           const WorldPoint& origin,
                           std::uint32_t rays,
                           const std::array<float, 4>& rotation) const -> GpuProbeVolume
{
    const State& state = *m_state;
    GpuProbeVolume record{};
    if (volume_slot >= state.volumes.size() || !state.volumes[volume_slot].live)
    {
        return record;
    }
    const State::VolumeSlot& volume = state.volumes[volume_slot];
    const ProbeVolumeDescription& description = volume.description;
    const Vector3 corner = description.origin.relative_to(origin);
    record.origin = {corner.x, corner.y, corner.z};
    record.first_probe = volume.first_probe;
    record.spacing = {description.spacing.x, description.spacing.y, description.spacing.z};
    record.rays = rays;
    record.count_x = description.counts[0];
    record.count_y = description.counts[1];
    record.count_z = description.counts[2];
    record.flags = GPU_PROBE_VOLUME_LIVE | (volume.fresh ? GPU_PROBE_VOLUME_FRESH : 0U);
    record.hysteresis = volume.fresh ? 0.0F : description.hysteresis;
    record.normal_bias = description.normal_bias;
    record.view_bias = description.view_bias;
    record.intensity = description.intensity;
    record.environment = {description.environment.x, description.environment.y, description.environment.z};
    record.maximum_distance = 1.5F * std::sqrt(description.spacing.x * description.spacing.x + description.spacing.y * description.spacing.y +
                                               description.spacing.z * description.spacing.z);
    record.rotation = rotation;
    return record;
}

void
Scene::mark_probe_volumes_updated() noexcept
{
    for (State::VolumeSlot& volume : m_state->volumes)
    {
        volume.fresh = false;
    }
}

auto
Scene::reflection_probe_slots() const noexcept -> std::uint32_t
{
    return m_state->probe_slots.high_water();
}

auto
Scene::atmosphere_record() const -> GpuAtmosphere
{
    const State& state = *m_state;
    const SkyDescription& sky = state.sky;
    const AtmosphereDescription& air = sky.atmosphere;
    const auto vector = [](shading::Double3 value) -> std::array<float, 3>
    { return {static_cast<float>(value.x), static_cast<float>(value.y), static_cast<float>(value.z)}; };
    GpuAtmosphere record{};
    record.bottom_radius = static_cast<float>(air.bottom_radius);
    record.top_radius = static_cast<float>(air.top_radius);
    record.rayleigh_scale_height = static_cast<float>(air.rayleigh_scale_height);
    record.mie_scale_height = static_cast<float>(air.mie_scale_height);
    record.rayleigh_scattering = vector(air.rayleigh_scattering);
    record.mie_anisotropy = static_cast<float>(air.mie_anisotropy);
    record.mie_scattering = vector(air.mie_scattering);
    record.ozone_center = static_cast<float>(air.ozone_center);
    record.mie_absorption = vector(air.mie_absorption);
    record.ozone_half_width = static_cast<float>(air.ozone_half_width);
    record.ozone_absorption = vector(air.ozone_absorption);
    record.multiple_scattering_factor = static_cast<float>(air.multiple_scattering_factor);
    record.ground_albedo = vector(air.ground_albedo);
    record.constant_environment = {sky.constant_environment.x, sky.constant_environment.y, sky.constant_environment.z};
    record.environment_intensity = sky.environment_intensity;
    record.flags = (sky.physical ? GPU_SKY_ATMOSPHERE : 0U) | (sky.physical && sky.aerial_perspective ? GPU_SKY_AERIAL_PERSPECTIVE : 0U) |
                   (sky.physical && sky.sun_disk ? GPU_SKY_SUN_DISK : 0U);
    if (sky.sun.is_valid() && state.alive(state.lights, sky.sun))
    {
        const LightDescription& sun = state.lights[sky.sun.index(handle_key())].description;
        if (sun.kind == LightKind::DIRECTIONAL)
        {
            record.sun_light = sky.sun.index(handle_key());
            record.sun_direction = {-sun.direction.x, -sun.direction.y, -sun.direction.z};
            record.sun_angular_radius = sun.radius;
            record.sun_illuminance = {sun.color.x * sun.intensity, sun.color.y * sun.intensity, sun.color.z * sun.intensity};
        }
    }
    return record;
}

auto
Scene::reflection_probe_record(std::uint32_t probe_slot,
                               const WorldPoint& origin) const -> GpuReflectionProbe
{
    const State& state = *m_state;
    GpuReflectionProbe record{};
    if (probe_slot >= state.probes.size() || !state.probes[probe_slot].live)
    {
        return record;
    }
    const State::ProbeSlot& probe = state.probes[probe_slot];
    const ReflectionProbeDescription& description = probe.description;
    const Vector3 position = description.position.relative_to(origin);
    const auto at = [&position](Vector3 offset) -> std::array<float, 3>
    { return {position.x + offset.x, position.y + offset.y, position.z + offset.z}; };
    record.position = {position.x, position.y, position.z};
    record.layer = probe_slot;
    record.influence_minimum = at(description.influence_minimum);
    record.influence_maximum = at(description.influence_maximum);
    record.parallax_minimum = at(description.parallax_minimum);
    record.parallax_maximum = at(description.parallax_maximum);
    record.blend_distance = description.blend_distance;
    record.intensity = description.intensity;
    record.flags = GPU_PROBE_LIVE | (probe.captured ? GPU_PROBE_CAPTURED : 0U);
    return record;
}

auto
Scene::next_reflection_probe_capture() const noexcept -> std::optional<std::uint32_t>
{
    if (m_state->probe_captures.empty())
    {
        return std::nullopt;
    }
    return m_state->probe_captures.front();
}

auto
Scene::reflection_probe_position(std::uint32_t probe_slot) const -> const WorldPoint&
{
    return m_state->probes.at(probe_slot).description.position;
}

void
Scene::mark_reflection_probe_captured(std::uint32_t probe_slot) noexcept
{
    State& state = *m_state;
    if (probe_slot >= state.probes.size())
    {
        return;
    }
    State::ProbeSlot& probe = state.probes[probe_slot];
    if (probe.queued)
    {
        std::erase(state.probe_captures, probe_slot);
        probe.queued = false;
    }
    probe.captured = probe.live;
}

auto
Scene::contains(LightHandle light) const noexcept -> bool
{
    return m_state->alive(m_state->lights, light);
}

auto
Scene::slot(LightHandle light) const -> std::uint32_t
{
    return m_state->resolve(m_state->lights, light, "Scene::slot");
}

auto
Scene::slot(IesProfileHandle profile) const -> std::uint32_t
{
    return m_state->resolve(m_state->profiles, profile, "Scene::slot");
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
            .virtualized_meshes = state.live_virtualized_meshes,
            .meshes_pending = static_cast<std::uint32_t>(state.pending_meshes.size()),
            .materials = state.live_materials,
            .instances = state.live_instances,
            .instance_slots = state.instance_slots.high_water(),
            .lights = state.live_lights,
            .light_slots = state.light_slots.high_water(),
            .ies_profiles = state.live_profiles,
            .reflection_probes = state.live_probes,
            .reflection_probes_captured = static_cast<std::uint32_t>(std::ranges::count_if(state.probes, [](const State::ProbeSlot& probe)
                                                                                            { return probe.live && probe.captured; })),
            .probe_volumes = static_cast<std::uint32_t>(std::ranges::count_if(state.volumes, [](const State::VolumeSlot& volume) { return volume.live; })),
            .probes = static_cast<std::uint32_t>(std::ranges::fold_left(state.volumes, std::size_t{0}, [](std::size_t sum, const State::VolumeSlot& volume)
                                                                        { return sum + (volume.live ? volume.probes : 0U); })),
            .vertices = state.used_vertices,
            .indices = state.used_indices,
            .dirty_records = static_cast<std::uint32_t>(state.dirty_meshes.size() + state.dirty_materials.size() + state.dirty_instances.size() +
                                                        state.dirty_lights.size()),
            .trace_words = state.used_trace_words,
            .grading_luts = state.live_gradings};
}

auto
Scene::instance_slots() const noexcept -> std::uint32_t
{
    return m_state->instance_slots.high_water();
}

auto
Scene::light_slots() const noexcept -> std::uint32_t
{
    return m_state->light_slots.high_water();
}

void
Scene::mark_placed_dirty() noexcept
{
    State& state = *m_state;
    for (std::uint32_t slot = 0; slot < state.instance_slots.high_water(); ++slot)
    {
        if (state.instances[slot].live)
        {
            state.mark_instance(slot);
        }
    }
    for (std::uint32_t slot = 0; slot < state.light_slots.high_water(); ++slot)
    {
        if (state.lights[slot].live)
        {
            state.mark_light(slot);
        }
    }
    // Materials read at the world's x and z hold offsets relative to the origin.
    for (std::uint32_t slot = 0; slot < state.material_slots.high_water(); ++slot)
    {
        if (state.materials[slot].live && state.materials[slot].world_mapped != 0)
        {
            state.mark_material(slot);
        }
    }
}

void
Scene::plan_geometry(std::span<std::byte> staging,
                     std::vector<GeometryCopy>& copies)
{
    State& state = *m_state;
    std::uint64_t used = 0;
    // Photometric tables first (small, whole): their lights are uploaded again to name them.
    std::size_t profiles_done = 0;
    constexpr std::uint64_t TABLE_BYTES = std::uint64_t{IES_TABLE_VALUES} * sizeof(float);
    for (const std::uint32_t slot : state.pending_profiles)
    {
        if (staging.size() - used < TABLE_BYTES)
        {
            break;
        }
        State::ProfileSlot& profile = state.profiles[slot];
        std::memcpy(staging.data() + used, profile.table.data(), TABLE_BYTES);
        copies.push_back({.target = GeometryTarget::IES_TABLES, .staging_offset = used, .destination_offset = std::uint64_t{slot} * TABLE_BYTES, .size = TABLE_BYTES});
        used += TABLE_BYTES;
        profile.uploaded = true;
        for (std::uint32_t light = 0; light < state.light_slots.high_water(); ++light)
        {
            if (state.lights[light].live && state.lights[light].profile == slot)
            {
                state.mark_light(light);
            }
        }
        ++profiles_done;
    }
    state.pending_profiles.erase(state.pending_profiles.begin(), state.pending_profiles.begin() + static_cast<std::ptrdiff_t>(profiles_done));
    // Grading LUTs next, in pieces of what the staging has left (a LUT's entries are freed once uploaded whole: it is then ready).
    const std::uint64_t lut_bytes = std::uint64_t{state.description.grading_lut_size} * state.description.grading_lut_size *
                                    state.description.grading_lut_size * 3 * sizeof(float);
    std::size_t gradings_done = 0;
    for (const std::uint32_t slot : state.pending_gradings)
    {
        State::GradingSlot& lut = state.gradings[slot];
        const std::uint64_t piece = std::min(lut_bytes - lut.uploaded_bytes, (staging.size() - used) / 4 * 4);
        if (piece == 0)
        {
            break;
        }
        std::memcpy(staging.data() + used, reinterpret_cast<const std::byte*>(lut.entries.data()) + lut.uploaded_bytes, piece);
        copies.push_back({.target = GeometryTarget::GRADING_LUTS,
                          .staging_offset = used,
                          .destination_offset = std::uint64_t{slot} * lut_bytes + lut.uploaded_bytes,
                          .size = piece});
        used += piece;
        lut.uploaded_bytes += piece;
        if (lut.uploaded_bytes < lut_bytes)
        {
            break;
        }
        lut.entries = {};
        ++gradings_done;
    }
    state.pending_gradings.erase(state.pending_gradings.begin(), state.pending_gradings.begin() + static_cast<std::ptrdiff_t>(gradings_done));
    std::size_t finished = 0;
    for (const std::uint32_t slot : state.pending_meshes)
    {
        State::MeshSlot& mesh = state.meshes[slot];
        // Vertices, then indices, each in as large a copy as the staging buffer still holds (whole elements).
        const auto plan = [&](auto& elements, std::uint32_t& planned, std::uint64_t first_element, GeometryTarget target) -> bool
        {
            using Element = std::remove_cvref_t<decltype(elements[0])>;
            const auto total = static_cast<std::uint32_t>(elements.size());
            const std::uint64_t room = (staging.size() - used) / sizeof(Element);
            const auto count = static_cast<std::uint32_t>(std::min<std::uint64_t>(total - planned, room));
            if (count != 0)
            {
                std::memcpy(staging.data() + used, elements.data() + planned, std::size_t{count} * sizeof(Element));
                copies.push_back({.target = target,
                                  .staging_offset = used,
                                  .destination_offset = (first_element + planned) * sizeof(Element),
                                  .size = std::uint64_t{count} * sizeof(Element)});
                used += std::uint64_t{count} * sizeof(Element);
                planned += count;
            }
            return planned == total;
        };
        const bool vertices_done = plan(mesh.vertices, mesh.vertices_planned, mesh.record.first_vertex, GeometryTarget::VERTICES);
        const bool indices_done = vertices_done && plan(mesh.indices, mesh.indices_planned, mesh.record.first_index, GeometryTarget::INDICES);
        const bool trace_done = indices_done && plan(mesh.trace, mesh.trace_planned, mesh.first_trace_word, GeometryTarget::TRACE_HIERARCHIES);
        if (!trace_done)
        {
            break; // in order of addition: the next mesh waits
        }
        mesh.record.index_count = mesh.index_count;
        mesh.vertices = {};
        mesh.indices = {};
        mesh.trace = {};
        ++state.trace_changes; // its instances are traced from now on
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
    state.caster_changes.clear();
    state.casters_everything = false;

    uploads.mesh_word = word;
    uploads.mesh_count = state.write_table<GpuMesh>(
        words, word, state.dirty_meshes, [&state](std::uint32_t slot) { return state.meshes[slot].record; },
        [&state](std::uint32_t slot)
        {
            state.meshes[slot].dirty = false;
            return true;
        });
    uploads.material_word = word;
    bool materials_changed = false;
    uploads.material_count = state.write_table<GpuMaterial>(
        words, word, state.dirty_materials, [&state, &origin](std::uint32_t slot) { return state.material_record(slot, origin); },
        [&state, &materials_changed](std::uint32_t slot)
        {
            materials_changed = materials_changed || state.materials[slot].changed;
            state.materials[slot].changed = false;
            state.materials[slot].dirty = false;
            return true;
        });
    uploads.instance_word = word;
    uploads.instance_count = state.write_table<GpuInstance>(
        words, word, state.dirty_instances, [&state, &origin](std::uint32_t slot) { return state.instance_record(slot, origin); },
        [&state](std::uint32_t slot)
        {
            state.report_caster(slot);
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
    uploads.light_word = word;
    uploads.light_count = state.write_table<GpuLight>(
        words, word, state.dirty_lights, [&state, &origin](std::uint32_t slot) { return state.light_record(slot, origin); },
        [&state](std::uint32_t slot)
        {
            state.lights[slot].dirty = false;
            return true;
        });
    // Entries not written because the destination was full stay dirty (their flags too).
    uploads.bytes = std::uint64_t{word} * 4;
    // A mesh's record (its geometry now drawn) or a material's (an alpha cutoff, a texture) changes shadows wherever it is used.
    state.casters_everything = state.casters_everything || uploads.mesh_count != 0 || materials_changed;
    return uploads;
}

auto
Scene::caster_changes() const noexcept -> CasterChanges
{
    return {.spheres = m_state->caster_changes, .everything = m_state->casters_everything};
}

auto
Scene::instance_record(InstanceHandle instance,
                       const WorldPoint& origin) const -> GpuInstance
{
    State& state = *m_state;
    return state.instance_record(state.resolve(state.instances, instance, "Scene::instance_record"), origin);
}

auto
Scene::material_record(MaterialHandle material,
                       const WorldPoint& origin) const -> GpuMaterial
{
    State& state = *m_state;
    return state.material_record(state.resolve(state.materials, material, "Scene::material_record"), origin);
}

auto
Scene::mesh_record(MeshHandle mesh) const -> GpuMesh
{
    State& state = *m_state;
    return state.meshes[state.resolve(state.meshes, mesh, "Scene::mesh_record")].record;
}

auto
Scene::material_record(MaterialHandle material) const -> GpuMaterial
{
    State& state = *m_state;
    return state.materials[state.resolve(state.materials, material, "Scene::material_record")].record;
}

auto
Scene::light_record(LightHandle light,
                    const WorldPoint& origin) const -> GpuLight
{
    State& state = *m_state;
    return state.light_record(state.resolve(state.lights, light, "Scene::light_record"), origin);
}

auto
Scene::pending_vertices(MeshHandle mesh) const -> std::span<const GpuVertex>
{
    State& state = *m_state;
    return state.meshes[state.resolve(state.meshes, mesh, "Scene::pending_vertices")].vertices;
}

auto
Scene::ies_table(IesProfileHandle profile) const -> std::span<const float>
{
    State& state = *m_state;
    return state.profiles[state.resolve(state.profiles, profile, "Scene::ies_table")].table;
}

auto
Scene::trace_changes() const noexcept -> std::uint64_t
{
    return m_state->trace_changes;
}

void
Scene::traced_instances(const WorldPoint& origin,
                        std::vector<TracedInstance>& instances) const
{
    State& state = *m_state;
    instances.clear();
    for (std::uint32_t slot = 0; slot < state.instance_slots.high_water(); ++slot)
    {
        // Live, shown instances of meshes uploaded whole with a hierarchy (a virtualized mesh's through its proxy).
        const State::InstanceSlot& instance = state.instances[slot];
        if (!instance.live || has_any(instance.flags, InstanceFlag::HIDDEN) || state.materials[instance.material].blend)
        {
            continue; // transparent surfaces are not traced (render-design.md R12a)
        }
        std::uint32_t mesh_slot = instance.mesh;
        if ((state.meshes[mesh_slot].record.flags & GPU_MESH_VIRTUALIZED) != 0)
        {
            if (!state.meshes[mesh_slot].proxy.is_valid())
            {
                continue;
            }
            mesh_slot = state.resolve(state.meshes, state.meshes[mesh_slot].proxy, "Scene::traced_instances");
        }
        // Uploaded whole (with its hierarchy, when the scene keeps them: a mesh is whole once everything of it is).
        const State::MeshSlot& mesh = state.meshes[mesh_slot];
        if (mesh.record.index_count == 0)
        {
            continue;
        }
        instances.push_back({.slot = slot,
                             .mesh = mesh_slot,
                             .model = model_rows(instance.current, origin),
                             .box_minimum = mesh.record.box_minimum,
                             .box_maximum = mesh.record.box_maximum,
                             .first_node_word = mesh.first_trace_word,
                             .order_word = mesh.first_trace_word + mesh.trace_nodes * RENDERER_BVH_NODE_WORDS,
                             .first_vertex = mesh.record.first_vertex,
                             .first_index = mesh.record.first_index,
                             .mask = RENDERER_TRACE_MASK_ALL | (has_any(instance.flags, InstanceFlag::CASTS_NO_SHADOW) ? 0U : RENDERER_TRACE_MASK_SHADOW),
                             .vertex_count = mesh.record.vertex_count,
                             .index_count = mesh.record.index_count,
                             .mesh_generation = mesh.generation});
    }
}

} // namespace gfx::renderer
