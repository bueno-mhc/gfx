# Performance of the physics backends (and of the asset manager's streaming)

[§9](#9-virtualized-geometry-asset-manager-am74-2026-12-06) records the asset manager's virtualized geometry: its formats,
codecs, loading and traversals; [§10](#10-world-streaming-asset-manager-am83-2026-12-06) its world streaming, end to end; [§12](#12-the-asset-managers-targets-am102-2026-12-16) every target the asset manager was given, measured; [§13](#13-water-on-the-gpu-2026-12-20) the water of the GPU backend. [§14](#14-the-render-graphs-compiler-r2-2026-12-24) the render graph's compiler. The rest of this document records how fast the GPU physics backend (XPBD in compute shaders, [gpu-xpbd-design.md](gpu-xpbd-design.md))
steps worlds against Box3D, where a step's time goes, and the optimizations that changed it. The decisions and each phase's
full record are in [profiler-performance-design.md](profiler-performance-design.md) (phases PF0–PF6); the profiler that
measured everything is described in the [README](../README.md#profiler) and in [architecture.md](architecture.md#10-the-profiler-and-the-physics-benchmark).

**In short.** On the benchmark's seven large scenes (20 000 to 100 000 bodies, particles or constraints), the GPU backend
steps every scene faster than Box3D: 1.3× to 9.9× with sleeping off, 2× to 107× with sleeping on. Its step time fell by 38
to 78 % from the starting point of the optimizations (PF3's baseline). In worlds of a few thousand moving bodies — piles, walls,
chains — Box3D is faster per step: the GPU backend pays a fixed cost per pass that small worlds do not amortize
([§6](#6-worlds-of-a-few-thousand-moving-bodies)).

## 1. The machine and the method

| | |
|---|---|
| Processor | Intel Core i9-14900HX (24 cores, 32 threads), 16 GB |
| GPU | NVIDIA GeForce RTX 5060 Laptop GPU, driver 610.74.0 |
| Operating system | Windows 11 (10.0.26200), power scheme "Silent" (the laptop's quiet mode: its clocks move by a factor of up to 5 over hours) |
| Compiler | GCC 16.1 (MSYS2 UCRT64) |
| Build | the `profile` configuration: Release flags with the profiler on (`python build.py --profile`, `build/profile`) |

The physics benchmark (`benchmarks/physics`, `gfx_physics_benchmark`) builds each scene with one function for both backends,
steps it through `PhysicsWorld::step()` (1/60 s, the default solver: 4 substeps, 3 position and 8 velocity iterations), 100
warm-up steps then 1 000 measured ones, and checks the result: a step that is fast and wrong is no win. Box3D runs on a
`ThreadTaskScheduler` of 16 threads; the GPU backend on the RTX 5060 through the factory. Both pay the framework
(`SteppedWorld`: edits, bounds, publishing). Each run writes a Chrome trace and a generated `benchmark_report.md` (below:
the run of 2026-11-14).

Run to run, Box3D's means move by up to 25–30 % and the GPU backend's by about 5 % on this laptop. Comparisons between two
versions of the code were therefore made alternately (version A, version B, A, B…), one process per scene, on medians
([profiler-performance-design.md](profiler-performance-design.md) §B "PF5b as built").

## 2. Results

### 2.1 Sleeping off

Mean `step()` wall clock in milliseconds; *GPU busy*: the union of the GPU's timed passes within a step.

| Scene | What | Box3D | GPU | Speed-up | GPU p95 | GPU busy | Quality (GPU) |
|---|---|---|---|---|---|---|---|
| many_boxes | 50 000 boxes resting on a floor | 23.56 | 11.62 | 2.03× | 14.41 | 5.14 | boxes within 0.3 mm of rest |
| pyramid | a square pyramid of 29 370 boxes (base 44) | 109.64 | 45.56 | 2.41× | 48.80 | 36.21 | top box 7.6 cm lower |
| cloth | a cloth of 316 × 316 particles on a floor | 83.36 | 14.43 | 5.78× | 17.24 | 11.05 | flat, no stretch |
| chain | 100 chains of 200 rods (20 000 joints) | 5.60 | 3.49 | 1.60× | 4.34 | 2.20 | worst rod 16.2 % off |
| mixed | 10 000 boxes, 16 of them under a cloth of 50 176 particles | 44.22 | 18.74 | 2.36× | 21.49 | 14.27 | cloth stretch 36.9 % (Box3D's: 32.8 %) |
| stress_constraints | a lattice of 1 000 balls and 100 100 rods, hanging | 75.91 (fails its check) | 7.69 | 9.87× | 10.04 | 4.98 | worst rod 10.2 % off |
| two_worlds | two worlds of 25 000 boxes on one GPU | 16.15 | 12.43 | 1.30× | 14.98 | 6.04 | boxes within 0.3 mm of rest |

The target — no slower than Box3D anywhere, at least 1.25× faster from 10 000 bodies (or particles) or 100 000
constraints — is met on every scene. Box3D's lattice comes apart (a rod 4 756 % off its length), so that scene is not judged.
Box3D has no soft bodies: in `cloth` and `mixed`, the framework's CPU XPBD solver steps the particles beside it.

### 2.2 Sleeping on

| Scene | Box3D | GPU | Speed-up |
|---|---|---|---|
| many_boxes | 12.37 | 1.33 | 9.28× |
| pyramid | 101.30 | 0.95 | 106.52× |
| cloth | 85.89 | 12.81 | 6.70× |
| chain | 6.95 | 3.45 | 2.01× |
| mixed | 51.52 | 16.16 | 3.19× |
| stress_constraints | 85.49 (fails its check) | 7.94 | 10.77× |
| two_worlds | 10.36 | 1.60 | 6.47× |

The resting scenes fall asleep during the warm-up on the GPU backend, which then steps without the GPU
(`RESTING_STEPS`): about 1 ms a step, the framework's and the events' work. Box3D's pyramid never falls asleep in 1 100 steps.

### 2.3 Against the starting point

The GPU backend's mean step before the optimizations (PF3's baseline, recorded 2026-11-09 on this machine) and now:

| Scene | GPU before | GPU now | Change | Box3D before | Box3D now |
|---|---|---|---|---|---|
| many_boxes | 41.3 | 11.6 | −72 % | 22.0 | 23.6 |
| pyramid | 88.6 | 45.6 | −49 % | 103.3 | 109.6 |
| cloth | 23.3 | 14.4 | −38 % | 83.6 | 83.4 |
| chain | 16.2 | 3.5 | −78 % | 12.2 | 5.6 |
| mixed | 56.0 (after the fix of its defect) | 18.7 | −67 % | 45.2 | 44.2 |
| stress_constraints | 27.0 | 7.7 | −72 % | 67.6 | 75.9 |
| two_worlds | 44.1 | 12.4 | −72 % | 21.0 | 16.1 |

Box3D's own code did not change; its column moves with the laptop's clocks and with the framework's improvements, which
every backend shares (PF4, PF5b).

## 3. Where a step's time went

### 3.1 The bottleneck taxonomy, before and after

*Before*: the temporary measurements of §0.1 of the design (2026-11-08, before the profiler existed). *After*: the PF6
benchmark's traces (per step of the GPU backend, milliseconds).

| Area | Before | After | What changed it |
|---|---|---|---|
| The framework per step (bounds, publishing, the query tree) | 6–15 at 20 000–50 000 bodies | 0.4–1.3 | the query tree brought up to date at the first query only, with fat leaves; bounds and copies in parallel; events and contacts swapped, not copied; unmoved colliders' boxes kept (PF4, PF5b) |
| Contacts and events on the CPU | 3.6–13 | 0–6.3 (the pyramid's 125 000 contacts) | sorted 64-bit pair keys, conversion in parallel and in place, side-by-side walks, prefetching (PF4, PF5b) |
| Layouts of colliders, joints and soft bodies | 1.1–5.7 | 0 in the steady state | `INCREMENTAL_LAYOUTS` |
| Recording a step | 0.8–4.2 | 0.5–2.4, hidden behind the GPU's work | `PARTIAL_SUBMISSIONS` (the GPU runs a part while the next is recorded) |
| Dispatches and barriers | 630–810 a step | 324–1 595 (fewer where few colors are used; more in `mixed` and the pyramid, which use many) | `RECORDED_PASSES_BY_USE`: passes only for the colors used |
| The GPU solver in deep stacks | 12 (2D pyramid of 29 890) | 28 (3D pyramid of 29 370: 245 000 contact points at 4 × (3 + 8) iterations) | the velocity iterations are 65 % of it; their count is the application's choice (§5) |
| Tree builds | 0.3–1.7 | 0.07–0.42 | `REACH_BOXES` (fewer candidate pairs), `BVH_REFIT` |
| Readback | every body, every contact | the bodies that changed, in worlds of 4 096 bodies or more | `COMPACT_READBACK` |
| Pipeline creation | 46 s cold, 0.4–2.7 s warm, per world | once per device, from a cache file; a world in 0.09–0.32 s | `SHARED_PIPELINES` |
| Allocations in the steady state | not measured | 0 (counted on every thread, a test) | PF4 |

### 3.2 A GPU step now, scene by scene

Per step (milliseconds; `two_worlds`: per world's step, two a frame). *Wait*: the stepping thread waiting for the GPU after
submitting; *GPU phases*: the GPU's timed phases.

| Scene | Step | Framework | Contacts and events | Layouts | Recording | Wait | GPU solver | GPU phases | Dispatches | Barriers |
|---|---|---|---|---|---|---|---|---|---|---|
| many_boxes | 11.34 | 1.29 | 2.54 | 0 | 1.28 | 5.39 | 3.15 | 5.13 | 326 | 333 |
| pyramid | 43.11 | 1.14 | 6.29 | 0 | 1.62 | 33.40 | 28.33 | 33.44 | 1 107 | 1 114 |
| cloth | 14.65 | 0.91 | 0 | 0 | 1.79 | 11.09 | 5.71 | 11.01 | 438 | 445 |
| chain | 3.33 | 0.42 | 0 | 0 | 0.47 | 2.02 | 1.13 | 2.12 | 338 | 321 |
| mixed | 18.67 | 1.13 | 1.03 | 0 | 2.37 | 13.46 | 10.26 | 14.22 | 1 588 | 1 595 |
| stress_constraints | 7.55 | 0.67 | 0 | 0 | 0.84 | 4.92 | 4.51 | 4.96 | 613 | 584 |
| two_worlds | 6.70 | 0.76 | 1.29 | 0 | 1.07 | 3.10 | 1.84 | 3.00 | 324 | 331 |

Where the GPU's work is large (the pyramid, the cloth, `mixed`), most of a step is the GPU; where it is small (`many_boxes`,
`two_worlds`), half of a step is CPU work around it — contacts and events, recording, publishing.

## 4. The optimizations

Every GPU optimization is a bit of `GpuOptimization` in `GpuXpbdDescription::optimizations`; all are in
`DEFAULT_GPU_OPTIMIZATIONS`, and `GpuOptimization::NONE` runs the backend as it was before them (the benchmark's
`--gpu-optimizations` sets them). Each has a test that fails when its mechanism is broken (checked by breaking it).

| Flag | Phase | What it does | Measured | Bits |
|---|---|---|---|---|
| `INCREMENTAL_LAYOUTS` | PF4 | colliders', joints' and soft bodies' layouts kept unless an edit other than motion changed them | −10 ms a step for the lattice's 100 100 joints, −5.6 ms for the cloth, −2.2 ms for 50 000 boxes | the same |
| `SHARED_PIPELINES` | PF4 | pipelines made once per device through a `PipelineCache` read from and written to `pipeline_cache_path` | a world's creation 0.4–2.7 s → 0.09–0.32 s (this run's worlds) | the same |
| `CHUNKED_GATHER` | PF5 | the Jacobi gather reads lists of the overflow set's entries made once per step; a body with more than 32 sums them in chunks in parallel | `mixed`'s gather 19.1 → 1.2 ms | the same (a heavy body's sum associated by chunks) |
| `NODE_MAXIMA_COLORING` | PF5 | each coloring round compares a constraint with its bodies' atomic maxima instead of scanning their constraints | `mixed`'s coloring 7.3 → 0.4 ms | the same colors |
| `RECORDED_PASSES_BY_USE` | PF5 | solver passes recorded for the colors each kind of constraint used in the previous step; overflow passes only within 16 steps of a step that had an overflow set (`GPU_XPBD_PASS_HOLD_STEPS`, since 2026-12-15; before, only right after one); the coloring's rounds the most that the steps of that window decided constraints in, and two more (since the chains' follow-up; the window since 2026-12-15); the islands' rounds those the previous step changed labels in, and two more (since 2026-11-15: 8 → 3–4 in most worlds); a replay otherwise | 308–703 fewer dispatches and barriers a step; the chains' 24 rounds → 8 (32 passes); the hold: an overflow set that comes and goes no longer replays each time (the open world with balls, Release: steps' 99th percentile 6.1–7.6 → 4.0–4.3 ms) | the same |
| `REACH_BOXES` | PF5 | the broad phase's boxes grown by each collider's own reach, not the fastest body's | `chain`'s 832 000 tree pairs a step gone; its broad phase 1.65 → 0.58 ms | the same pairs, another order |
| `COMPACT_READBACK` | PF5b | the GPU lists and gathers the bodies that may have changed; only in worlds of 4 096 bodies or more of which at most half changed | the readback of resting worlds (with sleep) | the same |
| `RESTING_STEPS` | PF5b | a world at rest (no awake body, no edit, no particle or trigger) steps without the GPU | with sleep: 50 000 boxes 12.4 → 0.9 ms, the pyramid 14.0 → 0.9 ms | the same for the same steps |
| `BVH_REFIT` | PF5b | the moving tree refit for 30 steps while the moving colliders stay the same, then built again | the tree's build in the scenes with motion | the same pairs, another order |
| `KERNEL_FUSION` | PF5b | bodies' and particles' velocity updates in one dispatch | a dispatch and a barrier per substep with particles | the same |
| `PARTIAL_SUBMISSIONS` | PF5b | the step submitted in parts of at least 64 dispatches as it is recorded | recording hidden behind the GPU's work; small worlds 5–24 % faster | the same |
| `REACHABLE_CONTACTS` | after PF6 | a contact none of whose points can meet within the step is no constraint (the pair filter's reach test on the points' gaps) | rods beside a fast ball: 4× fewer constraints; the comparison's wall at size 8 with 4/3/1: 11.5 → 9.3 ms | other bits, the same motion |
| `RELATIVE_SPEED_COLORING` | after PF6 (chains) | a contact that cannot meet at its points' relative speed is solved in the overflow set (Jacobi), not colored | the chains at size 8: 8.5 → 3 colors, 488 → 338 dispatches, the solver's GPU time 1.79 → 1.15 ms | other bits, the same motion |
| `OVERFLOW_NEW_COLORS` | after PF6 (chains) | in a step that records the overflow set's passes anyway, the colors recorded are those the previous step used (no two spare ones) and a new color's constraints join the overflow set instead of a replay | two passes fewer a solver iteration where an overflow set stays (the chains: 3 colors recorded instead of 5) | other bits in the steps whose colors grow |
| `PUSHED_CONTACT_CACHE` | after PF6 (cache) | the contact cache matches only the previous step's contacts that pushed, listed at the end of each step (their exact count read back: one pass below 4 096, no cache when none pushed) instead of sorting every manifold slot | the size-8 chains: the narrow phase 0.43 → 0.08 ms of GPU work, 250 → 231 dispatches | other bits (a contact that never pushed no longer passes on its first anchors) |
| `HIT_CHECKED_CONTACTS` | 2026-12-17 (ghost pushes) | a sub-pair whose points are all beyond the world's speculative distance (kept for the pair's motion alone) keeps them only when conservative advancement along the pieces' displacements finds them within that distance before the step ends (8 advancements at most, then kept); the points are the start's | no cost beyond noise in the open world's CTest world with balls shot 4 frames apart (Release, RTX 5060, the workstation locked, two runs each way): steps with balls median 1.79 / 1.79 ms without, 1.88 / 1.91 with; 99th percentile 3.44 / 3.30 against 5.14 / 3.49 (the 5.14 a cluster of slow solver steps in one run, not in the other); the benchmark's scenes have no fast bodies (unchanged) | other bits (a fast body passing a corner or a sphere a few centimeters aside is no longer thrown aside: no contact) |
| `SWEPT_PAIRS` | 2026-12-15 (open world) | each pair's mesh triangles and compound children are searched, and its speculative points kept, within the pair's own motion (one side's box swept by the relative displacement, grown by the turns, gravity and the world's speculative distance), not grown by the step's farthest motion of any body | the open world with balls shot 4 frames apart (Debug): slowest frame 512 → 11 ms, steps with balls 99th percentile 14.3 → 7.0 ms; a resting ball's search of a 0.1 m mesh 1 250 → a few dozen triangles while another body flies at 60 m/s | other bits (resting contacts no longer degraded by another body's speed) |

Changes that are not flags (every backend, or the GPU backend's CPU side; kept because the conformance suite and the
determinism tests pass unchanged):

- **The framework**: the query tree brought up to date lazily with fat leaves (it was 70 % of the framework's 17 ms at
  50 000 bodies); bounds and published copies in parallel (`for_each_range()`); events and contacts swapped into the published
  snapshot; colliders that did not move keep their boxes.
- **The GPU backend's contacts and events**: sorted by 64-bit pair keys with a byte-wise radix sort, converted once in parallel
  straight into the published list (`SteppedWorldBackend::replaces_contacts()`), events from side-by-side walks of this and last
  step's sorted pairs, reports prefetched 8 places ahead (the pyramid: 20–22 → 12–14 ms on one thread).
- **The step's farthest motion without denormal floats** (4 ms → 0.26 ms a step over a resting cloth: their squares are
  computed about a hundred times slower).
- **`read_back()` in parallel**, each range of bodies storing once (a shared atomic stored by every thread was a regression,
  found by comparing with the previous commit, and fixed); the joints' results too (the chains' 7 684 joints took 0.1 ms on
  one thread).
- **Each body's motion kept** for the step's speculative margin (`BodyMotion`: its speeds and gravity scale, refreshed by the
  read-back and by each edit that patches the body): the step no longer reads every body's record (0.13 → 0.01 ms for 7 684
  bodies). The same arithmetic, the same bits; Debug builds compute it from the records too and throw a `PhysicsError` when the
  two differ.
- **The first part submitted once the broad phase is recorded** (`PARTIAL_SUBMISSIONS`, `GPU_XPBD_FIRST_PART_DISPATCHES` 16): the
  GPU starts while the narrow phase and the constraints are recorded (0.35 → 0.08 ms before the GPU starts, size-8 chains).
- **The contact cache's keys take the instances' bits** (`GpuMatchOptions::instance_count`): an empty manifold sorts at the
  instance count instead of 0xFFFFFFFF, so both sorts need about 14 key bits, not 32 (two radix passes each instead of four;
  13.4 → 9.2 radix passes a step for the chains). The same order, the same bits.
- **`gfx::SharedMutex`** (PF6): the framework's objects lock the published snapshot for every getter. MinGW's
  `std::shared_mutex` (winpthreads' read-write lock) takes about 900 ns to lock and unlock uncontended, so reading the poses
  of 8 000 bodies took 8.4 ms; `gfx::SharedMutex` (`gfx.core.shared_mutex`: a slim reader/writer lock on Windows, 10 ns)
  made it 0.47 ms. Found by the physics comparison ([§6](#6-worlds-of-a-few-thousand-moving-bodies)).

## 5. Measured and not built

| Item | Why not |
|---|---|
| Contacts and events made on the GPU (`GPU_EVENTS`) | the CPU path became 0–6 ms after PF4's sort and in-place conversion; most of what is left is converting 125 000 contacts into the interface's records |
| Reusing a recorded step (`REUSE_RECORDING`) | recording is hidden behind the GPU by `PARTIAL_SUBMISSIONS` in optimized builds. It matters with the validation layers in Debug (a small world's step 46–80 ms, of which recording is about 37 ms), but a replay would write timestamps into another frame's query slots, and knowing a recording may be replayed needs the commands compared |
| Coloring warm start (`COLORING_CACHE`) | the coloring is 0.2–1.7 ms a step since `NODE_MAXIMA_COLORING` |
| Subgroup operations in more passes, vectorized loads | no measured pass is bound by them |
| Persistent kernels | Vulkan guarantees no forward progress between workgroups: a kernel whose workgroups wait for each other can deadlock |
| A small world's substeps in one workgroup (`FUSED_SUBSTEPS`, tried 2026-11-15) | slower wherever it was meant to help. One dispatch of one workgroup ran every substep's passes (prediction, each color of each position iteration, the overflow set and its gather, the velocity update and iterations) as loops of its invocations, the same functions on the same items in the same order, barriers between them, the storage buffers coherent. Substeps' GPU time a step, the benchmark at a twentieth of its size (RTX 5060, 4/3/1): chain (1 000 links, 3 colors) 0.41 ms as passes, 0.64 ms in a workgroup of 256 invocations, 0.71 ms of 1 024; pyramid (1 468 boxes, 4 485 contacts) 2.05 → 5.19 ms; 2 500 resting boxes 0.27 → 1.77 ms. The passes are not bound by their dispatches at these sizes: a joint's or a contact's projection is a long chain of dependent loads and arithmetic, which one multiprocessor runs in more rounds than the whole GPU, its coherent loads past the L1 |
| Sleep tuning | not needed: with the default thresholds the resting scenes sleep within the warm-up |
| Half floats | 11-bit mantissas (about 6 cm at 100 m): not for positions, velocities or contacts |

**The solver settings** (the Pareto front, `benchmarks/physics/pareto.py`: substeps {2, 4, 8} × position iterations
{1, 2, 3} × velocity iterations {1, 2, 4, 8} on the GPU backend): velocity iterations cost the most and buy the least.

| Scene (worst error over the run) | 4/3/8 (defaults) | 4/3/4 | 4/3/2 | 4/3/1 |
|---|---|---|---|---|
| pyramid (top box moved) | 51.9 ms, 0.110 m | 38.9 ms, 0.115 m | 32.0 ms, 0.130 m | 28.9 ms, 0.140 m |
| mixed (cloth stretch) | 19.9 ms, 49.7 % | 16.3 ms, 51.2 % | 13.3 ms, 50.4 % | 12.5 ms, 47.9 % |
| chain (rod stretch) | 4.7 ms, 30.4 % | 4.5 ms, 30.4 % | 4.4 ms, 30.4 % | 4.2 ms, 30.4 % |

The defaults stay 4/3/8 (decided 2026-11-10); an application trades accuracy for time through `SolverDescription`.

## 6. Worlds of a few thousand moving bodies

The physics comparison (`examples/physics_sandbox/physics_comparison.cpp`, `gfx_physics_comparison`) builds one scene into a
Box3D world and a GPU world, steps them in lockstep and draws them side by side. Its scenes are smaller than the benchmark's
and keep moving: a pyramid, a pile poured into a bin, a brick wall hit by a wrecking ball, rows of swinging chains, a cloth.
Median step in milliseconds, 300 steps (sleep on unless said; size 16: 120 steps, sleep off), on the same machine:

| Scene | Size | Bodies or particles | Box3D | GPU | Box3D ÷ GPU |
|---|---|---|---|---|---|
| pyramid | 1 | 2 109 boxes | 2.17 | 0.10 | — (the GPU world sleeps) |
| pyramid | 4 | 8 555 boxes | 18.14 | 0.59 | — (the GPU world sleeps) |
| pyramid | 8 | 16 206 boxes | 41.01 | 0.88 | — (the GPU world sleeps) |
| pyramid | 8, no sleep | 16 206 boxes | 42.57 | 28.03 | 1.52 |
| pyramid | 16, no sleep | 33 511 boxes | 104.16 | 56.26 | 1.85 |
| pile | 1 | 2 000 boxes, balls, capsules | 2.63 | 9.36 | 0.28 |
| pile | 4 | 8 000 | 11.49 | 13.56 | 0.85 |
| pile | 8 | 16 000 | 25.01 | 22.73 | 1.10 |
| pile | 8, no sleep | 16 000 | 24.25 | 18.82 | 1.29 |
| pile | 16, no sleep | 32 000 | 53.21 | 34.53 | 1.54 |
| wrecking | 1 | 1 521 bricks and a ball on a rope | 1.82 | 8.27 | 0.22 |
| wrecking | 4 | 6 113 | 6.10 | 12.02 | 0.51 |
| wrecking | 8 | 12 332 | 11.27 | 24.11 | 0.47 |
| wrecking | 8, no sleep | 12 332 | 11.27 | 21.77 | 0.52 |
| wrecking | 16, no sleep | 24 513 | 26.76 | 22.50 | 1.19 |
| chains | 1 | 960 capsule links, 960 ball joints | 0.68 | 1.28 | 0.53 |
| chains | 4 | 3 840 links and joints | 1.45 | 3.34 | 0.43 |
| chains | 8 | 7 684 links and joints | 2.28 | 4.35 | 0.52 |
| chains | 8, no sleep | 7 684 links and joints | 2.39 | 5.09 | 0.47 |
| chains | 16, no sleep | 15 360 links and joints | 4.78 | 3.83 | 1.25 |
| cloth | 1 | 6 400 particles | 7.50 | 2.16 | 3.48 |
| cloth | 4 | 25 600 particles | 13.56 | 3.39 | 3.99 |
| cloth | 8 | 51 076 particles | 20.37 | 5.15 | 3.95 |
| cloth | 8, no sleep | 51 076 particles | 21.27 | 5.27 | 4.04 |
| cloth | 16, no sleep | 102 400 particles | 21.16 | 8.53 | 2.48 |

What it shows:

- **The GPU backend has a fixed cost per pass.** At 4 substeps × (3 + 8) iterations, a step runs 300–1 600 dispatches,
  each followed by a barrier: a few microseconds each whatever the work. At 8 000 bodies of the pile, the 32 velocity
  iterations take 6.2 ms of the GPU's 9.6 ms; Box3D steps the same pile in 4.2 ms of its own (`b3World_Step`).
- **Moving piles, walls and chains of a few thousand bodies are Box3D's ground; from about 16 000 the GPU's.** Piles and
  pyramids cross over between 8 000 and 16 000 bodies (16 000: the pile 1.1–1.3×, the pyramid 1.5×). A wall hit by a ball
  (12 000 bricks, 117 000 contact points) and chains of links (7 700) are still about twice as fast on Box3D at size 8 —
  many contacts per body, or many joints in few colors, solved color by color with each pass's fixed cost — and cross over
  at size 16 (1.2× and 1.25×). Cloths are the GPU's at any size: 2.5–4× (Box3D has no soft bodies: the framework's CPU XPBD
  steps them).
- **With sleeping on, a scene at rest costs the GPU backend almost nothing**, while Box3D's large pyramids never fall asleep:
  compare scenes in motion with `--no-sleep` (or the panel's "sleeping").
- **Our Box3D wrapper's contact capture is most of Box3D's step**: 7.8 ms of an 11.4 ms step at 8 000 bodies (37 000 contact
  points), against `b3World_Step`'s 4.2 ms.

### 6.1 The GPU world as fast as Box3D's

The comparison first ran the GPU world with the library's solver defaults, 4 substeps × (3 position + 8 velocity
iterations). Those defaults are the sequential-impulse solver's: in XPBD the velocity pass, which applies dynamic friction
and restitution, is one pass per substep (Müller et al. 2020), and on the GPU each velocity iteration is a pass over every
contact color, the Jacobi set and its gather — 60–70 % of the GPU's solver time in the pile and the wall (8.0 and 9.8 ms a
step at size 8). Box3D makes about two passes a substep. Two changes (2026-11-14):

- **The comparison runs its GPU world with one velocity pass a substep (4/3/1)** — `--gpu-solver S/P/V` and the panel's "GPU
  solver" set it, 4/3/8 (the library's defaults) included. The library's defaults are unchanged. In the benchmark's Pareto
  front this setting made the pyramid 1.8× faster for 27 % more drift of its top box (0.110 → 0.140 m), the cloth and the
  chains no worse.
- **`GpuOptimization::REACHABLE_CONTACTS`** (on by default): a contact none of whose points can meet within the step is no
  constraint. The narrow phase keeps points within the step's speculative distance, the farthest any body gets, so one fast body
  (a wrecking ball, a bullet) made every pair of nearby bodies a constraint: more colors, a larger Jacobi set. The test is the
  pair filter's, on the points' own gaps (the two points' speeds and gravity's pull over the step; within `LINEAR_SLOP` always
  kept, so events are unchanged). Other bits, the same motion: a test of rods side by side past which a ball flies finds 4×
  fewer constraints and the same poses within 0.1 mm.

Median step in milliseconds after both, 200 steps (`awake`: `--no-sleep`):

| Scene, size | Box3D | GPU | Box3D ÷ GPU | Box3D, sleep on | GPU, sleep on | Box3D ÷ GPU |
|---|---|---|---|---|---|---|
| pile, 1 | 2.49 | 3.60 | 0.69 | 2.54 | 3.82 | 0.67 |
| pile, 4 | 10.63 | 6.75 | 1.57 | 10.55 | 7.96 | 1.32 |
| pile, 8 | 23.69 | 10.30 | 2.30 | 23.80 | 12.54 | 1.90 |
| wrecking, 1 | 1.62 | 3.42 | 0.47 | 1.63 | 3.11 | 0.52 |
| wrecking, 4 | 9.87 | 15.81 | 0.62 | 5.39 | 6.20 | 0.87 |
| wrecking, 8 | 11.60 | 9.26 | 1.25 | 11.23 | 9.63 | 1.17 |
| chains, 1 | 0.66 | 1.40 | 0.47 | 0.80 | 2.41 | 0.33 |
| chains, 4 | 1.31 | 2.28 | 0.58 | 1.36 | 2.61 | 0.52 |
| chains, 8 | 2.18 | 3.21 | 0.68 | 2.36 | 3.36 | 0.70 |
| pyramid, 1 | 3.45 | 4.14 | 0.83 | 2.13 | 0.11 | 19.4 |
| pyramid, 4 | 18.27 | 8.51 | 2.15 | 17.95 | 0.61 | 29.3 |
| pyramid, 8 | 40.61 | 12.91 | 3.15 | 39.94 | 0.88 | 45.5 |
| cloth, 1 | 7.06 | 1.87 | 3.78 | 7.46 | 1.93 | 3.87 |
| cloth, 4 | 15.61 | 2.82 | 5.53 | 12.92 | 2.88 | 4.48 |
| cloth, 8 | 21.45 | 4.59 | 4.67 | 18.38 | 4.57 | 4.02 |

At the comparison's default size (8) the GPU world now steps the pile, the wall, the pyramid and the cloth faster than
Box3D's (1.2× to 4.7×; before: the wall 0.47×, the chains 0.52×). Still slower:

- **The chains** (0.68× at size 8): a fast chain's links are all within reach of each other — the test uses the two
  points' speeds, not their approach (a body stopped by another contact meets what follows it), so `REACHABLE_CONTACTS` keeps
  them — and 7 400 contact constraints spread 7 700 joints over 8 colors and a Jacobi set of 2 300.
- **Worlds of about 2 000 bodies or fewer**: a GPU step costs at least about 1.4–3.5 ms (hundreds of dispatches each
  followed by a barrier, the submission, the wait, the readback), where Box3D steps them in 0.7–2.5 ms.
- **The wall at size 4** collapses by itself in the GPU world (as at size 8, its top falls to 13 m) and its falling bricks keep
  the step busy.

### 6.2 The chains

The chains stayed slower after §6.1: at size 8 a GPU step made 488 dispatches and 383 barriers, its 7 684 joints and 6 680
speculative contacts (8 touching) spread over 8.5 colors, the coloring ran its 24 rounds (the chains decide in 6), and the CPU
spent 0.47 ms before the GPU started (0.13–0.3 ms of it reading every body's record for the step's farthest motion) and 0.28 ms
reading the step back. Changes (2026-11-15): `RELATIVE_SPEED_COLORING` and `OVERFLOW_NEW_COLORS` (§4), the coloring's rounds
recorded by use (`RECORDED_PASSES_BY_USE`), each body's motion kept, the first part submitted once the broad phase is
recorded, the joints read back in parallel (§4). The comparison's program before (the previous commit, built beside it) and
after, alternated, 200 steps awake, median step in milliseconds (5 rounds for the chains, 3 for the others; runs where both
worlds slowed down together left out):

| Scene, size | Box3D | GPU before | GPU after | Box3D ÷ GPU before | after |
|---|---|---|---|---|---|
| chains, 1 | 0.64 | 1.38 | 1.20 | 0.47 | 0.53 |
| chains, 4 | 1.20 | 2.58 | 1.70 | 0.50 | 0.71 |
| chains, 8 | 2.09 | 3.15 | 2.24 | 0.67 | 0.88 |
| pile, 1 | 2.52 | 3.83 | 3.71 | 0.65 | 0.68 |
| pile, 8 | 23.95 | 10.33 | 9.71 | 2.31 | 2.43 |
| wrecking, 1 | 1.49 | 3.49 | 2.86 | 0.46 | 0.50 |
| wrecking, 8 | 11.14 | 9.54 | 8.54 | 1.17 | 1.30 |
| pyramid, 1 | 3.58 | 4.24 | 3.94 | 0.82 | 0.91 |
| pyramid, 8 | 40.65 | 12.93 | 12.18 | 3.16 | 3.37 |
| cloth, 1 | 8.07 | 1.87 | 1.64 | 4.25 | 4.89 |
| cloth, 8 | 20.53 | 4.52 | 4.21 | 4.68 | 4.88 |

Every scene is faster; the chains 13–34 %, but still slower than Box3D's (0.53–0.88). What a size-8 chains step is now: about
1.6 ms of GPU work (the solver 1.1, the contact cache's two sorts of 18 800 speculative manifolds 0.25, the broad phase 0.3)
and about 0.45 ms of CPU around it (the first submission, the wait's wake-up, the read-back). At size 1 the GPU's 0.9 ms are
about 180 dependent passes at 5–7 µs each: the comparison's paced frames leave the GPU at low clocks, where a pass costs more
(the headless benchmark's medians are bimodal by GPU clock for the same settings: 1.70 or 2.0 ms for `many_boxes` at a tenth
of its size).

**Found on the way: the Jacobi mode diverged on chains.** Since the fix after G10 (mass splitting weighted by shares), two
joints of equal masses on one link gave it shares of a half each, a sum of 1: the link was not split, both joints turned it by
their whole error, and chains of capsules swinging in the Jacobi mode reached 59 m/s (Intel) or 677 m/s and then NaN within
0.2 s (RTX 5060). Joints between rigid bodies now count a whole share each (equal splitting, Tonge et al. 2012); pins and
contacts keep their shares. The coloring mode solves joints in the overflow set the same way.

**The contact cache, rebuilt (2026-11-15).** The cache sorted every previous manifold slot twice a step (18 800 for the size-8
chains, 8 of them touching: 0.25 ms of GPU work), though only friction anchors that static friction held matter — and even
those little at rest: a box resting on 20–30° slopes creeps by the same micrometers in 3 s whether anchors are kept or not.
Now its keys take the instances' bits (the same bits, every world) and `PUSHED_CONTACT_CACHE` matches only the contacts that
pushed (§4). The previous commit built beside this one, alternated, median step in milliseconds:

| Scene, size | GPU before | GPU after | Box3D ÷ GPU before | after |
|---|---|---|---|---|
| chains, 1 | 1.11 | 1.10 | 0.73 | 0.74 |
| chains, 4 | 1.81 | 1.68 | 0.82 | 0.86 |
| chains, 8 | 2.32 | 2.19 | 1.31 | 1.43 |
| pile, 1 / 8 | 3.81 / 9.53 | 3.68 / 9.48 | 0.79 / 2.82 | 0.76 / 2.90 |
| wrecking, 1 / 8 | 2.93 / 8.25 | 2.85 / 7.70 | 0.60 / 1.59 | 0.58 / 1.66 |
| pyramid, 8 | 12.70 | 12.16 | 4.00 | 4.01 |
| cloth, 1 / 8 | 1.59 / 4.14 | 1.48 / 3.97 | 5.72 / 5.48 | 5.99 / 5.72 |

Box3D's own speed moved between two levels during the chains' runs (about 2.2 ms a step in some rounds, 3.1–3.2 in others),
so the ratio of each round, both worlds stepped one after the other, is the measure: at size 8 the GPU world now steps the
chains faster than Box3D's in every round (1.17–1.18 when Box3D ran at 2.2 ms, 1.43–1.48 at 3.2). The size-1 pyramid's GPU
step is bimodal whichever build runs (about 3.9 or 6.7 ms; medians 3.98 before, 3.88 after with the order swapped), not a
regression.

**Fewer detection passes (2026-11-15).** The graph's entries of no body were keyed 0xFFFFFFFF, so its sort took four radix
passes whatever the world; they are now keyed at the node count, and the sort takes the node count's bits (two passes up to
65 536 bodies, the same order). The islands ran 8 rounds of hooks and pointer jumps (16 passes) every step; each hook now
records the round that changed a label, and `RECORDED_PASSES_BY_USE` records those rounds and two more (labels still changing
in the last one replay the step with twice as many, as before: the same islands). The previous commit built beside this one,
the benchmark headless (the GPU's clocks not left to idle between frames), 3 rounds alternated, median of each run's median
step, GPU solver 4/3/1:

| Scene, scale | before | after |
|---|---|---|
| chain, 0.05 / 0.5 | 1.39 / 2.44 ms | 1.24 / 2.27 ms |
| many_boxes, 0.05 / 0.5 | 1.73 / 4.14 ms | 1.58 / 4.02 ms |
| pyramid, 0.05 / 0.5 | 3.86 / 11.50 ms | 3.83 / 11.44 ms |

### 6.3 A large scene alone at 60 frames a second

The comparison's `--single <backend>` shows one world alone in the whole window, stepped as an application steps it
(`--real-time`: 60 steps a simulated second, each frame advancing the world by its own real time), and its panel shows the
frames per second and, in real time, the world's steps per second and the share of real time it keeps. The VS Code
configuration "gfx: Large scale at 60 FPS (GPU XPBD; Box3D for contrast)" runs the pyramid with every body awake
(`--no-sleep`: asleep, the GPU world's pyramid costs under a millisecond a step and Box3D's still 40 ms, §6.1).

**Three faults of the real-time loop, found and fixed (2026-11-15).** A capture of the first version read "6 frames a
second":

1. *Presentation stalls.* The workstation was locked (LogonUI running): nothing composed the window, presentations blocked
   for 0.25–1 s now and then, or the display paced them at about 30 a second. Not the program's — but each stall left the
   world owing time.
2. *A catch-up spiral.* A frame ran up to two steps on the spot whenever time was owed, whatever a step cost. A pyramid of
   20 540 boxes stepping in 15.7 ms of its 16.7 fell behind once and then ran three steps every frame for good: 21 frames
   a second. Now a frame catches up only the steps that fit in its own time (one step's period at least) at the last
   step's cost (`catch_up_steps()` in scene.cpp); what does not fit is dropped and the world runs slower than real time.
3. *Frames waited for steps.* Each frame waited for the step begun the frame before, so a saturated world's frames followed
   its steps. Frames now wait for nothing: while a step runs they draw the last finished one (its interpolation held at
   the end), and the next step begins on the first frame after it finishes (`PhysicsWorld::is_step_finished()`, new: whether
   `wait_step()` would wait). The sandbox, whose picking needs the world between steps, still waits each frame.
4. *Frames drove the steps.* A step began only when a frame called `advance()`: frames held back by their presentation held
   the world back (6 % of real time with the screen locked, presentations blocked for half a second at a time), and a shot
   waited for the step in flight. In real time the comparison's worlds now step on threads of their own
   (`Scene::start_stepping()`: each step begun when due once the last has finished, the time it cannot step dropped; frames
   take the scene's lock only to draw and to shoot, interpolating by the time since the last step), and a shot is recorded for
   the next step without waiting. With the screen locked (frames at 1.9 a second), the GPU world kept 100 % of real time
   (9 196 steps in 153 s, 10.2 ms each) with a shot every 20 frames.

Medians of 900 frames each with the display unthrottled (240 Hz), the RTX 5060 (GPU solver 4/3/1), Box3D on 16 scheduler
threads, after the three fixes:

| Pyramid size | Boxes | GPU step | GPU world | Box3D step | Box3D world | Frames, either |
|---|---|---|---|---|---|---|
| 6 (the configuration's default) | 12 529 | 11.6 ms | 98 % of real time (59 steps a second) | 56 ms | 27 % (16 steps a second) | 221–233 a second |
| 8 | 16 206 | 14.0 ms | 88 % | 80 ms | 19 % | 209–227 a second |
| 10 | 20 540 | 17.4 ms | 75 % | — | — | 213 a second |
| 12 | 25 585 | 21.6 ms | 61 % | — | — | 197 a second |

The window drawing at 240 frames a second costs both worlds: their steps run beside it (the GPU's 10.2 → 11.6 ms at size 6;
Box3D's 29 → 56 ms, its 16 threads sharing the laptop's power with the GPU). With the display paced at about 30 frames a second
(locked), the size-6 panel read 95 % of real time on the GPU between the half-second stalls (57 steps a second, two steps
fitting some frames; 76 % over the whole run, stalls included, Box3D 33 %); with a catch-up budget of one step's period, not
the frame's time, it had kept 47 %.

A size-8 GPU step: about 9.2 ms of GPU work (the solver 5.2, the narrow phase 1.4, the contact reports 1.2, copying them back
1.0, the broad phase 0.4) and 2.7 ms of CPU after it sorting and converting its 69 000 touching contacts into the interface's
records, which nothing reads here.

**Contacts not reported (2026-11-15).** `PhysicsWorldDescription::report_contacts` (true by default): false, a step gathers no
contact and makes no contact event, `contacts_of()` answers UNSUPPORTED, and the simulation is the same (the conformance suite
compares both on every backend). The GPU backend keeps the flag pass its contact cache needs and skips the reports, their copy
and their conversion; Box3D's shapes make no contact events and the wrapper captures nothing; the reference backend keeps its
touching pairs (they wake what rested on a destroyed collider) and builds no list. Without touching pairs the GPU backend wakes
the dynamic bodies within reach of a destroyed collider's last box, which the framework now hands to the backends with the
destroy edit. The comparison's `--contacts off`; medians, RTX 5060 and 16 Box3D threads, the world on its own thread:

| Pyramid size | GPU, contacts on | GPU, off | Box3D, on | Box3D, off |
|---|---|---|---|---|
| 6 (12 529 boxes) | 9.80 ms (100 %) | 6.74 ms (99 %) | 28.2 ms (56 %) | 9.25 ms (99 %) |
| 8 (16 206 boxes) | 12.42 ms (99 %) | 8.53 ms (99 %) | about 44 ms (38 %) | — |
| 10 (20 540 boxes) | — | 10.7 ms (100 %) | — | 14.8 ms (97 %) |
| 12 (25 585 boxes) | — | 13.0 ms (99 %) | — | 20.5 ms (73 %) |
| 14 (29 370 boxes) | — | 15.8 ms (93 %) | — | 25.4 ms (57 %) |

Two thirds of Box3D's step at size 6 were the wrapper converting Box3D's 285 000 contact points (§7, follow-up 3): without
reports, the GPU world steps 1.4–1.6× faster than Box3D's from size 6, and Box3D falls behind real time from size 12. The
launch configuration asks for contacts on (what an application reading them pays) or off.

**A limit found on the way**: kept awake (`--no-sleep`), the GPU world's size-8 pyramid held for about 45 s, then its top
sagged (17.7 m high at 45 s, 15.7 m at 59 s, 12.7 m at two minutes) whatever the solver settings tried (4/3/1, 4/3/2, 4/3/8,
8/2/1: 12.7–14.5 m), where Box3D's stands; asleep, it never moves. **Fixed 2026-11-26** with warm-started rigid contacts
(gpu-xpbd-design.md §B "Fix after G10: tall walls"): its top is at 17.73 m after 60 s awake on 4/3/1 (17.76 m at the start).

### 6.4 Animated characters on the GPU backend (2026-11-25)

The animation system's sample (`gfx_animation_example --physics gpu_xpbd`: walkers with adaptive feet, a kinematic ragdoll each
following its pose, balls knocking them over, active ragdolls) on the GPU backend, the world stepping on its own thread while
the frame is drawn (`asynchronous_stepping`). Profile build, RTX 5060, after the animation performance pass
([animation-design.md §10](animation-design.md), "Performance pass on the GPU physics backend"):

(profile build, RTX 5060, 900 frames, the first 100 left out; presentation stalls of about 500 ms while the workstation was locked removed):

| Characters | Frame, display at 240 Hz | Unpaced (`--unlocked`): mean, 95th percentile | Main thread: probes, update, ragdolls | Physics step (wall, its own thread) |
|---:|---|---|---|---|
| 48 | 4.16 ms (240 a second) | 1.48 ms (675 a second), 1.90 ms (527) | 0.41–0.45 ms | 0.9–1.2 ms |
| 200 | 4.16 ms (240 a second) | 3.79 ms (264 a second), 4.99 ms (200) | 0.81–0.94 ms | 1.8–2.1 ms |

The street (`--scene street`, 2026-11-26: 40 walkers, 48 crates and barrels, a wrecking ball, hands on the walls; one step of
1/240 s a frame, one substep and one velocity pass), Release: at the display's 240 Hz, median 4.17 ms, 95th percentile 4.24 ms
(236 a second); unpaced, median 1.51 ms (662 a second), 95th percentile 1.80 ms (557).

Each walker's ragdoll is 12 kinematic bodies moved every frame (`move_kinematic`): at 200 characters, 2 400 bodies whose records
the framework copies when the step is published (0.25 ms on the main thread) and whose boxes keep the query tree for the probes
changing (0.15 ms). The GPU step itself costs about 0.6 ms of GPU time.

### 6.5 The animation on the GPU (2026-11-27)

The street again, with the animation on the GPU (`--animation gpu`, docs/animation-gpu-design.md AG0–AG7): the graphs'
control stays on the CPU, the pose evaluation, the adaptive layers (their probes answered by the GPU world's query batch),
the hands' two-bone chains, the ragdolls (followed, simulated, blended back through the world's body feed) and the active
ragdolls' muscles run in the GPU resolver's evaluation pass; the bones are drawn from the palettes by a compute pass. Release,
RTX 5060, GPU XPBD, unpaced (`--unlocked`), 1 500 frames, two rounds alternated (frames after the first second):

| Walkers | Path | Frame median | 95th percentile | CPU animation (probes, update, ragdolls) | Physics step (wall) |
|---:|---|---|---|---|---|
| 40 | CPU | 1.42–1.50 ms | 1.67–1.90 ms | 0.32–0.34 ms | 1.13–1.14 ms |
| 40 | GPU | 1.47–1.50 ms | 1.66–1.89 ms | 0.05–0.07 ms | 1.27–1.29 ms |
| 200 | CPU | 3.15–3.32 ms | 4.24–4.91 ms | 0.63–0.69 ms | 1.67–1.93 ms |
| 200 | GPU | 2.76–2.96 ms | 3.22–4.06 ms | 0.24–0.41 ms | 1.98–2.18 ms |

The CPU's animation work falls by 65 to 85 %; the frames follow where the CPU was the limit (200 walkers: 12 % faster median,
a quarter off the 95th percentile) and stay even where it was not (40). The step's wall time grows by the frame's
evaluation pass it waits for and the batch and feed passes it runs. What the CPU still does per walker: the graph's control
(`update_for_program`, `emit_program`), the blend weight and the muscles' settings, the hands' ray toward the wall, its root
placed on the ground (a ray). Ordering mattered: the step must wait only for the animation's submission, not the frame's
(design doc, AG7).

### 6.6 Ragdolls in the open world (2026-12-16)

The open world (`gfx_open_world_example`, asset manager AM9.6) after its characters were made to ragdoll properly: each
character a 12-part ragdoll (11 joints) that follows its animation kinematically, staggers on its active ragdoll's muscles when
hit, falls limp and gets up, or stays down. Profile build, RTX 5060, GPU XPBD, `--trace` (the workstation was locked: frame
times are not, physics step times are, reliable). `--knock-all <frame> --knock-mode stagger|fall|down` knocks every character
over at once to measure many ragdolls; `--solver S/P/V` sets the world's solver.

**Where the time goes**, 96 characters knocked down at once (1 167 bodies, 1 056 joints, about 735 touching contacts, 8.7
colors, 17.6 overflow constraints a step):

| Part | Cost |
|---|---|
| GPU step at the library's 4/3/8 | 6.3 ms median (p99 10.9–13.4); velocity iterations (32 a step, 85 µs each, contacts only) about half of it, position iterations about a quarter |
| The ragdolls' controllers on the CPU | 0.3 ms a step computed on the jobs + 0.15 ms applied serially (about 2 300 edits); 0.008 ms a frame with 24 walking characters |
| The characters' gameplay, animation and probes | 0.4 ms a frame (24 characters) |

**The solver** (96 limp ragdolls, two rounds alternated; the scripted run's checks: every character staggers, falls, gets up,
stays down, the pelvis of the one down for good under 0.5 m):

| Substeps / position / velocity iterations | Step median | 99th percentile | Scripted run |
|---|---|---|---|
| 4/3/8 (the library's default) | 6.31–6.47 ms | 12.6–13.4 ms | 12/12, pelvis 0.11 m |
| **4/3/2 (the open world's GPU default since)** | 3.85–4.22 ms | 7.1–7.5 ms | 12/12, pelvis 0.11 m, knocked steps 2.42 ms |
| 4/3/1 | 3.70–3.88 ms | 7.1–7.7 ms | 12/12, pelvis 0.10 m, knocked steps 2.31 ms |

Pictures of the 96 ragdolls down at 4/3/8 and 4/3/2 look alike (every character lying on the plaza and in the alley). The
open world's GPU world takes 4/3/2 (`GPU_SOLVER_DEFAULT`); the library's defaults stay (the user's PF5 decision). With 96
characters staggering on their muscles at 4/3/2 the steps take 3.63 ms median, 4.15 ms at the 99th percentile (4.95 ms median
at 4/3/8).

**Two faults on the CPU found by the traces, fixed:**

1. **The profiler's own cost, filed under "Animation: probes"**: 5–30 ms on frames where the probes' jobs first recorded. Each
   thread's first record made its 32 MiB ring, filled with zeros (`ProfileRecord` had default member initializers: about
   4.3 ms) under the profiler's mutex, so seven workers waited for each other in turn. Now the ring is not filled
   (`std::make_unique_for_overwrite`, `ProfileRecord` trivially default constructible — a static_assert keeps it so) and
   made before the lock: the probes' frames 0.03 ms on average, 0.34 ms at most.
2. **Queries waiting for the query tree slept too long**: a probe job finding the framework's query tree stale slept on its
   mutex while another thread updated it (0.04 ms) and woke 0.15–0.2 ms later. The tree's staleness is now an atomic flag (a
   fresh tree is used without the lock); a query finding it stale spins (yielding) for at most `QUERY_TREE_SPIN` (500 µs)
   while another updates it, then sleeps.

The ragdolls' own CPU work is small (above); batching their edits would save a fraction of 0.15 ms a step, not built.

## 7. Follow-ups

1. **Small and mid-size worlds on the GPU**: fewer passes per step. The velocity iterations' count is the first lever (§5;
   the comparison uses 4/3/1, §6.1 — the library's defaults could follow). Running a small world's substeps in one workgroup
   was measured and lost 1.6–6.5× (§5): the passes are bound by their work, spread over every multiprocessor, more than by
   their dispatches. What keeps the chains slower than Box3D at sizes 1 and 4 (§6.2) is the detection's passes and the CPU
   around the GPU's work.
2. **Contacts reported on demand**: `report_contacts` (§6.3) turns reporting off for a whole world; reporting only the
   colliders that ask for contact events, and the rest when `contacts_of()` is first called after a step, would serve worlds
   that read some contacts.
3. **The Box3D wrapper's contact capture** (`box3d_world.cpp`): the GPU backend's sorted, parallel conversion applied to
   Box3D's touching pairs.
4. **Debug builds with the validation layers**: reusing recorded substeps (the timestamps written by a replay need slots of
   their own).
5. **Queries on the GPU**: one submission and its wait per query (0.14 ms on the RTX 5060, 0.33–0.50 ms on the Intel GPU):
   a batch query API.
6. **Tall, thin walls on the GPU** (the comparison's wrecking wall: 90 rows of single bricks): since the warm-started
   contacts (2026-11-26) pyramids and stacks hold indefinitely, but such a wall bends in an S that grows (it stands through the
   ball on 8 substeps and buckles some seconds later; Box3D's stands): a velocity-level contact pass as Box3D's soft step, or
   central friction (gpu-xpbd-design.md §B "Fix after G10: tall walls").

## 8. Reproducing

```bash
python build.py --profile
build/profile/benchmarks/physics/gfx_physics_benchmark.exe --output build/profile/benchmark
build/profile/benchmarks/physics/gfx_physics_benchmark.exe --sleep --output build/profile/benchmark_sleep
build/profile/examples/physics_sandbox/gfx_physics_comparison.exe --scene pile --size 4 --no-sleep
build/profile/examples/physics_sandbox/gfx_physics_comparison.exe --single gpu_xpbd --scene pyramid --size 6 --no-sleep --real-time
build/profile/examples/physics_sandbox/gfx_physics_comparison.exe --single box3d --scene pyramid --size 12 --no-sleep --real-time --contacts off
```

The benchmark takes about 9 minutes per pass (7 scenes × 2 backends × 1 100 steps). `--record-baseline <directory>` and
`--check-baseline <directory>` keep a baseline per machine and fail on a median 5 % slower (measured again before failing);
`benchmarks/physics/pareto.py` runs the solver-settings grid. CTest runs a smoke run (`PhysicsBenchmark.Smoke`) and the whole
benchmark only with `GFX_RUN_BENCHMARKS=1` in the environment (`PhysicsBenchmark.Suite`).

## 9. Virtualized geometry (asset manager AM7.4, 2026-12-06)

What [asset-manager-design.md](asset-manager-design.md) §8 asked AM7 to measure, on the virtualized-geometry format of
[asset-formats.md](asset-formats.md#virtualized-geometry-geometryasset-and-its-page-data). The CPU side is
`gfx_geometry_benchmark` (`benchmarks/assets/geometry_benchmark.cpp`), Release build, the machine of §1 (one NVMe SSD, Micron
477 GB); the mesh is a closed torus of 1 000 000 triangles (501 501 vertices, normals and texture coordinates) whose tube is
displaced by waves of several frequencies, cooked with the default settings (clusters of 128 triangles, pages of 128 KiB,
positions on an 18-bit grid) on 32 threads. Medians of 9 runs; two passes of the program agreed within 5 % except where noted.
The GPU traversal is `GeometryGpuTest.TraversalsOfTwoFourAndEightWideHierarchiesAreMeasured` (`gfx_geometry_gpu_tests`, Release,
validation off).

**Sizes.** 16 320 clusters in 1 000 groups and 309 pages (one root page: the coarsest cut is one group). Cooking takes 1.6–1.7 s.

| | 4-wide | 8-wide | 2-wide |
|---|---:|---:|---:|
| hierarchy depth, nodes | 7, 340 | 5, 151 | 12, 999 |
| graph (head without root pages), bytes per cluster | 36.9 | 36.5 | 38.2 |
| of which: nodes / groups / clusters / pages and dependencies | 1.7 / 2.0 / 32.0 / 1.2 | 1.3 / 2.0 / 32.0 / 1.2 | 2.9 / 2.0 / 32.0 / 1.2 |
| head (graph + root pages), per source triangle | 0.60 B | 0.60 B | 0.62 B |
| graph's share of the file (head + page data, zstd pages) | 4.3 % | 4.2 % | 4.4 % |

The cluster records (32 bytes) are seven eighths of the graph; the hierarchy is under 5 % of it at any width.

**Page codecs.** Every page decoded on one thread by `read_geometry_page()` (checksum, decompression, decoding into the GPU
layout: 33.4 MiB decoded):

| codec, compression | page data, bytes per triangle | decoded GiB/s | M triangles/s (every level) |
|---|---:|---:|---:|
| meshoptimizer, zstd (the default) | 12.9 | 0.82–0.83 | 50–51 |
| meshoptimizer, LZ4 | 13.9 | 1.09–1.10 | 67–68 |
| meshoptimizer, stored | 14.5 | 1.14–1.16 | 70–71 |
| DGF, zstd | 18.8 | 0.51–0.52 | 31–32 |
| DGF, stored | 23.9 | 0.69–0.78 | 42–48 |

DGF (AMD's Dense Geometry Format, encoded losslessly on the same grid) holds 16 198 of the 16 320 clusters in blocks — 122
coarse clusters span 2^16 grid steps or more and go through meshoptimizer's codecs — but stores 1.46 times the bytes with zstd
(1.65 stored: DGF's blocks are fixed-size and leave less for zstd to find) and decodes 37 % slower on the CPU. Its value is for
hardware that reads DGF blocks directly (ray tracing acceleration structures built from them), not for decoding into vertex
buffers: **meshoptimizer stays the default**, DGF a sidecar choice (`"codec": "DGF"`). A page (110 KiB decoded on average) takes
about 0.13 ms with the default codec: a loading thread decodes about 7 800 pages a second.

**The graph: verification, hashing, copy, against its size.**

| source triangles | head | `GeometryView::parse()` | parse GiB/s | XXH3 GiB/s | copy GiB/s |
|---:|---:|---:|---:|---:|---:|
| 15 500 | 12 KiB | 0.003 ms | 3.4 | 32 | (cache) |
| 62 500 | 39 KiB | 0.013 ms | 2.9 | 32 | 62 |
| 250 000 | 150 KiB | 0.051 ms | 2.8 | 32 | 60–65 |
| 1 000 000 | 589 KiB | 0.21 ms | 2.7 | 32 | 63–66 |

`parse()` checks every record once (ranges, the hierarchy, dependencies, decoded sizes): 2.7 GiB/s, linear in the head's size
— 0.21 ms a million source triangles. **One graph per geometry stays** (no chunked graph): a geometry of 10 million triangles
has a 6 MB head read in about 6 ms and checked in about 2 ms on a loading thread; chunks pay off only for single geometries far
larger (tens of millions of triangles a geometry), which scenes avoid by cutting meshes (a follow-up if one is needed).

**Request → first coarse mesh** (a pack on disk mounted for unbuffered reads: every read reaches the SSD):

| head read (589 KiB, one read through the virtual filesystem) | `parse()` | `add_geometry()` + first `update()` (root page decoded and uploaded to a simulated GPU, page-table copy written) | total |
|---:|---:|---:|---:|
| 0.52–0.57 ms (1.0–1.1 GiB/s) | 0.21–0.23 ms | 0.45–0.55 ms | 1.1–1.4 ms |

**Graph first against interleaved.** The head holds the root pages, so one read gives a drawable coarse mesh; an interleaved
layout (the graph, then the root pages read from the page data) needs two dependent reads: 0.25–0.28 ms against 0.28–0.33 ms
(+14–19 %) for a 1 KiB root page, and the gap grows with the root pages' size and the device's latency. **Graph first stays.**

**Traversals, 2-, 4- and 8-wide.** The CPU (`select_geometry_clusters()`, one thread, every page resident, 256 views from 0.5 to
40 units, 1 pixel on 1 080 lines; 1 867 clusters drawn a view on average):

| | nodes visited a view | µs a view | ms per million clusters drawn |
|---|---:|---:|---:|
| 2-wide | 293 | 46–49 | 24.8–26.1 |
| 4-wide | 106 | 44–45 | 23.6–23.9 |
| 8-wide | 52 | 42.5–44 | 22.8–23.6 |

The GPU (the test shader: a pass per hierarchy level with indirect dispatches, then groups, then clusters, a barrier between
passes; a torus of 102 400 triangles in clusters of 64, every page resident, 48 views, timestamps around the passes):

| | depth, passes | RTX 5060 median | Intel UHD (RaptorLake) median |
|---|---:|---:|---:|
| 2-wide | 11, 27 | 222–228 µs | 610–615 µs |
| 4-wide | 6, 17 | 181 µs | 529–531 µs |
| 8-wide | 5, 15 | 179–183 µs | 530–532 µs |

The traversal's time is the passes' latency (about 10 µs a pass on the RTX 5060, 30 µs on the Intel GPU) more than the nodes'
work: 8-wide saves two passes over 4-wide and nothing measurable; on the CPU it is 1–4 % faster. **4-wide stays the default**
(8-wide as `hierarchy_width`): the difference is within the run-to-run noise on both, and 4-wide nodes cull at a finer grain
for traversals that do more per node (frustum and occlusion culling weigh nodes more — measure them there). 2-wide is slower
everywhere (15–25 % on the GPU).

Reproducing: `build/release/benchmarks/assets/gfx_geometry_benchmark.exe --triangles 1000000` (about a minute; `--repetitions`,
`--threads`, `--directory` for the pack's place), and `GFX_TEST_VALIDATION=0 build/release/tests/assets/gfx_geometry_gpu_tests.exe
--gtest_filter=*Measured*`. CTest runs `AssetBenchmark.GeometrySmoke` (20 000 triangles).

## 10. World streaming (asset manager AM8.3, 2026-12-06)

`gfx_world_simulation` (benchmarks/assets) streams a seeded world from a pack on disk — 48 × 48 cells of 64 m (2 304 cells,
14 112 assets, 73 728 instances, 348 MB cooked), load/unload radius 256/320 m, prediction 2 s, activation budget 1 ms, a drawing
stand-in of 4 µs per instance, 4 decoding threads, unbuffered reads on the NVMe SSD — while a source walks a closed path at
2, 6, 30 and 120 m/s and then fast-travels four times, 15 s a scenario at 60 frames a second in real time (Release, one run each;
latencies include the loading screen's unpaced loads).

**With the reference physics world** (`--physics`: every cell's collision boxes as colliders of a static body, the world stepped
every frame), one pump a frame (pump, then the streamer's update):

| Scenario | Entered not ready | Hitches (> 4 ms) | Worst frame | Update p50 / p99 | Request → ACTIVE p50 / p99 | Cells/s | MB/s | Prefetch hits | Physics step p99 |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| walk 2 m/s | 0 | 0 | 0.16 ms | 0.006 / 0.039 ms | 8.0 / 66 ms | 0.2 | 0.0 | 3 of 3 | 0.19 ms |
| walk 6 m/s | 0 | 0 | 0.17 ms | 0.006 / 0.151 ms | 6.2 / 89 ms | 0.9 | 0.1 | 11 of 13 | 0.18 ms |
| walk 30 m/s | 0 | 0 | 0.82 ms | 0.008 / 0.177 ms | 66 / 69 ms | 4.7 | 0.7 | 63 of 71 | 0.25 ms |
| walk 120 m/s | 0 | 0 | 1.00 ms | 0.020 / 0.355 ms | 66 / 99 ms | 18.9 | 2.9 | 252 of 285 | 0.42 ms |
| 4 fast travels | 0 | 0 | 0.95 ms | 0.006 / 0.842 ms | 66 / 99 ms | 19.1 | 3.0 | 8 of 15 | 0.29 ms |

Fast travel to the minimal set ACTIVE: 84 ms (4 travels). Without physics the same within noise (worst frame 0.84 ms at 120 m/s).

**A cell takes four pumps.** Its manifest is filed at a pump (requests made after a pump wait for the next) and published at the
next; its assets the same: request → ACTIVE is four frames, 66 ms at 60 Hz, whatever the IO (the loading screen, pumping without
waiting, loads its 49 cells in 12–35 ms; the walks read 3 MB/s at most). **Pump, update, pump** (`--pumps 2`) starts the update's
requests in the same frame: two frames.

| one pump → two pumps a frame | Request → ACTIVE p50 / p99 | Fast travel | Worst frame |
|---|---:|---:|---:|
| walk 30 m/s | 66 / 69 → 33 / 49 ms | | 0.82 → 0.81 ms |
| walk 120 m/s | 66 / 99 → 33 / 66 ms | | 1.00 → 0.95 ms |
| 4 fast travels | 66 / 99 → 49 / 82 ms | 84 → 51 ms | 0.95 → 1.38 ms |

At these speeds the prediction (2 s ahead) hides either: no entry into a cell not ACTIVE with one pump. A faster source, a
shorter prediction or larger cells shorten the margin, and the second pump doubles it; the examples (AM9) pump twice.

Reproducing: `build/release/benchmarks/assets/gfx_world_simulation.exe [--physics] [--pumps 2] [--report <file.md>]` (about
80 s; `--cells`, `--cell-size`, `--speeds`, `--seconds`, `--fast-travels`, `--load-radius`, `--unload-radius`, `--budget-ms`,
`--instance-us`, `--threads`, `--hitch-ms`, `--seed`, `--directory` for the pack's place). CTest runs `WorldSimulation.Smoke`.

## 11. The validation layers with the GPU physics (2026-12-13)

The user: Debug sessions with the GPU XPBD backend run far slower than any other — is it the validation layers, and can they be
made faster? It is the layers, and two things multiply each other there: the number of commands a frame records, and the
layer's locks, which MinGW makes slow and which two recording threads fight over.

**Measured** (`gfx_open_world_example` built in Release with `--validation`, 250 frames, the CTest world: 8 × 8 cells, detail 5,
a 2048² texture, 16 characters; RTX 5060; median frame times, the display paces frames at 240 Hz = 4.17 ms; the layer's checks
switched off one by one with `VK_KHRONOS_VALIDATION_<SETTING>=false`):

| Layer checks | Before (a draw per bone) | After (instanced) |
|---|---|---|
| no layers (Release or Debug build) | 4.17 ms | 4.17 ms |
| every check (the default) | 299.9–307.5 ms | 61.7–71.1 ms |
| core checks off (`VALIDATE_CORE`) | 161 ms | 35.4 ms |
| thread-safety checks off (`THREAD_SAFETY`) | 141 ms | 40.0 ms |
| both off | 28.8 ms | 4.18 ms |
| fine-grained locking off (`FINE_GRAINED_LOCKING`) | 299.9 ms | — |

The other checks (shaders, command buffers, objects in use, image layouts, queries, object lifetimes, stateless parameters,
unique handles) cost a few percent each. The virtual world example — the same drawing, the same streaming, no physics world —
runs at 4.17 ms with every check on. Debug code without the layers runs the open world at the display's pace too.

**Why.** Two causes:

1. **Commands.** The GPU physics step records some 500 commands (about 255 dispatches and 262 barriers for a small world, §5's
   `REUSE_RECORDING` row) on the world's thread, and the open world drew a character's bones and joints as a draw each (about
   43 a character: 700 draws and as many push constants for 16). The layer checks each command. The example now draws every
   bone, joint and ball with two instanced draws (`MeshRenderer::draw_instances()`: 64-byte instance records in a per-frame
   buffer read by the vertex shader): 300 → 62–71 ms.
2. **Locks.** The MSYS2 build of the layer (GCC, libstdc++) guards its object maps and its thread-safety counters with
   `std::shared_mutex`, which libstdc++ builds on winpthreads' `pthread_rwlock` on MinGW: about 900 ns to take and release even
   uncontended (measured 2026-11-14; gfx's own code uses `gfx::SharedMutex`, an SRW lock, instead), and its readers wait for
   each other in the kernel. Twelve stack samples (gdb attached to the running example) put both recording threads — the main thread on its
   draws and push constants, the physics world's thread on the step's barriers — in `WaitForSingleObject` inside
   `pthread_rwlock_rdlock`, `pthread_rwlock_wrlock` and `pthread_rwlock_unlock` called from the layer, in every sample. That is
   why each set of checks alone costs half and both nothing: each takes those locks, and what costs is the two threads waiting
   for each other, not the checks' own work — one recording thread (the virtual world) costs almost nothing. More characters
   meant more draws and longer waits: 205 ms a frame with 4 characters, 307 ms with 16 (before instancing).

**Under the debugger.** gdb adds little to a running frame (the open world validated: a 60–63 ms median with or without
gdb), but NVIDIA's shader compiler (`nvgpucomp64.dll`) registers each shader it compiles through GDB's JIT interface
(`__jit_debug_register_code`), where gdb stopped the program and read the object in: compiles after a rebuild crawled, and a
program closed while the driver still compiled stayed in `vkDestroyDevice` (the animation example: still there two minutes
later, so the debugging session did not end). Every gdb launch configuration now skips that library's symbols
(`"symbolLoadInfo"`), which keeps gdb's breakpoint out of it: the sessions replayed against the C++ extension's debug adapter
end 0.5–8 s after their window closes.

**What a Debug session can do now:**
- The examples draw with few commands (above); the scripted open-world run in Debug with the layers takes 146–163 s on the
  Intel UHD and 156–278 s on the RTX 5060 (about 13 minutes before).
- `VK_KHRONOS_VALIDATION_THREAD_SAFETY=false` in a launch configuration's environment halves what is left (gfx gives each
  thread its own command pools and locks each queue, which those checks verify); both core and thread-safety checks off is
  as fast as no layers, but checks nothing that matters.
- **A layer built with fast locks** takes the second cause away: since 2026-12-15 the tests and launch configurations use
  MSYS2's clang64 build (below).

**The clang64 layer (2026-12-15).** MSYS2's `mingw-w64-clang-x86_64-vulkan-validation-layers` 1.4.350.0 — the ucrt64 layer's
version, built with Clang and libc++, whose `std::shared_mutex` is an SRW lock — validates the same open-world frames at the
display's pace: a 4.16–4.17 ms median against 61.3–61.5 ms for the ucrt64 layer, in runs alternated between the two (the Debug
build, `--validation`, 600 frames, the CTest world, RTX 5060; no validation message from either). It catches what the other
catches: the headless example without its queue-family release barrier gets `VUID-vkQueueSubmit2-commandBuffer-03879` from both.

It cannot be used where MSYS2 installs it. It imports `libSPIRV-Tools.dll` and `libSPIRV-Tools-opt.dll`, the names of the
ucrt64 builds every Debug program already holds (glslang's), and Windows binds a DLL to an already loaded module of the same
name: the layer failed to load with error 127 (a procedure not found — libc++'s mangled names against libstdc++'s).
`cmake/GfxValidationLayer.cmake` therefore copies it at configure time into `<build>/vulkan-validation-layer`, with those two
renamed `vvlSPIRV-Tools*.dll` in every import (names of the same length, so nothing else in the files moves;
`cmake/tools/copy_with_imports.cpp`, built by `try_compile`); the Vulkan loader finds `libc++.dll` and `libunwind.dll` beside the
layer. CTest (`VK_ADD_LAYER_PATH`), the test harness (`GFX_TEST_VULKAN_LAYER_DIRECTORY`) and every launch configuration use
that folder. Without the clang64 package, or with `-DGFX_VULKAN_FAST_VALIDATION_LAYER=OFF`, the folder holds a manifest naming
the system's layer by its absolute path, so the same folder works either way. To install it (about 11 MiB with libc++, libunwind,
SPIRV-Tools and a loader), then reconfigure:

```bash
pacman -S --needed mingw-w64-clang-x86_64-vulkan-validation-layers
```

## 12. The asset manager's targets (AM10.2, 2026-12-16)

The asset manager's design ([asset-manager-design.md](asset-manager-design.md) §12) set eleven targets; AM10.2 measured each
and fixed what missed (the record, with before and after, is the design's "AM10.2 as built"). Release, i9-14900HX, Micron NVMe,
RTX 5060 Laptop and Intel UHD; medians of repeated runs.

| Metric | Target | Measured | Measured with |
|---|---|---|---|
| resolve, uncontended / 16 threads p99 | ≤ 5 ns / ≤ 15 ns | 1.73 ns / 6.6 ns | `gfx_asset_benchmark` |
| submit cached or deduplicated / new batched | ≤ 200 ns / ≤ 1 µs | 62 ns / 95 ns | `gfx_asset_benchmark` |
| heap allocations per steady-state frame | 0 | 0 | `gfx_world_simulation --check-allocations` |
| `pump()` at 100k live assets, ~1 000 completions/s | ≤ 0.2 ms | 7.3 µs inline, 12.9 µs whole pipeline | `gfx_asset_benchmark` |
| IO throughput (128 KiB reads, QD ≥ 8) | ≥ 90 % | 99–100 % at 16 and 32 in flight (65–69 % at 8; the manager keeps 32+) | `gfx_asset_io_benchmark` |
| zstd decompression scaling to 6 workers | ≥ 80 % | 84–86 % | `gfx_asset_benchmark` |
| VT tile / geometry page latency at 60 Hz | p50 ≤ 3, p99 ≤ 8 frames | tiles p50 1–3, p99 3–6; pages p50 1–4, p99 4–7 | `gfx_streaming_latency` |
| cell request → LOADED | p99 ≤ 250 ms | 33–82 ms | `gfx_world_simulation --pumps 2` |
| activation cost | ≤ 1.0 ms a frame | ≤ 1.00 ms | `gfx_world_simulation` |
| frames stalled > 1 ms by the manager | 0 | 0 | `gfx_world_simulation` |
| metadata per asset | ≤ 128 B | 119.1 B | `gfx_asset_benchmark` |

**World streaming** (`gfx_world_simulation --pumps 2 --check-allocations`: the 48 × 48-cell world of §10, a source walking at
2/6/30/120 m/s, then four fast travels, 15 s each at 60 frames a second; latencies after the loading screen):

| Scenario | Entered not ready | Initial load ms | Late frames | Hitches | Worst frame ms | Update p50 / p99 ms | Activation max ms | Request → LOADED p50 / p99 ms | → ACTIVE p50 / p99 ms | Cells/s | MB/s | Prefetch hits | Colliders | Physics step p99 ms |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| walk 2 m/s | 0 | 30.1 | 0 | 0 | 0.19 | 0.004 / 0.043 | 0.138 | 33.03 / 33.03 | 33.03 / 33.03 | 0.2 | 0.0 | 3 of 3 | 0 | 0.000 |
| walk 6 m/s | 0 | 26.7 | 0 | 0 | 0.19 | 0.005 / 0.137 | 0.652 | 33.03 / 33.03 | 33.03 / 33.03 | 0.9 | 0.1 | 11 of 13 | 0 | 0.000 |
| walk 30 m/s | 0 | 12.1 | 0 | 0 | 0.79 | 0.004 / 0.143 | 0.771 | 33.03 / 49.28 | 33.03 / 49.28 | 4.7 | 0.7 | 63 of 71 | 0 | 0.000 |
| walk 120 m/s | 0 | 11.7 | 0 | 0 | 1.06 | 0.016 / 0.266 | 1.000 | 33.03 / 49.28 | 33.03 / 66.06 | 18.9 | 2.9 | 252 of 285 | 0 | 0.000 |
| 4 fast travels | 0 | 12.2 | 0 | 0 | 1.28 | 0.004 / 1.039 | 0.999 | 49.28 / 81.79 | 51.38 / 81.79 | 19.2 | 3.0 | 8 of 15 | 0 | 0.000 |

| Scenario | Pumps a frame p99 / worst ms | Frames stalled > 1 ms by the manager | Steady-state frames | of them allocating (main thread) | Allocations on the main thread / other threads |
|---|---|---|---|---|---|
| walk 2 m/s | 0.004 / 0.177 | 0 | 780 | 0 | 0 / 3 |
| walk 6 m/s | 0.037 / 0.179 | 0 | 780 | 0 | 0 / 12 |
| walk 30 m/s | 0.016 / 0.023 | 0 | 780 | 0 | 0 / 56 |
| walk 120 m/s | 0.022 / 0.039 | 0 | 780 | 0 | 0 / 219 |
| 4 fast travels | 0.030 / 0.067 | 0 | 780 | 0 | 0 / 250 |

The allocations on other threads — about one per cell loaded — are each manifest's decoded copy (the asset's own storage).

**Streaming latency** (`gfx_streaming_latency`: an 8192² virtual texture over 4 096 m and a field of 7 225 instances of four
250 000-triangle meshes, flown over at 10, 30 and 120 m/s and with cuts every 3 s, 20 s each, 60 frames a second; frames from the
first feedback naming a tile or page to its upload — a renderer adds its frames in flight):

| Sink | Scenario | Tile p50 / p95 / p99 frames | Page p50 / p95 / p99 frames | Texture update p50 / p99 / max ms | Geometry update p50 / p99 / max ms |
|---|---|---|---|---|---|
| simulated | flight 10 m/s | 1 / 3 / 3 | 3 / 4 / 4 | 0.056 / 0.112 / 0.144 | 0.021 / 0.113 / 2.078 |
| simulated | flight 30 m/s | 1 / 3 / 3 | 1 / 4 / 4 | 0.057 / 0.099 / 0.134 | 0.023 / 0.086 / 1.615 |
| simulated | flight 120 m/s | 1 / 1 / 3 | 1 / 3 / 4 | 0.063 / 0.130 / 0.206 | 0.048 / 0.173 / 0.784 |
| simulated | cuts every 3 s, 30 m/s | 1 / 3 / 3 | 1 / 4 / 4 | 0.059 / 0.117 / 0.192 | 0.031 / 0.112 / 0.740 |
| RTX 5060 | flight 10 m/s | 3 / 4 / 4 | 4 / 6 / 7 | 0.062 / 0.191 / 0.284 | 0.038 / 0.193 / 1.329 |
| RTX 5060 | flight 30 m/s | 1 / 3 / 3 | 1 / 4 / 4 | 0.061 / 0.188 / 0.368 | 0.041 / 0.208 / 1.332 |
| RTX 5060 | flight 120 m/s | 1 / 1 / 3 | 1 / 3 / 4 | 0.070 / 0.175 / 0.274 | 0.048 / 0.252 / 0.594 |
| RTX 5060 | cuts every 3 s, 30 m/s | 1 / 3 / 3 | 1 / 4 / 4 | 0.060 / 0.185 / 0.265 | 0.035 / 0.256 / 0.571 |
| Intel UHD (locked) | flight 10 m/s | 1 / 4 / 4 | 4 / 6 / 6 | 0.056 / 0.186 / 388.827 | 0.033 / 0.258 / 441.443 |
| Intel UHD (locked) | flight 30 m/s | 1 / 3 / 3 | 1 / 5 / 5 | 0.057 / 0.295 / 460.188 | 0.041 / 0.409 / 512.678 |
| Intel UHD (locked) | flight 120 m/s | 1 / 1 / 3 | 1 / 4 / 5 | 0.037 / 0.198 / 500.842 | 0.039 / 0.260 / 463.413 |
| Intel UHD (locked) | cuts every 3 s, 30 m/s | 1 / 4 / 6 | 1 / 4 / 6 | 0.026 / 0.370 / 468.575 | 0.022 / 0.203 / 510.587 |

The geometry provider's loads were 16 a frame, 32 in flight until AM10.2: pages p50 5, p99 9 frames at 10 m/s. On the Intel UHD
with the workstation locked, the driver's kernel submission blocked the updates up to 0.5 s a few times a second (the RTX 5060
never did; the latencies in frames held). The geometry update's rare maxima grew with its loads (0.6–2.1 ms on the simulated
GPU and the RTX 5060, against 0.3–0.4 ms at 16 a frame); its p99 stays at 0.09–0.26 ms.

**Decompression** (`gfx_asset_benchmark`, a 128 KiB chunk per thread, zstd level 3, a context per thread): 1.76–1.81 GiB/s on one
thread, 9.06–9.24 GiB/s on six — 84–86 % of six times one; `compute_scaling` (a register-only loop) reaches 92 %: the rest of the
loss is the processor's clock with more cores busy, not the decoder.

### 12.1 Gates and the soak (AM10.3)

**Micro benchmarks against this machine's baseline** (`gfx_asset_benchmark --check-baseline benchmarks/assets/baselines`;
CTest `AssetBenchmark.Gate` with `GFX_RUN_BENCHMARKS=1`): medians of ten runs, a median more than 5 % above the baseline's
measured again twice before it counts, the design's targets judged after that. The baseline is the median of three whole runs;
the process keeps to the performance cores at high priority, and the scaling benchmarks put each thread on a core of its own.
How steady that is (same binary, minutes apart):

| Setting | Gated benchmarks beyond ±5 % after confirmations |
|---|---|
| unpinned, baseline from one run | 4 of 30 (+5.7 to +8.6 %) |
| performance cores, baseline from one run | 2 of 30 (+5.0, +5.6 %), the whole pipeline's pump +18 to +24 % |
| performance cores, baseline the median of three runs | 0 of 30 (−9.7 to +3.6 %), zstd on six workers 83.2 % (each thread on a core of its own) |

The whole pipeline's pump, the 16-thread percentiles and the metadata count are judged on their targets only (their time depends
on other threads, or times a setup).

**The macro run's gate** (`gfx_world_simulation --check-targets --check-allocations --pumps 2`; CTest `WorldSimulation.Gate`):
walks at 2, 6, 30 and 120 m/s and four fast travels, 15 s each: no entry into a cell not ACTIVE, no hitch, no stall (a
frame's pumps p99 at most 0.195 ms, worst 0.389 ms), activation at most 0.998 ms (budget 1 ms), request → LOADED p99 33–66 ms
(target 250 ms), no allocation on the frame's thread in 780 counted frames a scenario.

**The soak** (`gfx_world_simulation --soak 60 --check-targets --check-allocations --pumps 2`; CTest `WorldSimulation.Soak`): one
simulated hour, 216 000 frames of 1/60 s at 1 ms of real time each, over 48 × 48 cells of 64 m (14 112 assets, 348 MB
cooked), the loop path at 30 m/s with a fast travel away and back every five minutes, the manager under a 64 MiB CPU budget:

| Minute | Private MiB | Manager CPU MiB | Live assets | Cells held | Worst frame ms | → LOADED p99 ms | → ACTIVE p99 ms |
|---|---|---|---|---|---|---|---|
| 1 | 14.1 | 48.9 | 2 374 | 87 | 0.574 | 6.9 | 7.2 |
| 10 | 14.6 | 64.0 | 3 116 | 86 | 0.665 | 14.9 | 14.9 |
| 20 | 15.2 | 64.0 | 3 116 | 84 | 0.396 | 4.0 | 4.1 |
| 30 | 15.8 | 64.0 | 3 133 | 86 | 0.521 | 2.9 | 3.3 |
| 40 | 15.8 | 64.0 | 3 130 | 86 | 0.523 | 2.9 | 3.2 |
| 50 | 15.8 | 64.0 | 3 124 | 86 | 0.562 | 4.0 | 4.3 |
| 60 | 15.8 | 64.0 | 3 124 | 87 | 0.437 | 13.9 | 13.9 |

226 s of real time; 22 fast travels; 16 361 cells activated, 107 273 assets evicted; no hitch (> 4 ms), no stall, no entry into a
cell not ACTIVE, no allocation on the frame's thread (15 303 on other threads: the cells' manifests). Memory after the first
sixth: the manager's bytes +0.001 MiB over the run (at its budget), the private bytes' least-squares line +0.73 MiB (the heap
reaching its working size by minute 30, then flat). The soak found two rare allocations on the frame's thread (the streamer's
scratch lists growing the first time a larger set of cells than ever before was loaded or covered by a fast travel; now reserved).

Reproducing (Release; the profile preset for `--trace`):

```powershell
build\release\benchmarks\assets\gfx_asset_benchmark.exe --benchmark_repetitions=5 --benchmark_report_aggregates_only=true
build\release\benchmarks\assets\gfx_asset_io_benchmark.exe --size 2048
build\release\benchmarks\assets\gfx_streaming_latency.exe [--device 0|1] [--speeds 10,30,120] [--loads-per-frame n] [--loads-in-flight n]
build\release\benchmarks\assets\gfx_world_simulation.exe --pumps 2 --check-allocations [--report <file.md>]
build\profile\benchmarks\assets\gfx_world_simulation.exe --pumps 2 --trace <directory>
build\release\benchmarks\assets\gfx_asset_benchmark.exe --check-baseline benchmarks\assets\baselines   # or --record-baseline
build\release\benchmarks\assets\gfx_world_simulation.exe --check-targets --check-allocations --pumps 2
build\release\benchmarks\assets\gfx_world_simulation.exe --soak 60 --check-targets --check-allocations --pumps 2 --report soak.md
```

## 13. Water on the GPU (2026-12-20)

What rivers and lakes ([water-design.md](water-design.md)) cost a world of the GPU backend. Release, no validation layers, GPU
timestamps, on the RTX 5060 Laptop and on the Intel UHD of the same machine. The scene is the one the request set its budget for (2 ms
of GPU for the water): a river of 80 × 40 m and 2 m deep in **50 tiles of the finest level** (51 200 cells of 25 cm), **50 moving
bodies** in it (spheres, boxes, capsules, cylinders, hulls), **300 static colliders** standing in it or beside it, 4 substeps, one
update a substep; a minute of simulated time (3 600 steps of 1/60 s).

| | RTX 5060 Laptop | Intel UHD |
|---|---|---|
| **The water, a step**: median (95 % under) | **0.47 ms** (0.53) | **4.3 ms** (5.1) |
| The whole step, the bodies' own physics included | 1.9 ms (2.6) | 7.9 ms (9.0) |
| + its surface and curtains written for a renderer | + 0.15 ms | + 1.0 ms |
| + every debug view on | + 0.15 ms | + 0.4 ms |
| Water no boundary explains, after the minute | 0.06 l of 6 448 m³ | 0.03 l of 6 448 m³ |

The budget is met with three quarters to spare on the discrete GPU. The integrated one takes twice the budget; it does run the
scene in real time (60 steps a second) with half a frame left.

**Where the half millisecond goes** (RTX 5060, ms a step over the 4 substeps; `EachPassIsMeasured` prints both GPUs' tables):

| Pass | Before | Now |
|---|---|---|
| `water_bodies`: the room the bodies take of the cells | 0.14 | 0.14 |
| `water_pressure`: the surface the bodies feel, between updates | 2.41 | 0.10 |
| `water_couple`: lift, drag, added mass, the water's reaction | 1.14 | 0.09 |
| `water_update`: the flow (reconstruction, fluxes, friction, sources) | 0.08 | 0.08 |
| `water_obstacles`: the open shares of cells and faces | 0.05 | 0.05 |
| `water_ghosts`, `water_summaries` | 0.02 | 0.02 |

"Before" is the first measurement: the flow itself was cheap, but a body was one invocation, which walked its columns and facets
— several hundred — one after the other. They now have a **workgroup per body**: its 64 invocations share the cells
looked at, the facets and the columns, and the sums are taken in the order of the invocations, so the bits stay the same whichever
runs first. 24 and 12 times faster; the water as a whole from 3.1 to 0.47 ms. What the same work costs on the Intel GPU
went from 7.7 to 4.3 ms, of which the update is 1 ms.

**What is still costs nothing.** A lake of 256 × 256 m, 3 m deep, a second after a crate fell into its middle, its ripples
fading over 4 m (`AWideLakeCostsWhatMovesInIt`):

| The water, a step | RTX 5060 Laptop | Intel UHD | Tiles simulated |
|---|---|---|---|
| One grid of 25 cm cells (a million), all simulated | 2.29 ms | 25.2 ms | 1 024 of 1 024 |
| The same, still tiles left out (`still_speed`, the default) | 0.36 ms | 2.4 ms | 26 of 1 024 |
| Tiles of five levels, all simulated | 0.31 ms | 4.1 ms | 52 of 52 |
| The same, still tiles left out | 0.30 ms | 2.8 ms | 24 of 52 |

The levels of detail do most of it; still tiles a third more on the Intel GPU, and nothing that shows on the RTX, where 0.3 ms is
what a step costs at least. Water that flows, however slowly (the river of the scene above, the valley's lake), is never still; nor, for minutes, a closed
lake sloshing from shore to shore after something disturbed it (a wave as long as the lake, which no fading slows down), unless
`still_speed` is above that wave's speed.

What moves the figure: tiles (the update and the ghosts), bodies in the water (about 2 µs each and pass), and updates a substep.
Those follow the CFL number: with 25 cm cells and 4 substeps a step one is enough while the flow's speed along x, its speed along z
and twice the waves' stay under 21.6 m/s together — 12 m/s in 2 m of water, or still water 11 m deep. Coarser cells under
deep water (`WaterDescription::finest_cell_size`, levels) keep it at one.

Reproducing:

```powershell
build\release\tests\physics\gfx_physics_gpu_xpbd_tests.exe --gtest_filter=*WaterMeasurement*
build\release\examples\physics_sandbox\gfx_water_example.exe --script
```

### 13.1 The stress test (2026-12-20)

The water playground's stress test (`gfx_water_playground --scene stress`, launch configuration "gfx: Water stress test
(profiled)"): a pond fed by a flooded river, 300 things afloat and one thrown every other step (the oldest removed past 260), four
wave machines, a reservoir's gate opening and closing every 12 s, 120 posts in the river and 180 posts and stones in the pond — 900
bodies, 530 of them in 88 tiles of the finest level (90 000 cells), 330 obstacles; 4 substeps of 1/240 s. The profile build (Release
with the profiler), RTX 5060 Laptop.

| ms a step | Before | First round | Now |
|---|---|---|---|
| **The water on the GPU, alone**: median (95 % under) | **2.03** (3.10) | **1.31** (2.43) | **1.26–1.39** (1.99–2.43) |
| **The same beside a drawn frame**: median (95 % under) | | 2.21 (2.46) | **1.97–2.05** (2.19–2.26) |
| `water_body_cells`, `water_bodies`: the room bodies take of the cells | 0.73 | 0.24 | 0.17, 0.08 |
| `water_couple`: lift, drag, added mass | 0.38 | 0.35 | 0.37 |
| `water_obstacles`: open shares; raised beds | 0.24; 0.08 | 0.15; 0.04 | 0.06; 0.03 |
| `water_update`, `water_ghosts`: the flow | 0.18, 0.06 | 0.18, 0.07 | 0.18–0.24, 0.07–0.09 |
| `water_pressure` | 0.14 | 0.13 | 0.13 |
| `water_render`: surface; curtains (for the renderer) | 0.12; 0.03 | 0.12; 0.03 | 0.07; 0.04 |
| **The water's planning on the CPU** (the physics thread) | **1.16** | **0.55** | **0.40–0.44** |

"Alone" is 8 steps a frame (most steps have no frame drawn beside them), "beside a drawn frame" one step a frame, whose drawing
(4 ms of GPU: 840 bodies, the water's surface, 4x MSAA at 1600 x 900) runs on the graphics queue while the step runs on the compute
queue: the water's passes then share the GPU's cores and their timestamps stretch, while the drawing goes on. Medians and the
95th percentile over 3 200 and 400 steps, four runs each; the passes are the profiler's means over 600 steps. The planning on the
CPU rose to 0.6–0.85 ms in runs where the editor's indexer kept the processor busy.

What changed ([water-design.md §E](water-design.md), "Follow-up after W8"): the bodies' pass split in two — a workgroup per tile
and piece over it clips the piece's columns once and writes its share of each cell, then a workgroup per part of a tile sums them in
the lists' order (a tile walked up to 50 pieces in turn while most of the GPU waited); a tile's values in six workgroups in the
obstacles' passes; the obstacles' boxes in shared memory; a hull's planes read four at a time; the lanes' sums by halves; on the
CPU, the static obstacles listed again only when a static collider changes (each body destroyed re-listed them: 0.72 ms), the
tiles visited through templates instead of `std::function` (allocated at every visit), as far as the coarsest tile present needs.
Then: the renderer's shore found once a cell instead of sixteen lookups a vertex; the thick obstacles' sixteen samples a cell taken
by the whole workgroup instead of the few invocations beside a rock.

What is left is mostly latency, not work. Each pass of a workgroup per body starts with a chain of reads that depend on each other
(the shape tables, the body's record, its pieces, their shapes), about 0.04 ms a dispatch for 530 bodies whatever the pass does
after; a pass with no work takes 0.02 ms. A substep has six such dependent passes. Measured and dropped: the look around a body
split into a pass of its own (the two took what the one did), its walks taken four steps at a time, the pressure run beside the
ghosts without a barrier, the graphics queue given a lower priority than the physics (no change from any).

**Frames.** The playground's summary breaks a frame down (`frames: their own work on the CPU ..., waiting for the display ...;
drawn in ... ms of GPU`). With the workstation locked, presentation is paced at about four frames a second: 248 ms a frame of
waiting for the display, against 0.5–1.0 ms of the frame's own work on the CPU and 4 ms of drawing on the GPU. A frame costs those
4–5 ms; the physics' step, 60 a second whatever the frame rate, adds its share (the water's 1.3–2.0 ms a step).

The slowest twentieth are the steps that need two updates a substep (the flood and the gate's water reach 18 m/s) and those whose
timestamps the frame's rendering stretched. The GPU world's whole step (6 ms) is the solver of the 900 rigid bodies.

```powershell
build\profile\examples\physics_sandbox\gfx_water_playground.exe --scene stress --profile --trace water_stress_trace.json --budget 2
build\release\examples\physics_sandbox\gfx_water_playground.exe --script
```

### 13.2 The water around the player: two ways compared (2026-12-26)

The playground draws the water around its player finer than the simulation's 25 cm cells in two ways ([water-design.md §E](water-design.md),
"Follow-up after W8 (2026-12-26)"): **approach A** (`--near visual`) tessellates a window of 16 m for the eye alone and gives it ripples of
its own; **approach B** (`--near simulated`) makes the simulation's cells finer around the player and draws the same window over them.

Since the same day the simulation's cells grow with the distance to the player in every way but the first (`Water::set_viewers()`): 25 cm within
12 m of them, 50 cm to twice as far, and so on. Before, a scene with shores and floating things in it had the finest cells everywhere (`uniform`).

> **These times are not a graphics card's.** They were taken in a Linux container without one, on Mesa's software driver (llvmpipe, 4
> threads): they rank the ways and tell where the work goes, not what a frame costs on the RTX 5060. The counts beside them (tiles,
> updates, cells) are the same on every device. Two rounds; the drawing's times differ by up to 22 % between them, the water's by up to 16 %.

1280 × 720, one step of 1/60 s a frame, 66 frames, medians after the first 26:

| wading in the pond | water, ms a step | drawing, ms a frame | together | finest cell | tiles | updates a substep | cells updated a step |
|---|---|---|---|---|---|---|---|
| `uniform`: as it was, 25 cm wherever something happens | 52.5 | 127.8 | 180.3 | 25 cm | 81 | 1 | 0.27 M |
| `off`: cells by the distance, the old look | 34.5 | 113.3 | 147.8 | 25 cm | 45 | 1 | 0.18 M |
| `shading`: the new look, the old mesh | 35.1 | 267.4 | 302.4 | 25 cm | 45 | 1 | 0.18 M |
| **`visual`: approach A** | **35.3** | 535.8 | 571.2 | 25 cm | 45 | 1 | **0.18 M** |
| `simulated`, halved once: approach B | 67.5 | 479.4 | 547.0 | 12.5 cm | 57 | 2 | 0.45 M |
| `simulated`, halved twice: approach B | 122.3 | 524.1 | 646.4 | 6.25 cm | 105 | 2 | 0.78 M |
| halved once + the window's ripples | 65.7 | 506.4 | 572.0 | 12.5 cm | 57 | 2 | 0.45 M |

| crossing the river | water, ms a step | drawing, ms a frame | together | tiles | updates a substep | cells updated a step |
|---|---|---|---|---|---|---|
| `uniform` | 50.9 | 72.1 | 123.1 | 81 | 1 | 0.27 M |
| `off` | 27.4 | 71.2 | 98.6 | 37 | 1 | 0.15 M |
| `shading` | 26.5 | 180.8 | 207.2 | 37 | 1 | 0.15 M |
| **`visual`** | **27.5** | 432.3 | 459.8 | 37 | 1 | **0.15 M** |
| `simulated`, halved once | 32.9 | 398.8 | 431.7 | 46 | 1 | 0.18 M |
| `simulated`, halved twice | 82.6 | 385.8 | 468.5 | 85 | 2 | 0.69 M |
| halved once + the window's ripples | 31.4 | 406.9 | 438.3 | 46 | 1 | 0.18 M |

**What it says.**

- **Cells that grow with the distance pay for themselves**: a third to nearly half of the water's time gone (34 % wading, 46 % at the river), tiles
  from 81 to 45 and 37, with the same cells as before where the player is. What it costs is what is far away: a splash 60 m off
  arrives on time with about half of its height ([water-design.md §E](water-design.md), decision 6).
- **Drawing costs the same in both approaches**, within what two rounds differ by: the window, its reflections, caustics and foam are one code.
  Approach A's own share is its ripples (28–34 ms here, a compute pass of 512 × 512 texels whatever the screen's size).
- **Approach B pays in the physics, by steps**: finer cells ask for shorter updates, and those are the whole water's. Halved once, the pond
  needs 2 updates a substep instead of 1 (2.5 times the cells updated, about twice the time), the calm river does not (1.2 times); halved twice, both
  do (4.3 and 4.6 times). On the RTX 5060 the flow's passes took 0.10 ms for 0.20 M cells updated (§13): the extra 0.03–0.27 M of
  one halving would be **about 0.02–0.14 ms a step**, the 0.54–0.60 M of two about 0.3 ms — estimates, without the bodies' passes, to be replaced
  by a measurement.
- **Approach A leaves the physics alone**: the same tiles, updates and cells as `off`.
- **Against the water as it was**, approach A is cheaper to simulate in both scenes, B halved once is at the river and costs 1.3 times as much in the pond.
- **The look**: A shows what 25 cm cells cannot hold — a wake that opens behind the player, rings of a few centimeters, foam that follows them.
  B's fronts are cleaner and sparser: shallow water has one speed for all lengths, so finer cells sharpen a front but never make a wake;
  in return the bodies feel them. A shows more and costs the physics nothing, so it is the default; `--near simulated --refined 1 --ripples on` has both.

**Tuned while measuring** (approach A, wading): triangles of 10 pixels instead of 6 drew 19 % faster and changed 0.8 % of the pixels by more than 8 of
255; 16 pixels saved 8 % more. With that, mirrors that march the screen in clip space and fewer rays far away, a frame fell by 35 %. The
window is also cut by the distance to the player whatever the camera shows: at least 32 edges a meter beside them drew 12 % slower in both rounds,
16 (the default, `--sides`) no slower than none.

**On your machine**: this plays every scene in every way three times and writes `near_water_comparison/comparison.md`, with a picture of each and of
its triangles.

```powershell
python examples\physics_sandbox\compare_near_water.py --build
```

## 14. The render graph's compiler (R2, 2026-12-24)

The render graph ([render-design.md](render-design.md)) compiles each frame's declarations into a plan (order, barriers, aliasing,
queues, batches) and reuses it while the declarations do not change. Targets of the request: a 200-pass frame compiles in less than
1 ms, and a cached frame costs about nothing (set at 0.05 ms).

`benchmarks/render_graph` (`gfx_render_graph_benchmark`) declares a 200-pass frame shaped like a renderer's — 8 asynchronous uploads,
4 shadow cascades, a G-buffer, 16 decals, asynchronous light culling, lighting, a temporal history, bloom (8 down, 7 up), a post
chain, the output — at a reference extent of 2560 × 1440 (198 passes kept, 388 barriers on the RTX 5060, 382 on the Intel GPU: its
queues share one family). It measures declaring the frame, compiling it cold (the topology alternates between two variants so every
frame recompiles) and compiling it cached (the same declarations again). Release build, 200 frames, medians:

| | Declare | Cold compile | Cached compile |
|---|---|---|---|
| RTX 5060 | 0.017 ms | **0.43 ms** | **0.028 ms** |
| Intel UHD | 0.018 ms | **0.56 ms** | **0.032 ms** |

**What it took.** The first measurement (Debug) was 7.7 ms cold. Timing each compiler step showed placement at 5.5 of 6.8 ms: the
first fit tested every candidate offset against every member of a heap (cubic in the 170 transients). A sweep over the members in
use at the same time, sorted by offset, finds the same offset (proof in render-design.md §E R2): Debug 6.8 → 2.4 ms, Release
0.43 ms. The memory requirements the placement asks the device for (170 queries) cost 0.1 ms. What is left, Release: placement 0.22
ms (lifetimes as bit sets per pass, alias tests per pair), assembling the plan 0.07 ms, the version analysis 0.03 ms, the rest under
0.02 ms a step. The cached path compares the declarations with the cached plan's (0.03 ms for 200 passes).

**Several plans (R6, 2026-12-25).** The graph keeps the last few plans (`cached_plans`, 4 by default): frames alternating between
topologies take theirs from the cache. The benchmark's cold compilations now run on a graph keeping one plan, and a third measurement
alternates the two variants on a graph keeping several: switching to the other cached plan costs what a cached compile does (median
0.031 ms RTX 5060, 0.033 ms Intel; cold 0.41 / 0.58 ms, cached 0.036 / 0.035 ms that run). The gate judges it against the cached target.

The gate (`RenderGraphBenchmark.Gate`, label `benchmark`, run with `GFX_RUN_BENCHMARKS=1`) runs 1 000 frames with `--check-targets`
and fails when a median misses its target; targets are judged in optimized builds only.

```powershell
build\release\benchmarks\render_graph\gfx_render_graph_benchmark.exe --frames 200 --check-targets
build\release\benchmarks\render_graph\gfx_render_graph_benchmark.exe --frames 200 --device 0
```

## 15. Shadows (R7, 2026-12-25)

`Gpu/ShadowGpuTest.TheShadowPassesAreMeasured` (Release, validation off): the renderer's test scene with a field of 400 boxes at
1920 × 1080, the sun casting shadows; GPU time per frame of the shading and of every shadow pass (averages of 10 frames after 6),
Intel UHD / RTX 5060:

| GPU time per frame (ms) | Intel UHD | RTX 5060 |
|---|---|---|
| Shading, no shadows | 10.1 | 0.81 |
| Shading, cascades, one comparison | 18.1 | 1.48 |
| Shading, cascades, 4 × 4 filter | 25.8 | 2.46 |
| Shading, cascades, filter + contact shadows | 43.1 | 2.82 |
| Shading, virtual map, 4 × 4 filter | 31.6 | 1.84–2.50 |
| Four 2048² cascades (culling + drawing) | 4.3–4.4 | 0.63–0.93 |
| Virtual map, steady (192 pages hold the view, none drawn) | 4.11 | 0.32 |
| Virtual map, an instance moving (4 pages, 721 draws) | 4.49 | 0.42 |
| of which: marking / page table / culling / drawing | 3.75 / 0.17 / 0.15 / 0.42 | 0.26 / 0.04 / 0.03 / 0.09 |

A virtual shadow map draws its pages once and keeps them: on the RTX 5060 its frame costs a third of four cascades' while its texels
near the camera are finer (the level read matches each pixel's footprint). On the Intel GPU the marking pass dominates (every pixel finds
its level and flags the pages under its filter's corners with atomics) and the shading's 16 comparisons a pixel are expensive (15.7 ms
through cascades, 21.5 ms through the page table); contact shadows (16 depth reads a pixel) add 17 ms. Left to R14: marking per tile of
pixels with subgroup ballots, one page-table read when a pixel's taps share a page, fewer taps or half-resolution contact shadows on
small GPUs. Details: [render-design.md](render-design.md) §E R7.

```powershell
$env:GFX_TEST_VALIDATION = "0"; build\release\tests\renderer\gfx_renderer_gpu_tests.exe --gtest_filter=*ShadowPassesAreMeasured*
```

## 16. Rasterizing virtualized geometry (R8, 2026-12-26)

`Gpu/MeasuredRasterizationTest.TheRasterizationPassesAreMeasured` (Release, validation off, mesh shaders and 64-bit atomics enabled
where offered): a field of 400 toruses of 15 360 triangles from 4 m to 80 m at 1920 × 1080, one pixel of error — 6 386 clusters and
337 152 triangles drawn, 384 clusters 32 pixels across or less. GPU time per frame (two runs alike):

| Path | Intel UHD (RaptorLake): visibility + software | RTX 5060: visibility + software |
|---|---|---|
| vertex pulling | 1.93–1.95 + 0 ms | 0.149–0.151 + 0 ms |
| + software rasterizer (two 32-bit passes) | 1.71–1.72 + 0.185 ms | 0.149–0.151 + 0.061 ms |
| + software rasterizer (one 64-bit pass) | — (no 64-bit atomics) | 0.147–0.149 + 0.032–0.039 ms |
| mesh shading | — (no mesh shaders) | 0.113–0.114 + 0 ms |
| mesh shading + software (64-bit) | — | 0.114–0.117 + 0.031–0.037 ms |

Cluster culling 0.33–0.34 ms on the Intel GPU, 0.047–0.051 ms on the RTX. Findings: mesh shading draws the same pixels in three
quarters of the time on the RTX; the software rasterizer breaks even on the Intel GPU in this field (1.90 against 1.94 ms) and costs
0.03 ms more on the RTX, whose rasterizer handles these triangles well — only 6 % of the clusters are small enough here. Its first
version cleared and merged the whole screen each frame: 1.29 + 0.49 ms on the Intel GPU (0.024 + 0.019 ms on the RTX) whatever it
drew; the kept raster buffer with merged tiles only removed that (render-design.md §E "R8c as built"). Left to R14: the threshold and
the default per device (denser fields of finer clusters favor the software path), and the software clusters in the depth pyramid.
