# gfx — architecture overview (the code as built)

This document describes the code as it is built, on 2026-12-27: the libraries, their modules, the
objects and how they relate, the paths a frame, an event and a physics step take, the threads, the GPU physics
backend and its water, the physics sandbox that puts every library in one window, the profiler and the physics benchmark, the animation
system (on the CPU and on the GPU), the asset manager, and how everything is built and tested. The decisions behind the platform, UI, physics and camera libraries, the GPU backend,
the sandbox and the profiler, with the alternatives considered, are in [platform-design.md](platform-design.md),
[ui-design.md](ui-design.md), [physics-design.md](physics-design.md), [gpu-xpbd-design.md](gpu-xpbd-design.md),
[physics-sandbox-design.md](physics-sandbox-design.md), [profiler-performance-design.md](profiler-performance-design.md),
[animation-design.md](animation-design.md), [asset-manager-design.md](asset-manager-design.md) and [water-design.md](water-design.md) (the last eight also record what each phase built); the measurements are in [PERFORMANCE.md](PERFORMANCE.md); the atlas
file format is in [ui-atlas-format.md](ui-atlas-format.md); how to use the libraries is in the [README](../README.md).

Diagrams are [Mermaid](https://mermaid.js.org/) (GitHub renders them). Arrows read "uses" or "depends
on" unless a diagram says otherwise.

## 1. Libraries, modules and dependencies

Twenty-nine libraries (and build-time tools), each a CMake target whose public API is a set of C++ modules.
Backends are modules of a **private** file set: only the factory of their library imports them, so no
consumer can name a backend type or include a native header through gfx.

```mermaid
flowchart TB
    subgraph app["applications"]
        headless["gfx_headless_example<br/>examples/headless (§3.5)"]
        example["gfx_windowed_example<br/>examples/windowed"]
        editor["gfx_ui_editor_example<br/>examples/ui_editor"]
        physics_example["gfx_physics_example<br/>examples/physics"]
        sandbox["gfx_physics_sandbox, gfx_physics_comparison,<br/>gfx_water_example<br/>examples/physics_sandbox (§9, §10.3, §8.7)"]
        benchmark["gfx_physics_benchmark<br/>benchmarks/physics (§10.3)"]
        asset_examples["asset examples, gfx_world_simulation<br/>examples/assets, benchmarks/assets (§12)"]
        tests["tests/*"]
    end
    subgraph profiler_libs["gfx::profiler, gfx::profiler_graphics (§10)"]
        profiler["gfx.profiler<br/>scopes, counters, sessions, traces, reports"]
        profiler_gpu["gfx.profiler.graphics<br/>GpuTimer"]
    end
    subgraph ui_platform_lib["gfx::ui_platform"]
        ui_platform["gfx.ui.platform<br/>UiPlatformInput, UiWindowServices,<br/>navigation context, UiAccessibilityAdapter"]
    end
    subgraph ui_lib["gfx::ui"]
        ui["gfx.ui<br/>atlas format, text, draw, renderer,<br/>style, input, context"]
    end
    subgraph tools_lib["gfx::ui_atlas_tools, gfx_ui_atlas_builder (build time)"]
        atlas_tools["gfx.ui.atlas_tools<br/>decoders, SDF generators, packers, writer"]
    end
    subgraph bridge_lib["gfx::platform_graphics"]
        bridge["gfx.platform.graphics<br/>swapchain_description_for, WindowSwapchain"]
    end
    subgraph graphics_lib["gfx::graphics (target gfx)"]
        gfx_module["gfx<br/>enums, errors, handles, interface,<br/>backend_factory, shader_tools"]
        vulkan["gfx.backends.vulkan<br/>(private)"]
        graphics_stubs["gfx.backends.null / direct3d12 / metal<br/>(private stubs)"]
    end
    subgraph platform_lib["gfx::platform"]
        platform_module["gfx.platform<br/>enums, handles, interface, input,<br/>backend_factory"]
        sdl3["gfx.platform.backends.sdl3<br/>(private)"]
        glfw["gfx.platform.backends.glfw<br/>(private)"]
    end
    subgraph physics_libs["gfx::physics, gfx::physics_components,<br/>gfx::camera, gfx::physics_common (§7)"]
        physics_modules["gfx.physics, gfx.camera<br/>worlds, shapes, collision, solvers,<br/>soft bodies, cameras"]
        physics_backends["gfx.physics.backends.box3d / reference / null<br/>(private)"]
    end
    subgraph gpu_physics_lib["gfx::physics_gpu_xpbd, gfx::physics_gpu_common (§8)"]
        gpu_physics["gfx.physics.gpu_xpbd<br/>XPBD in compute shaders"]
        gpu_common["gfx.physics.gpu_common<br/>GPU arrays, passes, pipelines,<br/>the shape table"]
    end
    subgraph water_lib["gfx::water (§8.7)"]
        water["gfx.water<br/>shallow water in compute shaders,<br/>WaterSimulation"]
    end
    subgraph water_physics_lib["gfx::water_physics (§8.7)"]
        water_physics["gfx.water.physics<br/>WorldWaters: any backend's worlds"]
    end
    subgraph water_drawing_lib["gfx::water_renderer (§8.7)"]
        water_drawing["gfx.water.renderer<br/>WaterRenderer, NearWater"]
    end
    subgraph animation_libs["gfx::animation and its bridges (§11)"]
        animation["gfx.animation<br/>runtime, graphs, system, IK, adaptive"]
        animation_bridges["gfx.animation.gpu, .physics, .import"]
    end
    subgraph assets_libs["gfx::assets and its bridges (§12)"]
        assets["gfx.assets<br/>manager, packs, types, virtual textures,<br/>virtualized geometry, world streaming"]
        assets_bridges["gfx.assets.graphics, .physics,<br/>.animation, .ui"]
        asset_import["gfx.assets.import (tools)<br/>importers, cooker, hot reload"]
    end
    subgraph core_lib["gfx::core"]
        core["gfx.core<br/>enums machinery, errors, handles,<br/>identifiers, types, native_window"]
        tables["gfx.core.slot_table, gfx.core.handle_table<br/>(backend utilities), gfx.core.shared_mutex"]
    end
    headless --> gfx_module
    example --> bridge
    example --> ui_platform
    editor --> bridge
    editor --> ui_platform
    tests --> bridge
    tests --> ui_platform
    tests --> physics_modules
    physics_example --> physics_modules
    sandbox --> bridge
    sandbox --> ui_platform
    sandbox --> physics_modules
    physics_modules --> core
    physics_modules -.->|factory imports| physics_backends
    physics_backends --> third_box3d["Box3D (static)"]
    physics_modules -.->|factory imports| gpu_physics
    sandbox --> gpu_physics
    benchmark --> physics_modules
    benchmark --> gpu_physics
    gpu_physics --> gpu_common
    gpu_physics --> water
    water --> gpu_common
    water_drawing --> water
    water_physics --> water
    water_physics --> physics_modules
    tests --> water_physics
    sandbox --> water_drawing
    gpu_common --> gfx_module
    gpu_common --> physics_modules
    physics_modules --> profiler
    gpu_common --> profiler_gpu
    profiler_gpu --> profiler
    profiler_gpu --> gfx_module
    profiler --> core
    animation --> profiler
    animation_bridges --> animation
    animation_bridges --> gfx_module
    animation_bridges --> physics_modules
    animation_bridges --> third_import["cgltf, ufbx, assimp"]
    asset_examples --> assets_bridges
    asset_examples --> asset_import
    assets --> profiler
    assets_bridges --> assets
    assets_bridges --> gfx_module
    assets_bridges --> physics_modules
    assets_bridges --> animation
    assets_bridges --> ui
    asset_import --> assets
    assets --> third_assets["zstd, LZ4, xxHash, libktx subset,<br/>meshoptimizer, opusfile, stb_vorbis"]
    asset_import --> third_asset_tools["stb_image, DirectXTex, OpenEXR, glslang,<br/>cgltf, Draco, DGF, dr_libs, Opus"]
    core --> third_math["cglm, SIMDe<br/>(gfx.core.math at run time)"]
    ui_platform --> ui
    ui_platform --> platform_module
    ui --> gfx_module
    atlas_tools --> ui
    ui --> third_ui["HarfBuzz, SheenBidi, libunibreak, zstd,<br/>nlohmann/json (saved layouts)"]
    ui_platform --> third_accesskit["AccessKit (Windows)"]
    atlas_tools --> third_tools["FreeType, Brotli, msdfgen, msdf-atlas-gen,<br/>HarfBuzz subset, stb_truetype, zstd"]
    bridge --> gfx_module
    bridge --> platform_module
    gfx_module --> core
    platform_module --> core
    gfx_module -.->|factory imports| vulkan
    gfx_module -.->|factory imports| graphics_stubs
    platform_module -.->|factory imports| sdl3
    platform_module -.->|factory imports| glfw
    vulkan --> tables
    sdl3 --> tables
    glfw --> tables
    vulkan --> third_graphics["volk, Vulkan Memory Allocator,<br/>SPIRV-Cross, glslang (Debug), RenderDoc API"]
    sdl3 --> third_sdl["SDL 3.4 (static)"]
    glfw --> third_glfw["GLFW 3.4 (static)"]
    platform_module --> third_platform["stb_image (icons, cursors),<br/>nlohmann/json (saved bindings)"]
```

| Library | Source | Modules (public) | Namespace |
|---|---|---|---|
| core | `source/core/` | `gfx.core` = `gfx.core.enums`, `.errors`, `.handles`, `.types`, `.native_window`; plus `gfx.core.slot_table`, `gfx.core.handle_table` for backends, `gfx.core.math`, `gfx.core.shared_mutex` | `gfx` |
| graphics | `source/graphics/` | `gfx` = `gfx.enums`, `gfx.errors`, `gfx.handles`, `gfx.interface` (one partition per object or concept), `gfx.backend_factory`, `gfx.shader_tools` | `gfx` |
| platform | `source/platform/` | `gfx.platform` = `gfx.platform.enums`, `.handles`, `.interface` (partitions), `.input` (partitions), `.backend_factory` | `gfx::platform` |
| bridge | `source/platform_graphics/` | `gfx.platform.graphics` (re-exports `gfx` and `gfx.platform`) | `gfx::platform` |
| ui | `source/ui/` | `gfx.ui` = `gfx.ui.enums`, `.handles`, `.errors`, `.atlas_format`, `.unicode`, `.text` (partitions), `.draw`, `.debug_overlay`, `.renderer`, `.style`, `.input`, `.context` (partitions) | `gfx::ui` |
| ui platform | `source/ui/platform/` | `gfx.ui.platform` (imports `gfx.ui` and `gfx.platform`) | `gfx::ui` |
| ui atlas tools | `source/ui/font/`, `source/ui/tools/` | `gfx.ui.atlas_tools` (partitions); the executable `gfx_ui_atlas_builder` that `gfx_add_ui_atlas()` runs | `gfx::ui` |
| physics common | `source/physics/` | `gfx.physics.enums`, `.handles`, `.errors`, `.primitives` (partitions) | `gfx::physics`, `gfx::camera` |
| camera | `source/physics/camera/` | `gfx.camera` = `gfx.camera.interface` (partitions), `gfx.camera.factory` | `gfx::camera` |
| physics components | `source/physics/` | `gfx.physics.shapes`, `.narrow_phase`, `.tasks`, `.spatial`, `.interface`, `.dynamics`, `.world` (each with partitions) | `gfx::physics` |
| physics | `source/physics/` | `gfx.physics` (re-exports the interface and the world framework), `gfx.physics.factory` | `gfx::physics` |
| GPU physics backend | `source/physics/backends/gpu_xpbd/` | `gfx.physics.gpu_xpbd` (partitions `:settings`, `:primitives`, `:bvh`, `:narrow_phase`); built with `GFX_PHYSICS_BACKEND_GPU_XPBD` | `gfx::physics::gpu_xpbd` |
| physics GPU common | `source/physics/gpu_common/` | `gfx.physics.gpu_common`: what the GPU physics backend and the water share (GPU arrays, passes, pipelines, the shape table) | `gfx::physics::gpu_common` |
| water | `source/water/` | `gfx.water` = `gfx.water.enums`, `.handles`, `.errors` and its partitions (`Water`, `WaterSolver`, `WaterSimulation`) | `gfx::water` |
| water in worlds | `source/water/physics/` | `gfx.water.physics` (`WorldWaters`) | `gfx::water` |
| water drawing | `source/water/renderer/` | `gfx.water.renderer` (`WaterRenderer`, `NearWater`) | `gfx::water` |
| profiler | `source/profiler/` | `gfx.profiler` (partitions), `gfx.profiler.enums`, `.handles`, `.errors`; the macros of `<gfx/profiler.hpp>` | `gfx::profiler` |
| profiler bridge | `source/profiler_graphics/` | `gfx.profiler.graphics` (`GpuTimer`) | `gfx::profiler` |
| animation | `source/animation/` | `gfx.animation` = `gfx.animation.enums`, `.handles`, `.errors`, `.runtime`, `.format`, `.graph`, `.system`, `.inverse_kinematics`, `.procedural` | `gfx::animation` |
| animation import | `source/animation/import/` | `gfx.animation.import`; the tool `gfx_animation_importer` behind `gfx_add_animation_assets()` | `gfx::animation` |
| animation GPU | `source/animation/gpu/` | `gfx.animation.gpu` (partition `:textures`) | `gfx::animation` |
| animation physics | `source/animation/physics/` | `gfx.animation.physics` (partitions `:ragdoll`, `:active`) | `gfx::animation` |
| animation GPU physics | `source/animation/gpu_physics/` | `gfx.animation.gpu_physics` (`GpuGroundProbes`, `GpuRagdollFeed`, `GpuActiveRagdoll`) | `gfx::animation` |
| assets | `source/assets/` | `gfx.assets` = `gfx.assets.enums`, `.handles`, `.errors`, `.foundation`, `.core`, `.storage`, `.types`, `.virtual_texture`, `.geometry`, `.world` (each with partitions) | `gfx::assets` |
| assets graphics | `source/assets/graphics/` | `gfx.assets.graphics` (`GraphicsGpuSink`, `VirtualTextureFeedbackReadback`) | `gfx::assets` |
| asset bridges | `source/assets/{physics,animation,ui}/` | `gfx.assets.physics` (`PhysicsAsset`, `PhysicsCellActivator`), `gfx.assets.animation` (`AnimationAsset`, `AnimationLibraryAssets`), `gfx.assets.ui` (`UiAtlasAsset`) | `gfx::assets` |
| asset import | `source/assets/import/`, `source/assets/tools/` | `gfx.assets.import` (partitions); the tools `gfx_asset_cooker` (behind `gfx_add_assets()`) and `gfx_asset_shader_records` | `gfx::assets` |

Rules every library follows:

- **One enumerations file per library** (`enums.cppm`): every enumeration and named constant, each with
  `EnumerationTraits` (names, bitmask or not) verified at compile time against the compiler's own
  spelling of each enumerator. `to_string`, `from_string`, `std::formatter` and the bitmask operators
  come from `gfx.core.enums`, which also holds what several libraries share — among them the keyboard,
  mouse and cursor enumerations (`Key`, `KeyCode`, `KeyModifier`, `MouseButton`, `MouseButtonMask`,
  `CursorShape`) of the platform and UI libraries (the platform library names them `gfx::platform::Key`
  too).
- **Typed handles** (`Handle<Tag>`, 32 bits: 24-bit slot, 8-bit generation) name objects in commands
  and events; only backends can create them (`HandleKey`, constructible by `HandleIssuer` only).
- **RAII**: objects are owned through `std::unique_ptr`; destruction releases (or defers the release
  until the GPU or the event pump no longer needs it).
- **Errors** name the backend, the operation, the problem and a suggestion; backends never degrade
  silently.
- **Native headers stay out of module purviews**: C headers in global module fragments, and headers
  that need `<windows.h>` or that conflict with `import std` in plain translation units behind small
  std-free headers (`vulkan_surface.hpp`, `glfw_native.hpp`, `json_reader.hpp`, `renderdoc_capture.hpp`,
  `freetype_library.hpp`, `accesskit_bridge.hpp`).

## 2. Core: what the libraries share

```mermaid
classDiagram
    class HandleKey {
        <<constructible by HandleIssuer only>>
    }
    class HandleIssuer {
        #handle_key() HandleKey
    }
    class Handle~Tag~ {
        -uint32 m_value
        +is_valid() bool
        +create(HandleKey, index, generation)$ Handle
        +index(HandleKey) uint32
        +generation(HandleKey) uint32
    }
    class Identifier~Tag~ {
        +value uint32
        +from_name(name)$ Identifier
    }
    class SlotTable {
        lock-free lookups
        mutex on insert and remove
        chunks of 4096 slots, FIFO reuse
    }
    class HandleTable {
        one per Tag and Record
        +insert(Record) Handle
        +find(Handle) Record*
        +get(Handle, operation) Record&
        +remove(Handle) optional Record
    }
    class NativeWindowHandle {
        -m_handle variant of OS window handles
        +kind() NativeWindowKind
        +get_if() alternative pointer
    }
    HandleIssuer ..> HandleKey : creates
    HandleIssuer <|-- HandleTable
    HandleTable *-- SlotTable
    HandleTable ..> Handle : issues
    Handle ..> HandleKey : needs for create/index
```

- **Handles vs identifiers**: a `Handle` is issued by a backend for an object that exists (a stale
  handle is detected by its generation); an `Identifier` is a compile-time hash of a name
  (`"jump"_action`, `"menu"_context`) chosen by the application.
- **`NativeWindowHandle`** carries operating-system handles only, as integers: the platform library
  produces it (`Window::native_handle()`), the graphics library consumes it (surfaces). Neither library
  depends on the other.
- **Handle tables** map a handle to a backend record (the native object and what commands need to know
  about it) with lock-free lookups, so any thread can resolve handles while recording.

Errors:

```mermaid
classDiagram
    class StandardRuntimeError {
        std::runtime_error
    }
    class Error {
        +backend() optional BackendIdentity
        +operation() string_view
        +location() source_location
    }
    StandardRuntimeError <|-- Error
    Error <|-- BackendCapabilityError
    Error <|-- InvalidUsageError
    Error <|-- InvalidHandleError
    Error <|-- OutOfMemoryError
    Error <|-- BackendApiError
    Error <|-- DeviceLostError
    Error <|-- ShaderCompilationError
    Error <|-- ShaderLayoutMismatchError
    note for DeviceLostError "graphics: active GPU markers,\ncrash report path"
    note for BackendCapabilityError "a backend cannot provide a feature:\ncapability, reason, suggestion"
```

`BackendIdentity` is `{library, backend}`: messages start with `[gfx::VULKAN]` or `[gfx::platform::GLFW]`,
followed by the operation, the problem, a suggestion and the source location.

## 3. Graphics library

### 3.1 Object model

```mermaid
classDiagram
    direction LR
    class Instance {
        +physical_device(index)
        +select_physical_device()
    }
    class PhysicalDevice {
        +properties() limits
        +supports(DeviceFeature)
        +format_support(Format)
        +surface_support(NativeWindowHandle)
        +create_device(DeviceDescription)
    }
    class Device {
        +queue(QueueType, index)
        +create_object(description)
        +deleter()
        +bindless_pipeline_layout()
        +poll_shader_changes()
    }
    class Queue {
        +submit(batches, fence)
        +present(PresentDescription)
        +bind_sparse()
    }
    class Swapchain {
        +acquire_next_image()
        +resize()
        +wait_for_frame_latency()
    }
    class CommandPool
    class CommandBuffer
    class Recorder~QueueType~
    Instance "1" *-- "n" PhysicalDevice
    PhysicalDevice ..> Device : creates
    Device "1" *-- "n" Queue
    Device ..> Swapchain : creates
    Device ..> CommandPool : creates
    CommandPool "1" *-- "n" CommandBuffer
    Recorder ..> CommandBuffer : records into
    Device ..> Resources : creates
    Device ..> Pipelines : creates
    Device ..> Synchronization : creates
    class Resources {
        Buffer, Image, ImageView, Sampler
        BufferView, DeviceMemory, AccelerationStructure
    }
    class Pipelines {
        ShaderModule, PipelineLayout, PipelineCache
        Compute, Graphics and RayTracing pipelines
        DescriptorSetLayout, DescriptorPool, DescriptorSet
    }
    class Synchronization {
        Fence, Semaphore, TimelineSemaphore
        Event, QueryPool
    }
```

Objects are created by their parent and owned by the application (`std::unique_ptr`); commands and
descriptors name them by handle. Every interface operation is **pure virtual with a throwing default
definition**: a backend must override it, and may forward to the default, which throws a descriptive
`BackendCapabilityError`. The Null backend (an instance without devices) and the Direct3D 12 and
Metal stubs rely on that.

### 3.2 Recording

`Recorder<QueueType>` is a zero-cost typed wrapper over a `CommandBuffer`: methods are constrained by
the queue type, so `draw()` does not compile on a compute recorder. `begin_rendering()` returns a
`RenderingScope` (dynamic rendering, ended by its destructor); `begin_parallel_rendering()` returns a
`ParallelRenderingScope` whose parts are recorded on secondary command buffers by other threads
(`RenderingPartRecorder`) and executed in a fixed order. Barriers are synchronization2-style, derived
from `ResourceState` pairs (`image_barrier(image, before, after)`).

Per-frame helpers built on the interfaces (backend-independent): `FrameTimeline` (frame N signals N on a
timeline semaphore; the CPU runs at most `frames_in_flight` frames ahead), `FrameCommandPools` (one pool
per thread and frame in flight), `TransientBufferAllocator` (lock-free bump allocation in persistently
mapped memory), `Uploader` (staged uploads with barriers), `GpuProfiler` (timestamp scopes), and, in Debug
builds only (no-ops elsewhere), `FrameMetrics` (frame rate, CPU frame times over a period, the frame's
`CommandStatistics` summed over its command buffers, GPU timings, device memory) as lines of text. The
UI library's `gfx::ui::DebugOverlay` draws those lines (distance-field text over a translucent panel,
through `gfx::ui::UiRenderer`); the graphics library has no text of its own.

