# gfx assets: asset manager, cooker, virtual textures, virtualized geometry and world streaming — architecture, decisions and plan

Status: **answers given 2026-11-30: every question of §14 as recommended** ("Answer them as recommended. Consider
everything referencing the gfx engine": every reference of the prompt to the engine — `ren`, its renderer, its modules — is
read as gfx). Phases are validated one by one (Q1). **AM0 accepted with its 6 deviations (2026-11-30).** The user then asked
(2026-11-30) to assume everything as recommended, commit and push after each phase and go on without waiting for feedback:
AM1 (storage), AM2 (pipeline and residency) and AM3 (graphics bridge) are built and committed that way, their deviations
listed in their "as built" sections.

The request (prompt file "Asset Manager: Production Implementation Prompt", 2026-11-28, sixteen sections): a production asset
management system that is the single path by which every module loads, caches, streams and releases data, with three pillars
in priority order — (1) virtual textures (sparse, tile-streamed, up to 256k × 256k texels, driven by GPU feedback), (2)
virtualized geometry (meshlet clusters in a LOD DAG streamed in pages, no seams, holes or popping, the previous LOD kept on
failure), (3) world streaming (cells, predictive prefetch, bounded per-frame cost, large-world coordinates) — and every other
asset type (textures, meshes, audio, materials, shaders, physics data, blobs) on the same core; an offline cooker whose
importers are glue over permissively licensed libraries; residency under hard budgets; measured performance (micro benchmarks,
a `worldsim` harness, `PERFORMANCE.md`); robustness under concurrency and hostile input.

The prompt was written for another code base: an OpenGL 4.5 renderer called `ren`, plain C++20 without exceptions, headers
under `include/am/`, Linux first. This document maps it onto gfx as it is (§1.2), proposes the libraries, formats and phases,
and lists the decisions that are the user's (§14). It follows the prompt's own rules where they do not contradict the
project's: standards first, one loading path, never stall the caller, generation-checked handles, measured claims.

| Prompt section | Where it lands |
|---|---|
| 1–2 Objective, baseline | §1 (overview, where the prompt meets the project, scope) |
| 3 Architecture and layout | §2 (targets, layout, names) |
| 4 Core system | §3 |
| 5 Import, cooking, storage | §4 (storage), §5 (import and cooking) |
| 6 Residency | §6 |
| 7 Virtual textures | §7 |
| 8 Virtualized geometry | §8 |
| 9 World streaming | §9 |
| 10 Other asset types; 14 migration | §10 |
| 11 Robustness; 15 testing | §11 |
| 12–13 Performance, profiling | §12 |
| 16 Phases and output rules | §15 (phases AM0–AM10) |

---

## 1. Overview

### 1.1 What is proposed

Libraries in their own CMake targets, so that what does not need the GPU, physics or the importers does not link them:

- **`gfx::assets`** — the runtime, on core and the profiler only (zstd, LZ4 and xxHash private): foundation (lock-free MPMC
  queue, SPSC rings, epoch reclamation, `Task<T>` coroutines, arenas and size-class pools), storage (virtual filesystem with
  mounts and overlays, the pack format, IO backends, chunked compression, checksums), core (registry, asset table, state
  machine, request scheduler, dependency graph, residency manager and governor), pipeline (IO → decompress → decode →
  upload → publish, with budgets, priorities, cancellation and deduplication) and the CPU side of the pillars (page tables,
  tile and page residency, request scoring, cell streaming). GPU work goes through the narrow **`GpuSink`** interface; the
  library includes no graphics header. `NullGpuSink` and a latency-injecting `SimulatedGpuSink` serve tests and benchmarks.
- **`gfx::assets_graphics`** — the bridge to the graphics library: `GraphicsGpuSink` over `gfx.interface` (staging ring,
  copies, timeline fences, sparse commit through `Queue::bind_sparse`, timestamps through `GpuTimer`), the GPU objects of
  textures, meshes and shaders, feedback readback for virtual textures and geometry, and GLSL include files
  (`gfx/assets/virtual_texture.glsl`, `gfx/assets/cluster_hierarchy.glsl`) for the application's shaders.
- **`gfx::assets_physics`** — physics data asset types (hulls, triangle meshes, height fields, compounds, soft-body
  descriptions, tetrahedral meshes) and cell activation into a `gfx::physics::PhysicsWorld`.
- **`gfx::asset_import`** — build-time only (never linked into applications except Debug hot reload): importer interfaces and
  intermediate representations per kind, importer adapters over the libraries of §5, encoders, the cooked-format writers, the
  derived-data cache; tools `gfx_asset_cooker` and `gfx_asset_inspector`; CMake function `gfx_add_assets()`.
- Small bridges for the existing formats (§10): animation (`.gfxanim`) and UI font atlases (`.uiatlas`) as asset types.

The runtime reads only cooked, versioned data, in place where the format allows (views, no parse step), and the per-frame
paths (request, resolve, pump, residency, page-table updates, cell activation slices) allocate nothing after warm-up,
checked by allocation tests as the UI, Vulkan, GPU physics and animation paths are.

### 1.2 Where the prompt meets the existing project

| # | Prompt | Situation in the code | Recommendation |
|---|---|---|---|
| 1 | C++20 (§2) | C++23 everywhere: modules, `import std`, concepts, consteval, `std::expected`, `std::mdspan` | C++23 modules, as every library (Q2). |
| 2 | No exceptions, no RTTI, an own `Result<T, E>` (§2, §11) | User decision (step 2c): **keep exceptions**; `std::expected` for normal outcomes (swapchain acquire, queries, atlas parsing); errors are `gfx::Error` subclasses with descriptive messages; one `dynamic_cast` (`gpu_world_services()`) | Request, resolve, state and pump paths `noexcept`; a load failure is the `FAILED` state + the placeholder; readers, loaders and importers return `std::expected`; exceptions only for misuse at setup (registration, configuration, missing GPU features), as in every gfx library; asset type ids are consteval hashes, no RTTI in the library (Q3). |
| 3 | GCC 12+, Clang 15+, MSVC 19.35+; presets ASan+UBSan, TSan, RelWithDebInfo (§2) | GCC 16 (MSYS2 UCRT64) only; presets debug, release, profile, coverage; **MinGW GCC ships no sanitizer runtime** (no libasan/libubsan/libtsan in ucrt64, checked); Clang 22 is packaged, not installed; MSVC, Clang and Linux are the project's step 6 (CI) | GCC 16 now; sanitizers, Clang, MSVC and Linux with step 6; substitutes meanwhile (§11, Q4). |
| 4 | Linux and Windows first; io_uring, overlapped IO, `pread` pool (§2, §5) | Windows 11 only, no Linux machine | Overlapped unbuffered IO on an IO completion port, a thread-pool backend, memory-mapped packs; io_uring behind the same interface when a Linux machine or CI exists — not written blind (Q5). |
| 5 | `IGpuSink` over `ren` (OpenGL 4.5 AZDO, ARB_sparse_texture, ARB_bindless_texture); headless GL integration tests (§2, §15) | **No OpenGL anywhere.** The graphics library is the abstraction (Vulkan backend): bindless by default, timeline semaphores, `TransientBufferAllocator`, `Uploader`, `FrameTimeline`, `Deleter`, sparse images bound tile by tile (`ImageCreationOption::SPARSE_RESIDENCY`, `Queue::bind_sparse`, `sparse_image_requirements()` — `VulkanSparseTest` passes on **both** GPUs), `GpuTimer` | `GpuSink` implemented over gfx in `gfx::assets_graphics`; "with and without sparse/bindless" becomes Vulkan tests on both GPUs with validation, plus the device features turned off (Q6). |
| 6 | 64-bit handles, top 8 bits generation, the `ren` convention (§2, §4) | Core `gfx::Handle<Tag>`: **32 bits = 24-bit slot + 8-bit generation**, `HandleIssuer`, `std::hash`, formatter; `SlotTable` (lock-free lookups, chunks of 4096, FIFO reuse past a threshold) used by every library | Core `Handle<Tag>` (same generation width, 16.7 M live assets) (Q7). |
| 7 | `include/am/…` headers, `src/`, `tools/`, `bench/` (§3) | `source/<library>/` with `.cppm` modules; `.hpp` only for macros or std-free bridges to C headers; `benchmarks/`, `tools/`, `tests/<library>/` | `source/assets/…` (§2.2). |
| 8 | Names `am`, `vt`, `geo`, `Ir`, `IGpuSink`, `Priority::High`, `Unloaded`, `Result`, `am-inspect`, `worldsim` | Conventions (CLAUDE.md §3): full words, no `I` prefix, snake_case functions, enumerators SCREAMING_SNAKE_CASE in one `enums.cppm` per library | The names of §2.3. |
| 9 | Tracy behind a switch; a ring-buffer tracer exporting Chrome JSON (§2, §13) | `gfx::profiler`: scopes, counters, Chrome JSON and binary traces, percentiles, calibrated GPU timestamps (`gfx::profiler_graphics`), compiled out with `GFX_PROFILER=OFF` | `gfx::profiler`; Tracy not added. |
| 10 | `IJobSystem`, work-stealing pool | `gfx.core.jobs`: `JobScheduler` (`parallel_for`, `start`/`finish`), `InlineJobScheduler`, `ThreadJobScheduler` | Decode jobs on the application's `JobScheduler`; IO and the owning thread are separate. |
| 11 | Structured leveled logging, a ring of recent failures (§11, §14) | `gfx.core.log` (severity, sinks, bounded ring, no allocation) | Used; the failure ring is an asset-manager structure on top. |
| 12 | XXH3 hashing | Core `xxhash64` (constexpr, used by the atlas and animation formats); MSYS2's xxHash 0.8.3 is installed but not used | xxHash 0.8.3 fetched (BSD-2-Clause) for XXH3 at run time; `xxhash64` stays for compile-time checks of embedded data. |
| 13 | zstd, LZ4 | zstd 1.5.7 fetched (UI atlases) | zstd reused; LZ4 1.10 fetched (BSD-2-Clause). |
| 14 | Google Benchmark, libFuzzer (§2, §13, §15) | Own benchmark harnesses with per-machine baselines and a 5 % gate (physics, animation); an own deterministic mutation fuzzer (`gfx_animation_fuzz_tests`); libFuzzer needs Clang | Google Benchmark fetched for the micro benchmarks (Apache-2.0), gates in the project's harness style; the own fuzzer with checked-in corpora (Q4). |
| 15 | CI: regression gates, lint, SPDX SBOM, nightly fuzzing (§13, §14) | No CI yet (step 6) | Each one a CTest test now (lint, license audit, SBOM generation, determinism, gates opt-in), CI wiring later (Q15). |
| 16 | "The existing offline virtual-geometry DAG builder" (§2, §8) | **None in the project** (no meshlet, cluster or LOD code) | meshoptimizer's `clusterlod.h` behind `ClusterLevelOfDetailBuilder`; other builders later on request (Q11). |
| 17 | "The existing GPU feedback pass" for virtual textures (§2, §7) | **None**; there is no renderer in gfx | GLSL includes (sampling with fallback + feedback append) and feedback readback in the bridge; the example's renderer uses them (Q11). |
| 18 | "The XPBD physics module (its collision and constraint data become asset types)" (§2) | `gfx::physics`: hulls (compile-time or `HullShape::from_points`), triangle meshes with `StaticBvh`, height fields over `std::mdspan`, compounds, soft-body descriptions and presets, tetrahedral meshes (`tools/tetrahedralize.py`, `read_tetgen_mesh()`); GPU XPBD backend | Physics data asset types in `gfx::assets_physics`; colliders made at cell activation. |
| 19 | Migrate "renderer textures and meshes, deferred engine GBuffer resources, physics, audio"; lint on `fopen`, `ifstream`, `stbi_load` (§14) | No renderer, no deferred engine, no audio. File reads today: `AnimationLibrary::add_asset_file` (+ polling hot reload), `FontAtlas::load_file`, the font source reader of the atlas tools, Debug GLSL sources (shader compiler, shader hot reload), pipeline-cache files (GPU XPBD), profiler traces, device-fault reports, the tools; `decode_image()` (stb_image on bytes the application gives, for icons and cursors) | Q9. |
| 20 | Scene importers: fastgltf or cgltf, Assimp, ufbx (§5) | `gfx::animation_import`: `ImporterRegistry`, `ImporterPlugin`, `ImportedScene`, adapters over **cgltf, ufbx and assimp 6.0.6** (fetched, pinned; guards for assimp's crashes found by the fuzzer) | Generalize them into the cooker's scene kind; the animation compiler consumes the scene IR (Q10). |
| 21 | Texture, image, audio, geometry libraries (§5) | MSYS2 offers meshoptimizer 1.1, KTX-Software 4.4.0, OpenImageIO 3.1, OpenEXR 3.4, libtiff 4.7.1, LZ4 1.10, Draco 1.5.7, DirectXTex 2.0.9, opus 1.6.1, opusfile 0.12, fastgltf 0.9, Google Benchmark 1.9.5. **MSYS2's OpenImageIO depends on ffmpeg, libraw and libheif (LGPL/GPL); its libtiff on jbigkit (GPL-2.0)** — the allow-list forbids them, transitively | Every library fetched, pinned (tag + SHA-256) and built with controlled options, as the project does; OpenImageIO not adopted (§5.3, Q8). |
| 22 | Shaders: glslang or shaderc, SPIRV-Cross, an optional GL program-binary cache (§5, §10) | `gfx_add_shaders()` (glslang at build time, reflection by SPIRV-Cross), Debug run-time compilation and hot reload, Vulkan `PipelineCache` | The shader asset type = SPIR-V + reflection from those tools; the program-binary cache is the pipeline cache. |
| 23 | Materials (§10) | No material system | A minimal material blob (glTF PBR parameters + references); the example consumes it. |
| 24 | Large-world coordinates, origin rebasing hooks (§9) | Core math, physics and camera are `float` | `WorldPosition` (64-bit cell indices + float offset) in `gfx::assets`; camera-relative transforms handed to graphics and physics; rebasing is the application's (hook) (Q13). |
| 25 | `Task<AssetRef<Mesh>>` coroutines (§4) | No coroutine in the project | A minimal `Task<T>` in `gfx::assets` (risk §13). |
| 26 | Lock-free MPMC queue, SPSC rings, epoch reclamation (§3, §11) | SPSC: platform `EventChannel`, profiler `RecordRing`; no MPMC; no epochs | New in the foundation (bounded MPMC after Vyukov; epochs tied to the frame index). |
| 27 | JSON configuration (§14) | nlohmann 3.12 through plain-TU SAX readers (input bindings, docking layouts, animation settings) | Same pattern for `AssetManagerConfiguration` and `.meta` sidecars. |
| 28 | File watcher (inotify, ReadDirectoryChangesW) (§14) | Shader and animation hot reload poll `last_write_time` | `ReadDirectoryChangesW` in a plain TU (Windows), polling elsewhere. |
| 29 | Reference machine: 8 cores, NVMe, discrete GPU (§12) | i9-14900HX (24 cores, 32 threads), 15.6 GB RAM, one NVMe SSD (Micron, 477 GB, 193 GB free), RTX 5060 Laptop (mesh shaders, sparse), Intel UHD (sparse, **no mesh shaders** — the mesh tests skip there) | This laptop, recorded in each report (Q16). |
| 30 | "Deliver complete files per phase" | Project rule: step by step; each step compiled, tested in Debug and Release on both GPUs, reported, validated; the user commits | Phases AM0–AM10 (§15). |

### 1.3 Scope

**In**: everything §1.1 lists, the eleven phases of §15, the example application, the documents.
**Out** unless asked later (Q20): a renderer library (the example has its own drawing code, as the physics sandbox does),
audio mixing and output devices, scripting, networking, OpenUSD and 3D Tiles importers, DirectStorage, an io_uring backend
written without a Linux machine, mobile targets (ASTC is cooked and tested on the Intel GPU, which samples it).

---

## 2. Modules

### 2.1 Targets and dependencies

| Target | Depends on | Content |
|---|---|---|
| `gfx::assets` | `gfx::core`, `gfx::profiler`; private zstd, LZ4, xxHash, nlohmann (plain TU) | foundation, storage, core, pipeline, residency, CPU side of the pillars, `GpuSink` + `NullGpuSink` + `SimulatedGpuSink`; **decoupled** from graphics, platform, UI, physics, animation (`gfx_require_decoupled`, import scan CTest) |
| `gfx::assets_graphics` | `gfx::assets`, `gfx` (graphics), `gfx::profiler_graphics`; private libktx (KTX2 reading) | `GraphicsGpuSink`, texture/mesh/shader GPU objects, feedback readback, GLSL includes |
| `gfx::assets_physics` | `gfx::assets`, `gfx::physics_components` | physics data asset types, cell activation into a world |
| `gfx::assets_animation`, `gfx::assets_ui` | `gfx::assets` + the library | `.gfxanim` and `.uiatlas` asset types (small) |
| `gfx::asset_import` (tools only) | `gfx::assets`; private: cgltf, ufbx, assimp, Draco, meshoptimizer, stb_image, OpenEXR, libtiff, DirectXTex, KTX-Software (basisu, astcenc), dr_libs, stb_vorbis, opus/opusfile/libogg, glslang, SPIRV-Cross | importer interfaces, IRs, adapters, encoders, writers, derived-data cache |
| executables | | `gfx_asset_cooker`, `gfx_asset_inspector`, `gfx_world_simulation`, `gfx_asset_benchmark` (micro), `examples/assets` |

Options: `GFX_BUILD_ASSETS` (ON), `GFX_BUILD_ASSET_IMPORT` (ON), `GFX_BUILD_ASSET_TOOLS` (ON); the profiler's
`GFX_PROFILER` switches the instrumentation.

### 2.2 Layout

```text
source/assets/
  CMakeLists.txt  enums.cppm handles.cppm errors.cppm assets.cppm (umbrella gfx.assets)
  foundation/     queues (MPMC, SPSC), epochs, task (coroutines), arenas, size-class pools, histograms
  storage/        virtual_filesystem, pack (format, reader, writer), compression, io (backend interface, completion-port
                  backend + overlapped_io.hpp/.cpp plain TU, thread-pool backend, memory-mapped packs), checksums
  core/           guid, asset table (structure of arrays), registry, state machine, requests, bundles, dependency graph
  pipeline/       stages, scheduler, budgets, upload queue, publication
  residency/      budgets, clock lists, providers, governor, accounting
  virtual_texture/ page table, tile cache, feedback, scoring, VT pack reader
  geometry/       geometry pack reader, cluster hierarchy, page pool, residency bitset, requests, failure states
  world/          WorldPosition, cells, manifests, sources, streamer, activation slices
  types/          texture, mesh, audio, material, shader, blob (CPU sides)
  gpu/            gpu_sink.cppm, null and simulated sinks
  graphics/       gfx::assets_graphics (+ shaders/include/gfx/assets/*.glsl)
  physics/        gfx::assets_physics
  import/         gfx::asset_import: interfaces, IRs, registry, conformance harness, importers/<kind>/<library>/, encoders/,
                  writers/, derived_data_cache/, tools/{cooker, inspector}
tests/assets/     unit/ concurrency/ storage/ pipeline/ importers/ (conformance) golden/ chaos/ fuzz/ (corpora) gpu/
benchmarks/assets/ micro (Google Benchmark) and world_simulation/
examples/assets/  the example application
docs/             asset-manager-design.md (this), asset-formats.md, asset-migration.md; architecture.md and PERFORMANCE.md
                  gain sections; THIRD_PARTY_LICENSES.md gains every new library
```

The prompt's `ARCHITECTURE.md`, `FORMATS.md`, `PERFORMANCE.md`, `MIGRATION.md` map onto `docs/architecture.md` (a new
section), `docs/asset-formats.md`, `docs/PERFORMANCE.md` (a new section) and `docs/asset-migration.md`.

### 2.3 Names (prompt → proposed)

