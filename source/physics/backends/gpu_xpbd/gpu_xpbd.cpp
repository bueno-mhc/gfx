// The GPU backend's entry points: whether the factory can run it here, worlds on a device of their own (the factory's)
// or on the application's device.
module gfx.physics.gpu_xpbd;

import std;
import gfx.enums;
import gfx.errors;
import gfx.interface;
import gfx.backend_factory;
import gfx.physics.enums;
import gfx.physics.interface;
import gfx.physics.world;
import gfx.profiler;
import :settings;
import :probing;
import :resources;
import :backend;

namespace gfx::physics::gpu_xpbd
{

namespace
{

using profiler::StageCoverageKind::ABSENT;
using profiler::StageCoverageKind::FUSED_IN;
using profiler::StageCoverageKind::RECORDED;

/// The stages of section A5 (and the step's phases), in the order a step runs them.
constexpr std::array STAGES{
    profiler::StageCoverage{"step() entry and exit", RECORDED, "World: step", {}},
    profiler::StageCoverage{"deferred-edit apply (records)", RECORDED, "World: apply the edits to the records", {}},
    profiler::StageCoverage{"deferred-edit apply (backend)", RECORDED, "GPU XPBD: apply the edits", {}},
    profiler::StageCoverage{"layouts: soft bodies", RECORDED, "GPU XPBD: update the soft bodies", {}},
    profiler::StageCoverage{"layouts: colliders", RECORDED, "GPU XPBD: update the colliders", {}},
    profiler::StageCoverage{"layouts: joints", RECORDED, "GPU XPBD: update the joints", {}},
    profiler::StageCoverage{"command begin and end (recording)", RECORDED, "GPU XPBD: record the step", {}},
    profiler::StageCoverage{"buffer-pool acquire, staging drain", RECORDED, "uploads", {}},
    profiler::StageCoverage{"descriptor-arena reset", ABSENT, {}, "bindless: no descriptor set is written, bound or reset during a step"},
    profiler::StageCoverage{"body patches", RECORDED, "patch_bodies", {}},
    profiler::StageCoverage{"compact readback: the bodies that may have changed listed", RECORDED, "readback list", {}},
    profiler::StageCoverage{"step start backed up (for replays)", RECORDED, "state backup", {}},
    profiler::StageCoverage{"phase: broad phase", RECORDED, "GPU XPBD: broad phase", {}},
    profiler::StageCoverage{"collider poses", RECORDED, "collider_poses", {}},
    profiler::StageCoverage{"instance boxes", RECORDED, "shape_bounds", {}},
    profiler::StageCoverage{"scene box (reduction)", RECORDED, "reduce_bounds", {}},
    profiler::StageCoverage{"BVH build", RECORDED, "BVH build", {}},
    profiler::StageCoverage{"Morton codes", RECORDED, "bvh_morton", {}},
    profiler::StageCoverage{"radix sort", RECORDED, "sort", {}},
    profiler::StageCoverage{"rank sort (sorts of GPU_XPBD_RANK_SORT_LIMIT keys at most)", RECORDED, "rank_sort", {}},
    profiler::StageCoverage{"radix histogram", RECORDED, "radix_histogram", {}},
    profiler::StageCoverage{"radix scan", RECORDED, "scan", {}},
    profiler::StageCoverage{"radix scatter", RECORDED, "radix_scatter", {}},
    profiler::StageCoverage{"longest common prefix and split", FUSED_IN, "bvh_hierarchy",
                            "the prefix search (Karras 2012) and the split are one pass, a node per invocation"},
    profiler::StageCoverage{"hierarchy", RECORDED, "bvh_hierarchy", {}},
    profiler::StageCoverage{"leaf boxes", FUSED_IN, "bvh_bounds", "the leaves and the internal nodes climb together in one pass"},
    profiler::StageCoverage{"internal boxes", RECORDED, "bvh_bounds", {}},
    profiler::StageCoverage{"treelet restructuring", ABSENT, {},
                            "0 treelet rounds for per-step trees by default (G2: a first round cost 75 ms at 100 000 boxes)"},
    profiler::StageCoverage{"four-wide collapse", RECORDED, "bvh_wide", {}},
    profiler::StageCoverage{"refit", ABSENT, {}, "the moving tree is rebuilt every step (refits by cadence: the BVH_REFIT optimization)"},
    profiler::StageCoverage{"pair enumeration", RECORDED, "BVH pairs", {}},
    profiler::StageCoverage{"pair counts", RECORDED, "bvh_pairs (count)", {}},
    profiler::StageCoverage{"pairs written", RECORDED, "bvh_pairs (write)", {}},
    profiler::StageCoverage{"BVH-assisted candidates (filtered, compacted)", RECORDED, "pairs_filter", {}},
    profiler::StageCoverage{"compaction", RECORDED, "compact", {}},
    profiler::StageCoverage{"phase: narrow phase", RECORDED, "GPU XPBD: narrow phase", {}},
    profiler::StageCoverage{"mid phase (sub-pairs counted)", RECORDED, "narrow_phase_pairs (count)", {}},
    profiler::StageCoverage{"mid phase (sub-pairs written)", RECORDED, "narrow_phase_pairs (write)", {}},
    profiler::StageCoverage{"GJK", FUSED_IN, "narrow_phase_collide", "GJK, EPA and clipping run in one kernel (one call site of the distance)"},
    profiler::StageCoverage{"EPA", FUSED_IN, "narrow_phase_collide", "GJK, EPA and clipping run in one kernel (one call site of the distance)"},
    profiler::StageCoverage{"manifold and feature identifiers", FUSED_IN, "narrow_phase_collide", "made by the kernel that collides each sub-pair"},
    profiler::StageCoverage{"sub-pair manifolds", RECORDED, "narrow_phase_collide", {}},
    profiler::StageCoverage{"manifolds merged and reduced", RECORDED, "narrow_phase_merge", {}},
    profiler::StageCoverage{"warm-start lookup (contact cache)", RECORDED, "contact cache", {}},
    profiler::StageCoverage{"contact cache keys", RECORDED, "contact_keys", {}},
    profiler::StageCoverage{"contact cache match", RECORDED, "contact_match", {}},
    profiler::StageCoverage{"contact constraints prepared", RECORDED, "contact_prepare", {}},
    profiler::StageCoverage{"phase: solver", RECORDED, "GPU XPBD: solver", {}},
    profiler::StageCoverage{"islands and waking", RECORDED, "islands", {}},
    profiler::StageCoverage{"adjacency (body-constraint graph)", RECORDED, "graph", {}},
    profiler::StageCoverage{"ranges of sorted keys", RECORDED, "ranges", {}},
    profiler::StageCoverage{"graph coloring", RECORDED, "coloring", {}},
    profiler::StageCoverage{"coloring rounds", RECORDED, "color", {}},
    profiler::StageCoverage{"overflow counts (mass splitting)", RECORDED, "jacobi_gather (counts)", {}},
    profiler::StageCoverage{"color dispatch arguments", RECORDED, "color dispatch arguments", {}},
    profiler::StageCoverage{"predict and integrate (bodies)", RECORDED, "xpbd_integrate", {}},
    profiler::StageCoverage{"predict (particles)", RECORDED, "particle_integrate", {}},
    profiler::StageCoverage{"phase: soft bodies", RECORDED, "GPU XPBD: soft bodies", {}},
    profiler::StageCoverage{"soft solve per iteration", RECORDED, "soft_solve iteration", {}},
    profiler::StageCoverage{"rigid solve per iteration", RECORDED, "position iteration", {}},
    profiler::StageCoverage{"joint projection by color", FUSED_IN, "position iteration", "a scope per iteration, not per color (hundreds a step otherwise)"},
    profiler::StageCoverage{"contact projection by color", FUSED_IN, "position iteration", "a scope per iteration, not per color (hundreds a step otherwise)"},
    profiler::StageCoverage{"Jacobi accumulation, deterministic reduction", RECORDED, "jacobi_gather", {}},
    profiler::StageCoverage{"compliance warm start", ABSENT, {}, "the multipliers start from zero each substep (GPU XPBD design, answer D8)"},
    profiler::StageCoverage{"velocity update (bodies)", FUSED_IN, "velocity_update_fused",
                            "KERNEL_FUSION (a default): with particles, one pass for the bodies and the particles (xpbd_velocity_update without)"},
    profiler::StageCoverage{"velocity update (particles)", FUSED_IN, "velocity_update_fused",
                            "KERNEL_FUSION (a default): with the bodies' (particle_velocity_update without)"},
    profiler::StageCoverage{"velocity iterations", RECORDED, "velocity iteration", {}},
    profiler::StageCoverage{"contact velocities by color", FUSED_IN, "velocity iteration", "a scope per iteration, not per color"},
    profiler::StageCoverage{"joint forces and breaking", RECORDED, "joint_forces", {}},
    profiler::StageCoverage{"sleep check", RECORDED, "sleep", {}},
    profiler::StageCoverage{"phase: water", RECORDED, "GPU XPBD: water", {}},
    profiler::StageCoverage{"water: uploads", RECORDED, "water uploads", {}},
    profiler::StageCoverage{"water: tiles started", RECORDED, "water_tiles (activate)", {}},
    profiler::StageCoverage{"water: bed sampled", RECORDED, "water_tiles (bed)", {}},
    profiler::StageCoverage{"water: areas filled", RECORDED, "water_tiles (fill)", {}},
    profiler::StageCoverage{"water: beds raised by obstacles", RECORDED, "water_obstacles (raise)", {}},
    profiler::StageCoverage{"water: ghosts before the open shares", RECORDED, "water_ghosts (before the open shares)", {}},
    profiler::StageCoverage{"water: cells narrowed by obstacles", RECORDED, "water_obstacles (open shares)", {}},
    profiler::StageCoverage{"water: regions and boundaries marked", RECORDED, "water_marks", {}},
    profiler::StageCoverage{"water: ghosts before a split", RECORDED, "water_ghosts (before a split)", {}},
    profiler::StageCoverage{"water: tiles split", RECORDED, "water_tiles (split)", {}},
    profiler::StageCoverage{"water: tiles joined", RECORDED, "water_tiles (join)", {}},
    profiler::StageCoverage{"water: what it does to the bodies", RECORDED, "water_couple", {}},
    profiler::StageCoverage{"water: the pieces' shares of the cells", RECORDED, "water_body_cells", {}},
    profiler::StageCoverage{"water: the bodies' place in the cells", RECORDED, "water_bodies", {}},
    profiler::StageCoverage{"water: what it pushes back with", RECORDED, "water_pressure", {}},
    profiler::StageCoverage{"water: seams between levels", RECORDED, "water_seams", {}},
    profiler::StageCoverage{"water: ghost cells", RECORDED, "water_ghosts", {}},
    profiler::StageCoverage{"water: reconstruction, fluxes, sources", RECORDED, "water_update", {}},
    profiler::StageCoverage{"water: tiles summarized", RECORDED, "water_summaries", {}},
    profiler::StageCoverage{"water: the surface a renderer draws", RECORDED, "water_render", {}},
    profiler::StageCoverage{"water: curtains over falls", RECORDED, "water_render (curtains)", {}},
    profiler::StageCoverage{"water: debug heatmap", RECORDED, "water_debug (heatmap)", {}},
    profiler::StageCoverage{"water: debug arrows", RECORDED, "water_debug (arrows)", {}},
    profiler::StageCoverage{"water: seams checked", RECORDED, "water_seams (check)", {}},
    profiler::StageCoverage{"water: places asked for", RECORDED, "water_query", {}},
    profiler::StageCoverage{"water: the batch of places", RECORDED, "water_query (batch)", {}},
    profiler::StageCoverage{"phase: events", RECORDED, "GPU XPBD: events", {}},
    profiler::StageCoverage{"touching contacts reported", RECORDED, "contacts_report", {}},
    profiler::StageCoverage{"triggers overlapped", RECORDED, "triggers", {}},
    profiler::StageCoverage{"trigger pairs filtered", RECORDED, "triggers_filter", {}},
    profiler::StageCoverage{"staging copies (readback)", RECORDED, "readback copies", {}},
    profiler::StageCoverage{"submit", RECORDED, "GPU XPBD: submit", {}},
    profiler::StageCoverage{"fence wait (timeline)", RECORDED, "GPU XPBD: wait for the GPU", {}},
    profiler::StageCoverage{"async readback (bodies, joints, particles)", RECORDED, "GPU XPBD: read the bodies back", {}},
    profiler::StageCoverage{"event drain (contacts)", RECORDED, "GPU XPBD: contacts and their events", {}},
    profiler::StageCoverage{"event drain (triggers)", RECORDED, "GPU XPBD: trigger events", {}},
    profiler::StageCoverage{"framework bounds", RECORDED, "World: update the bounds", {}},
    profiler::StageCoverage{"framework publish", RECORDED, "World: publish", {}},
    profiler::StageCoverage{"framework query tree", RECORDED, "World: update the query tree", {}},
};

/// The instance of a world made by the factory (no validation layers: the factory has no place to ask for them).
[[nodiscard]] auto
make_instance() -> std::unique_ptr<Instance>
{
    return create_instance(BackendKind::VULKAN, {.application_name = "gfx physics (GPU backend)"});
}

/// The physical devices of @p instance in the order the factory tries them: the one the graphics library selects first,
/// then the others.
[[nodiscard]] auto
candidates(Instance& instance) -> std::vector<PhysicalDevice*>
{
    std::vector<PhysicalDevice*> devices;
    try
    {
        devices.push_back(&instance.select_physical_device(PhysicalDevicePreference::HIGH_PERFORMANCE));
    }
    catch (const BackendCapabilityError&)
    {
        // No device with the core features: each is tried below and says what it lacks.
    }
    for (std::size_t index = 0; index < instance.physical_device_count(); ++index)
    {
        PhysicalDevice* device = &instance.physical_device(index);
        if (!std::ranges::contains(devices, device))
        {
            devices.push_back(device);
        }
    }
    return devices;
}

/// Why no physical device of @p devices can run the backend (empty when one can), and the first that can.
[[nodiscard]] auto
first_capable(std::span<PhysicalDevice* const> devices) -> std::pair<PhysicalDevice*, std::string>
{
    std::string lacking;
    for (PhysicalDevice* device : devices)
    {
        const std::vector<MissingCapability> missing = missing_capabilities(*device);
        if (missing.empty())
        {
            return {device, {}};
        }
        lacking += std::format("\n'{}' lacks:{}", device->properties().name, missing_lines(missing));
    }
    return {nullptr, devices.empty() ? std::string{"no physical device supports Vulkan"} : std::format("no physical device can run it:{}", lacking)};
}

/// An instance and a device on the most capable physical device that runs the backend.
[[nodiscard]] auto
make_owned_device(const GpuXpbdDescription& settings) -> OwnedDevice
{
    const BackendAvailability vulkan = backend_availability(BackendKind::VULKAN);
    if (!vulkan.available)
    {
        throw_unsupported(PhysicsBackendKind::GPU_XPBD, "create_physics_world", PhysicsCapability::WORLD_OBJECTS,
                          std::format("the graphics library's Vulkan backend is unavailable: {}", vulkan.reason),
                          "install a Vulkan driver, or use another backend (PhysicsBackendKind::REFERENCE or BOX3D)");
    }
    OwnedDevice owned{.instance = make_instance(), .device = {}};
    const std::vector<PhysicalDevice*> devices = candidates(*owned.instance);
    const auto [physical_device, reason] = first_capable(devices);
    if (physical_device == nullptr)
    {
        throw_unsupported(PhysicsBackendKind::GPU_XPBD, "create_physics_world", PhysicsCapability::WORLD_OBJECTS, reason,
                          "use another backend (PhysicsBackendKind::REFERENCE or BOX3D)");
    }

    // One compute queue; 64-bit atomics when the device has them and the settings allow them.
    static constexpr std::array QUEUES{QueueRequest{.type = QueueType::COMPUTE, .count = 1, .priority = 1.0F}};
    std::vector<DeviceFeature> features;
    if (settings.variants.integer64_atomics == GpuVariantChoice::AUTOMATIC && physical_device->supports(DeviceFeature::SHADER_INTEGER64_ATOMICS))
    {
        features.push_back(DeviceFeature::SHADER_INTEGER64_ATOMICS);
    }
    owned.device = physical_device->create_device({.queues = QUEUES, .required_features = features, .debug_name = "gfx physics GPU backend"});
    return owned;
}

} // namespace

auto
unavailable_reason() -> std::string
{
    const BackendAvailability vulkan = backend_availability(BackendKind::VULKAN);
    if (!vulkan.available)
    {
        return std::format("the graphics library's Vulkan backend is unavailable: {}", vulkan.reason);
    }
    try
    {
        const std::unique_ptr<Instance> instance = make_instance();
        const std::vector<PhysicalDevice*> devices = candidates(*instance);
        return first_capable(devices).second;
    }
    catch (const Error& error)
    {
        return error.what();
    }
}

auto
gpu_world_services(PhysicsWorld& world) noexcept -> GpuWorldServices*
{
    auto* stepped = dynamic_cast<SteppedWorld*>(&world);
    return stepped != nullptr ? dynamic_cast<GpuWorldServices*>(&stepped->world_backend()) : nullptr;
}

auto
create_water(PhysicsWorld& world,
             const WaterDescription& description) -> std::unique_ptr<Water>
{
    GpuWorldServices* services = gpu_world_services(world);
    if (services == nullptr)
    {
        throw_unsupported(world.backend(), "gpu_xpbd::create_water", PhysicsCapability::WATER, "water is simulated by the GPU backend's worlds only",
                          "make the world with gpu_xpbd::create_physics_world() or PhysicsBackendKind::GPU_XPBD");
    }
    return services->create_water(description);
}

auto
bake_bathymetry(const PhysicsWorld& world,
                const BathymetryBakeDescription& description) -> Bathymetry
{
    const WaterDomain& area = description.area;
    const bool finite = std::ranges::all_of(std::array{area.minimum_x, area.minimum_z, area.size_x, area.size_z, description.spacing, description.highest,
                                                       description.lowest, description.missing},
                                            [](float value) { return std::isfinite(value); });
    if (!finite || area.size_x <= 0.0F || area.size_z <= 0.0F || description.spacing <= 0.0F || description.lowest >= description.highest)
    {
        throw PhysicsError({.backend = world.backend(),
                            .operation = "gpu_xpbd::bake_bathymetry",
                            .problem = std::format("an area of {} m x {} m at ({}, {}) sampled every {} m between the heights {} and {}", area.size_x, area.size_z,
                                                   area.minimum_x, area.minimum_z, description.spacing, description.lowest, description.highest),
                            .suggestion = "give an area and a spacing of positive sizes, and finite heights"});
    }
    const auto points = [&description](float size) { return static_cast<std::uint32_t>(std::ceil(size / description.spacing)) + 1; };
    Bathymetry bed{.minimum_x = area.minimum_x, .minimum_z = area.minimum_z, .spacing = description.spacing, .count_x = points(area.size_x), .count_z = points(area.size_z)};
    bed.heights.reserve(std::size_t{bed.count_x} * bed.count_z);
    const QueryOptions options{.filter = {.category = ALL_LAYERS, .mask = description.layers}, .engine = QueryEngine::ABSTRACTION};
    for (std::uint32_t z = 0; z < bed.count_z; ++z)
    {
        for (std::uint32_t x = 0; x < bed.count_x; ++x)
        {
            const Ray down{.origin = {bed.minimum_x + static_cast<float>(x) * bed.spacing, description.highest, bed.minimum_z + static_cast<float>(z) * bed.spacing},
                           .direction = {0.0F, -1.0F, 0.0F}};
            const QueryResult<RayHit> hit = world.ray_cast(down, description.highest - description.lowest, options);
            bed.heights.push_back(hit ? hit->point.y : description.missing);
        }
    }
    return bed;
}

auto
create_physics_world(const PhysicsWorldDescription& description,
                     const GpuXpbdDescription& settings) -> std::unique_ptr<PhysicsWorld>
{
    check_world_description(description, PhysicsBackendKind::GPU_XPBD);
    OwnedDevice owned = make_owned_device(settings);
    Device& device = *owned.device;
    return std::make_unique<SteppedWorld>(description, std::make_unique<GpuXpbdBackend>(std::move(owned), device, settings, description.task_scheduler));
}

auto
create_physics_world(const PhysicsWorldDescription& description,
                     Device& device,
                     const GpuXpbdDescription& settings) -> std::unique_ptr<PhysicsWorld>
{
    check_world_description(description, PhysicsBackendKind::GPU_XPBD);
    return std::make_unique<SteppedWorld>(description, std::make_unique<GpuXpbdBackend>(OwnedDevice{}, device, settings, description.task_scheduler));
}

auto
shared_pipeline_statistics(const Device& device) -> SharedPipelineStatistics
{
    return GpuPipelineLibrary::statistics(device);
}

auto
stage_coverage() noexcept -> std::span<const profiler::StageCoverage>
{
    return STAGES;
}

} // namespace gfx::physics::gpu_xpbd