### 3.3 Vulkan backend

```mermaid
flowchart LR
    factory["backend_factory.cpp"] --> backend["vulkan_backend.cppm<br/>create_instance, unavailable_reason"]
    subgraph partitions["internal partitions"]
        common[":common<br/>check, result names, loader, timeouts"]
        translation[":translation<br/>to_vulkan / from_vulkan"]
        instance[":instance<br/>VulkanInstance, VulkanPhysicalDevice,<br/>WindowSurface"]
        device[":device<br/>records, HandleTables, NativeQueue,<br/>VulkanQueue, VulkanDeleter, BindlessTable,<br/>VulkanDevice"]
        pipelines[":pipelines<br/>set and pipeline layouts"]
    end
    subgraph units["implementation units (classes only one unit needs are declared there)"]
        u_device["vulkan_device.cpp"]
        u_queue["vulkan_queue.cpp"]
        u_resources["vulkan_resources.cpp"]
        u_pipelines["vulkan_pipelines.cpp, vulkan_layouts.cpp"]
        u_commands["vulkan_commands.cpp"]
        u_sync["vulkan_synchronization.cpp"]
        u_swapchain["vulkan_swapchain.cpp"]
        u_misc["vulkan_bindless.cpp, vulkan_diagnostics.cpp"]
    end
    subgraph plain["plain translation units (native headers)"]
        surface["vulkan_surface.cpp<br/>Win32 / Xlib / XCB / Wayland / Metal surfaces"]
        vma["vma_implementation.cpp"]
        renderdoc["renderdoc_capture.cpp"]
    end
    backend --> instance
    instance --> device
    device --> pipelines
    units --> partitions
    instance --> surface
    device --> vma
    u_misc --> renderdoc
```

- **Records**: each handle table maps a handle to a record holding the native object and what commands
  need (an image's format, aspects, extent; a pipeline's atomic `VkPipeline` for asynchronous builds and
  hot reload). Records exist because commands receive only handles, which by design carry no pointer;
  the objects themselves belong to the application.
- **Queues**: each gfx queue maps to a `NativeQueue` (several gfx queues may share one when a family has
  fewer queues than requested). A native queue has a mutex and a **progress timeline**: every submission
  signals it, and the deleter runs a deferred destruction once every native queue has passed the value
  it had when the destruction was requested. Submissions that would deadlock a shared hardware queue
  (waiting for a value only a later submission to it signals) are refused.
- **Bindless table**: one update-after-bind descriptor set per device; resources register themselves
  when created; every command buffer binds it once.
- **Presentation**: surfaces are created from the `NativeWindowHandle` in `vulkan_surface.cpp`; a
  swapchain's images are registered in the image tables (not owned, not bindless) so barriers and
  rendering use their handles; a window without area has no native swapchain.

### 3.4 Shaders

```mermaid
flowchart LR
    source["GLSL / HLSL source"] -- "build time: gfx_add_shaders()<br/>glslangValidator, depfiles" --> spirv["SPIR-V embedded in a<br/>generated C++ module"]
    source -- "Debug builds only:<br/>compile_shader() (glslang)" --> spirv_runtime["SPIR-V at run time"]
    spirv --> module["Device::create_shader_module"]
    spirv_runtime --> module
    module -- "reflect_spirv() (SPIRV-Cross)" --> layout["ShaderLayout<br/>bindings, push constants,<br/>inputs, outputs"]
    layout -- "validate_*_pipeline()" --> pipeline["pipeline creation<br/>(ShaderLayoutMismatchError)"]
    watch["Device::poll_shader_changes()<br/>(Debug)"] -- "changed file" --> module
```

### 3.5 Without a window: the headless example

