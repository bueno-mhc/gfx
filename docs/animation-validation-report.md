# gfx animation: validation report

The technical lead's validation of the animation system (the request's fifth prompt), on 2026-11-25, after phases A0–A11 of
[animation-design.md](animation-design.md). Machine: Windows 11, Intel Core i9-14900HX (24 cores, 32 threads), 16 GB, NVIDIA
GeForce RTX 5060 Laptop GPU and Intel UHD Graphics; GCC 16.1 (MSYS2 UCRT64), CMake 4.4, Ninja. Release builds unless said
otherwise; medians of repeated runs.

## 1. Performance Results

### 1.1 The budgets

| Budget (prompt 5) | Target | Measured | Verdict |
|---|---|---|---|
| CPU animation, 500 characters | < 2 ms | **0.95 ms** on 6 threads (the system: a state machine with a synchronized 1D blend space, a masked additive layer, transitions by inertialization and crossfade, model space, palette); 4.44 ms on one thread | **PASS** |
| CPU resolver, 100 characters | < 1 ms (design §6.1) | **0.25 ms** on 6 threads | **PASS** |
| GPU skinning, 500 characters × 5 000 vertices × 4 influences | < 0.5 ms | **0.49–0.53 ms** RTX 5060 (GPU timestamps, one compute pass); 5.6–8.1 ms Intel UHD | **PASS on the discrete GPU** (at the edge), **FAIL on the integrated one** |
| IK, 100 characters | < 1.5 ms | **0.28 ms** on 6 threads for the adaptive layers (probes, feet by two-bone IK, pelvis, slopes, stairs, balance) with one character in five reaching with full-body IK; 0.94 ms on one thread; a two-bone solve 0.35 µs, a full-body solve 8.1 µs | **PASS** |
| Active ragdolls, 50 | < 1 ms | **0.53 ms** on one thread (controllers of 12 parts: guards, muscles, root assist; the physics step excluded) | **PASS** |
| Per-frame allocations | none | **0** after the warm-up: system updates, IK solves, adaptive layers, GPU recording (allocation tests count `operator new`) | **PASS** |
| Stress scene | hundreds of characters, ragdolls, stairs, slopes | the sample with 200 characters (ragdolls following, stairs, a ridge, shots): 6.3 ms a frame (158 a second; animation 1.43 ms, physics 1.97 ms); 48 characters at the display's 240 a second | **PASS** |

### 1.2 Other measurements

| What | Measured |
|---|---|
| Raw sampling and blending (100 joints, 3 quantized clips, 2 override layers + 1 masked additive, model space, palette) | 500 characters 1.22 ms on 6 threads, 12.5 µs a character on one |
| Texture playback, 10 000 characters | 0.005 ms of CPU to write the changed instances; the GPU reads them in 0.053 ms (RTX 5060), 1.03 ms (Intel UHD) |
| Adaptive layers alone (100 characters, analytic ground, one thread, the casts excluded) | 0.21 ms |
| Debug builds | the same work 4–8× slower (the budgets apply to Release) |

The benchmark (`gfx_animation_benchmark`) prints every budget as PASS or OVER and gates against a recorded baseline (more than
5 % slower is a regression, measured again before it is called one).

## 2. Test Coverage

### 2.1 The tests

147 CTest entries for the animation system (1 769 in the project, all passing in Debug; the animation ones also in Release):

| Area | Tests | What they check |
|---|---|---|
| Runtime (`gfx_animation_tests`, 71) | skeletons, poses, the `.gfxanim` format, clips, blending, events, skinning, graphs, the system, IK, adaptive movement, the ragdoll blend controller, hot reload, frame problems | against double-precision references; sampling the same bits in any order; 16 kinds of damage named and 1 000 random damages refused or safe; every graph node kind; state machines, inertialization's continuity, sync groups; the policy and the budget; 200 random IK targets; uneven ground, slopes, stairs, balance, planted feet |
| Allocations (5) | system updates, IK, adaptive layers, GPU recording | zero `operator new` per frame after the warm-up |
| Import (14) and embedding (1) | glTF, FBX, OBJ, BVH, Collada; assimp against cgltf and ufbx on the same scenes; a BVH imported by the build and embedded | joints in model space at every key, the skinned mesh, morph weights; damaged sources refused by every importer |
| Fuzzing (1) | the importers and the compiler under a mutation fuzzer | no crash; whatever compiles reads back (§2.3) |
| GPU (22) | the GPU resolver and texture animation on both GPUs with the validation layers | positions **bit for bit** equal to the CPU's (normals and tangents within one 16-bit step); bone, vertex and morph textures; playback frames bit for bit; fallbacks and refusals |
| Physics (24) | ground probes, ragdolls, active ragdolls on Box3D and the reference backend | surfaces found; built at a pose and read back within 0.1 mm; falls coming to rest; hits; standing within 7°; a stagger and its recovery; 600 frames of random hits never diverging |
| Decoupling (3), compile failures (3), the sample (2), the benchmark (1) | the targets' imports and links; graphs refused by the compiler; the sample's script on SDL3 and GLFW; the benchmark's smoke run | |

