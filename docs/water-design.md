# gfx physics: shallow water on the GPU, coupled to GPU XPBD — architecture, decisions and plan

Status: **built: W1 to W8, 2026-12-19 and 20** (a library of its own since 2026-12-27: §F; the bodies of any physics world float in it: §G), then a third-person playground and a stress test (§E, "Follow-up after W8"; how to use it: the [README](../README.md#water-on-the-gpu), how it is
made: [architecture.md §8.7](architecture.md#87-water), what it costs: [PERFORMANCE.md §13](PERFORMANCE.md#13-water-on-the-gpu-2026-12-20)).
Accepted 2026-12-19: every answer of §D as recommended. The user, the same day: "Always accept everything as
recommended. After each step, commit the changes and proceed. Do not wait for user input. Register every important decision
and diagram if necessary." So the phases W1–W8 run through one after another, each committed when built and tested; the
decisions taken without the user and the deviations from this document are recorded in each phase's "as built" section
(§E).

The request (2026-12-17): a real-time **shallow-water simulator** for rivers and lakes, entirely in compute passes of the
GPU XPBD backend: depth-averaged finite volumes on a **block quadtree** whose resolution follows potential colliders (not the
camera); static geometry that borders or pierces the surface (baked bathymetry, rasterized obstacles, sub-grid porosity and
form drag, flood-aware tile lifetime); river flow maps, lakes, inflow/outflow, weirs; **two-way coupling** with XPBD rigid
bodies (buoyancy, drag, added mass, displacement and wakes); render data; **debug views** behind independent toggles that
never change the simulation; a test scene; GPU timings within 2 ms for about 50 finest tiles and 50 bodies.

This document follows the shape of [gpu-xpbd-design.md](gpu-xpbd-design.md): §0 where the request meets the code, §A the
architecture and decisions, §B the plan, §C the API as proposed, §D questions.

---

## 0. Where the request meets the existing project

| # | Request | Situation in the code | Recommendation |
|---|---|---|---|
| 1 | "Extend the GPU XPBD engine", "a subsystem of the physics engine" | The physics interface (`gfx.physics.interface`) is backend-agnostic: every backend implements it or throws. GPU-only features of GPU XPBD are reached through **`gpu_world_services(world)`** (`GpuWorldServices`: query batches, body feed), never through `PhysicsWorld` | **A water object made by the GPU world's services** (`GpuWorldServices::create_water()`), in the `gfx.physics.gpu_xpbd` module (exported partition `:water`). Box3D and the reference backend have no GPU: `create_water()` does not exist for them, and `gpu_xpbd::create_water(PhysicsWorld&, …)` throws `BackendCapabilityError` naming the world's backend. The physics interface is unchanged except one `StepPhase` (row 26). |
| 2 | "Reuse the body representation: positions, orientations, velocities, inverse mass, shape parameters" | GPU XPBD keeps bodies by slot as arrays (center of mass with the inverse mass in w, orientation, velocities with damping in w, inertias, flags); **shapes are not on bodies**: a body owns colliders (`GpuCollider`, 80 bytes: pose about the center of mass, shape index, flags, filter, material), shapes sit in the narrow phase's shape table | **The water works per collider** (shape, pose, filter) and sums per body. A body of several colliders (a compound of colliders, a ragdoll part) gets each collider's buoyancy and drag. |
| 3 | "A force/torque accumulator buffer written by the water and consumed by the XPBD solve" | `body_forces`/`body_torques` are **cleared when a step starts**, filled by the CPU's edits (patches) and the body feed, and added by **every substep's** `xpbd_integrate` | **Two arrays of the water's own** (`water_forces`, `water_torques`), rewritten by the water's coupling pass **each substep** and added by `xpbd_integrate` (one more read there). The step's forces stay the application's. Positions are never touched by the water. |
| 4 | "A static collider buffer, same layout, tagged `STATIC`, with `[y_min, y_max]`" | The world already holds **static and kinematic colliders** (moving and static lists, a static tree rebuilt only when it changes, a box per collider instance each step) | **No second buffer**: the water reads the world's colliders, filtered by a layer mask (`WaterDescription::obstacle_layers`). Static colliders are rasterized when they or the surface classification change; **kinematic colliders are the request's "moving static colliders"**, rasterized every step. Vertical extents come from each shape's column intervals (§A6), finer than a box. |
| 5 | "Fixed-timestep scheduler" | The world's step (`step()`, `begin_step()`/`wait_step()` asynchronous), substeps from `SolverDescription::sub_steps` (default 4 at 60 Hz: 4.17 ms) | The water advances **inside the world's substeps** (k ≥ 1 water updates per XPBD substep, §A4), so coupling forces change every substep. |
| 6 | "No CPU readbacks per frame" | GPU XPBD **reads back once per step by design** (G0 §0 row 7: the interface's getters, events and contacts need it) | **No readback of the water's own**: its per-tile summaries (a few words per tile), statistics and query answers ride the step's existing copy. Nothing waits that did not already. |
| 7 | 2D `R32F`/`RG32F` textures (or texture-backed buffers) | The GPU backend uses bindless **storage buffers** only (G0: nothing in a step is image-shaped); its arrays grow through `GpuArray` | **Storage buffers in a tile pool** (structure of arrays: one array per field, tiles at fixed slots, halos included, §A2) — the "texture-backed buffers" the request allows. A height texture for the renderer is the renderer's choice (§A9). |
| 8 | `modeMask` (R8) per tile: LAKE / RIVER / DRY / BOUNDARY | Regions in a real scene do not follow tile edges | **A region index per cell** (8 bits, packed with the cell's flags) into a table of regions (mode, flow, friction, relaxation time, wind); boundaries are segments with their own records; DRY and INACTIVE are **tile states** the LOD manager owns, not authored modes. |
| 9 | Momentum equation `∇·(φ h u⊗u + ½ g h² I)` and "face flux × min(φ_L, φ_R)" | With φ on the convective flux only, or on the whole flux, a lake at rest over varying φ is **not** at rest (the pressure fluxes of a cell's faces no longer cancel) | **Porosity as partial walls** (§A3): a face's open share min(φ_L, φ_R) carries the Riemann flux, its blocked share acts as a wall on each side (pressure ½ g h*² of that side, no mass). Conservative, well-balanced at any φ, and the conveyance drops by exactly the open share. φ is a conveyance porosity (the water's storage is not reduced: posts and fences hold no volume worth tracking). |
| 10 | "No-slip wall condition on the wet faces" | A depth-averaged inviscid model has no boundary layer; a finite-volume wall is reflective (no normal flux), i.e. free-slip | **Walls are reflective**, and "no-slip" becomes a **sidewall friction** source on wet cells beside solid faces (Manning on the wetted wall height), so flow slows along banks and rock faces. |
| 11 | "Boundary cells sample the coarser neighbor by averaging the two adjacent coarse cells; the coarse side applies a flux correction" | That describes the coarse–fine interface backwards: a fine ghost cell lies inside **one** coarse cell; a coarse ghost cell covers **four** fine cells | **Fine ghosts from the coarse cell with a limited slope of η** (lake at rest kept), **coarse ghosts as the average of four fine cells**, and **refluxing**: the coarse face's flux is replaced by the sum of the two fine fluxes, so mass is conserved to rounding (Berger–Colella). 2:1 balance as requested; the "wall that opens" shortcut is not needed. |
| 12 | Substep count from a global CFL pass on the GPU | The command buffer is recorded on the CPU before the GPU knows the step's wave speeds | **One time step for every level** (no per-level subcycling), **k water updates per XPBD substep**: k planned from the last step's CFL with margin; the GPU checks the hard limit and a step that breaks it is **replayed** with more (the solver's overflow replay, G5). At the defaults k = 1 almost always (§A4). |
| 13 | Quadtree "GPU-side tile selection, CPU-side pool management only for allocation" | GPU XPBD keeps an **exact CPU mirror** of every body, read back each step, and knows every collider on the CPU | **LOD decisions on the CPU** from the mirror (positions and velocities: predicted influence), the colliders, the regions and **per-tile summaries** the GPU writes (wet, shoreline, piercing obstacle, η range) that ride the step's readback; **the GPU does the data work** (activation, refinement, coarsening, ghosts). Deterministic slot assignment, no GPU allocator, a fast body entering an inactive tile activates it at the next step. |
| 14 | Body → water: "a volume source/sink pushing water out of the volume the body occupies (conserving mass)" | A mass source/sink needs a matching sink elsewhere to conserve mass, and moves the surface the buoyancy then reads | **The body as a moving bed raise of its submerged thickness d** (§A8): the pressure term sees the surface e + h + d, mass (h) is never added or removed, water flows out from under the body and back as it moves — waves and wakes for free. Buoyancy reads the total surface e + h + d (the undisturbed level near a body), so Archimedes holds. |
| 15 | "Momentum source imparting the body's velocity to the displaced water" | — | **The reaction of the drag** the body received: −F_drag/ρ spread over the body's footprint cells. Body and water exchange momentum exactly (Newton's third law), and the request's "do not double-count the current" holds. |
| 16 | "Added mass: scale the body's inverse mass by the submerged fraction" | Contacts, joints and the CPU mirror use each body's inverse mass; changing it on the GPU would make contacts see a heavier body and the mirror disagree with the GPU | **Added mass through the water force**: the force written makes the body accelerate under gravity plus water forces as a body of mass m + m_added would (F' = m (F + m g)/(m + m_a) − m g; the same for torques), while contacts see its true mass. |
| 17 | Submerged volume "analytically from the shape and local water level" | The local surface under a large body is not a plane | **Exact clip against the local plane** (fitted to the surface at the collider's footprint) for colliders up to two cells across; **column quadrature** (each cell's water column against the shape's vertical interval) for larger ones, whose error shrinks with their size (§A8). |
| 18 | Shapes: sphere, capsule, box, convex | GPU XPBD shapes: sphere, capsule, cylinder, cone, box (+ radius), hull (+ radius), triangle mesh, height field, compound | **Every convex kind** (rounded boxes and hulls by their margin) and **compounds through their children**; triangle meshes and height fields on moving bodies get no buoyancy (listed in the statistics). |
| 19 | Atomics for body splatting ("atomic adds or a per-tile reduction") | GPU XPBD guarantees **bit-identical** results for identical inputs (no floating-point atomics anywhere) | **Gathers, never scatters**: per-tile lists of overlapping colliders (count, scan, write, sorted by slot), each cell sums its colliders in that order; each collider sums its cells in order. Bit-identical, as the rest of the backend. |
| 20 | `dt_sub ≤ CFL · min(cs / (|u| + √(g h)))` with the world's gravity | The world's gravity is a vector (default (0, −9.81, 0)); y is up | **g = −gravity.y**; the water is horizontal in x and z. A gravity with horizontal components moves bodies as before; the water ignores those components (documented). |
| 21 | Workgroup = T×T (1024) | GPU XPBD requires 16 KiB of shared memory and 64-invocation workgroups for its own passes | **Tiles of 32 × 32 cells, 2-cell halos, workgroups of 256** (each invocation 2 × 2 cells); the update keeps h, hu, hv of a tile and its halo in shared memory (36 × 36 × 3 × 4 B = 15.2 KiB, within the 16 KiB the backend already requires). |
| 22 | "Minimal renderer hooks", "the renderer consumes h and u" | gfx has **no renderer library**: renderers are the examples' modules (`SceneRenderer`, `MeshRenderer`, `ClusterRenderer`, `LineRenderer`) | **The water writes render data** (per active tile: surface heights, normals, flow, foam inputs; a draw list; waterfall curtains) into buffers the application reads by bindless index, with a GLSL include describing them; **the test scene's renderer draws them** (§A9). |
| 23 | Debug toggles "UI flags, console variables or an ImGui-style panel — match the engine" | The open world's convention: a panel section "Debug views" in gfx.ui + `--views <names>`; enumerations have `to_string`/`from_string` | **`WaterDebugView` (a 64-bit bitmask enumeration)**, `Water::set_debug_view(view, on)`; names through `from_string` (console-style toggling by name); the test scene's panel and `--views` (§A10). |
| 24 | `setDebugToggle(name, bool)` and independent toggles, "all off → no dispatch" | — | As requested; **heatmaps are shown one at a time** (the first enabled one in the enumeration's order, the panel a radio group); lines, arrows, markers and readouts combine freely. Passes of a heatmap not shown are not dispatched. |
| 25 | `queryHeight(x, z)`, `queryVelocity(x, z)` asynchronous or GPU-side | The AG3 **query batch** (requests written by GPU passes or the CPU, answered at the step's end, no CPU work) | **A water query batch** in the same form (`WaterQueryBatchDescription`), plus **`Water::request_samples(points)`** for CPU code: answered with the next step's readback (a ticket, `samples(ticket)`). |
| 26 | Water timings in the engine's profiling | Step statistics have one time per `StepPhase` (EDITS … EVENTS); the backend times phases (`PhaseTimer`) and passes (`PassTimer`) on a `GpuTimer`; `gpu_xpbd::stage_coverage()` lists every pass | **`StepPhase::WATER`** (other backends report 0), passes under "GPU XPBD: water …", stage coverage extended. |
| 27 | The equations, names `setBathymetry`, `setMaterialParams(cd, n, wind, C_form)`, `C_form`, `n`, `modeMask` | Project rules: full words, `snake_case` functions, `SCREAMING_SNAKE_CASE` enumerators and constants **in `source/physics/enums.cppm` only**, no names that are platform macros | `set_bathymetry`, `add_region`/`update_region` with `manning_coefficient`, `form_drag_coefficient`, `wind`; body drag and added-mass coefficients per collider (`set_collider_water_parameters`). New enumerations and constants in `source/physics/enums.cppm` (§C1). |
| 28 | Conservation "within 0.1 % per step" at seams | — | **To rounding**: every face flux is added to one side and subtracted from the other with the same bits, refluxing makes coarse–fine faces match. Tested: drift ≤ 1e-6 of the total per 1000 steps in float32 (§B). |
| 29 | Layered SWE, overhangs, caves, pressurized flow | — | **Not built** (as the request says). Obstacles touching the surface without reaching the bed are approximated (§A6: they narrow the conveyance, they do not pressurize the flow below). |
| 30 | "Code for everything", a test scene, deliverables | Project rules: step by step; compiled and tested on both GPUs (RTX 5060 Laptop, Intel UHD) in Debug and Release before each report; Doxygen on public interfaces | **Phases W1–W8** (§B). The test scene is a new example program `gfx_water_example` beside the physics sandbox (§B W7). |

---

## A. Architecture and design decisions

### A1. Where it lives and what it reads

The water is a component of the GPU XPBD backend, like its soft bodies: it owns its GPU arrays, records its passes into
the world's step, reads the world's bodies and colliders, and writes the forces the world's integration adds. It lives in
the `gfx.physics.gpu_xpbd` module (internal partitions; the public API in the exported partition `:water`), so the GLSL
records it shares with the backend (`Collider`, shape table, step parameters) stay private, as they are today.

```mermaid
flowchart LR
    subgraph application [Application]
        code[game code]
        renderer[renderer]
    end
    subgraph water [Water object]
        edits[edits queue]
        lod[LOD manager on the CPU]
        passes[water passes]
    end
    subgraph world [GPU XPBD world]
        step[record_step]
        mirror[CPU mirror of bodies]
        colliders[colliders and shapes]
        readback[step readback]
    end
    code -->|bathymetry, regions, boundaries, debug views| edits
    edits --> lod
    mirror --> lod
    colliders --> lod
    readback -->|tile summaries, statistics, samples| lod
    lod -->|tile commands| passes
    step -->|step start, each substep| passes
    passes -->|water forces and torques| step
    passes -->|render data, debug lines| renderer
```

- **Creation**: `GpuWorldServices::create_water(WaterDescription)` → `std::unique_ptr<Water>` (RAII; destroying it detaches
  it from the world at the next step and frees its arrays then). Several water objects per world are allowed (separate
  domains: a lake far from a river); each is simulated and coupled on its own.
- **Edits** (bathymetry, regions, boundaries, fills, parameters, debug views) can be called **any time** and take effect at
  the next step's start, as the physics interface's edits do (a mutex-protected queue; `Water` is thread-safe for edits and
  reads of the last step's results).
- **Hooks into the step** (gpu_xpbd_world.cpp `record_step()`): at the step's start (after the patches and the body feed):
  the water's uploads, tile commands, obstacle rasterization, body–tile lists, CFL check; in each substep **before
  `xpbd_integrate`**: the water's k updates and the coupling; after the substeps: render data, debug data, summaries and
  statistics into the readback. A replayed step (solver overflow) restores the water's state from its step-start copy.
- **Decoupling** unchanged: graphics enters only through this backend's target, as today.

### A2. Domain, tiles and storage

- **Domain**: a rectangle in x and z (`WaterDescription::domain`), the **finest cell size** `cs0` (default 0.25 m), the
  **coarsest level** `L_max` (default 4: 4 m cells). A tile at level L covers 32 × 32 cells of `cs0 · 2^L`; the domain is a
  grid of coarsest tiles (the quadtree's roots), each subdivided by the LOD manager down to level 0.
- **Pool**: `maximum_tiles` slots (default 1024), allocated at creation, never per frame. Per slot, one array per field,
  each tile 36 × 36 values (32 + 2 × 2 halo):
  - state: `h`, `hu`, `hv` (float), and their **step-start copies** (replays, refinement sources);
  - bed: `b` (the bathymetry averaged to the tile's level), `e` (the effective bed: b raised by bed-reaching obstacles,
    §A6), `d` (bodies' displacement, §A8), `φ` (porosity), a packed word (region index 8 bits, cell flags 8 bits: solid,
    porous, suspended obstacle, sponge, inflow, outflow, weir faces);
  - per tile: a 64-byte header (origin, level, state, neighbor slots per side — up to two finer ones —, the tile's region
    span) and a 64-byte **summary** written each step (wet cells, shoreline, piercing obstacle, η minimum and maximum, the
    largest speed and wave speed, mass, wet cells on each border).
  - flux registers for coarse–fine faces (per side, 32 fine faces × 3 values).
  About 50 KiB per slot: 1024 tiles ≈ 52 MiB. Debug and render buffers are separate and exist only while used.
- **Bathymetry source**: the application's height map (`set_bathymetry`: a grid of heights at any spacing, any part of
  the domain), kept on the CPU and averaged into a tile's `b` when the tile is activated or refined, and into active tiles
  when it changes. A helper **`bake_bathymetry(world, area, spacing, layers)`** samples the world's own static terrain
  (height fields, meshes) with downward rays, so the water's bed and the colliders agree (§D10).

### A3. The numerical scheme

Depth-averaged shallow-water equations, conservative form, porosity as partial walls (§0 row 9):

```
∂h/∂t     + ∇·(h u)                    = 0                       (mass: never a source)
∂(h u)/∂t + ∇·(h u ⊗ u + ½ g h² I)     = − g h ∇(e + d) + S_relax + S_friction + S_form + S_wall + S_wind + S_bodies
```

Discretized per tile with finite volumes, one fused kernel per tile per water update:

1. **Reconstruction** (MUSCL, minmod, on η = e + d + h, u, v; first order next to dry cells and at coarse–fine faces when
   the limiter asks): left/right states at each face.
2. **Hydrostatic reconstruction** (Audusse et al. 2004) with the bed e + d: face depths h* = max(0, η − max(z_L, z_R)),
   which keeps a lake at rest **exactly** at rest over any bed (the request's 10 000-step test) and keeps depths
   non-negative.
3. **Riemann flux**: **HLL** (wave speeds from Einfeldt's estimates); Rusanov kept as a debug option. A face's flux is
   φ_face · F_HLL + (1 − φ_face) · F_wall(side), φ_face = min(φ_L, φ_R), F_wall = (0, ½ g h*² n) on each side.
4. **Update**: h, hu, hv from the faces' fluxes and the bed term's hydrostatic correction; then the **sources** in the same
   kernel: river relaxation (h/τ)(u_target − u), wind stress, form drag, sidewall friction, the bodies' drag reaction; then
   **Manning friction semi-implicit** (u ← u / (1 + Δt g n² |u| / h^{4/3}): no stiffness at small depths).
5. **Wetting and drying**: h < h_dry (default 1 mm) is dry (velocity 0, momentum renormalized from the clamped depth);
   velocities desingularized (Kurganov–Petrova: u = 2h(hu)/(h² + max(h², ε²))). Positivity holds at CFL ≤ ½ with the
   hydrostatic reconstruction; the planned CFL is 0.45 (§A4).
6. **Boundaries**: walls (domain edges, solid cells) reflective; inflow segments (discharge Q or level + velocity), outflow
   segments (level, or free); a **sponge** band at open boundaries relaxes h and hu toward the prescribed state over its
   width (no reflections from a hard cut).

A tile's boundary faces are computed by both tiles from identical halo values — same bits on both sides — so the flux each
tile applies matches its neighbor's.

### A4. Time stepping and the CFL condition

- **One time step for all levels**: coarse tiles take the fine tiles' Δt (no subcycling): conservation across levels is then
  a matter of matching fluxes, not of time interpolation, and coarse tiles are few.
- **k water updates per XPBD substep** (h = Δt_step / S). Δt_water = h / k. The CFL number of the step is
  max(|u| + √(g h)) · Δt_water / cs over every active cell (a reduction into the summaries).
- **Planning on the CPU**: k = the smallest count keeping the **last** step's CFL ≤ 0.45 with 25 % growth margin; the GPU
  computes this step's value; above the **hard limit 0.9** the step is **replayed** with a larger k (as the solver's overflow
  replay, G5; the water's state and the bodies are restored). Wave speeds change smoothly, so a replay is rare.
- **Defaults**: at 60 Hz with 4 substeps (h = 4.17 ms) and 0.25 m cells, CFL 0.45 allows |u| + √(g h) ≤ 27 m/s — 70 m of
  depth at rest, or a 15 m/s waterfall lip over 2 m: **k = 1 in practice**.

### A5. The adaptive quadtree

- **Levels and balance**: tiles from level 0 (cs0) to L_max; neighbors differ by one level at most (2:1), enforced on the
  CPU after every change.
- **Refinement triggers** (each tile's need = the finest level any trigger asks for):
  1. a dynamic body's box, grown by its speed × the look-ahead (`lod_look_ahead`, 0.5 s) and `influence_cells` (k = 8 cells
     of level 0), from the CPU mirror;
  2. a kinematic obstacle's box, grown the same way;
  3. the **shoreline band and piercing obstacles** (§2.3 of the request): tiles whose summary reports wet/dry transitions or
     an obstacle crossing the surface are **forced to `shoreline_level`** (default 0, as the request asks) and never
     coarsened below it;
  4. regions flagged high detail (channels, weirs, waterfall bases, inlets and outlets): `WaterRegionDescription::level`.
- **Coarsening** after `coarsen_delay` (1 s) without any trigger (hysteresis); the LOD update runs every `lod_interval`
  steps (8), **body triggers every step** (a fast body refines ahead of itself in time).
- **Operators** (GPU, from the step-start copies):
  - **refine** (one tile → four): η reconstructed with a limited slope, h_child = max(η_child − e_child, 0), then scaled so the
    children hold the parent's volume exactly; velocity from the parent (momentum scaled the same way);
  - **coarsen** (four → one): h and hu averaged (exact), b averaged;
  - since shorelines and piercing obstacles stay at `shoreline_level`, a coarse tile is wholly wet or wholly dry, where
    both operators keep a lake at rest.
- **Ghost cells** (each update, before the fused kernel): same level copied; coarse → fine by the limited slope of η
  (h = max(η − e, 0), velocity from the coarse cell); fine → coarse by averaging four fine cells.
- **Refluxing** after the update: each coarse cell beside finer tiles is corrected by the difference between its own face
  flux and the sum of the two fine fluxes (written by the fine tiles into the flux registers).
- **Activation and tile lifetime** (§2.5 of the request): a tile is **INACTIVE** only when it is dry, no collider within the
  water's layers intersects the **flood envelope** over it, and no finer tile's influence reaches it. The flood envelope is
  max(current η, the authored maximum stage: `set_flood_stage` per region or as a height map). An inactive tile **beside a
  tile whose border cells are wet**, with a bed below their surface, is activated at the next step (a flood front moves
  0.7 m in an 8-step LOD period at 5 m/s, against a 8 m tile at level 0). A tile dry because a rock stands above the water
  keeps its obstacle in the envelope and stays active.

### A6. Static geometry and obstacles

**Column intervals.** For a collider and a vertical line (a cell's center or sub-sample), the shape gives the interval
[y_bottom, y_top] where the line is inside it — analytic for every convex kind (sphere, capsule, cylinder, cone, box, hull
by its face planes, rounded kinds by their margin), compounds by their children. This one routine serves the obstacles,
the bodies' displacement and the large bodies' buoyancy.

**Classification** of a collider at a column with bed b and surface η (re-evaluated at every LOD update and whenever a
static collider changes; kinematic ones every step):

```mermaid
flowchart TB
    start[collider's interval at a column] --> reach{bottom within clearance of the bed?}
    reach -->|yes| wide{covers the cell's center?}
    wide -->|yes| raise[effective bed raised to its top]
    wide -->|no: narrower than a cell| porous[porosity and form drag]
    reach -->|no| above{bottom above the surface?}
    above -->|yes| ignore[ignored: a bridge deck]
    above -->|no| suspended[conveyance narrowed by the share of the column it blocks, form drag]
```

- **Bed raise** (piers, rocks, walls): e = max(b, top). A rock above the surface makes its cells dry and solid (the
  hydrostatic reconstruction blocks the faces); a submerged rock makes the water shallower, flow passes over it. The **same
  rule** splits a channel around a rock, keeps a pier in the flow, and lets a flood overtop the rock without any
  reclassification. h is never changed by a raise: a rock appearing in water lifts the water above it, which then drains
  (mass conserved).
- **Porosity** (posts, thin blades, fences): φ = 1 − the blocked share of the cell's width, from the collider's horizontal
  extent at the column's mid-depth (its support in ±x and ±z, clipped to the cell; the larger of the two shares), summed
  over colliders, clamped to [φ_minimum = 0.05, 1]; plus the request's form drag
  S_form = −½ C_form φ (1 − φ) |u| u / cs. Cleared to 1 before each rasterization.
- **Suspended obstacles** (a deck dipping into a flood, a log fixed above the bed): the column's open share
  1 − (min(top, η) − bottom)/h multiplies φ, plus form drag. The flow below is not pressurized (out of scope, §0 row 29).
- **Above the surface**: ignored. A deck that floods starts narrowing the flow at the next classification.
- **Forced refinement**: a tile where an obstacle crosses the surface is a shoreline tile (§A5 trigger 3): a rock piercing
  the surface in a coarse tile refines it.
- **What is baked and what is rasterized**: terrain and permanent beds are bathymetry (the application's height map or
  `bake_bathymetry`); obstacles are the world's static and kinematic colliders in `obstacle_layers` (rocks that may break,
  props moved in an editor). A collider removed from the world disappears from the next rasterization.

### A7. Rivers, lakes, boundaries and weirs

- **Regions** (`add_region`): an area (a polygon in x, z), a mode, and parameters: Manning coefficient, wind stress, form
  drag coefficient, relaxation time τ, the finest level wanted. Cells take the last region containing their center; the
  default region is a lake with the description's parameters.
- **LAKE**: gravity, bathymetry, friction, optional wind stress (small, for ripples).
- **RIVER**: the target velocity from a **flow map** (a grid of 2D vectors over the region, sampled bilinearly) applied as
  the relaxation (h/τ)(u_target − u); **without a flow map**, the target is seeded along the downhill direction of the
  smoothed surface, scaled to the speed a Manning-uniform flow would have there (gravity-driven rivers).
- **Inflow and outflow** (`add_boundary`): a segment on a domain edge or inside it (a spring, a drain), with a discharge or a
  level (and velocity), and a sponge width.
- **Weirs**: SWE with hydrostatic reconstruction already resolve transcritical flow over a step; faces marked **WEIR** (by a
  boundary record along the crest) use the critical-flow discharge q = C_weir · √g · H^{3/2} (H the head above the crest)
  where the drop is steeper than the grid resolves. The falling sheet is visual only (§A9).

### A8. Coupling with XPBD bodies

Per XPBD substep, before `xpbd_integrate`, from the bodies' poses at the substep's start:

1. **Body–tile lists** (once per step, from boxes grown by the step's motion): for each tile, the colliders over it
   (count, scan, write; sorted by slot). Colliders over inactive tiles have activated them already (§A5).
2. **Displacement** (`water_bodies`, per tile): each cell's d = the colliders' submerged thickness there, summed in slot
   order: large colliders by their column interval at the cell's center clipped to the surface; small ones (≤ 2 cells
   across) by their analytic submerged volume spread over the four nearest cells with bilinear weights (Σ d · A = V_sub).
3. **Water updates** (k times): the bed term sees e + d, so water leaves the space a body enters and returns behind it.
4. **Coupling** (`water_couple`, per collider): the surface S = e + h + d around it (the undisturbed level next to a body),
   then:
   - **submerged volume and centroid**: small colliders exactly, clipped by the plane fitted to S at their footprint
     (spherical caps; capsules as a cylinder and two caps; boxes and hulls clipped polyhedra; cylinders and cones by their
     analytic segments); large colliders by column quadrature over the cells they cover (volume, centroid);
   - **buoyancy** ρ g V_sub, up, at the centroid (the righting torque);
   - **drag** −½ ρ C_d A_proj |u_rel| u_rel with u_rel = v_body(centroid) − u_water (the cells' velocity under the
     submerged part, area-weighted), A_proj = the shape's projected area along u_rel × the submerged fraction; **integrated
     over the substep** for its linearized coefficient (the relative velocity decays, never reverses: light bodies in fast
     water stay stable); angular drag from the columns' relative velocities (large colliders) or a rotational coefficient
     (small);
   - **added mass** m_a = C_a ρ V_sub (C_a per shape kind: sphere 0.5, others 0.5–1, overridable) through the force (§0 row
     16);
   - writes the body's `water_forces`/`water_torques` (summed over its colliders in slot order) and the **drag reaction**
     per footprint cell for the next substep's update (§0 row 15).
5. **Sleep**: a sleeping body whose water force changes by more than the world's sleep thresholds would allow is woken (the
   coupling pass sets the wake flag); a body resting afloat in still water may sleep.
6. **Current carry**: nothing but the drag against u_water — a body in a river drifts at the speed drag and its inertia
   give it (the request's test 3).

Particles (cloth, soft bodies) are not coupled in this plan (a follow-up: their spheres are colliders already).

### A9. Render data

Written at the step's end into **two alternating copies** (the renderer reads the last complete one while the next step
writes the other; its index and the step's timeline value come with the step's signal):

- per active tile: 33 × 33 vertices: the surface height (average of the wet cells around the vertex; under the bed where
  dry), the normal (from η's differences, octahedral), the velocity (half floats), depth, Froude number, a shoreline value
  (distance to the nearest dry cell or piercing obstacle, in cells, capped);
- a draw list (instances = tiles with origin, level, slot) and its count for an indirect draw of a shared 32 × 32 grid mesh;
  vertices of a fine tile's edge beside a coarser tile are snapped onto the coarse edge (no cracks);
- **waterfall curtains**: one instance per weir face or bed drop with flow over it (position, width, height, flow speed) for
  a visual sheet that never feeds back;
- a GLSL include `gfx/physics/water.glsl` describing the layouts (as `gfx/assets/geometry.glsl` does for virtual geometry).

The test scene draws the surface (finest available level, normals from the simulation — ripples are the simulation's — a
flow-map texture scrolled by u in two phases, foam where Fr is high or the water is shallow near shore, the contact band at
piercing obstacles), the curtains, and the debug overlays. Reflections and refraction: a flat color with a Fresnel term.

### A10. Debug views

- **`WaterDebugView`** (64-bit bitmask; the request's 26 toggles, §C1) and a **master switch** (`set_debug_enabled`): off →
  no debug pass is recorded, no debug buffer exists. Names through `from_string` ("QUADTREE", "VELOCITY", …).
- **CPU layers** (from the LOD manager, no GPU work): quadtree, LOD levels (tile fills), seams, refinement triggers, tile
  activity, flood envelope — `gfx::physics::DebugLines` and tile quads the renderer draws.
- **GPU layers**: per-cell scalars written by one pass into a heatmap buffer (h, η, Froude, wet/dry, CFL, porosity, form
  drag, obstacle classes, body sources, well-balanced residual, non-finite cells), drawn on the surface with a palette;
  **one heatmap at a time** (§0 row 24); line layers (velocity arrows, boundary markers, forces on bodies, submerged volumes,
  vertical-overlap markers, seam flux imbalance) written into a GPU line buffer with an indirect count.
- **Readouts** (CFL, Δt_water, k, mass and its change, seam imbalance, well-balanced residual, per-body submerged fraction
  and added mass): reductions into a statistics block **copied with the step's readback** — `Water::statistics()` and
  `Water::body_statistics()` show the last step, no extra wait.
- **Never changes the simulation**: debug passes read the state and write only debug buffers; a test runs the acceptance
  scenes with every view on and off and compares the state's bytes (request §9.12).

### A11. Queries

- **`WaterQueryBatchDescription`** (as `GpuQueryBatchDescription`): requests (x, z) in a buffer the application's passes
  or CPU write, answered at the step's end into a result buffer (η, h, u, v, region, flags), no CPU work.
- **`Water::request_samples(points) → ticket`**, answered with the next step's readback (`samples(ticket)`), for gameplay
  code on the CPU (a fishing float, a footstep splash).

### A12. One step, its passes

```mermaid
flowchart LR
    subgraph start [Step start]
        direction TB
        cpu[CPU: edits, LOD update, k planned]
        up[uploads: bathymetry, regions, tile commands]
        tiles[water_tiles: activate, refine, coarsen]
        raster[water_obstacles: effective bed, porosity]
        lists[water_lists: colliders over tiles]
        cpu --> up --> tiles --> raster --> lists
    end
    subgraph sub [Each XPBD substep]
        direction TB
        disp[water_bodies: displacement]
        subgraph upd [k times]
            direction TB
            ghosts[water_ghosts]
            update[water_update: fluxes, sources, friction]
            reflux[water_reflux]
            ghosts --> update --> reflux
        end
        couple[water_couple: forces, torques, reactions]
        integrate[xpbd_integrate and the solver]
        disp --> upd --> couple --> integrate
    end
    subgraph finish [Step end]
        direction TB
        summary[water_summaries, statistics, CFL check]
        render[water_render]
        debug[water_debug when enabled]
        copy[readback copy]
        summary --> render --> debug --> copy
    end
    start --> sub --> finish
```

About 6 dispatches at the step's start (rasterization only when it is due), 5 + 3k per substep, 3–4 at the end: about 40
dispatches a step with 4 substeps and k = 1, each over the active tiles only.

### A13. Determinism

The backend's guarantee extends to the water: identical inputs give **bit-identical** water states, forces and statistics on
the same device, driver and variant set. No floating-point atomics; gathers in slot order; reductions as fixed trees; tile
slots assigned by the CPU in a deterministic order; debug views write only their own buffers. Tested: every scene twice,
byte for byte, and with debug views on and off.

### A14. Threading, edits, errors, RAII

- Edits and queries from any thread; edits applied at the next step's start; results of the last step after `wait_step()`
  (or the world's handshake), as the physics interface does.
- Errors: descriptions checked at the call (`PhysicsError` naming every problem); a capacity exceeded at run time (tiles,
  lists) is reported in the statistics and the LOD manager **coarsens the farthest triggers first** rather than failing;
  creating water on a non-GPU world → `BackendCapabilityError` naming the backend; device limits (shared memory, storage
  buffers: the water needs about 30 more bindless storage buffers, `GPU_XPBD_STORAGE_BUFFERS` 192 → 224) checked at creation.
- RAII: `Water` owns its arrays (deferred destruction through the device deleter); destroying the world first leaves the
  `Water` inert (its calls throw, as other objects of a destroyed world do).

### A15. Performance budget (estimate; measured in W7: 0.47 ms on the RTX 5060, 4.3 ms on the Intel UHD, §E)

50 finest tiles = 51 200 cells, plus coarse tiles (≈ 50 more). The fused update reads 36² × 3 floats per tile and does about
300 floating-point operations per cell: ≈ 15 MFLOP and 1.5 MB per update — tens of microseconds on the RTX 5060 Laptop. The
cost is in dispatches and barriers (≈ 40 a step, 5–15 µs each on NVIDIA, 10–40 µs on Intel UHD): **0.4–0.8 ms on the RTX
5060, 1.5–3 ms on Intel UHD** estimated. The 2 ms target is held on the RTX 5060 Laptop (the "mid-range GPU"); the Intel UHD
is measured and reported (§D17). Render data and debug views are timed apart.

### A16. Modules, files, naming

> Since 2026-12-27 the water is a library of its own, `gfx::water` (source/water): §F has the new places and names; the sections
> above and below keep those it was built with.

- `source/physics/backends/gpu_xpbd/`: `gpu_water.cppm` (exported partition `:water`: `Water`, descriptions, statistics),
  `gpu_water_state.cppm` (internal: arrays, pipelines, tile pool), `gpu_water.cpp` (object, edits, step hooks),
  `gpu_water_lod.cpp` (quadtree, triggers, balance, commands), `gpu_water_obstacles.cpp`, `gpu_water_coupling.cpp`,
  `gpu_water_render.cpp`, `gpu_water_debug.cpp`; shaders `water.glsl` (layouts, reconstruction, fluxes), `water_columns.glsl`
  (column intervals, submerged volumes), `water_tiles.comp`, `water_obstacles.comp`, `water_lists.comp`, `water_bodies.comp`,
  `water_ghosts.comp`, `water_update.comp`, `water_reflux.comp`, `water_couple.comp`, `water_summaries.comp`,
  `water_render.comp`, `water_debug.comp`, `water_query.comp`; the include `shaders/include/gfx/physics/water.glsl`.
- `xpbd_integrate.comp` adds the water forces (the only change to an existing pass, a no-op without water).
- Enumerations and constants in `source/physics/enums.cppm` (§C1); `StepPhase::WATER`.

---

## B. Plan

Each phase is built, tested in Debug and Release on both GPUs (RTX 5060 Laptop, Intel UHD) with validation layers, reported
and validated before the next (or run through, §D18).

| Phase | Content | Checked by |
|---|---|---|
| **W1 Foundations, one level** | enumerations and constants, `:water` partition, `create_water`, tile pool, bathymetry upload, all tiles at one level over the domain, ghosts, the fused update (HLL, hydrostatic reconstruction, MUSCL, wet/dry, semi-implicit Manning), walls, CFL plan + replay, summaries and statistics through the readback, `StepPhase::WATER`, timings | **lake at rest** 10 000 steps over a bumpy bed with dry islands (η unchanged to 1e-6 m, velocities < 1e-6 m/s); **dam break** on a dry bed against Ritter's solution and on a wet bed against Stoker's (L1 depth error < 3 % at 0.25 m cells, front position within 2 cells); mass to rounding; bit-identical twice |
| **W2 Rivers, lakes, boundaries** | regions, flow maps and relaxation, gravity-seeded rivers, wind, inflow/outflow segments with sponges, weir faces | a channel with a given discharge reaches a steady state (outflow = inflow within 1 %, the outlet level held); weir discharge against the formula; a wave leaving through a sponge reflects < 5 % of its height |
| **W3 Adaptive quadtree** | LOD manager on the CPU (triggers, hysteresis, 2:1 balance, tile commands), refine/coarsen operators, ghosts across levels, refluxing, activation/deactivation, flood envelope | lake at rest across levels and while tiles refine and coarsen; seams conserve mass to rounding (request §9.5); a dam break crossing a seam against the one-level result; a moving trigger refines ahead of itself without a mass change; a flood front activates dry tiles before it reaches them (§9.10) |
| **W4 Static obstacles** | column intervals of every convex kind, obstacle rasterization (bed raise, porosity, suspended), form drag, sidewall friction, forced refinement, re-rasterization on flooding, kinematic obstacles | **rock** splitting a river: refinement, acceleration around it, a wake, no flux through it, mass conserved (§9.8); **bridge**: deck above the water changes nothing (bitwise), piers give their form drag (§9.9); **flood over a rock** (§9.10); **fence** of posts narrower than a cell: conveyance reduced by the open share within 5 %, no refinement (§9.11) |
| **W5 Coupling** | the step hooks, body–tile lists, displacement, submerged volumes (exact small, columns large), buoyancy, drag integrated over the substep, angular drag, added mass, drag reaction, wake, sleep, water forces in `xpbd_integrate` | spheres of density 0.5 float half submerged (volume within 1 %) and of 2.0 sink; a tilted box rights itself; a box in the W2 channel drifts at the speed drag and inertia predict (§9.3, §9.4); momentum exchanged body ↔ water to rounding; 60 s of bodies dropped at shorelines and in rivers without NaN or tunneling (§9.6); both solver modes |
| **W6 Render data, debug views, queries** | render data (two copies), curtains, the GLSL include; every debug view (CPU and GPU layers), master switch, readouts through the readback; the water query batch and CPU samples; profiler stage coverage | every toggle alone and all together; all off records no debug pass (command statistics); **bit-identical state with every view on and off** (§9.12); queries against the readback's cells |
| **W7 Test scene and performance** | `gfx_water_example` (beside the physics sandbox: lake, river with inlet and outlet, protruding and submerged rocks, bridge with piers, a fence of thin posts, a weir with its curtain, floating and sinking bodies, shooting and dragging bodies, the panel's every toggle, `--views`, `--script` checks, CTest on both platforms, launch configurations Debug and Release); measurements with GPU timestamps | the script's checks under CTest; the §8 budget on the RTX 5060 Laptop (≤ 2 ms: 50 finest tiles, 50 bodies, 300 static colliders), Intel UHD reported; the tuning constants of the acceptance tests documented |
| **W8 Documentation** | README section "Water on the GPU" (snippet compiled and run), architecture.md section with diagrams, PERFORMANCE.md section, this document "as built" | snippets compiled, diagrams rendered in Mermaid 10.9.1 and 11.4.1 |

The request's acceptance criteria and where each is checked: 1 lake at rest — W1 (and W3 across levels); 2 dam break — W1;
3 river and drifting box — W2, W5; 4 buoyancy — W5; 5 LOD without mass spikes — W3; 6 coupling stability — W5; 7 performance
— W7; 8 rock — W4; 9 bridge — W4; 10 flood reactivation — W3, W4; 11 porosity — W4; 12 debug toggles — W6.

---

## C. The API as proposed (for validation, not final code)

### C1. `source/physics/enums.cppm` (additions)

```cpp
enum class StepPhase : std::uint8_t { EDITS, BROAD_PHASE, NARROW_PHASE, SOLVER, SOFT_BODIES, EVENTS, WATER };

enum class WaterRegionMode : std::uint8_t { LAKE, RIVER };
enum class WaterBoundaryKind : std::uint8_t { INFLOW_DISCHARGE, INFLOW_LEVEL, OUTFLOW_LEVEL, OUTFLOW_FREE, WEIR };
enum class WaterFlux : std::uint8_t { HLL, RUSANOV };
enum class WaterTileState : std::uint8_t { INACTIVE, ACTIVE, REFINING, COARSENING };
enum class WaterObstacleClass : std::uint8_t { NONE, BED_RAISE, POROUS, SUSPENDED, ABOVE };
enum class WaterDebugView : std::uint64_t
{
    NONE = 0,
    QUADTREE = 1ULL << 0, LOD_LEVELS = 1ULL << 1, LOD_SEAMS = 1ULL << 2, LOD_REFINEMENT_TRIGGERS = 1ULL << 3,
    TILE_ACTIVITY = 1ULL << 4, OBSTACLE_FLAGS = 1ULL << 5, POROSITY = 1ULL << 6, FORM_DRAG = 1ULL << 7,
    VERTICAL_OVERLAP = 1ULL << 8, FLOOD_ENVELOPE = 1ULL << 9, HEIGHT = 1ULL << 10, SURFACE = 1ULL << 11,
    VELOCITY = 1ULL << 12, FROUDE = 1ULL << 13, WET_DRY = 1ULL << 14, BOUNDARY_CONDITIONS = 1ULL << 15, CFL = 1ULL << 16,
    BUOYANCY_FORCES = 1ULL << 17, SUBMERGED_VOLUME = 1ULL << 18, BODY_SOURCES = 1ULL << 19, ADDED_MASS = 1ULL << 20,
    MASS_CONSERVATION = 1ULL << 21, LEVEL_SEAM_FLUX = 1ULL << 22, WELL_BALANCED_RESIDUAL = 1ULL << 23,
    NAN_OVERLAY = 1ULL << 24,
};

inline constexpr std::uint32_t WATER_TILE_CELLS = 32;          // cells along a tile's side
inline constexpr std::uint32_t WATER_HALO_CELLS = 2;           // ghost cells along each side
inline constexpr std::uint32_t WATER_MAXIMUM_LEVELS = 8;
inline constexpr float WATER_DEFAULT_DRY_DEPTH = 0.001F;       // h_dry, meters
inline constexpr float WATER_PLANNED_CFL = 0.45F;
inline constexpr float WATER_MAXIMUM_CFL = 0.9F;               // above: the step is replayed
inline constexpr float WATER_MINIMUM_POROSITY = 0.05F;
inline constexpr float WATER_DENSITY = 1000.0F;                // kg/m³
inline constexpr std::uint32_t GPU_XPBD_STORAGE_BUFFERS = 224; // was 192
```

### C2. `gfx.physics.gpu_xpbd` — the water object

```cpp
struct WaterDomain { float minimum_x = 0, minimum_z = 0, size_x = 0, size_z = 0; };

struct WaterDescription
{
    WaterDomain domain{};
    float finest_cell_size = 0.25F;          // cs0
    std::uint32_t coarsest_level = 4;        // L_max
    std::uint32_t shoreline_level = 0;       // the level shorelines and piercing obstacles are forced to
    std::uint32_t maximum_tiles = 1024;      // the pool
    std::uint32_t influence_cells = 8;       // k: refinement around bodies, in finest cells
    float lod_look_ahead = 0.5F;             // seconds of a body's motion refined ahead
    std::uint32_t lod_interval = 8;          // steps between LOD updates (bodies: every step)
    float coarsen_delay = 1.0F;              // seconds without a trigger before coarsening
    LayerMask obstacle_layers = LayerMask::ALL;   // static and kinematic colliders that are obstacles
    LayerMask body_layers = LayerMask::ALL;       // dynamic colliders coupled with the water
    float density = WATER_DENSITY;
    float buoyancy_scale = 1.0F;
    float dry_depth = WATER_DEFAULT_DRY_DEPTH;
    WaterFlux flux = WaterFlux::HLL;
    WaterRegionParameters lake{};            // the default region's parameters
    std::string debug_name{};
};

struct WaterRegionParameters
{
    float manning_coefficient = 0.03F;       // n, s/m^(1/3)
    float form_drag_coefficient = 1.0F;      // C_form
    Vector2 wind_stress{};                   // N/m², along x and z
    float relaxation_time = 0.5F;            // τ, rivers
};

class Water
{
public:
    void set_bathymetry(const Bathymetry& heights);              // a grid over part of the domain
    void set_flood_stage(const Bathymetry& stage);               // the flood envelope's authored maximum
    auto add_region(const WaterRegionDescription& region) -> WaterRegionHandle;
    void update_region(WaterRegionHandle region, const WaterRegionDescription& description);
    void remove_region(WaterRegionHandle region);
    auto add_boundary(const WaterBoundaryDescription& boundary) -> WaterBoundaryHandle;
    void remove_boundary(WaterBoundaryHandle boundary);
    void fill(const WaterFillDescription& fill);                 // set a level over an area (initial lakes)
    void set_collider_water_parameters(ColliderHandle collider, const ColliderWaterParameters& parameters);
    void set_query_batch(const WaterQueryBatchDescription& batch);
    [[nodiscard]] auto request_samples(std::span<const Vector2> points) -> WaterSampleTicket;
    [[nodiscard]] auto samples(WaterSampleTicket ticket) const -> std::optional<std::span<const WaterSample>>;
    void set_debug_enabled(bool enabled);
    void set_debug_view(WaterDebugView view, bool enabled);
    [[nodiscard]] auto statistics() const -> WaterStatistics;            // the last step's
    [[nodiscard]] auto body_statistics() const -> std::span<const WaterBodyStatistics>;
    [[nodiscard]] auto render_data() const -> WaterRenderData;           // buffers, copy index, timeline value
    [[nodiscard]] auto debug_lines() const -> const DebugLines&;         // the CPU layers
    [[nodiscard]] auto debug_data() const -> WaterDebugData;             // the GPU layers' buffers
};

// GpuWorldServices gains:
[[nodiscard]] virtual auto create_water(const WaterDescription& description) -> std::unique_ptr<Water> = 0;
// and gfx.physics.gpu_xpbd a free function that refuses other backends:
[[nodiscard]] auto create_water(PhysicsWorld& world, const WaterDescription& description) -> std::unique_ptr<Water>;
```

### C3. Usage (application code)

```cpp
auto world = gpu_xpbd::create_physics_world(world_description, device);
auto water = gpu_xpbd::create_water(*world, {.domain = {.minimum_x = -256, .minimum_z = -256, .size_x = 512, .size_z = 512},
                                             .obstacle_layers = ROCKS | PROPS,
                                             .debug_name = "valley"});
water->set_bathymetry(gpu_xpbd::bake_bathymetry(*world, {-256, -256, 512, 512}, 0.25F, TERRAIN));
water->add_region({.mode = WaterRegionMode::RIVER, .area = river_banks, .flow_map = river_flow});
water->add_boundary({.kind = WaterBoundaryKind::INFLOW_DISCHARGE, .first = {-250, 10}, .second = {-250, 30}, .discharge = 40});
water->add_boundary({.kind = WaterBoundaryKind::OUTFLOW_LEVEL, .first = {250, -5}, .second = {250, 15}, .level = 1.5F});
water->fill({.area = lake_shore, .level = 3.0F});
for (;;)
{
    world->step(1.0F / 60.0F);
    const WaterStatistics statistics = water->statistics(); // mass, CFL, tiles, timings: the last step's
    // ... draw water->render_data() after waiting for its timeline value
}
```

---

## D. Questions

Each has a recommendation; "as recommended" answers them all.

**Answered 2026-12-19: every question as recommended**, and for question 18 the user went further: no phase waits for a
validation (W1 included); each is committed when built and tested, then the next starts.

1. **Where it lives**: a water object of the GPU world (`GpuWorldServices::create_water()`, in `gfx.physics.gpu_xpbd`),
   rather than (b) a separate target over a public "step extension" interface exposing the backend's GPU layouts, or (c) a
   world object of the backend-agnostic interface that Box3D and the reference backend refuse (§0 row 1)? *Recommended: the
   GPU world's object.*
2. **Storage**: a tile pool of storage buffers (SoA, halos inside) instead of textures (§0 row 7, §A2)? *Recommended: yes.*
3. **Time stepping**: one Δt for every level, k water updates per XPBD substep planned from the last step's CFL, the step
   replayed above the hard limit (§0 row 12, §A4)? *Recommended: yes.*
4. **LOD decisions on the CPU** (the body mirror, the colliders, per-tile summaries riding the step's readback), the GPU
   doing the data work — instead of tile selection on the GPU (§0 row 13, §A5)? *Recommended: CPU.*
5. **Bodies → water as a moving bed raise of their submerged thickness** (mass exactly conserved, waves and wakes from the
   pressure), and the drag's reaction as the momentum source — instead of a mass source/sink (§0 rows 14–15, §A8)?
   *Recommended: yes.*
6. **Buoyancy**: exact clip against the local plane for colliders up to two cells across, column quadrature for larger ones
   (§0 row 17)? *Recommended: yes.*
7. **Added mass through the water force** (contacts see the true mass, the CPU mirror stays exact) rather than a scaled
   inverse mass (§0 row 16)? *Recommended: through the force.*
8. **Obstacles**: the world's static and kinematic colliders in a layer mask (no second collider buffer); bed-reaching
   ones raise the effective bed (one rule for piercing and submerged rocks and floods over them), thin ones become porosity,
   suspended ones narrow the conveyance (§0 row 4, §A6)? *Recommended: yes.*
9. **Porosity as partial walls** (well-balanced, conservative; conveyance only, no storage porosity) and **sidewall friction
   for "no-slip"** (§0 rows 9–10)? *Recommended: yes.*
10. **Bathymetry**: the application's height map plus `bake_bathymetry()` sampling the world's static terrain colliders
    (§A2)? *Recommended: both.*
11. **Shorelines at the finest level** as the request asks (`shoreline_level` = 0 by default), knowing a large lake's whole
    shoreline then refines (perimeter / 8 m tiles: a 500 m lake ≈ 200 tiles, past the 50-tile budget)? Or a coarser default
    shoreline level away from bodies? *Recommended: level 0 by default as requested, the setting documented with its cost.*
12. **Debug heatmaps shown one at a time**, lines/markers/readouts combined freely (§0 row 24)? *Recommended: yes.*
13. **Determinism**: bit-identical like the rest of the backend (gathers, no float atomics; §A13)? *Recommended: yes.*
14. **`StepPhase::WATER`** added to the physics interface's enumeration (other backends report 0; §0 row 26)?
    *Recommended: yes.*
15. **Edits** callable any time, applied at the next step (as the interface's edits) rather than "between steps only" (as
    the body feed)? *Recommended: any time.*
16. **Particles** (cloth, soft bodies) not coupled in this plan, a follow-up after W8 (§A8)? *Recommended: yes.*
17. **Performance target** held on the RTX 5060 Laptop (the request's mid-range GPU), Intel UHD measured and reported but not
    held to 2 ms (§A15)? *Recommended: yes.*
18. **Process**: validate this design, then W1 (the scheme everything else stands on); then run W2–W8 through, each built,
    tested on both GPUs in Debug and Release, committed and pushed (as the asset manager was) — or validate every phase (the
    project's default rule)? *Recommended: validate W1, then run through.*

---

## E. As built

Filled phase by phase: what was built, the decisions taken without the user, the deviations from §A–§C, the tests and the
measurements.

### W1 as built (2026-12-19): foundations on one level

**Built.** `Water` (exported partition `:water`, gpu_water.cppm) with its descriptions, `GpuWorldServices::create_water()`
and the free `gpu_xpbd::create_water(world, description)`; the component `GpuWater` shared by the application's object and
the world (internal partition `:water_state`, gpu_water.cpp); four passes (`water_tiles`, `water_ghosts`, `water_update`,
`water_summaries`) and their include `water.glsl`; `StepPhase::WATER`, `WaterFlux`, `PhysicsCapability::WATER` and the
`WATER_*` constants in enums.cppm; the stages of §A5 of the profiler's design in `stage_coverage()`.

One step of a water:

```mermaid
flowchart LR
    edits[edits of the application] --> plan[CPU: updates planned from the last step's rate]
    plan --> begin[uploads, tiles started, beds sampled, areas filled]
    begin --> loop
    subgraph loop [each substep, k times]
        direction TB
        ghosts[water_ghosts] --> update[water_update]
    end
    loop --> summaries[water_summaries, copied back]
    summaries --> check{CFL number at most 0.9?}
    check -->|yes| done[the last state written becomes the step's start]
    check -->|no| again[the step run again with more updates]
    again --> loop
```

**Decisions** (what §A left open, or changed):

1. **Three state buffers take turns** instead of a step-start copy: the step's start is only read, the updates alternate on
   the other two, so a replay starts again from the first without a copy; the last one written is the next step's start.
   The same buffers will serve the refinement operators (W3).
2. **Planes in a few buffers**: a state buffer holds the depth and the two momenta of every tile (3 planes of 36 × 36
   values), the fields buffer the bed, the raised bed, the displacement and the open share (4 planes). A water uses 11
   bindless storage buffers, checked when it is created (`WATER_STORAGE_BUFFERS` 24): `GPU_XPBD_STORAGE_BUFFERS` stays 192 —
   worlds without water need no more than before. Memory: 66 KiB a tile.
3. **The update is one workgroup per quarter of a tile** (256 invocations, one per cell; 20 × 20 cells gathered in shared
   memory, 8 KiB): a device without workgroups of 256 refuses water (both GPUs here take 1024 and more).
4. **Second order in time by Hancock's predictor** (the faces' states moved half an update along the face's axis) rather
   than two stages: no second pass, no ghost corners. It works on the surface and the velocities, so water at rest stays at
   rest exactly.
5. **HLL on the momentum flux less the hydrostatic pressure of one side**, and the velocity along the face carried by the
   side the water leaves. Both are exact at rest; the second keeps a shear layer sharper than HLL's average (an HLLC contact).
6. **Heights are rounded to 2⁻¹² m** (`WATER_BED_QUANTUM`, 0.24 mm: beds and fill levels): depth = level − bed and
   surface = bed + depth are then exact in floats, and a lake at rest is at rest **to the last bit**, not to 1e-6 m.
7. **Beds are sampled on the GPU** from the uploaded grids (the last one covering a cell wins), at the level-0 cells'
   centers; a coarse cell's bed is the mean of its fine ones — the same bits whichever tile computes it.
8. **The CFL number is Δt/cs (|u| + |v| + 2 √(g h))**, both axes together: the sum every face of a cell may take from it in
   an update. Planned 0.45 with a growth of 1.25; above 0.9 the step is run again. At most 32 updates a substep
   (`WATER_MAXIMUM_UPDATES`), then a `PhysicsError` naming the remedy.
9. **The speed limit** `WaterDescription::maximum_speed` (30 m/s): thin sheets down a fall would otherwise set the updates of
   the whole water.
10. **The water moves before the bodies in each substep**, over the bodies as the last substep left them (§A8's order).
11. **A world that holds only water steps the water alone** (no solver pass); a world with water takes no resting step.
12. `WaterPoint {x, z}` instead of `Vector2` in the API (the plane is x–z: a y there would mislead); `WaterParameters` in the
    description (the default region's; regions follow in W2); `Water::read_tiles()` reads every cell back, for saves and tests.

**Deviations**: the pool has no coarser or finer tiles yet (W3); the obstacles' planes hold the bed and 1 until W4; the
`GPU_XPBD_STORAGE_BUFFERS` of §C1 is not raised (decision 2).

**Measured** (tests/physics/gpu_xpbd_water_test.cpp, 11 tests, 10 of them on both GPUs, validation layers on):

| Case | Result |
|---|---|
| Lake of 3 m over hills with dry islands, 10 000 updates | every bit unchanged, speed exactly 0 |
| Dam break on a dry bed (Ritter; 2 m, 0.25 m cells, 2 s) | depth error 0.45 % of the volume (bound 3 %); front 1 cell off where the water is 5 cm deep |
| Dam break on 0.5 m of water (Stoker, 2.5 s) | depth error 0.31 %; shock within 2 cells, speed behind it within 5 % |
| Along x and along z | the same errors to the printed digits |
| Closed basins after the waves came back from the walls | volume kept to 1e-5; a square column's picture symmetric to 1e-6 m |
| The same steps twice; the same cells as level 0 or as level 2 of a finest cell a quarter as large | the same bits |

The film ahead of the dry front lags Ritter's: 6 cells at 2 cm of depth, 13 at 2 mm (a model of the scheme in double
precision gives the same numbers, and another slope limiter moves them by one cell: it is a trait of finite volumes at a
front whose exact depth falls to zero with no slope, and a rough bed holds real fronts back further). The front is therefore
compared where the water is a fortieth of the reservoir's depth.

### W2 as built (2026-12-19): rivers, lakes, boundaries and weirs

**Built.** `Water::add_region()` / `update_region()` / `remove_region()` and the same for boundaries, named by handles
(`WaterRegionHandle`, `WaterBoundaryHandle`); `WaterRegionDescription` {mode, area, parameters, flow map},
`WaterBoundaryDescription` {kind, segment, discharge, level, velocity, sponge, weir coefficient}; `WaterRegionMode`,
`WaterBoundaryKind`; `Water::domain()`; the statistic `boundary_volume`. A new pass, `water_marks`, writes what regions and
boundaries make of every cell when one changes (or a tile starts); the updates and the ghosts read it:

```mermaid
flowchart LR
    regions[regions: polygons, flow maps] --> marks
    boundaries[boundaries: segments] --> marks
    marks[water_marks: per cell its region, its boundary and its part of it, the weirs on its faces] --> ghosts
    marks --> update
    ghosts[water_ghosts: beyond an open edge, the water outside]
    update[water_update: weirs' fluxes, inflows, drains, sponges, wind, the river's pull, friction]
    ghosts --> update
```

**Decisions** (what §A7 left open, or changed):

1. **The walls stand where the domain ends**, grown only to an even number of cells of the coarsest level (W1 grew it to whole
   tiles: a 10 m pond had walls at 16 m). A tile at a high edge holds fewer cells of the domain; the others stay dry.
2. **A boundary lies on the domain's edge when both its ends are within a finest cell of the same edge** (it then opens the
   wall there: ghost cells take the water outside); anywhere else it acts on the cells its segment crosses. Segments are
   clipped to the domain; a discharge is shared by the length of the segment in each cell, so it is the same whatever the
   cells' size and the segment's slant.
3. **Inflows run in at q / max(h, the critical depth)** without a velocity: over a dry bed the water comes as a sheet of the
   critical depth instead of a jet; with one, at that velocity. A spring inside the domain gives still water.
4. **The water outside a level runs as the water inside** unless a velocity is given. A river's outlet needs that (its speed is
   its own), but a fixed level then sends waves back, upside down (96 % of their height). With the velocity outside given
   (still water: a lake open to a wider one), waves leave: 0.07 % comes back through a sponge of their length.
5. **A sponge pulls the surface to the level, and the velocity too when it is given**, with the same strength: pulling only the
   surface absorbs only waves shorter than the sponge (a longer one finds an open end); pulling both takes waves of any
   length. Strength 9 s² / width times the waves' speed, s from 0 at its inner side to 1 at the segment.
6. **A river without a flow map is pulled toward the Manning speed of its surface's slope by no more than gravity pulls down
   that slope.** The request's relaxation toward that speed in half a second answers the slope 34 times harder than gravity
   (u_t / (2 S τ) against g, on a slope of 1 in 200): it is a stronger gravity, whose waves outrun the updates; the first
   version piled the river up to twice its depth. Gravity alone already drives a river to its Manning speed; the bounded pull
   gets it there about 1.5 times sooner. Flow maps relax at their own time, unbounded (they do not answer the slope).
7. **A weir is a wall on the faces its segment crosses** (a thin plate: the bed under it does not rise), passing C √g H^(3/2)
   per meter, less Villemonte's share where the water below stands above the crest. The staircase of faces of a slanted weir is longer
   than it: its coefficient is reduced by length / (|dx| + |dz|). C defaults to a broad crest's 0.544 ((2/3)^(3/2)). The
   water a weir stops pushes on it through √(g h) times the discharge that cannot pass.
8. **Drowning is computed from the difference of the heads**, not their ratio: on a GPU x / x may be just under 1, and a lake at
   rest over a drowned weir then moved (found by the test).
9. Up to 255 regions and 255 boundaries, kept in the order they were added: the last region over a cell, the last boundary and the
   last weir act (`update_*` keeps the place). Region 0 is `WaterDescription::parameters`.
10. **What the boundaries give is summed per quarter of a tile in a fixed order**, so that `boundary_volume` is the same every
    time; tiles no boundary reaches skip it (`TILE_HAS_BOUNDARY`, from the boundaries' boxes on the CPU).
11. Memory: 4 more planes a tile (the marks), 86 KiB a tile in all; 15 bindless storage buffers.

**Deviations**: regions have no level of detail yet (W3) and no form drag (W4); flow maps are grids of velocities given to the
region, not textures.

**Measured** (21 tests, 20 of them on both GPUs, validation layers on):

| Case | Result |
|---|---|
| Channel 1 in 200, n = 0.03, 8 m³/s over 8 m, outlet at the normal depth | 8.00 m³/s along it within 0.25 % (river: 0.05 %) after 80 s; Manning's depth (0.598 m) within 2 % everywhere; water gained = water given by the boundaries |
| Weir, 4 m³/s over 8 m | head 0.4406 m (formula 0.4416); slanted across 11.3 m: 0.3568 m (0.3505) |
| Wave 5 cm high, 10 m long, 2 m deep, leaving the domain | still water outside: 0.07 % of it comes back; the inside's velocity: 96 % |
| Flow map of a vortex filling a pool | followed within 4 mm/s of 0.5 m/s, along the walls too |
| Two springs for 2 s | 3.000 m³ given, the water's volume up by as much |
| Lake at rest with a river's region, open edges, a sponge, a drain, a drowned weir | every bit unchanged |

### W3 as built (2026-12-19): the quadtree of tiles

**Built.** Only ground with water has tiles, each as fine as something there asks: `WaterDescription::shoreline_level` (where the
water ends, boundaries, weirs), `body_level` around moving bodies (`influence_cells` around them, over the way they go in
`look_ahead` seconds), `WaterRegionDescription::level`; nothing: `coarsest_level` (since 2026-12-26 the distance to the viewers too:
"Follow-up after W8 (2026-12-26)", decision 6). Tiles nothing needs as fine for
`coarsen_delay` seconds are joined, dry ones dropped. `WaterStatistics` gains the tiles of each level and what a step did:
tiles activated, split, joined, dropped (with the films on them), refused. The tree is the CPU's (`WaterQuadtree`, internal
partition `:water_quadtree`), changed once a step before the passes are recorded:

```mermaid
flowchart LR
    subgraph before [from the last step]
        summaries[a summary per tile: cells that flow, surface, the edges water runs toward]
        bodies[the bodies' boxes, over the way they go]
        edits[fills, beds, regions, boundaries]
    end
    subgraph cpu [the CPU's quadtree]
        need[the level each tile needs] --> fronts[dry ground water reaches: tiles] --> split[splits, a level a step, with the 2 to 1 balance] --> join[idle tiles joined] --> drop[dry tiles dropped]
    end
    subgraph gpu [the GPU, once a step]
        start[new tiles: beds] --> water[their water: from a coarser tile's slopes, or four finer ones' means] --> marks[marks, then this step's edits]
    end
    before --> cpu --> gpu
```

and every update has two more things to do where levels meet:

```mermaid
flowchart LR
    ghosts[ghosts: of a fine tile, the coarse cell's surface and velocity along its slopes; of a coarse one, the mean of four fine cells] --> seams[water_seams: the fluxes through the fine tile's 32 faces, two by two]
    seams --> update[water_update: a coarse tile takes those instead of its own]
    ghosts --> update
```

**Decisions** (what §A5 left open, or changed):

1. **The tree decides from the last step's read-back, on the CPU**: summaries ride the step's readback anyway, and a tile's
   start needs the CPU (its slot, its neighbors). Fronts are looked for in the four cells beside an edge
   (`WATER_FRONT_CELLS`): at 30 m/s water crosses two cells of 0.25 m in a step, so ground has its tile before the water is
   there. Water counts as running toward an edge when its head (surface + u²/2g) stands above everything between.
2. **A level a step**, with everything the 2:1 balance asks of the neighbors — or nothing, when the pool lacks the room
   (`refused_tiles`). Where new ground meets a tile further than a level away, a wall stands for a step or two. Slots emptied by
   a step are reused from the next one on: its passes still read them.
3. **Water between levels is its surface and its velocity**, never its depth: a lake at rest has one surface over any bed, so
   ghosts, splits and joins keep it to the last bit. Split cells take the surface along the coarse cell's limited slopes, then
   the level is moved so that they hold exactly the coarse cell's volume (over a bed partly dry: the lowest cells first), and
   their velocities so that they hold its momentum. Joined ones take the means.
4. **Refluxing by construction**: the fine tile's edge is computed by the same code from the same cells in the update and in
   `water_seams` (`water_flux.glsl`), and the coarse tile uses the mean of the two faces instead of its own flux.
5. **The depth keeps its rounding rest** (a fourth plane of the state; Kahan's sum). Found by this phase's wave test: the plain
   sum of W1 made 1.6e-5 of the water in 3 500 updates of a low wave, on every level and on the CPU in `float` alike (none in
   `double`): where the water changes by less than an ulp per update, rounding always errs to the same side. Now ±2e-8. A cell that
   would give more than it has owes the rest instead of being given it.
6. **Films do not count as water for the tree.** Up to twice the dry depth water hardly runs (its velocity is held back there,
   Kurganov and Petrova), and a slope stays covered by 1.5 mm for minutes: a tile without a deeper cell is dry ground, its
   film is dropped with it and counted (`dropped_volume`), so the budget closes.
7. **A coarse tile may hide an island**: cells of 2 m show the mean of their ground. A wet tile whose bed (its exact bounds, from
   the bathymetries on the CPU) rises above its surface is a shoreline too.
8. The fills' ground is classified on the CPU (the polygon against the tile, the bed's bounds against the level): wholly covered,
   wholly submerged ground gets the coarsest tiles that fit, the rest shoreline ones. When the pool lacks room, coarser ones.
9. `WaterDescription::coarsest_level`'s tiles must still fit the pool (so that a whole domain under water has room), and a
   domain holds at most 2²² tiles of the finest level.
10. Memory: 102 KiB a tile (the rounding rests: 15, the seams: 2); 17 bindless storage buffers.

**Deviations**: no `lod_interval` (the tree is walked every step: tens of microseconds); a full pool refuses the splits it has no
room for instead of coarsening the farthest tiles; the request's "walls open" at a seam (§0 row 11) are not needed, as designed; the
flood envelope (tiles kept for a forecast level, §A6) comes with the obstacles (W4).

**Measured** (8 tests more, both GPUs, validation layers on):

| Case | Result |
|---|---|
| Lake between hills, shoreline tiles at level 0, its middle at levels 1–2, a body carried across it at the surface | the body always over 0.25 m cells; its tiles split ahead and joined behind it; every bit of surface and momentum unchanged throughout, and the same tiles with the same bits after it |
| Stoker's dam break on 1 m cells, with a region of 0.25 m ones across it, along both axes, both ways | depth error 0.96 % without, 0.38 % with; the same water on every line along the channel; volume to 1e-6 at each of 180 steps |
| Wave 5 cm high, 24 m long, across two seams | behind them 0.02 mm (0.001 mm on one level); volume ±2e-8 |
| 1 024 m³ flooding 64 m × 64 m around a hill, 25 s | ground activated ahead of it, none on the hill; volume to 1e-6 |
| 256 m³ poured on a slope of 1 in 4 | 252.1 m³ ran out, 3.5 m³ of films on 77 dropped tiles, 0.37 m³ left on 6 of 42 |
| Pool of 16 tiles, 64 asked | what fits split, the rest refused, the lake still |
| The same steps twice (a splash in a valley, a body crossing it) | the same tiles in the same slots with the same bits, every figure equal |

The tests fail without the refluxing (checked by taking it out).

### W4 as built (2026-12-20): what stands in the water

**Built.** The world's static and kinematic colliders of `WaterDescription::obstacle_layers` stand in the water: spheres,
capsules, cylinders, cones, boxes, hulls (rounded or not) and compounds of them; meshes and height fields are ground, baked into
the bed by `gpu_xpbd::bake_bathymetry(world, {area, spacing, layers, highest, lowest, missing})`, which casts a ray down at each
point of the grid. `WaterParameters::form_drag_coefficient`, `WaterDescription::obstacle_clearance`,
`WaterRegionDescription::flood_level`, `WaterStatistics::obstacles` / `obstacle_tiles`, and the floors and open shares of
`read_tiles()` are new. What a collider does depends on its size beside the cells of the tile it is over:

```mermaid
flowchart TB
    collider[a convex piece of a collider, its box and least width] --> above{above the water and the bed?}
    above -->|yes: a bridge deck| nothing[nothing, to the last bit]
    above -->|no| hangs{its underside more than the clearance above the bed?}
    hangs -->|yes| part[it blocks the share of the water's column it stands in]
    hangs -->|no: it stands on the bed| size{beside a cell}
    size -->|narrower both ways: a post| post[it blocks its share of the cell's width, and drags]
    size -->|narrower one way: a wall, a gate| thin[static: the bed of the cells whose links it cuts rises to its top; kinematic: those links close]
    size -->|wider: a rock, a pier| thick[the bed of the cells it covers rises to its top; kinematic: by the share it covers]
```

and the passes of `water_obstacles.comp` run where something changed:

```mermaid
flowchart LR
    subgraph cpu [the CPU, once a step]
        pieces[the pieces' poses, boxes, widths] --> over[the obstacles over each tile, its ghosts included] --> changed{those that raise its bed changed?}
    end
    subgraph gpu [the GPU, before the step's updates]
        raise[RAISE: the floor from the bed and the shapes] --> tiles[tiles split and joined, fills] --> ghosts[ghost cells] --> open[OPEN: the open shares from the water's surface]
    end
    changed -->|yes| raise
    over -->|those that reach into the water| open
    open --> updates[updates: faces let through what their open share is worth; drag]
```

**Decisions** (what §A6 left open, or changed):

1. **One routine for every shape**: `water_columns.glsl` gives the part of any line inside a convex shape of the narrow phase's
   table — vertical for the floors, horizontal for what cuts the link between two cells. The table's layout moved from
   `narrow_phase.glsl` into `shape_table.glsl` for it (the narrow phase's shared arrays would not fit the water's passes); the
   narrow phase's tests pass unchanged.
2. **A raised floor holds the same water at every tile level.** A coarse cell's floor is the mean of its finest cells', each
   the higher of its bed and what stands on it — exactly, since beds and tops are multiples of 2⁻¹² m — so that tiles split and
   join over a submerged rock without a ripple. (A first version sampled 4 × 4 points: 2 cm ripples.) Obstacles ask for cells no
   wider than they are, and for a shoreline's where they pierce the surface; posts thinner than the finest cells ask for nothing
   (a lake with 100 of them keeps its 2 m cells).
3. **Open shares are two, along x and along z** (16 bits each, in the word φ had): a fence across a canal narrows the way
   through it, not the way along it.
4. **A partly open face lets critical flow through its open width at most, and the ordinary flux up to that.** The request's
   "flux × min(φ)" makes the water lose head in proportion to u·c: half a meter at 1 m/s and φ = ½, on 1 m of water; water
   between posts speeds up and gives most of it back. What posts do take is the drag ½ C (1 − φ)/φ · u² per meter of water, whose
   head loss over a row of them is C (1 − φ)/φ · u²/2g.
5. **What a face lets through is the same from both its tiles**: each finds its ghost cells' shares itself, from the same
   obstacles in the same order and the same water (the ghosts are refreshed before), and an obstacle reaches into the water of
   all the tiles it is over, or of none. Found missing while testing: 10 liters lost in a step.
6. **Kinematic obstacles push water aside, they do not lift it.** Where one covers a part of a cell, it raises the floor by that
   share of the depth up to the water's level; where it covers it whole, half a meter higher (`WATER_OBSTACLE_FREEBOARD`), so
   that waves do not wash over it. The level is that of the cells nothing raises (a new word of the tiles' summaries: the lifted
   water's own level fed on itself, 2.2 m high), in steps of a quarter of a meter, so that small waves do not move it.
   Thin ones (gates) raise nothing: they close the faces they cut, and the water they stand in stays.
7. **Where the bed falls below the water's surface beside it, nothing is reconstructed across** (`falls` in
   `water_flux.glsl`): the slope between the two surfaces stood for a ridge at the brink that is not there, and held back a
   fifth of the water over a fall on coarse cells (W1's reconstruction; found by the fences' test). Water over a brink now
   passes the critical discharge of its head to 1 %.
8. **Water running against ground higher than its head stops there** (its momentum goes into the wall), and water beside a wall
   rubs on it too: Manning's friction takes the hydraulic radius of the cell, its raised neighbors and closed faces included.
9. **Ground a forecast flood covers keeps its tiles**: `flood_level` gives the ground of a region below it tiles as coarse as
   may be, never dropped, so that a flood finds its bed sampled.
10. Static pieces are listed again when a collider changed, kinematic ones every step. A tile's floor is computed again when the
    records of what raises it changed (their hash), so resting obstacles cost nothing but, for those in the water, the open
    shares' pass.

**Deviations**: φ is bounded below by 0.05 (`WATER_MINIMUM_OPEN_SHARE`) unless the way is closed; the form drag works on the
velocity between the posts (the request's φ (1 − φ) is the same loss for the discharge velocity at φ near 1, and vanishes for a
nearly closed fence); rounded boxes and hulls count with their faces moved out by their radius (their edges a little sharper than
they are); what hangs in the water narrows it but does not press on it (§0 row 29).

**Measured** (14 scenarios, both GPUs, validation layers on):

| Case | Result |
|---|---|
| A river around a rock | 2.15 m/s beside it (1.5 m/s upstream), a back-eddy of 0.95 m/s behind it |
| A deck above the water | not one bit of the river changes |
| A row of piers, φ = 0.75 | the head they take: 5.70 cm, their drag's loss: 5.62 cm |
| Fences open to 75 %, 50 %, 25 % | 0.998, 1.011, 0.987 of the discharge of walls with gaps as wide |
| A deck over the seam of two tiles | the same flow through the shared face from both, to the bit |
| A flood over a rock and back | its tiles refined, the bed raised once, the volume kept |
| A gate closed, then lifted | the lake held back to the bit, then let through |
| A block moved through a lake at 1.5 m/s | waves of 23 cm at most, water at 3.5 m/s at most, the volume kept |
| A lake around everything that stands in it | at rest to the bit, at every level of tiles |
| The same run twice | the same bits |

Taking out the per-obstacle decision of 5, or the ghosts' refresh, fails the deck's test.

### W5 as built (2026-12-20): bodies in the water

**Built.** Every dynamic body whose colliders are of `WaterDescription::coupling.layers` is in the water: spheres, capsules,
cylinders, cones, boxes, hulls (rounded or not) and compounds of them. `WaterCoupling` {layers, density, buoyancy, drag,
added_mass, damping} scales what the two do to each other; `Water::bodies()` gives each body's submerged volume and share, the
surface and the current around it, the force, the torque and the added mass; `WaterStatistics::bodies` / `displaced_volume` and
the displacements of `read_tiles()` are new. Each XPBD substep, before the bodies move:

```mermaid
flowchart TB
    subgraph cpu [the CPU, once a step]
        plan[the bodies near active tiles, their convex pieces, the pieces over each tile] --> fine[tiles refined ahead of them]
        plan --> sleep[sleeping bodies whose load changed wake]
    end
    subgraph gpu [the GPU, each substep]
        couple[water_couple, a body each: surface around it, submerged volume, lift, drag, added mass] --> place[water_bodies, a tile each: the room they take of the cells, what they drag along]
        place --> press[water_pressure, a body each: the waves it makes push back]
        press --> integrate[xpbd_integrate: the water's force and torque with the others] --> solve[joints, contacts]
        press --> update[water_update: water leaves their room, and is dragged]
    end
    plan --> couple
```

What passes between a body and the water:

```mermaid
flowchart LR
    body[a body] -->|the room its submerged part takes: the bed under the water there| cells[the cells]
    body -->|its drag, reversed: toward its velocity| cells
    around[the surface around it: a plane through 16 places] -->|lift at the submerged volume's center, across the plane| body
    around -->|the current: drag, facet by facet| body
    cells -->|what the surface over it stands above the plane| body
    cells --> around
```

**Decisions** (what §A8 left open, or changed):

1. **The surface a body floats on is the one around it**: a plane fitted to the water at sixteen places beside its footprint (the
   first outward that no body covers), its slope at most 1. Its lift is the weight of the water under that plane at that volume's
   center, across the plane — the pieces' facets clipped by it exactly, a sphere's cap in closed form (§A8's quadrature for large
   bodies was not needed). On a sphere, whose submerged volume's center lies under its own along the plane's normal, it passes
   through the center and turns nothing.
2. **The water a body pushes pushes back** (`water_pressure.comp`, not in §A8). With the lift of the plane alone, a raft in a small
   basin bobbed ever higher: its weight did work on the waves and they did none on it. Now each column of the body takes what the
   surface over it stands above the plane, with the weights it gave its volume to the cells with: the body gets what the cells'
   bed term takes, and the sum of the two energies falls. A lake at rest gives nothing, to the last bit.
3. **Sideways, those waves only hold a body back.** A body that goes with the current makes none, but the cells its room passes
   through do, and that held a crate at 1.36 m/s in a river of 1.5 m/s: the part along its way through the water is dropped.
4. **What floats comes to rest**: drag falls with the square of the speed, and waves in a basin come back. The waterplane (its
   area and moments, exact) damps the rise, the roll and the pitch by `WaterCoupling::damping`, a fifth of the critical by
   default. The same plane's stiffness is counted at the substep's end, so that light bodies do not swing up.
5. **Drag cannot turn a body around**: it is divided by one plus what it would change in the substep, however light the body (a
   foam plate thrown flat at 30 m/s stops; with the drag taken as it comes it leaves the water at 69 m/s).
   Coefficients by shape (sphere 0.47, capsule 0.8, cylinder 0.9, cone 0.6, box 1.05, hull 0.9) and areas from the facets, half
   ahead and half behind; below 0.1 m/s it falls linearly. It is the only thing that carries a body with a current.
6. **Added mass** (sphere 0.5, capsule 0.7, cylinder 0.8, cone 0.6, box 0.7, hull 0.65 of the submerged volume's water) scales the
   body's answer to every force, the water's and the others', through the forces (§0 row 16): the bodies' masses stay theirs. (What
   contacts and joints do to a body was forgotten here: G5.)
7. **The room is the body's, not the cells'**: the columns go along the body's own axes and are scaled so that they hold its
   submerged volume; each gives to the four cells around it, bounded by the surface and the ground there, in steps of 2⁻¹² m: the
   same in both tiles of a seam, and no water made or lost. It raises the surface, not `h`: the water that has to leave, leaves by
   the equation the cells have already.
8. **The drag's reaction pulls the cells' water toward the body's velocity**, implicitly in the update, so that a fast body in a
   film of water does not throw it. The added mass's share of a body's momentum is the water's that moves with it.
9. **Lists from the CPU**: which pieces may reach which tiles in the step is found where the tiles are planned (§A8's count, scan
   and write on the GPU would need the same boxes), and the commands of tiles a body left once clear their room.
10. **A fill makes room for the bodies first** (the pieces' room at the level being filled): a lake filled around a raft that
    floats at that level stays at rest. Tiles that split and join carry the room over.
11. **Sleep**: a body asleep on the water keeps its load; when that changes by more than 0.2 m/s² (0.5 rad/s²) of it — a level, a
    current, the water gone — it wakes. A body falls asleep by the world's speeds, at most a wave's height off its place.

**Deviations**: bodies, not particles, are in the water (as §A8 says: a follow-up), nor are meshes and height fields (they have no
inside); no lift of a body moving through the water (planing, wings); a body of several waters takes the sum of what they do.

**Measured** (13 scenarios, both GPUs, validation layers on):

| Case | Result |
|---|---|
| Every shape in still water, leaning as it may, 4 places each | the volume under the surface within 2 % of a fine grid's, its lift's arm within 3.2 mm, the cells around it as much as it displaces |
| Balls of 0.1, 0.5 and 0.9 of the water's density, and of twice it | afloat with that share submerged, within 1 %; on the ground |
| A ball of twice the density through 60 m of water | 3.64 m/s; its drag balances its weight in the water at 3.73 m/s |
| A foam plate thrown flat at 30 m/s | stops in the surface, at most 0.51 m/s upward |
| A box let go on its edge | rights itself |
| Two cubic meters of raft put in a lake of 8 m × 8 m | its water 3.1 cm higher, the volume kept to 1e-5 for 30 s, waves of 7.6 mm at the end |
| A river of 1.5 m/s | a crate let go at rest drifts at 1.45 m/s, a ball that came faster at 1.51 m/s and does not turn |
| A lake filled around a raft | neither moves, the raft sleeps; filled higher it wakes and rises, emptied it falls |
| A boat let go at 3 m/s | in 2 s it and the water with it lose 2 172 N s, the lake gains 2 264 N s; a wake of 3.4 cm |
| A heavy ball at 10 m/s into cells of 2 m | fine tiles before it is there, waves of 0.99 m at most, the volume kept through every split and join |
| Balls of three layers, two waters | each floats in the waters of its layers only |
| Sixty bodies of every shape thrown into the surf of a beach, 20 s | every value finite, no body through the ground or thrown away, the volume kept to 3e-5; the same bits twice |
| A body over the seam of two tiles | the same room in both tiles' ghosts and cells, to the bit |

### W6 as built (2026-12-20): what the water shows

**Built.** A renderer draws the water from what each step leaves (`Water::set_rendering()`, `render_data()`): a record and
33 × 33 vertices per active tile, the curtains of water that falls, and their draw. `Water::set_debug_enabled()` and
`set_debug_view()` switch the 25 views of `WaterDebugView`, one by one: heatmaps over the cells, arrows and seams made on the GPU
(`debug_data()`), lines made on the CPU (`debug_lines()`), figures. `request_samples()` / `samples()` and `set_query_batch()` find
the water at places. Shaders read it all through **`gfx/physics/water.glsl`** (the CMake variable
`GFX_PHYSICS_SHADER_INCLUDE_DIRECTORY` names its directory). At the end of a step, after the water's own passes:

```mermaid
flowchart TB
    state[the step's state: depth, momentum, bed, room of the bodies, shares, marks] --> surface
    state --> curtains
    state --> heat
    state --> arrows
    read[the state the last update read] --> heat
    read --> seams
    state --> query
    subgraph drawn [a renderer asks for it]
        surface[water_render: tiles and vertices] --> curtains[water_render: curtains, then their draw's arguments]
    end
    subgraph shown [the master switch is on]
        heat[water_debug: the heatmap]
        arrows[water_debug: arrows of the velocity]
        seams[water_seams mode 1: the fluxes of both sides of each seam, found again]
    end
    subgraph asked [places are asked for]
        query[water_query: the batch, the samples]
    end
    surface --> copy[one of two copies: the renderer reads the other]
    curtains --> copy
    heat --> copy
    arrows --> copy
    seams --> copy
    heat --> figures[figures read back: range, residual, imbalance]
    seams --> figures
    query --> answers[the application's buffer, or read back]
```

Who may read a copy, and when:

```mermaid
sequenceDiagram
    participant App as application
    participant World as GPU world
    participant Frame as graphics queue
    App->>World: step n (writes copy A)
    World-->>App: completed: render_data() is copy A
    App->>World: step n + 1 begins (writes copy B)
    App->>Frame: frame reads copy A, waits for step_signal()
    Note over World,Frame: at the same time
    World-->>App: completed: render_data() is copy B
    App->>World: wait_before_next_step(frame's signal)
    App->>World: step n + 2 (writes copy A, after that frame)
```

**Decisions** (what §A9 to §A11 left open, or changed):

1. **Passes of their own, reading the water and writing only their buffers.** Nothing they make is read by the simulation, no
   pass of which knows of them: the valley's test runs 90 steps with everything shown and with nothing, and the cells, the loads and
   the bodies are the same bits. With the views off no pass of theirs is recorded and no buffer exists (the trace's test).
2. **A vertex looks its water up by its place**, the four quarters around it, whatever tiles they are in — not through the ghost
   cells, which are an update old at a step's end. Two tiles that share a vertex therefore give it the same bits; one in the middle
   of a coarser tile's edge takes the mean of its two neighbors: no crack, to the bit.
3. **Dry vertices lie a quarter of a cell under the ground**; what is dry is neither averaged into a surface nor counted in its
   velocity, so a shore does not pull the surface down. The share of wet quarters is a vertex's `wet`.
4. **The shore's value comes from the 4 × 4 cells around a vertex**: 1 beside dry ground or what stands in the water, 0 two
   cells away (for foam and the contact line).
5. **Curtains** hang where the surface above a face is over its crest and the surface behind lies under it by more than 1.5 cells
   (5 cm at a weir): an instance a face, with critical depth and speed at the crest; the sheet falls freely in the include's
   `gfx_water_curtain_vertex()`. They are appended, so their order changes from run to run; nothing but the picture reads them.
6. **One heatmap at a time** (§0 row 24): the first of the enabled ones, in the enumeration's order, with the range its colors
   span, found on the GPU with ordered bits. The tiles and vertices are written for it when no renderer asked for them.
7. **`LEVEL_SEAM_FLUX` finds the fluxes again** from the state the last update read and compares them with those the coarse cells
   took: 0, to the bit, or the seams leak. `WELL_BALANCED_RESIDUAL` compares the depths before and after the last update where
   the water rests.
8. **The lines of things the CPU knows are drawn by the CPU**: the tree, its seams, what refines it (influence boxes), tiles
   that came, split, joined and went (a pulse of one second), the colliders' classes against the surface over them, the flood
   envelopes, the boundaries, and the bodies' forces, submerged volumes and added masses.
9. **Samples are tickets**: asked for from any thread, answered by the next step, given once; the 256 last answers are kept for
   tickets nobody took. Up to 16 384 places a step; what does not fit waits for the next.
10. **The figures of `CFL` and `MASS_CONSERVATION` are the statistics** the water has anyway; `WET_DRY`, `NAN_OVERLAY` and the
    others color the cells.
11. `water_lookup.glsl`'s tile map, written for the bodies, serves the passes that look places up: it is kept when no body is in
    the water and something is shown.

**Deviations**: 25 views, which is what the request lists (§A10 counted one too many); it is not the vertex shader that snaps the
surface onto a coarser edge but the pass that writes it.

**Measured** (10 scenarios on both GPUs with the validation layers, and the include against the library):

| Case | Result |
|---|---|
| The surface of a river, its banks, its fall and its pool, tiles of several levels | every vertex the mean of the wet cells around it within 0.01 mm, its slope within 0.2 %, its velocity within 5 mm/s; the copy of a step unchanged while the next one runs, and never a third |
| Vertices of two tiles, along x and along z, a wave crossing the seams | the same height, to the bit; those on a coarser edge exactly in its middle |
| A weir in a channel, a cliff in another | a curtain for each of their 32 faces and no more, from the critical depth over the crest to the water below; none when nothing falls |
| 400 places | at centers the cell's own water, to the bit; between four cells their bilinear water within 0.01 mm; the same from the CPU and through a batch |
| Each heatmap alone | what it names, cell by cell, within the range it gives |
| Arrows, seams and lines | arrows along the water, at its surface; every line view draws; the two sides of each seam differ by 0, to the bit |
| A lake at rest over hills, tiles of several levels | residual 0 and imbalance 0, exactly |
| Everything shown against nothing shown, 90 steps of a river with bodies | the same cells, loads, poses and velocities, to the last bit |
| The switch off | no pass recorded, no buffer, no line, whatever views are asked for |
| A shader of the application reading through the include | tiles, vertices, curtains, heat and lines as the CPU reads the buffers |

The tests were checked by 16 changes to the passes, one at a time (a crack left open, a curtain counted twice, one copy instead
of two...): each fails at least one of them.

### W7 as built (2026-12-20): a valley to play with, and what the water costs

**Built.** `gfx_water_example` (beside the physics sandbox, whose modules it shares): a valley of 192 × 128 m with a river that
runs in from the west, round rocks above and under its surface, under a bridge on piers and through a fence of posts thinner than
a cell, over a weir into a lake; some fifty crates, planks, logs, barrels, balls, rafts and stones that drift, float and sink; a
boat that goes around the lake's far half; a meadow that only a flood reaches. A panel shows the water's figures, switches every
debug view and changes what moves the water while it runs (discharge, crest, roughness, wind, relaxation, form drag, density,
buoyancy, drag, added mass, damping). `--script` plays a fixed sequence and checks it (CTest `WaterExample.{SDL3,GLFW}`, with the
validation layers); launch configurations for Debug and Release. The modules that draw the water (`physics_sandbox.water_renderer`
and its shaders) are an application's: they read what W6 left, through `gfx/physics/water.glsl` (since 2026-12-27 a library of their
own, `gfx::water_renderer`: §F4).

```mermaid
flowchart LR
    subgraph program [gfx_water_example]
        direction TB
        example[water_example: window, panel, script, frames] --> valley[water_scene: ground, obstacles, water, bodies, boat]
        example --> picking[interaction: drag, shoot, spawn, cameras]
        example --> meshes[renderer: solids and lines]
        example --> surface[water_renderer: surface, curtains, heatmaps, GPU lines]
    end
    subgraph library [gfx.physics.gpu_xpbd]
        direction TB
        world[the GPU world] --> water[Water]
    end
    valley --> world
    valley --> water
    water -- render_data, debug_data --> surface
    water -- debug_lines --> meshes
    surface -- the frame's signal --> world
```

**Decisions**:

1. **A workgroup per body** in `water_couple.comp` and `water_pressure.comp` (they were an invocation per body). The first
   measurement of the request's scene gave 3.1 ms a step on the RTX 5060, over the 2 ms asked for; 92 % of it were these two passes,
   each body's hundreds of columns and facets walked one after the other by one invocation. Now the 64 invocations of its workgroup
   share the places looked at around it, its pieces' facets and their columns; each sums its share, the first adds the shares up in
   the order of the invocations: the same bits whoever runs them when. Pressure 2.41 → 0.10 ms, coupling 1.14 → 0.09 ms, the water
   as a whole 3.1 → 0.47 ms a step.
2. **`Water::set_coupling()`**: density, buoyancy, drag, added mass, damping and the layers in the water change while it runs, as the
   regions' parameters and the boundaries did already (the request's "no recompiles for tuning"). The change is taken by the next
   step; what cannot be is refused and changes nothing.
3. **A 26th view, `RIPPLES`** (asked for by the user): a heatmap of how fast the surface rises or falls — what runs into each cell
   and not out of it — and a box around each body in the water, the brighter the faster it moves through the water, with an arrow
   along that motion. Water that rests or only flows is 0; waves are bands that rise before their crest and fall behind it. Its range
   ends at 0.1 m/s (`WATER_RIPPLE_SPEED`), so that a waterfall does not hide the small waves beside it. The example also
   lightens the bodies that stir the water.
4. **The surface is shaded from the simulated slopes only** (the request's "no fake normal maps"). Waves of a centimeter hardly show
   under a smooth sky: *relief of the waves* (`--relief`) shades them steeper than they are, 1 by default; the water stays the same.
5. **The boat is faster than the waves** (8 m/s against √(g h) ≈ 5.4 m/s in 3 m of water). Shallow-water waves all have that
   speed, so something slower makes no wake while it goes straight (the surface only dips around it), and something faster a wedge.
6. **The lake's far half has no bodies but the boat**: wide tiles stay there, split before it and joined behind it.
7. The program's picture waits for the world's step signal, and the world's next step for the picture that reads the copy it is about
   to write (§A9); the world steps on its own thread at 60 Hz as the sandbox's does, or once a frame with `--frames`.
8. Vertical order of the passes: solids first (the water lets the ground through by its depth), then the curtains, the surface, the
   lines (`SceneView::draw_more`, a hook of the sandbox's renderer).
9. **Ripples may fade: `WaterParameters::ripple_reach`** (asked for by the user, who saw them cross the whole lake). The equations have
   no loss but the bed's friction, next to nothing in 3 m of water: a wave crosses the lake for minutes. With a reach, what gathers
   at a cell pushes back, as in a stiff fluid: ν ∇(∇·q), the *divergence damping* of weather models. It takes the waves and leaves
   the currents and the water at rest (∇·q = 0) as they were, to the last bit. ν = α √(g h) Δx with the same α on every level, set so that
   ripples 16 cells long fall to 1/e over the reach: on tiles twice as coarse, waves twice as long fade as fast — what is
   far from everything keeps the long swells only. α is at most 0.1 (above, the shortest waves would grow). 0, the default: nothing fades
   (the acceptance tests compare with solutions that do not either). The valley's lake has 4 m.
10. **Still tiles are not simulated: `WaterDescription::still_speed`** (the user's question: why pay for ripples nobody is near?). A
    cell costs the same whatever its wave: fading alone saves nothing. A tile whose water, and that of the tiles around it, has been
    slower than 1 mm/s for half a second, with no moving body, edit, boundary or changed obstacle in it, leaves the list the
    updates run over, until one of these comes. A wave wakes the tiles around the one it runs in, so it finds them awake. Nothing
    passes the edges between a still tile and another (next to nothing would, and it is left out on both sides: volumes stay
    exact). The three states of a tile that becomes still are made the same, so that no update has to copy it.
    `WaterStatistics::still_tiles` counts them, `TILE_ACTIVITY` draws them gray. 0 m/s: every tile always is simulated.
    What it does not do: a closed lake that something disturbs sloshes from shore to shore (a *seiche*, a wave as long as the
    lake), which neither the bed's friction nor the fading slows down in less than minutes — a real lake's seiches last hours.
    Its tiles rest once that wave is below `still_speed` (a pillar's place in a lake 60 m wide: 5 to 9 mm/s after 30 s; the test
    of what wakes still water rests below 2 cm/s).

```mermaid
stateDiagram-v2
    direction LR
    Calm: calm, still simulated
    Still: still, not simulated
    [*] --> Moving
    Moving --> Calm: under 1 mm/s, nothing else happens in it
    Calm --> Still: half a second, and its neighbors calm as long
    Calm --> Moving: faster, a body, an edit, an obstacle
    Still --> Moving: the same, in it
    Still --> Calm: the same, in a neighbor
```

**Measured** (Release, no validation layers, GPU timestamps; a river 80 × 40 m in 50 finest tiles = 51 200 cells, 50 moving bodies
in it, 300 static colliders, 4 substeps, a minute of simulated time = 3 600 steps):

| | RTX 5060 Laptop | Intel UHD (RaptorLake) |
|---|---|---|
| The water, a step (median; 95 % under) | **0.47 ms** (0.53) | 4.3 ms (5.1) |
| The whole step, the world's rigid bodies included | 1.9 ms (2.6) | 7.9 ms (9.0) |
| With its surface and curtains written | + 0.15 ms | + 1.0 ms |
| With every debug view on | + 0.15 ms | + 0.4 ms |
| Water no boundary explains, after the minute | 0.06 l of 6 448 m³ | 0.03 l |
| Cells that are not numbers, or were drained below nothing | 0 | 0 |

A lake of 256 × 256 m, a second after a crate fell into its middle (`AWideLakeCostsWhatMovesInIt`, ripples fading over 4 m):

| The water, a step | RTX 5060 Laptop | Intel UHD | Tiles simulated |
|---|---|---|---|
| One grid of 25 cm cells (a million), all simulated | 2.29 ms | 25.2 ms | 1 024 of 1 024 |
| The same, still tiles left out | 0.36 ms | 2.4 ms | 26 of 1 024 |
| Tiles of five levels, all simulated | 0.31 ms | 4.1 ms | 52 of 52 |
| The same, still tiles left out | **0.30 ms** | **2.8 ms** | 24 of 52 |

The levels of detail already save most of it; leaving out what is still saves a third more on the Intel GPU and nothing that can be
told on the RTX, whose 0.3 ms are what a step costs at least. It saves nothing in the valley either: its river runs through the lake, at
some centimeters a second.

The request's budget (2 ms on a mid-range GPU) is met four times over on the RTX 5060; the integrated Intel GPU takes twice the
budget and is reported, not held to it (§D17). Where the 0.5 ms go on the RTX: the
bodies' room in the cells 0.14, the pressure they feel 0.10, their coupling 0.09, the update 0.08, the obstacles' open shares 0.05, the
ghosts 0.02, the summaries 0.01 ms (`EachPassIsMeasured` prints them).

In the valley (about 150 tiles, 51 bodies in the water) the script checks: tiles of three levels, 28 split and 6 joined; no cell that
is not a number; 0.04 l of 18 328 m³ unexplained; a crate carried 47 m; a ball half as heavy as water 47 % under it; a stone on
the ground; the meadow's tiles waiting dry, reached 13 s after the flood begins; each of the 26 views drawing something; both sides of
every seam passing the same water, to the bit; nothing shown once the views are off; a surface after every step.

**A dam that breaks** (`ADamThatBreaksFloodsTheDryValleyBelow`, the user's question: does the simulation extend to the spill zone?):
4 m of water behind a dam across a valley 24 m wide, 120 m of dry ground below it, without a tile. The dam's middle breaks into 16
blocks of concrete — its collider goes, theirs come, nothing tells the water. Tiles appear before the flood, the water is
23 m down the valley after 3 s and 52 m after 9 (7 tiles before the break, 28 then), blocks are pushed along, every liter is accounted for. What is fixed is the domain's
rectangle: it is declared wide enough for the flood (16 × 16 km of 25 cm cells at most; dry ground in it costs nothing), and the
pool holds `maximum_tiles`: ground that finds none is a wall, counted in `refused_tiles`. This test found a defect of decision 10: the
ghost rows of a still tile that the domain's edge cuts were counted as water (64 m³); what counts water now asks whether a cell is in
the domain.

The tests were checked by 26 changes to the passes and the library, one at a time (facets skipped, an invocation's share forgotten,
the coupling never taken, ripples through a shore, a wave that does not wake the next tile, a state of a still tile not kept...):
each fails at least one of them (one more is harmless: a tile still after one calm step, its neighbors' half second being asked for
anyway). Seven failed none at first; a test was written for each: `ARaftDroppedFlatStaysFlatInItsPlace` (an invocation's share
of the waves' push forgotten), `StillWaterWakesWhereSomethingChanges` (an obstacle that goes, a body pushed, a split beside a
still tile the edge cuts, the half second) and the frozen waves of `StillWaterIsNotSimulatedUntilSomethingComes` (a state not kept:
only steps that still run updates go through the three states).

**The tuning constants and the acceptance tests.** Everything below is a uniform (a member of a description, changed by an edit) or a
constant of `gfx.physics.enums` that reaches the shaders as a specialization constant or a parameter. The tests use the defaults but
for what the last column names:

| Parameter | Default | In the acceptance tests |
|---|---|---|
| gravity | the world's, 9.81 m/s² | default |
| `WaterDescription::finest_cell_size` | 0.25 m | default (0.5 and 1 m where posts are thinner than a cell) |
| `dry_depth` | 1 mm | default |
| `maximum_speed` | 30 m/s | default |
| CFL number planned / replayed above (`WATER_PLANNED_CFL`, `WATER_MAXIMUM_CFL`) | 0.45 / 0.9 | default |
| `WaterParameters::manning_coefficient` (n) | 0.03 s/m^⅓ | 0 for the dam breaks, the drifting bodies, the weirs, the piers and the fences (their solutions have none); 0.02 the rock and the flood on dry ground; 0.03 rivers on a slope (0.5 %), the flood over a rock |
| `relaxation_time` (τ) | 0.5 s | default; 0.2 s the flow map |
| `ripple_reach` | 0 m (nothing fades) | default; 0.5 to 8 m where the test is about it; 4 m the valley's lake |
| `WaterDescription::still_speed` (`WATER_STILL_SECONDS`) | 1 mm/s (0.5 s) | 0 in the tests of water at rest and of the solutions; default the others |
| `form_drag_coefficient` (C) | 1 | 4 the piers (their head is measured against C); 0 the fences (their gaps alone are) |
| `wind_stress` | none | 50 N/m² in the test of the wind |
| `WaterCoupling::density` (ρ) | 1 000 kg/m³ | default; 2 000 when changed at run time |
| drag coefficients (C_d) | by the shape (sphere 0.47, capsule 0.8, cylinder 0.9, cone 0.6, box 1.05, hull 0.9), × `drag` 1 | default |
| added mass (the share of the water displaced) | by the shape (sphere 0.5, capsule 0.7, cylinder 0.8, cone 0.6, box 0.7, hull 0.65), × `added_mass` 1 | default |
| `damping` | 0.2 of the critical | default |
| `influence_cells` (the radius refined around a body) | 8 finest cells | default |
| `look_ahead`, `coarsen_delay` (the hysteresis) | 0.5 s, 1 s | default; 0 s where tiles must join at once |
| `shoreline_level`, `body_level` | 0 | default; 1 where the test is about them |
| `far_shoreline_level`, `far_body_level` (since 2026-12-26, with viewers) | 1, 2 | default |
| `WaterViewer::radius` (since 2026-12-26) | 12 m | default; 12 m the playground, 0.4 × the camera's distance (12 m at least) the valley |
| `obstacle_clearance` | 0.1 m | default |
| sponges | 0 m | 6 to 10 m at the rivers' outlets, 3 m at the valley's |

**Deviations**: two additions to §B, both the user's: ripples that fade and still tiles. (The valley's scene could not be watched at its real speed while the workstation was locked: its window
then presents four frames a second. The figures above are GPU timestamps and do not depend on it.)

### W8 as built (2026-12-20): the documents

**Built** (no code): the README's section *Water on the GPU* — what a water is, a canal with an inflow, an outlet, a rock and a
floating ball in a program the README's text and a temporary build target share word for word (compiled with `-Werror` and run: 2 061 m³
in 13 tiles, the ball 7 m downstream and half under water), the solver, the levels of detail, still tiles and fading ripples, what
stands in the water, regions and boundaries, the coupling, the render data, the 26 views; a row of the backends' capability table;
a row of the threading table; the water example in *Examples*. The architecture overview's §8.7 *Water* with three diagrams (the
objects, the passes of a step, a frame beside a step); its other diagrams name the water. PERFORMANCE.md §13 *Water on the GPU*: the
request's scene and budget, each pass before and after the workgroups per body, what still tiles save on a lake of 256 m, what moves
the figure. The 56 diagrams of the overview render in Mermaid 10.9.1 and 11.4.1.

**Deviations**: none. Every phase of §B is built; each was committed on `claude/water` and merged into `main` (the user, 2026-12-20).

### Follow-up after W8 (2026-12-20): a third-person playground, a stress test, and the water under 2 ms in it

**Asked** (the user): a demo in launch.json with a third-person character that interacts with the water, throws objects and
shows buoyancy and every other property; performance tests and the code optimized as far as it goes (not at the level of bits); a
stress test in launch.json, profiled, in which the water takes less than 2 ms of the GPU, so that the rest of a frame has its time.

**Built.** `gfx_water_playground` (beside the water example, sharing the sandbox's modules and the water example's renderer; the
water example's panel sections moved into a module both use, `physics_sandbox.water_interface`):

- **A character** (`physics_sandbox.water_character`): a capsule of 1.8 m and 950 kg/m³ (it floats with its head out), rotations
  locked, moved toward the velocity its keys ask for within limits of acceleration; walking, wading (slowed by how deep it stands),
  swimming (up and down on keys, buoyancy doing the rest) and falling, decided from what the water reports of it
  (`Water::bodies()`: the share of it under water, the surface over it). A camera over its shoulder that a ray pulls in before
  walls and that stays above the surface.
- **Things to throw**, eight densities from 60 to 2 600 kg/m³ (beach ball, foam, crate, barrel, log, ice, brick, stone), along a
  ballistic arc to where the camera aims (a click or F); light ones meet air drag (linear damping), so a beach ball does not skip
  across the pond. **A row of eight blocks**, 100 to 1 200 kg/m³, roped to the pond's bed: how deep each floats is its density.
- **Stations**: a reservoir behind a kinematic gate that opens down a spillway (G), a wave machine whose paddle (kinematic) makes waves
  run up a beach (B), a flood of the river (L), the river's discharge, the weir's crest, roughness, wind, ripple reach.
- **A panel**: the water's figures, what it does to the character (share under water, lift against weight, drag, added mass,
  the surface over it), to what was thrown last, the density row, every station, every debug view (V) and the coupling's settings.
- **`--script`**: walks, wades, swims, throws one of each kind, opens the gate, runs the wave machine, shows every view, and checks
  ten things (the motions; swimming with its head out; what was thrown floats as deep as its density says, in the mean of its last
  hundred frames, or sinks; the row; the gate holds then lets the reservoir down the spillway; waves reach the beach; the water kept;
  no cell not a number; the views; a surface after every step). CTest `WaterPlayground.{SDL3,GLFW}` (with the validation layers).
- **`--scene stress`**: the same valley with 300 things afloat, a thing thrown every other step (the oldest removed past 260), four
  wave machines, the gate opening and closing every 12 s, a flood running in, 120 posts in the river and 180 posts and stones in the
  pond: 900 bodies, 530 of them in 88 tiles of the finest level, 330 obstacles. `--profile` records 600 frames after 120 and prints,
  per step, each of the water's passes on the GPU and its planning on the CPU; `--trace` writes them as a Chrome trace; `--budget M`
  makes the exit code 1 when the water's GPU time a step exceeds M ms at the median. CTest `WaterPlayground.Stress` (a few frames).
  Launch configurations: *Water playground (third person)* (Debug), *(Release, no debugger)*, *Water stress test (profiled)* (the
  profile build, `--budget 2`).

**What the stress test cost, and costs** (RTX 5060 Laptop, Release with the profiler, 4 substeps, ms a step; "first round": decisions
1–8, "now": 9–12 too):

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

The slowest twentieth of the steps are those that need two updates a substep (the flood and the gate's water reach 18 m/s: the
CFL number asks for it) and those whose timestamps the frame's rendering stretched. The whole step of the GPU world (6 ms) is the
solver of 900 rigid bodies, not the water.

**Decisions**:

1. **The bodies' pass in two** (`water_body_cells.comp`, then `water_bodies.comp`). A tile of the stress test holds up to 50 pieces
   and only ~47 tiles hold any: a workgroup per tile walked its pieces one after the other (several barriers each) while most of the
   GPU waited. Now a workgroup per entry of the lists — a tile and a piece over it, with the rectangle of the tile's values the piece
   may be over (`GpuBodyEntry`, from its box: a cell more each way, the ghosts that mirror cells of the domain included) — clips the
   piece's columns once into shared memory (1 024 at a time, by rows) and writes each value's share (thickness, and what the water
   takes of the piece's velocity), or −1 where the piece is not over the cell, into `body_cells`; then a workgroup per part of a tile
   sums the shares in the lists' order. A cell's arithmetic is the same in a tile and in its neighbors' ghosts (the same pieces in
   the same order, each share the same function of the cell's place), so the bits are too. (Clipping each column once — each was
   clipped by the four or so cells that see it — alone saved only 6 %: the pass was waiting, not working.)
2. **A tile's values in six parts**, a workgroup each (216 values: one per invocation), in the obstacles' passes and the sums:
   a workgroup per tile walked 1 296 values in six rounds.
3. **The obstacles' boxes in shared memory** (`may_be_beside()`): a cell passes over those far from it without reading their
   records; the tests are those of `beside()`, on the same floats.
4. **A hull's planes read four at a time** in `water_columns.glsl` (each read waited for the clip before it): clipping a part that
   is already empty leaves it empty, so what is found is the same.
5. **The lanes' sums by halves** in `water_couple.comp` and `water_pressure.comp` (the first lane added all 64 in turn): still a fixed
   order, so the bits are the same every time — not those of W7.
6. **The water's static obstacles listed again only when a static collider changed** (their list or signature): a body destroyed
   marked the statics dirty whatever its kind, and the stress test destroys one every few steps (0.72 ms each time).
7. **The tiles visited through a template**, not a `std::function` (whose target, capturing more than a few references, was
   allocated at each of the thousands of visits a step), **as far as the coarsest tile there is needs** (a piece looked 6 m around
   itself, the coarsest level's reach, when every tile was of the finest).
8. **The script's floating measured as a mean** over its last hundred frames: a thing bobs; at one moment a block of ice had only
   5 cm out of the water.
9. **A frame's time broken down** in the playground's panel and summary (`FrameParts`): its own work on the CPU, waiting for the
   display (acquiring an image, presenting it), for the step it draws, for the GPU's frame before last, and its drawing's GPU time
   (`gfx::GpuProfiler`). Asked by the user, who read 266 ms a frame off a picture: a locked workstation paces presentation to about
   four frames a second, and that was 248 ms of waiting for the display; the frame's own work was 0.55 ms, its drawing 4.4 ms of GPU.
10. **The renderer's shore found once a cell** (`water_render.comp`): a vertex's shore looks at the 4 × 4 cells around it, which were
    sixteen lookups a vertex (1 089 vertices a tile); the tile's 36 × 36 cells (its own and two rows of its neighbors') are now
    classified once into shared memory, each by its center, and read from there. 0.15 → 0.07 ms a step.
11. **The open shares' thick obstacles sampled by the whole workgroup** (`water_obstacles.comp`, mode OPEN): a thick obstacle beside
    a cell is sixteen columns clipped against its shape, and only the few invocations whose cells lie beside a rock or a paddle did
    them, one after another, while the rest of their group waited (with one sample instead of sixteen the pass took 0.040 ms
    instead of 0.15). Each cell lists its first four thick obstacles (`THICK_AT_ONCE`); the 256 invocations take sixteen obstacles'
    samples at a time, and each sum is taken in the samples' order. A cell's share is now the product of its thin obstacles', then
    of those past its first four thick ones, then of those four: another order than before, but the same in a tile and in its
    neighbors' ghosts (the same obstacles, in the lists' order). 0.15 → 0.06 ms a step.
12. **The bodies' two passes timed apart** (`water_body_cells`, `water_bodies`): the shares of the cells are two thirds of it.

**Measured, not kept**: the look around a body walked four steps of all its walks at once (no change: the walks are short); a hull's
four reaches in one pass over its vertices (no change); the look around split from the coupling into a pass of its own, on the
guess that the coupling's registers let few bodies run at once (the two passes took what the one did: 0.233 + 0.120 ms; the new
pass's footprint alone was 0.155 ms). Every pass of a workgroup per body starts with a chain of reads that depend on each other —
the shape tables, the body's record, its pieces, their shapes — about 0.04 ms a dispatch for 530 bodies: those passes are bound by
the memory's latency, not by their work, and a pass more is a chain more.

**Not done** (measured, left): a body's pieces are listed again when any body comes or goes (0.1 ms, every other step in the
stress test). What would go further is structural: fewer passes of a workgroup per body in a substep (the coupling, the shares of
the cells and the pressure each start with the same chain of dependent reads; the sums between them need every body's shares, so
merging them means a body's workgroup writing its own cells' shares), or the coupling taken less often than every substep (a
change of the model).

### Follow-up after W8 (2026-12-26): the water around the player, finer than the simulation

Asked by the user: "near player interactions [are] less visual than they should [be] ... I would prefer to have a highly tessellated
render grid only near the player ... from either the fixed calculation size grid and a tessellation for visual only, or just
tessellate near the player for both calculation and graphics ... test both approaches, profile them". Both are in the water
playground, on the same drawing, chosen with `--near`:

| `--near` | the simulation | what is drawn around the player |
|---|---|---|
| `off` | cells of 25 cm near the player, larger with the distance (decision 6) | its mesh, as W7 drew it |
| `shading` | the same | its mesh in the near water's look (what the look alone gives and costs) |
| **`visual`** (the default): approach A | **the same** | **a tessellated window of 16 m with ripples of its own** |
| `simulated`: approach B | cells halved N times within a few meters of the player (`--refined`, default 2: 6.25 cm) | the window, over those cells (`--ripples on` adds its ripples) |

```mermaid
flowchart TB
    subgraph step ["the world's step"]
        water["the water's tiles: a quadtree<br/>around the player (approach B:<br/>finer near them)"]
    end
    subgraph before ["before the scene's pass"]
        base["the surface from above,<br/>a texel per cell's corner"]
        extend["carried on under<br/>the ground beside it"]
        ripples["ripples of the window<br/>(bodies press, waves run)"]
        surface["heights and slopes,<br/>a texel per 3 cm"]
        light["caustics"]
        wind["the wind's waves"]
    end
    subgraph scene ["the scene"]
        solids["solids, 4x MSAA"] --> behind["their color and depth, read"]
        behind --> window["the window, tessellated"]
        behind --> far["the other tiles"]
        window --> spray["spray"]
    end
    water --> base --> extend --> surface
    extend --> ripples --> surface
    surface --> light --> window
    surface --> window
    wind --> window
    wind --> far
```

**Decisions** (then `examples/physics_sandbox/near_water.cppm` and its shaders `near_*`, now `gfx::water_renderer`, §F4; the simulation gained
only `Water::set_viewers()`):

1. **The window** follows a place a little ahead of the player by whole steps of a cell, so that its texels and the simulation's corners
   stay on the same places of the world and nothing swims. Its last 2 m go over into the far mesh: at its edge the surface is
   the simulation's, straight between corners, shore included, and the far mesh leaves the window's inside out: no crack, no step.
2. **The simulation's surface is smoothed, not only cut finer**: a cubic B-spline through the cells' corners. Triangles alone, however small,
   show the 25 cm facets again in every reflection. Under the ground beside the water the surface goes on (`near_extend.comp`), so the
   shore is where the drawn ground cuts it, at the texels' size, not a staircase of cells.
3. **The GPU cuts the mesh** (tessellation shaders on patches of 1 m): an edge as many times as it is long on the screen
   (`triangle_pixels`), and at least by its distance to the player whatever the camera shows (`sides_a_meter`: 16 edges a meter beside them, half as
   many each time the distance doubles, never larger than the simulation's 25 cm; 32 drew 12 % slower on the software driver, 16 no slower than none), never finer than the texels; an edge's cut depends on the edge alone, so its two patches agree; patches off the screen
   are dropped. The slopes that shade come from the texels, so the triangles only carry the outline and the parallax: 10 pixels an
   edge look as 6 do (0.8 % of the pixels differ by more than 8 of 255) and draw 19 % faster on the software driver.
4. **Ripples of its own** (approach A's motion). Shallow water has one speed for every wave, `sqrt(g h)`: a body running through it leaves a
   front, not a wake, and 25 cm cells hold no wave shorter than about a meter. The window has a second simulation, of what is missing: waves of
   deep water, `w^2 = g k`, on its 512 × 512 texels (after Tessendorf's interactive waves), whose `|k|` is a kernel of 9 × 9 texels fitted
   over the whole band the texels hold — never negative, at most 3.72 / texel, so a step of 1/60 s stays below the explicit step's limit (`w dt`
   = 0.57 of 2). The bodies press on it by their own shapes (spheres, capsules, boxes, hulls... four places a texel) and drag it down as they
   plunge; it is carried by the simulated current, slower over a shallow bed, faded within 2 m of the edge. **It is only seen**: the bodies
   float on the physics' water, whose bits do not change.
5. **What is seen**: refraction by the waves' slopes, of the solids already drawn (the scene's pass is cut in two: `SceneView::draw_over`), taken
   back where it would show what stands in front; absorption by the way through the water; the light the waves gather on the bed (a grid of
   the window's surface refracted onto it and added up); solids mirrored along the reflected ray on the screen, else a procedural sky with
   clouds; the wind's waves on a repeating tile, whose steepness too small to see widens the sun's glitter instead of flickering; foam where the water falls,
   runs up a shore or is stirred, in bubbles' threads that the current carries; drops thrown up by what falls in, flying by their age alone.
6. **The simulation's cells grow with the distance to the player** (asked by the user, who saw the whole pond at 25 cm in the pictures of the mesh:
   "very dense near the player and lower resolution distan[t] from it ... Do all simulations work like that? It should"). W3's tree asked *what
   happens* — shorelines and bodies had the finest cells however far —, so a scene full of shores and floating things was fine everywhere (the
   playground: 81 tiles, all of level 0). `Water::set_viewers()` adds *from where it is seen*: a `WaterViewer` {position, radius, level} gives the
   water within its radius cells of its level, and a level more each time the distance doubles; the nearest of several counts. What W3
   refined still asks, but no more than the distance allows: far shorelines, weirs and obstacles up to `far_shoreline_level` (1: a river needs a few
   cells across), what surrounds far bodies up to `far_body_level` (2); a region's own level stays. A tile's level comes from its nearest
   point, so four tiles are joined exactly when the one they become may stay. Without viewers nothing changed, to the bit.
   All waters here name one now: the playground and its stress test the character, the valley where the camera looks (a radius that grows as it
   backs away). The playground went from 81 tiles to 39. **Approach B** is the same call: a viewer of finer cells
   (`--refined`), beside the 25 cm ones. Finer cells take more than their number: every update is as short as the finest cell asks.
   A shore whose tiles are joined moves its water by centimeters (its ground is averaged over larger cells); the water is kept to rounding.
   **What falls in far away is still felt here** (asked by the user). The large cells are the same simulation: the wave runs through them at
   `sqrt(g h)` whatever their size, and what leaves one level enters the next. But a cell holds no wave shorter than about four of it, so a
   far splash arrives when it should, smoother and lower. Measured 60 m away in 2 m of water, a block of 2 m falling 1.5 m: a crest of 23.5 mm through 25 cm
   cells everywhere; 10.8 mm through cells that grow with the distance; 13.2 mm once the block lands in the finest cells, 0.2 s from the moment of
   the first. Hence one more rule: **a body that plunges** (`WATER_PLUNGE_SPEED`, 1.5 m/s up or down) has the finest cells around it however far, for as long as it
   falls and `coarsen_delay` after; what floats or drifts there does not. What is still lost is lost on the way, in cells of 50 cm: a larger
   `WaterViewer::radius` keeps more of it. The window's
   own ripples (approach A) start only from what moves inside the window.
7. **The mesh can be seen** (asked by the user: `NearWaterSettings::mesh`, key M, `--mesh`): the same patches, cut by the same shaders, once more as lines
   (`near_mesh_window.frag`), patches' borders white; the simulation's triangles beside them
   (`near_mesh_far.frag`), or everywhere; both on one scale of colors by their size (`near_mesh_color.glsl`: gray 2 m, violet, blue, cyan 25 cm, green,
   yellow, red 3 cm). `--shot overview` shows the whole tree from high up. `hold_cutting` (key T) keeps the view the patches are cut and dropped for while the camera
   goes elsewhere: what is missing behind the held camera is what the GPU never draws. The debug launch configuration starts with it.
8. **One step a frame is compared**, water and drawing together: approach B moves the cost from the drawing to the physics.

The figures, the pictures' verdict and what remains to be measured on the RTX 5060 are in [PERFORMANCE.md §13.2](PERFORMANCE.md).


## F. The water as a library of its own (2026-12-27)

User, 2026-12-26: the water should run with whatever backend an application uses; no Direct3D or Metal backend now; separate
the simulation from GPU XPBD, and the drawing from both, in libraries of their own.

What tied it to GPU XPBD was where its code lived, not what it computes: 11 of its 14 passes never read a body, and it names
no graphics backend (it is written against `gfx`'s interfaces). The seam between the world and the water existed already
(`WaterSurroundings` and the calls around a step); this work makes it the public border between two libraries.

### F1. The libraries

```mermaid
flowchart TB
    graphics["gfx::graphics<br/>any backend of gfx"]
    components["gfx::physics_components<br/>shapes, layers, worlds' interface: no backend"]
    common["gfx::physics_gpu_common<br/>GPU arrays, passes, pipelines, the shape table"]
    water["gfx::water<br/>the simulation"]
    drawing["gfx::water_renderer<br/>its drawing"]
    xpbd["gfx::physics_gpu_xpbd<br/>the GPU physics backend"]
    graphics --> common
    components --> common
    common --> water
    common --> xpbd
    water --> xpbd
    water --> drawing
```

| Library | Module | What it holds |
|---|---|---|
| `gfx::physics_gpu_common` | `gfx.physics.gpu_common` | What both used from the backend's internals: `GpuArray`, `HostBuffer`, `PassTimer`, `make_pipeline()`, `GpuPipelineLibrary`, the barriers, and `GpuShapeTable` (taken out of `GpuNarrowPhase`), with their GLSL |
| `gfx::water` | `gfx.water` (+ `.enums`, `.handles`, `.errors`) | `Water` and its descriptions, `WaterSolver` (what steps a water: the former `GpuWater`), `WaterSimulation` (steps waters without a physics world), `bake_bathymetry()`, `gfx/water/water.glsl` |
| `gfx::water_renderer` | `gfx.water.renderer` | Drawing what a water shows: `WaterRenderer` (as it is), `NearWater` (finely around a player) |
| `gfx::physics_gpu_xpbd` | `gfx.physics.gpu_xpbd` | Unchanged for applications but for the names: `create_water(world, description)` makes a `water::Water` moving inside the world's steps |

`gfx::water` must not depend on a physics backend, on the platform, the UI or the camera: checked at configure time
(`gfx_require_decoupled()`) and by a scan of its imports.

### F2. Decisions

1. **It keeps using the physics library's shapes, layers and body handles** (`gfx::physics_components`), which belong to no
   backend: obstacles and floating bodies are described by the same `Shape`s everywhere, and `bake_bathymetry()` takes any
   `PhysicsWorld`.
2. **The bodies reach the GPU passes as `WaterBodyArrays`**: the bindless indices of nine arrays (centers with inverse masses,
   orientations, velocities, inverse inertias, forces, torques, and the two the water writes), the gravity and the substep.
   Before, three passes read them out of GPU XPBD's own step parameters. Whoever steps a water gives them; none: no body.
3. **`WaterSolver` is public**, for whoever steps waters: a physics backend, `WaterSimulation`, an engine of the application.
   Applications use `Water`.
4. **`WaterSimulation`** runs waters on a device's queue with no physics world: obstacles are added, moved and removed as
   shapes; `step(seconds)` records, submits, waits, and runs a step again when its water got too fast, as a world does.
   A water stepped by it and by a GPU world that holds nothing else is the same to the last bit (a test). An obstacle that moves
   tells where it is heading (its velocity, given or taken from its last move), as a world's kinematic bodies do: the cells ahead of
   it are fine before it gets there. The comparison with a world found that this was missing.
5. **Errors are `WaterError`s** (`[gfx::water::SIMULATION] Water::fill: ...`), no longer `PhysicsError`s of GPU XPBD; both are
   `gfx::Error`s. A device that lacks something still gives a `BackendCapabilityError`.
6. **No bit of the simulation changes**: hashes of every cell, body and figure of four scenes on both GPUs are compared before
   and after, besides the existing tests.
7. **Not in this work**: bodies of Box3D and the reference backend floating (their forces would have to come back to the
   CPU each step). `WaterBodyArrays` is what that would build on.

### F3. The first step as built: the simulation

- `gfx::physics_gpu_common` (source/physics/gpu_common), `gfx::water` (source/water), option `GFX_BUILD_WATER` (ON; always built with
  the GPU backend). The names of what moved: `physics::Water...` and `physics::gpu_xpbd::Water...` → `water::Water...`,
  `gpu_xpbd::bake_bathymetry()` → `water::bake_bathymetry()`, `physics::WATER_...` → `water::WATER_...`,
  `gfx/physics/water.glsl` → `gfx/water/water.glsl`, `GFX_PHYSICS_SHADER_INCLUDE_DIRECTORY` →
  `GFX_WATER_SHADER_INCLUDE_DIRECTORY`. `gpu_xpbd::create_water()` keeps its place, and `import gfx.physics.gpu_xpbd;` still
  brings the water's names (in `gfx::water`).
- **The same bits**: a program hashed every cell, body, figure, debug line and sample of four scenes (a valley with every kind of
  region, boundary and view; obstacles that stand and move; twelve bodies; two waters in a world) before and after, on the RTX 5060 and
  the Intel UHD: equal. The 163 tests of the water pass before and after.
- **Tests**: `gfx_water_tests` links no physics backend (rest to the last bit, a dam run again when it outran its updates and twice
  the same, obstacles added, moved, removed and filtered by layers, the cells ahead of a ship, several waters, what a water shows read
  by another queue between two steps, a device with a graphics queue only, refusals); `GpuXpbdWaterSimulationTest` compares the two ways
  of stepping; `WaterDecoupling.SourcesImportNoPhysicsBackend`.

### F4. The second step as built: the drawing

What drew the water was the examples' own (`physics_sandbox.water_renderer`, `physics_sandbox.near_water` and 26 shaders in
examples/physics_sandbox): an application that wanted it had to copy it, and the finer half read the sandbox's `Scene`. It is
`gfx::water_renderer` now (source/water/renderer, module `gfx.water.renderer`, built with `gfx::water`).

```mermaid
flowchart LR
    subgraph application [the application]
        bodies["what moves around the player:<br/>names, places, shapes"]
        solids["its finished solids:<br/>color and depth"]
        pass["its pass"]
    end
    subgraph simulation ["gfx::water"]
        shown["render_data(), debug_data(),<br/>bodies()"]
    end
    subgraph drawing ["gfx::water_renderer"]
        surface["WaterRenderer<br/>surface, curtains, heatmap, lines"]
        near["NearWater<br/>window, ripples, caustics, spray, sky"]
    end
    shown --> surface
    shown --> near
    bodies --> near
    solids --> near
    surface --> pass
    near --> pass
```

1. **The simulation does not know of it.** `gfx::water` neither links nor imports it (`WaterDecoupling.SourcesImportNoPhysicsBackend`
   refuses the import); it reads what any renderer may read (`gfx/water/water.glsl`).
2. **No scene.** `NearWater` used the sandbox's scene for two things: what moves around the player, and the solids' pictures. It takes
   both as plain values: `NearWaterBody` (a name that stays the same from frame to frame, a place, shapes) in
   `NearWaterView::around`, and `NearWaterBehind` (two sampled images). A name is a body of a physics world or an obstacle of a
   `WaterSimulation`: the ripples need no physics world.
3. **What the shaders and the C++ share by number** (the heatmap's palettes, the form of a body on the ripples) and the mesh shown
   as lines are enumerations of `gfx.water.enums`: `WaterHeatColors`, `NearWaterBodyForm`, `NearWaterMesh` (was `NearMesh`).
4. **It is no part of the renderer** (`gfx::renderer`): it records into the pass it is given, of any program of the graphics library. The
   renderer's bridge (docs/render-design.md, R13) can build on it.
5. **The same pictures**: nine fixed scenes of the two water examples drawn by the programs before and after, two or three times each.
   Three are the same to the last bit (every debug view, the river with cells refined around the player, the water example on the Intel
   UHD). The six others are not the same twice before the move either: two runs before it differ in 0.002 to 0.028 % of their values, a
   run before and one after it in 0.003 to 0.033 %, by 44 of 255 at most in both. Where that comes from was not looked into: it is older
   than this work, and the library's own pictures are the same each time.
6. **Tests**: `gfx_water_renderer_tests` draws offscreen on every GPU with the validation layers, with no window, physics world or scene
   renderer: the surface where the water is and nowhere else, a heatmap and arrows over it, water that falls over a drop, the water around a
   player with and without a body that moves in it, known from one frame to the next by its name, the same picture twice; a device
   without tessellation shaders is refused by name. Six mistakes put in on purpose are all caught.
   `WaterDecoupling.DrawingImportsOnlyTheWaterAndGraphics`.

## G. Bodies of any physics world in the water (2026-12-27)

§F left this out: what floats, drifts and pushes the water back existed in GPU XPBD worlds only, whose bodies are GPU arrays the
water's passes read and write. Box3D, the reference backend and an application's own engine have their bodies on the CPU. User,
2026-12-27: "make an interface of sorts or add to the already existing systems to make objects floatable in any physics engine
backends. Then, whenever an engine is used as backend for physics, it is forced to implement flotability."

### G1. The choices

**1. Must every physics backend make its bodies float?** Recommended and taken: **yes, by the physics library's own interface**.

| | A bridge alone | A contract of `PhysicsWorld` (taken) |
|---|---|---|
| Who knows the bodies | The application registers each one: a `PhysicsWorld` does not list its bodies | The world gives them all |
| When it runs | Between steps, on the application's thread; forgotten once, nothing floats | Inside the step, on the stepping thread (the world's own with `asynchronous_stepping`) |
| A backend without it | Compiles, and nothing says so | Does not compile (`PhysicsWorld::add_fluid()` is pure virtual) |
| What a backend writes | Nothing | Nothing when it is built on `SteppedWorld`: a fluid's forces are edits, and `apply()` is already pure virtual |

`physics::Fluid` is what acts on the bodies inside the steps: a water here, wind or a gas elsewhere. The physics library knows no water
(`gfx::water` depends on it, not the other way round). The precedent is the soft bodies, which `SteppedWorld` steps for every
backend that has none. The conformance suite runs every backend with a fluid that needs no GPU, so a backend that ignores
its forces fails.

**2. GPU XPBD** keeps its own way (recommended: its water runs inside its substeps, on its arrays, and not a bit of it may
change). What steps waters is an interface, `water::WaterHost` {`create_water()`, `step_signal()`, `wait_before_next_step()`}: a
`WaterSimulation` and a GPU world are ones. `WorldWaters` takes any world: it uses the world's own host when there is one, else adds a
fluid to it. The application writes the same lines for every backend.

**3. Where the bridge lives.** Recommended: **its own target, `gfx::water_physics`** (module `gfx.water.physics`), as
`gfx::animation_physics` and `gfx::assets_physics` are. It would link nothing `gfx::water` does not already, but it needs the world
framework (`gfx.physics.world`), which the simulation does not import, and the check of the simulation's imports stays as strict.

**4. The bodies of a `WaterSimulation`.** `add_body()` takes convex shapes placed on the body, `MassProperties`, the gravity's scale, the
locked axes and a state, and gives a `WaterBodyHandle`; `move_body()` says before a step where it is, how it moves and what else acts
on it; after the step `body_load()` gives the force and torque to apply to it during the engine's step of the same length. A body nobody moves
goes on as the water carried it (`body_state()`): debris that touches nothing needs no engine.

**5. Waiting for the result, or a step late.** Recommended: **wait**.

- A step late, the water's push is that of the place a body has left. A float bobs at ω with a share ζ of the critical damping; a
  delay of Δt takes about ω²Δt/2 from its damping rate ζω, so it swings up once ωΔt > 2ζ. With ζ = 0.2 and 60 steps a second that
  is above 24 rad/s: a ball of 40 cm of a tenth of the water's density.
- `WaterSimulation::step()` waits for the GPU anyway: a step whose water got too fast is run again.
- The wait is in the world's step. With `asynchronous_stepping` it is on the world's thread, and no frame waits.
- Not built: a late mode for engines that cannot wait. It would have to hand over the push's derivatives, for the engine to add them
  implicitly.

**6. The stiff parts.** Waiting is not enough: a force found at the step's start and held for a whole step makes a light body leap out of
the water. A GPU world finds it again in each substep. So the simulation moves the bodies too: after each substep's coupling a small
pass (`water_carry.comp`) advances them by gravity, the water's force and what else acts on them, as a free body, and adds up
force × time. What the engine is given is the mean over the step, so a body that touches nothing ends the engine's step with the
velocity the substeps gave it. Buoyancy, drag and added mass are then as stable as in a GPU world. The engine alone decides where the
body is: the next step starts from its state.

**7. Contacts and joints.** The water that moves with a body (added mass) slows its answer to every force, those of its contacts and joints
too, and the engine finds these after the water. Recommended: **the engine moves that water**. For the step a body is heavier by it
(its inertia in proportion), its extra weight taken off again; the water gives its lift and drag alone. The contact solver then
knows what it pushes. A body that touches nothing moves as it would otherwise, whatever the added mass: with r the added mass over the body's
own, F the water's force and F₀ the rest, (F + F₀) / (m (1 + r)) either way. It takes no line of a backend: a mass is an edit, too, and
the body's record is put back when the step is over, so the application never sees it.

The water still has to know roughly what else pushes the body, to carry it through the substeps: two steps in a row tell it,
m (v₁ − v₀)/Δt less what was applied. An impact lasts one step and must not push again in the next: only what both of the last two
steps had counts (component by component, the smaller one when their signs agree, else none).

### G2. A step

```mermaid
sequenceDiagram
    participant app as the application
    participant world as SteppedWorld, any backend
    participant fluid as WorldWaters' fluid
    participant sim as WaterSimulation
    participant gpu as the GPU
    participant engine as the backend (CPU)
    app->>world: step()
    world->>world: the edits, applied to the records
    world->>fluid: act(bodies, colliders, gravity)
    fluid->>sim: move_body(), move_obstacle(), step()
    sim->>gpu: each substep: couple, move the water, carry the bodies
    gpu-->>sim: force x time of each body
    sim-->>fluid: body_load()
    fluid-->>world: forces, torques, added masses, wakes
    world->>engine: apply(the edits, then these: heavier bodies)
    world->>engine: simulate()
    world->>world: what contacts did, the bodies' own masses again
```

### G3. The names

| Where | What |
|---|---|
| `gfx.physics.interface` | `Fluid`, `FluidStep`, `FluidBody`, `FluidCollider`, `FluidLoad`, `PhysicsWorld::add_fluid()` |
| `gfx.water` | `WaterHost`, `WaterBodyHandle`, `WaterBodyPart`, `WaterBodyDescription`, `WaterBodyMotion`, `WaterBodyLoad`, `WaterSimulation::add_body()` ... |
| `gfx.water.physics` (`gfx::water_physics`) | `WorldWaters` |

A world holds a fluid weakly: it acts until its owner lets it go, and the bodies asleep then wake.

### G4. As built (2026-12-27)

Every choice of G1 as recommended, the seventh after a first version that was wrong. What building it showed:

1. **No line in any backend.** The loads are the application's own kinds of edits, so Box3D, the reference and the GPU backend apply
   them as they were. An application's backend built on `SteppedWorld` floats without knowing of it; one that implements `PhysicsWorld`
   whole must write `add_fluid()` to compile.
2. **A GPU world takes fluids too** (the framework does it for all). `WorldWaters` does not use that: a GPU world's own waters are the
   better ones.
3. **A fluid that fails stops its step before the backend hears of it**, and the step's edits wait for the next one. The first version
   gave them to the backend and then failed; the conformance suite showed the GPU backend losing them (physics-design.md §B).
4. **A body that wakes is pushed in the same step.** The water finds a wake when it plans the step, before its passes are recorded, so the
   body moves in them: it does not fall for a step first. A body put asleep into water wakes once, two steps later: nothing is known
   yet of the water it slept in.
5. **Bodies in no water move too**: the pass moves every awake body of a simulation, so a simulation with bodies and no water is a free
   fall. `WorldWaters` skips the step when no water is there.
6. **The world's gravity may point anywhere**: the simulation knows how much of it pulls down, `WorldWaters` gives the rest as forces.
7. **The added mass belongs in the engine.** The first version gave its reaction as a force, from what the contacts did in the step
   before. A raft of 600 kg with 400 kg on it was right; one of foam, 100 kg, with 1 000 kg on it bobbed ever higher: each step took over
   (1 − a) m_load / (m_raft + m_load) of the acceleration of the last, a = m / (m + m_added), so the raft answered its lift some
   80 ms late, which its bobbing (4.6 rad/s) survives only with a damping ratio above about 0.2: all that the water gives it. Now it rests at 1.100 m³ of 1.1, and
   one of 40 kg under 1 500 kg does too.
8. **`move_obstacle()` and the bodies are found by their handles' slots** now, not by a search: a world of thousands of rocks tells its
   waters of all of them.

What it does, on each GPU, in the same scenes as the GPU backend's own water (`WaterPhysicsTest`, RTX 5060; the Intel GPU gives the
same digits but the last):

| | Known | Box3D | Reference | GPU XPBD |
|---|---|---|---|---|
| Draught of a ball of 1 m across, 100 kg/m³ | 0.1958 m | 0.1959 | 0.1959 | 0.1959 |
| 500 kg/m³ | 0.5000 m | 0.5002 | 0.5002 | 0.5002 |
| 900 kg/m³ | 0.8042 m | 0.8045 | 0.8045 | 0.8045 |
| A crate let go at rest in a river of 1.5 m/s, after 17 s | 1.5 m/s | 1.445 | 1.445 | 1.445 |
| A boat stopping: what it lost and what the water gained, kg m/s | equal | 2274.8, 2273.9 | 2274.8, 2273.9 | 2274.7, 2273.9 |
| Its waves rock a ball 8 m aside by | | 3.6 cm | 3.6 cm | 3.6 cm |
| A raft of 600 kg with 400 kg on it displaces | 1 m³ | 1.0005 | 1.0003 | 1.0004 (was 1.878) |
| One of foam, 100 kg, with 1 000 kg on it | 1.1 m³ | 1.1006 | 1.1006 | 1.1007 (its load fell off) |
| Foam 2 cm thick, put on the water, rises to | | 1.8 cm | 1.8 cm | 1.8 cm |

**The GPU backend's loaded rafts lay too deep** when this was built; G5 is their cure, and the table has the figures after it.

What it costs (Release, a lake of 128 m, bodies spread over it, 4 substeps, median of 3 s; `StepPhase::WATER` is the time inside
the step, waiting included):

| Bodies in the water, tiles | GPU of the water, RTX 5060 | Step, Box3D | Step, reference | Step, GPU XPBD | GPU of the water, Intel | Step, Box3D |
|---|---|---|---|---|---|---|
| 0, 1 | 0.01 ms | 0.08 | 0.07 | 0.12 | 0.02–0.05 ms | 0.20 |
| 50, 136 | 0.40 ms | 0.65 | 0.75 | 0.95 | 4.05 ms | 4.5 |
| 500, 172 | 0.71 ms | 1.5 | 1.5 | 1.5 | 10.7 ms | 12–13 |
| 2 000, 172 | 1.72 ms | 3.6 | 4.5 | 3.3 | 34.0 ms | 36–41 |

Getting the bodies to the GPU and back, and waiting, costs the step 0.2 to 1.4 ms on the RTX 5060 besides the GPU's own time (making the bodies heavier
for the engine: nothing one can measure); a GPU world's water
takes the same GPU time as these. Bodies are what costs here: they keep the tiles at the finest cells and each has its own passes.

GPU XPBD worlds give **the same bits as before** this work (G5 then changed those of bodies that touch something in the water): the tiles, bodies, figures and views of four scenes (a valley, obstacles, bodies on fine
and on coarse levels) hashed by the program of §F's split, before and after, on both GPUs. Its tests did not change.

Tests: `FluidConformanceTest` (8 scenarios on every backend and GPU configuration, with fluids that compute on the CPU: the contract
alone), `WaterFloatingTest` (7 on each GPU: the simulation's bodies without a physics world), `gfx_water_physics_tests`
(`WaterPhysicsTest`, `WaterFluidTest`: the figures above and how a ball let go under water starts to rise, on Box3D, the reference and the GPU backend, on each GPU), and the renderer's
(a body no physics world knows makes ripples and drops too). Twenty-one changes that each break one line of this work (contacts not told, an impact
told, loads of the last substep only, locks forgotten, the added mass kept from the world…) are each caught by at least one of them.

### G5. The GPU backend's loaded rafts (2026-12-27)

In a GPU world a raft of 600 kg with 400 kg on it lay 22 cm too deep, still, on both GPUs; one of foam lost its load altogether.
**Cause**: `water_couple` slows what it knows of (gravity, the application's forces, its own) for the water that moves with the body and
gives the rest as a force on the body's bare mass. The contact and joint solver comes after it and knew that bare mass only: a load
pushed 600 kg down where it should have pushed 600 kg and some 700 kg of water with them, so each substep the load won a little.

**Cure**: the solver takes a body in water as heavier by that water, as the CPU backends do since item 7 above. `load_body()` in
`solver.glsl`, which every pass of the solver reads its bodies through, multiplies the inverse mass and the inverse inertia by
1 / (1 + m_added / m) (`water_answers`, a float per body, 1 outside the water). Nothing else changes: the integration keeps the bare mass,
because the force it gets was made for that. The mass is the one the last step read back, summed over the world's waters, and stays the same
through a step: the first step of a body in the water still solves with the bare mass, and a body that sleeps keeps its figure (the
water finds what it does to sleepers, too).

| On the RTX 5060 (the Intel GPU: within 0.0005 of these) | Known | Before | Before, Jacobi | After | After, Jacobi |
|---|---|---|---|---|---|
| The raft of 600 kg with 400 kg displaces | 1 m³ | 1.8781 | 1.8748 | 1.0004 | 1.0004 |
| One of foam, 100 kg, with 1 000 kg | 1.1 m³ | 0.100, its load sunk | 0.100, its load sunk | 1.1007 | 1.1007 |
| A buoy of 50 kg with 261 kg of iron on a rod below it | 0.2779 m³ | 0.5 (all of it under) | 0.5 | 0.2779 | 0.2780 |
| The slope of the first raft, its load 25 cm from the middle | 0.0970 | 0.391 | 0.391 | 0.0970 | 0.0970 |

**Bits.** Unchanged, by hashes of the bodies after 180 steps on both GPUs and in both solver modes: worlds without water; bodies out of the
water, in a world that has one, even beside loaded rafts; bodies that float free. **Changed**: bodies in the water that touch something or
are held by a joint, and through the waves they make, what else floats in the same water.

**Cost**: none one can measure. The playground's stress test (900 bodies, about 540 in the water, 1 000 steps, Release, RTX 5060, six runs each,
in turn): the water 1.02 ms a step before, 1.00 after (medians of the runs'), whole steps 4.81 and 4.84. On the Intel GPU the water took 10.3 to 10.4 ms
in two runs each; its whole steps swing between 15 and 25 ms from run to run, before and after.

Tests: `WaterPhysicsTest.RaftsCarryTheirLoadsAsDeepAsArchimedesSays` runs in GPU worlds, too, in both solver modes;
`ABuoyHoldsWhatHangsUnderIt` (a joint's pull, and a second water in the world) and `ALoadBesideTheMiddleTiltsItsRaft` (the slope from statics, for the
inertia) are new, on every backend. Without the cure all three fail on both GPUs; at least one of them does with only the mass, only the
inertia or only the world's first water taken into account. No other test had to change.