`examples/headless` (`gfx_headless_example`) uses the graphics library alone: Conway's Game of Life on a 256 x 160 torus,
advanced on the GPU and checked on the CPU. Its three shaders are built by `gfx_add_shaders()` into the module
`headless.shaders`; its pipelines use the bindless pipeline layout (buffers named by bindless index in push constants).
Each queue type has its own `FrameCommandPools`, and two timeline semaphores order the queues: the `FrameTimeline`'s
(frame N done) and a compute timeline (frame N's generations done). One frame, and the picture after the last one:

```mermaid
sequenceDiagram
    participant cpu as CPU
    participant compute as compute queue
    participant transfer as transfer queue
    participant graphics as graphics queue
    Note over cpu: frame N: FrameTimeline::begin_frame() waits for frame N - 2,<br/>whose cells the CPU then compares with its simulation
    cpu->>compute: five dispatches of life.comp with barriers between them,<br/>the last generation copied into snapshot N mod 2,<br/>released to the transfer queue, compute timeline = N
    cpu->>transfer: wait for compute timeline N, acquire the snapshot,<br/>copy it into readback N mod 2 (HOST_READ), frame timeline = N
    compute-->>transfer: compute timeline N
    Note over compute,transfer: frame N + 1's dispatches run while the transfer queue copies frame N
    Note over cpu: after the last frame F, frame F + 1
    cpu->>graphics: wait for compute timeline F, acquire the cells,<br/>draw them offscreen (dynamic rendering, bindless reads),<br/>copy the image into a readback buffer, frame timeline = F + 1
    graphics-->>cpu: frame timeline F + 1: the CPU checks every pixel
```

Buffers move between queues by **ownership transfers** (a release barrier on one queue, the matching acquire on the other
after a semaphore wait): `BufferBarrier::source_queue` and `destination_queue` name queue types, and the Vulkan backend
turns them into queue family indices, or ignores them when both types run on one family. The same code therefore runs on
the RTX 5060 laptop GPU (graphics, compute and transfer families 0, 2 and 1: real transfers, which the validation layers
check) and on the Intel GPU (one family with one queue: plain barriers, the semaphores alone ordering the work, every
signal submitted before the wait for it). Within the compute queue, each buffer remembers the `ResourceState` its last
use left it in, and the next use derives its barrier from the pair, as a render graph would.

## 4. Platform library

### 4.1 Object model

```mermaid
classDiagram
    direction LR
    class Platform {
        +poll_events() EventSpan
        +wait_events() EventSpan
        +wait_events_timeout(duration) EventSpan
        +push_event(Event) any thread
        +wake() any thread
        +add_event_watcher(function) EventWatcher
        +create_window(WindowDescription)
        +create_cursor(shape or image)
        +monitors() / monitor_properties() / video_modes()
        +clipboard_text() / clipboard_image()
        +input_devices() InputDevices&
        +supports(PlatformFeature) bool
        #pump(mode, timeout)*
        #emit(Event, text)
    }
    class Window {
        +framebuffer_size() any thread
        +size() / content_scale() / is_minimized() any thread
        +native_handle() NativeWindowHandle
        +set_title / set_icon / set_size / set_mode()
        +minimize / maximize / restore / show / hide()
        +set_cursor / set_cursor_mode()
        +start_text_input / stop_text_input()
    }
    class InputDevices {
        +gamepads() / joysticks() / touch_devices()
        +gamepad_properties(GamepadHandle)
        +is_gamepad_button_down() / gamepad_axis()
        +set_gamepad_rumble / set_gamepad_led()
    }
    class Cursor
    class EventWatcher {
        RAII registration
    }
    class Event {
        +type() EventType
        +window() WindowHandle
        +timestamp()
        +get_if() / as() / visit()
    }
    class EventSpan {
        +events
        +text(Event) string_view
    }
    Platform ..> Window : creates
    Platform ..> Cursor : creates
    Platform *-- InputDevices
    Platform ..> EventWatcher : creates
    Platform ..> EventSpan : returns per pump
    EventSpan o-- Event
    Window ..> NativeWindowHandle : exports
    class BackendPlatform {
        Sdl3Platform or GlfwPlatform
        with their windows, cursors and devices
    }
    BackendPlatform --|> Platform
```

Monitors, gamepads, joysticks and touch devices are **handles** queried through the platform (they come
and go with the hardware); windows and cursors are objects the application owns. Destroying a window
closes it; its native resources are released at the next pump, never inside a backend callback.

### 4.2 Events

`Event` is a **value type of at most 64 bytes, trivially copyable**: an `EventType`, the window it concerns,
a timestamp, and a `std::variant` of payload structs (`WindowEvent`, `KeyboardEvent`, `MouseButtonEvent`,
`GamepadAxisEvent`, ...). Each payload lists the event types it serves (`TYPES`), so
`Event::make<EventType::KEY_DOWN>(...)` only accepts the matching payload, and `get_if` / `as` / `visit`
read it. Text (typed text, dropped file paths, IME compositions) lives in the span's text buffer, not in
the event. The `EventQueue` behind each pump is reused: **no allocation while pumping** in steady state.

### 4.3 The pump

```mermaid
sequenceDiagram
    participant App as application (platform thread)
    participant P as Platform
    participant B as backend (SDL3 / GLFW)
    participant W as watchers
    App->>P: poll_events() / wait_events_timeout(t)
    P->>P: check the calling thread, refuse re-entrance
    P->>P: release what destroyed windows and cursors left (deferred)
    P->>P: take the events other threads pushed (push_event)
    P->>B: pump(mode, timeout)
    loop each native event or callback
        B->>B: translate (consteval key tables, scaled axes, UTF-8 text)
        B->>P: emit(event, text)
        P->>W: call watchers at once (real time, e.g. inside a resize loop)
    end
    B-->>P: an event was emitted, a wake was requested, or the deadline passed
    P->>P: take events pushed while waiting, drop events of windows already destroyed
    P-->>App: EventSpan (valid until the next pump)
```

**SDL3 backend**: an SDL event watch translates the events SDL raises while it pumps (so watchers run in
real time, also inside Windows' modal resize loop); keys come as USB HID scancodes, as gfx's `Key`;
gamepads (rumble, LEDs, touchpads) through SDL's gamepad API; sizes are events only when they changed.
**GLFW backend**: callbacks deliver events during the pump and queue those GLFW raises outside it; keys
go through a `consteval` table from `GLFW_KEY_*` to `Key`, checked by `static_assert`s; gamepads and
joysticks are polled each pump and reported as differences. What a backend lacks (GLFW: touch, IME
composition, rumble, ...) throws `BackendCapabilityError`. One backend is active at a time.

### 4.4 Input: from events to actions

```mermaid
flowchart LR
    events["EventSpan<br/>(one or more pumps)"] --> devices["device state<br/>keys (held and pressed this frame),<br/>mouse, gamepads per player,<br/>text input, focus"]
    schema["InputSchema<br/>(consteval: actions, contexts,<br/>default bindings)"] --> system
    devices --> system["InputSystem::update()"]
    subgraph evaluation["per player"]
        order["active contexts:<br/>priority, then latest activation"] --> bindings["bindings: read sources<br/>(consumed sources and blocked<br/>contexts read nothing;<br/>held chords hide their key;<br/>inputs held when a context<br/>starts reading them wait<br/>for a release)"]
        bindings --> shape["dead zone, curve, inversion,<br/>scale, swizzle, normalize"]
        shape --> triggers["triggers: down, hold, tap"]
        triggers --> states["action states:<br/>largest magnitude wins;<br/>pressed, just pressed/released,<br/>value, duration"]
    end
    system --> order
    states --> frame["InputFrame<br/>(double-buffered,<br/>read-only for every thread)"]
```

- The **schema** is built by `consteval` functions: actions (`BUTTON`, `AXIS_1D`, `AXIS_2D`), contexts
  (priority, consumes input, blocks lower contexts) and bindings. A wrong schema is a compile error whose
  message names the problem (`input_schema_error_two_actions_have_the_same_name()`).
- **Contexts** are activated per player and stay active while the returned `ContextActivation` lives.
- **Held inputs** (`ContextDescription::ignore_held_inputs`, on by default): each binding remembers which of
  its digital sources it could read in the previous frame; a source it starts to read (its context was
  activated, a context above stopped blocking or consuming it, text input ended) while held since an
  earlier frame reads as released until it is released. Presses that begin in the frame count; sticks,
  triggers and mouse motion are never ignored.
- **Players** own contexts, a gamepad (assigned automatically on first use or explicitly) and their action
  states; the keyboard and mouse belong to one player.
- **Rebinding**: `rebind`, `add_binding`, `remove_binding`, `capture_next_binding` (the captured press
  does not reach the actions), `find_bindings_using`; `save_bindings` / `load_bindings` write and read
  JSON naming keys and buttons (only bindings that differ from the defaults; loading is all or nothing).

### 4.5 Threads

```mermaid
flowchart TB
    subgraph main["platform thread (the one that created the Platform)"]
        pump["poll_events()"] --> send["EventChannel::send()<br/>(when the game runs on another thread)"]
    end
    subgraph game["game thread (often the same thread)"]
        receive["EventChannel::receive()"] --> update["InputSystem::update()"] --> logic["game logic"]
    end
    subgraph jobs["job threads"]
        read["read InputFrame by reference<br/>(no lock: immutable until the second update after it)"]
    end
    subgraph render["render thread"]
        sizes["Window::framebuffer_size(), is_minimized()<br/>(atomics)"] --> present["acquire, record, submit, present"]
    end
    any["any thread"] -- "push_event(), wake()" --> pump
    send -- "SPSC slots, one atomic flag each" --> receive
    update --> read
    logic --> render
```

This is the arrangement of commercial engines (Unreal, Unity, Godot, SDL's rules): the operating system
requires window events on one thread; input is evaluated once per game frame into an immutable frame
that any number of job threads read; the render thread never touches the platform or the input system.

## 5. Bridge: presenting to a window

`gfx.platform.graphics` holds the only code that knows both libraries:
`swapchain_description_for(window)` (native handle and framebuffer size), the recreation rules
(`requires_swapchain_recreation(event or status)`), and `WindowSwapchain`.

```mermaid
stateDiagram-v2
    [*] --> Presenting: create_swapchain(window)
    Presenting --> Presenting: acquire / render / present (OPTIMAL)
    Presenting --> RecreationRequested: resized, SUBOPTIMAL or OUT_OF_DATE
    RecreationRequested --> Presenting: next acquire() resizes
    Presenting --> Minimized: window minimized
    Minimized --> Minimized: acquire() returns nothing
    Minimized --> RecreationRequested: window restored
    Presenting --> SurfaceLost: SURFACE_LOST
    SurfaceLost --> Presenting: next acquire() creates a new Swapchain
```

Semaphores: **acquisition semaphores**, one per image plus one to start with. Each acquisition takes a
free one; `present()` hands it to the device's `Deleter`, which returns it once every submission made so far,
among them the rendering that waits on it, has completed. An image coming back says nothing about that
rendering: with FIFO on the laptop's NVIDIA GPU, while other work kept the GPU busy, images came back the
frame after they were presented, before the GPU had run that frame, and giving the frame's semaphore to the
next acquisition then broke VUID-vkAcquireNextImageKHR-semaphore-01779 (and once hung the physics sandbox).
When none is free, `acquire()` collects the deleter, then makes another semaphore (the GPU is further behind
than ever before), and beyond 64 waits for the device. One **rendering semaphore** per image: the
presentation engine may still hold the previous frame's semaphore, so reusing one per frame in flight would
be invalid; the validation layers accept one reused once its image is acquired again.

One frame of the windowed example:

```mermaid
sequenceDiagram
    participant G as game loop
    participant WS as WindowSwapchain
    participant FT as FrameTimeline / FrameCommandPools
    participant D as device Deleter
    participant Q as graphics Queue
    participant PE as presentation engine
    G->>G: events = poll_events(), frame = input.update(events)
    G->>WS: handle_event(each event)
    G->>WS: acquire()
    WS->>PE: acquire_next_image(signal = acquisition semaphore)
    PE-->>WS: image index
    WS-->>G: SwapchainFrame (image, view, acquired, rendered)
    G->>FT: begin_frame(): wait for frame N - frames in flight, reset its pool
    FT->>D: collect(): acquisition semaphores of finished frames are free again
    G->>G: record: UNDEFINED to COLOR_ATTACHMENT_WRITE, clear, draw, to PRESENT
    G->>Q: submit(wait acquired, signal rendered, signal timeline = N)
    G->>WS: present(queue, frame)
    WS->>D: enqueue(free the acquisition semaphore once the GPU finished what was submitted)
    WS->>Q: present(wait rendered)
    Q->>PE: queue the image
    PE-->>WS: OPTIMAL / SUBOPTIMAL / OUT_OF_DATE (recreation noted)
```

## 6. UI library

An immediate-mode UI over retained state (Dear ImGui's model: no widget objects, no callbacks) whose every
glyph is drawn from a signed distance field. Text, drawing and rendering are usable on their own; the
context adds windows, widgets, tables, docking, navigation, shortcuts and an accessibility tree.

### 6.1 Modules

```mermaid
flowchart TB
    context["gfx.ui.context<br/>:types, :frame (UiFrame), :context (UiContext),<br/>:accessibility_tree; internal :state;<br/>an implementation unit per area"]
    ui_input["gfx.ui.input<br/>UiFrameInput, UiPlatformServices"]
    ui_style["gfx.ui.style<br/>Style, Theme, builtin_theme()"]
    draw["gfx.ui.draw<br/>DrawList, DrawListSplitter, Color,<br/>Transform2D, TextStyle, UiDrawData"]
    overlay["gfx.ui.debug_overlay<br/>DebugOverlay"]
    renderer["gfx.ui.renderer<br/>UiRenderer, shaders ui.vert / ui.frag"]
    text["gfx.ui.text<br/>:font_atlas, :font_library, :text_layout,<br/>:boundaries, :text_editor; internal :engine"]
    unicode["gfx.ui.unicode<br/>constexpr UTF-8"]
    atlas_format["gfx.ui.atlas_format<br/>.uiatlas layout, AtlasView::parse (constexpr)"]
    foundations["gfx.ui.enums, gfx.ui.handles, gfx.ui.errors"]
    platform_adapter["gfx.ui.platform (gfx::ui_platform)"]
    atlas_tools["gfx.ui.atlas_tools (gfx::ui_atlas_tools)"]
    context --> ui_input
    context --> ui_style
    context --> draw
    context --> text
    ui_style --> draw
    ui_input --> draw
    overlay --> draw
    renderer --> draw
    renderer --> graphics["gfx (graphics)"]
    draw --> text
    text --> atlas_format
    text --> unicode
    atlas_format --> foundations
    platform_adapter --> context
    platform_adapter --> platform["gfx.platform"]
    atlas_tools --> atlas_format
```

The context never imports the renderer or the graphics library: it produces `UiDrawData` (lists of vertices,
indices and commands, in pixels), which `UiRenderer` or any other renderer draws. Errors are the core's
(`UiCapabilityError` is `BackendCapabilityError`, messages start with `[gfx::ui::FONT]`, `[gfx::ui::WIDGETS]`, ...),
and every enumeration and constant of the library is in `source/ui/enums.cppm`.

### 6.2 Fonts: from a font file to a glyph on screen

```mermaid
flowchart LR
    subgraph build["build time: gfx_ui_atlas_builder"]
        direction TB
        font["font file<br/>TTF, OTF (CFF, CFF2), TTC,<br/>WOFF, WOFF2, variable"] --> subset["hb-subset: the characters<br/>and their closure, .notdef,<br/>axes pinned (static instance)"]
        subset --> outlines["glyph outlines<br/>(FreeType or stb_truetype)"]
        outlines --> fields["SdfGenerator on worker threads:<br/>SDF, PSDF, MSDF, MTSDF (msdfgen)<br/>or the built-in SDF"]
        fields --> pack["AtlasPacker: TIGHT or GRID pages"]
        pack --> pairs["kerning and ligature pairs<br/>(every Latin, Greek and Cyrillic<br/>pair shaped with HarfBuzz)"]
        pairs --> write["write_atlas(): sections,<br/>zstd pages, xxHash64"]
    end
    subgraph program["into the program"]
        direction TB
        file[".uiatlas file"] -- "EMBED: #embed in a<br/>generated module" --> bytes["constexpr std::array<br/>of bytes"]
        bytes -- "AtlasView::parse(): every<br/>offset and size checked<br/>(also at compile time)" --> view["AtlasView"]
    end
    subgraph run["run time"]
        direction TB
        atlas["FontAtlas::load(): pages and<br/>shaping font decompressed once"] --> library["FontLibrary: atlases and fonts<br/>(atlas, fallbacks, size,<br/>language, shaping)"]
        library --> layout["TextLayoutEngine::layout()"]
        layout --> list["DrawList::add_text()"]
        list --> gpu["UiRenderer: page uploaded<br/>on first use, the fragment<br/>shader evaluates the field"]
    end
    build --> program --> run
```

No glyph is rasterized at run time: an atlas is a few sections (descriptor, face metrics, glyphs, character
map, kerning, ligatures, the subset font HarfBuzz shapes with, and the pixel pages) read in place. The same
font and description give the same bytes on every machine, which a test checks.

### 6.3 Text layout

```mermaid
flowchart LR
    utf8["UTF-8 text, FontHandle,<br/>TextLayoutDescription"] --> hash{"cached?<br/>(text, font,<br/>description)"}
    hash -- "yes" --> view["TextLayout view<br/>(valid until<br/>new_frame())"]
    hash -- "no" --> miss
    subgraph miss["a miss"]
        direction TB
        points["code points and their<br/>byte offsets"] --> fallback["an atlas per character:<br/>the first of the font's<br/>chain that has it"]
        fallback --> bidi["paragraphs, bidi levels and<br/>script runs (SheenBidi; level 0<br/>at once without right-to-left text)"]
        bidi --> shape["shaping per run: HarfBuzz,<br/>or the basic shaper (character<br/>map, ligatures, pair kerning)"]
        shape --> breaks["line breaks and wrapping<br/>(libunibreak), alignment,<br/>visual runs per line"]
        breaks --> entry["glyphs and lines,<br/>copied into a cache entry"]
    end
    miss --> view
```

The cache keeps the layouts of the frames before, so that a UI whose texts do not change lays nothing out;
a text that changes every frame (a counter, a frame time) takes the storage of a layout no longer used, so
that it allocates nothing either once texts of its length have been seen:

```mermaid
stateDiagram-v2
    direction LR
    [*] --> Probation: a miss takes a free entry
    Probation --> Retained: found again in a later frame
    Probation --> Probation: replaced by a miss<br/>(unused for 2 frames)
    Retained --> Retained: found again
    Retained --> Probation: replaced by a miss<br/>(unused for 30 frames, or the<br/>least recently used when full)
```

A miss is laid out in scratch storage first; then, of the oldest 16 replaceable entries of each list, the one
whose storage holds the layout with the least to spare is replaced (storage grows only in powers of two). When
every entry is in use this frame, the layout goes to an overflow entry and is reported (`CACHE_FULL`).
`TextBoundaries` and `TextEditor` (graphemes, words, editing with undo) serve the text fields.

### 6.4 Drawing and rendering

`DrawList` records rectangles (rounded, bordered, gradients), circles, lines, polylines, polygons, images and
laid-out text under transform and clip stacks, as 48-byte vertices, 32-bit indices and commands; a command
changes only when the clip rectangle or the texture changes (shapes and glyphs share commands: the shader mode
is per vertex). `UiRenderer` draws `UiDrawData` with one graphics pipeline on the bindless layout: `prepare()`
uploads the atlas pages the data samples for the first time (before the pass), `record()` writes the frame's
vertices and indices into its region of one persistently mapped buffer (a region per frame in flight), and per
command sets the scissor and push constants (scale, translation, the buffer's bindless index, the texture and
sampler indices) and draws; the vertex shader pulls its vertex from the buffer. Shapes are signed distances
(edges one pixel wide at any scale), glyphs are their atlas's field (outline, shadow and glow included).

### 6.5 The context and a frame

```mermaid
classDiagram
    direction LR
    class UiContext {
        +begin_frame(UiFrameInput) UiFrame&
        +end_frame() UiFrameReport
        +draw_data() UiDrawData
        +acquire_draw_data() UiDrawDataLease
        +fonts() FontLibrary&
        +save_layout() / load_layout()
        +dock_builder()
        +set_accessibility_enabled()
        +accessibility_tree()
    }
    class UiFrame {
        windows, child regions, layout
        text, buttons, inputs, sliders, colors
        trees, tabs, menus, popups, tooltips
        tables, plots, drag and drop
        dock spaces, shortcuts, focus
    }
    class ContextState {
        windows (WindowState: draw lists, scroll, layout)
        popups, tab bars, tables, menu bars, dock nodes
        the item being edited, drag and drop
        navigation, shortcut routes
        accessibility tree being built, two finished
        frame arena (counted)
    }
    class DrawDataSlot {
        lists, one per window and list kind
        UiDrawData
        leases (atomic)
    }
    UiContext *-- ContextState : owns (pimpl)
    UiContext ..> UiFrame : begin_frame() returns
    UiFrame --> ContextState : reads and writes
    ContextState *-- FontLibrary
    ContextState *-- TextLayoutEngine
    ContextState *-- "3" DrawDataSlot
    UiContext ..> UiDrawDataLease : acquire_draw_data()
    UiDrawDataLease --> DrawDataSlot : holds
```

```mermaid
sequenceDiagram
    participant App as application
    participant C as UiContext
    participant S as ContextState
    App->>C: begin_frame(UiFrameInput)
    C->>S: time, display, keys and mouse of the frame
    C->>S: hover from last frame's rectangles (popups, then windows front to back)
    C->>S: wheel, focus click, window moves, dock drops
    C->>S: navigation commands, popups closed (click outside, Escape), focus steps
    C-->>App: UiFrame
    App->>S: windows and widgets (each item: identifier, rectangle, hover and press,<br/>focus scoring, accessibility record, drawing into its window's list)
    App->>C: end_frame()
    C->>S: close what was left open (reported), resolve the focus for the next frame
    C->>S: shortcut routes for the next frame, the accessibility tree and its changes
    C->>S: dock drop targets, docked windows' order
    C->>S: publish: window lists swapped into a slot, in display order<br/>(windows, popups, tooltips over them)
    C-->>App: UiFrameReport (problems, statistics, what the UI wants)
```

- **Nothing throws in a frame**: misuse is reported in the frame's report. After its first frames a frame
  allocates nothing: containers keep their storage, the frame's scratch memory is an arena whose upstream
  counts allocations, identifier maps grow only past half load.
- **Windows** are found by their identifier (the name hashed with the identifier stack); their first frame is
  measured, not drawn. Hover, clicks and the wheel use the rectangles of the frame before.
- **Docking**: dock nodes (in slots with generations) are splits (side by side or stacked, with a ratio) or
  leaves (windows in tab order, the selected one, central). A dock space roots a tree in a window or over the
  display; a floating tree has a host window. Docked windows take their node's area, and their tabs are tab
  bars drawn by the tree's layout; drag a window over a node to dock it (targets and a preview in an overlay
  list), drag its tab away to tear it off. `save_layout()` and `load_layout()` write and read JSON (windows,
  trees, tables' columns), all or nothing.

### 6.6 Navigation, shortcuts and accessibility

```mermaid
flowchart TB
    keys["keys (the built-in keymap)"] --> commands["UiNavigationCommand<br/>held, pressed, repeated"]
    pad["InputFrame: the ui_navigation context<br/>(gamepad, rebindable)"] -- "navigation_input()" --> commands
    commands --> widgets["widgets consume what they use<br/>(slider steps, tree nodes, menus)"]
    commands --> steps["begin_navigation(): Tab steps,<br/>MENU, CANCEL"]
    widgets --> scoring["each item scored against the<br/>focused one, in the direction asked"]
    scoring --> resolve["end_frame(): the focus moves,<br/>the window scrolls to it"]
    chords["key chords"] --> routes["shortcut routes: the focused window's<br/>chain first, then global ones;<br/>decided one frame ahead"]
    routes --> widgets
```

```mermaid
flowchart LR
    subgraph frame["each frame (platform thread)"]
        direction TB
        records["widgets describe themselves:<br/>role, name, value, states,<br/>actions"] --> finish["finish: identifiers, children,<br/>changes against the tree before"]
        finish --> tree["UiAccessibilityTree<br/>(nodes, changed, removed,<br/>focus, announcements)"]
    end
    subgraph adapter["UiAccessibilityAdapter (Windows)"]
        direction TB
        update["update(): the changed<br/>nodes"] --> bridge["accesskit_bridge.cpp<br/>(plain translation unit)"]
        bridge --> accesskit["AccessKit Windows adapter"]
        accesskit --> uia["UI Automation:<br/>screen readers"]
    end
    subgraph back["back to the UI"]
        direction TB
        requests["focus, click, set value, step,<br/>expand, menu: queued by the<br/>window procedure"] --> take["take_requests()"]
        take --> next["UiFrameInput::<br/>accessibility_requests<br/>(the next frame)"]
    end
    frame --> adapter --> back
```

A node's identifier is its window's identifier and its item's (`window << 32 | item`); the adapter answers
`WM_GETOBJECT` through a window subclass and sends AccessKit only the changed nodes.

### 6.7 Threads: a render thread

The context runs on one thread; `end_frame()` publishes into one of three slots, in turn (the slot published
longest ago, else the other one not leased), and a `UiDrawDataLease` keeps a slot's lists untouched while
another thread reads them. A window's lists trade their storage with the same lists of each slot, so what each
storage holds does not depend on the threads' timing. The editor example:

```mermaid
sequenceDiagram
    participant M as main thread (platform, input, UI)
    participant C as UiContext
    participant B as mailbox (one packet)
    participant R as render thread
    M->>M: poll_events(), InputSystem::update()
    M->>C: begin_frame(), the editor's windows, end_frame()
    C->>C: publish into the next free slot
    M->>C: acquire_draw_data()
    C-->>M: lease
    M->>B: put(lease and a snapshot of the scene)<br/>(waits while the packet before is there)
    B->>R: take()
    R->>R: WindowSwapchain::acquire(), FrameTimeline::begin_frame()
    R->>R: clear, the scene's squares
    R->>R: UiRenderer begin_frame, prepare, record (geometry copied out)
    R->>R: submit, present
    R->>C: the packet goes: lease released
```

The main thread builds frame N + 1 while the render thread draws frame N. Only the render thread touches the
swapchain; the main thread tells it to recreate (`requires_swapchain_recreation()` on the window's events,
`WindowSwapchain::request_recreation()` on the render thread).

## 7. Physics and camera libraries

The physics library (`import gfx.physics;`) and the camera library (`import gfx.camera;`) know nothing of the
graphics, platform or UI libraries: their link closure is checked at configure time (`gfx_require_decoupled()`) and
their sources' imports by a CTest scan. The decisions behind them, the phases and what each phase built are in
[physics-design.md](physics-design.md).

### 7.1 Targets and modules

```mermaid
flowchart TB
    subgraph physics_lib["gfx::physics"]
        direction TB
        umbrella["gfx.physics<br/>(the interface, the framework, the factory)"]
        factory["gfx.physics.factory<br/>create_physics_world(), physics_backend_availability()"]
        box3d["gfx.physics.backends.box3d<br/>(private)"]
        reference["gfx.physics.backends.reference<br/>(private)"]
        null_backend["gfx.physics.backends.null<br/>(private)"]
    end
    subgraph components_lib["gfx::physics_components"]
        direction TB
        world["gfx.physics.world<br/>SteppedWorld, SteppedWorldBackend,<br/>edits, snapshots, the abstraction's queries"]
        dynamics["gfx.physics.dynamics<br/>integrators, presets, XPBD soft-body solver,<br/>sequential-impulse solver, joint rows"]
        interface["gfx.physics.interface<br/>PhysicsWorld, objects, descriptions,<br/>pipeline components"]
        spatial["gfx.physics.spatial<br/>BVH, loose octree and quadtree, BSP, grid,<br/>sweep and prune, SpatialBroadPhase"]
        narrow["gfx.physics.narrow_phase<br/>GJK, EPA, separating axes, clipping,<br/>manifolds, shape queries"]
        shapes["gfx.physics.shapes<br/>convex shapes, hulls, meshes,<br/>height fields, compounds, mass"]
        tasks["gfx.physics.tasks<br/>TaskScheduler, ThreadTaskScheduler"]
        debug_draw["gfx.physics.debug_draw<br/>shapes as meshes, debug lines"]
    end
    subgraph camera_lib["gfx::camera"]
        direction TB
        camera["gfx.camera<br/>projections, Camera, controllers, factory"]
        standard["gfx.camera.backends.standard<br/>(private)"]
    end
    subgraph common_lib["gfx::physics_common"]
        common["gfx.physics.enums, .handles, .errors,<br/>gfx.physics.primitives<br/>(planes, boxes, rays, hulls, frustums, SIMD culling)"]
    end
    core["gfx::core<br/>gfx.core, gfx.core.math<br/>(constexpr; cglm and SIMDe at run time)"]
    umbrella --> world
    umbrella --> debug_draw
    umbrella --> factory
    factory -.->|imports| box3d
    factory -.->|imports| reference
    factory -.->|imports| null_backend
    box3d --> third_box3d["Box3D (static)"]
    physics_lib --> components_lib
    world --> dynamics
    dynamics --> interface
    interface --> spatial
    interface --> narrow
    narrow --> shapes
    debug_draw --> narrow
    spatial --> tasks
    components_lib --> common_lib
    camera -.->|factory imports| standard
    camera_lib --> common_lib
    common_lib --> core
```

- **`gfx::physics_common`**: one enumerations file for physics and camera, 17 handle kinds (core's `Handle<Tag>`,
  explicitly instantiated once: a toolchain workaround, §13), `PhysicsError` (capability gaps throw core's `BackendCapabilityError`),
  `QueryResult<T> = std::expected<T, QueryFailure>`, and primitives whose tests are constexpr, with SIMD batches
  (frustum culling of boxes and spheres) giving the same bits as the scalar code.
- **`gfx::camera`** depends on the primitives only; **`gfx::physics_components`** never on the camera.
- **`gfx::physics`** holds the backends behind the factory: Box3D (when `GFX_PHYSICS_BACKEND_BOX3D`), the reference
  backend (always), the null one, a custom one named by `GFX_PHYSICS_CUSTOM_BACKEND_TARGET`, and the GPU backend's target
  `gfx::physics_gpu_xpbd` (when `GFX_PHYSICS_BACKEND_GPU_XPBD`: then `gfx::physics` links the graphics library through it, §8).

### 7.2 Worlds, objects, backends and components

```mermaid
classDiagram
    direction TB
    class PhysicsWorld {
        <<interface>>
        +create_rigid_body() RigidBody
        +create_joint() Joint
        +create_constraint() Constraint
        +create_trigger() Trigger
        +create_soft_body() SoftBody
        +step(seconds)
        +begin_step(seconds)
        +wait_step()
        +is_step_finished() bool
        +events() PhysicsEvents
        +ray_cast() QueryResult
        +shape_cast() QueryResult
        +overlap() QueryResult
        +closest_point() QueryResult
        +broad_phase() BroadPhase
        +replace_broad_phase(BroadPhase)
    }
    class RigidBody {
        +add_collider() Collider
        +state() RigidBodyState
        +set_pose(Transform)
        +apply_linear_impulse(Vector3)
        +move_kinematic(Transform, seconds)
    }
    class SteppedWorld {
        <<final>>
        records edits, publishes snapshots,
        runs asynchronous steps, answers queries
    }
    class SteppedWorldBackend {
        <<interface>>
        +check(edit, RecordedWorld)
        +apply(edits, pending)
        +simulate(seconds, pending)
        +simulates_soft_bodies() bool
        +apply_soft_body_corrections()
        +ray_cast() optional
    }
    class Box3dBackend {
        Box3D world, bodies, shapes, joints
    }
    class ReferenceBackend {
        records are the truth
    }
    class GpuXpbdBackend {
        XPBD in compute shaders (§8)
    }
    class NullWorld {
        throws BackendCapabilityError
    }
    class BroadPhase {
        <<interface>>
    }
    class NarrowPhase {
        <<interface>>
    }
    class Solver {
        <<interface>>
        +solve(SolverStep)
    }
    class Integrator {
        <<interface>>
        +predict(IntegrationState, seconds)
    }
    PhysicsWorld <|.. SteppedWorld
    PhysicsWorld <|.. NullWorld
    PhysicsWorld ..> RigidBody : creates
    RigidBody ..> Collider : creates
    PhysicsWorld ..> Joint : creates
    PhysicsWorld ..> Constraint : creates
    PhysicsWorld ..> Trigger : creates
    PhysicsWorld ..> SoftBody : creates
    SteppedWorld *-- SteppedWorldBackend
    SteppedWorldBackend <|.. Box3dBackend
    SteppedWorldBackend <|.. ReferenceBackend
    SteppedWorldBackend <|.. GpuXpbdBackend
    ReferenceBackend *-- BroadPhase
    ReferenceBackend *-- NarrowPhase
    ReferenceBackend *-- Solver
    ReferenceBackend *-- Integrator
    BroadPhase <|.. SpatialBroadPhaseComponent
    NarrowPhase <|.. GjkNarrowPhase
    Solver <|.. SequentialImpulseSolver
    Integrator <|.. SemiImplicitEulerIntegrator
```

- **Objects** are owned by the application (`std::unique_ptr`) and name themselves by handles; destroying one records
  its destruction (a body's colliders, joints, constraints and pins go with it).
- **`SteppedWorld`** is the framework every simulating backend runs in. A backend implements three operations — check
  an edit when it is recorded (capability errors at once, not at the next step), apply a step's edits, simulate — and,
  if it has them, its own queries; everything else (handles, edits, snapshots, the thread, the reader handshake, the
  abstraction's queries, soft bodies) is the framework's.
- **Fluids** (`PhysicsWorld::add_fluid()`): what the bodies of a world are in — the library's water (§8.7), an application's wind. The
  world calls a `Fluid` in each step with its bodies and colliders, and applies the forces it gives. The operation is pure
  virtual, so no backend can be written without it; one built on `SteppedWorld` has it from its `apply()`.
- **Components** are the reference backend's parts, each replaceable between steps through `replace_*()`:
  `SpatialBroadPhaseComponent<Structure>` over any spatial structure (BVH, loose octree or quadtree, BSP, uniform grid,
  sweep and prune), `GjkNarrowPhase`, `SequentialImpulseSolver`, and the integrators (semi-implicit Euler, Verlet,
  Runge–Kutta 4; XPBD for soft bodies). Box3D refuses replacement (`CUSTOM_BROAD_PHASE` …).

### 7.3 A step

```mermaid
sequenceDiagram
    participant A as application thread
    participant W as SteppedWorld
    participant T as world thread
    participant B as backend
    participant X as XPBD soft-body solver
    participant Q as query threads
    A->>W: create, set, destroy (handles at once)
    W->>W: check, record WorldEdit (mutex)
    A->>W: begin_step(seconds)
    W->>W: stepping flag, wait for readers to leave
    W->>T: the step
    T->>T: recorded edits into the pending records, masses
    T->>T: fluids act (add_fluid()): their forces join the edits
    T->>B: apply(edits, pending)
    T->>B: simulate(seconds, pending)
    T->>X: soft bodies (backends without their own)
    X->>B: apply_soft_body_corrections()
    T->>T: boxes, statistics
    Q->>W: ray_cast()
    W-->>Q: STEP_IN_PROGRESS (no wait)
    A->>W: wait_step()
    W->>W: publish the pending snapshot, free the destroyed slots, update the query tree
    A->>W: getters, events(), queries
```

- **Edits apply at the start of the next step, in the order recorded**, whenever they are made: a replay of the same
  edits gives the same world. Getters read the published snapshot of the last completed step (records copied only
  when their configuration changed).
- **The reader handshake**: a query increments the readers then reads the stepping flag; `begin_step()` sets the flag
  then waits for the readers to reach zero (both pairs sequentially consistent). A query never sees a half-applied step.
- **Queries** through the abstraction (`QueryEngine::ABSTRACTION`): a BVH over the published colliders' boxes, then the
  narrow phase's shape queries (GJK ray casts, conservative-advancement shape casts, overlaps, closest points), ties to
  the smaller handle, results into the caller's spans. Through the backend (`BACKEND`): Box3D's own; a backend without
  queries returns none and the abstraction answers.

### 7.4 The reference backend's step

```mermaid
flowchart LR
    subgraph collide["collide (once per step)"]
        direction TB
        wake["edits woke bodies; impulses applied"] --> boxes["collider boxes into the broad phase<br/>(continuous bodies' stretched by their motion)"]
        boxes --> pairs["pairs: different bodies, one dynamic,<br/>not joined, not both at rest"]
        pairs --> manifolds["narrow phase in chunks of 32 pairs<br/>on the scheduler, merged in order"]
        manifolds --> cache["manifold cache: returning points<br/>get last step's impulses"]
    end
    subgraph islands_group["islands"]
        direction TB
        islands["union-find over contacts, joints, constraints"] --> wake_islands["an island wakes as a whole"]
    end
    subgraph sub_steps["each sub-step"]
        direction TB
        integrate["forces and gravity through the integrator"] --> move_points["contact points moved with their bodies"]
        move_points --> solve["Solver::solve: warm start, velocity iterations<br/>(joint rows, then contacts with friction),<br/>restitution, positions, non-linear Gauss–Seidel"]
    end
    subgraph results["results"]
        direction TB
        records["poses and velocities into the records,<br/>impulses into the cache"] --> joints["joints' forces averaged over the sub-steps,<br/>breaking"]
        joints --> sleep["islands asleep after the sleep time"]
        sleep --> events["contact BEGIN, HIT, END; trigger ENTER, STAY, EXIT"]
    end
    collide --> islands_group --> sub_steps --> results
```

The number of sub-steps is `SolverDescription::sub_steps` (4 by default). The solver colors joints and contacts by the dynamic bodies they move and runs a color of 128 or more on the task
scheduler, so any thread count gives the same bits. Runs of equality rows (a point, an orientation: up to six) are solved
as one system (Cholesky); joint rows have exact Jacobians (`joint_rows()`, public, checked against measured rates).

### 7.5 Collision: shapes, structures, pairs, manifolds

```mermaid
flowchart TB
    subgraph broad["broad phase"]
        direction TB
        structure["SpatialStructureConcept<br/>BVH, LooseTree (octree, quadtree), Bsp,<br/>UniformGrid, SweepAndPrune"] --> spatial_broad["SpatialBroadPhase#lt;Structure#gt;<br/>fat boxes, CollisionFilter, sorted pairs<br/>(same pairs for any thread count)"]
    end
    subgraph narrow_group["narrow phase"]
        direction TB
        dispatch["collide(ShapeInstance, ShapeInstance):<br/>compile-time dispatch per shape pair"] --> analytic["analytic: spheres, capsules, boxes;<br/>separating axes box–box, triangle–triangle"]
        dispatch --> gjk["GJK: distance and closest features"]
        gjk -->|overlapping| epa["EPA: penetration depth and normal"]
        gjk --> clipping["face clipping: up to 4 points"]
        epa --> clipping
        dispatch --> meshes["compounds and meshes: their leaves<br/>(one-sided triangles, active edges)"]
        meshes --> dispatch
    end
    spatial_broad -->|pairs| dispatch
    clipping --> manifold["ContactManifold<br/>normal from first to second, features"]
    analytic --> manifold
    manifold --> cache2["ManifoldCache<br/>features match last step's points"]
```

Shapes are a `std::variant` (sphere, capsule, cylinder, cone, box, hull, triangle, triangle mesh, height field,
compound); `make_shape()` makes one that colliders share. Hulls can be built at compile time (`convex_hull<V, F, I>()`:
quickhull in a constant expression into a `FixedHull`); meshes and compounds keep a static BVH of their parts. GJK and
EPA are robust to slivers, origins on a boundary and nearly coplanar points (found by random sweeps); a sliver is a
tetrahedron whose volume is within the rounding error of its corners, so a shallow overlap of a large shape (a body
resting on a 100 m floor) is no sliver. Every structure shows its nodes or cells (`nodes()`: `SpatialNode` boxes with
their depth and proxies), and a broad phase component lists them (`BroadPhase::structure_nodes()`): what the
sandbox's broad phase view draws (§9); the GPU backend's broad phase lists its two trees' nodes.

### 7.6 Soft bodies and their coupling with rigid bodies

```mermaid
flowchart LR
    rigid["the backend's step moves the rigid bodies<br/>(start pose to end pose); then<br/>XpbdSoftBodySolver, per soft body"] --> xpbd
    subgraph xpbd["XPBD, each sub-step"]
        direction TB
        predict["predict: velocities, gravity"] --> constraints["constraint colors: stretch, shear, bending,<br/>dihedral, volume (512 or more: on the scheduler)"]
        constraints --> tethers["tethers, pins (to the world or to bodies)"]
        tethers --> contacts["contacts with every shape kind, Coulomb friction<br/>(bodies interpolated through the step;<br/>dynamic bodies as proxies that move back)"]
        contacts --> self["self-collision (hashed grid)"]
        self --> velocities["velocities from the positions, damping"]
    end
    xpbd --> corrections["BodyCorrection per dynamic body:<br/>impulses and displacements"]
    corrections --> backend_corrections["SteppedWorldBackend::apply_soft_body_corrections()<br/>(Box3D: transforms and impulses; reference: its records)"]
```

The coupling is two-way on any backend: a rope holds a Box3D body up, a falling cloth pushes what it lands on with the
momentum it loses. Constraints of one color touch disjoint particles, so the result does not depend on the thread count.

### 7.7 Cameras

```mermaid
classDiagram
    direction LR
    class Camera {
        <<abstract>>
        +description() CameraDescription
        +set_pose(position, orientation)
        +set_projection(CameraProjection)
        +view_projection() Matrix4
        +inverse_view_projection() Matrix4
        +frustum() Frustum
        +look_at(target, up)
        +classify(Aabb or Sphere or Obb) FrustumIntersection
        +screen_to_world_ray(point, viewport) Ray
        +world_to_screen(point, viewport) optional Vector3
    }
    class StandardCamera {
        <<final>>
        recomputes the matrices and the frustum per change
    }
    class CameraController {
        <<abstract>>
        +update(Camera, CameraControllerInput)
    }
    Camera <|-- StandardCamera
    CameraController <|-- FreeFlyController
    CameraController <|-- FirstPersonController
    CameraController <|-- OrbitController
    CameraController ..> Camera : moves and turns
    note for Camera "the same math as constexpr functions:\nperspective_matrix, orthographic_matrix,\nview_matrix, look_at_orientation,\ncamera_frustum, screen_to_world_ray,\nworld_to_screen"
```

`ClipConventions` (depth range `[0, 1]` or `[-1, 1]`, reversed depth, +Y up or down) decide the projection matrix; one
depth formula covers finite and infinite far planes. The library code (`look_at()`, culling, screen rays) is non-virtual
on top of the virtual state, so a custom camera (off-axis stereo, jittered projections) overrides only the matrices.

### 7.8 Threads

| Thread | What it does |
|---|---|
| Any application thread | creates, changes and destroys objects (recorded under a mutex); queries and getters between steps |
| The thread that steps | `step()`, or `begin_step()` and `wait_step()`; publication happens in `wait_step()` |
| The world's thread (`asynchronous_stepping`) | runs the step begun by `begin_step()` |
| The task scheduler's threads | `parallel_for()` loops of the step (pairs, colors, soft-body constraints) and Box3D's tasks (`start()`/`finish()`); the caller takes part |

Two worlds share nothing (no global state) and step on two threads at once.

## 8. The GPU physics backend

`PhysicsBackendKind::GPU_XPBD` simulates a world with extended position-based dynamics in compute shaders of the graphics
library: every phase of a step runs on the GPU, and the CPU only turns edits into patches, records the step's command
buffers (each part submitted as soon as it is recorded), waits for them and reads the results back. It is a `SteppedWorldBackend` like Box3D and the reference backend, so its worlds
are `SteppedWorld`s: the same handles, edits, snapshots, threads and abstraction queries (§7.2, §7.3). It is the only part
of the physics library that depends on graphics, in a target of its own built with `GFX_PHYSICS_BACKEND_GPU_XPBD`. The
decisions behind it, its phases and what each built are in [gpu-xpbd-design.md](gpu-xpbd-design.md).

### 8.1 Target and modules

```mermaid
flowchart TB
    subgraph gpu_target["gfx::physics_gpu_xpbd"]
        direction TB
        entry["gfx.physics.gpu_xpbd<br/>capabilities(), to_string(), unavailable_reason(),<br/>create_physics_world(description, device, settings)"]
        exported["exported partitions<br/>:settings, :primitives (GpuPrimitives),<br/>:bvh (GpuBvh), :narrow_phase (GpuNarrowPhase)"]
        internal["internal partitions<br/>:probing, :resources (GpuPipelines, PhaseTimer),<br/>:solver (GpuConstraintSolver), :soft_bodies,<br/>:backend (GpuXpbdBackend, GpuBroadPhase)"]
        shaders["50 compute shaders<br/>(GLSL compiled to SPIR-V at build time, embedded)"]
    end
    entry --> internal
    internal --> exported
    internal --> shaders
    factory["gfx.physics.factory<br/>PhysicsBackendKind::GPU_XPBD:<br/>a device of its own"] -.->|imports| entry
    example["examples/physics"] --> factory
    sandbox["examples/physics_sandbox<br/>(its own device)"] --> entry
    internal --> physics_modules["gfx.physics.world, .interface,<br/>.shapes, .narrow_phase, .dynamics"]
    internal --> common["gfx.physics.gpu_common<br/>GpuArray, HostBuffer, PassTimer,<br/>GpuPipelineLibrary, GpuShapeTable"]
    internal --> water["gfx.water<br/>(§8.7)"]
    water --> common
    common --> graphics["gfx<br/>buffers, compute pipelines, dispatches,<br/>barriers, timeline semaphores, timestamps"]
    graphics --> vulkan["gfx.backends.vulkan"]
```

- **Two ways in**: the factory makes a Vulkan instance and a device on the most capable GPU that has what the backend needs;
  `gpu_xpbd::create_physics_world(description, device, settings)` uses the application's device (its first compute queue,
  else its graphics queue), so one GPU holds the frames and the physics. Nothing graphics leaves the backend: the physics
  interface names no graphics object.
- **Probing** (`:probing`): a compute queue, workgroups of 64 invocations, 16 KiB of shared memory, a 128 MiB storage-buffer
  range, the Vulkan memory model, the graphics library's core features and 192 free bindless storage buffers; every missing
  one is listed in one `BackendCapabilityError` with the value required and the value reported.
- **Variants**: the scans, reductions and sorts exist as two SPIR-V modules each, with subgroup arithmetic and with shared
  memory (a module declaring subgroup capabilities is invalid on a device without them), chosen at creation. Workgroup sizes,
  enumerations and limits reach every shader as specialization constants.
- **The building blocks are public**: `GpuPrimitives`, `GpuBvh` and `GpuNarrowPhase` record into the caller's command
  buffer, each tested against its CPU counterpart.

### 8.2 A world's objects

```mermaid
classDiagram
    direction TB
    class SteppedWorld {
        <<final>>
    }
    class SteppedWorldBackend {
        <<interface>>
    }
    class GpuXpbdBackend {
        CPU mirror of what the GPU returned
        colliders, joints, soft bodies by slot
        +apply(edits, pending) patches
        +simulate(seconds, pending)
        +ray_cast() and the other queries
    }
    class GpuConstraintSolver {
        contacts, joints, islands, colors,
        sleep, reports, triggers
    }
    class GpuSoftBodies {
        particles, static colors of
        soft constraints
    }
    class GpuBroadPhase {
        +structure_nodes() both trees read back
    }
    class StepTimer {
        timestamps between phases
    }
    class GpuPrimitives {
        scans, reductions, sorts, compactions
    }
    class GpuBvh {
        Karras tree: moving, static, triggers
    }
    class GpuNarrowPhase {
        shape table, manifolds, contact cache
    }
    class Device {
        <<interface>>
        the factory's own or the application's
    }
    SteppedWorld *-- SteppedWorldBackend
    SteppedWorldBackend <|.. GpuXpbdBackend
    GpuXpbdBackend *-- GpuConstraintSolver
    GpuXpbdBackend *-- GpuSoftBodies
    GpuXpbdBackend *-- GpuBroadPhase
    GpuXpbdBackend *-- StepTimer
    GpuConstraintSolver *-- GpuPrimitives
    GpuConstraintSolver *-- "3" GpuBvh
    GpuConstraintSolver *-- GpuNarrowPhase
    GpuXpbdBackend ..> Device : buffers, pipelines, one command buffer
```

Each array lives in a storage buffer of its own (structure of arrays), registered in the device's bindless table and named
in push constants, so no descriptor set changes between passes. Arrays sized by what the CPU knows (bodies, colliders,
joints, particles) grow with it; those sized by what only the GPU finds (pairs, manifolds, colors) keep last step's counts
with headroom. Replaced buffers go to the device's `Deleter`, so the GPU never sees a freed buffer.

### 8.3 A step

```mermaid
sequenceDiagram
    participant T as stepping thread
    participant B as GpuXpbdBackend
    participant G as GPU (compute queue)
    T->>B: apply(edits, pending)
    B->>B: edits into patches of bodies, colliders, joints, particles
    T->>B: simulate(seconds, pending)
    alt a world at rest, nothing edited (RESTING_STEPS)
        B->>B: no GPU work: the last step's results stand
    end
    B->>B: colliders, joints, soft bodies laid out after edits that change them (uploaded when their bytes changed)
    B->>G: command buffers, each part submitted as recorded: uploads, patches, backups, detection, substeps, results, readback copies
    G-->>B: timeline semaphore reaches the step
    B->>B: read the counts
    alt more pairs, manifolds or colors than the buffers held
        B->>G: the step again from its backed-up start, buffers grown
        G-->>B: timeline semaphore
    end
    B->>B: read back poses, velocities, particles, joint states
    B->>B: events from the reported contacts and trigger overlaps (sorted by handle)
    B-->>T: pending snapshot filled (the framework publishes it)
```

The CPU never waits inside the step and never reads a value back before the end: counts known only on the GPU (pairs,
contacts, colors) size indirect dispatches. When a buffer was too small, the counts say by how much and the step is replayed
from the copies made at its start, so results are never truncated (at most `GPU_XPBD_MAXIMUM_REPLAYS` times).

### 8.4 The step's passes

```mermaid
flowchart LR
    subgraph start_group["start"]
        direction TB
        uploads["uploads and patches<br/>(bodies, colliders, joints, particles)"] --> backups["backups of the step's start"]
        backups --> predict_boxes["collider poses, boxes grown<br/>by the step's motion"]
    end
    subgraph detection["detection (once)"]
        direction TB
        trees["moving tree built,<br/>static tree when it changed"] --> pairs["pairs within and between,<br/>kept within their reach"]
        pairs --> narrow["narrow phase: pieces, manifolds,<br/>merge, contact cache"]
        narrow --> prepare["contact constraints<br/>(anchors on cores, margins)"]
        prepare --> coloring["islands, wake,<br/>Jones–Plassmann colors"]
    end
    subgraph substeps["each substep"]
        direction TB
        integrate["integrate bodies, then particles"] --> iterations["position iterations: soft colors,<br/>then per color joints and contacts,<br/>overflow Jacobi with mass splitting"]
        iterations --> velocities["velocities from displacements,<br/>velocity pass: friction, restitution"]
    end
    subgraph results_group["results"]
        direction TB
        forces["joint forces, breaking"] --> sleep_pass["sleep"]
        sleep_pass --> reports["touching contacts reported,<br/>triggers overlapped"]
        reports --> copies["copies into readback buffers"]
    end
    start_group --> detection --> substeps --> results_group
```

Each pass is one or a few compute dispatches (indirect when the GPU counted their work), each followed by the barrier its
outputs need; inside a substep, each iteration takes a few dispatches per color. Joints and contacts of
one color touch disjoint bodies, so they are projected in parallel (Gauss–Seidel between colors); constraints left without
a color, or every constraint in `GpuSolverMode::JACOBI`, correct from the same positions and each body gathers its
corrections in a fixed order, divided among the joints and touching contacts it takes part in (mass splitting).

### 8.5 The Karras tree

```mermaid
flowchart TB
    boxes["collider boxes (particles: spheres)"] --> bounds["reduce: the boxes' bounds"]
    bounds --> morton["30-bit Morton codes of the centers"]
    morton --> sort["stable radix sort (code, index)"]
    sort --> hierarchy["hierarchy: one invocation per internal node,<br/>range and split from common prefixes (Karras 2012)"]
    hierarchy --> climb["bounds climbed from the leaves:<br/>the second to arrive joins and climbs<br/>(atomic counters, acquire and release)"]
    climb --> treelets["treelet rounds (optional, Karras and Aila 2013):<br/>7 leaves restructured by dynamic programming"]
    treelets --> wide["four-wide nodes for traversal (default)"]
    wide --> users["pairs: count, scan, write<br/>rays, queries, structure_nodes()"]
```

The same tree is built for the moving colliders every step, for the static colliders when one of them changes, and for the
triggers at the step's end. Unions of boxes are exact and the SAH costs are evaluated in one order (`precise`), so the GPU's
tree equals the CPU reference of the same algorithm bit for bit. The narrow phase is the CPU's ported operation by operation
(analytic pairs, GJK, EPA, clipping, meshes and height fields through the CPU's static BVH uploaded and walked in its order,
active edges, compounds), and its manifolds are compared with the CPU's on random poses of every pair of shape kinds.

### 8.6 Determinism, queries and tests

- **Determinism**: identical edits, descriptions and step durations give the same bits on the same device, driver and
  variants: no floating-point atomics; every parallel output goes to a slot given by a scan or a stable sort, never an
  atomic append; colors come from priorities hashed from stable keys; gathers run in a fixed order. Tests step every scene
  twice (and on four threads) and compare bytes.
- **Events**: contacts are reported touching on the GPU (pushed in a substep, or within the slop at the start); the CPU
  merges them with last step's into BEGIN, HIT and END, carries over pairs of resting bodies without GPU work, and turns the
  trigger overlaps found at the step's end into ENTER, STAY and EXIT.
- **Queries** (`QueryEngine::BACKEND`): one at a time under the world's query lock, on a command buffer of their own: the
  trees walked, the pieces of each shape tested in one pass with one call site of the distance (several made the NVIDIA
  driver lose the device), the nearest picked on the CPU (ties to the smaller handle). One submission and its wait make a
  query cost about 0.14 ms on an RTX 5060 against 0.001 ms for the abstraction's; what a query cannot hold, or a query
  before the first step, the abstraction answers.

| Suite | What it checks |
|---|---|
| `gfx_physics_gpu_xpbd_tests` | on each GPU, in both variants or both solver modes, with the validation layers: probing and refusals; scans, reductions and sorts against `std::stable_sort` and serial scans; trees equal to the CPU reference bit for bit, pairs equal to brute force; manifolds against the CPU's `collide()`; stacks, friction, restitution, sleep, joints of every kind, ropes, cloths, volumes, self-collision, events, triggers, queries against the abstraction's; the same bits twice; timings (measurement tests) |
| `gfx_physics_conformance_tests` | 27 scenarios on every simulating backend — Box3D, the reference backend, the GPU backend on each GPU with its optional features and in its portable configuration — with each backend's refusals required to name their capability |
| `PhysicsExample.GPU_XPBD`, `PhysicsSandbox.GPU_XPBD` | the physics example through the factory, the sandbox's script on the sandbox's own device (§9.4) |
| `gfx_water_tests` | the water library on its own (§8.7), with no physics backend linked: `WaterSimulation` on each GPU, on compute and graphics queues, the bodies in it; what is refused |
| `gfx_water_physics_tests` | waters in physics worlds (§8.7): the same scenes in Box3D's, the reference backend's and the GPU's, on each GPU |
| `FluidConformanceTest` | what a fluid does and is told (`PhysicsWorld::add_fluid()`), on every backend, with fluids written on the CPU |
| `gfx_water_renderer_tests` | the water's drawing on its own (§8.7): offscreen pictures on each GPU, with no window, physics world or scene renderer |
| `GpuXpbdWater*Test`, `WaterExample.{SDL3,GLFW}` | the water in the backend's worlds (§8.7), and the same bits as on its own: against analytic dam breaks, uniform flow and weir formulas; at rest to the bit; seams, obstacles, bodies, views; a minute of a river full of bodies; the water example's script |

### 8.7 Water

`gfx::water` (module `gfx.water`) simulates **waters**: rivers and lakes as depth-averaged shallow water on square tiles of cells,
advanced by compute passes. It is a library of its own: it depends on the graphics library's interfaces, whatever the backend, on
the physics library's shapes and world interface, and on no physics backend. Two things step it, and give the same bits: a
**`WaterSimulation`**, on a device's queue, with what stands and floats in the water given by the application; and a **world of the
GPU physics backend**, inside its substeps. **`WorldWaters`** (`gfx.water.physics`) is what an application uses in a physics world
of any backend: static bodies stand in its waters, dynamic ones float, drift or sink. The decisions, the equations and what
each phase built and measured are in [water-design.md](water-design.md) (the split: its §F; bodies of any world: its §G).

```mermaid
classDiagram
    direction LR
    class WaterHost {
        <<interface>>
        +create_water(description)
        +step_signal()
        +wait_before_next_step()
    }
    class WorldWaters {
        the waters of a world of any backend
        its own, or a fluid of it
    }
    class Fluid {
        <<interface, gfx.physics>>
        +act(step, loads)
    }
    class GpuXpbdBackend {
        steps its waters with its bodies
    }
    class WaterSimulation {
        steps waters on their own
        +create_water(description)
        +add_obstacle() move_obstacle()
        +add_body() move_body() body_load()
        +step(seconds)
    }
    class Water {
        the application's: RAII
        +set_bathymetry() fill() add_region() add_boundary()
        +statistics() bodies() request_samples()
        +set_rendering() render_data()
        +set_debug_view() debug_data() debug_lines()
    }
    class WaterSolver {
        edits, tiles, bodies and passes of a step
        +begin_step(surroundings)
        +record_begin(bodies' arrays) record_substep() record_end()
        +accept_step() complete_step()
    }
    class WaterQuadtree {
        tiles by level, 2 to 1 balance
        splits, joins, fronts, drops
    }
    class WaterViews {
        two copies of what is drawn
        heatmap, lines, query batch
    }
    WaterHost <|.. WorldWaters
    WaterHost <|.. WaterSimulation
    WaterHost <|.. GpuXpbdBackend : GpuWorldServices
    WorldWaters ..> GpuXpbdBackend : in a GPU world
    WorldWaters *-- Fluid : in any other
    Fluid *-- WaterSimulation
    GpuXpbdBackend o-- "0..n" WaterSolver : shared
    WaterSimulation o-- "0..n" WaterSolver : shared
    Water o-- WaterSolver : shared
    WaterSolver *-- WaterQuadtree
    WaterSolver *-- WaterViews
```

The application's `Water` and what steps it share a `WaterSolver`: edits recorded on the first become uploads and passes of the
next step. Whoever steps it says what is around (`WaterSurroundings`: the convex pieces of what stands or floats in it, the ways of
what moves) and where the bodies' arrays are on the GPU (`WaterBodyArrays`; none without bodies). Each tile is 32 × 32 cells with two ghosts around them, planes of a few storage buffers; its level doubles the cells' size.
The **tree of tiles lives on the CPU**, changed once a step from the summaries of the last one (the step's readback carries
them anyway): tiles where the water ends, around obstacles and ahead of moving bodies are fine, the middle of a lake is coarse,
dry ground has none.

```mermaid
flowchart TB
    subgraph cpu [the CPU, before the step is recorded]
        direction LR
        summaries[the last step's summaries] --> tree[tiles split, joined, started, dropped]
        bodies[the bodies' boxes, ahead of them] --> tree
        tree --> lists[obstacles and bodies over each tile; updates planned from the CFL number]
    end
    subgraph start [once a step]
        direction LR
        beds[new tiles: bed, water of the tile they come from] --> raise[obstacles raise the bed, or narrow the way]
        raise --> fills[fills, marks of regions and boundaries]
    end
    subgraph substep [each substep of the world]
        direction TB
        couple[bodies: surface around them, submerged volume, lift, drag; the room they take of the cells]
        couple --> updates
        subgraph updates [k times]
            direction LR
            ghosts[ghosts] --> seams[fluxes through the seams of levels] --> update[cells: fluxes, slopes of the bed, friction, wind, weirs]
        end
        updates --> xpbd[the bodies: XPBD in a GPU world, water_carry in a WaterSimulation]
    end
    subgraph close [once a step]
        direction LR
        summary[summaries: volume, speed, CFL number] --> shown[vertices, curtains, heatmap, lines, samples: only what is asked for]
    end
    cpu --> start --> substep --> close
    close -->|CFL number above 0.9: the step again with more updates| substep
```

- **The scheme**: a finite-volume update of depth and momentum, second order in space (limited slopes of the surface and the
  velocities, not of the depth) and in time (Hancock), HLL fluxes less the hydrostatic pressure of one side, beds in steps of
  2⁻¹² m. Water at rest stays at rest **to the last bit** over any bed, at any mix of levels, around obstacles, regions and weirs.
  Where two levels meet, the coarse tile takes the sum of the fine tile's fluxes, so no water is made or lost (a few 1e-8 of the volume, the
  rest of the rounding kept beside each depth).
- **What stands in it** is classified by size against the cells: rocks and piers raise the bed, posts narrower than a cell narrow
  the way and drag, a bridge above the water does nothing until the water reaches it. The ground is baked from the world's own
  colliders (`bake_bathymetry()`), so what bodies land on and what the water runs over agree.
- **Bodies and water act on each other**: a body takes room from the cells under it (they rise, and what must leave, leaves), gets
  the weight of what it displaces, across the surface's slope, its drag facet by facet and the push of the waves it makes; the
  water takes the opposite of the drag. The forces enter `xpbd_integrate` with the others; the contact
  and joint solver takes a body in water as heavier by the water that moves with it.
- **Bodies simulated on the CPU** float the same way (the second diagram below). Every `PhysicsWorld` takes a **`Fluid`**
  (`add_fluid()`): `SteppedWorld` calls it in each step, once the edits are in the records and before the backend gets them, and its
  forces follow as edits, which every backend applies already; the mass of water that moves with a body too: the body is heavier by it
  for the step, so that a load presses on a raft as it should. `WorldWaters`' fluid gives a `WaterSimulation` the bodies, their
  forces and what their contacts did in the last two steps (`SteppedWorld` measures it),
  steps it, waits for the GPU and returns the loads. Between the substeps a pass (`water_carry.comp`) moves the bodies as free
  ones, so the push of a light body is found again as it rises, and the engine is given its mean over the step.
- **What is still costs nothing**: a tile whose water, and that of the tiles around it, has been slower than 1 mm/s for half a
  second, with no body, edit, boundary or changed obstacle in it, leaves the list the updates run over; a wave wakes the tiles
  around the one it runs in before it reaches them. Ripples may fade over a distance (divergence damping, the same share on
  every level: coarse tiles keep only the long swells), so that a lake comes to rest away from what stirs it.
- **Nothing shown changes the simulation**: the surface's vertices, the curtains of falling water, the 26 debug views and the
  samples are written after the step from its result, into two copies that take turns, only when asked for. A renderer reads
  them through `gfx/water/water.glsl`: the same buffers, no copy.
- **Its drawing is another library**, `gfx::water_renderer` (module `gfx.water.renderer`), which the simulation never depends on:
  `WaterRenderer` draws what a water shows as it is, in a pass of the application; `NearWater` draws it finely around a player, from
  what the water shows, what moves around (`NearWaterBody`: a name, a place, shapes) and the finished solids' color and depth. Neither
  knows of a scene, a physics world or a window.

```mermaid
sequenceDiagram
    participant A as application
    participant W as world (its thread)
    participant G as GPU
    A->>W: edits: levels, regions, boundaries, views
    A->>W: wait_before_next_step(the frame that reads the copy to be written)
    A->>W: begin_step()
    W->>G: the step with its water, copy n written, signal
    A->>A: render_data(): copy n - 1, as the last step left it
    A->>G: the frame: waits for the last step's signal, draws copy n - 1
    G-->>W: counts, summaries, bodies, samples
    W-->>A: wait_step(): statistics, bodies(), samples() published
```

```mermaid
sequenceDiagram
    participant W as SteppedWorld (any backend)
    participant F as WorldWaters' fluid
    participant S as WaterSimulation
    participant G as GPU
    participant B as the backend (CPU)
    W->>W: the edits, applied to the records
    W->>F: act(bodies, colliders, gravity)
    F->>S: move_body(), move_obstacle(), step()
    S->>G: each substep: couple, move the water, carry the bodies
    G-->>S: force x time of each body
    S-->>F: body_load()
    F-->>W: forces, torques, added masses, wakes
    W->>B: apply(the edits, then these: heavier bodies)
    W->>B: simulate()
    W->>W: what contacts did, the bodies' own masses again
```

## 9. The physics sandbox: every library in one window

`examples/physics_sandbox` (`gfx_physics_sandbox`) shows a physics world being simulated and lets the user act on it:
the platform library gives the window and the input actions, the camera library the orbit and first-person cameras, the
physics library the world (Box3D, the reference backend or the GPU backend on the sandbox's device, stepped on its own
thread) and the debug drawing, the
graphics library draws the bodies with Vulkan, and the UI library draws the panel. It knows nothing the libraries do
not show: every scene, control and view goes through their public API. Its decisions and what each step built are in
[physics-sandbox-design.md](physics-sandbox-design.md).

### 9.1 Modules

```mermaid
flowchart TB
    subgraph sandbox_target["gfx_physics_sandbox"]
        direction TB
        main["physics_sandbox.cpp<br/>window, input schema, panel, frame loop,<br/>--script, --tour, --views, --capture"]
        controls["physics_sandbox.controls<br/>SimulationControl, DebugViews,<br/>ControlScript"]
        interaction["physics_sandbox.interaction<br/>FrameCommands, CameraRig,<br/>Interaction, Script"]
        presets["physics_sandbox.presets<br/>nine scenes, refusals noted"]
        scene["physics_sandbox.scene<br/>Scene: the world, its bodies, soft bodies,<br/>joints, triggers, the last two poses"]
        renderer["physics_sandbox.renderer<br/>SceneRenderer: meshes, surfaces,<br/>wireframe, lines"]
        generated["physics_sandbox.shaders, physics_sandbox.font<br/>(generated at build time)"]
    end
    main --> controls
    main --> presets
    controls --> interaction
    controls --> renderer
    interaction --> scene
    presets --> scene
    renderer --> generated
    main --> generated
    scene --> physics["gfx.physics<br/>worlds, debug drawing"]
    renderer --> physics
    interaction --> camera["gfx.camera<br/>cameras, controllers"]
    renderer --> graphics["gfx<br/>Vulkan through the interface"]
    main --> bridge["gfx.platform.graphics<br/>window, input, WindowSwapchain"]
    main --> ui["gfx.ui, gfx.ui.platform<br/>the panel and its renderer"]
```

- **`scene`** owns the world and what the sandbox made in it (`std::deque` of bodies with their colliders and colors,
  soft bodies with their drawn triangles, joints with their anchors in their bodies' frames, triggers with what is in
  them), keeps each body's last two completed poses and draws between them, and collects the events between frames.
- **`presets`** builds a scene into an empty `Scene` of any backend; what a backend refuses (a
  `BackendCapabilityError`) gets the nearest thing it has and a note. A change of scene or backend builds a new world:
  a world cannot move to another backend.
- **`interaction`** turns the mouse and keyboard, or a script, into the same `FrameCommands`: the camera rig and the
  picking, dragging (a spring-damper force at the grabbed point), shooting, spawning and removing.
- **`controls`** applies the simulation's settings to the world between steps (gravity, the solver, sleeping, the
  reference backend's broad phase and integrator), gathers the debug views' lines (bounding boxes, contacts, the broad
  phase's nodes, joints) and the bodies' islands, and scripts the controls for CTest.
- **`renderer`** draws what a frame lists: shapes as instanced meshes, soft bodies as surfaces, and lines.

### 9.2 A frame

```mermaid
sequenceDiagram
    participant M as main thread
    participant W as world thread
    participant G as GPU
    M->>M: events, the input frame, the panel's requests (a new scene between frames)
    M->>M: frame commands (mouse and keyboard, or the script), the camera
    M->>W: Scene.finish(): wait for the step begun last frame
    W-->>M: poses, particles, events
    M->>M: Interaction: ray casts, drags, shots, spawns, removals (recorded edits)
    M->>M: SimulationControl.apply(), DebugViews.capture()
    M->>W: Scene.advance(): begin the next step (paused: none, or exactly one)
    Note over W: the step runs while the frame is drawn
    M->>M: SceneRenderer: instances at interpolated poses, surfaces, lines, the panel
    M->>G: the scene pass (resolved), the UI pass, present
```

Queries answer only between steps (a query during a step returns STEP_IN_PROGRESS at once), so everything that reads
the world — picking, the views' contacts and nodes, the scripts' observations — runs after `finish()` and before
`advance()`. Steps are a fixed 1/60 s: `advance()` accumulates the frame's time (scaled in slow motion), runs the steps
due beyond one at once, begins one on the world's thread, and draws the bodies between their last two poses.

### 9.3 Drawing a world

```mermaid
flowchart TB
    subgraph once["once per shape"]
        direction TB
        shape["a collider's shape"] --> tessellate["tessellate()<br/>(gfx.physics.debug_draw)"]
        tessellate --> stored["device-local buffers every mesh shares:<br/>vertices (position, normal), indices<br/>(Uploader, through staging)"]
    end
    subgraph each_frame["each frame"]
        direction TB
        instances["instances: pose, color, flags<br/>(grid, highlight)"]
        surfaces["soft bodies: indices once,<br/>vertices and normals each frame"]
        lines["lines: joints, triggers, views,<br/>the drag spring"]
        transient["TransientBufferAllocator<br/>(the frame's region)"]
        instances --> transient
        surfaces --> transient
        lines --> transient
    end
    subgraph scene_pass["scene pass"]
        direction TB
        meshes["one instanced draw per mesh<br/>(4x MSAA, reversed depth;<br/>back faces culled, or two-sided)"]
        surface_draws["one draw per surface<br/>(two-sided)"]
        wireframe["the same again as lines<br/>(PolygonMode::LINE, biased depth)"]
        line_draw["the lines"]
        meshes --> surface_draws
        surface_draws --> wireframe
        wireframe --> line_draw
    end
    stored --> meshes
    transient --> meshes
    line_draw --> resolve["resolved into the swapchain image"]
    resolve --> ui_pass["UI pass (loads the image): the panel"]
    ui_pass --> present["present"]
```

The vertex shaders pull vertices and instances from bindless storage buffers (no vertex input, no descriptor set but
the bindless table): a mesh's vertices from the shared buffer, a surface's from the frame's. The UI draws in a second
pass because its pipeline has no depth format; the scene pass resolves into the swapchain image first.

### 9.4 Checked by CTest

| Run | What it checks |
|---|---|
| `PhysicsSandbox.SDL3` (Box3D), `PhysicsSandbox.GLFW` (the reference backend), `PhysicsSandbox.GPU_XPBD` (the GPU backend, first platform backend) | `--script --validation`: 620 frames driven by scripts through the same code as the mouse and keyboard — a grab and a drag, a shot that hits the pyramid, a spawn, a removal, a flight; then a pause, a single step, slow motion, a ball floating without gravity and falling with it, the solver's settings, the broad phase and the integrator replaced (refused by Box3D), every debug view, the islands — fifteen checks, and no message from the validation layers |
| `PhysicsSandbox.Tour` | `--tour --validation`: every preset on every physics backend, built in turn through the same rebuilding as the panel's, 90 frames each; every body and particle finite, above the floor, under 30 m/s |

The sandbox found three defects of the libraries this way, each fixed with a regression test: contact points that
turned with spinning spheres and hits resolved within one step (the reference backend), and shallow overlaps of a large
box taken for GJK slivers (bodies pushed through the floor).

## 10. The profiler and the physics benchmark

`gfx::profiler` times what any library does on the CPU, `gfx::profiler_graphics` adds what a GPU does, and the physics
benchmark used both to measure the GPU backend against Box3D while it was optimized. The measurements and each
optimization's effect are in [PERFORMANCE.md](PERFORMANCE.md); the decisions and each phase's record in
[profiler-performance-design.md](profiler-performance-design.md).

### 10.1 Targets and modules

```mermaid
flowchart TB
    subgraph profiler_target["gfx::profiler (core only)"]
        direction TB
        macros["include/gfx/profiler.hpp<br/>PROFILE_SCOPE, PROFILE_COUNTER, PROFILE_GPU_SCOPE, ...<br/>(nothing when GFX_PROFILER is off)"]
        profiler_module["gfx.profiler<br/>:site (ProfileSite, ProfileScope, record_*),<br/>:session (Profiler, sessions, frames),<br/>:gpu (GpuTimingSource), :trace, :report, :exporters"]
        profiler_state["internal :state<br/>ProfileRecord (32 bytes), RecordRing (SPSC),<br/>ThreadContext, SessionData"]
    end
    subgraph profiler_bridge["gfx::profiler_graphics"]
        gpu_timer["gfx.profiler.graphics<br/>GpuTimer: timestamps in query pools,<br/>read back frames later, calibrated clocks"]
    end
    macros --> profiler_module
    profiler_module --> profiler_state
    profiler_module --> core_modules["gfx.core"]
    profiler_module --> zstd_library["zstd (binary traces)"]
    gpu_timer --> profiler_module
    gpu_timer --> graphics_module["gfx<br/>QueryPool, calibrate_timestamps()"]
    physics_framework["gfx.physics.world, the Box3D and reference backends,<br/>the soft-body solver"] --> profiler_module
    gpu_backend["gfx.physics.gpu_xpbd<br/>PhaseTimer, PassTimer"] --> gpu_timer
    benchmark_program["gfx_physics_benchmark<br/>benchmarks/physics"] --> profiler_module
    comparison_program["gfx_physics_comparison, gfx_physics_sandbox<br/>(--trace)"] --> profiler_module
```

- **Any library may record**: the profiler depends on core only, so the physics, camera and UI libraries, which must not
  depend on graphics, use it; only GPU timing needs the bridge. Modules cannot export macros: the `PROFILE_*` macros live in
  one small header, and expand to `gfx.profiler`'s objects, or to nothing (arguments not evaluated) when `GFX_PROFILER` is off.
- **A recording costs about 50 ns a scope and 25 ns a counter** in an optimized build: a site's name, file and line are
  constants of the call site (`ProfileSite`), and a thread writes 32-byte records into a ring only it writes.

### 10.2 A frame recorded

```mermaid
sequenceDiagram
    participant A as a thread (any library)
    participant R as its ring (SPSC)
    participant P as Profiler
    participant T as GpuTimer
    participant G as GPU
    A->>P: begin_frame(session) (the frame's owner)
    A->>R: scope begun, counters, markers, scope ended (records)
    T->>G: timestamps around commands (query pool slots of this frame)
    A->>P: end_frame(session)
    P->>R: drain every thread's ring, in registration order
    P->>T: collect the scopes resolved since (a frame in flight later)
    T->>G: read the slots of a finished frame
    T-->>P: GPU scopes on the CPU's clock (calibrated, else estimated)
    P->>P: each GPU scope filed into the first frame ending after it began
    A->>P: finalize_session(session)
    P-->>A: Trace: frames, threads, GPU tracks, counters
```

A `Trace` exports to Chrome's JSON format (one track per thread and GPU queue) or a binary format (zstd on request), and
`make_report()` turns it into each stage's totals and percentiles, each frame's CPU and GPU time, their overlap and the GPU's
idle share. The canonical form of a trace (without times) is the same for the same work, so tests compare structures byte
for byte.

### 10.3 The benchmark and the comparison

```mermaid
flowchart LR
    subgraph benchmark_run["the benchmark"]
        direction TB
        scenes["7 scenes, one function each<br/>(scenes.cppm)"] --> worlds["a Box3D world (16 threads),<br/>a GPU world (its own device)"]
        worlds --> warm_up["100 steps of warm-up"]
        warm_up --> measured["1 000 steps through step(),<br/>one profiler frame each"]
        measured --> checks["quality check<br/>(stack, rods, cloth, rest)"]
        checks --> outputs["Chrome trace, report rows,<br/>benchmark_report.md"]
        outputs --> gate["baseline per machine:<br/>a median 5 % slower fails,<br/>measured again first"]
    end
    subgraph comparison_run["the comparison"]
        direction TB
        large["one large scene<br/>(large_scenes.cppm)"] --> two_worlds_built["built into two worlds"]
        two_worlds_built --> lockstep["each frame: the left world's step,<br/>then the right one's"]
        lockstep --> halves["each world drawn into its half,<br/>one camera"]
        halves --> panel["step times plotted,<br/>which is faster by how much"]
    end
    benchmark_run ~~~ comparison_run
```

The benchmark compares what an application gets: `step()`'s wall clock, both backends paying the framework, Box3D's own
time (`b3World_GetProfile`) reported beside it. The comparison (`examples/physics_sandbox/physics_comparison.cpp`) shows the
same thing on scenes in motion one can watch and act on; it shares the sandbox's renderer, scenes and camera rig, each
program compiling those modules itself. With `--single <backend>` it shows one world alone in the whole window, stepped in real
time — frames never wait for a step still running (`PhysicsWorld::is_step_finished()`), so they follow the display while the
panel gives the world's steps per second and share of real time (the VS Code configuration "gfx: Large scale at 60 FPS": a
pyramid of 12 529 boxes kept awake).

### 10.4 The optimizations in a GPU step

```mermaid
flowchart LR
    subgraph creation_stage["world creation"]
        shared_pipelines["SHARED_PIPELINES<br/>pipelines once per device,<br/>a cache file"]
    end
    subgraph begin_stage["step begins"]
        direction TB
        resting["RESTING_STEPS<br/>a world at rest: no GPU work"] --> layouts["INCREMENTAL_LAYOUTS<br/>layouts kept unless edited"]
    end
    subgraph detect_stage["detection"]
        direction TB
        reach["REACH_BOXES<br/>boxes grown by each<br/>collider's own reach"] --> refit["BVH_REFIT<br/>the moving tree refit<br/>for 30 steps"]
        refit --> swept["SWEPT_PAIRS<br/>each pair searched within<br/>its own motion"]
        swept --> hit_checked["HIT_CHECKED_CONTACTS<br/>far points kept only<br/>for a hit in the step"]
        hit_checked --> pushed_cache["PUSHED_CONTACT_CACHE<br/>the cache sorts only<br/>contacts that pushed"]
        pushed_cache --> reachable["REACHABLE_CONTACTS<br/>contacts that cannot meet<br/>in the step: no constraints"]
        reachable --> relative["RELATIVE_SPEED_COLORING<br/>contacts that cannot meet at<br/>their relative speed: Jacobi"]
        relative --> coloring_maxima["NODE_MAXIMA_COLORING<br/>rounds against the bodies'<br/>atomic maxima"]
    end
    subgraph substep_stage["substeps"]
        direction TB
        by_use["RECORDED_PASSES_BY_USE<br/>passes for the colors<br/>and rounds used"] --> new_colors["OVERFLOW_NEW_COLORS<br/>a new color's constraints<br/>join the Jacobi set"]
        new_colors --> chunks["CHUNKED_GATHER<br/>heavy bodies gathered<br/>in chunks"]
        chunks --> fusion["KERNEL_FUSION<br/>bodies' and particles'<br/>velocity updates together"]
    end
    subgraph result_stage["results"]
        compact["COMPACT_READBACK<br/>only the bodies that changed"]
    end
    parts["PARTIAL_SUBMISSIONS<br/>each part submitted<br/>as it is recorded"]
    creation_stage --> begin_stage --> detect_stage --> substep_stage --> result_stage
    detect_stage -.-> parts
    substep_stage -.-> parts
```

Each is a bit of `GpuOptimization` (`GpuXpbdDescription::optimizations`, all on by default; `NONE` is the backend before
them). Most give the same bits as the baseline (tests compare them); `REACH_BOXES` and `BVH_REFIT` find the same pairs in
another order, `RESTING_STEPS` gives the same bits for the same steps, `REACHABLE_CONTACTS` makes fewer constraints (the same
motion), `RELATIVE_SPEED_COLORING` and `OVERFLOW_NEW_COLORS` solve some constraints in the overflow set instead of a color of
their own (fewer colors and passes; the same motion within the solver's tolerance), `PUSHED_CONTACT_CACHE` keeps friction
anchors only from contacts that pushed, `SWEPT_PAIRS` searches a pair's mesh triangles and compound children within its own
bodies' motion (not the step's farthest motion of any body), and `HIT_CHECKED_CONTACTS` keeps the points kept for a pair's
motion alone only when conservative advancement finds the pieces meeting in the step (a fast body passing a corner is not
pushed). Beside the flags, the framework (lazy query tree with
fat leaves, parallel bounds and copies, swapped events, unmoved colliders' boxes kept, `gfx::SharedMutex` for the published
snapshot) and the GPU backend's CPU side (contacts sorted by 64-bit keys and converted in place, parallel readback of bodies
and joints, no denormal floats, each body's motion kept for the step's speculative margin, the first part submitted once the
broad phase is recorded) changed for every world.

## 11. The animation system

Skeletal animation on the CPU and the GPU, inverse kinematics, adaptive movement and ragdolls, over the graphics library and the
physics system without depending on either: the runtime reaches the GPU through `GpuSkinningConnection` and the world through
`GroundProbe`, and only the bridges link them. The decisions and each phase's record are in
[animation-design.md](animation-design.md); how to use it, tune active ragdolls and ship it, in
[animation-guide.md](animation-guide.md); the validation report in [animation-validation-report.md](animation-validation-report.md).

### 11.1 Targets and modules

```mermaid
flowchart LR
    subgraph runtime_target["gfx::animation"]
        direction TB
        runtime["gfx.animation.runtime<br/>skeletons, poses, clips, blending,<br/>events, skinning (SIMD)"]
        format["gfx.animation.format<br/>.gfxanim read in place"]
        graph_module["gfx.animation.graph<br/>graphs checked at compile time,<br/>state machines, inertialization"]
        system_module["gfx.animation.system<br/>library, characters, policy,<br/>AnimationSystem, CPU resolver"]
        ik_module["gfx.animation.inverse_kinematics<br/>two-bone, FABRIK, full body"]
        procedural_module["gfx.animation.procedural<br/>probes, feet, pelvis, stairs,<br/>balance, ragdoll blending"]
    end
    subgraph import_target["gfx::animation_import"]
        importers["gfx.animation.import<br/>cgltf, ufbx, assimp,<br/>asset compiler"]
    end
    subgraph gpu_target["gfx::animation_gpu"]
        gpu_module["gfx.animation.gpu<br/>GPU resolver, textures,<br/>skinning.comp"]
    end
    subgraph physics_target["gfx::animation_physics"]
        bridge_module["gfx.animation.physics<br/>PhysicsGroundProbe, ragdolls,<br/>active ragdolls"]
    end
    subgraph gpu_physics_target["gfx::animation_gpu_physics"]
        gpu_bridge["gfx.animation.gpu_physics<br/>GpuGroundProbes, GpuRagdollFeed,<br/>GpuActiveRagdoll"]
    end
    runtime_target ~~~ import_target
    system_module --> graph_module --> runtime
    system_module --> procedural_module --> ik_module --> runtime
    runtime --> format
    importers --> format
    gpu_module --> system_module
    gpu_module --> graphics_lib["gfx (graphics)"]
    bridge_module --> procedural_module
    bridge_module --> physics_lib["gfx.physics"]
    gpu_bridge --> gpu_module
    gpu_bridge --> bridge_module
    gpu_bridge --> gpu_xpbd["gfx.physics.gpu_xpbd"]
    runtime --> core_lib["gfx.core, gfx.profiler"]
```

- **Decoupled**: `gfx::animation` links core and the profiler only; the importers, the GPU resolver and the physics bridge are
  separate targets, and the build checks every target's imports and links (`AnimationDecoupling.*`).
- **Assets are read in place**: a `.gfxanim` file is checked once (in constant expressions too) and then read as spans of the
  runtime's own records — no parsing per frame, assets embeddable in a program by `gfx_add_animation_assets()`.

### 11.2 A frame

```mermaid
sequenceDiagram
    participant G as game thread
    participant S as AnimationSystem
    participant J as job threads
    participant W as physics world
    participant R as GPU resolver
    G->>S: parameters, world transforms, motion
    G->>S: run_probes(ground) (between steps)
    S->>W: rays and spheres (fresh requests only)
    G->>S: update(frame)
    S->>S: releases, choices (overrides, policy, budget), reloads
    S->>J: per character: graph, adaptive layers, palette, events
    J-->>S: poses, palettes or GPU submissions, events
    S-->>G: AnimationFrameReport (counts, problems)
    G->>W: ragdolls: follow(), RagdollSystem::before_step()
    G->>W: step
    G->>R: prepare() (uploads), record() (one compute pass)
```

The update is `noexcept` and allocates nothing after the warm-up; a character's work touches only its own state, so the same
bits come out on any number of threads, and events merge in character order.

### 11.3 Paths: where joints and vertices are computed

```mermaid
flowchart LR
    choice{"ExecutionChoice<br/>(override, policy, budget)"}
    choice -->|CPU_EVALUATION| graph_eval["graph: clips sampled,<br/>blended, state machines"]
    choice -->|TEXTURE_PLAYBACK| texture["heaviest clip handed to<br/>the GPU: bone texture row"]
    choice -->|PREVIOUS_POSE / SKIPPED| keep["times, events and root<br/>motion advance; pose kept"]
    graph_eval --> adapt["adaptive layers<br/>(feet, pelvis, balance, IK)"]
    adapt --> palette["model pose, palette"]
    palette -->|CPU| cpu_skin["skin_vertices()"]
    palette -->|GPU_COMPUTE| compute["skinning.comp:<br/>morphs + linear blend skinning"]
    palette -->|GPU_VERTEX| vertex["the application's<br/>vertex shaders"]
    texture --> compute
```

The compute pass maps workgroups of 256 vertices to characters, keeps each character's palette in shared memory and computes
in the CPU's order with `precise` arithmetic: positions equal the CPU's bit for bit on both test GPUs.

### 11.4 Ragdolls and active ragdolls

```mermaid
flowchart TB
    animated["animated pose"] --> follow["kinematic parts follow it<br/>(move_kinematic: projectiles hit them)"]
    hit["hit()"] --> activate["activate(): dynamic, with the<br/>animation's velocities"]
    activate --> controller
    subgraph controller["ActiveRagdollController (any thread), then apply() in order"]
        direction TB
        guards["guards: non-finite, speeds,<br/>separated joints → reset"]
        fall["fall: root tilt or height → limp"]
        muscles["muscles: stable PD on the pair's reduced<br/>inertia tensor + weight carried, ±τ"]
        assist["root assist: weight at the root +<br/>uniform field over the whole body"]
        guards --> fall --> muscles --> assist
    end
    controller --> world["physics step"]
    world --> read["read_pose()"]
    read --> blend["RagdollBlendController:<br/>animation ⇄ bodies, per-joint weights"]
    blend --> shown["shown pose"]
```

### 11.5 Checked by tests and runs

| What | How |
|---|---|
| Sampling, blending, skinning | against double-precision references; bit-identical pose sampling in any order |
| Graphs | every node kind; problems as compile errors (three compile-failure tests) |
| GPU resolver | positions bit for bit against the CPU on both GPUs, with validation layers |
| Import | glTF, FBX, OBJ, BVH, Collada; assimp against cgltf and ufbx on the same scenes; a mutation fuzzer |
| IK and adaptive layers | random targets, limits, uneven ground, slopes, stairs, balance, planted feet |
| Ragdolls | on Box3D and the reference backend: built at a pose, kinematic following, falls, hits, standing, staggers, random hits |
| Determinism | the same bits on 1 and 8 threads (system, ragdoll controllers) |
| Allocations | zero per frame after the warm-up (system, IK, adaptive layers, GPU recording) |
| The sample | `AnimationExample.{SDL3,GLFW}`: shots, falls, getting up, finite poses, ankles over the ground; the street on both animation paths |
| The GPU path | pose programs against the CPU's evaluation (every node kind, inertialization, IK); GPU-adapted against CPU-adapted characters; GPU-driven ragdolls against the CPU's code on one world; GPU muscles against `ActiveRagdollController` from the same states; random hits |

### 11.6 The animation on the GPU

The graphs' control (states, transitions, weights, events, root motion) stays on the CPU — microseconds per character, and what
the game reads. What follows it moves to the GPU resolver's evaluation pass for `GPU_EVALUATION` characters (the policy chooses
it when nothing reads the pose on the CPU): `AnimationGraphInstance::emit_program()` writes the graph's evaluation as a **pose
program** of 16-byte commands over pose registers (SAMPLE, BLEND, OVERRIDE, ADDITIVE, SNAPSHOT, INERTIALIZE, HISTORY), the system
appends the adaptive layers (ADAPT) and its IK chains (TWO_BONE, FABRIK, LOOK_AT), and the resolver adds the character's
ragdoll block. One workgroup per character runs the program joint by joint, its first invocation the chains, the adaptive layers,
the ragdoll's muscles and pose, then model space by depth levels and the palette — where the skinning pass and vertex shaders
read it. The GPU physics world answers the probes (its **query batch**) and drives and reports the ragdolls' bodies (its **body
feed**) between its steps, with no CPU work and no readback.

```mermaid
flowchart LR
    subgraph cpu_side["CPU, per character"]
        direction TB
        control["graph control:<br/>update_for_program()"]
        program["emit_program() + ADAPT<br/>+ IK chains + ragdoll block"]
        control --> program
    end
    subgraph evaluation["evaluation pass"]
        direction TB
        commands["commands per joint:<br/>sample, blend, inertialize"]
        first_lane["first invocation: IK, adaptive<br/>layers, muscles, ragdoll pose"]
        model["model space by depth,<br/>palette"]
        commands --> first_lane --> model
    end
    subgraph world["GPU XPBD world"]
        direction TB
        feed_in["body feed: targets,<br/>forces, clamps, resets"]
        step["step: substeps"]
        batch["query batch: probes"]
        feed_out["body feed: states"]
        feed_in --> step --> batch --> feed_out
    end
    cpu_side ~~~ evaluation
    program --> commands
    first_lane -->|"probe requests,<br/>feed entries"| feed_in
    batch -->|"probe results<br/>(next frame)"| first_lane
    feed_out -->|"bodies' states<br/>(next frame)"| first_lane
    model --> draw["skinning pass or<br/>vertex shaders"]
```

```mermaid
sequenceDiagram
    participant M as main thread
    participant S as AnimationSystem
    participant Q as graphics queue
    participant W as GPU XPBD world
    M->>W: wait_step() (step N−1)
    M->>S: update(): programs to the resolver
    M->>Q: the animation's submission (waits for step N−1's signal)
    M->>W: before_step(animation value), begin_step()
    W->>W: step N on its compute queue (waits for the animation's submission)
    M->>Q: the frame: bones or skinning, the scene (overlaps step N)
```

The step waits only for the animation's submission, so it runs while the frame is drawn; frame N reads the probe results and the
bodies' states step N−1 wrote. Each command follows the CPU's arithmetic with `precise`; the GPU's square roots, divisions and
transcendental functions are not correctly rounded, so results match the CPU's within measured tolerances (palettes within
about 1e-6) rather than bit for bit. The sample's street runs both paths (`--animation gpu|cpu`): the CPU's animation work falls by
65 to 85 % ([PERFORMANCE.md §6.5](PERFORMANCE.md)); the design and each phase are in [animation-gpu-design.md](animation-gpu-design.md).

## 12. The asset manager

One loading path for every kind of content: a typed handle requested by GUID, bytes read from cooked packs on an IO thread,
decoded on worker threads, uploaded through a GPU sink, published at the owning thread's pump — plus the three pillars built on
it: virtual textures, virtualized geometry and world streaming. The decisions and each phase's record are in
[asset-manager-design.md](asset-manager-design.md); the cooked formats in [asset-formats.md](asset-formats.md); moving a library
onto it in [asset-migration.md](asset-migration.md); the measurements in [PERFORMANCE.md](PERFORMANCE.md) §9–§12.

### 12.1 Targets and modules

```mermaid
flowchart LR
    subgraph runtime_target["gfx::assets"]
        direction TB
        core_module["gfx.assets.core<br/>AssetManager, handles and references,<br/>sources, GpuSink, residency"]
        storage_module["gfx.assets.storage<br/>.gfxpack, VirtualFilesystem,<br/>IO backends, PackAssetSource"]
        types_module["gfx.assets.types<br/>blob, shader, texture, mesh, audio,<br/>physics data, virtual texture,<br/>geometry, world"]
        providers["gfx.assets.virtual_texture,<br/>gfx.assets.geometry, gfx.assets.world<br/>providers and the streamer"]
        foundation["gfx.assets.foundation<br/>queues, counters, tasks, histograms"]
    end
    subgraph tools_target["gfx::asset_import (tools)"]
        import_module["gfx.assets.import<br/>importers, registry, cook,<br/>cache, cooker, hot reload"]
    end
    subgraph bridges["bridges"]
        graphics_bridge["gfx.assets.graphics<br/>GraphicsGpuSink"]
        physics_bridge["gfx.assets.physics<br/>PhysicsAsset, cell activator"]
        other_bridges["gfx.assets.animation, gfx.assets.ui"]
    end
    runtime_target ~~~ tools_target
    providers --> core_module --> storage_module
    core_module --> foundation
    types_module --> core_module
    import_module --> types_module
    graphics_bridge --> core_module
    graphics_bridge --> graphics_lib["gfx (graphics)"]
    physics_bridge --> providers
    physics_bridge --> physics_lib["gfx.physics"]
    other_bridges --> core_module
    core_module --> core_lib["gfx.core, gfx.profiler"]
```

- **Decoupled**: `gfx::assets` links core and the profiler only — no graphics, physics, animation or UI. The GPU is reached
  through the `GpuSink` interface (`GraphicsGpuSink` in the graphics bridge; `NullGpuSink` and `SimulatedGpuSink` in tests);
  the other libraries' content through bridges that each define an asset type. The build checks each target's imports
  (`AssetsDecoupling.*`), and a lint checks that no other library opens files itself (`AssetMigration.*`).
- **Cooking is a tool**: importers (stb_image, DirectXTex, KTX-Software, OpenEXR, glslang, cgltf + meshoptimizer + Draco,
  dr_libs, stb_vorbis, opusfile, TetGen files) run only in `gfx_asset_cooker`, `gfx_add_assets()` and the hot reloader; a
  program ships packs and the runtime reads them in place.

### 12.2 A request's path

```mermaid
stateDiagram-v2
    [*] --> QUEUED: request (deduplicated by the source entry's word)
    QUEUED --> READING: pump, by priority and deadline, within budgets
    READING --> DECODING: bytes read (IO thread), decode job (worker)
    DECODING --> UPLOADING: has a GPU part (after its hard dependencies)
    DECODING --> READY: no GPU part
    UPLOADING --> READY: staging copies, fence passed
    READING --> LOAD_FAILED: read failed
    DECODING --> LOAD_FAILED: decode or a hard dependency failed
    UPLOADING --> LOAD_FAILED: upload failed
    READY --> EVICTING: unreferenced, evicted (budget, shrink)
    EVICTING --> UNLOADED: reclaimed frames later
    QUEUED --> UNLOADED: cancelled (released before its job)
```

- **A handle is a slot and a generation**: resolving it is one load of the slot's hot word (1.7 ns); a stale handle finds
  another generation and the type's placeholder. References count; the slot's metadata is 119 bytes.
- **Everything is published at the owning thread's pump**: workers and the IO thread push completions to lock-free stacks;
  the pump files them, starts loads, uploads, retires, and records the stage latencies.
- **Reloads keep the handle**: `reload()` loads a hidden shadow slot through the same path and swaps it into the asset with
  one release store (`AssetHotReloader` cooks changed sources into patch packs and asks for the reloads).

### 12.3 The threads of a load

```mermaid
sequenceDiagram
    participant F as frame thread
    participant M as AssetManager
    participant I as IO thread
    participant W as worker threads
    participant G as GpuSink
    F->>M: request(guid) → reference
    F->>M: pump(frame)
    M->>I: dispatch: fetches (merged pack reads)
    I->>W: bytes ready: decode job
    W->>M: completion (lock-free stack)
    F->>M: pump(frame + 1)
    M->>G: upload: staging copies, submit
    F->>M: pump(frame + n)
    M->>F: READY (fence passed): get(reference)
```

The pump never waits: a decode job still running is finished at a later pump (`JobScheduler::try_finish`), an IO thread asleep
is woken, and budgets (CPU, GPU, IO bytes and uploads a frame) defer what does not fit.

### 12.4 Virtual textures and virtualized geometry

```mermaid
flowchart TB
    subgraph gpu["the GPU, each frame"]
        direction LR
        draw["shaders: gfx/assets/virtual_texture.glsl,<br/>gfx/assets/geometry.glsl"]
        feedback["feedback buffers:<br/>tiles and pages wanted"]
        draw --> feedback
    end
    subgraph cpu["the providers, each frame"]
        direction LR
        readback["VirtualTextureFeedbackReadback<br/>(frames in flight later)"]
        provider["VirtualTextureProvider,<br/>GeometryPageProvider"]
        loads["loads on jobs:<br/>positional reads of the pack"]
        readback --> provider --> loads
    end
    feedback --> readback
    loads --> pools["atlas pools / page slots<br/>(uploads through the GpuSink)"]
    provider --> tables["page table: one copy<br/>per frame in flight"]
    pools --> draw
    tables --> draw
    governor["ResidencyGovernor<br/>(pressure: evict, bias)"] --> provider
```

- **Never a hole**: a virtual texture's coarsest levels (its tail) are pinned, and a tile not resident reads its finest
  resident ancestor; a geometry's root pages are pinned, every page-table copy is closed under dependencies (a page is
  marked valid only after the pages it depends on), and the cut rule — a cluster drawn when its group is not coarse enough
  and its refined group is, or is not resident — gives a watertight surface for any view and any residency.