| Prompt | Proposed |
|---|---|
| namespace `am` | `gfx::assets` |
| `AssetId` (128-bit GUID) | `AssetGuid` (GUID is an allowed acronym; core's `Identifier<Tag>` is a 32-bit name hash, another thing) |
| `Handle<T>`, `AssetRef<T>` | `AssetHandle<T>` (= `gfx::Handle<AssetTag<T>>`), `AssetReference<T>` |
| `AssetState::Unloaded … Evicting` | `AssetState::UNLOADED, QUEUED, READING, DECODING, UPLOADING, READY, FAILED, EVICTING` |
| `Priority::Critical … Prefetch` | `RequestPriority::CRITICAL, HIGH, NORMAL, LOW, PREFETCH` |
| `Result<T, E>`, `Error` | `std::expected<T, AssetError>`; `AssetError {AssetErrorCode, static message, AssetGuid}` |
| `IGpuSink`, `NullGpuSink`, latency fake | `GpuSink`, `NullGpuSink`, `SimulatedGpuSink` |
| `IResidencyProvider`, governor | `ResidencyProvider`, `ResidencyGovernor` |
| `IJobSystem` | core `JobScheduler` |
| `AssetTypeDescriptor` | `AssetTypeDescription` |
| `VirtualTextureProvider`, `GeometryPageProvider`, `WorldStreamer`, `StreamingSource`, `IWorldStateProvider` | same, `WorldStateProvider` |
| `WorldPos` | `WorldPosition` |
| `IClusterLodBuilder`, `IClusterCodec` | `ClusterLevelOfDetailBuilder`, `ClusterCodec` |
| `IImporter<Ir>`, `SceneIr`, `TextureIr` … | `Importer<Imported>`, `ImportedScene` (the animation importer's name), `ImportedTexture`, `ImportedAudio`, `ImportedShader`, `ImportedMaterial`, `ImportedPhysics`, `ImportedWorld`, `ImportedBlob` |
| `Kind`, `ImportError` codes | `ImportKind::SCENE …`; `ImportErrorCode::UNSUPPORTED, NOT_THIS_FORMAT, CORRUPT, TRUNCATED, LIMIT_EXCEEDED, INPUT_OUTPUT, CANCELLED, INTERNAL` |
| `ITiledImageSource` | `TiledImageSource` |
| GeoPack, VT tile pack, world manifest, pack | `GeometryPack` (`.gfxgeometry`), `VirtualTexturePack` (`.gfxvt`), `WorldManifest` (`.gfxworld`), `AssetPack` (`.gfxpack`) |
| `am-inspect`, `worldsim`, cooker, `vt_validate`, `geo_validate` | `gfx_asset_inspector` (with `validate-virtual-texture` and `validate-geometry` commands), `gfx_world_simulation`, `gfx_asset_cooker` |
| trace zones `am.io.read`, `am.decode.zstd`, `am.vt.feedback`, `am.geo.page_upload`, `am.world.activate` | the project's style: "Assets: read", "Assets: zstd decompression", "Assets: virtual texture feedback", "Assets: geometry page upload", "Assets: world activation" |

---

## 3. Core

### 3.1 Identity and handles

- **`AssetGuid`**: 128 bits, stored in cooked metadata and `.meta` sidecars, never a path; a redirect table (old GUID or path
  hash → GUID) survives renames and deletions.
- **Asset table**: one slot per asset, structure of arrays. The **hot word** of a slot is 8 bytes — generation (8 bits), state
  (8 bits), flags (16 bits), payload index (32 bits) — so a 64-byte line holds eight slots, as the prompt asks. Resolution =
  one 8-byte acquire load + one generation compare + the payload address (type's payload base + index × stride): wait-free.
  Reference counts, versions and timestamps are separate aligned arrays; path, error and statistics are cold arrays.
- **`AssetHandle<T>`** (weak, 32-bit core handle) and **`AssetReference<T>`** (strong: intrusive atomic count in the slot's
  count array, released by its destructor). A stale handle resolves to the placeholder, counts a stale hit, never undefined
  behavior. Freed slots return through the core table's FIFO reuse with a generation bump (FIFO past a threshold delays the
  8-bit generation's wrap). Zero-count assets stay cached until budget pressure (soft eviction).
- **Epochs**: payload memory and slot reuse are reclaimed only when every reader thread has passed the frame in which the slot
  was retired (epoch per frame index); a pointer resolved within a frame stays valid for that frame.

### 3.2 State machine and placeholders

`UNLOADED → QUEUED → READING → DECODING → UPLOADING → READY`, `FAILED` from any loading state (code, message, path on the
slot), `READY → EVICTING → UNLOADED`. Transitions are checked in Debug (an illegal transition is a library defect: a test
fails). Every type registers a placeholder (checker texture, unit cube, silence, default material, error shader, empty
blob); `get()` never returns null for a valid handle. Progressive types (virtual textures, geometry) expose their coarse
representation instead.

### 3.3 Request API (the prompt's shape in the project's names)

```cpp
import gfx.assets;
using namespace gfx::assets;

AssetManager manager{AssetManagerDescription{.configuration = configuration, .jobs = &scheduler, .gpu = &sink}};

AssetReference<Texture> texture = manager.request<Texture>(guid, {.priority = RequestPriority::HIGH, .deadline_frames = 3});
const Texture& view = manager.get(texture);      // never null: the placeholder until READY
AssetState state = manager.state(texture);        // QUEUED … READY / FAILED

Bundle bundle = manager.request_bundle(guids, RequestPriority::CRITICAL);   // load, observe, pin as a unit
BundleProgress progress = manager.progress(bundle);                          // {ready, total, bytes_ready, bytes_total}

Task<AssetReference<Mesh>> loading = manager.load_async<Mesh>(guid);        // tools and loading screens
manager.pump(frame_index);                                                   // owning thread, once per frame
```

Requests are deduplicated by (GUID, variant) in a lock-free open-addressing map; a duplicate with a higher priority raises
the queued one; a request dropped before its IO starts costs nothing; `request_batch(span)` enters N requests with one
atomic enqueue.

### 3.4 Pipeline and threads

```mermaid
flowchart LR
    caller["any thread: request / get / release"] --> requests["MPMC request queue"]
    requests --> owner["owning thread: pump()"]
    owner --> io["IO thread: sorted, coalesced, overlapped reads"]
    io --> workers["job scheduler: decompress, decode, transform"]
    workers --> completions["SPSC completion rings"]
    completions --> owner
    owner --> gpu["GpuSink: staging, copies, fences"]
    gpu --> owner
```

`pump(frame)` admits new requests (dependencies resolved, IO batched by pack offset), takes completions, records uploads
under the per-frame byte and time budget, checks fences, publishes (release store of the state), notifies dependents,
processes evictions and advances the epoch. Workers write only their request's scratch and single-writer completion slots;
no callback runs on a worker. No stage blocks on another stage's queue.

### 3.5 Dependencies and registries

- Cooked metadata declares dependencies (material → textures and shader, mesh → material, cell → bundles) as static CSR
  adjacency in the pack; loads in topological order; cycles are cook errors and guarded at run time; READY when the hard
  dependencies are READY; soft dependencies (finer mips, finer LODs) never block; releasing a root releases its subtree.
- `AssetTypeDescription` (type id = consteval hash of the type name, loader function table of plain function pointers,
  placeholder factory, residency provider, accepted format versions) registered at start-up: a new type is one call, no core
  change. Loaders are pure functions from bytes to decoded data, runnable on any worker.

---

## 4. Storage

- **Virtual filesystem**: mounts in explicit overlay order (base, DLC, patch, mod, loose development files); normalized UTF-8
  paths, lookup by 64-bit path hash then verification, case-insensitive everywhere, path traversal rejected (`..`, absolute
  paths, drive letters), Windows long paths; lock-free reads after mounting.
- **`AssetPack` (`.gfxpack`)**: 64-byte header (magic, version, endianness tag, section table), sorted TOC (path hash and GUID
  indexes, binary search), chunk table, 64-bit offsets, 64-byte chunk headers and 4 KiB-aligned data so packs can be mapped
  and read unbuffered. Files in streaming order: each world cell's unique assets contiguous along a Hilbert curve, shared assets
  in common packs, optional duplication of hot shared data into region packs. An optional prefetch-length hint per entry
  (the geometry pack's first read, §8).
- **Compression**: zstd (level per type, trained dictionaries for small chunks) for cold data, LZ4 for latency-critical
  chunks; chunks of 64–256 KiB so reads are partial and decompression parallel; decompression straight into the destination
  (staging) memory; an expansion-ratio limit.
- **IO backends** (`IoBackend`): **completion-port backend** (overlapped `ReadFile` with `FILE_FLAG_NO_BUFFERING` when aligned,
  queue depth ≥ 8, batched submission), **thread-pool backend** (portable), **memory-mapped packs** for small read-mostly
  data, and a **fault-injecting backend** wrapping any of them for chaos tests (errors, corrupt bytes, latency). Requests sorted
  by offset, adjacent ranges coalesced under a gap threshold, 4 KiB-aligned. `<windows.h>` lives in a plain TU behind a
  std-free header (toolchain defect 2).
- **Integrity**: per-chunk XXH3; optional pack signature (an Ed25519 signature needs a library: deferred, §14 Q20); a corrupt
  chunk marks the asset `FAILED`, serves the placeholder, logs once, optionally retries; never a crash.

---

## 5. Import and cooking

### 5.1 Importer interface (one per kind)

The prompt's interface in the project's form; no third-party header in the interface or IR modules:

```cpp
export namespace gfx::assets::import
{
struct ImporterInformation
{
    std::string_view identifier;                    // "texture.stb_image"
    ImportKind kind = ImportKind::TEXTURE;
    Version importer_version{};                     // part of the derived-data cache key
    std::string_view library;
    std::string_view library_version;
    std::string_view license;                       // SPDX identifier, checked against the allow-list
    std::span<const std::string_view> extensions;
    std::span<const MagicBytes> magics;
    ImporterCapability capabilities = ImporterCapability::NONE;
};

struct ImportContext
{
    FileSource& files;                              // external references only through this
    Diagnostics& diagnostics;                       // one warning per dropped feature
    std::stop_token cancel;
    std::pmr::memory_resource& memory;              // bounded by the cooker's budget
    const ImportLimits& limits;                     // sizes, expansion ratio, nesting depth
};

template<class Imported>
class Importer
{
public:
    virtual ~Importer() = default;
    [[nodiscard]] virtual auto information() const noexcept -> const ImporterInformation& = 0;
    [[nodiscard]] virtual auto probe(std::span<const std::byte> head, std::string_view path) const noexcept -> ProbeResult = 0;
    [[nodiscard]] virtual auto import(ByteSource& source, const ImportSettings<Imported>& settings, ImportContext& context)
        -> std::expected<Imported, ImportError> = 0;   // never throws across the interface
};

class TiledImageSource                              // sources too large to load whole (virtual textures)
{
public:
    virtual ~TiledImageSource() = default;
    [[nodiscard]] virtual auto information() const noexcept -> ImageInformation = 0;
    [[nodiscard]] virtual auto read_tile(TileCoordinate tile, std::span<std::byte> out) -> std::expected<void, ImportError> = 0;
};
}
```

IRs are plain structs of arrays (serializable, relocatable, no pointers into library memory), normalized at the boundary:
right-handed, Y-up, meters, counter-clockwise front faces, top-left image origin, explicit color space, unit normals. Selection
by kind, extension and `probe()` in a configurable order, pinnable per project or `.meta`; `NOT_THIS_FORMAT`/`UNSUPPORTED`
try the next candidate; every choice logged. A shared **conformance suite per kind** (golden-IR corpus, truncated and corrupted
inputs, limits, cancellation, determinism, concurrency, fuzzing) accepts an adapter; **swap tests** cook one corpus through
overlapping adapters and diff (images: stb_image ↔ DirectXTex; glTF: cgltf ↔ assimp), differences documented. An
**out-of-process proxy** (the IR is serializable) runs any adapter in a job object with memory and time limits, for untrusted
content.

### 5.2 Kinds and first adapters

| Kind | IR | First adapters |
|---|---|---|
| Scene | `ImportedScene` (nodes, meshes, materials, skeletons, animations, instances, lights, cameras) | `scene.cgltf` (+ Draco for KHR_draco_mesh_compression, meshoptimizer for EXT/KHR_meshopt_compression), `scene.assimp` (long tail), `scene.ufbx` (FBX, OBJ) |
| Texture | `ImportedTexture` (size, mips, layers/faces/depth, `Format` values = Vulkan formats, color space, pixels or blocks) | `texture.stb_image` (PNG, JPEG, TGA, BMP, HDR), `texture.openexr`, `texture.directxtex` (DDS BC1–BC7, and TGA/HDR/WIC formats for the swap test), `texture.ktx` (KTX2, Basis) |
| Tiled image | `TiledImageSource` | `tiled.openexr` (tiled and scanline EXR), `tiled.libtiff` (tiled TIFF), `tiled.stb_image` (PNG/JPEG up to a size limit), UDIM sets of any of them |
| Audio | `ImportedAudio` (format, channels, rate, frames, loop points, tags, PCM or packets) | `audio.dr_libs` (WAV, FLAC, MP3), `audio.stb_vorbis`, `audio.opus` (opusfile) |
| Shader | `ImportedShader` (stage, SPIR-V, entry points, specialization constants, reflection) | `shader.glslang` (the project's glslang + SPIRV-Cross) |
| Material | `ImportedMaterial` (PBR parameters, KHR_materials_*, references) | from `ImportedScene` |
| Physics | `ImportedPhysics` (shapes, soft-body constraint graphs) | from `ImportedScene`, TetGen files (the existing reader), the engine's own descriptions |
| World | `ImportedWorld` (cells, instances, layers) | `scene.cgltf` (nodes, EXT_mesh_gpu_instancing) |
| Blob | `ImportedBlob` (bytes + schema id) | `blob.json` (nlohmann), binary tables |

### 5.3 Libraries (all fetched, pinned by tag/commit + SHA-256, built static with controlled options)

| Library | License (to verify at integration) | Use | Note |
|---|---|---|---|
| zstd 1.5.7 | BSD-3-Clause | runtime + cooker | already fetched |
| LZ4 1.10.0 | BSD-2-Clause | runtime + cooker | new |
| xxHash 0.8.3 | BSD-2-Clause | runtime (XXH3) | new |
| meshoptimizer 1.1 (+ `demo/clusterlod.h`) | MIT | cooker (optimization, encoding, cluster LOD); runtime (vertex/index decoders) | new |
| KTX-Software 4.4 (libktx, with its bundled Basis Universal and astcenc) | Apache-2.0 | cooker (KTX2 writing, UASTC/Basis, ASTC, zstd supercompression); runtime (KTX2 reading, Basis transcoding) | new; OpenCL off |
| DirectXTex 2.0.9 | MIT | cooker (DDS input, BC1–BC7 and BC6H encoders) | new; builds with MinGW GCC (MSYS2 packages it); its OpenEXR option off |
| OpenEXR 3.4 + Imath 3.2 (+ libdeflate) | BSD-3-Clause, MIT | cooker (EXR, tiled access) | new |
| libtiff 4.7 (+ zlib, libjpeg-turbo, libdeflate; **no jbig, no webp, no lerc**) | libtiff (MIT-like), zlib, BSD/IJG | cooker (tiled TIFF) | new; codecs restricted for the allow-list |
| Draco 1.5.7 (decoder) | Apache-2.0 | cooker (KHR_draco_mesh_compression) | new |
| dr_libs (dr_wav, dr_flac, dr_mp3) | MIT-0 / public domain | cooker | new |
| stb_vorbis | MIT / public domain | cooker; runtime Vorbis streaming | new |
| opus 1.6, opusfile 0.12, libogg 1.3 | BSD-3-Clause | cooker; runtime Opus streaming | new; opusfile's HTTP (OpenSSL) off |
| cgltf, ufbx, assimp 6.0.6, stb_image, glslang, SPIRV-Cross, nlohmann | MIT, MIT, BSD-3-Clause, MIT/PD, BSD-3/Apache-2.0, Apache-2.0, MIT | as today | already fetched |
| Google Benchmark 1.9.5 | Apache-2.0 | micro benchmarks | new |
| AMD DGF SDK | to verify | cooker + runtime codec (b) if it builds | AM7 evaluation (Q18) |
| **OpenImageIO** | Apache-2.0, but heavy, and MSYS2's build pulls LGPL/GPL plugins | — | **not adopted**: OpenEXR + libtiff directly, as the prompt allows (Q8) |
| fastgltf | MIT | — | not adopted: cgltf is already in use and fastgltf needs simdjson (decided in A2) |

`THIRD_PARTY_LICENSES.md` gains each; a CTest **license audit** checks every fetched dependency (and the IRs' `license`
fields) against the allow-list, and a build step writes an **SPDX SBOM** from the same list.

### 5.4 Cooker

- **Inputs** exactly the formats above; **outputs** standard formats where they exist (KTX2, SPIR-V, Ogg Opus/Vorbis, meshopt
  streams) and the own containers (pack, VT pack, geometry pack, world manifest, small blobs) with magic, version, endianness
  tag, per-chunk XXH3, 64-byte headers and 4 KiB-aligned data.
- **Textures**: sRGB/linear, full mip chains, BC7 (color), BC5 (normals), BC4 (one channel), BC6H (HDR), ASTC variant; textures
  above a size become virtual textures.
- **Meshes**: meshoptimizer vertex cache, overdraw and fetch optimization; quantized attributes; plain index buffers for small
  props; clusters and the LOD DAG for virtualized meshes (§8).
- **Derived-data cache**: key = XXH3-128(source bytes, importer id + version + library version, settings, target variant);
  content-addressed directory (local or network path); unchanged inputs never recooked; a parallel job graph on the
  `JobScheduler`.
- **Determinism**: byte-identical output for identical inputs and settings (encoders run with fixed partitions and seeds;
  checked by a CTest cooking twice with different thread counts).
- **`.meta` sidecars** (JSON): GUID, importer pin, settings, dependencies; moves keep the GUID; deletions leave redirects.
- **Variants**: platform (BC, ASTC), quality tier (mip bias, LOD bias, audio rate), language — part of the request key.
- **`gfx_add_assets()`** (CMake, as `gfx_add_ui_atlas()` and `gfx_add_animation_assets()`): cooks at build time with depfiles,
  optionally embeds small packs.

---

## 6. Residency, memory and budgets

- **Tiers** per type (disk, CPU, GPU); **budgets** per type and pool (CPU bytes, GPU bytes, staging bytes per frame, IO bytes
  per frame, uploads per frame, decode jobs in flight), **enforced**: eviction first, then deferral; the render thread never
  sees an allocation failure.
- **Eviction**: per-pool clock lists (O(1) touch: one relaxed store of the frame), priority classes (pinned never; PREFETCH
  before NORMAL), cost-aware score (reload cost ÷ bytes freed); GPU memory reused only after the fences of the frames in
  flight (`GpuSink` fence values).
- **Pinning**: permanent (geometry root pages, virtual-texture tail mips, placeholders), scoped (bundles), implicit (strong
  references).
- **`ResidencyProvider`** {`budget()`, `used()`, `evict(bytes)`, `touch()`, `statistics()`} implemented by the pillars;
  **`ResidencyGovernor`** with pressure levels NORMAL, HIGH, CRITICAL: shrinks the virtual-texture cache and raises the mip
  bias, then the geometry page pool, then world radii; configurable order.
- **Accounting**: every allocation tagged (type, subsystem); per-pool usage and high-water marks as profiler counters; a leak
  report at shutdown (live handles by type, origin, count).
- **Allocators**: per-request arenas for decode scratch, size-class pools for slots and requests, an aligned large-block
  allocator (large pages optional) for decoded data; no heap allocation on the steady-state frame path, checked by a global
  allocation hook test.

---

## 7. Pillar 1: virtual textures

**Cooked format (`.gfxvt`)**: tiles of 128 × 128 texels plus a 4-texel border (136 × 136 stored; 256 as a build option),
per mip in Hilbert order, raw GPU blocks (BC7/BC5/BC4/BC6H/ASTC, identified by Vulkan format values as KTX2 does), zstd or LZ4
per chunk; a packed mip tail in one always-resident page; a directory (texture, mip, x, y, layer → offset, compressed size,
checksum) that is mapped and always resident; layered textures (albedo, normal, ORM) share one page-table entry and one
request fetches all layers; UDIM/atlas virtual textures; runtime virtual textures as an optional provider mode (later, Q20). A
tool exports any virtual texture to KTX2 mip levels. Sources are cooked tile by tile through `TiledImageSource`, so a 256k ×
256k source never has to fit in memory.

**Runtime (`VirtualTextureProvider`)**: page table (one texel per virtual page per mip), physical tile pool (an atlas array by
default; with sparse residency, pool memory committed in sparse blocks — 64 KiB, 256 × 256 BC texels — as the cache grows and
shrinks: measured in AM6), LRU tile cache, request queue. Feedback: the application's shaders append (texture, mip, x, y) with
atomics into a feedback buffer (`gfx/assets/virtual_texture.glsl`), read back through persistently mapped memory at least one
frame late, deduplicated on the CPU, demand accumulated with temporal decay; requests scored by required mip, coverage,
distance and age, capped per frame, entering the pipeline as `HIGH`; neighbors and the next mip prefetched when idle.
**Never block**: the page table always holds a valid entry down to the resident tail; a missing tile maps to the finest
resident ancestor (the CPU writes the fallback chain into the batched page-table updates — one buffer-to-image copy per frame
within a byte budget, double-buffered). Governor pressure raises the mip bias. Optional blend between mip levels.
Decode: IO → zstd into a staging slot → copy; block-compressed tiles need no transcode; optional UASTC transcode off the
render thread.

**Metrics**: feedback readback latency; tiles requested, loaded, evicted per frame; hit rate; frames to resolve; fallback-mip
histogram; GPU bytes resident.

---

## 8. Pillar 2: virtualized geometry

**Format decision as the prompt makes it**: input glTF triangle meshes (reindexed) → `ClusterLevelOfDetailBuilder` (default
meshoptimizer `clusterlod.h`; its error values are not monotonic along the DAG, so the writer enforces monotonic error and
bounds, and the validator checks it after quantization) → `ClusterCodec` (a: meshopt vertex/index codecs, default; b: AMD DGF,
Q18) → the **`GeometryPack`** container, graph first:

1. Header (one IO block: magic, version, endianness, codec, cluster limits, section table with required/optional flags, footer
   location, checksum).
2. Top-level graph: mesh table, chunk table, a BVH over chunks, the first chunk (coarsest levels, root page directory).
3. Root pages (coarsest cut of every mesh): one sequential read gives the graph and a renderable coarse mesh.
4. Graph chunks and page payloads in page order (coarse → fine by DAG depth, Hilbert within a depth; each chunk before its
   first page; zstd per page).
5. Footer: a copy of the header and the top-level graph.

Records: one layout on disk, CPU and GPU (fixed-size POD, little-endian, 32-bit indices, `static_assert` on sizes and
offsets); **the C++ module is the schema**: a build-time tool emits the GLSL std430 declarations from the same constexpr record
descriptions, so they cannot drift; hot and cold arrays apart, each on a 256-byte boundary; a 4-wide level-order BVH (8-wide
as a build option, chosen by benchmark) with 16-byte nodes read as `uvec4`; child bounds quantized relative to the parent
(16 bits per axis, rounded outward) and errors on a 16-bit logarithmic scale (rounded upward), monotone; topological page
numbers and a residency bitset (a traversal test is one bit); plan-ahead tables per mesh (error threshold → cumulative bytes)
and per page (size, depth); no compression of hot graph arrays.

Fast load path: the prefetch length in the pack TOC entry → one exact aligned read; XXH3 verification and one linear
bounds-check pass (validate once, then trust; the footer copy on failure); each graph array copied straight from staging to its
GPU buffer; the coarse mesh published once root pages are uploaded; CPU lookup tables built lazily on a worker.

**Runtime (`GeometryPageProvider`)**: GPU page pool (one buffer of fixed slots with a free list), residency table, request
queue; the application's traversal pass (`gfx/assets/cluster_hierarchy.glsl`: cut selection from the residency bitset,
request append) asks for missing children; requests read back with fence delay, deduplicated, scored by projected error and
distance; traversal stops at the finest resident ancestor (no pop, no hole), with a cross-fade hook; root pages permanent,
optional top-N levels pinned, velocity-based prefetch; page-aligned coalesced reads; meshopt decode on workers straight into
staging; eviction leaves first by last-referenced frame, slots reused after fences; instancing shares pages; small props,
skinned meshes and physics proxies stay plain meshes (a cooked flag decides).

**Failure behavior**: atomic publication (read, checksum, decode, upload, fence all succeed); `FAILED` = not resident; pages
and chunks below a failed one `BLOCKED`; retries with exponential backoff and jitter, then quarantine until reload or reset,
logged once; graph failures fall back to the footer copy, then the placeholder mesh; a failed reload keeps the old pack serving.

**Validator** (`gfx_asset_inspector validate-geometry`): monotonic error and bounds after quantization, boundary locks, closed
page and chunk dependencies, checksums, topological numbering, every index and offset in range, footer = front copy. Exporter:
any LOD level to glTF.

**Measured in AM7** (recorded in `PERFORMANCE.md`): graph bytes per cluster and share of the file, request → first coarse mesh,
graph read/verify/upload throughput, traversal per million clusters 4-wide vs 8-wide, chunked vs single graph, graph-first vs
interleaved layout, meshopt vs DGF decode.

---

## 9. Pillar 3: world streaming

- **World model**: a regular grid of cells (default 128 m) with an optional quadtree of HLOD cells; per cell a cooked manifest
  (AABB, bundle list, instance blob, shared-bundle dependencies); shared bundles counted across cells; data layers and
  sub-worlds switched at run time and streamed independently.
- **`WorldPosition`**: 64-bit cell indices + a float offset inside the cell, exact arithmetic, camera-relative conversion to the
  core `Vector3` that graphics and physics use; origin rebasing is an application hook (physics worlds have no origin shift).
- **`StreamingSource`** (position, velocity, view direction, radius multipliers), several at once (cameras, fast-travel target,
  split screen, AI or physics focus); priority from distance, view cone, velocity-projected arrival, importance, layer; load and
  unload radii with hysteresis; predictive radius grows with speed.
- **Cell state machine**: `UNLOADED → REQUESTED → LOADING → LOADED → ACTIVE → DEACTIVATING → UNLOADED`.
- **Activation separate from loading**: `CellActivator` interfaces called in time slices on the main thread under a per-frame
  budget (default ≤ 1.0 ms), never a whole cell in one frame; `gfx::assets_physics` provides the physics activator (colliders
  from the cell's physics data, camera-relative); the example provides the drawing activator.
- **Distance LOD**: near cells full detail (the pillars stream the rest), far cells HLOD or impostors (assets), farthest terrain
  and sky; the streamer sets bundle-level residency (root pages, VT directories and tails) so a cell is renderable coarsely at
  once.
- **Fast travel** (blocking mode with progress, minimal set first, the old position's work cancelled), **cancel and reverse**
  (requests that left the policy cancelled before IO; unused loaded cells to an evictable LRU), **persistence hook**
  (`WorldStateProvider`, off the critical path), **memory guard** (asks the governor; shrinks radii far-first under pressure).
- **Disk layout**: cells in Hilbert order, unique assets contiguous, shared assets in common packs; the inspector reports seeks
  per cell. **Format**: `.gfxworld` manifests (own, minimal); input glTF scenes.

**Metrics**: request → LOADED → ACTIVE latency, cells per second, activation ms per frame, prefetch hit rate, IO MB/s, frames
in which a source entered a cell not yet ACTIVE (target 0).

---

## 10. Other asset types and the existing loaders

**Types**: textures (KTX2 through libktx; cubemaps, arrays, 3D; bindless index through the sink), meshes (optimized layouts,
skinned, morph targets; bounds in the header), audio (short effects as PCM; music and ambience streamed from chunked Ogg Opus
or Vorbis by a decode thread into a ring of ≥ 250 ms with an underrun counter, delivered to an `AudioStreamConsumer` interface —
no output device; positional zones in cell data), materials (parameter blocks + references; GPU table updated in batches by the
example), shaders (SPIR-V + reflection; hot reload in Debug keeps the last good version), physics data (immutable, shareable,
CPU only), blobs (versioned binary or cooked JSON).

**Existing file reads and what happens to them** (Q9):

| Today | Proposed |
|---|---|
| `AnimationLibrary::add_asset_file()` + its polling hot reload | moves to the `.gfxanim` asset type (`gfx::assets_animation`); `AnimationLibrary::add_asset(span)` stays |
| `FontAtlas::load_file()` | moves to the `.uiatlas` asset type (`gfx::assets_ui`); `FontAtlas::load(span)` stays |
| `decode_image()` in the platform (stb_image on bytes, icons and cursors) | kept for applications without the asset manager; the example passes cooked RGBA8 (`ImageData` already accepts it) |
| Debug GLSL sources (shader compiler, shader hot reload) | kept: development path of the graphics library, Debug only |
| pipeline-cache files, profiler traces, device-fault reports | kept: outputs and caches, not assets (lint allow-list) |
| tools (atlas builder, animation importer, tetrahedralizer, benchmarks), tests | kept (lint scope: `source/` outside `assets/storage`) |

The lint is a CTest scan (as `GfxCheckModuleImports`) failing on `std::ifstream`, `std::ofstream`, `fopen`, `stbi_load`,
`CreateFile`, `ReadFile` in `source/` outside the storage layer and an explicit allow-list. `docs/asset-migration.md` gives a
before-and-after per migrated library.

---

## 11. Robustness, threading, security and testing

- **Error model** (Q3): §1.2 row 2; structured log entries (asset, path, stage, code) through `gfx.core.log`; a ring of the last
  N failures for the debug UI.
- **Threading contract** (written in `docs/architecture.md`): single-writer slots, wait-free resolution, epochs, frame-delayed
  GPU destruction, orderly shutdown (in-flight IO cancelled, no detached thread) tested with 10 000 requests in flight.
- **Untrusted input**: every cooked reader bounds-checks against the file length and caps allocations per type; third-party
  parsers only in the cooker (out of process for untrusted content); expansion-ratio limit; VFS path rules; data never executed.
- **Substitutes while sanitizers are unavailable** (Q4): the own deterministic mutation fuzzer on every cooked-format reader
  (pack, VT pack, geometry pack header/graph/chunks/footer, world manifest, blobs) and importer wrapper, corpora checked in
  (label `fuzz`, short runs in the suite, long runs opt-in); libstdc++ assertions; 16-thread stress tests of request, get and
  release; a **deterministic simulation mode** (seeded scheduling of IO and job completions) that replays interleavings;
  allocation hooks; a poisoning debug allocator for retired payloads (use after retirement reads a pattern a test detects).
- **Tests**: unit (handles: wrap, stale detection, concurrent create/destroy; transitions; dedup; cancellation; dependency order
  and cycles; VFS overlays; packs; compression round trips; eviction order; budgets; placeholders), concurrency, fuzz, golden
  (cooker byte-identical across runs and thread counts; conformance per importer kind; swap tests; validators on generated
  content), GPU integration on both GPUs with validation (sink, sparse on/off, bindless), chaos (IO errors, corruption,
  latency, upload stalls, exhausted budgets: placeholders and fallbacks, never a crash or deadlock; a failed geometry page keeps
  the previous LOD and recovers after a retry; a corrupted top-level graph recovers from the footer), soak (one simulated hour
  over the synthetic world, simulated clock: no memory growth, no hitch, stable latencies).

---

## 12. Performance

The prompt's targets, each measured (`PERFORMANCE.md` gets the measured number, the method and one command):

| Metric | Target | How measured here |
|---|---|---|
| resolve, uncontended / 16 threads p99 | ≤ 5 ns / ≤ 15 ns | Google Benchmark |
| submit cached or deduplicated / new batched amortized | ≤ 200 ns / ≤ 1 µs | Google Benchmark |
| heap allocations per steady-state frame | 0 | allocation hook in the world simulation |
| `pump()` at 100k live assets, 1k completions/s | ≤ 0.2 ms | world simulation, profiler scopes |
| IO throughput (128 KiB reads, QD ≥ 8) | ≥ 90 % of the device's sequential read | own unbuffered sequential-read measurement of the same file (no fio here), file cache bypassed |
| zstd decompression scaling to 6 workers | ≥ 80 % efficiency | Google Benchmark |
| VT tile / geometry page latency at 60 Hz | p50 ≤ 3, p99 ≤ 8 frames | world simulation + GPU runs on both GPUs |
| cell request → LOADED (128 m, NVMe) | p99 ≤ 250 ms | world simulation, real IO |
| activation main-thread cost | ≤ 1.0 ms per frame | world simulation |
| frames stalled > 1 ms by the manager | 0 | stall detector (calls above 100 µs logged) |
| metadata per asset | ≤ 128 bytes | static accounting + test |

Instrumentation: profiler scopes on every stage, counters (queue depths, bytes in flight, pool usage vs budget, residency,
cell states, hit rates, evictions, stale hits, placeholders served), a request-lifecycle ring (submit, IO start/done, decode,
upload queued, fence, ready) feeding HDR-style histograms per type and priority (p50/p90/p99/p99.9), GPU timestamps around
upload batches and feedback passes through `GpuTimer`, debug-UI data hooks (asset lists, dependency tree, residency maps, cell
grid, budget bars). Micro benchmarks (`gfx_asset_benchmark`) and macro runs (`gfx_world_simulation`) keep per-machine baselines
with the project's 5 % median gate and confirmations; `perf`/`VTune` are not available here — profiles are the profiler's
traces (and gdb sampling where needed).

---

## 13. Risks

1. **Scope.** The largest request so far: eleven phases, ~15 new dependencies, three new file formats, GPU code and an example
   renderer. Each phase stands alone (tests, measurements) so the plan can stop or reorder anywhere.
2. **Building the libraries with MinGW GCC 16.** MSYS2's packages prove most build with GCC, but with their patches;
   KTX-Software (bundled basisu, astcenc), DirectXTex, OpenEXR and libtiff with restricted codecs may need options or patch
   files (kept separate, as the prompt asks). Any that cannot be built is reported, and its format not supported.
3. **AMD DGF SDK** targets Windows with DirectX 12/Vulkan and is likely MSVC-oriented; if it does not build or its license is
   not on the allow-list, codec (b) stops at the interface with the reason recorded (the prompt's own rule).
4. **GCC module defects** (CLAUDE.md §6): many new modules and partitions, handles instantiated across modules (defect 13:
   explicit instantiation in `handles.cppm`), lookups in interfaces (defect 10), coroutines in modules not yet used here.
5. **No sanitizers, no Linux, no Clang/MSVC here**: concurrency defects are harder to prove absent; the substitutes of §11
   reduce, not remove, the risk until step 6.
6. **GPU consumers are renderer code** the project does not have: the VT sampling/feedback include, the cluster traversal include
   and the example's drawing (compute culling + vertex pulling, so the Intel GPU without mesh shaders runs it) are new and
   substantial.
7. **Measurement noise**: laptop power modes, thermal throttling, the Windows file cache (16 GB RAM vs a 50 GB world), a single
   NVMe; IO numbers need unbuffered reads and repeated runs (the project's ≥ 3 rounds, alternated).
8. **Determinism of third-party encoders** (multithreaded BC/ASTC/Basis RDO): fixed partitions, seeds, or one thread per asset.
9. **Generalizing the animation importer** could change `.gfxanim` output: its tests and fuzzer guard it; outputs compared
   byte for byte before and after.
10. **Disk**: a 50 GB synthetic world on the 193 GB free; CTest runs use a small world, the 50 GB run is opt-in.

---

## 14. Open questions

Each has a recommendation; "as recommended" answers them all.

**Answers (2026-11-30)**: "as recommended" — every question below as recommended.

1. **Plan and process**: phases AM0–AM10 (§15) in order, each built, tested in Debug and Release on both GPUs where it touches
   the GPU, measured, reported and validated before the next (or, as for the animation work, each committed and the next
   started without waiting)? *Recommended: validated phase by phase.*
2. **Form and names**: C++23 modules, the project's conventions, the names of §2.3 and the targets of §2.1 instead of C++20,
   `include/am/` headers, `I` prefixes and abbreviations? *Recommended: yes.*
3. **Error model**: the project's (exceptions only for misuse at setup, `std::expected` for outcomes, `noexcept` hot paths,
   failures as `FAILED` + placeholder) instead of "no exceptions anywhere, an own `Result`"; no RTTI inside the asset libraries
   (own type ids) without banning it elsewhere? *Recommended: yes.*
4. **Toolchain**: GCC 16 only for now (no sanitizer runtimes exist for MinGW GCC); ASan/UBSan/TSan, Clang, MSVC and Linux with
   the project's step 6; the substitutes of §11 meanwhile; the own fuzzer instead of libFuzzer? Alternative: install MSYS2's
   Clang 22 now for a sanitizer build of the asset libraries alone (risky with `import std` and libstdc++). *Recommended: the
   substitutes now, sanitizers with step 6.*
5. **IO backends**: completion-port overlapped unbuffered IO, a thread-pool backend, mapped packs, a fault-injecting wrapper;
   io_uring and DirectStorage behind the same interface later (no Linux machine to test io_uring)? *Recommended: yes.*
6. **GPU sink**: no OpenGL; `GpuSink` implemented over gfx (Vulkan) in `gfx::assets_graphics`; the prompt's GL feature
   combinations become Vulkan device-feature combinations on both GPUs? *Recommended: yes.*
7. **Handles**: core `gfx::Handle<Tag>` (32-bit: 24-bit slot, 8-bit generation, as every gfx library) instead of 64-bit
   handles; `AssetGuid` 128-bit; `AssetReference` with an intrusive count? *Recommended: yes.*
8. **Libraries**: the list of §5.3 fetched, pinned and built from source with controlled options (not MSYS2 packages, whose
   OpenImageIO and libtiff pull GPL/LGPL dependencies); OpenImageIO not adopted (OpenEXR and libtiff directly); DirectXTex for
   DDS and BC encoding; libktx for KTX2, Basis and ASTC; Google Benchmark for micro benchmarks? This approves about fifteen
   downloads. *Recommended: yes.*
9. **"Replace every loader"**: the libraries keep their byte-span entry points (graphics, UI, animation, platform do not depend
   on the asset manager); their file-reading conveniences (`AnimationLibrary::add_asset_file`, `FontAtlas::load_file`) move to
   asset types in small bridges and are removed after migration; caches, traces, reports, Debug shader sources and tools stay
   outside the rule (lint allow-list); `decode_image()` stays for applications without the manager? *Recommended: yes.*
10. **Scene import**: generalize the animation importer (registry, cgltf/ufbx/assimp adapters, `ImportedScene`) into the
    cooker's scene kind, the animation compiler consuming it, `.gfxanim` output byte-identical before and after?
    *Recommended: yes.*
11. **What the prompt calls existing but the project lacks**: no DAG builder (meshoptimizer `clusterlod.h` only; NVIDIA's
    builder later on request), no VT feedback pass and no renderer (the bridge ships GLSL includes for VT sampling + feedback
    and for cluster traversal + requests; the example draws)? *Recommended: yes.*
12. **Geometry drawing in the example**: compute traversal and culling + indirect draws with vertex pulling (runs on the Intel
    GPU, which has no mesh shaders); a mesh-shader path later on request? *Recommended: yes.*
13. **World integration**: `CellActivator` interfaces in time slices; the physics activator in `gfx::assets_physics`;
    `WorldPosition` in the asset library, camera-relative floats to graphics and physics, rebasing left to the application?
    *Recommended: yes.*
14. **Audio**: decoding and streaming to an `AudioStreamConsumer` interface tested with a fake consumer; no mixer or output
    device (out of scope, as for the UI work)? *Recommended: yes.*
15. **CI items**: the lint, license audit, SBOM, determinism check and benchmark gates as CTest tests (gates opt-in like
    `PhysicsBenchmark.Suite`), wired into CI with step 6? *Recommended: yes.*
16. **Reference machine and world size**: this laptop recorded as the reference; the CTest world simulation on a small world
    (a few GB at most); the prompt's 64 × 64 cells / ≥ 50 GB run opt-in (`GFX_RUN_BENCHMARKS=1`); IO measured against an own
    unbuffered sequential read of the same files? *Recommended: yes.*
17. **Virtual-texture tiles**: 128 + 2 × 4 border (136 stored) in an atlas pool by default; sparse commitment of the pool
    measured in AM6 (sparse blocks of 256 × 256 BC texels do not align with 136-texel tiles; a 120 + 8 layout would) and kept if
    it wins? *Recommended: yes.*
18. **Cluster codec**: meshopt default; DGF implemented and benchmarked only if its SDK builds with MinGW GCC and its license is
    on the allow-list, else stopped at the interface with the reason? *Recommended: yes.*
19. **Format schema**: C++ modules as the source of truth for every GPU-visible record, a build-time tool generating the GLSL
    declarations (no separate schema language, no Python at build time)? *Recommended: yes.*
20. **Out of scope for now**: a renderer library, audio output, runtime virtual textures (terrain blending), OpenUSD/3D Tiles,
    DirectStorage, pack signatures (needs a signature library), mobile targets? *Recommended: yes; each later on request.*

---

## 15. Plan

Each phase compiles, passes its tests in Debug and Release (on both GPUs where it touches the GPU), has its benchmark results,
is reported and validated before the next. The user commits.

| Phase | Content | Checked by |
|---|---|---|
| **AM0 Foundations and core** (prompt phase 1) | targets, options, decoupling; enums, handles, errors; `AssetGuid` + redirects; asset table (SoA, hot word); `AssetHandle`/`AssetReference`; epochs; MPMC queue, SPSC rings; `Task<T>`; registry and type descriptions; state machine; placeholders; requests (dedup map, priorities, deadlines, cancellation, batches), bundles, `pump()` with an in-memory test loader; Google Benchmark fetched | unit + 16-thread concurrency tests, allocation test, resolve/submit micro benchmarks |
| **AM1 Storage** (phase 2) | VFS (mounts, overlays, normalization, traversal rejection), `.gfxpack` reader/writer, zstd/LZ4 chunks, XXH3, IO backends (completion port, thread pool, mapped, fault-injecting), coalescing; docs/asset-formats.md (pack) | pack round trips, fuzzed readers, IO throughput vs own sequential read |
| **AM2 Pipeline and residency** (phase 3) | stages, scheduler, budgets, dependency graph (CSR, order, cycles), residency manager (tiers, clock lists, cost, pins), governor, `GpuSink` + `NullGpuSink` + `SimulatedGpuSink`, stall detector, lifecycle histograms | chaos tests, allocation test, shutdown with 10 000 in flight, `pump()` cost at 100k assets |
| **AM3 Graphics bridge** | `GraphicsGpuSink` (staging ring, copies on the application's recorder or a transfer queue, timeline fences, sparse commit, timestamps), frame-delayed destruction, texture/buffer GPU objects | both GPUs with validation, sparse on/off, end-to-end load of a test type to the GPU |
| **AM4 Cooker core, textures, shaders, blobs** (phase 4, first half) | importer interfaces, registry, conformance harness, texture adapters (stb_image, OpenEXR, DirectXTex, libktx), encoders (BC1–BC7/BC6H, ASTC, UASTC + zstd), shader and blob adapters, derived-data cache, `.meta`, variants, `gfx_asset_cooker`, `gfx_add_assets()`, runtime texture/shader/blob types; license audit + SBOM | deterministic cook (two thread counts), conformance + swap tests, license audit, end-to-end through both sinks |
| **AM5 Scenes, meshes, materials, audio, physics data, hot reload** (phase 4, second half) | scene adapters (animation importer generalized; Draco; meshopt decode), mesh optimization and encoding, mesh/material types, audio adapters + streaming, physics data types (`gfx::assets_physics`), `.gfxanim` and `.uiatlas` types, file watcher + recook + atomic swap | conformance, swap tests (cgltf ↔ assimp), `.gfxanim` byte-identical, hot-reload tests, audio underrun counter on a fake consumer |
| **AM6 Virtual textures** (phase 5) | tiled sources, streamed tile cooking, `.gfxvt` + KTX2 exporter, provider (page table, pool, cache, feedback, scoring, bias, fallback chain), GLSL include + readback, validator, metrics | validator, "no missing tile" checked on the CPU every frame and by GPU sampling on both GPUs, frames-to-resolve |
| **AM7 Virtualized geometry** (phase 6) | cluster LOD builder, monotonic enforcement, `GeometryPack` writer/reader (graph first, chunks, footer), quantization, codecs (meshopt, DGF if possible), provider (pool, bitset, requests, failure states, retries, quarantine), traversal include, validator, glTF exporter | validator, no holes/cracks (cut validity on CPU and GPU), chaos (failed pages keep the previous LOD), page latency, graph-format and codec benchmarks recorded |
| **AM8 World streaming and the simulation** (phase 7) | cells, manifests, `WorldPosition`, sources, policy, cell states, time-sliced activation, fast travel, cancel/reverse, persistence hook, memory guard, Hilbert layout + seeks report; `gfx_world_simulation` (seeded world, scripted paths, report) | zero cell-not-ready-on-entry at every speed, hitch report, latencies |
| **AM9 Examples and migration** | **separate examples** (user, 2026-12-06), each windowed with a metrics HUD (gfx::ui), launch.json entries (Debug and Release) and a scripted CTest run: the asset manager's basics (typed load, bundle with progress, hot reload); **virtual texturing** (a virtual-texture terrain: feedback, residency, page-table copies, mip bias under pressure); **virtual geometry** (a large cluster-LOD mesh streamed into the geometry pool and drawn from it: LOD cut, pages, residency); **world streaming** (a cooked world of cells streamed around a moving camera: cell states, fast travel, the memory guard); a **virtualized world** (user, 2026-12-13: cells streamed on virtualized geometry and virtual texturing, every mesh — the terrain too — drawn from the cut, no level-of-detail system of its own); and **a final open world combining all of them with physics on the GPU (GPU XPBD) and animation** (user, 2026-12-13: streamed cells' collision shapes through the physics activator, characters with IK and active ragdolls, balls colliding with the streamed world); migration of §10's loaders; the lint; docs/asset-migration.md | scripted runs with validation on both GPUs, lint green |
| **AM10 Profiling, optimization, gates, documentation** (phase 8) | baseline, traces, top bottlenecks fixed with before/after, gates, allocation test on the macro run, simulated soak, `PERFORMANCE.md` section, README section, architecture.md section with diagrams, formats complete, the acceptance list checked item by item | every §12 target met or explained with profile evidence |

### AM0 as built (2026-11-30)

**Built.** Target `gfx::assets` (`source/assets/`, option `GFX_BUILD_ASSETS`, ON by default since AM0 was accepted; OFF
while it was built: two other sessions built and tested in this checkout meanwhile), on `gfx::core` and the profiler only (checked by
`gfx_require_decoupled` and the import scan `AssetsDecoupling.RuntimeImportsOnlyCoreAndAssets`):

- `gfx.assets.enums` (AssetSubsystem "gfx::assets", AssetState, RequestPriority, AssetErrorCode; constants),
  `gfx.assets.handles` (AssetGuid: constexpr parse, `_guid` literal checked at compile time, hash, 8-4-4-4-12 formatter;
  `AssetHandle<Type>` = core `Handle<AssetTag<Type>>`, UntypedAssetHandle), `gfx.assets.errors` (AssetError value with a
  static message; AssetManagerError exception listing every problem; throw_unsupported).
- `gfx.assets.foundation`: BoundedQueue (Vyukov MPMC), SpscRing, IndexStack (intrusive MPSC stack: push of one index or a
  pre-linked chain with one compare-and-swap, take-all with one exchange), ShardedCounter (32 cache-line shards, thread
  shard chosen once in a .cpp), Task<Value> (eager coroutine, symmetric transfer to its awaiter, exceptions to result()).
- `gfx.assets.core`: `:types` (AssetTypeId = FNV-1a 64 of the name, AssetType concept, DecodeInput, AssetTypeOptions,
  type-erased AssetTypeOperations: decode in place catching std::bad_alloc → OUT_OF_MEMORY and anything else →
  DECODE_FAILED), `:source` (AssetKey, SourceLocation, AssetSource, MemoryAssetSource with injected read failures and
  latency, AssetRedirects with chains followed at construction and cycles/duplicates/nil GUIDs refused together),
  `:manager` (RequestOptions, configuration, statistics, BundleProgress, AssetInformation, UntypedAssetReference,
  AssetReference<Type>, Bundle, AssetCompletion awaitable, AssetManager with request/request_batch/request_bundle,
  progress, get, state, error, load_async, completion, pump, evict_unreferenced, set_redirects, statistics, information).
- `manager.cpp`: slot chunks of 4 096 (structure of arrays: 64-bit hot word = generation 8 | state 8 | type 8 | payload 32;
  reference counts with a dead bit; pending and completion links; priority and deadline as atomic minimums; cold key,
  location, error; owning-thread links and frames), per-type payload chunks of 256 that never move, the pump (reclaim →
  completions → pending (reversed to request order; cancellation of unreferenced QUEUED slots) → dispatch by priority,
  then deadline, then request order, within `jobs_in_flight` and `dispatches_per_frame` → completions → coroutines).
- Tests: `gfx_assets_tests` (33: 11 foundation, 19 manager, 3 concurrency), `gfx_assets_allocation_tests` (1),
  AssetsDecoupling (1), `AssetBenchmark.Smoke` (1, label example); core `JobSchedulerTest.ReservedStartedWorkRunsAndFinishesInAnyOrder`.
  Micro benchmarks `gfx_asset_benchmark` (Google Benchmark 1.9.5, fetched and pinned: `gfx_require_google_benchmark()`).

**Deviations, for validation.**

1. **Deduplication by source entry, not a lock-free hash map.** The first version kept a lock-free open-addressing map of
   (GUID, variant, type) whose keys were never removed (a key's slot word was replaced on eviction). The batched-request
   benchmark found the flaw: every distinct GUID ever requested stays in the map, which fills and then refuses requests
   (16.8 µs a request in Debug after eight batches of new GUIDs). A lock-free open-addressing map that also deletes keys
   cannot keep two concurrent first requests of one key from claiming two buckets (both load it) without a lock or
   forwarding slots. So the source numbers its assets (`SourceLocation::entry`: dense, stable, one per GUID and variant —
   what a pack's table of contents does anyway), the request locates the asset (a table-of-contents lookup, lock-free for
   packs) and takes the slot in that entry's word, or puts a new one there with one compare-and-swap; eviction clears the
   word. Exact deduplication, nothing grows with the GUIDs ever requested
   (`FarMoreAssetsThanSlotsLoadInTurnWithoutRefusals`: 10 000 assets through 64 slots, none refused). A GUID the source
   does not know, or of another type than requested, gets a slot of its own that fails at the next pump (not deduplicated:
   nothing to load). The request path therefore includes the source's lookup (MemoryAssetSource: a shared SRW lock and a
   `std::map`, a test source).
2. **Completions through an intrusive MPSC stack, not per-worker SPSC rings**: the workers belong to the application's
   JobScheduler and have no stable index; one compare-and-swap per completion, one exchange per pump. SpscRing is built and
   tested for the IO thread (AM1).
3. **Reclamation by frames**: an evicted asset's payload and slot are reused `reclamation_frames` pumps later (default 2,
   at least 1); a pointer from get() is valid until the end of the frame it was taken in, and a thread that needs it longer
   holds a reference. No per-thread epochs.
4. **`AssetState::FAILED` is `LOAD_FAILED`**: `FAILED` is a Windows header macro (CompilationCheck.NamesDoNotCollideWithPlatformMacros
   caught it).
5. **Changes outside the library**: `gfx.core.jobs` — `JobScheduler::reserve(started)` (virtual, no-op by default;
   ThreadJobScheduler grows its slots, free list and queue) and ThreadJobScheduler's queue of started work as a ring (its
   `std::deque` allocated a block every 128 started jobs); both found by the allocation test, which failed once under a
   parallel CTest run when more jobs were outstanding than during its warm-up (the manager now reserves its jobs in flight,
   and each type's free-payload list grows with its payload chunks). The profiler gained `ProfilerCategory::ASSETS` (nine
   categories).
6. **Metadata per asset: 191.5 bytes** at 65 536 assets (`AssetManagerStatistics::metadata_bytes`; slot chunks, entry
   words, chunk pointer arrays, free list), above the prompt's 128: to be narrowed in AM10 (frames and deadlines in 32
   bits, the location's size duplicated in `bytes`, error messages as indices, owning-thread fields packed).

**Measured** (Release, i9-14900HX, Windows 11, GCC 16.1; `gfx_asset_benchmark --benchmark_repetitions=5`, medians):

| Metric (§12) | Target | Measured |
|---|---|---|
| resolve, one handle / 100 000 handles in random order | ≤ 5 ns | 1.68 ns / 2.80 ns |
| resolve, 16 threads (mean; per batch of 256: p50, p99, p99.9) | ≤ 15 ns p99 | 4.03 ns; 3.1, 5.9, 12.5 ns |
| request, deduplicated (request + release) | ≤ 200 ns | 59 ns |
| request, new, batched (1 024 per batch, amortized) | ≤ 1 µs | 66.8 ns |
| pump(), 100 000 live, 17 published a frame (their reads and decodes inline) | ≤ 0.2 ms | 2.0 µs |
| heap allocations per steady-state frame (jobs inline and on 4 threads) | 0 | 0 |
| metadata per asset | ≤ 128 B | 191.5 B (AM10) |

Debug and Release: every asset test passes (41 with the core scheduler tests and the naming check, in build/assets-debug and
build/assets-release), the stress tests ran repeatedly at `-j 16`; the whole project's suites (assets off) pass with the
core and profiler changes: Debug 1819/1819 (821 s), Release 1819/1819 (777 s).

### AM1 as built (2026-11-30)

**Built.** Module `gfx.assets.storage` (in `gfx::assets`, re-exported by `gfx.assets`): `:codecs` (XXH3 64/128 through
xxHash 0.8.3, zstd and LZ4 1.10 block compression — exact-size decompression into the caller's memory, a zstd context
per thread, nothing allocated per chunk), `:paths` (normalization into a caller buffer, ASCII case folded, refusals per
`PathProblem`), `:pack` (`.gfxpack`: docs/asset-formats.md; `PackView` validating header, checksums, section table,
records, order, references, chunk limits and the 255× expansion limit once; `decode_chunk()`; deterministic `PackWriter`
to a file or to memory), `:io` (`IoBackend`: submit/poll/wait from one driving thread, positional `read()` from any;
`CompletionPortIoBackend`, `ThreadPoolIoBackend`, `FaultInjectingIoBackend` deciding failures and damage by seed in
submission order, `MappedFile`, `AlignedBuffer`, `plan_reads()`), `:filesystem` (`VirtualFilesystem`: pack mounts read
or mapped, unbuffered by default, directory mounts listed; priorities and mount points; winners in an immutable snapshot
published by an atomic pointer, lookups lock-free; entry numbers once per GUID and variant; reads staged through a
caller's `ReadScratch`), `:pack_source` (`PackAssetSource`: the manager's source, reading into per-thread memory).
Plain translation units behind std-free headers: `native_files` (Win32 overlapped files with a per-thread event, long
paths, completion ports, mappings; POSIX open/pread/mmap elsewhere, untested here) and `codecs`. Dependencies fetched and
pinned: `gfx_require_lz4()`, `gfx_require_xxhash()` (their libraries only; xxHash ahead of LZ4 on the include path: LZ4's
`lib/` holds an older `xxhash.h`). Tests: 17 storage tests in `gfx_assets_tests`, `gfx_assets_fuzz_tests` (2),
`AssetBenchmark.IoSmoke`; micro benchmarks for XXH3, chunk decompression, pack lookups, path normalization, read planning;
`gfx_asset_io_benchmark`.

**Deviations, for validation.**

1. **Reads are synchronous on the decoding worker for now**: `PackAssetSource::read()` makes one positional read of the
   entry's chunks and decompresses them in the job. The asynchronous IO stage (requests sorted and merged by
   `plan_reads()`, submitted by an IO thread, completions handed to decoders) belongs to AM2's pipeline; the backends'
   queue interface and the planner are built and tested now.
2. **Unmounting hides, files close with the filesystem**: unmounted packs stay open and old snapshots stay in memory until
   the filesystem goes (mount changes are rare; a lookup made just before an unmount never reads a closed handle). At most
   256 mounts per filesystem.
3. **Directory mounts serve paths only**: loose files have no GUID until the cooker's `.meta` sidecars (AM4).
4. **Case-insensitive lookups fold ASCII letters only** (no Unicode case folding); **`PathProblem::ROOTED`**, not
   `ABSOLUTE` (a `<windows.h>` macro).
5. **Not built**: pack signatures (a signature library, Q20), trained zstd dictionaries (the cooker's choice in AM4: an
   optional section), io_uring and DirectStorage (Q5).
6. **The path index is checked against its entries** (each record's hash = its entry's path's hash): found by the fuzzer,
   whose resealed mutations produced packs that parsed but whose index pointed at paths it did not hash.

**Measured** (Release, Micron NVMe 512 GB, i9-14900HX; `gfx_asset_io_benchmark --size 2048`, unbuffered, the file just
written — the drive's own cache may hold part of it):

| Read | MB/s | Share of the device's best |
|---|---|---|
| device's best sequential read (512 KiB, 16 in flight) | 6 718 | 100 % |
| completion port, 128 KiB, 8 / 16 / 32 in flight | 5 224 / 6 694 / 6 702 | 77.8 / 99.7 / 99.8 % |
| completion port, 128 KiB random, 32 in flight | 6 246 | 93.0 % |
| thread pool, 128 KiB, 8 / 16 / 32 in flight | 5 071 / 6 687 / 6 699 | 75.5 / 99.5 / 99.7 % |

The prompt's "≥ 90 % at 128 KiB and queue depth 8 or more" holds from 16 in flight (the backends' default is 32); at 8 the
drive is not saturated. Micro (Release, medians): XXH3 34 GiB/s; one chunk decompressed — zstd 1.66/1.86/1.77 GiB/s at
64/128/256 KiB (ratio 6.5 on text-like data), LZ4 2.72/3.46/3.18 GiB/s (ratio 2.5); a GUID among 100 000 pack entries
94 ns; a path normalized 71 ns; 1 000 ranges planned 24.5 µs. Fuzzing: 160 000 mutated packs (`GFX_FUZZ_ITERATIONS=10000`)
refused or read safely, every refusal kind reached.

### AM2 as built (2026-12-01)

**Built.** In `gfx::assets` (no new dependency):

- `gfx.assets.foundation:histogram` — `LatencyHistogram` (log-linear buckets: exact below 16 ns, then 16 per power of two up
  to 2^43 ns; a relaxed atomic add per value, any thread; percentiles within 1/32) and `LatencySummary` (count, mean, p50,
  p90, p99, p99.9, maximum).
- `gfx.assets.core:gpu` — the `GpuSink` interface (buffers and textures as typed handles `GpuBufferHandle`/`GpuTextureHandle`,
  staging allocations valid until `submit()`, copies, `submit()` → `GpuFence` (the previous fence plus one when copies were
  recorded), `completed()`, `destroy()` deferred until every submission made before it completed, `begin_frame()`,
  capabilities and statistics), `GpuUploadContext` (the frame's staging budget applied; the first allocation of a frame is
  never refused by it), `UploadResult`, `NullGpuSink` (no GPU: numbers, counts, every submission complete at once) and
  `SimulatedGpuSink` (objects in a table with generations, staging regions per frame in flight reused only once their copies
  completed, fence latency in frames, a memory limit, injected creation failures, misuse counted instead of failing, buffer
  contents kept on request).
- `:types` — optional members detected by concepts: `upload(GpuUploadContext&) noexcept -> UploadResult` and
  `release_gpu(GpuSink&) noexcept` (`GpuAssetType`), `memory_bytes() const noexcept` (`MeasuredAssetType`); `DecodeInput`
  carries the asset's dependency handles; `AssetTypeOptions` gains `cpu_budget` and `gpu_budget`.
- `:source` — `AssetDependency` {GUID, variant, `AssetDependencyFlag::HARD`}, `dependencies()`; the asynchronous fetch
  interface (`fetches_asynchronously()`, `submit_fetches()` writing each accepted request's token, `wait_fetches()`, `expand()` on
  a worker, `release_fetch()`, `fetches_in_flight()`); `MemoryAssetSource` declares dependencies and fetches asynchronously on
  request (latency, capacity).
- `:residency` — `ResidencyProvider` {`residency_name()`, `usage(tier)`, `shrink(tier, bytes, pressure)`} and
  `ResidencyGovernor` (usage summed per tier, pressure NORMAL / HIGH above the high-water share / CRITICAL at the budget,
  providers asked in the order added for the excess above the high-water mark); the `AssetManager` is a provider of its cached
  assets.
- The manager's pipeline (`manager.cpp`): QUEUED → READING (an asynchronous source's fetch on the **IO thread** — or in
  `pump()` with `io_thread = false` —, batches of 64, waiting slots kept in dispatch order; a synchronous source is read by
  the job) → DECODING (a job; `expand()` or `read()`, then the decoder) → UPLOADING (decoded: its hard dependencies, then
  `upload()` within `upload_bytes_per_frame` and `uploads_per_frame`, then the fence of its copies) → READY. Dependencies are
  requested when an asset starts loading (hard ones at its priority and deadline, soft ones at LOW at most), held in blocks of
  4, 16 or 64 handles that never move, released with the asset (or at once when it fails); a dependency's depth is propagated
  and a chain deeper than `MAXIMUM_DEPENDENCY_DEPTH` fails (`DEPENDENCY_DEPTH`), so do the assets waiting on it
  (`DEPENDENCY_FAILED`). Budgets (`AssetBudgets`): CPU and GPU bytes in total and per type (cached unreferenced assets evicted
  first — those only ever requested at PREFETCH before the others —, else the load waits, CRITICAL goes over and counts as an
  overcommit), IO bytes per frame. Pins (`pin()`/`unpin()`). Latencies of every stage, per priority and per type. Stall
  detection (pumps above `stall_threshold`, 100 µs by default, counted and logged at INFORMATION; requests too with
  `measure_requests`). The destructor stops the IO stage (unfetched loads and fetches in flight end CANCELLED, not logged),
  finishes the jobs, releases GPU parts through the sink, reports leaks without counting the manager's own references
  (dependencies, pins).
- Storage: `.gfxpack` minor version 1 — optional sections `DEPENDENCIES` (32-byte records) and `DEPENDENCY_RANGES` (one
  8-byte range per entry, compressed sparse rows), validated (both or neither, consecutive ranges, at most
  `MAXIMUM_ASSET_DEPENDENCIES`, GUIDs set, known flags, no entry depending on itself) and written only when an entry declares
  any (packs without dependencies keep their four sections); `PackView::dependencies()`. `VirtualFilesystem` gains
  `stored_range()`, `stored_uncompressed()`, `verify()`, `expand()`, `dependencies()`, `io()`. `PackAssetSource` fetches
  asynchronously by default (`PackAssetSourceDescription`): each batch's entries located, sorted and merged into reads
  (`plan_reads()`: gap 64 KiB, reads up to 2 MiB), staged in pooled aligned buffers (powers of two from 64 KiB), submitted to the
  filesystem's backend; a read's completion completes every fetch it covers; entries stored uncompressed are checked and handed
  over in their staging buffer (no copy), the others decompressed by the worker; mapped packs complete at once.
- Tests: `pipeline_test.cpp` (19: histograms; fetches through the IO thread and through the pump; injected fetch failures and
  the retry; hard and soft dependencies, failures, unknown ones, a cycle, shared dependencies loaded once, pack dependencies
  round trip and loaded, damaged dependency sections; uploads with fence latency, staging budgets over frames, failed uploads and
  creations with everything released at shutdown, types with a GPU part without a sink, the null sink; stalls; merged pack reads
  handed over in place, read and mapped; compressed entries expanded by workers; chaos — a pack under 5 % failures, 5 % damage
  and 300 µs latency, meshes with dependencies, a sink failing every seventh creation with little staging, tight budgets, 400
  frames of random requests and releases —; shutdown with 10 000 loads through the IO thread), `residency_test.cpp` (8: CPU
  budgets evicting before admitting, loads waiting over budget unless CRITICAL, type budgets, IO bytes per frame, PREFETCH-only
  first, pins, the governor's pressure and order, the manager as a provider), allocation test of the whole pipeline (0
  allocations in 300 frames after 400: IO thread, four workers, dependencies, uploads with fence latency). Each passed three
  times in a row at `-j 16` in Debug and Release (95 tests of the asset trees).

**Deviations, for validation.**

1. **Eviction order without clock lists or a cost score**: cached assets are evicted least recently released first, those
   only ever requested at PREFETCH before the others (two intrusive lists); an eviction inspects at most 1 024 of them and a
   pump skips at most 64 loads over a type's budget, so neither grows with the cache. A cost-aware score (reload cost ÷ bytes)
   waits for AM10's measurements.
2. **Dependencies requested at load start, not loaded in topological order**: an asset's own fetch and decode run while its
   dependencies load; it is READY (and uploaded) only once its hard ones are. Levels are filed and dispatched in the same pump.
   Cycles are caught at run time by depth (the cooker will refuse them in AM4).
3. **The fence contract**: the manager gives the copies recorded in a pump the fence `previous + 1` before calling
   `submit()`, so a sink must number its submissions that way (both sinks do; a sink that does not is logged once, CRITICAL).
   Sparse page commits are not in `GpuSink` yet (AM6, with virtual textures).
4. **The IO thread waits 250 µs at most for completions while fetches are in flight**: a request dispatched meanwhile waits
   that long to be submitted (an idle IO thread sleeps on an atomic and wakes at once). Decode jobs are started by the IO
   thread; a two-arrival byte per slot orders the ticket's store before the completion the owning thread reads.
5. **`UploadStatus` {DONE, DEFERRED, FAILURE}**: `FAILED` is a `<windows.h>` macro (the platform-macro check caught it); a
   "recorded" status is not needed (the context knows whether copies were recorded). Without a sink, types with a GPU part are
   READY without one (tools, servers).
6. **Costs that grew** (Release medians): a new batched request 66.8 → 100 ns (its request time is read), `pump()` with
   100 000 live assets and jobs inline 2.0 → 5.9 µs, metadata per asset 191.5 → **253.5 bytes** (dependency block, fetch token,
   job ticket, four 32-bit timestamps, CPU/GPU bytes, pins, upload fence) — all within their targets but the metadata, which
   AM10 narrows (timestamps and frames in 32 bits, cold fields moved out of the slot chunk).
7. **Three earlier tests adjusted**: AM0's shutdown test reads with 2 ms of delay instead of 50 µs (in Debug a pump now takes
   long enough for 64 reads of 50 µs to finish inside it: 7 runs in 200 found no load in flight); AM0's 16-thread stress test
   paces its requesting threads with the pump (a new frame every 32 requests: under the full suite's load in Release they
   finished before enough loads ran — 486 READY for a floor of 1 000; paced, 60 runs in 12 parallel processes pass); AM1's
   fault-injection test reads entries unmerged (a merged read's fault fails every entry it covers).

Whole project with the assets on: Debug 1 904/1 904 (726 s); Release 1 903/1 904, the stress test above, which passes since
its pacing (both trees' asset tests rerun: 91/91 each).

**Measured** (Release, i9-14900HX; `gfx_asset_benchmark`, medians of 3–5):

| Metric | Target | Measured |
|---|---|---|
| `pump()`, 100 000 live, 17 loads a frame through the whole pipeline (IO thread, 4 workers, a hard dependency each, uploads to the null sink), frames 1 ms apart | ≤ 0.2 ms | 15.2 µs |
| `pump()`, 100 000 live, 17 loads a frame, jobs inline | ≤ 0.2 ms | 5.9 µs |
| resolve, one handle / 100 000 handles / 16 threads | ≤ 5 / — / ≤ 15 ns | 1.65 / 2.67 / 4.06 ns |
| request, deduplicated / new batched | ≤ 200 ns / ≤ 1 µs | 60.7 / 100 ns |
| a latency recorded | — | 7.1 ns |
| heap allocations per steady-state frame, whole pipeline | 0 | 0 |
| metadata per asset | ≤ 128 B | 253.5 B (AM10) |

### AM3 as built (2026-12-01)

**Built.** Target **`gfx::assets_graphics`** (`source/assets/graphics/`, option `GFX_BUILD_ASSETS_GRAPHICS`, ON when the assets and
the Vulkan backend are built; on `gfx::assets` and the graphics library, forbidden platform, UI, physics and animation; import
scan `AssetsDecoupling.GraphicsBridgeImportsOnlyGraphicsAndAssets`, the runtime's scan now excludes `graphics/`), module
**`gfx.assets.graphics`** (`export import gfx.assets; export import gfx.interface;`): **`GraphicsGpuSink`** —

- objects in a table with generations (gfx buffers, images and their views owned there), made with CONCURRENT sharing (any
  queue family, no ownership transfer), as copy sources and destinations (readbacks, moves; textures sampled), storage buffers
  and textures' views registered in the bindless table; `buffer()`, `image()`, `view()` give the renderer the gfx objects of
  the handles asset types keep;
- staging: one persistently mapped HOST_UPLOAD buffer, a region per frame in flight, reused only once the copies of the frame
  that last used it completed (else `allocate_staging()` refuses and the uploads wait a frame); the largest allocation that can
  succeed is the region (`GpuUploadContext::largest_staging()`, new: types split larger copies — buffer ranges, texture bands
  of rows);
- copies recorded into command buffers of a pool per region, on the sink's queue (`queue_type`, TRANSFER by default — the
  graphics family itself on a GPU with one family); a texture moves to TRANSFER_DESTINATION before its first copy of a
  submission (from UNDEFINED, or SHADER_SAMPLED_READ keeping what earlier uploads wrote) and to SHADER_SAMPLED_READ when the
  submission is made; each submission signals the sink's timeline semaphore with the previous value plus one (the fence
  contract), `completed()` reads it; a submission that fails is signaled from the CPU and logged (its copies are lost, nothing
  waits for ever);
- destruction held until the submissions made before it (the open recording's included) completed, then the device's deleter
  waits for the GPU's other uses;
- `uploads_wait(stages)`: the timeline wait an application's submission adds before using uploaded objects (already reached,
  it gives the memory dependency); the destructor submits what was recorded and waits for every submission.

Tests `gfx_assets_graphics_tests` (17: 4 scenarios × every GPU × copies on the transfer and on the graphics queue, with the
validation layers, + a refused description): 20 meshes uploaded in parts through 8 KiB of staging a frame and read back
byte for byte; textures of seven levels and three layers (and a 256 × 256 one uploaded in bands through 128 KiB) read back
texel for texel at every level and layer; evicted assets' buffers and textures destroyed once the GPU is done, nothing
counted; the whole path — a pack on disk read through a completion port by the IO thread in merged reads, decoded on four
workers, uploaded, read back from GPU memory (Debug 1 922/1 922, Release 1 922/1 922 with the whole project). A mutation check: without the sink's final texture transition the validation
layers report the layout at the next submission and the test fails.

**Deviations, for validation.**

1. **No sparse commits and no GPU timestamps yet**: `GpuSink` has no page-commit operation (sparse textures are refused at
   `create_texture()` with UPLOAD_FAILED); they come with virtual textures (AM6), where they are exercised. GPU timestamps of
   the uploads (through the profiler bridge's `GpuTimer`) wait for AM10's profiling; the CPU scope "Assets: GPU submit" exists.
2. **Copies on the sink's own queue, not on the application's recorder**: the sink records and submits on a queue of the
   device (transfer by default); the application orders its use with `uploads_wait()`. Recording into the application's
   command buffer (one submission less) can be added when a renderer wants it.
3. **The texture state is per texture, not per subresource**: a whole texture moves to TRANSFER_DESTINATION and back around
   a submission that writes any part of it. A texture sampled while later parts of it upload (progressive textures) needs the
   per-tile scheme of AM6.
4. **New API in the runtime**: `GpuUploadContext::largest_staging()` (found by the tests: a 256 KiB level through 128 KiB of
   staging a frame never uploaded — the asset stayed UPLOADING; types must split larger copies).

### AM4.1 as built (2026-12-01): the import side's core, shaders, blobs, images

AM4 is built and committed in four steps (a deviation from one phase: four large library integrations): **AM4.1** the
import side's core with the adapters over libraries already in the project; AM4.2 textures cooked to KTX2 with mip levels
and block compression (KTX-Software, DirectXTex, OpenEXR); AM4.3 the derived-data cache, `.meta` sidecars, variants,
`gfx_asset_cooker` and `gfx_add_assets()`; AM4.4 the license audit and the SBOM.

**Built (AM4.1).** Target **`gfx::asset_import`** (`source/assets/import/`, option `GFX_BUILD_ASSET_IMPORT`; tools only; on
`gfx::assets`, private stb_image, glslang, SPIRV-Cross, nlohmann/json — each in a plain translation unit behind a std-free
header —; decoupled from graphics and the other libraries), module **`gfx.assets.import`**:

- `:context` — `ImportError` {`ImportErrorCode`, message, path}, `Diagnostics`, `ImportLimits` (bytes, pixels, dimension,
  nesting), `ByteSource`, `FileSource` (references resolved next to the referencing file, then in search directories,
  lexically normalized and refused outside the root; every file read listed: what a cooked asset depends on),
  `ImportContext` (files, diagnostics, `std::stop_token`, limits);
- `:imported` — `ImportedTexture` (shape, `TextureFormat` = Vulkan formats, color space, texels level after level),
  `ImportedShader` (a `ShaderAsset` and the files included), `ImportedBlob`; their settings;
- `:importer` — `ImporterInformation` (identifier, kind, version, library, library version, SPDX license, extensions,
  signatures, capabilities), `Importer<Imported, Settings>` (`probe()`, `import()` noexcept → `std::expected`);
- `:registry` — `ImporterRegistry`: a pinned importer alone, else CERTAIN probes then POSSIBLE ones in order, NOT_THIS_FORMAT
  and UNSUPPORTED passing to the next; choices noted; `kind_of()`; `with_builtins()`;
- `:adapters` — **texture.stb_image** (PNG 8/16 bits, JPEG, TGA, BMP, HDR: RGBA8 sRGB by default, or R8/R8G8 kept;
  R16G16B16A16; R32G32B32A32 floats; limits checked from the header before decoding), **shader.glslang** (GLSL and HLSL to
  SPIR-V 1.6 for Vulkan 1.3, stage from the settings or the extension, definitions, includes through the FileSource;
  reflection by SPIRV-Cross: bindings with their variables' names, push-constant bytes, specialization constants with names
  and defaults, workgroup size; compiler errors INVALID_CONTENT with glslang's log), **blob.json** (canonical: keys sorted,
  no whitespace; depth limited), **blob.binary**;
- `:cook` — `cook_blob()`, `cook_shader()`.

Runtime (in `gfx::assets`): module **`gfx.assets.types`** — `BlobAsset` and `ShaderAsset` (decoders validating everything,
deterministic writers `write_blob()`/`write_shader()`, `blob_schema()`); formats in docs/asset-formats.md. Enumerations
ImportKind, ImportErrorCode (the design's list + `INVALID_CONTENT`), ProbeResult, ImporterCapability, **TextureFormat** (sparse:
Vulkan numbers and names, as KTX2 stores them), TextureColorSpace, ShaderAssetStage, ShaderBindingKind, ShaderConstantKind,
ShaderSourceLanguage. **`GpuTextureDescription::format` is now a `TextureFormat`** (AM3 took a graphics `Format` value): the
graphics bridge maps it to gfx's Format by name (both name their formats as Vulkan does); `texture_format_block()` and
`texture_level_bytes()` size textures in the runtime.

Tests `gfx_asset_import_tests` (10): a **conformance harness** every importer passes (its corpus imported and probed,
deterministic, the same on eight threads, cancelled, refused one byte over the limit, safe on 48 truncations and 300
mutations of each source); images written here byte by byte (PNG with stored deflate blocks, TGA, BMP, Radiance HDR) read
texel for texel; limits before decoding; a compute shader's whole interface; includes inside and outside the root; HLSL;
compiler errors; canonical JSON; the registry's choices; damaged cooked shaders and blobs refused; cooked assets loaded by the
AssetManager.

**Deviations, for validation.**

1. **AM4 split into four committed steps** (above).
2. **No JPEG content test**: the tests write their images themselves (no image writer is fetched); JPEG decoding is stb_image's
   and is covered by its probe and refusal tests only. stb_image_write (same repository) would add it.
3. **`ImportErrorCode::INVALID_CONTENT`** beside the design's codes: a shader that does not compile is well-formed text that
   is refused, neither CORRUPT nor UNSUPPORTED.
4. **Binding names are the variables' names** (`buffer Values { … } values;` reports `values`), the block's type name only
   when the variable has none.

**Found while testing.** The Radiance HDR test failed in Release only: texels past the first row were garbage and two imports
of one file differed. GCC 16's jump threading (-O2) miscompiles stb_image's flat HDR loop, which a `goto` from the run-length
branch enters: the rows past the first are written at twice their offset, out of the image. The codec's translation unit is
compiled with `-fno-thread-jumps`; a toolchain defect detector (`CompilerDefect.JumpThreadingMiscompilesALoopEnteredByAGoto`,
a 100-line reproducer built at -O2) passes while the defect exists.

### AM4.2 as built (2026-12-01): textures

**Built.** Runtime (`gfx::assets`): **`TextureAsset`** in `gfx.assets.types` (`:texture`, texture.cpp) — KTX2 read through
libktx (plain translation unit `types/ktx_codec.cpp` behind the std-free `ktx_codec.hpp`), shape and texels on the CPU, a
GPU asset: `upload()` makes the texture (CUBE for six faces, VOLUME for depth) and copies image after image (level, layer,
face, slice) in bands of whole block rows no larger than `largest_staging()`, resuming in the next frames when the frame's
staging runs out; `release_gpu()`, `memory_bytes()`, `image()`, `consistent()`; `write_texture()` the deterministic writer
(docs/asset-formats.md "Cooked textures"). `TextureFormat` gains R16, R16G16, R32, R32G32, BC2, BC3, BC4/BC5 SNORM and BC6H
SFLOAT; constants `MAXIMUM_TEXTURE_LAYERS`, `MAXIMUM_TEXTURE_BYTES`, `TEXTURE_SUPERCOMPRESSION_LEVEL`,
`TEXTURE_ENCODE_BAND_BLOCK_ROWS`, `TEXTURE_WRITER`; enumerations `TextureContent`, `TextureEncoding`, `MipmapFilter`,
`BlockCompressionQuality`.

Import side (`gfx::asset_import`): **texture.directxtex** (DirectXTex: DDS with legacy and DX10 headers — BC1–BC7 blocks
kept, arrays, cubes, volumes, levels; formats TextureFormat lacks converted, BGRA to RGBA —, TGA, Radiance HDR; plain
translation unit `import/directxtex_codec.cpp`), **texture.ktx** (KTX2 through TextureAsset's reader); the texture cooker
(`texture_cook.cpp`): `TextureCookSettings` {encoding, content, generate_mipmaps, filter, quality, supercompression_level},
`cooked_texture_format()` (AUTOMATIC: BC7 for color — sRGB kept —, BC6H for floating-point color, BC5 for normal maps and
two channels, BC4 for one; BC sources that already fit stay as they are), `process_texture()` (BC blocks decoded when the
texture must change; the full mip chain made by DirectXTex's own filters — never WIC: thread-safe, sRGB formats filtered in
linear light; BOX on power-of-two sizes, else LINEAR —; normal maps renormalized; BC encoding in bands of
TEXTURE_ENCODE_BAND_BLOCK_ROWS block rows on the application's `JobScheduler`, each band on its own),
`cook_texture()` (KTX2 bytes), `decode_texture_blocks()`. Dependencies: **`gfx_require_ktx()`** (KTX-Software 4.4.0, built by
gfx as a KTX2 subset: reading, writing, zstd through the project's zstd and zlib through its miniz wrapper; its CMake project
needs Bash and git and bundles its own zstd), **`gfx_require_directxtex()`** (DirectXTex may2026 + DirectXMath jun2026 built
from their sources, no OpenMP, MinGW's DXGI headers).

Tests (all mutation-checked where they guard a path): gfx_asset_import_tests + 11 — KTX2 written and read back in seven
shapes (levels, layers, cube, volume, BC7, BC1, two channels) with and without zstd, the same bytes twice, inconsistent
shapes refused; 64 truncations and 5 000 mutations of cooked files never crash; texture.directxtex and texture.ktx through
the conformance harness; DDS levels, a BC7 cube (DDS face-major order to the asset's level-major order), a legacy DXT1 file,
a volume, BGRA converted; the swap test (TGA identical to stb_image's, HDR within RGBE's 8-bit mantissas); mip levels
(a black-and-white checker averages to sRGB 188, linear 128; 13 × 7 gets four levels; arrays, cubes, volumes); every BC
encoder within its error on smooth images; AUTOMATIC's choices; normal maps renormalized and cooked to BC5; the cooked bytes
the same on one thread and on eight (301 × 203, nine levels); cooked textures loaded and uploaded by the AssetManager through
1 KiB of staging a frame. gfx_assets_graphics_tests + 4 — `KtxTexturesAreUploadedByteForByte` on both GPUs and both queues
with the validation layers: BC7 sRGB with its chain, an RGBA cube, an R8 volume, a half-float array, BC1 of odd sizes, every
level, layer, face and slice read back as the file held it (copying every slice to z = 0 fails it).

**Found.** libktx trusts a KTX2 file's ranges: a mutated level offset sent zstd reading before or far past the file (a crash
in the damaged-file test, at two places). The reader now checks every range itself before libktx parses the file (above).
BC1's one bit of alpha makes texels under half opacity transparent black (the encoder test uses an opaque image); DirectXTex's
BC6H follows one line through RGB per block, so steep gradients in two channels at once lose up to 10 % (measured; the same
outside gfx).

**Deviations, for validation.**

1. **No ASTC or Basis Universal / UASTC encoding** (libktx's astcenc and basisu are not built): the desktop targets use BC;
   ASTC sources are kept as they are or refused when they must change; Basis-compressed KTX2 files are UNSUPPORTED. They
   come back with the platform variants, if wanted.
2. **libktx is built by gfx as a KTX2 subset** (its CMake needs Bash and git and bundles its own zstd); **KTX1 files are
   refused** (OpenGL formats).
3. **libktx is linked by the runtime `gfx::assets`** (TextureAsset's decoder runs in the decode jobs), not by
   `gfx::assets_graphics` as §2.1 said.
4. **The OpenEXR importer moves to AM4.3** (with the derived-data cache and the cooker); AM4.2 brings DDS, TGA and HDR
   through DirectXTex and KTX2.
5. **Normal maps are renormalized** for RGBA8 UNORM and RGBA32F sources only (other formats are filtered as they are).

### AM4.3 as built (2026-12-01): OpenEXR, the derived-data cache, sidecars, the cooker and gfx_add_assets()

**Built.** **texture.openexr** (OpenEXR 3.4.19 through its C++ reader over an in-memory stream; plain translation unit
`import/openexr_codec.cpp`): the first part's data window as R32G32B32A32_SFLOAT (missing color 0, missing alpha 1,
luminance Y repeated into R, G, B), scanlines or tiles, every compression OpenEXR reads (its own libdeflate and OpenJPH
built in); deep data and subsampled channels UNSUPPORTED; OpenEXR's header size limits set (65 536 a side) so a damaged
header cannot ask for gigabytes. `gfx_require_openexr()`: OpenEXR and Imath 3.2.2 fetched and pinned (Imath declared before
OpenEXR, whose own git fetch of it is then unused), static, without tools, examples, tests or installation.

Module partitions of `gfx.assets.import`:
- **`:meta`** — `AssetMeta` {guid, importer pin, texture import, cook, shader and blob settings, `AssetVariantMeta`s},
  `parse_meta()` (JSON flattened into leaves by nlohmann/json — `gfx_flatten_json()` in the plain translation unit
  json_canonical.cpp —, every field checked, unknown or wrong fields named by their path), `format_meta()` (only what
  differs from the defaults; deterministic), `meta_path()`, `generate_asset_guid()` (version 4), `settings_text()` (every
  setting of a kind, for keys). Format in docs/asset-formats.md "Sidecars".
- **`:cache`** — `DerivedDataCache` (content-addressed entries written to a temporary file and renamed: concurrent cookers
  safe; damaged entries are misses and removed; statistics), `derived_data_key()`, `hash_text()`; entries hold the files
  the import read (shader includes) with their XXH3-128 — format in docs/asset-formats.md.
- **`:cooker`** — `AssetCooker` (per source: the sidecar read, made only with `create_missing_meta`, else INVALID_CONTENT
  naming `--create-meta`; the kind from probing or the pin; each variant — the base, another source, top mip levels dropped
  — found in the cache when its recorded dependencies still hash the same, else imported through the registry, cooked —
  textures by `process_texture()` with the sidecar's settings, shaders and blobs by `cook_shader()`/`cook_blob()` — and
  stored), `write_asset_pack()` (sorted by GUID and variant; KTX2 textures stored as they are, the rest zstd; two assets of
  one key refused). `ImporterRegistry::fingerprint(kind)`; equality on the import settings.

Tool **`gfx_asset_cooker`** (`--output`, `--root`, `--cache`, `--threads`, `--depfile`, `--search`, `--create-meta`,
`--quiet`; directories walked for files with a sidecar, in sorted order; exit 1 naming the source and the reason, 2 for the
command line) and **`gfx_add_assets(<target> NAME SOURCES [ROOT] [SEARCH_DIRECTORIES] [CACHE dir|OFF] [THREADS]
[OUTPUT_VARIABLE])`** (cmake/GfxAssets.cmake): checks at configure time that each file has its sidecar, cooks at build time
with a depfile (sources, sidecars, includes) through `<build>/gfx_derived_data` by default, adds the pack to the target.

Tests: gfx_asset_import_tests + 7 — EXR in six layouts (float/half, none/RLE/ZIPS/ZIP/PIZ, scanlines/tiles, a data window
off the origin, RGB, luminance) read value for value, refused when not EXR, truncated or over the limits, through the
conformance harness, cooked to BC6H; sidecars round-tripped and every kind of mistake named; the cache found, damaged,
written by eight threads at once; the cooker (everything cooked once, then from the cache, then only what an include or a
sidecar changed — ignoring the recorded includes fails it: mutation-checked; variants with a level fewer; sidecars required
or made once); packs the same on one thread and eight and loaded through PackAssetSource and the AssetManager (both texture
variants, the shader, the blob); the pack gfx_add_assets() cooked when the test executable was built. CTest
`AssetCooker.ToolCooksTheSamePackOnAnyNumberOfThreads` (cmake/scripts/GfxCheckAssetCooker.cmake): the tool's pack the same
on 1 and 8 threads, with and without the cache; the depfile names the include and sidecars; exit 1 for a source without a
sidecar, 2 for a wrong command line. Corpus: tests/assets/cook_corpus (a PNG with a lower-quality variant, a fragment shader
with an include and a definition, a JSON blob).

**Deviations, for validation.**

1. **Small packs are not embedded** into C++ modules yet: the runtime has no in-memory pack mount (gfx_add_assets() makes
   pack files; embedding comes with such a mount).
2. **Variants are another source or fewer top mip levels** (language and quality tiers); platform variants (ASTC) follow
   AM4.2's deviation 1.
3. **Deleted sources leave no redirects**: the runtime's AssetRedirects exist, but the cooker keeps no project manifest to
   notice deletions (a later step, with world streaming's manifests).
4. **Sources are cooked one after another**; the parallelism is inside each (texture bands on the scheduler). A job graph
   over sources comes when packs grow large enough to need it.
5. **Cache keys name every importer of the kind** (the registry's fingerprint), not only the one that read the source:
   adding or upgrading any importer of a kind cooks that kind again (conservative, and known before importing).
6. **OpenEXR: the first part's R, G, B, A or Y only** (no layers, no deep data); tiled sources for virtual textures come
   with AM6.

### AM4.4 as built (2026-12-01): the license audit and the SBOM

**Built.** **`cmake/third_party.json`** — the third-party manifest: all 42 components gfx fetches, finds or ships (libraries,
build-time tools, test libraries, fonts, the toolchain's runtime), each with its version, SPDX license expression, copyright,
kind, the gfx targets using it and its downloads (the FetchContent name, location — `git+<repository>@<tag>` for git — and
SHA-256). **`cmake/scripts/GfxCheckLicenses.cmake`** — the audit: SPDX expressions parsed by a small recursive-descent
evaluator (`A OR B` needs one allowed side, `A AND B` both, `X WITH Y` allowed only as listed); the allow-list is permissive
licenses only (MIT, MIT-0, MIT-Modern-Variant, BSD-1/2/3-Clause, Apache-2.0, Zlib, BSL-1.0, ISC, Unlicense, FTL, OFL-1.1,
CC0-1.0; the exception GPL-3.0-or-later WITH GCC-exception-3.1 for the GCC runtime); cross-checks: every FetchContent
declaration of cmake/GfxDependencies.cmake is in the manifest with the same location and hash and every archive or file
download is pinned by SHA-256, THIRD_PARTY_LICENSES.md names every component, the importers' declared licenses
(`ImporterInformation::license`) are allowed; every problem listed. **`cmake/GfxThirdParty.cmake`** — the target
**`gfx_sbom`** (built with everything) writes `<build>/gfx.spdx.json` (SPDX 2.3: gfx, then each component with its version,
download location, SHA-256, license, copyright, and DEPENDS_ON / BUILD_DEPENDENCY_OF / TEST_DEPENDENCY_OF; the creation date
is the manifest's, so the same manifest gives the same bytes) by `cmake/scripts/GfxWriteSbom.cmake`.

Tests (tests/licenses): `LicenseAudit.ThirdPartyComponentsUseAllowedLicenses`, `LicenseAudit.ForbiddenAndMalformedLicensesAreFound`
(a fixture manifest: GPL-3.0-only, MIT AND LGPL-2.1-or-later and a malformed expression refused; MIT OR GPL-2.0-only and the GCC
exception accepted), `LicenseAudit.TheSbomDescribesEveryComponent`. A copy of the manifest with LZ4 relabeled GPL-2.0-only fails
the audit (checked).

**Found by the audit.** The RenderDoc in-application API header was downloaded without a SHA-256: pinned now. The GCC runtime
was named differently in the manifest and the notices: one name now.

**Deviations, for validation.**

1. **The manifest is maintained by hand** (with the build script and the notices it is checked against); the audit reads
   declared licenses, it does not scan the downloaded sources' files (a ScanCode-like scan is not built).
2. **AccessKit's Rust crates are one package**: its prebuilt archive does not carry their license texts (THIRD_PARTY_LICENSES.md
   says how to produce them); the SBOM lists AccessKit's declared expression.
3. **Dependencies fetched from git** (GoogleTest, Vulkan-Headers, volk, Vulkan Memory Allocator, SPIRV-Cross, glslang, when
   the system has none) are pinned by tag, not by hash.

AM4 (cooker core, textures, shaders, blobs) is complete with this step.

### AM5.1 as built (2026-12-02): meshes, materials and glTF scenes

AM5 is split like AM4, each step committed: **AM5.1** meshes, materials and glTF scenes; AM5.2 audio (adapters and
streaming); AM5.3 physics data (`gfx::assets_physics`) and the `.gfxanim` / `.uiatlas` asset types; AM5.4 hot reload (file
watcher, recook, atomic swap).

**Built.** Runtime (`gfx.assets.types :mesh`): **`MeshAsset`** — cooked as `GMSH` (docs/asset-formats.md "Cooked meshes"):
interleaved vertices of the attributes it holds (`MeshAttribute`: positions float32, octahedral normals and tangents snorm16,
two UV sets float16, colors unorm8, skins uint16 joints + unorm8 weights), 16- or 32-bit indices, submeshes with material
slots, bounds; both streams encoded with meshoptimizer's codecs; the decoder checks the header before decoding and the mesh
whole after; a GPU asset (vertex and index buffers, also storage buffers, copied in parts no larger than the frame's
staging); its dependencies are its material slots. **`MaterialAsset`** — 128 bytes (`GMAT`): glTF's metallic-roughness
factors, emissive strength, alpha mode and cutoff, double-sided and unlit flags, five texture slots naming its dependencies.
`write_mesh()`, `write_material()`. **`AssetManager::handle_as<Type>()`** — a dependency handle (untyped) checked against a
type (an empty handle when the asset is of another type): how a mesh reaches its materials and a material its textures.
Enumerations `MeshAttribute`, `MaterialAlphaMode`, `MaterialTexture`, `MaterialFlag`; constants `MESH_HEADER_BYTES`,
`MESH_SUBMESH_BYTES`, `MATERIAL_BYTES`, `MATERIAL_TEXTURE_SLOTS`, `NO_MATERIAL_TEXTURE`, `MAXIMUM_MESH_VERTICES`,
`MAXIMUM_MESH_INDICES`.

Import side: **`scene.cgltf`** (`SceneImporter` = `Importer<ImportedScene, SceneImportSettings>`, in the registry before the
blob importers): GLB and `.gltf` through cgltf 1.15 with its file callbacks on the `FileSource` (external buffers and images
found beside the document, refused outside the root), data URIs, sparse accessors and normalized integers
(`cgltf_accessor_unpack_floats`), **KHR_draco_mesh_compression** (Draco 1.5.9's decoder, attributes by their unique ids),
**EXT_meshopt_compression** (meshoptimizer's decoders and filters into storage the views then point at), materials (with
KHR_materials_emissive_strength and KHR_materials_unlit), images (buffer views, data URIs or files), nodes (matrices
decomposed into translation, rotation, scale); a `scale` setting. **`cook_scene()`** (`:cook`): textures once per image and
use through the texture cooker (`COLOR` sRGB, `NORMAL` BC5, `DATA` linear), materials, meshes (attributes unioned,
quantized, deduplicated, vertex cache + overdraw + fetch order per submesh), keyed `texture/…`, `material/…`, `mesh/…`;
deterministic on any number of threads. **Cooker**: a scene's parts become `CookedAsset`s under GUIDs **derived** from the
sidecar's (`derive_asset_guid()`, XXH3-128, version 8) with their **dependencies** (written to the pack's dependency
sections), and a contents blob (schema `gfx.scene.contents`) under the sidecar's GUID; the derived-data cache stores the
whole cooked scene. Sidecars gain `scene.scale`. Dependencies fetched and pinned: meshoptimizer 1.1.1 (static, runtime and
cooker) and Draco 1.5.9 (cooker only: decoder and encoder library, no tools, transcoder, glTF or plug-ins).

**Found while testing.** (1) cgltf frees each buffer view's `data` with its own allocator: the meshopt-decoded views
pointed at the reader's storage — heap corruption when the document was freed (now cleared first). (2) meshoptimizer
asserts its decoders' preconditions (`index_count % 3 == 0`, strides): a damaged mesh tripped them in Debug (and would
read past its buffers with them off) — the codec wrappers check them first. (3) meshoptimizer's index codec rotates a
triangle's corners: documented on `write_mesh()` and in the format; tests compare triangles.

Tests: gfx_asset_import_tests + 9 (GLB scenes with materials, images and nodes; external buffers and images through the
FileSource, refused without one or outside the root; sparse accessors and data URIs, line primitives skipped with a
warning, unwhole triangles refused; Draco and meshopt boxes decoded; the scene importer through the conformance harness —
moved into `tests/assets/import_conformance.hpp` — on GLB, `.gltf`, Draco and meshopt documents; MeshAsset and
MaterialAsset round trips, truncations and 3 000 mutations; scenes cooked into parts, the same on eight threads; a cooked
scene loaded through a pack and the AssetManager, the mesh's material and the material's normal texture reached through
`handle_as`), test helpers in `tests/assets/scene_writers.cpp` (Draco's encoder, meshoptimizer's encoders);
gfx_assets_graphics_tests + 4 (`CookedMeshesAreUploadedByteForByte` on both GPUs and queues through 4 KiB of staging a
frame; mutation-checked: a wrong part offset fails it).

**Deviations, for validation.**

1. **The scene's node hierarchy is imported but not cooked**: the contents blob lists the parts, not the nodes and their
   transforms (scene and world assets come with world streaming, AM8).
2. **No scene adapters over assimp or ufbx yet**, so no cgltf ↔ assimp swap test: the animation importer's adapters stay
   in `gfx::animation_import`; FBX/OBJ scenes come when they are generalized.
3. **Triangle strips, fans, lines and points are skipped** (with a warning), **morph targets are not imported**, and only
   the first set of joints and weights is read.
4. **A scene's variants are skipped** (with a warning): scene variants (fewer levels of every texture) come later.
5. **The contents blob has no dependencies**, so loading it loads no part; an application requests the parts it needs.

### AM5.2 as built (2026-12-02): sounds — importers, cooking, streaming

**Built.** Runtime (`gfx.assets.types`): **`AudioAsset`** (`:audio`; `GAUD`, docs/asset-formats.md "Cooked sounds") — PCM16
samples (short sounds, played from memory) or an Ogg Opus or Ogg Vorbis stream, with its loop region; the decoder opens Ogg
streams and checks them against the header. **`AudioDecoder`** — any sound as float frames from any frame (opusfile and
stb_vorbis in the plain translation unit types/audio_codec.cpp; PCM16 converted); `decode_audio()`, `write_audio()`,
`audio_stream_comments()`. **Streaming** (`:audio_stream`, design §10, answer 14): **`AudioStreamer`** — one decode thread per
streamer filling each open stream's ring (at least `AUDIO_STREAM_RING_MILLISECONDS`, 250 ms; chunks of 1024 frames; a pause
for loading screens); **`AudioStream`** — read by the application's audio thread without locks or allocations (`read()`, or
`pull()` into an **`AudioStreamConsumer`**, the application's mixer or device: gfx ships none), silence and one counted
**underrun** per pull when the ring runs dry before the end, ENDED or DECODE_FAILED (damaged data) states, looping over the sound's loop
region, statistics. Enumerations `AudioCodec` (stored), `AudioEncoding`, `AudioStreamState`; constants for the format, limits,
Opus, the ring and the resampler.

Import side: **audio.dr_libs** (dr_wav 0.14.6, dr_flac 0.13.4, dr_mp3 0.7.4 — WAV with its `smpl` loop and LIST INFO tags, FLAC
with its Vorbis comments, MP3), **audio.stb_vorbis** and **audio.opus** (the runtime's decoders; the stream kept for KEEP); loop
regions from the container or LOOPSTART with LOOPEND/LOOPLENGTH comments; a downmix setting; lengths checked against
`ImportLimits::maximum_audio_frames` and samples handed over chunk by chunk (memory follows the data, not a damaged header's
claim). **`cook_audio()`**: PCM16 (rounded, clamped), Opus at 48 kHz (**`resample_audio()`**: windowed sinc, 32 taps a side,
Kaiser β 8.6, polyphase table, deterministic on any number of threads; loop points scaled) through libopus + libogg in
import/opus_encode.cpp, or the source's stream kept; AUTOMATIC by length (`DEFAULT_AUDIO_STREAMING_SECONDS`, 5 s). Cooker: the
AUDIO kind, the sidecar's `audio` object. Dependencies fetched and pinned: libogg 1.3.6, Opus 1.6.1 (no programs, tests, DRED,
OSCE; SSE/SSE2 assumed, no run-time dispatch), opusfile 0.12 (no HTTP), stb_vorbis 1.22 (runtime); dr_libs (cooker); libvorbis
1.3.7 (tests only, to make Vorbis inputs).

**Found while testing.** (1) `pull()` counted an underrun per internal piece (a pull of 1 500 frames counted two): one per pull
now. (2) The decode thread checked its ring's room before the sound's end, so a stream whose last chunk filled the ring stayed
PLAYING until the consumer read: the end is checked first now. (3) Opus' build flags (C warnings added to its whole directory)
reached a synthesized `std` module: Opus is kept out of module handling. (4) In 5.1, Vorbis order puts the low-frequency channel
sixth (Opus codes it narrowly).

Tests: gfx_asset_import_tests + 14 — WAV (8, 16, 24 bits, float; `smpl` loop, LIST INFO title, downmix, the frame limit), FLAC
(verbatim frames and Vorbis comments written byte by byte, loop points from comments, a loop outside the sound dropped with a
warning), MP3 (silent frames), Ogg Vorbis (libvorbis) and Opus (the cooker's) read and kept, the three importers through the
conformance harness, the resampler against analytic sines (44.1 → 48 kHz and 44.1 → 22.05 kHz above 70 dB, a 15 kHz tone removed,
eight threads = one), cooking (PCM16 levels, AUTOMATIC's choices, KEEP refused without a stream, deterministic Opus, loop points
scaled, 5.1), AudioAsset round trips with truncations and 400 mutations per codec, streams delivering exactly what the sound
decodes to (PCM16, Opus, Vorbis), looping (PCM16 bit for bit, Opus and Vorbis within their quantization), underruns while decoding
is paused (mutation-checked: two counted before the fix), a real-time consumer of four streams, damaged data DECODE_FAILED, sixteen
streams closed while decoding, sounds cooked into a pack and played after the AssetManager loads them; gfx_assets_allocation_tests
+ 1 (`PlayingStreamsAllocateNothing`: four looping streams, decode thread and pulls).

**Deviations, for validation.**

1. **Streams decode from the sound's bytes in memory**: the AssetManager loads a sound whole (an Opus stream is about 16 KB a
   second for stereo, 3 MB for three minutes), the streamer decodes it into the ring; pages are not fetched from the pack while
   playing.
2. **No seeking while a stream plays** (a start frame when it opens).
3. **The cooker encodes Opus only**: Vorbis sources are kept or re-encoded as Opus (no Vorbis encoder in the cooker; libvorbis
   is a test-only dependency, not in the design's list).
4. **Opus is built without its SSE4.1 and AVX2 paths** (no run-time CPU dispatch), so cooked bytes do not depend on the machine;
   decoding is somewhat slower.
5. **Tags**: WAV's LIST INFO, FLAC's, Vorbis' and Opus' comments; MP3's ID3 tags are not read. FLAC streams without a length are
   refused.
6. **Looping Opus and Vorbis sounds repeat their region within the codec's quantization** (36.5 dB measured for Opus), not bit for
   bit: each pass decodes again from a pre-roll.

### AM5.3 as built (2026-12-02): physics data, `.gfxanim` and `.uiatlas`

**Built.** Runtime (`gfx.assets.types :physics_data`): **`PhysicsShapeData`** — the geometry of a collision shape (sphere,
capsule, cylinder, cone, box, convex hull points, triangle mesh, height field, compound of shapes at poses) or a tetrahedral mesh,
as plain values; `write_physics_shape()`, `read_physics_shape()` (counts checked against what remains before allocating),
`physics_shape_problem()` (static text naming what is wrong); cooked as `GPHY` (docs/asset-formats.md "Cooked physics data").
The runtime and the cooker stay free of the physics library. Bridges, each built when its library is: **`gfx::assets_physics`**
(`gfx.assets.physics`): **`PhysicsAsset`** {shape, volume} — decoding builds the physics library's `Shape` (hulls by quickhull,
meshes' and compounds' hierarchies) or a `TetrahedralMesh` for `volume_preset()` on the manager's workers; DECODE_FAILED when the
physics library refuses the geometry (coplanar hull points, a flat tetrahedron); `make_physics_shape()`, `make_tetrahedral_mesh()`;
the stored kinds checked against `physics::ShapeKind` at compile time. **`gfx::assets_animation`** (`gfx.assets.animation`):
**`AnimationAsset`** — a `.gfxanim` file validated with every checksum by gfx::animation's reader, `view()`, `add_to(library)`.
**`gfx::assets_ui`** (`gfx.assets.ui`): **`UiAtlasAsset`** — a `.uiatlas` file validated, then loaded as a `FontAtlas` (pages and
shaping font decompressed) ready for `FontLibrary::add_atlas()`. Both bridges check at compile time that the runtime's copies
of the files' magics agree with their libraries'.

Import side: **physics.tetgen** (`PhysicsImporter`; TetGen's .node, its .ele read through the FileSource; indices from 0 or 1;
attributes and markers ignored; every tetrahedron oriented positively; a scale; errors name the file and line); **precooked.gfx**
(`PrecookedImporter`, new `ImportKind::PRECOOKED`: `.gfxanim` and `.uiatlas` recognized by their magic, stored as they are under
`AnimationAsset` or `UiAtlasAsset`; `precooked_type_name()`); **scene collision**: `SceneCookSettings::collision`
(`TRIANGLE_MESH` or `CONVEX_HULL`) adds a `collision/<mesh>` part per mesh (all its primitives' triangles, or the hull of their
positions) under a derived GUID; sidecar fields `physics.scale` and `scene.collision`. Enumeration `PhysicsShapeKind`; constants
for the format, `PHYSICS_ASSET_TYPE_NAME`, `ANIMATION_ASSET_TYPE_NAME`, `UI_ATLAS_ASSET_TYPE_NAME`, `ANIMATION_FILE_MAGIC`,
`UI_ATLAS_FILE_MAGIC`. The runtime's import scan now leaves the three bridges' directories to their own decoupling checks.

Tests: **gfx_assets_bridge_tests** (9) — every kind round-tripped, its truncations refused, 500 mutations each built or refused;
invalid geometry refused with its reason; cooked data built into the physics library's shapes (sizes, hull vertices, mesh
triangles, height-field shape, compound poses, a volume made into a soft body); TetGen through the conformance harness, its
refusals (no .ele, an index out of range named by line), sidecars round-tripped, cooked with a scale into a pack, loaded by the
AssetManager and checked against the physics library's own reader (`read_tetgen_mesh()`) — mutation-checked: without the
orientation fix the test fails; scenes cooked with hull and mesh collision shapes; a `.gfxanim` cooked, loaded and added to an
AnimationLibrary, a damaged one LOAD_FAILED/CORRUPT, a truncated one refused by the importer; a `.uiatlas` built at build time by
`gfx_add_ui_atlas()`, cooked, loaded and added to a FontLibrary, damaged ones refused.

**Deviations, for validation.**

1. **No cell activation into a physics world yet**: the physics activator of world streaming (§9) comes with AM8; PhysicsAsset
   gives the shapes an application makes colliders of.
2. **Hulls are stored as points and built at load** (quickhull), meshes' and compounds' hierarchies too: not read in place.
3. **Physics data has two importers** (TetGen meshes, a scene's meshes as collision shapes): primitives and compounds are written
   by code (`write_physics_shape()`), no authoring format reads them yet; a scene's collision is one shape per mesh (no convex
   decomposition, no `UCX_`-style collision nodes).
4. **Precooked files are checked by their magic (and a `.gfxanim`'s size) when cooked**; their readers check the rest when they
   load.
5. **The old file loaders stay** (`AnimationLibrary::add_asset_file()`, `FontAtlas::load_file()`): their migration is AM9's.
   The bridges have no options of their own (built with their libraries); gfx::assets_ui reaches graphics through gfx::ui.

### AM5.4 as built (2026-12-05): hot reload

**Built.** Runtime (`AssetManager`, all configurations): **`reload(handle)`** and **`reload(guid, variant)`** load the asset's
current bytes into a hidden slot of its own (no entry word: requests keep finding the asset; the asset held by one more
reference while the reload runs) through the normal pipeline — IO, decode, dependencies, GPU upload and fence; when that slot is
READY, its payload, memory, GPU part, dependencies and location take the asset's place with one release store of the hot word,
so readers on any thread see the old version or the new one, never a mix; the old version leaves with the hidden slot, retired
and reclaimed after the reclamation frames (GPU parts released by the sink once their fences pass). A reload that fails keeps
the old version (and its error is reported); a LOAD_FAILED asset can reload; a reload asked while the asset loads or reloads runs
after. **`reloads()`** lists the reloads that ended during the last pump (`AssetReload` {handle, guid, variant, type, version,
error}); `AssetInformation::version` / `reloading`; statistics `reloads_started`, `reloads`, `reload_failures`, `reloading`.

Cook side (`gfx::asset_import`, partitions `:watcher` and `:hot_reload`): **`FileWatcher`** — `ReadDirectoryChangesW` on each
watched directory and its subtree (plain translation unit `directory_watch.cpp` behind the std-free `directory_watch.hpp`:
overlapped reads polled without waiting, lost notifications → a scan), or scans of the files' times and sizes every
`scan_interval` (other platforms, or `native = false`); a directory made, renamed or removed is scanned; each changed path is
reported once it settled (`settle`, default 100 ms), in path order; `watched_path()`. **`AssetHotReloader`** — watches the
sources' directories (and the search directories, and more on request), keeps for each source the files its last cook read
(the source, its sidecar, includes, a glTF's buffers and images) and recooks the sources a changed file concerns, a changed
sidecar's source, and a new file with a sidecar in a source directory; on a thread of its own (or in `poll()`), through the
derived-data cache, compared by the XXH3 of the cooked bytes with what each asset was: the assets that changed are written with
every asset patched before into a new **patch pack** (`patch_NNNNNN.gfxpack` in `patch_directory`; earlier runs' removed at
construction), mounted above the shipped packs (`patch_priority`, default 1 000 000; the previous patch pack unmounted), and
reloaded in the manager. A source that fails to cook is reported (`HotReloadFailure`, a WARNING logged) and its assets stay as
they were. `HotReloadReport` {changed, added, failures, reloads, sources_cooked} per poll; `HotReloadStatistics`.

Tests: gfx_assets_tests + 6 (`AssetReloadTest`: a new version behind the same handle and reference; a failed reload keeps the
old version and a failed asset reloads; reloads asked while loading or reloading run after; GPU parts replaced once the new
copies' fences passed, the old buffer destroyed after; dependencies follow the version; three reader threads see one version or
the other over 50 versions); gfx_asset_import_tests + 6 (`FileWatcherTest` native and scanning: changes, new files, removals,
files in new directories, each reported once after it settled; directories that do not exist refused; `AssetHotReloaderTest` on
the reloader's thread and in poll(): over a copy of the cooking corpus loaded from a shipped pack — a source changed (reloaded
behind the same reference), rewritten with the same content (cooked, nothing reloaded), broken (reported, the asset kept) and
fixed (reloaded), an include changed (only the shader reloaded), a new source with its sidecar (added; the reference that failed
before reloaded); one patch pack mounted; what it cannot work with refused). Mutation-checked: a reloader that forgets the files
a cook read fails the include case.

**Deviations, for validation.**

1. **Patches are packs**: each cook that changes something writes a pack of every asset patched so far and mounts it above the
   shipped ones (one patch mount at a time); the reloader needs the VirtualFilesystem the manager's PackAssetSource reads.
   Applications on another source (MemoryAssetSource, their own) call `AssetManager::reload()` themselves.
2. **Native notifications on Windows only**: other platforms scan (inotify and FSEvents not built: no Linux or macOS build here).
3. **A reference that failed before its source existed is not reloaded by the reloader** (its slot has no entry word to find):
   the application reloads it (`reload(handle)`) or requests again; after such a reload the slot still has no entry word, so a
   later request of the same key makes a second slot (development only).
4. **Deleted sources change nothing**: their assets stay as last cooked (the patch pack keeps them); no redirects.
5. **Sources cook one after another** on the reloader's thread (as gfx_asset_cooker does); the cooker's scheduler parallelizes
   inside a source (texture bands).
6. **The metadata per asset stays 253.5 bytes**: the reload's fields fit in the slot's padding, and a retired slot keeps
   the frame it was retired in its ready frame (a retired slot is never READY again), so the slot did not grow.
7. **`reload()` is in every configuration** (not only Debug): it costs nothing until called, and packs patched by a tool or a
   download could use it; the cook side (`gfx::asset_import`) is linked by development builds only.

AM5 (scenes, meshes, materials, audio, physics data, hot reload) is complete with this step.

### AM6.1 as built (2026-12-05): the virtual-texture format, tiled cooking, the validator and the KTX2 export

AM6 is split in three committed steps: **6.1** format, cooking, validator, export (this step); **6.2** the provider (page
table, tile pool, LRU cache, feedback, scoring, mip bias, fallback chain, metrics, residency); **6.3** the GLSL include, the
feedback readback and GPU sampling on both GPUs (and the sparse pool measured).

**Built.** Runtime (`gfx.assets.types :virtual_texture`; format in docs/asset-formats.md "Virtual textures"): a virtual
texture is two pack entries — its **head** (`VirtualTextureAsset`: header, layers, levels and the tile directory; small,
loaded whole, kept resident) and its **tile data** (type `VirtualTextureTiles`, under `derive_asset_guid(GUID,
"virtual_texture/tiles")`, stored as it is and read by ranges). Tiles of 64 to 256 core texels (128 by default) plus 4 texels
of border from the neighbors (or the edge repeated: `CLAMP`, or the opposite edge: `WRAP`); levels down to the first that fits
in one tile (the tail); one to four layers per tile, each in its own `TextureFormat` (raw GPU blocks of 1 × 1 or 4 × 4 texels),
each compressed alone (zstd, LZ4, stored when that does not shrink it), a tile's layers one after the other.
`VirtualTextureView::parse()` checks a head whole once (lookups need no checks after it); `read_virtual_tile()` checks a tile's
stored bytes (size, low 32 bits of the XXH3) and decompresses them without allocating; `validate_virtual_texture()` reads every
tile and compares every seam block by block (across the edges under `WRAP` when the level is whole tiles) and the tail;
`export_virtual_texture()` rebuilds a layer's levels from the tiles' cores as a `TextureAsset` (KTX2 through `write_texture()`);
`virtual_texture_levels()`, `hilbert_index()` (constexpr), `write_virtual_texture_head()`; `VirtualTileReader` /
`MemoryTileReader`. Enumeration `VirtualTextureAddress`; constants `VIRTUAL_TEXTURE_*` (magic `GVTX`, version, record sizes,
tile sizes, border, `MAXIMUM_VIRTUAL_TEXTURE_SIZE` 2^18, `MAXIMUM_VIRTUAL_TEXTURE_LAYERS` 4, `VIRTUAL_TEXTURE_ORDER_GROUP` 8,
`VIRTUAL_TEXTURE_SOURCE_ROWS` 32, `VIRTUAL_TEXTURE_COMPRESSION_LEVEL` 9, the type names and the tile data's key).

Cook side (`gfx.assets.import :virtual_texture`, `virtual_texture_cook.cpp`): **`TiledImageSource`** (width, height, format —
R8, R8G8, R8G8B8A8 UNORM or sRGB, 16-bit UNORM, 16- or 32-bit float of 1, 2 or 4 channels — and `read_rows()`),
**`ImportedTextureSource`** (an imported texture's first image, BC blocks decoded), **`VirtualTileWriter`** /
**`MemoryTileWriter`** (keeps or only counts), **`cook_virtual_texture(layers, settings, data key, writer, scheduler,
statistics)`** → the head: level 0's rows read `VIRTUAL_TEXTURE_SOURCE_ROWS` at a time; each lower level's rows made as soon as
the two rows above exist (a 2 × 2 box, odd edges clamped; sRGB layers averaged in linear light — 8-bit codes through a table,
back through thresholds, so level 0 round-trips exactly —; normal maps of three or four channels renormalized); a level keeps
only the rows its next tile row and the level below still need (under `WRAP` also its first tile size + border rows, the first
tile row cut last), so memory depends on the width, not the height; each tile row cut into tiles quantized to the source's
format, encoded to `cooked_texture_format()` of the layer's settings through `process_texture()` (or kept), compressed alone,
each tile a job on the application's `JobScheduler` (the same bytes on any number of threads); tiles held until their band of 8
tile rows is cut, then written group by group (8 × 8 along a Hilbert curve) with the directory filled; the head last.
`VirtualTextureCookStatistics` (texels read, peak row bytes, peak bytes of tiles waiting, tiles, tile layers stored as they are,
data bytes). Sidecars: **`virtual_texture`** (`VirtualTextureMeta`: `tile_size`, `address`, `compression`, `compression_level`,
`layers` — up to three more sources with their encoding, content and quality, imported linear unless their content is COLOR);
in the settings text (the cache key). The **cooker** cooks such a texture into the head and the tile data (no dependency between
them: the tile data is read by ranges, never loaded whole), the extra layers read through the FileSource (dependencies of the
cache entry, files of the hot reloader), one derived-data entry for both (`GVTC`); **`write_asset_pack()` stores tile data as
it is** (`CompressionKind::NONE`), so `VirtualFilesystem::stored_range()` gives the tiles' bytes at their offsets.

Tests (gfx_asset_import_tests + 8, `VirtualTextureTest`): Hilbert curves are permutations whose consecutive cells touch; a
1000 × 700 RGBA8 source kept as it is — every texel of every tile of every level equals a reference made with the same
operations (cores, borders, clamped edges), the validator finds nothing, each band's tiles follow their groups' curves on disk,
the export's level 0 is the source and its KTX2 reads back the same; a color layer (BC7 sRGB) and a normal map (BC5) in tiles of
64 — the same head and data on one thread and eight, the validator finds nothing, a tile's layers one read; wrapped textures
(whole tiles: seams across the edges validated; partial tiles) against the reference; damage found (16 damaged heads refused,
a newer version refused as such, a changed tile byte refused and named by the validator, two directory entries swapped found by
the seams, 1000 random head mutations refused or walked safely); a 1024 × 8192 source kept within 2 × (tile + 2 border + 4)
rows of float RGBA and its peak barely above a 1024 × 2048 one's; settings and layers refused (none, five, sizes that differ,
tile sizes 100 and 512, ASTC, too wide, a failing source, no source; imported textures' first image, ASTC and short texels);
sidecars — round trips, `{}` written for defaults, wrong fields named —, the cooker (head and tile data, the variant skipped
with a warning, both from the cache the second time, cooked again when the normal map changes), a pack mounted mapped, the head
loaded by the AssetManager, its tile data stored uncompressed and validated from the pack's mapped range. Mutation-checked: rows
mapped with CLAMP under WRAP fails the wrap test (texels and seams); a pack writer that compresses tile data fails the pack test.

**Deviations, for validation.**

1. **Sources read whole rows** (`TiledImageSource::read_rows()`), not tiles (`read_tile(TileCoordinate)`): levels are made
   from rows; a source holding tiles serves rows from them. Memory is bounded by the width (about tile + 2 border rows of float
   RGBA per level and layer, ≈ 2 × 140 × width × 16 bytes, plus the tiles of a band waiting), not by the texture.
2. **No separate `.gfxvt` file**: a virtual texture is two entries of the ordinary `.gfxpack` — the head, an asset kept resident
   (the directory is in it, not mapped), and the tile data, stored as it is and read by ranges through
   `VirtualFilesystem::stored_range()` (mapped or read by the IO backend).
3. **Hilbert order in groups of 8 × 8** along bands of 8 tile rows, not one curve over a level: the cooker streams rows, and a
   band is written once its rows are cut; each group's curve ends beside the next group's start.
4. **The mip tail is the first level of a single tile** (with its border), not a page packing several small levels: levels
   below it are not stored (6.2/6.3 sample the tail tile's own level, or make its small mips when it is uploaded).
5. **Not built**: UDIM/atlas virtual textures, an ASTC variant, textures turned virtual by size (the sidecar's
   `virtual_texture` decides), variants of virtual textures (skipped with a warning), a row-reading image importer — the
   importers read a source whole (`ImportedTextureSource`), so sources must fit in memory for now; `cook_virtual_texture()`
   itself takes any `TiledImageSource`.
6. **The cooker keeps the tile data in memory** (the pack writer and the derived-data cache take bytes); `cook_virtual_texture()`
   streams to any `VirtualTileWriter`.
7. **Tile size per texture** (64, 128 or 256 from the sidecar) instead of a build option.

### AM6.2 as built (2026-12-05): the virtual-texture provider

**Built.** Module `gfx.assets.virtual_texture` (source/assets/virtual_texture/provider.cppm/.cpp, in gfx::assets; layout in
docs/asset-formats.md "Virtual-texture page tables"). **`VirtualTextureProvider`** (a `ResidencyProvider`):
`VirtualTextureProviderDescription` {filesystem, sink, scheduler, pools, maximum_textures 64, page_table_entries 2^20,
frames_in_flight (0: the sink's), loads_in_flight 32, loads_per_frame 16, upload_bytes_per_frame (0: the staging),
page_table_bytes_per_frame 256 KiB, feedback_capacity 2^16, request_capacity 2^14, demand_decay 0.9, prefetch, name};
**pools** (`VirtualTexturePoolDescription` {tile_size, formats, slots_across × slots_down × array_layers}: one GPU texture
array per layer, slots of core + 2 × border texels; a texture goes to the pool of its tile size and layer formats);
`add_texture(VirtualTextureView)` (the head stays the caller's; refused: WRONG_TYPE no pool fits, NOT_FOUND tile data not in a
mounted pack, CORRUPT an invalid view or tile data compressed in its pack, LIMIT_EXCEEDED textures, entries, levels or read
alignment) / `remove_texture()` / `information()` / `state()` (`VirtualTextureState` LOADING, READY, TAIL_FAILED);
`submit_feedback(span<VirtualTextureFeedback>)` (two words per entry as the shaders write them; entries naming nothing are
dropped and counted); **`update(frame)`** once a frame; `current_page_table()`, `page_table(copy)`, `copies()`,
`page_table_words()` (the CPU mirror), `page()`, `pool_texture(pool, layer)`, `mip_bias()`, `statistics()`
(`VirtualTextureStatistics`: the last update's feedback, hits, misses, loads, prefetches, uploads, evictions, failures, bytes;
totals, a histogram of fallback levels and of updates to resolve, `hit_rate()`, `resolve_percentile()`; what is resident now).
constexpr helpers `make_virtual_texture_feedback()`, `virtual_texture_feedback_tile()`, `make_virtual_page()`,
`virtual_page_valid/slot/level()`, `virtual_level_tiles()`, **`virtual_tile_ancestor()`** (the fallback formula the shaders
share).

An update: the GPU sink's frame begun; retired slots, texture indices and entry ranges released once every copy holds the change;
feedback deduplicated (open addressing, `feedback_capacity` distinct tiles) into touches of the resident tiles and their
ancestors and demand for the missing tile and its missing ancestors (`demand_decay` per update unseen; requests unseen for
`VIRTUAL_TEXTURE_REQUEST_FRAMES` 60 dropped); loads started — every texture's tail first, then the requests scoring highest
(demand × (1 + 0.5 × level) × (1 + 0.05 × age ≤ 60)), at most `loads_per_frame`, coarse levels first — and, when every request
found a load, prefetches of the neighbors and children of tiles just made resident on demand into free slots beyond the
reserve; loads run on the scheduler's jobs (or inline): a positional read of the tile's layers (mapped packs: a copy from the
mapping; unbuffered: aligned to the pack's alignment) and each layer checked and decompressed by `read_virtual_tile()`; a
two-arrival handoff hands finished loads back; failures retried after `VIRTUAL_TEXTURE_RETRY_FRAMES` (30), given up after
`VIRTUAL_TEXTURE_MAXIMUM_FAILURES` (3) — a texture whose tail is given up becomes TAIL_FAILED, its requests dropped and its
feedback ignored; uploads coarse first (a tile waits for its parent), within the upload budget and the sink's staging, into a
slot acquired from the free list or by evicting the least recently used **leaf** (a resident tile with no resident child) unused
for `VIRTUAL_TEXTURE_PROTECTED_FRAMES` (4); the entries mapping the tile's ancestor in its subtree remapped to it; a reserve of
free slots kept (an update's loads, at most an eighth of the pool); the copy of this update written (`update mod copies`):
**required runs** (records, initial fill, tails, eviction remaps, the bias) always, new tiles' runs within
`page_table_bytes_per_frame`, runs closer than 16 words merged, values from the CPU mirror at write time, staged in chunks of
256 KiB; states refreshed (READY once the tail is in every copy); the sink submitted. **Residency**: `usage(GPU)` = resident
tiles' bytes; `shrink()` evicts least recently used leaves past their protection, keeps each pool at what it then holds
(`limit`) and raises the mip bias once per update (≤ `MAXIMUM_VIRTUAL_TEXTURE_MIP_BIAS` 4); after `VIRTUAL_TEXTURE_RELAX_FRAMES`
(120) updates without pressure the bias goes one step down and the pools grow by an eighth. Steady-state updates allocate
nothing (every table sized at construction). Enumeration `VirtualTextureState`; handle `VirtualTextureHandle`; constants
`MAXIMUM_VIRTUAL_TEXTURES` 2^16, `MAXIMUM_VIRTUAL_TEXTURE_LEVELS` 16, `MAXIMUM_VIRTUAL_TEXTURE_POOLS` 8, the page table's
`VIRTUAL_TEXTURE_TABLE_HEADER_WORDS` 16 / `POOL_RECORD_WORDS` 8 / `RECORD_WORDS` 32 / `RECORD_LEVELS_WORD` 8, `VIRTUAL_PAGE_*`,
`VIRTUAL_TEXTURE_MAXIMUM_READ_ALIGNMENT` 4096, `VIRTUAL_TEXTURE_RESOLVE_BUCKETS` 64.

**GPU sinks shared** (the provider and the AssetManager on one sink): `GpuSink::submitted()` (the last fence a submission
returned); `begin_frame()` with the frame it began last does nothing (Null, Simulated and Graphics sinks); the AssetManager
expects `submitted() + 1` from its own submission instead of its last fence + 1 (which another user's submission broke).
`SimulatedGpuSinkDescription::keep_texture_contents` + `SimulatedGpuSink::contents(GpuTextureHandle)` (2D textures of one
level: blocks copied in, layer after layer) for the tests.

Tests (gfx_assets_tests + 9, `VirtualTextureProviderTest`; gfx_assets_allocation_tests + 1): the formulas (feedback and entry
fields, level tiles, ancestors within a texel of the tile's texels on four sizes); a texture READY only once its tail is in every
one of three copies, the header, pool and texture records, every entry mapping the tail, usage; every level-0 tile of a texture
whose ancestors clamp (257 texels across) streamed coarse to fine on four job threads from an unbuffered pack until all 34 tiles
are resident — every copy checked after every update; two textures sweeping across a pool of 16 slots (inline from a mapped
pack, on jobs from an unbuffered one: windows of 12 updates, on jobs until resolved within 5 s), every copy's every entry
checked against the slot's bytes after every update, more than 20 evictions; damaged tiles retried and given up (a level-0
tile: its parent mapped all along; a tail: TAIL_FAILED, its requests dropped); a removed texture's tiles evicted, its record
cleared, its index and entries reused only after every copy; a governor's budget: protected tiles kept, then evicted, the pool
kept at its size, the bias 1 then 2 in every copy, back to 0 after two relax periods; descriptions and textures refused (a sink
without memory for the pool or the page tables leaves nothing alive); a sink shared with an AssetManager uploading meshes:
both finish, no critical log; steady-state updates allocate nothing inline and on jobs. Mutation-checked: freed slots reused
without the quarantine → "copy 0: slot 8 does not hold tile 0".

Found by the tests (fixed): a prefetched tile that was requested meanwhile was installed as unused and evicted at once by the
reserve (35 uploads for 34 tiles; now it counts as demanded); prefetches could take the reserve's slots (now they stop above
it); requests of a texture whose tail was given up stayed for 60 updates (dropped at once now).

**Deviations, for validation.**

1. **The page table is a storage buffer of 32-bit words** (header, pool records, texture records, entries: one buffer for every
   texture), one copy per frame in flight, written by copies of merged runs from staging — not an indirection image with a
   texel per page per level and a buffer-to-image copy: shaders index it through the bindless storage-buffer array, no image
   format limits the slot count (24 bits), and per-frame copies avoid reading what a copy writes without barriers.
2. **Atlas pools only**: each pool's texture arrays are made whole at construction; shrinking gives back slots (`usage()`
   counts resident tiles) but no device memory. The sparse pool is measured in AM6.3.
3. **Feedback is the application's**: `submit_feedback()` takes entries the application read back; the feedback buffer, its
   readback and the GLSL include are AM6.3's.
4. **Scoring without distance**: demand is how many feedback entries named a tile (coverage), decayed, weighted by level and age;
   the provider knows no camera.
5. **Tiles do not go through the AssetManager's pipeline** as HIGH requests: tiles are not assets — the provider reads them with
   positional reads on its own jobs and uploads them through the sink, within its own budgets (loads, bytes, page-table bytes).
6. **The tail is one tile** (the tail level's), sampled at that level; blending between levels is the shaders' (AM6.3).
7. **The quarantine is one update longer than the minimum**: a slot is reused once every copy was written after the eviction
   (reusing it when every copy but the one being written has is also safe, as a mutation showed: the tests cannot tell).

### AM6.3 as built (2026-12-05): sampling on the GPU, feedback readback, the sparse pool measured

**Built.** The GLSL include **`gfx/assets/virtual_texture.glsl`** (source/assets/virtual_texture/shaders/include; cache variable
`GFX_ASSETS_SHADER_INCLUDE_DIRECTORY` for `gfx_add_shaders()`; functions in docs/asset-formats.md "The GLSL include"): aliases of
the graphics library's bindless bindings (pools as `texture2DArray`, samplers, the page table read-only, the feedback buffers);
the page table's constants spelled as `#define`s; `gfx_virtual_texture_record()`, `gfx_virtual_level_size/tiles()`,
`gfx_virtual_tile_ancestor()` (the C++ formula); **`gfx_virtual_texture_locate()`** (uv wrapped or clamped by the texture's
address mode, level clamped, the wanted tile's entry followed to the slot of the tile it maps, the position read in the mapped
tile at that level's scale) and `gfx_virtual_texture_locate_texel()` (an integer texel; an ancestor's texel = the texel halved
per level, clamped); `gfx_virtual_texture_sample_tile()` (bilinear: `textureLod` of the pool's array, level 0) and
`gfx_virtual_texture_fetch()`; `gfx_virtual_texture_lod()` (footprint in level 0's texels from `dFdx`/`dFdy`, plus the mip
bias); **`gfx_virtual_texture_sample()`** (trilinear between the levels below and above the lod; `out` the finer level's tile for
feedback); `gfx_virtual_texture_feedback()` (atomic append, counted always, written below the capacity) and
`gfx_virtual_texture_feedback_turn()` (one pixel of each period × period square a frame, in turn). The sampler: linear,
CLAMP_TO_EDGE, no mip levels — a slot's border holds what filtering reads past the core, so samples are seamless.

**`VirtualTextureFeedbackReadback`** (gfx.assets.graphics, graphics/virtual_texture_feedback.cpp): per frame in flight a
device-local storage buffer (header: appended, capacity, two reserved; then the entries — docs/asset-formats.md
"Virtual-texture feedback buffers") and a host-readable copy; `shader_index(frame)`, `buffer()`, `readback_buffer()`;
templates `record_reset(Recorder<Q>&, frame)` (count 0, capacity, barrier to shader read/write) and `record_readback()`
(barrier, whole-buffer copy, barrier to host read); `entries(frame)` (at most the capacity, in place in the mapped memory) and
`appended(frame)`. **The page table's pool records grew to 16 words**: words 8–11 hold each layer's texture array as shaders
reach it, from the new **`GpuSink::shader_index(GpuTextureHandle)`** (virtual, 0 by default; GraphicsGpuSink: the view's
bindless sampled-image index; SimulatedGpuSink: the slot + 1) — so one call samples any layer from (table, texture). New
**`GpuTextureFlag::ARRAY`**: the graphics sink views a texture of one layer as an array (the provider's pools set it: the
include samples every pool as `texture2DArray`). Constants `VIRTUAL_TEXTURE_POOL_RECORD_WORDS` 16 (was 8),
`VIRTUAL_TEXTURE_POOL_RECORD_IMAGES_WORD` 8, `VIRTUAL_TEXTURE_FEEDBACK_HEADER_WORDS` 4.

Tests (new executable **gfx_virtual_texture_gpu_tests**: gfx::assets_graphics + gfx::asset_import, test shader
virtual_texture_probe.comp, every GPU, validation layers; + 1 check in VirtualTextureProviderTest of the shader indices):
**exact reads** — a 300 × 200 texture of two layers (RGBA8, RG8) in a pool of two array layers, 280 probes (every tile's corners,
random texels, texels past each level's edge) read after every update while level 2, 1 then 0 stream in: each read's slot, array
layer, corner, position, tile and both layers' texels equal the CPU's computation from the provider's entry (its tile or the
ancestor holding it) and the tile's bytes; **filtered samples** — two textures cooked by `cook_virtual_texture()` from noise
(neighboring texels unrelated: a texel read from the wrong place shows), 300 × 200 CLAMP and 512 × 256 WRAP, bilinear samples at
random places and around every tile seam of every level against the CPU's bilinear filtering of the levels
`export_virtual_texture()` rebuilds: with the tails alone (every sample falls back to the last level) and with every tile
resident; trilinear samples against the CPU's mix of both levels — largest error 0.47/255 (Intel) and 0.94/255 (RTX 5060), the
sampler's fixed-point weights; **feedback** — a 512 × 384 grid of pixels at one texel a pixel, one pixel of each 8 × 8 square
appending feedback a frame (3072 entries, read back and given to the provider the next frame), until every pixel samples level 0
(4 updates; the 48 level-0 tiles all fed back); memory pressure raises the bias and every pixel then asks for level 1; a readback
of 100 entries counts 3072 and holds 100; the single-layer pool's views are arrays; the include's `#define`s against the
library's constants. Mutation-checked: the slot corner without its border, the fallback texel not halved, WRAP clamped, the bias
not added, the ARRAY flag ignored — each fails a test; the feedback capacity check does not (writes past the buffer's end are
dropped by robust buffer access: nothing for a test to see).

**The sparse pool, measured** (`Gpu/VirtualTextureSparseMeasurementTest.SparsePoolsAgainstAtlasPools`: texture arrays the size
of a 16 × 16 pool of tiles of 128, four layers):

| GPU | Format | Sparse tile | Pages a 136-texel slot touches | Bytes bound per slot / slot's bytes | Binding a page |
|---|---|---|---|---|---|
| Intel RaptorLake-S | RGBA8 | 128 × 128 (64 KiB) | 4.00 | 3.5× | 16 µs |
| Intel RaptorLake-S | BC7 | 256 × 256 (reported 64 × 64: blocks) | 2.25 | 8.0× | 18 µs |
| RTX 5060 Laptop | RGBA8 | 128 × 128 (64 KiB) | 4.00 | 3.5× | 115 µs |
| RTX 5060 Laptop | BC7 | 256 × 256 | 2.25 | 8.0× | 120 µs |

Stored tiles of 136 texels do not line up with 64 KiB pages: a slot committed alone binds 2.25–4 pages, 3.5–8 times its bytes,
and neighboring slots share pages, so a page is freed only when every slot on it is; tiles that match pages would need cores of
120 texels (not a power of two: the cooker's tiles and the levels' halving) or borders kept apart. Binding takes 16–120 µs a page
on the sparse queue. **Decision: atlas pools stay** (AM6.2's); a pool shrinks by giving back slots, not memory.

Found: the Intel driver reports a compressed format's sparse granularity in blocks (64 × 64 BC7 blocks for a 64 KiB page),
NVIDIA in texels (256 × 256): `SparseImageRequirements::tile_extent` passes the driver's value through, documented as texels
(the measurement tells them apart by the page's bytes) — a follow-up for the graphics backend. A texture of one layer viewed as
a 2D image and sampled as a `texture2DArray` through the bindless table works on both GPUs and draws no validation message (the
layers check descriptors indexed at run time only with GPU-assisted validation): the sink's view type is checked directly.
`buffer` is a GLSL keyword (a parameter name broke the shader build again).

**Deviations, for validation.**

1. **The pool records grew from 8 to 16 words** (AM6.2's layout) to hold each layer's shader index, with
   `GpuSink::shader_index()` added: shaders sample any layer from (page table, texture), no per-pool binding table of the
   application's.
2. **The readback copies the whole feedback buffer** (16 + 8 × capacity bytes) every frame, not as many entries as were appended
   (an indirect copy the graphics library does not have); 128 KiB a frame at the default capacity.
3. **Trilinear filtering is two lookups** (two entries, two bilinear samples, mixed in the shader); no anisotropic filtering.
4. **No sparse pools** (decision above); `GpuTextureFlag::SPARSE` stays refused by the graphics sink.
5. **Sampled in compute shaders only in the tests**: fragment shaders use the same functions with their own derivatives
   (`gfx_virtual_texture_lod(dFdx(uv), dFdy(uv))`); no windowed sample shows a virtual texture yet.
6. **The feedback buffer of a frame is reused by frame + frames_in_flight** and read with `entries()` after the frame completed:
   the application keeps that order (as with every per-frame resource); nothing checks it.

### AM7.1 as built (2026-12-06): the virtualized-geometry format, the cluster-LOD cooker, CPU cuts, the validator and the glTF export

AM7 is split in three committed steps: **7.1** format, cooker, CPU traversal, validator, export, scenes (this step); **7.2** the
`GeometryPageProvider` (GPU page pool, residency bitset, requests, retries and quarantine, eviction, governor); **7.3** the
traversal include generated from the C++ records, GPU cut tests on both GPUs, DGF evaluated, the graph-format and codec
benchmarks recorded in `PERFORMANCE.md`.

**Built.** Runtime (`gfx.assets.types :geometry`; format in docs/asset-formats.md "Virtualized geometry"): a virtualized
geometry is two pack entries — its **head** (`GeometryAsset`, type `Geometry`: header, section table, meshes, hierarchy nodes,
groups, clusters, pages, page dependencies and the root pages' bytes; loaded whole and kept resident; its material slots are
its dependencies) and its **page data** (type `GeometryPages`, stored as it is, read by ranges; the streamed pages, then a copy
of the head — the footer — and a 24-byte trailer that finds it). `GeometryView::parse()` checks a head whole once (lookups and
traversals need no checks after it); `read_geometry_page()` checks a page's stored bytes and decodes them without allocating
into the layout GPU page pools will hold (cluster table, float positions + attribute words, triangles as three 8-bit indices);
`decode_geometry_page()`, `GeometryPageReader` / `MemoryGeometryPageReader`; **`geometry_lod_ok()`** (the one decision every
traversal makes), `geometry_lod_scale()`, `geometry_position()`, `geometry_child_sphere()`, `geometry_error_code/value()`
(16-bit logarithmic, rounded up), `geometry_page_layout()`; **`select_geometry_clusters()`** (the CPU traversal: hierarchy from
each mesh's root with a fixed stack, a bit per page for residency, allocation-free once its output has room) and
`select_geometry_level()`; **`validate_geometry()`**; **`export_geometry_gltf()`** (any set of clusters as a binary glTF). The
rule: a group is coarse enough when its simplified version's error is small enough from the view **or its page is not
resident**; a cluster is drawn when its group is not coarse enough and the group it refines (if any) is.

Cook side (`gfx.assets.import :geometry`, geometry_cook.cpp, plain TU cluster_lod.cpp over meshoptimizer's `clusterlod.h` —
from the fetched meshoptimizer's `demo/`, behind the std-free cluster_lod.hpp): **`cook_geometry(meshes, settings, page data
key, scheduler, statistics)`** → `CookedGeometry {head, pages}`: positions snapped to the grid (`position_bits` over the box's
largest extent); each mesh's graph built as a job (normals and UV0 as simplification attributes, UV seams protected, degenerate
triangles dropped, **open borders locked** — an edge of one triangle, vertices joined by position — so every level keeps them;
`partition_size` derived from `page_bytes` so a group always fits a page); **monotonic spheres and errors** (a group's grown to
contain, and to exceed, every group its clusters were made from, by `GEOMETRY_RADIUS_MARGIN` / `GEOMETRY_ERROR_MARGIN`; counted
in the statistics); groups ordered terminal first, then coarse to fine, then along a 3D Hilbert curve (constexpr
`hilbert_index_3d()`, 16 bits an axis), mesh, order built; pages of whole groups at most `page_bytes` decoded, terminal groups in
the root pages (first); page dependencies (a page needs the pages of the groups made from its groups: coarser, earlier);
hierarchies per mesh (a subtree over the terminal groups and one over each level, under a top tree, `hierarchy_width` children
a node, breadth first; child spheres quantized outward to 16 bits in their node's frame and checked through
`geometry_child_sphere()`, errors rounded up on the 16-bit scale); pages encoded (meshoptimizer's vertex and index codecs over
grid coordinates, octahedral normals, half UVs) and compressed (zstd, LZ4 or stored when that does not shrink them) a job each
— the same bytes on any number of threads; the head's size predicted, then the head, the footer and the trailer.
`GeometryCookSettings` (cluster triangles 16–256, position bits 8–24, page bytes 16 KiB–1 MiB, hierarchy width 2–8, compression
and level, normal and UV weights), `GeometryCookStatistics`. Enumerations `GeometryAttribute`, `GeometrySection`,
`GeometryChildKind`; constants `GEOMETRY_*` / `MINIMUM_GEOMETRY_*` / `MAXIMUM_GEOMETRY_*` (magics `GGEO` and `GGEF`, record sizes,
defaults and limits, error scale, margins, `GEOMETRY_SCENE_MINIMUM_TRIANGLES` 4096, the type names, `GEOMETRY_PAGES_KEY`).

**Scenes**: the sidecar's `scene.geometry` (`SceneGeometrySettings`: `minimum_triangles` and the cook settings; `{}` for the
defaults) cooks every mesh of at least that many triangles as `geometry/<mesh>` (its primitives as geometry meshes, their
materials its dependencies, each once) and `geometry/<mesh>/pages` (under `derive_asset_guid(scene GUID, key)`, which the head
names) instead of a `MeshAsset`; smaller meshes stay `mesh/<mesh>`. `SceneCookSettings::geometry` and `::guid`. The cooker
knows the two types and `write_asset_pack()` stores page data uncompressed (its pages are compressed one by one), so
`VirtualFilesystem::stored_range()` gives the pages' bytes at their offsets. `GeometryAsset` is registered by the runtime's
types and loads through the AssetManager (the head; its pages are AM7.2's).

**Found and fixed**: the derived-data cache key did not include the sidecar's GUID, so two sources of the same bytes and settings
under different GUIDs shared a cache entry — harmless for assets whose bytes do not name their GUID, wrong for **AM6.1's virtual
textures** (a head names its tile data's GUID, derived from its own) and for scenes cooking geometry: the settings text of a
virtual texture and of a scene cooking geometry now holds `guid=` (the scene test cooks a copy under another GUID on the same
cache and checks it is cooked again and names its own page data).

Tests (gfx_asset_import_tests + 11: `GeometryCookTest` 10, `SceneCookTest` 1): the 3D Hilbert curve visits grids of 2³ to 16³ cells
as a permutation whose consecutive cells are face neighbors; toruses (a few thousand triangles, clusters of 64 in 16 KiB pages) build
graphs of ≥ 4 levels and several pages that pass the validator, groups coarse to fine; **cuts from 240 random views near and far,
with every page resident, a random set closed under dependencies, or the root pages alone, are watertight** (every directed edge
matched by its reverse, on the decoded float positions' bits), cover the surface once (area within 0.6–1.05 of the finest
level's) and obey the drawing rule cluster by cluster, far views drawing over 8 times fewer triangles than near ones; every whole
level is a watertight cut, levels never grow; **an open 64 × 64 terrain keeps its border exactly** — the cut's unmatched edges
are the finest level's border edges, on the square's sides, summing to its perimeter — from 60 views with any residency;
spheres and errors monotonic after quantization over every refinement relation (> 40), and a group whose radius or error is made
smaller, or a hierarchy child that misses a group, is found by the validator; the same head and page data on one thread and
eight, LZ4 and stored pages decoding to the same bytes as zstd ones; damage — truncated heads refused, a damaged page, footer or
trailer named by the validator, 1000 random head mutations refused or walked safely by traversals, decoding and the validator
(over 50 land where parsing cannot tell); a view's cut of a torus and a whole level of a sphere exported as one binary glTF and
read back by the glTF importer with exactly their triangles (decoded positions), normals and texture coordinates; refusals
(no mesh, settings out of range — clusters of 8 and 300, 30 position bits, 1 KiB pages, widths 1 and 9, a negative weight —,
indices not a multiple of 3 or out of range, a normal missing, a NaN position, only degenerate triangles; 65 536 meshes:
LIMIT_EXCEEDED) while clusters of 256 triangles in 16 KiB pages cook (groups made small enough). `SceneCookTest.
LargeMeshesCookAsVirtualizedGeometryLoadedThroughAPack`: sidecars round trip (only what differs, `{}` for defaults, wrong values
refused) and their settings text names the GUID; a glTF mesh of two toruses (one with the scene's material, one without) cooks
into a geometry of two meshes depending on that material and the default one, and its page data (derived GUID, named by the
head, no dependency), while the quad of another mesh stays a `MeshAsset`; the copy under another GUID on the same cache is
cooked again and names its own page data, a second cook comes from the cache; a pack mounted mapped, the geometry loaded by the AssetManager with its two materials, the
page data stored uncompressed and validated from the pack's mapped range. Mutation-checked: monotonic enforcement removed (the
monotonic test and the watertight cuts fail), page dependencies removed (cuts with random residency leave holes), open borders
not locked (the terrain's border test fails — a first version of that test, counting unmatched edges on the sides only, passed:
strengthened to compare the edges themselves).

**Deviations, for validation.**

1. **Two pack entries instead of one `GeometryPack` file** with the graph first: the head (graph + root pages: one read gives a
   coarse mesh) is an ordinary asset, the page data is read by ranges like a virtual texture's tiles; the footer (a copy of the
   head) and the trailer end the page data, so the head can be recovered from it.
2. **One graph per geometry, loaded whole** — no graph chunks, no BVH over chunks, no plan-ahead tables (error threshold →
   cumulative bytes; computable from the head). Chunking is decided by AM7.3's measurement ("chunked vs single graph").
3. **The hierarchy is per mesh, a subtree a level** (terminal groups, then each level's groups, under a top tree), and each
   `GROUP` child holds one group (the format allows a run); width 4 by default, 2 to 8 (not yet chosen by benchmark).
4. **Open borders locked and partition size from the page size**: additions to clusterlod.h's defaults — without the locks an
   open mesh's border moved between levels (tiles would not meet); without the partition size groups did not fit 16 KiB pages.
5. **Large scene meshes become geometry by a triangle threshold** of the sidecar's `scene.geometry`, not a cooked flag per mesh;
   skinned meshes are not excluded yet (they have no joints in geometry: the sidecar decides).
6. **meshoptimizer's codecs only**; DGF, the GLSL records generated from the C++ ones and the traversal include are AM7.3's,
   the provider AM7.2's; the validator is a library function (no `gfx_asset_inspector` tool).
7. **The cache key now includes the sidecar's GUID** for virtual textures and scenes cooking geometry (a fix to AM6.1 found
   here): an existing derived-data cache cooks those assets again once.

### AM7.2 as built (2026-12-06): the geometry page provider

**Built.** Module `gfx.assets.geometry` (source/assets/geometry/provider.cppm/.cpp, in gfx::assets; layout in
docs/asset-formats.md "Virtualized-geometry page tables"). **`GeometryPageProvider`** (a `ResidencyProvider`):
`GeometryPageProviderDescription` {filesystem, sink, scheduler, slot_bytes (`GEOMETRY_PAGE_BYTES`), slots 512,
maximum_geometries 64, page_table_entries 2^18, frames_in_flight (0: the sink's), loads_in_flight 32, loads_per_frame 16,
upload_bytes_per_frame (0: the staging), page_table_bytes_per_frame 64 KiB, feedback_capacity 2^16, request_capacity 2^14,
demand_decay 0.9, name}; the **pool** is one storage buffer of `slots` slots of `slot_bytes` (a decoded page at the start of each,
in `geometry_page_layout()`'s layout); `add_geometry(GeometryView)` (the head stays the caller's — keep its `AssetReference`;
refused: WRONG_TYPE pages decoding to more than a slot, NOT_FOUND page data not in a mounted pack, CORRUPT an invalid view or page
data compressed or of another size, LIMIT_EXCEEDED geometries, entries, the root pages of every geometry with a slot to spare or the
read alignment, OUT_OF_MEMORY no head buffer) / `remove_geometry()` / `information()` (`GeometryInformation`: index, state, pages,
root pages, resident and quarantined pages, first entry word, head buffer) / `state()` (`GeometryState` LOADING, READY,
**ROOT_FAILED**) / `page_state()` (`GeometryPageState` NOT_RESIDENT, LOADING, RESIDENT, QUARANTINED, BLOCKED — FAILED is a
windows.h macro) / `retry_failed()`; `submit_feedback(span<GeometryFeedback>)` (two words per entry: geometry index, page);
**`update(frame)`** once a frame; `current_page_table()`, `page_table(copy)`, `current_copy()`, `copies()`, `page_table_bytes()`,
`page_table_words()` (the words every copy converges to), `copy_words(copy)` (what a copy holds as written), `page()`, `pool()`,
`slot_bytes()`, `slot_count()`, `head_buffer()`, `lod_bias()`, `lod_scale_factor()` (2^−bias), `statistics()`
(`GeometryStreamingStatistics`: the last update's feedback, hits, misses, loads, uploads, evictions, failures, blocked requests,
bytes, page-table changes deferred, pool exhausted; totals; a histogram of updates to resolve, `hit_rate()`,
`resolve_percentile()`; what is resident now). Free functions: constexpr `make_geometry_page()`, `geometry_page_valid()`,
`geometry_page_slot()`; **`append_geometry_feedback(view, geometry, groups, feedback)`** (the pages of the groups a traversal found
not coarse enough, each once, in page order); `geometry_page_residency(table, geometry, resident)` (the residency bitset
`select_geometry_clusters()` takes, from a page table's words); `geometry_lod_scale_factor(table)`. In `gfx.assets.types`:
**`select_geometry_groups(view, mesh, lod, groups)`** — the traversal without residency, listing every group not coarse enough
for the view by its error alone (the pages the view wants). `GpuSink::shader_index(GpuBufferHandle)` (virtual, default 0; the
graphics sink: the buffer's bindless storage-buffer index; the simulated sink: its slot + 1) names the pool in the page table's
header and each head in its record, so a shader reaches everything from the page table alone.

An update: the sink's frame begun; slots, geometry indices (with their heads) and entry ranges retired earlier released once every
copy was written after the change; feedback (deduplicated by open addressing) turned into touches of resident pages and demand for
the others (decayed by `demand_decay` per update unseen; requests unseen for `GEOMETRY_REQUEST_FRAMES` 60 dropped); finished
reads collected; loads started — root pages of geometries not yet complete first, then the requests scoring highest (demand ×
(1 + 0.5 × level) × (1 + 0.05 × age ≤ 60), at most `loads_per_frame`, a geometry's requests only once its root pages are resident),
each with the pages it needs that are missing (a walk over the page dependencies, coarse first; a request needing a quarantined
page is dropped and counted as blocked); reads on the scheduler's jobs (or inline): a positional read of the page's stored bytes
(mapped packs: a copy from the mapping; unbuffered: aligned to the pack's alignment, ≤ `GEOMETRY_MAXIMUM_READ_ALIGNMENT`), checked
and decoded by `read_geometry_page()` into the load's buffers (sized when geometries are added: updates allocate nothing), handed
back through a two-arrival handoff; failures retried after `GEOMETRY_RETRY_FRAMES` (30) and quarantined after
`GEOMETRY_MAXIMUM_FAILURES` (3) — a quarantined root page makes its geometry ROOT_FAILED (its feedback ignored), a quarantined
page blocks every page needing it; **uploads** of heads (in parts, through the staging) then of read pages in page order (a page
only once every page it depends on is resident, else it waits while they load), within the upload budget and the staging left
beside the page table's reserve, into a slot from the free list or by evicting the least recently used **leaf** (a resident page
no resident page depends on) unused for `GEOMETRY_PROTECTED_FRAMES` (4); root pages pinned (never evicted; they may go past a
shrunk limit); a reserve of free slots kept (an update's loads, at most an eighth of the pool); the level-of-detail bias relaxed
after `GEOMETRY_RELAX_FRAMES` (120) quiet updates; **the copy of this update written** (update mod copies); states refreshed
(READY once the head is uploaded and the root pages resident, and every copy was written after both); the sink submitted.

**Every copy stays closed under dependencies** (so every frame draws a watertight cut, whatever staging allowed): the provider
keeps each copy's words as written (a shadow per copy) and a dirty list per copy (65 536 words; a copy whose list overflows scans
every word). A flush decides, against the mirror: header and record words; **entries cleared** (the copy names a slot the mirror
no longer does), from the finest page down; **entries set**, from the coarsest page up, a page only once the copy holds every page
it depends on — root pages and pages moved to another slot always (required), new pages within `page_table_bytes_per_frame`. The
changes are written in that order in runs of neighboring words (each run one staging allocation, written whole or not at all); when
staging runs out, the changes left are undone in the shadow, last first, for the copy's next turn — every prefix of that order
keeps the copy closed. A record's flags word (live) is written after its other words and is the only word cleared when the
geometry is removed. A copy counts as written through an update only when every required change was written; slots, indices and
entry ranges are reused only once every copy was written through the update that let them go. The first write of a copy is the
whole table. Staging reserved for the page table before uploads: the whole table while a copy was never written, else
`page_table_bytes_per_frame` + 16 KiB (a quarter of the staging when the budget is 0); the construction refuses a sink whose staging
holds neither the whole table nor a slot beside that reserve.

**Residency**: `usage(GPU)` = resident slots + heads; `shrink()` evicts least recently used leaves past their protection, keeps the
pool at what it then holds (`limit`, never below the root pages + 1) and, under HIGH or CRITICAL pressure, raises the bias once per
update (≤ `MAXIMUM_GEOMETRY_LOD_BIAS` 4: the header's scale factor halves, so traversals choose coarser cuts); after 120 updates
without pressure the bias goes one step down and the limit an eighth up. Enumerations `GeometryState`, `GeometryPageState`; handle
`GeometryHandle`; constants `MAXIMUM_STREAMED_GEOMETRIES` 2^16, `GEOMETRY_TABLE_HEADER_WORDS` 16, `GEOMETRY_RECORD_WORDS` 8,
`GEOMETRY_PAGE_VALID`, `GEOMETRY_PAGE_SLOT_MASK`, `MAXIMUM_GEOMETRY_LOD_BIAS`, `GEOMETRY_REQUEST_FRAMES`, `GEOMETRY_PROTECTED_FRAMES`,
`GEOMETRY_RELAX_FRAMES`, `GEOMETRY_RETRY_FRAMES`, `GEOMETRY_MAXIMUM_FAILURES`, `GEOMETRY_MAXIMUM_READ_ALIGNMENT`,
`GEOMETRY_RESOLVE_BUCKETS` 64.

Tests (gfx_asset_import_tests + 8, `GeometryProviderTest`; new executable **gfx_geometry_allocation_tests** + 1;
`GraphicsGpuSinkTest` checks `shader_index()`): the formulas (entries, feedback in page order once each, the groups a view wants =
every group `select_geometry_clusters()` refines past, the residency bitset and the scale factor read from words); a geometry READY
only once its head and root pages are in every one of three copies, the header and the record's words; **two toruses streamed
through a pool holding about a third of their pages, the camera swinging near and far for 260 updates — inline from a mapped pack,
on jobs from an unbuffered one, with 48 KiB of staging and new entries limited to 16 a copy, with one staging allocation in five
refused — after every update every copy is closed under dependencies, names each slot once, and each slot holds its page's decoded
bytes; the cuts drawn from each copy's residency out of the pool's bytes are watertight** (directed edges matched); then a held view
resolves (every wanted page resident, no miss) and every copy draws the cut every page would draw; a damaged page retried, given up
after three failures, the pages needing it BLOCKED (transitively), the rest still streamed and every copy's cut watertight,
`retry_failed()` letting it be read again (and given up again); a damaged root page → ROOT_FAILED only after its retries, LOADING
again after `retry_failed()`; a removed geometry's slots kept until every copy dropped its entries (each copy still naming a page
finds it in its slot), its record's flags and entries cleared in every copy, its index and entries then taken by the next geometry;
shrinking: recently used pages protected, then every page but the root pages evicted, the pool kept at the root pages + 1, the bias
raised once per update and written into every copy (header words 6–7: the scale factor 0.5 read from the words), back to 0 and the
pool grown back after quiet updates, raised again by a governor whose budget is below the usage; cycles of streaming most pages in
and evicting them a third at a time then all at once while staging refuses one allocation in three (page-table changes deferred):
every copy closed after every update; descriptions refused (among them sinks whose staging holds neither a page beside the table's reserve
nor a whole table), geometries refused (an invalid view, pages larger than a slot, page data compressed or in no mounted pack, no
room for the entries — refusals take no index), feedback naming no geometry or page dropped and counted. Steady-state updates
allocate nothing (two toruses, a 240-update orbit after a first one, inline from a mapped pack and on jobs from an unbuffered one,
evicting and uploading throughout). Mutation-checked: slots reused before every copy dropped them, sets written finest first,
clears written coarsest first (with partial evictions) — each makes the tests fail; removing the dependency check of a set passes
(the coarse-to-fine order, required roots and the undo already keep copies closed: kept as a guard).

Found by the tests (fixed while building): a run written partly when staging ran out (runs are now one allocation each); a scan
truncated by a full list broke the closure (clears and sets are gathered in their order); a live record could show before its
fields (flags last); uploads could take the staging the page table needed (strict room and the construction check); a load's
scratch grew at its first use for a second geometry (sized at add_geometry()).

**Deviations, for validation.**

1. **The page table is a storage buffer of 32-bit words, one entry per page** (valid bit + slot), not a residency bitset beside
   a slot table: the traversal's residency test reads the word that also names the slot; one copy per frame in flight, as the
   virtual textures' page tables.
2. **Feedback comes from the CPU for now**: `select_geometry_groups()` + `append_geometry_feedback()`; the GPU traversal include,
   its feedback append and readback are AM7.3's. Requests are scored by demand (how often fed back), level and age, without
   distance or projected error (the provider knows no camera).
3. **No prefetch and no pinned levels** beyond the root pages; no cross-fade hook (the traversal's).
4. **Heads uploaded whole**, one buffer per geometry (the hierarchy, groups, clusters and pages as in the file), not each graph
   array copied to a buffer of its own; the head stays the caller's asset.
5. **Pages do not go through the AssetManager's pipeline**: positional reads on the provider's own jobs, one read per page (no
   coalescing of neighboring pages), decoded on the job, uploaded through the sink within the provider's budgets.
6. **Retries after a fixed 30 updates** (no exponential backoff or jitter), quarantine until `retry_failed()`; BLOCKED is a state
   computed from the dependencies, not stored.
7. **Shrinking gives back slots, not device memory** (the pool buffer is made whole at construction), as the virtual textures'
   atlas pools.

### AM7.3 as built (2026-12-06): records generated from C++, the traversal include, GPU traversals against the CPU

**Built.** Records described once — `gfx.assets.core :gpu_records`: `GpuRecordField` {name, type (`GpuFieldType` UINT, FLOAT,
FLOAT_3), offset of its word, shift, bits, description; `byte_offset()`, `words()`}, `GpuRecordLayout` {name, bytes, fields,
description; constexpr `field(name)`, `valid()` (size of words, fields on words inside the record, packed fields in their word, no
bits shared, names once)}, `read_gpu_field()` / `write_gpu_field()`, **`gpu_record_glsl(records)`** (per record `#define`s of its
bytes and words, per field its word (+ shift and width), a struct and a loader `gfx_load_<name>(uint source, uint word)` reading
through `GFX_ASSET_WORD(source, word)`, which the including file defines — `buffer` is a GLSL keyword). The head's records in
`gfx.assets.types` (`GEOMETRY_HEADER_RECORD`, `_SECTION_`, `_MESH_`, `_NODE_FRAME_`, `_NODE_CHILD_`, `_GROUP_`, `_CLUSTER_`,
`_PAGE_`, `_DECODED_PAGE_`, `_DECODED_CLUSTER_RECORD`, `GEOMETRY_GPU_RECORDS`) and the page table's in `gfx.assets.geometry`
(`GEOMETRY_TABLE_HEADER_RECORD`, `GEOMETRY_TABLE_RECORD_RECORD`, `GEOMETRY_TABLE_GPU_RECORDS`), checked by `static_assert`; the
CPU's reader and writer (types/geometry.cpp) and the provider (provider.cpp) take their offsets and words from them (consteval
`offset_of()`, `word_of()`; `static_assert`s on the shifts and widths the code packs by hand). **`geometry_records_glsl()`**: the
constants, `GFX_GEOMETRY_ERROR_MANTISSAS[256]` and both record sets. The build-time tool **`gfx_asset_shader_records`**
(source/assets/tools/shader_records.cpp) writes `<build>/source/assets/shaders/include/gfx/assets/geometry_records.glsl` when its
text changes (a stamp output, the file a byproduct: shaders recompile only when the text does; custom target
`gfx_asset_shader_records_glsl`, built by default); cache variables `GFX_ASSETS_SHADER_INCLUDE_DIRECTORIES`,
`GFX_ASSETS_SHADER_DEPENDENCIES`, `GFX_ASSETS_GEOMETRY_RECORDS_GLSL`; **`gfx_add_shaders(… DEPENDS …)`** (new argument).
**`gfx/assets/geometry.glsl`** (source/assets/geometry/shaders/include; docs/asset-formats.md "The GLSL of virtualized geometry"):
geometries and views from a page-table copy, error decoding, the level-of-detail test, the hierarchy, groups, clusters, pages,
entries, the drawing rule, where a resident cluster's data is in the pool, decoded positions, normals, texture coordinates and
triangles, feedback once a frame through a mark word per page-table word. **Decisions bit for bit**: `geometry_lod_ok()` now
decides without a square root — t = e × scale; not finite → never small enough (the old form said yes for a camera at 1e30, where
d² overflows); t ≤ near; (t + r)² ≤ (x² + y²) + z² — and `geometry_error_value()` is ldexp(float(2^(step/256)), code/256 − 128):
both used only by traversals (the cooked bytes do not change), both copied by the include with `precise` operations; Vulkan
rounds adds and multiplies correctly. `VirtualTextureFeedbackReadback::geometry_entries(frame)` reads a feedback buffer's entries
as `GeometryFeedback`. Constants `GEOMETRY_RECORD_LIVE`, `GEOMETRY_DECODED_PAGE_HEADER_BYTES`, `GEOMETRY_DECODED_CLUSTER_BYTES`.

**Tests.** gfx_assets_tests + 5: GpuRecordsTest (fields read and written where their descriptions say, packed fields keeping their
word's other bits; every description consistent, eight inconsistent ones found; the generated file is the library's text),
GeometryDecisionTest (every code decodes as a scaled mantissa, the scale increases, codes cover the errors they stand for; the
decision without a square root agrees with the exact distance form on 200 000 random spheres and views, half near the boundary,
outside a relative band of 10⁻⁵; the near distance; infinite errors). New executable **gfx_geometry_gpu_tests**
(tests/assets/geometry_gpu_test.cpp, test shader shaders/geometry_traversal.comp; every GPU, validation layers):
`TraversalsDrawTheCpusClustersFromEveryResidencyWhileStreaming` (two toruses, a pool of a third of their pages, a 96-update orbit
from near to far with the CPU's feedback; every sixth update the GPU traverses the copy just written: its clusters are the CPU's
for that copy's residency, its triangles the CPU's decoded bits, each geometry's cut closed, its pages the CPU's, each reported
once), `GpuFeedbackStreamsTheViewInAndTheBiasIsFollowed` (only the GPU's feedback, read back, loads pages: within a bounded
number of frames every page the view wants is resident and the cut is the one every page resident gives; a governor's pressure
raises the bias, the GPU follows the scale in the page table: the CPU's cut and pages with the same factor, fewer pages wanted),
`ErrorCodesAndHierarchyChildrenDecodeAsOnTheCpu` (all 65 536 codes and every child of every node, bit for bit; subnormal codes
may flush), `DecisionsMatchTheCpuBitForBitEvenOnDecisionBoundaries` (every page resident, 64 views, 32 placed exactly on a
group's boundary). Mutation-checked: the decision with a square root (the boundary test fails), feedback without the marks (pages
reported twice), errors decoded with exp2 (the decoding test fails at code 514/515), the triangles' 16-byte alignment (every
test) — each caught.

**Deviations, for validation.**

1. **AM7 split once more: DGF and the measurements move to AM7.4** — the AMD DGF codec (SDK 1.2.0, MIT; it builds with MinGW
   given `SIGTRAP`) and the benchmarks §8 lists (graph bytes per cluster, request → first coarse mesh, graph read/verify/upload,
   traversal 4- vs 8-wide on the CPU and the GPU, chunked vs single graph, meshopt vs DGF decode), recorded in PERFORMANCE.md.
2. **The include is a library of functions, not a traversal pass** (the passes are the application's; the test shader is one
   way: a pass per hierarchy level with indirect dispatches, then groups, then clusters); no persistent-threads traversal, no
   culling (frustum, occlusion) — what to draw is the application's.
3. **Generated: GLSL loaders over word buffers, not std430 struct declarations** — shaders read heads, page tables and the pool
   as words through the bindless storage buffers (packed fields need shifts anyway); the file is `gfx/assets/geometry_records.glsl`,
   the hand-written helpers `gfx/assets/geometry.glsl` (`cluster_hierarchy.glsl` in §8's text).
4. **Bit-identical decisions by changing the CPU's definitions** (no square root, errors as scaled mantissas) rather than a GPU
   tolerance; an infinite threshold is now never small enough.
5. **Feedback through `VirtualTextureFeedbackReadback`** (`geometry_entries()`), not a readback class of its own: a buffer serves
   virtual textures or geometry, not both at once; the marks buffer (a page reported once a frame) is the application's.
6. **No cross-fade hook** and no instancing helpers in the include (§8): the application draws a cluster where it wants.

### AM7.4 as built (2026-12-06): the DGF codec and the measurements of virtualized geometry

**Built.** **AMD's DGF SDK 1.2.0** (MIT; `gfx_require_dgf()`: release archive v1.2.0, SHA-256 d7a1edd8…e1a5, not its CMake
project): target `gfx::dgf` (DGFLib, C++17, in the runtime `gfx::assets`) and `gfx::dgf_baker` (DGFBaker's cluster builder,
packers, quantization and strips, C++20, in the cooker `gfx::asset_import`), both without warnings (`-w`), `SIGTRAP` defined as 5
on Windows (DGF_ASSERT raises it; MinGW's <signal.h> has none). In the manifest and THIRD_PARTY_LICENSES.md. **`GeometryCodec`**
{`MESHOPTIMIZER` 0, `DGF` 1} at byte 84 of the head (was reserved: the version stays 1, a zero byte is the old format);
`GeometryView::codec()`; constants `GEOMETRY_DGF_BLOCK_BYTES` 128, `_BLOCK_TRIANGLES` 64, `_OFFSET_BITS` 16,
`GEOMETRY_DGF_POSITION_BIAS` 2^23. **DGF pages** (docs/asset-formats.md "Virtualized geometry"): a header, a record per cluster,
the blocks, the vertex tables, meshoptimizer's vertex codec over every vertex's attribute words, and meshoptimizer's codecs over
the **fallback** clusters (spanning 2^16 grid steps or more on an axis, or refused by DGF's packer). Positions are the
geometry's grid coordinates minus the bias, encoded exactly (an explicit exponent of 0, raised over trailing zero bits), so
`read_geometry_page()` decodes both codecs to the same bytes and everything after it (pools, traversals, the validator, the
export) is unchanged. Runtime decoder (types/dgf_codec.cpp, a plain TU behind std-free dgf_codec.hpp): a block copied into a
zeroed 512-byte buffer, its header checked (no opacity micromaps or user data, constant geometry identifier, counts, offset
widths, exponent 127–151, front buffer within the block) before DGFLib decodes it; indices, vertex tables, each cluster vertex in
a block and every triangle once checked by read_geometry_page(); DGFLib's assertions counted (a delegate that returns: no
SIGTRAP), a counted assertion makes the page CORRUPT. Encoder (import/dgf_encode.cpp, plain TU): one cluster at a time through
DGFBaker (explicit exponent 0, exponent adjustment, vertex table, no welding, no internal threads, the SAH packer); while it
encodes, DGFLib's assertions **throw** (`gfx_dgf_throw_assertions()`), so a packer that asserts gives up instead of looping on;
every encoded cluster is decoded again and compared (positions, each vertex covered, the triangles as sets with their winding)
before it is kept. `GeometryCookSettings::codec`, `GeometryCookStatistics::dgf_clusters/_blocks/_fallback_clusters`, sidecar key
`scene.geometry.codec`, the settings text names the codec. **`gfx_geometry_benchmark`** (benchmarks/assets/geometry_benchmark.cpp):
cooked sizes per codec, compression and hierarchy width; page decoding; the graph's verification, hashing and copy against its
size; request → first coarse mesh from a pack on disk; graph first against interleaved reads; the CPU traversal 2-, 4- and
8-wide. CTest `AssetBenchmark.GeometrySmoke`.

**Measured** (docs/PERFORMANCE.md §9; 1 000 000 triangles, Release): graph 36.9 bytes a cluster (cluster records 32 of them),
4.3 % of the file, 0.60 bytes a source triangle; DGF holds 99.3 % of the clusters in blocks but stores 1.46× the bytes (zstd)
and decodes 37 % slower on the CPU (0.52 against 0.83 GiB/s decoded); `parse()` 2.7 GiB/s (0.21 ms a million triangles);
request → first coarse mesh 1.1–1.4 ms (head read 0.5 ms, parse 0.2 ms, add + first update 0.5 ms); one read of the head
against two dependent reads 0.25–0.28 against 0.28–0.33 ms; CPU traversal 44 µs a view whatever the width (8-wide 1–4 %
faster, 2-wide 5–9 % slower); GPU traversal (102 400 triangles, every page resident) 181 µs RTX 5060 / 530 µs Intel 4- or 8-wide,
222–228 / 610–615 µs 2-wide (about 10 / 30 µs a pass). **Decided from them** (as recommended): meshoptimizer stays the default
codec, one graph per geometry (no chunks), graph first (root pages in the head), 4-wide hierarchies by default.

**Tests.** gfx_asset_import_tests + 3: `GeometryCodecTest.DgfPagesDecodeToWhatMeshoptimizerPagesDecodeTo` (the same torus cooked
with both codecs: every page decodes to the same bytes, the validator finds nothing, whole levels are watertight, the same
bytes on 1 and 8 threads, with LZ4 and stored pages; a sidecar's `"codec": "DGF"` round trip, its settings text different, an
unknown codec refused), `ClustersTooWideForDgfOffsetsGoThroughTheFallbackStreams` (on a 12-bit grid every cluster in blocks, on
an 18-bit grid some through the fallback streams; both pass the validator and decode as meshoptimizer's pages), `DamagedDgfPagesAreFoundOrDecodedSafely`
(a root page damaged and resealed: a block count, a vertex-table entry and a cluster's block count found; 3 000 random damages,
anywhere and in the blocks only, each CORRUPT or decoded without fault). gfx_geometry_gpu_tests + 2:
`TraversalsOfTwoFourAndEightWideHierarchiesAreMeasured` (every GPU: the measurement above; every eighth traversal checked against
the CPU, each traversal's cluster count against the CPU's with every page resident). CTest + 1: `AssetBenchmark.GeometrySmoke`.
Mutation-checked: without the cooker's extent check DGF's packer asserted and spun on (a test ran 10 minutes at full CPU) —
the assertions now throw while encoding, and with that the codec tests pass without the extent check (each guard alone
suffices; the extent check saves the packer's time).

**Found.** The provider's page-table copies lag the pages' RESIDENT state when updates outrun the GPU (an optimized build's
loop: page-table writes wait for staging the GPU gave back): the measurement waits until every copy holds every page — by design
(the copies stay closed under dependencies), noted for applications that test residency through `page_state()`.

**Deviations, for validation.**

1. **DGF decoded on the CPU into the pages' GPU layout** — both codecs give the pool the same bytes; no GPU decoder, no DGF
   blocks handed to ray tracing acceleration structures (no ray tracing path reads geometry pages yet: that is where DGF pays,
   on hardware that reads its blocks).
2. **A codec per geometry, a fallback per cluster**: clusters DGF cannot hold go through meshoptimizer's codecs inside the
   same page, rather than the cooker refusing DGF or splitting clusters.
3. **The format did not change otherwise**: the measurements kept one graph per geometry, graph first and 4-wide hierarchies
   (no chunk tables, no plan-ahead tables); chunks remain a follow-up for single geometries of tens of millions of triangles.
4. **Measured on a synthetic mesh** (a bumpy torus: no large production mesh in the repository); the GPU traversal measured by a
   test of gfx_geometry_gpu_tests (it prints), not a benchmark program; the graph's upload measured as the provider's add and
   first update on a simulated GPU (the CPU side; the GPU copy of a 589 KiB head is not timed).
5. **The cache key names the codec**: a derived-data cache cooks scenes with geometry once more (their settings text changed).

### AM8.1 as built (2026-12-06): worlds and their cells — positions, formats, cooking and the pack's order

AM8 is split in three committed steps: **8.1** world positions, the world and cell formats, cooking scenes into worlds, the
pack's cell-by-cell order and the seeks report (this step); **8.2** the streaming runtime (sources, policy with hysteresis and
prediction, cell states, time-sliced activation, fast travel, cancel and reverse, persistence hook, memory guard); **8.3** the
physics activator (gfx::assets_physics) and `gfx_world_simulation` (seeded world, scripted paths, report).

**Built.** Runtime partition `gfx.assets.types:world` (types/world.cppm/.cpp; it re-exports `gfx.core.math`):
**`WorldPosition`** {64-bit cell per axis, float offset in [0, cell size)} with `world_position(meters)` / `(cell, local)`,
`normalized_position()`, `translated_position()`, `world_difference()` (the cells' difference in integers, the offsets' in
doubles), `relative_position()` → core `Vector3` near an origin the application picks, constexpr `world_cell()`; a remainder
that rounds up to the cell's size becomes the next cell's corner. **`WorldAsset`** (`GWLD`: header, data layers with names and
contiguous cell ranges, 64-byte cell records — coordinates, layer, manifest GUID, instance bounds relative to the cell's corner,
counts) and **`WorldCellAsset`** (`GCEL`: header, assets {GUID, variant, `WorldCellAssetFlag::SHARED`}, 48-byte instances {asset,
collision or `WORLD_NO_ASSET`, translation from the corner, unit rotation, scale}) — docs/asset-formats.md "Worlds";
`WorldView`/`WorldCellView::parse()` check everything (sizes, reserved bytes, versions → `UNSUPPORTED_VERSION`, counts against the
limits, names, layer ranges, the header's cell range equal to the cells', cells unique per layer — the one allocation, a sorted
key list, `OUT_OF_MEMORY` when it fails —, finite bounds not inverted, references in range, unit rotations within 10^-3);
`write_world()`/`write_world_cell()` deterministic, refusing (`DECODE_FAILED`) what the readers would; `world_cell_key()`.
Enumeration `WorldCellAssetFlag`; constants `WORLD_ASSET_TYPE_NAME` "World", `WORLD_CELL_ASSET_TYPE_NAME` "WorldCell",
`WORLD_FORMAT_VERSION` 1, `WORLD_CELL_SIZE` 128 m, `WORLD_DEFAULT_LAYER` "default", `MAXIMUM_WORLD_LAYERS` 64,
`MAXIMUM_WORLD_LAYER_NAME_BYTES` 255, `MAXIMUM_WORLD_CELLS` 2^22, `MAXIMUM_WORLD_CELL_ASSETS` 2^16,
`MAXIMUM_WORLD_CELL_INSTANCES` 2^20, `MAXIMUM_WORLD_CELL_COORDINATE` 2^30 − 1, `WORLD_NO_ASSET`, `WORLD_KEY` "world".
Cooking (`gfx.assets.import`, import/world_cook.cpp): **`SceneWorldSettings`** {cell_size, layer} in `SceneCookSettings::world`
and the sidecar's `scene.world` (even `{}`; in `settings_text()` with the GUID); **`cook_scene_world()`** (called by
`cook_scene()`): nodes' world poses composed parent by parent in doubles (a cycle, a missing parent, a pose that is not finite
or a rotation without length refused), each node carrying a mesh an instance in the cell of its bounds' center (the mesh's box's
8 corners placed), drawing `mesh/<i>` or `geometry/<i>`, colliding with `collision/<i>`; cells along a **Hilbert curve** over
their range (`hilbert_index()` of the virtual textures); a manifest per cell `cell/<layer>/<x>/<z>` (assets in first-use order,
SHARED when another cell lists them, bounds rounded outward) and the world `world`; **every part's pack order**
(`CookedSceneAsset::pack_order`, `CookedAsset::pack_order`): the world 0, cell r's manifest `(r + 1) << 32` then what only that
cell needs (depth first through dependencies and a geometry's page data) `| k`, what several cells need after every cell, what
none needs last. `write_asset_pack()` writes the data by pack order, then GUID (the entry table stays sorted; order 0 everywhere
gives the previous bytes). The scene's derived-data entry is now `GSC2` (pack orders stored; `GSCN` entries are misses).
**`inspect_world_pack(pack, merge gap)`** → `WorldPackLayout` {per cell `WorldCellLayout`: entries needed (manifest, listed
assets, their dependencies, geometry page data, transitively), shared entries, bytes, runs of all and of its own entries; seeks
and own seeks summed}.

**Tests.** gfx_asset_import_tests + 4: `WorldPositionTest.PositionsStayExactFarFromTheOrigin` (a trillion meters out: cells and
offsets exact, a billion meters moved and back, exact differences, relative positions near an origin, carries, the rounding
corner case, 10 000 random places), `WorldFormatTest.WorldsAndCellsRoundTripAndDamagesAreFoundOrReadSafely` (two layers and a
manifest field by field, 17 inconsistent descriptions refused or — one place in two layers — accepted, versions, reserved
bytes, ranges, sizes, flags; 3 000 random damages refused or read with every reference in range),
`WorldCookTest.InstancesLandInTheCellsOfTheirCentersAndPacksOrderEachCellsAssets` (a town of 3 × 3 cells of 32 m — a building of
its own and two shared trees each — and a tree under a turned parent: cells, Hilbert order, instance poses relative to the
corners, SHARED flags, collision indices, pack orders; the same parts on 4 threads; without a world no pack order; cycles,
missing parents, poses, distance, GUID, layer, no instance refused), `SceneCookTest.WorldsCookIntoPacksWhoseCellsReadTheirOwnAssetsInOneRun`
(a .glb street of 4 × 4 cells of 16 m through a sidecar and the cooker: sidecar round trip and refusals, 36 parts, every cell's
own entries in one run — 15 seeks in all, the last cell next to the shared ones — against scattered entries in GUID order, a
pack without a world refused, the cache's second cook giving the same pack, the world, a cell and its block loaded through the
manager). Mutation-checked: without the pack order the one-run test fails; composing poses without the parent's rotation the
cooking test fails.

**Deviations, for validation.**

1. **AM8 split in three** (above).
2. **A scene cooks into a world of one data layer** (its sidecar's layer); a world joining several scenes' layers is written by
   `write_world()` (tested) but no tool merges scenes yet — sub-worlds and switched layers come with the streamer (AM8.2), and a
   world assembled from several sources with the example (AM9).
3. **No HLOD quadtree yet**: far cells' coarse representations (HLOD meshes, impostors) are left to virtualized geometry's
   coarse levels; a quadtree of HLOD cells is a follow-up if the simulation shows far cells cost too much.
4. **Shared assets in the same pack, after every cell** (the design said "in common packs"): one pack per scene keeps the
   cooker's output one file; a cell's shared assets are then one more run (one seek) — measured by the report.
5. **Instances placed by the center of their bounds** (an instance spanning cells belongs to one; its cell's bounds reach past
   the cell, as recorded) and **a parent's non-uniform scale under a rotated child kept per axis** (a lossy scale: a pose cannot
   hold a shear).
6. **The manifests list assets without pack dependencies**: loading a manifest loads nothing else; the streamer requests what
   it lists (`AssetManager::request_bundle`), so a cell's load can be cancelled asset by asset (a pack dependency would hold
   them with the manifest, and `MAXIMUM_ASSET_DEPENDENCIES` is 64).

### AM8.2 as built (2026-12-06): the world streamer

**Built.** Module `gfx.assets.world` (source/assets/world/streamer.cppm/.cpp, in gfx::assets, re-exported by `gfx.assets`):

- **`WorldStreamer`** (ResidencyProvider; description `WorldStreamerDescription` {manager, world (a READY `WorldAsset`), activators,
  state provider, layers enabled at first, load and unload radii, prediction seconds, maximum loading cells, activation budget,
  fast-travel radius, blocking fast travel, minimum radius factor, relax updates, retry updates}). The world's bytes are copied
  (a reload of the asset does not pull the view from under it); cells are found through a sorted (layer, x, z) table.
- **Sources** (`StreamingSource` {WorldPosition, velocity, view direction, radius scale, importance}; `add_source()` →
  `StreamingSourceHandle` with a generation, `update_source()`, `remove_source()` refusing handles it did not give or removed).
  Any number: split screen, AI or physics focus, a fast-travel target.
- **Policy**, each update: for each source the cells of enabled layers within the unload radius (× radius scale × the guard's
  factor) of its position or of the segment its velocity covers in the prediction time; a cell is **wanted** within the load
  radius of either, **kept** within the unload radius (hysteresis), **critical** when a source stands in it (or, fast-travelling,
  within the fast-travel radius of the destination). Its **key**: meters from the source, cells reached by prediction alone
  `WORLD_PREDICTION_KEY_SHARE` of the way further, `WORLD_BEHIND_VIEW_PENALTY` cell more behind the view direction, divided by the
  source's importance; the smallest of any source. Priority from the key: CRITICAL (critical), HIGH (nearer than a cell),
  NORMAL, LOW (prediction alone). All positions are taken relative to each source's cell: exact at any distance from the origin.
- **Cell states** (`WorldCellState`): REQUESTED (the manifest requested; at most `maximum_loading_cells` REQUESTED or LOADING,
  critical then smallest keys first) → LOADING (the manifest READY: its assets requested as one `Bundle` per variant, references
  kept in the manifest's order; a more urgent priority asks again) → LOADED (every member READY or LOAD_FAILED) → ACTIVE (every
  `CellActivator` done) → DEACTIVATING (no source keeps it) → UNLOADED (references released: the assets join the manager's
  unreferenced LRU, found again if the cell comes back before they are evicted).
- **Activation in time slices** on the update's thread: LOADED cells critical then nearest first, then DEACTIVATING cells farthest
  first, under one `ActivationBudget` per update (`expired()`, `remaining()`); activators are called in order (deactivated in
  reverse), each returning true once done; each kind makes one call per update even when the budget is spent (never stuck).
- **Cancel and reverse**: REQUESTED or LOADING cells no source keeps are dropped (the manager cancels loads not started); a LOADED
  cell dropped during its activation is deactivated by the activators already called (the one it was in the middle of too); a
  DEACTIVATING cell wanted again finishes its deactivation and is activated again without loading anything.
- **Fast travel**: `fast_travel(source, destination)` moves the source (velocity cleared), takes the cells within
  `fast_travel_radius` of the destination as the minimal set (critical: requested and activated first), activates without a budget
  while blocking, and ends once the minimal set is ACTIVE (`fast_travel_progress()`); the old place's cells leave by the policy.
- **Persistence hook**: `WorldStateProvider::cell_activated()` after every activator, `cell_deactivating()` before the first.
- **Memory guard**: `shrink()` multiplies the radii by `WORLD_RADIUS_SHRINK_HIGH`/`_CRITICAL` (not below
  `minimum_radius_factor`) and returns what the cells beyond the new unload radius hold (released at the next update); every
  `relax_updates` quiet updates the factor rises by `WORLD_RADIUS_RELAX_STEP`. `usage()` is 0: the manager accounts the bytes.
- **Retries**: a cell whose manifest failed keeps the failed reference for `retry_updates` updates; wanted after that, the manifest
  is reloaded (`AssetManager::reload()`: requesting it again would give the cached failure back) and the cell waits while the
  reload runs. Failed manifests no source keeps are let go.
- **Metrics** (`WorldStreamerStatistics`): cells per state, requested/loaded/activated/deactivated, cancelled, reversed, failed
  manifests, prefetched (requested for a predicted path alone) and prefetch hits (a source then came within its load radius),
  **entered_not_ready** (a source's cell changed to one of an enabled layer that is not ACTIVE; not counted for a source's first
  cell nor during its fast travel), activation time of the last update and the most of any, radius factor, latencies request →
  LOADED and → ACTIVE (`LatencySummary`). `deactivate_all()` releases everything through the activators; the destructor releases
  references without calling them.
- Enumeration `WorldCellState`; constants WORLD_LOAD_RADIUS 256, WORLD_UNLOAD_RADIUS 320, WORLD_PREDICTION_SECONDS 2,
  WORLD_MAXIMUM_LOADING_CELLS 16, WORLD_ACTIVATION_BUDGET 1 ms, WORLD_PREDICTION_KEY_SHARE 0.5, WORLD_BEHIND_VIEW_PENALTY 0.5,
  WORLD_MINIMUM_RADIUS_FACTOR 0.5, WORLD_RADIUS_SHRINK_HIGH 0.85, WORLD_RADIUS_SHRINK_CRITICAL 0.7, WORLD_RADIUS_RELAX_STEP 0.1,
  WORLD_RELAX_UPDATES 120, WORLD_RETRY_UPDATES 60.

**Tests** (tests/assets/world_streaming_test.cpp, in gfx_assets_tests; a synthetic world in a MemoryAssetSource — cells of 32 m,
each listing two numbers of its own and one shared by its 2 x 2 block — and an activator checking that every cell it gets has its
manifest and every asset READY or LOAD_FAILED): + 15 `WorldStreamerTest`:
sources walking two sides of a square at 3, 12, 48 and 150 m/s (60 frames a second) never enter a cell before it is ACTIVE, never
hold more than the loading limit, keep only cells within the unload radius plus the prediction's reach, and at 150 m/s prefetch
cells that are then reached; reads taking 300 µs on the manager's IO thread keep up with frames of 4 ms (and, standing at the end,
the cells loaded on the way stay within the unload radius: hysteresis); one cell loading at a time, cells come in the order of their
keys (own cell first, those behind the view later); activation of ten 200 µs units a cell under 1 ms: at most 6 units an update,
every cell over several updates, an update with a LOADED cell never without a call, a budget of 1 ns one call an update; cells piled
up REQUESTED and LOADING (one load started a pump) dropped when the source leaves, their loads cancelled, and a move without fast
travel into a cell not loaded counted once; DEACTIVATING cells wanted again finish and come back without any load; cells dropped
half activated undone by the activators called, by the policy and by deactivate_all(); a fast travel's 3 x 3 minimal set loaded
first and activated in three updates, the rest after, walking on without an early entry; data layers enabled and disabled; the
memory guard under CRITICAL and HIGH pressure (factor 0.7, floor 0.5, relaxed back to 1 and every cell back); the state provider's
restore after the activators and save before them, per cell `A R S D` repeated; a manifest failing once reloaded after the retry
updates; the same walk a million cells from the origin activating the same cells in the same order; two sources streaming their own
surroundings, one removed, stale and null handles refused; descriptions refused with every problem named (6 at once, a manager
without WorldCellAsset). **Mutation-checked** (scratchpad am82/mutate.py): no prediction, the budget ignored between cells, no
reversal, partial activations released, entries never counted, no hysteresis, no retry reload, a guard that never relaxes, keys
ignored — each caught.

**Found by the full Release run**: two of AM7.3/AM7.4's GPU geometry tests on Intel
(`DecisionsMatchTheCpuBitForBitEvenOnDecisionBoundaries`, `TraversalsOfTwoFourAndEightWideHierarchiesAreMeasured`) waited for
every page — and every page-table copy — by counting updates (200, 4000): under the full parallel suite the sink's staging came back
from a busy GPU too late (7 of 30 pages resident). The fixture's `update_until()` and `update_until_every_copy_holds()` now wait up to
`UPDATE_TIME_LIMIT` (60 s) by time, every such loop of that file uses them, and the decisions test waits for complete copies instead
of four more updates. Checked: the geometry GPU tests 3 times beside the rigid GPU XPBD and geometry provider tests (107 × 3, -j 16,
Release) and in Debug.

**Deviations** (for validation):

1. **No HLOD quadtree, no distance LOD set by the streamer**: a cell is loaded whole; coarse versions are the pillars' own (virtual
   textures' tails, geometry's root pages — their providers stream finer data on demand). HLOD cells come with a format that has
   them (AM8.1 deviation 3).
2. **Sub-worlds are streamers**: one WorldStreamer per world (several on one manager), not sub-worlds inside one streamer; data
   layers are switched with `set_layer_enabled()`, without a priority per layer.
3. **The memory guard is a ResidencyProvider**: it shrinks when the governor (or the application) asks, and does not query the
   governor itself.
4. **Blocking fast travel activates every LOADED cell without a budget**, not only the minimal set (a loading screen); the travel
   ends once the minimal set is ACTIVE.
5. **Metrics**: no IO bytes a second nor cells a second in the streamer's statistics (the manager's statistics count bytes; rates
   are the application's), no "frames with a cell not ready" but the count of entries into cells not ACTIVE.
6. **Partly activated cells**: the activator contract gained "a cell dropped during its activation is deactivated by the
   activators called so far" (not in §9).

### AM8.3 as built (2026-12-06): the physics activator and the world simulation

**Built.** `gfx.assets.physics` (gfx::assets_physics, now also `export import gfx.physics.interface`) gained
**`PhysicsCellActivator`** (physics/world_activator.cpp), a WorldStreamer `CellActivator`: an activated cell gets a STATIC rigid
body at `relative_position(cell corner, origin)` (user data = the cell's index) and, one instance a unit of work within the
activation budget, a collider per instance whose collision asset is a PhysicsAsset with a shape — pose = the instance's
translation and rotation from the corner, material, filter and contact events from the description, user data =
`world_instance_user_data(cell, instance)` (cell << 32 | instance). Deactivation destroys the colliders one a unit of work, last
first, then the body. **`origin`** is a WorldPosition (physics worlds have no origin shift): positions are exact wherever the world
is and precise near the origin; **`rebase(origin)`** moves every cell's body. **`instance_of(body, collider)`** →
`std::optional<CellInstance>` {cell, instance} answers which instance a query's or contact's hit stands for (the physics interface
has no lookup from a collider handle to its user data): constant time to the cell (`body_cells` map), linear in its colliders.
`cell_body(index)`, `statistics()` {cells, colliders, created, destroyed, missing_shapes, scaled}. Refusals name every problem
(no manager, no world, a cell size not positive and finite).

**`gfx_world_simulation`** (benchmarks/assets/world_simulation.cpp; links gfx::assets, plus gfx::assets_physics and gfx::physics
when built → `GFX_WORLD_SIMULATION_PHYSICS`): a seeded world (48 × 48 cells of 64 m by default; each cell's manifest lists 6 own
assets, 2 shared with its 4 × 4 block and one collision box; 4 instances an asset, one of them with the collision shape) written
straight into a pack on disk in the cooker's order — the world, each cell's manifest and own assets along a Hilbert curve, the
shared assets after — and streamed back through `ThreadPoolIoBackend` + `VirtualFilesystem` (unbuffered) + `PackAssetSource`, an
AssetManager on a `ThreadJobScheduler` and a WorldStreamer. Activators: `DrawingStandIn` (a few µs of work per instance) and, with
`--physics`, the PhysicsCellActivator over a reference physics world stepped every frame. Scenarios: a closed path walked at each
`--speeds` (2, 6, 30, 120 m/s), then `--fast-travels` blocking fast travels with a 6 m/s walk between them; each on a fresh
manager and streamer after a loading screen (fast travel to the start, pumped without pacing), 60 frames a second in real time.
Report (Markdown, `--report`): entries into cells not ACTIVE (the gate: exit 1 above zero), initial load, late frames, hitches (a
frame's pump + update above `--hitch-ms` 4), worst frame, update p50/p99, activation maximum, request → LOADED and → ACTIVE p50/p99,
cells and MB a second, prefetch hits, colliders, physics step p99, fast travels' times. **`--pumps 2`** pumps the manager again
after the streamer's update. CTest **`WorldSimulation.Smoke`** (label example: 24 × 24 cells of 32 m, 2 s, 6 and 60 m/s, two fast
travels, `--physics` when built).

**Measured** (docs/PERFORMANCE.md §10, Release): no entry into a cell not ACTIVE at 2–120 m/s nor after fast travels, no hitch,
worst frame ≤ 1 ms with physics; a cell takes **four pumps** from its request to ACTIVE (its manifest filed at a pump, published at
the next; its assets the same), 66 ms at 60 Hz; pump, update, pump makes it two (33 ms) and fast travel 84 → 51 ms. The loading
screen (unpaced) loads its ~49 cells in 12–35 ms: IO is far from the limit (3 MB/s at 120 m/s).

**Tests.** `PhysicsCellActivatorTest` (4, in gfx_assets_bridge_tests, which links gfx::physics when built: reference physics
worlds): colliders at their instances relative to the origin — the same world near the origin and a million cells away gives the
same hit points to the bit, the rotated box's corner hit, drawn-only / scaled / missing-shape instances skipped and counted,
`instance_of()` for every hit, everything removed when the source leaves; rebase moves every cell's body; a 1 ns budget makes one
collider an update while activating and destroys one an update while deactivating; refusals (3 problems at once).
**Mutation-checked** (scratchpad am83/mutate.py): activation budget ignored, absolute positions, scaled instances kept, rebase
ignored, deactivation doing nothing, rotation ignored, instances recorded wrong, deactivation not sliced — each caught.

**Deviations** (for validation):

1. **Instances with a scale other than 1 get no collider** (counted in `statistics().scaled`): the physics library's shapes are
   not scaled; cooking scaled shapes per instance would be a cooker change (a shape per scale) left for when a scene needs it.
2. **The physics world is not shifted**: `rebase()` moves the activator's static bodies; dynamic bodies, joints and the rest of
   the application's physics are the application's to move (the physics interface has no origin shift).
3. **`instance_of()` added** (not in §9): without it a hit's instance can only be found through `Collider::description()`, which
   needs the Collider object only the activator holds.
4. **The simulation writes its world straight into a pack** (WorldDescription/WorldCellDescription and PackWriter) instead of
   cooking a scene: the cook path is AM8.1's (tested there); a seeded generator scales to thousands of cells in a second.
5. **The simulation's physics is the reference backend** on the frame's thread (the project's default, GPU XPBD, needs a device:
   the windowed combined example of AM9 runs it); its drawing activator is a stand-in (no renderer: AM9's examples draw).
6. **No baseline gate yet**: the per-machine baseline with the 5 % median gate (§11) comes with AM10's profiling; the report and
   the zero-entries gate exist.

### AM9 plan (2026-12-06): six committed sub-steps

AM9 grew with the user's request (§15: an example per technique and one combining them with physics), so it is built and
committed in six sub-steps. Every example is a windowed program in `examples/assets/` with a metrics HUD (gfx::ui), launch.json
configurations (Debug, and Release without a debugger), a scripted run under CTest with the validation layers on each GPU
(`--device`), and frames that pump the manager twice (pump, update, pump: PERFORMANCE.md §10). Their content is **generated
and cooked by the example on its first run** — sources and sidecars written into `<build>/examples/assets/<example>_content/`,
cooked by `AssetCooker` through a derived-data cache into a pack beside them (later runs find everything cached) — so no large
binary file enters the repository, and the cooker, the sidecars and the packs are part of what each example shows.

1. **AM9.1 The examples' framework and the asset manager's basics**: `examples/assets/common/` — options, platform window,
   instance and device (graphics, compute and transfer queues), swapchain, depth, frame pacing, UI and HUD, a camera rig,
   scripted frames, captures, validation messages failing the run; content helpers (generated sources, sidecars, cooking into a
   pack, mounting); a mesh renderer drawing cooked meshes, materials and textures from the asset manager's GPU buffers by
   vertex pulling. **`gfx_asset_basics_example`**: typed loads of a cooked scene's meshes, materials and textures uploaded through
   `GraphicsGpuSink`; a bundle loaded with a progress bar; hot reload (`AssetHotReloader`) of a source the script edits while
   the example runs, the new version drawn behind the same handles.
2. **AM9.2 `gfx_virtual_texture_example`**: a terrain sampled from a large virtual texture cooked from a procedural tiled
   source; feedback read back, page-table copies, residency and mip bias under memory pressure in the HUD.
3. **AM9.3 `gfx_virtual_geometry_example`**: a large cluster-LOD mesh streamed into the geometry pool and drawn from it; the
   LOD cut, pages and residency in the HUD.
4. **AM9.4 `gfx_world_streaming_example`**: a cooked world of cells streamed around a moving camera; cell states, fast
   travel and the memory guard in the HUD.
5. **AM9.5 `gfx_asset_world_example`**: the three combined, with physics and collisions on the project's default physics
   backend (GPU XPBD on the example's device): streamed cells' collision shapes through `PhysicsCellActivator`, dynamic bodies
   falling onto and colliding with the streamed world.
6. **AM9.6 Migration**: §10's loaders moved to the asset manager, the lint, `docs/asset-migration.md`.

### AM9.1 as built (2026-12-06)

**The examples' framework** (`examples/assets/common/`, compiled into each program as the sandbox's modules are):
`asset_examples.application` — `ExampleOptions` (`--backend`, `--device`, `--frames`, `--validation`, `--script`, `--capture`,
`--capture-frame`, `--content`, `--regenerate`; the rest left to the example), `ExampleApplication` (platform window, Vulkan
device with a graphics and a transfer queue — a compute queue on request —, `WindowSwapchain`, `FrameTimeline` and
`FrameCommandPools` for two frames in flight, a reversed-depth D32 buffer, the UI over the scene in a second pass, an orbit
camera and a fly camera on F, captures to PPM, validation messages counted, `ScriptChecks`) driving an example's callbacks
(update with the UI frame, prepare, draw in the scene pass, finish, synchronize: the submission's timeline waits and signals);
`ExampleSkipped` → exit 77 for a GPU index the machine does not have. `asset_examples.content` — `encode_png()` (stored
deflate), `write_file()`, `write_sidecar()` (format_meta), generated meshes (box, plane, sphere, torus) and materials,
`gltf_text()` (one buffer as a base64 data URI, images by URI beside the scene), `cook_pack()` (AssetCooker through a
DerivedDataCache, then write_asset_pack) and `MountedPack` (ThreadPoolIoBackend, VirtualFilesystem with the pack mounted
unbuffered, PackAssetSource). `asset_examples.mesh_renderer` — `MeshRenderer` draws a cooked `MeshAsset` from the buffers the
manager uploaded: the vertex shader pulls the interleaved cooked vertices from the vertex buffer's bindless index
(`GpuSink::shader_index()`), whatever attributes the cooker kept (a layout word: stride, normal and UV0 offsets; octahedral
normals, half UVs), the index buffer bound from `GraphicsGpuSink::buffer()`, one draw per submesh with its material's factor
and base color texture (`drawn_material()`/`drawn_materials()` resolve READY materials and textures through the manager);
push constants 128 bytes.

**`gfx_asset_basics_example`** (`examples/assets/basics/`): on its first run (or `--regenerate`, or another content version)
it writes `source/` — `scene.gltf` (ground, crate, ball, ring; four materials, two textured by `textures/checker.png` and
`textures/crate.png`), `textures/logo.png` and `settings.json`, each with its sidecar (fixed GUIDs; textures BC7 FAST) — and
cooks them into `basics.gfxpack` through `cache/` (13 assets, 125 KiB; 1.4 s cold in Debug, 10 ms from the cache). An
AssetManager on a ThreadJobScheduler with a GraphicsGpuSink on the transfer queue loads typed requests (the meshes by
`derive_asset_guid(scene, "mesh/<i>")`, their materials and textures following as dependencies; the standalone texture; the
crate's texture; the settings blob) and a bundle of all thirteen, whose progress the HUD shows; the logo texture is drawn on
a second crate with a material made in code; the ring spins at the settings' `spin`. An `AssetHotReloader` watches `source/`
(patch packs in `patches/`): an edited file is cooked again and its new version replaces the old one behind the same handles.
Frames: pump, the reloader's poll, pump; the submission waits for `uploads_wait()`. `--script`: everything READY (24–550 ms),
the bundle without failures, the meshes' buffers, then repaints the crate's PNG and changes the settings' spin from the
example — each reload event with the same handle, new texels / the new spin — and puts both back (15 checks). CTest
`AssetBasicsExample.Device{0,1}` (`--script --validation`, content per GPU in `basics_content_test_device<N>`, exit 77
without that GPU); launch configurations "gfx: Asset basics example" (Debug, validation) and "(Release, no debugger)".

Deviations and findings:
1. **The file watcher missed quick edits — fixed in core**: on MinGW `std::filesystem::last_write_time` has whole seconds
   (libstdc++ reads `_wstat64`), so the second of two same-size edits within a second looked unchanged; the script's second
   settings edit was missed on the Intel GPU (frames fast enough to edit within a second). New module **`gfx.core.file_stamp`**
   (`FileStamp {time, size}`, `file_stamp(path)`: `GetFileAttributesExW` 100 ns, `stat` nanoseconds elsewhere) used by the
   asset FileWatcher, the animation library's hot reload and the Vulkan shader hot reload (all three compared whole seconds).
   Tests FileStampTest, FileWatcherTest/{NATIVE,SCANS}.QuickEditsOfTheSameSizeAreEachReported; detector
   `StandardLibraryDefect.LastWriteTimeHasWholeSeconds` (CLAUDE.md §6 defect 19).
2. **Reclamation counts pumps**: an application pumping twice a frame sets `reclamation_frames` to twice the frames it keeps
   in flight plus one (the example: 6), or a replaced version's GPU objects could be released while a frame still draws them.
3. **Scene nodes place nothing** outside world cooking (AM5.1 cooks meshes, not node transforms): the example places its
   meshes itself.
4. **Frame rates not measured**: the workstation was locked during the session (presentations stall at ~3 a second for every
   windowed example, the existing ones included); the scripted runs pass at any rate.
5. **A storage test waited by a count of pumps**: `AssetPackSourceTest.TheManagerLoadsFromMountedPacksAndFailsDamagedChunks` ran
   out of its 100 000 pumps once in the full Release suite (its reads run on the IO backend's threads); it now waits by time
   (`pump_until_time()`, 60 s, in the tests' support module).

### AM9.2 as built (2026-12-07): the virtual-texture example

**`gfx_virtual_texture_example`** (`examples/assets/virtual_texture/`): a terrain 2 km across (a height field of five
waves, evaluated with its slopes on the CPU and again in `terrain.glsl`) colored by one virtual texture. On its first run (or
`--regenerate`, or another size or encoding) a `TiledImageSource` makes the terrain's colors row by row on jobs — water, sand,
grass, rock by slope, snow by height, paths, a survey grid every 256 m, the hills' shading baked in — and
`cook_virtual_texture()` turns them into the head and the tile data, written into `terrain.gfxpack` (the tile data stored as
it is, each tile compressed alone); the cooker holds a few tile rows of each level, never the image. Options `--texture-size`
(a power of two, 1024 to 32768; 8192 by default: a quarter meter a texel), `--grid` (the terrain's cells, 512 by default),
`--encoding bc1|bc7` (BC1 FAST by default). The AssetManager loads the head; once it is READY a `VirtualTextureProvider` (one
pool of the head's tile size and format, `page_table_entries` the texture's tiles) streams the tiles on the manager's jobs into
a pool the terrain's fragment shader samples through `gfx/assets/virtual_texture.glsl` (`gfx_virtual_texture_lod()` from the
UV's derivatives, `gfx_virtual_texture_sample()` trilinear with the finest resident ancestor's tile as the fallback); one
pixel of each 8 × 8 square a frame (`gfx_virtual_texture_feedback_turn(pixel, frame, 8)`) appends the tile it wanted to a
feedback buffer of 65 536 entries, read back two frames later (`VirtualTextureFeedbackReadback`) and given to the provider
before its update. A `ResidencyGovernor` with a GPU budget (the HUD's slider) puts the provider under pressure. The HUD shows
the residency (slots, bytes, uploads, evictions, page-table copies and bytes written, mip bias, a plot of resident tiles), the
feedback (entries, distinct tiles, hits and misses, the run's hit rate, the finest level wanted, tiles resident within two
updates of their first request, a plot of tiles missing), views (texture; the level each pixel reads; where it falls back) and
the controls (feedback on or off, the budget). `--script`: READY (its tail in every page-table copy), the head's levels and
tiles, the overview settled at a coarse finest level, a low flight streaming tiles in, a hover settled at level 0, a budget a
third of what is resident (the mip bias goes up, tiles are evicted, the pool holds less), the budget lifted (the bias back to
0, every tile wanted resident again), no tile failed, no frame overflowed the feedback buffer (13 checks). CTest
`VirtualTextureExample.Device{0,1}` (`--script --validation --texture-size 4096`); launch configurations "gfx: Virtual texture
example" (Debug, validation) and "(Release, no debugger)" with the task "gfx: Build Release (virtual texture example)". The
CMake of the examples compiles each program's own shaders with the asset library's include directories
(`GFX_ASSETS_SHADER_INCLUDE_DIRECTORIES`, `GFX_ASSETS_SHADER_DEPENDENCIES`) and passes each program's CTest arguments.

Measured: 4096² BC1 cooked in 2.2 s in Debug (1365 tiles, 6.6 MiB of tile data, at most 16.7 MiB of rows held); 8192² in
3.3 s in Release (5461 tiles, 20.0 MiB, at most 33.7 MiB of rows held); READY 11–41 ms after the first frame; the scripted run
on each GPU with the validation layers: 540 frames, 0 validation messages.

Deviations and findings:
1. **The graphics sink's wait for this frame's copies — fixed**: `GraphicsGpuSink::uploads_wait()` names the timeline value
   the sink last saw completed: right for the manager's assets (published only once their copies completed), wrong for the
   page-table copies a `VirtualTextureProvider` or `GeometryPageProvider` writes in its update() and the same frame's shaders
   read (the frame could read a copy while the transfer queue writes it; AM6.3's and AM7.3's GPU tests waited the same way and
   passed by timing). New **`GraphicsGpuSink::submissions_wait(stages)`**: the value of the sink's last submission, done or not.
   The providers' documentation and their GPU tests now name it; test
   `AssetGraphicsTest.CopiesJustSubmittedAreReadThroughTheSubmissionsWait` (both GPUs, transfer and graphics queues: a copy
   read at once through the wait, every byte, six rounds).
2. **Cooked straight from the procedural source**, not through the cooker and a sidecar: a source image of 8192² texels would
   be a 256 MiB file the cooker reads whole; the example's own `TiledImageSource` is what the cooker's tiled path takes
   (`virtual_texture` sidecars are AM6.1's and the cooker's tests'). The content's stamp names the size and encoding.
3. **Frame rates not measured**: the workstation was locked (LogonUI.exe); the scripted runs pass at any rate.

### AM9.3 as built (2026-12-07): the virtual-geometry example

**`gfx_virtual_geometry_example`** (`examples/assets/virtual_geometry/`): a field of 9 × 9 instances 14 m apart, rocks and
knots in turn, each scaled, turned and shaded at random, drawn from virtualized geometry chosen on the GPU each frame. On its
first run (or another `--detail`) it makes two meshes — a rock (a sphere displaced by noise: 1 046 528 triangles at the
default detail 9) and a knot (a bumpy tube along a torus knot: 524 288 triangles) —, cooks each with `cook_geometry()` and
writes the heads (compressed) and page data (stored as they are) into `geometry.gfxpack`; `--detail 4..9` sets the meshes'
rings (triangles × 4 a step). The AssetManager loads the heads; once both are READY a `GeometryPageProvider` (slots as large as
the largest decoded page, 2048 of them, 32 loads a frame on the manager's jobs) takes both geometries. Each frame a compute
traversal (`shaders/traversal.comp` over `gfx/assets/geometry.glsl`, the CPU's decisions operation for operation) runs in
passes over lists in a scratch buffer, the passes over lists dispatched indirectly: START puts each request's (instance, mesh)
root node in a list; NODES walks a level of the hierarchies from the camera brought into each instance's coordinates, keeps
the children with something to draw and inside the frustum (the node's sphere placed in the world, tested against the view's six planes); GROUPS reports each
wanted page once a frame as feedback (a mark word per page-table word) and appends the clusters drawn — from resident pages
only, a missing page's group drawn from its coarser version — counting their triangles per level; ARGUMENTS writes one
indirect draw (an instance per cluster, three vertices per triangle of the largest cluster: the vertex shader pulls positions
and normals from the pool, extra corners collapse). The feedback is read back two frames later
(`VirtualTextureFeedbackReadback::geometry_entries()`) and given to the provider before its update; the frame waits for the
sink's submissions (`GraphicsGpuSink::submissions_wait()`, AM9.2) before reading the page table. Pixel error 1.5 by default
(`--pixel-error`). The HUD shows the meshes, the pack, the time to READY, the clusters and triangles drawn against the
field's, nodes and groups visited, triangles per level (a histogram, finest first) and over time, the residency (slots, bytes,
uploads, evictions, failures, reads, waiting pages, the level-of-detail bias), the feedback (pages wanted, resident, missing),
views (shaded; clusters, levels or pages colored), the pixel error, frustum culling, freezing the level of detail and culling
(to look at a cut from elsewhere), and a GPU budget through a `ResidencyGovernor`. `--script`: READY (root pages in every
copy), the field from afar (pages settled, triangles drawn a small share of the field's, most from coarser levels), close to
the middle rock (pages settled, a mean level more than one finer than from afar), a budget half of what is resident (the bias
goes up, pages are evicted, the pool holds less, the cut's mean level coarser), the budget lifted (the bias back to 0, every
page wanted resident again), no page failed (12 checks). CTest `VirtualGeometryExample.Device{0,1}` (`--script --validation
--detail 6`); launch configurations "gfx: Virtual geometry example" (Debug, validation) and "(Release, no debugger)" with the
task "gfx: Build Release (virtual geometry example)".

Measured (cooking on the example's job scheduler): detail 9 cooked in 17.0 s in Debug, 3.1 s in Release (rock 17 082
clusters in 14 levels, 331 pages; knot 8 538 clusters in 13 levels, 167 pages; 22.9 MiB); detail 6 in 0.16–0.19 s in Debug
(rock 262 clusters in 8 levels, 6 pages; knot 129 clusters in 7 levels, 4 pages). READY 24–81 ms after the first frame on the
RTX 5060, 139–246 ms on the Intel GPU. From afar at detail 9: 4 328 clusters, 502 974 triangles of the field's 63 879 168
(0.8 %), mean level 6.0; close up mean level 3.7; under the budget 6.0 again with 63 pages evicted (14.2 → 6.3 MiB). The
scripted runs (540 frames, Debug, validation layers) took 4–5 s on the RTX 5060 and 6–9 s on the Intel GPU, 0 validation
messages.

Deviations and findings:
1. **Levels compared by their mean, not by the finest level**: at the default detail the finest clusters of a million-triangle
   rock are far below a pixel three of its scales away, so the close-up cut never reaches level 0 at 1.5 pixels (its mean level
   is 3.7 against 6.0 from afar); the checks compare the triangle-weighted mean level (close up more than one level finer than
   from afar; coarser again under the budget).
2. **The budget check asks for less, not for the budget**: the pinned root pages and the heads of a small field (detail 6:
   0.77 MiB held under a budget of 0.63 MiB, the bias at its maximum of 4) can hold more than half of what was resident; the
   check is that pages were evicted and the pool holds less than before the budget.
3. **One indirect draw of vertex-pulled clusters, not mesh shaders**: the Intel GPU has no mesh shaders (AM6.3's finding);
   each cluster is an instance of three vertices per triangle of the largest cluster, the corners past a cluster's own
   triangles collapsed to a point.

### AM9.4 as built (2026-12-07): the world-streaming example

**`gfx_world_streaming_example`** (`examples/assets/world_streaming/`): a city of `--cells` × `--cells` cells of 64 m (24 by
default, 4 to 64) streamed around a camera flying a loop over it. On its first run (or another size) it writes a glTF city —
per cell a ground tile (one mesh shared by every cell) and either four buildings, each a box mesh of its own, taller toward the
middle, plus two bushes (one sphere mesh shared by every cell), or, in a park, seven bushes; a facade texture per district of
4 × 4 cells — with a sidecar asking for a world (`"scene": {"world": {"cell_size": 64}}`, textures BC7 FAST), and cooks it
through the cooker and a derived-data cache into `city.gfxpack`: a WorldAsset, a manifest per cell, each cell's own assets in
one run of the pack; `inspect_world_pack()` reports the layout (entries and KiB per cell, cells reading their own entries in one
run, seeks). The content helpers gained `GeneratedNode` (a mesh placed: translation, rotation, uniform scale) and a
`gltf_text(meshes, materials, nodes)` overload (the two-argument form places each mesh once at the origin). The AssetManager
loads the world; a `WorldStreamer` (load radius 176 m, unload radius 240 m, fast travel radius one cell, relax after 30 quiet
updates) with one streaming source — the camera's position, velocity and view direction — loads and activates the cells
through the example's `CellActivator`, which turns a cell's instances into draws (`handle_as<MeshAsset>()` on the cell's
references, placed from the cell's corner) a few at a time within the update's activation budget, standing in for a
renderer's work per instance (20 µs by default, a slider), and drops them when the cell is deactivated. Each frame: the
flight, a pump, the streamer's update, a pump, the governor (the streamer and the manager under a GPU budget); the active
cells are culled whole against the frustum by their bounds, their instances drawn by the MeshRenderer. The HUD maps the cells
by state around the camera (the load and unload radii as circles, scaled by the memory guard), plots the active cells, shows
the streamer's transitions, cancellations, reversals, prefetches, entries before ACTIVE, request-to-ACTIVE latencies,
activation time and slices, the radii, what was drawn and culled, the manager's memory, and the controls (fly the loop, its
speed, the work per instance, a fast travel elsewhere, a GPU budget). `--script` (frames of 1/60 s: the flight and the phases'
limits count frames, so a window presented slowly gets as many): a fast travel to the loop's start (its cells ACTIVE), one lap
at `--speed` (no cell entered before it was ACTIVE, cells behind released, the active cells bounded by the unload radius'
area, latencies), a fast travel to the far corner, a GPU budget half of what the manager holds (the radii shrink, fewer cells
ACTIVE, the memory comes down), the budget lifted (the radii whole, as many cells ACTIVE as before), nothing failed, and
activations sliced (15 checks). CTest `WorldStreamingExample.Device{0,1}` (`--script --validation --cells 12 --speed 120`);
launch configurations "gfx: World streaming example" (Debug, validation) and "(Release, no debugger)" with the task "gfx:
Build Release (world streaming example)".

Measured (Debug, Intel UHD unless noted, 12 × 12 cells): the city cooked into 677 assets, 2.96 MB, in 2.6 s; `inspect_world_pack()`: every one of the 144 cells reads its own entries in one run, 372 seeks in all. The world READY 117 ms after start; one lap at 120 m/s took 984 frames, 173 cells activated and 135 deactivated, at most 58 ACTIVE at once (the unload radius' area bounds it to 86), no cell entered before it was ACTIVE; request-to-ACTIVE latency p50 60 ms, p99 394 ms; a fast travel's cells ACTIVE in 50–92 ms; under the half budget the manager's memory 0.53 → 0.29 MiB with the radii at their floor (factor 0.5); 182 activations sliced. A scripted run takes 18–19 s on either GPU, with no validation message. The cells' buildings are plain meshes, drawn whole at any distance, and the far edge of the load radius pops: the examples that follow replace the meshes by virtualized geometry (AM9.5).

Deviations and findings:
1. **The budget check asks for less, not for the budget**: the shared assets (the ground and bush meshes, the facade textures
   of the districts in reach) and the cells within half the radii — the memory guard's floor, `WORLD_MINIMUM_RADIUS_FACTOR` —
   can hold more than half of what the manager held (0.29 MiB under a budget of 0.27 MiB at 12 × 12 cells); the check is that
   the memory came down, to the budget or as far as the radii at their floor allow, once no cell is requested, loading or
   deactivating.
2. **Slicing forced under the script**: at 20 µs an instance a cell's activation (seven or eight instances) fits the update's
   activation budget of 1 ms many times over, so whether an activation was sliced depended on how many cells became LOADED in
   one update; under `--script` the work per instance is 200 µs (a cell takes longer than the budget), so every activation
   outside a fast travel is sliced.
3. **The script's limits count frames**: with the workstation locked the window was presented at about three frames a second
   and the lap's 300-second limit (real time) ran out before the lap ended; the phases' limits now count the script's frames.

### Fix after AM9.4: racy file stamps (2026-12-13)

Found by the full Debug run of AM9.3 and AM9.4: `FileWatcherTest.QuickEditsOfTheSameSizeAreEachReported/SCANS` reported
nothing for the first edit within its 10 s. The test writes `settings.json`, starts a watcher (whose first scan records the
file's stamp) and rewrites the file at once with as many bytes: both writes fell in one tick of the file system's clock, so the
edit kept the whole stamp — time and size — and looked unchanged. File systems take write times from a coarse clock (15.6 ms
on Windows unless a process raised the timer's resolution — which made the test pass most of the time —, a jiffy on Linux, 2 s
on FAT): Git calls such files "racily clean". Native notifications had the same hole (a notification whose stamp equals the
known one was taken for a change already seen).

- `gfx.core.file_stamp`: `file_stamp_now()` (the platform's clock in the stamps' unit: GetSystemTimePreciseAsFileTime,
  clock_gettime(CLOCK_REALTIME)) and `is_racy(stamp, now)` — written within `FILE_STAMP_RACY_WINDOW` (2 s, core enums) of now,
  or in its future.
- `FileWatcher`: what it knows of a file is its stamp and, while that stamp is racy, the XXH3 of its contents; a scan or a
  notification hashes a file whose stamp is racy now or was racy when last seen (a write after that look may have kept the
  stamp), and a change is a moved stamp or two hashes that differ. The hash is dropped once the stamp is not racy (any later
  write moves it). `FileWatcherStatistics::hashed`.
- Tests: `FileStampTest.StampsAreRacyForAWhileAfterTheirWrite`; `FileWatcherTest/{NATIVE,SCANS}.EditsThatKeepTheStampAreReportedWhileItIsRacy`
  (both writes given one time with `last_write_time()`, so the edit keeps the stamp deterministically; fails in both modes
  without the hashing — checked).
- Not changed: the animation library's and the Vulkan backend's shader hot reloads compare stamps alone (an edit within the tick
  of the poll that saw the previous one can still be missed there).

### AM9 plan revised (2026-12-13): seven sub-steps

The user, after AM9.4: the world-streaming example "should use the virtualized geometry to completely remove the LOD system,
as is done in the most modern, production ready engines" — a world streamed on virtualized geometry and virtual texturing —, and
a final example combining world streaming, virtual geometry, virtual texturing, physics on the GPU (GPU XPBD) and animation (IK,
active ragdolls), with Debug and Release launch configurations. AM9.5 is now that virtualized world, AM9.6 the final example,
and the loaders' migration moves to AM9.7:

5. **AM9.5 `gfx_virtual_world_example`**: cells streamed by a `WorldStreamer` whose every mesh — each cell's terrain patch
   included — is virtualized geometry drawn from the clusters a GPU traversal chooses, the ground colored by a virtual texture;
   no level-of-detail system of its own.
6. **AM9.6 `gfx_open_world_example`**: AM9.5's world with GPU XPBD physics colliding with the cells as they stream
   (`PhysicsCellActivator` on a second streamer), and animated characters in its village: feet on the ground by the adaptive
   layers' IK, hands on the walls, balls knocking them into passive or active ragdolls.
7. **AM9.7 Migration**: §10's loaders moved to the asset manager, the lint, `docs/asset-migration.md`.

### AM9.5 as built (2026-12-13): the virtualized world

**`gfx_virtual_world_example`** (`examples/assets/virtual_world/`): a world of `--cells` × `--cells` cells of 64 m (16 by
default, 4 to 32) whose every piece of geometry is virtualized geometry and whose ground is colored by a virtual texture. There
is no level-of-detail system: each cell's terrain is a patch of a meter's grid (65 × 65 vertices, 8 192 triangles), each rock,
trunk, crown and wall the full-detail mesh it was modeled as (`--detail` 5–9: the rocks from 8 k to 1 M triangles); the clusters
the GPU traversal chooses each frame — under 1.5 pixels of error, from the pages resident — are the level of detail, and the
pages streamed are what that cut needs. A far cell costs a few clusters and its root pages; a near one the detail the screen
shows.

The pieces shared with the other examples moved into `examples/assets/common/` (each program still compiles the modules it
uses):
- **`asset_examples.terrain`** (`common/terrain.cppm/.cpp`): the procedural terrain — its height function, the colors by
  height, slope and paths — as a `TiledImageSource` cooked into a virtual texture, and the terrain pass of the virtual-texture
  example (its shaders `common/shaders/terrain.*`).
- **`asset_examples.clusters`** (`common/clusters.cppm/.cpp`): the virtual-geometry example's traversal and cluster drawing as
  a `ClusterRenderer` over many instances (an instance = a geometry index, a transform, a material word: bits 0–7 the material
  — 1 the terrain's virtual texture —, the rest a seed), its four lists, indirect arguments, feedback through
  `VirtualTextureFeedbackReadback::geometry_entries()` and the per-level counts; `cluster.frag` samples the virtual texture
  through `gfx/assets/virtual_texture.glsl`, writes its feedback (one pixel in 8 a frame, in turn), shades, fogs (squared
  exponential of the horizontal distance: clear nearby, thick at the streaming edge) and shows the views (clusters, levels,
  pages). The push constants (80 bytes) are declared once in `cluster_push.glsl`.
- **`asset_examples.virtual_world`** (`common/virtual_world.cppm/.cpp`): the world. On a first run (or when its settings
  change: `content_version.txt`) it writes one glTF scene — a terrain patch per cell, three rocks, a tree (trunk and crown),
  a stone wall, each mesh shared by its instances; a village on the flattest place between the water and the snow near the
  middle (a plateau, an alley between two rows of five walls, a plaza with three ruined walls) — with a sidecar asking for a
  world of 64 m cells (`"scene": {"world": ...}`) and every mesh as virtualized geometry in pages of 16 KiB
  (`"geometry": {"minimum_triangles": 1}`), and cooks it into `world.gfxpack`; the terrain's virtual texture
  (`--texture-size`, BC1) into `terrain.gfxpack`. The patches share their border vertices exactly with their neighbors', and
  the cooker locks open borders (AM7.1), so neighboring patches meet without cracks at every level. At run time
  `VirtualWorld` owns the AssetManager over both packs, a GraphicsGpuSink, the VirtualTextureProvider, the
  GeometryPageProvider (8 192 slots of 16 KiB), the ClusterRenderer, a WorldStreamer (load 320 m, unload 400 m) with the
  camera as its source, and a cell activator that adds each geometry to the provider when a cell first uses it and removes it
  with the last cell using it (refcounted by GUID), the cell ACTIVE once its geometries are drawable (READY, or ROOT_FAILED —
  counted); a ResidencyGovernor holds the geometry provider, the texture provider, the streamer and the manager, in that
  order, under one GPU budget.
- The virtual-texture and virtual-geometry examples now use these modules (each about 400 lines shorter); their behavior and
  scripts are unchanged.

Each frame: pump, the streamer's update, pump, the governor, the providers' updates with last frames' feedback; the
traversal and the clusters drawn; the HUD maps the cells by state (load and unload radii), the instances and triangles drawn
against the instances' full detail, the mean level, a plot of the triangles, the providers' residency, misses and biases,
the controls (views, pixel error, freezing the cut, a GPU budget). `--script` (frames of 1/60 s): loads around the village
(the cells ACTIVE, the geometries streamed), looks at the alley's walls from close up (level-0 clusters drawn) and at the
valley from high above (a coarser mean level; far fewer triangles drawn than the instances hold), flies a lap (no cell
entered before it was ACTIVE; cells and geometries came and went), puts the GPU under half of what is held (the biases rise,
the memory comes down) and lifts the budget (the biases back to 0), and checks that nothing failed to load (11 checks).
CTest `VirtualWorldExample.Device{0,1}` (`--script --validation --cells 8 --detail 5 --texture-size 2048`); launch
configurations "gfx: Virtual world example" (Debug, validation) and "(Release, no debugger)" with the task "gfx: Build Release
(virtual world example)".

Measured (Release, RTX 5060, defaults: 16 × 16 cells, detail 7, an 8192² texture): the terrain texture cooked into 5 461
BC1 tiles (20.0 MiB) in 2.74 s, holding at most 33.7 MiB of rows; the world's 4 894 instances (27.5 million triangles at full
detail) into 787 assets, 37.2 MiB, in 3.96 s. The world ACTIVE around the village in 31 frames (99 cells, 105 geometries); over the
valley 258 442 triangles drawn for the 2 399 instances in view, which hold 14.0 million at full detail (1.8 %); close to the walls
46 789 of 408 665 triangles drawn are level 0 (mean level 2.13; 3.47 from above); one lap activated 302 cells and deactivated 335,
added 303 geometries and removed 337, no cell entered before it was ACTIVE; under a budget of half the 32.0 MiB held, the providers
came down to 13.2 MiB (geometry and texture biases 1), back to bias 0 65 frames after the budget was lifted. The workstation was
locked during that run, which stalls presentation (0.25–1 s at times): the frames' median was 4.3 ms, their 95th percentile not
measurable. Debug with validation, 8 × 8 cells, detail 5: a scripted run takes 46 s on the RTX 5060 and 59 s on the Intel UHD
(cooking included), no validation message. The frame loop of every asset example now prints its frame times at the end (after 60
warm-up frames: mean, median, 95th percentile, slowest; storage reserved before the first frame).

Deviations and findings:
1. **The terrain is virtualized geometry too**, one patch per cell, not a heightfield drawn apart: the cut is the level of
   detail for everything (the plan said "the three combined"; the user asked for no LOD system).
2. **The physics moved to AM9.6** with the animation (the user's final example).
3. **Fog over the horizontal distance**: the cells stream within a radius on the ground, so a camera high above saw the fog
   swallow everything below it; squared exponential so nearby stays clear.
4. **The Release build tasks no longer run build.py** (the user, launching an example: VS Code's terminal found the Microsoft
   Store's `python` alias, exit 9009): `.vscode/tasks.json` builds through the CMake build presets (`cmake --build --preset
   release|profile --target ...`, as "gfx: Build Debug" did), with "gfx: Configure Release" / "gfx: Configure Profile" for a build
   directory that does not exist yet; the "(Release, no debugger)" launch configurations end their terminal's command with
   `; exit $LASTEXITCODE`, so their session ends with the program.
5. **Build trees reset by VS Code** (found the same day): CMake Tools configured build/debug through the debug preset, whose
   `g++` CMake resolves to `…/g++.exe`, while build.py had cached `…/g++.EXE`; CMake compares compilers case included, deleted
   the cache, and its automatic re-run kept none of the other options — the GPU physics backend and the profiler went off, and
   in that configuration the animation example did not compile (`joint_mesh()` unused without GPU animation: now guarded like
   its use). build.py now writes the compilers' extension as CMake does, so build.py and the presets configure the same tree
   in turn without a reset (checked both ways); the whole tree also builds with the GPU backend off.

### AM9.6 as built (2026-12-13): the open world

**`gfx_open_world_example`** (`examples/assets/open_world/`): AM9.5's virtualized world with physics on the GPU and animated
characters — every pillar of the asset manager in one program, with the physics, animation and IK libraries. It is built when
the physics and animation bridges are (`gfx_assets_physics`, `gfx_animation_physics`); with the GPU physics backend built
(`GFX_OPEN_WORLD_GPU_XPBD`) the world is GPU XPBD by default on the example's own device, else Box3D (`--physics
gpu_xpbd|box3d|reference`).

- **Two streamers over one world asset**, as engines separate them: the drawing one (`asset_examples.virtual_world`, load
  320 m, unload 400 m, the camera its source) and a physics one (load 96 m, unload 128 m) with two sources, the camera and the
  village (importance 4: the characters' ground stays whatever the camera does). Its activator is AM8.3's
  `PhysicsCellActivator`: a static body per cell, a triangle-mesh collider per instance, made from the collision shapes the
  cooker derived from the same meshes (`"scene": {"collision": "TRIANGLE_MESH"}` in the world's sidecar; AM5.3), created and
  destroyed between steps, time-sliced like any activation.
- **The world steps on its own thread** (`asynchronous_stepping`): begun at a frame's end, waited for at the next frame's
  start; contact events (a ball's BEGIN on a ragdoll part) are read between.
- **Characters** (`--characters`, 24 by default, 4–96) in the village, on two routes — around the plaza and along the alley
  between the walls: the animation example's humanoid (skeleton, idle and walk clips and a speed-blended locomotion graph made
  in code), updated by the AnimationSystem with the adaptive layers (`ProceduralPosePipeline`: feet placed on the physics ground
  through a `PhysicsGroundProbe`, pelvis and lean), a `RagdollInstance` each (twelve parts, `humanoid_ragdoll_parts()`)
  following the animation as kinematic bodies, `ActiveRagdollController` muscles for staggers, a `RagdollBlendController` back
  to the animation, and the hands on the alley's walls (a ray from each shoulder, `TwoBoneSolver` per arm, `WeightSpring` in and
  out).
- **Balls** (Space, from the camera; at most 32, those beyond the physics streamer's cells removed): a ball's contact with a
  walking character makes it stagger as an active ragdoll (1.6 s, then the animation takes over) or fall as a passive one
  (resting, then getting up); M switches.
- **Drawing**: the world through AM9.5's cluster renderer; the characters' bones, joints and the balls as cooked meshes (a
  cylinder and a sphere in the world's pack) through the examples' `MeshRenderer`, with two new calls: `draw()` with a scale
  per axis, and **`draw_instances()`** — every bone, joint and ball of the frame in two instanced draws (64-byte records in a
  per-frame buffer of `maximum_instances`, read by `mesh.vert` through the bindless table; `begin(gpu_frame, ...)` selects the
  frame's region).
- The HUD: the cells' map (both streamers' radii), drawing and physics statistics (the world's step time, cells with physics,
  colliders created and destroyed, balls), the characters (walking, knocked, getting up; the animation's time), the toggles
  (feet IK, hands on walls, what balls do), and a help line.

`--script` (frames of 1/60 s, a step each): loads around the village until every cell within 40 m of it has its physics; lets
the characters walk (feet: fewer than 1 % of the ankles checked more than 15 cm under the physics ground; hands on the alley's
walls); shoots balls from beside a walking character's chest until four have staggered someone and four knocked someone over; waits for every character to stand
again; travels to the world's corner farthest from the village (the village keeps its physics while the camera's cells come and
go) and back, the characters walking all the while; then checks that every pose stayed finite, the cells' colliders were made
and destroyed without a missing shape, and nothing failed to load (10 checks). CTest `OpenWorldExample.Device{0,1}` (`--script --validation --cells 8 --detail 5
--texture-size 2048 --characters 16`, TIMEOUT 900); launch configurations "gfx: Open world example" (Debug, validation) and
"gfx: Open world example (Release, no debugger)" with the task "gfx: Build Release (open world example)".

Measured (Release, RTX 5060, defaults: 16 × 16 cells, detail 7, an 8192² texture, 24 characters, the workstation locked):
the world's sources (153 rocks, 2 236 trees, 13 walls, the props; 27.5 million triangles at full detail) cooked into 1 055
assets, 53.1 MB, in 5.09 s. The script: the village and its physics loaded in 31 frames (15 cells with physics, 356 colliders);
0 of 12 624 ankles checked more than 15 cm under the physics ground (the deepest 0.0 cm); 1 276 character steps with a hand on a
wall; four staggers and four or five knock-overs in 9 shots (one stagger shot each run arrives too slow to knock anyone); every
character up again within 276–338 frames; 793 m away the village kept its 15 cells with physics while the camera's came and went
(25 cells with physics there, 714 colliders created and 225 destroyed over the run); 0 of 10 checks failed in 3 runs. A world step
on the GPU 0.80 ms (its own thread), the animation 0.41 ms a step; 2 113 instances in view drawn as 0.37 of their 12.4 million
triangles. Frames at the display's pace: median 4.17–4.20 ms (240 Hz); their means are not meaningful here (presentation stalls
of 1–3 s while the workstation is locked). Debug with validation (the CTest world: 8 × 8 cells, detail 5, 16 characters): 146 s
on the Intel UHD, 156 s on the RTX 5060 (frames' median 70–75 ms), no validation message.

Deviations and findings:
1. **Characters drawn as bones** (a cylinder per bone, a sphere per joint), not skinned meshes: the world's pack has no
   character asset, and the GPU skinning path (A4) is the animation example's; the example is about the streaming, the
   physics and the animation working together.
2. **Ground probes answered by the abstraction** on GPU XPBD (`QueryEngine::ABSTRACTION`): the GPU backend runs each query as a
   submission and a wait (0.14 ms, §PERFORMANCE 6.3), too slow for every foot of every character each step; the batch API of
   AG3 serves GPU-evaluated characters, not the CPU's adaptive layers.
3. **`MeshRenderer::draw_instances()`** was added for this example: a draw per bone made a validated Debug frame 300 ms (see
   PERFORMANCE.md §11, which also explains why the layers cost so much more with the GPU physics: the MinGW build's locks).
4. **A ball knocks a character over only at 4 m/s or more** (`KNOCK_SPEED`, its speed at the start of the step that
   touched): a ball left rolling in the village after the shots knocked a walker over during the trip away (23 of 24 walking:
   the first Release run failed that check).
5. The script's far point is the world's corner farthest from the village, 40 m inside (a fixed distance landed within the
   physics streamer's radius of the village on small worlds); its shots start beside the target's chest (shots from the camera
   missed walkers behind others), and it shoots until four balls of each kind have landed (16 shots at most), not eight
   exactly.

### AM9.7 as built (2026-12-13): the loaders' migration

§10's two run-time loaders now go through the asset manager, a CTest keeps any other from appearing, and
[asset-migration.md](asset-migration.md) gives the before and after of each.

- **Animation**: `load_asset_file()`, `AnimationLibrary::add_asset_file()`, `poll_changes()`, `watched_contents()` and
  `AssetReload::path` are gone; **`AnimationLibrary::reload_asset(AssetContents&, std::span<const std::byte>) -> AssetReload`**
  keeps the A11 rules (validated in an aligned copy; skeletons compared by hash — a change is REFUSED; clips matched by name
  and skeleton replaced behind their handles, new clips added to the caller's contents; skins and meshes reported as not
  reloaded; the old blob kept so views stay valid; `generation()` moved; logged) without reading files or comparing stamps.
  `gfx.animation.system` no longer imports `gfx.core.file_stamp`.
- **Bridge** `gfx::assets_animation`: **`AnimationLibraryAssets`** (manager + library): `add(reference)` (READY in this manager,
  else `AssetManagerError`; once per asset; holds the reference; contents kept in a deque so the returned reference stays
  valid), `contents(handle)`, `update()` after each pump → for each `AssetManager::reloads()` event of an added asset,
  `reload_asset(contents, the new blob)`, or UNREADABLE with the manager's error when the new version failed to load (the
  manager keeps the old one).
- **UI**: `FontAtlas::load_file()` is gone (`load(span)` and `load(vector&&)` stay); the context's missing-atlas message and
  `gfx.assets.ui`'s documentation name `UiAtlasAsset` instead.
- **Check**: `cmake/scripts/GfxCheckFileReads.cmake` (`-DDIRECTORY`, `-DALLOWED` = files or `directory/`), CTests
  **`AssetMigration.SourcesOpenFilesOnlyThroughTheAssetManager`** over `source/` with the allow-list in
  `tests/assets/CMakeLists.txt` (asset storage, asset import and tools, the animation importer, the atlas builder and its font
  sources, Debug GLSL compilation and shader reload, the Vulkan fault report, the GPU physics pipeline cache, profiler traces —
  each with its reason), `AssetMigration.FileReadsOutsideTheAllowListAreFound` (fixture `tests/assets/file_read_fixture/`) and
  `AssetMigration.StaleAllowListEntriesAreFound`. Run over the previous commit's `system.cpp` and `font_atlas.cpp`, it names both
  loaders.
- **Tests**: `HotReloadTest.ChangedClipsReplaceTheOldOnesBehindTheirHandlesAndCharactersRebind` reloads from bytes (and a version
  with a second clip, added to the contents); `GpuEvaluationTest.ClipsReloadedFromDiskAreEvaluatedFromTheirNewData` is now
  `ReloadedClipsAreEvaluatedFromTheirNewData` (from bytes, and no longer skipped in Release); new
  `AnimationBridgeTest.ReloadsReachTheLibraryBehindTheSameHandles` (version 1 cooked into a pack and added; version 2 cooked
  into a patch pack mounted above it, `AssetManager::reload()`, `update()` after the pumps → RELOADED, the same clip handle
  sampling the new keys); `FontAtlasTest.OwnedAndFileAtlasesLoad` reads the atlas file itself, and an empty blob is its
  `InvalidUsageError` case.

Deviations from the plan, for validation:

1. **Animation hot reload is no longer Debug-only.** `poll_changes()` returned nothing in Release builds; `reload_asset()` does
   what it is asked in any build, as the asset manager's `reload()` does. Whether sources are watched is the application's
   choice (the `AssetHotReloader` is a tool of `gfx::asset_import`).
2. **`AnimationLibraryAssets` is new.** §10 said only that the polling hot reload "moves to the `.gfxanim` asset type"; an asset
   type cannot replace clips in a library it does not know, so the bridge has an object holding both.
3. **The check covers more than §10 listed** (`std::fstream`, `fread`, `freopen`, `_wopen`, besides `ifstream`, `ofstream`,
   `fopen`, `stbi_load`, `CreateFile`, `ReadFile`), allows build-time tools by directory, and fails on allow-list entries that no
   longer exist; `source/assets/storage/` is an allow-list entry, not a special case. Comment lines are skipped.
4. Nothing else in `source/` read content: the other file users are the kept rows of §10's table (now the allow-list).

Test runs: with these fixes 2126 tests, Debug 2126/2126 (1093 s), Release 2126/2126 (961 s). Before them (2125 tests): Release
2125/2125 (1233 s), Debug 2123/2125 (1202 s), two failures under the full parallel load that
did not come back:

- `AssetReloadTest.ReadersOnOtherThreadsSeeOneVersionOrAnother` counted 19 985 reads of a value that was neither version
  (it failed once before, in AM7.1). 480 runs beside eight loaded test processes did not reproduce it, and reading the
  manager's paths (resolve/get, `finish_reload()`, retire, reclaim, publish, the decode path) found no window. They found a
  second way to fail instead: the reloads could all finish before a reader had read once (no wrong value, no version seen).
  The test now starts the reloads only once every reader has read, stops its readers on every early return, and its failure
  message names the first wrong value, the state it was read in and the reader's count, so a recurrence says what it saw.
- `AssetBasicsExample.Device1`: the second phase (crate.png repainted) cooked the source again but found no asset changed
  ("1 sources cooked, 0 assets changed") and timed out. It passes alone and in three runs beside ten loaded test processes.
  The cache keys hash what was read, so the cook was handed the first version's output. Two ways to get there were found and
  are fixed:
  - **The cooker hashed a source's dependencies by reading the files again after the import** (`cooker.cpp`), so a file
    saved during a cook was stored with its new hash next to output cooked from its old bytes, and every later cook
    returned that stale output until the file changed again. Now `FileSource::reads()` keeps the XXH3-128 of the bytes each
    file's first read returned (`FileRead {path, hash, changed}`) and the cooker stores those; a file whose reads during one
    import disagree (`changed`) leaves nothing in the cache. Test `AssetCookerTest.FilesWrittenDuringACookAreCookedAgainNextTime`
    (an importer that lets a save in between its reads; both mutations — hashing again after the import, caching despite
    `changed` — fail it).
  - **The example's script assumed the first versions of its sources**: a run stopped between the repaint and its restore
    left crate.png repainted, and the next run's repaint changed nothing. A scripted run now writes back the first versions
    of crate.png and settings.json when they differ (checked: crate.png left as another image → put back, 0 of 15 failed).

### AM10 plan

AM10 (profiling, optimization, gates, documentation) is four committed steps:

| Step | Content |
|---|---|
| **AM10.1** | Metadata per asset within the prompt's 128 bytes (§12's last row): what only a load needs moves out of the slot. |
| **AM10.2** | Every §12 target measured, the bottlenecks found fixed with before/after numbers: zstd decompression scaling to 6 workers; VT tile and geometry page latency in frames on both GPUs; cell request → LOADED p99 with real IO; activation cost per frame; frames stalled above 1 ms; heap allocations per steady-state frame of the world simulation (an allocation hook); the pump at 100k live assets and 1 000 completions a second; profiler traces of the macro runs. |
| **AM10.3** | Gates: per-machine baselines with the project's 5 % median gate and confirmations for `gfx_asset_benchmark` and `gfx_world_simulation`; a simulated soak (one simulated hour over the synthetic world: no memory growth, no hitch, stable latencies). |
| **AM10.4** | Documentation: `PERFORMANCE.md` section, README "Asset manager" section with a compiled snippet, `architecture.md` section with diagrams (Mermaid 10.9.1 + 11.4.1), formats checked complete, the prompt's acceptance list checked item by item. |

### AM10.1 as built

**Metadata per asset: 253.5 → 119.1 bytes** (65 536 assets loaded on four threads; 118.8 while they are only requested),
within the prompt's 128. What only a load needs left the slot:

- **Load records** (`LoadRecord`, chunks of 256 allocated as loads need them, kept on a free list): the source location, the
  job ticket, the fetch token, the upload fence, the dispatch/fetch/decode times, the IO-queue and completion link, the
  two-arrival handoff. A slot takes one when its load starts (`take_record()`) and gives it back when it is published or
  retired, so the records are as many as the loads at once (`jobs_in_flight + fetches_in_flight` plus the uploads waiting),
  not as many as the assets. A slot names its record by a 32-bit index (`NO_ASSET_INDEX`: none).
- **Frames and deadlines in 32 bits**, compared in serial order (`frame_word()`, `frame_before()`; `frame_of()` widens a word
  back to the last frame with those bits, for `information()`): the requested frame, the frame published or retired, the
  deadline filed and the one asked for. A request without a deadline is due `NO_DEADLINE_FRAMES` (2^31 − 1) frames after it
  was made — after every real deadline, which is clamped to `MAXIMUM_DEADLINE_FRAMES` (2^30) — so requests without one still
  go in request order after those with one.
- **Words shared by fields never live together**: the deadline filed (while queued) with the version (from the load's start);
  the request time (until published) with the frame published or retired.
- **The free list of slots is intrusive**: a FIFO through each slot's pending link under a short spin lock (FIFO keeps the
  8-bit generations of a reused slot from wrapping quickly); fresh slots take no lock.
- **Error messages interned** into a table of `ERROR_MESSAGES` (1024) static strings: a slot keeps a 16-bit index.
- **CPU and GPU bytes** moved from the slot's owner-only record to arrays of the chunk; the shadow slot of a reload names its
  asset through a side table (`reload_links`, 64 reserved), the asset keeps a `reloading` bit.
- `SlotOwned` is 36 bytes (bit fields for its flags), a slot of the chunk 114 bytes (static_asserts).

Measured (Release, A/B: the AM9.7 commit and this one built alike in a minimal configuration, run in turn four times, medians):

| Benchmark | AM9.7 | AM10.1 |
|---|---|---|
| metadata per asset | 253.5 B | **119.1 B** |
| resolve, one handle / many handles | 1.67 / 2.74 ns | 1.67 / 2.74 ns |
| request of a READY asset | 59.4 ns | 60.0 ns |
| new request, batched (1 024 a batch), per request | 90.5 ns | 87.2 ns |
| `pump()`, 100 000 live, 17 loads a frame inline | 6.06 µs | 7.04 µs |
| `pump()`, the whole pipeline, 17 loads a frame | 13.2 µs | 14.0 µs |

Deviations from the plan, for validation:

1. **A load locates its asset again when it starts** (`start_load()`): keeping the location the request found cost 40 bytes a
   slot. That costs about 58 ns a load with a 200 000-entry memory source (the pump above: +1 µs for 17 loads, against the
   §12 target of 0.2 ms) and changes one behavior: a load reads the asset where it is when the load starts — a patch pack
   mounted after the request is read; an asset the source no longer holds fails NOT_FOUND, a type changed WRONG_TYPE (before,
   the location of the request's snapshot was read).
2. **`AssetInformation::ready_frame` is 0 outside READY and LOAD_FAILED** (an EVICTING asset reported the frame it was
   retired in), and `version` is 0 while QUEUED (the word holds the deadline then).
3. **Frames are exact within 2^32 frames of the current one** (2.3 years at 60 Hz); deadlines further than 2^30 frames are
   clamped. A test pumps across frame 2^32.
4. **The free list of slots is a spin-locked FIFO**, not the lock-free bounded queue: the queue's storage was 4 bytes a slot.
   Only slots reused after reclamation take the lock (a few instructions held).
5. Fixed while doing it: the table's destructor did not free its chunks of entry words (a leak when a manager ended).

Tests: `AssetManagerTest.MetadataPerAssetIsMeasured` now loads the 65 536 assets on four threads and requires at most 128 bytes
both requested and loaded (it allowed 256); new `AssetManagerTest.FramesPastTwoToThe32KeepTheirOrderDeadlinesAndReclamation`
(order by deadline, a deadline missed across the wrap, the frames `information()` reports, reclamation across 2^32; three
mutations — plain comparisons with the static_assert removed, reclamation by a plain comparison, frames reported as their
words — each fail it).

Test runs (2127 tests): Debug 2127/2127 (953 s); Release 2126/2127 (1012 s): `AssetReloadTest.ReadersOnOtherThreadsSeeOneVersionOrAnother`
failed again, and its AM9.7 diagnostics named the cause: **the first wrong value was the placeholder (0xDEAD), read by a reader's
first read while the asset was DECODING** — before any reload. The test waited for the first load with `pump_until()`, which
stops after 1 000 pumps without saying so; under the full suite the scheduler's two threads had not finished the decoding job by
then, and the readers started on an asset still loading. The manager was not at fault (the failures in AM7.1 and AM9.7 were the
same: "a value neither version"). The test now waits by time (`pump_until_time()`) and asserts READY; with the wait cut back to
one pump it fails the same way five times in five (placeholder, DECODING or READING, first read), and as fixed it passed 480 runs
in 12 parallel processes. The asset tests (114) pass in both builds after the fix.

### AM10.2 as built

**Every §12 target measured** (Release, i9-14900HX, Micron NVMe, RTX 5060 Laptop and Intel UHD; medians of repeated runs; the
commands are in `PERFORMANCE.md` §12):

| Metric | Target | Measured |
|---|---|---|
| resolve, uncontended / 16 threads p99 | ≤ 5 ns / ≤ 15 ns | 1.73 ns (2.83 over 100k random handles) / 6.6 ns (p99.9 12.1) |
| submit cached or deduplicated / new batched | ≤ 200 ns / ≤ 1 µs | 62 ns / 95 ns a request |
| heap allocations per steady-state frame | 0 | **0** on the frame's thread in every world-simulation scenario (780 counted frames each); other threads: one per cell loaded (below) |
| `pump()` at 100k live assets, ~1 000 completions/s | ≤ 0.2 ms | 7.3 µs inline / 12.9 µs with the whole pipeline (17 loads a frame); world simulation: pumps of a frame p99 ≤ 0.18 ms, worst 0.26 ms |
| IO throughput (128 KiB, QD ≥ 8) | ≥ 90 % | 99–100 % at 16 and 32 in flight (both backends; the manager keeps 32 or more), 65–69 % at 8; 91 % random at 32 (a quiet drive) |
| zstd decompression scaling to 6 workers | ≥ 80 % | **84–86 %** (the processor alone, a register-only loop: 92 %) |
| VT tile / geometry page latency at 60 Hz | p50 ≤ 3, p99 ≤ 8 frames | tiles p50 1–3, p99 3–6; pages p50 1–4, p99 4–7 (simulated GPU, RTX 5060, Intel UHD) |
| cell request → LOADED | p99 ≤ 250 ms | p99 33–82 ms (p50 33–49) |
| activation main-thread cost | ≤ 1.0 ms a frame | at most 1.00 ms (the budget; 0.99–1.00 at 120 m/s and in fast travels) |
| frames stalled > 1 ms by the manager | 0 | 0 in every scenario |
| metadata per asset | ≤ 128 B | 119.1 B (AM10.1) |

**Bottlenecks found and fixed** (before → after, same runs):

1. **The frame's thread allocated for every cell it requested.** The streamer built a `std::vector<Bundle>` per request and
   `request_bundle()` a vector of references per bundle: gdb counted 150 such allocations in one world-simulation run (75 of
   each), plus their releases. Now `AssetManager::request_bundle(guids, Bundle&, …)` fills a bundle in place — the new members
   taken before the old ones are released, so an asset in both stays referenced — and `Bundle::reserve()` sizes it; the
   streamer's cell records keep their bundles (cleared, never freed), made with room for the world's largest manifest (twice:
   a bundle asked again at a more urgent priority holds the old and the new members a moment). The world simulation's hook
   (`--check-allocations`) now counts **0** allocations on the frame's thread in every scenario. What other threads allocate —
   3 to 250 a scenario, about one per cell loaded — is each manifest's decoded copy (`WorldCellAsset::decode`), the asset's own
   storage, not work a frame repeats.
2. **A pump could run other assets' decoding.** A decoding job pushes its completion just before it returns; the pump finished
   its ticket with `JobScheduler::finish()`, which, when the job had not returned yet, runs queued jobs on the calling thread
   while it waits — the pump then decoded other assets. New `JobScheduler::try_finish(ticket)` (core; `ThreadJobScheduler`:
   true when the work is done, false at once otherwise, nothing run; default: finish(), true): the pump keeps the tickets not
   done (`unfinished_tickets`, reserved) and finishes them at a later pump; the manager reserves twice its loads in flight in the
   scheduler. Pumps of a frame, fast travels: p99 0.220 → 0.030–0.068 ms, worst 0.316 → 0.067–0.261 ms; updates at 120 m/s
   p50 0.074 → 0.013–0.029 ms.
3. **The providers started half their loads.** `update()` processed completed reads, started loads, then uploaded: a read
   waiting for its upload held its load slot through the start, so only the slots freed by the previous update's uploads could
   start (half the loads in flight, frame after frame). Now the reads completed since the last update are uploaded first, then
   loads start, then reads completed meanwhile are uploaded with what the update's budget has left (`upload_used` counts both
   uploads against `upload_bytes_per_frame`). Both providers.
4. **Geometry pages took 9 frames at p99.** A view's first wants are many — fine pages and every parent they depend on — and
   16 loads a frame (32 in flight) let them trickle in: pages p50 5, p99 9 frames at 10 m/s (simulated GPU). The geometry
   provider's defaults are now **64 loads a frame, 64 in flight** (`GeometryPageProviderDescription`; 64 load buffers of a slot
   each): pages p50 1–4, p99 4–7 frames (Intel UHD 5–6), tiles unchanged. 32/32 gave p99 7. The texture provider's 16/32 already met the target (tiles p99 1–3).
5. **The activation budget was crossed by one unit.** `ActivationBudget::expired()` answered whether the deadline had passed,
   so the unit that crossed it ran whole: 1.004 ms at 120 m/s, 1.284 ms during fast travels. It now predicts: expired when now +
   the longest unit seen since the budget began would pass the deadline (the first unit always runs: every kind makes progress
   each update). Fast travels that block (`blocking_fast_travel`) have no budget — their frames are a loading screen's — and no
   longer count in `maximum_activation_time`. Worst update since: at most 1.00 ms in three runs (0.99–1.00 at 120 m/s and in fast travels). The slicing test
   now requires at most 4 units of 200 µs in a 1 ms budget (5 ran before: a mutation without the prediction fails it).
6. **Latencies included the loading screen's.** `WorldStreamer::clear_latencies()` (new) empties the request → LOADED / ACTIVE
   histograms; the world simulation calls it after its loading screen, whose unpaced burst (up to 420 ms when the drive was
   slow) had put p99 at 753 ms for a 6 m/s walk. Request → LOADED is now p99 33–82 ms at every speed.

**Not a bottleneck of the asset manager: the Intel driver's submissions while the workstation is locked.** With the Intel UHD
and the screen locked (LogonUI running), the providers' updates took up to 0.5 s a few times a second: gdb samples put the
thread in `vkQueueSubmit2` → `NtGdiDdDDISubmitCommand` inside the Intel driver (8 of 30 samples), under
`GraphicsGpuSink::submit()`. The RTX 5060 never blocked there in the same state; latencies in frames on the Intel UHD still met
the target (pages p99 5). An application whose GPU driver blocks submissions would submit the sink's copies from its render
thread (follow-up: a sink that submits on its own thread).

**Added for the measurements**: `gfx_streaming_latency` (benchmarks/assets: a virtual texture and a geometry field flown over at
10/30/120 m/s and with cuts, on the simulated sink or a GPU; options `--loads-per-frame`, `--loads-in-flight`, `--device`,
`--speeds`, `--seconds`; CTest `AssetBenchmark.StreamingLatencySmoke`); in `gfx_world_simulation` an allocation hook
(`--check-allocations`, `--warm-up`), the manager's own time a frame and its stalls (`--stall-ms`), and **profiler traces**
(`--trace <dir>`, builds with the profiler); profiler scopes "World: update / policy / cell states / requests / activation" and
counters "World: cells loading / active" in the streamer; `decompress_scaling` and `compute_scaling` (the processor's own) in
`gfx_asset_benchmark`.

**What the traces show** (`--trace`, the profile build, two pumps a frame): on the frame's thread the streamer's update is
0.006–0.048 ms a frame on average, p99 0.02–0.26 ms (1.0 ms in fast travels: its activation, which has the budget), of which
activation is nearly all at speed; policy, cell states and requests stay under 0.03 ms. The manager's pumps are 0.002–0.006 ms
a frame on average and nearly all of a pump is `Assets: dispatch`. Reads (`Assets: fetch`, the IO thread, 0.3–0.4 ms a call
with its waits) and decoding (`Assets: decode`, worker threads, 0.13–0.24 ms a call) stay off the frame's thread. The longest
dispatches (0.15–0.43 ms, a few a scenario) start one load or a few: probes around each step of a load's start measured
locating, records, dependencies and payloads under 1 µs each and the rest in `notify_one()` waking the sleeping IO thread
(9.6 µs at the median, up to 180–216 µs). A test program measured the same wake through `WakeByAddressSingle`: 1.2–1.7 µs on
average with the same rare 50–300 µs outliers as `std::atomic::notify_one` — the operating system's wake-up path, not
libstdc++'s; nothing to replace (the probes were removed).

Deviations from the plan, for validation:

1. **The IO target is met at the manager's queue depth, not at 8.** As in AM1: at 8 reads of 128 KiB in flight the drive is
   not saturated (65–69 %; 1 MiB in flight is less than its bandwidth × latency); at 16 and 32 it is (99–100 %), and the
   manager keeps 32 or more (the pack source's 256 fetches, merged reads). Runs right after one another vary from 47 to 100 %
   at the same depth while the drive does its own work after each 2 GiB write; the numbers above are a quiet run's.
2. **The geometry provider's defaults changed** (16/32 → 64/64): an application that sized its memory by them gets 64 load
   buffers of a slot each (1 MiB with 16 KiB slots).
3. **`maximum_activation_time` leaves blocking fast travels out** (they have no budget).
4. **The Intel submissions while locked are recorded, not worked around** (above).

### AM10.3 as built

**The micro benchmarks' gate.** `gfx_asset_benchmark` has its own `main` (Google Benchmark's display reporter extended to keep
each benchmark's median): `--record-baseline <dir>` and `--check-baseline <dir>` run every benchmark ten times
(`--benchmark_repetitions=10`, aggregates only, each benchmark warmed up for 0.2 s) and write or compare this machine's
baseline, `<dir>/baseline-<FNV-1a 64 of "processor | operating system">.tsv` (the physics benchmark's naming), whose `settings`
line — the build (optimized or not, the profiler compiled in or out), the repetitions, the arguments given to Google Benchmark,
the logical processors used — must match for a comparison. The rules:

- **A regression** is a median more than 5 % above the baseline's (`REGRESSION_TOLERANCE`). It is measured again
  (`--confirmations`, 2) and judged on its best run.
- **The design's targets** (§12) that the micro benchmarks measure fail the run too, in optimized builds: resolve ≤ 5 ns, its p99
  at 16 threads ≤ 15 ns, a deduplicated request ≤ 200 ns, a new batched one ≤ 1 µs, `pump()` ≤ 200 µs (inline and with the whole
  pipeline), metadata ≤ 128 bytes an asset, zstd on six workers ≥ 80 % of six times one. A missed target's benchmarks are
  measured again like a regression's before the miss counts.
- **Recorded baselines are the median of three whole runs** (`RECORDED_RUNS`).
- **While gating, the process keeps to the processor's performance cores at high priority** (`prefer_performance_cores()` in the
  benchmarks' shared environment: the cores of the highest efficiency class, `SetProcessAffinityMask` + `HIGH_PRIORITY_CLASS`;
  16 logical processors of the i9-14900HX's 32).
- **Three benchmarks are judged on their targets only**: the whole pipeline's pump (its time depends on how many loads other
  threads complete between pumps), the 16-thread percentiles and the metadata count (one iteration timing a setup whose result
  is a counter).

`--only-when-asked` exits 77 unless `GFX_RUN_BENCHMARKS=1`: CTest `AssetBenchmark.Gate` (label `benchmark`, run serially). The
baseline of this machine is in `benchmarks/assets/baselines/`, recorded with the release build.

**Why the extra rules** (same binary, measured): unpinned, a single run's medians moved by up to ±10 % from one run to the next —
four benchmarks of 1–100 ns "regressed" 5.7–8.6 % against a baseline made a few minutes before, also after two confirmations
(a thread on an efficiency core runs a nanosecond loop up to 30 % slower, and Windows moves threads between kinds). Pinned to the
performance cores, the same check found every gated benchmark within ±5 % but two (+5.0 and +5.6 %) whose baseline came from a
single run: the median of three runs fixed that. The whole pipeline's pump moved +11 to +24 % with nothing changed.
With the rules as built, a recording and a check of the same binary: every gated benchmark between −9.7 and +3.6 % of the
baseline, zstd on six workers 83.2 % of six times one. Two checks under earlier versions of the rules (the scaling benchmarks'
threads not yet pinned to cores of their own, targets judged before the confirmations): one passed (−7.9 to +4.2 %); the
other failed only on the scaling target, read from the first, unconfirmed medians (77.0 %; 81.3 % after re-measuring) — the
reasons for the last two rules. Six worker threads left to the scheduler sometimes shared cores through hyper-threading on the
performance cores (77–81 % instead of AM10.2's 84–86 %, measured unpinned).

**The world simulation's gate.** `gfx_world_simulation --check-targets` exits 1 when a scenario misses a target of §12 that a
macro run measures (optimized builds): a frame stalled above `--stall-ms` (1 ms) by the manager, an update's activation above its
budget (5 % allowed for the clock's reading), request → LOADED p99 above 250 ms, a hitch (a frame's streaming work above
`--hitch-ms`, fast travels left out); with `--check-allocations` an allocation on the frame's thread after the warm-up fails it
too (as before). CTest `WorldSimulation.Gate` (label `benchmark`, `--pumps 2`). The macro run's metrics are gated by these
thresholds, not by a 5 % baseline (deviation 1). Its run of the default scenarios (walks at 2, 6, 30 and 120 m/s and four fast travels,
15 s each, two pumps a frame): no entry into a cell not ACTIVE, no stall (a frame's pumps p99 at most 0.195 ms, worst 0.389 ms),
no hitch, activation at most 0.998 ms, request → LOADED p99 33–66 ms, no allocation on the frame's thread (780 counted frames
a scenario; 3 to 248 on other threads).

**The soak.** `gfx_world_simulation --soak <minutes>` replaces the scenarios with one simulated flight that long over the
synthetic world (48 × 48 cells of 64 m, 14 112 assets, 348 MB cooked):

- The source follows the loop path at `--soak-speed` (30 m/s) and fast-travels to a random place and back every five simulated
  minutes, standing there ten seconds.
- Each simulated frame (1/60 s) gets `--soak-frame-ms` of real time (1 ms: an hour of frames in about four minutes; reads and
  decoding keep their real speed, so a load spans more frames than at 60 Hz — a harder test of the prediction, not an easier one).
- The manager works under a CPU budget (`--soak-budget-mib`, 64): its cache stays bounded, as an application's would; without a
  budget it would keep every asset met, which is growth by design.

Sampled every simulated minute: the process's private bytes (new `process_memory()` in the benchmarks' shared environment:
`GetProcessMemoryInfo`, or `/proc/self/statm`), the manager's CPU bytes and live assets, the cells held, the worst frame, stalls,
and the minute's request → LOADED / ACTIVE p99 (`clear_latencies()` after each minute). It fails on:

- **memory growth** after the first sixth: the least-squares line's rise over the run above 1 % of the mean (2 MiB at least) for
  private bytes, 2 % (1 MiB at least) for the manager's;
- a hitch or an entry into a cell not ACTIVE;
- a minute whose request → ACTIVE p99 is above twice the minutes' median (50 ms more at least);
- an allocation on the frame's thread after the warm-up, with `--check-allocations`.

CTest `WorldSimulation.Soak` (an hour, label `benchmark`, `--check-targets --check-allocations --pumps 2`) and
`WorldSimulation.SoakSmoke` (two simulated minutes of a small world at 2 ms a frame, label `example`, every run; at 0.5 ms a
frame it entered cells before they were active when the processor was saturated — a parallel CTest run, or 32 busy processes —
because the starved reads and decodes could not keep up with 33 times real time; at 2 ms it passes under the same load —
and under that load a stalled pump's record, kept within the frame's counted work, grew its list: reserved now). The hour (216 000 frames in 226 s of real time): no hitch, no stall, no
entry into a cell not ACTIVE, no allocation on the frame's thread; 16 361 cells activated and 107 273 assets evicted; the
manager's CPU bytes at their 64 MiB budget from minute 5 (+0.001 MiB over the run); the process's private bytes 14.1 MiB in the
first minute, 15.8 MiB from minute 30 to the end (the least-squares line after the first sixth: +0.73 MiB, the heap reaching its
working size, then flat); request → ACTIVE p99 3.1–20.4 ms each minute (median 4.1 ms). A stalled pump is reported with the time
its thread ran (`QueryThreadCycleTime`) — a pump that took far longer than it ran was waiting, on the job scheduler's lock or
for the processor — and judged by the scenarios' gate, not the soak's: one of three runs without a debugger had one pump above 1 ms
in 216 000 frames.

**Found by the soak, fixed**: the frame's thread allocated once a run, now and then — in one run in six of the soak's smoke
test and once in the hour soak (gdb, a breakpoint on counted frame allocations): the streamer's list of cells to activate or
deactivate (`order`) grew the first time more cells were loaded at once than ever before (`activate_and_deactivate` →
`vector::_M_realloc_append`), and a fast travel's minimal set (`minimal`) grew with the number of cells its destination's
radius happened to cover (`fast_travel`). The streamer now reserves its update's scratch lists (`order`, `candidates`,
`variants`, `guids`) with its cell records at construction, `order` again whenever the records grow, and `minimal` for the most
cells of every layer a fast-travel radius can cover: 0 frame allocations in 20 smoke runs and two hour soaks since. The smoke
test now runs with `--check-allocations`.

The benchmarks' machine description (`environment.cpp/.hpp`: processor, operating system, power scheme, now process memory and
`prefer_performance_cores()`) moved from benchmarks/physics to **benchmarks/common**; each benchmark compiles it itself
(`gfx_add_benchmark_environment()`), and its namespace is `gfx::benchmark_environment` (`gfx::benchmark` collided with Google
Benchmark's namespace under `using namespace gfx`).

Deviations from the plan, for validation:

1. **The world simulation has thresholds, not a 5 % baseline.** Its metrics are latencies of real reads, decoding on other
   threads and the IO thread's wake-ups, measured in real time: request → LOADED p99 was 33–82 ms in AM10.2's runs of the same
   binary — a 5 % median gate would fail most runs. The §12 targets are its gate; its report keeps the numbers.
2. **The soak compresses time**: an hour of simulated frames runs in about four minutes of real time. Everything a frame does is
   done each frame; what takes real time (reads, decoding) spans more frames than at 60 Hz. A real-time hour is
   `--soak 60 --soak-frame-ms 16.667`.
3. **Gating pins the process to the performance cores at high priority**, and three benchmarks are judged on their targets only
   (above): the plain 5 % rule on this laptop flagged unchanged code.

### AM10.4 as built

Documentation, and the prompt's acceptance list checked item by item.

- **README**:
  - a section "Asset manager" (a library's own asset type, a pack written, mounted and read on an IO thread, a typed reference
    and a bundle with its progress, what else it does, the measured numbers);
  - rows for the asset libraries in the libraries table and for `GFX_BUILD_ASSETS`, `GFX_BUILD_ASSET_IMPORT`,
    `GFX_BUILD_ASSETS_GRAPHICS` and `GFX_VULKAN_FAST_VALIDATION_LAYER` in the options table.
  - The snippet was compiled with `-Werror` in a temporary `examples/readme_snippet_check` target, run ("after: Welcome to the
    village. (2 of 2 ready)"), and removed.
- **architecture.md** §12 "The asset manager", with five diagrams:
  - targets and modules;
  - a request's states;
  - the threads of a load;
  - virtual textures and virtualized geometry;
  - worlds cooked and streamed;
  - plus a table of what checks it.
  - "Build and tests" is now §13, and §1 lists the asset libraries.
  - All 53 diagrams render in Mermaid 10.9.1 and 11.4.1.
- **asset-formats.md** was checked complete: every cooked format, GPU layout, GLSL include, sidecar and cache entry the
  libraries read or write has its section, and each magic in `enums.cppm` is described.
- **Found while checking**: a head damaged beyond reading could not yet be recovered from its footer copy. The footer was written
  and validated since AM7.1, but no code read it back. Now `recover_geometry_head(pages, size)` returns the head's bytes from the
  page data alone:
  - it reads the trailer, checks the footer's checksum, and checks that the footer parses into a view of the same page data;
  - test `GeometryCookTest.DamagedHeadsAreRecoveredFromTheFooterUnlessItIsDamagedToo`: the head comes back byte for byte;
  - a damaged footer, a damaged trailer, or a wrong size is refused, never answered with a wrong head;
  - the test fails without the checksum test (checked).

**The acceptance list** (prompt §15), item by item:

| Item | State | Where |
|---|---|---|
| Builds clean on GCC 12+, Clang 15+, MSVC 19.35+ with warnings as errors; ASan, UBSan and TSan green | **GCC 16 only, `-Werror`, Debug and Release**: no Clang or MSVC is installed, and MinGW GCC has no sanitizer runtimes. Q4 answer: the substitutes below now, sanitizers with the project's step 6. | §14 Q4 |
| Unit tests: handles (generation wrap, stale detection, concurrent create/destroy), states, deduplication, cancellation, dependency graph, VFS overlay order, pack reader, compression round trip, LRU and eviction order, budgets, placeholders | met | `gfx_assets_tests` (manager, foundation, storage, pipeline, residency, reload) |
| Concurrency: 16+ threads request/get/release, TSan clean, shutdown under load, reclamation safe under ASan | 16-thread stress, shutdown under load, and frame reclamation are tested. TSan and ASan are not available (above). | `AssetConcurrencyTest`, `AssetPipelineTest`, `AssetManagerTest.FramesPastTwoToThe32…` |
| Fuzzing of every cooked-format parser and the pack/VFS readers (geometry: header, graph, chunks, footer) | The own deterministic mutation fuzzer covers packs and paths. Each cooked format has its damage test: blob, shader, KTX2, mesh, material, sound, physics, animation, UI atlas, virtual-texture head and tiles, geometry heads (1000 random mutations), pages, footer and trailer, world and cell. There is no libFuzzer and no corpus checked in. | `gfx_assets_fuzz_tests` and the damage tests |
| Golden: cooker output byte-identical across runs and machines; importer conformance and swap tests; `vt_validate`, `geo_validate` | Byte-identical across runs and thread counts on this one machine. The conformance harness runs for every importer kind. The scene importer has no swap partner (AM5.1 deviation). Both validators exist as functions (`validate_virtual_texture`, `validate_geometry`). | `AssetCookerTest`, import tests, `VirtualTextureTest`, `GeometryCookTest` |
| Integration through the renderer's adapter | gfx is Vulkan: `GraphicsGpuSink` runs on both GPUs with validation, and `NullGpuSink`/`SimulatedGpuSink` everywhere else. | `gfx_assets_graphics_tests`, the GPU tests |
| Chaos: IO errors, corrupted chunks, disk latency, upload stalls, exhausted budgets; previous LOD kept on a failed page that recovers after a retry; corrupted top-level graph recovered from the footer | Faults are injected for IO, chunk checksums, latency, refused staging and budgets. Failed pages are retried and then quarantined, and their dependents are BLOCKED; coarser pages stay drawn. Footer recovery was added now. Graph chunks do not exist (one graph per geometry, AM7.4). | `FaultInjectingIoBackend`, `GeometryProviderTest.DamagedPagesAreRetried…`, `VirtualTextureProviderTest.DamagedTilesAreRetried…`, the recovery test |
| Soak: one simulated hour, no memory growth, no hitch, steady latencies | met | `WorldSimulation.Soak` (AM10.3), PERFORMANCE.md §12.1 |
| No GPU or OS headers in public interfaces; no `std::function`, `shared_ptr`, exceptions or RTTI on hot paths | Native headers sit in plain translation units behind std-free headers, never in a module's purview. The runtime has no `shared_ptr`, `dynamic_cast` or `typeid`. It throws only on misuse (wrong thread, unregistered type, a refused construction); load failures are `AssetError` values. Jobs go through core's `JobScheduler` (`std::function`), whose captures fit its inline storage: 0 allocations a frame. | grep of `source/assets`; allocation tests |
| Every module that loaded data loads through the manager (lint passes); importers implement their interfaces, none hand-parses a format; license audit passes | met | `AssetMigration.*`, `LicenseAudit.*`, AM9.7 |
| §12 targets met or explained | All met. | PERFORMANCE.md §12 |
| Virtual textures never show a missing tile; geometry never a hole or crack, a failed page leaves the previous LOD; cells entered at sprint speed are Active | met | the tail pinned and the ancestor fallback (`VirtualTextureProviderTest`, GPU sampling tests); watertight cuts for random views and residencies and every page-table copy closed (`GeometryCookTest`, `GeometryProviderTest`); 0 early entries at 2–120 m/s (`WorldStreamerTest`, `WorldSimulation.Gate`) |
| Every public API documented; an example with a typed handle load, a bundle with progress, a virtual-texture sample, geometry streaming, world streaming with a metrics HUD | Documented: a scan of the modules' declarations finds none undocumented apart from overrides, using-declarations and forward declarations. Six examples, each with a HUD (§15 AM9). | `examples/assets` |

**Deviations, for validation.**

1. **The acceptance list is not met in full on this machine**:
   - no Clang, MSVC, sanitizers or libFuzzer;
   - no second machine for byte-identical cooks;
   - no scene-importer swap.
   - Each was accepted when §14 was answered (Q3, Q4, Q14, AM5.1) and stays with the project's step 6 (CI).
2. **`recover_geometry_head()` is a function the application calls**: the manager does not reread a head from its page data by
   itself. A head is one pack entry; its page data is another, read by ranges by the provider.

### Follow-up after AM10: the open world's characters ragdoll (2026-12-16)

User: the characters "do not ragdoll, they return to a normal position"; they should be staggered, collapse on the floor, and
not stand up again after a few hits. Found and fixed:

| Cause | Fix |
|---|---|
| Since the ragdolls are placed when made (the fix of 2026-12-15), every joint's frames came from the placed poses with the anchors and axes of the T-pose the ragdoll was built in: the elbows came apart and the controller's guard reset the ragdoll to the animated pose again and again (7–28 resets in a scripted run) | Physics framework: joints' frames from their bodies' poses at their creation (physics-design.md §B "Follow-up after PH8: joints' frames…"); 0 resets |
| Built in the T-pose, the shoulders' cones (1.2 rad of swing) could not reach the idle's hanging arms (1.3 rad): the muscles pushed against them | The ragdolls are built in `ragdoll_build_pose()` (the rest pose with the idle's arms, `IDLE_ARM_ANGLE`) |
| A hit only weakened the muscles; the root assist held every hit character up, whatever the hits | `ActiveRagdollController::set_balance()` (new, gfx::animation_physics): a multiplier in [0, 1] on the root assist's force and torque, kept by `recover()`; the open world sets 0.4^hits |
| The ball met kinematic parts (a wall) and bounced off; the ragdoll got none of its momentum | The hit's momentum handed over at activation: m M / (m + M) times the ball's velocity, each part its mass's share; the ball keeps the rest. Balls of 10 kg (`BALL_DENSITY` 600) |
| No notion of "down for good" | Phases WALKING → STAGGERING (active, the world follows the pelvis) or FALLEN (passive) → back on the route (GETTING_UP) after `ACTIVE_SECONDS` or at rest; the third hit (`HITS_TO_STAY_DOWN`) within a stagger or a fall → DOWN, limp, until revived (R key, panel button "Revive everyone"); a ball counts once per character within half a second |

The script gained TOPPLE (a plaza character shot every 50 frames until its third hit; it must stay down 5 s, its pelvis under
0.5 m) and REVIVE (every character walks again). Test `ActiveRagdollTest.AHitRagdollWithLittleBalanceLeftFalls` (the same chest
hit topples a ragdoll at balance 0.1 within 300 steps; mutation-checked: without the multiplier it stands). Scripted run on the
RTX 5060 (Release, GPU XPBD): 12/12 checks, 0 resets, physics steps median 2.93 ms, p99 5.80, slowest 13.15 (the step that
loads the village); with knocked characters the slowest 9.12 ms (a first version handing the whole momentum to the touched
part tore its joints apart: steps of 1.66 s, nearly all narrow phase).

### Follow-up after AM10: the ragdolls profiled (2026-12-16)

User: "profile and improve the performance of the ragdoll". Measured in PERFORMANCE.md §6.6. Added to the open world: K and
the panel's "Knock everyone over (K)" (every standing character knocked over at once, a push of `KNOCK_PUSH_SPEED` 2.5 m/s
backward, as M says: staggering or falling), `--knock-all <frame>` + `--knock-mode stagger|fall|down` (the same, scripted, to
measure), `--solver S/P/V` (the panel shows the solver). Found and changed:

| Found | Change |
|---|---|
| With many ragdolls down the GPU step is half velocity iterations (contacts only, 32 a step at the library's 4/3/8): 96 limp ragdolls 6.3 ms a step, p99 13 ms | The open world's GPU world takes `GPU_SOLVER_DEFAULT` 4/3/2: 3.9 ms, p99 7.5 ms; the script's checks and the ragdolls' looks unchanged (4/3/1 measured too: 3.7 ms, kept 2 for margin) |
| 5–30 ms "Animation: probes" frames: the profiler's rings zero-filled (32 MiB, ~4.3 ms each) under its mutex as each worker first recorded | gfx::profiler: rings made for overwrite, outside the lock; `ProfileRecord` trivially default constructible (static_assert) |
| Probe jobs slept on the query tree's mutex 0.15–0.2 ms for a 0.04 ms update | Physics framework: `query_tree_stale` atomic, read without the lock; a waiter spins (yielding) up to `QUERY_TREE_SPIN` 500 µs, then sleeps |
| The ragdolls' controllers: 0.3 ms a step on the jobs + 0.15 ms applied (96 active) | Kept as they are (small against the step) |

Scripted run (Release, RTX 5060, GPU XPBD, 4/3/2): 12/12 checks, the downed character's pelvis 0.11 m.

### Follow-up after AM10: the open world's debug views (2026-12-16)

User: "add toggles to enable debug view for geometry, physics, virtual texturing, virtual geometry, etc." The panel's View
combo became a **Debug views** section (and `--views <names|all>`, `--surfaces <name>` at start):

| View | What it draws | How |
|---|---|---|
| Surfaces: clusters, cluster levels, pages (virtual geometry); texture levels, texture fallbacks (virtual texturing) | each surface's color by what streamed it | the virtual world's `WorldView` modes, moved here |
| Triangles (wireframe) | the drawn clusters' triangle edges over them | `ClusterRenderer::draw_wireframe()`: the same indirect draw through a second pipeline (polygons as lines, depth tested, not written, biased toward the camera; `cluster.frag` flag bit 5 = edge color); only when the device has `FILL_MODE_NON_SOLID` (`has_wireframe()`) |
| Streamed cells: drawing, physics | each streamer's cells as boxes colored by state (requested blue, loading cyan, loaded yellow, active green, deactivating red) | `physics::DebugLines` boxes from `WorldStreamer::cell_state()` |
| Colliders, collider boxes | the cells' colliders within 40 m of the camera, every ragdoll part and ball (kinematic, awake, asleep colors) | edges made once per shape (`tessellate()` edges kept per shape), placed each frame; new `PhysicsCellActivator::visit_colliders()` (gfx::assets_physics) |
| Contacts, ragdoll joints | the ragdolls' and balls' manifolds (points, normals); each joint as a line from parent to child with a cross | `contacts_of()` between steps, `DebugLines::add_contacts()` |

Lines go through a new `LineRenderer` (examples/assets/common: line.vert/line.frag, vertex pulling from a transient buffer,
`DEBUG_LINE_VERTICES` 2^20 a frame). Every view on at once in the village asked for more than its first room (262 144 lines:
the cells' terrain patches, rocks and walls are meshes of thousands of triangles); the lines are now gathered ragdolls and
balls first, then the cells' colliders nearest first while the room lasts (the panel counts the colliders left out). The
script turns every view on while it topples a character and checks that they drew within the room (up to 500 982 lines a
frame). Cost (Release, RTX 5060, 16 characters, the window at 240 Hz): every view on 6.3–6.5 ms a frame, none 4.16 ms (the
display's rate), colliders alone 6.2–7.2 ms, the wireframe alone at the display's rate. Test: `PhysicsCellActivatorTest.
CellsGetCollidersAtTheirInstancesRelativeToTheOrigin` checks `visit_colliders()` (every collider once, with its cell's body;
none after the cells go).

Found by this step's Debug suite, fixed: the world-streaming example's latency check (`WorldStreamingExample.Device1`) failed
with the window presented at 240 Hz (4.7 ms frames: the workstation unlocked) — its limit, `LATENCY_FRAMES` 120 frames of the
measured frame time, assumed the script's frames of 1/60 s, while the reads and the decoding take real time (p99 721 ms = 153
such frames, in Debug and in Release; no cell entered early). The limit now counts frames of 1/60 s at least (2 000 ms there);
measured: RTX 5060 721 ms (Release), 1 241 ms (Debug); Intel at 30 ms frames 1 644 ms (limit 3 653 ms).
