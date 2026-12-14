# gfx animation: skeletal animation on the CPU and the GPU, IK, adaptive movement and ragdolls — architecture, decisions and plan

Status: **answers given 2026-11-17: every question of §9 as recommended.** The user then asked (2026-11-17) to commit each
phase and go on to the next without waiting for validation, every recommendation and deviation taken as accepted. **A0
committed** (§10 "A0 as built"; Debug and Release 1642/1642). **A1 committed** (§10 "A1 as built"; Debug 1667/1667). **A2 committed** (§10 "A2 as built": importers through cgltf,
ufbx and assimp — the user asked on 2026-11-18 for commercially usable MIT-like packages such as assimp —, the clip, skin and
mesh sections, the build-time tool and embedding). **A3 committed** (§10 "A3 as built": graphs checked at compile time, state machines with
crossfades and inertialization, sync groups, the library, characters, the policy, the CPU resolver).

The request (2026-11-17, five prompts): a production animation system over the existing graphics library and physics system —
(1) the architecture: hybrid CPU/GPU resolution switched per character and per frame, a format-agnostic import pipeline
(glTF 2.0, FBX through an open importer, BVH, plugins for commercial formats; OBJ static meshes) into a versioned runtime
format, skeletons up to 256 joints, several skins, morph targets, texture-based animation (bone matrix textures, vertex
animation textures, morph-target textures) including characters driven by textures alone, two-bone / FABRIK / full-body IK,
adaptive movement (feet on terrain, stairs, slopes, balance), blend trees, state machines, layers, masks, additive layers,
root motion, events, passive and active ("Euphoria-like") ragdolls with seamless blending, zero allocations per frame and
budgets; (2) the CPU/GPU resolver; (3) IK and adaptive movement; (4) ragdolls and active ragdolls; (5) performance
validation, testing and production hardening with a validation report.

This document answers prompt 1 with the headings it asks for (Overview, Modules, Data Flow, API, Integration, Performance,
Testing, Risks, Open Questions) and adds the plan (§10) that prompts 2–5 become, phase by phase, following the project's
rule: each phase built, tested in Debug and Release on both GPUs, reported and validated before the next.

| Prompt | Where it lands |
|---|---|
| 1 Architecture | this document |
| 2 CPU/GPU resolver | phases A0–A5 (§10) |
| 3 IK and adaptive movement | phases A6–A7 |
| 4 Ragdolls and active ragdolls | phases A8–A9 |
| 5 Performance, testing, hardening | phases A10–A11; the validation report in the prompt's format at the end of A11 |

---

## 1. Overview

### 1.1 What is proposed

Four libraries, each in its own CMake target, so that what does not need the GPU or physics does not link them:

- **`gfx::animation`** — the runtime: skeletons, clips, poses, sampling and blending (SIMD), the animation graph (blend
  trees, layers, masks, additive layers, state machines, sync groups, events, root motion), the CPU resolver, the execution
  policy, IK solvers, the procedural pose pipeline and the adaptive-movement layers (collision reached through a narrow
  adapter interface), the ragdoll blend controller (pure pose blending), the runtime asset format reader. Depends on core
  and the profiler only.
- **`gfx::animation_import`** — importers (glTF 2.0, FBX, OBJ, BVH, plugins) into one intermediate representation, the
  asset compiler (joint ordering, influence limits, keyframe reduction, quantization, root-motion extraction, texture
  baking) and the writer of the runtime format; the build-time tool `gfx_animation_importer` and the CMake function
  `gfx_add_animation_assets()`. Linked by tools, by the build, and by Debug applications for hot reload.
- **`gfx::animation_gpu`** — the GPU resolver on the graphics interface: mesh upload, per-frame bone palettes, one
  morph-and-skinning compute pass for every GPU-skinned character, GLSL includes for skinning in the application's vertex
  shaders, bone matrix / vertex animation / morph-target textures, and characters played entirely from textures.
- **`gfx::animation_physics`** — the physics side: ground probes and collision checks on a `gfx::physics::PhysicsWorld`,
  ragdoll construction, passive and active ragdoll controllers.

Assets are imported **at build time** (as UI font atlases are) into `.gfxanim` files that the runtime reads **in place**
(views, no parsing work, no copies; embedded assets verified at compile time). Every per-frame path — evaluation, IK,
probes, ragdoll control, palette writing, GPU recording — allocates nothing after warm-up and is checked by allocation
tests as the UI, Vulkan and GPU-physics paths are.

### 1.2 Where the request meets the existing project