- **Records are described once**: the GPU records of geometry are C++ layouts from which the build generates the GLSL
  (`gfx_asset_shader_records`); the CPU's decisions are bit-identical to the shaders'.

### 12.5 Worlds: cooked into cells, streamed around sources

```mermaid
flowchart LR
    subgraph cook["cooking (gfx::asset_import)"]
        direction TB
        scene["scene + sidecar<br/>(scene.world)"]
        cells["cells along a Hilbert curve:<br/>manifests, own and shared assets"]
        pack[".gfxpack: each cell's assets<br/>in one run"]
        scene --> cells --> pack
    end
    subgraph run["streaming (gfx::assets)"]
        direction TB
        sources["streaming sources<br/>(position, velocity, view)"]
        policy["policy: wanted, kept, critical,<br/>keys by distance and prediction"]
        states["cell states: REQUESTED → LOADING<br/>→ LOADED → ACTIVE → DEACTIVATING"]
        activators["CellActivators, time-sliced<br/>(drawing, PhysicsCellActivator)"]
        sources --> policy --> states --> activators
    end
    cook ~~~ run
    pack --> states
```

- **Positions are cells and offsets** (`WorldPosition`: 64-bit cells, a float within the cell): a world can be larger than a
  float can place; physics and drawing work relative to an origin (`PhysicsCellActivator::rebase()`).
