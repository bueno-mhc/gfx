# gfx

A C++23 graphics rendering abstraction that models Vulkan's object model (instance, physical device,
device, queues, resources, commands, synchronization) above concrete backends. It is written with
C++ modules and strongly typed numeric handles, is **bindless by default**, and follows **AZDO**
(Approaching Zero Driver Overhead) principles throughout. A companion **platform library** provides
windows and input (actions instead of keys) above SDL3 and GLFW, and plugs into the graphics library
to present frames.

| Library | Import | What it provides |
|---|---|---|
| core | `import gfx.core;` (re-exported by the others) | enumeration machinery, errors, handles, identifiers, native window handles |
| graphics | `import gfx;` | the rendering abstraction and its backends ([below](#gfx)) |
| platform | `import gfx.platform;` | windows, monitors, cursors, events, input devices, action mapping ([Platform library](#platform-library-windows-and-input)) |
| bridge | `import gfx.platform.graphics;` | swapchains for platform windows ([Presenting](#presenting-to-a-window)) |
| render graph | `import gfx.render_graph;` | a frame declared as passes and the resources they use; the graph orders them, places barriers, layouts and semaphores, aliases transient memory, spreads work over queues and records it in parallel ([Render graph](#render-graph)) |
| renderer | `import gfx.renderer;` | a GPU scene drawn by passes of the application's render graph: GPU-driven culling (frustum and two-phase occlusion), a visibility buffer, a resolve into a G-buffer, physically based materials and clustered lights in physical units, a physical sky with aerial perspective and image-based lighting, reflection probes with parallax, cascaded and virtual shadow maps with contact shadows, virtualized geometry (clusters chosen on the GPU, mesh shading, a software rasterizer for small clusters), debug views; large worlds relative to a moving origin — in progress ([Renderer](#renderer)) |
| ui | `import gfx.ui;` | immediate-mode UI over retained state (widgets, tables, docking, navigation, accessibility), every text through SDF/MSDF atlases built at build time ([design](docs/ui-design.md)) |
| physics | `import gfx.physics;` | physics worlds over Box3D, the abstraction's own replaceable components, or the GPU (XPBD on the graphics library's compute shaders): rigid bodies, joints, XPBD soft bodies, triggers, queries; on the GPU, with rivers and lakes in its worlds ([Physics](#physics), [on the GPU](#physics-on-the-gpu)) |
| water | `import gfx.water;` | rivers and lakes as shallow water simulated by compute passes, on any device of the graphics library: on their own, or in physics worlds with bodies floating in them ([Water on the GPU](#water-on-the-gpu)) |
| water in physics worlds | `import gfx.water.physics;` | waters in a physics world of any backend, its bodies floating in them (`WorldWaters`) |
| water drawing | `import gfx.water.renderer;` | draws what a water shows with the graphics library, in the application's own pass: as it is, or finely around a player ([Drawing it](#drawing-it)) |
| camera | `import gfx.camera;` | cameras independent of any renderer: projections for any clip conventions, frustums, screen rays, controllers ([Camera](#camera)) |
| profiler | `import gfx.profiler;` and `<gfx/profiler.hpp>` | CPU scopes, counters and markers from any library, sessions, Chrome and binary traces, reports; compiled out when off ([Profiler](#profiler)) |
| profiler bridge | `import gfx.profiler.graphics;` | GPU timing with the graphics library's query pools, on the CPU's timeline ([Profiler](#profiler)) |
| animation | `import gfx.animation;` | skeletal animation: skeletons, clips, blending, graphs checked at compile time, an allocation-free system for crowds, IK, adaptive movement ([Animation](#animation)) |
| animation bridges | `import gfx.animation.import;`, `.gpu;`, `.physics;` | importers and the asset compiler, the GPU resolver (skinning, texture animation), ground probes and (active) ragdolls on a physics world ([Animation](#animation)) |
| assets | `import gfx.assets;` | one loading path for every library's content: typed requests by GUID, cooked packs read on an IO thread, decoding on workers, budgets, hot reload; virtual textures, virtualized geometry, world streaming ([Asset manager](#asset-manager)) |
| asset bridges and tools | `import gfx.assets.graphics;`, `.physics;`, `.animation;`, `.ui;`, `.import;` | uploads through a graphics device, physics shapes and cells activated in a world, animation and UI atlas assets; importers, the cooker and the hot reloader (tools only) ([Asset manager](#asset-manager)) |

> **Status:** the graphics interface is complete: objects, typed recording, bindless resources,
> parallel rendering passes, ray tracing, mesh shading, GPU-driven drawing, pipeline caches, frame
> resources, profiling and crash diagnostics. The **Vulkan backend** implements all of it, presentation
> to windows included. The SPIR-V toolchain (build-time compilation, reflection, Debug-only run-time
> compilation and hot reload) is in place; the [headless example](#examples) exercises it without a window.
> The Direct3D 12 and Metal backends are stubs that throw
> "not implemented yet". The **platform library** is complete on its **SDL3 and GLFW** backends
> (Win32, XCB, Cocoa and Web are reported as not built), and the [windowed example](#examples) runs on
> both. The design and the decisions behind the platform library are in
> [docs/platform-design.md](docs/platform-design.md); [docs/architecture.md](docs/architecture.md)
> describes the code as built, with diagrams. The **UI library** is complete
> ([docs/ui-design.md](docs/ui-design.md)): [font atlases](#ui-font-atlases) (any font format turned into
> SDF/MSDF atlases at build time, checked at compile time), [text layout](#ui-text-layout) (bidi, fallback
> fonts, shaping, line breaking), [drawing](#ui-drawing), the [immediate-mode UI](#ui-immediate-mode) with
> Dear ImGui's widgets, tables and docking, keyboard and gamepad navigation, shortcuts and an accessibility
> tree for screen readers; the [UI editor example](#examples) draws it from a render thread. The
> **physics and camera libraries** are complete ([docs/physics-design.md](docs/physics-design.md)):
> [physics worlds](#physics) on Box3D and on a reference backend of replaceable components, XPBD soft bodies
> on both, and [cameras](#camera); a [GPU backend](#physics-on-the-gpu) simulates rigid and soft bodies with XPBD
> entirely in compute shaders ([docs/gpu-xpbd-design.md](docs/gpu-xpbd-design.md)); one conformance suite runs
> the same scenarios on the three, and the [physics example](#examples) checks a scene on each. Worlds on the GPU
> backend may hold [rivers and lakes](#water-on-the-gpu) their bodies float, drift and sink in
> ([docs/water-design.md](docs/water-design.md)). The
> [profiler](#profiler) times the CPU and GPU work of any library, and the [physics benchmark](#performance) measured
> the GPU backend against Box3D through the optimizations it guided ([docs/PERFORMANCE.md](docs/PERFORMANCE.md)). The
> **animation system** is complete ([docs/animation-design.md](docs/animation-design.md)): import, the runtime and its graphs,
> the CPU and GPU resolvers, texture animation, IK, adaptive movement, ragdolls and active ragdolls, a sample and a benchmark
> ([Animation](#animation)). The **asset manager** ([docs/asset-manager-design.md](docs/asset-manager-design.md)) loads,
> streams and reloads every library's content — cooked packs, virtual textures, virtualized geometry, worlds streamed by cells
> ([examples](#examples)) — and no library opens content files itself any more
> ([docs/asset-migration.md](docs/asset-migration.md)). The [render graph](#render-graph) is complete; the
> [renderer](#renderer) on top of it is being built ([docs/render-design.md](docs/render-design.md): phase R9 of R14 —
> the GPU scene, culling, the visibility buffer, materials and lights, the sky and image-based lighting, shadows, virtualized
> geometry, virtual textures).

```cpp
import std;
import gfx;

int main()
{
    // The backend factory is the only entry to the backends.
    std::unique_ptr<gfx::Instance> instance = gfx::create_instance(gfx::BackendKind::VULKAN, {.enable_validation = true});
    gfx::PhysicalDevice& gpu = instance->select_physical_device();   // has every core feature

    // A graphics queue and a dedicated compute queue when the GPU has one.
    const std::array queues{gfx::QueueRequest{.type = gfx::QueueType::GRAPHICS}, gfx::QueueRequest{.type = gfx::QueueType::COMPUTE}};
    std::unique_ptr<gfx::Device> device = gpu.create_device({.queues = queues});
}
```

Every texture, storage image, sampler, storage buffer and top-level acceleration structure joins the
device's **bindless table** when it is created; shaders index the table with 32-bit indices passed in
push constants. Every pipeline uses one pipeline layout by default, so the table is bound once per
command buffer (by the backend) and a draw needs no descriptor binding at all:

```cpp
import std;
import gfx;

// What the shader reads, in push constants: bindless indices and parameters.
struct BlurPush
{
    gfx::SampledImageIndex input;   // gfx_sampled_images[input]
    gfx::SamplerIndex sampler;      // gfx_samplers[sampler]
    gfx::StorageImageIndex output;  // gfx_storage_images[output]
    float radius;
};

void blur(gfx::Device& device, std::span<const std::uint32_t> blur_spirv, gfx::CommandBuffer& command_buffer,
          const gfx::ImageView& input, const gfx::Sampler& sampler, const gfx::ImageView& output)
{
    // The shader's interface is reflected from its SPIR-V and checked against the bindless layout.
    // (Create shaders and pipelines once, at load time, not per frame.)
    auto shader = device.create_shader_module({.stage = gfx::ShaderStage::COMPUTE, .spirv = blur_spirv, .name = "blur"});
    auto pipeline = device.create_compute_pipeline({.shader = shader->handle()});   // no layout: the bindless one

    gfx::ComputeRecorder recorder{command_buffer};                                   // the bindless table is bound
    recorder.bind_pipeline(pipeline->handle());
    recorder.push_constants(BlurPush{input.sampled_index(), sampler.bindless_index(), output.storage_index(), 4.0F});
    recorder.dispatch(240, 135);
    // recorder.begin_rendering({});   // does not compile: rendering needs a graphics queue
}
```

### Shaders

Shaders are written in **GLSL or HLSL** and reach the backends as **SPIR-V**:

- **Build time**: `gfx_add_shaders()` (CMake) compiles them with glslang and embeds the SPIR-V in a
  generated C++ module, as ready-to-use `ShaderModuleDescription` constants. Release builds accept
  only this compiled SPIR-V.

  ```cmake
  gfx_add_shaders(my_app
      MODULE my_app.shaders                # import my_app.shaders;
      SHADERS shaders/blur.comp shaders/mesh.vert shaders/tonemap.frag.hlsl
      INCLUDE_DIRECTORIES shaders/include)
  ```

  ```cpp
  auto blur = device.create_shader_module(my_app::shaders::blur_comp);   // SPIR-V, stage, entry point, name
  ```

  Shaders are rebuilt when they or a file they include change. Debug builds embed source-level debug
  information (for RenderDoc) and the source path, so the shader reloads when its file changes.
- **Debug builds** also accept GLSL and HLSL source, compile it at run time, and reload shaders whose
  file changed (`device.poll_shader_changes()`, once per frame). A reload is applied only if the new
  code still fits the pipelines using it; otherwise the old code stays and the report says why.
- The interface is **reflected from the SPIR-V** (bindings with names, push constants, inputs,
  outputs, specialization constants) and checked when pipelines are created: against the pipeline
  layout, vertex attributes, the previous stage's outputs and the color attachments.
- Classic descriptor sets remain available for special cases: `device.create_pipeline_layout_from()`
  derives a layout from shaders, `layout.find_binding("u_output")` locates a binding once, and
  `set.write(location, resource)` checks the resource type.
- The tools are public too: `gfx::reflect_spirv()` returns a module's `ShaderLayout`, and (Debug
  builds) `gfx::compile_shader()` compiles GLSL or HLSL with defines and include directories.
- HLSL is compiled by glslang's HLSL front end (DXC is not used yet). Push constants are declared
  as `[[vk::push_constant]] ConstantBuffer<Parameters> parameters;`.

### Vulkan backend

| Area | Implementation |
|---|---|
| Loading | [volk](https://github.com/zeux/volk) (Vulkan 1.3 loader required; a device function table per device) |
| Memory | Vulkan Memory Allocator: dedicated, placed (aliasing) and sparse resources; CPU-written memory is always host-coherent |
| Synchronization | synchronization2 barriers, timeline semaphores per queue, deferred destruction keyed on each queue's progress |
| Rendering | dynamic rendering, secondary command buffers with inheritance for parallel passes |
| Bindless | one update-after-bind, partially bound descriptor set for the whole device |
| Pipelines | pipeline cache, background compilation on the application's task scheduler, hot reload in Debug builds |
| Features | cost-free features enabled automatically; ray tracing, ray queries, mesh shaders, variable-rate shading, sparse resources and crash markers on request (`DeviceDescription::required_features`) |
| Diagnostics | validation layers and debug messenger, object names, debug labels, RenderDoc captures from code (`Device::begin_capture`), breadcrumbs (NVIDIA diagnostic checkpoints) and `VK_EXT_device_fault` reports when the device is lost |
| Presentation | surfaces of Win32 windows (Xlib, XCB, Wayland and Metal compiled on their platforms), swapchains recreated on resize (none while the window is minimized), `VK_KHR_present_wait` for `Swapchain::wait_for_frame_latency()`, `VK_EXT_hdr_metadata`, HDR and wide-gamut color spaces (`VK_EXT_swapchain_colorspace`) |

Every function the backend cannot provide on a given GPU throws `BackendCapabilityError`, naming the
missing feature and how to get it (e.g. `wait_for_frame_latency()` on a GPU without
`DeviceFeature::FRAME_LATENCY_WAIT`). Presenting to a platform window is described
[below](#presenting-to-a-window).

**Order of waits and signals.** A queue runs its submissions in order, so a submission must not wait
for a timeline value that only a later submission to the same hardware queue signals: that signal
would wait behind the wait forever. A GPU with fewer queues than requested runs several gfx queues on
one hardware queue (an Intel UHD runs graphics, compute and transfer on its single queue), and the
rule then spans them. `Queue::submit` refuses the certain case (a later submission signaling exactly
the value waited for) with an error naming both queues. Submitting the signaling work first is always
safe.

### AZDO in gfx

| Rule | How |
|---|---|
| No descriptor work per draw | Bindless table, bound once per command buffer; one pipeline layout for every pipeline |
| No allocation or mapping per draw | `TransientBufferAllocator`: lock-free bump allocation in persistently mapped memory; data reached through bindless indices or device addresses |
| Few, large draws | Multi-draw indirect, draw count read from a buffer (GPU culling), mesh shaders |
| Few pipelines | Dynamic state (`DynamicState`), specialization constants |
| No hitches | `PipelineCache` saved across runs, background compilation (`PipelineCreationMode::ASYNCHRONOUS` on your job system) |
| No per-command overhead in shipping builds | Validation levels: per-command checks only in Debug |
| Parallel CPU work | One command pool per thread and frame (`FrameCommandPools`), parallel rendering passes, ordered submission |
| Batched transfers | `Uploader` stages every upload of a frame into one command buffer |

`CommandBuffer::statistics()` counts draws, binds, push constants and barriers, to keep them low.

### Validation levels

| Level | Checks | Default |
|---|---|---|
| `NONE` | Nothing (invalid usage is undefined behavior) | |
| `CREATION` | Object creation (descriptions, shader and pipeline layouts), start of recordings | Release |
| `COMMANDS` | Also every command, descriptor write and push-constant write | Debug |

Set it with `InstanceDescription::validation_level`; `enable_validation` additionally enables the
native API's validation (Vulkan validation layers, Direct3D 12 debug layer).

### Frame metrics (Debug builds)

`FrameMetrics` measures each frame: the frame rate and CPU frame times (average, minimum and maximum
over half a second), the commands of the frame's command buffers (draws, indirect draws, dispatches,
ray traces, pipeline, descriptor-set and vertex-buffer binds, push constants, barriers, transfers,
passes), GPU timings from a `GpuProfiler`, and device memory. It exists only for **Debug builds**: in
other builds it does nothing (`enabled()` is false, `text()` is empty) and code using it compiles
unchanged. The UI library's `gfx::ui::DebugOverlay` shows its lines as distance-field text over a
translucent rounded panel (see [UI drawing](#ui-drawing)), shown or hidden with `toggle()`.

```cpp
gfx::FrameMetrics metrics{*device};
gfx::GpuProfiler profiler{*device, FRAMES_IN_FLIGHT};
gfx::ui::DebugOverlay overlay;                                    // hidden until toggle()
gfx::ui::DrawList overlay_list;

// Each frame:
metrics.begin_frame();                                            // closes the previous frame
profiler.begin_frame(frame_number, recorder);
metrics.set_gpu_timings(profiler.timings());
overlay_list.clear();
overlay.draw(overlay_list, text, fonts, overlay_font, metrics.text()); // the previous frame's numbers
// ... the frame, then overlay_list drawn by a gfx::ui::UiRenderer (UI drawing) ...
metrics.count(commands);                                          // after recording each command buffer
if (frame.was_action_just_pressed("toggle_metrics"_action))       // e.g. F3 in an always-active context
{
    overlay.toggle();
}
```

The overlay shows the previous frame's numbers, its own draw included.

### Recording in parallel

Command buffers are not thread-safe, like every native command buffer: threads record into their own
command buffers, from their own pools (`FrameCommandPools`: one pool per frame in flight, reused once
the GPU finished that frame), and the results run in a fixed order. One rendering pass can be split
across threads:

```cpp
void record_gbuffer(gfx::CommandBuffer& primary, std::span<gfx::FrameCommandPools> worker_pools,
                    const gfx::RenderingDescription& gbuffer)
{
    gfx::GraphicsRecorder recorder{primary};
    gfx::ParallelRenderingScope pass = recorder.begin_parallel_rendering(gbuffer);
    std::vector<gfx::CommandBufferHandle> parts(worker_pools.size());
    {
        std::vector<std::jthread> workers;
        for (std::size_t index = 0; index < worker_pools.size(); ++index)
        {
            workers.emplace_back([&, index]
            {
                gfx::CommandBuffer& part = worker_pools[index].command_buffer(gfx::CommandBufferLevel::SECONDARY);
                gfx::RenderingPartRecorder part_recorder{part, pass.inheritance()};
                part_recorder.draw({.vertex_count = 3});                  // this worker's share of the draws
                // part_recorder.barrier({});                             // does not compile: not inside a pass
                parts[index] = part.handle();
            });
        }
    }
    pass.execute(parts);                                                   // in this order, whatever finished first
}
```

## Render graph

`gfx::render_graph` (`import gfx.render_graph;`, [design and log](docs/render-design.md)) turns a frame declared as passes into
work on the GPU. Each pass declares, in a setup function, the resources it reads and writes and in which state; its execute function
records the commands. The graph compiles the declarations into a plan — passes nobody needs culled, an order, barriers and image
layouts per subresource (split with events where asked), transient textures and buffers placed in shared memory when their lifetimes
do not meet, asynchronous compute and transfer on their own queues with ownership transfers and semaphores — and reuses the plan
while the declarations do not change. It keeps the plans of the last few topologies (`cached_plans`, four by default): frames that
alternate between declarations (a capture every few frames, an effect switched on and off) take theirs from the cache, and each
frame in flight keeps each plan's transients, in heaps the plans share. `execute()` makes the physical resources (per frame in flight), records the passes in chunks
(in parallel on a `JobScheduler`), submits them and times each pass on the GPU. A pass using a resource it did not declare is an
error naming both (Debug).

```cpp
import std;
import gfx;
import gfx.render_graph;

using namespace gfx;
using namespace gfx::render_graph;

int main()
{
    const std::unique_ptr<Instance> instance = create_instance(BackendKind::VULKAN, {});
    const std::array queues{QueueRequest{.type = QueueType::GRAPHICS}, QueueRequest{.type = QueueType::TRANSFER}};
    const std::unique_ptr<Device> device = instance->select_physical_device().create_device({.queues = queues});
    const std::unique_ptr<Buffer> readback = device->create_buffer(
        {.size = 64 * 64 * 4 + 256, .usage = BufferUsage::TRANSFER_DESTINATION, .location = MemoryLocation::HOST_READBACK});

    RenderGraph graph{*device, {.frames_in_flight = 2}};
    for (std::uint64_t frame = 1; frame <= 3; ++frame)
    {
        graph.begin_frame(frame);   // the same declarations every frame: compiled once, then the cached plan
        const GraphBuffer target = graph.import_buffer(
            {.buffer = readback->handle(), .size = readback->size(), .usage = readback->usage(),
             .initial_state = ResourceState::UNDEFINED, .final_state = ResourceState::HOST_READ});

        // A host pass fills a host-visible transient the GPU passes read.
        struct Upload
        {
            GraphBuffer words{};
        };
        const Upload& upload = graph.add_host_pass<Upload>(
            "words",
            [](PassBuilder& pass, Upload& data)
            {
                data.words = pass.write(pass.create_buffer({.size = 256, .location = MemoryLocation::HOST_UPLOAD}),
                                        ResourceState::HOST_WRITE);
            },
            [frame](const Upload& data, PassContext& context)
            { std::ranges::fill(context.mapped_memory(data.words), static_cast<std::byte>(frame)); });

        // A raster pass: the graph begins and ends the rendering from the declared attachments.
        struct Clear
        {
            GraphTexture image{};
        };
        const Clear& clear = graph.add_raster_pass<Clear>(
            "clear",
            [](PassBuilder& pass, Clear& data)
            {
                data.image = pass.create_texture({.format = Format::R8G8B8A8_UNORM, .size = TextureSize::absolute(64, 64)});
                data.image = pass.color_attachment(data.image, 0, Load::clear({1.0F, 0.25F, 0.0F, 1.0F}));
            },
            [](const Clear&, PassContext&, RenderingCommands&) {});

        // A pass whose result nothing reads: culled.
        graph.add_raster_pass<Clear>(
            "unused",
            [](PassBuilder& pass, Clear& data)
            {
                data.image = pass.create_texture({.format = Format::R8G8B8A8_UNORM, .size = TextureSize::absolute(64, 64)});
                data.image = pass.color_attachment(data.image, 0, Load::clear({0.0F, 0.0F, 1.0F, 1.0F}));
            },
            [](const Clear&, PassContext&, RenderingCommands&) {});

        // A transfer pass reads both back; the barriers, layouts and semaphores between the passes are the graph's.
        struct Readback
        {
            GraphBuffer words{};
            GraphTexture image{};
            GraphBuffer target{};
        };
        graph.add_transfer_pass<Readback>(
            "read back",
            [&](PassBuilder& pass, Readback& data)
            {
                data = {.words = upload.words, .image = clear.image, .target = target};
                pass.read(data.words, ResourceState::TRANSFER_SOURCE);
                pass.read(data.image, ResourceState::TRANSFER_SOURCE);
                data.target = pass.write(data.target, ResourceState::TRANSFER_DESTINATION);
            },
            [](const Readback& data, PassContext& context, TransferRecorder& recorder)
            {
                const std::array image_region{BufferImageCopyRegion{.image_extent = {.width = 64, .height = 64, .depth = 1}}};
                recorder.copy_image_to_buffer(context.image(data.image), ImageLayout::TRANSFER_SOURCE, context.buffer(data.target),
                                              image_region);
                const std::array word_region{BufferCopyRegion{.destination_offset = 64 * 64 * 4, .size = 256}};
                recorder.copy_buffer(context.buffer(data.words), context.buffer(data.target), word_region);
            });
        graph.execute();
    }
    graph.wait_idle();

    readback->invalidate_mapped_range();
    const std::span<const std::byte> bytes = readback->mapped_memory();
    const RenderGraphStatistics statistics = graph.statistics();
    std::println("pixel {} {} {} {}, word byte {}; {} passes ({} culled), {} barriers, {} compilation(s), {} cached frames",
                 std::to_integer<int>(bytes[0]), std::to_integer<int>(bytes[1]), std::to_integer<int>(bytes[2]),
                 std::to_integer<int>(bytes[3]), std::to_integer<int>(bytes[64 * 64 * 4]), statistics.declared_passes,
                 statistics.culled_passes, statistics.barriers, statistics.compilations, statistics.cache_hits);
    for (const PassTiming& timing : graph.pass_timings())
    {
        std::println("  {}: {:.3f} ms on the GPU", timing.name, timing.milliseconds);
    }
}
```

It prints `pixel 255 64 0 255, word byte 3; 4 passes (1 culled), 3 barriers, 1 compilation(s), 2 cached frames` (the second
frame onwards reuses the first frame's plan), then the GPU time of `clear` and `read back`.
Pass kinds: `add_raster_pass` (draws inside a rendering scope the graph begins from the declared attachments), `add_graphics_pass`,
`add_compute_pass`, `add_async_compute_pass`, `add_transfer_pass`, `add_async_transfer_pass`, `add_ray_tracing_pass`,
`add_host_pass`; each takes a data struct (as here, returned for later passes to read) or none. Resources are transient (made by
the graph), imported (`import_texture`, `import_buffer`: a swapchain image, an asset's texture) or history (`history_texture`,
`history_buffer`: last frame's contents). `set_reference_extent()` resizes relative textures; `set_render_scale()` renders a
fraction of them without recompiling. `RenderGraphOptions` switches culling, reordering, aliasing, split barriers, concurrent
sharing and asynchronous queues; `statistics()`, `mermaid()` and `graphviz()` show what the compiler did. A 200-pass frame compiles in
0.4–0.6 ms and costs 0.03 ms when cached ([PERFORMANCE.md](docs/PERFORMANCE.md) §14).

## Renderer

`gfx::renderer` (`import gfx.renderer;`, [design and log](docs/render-design.md)) draws a scene by declaring passes on the
application's [render graph](#render-graph); it owns no device and no frame loop. The `Scene` (CPU only) holds meshes, materials
and instances — translations in double precision, uploaded relative to an origin that follows the first view's camera, so a scene
a million kilometers away renders the same pictures as one at the origin. Each frame `declare()` uploads what changed within a
budget, then for each view: GPU-driven culling (every instance tested against the view volume; with occlusion culling, last frame's
visible instances drawn first, a depth pyramid built from them, the rest tested against it), indirect draws into a **visibility
buffer** (instance and triangle per pixel), a resolve rebuilding barycentrics and sampling the materials' textures into a
G-buffer, tiles classified by shading model and shaded by one indirect dispatch per model, and the output. Materials are
metallic-roughness (glTF's, with KHR_materials_ior and _specular, alpha masks, double sides, normal maps, texture transforms): GGX
with multiple-scattering compensation from a DFG table the GPU computes, energy-preserving diffuse, specular anti-aliasing. Lights
are in physical units — directional (lux), point and spot (candela, with IES photometric profiles), sphere, tube, rectangle and disk
(nits) — listed per cluster of the view (16 × 9 × 24, depth sliced logarithmically). A **physical sky** (Hillaire's atmosphere:
Rayleigh and Mie scattering, ozone, multiple scattering; a sun placed by time of day and place, its light dimmed by the air it
crosses) draws the background, lays aerial perspective over the surfaces and lights them: the environment around the camera is
captured into a cube, averaged, prefiltered for GGX on the GPU and projected onto spherical harmonics for the diffuse light.
**Reflection probes** are captured by six views of the renderer itself (one probe a frame) and read with box parallax, blended by
their influence boxes. One directional light casts **shadows**: either cascades (spheres around slices of the first view's frustum,
snapped to texels, drawn depth only with a slope bias, read through a 4 × 4 grid of hardware comparisons, fading into the next) or a
**virtual shadow map** — a clipmap of up to twelve levels of 16384² virtual texels in 128² pages, of which only the pages under some
view's pixels (and their filter) get a physical page of a 4096² pool; pages are drawn once and kept: only those under an instance
that moved, or that a camera's move brought into a level, are drawn again —, with contact shadows marched through the view's depth
for what the map cannot resolve. **Virtualized geometry** (meshes cooked into clusters by the [asset manager](#asset-manager)) is
drawn from clusters chosen on the GPU: through the `VirtualGeometrySource` interface the bridge `gfx::renderer_assets` traverses each
view's hierarchy against its pixel error and the pages resident, the renderer culls the clusters (frustum, backface cones, two-phase
occlusion) and draws them by vertex pulling or mesh shading; clusters a few pixels across go to a **software rasterizer** (64-bit
atomics where offered) that follows the hardware's rules to the pixel and is merged into the visibility buffer only where it drew;
the first view's clusters cast the shadows; a proxy mesh of one level stands in for ray tracing. Any material slot can read a
**virtual texture**: streamed ones (cooked by the asset manager, tiles loaded from what the views' pixels asked for, and UDIM sets of
them over a mesh's unit squares — through `VirtualTextureSource` and the bridge's `AssetVirtualTextureSource`) or **runtime virtual
textures** whose tiles the application's own passes render on demand into the renderer's pools (a terrain's splatted layers, decals
baked once): only the tiles asked for are rendered, an invalidated region renders again exactly the tiles reading it, the least
recently used tiles make room. Lookups are trilinear and anisotropic over tiles with borders, falling back to the finest resident
level; any slot can also be read at the **world's x and z** (offsets kept in double: a texel stays a texel a million meters away).
For indirect light a view takes ground-truth ambient occlusion and screen-space reflections, or — with a **tracer** (software
hierarchies on every GPU, ray queries where the GPU offers them) — ray-traced shadows, ambient occlusion and reflections; **probe
volumes** (DDGI) light diffuse surfaces with what rays meet, and a progressive **path tracer** renders reference pictures.
**Temporal anti-aliasing** (jitter, motion vectors, a history clipped in YCoCg) also upscales views drawn at a render scale that may
change every frame; then automatic exposure, bloom, grading lookup tables, tonemappers (ACES, AgX, PBR Neutral), lens effects, HDR10
or scRGB outputs, thin-lens depth of field and motion blur. **Transparent** materials are drawn by depth peeling: each pixel's
nearest transparent surfaces (four by default) are resolved and shaded as the same surfaces opaque, composited front to back over
the opaque picture, and the first layer's motion and depth handed to temporal anti-aliasing, with a reactive mask for the rest.
**Extended materials** add glTF's clearcoat (its own normal map and roughness), sheen (Charlie's distribution), anisotropy and
iridescence (a thin film's interference), and specular textures; the layers below a coat or a sheen keep what it does not reflect
(a white furnace still reflects 1), and only scenes holding such materials pay for their G-buffer target and shading pipeline.
**Transmissive** materials (glTF's transmission, volume and dispersion) are drawn by the transparency layers: they refract the opaque
picture behind them (blurred by their roughness, tinted by their volume over the distance through it, split into colors by their
dispersion), read from a chain of its levels made only while the scene holds such a material.
Debug views show base color, normals, roughness, metallic, emission, occlusion, shading models,
lights per cluster, depth, instances, triangles, barycentrics, the culling phase, the depth pyramid, the air's light, the
irradiance, the reflections, the probes' weights, the shadow factor, the cascades or levels read, the virtual pages and the
clusters and levels of virtualized geometry, the transparency layers and the material extensions. Culling
changes no pixel (tested against frames that draw everything); the shading, the atmosphere's tables and the environment's levels are
tested against the same equations on the CPU (a white furnace reflects what it receives); every pixel's shadow is judged against
analytic occluders; virtual textures and runtime tiles are compared with the same filtering on the CPU; steady frames allocate
nothing, with the sky's sun moving, probes captured again, virtual pages drawn under a moving instance and runtime tiles rendered and
evicted under a moving view.

```cpp
import std;
import gfx;
import gfx.core.math;
import gfx.camera.interface;
import gfx.render_graph;
import gfx.renderer;

using namespace gfx;
using namespace gfx::render_graph;
using namespace gfx::renderer;

int main()
{
    const std::unique_ptr<Instance> instance = create_instance(BackendKind::VULKAN, {});
    const std::array features{DeviceFeature::DRAW_INDIRECT_COUNT, DeviceFeature::MULTI_DRAW_INDIRECT,
                              DeviceFeature::DRAW_INDIRECT_FIRST_INSTANCE, DeviceFeature::GEOMETRY_SHADER};
    const std::array queues{QueueRequest{.type = QueueType::GRAPHICS}};
    const std::unique_ptr<Device> device =
        instance->select_physical_device().create_device({.queues = queues, .required_features = features});

    // The scene: a mesh, a material, a row of instances (translations in double precision).
    Renderer renderer{*device};
    Scene& scene = renderer.scene();
    const std::array vertices{MeshVertex{.position = {.x = -1, .y = 0}, .normal = {.z = 1}},
                              MeshVertex{.position = {.x = 1, .y = 0}, .normal = {.z = 1}},
                              MeshVertex{.position = {.x = 1, .y = 2}, .normal = {.z = 1}},
                              MeshVertex{.position = {.x = -1, .y = 2}, .normal = {.z = 1}}};
    const std::array<std::uint32_t, 6> indices{0, 1, 2, 0, 2, 3};
    const MeshHandle panel = scene.add_mesh({.vertices = vertices, .indices = indices, .debug_name = "panel"});
    const MaterialHandle red = scene.add_material({.base_color = {.x = 0.8F, .y = 0.1F, .z = 0.1F, .w = 1.0F}, .roughness = 0.4F});
    // A sun (lux, above the atmosphere: it is the sky's sun) and a lamp (candela).
    const LightHandle sun =
        scene.add_light({.kind = LightKind::DIRECTIONAL, .direction = {.x = 0.3F, .y = -1.0F, .z = -0.4F}, .intensity = 120000.0F});
    (void)scene.add_light({.kind = LightKind::POINT, .position = WorldPoint{} + Vector3{.y = 2.0F, .z = -8.0F}, .intensity = 2000.0F});
    // A physical sky (the background, aerial perspective, the environment's light) and a reflection probe before the panels.
    scene.set_sky({.enabled = true, .sun = sun});
    (void)scene.add_reflection_probe({.position = WorldPoint{} + Vector3{.y = 1.0F, .z = -8.0F}});
    for (int index = 0; index < 100; ++index)
    {
        (void)scene.add_instance({.mesh = panel, .material = red, .transform = {.translation = {.x = 3.0 * index - 150.0, .z = -10.0}}});
    }

    // A view: a camera (the renderer uses reversed depth and +Y down whatever its clip conventions say), a size, a culling mode.
    constexpr Extent SIZE{.width = 1280, .height = 720, .depth = 1};
    const ViewHandle view = renderer.add_view(
        {.camera = {.projection = camera::PerspectiveProjection{.vertical_field_of_view = 1.0F, .aspect_ratio = 16.0F / 9.0F,
                                                                .near_plane = 0.1F, .far_plane = camera::INFINITE_FAR_PLANE},
                    .position = {.y = 1.0F}},
         .extent = SIZE,
         .culling = CullingMode::FRUSTUM_AND_OCCLUSION,
         .exposure = exposure_from_ev100(14.0)});

    RenderGraph graph{*device, {.frames_in_flight = 2, .reference_extent = SIZE}};
    for (std::uint64_t frame = 1; frame <= 4; ++frame)
    {
        graph.begin_frame(frame);
        renderer.declare(graph);   // uploads, culling, visibility buffer, resolve, output: passes of the application's graph
        struct Present
        {
            GraphTexture output{};
        };
        graph.add_transfer_pass<Present>(   // the application's use of the picture (a blit to a swapchain image, a read back...)
            "present",
            [&](PassBuilder& pass, Present& data)
            {
                data.output = renderer.outputs(view).output;
                pass.read(data.output, ResourceState::TRANSFER_SOURCE);
                pass.side_effect();
            },
            [](const Present&, PassContext&, TransferRecorder&) {});
        graph.execute();
        // Counters read back once the graph waited for that frame (frames_in_flight frames later).
        if (const std::optional<ViewCounters> counters = renderer.counters(view, frame - 2); frame > 2 && counters)
        {
            std::println("frame {}: {} instances tested, {} drawn, {} outside the view", frame - 2, counters->tested,
                         counters->first_phase_draws + counters->second_phase_draws, counters->frustum_culled);
        }
    }
    graph.wait_idle();
}
```

It prints `frame 1: 100 instances tested, 7 drawn, 93 outside the view` and the same for frame 2. Particles, decals and
volumetrics (R12), the bridges to the other libraries (R13) and the showcase (R14) come with the next phases of the plan.

## Platform library: windows and input

`import gfx.platform;` gives windows and input above a **platform backend** (SDL3 or GLFW), in two
layers that can be used separately:

- **Windowing**: windows (title, icon, size and size limits, aspect ratio, modes from windowed to
  exclusive fullscreen, minimize/maximize/restore, focus, DPI), monitors and video modes, cursors
  (standard shapes, custom images, hidden and captured modes), the clipboard, and the **native window
  handle** a graphics backend creates its surface from.
- **Input**: normalized events (one 64-byte value type, a `std::variant` payload, delivered as a span:
  no allocation while pumping), physical keys (`Key`, USB HID positions) and logical keys (`KeyCode`,
  the symbol of the keyboard layout), mouse, gamepads, joysticks and touch (the keyboard, mouse and cursor
  enumerations are core's, `gfx::Key`, shared with the UI library and spelled `gfx::platform::Key` as
  well); and an **action mapping**
  system modeled on Unreal's Enhanced Input and Godot's InputMap: the game asks for actions
  (`"jump"_action`), not keys.

As in the graphics library, objects are RAII (`std::unique_ptr`), handles are typed numbers
(`WindowHandle`, `GamepadHandle`, ...), every enumeration lives in one file (`source/platform/enums.cppm`),
and a backend that cannot do something throws `BackendCapabilityError` naming the backend, the
operation, the missing feature and a workaround (`platform->supports(PlatformFeature::...)` tells
beforehand).

### A window

```cpp
import std;
import gfx.platform;

using namespace gfx::platform;

int main()
{
    // The best backend available here (SDL3, then GLFW); create_platform() explains a missing one.
    std::unique_ptr<Platform> platform = create_platform(available_platform_backends().front(), {.application_name = "demo"});

    WindowDescription description;
    description.title = "demo";                                          // UTF-8
    description.size = gfx::Extent{.width = 1280, .height = 720, .depth = 1};
    description.minimum_size = gfx::Extent{.width = 320, .height = 180, .depth = 1};
    description.surface_api = SurfaceApi::VULKAN;                        // prepared for a Vulkan swapchain
    std::unique_ptr<Window> window = platform->create_window(description);
    window->set_icon(icons);                                             // RGBA or PNG, several resolutions

    bool running = true;
    while (running)
    {
        // One pump per frame, on the thread that created the platform.
        for (const Event& event : platform->poll_events())
        {
            if (event.type() == EventType::WINDOW_CLOSE_REQUESTED)
            {
                running = false;
            }
            else if (event.type() == EventType::WINDOW_FRAMEBUFFER_RESIZED)
            {
                const gfx::Extent pixels = event.as<WindowEvent>().framebuffer_size;   // swapchain size
            }
        }
    }
}
```

`framebuffer_size()` (pixels), `size()` (window coordinates), `content_scale()` (UI scale of the monitor)
and `is_minimized()` are thread-safe: a render thread reads them without touching the platform.

### Input: actions instead of keys

A game declares its actions and their default bindings in a **schema checked at compile time**, grouped
in **contexts** (layers such as gameplay, menu, vehicle) that are activated and deactivated at run time:

```cpp
using namespace gfx::platform;
using namespace gfx::platform::literals;

constexpr auto INPUT = make_input_schema(
    actions(action("move", ActionValueType::AXIS_2D),
            action("jump"),
            action("pause"),
            action("resume"),
            action("quit")),
    context("gameplay",
            bind("move"_action, composite_2d(Key::W, Key::S, Key::A, Key::D)),        // up, down, left, right
            bind("move"_action, stick(GamepadAxis::LEFT_X, GamepadAxis::LEFT_Y)
                                    .with_deadzone(DeadzoneKind::SCALED_RADIAL, 0.15F)
                                    .with_curve(ResponseCurve::QUADRATIC)),
            bind("jump"_action, Key::SPACE),
            bind("jump"_action, GamepadButton::SOUTH),
            bind("pause"_action, Key::ESCAPE),
            bind("pause"_action, GamepadButton::START)),
    context("menu", {.priority = 10, .consumes_input = true, .blocks_lower_contexts = true},
            bind("resume"_action, Key::ESCAPE),                                        // Escape closes the menu again
            bind("quit"_action, Key::RETURN),
            bind("quit"_action, GamepadButton::SOUTH)));
// A duplicate action, a binding of an undeclared action, a 2D composite on a button action or a hold
// trigger on an axis does not compile ("call to non-constexpr function 'input_schema_error_...()'").

InputSystem input{INPUT};
ContextActivation gameplay = input.activate_context("gameplay"_context);        // active until destroyed

// Once per frame: the events of the pump become a frame of actions.
const InputFrame& frame = input.update(platform->poll_events());
if (frame.was_action_just_pressed("jump"_action))
{
    jump();
}
const gfx::Vector2 move = frame.get_action_value_2d("move"_action);              // dead zone and curve applied
const bool sprinting = frame.is_action_pressed("sprint"_action);                 // InvalidUsageError: undeclared
```

Bindings can be single inputs, chords (`chord(Key::S, KeyModifier::CONTROL)` does not also press `S`),
gamepad chords, mouse axes, 1D and 2D composites and sticks, with dead zones (axial, radial, scaled
radial), response curves, inversion, scaling, swizzling, and hold or tap triggers
(`single(GamepadButton::WEST).held_for(500ms)`). The highest-priority active context sees an input
first; it may consume it or block every context below it. A context ignores keys and buttons that are
already held when it starts reading them (it is activated, a context above it goes away, or text input
ends) until they are released: the Escape that opens a menu does not also press the menu's "resume", and
the Escape that closes it does not press gameplay's "pause" (`ContextDescription::ignore_held_inputs`,
on by default, like Unreal's "ignore all pressed keys until release"; sticks and triggers are never
ignored).

### Presenting to a window

`import gfx.platform.graphics;` connects the two libraries. The window's native handle is all the
graphics library needs, and `WindowSwapchain` does the rest: it creates the swapchain, recreates it when
the framebuffer is resized or the swapchain reports itself out of date, skips frames while the window is
minimized, and owns the presentation semaphores:

```cpp
import gfx.platform.graphics;   // gfx and gfx.platform included

const gfx::SurfaceSupport support = physical_device.surface_support(window->native_handle()); // formats, modes
gfx::platform::WindowSwapchain presentation{*device, *window};                // FIFO, 3 images, B8G8R8A8_SRGB
for (const gfx::platform::Event& event : events)
{
    presentation.handle_event(event);                                         // framebuffer resizes
}
if (const std::optional<gfx::platform::SwapchainFrame> frame = presentation.acquire())
{
    // Record: frame->image.image from UNDEFINED to COLOR_ATTACHMENT_WRITE, render into
    // frame->image.view, then to PRESENT. The submission waits on frame->acquired and signals
    // frame->rendered.
    const std::array waits{gfx::SemaphoreWait{.semaphore = frame->acquired}};
    const std::array signals{gfx::SemaphoreSignal{.semaphore = frame->rendered}};
    const std::array batches{gfx::SubmitDescription{.command_buffers = commands, .waits = waits, .signals = signals}};
    queue.submit(batches);
    presentation.present(queue, *frame);
}
```

The [windowed example](#examples) shows the whole loop, with frame pacing (`FrameTimeline`,
`FrameCommandPools`).

### Use cases

**A pause menu above gameplay.** The menu context has a higher priority and blocks the contexts below
it, so gameplay actions read nothing while it is open. One key may open and close it: the press that
opens the menu is ignored by the menu until the key is released (`ignore_held_inputs`):

```cpp
std::optional<ContextActivation> menu;
if (frame.was_action_just_pressed("pause"_action))              // gameplay: Escape
{
    menu = input.activate_context("menu"_context);              // above gameplay until reset
}
if (frame.was_action_just_pressed("resume"_action))             // menu: Escape as well
{
    menu.reset();
}
```

**Couch multiplayer.** Each player has their own contexts, gamepad and action states; the keyboard
and mouse belong to one player:

```cpp
InputSystem input{INPUT, {.players = 2, .gamepad_assignment = GamepadAssignment::AUTOMATIC}};  // first gamepad used joins
ContextActivation first = input.activate_context("gameplay"_context, PlayerIdentifier{0});
ContextActivation second = input.activate_context("gameplay"_context, PlayerIdentifier{1});
input.assign_gamepad(gamepad, PlayerIdentifier{1});                                  // or route explicitly
const bool second_jumps = frame.is_action_pressed("jump"_action, PlayerIdentifier{1});
```

**A rebinding menu.** Capture the next input, find conflicts, rebind, save the result (JSON naming
keys, not numbers), and load it at the next start (all or nothing; errors give the JSON path):

```cpp
input.capture_next_binding();                                       // the next press does not reach the actions
if (const auto& captured = input.frame().captured_binding(); captured && !captured->canceled)
{
    const std::vector<BindingSlot> conflicts = input.find_bindings_using(captured->binding.sources[0]);
    input.rebind({.context = "gameplay"_context, .action = "jump"_action, .slot = 0}, captured->binding);
}
std::ofstream{"bindings.json"} << input.save_bindings();
```

**Typing in a chat box.** Text arrives as `TEXT_INPUT` events (UTF-8, after the input method's
composition), separate from key presses; while text input is active, keyboard bindings read nothing,
so typing "w" does not move the character:

```cpp
window->start_text_input({.area = chat_box_rectangle});
input.set_text_input_active(true);
for (const Event& event : events)
{
    if (event.type() == EventType::TEXT_INPUT)
    {
        chat_line += events.text(event);
    }
}
```

**A game thread separate from the main thread.** The main thread owns the platform and pumps it (the
operating system requires it on some platforms); an `EventChannel` hands each pump's events to the game
thread without locks:

```cpp
EventChannel channel;
// main thread, every pump (even an empty one):  channel.send(platform->poll_events());
// game thread, every frame:                     const InputFrame& frame = input.update(channel.receive());
```

**Jobs reading input while the next frame is prepared.** `InputFrame` is immutable once `update()`
returns and stays valid until the second `update()` after it, so job threads read it by reference
without locks while the game thread builds the next one (double buffering).

**Tests and replays.** `platform->push_event(event)` injects events from any thread (they arrive at the
next pump), and `input.update(events, time)` evaluates them at a given time, which makes hold and tap
triggers testable.

### Threads

| Who | May call |
|---|---|
| The thread that created the platform | everything: pumps, windows, cursors, the clipboard, input devices |
| Any thread | `Window::framebuffer_size()`, `size()`, `content_scale()`, `is_minimized()`, `native_handle()`; `Platform::push_event()`, `wake()` |
| The game thread (one) | `InputSystem` (`update()`, contexts, rebinding) |
| Any number of readers | an `InputFrame` returned by `update()`, until the second `update()` after it |

### Backends

| Feature | SDL3 | GLFW |
|---|---|---|
| Windows, modes, monitors, standard and custom cursors, text clipboard, keyboard, mouse, gamepads, joysticks | yes | yes |
| Window icons, positions | yes | yes (not on Wayland; no icons on macOS) |
| Occlusion state, IME composition, image clipboard, dropped text, touch | yes | no |
| Gamepad rumble, trigger rumble, LEDs, touchpads | yes | no |
| Gamepad sensors | not yet in gfx | no |

What a backend lacks throws `BackendCapabilityError` where it is used; `Platform::supports()` reports it
beforehand. One backend is active at a time (both pump the same thread's message queue).

## UI font atlases

Every text of the UI library is drawn from signed distance fields (SDF, PSDF, MSDF or MTSDF), built when
the program is built: `gfx_add_ui_atlas()` runs the atlas tool on a font (TrueType, OpenType CFF and CFF2,
collections, WOFF, WOFF2, variable fonts at any instance) and can embed the result in a module, which
`gfx::ui::AtlasView` reads at compile time and at run time.

```cmake
include(GfxUiAtlas)
gfx_add_ui_atlas(my_application
    NAME interface_font
    FONT fonts/NotoSans.ttf
    CHARACTERS BASIC_LATIN LATIN_1_SUPPLEMENT U+2013-U+2014 U+20AC   # sets, ranges, code points
    VARIATION wght=500                                        # or NAMED_INSTANCE Bold
    KIND MTSDF SIZE 40 RANGE 6
    EMBED MODULE my_application.fonts)
```

```cpp
import gfx.ui;
import my_application.fonts; // generated: inline constexpr std::array<std::byte, N> interface_font

constexpr auto INTERFACE_FONT = gfx::ui::AtlasView::parse(interface_font, gfx::ui::AtlasVerification::STRUCTURE);
static_assert(INTERFACE_FONT.has_value(), "the atlas is valid");
static_assert(INTERFACE_FONT->find_character(U'é').has_value(), "a label uses a character the atlas lacks");
```

An atlas holds its pages (zstd-compressed), glyph boxes and metrics, the character map, kerning and
ligatures for simple scripts, and a subset of the font for HarfBuzz (the requested characters and every
form shaping can substitute them with). The same inputs give the same bytes. `gfx_ui_atlas_builder --help`
lists the tool's options; the format is described in [docs/ui-atlas-format.md](docs/ui-atlas-format.md),
and `import gfx.ui.atlas_tools;` builds atlases from C++ (custom decoders, generators and packers included).
`gfx::ui::atlas_covers(interface_font, u8"Ångström")` checks in a `static_assert` that an embedded atlas
has every character of a label.

## UI text layout

Atlases are loaded into a `FontLibrary`; a font is an atlas, the atlases to fall back on for the
characters it lacks, a size and a language. A `TextLayoutEngine` turns UTF-8 text into positioned glyphs:
paragraphs, bidi levels (SheenBidi), scripts, the fallback atlas of every character, shaping (HarfBuzz with
the atlas's subset font, or a basic shaper for simple left-to-right runs), line breaking (libunibreak),
visual reordering and alignment. Layouts are cached: laying the same text out again allocates nothing.

```cpp
import gfx.ui;
import my_application.fonts;

gfx::ui::FontLibrary fonts;
const gfx::ui::FontAtlasHandle latin = fonts.add_atlas(gfx::ui::FontAtlas::load(interface_font));
const gfx::ui::FontHandle body = fonts.add_font({.atlas = latin, .size = 16.0F});
gfx::ui::TextLayoutEngine text{fonts};

// Every frame: laying the same text out again is a cache hit (no allocation).
text.new_frame();
const gfx::ui::TextLayout layout = text.layout("Hello, world: text wraps at word boundaries.", body, {.wrap_width = 200.0F});
for (const gfx::ui::LaidOutGlyph& glyph : layout.glyphs)
{
    // glyph.atlas and glyph.glyph name its box in an atlas page; glyph.x, glyph.y its pen position.
}
```

`caret_position()` and `hit_test()` map byte offsets to caret positions and back. Problems never throw
during a frame: they are reported in `TextLayout::problems` (unknown font, invalid UTF-8, missing glyphs
drawn as `.notdef`, a run that needed a shaping font, a full cache).

## UI drawing

A `DrawList` collects what to draw, in order, in pixels of the target (y down): rectangles (filled,
bordered, with rounded corners), circles and rings, lines, polylines and convex polygons, images (by
bindless index) and laid-out text, under a stack of transforms (`Transform2D`: translation, scale,
rotation) and a stack of clip rectangles. The fragment shader evaluates shapes as signed distances and
glyphs from their atlas's distance field, so edges stay one pixel wide at any scale or rotation; text can
have an outline and a soft shadow or glow (`TextStyle`). `UiRenderer` draws lists through the graphics
interfaces: one pipeline on the bindless layout, vertices pulled from a per-frame transient buffer, one
indexed draw per clip rectangle and texture, atlas pages uploaded the first time they are drawn.

```cpp
gfx::ui::UiRenderer renderer{*device, fonts, {.color_format = presentation.format(), .frames_in_flight = FRAMES_IN_FLIGHT}};
gfx::ui::DrawList list;

// Each frame:
list.clear();
list.add_rectangle_filled({.left = 20, .top = 20, .right = 220, .bottom = 76}, {.red = 0.1F, .green = 0.1F, .blue = 0.12F, .alpha = 0.9F}, 8);
list.add_text(fonts, text.layout("Settings", body), {.x = 32, .y = 36}, {.shadow_color = {.alpha = 0.6F}, .shadow_offset = {.x = 1, .y = 1}});
const std::array lists{&list};
const gfx::ui::UiDrawData ui{.lists = lists, .width = static_cast<float>(extent.width), .height = static_cast<float>(extent.height)};
renderer.begin_frame(frame_number);                               // the frame's region of the geometry buffer
renderer.prepare(recorder, ui);                                   // before the pass: uploads new atlas pages
{
    gfx::RenderingScope scope = recorder.begin_rendering({.area = area, .color_attachments = attachments});
    renderer.record(scope, ui);
}
```

Colors are sRGB-encoded and not premultiplied: on an sRGB target the shader converts them to linear, so
they read back as given. `UiDrawData::scale` is the pixels per unit of the lists' coordinates (a UI laid
out in points on a high-density display). `statistics()` reports draws, vertices, resident pages, uploaded
bytes and the commands skipped when a frame's geometry exceeds `UiRendererDescription::geometry_bytes_per_frame`.

## UI: immediate mode

`UiContext` is an immediate-mode UI in the manner of Dear ImGui: every frame, the application describes its
windows and widgets on the `UiFrame` that `begin_frame()` returns (`if (frame.button("Save")) save();`), and the
context keeps what must survive between frames (window places and sizes, the active and focused items). There
are no widget objects and no callbacks. `gfx.ui.platform` feeds a context from a gfx platform window (its
events, clipboard, cursors and text input); any other windowing fills a `UiFrameInput` and implements
`UiPlatformServices` itself.

```cpp
import gfx.ui;
import gfx.ui.platform;
import my_application.fonts;

gfx::ui::UiWindowServices services{*platform, *window};
gfx::ui::UiContext ui{{.services = &services}};
ui.load_font(gfx::ui::FontAtlas::load(interface_font), 16.0F);    // UI units are points
gfx::ui::UiPlatformInput input{*window};
gfx::ui::UiRenderer renderer{*device, ui.fonts(), {.color_format = presentation.format()}};

// Each frame, with the events of this pump:
input.begin_frame();
input.add_events(events);
gfx::ui::UiFrame& frame = ui.begin_frame(input.frame_input(seconds));
frame.set_next_window_position({.x = 20, .y = 20}, gfx::ui::UiCondition::FIRST_USE_EVER);
if (frame.begin_window("Inspector"))
{
    frame.text("{} objects", object_count);
    frame.checkbox("Visible", visible);
    if (frame.button("Reset"))
    {
        reset();
    }
}
frame.end_window();
const gfx::ui::UiFrameReport report = ui.end_frame();             // problems of the frame, if any
// renderer.prepare(recorder, ui.draw_data()) before the pass, renderer.record(scope, ui.draw_data()) in it
```

- **Windows** move (by their title bar or any empty space), resize (bottom-right grip), collapse, close,
  scroll (wheel, scrollbars, by code), fit their content, stack (a click brings one to the front), and hold
  child regions that scroll on their own. `set_next_window_*()` places, sizes and focuses the next window,
  with a `UiCondition` (always, once, first use, appearing).
- **Widgets**: text (formatted with `std::format`, colored, disabled, wrapped, bulleted, labeled), buttons
  (normal, small, invisible, arrow), checkboxes (also over bitmask flags), radio buttons, switches
  (`toggle()`), selectables, separators (with text), bullets. **Layout**: `same_line()`, groups, indentation,
  spacing, columns, the cursor, item widths, wrap positions; `begin_disabled()`.
- **Identifiers**: a widget's label hashed with the identifier stack (the window, `push_id()`); `"Save##bar"`
  shows `Save`, `"Saved 3###status"` keeps the identifier of `###status`. Two interactive items with one
  identifier in a frame are reported.
- **Keyboard**: Tab and Shift+Tab move the focus through a window's items, Space or Return activates the
  focused one, Escape drops the focus. `wants_mouse()` and `wants_keyboard()` tell the application what the
  UI used.
- **Styles and themes**: `Style` (every size, padding, rounding and alignment) and a color per `StyleColor`
  make a `Theme`; `builtin_theme()` makes the dark, light, classic and high-contrast themes at compile time;
  `push_style_color()`, `push_style_variable()` and `push_font()` change them for a part of a frame.
- **Nothing throws in a frame**: misuse (an end without a begin, a widget outside any window, unbalanced
  stacks, identifier conflicts, a missing font, an exceeded capacity) is reported in the `UiFrameReport` that
  `end_frame()` returns; `show_diagnostics_window()` shows the last one. After its first frames, a frame
  allocates nothing (a test counts `operator new`).
- **Threads**: frames run on one thread; `acquire_draw_data()` gives any thread the last published draw data,
  whose lists the context does not reuse while the lease lives ([below](#ui-a-render-thread)).

## UI: input widgets

Text fields, numbers, colors and lists edit the application's own values in place and return true when they
changed them:

```cpp
struct Settings
{
    std::string name = "Ada";
    std::array<char, 260> path{};
    float exposure = 1.0F;
    std::int32_t samples = 16;
    std::array<float, 3> position{};
    gfx::ui::Color tint = gfx::ui::Color::from_rgba8(255, 200, 120);
    std::size_t quality = 1;
};

void
edit(gfx::ui::UiFrame& frame,
     Settings& settings)
{
    using namespace gfx::ui;
    constexpr std::array<std::string_view, 3> QUALITIES{"Low", "Medium", "High"};
    if (frame.begin_window("Settings"))
    {
        frame.input_text("Name", settings.name, {.hint = "your name"});
        frame.input_text("Path", settings.path, {.flags = InputTextFlag::ELIDE_LEFT});
        frame.slider("Exposure", settings.exposure, 0.01F, 100.0F, "{:.2f} EV", SliderFlag::LOGARITHMIC);
        frame.input_number("Samples", settings.samples, 1, 8);
        frame.drag("Position", settings.position, 0.05F);
        frame.color_edit("Tint", settings.tint);
        frame.combo("Quality", settings.quality, QUALITIES);
    }
    frame.end_window();
}
```

- **Text fields** edit a `std::string` (grown as needed) or a fixed `char` buffer (NUL-terminated), on one line
  or several. A click places the cursor (Shift extends, a double click selects a word, a drag selects); Tab
  into a field selects its text. Arrows move by graphemes, Control+arrows by words (libunibreak's rules),
  Home and End, Up and Down between lines; Backspace and Delete erase (with Control: words);
  Control+A, C, X, V, Z and Y (and Shift+Delete, Control+Insert, Shift+Insert) follow the keyboard layout's
  symbols, and undo goes back word by word. Return confirms, Escape reverts, Tab moves on (or types a tab with
  `ALLOW_TAB_INPUT`). Flags filter characters (decimal, hexadecimal, scientific, uppercase, no blanks) and make
  fields read-only, passwords (`*` per character, never copied), overwriting, select-all-on-focus or
  elided on the left; empty fields show a hint. `TextEditor` (the editing model) and `TextBoundaries`
  (grapheme and word boundaries) are public and usable without a UI.
- **IME**: while a field is edited the context asks the platform for text input at its cursor
  (`UiPlatformServices::set_text_input()`, so candidate windows open there), and draws the composition in
  progress (`UiFrameInput::composition`) underlined in place of the selection until it is committed as typed
  text. `gfx.ui.platform` passes SDL3's compositions; GLFW reports none (the system shows them).
- **Numbers**: `input_number()` (with step buttons), `slider()` and `drag()` take any arithmetic type, and
  arrays, spans or vectors of it (one component each, side by side). Formats are `std::format` formats
  (`"{:.2f} m/s"`); values are rounded to the format's precision, and typed values are parsed and clamped to
  the type (an `std::uint8_t` field given 300 holds 255). Control+click, a double click or Return types a
  value into a slider or a drag; Shift drags ten times faster, Alt ten times slower; sliders may be
  logarithmic, drags may wrap around their range.
- **Colors**: `color_edit()` (red, green, blue and alpha drags as 0 to 255 or 0 to 1, or hue, saturation and
  value, or a hexadecimal field, and a preview that opens a picker), `color_picker()` (a saturation/value
  square and a hue bar, or a hue wheel around a triangle; an alpha bar; a side preview) and `color_button()`.
  `to_hsv()`, `from_hsv()`, `to_hexadecimal()` and `from_hexadecimal()` are `constexpr`.
- **Lists**: `combo()` (a popup lists the items, a choice closes it) and `list_box()` (a framed region that
  scrolls), over any random-access range of things convertible to `std::string_view`; `begin_combo()` and
  `begin_list_box()` take any items. Popups float over every window and close on a click outside, Escape or a
  choice.
- An idle frame of every input widget still allocates nothing (a test counts `operator new`).

## UI: menus, trees, tabs, popups, tooltips, drag and drop

```cpp
void
outliner(gfx::ui::UiFrame& frame,
         Scene& scene)
{
    using namespace gfx::ui;
    if (frame.begin_window("Outliner", UiWindowFlag::MENU_BAR))
    {
        if (frame.begin_menu_bar())
        {
            if (frame.begin_menu("File"))
            {
                if (frame.menu_item("Save", "Ctrl+S"))
                {
                    scene.save();
                }
                frame.menu_item("Autosave", {}, &scene.autosave);
                frame.end_menu();
            }
            frame.end_menu_bar();
        }
        if (frame.begin_tab_bar("Views", TabBarFlag::REORDERABLE))
        {
            if (frame.begin_tab_item("Objects"))
            {
                for (Object& object : scene.objects)
                {
                    frame.push_id(object.id);
                    const bool open = frame.tree_node(object.name, object.children.empty() ? TreeNodeFlag::LEAF : TreeNodeFlag::NONE);
                    frame.item_tooltip("Drag it onto another object to parent it");
                    if (frame.begin_drag_drop_source())
                    {
                        frame.set_drag_drop_payload("object", object.id);
                        frame.text_unformatted(object.name);
                        frame.end_drag_drop_source();
                    }
                    if (frame.begin_drag_drop_target())
                    {
                        if (const auto payload = frame.accept_drag_drop_payload("object"))
                        {
                            scene.parent(payload->data, object);
                        }
                        frame.end_drag_drop_target();
                    }
                    if (frame.begin_popup_context_item("object menu"))
                    {
                        if (frame.menu_item("Delete"))
                        {
                            frame.open_popup("Delete?");
                        }
                        frame.end_popup();
                    }
                    if (open)
                    {
                        frame.tree_pop();
                    }
                    frame.pop_id();
                }
                frame.end_tab_item();
            }
            frame.end_tab_bar();
        }
        if (frame.begin_modal("Delete?", UiWindowFlag::ALWAYS_AUTO_RESIZE))
        {
            frame.text_unformatted("Delete the object and its children?");
            if (frame.button("Delete"))
            {
                frame.close_current_popup();
            }
            frame.end_popup();
        }
    }
    frame.end_window();
}
```

- **Menus**: a window's menu bar (`UiWindowFlag::MENU_BAR`) or the display's (`begin_main_menu_bar()`); a press
  opens a menu, hovering another menu of the bar switches to it; rows of a menu open their submenus on hover
  (a move toward an open submenu keeps it open); `menu_item()` shows a shortcut's text and a check mark. From
  the keyboard: Tab to a bar menu, Down or Return opens it with its first item focused, Up and Down move,
  Right opens a submenu, Left closes it, Return chooses, Escape closes (the focus goes back to the menu).
- **Trees and headers**: `tree_node()` remembers its open state by identifier; flags open it on the arrow
  only or on a double click, make it a leaf or a bullet, span the width; Left and Right close and open it
  from the keyboard. `collapsing_header()` is a framed node, optionally with a close button;
  `set_next_item_open()` opens or closes the next one (always, once, when its window appears).
- **Tab bars**: the first tab is selected at once, a press selects another from the next frame; closable tabs
  (their close button or the middle button), reordering by dragging, leading and trailing tabs, tab buttons,
  a list of the tabs, tabs that shrink or scroll when they do not fit, tooltips for cut labels.
- **Popups**: `open_popup()` + `begin_popup()` at the mouse, stacked when opened from a popup, closed by a
  click outside, Escape, a choice or `close_current_popup()`; context popups on a right release over an item
  or a window; **modals** (`begin_modal()`): centered, the rest of the UI dimmed and unreachable until code
  (or their close button) closes them.
- **Tooltips**: `tooltip()` / `begin_tooltip()` at the mouse over everything; `item_tooltip()` once the mouse
  has stayed still over the item for `TOOLTIP_DELAY_SECONDS`.
- **Drag and drop**: an item held and moved past the drag threshold carries a typed payload (copied; any
  trivially copyable value) and a preview tooltip; targets accept payloads of their type, the smallest one
  under the mouse winning, and receive them when the button is released (or peek before). A payload held over
  a closed tree node or a tab opens it. Color buttons carry their color (`COLOR_PAYLOAD_TYPE`) onto color
  editors; a right click on a color editor opens its options.

## UI: tables, lists, splitters, plots

```cpp
void
file_browser(gfx::ui::UiFrame& frame,
             Folder& folder)
{
    using namespace gfx::ui;
    if (frame.begin_window("Files"))
    {
        constexpr TableFlag FLAGS = TableFlag::RESIZABLE | TableFlag::REORDERABLE | TableFlag::HIDEABLE | TableFlag::SORTABLE
                                    | TableFlag::SORT_MULTIPLE | TableFlag::ROW_BACKGROUND | TableFlag::BORDERS | TableFlag::SCROLL_Y;
        if (frame.begin_table("files", 3, FLAGS, {.x = 0, .y = 300}))
        {
            frame.table_setup_column("Name", TableColumnFlag::DEFAULT_SORT);
            frame.table_setup_column("Size", TableColumnFlag::WIDTH_FIXED, 80.0F);
            frame.table_setup_column("Kind");
            frame.table_setup_scroll_freeze(0, 1);
            frame.table_headers_row();
            if (const TableSortSpecifications sort = frame.table_sort_specifications(); sort.changed)
            {
                folder.sort(sort.columns);
            }

            // 100000 files: only the rows in view are submitted.
            UiListClipper clipper;
            clipper.begin(frame, static_cast<std::uint32_t>(folder.files.size()));
            while (clipper.step())
            {
                for (std::uint32_t row = clipper.display_start(); row < clipper.display_end(); ++row)
                {
                    File& file = folder.files[row];
                    frame.table_next_row();
                    frame.table_next_column();
                    frame.push_id(static_cast<std::int32_t>(row));
                    frame.selectable(file.name, &file.selected, SelectableFlag::SPAN_ALL_COLUMNS);
                    frame.pop_id();
                    frame.table_next_column();
                    frame.text("{} KB", file.size / 1024);
                    frame.table_next_column();
                    frame.text_unformatted(file.kind);
                }
            }
            frame.end_table();
        }
        frame.plot_lines("Read speed", folder.read_speeds, {.overlay = "MB/s", .size = {.x = 0, .y = 60}});
        frame.progress_bar(folder.indexing ? -1.0F : 1.0F, {}, folder.indexing ? "Indexing" : "Indexed");
    }
    frame.end_window();
}
```

- **Tables** (`begin_table()`): columns described every frame (`table_setup_column()`), fixed ones as wide as
  asked or as their content, stretched ones sharing the rest by weight (the `SIZING_*` policies choose the
  defaults). The mouse resizes a column by its right border (a double click fits it), moves one by dragging
  its header, sorts by a click on a header (Shift+click adds a column with `SORT_MULTIPLE`; `SORT_TRISTATE`
  allows no sort), and a right click on the header row opens the context menu: sizes, order, which columns are
  shown. `table_sort_specifications()` says how to sort and whether that changed. A scrolling table
  (`SCROLL_X`, `SCROLL_Y`) keeps its first rows and columns in view (`table_setup_scroll_freeze()`). Widths,
  order, visibility and sorting are kept between frames, also while the table is not submitted. Rows alternate
  their background (`ROW_BACKGROUND`), borders are drawn as asked, `table_set_background_color()` colors a row
  or a cell, selectables can span every column, and tree nodes indent the next rows' first column. Each column
  draws into its own channel (`DrawListSplitter`), so a table's cells merge into a few draw commands.
- **List clipper** (`UiListClipper`): of a long list of items of one height (a table's rows), only those in
  view (and those asked for with `include_item()`) are submitted; the cursor moves past the others, so the
  window still scrolls over the whole list. A table of 10000 rows scrolled every frame allocates nothing.
- **Splitters and resizable regions**: `splitter()` moves size between two areas; a child region with
  `ChildFlag::RESIZE_X` / `RESIZE_Y` is resized by its right or bottom edge (the size is kept).
- **Plots, progress bars, images**: `plot_lines()` and `plot_histogram()` (sampled to the pixels, the values
  under the mouse in a tooltip), `progress_bar()` (a negative fraction: indeterminate), `image()`,
  `image_rounded()` and `image_button()` (bindless sampled-image indices).

## UI: docking and layouts

```cpp
using namespace gfx::ui::literals;

// The editor's layout the first time (no saved layout): Outliner on the left, Console under the Scene.
void
default_layout(gfx::ui::UiContext& ui)
{
    gfx::ui::UiDockBuilder builder = ui.dock_builder("editor"_dock_space);
    const auto [left, rest] = builder.split(builder.root(), gfx::ui::ArrowDirection::LEFT, 0.2F);
    const auto [bottom, center] = builder.split(rest, gfx::ui::ArrowDirection::DOWN, 0.25F);
    builder.dock_window("Outliner", left);
    builder.dock_window("Console", bottom);
    builder.dock_window("Scene", center);
    builder.finish();
}

// Each frame: a dock space over the display (its empty center shows the 3D view behind), then the windows,
// docked or floating as the user arranged them.
void
editor_frame(gfx::ui::UiFrame& frame,
             Editor& editor)
{
    frame.dock_space("editor"_dock_space, {}, gfx::ui::DockNodeFlag::PASS_THROUGH_CENTRAL_NODE);
    if (frame.begin_window("Outliner"))
    {
        frame.text("{} objects", editor.objects.size());
    }
    frame.end_window();
    if (frame.begin_window("Console", editor.console_open))
    {
        frame.text_unformatted(editor.log);
    }
    frame.end_window();
    if (frame.begin_window("Scene"))
    {
        frame.text("{} draw calls", editor.draw_calls);
    }
    frame.end_window();
}

// At start and at exit: the layout as JSON (windows, dock trees, tables' columns).
void
restore_layout(gfx::ui::UiContext& ui,
               const std::optional<std::string>& saved)
{
    if (!saved || !ui.load_layout(*saved))
    {
        default_layout(ui);
    }
}

auto
layout_to_save(const gfx::ui::UiContext& ui) -> std::string
{
    return ui.save_layout();
}
```

- **Dock spaces** (`dock_space()`): in a window, or over the whole display when called outside any window. A dock
  space's layout is a tree of nodes split side by side or one above the other; each leaf holds docked windows as the
  tabs of its tab bar (the selected one is shown: the others' `begin_window()` returns false). The user drags a
  window over a node or another window: five squares offer to dock it as a tab or beside the node (a preview shows
  where); dragging a tab out of its bar undocks its window, dragging a separator resizes the nodes. Windows docked
  together outside a dock space form a floating tree with a host window that moves and resizes them.
- **By code**: `UiContext::dock_builder()` splits a dock space's root and docks windows by name;
  `set_next_window_dock()` docks the next window (by condition: always, once, the first time, when it appears);
  `is_window_docked()` and `window_dock_node()` tell where the current window is. `DockNodeFlag` keeps the central
  node free of docking or lets the mouse through it, forbids splits, undocking or resizing, hides a lone tab bar.
- **Layouts**: `save_layout()` writes the windows' places, every dock tree and the tables' columns (widths, order,
  visibility, sort) as JSON; `load_layout()` restores them, all or nothing, reporting each problem of a document with
  its JSON path. Windows and tables with `NO_SAVED_SETTINGS` are left out.

## UI: navigation, shortcuts and accessibility

```cpp
using namespace gfx::platform::literals;

// The game's schema with the UI's navigation actions and context: the keyboard's keymap and a gamepad's
// (A activates, B cancels, the d-pad and the left stick move the focus), rebindable and saved like the game's.
constexpr auto SCHEMA = gfx::platform::make_input_schema(
    gfx::ui::with_ui_navigation_actions(gfx::platform::actions(gfx::platform::action("jump"))),
    gfx::platform::context("gameplay", gfx::platform::bind("jump"_action, gfx::Key::SPACE)),
    gfx::ui::ui_navigation_context());

constexpr gfx::ui::KeyChord SAVE{.key = gfx::KeyCode::S, .modifiers = gfx::KeyModifier::CONTROL};

// Each frame: the navigation commands of the input system and the requests of screen readers go to the UI; the
// accessibility tree goes back to them.
void
editor_frame(gfx::ui::UiContext& ui,
             gfx::ui::UiPlatformInput& input,
             gfx::ui::UiAccessibilityAdapter& accessibility,
             const gfx::platform::InputFrame& actions,
             double seconds,
             Editor& editor)
{
    gfx::ui::UiFrameInput frame_input = input.frame_input(seconds);
    frame_input.navigation = gfx::ui::navigation_input(actions);
    frame_input.accessibility_requests = accessibility.take_requests();
    gfx::ui::UiFrame& frame = ui.begin_frame(frame_input);
    if (frame.begin_window("Editor", gfx::ui::UiWindowFlag::MENU_BAR))
    {
        if (frame.begin_menu_bar())
        {
            if (frame.begin_menu("File"))
            {
                // The menu item shows "Ctrl+S"; the chord chooses it while the menu is open.
                frame.set_next_item_shortcut(SAVE);
                editor.save_requested |= frame.menu_item("Save");
                frame.end_menu();
            }
            frame.end_menu_bar();
        }

        // Control+S while this window (or a window in it) has the keyboard focus.
        if (frame.shortcut(SAVE) || std::exchange(editor.save_requested, false))
        {
            editor.save();
            frame.announce("Saved");
        }
        frame.set_next_item_accessible_description("Seconds between automatic saves");
        frame.slider("Autosave", editor.autosave_seconds, 0, 600);
    }
    frame.end_window();
    static_cast<void>(ui.end_frame());
    accessibility.update(ui);
}
```

- **Navigation**: the keyboard keymap of `UiInputSettings::keyboard_navigation` turns keys into
  `UiNavigationCommand`s: the arrows move the focus to the nearest item in their direction (scored as Dear ImGui
  scores it), Tab and Shift+Tab step through the focus order, Space and Return activate, Return types a slider's
  value, Escape closes the top popup or drops the focus, Alt alone goes to the menu bar and back (Left and Right
  then go between its menus), Control+Tab cycles the windows, the Application key or Shift+F10 opens the focused
  item's context menu. Widgets that use an arrow keep it (a slider steps, a tree node opens or closes, a menu
  opens). The window scrolls to show the item the focus moves to. `UiFrameInput::navigation` brings the same
  commands from a gamepad (held moves repeat) and a stick's scrolling; `gfx.ui.platform` reads them from the
  input system's `ui_navigation` context (or `ui_gamepad_navigation_context()` to keep the built-in keymap).
- **Shortcuts**: `shortcut(chord, flags)` is true when its chord is pressed (by the layout's symbols, modifiers
  exactly) and routed to the call: by default from the window holding the keyboard focus, else the nearest
  window it is in; `ROUTE_GLOBAL` after those, `ROUTE_ACTIVE` for the active item, `ROUTE_ALWAYS` without routing.
  A text field being edited keeps the chords it edits with. `set_next_item_shortcut()` activates an item;
  `key_chord_text()` writes a chord as menus show it ("Ctrl+Shift+S").
- **Accessibility**: `UiContext::set_accessibility_enabled()` builds an accessibility tree each frame — windows,
  menu bars, tree nodes, tab bars, tables, lists and their items, with roles, names, values, numbers, states,
  bounds and actions — compared with the tree before, so that providers send only the changes.
  `set_next_item_accessible_label()`, `set_next_item_accessible_description()` and
  `set_next_item_accessibility_role()` override what a widget says; `announce()` reads a status message out.
  `UiAccessibilityAdapter` (gfx.ui.platform) gives the tree to screen readers through
  [AccessKit](https://accesskit.dev) (Windows UI Automation for now), enabling it when one connects, and
  their requests (focus, click, set a value, step, expand, open the context menu) back to the next frame.

## UI: a render thread

The thread that owns the platform builds UI frames; a render thread draws them. `end_frame()` publishes the
frame's draw data into one of three slots, in turn, skipping a slot that a `UiDrawDataLease` still holds;
`acquire_draw_data()` leases the slot just published, so the lists stay untouched while another thread reads
them. The renderer copies them into the frame's geometry buffer, after which the lease can go.

```cpp
// What the main thread hands over for a frame: a lease on the UI's draw data (and whatever else the frame draws).
struct FramePacket
{
    gfx::ui::UiDrawDataLease draw_data{};
    bool recreate_swapchain = false;
};

// The main thread, each frame: the UI frame, then its draw data to the render thread.
gfx::ui::UiFrame& frame = ui.begin_frame(input.frame_input(seconds));
editor_frame(frame);
static_cast<void>(ui.end_frame());
mailbox.put(FramePacket{.draw_data = ui.acquire_draw_data(), .recreate_swapchain = recreate});

// The render thread, each packet: the draw data into the image, read through the lease.
const gfx::ui::UiDrawData& data = packet.draw_data.data();
renderer.begin_frame(frame_number);
renderer.prepare(recorder, data);                                 // before the pass: atlas pages
{
    gfx::RenderingScope scope = recorder.begin_rendering({.area = area, .color_attachments = attachments});
    renderer.record(scope, data);                                 // the lists' geometry copied out
}
```

The render thread owns its frame pacing (`FrameTimeline`, `FrameCommandPools`) and the swapchain's
acquire, present and recreation; the main thread reads the window's events and only tells it to recreate
(`requires_swapchain_recreation()` → `WindowSwapchain::request_recreation()`), because a `WindowSwapchain`
is used by one thread at a time.

## Physics

`import gfx.physics;` (target `gfx::physics`) gives physics worlds behind one interface — rigid bodies,
colliders, joints and user constraints, XPBD soft bodies, triggers, queries and events — over four
backends: **Box3D** (Erin Catto's, MIT, fetched and pinned), the **reference** backend, made only of the
abstraction's own components (a spatial broad phase, GJK/EPA, sequential impulses, integrators), each
replaceable between steps, the **GPU** backend ([below](#physics-on-the-gpu): XPBD in compute shaders, built
with `GFX_PHYSICS_BACKEND_GPU_XPBD`), and a **null** backend that throws for everything (the template of a custom
backend). The physics library depends on gfx::core only (and Box3D for its backend, graphics for the GPU's): the
build checks it.
The math is constexpr where it can be (a hull, a projection, a frustum test can be constant expressions) and
uses SIMD at run time (cglm, SIMDe); steps are split over a `TaskScheduler`'s threads with the same results
on any number of threads.

```cpp
import std;
import gfx.physics;

using namespace gfx;
using namespace gfx::physics;

// A hull built at compile time (quickhull in a constant expression): a wedge.
constexpr auto WEDGE = convex_hull<6, 5, 18>(std::array{Vector3{}, Vector3{.x = 1}, Vector3{.y = 1}, Vector3{.z = 1},
                                                        Vector3{.x = 1, .z = 1}, Vector3{.y = 1, .z = 1}});

int main()
{
    ThreadTaskScheduler scheduler{4};
    const std::unique_ptr<PhysicsWorld> world =
        create_physics_world({.asynchronous_stepping = true, .task_scheduler = &scheduler}, PhysicsBackendKind::BOX3D);

    // A static floor, a dynamic wedge, a lid on a hinge that breaks above 800 N, a cloth pinned at two corners.
    const auto ground = world->create_rigid_body({.kind = BodyKind::STATIC});
    const auto floor = ground->add_collider({.shape = make_shape(BoxShape{.half_extents = {.x = 50, .y = 0.5F, .z = 50}}),
                                             .pose = {.position = {.y = -0.5F}}});
    const auto crate = world->create_rigid_body({.pose = {.position = {.y = 4}}});
    const auto crate_collider = crate->add_collider({.shape = make_shape(HullShape(WEDGE)), .density = 500});
    const auto lid = world->create_rigid_body({.pose = {.position = {.x = 0.5F, .y = 5.05F, .z = 0.5F}}});
    const auto lid_collider = lid->add_collider({.shape = make_shape(BoxShape{.half_extents = {.x = 0.5F, .y = 0.05F, .z = 0.5F}})});
    const auto hinge = world->create_joint(hinge_joint({.first = crate->handle(), .second = lid->handle(), .anchor = {.y = 5, .z = 0.5F},
                                                        .axis = {.z = 1}, .limits = JointLimits{.lower = -1.2F, .upper = 0},
                                                        .breaking = {.force = 800}}));
    SoftBodyDescription cloth = cloth_preset({.columns = 24, .rows = 24, .spacing = 0.05F, .origin = {.x = -0.6F, .y = 3, .z = -2}});
    cloth.pins = {pin_to_world(cloth, 0), pin_to_world(cloth, 23)};
    const auto flag = world->create_soft_body(cloth);
    const auto zone = world->create_trigger({.shape = make_shape(SphereShape{.radius = 2}), .pose = {.position = {.y = 1}}});

    // A step on the world's own thread (edits made meanwhile apply at the next one), then a ray cast answered by
    // the abstraction (a BVH over the colliders, then GJK) instead of Box3D's own queries.
    world->begin_step(1.0F / 60);
    world->wait_step();
    const QueryResult<RayHit> hit = world->ray_cast({.origin = {.y = 10}, .direction = {.y = -1}}, 100, {.engine = QueryEngine::ABSTRACTION});
    for (const TriggerEvent& event : world->events().triggers)
    {
        std::println("{} {}", event.kind, event.collider);   // ENTER, STAY, EXIT
    }
    return hit ? 0 : 1;
}
```

- **Shapes**: spheres, capsules, cylinders, cones, boxes (rounded or not), hulls (at compile time with
  `convex_hull<V, F, I>()`, at run time with `HullShape::from_points()`), triangles, triangle meshes, height
  fields (over a `std::mdspan`) and compounds; `make_shape()` makes one shape that colliders share.
- **Stepping**: creations and changes are recorded and applied, in order, at the start of the next step,
  whenever they are made; getters show the last completed step. `step()`, or `begin_step()` and
  `wait_step()` (on the world's own thread with `asynchronous_stepping`); a query made during a step returns
  `QueryFailureKind::STEP_IN_PROGRESS` at once (query between steps, from any number of threads);
  `is_step_finished()` says whether `wait_step()` would wait (a frame can draw the last step while the next runs).
- **Queries**: `ray_cast()`, `ray_cast_all()`, `shape_cast()`, `overlap()`, `closest_point()`, `contacts_of()`,
  through the backend's own queries (`QueryEngine::BACKEND`) or the abstraction's (`ABSTRACTION`); results are
  `std::expected<T, QueryFailure>`, without allocations.
- **Events** (`events()`, valid until the next step completes): contacts begun, ended and hit, triggers
  entered, stayed in and left, joints broken, bodies asleep and awake. A world that reads no contacts is made with
  `report_contacts = false`: no contact is gathered, no contact event made, `contacts_of()` answers UNSUPPORTED, the
  simulation unchanged (a GPU step a third shorter at 16 000 boxes, a Box3D step two thirds shorter).
- **Joints**: distance (rod, rope, spring, stub), hinge, ball and socket, slider, fixed, cone-twist and six
  degrees of freedom, with limits, motors, springs and breaking; **user constraints** (`UserConstraint`: rows
  with their Jacobians) on the reference backend.
- **Soft bodies**: particles with stretch, shear, bending, dihedral, volume and tether constraints (cloth,
  rope and tetrahedral volume presets), pinned to the world or to bodies, colliding with every shape kind and
  with themselves; simulated by the abstraction (XPBD) on any backend and coupled both ways with its rigid
  bodies.
- **Components** (`broad_phase()`, `narrow_phase()`, `solver()`, `integrator()`, `soft_body_integrator()` and
  their `replace_*()`): on the reference backend, a broad phase over a BVH, a loose octree or quadtree, a BSP,
  a hashed grid or sweep and prune; the GJK/EPA narrow phase; the sequential-impulse solver; semi-implicit
  Euler, Verlet or Runge–Kutta 4 integrators (XPBD for soft bodies). A broad phase lists its structure's nodes
  or cells for debug views (`structure_nodes()`: `SpatialNode` boxes with their depth and proxies).
- **Debug drawing** (`gfx.physics.debug_draw`, renderer-independent): `tessellate(shape)` turns any shape into a
  triangle mesh in its own frame (on the surface, normals out, closed for closed shapes; rounded boxes and hulls
  exactly rounded), to cache once per shape and draw at each collider's pose; `DebugLines` collects colored lines
  (boxes, axes, arrows, circles, contact points and normals) without allocating once warm.

What a renderer needs to draw a world for debugging, gathered between steps (the physics sandbox does this with
Vulkan, below):

```cpp
import std;
import gfx.physics;

using namespace gfx;
using namespace gfx::physics;

// Each shape's mesh made once (in the shape's frame: drawn at each collider's pose); lines made each frame.
struct DebugDrawing
{
    std::unordered_map<const Shape*, DebugMesh> meshes;
    DebugLines lines;
    std::vector<SpatialNode> nodes;
    std::array<ContactInfo, 64> contacts{};

    void gather(const PhysicsWorld& world,
                const RigidBody& body,
                std::span<const Collider* const> colliders)
    {
        for (const Collider* collider : colliders)
        {
            if (const auto [mesh, made] = meshes.try_emplace(collider->shape().get()); made)
            {
                mesh->second = tessellate(*collider->shape());
            }
            lines.add_box(collider->world_bounds(), {.red = 230, .green = 200, .blue = 60});
        }
        if (const QueryResult<std::span<ContactInfo>> found = world.contacts_of(body.handle(), contacts))
        {
            for (const ContactInfo& contact : *found)
            {
                lines.add_contacts(contact.manifold, {.red = 240, .green = 70, .blue = 50}, 0.05F, 0.3F);
            }
        }
    }

    // A broad phase shows its nodes or cells (the reference backend's structure, the GPU backend's two trees);
    // Box3D's refuses.
    void gather_broad_phase(PhysicsWorld& world)
    {
        try
        {
            world.broad_phase().structure_nodes(nodes);
        }
        catch (const BackendCapabilityError&)
        {
            return;
        }
        for (const SpatialNode& node : nodes)
        {
            lines.add_box(node.box, {.green = 200, .blue = static_cast<std::uint8_t>(255 - 20 * std::min(node.depth, 8U))});
        }
    }
};

int main()
{
    const std::unique_ptr<PhysicsWorld> world = create_physics_world({}, PhysicsBackendKind::REFERENCE);
    const auto ground = world->create_rigid_body({.kind = BodyKind::STATIC});
    const auto floor = ground->add_collider({.shape = make_shape(BoxShape{.half_extents = {.x = 10, .y = 0.5F, .z = 10}}),
                                             .pose = {.position = {.y = -0.5F}}});
    const auto ball = world->create_rigid_body({.pose = {.position = {.y = 0.5F}}});
    const auto ball_collider = ball->add_collider({.shape = make_shape(SphereShape{.radius = 0.5F})});
    world->step(1.0F / 60);

    DebugDrawing drawing;
    const std::array<const Collider*, 1> colliders{ball_collider.get()};
    drawing.gather(*world, *ball, colliders);
    drawing.gather_broad_phase(*world);
    std::println("{} mesh, {} lines", drawing.meshes.size(), drawing.lines.line_count());
}
```

What a backend cannot do throws `BackendCapabilityError` naming the capability (`PhysicsCapability`), why,
and what to do instead — never a silent approximation:

| | Box3D | Reference | GPU |
|---|---|---|---|
| Meshes and height fields | on static bodies | on any body | on any body |
| Compounds | one Box3D shape per part | any nesting | nested up to 4 levels |
| Static and dynamic friction | one coefficient | both | both |
| Six-degrees-of-freedom joints | no | yes | yes |
| User constraints | no | yes | no (their rows are C++ code) |
| Hulls | up to 128 vertices; cylinders and cones as hulls | any size, exact cylinders and cones | any size, exact cylinders and cones |
| Replacing its components | no | between steps | no |
| Continuous collision | Box3D's | speculative contacts | speculative contacts |
| Soft bodies | the abstraction's, coupled both ways | the abstraction's, coupled both ways | its own, in the same constraint graph as the rigid bodies |
| Its own queries (`QueryEngine::BACKEND`) | Box3D's | none: the abstraction answers | on the GPU, synchronous |
| Bodies in fluids (`PhysicsWorld::add_fluid()`), so in water ([below](#water-on-the-gpu)) | yes | yes | yes; its own waters move in its substeps |

A custom backend derives from `SteppedWorldBackend` (the framework records edits, publishes snapshots, runs
asynchronous steps, answers the abstraction's queries and steps soft bodies) and is constructed directly, or
becomes the factory's `PhysicsBackendKind::CUSTOM` through `GFX_PHYSICS_CUSTOM_BACKEND_TARGET`.

## Physics on the GPU

`PhysicsBackendKind::GPU_XPBD` (CMake option `GFX_PHYSICS_BACKEND_GPU_XPBD`, target `gfx::physics_gpu_xpbd`,
`import gfx.physics.gpu_xpbd;`) simulates rigid bodies, joints, soft bodies and triggers with **extended
position-based dynamics** entirely on the GPU, through the graphics library's compute subset: storage buffers
addressed through the bindless table, compute pipelines, dispatches (indirect where only the GPU knows a count),
barriers and a timeline semaphore — no CUDA, OpenCL, vendor extension or ray-tracing hardware. The CPU applies the
step's edits as patches, records one command buffer per step, submits it and reads the results back; every phase
of the step runs on the GPU. Its worlds are the interface's: the same objects, events, queries and errors as the
other backends' (the [design](docs/gpu-xpbd-design.md) records the decisions and what each phase built). It is the
only part of the physics library that depends on graphics; the rest still does not (the build checks it).

A world made on the application's device also offers `gpu_xpbd::gpu_world_services(world)`: **query batches** — rays
and sphere casts whose requests another GPU pass writes (the animation's ground probes) answered at the end of every
step by the backend's own query passes, results left in a buffer of the application's with no CPU work or readback —,
a timeline wait for the next step's first submission and the signal of the last step.

```cpp
import std;
import gfx;
import gfx.physics;
import gfx.physics.gpu_xpbd;

using namespace gfx::physics;

int main()
{
    // The application's device (shared with its renderer): the steps go to its compute queue.
    const std::unique_ptr<gfx::Instance> instance = gfx::create_instance(gfx::BackendKind::VULKAN, {});
    const std::array queues{gfx::QueueRequest{.type = gfx::QueueType::GRAPHICS}, gfx::QueueRequest{.type = gfx::QueueType::COMPUTE}};
    const std::unique_ptr<gfx::Device> device = instance->select_physical_device().create_device({.queues = queues});

    // What the backend needs of the device, probed: every missing capability in one BackendCapabilityError (each
    // with the value required and the value reported); else the limits found and the variants chosen.
    std::println("{}", gpu_xpbd::to_string(gpu_xpbd::capabilities(*device)));

    // Eight substeps of two position iterations; contacts and joints by graph coloring (or GpuSolverMode::JACOBI).
    const std::unique_ptr<PhysicsWorld> world = gpu_xpbd::create_physics_world(
        {.asynchronous_stepping = true, .solver = {.sub_steps = 8, .position_iterations = 2}}, *device,
        {.solver_mode = GpuSolverMode::GRAPH_COLORING});

    // A floor, a column of five boxes dropped onto each other, a cloth falling beside them.
    const auto ground = world->create_rigid_body({.kind = BodyKind::STATIC});
    const auto floor = ground->add_collider({.shape = make_shape(BoxShape{.half_extents = {.x = 20, .y = 0.5F, .z = 20}}),
                                             .pose = {.position = {.y = -0.5F}}});
    const auto cube = make_shape(BoxShape{.half_extents = {.x = 0.5F, .y = 0.5F, .z = 0.5F}});
    std::vector<std::unique_ptr<RigidBody>> boxes;
    std::vector<std::unique_ptr<Collider>> box_colliders;
    for (int level = 0; level < 5; ++level)
    {
        boxes.push_back(world->create_rigid_body({.pose = {.position = {.y = 0.6F + 1.1F * static_cast<float>(level)}}}));
        box_colliders.push_back(boxes.back()->add_collider({.shape = cube}));
    }
    const auto cloth = world->create_soft_body(cloth_preset({.columns = 16, .rows = 16, .spacing = 0.1F,
                                                             .origin = {.x = 2, .y = 2, .z = -0.75F}, .row_direction = {.z = 1}}));

    std::ptrdiff_t begun = 0;
    for (int frame = 0; frame < 180; ++frame)
    {
        world->begin_step(1.0F / 60);   // recorded and submitted on the world's thread; returns at once
        world->wait_step();             // the readback published: getters, events
        begun += std::ranges::count(world->events().contacts, ContactEventKind::BEGIN, &ContactEvent::kind);
    }

    // A ray answered on the GPU (the trees walked, the shapes hit as the CPU's queries hit them) and by the abstraction.
    const Ray down{.origin = {.y = 10}, .direction = {.y = -1}};
    const QueryResult<RayHit> on_gpu = world->ray_cast(down, 20, {.engine = QueryEngine::BACKEND});
    const QueryResult<RayHit> on_cpu = world->ray_cast(down, 20, {.engine = QueryEngine::ABSTRACTION});
    if (!on_gpu || !on_cpu)
    {
        return 1;
    }
    const StepStatistics statistics = world->statistics();   // its phases timed by GPU timestamps
    std::println("{} contacts begun; the column's top at {:.3f} m (GPU query), {:.3f} m (CPU query); narrow phase {:.3f} ms",
                 begun, 10 - on_gpu->distance, 10 - on_cpu->distance,
                 1000 * statistics.phase_seconds[std::to_underlying(StepPhase::NARROW_PHASE)]);
}
```

- **Two ways in**: the factory (`create_physics_world(description, PhysicsBackendKind::GPU_XPBD)`) makes the world
  a Vulkan instance and a device of its own on the most capable GPU that has what the backend needs (one compute
  queue; no validation layers); `gpu_xpbd::create_physics_world(description, device, settings)` runs it on the
  application's device, on its first compute queue (else its graphics queue), so one GPU holds the frames and the
  physics — the [sandbox](#examples) does this. The device must outlive the world.
- **The model** (Müller et al. 2020): collision detection once per step, at its start, with the boxes grown by
  the step's motion (speculative contacts); then `SolverDescription::sub_steps` substeps of integration,
  `position_iterations` projections of the constraints (the soft bodies' constraints by their static colors, then
  joints and contacts color by color) with their multipliers reset each substep, velocities from the substep's
  displacement and rotation, and a velocity pass (dynamic friction, restitution). Contacts push on the shapes'
  cores plus their margins (a spinning ball keeps its contact); a point that starts a step apart is held rigidly
  until its bodies touch (a ball at 150 m/s stops at a 5 cm wall), a resting one is soft at `contact_hertz`; static
  friction holds while the patch's tangential push stays within μs times its normal push, dynamic friction (μd),
  restitution and rolling resistance follow the interface's definitions. Joints become lists of parts (anchors,
  distance, aligned axes, angles within limits, motors, springs): multi-axis parts are solved as blocks, the angular
  parts of pinned joints turn their bodies about the pivot, and forces are averaged over the substeps for states and
  breaking. Soft bodies' particles are nodes of the same constraint graph, each with a sphere collider among the
  moving colliders, so their contacts with every shape kind and with each other are rigid contacts, both ways.
- **Collision**: two trees of collider boxes on the GPU (Karras 2012): the moving colliders' (particles included),
  rebuilt every step, and the static colliders', rebuilt only when one changes — 30-bit Morton codes, a stable radix
  sort, the hierarchy from the codes' common prefixes, bounds climbed from the leaves with acquire/release counters,
  optional treelet restructuring (Karras and Aila 2013: off by default, a per-step tree does not repay it) and a
  four-wide layout for traversal (by default: 38 to 59 % fewer steps finding pairs). Pairs are counted, scanned,
  then written (no atomic append). The narrow phase is the CPU's ported operation by operation — analytic pairs,
  GJK, EPA, face clipping, triangle meshes and height fields through the CPU's static BVH uploaded and walked in its
  order, active edges, compounds descended — and gives the CPU's manifolds: 99.9 % of random convex pairs and 96 to
  98 % of pairs with triangles at the same pose, the rest at a pose a fraction of a millimeter away (knife edges).
  Contact points keep their predecessors' anchors by feature, as the CPU's manifold cache does.
- **The solver**: Jones–Plassmann coloring every step (priorities hashed from stable keys, up to 32 colors; what is
  left is solved Jacobi-style with mass splitting), or `GpuSolverMode::JACOBI` (every constraint from the same
  positions, each body's corrections gathered in a fixed order); islands by label propagation, sleeping and waking.
  When the GPU finds more pairs, contacts or colors than the buffers hold, the step is replayed from its saved start
  with larger buffers: results are never truncated.
- **Capability probing**: `gpu_xpbd::capabilities(device)` checks what the backend requires — a compute queue,
  workgroups of 64 invocations, 16 KiB of shared memory, a 128 MiB storage-buffer range, the Vulkan memory model, the
  graphics library's core features, 192 free bindless storage buffers — and reports every missing one in one
  `BackendCapabilityError`, each with the value required and the value reported; otherwise `GpuXpbdCapabilities`
  (`to_string()`) gives the limits found, the variants chosen and the optional features (timestamps).
  `physics_backend_availability(PhysicsBackendKind::GPU_XPBD).reason` says what each GPU of the machine lacks.
- **Variants**: the passes that can use subgroup arithmetic (scans, reductions, sorts) are built twice, with
  subgroups and with shared memory, as two SPIR-V modules (a module declaring subgroup capabilities is invalid on a
  device without them); `GpuXpbdVariants::subgroups` chooses (`AUTOMATIC`, or `PORTABLE` to force the shared-memory
  modules). 64-bit atomics are reported, not used. Workgroup sizes and enumerations reach the shaders as
  specialization constants.
- **Determinism**: identical edits, descriptions and step durations give **the same bits** — states, events,
  contacts — on the same device, driver and variants, whatever the application's thread count: no floating-point
  atomics; every parallel output goes to a slot from a scan or a stable sort; colors come from hashed stable keys;
  gathers run in a fixed order; boxes join exactly; `precise` keeps the driver from fusing where the CPU does not.
  Different GPUs or drivers give different bits (their transcendental functions and fused operations differ).
- **Events and queries**: contacts BEGIN, HIT and END and `contacts_of()` come from the contacts the GPU reports
  touching (pairs of resting bodies carried over without GPU work); triggers are overlapped by the narrow phase at the
  step's end; the step's phases are timed by GPU timestamps (`statistics().phase_seconds`). `QueryEngine::BACKEND`
  queries walk the trees and test the shapes on the GPU and are synchronous: about 0.14 ms each on an RTX 5060 against
  0.001 ms for the abstraction's on the CPU, so many small queries are better asked of `QueryEngine::ABSTRACTION`
  (the same answers). `broad_phase().structure_nodes()` reads the two trees back for debug views.
- **Refused** (`BackendCapabilityError` when recorded): user constraints (their rows are C++ code) and replacing the
  broad phase, narrow phase, solver or integrator (`CUSTOM_*`).
- **Optimizations** (`GpuXpbdDescription::optimizations`, a `GpuOptimization` bitmask; every one by default,
  `GpuOptimization::NONE` runs the backend as it was before them and gives the same bits): `INCREMENTAL_LAYOUTS` keeps
  the colliders', joints' and soft bodies' layouts while the edits only move bodies (velocities, forces, impulses,
  kinematic moves, sleep); `SHARED_PIPELINES` makes the compute pipelines once per device for all its worlds and keeps
  them in a pipeline cache file when `pipeline_cache_path` names one (`gpu_xpbd::shared_pipeline_statistics(device)`
  says whether it was read). A step allocates nothing once its buffers have grown (checked by a test).

Measured in Release without the validation layers, a step with its recording, submission, wait and readback (graph
coloring / Jacobi):

| Scene | RTX 5060 Laptop GPU | Intel UHD Graphics (Raptor Lake) |
|---|---|---|
| A pyramid of 210 boxes (1600 contact points) | 3.9 / 1.3 ms | 4.2 / 3.7 ms |
| 1000 ball-and-socket joints in 50 chains | 2.1 / 1.4 ms | 5.0 / 4.1 ms |
| A self-colliding cloth of 64 × 64 particles on a sphere | 14.2 / 7.5 ms | 84 / 74 ms |
| 400 bodies falling through 100 trigger zones onto a floor | 1.9 / 1.4 ms | 2.1 / 3.4 ms |

**Conformance**: `gfx_physics_conformance_tests` runs the same 27 scenarios — free fall, stacks that sleep and wake,
kinematic platforms, every convex kind on a floor, spinning and bouncing balls, rolling resistance, fast bodies and thin
walls, meshes and height fields, friction, pendulum periods, limits, ropes, motors, breaking joints, events, triggers,
queries against the abstraction's, threads, soft bodies on tables, ropes holding bodies, momentum exchange, the same
bits twice and on four threads — on every simulating backend: Box3D, the reference backend, and the GPU backend on each
GPU, once with its optional features and once with the portable variants, a device without 64-bit atomics and the
Jacobi mode; with the validation layers. Each backend's refusals are listed with the suite: an operation it refuses
must throw `BackendCapabilityError` naming the capability, and one it does not refuse must succeed.

## Water on the GPU

`gfx::water` (`import gfx.water;`, [design](docs/water-design.md)) simulates rivers and lakes: depth-averaged **shallow water** on
square tiles of cells, advanced by compute passes on any device of the graphics library, whatever its backend. It needs no
physics backend, no window and no renderer (it takes the physics library's shapes, for what stands in the water). It is stepped
in one of two ways, and is the same water in both, to the last bit:

- **on its own**, by a `WaterSimulation`: waters, what stands in them or moves through them as the application says, and the
  bodies that float in them;
- **in a physics world of any backend**, by `WorldWaters{world, device}`: inside the world's steps, its static bodies standing in the
  water and its dynamic ones floating. What is lighter than water floats at its waterline, what is heavier sinks; a current
  carries them; they push the water aside, and their waves push back.

On its own:

```cpp
import std;
import gfx;
import gfx.physics.shapes;
import gfx.water;

using namespace gfx::water;

int main()
{
    const std::unique_ptr<gfx::Instance> instance = gfx::create_instance(gfx::BackendKind::VULKAN, {});
    const std::array queues{gfx::QueueRequest{.type = gfx::QueueType::COMPUTE}};
    const std::unique_ptr<gfx::Device> device = instance->select_physical_device().create_device({.queues = queues});

    // A basin of 64 m x 16 m, with 3 m of water behind a gate across its middle.
    WaterSimulation simulation{*device};
    const std::unique_ptr<Water> water = simulation.create_water({.domain = {.size_x = 64, .size_z = 16}});
    water->fill({.area = {{0, 0}, {32, 0}, {32, 16}, {0, 16}}, .level = 3});
    const WaterObstacleHandle gate =
        simulation.add_obstacle({.shape = gfx::physics::make_shape(gfx::physics::BoxShape{{0.5F, 3, 8}}), .pose = {.position = {32.5F, 3, 8}}, .kinematic = true});

    // The gate rises after half a second, at 3 m/s: the water runs out under it.
    for (int step = 0; step < 120; ++step)
    {
        if (step >= 30)
        {
            simulation.move_obstacle(gate, {.position = {32.5F, 3 + 0.05F * static_cast<float>(step - 29), 8}});
        }
        simulation.step(1.0F / 60);   // records its passes, submits them and waits for the GPU
    }
    const WaterStatistics now = water->statistics();
    std::println("{:.1f} m3 in {} tiles, up to {:.1f} m/s; {:.2f} ms of GPU time in the last step", now.volume, now.active_tiles, now.maximum_speed,
                 1000 * simulation.gpu_seconds());
    return now.maximum_speed > 1 ? 0 : 1;
}
```

In a physics world:

```cpp
import std;
import gfx;
import gfx.physics;
import gfx.water.physics;   // re-exports gfx.water

using namespace gfx::physics;
using namespace gfx::water;

int main()
{
    const std::unique_ptr<gfx::Instance> instance = gfx::create_instance(gfx::BackendKind::VULKAN, {});
    const std::array queues{gfx::QueueRequest{.type = gfx::QueueType::COMPUTE}};
    const std::unique_ptr<gfx::Device> device = instance->select_physical_device().create_device({.queues = queues});
    const std::unique_ptr<PhysicsWorld> world = create_physics_world({}, PhysicsBackendKind::BOX3D); // or any other: the same lines
    WorldWaters waters{*world, *device};

    // Standing in the water: every static and kinematic collider — here a rock whose top is above it.
    const auto rock = world->create_rigid_body({.kind = BodyKind::STATIC, .pose = {.position = {.x = -6}}});
    const auto rock_collider = rock->add_collider({.shape = make_shape(SphereShape{.radius = 1.5F})});
    // In the water: every dynamic body, by its density (the water's: 1000 kg/m3).
    const auto ball = world->create_rigid_body({.pose = {.position = {.x = -20, .y = 1}}});
    const auto ball_collider = ball->add_collider({.shape = make_shape(SphereShape{.radius = 0.4F}), .density = 500});

    // A canal of 64 m x 16 m, its bed 2 m down (or sampled from the world's ground: set_bathymetry(bake_bathymetry(...))),
    // filled to the height 0 with water that runs at a meter a second; what comes in at one end leaves at the other.
    const std::unique_ptr<Water> water = waters.create_water(
        {.domain = {.minimum_x = -32, .minimum_z = -8, .size_x = 64, .size_z = 16}, .coarsest_level = 2, .bed = -2});
    water->fill({.level = 0, .velocity = {.x = 1}});
    water->add_region({.mode = WaterRegionMode::RIVER, .parameters = {.manning_coefficient = 0.02F}});
    water->add_boundary({.kind = WaterBoundaryKind::INFLOW_DISCHARGE, .first = {-32, -8}, .second = {-32, 8}, .discharge = 32});
    water->add_boundary({.kind = WaterBoundaryKind::OUTFLOW_LEVEL, .first = {32, -8}, .second = {32, 8}, .level = 0});

    // Its surface for a renderer, two debug views, the water at a place after the next step.
    water->set_rendering(true);
    water->set_debug_enabled(true);
    water->set_debug_view(WaterDebugView::FROUDE | WaterDebugView::QUADTREE, true);
    for (int step = 0; step < 600; ++step)
    {
        world->step(1.0F / 60);
    }
    const WaterSampleTicket ticket = water->request_samples(std::array{WaterPoint{.x = -6, .z = 3}});
    world->step(1.0F / 60);

    const WaterStatistics now = water->statistics();
    const WaterSample beside = water->samples(ticket).value().front();
    const WaterBodyState afloat = water->bodies().front();
    const WaterRenderData shown = water->render_data();   // buffers shaders read through gfx/water/water.glsl
    std::println("{:.1f} m3 in {} tiles, {} updates a substep; {:.2f} m/s beside the rock", now.volume, now.active_tiles,
                 now.updates_per_substep, beside.velocity.x);
    std::println("the ball went {:.1f} m, {:.0f} % of it under water; {} tiles to draw", ball->state().pose.position.x + 20,
                 100 * afloat.submerged_share, shown.tile_count);
    return afloat.submerged_share > 0.4F && beside.velocity.x > 1 ? 0 : 1;
}
```

`WorldWaters` is a library of its own, `gfx::water_physics`. In a world of the GPU backend its waters are the world's own (as
`gpu_xpbd::create_water()` makes them), inside the world's substeps and on its arrays. In any other world they are a **fluid of the
world** (`PhysicsWorld::add_fluid()`), which every backend has to take, an application's own too: in each step the world gives the
waters its bodies, waits for the GPU, and gives the bodies the waters' forces. `PhysicsWorldDescription::asynchronous_stepping`
keeps that wait off the application's threads. Nothing else changes from backend to backend.

With an engine that is no `PhysicsWorld`, the application does the same by hand:

```cpp
import std;
import gfx;
import gfx.physics.interface;
import gfx.water;

int main()
{
    const std::unique_ptr<gfx::Instance> instance = gfx::create_instance(gfx::BackendKind::VULKAN, {});
    const std::array queues{gfx::QueueRequest{.type = gfx::QueueType::COMPUTE}};
    const std::unique_ptr<gfx::Device> device = instance->select_physical_device().create_device({.queues = queues});
    gfx::water::WaterSimulation simulation{*device};
    const std::unique_ptr<gfx::water::Water> lake = simulation.create_water({.domain = {.size_x = 32, .size_z = 32}, .bed = -2});
    lake->fill({.level = 0});

    // A crate of 60 kg, moved by an engine that only adds up its forces.
    const auto shape = gfx::physics::make_shape(gfx::physics::BoxShape{{0.25F, 0.25F, 0.25F}});
    const gfx::physics::MassProperties mass = shape->mass_properties(480);
    gfx::physics::RigidBodyState crate{.pose = {.position = {16, 0.5F, 16}}};
    const gfx::water::WaterBodyHandle floating = simulation.add_body({.parts = {{.shape = shape}}, .mass = mass, .state = crate});
    for (int step = 0; step < 600; ++step)
    {
        const float dt = 1.0F / 60;
        simulation.move_body(floating, {.state = crate});                            // where the engine has it (and its other forces)
        simulation.step(dt);
        const gfx::water::WaterBodyLoad load = simulation.body_load(floating);       // what the water did, a mean over the step
        crate.linear_velocity += dt * (load.force / mass.mass + gfx::Vector3{0, -9.81F, 0}); // the engine's step
        crate.pose.position += dt * crate.linear_velocity;
    }
    std::println("the crate floats {:.2f} m deep", 0.25F - crate.pose.position.y);
    return std::abs(crate.pose.position.y - 0.01F) < 0.02F ? 0 : 1;
}
```

The simulation moves the bodies itself between its substeps, by the water, the gravity and the forces it was told, and the load is
the mean of what the water did: light bodies stay in the water instead of leaping out of it, whatever the engine's step. A body
nobody moves goes where the water takes it (`body_state()`): debris needs no engine at all. Where the engine puts loads on light
bodies, it should also make them heavier by the water that moves with them for the step (`WaterBodyLoad::added_mass` says how), as
`WorldWaters` does.

- **The solver** is a finite-volume scheme (second order in space and time, HLL fluxes) that keeps water at rest at rest to the
  last bit over any ground, wets and dries, and loses no water: what is missing after a minute is the rounding of the cells'
  depths. It takes as many updates in each substep as its waves need, and runs the step again if they turn out faster.
- **Detail where it counts**: tiles of 32 × 32 cells, each level's cells twice as large, at most a level apart between neighbors. Fine where
  the water ends, around rocks and weirs and ahead of moving bodies, coarse in the open; dry ground has no tiles until water
  reaches it (declare the domain as wide as a flood may go: a dam that breaks floods the valley below it). Where levels meet,
  what leaves one enters the other. Tiles whose water is still are not simulated until a wave, a body or an edit comes
  (`WaterDescription::still_speed`), and ripples may fade over a distance (`WaterParameters::ripple_reach`): what is far from
  everything costs next to nothing.
- **What stands in it**: spheres, capsules, cylinders, cones, boxes, hulls and compounds of them, static or kinematic. Rocks and
  piers raise the ground, posts thinner than a cell narrow the way and drag, a gate closes it, a bridge counts once the water
  reaches it; meshes and height fields are ground (`bake_bathymetry()`).
- **Regions and boundaries**: lakes (gravity, friction, wind), rivers (their slope's flow or a flow map), inflows, outlets, springs, drains,
  open shores with sponges, weirs; changed while the water runs, a flood for instance (`flood_level` keeps the ground it may
  reach ready).
- **Finest where it is seen from**: `set_viewers()` names where a player or a camera is (`WaterViewer`: the finest cells within `radius` m).
  The cells then grow with the distance to the nearest one, twice as large each time it doubles; the tree changes a level a step
  where they come, and joins its tiles again after they left. Far away shorelines and bodies ask for less too
  (`WaterDescription::far_shoreline_level`, `far_body_level`), but for what plunges in: its splash starts in the finest cells anywhere, and
  its wave reaches the viewer when it should, lower by the short waves large cells cannot hold. Without viewers the water is as fine as its own rules ask, everywhere.
- **Coupling** (`WaterCoupling`): lift from the exact volume under the surface, drag facet by facet, added mass, the waves'
  push, with scales to tune; `WaterCoupling::layers` chooses the bodies.
- **Drawn without a copy**: `render_data()` names buffers of tiles, vertices (height, slope, velocity, foam, shore) and curtains of
  falling water; `gfx/water/water.glsl` (CMake variable `GFX_WATER_SHADER_INCLUDE_DIRECTORY`) reads them in the
  application's shaders, without cracks between levels. `set_query_batch()` answers places the application's GPU passes
  ask for.
- **26 debug views** (`WaterDebugView`: the tree, the obstacles, depth, velocity, Froude and CFL numbers, ripples and what makes
  them, forces, volumes, conservation...), each a switch of its own under a master switch; what is off records nothing, and the simulation is the same to the last
  bit whatever is shown.

### Drawing it

`gfx::water_renderer` (`import gfx.water.renderer;`) draws a water with the graphics library, whatever steps it and whatever draws
the rest of the scene; the simulation does not know of it. An application that would rather draw it itself reads `gfx/water/water.glsl`.

- **`WaterRenderer`** draws what the water shows as it is, inside a pass of the application, after its solids: the surface, falling
  water, the heatmap of a debug view, the debug lines.
- **`NearWater`** draws it finely around a player, over the finished solids: a tessellated window of 16 m with ripples, foam and
  spray of what moves in it, the wind's waves, what lies under it refracted and lit through them, what stands beside it mirrored; and the
  rest of the water in the same look. It needs `DeviceFeature::TESSELLATION_SHADER`.

```cpp
using namespace gfx::water;

// Once: the formats of the application's pass (its depth reversed: nearer is greater).
WaterRenderer renderer{device, {.color_format = gfx::Format::R8G8B8A8_UNORM, .samples = gfx::SampleCount::ONE}};
water.set_rendering(true);

// Each frame: a step, then its water in the pass.
simulation.step(1.0F / 60);
{
    gfx::RenderingScope pass = recorder.begin_rendering({.area = area, .color_attachments = colors, .depth_stencil_attachment = depth});
    pass.set_viewport({.width = 1280, .height = 720});
    pass.set_scissor(area);
    // ... the solids ...
    renderer.draw(pass, water.render_data(), water.debug_data(), {.view_projection = view_projection, .eye = eye, .seconds = time});
}
// The submission waits for the step, and signals `frames`; the step after next, which writes the same buffers again, waits for that.
const gfx::TimelineSemaphoreWait after_the_step = simulation.step_signal();
simulation.wait_before_next_step(frames.handle(), frame);
```

The **water example** (`gfx_water_example`, [Examples](#examples)) shows all of it; what it costs is in
[PERFORMANCE.md §13](docs/PERFORMANCE.md).

## Camera

`import gfx.camera;` (target `gfx::camera`) gives cameras that know nothing of a renderer, a window or an input
system: the application says which clip conventions its renderer expects — depth range `[0, 1]` (Vulkan,
Direct3D, Metal, WebGPU) or `[-1, 1]` (OpenGL), reversed depth, +Y up or down in normalized device
coordinates — and gets view, projection and inverse matrices, a world-space frustum, culling and screen rays.
The camera library depends on gfx::core and the physics foundations only (the build checks it).

```cpp
import std;
import gfx.camera;

using namespace gfx::camera;

// A camera 8 units back and 3 up, looking at the origin: reversed depth and an infinite far plane, the usual
// choice with a floating-point depth buffer.
const std::unique_ptr<Camera> camera = create_camera(
    {.projection = PerspectiveProjection{.vertical_field_of_view = 1.0F, .aspect_ratio = 16.0F / 9.0F,
                                         .near_plane = 0.1F, .far_plane = INFINITE_FAR_PLANE},
     .clip = {.reversed_depth = true},
     .position = {.y = 3, .z = 8}});
camera->look_at({});

// Matrices for the renderer, culling, and picking under the mouse.
const gfx::Matrix4 view_projection = camera->view_projection();
const bool visible = camera->classify(Aabb::from_center({}, {.x = 1, .y = 1, .z = 1})) != FrustumIntersection::OUTSIDE;
const Ray picking = camera->screen_to_world_ray({.x = 960, .y = 540}, {.width = 1920, .height = 1080});

// A first-person controller, fed with values the application computes from its input.
const std::unique_ptr<CameraController> walker = create_camera_controller(FirstPersonControllerDescription{.speed = 4});
walker->update(*camera, {.movement = {.z = 1}, .look = {.x = 0.01F}, .seconds = 1.0F / 60});

// The same functions at compile time, without a camera object: a map camera looking straight down.
constexpr CameraDescription map{.projection = orthographic({.width = 100, .height = 100, .near_plane = 0, .far_plane = 200}),
                                .position = {.y = 100},
                                .orientation = gfx::Quaternion::from_axis_angle({.x = 1}, -std::numbers::pi_v<float> / 2)};
static_assert(camera_frustum(map).contains({.x = 10, .z = -20}));
```

Conventions: right-handed world and view space, the camera looking along -Z with +Y up; column-major matrices
of column vectors; unit quaternions for orientations (no Euler angles are kept, so the camera itself has no
gimbal lock; `set_orientation_from()` and `yaw_pitch_roll()` convert). Screen points are pixels of a viewport,
origin at its top-left corner. Controllers (free fly, first person, orbit) clamp pitch and distance; an
application's own camera (off-axis stereo, jittered projections) derives from `Camera` and is constructed directly.

## Animation

`import gfx.animation;` (target `gfx::animation`) is skeletal animation from asset to palette: skeletons up to 256 joints,
clips sampled and blended with SIMD, graphs (blends, blend spaces, layers, masks, additive layers, state machines with
crossfades and inertialization, sync groups, root motion, events) **checked at compile time** when written in code, and an
`AnimationSystem` that updates every character on a job scheduler without allocating, choosing per character and per frame where
its joints and vertices are computed — evaluated on the CPU, evaluated on the GPU (the graph's control on the CPU, its pose as
a program the GPU resolver runs), played from a bone texture, kept or skipped; skinned on the CPU, by one GPU compute pass, or in
the application's vertex shaders. Inverse kinematics (two-bone, FABRIK, full-body), adaptive
movement (feet on uneven ground, slopes, stairs, balance) and ragdolls (passive and active, blended with the animation) are in
the same libraries. The runtime depends on the core library and the profiler only; the bridges add the rest:

| Target | Import | Adds |
|---|---|---|
| `gfx::animation_import` | `import gfx.animation.import;` | importers (glTF through cgltf, FBX and OBJ through ufbx, BVH, Collada and more through assimp) and the asset compiler; `gfx_add_animation_assets()` imports at build time into a `.gfxanim` file or a module holding it |
| `gfx::animation_gpu` | `import gfx.animation.gpu;` | the GPU resolver: pose evaluation on the GPU (clips, blends, layers, additives, crossfades, inertialization, snapshots, two-bone, FABRIK and look-at IK; no CPU pose), compute skinning bit-exact with the CPU, palettes for vertex shaders, bone, vertex-animation and morph textures, crowds played from textures |
| `gfx::animation_gpu_physics` | `import gfx.animation.gpu_physics;` | the GPU resolver and a GPU XPBD world together: characters adapted to the ground on the GPU, their probes answered by the world's query batch; ragdolls following GPU-evaluated poses and shown from their bodies through the world's body feed, active ragdolls' muscles in the evaluation pass |
| `gfx::animation_physics` | `import gfx.animation.physics;` | ground probes answered by a physics world, ragdolls, active ragdolls (stable PD muscles, a root assist, stagger and recovery) |

```cpp
import std;
import gfx.core.jobs;
import gfx.core.math;
import gfx.animation;
import gfx.animation.physics;
import gfx.physics;

using namespace gfx::animation::literals;
namespace animation = gfx::animation;
namespace physics = gfx::physics;

// A graph written in code is checked by the compiler: an unknown state, an unreachable one or a parameter of the wrong
// kind is a compile error naming it.
constexpr animation::AnimationGraphDefinition LOCOMOTION = animation::make_animation_graph([](animation::GraphBuilder& graph) {
    return graph.blend(graph.clip("idle"), graph.clip("walk"), graph.float_parameter("speed"));
});

// A clip swinging the legs (assets usually come from gfx_add_animation_assets() at build time).
auto
walk_cycle(const animation::SkeletonView& skeleton,
           float amplitude) -> animation::AnimationClip
{
    std::vector<float> times;
    std::array<std::vector<float>, 2> rotations;
    for (int key = 0; key <= 8; ++key)
    {
        const float angle = amplitude * std::sin(static_cast<float>(key) / 8.0F * 6.2831853F);
        times.push_back(static_cast<float>(key) / 8.0F);
        for (std::size_t leg = 0; leg < 2; ++leg)
        {
            const gfx::Quaternion turn = gfx::Quaternion::from_axis_angle({.x = 1.0F}, leg == 0 ? angle : -angle);
            rotations[leg].insert(rotations[leg].end(), {turn.x, turn.y, turn.z, turn.w});
        }
    }
    const std::array tracks{
        animation::ClipTrackDescription{.target = animation::TrackTarget::ROTATION, .target_index = 1, .times = times, .values = rotations[0]},
        animation::ClipTrackDescription{.target = animation::TrackTarget::ROTATION, .target_index = 4, .times = times, .values = rotations[1]}};
    return animation::AnimationClip{skeleton, {.name = amplitude > 0.0F ? "walk" : "idle", .duration = 1.0F, .tracks = tracks}};
}

int main()
{
    // A skeleton: a pelvis 0.95 m up and two legs (hip, knee, ankle).
    const auto at = [](float x, float y) { return animation::JointTransform{.translation = {.x = x, .y = y}}; };
    const std::array joints{animation::JointDescription{.name = "pelvis", .rest = at(0.0F, 0.95F)},
                            animation::JointDescription{.name = "thigh_l", .parent = 0, .rest = at(0.1F, -0.05F)},
                            animation::JointDescription{.name = "calf_l", .parent = 1, .rest = at(0.0F, -0.42F)},
                            animation::JointDescription{.name = "foot_l", .parent = 2, .rest = at(0.0F, -0.40F)},
                            animation::JointDescription{.name = "thigh_r", .parent = 0, .rest = at(-0.1F, -0.05F)},
                            animation::JointDescription{.name = "calf_r", .parent = 4, .rest = at(0.0F, -0.42F)},
                            animation::JointDescription{.name = "foot_r", .parent = 5, .rest = at(0.0F, -0.40F)}};
    animation::Skeleton body{"walker", joints};

    // The library holds assets, objects built in code and graphs; the system updates characters on a job scheduler.
    animation::AnimationLibrary library;
    const animation::ClipHandle idle = library.add_clip(walk_cycle(body.view(), 0.0F));
    const animation::ClipHandle walk = library.add_clip(walk_cycle(body.view(), 0.5F));
    const animation::SkeletonView skeleton = body.view();
    const animation::SkeletonHandle skeleton_handle = library.add_skeleton(std::move(body));
    const animation::AnimationGraphHandle graph = library.add_graph(animation::AnimationGraph{LOCOMOTION});
    gfx::ThreadJobScheduler jobs{4};
    animation::AnimationSystem system{library, {.scheduler = &jobs}};

    // A physics world with a floor and a step under the left foot; the adaptive layers place the feet on what its queries find
    // (not on the character's own ragdoll: its layer is left out of the probe's).
    std::unique_ptr<physics::PhysicsWorld> world = physics::create_physics_world({}, physics::PhysicsBackendKind::REFERENCE);
    std::unique_ptr<physics::RigidBody> ground = world->create_rigid_body({.kind = physics::BodyKind::STATIC});
    std::unique_ptr<physics::Collider> floor = ground->add_collider(
        {.shape = physics::make_shape(physics::BoxShape{.half_extents = {.x = 20.0F, .y = 0.5F, .z = 20.0F}}), .pose = {.position = {.y = -0.5F}}});
    std::unique_ptr<physics::Collider> step = ground->add_collider(
        {.shape = physics::make_shape(physics::BoxShape{.half_extents = {.x = 0.1F, .y = 0.075F, .z = 0.3F}}), .pose = {.position = {.x = 0.15F, .y = 0.075F}}});
    world->step(1.0F / 60.0F);
    constexpr physics::LayerMask RAGDOLL_LAYER = physics::LayerMask::LAYER_1;
    const animation::PhysicsGroundProbe probe{*world, {.layers = ~std::to_underlying(RAGDOLL_LAYER)}};
    animation::ProceduralRig rig{.pelvis = 0, .foot_count = 2};
    rig.feet[0] = {.thigh = 1, .calf = 2, .foot = 3, .ankle_height = 0.08F};
    rig.feet[1] = {.thigh = 4, .calf = 5, .foot = 6, .ankle_height = 0.08F};
    const animation::ProceduralPosePipeline adaptive{rig};

    // A character: its graph, the clips of the graph's slots, its adaptive layers.
    const std::array clips{animation::ClipSlotBinding{.slot = "idle"_clip_slot, .clip = idle},
                           animation::ClipSlotBinding{.slot = "walk"_clip_slot, .clip = walk}};
    animation::Character walker = system.create_character({.graph = graph, .skeleton = skeleton_handle, .clips = clips, .procedural = &adaptive});
    walker.set_parameter("speed"_parameter, 0.0F);

    // A ragdoll of three parts following the animated pose (kinematic, on its own collision layer that the probes leave out).
    const std::array parts{animation::RagdollPartDescription{.joint = 0, .shape = animation::RagdollShape::SPHERE, .radius = 0.12F, .mass_fraction = 0.5F},
                           animation::RagdollPartDescription{.joint = 1, .end = 3, .radius = 0.06F, .mass_fraction = 0.25F, .parent = 0},
                           animation::RagdollPartDescription{.joint = 4, .end = 6, .radius = 0.06F, .mass_fraction = 0.25F, .parent = 0}};
    animation::RagdollInstance ragdoll = animation::RagdollBuilder::build(*world, skeleton, {.parts = parts, .filter = {.category = RAGDOLL_LAYER}},
                                                                          skeleton.rest_pose(), walker.world_transform());

    // Frames: probes between physics steps, the update, the kinematic ragdoll following, the step.
    for (std::uint64_t frame = 1; frame <= 120; ++frame)
    {
        system.run_probes(&probe);
        const animation::AnimationFrameReport& report = system.update({.delta_seconds = 1.0F / 60.0F, .frame = frame});
        ragdoll.follow(skeleton, walker.local_pose(), walker.world_transform(), 1.0F / 60.0F);
        world->step(1.0F / 60.0F);
        if (frame == 120)
        {
            const gfx::Vector3 left = animation::model_transform(skeleton, walker.local_pose(), 3).translation;
            const gfx::Vector3 right = animation::model_transform(skeleton, walker.local_pose(), 6).translation;
            std::println("{} character adapted ({} probes cast this frame, the others reused); ankles {:.3f} m (on the 15 cm step) and {:.3f} m (on the floor)",
                         report.adapted, report.probes_cast, left.y, right.y);
        }
    }
}
```

What to call when in a frame, the collision layers to give ragdolls, hot reload, logging and telemetry, tuning active ragdolls
and the production checklist are in [docs/animation-guide.md](docs/animation-guide.md); the design and each phase's record in
[docs/animation-design.md](docs/animation-design.md); the validation report (performance results, test coverage, hardening
checklist, remaining risks) in [docs/animation-validation-report.md](docs/animation-validation-report.md).

Measured (Release, i9-14900HX, RTX 5060 Laptop): 500 characters updated in 0.98 ms on 6 threads; 500 characters × 5 000
vertices skinned by the GPU pass in 0.49–0.53 ms; 10 000 characters played from bone textures in 0.005 ms of CPU; a two-bone
solve 0.35 µs, a full-body solve 8.1 µs; the adaptive layers of 100 characters 0.21 ms on one thread; 50 active ragdolls'
controllers 0.53 ms on one thread.

## Asset manager

`gfx::assets` (`import gfx.assets;`) is one loading path for every kind of content. A program asks for an asset by its GUID
and gets a typed reference at once. The bytes are read from cooked packs (`.gfxpack`) on an IO thread and decoded on worker
threads. A GPU part goes up through a `GpuSink`. The asset is published at the program's next `pump()`; until then `get()`
returns the type's placeholder.

On top of that path sit three pillars:
- **virtual textures**: terrain-sized textures streamed by tile from GPU feedback;
- **virtualized geometry**: million-triangle meshes drawn from clusters chosen on the GPU, streamed by page;
- **world streaming**: a world cooked into cells, loaded and activated around moving sources.

The library links only core and the profiler; graphics, physics, animation and UI content arrive through bridges. The design
and each phase's record are in [docs/asset-manager-design.md](docs/asset-manager-design.md), the cooked formats in
[docs/asset-formats.md](docs/asset-formats.md), moving a library onto it in
[docs/asset-migration.md](docs/asset-migration.md), the measurements in [docs/PERFORMANCE.md](docs/PERFORMANCE.md) §9–§12.

```cpp
import std;
import gfx.assets;

using namespace gfx::assets;
using namespace gfx::assets::literals;

// An asset type of the program's own: a name, a decoder from cooked bytes, a placeholder.
struct Dialogue
{
    static constexpr std::string_view ASSET_TYPE_NAME = "Dialogue";

    std::string text{};

    static auto decode(const DecodeInput& input) -> std::expected<Dialogue, AssetError>
    {
        return Dialogue{.text = std::string{reinterpret_cast<const char*>(input.bytes.data()), input.bytes.size()}};
    }

    static auto placeholder() -> Dialogue
    {
        return Dialogue{.text = "..."};
    }
};

constexpr AssetGuid GREETING = "6f1c0a52-3d8e-4b7a-9c21-5e0f4a8b7d01"_guid;
constexpr AssetGuid FAREWELL = "6f1c0a52-3d8e-4b7a-9c21-5e0f4a8b7d02"_guid;

auto
main() -> int
{
    // A pack (the cooker writes them: gfx_asset_cooker, or gfx_add_assets() in CMake).
    {
        PackWriter writer{"dialogues.gfxpack"};
        const std::string_view greeting = "Welcome to the village.";
        const std::string_view farewell = "Safe travels.";
        for (const auto& [guid, text] : {std::pair{GREETING, greeting}, std::pair{FAREWELL, farewell}})
        {
            writer.add({.guid = guid, .type = AssetTypeId::from_name(Dialogue::ASSET_TYPE_NAME), .version = 1,
                        .bytes = std::as_bytes(std::span{text})});
        }
        static_cast<void>(writer.finish());
    }

    // The pack mounted and read around the operating system's cache, decoding on worker threads.
    ThreadPoolIoBackend io;
    VirtualFilesystem filesystem{io};
    if (!filesystem.mount({.path = "dialogues.gfxpack"}))
    {
        return 1;
    }
    PackAssetSource source{filesystem};
    gfx::ThreadJobScheduler jobs;
    AssetManager manager{{.source = &source, .jobs = &jobs}};
    manager.register_type<Dialogue>();

    // A typed reference at once, a bundle with its progress; pump() once a frame publishes what finished.
    const AssetReference<Dialogue> greeting = manager.request<Dialogue>(GREETING);
    const Bundle level = manager.request_bundle(std::array{GREETING, FAREWELL});
    std::println("before: {}", manager.get(greeting).text); // the placeholder
    for (std::uint64_t frame = 1; !manager.progress(level).complete(); ++frame)
    {
        manager.pump(frame);
        std::this_thread::sleep_for(std::chrono::milliseconds{1});
    }
    std::println("after: {} ({} of {} ready)", manager.get(greeting).text, manager.progress(level).ready, manager.progress(level).total);
}
```

What else it does, in short:
- **Cooking.** Importers run in tools only: PNG/TGA/BMP/HDR/DDS/KTX2/EXR textures encoded to BC1–BC7, glTF scenes with Draco
  and meshopt, GLSL/HLSL shaders, WAV/FLAC/MP3/Vorbis/Opus sounds, JSON and binary blobs, TetGen meshes. The cooker keeps a
  derived-data cache, writes deterministic packs, takes settings and fixed GUIDs from `.meta` sidecars, and writes the SPDX
  bill of materials.
- **Pumping.** `pump()` never waits. Budgets (CPU and GPU bytes, IO and upload bytes a frame) defer what does not fit, and a
  `ResidencyGovernor` asks every provider to shrink under memory pressure.
- **Hot reload.** `AssetHotReloader` watches sources, cooks what changed into patch packs and reloads those assets behind the
  same handles.

**Measured** (Release, i9-14900HX, NVMe, `PERFORMANCE.md` §12):

| Operation | Time |
|---|---|
| resolving a handle | 1.7 ns |
| a deduplicated request | 62 ns |
| a new batched request | 95 ns |
| `pump()` at 100 000 live assets | 7.3 µs |

Other results:
- tiles and geometry pages arrive within 3–7 frames at the 99th percentile;
- no cell is entered before it is active, from 2 to 120 m/s;
- metadata is 119 bytes an asset;
- a steady frame makes no heap allocation;
- a simulated hour of world streaming shows no memory growth.

`gfx_asset_benchmark --check-baseline benchmarks/assets/baselines` holds the micro benchmarks to this machine's baseline (5 %).

Six examples show it in a window (Examples below): the basics (typed handles, a bundle with its progress, hot reload), a
virtual-textured terrain, a field of virtualized meshes, a streamed city, a virtual world, and an open world with physics and
characters.

## Profiler

`import gfx.profiler;` (target `gfx::profiler`, which depends on gfx::core only) and the macros of
`<gfx/profiler.hpp>` time any code of any library: scopes, counters, memory sizes, markers and asynchronous spans.
Each thread records into a lock-free ring of its own, about 50 ns a scope in an optimized build, and the profiler
gathers the records into the frames of a session. A session's trace exports to Chrome's JSON format
(chrome://tracing, ui.perfetto.dev) or to a compact binary format, compressed with zstd on request. It also makes a
report: each stage's total, per-frame and per-call times with percentiles, each frame's CPU and GPU time, how much
they overlapped, and the counters. With the option `GFX_PROFILER` off (the Release build), every macro expands to
nothing: no code, no data, its arguments not evaluated (a test compares the object files with and without them).

```cpp
#include <gfx/profiler.hpp>   // the macros (before the imports)
import std;
import gfx.profiler;

void simulate(int bodies)
{
    PROFILE_FUNCTION();                 // a scope named after the function
    {
        PROFILE_SCOPE("broad phase");   // a scope until the end of the block
    }
    PROFILE_COUNTER("bodies", bodies);  // a sample of a counter
}

int main()
{
    const std::unique_ptr<gfx::profiler::Profiler> profiler = gfx::profiler::create_profiler();
    gfx::profiler::set_current_profiler(profiler.get());   // the macros record into it, from any thread
    const gfx::profiler::SessionHandle session = profiler->create_session({.name = "simulation"});
    for (int frame = 0; frame < 120; ++frame)
    {
        profiler->begin_frame(session);
        simulate(1000);
        static_cast<void>(profiler->end_frame(session));
    }
    const gfx::profiler::Trace trace = profiler->finalize_session(session);
    gfx::profiler::set_current_profiler(nullptr);

    // A Chrome trace, and a report of the frames after the first 20 as Markdown tables.
    gfx::profiler::export_trace(trace, gfx::profiler::TraceFormat::CHROME_JSON, "simulation.json");
    std::println("{}", gfx::profiler::to_markdown(gfx::profiler::make_report(trace, {.skipped_frames = 20})));
}
```

`import gfx.profiler.graphics;` (target `gfx::profiler_graphics`) times GPU work. A `GpuTimer` writes timestamps
around scopes of commands with the graphics library's query pools, reads them back frames later and places them on the
CPU's timeline, as a GPU track of the same frames. It calibrates the GPU's clock against the CPU's when the device can
(`DeviceFeature::CALIBRATED_TIMESTAMPS`) and estimates it otherwise:

```cpp
#include <gfx/profiler.hpp>
import std;
import gfx;
import gfx.profiler;
import gfx.profiler.graphics;

// Once: a timer for the compute queue's command buffers, joined to the current profiler (its scopes become a GPU track).
auto make_timer(gfx::Device& device) -> std::unique_ptr<gfx::profiler::GpuTimer>
{
    auto timer = std::make_unique<gfx::profiler::GpuTimer>(device, gfx::profiler::GpuTimerDescription{.queue = gfx::QueueType::COMPUTE, .frames_in_flight = 2});
    gfx::profiler::attach_to_current_profiler(*timer);
    return timer;
}

// Each frame's commands, timed.
void record(gfx::profiler::GpuTimer& timer, gfx::CommandBuffer& commands, gfx::ComputePipelineHandle blur)
{
    gfx::ComputeRecorder recorder{commands};
    timer.begin_frame(recorder);                                  // before the frame's first scope
    {
        PROFILE_GPU_SCOPE("blur", recorder, timer);               // timestamps around the block's commands
        recorder.bind_pipeline(blur);
        recorder.dispatch(240, 135);
    }
    PROFILE_DISPATCH("sharpen", recorder, timer, 240, 135, 1);    // a dispatch between two timestamps
}
```

The physics library is instrumented throughout: every stage of a step (the framework's; Box3D's, with Box3D's own
profile as counters; the reference backend's; the soft-body solver's; every pass of the GPU backend), with counters
(bodies, pairs, contact points, colors, dispatches, barriers). `python build.py --profile` builds the `profile`
configuration (Release with the profiler on, in `build/profile`), the one to measure in; the physics sandbox writes a
Chrome trace of its frames with `--trace <file.json>`, and the physics benchmark one of each run ([below](#performance)).

## Performance

The physics benchmark (`benchmarks/physics`, target `gfx_physics_benchmark`) steps seven scenes through
`PhysicsWorld::step()` on Box3D (16 scheduler threads) and on the GPU backend. The scenes are 50 000 resting boxes, a
pyramid of 29 370 boxes, a cloth of 99 856 particles, 100 chains of 200 rods, 10 000 boxes under a cloth of 50 176
particles, a lattice of 1 000 balls joined by 100 000 rods, and two worlds of 25 000 boxes on one GPU. Each scene has a
quality check that both backends must pass: the pyramid stands, the chains and the lattice hold together, the cloth lies
where it should. Each run writes a Chrome trace and a generated report (`benchmark_report.md`: percentiles, CPU work, GPU
busy, overlap and idle shares, Box3D's own time). On this laptop (Intel Core i9-14900HX, NVIDIA GeForce RTX 5060 Laptop
GPU, Windows' "Silent" power scheme), the GPU backend steps every scene faster than Box3D:

| Scene | Bodies, particles, joints | Box3D | GPU | Speed-up |
|---|---|---|---|---|
| 50 000 resting boxes | 50 000 boxes | 23.6 ms | 11.6 ms | 2.0× |
| a pyramid | 29 370 boxes | 109.6 ms | 45.6 ms | 2.4× |
| a cloth | 99 856 particles | 83.4 ms | 14.4 ms | 5.8× |
| 100 chains | 20 000 bodies, 20 000 rods | 5.6 ms | 3.5 ms | 1.6× |
| boxes under a cloth | 10 000 boxes, 50 176 particles | 44.2 ms | 18.7 ms | 2.4× |
| a lattice | 1 000 balls, 100 100 rods | 75.9 ms (fails its check) | 7.7 ms | 9.9× |
| two worlds | 2 × 25 000 boxes | 16.1 ms | 12.4 ms | 1.3× |

Box3D's lattice comes apart: it fails its check, so that scene is not judged. With sleeping on (`--sleep`), resting
worlds cost the GPU backend about 1 ms a step: 50 000 boxes 1.3 ms (Box3D 12.4 ms), the pyramid 1.0 ms (Box3D's
pyramid never falls asleep: 101 ms), two worlds 1.6 ms (Box3D 10.4 ms). In worlds of a few thousand bodies in motion
(piles, walls, chains), Box3D is faster per step: the GPU backend pays a fixed cost per pass, hundreds of dispatches a
step, that small worlds do not amortize; from about 16 000 bodies it is ahead there too (the [comparison](#examples)
shows both).

[Water](#water-on-the-gpu) adds 0.47 ms of the same GPU to a step (51 200 cells of 25 cm with 50 bodies in them and 300 colliders;
[PERFORMANCE.md §13](docs/PERFORMANCE.md#13-water-on-the-gpu-2026-12-20)).

The work behind those numbers is in [docs/PERFORMANCE.md](docs/PERFORMANCE.md): where each step's time went before
and after, and each optimization with what it measured. Every GPU optimization is a bit of `GpuOptimization` in
`GpuXpbdDescription::optimizations`; all are on by default, and `GpuOptimization::NONE` runs the backend as it was
before them. Most give the same bits; tests check each against the baseline.

```bash
python build.py --profile
build/profile/benchmarks/physics/gfx_physics_benchmark.exe --scenes pyramid,cloth --backends box3d,gpu_xpbd
```

`--scenes` and `--backends` pick what runs (every scene, Box3D and the GPU backend by default), `--steps` and
`--warm-up` the steps measured and the steps before them (1 000 and 100), `--scale` multiplies every scene's counts,
`--sleep` turns sleeping on, `--gpu-optimizations "A | B"` (or `NONE`) sets the GPU backend's flags, and
`--sub-steps`, `--position-iterations` and `--velocity-iterations` the solver's; `--record-baseline <directory>` and
`--check-baseline <directory>` keep a baseline per machine and fail on a median 5 % slower (measured again before failing).
`benchmarks/physics/pareto.py` runs a grid of solver settings and reports the error each buys against its time.
CTest runs a small smoke run by default and the whole benchmark only with `GFX_RUN_BENCHMARKS=1` in the environment.
The [physics comparison](#examples) shows two backends stepping one large scene side by side.

## Examples

`examples/headless` uses the graphics library on its own: no window, no platform library, no swapchain. Conway's Game
of Life runs on a 256 x 160 torus on the GPU, and the CPU checks every generation it reads back:

- each frame, the **compute queue** advances the cells five generations with `life.comp`, compiled at build time by
  `gfx_add_shaders()`: it reads one storage buffer and writes the other, both named by their bindless indices in push
  constants (no descriptor set of the example's own), with barriers between the dispatches; it copies the frame's last
  generation into the frame's snapshot buffer, **releases** the snapshot to the transfer queue and signals a **timeline
  semaphore** with the frame's number;
- the **transfer queue** waits for that value, **acquires** the snapshot and copies it into the frame's `HOST_READBACK`
  buffer, signaling the frame on the `FrameTimeline`; `FrameCommandPools` give each queue a command pool per frame in
  flight, and an `Uploader` stages the first generation. When a frame's buffers come round again, the CPU compares its
  cells with its own simulation (whose rule and wrapping are checked at compile time with a glider);
- one more frame on the **graphics queue** acquires the last generation and draws it into an offscreen image with
  **dynamic rendering** (a full-screen triangle whose fragment shader reads the cells from the bindless table), then
  copies the image into a readback buffer: the CPU checks every pixel.

The same code runs whatever queue families the GPU has: on the RTX 5060 laptop GPU the three queues are on three families
and the ownership transfers are real; on the Intel GPU, whose one queue runs every queue type, the backend records them as
plain barriers and the timeline semaphores alone order the queues.

```bash
build/debug/examples/headless/gfx_headless_example.exe --device 0 --validation --image life.ppm
```

`--device <index>` picks the GPU (the most capable one by default), `--frames <count>` the frames (16 by default),
`--validation` enables the Vulkan validation layers (the exit code is then 1 if they report an error), and
`--image <file.ppm>` writes the picture. The exit code is 1 when a generation or a pixel differs from the CPU's, and
77 when the GPU asked for does not exist. CTest runs it on physical devices 0 and 1 with `--validation`
(`HeadlessExample.Device0`, `.Device1`; a missing device is reported as skipped).

`examples/render_graph` declares seven pipelines as passes of one [render graph](#render-graph), over the same small scene
(a checkered ground, pillars, a tumbling cube, a torus, a ring of balls, a glowing sphere; the animation advances a sixtieth of a
second a frame, so a frame number is always the same picture):

| Pipeline | Passes |
|---|---|
| `pixel_art` | the scene at a quarter of the resolution, tonemapped, quantized to six levels with an ordered dither, outlined, shown as blocks |
| `toon` | cel-shaded scene (three light bands, a highlight step, a rim), ink where depth jumps (on the far side) or normals crease |
| `cinematic` | depth of field (a golden-angle disc sized by the circle of confusion), motion blur along motion vectors, a 5-level bloom chain down and up the mips of one texture, tonemapping |
| `retro` | the scene at half resolution tonemapped into a small screen, then a cathode-ray tube: curvature, chromatic aberration, scanlines, vignette, grain |
| `heat_haze` | dissolving objects with glowing edges, a raster pass drawing the hot air's thickness into a mask against the scene's depth, a distortion pass |
| `particles` | 4096 particles simulated on the **asynchronous compute queue** in a history buffer (last frame's states in, this frame's out), drawn as additive billboards over the scene at dusk, bloom |
| `multi_view` | four views (orbit, top, side, chase) rendered and tonemapped into the quarters of one output |

```bash
build/debug/examples/render_graph/gfx_render_graph_examples.exe --pipeline cinematic --validation
build/debug/examples/render_graph/gfx_render_graph_examples.exe --headless --pipeline all --output screenshots
```

In the window, keys 1 to 7 choose the pipeline and Left and Right step through them; the title shows the pipeline, the frame time
and the passes. `--headless` renders `--frames` frames (48) of each pipeline at `--size` (480x270), writes the last as
`<output>/<pipeline>.png` and compares it with `--reference <directory>`'s: CIEDE2000 of the two pictures blurred like the eye at a
normal distance (99th percentile at most 1.5) and SSIM (at least 0.99). `--plain` turns the graph's reordering, aliasing and
asynchronous queues off and `--split-barriers` turns split barriers on: the pictures do not change (byte for byte on each GPU).
CTest runs every pipeline on physical devices 0 and 1 with the validation layers' synchronization validation against
`examples/render_graph/references` (`RenderGraphExamples.<pipeline>.Device<N>`) and the window cycling through them
(`RenderGraphExamples.Window`). The two GPUs differ by less than a 99th-percentile ΔE of 0.6. Writing these examples found a
driver defect: Intel's Windows driver does not make storage writes visible to sampled reads named by the synchronization2 bits
`VK_ACCESS_2_SHADER_SAMPLED_READ_BIT`/`SHADER_STORAGE_READ_BIT`, so the Vulkan backend names `VK_ACCESS_2_SHADER_READ_BIT`, their
union ([render-design.md §E R3](docs/render-design.md)).

`examples/windowed` is a complete program: a window (title, icon, size limits, resize handling), an
input schema with three contexts declared at compile time, and Vulkan frames presented through
`WindowSwapchain`. A square moves with W A S D, the arrow keys or a gamepad's left stick; Space or
the South button makes it hop; Escape or Start opens a pause menu where Return or South quits and
Escape, Start or East resumes; Backspace restores the initial size; in Debug builds, F3 shows or hides
the frame metrics in a window of the UI library that the mouse can move and close (when the UI library is
built with its atlas tool: the example builds its font atlas with `gfx_add_ui_atlas()`).

```bash
build/debug/examples/windowed/gfx_windowed_example.exe --backend glfw
```

`--backend sdl3|glfw` picks the platform backend, `--device <index>` the GPU, `--validation` enables
the Vulkan validation layers (the exit code is then 1 if they report an error), `--metrics` shows the
frame metrics from the start, and `--frames <count>` closes the window after that many frames. CTest
runs it with `--frames 120 --metrics --validation` on every platform backend
(`ctest --preset debug -L example`).

`examples/ui_editor` is an editor-like UI over a scene of colored squares, drawn by a render thread
([above](#ui-a-render-thread)) while the main thread builds the next frame. A main menu bar (File, Edit,
View, Theme, Help, with shortcuts shown) sits over a dock space whose default layout docks a text panel on
the left, an inspector on the right, the objects' table and the statistics at the bottom, and the scene in
the middle. Tabs can be dragged out, redocked and saved as a layout. In it:

- the **text panel**: a multiline text field whose text is drawn below at any size, rotated, outlined and
  shadowed, all from one SDF atlas (Hebrew and Arabic come from two fallback atlases);
- the **inspector**: the selected object's name, visibility, animation, size, position, velocity and color,
  the scene's speed and background (a color wheel), with "(?)" tooltips;
- the **objects' table**: sortable, resizable, reorderable and hideable columns, rows selected by a click,
  a context menu per row;
- the **statistics**: frame times (a plot and a progress bar), the UI's work (windows, items, draw lists,
  vertices, the frame arena, the text layout cache), allocations, the screen reader;
- **shortcuts** from any window (Control+N adds an object, Control+D duplicates it, Delete removes it,
  Control+S and Control+O save and load the layout, Control+Q quits), keyboard and gamepad
  **navigation**, the four built-in **themes**, and the **accessibility tree** for screen readers
  (through UI Automation on Windows).

```bash
build/debug/examples/ui_editor/gfx_ui_editor_example.exe --backend sdl3 --layout editor_layout.json
```

`--backend`, `--device`, `--frames` and `--validation` work as for the windowed example; `--layout <file>`
loads the layout from the file, and File > Save layout (Control+S) writes it there. `--sweep` moves a synthetic mouse along a path closed
every 120 frames, over items, tooltips and table rows, with the time advancing 1/60 s per frame, so every
run draws the same frames. `--check-allocations` counts `operator new` in the UI's frames (main thread)
and in the render thread's whole frames (acquisition, recording, submission, presentation) after
`--warm-up <frames>`, and prints the frames that allocated, with each thread's count. CTest runs it on every
platform backend with `--frames 600 --warm-up 360 --sweep --check-allocations --validation`: five cycles of
the path, the last two without any allocation on either thread and without any validation error.

`examples/physics` is the physics library's usage example as a headless program, with the camera library:
a crate whose hull is built at compile time falls from 4 m into a trigger zone, its lid's hinge breaks when it
lands, a cloth hangs from two pinned corners, and the world steps asynchronously while a perspective camera
and an orthographic map camera are set up. It then checks what happened and prints each check: the crate
entered the zone and rests upright on the floor, the hinge broke at the landing, the cloth hangs from its
pins, the ray through the screen's center hits the crate's surface (through the abstraction's BVH and GJK,
and through the backend's own queries), the hit point projects back to the screen's center, the camera
object's matrices are the ones computed at compile time, and the frustums see what they should.

```bash
build/debug/examples/physics/gfx_physics_example.exe --backend reference
```

`--backend gpu_xpbd|box3d|reference` picks the physics backend (by default the GPU backend when it is built — through the
factory, on a device of its own —, else Box3D, else the reference backend), `--steps <count>` the steps of 1/60 s (240 by
default), `--threads <count>` the task scheduler's threads;
the exit code is 1 when a check fails. CTest runs it on every backend built with `--steps 240 --threads 4`.

`examples/physics_sandbox` puts every library in one window ([design](docs/physics-sandbox-design.md)): a
physics world (the GPU backend by default, Box3D or the reference backend) stepped at 60 Hz on its own thread while the main thread reads the
window's events, moves an orbit camera, builds the UI and draws the bodies as lit, instanced meshes with Vulkan
(4x multisampling, reversed depth), interpolated between the last two steps. Every shape is tessellated once by
`gfx.physics.debug_draw`; soft bodies are drawn as surfaces whose vertices move (cloth, jelly cubes) or as their
particles (ropes), triggers and distance joints as lines. A panel picks the scene — nine presets: a showcase of every
shape kind, stacks, dominoes, chains (a hanging chain, a rope bridge, a ragdoll-like figure, a wrecking ball), cloth,
soft volumes, friction, bouncing, triggers — and the physics backend (either change builds the scene again: a world
cannot move to another backend); it says what the backend refused and what was made instead (Box3D has no rounded
boxes, no separate static friction, no six-degree-of-freedom joints), and what is in each trigger. Its Simulation
section pauses (P), takes single steps (N), runs in slow motion, and changes gravity, the solver's sub-steps and
iterations, warm starting and sleeping, and on the reference backend its broad phase (BVH, octree, quadtree, BSP,
grid, sweep and prune) and integrator, all while the world runs; its Views section draws the meshes' wireframe,
bounding boxes, contact points and normals, the broad phase's nodes or cells (the GPU backend's two trees), the joints' anchors and axes, and
colors the bodies by sleep or by island; Step phases plots each phase of the step. Left drag drags a body by the
point grabbed (a spring-damper force; the wheel pushes it away or pulls it closer), right drag turns the camera,
middle drag pans, the wheel zooms; Space shoots a ball at the pointer, 1–7 spawn a body there, Delete or X removes the
body under it, F switches between orbiting and flying (W A S D, E and Q), R builds the scene again.

```bash
build/debug/examples/physics_sandbox/gfx_physics_sandbox.exe --backend sdl3 --physics reference
```

`--backend`, `--device`, `--frames` (one physics step per frame) and `--validation` work as for the windowed
example; `--physics gpu_xpbd|box3d|reference` picks the physics backend (the GPU backend by default: it runs on the sandbox's own
device, its steps on a compute queue beside the frames' graphics queue), `--preset <name>` the first scene, `--views <list>`
the views on at the start (`wireframe,boxes,contacts,broad_phase,joints` and `sleep` or `islands`), `--threads` the
physics task scheduler's threads, `--capture <file.ppm>` writes the last frame (or the one `--capture-frame <index>`
names). `--script` drives it by a script instead of the mouse and keyboard — a grab and a drag, a shot, a spawn, a
removal, a flight, through the same code; then a pause, a single step, slow motion, a ball without gravity, the
solver, the broad phase and the integrator (refused on Box3D), every view — and checks what happened; `--tour`
builds every preset on every physics backend in turn, 90 frames each, and checks each scene (everything finite,
nothing under the floor or flying away).
CTest runs the script with the validation layers on SDL3 with Box3D, on GLFW with the reference backend and on the
first platform backend with the GPU backend, and the tour on the first platform backend.

`examples/physics_sandbox` also builds the **physics comparison** (`gfx_physics_comparison`): one large scene built into two
worlds of two backends — Box3D on the left, the GPU backend on the right by default — stepped and drawn side by side with one
camera, each step's wall time measured and plotted, and a panel saying which backend steps how many times faster. Five scenes,
each scaled by a size factor (1: about 2 000 bodies or 6 400 cloth particles; up to 64): a pyramid of boxes, a pile of boxes,
balls and capsules poured into a bin, a brick wall hit by a wrecking ball, rows of swinging chains, a cloth falling onto a
sphere and boxes. The worlds step in lockstep by default — one step each per frame, one after the other, so neither shares the
processor with the other and both show the same simulated time; with `--real-time` each advances by the frame's real time, as
an application would run it, and the slower one falls behind. Right drag turns the camera, middle drag pans, the wheel zooms;
Space shoots a ball into both worlds, R builds the scene again, P pauses, N takes a single step; the panel switches the scene,
its size, the stepping and sleeping.

```bash
python build.py --profile
build/profile/examples/physics_sandbox/gfx_physics_comparison.exe --scene pile --size 4 --no-sleep
```

`--scene pyramid|pile|wrecking|chains|cloth` and `--size <factor>` pick the scene, `--left` and `--right` the backends
(`box3d`, `reference`, `gpu_xpbd`: on the program's own device), `--gpu-solver S/P/V` the GPU world's substeps, position and
velocity iterations (each scene's own by default: 4/3/1 — one velocity pass a substep, as XPBD prescribes —, 8/3/1 for the
wrecking scene, whose 27 m wall of single bricks buckles within seconds on four; the library's defaults, 4/3/8, are the
sequential-impulse solver's and cost the GPU backend most; the panel switches it), `--gpu-optimizations "A | B" | NONE` the GPU
world's `GpuOptimization` flags (one flag's effect is the difference of two runs), `--no-sleep` keeps resting bodies simulated
(a world at rest costs the GPU backend almost nothing: compare scenes in motion), `--trace <file.json>` writes a Chrome trace of every frame
(each world's step, its own scopes, the GPU's passes), `--capture <file.ppm>` writes the last frame as the window showed it
(or the one `--capture-frame <index>` names); `--backend`, `--device`, `--threads`, `--frames` and `--validation` work
as for the sandbox. With `--frames`, it prints each world's mean, median and slowest step and their ratio, and the frames'
times. Measure in the `profile` build (the VS Code configuration "gfx: Physics comparison (Box3D vs GPU XPBD)" builds and runs
it there): a Debug build's timings compare nothing. CTest runs a small pile for 120 frames with the validation layers.

`--contacts off` makes the worlds report no contacts (nothing in the comparison reads them): every backend skips gathering
them — Box3D's step is then mostly Box3D's own, two thirds of it having been the conversion of its contacts for the interface.
`--single <backend>` shows one world alone in the whole window, as an application would run it; the panel then shows the frames
per second and, with `--real-time`, the world's steps per second and the share of real time it keeps (each world steps on its
own thread; frames only draw the last finished steps, so neither waits for the other). The VS Code configuration **"gfx: Large scale at 60 FPS (GPU XPBD;
Box3D for contrast)"** runs a pyramid of 12 529 boxes (size 6; 8 555 at size 4, 16 206 at size 8), every body kept awake
(`--no-sleep`), in real time, contacts reported or not (asked): on the RTX 5060 laptop GPU the GPU world keeps 99–100 % of
real time at sizes 6 and 8 either way while the window draws at the display's rate; Box3D keeps 56 % at size 6 and about 38 %
at size 8 with contacts reported, and needs size 12 (25 585 boxes: 73 %, the GPU 99 %) to fall behind without them
(docs/PERFORMANCE.md §6.3).

```bash
build/profile/examples/physics_sandbox/gfx_physics_comparison.exe --single gpu_xpbd --scene pyramid --size 6 --no-sleep --real-time
```

"gfx: Large scale at 60 FPS (Release, no debugger)" runs the same from the Release build in a terminal, no debugger attached.
`--shoot-every <frames>` shoots a ball through the middle of the window every so many frames (what Space does). Measure with
the window in front on a quiet machine: a locked screen blocks the window's presentations, and a build or a test run beside it
takes the GPU and the processor.

`examples/physics_sandbox` builds the **animation example** too (`gfx_animation_example`): a crowd walking circles over a
floor, stairs along their path and a ridge, each character a graph (idle and walk blended by speed) on the `AnimationSystem`,
its feet placed by the adaptive layers on the physics world's ground, the level of detail colored (every frame blue, every
2nd green, every 4th yellow, skipped grey); each carries a ragdoll following its pose, so balls shot with Space knock walkers
over — passive (limp, at rest, standing up where they lie) or, with M, active (muscles and a stagger) — and the pose blends
back to the animation. `--characters`, `--physics gpu_xpbd|box3d|reference` (the GPU backend by default, on the example's own device, its
steps on the world's thread while frames are drawn), `--script` (shots, then checks: knocked over, back on their feet, finite
poses, ankles over the ground), `--trace <file.json>` (a profiler trace), `--unlocked` (presentation without waiting for the
display), launch configurations "gfx: Animation example" (Debug, validation layers) and "gfx: Animation example (Release, no
debugger)". On the GPU backend (profile build, RTX 5060), 48 characters run at 675 frames a second unpaced and 200 at 264
([docs/PERFORMANCE.md §6.4](docs/PERFORMANCE.md)).

`--scene street` is a street between two walls with a ramp, a platform and stairs across it: 40 walkers push crates and barrels
aside, put a hand on the wall beside them (two-bone IK toward the wall a ray finds), get knocked over by a swinging wrecking ball
(passive ragdolls) or staggered by light hits — a thrown ball, a flying crate — (active ragdolls), each frame one step of 1/240 s
on GPU XPBD by default: real time at 240 frames a second (Release: 236 at the 95th percentile on a 240 Hz display, 557 unpaced);
launch configuration "gfx: Animation street at 240 fps (Release, GPU XPBD)" (it asks where the animation runs).

`--animation gpu` (the default with the GPU backend; `cpu` for the animation system's threads) moves the animation to the GPU:
the graphs' control stays on the CPU, but the poses are evaluated, the feet adapted (probes answered by the GPU world's query
batch), the hands' two-bone chains solved, the ragdolls followed, simulated and blended back (through the world's body feed)
and the active ragdolls' muscles run in the GPU resolver's evaluation pass, and the bones are drawn from the palettes by a
compute pass — no CPU pose exists. The CPU's animation work falls by 65 to 85 %; with 200 walkers frames are 12 % faster
([docs/PERFORMANCE.md §6.5](docs/PERFORMANCE.md)). CTest runs the street's script on both paths.

```bash
build/release/examples/physics_sandbox/gfx_animation_example.exe --characters 200
build/release/examples/physics_sandbox/gfx_animation_example.exe --scene street
```

With the GPU backend it builds the **water example** too (`gfx_water_example`): a valley whose river runs in from the west, round
rocks, under a bridge on piers and through a fence of thin posts, falls over a weir into a lake with an island and leaves by
its outlet, while some fifty crates, planks, logs, barrels, balls and rafts drift with it, float or sink to the ground, and a boat
drags its wake around the lake. The panel (H hides it) shows the water's figures (tiles by level, updates, CFL number, volume and what no boundary explains, GPU time),
switches each of the 26 debug views (V: all the chosen ones on or off; *ripples* colors where the surface rises and falls and frames the
bodies that move through the water), floods the valley (L: the river rises over a dry meadow) and changes the weir, the bed's
roughness, the wind and how bodies and water act on each other; the mouse drags bodies, Space shoots balls into the water.
`--views <list>|all`, `--flood`, `--camera valley|weir|bridge|fence|meadow|lake|boat`, `--relief <n>` (shades the waves n times steeper than
they are), `--ripple-reach <m>` (the lake's ripples fade over m meters; 0: they cross it), `--no-panel`, `--capture <file.ppm>`; `--script` shows every view in turn, sends
the flood and checks the result (CTest: `WaterExample.SDL3`, `WaterExample.GLFW`); launch configurations "gfx: Water example"
(Debug, validation layers) and "gfx: Water example (Release, no debugger)".

```bash
build/release/examples/physics_sandbox/gfx_water_example.exe --camera boat --views ripples
```

The **water playground** (`gfx_water_playground`) puts a character in that water, seen from behind: it walks, wades (slower the
deeper it stands) and swims with its head out (WASD, Shift to run, Space to jump or swim up, C to dive, the right mouse button turns
the camera, the wheel zooms), and throws things of eight densities, from a beach ball to a stone (1-8 to choose, F or a click to
throw along the arc drawn to where it aims), that float as deep as their density says or sink. A row of eight blocks roped to the
pond's bed shows the same from 100 to 1 200 kg/m³; a reservoir's gate opens down a spillway (G), a wave machine's paddle makes waves
run up a beach (B), the river floods (L). The panel shows what the water does to the character and to what it threw (the share
under water, lift against weight, drag, the water that moves with it), the stations, every debug view and the coupling's settings.
`--script` walks, swims, throws one of each kind, opens the gate, runs the waves and checks ten things (CTest:
`WaterPlayground.SDL3`, `WaterPlayground.GLFW`). `--scene stress` is the water's stress test: 300 things afloat, one thrown every
other step, four wave machines, the gate opening and closing, a flood, 300 posts and stones — 900 bodies, 530 of them in the water;
`--profile` (a build with the profiler) prints what each of the water's passes takes on the GPU and its planning on the CPU, `--trace`
writes a Chrome trace, `--budget 2` fails when the water takes more than 2 ms of the GPU a step (on the RTX 5060 it takes 1.3,
2.0 while the frames are drawn beside it: [PERFORMANCE.md §13.1](docs/PERFORMANCE.md)); the summary also breaks a frame down into its
own work, the waits for the display, the step and the GPU, and its drawing's GPU time. Launch configurations "gfx: Water playground (third person)" (Debug),
"gfx: Water playground (Release, no debugger)" and "gfx: Water stress test (profiled)".

```bash
build/profile/examples/physics_sandbox/gfx_water_playground.exe --scene stress --profile --budget 2
```

Around its player the playground draws the water **much finer than it is simulated** (`gfx::water::NearWater`): a window of 16 m that moves
with them, cut by the GPU's tessellator into triangles of about ten pixels, the denser the nearer the player whatever the camera shows, over a surface with a texel every 3 cm — the simulation's
surface smoothed through its cells' corners, ripples of the window's own (a second small simulation, of waves whose speed depends
on their length, stirred by what moves in the water; only to be seen) and the wind's waves —, with what lies under it refracted and
lit by the light those waves gather, what stands beside it mirrored, foam and spray. Around the window the simulation's own cells go on, a quadtree that
follows the player: 25 cm within 12 m (`--finest-radius`), 50 cm to twice as far, and so on. `--near` chooses how: `visual` (that, the default),
`simulated` (the simulation's cells are finer around the player instead, down to 6 cm: `Water::set_viewers()`, `--refined <halvings>`,
`--focus <m>`, `--ripples on` to add the window's own), `shading` (that look on the simulation's own mesh) or `off` (as it was); the panel's
section "The water around you" switches each effect. **Key M shows the triangles** (`--mesh drawn|alone|simulated`): the window's and the simulation's cells, colored by their
size — gray 2 m, violet 1 m, blue 50 cm, cyan 25 cm, green 12 cm, yellow 6 cm, red 3 cm —;
key T holds the cut, to turn the camera and look at it from elsewhere. `--shot wade|swim|splash|shore|river|mesh|overview` plays a short scene
from close by, the same in every way (`mesh`: the cut from close by, then held and seen from above; `overview`: the whole quadtree from high up), and `compare_near_water.py` plays them all in every way and writes what each costs on your machine, with a picture of each and of its triangles
(launch configurations "gfx: Water around the player (Release, no debugger)" and "gfx: Water around the player, compared (pictures and
costs)"; what was found: [PERFORMANCE.md §13.2](docs/PERFORMANCE.md)). CTest: `WaterPlayground.SimulatedNear`, `WaterPlayground.ShadedNear`.

```bash
python examples/physics_sandbox/compare_near_water.py --build
```

`examples/assets` holds the asset manager's examples, each a window with a HUD over content it generates and cooks on its
first run (sources and `.meta` sidecars written into `build/<config>/examples/assets/<example>_content/source`, cooked through
a derived-data cache into a pack beside them, the pack mounted and streamed through an `AssetManager`). The **basics example**
(`gfx_asset_basics_example`) loads a cooked glTF scene's meshes, materials and textures, a texture and a JSON blob by GUID —
typed requests, and a bundle whose progress the HUD shows — uploads them through a `GraphicsGpuSink` on the transfer queue and
draws the meshes straight from the uploaded buffers (vertex pulling); an `AssetHotReloader` watches the sources: edit a PNG or
`settings.json` while it runs and the new version replaces the old one behind the same handles. `--script` edits them itself
and checks each reload; CTest runs it on both GPUs (`AssetBasicsExample.Device0`, `.Device1`); launch configurations "gfx:
Asset basics example" and "gfx: Asset basics example (Release, no debugger)". The **virtual texture example**
(`gfx_virtual_texture_example`) colors a terrain 2 km across with one virtual texture (8192² texels by default,
`--texture-size`) cooked on its first run from a procedural tiled source: a `VirtualTextureProvider` streams the tiles the
terrain's fragment shader asks for (one pixel of each 8 × 8 square writes feedback, read back two frames later) into a pool
it samples through `gfx/assets/virtual_texture.glsl`, falling back to the finest resident ancestor; the HUD shows the
residency, the feedback's hits and misses, the page table's copies, the mip bias, and a GPU budget whose pressure evicts
tiles and raises the bias. `--script` flies over it and checks the streaming (`VirtualTextureExample.Device0`, `.Device1`).
The **virtual geometry example** (`gfx_virtual_geometry_example`) draws a field of 81 rocks and knots of up to a million
triangles each, cooked on its first run into cluster hierarchies (`--detail`): each frame a compute traversal over
`gfx/assets/geometry.glsl` chooses the clusters to draw from each instance's view and the frustum, from resident pages only,
reports the pages it wants, and fills one indirect draw; a `GeometryPageProvider` streams the pages. The HUD shows the
triangles drawn per level, the residency and the feedback, colors clusters, levels or pages, freezes the cut to look at it
from elsewhere, and puts the provider under a GPU budget. `--script` checks the cuts and the streaming
(`VirtualGeometryExample.Device0`, `.Device1`). The **world streaming example** (`gfx_world_streaming_example`) cooks a city
of 24 × 24 cells (`--cells`) into a world whose cells each read their own assets in one run of the pack, and streams it
around a camera flying a loop: a `WorldStreamer` loads and activates the cells ahead (its source's velocity and view
direction), the example's cell activator turns their instances into draws within a time budget per update, and cells behind
are released. The HUD maps the cells by state, shows latencies and activation time, fast travels, and sets a GPU budget whose
pressure shrinks the radii. `--script` flies a lap and checks that no cell is entered before it is active
(`WorldStreamingExample.Device0`, `.Device1`). The **virtual world example** (`gfx_virtual_world_example`) streams a world of
16 × 16 cells (`--cells`) whose every mesh — each cell's terrain patch, rocks, trees, the village's walls — is virtualized
geometry, the ground colored by a virtual texture: no level-of-detail system of its own, the clusters the GPU traversal
chooses are the level of detail, and the pages streamed are what that cut needs (27.5 million triangles at full detail, about
a quarter of a million drawn). A cell's activation adds its geometries to the geometry provider; one GPU budget holds the
streamer and both providers. `--script` checks the cuts close up and from above, a lap, and the budget
(`VirtualWorldExample.Device0`, `.Device1`). The **open world example** (`gfx_open_world_example`) puts everything together:
that virtualized world, with physics on the GPU (GPU XPBD by default, `--physics box3d|reference`) colliding with the cells as a
second streamer loads them around the camera and the village (a static body per cell, a triangle-mesh collider per instance),
and animated characters in the village (`--characters`, 24): their feet placed on the physics ground by the adaptive layers'
inverse kinematics, their hands on the alley's walls, and balls (Space) that make them stagger as active ragdolls or knock
them over as passive ones (M switches) before they get up and walk on; a third hit fells a character for good (R revives
everyone, K knocks everyone over). The panel's **Debug views** color the surfaces by virtual geometry's clusters, levels or
pages or by virtual texturing's levels or fallbacks, and draw the clusters' triangles, both streamers' cells by state, the
colliders, their boxes, the contacts and the ragdolls' joints (`--views all`, `--surfaces <name>` at start). `--script`
checks the feet, the hands, eight shots, a character down for good, every view drawn, every character up again, a trip to
the world's far corner and back (`OpenWorldExample.Device0`, `.Device1`); it runs at the
display's rate in Release, and its Debug launch configuration has the validation layers (see
[docs/PERFORMANCE.md](docs/PERFORMANCE.md) §11 for what they cost with the GPU physics and why).

```bash
build/debug/examples/assets/gfx_asset_basics_example.exe --validation
```

## Requirements (Windows)

| Tool | Version verified | Notes |
|---|---|---|
| [MSYS2](https://www.msys2.org/) UCRT64 GCC | 16.1 | GCC 15 or newer is required for `import std` |
| CMake | 4.4.0-rc2 | 4.3 or newer; see the `import std` warning below |
| Ninja | 1.13.2 | The only generator that can build `import std` |
| Python | 3.14 | Only for `build.py` |

Install the MSYS2 packages from an MSYS2 shell:

```bash
pacman -S --needed mingw-w64-ucrt-x86_64-{gcc,ninja,vulkan-headers,vulkan-loader,vulkan-validation-layers,glslang,spirv-tools,spirv-cross,vulkan-memory-allocator}
```

Optional, much faster validation for the Debug runs (the tests and the examples' launch configurations use it when present:
[docs/PERFORMANCE.md](docs/PERFORMANCE.md) §11):

```bash
pacman -S --needed mingw-w64-clang-x86_64-vulkan-validation-layers
```

Dependencies that are not installed (or not usable, such as DLLs refused by Windows application
control) are downloaded and built with CMake's `FetchContent`. GoogleTest is always built from
source on Windows and linked statically. volk and RenderDoc's in-application API header are always
fetched. [RenderDoc](https://renderdoc.org/) itself is optional: when installed, the test
`VulkanCapture.RenderDoc` captures a test's work through `Device::begin_capture()`.
The UI library's font pipeline is fetched at pinned versions, so that atlases are byte-for-byte
reproducible: FreeType 2.14.3 (with Brotli 1.2.0 for WOFF2), msdfgen 1.13, msdf-atlas-gen 1.4,
HarfBuzz 14.2.1, zstd 1.5.7 and stb_truetype 1.26; SheenBidi 3.0.0 and libunibreak 7.0 are used
from the system when installed. The UI's screen reader adapter links AccessKit's C bindings 0.23.1 on Windows,
fetched as the AccessKit project publishes them (static libraries for each platform: a 67 MB archive). With the tests on, configuring downloads the OFL test fonts (Noto
Sans, Arabic, Hebrew; Source Sans 3 as OpenType CFF, CFF2, WOFF and WOFF2) into `<build>/ui-test-fonts`,
checked against their hashes. The core library's math (`gfx.core.math`) is computed at compile time by its own code
and at run time on SIMD through cglm 0.9.6 and SIMDe 0.8.2 (header-only, always fetched at those versions).
[THIRD_PARTY_LICENSES.md](THIRD_PARTY_LICENSES.md) lists every dependency,
its version, its license and what of it ends up in a program.

| CMake option | Default | Backend |
|---|---|---|
| `GFX_BACKEND_VULKAN` | `ON` | Vulkan (implemented) |
| `GFX_BACKEND_NULL` | `ON` | Null: an instance without physical devices |
| `GFX_BACKEND_DIRECT3D12` | `ON` on Windows | Direct3D 12 (stub) |
| `GFX_BACKEND_METAL` | `ON` on Apple platforms | Metal (stub) |
| `GFX_PLATFORM_BACKEND_SDL3` | `ON` | SDL3 windowing and input (SDL 3.4 found, or 3.4.10 fetched and linked statically) |
| `GFX_PLATFORM_BACKEND_GLFW` | `ON` | GLFW windowing and input (GLFW 3.4 found, or fetched and linked statically) |
| `GFX_BUILD_PLATFORM` | `ON` | The platform library and its bridge to the graphics library |
| `GFX_BUILD_UI` | `ON` | The UI library |
| `GFX_BUILD_UI_ATLAS_TOOLS` | `ON` | The atlas tools (`gfx::ui_atlas_tools`, `gfx_ui_atlas_builder`, `gfx_add_ui_atlas()`) and their font pipeline |
| `GFX_BUILD_PHYSICS` | `ON` | The physics and camera libraries: `gfx::physics_common` (primitives), `gfx::camera`, `gfx::physics_components` (shapes, the narrow phase, spatial structures and the broad phase, the world interface, integrators, the XPBD and sequential-impulse solvers, the framework backends are built on) and `gfx::physics` (the factory and its backends: Box3D, the reference backend, the null one), which depend on the core library only (and Box3D, for its backend) — the build checks it |
| `GFX_PHYSICS_BACKEND_BOX3D` | `ON` | The Box3D physics backend (Box3D fetched, pinned by SHA-256 and linked statically) |
| `GFX_PHYSICS_BACKEND_GPU_XPBD` | `OFF` (`ON` in the presets and `build.py`) | The GPU physics backend (`gfx::physics_gpu_xpbd`, `import gfx.physics.gpu_xpbd;`; needs `GFX_BACKEND_VULKAN`): with it, `gfx::physics` links the graphics library through this backend, for the factory's `PhysicsBackendKind::GPU_XPBD` |
| `GFX_PHYSICS_CUSTOM_BACKEND_TARGET` | (empty) | A target whose module `gfx.physics.backends.custom` becomes the factory's `PhysicsBackendKind::CUSTOM` (it links `gfx::physics_components` and exports `gfx::physics::custom_backend::unavailable_reason()` and `create_physics_world(description)`) |
| `GFX_BUILD_WATER` | `ON` | The water library (`gfx::water`, `import gfx.water;`), on the graphics library and `gfx::physics_components`, with no physics backend, platform or UI — the build checks it. Built whatever this says with `GFX_PHYSICS_BACKEND_GPU_XPBD`, whose worlds hold waters. With it, `gfx::water_physics` (`import gfx.water.physics;`), waters in physics worlds of any backend, and `gfx::water_renderer` (`import gfx.water.renderer;`), its drawing |
| `GFX_BUILD_ANIMATION` | `ON` | The animation runtime (`gfx::animation`, `import gfx.animation;`: skeletons, poses, clips, blending, skinning, the `.gfxanim` format — [docs/animation-design.md](docs/animation-design.md)), which depends on the core library and the profiler only — the build checks it |
| `GFX_BUILD_ANIMATION_GPU` | `ON` | The GPU resolver (`gfx::animation_gpu`, `import gfx.animation.gpu;`), on the graphics library |
| `GFX_BUILD_ANIMATION_PHYSICS` | `ON` | The physics bridge (`gfx::animation_physics`, `import gfx.animation.physics;`): ground probes, ragdolls, active ragdolls |
| `GFX_BUILD_ANIMATION_IMPORT` | `ON` | The animation importers and asset compiler (`gfx::animation_import`, `import gfx.animation.import;`) and the tool `gfx_animation_importer` behind `gfx_add_animation_assets()` (`cmake/GfxAnimationAssets.cmake`): glTF 2.0 through cgltf, FBX and OBJ through ufbx, BVH, Collada and other formats through assimp, all fetched and pinned |
| `GFX_BUILD_ASSETS` | `ON` | The asset manager (`gfx::assets`, `import gfx.assets;` — [docs/asset-manager-design.md](docs/asset-manager-design.md)), which depends on the core library and the profiler only — the build checks it; its bridges to physics, animation and UI are built with those libraries |
| `GFX_BUILD_ASSET_IMPORT` | `ON` | The importers, the cooker and the hot reloader (`gfx::asset_import`, `import gfx.assets.import;`; tools only) and the tool `gfx_asset_cooker` behind `gfx_add_assets()` (`cmake/GfxAssets.cmake`) |
| `GFX_BUILD_ASSETS_GRAPHICS` | `ON` | The graphics bridge (`gfx::assets_graphics`, `import gfx.assets.graphics;`): `GraphicsGpuSink`, uploads on a transfer or graphics queue of a Vulkan device |
| `GFX_BUILD_RENDER_GRAPH` | `ON` | The render graph (`gfx::render_graph`, `import gfx.render_graph;` — [docs/render-design.md](docs/render-design.md)), which depends on the graphics library only — the build checks it |
| `GFX_BUILD_RENDERER` | `ON` | The renderer (`gfx::renderer`, `import gfx.renderer;`), with the render graph and the physics library's camera module — the build checks it imports nothing else |
| `GFX_COMPILE_LAUNCHER` | `ON` | Windows with GCC: every compile runs through `gfx_compile_launcher` (built when the tree is configured), which compiles one output at a time and runs a compile again when GCC could not replace a compiled module file another process held open ("failed to write compiled module: File exists") |
| `GFX_VULKAN_FAST_VALIDATION_LAYER` | `ON` | Tests and Debug launch configurations use MSYS2's clang64 build of the validation layer when it is installed (copied into `<build>/vulkan-validation-layer`; many times faster on multithreaded recording, [PERFORMANCE.md](docs/PERFORMANCE.md) §11), else the ucrt64 one |
| `GFX_PROFILER` | `ON` in Debug, `OFF` otherwise | The profiler records (`gfx::profiler`, `import gfx.profiler;`, the `PROFILE_*` macros of `<gfx/profiler.hpp>`); off, its macros compile to nothing. The `profile` preset (`python build.py --profile`, into `build/profile`) is a Release build with it on, for measurements |
| `GFX_SIMD_INSTRUCTION_SET` | `SSE2` | The instruction set of the SIMD paths: `SSE2`, `AVX2` (with FMA) or `NATIVE` (`-march=native`) |
| `GFX_BUILD_EXAMPLES` | `ON` | The examples (the windowed one and the UI editor need the platform library and Vulkan, the UI editor the UI library and its atlas tools too; the physics one needs the physics library) |
| `GFX_BUILD_BENCHMARKS` | `ON` | The benchmarks (`benchmarks/`; `gfx_physics_benchmark` needs the physics library): a short smoke run in the default CTest runs, the benchmark itself (CTest label `benchmark`) only with `GFX_RUN_BENCHMARKS=1` in the environment — measure in the `profile` build |
| `GFX_BUILD_TESTS` | `ON` | The tests, registered with CTest |
| `GFX_TEST_TIMEOUT` | `300` | Seconds a test may run before CTest stops it and reports it as failed |
| `GFX_TEST_GPU_SLOTS` | `8` | How many tests using a GPU CTest runs at once |

## Project layout

```
gfx/
├── CMakeLists.txt        entry point; only orchestrates the modules in cmake/
├── CMakePresets.json     configure/build/test/workflow presets (CMake reads them only from the root)
├── build.py              configure, build and test driver
├── cmake/
│   ├── GfxImportStandardLibrary.cmake   experimental `import std` gate (included before project())
│   ├── GfxToolchainRequirements.cmake   Ninja / GCC / `import std` checks and language level
│   ├── GfxProjectOptions.cmake          warnings, platform libraries and toolchain workarounds
│   ├── GfxRuntimeDeployment.cmake       copies required DLLs next to Windows executables
│   ├── GfxDependencies.cmake            system package or FetchContent for each dependency
│   ├── GfxShaders.cmake                 gfx_add_shaders(): GLSL/HLSL to SPIR-V at build time
│   ├── GfxTesting.cmake                 GoogleTest, compilation-failure and naming test helpers
│   ├── GfxDecoupling.cmake              gfx_require_decoupled(): a target's link closure avoids forbidden targets
│   └── scripts/                         CMake scripts run by builds and tests (SPIR-V embedding, ...)
├── THIRD_PARTY_LICENSES.md  every dependency: version, license, what a program contains of it
├── docs/                 architecture.md (the code as built, with diagrams), platform-design.md
│                         (windowing and input: decisions and plan), ui-design.md (the UI: decisions,
│                         phases, what each phase built), ui-atlas-format.md (the .uiatlas format),
│                         physics-design.md (physics and camera: decisions, phases, what each built),
│                         gpu-xpbd-design.md (the GPU physics backend: decisions, phases, what each built),
│                         physics-sandbox-design.md (the physics sandbox), profiler-performance-design.md (the
│                         profiler and the performance work: decisions, phases), PERFORMANCE.md (the measurements),
│                         asset-manager-design.md (the asset manager: decisions, phases, what each built),
│                         asset-formats.md (packs and cooked formats), asset-migration.md (loading through it)
├── benchmarks/physics/   gfx_physics_benchmark: seven scenes on Box3D and the GPU backend, quality checks, reports,
│                         a baseline per machine; pareto.py (solver settings against their error)
├── tools/                tetrahedralize.py: any surface mesh to a tetrahedral mesh for XPBD soft bodies;
│                         coverage_summary.py: line coverage per source file from the coverage preset's build;
│                         compress_png.py: the render graph examples' references recompressed (standard library only)
├── benchmarks/animation/ gfx_animation_benchmark: raw sampling, the system, the adaptive layers; budgets, baseline, gate
├── examples/headless/    the graphics library without a window: compute, transfer and graphics queues, checked readbacks
├── examples/render_graph/  seven pipelines as passes of one render graph, windowed or headless with screenshot tests
├── examples/windowed/    a window, compile-time input contexts and Vulkan presentation
├── examples/ui_editor/   an editor-like UI (docking, menus, a table, a text panel) drawn by a render thread
├── examples/physics/     a headless physics scene on Box3D, the reference backend or the GPU backend, with two cameras, checked
├── examples/physics_sandbox/  every library in one window: a physics world (Box3D, the reference or the GPU backend)
│                              drawn with Vulkan, nine scenes, interaction, live controls, debug views, a panel; and the
│                              physics comparison: one large scene in two backends' worlds, side by side, timed; the
│                              animation example; the water example (a river, a lake and what floats in them) and
│                              the water playground (a third-person character in it; the water's stress test; the water around
│                              it drawn finer than it is simulated)
├── examples/assets/      the asset manager's examples: content generated and cooked into packs on their first run;
│                         common/ (window, device, frame loop, HUD, content helpers, mesh renderer), basics/,
│                         virtual_texture/, virtual_geometry/, world_streaming/, virtual_world/, open_world/ (common/
│                         also holds the terrain, the cluster renderer and the virtualized world they share)
├── source/
│   ├── core/             gfx.core — what the libraries share (`import gfx.core;`, re-exported by both)
│   │   ├── enums.cppm               enumeration machinery (traits, verification, bitmask operators,
│   │   │                            to_string/from_string, std::format) and the shared enumerations
│   │   ├── errors.cppm/.cpp         exception hierarchy (gfx::Error, BackendCapabilityError, ...) and
│   │   │                            BackendIdentity (which library's backend raised an error)
│   │   ├── handles.cppm             Handle<Tag> (issued by backends) and Identifier<Tag> (hashed names)
│   │   ├── types.cppm               Version, Extent, Offset, Rectangle, Vector2
│   │   ├── math.cppm, math_kernels.cpp   gfx.core.math (`import gfx.core.math;`): vectors, quaternions,
│   │   │                            matrices, transforms; constexpr, SIMD at run time (cglm, SIMDe)
│   │   ├── native_window.cppm       NativeWindowHandle: OS window handles, from the platform library
│   │   │                            to the graphics library
│   │   ├── slot_table.cppm, handle_table.cppm   thread-safe handle-to-object tables for backends
│   │   ├── shared_mutex.cppm, shared_mutex_native.cpp   gfx.core.shared_mutex: SharedMutex, a reader-writer
│   │   │                            lock fast on every platform (Windows: slim reader/writer locks)
│   │   └── include/gfx/             headers only where a module cannot serve (toolchain workarounds)
│   ├── graphics/         the graphics library (`import gfx;`)
│   │   ├── gfx.cppm      `import gfx;` umbrella (gfx.core included)
│   │   ├── enums.cppm    every graphics enumeration and constant (the only graphics file that defines them)
│   │   ├── errors.cppm   graphics errors (DeviceLostError, ShaderCompilationError, ShaderLayoutMismatchError)
│   │   ├── handles.cppm  graphics handle tags (BufferHandle, ...) and their concepts
│   │   ├── interface/    module gfx.interface: one partition per object or concept
│   │   │   ├── interface.cppm             primary interface unit (re-exports every partition)
│   │   │   ├── bindless.cppm              bindless indices, table capacities, the universal pipeline layout
│   │   │   ├── shader_layout.cppm         ShaderLayout, the interface reflected from a shader's SPIR-V
│   │   │   ├── shader_validation.cppm     pipeline checks (stages, layouts, attributes, attachments,
│   │   │   │                              specialization constants, ray tracing groups)
│   │   │   ├── recorder.cppm              Recorder<QueueType>, rendering scopes, parallel rendering parts
│   │   │   ├── acceleration_structure.cppm, ray_tracing_pipeline.cppm   ray tracing
│   │   │   ├── frame_timeline.cppm, frame_command_pools.cppm, transient_buffer_allocator.cppm,
│   │   │   │   uploader.cppm, gpu_profiler.cppm   per-frame resources built on the interfaces
│   │   │   └── device.cppm, buffer.cppm, ...  the abstract objects backends implement
│   │   ├── backend_factory.cppm/.cpp  create_instance(BackendKind): the only public entry to backends
│   │   ├── shaders/      module gfx.shader_tools: SPIR-V reflection (SPIRV-Cross), Debug compiler (glslang)
│   │   └── backends/     private modules, reached only through the factory
│   │       ├── vulkan/   module gfx.backends.vulkan (partitions + one implementation unit per area)
│   │       └── null/, d3d12/, metal/
│   ├── platform/         the platform library: windowing and input (`import gfx.platform;`)
│   │   ├── enums.cppm    every platform enumeration and constant (keys as USB HID usages, key codes,
│   │   │                 buttons, axes, modifiers, cursors, window modes and flags, event types)
│   │   ├── handles.cppm  window, monitor, cursor and device handles; action and binding-context
│   │   │                 identifiers ("jump"_action); player slots
│   │   ├── interface/    module gfx.platform.interface: events and their queue, images, monitors,
│   │   │                 Cursor, Window, InputDevices, Platform (event pump, watchers, threads)
│   │   ├── input/        module gfx.platform.input: action mapping — compile-time schemas, bindings,
│   │   │                 contexts, players, InputSystem and InputFrame, EventChannel, saved bindings
│   │   ├── backends/     private modules, reached only through the factory
│   │   │   ├── sdl3/     module gfx.platform.backends.sdl3 (windows, events, cursors, monitors,
│   │   │   │             clipboard, gamepads, joysticks, touch)
│   │   │   └── glfw/     module gfx.platform.backends.glfw (the same contract; throws for what GLFW lacks)
│   │   └── backend_factory.cppm/.cpp  create_platform(PlatformBackendKind)
│   ├── platform_graphics/  gfx.platform.graphics: platform windows to graphics swapchains
│   │                       (swapchain_description_for(), WindowSwapchain)
│   ├── render_graph/     gfx.render_graph (graphics only): declarations, the compiler (compiler.cpp), execution
│   │                     (execution.cpp), Mermaid and Graphviz dumps
│   ├── renderer/         gfx.renderer (graphics, render graph, camera): the scene (scene.cpp), views and their passes
│   │                     (views.cpp), the GPU records, the culling's CPU reference, shaders/ (include gfx/renderer/scene.glsl)
│   ├── profiler/         gfx.profiler (core only): recording rings, sessions, traces, exporters (Chrome JSON, binary),
│   │                     reports, GPU sources; include/gfx/profiler.hpp (the PROFILE_* macros)
│   ├── profiler_graphics/  gfx.profiler.graphics: GpuTimer (timestamps through the graphics library's query pools)
│   ├── ui/               the UI library (`import gfx.ui;`): enums.cppm, handles.cppm, errors.cppm
│   │   ├── context/      gfx.ui.context: UiContext, UiFrame (windows, layout, widgets, tables, docking,
│   │   │                 navigation, shortcuts), UiListClipper, the frame report, the accessibility tree;
│   │   │                 internal partition :state, one implementation unit per area
│   │   ├── style/        gfx.ui.style: Style, Theme, builtin_theme()
│   │   ├── input/        gfx.ui.input: UiFrameInput, UiPlatformServices, UiNullPlatformServices
│   │   ├── platform/     gfx.ui.platform (target gfx::ui_platform): UiPlatformInput, UiWindowServices, the
│   │   │                 navigation context of the input system, UiAccessibilityAdapter (AccessKit)
│   │   ├── text/         gfx.ui.text (in gfx.ui): FontAtlas, FontLibrary, TextLayoutEngine (bidi,
│   │   │                 fallback, shaping, line breaking, cache), gfx.ui.unicode (UTF-8)
│   │   ├── draw/         gfx.ui.draw: DrawList, Color, Transform2D, TextStyle, UiDrawData;
│   │   │                 gfx.ui.debug_overlay: DebugOverlay (frame metrics as SDF text)
│   │   ├── render/       gfx.ui.renderer: UiRenderer; shaders/ui.vert, ui.frag (embedded by gfx_add_shaders())
│   │   ├── font/         atlas/atlas_format.cppm: the .uiatlas format and AtlasView (in gfx.ui);
│   │   │                 the atlas tools (gfx.ui.atlas_tools): source/ (fonts, characters), decoders/
│   │   │                 (FreeType, stb_truetype), sdf/ (msdfgen, built-in), atlas/ (packers, writer,
│   │   │                 builder), shaping/ (hb-subset, pair tables)
│   │   └── tools/atlas_builder/  gfx_ui_atlas_builder, the atlas tool gfx_add_ui_atlas() runs
│   ├── physics/          the physics and camera libraries (core only): enums.cppm (physics and camera),
│                         handles.cppm, errors.cppm; primitives/ (gfx.physics.primitives: planes, boxes,
│                         spheres, oriented boxes, rays, segments, hulls, frustums, intersection tests,
│                         SIMD frustum culling); camera/ (gfx.camera); shapes/ (gfx.physics.shapes: convex shapes,
│                         quickhull, mass properties, meshes, height fields, compounds); narrow_phase/ (GJK, EPA,
│                         separating axes, contact manifolds, the manifold cache); spatial/ (gfx.physics.spatial:
│                         BVH, loose octree and quadtree, BSP, uniform grid, sweep and prune, the broad phase);
│                         tasks/ (gfx.physics.tasks: task schedulers); interface/ (gfx.physics.interface: worlds,
│                         bodies, colliders, joints, triggers, soft bodies, queries, events, pipeline); dynamics/
│                         (gfx.physics.dynamics: integrators, cloth/rope/volume presets, the XPBD soft-body
│                         solver, the sequential-impulse solver and joint rows); world/ (gfx.physics.world: SteppedWorld, deferred edits, snapshots, stepping,
│                         queries, the soft bodies' step);
│                         backends/box3d/ (the Box3D backend), backends/reference/ (the reference backend:
│                         the abstraction's components, user constraints), backends/null/, backends/gpu_xpbd/
│                         (gfx.physics.gpu_xpbd, target gfx_physics_gpu_xpbd: the GPU backend — probing, GPU
│                         primitives, Karras BVH, narrow phase, XPBD solver, soft bodies, events, queries — and its
│                         compute shaders); gpu_common/ (gfx.physics.gpu_common: what it shares with the water
│                         library: GPU arrays, passes, pipelines, the shape table); debug_draw/
│                         (gfx.physics.debug_draw: shapes as meshes, debug lines); physics.cppm (gfx.physics),
│                         physics_factory (create_physics_world())
│   └── water/            gfx.water: interface/ (Water), solver/ (WaterSolver: tiles, bodies, views, its passes),
│                         simulation/ (WaterSimulation and the bodies in it), bathymetry.cpp; shaders/ (its passes;
│                         include/: gfx/water/water.glsl, for an application's); physics/ (gfx.water.physics:
│                         WorldWaters); renderer/ (gfx.water.renderer: its drawing)
└── tests/
    ├── toolchain/        toolchain conformance; defects/ proves each workaround is still needed
    ├── core/             gfx.core (imports gfx.core only), its math, the shared mutex and the slot table
    ├── profiler/         the profiler: recording, sessions, traces read back, reports, determinism, overhead, the
    │                     macros compiled out (object files compared), the GPU timer on every GPU
    ├── physics/          the physics library (primitives at compile time and against references, SIMD batches
    │                     against the scalar code, shapes and queries against exact answers, spatial structures
    │                     against brute force, integrators against analytic orbits, soft bodies with known
    │                     outcomes, worlds on a recording backend, Box3D, the reference backend, the GPU backend's
│                     primitives, trees, narrow phase, worlds and water on every GPU, the conformance suite on every
│                     backend) and the decoupling checks
    ├── graphics/<area>/  GoogleTest unit tests of the graphics library, one subfolder per area;
    │                     graphics/vulkan: the Vulkan backend on the machine's real GPUs
    ├── platform/         the platform library, through a test-only fake platform; platform/backends:
    │                     every backend with real windows (one parameterized suite), then sdl3/
    │                     (SDL-injected events, virtual gamepads) and glfw/ (Win32 messages)
    ├── platform_graphics/  presentation to visible windows: every platform backend x every GPU,
    │                     with the validation layers (cleared frames read back, the UI renderer's
    │                     shapes in the window, resize, minimize)
    ├── ui/               the UI library, the atlas tools (every format, decoder, generator, packer),
    │                     embedded atlases, text layout (and its allocation count), draw lists, the
    │                     renderer on every GPU (shapes and text read back, text compared with the field
    │                     evaluated on the CPU), the immediate-mode UI under synthetic input (and drawn on
    │                     every GPU), the platform adapter (and a UI in visible windows), and the font
    │                     pipeline's libraries (fetched OFL fonts)
    ├── render_graph/     the render graph's compiler on a fake device (random graphs against a reference scheduler and a
    │                     hazard checker), its execution on every GPU, its steady frames' allocations
    ├── renderer/         the renderer: the scene and the culling's reference on the CPU; on every GPU culling against frames
    │                     drawing everything and against the CPU, the visibility buffer against ray casts, large worlds, the
    │                     debug views against references/, steady frames' allocations
    └── compilation/      code that must not compile, and the platform-macro naming check
```

## Building and testing

```bash
python build.py --test
```

or, with CMake presets:

```bash
cmake --workflow --preset debug
```

Measurements (the profiler's overhead test, later the benchmarks) need an optimized build that records: the
`profile` build is Release with `GFX_PROFILER` on, in `build/profile`:

```bash
python build.py --profile --test
```

Tests run in parallel through CTest (`ctest --preset debug`). Each GoogleTest case is registered as
its own CTest test. Compilation tests (label `compilation`) build snippets that must be rejected and
run one at a time; run only them with `ctest --preset debug -L compilation`.

Every test has a time limit (`GFX_TEST_TIMEOUT`, 300 s by default): a test that hangs fails instead of
holding the run. Tests that use a GPU take a slot of the CTest resource `gpus` while they run, so at
most `GFX_TEST_GPU_SLOTS` of them run at once (8 by default) while CPU tests fill the other jobs: with
every GPU test at once, the GPUs were shared so finely that tests waited minutes for their work. The
setup test `GfxTestResources.Gpus` writes the resource file CTest reads; it runs first, and with any
GPU test selected by `-R`. A new test executable names its GPU tests with `gfx_add_test(... GPU_TESTS
<regex>)`, other tests with `gfx_use_gpu_in_tests(<test>...)`.

The Vulkan tests (`gfx_vulkan_tests`) run on a real GPU with the validation layers; any validation
error fails the test, and tests whose feature the GPU lacks are skipped. Environment variables:

| Variable | Effect |
|---|---|
| `GFX_TEST_PHYSICAL_DEVICE=<index>` | Run on that physical device instead of the best one |
| `GFX_TEST_VALIDATION=0` | Run without the validation layers |

## Debugging a test in VS Code

`.vscode/` provides build/test tasks and two debug configurations (gdb, Debug build). A debugged test
stops at its first failed assertion; select the test's frame in the call stack.

- **Testing panel** (CMake Tools extension, "debug" preset selected): every test case is listed;
  "Debug Test" on any of them starts **gfx: Debug Test**.
- **Run and Debug view**: **gfx: Debug Test** asks which CTest test to debug; **gfx: Debug Test
  Executable** (C/C++ extension only) asks for a test executable and a GoogleTest filter such as
  `HandlesTest.DefaultHandleIsNull`.
- **Tasks**: *gfx: Run One Test (Debug)* runs the tests matching a name pattern without the debugger
  (including the `CompilationFailure.*` tests, which cannot be debugged).

The examples have configurations of their own (Debug under gdb with the validation layers, and Release without a debugger).
Every gdb configuration skips the symbols of NVIDIA's shader compiler (`"symbolLoadInfo"`, exception `nvgpucomp64.dll`): it
registers the code it compiles through GDB's JIT interface, where gdb stops the program each time, so shaders compiled for
minutes under the debugger and a closed window could leave the program waiting in `vkDestroyDevice` — the session did not end.
The Release configurations end their terminal's command with `; exit $LASTEXITCODE` so that their session ends with the
program. The Debug configurations point `VK_ADD_LAYER_PATH` at `build/debug/vulkan-validation-layer`, which the configure
step fills with MSYS2's clang64 build of the validation layer when it is installed (15 times faster than the ucrt64 build with
the GPU physics: [docs/PERFORMANCE.md](docs/PERFORMANCE.md) §11), else with a manifest naming the ucrt64 layer.

## Threading

| Object | Thread safety |
|---|---|
| Handles, bindless indices, descriptions | Plain values: any thread |
| `Device` creation functions, `PipelineCache` | Thread-safe |
| `Queue::submit`, `Queue::present` | Thread-safe (serialized per queue); different queues run in parallel |
| `CommandPool`, `CommandBuffer`, recorders, `FrameCommandPools` | One thread at a time: one pool per thread, per queue type and per frame in flight |
| `DescriptorSet::update` | One thread at a time per set (bindless needs none) |
| `TransientBufferAllocator::allocate`, `GpuProfiler::scope` | Thread-safe, lock-free; `begin_frame` must not run concurrently |
| `Device::poll_shader_changes` | Once per frame, while no thread records |
| `UiContext`, `UiFrame`, `UiRenderer` | One thread at a time (the context: the thread that builds frames) |
| `UiContext::acquire_draw_data`, `UiDrawDataLease` | Any thread: the leased lists are not reused until the lease is released |
| `PhysicsWorld` creations, changes, destruction of its objects | Any thread: recorded under a mutex, applied in order at the next step |
| `PhysicsWorld` queries and getters | Any number of threads; during a step, queries return `STEP_IN_PROGRESS` without blocking |
| `PhysicsWorld::step`, `begin_step`, `wait_step` | One thread at a time; two worlds step on two threads at once |
| GPU backend worlds (`gfx.physics.gpu_xpbd`) | As other worlds; a step records and waits on the stepping thread, queries take the world's query lock and wait for their own submission; worlds on the application's device submit to its queue beside the application's work (the graphics library serializes submissions per queue) |
| `Water` (`gfx.water`) | Its edits from any thread, applied at the next step; its getters between steps or during one (the last completed step's values) |
| `WaterSimulation` | One thread at a time |
| `WorldWaters` (`gfx.water.physics`) | Between the world's steps. In a world without waters of its own, the thread that steps it records them, submits to the device's first compute queue and waits; a `Fluid` of an application is called there too |
| `Camera`, `CameraController` | One thread at a time |

## Using gfx together with `<windows.h>`

With GCC 16 on MinGW, a translation unit cannot include `<windows.h>` and import modules unless the
header comes first and through the workaround header:

```cpp
#include <gfx/windows_headers.hpp>   // instead of <windows.h>, before any import
import std;
import gfx;
```

## Warnings

- **`import std;` is experimental in CMake.** It is enabled through `CMAKE_EXPERIMENTAL_CXX_IMPORT_STD`,
  whose UUID changes with every CMake release. After upgrading CMake, configuration stops with an
  explanation; update the UUID table in `cmake/GfxImportStandardLibrary.cmake` or pass
  `-DGFX_IMPORT_STD_GATE=<uuid>`.
- **GCC 16 on MinGW emits some standard library symbols as duplicate definitions with `import std`**
  (static locals of templates, e.g. inside `std::format`). Every executable that uses gfx therefore
  links with `-Wl,--allow-multiple-definition`, propagated by the `gfx::toolchain_workarounds`
  target. The test `CompilationFailure.ImportStdDuplicatesStaticLocals` starts failing once a GCC
  release fixes this; the workaround can then be removed.
- **Windows Smart App Control**, when enforced, judges every freshly compiled executable and unsigned
  DLL by cloud reputation, and may block any of them unpredictably (test executables included). A
  blocked test fails with `execute_process Abnormal exit` or exit code `0xC0E90002`; the
  `Microsoft-Windows-CodeIntegrity/Operational` event log names the blocked file.

## License

[MIT](LICENSE). The dependencies, and the fonts the tests and examples build atlases from, have their own
licenses: see [THIRD_PARTY_LICENSES.md](THIRD_PARTY_LICENSES.md).