### 2.2 Line coverage

Lines executed by the tests in a coverage build (preset `coverage`: Debug with `--coverage`; `tools/coverage_summary.py` reads
gcov's JSON; the GPU tests on the RTX 5060 and the Intel GPU, the physics tests on Box3D and the reference backend; shaders not
counted):

| Area (`source/animation/`) | Lines | Executed | Coverage |
|---|---:|---:|---:|
| `runtime/` (skeletons, poses, clips, blending, events, skinning) | 1 365 | 1 303 | 95.5 % |
| `format/` (the `.gfxanim` reader and writer) | 957 | 919 | 96.0 % |
| `graph/` (definitions, graphs, instances) | 1 009 | 898 | 89.0 % |
| `system/` (library, characters, policy, system) | 595 | 518 | 87.1 % |
| `ik/` | 436 | 394 | 90.4 % |
| `procedural/` (adaptive layers, ragdoll blending) | 284 | 273 | 96.1 % |
| `gpu/` (GPU resolver, textures; host code) | 649 | 592 | 91.2 % |
| `physics/` (probes, ragdolls, active ragdolls) | 589 | 523 | 88.8 % |
| `import/` (importers, compiler, settings, the tool) | 1 688 | 1 482 | 87.8 % |
| errors, handles, enumerations | 34 | 24 | 70.6 % |
| **all of `source/animation`** | **7 606** | **6 926** | **91.1 %** |

The lines not executed are mostly error paths of refusals the tests do not each provoke (a GPU limit, a file the operating
system cannot open, the tool's command-line errors) and diagnostics.

### 2.3 Fuzzing

The import tests' sources mutated (bits flipped, boundary bytes, ranges deleted, duplicated or moved, the end cut; one to four
mutations each) and given to every importer of their format: 200 mutations per source and importer under CTest, and a campaign
of 20 000 per source and importer in Release:

| Source by importer | Refused | Imported | Compiled and read back |
|---|---:|---:|---:|
| glTF by cgltf | 18 951 | 1 049 | 848 |
| glTF by assimp | 19 484 | 516 | 509 |
| FBX by ufbx | 17 673 | 2 327 | 1 867 |
| FBX by assimp | 17 840 | 2 160 | 2 160 |
| OBJ by ufbx | 12 262 | 7 738 | 5 452 |
| OBJ by assimp | 13 786 | 6 214 | 6 214 |
| BVH by assimp | 19 537 | 463 | 463 |
| Collada by assimp | **crashed** within the first 1 000 mutations (past the 200 of the CTest run) | | |

140 000 mutations through gfx's importers and compiler with no crash and no asset that fails to read back (126 s); imports that
compile less often than they import are refused by the compiler, by name. **assimp 6.0.6's Collada reader crashes** on a damaged
file (`ColladaLoader::CreateAnimation`): a third-party defect without an independent validator to put in front of it (risk 3).
Found and fixed:

1. **assimp 6.0.6 dereferences a glTF skin's optional `inverseBindMatrices`** (and references a damaged file leaves invalid):
   a crash in `glTF2Importer::ImportNode`. The assimp importer now has glTF validated by cgltf first and refuses what would crash.
2. **The compiler wrote clips without tracks**, which the reader refuses: such clips are skipped with a warning, and the writer
   refuses them.
3. **Writer and reader disagreed on meshes** whose morph targets are all zero (targets without deltas): the reader now accepts
   them, and the writer refuses indices that are not whole triangles.

The `.gfxanim` reader is fuzzed by its own tests (1 000 random damages, every one refused or leaving an asset that plays safely).

### 2.4 Determinism and equivalence