- **No cell entered before it is active**, at every speed of the macro runs: wanted cells load ahead of the sources
  (prediction by velocity), activation has a per-frame budget (1 ms, predicted unit by unit), and a fast travel blocks only on
  its minimal set of cells.

### 12.6 Checked by tests, gates and runs

| What | Where |
|---|---|
| handles, states, deduplication, cancellation, dependencies, budgets, eviction, reloads, 16-thread stress, shutdown under load, 0 allocations | `gfx_assets_tests`, `gfx_assets_allocation_tests` |
| packs, paths, IO backends, damaged and fuzzed input | storage tests, `gfx_assets_fuzz_tests` |
| importers' conformance, cooking determinism, caches, hot reload, licenses | `gfx_asset_import_tests`, `LicenseAudit.*` |
| uploads, virtual-texture sampling and geometry traversal on both GPUs | `gfx_assets_graphics_tests`, `gfx_virtual_texture_gpu_tests`, `gfx_geometry_gpu_tests` |
| watertight geometry for random views and residencies, no missing tile | `GeometryCookTest`, `VirtualTextureProviderTest` |
| world streaming at 2–120 m/s and fast travels: no early entry, no stall, no frame allocation | `WorldStreamerTest`, `WorldSimulation.Smoke` / `.Gate` |
| a simulated hour: no memory growth, no hitch, steady latencies | `WorldSimulation.SoakSmoke` / `.Soak` |
| micro benchmarks against this machine's baseline (5 %) and the design's targets | `AssetBenchmark.Gate` |
| the examples, scripted on both GPUs with validation | `AssetBasicsExample`, `VirtualTextureExample`, `VirtualGeometryExample`, `WorldStreamingExample`, `VirtualWorldExample`, `OpenWorldExample` |

