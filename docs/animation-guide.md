# gfx animation: integration guide, active-ragdoll tuning, production checklist

The animation system's design and the record of each phase as built are in [animation-design.md](animation-design.md); the
validation report is [animation-validation-report.md](animation-validation-report.md); the code as built, with diagrams, is
[architecture.md §11](architecture.md#11-the-animation-system). This guide is for the application that uses it.

## 1. Integration

### 1.1 Targets and what each needs

| Target | Import | Needs | Gives |
|---|---|---|---|
| `gfx::animation` | `import gfx.animation;` | core, profiler | skeletons, clips, poses, blending, skinning, the `.gfxanim` format, graphs, the `AnimationSystem`, IK, the adaptive layers, the ragdoll blend controller |
| `gfx::animation_import` | `import gfx.animation.import;` | `gfx::animation` | importers (glTF through cgltf, FBX/OBJ through ufbx, BVH, Collada and more through assimp) and the asset compiler; the tool `gfx_animation_importer` and `gfx_add_animation_assets()` |
| `gfx::animation_gpu` | `import gfx.animation.gpu;` | `gfx::animation`, graphics | the GPU resolver (compute skinning, palettes for vertex shaders, bone, vertex and morph textures, texture playback) |
| `gfx::animation_physics` | `import gfx.animation.physics;` | `gfx::animation`, physics | `PhysicsGroundProbe`, ragdolls, active ragdolls, `RagdollSystem` |

The runtime never links graphics or physics: the GPU resolver reaches it through `GpuSkinningConnection`, the physics world
through `GroundProbe`; the build checks it (`AnimationDecoupling.*`).

### 1.2 Assets

Import at build time: `gfx_add_animation_assets(target NAME hero SOURCES hero.glb SETTINGS hero.json [EMBED MODULE …])`
compiles sources into a `.gfxanim` file (or a module holding it as a `std::array<std::byte, N>` checked by `static_assert`).
At run time `AnimationLibrary::add_asset(bytes)` (an aligned copy) returns the handles of its skeletons, clips, skins and
meshes; objects built in code go through `add_skeleton()`, `add_clip()`, `add_skin()`, `add_mesh()`, `add_graph()`. The library
reads no files: an asset is embedded (`EMBED MODULE`) or loaded by the asset manager — `gfx::assets_animation`'s
`AnimationAsset`, added with **`AnimationLibraryAssets::add(reference)`** (which also follows its reloads, §1.6). See
[asset-migration.md](asset-migration.md).

### 1.3 A frame

```text
   game thread                                   physics
   ───────────                                   ───────
1  set parameters, world transforms, motion       (between steps)
2  system.run_probes(&ground)  ─── casts ───▶    world queries (ray_cast, shape_cast)
3  system.update(frame)          (job threads: graphs, adaptive layers, palettes, events)
4  ragdolls: follow() for kinematic parts; RagdollSystem::before_step() for active ones (torques, guards)
5  world.begin_step() … finish()                  simulate
6  ragdoll.read_pose() → blend controller → shown pose
7  GPU resolver: prepare() → record() in the frame's command buffer (after the palettes)
```

- `run_probes()` must run **between physics steps** (a query during a step is refused and read as no hit).
- `update()` is `noexcept`, allocates nothing after the warm-up and never throws: problems are flags of
  `AnimationFrameReport::problems` (and log records when they start).
- `RagdollSystem::before_step()` computes every controller in parallel and records their edits in entry order, so the
  world's edits are the same whatever the number of threads.

### 1.4 Ground probes and collision layers

`PhysicsGroundProbe` answers the adaptive layers' rays and spheres from a physics world. **Leave the characters' own ragdoll
layers out of its layers**: a ray down through an ankle otherwise hits the character's kinematic calf first (the sample found
12 444 bad ankle-frames in 600 frames before its ragdolls got their own layer). Props the feet may step on (crates, balls)
can stay in; the layers used to place a character's base should not include flying objects.

```cpp
constexpr gfx::physics::LayerMask RAGDOLL_LAYER = gfx::physics::LayerMask::LAYER_1;
const gfx::animation::PhysicsGroundProbe ground{world, {.layers = ~std::to_underlying(RAGDOLL_LAYER)}};
auto ragdoll = gfx::animation::RagdollBuilder::build(world, skeleton, {.parts = parts, .filter = {.category = RAGDOLL_LAYER}},
                                                     pose, character_transform);
```

