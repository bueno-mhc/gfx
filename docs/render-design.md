# Render graph and PBR renderer — design and log

Status: **R0–R10d, R11a (temporal anti-aliasing, upscaling, dynamic resolution), R11b (automatic exposure, bloom, grading, tonemappers, lens effects, HDR outputs), R11c (depth of field, motion blur) and R12a (transparency by depth peeling) built** (2026-12-23 to 2026-12-27); R12b–R12d, R13 and R14 follow (R13, and R14 after it, wait for the water library's separation from the GPU physics backend, which another session does: its request of 2026-12-26),
each committed on branch `claude/render` and fast-forwarded into `main` (the user's prompt of 2026-12-23: do not wait, commit and merge each phase, record every decision). §E is the resumable
log: one "as built" section per phase.

The request: (1) a render graph with automatic management of GPU resources, proven by unit, randomized and GPU tests and by seven
example pipelines; (2) a PBR renderer on that graph, as complete as a commercial renderer, using the systems the repository has
(virtualized geometry, virtual texturing, world streaming, GPU skinning, GPU physics, water, UI, profiler).

## 0. Where the request meets the code (verified 2026-12-23 at 7839c7f)

| # | The request says | The code has | Consequence |
|---|---|---|---|
| 1 | C++23, modules, `import std`, Vulkan 1.3 | Yes; GCC 16.1 MSYS2, CMake 4.4.0-rc2, Ninja; §6 of CLAUDE.md lists 20 toolchain defects | Every new module follows the known workarounds (no lambdas in cross-partition constructors, table lookups in .cpp units, members `{}`-initialized) |
| 2 | Graphics has bindless, sync2 barriers, ResourceState, placed memory, async queues, timelines, deleter, per-thread pools, parallel passes, timestamps, RT, mesh shaders, hot reload | Yes (`gfx.interface`, 45 partitions). `ResourceState` has 35 states and a constexpr table of stages/accesses/layouts; `ImageCreationOption::ALIASED`, `MemoryPlacement`, `Device::memory_requirements()`, events with `set_event`/`wait_events` | The render graph expresses accesses as `ResourceState` and derives barriers from the table; aliasing places `ALIASED` images in `DeviceMemory` |
| 3 | No render graph | None | New target `gfx::render_graph` |
| 4 | Synchronization validation must report nothing | `InstanceDescription::enable_validation` turns the layer on; nothing enables synchronization validation | Interface addition: `InstanceDescription::validation_features` (`ValidationFeature::SYNCHRONIZATION`, `GPU_ASSISTED`, `BEST_PRACTICES`), Vulkan through `VkValidationFeaturesEXT` (R2) |
| 5 | Missing states for mesh/task shaders, ray tracing shaders | `ResourceState` has vertex/fragment/compute/any-shader reads; no task/mesh-only or ray-tracing-only states | The `SHADER_*` (any stage) states cover them; specific states are added only where a measured stall shows the need |
| 6 | Intel UHD: no mesh shaders | Confirmed (CLAUDE.md §4 / AM questions); Intel has one queue family of one queue: every gfx queue shares it | Async compute on Intel runs on the graphics queue (no overlap is possible); the graph's queue policy (A9) decides per device |
| 7 | GPU tests with validation on both GPUs | `tests/graphics/vulkan/vulkan_test.hpp`: `VulkanDeviceTest`, parameterized fixtures over `usable_physical_devices()`, validation messages fail the test | Render graph and renderer GPU tests reuse the fixture |
| 8 | MaterialAsset has five slots, no extended models, no virtual textures | `MaterialAsset` (gfx.assets.types `:mesh`, `GMAT` 128 bytes): factors, alpha mode, flags, five `MaterialTextureSlot` | Material format v2 with extension blocks and virtual-texture references (R5, R9) |
| 9 | VT: no anisotropic filtering, sampled only from compute in tests | `gfx/assets/virtual_texture.glsl`: trilinear `gfx_virtual_texture_sample()`; the VT and virtual-world examples sample it from fragment shaders, the GPU tests from compute | Anisotropic sampling added to the include (R9) |
| 10 | Geometry include: position, normal, UV0; no culling, no cross-fade | `gfx/assets/geometry.glsl`: those three attributes; traversal by error only; no frustum/occlusion/cone culling | Tangents in the page format (version bump), culling in the renderer's traversal (R8) |
| 11 | One feedback buffer serves VT or geometry, not both | `VirtualTextureFeedbackReadback` has `entries()` and `geometry_entries()`: one buffer is read as either | A combined feedback layout (two regions, one readback) in R9 |
| 12 | Virtualized geometry not skinned, not ray traced | Confirmed | R8 (proxies for ray tracing), R13 (skinning stays on traditional meshes: recorded decision A33) |
| 13 | Integrate camera, physics (GPU XPBD), animation, water, UI, platform, profiler | All exist: `gfx::camera`, `gfx::physics_gpu_xpbd` (body states on the GPU), `gfx::animation_gpu` (skinned vertex output buffers, palettes, bone textures), `gpu_xpbd::Water::render_data()`, `gfx::ui` `UiRenderer::prepare/record`, `gfx::profiler` + `gfx::profiler_graphics` | Bridges as separate targets (A20) |
| 14 | Loading only through the asset manager | `AssetManager`, `GraphicsGpuSink`, typed assets, cooker, hot reload | The renderer's asset bridge consumes assets; new formats go into the cooker |
| 15 | Steady frame allocation-free | Other libraries test it with a replaced global `operator new` | Same test for the graph and the renderer |
| 16 | `JobScheduler` | `gfx.core.jobs`: `parallel_for` takes a `std::function` (two pointers fit its small buffer) | Recording jobs capture one pointer: no allocation |

## 1. Architecture

```mermaid
flowchart TB
    subgraph core_layer [core and graphics]
        core[gfx::core]
        graphics[gfx::graphics]
        camera[gfx::camera]
    end
    graph_library[gfx::render_graph]
    renderer[gfx::renderer]
    subgraph bridges [bridges, one option each]
        renderer_assets[gfx::renderer_assets]
        renderer_physics[gfx::renderer_physics]
        renderer_animation[gfx::renderer_animation]
        renderer_water[gfx::renderer_water]
        renderer_ui[gfx::renderer_ui]
    end
    graphics --> graph_library
    core --> graphics
    graph_library --> renderer
    camera --> renderer
    renderer --> renderer_assets
    renderer --> renderer_physics
    renderer --> renderer_animation
    renderer --> renderer_water
    renderer --> renderer_ui
```

- **gfx::render_graph** (`source/render_graph/`, module `gfx.render_graph`, namespace `gfx::render_graph`): core and graphics only,
  checked by `gfx_require_decoupled` and an import scan.
- **gfx::renderer** (`source/renderer/`, module `gfx.renderer`, namespace `gfx::renderer`): on the render graph and `gfx::camera`
  (views, frusta, projections; it brings the physics primitives library, `gfx::physics_common`, which is geometry only). Forbidden:
  assets, animation, physics (simulation), water, UI, platform.
- **Bridges** (each a target with an option `GFX_BUILD_RENDERER_<NAME>`, on by default when its library is built):
  `gfx::renderer_assets` (meshes, materials, textures, virtual textures, virtualized geometry, world cells → renderables),
  `gfx::renderer_physics` (bodies, soft bodies and cloth drawn from GPU XPBD buffers; debug views),
  `gfx::renderer_animation` (skinned vertex buffers and previous positions from the GPU resolver),
  `gfx::renderer_water` (the water surface and curtains; since 2026-12-27 the water is a library of its own, `gfx::water`, and its
  drawing another, `gfx::water_renderer`: [water-design.md](water-design.md) §F), `gfx::renderer_ui` (the UI as the last graph pass).

### 1.1 The render graph, from declaration to submission

```mermaid
flowchart LR
    declare[Declare: passes and their accesses] --> key[Topology key]
    key -->|unchanged| cached[Cached plan]
    key -->|changed| validate[Validate]
    validate --> cull[Cull dead passes]
    cull --> order[Order: dependency DAG, stable topological sort]
    order --> queues[Assign queues, batches, semaphores]
    queues --> barriers[Derive barriers, layouts, load and store]
    barriers --> alias[Lifetimes, aliasing, heap placement]
    alias --> cached
    cached --> bind[Bind imported resources of the frame]
    bind --> record[Record chunks in parallel]
    record --> submit[Submit batches in order]
```

### 1.2 The renderer's frame

```mermaid
flowchart TB
    scene[Scene updates: instances, lights, materials] --> upload[GPU scene upload and scatter]
    upload --> cull1[Culling phase 1: last frame's visible, Hi-Z of last frame]
    cull1 --> vis1[Visibility buffer: meshes, clusters]
    vis1 --> hiz[Hi-Z build]
    hiz --> cull2[Culling phase 2: the rest against the new Hi-Z]
    cull2 --> vis2[Visibility buffer: newly visible]
    vis2 --> resolve[Material resolve: thin G-buffer, VT and geometry feedback]
    resolve --> lighting[Clustered lighting, shadows, AO, reflections, GI]
    lighting --> transparency[Forward transparency, particles, water]
    transparency --> temporal[Temporal anti-aliasing and upscaling]
    temporal --> post[Exposure, bloom, depth of field, motion blur, grading, tonemapping]
    post --> ui[UI]
    ui --> present[Present]
```

## A. Decisions

### Render graph

**A1. Library.** `gfx::render_graph` links `gfx::graphics` PUBLIC; nothing else. Per-pass GPU timings use graphics `QueryPool`
timestamps; the renderer forwards them to `gfx::profiler` (the graph itself does not link the profiler, as the request requires).

**A2. Declaration.** The graph is declared every frame and compiled into a plan cached while its topology does not change (A10).
`add_pass(name, kind, setup, execute)`: `setup(PassBuilder&)` runs at once and declares the accesses; `execute` is stored by value in
a per-frame byte arena with a function-pointer thunk (no `std::function`, no allocation once the arena has grown to the frame's
size). Raster passes receive `RenderingCommands&` (the graph begins the pass from the declared attachments); compute and ray
tracing passes receive the recorder of the queue they run on: an execute callable that accepts `auto& recorder` runs on either
queue, one that accepts only `ComputeRecorder&` or only `GraphicsRecorder&` pins the pass to that queue (checked at compile time
with `std::invocable`). Transfer passes receive the recorder of their queue too. Host passes run on the CPU, in order, while the
frame is recorded (uploads into host-visible buffers).

**A3. Resources.** Textures, buffers and acceleration structures are virtual resources named by typed, versioned handles
(`GraphTexture`, `GraphBuffer`, `GraphAccelerationStructure`: a resource index and a version; a write returns the next version).
Lifetimes: **transient** (created and placed by the graph), **imported** (a swapchain image, an asset's texture, an external buffer:
initial and final states declared, optional semaphores to wait for and signal), **history** (two physical resources that swap each
frame: `previous` holds last frame's `current`). A transient's usage flags are the union of its declared accesses; an imported
resource's usage must contain them (a mismatch is a validation error).

**A4. Accesses.** An access is a `ResourceState` and a subresource range (mip levels, array layers; buffers whole or a byte
range). Attachments are declared with `color_attachment(texture, location, load)` / `depth_attachment(texture, load, read_only)`;
the graph picks DONT_CARE loads for first writes not asked to clear and DONT_CARE stores for contents nobody reads later.

**A5. Ordering.** Dependencies per subresource: read after write, write after read, write after write, plus explicit
`depends_on()`. A stable topological sort keeps declaration order where it is valid. With reordering on, a list scheduler moves
each pass as early as its dependencies allow on its queue and groups async compute work; the result is checked to give the same
images (R2 GPU tests). A read of a superseded version is legal (the reader runs before the newer writer); a cycle (through explicit
dependencies or such reads) is a validation error naming the passes on the cycle. *As built (R1):* order edges link neighbors (a
read and the next write of its subresource, consecutive writes); when culling removes the pass between two kept passes, every path
through culled passes becomes an order edge (`bridge_culled()`; found by the randomized test: a read on the transfer queue and a
later write on the graphics queue were left unordered).

**A6. Culling.** Passes reachable backwards from sinks survive: passes writing imported or history resources, passes marked
`side_effect()`, host passes. The others are culled (and reported in the statistics and the dumps). Switch: `culling`.

**A7. Barriers.** The compiler tracks each subresource's state (stages, accesses, layout, queue) through the order. Consecutive
reads in one layout share one barrier whose destination is the union of the readers' stages. A barrier is placed before the
consumer; with split barriers on (and at least one other pass between producer and consumer on the same queue, in one submission),
the producer's side is an event set after the producer and waited for before the consumer. Barriers are recorded as
`BarrierBatch`es precomputed at compile time; per frame, only imported image and buffer handles are patched in. *As built (R1):* a
layout transition made for a read is a write for everything after it: later reads on other queues get a semaphore from it, reads on
other queues before it are waited for. An ownership acquire is treated the same way (later accesses on the acquiring queue are in
its destination scope — the reads that follow it in the same layout join its destination like any barrier's —, accesses on other
queues of the acquiring family wait for it by semaphore). A final barrier that changes the layout (or releases ownership) after the
last use waits by semaphore for reads still pending on other queues. The used pieces of a history texture that end in another
layout than the resource's final one are moved to it in the frame-end batch.

**A8. Aliasing.** A transient's lifetime is its first and last pass. Two transients may share memory only when every pass using one
happens-before every pass using the other (reachability over the dependency DAG and each queue's submission order: passes on
different queues that may run at the same time never alias). Placement: largest first, lowest offset that does not overlap an
alias-conflicting resource, per memory-type class, in one `DeviceMemory` heap per class that grows (the old one released through
the deleter, never waited for). The first access of an aliased resource discards (UNDEFINED) and waits for the previous occupant's
last accesses (aliasing barrier, or the semaphore that already orders them). Without aliasing (switch), transients come from a pool
keyed by description. Images are created `ALIASED` and placed.

**A9. Queues.** Kinds: `RASTER`, `COMPUTE`, `ASYNC_COMPUTE`, `TRANSFER`, `ASYNC_TRANSFER`, `RAY_TRACING`, `HOST`. `ASYNC_COMPUTE`
runs on the device's compute queue when its family differs from the graphics family and the switch is on; otherwise on the
graphics queue (on Intel UHD every queue shares one hardware queue: semaphores would serialize without overlap). The graph owns a
timeline semaphore per queue; work is split into batches at cross-queue dependencies; batches are submitted in an order where every
signal precedes its waits (safe even on one hardware queue). Resources crossing queue families get release and acquire barriers
(EXCLUSIVE sharing); switch `concurrent_sharing` creates them CONCURRENT instead. The frame's last batch waits for the other
queues' last batches and signals the application's frame timeline value. *As built (R1):* a release is recorded after the last
access of the owning *family* (its queues may be several: compute and transfer queues sharing a family), the family's other pending
accesses ordered before it by semaphores. An EXCLUSIVE imported resource first read on another family than its `initial_queue` is
refused (CONFLICTING_ACCESS): the application imports it where it is used, or CONCURRENT.

**A10. Caching.** A 64-bit topology key hashes the declarations: kinds, flags, accesses (resource index, version, state,
subresources), resource descriptions, imported resources' descriptions and states (not their handles), the options. An unchanged key
reuses the plan: physical transients, views, barriers, batches. Imported handles are bound per frame. (R6: the last few plans are
kept, least recently used replaced, each frame in flight holding each plan's transients in shared heaps — §E R6.)

**A11. Execution.** Each batch's passes are cut into recording chunks recorded by jobs of an optional `JobScheduler` (inline
otherwise); chunk slot *i* of a queue always records into command pool *i* of the frame in flight's set: no pool is shared by two
jobs, no lock is taken while recording. Debug labels name each pass; timestamps bracket each pass. *As built (R2):* chunks of
⌈passes / concurrency⌉ passes, at most 16; a split barrier whose producer and consumer fall in different chunks is recorded as one
barrier before the consumer (synchronization validation does not follow events across command buffers); transients belong to a frame
slot (one per frame in flight), so no frame waits for another's last accesses.

**A12. Timings and statistics.** `RenderGraphStatistics`: passes (declared, culled), barriers, transient bytes requested, heap
bytes (aliasing saves the difference), compile time, cache hits, per-pass GPU milliseconds (read once the frame's timeline value
passed, frames in flight later).

**A13. Resolution.** Transient extents are absolute or relative to the graph's reference extent (`TextureSize`). Changing the
reference extent recompiles; old resources leave through the deleter: no stall. Dynamic resolution keeps physical extents at the
maximum scale and reports the active area to passes (`PassContext::render_area()`), so a scale change recompiles nothing. *As built
(R2):* `set_render_scale(s)` with `s` in (0, 1]; raster passes get the scaled area as rendering area, viewport and scissor; a new
reference extent rebuilds each frame slot when its own frame comes back (old objects through the deleter).

**A14. Errors.** `RenderGraphError` (a `gfx::Error`) lists every problem found, each naming the pass and the resource:
`RenderGraphProblem` READ_BEFORE_WRITE, CYCLE, CONFLICTING_ACCESS, CONFLICTING_WRITE, FORMAT_MISMATCH, USAGE_MISMATCH,
UNDECLARED_ACCESS, QUEUE_MISMATCH, HOST_READ_OF_GPU_WRITE, INVALID_SUBRESOURCE, INVALID_DESCRIPTION, … Access in `execute` is
checked against the declarations at `ValidationLevel::COMMANDS` (Debug). *As built (R1):* the problems are INVALID_HANDLE,
INVALID_DESCRIPTION, INVALID_STATE, INVALID_SUBRESOURCE, READ_BEFORE_WRITE (also a read of an imported texture whose initial state is
UNDEFINED before anything wrote it: its contents are undefined), CYCLE, CONFLICTING_ACCESS, CONFLICTING_WRITE, FORMAT_MISMATCH,
USAGE_MISMATCH, STAGE_MISMATCH (a stage the pass's queue cannot run), HOST_READ_OF_GPU_WRITE, MISSING_ATTACHMENT, HISTORY_NOT_WRITTEN,
UNDECLARED_ACCESS (R2). Validation goes on past invalid ranges (clamped) so one error lists every problem.

**A15. Tooling.** `mermaid()` and `graphviz()` of the compiled plan: passes (queue, culled), resources, accesses, lifetimes, barrier
counts, aliasing (heap offsets). Switches in `RenderGraphOptions`: aliasing, reordering, async compute, culling, split barriers,
concurrent sharing.

**A16. Interface additions.** `InstanceDescription::validation_features` (synchronization, GPU-assisted, best practices; Vulkan
through `VkValidationFeaturesEXT`, other backends throw when asked). Further additions are recorded where made. *As built (R2):* also
`QueryPool::reset(first, count)` (host reset of the timestamp pools) and `Recorder<Type>::narrow<Other>()` (a narrower recorder
continuing a recording: graphics recorders handed to compute passes).

**A17. Tests.** A recording fake device for unit tests (ordering, culling, barriers, lifetimes, aliasing, queue transfers, every
validation error); compile-failure tests for typed misuse; a randomized test (seeded) checking each compiled plan against a
reference scheduler and an independent hazard checker that simulates accesses, barriers, semaphores and memory overlaps; GPU tests
reading images back on both GPUs with every switch combination, synchronization validation on.

### Renderer

**A20. Targets** as in §1. The renderer owns no device: the application passes `Device&` (with its queues) and a frame timeline.

**A21. Frame.** A GPU scene (persistent buffers: instances with current and previous transforms, meshes, materials, lights; updated
incrementally by scatter passes from a per-frame upload ring) feeds GPU-driven culling per view (frustum, then two-phase Hi-Z
occlusion: last frame's visible set drawn first, Hi-Z built, the rest tested against it), indirect draws into a **visibility buffer**
(R32G32_UINT: draw record and triangle; reversed D32 depth), a **material resolve** compute pass that rebuilds barycentrics and
derivatives analytically and writes a thin G-buffer, **clustered lighting** (froxels; light lists built in compute), **forward**
passes for transparency, then temporal and post passes. Every stage is a graph pass.

**A22. Large worlds.** Camera-relative rendering: instance transforms are uploaded relative to the frame's origin (a
`WorldPosition`), in float; the previous frame's transforms are re-expressed relative to the same origin.

**A23. Geometry paths.** Traditional meshes (MeshAsset, skinned meshes, instances) are culled per instance and drawn with
`draw_indexed_indirect_count`; virtualized geometry is culled per cluster (frustum, occlusion, backface cone) and drawn by vertex
pulling (one instance per cluster) everywhere, by mesh shaders where offered, and tiny triangles by a compute software rasterizer
(64-bit atomics where offered, else a 32-bit depth-then-payload scheme). Both write the same visibility buffer and share the
material resolve.

**A24. Shading.** GGX, height-correlated Smith visibility, multiple-scattering energy compensation from a precomputed DFG table
(Fdez-Agüera / Kulla–Conty), energy-preserving diffuse (Lambert scaled by the specular albedo's complement); specular anti-aliasing
(Tokuyoshi–Kaplanyan) from normal variance. Extended lobes follow KHR_materials_* (clearcoat, sheen, anisotropy, transmission, volume,
IOR, specular, iridescence, dispersion) and OpenPBR where they overlap; subsurface (skin), cloth, hair, eyes and foliage are shading
models selected per material.

**A25. Materials.** MaterialAsset version 2 (versioned): the version-1 record, then extension blocks and texture slots for every
map, each slot naming a regular or a virtual texture, UV set and transform. The renderer's GPU material table holds fixed-size
records whose layout is described once in C++ (as the asset GPU records are) and generated as GLSL. Shading models are tiled by a
classification pass and resolved by one indirect dispatch per model (no divergent uber-shader); pipelines are created at load
(pipeline cache file, pre-warming of every model × feature permutation the scene uses).

**A26. Lights.** Directional, point, spot, rectangle, disk and tube lights in physical units (lux, lumens/candela, nits); IES
profiles cooked into 1D/2D textures; emissive surfaces through the G-buffer and GI.

**A27. Sky.** Hillaire's atmosphere (transmittance, multiple scattering, sky-view and aerial perspective LUTs in compute), time of
day driving the sun; volumetric fog in froxels; volumetric clouds raymarched at low resolution, temporally reprojected.

**A28. Shadows.** Cascaded shadow maps with PCF and contact shadows first (R7); virtual shadow maps (16k virtual pages, cached static
pages, invalidation by moved instances) as the second step of R7, on the same culling and visibility code.

**A29. Indirect light.** GTAO; screen-space reflections on the Hi-Z; DDGI-style probe volumes (probe rays traced with ray queries
where offered, else rasterized probe captures at low frequency); hardware ray traced shadows, reflections, GI and AO behind
capability checks with the screen-space or probe fallbacks; a reference path tracer (ray queries; RTX) validating the real-time
images.

**A30. Temporal.** Own TAA and temporal upscaling (reprojection with motion vectors, YCoCg neighborhood clipping, Catmull-Rom history
sampling, reactive masks for transparency, jitter sequence Halton 2,3); dynamic resolution through A13; FXAA optional; MSAA only for
the forward transparent pass where requested.

**A31. Output.** Histogram auto exposure, dual-filter bloom, gather depth of field, tile-based motion blur, lens effects, 3D grading
LUTs, tonemapping ACES (fitted), AgX and Khronos PBR Neutral; SDR sRGB, HDR10 (PQ, BT.2020) and scRGB swapchains; linear scene-referred
color end to end.

**A32. Image tests.** References in `tests/<library>/references/` (PNG). Metric: per-pixel CIEDE2000 on images pre-filtered by a
Gaussian approximating the eye's contrast sensitivity at the test's viewing distance, plus mean SSIM of luminance; each test states
its tolerances (e.g. 99th percentile ΔE < 2, mean SSIM > 0.98). Every test image is also looked at when a phase is reported.

**A33. Skinning and virtualized geometry.** Skinned meshes stay traditional meshes (skinned by the GPU resolver, drawn through the same
visibility path); virtualized geometry is static or rigidly moving (instances). Recorded as a deviation from "virtualized geometry is
not skinned" being closed: skinning clustered LOD hierarchies breaks their error bounds.

## B. Phases

Each phase ends with: -Wall -Wextra -Werror builds; every test in Debug and Release; GPU tests clean with validation on both GPUs;
documents; a commit on `claude/render`; local `main` fast-forwarded.

| Phase | Builds | Tests and exit criteria |
|---|---|---|
| R0 | This document; worktree baseline | Debug and Release suites pass on the baseline |
| R1 | `gfx::render_graph`: handles, descriptions, builder, validation, culling, ordering, barrier derivation, lifetimes, aliasing plan, queue and batch plan, topology key; recording fake device | Unit tests per topic; every RenderGraphProblem; compile-failure tests; randomized graphs vs reference scheduler and hazard checker |
| R2 | Execution: physical resources, heaps, views, arena, parallel chunk recording, submission with semaphores and ownership transfers, split barriers, timestamps, statistics, Mermaid/Graphviz, switches, dynamic resolution, history; `validation_features` | GPU tests on both GPUs: identical read-backs for every switch combination; synchronization validation clean; allocation-free steady frames |
| R3 | `examples/render_graph`: pixel-art 3D, toon, bloom/DoF/motion blur, CRT/aberration/vignette/grain, heat haze + dissolve, async compute simulation, multi-view | One headless screenshot test per pipeline per GPU against stored references; windowed program with run-time selection |
| R4 | `gfx::renderer` foundations: scene API, views, GPU scene, culling (frustum + two-phase Hi-Z), visibility buffer, resolve, debug views | Culling vs CPU reference; visibility IDs read back; image tests |
| R5 | Materials v2 (asset format, cooker, glTF extensions), material table, classification, metallic-roughness shading, direct lights, IES | White furnace, BRDF integrals vs analytic, CPU/GLSL agreement; glTF sample materials image tests |
| R6 | IBL (GPU prefilter, DFG LUT, probes with parallax), sky/atmosphere, aerial perspective, time of day | LUTs vs CPU reference; image tests |
| R7 | Cascaded shadows, contact shadows; virtual shadow maps | Shadow tests vs analytic occluders; image tests |
| R8 | Virtualized geometry in the renderer: cluster culling, vertex pulling / mesh shaders / software raster, tangents, material slots, shadows, RT proxies | Cut vs CPU; watertightness; image tests on both GPUs |
| R9 | Virtual texturing in materials: anisotropic sampling, combined feedback, UDIM, runtime virtual textures | VT vs reference sampling; feedback coexistence |
| R10 | GTAO, SSR, probe GI, RT shadows/reflections/GI/AO with fallbacks, reference path tracer | Path tracer vs real time; furnace |
| R11 | TAA, upscaling, dynamic resolution, post chain, HDR output (built as R11a TAA/upscaling/dynamic resolution, R11b exposure/bloom/grading/tonemappers/lens/HDR outputs, R11c depth of field/motion blur) | Temporal stability metrics; image tests |
| R12 | Transparency (sorted, OIT), refraction, particles, extended material models, decals, volumetrics | Image tests |
| R13 | Bridges: assets, physics, animation, water, world streaming, UI | Integration tests; streaming stress |
| R14 | Showcase, performance pass and gates, soak, README, architecture diagrams, final report | Benchmarks in PERFORMANCE.md; soak; allocation-free |

Honest scope note: §4 of the request lists more features than a team builds in a year. Each phase ships working, tested features in
depth first; what a phase leaves is recorded in its "as built" section and collected in the final report's list of what is not
built or only partly built.

## C. API (as designed; §E records the shape as built)

```cpp
import gfx.render_graph;
using namespace gfx::render_graph;

RenderGraph graph{device, {.frames_in_flight = 2, .scheduler = &jobs}};
// every frame
graph.begin_frame(frame);
const GraphTexture backbuffer = graph.import_texture(swapchain_image, swapchain_view,
    {.initial_state = ResourceState::UNDEFINED, .final_state = ResourceState::PRESENT,
     .wait = acquire_semaphore, .signal = render_finished});
GraphTexture color{};
GraphTexture depth{};
graph.add_pass("scene", PassKind::RASTER,
    [&](PassBuilder& pass)
    {
        color = pass.create_texture({.format = Format::R16G16B16A16_SFLOAT, .size = TextureSize::relative(1.0F), .debug_name = "color"});
        depth = pass.create_texture({.format = Format::D32_SFLOAT, .size = TextureSize::relative(1.0F), .debug_name = "depth"});
        color = pass.color_attachment(color, 0, Load::clear({0, 0, 0, 1}));
        depth = pass.depth_attachment(depth, Load::clear_depth(0.0F));
    },
    [=](PassContext& context, RenderingCommands& commands) { /* draws */ });
graph.add_pass("tonemap", PassKind::COMPUTE,
    [&](PassBuilder& pass)
    {
        pass.read(color, ResourceState::COMPUTE_SHADER_SAMPLED_READ);
        pass.write(backbuffer, ResourceState::COMPUTE_SHADER_STORAGE_WRITE);
    },
    [=](PassContext& context, auto& recorder) { recorder.dispatch(...); });
graph.execute({.frame_signal = timeline.frame_signal()});
```

```cpp
import gfx.renderer;
gfx::renderer::Renderer renderer{device, {.preset = QualityPreset::HIGH}};
Scene& scene = renderer.scene();
const InstanceHandle rock = scene.add_instance({.mesh = mesh, .material = material, .transform = pose});
const LightHandle sun = scene.add_light(DirectionalLight{.direction = ..., .illuminance = 100'000.0F});
const ViewHandle main = renderer.add_view({.camera = camera, .output = swapchain_target});
renderer.render(frame);
```

## D. Questions, with the answers taken (the request: take the recommendation and record it)

| # | Question | Answer taken |
|---|---|---|
| D1 | Names | Module `gfx.render_graph`, namespace `gfx::render_graph`; handles `GraphTexture`/`GraphBuffer`/`GraphAccelerationStructure` (distinct from `gfx::ImageHandle`/`gfx::BufferHandle`, so both namespaces can be used at once) |
| D2 | Access vocabulary: a new enumeration or `ResourceState` | `ResourceState` (its table already gives stages, accesses, layouts); extended only where needed |
| D3 | Async compute where the compute queue shares the graphics hardware queue | Run on the graphics queue unless a test forces the compute queue |
| D4 | Ownership transfers or CONCURRENT sharing | Transfers by default (EXCLUSIVE); CONCURRENT as a switch |
| D5 | Split barriers | Built behind a switch; on by default only if R2's measurements show a gain (recorded). *R2:* off — its test frames are too small to show one; R14 measures on the renderer's frame |
| D6 | Retained or rebuilt graph | Rebuilt each frame; the compiled plan is cached by topology key |
| D7 | Opaque path | Visibility buffer resolved into a thin G-buffer (A21) |
| D8 | Meshlets for traditional meshes | No: instance culling; meshes above the cooker's threshold are cooked as virtualized geometry already |
| D9 | Mesh shaders | For virtualized clusters where offered (RTX); vertex pulling elsewhere (Intel) |
| D10 | Shadows | Cascades first, virtual shadow maps second (R7) |
| D11 | Upscaler | Own TAAU (A30); third-party upscalers not used (FSR 2 is MIT, but its SDK's build does not target MinGW: recorded) |
| D12 | Reference path tracer | GPU path tracer with ray queries (RTX); on Intel the comparison is skipped and reported |
| D13 | Perceptual metric | Own (A32): CSF-filtered CIEDE2000 + SSIM; no new dependency |
| D14 | Showcase | A new program under `examples/renderer/` on the open-world content (physics, characters, water, streaming), with a settings panel |
| D15 | Shader language | GLSL through `gfx_add_shaders()`; CPU/GPU records described once in C++ and generated as GLSL |
| D16 | Device ownership | The application's; the graph and the renderer take `Device&` |
| D17 | Camera dependency | The renderer links `gfx::camera` (views, projections, frusta) |
| D18 | Steady-frame allocations | Zero, tested for the graph (R2) and the renderer (R4 onwards) |

## E. As built

### R0 — design (2026-12-23)

- Worktree `.claude/worktrees/render`, branch `claude/render` from `main` at 7839c7f. The main checkout holds an uncommitted GPU XPBD
  experiment from 2026-12-19 (`contact_solve.comp`, `contact_velocity.comp`, `gpu_xpbd_rigid_test.cpp`, a "TEMPORARY EXPERIMENT (wall
  buckling)"); it is not this task's and is left alone, which is why the work happens in a worktree.
- Worktree build trees configured by `configure_render.py` (session scratchpad): `cmake --preset debug|release` plus
  `FETCHCONTENT_SOURCE_DIR_<NAME>` for every `-src` directory of the main checkout's `build/debug/_deps`, and the nlohmann header copied
  into the tree's own `_deps/nlohmann_json_header/nlohmann` (its include directory is the build tree's).
- Baseline (Debug, worktree at 7839c7f plus R1's first files): 2331 tests, 2330 passed (11 skipped: the usual opt-in tests), 1 failed:
  `CompilationCheck.NamesDoNotCollideWithPlatformMacros`, caused by R1's own `TextureSizeKind::ABSOLUTE/RELATIVE` (both are
  `<windows.h>` macros); renamed `IN_TEXELS`/`SCALED` (decision recorded in R1 below). The Release baseline was not run on its own: R1's
  Release run covers every existing test with the new code (time spent once rather than twice).

### R1 — the render graph's compiler (2026-12-23)

**Built.** Target `gfx::render_graph` (`source/render_graph/`, option `GFX_BUILD_RENDER_GRAPH` ON, links `gfx::graphics` only;
`gfx_require_decoupled` forbids the profiler, platform, UI, physics, camera, animation and asset targets; CTest
`RenderGraphDecoupling.SourcesImportOnlyCoreAndGraphics` scans its imports). Modules: `gfx.render_graph.enums` (PassKind, PassQueue,
GraphResourceKind, ResourceLifetime, TextureSizeKind, AccessMode, AttachmentRole, LoadKind, AsyncQueuePolicy, BarrierRole,
RenderGraphProblem, constants), `.handles` (`GraphResource<Tag>` = resource index (20 bits) and version (12 bits); `GraphTexture`,
`GraphBuffer`, `GraphAccelerationStructure`, `GraphPass`, `History<Handle>`), `.errors` (`RenderGraphError` listing `GraphIssue`s),
`gfx.render_graph` with partitions `:descriptions` (TextureSize, Graph*Description, TextureRange, BufferRange, Load, Imported*,
RenderGraphOptions, RenderGraphDescription), `:plan` (CompiledGraph: passes, barriers, events, attachments, batches, waits, binary
semaphores, resources with heap placement and final states, heaps, dependencies, statistics), `:graph` (RenderGraph, PassBuilder,
PassContext, `PassExecute<Kind>` concept, `add_pass<PassKind>(name, setup, execute)` and one `add_<kind>_pass` per kind; execute
callables stored in a byte arena behind function-pointer thunks, functions kept as pointers), internal `:state`. Units `graph.cpp`
(declaration, frames, histories, cache), `compiler.cpp` (validation, pieces, analysis, cycles, queues, culling, bridging of culled
passes, order, sharing, placement and aliasing, per-piece simulation of states, semaphores, batches, events, assembly; the topology
key), `dump.cpp` (Mermaid and Graphviz). R1 compiles; recording and submission are R2's (`PassContext`'s functions, `execute()`).

**Tests** (`tests/render_graph`, executable `gfx_render_graph_tests`, 39 cases; + 5 compile-failure tests + the import scan):
`compile_test.cpp` (19: order and barriers, culling and its switch, mip chains, disjoint buffer ranges, reads sharing one barrier,
cross-queue write-after-read, async compute with ownership transfers and semaphores, one family, no compute queue, concurrent
sharing, the frame-end batch, aliasing and its switch with the ALIASING barrier, history carried over frames, swapchain images with
binary semaphores and PRESENT, the plan cache, split barriers with events, load/store selection, host passes, reordering, dumps),
`validation_test.cpp` (17: every RenderGraphProblem R1 can find, each error naming its pass and resource; one error listing every
problem; frames that go backwards), `random_graph_test.cpp` (3: ≈10 000 random valid graphs with a fixed seed, `GFX_TEST_SEED` to
explore, under 4 queue setups × 32 switch combinations; larger graphs with history; stale reads that the compiler must order or refuse
as cycles exactly when the reference finds one). Test support module `gfx.tests.render_graph_support`: `GraphTestDevice` (the
graphics tests' fake device with chosen queue families — graphics only, one family, separate families, compute and transfer sharing a
family — and memory requirements), `GraphSpec` + `declare()` driving the real API, an independent **reference scheduler**
(dependencies and culling per cell by brute force; the plan's order must respect reachability among kept passes), a **hazard
checker** replaying the plan cell by cell (layouts and old layouts, contents discarded, ownership with release/acquire pairs and
their semaphores, same-queue barrier chains with availability and visibility, cross-queue order from the batches' waits, layout
transitions as writes, final states, history final layouts, aliased memory used at the same time, batch signals and the frame-end
batch), a generator, and printers of specs and plans for failure reports. Shared fake backend: `FakeQueue` with a type and family,
`FakeDevice::use_queue_families()` and `use_memory_requirements()` (opt-in; other test executables unchanged).

**Defects the tests found in the compiler, fixed** (each now has a test that fails without the fix): the plan was built and never
stored; a function (not a lambda) as execute callable did not compile (function type stored by value); a layout transition made for
a read on one queue was not waited for by a later read on another queue; an ownership acquire's scope held only the acquiring
access's stages (the reads after it in the same layout now join it, as for any barrier); order edges through a culled pass were lost
(a read on the transfer queue and a later write on the graphics queue ran unordered); a final barrier changing an imported texture's
layout did not wait for reads pending on other queues; used pieces of a history texture could end in different layouts (the next
frame assumes one); with compute and transfer queues sharing a family, a release could precede that family's other queue's access,
and accesses on the other queue were not ordered after the acquire; invalid ranges crashed the analysis (now clamped, still
reported); a read of an imported texture whose initial state is UNDEFINED was accepted (now READ_BEFORE_WRITE).

**Mutation check** (session scratchpad `rg_mutate.py`: each mutation of `compiler.cpp` built and the tests run): no read merging,
no sync edge before a transition, aliasing ignoring order, writes not waiting for same-queue writes, batches without waits, no release
barrier, culled passes not bridged, acquire not a pseudo-write — all 8 caught (the last two first escaped the default seed: the random
counts were raised from 8 to 64 graphs per configuration and hand tests added for both).

**Decisions.** `TextureSizeKind::IN_TEXELS`/`SCALED` (ABSOLUTE and RELATIVE are `<windows.h>` macros). The fake backend was extended
rather than a separate recording device written: R1 records nothing; R2's GPU tests and a recording fake cover execution. The §C sketch
became `add_pass<PassKind>(name, setup, execute)` plus `add_raster_pass`, `add_compute_pass`, … helpers; resources are created on the
graph (and the builder).

**Deviations / left for R2.** Execution (physical resources, heaps, views, command recording, submission, split barriers on the GPU,
timestamps), `UNDECLARED_ACCESS`, the compile-time benchmark (200 passes < 1 ms target) and the allocation test of steady frames.

**Test counts.** Debug: 2376 tests (45 new: 39 cases, 5 compile-failure tests, the import scan), 2363 passed, 11 skipped (opt-in),
2 failed under the full parallel load and passed alone twice each: `GpuXpbdWaterMeasurementTest.AWideLakeCostsWhatMovesInIt/Device0`
(a timing comparison, 2.08 vs 2.06 ms) and `GpuXpbdWaterObstaclesTest.FencesLetThroughWhatTheirGapsAreWorth/Device0` (54–68 s alone on
Intel, past its 300 s limit under load) — water tests the render graph does not touch. Release: 2376 tests, all passed (53 skipped: the Debug-only shader compiler and hot reload, the profiler compiled out, opt-in tests).

**Commit.** f5b8413 (with R0), local `main` fast-forwarded to it.

### R2 — execution (2026-12-24)

**Built.** `source/render_graph/execution.cpp`: `RenderGraph::execute(GraphExecution)` (compiles first when the frame was not
compiled), `pass_timings()`, `set_render_scale()`, `wait_idle()`, and `PassContext`'s lookups. Execution state made at the first
frame (`ExecutionState` in `:state`): a timeline semaphore per queue the graph uses and one for its frames, one **frame slot** per
frame in flight, the history pairs, the views of imported images, the bound resources, the recording chunks and their scratch.

- **Frame slots.** A slot holds its frame's transients: heaps (one `DeviceMemory` per planned heap), images and buffers placed as
  planned, their views (every mip/layer range a pass of the plan names, made with the resource), host-visible transients
  (HOST_UPLOAD/HOST_READBACK buffers, mapped), command pools and command buffers per chunk, the events of split barriers, a timestamp
  query pool. A frame first waits for the frame that last used its slot (the graph's frame timeline: the graph itself keeps a frame
  in flight from reusing what a running frame uses, whether or not the application paces its frames), reads that frame's
  timestamps, then reuses everything. A slot is rebuilt only when the plan changed since it was built (`slot_builds`): the old objects
  leave through the device's deleter, so a new reference extent or plan never waits for the GPU — each slot is rebuilt on its own
  turn. Decision: transients per slot rather than shared between frames in flight (no frame waits for another's last accesses, and
  aliasing barriers stay within a frame); cost: transient memory × frames in flight (`transient_memory_bytes` reports it).
- **History.** One pair per history key shared by every frame (the compiler orders a frame's first accesses after the previous
  frame's last), CONCURRENT when the graph spans several queue families (decided in R1), with the usual usages of their kind plus what
  the passes need; a pass needing a usage beyond them remakes the pair (`history_remakes`, contents lost — the previous version reads
  as undefined that frame).
- **Imported views.** Views of imported images are made on first use by a pass and kept by image handle and range; one unused for
  frames in flight + 2 frames goes (its image may be gone).
- **Host passes** run first, in order, on the calling thread (they fill host-visible memory the GPU passes read).
- **Recording.** Each batch is cut into chunks of ⌈passes / concurrency⌉ passes, at most `GRAPH_PASSES_PER_CHUNK` (16); each chunk has
  its own command pool and command buffer in the slot and its own scratch, and is recorded by a job of the description's
  `JobScheduler` (`for_each_range`), or on the calling thread without one. No lock is taken while recording. A chunk records, per pass:
  event waits, the barriers before it, a debug label (colored by queue) and a timestamp, the pass (raster passes inside a rendering
  scope begun from the declared attachments, viewport and scissor set to the render area), a timestamp, the barriers after it
  (releases, final states) and the events it sets; the batch's last chunk records the end barriers. Recorders of a wider queue type
  hand passes a narrowed recorder (`Recorder<Type>::narrow<Other>()`, below).
- **Split barriers across chunks (finding).** Synchronization validation reported WRITE_AFTER_WRITE and READ_AFTER_WRITE hazards for
  `vkCmdWaitEvents2` when the event was set in another command buffer (chunks recorded by jobs; one command buffer per chunk). The
  specification allows events across command buffers of one queue, but the layer does not follow them. Decision: an event stays within
  one command buffer; when a split barrier's producer and consumer fall in different chunks, the consumer records the same barriers as
  one plain barrier and the event is not set (`RenderGraphStatistics::joined_split_barriers`).
- **Submission.** Batches in the plan's order (every signal before its waits, safe on one hardware queue): each waits for the values of
  the other queues the plan names (relative to this frame's base values, or the previous frame's), the application's
  `GraphExecution::waits` on its queue's first batch and the binary semaphores of imported textures (a swapchain image's acquisition
  and presentation) where the plan placed them; signals its queue's next value; the last batch signals the graph's frame timeline and the
  application's `frame_signal`. A frame with no batch submits an empty batch for the signals.
- **Timings.** Two timestamps per timed pass (`RenderGraphDescription::timestamps`, when the device writes timestamps), the pool reset
  from the CPU (`QueryPool::reset`, below) when the slot is reused, read once the slot's frame completed: `pass_timings()` names each
  pass with its queue and GPU milliseconds, frames in flight late.
- **Resolution.** `set_reference_extent()` changes relative sizes and recompiles (each slot is rebuilt on its turn). `set_render_scale(s)`,
  `s` in (0, 1], recompiles nothing: textures keep their size; `PassContext::render_area()`, `render_scale()` and `scaled_extent()`
  report the part to render, raster passes get it as their rendering area, viewport and scissor.
- **PassContext.** `image()`, `view(texture, range)`, `sampled_index()`/`storage_index()` (bindless, by range), `extent()`,
  `scaled_extent()`, `buffer()`, `storage_index(buffer)`, `mapped_memory()`, `acceleration_structure()`, `render_area()`, `frame()`,
  `pass_name()`. Each checks the handle; at `ValidationLevel::COMMANDS` the resource must be one the pass declared:
  `RenderGraphProblem::UNDECLARED_ACCESS` naming the pass and the resource.
- **Pass data.** `add_pass<Kind, Data>(name, setup(PassBuilder&, Data&), execute(const Data&, PassContext&, commands))` and
  `add_<kind>_pass<Data>` return `const Data&`: the data lives in the frame's arena beside the execute callable, so later setups read
  the handles earlier passes wrote (the usual way to chain passes, as in Unreal's RDG and Frostbite's frame graph).
- **Steady frames allocate nothing** (tested): every vector keeps its capacity, command buffers, events and query pools are reused,
  the arena keeps its size, views are made with their resources.
- **Compiler** (R1's): placement's first fit was cubic (each candidate offset tested against every member of the heap: 5.5 of 6.8 ms of
  a 200-pass cold compile in Debug). Now a sweep over the conflicting members sorted by offset, which finds the same offset (the lowest
  aligned feasible offset is 0 or the aligned end of a conflicting member: one alignment lower overlaps a member that ends at most
  there): 200 passes 0.43 ms cold in Release.

**Interface additions** (every backend; null backend throws, fake backend implements): `ValidationFeature` bitmask (SYNCHRONIZATION,
GPU_ASSISTED, BEST_PRACTICES) and `InstanceDescription::validation_features` — Vulkan chains `VkValidationFeaturesEXT`, refuses them
without `enable_validation` (InvalidUsageError) and throws BackendCapabilityError when the layer lacks VK_EXT_validation_features; the
null backend refuses them. `QueryPool::reset(first, count)` (host reset; Vulkan `vkResetQueryPool`, checked against
`hostQueryReset`). `Recorder<Type>::narrow<Other>()`: a recorder of a narrower queue type continuing the same recording (a graphics
recorder handed to a compute pass), which does not end the recording when destroyed. Tests: `RecorderTest.NarrowedRecordersContinue…`,
`VulkanInstanceTest.ValidationFeaturesNeedTheValidation`, `BackendFactoryTest.TheNullBackendRefusesValidationFeatures`,
`VulkanSynchronizationValidationTest.AMissingBarrierIsReportedAsAHazard` (the layer's synchronization validation is on and catches a
missing barrier: what the graph's GPU tests rely on); the Vulkan test fixture gained a virtual `validation_features()`.

**Tests.** `gfx_render_graph_gpu_tests` (`tests/render_graph/gpu_test.cpp`, `gpu_test_frame.hpp`, shaders `words.comp`, `image.comp`,
`combine.vert/.frag`; every GPU, validation layers with synchronization validation, any message fails): a frame of host, asynchronous
transfer, asynchronous compute, compute with a history buffer, a mip chain made by compute and sampled by mip, a culled pass, a raster
pass sampling two mips and a transfer pass reading everything back, compared byte for byte with the same arithmetic on the CPU, frame
after frame — `EverySwitchCombinationGivesTheCpusResults` (the 32 combinations of culling, reordering, aliasing, split barriers and
concurrent sharing, async compute and transfer forced on and off), `ChunksRecordedByJobsGiveTheCpusResults` (4 threads, several
command buffers per batch, split barriers joined), `FramesInFlightWaitForTheFrameBeforeLastWithoutTheApplicationsPacing` (12 unpaced
frames), `PassesUsingWhatTheyDidNotDeclareAreRefused`, `TimingsNameEveryPassOnceItsFrameIsRead`,
`ResizesAndRenderScalesKeepTheResultsAndRebuildEachFrameInFlightOnItsTurn` (reference extents 64 × 48 → 40 × 30 → 64 × 48, then half
scale: areas, copied extents and pixels; 3 compilations, 6 slot builds). `gfx_render_graph_allocation_tests`: 8 warm-up and 60
counted frames allocate nothing on the calling thread, with jobs, and with split barriers and async queues on jobs (the counter is
proven by the first frame's allocations). `gfx_render_graph_benchmark` (below) with CTests `RenderGraphBenchmark.Smoke` and
`.Gate` (GFX_RUN_BENCHMARKS=1).

**Mutation check** (session scratchpad `rg_mutate_execution.py`): no barriers before passes, no waits between queues, events kept
across chunks, a frame slot reused without waiting, joined split barriers skipped — all 5 caught (the slot one only after the unpaced
test was added: paced frames hid it).

**Benchmark** (`benchmarks/render_graph`, `gfx_render_graph_benchmark [--frames N] [--passes N] [--device N] [--check-targets]`): a
200-pass frame like a renderer's (8 async uploads, 4 shadow cascades, G-buffer, 16 decals, async light culling, lighting, temporal
history, bloom 8 down / 7 up, a post chain, output), reference extent 2560 × 1440. Release, 200 frames: RTX 5060 declare 0.017 ms,
cold compile 0.43 ms, cached 0.028 ms; Intel UHD 0.018, 0.56, 0.032 ms. Targets (< 1 ms cold, < 0.05 ms cached) met on both, judged
in optimized builds only (`docs/PERFORMANCE.md` §14).

**Deviations.** Split barriers stay off by default (D5): R2's frames are too small to show a gain and the measurement needs the
renderer's frame — R14's performance pass decides. "Without stalls" is shown by construction and the slot-build counts (nothing waits
for the device; each slot is rebuilt when its own frame comes back), not by timing. The Mermaid/Graphviz dumps, the switches and the
statistics were built in R1; R2 added the execution statistics (frames executed, command buffers, submissions, transient and history
memory, slot builds, history remakes, joined split barriers).

**Test counts.** 2396 tests (20 new: render graph GPU tests 12 = 6 × 2 GPUs, allocation tests 2, the interface additions'
4, the benchmark's smoke run and gate). Debug: all passed (12 skipped: opt-in, Release-only and benchmark tests). Release: the full
run had 2394 (before the resize test was written): 2391 passed, 3 failed under the full parallel load — the new synchronization
validation test (the clang64 layer, Release's, words the hazard "READ_AFTER_WRITE hazard detected" where the ucrt64 layer names
`SYNC-HAZARD-READ-AFTER-WRITE`: the test now accepts both), `CompileLauncher.RetriesModuleWritesWhileTheOldFileIsHeld` and
`AssetAllocationTest.TheWholePipelineAllocatesNothingOnceWarm` (tests R2 does not touch; 3/3 alone each; the asset test counts
frames, not time, while other threads do the work it expects) —; then the resize test (2) and the render graph's 62 tests passed in
Release.

**Commit.** 0d94e7b, local `main` fast-forwarded to it.

### R3 — the examples (2026-12-24)

**Built.** `examples/render_graph` (`gfx_render_graph_examples`, links `gfx::render_graph`, `gfx::platform_graphics`, `gfx::camera`;
added by `examples/CMakeLists.txt` when those targets and the Vulkan backend exist). The program compiles its own modules:

- `render_graph_examples.scene` (`common/scene.cppm/.cpp`): plane, cube, sphere and torus meshes in two host-visible storage buffers
  (vertex pulling: six floats a vertex), the instances of one small scene (ground with a checker, seven pillars, a tumbling cube, a
  torus, a fast sphere, a ring of ten balls, a glowing sphere that is the bloom's source and the particles' emitter, and an
  ellipsoid of hot air past the surfaces), animated **by frame number** (1/60 s a frame: a frame is the same picture on every run), an
  orbit camera and three more views (top orthographic, side, chase) made with `gfx::camera` (reversed depth, +Y down), and
  `write_constants()`: 64 words a view (view-projection, last frame's, eye, light, right and up, sky, frame, size) then 48 words an
  instance. Options: dissolve (heat haze), four views, dusk (particles: a dark sky so emitted light shows).
- `render_graph_examples.image` (`common/image.cppm/.cpp`): RGBA images, a PNG encoder with stored deflate blocks (no zlib in the
  program), decoding through the platform library's stb_image, and **A32's metric**: each picture's linear channels blurred
  (Gaussian σ 1 px — the eye at a normal distance from a 480-pixel image), CIEDE2000 per pixel (mean, 99th percentile, largest), and
  mean SSIM of the encoded luma (σ 1.5 windows). Built in R3 to be reused by the renderer's image tests.
- `render_graph_examples.pipelines` (`common/pipelines.cppm/.cpp`): `ExamplePipelines::declare(graph, pipeline, frame)` declares one
  pipeline's passes and returns its output (R8G8B8A8_UNORM holding sRGB-encoded values, the reference extent). Shared passes: a host
  pass writing the frame's constants into a HOST_UPLOAD transient, the geometry imported read-only, a raster scene pass (HDR color,
  normal + eye distance, motion vectors, reversed D32 depth, relative sizes), compute post passes (sampled inputs, a storage output,
  workgroups of 8 × 8 over `scaled_extent()`), a bloom chain (thresholded 13-tap down into each mip of one texture, tent-filtered up
  added in place: `read_write` of a mip while the next is sampled). Pipelines, passes per frame (NVIDIA): pixel art 4, toon 4,
  cinematic 15, retro 5, heat haze 5 (a raster pass drawing the hot air's thickness into an R16 mask with the scene's depth read-only),
  particles 13 (4096 particles simulated by an **asynchronous compute** pass in a 128 KiB history buffer, drawn as additive billboards
  into the scene's color with `Load::keep()`, depth read-only: 3 submissions on the RTX 5060, 1 on the Intel GPU), multi view 10 (four
  scene passes at half size, four tonemaps into the quarters of one output, the last three `read_write`).
- 15 shaders (`gfx_add_shaders`, module `render_graph_examples.shaders`, include directory `shaders/include`: `examples.glsl`
  bindless declarations and helpers, `scene_push.glsl`, `post_push.glsl`).
- The program: `--headless` renders `--frames` (48) frames of each `--pipeline` (all) at `--size` (480 × 270), reads the last back
  through a transfer pass, writes `<output>/<pipeline>.png`, compares it with `<reference>/<pipeline>.png`; `--plain` (no
  reordering, aliasing or asynchronous queues) and `--split-barriers`; exit 1 on a validation error or a picture beyond the tolerance,
  77 when the device is missing. Without `--headless`: a window (SDL3 or GLFW, `--backend`), `WindowSwapchain` and `FrameTimeline`,
  the graph's reference extent following the swapchain's, the output blitted into the imported swapchain image (its acquisition and
  presentation semaphores on the import); keys 1–7 choose the pipeline, Left/Right step, the title shows the pipeline, the frame time
  and the passes; `--cycle N` steps every N frames.
- `tools/compress_png.py` (standard library): the references recompressed with filters and deflate (518 KB each → 4–320 KB; the
  retro picture's grain does not compress).
- `.vscode/launch.json`: "gfx: Render graph examples" (asks for the first pipeline and the GPU).

**Tests.** `RenderGraphExamples.<pipeline>.Device<0|1>` (14: every pipeline on both GPUs, validation layers with synchronization
validation, against `examples/render_graph/references/`, written on the RTX 5060) and `RenderGraphExamples.Window` (140 frames
cycling through every pipeline every 20 frames, validation). Tolerance `SCREENSHOT_TOLERANCE`: CIEDE2000 99th percentile ≤ 1.5,
SSIM ≥ 0.99. Measured between the two GPUs: largest 99th percentile 0.31 (multi view), lowest SSIM 0.9976; each GPU gives the same
bytes on every run, and the same bytes with `--plain` and with `--split-barriers` (checked on both GPUs, Release).
`Gpu/VulkanEveryDeviceTest.SampledReadsSeeStorageWritesAfterABarrier` (below).

**Found while looking at the pictures (fixed).**
- *Intel's Windows driver ignores the synchronization2 shader read bits.* On the Intel GPU the cinematic and particle pictures changed
  from run to run; the bloom alone showed workgroup-sized tiles missing the coarser levels. Synchronization validation was clean and
  the NVIDIA pictures never changed. Bisected by experiment: not aliasing (`--plain`), not the mip ranges (levels as separate
  textures), not layout transitions (every sampled read in GENERAL), not `coherent` images; a full global barrier before each pass
  fixed it, and among global barriers with the compute stage only, MEMORY_WRITE → MEMORY_READ|MEMORY_WRITE fixed it while
  SHADER_STORAGE_WRITE → SHADER_SAMPLED_READ|SHADER_STORAGE_READ|SHADER_STORAGE_WRITE did not. Then in the backend's barrier
  translation: the destination's VK_ACCESS_2_SHADER_SAMPLED_READ_BIT / VK_ACCESS_2_SHADER_STORAGE_READ_BIT replaced by
  VK_ACCESS_2_SHADER_READ_BIT (the specification defines it as their union, with shader binding table reads) fixed it; the write bit
  replaced alone did not. The driver does not invalidate the texture cache for those bits. **Fix** (Vulkan backend,
  `portable_shader_reads()` in `vulkan_commands.cpp`): every barrier names VK_ACCESS_2_SHADER_READ_BIT for shader reads — the same
  dependency by the specification, on every vendor. **Test** `Gpu/VulkanEveryDeviceTest.SampledReadsSeeStorageWritesAfterABarrier`
  (`tests/graphics/vulkan/synchronization_test.cpp`, shaders `storage_pattern.comp`, `sampled_copy.comp`; every GPU): 32 rounds of a
  storage-image write, a barrier, a sampled read into a buffer; without the fix it fails on the Intel GPU every run (round 1 reads round
  0's texels), passes on the RTX 5060. The render graph needed no change: its barriers were right. A first hypothesis (the graph's
  layout transition after a sampled read naming no source access) was tried in the compiler and dropped: it changed nothing.
- *A floating-point division on the GPU differs between vendors at exact multiples.* The pixel-art pass mapped output pixels to
  low-resolution texels with `pixel * low_size / size` in floats: the NVIDIA driver rounded the multiples of 4 down (approximate
  division), one column in four took another texel and dither (20 % of the pixels differed from the Intel GPU's). Now in integers.
- *Particles in exact arithmetic.* Births used `cos`, `sin` and `normalize` (results differ between GPUs); now a direction from two
  hashes with additions and multiplications only, `precise`: the same states on both GPUs.
- *Looks* (from the screenshots): the cinematic bloom took the whole lit ground (threshold 1.6 under a sun of 3) — threshold 3,
  strength 0.25; particles at full sun were a white cloud — dusk, smaller intensity; the dissolve was nearly complete at frame 48 — phase
  shifted; the heat haze was invisible — noise 40 cells across, strength 0.07; the toon ink swallowed small distant balls — depth edges
  on their far side only and normal edges as creases (1 − cos between neighbors), not a Sobel magnitude.

**Deviations.** The examples are one program with run-time selection rather than seven programs (the request's "windowed program with
run-time selection" is that program). References live in `examples/render_graph/references/`, not `tests/render_graph/references/`
(A32): they belong to the examples. The scene is procedural (no asset): the asset manager comes with the renderer (R4).

**Test counts.** 2413 tests (17 new: 14 screenshot tests, the window test, the regression test on 2 GPUs). The new tests pass in Debug
and Release, alone and in the full runs. Debug full run: 2411 passed, 2 failed under the full parallel load, both passing alone —
`Gpu/GpuXpbdWaterObstaclesTest.FencesLetThroughWhatTheirGapsAreWorth/Device0` (timeout, 300 s) and
`Gpu/GpuXpbdWaterMeasurementTest.AWideLakeCostsWhatMovesInIt/Device1`. Release full runs (four): every one had the same fence test
time out on the Intel GPU (300 s), and now and then one more load failure of a test that waits for an asset by a count of pumps while
other threads load it (`VirtualTextureTest.SidecarsCookVirtualTexturesIntoPacksReadByRanges`,
`AnimationBridgeTest.ReloadsReachTheLibraryBehindTheSameHandles`, `UiAtlasBridgeTest.AtlasesLoadThroughTheManagerIntoAFontLibrary`;
the pattern CLAUDE.md warns about), `CompileLauncher.RetriesModuleWritesWhileTheOldFileIsHeld`. **The fence test's timeouts are not
R3's**: a full Release run without the backend fix (an A/B with everything else equal) timed out the same way, and a full Release run
without R3's new tests too; alone it takes 46 s (Release) / 49 s (Debug), under the water tests' parallel load 131 s with the fix and
126 s without. Its average in R2's full runs was 130–163 s against a 300 s limit: the machine's full parallel load (20 min a run
today against 12 before) pushes it past. Not changed (a longer limit would only hide the load); recorded for R14's performance pass
on the test infrastructure.

### R4 — renderer foundations (2026-12-24)

**Built.** Target `gfx::renderer` (`source/renderer`, option `GFX_BUILD_RENDERER`, ON, needs `GFX_BUILD_RENDER_GRAPH` and
`GFX_BUILD_PHYSICS` — the camera module lives under `source/physics`). `gfx_require_decoupled` forbids the profiler, platform, UI,
physics, animation and asset targets; the import scan `RendererDecoupling.SourcesImportOnlyCoreGraphicsRenderGraphAndCamera` allows
gfx.core, the graphics modules, gfx.render_graph, gfx.camera and gfx.renderer. Modules:

- `gfx.renderer.enums`: `RendererSubsystem` {SCENE, VIEWS, FRAME, DEVICE} (`BACKEND_LIBRARY` "gfx::renderer"), `DebugView` {SHADED,
  BASE_COLOR, NORMALS, DEPTH, INSTANCES, TRIANGLES, BARYCENTRICS, CULLING_PHASE, HIERARCHICAL_DEPTH}, `CullingMode` {NONE, FRUSTUM,
  FRUSTUM_AND_OCCLUSION}, `InstanceFlag` {HIDDEN, NO_OCCLUSION_CULLING}, `RendererCounter` (six counters); capacities
  (`DEFAULT_MAXIMUM_INSTANCES` 65 536 …), record sizes in words (vertex 5, mesh 16, material 16, instance 32, view 96, draw 5, counters
  8), workgroups, `RENDERER_ORIGIN_GRID` 1024 m, `RENDERER_OCCLUSION_TEXELS` 2, `MAXIMUM_HIERARCHICAL_DEPTH_LEVELS` 16, the formats of
  every image (visibility R32G32_UINT, depth D32_SFLOAT, pyramid R32_SFLOAT, color and normal RGBA16F, base color and output RGBA8).
- `gfx.renderer.handles` (MeshHandle, MaterialHandle, InstanceHandle, ViewHandle; explicit instantiations, §6 defect 13),
  `gfx.renderer.errors` (InvalidUsageError / InvalidHandleError / BackendCapabilityError with the subsystem in the origin:
  "[gfx::renderer::SCENE]").
- `gfx.renderer:records`: `WorldPoint` (doubles; `relative_to`, `snapped`), `InstanceTransform` (double translation, rotation, scale
  per axis), the GPU records `GpuVertex` (float3 position, octahedral snorm16 normal, half2 UV), `GpuMesh` (ranges, bounding sphere
  about the box center, box), `GpuMaterial`, `GpuInstance` (3 × 4 model rows of this frame and the last relative to the origin, mesh,
  material, flags, largest scale), `GpuView` (96 words: view-projection of this frame and the last, planes, camera, sizes, levels,
  debug view, light, background, exposure, frame, flags, culling, instance slots), packing functions, `model_rows()` (doubles, each
  element rounded once), `hierarchical_depth_levels()` = bit_width(max(width, height)).
- `gfx.renderer:culling`: the CPU reference of the cull shader, operation by operation: `instance_sphere`, `frustum_margin` /
  `sphere_in_frustum`, `project_box` (eight corners; a corner at w ≤ `RENDERER_NEAR_W` makes the box never occluded),
  `occlusion_region` (the finest level whose region is at most 2 × 2 texels, Vulkan's floor mip sizes), `occluded()` over any texel
  source.
- `gfx.renderer:scene`: `Scene` (CPU only: no device), meshes (checked whole — every problem listed —, geometry in a vertex and an
  index pool by first fit with merging, uploaded within a per-frame budget and drawn only once whole), materials, instances (slots
  reused LIFO with generations; set_transform with `teleport`; flags; set_material), queries, and the renderer's side: `plan_geometry()`,
  `write_records()` (dirty slots written as (slot, record) entries; what does not fit waits for the next frame; a moved instance is
  uploaded again the frame after with last frame's place = its place, so motion vectors settle).
- `gfx.renderer:views`: `Renderer(Device&, RendererDescription)` (refuses a device without DRAW_INDIRECT_COUNT, MULTI_DRAW_INDIRECT,
  DRAW_INDIRECT_FIRST_INSTANCE, GEOMETRY_SHADER), views (`ViewDescription`: a `gfx::camera::CameraDescription` whose clip
  conventions the renderer replaces by depth [0, 1] reversed and +Y down, `camera_origin` for large worlds, extent, debug view,
  culling, preview light, background, exposure), `declare(RenderGraph&)`, `outputs(view)` (output, color, visibility, depth,
  pyramid, normal, base color, counters, visibility bits — graph handles of the frame), `counters(view, frame)` (read back),
  `origin()`, `view_constants()`, `statistics()`.
- 8 shaders (`gfx_add_shaders`, module `gfx.renderer.shaders`; include `gfx/renderer/scene.glsl`, directory in the cache variable
  `GFX_RENDERER_SHADER_INCLUDE_DIRECTORY`): `renderer_scatter.comp`, `renderer_prepare.comp`, `renderer_cull.comp` (mode 0 single
  pass, 1 first phase, 2 second phase), `renderer_depth_pyramid.comp`, `renderer_visibility.vert/.frag`, `renderer_resolve.comp`,
  `renderer_output.comp`.

**A frame** (every pass a graph pass on the graphics queue). Inputs: the persistent buffers imported (vertices, indices, mesh,
material and instance records, view constants); a host pass copies the frame's staging (records, constants, geometry) into
HOST_UPLOAD transients; the first frame zero-fills the record buffers (a transfer pass); a transfer pass copies pending geometry; a
compute scatter pass writes the (slot, record) entries (declared every frame: the plan stays cached). The frame's origin is the
first live view's camera snapped to the 1024 m grid; when it moves, every instance is uploaded again relative to it. Per view:
prepare (counters and this frame's visibility bits cleared) → cull first phase (instances visible last frame — a history buffer of
one bit per slot — that are in the frustum) → visibility pass (draw_indexed_indirect_count, one draw per instance, gl_InstanceIndex
from the first instance; writes instance + 1 and gl_PrimitiveID, depth GREATER, cull back faces) → depth pyramid (level 0 a copy of
depth, each level the minimum of the 2 × 2 texels it covers, three at an odd edge) → cull second phase (every live instance: frustum,
then the box against the pyramid; visible ones set their bit; those not visible last frame are drawn) → visibility pass again
(attachments kept) → resolve (barycentrics and their screen derivatives rebuilt from the three vertices; thin G-buffer; the SHADED
preview or a debug view into the color) → output (exposure, ACES fit for SHADED, sRGB encoding into RGBA8) → counters copied into a
read-back buffer (one per frame in flight, plus one). With CullingMode::FRUSTUM a single cull pass and draw; with NONE every live
instance is drawn.

**Tests** (`tests/renderer`).
- `gfx_renderer_tests` (14, CPU): handles and generations, meshes checked whole and the pool full, objects in use not removable,
  geometry planned in a 200-byte budget (4 frames, bytes and packing checked), last frame's place carried until it settles, teleports,
  hidden and removed records, uploads beyond the budget carried over, records of a scene 3 × 2^20 m away equal to those near the
  origin, freed geometry reused, a device without DRAW_INDIRECT_COUNT refused; octahedral normals (20 000 directions within 1e-4) and
  halves; sphere culling (behind, past the far plane, beside, straddling, scale, infinite far plane); occlusion regions (5 000 random
  boxes: at most 2 × 2 texels, covering the box); occlusion against nearer/farther walls and holes; the GLSL include's `#define`s
  against every C++ constant and the view's word offsets.
- `gfx_renderer_gpu_tests` (8 × 2 GPUs, validation layers with synchronization validation): culled frames (FRUSTUM,
  FRUSTUM_AND_OCCLUSION) equal frames drawing everything — visibility and output to the bit — over 16 frames of a moving camera and
  instance, with instances culled both ways; every instance's decision, the counters and the depth pyramid against the CPU reference
  (an odd extent, 237 × 133; decisions on an edge — flipped by a 1e-4 perturbation — excluded: under 5 %); the visibility buffer
  against rays through every pixel center (192 × 108, ≥ 99.5 % equal, the rest beside an edge); a scene 2^20 m away and a camera
  crossing a cell of the origin's grid give the same pictures as near the origin / a renderer that started there; instances removed
  and added (a freed slot reused) leave and appear at once, and the grid behind a removed wall appears in the same frame; three views
  rendered together equal one rendered alone; the first frame (no history) equals the third; every debug view against its reference
  picture (`tests/renderer/references/*.png`, written on the RTX 5060, A32's metric through the render graph examples' image module,
  tolerance 99th percentile ΔE ≤ 1.5, SSIM ≥ 0.99; the Intel GPU's pictures differ by at most 0.38 at the 99th percentile, SSIM ≥
  0.9997; the RTX 5060's equal the references to the bit in Debug and Release); a measurement of 10 000 instances.
- `gfx_renderer_allocation_tests` (1 × 2 GPUs): 60 steady frames (moving camera and instance, two views, counters read) after 8
  warm-up frames allocate nothing.
- Mutations (scratchpad `renderer_mutate.py`), each caught: over-eager occlusion (`nearest <= farthest + 0.002`), one row of the
  region, one column, a level too coarse, the pyramid without its odd edges, the origin moved without uploading the instances again,
  second-phase draws duplicated. The row mutation was **not caught at first**: every occluder of the test scene was uniform, so a
  wrong row never changed a decision; the wall now stands 0.6 m above the ground, the grid's front row peeks under it and its regions
  straddle the wall's edge.

**Found and fixed.**
- *The render graph allocated in every pass declaration*: `declare_access()` built the resource's label (`std::string`) for its error
  messages on every access, and names longer than a string's inline buffer (15 characters) allocated — 94 allocations a frame in the
  renderer's steady frames. R2's allocation test missed it: its names were short. Now the label is made only when an issue is
  reported; the graph's test frame has a resource named longer than the buffer (the graph's allocation test fails without the fix).
- *A view's counters could never be read in a normal loop*: the renderer kept one read-back buffer per frame in flight, so declaring
  frame N reused frame N − 2's — the only one the graph had waited for. Now one more.
- *Looks*: the DEPTH view showed every distance in a narrow band of grays (log of distance over near plane ÷ 14): now 1 m (white) to
  128 m (black) on a logarithmic scale, even steps after the sRGB encoding; the CULLING_PHASE picture showed one phase only (a still
  camera): the test adds an instance in the last frame, drawn by the second phase.

**Deviations.**
1. *GPU records described by hand.* A25 asks for record layouts described once in C++ and generated as GLSL; R4's records are C++
   structs with static_asserted sizes and a GLSL include whose `#define`s a test compares with the C++ constants and offsets. The
   asset manager's `GpuRecordLayout` (gfx.assets.core) cannot be used: the renderer must not depend on the asset manager. R5's
   material table (A25) moves that machinery to core (it uses only the standard library) and generates the renderer's records with it.
2. *No frame timeline.* A20 says the application passes a frame timeline: the renderer declares passes on the application's render
   graph, which paces frames itself (R2), so it needs none.
3. *Preview materials and light.* Materials hold base color, emissive, metallic, roughness; the SHADED view uses one directional light
   and an ambient term (`PreviewLight`). The material table, the metallic-roughness shading and the lights are R5's.
4. *Meshes in memory.* The scene takes vertices and indices from the application; loading through the asset manager (MeshAsset,
   MaterialAsset) is the bridge of R13.
5. *gl_PrimitiveID needs geometry shaders* in Vulkan (the PrimitiveId capability of fragment shaders); both GPUs here have them. A
   device without them is refused for now; a barycentric-extension path is left for a later phase if a target needs it.

**Measurements** (`Gpu/RendererTest.AFieldOfTenThousandInstancesIsMeasured`, Release, validation layers on — they cost the CPU, not
the GPU's passes; 10 000 cubes, spheres and tori, 3.4 million triangles, rows of walls with gaps, 1920 × 1080 from 3 m above the
ground). 564 instances show in the picture; the culled view draws 1196 (conservative: boxes, regions of 2 × 2 texels), culls 2273 by
the frustum and 6531 by occlusion, and its picture equals the reference view's (every instance drawn) to the bit. GPU times per
frame (RTX 5060 / Intel UHD): visibility 0.081 / 0.67 ms against 0.57 / 3.90 ms drawing everything; both cull passes 0.018 / 0.15
ms; depth pyramid 0.09 / 0.43 ms (level 0's copy 0.036 / 0.23); resolve 0.084 / 1.08 ms; output 0.035 / 0.48 ms. The resolve and
output are per pixel (2 million): the Intel GPU's bandwidth.

**Test counts.** 2448 tests (35 new: 14 CPU, 9 × 2 GPU, 1 × 2 allocation, the decoupling scan). Debug full run: 2447 passed; the
one failure is `Gpu/GpuXpbdWaterObstaclesTest.FencesLetThroughWhatTheirGapsAreWorth/Device0` timing out under the full load, as
in R3. Release full run: 2446 passed; the same fence timeout and `GlfwEventsTest.KeysCarryThePhysicalKeyTheSymbolAndTheModifiers`
(seen failing under load before: W1's log); both pass alone, three times each. The renderer's tests pass on both GPUs in both
builds; the measurement test's scene was changed after the full runs (its first scene put the test scene's wall in front of the
field) and passes again in both builds.

### R5 — materials, shading, lights (2026-12-25)

**Built.**

- *GPU records described once (A25; R4's deviation 1 closed).* The asset manager's record machinery moved to core:
  `gfx.core.gpu_records` (`GpuRecordField`, `GpuRecordLayout`, `read_gpu_field` / `write_gpu_field` with a component index,
  `gpu_record_glsl(records, word_macro)`), `GpuFieldType` in core's enums with FLOAT_2 and FLOAT_4 added; gfx.assets.core re-exports
  it (its GLSL wrapper names `GFX_ASSET_WORD`). The renderer's records (`gfx.renderer.records`, in a small target
  `gfx_renderer_records` holding the enums and the records, so that the build-time tool links without the renderer) are C++ structs
  with a `records::*` layout each whose offsets are checked against `offsetof`; the tool `gfx_renderer_shader_records` writes
  `gfx/renderer/records.glsl` at build time (per field `GFX_<RECORD>_<FIELD>_WORD`, shifts and bits, `_WORDS`, loaders); cache
  variables `GFX_RENDERER_RECORDS_GLSL`, `GFX_RENDERER_SHADER_INCLUDE_DIRECTORIES`, `GFX_RENDERER_SHADER_DEPENDENCIES`
  (`gfx_add_shaders` DEPENDS on it).
- *Records.* Vertex 6 words: position, octahedral snorm16 normal, half UV, and the **tangent** as octahedral snorm15 × 2 with its
  sign in bit 31; the scene generates tangents when a mesh has none (per triangle from the UV gradients, Lengyel, angle-weighted
  per vertex, Gram-Schmidt against the normal; the bitangent points toward decreasing v, glTF's convention). Material 64 words:
  shading model (bits 0–7), alpha mode (8–15) and double-sided (bit 16) in one word; base color, emissive × strength, metallic,
  roughness, normal scale, occlusion strength, alpha cutoff, F0 = min(((ior − 1)/(ior + 1))² · specular color, 1) · specular factor
  and F90 = specular factor (KHR_materials_ior and _specular resolved on the CPU); five texture slots of 8 words (bindless image and
  sampler, the KHR_texture_transform rows u' = cos·sx·u + sin·sy·v + ox, v' = −sin·sx·u + cos·sy·v + oy). Light 24 words. View 128
  words (exposure, ambient radiance, background, cluster planes).
- *Materials.* `MaterialDescription` (STANDARD or UNLIT, SOLID or MASK — BLEND refused until R12 —, double-sided, the factors, ior,
  specular factor and color, five `MaterialTexture` {SampledImageIndex, SamplerIndex, TextureTransform}), checked whole. Four draw
  lists and four visibility pipelines: (masked × 2 + double-sided); the cull shader appends each instance to its material's list;
  the masked fragment shader samples the base color's opacity (through the transform) and discards below the cutoff; double-sided
  pipelines cull nothing.
- *Lights.* `LightDescription` in physical units: DIRECTIONAL (lux, angular radius), POINT and SPOT (candela; sphere radius; glTF's
  spot scale/offset), TUBE, RECTANGLE, DISK (nits). A range of 0 is derived: where the peak falls to `RENDERER_LIGHT_CUTOFF` 0.05
  lux, sqrt(peak / cutoff) + the light's extent; a windowed inverse-square falloff (Karis) ends it there. **IES** profiles
  (`read_ies_profile()`: LM-63-1995/2002, type C, every symmetry — 0°, 0–90°, 0–180°, full —, TILT=NONE or INCLUDE (read, then ignored), TILT=<file> refused; `IesError` lists the line
  and problem) resampled into 64 × 32 tables (vertical × horizontal, peak 1) in a storage buffer, sampled bilinearly in the shader;
  a light uses its profile once the table is uploaded within the geometry budget (`NO_IES_PROFILE` until then). Point and spot lights
  of a radius use Karis's representative point with the widened lobe's normalization; tubes the sphere's representative point about the segment's point nearest the
  reflected ray; rectangles and disks the point of the surface nearest the reflected ray's crossing; their diffuse term sums sample
  points (tube 8, rectangle and disk 4 × 4, disks by Shirley–Chiu's concentric map), each with its own cosines and 1/d².
- *Clusters.* 16 × 9 × 24 froxels, depth sliced logarithmically from `cluster_near` (at least 1 cm) to 1000 m; a compute pass per
  view (`renderer_lights.comp`, one workgroup per cluster) tests every light's range sphere against the froxel's box (from the inverse
  view-projection, in the origin's frame) and writes the lights in slot order by a workgroup prefix scan, 64 at a time, up to 128 per
  cluster (the overflow counted: `CLUSTER_OVERFLOWS`); one more list (index CLUSTER_COUNT) holds the directional lights.
- *Shading (A24).* GGX, height-correlated Smith visibility, Fresnel–Schlick with F90; the DFG table (32 × 32 RGBA16F: scale and
  bias of the split sum, 1024 Hammersley samples) computed on the GPU by the first frame (`renderer_dfg.comp`) and read bilinearly by
  hand; multiple-scattering compensation 1 + F0 (1/(A + B) − 1) (Fdez-Agüera); diffuse = Lambert × (1 − specular albedo); specular
  anti-aliasing (Tokuyoshi–Kaplanyan) from the normal's screen derivatives in the resolve. The CPU reference
  (`gfx.renderer:shading`: ggx, smith, hammersley, dfg, energy_compensation, antialiased_roughness, channel_lobes, distance_falloff,
  spot falloff…) does the same operations; the shading tests mirror the GLSL on the CPU.
- *Classification (A25).* The resolve writes a G-buffer (normal + roughness RGBA16F, base color + metallic RGBA8, emissive +
  occlusion RGBA16F, specular F0 + F90 RGBA16F) and the debug views, and lists each 8 × 8 tile under every shading model its pixels
  use (counters BACKGROUND/UNLIT/STANDARD_TILES; the tile buffer's header holds {count, 1, 1} per model = indirect dispatch
  arguments). `renderer_shade.comp` runs once per model by an indirect dispatch, three pipelines specialized by constant 0 (the
  model): positions rebuilt from depth through the inverse view-projection; uniform ambient (`ViewDescription::ambient`, until R6's
  sky), the directional list, then the cluster's lights, then emission; BACKGROUND writes the view's background.
- *Debug views* added: ROUGHNESS, METALLIC, EMISSIVE, OCCLUSION, SHADING_MODEL, LIGHT_COUNT (a heat map of each pixel's cluster
  list). `ViewOutputs` gains emissive, specular, tiles, clusters and dfg; `ViewCounters` the tiles per model, cluster lights and
  overflows, the lists' draws; `Renderer::exposure_from_ev100()`.
- *MaterialAsset version 2* (docs/asset-formats.md "Cooked materials"): 768 bytes; the version-1 record, the extensions used
  (`MaterialExtension`), the values of KHR_materials_ior, _specular, _clearcoat, _sheen, _transmission, _volume, _anisotropy,
  _iridescence and _dispersion (each its default when unused), twelve more texture slots (`MaterialTexture` SPECULAR …
  IRIDESCENCE_THICKNESS), each slot's KHR_texture_transform; version 1 is still read. The glTF importer (1.1) reads every extension
  cgltf parses and KHR_texture_transform (its texCoord replacing the view's); the scene cooker cooks the specular and sheen colors as
  color textures, the clearcoat normals as a normal map.

**Found and fixed: `ImageCreationOption::ALIASED` meant the wrong thing in the Vulkan backend.** It was translated to
`VK_IMAGE_CREATE_ALIAS_BIT`, whose meaning (Vulkan §12.9, "memory aliasing") is the opposite of what the render graph wants: two
images with that flag, identical creation parameters and bound to the same memory are *the same image* (shared contents and
layout). The graph's transients that reuse memory at other times are different images, each starting UNDEFINED; with the flag, the
drivers may track one layout for both. The renderer's allocation test (an occlusion-culled view followed by a frustum view, whose
transients alias each other's memory) reported VUID-vkCmdDraw-None-09600 (an image expected in GENERAL found in UNDEFINED or
SHADER_READ_ONLY) on both GPUs. ALIASED now creates the image with no flag (Vulkan allows any images to share memory; the barriers
from UNDEFINED are the graph's), and the enumerator's documentation says so. Tests: `Gpu/RendererTest.ViewsOfEveryCullingModeShareAFrame`
(three views with every culling mode in one renderer equal each rendered alone, byte for byte; fails on the RTX 5060 with the old
flag) and `Gpu/VulkanEveryDeviceSynchronizationTest.ImagesReusingMemoryAtOtherTimesKeepTheirOwnLayouts` (two ALIASED images in one
memory used in turn — written, read and written, sampled, copied — over six rounds recorded twice; contents checked). The second
does not reproduce the defect with the old flag (four command sequences tried: the drivers here did not merge those two images'
layouts); it guards the contract, and the renderer test guards the defect.

**Deviations.**
1. *glTF sample materials.* The phase's tests name image tests of glTF sample materials; the renderer reads no assets until R13's
   bridge (A20). The image tests use procedural scenes (spheres sweeping metallic × roughness, every light kind, cutouts, textures
   with transforms) against reference pictures; the glTF material extensions are tested at the asset level (import and cook).
2. *Area lights approximated.* A26 names rectangle, disk and tube lights; they are shaded with representative points (specular) and
   sample points (diffuse), not linearly transformed cosines: an LTC table is a texture set to measure against (R14). Far away each
   equals a point light of its intensity within 0.3 % (test).
3. *IES tables in a storage buffer*, not 1D/2D textures (A26): bilinear by hand, no sampler, one buffer for every profile.
4. *Intermediate metalness is not exactly energy-conserving.* The white furnace is exact (to 5e-4) for metallic 0 and 1; between them
   the F0 mix (Filament's) is the usual approximation.
5. *Virtual-texture references in material slots* (A25) come with R9; version 2's slots name regular textures.
6. *Extended lobes* (clearcoat, sheen, anisotropy, transmission, volume, iridescence, dispersion) are carried by the asset format and
   the importer but not shaded: R12 (extended materials). The renderer's material shades ior and specular only.
7. *Tangents are not MikkTSpace* bit for bit: per-triangle gradients, angle-weighted. Normal maps baked by MikkTSpace tools differ
   slightly at seams; the asset bridge (R13) can carry the source's tangents.

**Tests.**
- `gfx_core_tests` + 2 (`GpuRecordsTest`: two- and four-float vectors cover their words, overlaps refused; the GLSL reads vectors
  through the macro it is given).
- `gfx_renderer_tests` 24 (+ 10): `ShadingTest` — GGX integrates to one over projected half vectors (every roughness); smooth
  surfaces reflect Schlick's Fresnel alone (the DFG table's limits); the DFG table holds the specular lobe's integral (against a
  direct integration over the hemisphere); a white furnace on the CPU (dielectric and metal, every roughness and view: 1); lights fall
  off as their units say (1/d² and the range window, spot cones, dielectric reflectance from the ior, specular anti-aliasing,
  the scene's automatic range). `IesProfileTest` — a profile read with its symmetry
  (a quadrant mirrored into the other three; the table the GPU reads against the profile); damaged profiles refused with their line. `SceneMaterialTest` —
  tangents generated from the texture coordinates (direction and sign); materials checked whole and packed with their texture
  transforms (every field through `read_gpu_field` and the records' layout); lights checked whole, their ranges derived, their
  profile named once its table is uploaded. The include test now reads the generated `records.glsl`: every field's word, shift and
  bits against the C++ layouts, every new enumerator and constant.
- `gfx_renderer_gpu_tests` (+ 9 × 2 GPUs, synchronization validation on): `LightingTest` — the DFG table against the CPU's
  integration (largest difference 9.8e-4 on the Intel GPU, 3.9e-3 on the RTX 5060 at the grazing column: its sqrt and division
  differ; bound 1.5e-3 + 5e-3 × value); every light reaching a pixel is in its cluster's list (CPU froxels in double precision; 6090
  lights listed, 181 033 pixel–light pairs checked; pixels on a slice boundary skipped); every pixel is shaded as the CPU shades its
  G-buffer (172 800 values, every one within 1 %, largest relative difference 0.0010; bound: 99.9 % within 0.5 %); a white furnace
  on the GPU reflects what it receives (largest difference from 1: 4.9e-4, bound 2e-3); area lights far away shine as point lights
  of the same intensity (tube, rectangle, disk within 0.3 %, sphere exact; bound 1 %); tiles are listed for every shading model
  their pixels use (each tile's models against the pixels'); masked materials cut holes, double-sided ones show their backs, textures
  follow their transforms (6272 holes and 6272 opaque texels against the CPU's checker, 12 548 transformed texels, 378 back pixels
  with flipped normals); the material and light pictures match their references (`materials.png`, `lights.png`; and `cutouts.png`).
  `RendererTest.ViewsOfEveryCullingModeShareAFrame` (above). Reference pictures added: cutouts, emissive, light_count, lights,
  materials, metallic, occlusion, roughness, shading_model; `shaded.png` made again (the preview light became a sun and a lamp).
- `gfx_vulkan_tests` + 2 (`ImagesReusingMemoryAtOtherTimesKeepTheirOwnLayouts` × 2 GPUs).
- `gfx_asset_import_tests` + 2: `MaterialAssetTest.ExtensionsAndTextureTransformsRoundTripAndVersionOneIsStillRead` (every factor
  and transform distinct; version 1 = the first 128 bytes with version 1; damage: an unknown extension, ior below 1, a non-finite
  factor or transform, a slot past the dependencies), `SceneImportTest.MaterialExtensionsAndTextureTransformsAreReadAndCooked` (a
  glTF material using every extension and KHR_texture_transform with its texCoord, imported and cooked: factors, transforms, the
  textures' classes).
- Mutations (scratchpad `r5_mutate.py`, `r5_asset_mutate.py`), each caught: no energy compensation (white furnace: 0.14 off),
  masked fragments kept, the texture rotation transposed (GPU texels and the CPU's packed rows), clusters missing lights near their
  edges, cluster lists off by one, DFG entries off their texel centers, the cluster lights not shaded, version 2's extra slots at
  version 1's offsets, KHR_texture_transform's texCoord ignored. A DFG integrated over 1025 samples instead of 1024 (0.1 %) is
  below the DFG test's resolution, which the RTX 5060's own difference from the CPU sets (0.4 % at the grazing column). The shading
  test now also requires that cluster lights give a fifth of their light to at least 1000 pixels (1561 on both GPUs), so that the
  comparison keeps its meaning if the scene changes. *A finding about the method*: gtest prints `[  PASSED  ] 0 tests.` when every
  selected test failed, so a mutation script must recognize "no test selected" by `Running 0 tests`, not by that line.

**Measurements** (`Gpu/RendererTest.AFieldOfTenThousandInstancesIsMeasured`, Release, validation layers on; R4's field of 10 000
instances at 1920 × 1080, lit by a sun and a lamp). GPU times per frame (RTX 5060 / Intel UHD): light clusters 0.036 / 0.13 ms;
resolve 0.164 / 2.27 ms (R4: 0.084 / 1.08 — it now samples textures, writes four G-buffer images and classifies tiles); shade
0.082 / 1.04 ms (one dispatch per shading model); output 0.035 / 0.39 ms; the culled view's visibility 0.075 / 0.69 ms as in R4.
The Intel GPU stays bandwidth-bound in the per-pixel passes (2 million pixels, four 64-bit images written by the resolve).

**Test counts.** 2482 tests (34 new: 2 core, 10 renderer CPU, 9 × 2 renderer GPU, 1 × 2 Vulkan, 2 asset import). Debug full run:
2480 passed; the failures were the file-read lint (`AssetMigration.SourcesOpenFilesOnlyThroughTheAssetManager`: the new build-time
tool `gfx_renderer_shader_records` writes `records.glsl`; `renderer/tools/` is now on the lint's allow-list with its reason) and
`Gpu/GpuXpbdWaterObstaclesTest.FencesLetThroughWhatTheirGapsAreWorth/Device0` timing out under the full load, as in R3 and R4.
Release full run: 2481 passed, the same fence timeout. Both pass alone afterwards (the fence test 51.9 s on the Intel GPU, 46.9 s on
the RTX 5060).

### R6 — the sky, image-based lighting, reflection probes (2026-12-25)

**Built.**

- *Atmosphere (A27).* `gfx.renderer:atmosphere`: `AtmosphereDescription` (Hillaire 2020's parameters, Earth's by default: Rayleigh,
  Mie scattering and absorption, their scale heights, the Mie phase's g, an ozone layer, the ground's albedo; coefficients per km)
  and `sun_direction(latitude, day of year, solar hour)` (Spencer's declination, the hour angle; y up, x east, z south) for time of
  day. The CPU reference, operation by operation as `gfx/renderer/atmosphere.glsl`: the medium at an altitude, distances to the
  spheres, Bruneton's transmittance parameterization, Hillaire's multiple-scattering transfer Ψ (64 directions, the ground lit by the
  sun), Rayleigh and Cornette–Shanks phases, scattered light along a ray in midpoint steps with Hillaire's energy-conserving segment
  integration, the sky-view table's nonlinear parameterization (rows crowded at the horizon), the aerial perspective's quadratic
  slices, the environment's radiance (the air's light; below the horizon the ground lit by the sun through the air above it, dimmed
  by the air between). Units: km and per km; the planet's center lies `bottom_radius` below the world's origin (y = 0 is sea level);
  the camera is kept 1 m above the ground (`RENDERER_PLANET_RADIUS_OFFSET`).
- *Tables.* Renderer-owned, RGBA16F, entry i at unit coordinate i/(n − 1), read bilinearly by hand: transmittance 256 × 64 (40
  steps) and multiple scattering 32 × 32, computed again only when the atmosphere's physical parameters change; per view a sky-view
  table 192 × 108 (32 steps; the camera's frame: up +y, the sun in the x-y plane) and an aerial perspective volume 32 × 32 × 32 to
  32 km (slice k at depth 32 km · ((k + 1)/32)²; each column marched once, two steps between slices; rgb the air's light per unit
  of sun illuminance, a the mean transmittance; the lookup fades to nothing at depth 0). `renderer_atmosphere.comp`, five modes.
- *Sky (`SkyDescription`, `Scene::set_sky`).* Off by default (the R5 ambient and background stay). Physical or constant (a uniform
  environment radiance); the sun is a scene's directional light (its intensity = illuminance **above** the atmosphere, its angular
  radius the disk's); sun disk, aerial perspective and an environment intensity can be switched. The sun's light reaching a surface
  is dimmed by the transmittance from the surface to the sun (0 behind the planet); the background is the sky-view table × the sun's
  illuminance plus the disk (its illuminance over its solid angle, dimmed); aerial perspective is laid over STANDARD and UNLIT pixels
  of every user view: color × transmittance + air light × sun illuminance.
- *Image-based lighting.* The environment around the first user view's camera is captured into a cube (64², seven levels, RGBA16F,
  six layers of a 2D array: `environment_radiance` per texel × the sun's illuminance), its levels made by 2 × 2 averaging (one pass
  per level), prefiltered for GGX into a specular cube (six levels, roughness level/5, 128 Hammersley samples each read at the source
  level matching its solid angle, Karis's split sum; level 0, roughness 0, a copy of the source) and projected on nine spherical harmonics (level 2, one workgroup of 256,
  reductions in shared memory, the cosine lobe's factors π, 2π/3, π/4 folded in); all again only when the atmosphere record or the
  camera's planet position changes. Shading with a sky: diffuse = SH irradiance/π × diffuse color × occlusion; specular = the
  reflected environment × the specular albedo (the DFG split sum) × Lagarde's specular occlusion; both × environment intensity.
  `gfx.renderer:environment` is the CPU reference (cube directions and texel solid angles with Vulkan's face conventions, the cube's
  bilinear reads, averaging, the prefilter, the harmonics).
- *Reflection probes (`ReflectionProbeDescription`, `add/update/recapture/remove_reflection_probe`).* A probe is captured by six
  internal views of the renderer (90°, 128², frustum culling, near 5 cm; slots after the user views, `GPU_VIEW_CAPTURE`: no aerial
  perspective, no probes, one sky-view table shared by the six faces), one probe per frame (the oldest request first), only while the sky is on and a user view exists; the six
  colors are stored mirrored into a cube array (a camera's picture is the mirror of a cube face), averaged into eight levels and
  prefiltered into six. Shading blends the captured probes in slot order, each taking its influence-box weight (rising over
  `blend_distance`) of what is left, the sky the rest; each probe is read toward where the reflected ray leaves its parallax box.
  Probes light reflections only (the diffuse light stays the sky's harmonics).
- *Debug views* added: AERIAL_PERSPECTIVE (the air's light × exposure), IRRADIANCE, REFLECTIONS (× exposure), REFLECTION_PROBES (each
  probe's color by weight). Records: `GpuAtmosphere` (64 words), `GpuReflectionProbe` (32 words), GpuView's `planet_camera` and
  `reflection_probes`, generated into `records.glsl` with 29 more constants. Accessors: `transmittance_table()`,
  `multiple_scattering_table()`, `environment_cube()`, `specular_cube()`, `irradiance_buffer()`, `reflection_probe_cubes()`;
  `ViewOutputs::sky_view`/`aerial_perspective`; statistics of tables, environment and probe captures.

**The render graph keeps several plans** (A10 extended). The renderer's frames change topology whenever a probe is captured or the
environment captured again (a sun moving, a camera moving); with one cached plan, each change compiled again and — worse — rebuilt
the frame slots' transients (new heaps and images), and frames that alternate (a probe every few frames) did both every frame (the
renderer's sky allocation test: 1550 allocations a frame). Now `RenderGraphDescription::cached_plans` (`DEFAULT_GRAPH_CACHED_PLANS`
4, at least 1): compiled plans are kept by topology key, the least recently used replaced, and switching to a cached one swaps
vectors (nothing allocated; `RenderGraphStatistics::plan_switches`); a compilation that fails leaves the cache and the frame's plan
as they were. Each frame slot keeps one set of transients per cached plan, all placed in the slot's heaps — a plan's j-th heap of a
class (images or buffers, memory types) is the slot's j-th heap of that class, made or remade as large as the largest plan needs —
so memory is the largest plan's, not the sum; a set placed in a heap that was remade larger is made again when its plan comes back
(heap generations). Images of different plans in one heap never meet in time (one plan per frame; a frame's first access of a
transient starts from UNDEFINED).

**Found and fixed: the resolve's barycentrics divided by each corner's clip w** (R4). A triangle with a corner on the camera's
plane (w = 0) — a mesh vertex on a line through the camera, exactly what the axis-aligned probe captures meet on a floor grid —
gave ∞, then NaN normals. Without a sky nothing showed it (`max(NaN, x)` returns x in the shading), with the sky's irradiance it was
NaN. The barycentrics are now Olano and Greer's homogeneous form: each corner's weight is the pixel's homogeneous point dotted with
the cross product of the two other corners' (x, y, w), normalized by their sum — perspective-correct, no division by a corner's w.
Test `Gpu/SkyGpuTest.TrianglesWithCornersOnTheCamerasPlaneResolve`.

**Found and fixed: the orthographic flag** was overwritten by the history flag in the view's constants (`flags =` instead of
`|=`); orthographic views shaded with perspective view vectors.

**Found: a GCC module defect.** A `std::optional<std::uint32_t>` member in `RendererStatistics` (partition `gfx.renderer:views`) made
the partition's module file unreadable for importers ("failed to read compiled module cluster 6: Bad file data"), as §6 defects 10,
13 and 16 do; it is now a `bool` and an index. Not minimized.

**Deviations.**
1. *No render-graph cube views.* The graph's views are 2D arrays; cubes are six layers of a 2D array read by hand
   (`environment.glsl`: face and coordinates from the direction, bilinear within a face, clamped at its edges, linear between
   levels) — no seamless filtering across faces; the prefilter's sample spread hides the seams at rough levels.
2. *One environment, the first user view's.* Every view shades with the environment captured around the first view's camera.
3. *Probes light reflections only, are captured only with the sky on, and one per frame.*
4. *The ground below the horizon is the planet's surface lit by the sun alone* (no sky light on it), in the background and the
   environment alike; a scene usually covers it.
5. *Probe parallax by boxes only* (no spheres), and no probe depth: what a probe saw from its center is reprojected on its box.
6. *Volumetric fog and clouds* (A27) are not built: R12 (volumetrics).

**Tests.**
- `gfx_renderer_tests` + 11 (`sky_test.cpp`): `SkyTest` — the sun rises in the east and culminates over the equator at the
  equinox, a vertical column transmits what its optical depth's closed form says, the tables' parameterizations round trip, the sky
  is blue at noon and red at sunset, the air between the camera and a surface grows with distance; `EnvironmentTest` — cube
  directions and solid angles cover the sphere (4π), a uniform environment prefilters and irradiates to its closed forms, a sky over
  a ground irradiates as the clamped cosine says (π up, 0 down, π/2 sideways), smooth reflections see the environment and rough ones
  its average; `SkySceneTest` — the sky and its sun are checked, probes are queued for capture and recorded relative to the origin.
- `gfx_renderer_gpu_tests` + 8 × 2 GPUs (`sky_gpu_test.cpp`, synchronization validation on): the atmosphere's tables and a view's
  sky-view table and aerial perspective against the CPU (largest relative differences: transmittance 1.4e-3, multiple scattering
  1.5e-3, sky view 3.1e-3, aerial perspective light 9.5e-3 and transmittance 6.8e-4 absolute) and kept while nothing changes; the
  environment's seven levels, six prefiltered levels and harmonics against the CPU run on the GPU's own level 0 (largest relative
  differences 1.6e-3, 8.5e-4, 1.0e-3, 2.4e-7); a white furnace under a constant environment (28 196 pixels, largest difference from
  1: 4.9e-4); reflection probes captured from six views (every judged texel of the cube, 52 792, shows what the ray from the probe
  meets in the room) and read with parallax (5580 floor pixels reflect the wall the ray meets, every one reflects the sky without
  parallax); triangles with corners on the camera's plane; a day's pictures (sunrise, noon, sunset, from 10 km) and the environment's
  debug views against references (Intel against the RTX 5060's references: 99th percentile ΔE ≤ 0.33, SSIM ≥ 0.9998); the sky's
  passes measured. `EveryDebugViewMatchesItsReferencePicture` covers the four new views (black without a sky).
- `gfx_renderer_allocation_tests` + 1 × 2: steady frames under a sky whose sun moves every frame, a probe captured every fourth frame.
- Mutations (scratchpad `r6_mutate.py`, 16, each built and run against the tests named): barycentrics divided by the corners' w,
  transmittance in half the steps, multiple scattering left out, the sky view without the ground, levels from one texel, the
  prefilter's roughness a level off, irradiance band 1 weighed as band 2, probe faces stored unmirrored, parallax ignored, aerial
  perspective not applied, the sun not dimmed by the air, plans never taken from the cache, one transient set per frame slot, sets
  kept in heaps remade larger, heaps not shared between plans, a failed compilation losing the frame's plan. The first run caught 13;
  the three others led to stronger tests: the probe room's walls are now two-colored (a mirrored face swaps a wall's halves, which
  single-colored walls hid), a picture of the far ground from 300 m (`sky_haze`, a dark ground: a bright one hid the air's light
  within the pictures' tolerance) and the cache test checking the plan after a refused frame. All 16 are caught.

**Measurements** (`Gpu/SkyGpuTest.TheSkysPassesAreMeasured`, Release, validation off; the test scene at 1920 × 1080 under a sky whose
sun moves every frame — so the environment is captured, averaged, prefiltered and projected every frame — and a probe captured every
frame, the worst case). GPU times per frame (Intel UHD / RTX 5060): the six capture faces 2.27 / 0.40 ms (light clusters 0.73 / 0.16,
shading 0.38 / 0.08, the shared sky view 0.35 / 0.03), the probe's prefilter 2.21 / 0.15 ms; the environment's capture 0.38 / 0.04,
prefilter 0.62 / 0.06, harmonics 0.06 / 0.02 ms; per view: sky view 0.34 / 0.03, aerial perspective 0.07 / 0.02 ms; the whole frame
18.7 / 1.76 ms. A sun standing still and no capture leave only the view's sky view and aerial perspective. Three optimizations came
from the first measurement: the prefiltered level 0 (roughness 0, three quarters of a cube's texels) copies the source instead of
taking 128 samples that fall within the texel (probe prefilter 8.50 → 2.21 ms, environment 2.19 → 0.62 ms on the Intel GPU; the CPU
reference does the same); the six faces of a probe share one sky-view table (it depends on the place and the sun, not on the view's
direction: 2.03 → 0.35 ms); the aerial perspective's columns are marched once, slice after slice, two steps between slices, where each
slice had been integrated from the camera in 2(k + 1) steps (0.96 → 0.07 ms, 0.28 → 0.02 ms; the CPU reference marches the same way
and agrees with 256-step integrations within 0.2 %). *Found while measuring*: the measurement first read no picture, so the graph culled
the view's shading, sky and output — a test of the renderer's passes must use its output. *The shading's cost* (a temporary experiment,
the same scene): no sky 3.78 / 0.28 ms, the sky's environment lighting and background + 2.2 / 0.18 ms, a probe + 0.4 / 0.04 ms, aerial
perspective + 0.17 / 0.01 ms. The environment lookups are manual trilinear reads of cube faces (eight fetches and the face's
coordinates), and the harmonics and the probes' records are read per pixel; hardware-filtered lookups (a sampler over the 2D arrays,
at the cost of the 8-bit filter weights the CPU comparisons would have to allow) are left to R14's performance work.
- `gfx_render_graph_tests` + 1: plans cached by topology (switching, the least recently used replaced with two kept, every change
  compiled with one kept, a refused frame leaving the cache as it was, `cached_plans` 0 refused). `gfx_render_graph_gpu_tests` + 1 ×
  2: frames alternating between three topologies twice — each compiled once, no slot build in the second round, transient memory
  twice the largest plan's heaps, every frame's read-back right. `gfx_render_graph_allocation_tests` + 1 × 2: alternating frames
  allocate nothing after the warm-up. `ResizesAndRenderScales…` now expects the first reference extent's return to take its cached
  plan (2 compilations, 4 slot builds, 1 plan switch, where a single cached plan compiled 3 and built 6). The render graph benchmark's
  cold compilations alternate two topologies: with several plans kept they became cache hits (`RenderGraphBenchmark.Smoke` failed in
  the full runs), so they run on a graph keeping one plan, and a third measurement times switching between two cached plans (Release:
  0.031 ms RTX 5060, 0.033 ms Intel, under the 0.05 ms target; PERFORMANCE.md §14). `gfx_render_graph_allocation_tests`'s replaced
  `operator new` is now `[[gnu::noinline]]` too (GCC -O3 saw malloc and the deleting operator together: -Wmismatched-new-delete).

**Test counts.** 2516 tests (34 new: renderer CPU 11, renderer GPU 8 × 2, renderer allocation 1 × 2, render graph CPU 1, GPU 1 × 2,
allocation 1 × 2). Full runs, Debug and Release: 2514 passed in each; the two failures were the render graph benchmark (fixed as
above; passes in both builds) and `Gpu/GpuXpbdWaterObstaclesTest.FencesLetThroughWhatTheirGapsAreWorth/Device0`, which has timed out
under the full load in every run since R3 and passes alone (50 s Debug, 48 s Release).

### R7 — shadows: cascades, contact shadows, virtual shadow maps (2026-12-25)

Built in two commits (A28): **R7a** cascaded shadow maps and contact shadows (e46d59b), **R7b** virtual shadow maps.

**Built (R7a).**

- *One shadowed light.* `LightDescription::shadow` (`LightShadow`: enabled, method, cascades, resolution, distance, split blend,
  depth and normal biases in texels, filter radius, cascade blend, contact shadows and their length, the virtual map's levels and
  radius) on a directional light; the scene checks it whole (one shadowed light, directional, ranges, biases + filter within a
  texel budget) and names every problem. `InstanceFlag::CASTS_NO_SHADOW` leaves an instance out of every shadow map (it still
  receives).
- *Cascades* (`gfx.renderer:shadowing`, CPU only, tested alone). The first user view's frustum up to `distance` is split by Zhang's
  practical scheme (`split_blend` between uniform and logarithmic); each slice gets the smallest sphere around it (its center along
  the view's axis where the slice's two planes' circles are equally far, clamped to the far plane), grown by the filter's and the
  biases' texels, and its center snapped to the light's texel grid (no shimmer as the camera moves). Each cascade is an internal view
  slot (after the user and capture views) with an orthographic, reversed-depth projection along the light; the culling of R4
  (frustum only; `GPU_VIEW_SHADOW` skips CASTS_NO_SHADOW instances) feeds depth-only draws (four lists: solid/masked × single/double
  sided; masked ones alpha-test in `renderer_shadow_masked.frag`) with **depth clamp** (casters between the light and the sphere are
  kept at the near plane) and a slope-scaled bias (`RENDERER_SHADOW_SLOPE_BIAS`), one layer each of a D32 array.
- *Reading.* The shading moves the point toward the light by `depth_bias` texels of its cascade and along its normal by
  `normal_bias` texels, picks the first cascade whose sphere holds the point with room for the
  filter, and compares it at a 4 × 4 grid of hardware comparisons (`RENDERER_SHADOW_FILTER_TAPS`, spacing from `filter_radius`) with a
  GREATER_OR_EQUAL comparison sampler; over the last `cascade_blend` of a cascade's radius it fades into the next.
- *Contact shadows* (`contact_length` 0.25 m): `RENDERER_CONTACT_SHADOW_STEPS` 16 steps along the ray toward the light, projected
  into the view and compared with its depth; a step counts as blocked when it is behind the depth by more than the pixel's own depth
  slope (no self-shadowing on slopes) and less than `RENDERER_CONTACT_SHADOW_THICKNESS` steps (thin objects do not cast long
  shadows).
- *Debug views* SHADOW_CASCADES (a color per cascade, darkened in shadow) and SHADOW_FACTOR. The renderer now needs
  `DeviceFeature::DEPTH_CLAMP`.

**Built (R7b): virtual shadow maps** (`LightShadow::method = ShadowMethod::VIRTUAL`).

- *The clipmap.* `virtual_levels` levels (default 8, at most `RENDERER_MAXIMUM_VIRTUAL_LEVELS` 12); level l covers a square of half
  extent `virtual_radius` · 2^l (default 4 m: the coarsest 512 m) on the light's plane in 128 × 128 pages of 128² texels (16384²
  virtual texels). The light's basis: right, down (= −up, so texel rows grow downward like the pages' layout) and toward the light. Each
  level's window is centered on the first user view's camera, snapped to its page grid (`first_page` = round(camera / page) − 64, in
  integers: any distance from the origin), and its pages live in a **toroidal** page table (slot = (first page + page) mod 128): a
  window that scrolls keeps the pages it still covers. Depth: each level's range is centered on the camera along the light, snapped to
  the level's radius, ± (4 radii + 64 m); it moves (and only that level resets) when the camera moves more than two radii along the
  light; depth clamp keeps casters beyond it.
- *The page table* (persistent storage buffer, 4 words an entry, 12 × 128² entries): physical page (16 bits), MAPPED, RENDER, DIRTY,
  REQUESTED, the world page it holds (x, y: a stale page is told by its place, not by a frame count) and the last frame it was needed.
  *The pool*: one D32 texture of 4096² = 32 × 32 = 1024 physical pages, made at the first virtual frame. *The state buffer*: counts,
  the free stack, this frame's requests and render list, the counters (`VirtualShadowCounter`), the clears' indirect draw, per level a
  16 × 16 mask of 8 × 8-page blocks with something to draw.
- *A frame.* Every view's geometry half runs first (culling, visibility, resolve: `declare()` now declares all views' geometry, then
  the shadows, then all views' shading). (1) **Marking** (`renderer_virtual_mark.comp`, per view): each pixel finds its level — the
  first whose texel is at least the pixel's footprint (the distance to the neighbor pixel's point at the same depth), then the first
  from there whose window holds the point with room for the filter and the biases — and flags the pages under its filter's corners at
  that level and the next (the shading's fallback and the levels' blend), storing the frame. (2) **Pages**
  (`renderer_virtual_pages.comp`, one pass, five steps separated by in-pass barriers): *begin* clears the frame's counts and masks (a
  reset puts every physical page back on the free stack); *invalidate*: each instance sphere that changed (`Scene::caster_changes()`:
  moved, added or removed casters, their old and new spheres) flags the mapped pages its disk (a texel wider) covers in every level
  DIRTY; *update* (an invocation per entry): pages whose level reset, whose window scrolled past them, that nothing needed for
  `RENDERER_VIRTUAL_RETAIN_FRAMES` 30 frames, that are dirty and not needed, or not needed while the pool ran short last frame give
  their physical page back; dirty needed pages are queued to be drawn again; needed pages without a physical page are queued for one;
  *allocate* pops physical pages off the stack for the requests (the rest overflow: counted, and the pool counts as short next frame);
  *finish* sets the free count, the counters and the clears' draw. (3) **Culling** (`renderer_virtual_cull.comp`, per level ×
  instance): the instance's sphere's rectangle of pages, narrowed by the blocks' masks, becomes one draw description (an indirect
  draw whose instance count is the rectangle's pages; firstInstance = description << 14). (4) **Drawing**: one raster pass into the
  pool (kept): the pages drawn this frame are cleared by quads at depth 0 (ALWAYS), then the four lists' pipelines draw each
  description's pages; the vertex shader (`renderer_virtual_shadow.vert`) maps the triangle into the page's physical place and clips
  it to the page with four clip distances (`DeviceFeature::SHADER_CLIP_DISTANCE`, automatic in Vulkan). Pages already drawn are not
  drawn again. (5) The counters are copied to a host buffer per frame in flight (`Renderer::virtual_shadow_counters(frame)`).
- *Reading.* The shading finds the pixel's level as the marking did, moves the point by the biases in that level's texels, and reads
  each of the 4 × 4 taps through the page table (its local coordinates clamped half a texel inside the page: a bilinear comparison
  never reads the neighboring physical page); when a tap's page has no physical page, the next coarser level is tried (pages are
  requested at both). Debug views: SHADOW_CASCADES shows the level (the cascades' four colors, then hues a golden-ratio turn apart),
  SHADOW_PAGES a color per virtual page (red where drawn this frame).
- *Resets.* Every level resets on the first virtual frame, a change of the light's direction, levels or radius, and when the
  scene's mesh or material records were uploaded (`CasterChanges::everything`: meshes and materials change what instances draw, which
  no sphere bounds), or more than 1024 casters changed in a frame. A frame drawing no virtual map marks the state stale: the next one
  starts with a reset.
- API: `ShadowMethod`, `VirtualShadowCounter`, `VirtualShadowCounters`, `Renderer::virtual_shadow_counters()`,
  `virtual_shadow_constants()`, `virtual_shadow_level_constants()`, `Scene::caster_changes()`; records `GpuVirtualShadow`,
  `GpuVirtualShadowLevel` (16 words each, generated into `records.glsl`); statistics `virtual_shadow_levels`, `_invalidations`,
  `_reset`, `_resets`, `_level_resets`.

**Found and fixed while testing R7b.**
- *A pool kept undefined on its first frame.* The render graph refused the first frame (READ_BEFORE_WRITE: an imported texture in
  state UNDEFINED kept with `Load::keep()`): the first frame now clears the pool.
- *Level tints too alike to tell apart.* Levels past the fourth were tinted with hashed pastel colors, which the comparison of
  the levels' view with the CPU could not tell apart reliably; they are now saturated hues a golden-ratio turn apart.
- *The pages view's colors depended on which physical page a virtual page got* (the free stack's order differs run to run when
  requests race): it now colors by the virtual page.
- *The analytic judge (R7a's test helper) missed points beside a sphere*: a ray starting inside the grown sphere and leaving it
  counted as a miss, so a point within the margin of a sphere could be judged "certainly lit". Found when the caching test's slab
  cut into the sphere (contact shadow within a texel of it); a start inside now counts as a hit (stricter: fewer points judged lit).
  The cascade tests pass with it.

**Deviations.**
1. *One shadowed light, directional only*; cascades and the virtual map's windows are fitted to the first user view (other views
   read what they cover; capture views read the first view's cascades).
2. *Eviction* is by retention (30 frames unneeded) and by the pool running short (then every unneeded page goes), not a full
   least-recently-used order; a frame needing more pages than the pool holds draws what fits and counts the rest
   (`overflowed_pages`); those pixels fall back to a coarser level, or are lit beyond the last.
3. *Uploading mesh or material records resets every level* (no finer invalidation): adding content redraws the map.
4. *A clipmap whose coarsest texel is finer than the pixels' footprints* asks for pages at the coarsest level's density (the
   level choice keeps the last level for any footprint): with too few levels for a scene's distances the pool overflows. The
   defaults (8 levels from 4 m: 6.25 cm texels at 512 m) cover a 1080p view to about 100 m of depth.
5. *No static/dynamic page split* (Unreal keeps static casters' pages and redraws moving ones over them): a moving instance redraws
   the pages under it with everything in them. The measured cost is small (below).
6. *The pool is an atlas of pages in one D32 texture* (not sparse residency): the asset manager's measurements (AM6.3: sparse binds
   cost 16–120 µs a page) and the renderer's need to clear and draw pages in one pass favored it.
7. *State in views.cpp.* The shadows' CPU side lives in the renderer's views unit (as the sky's does), not in a partition of its own.
8. *The shadow references of `EveryDebugViewMatchesItsReferencePicture` are trivial* (the test scene casts no shadow: gray); the
   shadow tests have their own pictures.

**Tests.**
- `gfx_renderer_tests` (R7a): `ShadowTest` — splits blend uniform and logarithmic ones, each slice's sphere holds its slice and is
  as small as any centered on the axis, light bases are right-handed and orthonormal, cascades stay on the texel grid as the camera
  moves (and keep the filter's margin), the cascades' depth planes hold the sphere and leave the light's side open;
  `ShadowSceneTest.OneDirectionalLightCastsShadowsWithCheckedSettings` (every problem named, both methods); `RendererDeviceTest`
  checks that DEPTH_CLAMP and SHADER_CLIP_DISTANCE are required.
- `gfx_renderer_gpu_tests` (`shadow_gpu_test.cpp`, synchronization validation on, both GPUs):
  - R7a: `ShadowsFallWhereAnalyticOccludersPutThem` (three suns down to 15° above the horizon; every upward-facing pixel judged:
    fully shadowed where its ray toward the light passes through a box, sphere or cutout deeper than K = 5 texels of its cascade,
    fully lit where it misses by as much; the cascade shown = the one the CPU picks; instances casting no shadow and transparent
    cutouts cast none), `ContactShadowsDarkenWhatTheMapCannotResolve`, pictures (`shadows_shaded`, `shadows_cascades`), measurements.
  - R7b: `VirtualShadowsFallWhereAnalyticOccludersPutThem` (the same scene and suns, ten levels; the level the CPU picks from the
    levels' records = the level the debug view shows, judged at K = 5 texels of it; no page or draw overflows; pictures
    `virtual_shadows_shaded`, `_levels`, `_pages`), `VirtualPagesAreDrawnOnceAndAgainOnlyUnderWhatChanged` (steady frames draw,
    free and invalidate no page; the hovering box moved and grown into a 4 m slab: the invalidated pages are at least every page the
    last frame certainly needed under the two spheres' disks — computed on the CPU from the pixels and the levels' records as the
    shaders compute them — and at most every page under the disks, fewer than half the mapped pages are drawn, and the shadows are
    right with the slab at its new place; a 3 m camera move draws only newly needed pages; a move by the coarsest level's window
    along the light's right — every level wraps around, each slot now standing for a place a whole number of windows away — draws
    every page the new place needs and shows none of the old place's shadows on its empty ground; a mesh added resets every level),
    `VirtualLevelsFollowTheCameraAlongTheLight` (twelve levels from 1 m and a box floating 400 m up along the light, beyond level 6's
    depth range: its depth must be clamped; the camera moves 145 m toward the light — no window scrolls, the seven levels up to 64 m
    reset alone, level 6 recentred 128 m along the light — and back, where level 6 keeps that range: its pages, drawn with the old
    range, were given back and are drawn again; 77 804 pixels judged right in it), `VirtualLevelsMeetWhereTheirWindowsEnd` (a 0.77° view from 30
    m onto ground 163 to 178 m away: 44 110 pixels read a coarser level than their footprint asks, 1577 lie within twice the filter's
    room of their level's window edge; every pixel's level = the CPU's, boxes' shadows judged).
  - `EveryDebugViewMatchesItsReferencePicture` covers SHADOW_CASCADES, SHADOW_FACTOR and SHADOW_PAGES.
- `gfx_renderer_allocation_tests`: steady frames with cascades (R7a, under the sky test) and with a virtual shadow map while the
  camera scrolls, an instance moves (its pages invalidated and drawn every frame) and a probe is captured every fourth frame
  (`SteadyFramesWithAVirtualShadowMapAllocateNothing`): 0 allocations.
- Mutations: R7a (scratchpad `r7_mutate.py`, 12) — receivers biased away from the light, cascades read up to their edge, contact
  shadows left out or without the pixel's slope, instances casting no shadow casting one, masked texels below their cutoff casting,
  casters' depth not clamped, cascades fitted without the filter's margin, the comparison reversed, no slope-scaled bias, cascade
  centers not snapped, slice spheres centered between the planes; all caught, again after R7b's changes. R7b (scratchpad
  `r7b_mutate.py`, 14): moved instances invalidating nothing, invalidation disks half as wide, scrolled windows keeping their pages,
  levels whose depth range moved keeping their pages, pages drawn again without being cleared, dirty needed pages not drawn again,
  casters not clipped to their page, taps reading across their page's edge, levels read up to their window's edge, levels chosen
  one finer, no invalidation spheres sent, virtual casters' depth not clamped, virtual pages without the slope-scaled bias, depth
  ranges never moving. The first run caught 8 of 12; the misses led to stronger tests: the moved box grown into a slab whose disks
  cross page boundaries and an exact CPU lower bound of the invalidated pages; the camera moved by a whole window (a 3 m move never
  reaches a wrapped slot); the camera moved along the light (moving it up also scrolled the windows, which freed the pages first) with
  warm-up frames (the new instances' settling invalidated every page the view needed); the narrow view for window edges; the floating
  box for depth clamping. All 14 are caught.

**Measurements** (`Gpu/ShadowGpuTest.TheShadowPassesAreMeasured`, Release, validation off; the test scene with a field
of 400 boxes at 1920 × 1080; GPU time per frame, Intel UHD / RTX 5060). Shading: no shadows 10.1 / 0.81 ms; cascades read by one
comparison 18.1 / 1.48, by the 4 × 4 filter 25.8 / 2.46, with contact shadows 43.1 / 2.82; the virtual map by the filter 31.6 /
1.84–2.50 (the RTX's clocks move it from run to run). Shadow maps: four 2048² cascades 4.3–4.4 / 0.63–0.93 ms (each culled in 0.01–0.03
ms, drawn in 0.04–1.3 ms); the virtual map, steady (192 of the pool's 1024 pages hold the view, none drawn) 4.11 / 0.32 ms, and with an
instance moving every frame (4 pages drawn, 721 draws) 4.49 / 0.42 ms: marking 3.75 / 0.26, the page table 0.17 / 0.04, culling 0.15 /
0.03, drawing 0.42 / 0.09. On the RTX 5060 the cached map costs a third of the cascades and gives finer texels near the camera. On the
Intel GPU the marking pass dominates (each pixel finds its level and flags the pages under its filter's corners with atomics), the 16
comparisons a pixel cost 15.7 ms with cascades and 21.5 ms through the page table, and contact shadows (16 depth reads a pixel) 17 ms.
Left to R14's performance work: marking per tile of pixels (one request per distinct page, subgroup ballots), one page-table read per
pixel when its taps share a page, fewer taps or half-resolution contact shadows on small GPUs.

**Test counts.** 2538 tests (22 new in R7: renderer CPU 6 (R7a), renderer GPU 3 × 2 (R7a) and 4 × 2 (R7b), renderer allocation
1 × 2 (R7b)). Full runs: Debug 2538/2538 (898 s); Release 2537/2538 — `Gpu/GpuXpbdWaterObstaclesTest.FencesLetThroughWhatTheirGapsAreWorth/Device0`
timed out under the full load, as in every run since R3, and passes alone (49 s).

### R8 — virtualized geometry in the renderer (built 2026-12-26)

**Test counts.** 2571 tests (33 new in R8: mostly `gfx_renderer_geometry_gpu_tests`, 12 cases on both GPUs, and
`gfx_renderer_geometry_allocation_tests`, steady frames without shadows, with cascades and with a virtual shadow map on both GPUs;
then the asset library's cone test and the render graph's completed-frame test). Full runs: Debug 2570/2571 — `Gpu/GpuXpbdWaterObstaclesTest.FencesLetThroughWhatTheirGapsAreWorth/Device0`
timed out under the full load (as in every run since R3) and passes alone (55 s); Release 2571/2571. Commits: R8a 0e3df62; R8b–R8d in
the phase's second commit.

**Where the clusters come from (decision).** The renderer may not depend on the asset library (§1), whose format (GGEO heads, the
GeometryPageProvider's page table and pool) the hierarchy traversal reads. Options: (a) the renderer's shaders include
`gfx/assets/geometry.glsl` — breaks the decoupling; (b) **the renderer defines a `VirtualGeometrySource` interface whose passes,
declared into the renderer's graph, write the renderer's own cluster candidate records; the bridge `gfx::renderer_assets` (started
now, its geometry part; meshes, materials and textures follow in R13) implements it over a GeometryPageProvider** — the renderer
culls, draws and shades clusters from its own records only; (c) the renderer keeps its own copy of every resident page — twice the
memory and the uploads. Taken: (b).

**Plan.** R8a: virtualized meshes, candidates, one selection per user view, the renderer's cluster culling (frustum, backface cone,
two-phase occlusion), vertex pulling, the resolve from the pool with implicit tangents, debug views; GGEO version 2 with backface
cones; the bridge's GPU traversal and feedback. R8b: clusters in cascades and virtual shadow maps. R8c: mesh shaders where offered,
the software rasterizer for tiny triangles. R8d: ray-tracing proxies.

#### R8a as built

- **GGEO version 2** (assets): `GeometryCluster::cone` in the word version 1 reserved — meshoptimizer's `meshopt_computeClusterBounds`
  cone, axis and cutoff as signed 8-bit values (`gfx_cluster_lod_cone()` in cluster_lod.cpp); 0 = no cone. `validate_geometry()`
  checks every triangle of a coned cluster faces within its cone; `parse()` refuses cones in a version-1 head (version 1 is still
  read). The sidecar settings text names the format version, so derived-data caches recook geometry. Test
  `GeometryCookTest.ClustersCarryBackfaceConesHoldingEveryTriangle` (a negated cone is found; version 1 with cones refused).
- **Renderer records**: `GpuMesh::flags` (bits 0–7 `GPU_MESH_VIRTUALIZED`, bits 8–31 the geometry's mesh) and
  `virtualized_geometry` in the two words R4 reserved; `GpuGeometryCluster` (12 words: instance, vertex buffer, vertices and
  triangles words, packed counts — triangles 9 bits, vertices 9, stride 4, has-normal, has-UV, level 8 —, cone, identity, phase,
  sphere in the mesh's space), described once and generated into `gfx/renderer/records.glsl` like the others. Counters 32 words
  (`RENDERER_LIST_COUNTERS` 24): `GEOMETRY_CANDIDATES`, `_FRUSTUM_CULLED`, `_BACKFACE_CULLED`, `_OCCLUSION_CULLED`, `_FIRST_PHASE`,
  `_SECOND_PHASE`, `_TRIANGLES`. Debug views `GEOMETRY_CLUSTERS` (a color per cluster, meshes darker) and `GEOMETRY_LEVELS` (green
  to red by level, meshes gray). `RendererSubsystem::GEOMETRY`.
- **Scene**: `Scene::add_virtualized_mesh(VirtualizedMeshDescription{geometry, mesh, bounds})` — a mesh record without vertices;
  instances reference it like any mesh (the instance culling draws nothing for it: no indices). `SceneStatistics::virtualized_meshes`.
- **Views**: `ViewDescription::geometry_pixel_error` (default `DEFAULT_GEOMETRY_PIXEL_ERROR` 1); `RendererDescription::
  maximum_geometry_candidates` (2^17) and `cluster_triangles` (128: the vertex count drawn per cluster instance);
  `Renderer::set_virtual_geometry_source()`. Per user view with virtualized meshes: a clear pass (candidates, four draw lists × two
  phases, the retry list), the source's selection (`VirtualGeometrySelection`: constants, instances, meshes, candidates, view word,
  slots, capacity, lod_scale = cot(fovy/2) × height / 2 / pixel error — **orthographic views count as cot 1**, a deviation —, near
  distance, frame), an arguments pass, cluster culling phase 1 (`renderer_geometry_cull.comp`: frustum by the sphere × the instance's
  largest scale; backface cone tested in the mesh's space with the camera brought in by the model's inverse — exact for any affine
  map of positive determinant —, not for double-sided materials; occlusion against **last frame's** hierarchical depth through last
  frame's model and view-projection, hidden clusters into the retry list; no previous pyramid → every testable cluster retried), the
  instances' phase 1, the visibility pass (instance draws, then per list a non-indexed instanced draw: an instance per cluster, a vertex
  per corner of the largest cluster, corners past the cluster's triangles degenerate), the depth pyramid into a graph history
  (`… depth pyramid`), phase 2 (instances, then retried clusters against this frame's pyramid), the second visibility pass. The
  visibility buffer's first word is (candidate | `RENDERER_VISIBILITY_GEOMETRY_BIT`) + 1, the second gl_PrimitiveID (the triangle in
  the cluster). The resolve reads the cluster's triangle from the pool (positions, octahedral normals, half-float UVs) with an
  **implicit per-triangle tangent** (Lengyel, bitangent sign by the scene's generated-tangent convention); the shade pass maps
  cluster pixels to their instance.
- **Bridge `gfx::renderer_assets`** (source/renderer/assets, option `GFX_BUILD_RENDERER_ASSETS`, built when gfx::assets_graphics is;
  gfx_require_decoupled; the renderer's import scan excludes it): `GeometryPageSource : VirtualGeometrySource` over a
  GeometryPageProvider + GraphicsGpuSink. add/remove_geometry, `mesh_description(geometry, mesh)`, `update(RenderGraph&)` (waits for
  the frame that last read the page-table copy this update rewrites — `RenderGraph::wait_for_frame()`, new —, hands the provider
  the feedback of frames `RenderGraph::completed_frame()` (new) says finished, updates the provider), `declare_selection()`:
  `geometry_selection.comp` (includes the asset manager's and the renderer's GLSL) — clear, roots of every live virtualized
  instance, a pass per hierarchy level over three rotating node lists (read, written, cleared), then the groups: pages wanted
  reported once a frame through the page table's marks, the clusters of the cut (`gfx/assets/geometry.glsl`'s decisions, the CPU's
  operation for operation) written as candidates. Feedback buffers per frame (+1), copied after each view's selection into a host
  buffer, read when finished. Pass names formatted into stack buffers (the graph copies them): no allocation.
- **Fixed while testing**: second-phase cluster draws started at the first phase's entries (their first instance is now the list's
  start plus the first phase's count, set by the second phase's pass); the bridge's passes declared read-modify-write accesses with
  `write()`, which this graph treats as discarding — the clear pass was culled and nothing was selected (now `read_write()`); **found
  by a mutation the tests first missed**: a hierarchy level whose node list is empty dispatched no workgroup, so its first invocation
  never cleared the stale list and two levels later the stale nodes were walked again (43 of 93 clusters drawn twice once the
  hierarchy had six levels) — a cleared list now dispatches one workgroup; the cut test uses a torus whose hierarchy has at least five
  levels, the culling test raises the camera every other pair of frames so that both phases draw into one list.
- **Mutations** (scratchpad r8_mutate.py, 12): clusters of pages not resident drawn; pages not reported; stale node lists not
  cleared; empty levels dispatching nothing; the camera not brought into the geometry's space; levels not recorded; the frustum
  sphere shrunk; backface cones reversed; double-sided materials cone-culled; second-phase draws starting at the first phase's
  entries; retried clusters dropped; triangles past a cluster's count drawn — all caught.
- **Tests**: `gfx_renderer_geometry_gpu_tests` (both GPUs, synchronization validation): `TheSelectionIsTheCpusCutForEachFramesResidency`
  (three instances, a pool of half the pages, the camera swinging: every frame the candidates are exactly the CPU's
  `select_geometry_clusters()` for the frame's page-table copy, instance by instance, and the counter agrees),
  `ACameraInsideAClosedSurfaceSeesNoHoleWhilePagesStream` (inside a double-sided torus's tube, a pool of a third of the pages: no
  background pixel in any frame), `CulledClustersShowWhatUnculledClustersShowAndTheCountersCountTheDropped` (same frames, culling on
  and off: same cluster colors and depths; frustum, backface and occlusion counters non-zero; every candidate drawn or dropped once),
  `StreamedGeometryMatchesItsReferencePictures` (references `virtual_geometry_shaded`, `virtual_geometry_levels`);
  `gfx_renderer_geometry_allocation_tests` (60 steady frames, pages streaming: 0 allocations); `RenderGraphGpuTest.
  TheCompletedFrameFollowsTheGpuAndWaitsReachIt`; references for the two new debug views.

#### R8b as built

- **Who casts the shadows (decision).** Options: (a) a selection per shadow view (each cascade, each virtual level) — a GPU traversal
  per view, feedback from views nobody sees, and a cascade's lod scale has no meaning (orthographic, no pixel error); (b) **the first
  view's candidates** — its cut, not culled to its frustum (§E R8a), so the casters out of its view are there, at the level of
  detail its camera chose; (c) the coarsest resident level everywhere — shadows from far coarser surfaces than the view draws. Taken:
  (b): shadows show what the view draws, and nothing is traversed again.
- **Order**: the shadow maps are now declared after every view's geometry (`Renderer::declare`): the cascades read the first view's
  candidates. Nothing in a view's geometry half read the shadow map; the shading half still follows.
- **Cascades**: per cascade, two passes on `renderer_geometry_cull.comp` — its lists cleared with the dispatch over the candidates (two
  dispatches writing different buffers), then mode 2 with `FRUSTUM | BACKFACE | SHARED` (new flag: the candidates are another
  view's: the clear leaves their count, the culling writes no phase word); instances with `CASTS_NO_SHADOW` skipped in shadow views;
  the backface cone's orthographic branch tests along the light. Drawn by `shadow_geometry_pipelines` (the cluster vertex shader, the
  masked fragment shader for masked lists, depth clamp and slope bias as the instances').
- **Virtual shadow maps**: `renderer_virtual_geometry_cull.comp` after the instances' culling — mode 0 clears the four lists' counts
  (`RENDERER_GEOMETRY_DRAW_HEADER_WORDS` 16 before the draws) and writes the dispatch (a level and candidate an invocation), mode 1
  takes the pages under the cluster's sphere (a texel wider) on the level's window, narrowed to the blocks drawn this frame, and writes
  one non-indexed draw over them (an instance per page, its first instance naming the draw's description: candidate, level, first
  page, pages across); `renderer_virtual_geometry.vert` maps each vertex into its page of the pool as `renderer_virtual_shadow.vert`
  does. Draws past `RENDERER_VIRTUAL_LIST_DRAWS` a list are counted as overflowed (the instances' counter).
- **Deviation (recorded)**: a cached virtual page keeps the clusters it was drawn with — when the first view's cut becomes finer (pages
  streamed in) or coarser, the shadows of pages drawn earlier keep the old level of detail until something invalidates them (moved
  casters, retention, a reset). Invalidating pages when a cut changes would need the cut's change per cluster on the GPU; left to
  R14's performance pass if it shows.
- **Tests**: `VirtualizedCastersShadowAsTheirMeshesDo` (both GPUs): toruses as ordinary meshes in one renderer and as virtualized
  geometry (every page resident, the finest level) in another, cascades then a virtual shadow map — the shadow factors differ in 0–3
  of ~4 500 shadowed pixels (allowed 1 %), the torus casting no shadow casts none, the scaled one's reach scales; references
  `virtual_geometry_shadows_cascades`, `virtual_geometry_shadows_virtual`; the allocation test now runs without shadows, with cascades
  and with a virtual shadow map (0 allocations in 60 steady frames each, pages streaming).
- **Mutations** (scratchpad `r8_mutate.py`): 9 — cascades or virtual shadow maps drawing no cluster, the cascades clearing the first
  view's candidates, `CASTS_NO_SHADOW` ignored in cascades and in virtual shadow maps, the cascades' backface cones reversed along the
  light, a cluster's virtual draw over one page only — caught; the reach unscaled by the instance and triangles past a cluster's count
  in the virtual vertex shader — not caught (the first retried with a stretched torus and retaken references). **Not observable
  here (recorded)**: (1) the virtual culling's reach unscaled by the instance's largest scale: at the test's 240 × 135 views the map
  picks levels whose pages are meters across, and a third stretched sphere still lands in the same pages; (2) the virtual vertex shader
  drawing past a cluster's triangle count: those junk triangles of the cluster's own vertices fall inside its own shadow. Neither
  changes a picture the tests can take; both are kept as written (the reach's scale is the instances' rule).

#### R8c as built

- **Software rasterizer (decision).** Options for clusters a few pixels across: (a) the hardware — pixel quads and small triangles
  waste most of its work; (b) **a compute rasterizer** writing a per-view raster buffer merged into the visibility buffer; (c) a
  rasterizer that also writes the hardware's depth buffer directly — storage writes to depth images are not portable. Taken: (b). The
  cluster culling (`renderer_geometry_cull.comp`, flag `SOFTWARE`, user views only) hands a kept cluster of a solid material whose box
  spans at most `RendererDescription::software_rasterization_pixels` (default `DEFAULT_SOFTWARE_RASTERIZATION_PIXELS` 32) each way,
  wholly in front of the camera, to the software list (at most `RENDERER_MAXIMUM_SOFTWARE_CLUSTERS` 65 535 a view and candidates
  below 2^24 — the payload holds candidate << 8 | triangle; past either, the hardware draws it). After both phases, the software
  rasterizer's passes on the view's **raster buffer** (two words a pixel of its extent — payload, depth bits — then a word per 8 × 8
  tile): `renderer_geometry_raster.comp` mode 0 keeps each pixel's nearest depth with `atomicMax` and marks its tile (the tile's
  first pixel appends it to the frame's tile list, a draw's instances), mode 1 the largest payload among fragments at that depth (or
  one pass of 64-bit `atomicMax` of depth << 32 | payload, `renderer_geometry_raster_wide.comp`, when the device enabled
  `SHADER_INTEGER64_ATOMICS` and `wide_software_rasterization`): both keep the same fragment, deterministically; then the merge
  (`renderer_geometry_merge.vert/.frag`) draws a quad per listed tile (one indirect draw) writing covered pixels' visibility and
  `gl_FragDepth` through the depth test (GREATER), and **clears every pixel it reads and each tile's mark**.
- **The raster buffer kept (decision, from the measurements).** The first version cleared a transient raster buffer and merged the
  whole screen every frame: at 1920 × 1080 the clear took 1.29 ms and the merge 0.49 ms on the Intel GPU (0.024 + 0.019 ms on the
  RTX 5060), more than the software rasterizer saved. Options: (a) **a buffer the renderer keeps per view (made for its extent,
  cleared once, imported each frame), kept zero by the merge, which visits only the tiles drawn** — no full-screen pass; (b) the
  clear and merge restricted to the software clusters' screen boxes — boxes overlap, and the merge still needs the list; (c) the
  software rasterizer off by default — leaves the hardware's small-triangle waste. Taken: (a). The software passes went from 1.92 to
  0.19 ms on the Intel GPU (Debug, the field below), the pictures unchanged to the pixel.
  The rasterizer follows the hardware's rules: vertices snapped to 1/256 pixel (`round`), pixel centers at half texels, the top-left
  fill rule, front faces counter-clockwise as seen (negative area in framebuffer coordinates), edge functions relative to the first
  corner in 32-bit integers, depth interpolated in screen space. **Both GPUs give the hardware's pictures to the pixel** (clusters,
  depths, shading: 0 differing pixels with 50 of 54 clusters drawn in software). Software clusters are not in the hierarchical depth
  the second phase tests against (fewer occluders, never a wrong cull).
- **Mesh shading.** `renderer_geometry.mesh` (a workgroup per cluster of a list, each vertex once, each triangle its primitive id) when
  the device enabled `MESH_SHADER` and `RendererDescription::geometry_mesh_shading`: the lists' header gained each list's mesh tasks
  (`RENDERER_GEOMETRY_MESH_TASKS_WORD`) and the software dispatch (`RENDERER_GEOMETRY_SOFTWARE_WORD`); `RENDERER_GEOMETRY_LIST_HEADER_WORDS`
  32 → 72. The same fragment shaders and states: mesh shading draws vertex pulling's pictures to the bit (RTX 5060; Intel UHD has no
  mesh shaders). Shadow cascades and virtual shadow maps keep vertex pulling (deviation: mesh shading there is R14's to measure).
- **Measurements** (PERFORMANCE.md §16; Release, 1920 × 1080, 400 toruses, 384 of 6 386 clusters small): Intel UHD visibility
  1.94 ms by vertex pulling, 1.71 + 0.185 ms with the software rasterizer (break-even); RTX 5060 0.150 ms by vertex pulling, 0.148 +
  0.032–0.039 ms with the 64-bit software pass (0.03 ms more), 0.114 ms by mesh shading. The software rasterizer stays on by default
  (32 pixels); the threshold and default per device are R14's to tune.
- **Counters and statistics**: `RendererCounter::GEOMETRY_SOFTWARE` (`ViewCounters::geometry_software`),
  `RendererStatistics::geometry_mesh_shading`, `wide_software_rasterization`.
- **Tests** (`gfx_renderer_geometry_gpu_tests`): `RasterizationTest.SmallClustersRasterizedInSoftwareShowWhatTheHardwareDraws` (both
  GPUs: twelve toruses near and far, half double-sided; hardware only vs software for clusters up to 64 pixels: at most 4 differing
  pixels in each of the clusters', depths' and shaded pictures — 0 measured — and most clusters in software),
  `MeshShadingTest.MeshShadedClustersAreTheVertexPulledOnesToTheBit` and `WideRasterizationTest.OneWideAtomicKeepsWhatTwoNarrowOnesKeep`
  (devices offering the feature: every picture equal); the earlier tests run with the software rasterizer on (the default).
  `GeometryRendererTest.EdgesThroughPixelCentersFollowTheHardwaresFillRule` (both GPUs; found necessary by the mutations — the toruses
  have no edge through a pixel center and no back face in view): a bumpy virtualized grid of 1 m squares seen orthographically at
  0.25 m a pixel, its vertices on pixel centers (every edge crosses centers: only the fill rule decides) and the same grid moved by
  three quarters of a subpixel (snapping down instead of to the nearest moves every edge); front and back views without culling —
  the software rasterizer covers exactly the hardware's pixels with the same triangles (0 differences in 30 720 and 30 592 covered
  pixels) and draws no back face.
  `RasterizationTest.SoftwareRasterizedPixelsLastOneFrame` (both GPUs): the camera walks 24 frames past the field, then back; the
  pictures are the hardware's drawn from there directly (stale pixels of the kept raster buffer would show).
  `MeasuredRasterizationTest.TheRasterizationPassesAreMeasured` (mesh shaders and 64-bit atomics enabled where offered): the
  measurements below.
- **Mutations**: 15 — pixel centers at corners, depths from the first corner, payloads written where the depth lost, the merge without
  depth, the wide atomic's order, the mesh shader's primitive id and triangle count, the fill rule (bottom-right), snapping down,
  back faces kept (the last three caught only by the grid test, added for them), the merge leaving the pixels it read or the tiles'
  marks, tiles not marked, tile quads half as wide: all caught; a new raster buffer not cleared once — not observable here (both
  drivers hand out zeroed memory; the clear stays: Vulkan does not promise it).

#### R8d as built

- **What stands in for clusters where they are not drawn (decision).** Ray tracing (R10) needs triangles in acceleration structures;
  clusters stream and change level every frame. Options: (a) **a proxy per virtualized mesh: an ordinary mesh of one level of its
  clusters, made once by the bridge, linked to the virtualized mesh in the scene** — R10 builds its bottom-level structures from
  ordinary meshes only; (b) acceleration structures over the resident clusters, rebuilt as pages stream — a build per page change,
  and holes where pages are missing; (c) the coarsest level from the head alone — no reads, but far too coarse (the test torus's is
  58 triangles, 0.38 m from the surface of a 0.35 m tube). Taken: (a), with (c) as its no-reader case.
- **Asset library**: `decode_geometry_clusters(view, reader, clusters, weld)` → `GeometryTriangles` (positions, normals, texture
  coordinates, indices; with `weld`, one vertex per position bits — clusters' borders decode to the same floats, so a closed
  surface's welded level is closed) and `geometry_clusters_error(view, clusters)` (the largest simplification error behind them);
  `export_geometry_gltf` now decodes through it. `FilesystemGeometryPageReader` (gfx.assets.geometry) reads page data in a mounted pack
  (copies from a mapped pack, else positional aligned reads staged in memory that grows to the largest read), refusing page data
  that is missing, compressed or of another size.
- **Bridge**: `GeometryPageSource::proxy_mesh(geometry, mesh, maximum_triangles = DEFAULT_PROXY_TRIANGLES 4096, reader = null)` →
  `GeometryProxy {vertices (MeshVertex), indices, level, error}`: the finest level of at most `maximum_triangles` (else the coarsest),
  its pages read through the reader; without one, the finest such level the root pages hold alone.
- **Scene**: `VirtualizedMeshDescription::proxy` (an ordinary mesh; a virtualized one is refused), `Scene::ray_tracing_mesh(mesh)` (an
  ordinary mesh itself, a virtualized mesh's proxy, null without one); a proxy is not removed while it stands for a mesh.
- **Tests**: `GeometryRendererTest.ProxiesAreClosedMeshesNearTheSurfaceWithinTheirBudgets` (both GPUs; a torus of 15 360 triangles in
  9 levels): budgets 4096 and 512 read from the mapped pack → 3832 triangles at level 2 (error 5.5 mm) and 476 at level 5 (45 mm); the
  same indices from memory and from the pack read unbuffered; the root pages alone → level 8, 58 triangles; each closed (every
  directed edge has its single opposite), every vertex within its error of the torus, finer than the next; the scene's link,
  refusal and removal order.
- **Mutations** (7): proxies not welded, the error taken from the clusters' own groups, root pages required even with a reader,
  twice the budget allowed, a virtualized mesh's ray-tracing mesh itself without a proxy, proxies removable while they stand for a
  mesh — caught; welding on a hash match alone — equivalent in practice (no two positions of a mesh share an XXH64), kept as written.

### R9 — virtual texturing in materials (built 2026-12-26)

**Where the tiles come from (decision).** As with clusters (R8), the renderer may not depend on the asset library, whose virtual
textures (GVTX heads, the VirtualTextureProvider's page table and pools) a material's sample must read. Options: (a) the renderer's
resolve includes `gfx/assets/virtual_texture.glsl` — breaks the decoupling; (b) **the renderer defines a `VirtualTextureSource`
interface (the page table and pools a frame reads, the feedback it writes) and samples through its own include, whose record layout
the bridge `gfx::renderer_assets` maps onto the provider's page table**; (c) the renderer copies the page table into its own format
each frame — a copy per frame of every entry. Taken: (b), the page table's words being GPU records described once (A25) so that the
renderer's sampling and the provider's writing cannot disagree.

**Plan.** R9a: material slots naming virtual textures (MaterialTexture's virtual reference: source texture index, layer), the
resolve sampling them (trilinear, then **anisotropic**: samples along the footprint's major axis, each located in its own tile — the
tiles' borders bound what hardware anisotropy may reach), feedback written by the resolve into a **combined feedback buffer** (one
readback a frame with a region for texture tiles and one for geometry pages), the bridge's `VirtualTextureSource` over a
VirtualTextureProvider; tests: resolve sampling against the CPU's sampling of the exported levels, feedback of both kinds in one
frame. R9b: UDIM sets (a slot names a set of virtual textures indexed by the integer part of the texture coordinates). R9c: runtime
virtual textures (tiles rendered on the GPU when requested, invalidated by region).

#### R9a as built

- *Material slots naming virtual textures.* `VirtualTextureReference {texture, layer}` in `MaterialTexture` (`NO_VIRTUAL_TEXTURE`:
  none); the slot's image word is `RENDERER_TEXTURE_VIRTUAL | layer << 16 | texture` (`RENDERER_MAXIMUM_VIRTUAL_TEXTURES` 2^16,
  `RENDERER_VIRTUAL_TEXTURE_LAYERS` 4); the scene refuses a slot naming both an image and a virtual texture, a texture or layer out of
  range, or no sampler. The sampler is the source's (linear, clamped, one level: the tiles' borders are the address mode).
- *The renderer's interface.* `VirtualTextureSource`: `declare_frame(graph)` → `VirtualTextureFrame {page_table, feedback}` (once a
  frame, before the views: the page table's storage index goes into each view's constants, `GpuView::virtual_texture_table`, word 104),
  `feedback(graph)` (the frame's feedback as its last writer left it) and `feedback_written(graph, version)` around each resolve,
  `finish_frame(graph)` after every view; `Renderer::set_virtual_texture_source()`. `VirtualGeometrySource::finish_frame(graph)`
  (default: nothing) is called after every view too. Capture and shadow views write no feedback.
- *Sampling* (`gfx/renderer/virtual_texture.glsl`, the asset include's locate/resolve operation for operation): trilinear between
  the levels around the lod; **anisotropic**: the footprint's axes in texels, `samples = clamp(ceil(major / minor), 1,
  RENDERER_MAXIMUM_ANISOTROPY 8)`, each sample trilinear at `log2(major / samples) + bias`, spread over the major axis at
  `(i + ½) / samples − ½`, each located in its own tile (hardware anisotropy would read past a slot's border), averaged. The resolve
  samples every slot of a virtual material this way (`sample_material()`); the masked visibility and shadow fragment shaders read
  a virtual base color's opacity through the view's table (no feedback). Without a source or a table: 0.
- *Feedback* (decision). The plan named a buffer with a region per kind. Options: (a) two regions, two counters, a capacity each;
  (b) **one list of two-word entries, geometry entries tagged by `RENDERER_FEEDBACK_GEOMETRY_TAG` (bit 31 of the first word: texture
  indices stay below 2^16)**; (c) two buffers read back together. Taken: (b) — one counter, the capacity shared by whichever kind
  asks, the asset library's two-word entries unchanged (the tag cleared). A resolve's pixel writes its wanted tile (the footprint
  center's, at the finer level) on its turn: one pixel of each `RENDERER_FEEDBACK_PERIOD` 8 square a frame, in turn.
- *The bridge.* `StreamingFeedback` (a buffer and a host copy per frame in flight + 1; `buffer(graph)` imports and clears the frame's
  buffer at its first call (a transfer pass: count 0, capacity), `wrote(graph, version)`, `declare_readback(graph)` once a frame
  after every writer, `collect(graph)` once a graph frame (finished frames not read yet, split by the tag into `texture_tiles()` and
  `geometry_pages()`), statistics). `TexturePageSource` (VirtualTextureSource over a VirtualTextureProvider + GraphicsGpuSink: add/
  remove_texture, `material_texture(texture, layer, transform)`, `update(graph)` = wait for the frame that read the copy it rewrites,
  collect, `submit_feedback`, `provider.update`), its own feedback or a shared one. `GeometryPageSource` now writes tagged entries into
  a StreamingFeedback (its own or a shared one: `GeometryPageSourceDescription::feedback`); its per-view copies to the host are gone
  (one read-back a frame in `finish_frame`). `gfx/assets/geometry.glsl`'s `gfx_geometry_feedback()` takes a tag (the untagged
  overload stays).
- *Deviation 1: the page table's layout mirrored, not generated.* The decision named the page table's words as records described
  once (A25). The asset library describes them as constants (`VIRTUAL_TEXTURE_TABLE_HEADER_WORDS` …) with word offsets inside its
  include; the renderer mirrors them (`RENDERER_VIRTUAL_TEXTURE_*`, `RENDERER_VIRTUAL_PAGE_*`, generated into records.glsl) and the
  bridge `static_assert`s each against the asset library's (12 checks). The words inside a texture record and a pool record (width,
  height, tile size, levels, pool, address; slots across/down, stored size, atlas size) are read by offset in both includes, as the
  asset library's own GPU tests read them; the renderer's GPU test samples every case through them.
- *Deviation 2: no separate probe shader.* The plan's "resolve sampling against the CPU" is tested end to end through the
  resolve and the G-buffer (below) rather than by a compute probe of the include: the same code path a material takes.

**Tests.** `gfx_renderer_texture_gpu_tests` (new executable, both GPUs, synchronization validation):
`StreamedTexturesShadeAsTheirLevelsFilteredOnTheCpu` — six orthographic views of quads with UNLIT virtual materials (a WRAP
512 × 256 noise texture: isotropic at lod 1.14, wrapped with offsets at lod 1.58, anisotropic 3.7:1 → 4 samples, rotated 0.5 rad
5.3:0.9 → 5 samples; a two-layer CLAMP 300 × 200 texture in a second pool: past its edges, and its layer 1); frames until the
provider stays quiet for 72 frames (every pixel's turn came, every page-table copy holds the tiles); every pixel's G-buffer base
color against a CPU port of the sampling over the exported levels: largest difference 0.51–1.18 / 255, mean 0.25–0.27 / 255 (8-bit
filtering weights and rounding); then the provider's mip bias raised by memory pressure (`shrink(GPU, 1, HIGH)`) and the same
against the CPU at lod + 1; no feedback entry dropped or naming no tile, the entries a frame bounded by the pixels' turns.
`OneFeedbackBufferStreamsTexturesAndGeometryAsTwoDo` — a streamed virtualized torus with a virtual material, settled through one
StreamingFeedback (one read-back a frame: 78 frames, 14 249 tiles, 858 pages) and again through each source's own: the same
11 719 covered pixels to the bit (visibility and base color). `gfx_renderer_geometry_allocation_tests` +
`SteadyFramesStreamingGeometryAndATextureThroughOneFeedbackAllocateNothing` (a texture of 512 level-0 tiles in a pool of 128 slots:
tiles stream during the counted frames): 0 allocations on both GPUs. `SceneMaterialTest` + the slots' encoding and refusals.

**Mutations** (scratchpad r9_mutate.py, 19): wrong levels, no border, no anisotropy (and samples in one tile, from one end, unclamped
counts), no bias, the wrong layer, every texture read from the first pool's record (survived at first: both test pools had the same
slot grid — the second is now 4 × 4 × 2), feedback never written / from every pixel / of the coarser tile, the tag dropped or kept,
the clear skipped, read-back of the wrong frame, a shared feedback cleared twice, the geometry pages' tag ignored: 19/19 caught.

#### R9b as built

- *UDIM sets* (decision). Options: (a) the scene owns sets of textures (a material slot holds a grid of texture indices); (b) the
  page table holds them (records of the asset library's layout: the asset format changes); (c) **the bridge's source owns a set
  table beside the page table** (a storage buffer per frame in flight + 1: header word 0 = slot count, `RENDERER_UDIM_TABLE_HEADER_WORDS`
  4; a record of `RENDERER_UDIM_SET_WORDS` 4 per slot {first cell word, columns, rows}; cells holding provider texture indices or
  `NO_VIRTUAL_TEXTURE`). Taken: (c) — the asset format and the scene stay as they are; a set is a source's object as its textures are.
  `TexturePageSource::add_udim_set(UdimSetDescription {columns 10, rows 1, cells})` → `UdimSetHandle` (refuses an empty grid, a cell
  count not columns × rows, unknown textures, past `maximum_udim_sets` 256 or `maximum_udim_cells` 4096), `remove_udim_set`,
  `material_texture(set, layer, transform)`; constexpr `udim_cell(number)` (1001 → 0, 1011 → 10). The table is rewritten when a set
  or a texture of one changes (`remove_texture` empties its cells); dead slots point at one shared missing cell.
  `VirtualTextureFrame::sets` → `GpuView::virtual_texture_sets` (word 105).
- *The slot.* `VirtualTextureReference::udim`: the image word gains `RENDERER_TEXTURE_UDIM` (bit 29) and names the set's slot.
- *Sampling.* `virtual_texture_cell()`: the cell of uv's integer part, clamped to the grid; uv within it. The footprint is the center
  cell's texture's (its size, the page table's bias); each anisotropic sample is read from its own cell's texture at its own
  position within that cell (a footprint across a cell edge reads both textures); a missing center cell gives 0, a missing sample
  cell adds 0; the feedback names the center cell's tile.

**Tests.** `UdimSetsSampleEachCellsTextureAsTheCpuDoes` (both GPUs): a 2 × 2 set (cells 1001, 1002, 1011 missing, 1012) of
three noise textures over a quad whose uv spans the grid, two views (isotropic and 4-sample anisotropic across the cells), against a
CPU port: largest difference 0.756–1.008 / 255 (8 174 pixels in the missing cell, 128 across a cell edge); then one texture removed
→ its cell reads as missing in the next frames (17 152 pixels), the same comparison; refusals checked. **Mutations** (r9b_mutate.py,
7): cells by rounded coordinates, every sample in the center's cell, cells column-major, the flag left out of the slot, the set table
written once, a removed texture's cells left: 7/7 caught.

#### R9c as built

- *Where they live* (decision). Options: (a) in the bridge, beside the streamed textures (gfx::renderer_assets); (b) **in the renderer**
  (partition `gfx.renderer:runtime_textures`, class `RuntimeTextures`, made by the first `Renderer::add_runtime_texture()`); (c) a
  separate library. Taken: (b) — a runtime texture's tiles are passes of the frame's render graph and the renderer's resolve samples
  them; nothing comes from the asset manager, so the renderer stays decoupled. API: `add_runtime_texture(RuntimeTextureDescription
  {width, height, tile_size 16–512, format, usage STORAGE and/or COLOR_ATTACHMENT, wrap, slots, tiles_per_frame, producer})` →
  `RuntimeTextureHandle` (refused with every problem at once), `remove_runtime_texture`, `invalidate_runtime_texture(texture, minimum,
  maximum)`, `runtime_texture_statistics`, `runtime_material_texture(texture, transform, coordinates)`, `runtime_texture_page_table()`;
  `RendererDescription::maximum_runtime_textures` 16 (0: none), `runtime_texture_entries` 2^18, `runtime_feedback_capacity` 16384.
  `RuntimeTileProducer::produce(graph, tiles, RuntimeTexturePool {texture, storage index of a 2D-array view of every layer, format,
  extent, layers}) → GraphTexture` declares the passes rendering a frame's `RuntimeTile`s (level, tile, the level's size, the first
  stored texel — its border starts `RENDERER_VIRTUAL_TEXTURE_BORDER` before the tile —, stored size, pool offset and layer, wrap).
- *Page table* (decision). Options: (a) a device-local table copied in-frame by a transfer pass (every reader pass — resolve, masked
  visibility, shadows — would declare it); (b) **one host-written storage buffer a frame in flight and one more, in the streamed
  textures' layout** (pool i = texture i's pool; pool record word 8 = the pool's own array view's sampled index); (c) one table shared
  with the streamed textures. Taken: (b) — nothing to declare, the shader's `virtual_texture_locate()` unchanged; a CPU mirror, each
  copy told the word range it lacks (`stale`), written after waiting for the frame that read it last; `GpuView::runtime_virtual_texture_
  table` (word 106). A slot's image word: `RENDERER_TEXTURE_VIRTUAL | RENDERER_TEXTURE_RUNTIME (bit 28) | index` (no UDIM, layer 0).
- *Pools.* One 2D-array image per texture (SAMPLED | TRANSFER_DESTINATION | the description's usage), slots of tile + 2 × border in rows
  of at most `RENDERER_RUNTIME_POOL_SIZE` 4096 texels, then layers; imported each frame (UNDEFINED and cleared by a compute pass the
  first frame, then SHADER_SAMPLED_READ in and out); the resolve declares a read of every pool. A slot is overwritten only by a later
  frame's producer pass, whose barrier on the pool follows every earlier frame's reads on the graphics queue: no quarantine.
- *Residency.* The coarsest tile first (the first frame renders it: every texel has a tile to fall back to); then invalidated tiles
  (coarse first, in place), then requested tiles whose parent is resident, coarse first and the most asked for first, within
  `tiles_per_frame`. A request for a missing tile names the coarsest missing tile above it; a tile's entry and its descendants' are
  remapped to it when it arrives, to its parent when it leaves. Eviction: the least recently used tile without resident children (not
  the coarsest), unused for `RENDERER_RUNTIME_PROTECTED_FRAMES` 4 + the feedback's latency; the parents of the frame's candidates are
  protected first. Requests not asked again for `RENDERER_RUNTIME_REQUEST_FRAMES` 30 frames are dropped. Feedback: a transient buffer a
  frame (cleared, written by the user views' resolves through `push.runtime_feedback`, copied to a host buffer a frame in flight + 1).
- *Invalidation.* The resident tiles whose stored texels (borders included) read a texel of the region at any level, through the
  address mode (a repeating texture's region may cross its edges), are rendered again in place; the others keep their texels.
- *World mapping* (decision). Options: (a) a separate projection per material; (b) **`MaterialTexture::coordinates`
  (`TextureCoordinates::MESH | WORLD_XZ`)**, a bit per slot in the material's flags (`world_mapped`, bits 17–21); (c) a triplanar mode
  (later). Taken: (b) — any slot (image, streamed, runtime) can be read at the world's x and z through its TextureTransform. The resolve
  takes the derivatives of position from the barycentrics' (Σ world_i · ∂λ_i). The scene keeps each world-mapped slot's transform in
  double and writes the offset relative to the frame's origin when the record is uploaded (`material_record(slot, origin)`; reduced to
  a turn when `VirtualTextureReference::repeating`, which `runtime_material_texture()` sets for wrapping textures): a texel stays a texel a
  million meters away. Origin moves upload world-mapped materials again (`mark_placed_dirty`); only content changes — not origin moves —
  reset the virtual shadow map. A world-mapped normal map's tangent is where u grows (a, 0, b), its bitangent on the side v decreases (the
  mesh tangents' convention). `Scene::material_record(material, origin)` (tests).
- *Deviation 1: no runtime texture or world mapping in a MASK material's base color.* The visibility and shadow passes test it with the
  mesh's coordinates and would have to declare every pool: refused by the scene with the reason.
- *Defect found and fixed (R9a's sampling): isotropic footprints flipped levels.* The footprint's sample count was `ceil(major / minor)`;
  for a surface seen head-on the ratio is 1 and float rounding made it 1.0000001 on some pixels → 2 samples at one level finer (with
  independent levels the picture changed entirely; with real textures it flickers between levels). Now `ceil(ratio −
  RENDERER_ANISOTROPY_TOLERANCE_256THS / 256)`, in the include and both CPU ports. Found by the world-mapping test (a view straight down).
- *Defect found and fixed:* `add()` reset a removed texture's slot and lost its advanced generation (a reused slot handed out the old
  handle again) — found by the refusal test.

**Tests.** `gfx_renderer_gpu_tests` + `RuntimeTextureTest` (5 × 2 GPUs, synchronization validation; producer = compute shader
tests/renderer/shaders/runtime_tiles.comp: an integer hash per level and texel through the address mode, another seed in a painted
rectangle; the CPU port in tests/renderer/runtime_test_support.hpp): `RuntimeTexturesShadeAsTheirTilesFilteredOnTheCpu` (a repeating
1024² texture and a clamped 600 × 400 one, four views: isotropic, rotated anisotropic, close up at level 0, past the edges; the first
frame renders the coarsest tile alone; every pixel within 0.76–1.36 / 255 (mean 0.25–0.28); every entry maps to its tile or a resident
ancestor; 55 of 341 tiles resident, each rendered once); `InvalidatedRegionsAreRenderedAgainAndNothingElse` (a rectangle starting on a
tile's edge painted: exactly the 11 of 23 resident tiles reading it rendered again, the picture the new content's within 0.5 / 255);
`WorldMappedTexturesFollowTheWorldsXAndZAnywhere` (a ground seen from above near the origin and 1 000 003 m away: base colors within
1.1–1.8 / 255, normals from the world-mapped normal map within 0.008–0.016, mean 0.001; MASK refusals); `LeastRecentlyUsedTiles
MakeRoomWhenThePoolIsShort` (32 slots, two regions of 23 tiles: 13 then 26 evictions, every picture right); `RuntimeTexturesRefuse
WhatTheyCannotHold`. `gfx_renderer_allocation_tests` + `SteadyFramesRenderingRuntimeTilesAllocateNothing` (a moving view over a 2048²
texture in a pool of 64: 88–93 tiles rendered and as many evicted in the counted frames, 0 allocations). `gfx_renderer_tests` +
`SceneMaterialTest.RuntimeAndWorldMappedSlotsAreWrittenRelativeToTheOrigin`.

**Mutations (R9c)** (scratchpad r9c_mutate.py, 19): tiles with resident children evicted, descendants not remapped, evicted tiles left
mapped, invalidation without the borders, invalidation of whole rows, requests naming the asked tile instead of the missing ancestor,
page-table changes reaching only the frame's copy, the pool's first clear skipped, a reused slot keeping generation 1, world offsets
not reduced, world-mapped materials not uploaded when the origin moves, the runtime flag left out, the resolve not declaring the pools,
world coordinates with the mesh's derivatives, runtime slots through the streamed table, runtime feedback into the streamed buffer, a
world-mapped normal's tangent from the mesh, isotropic footprints rounded up: 18 caught. Two needed new checks first: the page-table
checker now requires every resident tile's parent resident, and the shading test reads the compiled plan — the tile passes before the
resolve, a barrier of the pool into SHADER_READ_ONLY between them (the pools are sampled through page-table indices synchronization
validation cannot follow). Not caught: the protection of a candidate's parent from the eviction that makes room for it — it matters
for a request no view renewed in the last frames whose parent became the least recently used leaf, which feedback does not produce
deterministically (recorded).

**Phase close (R9).** Release found what the R9a-b checkpoint (built in Debug only) left: gfx_renderer_geometry_allocation_tests'
third test case changed GCC's inlining so that its replacement `operator new` was inlined and its `malloc()` met the sized `operator
delete` (`-Wmismatched-new-delete`, an error under -Werror): its `operator new` and `operator new[]` are `[[gnu::noinline]]` now, as its
deletes were (the gotcha recorded since the Vulkan allocation tests).

### R10 — indirect light and ray tracing (started 2026-12-26)

**How rays are traced where the GPU has no ray queries (decision).** A29 named rasterized probe captures as the fallback of probe rays
and screen-space effects as the fallbacks of the ray-traced ones. Options: (a) as A29: every ray-traced effect exists only where
`DeviceFeature::RAY_QUERY` is offered (here: the RTX 5060, not the Intel UHD), probes captured by the renderer's own capture views
elsewhere; (b) **one tracing include over two tracers: hardware ray queries over acceleration structures where offered, else a
software traversal of bounding volume hierarchies the CPU builds (one per mesh, binned SAH, built when the mesh is added; one over the
instances, rebuilt when instances moved) in compute** — the same effects on every GPU, slower without the hardware; (c) software only.
Taken: (b) — every ray-traced effect and the reference path tracer run and are tested on both GPUs; on the RTX the two tracers are
compared ray for ray; the screen-space effects stay what a view picks when it wants no rays at all. A module declaring
`GL_EXT_ray_query` is invalid on a device without it: each tracing pass is two SPIR-V modules (as the GPU physics' variants).
Virtualized meshes are traced through their proxy meshes (R8d). Masked materials are traced as opaque (deviation to record if kept).

**Plan.** R10a: screen space — GTAO (Jimenez et al. 2016: horizon search per slice, cosine-weighted visibility of the projected normal,
a rotation per pixel over a 4 × 4 pattern, a depth-aware blur) into the ambient terms (diffuse × AO, specular occlusion from AO), and
screen-space reflections traced on a hierarchical *closest* depth (reversed depth: the largest value of each cell) against the
previous frame's shaded color, faded by roughness, screen edges and rays toward the camera, replacing the environment's specular where
confident; tests: the GPU's AO against a CPU port on read-back depth and normals, an open plane exactly unoccluded, a mirror floor
reflecting a box's faces where the CPU's ray hits them. R10b: the tracer (hardware acceleration structures: a bottom level per mesh,
a top level a frame from the GPU scene's instances; software hierarchies; `gfx/renderer/tracing.glsl`); tests: both tracers against
CPU ray casts on both GPUs. R10c: ray-traced shadows (the shadowed directional light, its angular radius), ambient occlusion and
reflections (hits shaded by their material's base color, the sun and the sky's irradiance), each falling back to the screen-space or
shadow-map method when a view does not ask for rays. R10d: probe GI (DDGI-style volumes: irradiance and visibility octahedra per probe,
probe rays through the tracer, hysteresis) and a progressive reference path tracer (both tracers); tests: a white furnace converging to
the environment, the path tracer against the real-time image of a simple scene.

#### R10a as built (2026-12-26)

**What a view asks for.** `ViewDescription::ambient_occlusion` (`AmbientOcclusionMethod::NONE` by default, `SCREEN_SPACE`),
`ambient_occlusion_radius` (meters, `DEFAULT_AMBIENT_OCCLUSION_RADIUS` 1) and `reflections` (`ReflectionMethod::ENVIRONMENT` by default,
`SCREEN_SPACE`). `ViewOutputs` gains `ambient_occlusion` (blurred), `ambient_occlusion_horizons`, `reflections` and `nearest_depth`.
Debug views `AMBIENT_OCCLUSION` and `SCREEN_SPACE_REFLECTIONS`. `GpuView` gains `camera_right`, `camera_down` and
`ambient_occlusion_radius` (14 words reserved left).

**Ambient occlusion** (`renderer_ambient_occlusion.comp`, two passes after the view's resolve and before its shading). Mode 0, the
horizons: RENDERER_AO_SLICES (4) slices turned by the pixel's place in a 4 × 4 pattern, RENDERER_AO_STEPS (8) steps a side spread
quadratically over the radius's projection on the screen, the samples beyond 0.6 of the radius fading toward the tangent plane;
Jimenez's cosine-weighted visibility between the two horizons of the normal projected onto the slice, weighted by the projected
normal's length. Mode 1, the blur: the mean over the 4 × 4 pixels holding every turn of the pattern, of those on the pixel's plane
within 2 % of its distance. The shading multiplies the ambient term by it — the sky's diffuse and specular (with the material's
occlusion, as before) and the uniform ambient's both. `gfx.renderer:screen_space` (`ambient_occlusion_horizons()`,
`ambient_occlusion_blur()`) is its CPU port operation by operation: the GPU matches it to the bit or within 1e-4 on both GPUs.

**Screen-space reflections** (`renderer_reflections.comp` after a *nearest*-depth pyramid — `renderer_depth_pyramid.comp` mode 2,
the largest reversed depth of each cell). The mirror direction is traced in (u, v, depth) through the hierarchy: a cell the ray stays
in front of is crossed and the next looked at a level coarser, else a level finer, until level 0 is reached behind its surface, the
ray leaves the screen or RENDERER_SSR_ITERATIONS (96) are used. A hit more than RENDERER_SSR_THICKNESS (0.25 m) plus a twentieth of its
distance behind its surface (RENDERER_SSR_THICKNESS_SLOPE) passed behind a thin object. The radiance is last frame's shaded color where the hit point was then; the
confidence is 1 − smoothstep(RENDERER_SSR_ROUGHNESS_START 0.25, _END 0.5, roughness) times the fade over RENDERER_SSR_EDGE_FADE (5 %)
of last frame's screen edges, and 0 without a last frame. The view's color is then a history (`ViewName::COLOR_HISTORY`, key
"gfx::renderer view N (name) color": the resolve writes this frame's into it); the shading mixes the environment's specular toward the
reflection by its confidence. Push constants: the shade's three word offsets (atmosphere, probe, shadow) moved to specialization
constants 1–3, leaving room for the two new images within 128 bytes.

**A point in the tangent plane occludes nothing (decision, found by the tests).** The occlusion reads its samples at pixel centers,
beside the screen line its slice stands for: a coplanar neighbor then gives an oblique open plane a raised horizon (0.88 visibility
where 1 is right — XeGTAO names the artifact; its fix is a denoiser). Options: (a) bilinear depth at the exact positions (exact on
planes, 4 reads a sample, edges blended); (b) a coarser tolerance on the horizons; (c) **skip samples not above the pixel's tangent
plane by RENDERER_TANGENT_PLANE_TOLERANCE (sine 0.02)** — physically exact: such a point is outside the hemisphere. Taken: (c). Result:
the open plane ≥ 0.95 at 60°, the ground beyond 2.5 m of a box 0.9975 (was 0.98). **The trace starts where the ray leaves its pixel's
own texel**: it started half a texel along the screen's longer axis, which along the shorter one stayed in the pixel's texel, met its
own depth, and every reflection came back as the floor's own color. The same plane test at the trace's level-0 hits was tried and
removed: the mutations showed either fix alone keeps every reflection right — a reflected ray keeps its direction along its surface,
away from the camera, so the only texel of its own plane it could meet is its own.

**The debug view of the reflections shows their confidence (deviation from the plan's "what they found").** They read last frame's
color, which in a debug view is that view's own picture: a view showing the reflected radiance would show a feedback loop (it stayed
black). The confidence shows where hits are found and how much of them is used.

**Tests** (`tests/renderer/screen_space_gpu_test.cpp`, both GPUs, validation on): the horizons and the blur against the CPU port on
read-back depth and normals of the test scene (mean difference 0.00000, 100 % within 0.02, blur within 6e-8), and the view's
`camera_right` / `camera_down` moving a point right and down on its screen (the slices' world directions: the port reads them too); an
open plane head-on
≥ 1 − 1e-5, at 60° ≥ 0.95; the ground within 15 cm of a 2 m box below 0.8 (0.614), beyond 2.5 m above 0.97 (0.9975), and the frame with
ambient occlusion equal to the frame without it times the occlusion pixel for pixel (within 9.5e-4: the colors' half floats); at
512 × 320 (the lowest points of a box's reflection 160 texels below what they reflect: more than a texel-by-texel trace reaches in its
96 iterations), a metal floor (a mirror half and a roughness-0.375 half) under three unlit boxes and a thin bar floating in front, the
camera moving 50 cm before the read frame: every floor pixel's mirrored ray cast on the CPU, the box it meets seen by both frames'
cameras or nothing — 20 959 of 20 967 hits within 0.01 of the box's color with the confidence the G-buffer's roughness and the hit's
place last frame give (7809 on the rough half, 1412 faded by the screen's edge; a pixel's share of the edge band allowed, the shader
fading by its hit texel's center; the 8 others at a box's silhouette, where the hit is checked against the pixel beyond the edge),
40 480 of 40 480 misses at 0 (7585 crossing the bar's picture, far behind it), the first frame at 0, the floor showing 0.979 to 1.000
of the reflection times its confidence. Rays passing behind another box's picture within 1.25 × the trace's thickness are left out
(the CPU marches each whose screen path crosses a picture): the screen cannot tell them from hits — the thickness heuristic's known
limit.

**Mutations (R10a).** 20 written (scratchpad r10a_mutate.py, r10a_mutate2.py): the occlusion's tangent-plane skip (shader, CPU port),
its falloff, its projected-normal weighting, its slice pattern, its radius on the screen, the blur's plane test, the shading's use of
it, the slices' screen y in the view's constants; the trace's start, the thin-object check, the reprojection into last frame's
picture, the edge and roughness fades, the hierarchy (never coarser), the nearest-depth pyramid (farthest kept), tracing without a last
frame, the shading's use of the reflections; the trace's level-0 plane test (removed, see above). The first run left five: the slices'
screen y (the CPU port reads the same constants: the test now checks them against the view's projection), where the trace starts and
the level-0 plane test (each alone fixes the self-hits: the plane test removed), the thin-object check (no ray passed behind anything:
the floating bar), the hierarchy (every ray short enough for 96 level-0 steps at 256 × 160: 512 × 320). After the changes 18 of 19
caught; the one left is the hemisphere clamp of the horizons, equivalent in exact arithmetic (a horizon starts at the tangent plane and
only rises) and kept as Jimenez's formula has it. `RendererTest.EveryDebugView…` gains the two
debug views (each turns its effect on; references written on the RTX 5060). The sky allocation test's view turns both effects on (0
allocations).

**Also in R10a's record:** the camera-axes mutation ("the slices' screen y turned up") fails the CPU-port test, the one written to
see it; the driver's verdict reads NOT CAUGHT because it requires every test a mutation names to fail, and the open-plane and box
tests it also named cannot see it. It counts among the 18 caught.

#### R10b as built (2026-12-26)

**What a renderer traces.** `RendererDescription::tracing` (`TraceMethod` NONE, SOFTWARE, HARDWARE, AUTOMATIC: hardware where the
device enabled `DeviceFeature::RAY_QUERY`, else software; HARDWARE without it → BackendCapabilityError naming RAY_QUERY). Each frame
`Renderer::trace_inputs()` names what a pass tracing rays reads (`TraceInputs`: the method, the software tracer's trace scene and trace
pool, the vertex and index pools, the instance records, the hardware tracer's top level and its bindless index, the instance count);
passes include `gfx/renderer/tracing.glsl`, fill `g_trace` (`TraceSources`) and call `trace_closest()` / `trace_any()` with a ray mask
(`RENDERER_TRACE_MASK_ALL` every instance, `RENDERER_TRACE_MASK_SHADOW` those casting shadows). A hit names the instance's slot, the
triangle in its mesh, the barycentric weights of its second and third corners and the side met (front = the side a counterclockwise
triangle faces, in the mesh's space). Traced: live, shown instances of meshes uploaded whole (virtualized meshes through their proxy);
masked materials as opaque (deviation from per-texel alpha: the hits a ray-traced effect shades are R10c's; recorded).

**The software tracer.** `gfx.renderer:tracing` (tracing.cppm/.cpp, exported): `build_bvh()` = binned surface area heuristic
(RENDERER_BVH_BINS 16 per axis over the primitives' centers; leaves of RENDERER_BVH_LEAF_TRIANGLES 4 / RENDERER_BVH_LEAF_INSTANCES 2;
halves where the centers coincide; RENDERER_BVH_MAXIMUM_DEPTH 30, the last level holding what is left; 2n − 1 nodes at most, children
adjacent, after their parent), `GpuBvhNode` 8 words (minimum, first, maximum, count: count 0 = internal node, first = left child),
`trace_bvh()` (the shader's traversal operation by operation: slab test with the far side widened by RENDERER_BVH_ROBUST_SCALE
1 + 2γ₃ — Ize 2013 —, Möller–Trumbore on both faces, a stack of RENDERER_BVH_STACK), `TraceSceneBuilder` (the frame's trace scene:
a 4-word header, the instances' hierarchy over their boxes relative to the frame's origin, its order, a record of
RENDERER_TRACE_RECORD_WORDS 20 per instance: the inverse model rows computed in double then rounded, the slot, the mesh's first node
and first order word, its first vertex and first index, the mask; storage reserved once: builds allocate nothing). The scene
(`SceneDescription::trace_hierarchies`, `maximum_trace_words` DEFAULT_MAXIMUM_TRACE_WORDS 2²⁴) builds a mesh's hierarchy when the mesh
is added, keeps it in a first-fit range of the trace pool (refused with the pool's numbers when it does not fit, nothing left behind),
uploads it with the mesh's geometry (`GeometryTarget::TRACE_HIERARCHIES`, after the indices: a mesh is whole once its hierarchy is),
and counts what changes what is traced (`trace_changes()`: an instance marked, a mesh made whole); `traced_instances(origin, list)`
lists them. The renderer rebuilds the trace scene when that count changed — an origin move marks every instance, so it is counted too
(a separate origin check was found redundant by a mutation and removed) — and copies it into a host buffer in its frame data pass
(written only when a pass reads it).

**The hardware tracer.** A bottom-level acceleration structure per traced mesh slot (positions read from the vertex pool at stride 24,
the pool's indices; `GeometryOption::OPAQUE_GEOMETRY`), made the first time an instance of the mesh is traced or when the slot holds
another mesh (its generation), built in the frame's pass within `RendererDescription::trace_build_scratch_bytes`
(DEFAULT_TRACE_BUILD_SCRATCH_BYTES 32 MiB; the first build of a frame always: meshes made traceable together are built over several
frames, their instances traced once built). The top level has **frames_in_flight + 1 copies** owned by the renderer (the copy frame N
builds was last traced by frame N − frames_in_flight − 1, which finished before frame N − 1 ran), each built again when what is traced
changed since it was (`trace_version`: the instance list rebuilt, a mesh's structure built); instances = `make_instance(the mesh's
structure, the model rows relative to the origin, custom index = slot, mask, FORCE_OPAQUE_GEOMETRY)` written by a host pass. One compute
pass "renderer: acceleration structures" reads the pools in ACCELERATION_STRUCTURE_BUILD_INPUT and writes the imported top level: a
barrier on the renderer's own scratch (earlier frames' builds on this queue), the meshes' builds (regions of one scratch buffer,
RENDERER_TRACE_SCRATCH_ALIGNMENT 256 = Vulkan's largest permitted scratch alignment), a barrier (the top level's build reads them; its
first scope covers every later frame too), the top level's build. Frames where nothing changed declare no pass: the imported copy is
read as it is. The pools are made with ACCELERATION_STRUCTURE_BUILD_INPUT | SHADER_DEVICE_ADDRESS only when tracing in hardware; the
trace pool and the hierarchies only in software. Statistics: `bottom_levels_built`, `bottom_levels_waiting`, `top_level_built`,
`trace_scene_built`, `traced_instances`, `tracing`.

**Finding: ray queries already name the side a counterclockwise triangle faces front** (with `FLIP_TRIANGLE_FACING` set, the RTX
reported every side reversed against the CPU's casts): no facing option is set; the test compares both tracers' sides with the CPU's.

**Render graph change: a host pass's upload nothing reads has no memory.** The trace scene is written every frame but read only by a
pass that traces; a transient no kept pass reads gets no object, and `PassContext::mapped_memory()` threw "not a host-visible buffer".
Options: (a) declare the trace scene only when the application says it traces (an API for something the graph knows); (b) give such
uploads memory anyway (bytes nobody reads); (c) **`mapped_memory()` returns an empty span for a transient without an object (nothing
to write), still throwing for a buffer that exists and is not host-visible**. Taken: (c); test
`RenderGraphGpuTest.HostWritesNothingReadsHaveNoMemory` (both GPUs).

**Tests.** `TracingTest` (gfx_renderer_tests, 6): hierarchies of 0–20 000 random triangles hold every primitive once in nested boxes
within their leaf size, depth and node bound (12 781 nodes for 20 000); coincident centers split in halves to the depth limit; 5 000
rays (aimed, random, axis-parallel, finite ranges) meet the same triangle with the same distance, weights and side as a brute-force
search of every triangle (bit for bit: the same float operations); trace scene records invert 300 random models (within 1e-5) and name
their meshes; the scene lists shown instances only, a virtualized one through its proxy, masks from CASTS_NO_SHADOW, the hierarchy's
words adding up, a move counted; a pool too small refuses a mesh with its numbers. `TracingGpuTest` (gfx_renderer_gpu_tests, 2 × 2
GPUs, synchronization validation): 48 instances of 5 meshes (12 to 4 032 triangles; rotated, scaled 0.5–3 per axis, every fifth casting
no shadow, every eleventh hidden) around a camera 2 km from the world's origin; 4 096 rays (half aimed at an instance, a quarter with a
finite range) traced by a probe shader (`trace_probe.glsl`: a software module on every GPU, a ray-query module where offered) — the
nearest hit, the nearest shadow caster, any shadow caster — against casts in double on the CPU: the same instance, triangle and side,
the point the distance gives and the point the weights give within 5e-7 × (the ray's distance from the origin + its length) ÷ the
cosine of its angle with the triangle (largest error 0.27 of that tolerance in software, 0.33 with ray queries); rays the CPU cannot
judge (another triangle within the tolerance, grazing below a cosine of 1e-3, hits at a range's end) are left out (9 of 8 192 casts;
90 after the origin moved 1.5 km). The same after an instance moved, one left and a mesh arrived; after the frame's origin moved;
steady frames rebuild nothing; meshes' structures built one a frame under a one-byte budget (1 built, 4 waiting); on the RTX both
tracers meet the same triangles with the same sides; AUTOMATIC picks ray queries on the RTX, software on the Intel UHD, which refuses
HARDWARE. `TracingAllocationTest` (gfx_renderer_allocation_tests, × 2 GPUs): 60 frames tracing rays through a moving instance — its
hierarchies or its top level built again every frame — allocate nothing.

**Mutations (R10b).** 22 written (scratchpad r10b_mutate.py, r10b_mutate2.py): hierarchy boxes short of a corner, the records' inverse
rows transposed, hits before t_min kept, the instance's translation ignored, masks ignored, every mesh's nodes read from the pool's
start, the side reversed (software; ray queries), hidden instances traced, CASTS_NO_SHADOW ignored, a move not counted, the origin
check dropped, a hit naming the mesh's slot, the top level's copies kept after changes, one copy for every frame, the scratch barrier
and the barrier before the top level's build dropped, every mesh's vertices read from the pool's start, meshes over the budget never
built, built meshes built again, AUTOMATIC always software, the render graph's empty mapping dropped. The first run left six: the
shadow mask and the move (the CPU tests and the allocation test caught them; the GPU test took its expected masks from the scene's own
list, and moved an instance in the frame that also removed and added ones, which rebuilt the list anyway — it now derives the masks
from the flags it gave and checks a move alone: both caught); the origin check (equivalent: removed, see above); and three
synchronization mutations — one top-level copy for every frame, the scratch reused without a barrier, the meshes' structures not
waited for — **not observable here**: the validation layer's synchronization validation reports no hazard for acceleration-structure
builds' scratch or structures, and the GPUs' results did not change. They stay as reasoned in the code's comments. So: 18 of 21 caught,
3 not observable.

**Phase close (R10a + R10b).** 2615 tests (+ 22: R10a 8, R10b 14). Debug 2614/2615 (956 s): the Intel water measurement test
(`GpuXpbdWaterMeasurementTest.AWideLakeCostsWhatMovesInIt/Device0`, its fence timeout under the full load seen in R3–R9); Release
2613/2615 (817 s): the same test and `CompileLauncher.RetriesModuleWritesWhileTheOldFileIsHeld` (its held file's timing under the full
load). All three pass alone (13.5 s, 14.4 s, 1.0 s). R10a's commit ff58426 was a checkpoint: these runs are its suites too.

#### R10c as built (2026-12-26)

**What a view traces.** Three per-view choices, each falling back when the renderer traces no rays (`TraceMethod::NONE`, or a probe's
capture views and the shadow cascades' internal views): `ViewDescription::shadows` (`ShadowSource` MAPS, RAY_TRACED → the maps),
`AmbientOcclusionMethod::RAY_TRACED` (→ SCREEN_SPACE), `ReflectionMethod::RAY_TRACED` (→ SCREEN_SPACE). `ViewOutputs` gains
`traced_shadows` (as the shading read them) and `traced_shadow_rays` (before the blur; invalid without one); `ambient_occlusion_horizons`
holds the occlusion rays when they are traced, `reflections` the traced reflections.

**The passes.** One source, `renderer_traced.glsl`, two modules (`renderer_traced.comp` with the software tracer, `renderer_traced_rays.comp`
with ray queries; the pipeline the renderer's tracer calls for is made with the renderer). Each pixel's surface is read from the view's
depth and G-buffer normal; its rays start RENDERER_RAY_OFFSET (2 mm) + RENDERER_RAY_OFFSET_SLOPE (10⁻⁴) × its distance from the camera
along the normal (the error of a position read back from depth grows with the distance); its samples follow its place in the 4 × 4
pattern the R10a blur averages. Mode 0, **shadows**: one ray toward the shadowed light within its angular radius (`LightDescription::radius`
of a directional light; stratum p of a 4 × 4 grid over the disk it subtends) with `RENDERER_TRACE_MASK_SHADOW` → 1 unblocked, 0 blocked
or facing away; blurred by renderer_ambient_occlusion.comp mode 1 (the 4 × 4 mean on the pixel's plane) when the radius is not 0 (a hard
light: one exact ray, no blur). Mode 1, **ambient occlusion**: RENDERER_TRACED_OCCLUSION_RAYS (4) cosine-weighted rays about the normal
within the view's radius, ray k of the pixel at place p in stratum 16k + p of an 8 × 8 grid (a 4 × 4 block covers every stratum once),
then the same blur. Mode 2, **reflections**: the mirror ray (RENDERER_SSR_MAXIMUM_DISTANCE), faded by the R10a roughness band
(confidence 1 − smoothstep(RENDERER_SSR_ROUGHNESS_START, _END, roughness); none traced at 0), the hit shaded as a rough approximation of
the shading: its material's base color (an ordinary texture at its finest level; a virtual texture's or world-mapped slot: the factor
alone — deviation), unlit materials as their color, else the environment's irradiance (sky) or the view's ambient light on the diffuse
and specular albedo, plus the shadowed light with a shadow ray (the air's transmittance on a physical sky's sun), plus emission; a miss:
confidence 0 (the environment's reflection stays). The shade pass reads the traced shadows through a new push word (`shadow_rays`,
NO_TEXTURE: the maps) inside `light_visibility()`, so the lit image and the shadow debug views both use it; the traced occlusion and
reflections take the screen-space images' places.

**Hits name their mesh.** Hit shading needs the triangle's corners: `TraceHit::mesh` = the traced mesh's slot (a virtualized mesh's
proxy) — the trace scene's record word 18 (software), the instance's binding-table offset (hardware: unused by ray queries, 24 bits).
The R10b probe test now checks it on both tracers.

**Shadow maps left out when nobody reads them (decision).** Options: (a) draw the maps every frame whatever the views trace; (b) **skip
them when every application view shading the frame traces its shadows and no probe captures** (capture views shade with the maps) — the
record still names the light (GPU_SHADOW_ENABLED, no cascades, no contact shadows); (c) trace the capture views' shadows too. Taken (b):
the maps cost what the traced shadows replace; a frame with a probe capture or a view on the maps draws them (a different plan: R6's
cached plans cover the switch). The virtual shadow map restarts after frames without it (its pages are kept only while it runs).

**Deviations.** Reflections' hits are shaded with the shadowed light and the environment only (no other lights, no probes, no
second bounce, virtual textures by their factor); the hit's normal is its triangle's geometric normal (no normal map, no interpolated
normal). Rough reflections are faded, not traced as glossy cones (a denoiser is R11's temporal work). Masked materials are opaque to
every traced ray (R10b's deviation, kept).

**Tests.** tests/renderer/traced_gpu_test.cpp (6 × 2 GPUs: five checks and a measurement, validation + synchronization validation;
both tracers on the RTX):
`ShadowAndOcclusionRaysMeetWhatTheCpuCastsMeet` — each pixel's shadow ray and four occlusion rays rebuilt on the CPU from the read-back
depth and normals (the shader's operations in double) and cast exactly by the R10b `CpuScene` (moved into tracing_test_support.hpp,
given margins for the GPU's reconstructed origins and turned directions: 4·10⁻⁶ per meter, 8·10⁻⁶ rad); a cube casting no shadow;
every clear verdict met: 13 205 shadow and 13 200 occlusion verdicts clear of 13 205 surface pixels, 0 wrong, the software and hardware
tracers' images identical; the blurs against the CPU's R10a blur (≤ 6·10⁻⁸). `MirrorReflectionsMeetWhatTheCpuCastsMeetBehindTheCameraToo`
— a mirror floor and wall, a satin sphere (roughness 0.35: its confidence faded), unlit objects before and behind the camera: every clear
hit's color and confidence, every clear miss's 0, every too-rough pixel's 0 (7 327 clear, 600 of them behind the camera, 0 wrong).
`TheShadingReadsTheTracedImages` (the shadow-factor, occlusion and reflection debug views show the traced images), `ViewsFallBackTo
ScreenSpaceEffectsAndMapsWithoutATracer` (no tracer: SSAO, SSR, maps; a tracer: no maps until a view on the maps is added),
`TracedEffectsAgainstTheirReferencePictures` (references traced_shaded, traced_ambient_occlusion, traced_shadow_factor, taken on the RTX;
Intel p99 ΔE 0.29, the RTX's two tracers identical), `TheTracedPassesAreMeasured`. `TracingAllocationTest` traces the three effects too
(0 allocations in steady frames).

**Measured** (Release, no validation, the test scene at 1920 × 1080, GPU time of each pass, mean of 12 frames):

| Pass | Intel UHD, software | RTX 5060, software | RTX 5060, ray queries |
|---|---|---|---|
| traced shadows (1 ray a pixel) | 13.6 ms | 2.03 ms | 0.43 ms |
| traced shadows blur | 6.7 ms | 0.73 ms | 0.73 ms |
| ambient occlusion (4 rays a pixel) | 66.2 ms | 8.86 ms | 0.69 ms |
| ambient occlusion blur | 6.8 ms | 0.73 ms | 0.73 ms |
| reflections (1 ray a metal pixel) | 20.1 ms | 2.83 ms | 0.30 ms |
| every ray-traced pass | 113.5 ms | 15.2 ms | 2.9 ms |

Ray queries trace 6–13× faster than the software hierarchies on the same GPU; there the plane-aware blurs cost more than the rays
(a cheaper blur is R14's). The software tracer on Intel is for correctness, not real time (its occlusion alone is 66 ms).

**Mutations** (scratchpad r10c_mutate.py, 23, all caught): rays starting on their surface; shadow rays ignoring the disk's strata;
occlusion rays uniform in the disk's radius, not cosine-weighted; occlusion rays in other strata; occlusion reaching twice the radius;
shadow rays meeting instances that cast no shadow; surfaces facing away from the light tracing their ray; nothing drawn shadowed and
occluded; reflections never fading with roughness; missed reflections trusted; unlit hits white; lit hits without their shadow ray;
hits reading the instance's slot as their mesh; the shading reading the maps, not the traced shadows; the maps drawn when no view reads
them; soft shadows unblurred; traced occlusion unblurred; reflections without a tracer falling back to the environment alone; occlusion
without a tracer falling back to none; views on the maps tracing their shadows anyway; software hits naming no mesh (trace scene; shader);
ray-query hits naming no mesh.

**Test counts.** 2627 (+ 12); Debug 2626/2627 (VulkanCapture.RenderDoc timed out under the full run's load; 1.6 s alone), Release
2626/2627 (the Intel water measurement under load, as in earlier phases; 15 s alone).

#### R10d as built (2026-12-26)

**Probe volumes (DDGI, Majercik et al. 2019).** `Scene::add/update/remove_probe_volume(ProbeVolumeDescription)` → `ProbeVolumeHandle`:
a grid of `counts` probes (2 or more along each axis) from `origin` every `spacing` meters, `hysteresis` ([0, 1), default 0.97),
`normal_bias` and `view_bias` (0.1 m), `intensity`, and the `environment` radiance rays see leaving a scene without a sky.
`SceneDescription::maximum_probe_volumes` (4) and `maximum_probes` (4096 for every volume together: first-fit ranges, as the vertex
pool); a change or a new volume starts its probes again (its first frame: `GPU_PROBE_VOLUME_FRESH`, hysteresis 0). Records
`GpuProbeVolume` (24 words: origin, first probe, spacing, rays, counts, flags, hysteresis, biases, intensity, environment, maximum
distance = 1.5 × a cell's diagonal, the frame's ray rotation) after the virtual shadow map's block of the frame's constants
(`volume_word()`). With a tracer the renderer keeps two atlases (RGBA16F; a block per probe, 64 blocks a row): irradiance 8 × 8 texels
(6 × 6 octahedral interior + a one-texel border) and distances 16 × 16 (mean and mean square), cleared on their first frame
(`RendererStatistics::probe_atlases_cleared`). Each frame, before the views' shading: **probe rays** (renderer_probes.glsl mode 0,
`RendererDescription::probe_rays`, default 128, at most RENDERER_MAXIMUM_PROBE_RAYS 256: a spherical Fibonacci set turned by
`probe_ray_rotation(frame)`, a Shoemake quaternion of a hash of the frame number) — a hit's radiance toward the probe is its emission plus
its diffuse albedo × (every directional light behind a shadow ray toward its center — each workgroup lists the lights that shine,
64 slots at a time, compacted in slot order so the sums are the same bits every run — (a physical sky's sun dimmed by the air at the
hit's height, from the frame origin's world height) + last frame's irradiance of the volumes at the hit (fresh volumes left out) + the environment's irradiance where
they do not cover it); an unlit hit its color and emission; a back face no light and a distance shortened to −0.2 t (DDGI's: the probe
is inside something); a miss the sky's environment (else the volume's) — then the **update** (mode 1, a workgroup per probe, its rays in
shared memory): every texel, border texels as the interior texel they mirror (`probe_border_source()`, so the bilinear filter wraps
across the octahedron's edges), blends the cosine-weighted mean radiance (E / π) and the cos⁵⁰-weighted distance moments into its last
value by the hysteresis. **Classification** (as RTXGI's): the irradiance texels' alpha is the probe's state, written whole each frame
(not blended): 0 when more than RENDERER_PROBE_BACKFACE_FRACTION (a quarter) of the frame's rays met back faces — the probe is inside
geometry —, else 1; the interpolation multiplies each probe's weight by it, and a volume all eight of whose probes around a point are
off gives that point nothing (the next volume or the environment lights it). The shading reads them: `probe_volumes_irradiance()` (gfx/renderer/probes.glsl) — the eight probes around the
biased point, trilinear × the smooth backface weight ((n·d + 1)/2)² + 0.2 × the Chebyshev bound of the distance moments cubed, weights
below 0.2 crushed; volumes in slot order, each fading over half a spacing beyond its grid, taking its share of what earlier volumes left
(coverage). It replaces the environment's diffuse light by coverage (the sky's irradiance or the view's ambient light beyond), multiplied
by the materials' and screen-space occlusion; the specular term stays the reflections'. A pixel no volume covers is shaded to the same
bits as before (the expression keeps them when the coverage is 0). Debug view `PROBE_VOLUMES` (the volumes' irradiance × exposure).
`ViewOutputs::probe_irradiance`, `probe_distance`; `RendererStatistics::probes_updated`.

**The reference path tracer.** `ViewDescription::path_tracing` (with a tracer): renderer_path.glsl after the shading — a path a pixel a
frame through a random point of the pixel (PCG, seeded by pixel and sample), up to RENDERER_PATH_BOUNCES (8) bounces, Russian roulette
after RENDERER_PATH_ROULETTE_BOUNCES (3); at each hit its emission (unlit: its color too), next-event estimation of every light slot
(a directional light's ray within its angular radius, a sphere light's toward a point of its sphere, evaluated by the real-time
`light_radiance()`; a physical sky's sun dimmed by the air) behind a shadow ray, then the diffuse lobe (cosine sampling) or the specular
lobe (GGX visible normals, Heitz 2018, weight F · G₁(l) · the energy compensation) chosen by their albedos; a miss sees the sky's
environment (no sky: the view's background for the camera's rays, else its ambient light). Sums accumulate in a history texture
(R32G32B32A32_SFLOAT, `ViewOutputs::path_accumulation`); the color is their mean; `ViewOutputs::path_samples`. The accumulation starts
again when the view's constants change (camera, extent, debug view — not the frame number, last frame's matrices or the history flag), when
the frame uploads records or geometry, or when the sky's record changes.

**Decisions.** (1) Probe rays shade their hits with every directional light (a shadow ray each) — not local lights, a hit's specular lobe
or reflections (DDGI's usual choice: diffuse inter-reflection). A first version lit them with the shadowed light only, as R10c's
reflections: in a scene whose sun casts no shadow maps the probes held nothing and the volume replaced the view's ambient light by black
(found by the reference pictures). (1b) Classification, not visibility alone: in the closed-room test the probes just outside a face
see the room's corner edges within their cos⁵⁰ distance lobes, rays past the edges miss at the maximum distance, and the Chebyshev bound
passed such probes at up to 0.87 of their weight — the room's corners read 45 % dark. DDGI's relocation (moving probes out of walls) is
not built: probes beside thin one-sided walls, a quarter of whose rays or fewer meet the wall, can still leak around its edges. (2) Atlases sized by `maximum_probes` at construction (no reallocation; 10 MiB at
4096 probes). (3) One rotation per frame for every volume. (4) The path tracer is a view mode, not a separate renderer: the real-time
passes still run (its outputs keep every image) and its pass overwrites the color — simplest, and the same scene and tracer.
(5) Accumulations reset on any record upload (a moving instance restarts every frame), not on what a path could see (exact, cheap).

(6) Path hits shade with the interpolated vertex normal (through the instance's cofactor matrix, as the resolve; turned to the face
normal's side; ray origins leave along the face normal; a sampled direction below the face ends the path): a first version used the
face normal and drew the sphere's facets. Probe and reflection hits keep the face normal (low-frequency light).

**Deviations.** No normal maps at path hits; a probe ray's albedo is the base color × (1 − metallic), without the dielectric specular's share (the shading's diffuse
color subtracts it); masked materials opaque to every ray (R10b); the path tracer's camera rays see the environment cube, not the sky view
(no sun disk); emissive surfaces are found by BRDF sampling only (no light sampling of emissive meshes).

**Tests.** probe_test.cpp (gfx_renderer_tests, 6: octahedral round trips, borders, rays spread and turned, atlases, the scene's volumes
and refusals); probe_gpu_test.cpp (11 × 2 GPUs, validation + synchronization validation, both tracers on the RTX):
`FirstFrameTexelsAreTheCosineWeightedMeansOfTheirRays` — eight probes over a 2 km emissive floor, every texel of every probe against the
CPU's means of the same rays (96 a probe) on the volume's first frame and the hysteresis' blend on the next;
`ProbeRaysSeeEveryDirectionalLight` — the same probes over a gray floor under two suns (one with shadow maps, one without): every interior
texel = the CPU's mean of ρ Σ Iₖ cos θₖ / π; `LightBouncesOnceMoreEveryFrameInAClosedBox` — 216 probes in and around an emissive room with
solid walls (the outer layer inside the walls: classified off): Iₙ = mix(Le + ρIₙ₋₁, Iₙ₋₁, h) to the halves, every probe's state, the
debug view and the shading (Le + ρIₙ; without hysteresis converging to Le / (1 − ρ) = 1.6: 1.5998); `VolumesChangeOnlyThePixelsTheyCoverAndNeedATracer` (a far volume:
the same bits; around the scene: most pixels change; no tracer: none traced); `PathsConvergeToTheRadianceOfAClosedEmissiveBox` (the
white furnace: Le Σρᵇ, mean within 0.5 % (0.05 %), every pixel within 10 % after 512 paths (6.4 %; after 128 paths the farthest of the
2304 pixels reached 11.7 %: a pixel's standard error is near 2.6 % then)); `PathTracedAndRealTimeShadingAgreeOnALitPlane` (sun + the view's
ambient light: the same bits; the base color on 8-bit steps — the real-time shading reads it from the G-buffer's 8-bit channels: 0.3
differed by 0.65 %);
`VisibilityKeepsProbesBehindAWallOut` (two closed rooms sharing a solid wall, walls emitting 0.8 and 0.2: the left room reads 0.8 within
0.06 % beside the wall too); `PathTracedCurvedSurfacesShadeWithTheirInterpolatedNormals` (a sphere under a sun: path-traced and real-time
shading within 0.22 % on average over its interior pixels); `AccumulationsStartAgainWhenTheCameraOrTheSceneChanges`; `ProbeLitAndPathTracedPicturesAgainstTheirReferences` (probe_volumes_shaded,
probe_volumes_irradiance, path_traced); `TheProbeAndPathPassesAreMeasured`. `TracingAllocationTest` adds a volume and path traces its
view (0 allocations).

**Mutations** (scratchpad r10d_mutate.py, r10d_mutate2.py): 18 — caught 16: probes not classified, the hysteresis reversed, distances by the
plain cosine, borders not mirrored, rays not turned, back faces counted as lit hits, only the first directional light, no bounce,
visibility left out (by the two-room test, added for it), volumes covering everything, the ambient light kept under volumes, Russian
roulette biased, hits not emitting, lights seen through occluders, accumulations never starting again, path hits shaded by face normals
(by the sphere test, added for it); equivalent 1: a fresh volume blended with its old texels (its record's hysteresis is 0: the blend is
the fresh value; `keeps` only skips the load); not observable in an exact test 1: the state left out of the interpolation (with solid
walls visibility alone keeps enclosed probes out; the state matters where probes beside thin walls see around their edges, whose values no
test knows exactly — the classification itself is checked by the probes' states).

**Measurements** (TheProbeAndPathPassesAreMeasured, Release, no validation, 1080p, the test scene, 324 probes × 128 rays):

| Pass | Intel UHD, software | RTX 5060, software | RTX 5060, ray queries |
|---|---|---|---|
| probe rays | 7.9–8.9 ms | 0.57–0.62 ms | 0.14 ms |
| probe update | 2.8–3.1 ms | 0.12–0.13 ms | 0.11 ms |
| a path a pixel (≤ 8 bounces) | 321 ms | 42.3 ms | 3.07 ms |

The probes cost 0.25 ms a frame on the RTX with ray queries; the path tracer is a reference (seconds per converged picture on the Intel
GPU, about 0.4 s for 128 paths on the RTX with ray queries).

**Test counts.** 2655 (+ 28); Debug 2655/2655; Release 2654/2655 (GpuXpbdWaterObstaclesTest.FencesLetThroughWhatTheirGapsAreWorth/Device0
timed out under the full run's load; 48.5 s alone).

### R11 — temporal reconstruction, the post chain, displays (started 2026-12-26)

Built in three parts (R11b's split): R11a, R11b, R11c.

#### R11a as built (2026-12-26)

**Jitter and motion vectors.** `ViewDescription::anti_aliasing` (`AntiAliasingMethod` NONE / TEMPORAL). A temporally anti-aliased view
(not path-traced, not a capture or shadow view) shifts its samples by `temporal_jitter(frame, render_scale)`: Halton (2, 3) from index 1,
each in (−0.5, 0.5) render pixels, cycling through `jitter_phases(scale)` = RENDERER_JITTER_PHASES (8) / scale², at most
RENDERER_MAXIMUM_JITTER_PHASES (64) — every output pixel sees samples near it when upscaling. The jitter is a clip-space translation
J · VP (x, y += 2j / extent · w): a pixel center samples the unjittered place (pixel + 0.5) − jitter. `GpuView::jitter_x/jitter_y` (in
the 12 reserved words left); `previous_view_projection` stays unjittered. The resolve writes **motion vectors** (`ViewOutputs::motion`,
RENDERER_MOTION_FORMAT RGBA16F, render pixels): the pixel's unjittered place minus where last frame's view-projection put the same point
of the mesh at last frame's place of its instance (the interpolated local position through `previous_model`); background pixels move
with their direction (the far point, w = 0 for an infinite far plane).

**Temporal anti-aliasing and upscaling** (renderer_temporal.comp, a pass after the shading — or after the path tracer, which does not
run it — for SHADED views; `ViewOutputs::temporal`, RENDERER_TEMPORAL_FORMAT RGBA16F at the view's extent, a history the next frame
reads). Each output pixel reconstructs this frame's color from the 3 × 3 render pixels around it, each weighted by a Gaussian of its
jittered sample's distance to the output pixel's center **in output pixels** (RENDERER_TEMPORAL_FILTER_DEVIATION 0.4) and by
1 / (1 + luma); reads last frame's output with a 5-tap Catmull-Rom filter where the nearest surface of the 3 × 3 neighborhood (largest
reversed depth) moved from; clips it toward the neighborhood's YCoCg box (mean ± RENDERER_TEMPORAL_CLIP_GAMMA 1.25 deviations); and
blends with 1 / (1 + luma) weights, the current frame's share mix(RENDERER_TEMPORAL_BLEND 0.1, RENDERER_TEMPORAL_RESAMPLED_BLEND 0.4,
how far between texels the history was read) × the nearest sample's Gaussian weight. With the luma weights in both places the pass
averages T(c) = c / (1 + luma) exactly (Karis 2014: an HDR edge resolves as it looks after a tonemap; fireflies do not dominate).

**Dynamic resolution** (A13 as planned, in the renderer). `ViewDescription::render_scale` ((0, 1], `render_extent(extent, scale)` =
each side rounded, at least 1). Every screen image keeps the view's extent; the passes work in its corner of render-extent texels: the
view's constants hold the render extent (width, height, tiles, hierarchical depth levels), raster passes confine their viewport and
scissor to it (`set_render_area()`), the depth pyramid writes every level of the view extent's image (levels past the render extent's
last are its 1 × 1 farthest depth again), tile lists hold the render extent's tiles in buffers sized for the view's, the software
rasterizer's buffer is sized for the view's extent and laid out by the render extent (zero after every frame, so the layout may change
from a frame to the next), screen-space reflections read last frame's color within last frame's render extent, the traced and path
passes size their work from the constants, virtualized geometry chooses its levels in render pixels. Last frame's depth pyramid feeds
the clusters' first phase only when the render extent did not change. A scale may change every frame: the plan, the images and the
histories stay (0 compilations, 0 transient rebuilds, 0 history remakes, 0 allocations). The output pass shows the temporal output, or
upsamples a smaller color: bilinearly within its corner, half a texel in (SHADED), to the nearest texel (debug views). The graph's own
render scale is global (it would also shrink the shadow maps' raster passes): `Renderer::declare()` refuses one other than 1.

**Decisions.** (1) Per-view scales with images at the view's extent (A13's scheme, done by the renderer), not images at the render
extent: the first draft resized the images, which remade the render-extent histories (depth pyramid, reflections' color) and needed a
plan per scale — a continuous dynamic-resolution controller would have allocated nearly every frame. (2) Motion in render pixels,
unjittered, RGBA16F (its two spare channels left for R12's reactive masks). (3) The reconstruction's distances in output pixels with a
deviation near a pixel's box: a first version measured them in render pixels with σ 0.5 — converged, the picture was that Gaussian's
blur (error against the supersampled picture 0.0110, one sample a pixel 0.0113), and upscaling blurred by an output pixel (worse than
bilinear). (4) Karis' luma weights kept (a half-covered white edge converges to 1/3 in linear light, 1/2 in T): the tests compare in T.
(5) The current share grows where the history is read between its texels (Jimenez's filmic SMAA T2x), not with the motion's length:
measured on bars moving 0.5 / 1.0 / 1.3 pixels a frame, a resampled history blurs (half a pixel a frame is the worst case), a history
read at its texels' centers does not, whatever the speed (whole-pixel motion: 0.70 of one sample's error). A motion-length rule (0.1 →
0.25 over 2 pixels) was tried first: 1.3 px 0.0095. (6) Debug views are never temporally filtered (their values stay the render extent's).

**Deviations.** No reactive or transparency masks (R12: transparency writes them), no FXAA (A30: optional), no sharpening, no texture
level-of-detail bias toward the output resolution when upscaling (textures keep the render resolution's levels; R14 can add it), no
motion of skinned vertices (R13's animation bridge gives previous positions).

**Tests.** temporal_gpu_test.cpp (gfx_renderer_gpu_tests, 12 × 2 GPUs, validation + synchronization validation; both GPUs give the same
numbers): `MotionVectorsAreTheScreenMotionOfWhatEachPixelShows` (a moving camera and cube, jittered: 24 576 vectors up to 2.72 px within
0.002 px of the CPU's, from each pixel's depth or direction; still and unjittered: below 0.002); `TemporalAntiAliasingConvergesToward…`
(edges at many angles against a 4 × 4 supersampled view of the same frame, through T: 0.00206 against one sample's 0.00563 (0.37); a
frame to the next it changes 0.00026, its jittered samples 0.01074); `MovingObjectsKeepTheirEdgesAndLeaveNoTrail` (bars at 0 / 0.5 /
1.0 / 1.3 pixels a frame: 0.43 / 1.03 / 0.70 / 0.97 of one sample's error, bounds 0.5 / 1.15 / 0.75 / 1.1; the brightest of ~88 000 black
pixels 0.00001); `UpscalingFromHalfTheResolutionBeatsBilinearUpsampling` (0.00652 against bilinear's 0.01387: 0.47, bound 0.6); `OutputsUpsampleASmaller
RenderExtent` (shaded bilinear within 0.82 of a step of the CPU's — the GPU's weights have 8 bits —, debug view nearest within 0.55);
`RenderScalesChangeEveryFrameWithoutCompilingOrMakingImages` (40 frames among five scales with occlusion culling, GTAO and SSR: 0
compilations, slot builds, history remakes; held at 0.62 it converges to a constant 0.62's picture, 0.0005 on average);
`ARenderScaleRendersInTheCornerWhatASmallerViewRendersWhole` (96 × 64 at 0.5 against 48 × 32 at 1 with screen-space effects, with the
software tracer's ray-traced shadows/occlusion/reflections, and path traced: depths and colors identical to the bit on both GPUs, 89 % of the corner covered);
`PathTracedViewsAccumulateInsteadOfJittering`; refusals; `TheJitterSequenceCoversThePixel`; `UpscaledTemporalPictureAgainstItsReference`
(temporal_upscaled.png, 2/3 scale); `TheTemporalPassesAreMeasured`. `RendererAllocationTest.TemporalFramesWhoseRenderScaleChangesEvery
FrameAllocateNothing` (two views, one changing scale every frame: 0 allocations, 0 history remakes). `RasterizationTest.AtARenderScaleTheCornerHoldsWhatASmallerViewDraws` (gfx_renderer_geometry_gpu_tests: virtualized
geometry with the software rasterizer, 240 × 135 at 0.6 against 144 × 81: the visibility of the corner identical, clusters drawn in
software the same count). `RendererShaderTest.TheIncludeDefinesTheLibrarysConstants` now also checks the 19 float constants the
shaders read (the temporal ones included). The renderer's earlier tests pass unchanged (default views: no jitter, scale 1).

**Mutations** (scratchpad r11a_mutate.py, r11a_mutate2.py): 26 — caught 24: jitter left out, its sign flipped in the reconstruction,
motion vectors zero, last frame's model left out, the background's motion zero, motion without the jitter's correction, history ignored,
history not clipped, the center pixel's motion instead of the nearest surface's, no larger share where the history is resampled,
pyramid levels of the render extent, the output's bilinear tap not kept in the corner, its coordinates normalized by the render extent,
reflections reading last frame's color over the whole image, the reflections' hierarchy sized by its image, tile buffers sized by the
render extent, path-traced views jittered, the graph's render scale accepted, render scales outside (0, 1] accepted, the upscaled output
read at the render extent; after the first round: the visibility pass and the software merge at the full attachment's viewport and
clusters' levels chosen at the view's extent (by the virtualized-geometry corner test, added for them), the reconstruction measured in
render pixels (0.68 of bilinear: the bound tightened from 0.75 to 0.6); equivalent for its test 1: a wrong viewport inside
`set_render_area()` (the 48 × 32 view at scale 1 it is compared with gets the same viewport; removing the call — caught — is the fault
that matters); not observable by design 1: the traced and path passes' sizes from their images instead of the constants (they would
only trace pixels outside the corner, which nothing reads).

**Measurements** (TheTemporalPassesAreMeasured, Release, no validation, 1920 × 1080, the test scene with GTAO and screen-space
reflections, 20 frames after 12):

| Configuration | Intel UHD: frame | Intel UHD: temporal pass | RTX 5060: frame | RTX 5060: temporal pass |
|---|---|---|---|---|
| one sample a pixel | 53.7 ms | — | 6.27 ms | — |
| temporal anti-aliasing | 57.6 ms | 3.53 ms | 6.55 ms | 0.26 ms |
| temporal upscaling from 2/3 | 27.0 ms | 3.47 ms | 2.86 ms | 0.23 ms |
| temporal upscaling from 1/2 | 16.6 ms | 3.44 ms | 1.66 ms | 0.22 ms |

The temporal pass costs its output's pixels whatever the scale; the rest of the frame scales with the render extent's pixels (GTAO
21.2 → 5.0 ms and the resolve 15.8 → 3.9 ms on the Intel GPU at half the resolution).

**Test counts.** 2683 (+ 28); Debug 2683/2683; Release 2682/2683 (GpuXpbdWaterMeasurementTest.AWideLakeCostsWhatMovesInIt/Device0 failed
under the full run's load; 10.5 s alone, passing). Commit 1aada18.

#### R11b as built (2026-12-26)

**Split.** R11 is built in three parts: R11a (temporal anti-aliasing, upscaling, dynamic resolution), **R11b** (automatic exposure,
bloom, grading, tonemappers, lens effects, HDR outputs) and R11c (depth of field, motion blur). Depth of field and motion blur read the
motion vectors and the depth R11a made and want their own tests of focus and of streaks; the rest of A31 is one chain ending in the
output pass.

**The chain** (each view whose debug view is SHADED; the pass names end in the view's name): the shown color — the temporal output when
the view is temporally anti-aliased, else its color's render-extent corner — → automatic exposure (a transfer pass clearing the
histogram, `renderer_exposure.comp` mode 0 building it, mode 1 metering it into the exposure history) → bloom (`renderer_bloom.comp`:
mode 0 the first downsample, mode 1 the other downsamples, mode 2 the upsamples) → `renderer_output.comp`: chromatic aberration's taps →
the bloom's mix → × exposure → vignette → grain → grading LUT → the tonemapper and sRGB, or the HDR mapping and encoding. Debug views
only clamp (× paper white on HDR outputs). With every option at its default the output pass performs R11a's operations in R11a's
order: **every earlier reference picture is unchanged** (the renderer's 2683 tests pass without a new reference).

**Tonemappers** (`Tonemapper`, SRGB outputs): NONE (clamp to [0, 1]), ACES_FITTED (Narkowicz's fit, the default: the earlier bits),
AGX (Wrensch's minimal polynomial fit of Sobotka's AgX base, display gamma 2.2), PBR_NEUTRAL (Khronos PBR Neutral: hues and base colors
kept up to its start of compression, 0.76). The CPU references are `gfx.renderer:post` (`tonemap_*`, `tonemap()`), operation for
operation the shader's.

**HDR outputs** (`DisplayDescription` {encoding, paper_white 203, peak_luminance 1000}; `OutputEncoding` SRGB / HDR10 / SCRGB,
`output_format(encoding)`): the exposed color counts 1 as paper white; in nits it goes through ITU-R BT.2390's EETF (exact below the knee
at 1.5 × peak − 0.5 in PQ, a Hermite spline to the peak above it) applied to the largest component and the others scaled with it (hues
kept, as the reference shows). HDR10 = BT.2020 primaries, PQ, A2B10G10R10_UNORM; scRGB = BT.709 primaries, nits / 80, RGBA16F (a
compositor maps it). The tonemapper is the SDR mapping only: an HDR output is the display mapping alone (choosing an SDR curve for an HDR
display is a look, a grading LUT does that). The output's format must be a storage image the device writes (else BackendCapabilityError
at add_view/update_view, naming the format). Applications create swapchains of `output_format(encoding)` with the matching color space
and copy or blit the output into them (R13's presentation bridge will).

**Automatic exposure** (`ExposureMode::AUTOMATIC`, `AutomaticExposureDescription` {compensation, minimum/maximum EV100 −6/18,
low/high fractions 0.4/0.9, adaptation to light/dark 3/1 per second}): a 256-bin histogram of log2 of each shown pixel's luminance over
[minimum_ev100 − 3, maximum_ev100 − 3] (EV100 = log2 L + 3 for K = 12.5; shared-memory bins per 16 × 16 workgroup, added to the
buffer's), metered by one invocation as the mean of the bin centers between the low and high fractions of the pixels (darkest and
brightest ignored: the sky or a lamp do not swing the exposure); target = metered + 3 − compensation, clamped to the range; the EV100
moves toward it by 1 − e^(−rate × seconds) of the way (rate to the light when brightening), seconds from `Renderer::set_frame_time()`
(default 1/60), the first frame (and after the view's history is lost) at its target; exposure = 1 / (1.2 × 2^EV100). The output pass reads
it from the exposure buffer the same frame. `ViewOutputs::exposure` (4 floats: exposure, EV100, target, valid) and `exposure_histogram`.
The view's manual `exposure` is ignored while automatic.

**Bloom** (`BloomDescription` {intensity 0 = off, levels 6, maximum 8}): Bjørge's dual filter (Siggraph 2015) without a threshold —
energy kept: down chain level l at half the view's extent's level l, its valid corner max(1, shown >> (l + 1)) texels (the shown extent
being the render extent, or the extent after temporal upscaling); downsample = bilinear taps at the destination texel's center × 4 and
at its four diagonal source texels × 1, ÷ 8; the first downsample also weights each tap by Karis' 1 / (1 + exposed luma) and divides by
the weights' sum (a lone bright pixel does not flicker the bloom); upsample = the finer down level + 8 taps of the coarser up level (the
four neighbors one coarse texel away × 1, the four diagonals half a coarse texel away × 2) ÷ 12; taps clamped half a texel inside the
valid corner (no energy from texels outside the shown picture). The output reads up level 0 with the same 8 taps ÷ levels and mixes `color + (bloom − color) × intensity` before the
exposure (the bloom is scene-referred light spread). `ViewOutputs::bloom` = the finest up level.

**Grading LUTs** (`Scene::add_grading_lut(span<const float>)` → `GradingLutHandle`, `remove_grading_lut`, `grading_lut_ready`;
`SceneDescription::maximum_grading_luts` 2, `grading_lut_size` 32 in [2, 64]; `ViewDescription::grading`): size³ RGB texels, red fastest;
each holds the graded color of its coordinates in a **log2 encoding** v = (log2 x + 15) / 23 over [2^−15, 2^8] (`grading_shaper()`), so
`identity_grading_lut()` holds its own coordinates and an identity LUT reproduces the ungraded picture to rounding; the shader filters
trilinearly in float and decodes with exp2(23 v − 15). The LUT applies to the exposed scene-referred color before the tonemapper (a
look independent of the display; the same LUT on SDR and HDR outputs). LUTs live in one storage buffer of the scene, uploaded through the
geometry staging budget in pieces (`GeometryTarget::GRADING_LUTS`); a view grades only once the whole LUT is uploaded (until then the
ungraded picture); a view naming a removed LUT is refused when the frame is declared.

**Lens** (`LensDescription`): vignette = the cos⁴ law (cos²θ = 1 / (1 + k² r²), r the distance from the center relative to the
half-diagonal, k² = 1/√(1 − v) − 1 so the corners keep 1 − v); chromatic aberration = red read r × amount output pixels outward, blue
inward, green in place (bilinear, within the shown corner); grain = c × (1 + g × (hash − 0.5)), a hash of the output pixel and the frame
(`grain_noise()`), after the exposure and before the grading.

**Decisions.** (1) R11 split in three (above). (2) HDR through BT.2390's EETF on the largest component, the tonemappers SDR only (Unreal
and Frostbite map to the display in the output transform; a per-channel EETF would shift hues). (3) Grading LUT texels in a log2 shaper
over 23 stops: a first draft stored linear values, whose trilinear interpolation bent an identity LUT by up to 2 % between texels. (4)
LUTs are scene objects in a storage buffer filtered in the shader (exact bits on both GPUs, no 3D image or sampler, uploads through the
existing staging budget). (5) The histogram is cleared by its own transfer pass (the graph orders and synchronizes it) rather than by a
fill and a hand-written barrier inside the compute pass. (6) Metering = a single invocation summing 256 bins in a fixed order (exact on
both GPUs and the CPU) rather than a parallel reduction: 256 adds. (7) Defaults keep the R11a picture to the bit (intensity 0, manual
exposure, ACES fitted, SRGB): the post chain costs nothing unless asked for.

**Deviations.** Depth of field and motion blur moved to R11c. No local exposure (Unreal's local exposure, R14 if measured worthwhile), no
lens flares or streaks, no film-like grain sizes (one pixel), no 3D-image LUT path (a storage buffer filtered in the shader), no presentation
of HDR outputs (no swapchain here: R13's presentation bridge; the outputs' bits are tested against the CPU).

**Tests.** post_test.cpp (gfx_renderer_tests, 7 CPU): the tonemappers' published points (ACES fitted, AgX, PBR Neutral keeping colors
below 0.76), PQ against ST 2084's published values (100 cd/m² → 0.50808, 1000 → 0.75183) and its inverse, BT.2390's mapping (exact below
the knee, monotonic, the peak reached), every output encoding, an identity LUT giving the color back (8-bit coordinates exact, any value
within float rounding) and a gain LUT, metering (fractions, bins, target, adaptation at either rate, first frame at its target), the
cos⁴ vignette and the grain's statistics. post_gpu_test.cpp (gfx_renderer_gpu_tests, 11 × 2 GPUs, validation + synchronization
validation): `TheOutputEncodesEachTonemapperAndDisplayAsTheCpuDoes` (the emitter grid, 2^−5 to 2^7 in every hue, through every tonemapper
on SRGB and HDR10/scRGB at two peaks and paper whites: every pixel within a step of the CPU's encode_output() of its read-back color —
largest 0.48–0.56 of an 8- or 10-bit step, 0.75–0.94 of a half-float step); `HdrOutputsKeepPaperWhiteAndReachThePeak` (an exposed 1 =
PQ(203) on HDR10, 203/80 on scRGB; a patch far past the display = its peak); `AutomaticExposureMetersTheHistogramAndAdapts` (histogram =
the CPU's binning of the read-back color, target and EV100 to 1e-4, the first frame at its target, sixteen times brighter adapted at the
light's rate, back at the dark's, the output using each frame's exposure); `MeteringIgnoresTheDarkestAndBrightestPixels` (the grid on
black: 32 bins filled, black pixels not counted, two pairs of fractions 4.7 stops apart, each the CPU's of the read-back histogram);
`BloomKeepsTheEnergyAndSpreadsLikeTheCpuReference` (the finest up level within 1 % of the peak of the CPU's chain in double, its
energy at a negligible exposure the color's within 1 % — 197.0 / 198.4 red —, at exposure 0.5 the Karis weights' share: 115.9 / 198.4);
`BloomAtARenderScaleReadsOnlyTheShownCornerAndTheOutputMixesIt` (render scale 0.5: the CPU's chain of the 64 × 48 corner alone, within
0.0035 of a peak 3.4; the output's eight taps ÷ levels × exposure within 0.50–0.56 of a step); `GradingLutsGradeAsTheCpuDoes` (an identity
LUT = the ungraded picture, permuted channels permuted, a curve = the CPU's graded(); a 128 KiB staging budget uploads a 32³ LUT in 3
frames, ungraded until whole); `LensEffectsFollowTheirDefinitions` (vignette and grain per pixel against vignette_factor()/grain_noise(),
a new grain pattern each frame, chromatic aberration at render scales 1 and 0.5 against the CPU's taps of the read-back color within 2
steps, fringes shown); refusals (bloom, lens, display, metering ranges, LUT sizes, frame time, a removed LUT at add_view and at declare);
`PostProcessedPictureAgainstItsReference` (post_processed.png: automatic exposure, bloom, a warm LUT, vignette, AgX; Intel against the RTX
reference ΔE p99 0.21, SSIM 0.9998); `ThePostPassesAreMeasured`. `RendererAllocationTest.PostProcessedFramesAllocateNothing` (every
post effect, HDR10 + AgX on one view whose render scale changes every frame, PBR Neutral on another: 0 allocations, 0 history remakes).
The renderer's 148 earlier GPU tests pass with their references unchanged (the post chain at its defaults is R11a's output pass).

**Mutations** (scratchpad r11b_mutate.py, r11b_mutate2.py): 34, all caught — AgX replaced by ACES, PBR Neutral without its
desaturation, the display mapping left out or applied per channel, HDR10 without BT.2020 primaries, scRGB's reference white 100,
PQ's m1 off by 1 %, the view's paper white ignored; the histogram shifted three stops, black pixels counted, the fractions ignored, the
compensation's sign flipped, the adaptation rates swapped, the first frame adapting from EV100 0, the frame time ignored, the exposure
without the lens factor 1.2, the output using the manual exposure, the histogram cleared to ones (a first version, not cleared at all,
did not build: `-Werror` saw the recorder unused); the Karis weights left out, the downsample's taps weighted alike, the upsample
without the finer level, the bloom levels' corners taken from the image instead of the shown picture, the bloom not divided by its
levels, the output's bloom taps weighted alike; grading before the LUT is whole, a LUT counted whole at once, grading reading the first
slot, without the blue interpolation, the shaper off by a stop; the vignette's k² = v, the grain the same every frame, blue moved
outward too, the chromatic shift not scaled to the color's texels; bloom levels past the maximum accepted, a removed LUT accepted at
declare. Four tests were made stronger for them before the round: metering over twelve stops (the uniform wall filled one bin: the
fractions were invisible), the histogram compared bin by bin both ways, the bloom and the output's mix at render scale 0.5, chromatic
aberration at render scale 0.5, the paper white varied (80 to 300 cd/m²).

**Measurements** (ThePostPassesAreMeasured, Release, no validation, 1920 × 1080, the test scene with GTAO and temporal
anti-aliasing, every post effect: automatic exposure, bloom of 6 levels, a 32³ LUT, vignette, chromatic aberration, grain, AgX; 20
frames after 12):

| Pass | Intel UHD | RTX 5060 |
|---|---|---|
| clear the histogram + histogram + meter | 0.89 ms | 0.06 ms |
| bloom (6 down, 5 up) | 0.77 ms | 0.12 ms |
| output (every effect) | 3.04 ms | 0.21 ms |
| **post chain** | **4.70 ms** | **0.39 ms** |

The first downsample (0.39 ms Intel) and the finest upsample (0.21 ms) are most of the bloom; the output pass reads the LUT's eight
texels as 24 storage-buffer floats and the color three times (chromatic aberration). A first version of the measurement read nothing
back: the graph culled the output and bloom passes (nothing read them) and only the exposure passes were timed (they write a history).

**Test counts.** 2714 (+ 31); Debug 2713/2714, Release 2713/2714 (in each, GpuXpbdWaterObstaclesTest.FencesLetThroughWhatTheirGapsAreWorth/
Device0 timed out under the full run's load, as in R5–R8; alone it passes in 57.6 s Debug, 60.1 s Release). Commit 2f27581.

#### R11c as built (2026-12-26)

**The chain** (each SHADED view; A31's gather depth of field and tile-based motion blur): the shown color (the temporal output, else the
color's render-extent corner) → depth of field (`renderer_depth_of_field.comp`: mode 0 circles of confusion, mode 1 tiles, mode 2 the
gather) → motion blur (`renderer_motion_blur.comp`: mode 0 tiles, mode 1 the gather) → R11b's exposure, bloom and output. Both work on
the shown picture (after temporal anti-aliasing and upscaling) in view-sized images, valid in the shown corner; they read the render
extent's depth and motion vectors through the render pixel under each shown pixel (`min(⌊(p + ½) × render / shown⌋, render − 1)`). Off
(f-number 0, shutter 0, the defaults) they add no pass: **every earlier reference picture is unchanged**.

**Depth of field** (`DepthOfFieldDescription`: f-number, focus distance, sensor height, maximum radius). A thin lens: the focal length
f = sensor height / 2 / tan(fov / 2) (`focal_length()`), the circle of confusion of a point at distance d is
f² / (N (F − f)) × (d − F) / d × shown height / sensor height pixels (`circle_of_confusion_scale()`, `circle_of_confusion()`), signed
(negative in front of the focus), clamped to the maximum radius; the background (no depth) takes the scale itself (a point infinitely
far). Linear distances come from the projection's z and w rows, (depth × a + b) / (depth × c + e), signs chosen so the denominator is
positive; the circles image (RG32F) holds each shown pixel's circle and distance (`ViewOutputs::circles_of_confusion`). Tiles of
`RENDERER_DEPTH_OF_FIELD_TILE` (32) pixels keep their largest |circle| (a workgroup of 8 × 8 a tile, each invocation a 4 × 4 block);
each pixel takes the largest of its 3 × 3 tiles as its gather radius (the radius is at most a tile: static_assert). Under half a pixel
the pixel is copied. The gather takes `RENDERER_DEPTH_OF_FIELD_SAMPLES` (48) offsets of a Vogel disk (golden angle, radii √((i + ½) / n))
× the radius, rounded to pixels; the disk is computed once in C++ (`depth_of_field_disk()`, in doubles) and written into the generated
`records.glsl` as `RENDERER_DEPTH_OF_FIELD_DISK`, so the CPU reference and both GPUs use the same floats. Two layers: a sample nearer
than the pixel by more than `RENDERER_DEPTH_OF_FIELD_DEPTH_MARGIN` (2 %) is foreground (its own circle, an opacity of Σ weight × R² / n,
capped at 1), any other is background with its circle limited to the pixel's own — so a sharp surface takes nothing from the blurred
background behind it, and a blurred foreground spills over what is behind it up to its circle. A sample's coverage is
clamp(size − distance + ½, 0, 1), its weight coverage / max(size², ¼); the result is the background's average mixed toward the
foreground's by the opacity. Orthographic cameras are refused (no lens).

**Motion blur** (`MotionBlurDescription`: shutter in [0, 1] of a frame, maximum radius). McGuire et al. 2012's reconstruction filter: a
pixel's half streak V = motion × shutter / 2 × shown width / render width (the motion vectors are render pixels a frame), clamped to the
maximum radius. Tiles of `RENDERER_MOTION_BLUR_TILE` (32) keep their longest V (on a tie the first pixel in row order; a workgroup a
tile); each pixel takes the longest of its 3 × 3 tiles as the dominant direction. Under half a pixel (|V|² < ¼) the pixel is copied, so
a still picture is unchanged to the bit. Else `RENDERER_MOTION_BLUR_SAMPLES` (15) samples at t = −1 + 2 (i + 1) / 16 along the dominant
V, the middle one skipped (the pixel itself, weight 1 / |V|); each sample weighs a soft depth comparison over
`RENDERER_MOTION_BLUR_DEPTH_EXTENT` (2 %) of the pixel's distance: in front × cone of the sample's streak + behind × cone of the
pixel's + 2 × the cylinders' product (McGuire's three cases).

**Decisions.** (1) Both after temporal anti-aliasing, at the shown resolution (rather than Unreal's depth of field before TAA): they read
a stable, anti-aliased picture, the temporal history never holds blur it would reject, and their cost follows the display, not the
render scale. (2) Depth of field before motion blur (Unreal's order): the lens blurs what the shutter saw. (3) Gather, not scatter
(Jimenez 2014's family; sprite scatter costs too much on the Intel GPU), with the two-layer weighting in place of a separate
foreground pass. (4) The disk shared as a generated table rather than computed in each shader (sin/cos differ between GPUs: the CPU
reference would only be close). (5) Tile passes one workgroup a tile with a shared-memory reduction: the first version (one invocation a
tile reading its 1024 pixels) took 0.26 ms on the RTX for motion blur's tiles, now 0.07 ms. (6) Refused: orthographic cameras with depth
of field, a focus within the focal length, radii outside [1, 32], shutters outside [0, 1].

**Deviations.** No bokeh shapes (a round disk only), no cat's-eye vignetting of the disk, no separate near-field half-resolution pass;
no per-object motion blur controls, no camera-only motion blur. The depth of field's gather is 15.5 ms at 1080p and a 32-pixel radius on
the Intel UHD (1.03 ms on the RTX): a half-resolution gather (Jimenez 2014) would cut it about four times; left to R14's performance
gates, recorded as a follow-up.

**Tests.** CPU: `PostReferenceTest.CirclesOfConfusionFollowTheThinLens` (focal length, the scale against f² / (N (F − f)), signs,
clamps, the background, the disk's radii); `RendererShaderTest.TheIncludeDefinesTheLibrarysConstants` reads `RENDERER_DEPTH_OF_FIELD_DISK`
back from `records.glsl` (every float equal to the CPU's, radii √((i + ½) / n)) and the new constants. GPU (`BlurGpuTest`, both GPUs,
validation on): `CirclesOfConfusionFollowTheThinLens` (every pixel's circle and distance against the thin lens on the read-back depth:
within 8e-8 px Intel, 0 RTX; 689 in-focus pixels under 0.0034 px); `DepthOfFieldGathersAsTheCpuReference` (the CPU's gather of the
read-back color and circles, within the half-float output's rounding: 9.4e-4 relative, 27 427 channels changed); `DepthOfFieldTilesKeepTheirLargestCircleWhereverItIs` (a near square only in the lower half of one tile: the gather spreads it over 523 wall pixels, as the CPU's; 0 channels apart); `InFocusSurfacesStay
SharpAndBlurredForegroundsSpillOver` (the in-focus red squares take no blue from the wall behind, the near bar's light spills beside it
up to its clamped 10-pixel circle and not beyond); `StillPicturesAreUnchangedToTheBit` (motion blur's color = the color, the output = the
output without it); `MotionBlurGathersAsTheCpuReference` (the CPU's gather of the read-back color, motion vectors and depth, the bar's
4.1-pixel half streak clamped to 3: within 7.1e-4 relative); `MovingObjectsSmearOverTheShutterAndStillForegroundsStaySharp` (the bar
smeared by its half streak on each side, not more; a still red square in front of the wall moving 10 pixels a frame unchanged, no blue in it);
`UpscaledViewsBlurWithTheRenderPixelsUnderTheShownOnes` (render scale 0.5 with temporal upscaling: circles from the render pixel under
each shown pixel on the shown height, the depth of field's gather of the temporal output, motion vectors × 2 before motion blur
gathers the depth of field's color — every channel within rounding of the CPU's); refusals; `DepthOfFieldAndMotionBlurPictureAgainst
ItsReference` (lens_blur.png: the test scene focused on the sphere, the cube moving, temporally anti-aliased; Intel against the RTX
reference ΔE p99 0.52, SSIM 0.9999); `TheBlurPassesAreMeasured`. `RendererAllocationTest.PostProcessedFramesAllocateNothing` now also
runs depth of field and motion blur (0 allocations).

**Mutations** (scratchpad r11c_mutate.py): 24, run on the RTX 5060 against the tests meant to see each; **23 caught, 1 equivalent**. Depth of field: circle sign reversed, background circle 0, tiles not dilated, a tile reducing half its blocks (missed by the gather test, whose scene has the same largest circle in both halves of every tile: `DepthOfFieldTilesKeepTheirLargestCircleWhereverItIs` added — a near square in the lower half of one tile only, 523 wall pixels taking its red), disk offsets truncated, background samples not limited to the pixel's circle, foreground opacity without its share, no depth margin for the foreground, circles read at the shown pixel's depth. Motion blur: velocities not clamped, tiles not dilated, a tile keeping its first block, the middle sample taken, sample times shifted, samples behind spread by their own motion (missed by the smear test, whose wall moved half a pixel of streak: its wall now moves 10 pixels a frame, a 2.5-pixel streak), the pixel's own weight 1. The view code: velocities not scaled to shown pixels, circles on the render height, motion blur reading the color before depth of field, the distance rows' sign check reversed, a shutter above 1 accepted, a focus within the focal length accepted; the CPU's focal length of the whole sensor. Equivalent: *still pictures gathered* (the copy path skipped) — a dominant velocity under half a pixel rounds every sample's offset to 0, so the gather reads the pixel itself and returns it to the bit: the copy path is a shortcut, not a different result.

**Measurements** (TheBlurPassesAreMeasured, Release, no validation, 1920 × 1080, the test scene with temporal anti-aliasing, f/1.4
focused at 7.2 m on a 0.35 m sensor with a 32-pixel maximum radius, a half-open shutter, the cube moving; 20 frames after 12):

| Pass | Intel UHD | RTX 5060 |
|---|---|---|
| circles of confusion | 0.45 ms | 0.04 ms |
| depth of field tiles | 0.88 ms | 0.07 ms |
| depth of field gather (48 samples) | 15.52 ms | 1.03 ms |
| motion blur tiles | 1.44 ms | 0.07 ms |
| motion blur gather (15 samples) | 1.48 ms | 0.06 ms |
| **depth of field + motion blur** | **19.77 ms** | **1.27 ms** |

**Test counts.** 2737 (+ 23: the CPU thin-lens test, 11 GPU tests × 2 GPUs); Debug 2737/2737 (24 min), Release 2626 passed and 111 skipped (Debug-only and opt-in tests), none failed (19 min).

### R12 — transparency, extended materials, particles, decals, volumetrics (started 2026-12-27)

#### R12a as built (2026-12-27)

R12 is split in four committed steps: **R12a** transparency (this one), **R12b** transmission/refraction and the extended material
models (clearcoat, sheen, anisotropy, iridescence, transmission, volume, dispersion), **R12c** particles and decals, **R12d** volumetrics
(froxel fog, volumetric clouds).

**Decision (options and recommendation taken).** How transparent (BLEND) surfaces are drawn:
1. *Forward pass sorted per object* (the classic): wrong wherever objects overlap or intersect; a second shading path to keep equal to
   the deferred one.
2. *Weighted blended order-independent transparency* (McGuire–Bavoil 2013): one pass, but an approximation whose colors depend on
   depth-weight tuning; never exact.
3. *Per-pixel lists / k-buffers*: exact up to k, atomics and memory proportional to the depth complexity, forward shading again.
4. **Depth peeling into visibility layers, each resolved and shaded by the opaque passes' pipelines (recommended, taken)**: exact per
   pixel for the nearest K transparent surfaces (K = `TransparencyDescription::layers`, default 4, at most 8), intersecting surfaces
   sorted per pixel, and a layer's surface shaded to the bit as the same surface opaque (same resolve, same classification, same shade
   pipelines, same clusters, shadows, sky and probes); the cost is K raster + resolve + shade passes on the view's transparent draws.

**As built.**
- *Culling.* `renderer_cull.comp`: an instance whose material is BLEND goes to the transparent lists (`RENDERER_TRANSPARENT_LISTS` 2:
  single-sided, double-sided) after the `RENDERER_DRAW_LISTS` of the pass that tests every instance (mode 0 single pass, mode 2 second
  phase), counts at `RENDERER_TRANSPARENT_LIST_COUNTERS` 20/21 and `RendererCounter::TRANSPARENT_DRAWS` 19
  (`ViewCounters::transparent_draws`). Transparent instances are frustum and occlusion tested like the others, but never drawn by the
  first phase, never counted VISIBLE and set no visibility bit: they hide nothing. Shadow views (cascades, `renderer_virtual_cull.comp`)
  skip them: they cast no shadow. `Scene::traced_instances` leaves them out (rays meet no transparent surface); a material changing
  to or from BLEND counts as a change of what is traced.
- *Peel* (`renderer_transparency_peel.frag` on the visibility vertex shader, pipelines per transparent list, depth GREATER written):
  layer k keeps at each pixel the nearest transparent fragment nearer than the opaque depth and farther than layer k − 1's depth
  (strict comparisons), into its own visibility buffer + depth.
- *Resolve and shade.* The opaque resolve (with a new `coverage` output: the material's opacity; where the layer has no surface it writes
  only the coverage 0 — the shading skips background pixels, nothing else reads them) and
  the shade pipelines (UNLIT and STANDARD tiles; no background) on each layer, its own counters and tiles cleared by a prepare pass.
  Layers get no screen-space or traced ambient occlusion, reflections or traced shadows (the opaque surfaces' passes); contact shadows
  march the layer's own depth; no virtual-texture feedback from layers.
- *Composite* (`renderer_transparency.comp`): mode 0 accumulates each layer front to back (single-precision accumulation:
  rgb += T α c, T ×= 1 − α; the first layer initializes every pixel, later layers touch only the pixels they cover), mode 1 writes
  color = rgb + T × opaque; the TRANSPARENCY_LAYERS debug view colors pixels by their layer count over the opaque gray (the shaders
  see it as SHADED until the composite).
- *Motion and depth for what follows* (found by the moving-bars test, see Tests). Where the first layer's coverage reaches
  `RENDERER_TRANSPARENCY_MOTION_COVERAGE` 0.5, the composite writes its motion vectors and depth in place of the opaque surface's
  (`ViewOutputs::motion` is that "scene motion"): temporal anti-aliasing reprojects the transparent surface (and takes each pixel's
  motion from its nearest neighbor by that depth) and motion blur streaks it. With the opaque surface's motion the moving bars' temporal
  output was 2.45 times one sample a pixel's error (2.0 with the reactive mask alone); with the layer's motion but the opaque depth, the
  neighbor chosen by depth missed the bars' edges.
- *Reactive mask* = 1 − T less the first layer's coverage where its motion is followed (the part of the pixel the motion vectors do not
  describe). The temporal pass makes the current share at least mask × `RENDERER_TEMPORAL_REACTIVE_SHARE`, **1.0** as FSR 2's mask
  (a mask of 1 discards last frame's picture); measured on faint bars (opacity 0.3, the wall's motion): near trail 0.0484 without the
  mask, 0.0426 with a factor 0.6, 0.0363 with 1.0 (error 3.76, 3.31 and 2.85 times one sample a pixel's).
- *Outputs.* `ViewOutputs::opaque_color`, `reactive`, `transparency_layers`, `layer_visibility/depth/color/coverage[8]`; `motion` is
  the scene motion above (the opaque surfaces' where no layer is followed).
- *Refusals.* More than 8 layers; BLEND on virtualized geometry (add_instance, set_material, update_material: transparency draws ordinary
  meshes only).

**Deviations.** Coplanar transparent surfaces at the same depth keep one; surfaces beyond the K-th layer at a pixel are not seen; no
transparency in reflection-probe captures or path-traced views; depth of field and motion blur see transparent surfaces at the opaque
depth behind them (motion blur follows the first layer where it is mostly opaque); no virtual-texture feedback from layers (their tiles are requested by opaque surfaces only); transparent virtualized
geometry refused.

**Tests.** `tests/renderer/transparency_gpu_test.cpp` (13 × 2 GPUs, synchronization validation on):
- *peeling*: stacked rectangles (some behind the wall or behind an opaque square) — every pixel's layers (4 and 2) are its k-th nearest
  transparent surfaces in front of the opaque one, coverages the materials' opacities, counts capped at the layers: 0 wrong;
  *intersecting surfaces* (a rectangle facing the camera, one turned 35° through it) — the first layer the nearer by ray casts at
  every pixel, 3064 pixels, 0 wrong;
- *composite*: the output against the layers composited on the CPU from their read-back colors and coverages (largest difference
  6.76e-4) and the reactive mask against its formula;
- *shading*: a transparent sphere's first layer against the same sphere opaque (1336 pixels, 0 channels apart), a pane likewise;
- *hides nothing, casts no shadow*: a wide pane in front of the camera and under the sun — the opaque color (cascaded shadows) equal to
  the bit to the scene's without it, as many instances occluded, the pane drawn by the transparency and never by the first phase;
- *double-sided surfaces*: a double-sided box gives two layers inside its outline, a single-sided one one;
- *debug view*: TRANSPARENCY_LAYERS colors by layer count, the shaded picture elsewhere;
- *not traced*: the traced instances leave transparent ones out; a material turned from BLEND to SOLID is a trace change and its
  instance is traced from then on;
- *refusals*: more than 8 layers; BLEND on virtualized geometry (`GeometryRendererTest`, add/set/update);
- *no layers*: `layers = 0` draws no transparent surface;
- *moving bars under temporal anti-aliasing*: bars of opacity 0.9 moving 1.3 pixels a frame — temporal output 0.97 × one sample a
  pixel's error against 4 × 4 supersampling, nothing far from them lit; bars of opacity 0.3 (the wall's motion, reactive 0.3) — the
  trail just behind them below 0.042 through T and the error below 3.3 × one sample's (0.0363 and 2.85 with the mask, 0.0484 and 3.76
  without: the bounds sit between);
- *picture* `references/transparency.png` (RTX 5060; Intel UHD within ΔE p99 0.35, SSIM 0.9998) and the debug view's
  `references/transparency_layers.png`; the measurement below.
The renderer's allocation test draws two transparent instances (0 allocations a frame); the include test compares the new
constants.

**Mutations** (scratchpad r12a_mutate.py: each test listed must fail): 22, 21 caught, 1 equivalent. Caught: transparent instances
drawn as opaque, counted visible; the peel ignoring the opaque depth, ignoring the previous layer, keeping the previous layer's
depth (≤); coverage not the opacity; accumulation over instead of under, transmittance kept, the opaque color not seen through, the
first layer skipping its empty pixels; the layer count not capped; the reactive mask ignored; the motion never following the first
layer; the scene depth always the opaque surfaces'; the layers' metallic-roughness tiles not shaded; double-sided transparent
surfaces culled; too many layers accepted; transparent instances traced; a material turned transparent not a trace change;
transparency accepted on virtualized geometry; the layers' debug view seen by every shader — not caught at first (the test
compared the composite with the same frame's opaque color), caught once the test also compares the debug view's opaque color and
counts with the shaded view's to the bit. **Equivalent**: cascades not skipping transparent instances — every view's draw buffer
has room for the transparent lists and cascades draw only the opaque ones, so the skip only saves draws nobody makes.

**Measurements.** Release, no validation, the test scene at 1920 × 1080 with four layers (a sphere, a pane, a box, a ring of
glass among the opaque objects), temporal anti-aliasing on, 24 frames timed after 8, every layer's passes summed:

| Pass | Intel UHD | RTX 5060 |
|---|---|---|
| prepare (4) | 0.01 ms | 0.01 ms |
| peel (4) | 1.41 ms | 0.06 ms |
| resolve (4) | 9.38 ms | 0.62 ms |
| shade (4) | 0.71 ms | 0.08 ms |
| accumulate (4) | 1.48 ms | 0.15 ms |
| composite | 2.46 ms | 0.11 ms |
| **transparency** | **15.45 ms** | **1.03 ms** |

Before measuring, a layer's resolve wrote the whole thin G-buffer of its empty pixels and later layers' accumulation passes rewrote
every pixel (23.07 / 1.46 ms): empty pixels now write only their coverage, and a later layer leaves the pixels it does not cover
alone. The resolve of a layer still walks every pixel of the view (the opaque resolve's tile classification); resolving only the
peeled pixels' tiles is left to R14.

**Test counts.** 2765 (+ 28: 13 transparency tests × 2 GPUs, the refusal on virtualized geometry × 2; the debug-view, allocation
and include tests extended). Both runs overlapped another session's full suites on the same GPUs: Debug 2754 passed or skipped, 11
failed (10 water simulation tests timed out on both GPUs, the compile launcher's held-file test); Release 2649 passed, 111 skipped, 5
failed (a water test's timeout, two segmentation faults at the start of a GPU test — GpuXpbdTest and this phase's
ALayerIsShadedAsTheSameSurfaceOpaque on the Intel GPU —, the shared-mutex timing, a TetGen cook). Run again alone, every one passes
(the transparency test 5 times out of 5) except the water fence test pair, which timed out again while the other session's GPU tests
ran; this phase changes no physics or water code, and the suites ran again on the tree merged with main.

**On the tree merged with main** (8a3a44f and 255832d: the water's simulation `gfx::water` and its drawing `gfx::water_renderer`, 2809 tests), alone on the GPUs: Release 2698 passed and 111 skipped, none failed (14 min); Debug 2807 of 2809 (25 min) — the two were GpuXpbdWaterObstaclesTest.FencesLetThroughWhatTheirGapsAreWorth's timeouts beside the whole suite, as in every full run since R3; alone they pass (51 and 60 s).

#### R12b1 as built (2026-12-27)

R12b is split in two committed steps: **R12b1** the layered material models that change how a surface reflects (clearcoat, sheen,
anisotropy, iridescence) and KHR_materials_specular's textures (this one), **R12b2** the ones that let light through it (transmission,
volume, dispersion: they need the scene behind a surface, which the transparency layers give).

**Decisions (options and recommendation taken).**
- *Where the extension values live.* (1) A separate extension table with its own capacity and scatter; (2) **the material record grown
  to 192 words, its 64 core words unchanged and a 128-word extension block after them (`RENDERER_MATERIAL_EXTENSION_WORD` 64), read only
  for the extensions its `extensions` flag bits name (recommended, taken)** — one record, one upload path, about 2 MiB at 4096 materials.
- *How the shading finds them.* (1) Branches in the STANDARD pipeline (every standard pixel pays the registers and the code); (2) **a
  GPU-only shading model EXTENDED, classified into its own tiles and shaded by a second SPIR-V module of the same shade pass
  (`renderer_shade_extended.comp` = `renderer_shade.glsl` with `RENDERER_EXTENDED_SHADING`) (recommended, taken)** — the standard
  pipeline's code is unchanged. A STANDARD material using a clearcoat, a sheen, anisotropy or iridescence is EXTENDED in its record;
  descriptions cannot ask for EXTENDED; UNLIT materials ignore their extensions; specular textures keep a material STANDARD (they only
  change the G-buffer's F0 and F90).
- *The G-buffer.* **One RGBA32_UINT target (`RENDERER_EXTENSION_FORMAT`), written only at extended pixels and declared only while the
  scene holds a live extended material (`Scene::extended_materials()`)** (recommended over a target always present: scenes without the
  models pay nothing). Words: x = sheen color + sheen roughness (unorm8 × 4), y = coat factor, coat roughness, anisotropy strength,
  iridescence factor (unorm8 × 4), z = the coat's normal (two 12-bit octahedral snorms) | the film thickness's half-float low byte << 24,
  w = the anisotropy's tangent (likewise) | its high byte << 24; the film's index is read from the record in the shade pass.
- *Push constants.* ShadePush was at the 128-byte limit: the comparison sampler moved to specialization constant 7 (`SHADOW_SAMPLER`),
  freeing the word for `extension`.
- *Coat energy.* glTF's suggested implementation lets 1 − c·F_c(n_c·v) of the light through the coat; under a white furnace a rough
  coat then lost up to 76 % of the light at grazing angles (measured: the coat's albedo there is far below the Fresnel it takes).
  **Taken: OpenPBR's albedo scaling** — the layers below keep 1 − c·E_c(n_c·v), E_c the coat's directional albedo (the DFG table at the
  coat's roughness, F0 `RENDERER_CLEARCOAT_F0` 0.04) — exact in the furnace, as the sheen's.
- *Sheen.* Charlie's distribution with Neubelt's visibility (Filament's choice; Estevez–Kulla's Λ visibility was tried on the CPU and
  also integrates above 1 for smooth sheens at grazing views: 2.6 at n·v = 0.05, sheen roughness 0.1); the albedo E in the DFG table's
  blue channel (summed on a 64 × 64 midpoint grid by the table pass, as `shading::sheen_albedo()` on the CPU), **clamped at 1** so the
  layers below never get a negative share; the layers below keep 1 − max(sheen color)·max(E(n·v), E(n·l)) per light and
  1 − max·E(n·v) of the environment.

**As built.**
- *Scene.* `ClearcoatDescription`, `SheenDescription`, `AnisotropyDescription`, `IridescenceDescription`, `MaterialDescription::
  extension_textures` (12 slots by `ExtensionTextureSlot`; TRANSMISSION and THICKNESS refused until R12b2; extension textures follow the
  mesh's coordinates — WORLD_XZ refused); every value checked with the others; `GpuMaterialExtension` (specular color and reflectance,
  coat, sheen, anisotropy strength and its rotation's cosine and sine, iridescence factor, index, thickness range, 12 texture slots);
  enums `MaterialExtension` (bitmask: SPECULAR, CLEARCOAT, SHEEN, ANISOTROPY, IRIDESCENCE), `ShadingModel::EXTENDED`,
  `RendererCounter::EXTENDED_TILES`, `DebugView::MATERIAL_EXTENSIONS`, `RENDERER_SHADING_MODELS` 4; the generated include has the
  extension record's loader and the new constants.
- *Resolve.* Specular textures: F0 = min(reflectance × color × color texel, 1) × factor × factor texel's alpha, F90 = factor × alpha.
  Extended pixels: every extension texture read at the mesh's coordinates; the coat's normal map in the mesh's tangent frame scaled by
  `normal_scale` (without one the coat follows the geometric normal); the coat's roughness gets the same specular anti-aliasing as the
  base's; the anisotropy direction (texture red-green, (1, 0) without one) turned by its rotation, made perpendicular to the shading
  normal; the film's thickness from the thickness texture's green between the range (the maximum without one).
- *Shade (EXTENDED).* `extended_lobes()`: the base's specular albedo mixed toward the film's reflectance by the iridescence factor
  (Belcour–Barla evaluated at n·v), αt = α + (1 − α)s², αb = α, the coat's attenuation and albedo, the sheen's view albedo.
  `shade_lobes()`: diffuse × the sheen's per-light scaling, plus the sheen lobe from the diffuse direction; the specular lobe
  (anisotropic GGX with Heitz's visibility, widened by the light's size on both axes with their normalization, or isotropic) with its
  Fresnel mixed toward the film's, × the sheen's scaling; all of it × the coat's attenuation, plus the coat's GGX lobe (its own normal
  and roughness, widened as the base's). Environment: the base's terms × the sheen's view scaling, plus the sheen's albedo × the
  irradiance, all × the coat's attenuation, plus the coat's reflection of the environment along its own normal at its own roughness
  (specular occlusion with its own α); an anisotropic lobe reflects the environment along its bent normal; emission under the coat.
- *Table pass.* The DFG table's blue channel holds the sheen albedo (`sheen_albedo_entry()`).
- *Transparency layers.* A layer's resolve writes its own extension target when the view has one; the layer's shade runs the EXTENDED
  pipeline on its EXTENDED tiles.
- *Outputs.* `ViewOutputs::material_extensions` (invalid while the scene holds no extended material).
- *Debug view* MATERIAL_EXTENSIONS: gray tinted by each extension's factor (coat red, sheen green, anisotropy blue, iridescence yellow).

**Deviations.** For area lights the coat takes the base's representative point (its half vector from the base's specular direction);
the sheen's environment light is the irradiance (no Charlie-prefiltered cube); the film is evaluated with the base's mixed F0 at n·v
(not per light); screen-space and traced reflections replace the coat's environment reflection too; extension textures cannot be
world-mapped; the film's index fades over its first 30 nm (the paper's form) and the interfaces' product is not floored at 1e-5 (the
sample viewer's floor left 0.006 of extra reflectance on a film of no thickness); the renderer_assets bridge has no MaterialAsset →
MaterialDescription mapping (it never had one: applications fill descriptions from MaterialAsset v2's fields).

**Tests.**
- CPU (`shading_test.cpp`, 6): the sheen and anisotropic distributions integrate to 1 over projected half vectors; isotropic
  anisotropic lobes are GGX's; the sheen albedo's grid against a finer one, within [0, 1]; a film of no thickness reflects the base's F0
  and thick films color within [0, 1]; the coat's Fresnel; materials with extensions become EXTENDED, are checked whole (every problem in
  one message), keep specular-only materials STANDARD, and are counted through adds, updates and removals.
- GPU (`lighting_gpu_test.cpp`, `ExtendedMaterialTest`, 7 × 2 GPUs, synchronization validation on): **every extended pixel against the
  CPU's shading of its read-back G-buffer and material extensions** (4816 pixels, every value within 1 % — largest 0.10 % on both GPUs;
  1659 pixels with a coat, 2344 a sheen, 1060 anisotropy, 908 iridescence, under directional lights with and without a disk, points with
  and without a radius and a spot); a white furnace of sheened and coated white bases (1 within 4.9e-4); specular textures in the
  G-buffer's F0 and F90 (the material STANDARD, no extension target); the extension target appearing and disappearing with the scene's
  extended materials; transparent coated layers shaded with their coat (928 pixels, every one brighter than without it); the pictures
  `references/extended_materials.png` and `extended_materials_debug.png`; the measurement below. `LightingTest.TheDfgTableMatchesThe
  CpusIntegration` also checks the sheen channel (largest difference 4.9e-4); the tiles test's scene has a coated sphere (EXTENDED tiles);
  `RendererTest.EveryDebugView` has the new view (`references/material_extensions.png`); the renderer's post-processing allocation test
  draws extended materials opaque and transparent (0 allocations a frame). The anisotropy's rotation: the directions the resolve wrote
  for a sphere turned by 0.6 and π/2 radians make those angles with the unturned ones at every pixel (cosines within 1.1e-3).

**Mutations** (scratchpad r12b_mutate.py; each listed test must fail): 23, all caught. Caught: the sheen table not clamped, read from
the wrong channel, not written; no sheen scaling under lights or of the ambient; the sheen lobe without its visibility; the anisotropic
roughness axes swapped, the widening's normalization dropped; the film ignored by the specular lobe, its second order dropped, its
thickness's high byte dropped; the coat letting everything through, its lobe not widened, its ambient reflection forgotten, emission not
under it; the specular texture's factor and color ignored; the anisotropy's rotation ignored; the coat's factor written as the sheen's;
the layers without their extension target; the EXTENDED tiles shaded by the standard module; extensions keeping materials STANDARD;
extended materials not counted at removal. Found by the first run: the scene had no emissive extended material and the pictures'
tolerance did not see a turned anisotropy on two small spheres — the coated sphere now emits and the rotation test was added; two
mutations left a variable unused (-Werror) and were rewritten. The white furnace cannot see which sheen albedo or which shading module is
used (with albedo scaling every white layered base reflects 1): those mutations are judged by the per-pixel test.

**Measurements.** The extended scene at 1920 × 1080 (`TheExtendedShadingIsMeasured`, Release), GPU time of the resolve and shade passes
with the extensions / with the same spheres STANDARD (no extension target, no EXTENDED tiles):

| Pass | Intel UHD | RTX 5060 |
|---|---|---|
| resolve | 29.45 / 26.24 ms | 1.02 / 1.10 ms |
| shade | 17.13 / 12.33 ms | 0.55 / 0.55 ms |

The extended pixels cost the Intel GPU 4.8 ms more shading (the film's interference and the sheen's table lookups per light) and 3.2 ms
more resolving (twelve extension slots read, a fourth G-buffer target); on the RTX 5060 they cost nothing measurable.

**Test counts.** 2831 (+ 22: 6 CPU tests, 8 GPU tests × 2 GPUs). Debug 2831 of 2831 (38 min); Release 2720 passed and 111 skipped, none
failed (32 min).

**Commit.** 38294ab "Renderer R12b1: extended materials".

#### R12b2 as built (2026-12-27)

The materials that let light through their surface: KHR_materials_transmission, _volume and _dispersion, as Khronos' sample viewer
renders them (a thin refracting surface over the scene behind it).

**Decisions (options and recommendation taken).**
- *What a transmissive surface sees.* (1) Rays traced through the scene (only with a tracer, and slow on the Intel GPU); (2) a separate
  forward pass of transmissive objects after the opaque ones; (3) **the transparency layers of R12a: a transmissive material is
  transparent for the cull (BLEND or the TRANSMISSION flag), its layer's coverage is 1 (the transmitted light is its color), and the
  shading reads a mip chain of the opaque picture at the refracted ray's exit (recommended, taken)** — no new geometry path; the same
  peeled layers, resolve and shade pipelines. Transmissive surfaces cast no shadows and are not traced (as transparent ones).
- *The levels.* (1) Hardware mips generated by blits (another queue usage on the color target, and the graph tracks levels by passes);
  (2) **a compute pass per level, "renderer: transmission levels", level 0 a copy of the opaque color, each level the mean of the texels
  it covers (odd edges take three, as the depth pyramid) within the render extent's corner of a view-sized image (recommended, taken)**
  — made only when the scene holds a transmissive material and the view draws layers (`ViewOutputs::transmission_levels`).
- *The push constants.* The shade pass's were full (128 bytes). (1) A second descriptor; (2) **the photometric tables and the instance
  records, renderer-owned buffers whose bindless indices never change, moved to specialization constants 8 and 9 (`IES_TABLES`,
  `INSTANCES`; the shade pipelines are now made after the scene's buffers) (recommended, taken)**, freeing the two words for the layer's
  transmission target and the levels.
- *Where the per-pixel values come from.* The factor and the thickness vary with textures (TRANSMISSION's red, THICKNESS's green): the
  layers' resolve writes them into a layer-only target `RENDERER_TRANSMISSION_FORMAT` (R16G16_SFLOAT); the index, the attenuation and the
  dispersion are the material's and the shade reads them from the record (`g_material`, and the instance's scale from `g_instance`).

**As built.**
- `MaterialDescription::transmission` (factor in [0, 1]), `volume` (`VolumeDescription {thickness, attenuation_distance,
  attenuation_color}`, thickness in the instance's units: scaled by the instance's scale along each axis), `dispersion` (20 / the Abbe
  number); TRANSMISSION and THICKNESS extension slots accepted; every value checked in one message. A STANDARD material with transmission
  is EXTENDED (`MaterialExtension::TRANSMISSION`, + `VOLUME` with a thickness, + `DISPERSION`); `Scene::transmissive_materials()` counts
  them; the material slot is `blend` for the renderer's other users (traced instances, virtualized geometry's refusal). The extension block
  holds `transmission, thickness, attenuation_distance, attenuation_color, dispersion` (words 72–96).
- Shading (`renderer_shade.glsl`, EXTENDED module only): the diffuse lobe scaled by 1 − transmission; the transmitted light =
  transmission × (1 − metallic) × (1 − the specular lobe's albedo) × base color × volume attenuation × the opaque picture where the ray
  refracted at the surface (`refract(−v, n, 1/ior)`) leaves the volume (thickness along it), projected, read at level
  log2(width) × roughness × clamp(2 ior − 2, 0, 1) between the two levels around it; with dispersion each channel at its own index,
  ior ∓ (ior − 1) × `RENDERER_DISPERSION_SPREAD` (0.025) × dispersion for red and blue (Khronos' spread: the Abbe number exactly);
  attenuation color^(distance / attenuation_distance) per channel (Beer–Lambert). Added under the sheen and the coat. CPU references
  `shading::transmission_roughness`, `transmission_level`, `volume_attenuation`, `dispersion_iors`, `refracted`.

**Deviations.**
1. No punctual light is transmitted through a surface (the sample viewer's specular transmission of lights through thin walls): light
   reaches a transmissive surface's back only through the picture behind it.
2. A transmissive surface sees the opaque scene only: other transparent or transmissive layers behind it are not in the levels (one pane
   seen through another shows the opaque picture behind both).
3. Rays leaving the screen read its edge (clamped), not the environment.

**Tests.**
- CPU (`shading_test.cpp`): the transmission functions against their definitions (no blur at index 1, the level, the attenuation after
  one and two distances, the dispersion's spread = Abbe's number, Snell's law and total internal reflection); `SceneMaterialTest`'s
  checks now refuse a negative thickness (the TRANSMISSION refusal is gone).
- GPU (`lighting_gpu_test.cpp`, `TransmissionTest`, 7 × 2 GPUs, synchronization validation on): **a pane of index 1 shows the picture
  behind it unchanged** (2383 pixels, exactly 0 difference on both GPUs; also at roughness 0.8), and with its specular lobe (index 1.5)
  what the lobe does not reflect (1 − its albedo from the CPU's DFG table with the compensation: within 5.3e-4, at least 0.960 let
  through); **the volume keeps its attenuation color after its distance** (every pixel within 4.1e-4 of the CPU's Beer–Lambert);
  **refraction and dispersion read the picture where Snell's law sends** (each channel against the CPU's refracted ray projected and read
  bilinearly from the read-back opaque picture, a wall of steep triangle waves so that a pixel's shift shows: within 9.2e-4; the rays move
  4.3 pixels, the dispersive colors 1.1 pixels apart); **rough surfaces read the opaque picture's levels** (every pixel against the levels
  made on the CPU from the read-back picture by the pass's rule and read between the two levels around log2(width) × roughness: within
  2.7e-3 at roughness 0, 0.2 and 0.45 — levels 0, 1.52, 3.41 —; contrast 0.40, 0.26, 0.045); transmissive surfaces are drawn by the layers alone (none without layers, the opaque picture never holds them, no levels for a
  BLEND pane); the picture `references/transmission.png` (Intel against it ΔE p99 0.87, SSIM 0.9996); the measurement below. The renderer's
  post-processing allocation test draws a dispersive glass sphere with a tinted volume (0 allocations a frame).

**Mutations** (scratchpad r12b2_mutate.py; each listed test must fail): 12, all caught: transmissive surfaces culled as opaque ones;
refraction by another index; the exit without the instance's scale; the dispersion's colors swapped; the blur not scaled by the index;
the attenuation over a unit distance; the specular lobe's share ignored; the diffuse lobe kept under transmission; the levels
point-sampled; only the lower level read; the volume's thickness dropped by the resolve; no levels made. The first run missed five, all
from loose tests: the wall's gradient was too gentle for a ray moved by a pixel to leave the tolerance (refraction, dispersion) — the
wall is now triangle waves of 8 texels —; the blur test compared contrasts only (point-sampled levels and the lower level alone still
lowered the contrast) — each pixel is now compared with the CPU's levels —; no test let the specular lobe matter (the panes reflected
nothing; the picture's tolerance did not see 4 %) — the clear pane is also measured with its lobe.

**Measurements.** The extended scene with four glass spheres at 1920 × 1080 (`TheTransmissionIsMeasured`, Release), GPU time of the
opaque picture's levels and of the layers' shading, with the spheres transmissive / the same spheres transparent (BLEND: no levels, no
transmitted light):

| Pass | Intel UHD | RTX 5060 |
|---|---|---|
| transmission levels | 0.65 / 0 ms | 0.09 / 0 ms |
| layers' shading | 2.36 / 0.92 ms | 0.094 / 0.070 ms |

The transmitted light costs the Intel GPU 1.4 ms more shading (three refractions and six level reads per dispersive pixel; the shade
pass covers every layer pixel), the levels 0.65 ms; on the RTX 5060 both stay under 0.1 ms.

**Test counts.** 2846 (+ 15: 1 CPU test, 7 GPU tests × 2 GPUs). Release 2735 passed and 111 skipped, none failed (31 min). Debug 2844
of 2846 (40 min): AnimationExample.Street and AnimationExample.StreetOnTheGpu ran past their 900 s while the workstation was locked
(Windows paces a locked session's presentation at a few frames a second; their scripts step 2400 frames) — they did again when rerun
alone under the lock. Their program does not link gfx::renderer and nothing it uses changed in this phase (the same binary passed both
suites at R12b1); they are rerun once the session is unlocked (result in R12c's section).