## 13. Build and tests

```mermaid
flowchart TB
    presets["CMakePresets.json<br/>debug / release / profile (Ninja, MSYS2 GCC 16)"] --> configure["CMakeLists.txt<br/>options GFX_BACKEND_*, GFX_PLATFORM_BACKEND_*,<br/>GFX_BUILD_PLATFORM, GFX_BUILD_UI, GFX_BUILD_UI_ATLAS_TOOLS,<br/>GFX_BUILD_PHYSICS, GFX_PHYSICS_BACKEND_BOX3D,<br/>GFX_PHYSICS_BACKEND_GPU_XPBD, GFX_PROFILER,<br/>GFX_BUILD_ANIMATION*, GFX_BUILD_ASSETS*,<br/>GFX_SIMD_INSTRUCTION_SET, GFX_BUILD_EXAMPLES,<br/>GFX_BUILD_BENCHMARKS, GFX_BUILD_TESTS"]
    configure --> modules["cmake/: import std gate, toolchain checks,<br/>project options and toolchain workarounds,<br/>dependencies (find_package, else FetchContent),<br/>gfx_add_shaders(), gfx_add_ui_atlas(), gfx_require_decoupled(),<br/>test helpers"]
    modules --> targets["gfx_core, gfx, gfx_platform, gfx_platform_graphics,<br/>gfx_ui, gfx_ui_platform, gfx_ui_atlas_tools,<br/>gfx_ui_atlas_builder, gfx_physics_common, gfx_camera,<br/>gfx_physics_components, gfx_physics,<br/>gfx_physics_gpu_xpbd, gfx_profiler, gfx_profiler_graphics,<br/>gfx_animation and its bridges, gfx_assets and its bridges,<br/>gfx_asset_import, examples, benchmarks, tests"]
    targets --> ctest["CTest: one test per GoogleTest case<br/>(POST_BUILD discovery), compilation-failure tests,<br/>naming check, decoupling checks, compile-out check,<br/>atlas tool runs, example and benchmark runs"]
```

