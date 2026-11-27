# Animation on the GPU — design

Request (user, 2026-11-24): *"After everything is finished, I want to move most of the things to the GPU: animations shall be
handled by GPU (no CPU threads usage, if possible), IK should be on the GPU, adaptative animation also on the GPU and active
ragdolls there as well."* With it: *"the default for the project should always be XPBD on the GPU"* and *"always select the
recommended approach"* — the decisions below are taken as recommended (§3), and the phases (§5) are built in order.

## 1. Where the request meets the code (2026-11-26)

| Part | Today | On the GPU |
|---|---|---|
| Graph control (state machines, transitions, parameters, sync groups, root motion, events) | `AnimationGraphInstance::update()` on the job scheduler, per character | stays on the CPU: microseconds per character, branchy, and the events and root motion the game reads are made there; one thread is enough for thousands (§3 D1) |
| Pose evaluation (clip sampling, blends, layers, additives, crossfades, inertialization, snapshots) | `evaluate()` recursion on pose buffers (SoA), per character, on jobs | a **pose program** per character (the graph's evaluation as a list of commands) run by a GPU interpreter: a workgroup per character, an invocation per joint (§4.1) |
| Local to model, palette | `local_to_model()` (SIMD), palette written by the CPU jobs into the resolver's per-frame region | GPU: by depth levels in the same workgroup, the palette written where the skinning pass reads it — no CPU pose at all |
| Skinning | GPU compute pass (A4), palettes from the CPU | unchanged, its palettes from the evaluation pass |
| Texture playback (A5) | GPU, no CPU work | unchanged |
| IK (two-bone, FABRIK, full-body DLS) | CPU (`gfx.animation.inverse_kinematics`) | two-bone and FABRIK chains and look-at in a GPU pass on the local pose; full-body DLS stays on the CPU (§3 D5) |
| Adaptive movement (probes, feet, pelvis, slopes, stairs, balance) | CPU (`ProceduralPosePipeline`), probes through `PhysicsGroundProbe` (CPU queries) | probes as **GPU batch queries** of the GPU physics world (no readback), the layers in a GPU pass, legs by GPU two-bone IK |
| Ragdolls (kinematic follow, activation, read back) and active ragdolls (stable PD muscles, root assist, guards) | CPU, through the physics interface (edits, then the world's step) | a bridge between the animation's GPU poses and the GPU physics world's body buffers: kinematic targets written and poses read on the GPU; muscles computed on the GPU from the bodies' states, their torques written into the world's torque arrays before its step |
| Physics default | Box3D in the examples, the factory's caller choosing | GPU XPBD everywhere a default is made (after the rest: §5 AG7) |

## 2. Goals and non-goals

- **The CPU's work per GPU-evaluated character is its graph's control only**: no sampling, blending, palette, IK, probe or
  ragdoll math on the CPU, no readback in a frame. Measured: a crowd's CPU time per frame and its GPU time.
- **Bit for bit with the CPU reference** where the CPU does the same math (sampling, blends, local to model, two-bone IK): the
  same operations in the same order, `precise`, as A4's skinning and G2's trees reached; where the GPU's floating point
  differs (transcendentals), the tolerance is measured and documented.
- **Every path keeps working**: CPU evaluation stays the reference and the fallback (devices without the GPU path, characters
  the game reads poses of on the CPU, the full-body DLS solver); the execution policy picks per character.
- Not a goal: running the graph's state machines on the GPU (they are tiny, branchy and produce what the game reads).

## 3. Decisions (recommended, taken)

- **D1 Control on the CPU, math on the GPU.** `AnimationGraphInstance::update(seconds, …, evaluate_pose = false)` already
  advances transitions, weights, times, root motion and events without a pose; a new `emit_program()` writes the evaluation
  as commands. The system runs the control of GPU-evaluated characters on the calling thread (no jobs) — "no CPU threads".
- **D2 A new joint source**, `JointSource::GPU_EVALUATION`, chosen by the policy (or forced) when a GPU evaluator is attached,
  the character is skinned on the GPU and no CPU consumer needs its pose (ragdoll on the CPU path, CPU IK, CPU procedural
  layers, pose readers). Its palette comes from the evaluation pass; `Character::local_pose()` is not updated (documented).
- **D3 The pose program**: per character a list of 16-byte commands over pose registers (per-character scratch in a device
  buffer: joints × registers × 48 bytes): `SAMPLE(clip, time, register)`, `BLEND(first, count, weights, register)`,
  `OVERRIDE(base, layer, weight, mask)`, `ADD(base, additive, weight, mask)`, `INERTIALIZE(register, offsets, time,
  duration)`, `SNAPSHOT(register)`, `HISTORY(register, machine)` — the CPU recursion's operations in its order. Weights,
  times and masks are the command's operands; the program and its operands are written into a per-frame region.
- **D4 Clips on the GPU**: each clip's records (ClipTrack 24 B, keys, the smallest-three rotations) uploaded once into a
  device buffer (the `.gfxanim` sections as they are); sampling by binary search of the key (no cursors: the result is the
  same, cursors only speed up the CPU's search).
- **D5 IK on the GPU**: two-bone (closed form, pole, bend limits, softness), FABRIK chains (≤ MAXIMUM_FABRIK_JOINTS, with
  limits projected) and look-at, as commands after the pose (`TWO_BONE`, `FABRIK`, `LOOK_AT`) with targets in the per-frame
  region; the full-body DLS solver (dense systems, Cholesky, active sets) stays on the CPU.
- **D6 GPU probes**: `gfx.physics.gpu_xpbd` gains **batch queries recorded into the application's command buffer** (rays and
  sphere casts against the world's trees, results in a device buffer, optionally copied back) — the batch API follow-up of
  G8 §D7; the animation's GPU probes record them between the world's steps and read the results on the GPU. Other backends:
  the CPU probes stay.
- **D7 Adaptive movement on the GPU**: the procedural pipeline's math per character (feet by the ground's height, planted
  locks, pelvis, slope lean, stairs, balance) as commands reading the probe results, legs by the GPU two-bone IK.
- **D8 Ragdolls on the GPU**: a bridge target **`gfx::animation_gpu_physics`** (animation GPU + the GPU physics backend, the
  one place both meet): kinematic follow targets written from the GPU pose into the world's kinematic targets, the ragdoll's
  pose read from the world's bodies into a pose register; requires the GPU world to expose its body buffers and a hook
  recording passes before its step (`GpuXpbdWorld` access, documented as backend-specific).
- **D9 Active ragdolls on the GPU**: the stable PD muscles (reduced inertia gains, weight carried, root assist, guards) as a
  pass reading the bodies' states and writing torques into the world's torque arrays before its step (the step's own
  integration applies them); falls and resets reported back through a small counts buffer read with the world's readback.
- **D10 Measured, not assumed**: each phase measures CPU time per character and GPU time per pass against the CPU path, and
  keeps the CPU path as the reference in tests (bit for bit where D2's reference allows).

## 4. Design

### 4.1 The evaluation pass (`gfx.animation.gpu:evaluation`)

- `GpuPoseEvaluator` (owned by the GPU resolver when attached): static clip data per `AnimationLibrary` clip (uploaded on first
  use, replaced on hot reload), skeleton data (parents, rest pose, inverse binds, depth levels), per character registers and
  histories (inertialization offsets, the last two poses) in device buffers, a per-frame region with programs and operands.
- `evaluate.comp`: workgroup = character, invocation = joint (≤ 256 joints: the skinning pass's limit), loop over the program
  (barrier after each command: registers are written by joint and read by joint, so only commands reading other joints —
  local to model, IK — need more), then local to model by depth levels (parents first, a barrier per level), then the palette
  (model × inverse bind) where the skinning pass reads it and the model pose where IK and the ragdoll bridge read it.
- The CPU writes per GPU character: program, operands, root transform; the system's report counts GPU-evaluated characters.

### 4.2 IK, adaptive movement, ragdolls

Commands after the pose (IK, adaptive layers) read the model pose and write the local pose, then the local-to-model and
palette stage runs again for the joints they moved (by depth levels). Probes (D6) are recorded before the evaluation pass in
the same submission; the ragdoll bridge (D8/D9) records its passes into the GPU world's step through its hook.

## 5. Phases

| Phase | Content | Done when |
|---|---|---|
| AG0 | Clips and skeletons on the GPU; `GpuPoseEvaluator` with SAMPLE / BLEND / OVERRIDE / ADD / SNAPSHOT, local to model, palette; `JointSource::GPU_EVALUATION` in the system and the policy; the graph's `emit_program()` | GPU poses = CPU poses bit for bit for every node kind but inertialization; a crowd on the GPU path skinned with no CPU pose |
| AG1 | INERTIALIZE and HISTORY (per-character offsets and histories on the GPU); crossfades | state machine transitions bit for bit |
| AG2 | GPU IK: TWO_BONE, FABRIK, LOOK_AT commands | equal to the CPU solvers within measured tolerances |
| AG3 | GPU batch queries in the GPU physics backend (rays, sphere casts recorded into a command buffer) | equal to the backend's own queries |
| AG4 | Adaptive movement on the GPU (probes → feet, pelvis, slopes, stairs, balance → legs) | the street's walkers adapted on the GPU, ankles over the ground |
| AG5 | Ragdolls on the GPU (bridge target, kinematic follow, activation, pose read back) | the street's knocks with no CPU ragdoll work |
| AG6 | Active ragdolls on the GPU (muscles, root assist, guards, falls) | the street's staggers with no CPU muscle work; random hits never break a ragdoll |
| AG7 | GPU XPBD the default physics backend (examples, launch configurations, docs); the street on the GPU path measured | every default names GPU XPBD; measurements in PERFORMANCE.md |

## 6. As built

### AG0 as built (2026-11-26)

- **The program.** `gfx.animation.graph`: `PoseCommand` (16 bytes, the GPU's layout: kind, output register, input register or
  count, operand, value), `PoseProgram` (commands, BLEND weights and the register each applies to, masks, the snapshot, registers
  used), `AnimationGraphInstance::emit_program()` — `evaluate()`'s recursion with the same registers (a blend's input i in output
  + i, a layer in output + 1, a crossfade's source in output + 1), each pose operation a command: CLIP → SAMPLE (slot, time),
  BLEND / blend spaces → their weighing inputs then BLEND (fewer than two: none), LAYERS → OVERRIDE (`override_layer()`) or
  ADDITIVE (`blend_poses()` of the base and the layer), ADDITIVE → ADDITIVE, POSE_SNAPSHOT → SNAPSHOT, crossfades → the source
  then BLEND (source first, as `evaluate_machine()`); false for an inertializing machine (AG1) or past `MAXIMUM_POSE_COMMANDS`
  128, `MAXIMUM_POSE_WEIGHTS` 256, `MAXIMUM_POSE_REGISTERS` 16. `evaluate_pose()` evaluates the last update's pose on the CPU
  (the fallback). Enumeration `PoseCommandKind`, `JointSource::GPU_EVALUATION`, constant `NO_POSE_MASK`.
- **The system** (D1, D2). `GpuSkinningConnection::register_evaluation(character, skeleton, slot clips)` (after
  `register_character()`, at creation and when a resolver is attached) and `submit_program(character, path, program, morph
  weights) noexcept`, both defaulted to "no" (other connections compile unchanged). GPU_EVALUATION characters are worked on
  the **calling thread** (their graph's control only: `update(…, evaluate = false)`, `emit_program()`, `submit_program()`); the
  others on the scheduler as before. Refused (an inertializing transition, a full frame, stale clips after a reload): the pose is
  evaluated on the CPU and goes the CPU path, counted in `fallbacks`. `AnimationFrameReport::gpu_evaluated`;
  `CharacterView::gpu_evaluation`; `DefaultExecutionPolicyDescription::gpu_evaluation` (true: where the bands evaluate,
  characters the resolver can evaluate, skinned on the GPU, whose pose is not read on the CPU are GPU_EVALUATION every frame);
  `CharacterDescription::needs_cpu_pose` + `Character::set_needs_cpu_pose()` (procedural layers imply it). A GPU_EVALUATION
  character's `local_pose()` / `model_pose()` / `palette()` are not updated (documented): `palette_of()` says where the GPU
  wrote its palette.
- **The resolver** (`gfx.animation.gpu`). Blobs (one device-local buffer each, staged and copied by `prepare()`): skeletons
  (parents, depth levels, rest pose), skins (joints, inverse binds), clips (per joint a translation / rotation / scale channel:
  key count, first time, first value, interpolation | quantized | range; the times, exact values, 16-bit words and ranges as the
  clip stores them). Per frame in the frame region: a job (16 words) per character and its program with operands (weights,
  register bytes, mask weights per joint, the snapshot, the slot → clip buffer table); registers in a device-local scratch
  buffer (registers × 10 floats × joints per character). Description: `evaluation_words` (2^20) and `evaluation_registers`
  (2^22 floats); statistics `characters_evaluated`, `blobs_uploaded`. `record()`: the evaluation dispatch (one workgroup per
  job), a compute barrier, the skinning dispatch (unchanged, its palettes read where the evaluation wrote them).
- **The shader** `pose_evaluation.comp`: workgroups of 64 looping over the joints; each invocation runs the whole program for
  its joints (a command touches its joint of its registers only: no barrier between commands); keys found by binary search
  (the CPU's cursors only speed up its search: same key); then register 0 → `to_affine()` into 12 KiB of shared memory, model
  space by depth levels (a barrier per level), the palette (model × inverse bind) written into the frame region. Every
  operation in the CPU's order with `precise`, cglm's quaternion product and normalization order included.
- **Deviations.** (1) **Not bit for bit** (§2 said "bit for bit where the CPU does the same math"): Vulkan does not require
  square roots and divisions to be correctly rounded, and quaternion normalization, key fractions and blend averages use them —
  measured palettes within 4.8e-7 (Intel) and 8.3e-7 (RTX 5060), 64–67 % of elements equal bit for bit, skinned positions
  within 6.5e-7 m (the tests allow 2e-5 and 5e-5). (2) Inertializing transitions are evaluated on the CPU until AG1, and since
  GPU-evaluated characters keep no pose history their offsets are zero there (a cut): AG1 keeps the histories on the GPU. (3)
  A hot reload costs GPU-evaluated characters one frame on the CPU (the resolver sees the library's new generation in
  `begin_update()`, refuses programs, and `prepare()` makes the clips' blobs again, the old buffers kept for the frames in
  flight).
- **Measured** (500 characters of 23 joints, 5 000 vertices, two clips blended; profile build, validation on): the update on
  the CPU 0.30 ms on 6 worker threads for CPU evaluation → 0.19 ms on the calling thread alone for GPU evaluation; the GPU
  passes (evaluation + skinning) 0.54 → 0.79 ms on the RTX 5060 (evaluation ≈ 0.25 ms), 8.1 → 7.9 ms on the Intel GPU
  (skinning-bound).
- **Tests** (`gfx_animation_gpu_tests`, × 2 GPUs): `GpuEvaluationTest.PosesOfEveryNodeKindAreTheCpusWithinRounding` (exact,
  quantized, step, linear and cubic keys, additive clips, 1D and 2D blend spaces, a masked override layer, an additive layer
  and node, two crossfades, a snapshot, an inertializing transition counted as fallbacks; palettes and skinned positions vs
  the CPU reference over 95 frames), `ClipsReloadedFromDiskAreEvaluatedFromTheirNewData` (Debug),
  `ThePolicyChoosesTheGpuUnlessThePoseIsReadOnTheCpu`, `MeasurementOfAGpuEvaluatedCrowd`;
  `GpuSkinningTest.FramesAllocateNothingAfterTheFirst` now with two GPU-evaluated characters (0 allocations). Test shader
  `copy_words.comp` reads the frame region back.

### AG1 as built (2026-11-26)

- **Commands** `INERTIALIZE` (a state machine's offsets: taken from its history when the transition starts — flags "starting"
  and "has a history", the velocity rate from the previous update's seconds — then decayed onto the register at the time since
  the last pose shown) and `HISTORY` (the register shifted into the machine's last two poses). `emit()` of a state machine now
  mirrors `evaluate_machine()` whole: the current state, the crossfade or the inertialization, the history; `PoseProgram::
  machines` lists the machines it evaluated (`MAXIMUM_POSE_MACHINES` 32).
- **Histories follow the evaluation.** `AnimationGraphInstance::update_for_program()` (no pose here; the machines' history flags
  kept while programs keep the histories, started over when the evaluation moved to the GPU) and `program_accepted(program)`
  (the flags `evaluate_machine()` would set: pending inertializations started, histories valid). `update(…, true)` and
  `evaluate_pose()` start the histories over when programs kept them (the CPU's copies are stale); the previous update's
  seconds are kept for the evaluation (`m_evaluation_seconds`: `evaluate_pose()` after an update uses what an evaluating update
  would have used). `state_machine_count()`.
- **GPU storage.** `register_evaluation(…, state_machines)`; per character 38 floats per joint per state machine (last pose,
  the one before, offsets and velocities) in a device-local history buffer kept from frame to frame (`evaluation_histories`,
  2^22 floats; ranges first fit, freed when the character is released or registered again); job words 12–13; the shader ports
  `rotation_vector()`, `from_rotation_vector()`, Bollo's `inertialize()` and `inertialize_vector()` in the CPU's order.
- **Measured**: the every-node test now evaluates the inertializing transition on the GPU too (no fallback): palettes within
  1.2e-6 (Intel) and 9.2e-7 (RTX 5060), positions within 1.3e-6 m over all 110 frames.

### AG2 as built (2026-11-26)

- **IK in the system** (it had none: applications ran the solvers on CPU poses). `InverseKinematicsChain` = `std::variant<
  TwoBoneDescription, FabrikDescription, LookAtDescription>`; `CharacterDescription::inverse_kinematics` (at most
  `MAXIMUM_CHARACTER_CHAINS` 8, joints checked at creation) and `Character::set_ik_target(chain, target, weight)` (model space;
  weight 0: off). After the graph's pose and the adaptive layers, the chains with a weight are solved in order: on the CPU by
  their solvers on the adapted pose (`local_pose()` returns it), for GPU_EVALUATION as program commands `TWO_BONE`, `FABRIK`,
  `LOOK_AT` whose operands (the description and the target) are program weights (`MAXIMUM_POSE_WEIGHTS` now 1024). A FABRIK
  chain with a collision check keeps its character on the CPU (it counts as a CPU pose need).
- **New CPU solver** `LookAtSolver` (`LookAtDescription`: up to `MAXIMUM_LOOK_AT_JOINTS` 4 joints with weights, a forward axis
  of the last joint, a maximum angle): joint after joint, the direction to the target — kept within the maximum angle of where
  the last joint looked before the solve — measured from the current pose, the joint taking its weight's fraction of the turn
  in model space; the solve's weight blends the rotations. (A first version limited each joint's turn on its own: a target
  behind turned 2.2 rad for a 1.2 rad limit — caught by its unit test.)
- **The shader**: the final local pose goes to shared memory (10 more KiB: 22 KiB with the model rows, checked against the
  device), the first invocation runs the IK commands in order — the CPU's `compose()`, `model_transform()`, `rotate()`,
  `from_rotation_between()`, `interpolate()` (slerp), `swing_twist()`, `project_onto_limit()`, the two-bone law of cosines with
  pole and soft reach, FABRIK's passes and rebuilds, look-at — then the local matrices and model space as before.
- **Deviations.** (1) FABRIK's refinement of limited chains (`FullBodySolver` over the chain, one position effector: a 3 × 3
  damped system) solves in single precision on the GPU (the CPU in double). (2) Iterations stop on the reach threshold, which
  the GPU's rounding may cross an iteration apart from the CPU: both then reach the target equally well by different poses (a
  2.6 cm difference on one frame in 90 on the RTX 5060, none on Intel); the test checks FABRIK by the effector's distance to
  the target (within 1 mm of the CPU's) and allows such frames (≤ 10 %).
- **Measured** (tests, × 2 GPUs): two-bone within 3.6e-6 of the CPU's palettes, look-at within 6e-7, FABRIK within 5.9e-4
  but those frames. 500 characters with two-bone legs and a look-at head: the update 0.46 ms on 6 worker threads (CPU
  evaluation and IK) → 0.25 ms on the calling thread (GPU), the RTX 5060's passes 0.82 → 0.86 ms (the IK of 1 500 chains:
  0.04 ms); the Intel GPU's 6.1 → 10.1 ms (one invocation per character solving its chains in turn is slow there).
- **Tests**: `InverseKinematicsTest.LookAtChainsTurnTheirLastJointTowardTheTargetWithinTheirAngle`;
  `GpuEvaluationTest.InverseKinematicsChainsAreTheCpusWithinRounding` (two-bone toward a pole with an orientation, a FABRIK
  spine with swing-twist and hinge limits and targets in and out of reach, a look-at; each alone then together, 180 frames);
  the crowd measurement with chains.

### AG3 as built (2026-11-26)

- **API** (`gfx.physics.gpu_xpbd`, exported partition `:settings`): `GpuQueryBatchDescription` {requests buffer and
  offset (a count word in a 16-byte header, then 64 bytes per request: origin, length, unit direction, radius — 0 a ray, else
  a sphere cast —, the filter's category and mask (64 bits each), group, flags bit 0 "answered"), results buffer and offset
  (48 bytes each: hit, collider slot, distance along the direction, sub-shape; point; normal), capacity ≤
  `GPU_XPBD_MAXIMUM_BATCH` 4096}; abstract `GpuWorldServices` {`set_query_batch()`, `wait_before_next_step(semaphore,
  value)`, `step_signal()`}; `gpu_world_services(PhysicsWorld&)` (null for other backends: `dynamic_cast` through
  `SteppedWorld::world_backend()`). `GpuXpbdBackend` implements it. Constants `GPU_XPBD_BATCH_HEADER_BYTES` 16,
  `_REQUEST_BYTES` 64, `_RESULT_BYTES` 48, `_PAIRS_PER_REQUEST` 8.
- **In the step** (not recorded into the application's command buffer as D6 said: the world's buffers stay on its own
  queue and thread): `record_step()` records the batch after the triggers' passes — the moving tree of the step's poses
  (unless the triggers rebuilt it), a template query (the buffers, the first region instance and record, the first sphere
  record), `query.comp`'s new modes 10 (clear the per-request keys and results), 11 (per request: mode 0's tree walk, its
  sphere's record written), the narrow phase's mid phase over every request's pairs, 12 (per pair: its pieces tested,
  its best, `atomicMin` of the request's nearest distance bits), 13 (ties: the smaller collider slot) and 14 (the winner
  writes the request's result, a cast's fraction times its length). A resting step (RESTING_STEPS) runs the batch alone.
  Per request a region instance (the solver reserves `1 + capacity` instances after the triggers': `reserve_query_regions()`)
  and two shape records (region, sphere) added once per capacity. The first submission after `wait_before_next_step()`
  waits for the given value.
- **Deviations.** (1) Run by the world at its steps' end, not recorded by the application (D6). (2) Requests and results
  buffers written or read by another queue family must be made `SharingMode::CONCURRENT` (documented). (3) Past
  `capacity × GPU_XPBD_BATCH_PAIRS_PER_REQUEST` pairs or the narrow phase's pieces, hits are missed (no per-request
  overflow flag yet: ground probes need few).
- **Test** `GpuXpbdEventTest.QueryBatchesAnswerAtTheEndOfEachStepAsTheBackendsQueries` (× 2 GPUs × 2 solver modes): 256
  rays and sphere casts over the query scene of every shape kind (some filtered to LAYER_3, some not answered), twice:
  every result equals the backend's own query (hit, collider, distance within 1e-5, sub-shape, normal within 1e-5). Found
  while writing it: the backend's GJK normals are not exactly unit length (a cylinder hit's 2e-4 short), so normals are
  compared component by component.

### AG4 as built (2026-11-26)

- **The command** `ADAPT` (`PoseCommandKind::ADAPT`): `AnimationSystem::append_adaptive()` writes the rig, the settings, the
  world transform, the motion's velocity and the seconds as 58 program weights (then 8 the resolver fills: the character's
  probe slots, the filter's words, its group, its state slot, whether results exist); appended before the IK chains (the CPU
  order: adaptive layers, then chains). The evaluation pass's first invocation runs `ProceduralPosePipeline::apply()` ported
  (feet by the ground's height relative to the base, planted locks and releases, the pelvis drop by what each leg lacks within
  its firm reach, the critically damped springs, the capture point against the planted soles' convex hull, the lean, the feet's
  tilt, the legs' two-bone IK — `two_bone()` now takes its arguments, `solve_two_bone()` reads operands —, stairs), then after
  every command `gather_probes()` from the final pose into the probe requests.
- **Per character on the GPU**: 70 floats of adaptive state (feet: planted, locked, ground point and normal, last animated
  ankle; the pelvis and balance springs; stairs) in a device-local buffer, a slot taken on first use and cleared before the
  pass; 8 probe requests and results. The ADAPT outputs (pelvis offset, stairs, step height, balance shift, feet planted and
  on the ground) go into the job (job words 16–23: `JOB_WORDS` 24) and are read back when the frame region comes round
  (`frames_in_flight` frames later; a HOST barrier after the passes): `GpuSkinningConnection::procedural_output()`, which
  `Character::procedural_output()` returns for GPU-evaluated characters.
- **Resolver**: `GpuAnimationResolverDescription::adaptive_characters`; `probe_buffers()` (requests and results, CONCURRENT);
  `connect_probes(filter words, group)` / `disconnect_probes()`; `adapts_on_gpu()` (a new connection virtual, default false):
  while it is true, characters with adaptive layers no longer count as needing a CPU pose (the default policy may choose
  GPU_EVALUATION) and `run_probes()` skips those GPU-evaluated. Each frame `record()` clears the requests (the count word =
  every slot; unanswered unless an ADAPT command flags them) and new slots' state before the pass.
- **Bridge** `gfx::animation_gpu_physics` (`import gfx.animation.gpu_physics;`, D8; built with the GPU resolver, the physics
  bridge and the GPU backend): `GpuGroundProbes(resolver, world, {layers})` registers the resolver's probe buffers as the
  world's query batch (filter: every category, the layers as the mask — as `PhysicsGroundProbe`), `before_step(semaphore,
  value)` makes the next step wait for the frame that wrote the probes, `results_ready()` is the wait of a frame reading them.
- **Timing**: a GPU-adapted character's probes are written at the end of frame N from its final pose, its world transform and
  its velocity over a frame, answered at the end of step N, read by frame N + 1 — what the CPU path does when `run_probes()` is
  called before the characters move (it gathers from the last frame's pose); an application moving characters before
  `run_probes()` casts the CPU path's probes a frame of motion further ahead.
- **Test** `gfx_animation_gpu_physics_tests` (× 2 GPUs): `GpuAdaptiveTest.CharactersAdaptedOnTheGpuAreTheCpusWithinRounding`
  (a CPU-adapted reference with `PhysicsGroundProbe` on the BACKEND engine and a GPU-adapted character walking over the floor
  and a step on one GPU world, 240 frames: palettes within 1.4e-6 on Intel on every frame; on the RTX 5060 within 1e-6 but one
  frame at 5.3e-4 — nearly straight legs, where the two-bone solver's arc cosine amplifies a difference of 1e-7 —; the outputs
  read back two frames later equal the CPU's), `WithoutAGpuWorldAdaptiveCharactersStayOnTheCpu` (no world connected: CPU
  evaluation; a CPU world or a resolver without adaptive characters refused).

### AG5 as built (2026-11-26)

- **The GPU world's body feed** (`gfx.physics.gpu_xpbd`): `GpuWorldServices::set_body_feed(GpuBodyFeedDescription{entries,
  states, capacity})` — buffers another GPU pass writes (a count word in a 16-byte header, then 128 bytes per entry: the body's
  slot, flags (1 kinematic target, 2 force and torque, 4 angular velocity, 8 linear velocity of the frame's origin, 16 pose),
  its center of mass in its frame, the target or pose, force, torque, velocities) and states it exports (64 bytes: the frame's
  position, orientation, origin velocity, angular velocity). `body_feed.comp` mode 0 runs after the patches at the step's
  start (before the backup a replay restores; a driven body's sleep timer restarted), mode 1 after the batch at its end; a
  world with a feed takes no resting step. `GpuWorldServices::body_slot(RigidBodyHandle)`. Constants GPU_XPBD_MAXIMUM_FEED
  4096, GPU_XPBD_FEED_HEADER/ENTRY/STATE_BYTES 16/128/64.
- **The resolver** (`GpuAnimationResolverDescription::ragdoll_parts`): `feed_buffers()` (entries and states, CONCURRENT),
  `register_ragdoll(character, parts)` (GpuRagdollPart: joint, body slot, center of mass as a dynamic body; feed entries by
  first fit), `release_ragdoll()`, `set_ragdoll_simulated()`, `set_ragdoll_blend(weight, part weights)`; a ragdoll's block
  in the frame (job word 14: parts, first entry, flags FOLLOW/READ, the blend weight, the character's world transform — the
  system now sets `PoseProgram::world` —, per part joint, slot, center (0 while kinematic: the GPU world's kinematic bodies
  have their centers at their origins) and weight); `record()` fills the entries with 0xFFFFFFFF each frame (no body named).
- **The evaluation pass**: after the IK commands, each part's entry from the evaluated pose (`RagdollInstance::follow()`'s
  `in_world()` target while kinematic, the body alone while simulated), then by the first invocation, once a step exported
  the states and the blend weight is positive, `read_pose()` (parents first, each part's joint in its parent joint's frame
  from its body's state) and `RagdollBlendController::blend()` into the final local pose, before model space and the palette.
- **Ragdolls**: `RagdollInstance::part_mass_properties()` / `part_center_of_mass()` (the collider's, as a dynamic body: kept by
  the builder), `activate_in_place()` (dynamic where the bodies are, moving as they moved: the GPU world's state read back is
  what the activation patch sends); `RagdollBlendController::joint_weight()`.
- **Bridge** `GpuRagdollFeed(resolver, world)` (gfx.animation.gpu_physics; links gfx::animation_physics now): `add(character,
  ragdoll)` (slots through `body_slot()`), `remove()`, `activate()` / `deactivate()` (in place, the resolver told),
  `set_blend(character, ragdoll, controller)`, `before_step()` / `results_ready()` (as GpuGroundProbes'). No CPU ragdoll work
  per frame: the targets, the bodies' states and the blend never touch the CPU.
- **Deviations**: activation keeps the bodies where the feed put them (the CPU's `activate()` puts them at the animated pose of
  the frame, a frame of animation further); a frame the character is evaluated on the CPU (a refusal, a reload) its ragdoll is
  not driven (kinematic bodies keep their velocities); the blend of joints without a part is skipped (the CPU interpolates
  them with themselves: one unit in the last place).
- **Test** `GpuAdaptiveTest.RagdollsFollowTheGpuPoseAndAreShownFromTheirBodies` (× 2 GPUs): a CPU-evaluated character with
  its ragdoll driven by the CPU's code and a GPU-evaluated one driven through the feed, 12 m apart on one GPU world: while
  following, every body within 1.9e-6 of the other's (12 m apart); activated at frame 30, the GPU-shown palette equals
  the CPU's reconstruction from the driven ragdoll's bodies (read_pose + blend) within 9.5e-7 (Intel) and 1.2e-6
  (RTX 5060) over 199 frames (with the read-back disabled it fails at the activation — checked); both ragdolls fall.
  `GpuRagdollsNeedAGpuWorldAndRoomInTheFeed` (refusals, room, checks).

### AG6 as built (2026-11-26)

- **The muscles in the evaluation pass**: `drive_muscles()` — `ActiveRagdollController::compute()` then `apply()` ported — by
  the first invocation after the feed entries are written, before the pose read back: the bodies' states exported by the
  last step and the evaluated pose (its part joints' model rotations now and last frame, kept per feed entry in the
  resolver's ragdoll state buffer, 8 floats: the rotation, whether set; on the first entry the steps separated, the fall,
  the standing height); the guards (non-finite states or joints separated `separation_steps` in a row → the bodies reset to
  the evaluated pose at rest: the feed's POSE flag; angular speeds and speeds relative to the body clamped: its ANGULAR and
  LINEAR flags), the fall (tilt or height: limp until `recover`), the stable PD muscles on the pair's reduced inertia shares
  with the weight below each joint carried, the root assist's uniform field; forces and torques into the entries (FORCES).
  Scratch in `model_rows` (13 vectors per part); the report into job word 15 (fallen, reset, clamped, saturated), read back
  with the ADAPT outputs.
- **The resolver**: `set_ragdoll_muscles(character, GpuMuscleFrame)` (the ActiveRagdollDescription's settings, the step's
  seconds, ACTIVE or limp, recover, per part `GpuMusclePart`: mass, center of mass, inertia, parent part, frequency, damping
  ratio, strength with the hit's weakening), `ragdoll_report()`; the ragdoll block grew to 27 header words and 21 per part.
  `ActiveRagdollController::torque()` / `force()` (what compute() decided: the test's reference).
- **Bridge** `GpuActiveRagdoll(feed, character, ragdoll, skeleton, description)`: the parents and mass properties once, then
  per frame `update(seconds)` (the strengths' recovery from hits, as the controller's, and the settings sent); `hit()`
  (the impulse and the weakening of the part and its neighbours), `strength()`, `set_mode()`, `mode()` (PASSIVE once the GPU
  reported a fall), `recover()`, `report()`. `GpuRagdollFeed::resolver()`.
- **Deviations**: the hits' weakening and recovery stay on the CPU (a few floats a frame); no level of detail (every frame);
  the report has no largest error; a fall is known on the CPU frames_in_flight frames late.
- **Tests** (× 2 GPUs): `ActiveRagdollMusclesAreTheControllersFromTheSameStates` — the GPU's forces and torques (the feed's
  entries read back) against an `ActiveRagdollController` computing on the CPU from the same bodies' states and animated
  poses every frame: within 7.8e-4 (Intel) and 9.3e-4 (RTX 5060) relative to the larger of the torque and
  1 N·m over 139 frames; the root assist keeps it standing —, `RandomHitsNeverBreakAGpuActiveRagdoll` (19 hits of 40 to 160 N·s in 4 s: finite, above the floor, no reset, at most 89 rad/s between hits, still standing; dropping the carried weight on the GPU fails the first test at its second frame — checked).

### AG7 as built (2026-11-27)

- **GPU XPBD the default**: the physics example (`--backend`: the GPU backend when built, else Box3D, else the reference
  backend), the sandbox (`--physics`), both scenes of the animation example (`--physics`; before: Box3D in the park), the
  launch configurations' physics inputs (gpu_xpbd first and default). The comparison keeps Box3D against the GPU backend;
  CTest runs keep naming their backends.
- **The animation example's GPU path** (`--animation gpu|cpu`, gpu by default with the GPU backend; CMake defines
  `GFX_SANDBOX_GPU_ANIMATION` when `gfx::animation_gpu_physics` is built): a GPU resolver (characters, palette entries,
  adaptive characters, 12 ragdoll parts per walker), a mesh of the joints (one vertex per joint) with a skin of identity
  inverse binds (a palette entry is its joint's model transform); every walker GPU_EVALUATION + GPU_VERTEX, its adaptive
  layers' probes through `GpuGroundProbes`, its hands as the system's two-bone chains (`set_ik_target()` toward the wall a ray
  finds from the shoulder's rest place), its ragdoll added to a `GpuRagdollFeed` (knocks: `activate()` in place,
  `set_blend()` each frame, `deactivate()` on getting up) with a `GpuActiveRagdoll` (muscles in the evaluation pass). The
  bones: `bones.comp` writes the scene renderer's capsule instances from the palettes (joint-major: one instanced draw per
  bone, `SceneRenderer::add_instances()` — new: instances another GPU pass wrote), no CPU pose anywhere.
- **Frame structure**: the world's step N−1 waited for (CPU), the update, then the animation's passes in a submission of their
  own (waiting for step N−1's signal, signaling an animation timeline), then `before_step()` and `begin_step()`: step N runs
  while the frame's bones and scene are drawn. A first version began the step after the whole frame's submission: the step
  no longer overlapped the drawing and frames were slower than the CPU path's (200 walkers: 3.40 against 3.19 ms median).
- **Found by the street on the GPU path** (fixed in the GPU backend): a query batch reserved its regions but not its pairs
  (8 per request) — 200 walkers' 1 600 probes asked the narrow phase for 12 800 pairs with 7 209 reserved and the step
  failed; `GpuConstraintSolver::reserve_query_regions(regions, pairs)` reserves them with the step's (before its commands);
  `QueryBatchesAnswerAtTheEndOfEachStepAsTheBackendsQueries` now gives its batch room for 2 048 requests (fails without the
  fix — checked).
- **Measured** (Release, RTX 5060, the street unpaced, 1 500 frames, two rounds; docs/PERFORMANCE.md §6.5): the CPU's
  animation time 0.32–0.34 → 0.05–0.07 ms with 40 walkers, 0.63–0.69 → 0.24–0.41 ms with 200; frames: 40 walkers even
  (median 1.42–1.50 ms both paths), 200 walkers median 3.15–3.32 → 2.76–2.96 ms, 95th percentile 4.24–4.91 → 3.22–4.06 ms.
- **Tests**: CTest `AnimationExample.StreetOnTheGpu` (the street's script with `--animation gpu`: knocks, staggers, get-ups,
  props, hands; the ankle and finite-pose checks are the CPU path's: no CPU pose), `AnimationExample.Street` now
  `--animation cpu`. Debug with validation: 2 400 frames, 0 validation errors, every check passed (93 s).
- **Overview**: architecture.md §11.1 gains the bridge target, new §11.6 "The animation on the GPU" (the pose program, the
  evaluation pass and the GPU world's batch and feed; the frame's order) — 47 diagrams render in Mermaid 10.9.1 and 11.4.1.