- **The same bits on 1 and 8 threads**: system updates (poses, palettes, events in slot order) and the active-ragdoll system
  (the physics world's edits recorded in entry order).
- **CPU and GPU paths agree bit for bit** on positions (the compute pass computes in the CPU's order with `precise`
  arithmetic), on both GPUs.
- **Non-deterministic paths, documented**: wall-clock timings and the CPU budget's demotions depend on time; Box3D's and the
  GPU physics backend's results depend on their own determinism (both deterministic for the same inputs and settings; the
  reference backend too); probe results are reused while requests stay within the reuse distance (deterministic for the same
  motion).

## 3. Hardening Checklist

| Item | Status | Where |
|---|---|---|
| Missing clips | **Done**: a slot left unbound is refused at character creation, naming it | `AnimationGraphInstance`, tests |
| Invalid skeletons | **Done**: every problem listed (`AnimationError`) | `Skeleton`, format reader |
| Damaged or hostile assets | **Done**: the reader checks everything (also in constant expressions); importers fuzzed; two defects fixed | format, fuzzer |
| GPU device loss | **Partly**: graphics' `DeviceLostError` passes through the resolver's calls to the application; characters can be moved to CPU paths by override; not exercised by a test | GPU resolver |
| GPU limits | **Done**: capacities past the device's limits refused by name; palettes past a frame's capacity skinned on the CPU | GPU resolver tests |
| Physics failures | **Done**: refused queries read as no hit and counted; refused joints substituted and noted; active ragdolls reset on non-finite states or separated joints | physics bridge tests |
| The hot path never throws | **Done**: `update()`, IK, probes and controllers are `noexcept`; problems are report flags | `AnimationFrameReport::problems` |
| Logging | **Done**: dropped events, demotions, fallbacks, reloads, ragdoll falls and resets — each when it starts | `gfx.core.log` |
| Telemetry | **Done**: the frame report's counts per path and problems; the controllers' reports | report structs |
| Profiling | **Done**: scopes and counters in category ANIMATION | profiler |
| Hot reload: assets | **Done**: clips replaced behind their handles, characters rebound; changed skeletons refused (since AM9.7 through the asset manager) | `reload_asset()`, `AnimationLibraryAssets` |
| Hot reload: tuning | **Not built**: tuning values are the application's (plain descriptions it may reload) | known limitation |
| Allocation-free frames | **Done**, tested | allocation tests |
| API reference | **Done** as Doxygen comments on every public interface (no generated HTML) | module interfaces |
| Integration guide, tuning guide | **Done** | [animation-guide.md](animation-guide.md) |
| Production checklist, known limitations | **Done** | [animation-guide.md](animation-guide.md) §3–4 |

## 4. Remaining Risks

1. **Integrated GPUs miss the GPU skinning budget** (Intel UHD 5.6–8.1 ms for the 500-character crowd): such machines need the
   policy to keep crowds on texture playback or CPU skinning.
2. **The discrete GPU meets it at the edge** (0.49–0.53 ms): more vertices or influences exceed it.
3. **Third-party importers**: assimp crashed on valid and damaged glTF until guarded, and its Collada reader still crashes on
   damaged files (the long campaign); its other formats survived 20 000 mutations each. Import with the build-time tool, which
   runs in its own process (a bad source fails the build, not the game); use the in-process importers on trusted files only.
4. **Active ragdolls need the root assist to stand**: no balance by stepping; muscles are explicit torques (the physics joints
   have no drives), so their stiffness is bounded by the step rate.
5. **Adaptive movement at edges**: one probe per foot and a one-frame lag leave rare dips at step edges (9 of about 50 000
   ankle-frames, at most 9 cm, in the sample).
6. **Device loss** is passed through but not exercised by a test.
7. **One toolchain**: only MinGW GCC 16 on Windows has built and run it (as the rest of the project).
8. **The sample uses generated mannequins**: no production character asset has gone through the whole pipeline in a window.

## 5. Release Recommendation

**Release for integration**, on the tested configuration (Windows, GCC 16, Vulkan 1.3 with a discrete GPU), with these
conditions:

- crowds on integrated GPUs kept on texture playback or CPU skinning by the execution policy (risk 1);
- untrusted animation sources imported by the build-time tool, not in the game's process (risk 3);
- the root assist kept for standing active ragdolls, and muscle frequencies within the step rate's limit (risk 4);
- a log sink installed and `AnimationFrameReport::problems` watched in telemetry.

Before calling it production-ready everywhere: builds and tests on MSVC, Clang and Linux, a device-loss test, and a production
character (CC0 or the game's) through import, the GPU resolver and the sample.