With the GPU physics backend, give the probe `QueryEngine::ABSTRACTION`: each query the GPU answers costs a submission and a
wait (about 0.14 ms), the abstraction's BVH answers in microseconds.

### 1.5 Paths: CPU, GPU, textures

`ExecutionChoice` per character (or the policy's): joints from CPU evaluation, a bone texture (texture playback), the previous
pose or skipped; skinning on the CPU, by the GPU compute pass, in the application's vertex shaders, or none. Attach a GPU
resolver with `AnimationSystem::attach_gpu_resolver()`; without one, GPU choices fall back to the CPU (flag `FALLBACKS`,
logged once). The default policy picks by screen coverage (every frame, every 2nd, every 4th, skipped).

### 1.6 Hot reload

The asset manager reloads (its `AssetHotReloader` watches the sources and cooks them again, or the application calls
`AssetManager::reload()`); call **`AnimationLibraryAssets::update()`** after each `pump()`, outside the system's `update()`: it
hands every reloaded asset to `AnimationLibrary::reload_asset(contents, blob)`. The new version's clips are replaced behind
their handles (matched by name, the same skeleton); characters rebind at the next update (`report.rebound`, flag
`CLIPS_REBOUND`). A changed skeleton is refused (`AssetReloadResult::REFUSED`): create the characters again. Skins and meshes
are not reloaded; textures baked by the GPU resolver from a reloaded clip keep the old frames until baked again. Until AM9.7
the library polled its own files (`add_asset_file()`, `poll_changes()`, Debug builds only).

### 1.7 Logging, telemetry, profiling

- **Log records** (`gfx.core.log`, a sink of your own with `set_log_sink()`): events dropped, budget demotions, fallbacks,
  reloads and their failures, ragdoll falls and resets — each logged when it starts, not every frame it lasts.
- **The frame report**: characters per path, evaluated, kept, skipped, texture-played, CPU- and GPU-skinned, demoted,
  fallbacks, transitions, clips sampled, events (dropped), adapted characters, probes cast, characters rebound, problems.
- **Profiler** (`ProfilerCategory::ANIMATION`): scopes "Animation: update", "…: choose paths", "…: characters", "…: events",
  "…: probes", "…: ragdoll controllers", "Animation GPU: prepare/record/bake a clip"; counters "Animation: characters
  evaluated".
- `ActiveRagdollController::report()`: fallen, reset, clamped parts, saturated muscles, the largest orientation error.

## 2. Active ragdolls: tuning

An active ragdoll is a ragdoll whose parts are driven toward the animated pose by **muscles** (stable PD torques in joint
space), optionally held up by a labelled **root assist**. Each parameter, its effect and what goes wrong when it is off:

| Parameter | Default | Raise it for | Too high | Too low |
|---|---|---|---|---|
| `MuscleSettings::frequency` (Hz) | 6 | stiffer, more precise following | capped at `muscle_frequency_limit` × step rate: beyond it light parts oscillate | sluggish, limbs lag the animation |
| `MuscleSettings::damping_ratio` | 1 (critical) | less overshoot | slow return | wobbling limbs |
| `MuscleSettings::strength` (N·m) | 400 | holding heavy subtrees, resisting hits | hits barely move the part | the part sags (saturated: `report().saturated`) |
| `muscle_frequency_limit` | 0.05 | — | 6 Hz muscles on 60 Hz steps kept a forearm oscillating at 162 rad/s (reference backend) | soft muscles |
| `impact_strength` | 0.2 | a harder stagger | — | — |
| `impact_falloff` | 0.5 | the hit spreading further up and down the body | — | — |
| `recovery_time` (s) | 1 | a longer stagger | — | — |
| `root_assist_force` (N) | 0 | standing without balance control | the body floats against hits | the body sags; 0: no assist |
| `root_assist_torque` (N·m) | 0 | staying upright after a hit | the body turns back too fast | the body tips over (found fallen) |
| `root_position_frequency` / `root_orientation_frequency` (Hz) | 2 / 4 | snappier recovery | jitter | slow recovery |
| `maximum_angular_speed` (rad/s) | 40 | violent reactions | parts spin and joints separate | reactions look clamped |
| `separation_limit` (m), `separation_steps` | 0.1, 10 | — | broken joints go unnoticed | resets on hard hits |
| `fall_tilt` (rad), `fall_height` (fraction) | 1.0, 0.5 | staying active longer | a fallen body keeps pushing | a stagger counts as a fall |

Rules found while building it (each a defect traced and fixed; [animation-design.md §10 "A9 as built"](animation-design.md)):

1. **Gains proportional to inertia tensors.** A scalar inertia about the error's axis with damping on every axis spun the arms
   up at 11 rad/s in one step when the error became a twist along the bone.
2. **Free parents move with reduced masses.** The pelvis has no fixed pivot: counting its children's whole masses made its
   gains four times too stiff (a two-step oscillation tripling every step).
3. **A muscle carries the weight below its joint**; the root assist carries the whole body's. Otherwise the body sinks.
4. **The root assist acts on the whole body as a uniform field** (each part its mass's and inertia's share): on the pelvis alone
   it could not stop a 70 kg body after a chest hit.
5. **Clamp speeds relative to the body, not only angular speeds**: a flung forearm otherwise comes back spinning through its
   joint.
6. **Keep muscle frequencies well below the step rate** (`muscle_frequency_limit`).

A GTA-style reaction: hit → `controller.hit(part, point, impulse)` (the part weakened, a `RagdollHit` for the game's stagger
animation) → the muscles follow the stagger pose while they recover → on `report().fallen` go passive (`set_mode(PASSIVE)`),
wait for `ragdoll.at_rest()`, `get_up_transform()`, blend back with `RagdollBlendController::deactivate()`, `recover()`.

## 3. Production checklist

- [ ] Assets imported at build time; the `.gfxanim` major version matches the runtime (refused otherwise).
- [ ] Every graph written in code builds with `make_animation_graph` (problems are compile errors); graphs loaded at run time
      checked with `graph_problems()`.
- [ ] Characters created at load time (`create_character` allocates; `update()` does not).
- [ ] A log sink installed; `AnimationFrameReport::problems` watched in telemetry.
- [ ] Ragdolls on their own collision layer, left out of the ground probes' layers.
- [ ] `run_probes()` and `RagdollSystem::before_step()` between physics steps.
- [ ] GPU resolver capacities sized for the crowd (refused by name past the device's limits; palettes past a frame's capacity
      are skinned on the CPU).
- [ ] The CPU budget (`cpu_evaluation_budget`) set for the target frame time; priorities set for heroes.
- [ ] Active ragdolls: the root assist labelled as such in the game's design; muscle frequencies within the step rate's limit.
- [ ] Assets through the asset manager: `AnimationLibraryAssets::update()` after each `pump()` for hot reload.

## 4. Known limitations

- **Hot reload** replaces clips only (skeletons refused, skins and meshes not reloaded; baked textures keep old frames).
- **Ground under a foot is a plane** from one probe at the ankle; a swing foot reads its probe one frame late, so a few
  ankle-frames dip at step edges (the sample: 9 of about 50 000, at most 9 cm).
- **Stairs are reported, not stepped**: the graph chooses the clip; no stair-specific foot trajectories.
- **No balance by stepping** for active ragdolls (a standing active ragdoll needs the root assist); the fall is judged from the
  root's tilt and height, not from the support polygon; muscles work in joint space only.
- **Physics joints have no drive toward an orientation**: muscles are explicit torques, so their stiffness is bounded by the
  step rate (`muscle_frequency_limit`).
- **GPU skinning on integrated GPUs** misses the 0.5 ms budget for 500 characters × 5 000 vertices (Intel UHD: 5.6–8.1 ms).
- **The sample's characters are generated mannequins drawn as bones**; no CC0 humanoid asset is shipped.
- **assimp's readers are not hardened**: its glTF reader is guarded by cgltf, but its Collada reader crashes on some damaged files
  (found by the long fuzz campaign). Import through the build-time tool (its own process), and in process only trusted files.
- **MinGW GCC only** so far (no MSVC, Clang or Linux builds yet), as the rest of the project.