| # | Request | Situation in the code | Recommendation |
|---|---|---|---|
| 1 | C++20 | The project is C++23: modules, `import std`, concepts, consteval, `std::expected` | C++23 modules, as everywhere. |
| 2 | `IAnimationExecutionPolicy::ChoosePath`, `ICPUAnimationResolver`, `RagdollDesc`, `IIKSolver`, `Animation`/`BlendingToRagdoll` states | Conventions (CLAUDE.md §3): snake_case functions, PascalCase types without an `I` prefix, full words, enumerators in `SCREAMING_SNAKE_CASE` in one `enums.cppm` per library | The names of §4.11 (`AnimationExecutionPolicy::choose_path`, `CpuAnimationResolver`, `RagdollDescription`, `InverseKinematicsSolver`, `RagdollBlendState::BLENDING_TO_RAGDOLL`, …). |
| 3 | "Public API headers" | Module interface units; `.hpp` only where a module cannot serve (macros: the profiler's header) | `.cppm` modules for C++, and GLSL include files (`gfx/animation/*.glsl`) for the application's shaders. |
| 4 | The RHI: devices, queues, command buffers, buffers, textures, samplers, compute and graphics pipelines, reflection, barriers | All exist (`gfx.interface`), plus bindless by default (`StorageBufferIndex`, `SampledImageIndex`), `TransientBufferAllocator` (lock-free per-frame regions of persistently mapped memory), `Uploader`, `FrameTimeline`, `gfx_add_shaders()` (build-time SPIR-V, reflection), `ResourceState` tables, `DeviceLostError` | Used directly. **No adapter over graphics**: the graphics interface already is the abstraction over Vulkan, Direct3D 12 and Metal; the GPU code lives in its own target instead. |
| 5 | Physics "character controllers" | **None**: rigid bodies, colliders, joints, triggers, soft bodies, user constraints, queries | `CharacterMotion` (velocity, acceleration, grounded, ground normal) filled by the application; the sample's kinematic capsule controller is example code on `shape_cast` (Q8). |
| 6 | Hinge, ball-socket, 6-DOF constraints for ragdolls | `HINGE` (limits, velocity motor, spring), `BALL_AND_SOCKET` (no limits), `CONE_TWIST` (circular swing cone, twist range, **no motor**), `SIX_DEGREES_OF_FREEDOM` (per-axis limits, velocity motors; **Box3D refuses it**); **no joint drives toward a target orientation** | Ragdoll joints are `CONE_TWIST` (spine, neck, shoulders, hips) and `HINGE` (elbows, knees); six-DOF only when a profile asks for it and the backend has it, else a cone-twist substitute with a note (as the sandbox does). Muscles are torques (§2.12, Q9). |
| 7 | "Fixed-step simulation" | The application steps the world (`step()`, or `begin_step()` on the world's thread then `wait_step()`); forces and poses are **edits applied at the next step**; queries during a step answer `STEP_IN_PROGRESS` | Animation's physics work runs **between steps**: probes, ragdoll reads and muscle torques (§3.1). |
| 8 | Raycasts, shape casts, overlaps | `ray_cast`, `ray_cast_all`, `shape_cast`, `overlap` (shape or box), `closest_point`: noexcept, allocation-free, concurrent between steps, `QueryEngine::BACKEND` or `ABSTRACTION`; the GPU XPBD backend's `BACKEND` queries cost ~0.14 ms each (a submission and a wait), the abstraction's ~1 µs | Probes batched per frame, **`ABSTRACTION` by default** (configurable) (Q11). |
| 9 | A job system | `gfx::physics::TaskScheduler` (`parallel_for`, `start`/`finish`, inline and thread schedulers, `for_each_range`) lives in `gfx.physics.tasks`; graphics' `gfx::TaskScheduler` is an unrelated alias (pipeline compilation); core has none | Move the scheduler to core as `gfx.core.jobs`, physics keeping its names as aliases (Q6). |
| 10 | SIMD | Core math: `Vector3`, `Quaternion`, `Matrix4`, `Transform` (position + orientation, **no scale**), cglm + SIMDe batches, `-ffp-contract=off`, `GFX_SIMD_INSTRUCTION_SET` SSE2/AVX2/NATIVE | Animation's own TRS `JointTransform` (glTF's non-uniform scale) and SoA kernels on SIMDe (groups of 4 joints; 8 with AVX2). |
| 11 | Logging and telemetry | No logging facility; errors are exceptions; telemetry is the profiler's counters; libraries report per-frame problems in reports (`UiFrameReport`) | Frame reports + profiler counters + a small core log (Q15). |
| 12 | Profiling hooks | `gfx::profiler` (scopes, counters, Chrome traces, compile-out), `GpuTimer` in `gfx::profiler_graphics` | "Animation: …" scopes and counters; GPU scopes on the skinning passes. |
| 13 | GPU→CPU fallback on device loss | `DeviceLostError` carries breadcrumbs; drawing anything needs a device | Evaluation never depends on the GPU, so it continues; the application re-creates its device and the GPU resolver; meanwhile characters keep their poses, events and root motion (§2.7). |
| 14 | A vertex-shader path "where compute is unavailable" | Every graphics queue of Vulkan, Direct3D 12 and Metal supports compute | Kept as a real path (no pre-skinned buffer, cheaper for characters drawn in one pass) with a **bone-texture** variant for targets without storage buffers in vertex shaders (WebGPU compatibility, GLES-class devices). |
| 15 | Importers | No glTF or FBX code; MSYS2 offers fastgltf 0.9.0 and assimp 6.0.5 (neither installed); cgltf and ufbx are not packaged | cgltf (glTF), ufbx (FBX, OBJ), own BVH reader; fetched and pinned (Q4). |
| 16 | Fuzz testing | GCC 16 on MinGW has neither libFuzzer nor sanitizers | An own deterministic mutation fuzzer under CTest with libstdc++ assertions (Q17). |
| 17 | A coverage report | `gcov` installed, `gcovr` not | A `coverage` preset and a stdlib script over `gcov --json-format` (Q17). |
| 18 | Hot reload | Shader hot reload is Debug only (`SHADER_HOT_RELOAD`) | The same model for assets and tuning (Q18). |
| 19 | Debug visualization "via RHI debug lines" | Graphics has no line renderer; `DebugLines` is in `gfx.physics.debug_draw`; the sandbox draws lines in example code | Animation writes `DebugLine`s (core types) to a sink the application draws (§2.13). |
| 20 | Budgets on "a modern CPU", "a mid-range CPU" | Here: i9-14900HX (24 cores, 32 threads), RTX 5060 Laptop GPU, Intel UHD | Definitions in Q12. |
| 21 | Prompt 1: CPU < 2 ms for 500 characters, GPU skinning < 0.5 ms; prompt 2: CPU < 1 ms for 100 characters, GPU < 0.2 ms for 500 characters | The GPU budgets name no vertex count, and skinning cost is proportional to it | Q12. |
| 22 | Order "evaluation → root motion → IK → adaptive movement → ragdoll blend", but adaptive movement "adjusts foot IK targets" | A stage that makes IK's targets must run before IK solves | Adaptive movement before IK by default, every stage reorderable (Q10). |
| 23 | "Euphoria-like" | NaturalMotion's proprietary product | Published techniques: PD muscles (stable PD, Tan et al. 2011), centre of mass and capture point over the support polygon (Pratt et al. 2006), SIMBICON-style balance feedback (Yin et al. 2007), impact weakening and recovery. |
| 24 | Headers, shaders, tests and benchmarks "as deliverables" at once | Project rule: step by step, each step compiled, tested, reported, validated; the user commits | Phases A0–A11 (§10). |

### 1.3 Scope

**In**: everything §1.1 lists. **Out** unless asked later (Q21): retargeting clips between different skeletons, dual-quaternion
skinning, motion matching, animation authoring tools (debug panels only), networked replication, commercial importers
themselves (the plugin interface is built and tested with a test plugin; no FBX SDK), animated OBJ.

---

## 2. Modules

### 2.1 Targets, dependencies, layout

```mermaid
flowchart LR
    subgraph existing ["Existing libraries"]
        direction TB
        core["gfx::core<br/>math, handles, errors, jobs"]
        profiler["gfx::profiler"]
        graphics["gfx (graphics)"]
        physics["gfx::physics"]
    end
    subgraph animation_libraries ["Animation"]
        direction TB
        runtime["gfx::animation<br/>runtime, CPU resolver, IK, procedural"]
        importer["gfx::animation_import<br/>glTF, FBX, OBJ, BVH, plugins"]
        gpu_side["gfx::animation_gpu<br/>GPU resolver, texture animation"]
        physics_side["gfx::animation_physics<br/>probes, ragdolls"]
    end
    runtime --> core
    runtime --> profiler
    importer --> runtime
    gpu_side --> runtime
    gpu_side --> graphics
    physics_side --> runtime
    physics_side --> physics
```

| Target | Depends on | Must not depend on (`gfx_require_decoupled` + import scan) | Option |
|---|---|---|---|
| `gfx::animation` | core, profiler | graphics, physics, platform, UI | `GFX_BUILD_ANIMATION` (ON) |
| `gfx::animation_import` | animation, cgltf, ufbx (private) | graphics, physics | `GFX_BUILD_ANIMATION_IMPORT` (ON) |
| `gfx::animation_gpu` | animation, graphics | physics | with `GFX_BUILD_ANIMATION` |
| `gfx::animation_physics` | animation, physics | graphics | `GFX_BUILD_PHYSICS` and `GFX_BUILD_ANIMATION` |

Plugins: cache variable `GFX_ANIMATION_IMPORTER_PLUGIN_TARGETS` (static libraries registering importers, as
`GFX_PHYSICS_CUSTOM_BACKEND_TARGET` names a custom physics backend) plus run-time registration.

```
source/animation/
├── CMakeLists.txt         the four targets, decoupling checks
├── enums.cppm             gfx.animation.enums: every enumeration and constant of the four targets
├── handles.cppm           gfx.animation.handles (explicit instantiations at the end: §6 defect 13)
├── errors.cppm/.cpp       gfx.animation.errors
├── animation.cppm         gfx.animation (umbrella)
├── format/                gfx.animation.format: container layout, AnimationAssetView, constexpr verification
├── runtime/               gfx.animation.runtime: :transform (JointTransform, AffineMatrix, SoA), :skeleton, :clip,
│                          :pose, :sampling, :blending, :skinning, :events, :library + SIMD kernels (plain TU)
├── rig/                   gfx.animation.rig: RigProfile (chains, limits, feet, masses, ragdoll parts, muscles) + JSON
├── graph/                 gfx.animation.graph: :description, :schema (consteval checks), :graph, :instance
├── resolver/              gfx.animation.resolver: :policy, :character, :system, :cpu_resolver, :report
├── inverse_kinematics/    gfx.animation.inverse_kinematics: :limits, :two_bone, :fabrik, :full_body, :targets
├── procedural/            gfx.animation.procedural: :pipeline, :probes, :foot_placement, :slopes, :stairs, :balance,
│                          :ragdoll_blend
├── import/                gfx.animation.import (+ tools/importer/ = gfx_animation_importer; plain TUs for cgltf/ufbx)
├── gpu/                   gfx.animation.gpu + shaders/ + include/gfx/animation/{skinning,bone_texture,
│                          vertex_animation,morph_targets}.glsl
└── physics/               gfx.animation.physics
```

### 2.2 Data model

- **Joints**: at most `MAXIMUM_JOINTS` 256 per skeleton; `JointIndex` 16 bits, `NO_PARENT_JOINT` 0xFFFF; the compiler orders
  joints so that **every parent precedes its children** (one forward pass computes model space). Names are
  `JointName = Identifier<JointTag>` (core's FNV-1a identifiers; literals `"foot_l"_joint`).
- **`JointTransform`** {translation, rotation, scale}: glTF's TRS with non-uniform scale. Model space is an
  **`AffineMatrix`** (3×4, 48 bytes), so a scaled parent under rotation gives glTF's matrix result (shear included). Poses
  are stored **SoA in groups of 4 joints** (`SoaJointTransform`) for sampling and blending; model matrices AoS.
- **`Skeleton`**: parents, rest pose, names, flags (joints with scale), immutable and shared.
- **`AnimationClip`**: duration, loop mode, per animated joint up to three tracks (translation, rotation, scale; constant
  tracks folded to one value; joints without tracks take the rest pose), morph-weight tracks, named float **curves** (IK
  weights, foot contacts, gameplay), **events** (time, `EventName`, a 32-bit payload), an extracted **root-motion track**,
  interpolation per track: `STEP`, `LINEAR`, `CUBIC_SPLINE` (glTF's Hermite with in and out tangents).
- **Key storage**: rotations quantized "smallest three" (3 × 16 bits + 2 bits, ≈ 0.003°), translations and scales 16 bits
  per component over the track's range, times 16-bit ratios of the duration; an **exact mode** stores floats (tests, the
  CPU/GPU equivalence, assets that want it). Keys are ordered for forward playback so a cursor advances in O(1) amortized
  (ozz-animation's layout); seeks are binary searches.
- **Skins and meshes**: a `Skin` maps its palette (≤ 256 entries) to skeleton joints and holds inverse bind matrices; several
  skins may share a skeleton (body, armour). A `SkinnedMesh` primitive has streams laid out for upload as is: position
  (float3), normal and tangent (octahedral 2 × snorm16 each + sign), UVs, joints (uint8 × 4 or × 8, palette indices),
  weights (unorm16 × 4 or × 8, summing to exactly 65535), indices (16 or 32 bits), its skin, and **morph targets** stored
  per vertex as a compressed list of (target, delta) — CSR — so one invocation per vertex accumulates them in a fixed order.
  Static meshes (OBJ, unskinned glTF) are meshes without a skin.
- **`RigProfile`** (C++ description or JSON; tuning, hot reloadable): IK chains (legs, arms, spine), joint limits
  (swing ellipse + twist, hinge axis + range), feet (ankle height, sole rectangle, contact curves), segment masses (de Leva
  fractions by default), ragdoll parts (§2.12) and muscle gains. Imported formats do not carry these.

### 2.3 The runtime format (`.gfxanim`)

The `.uiatlas` pattern (docs/ui-atlas-format.md): a 64-byte header (magic `GFXANIMA`, major and minor version, endianness
tag, section count, total size, xxhash64 of the payload, hash of the sources and settings), a section table (kind, offset,
size, count), sections aligned to `ANIMATION_ASSET_ALIGNMENT` 16: names, skeletons, clips, skins, meshes, morph targets,
baked bone textures, vertex animation textures, morph textures, metadata (source paths, importer version, settings).
Little-endian; section kinds have **stable values** in `enums.cppm`.

- **`AnimationAssetView::parse(blob, verification)` → `std::expected<AnimationAssetView, AssetReadError>`**: validates every
  offset, size, count and index (parents before children, palette indices below the skin size, weights summing to 65535,
  key times ordered, CSR lists in range) and is usable in constant expressions, so an `#embed`ed asset is checked by a
  `static_assert` (as atlases are). Views point into the blob: no copies, no allocation for asset data; GPU streams are
  uploaded straight from it.
- **Versions**: a different major version is refused with both versions and the re-import command in the message; a newer
  minor version's unknown sections are skipped. Assets are build products: no migration code (Q5).
- The format gets its own document (docs/animation-format.md), as the atlas format has.

### 2.4 Import

```mermaid
flowchart LR
    sources["glTF 2.0, FBX, OBJ, BVH,<br/>plugin formats"] --> readers["importers"]
    readers --> scene["ImportedScene<br/>(intermediate representation)"]
    settings["asset settings JSON<br/>events, root motion, tolerance"] --> compiler
    scene --> compiler["AssetCompiler<br/>joint order, influences,<br/>reduction, quantization, baking"]
    compiler --> asset[".gfxanim (versioned)"]
    asset --> library["AnimationLibrary<br/>views in place"]
    library --> gpu_upload["GpuAnimationResolver<br/>meshes, baked textures"]
```

- **`ImportedScene`**: nodes (name, parent, local TRS, mesh, skin), skins, meshes and morph targets, clips (channels: node,
  path, interpolation, times, values), the source's units and axes. Every importer fills it; the compiler never sees a
  source format.
- **glTF 2.0** through **cgltf** (MIT, one C header, no dependency; plain TU): `.gltf`/`.glb`, sparse accessors,
  `KHR_mesh_quantization`, every interpolation, morph targets, several skins; Draco/meshopt-compressed buffers refused with
  a message naming the extension.
- **FBX** (binary and ASCII, 6100–7700) and **OBJ** through **ufbx** (MIT or public domain, one C file): unit and axis
  conversion to the engine's (right-handed, Y up, meters), blend shapes, skin clusters, animation curves baked to keys
  (`ufbx_bake_anim`).
- **BVH**: own reader (HIERARCHY + MOTION, every Euler channel order, unit scale setting); skeleton and clips only.
- **Plugins**: `ImporterPlugin` {name, extensions, `probe(bytes)`, `import(source, settings)` → `ImportedScene` or
  `ImportError`} in an `ImporterRegistry`; the built-ins register by default; a test plugin proves the interface.
- **`AssetCompiler`**: choose the skeleton(s) (a skin's joints and their ancestors, ≤ 256 or an error naming the skin and its
  count), order joints, rest pose, map skins onto the skeleton, keep the N largest influences and renormalize exactly,
  quantize streams, compile morph targets to per-vertex CSR, resample or keep cubic keys, insert keys where rotation steps
  exceed what normalized lerp reproduces (§2.5), **keyframe reduction with a skeleton-aware error** (a key goes only if every
  descendant's model-space position stays within tolerance at a reference distance, as ACL measures), extract root motion,
  attach events and curves from the settings file, bake textures on request (§2.9), write the asset.
- **Tool and build**: `gfx_animation_importer` (options table, depfile for Ninja, `--embed-module` as the atlas builder);
  `gfx_add_animation_assets(<target> NAME <name> SOURCES … SETTINGS <json> [EMBED | FILES])`.
- **Errors** are values (`std::expected<…, ImportError>`: file, path inside the file, problem, suggestion): a bad file is
  a normal outcome for an importer.

### 2.5 Sampling and blending on the CPU

- **Sampling**: a `SamplingCursor` per clip node keeps each track's current key; `STEP`, `LINEAR` (translations and scales
  lerped, rotations **normalized lerp after the hemisphere fix**; the compiler inserted keys where that would differ from
  the source's slerp by more than the tolerance), `CUBIC_SPLINE` (Hermite, rotations normalized).
- **Blending**: layers {pose, weight, per-joint mask weights, `OVERRIDE` or `ADDITIVE`}; override layers accumulate weighted
  components (rotations sign-aligned to the first), normalized; joints whose total weight is below ε keep the rest pose;
  additive layers apply `delta = pose × reference⁻¹` (additive clips precomputed at import against a reference pose)
  scaled by weight.
- **Local to model**: one forward pass (parents first) into `AffineMatrix`; partial passes from a joint for IK.
- **Skinning matrices**: model × inverse bind per palette entry, written **straight into the frame's GPU upload region**
  (each character's range reserved before the jobs: no atomics, no copies) or into a CPU buffer.
- **CPU skinning** (the reference, and the `CPU` skinning path): morph deltas then linear blend skinning over 4 vertices at a
  time, in the order the GPU shader uses.
- **Root motion**: the root track's delta between the cursor's previous and current times (loop wraps add the end-to-start
  difference), blended with the layer weights; the root joint is made in-place per clip settings
  (`RootMotionMode::TRANSLATION`, `TRANSLATION_AND_YAW`, `FULL`).
- **Events**: fired when a cursor passes an event time (wraps and reverse playback included), carrying the clip's effective
  weight, into the character's fixed buffer; merged per frame in character order (§3.4).
- **Memory**: per character one block sized at creation from its skeleton and graph (pose buffers for the graph's deepest
  blend, cursors, model matrices, palettes, event buffer); nothing allocated per frame.

### 2.6 The animation graph

- **Nodes**: `CLIP`, `BLEND` (two inputs by a parameter), `BLEND_SPACE_1D`, `BLEND_SPACE_2D` (freeform cartesian or
  directional, gradient-band weights), `LAYERS` (base + layers with masks, override or additive), `ADDITIVE`,
  `STATE_MACHINE`, `POSE_SNAPSHOT` (a frozen pose: ragdoll get-up).
- **State machines**: states are sub-graphs; transitions with conditions (parameter comparisons, triggers, clip end, events),
  duration, blend curve, interruption rules; blending by **crossfade** (both states evaluated) or **inertialization**
  (only the target evaluated, the source's offset decays; Bollo 2016/2018) chosen per transition.
- **Sync groups**: followers match the leader's normalized phase or its markers (foot-down markers keep walk and run
  cycles in step while blending).
- **Parameters**: float, integer, boolean, trigger, named by `ParameterName` identifiers; the game writes them before
  `update()`.
- **Clip slots**: graphs name slots (`"walk"_clip_slot`) bound to clips per character, so one graph serves many characters
  and clip sets; binding is checked against the skeleton at character creation.
- **Definition and checks**: `AnimationGraphDescription` aggregates; **`make_animation_graph()` is consteval** for graphs
  written in code (unknown parameters, cycles, unreachable states, slot names, mask sizes become compile errors, as
  `make_input_schema()` does for input schemas); run-time descriptions go through the same checks and throw
  `AnimationError` with every problem.
- **Evaluation**: per frame the graph is flattened into a short program of sample/blend operations with weights; branches
  under ε are skipped (cheap LOD); pose buffers come from the character's block (the stack depth is known at creation).

### 2.7 Execution paths and the policy

Each frame the policy chooses, for each character, an **`ExecutionChoice`**:

| Field | Values |
|---|---|
| `joints` | `CPU_EVALUATION` (graph + procedural pipeline), `TEXTURE_PLAYBACK` (the GPU samples a baked bone matrix texture: no CPU joint work), `PREVIOUS_POSE` (update-rate LOD: last palette kept), `SKIPPED` (culled: times advance, optionally events, nothing produced) |
| `skinning` | `GPU_COMPUTE` (pre-skinned vertex buffer, reused by every pass: depth, shadows, motion vectors), `GPU_VERTEX` (skinned in the application's vertex shader), `CPU` (skinned vertices into the upload region), `NONE` |
| `update_interval` | evaluate every N frames (1 = every frame) |

- **`AnimationExecutionPolicy::choose_path(const CharacterView&, const FrameContext&) const noexcept`** runs inside the jobs
  (a pure function, no allocation). **`DefaultExecutionPolicy`**: screen coverage and distance bands, a per-frame budget of
  CPU-evaluated characters (the excess demoted by priority in a deterministic order), the device's capabilities, and
  requirements that force `CPU_EVALUATION` (ragdoll active, IK targets set, events wanted).
- **Overrides**: per character (`ExecutionOverride`), then global (e.g. "everything on the CPU" for debugging), then the
  policy. A choice that cannot be honored (texture playback without baked clips) falls back and sets a frame-report flag.
- **Switching** keeps continuity: texture → CPU evaluation starts the graph at the playback's clip and time; CPU → texture
  only from a single-clip state with baked data; the previous palette stays for motion vectors.
- **Fallbacks**: no GPU resolver, or its creation refused (`BackendCapabilityError`: storage buffer range, texture size) →
  `CPU` skinning; `DeviceLostError` from the application's submission → `AnimationSystem::detach_gpu_resolver()`, evaluation
  continues, a new `GpuAnimationResolver` on the new device is attached when the application has one.

### 2.8 The GPU resolver

- **Static data** (device-local, uploaded once through `Uploader`): vertex streams, skin streams, morph CSR lists and
  deltas, baked textures.
- **Per frame** (`TransientBufferAllocator` regions, `frames_in_flight` deep: CPU writes never wait and never meet a region
  the GPU reads): palettes (3×4 floats per joint, written by the CPU jobs), the work list (per character: palette offset,
  mesh, first vertex, vertex count, output offset, morph weights offset), morph weights.
- **Outputs**: pre-skinned vertices (position, octahedral normal and tangent: 20 bytes) sub-allocated per character in a
  pool, **two per character** (this frame and the previous: motion vectors, and no write-after-read across frames);
  exposed as bindless indices + offsets for the application's draws.
- **One fused pass**: `skinning.comp`, one invocation per vertex, base + Σ weight × delta over the vertex's CSR list (fixed
  order, no atomics), then linear blend skinning with 4 or 8 influences; workgroups mapped to characters by a table the CPU
  writes (prefix sums of vertex counts), one dispatch for every `GPU_COMPUTE` character.
- **Barriers**: host writes become visible at submission; one barrier from compute writes to vertex input / vertex-shader
  reads (`ResourceState` table) before the draws; the resolver reports its outputs' states for a render graph.
- **Vertex path**: `gfx/animation/skinning.glsl` (`gfx_skin_vertex()` reading palettes by bindless storage-buffer index) and
  `gfx/animation/bone_texture.glsl` (palettes from a texture, `texelFetch`), compiled into the application's shaders by
  `gfx_add_shaders()`.
- **Recording**: `GpuAnimationResolver::record(Recorder<Q>&)` for a graphics or compute recorder: the application submits
  (graphics or asynchronous compute queue), as it does for `UiRenderer::prepare()`; the resolver never submits (Q22).
- **Equivalence**: the shader computes in the CPU reference's order with `precise`; the CPU side is built with
  `-ffp-contract=off`. Goal: GPU = CPU **bit for bit** (the GPU physics reached it for its trees); where a driver prevents
  it, the tolerance is measured and documented (Q20).

### 2.9 Texture-based animation

- **Bone matrix textures**: per clip, per frame at a fixed sample rate, per joint a skinning matrix as 3 texels (RGBA32F
  exact, or RGBA16F: ≈ 1 mm at 2 m from the origin) — width 3 × joints (≤ 768), height frames; clips stacked in a 2D
  texture or array layers; two frames fetched and lerped in the shader. Baked at build time (tool option) or at run time
  (`bake_bone_texture()`: CPU sampling, then upload).
- **Vertex animation textures (VAT)**: per vertex per frame a position (and octahedral normal) — RGBA16 UNORM relative to the
  clip's bounds, or RGBA16F; width vertices (rows wrapped past the device's maximum), height frames; for rigid pieces,
  morph-only animation, baked simulations. Baked from CPU skinning of a clip or from a plugin's source.
- **Morph-target textures**: deltas per target per vertex in an array (layer = target), instance weights in a buffer; the
  vertex shader accumulates the K largest weights.
- **Texture-driven characters** (`TEXTURE_PLAYBACK`): per instance {clip, start time, rate, next clip, crossfade start} in a
  GPU buffer; the shader computes time = (now − start) × rate on its own, so a character costs **no CPU work per frame**
  until the game changes its clip. Root motion for such characters, when wanted, is the baked root track sampled on the
  CPU (a few floats). Shaders: `gfx/animation/vertex_animation.glsl`, `bone_texture.glsl`, `morph_targets.glsl`.
- Texture sizes and formats are checked against the device at bake/upload time (`BackendCapabilityError` naming the limit).

### 2.10 Inverse kinematics

All solvers work in the character's model space on `AffineMatrix` + local transforms, take targets converted from world
space, are noexcept, use fixed-size storage, and **project every result onto the joint limits** (an invariant the tests
check on random targets).

- **`TwoBoneSolver`**: chain root–middle–end (thigh–knee–ankle, upper arm–elbow–hand); law of cosines; pole vector (a point)
  or swivel angle; the middle joint's hinge axis from the rest pose and bend limits [minimum, maximum]; **soft IK** (the
  last few centimetres of reach eased so knees do not snap straight); optional end orientation (foot, hand); optional
  stretch (off by default).
- **`FabrikSolver`**: chains of at most `MAXIMUM_FABRIK_JOINTS` 16; backward/forward passes until tolerance or the iteration
  limit; per-joint cone + twist or hinge constraints after each pass; rotations rebuilt from positions keeping each joint's
  twist from the input pose.
- **`FullBodySolver`**: up to `MAXIMUM_FULL_BODY_EFFECTORS` 8 effectors (hands, feet, head, pelvis, custom) with position and
  optional orientation targets and weights; unknowns are the rotations of up to `MAXIMUM_FULL_BODY_JOINTS` 32 joints (3 each,
  as rotation vectors about the current pose) plus the pelvis translation; **damped weighted least squares**
  (Levenberg–Marquardt with adaptive damping) solving the smaller of the two normal systems, with a stiffness term pulling
  toward the authored pose (`(JᵀWJ + λ²I + Ψ) Δθ = JᵀW e − Ψ (θ − θ_authored)`), limits projected after each iteration and
  DOFs at a limit pushing outward removed, a fixed iteration count with early exit; Cholesky on fixed-size matrices.
- **Blending**: per-effector weights and a global weight; weights eased by critically damped springs so effectors fade in
  and out without pops.
- **Targets**: `TargetProvider` implementations — clip curves (`CurveTargets`), gameplay (`GameplayTargets`, written by the
  game before `update()`), physics (`BodyTargets` in `gfx::animation_physics`: a rigid body's pose read between steps),
  and the adaptive layers.
- **Self-intersection**: an optional `CollisionCheck` adapter (limb capsules from the rig profile against the body's; the
  physics side implements it with the narrow phase's capsule distances): a solution that intersects is pushed out over the
  remaining iterations or its weight reduced, reported in the frame report.

### 2.11 Adaptive movement and the procedural pose pipeline

**`ProceduralPosePipeline`**: an ordered list of stages, each with an enable flag and a weight —
`ROOT_MOTION`, `ADAPTIVE_MOVEMENT` (its layers), `INVERSE_KINEMATICS`, `RAGDOLL_BLEND`, and `CUSTOM` stages of the
application. Default order (Q10): evaluation → root motion → adaptive movement (targets, pelvis) → IK → ragdoll blend →
model space and palettes.

- **Probes**: each adaptive layer asks for probes in `gather_probes()` (`ProbeRequest` {ray, sphere or capsule cast,
  origin, direction, length, radius, filter}) into the character's `MAXIMUM_PROBES_PER_CHARACTER` 8 slots; the system runs
  them in one batch through the `GroundProbe` adapter, in parallel ranges, **between physics steps**; each slot keeps its
  last hit with its origin: when the new origin is within the reuse distance and the cached sweep covers the new range the
  hit is reused (within a frame and across frames), and layers share a foot's probe.
- **Timing** (Q11): probes are placed from the feet **predicted** for this frame (last pose advanced by root motion and
  `CharacterMotion` velocity), and each foot keeps a **local ground plane** (hit point + normal), so IK uses the current pose
  against that plane even if the foot moved a few centimetres since the probe.
- **`FootPlacement`**: per foot a probe from hip height down past the maximum step-down; target ankle = ground point +
  normal × ankle height; planted feet (clip contact curve, or foot speed under a threshold) **locked in world space** until
  released, with blending; pelvis lowered by the largest drop the feet need (limited, smoothed by a critically damped
  spring); legs solved by `TwoBoneSolver`.
- **`SlopeAlignment`**: foot rotation to the ground normal (limited tilt), pelvis and spine lean along the slope (additive
  rotation proportional to the slope, limited).
- **`StairAdaptation`**: a sphere cast at knee height along the velocity finds risers; a ray down at the next predicted
  foot plant finds the tread; a height difference within [minimum, maximum step] over consecutive steps classifies
  `StairState::UP`/`DOWN`; outputs: the swing foot's lift over the edge (an arc on its target), pelvis height following the
  stair's average slope instead of each step, and graph parameters (`stairs_up_weight`, `stairs_down_weight`,
  `step_height`) so authored stair clips blend in on the next frame.
- **`BalanceAdjustment`**: centre of mass from the rig's segment masses; support polygon = convex hull of the planted feet's
  sole rectangles on the ground plane; when moving, the **capture point** (x + v / ω₀, ω₀ = √(g / h)) replaces the centre of
  mass; outside the polygon shrunk by a margin, the pelvis shifts toward it (limited, smoothed); `CharacterMotion`
  (velocity, acceleration, grounded, ground normal) feeds it.
- Every layer has a bounded cost: fixed probes, fixed iterations.

### 2.12 Ragdolls and active ragdolls

- **Ragdoll parts** (in the `RigProfile`): a body per joint or per group of joints (two spine joints → one body; fingers
  follow the hand), a shape (capsule from the joint to its child by default, box, sphere), a mass (total mass × de Leva
  fraction by default), the joint to its parent (`CONE_TWIST` from the limits, `HINGE` with axis and range; six-DOF only if
  asked and supported, else a substitute and a note), joint friction (hinges: a motor at speed 0 with the friction torque
  as maximum; cone-twists: a damping torque from the controller).
- **Collision filtering**: a ragdoll's parts collide with each other except joined pairs (`collide_connected = false`), or
  never (a negative group per ragdoll, a profile option); categories and masks from the profile against the world.
- **`RagdollBuilder::build(world, profile, pose, character transform)`** creates the bodies at the current pose (dynamic, or
  **kinematic while the character is animated**, following the animation with `move_kinematic` so projectiles hit them) and
  the joints at the joint positions; returns a **`RagdollInstance`** (RAII: joints destroyed before bodies). Physics refusals
  (`BackendCapabilityError`) are caught, substituted and reported; `PhysicsError` from bad data propagates.
- **Mapping back**: a simulated joint's model transform = body pose × the joint's offset in the body; joints without a body
  keep their animated local transform relative to their simulated parent.
- **Passive** (`PassiveRagdollController`): `activate(blend time)` switches the bodies to dynamic with velocities from the
  last two animated poses, so physics starts where the animation was; the output pose blends animation → physics over the
  blend time. `deactivate()` when the ragdoll rests (speeds under thresholds for a time, or asleep): the get-up clip is chosen
  by the pelvis orientation (face up or down), the character's root is placed under the pelvis with its yaw, the ragdoll
  pose is snapshotted (`POSE_SNAPSHOT`), and the graph blends from it into the get-up clip (inertialization by default); the
  bodies return to kinematic.
- **Impacts**: `apply_hit(part, point, impulse)` → `apply_linear_impulse_at`; contact `HIT` events attributed through the
  colliders' `user_data` (ragdoll + part), when the world reports contacts.
- **Active** (`ActiveRagdollController`): per part with a parent, the target **relative** orientation q_rel* = q_p*⁻¹ q_i*
  from the animated pose (joint-space muscles, independent of global posture) and its angular velocity from the animated
  poses; error e = 2 log(q_rel* q_rel⁻¹) as a world vector, relative angular velocity ω_rel = ω_i − ω_p;
  **stable PD** torque τ = (k_p (e − Δt ω_rel) − k_d (ω_rel − ω*)) / (1 + Δt k_d / I_eff), with k_p = I_eff (2π f)²,
  k_d = 2 ζ I_eff (2π f) from a frequency f and damping ratio ζ per part and the effective inertia about the error axis;
  |τ| ≤ strength × impact multiplier; **τ on the child and −τ on the parent** (internal torques: momentum kept). An optional
  root assist (a torque/force on the pelvis toward its target, strength 0 by default) is labelled as such.
- **Balance**: centre of mass of the bodies; support polygon from the feet's contacts (`contacts_of`) or foot probes; capture
  point; inside the polygon, SIMBICON-style feedback on the stance and swing hip targets (θ* = θ*₀ + c_d d + c_v v);
  past a threshold, a **step**: the swing foot's target at the capture point, its leg's targets from `TwoBoneSolver` on the
  target pose; a fall (centre of mass too low, pelvis tilt beyond a limit, no step possible) hands over to passive.
- **Impact response**: a hit sets the hit part's multiplier to `impact_strength` (e.g. 0.2), neighbours by joint distance with
  a falloff, recovering to 1 over `recovery_time` with an ease curve; the game gets a hit event (direction, part) to start a
  stagger clip that the muscles then follow — the request's "hit, stagger, recover".
- **Blending** (`RagdollBlendController`, in `gfx::animation`: physics-free, poses in and out) with a weight per part
  (partial ragdolls: an arm hit alone):

```mermaid
stateDiagram-v2
    [*] --> ANIMATION
    ANIMATION --> BLENDING_TO_RAGDOLL: activate (hit, fall, script)
    BLENDING_TO_RAGDOLL --> RAGDOLL: blend time elapsed
    RAGDOLL --> BLENDING_TO_ANIMATION: at rest or recovered
    BLENDING_TO_ANIMATION --> ANIMATION: blend time elapsed
    BLENDING_TO_ANIMATION --> BLENDING_TO_RAGDOLL: hit again
```

  `RagdollMode` `ACTIVE` keeps the muscles driving toward the animation in `RAGDOLL`; `PASSIVE` fades the strengths to 0.
- **Stability**: torques clamped; angular speeds above a limit clamped through `set_angular_velocity`; non-finite states
  detected; **joint separation** (anchor distance beyond a limit for N steps) and the others lead to **`reset()`**: bodies
  teleported to the animated pose with its velocities, or passive then get-up, reported.
- **LOD**: controller update every step near the camera, every 2nd or 4th step farther (torques held), passive beyond a
  distance, nothing while the bodies sleep; inactive ragdolls are kinematic and asleep, or have no bodies at all.
- **Timing**: `RagdollSystem::before_step(seconds)` between `wait_step()` and `begin_step()`: one state read per body, muscle
  torques recorded for the next step; torques computed in parallel per ragdoll into fixed arrays, then recorded in ragdoll
  order (deterministic edit order).
- **Tuning** (documented in A9 and the tuning guide): strength (N·m), frequency (Hz), damping ratio per part, impact strength
  and recovery time, balance gains, step and fall thresholds, blend times; defaults from the literature, in JSON profiles.

### 2.13 Errors, logging, profiling, debug drawing

- **Exceptions** for misuse and bad descriptions, as the rest of the project: `AnimationError` (graph, profile, character
  descriptions; every problem listed), `BackendCapabilityError` through `throw_unsupported(AnimationSubsystem, …)`
  ("[gfx::animation::GPU_RESOLVER] …"), `InvalidHandleError`, graphics' `DeviceLostError` passing through.
- **Values** for normal outcomes: `std::expected` for asset reads and imports (`AssetReadError`, `ImportError`).
- **The hot path never throws**: `update()`, the policy, IK, probes and controllers are noexcept; what goes wrong in a frame
  is a flag and a count in **`AnimationFrameReport`** (`AnimationFrameProblem` bitmask: event queue full, probes unanswered,
  policy demotions, GPU unavailable, texture playback missing, IK unreachable, ragdoll reset), as `UiFrameReport` does.
- **Missing content in shipped data**: a clip slot bound to nothing plays the rest pose and is reported once (a production
  build should not crash on content); creating a character with an invalid skeleton/mesh pairing throws.
- **Logging** (Q15): warnings and state changes (path switches, ragdoll transitions, fallbacks, reloads) as log records.
- **Profiling**: scopes "Animation: probes", "…: evaluate", "…: IK", "…: ragdoll controllers", "…: palettes", GPU scope
  "Animation: skinning" on a `GpuTimer`; counters: characters per joint source and skinning path, joints sampled, vertices
  skinned, probes issued and reused, IK iterations, ragdolls per state, events, demotions; a `stage_coverage()` list as the
  GPU physics backend has.
- **Debug drawing**: skeletons, IK targets and chains, probes and hits, support polygons, centre of mass, ragdoll bodies,
  written as `DebugLine`s into an `AnimationDebugSink` the application draws (the examples with their line pipelines).

### 2.14 Hot reload (Q18)

Debug builds: `AnimationLibrary::poll_changes()` (once per frame, outside `update()`) reloads changed `.gfxanim` files, or
re-imports the sources named in an asset's metadata when the importer is linked; clips, skeletons and meshes are replaced
**behind the same handles** when compatible (same skeleton hash; otherwise refused with the reason); affected cursors reset;
GPU meshes re-uploaded, the old ones released through the device's deleter. `RigProfile` JSON files (IK, adaptive,
ragdoll tuning) are reloaded and applied at the next update. Release builds do not poll (as shaders).

### 2.15 Naming

Types and functions follow §4.11. Literals: `_joint`, `_parameter`, `_clip_slot`, `_event`, `_curve`. Enumerators avoid the
Windows macros (`NEAR`, `FAR`, `TEXT`, …). Acronyms kept: CPU, GPU, GLSL, glTF, FBX, OBJ, BVH, FABRIK (the algorithm's
name), VAT only inside prose (types say `VertexAnimationTexture`).

---

## 3. Data Flow

### 3.1 One frame

```mermaid
sequenceDiagram
    participant Game as Game (main thread)
    participant World as Physics world
    participant Animation as AnimationSystem (jobs)
    participant Ragdolls as RagdollSystem
    participant Render as Render thread
    Game->>World: wait_step() (step N done)
    Game->>Animation: run_probes(frame)
    Animation->>World: ray and shape casts
    Game->>Ragdolls: before_step(seconds)
    Ragdolls->>World: state(), apply_torque()
    Game->>World: begin_step() (step N+1)
    Game->>Animation: update(frame)
    Note over Animation: per character: policy, graph, root motion,<br/>adaptive movement, IK, ragdoll blend, palettes
    Animation-->>Game: events, root motion, report
    Game->>Render: frame packet (palette region, work list)
    Render->>Render: GpuAnimationResolver::record(), draws
```

```mermaid
flowchart TB
    policy["policy: choose_path()"] --> joints{"joint source"}
    joints -->|CPU_EVALUATION| evaluate["graph: sample, blend,<br/>layers, masks, additive"]
    joints -->|TEXTURE_PLAYBACK| texture["GPU samples the<br/>bone matrix texture"]
    joints -->|PREVIOUS_POSE| previous["last palette kept"]
    evaluate --> root_motion["root motion"]
    root_motion --> adaptive["adaptive movement<br/>targets, pelvis"]
    adaptive --> solvers["IK solvers"]
    solvers --> ragdoll_blend["ragdoll blend"]
    ragdoll_blend --> palettes["model space,<br/>skinning matrices"]
    palettes --> skinning{"skinning path"}
    skinning -->|GPU_COMPUTE| compute_pass["compute: morph + skin<br/>into the vertex pool"]
    skinning -->|GPU_VERTEX| vertex_pass["application vertex shader"]
    skinning -->|CPU| cpu_pass["CPU skinning<br/>into the upload region"]
```

With synchronous physics (`step()` on the main thread) the same calls run in the same order; with asynchronous stepping
the heavy part — `update()` — overlaps the physics step, and only the probes and the ragdoll controllers (budgeted at
well under a millisecond together) sit between steps.

**Latencies, documented**: probes use the feet predicted for this frame (§2.11); ragdoll poses come from the last finished
step, interpolated between the last two steps as the sandbox interpolates bodies; muscle torques computed from step N act in
step N+1 (one step of control latency, the norm for controllers outside the solver).

### 3.2 Threading model

- **`AnimationSystem` belongs to one thread** (the game's main thread); `update()` splits characters over the job scheduler
  (`for_each_range`): each character's whole pipeline runs in one job, so no stage needs a barrier across characters except
  the probe batch (its own phase) and the event merge (after the jobs).
- **Shared data is immutable during `update()`**: assets, compiled graphs, profiles. Per-character state is written only by
  its job. Parameters and gameplay targets are written before `update()` (a plain handoff on the same thread); probe results
  are written by the probe phase before it.
- **No locks in the hot path**: palette ranges are reserved by prefix sums before the jobs; per-frame GPU regions come from
  `TransientBufferAllocator` (lock-free); event buffers are per character.
- **The render thread** reads only a published frame packet (palette region, work list, outputs), immutable once
  published; regions return to the CPU when `FrameTimeline` reports the GPU finished with them. The ragdoll and probe phases
  touch the physics world only between steps.

### 3.3 CPU–GPU synchronization

| Data | Written by | Read by | Guarded by |
|---|---|---|---|
| Palettes, work list, morph weights | CPU jobs, frame f | skinning pass or vertex shaders of frame f | region f mod `frames_in_flight`; `FrameTimeline` waits for frame f − frames_in_flight before reuse; host-coherent memory made visible by the submission |
| Pre-skinned vertices | skinning pass, frame f | draws of frame f; motion vectors of frame f + 1 | a compute→vertex barrier; two buffers per character alternate |
| Texture playback instances | CPU when the game changes a clip | vertex shaders | a per-frame region, or the static buffer updated through `Uploader` with its barriers |
| Meshes, baked textures | `Uploader` at load / reload | every pass | upload barriers; old resources released through the device deleter |

The CPU path never reads anything the GPU produced; there is no GPU→CPU readback in the frame.

### 3.4 Determinism (Q20)

- **CPU**: per-character work is sequential inside one job and independent of other characters, so results are bit-identical
  across runs and thread counts on one build; events are merged in character order; probes are issued and answered in a
  fixed order; ragdoll torques are recorded in ragdoll order.
- **GPU**: one invocation per vertex, fixed morph order, no floating-point atomics: identical bits on one device and driver;
  equal to the CPU's where the compiler keeps the order (`precise`), measured otherwise.
- **Physics-coupled behavior** (feet on physics geometry, ragdolls) is as deterministic as the physics backend (Box3D, the
  GPU backend on one device and variant set) given the same time steps.
- **Not deterministic**: variable frame times fed by the application, and anything timed by wall clocks (the policy's
  budget may use measured costs only if asked; by default it counts characters, not milliseconds).

---

## 4. API (as proposed, for validation; not final code)

### 4.1 `source/animation/enums.cppm` (excerpt)

```cpp
export namespace gfx::animation
{
enum class AnimationSubsystem : std::uint8_t // BACKEND_LIBRARY "gfx::animation"
{
    ASSETS, IMPORT, SAMPLING, GRAPH, CPU_RESOLVER, GPU_RESOLVER, TEXTURE_ANIMATION, INVERSE_KINEMATICS, ADAPTIVE_MOVEMENT, RAGDOLL,
};
enum class Interpolation : std::uint8_t { STEP, LINEAR, CUBIC_SPLINE };
enum class LoopMode : std::uint8_t { ONCE, LOOP };
enum class RootMotionMode : std::uint8_t { NONE, TRANSLATION, TRANSLATION_AND_YAW, FULL };
enum class LayerBlendMode : std::uint8_t { OVERRIDE, ADDITIVE };
enum class JointSource : std::uint8_t { CPU_EVALUATION, TEXTURE_PLAYBACK, PREVIOUS_POSE, SKIPPED };
enum class SkinningPath : std::uint8_t { GPU_COMPUTE, GPU_VERTEX, CPU, NONE };
enum class GraphNodeKind : std::uint8_t { CLIP, BLEND, BLEND_SPACE_1D, BLEND_SPACE_2D, LAYERS, ADDITIVE, STATE_MACHINE, POSE_SNAPSHOT };
enum class ParameterType : std::uint8_t { FLOAT, INTEGER, BOOLEAN, TRIGGER };
enum class TransitionBlend : std::uint8_t { CROSSFADE, INERTIALIZATION };
enum class ProceduralStageKind : std::uint8_t { ROOT_MOTION, ADAPTIVE_MOVEMENT, INVERSE_KINEMATICS, RAGDOLL_BLEND, CUSTOM };
enum class ProbeShape : std::uint8_t { RAY, SPHERE, CAPSULE };
enum class StairState : std::uint8_t { NONE, UP, DOWN };
enum class RagdollBlendState : std::uint8_t { ANIMATION, BLENDING_TO_RAGDOLL, RAGDOLL, BLENDING_TO_ANIMATION };
enum class RagdollMode : std::uint8_t { PASSIVE, ACTIVE };
enum class RagdollJointKind : std::uint8_t { CONE_TWIST, HINGE, FIXED, SIX_DEGREES_OF_FREEDOM };
enum class AnimationAssetSection : std::uint32_t // values stored in files: stable
{
    NAMES, SKELETONS, CLIPS, SKINS, MESHES, MORPH_TARGETS, BONE_TEXTURES, VERTEX_ANIMATION_TEXTURES, MORPH_TEXTURES, METADATA,
};
enum class AnimationFrameProblem : std::uint32_t // bitmask
{
    NONE = 0, EVENT_QUEUE_FULL = 1U << 0, PROBES_UNANSWERED = 1U << 1, POLICY_DEMOTED = 1U << 2, GPU_UNAVAILABLE = 1U << 3,
    TEXTURE_PLAYBACK_MISSING = 1U << 4, TARGET_UNREACHABLE = 1U << 5, SELF_INTERSECTION = 1U << 6, RAGDOLL_RESET = 1U << 7,
    MISSING_CLIP = 1U << 8,
};

inline constexpr std::uint32_t MAXIMUM_JOINTS = 256;
inline constexpr std::uint32_t MAXIMUM_SKIN_INFLUENCES = 8;
inline constexpr std::uint32_t MAXIMUM_FABRIK_JOINTS = 16;
inline constexpr std::uint32_t MAXIMUM_FULL_BODY_EFFECTORS = 8;
inline constexpr std::uint32_t MAXIMUM_FULL_BODY_JOINTS = 32;
inline constexpr std::uint32_t MAXIMUM_PROBES_PER_CHARACTER = 8;
inline constexpr std::uint32_t MAXIMUM_RAGDOLL_PARTS = 32;
inline constexpr std::uint16_t NO_PARENT_JOINT = 0xFFFF;
inline constexpr std::uint32_t ANIMATION_ASSET_VERSION_MAJOR = 1;
inline constexpr std::uint32_t ANIMATION_ASSET_VERSION_MINOR = 0;
inline constexpr std::uint32_t ANIMATION_ASSET_ALIGNMENT = 16;
} // namespace gfx::animation
```

### 4.2 Skeleton, clips, poses (`gfx.animation.runtime`)

```cpp
struct JointTransform
{
    Vector3 translation{};
    Quaternion rotation{};
    Vector3 scale{1.0F, 1.0F, 1.0F};
};

struct AffineMatrix // 3 rows of a 4x4 affine matrix: 48 bytes, the GPU palette layout
{
    std::array<Vector4, 3> rows{};
};

class Skeleton
{
public:
    [[nodiscard]] auto joint_count() const noexcept -> std::uint32_t;
    [[nodiscard]] auto parents() const noexcept -> std::span<const JointIndex>;      ///< Parents precede children.
    [[nodiscard]] auto rest_pose() const noexcept -> std::span<const JointTransform>;
    [[nodiscard]] auto find_joint(JointName name) const noexcept -> std::optional<JointIndex>;
    [[nodiscard]] auto name_of(JointIndex joint) const noexcept -> std::string_view;
};

class AnimationClip
{
public:
    [[nodiscard]] auto duration() const noexcept -> float;
    [[nodiscard]] auto loop_mode() const noexcept -> LoopMode;
    [[nodiscard]] auto root_motion() const noexcept -> RootMotionMode;
    [[nodiscard]] auto events() const noexcept -> std::span<const AnimationEvent>;
    [[nodiscard]] auto find_curve(CurveName name) const noexcept -> std::optional<CurveIndex>;
};

/// Local pose in SoA groups of four joints; storage owned by the caller (a character's block).
class LocalPose { /* span<SoaJointTransform>, joint_count */ };

void sample(const AnimationClip& clip, SamplingCursor& cursor, float time, LocalPose& output) noexcept;
void blend(std::span<const BlendLayer> layers, const Skeleton& skeleton, LocalPose& output) noexcept;
void local_to_model(const Skeleton& skeleton, const LocalPose& pose, std::span<AffineMatrix> model) noexcept;
void skinning_matrices(std::span<const AffineMatrix> model, const Skin& skin, std::span<AffineMatrix> palette) noexcept;
void skin_vertices(const SkinnedMeshView& mesh, std::span<const AffineMatrix> palette, std::span<const float> morph_weights,
                   std::span<SkinnedVertex> output) noexcept; // the CPU path and the reference of the GPU's

class AnimationEventQueue // fixed capacity, set at creation; overflow counted, never allocated
{
public:
    [[nodiscard]] auto events() const noexcept -> std::span<const FiredEvent>; ///< {character, clip, event, time, weight, payload}
    [[nodiscard]] auto dropped() const noexcept -> std::uint32_t;
};

class AnimationLibrary // assets by handle; views into the loaded blobs
{
public:
    auto load(std::span<const std::byte> asset) -> std::expected<AssetHandles, AssetReadError>;        ///< In place: the blob outlives it.
    auto load(std::vector<std::byte>&& asset) -> std::expected<AssetHandles, AssetReadError>;          ///< Owned.
    auto load_file(const std::filesystem::path& path) -> std::expected<AssetHandles, AssetReadError>;
    auto load_rig_profile(const std::filesystem::path& path) -> std::expected<RigProfileHandle, AssetReadError>;
    [[nodiscard]] auto skeleton(SkeletonHandle handle) const -> const Skeleton&;  ///< InvalidHandleError if dead.
    [[nodiscard]] auto clip(ClipHandle handle) const -> const AnimationClip&;
    auto poll_changes() -> std::vector<AssetReload>; ///< Debug builds; Release returns {} at once.
};
```

### 4.3 Graph (`gfx.animation.graph`)

```cpp
// A graph written in code is checked at compile time.
constexpr auto locomotion = make_animation_graph(
    parameters(float_parameter("speed"), float_parameter("direction"), trigger_parameter("jump"),
               float_parameter("stairs_up_weight")),
    state_machine("root",
        state("move", layers(blend_space_1d("speed", {{0.0F, clip("idle"_clip_slot)}, {1.5F, clip("walk"_clip_slot)},
                                                      {4.0F, clip("run"_clip_slot, sync("feet"))}}),
                             layer(clip("stairs_up"_clip_slot), "stairs_up_weight", mask("legs"), LayerBlendMode::OVERRIDE))),
        state("jump", clip("jump"_clip_slot, LoopMode::ONCE)),
        transition("move", "jump", when_triggered("jump"), 0.15F, TransitionBlend::INERTIALIZATION),
        transition("jump", "move", when_clip_ends(), 0.2F)));
// An unknown parameter, a cycle, an unreachable state or a duplicate name is a compile error naming the problem.

class AnimationGraph;          // compiled, immutable, shared by characters
class CharacterParameters      // written by the game before update(); read by the character's job
{
public:
    void set(ParameterName name, float value);       ///< InvalidUsageError for an unknown name or a wrong type.
    void set(ParameterIndex index, float value) noexcept; ///< Looked up once.
    void fire(ParameterName trigger);
};
```

### 4.4 Resolvers and the policy (`gfx.animation.resolver`)

```cpp
struct FrameContext
{
    double time = 0.0;               ///< Seconds since the application's epoch.
    float delta_seconds = 0.0F;
    std::uint64_t frame = 0;
    std::uint32_t frame_in_flight = 0;
    Vector3 camera_position{};
    float projection_scale = 1.0F;   ///< Viewport height / (2 tan(fov / 2)): screen coverage from bounds.
};

struct CharacterView                 ///< What a policy may look at; no pointers into the character.
{
    CharacterHandle character{};
    float screen_coverage = 0.0F;
    float distance = 0.0F;
    bool visible = true;
    bool needs_cpu_pose = false;     ///< Active ragdoll, IK targets set, events wanted, root motion read.
    bool has_texture_playback = false;
    std::uint32_t joint_count = 0;
    std::uint32_t vertex_count = 0;
    std::uint32_t priority = 0;
};

struct ExecutionChoice
{
    JointSource joints = JointSource::CPU_EVALUATION;
    SkinningPath skinning = SkinningPath::GPU_COMPUTE;
    std::uint8_t update_interval = 1;
};

class AnimationExecutionPolicy
{
public:
    virtual ~AnimationExecutionPolicy() = default;
    [[nodiscard]] virtual auto choose_path(const CharacterView& character,
                                           const FrameContext& frame) const noexcept -> ExecutionChoice = 0;
};

class DefaultExecutionPolicy final : public AnimationExecutionPolicy { /* bands, budgets, capabilities */ };

class AnimationResolver               ///< What both resolvers share: turning chosen characters into skinning data.
{
public:
    virtual ~AnimationResolver() = default;
    virtual void resolve(std::span<const ResolveItem> characters, const FrameContext& frame) noexcept = 0;
};

class CpuAnimationResolver final : public AnimationResolver { /* graphs → poses → palettes (→ CPU skinning) */ };

class AnimationSystem
{
public:
    AnimationSystem(AnimationLibrary& library, const AnimationSystemDescription& description); ///< jobs, capacities, policy
    [[nodiscard]] auto create_character(const CharacterDescription& description) -> Character; ///< RAII; may allocate.
    void set_policy(const AnimationExecutionPolicy* policy) noexcept;      ///< Null: DefaultExecutionPolicy.
    void set_global_override(std::optional<ExecutionOverride> choice) noexcept;
    void set_ground_probe(GroundProbe* probe) noexcept;
    void attach_gpu_resolver(GpuResolverConnection& resolver);            ///< From gfx.animation.gpu.
    void detach_gpu_resolver() noexcept;                                    ///< Device lost: CPU paths only.
    void run_probes(const FrameContext& frame) noexcept;                   ///< Between physics steps.
    auto update(const FrameContext& frame) noexcept -> const AnimationFrameReport&;
    [[nodiscard]] auto events() const noexcept -> const AnimationEventQueue&;
    [[nodiscard]] auto frame_packet() const noexcept -> AnimationFramePacket; ///< For the render thread.
};

class Character // move-only; destroying it frees its block at the next update
{
public:
    [[nodiscard]] auto handle() const noexcept -> CharacterHandle;
    [[nodiscard]] auto parameters() noexcept -> CharacterParameters&;
    [[nodiscard]] auto targets() noexcept -> GameplayTargets&;
    void set_world_transform(const Transform& transform) noexcept;
    void set_motion(const CharacterMotion& motion) noexcept;
    void set_override(std::optional<ExecutionOverride> choice) noexcept;
    [[nodiscard]] auto root_motion() const noexcept -> Transform;           ///< Delta of the last update.
    [[nodiscard]] auto model_pose() const noexcept -> std::span<const AffineMatrix>;
    [[nodiscard]] auto last_choice() const noexcept -> ExecutionChoice;
};
```

### 4.5 GPU (`gfx.animation.gpu`)

```cpp
class GpuAnimationResolver final : public AnimationResolver
{
public:
    /// @throws BackendCapabilityError naming the limit when the device cannot hold the description's capacities.
    GpuAnimationResolver(Device& device, AnimationLibrary& library, const GpuAnimationResolverDescription& description);
    void resolve(std::span<const ResolveItem> characters, const FrameContext& frame) noexcept override; ///< Work list.
    template<QueueType Q> void record(Recorder<Q>& recorder, const AnimationFramePacket& packet);  ///< Morph + skin, barriers.
    [[nodiscard]] auto output_of(CharacterHandle character) const noexcept -> SkinnedOutput; ///< Bindless index, offsets, previous.
    [[nodiscard]] auto output_state() const noexcept -> ResourceState;                         ///< For a render graph.
    [[nodiscard]] auto statistics() const noexcept -> GpuAnimationStatistics;
};

auto bake_bone_texture(Device& device, Uploader& uploader, const AnimationClip& clip, const Skeleton& skeleton, const Skin& skin,
                       const BoneTextureDescription& description) -> BoneTexture;          ///< Run-time baking.
auto bake_vertex_animation_texture(Device& device, Uploader& uploader, const SkinnedMeshView& mesh, const AnimationClip& clip,
                                   const VertexAnimationTextureDescription& description) -> VertexAnimationTexture;
class TexturePlayback { /* instances {clip, start, rate, next clip, crossfade}; changed by the game, sampled by shaders */ };
```

GLSL for the application's vertex shaders:

```glsl
#include "gfx/animation/skinning.glsl"   // gfx_skin_vertex(palette, first_joint, joints, weights, position, normal, tangent)
#include "gfx/animation/bone_texture.glsl" // gfx_bone_texture_matrix(texture, clip_row, frame, joint)
#include "gfx/animation/vertex_animation.glsl"
#include "gfx/animation/morph_targets.glsl"
```

### 4.6 Import (`gfx.animation.import`)

```cpp
class ImporterPlugin
{
public:
    virtual ~ImporterPlugin() = default;
    [[nodiscard]] virtual auto name() const noexcept -> std::string_view = 0;
    [[nodiscard]] virtual auto extensions() const noexcept -> std::span<const std::string_view> = 0;
    [[nodiscard]] virtual auto probe(std::span<const std::byte> head) const noexcept -> bool = 0;
    [[nodiscard]] virtual auto import(const ImportSource& source, const ImportSettings& settings) const
        -> std::expected<ImportedScene, ImportError> = 0;
};

class ImporterRegistry { /* register_plugin(std::unique_ptr<ImporterPlugin>), find(path, head) */ };
auto import_scene(const ImporterRegistry& registry, const std::filesystem::path& path, const ImportSettings& settings)
    -> std::expected<ImportedScene, ImportError>;
auto compile_asset(const ImportedScene& scene, const AssetSettings& settings) -> std::expected<CompiledAsset, ImportError>;
auto write_animation_asset(const CompiledAsset& asset) -> std::vector<std::byte>;
```

```cmake
gfx_add_animation_assets(my_game NAME hero
    SOURCES assets/hero.glb assets/hero_stairs.fbx assets/hero_mocap.bvh
    SETTINGS assets/hero.animation.json      # events, root motion, tolerance, influences, bakes
    EMBED)                                   # module hero.animation exporting `inline constexpr std::array<std::byte, N> HERO`
```

### 4.7 IK (`gfx.animation.inverse_kinematics`)

```cpp
struct EffectorTarget
{
    Vector3 position{};
    std::optional<Quaternion> orientation{};
    float position_weight = 1.0F;
    float orientation_weight = 0.0F;
};

class InverseKinematicsSolver
{
public:
    virtual ~InverseKinematicsSolver() = default;
    /// Solves in model space; the pose's local and model transforms are both updated; limits always respected.
    virtual auto solve(const Skeleton& skeleton, PoseView pose, std::span<const EffectorTarget> targets,
                       float weight) const noexcept -> SolveResult = 0; ///< {reached, error, iterations, limited}
};

class TwoBoneSolver final : public InverseKinematicsSolver { /* TwoBoneChain{root, middle, end}, pole, bend limits, softness */ };
class FabrikSolver final : public InverseKinematicsSolver { /* chain ≤ 16, tolerance, iterations, per-joint constraints */ };
class FullBodySolver final : public InverseKinematicsSolver { /* joints ≤ 32, effectors ≤ 8, damping, stiffness, iterations */ };

class TargetProvider
{
public:
    virtual ~TargetProvider() = default;
    [[nodiscard]] virtual auto target(const TargetContext& context) const noexcept -> std::optional<EffectorTarget> = 0;
};
```

### 4.8 Adaptive movement and the pipeline (`gfx.animation.procedural`)

```cpp
class GroundProbe // the adapter: implemented over a physics world by gfx::animation_physics, or by the game's collision
{
public:
    virtual ~GroundProbe() = default;
    /// Answers @p requests into @p results (same size); noexcept, allocation-free, callable from several threads at once.
    virtual void cast(std::span<const ProbeRequest> requests, std::span<ProbeResult> results) const noexcept = 0;
};

struct CharacterMotion
{
    Vector3 velocity{};
    Vector3 acceleration{};
    bool grounded = true;
    Vector3 ground_normal{.y = 1.0F};
};

class AdaptiveMovementLayer
{
public:
    virtual ~AdaptiveMovementLayer() = default;
    virtual void gather_probes(const ProceduralContext& context, ProbeSlots& slots) const noexcept = 0;
    virtual void apply(ProceduralContext& context) const noexcept = 0; ///< Writes targets, pelvis offset, graph parameters.
};

class FootPlacement final : public AdaptiveMovementLayer { /* FootPlacementSettings */ };
class StairAdaptation final : public AdaptiveMovementLayer { /* StairSettings */ };
class SlopeAlignment final : public AdaptiveMovementLayer { /* SlopeSettings */ };
class BalanceAdjustment final : public AdaptiveMovementLayer { /* BalanceSettings */ };

class ProceduralPosePipeline
{
public:
    explicit ProceduralPosePipeline(std::span<const ProceduralStageDescription> stages); ///< Order, enable flags, weights.
    void set_enabled(ProceduralStageKind stage, bool enabled) noexcept;
    void set_weight(ProceduralStageKind stage, float weight) noexcept;
};
```

### 4.9 Ragdolls (`gfx.animation.physics`, and the blend controller in `gfx.animation.procedural`)

```cpp
struct RagdollPartDescription
{
    JointName joint{};                         ///< The body's joint; joints listed in `follows` move with it.
    std::span<const JointName> follows{};
    RagdollShape shape{};                      ///< Capsule to the child by default, box, sphere.
    float mass_fraction = 0.0F;                ///< 0: de Leva's table.
    RagdollJointKind joint_kind = RagdollJointKind::CONE_TWIST;
    JointLimitDescription limits{};            ///< Swing ellipse (cone-twist uses the larger half angle) and twist, or hinge range.
    MuscleDescription muscle{};                ///< Strength, frequency, damping ratio, impact sensitivity.
};

struct RagdollDescription
{
    std::span<const RagdollPartDescription> parts{};
    float total_mass = 75.0F;
    physics::CollisionFilter filter{};
    bool parts_collide = true;                 ///< Except joined pairs.
    RagdollTuning tuning{};                    ///< Blend times, thresholds, balance gains, recovery.
};

class RagdollBuilder
{
public:
    [[nodiscard]] static auto build(physics::PhysicsWorld& world, const RagdollDescription& description, const Skeleton& skeleton,
                                    std::span<const AffineMatrix> model_pose, const Transform& character) -> RagdollInstance;
};

class RagdollInstance // owns its bodies and joints (unique_ptrs), joints released first
{
public:
    void read_pose(std::span<AffineMatrix> model_pose, const Transform& character) const; ///< Between steps.
    void follow_animation(std::span<const AffineMatrix> model_pose, const Transform& character, float seconds); ///< Kinematic.
    void apply_hit(JointName part, Vector3 point, Vector3 impulse);
    void reset(std::span<const AffineMatrix> model_pose, const Transform& character);
};

class PassiveRagdollController { public: void activate(float blend_seconds); void deactivate(GetUpChoice clips); /* … */ };
class ActiveRagdollController  { public: void set_targets(std::span<const AffineMatrix> model_pose); void before_step(float seconds); /* … */ };

class RagdollBlendController // gfx::animation: physics-free
{
public:
    [[nodiscard]] auto state() const noexcept -> RagdollBlendState;
    void activate(float blend_seconds) noexcept;
    void deactivate(float blend_seconds) noexcept;
    void set_part_weight(std::uint32_t part, float weight) noexcept;
    void blend(const LocalPose& animated, const LocalPose& simulated, LocalPose& output) const noexcept;
};

class RagdollSystem // every ragdoll of a world: LOD, update rates, before_step() between steps
{
public:
    RagdollSystem(physics::PhysicsWorld& world, const RagdollSystemDescription& description);
    [[nodiscard]] auto create(Character& character, RigProfileHandle profile, RagdollMode mode) -> Ragdoll;
    void before_step(float seconds) noexcept;
};
```

### 4.10 Usage (application code)

```cpp
import gfx;
import gfx.physics;
import gfx.animation;
import gfx.animation.gpu;
import gfx.animation.physics;
import hero.animation;                                   // generated by gfx_add_animation_assets(... EMBED)

static_assert(gfx::animation::AnimationAssetView::parse(hero::HERO).has_value()); // the asset is valid, checked by the compiler

gfx::animation::AnimationLibrary library;
const auto hero = library.load(hero::HERO).value();
const auto rig = library.load_rig_profile("hero.rig.json").value();

gfx::animation::AnimationSystem animation{library, {.jobs = &jobs, .maximum_characters = 1024}};
gfx::animation::GpuAnimationResolver gpu{device, library, {.frames_in_flight = 2, .maximum_skinned_vertices = 4'000'000}};
animation.attach_gpu_resolver(gpu);
gfx::animation::PhysicsGroundProbe ground{world, {.engine = gfx::physics::QueryEngine::ABSTRACTION}};
animation.set_ground_probe(&ground);
gfx::animation::RagdollSystem ragdolls{world, {}};

auto character = animation.create_character({
    .skeleton = hero.skeleton, .graph = locomotion_graph, .meshes = hero.meshes, .rig = rig,
    .clips = {{"idle"_clip_slot, hero.clip("idle")}, {"walk"_clip_slot, hero.clip("walk")}, {"run"_clip_slot, hero.clip("run")}},
});
auto ragdoll = ragdolls.create(character, rig, gfx::animation::RagdollMode::ACTIVE);

while (running)                                           // one frame; the world steps on its own thread
{
    world.wait_step();
    animation.run_probes(frame);                          // feet against the world, between steps
    ragdolls.before_step(STEP);                           // muscles: states read, torques recorded
    world.begin_step(STEP);
    character.parameters().set("speed"_parameter, speed);
    animation.update(frame);                              // graphs, IK, feet, balance, ragdoll blend, palettes (jobs)
    for (const auto& event : animation.events().events()) { /* footsteps, sounds */ }
    render_thread.publish(animation.frame_packet());      // the render thread records gpu.record(recorder, packet), then draws
}
```

### 4.11 Names of the prompts and the names proposed

| Prompts | Proposed | Why |
|---|---|---|
| `AnimationClip`, `Skeleton`, `SkeletonPose`, `SkinningData` | `AnimationClip`, `Skeleton`, `LocalPose` + `ModelPose` (`PoseView`), `SkinnedMesh` + palettes | a pose has two spaces with different layouts |
| `ICPUAnimationResolver`, `IGPUAnimationResolver`, `IAnimationResolver` | `CpuAnimationResolver`, `GpuAnimationResolver`, `AnimationResolver` | no `I` prefix; the project writes `Gpu`/`Cpu` in type names (`GpuTimer`) |
| `IAnimationExecutionPolicy::ChoosePath` | `AnimationExecutionPolicy::choose_path` | snake_case |
| `AnimationEventQueue` | `AnimationEventQueue` | — |
| `IIKSolver`, `TwoBoneIKSolver`, `FABRIKIKSolver`, `FullBodyIKSolver` | `InverseKinematicsSolver`, `TwoBoneSolver`, `FabrikSolver`, `FullBodySolver` (module `gfx.animation.inverse_kinematics`) | full words; the module names the domain |
| `IIKTargetProvider` | `TargetProvider` | — |
| `IAdaptiveMovementLayer`, `FootPlacement`, `StairAdaptation`, `SlopeAlignment`, `BalanceAdjustment` | `AdaptiveMovementLayer` + the same four | — |
| `ProceduralPosePipeline` | `ProceduralPosePipeline` | — |
| `RagdollDesc`, `RagdollInstance`, `RagdollBuilder` | `RagdollDescription`, `RagdollInstance`, `RagdollBuilder` | no abbreviations |
| `IPassiveRagdollController`, `IActiveRagdollController` | `PassiveRagdollController`, `ActiveRagdollController` (concrete; the physics interface is the abstraction) | — |
| `RagdollBlendController` (`Animation`, `BlendingToRagdoll`, `Ragdoll`, `BlendingToAnimation`) | `RagdollBlendController`, `RagdollBlendState::ANIMATION`, `BLENDING_TO_RAGDOLL`, `RAGDOLL`, `BLENDING_TO_ANIMATION` | enumerators in SCREAMING_SNAKE_CASE |
| `IRagdollPhysicsAdapter` | none: `gfx::physics::PhysicsWorld` is already the abstraction over Box3D, the reference backend and the GPU backend; the narrow adapters are `GroundProbe` and `CollisionCheck` (Q7) | — |

---

## 5. Integration

### 5.1 Graphics

Buffers, images, samplers, compute pipelines and `Recorder<Q>` as built; bindless indices for palettes, outputs and
textures; `TransientBufferAllocator` for per-frame regions, `Uploader` for static data, `FrameTimeline` for reuse;
`gfx_add_shaders()` builds the passes and gives their reflected layouts (checked at pipeline creation); pipelines may share
a `PipelineCache`. Capabilities checked at creation: storage buffer range for the vertex pool, 2D texture size and array
layers for baked textures, `SHADER_FLOAT16` for half-float bakes (optional). Device loss: §2.7.

### 5.2 Physics

`PhysicsGroundProbe : GroundProbe` turns probes into `ray_cast` / `shape_cast` (sphere, capsule shapes made once) with
`QueryOptions{filter, engine}`; `STEP_IN_PROGRESS` answers count as unanswered (frame-report flag), never block.
`PhysicsCollisionCheck : CollisionCheck` uses `gfx.physics.narrow_phase` distances between limb capsules. Ragdolls use
`create_rigid_body`, `add_collider`, `create_joint` (`ConeTwistJointDescription`, `HingeJointDescription`), `state()`,
`apply_torque`, `apply_linear_impulse_at`, `move_kinematic`, `set_kind`, `set_angular_velocity`, `contacts_of`, contact
events with `user_data`. Tests run on **every backend** (Box3D, reference, GPU XPBD per GPU) as the physics conformance
suite does; refusals are expected per backend (six-DOF on Box3D).

### 5.3 Job system

`for_each_range(jobs, characters, minimum range, …)` over the scheduler moved to core (Q6); the physics world and the
animation system can share one `ThreadJobScheduler`.

### 5.4 Profiler

`PROFILE_SCOPE` / `PROFILE_COUNTER` with category `GFX_PROFILE_CATEGORY` "animation"; GPU scopes on a `GpuTimer` (from
`gfx::profiler_graphics`, linked by `gfx::animation_gpu` only); all compiled out when `GFX_PROFILER` is OFF.

### 5.5 Platform and UI (examples only)

The sample (A10) uses the platform library (window, input actions), the UI library (panel: policy overrides, counts, timings,
ragdoll states) and the profiler; the libraries themselves do not.

### 5.6 Build

Options of §2.1; dependencies through `GfxDependencies.cmake` (`gfx_require_cgltf()`, `gfx_require_ufbx()`: URL + SHA-256,
static, private to `gfx::animation_import`); `gfx_require_decoupled()` and the import scan for each target;
THIRD_PARTY_LICENSES.md updated; presets unchanged (a `coverage` preset per Q17).

---

## 6. Performance

### 6.1 Budgets and how they are measured (Q12)

| Budget (prompts) | Measured as |
|---|---|
| CPU animation < 2 ms, 500 characters (1) | `update()` wall time, 500 characters × 100 joints, a locomotion graph of 3 sampled clips + 1 additive layer, palettes written; job scheduler on **6 threads** (the "mid-range" stand-in), also reported on 1 and 32 |
| CPU resolver < 1 ms, 100 characters × 100 joints (2) | the same, 100 characters, 6 threads |
| GPU skinning < 0.5 ms (1) | GPU timestamps of the skinning pass: 500 characters × 5 000 vertices × 4 influences on the RTX 5060 (Intel reported, not gated) |
| GPU resolver < 0.2 ms, 500 × 100 joints (2) | the resolver's GPU work besides vertex skinning: palette reads, texture-playback evaluation, work-list setup; plus its CPU-side record time reported |
| IK + adaptive < 1.5 ms, 100 characters (3) | `run_probes()` + the procedural stages inside `update()`: 2 feet (two-bone + placement + slopes + stairs), balance, 20 % of the characters with full-body IK; 6 threads |
| Active ragdolls < 1 ms, 50 (1, 4) | `RagdollSystem::before_step()` with 50 active ragdolls of 15 parts, excluding the physics step; 1 thread |
| No per-frame allocation (1, 2, 5) | global `operator new` counted over 60 frames after warm-up (as the UI, Vulkan and GPU-physics allocation tests) |

### 6.2 Cost model (estimates to be replaced by measurements phase by phase)

| Stage | Per unit (one thread) | Total | Notes |
|---|---|---|---|
| Sampling (quantized, 100 joints × 3 clips) | 2–4 µs | 500 chars: 1–2 ms single | SoA SIMD, cursors O(1) |
| Blending + additive | ~1 µs | 0.5 ms | |
| Local→model + palettes (100 joints) | ~1 µs | 0.5 ms | written into mapped memory |
| Graph logic | ~0.5 µs | 0.25 ms | |
| **CPU total, 500 characters** | **≈ 5–7 µs** | **≈ 3 ms on 1 thread → ≈ 0.6 ms on 6** | budget 2 ms |
| GPU skinning (RTX 5060, ~380 GB/s) | ~52 bytes per vertex (28 in, 20 out, palettes cached) | 2.5 M vertices ≈ 130 MB ≈ **0.35–0.45 ms** | memory-bound; Intel UHD ≈ 5× slower |
| Two-bone IK + feet + balance | ~2–3 µs (4 probes ~1 µs each with the abstraction's queries) | 100 chars ≈ 0.3 ms | probes cached across frames |
| Full-body IK (≤ 32 joints, ≤ 5 effectors, 8 iterations) | ~30–60 µs | 20 chars ≈ 1 ms single → ≈ 0.2 ms on 6 | the budget's risk (§8) |
| Active ragdoll controller (15 parts) | ~3–5 µs (state reads ~60 ns, torques ~2 × 30 ns, PD ~50 ns per part, balance ~1 µs) | 50 ≈ 0.25 ms | edits recorded under the world's mutex |

### 6.3 Memory

Per character ≈ 30–60 KB (pose buffers for the graph's depth, cursors, model matrices, palettes, probes, events) allocated
at creation from size-class pools; clips ≈ 6–10 bytes per key after quantization; GPU: static streams (32–40 bytes per
vertex), two output copies (40 bytes per vertex), per-frame palettes (500 × 100 × 48 bytes = 2.4 MB per frame in flight);
bone textures 3 × 16 bytes × joints × frames (RGBA32F; half with RGBA16F).

### 6.4 LOD and culling

Evaluation: graph branches under ε skipped; update interval by distance; `PREVIOUS_POSE` and `SKIPPED` for far and culled
characters; texture playback for crowds. IK and adaptive layers: per-layer distance limits (feet beyond 30 m off, full-body
beyond 10 m off), probes reused. Ragdolls: §2.12 LOD. GPU: one dispatch whatever the count; culled characters are not in the
work list.

---

## 7. Testing

- **Unit (CPU)**: sampling against a double-precision reference (every interpolation, quantized and exact modes, loops,
  reverse play, seeks); blending, masks, additive; local→model with non-uniform scale against glTF's matrix definition;
  root motion over loop wraps; events (wraps, reverse, weights, overflow); graph checks (consteval failures as
  compile-failure tests), state machines, crossfade and inertialization continuity, sync groups; the policy (bands,
  budgets, overrides, fallbacks); IK invariants on random targets (limits respected, reach when reachable, the pole side,
  FABRIK convergence, full-body effector errors, stiffness toward the authored pose); adaptive layers on a fake
  `GroundProbe` (stairs, slopes, steps, gaps); the ragdoll blend controller's states and continuity.
- **Format and import**: write/parse round trips, every corruption check (truncation, wrong offsets, counts, versions),
  constexpr parse of an embedded asset; importers on **synthetic assets generated by the tests** (glTF + bin, ASCII FBX,
  BVH, OBJ) with known answers (256 joints, 8 influences, several skins, sparse accessors, morph targets, cubic keys, every
  BVH channel order), plus pinned Khronos sample models (Q16); a test importer plugin.
- **GPU**: CPU skinning = GPU compute skinning = vertex-path skinning (read back) on both GPUs with validation layers, 4 and 8
  influences, morphs; bone/VAT/morph textures sampled on the GPU against the CPU evaluation within the format's precision;
  texture-playback characters; capability refusals and device-loss fallback on the fake device.
- **Physics integration**: feet on stairs, slopes and steps made of physics colliders; ragdoll construction (bodies, joints,
  limits, filters as profiled); passive activation continuity, rest, get-up; active ragdoll holding a pose under gravity
  (angle errors bounded), a push recovered by stepping, the hit–stagger–recover scenario, stability under random hits and
  resets — **on every physics backend and GPU**, refusals expected per backend.
- **Allocation tests**: update, probes, IK, controllers, palette writing and GPU recording: 0 allocations in 60 frames after
  warm-up.
- **Determinism**: identical bits across runs and across 1, 6 and 32 threads; GPU runs repeated.
- **Fuzzing** (Q17): each importer and `AnimationAssetView::parse` under a deterministic mutation fuzzer (seed corpus = the
  synthetic assets; bit flips, splices, length changes, numeric extremes) in a build with libstdc++ assertions; CTest label
  `fuzz` with short runs in the suites and long campaigns on demand.
- **Coverage**: the `coverage` preset and a report per library (Q17).
- **Benchmarks**: `gfx_animation_benchmark` from A1 on, scenes added per phase, baselines and the 5 % gate of the physics
  benchmark (A10).
- Each mechanism's test is checked to fail with the mechanism broken (as in the physics phases).

---

## 8. Risks

1. **Full-body IK cost**: a Jacobian solve per character per frame is the most expensive stage; the budget assumes it on a
   fifth of the characters, with the rest on two-bone IK. Mitigation: fewer joints and iterations by LOD, measured in A6.
2. **Muscle stability**: torques are explicit and act one step late; stiff gains at 60 Hz can oscillate. Mitigation: stable
   PD, clamps, the world's substeps, angular speed limits, the reset path; hinge motors (implicit in the solver) measured as
   an alternative (Q9).
3. **Joint model limits**: cone-twist cones are circular (a shoulder's elliptical range is approximated by its larger half
   angle, IK keeps the ellipse); six-DOF unavailable on Box3D; no orientation drives. Changing physics is out of scope
   (prompt 4).
4. **Asynchronous physics**: probes and ragdolls between steps add a phase to the frame's critical path, and one frame of
   latency (predicted feet, one-step-late torques).
5. **Budgets on other hardware**: the "mid-range CPU" is emulated by thread count; Intel UHD skinning will miss 0.5 ms for
   2.5 M vertices (reported, not gated).
6. **Importer robustness**: FBX files vary widely; without sanitizers, fuzzing finds crashes and assertion failures, not
   silent out-of-bounds reads. Mitigation: every reader bounds-checked, ufbx's own hardening, libstdc++ assertions.
7. **GCC 16 module defects**: handles across modules (defects 10, 13, 16) — explicit instantiations, lookups in
   implementation units, as elsewhere.
8. **Assets**: a humanoid with locomotion, stairs and get-up clips under a license the repository can fetch (Q16).
9. **CPU = GPU bit for bit**: reachable for linear blend skinning (multiply-adds only) if the driver honours `precise`;
   otherwise a measured tolerance.
10. **Scope**: twelve phases; the graph (sync markers, inertialization) and active ragdolls can grow — each phase's
    content is fixed when it starts, extras go to follow-ups.
11. **"Euphoria-like" is subjective**: acceptance is defined by measurable scenarios (stays standing under a 40 N·s push to
    the chest; takes at least one step; recovers within 2 s; falls past a threshold and gets up), fixed in A9.
12. **Edits per step**: two torques per part per step through the world's edit log — checked allocation-free and cheap in A9.

---

## 9. Open Questions

Each has a recommendation; "as recommended" answers them all.

**Answers (2026-11-17)**: "as recommended" — every question below as recommended.

1. **Plan**: phases A0–A11 (§10) in order, each built, tested in Debug and Release on both GPUs, reported and validated?
   *Recommended: yes.*
2. **Form and names**: C++23 modules, the project's conventions and the names of §4.11 instead of the prompts' (`I` prefixes,
   PascalCase methods, `Desc`)? *Recommended: yes.*
3. **Own runtime**: formats, sampling, blending, graph, IK and skinning written here, rather than wrapping ozz-animation
   (MIT; SoA sampling and blending jobs) or ACL (MIT; compression)? Reasons: allocation-free blocks, compile-time-verified
   assets, a CPU reference that matches the GPU shaders operation for operation, one format for CPU, GPU and textures;
   ozz's layout and ACL's error metric are followed. *Recommended: own runtime.*
4. **Importers**: cgltf (glTF 2.0), ufbx (FBX + OBJ), an own BVH reader, fetched and pinned (tag + SHA-256), private to
   `gfx::animation_import`; fastgltf (needs simdjson) and assimp (MSYS2) not used? *Recommended: yes (approves the two
   downloads).*
5. **Asset pipeline**: import at build time (tool + `gfx_add_animation_assets()`, embedded or files); the runtime reads only
   `.gfxanim`, in place, verified (at compile time when embedded); the importer at run time only in tools and Debug hot
   reload; another major version refused, no migration (assets are rebuilt)? *Recommended: yes.*
6. **Core additions**: the job scheduler moved from `gfx.physics.tasks` to **`gfx.core.jobs`** (`JobScheduler`,
   `InlineJobScheduler`, `ThreadJobScheduler`, `for_each_range`; physics keeps `TaskScheduler` and the others as aliases, so
   its code and API do not change), and `xxhash64` moved from `gfx.ui.atlas_format` to `gfx.core.hash`? Alternative: the
   animation library defines its own scheduler interface and the application bridges both. *Recommended: move both to core.*
7. **Physics boundary**: `gfx::animation` physics-free; probes and IK collision checks through the `GroundProbe` and
   `CollisionCheck` adapters; ragdolls in `gfx::animation_physics` on the physics interface directly (no
   `RagdollPhysicsAdapter`: the physics interface already abstracts three backends)? *Recommended: yes.*
8. **Character controller**: none exists; `CharacterMotion` filled by the application, the sample's kinematic capsule
   controller as example code? (A physics character controller would be its own request.) *Recommended: yes.*
9. **Muscles**: stable-PD torques on child and parent through `apply_torque()`, portable to every backend, no physics change;
   hinge motors measured as an alternative in A9? *Recommended: yes.*
10. **Pipeline order**: default evaluation → root motion → adaptive movement (targets, pelvis) → IK → ragdoll blend →
    palettes, every stage reorderable and switchable (the prompts' literal order puts IK before the stage that makes its
    targets)? *Recommended: yes.*
11. **Probes and asynchronous physics**: probes between steps from predicted feet, a ground plane per foot for the current
    pose, the `ABSTRACTION` query engine by default (the GPU backend's own queries cost ~0.14 ms each)? *Recommended: yes.*
12. **Budgets**: as §6.1 — CPU budgets on 6 threads (also reported on 1 and all), GPU skinning for 500 characters × 5 000
    vertices × 4 influences on the RTX 5060 (Intel reported, not gated), prompt 2's 0.2 ms as the resolver's GPU work
    besides vertex skinning? Or give the vertex counts and thread count you have in mind. *Recommended: as §6.1.*
13. **Execution choice**: joint source × skinning path × update interval per character per frame, the vertex path with a
    storage-buffer and a bone-texture variant (§2.7)? *Recommended: yes.*
14. **Graphs**: written in C++ (consteval-checked when constant, checked at run time otherwise), crossfade and
    inertialization, sync groups; tuning in JSON `RigProfile`s; JSON graph files only if you want them later?
    *Recommended: yes.*
15. **Logging**: a small **`gfx.core.log`** (severity, `LogSink` interface, records formatted into a bounded ring without
    allocation, a stderr sink in Debug), used by the animation libraries only for now; or no text log: frame reports and
    profiler counters only? *Recommended: the small core log.*
16. **Test and sample assets**: synthetic assets generated by the tests (glTF, ASCII FBX, BVH, OBJ) for unit and integration
    tests; Khronos glTF sample models fetched at a pinned commit for import tests (licenses CC0/CC-BY 4.0 recorded); for the
    sample until A9 a generated mannequin with procedural clips; in A10 a CC0 humanoid with locomotion, stair and get-up
    clips chosen with you and fetched pinned; binary FBX files only if you have a source you can share? *Recommended: yes.*
17. **Fuzzing and coverage**: an own deterministic mutation fuzzer under CTest (label `fuzz`, libstdc++ assertions), since
    MinGW GCC has neither libFuzzer nor sanitizers; coverage by a `coverage` preset (`--coverage`) and a stdlib Python
    summary of `gcov --json-format` (no gcovr download)? *Recommended: yes.*
18. **Hot reload**: Debug builds only, for assets and `RigProfile` tuning (as shaders); Release loads what was built?
    *Recommended: yes.*
19. **Compression**: quantized keys (rotations 48 bits, 16-bit ranges, 16-bit times), skeleton-aware keyframe reduction
    (default 0.1 mm at 1 m), an exact float mode, normalized lerp with inserted keys standing in for slerp?
    *Recommended: yes.*
20. **Determinism**: CPU results bit-identical across runs and thread counts on one build; GPU skinning equal to the CPU's bit
    for bit as the goal (`precise`, same order), a measured tolerance where a driver prevents it; physics-coupled behavior as
    deterministic as the backend? *Recommended: yes.*
21. **Out of scope for now**: retargeting between skeletons, dual-quaternion skinning, motion matching, authoring tools,
    commercial importers themselves (only the plugin interface and a test plugin)? *Recommended: yes; each later on request.*
22. **GPU recording**: the resolver records into the application's command buffer (graphics or compute recorder), reports its
    outputs' states for a render graph and never submits (as `UiRenderer::prepare()`)? *Recommended: yes.*

---

## 10. Plan

Each phase is built, tested in Debug and Release on both GPUs (NVIDIA and Intel) where it touches the GPU, measured against
its budgets where it has one, reported and validated before the next. The user commits.

| Phase | Content | Checked by |
|---|---|---|
| **A0 Foundations** | targets, options, decoupling checks; enums, handles, errors; core additions (jobs, hash, log per Q6/Q15); `JointTransform`, `AffineMatrix`, SoA kernels on SIMDe; `Skeleton`, poses, masks; the `.gfxanim` container (layout, writer, constexpr parse) and docs/animation-format.md; allocation-test harness | unit tests, format round trips and corruption checks, decoupling CTests, physics suites unchanged after the scheduler move |
| **A1 CPU sampling and blending** | clips (tracks, quantization, exact mode), cursors, STEP/LINEAR/CUBIC_SPLINE, blending (masks, additive), local→model, palettes, CPU skinning with morphs, root motion, events, `AnimationEventQueue`; `gfx_animation_benchmark` started | double-precision reference, allocation test, first measurements (100/500 characters) |
| **A2 Import** | `ImportedScene`, glTF (cgltf), FBX/OBJ (ufbx), BVH and more (assimp, as built), plugin registry + test plugin, compiler (ordering, influences, morph CSR, reduction, root motion, settings JSON), `gfx_animation_importer`, `gfx_add_animation_assets()` with EMBED + `static_assert`, the fuzzer | synthetic assets with known answers, pinned Khronos models, fuzz runs |
| **A3 Graph and CPU resolver** | graph descriptions + consteval checks, every node, state machines (crossfade, inertialization), sync groups, parameters, events filtering, root-motion blending; `Character`, `AnimationSystem`, `CpuAnimationResolver`, the policy (CPU paths), jobs, frame reports | graph tests, compile-failure tests, determinism across thread counts, budgets 1 ms / 100 and 2 ms / 500 |
| **A4 GPU resolver** | `GpuAnimationResolver`: mesh upload, per-frame palettes, fused morph + skinning compute (4/8 influences), vertex-shader includes (buffer and bone-texture variants), outputs and states, hybrid switching, capability and device-loss fallbacks | CPU = GPU on both GPUs with validation, fallback tests on the fake device, budget 0.5 ms, allocation test |
| **A5 Texture animation** | bone matrix textures, VAT, morph-target textures (build-time and run-time bakes), texture-playback characters, switching CPU ↔ texture | textures sampled on the GPU against CPU evaluation, a 10 000-instance crowd measured, budget 0.2 ms |
| **A6 IK** | two-bone, FABRIK, full-body (damped least squares), swing-twist and hinge limits, soft IK, target providers, weights and easing, `CollisionCheck`, debug lines | invariants on random targets, convergence, cost per solve |
| **A7 Adaptive movement** | `ProceduralPosePipeline`, `GroundProbe` + `PhysicsGroundProbe`, probe batching and cache, foot placement, slopes, stairs, balance (capture point), `CharacterMotion` | fake ground and real worlds on every physics backend (stairs, slopes, steps), budget 1.5 ms / 100, allocation test |
| **A8 Ragdolls** | ragdoll parts in `RigProfile`, `RagdollBuilder`, `RagdollInstance`, kinematic following, passive controller, `RagdollBlendController`, hits, get-up, filters, refusals substituted | construction and continuity on every backend, rest and get-up |
| **A9 Active ragdolls** | stable-PD muscles, balance and stepping, impact weakening and recovery, stability guards and reset, LOD and update rates, `RagdollSystem`; the hit–stagger–recover scenario | scenario checks on every backend, random-hit stability, budget 1 ms / 50, allocation test |
| **A10 Sample and benchmark** | `examples/animation`: a crowd on stairs and slopes, paths and LOD shown, projectiles, ragdolls, a UI panel, a scripted CTest run, launch.json entries; `gfx_animation_benchmark` with every budget, baselines and the gate; the stress scene | every budget reported against its target, the scripted run |
| **A11 Hardening and documentation** | hot reload (assets, tuning), logging and telemetry, coverage report, long fuzz campaigns, README section, architecture.md section with diagrams, integration guide, active-ragdoll tuning guide, production checklist and known limitations, **the validation report** (prompt 5's format) | coverage numbers, snippets compiled, diagrams rendered, the report |

### A0 as built (2026-11-17)

**Core additions** (Q6, Q15):

- **`gfx.core.jobs`** (source/core/jobs.cppm/.cpp): `JobScheduler` (`parallel_for`, `concurrency`, `start`/`finish`
  with `JobTicket`), `InlineJobScheduler`, `ThreadJobScheduler(threads, WorkerStartFunction)`, `for_each_range()` — the
  physics library's schedulers moved unchanged in behavior. `gfx.physics.tasks` now `export import`s it and keeps its names
  as aliases (`TaskScheduler = JobScheduler`, `TaskFunction`, `StartedTask`, `TaskTicket`, `InlineTaskScheduler`,
  `using gfx::for_each_range`); its `ThreadTaskScheduler` is core's pool with a start hook naming the workers "physics task
  N" in profiler traces (core cannot import the profiler). No other physics source changed.
- **`gfx.core.binary`** (source/core/binary.cppm): `StoredValue`, `load_little_endian`, `store_little_endian` (8 to 64-bit
  integers, signed too, floats), `align_up`, and `xxhash64` moved from `gfx.ui.atlas_format`, which re-exports it
  (`using gfx::xxhash64;`: the UI's code and tests unchanged).
- **`gfx.core.log`** (source/core/log.cppm/.cpp): `LogSeverity` {VERBOSE, INFORMATION, WARNING, CRITICAL} and the constants
  `LOG_MESSAGE_CAPACITY` (480) and `DEFAULT_LOG_SEVERITY` (WARNING) in core's enums.cppm; `LogRecord`, `LogSink`,
  `StandardErrorLogSink` (the default), `MemoryLogSink` (a ring of fixed slots: writes allocate nothing), `set_log_sink`,
  `log_sink`, `set_log_severity`, `log_severity`, `log_enabled`, `write_log`, `complete_characters()` and the template
  `log_message(severity, origin, format, arguments...)` formatting into a stack buffer with `std::format_to_n` (a cut
  never splits a UTF-8 character).

**The runtime** (`gfx::animation`, source/animation/, option `GFX_BUILD_ANIMATION` ON; links gfx::core and gfx::profiler,
SIMDe privately; `gfx_require_decoupled` forbids graphics, platform, UI and physics):

- `gfx.animation.enums`: `AnimationSubsystem` (BACKEND_LIBRARY "gfx::animation"), `AnimationAssetSection` (NAMES = 0,
  SKELETONS = 1, stored values), `AssetVerification`, `AssetProblem` (13); constants `MAXIMUM_JOINTS` 256,
  `NO_PARENT_JOINT`, `SOA_JOINTS` 4, `ROTATION_LENGTH_TOLERANCE` 10⁻³, `ANIMATION_ASSET_MAGIC` "GFXANIMA", version 1.0,
  endianness tag, alignment 16, header size 64.
- `gfx.animation.handles`: 7 handle kinds (Skeleton, AnimationClip, Skin, SkinnedMesh, AnimationGraph, Character,
  RigProfile) and 5 identifier kinds (`JointName`, `ParameterName`, `ClipSlotName`, `EventName`, `CurveName`) with literals
  `_joint`, `_parameter`, `_clip_slot`, `_event`, `_curve`; every handle and identifier explicitly instantiated at the end
  of the module (§6 defect 13).
- `gfx.animation.errors`: `AnimationError` (subsystem, operation, every problem, suggestion: "the description has N
  problems:" then one indented line each) and `throw_unsupported()` → core `BackendCapabilityError`.
- `gfx.animation.runtime`: `:transform` — `JointIndex`, `JointTransform` (TRS, 48 bytes), `AffineMatrix` (3 rows, 48
  bytes, the palette layout), `SoaJointTransform` (ten lanes of four, 160 bytes), constexpr `to_affine`, `multiply`,
  `transform_point/vector`, `translation_of`, `determinant`, `inverse`, `to_matrix4`, `is_finite`,
  `is_valid_joint_transform`, `soa_group_count`, `soa_joint`/`set_soa_joint`; `:skeleton` — `JointDescription`,
  `JointNameRecord`, `NameTable`, `SkeletonView` (spans; `find_joint` by identifier or text, `is_ancestor`, `hash`),
  `skeleton_hash()` (FNV-1a 64), `Skeleton` (checks a description and reports **every** problem at once; all its data in
  vectors so views survive a move; copy from a view); `:pose` — `LocalPoseBuffer`, `pose_joint`/`set_pose_joint`,
  `copy_rest_pose`, `local_to_model()` and `JointMask` (fixed 256 weights; `from_joints` with descendants). Per-frame
  functions are noexcept; a broken precondition (spans too small) logs a CRITICAL record and terminates.
- SIMD kernels (runtime/pose_kernels.hpp/.cpp, plain TU on SIMDe): `compose_matrices` (four joints per iteration, 4×4
  transposes) and `multiply_hierarchy`; each operation the constexpr reference's, in its order — **the kernels give the
  constexpr functions' bits** (tested for 1 to 13 joints; the test fails when the diagonal's formula is reordered: checked).
- `gfx.animation.format` (docs/animation-format.md, new): `asset_layout` (Header, SectionEntry, Names, Skeletons,
  SkeletonRecord, JointNameEntry), `AssetHeader`, `AssetSection`, `AssetReadError` + `describe_asset_error()`,
  **`AnimationAssetView::parse()` constexpr** (header, alignment in memory at run time, table, checksums, duplicates,
  NAMES bounds, every skeleton check of the format document), run-time `name()`, `skeleton()` (typed spans in place),
  `find_skeleton()`; `AnimationAssetWriter` (deduplicated names, skeletons, write()).
- `gfx.animation` umbrella (re-exports gfx.core, gfx.core.math, gfx.core.jobs, gfx.core.log and the above).

**Tests**: gfx_animation_tests (18: foundations 4, skeletons 4, poses 5, format 5 — a blob written by hand from the layout
in a constant expression parses under `static_assert` and equals the writer's output byte for byte; 25 kinds of damage
each found and named), gfx_animation_allocation_tests (1: 60 frames of parse, in-place skeleton, rest pose, two
local_to_model, masks and lookups: 0 allocations), `AnimationDecoupling.RuntimeImportsOnlyCoreAndAnimation`;
gfx_core_tests + JobSchedulerTest (3), BinaryTest (2), LogTest (5), LogDefaultsTest (1). launch.json lists both new
executables.

**Deviations** (for validation):

1. **Only the runtime target exists**: `gfx::animation_import`, `gfx::animation_gpu` and `gfx::animation_physics` are created
   by the phases that give them content (A2, A4, A7), and `GFX_BUILD_ANIMATION_IMPORT` with A2, rather than empty targets
   now.
2. **`gfx.core.binary`** instead of `gfx.core.hash`: xxHash64 needs little-endian loads, which the animation format uses
   too, so both live in one module. The UI's own `atlas_layout::load/store` were left as they are.
3. **The container writer is in the runtime** (`gfx.animation.format`), not in the import target: the tests need it now and
   the importers' compiler will call it.
4. **Physics' `ThreadTaskScheduler` stays a class** (derived from `ThreadJobScheduler`) to keep its worker names in traces;
   the other physics names are aliases.
5. **Log defaults**: WARNING and above in every build, to standard error (the design said "everything in Debug": test and
   example output would fill with chatter); the entry point is `log_message()` (`log` is `std::log`'s name).
6. **Skeleton hash is FNV-1a 64**, computed value by value (constexpr, allocation-free in `parse()`), rather than xxHash64
   over a serialized buffer.

**Found on the way**: libstdc++ 16's `std::start_lifetime_as_array<const T>` does not compile (its `asm` writes the
storage); `start_lifetime_as_array<T>(const void*, n)` does. A local `constexpr` named in a lambda must be `static
constexpr` (known gotcha, met again in a test).

### A1 as built (2026-11-17)

**Core**: `Identifier::from_value(std::uint32_t)` (an identifier from a stored hash: events and assets keep hashes).

**Enumerations** (gfx.animation.enums): `Interpolation` {STEP, LINEAR, CUBIC_SPLINE}, `LoopMode` {ONCE, LOOP}, `RootMotionMode`
{NONE, TRANSLATION, TRANSLATION_AND_YAW, FULL}, `LayerBlendMode` {OVERRIDE, ADDITIVE}, `TrackTarget` {TRANSLATION, ROTATION,
SCALE, MORPH_WEIGHT, CURVE, ROOT_TRANSLATION, ROOT_ROTATION}, `KeyEncoding` {EXACT, QUANTIZED}, `ClipFlag` (bitmask: ADDITIVE);
constants `NO_TRACK`, `MAXIMUM_SKIN_INFLUENCES` 8, `BLEND_WEIGHT_EPSILON` 10⁻⁵.

**Runtime partitions** (gfx.animation.runtime):

- `:clip` — stored records read in place (`ClipTrack` 24 bytes, `TrackRange` 24, `ClipEventRecord` 16, `CurveRecord` 8),
  constexpr quantization (`quantize_signed/unit`, smallest-three `quantize_rotation`/`dequantize_rotation` in four words),
  `ClipView` (parts as spans; events, curves, root-motion track indices), `ClipTrackDescription`, `ClipEventDescription`,
  `ClipDescription`, **`AnimationClip`** (every problem at once; rotations normalized; root motion extracted per mode so that
  **M(t) ∘ J′(t) = J(t) at every key** — the root's translation and rotation keys merged on the union of their times; joint
  tracks first by joint, then morph weights, curves, root motion; STEP and LINEAR joint tracks of two keys or more quantized
  when asked, cubic and single keys exact; copy from a view), `make_additive_clip()` (keys and tangents mapped to deltas: the
  maps are linear in the key), `ClipTime` + `advance_time()` (wraps counted, ONCE clamps), `sample_clip()` (per-track cursor:
  the same key, the next one, or a binary search — **the same bits whatever the order of the times**), `sample_morph_weights()`,
  `sample_curve()`, `sample_root_motion()`, `root_motion_delta()` (M(from)⁻¹ ∘ M(to), composed across wraps both ways).
- `:blending` — `BlendLayer`, constexpr `additive_delta()`/`apply_additive()`, `blend_poses()` (override layers averaged with
  rotations aligned to the running sum, uncovered joints at rest, additive layers in order, masks per joint; the output may be
  a layer).
- `:events` — `FiredEvent`, `AnimationEventQueue` (fixed capacity, drops counted), `collect_events()` (forward [from, to) per
  segment across wraps, a ONCE clip's end included; backward (to, from] downward).
- `:skinning` — constexpr octahedral directions (`encode/decode_direction`: 2 × 16 bits) and tangents (`encode/decode_tangent`:
  x 16 bits, y 15, handedness in the top bit), `SkinJoint`, `SkinView`, `Skin`, `skinning_matrices()`, `MorphDelta` (40 bytes),
  `SkinnedVertex` (20 bytes: position + two encoded directions, the GPU output layout), `SkinnedMeshView`, `SkinnedMesh`
  (streams encoded; weights quantized to sum exactly 65535; morph targets compiled to per-vertex lists without zero deltas),
  `quantize_weights()`, `skin_vertices()` (morph deltas in list order, then linear blend skinning in influence order with
  weight = word × (1 / 65535): the order the GPU shader will follow).

**Benchmark**: `gfx_animation_benchmark` (benchmarks/animation, `--characters`, `--threads`, `--frames`, `--warm-up`,
`--vertices`; CTest `AnimationBenchmark.Smoke`, label example): characters of 100 joints sampling three quantized clips of
every joint, two override layers and an additive one masked to the upper body, model space and a palette. **Release, this
machine: 100 characters 1.24 ms on 1 thread, 0.27 ms on 6, 0.23 ms on 32; 500 characters 6.1 / 1.23 / 0.63 ms** — within
prompt 2's 1 ms / 100 and prompt 1's 2 ms / 500 on 6 threads before the graph's own cost (A3). About 12 µs per character on
one thread (the estimate was 5–7: sampling and blending are scalar so far; SIMD sampling is an A10 option if the graph's cost
needs room).

**Tests**: gfx_animation_tests + 23 (ClipTest 9: every interpolation against a double-precision evaluation, quantized keys
within 2/65535 and 10⁻⁴ rad, cursors in any order, morph weights and curves, every problem at once, wraps, root motion
rebuilt for the three modes on a root 0.3 m off the axis, deltas composed across wraps, additive clips; BlendTest 4;
SkinningTest 6; EventTest 3), gfx_animation_allocation_tests + 1 (60 frames of a whole character: 0 allocations),
`AnimationBenchmark.Smoke`. Mutation checked: without the shorter-way flip of LINEAR rotations two clip tests fail.

**Deviations** (taken as accepted):

1. **Key times are floats** (the design said 16-bit ratios of the duration): exact for every source frame rate; quantizing
   them is left to the asset compiler's reduction if memory needs it.
2. **Format sections for clips, skins and meshes come with the importers (A2)**: A1 builds the runtime types and their views
   (laid out for in-place reading), A2 writes and reads them in `.gfxanim`.
3. **Normals use the matrices' linear part** (no inverse transpose): exact for rotations and uniform scales, the usual
   approximation of linear blend skinning under non-uniform scale.

**Found on the way**: angles measured as `acos` of a float dot product cannot resolve less than ~3·10⁻⁴ rad (two separately
normalized floats differ in their last bits); the tests measure `2 atan2(|v|, |w|)` of the relative rotation in double. Release
builds need the replaced `operator new` `[[gnu::noinline]]` too (else `-Wmismatched-new-delete`).

### A2 as built (2026-11-18)

**User direction (2026-11-18)**: "For importing meshes and animations, use commercial available packages, as long as they are
MIT or equivalent licensed, such as assimp." The hand-written BVH reader was replaced by **assimp 6.0.6** (BSD-3-Clause), which
now reads BVH, Collada, DirectX X, MD5, SMD, IQM, 3DS, PLY and STL; cgltf (MIT) and ufbx (MIT or public domain) stay the
first choice for glTF, FBX and OBJ (they keep cubic-spline tangents, ufbx's FBX axis/unit conversion and baking), and assimp
reads those three too when asked.

**Dependencies** (cmake/GfxDependencies.cmake, fetched and pinned): `gfx_require_cgltf()` (cgltf.h at 360db1a9, SHA-256,
compiled once into `gfx::cgltf`), `gfx_require_ufbx()` (ufbx.h + ufbx.c at 26a482ae → `gfx::ufbx`), `gfx_require_assimp()`
(GitHub archive of v6.0.6, 153 MB, SHA-256 5f7ed412…7204c; static, single precision, its own zlib, the twelve importers listed
in the function only, no exporter/tool/test, warnings not errors; `_gfx_exclude_from_modules(assimp zlibstatic)`).

**Target `gfx::animation_import`** (option `GFX_BUILD_ANIMATION_IMPORT`, dependent on `GFX_BUILD_ANIMATION`; decoupled like the
runtime) — module `gfx.animation.import`:

- `:scene` — the intermediate representation (`ImportedScene`: nodes, skins, meshes of primitives with any number of
  influences, morph targets, clips of channels).
- `:settings` — `AssetSettings`/`ClipSettings`/`EventSettings`/`CurveSettings`, `ImportError` (+ `describe_import_error()`),
  `read_asset_settings()` (JSON through nlohmann in the plain unit settings_json.cpp; every problem with its path).
- `:registry` — `ImporterPlugin`, `ImporterRegistry` (`with_builtins()`, `register_plugin()`, `find()` by content then
  extension, `find_named()`), **exported factories** `make_gltf_importer()`, `make_fbx_importer()`, `make_assimp_importer()`,
  `import_scene()`, `import_file()`.
- `:compiler` — `compile_asset()` (skeleton = skins' joints and ancestors or every node; skins, meshes with influences limited
  and normals computed, static meshes baked at rest and named after their mesh, node or index; clips mapped by node or by name;
  rotation keys inserted where nlerp strays from slerp; skeleton-aware reduction; root motion, events, curves; quantized as
  asked), `CompileReport`, `ANIMATION_IMPORTER_VERSION` 1.
- Units: gltf_importer.cpp (cgltf), fbx_importer.cpp (ufbx; an empty file refused — ufbx reads an empty OBJ as an empty
  scene), **assimp_importer.cpp + the plain unit assimp_scene.cpp behind the std-free assimp_scene.hpp** (a Visitor of plain
  arrays, as settings_json): the source served from memory by an `IOSystem`, the files it names from the disk next to it;
  triangulated, identical vertices joined, points and lines dropped, UVs top-left, no dummy skeleton mesh, FBX pivots folded,
  centimeters converted; a node's meshes become the primitives of one mesh and the union of their bones its skin (bones name
  nodes, offset matrices are the inverse binds); morph targets as deltas; morph-weight channels made dense; 25 ticks a second
  when a source says nothing (assimp's convention). **BVH as assimp reads it**: rotations the product of the rotation channels
  in the order listed; a joint with six channels takes its translation from them (the offset replaced, as captures expect);
  the "EndSite_" leaves and the constant channels assimp synthesizes (one translation key at the offset, one scale key of 1)
  dropped, so a capture played on another skeleton keeps that skeleton's bone lengths; its clip ("Motion") named after the file.
- Tool `gfx_animation_importer` (`--output --settings --depfile --quiet --importer glTF|FBX|assimp --embed-module
  --module-name --constant --namespace --embedding`) and **`gfx_add_animation_assets()`** (cmake/GfxAnimationAssets.cmake:
  NAME, SOURCES, SETTINGS, IMPORTER, OUTPUT_VARIABLE, EMBED [MODULE, NAMESPACE, EMBEDDING, PUBLIC]; configure-time checks,
  depfile; EMBED writes a module exporting `alignas(16) inline constexpr std::array<std::byte, N>` through `#embed`).

**Format** (docs/animation-format.md): sections **CLIPS** (2), **SKINS** (3), **MESHES** (4) — the runtime's records byte for
byte (clip record 112 bytes, track 24, range 24, event 16, curve 8; skin record 32 with uint16 joints and 48-byte matrices;
mesh record 80 with every stream), each checked in constant expressions as fully as skeletons (references, ordering, times,
values, weights summing to 65535, indices, morph lists); `AnimationAssetView::clip_count/clip_skeleton/clip/find_clip`,
`skin_count/skin_skeleton/skin`, `mesh_count/mesh_skin/mesh/find_mesh`; `AnimationAssetWriter::add_clip/add_skin/add_mesh`
(names re-indexed; a clip, skin or mesh that does not fit what the asset holds is refused). `AnimationAssetSection` gained
CLIPS, SKINS, MESHES; constant `NO_SKIN`.

**Tests**: gfx_animation_import_tests (14: glTF nodes/skins/meshes/morphs/animations, a compiled glTF skinned back onto its
bind pose, BVH channels and units, OBJ static, FBX skeleton/skin/baked animation, reduction within the tolerance, settings,
settings problems with paths, the registry, clips of other sources mapped by name, **assimp reading the glTF as cgltf does**
(joints in model space at rest and at every key, the skinned quad, morph weights), **assimp reading the FBX as ufbx does**,
**Collada joints and matrix animations**, **damaged sources** — each test source cut at six lengths and overwritten in its
middle, given to all three importers: a scene or an ImportError, never an exception), gfx_animation_tests + 3
(AnimationAssetSectionsTest: clips, skins and meshes read back in place equal to the originals with the same sampling and
skinning bits; 16 kinds of damage each found and named; 1000 random damages refused or leaving assets that sample, collect
events and skin safely), **gfx_animation_embed_tests** (1: tests/animation/assets/capture.bvh with capture.json imported by the
build through assimp and embedded; `static_assert`s on the whole asset; the settings' rename, event and root motion at run
time).

**Deviations** (taken as accepted):

1. **assimp instead of the own BVH reader** (the user's direction above); the plan's "BVH" importer is assimp's, and
   assimp's BVH reading of position channels (translation = the channels, not offset + channels) is the rule now.
2. **The fuzzer (Q17) is two deterministic mutation tests in the existing executables**, not an executable of its own: the
   damaged-source test (all importers) and the random-damage test (the format, 1000 mutations, fixed seed); libstdc++
   assertions are not turned on for them (Debug's bounds come from the format's own checks being exercised).
3. **No pinned Khronos sample models**: the tests write their sources (glTF with an embedded buffer, ASCII FBX, BVH, OBJ,
   Collada) so every expected value is known; the build-time test commits a 37-line BVH and its settings.
4. **assimp's `aiProcess_ValidateDataStructure` is not used**: it refuses scenes without meshes, such as every BVH capture.
5. **The test FBX was inconsistent and was fixed**: its tip cluster's `Transform` (identity) disagreed with its
   `TransformLink`; ufbx trusts `Transform` (mesh to bone), assimp derives it from `TransformLink`. With a consistent file both
   give the same inverse bind.

**Found on the way**: ufbx and assimp read real FBX clusters alike only when `Transform` = TransformLink⁻¹ × mesh (as exporters
write them); an OBJ from ufbx has no mesh name (the compiler names it after the node or index); a keyframe-reduction test
comparing quantized clips measured the quantization of a 60-unit range (16 bits: up to 4.6·10⁻⁴), not the reduction (now both
clips exact).

### A3 as built (2026-11-18)

**Enumerations and constants** (gfx.animation.enums): `GraphNodeKind` {CLIP, BLEND, BLEND_SPACE_1D, BLEND_SPACE_2D, LAYERS,
ADDITIVE, STATE_MACHINE, POSE_SNAPSHOT}, `ParameterKind` {FLOAT, INTEGER, BOOLEAN, TRIGGER}, `ConditionKind` {TRIGGERED, GREATER,
LESS, EQUAL, IS_TRUE, IS_FALSE, STATE_ENDS, STATE_TIME}, `TransitionBlend` {CROSSFADE, INERTIALIZATION}, `BlendCurve` {LINEAR,
SMOOTH}, `GraphProblem` (20 kinds), `JointSource`, `SkinningPath`; `MAXIMUM_GRAPH_NODES` 128, `…_PARAMETERS` 64, `…_STATES` 64,
`…_TRANSITIONS` 128, `…_CONDITIONS` 256, `…_INPUTS` 256, `…_VALUES` 512, `…_MASKS` 16, `…_MASK_JOINTS` 128, `…_DEPTH` 16,
`NO_GRAPH_NODE`, `DEFAULT_EVENT_WEIGHT_THRESHOLD` 0.5. The profiler gained `ProfilerCategory::ANIMATION` (bit 7).

**Module `gfx.animation.graph`** (in gfx::animation): `:definition` — `AnimationGraphDefinition` (fixed arrays: parameters,
nodes, inputs, blend-space values, states, transitions, conditions, masks, mask joints; names as string views), `GraphBuilder`
(constexpr: `float/integer/boolean/trigger_parameter()`, `mask()`, `clip()`, `blend()`, `blend_space_1d/2d()`, `layers()`,
`additive()`, `pose_snapshot()`, `state_machine(name, states, transitions)` with states by name, `set_event_weight_threshold()`),
condition helpers `when_triggered/greater/less/equal/true/false/state_ends/state_time()`, `graph_problems()` (constexpr, every
problem: names, duplicates, unknown nodes/parameters/states/masks, kinds, a node used twice or not under the root, input
counts, blend-space positions, empty machines, **unreachable states**, values, depth, empty masks), **`make_animation_graph()`
consteval** (a problem calls a non-constexpr `animation_graph_error_<problem>()`: the compiler names it) and
`build_animation_graph()` (run time, unchecked); `:graph` — **`AnimationGraph`** (checked, every problem listed in its
AnimationError; owns its names; clip slots without repeats, sync groups, pose buffers an evaluation needs, each state's clips,
pre-order subtrees), `describe_graph_problems()`, `ClipBinding`, `GraphUpdateResult`, **`AnimationGraphInstance`** (per
character: parameters, CLIP playbacks with cursors, state machines, inertialization offsets and the last two poses per machine,
resolved masks (later mask entries win, descendants included), pose buffers, snapshot; everything allocated when made),
constexpr **`inertialize()`** (Bollo's quintic: the offset at 0, nothing after the duration, the start velocity kept when it
points to 0, the end brought forward when it would overshoot).

**An update**: transitions (top-down through the active states only: a transition in progress ends after its duration; the
first transition in order whose conditions hold starts unless the current one is not interruptible; the triggers it tested are
consumed; any-state transitions never restart their own target; the target's sub-graph is reset), weights (blend t; 1D: the two
neighbours; 2D: gradient bands, Johansen 2009; layers: the layer's parameter or constant; additive: the parameter; crossfade:
the curve of elapsed/duration; inertialization: the target alone), clip times (sync groups: the heaviest clip leads, the others
take its phase and wraps; clips that weigh nothing do not advance; a CLIP node's loop mode, not the clip's, decides), root motion
(every non-additive clip's `root_motion_delta()` blended by weight, rotations in one hemisphere), events (clips weighing at least
the graph's threshold), then the pose (inputs lighter than BLEND_WEIGHT_EPSILON not evaluated; override layers lerp joint by
joint by weight × mask; additive inputs through `blend_poses()`; crossfades blend both states; inertialization adds the decayed
offset of the last pose shown — translation, rotation as a rotation vector, scale — at the time since that pose), triggers
cleared. An update without the pose keeps everything else going (times, transitions, root motion, events).

**Module `gfx.animation.system`** (in gfx::animation): `AnimationLibrary` (assets copied to 16-byte-aligned storage and read in
place, skeletons/clips/skins/meshes/graphs built in code; handles; `find_clip/find_skeleton`; `load_asset_file()`),
`FrameContext`, `ExecutionChoice`, `CharacterView`, `AnimationExecutionPolicy`, **`DefaultExecutionPolicy`** (screen coverage
bands → update interval 1/2/4, below the last band SKIPPED; a pose read on the CPU forces every frame), `ResolveItem`,
`AnimationResolver`, **`CpuAnimationResolver`** (model pose, palette, CPU skinning), `ClipSlotBinding`, `CharacterDescription`,
`AnimationFrameReport`, `AnimationSystemDescription`, **`Character`** (move-only; released at the next update; parameters,
triggers, world transform, override, pose snapshot, root motion, local/model pose, palette, CPU-skinned vertices, last choice,
graph state) and **`AnimationSystem`** (`create_character()` checks the library's handles, every slot bound, a mesh skinned to
the character's skeleton, and allocates every buffer; `update()`: releases, the characters in slot order, choices — the
character's override, the global override, the policy; TEXTURE_PLAYBACK and GPU skinning fall back (counted) until A5/A4; an
interval not due keeps the previous pose; the CPU budget demotes the lowest priorities, the highest slots first among equals —,
the characters' work in ranges on the job scheduler (each touches its own state: graph update, then the resolver), events merged
in slot order, the report). Profiler scopes "Animation: update / choose paths / characters / events".

**Benchmark**: `gfx_animation_benchmark --modes raw,system`: the system mode runs an AnimationSystem playing a state machine (a
1D blend space of two synchronized clips under an additive layer masked to the upper body; a ONCE jump entered by
inertialization and left by a crossfade, fired every 120 frames per character), every character evaluated every frame.
**Release, this machine (median per frame): the system mode 100 characters 0.88 ms on 1 thread, 0.21 ms on 6, 0.22 ms on 32;
500 characters 4.43 / 0.98 / 0.53 ms — within prompt 2's 1 ms / 100 and prompt 1's 2 ms / 500 on 6 threads**, graph and
transitions included (the raw mode, three clips and three layers per character: 0.29 / 1.25 ms on 6 threads).

**Tests**: gfx_animation_tests + 12 (AnimationGraphTest 9: a compile-time graph with static_asserts, every problem listed at run
time, blends and both blend spaces, layers with a mask and an additive input, state machines (crossfade, consumed trigger, ONCE
state ending, any-state transition), inertialization (the curve's properties; continuity at the switch, no turning back, no
overshoot, the target reached), sync groups (the leader changes with the weights), events filtered by weight and root motion
blended, pose snapshots, refused bindings; AnimationSystemTest 3: evaluation, palette = skinning_matrices(), CPU skinning =
skin_vertices() bit for bit, release and slot reuse, refused names and bindings; policy bands and intervals, budget demotion,
overrides; **48 characters for 90 frames on 1 and 8 threads: the same model poses and palettes bit for bit and the same events in
the same order**), gfx_animation_allocation_tests + 1 (12 characters on 4 threads, a state machine with inertialization and a
crossfade, sync groups, CPU skinning, events: 120 frames after 30, 0 allocations), compile-failure tests
`AnimationGraphRejects{UnknownStates, UnreachableStates, TriggersUsedAsWeights}`, the profiler's enumeration test (ANIMATION).
Mutation checked: without the inertialization offset, or with followers advancing on their own, the corresponding test fails.

**Deviations** (taken as accepted):

1. **Graphs are built through a `GraphBuilder` in a lambda** (`make_animation_graph([](GraphBuilder& graph) { … })`), nodes
   referred to by index, instead of nested free functions: fixed-capacity storage the compiler can hold, the same checks.
2. **Graphs are trees**: a node has one parent (NODE_USED_TWICE otherwise); a sub-graph used twice is written twice.
3. **Event filtering by weight keeps a layered base's weight** (override layers do not lower it).
4. **PREVIOUS_POSE and SKIPPED characters still update their graph without the pose** (times, transitions, root motion and
   events go on every frame; only the pose and the palette are kept or skipped): root motion stays continuous at reduced rates.
5. **Without a GPU resolver, GPU skinning paths fall back to CPU skinning** (reported as fallbacks); TEXTURE_PLAYBACK falls back
   to evaluation until A5.

### A4 as built (2026-11-18)

**Target `gfx::animation_gpu`** (source/animation/gpu, option `GFX_BUILD_ANIMATION_GPU`, ON with the animation libraries and the
Vulkan backend; module `gfx.animation.gpu` on `gfx.enums`, `gfx.errors`, `gfx.handles`, `gfx.interface` and gfx.animation —
`gfx_require_decoupled()` forbids platform, UI and physics; CTest `AnimationDecoupling.GpuResolverImportsOnlyGraphicsAndAnimation`,
and the runtime's scan now skips gpu/). Shaders through `gfx_add_shaders()` (module `gfx.animation.gpu.shaders`); the includes
an application adds to its own shaders are in `gpu/shaders/include/gfx/animation/` (cache variable
`GFX_ANIMATION_SHADER_INCLUDE_DIRECTORY`): `skinning.glsl` — the bindless storage-buffer views (set 0, binding 3, as floats and as
words), octahedral encode/decode as the CPU's, palette rows, `gfx_palette_point/vector()` and **`gfx_skin_position()`** for
vertex shaders.

**The system side** (gfx.animation.system, no graphics): `GpuSkinningConnection` (register/release a character with a mesh,
begin_update, `submit(character, path, palette, morph weights)` from the jobs, end_update); `AnimationSystem::
attach_gpu_resolver()` (characters with meshes registered with the new connection, released from the old);
`Character::set_morph_weights()`; a GPU_COMPUTE or GPU_VERTEX character gets its palette on the CPU (local → model → palette, as
before) and hands it to the connection; refused (capacity) → skinned on the CPU that frame, counted in `fallbacks`;
`AnimationFrameReport::gpu_skinned`.

**`GpuAnimationResolver`** (`GpuAnimationResolverDescription`: frames in flight, maximum characters, palette entries, morph
weights, output vertices): meshes uploaded once (a 16-word header + positions, normals, tangents, joints (bytes), weights
(16 bits), morph offsets and deltas in one device-local buffer, staged when the first character using it is registered, copied by
the next `prepare()`, the staging buffer released `frames_in_flight` frames later); an output pool with **two ranges per
character** (this frame's and the last: `SkinnedOutput::first_vertex` / `previous_first_vertex` for motion vectors, no write
over what the previous frame still reads); per frame one `TransientBufferAllocator` region (work list, palettes, morph weights)
filled by `submit()` from any thread (atomic bumps); `end_update()` writes each item's first workgroup; `record()` = a barrier
from the outputs' readers, one dispatch, a barrier to vertex input and every shader stage (`output_state()`
SHADER_STORAGE_READ); the resolver never submits. GPU_VERTEX characters: `palette_of()` (bindless index, first float, entries)
for the application's vertex shader. `statistics()`. Capacities past the device's storage-buffer range, workgroup size, shared
memory or workgroup count → `BackendCapabilityError` naming the limits.

**`skinning.comp`**: one dispatch for every GPU_COMPUTE character; workgroups of 256 vertices mapped to work items by binary
search over the items' first workgroups; **each workgroup loads its character's palette into 12 KiB of shared memory**, then
each invocation: morph deltas in list order (weights all 0: skipped), linear blend skinning with 4 or 8 influences in influence
order (weight = word × the CPU's 1/65535 by its bits), every product and sum `precise`, normals and tangents normalized and
encoded as the CPU does. **Positions equal `skin_vertices()` bit for bit on both GPUs**; normals and tangents within one step of
their 16-bit encoding (3–6 of 2 574 per frame differ by one step: GPU square roots and divisions). CPU change: `skin_vertices()`
skips morphing when every weight is 0 (the same bits as adding zero deltas except for −0, which both paths now keep).

**Measured** (Release, no validation, GPU timestamps of the pass; design §6.1's crowd: 500 characters × 5 000 vertices × 4
influences = 2.5 M vertices): **RTX 5060 0.49–0.53 ms** (3 runs in 4 under the 0.5 ms budget; this GPU's clocks are bimodal),
0.55–0.58 ms with a morph target on three vertices in four; Intel RaptorLake 5.6–8.1 ms (not gated; 13.5 ms before the palette
cache). The system's update for those 500 characters (palettes on 1 thread, submissions) 0.6–0.7 ms, the resolver's recording
3–5 µs.

**Tests**: gfx_animation_gpu_tests (4 × 2 GPUs, validation on): compute skinning = CPU (positions bit for bit, 4 and 8
influences, a morph target, three frames alternating output ranges); the vertex path (`gfx_skin_position()` from a test compute
shader reading `palette_of()`'s palette = CPU positions bit for bit), a palette past the capacity skinned on the CPU, capacities
past the device refused, detaching; **frames allocate nothing** (10 characters on both paths: system update + prepare + record,
30 frames after 10, one command buffer reused as an application's frame pools do — a fresh command buffer grows its barrier
storage once); the measurement. Mutation checked: without `precise` the bit-for-bit test fails on both GPUs.

**Deviations** (taken as accepted):

1. **Palettes reach the resolver through `GpuSkinningConnection::submit()`** from the system's jobs (the system stays free of
   graphics), not through an `AnimationResolver::resolve()` of the resolver: one copy into mapped memory per character.
2. **Meshes are staged by the resolver itself** (one staging buffer per mesh, released after `frames_in_flight` frames), not by
   `Uploader`.
3. **Workgroups of 256 with the palette in shared memory** instead of 64 reading the palette buffer: Intel 13.5 → 8 ms, NVIDIA
   within noise (0.47–0.51 ms before); Intel allows 65 535 workgroups per dispatch, which 64-wide workgroups exceed past
   4.2 M output vertices (the check refuses it by name).
4. **Normals and tangents are compared within one 16-bit step**, positions bit for bit (Q20's tolerance, measured).
5. **The bone-texture variant of the vertex include comes with A5** (`bone_texture.glsl` belongs to texture animation).
6. **No device-loss fallback in the resolver**: it only records; a lost device surfaces as the application's DeviceLostError at
   submission. The fallback test runs on the real devices (capacities refused) instead of the fake device.
7. **Morph weights all 0 skip morphing** in both the CPU reference and the pass.

### A5 as built (2026-11-18)

**In gfx::animation_gpu** (exported partition `gfx.animation.gpu:textures`, units textures.cpp; include
`gfx/animation/bone_texture.glsl`): `BakeDescription` (sample rate, maximum width, name); `BakedTexture` (RGBA32F image sampled
by texelFetch through a nearest clamping sampler, both bindless; the texels kept on the CPU as the reference; `record_upload()`
once; sizes past the device's image dimension or layers → BackendCapabilityError naming the limit); **`BoneTexture`** (per
frame — at least two, the last at the clip's end, the rate adjusted so that frames fall evenly — per palette entry the three rows
of its skinning matrix: texel (3 j + r, frame); `row(frame, joint, row)` blends two frames as the shader does, a + (b − a) × t;
**`frame_at(now, start, rate)`** repeats `gfx_bone_texture_frame()`'s operations: (now − start) × rate × sample rate, looping
clips wrapped by a floor of a division and corrected by one turn either way, other clips clamped); **`VertexAnimationTexture`**
(per frame the clip's CPU skinning of a mesh: position xyz and the encoded normal's bits in w, vertices wrapped over rows of
`maximum_width`); **`MorphTargetTexture`** (an array, one layer per target, the position deltas; always an array view, one layer
included); **`TexturePlayback`** (instances {image, sampler, frames, rate of frames, start, rate, looping, entries} in a host
buffer with one region per frame in flight; `begin_frame()` writes into this frame's region only the instances changed since
that region was last written; `set()` callable from several threads for different instances; `add()`, `add_instance()`).

**Texture-played characters** (`JointSource::TEXTURE_PLAYBACK`): `GpuSkinningConnection::can_play(character, clips)` (asked while
choosing paths: every clip of the character's slots baked for its skin, a playback instance free; otherwise the character is
evaluated, counted as a fallback) and `submit_playback(character, path, clip, clip time, rate, morph weights)` from the
characters' work: the system updates the graph without the pose (times, transitions, events, root motion as before), takes its
**heaviest CLIP node** and hands over that clip, its time and the node's speed — no joint work; `AnimationFrameReport::
texture_played`. `GpuAnimationResolver::bake_clip(skeleton, clip, mesh)` (once per clip and skin, uploaded by the next
`prepare()`), `bone_texture(clip, mesh)`, one playback instance per registered character, rewritten only when the clip, the rate
or the phase (more than 0.01 frame from the graph's clip time) changes — a rate of 0 is written each frame at rate 1 —, times
relative to an epoch moved forward every 1 024 s (start times rewritten) to keep float seconds precise; `playback_of()`
(buffer, region, instance, `now`, start, rate, texture) for vertex shaders. GPU_COMPUTE texture characters are work items whose
palette comes from the texture: `skinning.comp` computes the frame from the instance and loads the palette's rows from the
texture into shared memory instead of the frame buffer; the rest of the pass is unchanged.

**Measured** (Release, no validation, GPU timestamps): **10 000 texture playbacks** — the instances that changed (1 % a frame)
written in 0.005 ms on the CPU; every instance's palette (23 entries × 3 rows, 690 000 rows: the frame computed, two texels
blended per row) evaluated in **0.053 ms on the RTX 5060** (budget 0.2 ms) and 1.03 ms on Intel. The skinning pass with
texture-played characters costs what A4's does (the palette rows come from the texture instead of the frame buffer).

**Tests**: gfx_animation_gpu_tests + 7 × 2 GPUs (TextureAnimationTest; the fixture and helpers now in gpu_test_support.hpp,
shared with GpuSkinningTest): bone textures (each frame = the CPU's palette at frame / rate; the shader's rows at integer and
fractional frames and past both ends = `row()` bit for bit), vertex animation textures (integer frames = the CPU's skinning of
the clip, positions and encoded normals' bits through the texture; fractional frames = the blend), morph-target textures (every
delta, zeros elsewhere, one layer as an array), playback (only changed instances written per region; the shader's frame =
`frame_at()` bit for bit for looping clips played forward, faster and backward; the row there), texture-played characters
through the system (fallback before baking; then skinned by the pass = the CPU's skinning of the texture's rows at
`frame_at()`, positions bit for bit for 4 and 8 influences; switching to evaluation and back; no instance rewritten while the
phase matched; the frame following the graph's clip time), textures past the device refused, a crowd of 10 000 playbacks.

**Deviations** (taken as accepted):

1. **RGBA32F everywhere** (exact; RGBA16F and RGBA16 UNORM variants not built): memory per bone texture 48 bytes × entries ×
   frames (23 joints, 40 frames: 44 KiB).
2. **The vertex animation texture stores the encoded normal's bits in w** (one texel per vertex per frame) instead of a second
   texel; tangents are not baked.
3. **Texture playback is a joint source for GPU-skinned characters only** (GPU_COMPUTE through the resolver's pass, GPU_VERTEX
   through `playback_of()`); CPU skinning of a texture-played character falls back to evaluation.
4. **One clip per texture-played character**: the graph's heaviest clip, no cross-fade between two textures (a transition shows
   the heavier state's clip; the instance switches when it changes).
5. **Bakes happen at run time** (`bake_clip()`, CPU sampling then an upload); the build-time bake through the asset tool is not
   built.

### A6 as built (2026-11-23)

**Module `gfx.animation.inverse_kinematics`** (source/animation/ik, in gfx::animation, re-exported by gfx.animation;
enumeration `JointLimitKind` {NONE, HINGE, SWING_TWIST}, constants `MAXIMUM_FABRIK_JOINTS` 16, `MAXIMUM_FULL_BODY_EFFECTORS` 8,
`MAXIMUM_FULL_BODY_JOINTS` 32): `EffectorTarget` (model-space position, optional orientation, weights), `SolveResult` (reached,
error, iterations, limited), `JointLimit` (relative to the joint's rest rotation: a hinge axis and range, or a swing cone and
twist range), `swing_twist()`, `project_onto_limit()`, `model_transform()` (translation, rotation, scale composed up the
chain), the `InverseKinematicsSolver` interface (`solve(skeleton, local, targets, weight)`, noexcept, fixed storage):

- **`TwoBoneSolver`** — the law of cosines; the root aimed at the goal then swiveled about the root–goal line toward the pole
  (none: the chain keeps its plane); bend limits; **soft reach** (the last `softness` meters eased exponentially, so a leg never
  snaps straight); the end's orientation by its weight; the weight blends the solved rotations with the input's.
- **`FabrikSolver`** — backward and forward passes on positions (the root anchored, lengths kept), then the rotations rebuilt
  joint by joint (the shortest turn of each bone, twists kept) and **projected onto each joint's limit**, positions recomputed
  from the limited rotations (so the result always obeys the limits); an optional `CollisionCheck` pushes joints out after each
  pass. **A chain with limits that FABRIK leaves short is refined by damped least squares** over its joints (the full-body
  solver): FABRIK puts the bending on the last joints (1.3–1.9 rad at the neck for a spine reaching 45–50 cm), their limits cap
  it, and its passes never move it to the joints that still have room (found by the tests: 18 of 100 reachable targets; cyclic
  coordinate descent passes, tried first, reached 4 then about a quarter).
- **`FullBodySolver`** — damped weighted least squares on up to 32 joints and 8 effectors (positions and orientations):
  per iteration the Jacobian of every joint's three rotation axes at its pivot (and the root's translation when `move_root`),
  the smaller system (J S Jᵀ + λ² I) y = r solved by Cholesky (rows ≤ 48), Δ = S Jᵀ y with S the inverse stiffnesses (stiffer
  joints move less), limits projected, and **Levenberg–Marquardt damping** (a worse pose undone and λ × 4, a better one λ ÷ 2),
  with an **active set**: a joint its limit clipped in the last step weighs 0.02 in the next, so the joints with room take the
  motion instead of steps the projection keeps undoing (without it a limited chain stalls: 68 of 100 targets reached instead of
  90 — the test's threshold is 80).
- Targets: `TargetProvider` / `GameplayTargets` (world targets turned into model space), `WeightSpring` (a critically damped
  weight: effectors fade in and out without a pop).

**Measured** (Release, one thread): a two-bone solve 0.35 µs; a full-body solve of 8 joints and one effector (≤ 12 iterations)
8.1 µs — 20 % of 100 characters reaching with full-body IK costs about 0.16 ms, the two legs of 100 characters 0.07 ms.

**Tests**: gfx_animation_tests + 5 (InverseKinematicsTest: two-bone on 200 random reachable targets — reached, bone lengths
kept, the knee on the pole's side —, bend limits and soft reach, half weight; FABRIK on the spine with swing-twist limits —
lengths kept, every joint within its limit (projecting again changes nothing), more than 80 of 100 reachable targets and of 100
nearer, leaning targets reached (the latter fails without the active set) —; the full-body solver
reaching both hands' targets and a stiff spine moving less than a supple one; limit projection idempotent, hinges keeping no
swing; weight springs monotone to 1; gameplay targets in model space; the measurement), gfx_animation_allocation_tests + 1
(two-bone, FABRIK and full-body solves for 60 frames: 0 allocations).

**Deviations** (taken as accepted):

1. **No debug lines in the IK module** (the module stays free of physics' DebugLines): the sample draws chains from the poses.
2. **Limits are relative to each joint's rest rotation** (the skeleton's), not to an authored frame per limit.
3. **The full-body solver's damping adapts per solve** (starting from `damping` each time), not across frames.
4. **FABRIK with limits ends with a damped-least-squares refinement** (the design's FABRIK only): constrained FABRIK alone does
   not reach targets that need the bending spread over the chain.

### A7 as built (2026-11-24)

**Module `gfx.animation.procedural`** (source/animation/procedural, in gfx::animation; enumerations `ProbeKind` {RAY, SPHERE},
`StairState` {NONE, UP, DOWN}, constants `MAXIMUM_FEET` 4, `MAXIMUM_PROBES_PER_CHARACTER` 8): `ProbeRequest`/`ProbeResult`, the
`GroundProbe` interface (the game's collision or a physics world answers; several threads at once; nothing allocated),
`CharacterMotion`, `FootDescription`, `ProceduralRig` (pelvis, up to four feet, a lean joint), `AdaptiveSettings`, per-character
`ProceduralState` (probe slots with their last requests — a result is reused while its request stays within the reuse distance —,
each foot's ground plane, planted and locked position, the smoothed pelvis offset and balance shift, the stairs found), and
**`ProceduralPosePipeline`** (shared by every character of a rig): `gather_probes()` (a ray down through each foot's ankle predicted
for the frame; while moving, a sphere toward a riser and a ray down onto the tread ahead), `cast_probes()` (the fresh requests in
one call), `apply()`: each foot's target = its animated ankle moved by the ground's height under it relative to the character's
base (swing heights kept), **planted feet locked in world space** until the animation moves them past the release distance, the
foot turned to the ground (tilt limited); the pelvis lowered by **what each leg lacks to reach its target within its firm reach**
(the two-bone legs' soft reach eases the last 2 cm: lowered only by the lower foot's drop, a stretched leg stopped 7 mm above the
ground — found by the tests), limited, through a critically damped spring; the lean
joint turned a fraction of the slope; **balance**: the capture point (pelvis + v / √(g / h)) against the convex hull of the planted
soles shrunk by a margin, the pelvis shifted toward it (limited, smoothed); then each leg by `TwoBoneSolver` (pole = the knee's
side, soft reach); stairs: a step up when the riser is met and the tread is a step's height above, down when the tread is below.

**Integration**: `CharacterDescription::procedural` (the pipeline; the rig's joints checked against the skeleton — AnimationError
names each), `Character::set_motion()`, `Character::procedural_output()`, **`AnimationSystem::run_probes(probe)`** (between physics
steps, before `update()`: the adaptive characters' probes gathered from their last adapted poses and cast on the job scheduler),
`update()` adapts a copy of the graph's pose (the graph keeps its own for its transitions) before the palette; such characters are
evaluated every frame (`needs_cpu_pose`); `Character::local_pose()` returns the adapted pose; `AnimationFrameReport::adapted`,
`probes_cast`. **Target `gfx::animation_physics`** (option `GFX_BUILD_ANIMATION_PHYSICS`; module `gfx.animation.physics`; the only
animation target linking physics, `gfx_require_decoupled` forbids graphics/platform/UI; CTest
`AnimationDecoupling.PhysicsBridgeImportsOnlyPhysicsAndAnimation`): **`PhysicsGroundProbe`** (rays as `ray_cast()`, spheres as
`shape_cast()` of a sphere — no allocation —; a refused query reads as no hit and is counted).

**Measured** (Release, one thread): a hundred characters' probes gathered and their adaptive layers with two-bone legs 0.209 ms (median; the casts excluded — they are the game's or the physics world's); Debug 1.12 ms.

**Tests**: gfx_animation_tests + 7 (AdaptiveMovementTest on analytic ground: feet on uneven ground within 2 mm and the pelvis
dropping for the lower one and the legs' margin (and limited at 40 cm), slopes turning the feet and leaning the spine, planted feet staying until released, stairs found up and
down (none standing still or on flat ground), the pelvis shifted toward the support against a push, probes reused while they stay
put and nothing found without a probe, the measurement), gfx_animation_physics_tests (new: PhysicsProbeTest × Box3D and the
reference backend: rays and spheres finding the world's surfaces, a character standing on a step through the AnimationSystem),
the allocation test.

**Deviations** (taken as accepted):

1. **Probes are cast per character** (each its few fresh requests in one call), not gathered into one batch across characters.
2. **The ground under a foot is a plane** through the probe's hit with its normal (no second probe toward the toes).
3. **Stairs are reported** (`StairState`, the step's height, for the graph to choose a clip); no stair-specific foot motion.
4. **The physics probe answers between steps only** (a query during a step is refused and counted).

### A8 as built (2026-11-24)

**Enumerations** `RagdollShape` {CAPSULE, BOX, SPHERE}, `RagdollJoint` {CONE_TWIST, HINGE, BALL_AND_SOCKET, FIXED}, `RagdollState`
{ANIMATION, BLENDING_TO_RAGDOLL, RAGDOLL, BLENDING_TO_ANIMATION}, `RagdollMode` {PASSIVE, ACTIVE}, `GetUpSide` {FACE_UP, FACE_DOWN};
`MAXIMUM_RAGDOLL_PARTS` 32, `NO_RAGDOLL_PART`.

**Partition `gfx.animation.physics:ragdoll`**: `RagdollPartDescription` (the joint a body carries — the body's frame is the joint's
—, the shape reaching the end joint or a length along the joint's y, radius or half extents, a mass fraction, the parent part, the
joint kind, its axis in the joint's frame (default: the bone; a hinge's x), swing, twist or hinge range, a hinge's friction torque),
`RagdollProfile` (parts, total mass, self collision, filter layers, material, damping, the root's forward axis), `RagdollNote`,
**`RagdollBuilder::build(world, skeleton, profile, pose, world transform, simulated)`** (the profile checked as a whole —
AnimationError naming each part's problem —; masses from the fractions normalized, or by volume; colliders sized and posed between
the joint and its end, density = mass / volume; a negative collision group of the ragdoll's own unless self collision; joints at
the child joints' positions, axes in world space; a joint the backend refuses (BackendCapabilityError) replaced by a ball and
socket and noted), **`RagdollInstance`** (RAII: joints, then colliders, then bodies; `body()`, `collider()`, `joint()`,
`skeleton_joint()`, `part_of()`, `part_mass()`, `notes()`; `follow()` — kinematic bodies moved to the animated pose over the next
step (`move_kinematic`), so projectiles hit them —, `activate()` — dynamic at the animated pose with the animation's linear and
angular velocities from its last two poses —, `deactivate()`, `read_pose()` — each simulated joint's local transform from its body
in parent-first order, other joints keep theirs —, `apply_hit()`, `at_rest()`, `get_up_side()` (the root's forward axis up: on its
back), `get_up_transform()` (under the root, turned toward the head)), `humanoid_ragdoll_parts()` (twelve parts with de Leva's mass
fractions, the test humanoid's layout as an example). **`RagdollBlendController`** (in gfx.animation.procedural: physics-free):
the state machine with eased weights (smoothstep), a hit while blending back starting from the current weight, per-joint weights
(partial ragdolls), `blend()` joint by joint.

**Tests**: gfx_animation_physics_tests + 5 × 2 backends (RagdollTest on Box3D and the reference backend: built at a bent pose and
turned character — the pose read back equals it within 0.1 mm, masses sum to the total, no substitution —; kinematic parts
following a walk at 1.5 m/s and activation keeping that velocity; a fall pushed backward coming to rest within 10 s above the floor,
its joints within 2 cm, lying on its back, getting up behind; hits pushing a part; collision groups (negative and distinct per
ragdoll, 0 with self collision); every profile problem named), gfx_animation_tests + 1 (RagdollBlendTest).

**Deviations** (taken as accepted):

1. **A body's frame is its joint's** (no separate body frame at the center of mass): mapping back is exact and simple; the
   physics computes the center of mass from the colliders.
2. **The passive controller is the application's loop** (activate / at_rest / get_up_transform / deactivate + the blend
   controller), shown by the example, not a class of its own.
3. **Hits come from the application** (`apply_hit()`); contact events are attributed through the colliders' handles by the
   application (the example), not by the ragdoll.
4. **No joint friction on cone-twist joints** (hinges only, as a motor at speed 0): physics joints have no drive toward an
   orientation; active ragdolls (A9) damp them with muscles.

### A9 as built (2026-11-24)

**Partition `gfx.animation.physics:active`**: `MuscleSettings` (frequency, damping ratio, strength), `ActiveRagdollDescription`
(muscles per part or a default; `muscle_frequency_limit` 0.05 of the step rate; impact strength 0.2, falloff 0.5 per part of
distance, recovery 1 s; an optional, labelled **root assist** — the force and torque it may use, the frequencies of its springs
toward the root's animated place (2 Hz) and orientation (4 Hz), 0 by default —; the largest angular speed; the separation limit
and the steps it may last; the fall's tilt and height; the world's gravity), `ActiveRagdollReport`, `RagdollHit`,
**`ActiveRagdollController`**: `compute(previous pose, pose, world, seconds)` (any thread: one state and mass read per body) — the
**guards** (non-finite states; angular speeds past the limit clamped; **each part's speed relative to the body's center of mass
clamped to what the body spinning at the limit would give it there**; a joint whose child is farther than the limit from where its
parent body says it should be, for N steps in a row) ask for a **reset** (the bodies teleported to the animated pose at rest,
reported); the **fall** (the root tilted past the limit or below a fraction of its animated height) makes the controller limp; per
part with a parent the **stable PD muscle** toward the animated orientation **relative to the parent part**: error e = rotation
vector of (q_parent · q_rel*) · q⁻¹, target relative angular velocity ω* from the animation's last two poses, ω_rel = ω − ω_parent;
**gains proportional to the pair's reduced inertia tensor** I = (I_child⁻¹ + I_parent⁻¹)⁻¹, each side's tensor about its joint
(its own, and the parts below it as **reduced masses** m M / (m + M) at its children's joints) **divided by the muscles meeting at
that part**, so k_d I⁻¹ is the number 2ζω and τ = I (ω² (e − Δt ω_rel) − 2ζω (ω_rel − ω*)) / (1 + 2ζω Δt), ω = 2π min(f, limit ×
step rate); **plus the weight of the parts below the joint carried** ((C_below − pivot) × (−M_below g)); |τ| ≤ strength × the
part's multiplier, **τ on the child and −τ on the parent** (internal: momentum kept). **The root assist**: the body's weight carried
at the root's center of mass with the torque of that weight about it; the springs toward the root's animated place and orientation
as a **uniform field over the whole body** — one linear and one angular acceleration from the body's momentum, mass and inertia
tensor about its center (stable PD), each part receiving its own mass's and inertia's share, so no part is pushed against its
neighbours. `apply()` (between steps, in ragdoll order) records the torques, forces, clamped speeds, a reset; `hit()` — the impulse,
the hit part's multiplier to the impact strength and its relatives' by falloff^distance, each recovering to 1 over the recovery
time (eased), a `RagdollHit` for the game's stagger —; `set_mode()`, `recover()`. **`RagdollSystem::before_step(entries,
seconds)`**: every entry's `compute()` in parallel on the job scheduler (each touches its own controller), then every `apply()` in
entry order (the world's edits the same whatever the threads); LOD: `RagdollEntry::update_interval` (torques held between
computations; clamps are one-off).

**Found by the tests** (each traced step by step, each fixed and the test passing on Box3D and the reference backend after it):

1. **The root assist carried only the pelvis's own 8 kg** of a 70 kg body (a spring on the root part's mass): the body sank and
   was found fallen at frame 90 → the body's weight carried at the root, and every muscle carries the weight below it.
2. **Gains on the inertia about the error's axis, damping applied on every axis**: when the error became a twist along the
   bone, damping sized for the arm's heavy axis acted on its light one (Δt k_d / I ≈ 15) and both arms spun at 11 rad/s in one step
   → gains proportional to inertia tensors (each axis damped by its own inertia; the stable denominator becomes a number).
3. **The parent's tensor counted its children's whole masses**: the pelvis is free, so the spine and legs move with it only by
   their reduced masses; its gains came out four times too stiff and its pitch speed flipped sign and tripled every step
   (0.04, −0.10, 0.30, −0.88, 2.73 rad/s…) → reduced masses, and each part's inertia shared among the muscles meeting at it.
4. **A root assist on the root part alone** turned a 70 kg body with the pelvis's 0.03 kg·m² share: after a chest hit the body
   tilted slowly past 1 rad and was found fallen → the uniform field over the whole body (the stagger now peaks at 0.2 rad and the
   pose returns within 0.03 rad).
5. **The angular clamp alone** let a forearm flung by a 150 N·s hit come back at 124 rad/s four steps later (its joint turned the
   linear speed into spin) → the relative linear clamp.
6. **6 Hz muscles on 60 Hz steps** kept a forearm oscillating against its elbow at up to 162 rad/s on the reference backend after
   strong hits (3 Hz: 38 rad/s; Box3D below 61 rad/s at any setting) → the frequency limited to 0.05 of the step rate.

**Measured** (Release, one thread, the physics step excluded): 50 active ragdolls of 12 parts, `before_step()` 0.53 ms (Box3D and the reference backend alike; Debug 4.4 ms).

**Tests**: gfx_animation_physics_tests + 5 × 2 backends (ActiveRagdollTest: a standing ragdoll held by its root assist keeps
every part within 7° of the pose, a sideways hit on the chest weakens it (the neighbour less), staggers it and it recovers and
returns to the pose; 600 frames of random 150 N·s hits every 20 frames never give a non-finite state nor a part turning faster than
three times the limit after the step a hit lands in; without the assist a pushed ragdoll falls, is found fallen and goes limp,
`recover()` restores it; eight ragdolls (some at half rate) give the same poses bit for bit on 1 and 8 threads; 50 ragdolls of 12
parts measured).

**Deviations** (taken as accepted):

1. **No balance by stepping** (SIMBICON feedback and steps toward the capture point): a standing active ragdoll needs the root
   assist; without it a fall is detected and handed to passive — the hit–stagger–recover scenario runs with the assist.
2. **The support polygon from contacts is not used**: the fall is judged from the root's tilt and height.
3. **Joint-space muscles only** (no world-space targets for hands or feet).
4. **The root assist is a uniform field over the whole body**, not a force and torque on the root part (see finding 4), and it
   carries the body's weight (the muscles carry theirs from the root out).
5. **Muscle frequencies are limited by the step rate** (`muscle_frequency_limit`, see finding 6): at 60 steps a second the default
   6 Hz muscles act as 3 Hz ones.

### A10 as built (2026-11-24)

**Sample `gfx_animation_example`** (examples/physics_sandbox/animation_example.cpp, a third program beside the physics sandbox and
the comparison: it compiles the sandbox's renderer, scene, presets and interaction modules itself and draws with its
`SceneRenderer` and `CameraRig`; links `gfx::animation_physics`). A crowd (48 by default, `--characters`) walking circles over a
floor, stairs rising along their path (six 15 cm steps, a landing, five steps down) and a ridge (two plates rising 0.5 m), each
a `Character` of the `AnimationSystem` playing a compile-time graph (idle and walk blended by speed) on a generated mannequin
with procedural clips; feet placed by the adaptive layers (probes through `PhysicsGroundProbe`, `run_probes()` between steps);
the level of detail colored (every frame blue, every 2nd green, every 4th yellow, skipped grey); each walker carries a ragdoll
(kinematic, following its pose, on its own layer); balls shot with Space knock walkers over — passive: limp until at rest, then
standing up where it lies; active (M): muscles, the root assist and a stagger before the animation takes over —, the pose blended
from the bodies back to the animation by `RagdollBlendController`. Walkers steer: the ground ahead under their middle and under
each foot's side rising or dropping more than a step turns them back. Panel: counts, frame, animation and physics times, the
frame report, toggles (active ragdolls, feet on the ground, level of detail). Options `--backend`, `--physics box3d|reference`,
`--characters`, `--mode`, `--device`, `--threads`, `--frames`, `--script`, `--validation`, `--capture`/`--capture-frame`.
**`--script`**: a shot every 60 frames for 600 frames, then checks — characters knocked over, one up and walking again, every pose
finite, **walking ankles over the ground they stand over** (fewer than 0.1 % of ankle-frames dip, none deeper than 15 cm) — and
no validation message; exit code 1 otherwise. CTest **`AnimationExample.{SDL3,GLFW}`** (SDL3 with Box3D, GLFW with the reference
backend, validation layers; label example). launch.json: **"gfx: Animation example"** (Debug, layers) and **"gfx: Animation
example (Release, no debugger)"** (task "gfx: Build Release (animation example)"), input animationPhysicsBackend.

**Found by the sample's checks** (each fixed):

1. **Ground probes hit the characters' own ragdolls**: a ray down through an ankle met the kinematic calf first (12 444 ankle-frames
   "under the ground" in 600 frames) → ragdolls on their own layer, left out of the probes' layers (documented on
   `PhysicsGroundProbeDescription::layers`).
2. **Probes starting 4 m up hit flying balls** (a base or a check read 2 m of "ground") → probes start just above what they measure;
   balls on a prop layer the walkers' bases ignore but the feet may step on.
3. **Walkers met the stairs and the slope from their sides** (a tilted plate's edge 1 m tall: feet inside it) → the geometry along
   the walkers' paths and the steering above.
4. **A dangling reference in the sample's clip builder** (`std::vector<std::vector<float>>` grown while a track referred to an
   element: a crash in one run of three) → a `std::deque`.

Remaining dips (9 of about 50 000 walking ankle-frames, at most 9 cm): a swing foot reads its probe one frame late at a step's
edge, and one ray at the ankle measures a foot standing on an edge.

**Benchmark** (`gfx_animation_benchmark`): mode **`adaptive`** — 100 humanoids walking over steps on a slope (an analytic ground:
the casts are the game's), each frame the probes gathered and cast, the feet by two-bone IK, the pelvis, slopes, stairs, the
balance, one character in five reaching both hands with full-body IK; the **budgets** of §6.1 measured where their character and
thread counts are run (CPU animation 500 characters on 6 threads, CPU resolver 100 on 6, IK + adaptive 100 on 6) and printed as
PASS or OVER (the GPU and ragdoll budgets by their tests); **`--baseline <file>`** compares each median with the file's (same
mode, characters and threads): more than 5 % slower is a regression measured again up to `--confirmations` times, the best kept,
exit code 1 when one remains; `--record-baseline <file>`.

**Measured** (Release, Box3D, SDL3, no validation, the RTX 5060 drawing): 48 characters 4.2 ms a frame — 240 frames a second, the display's rate — of which animation (probes, update, ragdolls) 0.42 ms and physics 0.69 ms; 200 characters 6.3 ms (158 a second), animation 1.43 ms, physics 1.97 ms. Benchmark (Debug) adaptive mode 100 characters 5.6 ms on one thread.

**Deviations** (taken as accepted):

1. **The sample lives beside the physics sandbox** (examples/physics_sandbox, not examples/animation): it draws with the sandbox's
   renderer and camera rig, and the sandbox's programs each compile those modules themselves.
2. **The mannequin and its clips are generated** (no CC0 humanoid fetched: design question 16 left the choice of the asset to be
   made with the user); characters are drawn as their bones; GPU skinning and texture playback are shown by their tests.
3. **The stress scene is the sample with `--characters`** (no separate scene).
4. **The ankle check allows rare dips** at step edges (above), bounded by a rate and a depth.

### A11 as built (2026-11-25)

**Hot reload** (design §2.14; since asset manager AM9.7 the files are the asset manager's: `AnimationLibrary::reload_asset()`
and `gfx::assets_animation`'s `AnimationLibraryAssets` replace the functions below, see docs/asset-migration.md):
`AnimationLibrary::add_asset_file(path)` (the asset added, the file remembered with its time of
writing), **`poll_changes()`** (Debug builds; Release returns at once): each file written since it was read is read again and
validated in a new aligned copy; the same skeletons (by hash) or `AssetReloadResult::REFUSED`; its clips matched by name and
skeleton replaced **behind their handles** (new clips get new handles, added to the file's contents, `watched_contents()`); the
old blobs stay alive so no view dangles; skins and meshes not reloaded (reported); `generation()` changes. The
`AnimationSystem` compares the library's generation at each update and rebinds every character's clips
(`AnimationGraphInstance::rebind_clips()`: every slot bound to a clip of the skeleton or nothing changes; cursors reset, times
kept within the new durations; `report.rebound`).

**Frame problems and logging** (design §2.13): `AnimationFrameProblem` bitmask in `AnimationFrameReport::problems`
(EVENTS_DROPPED, BUDGET_DEMOTIONS, FALLBACKS, CLIPS_REBOUND), each **logged when it starts** (not every frame it lasts) through
`gfx.core.log`; reloads and their refusals and failures logged; active ragdolls log falls and resets; profiler scope "Animation:
ragdoll controllers". Enumerations `AssetReloadResult` (RELOADED, REFUSED, UNREADABLE — not FAILED: a Windows macro, caught by CompilationCheck.NamesDoNotCollideWithPlatformMacros), `AnimationFrameProblem` (written by hand: the scratchpad generator has no
bitmask values).

**Fuzzing**: `gfx_animation_fuzz_tests` — a deterministic mutation fuzzer (bits flipped, boundary bytes, ranges deleted,
duplicated or moved, the end cut; one to four per input) over the import tests' glTF, FBX, OBJ, BVH and Collada sources through
every importer of each format, whatever imports compiled and read back; 200 mutations per source and importer under CTest,
`GFX_FUZZ_ITERATIONS` for long campaigns. **Found and fixed**:

1. **assimp 6.0.6 crashes on glTF** whose skin has no `inverseBindMatrices` (optional in glTF 2.0; `glTF2Importer::ImportNode`
   dereferences it) and on references a damaged file leaves invalid → the assimp importer has glTF checked by cgltf first
   (`gltf_unsafe_for_assimp()`: parse, buffers, `cgltf_validate`, every skin's inverse bind matrices) and refuses with the reason.
2. **The compiler wrote clips without tracks** (a damaged FBX whose channels animate no joint), which the reader refuses → the
   compiler skips them with a warning, and `AnimationAssetWriter::add_clip()` refuses a trackless clip (writer and reader agree).
3. **Writer and reader disagreed on meshes** (the long campaign: a damaged glTF read by assimp): a mesh whose morph targets are
   all zero has targets and no deltas, which the runtime builds and the writer wrote but the reader refused → the reader accepts
   targets without deltas (deltas without targets stay invalid; [animation-format.md](animation-format.md) updated), and
   `add_mesh()` refuses indices that are not whole triangles (the compiler reports the mesh by name).

**Coverage**: preset `coverage` (Debug with `--coverage`; examples, benchmarks, platform and UI off) and
`tools/coverage_summary.py` (standard library: gcov's JSON per object file, executed lines per source file, a Markdown table).

**Documentation**: [animation-guide.md](animation-guide.md) (integration: targets, assets, a frame, probes and collision layers,
paths, hot reload, logging and telemetry; active-ragdoll tuning: every parameter with its effect and failure modes, the rules the
A9 defects taught; production checklist; known limitations), [animation-validation-report.md](animation-validation-report.md)
(prompt 5's format), README "Animation" (a sample compiled with `-Werror` and run in a temporary target), architecture.md §11 (5
subsections, 4 diagrams; build and tests now §12; all 45 diagrams render in Mermaid 10.9.1 and 11.4.1).

**Measured**: line coverage of `source/animation` 91.1 % (6 926 of 7 606 lines; runtime 95.5 %, format 96.0 %, procedural 96.1 %,
GPU host code 91.2 %, IK 90.4 %, graph 89.0 %, physics bridge 88.8 %, import 87.8 %, system 87.1 %); the long fuzz campaign 140 000
mutations through gfx's importers and compiler in 126 s (Release) without a crash; the budgets of prompt 5 in Release (benchmark):
CPU animation 500 characters 0.95 ms on 6 threads, CPU resolver 100 characters 0.25 ms, IK + adaptive 100 characters 0.28 ms —
PASS; GPU skinning and active ragdolls as measured by their tests (0.49–0.53 ms RTX 5060, 0.53 ms).

**Deviations** (taken as accepted):

1. **Hot reload replaces clips only**; tuning parameters are the application's values (no `RigProfile` JSON file was built:
   the adaptive, IK and ragdoll settings are plain descriptions the application owns and may reload itself).
2. **The fuzzer runs in process** (a crash fails the test executable); assimp on formats other than glTF is fuzzed, not guarded:
   the long campaign (20 000 mutations per source and importer, 126 s in Release) ran 140 000 mutations through gfx's code
   without a crash and found **assimp 6.0.6's Collada reader crashing** (`ColladaLoader::CreateAnimation`) within 1 000
   mutations: a third-party defect left documented (import through the build-time tool, in its own process).
3. **No Doxygen HTML target** (open question 4 of the project): the API reference is the Doxygen comments in the module
   interfaces.

### Performance pass on the GPU physics backend (2026-11-25)

The user asked (2026-11-24), after A11, for every animation flow to be profiled, tested and optimized, the profiling on the GPU
XPBD backend. **Done**:

- **The sample on the GPU backend**: `--physics gpu_xpbd` (a compute queue beside the graphics one, the world on the sample's
  device through `gpu_xpbd::create_physics_world(description, device)`; the ground probes ask the framework's query engine,
  `QueryEngine::ABSTRACTION`, since a query the GPU answers waits for a submission), **asynchronous steps**
  (`asynchronous_stepping`: `begin_step()` at the end of a frame, `wait_step()` at the next frame's start, so the step runs on
  the world's thread while the frame is drawn — before, a step ran inside `begin_step()` on the main thread), `--trace`
  (profiler session, Chrome trace; scopes for the sample's sections), `--unlocked` (MAILBOX, else IMMEDIATE: the frame rate
  the work allows).
- **Traced** with 48 and 200 characters (profile build, RTX 5060): the main thread did the sample's own probes (four rays a
  walker a frame: 1.05 ms at 200), the script's ankle checks every frame (0.51 ms), ragdolls following (0.53 ms), the probes'
  query tree (0.15 ms), the framework copying the kinematic parts' records (0.25 ms), the update (0.15 ms) and drawing.
- **`model_transforms()`** (gfx.animation.inverse_kinematics): every joint's model transform in one parents-first pass, the
  same compositions as `model_transform()` makes per joint (the same bits). `RagdollInstance::follow()`/`activate()` and the
  active ragdoll controller read their parts' joints from it instead of walking each joint's chain (the controller walked
  about 72 chains a ragdoll a step): ragdolls following 0.53 → 0.33 ms for 200; **50 active ragdolls 0.53 → 0.27 ms**.
- The sample: the walkers look ahead every 8 frames (staggered) and the ankle checks run in `--script` only (walkers 1.05 →
  0.52 ms).
- **GPU skinning is bandwidth-bound**: 2.5 million vertices read about 40 bytes and write 20 each, 150 MB in 0.55 ms ≈ 270 GB/s,
  the RTX 5060 Laptop's memory bandwidth; loading each packed joint/weight word once (3 loads, not 8) and dropping
  `nonuniformEXT` on the workgroup-uniform buffer indices left it unchanged. The 0.5 ms budget for that crowd needs smaller
  vertex formats (not bit-exact with the CPU's).
- **The physics bridge's tests run on the GPU backend too** (PhysicsProbeTest, RagdollTest, ActiveRagdollTest: + 12, each world
  on a device of its own through the factory). **Found**: the GPU backend's integration took the gyroscopic term explicitly —
  random 150 N·s hits on an active ragdoll set a forearm spinning, the term fed itself (about 400 rad/s more a substep at
  100 rad/s for inertias 0.0011/0.0123) and the ragdoll reached infinite speeds; fixed in the GPU backend (gpu-xpbd-design.md
  §B "Fix after G10: the gyroscopic term implicit").

**Measured** (profile build, RTX 5060, 900 frames, the first 100 left out; presentation stalls of about 500 ms while the workstation was locked removed):

| Characters | Frame, display at 240 Hz | Unpaced (`--unlocked`): mean, 95th percentile | Main thread: probes, update, ragdolls | Physics step (wall, its own thread) |
|---:|---|---|---|---|
| 48 | 4.16 ms (240 a second) | 1.48 ms (675 a second), 1.90 ms (527) | 0.41–0.45 ms | 0.9–1.2 ms |
| 200 | 4.16 ms (240 a second) | 3.79 ms (264 a second), 4.99 ms (200) | 0.81–0.94 ms | 1.8–2.1 ms |

### The street scene at 240 frames a second (2026-11-26)

The user asked (2026-11-24) for "a real scene in the launch.json where animated actors interact with physics objects, with
active ragdolls (GTA style), ragdoll, inverse kinematics on walls and the floor", running at 240 frames a second in Release,
optimized further until it does. **Built**: `gfx_animation_example --scene street` and the launch configuration "gfx: Animation
street at 240 fps (Release, GPU XPBD)" (no debugger, Release build task):

- **The street**: two walls 3 m high along it (their inner faces at z = ±5.6), its ends closed, a ramp rising 0.6 m over 4 m, a
  platform and three steps down across it; 40 walkers on lanes along it (a third beside a wall), turning back at its ends or
  before ground rising or dropping more than a step (probed ahead under their middle and each foot); their feet on the ramp,
  the platform and the stairs by the adaptive layers (probes on the physics world).
- **Physics objects**: 48 crates and barrels (dynamic, `PUSHABLE_LAYER`: out of every ground probe) that the walkers'
  kinematic ragdolls push aside; a wrecking ball (1.7 t, a rope joint from a pivot 10 m up) swinging across the street, kept
  swinging by a crane (its speed at the bottom restored).
- **Ragdolls, GTA style**: the wrecking ball knocks a walker over — a **passive** ragdoll (limp, at rest, standing up where it
  lies); light hits — a ball thrown with Space, a crate or barrel meeting a walker at 2.5 m/s or more (HIT events) — stagger it:
  an **active** ragdoll (muscles toward the animation, the root assist), blended back to the animation after the stagger.
- **IK on the walls and the floor**: a walker beside a wall puts its wall-side hand on it — a ray from its shoulder toward the
  wall (the physics world's query, ragdolls and props left out), the target a little ahead and below the shoulder on the
  surface, two-bone IK of that arm (elbow bending back and down), the weight eased in and out (`WeightSpring`); feet by the
  adaptive layers.
- **Real time at 240 frames a second**: each frame takes one step of the world and of the animation; the street's step is
  1/240 s (`--step-rate`, 60 in the park) with one substep and one velocity pass (the same substep as 60 steps of four, XPBD's
  one velocity pass a substep). Stepping 1/60 s a frame ran the simulation four times too fast at 240 frames a second and the
  frame waited 3.4 ms for a step the GPU spent mostly on the library default's 32 velocity passes.
- `--script` (ten simulated seconds) checks besides the park's: the wrecking ball knocked a walker over, a light hit staggered
  one, walkers pushed props aside, hands on the walls; CTest `AnimationExample.Street` (GPU XPBD when built, else Box3D). The
  summary prints the frames' times (mean, median, 95th and 99th percentiles after the first second).

**Found and fixed on the way**: the GPU backend's warm-started rigid contacts (gpu-xpbd-design.md §B "Fix after G10: tall walls")
diverged a street of active ragdolls (ragdoll joints "stayed separated", then infinite speeds): contacts of bodies an active joint
holds keep the compliant contacts; Box3D refuses different static and dynamic friction coefficients (the props have one); crates
placed where a walker started launched themselves out of its ragdoll (props now placed clear of the walkers).

**Measured** (Release, RTX 5060, 40 walkers, 48 props, no shots, 2 400 frames): presented at the 240 Hz display's rate, median
4.17 ms (240 a second), 95th percentile 4.24 ms (236 a second); unpaced (`--unlocked`), median 1.51 ms (662 a second), 95th
percentile 1.80 ms (557 a second); in ten seconds the wrecking ball knocked 3 walkers over and light hits staggered 29, no ragdoll
reset.