| Suite | What it covers |
|---|---|
| `tests/toolchain` | C++23 and `import std` conformance; **defect detectors** that pass while a GCC 16 / MinGW defect exists (each workaround stays only as long as its defect) |
| `tests/core` | enumeration machinery, errors, handles, identifiers, native window handles, the math, the shared mutex (and how fast it is), slot tables |
| `tests/profiler` | recording on many threads, sessions and frames, traces exported and read back (Chrome JSON, binary, zstd), reports, the same structure for the same work, the overhead per scope and counter (optimized builds), the macros compiled out (object files with and without them compared), the GPU timer on every GPU (scopes inside their submissions, calibrated clocks) |
| `tests/graphics/*` | enumerations, errors, handles, the interfaces through a fake backend, shader layouts and validation, shader tools; `vulkan`: the Vulkan backend on every GPU of the machine with the validation layers (any message fails a test) |
| `tests/platform` | the platform library through a fake platform: events, windows, the pump, watchers, threads, the input system (schemas, contexts, players, triggers, rebinding, saved bindings, `EventChannel`) |
| `tests/platform/backends` | the contract every platform backend honors (one parameterized suite run on SDL3 and GLFW, real windows), then SDL3 (injected events, virtual gamepads) and GLFW (Win32 messages) |
| `tests/platform_graphics` | presentation to visible windows on every platform backend and GPU: cleared frames read back, the UI renderer drawing into the window (with the UI library), resize, minimize, frame latency, unsupported settings |
| `tests/ui` | the atlas tools (every font format, decoder, generator and packer; reproducible bytes; the command-line tool), embedded atlases, text layout (bidi, fallbacks, shaping, breaking, the cache), the text editor, draw lists, the renderer on every GPU (shapes and text read back, text compared with the field evaluated on the CPU), the context under synthetic input (windows, widgets, tables, docking and layouts, navigation, shortcuts, the accessibility tree; drawn on every GPU), allocation counts (`operator new` replaced: none after the first frames), the platform adapter, a UI in visible windows, a UI Automation client reading the tree through AccessKit |
| `tests/physics` | the primitives at compile time and against references, SIMD batches against the scalar code, shapes and shape queries against exact answers, GJK/EPA under random sweeps, spatial structures and broad phases against brute force, the cameras, debug drawing (meshes closed and on the surface, volumes converging), the structures' nodes covering their proxies, the world framework on a recording backend (edits in order, snapshots, the reader handshake, the error contract of every interface), integrators against analytic orbits, soft bodies with known outcomes, Box3D, the reference backend (its components replaced, its exact fall, user constraints), the GPU backend on every GPU (§8.6), the conformance suite (27 scenarios — stacks, pendulum periods, joints, friction, restitution, continuous bodies, events, triggers, queries, soft bodies, the same bits on one and four threads — on every simulating backend); the decoupling checks (link closures and imports) |
| `tests/animation` | skeletons, clips, blending, events, skinning, graphs checked at compile time, the system on many threads (the same bits on one and eight), inverse kinematics, adaptive movement, ragdolls and active ragdolls on every physics backend, the importers on the same scenes through cgltf, ufbx and assimp, the `.gfxanim` format under damage and a fuzzer, the GPU resolver on every GPU (skinning bit-exact with the CPU, textures, pose evaluation, IK, adaptive movement and ragdolls on the GPU), allocation counts (§11.5) |
| `tests/assets` | the asset manager (handles, states, deduplication, cancellation, dependencies, budgets, eviction, reloads, 16-thread stress, shutdown under load, allocation counts), packs and the virtual filesystem under damage and a fuzzer, the importers' conformance and the cooker's determinism, the derived-data cache, hot reload, the license audit and the bill of materials, uploads, virtual-texture sampling and geometry traversal on every GPU, watertight geometry cuts, world streaming at every speed, the file-read lint (§12.6) |
| `tests/compilation` | code that must not compile (handle kinds that do not mix, draws on compute recorders, invalid input schemas, UI misuse such as sliders over booleans, ...) and a check that no enumerator collides with a platform macro |
| `HeadlessExample.*` | the headless example on physical devices 0 and 1 with the validation layers: 16 frames of generations and the picture, every cell and pixel as the CPU computes them (§3.5; a missing device is skipped, label `example`) |
| `WindowedExample.*` | the windowed example, 120 frames on each platform backend with the validation layers (label `example`) |
| `PhysicsExample.*` | the physics example on Box3D, on the reference backend and on the GPU backend: four seconds of the scene on four threads, every check passing (label `example`) |
| `PhysicsSandbox.*` | the physics sandbox's scripted runs, one with each physics backend, and its tour of every preset on every physics backend, with the validation layers (§9.4, label `example`) |
| `PhysicsComparison.*` | the physics comparison on a small pile, 120 frames with Box3D and the GPU backend side by side, and the GPU backend's world alone (`--single`) on a small pyramid in real time, with the validation layers (label `example`) |
| `PhysicsBenchmark.*` | a smoke run of the physics benchmark at 1 % of its scenes (label `example`); the whole benchmark only with `GFX_RUN_BENCHMARKS=1` (label `benchmark`) |
| `AnimationExample.*` | the animation example's park on Box3D and the reference backend, and its street at 240 steps a second with the animation on the CPU and on the GPU, scripted, with the validation layers (label `example`) |
| `Asset*Example.*`, `Virtual*Example.*`, `WorldStreamingExample.*`, `OpenWorldExample.*` | the six asset-manager examples, scripted on physical devices 0 and 1 with the validation layers (label `example`) |
| `WorldSimulation.*`, `AssetBenchmark.*` | the world simulation's smoke runs (scenarios and a two-minute soak) and the micro benchmarks' smoke runs (label `example`); the gates — the micro benchmarks against this machine's baseline, the world simulation against the targets, the hour soak — only with `GFX_RUN_BENCHMARKS=1` (label `benchmark`) |
| `UiEditorExample.*` | the UI editor example on each platform backend with the validation layers: five cycles of a synthetic mouse sweep at a fixed time step, no allocation in the UI's frames and its renderer in the last two (label `example`) |

Toolchain workarounds the build applies (each with a detector test): `--allow-multiple-definition`
for template static locals `import std` emits twice; `<windows.h>`, glfw3native.h, nlohmann/json and
Vulkan platform headers in plain translation units; handle-table lookups only in implementation units;
brace-initialized members of classes declared in partitions; `STBI_NO_STDIO` before stb_image; no
capturing lambdas in in-class constructors of classes declared across partitions; FreeType, msdfgen and
AccessKit behind std-free headers; no block-scope using-declarations of another module's enumerations in
`consteval` functions of module interfaces; every physics handle explicitly instantiated once, in the module
that declares its tag; and, for CMake 4.4.0-rc2, a link job pool per test directory (test discovery scripts
that name no target shared one listing file) and test lists emptied before each discovery (on Windows,
`file(REMOVE)` of a file another process holds open fails silently, and the discovery appended its tests to the
old list); `gfx::SharedMutex` instead of `std::shared_mutex`, which takes about 900 ns to lock on MinGW. Details are in
`.claude/CLAUDE.md` §6.
