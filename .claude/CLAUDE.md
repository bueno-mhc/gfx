# gfx — project memory

> **Autonomous task COMPLETE (2026-10-15): Vulkan backend + SPIR-V infrastructure.** What was built,
> the decisions taken without the user, deviations and test results are in
> [vulkan-backend-report.md](vulkan-backend-report.md); the plan with its log is
> [vulkan-backend-plan.md](vulkan-backend-plan.md). **User validation (2026-10-15):** every decision
> accepted as recommended; the shared-hardware-queue limitation to be documented and detected
> (done: `Queue::submit`/`bind_sparse` throw); defect 7 got its detector. Committed by the user (e839407).

> **Autonomous task IN PROGRESS (2026-12-23): render graph + PBR renderer.** User prompt of 2026-12-23: do not wait; state
> options, take the recommendation, record it; after each phase commit on branch `claude/render` (worktree
> `.claude/worktrees/render`, made because the main checkout holds a foreign uncommitted GPU XPBD experiment) and fast-forward
> local `main` (`git merge --ff-only claude/render` in the main checkout), then go on; never push unless the workspace is
> temporary; never weaken a test; stop only for destructive/irreversible actions, money, non-permissive licenses or missing
> toolchain/GPU. Resumable log: [docs/render-design.md](../docs/render-design.md) §E (one "as built" section per phase, R0–R14 in
> §B). Worktree build trees are configured by the session scratchpad's `configure_render.py debug|release` (main checkout's
> `_deps` sources + the nlohmann header copied). Phases done: R0 + R1 (f5b8413), R2 (0d94e7b), R3 (a0ca007), R4 (2959d42), R5 (48d76b3), R6 (525bab6), R7 (R7a e46d59b, R7b 0766390), R8 (R8a 0e3df62, R8b–d a189fa6), R9 (R9a–b checkpoint 1696d8f, R9c e2301af), R10a (GTAO + screen-space reflections, ff58426), R10b (the tracer: software BVHs + ray queries, 389773c), R10c (ray-traced shadows, ambient occlusion, reflections, da45dfd), R10d (DDGI probe volumes + reference path tracer, be110b8), R11a (jitter, motion vectors, TAA + upscaling, per-view dynamic resolution, 1aada18), R11b (automatic exposure, bloom, grading LUTs, tonemappers, lens effects, HDR10/scRGB outputs, 2f27581), R11c (depth of field, motion blur, a5dc74b), R12a (transparency by depth peeling, c50ae09), R12b1 (extended materials: clearcoat, sheen, anisotropy, iridescence, specular textures; 38294ab), R12b2 (transmission, volume, dispersion). **User 2026-12-24: after R3, continue to the next phases without
> stopping** (an earlier "wait at R4" was withdrawn). **User 2026-12-25**: after R5, pictures of every render pass and effect built so far,
> with what is and is not on the render graph (sent as an HTML gallery made by the scratchpad's make_gallery.py), then go on. Next: R12c (particles, decals), R12d (volumetrics); R13 is built on the water libraries (user, 2026-12-26): the simulation `gfx::water` (b9576a1) and its drawing `gfx::water_renderer` (module gfx.water.renderer, source/water/renderer: WaterRenderer, NearWater; cdb3ae0) are on main and merged into claude/render (2026-12-27; session "Water rendering backend agnosticism", local_8f7fe313-c2f3-47b2-a08e-cfa6e01c7e6e) — do R13's water part last, as a bridge on that library (or on gfx::water's render_data() + gfx/water/water.glsl); .claude/CLAUDE.md is stored with CRLF inside git (store a merge's result with `git hash-object -w --no-filters` + `git update-index --cacheinfo`, else the whole file conflicts); merge main into claude/render before each fast-forward. **Fast-forwarding main**: another session may have its own branch checked out in the main checkout (2026-12-26: claude/festive-wozniak-liesco), so `git -C <main> merge --ff-only` acts on that branch, not main — advance main from the worktree with `git fetch . claude/render:main` (fast-forward only; refuses otherwise; when main itself is checked out in the main checkout — 2026-12-27 — use `git -C <main> merge --ff-only claude/render`). If main moved, merge it into claude/render (a merge commit, never a rebase) before fast-forwarding.

This file restores the working context of the gfx project for a new session (Claude Code loads it
automatically). The chronological record, with the evidence behind each decision, is in
[session-history.md](session-history.md).

## 1. Goal

A **C++23 graphics rendering abstraction library** that models Vulkan's object model (instance →
physical device → device → queues → resources → commands → synchronization) and sits *above* concrete
backends (Vulkan, Direct3D 12, Metal, WebGPU). Every backend must implement the whole interface or
throw a highly descriptive error. The API must be expressive enough to build a **render graph** and to
prepare and submit **compute and graphics work in parallel** (it does not ship a render graph).

Original hard requirements (from the user's initial specification):
- C++23 only; concepts, consteval, deducing this, std::expected, std::span, std::mdspan where useful;
  **compile time over run time** everywhere possible; C++ modules preferred.
- **Typed numeric handles**, one tag per resource kind; no opaque pointers, no `void*`, no lookup
  structure inside the handle; backend-native handles never leave the backend.
- snake_case functions, PascalCase types, `m_` member prefix, enums and constants in **one file**.
- Backends that cannot implement something **throw** (`BackendCapabilityError`), never degrade silently.
- **RAII** everywhere (destructor is the release path); deferred destruction allowed (device deleter).
- Multiple queues first-class; per-thread command recording; fences, semaphores, timeline semaphores, events.
- Shaders **compiled from source** by the abstraction; **shader binding layout known at compile time**
  (part of the shader's type), validated at ShaderModule/Pipeline creation with descriptive errors.
- Layout: `<lib_root>/enums.cppm`, `handles.cppm`, `interface/`, `backends/{vulkan,d3d12,metal,null}/`,
  `backend_factory.cppm` (the only public entry to backends).
- Deliverables: architecture & design decisions (done), GitHub repo, CMake with backend options,
  README, LICENSE, code, sample (headless + windowed), and **at the end an architecture overview with
  diagrams describing the code as built**.

## 2. Working process (user rules — follow strictly)

- Work **step by step**. After each step: stop, report, request validation. **The user commits**; never
  commit or push. Provide a suggested commit message.
- **Ask when in doubt**; do not assume. Stop at each step to clarify important questions.
- **Doxygen** documentation on every public interface the user interacts with.
- All code must be **compiled and tested locally** before reporting.
- Use **FetchContent** whenever a dependency is not available (or not usable) on the system.

## 3. Conventions (decided)

| Topic | Decision |
|---|---|
| Names | **Full words, no abbreviations**: `DeviceDescription` (not `DeviceDesc`), `MAXIMUM_` (not `MAX_`), `TRANSFER_SOURCE`/`TRANSFER_DESTINATION`, `minimum_level_of_detail`, no `Info`. **Allowed exceptions** (user approved): project namespace `gfx`, Vulkan format names (`R8G8B8A8_UNORM`), acronyms (GPU, CPU, GLSL, SPIR-V, HDR10, …), GLSL keywords `std140`/`std430`, the `std` module name. File names mandated by the spec stay (`enums.cppm`). |
| Functions | `snake_case` |
| Types, concepts, template parameters | `PascalCase` |
| Enumerators and constants | `SCREAMING_SNAKE_CASE` for both; avoid names platform headers define as macros (`NULL`, `ERROR`, `DELETE`, `OPAQUE`, `MIN`, `MAX`, `INFINITE`, `DOMAIN`, `MemoryBarrier` …). `BackendKind::NULL_BACKEND`, `DebugMessageSeverity::CRITICAL`, `BlendOperation::MINIMUM`. |
| Where enums/constants live | **only** `source/enums.cppm`. "Constants" = standalone named values; per-type traits (`Tag::USABLE_ON`), user shader data (`Shader::LAYOUT`) and backend translation tables are not constants. |
| Member data | `m_` prefix for **class** members only; **plain description structs** (aggregates used with designated initializers) have **no** prefix. |
| Creation structs | `<Thing>Description` (e.g. `BufferDescription`, `UnsupportedCapabilityDescription`). |
| Handles | `template<class Tag> class Handle` (a **class**, never `struct Handle`); aliases `using BufferHandle = Handle<BufferTag>`. Tags are empty `struct`s with `NAME`/`USABLE_ON` traits (open question Q2). |
| `std::variant` | **Allowed and preferred to a C++ `union`** for closed sets of alternatives (user, 2026-10-15: first asked to remove it, then preferred it to the tagged-union alternative). Platform events, `NativeWindowHandle` and the graphics `DescriptorResource` use it. |
| Code style (user's reformat) | Allman braces everywhere (namespace, class, function, if/for/try/catch, even one-line bodies); out-of-class definitions put `auto` on its own line (`auto\nError::backend() const noexcept -> ...`); one parameter per line when several; leading-comma member-initializer lists; short comments describing each step inside function bodies; friends in their own `private:` section before data members; **`case` labels indented one level inside the `switch` braces** (user's reformat of vulkan_commands/resources.cpp and the platform backend_factory.cpp, 2026-10-15). Tests: `TEST(Suite, Name)` then `{` on the next line. |

## 4. Environment (verified)

- Windows 11 25H2; **GCC 16.1** MSYS2 UCRT64 (`C:\msys64\ucrt64\bin`, on the user PATH); **CMake
  4.4.0-rc2** (`C:\Program Files\CMake`); **Ninja 1.13.2**; Python 3.14; git 2.54; no `gh`, no MSVC/clang.
- MSYS2 packages installed (step 0): ninja, vulkan-headers, vulkan-loader, vulkan-validation-layers,
  glslang, spirv-tools, spirv-cross, vulkan-memory-allocator, gtest. vulkaninfo is not packaged.
- GPUs: NVIDIA RTX 5060 Laptop (Vulkan 1.4.341; dedicated compute family 2 and transfer families) and
  Intel UHD (Vulkan 1.4.323; one universal family). Both support timeline semaphores, synchronization2,
  dynamic rendering, descriptor indexing, buffer device address. Validation layer found with
  `VK_ADD_LAYER_PATH=C:\msys64\ucrt64\bin`.
- **Smart App Control** was enforcing (blocked fresh binaries unpredictably, always in %TEMP%); the user
  **turned it off**. Never run built executables from %TEMP%; the scratchpad is fine for sources only.
- Repository: `C:\Users\mathe\Desktop\Coding\gfx`, remote `origin` = https://github.com/bueno-mhc/gfx.git,
  branch `main`. LICENSE: MIT, © 2026 Matheus Henrique Couto Bueno.
- VS Code with ms-vscode.cpptools 1.34 and ms-vscode.cmake-tools 1.24 (no test-adapter extension).

## 5. Architecture and design decisions

- **Object model**: Instance → PhysicalDevice → Device → Queue / resources (DeviceMemory, Buffer, Image,
  ImageView, Sampler) / binding model (ShaderModule, DescriptorSetLayout, PipelineLayout,
  Graphics/ComputePipeline, DescriptorPool, DescriptorSet) / commands (CommandPool, CommandBuffer,
  Recorder<Q>) / sync (Fence, Semaphore, TimelineSemaphore, Event) / QueryPool / Swapchain / Deleter.
  Added beyond the spec list (approved): **DescriptorPool, DeviceMemory**. The Vulkan surface is folded
  into Swapchain creation (native window passed as integers). **No RenderPass/Framebuffer** (legacy; user
  said do not implement them; dynamic rendering + barriers cover render graphs — ask the user if
  something a render graph needs turns out to be missing).
- **Interfaces**: abstract classes owned through `std::unique_ptr<Interface>`; every backend operation is
  **pure virtual with a throwing out-of-class definition** (forced override; the default body throws a
  descriptive BackendCapabilityError; backends can forward to it or throw their own reason).
- **Factory boundary**: backends are separate modules in PRIVATE CMake file sets; only the factory's
  implementation unit imports them; native headers only in backend global module fragments.
- **Backends** (2026-10-15): **Vulkan implemented** (presentation since P5, 2026-10-16); Null = an instance
  without physical devices; D3D12 and Metal are stubs throwing "not implemented yet". **Vulkan presentation
  (P5)**: instance enables VK_KHR_surface + every offered window-system surface extension +
  VK_EXT_swapchain_colorspace; surfaces created in plain TU `vulkan_surface.cpp` (std-free
  `vulkan_surface.hpp`, one function per window system, via vkGetInstanceProcAddr); `WindowSurface` RAII
  in `:instance`; PRESENTATION and new **`DeviceFeature::FRAME_LATENCY_WAIT`** (present_id + present_wait;
  NVIDIA yes, Intel no → wait_for_frame_latency throws) automatic; VK_EXT_hdr_metadata when offered;
  `VulkanSwapchain` declared in `vulkan_swapchain.cpp` (validates family/format/color space/mode/usage
  against the surface listing what it supports; images + views registered in the image tables, not owned,
  not bindless; resize waits device idle, recreates with oldSwapchain; **zero-area window = no
  VkSwapchainKHR**, acquire → OUT_OF_DATE; new `SwapchainStatus::TIMEOUT`); `SwapchainState`/`SwapchainRecord`
  + `HandleTables::swapchains` in `:device`; `VulkanQueue::present` checks family + index, chains
  VkPresentIdKHR. `timeout_nanoseconds()` moved to `:common`.
- **Windowed example + docs (P6, 2026-10-16)**: `examples/windowed/windowed_example.cpp` (option
  `GFX_BUILD_EXAMPLES`; `examples/` added after `tests/` so `GFX_VULKAN_VALIDATION_LAYER_DIRECTORY` is known;
  CTest `WindowedExample.{SDL3,GLFW}` label `example`: `--frames 120 --validation`); square drawn with
  `clear_attachments`; Escape opens the menu (gameplay "pause") and closes it (menu "resume"); F3
  "toggle_metrics" in an always-active "debug" context (priority 100); `--metrics`. SDL3 windows
  emit WINDOW_RESIZED / WINDOW_FRAMEBUFFER_RESIZED only when the size changed (`report_size`,
  `report_framebuffer_size`; SDL reports unchanged sizes when a window is first shown); WindowSwapchain
  ignores framebuffer events equal to its extent. `docs/architecture.md`: 13 Mermaid diagrams (checked by
  rendering with Mermaid 10.9.1 and 11.4.1 from a local http.server page — local files are static snapshots
  in the browser pane). README: platform section + use cases + Examples; snippets compiled in a temporary
  target. `.vscode/launch.json`: "gfx: Windowed example" (asks for the backend).
- **Follow-up after P6 (user, 2026-10-16)**: **`ContextDescription::ignore_held_inputs`** (default true,
  Unreal's "ignore all pressed keys until release"): per binding per source (`PlayerBinding::readable_sources`
  / `ignored_sources` / `readable_frame`; `InputSystemState::update_ignored_sources`, `held_since_earlier_frame`
  = down && !pressed this frame, `can_read_digital`): a digital source that becomes readable (activation,
  unblocked, no longer consumed, text input ended) while held since an earlier frame reads as released until
  released; analog never ignored. **Frame metrics, Debug only** (no-ops in Release, `enabled()`):
  `gfx.interface:frame_metrics` (`FrameMetrics`, `FrameMetricsDescription{averaging_period 500ms}`,
  `FrameMetricsSnapshot`; begin_frame(now)/count(command buffer)/set_gpu_timings/snapshot/text).
  `CommandStatistics::operator+=`. Fake backend: `FakeCommandBuffer::clears()`, `FakeDevice::set_memory_statistics()`.
  The graphics `:debug_overlay` (5x7 bitmap font drawn with clear_attachments) was **deleted in U3**: the overlay is
  now `gfx::ui::DebugOverlay` (SDF text); FrameMetrics tests in tests/graphics/interface/frame_metrics_test.cpp.
- **UI library (U0 as built, 2026-10-17)**: `source/ui/`, target `gfx::ui` (`gfx_ui`, option `GFX_BUILD_UI` ON),
  namespace `gfx::ui`, `import gfx.ui;` (re-exports gfx.core). `gfx.ui.enums` (UiSubsystem {GRAPHICS, FONT,
  INPUT, PLATFORM, ACCESSIBILITY}, BACKEND_LIBRARY "gfx::ui"; FontFormat, FontDecoderKind, SdfKind, AtlasTexelFormat,
  AtlasCompression, AtlasSectionKind (values stored in .uiatlas: stable), AtlasPackerKind, TextDirection;
  UI_ATLAS_MAGIC "GFXUIATL", UI_ATLAS_VERSION_MAJOR/MINOR, UI_ATLAS_ENDIANNESS_TAG, UI_ATLAS_ALIGNMENT 8,
  UI_ATLAS_HEADER_SIZE 64), `gfx.ui.handles` (8 Handle kinds, 11 Identifier kinds, `GlyphIndex`, concepts UiHandle/
  FontResourceHandle/UiIdentifier, literals `_window` `_panel` `_dock_space` `_tab` `_menu` `_popup` `_table`),
  `gfx.ui.errors`: **`using UiCapabilityError = BackendCapabilityError;`** (core class is `final`, core unchanged)
  + `throw_unsupported(UiSubsystem, operation, capability, reason, suggestion)` → "[gfx::ui::FONT] ...".
  Font pipeline helpers in GfxDependencies.cmake (all static, `gfx::` targets): brotli decoder 1.2.0, FreeType
  2.14.3 (WOFF via its own zlib — `CMAKE_DISABLE_FIND_PACKAGE_ZLIB`; WOFF2 via preset `BROTLIDEC_*` cache vars;
  alias `Freetype::Freetype` for msdfgen), msdfgen 1.13 + msdf-atlas-gen 1.4, HarfBuzz 14.2.1 + subset (requires
  FreeType first: HarfBuzz enables hb-ft whenever a `freetype` target exists; CMake build warns "community-
  maintained"; `-Wno-stringop-overread` on its targets for GCC: hb_memcmp false positive in Release), zstd 1.5.7 (`SOURCE_SUBDIR build/cmake`), stb_truetype 1.26 — **always fetched** (atlas bytes;
  HarfBuzz/zstd pinning is a refinement of answer 10 to validate); SheenBidi 3.0.0 and libunibreak 7.0 found
  first, else fetched (none installed here: find branches untested). `gfx_require_ui_test_fonts()`: Noto Sans,
  Arabic, Hebrew (variable, google/fonts 47d54ca1) into `<build>/ui-test-fonts`. Facts: Noto Sans Arabic shapes
  dotted letters as dotless body + dot glyph (test joining with seen/meem); msdf-atlas-gen output is identical
  with 1 and 4 threads.
- **UI atlases (U1 as built, 2026-10-17)** — details in docs/ui-design.md §B "U1 as built", format in
  docs/ui-atlas-format.md. `gfx.ui.atlas_format` (in gfx.ui): `atlas_layout` (record offsets as static constexpr members,
  constexpr little-endian load/store), constexpr `xxhash64`, `font_tag`, records, **`AtlasView::parse(blob,
  AtlasVerification)`** → `std::expected<AtlasView, AtlasReadError>` (validates everything, usable in constant
  expressions; `parse(std::vector&&)` deleted: views of temporaries dangle — a test bug found that way). Build-time
  **`gfx::ui_atlas_tools`** (option `GFX_BUILD_UI_ATLAS_TOOLS`): FontSource, CharacterSelection, GlyphOutline/
  OutlineBuilder, FontDecoder/FontFace (FreeType, stb_truetype), SdfGenerator (msdfgen; BUILT_IN = SDF only, curves
  flattened at 0.01 texel, union-boundary pieces only so overlapping contours have no inner edges), AtlasPacker
  (TIGHT = msdf-atlas-gen RectanglePacker, GRID), `write_atlas(AtlasContent)`, `AtlasBuilder` (use_decoder/
  use_generator/use_packer) / `build_atlas()`. Pipeline: hb-subset (characters + closure, `.notdef` outline, no
  hinting, every axis pinned → static instance) → reopen the subset with the same decoder (glyph ids = shaping font's)
  → outlines on the calling thread → boxes/fields on jthreads → pack → quantize → pair kerning/ligatures by shaping
  every pair of Latin/Greek/Cyrillic/Common characters (no locale) → write. Tool `gfx_ui_atlas_builder` (options table,
  depfile, `--embed-module`); **`gfx_add_ui_atlas()`** in `cmake/GfxUiAtlas.cmake` (configure-time checks, EMBED →
  module exporting `inline constexpr std::array<std::byte, N> <NAME>` via `#embed` + `-Wno-c++26-extensions` on that
  file, or BYTE_LIST). Test fonts + Source Sans 3 (adobe-fonts/source-sans release 87b37a2d: OTF, VF CFF2, WOFF,
  WOFF2). Gotchas: CMake regexes have no `{m,n}`; hb-subset drops the `.notdef` outline without
  HB_SUBSET_FLAGS_NOTDEF_OUTLINE; `pin_all_axes_to_default` resets earlier pins (call it first); harfbuzz-subset.a
  repeats harfbuzz.a symbols (allow-multiple-definition); stb truncates CFF coordinates, FreeType rounds; decoders may
  start contours elsewhere (MSDF colors differ, true distances within 2/255); `GfxRuntimeDeployment` list is now a
  cache variable (include guard is global). Preview helper (scratchpad, not in repo): stdlib Python 3.14 script with
  `compression.zstd` decoding pages to PNG.
- **UI text (U2 as built, 2026-10-17)** — docs/ui-design.md §B "U2 as built". `gfx.ui.unicode` (constexpr UTF-8),
  `atlas_covers()`/`first_missing_character()` (constexpr, in atlas_format), `gfx.ui.text` (source/ui/text/):
  `FontAtlas` (load(span) in place / load(vector&&) / load_file; pages + shaping font decompressed once, CPU only —
  images are U3's), `FontLibrary` (FontAtlasHandle/FontHandle via core HandleTable in the .cpp; FontDescription{atlas,
  fallbacks, size, language, shaping}), `TextLayoutEngine::layout(text, font, TextLayoutDescription) noexcept` →
  TextLayout view (valid until new_frame()); `caret_position`, `hit_test`. Internal partition `:engine`: BidiParagraph
  (SheenBidi, UTF-32, levels + scripts + visual line runs), find_line_breaks/find_grapheme_breaks (libunibreak UTF-32,
  call_once init), HarfBuzzShaper (one hb_font per atlas keeps the atlas alive; reused buffer; monotone graphemes),
  shape_basic (cmap, longest ligature, pair kerning). Engine works on uint32 code points + byte offset table. Atlas per
  char: first in chain; Common/Inherited stick to the previous atlas. AUTOMATIC shaping: basic for LTR
  Latin/Greek/Cyrillic/Common runs without marks. Cache: hash buckets + intrusive probation/retained lists (follow-up
  after U6), entries used this frame never evicted (overflow deque, storage kept → CACHE_FULL). HarfBuzz is now configured before FreeType (no hb-ft in apps). Tests use atlases
  from gfx_add_ui_atlas (text_latin, text_latin_basic NO_SHAPING_FONT, text_hebrew, text_arabic; module
  gfx.tests.text_support); allocation test replaces operator new. Visual check: CPU MTSDF render of a layout (temporary
  test, PGM → PNG with a stdlib script in the scratchpad).
- **UI rendering (U3 as built, 2026-10-17)** — docs/ui-design.md §B "U3 as built" (6 deviations for validation, incl.
  gfx_ui now links graphics PUBLIC). `gfx.ui.draw` (source/ui/draw/: Color (sRGB-encoded, not premultiplied, packed()
  red low byte), UiRectangle, Transform2D (rotation clockwise on screen, about(), right-to-left composition),
  DrawTexture, UiVertex (48 bytes, static_assert), DrawCommand, TextStyle, DrawList, UiDrawData{lists span of const
  DrawList* const, width, height}), `gfx.ui.debug_overlay` (DebugOverlay: draw(list, engine, fonts, font, lines) →
  panel rect; app provides the font), `gfx.ui.renderer` (source/ui/render/: UiRenderer(device, fonts,
  UiRendererDescription{color_format, samples, frames_in_flight, geometry_bytes_per_frame 8 MiB, debug_name});
  begin_frame(frame) / prepare(GraphicsRecorder&, data) before the pass (lazy page upload, staging released after
  frames_in_flight) / record(RenderingCommands&, data) / statistics(); pimpl State). Shaders ui.vert/ui.frag via
  gfx_add_shaders (module gfx.ui.shaders): vertex pulling from a bindless storage buffer (12 uint words per vertex),
  shader mode per vertex (UiShaderMode SOLID/SHAPE/GLYPH/GLYPH_SHADOW/IMAGE in bits 0-7, SdfKind bits 8-15), commands
  split only on clip or texture change (shapes join any command), 32-bit indices, push constants {scale, translation,
  vertex buffer, vertex word, texture, sampler, flags (bit 0 sRGB → colors converted to linear)}. Shape edges: analytic
  rounded-box gradient mapped through dFdx/dFdy(local) (finite differences of the distance gave √2 at corners on
  Intel → 218 instead of 255). Polyline fringe 1 px centered on the edge (ImGui convention; thinner fades). Enumerations
  DrawTextureKind, UiShaderMode (`TEXT` is a windows.h macro → GLYPH). Tests: gfx_ui_draw_tests (draw_list_test.cpp
  18 CPU; renderer_test.cpp 17 × every GPU: fixture derives VulkanDeviceTest + WithParamInterface<size_t>, whose
  `physical_device()` is now virtual; text compared with ui.frag's math evaluated on the CPU from the list's vertices +
  bilinear page sampling; `GFX_TEST_PICTURE_DIRECTORY` dumps every picture as PPM — ppm_to_png.py in the scratchpad);
  allocation test for a refilled DrawList; presentation `TheUiIsDrawnIntoTheWindow` (GFX_TEST_WITH_UI); windowed example
  overlay via UI (GFX_EXAMPLE_WITH_UI, atlas `windowed.fonts` overlay_font, Noto Sans MTSDF 32/4). Coverage sampled
  at pixel centers along a 45° edge overestimates by ~2% (CPU = GPU). **CMake gotcha**: file-scope `set()` in a module
  with `include_guard(GLOBAL)` is visible only to the first including directory → put lists inside functions or use
  CACHE INTERNAL (fixed GfxUiAtlas, GfxShaders, GfxDependencies' GFX_VULKAN_SDK_TAG, GfxRuntimeDeployment).
- **UI immediate mode (U4 as built, 2026-10-18)** — docs/ui-design.md §B "U4 as built" (12 deviations for
  validation). Modules `gfx.ui.style` (Style + scaled(), Theme {name, style, colors per StyleColor}, constexpr
  builtin_theme(DARK/LIGHT/CLASSIC = Dear ImGui colors, HIGH_CONTRAST), style_float/style_vector),
  `gfx.ui.input` (UiFrameInput: time, display_size (UI units), pixels_per_unit, focused, mouse position/button
  events/held mask/wheel, key events, modifiers, text; UiPlatformServices + UiNullPlatformServices),
  `gfx.ui.context` (partitions :types, :frame (UiFrame: every widget; later phases declared → NOT_IMPLEMENTED once per
  frame per operation), :context (UiContext constructed directly, owns FontLibrary, load_font(atlas, size),
  begin_frame/end_frame → UiFrameReport, draw_data(), acquire_draw_data() → UiDrawDataLease; dock_builder/save/load
  throw UiCapabilityError WIDGETS); internal :state (ContextState, WindowState, IdentifierMap/IdentifierSet open
  addressing, CountingResource arena upstream; every member brace-initialized — defect 7); units context.cpp,
  windows.cpp, layout.cpp, widgets.cpp, style.cpp, queries.cpp, later.cpp), `gfx.ui.platform` (target
  gfx::ui_platform in source/ui/platform: UiPlatformInput (window coords × density / content scale = units),
  UiWindowServices). **UI units = points**: UiDrawData::scale + DrawList::set_pixels_per_unit; renderer multiplies.
  Three DrawDataSlots rotate (window lists swapped in, never reallocated after warm-up; leases = atomic counters with
  wait/notify). Windows: first frame measured not drawn (auto-fit), hover from last frame's rects (`hit` = rect in
  parent clip), move by any empty space, grip resize (scrollbar tracks end before the grip), wheel to the hovered window
  or first scrollable parent. Identifiers: FNV-1a(seed bytes + label) == WidgetIdentifier::from_name(bytes); "###"
  restarts. Focus: Tab/Shift+Tab/Space/Return/Escape; highlight + wants_keyboard only after keyboard navigation.
  Enumerations: StyleColor (TEXT → **TEXT_NORMAL**, windows.h macro), StyleVariable, ThemeKind, UiWindowFlag, ChildFlag,
  ButtonFlag, SelectableFlag, UiCondition, ArrowDirection, Hovered/FocusedFlag, UiFrameProblem + flags of the declared
  widgets; UiSubsystem::WIDGETS; generated by a spec script (scratchpad ui_enums_u4.py). Overload gotcha: f(bool) vs
  f(bool&) is ambiguous for lvalues → selectable/menu_item take bool*. Tests: gfx_ui_context_tests (UiHarness in module
  gfx.tests.ui_context_support: synthetic input, frame(body), click(); 37 CPU + demo drawn on each GPU, PPM dump via
  GFX_TEST_PICTURE_DIRECTORY), allocation test (0 allocations, 100 frames after 30), gfx_ui_platform_tests (adapter
  ×2 backends, cursors, visible-window smoke test: click through Platform::push_event, swapchain readback),
  compile-failure UiSlidersRejectBooleans, UiCombosNeedTextItems. Windowed example: metrics in a UI window
  ("Frame metrics", closable, ALWAYS_AUTO_RESIZE), example links gfx::ui_platform.
- **UI input widgets (U5 as built, 2026-10-18)** — docs/ui-design.md §B "U5 as built". Public text model in gfx.ui.text:
  `TextBoundaries` (libunibreak grapheme/word breaks per byte, `next/previous_grapheme/word`, `word_at`) and `TextEditor`
  (TextEditorDescription{capacity, undo_levels, single_line}; motions (enum TextMotion), insert (clean UTF-8, capacity,
  overwrite), erase, undo/redo merged by words; a paste is its own step via `set_cursor(cursor, true)`). Context units
  added: `text_input.cpp` (`text_field()` core declared in `:state` with TextFieldRequest/Result, shared with numbers;
  one TextEditState; DisplayMap for password masks and the IME composition shown **in place of the selection**;
  per frame: motions/erasing, then typed text, then Return/Tab/Escape), `numbers.cpp` (NumberField =
  variant<int64, uint64, double> + bounds + type limits, `long double` arithmetic; std::format formats, replacement field
  edited, `.N` precision rounds, from_chars parsing; sliders (log = ratio of logs for one-sign ranges, symlog otherwise),
  drags (threshold, remainder, Shift/Alt, clamp/wrap), typed input via `temp_input_id`), `colors.cpp` (color_edit /
  color_picker hue bar or wheel+triangle / color_button; saved hue+saturation for grays; INPUT_HSV via edit_hsv()),
  `combos.cpp` (combo popup, list box = group + FRAME_STYLE child; label kept in `list_box_labels`), `popups.cpp`
  (internal popup stack: hovered first, published after windows, closed by click outside / Escape / choice / not
  submitted; `popups_closed_by_click` stops a re-open; `title_focus_window()`). `UiFrameInput::composition(_cursor)`;
  `UiWindowServices` asks composition events only if `PlatformFeature::TEXT_COMPOSITION` (GLFW throws otherwise);
  `ContextState::take_focus()` keeps a click-focused item alive (fixed a U4 bug: Tab after a click wrapped); items stay
  hoverable and `wants_mouse()` false while a field is edited. Concept `EditableNumbers` (multi-component overloads take
  contiguous ranges). Draw: HsvColor/to_hsv/from_hsv/to_hexadecimal/from_hexadecimal constexpr,
  add_rectangle_filled_gradient, add_triangle_filled. Test harness: `UiHarness::shortcut(letter)`, `compose(text, cursor)`;
  tests must send one key group per frame and wait 1 s between clicks on one spot (double click). Tests:
  tests/ui/input_widgets_test.cpp (in gfx_ui_context_tests), text_editor_test.cpp, render tests, allocation test, IME
  platform test, compile-failure UiComponentsNeedWritableNumbers.
- **UI structure widgets (U6 as built, 2026-10-18)** — docs/ui-design.md §B "U6 as built". Units trees.cpp (open states in
  `IdentifierMap open_states`, remember_open/remembered_open; tree_stack of window indices; body toggles on release, arrow
  on press; drag_hold_opens()), tabs.cpp (TabBarState/TabState in `tab_bars` + `tab_bar_lookup`; layout from last frame's
  widths, leading/trailing sections, shrink by bisection to a common cap ≥ MINIMUM_TAB_WIDTH or scroll with arrows; press
  → next_selected (applied next frame); bar id pushed on the id stack between begin/end_tab_bar so tab ids = widget_id(label);
  pruning by `last_frame < previous_frame`; `appearing` true on a new bar's first frame), menus.cpp (MenuBarState: bar items
  laid out horizontally with item_add only; window clip swapped to the bar and drawn with `push_clip_rectangle(clip, false)`;
  WindowState menu_bar_height + menu_columns/next_menu_columns; main menu bar = window "##main_menu_bar" found by id;
  submenu hover with Dear ImGui's moving-toward triangle; PopupState menu/submenu/bar_window/opener_item/focus_first),
  popups.cpp (public API; current_popup_level(), top_modal_level(), close_current_popup() chain, begin_modal_popup()
  centered on its first two frames; update_popups() returns whether Escape closed one, never closes the top modal or below,
  Left closes a focused submenu, focus back to opener_item), tooltips.cpp (window "##tooltip", `WindowState::tooltip`,
  published after popups; item tooltips keyed by id or rectangle), drag_drop.cpp (DragDropState; smallest target wins;
  delivery to last frame's winner on release; drag cleared in begin_frame after delivery or elapsed). Frame loop: hover
  ignores everything under the top modal; clicks outside a modal keep focus; Up/Down = focus steps in non-modal popups;
  modal dim list published before the top modal; wants_mouse while popups/drags. Colors: swatches drag COLOR_PAYLOAD_TYPE
  and show tooltips; editors accept drops; right-click options (`ContextState::color_options`). **MouseButton order is LEFT,
  MIDDLE, RIGHT** (ContextState::mouse index = to_underlying). (A text changing every frame no longer allocates: next item.)
- **Follow-up after U6: cache misses without allocations (2026-10-18; probation/retained policy accepted by the user)** — docs/ui-design.md §B
  "Follow-up after U6". Cause measured with gdb: a miss filled a **free** cache entry (empty text/glyph/line storage);
  1024 entries → a counter text took a new entry each frame. text_layout.cpp: lists `probation` (used in one frame only)
  and `retained` (used again in a later frame, `Entry::retained`); acquire() = oldest probation entry last used
  ≥ `PROBATION_FRAMES` (2) frames ago, else a free entry, else LRU of both lists not used this frame, else overflow
  (`overflow_used`, storage kept; clear() keeps storage). **Bug fixed**: unlink() swapped the list heads (hit on the newest
  → self-loop, wrong evictions, spurious CACHE_FULL). bidi.cpp: no R/AL/AN/format character and not forced RTL → levels 0,
  no SBAlgorithm/SBParagraph/SBLine (one level-0 run per line; verified identical to SheenBidi on 99 002 paragraphs, check
  removed); SBScriptLocator created once. Remaining allocations only when a text is longer than earlier ones (scratch
  vectors grow by exact size; draw lists of 3 slots). U6 structure test now `"Popup at frame {:03}"`.
- **UI tables and visualization (U7 as built, 2026-10-18)** — docs/ui-design.md §B "U7 as built". Units tables.cpp
  (TableState/TableColumnState in `tables` + `table_lookup`, `table_stack`; lazy `layout_table()` at the first row/cell:
  defaults, widths (fixed: request or last frame's content; stretched: weights; floors + remainder), places, the borders'
  mouse (before the cells), the draw channels; a cell sets the window's cursor, indent, clip, item width and
  `WindowState::table` (so `content_right()` is the column's); `end_row()` draws backgrounds + top border in channel 0;
  end_table() merges the splitter, measures `auto_width`, restores the host (non-scrolling) or ends the child "##table"
  (scrolling), draws the outer borders and the context menu popup), clipper.cpp (UiListClipper over
  ContextState::clipper_position/seek/visible), visuals.cpp; child RESIZE_X/Y in windows.cpp (`WindowState::resized_size`);
  `LastItem::clip` (is_item_hovered() uses the item's clip); `DrawListSplitter` (channel 0 = the list's own buffers; merge
  joins continuing commands). A table's first frame is measured, not drawn (cell clips empty). API added beyond the design:
  UiListClipper, table queries, TableBackgroundTarget/TableColumnStatus. Gotchas: GCC -O3 false -Warray-bounds on
  ranges::sort of a small std::array span; text cache entries recycled for longer texts allocated (fixed by the next item).
- **Follow-up after U7: cache misses of mixed lengths without allocations (2026-10-18; replacement by size accepted by the user)** —
  docs/ui-design.md §B "Follow-up after U7". text_layout.cpp: a miss is laid out in `State::scratch` (an Entry whose
  storage only grows), then `acquire(StorageSize{text, glyphs, lines})` replaces, among the `FIT_CANDIDATES` (16) oldest
  replaceable probation entries, the one whose storage holds it with the fewest bytes (`Entry::holds`, `storage_bytes`),
  else the oldest (as before); `Entry::copy_layout()` copies glyphs/lines; storage that grows is rounded to a power of two
  (`reserve_size_class()`). Chosen as pools of variable-size objects do (Unreal render-target pool, memcached slab
  classes, size-class allocators); rejected: spare-storage swap pool, minimum capacity per entry (small-buffer only).
  Still allocating: a text longer than every earlier one (engine scratch vectors grow by exact size, once); a cache too
  small (LRU/overflow paths take entries regardless of size). Measured: U7 table test with the mouse over the plots
  18 → 0, new mixed-length test 6 → 0, entry storage 26.4 → 17.9 KiB.
- **UI docking and layouts (U8 as built, 2026-10-18)** — docs/ui-design.md §B "U8 as built". docking.cpp: `DockNodeState`
  slots in `dock_nodes` (+ `free_dock_nodes`; handle = slot + generation via a local `DockHandles : HandleIssuer`), split
  (side_by_side, ratio of the first child) or leaf (window ids in tab order, selected + `selection_changed`, central);
  `dock_space_roots` (IdentifierMap, now with clear()); floating trees have a host window "##dock_host_<node id hex>"
  (`WindowState::dock_tree`, padding 0, border + grip in `front_list` drawn after its docked windows). dock_space() in a
  window or over the display ("##dock_space_<id hex>", NO_BRING_TO_FRONT, rotated to the back each frame);
  layout_dock_tree(): separators (button_behavior on the host, last_item kept), leaf tab bars through `begin_tab_bar_at()`
  (tabs "title###<window id hex>" so the tab id = hash(bar id, "###hex"); selection/order copied back to the node), empty
  leaves DOCKING_EMPTY_BACKGROUND or a pass-through `hole`. begin_root(): apply_next_dock() + prepare_docked_window()
  (begins a floating host first; saves/restores next_window around internal begins) before the stacks; docked windows get
  DOCKED_WINDOW_FLAGS, outer = node content, hidden unless selected; `closable`/`close_requested` from tab close buttons;
  empty names filled at begin (windows made by builders/layouts). focus_window() rotates the dock host; end_frame():
  update_dock_drop() (targets + preview in `dock_overlay`), arrange_docked_windows() (display_order + publish_order with
  front-list markers 0x80000000); begin_frame: hover skips holes and floating hosts' grips, apply_dock_drop() on move
  release. Tearing: tab active + 1.5 bar heights away → undock + moving_window. persistence.cpp + json_reader.cpp (plain TU,
  nlohmann SAX, gfx::nlohmann_json private): format in the file header, all or nothing, paths in errors.
- **UI navigation, shortcuts, accessibility (U9 as built, 2026-10-19)** — docs/ui-design.md §B "U9 as built" (12 deviations
  for validation). Provider decided after a trial: **AccessKit** (user, 2026-10-18; §D answer 11). navigation.cpp:
  `UiNavigationCommand` bitmask (13), built-in keyboard keymap (`UiInputSettings::keyboard_navigation`, default on; while a
  field is edited only Tab/Escape) + `UiFrameInput::navigation` {down, pressed, scroll} (a command that becomes held is
  pressed; moves/steps repeat); `NavigationState` (presses/repeats per command, consumed mask: widgets call
  `consume_navigation()` — sliders/drags Left/Right, trees, bar menus Down, submenu rows Right, popups CANCEL/Left);
  `begin_navigation()` after update_popups (Tab steps, MENU = Alt alone → menu bar first item / back, CANCEL back or drop);
  `score_navigation()` in item_add (Dear ImGui NavScoreItem); `resolve_navigation()` at end_frame (here/Tab/moves; popups
  wrap; no focus → first/last; MENU; NEXT/PREVIOUS_WINDOW by creation order with `WindowState::navigation_last_id`; stick
  scroll; `scroll_into_view()`; focus rectangle = moved-to item's, else this frame's (`next_focus_id`), take_focus records
  the clicked item's). Bar menus: Left/Right unused by the open menu → `menu_bar_switch_*` decided in end_menu, applied in
  end_menu_bar (`MenuBarState::items`), opened next frame (`menu_bar_open_id`). shortcuts.cpp: `ShortcutRoute` table
  (open addressing, `UiContextLimits::shortcut_routes`), scores ROUTE_ACTIVE 1 / focused chain 2+distance / GLOBAL 1000,
  winner next frame; text field being edited owns typing chords; `set_next_item_shortcut()` → `shortcut_activated_id` →
  `item_activated()` (also an AT's CLICK); `key_chord_text()` constexpr in :types. accessibility.cpp + partition
  `:accessibility_tree` (UiAccessibilityNode/Tree public): `AccessibilityBuildState` records under a container stack
  (windows via accessible_begin/end_window; menu bar, open tree nodes, tab bars + TAB_PANEL, tables, list boxes/combos LIST
  via `next_window_role`), widgets call `describe_item()`/`describe_text()`/`describe_number()`; finish: dedupe ids,
  children per node, two alternating `AccessibilityTreeData` with id index, changed/removed diff, focus; announcements =
  new live node ids 2+counter; requests copied at begin_frame (FOCUS at once), `item_request(action)` scans all.
  AccessibilityNodeId = window id << 32 | item id (root 1). Enabled by `UiContext::set_accessibility_enabled()` (reserves
  then). `later.cpp` → `reports.cpp` (not_implemented removed). gfx.ui.platform: `with_ui_navigation_actions()`,
  `ui_navigation_context()` (keyboard + gamepad), `ui_gamepad_navigation_context()`, `navigation_input(frame)` (left stick =
  2D UI_MOVE_ACTION past 0.5: BUTTON actions read axes by magnitude), `UiAccessibilityAdapter` (window thread; plain TU
  `accesskit_bridge.cpp` behind std-free `accesskit_bridge.hpp`: SetWindowSubclass, WM_GETOBJECT → placeholder root then
  full tree next update, WM_SET/KILLFOCUS, requests via mutex queue → `take_requests()`; non-Windows throws).
  `gfx_require_accesskit()` (accesskit-c 0.23.1 zip 67 MB, SHA-256 35b7ca8a...043f; `-DFETCHCONTENT_SOURCE_DIR_GFX_ACCESSKIT_C`
  reuses an extracted copy). Fixed: `TextEditor::reset()` keeps storage (edit starts allocated); platform
  make_input_schema unused-lambda warning with no contexts. Gotchas: a new window takes the focus (tests focus the first on
  frame 2); AccessKit Invoke = FOCUS then CLICK in one frame; `native_handle().get_if<>()` dangles (copy the handle first);
  bash heredocs break on apostrophes in this shell (write scripts with the Write tool).
- **Fix: the UI Automation platform test's hang in full parallel runs (2026-11-02)** — cause (UIAutomationCore disassembled
  with gdb; no PDBs): `IUIAutomationInvokePattern::Invoke` first brings the element's window to the foreground **on the client's
  thread**; when the window is not in front and `SetForegroundWindow` is refused (foreground lock: another process's window in front,
  the user active — a parallel CTest run), UIA's fallback takes `GlobalAddAtomW` as a hotkey id, `RegisterHotKey(NULL, id, 0, vk)` for
  vk 0xB9.., injects that key with SendInput, then loops `MsgWaitForMultipleObjects(0, …, 2000 ms, QS_ALLINPUT)` → **`GetMessageW` with no
  timeout** until `WM_HOTKEY`: when the wait reports input the `GetMessageW` does not return, the client blocks for good (both saved
  hangs: client at that GetMessageW, 0x7ff89be59862, which gdb names `WindowPattern_WaitForInputIdle+1152402`; the main thread kept
  pumping). Not reproducible unattended (window in front, foreground lock off while the user is idle: the fallback returns at
  once); reproduced deterministically under gdb (second window steals the foreground, the hotkey's key replaced, the first wait forced
  to report input): hangs before, passes after. Fix (test only): `ClientState` on the heap (thread id, step, done, result); after
  `CLIENT_NUDGE_AFTER` 5 s the main loop posts `WM_NULL` to the client's thread every `CLIENT_NUDGE_INTERVAL` 3 s (ends GetMessageW;
  UIA's next 2 s wait times out; Invoke goes on: FOCUS + CLICK, 7.6 s); after `CLIENT_LIMIT` 90 s it fails naming the client's step
  and detaches it. The earlier diagnosis (§9: client "blocked in Invoke() on a call only the window's procedure answers") was this
  same wait. A real screen reader runs with UIAccess (foreground rights) and does not take that path.
- **UI sample and documentation (U10 as built, 2026-10-19)** — docs/ui-design.md §B "U10 as built" (5 deviations).
  `examples/ui_editor/ui_editor_example.cpp` (+ CMakeLists: 3 atlases editor_latin/hebrew/arabic, MTSDF 32/4, explicit
  code point ranges + REQUIRE_ALL_CHARACTERS, EMBED modules ui_editor.*_font): main thread = platform + InputSystem
  (`make_input_schema(ui_navigation_actions(), ui_gamepad_navigation_context())`) + UiContext; `FramePacket{UiDrawDataLease,
  background, squares, recreate_swapchain}` through a one-packet `Mailbox` to a render thread (FrameTimeline,
  FrameCommandPools, WindowSwapchain acquire/present, `request_recreation()`, squares via clear_attachments, UiRenderer).
  Editor: main menu bar with global shortcuts (Ctrl+N/D, Delete, Ctrl+S/O/Q), dock_builder default layout, text panel
  (SDF preview rotated/outlined/shadowed), inspector, sortable objects table, statistics, About modal, accessibility
  adapter. Options --sweep (Lissajous 1:3 every SWEEP_FRAMES 120, **simulated clock 1/60 s** incl. frame times shown),
  --check-allocations (global operator new; `AllocationScope` thread_local flag; `counted_allocation()` noinline for gdb
  breakpoints; prints the first 10 allocating frames), --warm-up (60), --layout. CTest `UiEditorExample.{SDL3,GLFW}`:
  `--frames 600 --warm-up 360 --sweep --check-allocations --validation` (Debug allocates at frames 122, 124, 172, 292 then
  never; deterministic). Library fixes found by it: text_layout.cpp **RETAINED_FRAMES 30** (stale retained entries are fit
  candidates too — the oldest 16 of each list — and replaced before free entries; before, a text found again in a later
  frame stayed retained for good and short entries grew); context.cpp publication **in turn** (slot published longest ago,
  else the other) and **keyed storage** (`window_list_key()`: BACKGROUND/DOCK_OVERLAY/MODAL_DIM/FOREGROUND_LIST_KEY, then 2
  per window) instead of the first free slot and position-based swaps. API: `UiFrameStatistics::text_layouts`. Docs:
  README ("UI: a render thread", editor in Examples), THIRD_PARTY_LICENSES.md (new), architecture.md §6 UI library (9 new
  diagrams; all 22 render in Mermaid 10.9.1 + 11.4.1: `style` is a reserved node id; long LR chains are unreadable —
  use subgraphs with `direction TB` linked as wholes), U9 section mojibake repaired. Finding then not fixed: the Vulkan
  backend allocated std::vectors per copy/blit/resolve/clear_attachments/AS build (fixed by the next item).
  Debugging allocations: gdb -batch with `break counted_allocation` + `commands bt 14; continue` (scratchpad
  allocations.gdb, summarize_sites.py).
- **Follow-up after U10: Vulkan command recording without allocations (2026-10-19)** — vulkan_commands.cpp: every per-call
  conversion writes into storage the VulkanCommandBuffer owns: `reuse(vector, count)` (clear + reserve: grows only when a
  command is larger than every one before) for buffer copies, buffer↔image copies (one array), image copies, blits,
  resolves, clear attachments + rectangles, AS property queries; `m_label_name` (std::string assigned) for debug label names;
  AS builds: `geometry_count()` + `build_geometry(..., span geometries, span ranges)` → VkAccelerationStructureBuildGeometryInfoKHR
  (struct BuildGeometry with 3 vectors removed); the command buffer resizes `m_build_geometries/ranges/informations/
  range_pointers` once per command (each build's geometries follow the previous build's). `Device::acceleration_structure_
  build_sizes()` uses `SmallArray<T, 16>` (inline storage, heap only above 16 geometries). Test executable
  **gfx_vulkan_allocation_tests** (tests/graphics/vulkan/command_allocation_test.cpp: global operator new counted while
  recording only — submissions not counted; 4 warm-up + 60 counted frames, 1..4 regions in turn; readbacks check every
  conversion): VulkanCommandAllocationTest (transfers + clear_attachments in a 4x MSAA pass + label), VulkanAcceleration
  StructureAllocationTest (RAY_QUERY: 1..4 bottom-level builds of 1..4 geometries, sizes queried every frame, a top level,
  compacted-size queries; skips on Intel UHD). Before the fix: 540 and 2730 allocations in the 60 counted frames. Gotcha:
  the replaced `operator delete` functions are `[[gnu::noinline]]` — inlined into an optimized caller, GCC sees free()
  release operator new's memory (-Wmismatched-new-delete, an error in Release; text_allocation_test happens not to hit it). Still
  allocating: breadcrumb labels (opt-in GPU_CRASH_MARKERS: the strings must outlive the GPU work); **Queue::submit at
  ≥ CREATION** (order_timeline_batches' local `unresolved`/`promised` vectors, VulkanDeleter::collect's `ready` vector) —
  fixed by the follow-up on submissions below. Worktree builds: the app's sync tool refused (pinned origin to confirm in Help →
  Troubleshooting); fast-forwarded with `git merge --ff-only main`; configured with `-DFETCHCONTENT_SOURCE_DIR_<NAME>=
  <main>/build/debug/_deps/<name>-src` for the 16 downloaded dependencies (the deeper path makes 4 compile-failure tests warn
  about CMAKE_OBJECT_PATH_MAX; they still pass).
- **Fix after U10: text fields slowed down while edited (2026-10-24, reported by the user)** — typing a long line in the
  editor's text box made every frame slower, until a click elsewhere. Cause: `caret_position()` called `cluster_end()`
  (a pass over the line) for **every glyph** of the caret's line: O(g²), and the field asks for the caret every frame while
  edited (at the line's end no glyph matches: the whole quadratic walk; not editing asks for offset 0, matched at once).
  `hit_test()` was O(g²) too (clicks, drags, Up/Down). text_layout.cpp: caret = one pass (largest cluster ≤ offset, smallest
  cluster > offset = its end) + one pass for its extent; hit test = one pass over **groups of adjacent glyphs of one cluster**
  (clusters monotonic within a run) + one pass for the winner's end; `line_of()` binary search (selection drawing called it
  twice per line). Measured with UiHarness (one line, editing, Debug): 3264 bytes 24.2 → 1.36 ms per frame (= not editing).
  Test `TextLayoutTest.CaretsAndHitTestsMatchTheStraightforwardSearch` (the old algorithms as references: every offset and
  x every 0.25 px on every line, Latin ligatures/marks, Hebrew points, Arabic vowels, bidi, wrapping, RTL paragraphs, basic
  shaper: exact equality). Not changed: the field draws every glyph of its text (clipped by the scissor), linear.
- **Follow-up after U10: Vulkan submissions without allocations, the editor's render thread counted (2026-10-24)** —
  vulkan_queue.cpp: `order_timeline_batches(batches, operation)` (now void, non-const) fills the VulkanQueue's
  `m_unresolved_waits` / `m_promised_signals` (cleared + refilled under the native queue's mutex, like m_submits);
  `record_timeline_batches(batches)` copies them into `NativeQueue::unresolved_waits` with `assign()` (storage kept; gfx
  queues sharing a native queue each order in their own arrays); bind_sparse adapted. **VulkanDeleter**: `std::deque<Pending>`
  (a node allocated every ~3 enqueues: Pending = 168 bytes) → ring `std::vector<Pending> m_pending` + `m_oldest` +
  `m_pending_count` (written under m_mutex), doubling from 64 only when full; `take_oldest()` moves the function out and
  empties the slot; `collect()` runs the ready deletions **one at a time** (lock, check the oldest against the completed
  values read first, take, unlock, run) for at most the count pending when it started (deletions enqueued meanwhile — even by
  a deletion — wait for the next collection, as before; no `ready` vector); `run_all()` the same without the check.
  `std::move_only_function` stores a callable inline up to 24 bytes (3 pointers) when nothrow-movable — larger captures
  allocate when the caller builds it (by design, not per frame). Checked and allocation-free per frame: present
  (`m_present_waits`), FrameTimeline, FrameCommandPools, fences/timeline waits and signals, WindowSwapchain acquire/present.
  Still allocating: `bind_sparse()` (its local wait/signal/bind vectors, per call), swapchain recreation (resize).
  Test `VulkanSubmissionAllocationTest.SubmissionsWaitsAndDeletionsAllocateNothingAfterTheFirstFrames` (in
  gfx_vulkan_allocation_tests; whole frames counted after 4 warm-up frames: FrameTimeline + FrameCommandPools on the graphics
  and compute queues, compute fill → handoff semaphore + fence, 1..4 graphics batches chained by a timeline semaphore, the
  first also waiting for a value the CPU signals after the submission (an unresolved wait), the last signaling the frame;
  1..4 deletions per frame + 100 before the first frame (ring grows); checks values, the last frame's words and FIFO order of
  every deletion): old code 440 allocations in 60 frames on both GPUs, new 0. CTest **`VulkanAllocation.FirstPhysicalDevice`**
  runs the executable with GFX_TEST_PHYSICAL_DEVICE=0 (Intel here: one hardware queue shared by every queue type).
  Example: `--check-allocations` counts the render thread's **whole frame** (take, acquire, begin_frame, record, submit,
  present) into `g_render_allocations`, the UI into `g_ui_allocations` (`thread_local std::atomic<std::uint64_t>* t_counter`;
  `AllocationScope{counter, counted}`; `counted_allocation(counter)` still the breakpoint); frame lines, statistics window
  and last line show both. Old submission code: 240 on the render thread in 240 counted frames (1 per frame: `promised`
  with the frame signal) + 15 in the UI (the statistics line changing); new: 0 + 0 with SDL3, GLFW, NVIDIA and Intel
  (`--device 0`). Docs: README editor paragraph, ui-design.md §B "Follow-up after U10: the render thread's whole frame
  counted". Worktree: the app's sync refused again after the user confirmed the origin; `git merge --ff-only main` worked.
- **Physics foundations (PH0 as built, 2026-10-24)** — docs/physics-design.md §B "PH0 as built" (6 deviations). Core
  `gfx.core.math` (math.cppm, not in the gfx.core umbrella): Vector3 (12 B, scalar), Vector4/Quaternion/Matrix4 (alignas 16),
  Matrix3, YawPitchRoll, Transform; right-handed, column vectors, column-major, Hamilton quaternions stored x,y,z,w,
  yaw/pitch/roll intrinsic Y-X-Z. `if consteval`: own square_root (Newton in double) + series trigonometry at compile time;
  run time = <cmath> + **cglm 0.9.6** (static inline in the GMF, `CGLM_ALL_UNALIGNED`, std::bit_cast to Native* arrays;
  `-Wno-expose-global-module-tu-local` on math.cppm only) ; batches transform_points/transform_vectors/multiply_add on
  **SIMDe 0.8.2** kernels in plain TU math_kernels.cpp (SIMDe headers include <stdio.h>/<memory>). `GFX_SIMD_INSTRUCTION_SET`
  SSE2/AVX2/NATIVE → `gfx::simd_options` (PUBLIC on core, `-ffp-contract=off`: scalar = SIMD bits). `source/physics/`
  (GFX_BUILD_PHYSICS): target `gfx::physics_common` (enums generated by scratchpad physics_enums_ph0.py: 22 enumerations incl.
  PhysicsSubsystem, PhysicsCapability, LayerMask 64-bit (NAMES has no NONE: ENUMERATOR_COUNT is for sequential enumerations
  only); handles: 17 tags, concepts CollisionObjectHandle/ConstraintObjectHandle/CameraObjectHandle (the request's names are
  the aliases); errors: PhysicsError, throw_unsupported → core BackendCapabilityError, QueryFailure/QueryResult;
  primitives partitions plane, aabb, sphere, obb, ray, segment, convex_hull (View/Fixed/owning + box_hull), frustum
  (from_matrix Gribb-Hartmann, reversed depth, infinite far = plane without direction), convex_shape (concept), intersection,
  batch (classify(frustum, span boxes/spheres) on SIMDe primitive_kernels.cpp, same op order as scalar)). Decoupling:
  `gfx_require_decoupled()` (cmake/GfxDecoupling.cmake, deferred link-closure walk via EVAL CODE + DEFER, tokens matched in
  generator expressions) + `GfxCheckModuleImports.cmake` CTest scan. Tests: tests/physics (gfx_physics_common_tests 20, module
  gfx.tests.physics_support: PhysicsHandles issuer, perspective(), reversed_infinite_perspective(), box_frustum(), Generator),
  PhysicsDecoupling.{SourcesImportOnlyCoreAndPhysics, ForbiddenImportsAreFound}, compile-failure
  PhysicsHandlesOfDifferentKindsDoNotCompare, ConvexShapesNeedAMargin; MathTest.* (8) in gfx_core_tests.
- **Camera (PH1 as built, 2026-10-24)** — docs/physics-design.md §B "PH1 as built" (7 deviations). Target `gfx::camera`
  (source/physics/camera, PUBLIC gfx::physics_common; gfx_require_decoupled also forbids gfx_physics): modules `gfx.camera`
  (umbrella), `gfx.camera.interface` (re-exports core math/types/errors + physics enums/errors/primitives; partitions
  :projection (values + constexpr matrix functions, camera_problem), :camera (abstract Camera; library code non-virtual on
  top of virtual state/setters/matrices), :controller), `gfx.camera.factory`, private `gfx.camera.backends.standard`
  (StandardCamera recomputes every matrix + frustum per change; FreeFly/FirstPerson/Orbit controllers, classes in their
  .cpp). Camera enumerations in physics enums.cppm, namespace gfx::camera (generator scratchpad physics_enums_ph1.py: run
  it then convert the output to CRLF). One depth formula (A, B solved from the convention's near/far depths; infinite =
  limit); +Y down negates the y row and camera_frustum swaps BOTTOM/TOP back. Gotchas: `near`/`far` are empty macros in
  <windows.h> (members are near_plane/far_plane); inf - inf is not a constant expression in GCC (is_finite by comparisons);
  `std::get<>(object->description())` binds to a temporary (-Wdangling-reference caught it: copy instead); a member
  function `rotate`/`classify`/`projection_matrix` hides the free one inside Camera members (qualify gfx::rotate,
  physics::classify, camera::projection_matrix). GfxCheckModuleImports.cmake fixed (a prefix longer than the module broke
  SUBSTRING). Tests: gfx_camera_tests (16), PhysicsDecoupling.CameraImportsNoPhysicsInterface,
  PhysicsDecoupling.CameraImportsOfThePhysicsInterfaceAreFound (fixture decoupling_fixture/camera).
- **Shapes and narrow phase (PH2 as built, 2026-10-24)** — docs/physics-design.md §B "PH2 as built" (6 deviations). Target
  `gfx::physics` (source/physics; forbids gfx_camera too). `gfx.physics.shapes`: :convex (Sphere/Capsule/Cylinder/Cone/Box
  (+radius)/TriangleShape, supporting_face → SupportingFace polygons CCW, concept FacedConvexShape), :hull (HullView,
  FixedHull, consteval convex_hull<V,F,I>(points) = constexpr quickhull in double with transient std::vectors, HullShape::
  from_points; SIMD support kernel shape_kernels.cpp ≥ 16 vertices), :mass (MassProperties, covariance method, transformed,
  combined, principal_axes Jacobi), :static_bvh (StaticBvh, item boxes tested, stack 64), :mesh (TriangleMeshShape with active
  edges + two_sided; HeightFieldShape over std::mdspan, active edges on demand), :shape (Shape = variant in ShapeKind order,
  CompoundShape with shared_ptr<const Shape> children, make_shape, convex_bounds). `gfx.physics.narrow_phase`: :contact
  (ContactFeature 3×u32, ContactPoint, ContactManifold normal first→second, CollisionSettings, reduce_contact_points,
  contact_features packing), :gjk, :epa (fixed storage), :clipping (face_manifold, point_manifold, contact_manifold), :analytic
  (sphere/capsule/box pairs, SAT box–box and triangle–triangle), :convex (collide_convex compile-time dispatch,
  collide_convex_general, convex_distance), :collide (collide(ShapeInstance…) with compounds, convex vs triangles one-sided +
  active-edge correction, triangle pairs, normal merging; ContactCollector; shape_distance), :manifold_cache (ManifoldKey,
  ManifoldCache pimpl: update → solve → store → end_step). Enumerations added: GjkStatus, EpaStatus, ContactAlgorithm;
  constants MAXIMUM_FACE_VERTICES, NO_SUB_SHAPE, MAXIMUM_GJK_ITERATIONS, MAXIMUM_EPA_VERTICES/FACES, DEFAULT_ACTIVE_EDGE_COSINE
  (generator scratchpad physics_enums_ph2.py; convert its output to CRLF). Tests gfx_physics_tests (22; the seam test fails
  with the active-edge correction disabled — checked). Gotchas: gtest macros split on commas inside braces (wrap the
  statement in parentheses); a join_view of prvalue ranges is not const-iterable (take ranges by forwarding reference);
  inf - inf is not constant (compare with ±FLT_MAX); Move-Item keeps old timestamps (ninja then skips a restored file: touch
  it).
- **Spatial structures and broad phase (PH3 as built, 2026-10-24)** — docs/physics-design.md §B "PH3 as built" (6
  deviations). `gfx.physics.tasks` (TaskScheduler::parallel_for(count, minimum_range, TaskFunction = std::function) +
  concurrency(); InlineTaskScheduler; ThreadTaskScheduler: jthreads, atomic range counter, caller participates and returns
  only when done == total && active == 0 — a finished worker could otherwise steal the next loop's first range).
  `gfx.physics.spatial`: :structure (SpatialStructureConcept with KIND; spatial_detail::ProxyStore<Payload> : HandleIssuer,
  CellMap open addressing with backward shift, bounds_of(ray), everything()), :bvh (Box2D-style dynamic tree, AVL Balance;
  bvh.cpp), :loose_tree (LooseTree<Dimensions, Plane, Depth, float Looseness>, aliases Octree<>, Quadtree<>; per-level
  CellMaps; level 0 = too large/outside), :bsp (axis-aligned SAH planes, cut proxies stay at node, rebuild after n changes or
  when a split passes 2·bit_width(n/8+1)+4 — sorted inserts made a 48-deep chain before; bsp.cpp), :uniform_grid
  (UniformGrid<float CellSize>, canonical cell = smallest corner of the overlap, > 64 cells → large list), :sweep_and_prune
  (SweepAndPrune<Axes 1|3>), :broad_phase (CollisionFilter + should_collide, BroadPhasePair, BroadPhaseDescription,
  SpatialBroadPhase<Structure> : HandleIssuer — filters by collider slot; serial = structure.pairs(), parallel = per-proxy
  queries kept by smaller collider, buffers per task, sorted; new/ended by set_difference); DefaultBroadPhase,
  FlatWorldBroadPhase. Tests spatial_test.cpp (typed over 7 structures vs brute force) + broad_phase_test.cpp (12 new in
  gfx_physics_tests). Gotchas: gtest EXPECT_* macros split template arguments with commas (wrap in parentheses);
  std::move_only_function<…const> could not be called through a const reference here (GCC 16): TaskFunction is std::function.
- **Interfaces, null backend, threading (PH4 as built, 2026-10-25)** — docs/physics-design.md §B "PH4 as built" (9 deviations).
  Targets split: **`gfx::physics_components`** (shapes, narrow phase, tasks, spatial, interface, world framework) and
  **`gfx::physics`** (umbrella `gfx.physics`, `gfx.physics.factory`, private `gfx.physics.backends.null`); cache variable
  **`GFX_PHYSICS_CUSTOM_BACKEND_TARGET`** names a target whose module `gfx.physics.backends.custom` exports
  `custom_backend::unavailable_reason()` / `create_physics_world(description)` (factory CUSTOM; checked in a separate build dir with
  a scratch backend via CMAKE_PROJECT_INCLUDE + cmake_language(DEFER)). `gfx.physics.interface` (source/physics/interface/:
  :descriptions, :object (PhysicsObject : HandleIssuer), :objects (Collider, RigidBody, Joint, Trigger, SoftBody), :pipeline
  (BroadPhase + SpatialBroadPhaseComponent<S>, NarrowPhase + GjkNarrowPhase, Solver kind only, Integrator + IntegrationState),
  :world (PhysicsWorld; queries noexcept with default QueryOptions)); interface.cpp's throwing definitions **generated** by the
  scratchpad physics_interface_defaults.py (`defaults <out>`), whose `test <out>` mode generates the Bare* classes of
  tests/physics/interface_default_test.cpp from the same list. **`gfx.physics.world`** (source/physics/world/): `SteppedWorld`
  (final) composes a **`SteppedWorldBackend`** (identity, pipeline, check(edit, RecordedWorld) at record time, apply(edits,
  pending), simulate(seconds, pending), optional own queries returning std::optional, replace_* throwing); :edits (`WorldEdit`
  variant of 45 `edits::` structs), :snapshot (Rigid/Collider/Joint/Trigger/SoftBodyRecord {handle, configuration, state,
  configuration_changed}, WorldSnapshot, `find(snapshot, handle)` in snapshot.cpp — lookups out of interfaces, defect 10),
  internal :state (WorldShared : HandleIssuer = edit mutex, recorded edits, SlotLists, body recordings for cascades,
  published snapshot + shared_mutex, `backend` pointer null once the world is gone; `SteppedWorld::Implementation` (public
  nested name, opaque) = backend, pending snapshot, released lists, query Bvh, handshake atomics, jthread worker; QueryScope).
  Units stepped_world.cpp (recording, cascading destruction, RecordApplier, masses = unit-density shape mass × density moved,
  move_kinematic → velocities, publish copies whole records only when configuration changed or the slot changed hands),
  world_objects.cpp (Stepped* objects, WorldLink weak_ptr), validation.cpp, world_queries.cpp (abstraction engine: BVH over
  published collider boxes + narrow-phase queries, ties to the smaller handle, keep_smallest into caller spans), snapshot.cpp.
  Narrow phase `:queries` (ray_cast_shape, cast_shape, shapes_overlap, closest_point_on_shape: conservative advancement stopping
  0.5e-4 short of the plane; NEAR_DISTANCE 1.6e-3 + a probe PROBE_REACH further before trusting a normal that turned away);
  spatial `:spatial_structure` (SpatialStructure, SpatialStructureAdapter, make_spatial_structure). **GJK/EPA robustness fixed**
  (found by the new random tests, 10x sweeps and other seeds): GJK slivers (`is_sliver`: volume < 1e-4 · longest edge³ → the
  nearest face decides; bound replaced by a rounding-error one in sandbox S4), EPA restarts from a sliver, starts from the axis octahedron when the origin is on the start's boundary,
  visibility tolerance 1e-5 (expanded face always visible), monotone-distance guard keeping the best face. Gotchas: a member
  `joint_bodies` hid the free function inside WorldShared (qualify `physics::joint_bodies`); CTAD `std::array{std::array<...>{}}`
  copies the inner array (name the type); python heredocs in this shell turn `\\n` meant for C++ into real newlines — write such
  patch scripts with the Write tool (raw strings). Tests: gfx_physics_world_tests (15, recording backend in module
  gfx.tests.physics_world_support: logs edits with step + target + velocity value, Euler integration, breaks finite-threshold
  joints, contacts from overlapping boxes, refuses six-DOF and meshes on moving bodies, hold/release/fail controls),
  gfx_physics_tests + ShapeQueryTest (5), run-time spatial structures, GJK sliver regression (hex-float poses).
- **Box3D backend (PH5 as built, 2026-10-25)** — docs/physics-design.md §B "PH5 as built" (9 deviations). Box3D (MIT, alpha)
  at **main f36d061b** (user's choice over v0.1.0; archive 2,884,055 B, SHA-256 b035dce6997edccc89e17b74ffc18cadc0c2318ecdacfcf5fa5173b824df17ed),
  `gfx_require_box3d()` (static subproject, alias gfx::box3d), option `GFX_PHYSICS_BACKEND_BOX3D` → GFX_WITH_PHYSICS_BOX3D_BACKEND.
  Box3D's C headers are fine in a module GMF next to `import std`. Module `gfx.physics.backends.box3d` (private file set):
  internal partition `:backend` (Box3dBackend : SteppedWorldBackend, HandleIssuer; entries per body/collider/trigger/joint by
  slot, reverse tables by Box3D index1 (ShapeOwner {collider, trigger, child}), touching pairs and trigger overlaps in
  unordered_maps keyed by two slots, TaskBridge), units box3d_world.cpp (EditApplier visitor (friend), check(), apply → mass read
  back, simulate → capture bodies/contacts/triggers/joints, profile ms → seconds), box3d_shapes.cpp, box3d_joints.cpp,
  box3d_queries.cpp (C callbacks with a context struct; proxies for sphere/capsule/box/hull; nullopt → abstraction). Mapping:
  compounds = several shapes per body (dynamic convex compounds work); cylinders/cones = hulls of round_shape_segments (≤ 64);
  two-sided meshes = each triangle twice reversed; height fields in the body frame (quantized by Box3D); STAY synthesized;
  ROPE = 0 Hz spring + max length = length; STUB = spherical joint; joints' frames from the bodies' pending poses, kept to
  re-create on update/enable; breaking via Box3D joint events (destroy, BROKEN). New PhysicsCapability: ROUNDED_HULLS,
  LARGE_HULLS, POSED_HEIGHT_FIELDS, WIDE_JOINT_LIMITS (generator scratchpad physics_enums_ph5.py; write its output with CRLF and
  no printing of non-ASCII to the console: cp1252). Framework: `check_world_description()`, RecordedWorld::body_colliders()/
  collider_shape() (+ WorldShared::collider_shape_pointers). **TaskScheduler::start()/finish()** (TaskTicket, StartedTask;
  ThreadTaskScheduler queues for workers, finish runs queued work while waiting) for Box3D's enqueueTask/finishTask
  (Box3D tolerates tasks run inline, out of order or with fewer threads). **PH3 race fixed**: a worker woken late for a
  finished loop joined the next with the old range count → done overshot → parallel_for hung (found by --gtest_repeat; workers
  now join only while `task != nullptr`). Gotchas: `b3GetMaxWorldCount()` is a high-water mark (use B3_MAX_WORLDS); helpers in an
  anonymous namespace hide the partition's overloads of the same name (using-declarations); an if-init variable is in scope
  across the whole else-if chain (-Wshadow). Tests gfx_physics_box3d_tests (12) + TaskSchedulerTest.StartedWork...
- **Integrators and soft bodies (PH6 as built, 2026-10-25)** — docs/physics-design.md §B "PH6 as built" (9 deviations). Module
  **`gfx.physics.dynamics`** (source/physics/dynamics/, in gfx::physics_components, re-exported by gfx.physics.world): `:integrators`
  (SemiImplicitEuler/Verlet/RungeKutta4/Xpbd Integrator + make_integrator; predict() writes the start positions into previous_positions;
  multiply_add batch when every state moves), `:presets` (cloth_preset/cloth_particle, rope_preset, tetrahedral_box (Kuhn 6 per cell),
  volume_preset, pin_to_world(description, particle) / (particle, point), pin_to_body, add_long_range_attachments → TETHERs),
  `:soft_body_solver` (SoftBodyModel: rest values, greedy colors 64 at a time, tethers apart; CoupledBody, CoupledCollider,
  SimulatedSoftBody, **BodyCorrection** {impulses, translation, rotation}, XpbdSoftBodySolver: per soft body, sub-steps of one iteration:
  predict, kinematic pins, colors (≥ 512 on the scheduler, ranges 128), tethers, pins, contacts (sphere/capsule/box analytic, others via
  closest_point_on_shape, meshes behind = inside, compounds' leaves) + Coulomb friction + **pre-stabilization** (start overlap → no
  velocity: else a particle starting in a shape flew 0.5 m), self pairs (hashed grid at step start), v from positions, damping
  (1 − d)^h), internal `:xpbd_math` (six_volume, Bridson dihedral + gradients = −bending modes). **Coupling**: soft step after the backend's;
  bodies interpolated start→end pose; dynamic bodies = proxies taking part of each correction by inverse mass at the point (locks); the
  backend gets BodyCorrection (impulses alone made a 4 kg box on a 0.2 kg rope gain energy: it rose at 3.9 m/s). Framework:
  `SteppedWorldBackend::simulates_soft_bodies()` (false: the framework steps them; recording test backend true by default,
  make_recording_world(description, true) for the framework's) and `apply_soft_body_corrections()` (default: records);
  `PhysicsWorld::soft_body_integrator()` / `replace_soft_body_integrator()` (generator scratchpad physics_interface_defaults.py has them);
  Box3D: soft bodies accepted, corrections via b3Body_SetTransform + center impulses, sleeping bodies woken only above the sleep speed.
  Interface: SoftBodyConstraintKind += DIHEDRAL, TETHER (generator scratchpad physics_enums_ph6.py writes CRLF itself);
  SoftBodyConstraint::rest_value optional; soft_body_constraint_particles(); SoftBodyParticle::velocity; a particle named twice refused.
  Gotchas: an anonymous-namespace helper `distance(kind, ...)` would hide math's distance (renamed distance_constraint); member
  throw_unsupported hides the free one inside SteppedWorld members (qualify physics::); bash heredocs with apostrophes fail → patch
  scripts via the Write tool (scratchpad patch_tool.py: patch(path, [(old, new)]) keeps CRLF). Tests gfx_physics_dynamics_tests (17),
  Box3dSoftBodyTest (4), SteppedWorldTest.TheFrameworkStepsSoftBodiesForBackendsWithoutTheirOwn.
- **Reference backend (PH7 as built, 2026-10-25)** — docs/physics-design.md §B "PH7 as built" (10 deviations). Interface `:pipeline`:
  SolverBody (COM, orientation, velocities, inverse mass, world inverse inertia (locks 0), linear freedom), SolverContact (manifold
  impulses in/out, friction, restitution, rolling impulse), SolverJoint (second NO_SOLVER_BODY = world; description or `user`;
  frames about COM; impulses per row; force/torque out — rows moving only the first body report the reaction), SolverStep,
  **Solver::solve**. **User constraints** (PH4's deferred item): ConstraintRow (ConstraintRowKind EQUALITY/INEQUALITY/MOTOR/SPRING,
  full Jacobian on both bodies, error), ConstraintFrame, UserConstraint (row_count, rows(first, second, rows) const noexcept),
  ConstraintDescription, Constraint object, PhysicsWorld::create_constraint (framework: edits Create/Destroy/SetConstraintEnabled
  appended to WorldEdit, ConstraintRecord, SlotList, cascades with bodies, checks; JointEvent::constraint, PhysicsErrorContext::
  constraint; Box3D refuses USER_CONSTRAINTS). SteppedWorldBackend::broad_phase_component()/narrow/solver/integrator (world's
  broad_phase() etc. return them); replace_* refused during steps. Constants MAXIMUM_CONSTRAINT_ROWS 18, NO_SOLVER_BODY, LINEAR_SLOP
  0.005, ANGULAR_SLOP 2°, MAXIMUM_LINEAR/ANGULAR_CORRECTION 0.2/8°, POSITION_CORRECTION_FACTOR 0.2 (generator scratchpad
  physics_enums_ph7.py, CRLF). **`SequentialImpulseSolver`** (`gfx.physics.dynamics:sequential_impulses`, units joint_rows.cpp,
  sequential_impulses.cpp): warm start, velocity iterations (joints then contacts; friction by the static cone — stick while the
  impulse fits μs·N, else μk —, rolling resistance, speculative normal impulses), Box2D v3 restitution pass, positions, NGS (slop,
  factor, clamps); **runs of equality rows (≤ 6) solved as blocks (Cholesky)**; colors by dynamic bodies (≥ 128 → scheduler);
  public **`joint_rows()`** with **exact angular Jacobians** (d(2v)/dt = Ω·(w e + v×e); 2 atan2(v, w) closed form). Backend
  `gfx.physics.backends.reference` (backends/reference/: reference.cppm, reference_backend.cppm internal `:backend`, reference_world.cpp,
  reference_contacts.cpp; always built; factory REFERENCE): components SpatialBroadPhaseComponent<Bvh>, GjkNarrowPhase,
  SequentialImpulseSolver, SemiImplicitEulerIntegrator (replaceable; a new broad phase gets every live collider); records are the
  truth (soft-body corrections reach it). Step: wakes + impulses; boxes (continuous stretched) → broad phase → narrow phase in chunks
  of 32 pairs (parallel, merged in order; resting pairs keep last step's manifolds) → manifold cache warm start → islands
  (union-find, smaller slot root) wake → **sub-steps** (SolverDescription::sub_steps: forces via the integrator, contact points
  moved with their bodies from body-frame surface points, solve) → records, cache, joint forces/breaking → sleep → contact BEGIN/
  HIT/END + contacts → triggers ENTER/STAY/EXIT. Findings: one 8-iteration solve per step left a 5-box stack rocking 2 cm (30
  iterations or 4 sub-steps: < 1 mm); determinant > 1e-9 called a 2 cm sphere's inertia singular (fixed to float's smallest normal
  in the solver, the soft-body proxies and the framework's default corrections); motors are second-relative-to-first (Box3D too).
  Gotchas: std::ranges::binary_search needs totally ordered values (use a projection); a bash heredoc broke on apostrophes again;
  CMake's discovery race (§6 defect 14) broke the Release build.
  Tests gfx_physics_reference_tests (15), gfx_physics_dynamics_tests + solver_test.cpp (3: Jacobians vs measured rates of every
  joint kind, elastic collision, hanging body), SteppedWorldTest.UserConstraintsAreRecordedAndGoWithTheirBodies.
- **Physics sample and documentation (PH8 as built, 2026-10-25)** — docs/physics-design.md §B "PH8 as built" (2 deviations).
  `examples/physics/physics_example.cpp` (gfx_physics_example, links gfx::physics + gfx::camera only): §C4 on the real API — floor,
  crate = compile-time hull `convex_hull<16, 10, 48>` (octagonal prism, static_asserts) falling from 4 m, 30 kg lid on a hinge
  (limits [−1.2, 0], breaks above 800 N), 24×24 cloth pinned at its top corners, trigger sphere; asynchronous steps on a
  ThreadTaskScheduler, cameras made during the first step (view camera also a constexpr CameraDescription checked by static_assert);
  10 printed checks (zone ENTER once + STAY, resting upright, hinge BROKEN in the landing step, pins, ABSTRACTION ray on the hull's
  face planes, BACKEND ray agrees, world_to_screen round trip, run-time = compile-time view_projection, frustum classes, map ray
  straight down); `--backend box3d|reference --steps --threads`; CTest `PhysicsExample.{BOX3D,REFERENCE}` (`--steps 240 --threads 4`,
  label example). Root CMakeLists adds examples/ whenever GFX_BUILD_EXAMPLES (windowed now checks GFX_BUILD_PLATFORM itself).
  **Found by the sample**: the reference reported the **last sub-step's** joint force, so a landing stopped within one sub-step never
  broke the hinge; now `m_joint_forces/m_joint_torques` summed over the sub-steps ÷ sub_steps (the step's average) for JointState and
  breaking (16 830 N at the landing; Box3D 6 357 N). Test ReferenceTest.JointsBreakUnderAShockWhateverTheSubSteps (fails on 4 and 8
  sub-steps with the old code — checked). Docs: README (libraries table + status, "## Physics" section with a usage snippet compiled
  with -Werror and run in a temporary target, Box3D vs reference capability table, example paragraph, threading rows, options,
  layout); architecture.md §7 Physics and camera (7 diagrams; Build and tests is now §8; all 29 render in Mermaid 10.9.1 + 11.4.1 —
  long subgraph titles overlap their first node in 11.4.1: keep them short; tall TB chains of subgraphs → `flowchart LR` with
  `direction TB` subgraphs); launch.json "gfx: Physics example" (input physicsBackend). QueryFailureKind::STEP_IN_PROGRESS comment
  fixed (returns at once; generator scratchpad physics_enums_ph8.py). Mermaid check page: scratchpad mermaid_check/index.html served
  by `python -m http.server 8765 --bind 127.0.0.1 --directory <it>` (?version=10.9.1 / 11.4.1; window.results).
  **Found by the full run**: duplicated test registrations (§6 defect 15, fixed: test lists emptied before discovery). Check the
  CTest count against the sum of the suites (`ctest -N` + Group-Object on the names) when it jumps.
- **Physics sandbox (S1 as built, 2026-10-25)** — new task (user, 2026-10-25: "a visual test combining all abstractions, for
  the physics simulation … where I can interact and see the physics … with graphics"); docs/physics-sandbox-design.md (answers:
  debug draw as a renderer-independent physics module; all features — interaction, scene presets, live controls, debug views; lit
  solids without shadows; CTest scripted pick/drag/shot; plan S1 debug draw → S2 skeleton → S3 interaction → S4 scenes + backend
  switch → S5 controls + debug views → S6 docs; defaults to validate: world on its own thread at 60 Hz + interpolation, drawing on
  the main thread, dragging = kinematic hand body + SPRING distance joint, backend switch rebuilds the preset). **S1**: module
  `gfx.physics.debug_draw` (source/physics/debug_draw/, in gfx::physics_components, re-exported by gfx.physics): `tessellate(shape,
  {segments 32})` → DebugMesh {DebugVertex position+normal, indices CCW outside, two_sided} or appended; revolved profiles (sphere,
  capsule, cylinder, cone; MeshBuilder winds triangles by their vertices' normals and drops zero-area ones), polytopes for boxes and
  hulls (faces; rounded: edge strips + corner patches in rings, arcs via face_arc() from the smaller face index → watertight with
  exact float equality), meshes/height fields flat, compounds recursive; `enclosed_volume()`; `DebugLines` (add_line/box(Aabb,
  Obb)/axes/arrow/cross/circle/contacts, DebugColor packed RGBA8, clear keeps storage). Tests DebugDrawTest (7, in
  gfx_physics_tests): closed by positions, on the surface via closest_point_on_shape, volumes vs formulas + Steiner (rounded box/hull)
  converging 32 → 128 segments; a single fan per rounded corner did not converge (found by the test design, replaced by rings);
  without the corner patches the tests fail (checked).
- **Physics sandbox S2 as built (2026-10-25)** — docs/physics-sandbox-design.md §C "S2 as built" (2 deviations: two passes —
  the UI pipeline has no depth format, a pipeline in a pass must match its depth attachment, so the MSAA+depth scene pass is resolved
  into the swapchain image and the UI draws in a second pass that LOADs it; `--capture <file.ppm>`). `examples/physics_sandbox`
  (gfx_physics_sandbox): module `physics_sandbox.renderer` (SceneRenderer: tessellate on first add(), Uploader → shared device-local
  vertex (6 words) / index buffers, per-frame TransientBufferAllocator instances (9 words: translation, quaternion, packed color,
  flags) + lines (4 words), one instanced draw_indexed per mesh sorted by (two_sided, mesh), cull BACK + front CCW with the camera's
  y_axis DOWN, D32 reversed depth GREATER_OR_EQUAL cleared 0, 4x MSAA transient targets recreated on resize, flags 1 grid / 2
  highlight), shaders mesh.vert/frag + line.vert/frag via gfx_add_shaders (module physics_sandbox.shaders; vertex shaders need
  GL_EXT_nonuniform_qualifier to index gfx_storage_buffers[]), module `physics_sandbox.scene` (Scene: world async on a
  ThreadTaskScheduler, deque<SceneBody>, advance(): finish the step begun last frame, run extra due steps at once, begin the next;
  drawn_pose = core `interpolate(Transform, Transform, alpha)`; build_showcase: floor + pyramid 21 + 6 convex kinds × 3 (hull built
  at compile time, compound dumbbell) + ramp + balls + height-field mound = 45 bodies), physics_sandbox.cpp (orbit camera via
  camera controller, mouse actions MOTION_X/Y AXIS_1D, ignored while ui.wants_mouse(); statistics panel; Noto Sans atlas via
  gfx_add_ui_atlas EMBED MODULE physics_sandbox.font). Gotchas: importing gfx (graphics) and gfx.physics with both using-directives
  makes `TaskScheduler` ambiguous (gfx::TaskScheduler for pipelines vs gfx::physics::TaskScheduler); core math already has
  `interpolate()` for Vector3/Quaternion/Transform. Visual check: `--capture` PPM → PNG with scratchpad ppm_to_png.py (stdlib),
  read with the Read tool; checked NVIDIA+SDL3+Box3D, Intel+GLFW+reference, Intel+SDL3+Box3D, 0 validation messages. CTest
  `PhysicsSandbox.{SDL3,GLFW}` (`--frames 240 --validation`); launch.json "gfx: Physics sandbox".
- **Physics sandbox S3 as built (2026-10-25)** — docs/physics-sandbox-design.md §C "S3 as built" (4 deviations: drag = spring-damper
  force at the grabbed point (4 Hz, ζ 1, × mass, + weight, ≤ 40 g; apply_force_at + spin damping torque) instead of hand body + SPRING
  distance joint (length-0 distance rows act along one line that flips, damp along it only); fly = FirstPersonController (FreeFly
  rolls with mouse look); `--capture-frame`; reference backend fixes). Module `physics_sandbox.interaction`: FrameCommands (pointer
  px, grab pressed/held/released, push, shoot, spawn, remove, toggle_fly, look, pan, fly, zoom) from `commands_from(InputFrame)` or
  the Script — same code; CameraRig (orbit + first person 8 m/s; back to orbit = target ahead at the orbit distance, yaw/pitch from
  camera.yaw_pitch_roll()); Interaction::update between steps (after Scene::finish(), before advance(): queries during a step return
  STEP_IN_PROGRESS) — ray_cast hover (highlight), grab/drag, shoot 60 m/s continuous ball, spawn 0.9 m off the surface, remove;
  Script (--script, FRAMES 420: grab top crate 60, drag to 150, shot 180, spawn 270, remove 300, fly 330–390; 6 checks; exit 1 on a
  failure). Scene: ShapeLibrary, spawn(), shoot() (≤ 40), remove_body(), find(), body_of(collider), contact events since
  clear_events(); build_showcase() → Showcase handles. Panel: summary + collapsing sections, ALWAYS_AUTO_RESIZE, plot overlay
  "slowest". Gotcha: count steps before finish() (advance() no longer completes them). CTest `PhysicsSandbox.SDL3` (Box3D) and
  `.GLFW` (reference) run `--script --validation`. **Found by it, fixed in the reference backend** (physics-design.md §B "Follow-up after
  PH8"): contact points moved between sub-steps and in the solver's NGS stage as body-fixed surface points → a spinning sphere's point
  turned away (separation +radius, never touching, sank); now kept on the shapes' cores + margins along the normal
  (`SolverContact::first_margin/second_margin`, `contact_margin(shape, sub_shape)` in reference_world.cpp); and touching = solver
  pushed at a point in any sub-step (`PairManifold::pushed`) or within the slop (a hit bounced off within one step was unreported).
  Tests SpinningBallsKeepTheirContactsUnderThem, HitsThatBounceOffWithinAStepAreReported (both fail with the old code — checked).
  Debugging gotcha: PowerShell passes `@'…'@` as an argument, so `python -I - … @'…'@` waits on stdin forever (write the script to a
  file).
- **Physics sandbox S4 as built (2026-10-26)** — docs/physics-sandbox-design.md §C "S4 as built" (5 deviations). Module
  `physics_sandbox.presets`: `Preset` (SHOWCASE, STACKS, DOMINOES, CHAINS, CLOTH, SOFT_VOLUMES, FRICTION, BOUNCING, TRIGGERS),
  `preset_information()`/`find_preset()`, `build_preset(preset, scene)` → PresetResult{view (target, distance, yaw, pitch),
  showcase}; refusals caught (`add_body_or`/`add_joint_or`: BackendCapabilityError → a substitute + `Scene::add_note()`
  "capability: the reason's first line; what instead", once each; Box3D refuses ROUNDED_HULLS, SEPARATE_STATIC_FRICTION,
  SIX_DEGREES_OF_FREEDOM_JOINTS). Scene: SceneSoftBody (surface triangles, or a sphere per particle; previous/current
  positions, `drawn_positions()`), SceneJoint (distance joints' anchors drawn as a cable), SceneTrigger (`inside` from ENTER/EXIT,
  `entered`, removed bodies' colliders dropped), notes, `add_floor()`, `palette()`; `add_body()` makes no body when a collider
  is refused. Renderer: `add_surface(key, indices, positions, color)` (indices stored once per key as a mesh without vertices;
  vertices + area-weighted normals written each frame into frame_data; `MeshPush::vertex_word`; one two-sided draw each).
  Program: Scene/Interaction in unique_ptrs, `build(preset, backend)` (finish, wait_idle, interaction/scene/meshes gone,
  rebuild, `CameraRig::aim()` at the view shifted left by PANEL_OFFSET 0.3 × distance — the showcase's target compensates, so
  its S3 view is unchanged); panel Scene section (preset combo, backend radio buttons, reset; R), Controls closed by default;
  `--preset`, `--tour` (TOUR_FRAMES 90 per preset × backend, `check_tour_stop()`: finite, above -1 m, under 30 m/s, steps taken;
  the lowest body or particle named). CTest `PhysicsSandbox.Tour` (first platform backend, validation; about 9 s in Debug).
  **Found by the tour, fixed in GJK** (physics-design.md §B "Follow-up after PH8: shallow overlaps of large shapes"): PH4's
  `is_sliver()` (volume < 1e-4 × longest edge³) called the tetrahedron of a cylinder resting 2.9 mm deep in the 100 m floor a
  sliver → "separated" with a normal pointing down → clipping on the floor's bottom face → pushed through (reference backend);
  now a sliver's volume is within 16 × (ε × largest coordinate × Σ face areas + ε × |e1||e2||e3|). Tests
  GjkEpaTest.ShallowOverlapsOfALargeBoxAreOverlaps, ReferenceTest.FallingConvexShapesStayOnTheFloor (both fail with the old
  test; 20 seed sweeps clean). Gotchas: PowerShell 5.1 `Set-Content -Encoding utf8` writes a BOM (strip it); a seed sweep
  needs a temporary Generator patch (env GFX_TEST_SEED_SWEEP, reverted after); ShapeQueryTest's "hits > 15" fails for some
  seeds by coverage only.
- **Physics sandbox S5 as built (2026-10-31)** — docs/physics-sandbox-design.md §C "S5 as built" (6 deviations). Module
  `physics_sandbox.controls`: SimulationSettings {paused, step_once, time_scale, gravity, solver, sleep, broad_phase
  (BroadPhaseChoice: BVH, OCTREE, QUADTREE, BSP, UNIFORM_GRID, SWEEP_AND_PRUNE, SWEEP_AND_PRUNE_3_AXES; `make_broad_phase()`),
  integrator (INTEGRATOR_CHOICES)}; SimulationControl (`adopt(scene)` = the new world's state counts as applied; `apply()` sends
  what changed between steps, gravity change wakes every dynamic body, BackendCapabilityError → the setting goes back + refusal kept);
  ViewSettings {wireframe, bounding_boxes, contacts, broad_phase, joints, coloring BODY/SLEEP/ISLAND}; DebugViews::capture() between
  steps (boxes, contacts_of per dynamic body deduplicated, structure_nodes colored by depth, joints' anchors/line/axis, islands =
  union-find over dynamic-dynamic contacts + joints) → DebugLines appended at draw time; `body_color()`; ControlScript (frames
  420–619 of `--script`: pause 420, single step 450, quarter speed 455–494, ball without gravity at (6, 5, 6) 496 then gravity back
  526, solver 8/12/4 at 557, octree + Verlet 560, every view + a ball-and-socket joint 570; 9 checks). Scene: `hold()` (paused:
  finish, alpha 1), `step_once()`; SceneJoint {kind, anchor_first/second in the bodies' frames, axis, cable, broken (JointEvents)};
  `world() const`. Renderer: wireframe pipeline (PolygonMode::LINE, cull NONE, depth tested no write, depth bias 2 / slope 1 toward
  the camera), push flag bit 1 → dark edges, the floor (instance grid flag) discarded; `SceneView::wireframe`,
  `SceneRendererStatistics::wireframe_draws`. Program: P / N keys, panel sections Simulation, Views, Step phases (per-phase plots),
  `--views <list>`, the usage comment brought up to date. **Library addition**: `SpatialNode` {box, depth, proxies}, `nodes(visitor)`
  on Bvh, LooseTree, Bsp, UniformGrid, SweepAndPrune (in SpatialStructureConcept), `SpatialStructure::nodes(NodeVisitor)`,
  `BroadPhase::structure_nodes(std::vector<SpatialNode>&)` (pure virtual + throwing default; BackendBroadPhase refuses; scratchpad
  physics_interface_defaults.py has the entry); tests SpatialStructureTest/N.NodesCoverEveryProxy (7), run-time structures, the
  reference octree after EachComponentCanBeReplaced, Box3D refusal. Gotchas: a const Scene needs `world() const` for contacts_of;
  `ENUMERATOR_COUNT` is `gfx::` (no using-directive in the example's anonymous namespace).
- **Physics sandbox S6 as built (2026-10-31)** — docs/physics-sandbox-design.md §C "S6 as built" (documentation only; every step
  of the sandbox plan is built). architecture.md: the sandbox in §1's diagram, §7.5 (slivers vs shallow overlaps, structures' nodes),
  **new §8 "The physics sandbox: every library in one window"** (8.1 modules diagram, 8.2 frame sequence diagram, 8.3 drawing
  flowchart, 8.4 CTest runs + the three library defects found), **Build and tests is now §9**; 32 diagrams render in Mermaid 10.9.1 +
  11.4.1 (scratchpad mermaid_check: copy architecture.md there, serve with `python -m http.server 8765 --bind 127.0.0.1 --directory`
  it, read `window.results` (wait until `window.results.results` exists) in the browser pane; 11.4.1 cut the subgraph title "scene
  pass: 4x MSAA, reversed depth" — keep subgraph titles to a few words). README: second physics snippet (DebugDrawing: meshes once per
  shape, boxes, contacts_of, structure_nodes) extracted from the README into a temporary examples/readme_snippet_check target
  (gfx::physics + gfx::project_options, -Werror), built, run ("1 mesh, 56 lines"), removed; layout entry; THIRD_PARTY_LICENSES: the
  sandbox embeds Noto Sans.
- **GPU XPBD backend G0 as built (2026-10-31)** — docs/gpu-xpbd-design.md §B "G0 as built" (5 deviations). Graphics:
  `DeviceFeature::SHADER_INTEGER64_ATOMICS` (on request only; Vulkan turns the 64-bit atomics off unless required) and
  `SHADER_MEMORY_MODEL` (automatic), `SubgroupOperation` bitmask + `DeviceLimits::subgroup_operations` / `maximum_storage_buffer_range` /
  `maximum_compute_shared_memory_size`, **`Device::enabled(DeviceFeature)`** (pure virtual; FakeDevice answers supports()); test
  shader wide_atomics.comp. **Intel RaptorLake has no 64-bit buffer atomics** (portable variant on real hardware). Physics enums:
  `PhysicsBackendKind::GPU_XPBD`, `GpuVariantChoice`, `GpuBodyFlag`, constants GPU_XPBD_* (workgroup 64, lock shift 8, shared
  memory 16384, storage range 2^27, storage buffers 64); workgroup size + flag bits reach shaders as **specialization constants**
  (ids 0–5, filtered by the module's reflected constants: the validator refuses undeclared ids). Option
  `GFX_PHYSICS_BACKEND_GPU_XPBD` (default OFF; build.py and presets ON), target `gfx::physics_gpu_xpbd` in source/physics/CMakeLists
  (graphics + physics_components); gfx_physics links it and drops `gfx` from its forbidden list then; import scan `EXCLUDE` +
  `PhysicsDecoupling.GpuBackendImportsOnlyPhysicsAndGraphics`. Module `gfx.physics.gpu_xpbd` (+ exported `:settings`; internal
  `:probing`, `:resources`, `:backend`; a partition cannot import its own primary interface), units gpu_xpbd/capabilities/
  gpu_resources/gpu_xpbd_world .cpp, shaders gpu_xpbd.glsl (typed aliases of bindless binding 3; `patch` is a GLSL keyword) +
  patch_bodies/xpbd_integrate/xpbd_velocity_update.comp. GpuXpbdBackend: CPU mirror of read-back values (exact), edits → 176-byte
  patches, one command buffer per step + timeline wait on the stepping thread, readback; **velocities from the substep's
  displacement and rotation vector** (difference of poses gained 0.16 % speed falling from 10 m in float32 — bit-identical to a
  CPU float32 simulation). G0 refuses colliders/joints/soft bodies/triggers naming their phase. Tests gfx_physics_gpu_xpbd_tests
  (18: 8 × 2 GPUs + fake-device capability error + factory).
- **GPU XPBD backend G1 as built (2026-10-31)** — docs/gpu-xpbd-design.md §B "G1 as built" (4 deviations). **`GpuPrimitives`** in the
  exported partition `gfx.physics.gpu_xpbd:primitives` (pimpl, gpu_primitives.cpp): `GpuSpan` {bindless index, first}, `GpuCount`
  {maximum, word}; reserve(maximum) before recording; exclusive_scan (reduce-then-scan, ≤ 3 levels of 512-word tiles, total, in place
  ok), reduce_bounds (boxes = 2 vec4), sort (stable, out of place: rank sort ≤ 4096 keys, else LSD radix 8 bits/pass: histogram with
  shared atomics digit-major → in-place scan → stable scatter ranking in shared memory; keys < 2^key_bits precondition), compact,
  dispatch_arguments; misuse → InvalidUsageError at record time; each call ends with a barrier. **Variants = two SPIR-V modules per
  pass** (`x.comp` / `x_subgroups.comp` wrappers around `x.glsl`, `#define GPU_XPBD_SUBGROUPS`): a module declaring subgroup
  capabilities is invalid on devices without them. Subgroup variant needs BASIC|ARITHMETIC + minimum subgroup size ≥ 8. Shader
  includes: common.glsl (extensions first, spec constants 0–8, typed bindless aliases), step.glsl (was gpu_xpbd.glsl),
  workgroup.glsl, primitives.glsl; `const float = uintBitsToFloat(...)` avoided (function `infinity()`). 1 M keys: ~3 ms RTX 5060,
  27–38 ms Intel (Debug + validation). Tests gpu_primitives_test.cpp (7 × 2 GPUs × 2 variants = 28; executable 46).
- **GPU XPBD backend G2 as built (2026-10-31)** — docs/gpu-xpbd-design.md §B "G2 as built" (5 deviations: a component, not yet
  in the world — colliders stay refused until G3; treelet *rounds* not top levels; annotations beside the nodes; rays now;
  pipelines per tree). **`GpuBvh`** (exported partition `:bvh`, pimpl gpu_bvh.cpp) on a GpuPrimitives: build = reduce →
  bvh_morton (30-bit codes) → sort 30 bits → bvh_hierarchy (Karras 2012, δ = common prefix, 32 + clz(i^j) on equal codes) →
  bvh_bounds (climb from leaves, acquire-release counters at queue-family scope, `#pragma use_vulkan_memory_model`, coherent
  views, bvh_climb.glsl) → treelet rounds (bvh_reset + bvh_treelet: γ = 7·2^r, one invocation per treelet, DP over 2⁷ subsets,
  written only when strictly cheaper) → FOUR_WIDE (bvh_wide: each node repeats the openings along its path from the root);
  refit = reset + bounds + wide; find_pairs (count pass, scan, write pass; within a tree only later leaves, pruned by the
  annotation's last leaf; between two trees); cast_rays (nearest box). Layout: 2n − 1 nodes (internal 0..n−2, then leaves), a
  child = index or GPU_XPBD_BVH_LEAF_FLAG | position, nodes read/written as uvec4 (`gpu_word_vectors` in common.glsl: index
  bits never through floats), annotation per node {leaves, last leaf, SAH cost}, header {leaves, root, GpuBvhFlag}; CPU
  `structure_nodes(header, nodes, out)`. Costs `precise` and associated C·A + (c1 + c2) everywhere → **GPU = CPU bit for bit**
  (the tests compare the Karras hierarchy, treelet rounds and four-wide nodes exactly). **The RTX 5060 driver lost writes to
  component 3 of `uvec4 a[3]` indexed at run time** (`a[axis][member]`) → four-wide passes gather per child and read rows via
  `lane()` selections. glslang checks constant array indices against a specialization constant's *default* (TREELET_LEAVES
  default 2). Measured (Release, no validation, 100 000 boxes): plain build 0.3–0.4 ms RTX 5060 / 3–6.5 ms Intel; a first
  treelet round +75–87 ms (SAH −5 % uniform, −20 % clustered; rays −26–39 %) → default 0 rounds for per-step trees; FOUR_WIDE
  default (pairs −38–59 %). Enums GpuBvhLayout, GpuBvhFlag; constants GPU_XPBD_MORTON_BITS,
  _BVH_LEAF_FLAG, _BVH_STACK_SIZE 64, _TREELET_LEAVES 7, _BVH_INTERNAL_COST 1.2, _BVH_LEAF_COST 1 (spec constants 9–15);
  record_pass() moved to :resources. Tests gpu_bvh_test.cpp (10 × 2 GPUs × 2 variants + measurement × 2 GPUs) on the shared
  fixture tests/physics/gpu_test.hpp (`GpuTest`, also used by gpu_primitives_test.cpp). PowerShell gotcha: piping a test
  executable into `Select-Object -First N` stops it when N lines are out (exit code 255): not a crash.
- **GPU XPBD backend G3 as built (2026-10-31)** — docs/gpu-xpbd-design.md §B "G3 as built" (5 deviations: a component, and
  **the world's colliders/trees wait for G5** (G2's report said G3; nothing responds to contacts before the solver); a manifold
  per candidate pair in place; the cache finds predecessors only (anchors G5, ages/events G8); one shader for every pair kind;
  triangles in G4). **`GpuNarrowPhase`** (exported partition `:narrow_phase`, pimpl gpu_narrow_phase.cpp): shape table
  (`add_shape` convex kinds → 48-byte records + hull vertices/faces (plane + first/count)/indices; meshes, height fields,
  compounds → BackendCapabilityError WORLD_OBJECTS naming G4; `upload_shapes(recorder)` re-uploads the whole table through a
  staging buffer; passes refuse a table not uploaded), `bounds()` (convex_bounds on GpuInstance {position, shape, orientation}
  = 32 B, grown), `collide()` (one invocation per GpuPair, GpuManifold 160 B at the pair's index; `to_contact_manifold()`),
  `match()` (contact cache: two stable radix sorts by pair — second then gathered first, empty manifolds sort last — binary
  search + feature compare → predecessor = manifold × 4 + point or 0xFFFFFFFF). Shaders port gfx.physics.narrow_phase
  operation by operation: narrow_phase.glsl (table, poses, support/supporting faces of 6 kinds, Minkowski, features,
  Manifold), gjk.glsl, epa.glsl (polytope corners packed 8 bits), manifold.glsl (clipping ping-pong, reduce, point/face/
  contact manifolds, general path), analytic.glsl; spec constants 16–38 (ShapeKind, ContactAlgorithm, limits, NO_SUB_SHAPE,
  shape_detail::FACE_ALIGNMENT/SIDE_ALIGNMENT/ROUND_FACE_VERTICES, GEOMETRIC_TOLERANCE, MAXIMUM_CLIPPED = 2·faces as its own
  constant). **Agreement**: 99.9 % of random pairs give the CPU's manifold at the pose (EPA within its convergence: 2.5°,
  2.5 cm, 2 mm), the rest the CPU's at a pose of either shape 1 µm–0.2 mm away (knife edges: support ties along a face normal,
  segments along side planes, EPA in deep curved overlaps); none disagrees; end to end (bounds → GpuBvh → pairs → collide)
  equals CPU brute force. Gotchas: glslang checks constant indices into arrays sized by a spec-constant *expression* as 1;
  GLSL reserved words half, input, output, centroid, shared, flat. Tests gpu_narrow_phase_test.cpp (6 × 2 GPUs + measurement
  × 2; AUTOMATIC variant only: the narrow phase has none).
- **GPU XPBD backend G4 as built (2026-10-31)** — docs/gpu-xpbd-design.md §B "G4 as built" (5 deviations: the CPU's StaticBvh
  uploaded, not built on the GPU (traversal order = the CPU's, so merges match); compounds descended in the narrow phase, not
  flattened, nesting ≤ `GPU_XPBD_COMPOUND_DEPTH` 4 per side (deeper → BackendCapabilityError at add_shape); collide() API
  changed; **CPU change `TRIANGLE_FACE_TOLERANCE` 1e-3** in TriangleShape::supporting_face (edge-on triangles took front/back
  from GJK rounding); ties allowed 0.25 % for triangle/children pairs). Shape table: 96-byte records (kind, flags bit 0
  two-sided, depth; first/count, second_first/second_count; first_node/item/box; size+margin; local bounds) + 11 arrays
  (vertices shared by hulls and meshes, hull faces/indices, mesh triangles uvec4 absolute vertices + active bits, nodes 32 B
  with absolute first, items, item boxes (2 vectors each: `first_box` counts boxes, not vectors — a bug found by the seam
  test), heights, height-field edges, children 32 B) named by a 3-uvec4 table buffer (`load_tables`). **collide(recorder,
  instances, pairs, count, GpuManifoldSpans{manifolds, ranges, total, capacity}, settings)**: narrow_phase_pairs.comp count
  pass → exclusive_scan → write pass (sub-pairs: 7 vectors, kinds CONVEX / CONVEX_TRIANGLE (| FLIPPED 0x100) / TRIANGLES;
  compound levels + resumable SoupCursors, CPU stack order) → narrow_phase_collide.comp (ONE call of collide_pieces: GLSL
  inlines every call — three call sites made it 5.5× slower on NVIDIA) → narrow_phase_merge.comp (merge by cosine, reduce,
  deeper names subs, stable insertion sort, rest emptied, ranges). GpuManifold 176 B (+ sub_shape_first/second);
  reserve(pairs, manifolds), reserved_pairs()/reserved_manifolds(). **`precise`** for the reduction's flat distances and
  areas and the merge cosine (fused multiply-adds left a residue where the CPU's cross(base, base) is 0: a duplicate point
  kept). Spec constants 39–45 (mesh/field/compound kinds, TRIANGLE_TRIANGLE, StaticBvh::MAXIMUM_DEPTH, compound levels,
  TRIANGLE_FACE_TOLERANCE). Agreement: CPU collide cases hold (seams, one-sided, ridge, table legs, mesh–mesh); random
  overlapping pairs with triangles/children 96–98 % at the pose, 1.6–3.5 % nearby, ≤ 3/4830 at ties (coincident points of
  neighboring triangles, manifolds sharing their deepest point, EPA on flat faces); end to end 2377 = 2377 contacts.
  Measured Release (no validation): 192k convex pairs 14.0 ms RTX 5060 (G3 13.9) / 87.7 ms Intel (G3 75.8); 32.2k
  triangle/children pairs (783k sub-pairs) 38.5 / 185 ms.
  Gotchas: `buffer` is a GLSL reserved word; bash heredocs still turn `\\n` into newlines (patch scripts via Write).
- **GPU XPBD backend G5 as built (2026-11-01)** — docs/gpu-xpbd-design.md §B "G5 as built" (9 deviations: **contact_damping_ratio
  not used** (ratio 10 → XPBD γ ≈ 25: a six-box column leaned 0.48 m, a 400-ball pile sank 0.57 m; contact_hertz = compliance);
  dynamic friction bounded as an IMPULSE μd·λ/h through the tangential inverse mass (Müller's literal form was mass× too strong);
  one speculative margin per step (world's + farthest motion from the CPU mirror); sleeping islands wake one contact layer per
  step; static_friction_speed unused; colors recorded = previous used + 2 (≥ 8) with replay; contact events/contacts_of in G8;
  shapes kept until the world ends; velocity_iterations respected (default 8 = costly)). Colliders accepted (any shape;
  `GpuNarrowPhase::check_shape()` refuses too-deep compounds at record time); backend keeps ColliderEntry per slot, shapes by
  address (+ shared_ptr kept), `update_colliders()` each step (GpuCollider 80 B: pose about the body's COM, body, shape, flags,
  group, filter words, material; moving/static lists; static signature bytes → static tree rebuilt only on change).
  **`GpuContactSolver`** (internal partition `:solver`, gpu_solver.cpp; owns GpuPrimitives, GpuNarrowPhase, moving + static
  GpuBvh): record_uploads (capacities with 50 % headroom, arrays, collider upload, shape upload, counts cleared),
  record_detection (collider_poses → bounds → trees → pairs within/between at fixed regions → pairs_filter + compact + gather →
  collide → match → contact_prepare (GpuContact 19 vectors: bodies, normal + restitution, μs/μd/rolling/priority, per point
  anchors + friction anchors (w = slipped)) → islands (init, rounds of hook/compress, awake marks, kinematic touches, wake) →
  graph entries sorted by body + ranges → colors (24 JP rounds ping-pong, keys, sort 6 bits, ranges, indirect args)),
  record_positions/record_velocities per iteration (colors then overflow Jacobi + jacobi_gather), record_sleep; counts
  (GpuSolverCounts 12 words) read back → overflowed() → **replay** from backups (centers, orientations, velocities, flags, sleep
  timers copied after the patches; forces now cleared at step START). Shaders solver.glsl (own Push {parameters, solver,
  argument, mode}; step.glsl's Push under `#ifndef GPU_XPBD_SOLVER_PUSH`), collider_poses, pairs_filter, contact_prepare,
  islands, graph, ranges, color, contact_solve, contact_velocity, jacobi_gather, sleep. Enums: GpuBodyFlag::SLEEPS, GpuSolverMode,
  MAXIMUM_GPU_XPBD_COLORS 32, GPU_XPBD_COLORING_ROUNDS 24, GPU_XPBD_INITIAL_COLORS 8, GPU_XPBD_MAXIMUM_REPLAYS 4,
  GPU_XPBD_CAPACITY_HEADROOM 0.5, GPU_XPBD_STORAGE_BUFFERS 160; GpuXpbdDescription::solver_mode, bvh_layout (FOUR_WIDE);
  spec constants 46–47; GpuArray(name, size, extra usage). Measured Release no validation, 210-box pyramid (1600 points):
  coloring 3.9 ms RTX 5060 / 4.2 ms Intel, Jacobi 1.3 / 3.7 ms. **Race found and fixed**: GpuArray::reserve's growth copy and
  the step's force fill (and the collider upload vs a new array's zeroing) had no barrier between them (transfer WAW: a body
  kept last step's force, 1 run in 10) → `TRANSFER_TO_TRANSFER` barrier after the reserves in record_uploads(). Gotcha:
  `active` is a GLSL reserved word. The UI Automation platform test hung again (Release, 8 h: client thread stuck in one UIA
  call, main thread pumping; process killed; ctest runs now use `--timeout 900`). Tests
  gpu_xpbd_rigid_test.cpp (10 × 2 GPUs × 2 modes + measurement × 4).
- **GPU XPBD backend G6 as built (2026-11-01)** — docs/gpu-xpbd-design.md §B "G6 as built" (7 deviations: **multi-axis parts
  (ANCHORS, ALIGNED_AXIS, ORIENTATION) solved as blocks** A = BᵀKB (Müller's scalar along Δx/|Δx|: a 0.67 kg bob 1 m below its
  hinge drifted to 1.27 m, period +4 %); **angular parts of pinned joints** (rigid locked ANCHORS: ball, hinge, cone-twist, rigid
  weld, 6DOF translations locked) **turn the bodies about the pivot** (Schur complement I₁⁻¹+I₂⁻¹−GᵀK⁻¹G, anchors' impulse
  −K⁻¹Gq; else a cone swing reached 0.37 rad past 0.3); breaking flagged on the GPU, applied by the CPU's next upload; motors drive
  the substep's relative motion (speed × h, |λ| ≤ max·h²); no joint velocity pass (springs damp by XPBD γ); overflow-set joints
  may over-report force (Jacobi averaging); unsolved joints keep their last force). Joints accepted (user constraints refused:
  USER_CONSTRAINTS). Backend: JointEntry {handle, JointFrames} by slot (frames fixed at CreateJoint from pending poses, as the
  reference: hinge/cone z = axis, slider x; distance anchors in body frames); `update_joints()` each step → GpuJoint 96 B
  (first, second or NO_SOLVER_BODY, flags ACTIVE, part_count, first_part, frames about current COMs, w = breaking force/torque),
  GpuJointPart 48 B (kind, axis, lower/upper xyz, w = spring frequency/damping ratio) from `append_joint_parts()` (new unit
  gpu_joints.cpp: motors, springs, angular, ANCHORS last), joined pairs (keeps_apart, sorted) → uploaded when bytes changed;
  create/update/enable wake the bodies; read_back: results after the counts (force + flags bits in w, torque), SOLVED → JointState,
  BROKEN && enabled → disabled + JointEvent. **`GpuContactSolver` renamed `GpuConstraintSolver`**: constraints = joint slots
  [0, J) then manifold slots; COUNT_CONSTRAINTS (word 11) = J + slots (contact_prepare); graph/islands/color over constraints
  (`Constraint load_constraint()`, `body_flags_of()` with NO_BODY = world, load_body(NO_BODY) = still world); **color key =
  color × 2 + kind** (0 joint, 1 contact; 7-bit sort, 2·(32+2) ranges, 2·33 dispatch arguments); record_positions per color:
  joint_solve (no barrier) + contact_solve, overflow both, gather (mode 1 skips joints); velocities contacts only;
  record_joint_forces after the substeps (joint_forces.comp: impulses ÷ (S·h²), SOLVED/BROKEN); joint impulses cleared in
  record_uploads; joint results kept on growth. pairs_filter: binary search of joined pairs. Enums GpuJointPartKind (8),
  GpuJointFlag {ACTIVE, SOLVED, BROKEN}; spec constants 48–59; GPU_XPBD_STORAGE_BUFFERS 176. hash_words moved to solver.glsl;
  correct_rotation(). Gotchas: `std::minmax` of temporaries dangles (-Wdangling-reference); GLSL `||` is scalar only (bvec:
  max of vec3 casts); bash heredocs with apostrophes fail (write scripts with Write). Tests gpu_xpbd_joint_test.cpp (11 × 2 GPUs
  × 2 modes + measurement × 4). Measured Release no validation, 1000 ball joints in 50 chains: coloring 2.1 ms RTX 5060 /
  5.0 ms Intel, Jacobi 1.4 / 4.1 ms (G5 pyramid unchanged). The test-robustness session (local_e76569e5, stopped at its usage
  limit) changed README.md, cmake/GfxTesting.cmake (GFX_TEST_TIMEOUT 300, CTest resource `gpus` with GFX_TEST_GPU_SLOTS 8,
  GfxTestResources.Gpus fixture, gfx_add_test GPU_TESTS/TIMEOUT), examples/*/CMakeLists.txt, tests/graphics/vulkan/*,
  tests/platform_graphics/*, tests/ui/*; the user committed them with G6 (cad9b8e).
- **GPU XPBD backend G7 as built (2026-11-01)** — docs/gpu-xpbd-design.md §B "G7 as built" (6 deviations: no separate particle
  tree (particles = spheres of the moving tree); particle contacts = G5 rigid contacts (once per step, soft at contact_hertz:
  a 4-layer volume rests ~3 mm deep); one-sided meshes from their front only for particles; self-collision skips pairs starting
  within 2 radii; soft constraints keep XPBD multipliers; bodies touching/pinned to particles stay awake). **Particles are
  constraint nodes** after the body slots (node = B + p; `GpuSolverParameters::node_count`; solver.glsl `is_particle()`,
  `node_center/orientation()`, particles in body_flags_of/load_body/store_body_*: no inertia, no orientation), each with a
  **sphere collider** (one shape per radius, `particle_shape()`) after the collider slots in the moving list (flags
  GPU_COLLIDER_LIVE | GPU_COLLIDER_PARTICLE; material (friction, friction, 0, 0)) → narrow phase + G5 contacts two-way;
  pairs_filter: two particles only within one self-colliding soft body and rest distance > 2r; contact_prepare: particles no
  restitution/rolling, two particles no friction; islands: particles in no island, a rigid body touching/pinned to one kept
  awake; jacobi_gather over nodes. **`GpuSoftBodies`** (internal partition `:soft_bodies`, gpu_soft_bodies.cpp): GpuParticle 48 B
  (inverse mass, flags = GpuBodyFlag bits, soft body, pin body, rest, pin point), GpuSoftBody 32 B (gravity scale, damping,
  radius, friction, iterations, flags bit 0 self-collision, first, count), GpuSoftConstraint 32 B + float multiplier, particle
  positions/velocities/displacements/previous velocities, backups; set_state/set_particles/set_constraints(color_starts)/
  set_iterations; passes particle_integrate (after the bodies'), soft_solve per static color (iteration < soft iterations),
  particle_velocity_update ((1 − d)^h); backend iterations per substep = max(position_iterations, max ⌈soft sub_steps / S⌉),
  each: soft colors then joints+contacts. Backend: SoftBodyEntry {handle, shared SoftBodyModel, constraints color after color
  (model colors then **tether colors**: conflicts = same moved particle or moved = other's anchor), first_particle};
  `make_soft_body_entry()`; layout on create/destroy (ranges in slot order, constraints gathered color by color), state from
  records when laid out or MoveParticle; `update_soft_bodies()` → particles/settings compared bytes; **pins**: rigid to world or
  non-dynamic/massless body → KINEMATIC particle (follows its point); to a dynamic body or compliant → joint with one
  **GpuJointPartKind::PIN** part (raw compliance c: block += (c/h²) I; Δλ = −((1+γ+a)A + cI)⁻¹(C + γM + (aA + cI)λ)) after the
  joint slots; readback particles after joint results; soft-only worlds step (no early return); size-0 copies/fills guarded.
  GpuStepParameters 128 B (particle_count, 6 particle indices); spec constants 60 PIN, 61–66 SoftBodyConstraintKind;
  GPU_XPBD_STORAGE_BUFFERS 192; rotate_by moved to step.glsl; particles.glsl (included after the pass's push constants).
  **Found**: a 4 kg box on a 0.2 kg rope sags 3.5 cm at 4 world substeps (soft sub-steps as iterations converge linearly),
  1.9 cm at 8 (test uses 8). **G5's Jacobi gather lost momentum** (averaging alone: a soft cube on a box kept 18 % in JACOBI
  mode) → **mass splitting**: jacobi_gather mode 2 (after the coloring) writes `overflow_counts` (2 words per node: all, contacts),
  `split_node(body, node, velocities)` scales inverse mass/inertia in the overflow passes of contact_solve/contact_velocity/
  joint_solve; G6 deviation 6 resolved (overflow joints report their own load). GpuSolverParameters 228 B (overflow_counts).
  Splitting over every overflow constraint converged slowly (a contact moves both sides C/(n₁+n₂); a pile's speculative
  candidates mostly never touch): G5's 400-ball pile in JACOBI sank to 0.12 and stayed < 0.2 at 3 s → **counts = joints +
  touching contacts** (contact_prepare sets `CONTACT_TOUCHING` = 2 in header.w when a point overlaps or will within the step:
  separation + min(v_n, 0)·Δt − ½|g|Δt² ≤ 0) and the gather divides by the stored counts (momentum needs only split = divisor)
  → 0.185, back to 0.24 at 1.5 s. Over-relaxation 1.5 tried and dropped (λ ≠ impulse: hook force ÷ 1.5, static friction
  slid). **Pairs within their own reach** (cloth measurement ran out of device memory: trees' boxes grow by the step's
  farthest motion of any body/particle, manifold slots were ≥ 1.5 × the trees' pair slots → 1.4 GB+): pairs_filter
  `within_reach()` = gap between boxes shrunk back ≤ each collider's reach (speed·T + |ω|·T·farthest corner + |g|·|scale|·T²)
  + world's speculative distance (GpuSolverParameters 240 B: + world_speculative_distance, boxes, pair_capacity); kept pairs
  have `pair_capacity` (room(counts.candidates)), manifold slots ≥ pair_capacity only (not the trees'); cloth world 726 MiB
  (test asserts < 1 GiB). Gotcha: a module CRC mismatch (gfx.physics.shapes:mass vs :hull) after editing physics enums.cppm
  persisted across rebuilds — deleting build/debug/source/physics/CMakeFiles/gfx_physics_components.dir/gfx.physics.shapes-*.gcm
  fixed it. Tests gpu_xpbd_soft_body_test.cpp (12 × 2 GPUs × 2 modes + measurement × 4). Measured Release no validation, 64 × 64 self-colliding cloth on a sphere:
  coloring 14.2 ms RTX 5060 / 84 ms Intel, Jacobi 7.5 / 74 ms; G6 chains unchanged; G5 pyramid 3.9–4.8 / 1.4–1.8 ms RTX
  (G6 3.6 / 1.3), Intel 5.1–11.2 / 2.3–7.5 run to run (clocks). Sandbox tour hung once in the full Debug run after
  `vkAcquireNextImageKHR: semaphore must not have pending operations` (WindowSwapchain frees an acquisition semaphore when
  its image comes back, which does not prove the wait ran); passes alone (9 s) and in the next full run.
- **GPU XPBD backend G8 as built (2026-11-02)** — docs/gpu-xpbd-design.md §B "G8 as built" (7 deviations: events made on the CPU
  from reported contacts/overlaps; resting pairs carried over by the CPU; triggers through the narrow phase at the step's end;
  queries one at a time; what a query cannot hold → the abstraction answers; `structure_nodes()` refused until G9; CPU queries
  changed). **Contacts**: `contacts_report.comp` (mode 0 flags touching slots — `CONTACT_PUSHED` (λn > 0 in a substep, set by
  contact_solve) or deepest start separation < LINEAR_SLOP (spec constant 67) —, particles excluded; mode 1 writes
  `GpuContactReport` 192 B: collider slots, fastest approach (contact_prepare keeps it in anchor_second.w), the manifold); more
  than the capacity → `record_reports_again()` in a second submission (no replay). `gpu_events.cpp`: pairs smaller handle first
  (manifold flipped), sorted; BEGIN / HIT (approach ≥ hit_event_speed) / END by merging with last step's `m_was_touching`; pairs
  whose colliders exist and bodies all rest (static or asleep) are **carried over** (the GPU skips them); `forget_collider()` at
  DestroyCollider: END next step, dynamic partners woken, trigger EXIT. **Triggers**: GpuCollider with `GPU_COLLIDER_TRIGGER` (4)
  after the particles' spheres, instances after the static ones; at the step's end (if any): poses, boxes (no growth), moving
  tree rebuilt, trigger tree, pairs with both trees, `triggers_filter.comp` (mode 0 filter incl. should_collide() — moved to
  solver.glsl —, 1 instances, 2 overlap = a manifold point), narrow phase with speculative 0; CPU sorts → EXIT/ENTER/STAY per
  trigger in slot order; trigger overflow replays. **StepTimer** (`:resources`): timestamps between phases (≤ GPU_XPBD_TIMESTAMPS
  256), ticks masked by valid bits; EVENTS += CPU's event reading; EDITS = framework's; no timestamps → SOLVER = wall time.
  **Queries** (`gpu_queries.cpp`, `query.comp`): mutex, own pool/command buffer, waited on m_timeline; `m_query_tree_current`
  (true after a step with triggers, else `record_query_tree()` at the first query); mode 0 walks the trees (CLOSEST: bound walk
  first, reach in results word 4), writes the region's box record/instance; `GpuNarrowPhase::pieces()` = mid phase alone (new,
  + `piece_spans()`, `write_primitive()` sphere/capsule/cylinder/cone/box into a reserved record, `uploaded()`); mode 1 tests
  pieces, mode 2 best per collider; results in device buffer `m_query_answers` copied to `m_query_results` (header 2 vectors:
  pairs, pieces, boxes, overflow, reach; 48 B results); CPU picks/sorts (ties smaller handle). Abstraction answers (nullopt):
  before the first step, hull not in the table, > GPU_XPBD_QUERY_PAIRS 4096 / _PIECES 16384, stack overflow; **GPU failure →
  UNSUPPORTED** (`run_query()` → `std::expected<bool, QueryFailure>`, helper `unanswered<T>()`). **Found**: a query kernel with
  several `convex_distance()` call sites **hung the RTX 5060 driver** (device lost at the 44th closest point) → `test_piece()` has
  one call in one loop (rays/casts/overlap/closest/probe as loop state); **CPU rays missed flat meshes** (box clip ended on the
  plane: mesh/compound clip boxes + `StaticBvh::query_segment()` boxes widened by GEOMETRIC_TOLERANCE; physics-design.md §B
  "Follow-up after PH8: rays on flat meshes and boxes"); **exact rays on plain boxes** CPU `box_ray_cast()` + GPU `box_ray()`
  (GJK's normal was 4–5° off on the 100 m floor); a caught device loss silently handed every query to the abstraction → tests
  require some answers to differ in their last bits. GLSL reserved words `filter`, `cast`. GpuSolverParameters 304 B,
  GpuSolverCounts 76 B (words 12 reported, 13 touching points, 14–18 trigger counts), GpuQuery 208 B, GpuQueryResult 48 B.
  Tests gpu_xpbd_event_test.cpp (12 × 2 GPUs × 2 modes + GpuXpbdEventMeasurementTest × 4), ShapeQueryTest (+ 2),
  GpuXpbdTest.WhatTheGpuCannotRunIsRefused (renamed; too-deep trigger compound). Measured Release no validation, 400 bodies +
  100 zones: step 1.93 / 1.37 ms RTX 5060 (coloring / Jacobi), 2.12 / 3.36 ms Intel, events phase 0.3–0.5 ms; **a GPU query
  0.14 ms RTX / 0.33–0.50 ms Intel vs 0.001 ms CPU** (submission + wait dominate: batch API §D7 would fix it).
- **GPU XPBD backend G9 as built (2026-11-08)** — docs/gpu-xpbd-design.md §B "G9 as built". **Conformance suite**
  `gfx_physics_conformance_tests` (tests/physics/conformance_test.hpp + conformance_{rigid,joint,event,soft_body}_test.cpp; 27
  scenarios × backends: BOX3D, REFERENCE, GPU_XPBD per GPU × {full: 64-bit atomics if offered, automatic variants, graph coloring;
  PORTABLE: no 64-bit atomics, portable variants, JACOBI}; GPU cases with validation via VulkanDeviceTest (SetUp only for GPU
  params; `ConformanceBase` = testing::Test without the GPU backend; GFX_TEST_GPU_XPBD 0/1); `refused_capabilities(kind)` (Box3D's
  list, GPU: USER_CONSTRAINTS + CUSTOM_*), `supports(capability, op)` requires the BackendCapabilityError naming capability and
  backend; helper `advance()` (not `run`: VulkanDeviceTest::run); GPU_TESTS `.*GPU_XPBD.*`). The no-compute-queue configuration
  stays GpuXpbdTest's fake-device test. Box3D/reference tests' shared scenarios **moved** into the suite (box3d_test keeps the
  factory test, box3d_soft_body_test the 4 kg rope, reference_test factory/exact fall/discrete tunneling/user constraints/
  components). **Found by the suite, fixed**: GPU spinning ball sank (contact anchors on cores + margins along the normal:
  `contact_prepare` reads margins from the shape table — `GpuSolverParameters::tables` (308 B) —, `GpuContact` 20 vectors
  (CONTACT_MARGINS 19), `contact_levers()` in solver.glsl; friction anchors stay surface material points); GPU bullet through a 5 cm
  wall (depenetration bound only for the overlap a point started with; points starting > LINEAR_SLOP apart rigid = speculative,
  spec constant 67 in contact_solve); GPU static friction never held for μs > μd (per-point check vs a face's whole drift → patch
  check: non-penetration loop first, then |Σλt| ≤ μs Σλn); Box3D rolling resistance (interface = lever in meters; Box3D multiplies
  its coefficient by max radius → `set_surface_material()` in box3d `:backend` sets lever / radius; `Friction::rolling` doc).
  **GpuBroadPhase** (G8 deviation 6 closed): backend's `broad_phase_component()` returns it; component ops refused
  (CUSTOM_BROAD_PHASE), `structure_nodes()` → `read_structure()` (query mutex/commands; moving tree rebuilt if needed; headers +
  2n−1 nodes copied back; G2's structure_nodes()); `GpuConstraintSolver::moving_tree()/static_tree()`. **Example** `--backend
  gpu_xpbd` (factory) + CTest PhysicsExample.GPU_XPBD; **sandbox**: GPU worlds on its own device (direct entry, `WorldFactory` in
  physics_sandbox.scene, compute queue requested), panel button "GPU", `--physics gpu_xpbd`, tour on 3 backends, CTest
  PhysicsSandbox.GPU_XPBD (script), control-script check compares the integrator with the world's own. Finding: the 64-bit atomics
  variant is unused (no shader uses them since G8 picks nearest hits on the CPU). launch.json lists the GPU and conformance tests.
- **GPU XPBD backend G10 as built (2026-11-08; accepted, committed 66dbbd0)** — docs/gpu-xpbd-design.md §B "G10 as built" (documentation; 3 deviations: code changed
  — `to_string()` prints "64-bit atomics: yes/no (reported only)" and "scans, reductions and sorts", GpuXpbdTest checks it, settings/
  GpuVariantChoice::PORTABLE Doxygen; the gfx.physics.gpu_xpbd module comment rewritten as built (it described G0); the overview's
  chapter is a new §8). README: section "## Physics on the GPU" (anchor #physics-on-the-gpu; snippet: application device, capabilities,
  direct entry, boxes + cloth, BEGIN events counted, BACKEND vs ABSTRACTION ray, NARROW_PHASE time; compiled -Werror in a temporary
  examples/readme_snippet_check target with the two other physics snippets, run, removed), capability table GPU column + rows,
  `GFX_PHYSICS_BACKEND_GPU_XPBD` options row, examples `gpu_xpbd`, threading row, layout; debug-draw snippet catches the
  structure_nodes() refusal (draws the GPU's trees). architecture.md: **§8 "The GPU physics backend"** (8.1 modules flowchart, 8.2 class
  diagram, 8.3 step sequence, 8.4 passes flowchart, 8.5 Karras tree, 8.6 determinism/events/queries/tests table), **sandbox §9, build
  §10**; 37 diagrams render in 10.9.1 + 11.4.1 (**`graph` is a reserved flowchart node id** — failed to parse in 11.4.1). Mermaid check
  page recreated in this session's scratchpad (mermaid_check/index.html: `?version=` and `&only=<indices>`; loads
  mermaid.esm.min.mjs from jsdelivr, `window.results` {count, failures, results}). launch.json input physicsBackend += gpu_xpbd.
  Gotchas: GNU sed -i in Git Bash rewrote launch.json's CRLF as LF (restored with Python); a bash heredoc writing an empty file
  truncated the scratchpad's patch_tool.py (recreated: never `cat > existing <<EOF` to "check" a file).
- **Profiler PF0 as built (2026-11-08)** — docs/profiler-performance-design.md §B "PF0 as built" (5 deviations: PROFILE_NAMED_SCOPE
  (variable, name); scopes keep depth not parent; one recording session per profiler, macros record into the current profiler;
  GPU macros in PF1; README only option + profile build). Target **`gfx::profiler`** (`source/profiler/`, core + private zstd,
  decoupled from graphics/platform/UI/physics): `gfx.profiler.enums` (ProfilerSubsystem "gfx::profiler", ProfilerCategory bitmask,
  RecordKind, TraceFormat, SessionState; PROFILER_ENABLED from PUBLIC `GFX_PROFILER_ENABLED`; ALL_PROFILER_CATEGORIES is a cast:
  bitmask operators are not usable before the traits), `.handles` (SessionHandle, SinkHandle), `.errors` (ProfilerError), `gfx.profiler`
  partitions :site (ProfileSite constexpr, FNV-1a 64 `profile_hash`, record_* functions, set_thread_name, is_recording, ProfileScope),
  :trace (Trace, canonical_trace), :session (Profiler pimpl, ProfilerAccess friend, FrameSink concept, create/set/current_profiler),
  :report, :exporters, internal :state (32-byte ProfileRecord, SPSC RecordRing, ThreadContext, SessionData). Header
  `source/profiler/include/gfx/profiler.hpp` (macros, `__COUNTER__`). Recording globals + thread_local cache in recording.cpp (non-inline
  record functions: no thread_local across module boundaries). Option `GFX_PROFILER` (Debug default ON), presets debug ON / release
  OFF / **profile** (Release + ON, build/profile), `python build.py --profile`. Measured (profile): **50.7 ns/scope, 24.6 ns/counter,
  0.5 ns filtered**. Tests gfx_profiler_tests (26) + CTest `ProfilerCompileOut.MacrosLeaveNoCodeAndNoData` (cmake/scripts/
  GfxCheckProfilerCompileOut.cmake: objdump of with/without macros identical, nm and strings clean). Found while testing: drops before a
  thread's first frame were counted as seen (per-context state now made at session creation). Gotchas: `std::ranges::iota` needs a
  weakly_incrementable type (not double: use std::iota); gtest macros split on commas in template arguments (parenthesize).
- **Profiler PF1 as built (2026-11-08)** — docs/profiler-performance-design.md §B "PF1 as built" (6 deviations: GpuProfiler not
  rebuilt (graphics cannot depend on the bridge); StepTimer → PF2; GPU scopes filed by begin time, 1..frames_in_flight frames late;
  binary trace v2; GpuTimerDescription::calibrated; timer needs its queue only with timestamps). Graphics: `DeviceFeature::
  CALIBRATED_TIMESTAMPS` (automatic) + `Device::calibrate_timestamps()` → `TimestampCalibration` {gpu_ticks, cpu_time, deviation}
  (Vulkan KHR/EXT, `HOST_TIME_DOMAIN` QPC/CLOCK_MONOTONIC in :instance, `calibrates_timestamps()`, plain TU `vulkan_host_clock.cpp/.hpp`);
  **both GPUs calibrate** (RTX 2 µs, Intel 110–173 µs deviation). Core: partition `:gpu` (GpuScopeRecord, abstract GpuTimingSource with
  attachment count, concept GpuTimingProvider), GpuScopeStatus/GpuClockAlignment, GpuSourceHandle, add/remove_gpu_source; filing = first
  frame whose end > scope begin (pending until then; finalize collects waiting, late → last frame); TraceGpuTrack/TraceGpuScope;
  report gpu_stages/cpu_time/gpu_time/overlap_ratio/idle_ratio; Chrome JSON GPU = pid 2; **binary v2**. Macros PROFILE_GPU_SCOPE,
  PROFILE_DISPATCH (compiled out = dispatch only; compile-out check covers them). Bridge **`gfx::profiler_graphics`** (`source/
  profiler_graphics/`, `gfx.profiler.graphics`): **GpuTimer** (slots of 2 × scopes_per_frame queries per frame in flight, queries in
  recording order, DROPPED/UNAVAILABLE/INCOMPLETE, writes only while a profiler records GPU with it or `always`, latest(), pool reset on
  the GPU at construction, current slot read only when waited for/reused). Estimate polls the query (was 4.5 ms deviation with a
  timeline wait; now ~150 µs). tests/profiler now after tests/graphics (GFX_VULKAN_VALIDATION_LAYER_DIRECTORY is found there);
  `gfx_profiler_graphics_tests` (17). Gotchas: a raw string R"(...)" ends at the first `)"` inside it (use R"json(...)json");
  Select-String is case-insensitive by default (validation notes "lookup failed" counted as FAILED: use -CaseSensitive).
- **Profiler PF2 as built (2026-11-08)** — docs/profiler-performance-design.md §B "PF2 as built" (6 deviations: GPU sources attach
  themselves to the current profiler; no GJK/EPA iteration counters; some §A5 counters deferred (soft constraints per color, BVH
  nodes/depth, refit, workgroups, bytes per array); solve timed per iteration; two "jacobi_gather" sites; exported set_timer() and
  stage_coverage()). Profiler: GpuScopeTiming {WHEN_RECORDED, ALWAYS}; GpuTimer begin_scope/end_scope (GpuScopeToken),
  scope(…, timing), **finish_frame()**, latest(vector&); resolved scopes kept only while a profiler records; **two-way links** source ↔
  profiler (library link mutex → profiler sources_mutex; collect_gpu under sources_mutex; GpuTimingSource::detach() first in
  derived destructors; attached_to(); **attach_to_current_profiler()**); StageCoverage/StageCoverageKind + **missing_stages()** in
  :report; macros' default category **GFX_PROFILE_CATEGORY** (define before the include). Physics: gfx_physics_components links
  gfx::profiler PUBLIC, gpu backend gfx::profiler_graphics; import checks allow gfx.profiler. Scopes "World: …" (stepped_world.cpp),
  "Box3D: …" (+ Box3D profile/counters as counters, a scope per task), "Reference: …", "Soft bodies (CPU): …", "GPU XPBD: …";
  world thread "physics world", scheduler workers "physics task N". GPU backend: **StepTimer replaced** by GpuTimer m_gpu_timer
  (2 frames, GPU_XPBD_TIMED_SCOPES 2048 replaces GPU_XPBD_TIMESTAMPS) + PhaseTimer (PHASE_SITES "GPU XPBD: <phase>", ALWAYS)
  + PassTimer/PassScope per component (in :resources); set_timer() on GpuPrimitives/GpuBvh/GpuNarrowPhase/solver/soft bodies;
  timer attached to the current profiler each step; finish_frame() after each run_commands; counters from CommandStatistics and
  GpuSolverCounts; **gpu_xpbd::stage_coverage()** (81 entries). Tests: gfx_physics_profiling_tests (3), GpuXpbdProfilingTest (4 × 2
  GPUs; scene tests/physics/profiling_scene.hpp, cloth 66×66 so sorts take radix passes), recording + 1, GPU timer + 1 × 2.
  **Traces of the §0.1 scenes** (profile build; program kept in this session's scratchpad trace_check.cpp): framework 17 ms of a
  37–38 ms step at 50k boxes, **query tree 70 % of it**; GPU contacts/events 8.5–11.9 ms on the CPU, Box3D's contact capture
  10.6–24 ms; GPU idle 49–86 % of a step; velocity iterations 2× position iterations; cloth on Box3D+framework 77 ms landed (the
  §0.1 16.9 ms was falling), GPU 22 ms. Gotchas: source files are CRLF in the working tree (Python patches must keep \r\n:
  scratchpad patch_tool.py); PowerShell commands need Set-Location to the repo when the session's directory moved.
- **Profiler PF3 as built (2026-11-09)** — docs/profiler-performance-design.md §B "PF3 as built" (8 deviations). **`gfx_physics_benchmark`**
  (benchmarks/physics: scenes.cppm module physics_benchmark.scenes, benchmark.cpp, environment.cpp/.hpp plain TU with cpuid, `ver`,
  `powercfg`); option **GFX_BUILD_BENCHMARKS** (ON; root CMakeLists + benchmarks/CMakeLists.txt). Scenes many_boxes (50k resting),
  pyramid (3D square, 29 370, base 44), cloth (316²), chain (100 × 200 rods), mixed (16 boxes under a 224² cloth + 9 984 beside),
  stress_constraints (10³ lattice, 100k rods + 100 to the world, hanging), two_worlds (2 × 25k, GPU worlds on one device); sleep off;
  quality checks valid at any moment. GPU worlds on the benchmark's own device (direct entry). Report benchmark_report.md generated;
  Chrome trace of the last 100 frames per run. Baselines `baselines/baseline-<FNV of "CPU | GPU driver | OS">.tsv` (settings must
  match); gate: median > 5 % → regression, gfx's backends only (Box3D reported), measured again up to `--confirmations` 2 times (best
  judged). CTest **PhysicsBenchmark.Smoke** (label example, scale 0.01) and **PhysicsBenchmark.Suite** (label benchmark, exit 77 unless
  **GFX_RUN_BENCHMARKS=1**, RUN_SERIAL, 7200 s). Baseline recorded 2026-11-09 (profile build, power scheme "Silent"): mean ms Box3D/GPU
  many_boxes 22.0/41.3, pyramid 103.3/88.6, cloth 83.6/23.3, chain 12.2/16.2, mixed 45.2/—, stress 67.6/27.0, two_worlds 21.0/44.1.
  **Found**: GPU `mixed` defect (boxes under the cloth pushed through the floor by step ~120, then tree pairs > 2²⁴ → overflow after 4
  replays → PhysicsError; hypothesis: ~400 particle contacts per box in the Jacobi overflow set with mass splitting beat the floor);
  Box3D's 100k-rod lattice comes apart (smaller lattices hold); noise: GPU medians −1.8..+4.6 % (once +11.1 %), Box3D −10.6..+6.2 %.
  Gotcha: a leftover background ctest kept the benchmark running and locked its .exe (link failed): check `Get-Process
  gfx_physics_benchmark` before rerunning; bash heredocs turn `\n` into newlines (patch scripts via Write, raw strings).
- **Fix after G10: mass splitting weighted by shares (2026-11-09)** — docs/gpu-xpbd-design.md §B "Fix after G10". Found by the PF3
  benchmark (`mixed`): 1 m boxes (1 000 kg) under a 50k-particle cloth sank through the floor (equal mass splitting gave the floor
  contact 1/401 of the box's correction). Shaders only: `jacobi_gather` mode 2 stores per node the **sum S of its overflow
  constraints' shares** s = w/(w + w_partner) (linear inverse masses; float bits in overflow_counts, positions and velocities);
  `split_node(body, node, partner_inverse_mass, velocities)` → parts **P = 1 + max(S − 1, 0)/s**, returns 1/P; contact_solve,
  contact_velocity, joint_solve scale the stored corrections by it; the gather sums (no division). Static partners: P = count; equal
  masses: count − 1; heavy body's support: ≈ 1; its light particles' contacts: ≈ 400. (P = S/s first: box held, cloth sank 5 cm.)
  Test GpuXpbdSoftBodyTest.AHeavyBoxUnderAClothStaysOnTheFloor (fails before on both GPUs/modes). Benchmark: mixed GPU 56.0 ms passes;
  lattice worst rod 16.6 → 10.2 %; baseline re-recorded (exit 0).
- **Profiler PF4 as built (2026-11-09)** — docs/profiler-performance-design.md §B "PF4 as built" (5 deviations). Framework (no flag):
  query tree lazy (`query_tree_stale` + `query_tree_mutex`, `ensure_query_tree()` at the first ABSTRACTION query) with fat leaves
  (`QUERY_TREE_MARGIN` 0.1 m; overlap(Aabb) tests the collider's own box); bounds + published copies parallel; events/contacts
  swapped into the published snapshot. **`for_each_range(scheduler, count, minimum_range, function)`** now exported by
  gfx.physics.tasks (`FRAMEWORK_PARALLEL_RANGE` 1024). GPU backend (no flag): read_contacts = parallel `ReportKey`s (64-bit pair =
  `ordering_value()` generation<<24|slot of each handle), byte-wise LSD radix sort of `ReportOrder` {pair, key} skipping constant
  bytes, sub-shape sort within a pair, parallel conversion at the sorted place **straight into `pending.contacts`** when nothing is
  carried (new **`SteppedWorldBackend::replaces_contacts()`**, default false; true → the framework does not clear pending.contacts, so
  resize() constructs only the growth — a cleared list value-initialized 33 MB/step in the pyramid; the GPU backend's empty-world early
  return clears it itself), merge walks against last step's sorted pairs (a first walk decides whether anything is carried; events
  stay BEGIN/HIT then END), carried contacts kept only for pairs whose bodies rest (`TouchingPair::resting`;
  `m_body_rests` from read_back) — **behavior change**: a pair is carried only if it rested after the previous step;
  `ColliderEntry::contact_events`; read_back parallel (sleep events in slot order via `m_body_sleep_changed`); **step_motion():
  denormal velocities** (components < 1e-18 → 0, `without_negligible()`; 4 ms → 0.26 ms on a resting 100k cloth), bodies in
  parallel (atomic max on float bits). Backend takes the world's `TaskScheduler*` (`m_scheduler`). **Flags**: `GpuOptimization`
  {INCREMENTAL_LAYOUTS, SHARED_PIPELINES} (physics enums.cppm), `DEFAULT_GPU_OPTIMIZATIONS` (a cast: operators come after the traits),
  `GpuXpbdDescription::optimizations` + `pipeline_cache_path`, `GpuXpbdCapabilities::optimizations`. INCREMENTAL_LAYOUTS:
  `KeepsLayouts` visitor (gravity, velocities, forces, torques, impulses, kinematic moves, damping, gravity scale, sleep allowed,
  awake → keep; template default → re-layout) + joint breaking in read_back → `m_layouts_dirty`. SHARED_PIPELINES:
  `GpuPipelineLibrary` (:resources; registry of weak_ptr per Device*, `PipelineCache` from/to the file written beside then renamed),
  thread-local `PipelineLibraryScope` member (`m_library_scope`) open during the backend constructor, components hold
  `std::shared_ptr<ComputePipeline>`; exported `shared_pipeline_statistics(device)` / `SharedPipelineStatistics`. COMPACT_READBACK,
  REUSE_RECORDING moved to PF5; GPU_EVENTS not built (CPU path). CPU sub-scopes in read_contacts and record_step/record_detection.
  **Profiler fix**: canonical_trace sorted scopes unstably (ties at 100 ns ticks) → stable_sort. Tests: gfx_physics_gpu_xpbd_allocation_tests
  (new executable, 0 allocations in 60 steps after 240, both GPUs), GpuXpbdJointTest.TheOptimizationsGiveTheBaselinesBits (×4; fails
  with a material edit wrongly kept — checked), GpuXpbdTest.WorldsOfADeviceSharePipelinesThroughACacheFile (×2),
  ProfilerDeterminismTest.ScopesBegunInTheSameClockTickKeepTheOrderTheyRan. Gotchas: §6 defect 16 (spelling `std::vector`);
  bash heredocs turned `r"\n"` into newlines again (scripts via Write); patch_tool aborts the script at the first failed file but
  keeps the files already patched. **Measured** (profile, last run; mean ms Box3D / GPU): many_boxes 19.6/12.9, pyramid 100.6/48.9,
  cloth 79.9/15.2, chain 6.2/6.1, mixed 43.7/44.9, stress 78.7 (fails)/15.4, two_worlds 19.4/14.6 — GPU −20 to −70 % against PF3's
  baseline; Box3D moves up to 25 % run to run (the run before: many_boxes 15.3, two_worlds 14.0); target 1.25× missed on chain and
  mixed (GPU-bound: PF5). A Release attempt stopped on gfx_physics_gpu_xpbd_tests' discovery (transient) and the NVIDIA GPU then
  refused vkCreateDevice (INITIALIZATION_FAILED) for a while (sandbox tour timed out); rerun clean.
- **Profiler PF5 as built (2026-11-10)** — docs/profiler-performance-design.md §B "PF5 as built" (7 deviations: 4 flags not in
  §A10, KERNEL_FUSION/BVH_REFIT/COLORING_CACHE/SUBGROUP_VARIANTS/VECTOR_LOADS/PERSISTENT_KERNELS/SLEEP_TUNING/COMPACT_READBACK/
  REUSE_RECORDING measured and not built). New `GpuOptimization` bits (all default): **CHUNKED_GATHER** (1<<2; jacobi_gather.comp
  modes 3–7 build the overflow set's lists once per step after a step with an overflow set: flags, compact, values/keys, ranges,
  chunk counts (> GPU_XPBD_GATHER_CHUNK 32 entries), scan, descriptors, indirect args; mode 7 sums chunks before each node pass;
  spec constant 68; light nodes = the graph's bits, heavy nodes associated by chunks), **NODE_MAXIMA_COLORING** (1<<3; color.comp
  modes 4–6: per node 8 words = priority maxima of 3 rotating rounds, index maxima, colors taken; mode 0 writes coloring_nodes
  {moving sides, priority} and clears the sides; same colors as the scan, colors in place in colors_first), **RECORDED_PASSES_BY_USE**
  (1<<4; joint/contact colors recorded = previous step's per kind + 2 (counts JOINT_COLORS 21, CONTACT_COLORS 22, `count_color()`),
  overflow passes + gathers + share counts only after a step with an overflow set; `overflowed()` replays otherwise; same bits),
  **REACH_BOXES** (1<<5; pairs_filter.comp mode 2 → `reach_boxes` = tight box ± (reach + ½ world speculative + 1e-6 guard);
  **`GpuBvh::build(boxes, placement, count)`** places leaves by the common boxes; four-wide opens by area → other pair order, other
  bits, same pairs). GpuSolverParameters 368 B, GpuSolverCounts 92 B. Benchmark: `--sub-steps/--position-iterations/
  --velocity-iterations` (in the settings line), `--check-every N` (worst measure; `SceneCheck::error`), cloth stretch measured
  (`SceneSpring`); **benchmarks/physics/pareto.py** (grid → pareto.md). Pareto: velocity iterations cost most and buy least
  (pyramid 4/3/8 51.9 ms 0.110 m … 4/3/1 28.9 ms 0.140 m; mixed defaults dominated; chain unaffected, only 8 substeps < 30 %);
  the default change is the user's decision. 64 coloring rounds: better quality, slower (kept 24). Measured (1000 steps, mean ms
  Box3D/GPU): many_boxes 15.1/13.2 (Box3D −28 % vs baseline this run), pyramid 88.0/50.5, cloth 81.5/15.4, chain 4.9/3.9, mixed
  42.3/21.6, stress 68.9 (fails)/8.9, two_worlds 13.9/13.3; target met except two_worlds (and many_boxes this run); gate passed.
  Tests (mutation-checked): HeavyNodesGatherInChunksAsTheGraphGathers, PassesRecordedForWhatTheLastStepUsedGiveTheSameBits,
  ReachBoxesFindThePairsTheFilterKeeps (×4 each), AWorldUsesAtMostTheStorageBuffersItAsksFor (×2; a full world uses 168 of 192).
  **Gotchas**: PowerShell `Copy-Item` keeps the source's timestamp → ninja skips a restored file (a reverted mutation stayed compiled
  in: restore with a tool that writes a new time, or touch); `build/debug` configured through a preset got its cache deleted by
  build.py and lost `-DGFX_PHYSICS_BACKEND_GPU_XPBD=ON -DGFX_PROFILER=ON` again (Debug ran 1094 tests): run build.py twice and check
  the cache; GNU sed -i turns CRLF files into LF (enums.cppm: restore CRLF).
  **GPU test discovery**: every GPU suite's generator made a Vulkan instance (16 in gfx_physics_gpu_xpbd_tests: 62–72 s to list,
  past the 60 s discovery limit — each instance waits for the NVIDIA GPU to wake): now `gfx::tests::usable_physical_devices()`
  (vulkan_test.hpp, cached once per executable) behind every GPU test file's helper (22.6 s). Results: Debug 1542/1542, Release
  1540/1540 + the 2 new ones.
- **Sandbox follow-up after PF5 (2026-11-10, user request)** — docs/physics-sandbox-design.md §C "Follow-up: slow GPU frames and long
  loads". Sandbox options `--trace <file.json>` (LoadClock prints load phases; TracedFrame + "Sandbox: …" scopes; Chrome trace) and
  `--real-time` (with --frames: real time). Causes: (1) **validation layers** (launch.json passes --validation): a GPU step's
  hundreds of commands checked — Debug step 61 ms (48.5 recording, 8.5 submit, ~2 GPU); 300 frames 20.8 s optimized/23.5 s Debug with
  them vs 2.8/5.3 s without (Box3D 4.4 s); (2) **catch-up death spiral** in Scene::advance (fixed: `MAXIMUM_CATCH_UP_STEPS` 2, the rest
  dropped, `Scene::dropped_steps()`); (3) **load = Windows debug heap under gdb** × the layer's SPIR-V validation of the GPU world's
  shaders: 40 s under gdb vs 0.3 s (fixed: `_NO_DEBUG_HEAP=1` in every launch.json configuration; `VK_KHRONOS_VALIDATION_CHECK_SHADERS=false`
  also works); (4) a first launch after linking the 484 MB Debug exe ~26 s longer (likely a file scan; not confirmed). Without layers
  GPU frames 4.1 ms median = Box3D's. CTest PhysicsSandbox.GPU_XPBD TIMEOUT 900 (51 s in Debug; presents once throttled to 1 Hz midway).
  Decided (as recommended): a second launch configuration "gfx: Physics sandbox (no validation)". Gotchas: gdb cannot attach (error 5) to a process started with Start-Process -WindowStyle Normal
  here; `ctest --timeout` does not override a test's TIMEOUT property; bash heredocs do not exist in PowerShell.
- **PF5b as built (2026-11-11; committed by Claude at the user's request, 6a64914)** — docs/profiler-performance-design.md §B "PF5b as built". User
  2026-11-10: the optimizations PF5 left + a mesh tetrahedralizer; 2026-11-11: "the performance has degraded … guarantee that no
  performance penalty is observed, specially in the sandbox mode". Flags (all default): **COMPACT_READBACK** 1<<6 (readback_compact.comp
  list/patched/gather; 16 B header + 80 B per listed body; copies sized by the last step + ¼ + patches + 256, "read the bodies/reports
  again"; **only for worlds ≥ GPU_XPBD_COMPACT_READBACK_BODIES 4096 bodies of which ≤ half changed last step** (the full path counts them
  into m_last_listed); reports copied by count always), **RESTING_STEPS** 1<<7 (no awake body, no edit, no particle/trigger/layout change →
  no GPU; contacts fast path; apply() visits m_touched_bodies), **BVH_REFIT** 1<<8 (GPU_XPBD_REFIT_STEPS 30; set_colliders compares the
  moving list), **KERNEL_FUSION** 1<<9 (velocity_update_fused.comp, velocity_update.glsl), **PARTIAL_SUBMISSIONS** 1<<10 (parts of
  ≥ GPU_XPBD_PART_DISPATCHES 64 dispatches submitted after the detection / each substep; m_part_command_buffers; run_commands(m_step_commands);
  m_step_statistics). Not flags: prefetch 8 ahead in read_contacts; **framework update_bounds() keeps boxes of colliders whose world pose is
  bit-identical** (`bounds_poses` by collider slot; configuration_changed forces); counters bodies listed/copied, moving tree refit.
  Benchmark `--gpu-optimizations`, `--categories`, `--sleep-thresholds`; sandbox `--gpu-optimizations`. tools/tetrahedralize.py +
  read_tetgen_mesh()/tetrahedral_mesh_surface() + CTest fixtures (Tetrahedralize.*). **Regression found by comparing with PF5's commit and
  fixed**: read_back() stored a shared atomic<bool> per awake body from 16 threads (cache-line ping-pong: 13–23 % slower with PF5's flags
  only on many_boxes/two_worlds/chain) → per-range gather. **Method** (scratchpad scripts): PF5's commit built in a detached worktree
  `build/head` (FETCHCONTENT_SOURCE_DIR_* from build/profile/_deps; first cmake --build of a fresh tree fails, the second succeeds),
  ab_head.ps1 / ab_variants.ps1 (PF5's flags only isolates non-flag changes) / ab_sandbox.ps1 / ab_sandbox_variants.ps1, runs alternated
  per scene, medians. Measured (profile, mean ms, PF5 → now): many_boxes 12.64 → 11.42, pyramid 51.2 → 50.3, cloth 15.0 → 14.5, chain
  3.90 → 3.44, mixed 20.8 → 19.0, stress 8.43 → 7.56, two_worlds 13.1 → 11.8; at scale 0.02 −17..−28 %; sandbox world step faster in every
  preset (bouncing 1.48 → 1.35 over 5 rounds, cloth 2.99 → 2.54); with `--sleep` many_boxes 12.4 → 0.91, pyramid 14.0 → 0.88,
  two_worlds 11.9 → 1.12. Pipelines of optional passes (readback_compact, velocity_update_fused) made at first use (GpuPipelines keeps
  the library open at its construction). **Debug + validation sandbox: 46–80 ms a step before and after** (the layer: ~255 dispatches +
  ~262 barriers a step for a small world; each pipeline used once in a command buffer is checked in full — the broad phase 16–20 ms for
  ~9 dispatches — while reused pipelines cost ~70 µs a command); current code = PF5 when built alike (worktree: friction 46.1–47.8 vs
  46.2–47.1); **two builds of identical sources differ 5–8 % per preset in either direction there** (build/debug's binary: friction
  slower, bouncing faster, also after a clean rebuild, also run from the other folder) — compare Debug binaries built in one place
  only. **Gotchas**: build/debug had been
  reconfigured without GPU_XPBD and the profiler (cache `g++.exe`; the Debug sandbox could not run the GPU backend): build.py's first run
  reset the cache and dropped the -D options, the second applied them (run build.py twice; check the cache); sandbox noise ±10 % a run in
  small worlds (≥ 5 rounds); Out-File -Encoding utf8 writes a BOM (use ascii); `--trace` adds the profiler's GPU pass timestamps.
- **Profiler PF6 as built (2026-11-14; accepted with its 5 deviations, committed by Claude at the user's request)** — docs/profiler-performance-design.md §B "PF6 as built" (5 deviations).
  User 2026-11-11: "Commit and continue to the next step" (PF5b committed 6a64914); 2026-11-14: "create a large enough scale example
  where I can compare the results using XPBD on the GPU and Box3D. Add a launch.json for it". **docs/PERFORMANCE.md** (new: machine,
  method, benchmark of 2026-11-14 sleep off/on, against PF3's baseline −38..−78 %, taxonomy before/after + per-scene costs from traces
  (scratchpad taxonomy.py), flags table, not built and why, Pareto, the comparison's matrix §6, follow-ups, reproducing). README:
  libraries rows profiler/profiler bridge, status, "## Profiler" (2 snippets compiled -Werror + run in a temporary
  examples/readme_snippet_check target, removed), "## Performance" (table, sleep, options), the comparison in Examples, layout.
  architecture.md: dated 2026-11-14, §1 diagram/table, §8 (parts, PhaseTimer/PassTimer, GpuPipelineLibrary, resting steps), **new §10
  "The profiler and the physics benchmark"** (4 diagrams), **build §11**; 41 diagrams render in Mermaid 10.9.1 + 11.4.1 (scratchpad
  mermaid_check/index.html, `?version=`&`only=`; **unlinked subgraphs in a flowchart LR stack into one column in 11.4.1: `a ~~~ b`
  puts them side by side**). **Physics comparison** `gfx_physics_comparison` (examples/physics_sandbox/physics_comparison.cpp + module
  physics_sandbox.large_scenes: PYRAMID, PILE, WRECKING, CHAINS, CLOTH scaled by size, floor sized to each (`add_large_floor`),
  LARGE_SCENE_SIZES 0.25–16): lockstep (each frame left step then right step, finish each) or `--real-time`; two SceneRenderers into
  the halves (`SceneRenderer::render(..., area)`), one CameraRig, shots into both; panel (scene, size, lockstep/real time, sleeping,
  paused, reset, per side step/mean/plot/awake/contacts/highest, ratio); `--no-sleep`, `--trace`, `--frames` (prints mean/median/
  slowest + ratio), `--validation`; launch "gfx: Physics comparison (Box3D vs GPU XPBD)" (profile build, task "gfx: Build Profile
  (physics comparison)", inputs comparisonScene/comparisonSize default 8); CTest `PhysicsComparison.Pile`. **CMake**: a static library
  of the sandbox's modules shared by both programs gave "Disagreement of the location of the 'std' module" / CRC mismatches (CMake
  synthesizes BMIs per flags; a program importing through a module library got real BMIs for its direct imports) → each program
  compiles its modules (foreach with per-program source lists, gfx_add_shaders/gfx_add_ui_atlas per program). **Interface**:
  `StepStatistics::wall_seconds` (run_step's wall time; GPU phase_seconds are GPU timestamps). **Found by the comparison, fixed**:
  MinGW `std::shared_mutex` ~900 ns per lock (§6 defect 17) → **`gfx.core.shared_mutex`** `gfx::SharedMutex` (SRW lock via plain TU
  shared_mutex_native.cpp/.hpp; std::shared_mutex elsewhere) for WorldShared::published_mutex: 8 000 `RigidBody::state()` 8.4 → 0.47 ms;
  program bugs (contact events never cleared; joints searched before the cable check: 220 ms/frame at 7 684 joints). `Scene::capture()`
  has scopes "Scene: capture the poses/events". **Measured**: benchmark GPU 1.30–9.87× sleep off, 2.0–106.5× on; comparison: GPU slower
  at a few thousand moving bodies (pile 0.28× at 2 000, wall 0.22×, chains 0.53×: fixed cost per pass — at 8 000 pile bodies the 32
  velocity iterations take 6.2 of the GPU's 9.6 ms), faster from ~16 000 (size 16 no sleep: pyramid 1.85, pile 1.54, chains 1.25, wall
  1.19; cloth 2.5–4× any size); the Box3D wrapper's contact capture 7.8 of Box3D's 11.4 ms at 8 000 bodies (follow-up). Frame pacing
  moves step times (4 fps frames: GPU and CPU clocks drop; chains 10 → 5 ms once drawing was fixed). Gotchas: a parallel Debug build ran
  out of memory twice (cc1plus "out of memory allocating"; rerun); build/debug lost GPU_XPBD + profiler again (cache g++.exe; run
  build.py twice); PowerShell drops empty-string arguments (`""` to a script); a PowerShell session's cwd inside a folder blocks
  deleting it. **After acceptance (2026-11-14, user: "must be interactive, drawing things to the screen")**: verified by
  captures (`--capture <file.ppm>` + `--capture-frame`, as the sandbox; scratchpad ppm_to_png.py with a divisor): every scene draws
  in both halves; the panel (it covered the left half at 150 % display scaling) is now compact, anchored bottom-left, help in
  tooltips; the camera aims PANEL_ROOM 0.12 × distance below a scene's center; chains/pyramid/wall views adjusted. **Found**: at
  size 8 the GPU world's 90-row single-brick wall collapses by itself within 2.5 s (Box3D's stands): XPBD at 4 × 3 holds very
  tall stacks less well (scene kept as is: a result to show). Committed by Claude at the user's request (3f2328a).
- **Follow-up after PF6: the comparison's GPU world as fast as Box3D's (2026-11-14; committed by the user, a1a7a2e)** — docs/profiler-
  performance-design.md §B "Follow-up after PF6", PERFORMANCE.md §6.1. User: "the XPBD GPU should … have a higher frame rate …
  Profile and fix" (read as each world's step time: lockstep frames are shared). Profiled: velocity iterations (4 × 8) 60–70 % of the
  GPU's solver time (each a pass over every contact color + Jacobi set + gather); chains 7 439 speculative contacts (11 touching).
  **Comparison**: `--gpu-solver S/P/V` + panel combo (`SolverChoice`, `GPU_SOLVER_CHOICES`, `set_solver()`), default **4/3/1** (library
  default 4/3/8 unchanged: the user's PF5 decision); pipeline cache file `gfx_physics_comparison.pipelines` (cwd; a cold creation took
  36 s). **`GpuOptimization::REACHABLE_CONTACTS`** (1 << 11, default): contact_prepare mode bit 1 drops contacts none of whose points is
  touching (speeds-sum + gravity test) nor within LINEAR_SLOP (spec 67) → empty manifold, friction anchors marked slipped (w = 1);
  other bits (excluded from TheOptimizationsGiveTheBaselinesBits). Test ContactsThatCannotMeetWithinAStepAreNoConstraints (tilted
  rods, no gravity, fast ball: 4× fewer constraints; mutation-checked). Result size 8 (Box3D ÷ GPU): pile 2.3, wall 1.25, pyramid 3.2,
  cloth 4.7, **chains 0.68** (speeds-sum keeps fast links' contacts), size 1 0.47–0.83 (GPU floor 1.4–3.5 ms). Gotcha: the pair filter
  already drops pairs whose boxes are out of reach — the flag's test needs tilted shapes (boxes much larger than the shapes).
- **Follow-up after PF6: the chains (2026-11-15; committed by the user, d46b54b)** — docs/profiler-performance-design.md §B "Follow-up after
  PF6: the chains", PERFORMANCE.md §6.2. User: "Work on the chains". **Defect found and fixed**: the Jacobi mode diverged on chains
  (NaN on the RTX at step 11) since the fix after G10: two equal-mass joints on a link gave shares ½ + ½ = 1 → P = 1, unsplit;
  `whole_share()` in solver.glsl: joints between rigid bodies count a whole share (equal splitting), pins (particle joints) and
  contacts keep shares (jacobi_gather mode 2 + joint_solve). **`RELATIVE_SPEED_COLORING`** (1 << 12): contact_prepare mode bit 2 →
  `CONTACT_DISTANT` (8) when no point can meet at its points' relative velocity + pull nor is within slop; color.comp mode 0 → overflow
  color. **`OVERFLOW_NEW_COLORS`** (1 << 13, with RECORDED_PASSES_BY_USE): only in steps recording the overflow passes anyway: no spare
  colors, a new color's constraints settled into the overflow set in color mode 2 (argument bit 0 buffer, bits 8–15/16–23 recorded
  joint/contact colors, bit 24 on); else as before (a first version without spare colors everywhere replayed more). RECORDED_PASSES_BY_USE
  also records **coloring rounds** used + 2 (GpuSolverCounts 100 B: coloring_rounds, uncolored; replay with 24 when undecided remain:
  same bits). CPU: `BodyMotion` per slot (`keep_motion()` in apply after make_patch and in read_back; `step_motion()` reads it; Debug
  cross-check `recorded_body_motion()` → PhysicsError), first part submitted after the broad phase (`ContactStep::after_broad_phase`
  PartBoundary fn + context; `GPU_XPBD_FIRST_PART_DISPATCHES` 16), joints read back in parallel (`m_joint_broke`). Comparison
  `--gpu-optimizations`. Tests (all mutation-checked): ChainsOfLinksSwingAtTheirSpeedInEitherMode, BodiesMovingTogetherAddNoColors,
  NewColorsJoinTheOverflowSetInsteadOfSpareColors (chains + a six-rod hub needing new colors), PassesRecorded… (balls dropped 20 cm,
  without OVERFLOW_NEW_COLORS). Measured (previous commit built in build/head, alternated): chains 1/4/8 GPU 1.38/2.58/3.15 →
  1.20/1.70/2.24 ms vs Box3D 0.64/1.20/2.09 (0.53/0.71/0.88×); every other scene faster. Not reached: chains parity (next: contact
  cache of pushed contacts only, 0.25 ms of sorts at size 8). **Measuring gotchas**: GPU clocks bimodal (the same benchmark settings
  1.70 or 2.0 ms), some comparison runs slow both worlds 3–4× (throttling): alternate, ≥ 3 rounds, use counts (dispatches, colors,
  rounds) to decide; PowerShell 5.1 `Get-Content -Raw` reads UTF-8 scripts as ANSI (mangled "×": patch_tool aborted mid-way; edit
  scripts with Python/the Write tool only); `git stash` in a worktree lands in the shared stash list (build/head's PF5b patches
  are now stash@{0}/{1}).
- **Follow-up after PF6: the contact cache (2026-11-15; committed by Claude at the user's request)** — docs/profiler-performance-design.md §B "Follow-up
  after PF6: the contact cache", PERFORMANCE.md §6.2 end. User: "Rebuild the cache". `GpuMatchOptions` {instance_count, listed}
  (exported with GpuNarrowPhase; match()'s defaulted last parameter): keys of bit_width(instance_count) bits, empty manifolds keyed
  at the instance count (same bits; 32 → 14 bits for the chains); a list of previous slots (contact_keys reads them, values =
  slots). **`PUSHED_CONTACT_CACHE`** (1 << 14): contacts_report mode 0 argument bit 0 flags pushed slots (particles too) →
  compacted into `held_slots[parity]` (GpuSolverParameters 376 B held_flags/held_slots; GpuSolverCounts 104 B `held`;
  `previous_held` from the read-back counts = the next match's exact maximum → rank sort below 4096; 0 → keeps_anchors false).
  Found: friction anchors kept across steps barely matter at rest (same creep to the µm kept/new/none; 87 friction tests pass with
  none kept) → the world-level test compares bits where every contact pushes. Tests (mutation-checked):
  PushedContactsKeepTheirAnchorsAsWithEveryManifoldCached, TheContactCacheSortsOnlyThePushedContacts (600 balls: 216 stayed under
  the rank-sort limit), TheCacheFindsEachPointsPredecessor extended. Measured vs d46b54b: chains 8 2.32 → 2.19 ms (per round
  Box3D ÷ GPU 1.17–1.48: faster than Box3D at size 8), 4: 1.81 → 1.68, 1: 1.11 → 1.10; others same or faster. **Gotcha**: the
  size-1 pyramid's GPU step is bimodal (3.9 or 6.7 ms) and the second program of a pair often lands in the slow state — swap the
  order before calling a regression (scratchpad ab_head_comparison_reversed.ps1).
- **Follow-up after PF6: small worlds' passes and a large scene alone (2026-11-15; implemented, awaiting validation)** —
  docs/profiler-performance-design.md §B "Follow-up after PF6: small worlds' passes and a large scene alone", PERFORMANCE.md §5,
  §6.2 end, §6.3, §7. User: "Commit the changes and proceed to the next step. After finishing, I also want an launch.json task …
  at least 60 FPS using the XPBD GPU but that cannot be ran using Box3D at acceptable frame rates". Pass cuts kept: graph entries of
  no body keyed at the node count (sort `key_bits(node_count)`, ranges skip it, jacobi_gather mode 3 `< node_count`); islands' hook
  rounds by use (`COUNT_ISLAND_ROUNDS` 26, GpuSolverCounts 108 B `island_rounds`, argument = round | bit 31 last round, complete_step
  clamp(used + 2, 2, 64) under RECORDED_PASSES_BY_USE; counter "GPU XPBD: island rounds"); test IslandRoundsFollowWhatTheLastStepUsed
  (mutation-checked); measured chain −7/−10 %, many_boxes −3/−9 %, pyramid −1 %. **Single-workgroup substeps (`FUSED_SUBSTEPS`,
  solver_substeps.comp, pass bodies as .glsl functions) built, measured 1.6–6.5× slower (chain 0.41 → 0.64/0.71 ms, pyramid 2.05 →
  5.19, resting boxes 0.27 → 1.77) and removed** — the passes are work-bound across SMs, not dispatch-bound (attempt's diff in the
  session scratchpad fused_attempt/, not durable). Comparison **`--single <backend>`** (one world, whole window via `areas_of()`,
  panel "N frames a second", `--frames` prints frame mean/median/slowest), launch config **"gfx: Large scale at 60 FPS (GPU XPBD;
  Box3D for contrast)"** (pyramid, inputs largeScaleBackend gpu_xpbd/box3d, largeScaleSize 4/6/8 default 6, --no-sleep --real-time,
  profile build), CTest `PhysicsComparison.SingleWorld`. Measured: size 6 (12 529 boxes) GPU step 10.2 ms (~88 fps) vs Box3D 29.1 ms
  (~10 fps real time); size 8 12.4 ms (~70) vs 43.9 (~7); size 10 15.9 ms (< 60). Size-8 GPU step: ~4.7 ms reporting contacts
  nothing reads (follow-up). **Then (user: "The image shown is showing 6 frames per second, not 60. It has to be improved and
  optimized" — a capture made while locked)**: three faults of the real-time loop fixed: (1) presentation stalls while locked (not
  the program's); (2) catch-up spiral in `Scene::advance` → `catch_up_steps(cost, frame_seconds)` = steps fitting in
  max(frame time, STEP) at the last step's wall time (≤ MAXIMUM_CATCH_UP_STEPS 2), rest dropped; (3) frames waited for the running
  step → new **`PhysicsWorld::is_step_finished()`** (pure virtual noexcept; SteppedWorld reads step_finished under step_mutex; null
  world + BarePhysicsWorld true; SteppedWorldTest.AsynchronousStepsRunOnTheWorldsThreadAndRefuseQueries extended): advance()
  returns at once while the step runs (alpha held ≤ 1); the sandbox calls finish() itself before picking (unchanged). Panel:
  "<backend>: N steps a second, M % of real time" (`Side::track_speed`, half-second windows); `--frames` prints simulated vs real
  time. Measured unthrottled (240 Hz): size 6 GPU 11.6 ms, 98 % real time, 221 fps; Box3D 56 ms, 27 %; size 8 88 % vs 19 %; GPU
  sizes 10/12 75/61 %. Rendering at 240 fps slows both worlds' steps (GPU 10.2 → 11.6, Box3D 29 → 56 ms). **Gotcha**: when the
  workstation is locked (LogonUI.exe running) presentations stall 0.25–1 s or are paced at ~30 Hz (it changed during the session) —
  window frame rates cannot be measured then; the panel's steps a second / % of real time still can. **Then (user: frames < 10 fps
  when shooting; "add a launch.json item … Release")**: committed 903a5a8 at the user's request first; not reproduced on a quiet
  machine (`--shoot-every N`, new: scripted Space); the world advanced only when a frame did (locked screen: 6 % real time) and
  shots waited for the running step → **`Scene::start_stepping()`** etc. (a thread per scene in the comparison's real time:
  begin_step under `m_mutex`, wait_step outside, capture under it; frames lock to draw/shoot; `update_drawn_time()` interpolates by
  time since the last capture) — locked screen: 100 % real time at 1.9 fps; shots no longer finish(); launch "gfx: Large scale at
  60 FPS (Release, no debugger)" (`node-terminal` + task "gfx: Build Release (physics comparison)").
- **Follow-up after PF6: contacts reported only when wanted (2026-11-15; implemented, awaiting validation)** — design doc §B of
  that name, PERFORMANCE.md §6.3/§7. **`PhysicsWorldDescription::report_contacts`** (default true): false → framework clears
  contacts/events/statistics.contacts after simulate, contacts_of UNSUPPORTED; **`edits::DestroyCollider::bounds`** (last box, set
  by RecordApplier before clearing; new records start `Aabb::empty()`); GPU: record_reports(recorder, reports) flags only, no
  copies/conversion, `wake_beside_destroyed()` (box + speculative + LINEAR_SLOP); Box3D: shapes without contact/hit events,
  capture skipped; reference: touching pairs kept, no list/events. Comparison `--contacts on|off`, launch input largeScaleContacts.
  Tests: WorldsReportingNoContactsPublishNone, destroy-box check, conformance WorldsReportingNoContacts… ×6 (mutation-checked).
  Measured: GPU −31 % (size 6 9.80 → 6.74 ms), Box3D −67 % (28.2 → 9.25 ms: the wrapper's contact conversion); without reports
  Box3D falls behind from size 12 (73 % vs GPU 99 %). **Found**: GPU pyramid kept awake sags after ~45 s with every solver setting
  (Box3D stands) — follow-up 6. Gotcha: a running comparison window locks its .exe — rename it aside (Move-Item) to relink without closing
  the user's window.
- **Animation A0 as built (2026-11-17)** — docs/animation-design.md §10 "A0 as built" (6 deviations). Core: **`gfx.core.jobs`**
  (JobScheduler/InlineJobScheduler/ThreadJobScheduler(threads, WorkerStartFunction)/for_each_range/JobTicket, moved from
  gfx.physics.tasks, which export-imports it and keeps aliases; physics ThreadTaskScheduler = derived class naming workers
  "physics task N"), **`gfx.core.binary`** (load/store_little_endian incl. signed, align_up, xxhash64 moved from
  gfx.ui.atlas_format, which says `using gfx::xxhash64;`), **`gfx.core.log`** (LogSeverity in core enums, LOG_MESSAGE_CAPACITY
  480, DEFAULT_LOG_SEVERITY WARNING; StandardErrorLogSink default, MemoryLogSink ring; `log_message()` formats with
  format_to_n, `complete_characters()` keeps UTF-8 whole). Target **`gfx::animation`** (source/animation, option
  GFX_BUILD_ANIMATION; decoupled from graphics/platform/UI/physics): enums (AnimationSubsystem "gfx::animation",
  AnimationAssetSection NAMES 0/SKELETONS 1 stored, AssetVerification, AssetProblem), handles (7 kinds + 5 identifiers,
  literals `_joint` etc., explicit instantiations), errors (AnimationError lists every problem), runtime partitions
  :transform (JointTransform TRS 48 B, AffineMatrix 3 rows 48 B, SoaJointTransform 160 B, constexpr to_affine/multiply in the
  kernels' op order), :skeleton (SkeletonView over spans, Skeleton checks all problems, data in vectors so views survive moves,
  skeleton_hash FNV-1a 64), :pose (LocalPoseBuffer, local_to_model via SIMDe kernels = constexpr bits, JointMask), format
  (`.gfxanim`: docs/animation-format.md; constexpr AnimationAssetView::parse, in-place typed spans via
  `std::start_lifetime_as_array<T>(const void*, n)` — `<const T>` fails in libstdc++ 16's asm; AnimationAssetWriter).
  Tests gfx_animation_tests (18; hand-written constexpr blob = writer output byte for byte; 25 damages), gfx_animation_allocation_tests
  (1), AnimationDecoupling.RuntimeImportsOnlyCoreAndAnimation, core JobSchedulerTest/BinaryTest/LogTest.
- **Animation A1 as built (2026-11-17)** — docs/animation-design.md §10 "A1 as built" (3 deviations). Core
  `Identifier::from_value()`. Enums Interpolation, LoopMode, RootMotionMode, LayerBlendMode, TrackTarget (incl. ROOT_*),
  KeyEncoding, ClipFlag; NO_TRACK, MAXIMUM_SKIN_INFLUENCES 8, BLEND_WEIGHT_EPSILON. Runtime partitions :clip (ClipTrack 24 B
  records, smallest-three rotations in 4 words, ClipView, AnimationClip extracting root motion so M∘J' = J at keys, additive
  clips, advance_time, cursored sample_clip = same bits in any order, curves, morph weights, root_motion_delta across wraps),
  :blending (blend_poses, additive_delta/apply_additive), :events (AnimationEventQueue, collect_events [from,to) / (to,from]),
  :skinning (octahedral normals/tangents 32 bits, Skin, SkinnedMesh with weights summing to 65535 and per-vertex morph lists,
  skin_vertices in the GPU's order, SkinnedVertex 20 B). Benchmark gfx_animation_benchmark (benchmarks/animation; CTest
  AnimationBenchmark.Smoke): Release 100 chars 0.27 ms / 500 chars 1.23 ms on 6 threads. Tests: angles via 2·atan2(|v|,|w|) in
  double (acos of float dots cannot resolve < 3e-4 rad); allocation tests need noinline operator new in Release.
- **Animation A2 as built (2026-11-18)** — docs/animation-design.md §10 "A2 as built" (5 deviations). **User (2026-11-18): "use
  commercial available packages, as long as they are MIT or equivalent licensed, such as assimp"** → the own BVH reader was
  replaced by **assimp 6.0.6** (BSD-3-Clause; `gfx_require_assimp()`: v6.0.6 archive 153 MB SHA-256 5f7ed412…7204c, static,
  own zlib, importers BVH COLLADA X MD5 SMD IQM 3DS PLY STL GLTF FBX OBJ only, warnings not errors); cgltf 1.15 (360db1a9,
  `gfx_require_cgltf()`, CGLTF_IMPLEMENTATION in a generated .c) and ufbx 0.23.1 (26a482ae, `gfx_require_ufbx()`) kept first for
  glTF/FBX/OBJ. Target **`gfx::animation_import`** (option `GFX_BUILD_ANIMATION_IMPORT`; source/animation/import/): partitions
  :scene (ImportedScene IR), :settings (JSON via nlohmann plain TU settings_json.cpp), :registry (ImporterPlugin, ImporterRegistry
  content probe then extension, find_named, exported make_gltf/fbx/assimp_importer), :compiler (compile_asset); units
  gltf_importer, fbx_importer (empty file refused), **assimp_importer.cpp + plain TU assimp_scene.cpp behind std-free
  assimp_scene.hpp (Visitor of plain arrays; IOSystem serving the source from memory, other files from disk)**; post-process
  Triangulate|JoinIdenticalVertices|SortByPType|FlipUVs (**no ValidateDataStructure: it refuses mesh-less scenes = every BVH**),
  no skeleton dummy mesh, FBX pivots off, cm→m; BVH: assimp's semantics (six channels = translation replacing the offset),
  EndSite_ leaves + synthesized constant channels dropped, clip "Motion" named after the file. Tool `gfx_animation_importer`
  (+ `--importer glTF|FBX|assimp`), `gfx_add_animation_assets()` (+ IMPORTER). Format: sections **CLIPS 2 / SKINS 3 / MESHES 4**
  (records byte for byte the runtime's; clip 112 B, track 24, mesh 80, skin 32; constexpr checks of everything), view
  clip/skin/mesh accessors + find_clip/find_mesh, writer add_clip/add_skin/add_mesh, `NO_SKIN`. Tests: gfx_animation_import_tests
  (14, incl. assimp vs cgltf on the same glTF, assimp vs ufbx on the same FBX, Collada, damaged sources × 3 importers),
  AnimationAssetSectionsTest (3: round trip, 16 damages, 1000 random damages), **gfx_animation_embed_tests** (tests/animation/
  assets/capture.bvh + capture.json embedded at build time, static_asserts). Facts: ufbx trusts a cluster's `Transform`, assimp
  derives the bind from `TransformLink` — consistent files only (the test FBX was fixed); ufbx OBJ meshes have no name;
  quantized 60-unit ranges err up to 4.6e-4. Bash heredocs with apostrophes still fail: patch scripts in the scratchpad via Write
  (patch_tool.py keeps line endings).
- **Animation A3 as built (2026-11-18)** — docs/animation-design.md §10 "A3 as built" (5 deviations). Enums GraphNodeKind,
  ParameterKind, ConditionKind, TransitionBlend, BlendCurve, GraphProblem (20), JointSource, SkinningPath; MAXIMUM_GRAPH_* capacities,
  NO_GRAPH_NODE, DEFAULT_EVENT_WEIGHT_THRESHOLD 0.5 (generator scratchpad animation_enums.py `<phase>`; profiler gained
  `ProfilerCategory::ANIMATION`, ALL_PROFILER_CATEGORIES 8 bits). Module **gfx.animation.graph** (source/animation/graph:
  :definition = AnimationGraphDefinition fixed arrays + constexpr GraphBuilder in a lambda (`make_animation_graph([](GraphBuilder&
  graph) {...})` consteval → non-constexpr `animation_graph_error_<problem>()`; `build_animation_graph()` run time) +
  graph_problems(); :graph = AnimationGraph (checked, owns names, slots, sync groups, pose buffers, state clip lists, subtrees),
  AnimationGraphInstance (update: transitions top-down through active states, triggers consumed, weights (1D neighbours, 2D gradient
  bands), clip advance by the NODE's loop mode, sync followers take the leader's phase, root motion blended, events ≥ threshold,
  pose; crossfade blends; **inertialization** = Bollo quintic `inertialize()` on offsets from the machine's last two poses), graphs
  are trees). Module **gfx.animation.system** (source/animation/system): AnimationLibrary (aligned asset copies, objects in code),
  DefaultExecutionPolicy (coverage bands → interval 1/2/4/SKIPPED), CpuAnimationResolver, Character (move-only, released at next
  update), AnimationSystem (choices: overrides, policy, intervals, budget demotion by priority; for_each_range jobs; events merged by
  slot; PREVIOUS_POSE/SKIPPED still update the graph without the pose). Benchmark `--modes raw,system`: Release system 100 chars
  0.21 ms, 500 chars 0.98 ms on 6 threads. Tests: AnimationGraphTest 9, AnimationSystemTest 3 (1 vs 8 threads bit-identical),
  allocation (system updates 0), compile-failure AnimationGraphRejects{UnknownStates, UnreachableStates, TriggersUsedAsWeights}.
  Gotcha: the import scan of source/animation catches any draft directory (gpu/ excluded with -DEXCLUDE=gpu); a benchmark struct
  named `Character` collided with gfx::animation::Character.
- **Animation A4 as built (2026-11-18)** — docs/animation-design.md §10 "A4 as built" (7 deviations). Target **`gfx::animation_gpu`**
  (option GFX_BUILD_ANIMATION_GPU; module gfx.animation.gpu on gfx.enums/errors/handles/interface + gfx.animation; decoupling CTest
  GpuResolverImportsOnlyGraphicsAndAnimation); shader includes in gpu/shaders/include/gfx/animation (cache variable
  `GFX_ANIMATION_SHADER_INCLUDE_DIRECTORY`; skinning.glsl: bindless views binding 3 as floats/words, octahedral codecs,
  gfx_palette_point/vector, gfx_skin_position for vertex shaders). System side: `GpuSkinningConnection` (register/release/
  begin_update/submit from jobs/end_update), `AnimationSystem::attach_gpu_resolver()`, `Character::set_morph_weights()`,
  report.gpu_skinned. `GpuAnimationResolver`: meshes staged by itself, uploaded by prepare(); output pool, two ranges per character
  (motion vectors); TransientBufferAllocator region per frame (work list, palettes, weights; atomic bumps); record() = barrier,
  one dispatch, barrier; palette_of() for GPU_VERTEX; capabilities (storage range, 256 invocations, 12 KiB shared, workgroup count
  — **Intel allows 65 535 workgroups per dispatch**) → BackendCapabilityError. skinning.comp: workgroups of 256, binary search of
  the work item, **palette in shared memory**, `precise` → **positions = CPU bit for bit** (without precise both GPUs fail), normals/
  tangents within one 16-bit step; CPU `skin_vertices()` skips morphing when every weight is 0. Measured Release (500 × 5 000
  vertices): RTX 0.49–0.53 ms (budget 0.5), Intel 5.6–8.1 ms. Tests gfx_animation_gpu_tests (4 × 2 GPUs: bit-exact compute skinning,
  vertex path via test shader vertex_skinning.comp, fallbacks, **0 allocations** with one reused command buffer — a fresh one grows
  its barrier vector once —, measurement). Gotchas: `buffer` is a GLSL reserved word (again); shaders need
  `GL_GOOGLE_include_directive`; `BindlessIndex::value()` is a function; a `Character&` into a vector that reallocates dangles.
- **Animation A5 as built (2026-11-23)** — docs/animation-design.md §10 "A5 as built" (5 deviations). Exported partition
  `gfx.animation.gpu:textures` (textures.cppm/.cpp; include gfx/animation/bone_texture.glsl): BakeDescription, BakedTexture (RGBA32F,
  texels kept as the CPU reference, record_upload once, sizes checked → BackendCapabilityError; array flag — a one-target morph
  texture is still an array view), BoneTexture (3 texels per palette entry per frame; `row()` = the shader's a + (b − a) t;
  **`frame_at(now, start, rate)`** = gfx_bone_texture_frame()'s ops: wrap by floor of a division corrected by one turn),
  VertexAnimationTexture (position + encoded normal bits in w), MorphTargetTexture, TexturePlayback (regions per frame in flight,
  only changed instances written, `set()` from several threads, `add_instance()`). System: `GpuSkinningConnection::can_play()` /
  `submit_playback()`; TEXTURE_PLAYBACK characters update their graph without the pose and hand over the **heaviest CLIP node**
  (clip, time, node speed); `AnimationFrameReport::texture_played`; CharacterState::slot_clips. Resolver: `bake_clip(skeleton, clip,
  mesh)`, `bone_texture()`, one instance per registered character rewritten only on clip/rate/phase change (> 0.01 frame), epoch
  moved every 1 024 s, `playback_of()`; work items with word 7 bit 31 → skinning.comp loads the palette from the texture at the frame
  it computes (push constants + playback buffer, region, now). Tests TextureAnimationTest (7 × 2 GPUs; fixture + helpers in
  tests/animation/gpu_test_support.hpp, shared with GpuSkinningTest; test shader texture_sampling.comp modes 0–4).
- **Animation A6 as built (2026-11-23)** — docs/animation-design.md §10 "A6 as built" (3 deviations). Module
  **gfx.animation.inverse_kinematics** (source/animation/ik, in gfx::animation): JointLimitKind {NONE, HINGE, SWING_TWIST},
  MAXIMUM_FABRIK_JOINTS 16, MAXIMUM_FULL_BODY_EFFECTORS 8, MAXIMUM_FULL_BODY_JOINTS 32; EffectorTarget, SolveResult, JointLimit
  (relative to the joint's rest rotation), swing_twist(), project_onto_limit(), model_transform(); InverseKinematicsSolver:
  TwoBoneSolver (law of cosines, pole swivel, bend limits, soft reach), FabrikSolver (passes, rotations rebuilt + limits projected,
  CollisionCheck), FullBodySolver (damped weighted least squares on the m×m system, Cholesky, stiffness, Levenberg–Marquardt);
  TargetProvider/GameplayTargets, WeightSpring. Tests InverseKinematicsTest (5) + allocation (IK solves 0).
- **Animation A7 as built (2026-11-24)** — docs/animation-design.md §10 "A7 as built" (4 deviations). Module
  **gfx.animation.procedural** (source/animation/procedural, in gfx::animation): ProbeKind, StairState, MAXIMUM_FEET 4,
  MAXIMUM_PROBES_PER_CHARACTER 8; GroundProbe interface, ProbeSlots (reuse within reuse_distance), ProceduralPosePipeline
  gather_probes/cast_probes/apply (feet by ground height relative to the base, planted lock + release distance, foot tilt,
  **pelvis drop = what each leg lacks to reach within its firm reach (LEG_SOFTNESS 0.02)** — found: soft reach left stretched legs
  7 mm high —, slope lean, capture-point balance vs the planted soles' hull, stairs, two-bone legs). System: CharacterDescription::
  procedural, Character::set_motion/procedural_output, **AnimationSystem::run_probes(probe)**, adapted copy of the graph's pose,
  report adapted/probes_cast. Target **gfx::animation_physics** (option GFX_BUILD_ANIMATION_PHYSICS; gfx allowed only through the
  GPU physics backend; decoupling CTest PhysicsBridgeImportsOnlyPhysicsAndAnimation; the runtime's import scan excludes gpu and
  physics): PhysicsGroundProbe (ray_cast / sphere shape_cast; Box3D's casts stop ~5 mm early). Tests AdaptiveMovementTest (7),
  allocation (adaptive characters 0), gfx_animation_physics_tests (PhysicsProbeTest × Box3D, reference). Measured Release: 100 characters' probes + adaptive layers 0.209 ms on one thread (casts excluded). Found: constrained FABRIK leaves the bend on the last joints → DLS refinement; DLS stalled at limits → active set (0.02 weight). Release: two-bone 0.35 µs, full-body 8.1 µs. Measured Release: 10 000 playbacks written 0.005 ms CPU, evaluated 0.053 ms RTX / 1.03 ms Intel.
- **Animation A8 as built (2026-11-24)** — docs/animation-design.md §10 "A8 as built" (4 deviations). Enums RagdollShape,
  RagdollJoint, RagdollState, RagdollMode, GetUpSide, MAXIMUM_RAGDOLL_PARTS 32, NO_RAGDOLL_PART. Partition
  **gfx.animation.physics:ragdoll**: RagdollPartDescription/RagdollProfile/RagdollNote, RagdollBuilder::build (profile checked
  whole; body frame = joint frame; colliders between joint and end; negative group per ragdoll; refused joints → ball and socket +
  note), RagdollInstance (follow = move_kinematic, activate with the animation's velocities, read_pose parent-first, apply_hit,
  at_rest, get_up_side/transform), humanoid_ragdoll_parts() (**twelve** parts). RagdollBlendController in gfx.animation.procedural
  (smoothstep weights, per-joint weights). Tests RagdollTest (5 × Box3D, reference), RagdollBlendTest.
- **Animation A9 as built (2026-11-24)** — docs/animation-design.md §10 "A9 as built" (5 deviations, 6 findings). Partition
  **gfx.animation.physics:active**: ActiveRagdollController (compute any thread / apply between steps), muscles = stable PD in
  joint space with **gains ∝ the pair's reduced inertia tensor** (each side about its joint, children as reduced masses
  m M/(m+M), divided by the muscles meeting at the part: `m_connections`) so τ = I(ω²(e − Δtω_rel) − 2ζω(ω_rel − ω*))/(1 + 2ζωΔt),
  ω = 2π min(f, `muscle_frequency_limit` 0.05 × step rate), **+ weight below the joint carried**, ±τ child/parent; **root assist =
  weight at the root + uniform field** (linear/angular acceleration from the body's momentum, mass, inertia tensor; each part m a
  and I α); guards: non-finite → reset, angular clamp, **linear clamp relative to the body's COM** (limit × distance), separation
  N steps → reset; fall = root tilt/height → limp. RagdollSystem (parallel compute, ordered apply, LOD intervals). Findings (all
  traced and fixed): assist carried pelvis mass only; scalar-axis gains with all-axis damping (arms 11 rad/s in a step); whole
  child masses on the free pelvis (period-2 oscillation ×3/step); root-only assist too weak for a stagger; flung forearm spin via
  its joint; 6 Hz muscles at 60 Hz oscillating on the reference backend. Tests ActiveRagdollTest (5 × Box3D, reference). Measured Release: 50 ragdolls × 12 parts 0.53 ms on one thread.
- **Animation A10 as built (2026-11-24)** — docs/animation-design.md §10 "A10 as built" (4 deviations, 4 findings). Program
  **gfx_animation_example** in examples/physics_sandbox (third program of that CMakeLists; compiles the sandbox's modules; links
  gfx::animation_physics): walkers on circles, stairs along z at x = 8 (up 6, landing, down 5), ridge at x = -8, steering (ground
  ahead under middle and feet ±0.15 m: |Δh| > 0.32 → turn back), **RAGDOLL_LAYER (LAYER_1) out of the ground probes**, PROP_LAYER
  (balls) out of the bases' probe but not the feet's, probes start just above what they measure; --script checks incl. ankles
  (< 0.1 % dips, < 15 cm); CTest AnimationExample.SDL3 (Box3D) / .GLFW (reference); launch "gfx: Animation example" (Debug) and
  "(Release, no debugger)" + task "gfx: Build Release (animation example)". Benchmark modes raw/system/adaptive, budgets PASS/OVER,
  --baseline/--record-baseline/--confirmations. Scratchpad ppm_to_png.py (stdlib, divisor). Measured Release: 48 characters 240 fps (display rate), 200 characters 158 fps.
- **Animation A11 as built (2026-11-25)** — docs/animation-design.md §10 "A11 as built" (3 deviations). Hot reload (Debug):
  AnimationLibrary::add_asset_file/poll_changes/generation/watched_contents (clips replaced behind handles; old blobs kept;
  skeleton change → REFUSED), AnimationGraphInstance::rebind_clips, the system rebinds at the next update (report.rebound).
  AnimationFrameReport::problems (AnimationFrameProblem bitmask) logged when they start; AssetReloadResult {RELOADED, REFUSED,
  UNREADABLE} (**FAILED is a Windows macro**: CompilationCheck.NamesDoNotCollideWithPlatformMacros caught it). Fuzzer
  gfx_animation_fuzz_tests (GFX_FUZZ_ITERATIONS, GFX_FUZZ_ONLY, flushed progress): found assimp 6.0.6 crashing on glTF skins
  without inverseBindMatrices (guard: gltf_unsafe_for_assimp() with cgltf), trackless clips (compiler skips, writer refuses),
  meshes with all-zero morph targets (reader now accepts targets without deltas; writer refuses partial triangles); assimp's
  Collada reader still crashes on damaged files (documented). Preset `coverage` (examples/benchmarks off; platform must stay on:
  a defect test links it) + tools/coverage_summary.py: 91.1 % of source/animation. Docs: docs/animation-guide.md,
  docs/animation-validation-report.md, README "## Animation" (sample compiled -Werror and run), architecture.md §11 (build §12; 45
  diagrams render). Gotchas: VS Code's CMake Tools reconfigured build/debug with gcc/g++ after a CMakeLists edit, wiping the cache
  and the GPU_XPBD/profiler options (run `python build.py --configure-only` twice); stdout redirected to a file is buffered — a
  crashing long run loses its last lines (flush progress).
- **Animation performance pass on GPU XPBD (2026-11-25)** — docs/animation-design.md §10 "Performance pass on the GPU physics
  backend", PERFORMANCE.md §6.4, gpu-xpbd-design.md §B "Fix after G10: the gyroscopic term implicit". Sample: `--physics gpu_xpbd`
  (GRAPHICS + COMPUTE queues, gpu_xpbd::create_physics_world(description, device), probes QueryEngine::ABSTRACTION),
  **PhysicsWorldDescription::asynchronous_stepping** (else begin_step() runs the step inline on the caller's thread!), begin_step at
  frame end / wait_step at next frame start, `--trace` (TracedFrame + PROFILE_SCOPE blocks), `--unlocked` (MAILBOX/IMMEDIATE),
  steering every STEERING_INTERVAL 8 frames, ankle checks --script only. Library: **model_transforms(skeleton, local, out)** (one
  parents-first pass, same bits) used by RagdollInstance::follow/activate (State::model/previous_model scratch) and
  ActiveRagdollController (m_model/m_previous_model): 50 active ragdolls 0.53 → 0.27 ms. GPU skinning bandwidth-bound (~270 GB/s).
  Physics bridge tests parameterized with GPU_XPBD when available (GPU_TESTS ".*GPU_XPBD.*"). **GPU XPBD fix**: xpbd_integrate.comp
  gyroscopic term implicit (Catto, one Newton step in body frame, as Box3D) + quarter-turn-per-substep cap; cross_matrix() moved to
  step.glsl; test GpuXpbdTest.ThinBodiesSpinningFastKeepTheirEnergyAndMomentum. Measured unpaced on GPU XPBD: 48 chars 675 fps,
  200 chars 264 fps (p95 200). Scratchpad trace_summary.py (Chrome trace → ms per frame total/self per scope). Gotchas: VS Code's
  CMake Tools reconfigures build/debug on CMakeLists edits (iterate in build/profile); presentations stall ~500 ms while the
  workstation is locked (LogonUI.exe) — leave such frames out.
- **Fix after G10: tall walls (2026-11-26; user: the comparison's GPU wrecking wall collapsed before the ball hit)** —
  gpu-xpbd-design.md §B "Fix after G10: tall walls". Cause: G5's compliance on the multipliers made each contact a spring
  under its load (90-row wall sank 1.24 m in 0.5 s, tipped over). Now: **rigid contacts**, the overlap a point has at the
  substep's start (separation − the substep's motion) kept within LINEAR_SLOP and pushed out beyond it at **Box3D's bias rate**
  (contact_hertz + contact_damping_ratio, ×2 against a static side, ≤ 0.25/h, ≤ maximum_push_speed); speculative points rigid at 0;
  **warm start**: normal multipliers kept across substeps, **jacobi_gather mode 8** applies every contact's multipliers per node
  before the first projection (record_warm_start(), one dispatch a substep), contact_prepare carries the predecessor manifold's
  (matched point, else nearest anchor; scaled to the predecessor's total and warm_scale = (h/h_prev)²); **multipliers
  double-buffered**, MULTIPLIER_VECTORS 5 (5th = allowed overlaps); GpuSolverParameters 388 B (previous_multipliers, warm_scale,
  contact_damping_ratio); record_positions(recorder, first, substep) (mode bits 8-15 = substep); **contact_velocity adds its
  normal impulse × h to λ (≥ 0)** = Box3D's relax. Rejected after measuring: per-point cache predecessor (duplicates: 4-stack
  rocked), even spread (wall bent), no relax feedback (column oscillated), full push-out (top rows launched), soft push
  (λ − λ₀ compliance), springs + warm start, sink-to-slop, no slop, 1 mm slop, warm factor < 1, fresh anchors, no static
  friction. Result: 6-stack rests 0.1 mm/s and sleeps; test TallBrickWallsStandOnTheirWarmStartedContacts (40 rows coloring, 20
  Jacobi; fails without cross-step warm start); comparison wall at size 8 on **8/3/1 stands until the ball and takes its hole
  like Box3D (5 s)**, still buckles from ~6 s (S-bending, e-fold ~1.6 s; Box3D's stands): follow-up = velocity-level contact
  pass (Box3D soft step) or central friction. Comparison: `default_gpu_solver(scene)` (WRECKING → 8/3/1, else 4/3/1),
  Options::gpu_solver optional. **Soft contacts (CONTACT_SOFT, G7's compliant cold projection, no warm start) for particles
  and bodies an active joint holds** (word per node uploaded with the joints: GpuSolverParameters 396 B, `jointed`/`jointed_count`):
  rigid contacts fighting rigid joints diverged a street of active ragdolls and failed ActiveRagdollTest.RandomHits on GPU (spin
  through joints); soft impacts/new contacts tried and dropped (a stack leaned 1.5 cm in Jacobi on Intel). Particle test's
  two-sided case allows the slop. Benchmark (profile, 4/3/8): many_boxes 10.4, pyramid 40.4 (top box 2 mm low), cloth 14.2,
  chain 2.9, mixed 19.9 (stretch 37 %), stress 7.5, two_worlds 11.0 ms. Kept awake, the comparison's size-8 pyramid now holds (17.73 m after 60 s; it sagged to 15.7 m by 59 s before).
  Experiment helpers (scratchpad): montage.py (PPM grid → PNG), wall_patch_*.py.
- **Street scene at 240 fps (2026-11-26; user 2026-11-24: a real scene in launch.json, actors and physics objects, active
  ragdolls GTA style, ragdolls, IK on walls and floor, 240 fps in Release)** — animation-design.md §10 "The street scene at 240
  frames a second". `gfx_animation_example --scene street` (Layout enum; defaults GPU XPBD when built + ACTIVE mode; 40 walkers
  on lanes, a third beside the walls): walls/ramp/platform/stairs, 48 crates+barrels on **PUSHABLE_LAYER** (out of both ground
  probes) placed clear of walkers' starts (a part starting inside a crate launched it), wrecking ball (distance joint, crane
  impulse keeps WRECKING_SPEED) → PASSIVE knock; balls (BEGIN) and props (HIT ≥ LIGHT_HIT_SPEED 2.5) → ACTIVE stagger; hands on
  walls: ray from the shoulder (filter masks ~(RAGDOLL|PROP|PUSHABLE), LayerMask operators), TwoBoneSolver per arm, WeightSpring.
  **`--step-rate`** (park 60, street 240): the frame steps 1/rate s (`step_seconds`), street world sub_steps = 240/rate, velocity
  iterations 1; script timings in seconds (10 s default). Summary prints frame mean/median/p95/p99 (after 1 s). Box3D refuses
  separate static/dynamic friction (props equal 0.55). CTest **AnimationExample.Street**; launch "gfx: Animation street at 240
  fps (Release, GPU XPBD)" (node-terminal + Release build task). Measured Release: paced 240 Hz median 4.17 ms, p95 4.24 (236/s);
  unpaced median 1.51 ms (662/s), p95 1.80 (557/s). Gotcha: GNU sed -i turned animation_example.cpp's CRLF into LF (restore).
- **Animation on the GPU AG0 as built (2026-11-26)** — docs/animation-gpu-design.md §6 "AG0 as built" (3 deviations). Graph:
  `PoseCommand` (16 B), `PoseProgram`, `AnimationGraphInstance::emit_program()` (evaluate()'s recursion as commands SAMPLE/BLEND/
  OVERRIDE/ADDITIVE/SNAPSHOT, same registers), `evaluate_pose()` (CPU fallback, returns clips sampled); enums PoseCommandKind,
  `JointSource::GPU_EVALUATION`, MAXIMUM_POSE_COMMANDS 128 / _WEIGHTS 256 / _REGISTERS 16, NO_POSE_MASK. System:
  `GpuSkinningConnection::register_evaluation()` / `submit_program()` (defaulted false), GPU_EVALUATION characters worked on the
  **calling thread** (`cpu_work`/`gpu_work` lists), refused → evaluate_pose() + CPU path (fallbacks); `report.gpu_evaluated`,
  `CharacterView::gpu_evaluation`, `DefaultExecutionPolicyDescription::gpu_evaluation` (true), `CharacterDescription::needs_cpu_pose`
  + `Character::set_needs_cpu_pose()`. Resolver: blobs (skeleton: parents, depth levels, rest; skin: joints, inverse binds; clip:
  12 words per joint channels + times/values/16-bit words/ranges) staged by prepare(); jobs (16 words) + programs/operands in the
  frame region; registers in a device-local scratch buffer; description evaluation_words/evaluation_registers; statistics
  characters_evaluated/blobs_uploaded; hot reload → one frame on the CPU, prepare() remakes clip blobs (old buffers retired).
  Shader `pose_evaluation.comp` (workgroups of 64 over joints, binary key search, model space by depth levels in 12 KiB shared,
  palette into the frame region; `input` is a GLSL reserved word). **Not bit for bit** (GPU sqrt/division): palettes within
  4.8e-7 Intel / 8.3e-7 RTX (64–67 % of floats equal), positions 6.5e-7 m. Measured 500 chars: update 0.30 ms on 6 threads →
  0.19 ms calling thread; RTX passes 0.54 → 0.79 ms. Tests GpuEvaluationTest (4 × 2 GPUs; test shader copy_words.comp reads the
  frame region back), allocation test with 2 GPU-evaluated characters.
- **Animation on the GPU AG1 as built (2026-11-26)** — design doc §6 "AG1 as built". Commands INERTIALIZE (input = machine slot,
  operand = 4 weights: time, duration, velocity rate, flags 1 starting / 2 has history) and HISTORY; emit() mirrors
  evaluate_machine() whole; PoseProgram::machines (MAXIMUM_POSE_MACHINES 32). Graph: update() split into advance() + pose +
  finish_update(); `update_for_program()`, `program_accepted()`, `reset_histories()`, `m_program_histories`, `m_evaluation_seconds`
  (evaluate_machine() reads it: fixes a CPU fallback after the update using the new seconds), `state_machine_count()`. GPU: history
  buffer (`evaluation_histories` 2^22 floats, 38 per joint per machine, first-fit ranges via take_range/give_range), job words
  12–13, push history_buffer. Every-node test: no fallback, 110 frames within 1.2e-6.
- **Animation on the GPU AG2 as built (2026-11-26)** — design doc §6 "AG2 as built" (2 deviations). System IK (none before):
  `InverseKinematicsChain` variant (TwoBone/Fabrik/LookAt), `CharacterDescription::inverse_kinematics` (≤ MAXIMUM_CHARACTER_CHAINS
  8), `Character::set_ik_target()`; CPU: `solve_chains()` on `adapted` (local_pose() returns it); GPU: `append_chains()` → commands
  TWO_BONE/FABRIK/LOOK_AT with operands in program weights (MAXIMUM_POSE_WEIGHTS 1024); FABRIK collision → CPU only
  (`cpu_chains_only`). New `LookAtSolver`/`LookAtDescription` (MAXIMUM_LOOK_AT_JOINTS 4; direction limited against the pre-solve
  look). Shader: `local_values` shared (22 KiB total, EVALUATION_SHARED_BYTES checked), lane 0 runs IK (ports of compose, slerp,
  swing_twist, project_onto_limit, two-bone, FABRIK + 3×3 single-precision DLS refinement, look-at). Two-bone 3.6e-6, look-at 6e-7;
  FABRIK may take another equally good path on threshold frames (test checks reach within 1 mm, ≤ 10 % such frames). 500 chars
  ×3 chains: RTX +0.04 ms GPU; Intel +4 ms. Gotcha: a test loop variable named `run` hides the fixture's run<>().
- **Animation on the GPU AG3 as built (2026-11-26)** — design doc §6 "AG3 as built" (3 deviations). gfx.physics.gpu_xpbd
  `:settings`: `GpuQueryBatchDescription`, abstract `GpuWorldServices` (set_query_batch / wait_before_next_step / step_signal),
  `gpu_world_services(PhysicsWorld&)` (dynamic_cast via SteppedWorld::world_backend()); physics enums GPU_XPBD_MAXIMUM_BATCH 4096,
  GPU_XPBD_BATCH_HEADER/REQUEST/RESULT_BYTES 16/64/48, GPU_XPBD_BATCH_PAIRS_PER_REQUEST 8. Backend: `record_batch()` after
  record_triggers() in record_step() and alone in resting steps; query.comp modes 10–14 (BatchPush 8 words; load_request()
  merges the template + the request; region instance = region_instance + 1 + request, records m_batch_records + request,
  spheres after them); solver `reserve_query_regions()`; m_next_step_wait consumed by run_commands()/submit_part(). Request/result
  buffers must be CONCURRENT across queue families. Test: batch = backend single queries exactly (GJK normals not unit length:
  compare components). Avoided CMakeLists edits (VS Code's CMake Tools resets build/debug on them): new API in existing files.
- **Animation on the GPU AG4 as built (2026-11-26)** — design doc §6 "AG4 as built". `PoseCommandKind::ADAPT` (system
  `append_adaptive()`: 58 operands + 8 the resolver fills at ADAPT_FILLED 58: probe first, filter words as float bits, group,
  slot, has-results), shader `solve_adapt()` (apply() port) + `gather_adapt_probes()` after all lane-0 commands; `two_bone()` with
  arguments. Resolver: `adaptive_characters`, adaptive state buffer (70 floats/character), probe requests/results (8 per
  character, CONCURRENT), `probe_buffers()`, `connect_probes()`, `adapts_on_gpu()`/`procedural_output()` connection virtuals
  (defaults false/nullopt), JOB_WORDS 24 (outputs in words 16–23, read back in begin_update FIF frames later; PASS_TO_HOST
  barrier), push constants + adapt_state_buffer/probe_requests/probe_results, gfx_animation_vectors/word_vectors views.
  System: adaptive characters need no CPU pose while the connection adapts; run_probes() skips GPU-evaluated ones. New target
  **gfx::animation_gpu_physics** (source/animation/gpu_physics: `GpuGroundProbes` = set_query_batch + connect_probes,
  before_step(), results_ready()); test executable gfx_animation_gpu_physics_tests (GpuAdaptiveTest ×2: CPU reference vs GPU,
  240 frames, ≤ 1e-3 with ≤ 5 % of frames past 1e-5 — nearly straight legs' acos; outputs equal two frames later); the runtime
  import check excludes gpu_physics. Found while testing: CPU probes cast after moving characters are a frame ahead (test casts
  them before moving, as the GPU writes them); the NVIDIA world's cold pipeline creation takes ~40 s the first time.
- **Animation on the GPU AG5 as built (2026-11-26)** — design doc §6 "AG5 as built". GPU world **body feed**
  (`GpuWorldServices::set_body_feed`, `body_slot`; body_feed.comp mode 0 after patch_bodies, mode 1 after record_batch;
  entry 128 B: slot, flags TARGET 1/FORCES 2/ANGULAR 4/LINEAR 8/POSE 16, center, target/pose, force, torque, velocities;
  state 64 B; a feed disables resting steps; GPU kinematic bodies have centers at origins (effective_mass {} for
  non-dynamic)). Resolver `ragdoll_parts`, `feed_buffers()`, `register_ragdoll`/`release_ragdoll`/`set_ragdoll_simulated`/
  `set_ragdoll_blend`, block at job word 14 (RAGDOLL_HEADER_WORDS 11, PART_WORDS 6), entries filled 0xFF each frame;
  `PoseProgram::world` set by the system. Shader: `write_ragdoll_entry` (lanes per part) then lane 0 `read_ragdoll_pose`
  (scratch in model_rows). RagdollInstance `part_mass_properties`/`part_center_of_mass`/`activate_in_place`;
  RagdollBlendController `joint_weight`. Bridge `GpuRagdollFeed` (links gfx::animation_physics).
- **Animation on the GPU AG6 as built (2026-11-26)** — design doc §6 "AG6 as built". Shader `drive_muscles()` (compute()+apply()
  port, lane 0, scratch in model_rows field×32+part, ragdoll state buffer 8 floats per feed entry: previous model rotation + set;
  first entry: separated steps, fallen, standing height), report in job word 15. Resolver `set_ragdoll_muscles(GpuMuscleFrame)`,
  `ragdoll_report()`; block RAGDOLL_HEADER_WORDS 27, PART_WORDS 21; flags ACTIVE 4/RECOVER 8/MUSCLES 16. Bridge
  `GpuActiveRagdoll` (CPU strengths/hits). `ActiveRagdollController::torque()/force()` for the test.
- **Animation on the GPU AG7 as built (2026-11-27)** — design doc §6 "AG7 as built", PERFORMANCE.md §6.5. **GPU XPBD is the
  default** physics backend of the physics example, the sandbox, both animation example scenes and the launch inputs (CTest
  runs name theirs). Animation example `--animation gpu|cpu` (gpu by default with GPU XPBD; GFX_SANDBOX_GPU_ANIMATION when
  gfx::animation_gpu_physics is built): resolver + joints mesh (identity inverse binds) + GpuGroundProbes + GpuRagdollFeed +
  GpuActiveRagdoll per walker, hands as system two-bone chains (HAND_CHAINS), bones drawn by shaders/bones.comp into
  `SceneRenderer::add_instances()` (new: GPU-written instances, push instance_buffer/word). Frame: wait_step → update → the
  animation's own submission (animation timeline, waits results_ready) → before_step + begin_step → draw (a first version
  began the step after the frame's submission: no overlap, slower than the CPU path). **Fixed**: query batches now reserve
  their pairs (capacity × 8) with the step (`reserve_query_regions(regions, pairs)`; 200 walkers failed the step). CTest
  AnimationExample.StreetOnTheGpu; Street pinned to `--animation cpu`. Measured: CPU animation −65..−85 %, 200 walkers' frames
  −12 % median. architecture.md §11.6 (2 diagrams; 47 render in Mermaid 10.9.1 + 11.4.1).
- **Headless graphics example (2026-11-30; side session, step 5's last sample)** — `examples/headless/headless_example.cpp`
  (`gfx_headless_example`, links gfx::gfx only; shaders life.comp, picture.vert, picture.frag via gfx_add_shaders → module
  `headless.shaders`, bindless block declared in each shader, `readonly` in the fragment one). Game of Life on a 256 x 160
  torus, 5 generations a frame (odd: the last generation alternates buffers), 2 frames in flight: compute queue (two
  bindless storage buffers ping-ponged, `TrackedBuffer` + `transition()` = barrier on any state change or write, Uploader for
  frame 1) copies the last generation into `snapshot[slot]`, **release** compute→transfer, signals a compute timeline = N;
  transfer queue waits it (stage TRANSFER), **acquire**, copies into `readback[slot]` (HOST_READBACK, → HOST_READ), signals
  FrameTimeline N; FrameCommandPools per queue type; CPU checks frame N − 2 at begin_frame (exact cells) against a constexpr
  `advance()` (glider on a 6 x 6 torus static_asserted: 4 gens = shifted, 24 = back). Frame F + 1 on the graphics queue:
  acquire the last cells (released in frame F's compute buffer, compute→graphics), full-screen triangle into an R8G8B8A8
  image with dynamic rendering, colors as packed RGBA8 push constants via unpackUnorm4x8 (exact), copy → readback, every
  pixel checked; `--image` writes a P6 PPM. Release barriers: destination stages/access NONE; acquires: source NONE; the
  backend ignores the families when both queue types share one (Intel: one family, 1 queue — plain barriers, semaphores
  order; NVIDIA families graphics 0, compute 2, transfer 1). Options `--device`, `--frames` (16), `--validation`, `--image`;
  exit 77 when Vulkan, the device index or core features are missing (CTest SKIP_RETURN_CODE). CTest
  `HeadlessExample.Device{0,1}` (`--frames 16 --validation --image <build>/headless_device<N>.ppm`, label example,
  gfx_use_gpu_in_tests). Mutation-checked: no release barrier → VUID-vkQueueSubmit2-commandBuffer-03879 on NVIDIA, exit 1;
  CPU off by one generation → every frame and 89 991 pixels reported, exit 1. Both GPUs give byte-identical pictures.
  README Examples (first paragraph) + status line + layout; architecture.md **§3.5** (sequence diagram; 48 diagrams render
  in Mermaid 10.9.1 + 11.4.1), §1 diagram, CTest table; launch.json "gfx: Headless example" (input physicalDevice).
- **Asset manager AM0 as built (2026-11-30)** — docs/asset-manager-design.md "AM0 as built" (6 deviations). Target `gfx::assets`
  (source/assets, option `GFX_BUILD_ASSETS` ON (OFF while AM0 was built); core + profiler only, gfx_require_decoupled + import
  scan): `gfx.assets.enums` (AssetSubsystem "gfx::assets", AssetState with **LOAD_FAILED** (FAILED is a windows.h macro),
  RequestPriority, AssetErrorCode; constants incl. MAXIMUM_ASSET_SOURCE_ENTRIES 2^24), `.handles` (AssetGuid constexpr parse/`_guid`/
  hash/8-4-4-4-12 formatter; AssetHandle<T> = Handle<AssetTag<T>>; a module defining an asset type instantiates its handle
  explicitly — defect 13), `.errors` (AssetError value with static message; AssetManagerError), `.foundation` (BoundedQueue Vyukov
  MPMC, SpscRing, IndexStack intrusive MPSC with push_chain, ShardedCounter (thread shard thread_local in a .cpp), Task<T> eager
  coroutine), `.core` (:types AssetTypeId FNV-1a 64, AssetType concept {ASSET_TYPE_NAME, decode(DecodeInput) -> expected,
  placeholder()}, AssetTypeOperations; :source AssetSource locate/read/release, SourceLocation{type, version, size, position,
  **entry**}, MemoryAssetSource (entries numbered at add, injected failures/latency), AssetRedirects; :manager). **Deduplication =
  one atomic word per source entry** (requester locates through the source, then CAS on the entry word; eviction clears it):
  the first lock-free open-addressing key map never removed keys and filled up (found by the batched-request benchmark).
  manager.cpp: slot chunks of 4096 SoA (hot word gen 8|state 8|type 8|payload 32), refcount dead bit, pending IndexStack
  (pending flag per slot; reversed to request order), completion IndexStack from workers, owning-thread lists (5 priorities by
  deadline, unreferenced LRU, retired), reclamation after `reclamation_frames` pumps, payload chunks of 256 per type (free list
  reserved with each chunk), jobs on the application's JobScheduler (start/finish; `reserve(jobs_in_flight)` at construction) or
  inline. **Core changes**: `JobScheduler::reserve()` (virtual, no-op default) and ThreadJobScheduler's queue a ring (std::deque
  allocated every 128 jobs); profiler `ProfilerCategory::ASSETS` (9 bits). Tests gfx_assets_tests (33), gfx_assets_allocation_tests
  (0 allocations, inline and 4 threads), AssetsDecoupling, AssetBenchmark.Smoke; core JobSchedulerTest +1. Measured Release:
  resolve 1.68 ns (2.80 ns over 100k random), 16 threads p99 5.9 ns per batch, dedup request 59 ns, new batched 66.8 ns, pump
  with 100k live 2.0 µs; metadata 191.5 B per asset (target 128: AM10). Google Benchmark 1.9.5 (`gfx_require_google_benchmark()`,
  SHA-256 9631341c...a340). Separate build dirs build/assets-debug, build/assets-release (minimal options + FETCHCONTENT_SOURCE_DIR_*
  from build/debug/_deps; platform must stay ON: a defect test links it). Gotchas: `DoNotOptimize` on temporaries is deprecated in
  Google Benchmark 1.9 (-Werror); a benchmark loop that replaces kept references drifts away from its scenario (pump with 100k live
  measured 20k: check the counters).
- **Asset manager AM1 as built (2026-11-30)** — docs/asset-manager-design.md "AM1 as built" (6 deviations), docs/asset-formats.md
  (`.gfxpack`). Module `gfx.assets.storage` (in gfx::assets): `:codecs` (XXH3 via xxHash 0.8.3, zstd, LZ4 1.10; a zstd DCtx per
  thread), `:paths` (normalize_path into a buffer, ASCII case folded; PathProblem incl. **ROOTED** — ABSOLUTE is a windows.h macro),
  `:pack` (PackView validates once incl. path-index hashes — found by the fuzzer —, decode_chunk, deterministic PackWriter to file or
  memory), `:io` (IoBackend submit/poll/wait from one thread + positional read(); CompletionPortIoBackend, ThreadPoolIoBackend,
  FaultInjectingIoBackend (decisions by seed in submission order), MappedFile, AlignedBuffer, plan_reads), `:filesystem`
  (VirtualFilesystem: pack mounts read/mapped, unbuffered default; directory mounts path-only; priorities + mount points; immutable
  snapshots by atomic pointer, kept until destruction; entry numbers per (GUID, variant); ReadScratch), `:pack_source`
  (PackAssetSource: synchronous read on the decoding worker into per-thread buffers — the async IO stage is AM2's). Plain TUs
  `native_files` (Win32 overlapped + per-thread event, `\?\` long paths, IOCP, mappings; POSIX branch untested) and `codecs`.
  `gfx_require_lz4()`, `gfx_require_xxhash()` (**xxHash before LZ4 in link order**: LZ4's lib/ has an older xxhash.h). Tests: 17
  storage tests, gfx_assets_fuzz_tests (resealed mutations reach the structure checks; GFX_FUZZ_ITERATIONS), AssetBenchmark.IoSmoke;
  gfx_asset_io_benchmark (unbuffered; device best = sweep): 128 KiB QD 16/32 = 99.7 %, QD 8 = 78 % of 6.7 GB/s. Gotchas: heredocs
  collapse `\` in C++ strings (write such scripts with the Write tool); a transient GitHub download error during a configure
  (use FETCHCONTENT_SOURCE_DIR_* of another build dir).
- **Asset manager AM2 as built (2026-12-01)** — docs/asset-manager-design.md "AM2 as built" (7 deviations), docs/asset-formats.md
  (dependency sections, pack minor version 1). Foundation `:histogram` (LatencyHistogram: exact < 16 ns, 16 buckets per power of two,
  relaxed atomics; LatencySummary). Core `:gpu` (GpuSink: create_buffer/texture → GpuBufferHandle/GpuTextureHandle, allocate_staging
  (valid until submit), copy_to_buffer/texture, **submit() = previous fence + 1 when copies were recorded** (the manager relies on it),
  completed(), destroy deferred to the GPU's progress, begin_frame, statistics; GpuUploadContext (frame staging budget, first allocation
  always allowed, recorded()/refused()); UploadResult; NullGpuSink; SimulatedGpuSink (generations, staging regions per frame in flight,
  fence latency in frames, memory limit, fail_every_creation, misuses counted, keep_buffer_contents)), `:types` (concepts GpuAssetType
  {upload noexcept, release_gpu noexcept}, MeasuredAssetType {memory_bytes}; DecodeInput::dependencies; AssetTypeOptions cpu/gpu_budget;
  function-pointer aliases UploadFunction/ReleaseGpuFunction/MemoryBytesFunction), `:source` (AssetDependency + dependencies();
  asynchronous fetch: fetches_asynchronously, submit_fetches (writes tokens; a prefix accepted), wait_fetches, expand (worker),
  release_fetch, fetches_in_flight; MemoryAssetSource::set_asynchronous(latency, capacity) + dependencies at add()), `:residency`
  (ResidencyProvider, ResidencyGovernor: pressure NORMAL/HIGH above high_water/CRITICAL at budget, providers in order shrink the excess
  above high water; AssetManager is a provider). Enums: AssetErrorCode += DEPENDENCY_FAILED, DEPENDENCY_DEPTH, UPLOAD_FAILED;
  **UploadStatus {DONE, DEFERRED, FAILURE}** (FAILED is a windows.h macro — the macro check caught it again); AssetDependencyFlag,
  GpuBufferUsage, GpuTextureFlag, ResidencyPressure, MemoryTier, LatencyStage; PackSection += DEPENDENCIES 4, DEPENDENCY_RANGES 5;
  constants MAXIMUM_ASSET_DEPENDENCIES 64, MAXIMUM_DEPENDENCY_DEPTH 32, DEFAULT_STALL_THRESHOLD 100 µs, histogram buckets,
  RESIDENCY_HIGH_WATER 0.9. Manager (manager.cpp rewritten): lists 5 priorities + UNREFERENCED_PREFETCH + UNREFERENCED + DEPENDENCIES
  + UPLOAD + FENCE + RETIRED; **IO thread** (asynchronous sources, `io_thread` default true; else pump drives) batches of 64, waits
  250 µs while fetches are in flight, idle on atomic wait; decode jobs started by the IO thread with a **two-arrival handoff byte**
  (ticket stored before the completion is pushed); dependencies requested at load start (hard: its priority/deadline; soft: LOW at
  most) into DependencyBlocks of 4/16/64 handles that never move, held with the asset (internal_references, not leaks), released at
  retire or failure; depth propagated (raise_depth) → DEPENDENCY_DEPTH; levels dispatched in the same pump (rounds); budgets
  (AssetBudgets cpu/gpu bytes, io_bytes_per_frame, upload_bytes_per_frame, uploads_per_frame; per-type budgets): evict unreferenced
  (PREFETCH-only first, ≤ 1024 inspected) then wait, CRITICAL overcommits; pins = manager-held references; latencies per stage/priority/
  type (u32 µs timestamps); stall detector (INFORMATION log; measure_requests); destructor stops IO (CANCELLED, not logged), finishes
  jobs, release_gpu through the sink. Storage: PackView::dependencies(); VirtualFilesystem stored_range/stored_uncompressed/verify/
  expand/dependencies/io; **PackAssetSource asynchronous by default** (PackAssetSourceDescription: fetch_capacity, merge_gap,
  maximum_merged_read): reads merged by plan_reads into pooled power-of-two staging buffers, uncompressed entries handed over in place,
  mapped packs complete at once; one async source per IO backend. Tests pipeline_test.cpp (19), residency_test.cpp (8), whole-pipeline
  allocation test (0 in 300 frames); AM0 shutdown test read delay 50 µs → 2 ms (Debug pump outlasted 64 reads), AM1 fault test reads
  unmerged (`merge_gap = 0`), AM0 stress test paced (a frame every 32 requests). Measured Release: pipeline pump at 100k live 15.2 µs, inline pump 5.9 µs, new batched request 100 ns,
  histogram record 7.1 ns, **metadata 253.5 B per asset** (AM10). Gotchas: MinGW `sleep_for` under 1 ms returns at once (Sleep(0)) —
  pace test frames by spinning on steady_clock or waiting on state; `statistics().in_flight` changes only in pump() (do not wait on it
  between pumps); a 2 ms sleep measured 1.68 ms; GNU sed -i turned manager.cpp CRLF → LF (restore with Python).
- **Asset manager AM3 as built (2026-12-01)** — docs/asset-manager-design.md "AM3 as built" (4 deviations). Target
  **`gfx::assets_graphics`** (source/assets/graphics: graphics.cppm = module `gfx.assets.graphics` exporting gfx.assets +
  gfx.interface, graphics_gpu_sink.cpp; option `GFX_BUILD_ASSETS_GRAPHICS` (dependent on assets + Vulkan); gfx_require_decoupled;
  import scan AssetsDecoupling.GraphicsBridgeImportsOnlyGraphicsAndAssets, runtime scan `-DEXCLUDE=graphics`). **GraphicsGpuSink**
  (GraphicsGpuSinkDescription{device, queue_type TRANSFER, staging_bytes_per_frame 16 MiB, frames_in_flight 2, maximum_objects,
  debug_name}): objects CONCURRENT, TRANSFER_SOURCE|DESTINATION (+ SAMPLED textures), bindless (storage buffers, texture views);
  staging = one HOST_UPLOAD buffer, region per frame reused when its fence passed; recorder `std::optional<Recorder<TRANSFER>>` over
  the region pool's command buffers; whole-texture transitions around a submission (UNDEFINED/SHADER_SAMPLED_READ → TRANSFER_DST →
  SHADER_SAMPLED_READ); timeline signals previous + 1; failed submit → CPU signal + log; destroy held until fence; buffer()/image()/
  view(); **uploads_wait(stages)** for the application's submissions. Runtime: `GpuUploadContext::largest_staging()` (a copy larger
  than a frame's staging never succeeds — split). Tests gfx_assets_graphics_tests (17 = 4 × 2 GPUs × {TRANSFER, GRAPHICS} + 1),
  readbacks wait on uploads_wait(); mutation-checked (no final transition → layout validation error). Not built: sparse commits
  (AM6), GPU timestamps (AM10).
- **Asset manager AM4.1 as built (2026-12-01)** — docs/asset-manager-design.md "AM4.1 as built" (4 deviations; AM4 split in four
  committed steps: 4.1 import core, 4.2 textures/KTX2/encoders, 4.3 derived-data cache/.meta/cooker/gfx_add_assets, 4.4 license
  audit/SBOM). Target **`gfx::asset_import`** (source/assets/import, option GFX_BUILD_ASSET_IMPORT, tools only; private stb_image,
  glslang, SPIRV-Cross, nlohmann in plain TUs: stb_image_codec (STB_IMAGE_STATIC), shader_compiler, json_canonical), module
  `gfx.assets.import` (:context ImportError/Diagnostics/ImportLimits/ByteSource/FileSource/ImportContext, :imported
  ImportedTexture/Shader/Blob + settings, :importer ImporterInformation/Importer<I,S>/probe_by_information/path_extension,
  :registry ImporterRegistry (pin, CERTAIN then POSSIBLE, NOT_THIS_FORMAT/UNSUPPORTED → next, kind_of, with_builtins),
  :adapters texture.stb_image / shader.glslang / blob.json / blob.binary, :cook cook_blob/cook_shader). Runtime module
  `gfx.assets.types` (BlobAsset, ShaderAsset + write_blob/write_shader/blob_schema; formats in asset-formats.md). Enums incl.
  **TextureFormat (IS_SPARSE: Vulkan numbers)**; **GpuTextureDescription::format is TextureFormat**, the bridge maps by name
  (from_string<Format>(to_string(format))); texture_format_block()/texture_level_bytes(). Tests gfx_asset_import_tests (10: conformance
  harness, hand-written PNG/TGA/BMP/HDR, shaders with includes/HLSL/errors, canonical JSON, registry, damaged cooked formats, manager
  loads). Gotchas: SPIRV-Cross resource.name is a buffer block's TYPE name (use spvc_compiler_get_name(id)); bash heredocs turn
  '\0' (backslash zero) into a NUL byte (write scripts with the Write tool); glslang include texts must stay at stable addresses (std::deque).
  **Found: §6 defect 18** (GCC 16 jump threading broke stb_image's HDR rows in Release → `-fno-thread-jumps` on the codec).
- **Asset manager AM4.2 as built (2026-12-01)** — docs/asset-manager-design.md "AM4.2 as built" (5 deviations: no ASTC/Basis
  encoding; libktx built by gfx as a KTX2 subset, KTX1 refused; libktx in the runtime gfx::assets; OpenEXR moved to AM4.3;
  normal maps renormalized for RGBA8/RGBA32F only), docs/asset-formats.md "Cooked textures". Runtime **`TextureAsset`**
  (gfx.assets.types `:texture`; KTX2 via plain TU types/ktx_codec.cpp: open (own range checks first) / load / close / write;
  upload in bands of block rows ≤ largest_staging(), resumable; layers × faces = array layers; `write_texture()`). Import:
  **texture.directxtex** (DDS/TGA/HDR via plain TU import/directxtex_codec.cpp; DXGI ↔ Vulkan table; Convert/GenerateMipMaps
  with **TEX_FILTER_FORCE_NON_WIC** — without it Convert picks WIC and fails without COM), **texture.ktx**, texture_cook.cpp
  (`cooked_texture_format`, `process_texture`, `cook_texture`, `decode_texture_blocks`; bands on for_each_range).
  `gfx_require_ktx()` (KTX-Software v4.4.0 archive 212 MB, SHA-256 3585d76e…0612; version.h written by CMake;
  KTX_FEATURE_WRITE on texture2/writer2 only — texture1.c keeps writer stubs, miniz_wrapper.cpp compiles miniz itself),
  `gfx_require_directxtex()` (may2026 SHA-256 204ae68a…651f + DirectXMath jun2026 cb460026…8474; DirectXTex.h includes
  windows.h: plain TUs only). Facts: DirectXTex box filter needs power-of-two sizes; BC1 alpha is one bit; BC6H loses up to
  10 % on two-channel gradients; libktx trusts file ranges (crash found by the damaged-file test, now checked by gfx).
  Tests: import + 11, graphics + 4 (KtxTexturesAreUploadedByteForByte, mutation-checked).
- **Asset manager AM4.3 as built (2026-12-01)** — docs/asset-manager-design.md "AM4.3 as built" (6 deviations: no embedded
  packs (no memory mount); variants = other source or dropped top levels; no redirects on deletion; sources cooked one after
  another; cache keys name every importer of the kind; OpenEXR first part RGBA/Y only), docs/asset-formats.md "Sidecars",
  "Derived-data cache entries". **texture.openexr** (plain TU import/openexr_codec.cpp: Imf::InputFile over an in-memory
  IStream, Slice::Make with fill values; Header::setMaxImageSize once; `Imf::isDeepData`), `gfx_require_openexr()` (OpenEXR
  3.4.19 SHA-256 edcab6ca…0754, Imath 3.2.2 b4275d83…e462 declared first as FetchContent name `Imath`; OPENEXR_FORCE_INTERNAL_*
  ON: vendored libdeflate 1.25 + OpenJPH 0.31). Partitions `:meta` (AssetMeta, parse_meta via `gfx_flatten_json()` leaves
  "a/b/0/c" in json_canonical.cpp, format_meta, generate_asset_guid, settings_text), `:cache` (DerivedDataCache, temp file +
  rename, `.gddc` entries with dependency hashes), `:cooker` (AssetCooker, write_asset_pack); `ImporterRegistry::fingerprint()`.
  Tool **gfx_asset_cooker**, **`gfx_add_assets()`** (cmake/GfxAssets.cmake; default cache `<build>/gfx_derived_data`).
  Corpus tests/assets/cook_corpus (GLSL includes need `GL_GOOGLE_include_directive` — the build-time cook caught it).
  Tests: import + 7 (EXR 6 layouts, sidecars, cache, cooker ×4 incl. the build-time pack), CTest AssetCooker.Tool… ; test
  helper tests/assets/exr_writer.cpp (plain TU over OpenEXR's writers; `half` shadows Imath's global typedef).
- **Asset manager AM4.4 as built (2026-12-01)** — docs/asset-manager-design.md "AM4.4 as built" (3 deviations: hand-kept
  manifest, no source scanning; AccessKit's crates one package; git fetches pinned by tag). **cmake/third_party.json** (42
  components: name, version, SPDX expression, copyright, kind library/tool/test/font/runtime, used_by, downloads {fetch,
  download, sha256}; regenerate after dependency changes — scratchpad am44_manifest.py read the FetchContent declarations),
  **cmake/scripts/GfxCheckLicenses.cmake** (recursive-descent SPDX evaluation in CMake functions; allow-list; cross-checks
  FetchContent ↔ manifest, notices, importers' `.license`; `-DEXPECTED_PROBLEMS=a|b` for its own test — `\;` in a -D kept the
  list one element), **cmake/GfxThirdParty.cmake** (target `gfx_sbom` ALL → `<build>/gfx.spdx.json` via GfxWriteSbom.cmake;
  `set(x "a" "b")` makes a `;` list — use string(CONCAT)), GfxCheckSbom.cmake; tests/licenses (3 CTests). Found: the RenderDoc
  header had no URL_HASH (pinned). **Every dependency change must update the manifest** (the audit fails otherwise).
- **Asset manager AM5.1 as built (2026-12-02)** — docs/asset-manager-design.md "AM5.1 as built" (5 deviations: nodes imported not
  cooked; no assimp/ufbx scene adapters (no swap test); strips/fans/lines/points skipped, no morph targets, first joints set
  only; scene variants skipped; contents blob without dependencies), docs/asset-formats.md "Cooked meshes", "Cooked
  materials", "Cooked scenes". AM5 split: 5.1 meshes/materials/glTF, 5.2 audio, 5.3 physics data + `.gfxanim`/`.uiatlas`
  types, 5.4 hot reload. Runtime `gfx.assets.types :mesh`: **MeshAsset** (`GMSH`: 64-byte header, submeshes, meshopt vertex
  + index streams; attributes MeshAttribute bits, interleaved, POSITION f32×3, NORMAL oct snorm16, TANGENT oct + sign,
  UV0/UV1 half, COLOR unorm8, SKIN u16×4 + unorm8×4 = 255; 2- or 4-byte GPU indices; dependencies = material slots; GPU
  asset: vertex + index buffers in parts), **MaterialAsset** (`GMAT` 128 B, five texture slots naming dependencies),
  write_mesh/write_material; **`AssetManager::handle_as<Type>(untyped)`**. Import: **scene.cgltf** (`SceneImporter`; GLB/.gltf,
  FileSource callbacks, data URIs, sparse, Draco via plain TU scene_codec.cpp, EXT_meshopt_compression into reader storage),
  **cook_scene()** (keys texture/<image>/<COLOR|NORMAL|DATA>, material/<i>, material/default, mesh/<i>; meshopt remap,
  vertex cache + overdraw + fetch order), cooker: parts under **`derive_asset_guid(guid, key)`** (XXH3-128 of "guid|key",
  version 8) with pack dependencies, contents BlobAsset schema "gfx.scene.contents" under the sidecar's GUID; sidecar
  `scene.scale`. `gfx_require_meshoptimizer()` (v1.1.1 SHA-256 30cd4d28…a083, static from src/*.cpp, runtime + cooker),
  `gfx_require_draco()` (1.5.9 SHA-256 5b84e0e2…7148, target draco::draco — `draco_static` on MinGW —, cooker only).
  **Found**: cgltf frees `buffer_view.data` (meshopt-decoded views pointed at our storage → heap corruption: cleared before
  cgltf_free); meshoptimizer **asserts** its decoders' preconditions (index count % 3, index size 2/4, vertex stride % 4 ≤ 256,
  filter strides) — wrappers check them first; its **index codec rotates triangles' corners** (winding kept): compare
  triangles. Conformance harness moved to tests/assets/import_conformance.hpp (`gfx::tests::check_conformance`, templates,
  include after gtest + imports); tests/assets/scene_test.cpp (GltfBuilder: GLB/data URI/external files), scene_writers.cpp
  plain TU (Draco encoder, meshopt encoders); graphics test CookedMeshesAreUploadedByteForByte (mutation-checked).
- **Asset manager AM5.2 as built (2026-12-02)** — docs/asset-manager-design.md "AM5.2 as built" (6 deviations: streams decode
  the sound's bytes in memory, no page fetching while playing; no seeking while playing; the cooker encodes Opus only, libvorbis
  test-only; Opus without SSE4.1/AVX2 paths; tags: no ID3, FLAC without length refused; Opus/Vorbis loop repeats within
  quantization (36.5 dB)), docs/asset-formats.md "Cooked sounds" (`GAUD` 48-byte header + PCM16 or a whole Ogg stream) and the
  sidecar's `audio` object. Runtime `gfx.assets.types` **`:audio`** (AudioAsset {codec, channels, sample_rate, frames, loop_start,
  loop_end, data}, AudioDecoder (pimpl Native over the C decoder), decode_audio, write_audio, audio_stream_comments; plain TU
  types/audio_codec.cpp: opusfile op_open_memory (one link only) + stb_vorbis (STB_VORBIS_HEADER_ONLY; implementation compiled
  once by gfx::stb_vorbis); reads ending before the declared length = damaged) and **`:audio_stream`** (AudioStreamer: one
  std::thread, busy flag under its mutex so a closing stream waits; AudioStream::State ring of ≥ 250 ms, SPSC atomics
  written/taken, producer state PLAYING/ENDED/DECODE_FAILED set with release before the consumer reads `written`; `take()` +
  `read()`/`pull()` counting one underrun a pull; AudioStreamConsumer::consume(span, format) noexcept). Import: AudioImporter =
  Importer<ImportedAudio, AudioImportSettings{downmix}>; audio.dr_libs (plain TU import/dr_libs_codec.cpp, callbacks begin/deliver/
  loop/comment/keep_going: samples handed over in 64k-frame chunks), audio.stb_vorbis / audio.opus (OggAudioImporter over the
  runtime's C decoder via `#include "../types/audio_codec.hpp"`; probe = the first Ogg packet's signature only), loop points from
  LOOPSTART + LOOPEND/LOOPLENGTH; `ImportLimits::maximum_audio_frames`; **cook_audio()** + **resample_audio()** (import/audio_cook.cpp;
  polyphase table ≤ 4096 phases) + plain TU import/opus_encode.cpp (opus_multistream_surround_encoder_create family 0/1, OpusHead/
  OpusTags, serial 0x47465801, granule = min((k+1)×960, frames + lookahead)); cooker AUDIO kind; packs store Opus/Vorbis sounds
  uncompressed. CMake: gfx_require_ogg (own config_types.h), gfx_require_opus (its CMake; `_gfx_exclude_from_modules(opus)` — its
  directory-wide C warning flags reached a synthesized std module), gfx_require_opusfile (own sources, empty config.h),
  gfx_require_stb_vorbis, gfx_require_dr_libs (3 headers from their release-tag commits), gfx_require_vorbis (tests);
  `file(CONFIGURE)` takes ONE content string (string(CONCAT) first). Pins in the manifest (50 components). Tests
  tests/assets/audio_test.cpp (WAV/FLAC/MP3 writers byte by byte — FLAC verbatim frames with CRC-8/16 —, audio_writers.cpp plain TU
  libvorbis encoder), allocation test PlayingStreamsAllocateNothing. Facts: dr_wav's 8-bit conversion is x/127.5 − 1; 5.1 Vorbis
  order puts LFE sixth; Opus re-decoding a loop after a seek differs from continuous decoding (~36 dB).
- **Asset manager AM5.3 as built (2026-12-02)** — docs/asset-manager-design.md "AM5.3 as built" (5 deviations: no cell
  activation into a world (AM8); hulls stored as points, built at load; physics importers TetGen + scene collision only;
  precooked files checked by magic/size at cook time; old loaders stay until AM9, bridges have no options, gfx::assets_ui reaches
  graphics through gfx::ui), docs/asset-formats.md "Cooked physics data" (`GPHY`: 16-byte header, 48-byte nodes + arrays,
  children = pose + node) and "Precooked files". Runtime `gfx.assets.types :physics_data` (PhysicsShapeData recursive with
  PhysicsShapeChild, operator== defaulted out of class in the .cpp; write/read_physics_shape, physics_shape_problem). Bridges
  (source/assets/{physics,animation,ui}, built `if(TARGET gfx_physics_components / gfx_animation / gfx_ui)`, each
  gfx_require_decoupled): **gfx::assets_physics** `PhysicsAsset {shape, volume}` (make_physics_shape/make_tetrahedral_mesh;
  static_asserts PhysicsShapeKind = physics::ShapeKind), **gfx::assets_animation** `AnimationAsset {blob}` (view(), add_to(library)),
  **gfx::assets_ui** `UiAtlasAsset {atlas}` (parse with CHECKSUMS, then FontAtlas::load(vector&&, STRUCTURE); exports gfx.ui.enums/
  handles/atlas_format/text). Type names and magics as constants in gfx.assets.enums (ANIMATION_FILE_MAGIC, UI_ATLAS_FILE_MAGIC
  checked against the libraries' by static_assert). Import: `ImportKind::PRECOOKED`, ImportedPhysics/PhysicsImportSettings{scale},
  ImportedPrecooked{type_name, bytes}, PhysicsImporter/PrecookedImporter, registry add/import_physics/import_precooked;
  import/data_importers.cpp: physics.tetgen (.ele via FileSource, stem from u8 path), precooked.gfx, `precooked_type_name()`;
  `SceneCookSettings::collision` → parts `collision/<mesh>` (type AssetTypeId::from_name(PHYSICS_ASSET_TYPE_NAME)); AssetMeta
  `physics` + `scene_collision`; cooker kinds PHYSICS/PRECOOKED (type from the source's magic). Runtime import scan EXCLUDE
  `graphics;physics;animation;ui`. Tests **gfx_assets_bridge_tests** (tests/assets/bridge_test_support.hpp: cook_into_pack,
  write_sidecar, PackManager; physics/animation/ui_bridge_test.cpp; UI atlas `bridge_latin` via gfx_add_ui_atlas OUTPUT_VARIABLE →
  GFX_TEST_UI_ATLAS); launch.json entry.
- **Asset manager AM5.4 as built (2026-12-05)** — docs/asset-manager-design.md "AM5.4 as built" (7 deviations: patches are
  packs (needs the manager's VirtualFilesystem); native notifications on Windows only (scans elsewhere); a reference that failed
  before its source existed is the application's to reload (`reload(handle)`), and that slot then has no entry word; deleted
  sources change nothing; sources cook one after another; metadata per asset kept at 253.5 B (`retired_frame` folded into
  `ready_frame`); `reload()` in every configuration). **AssetManager::reload(handle)/reload(guid, variant)**: a hidden "shadow"
  slot (`SlotOwned::shadow`, `reload_link` both ways, no entry word, one internal reference; the asset +1 reference/internal
  reference) loads through the normal pipeline; `finish_reload()` in publish() swaps payload/memory/GPU part/dependencies/
  location into the asset with one release store of its hot word (old ones leave with the shadow, retired); failure keeps the old
  version; `reload_wanted` runs another after; LOAD_FAILED assets reload; `reloads()` = last pump's `AssetReload` events (cleared
  at pump start); `AssetInformation::version/reloading`, statistics reloads_started/reloads/reload_failures/reloading.
  `gfx.assets.import` partitions **`:watcher`** (`FileWatcher`: ReadDirectoryChangesW through plain TU `directory_watch.cpp`
  behind std-free `directory_watch.hpp` (enum PollResult REPORTED/CHANGES_LOST/WATCH_BROKEN — OVERFLOW/FAILED are macros), or
  scans every scan_interval; settle 100 ms; `watched_path()`) and **`:hot_reload`** (`AssetHotReloader`: dependents map file key
  (absolute, normalized, lower-cased on Windows) → sources from each cook's `CookedAsset::files` + source + sidecar; new files
  with a sidecar in source directories; cook thread (or in poll()); `Seen` = XXH3-64 of cooked bytes + type + version; cumulative
  `patch_NNNNNN.gfxpack` mounted at priority 1 000 000, previous unmounted; manager->reload() per changed/added key).
  Tests reload_test.cpp (gfx_assets_tests, 6; waits by time: an asynchronous source's loads take its latency) and
  hot_reload_test.cpp (gfx_asset_import_tests, 6; mutation-checked). Gotcha: files written by the Write tool are LF (git
  normalizes; convert to CRLF for the working tree's convention).
- **Asset manager AM6.1 as built (2026-12-05)** — docs/asset-manager-design.md "AM6.1 as built" (7 deviations), docs/asset-formats.md
  "Virtual textures". AM6 split: **6.1** format, tiled cooking, validator, KTX2 export; **6.2** provider (page table, pool, LRU,
  feedback, scoring, bias, fallback chain, metrics, ResidencyProvider); **6.3** GLSL include, feedback readback, GPU sampling on both
  GPUs, sparse pool measured. Runtime `gfx.assets.types :virtual_texture` (types/virtual_texture.cppm/.cpp): a virtual texture = two
  `.gfxpack` entries — head `VirtualTextureAsset` (`GVTX`: 64-byte header, 16-byte layer and level records, directory of 16 bytes per
  tile per layer {offset, stored, low 32 bits of XXH3}) under the sidecar's GUID, and the tile data (type `VirtualTextureTiles`,
  `derive_asset_guid(guid, "virtual_texture/tiles")`, packs store it NONE, read by ranges via `VirtualFilesystem::stored_range()`; no
  pack dependency). Tiles 64–256 core + 4 border (CLAMP edge repeat / WRAP opposite edge), levels down to the first single-tile level
  (tail), 1–4 layers each its own TextureFormat (1×1 or 4×4 blocks), compressed alone (stored when not shrinking). `VirtualTextureView::
  parse` (whole head once), `read_virtual_tile` (no allocation), `validate_virtual_texture` (seams block by block; WRAP across edges when
  whole tiles), `export_virtual_texture` (TextureAsset → KTX2), `virtual_texture_levels`, constexpr `hilbert_index`, VirtualTileReader/
  MemoryTileReader. Cook side `gfx.assets.import :virtual_texture` (import/virtual_texture.cppm, virtual_texture_cook.cpp):
  `TiledImageSource` (width, height, format — R8/R8G8/RGBA8 UNORM or sRGB, 16-bit UNORM, 16/32-bit float of 1/2/4 channels — and
  `read_rows()`), `ImportedTextureSource` (first image, BC decoded), `VirtualTileWriter`/`MemoryTileWriter` (keep or count),
  `cook_virtual_texture(layers, settings, data key, writer, scheduler, statistics)`: level-0 rows read VIRTUAL_TEXTURE_SOURCE_ROWS (32)
  at a time, lower levels' rows made as soon as their two rows exist (2×2 box, odd edges clamped, sRGB linear via a 256-entry table and
  back via 255 thresholds — level 0 exact —, normals of 3+ channels renormalized), each level keeps only the rows its next tile row and
  the level below need (+ WRAP head of tile + border rows, tile row 0 cut last) → memory ∝ width; tiles quantized to the source format,
  encoded by process_texture (generate_mipmaps off) or kept, compressed, one job per tile (for_each_range), held until their band of
  8 tile rows is cut, written in 8×8 Hilbert groups (`VIRTUAL_TEXTURE_ORDER_GROUP`; a group's curve ends beside the next's start).
  `std::float16_t` works under `import std` (GCC 16). Sidecar `virtual_texture` (VirtualTextureMeta {settings, layers}: tile_size,
  address, compression, compression_level, up to 3 more layers {source, encoding, content, quality}, imported LINEAR unless COLOR; `{}`
  written for defaults; in settings_text); cooker → head + tile data (extra layers read through the FileSource = cache dependencies and
  hot-reload files; variants skipped with a warning; cache entry `GVTC` + head size + head + data). Enums `VirtualTextureAddress`;
  constants VIRTUAL_TEXTURE_* incl. COMPRESSION_LEVEL 9. Tests `VirtualTextureTest` (8, gfx_asset_import_tests; reference comparison
  of every texel, BC7+BC5 the same bytes on 1 and 8 threads, wrap, damage, 1024 × 8192 memory bound, refusals, sidecar → cooker →
  mapped pack → AssetManager → validated from the mapped range; mutation-checked: WRAP rows clamped, tile data compressed in packs).
  Gotcha: GNU sed -i rewrote the new test file as LF (restored to CRLF with Python).
- **Asset manager AM6.2 as built (2026-12-05)** — docs/asset-manager-design.md "AM6.2 as built" (7 deviations), docs/asset-formats.md
  "Virtual-texture page tables". Module `gfx.assets.virtual_texture` (source/assets/virtual_texture/provider.cppm/.cpp, in
  gfx::assets): **`VirtualTextureProvider`** (ResidencyProvider; description {filesystem, sink, scheduler, pools, maximum_textures,
  page_table_entries, frames_in_flight → copies, loads_in_flight/per_frame, upload/page-table bytes per frame, feedback/request
  capacity, demand_decay, prefetch}); pools = one texture array per layer, slots of core + 2 × border; add_texture(view) (head stays
  the caller's; tile data must be stored uncompressed in a mounted pack) / remove_texture / information / state (VirtualTextureState
  LOADING/READY/**TAIL_FAILED** — FAILED is a windows.h macro) / submit_feedback / **update(frame)** / current_page_table / page_table(copy)
  / page_table_words (CPU mirror) / page / pool_texture / mip_bias / statistics. **Page table = storage buffer of u32 words**:
  header 16 words ([0] maximum textures, [1] pools, [2] 16, [3] texture records, [4] entries, [5] mip bias, [6] copies), 8 pool records
  × 8 words, texture records × 32 words (word 8 + level = that level's entry word), entries (one per tile per level, directory order);
  entry = VALID bit 31 | level << 24 | slot (24 bits); feedback = texture | level << 16, x | y << 16. **One copy per frame in flight**:
  update n writes copy n % copies (required runs — records, fills, tails, eviction remaps, bias — always; new tiles within the
  page-table budget; runs merged within 16 words; values from the mirror at write time). Residency invariant: a non-tail tile resident
  only while its parent is; tails pinned; fallback = finest resident ancestor via constexpr **`virtual_tile_ancestor()`** (x >> (m − l)
  clamped to level m's tiles: halving rounds down); LRU list of **leaves** per pool, eviction only past `VIRTUAL_TEXTURE_PROTECTED_FRAMES`
  4; evicted slots, texture indices and entry ranges quarantined until every copy was written after the change (one update more than
  needed: a mutation releasing one update early stays safe); READY when the tail is in every copy. Loads: tails first, then requests by
  demand × level × age (≤ loads_per_frame, coarse first), prefetch of neighbors/children only into free slots beyond the reserve (min(
  loads_per_frame, capacity/8)); jobs with a two-arrival handoff (or inline); positional reads (mapped copy or aligned AlignedBuffer);
  retries after 30 updates, given up after 3 (tail → TAIL_FAILED, its requests dropped). shrink(): evict past protection, pool limit =
  resident, bias + 1 once per update; relax after 120 quiet updates (bias − 1, limit + capacity/8). **GpuSink::submitted()**, begin_frame
  idempotent per frame (all sinks), AssetManager expects submitted() + 1 (shared sinks); SimulatedGpuSink keep_texture_contents +
  contents(texture). Tests virtual_texture_provider_test.cpp (9, in gfx_assets_tests; helper check_copies() verifies every entry of every
  copy against the slot's bytes, sampled every 17th byte in loops) + allocation test (0 allocations, inline and on jobs: spin 300 µs
  between updates — MinGW sleeps round up to 15.6 ms); test support `TestVirtualTexture`, `virtual_tile_byte()`,
  `make_test_virtual_texture()`, `write_virtual_texture_pack()`. Found by the tests: prefetched-and-requested tiles evicted at once by
  the reserve; prefetches taking the reserve; TAIL_FAILED requests lingering. Gotcha: unpaced update loops outrun real file reads
  (a threaded test's first tails took 35 updates): bound threaded expectations by time, not update counts. The Bash tool turned `\\n`
  in heredoc Python into real newlines again (use the Write tool for scripts).
- **Asset manager AM6.3 as built (2026-12-05)** — docs/asset-manager-design.md "AM6.3 as built" (6 deviations), docs/asset-formats.md
  "Virtual-texture feedback buffers", "The GLSL include". **`gfx/assets/virtual_texture.glsl`** (source/assets/virtual_texture/shaders/
  include; cache variable `GFX_ASSETS_SHADER_INCLUDE_DIRECTORY`; `#include "gfx/assets/virtual_texture.glsl"` with quotes — angle
  brackets are not found by gfx_add_shaders): bindless aliases (binding 0 `texture2DArray` pools, 2 samplers, 3 page table readonly +
  feedback buffers), `#define`s of the constants (test TheIncludeDefinesTheLibrarysConstants parses them), `gfx_virtual_texture_locate()`
  / `_locate_texel()` → `GfxVirtualTile` {valid, texture, level, tile, mapped_level, pool, layer, corner, local, atlas},
  `_sample_tile()` (textureLod level 0), `_fetch()`, `_lod(dFdx, dFdy)` + bias (header word 5), `_sample()` trilinear (two lookups,
  `out` wanted = finer tile), `_feedback(feedback_buffer, tile)` (atomic append, written below capacity), `_feedback_turn(pixel, frame,
  period)`. Sampler: linear, CLAMP_TO_EDGE, no mips. **Pool records 16 words** (`VIRTUAL_TEXTURE_POOL_RECORD_WORDS` 16, words 8–11 =
  each layer's shader index, `VIRTUAL_TEXTURE_POOL_RECORD_IMAGES_WORD` 8) from new virtual **`GpuSink::shader_index(texture)`** (default
  0; GraphicsGpuSink: view's bindless sampled index; SimulatedGpuSink: slot + 1). **`GpuTextureFlag::ARRAY`** (1 << 3; graphics sink
  views one-layer textures as 2D arrays; provider pools set it). gfx.assets.graphics **`VirtualTextureFeedbackReadback`**
  (graphics/virtual_texture_feedback.cpp; per frame in flight a device-local CONCURRENT storage buffer + HOST_READBACK copy; header
  `VIRTUAL_TEXTURE_FEEDBACK_HEADER_WORDS` 4 = appended, capacity, 2 reserved; templates record_reset/record_readback(Recorder<Q>&,
  frame); entries(frame) in place, appended(frame)). Tests: new executable **gfx_virtual_texture_gpu_tests** (tests/assets/
  virtual_texture_gpu_test.cpp + shaders/virtual_texture_probe.comp via gfx_add_shaders module gfx.tests.virtual_texture_shaders;
  links gfx::assets_graphics + gfx::asset_import; modes 0 exact texelFetch, 1 bilinear, 2 pixel grid + feedback, 3 trilinear):
  exact reads vs CPU from provider.page() + virtual_tile_byte(); cooked noise textures (CLAMP 300 × 200, WRAP 512 × 256) vs CPU
  bilinear of export_virtual_texture() levels (max error 0.47/255 Intel, 0.94/255 RTX), tails-only fallback too; feedback loop
  (every pixel at level 0 after 4 updates), bias → level 1, small readback 3072 appended / 100 held; sparse measurement (pages a
  136-texel slot touches: 4 RGBA8, 2.25 BC7 → 3.5–8× bytes; bind 16–18 µs/page Intel, 115–120 µs NVIDIA) → **atlas pools kept**.
  Mutation-checked (scratchpad am63_mutations.py): border, fallback halving, WRAP, bias, ARRAY flag caught; the capacity check is
  not observable (robust access drops writes past the buffer). Findings: **Intel reports compressed sparse granularity in blocks**
  (64 × 64 BC7 blocks = 64 KiB; NVIDIA texels) — SparseImageRequirements passes it through (backend follow-up); a 2D view sampled as
  `texture2DArray` through bindless draws no validation message (check the view type directly); `buffer` is a GLSL keyword (again).
- **Asset manager AM7.1 as built (2026-12-06)** — docs/asset-manager-design.md "AM7.1 as built" (7 deviations), docs/asset-formats.md
  "Virtualized geometry". AM7 split: **7.1** format/cooker/CPU cuts/validator/export/scenes; **7.2** GeometryPageProvider (pool,
  residency bitset, requests, retries, quarantine, eviction); **7.3** traversal include + GLSL from the C++ records, GPU cut tests,
  DGF evaluation, benchmarks in PERFORMANCE.md. Runtime `gfx.assets.types :geometry` (types/geometry.cppm/.cpp): two pack entries —
  head `GeometryAsset` (`GGEO`: 128-byte header, 16-byte section table, sections 256-aligned MESHES 64 B / NODES (16-byte frame
  {origin, scale} + width × 16-byte children: x|y<<16, z|r<<16 (16-bit quantized sphere), error code u16 | count<<16 | kind<<24,
  index; GROUP children hold one group) / GROUPS 32 B (sphere + error of the simplified version, +inf terminal; counts u8 | level u8
  << 8 | mesh u16 << 16) / CLUSTERS 32 B (sphere, refined group or GEOMETRY_NO_GROUP, group, triangles u16, vertices u16) / PAGES
  48 B / PAGE_DEPENDENCIES / ROOT_PAGES (root pages' stored bytes: a coarse mesh in one read); material slots = dependencies) and
  page data (type `GeometryPages`, `derive_asset_guid(guid, "geometry/<mesh>/pages")` in scenes, GEOMETRY_PAGES_KEY alone; pages,
  then a footer = head copy, then a 24-byte trailer `GGEF`); packs store it uncompressed. **Rule**: group coarse enough =
  `geometry_lod_ok()` (e × lod_scale ≤ max(|cam − c| − r, near)) || page not resident; cluster drawn iff its group is not and its
  refined group (if any) is; spheres/errors monotonic (margins 2^-12 / 2^-10), a page depends on the pages of the groups made from
  its groups (coarser, smaller numbers) → any view × any residency closed under dependencies is watertight. Positions on a grid
  (`position_bits` 18, `geometry_position()` fma once); errors on a 16-bit log scale (2^(c/256 − 128), rounded up a step more);
  decoded page = GPU layout {header, uvec4 per cluster, f32 positions + attribute words (octahedral snorm16 normal, half UV),
  triangles as 3 × u8 a word}. `GeometryView::parse()` once, `read_geometry_page()` (no allocation), `select_geometry_clusters()`
  (CPU traversal, fixed stack, bitset), `select_geometry_level()`, `validate_geometry()`, `export_geometry_gltf()`. Cook side
  `gfx.assets.import :geometry` (geometry_cook.cpp + plain TU cluster_lod.cpp/.hpp over meshoptimizer's demo/clusterlod.h — include
  dir `${gfx_meshoptimizer_SOURCE_DIR}/demo` added in GfxDependencies): `cook_geometry(meshes, settings, pages key, scheduler,
  statistics)`: snap, graph a job per mesh (normal/UV attributes, UV seams protected, degenerate triangles dropped, **open borders
  locked via vertex_lock**, **partition_size from page_bytes** so groups fit pages), monotonic enforcement, order (terminal, coarse to
  fine, `hilbert_index_3d()` 16 bits, mesh), pages of whole groups (terminal → root pages first), dependencies, hierarchy per mesh
  (subtree per level under a top tree, breadth first, quantized outward and checked via `geometry_child_sphere()`), pages encoded with
  meshopt codecs + zstd/LZ4/stored a job each (same bytes on any thread count), head size predicted, footer + trailer.
  `GeometryCookSettings` / `SceneGeometrySettings` (sidecar `scene.geometry`, even `{}`: meshes ≥ minimum_triangles 4096 become
  `geometry/<i>` + `geometry/<i>/pages` instead of `mesh/<i>`; `SceneCookSettings::geometry/guid`). **Fixed**: derived-data cache key
  lacked the sidecar's GUID → settings_text has `guid=` for virtual textures (AM6.1 bug: heads name derived GUIDs) and scenes with
  geometry. Tests GeometryCookTest (10: Hilbert, validator, 240 random views × residency watertight (directed-edge balance on float
  bits) + area 0.6–1.05, whole levels, open terrain border exact, monotonic + violations found, 1 vs 8 threads, damage, glTF export
  read back, refusals) + SceneCookTest.LargeMeshesCookAsVirtualizedGeometryLoadedThroughAPack; mutation-checked (scratchpad
  am71_mutate.py: monotonic, dependencies, borders). Found: clusterlod.h's default partition (16 clusters) did not fit 16 KiB pages
  (LIMIT_EXCEEDED); a validator DFS sharing one path array reported uncovered groups; AssetReloadTest.ReadersOnOtherThreadsSeeOne
  VersionOrAnother failed once under the full gfx_assets_tests load (20/20 alone).
- **Asset manager AM7.2 as built (2026-12-06)** — docs/asset-manager-design.md "AM7.2 as built" (7 deviations), docs/asset-formats.md
  "Virtualized-geometry page tables". Module `gfx.assets.geometry` (source/assets/geometry/provider.cppm/.cpp, in gfx::assets):
  **`GeometryPageProvider`** (ResidencyProvider; description {filesystem, sink, scheduler, slot_bytes, slots 512, maximum_geometries
  64, page_table_entries 2^18, frames_in_flight → copies, loads_in_flight/per_frame, upload/page-table bytes per frame (64 KiB),
  feedback/request capacity, demand_decay}); pool = one storage buffer of fixed slots (decoded page at each slot's start); head
  buffer per geometry (uploaded whole; the GeometryView stays the caller's); add/remove_geometry, information, state (GeometryState
  LOADING/READY/**ROOT_FAILED**), page_state (GeometryPageState NOT_RESIDENT/LOADING/RESIDENT/QUARANTINED/BLOCKED), retry_failed,
  submit_feedback (GeometryFeedback {geometry index, page}), update(frame), current_page_table/page_table(copy)/copy_words/
  page_table_words, pool, head_buffer, lod_bias/lod_scale_factor, statistics. **Page table** (u32 words, one copy per frame in flight):
  header 16 words ([0] maximum geometries, [1] records 16, [2] entries, [3] slot bytes, [4] slots, [5] pool shader index, [6] lod
  scale float bits 2^-bias, [7] bias, [8] copies), records of 8 words ([0] first entry, pages, roots, meshes, head shader index,
  head bytes, page bytes, [7] flags bit 0 live — written last, the only word cleared on removal), entries VALID bit 31 | slot 24 bits.
  **Every copy closed under dependencies**: per-copy shadow words + dirty lists (2^16, else a scan); flush = header/records, clears
  finest first, sets coarsest first (a page only when its dependencies are valid in that copy; roots and moved pages required, new
  ones within the budget), runs of neighboring words one staging allocation each (whole or nothing), what does not fit undone last
  first (every prefix closed); a copy counts as written through an update only when every required change was; slots/indices/entry
  ranges reused after every copy was written past the release; first write of a copy = whole table; staging reserved for the table
  (whole table while a copy is unknown, else budget + 16 KiB), the construction refuses sinks too small. Residency: leaf LRU (no
  resident dependent), root pages pinned, eviction past GEOMETRY_PROTECTED_FRAMES 4, reserve of free slots; requests scored demand ×
  (1 + 0.5 level) × (1 + 0.05 age), loaded with their missing dependencies (walk, coarse first); retries after 30 updates, quarantine
  after 3 (root → ROOT_FAILED; dependents BLOCKED); shrink: evict, limit, bias + 1 per update under pressure (≤ 4), relax after 120.
  READY = head uploaded + roots resident + every copy written after both. `select_geometry_groups()` (gfx.assets.types: groups not
  coarse enough by error alone) + `append_geometry_feedback()` (pages, once each, sorted), `geometry_page_residency(table, geometry,
  bitset)`, `geometry_lod_scale_factor(table)`. **`GpuSink::shader_index(GpuBufferHandle)`** (default 0; graphics sink: bindless
  storage index; simulated: slot + 1). Tests GeometryProviderTest (8, in gfx_asset_import_tests; cuts drawn from every copy's
  residency out of the pool's bytes watertight while streaming inline/jobs/little staging/staging refused 1 in 5; RefusingSink test
  decorator) + new executable **gfx_geometry_allocation_tests** (0 allocations; load buffers sized at add_geometry). Mutation-checked:
  quarantine, set order, clear order (needs partial evictions); the set's dependency check is implied (kept as a guard).
- **Asset manager AM7.3 as built (2026-12-06)** — docs/asset-manager-design.md "AM7.3 as built" (6 deviations; DGF + benchmarks moved to
  **AM7.4**), docs/asset-formats.md "The GLSL of virtualized geometry". `gfx.assets.core :gpu_records`: `GpuRecordField` {name,
  type GpuFieldType UINT/FLOAT/FLOAT_3, word offset, shift, bits, description; byte_offset()}, `GpuRecordLayout` {name, bytes,
  fields; constexpr field(name) (throws logic_error: compile error in consteval), valid()}, read/write_gpu_field(),
  `gpu_record_glsl()` (#defines, structs, loaders `gfx_load_<name>(uint source, uint word)` via `GFX_ASSET_WORD(source, word)` —
  **`buffer` is a GLSL keyword**). Records: GEOMETRY_*_RECORD + GEOMETRY_GPU_RECORDS (types/geometry.cppm), GEOMETRY_TABLE_HEADER_RECORD/
  GEOMETRY_TABLE_RECORD_RECORD + GEOMETRY_TABLE_GPU_RECORDS (geometry/provider.cppm); types/geometry.cpp and provider.cpp derive their
  offsets (consteval offset_of/word_of, static_asserts on hand-packed shifts). `geometry_records_glsl()` (provider.cpp). Tool
  **gfx_asset_shader_records** (source/assets/tools/) → `<build>/source/assets/shaders/include/gfx/assets/geometry_records.glsl`
  (stamp OUTPUT + BYPRODUCTS, written only when changed; target gfx_asset_shader_records_glsl ALL); cache vars
  `GFX_ASSETS_SHADER_INCLUDE_DIRECTORIES`, `GFX_ASSETS_SHADER_DEPENDENCIES`, `GFX_ASSETS_GEOMETRY_RECORDS_GLSL`; **gfx_add_shaders DEPENDS**.
  `gfx/assets/geometry.glsl` (source/assets/geometry/shaders/include): GfxGeometry/gfx_geometry(table, index), views with the bias,
  error decode (mantissa table + ldexp), lod test, hierarchy children, drawing rule, pool cluster data, positions/normals/uvs/
  triangles, `gfx_geometry_feedback(feedback, marks, frame, geometry, page)` (mark word per page-table word). **CPU decisions changed
  for bit-identical GPU ones**: geometry_lod_ok sqrt-free (t = e·s; !(t < inf) → false; t ≤ near → true; (t+r)² ≤ (x²+y²)+z²),
  geometry_error_value = ldexp(float(exp2(step/256)), code/256 − 128). `VirtualTextureFeedbackReadback::geometry_entries()`.
  Constants GEOMETRY_RECORD_LIVE, GEOMETRY_DECODED_PAGE_HEADER_BYTES/CLUSTER_BYTES. Tests: gfx_assets_tests + 5 (GpuRecordsTest 3,
  GeometryDecisionTest 2), new executable **gfx_geometry_gpu_tests** (4 × 2 GPUs; test shader tests/assets/shaders/
  geometry_traversal.comp: modes START/COUNT/NODES/GROUPS/EXPAND (indirect, arguments per pass at word 16 + 3k, lists from word 128)
  + ERRORS/CHILDREN decode modes). Mutation-checked (scratchpad am73/mutate.py): sqrt decision, no marks, exp2 decode, triangle
  alignment. Gotchas: `FP_SUBNORMAL` (a <cmath> macro) is not visible under `import std` (use isnormal); PackWriter compresses
  by default (geometry page data must be CompressionKind::NONE).
- **Asset manager AM7.4 as built (2026-12-06)** — docs/asset-manager-design.md "AM7.4 as built" (5 deviations), docs/asset-formats.md
  "Virtualized geometry" (codec byte, DGF pages), PERFORMANCE.md **§9**. **AMD DGF SDK 1.2.0** (MIT; `gfx_require_dgf()`: archive v1.2.0
  SHA-256 d7a1edd8…e1a5, not its CMake project): `gfx::dgf` (DGFLib, C++17, runtime) + `gfx::dgf_baker` (DGFBaker, C++20, cooker), `-w`,
  **`SIGTRAP=5` on Windows** (MinGW has none; DGF_ASSERT raises it). `GeometryCodec` {MESHOPTIMIZER 0, DGF 1} at head byte 84 (version
  stays 1); constants GEOMETRY_DGF_BLOCK_BYTES 128, _BLOCK_TRIANGLES 64, _OFFSET_BITS 16, _POSITION_BIAS 2^23. **Lossless**: grid
  coordinates − bias as DGF integers at explicit exponent 0 (raised over shared trailing zeros) → both codecs decode to the same bytes;
  clusters spanning ≥ 2^16 grid steps (or refused by the packer) go through meshopt **fallback streams** in the same page. DGF page: 32-B
  header (clusters, vertices, triangles, blocks, table/attribute/fallback-vertex/fallback-index bytes), 8 B per cluster {vertices,
  triangles, blocks (0 = fallback), 0}, blocks, vertex tables (u8), meshopt attribute stream (stride − 12, every vertex), fallback
  streams. Plain TUs types/dgf_codec.cpp/.hpp (block copied into 512 zeroed bytes, header checked, assertions counted by a delegate) and
  import/dgf_encode.cpp/.hpp (one cluster through DGFBaker: EXPLICIT_EXPONENT 0, exponent adjust, vertex table, SAH packer, no welding/
  threads; **assertions throw while encoding** `gfx_dgf_throw_assertions()` — **found: DGF's SAH packer asserts and then spins forever
  on a block it cannot pack** (a mutation without the cooker's extent check ran 10 min at full CPU); every encoded cluster decoded again
  and compared). Settings `GeometryCookSettings::codec`, sidecar `scene.geometry.codec`, settings text names it (caches recook geometry
  scenes once); statistics dgf_clusters/_blocks/_fallback_clusters. **`gfx_geometry_benchmark`** (benchmarks/assets; links
  gfx::asset_import; CTest AssetBenchmark.GeometrySmoke). Measured (1M-triangle bumpy torus, Release): graph 36.9 B/cluster (cluster
  records 32), 4.3 % of the file, 0.60 B/source triangle; DGF 99.3 % of clusters in blocks but 1.46× bytes (zstd) and 37 % slower CPU
  decode → **meshopt stays default**; parse() 2.7 GiB/s → **one graph per geometry** (no chunks); request → first coarse mesh 1.1–1.4 ms;
  one read vs two dependent 0.25 vs 0.30 ms → **graph first kept**; CPU traversal 44 µs/view any width; GPU traversal
  (TraversalsOfTwoFourAndEightWideHierarchiesAreMeasured, timestamps in the fixture's traverse()) 181 µs RTX / 530 µs Intel 4- = 8-wide,
  2-wide 15–25 % slower (~10/30 µs a pass) → **4-wide kept**. Found: page-table copies lag RESIDENT when updates outrun the GPU (Release
  loops: writes wait for staging) — wait until every copy holds the pages. Gotchas: GNU sed and the Write tool leave LF (convert to
  CRLF); measurements' feedback marks need a frame per traversal.
- **Asset manager AM8.1 as built (2026-12-06)** — docs/asset-manager-design.md "AM8.1 as built" (6 deviations), docs/asset-formats.md
  "Worlds". AM8 split: **8.1** positions/formats/cooking/pack order/seeks report; **8.2** streaming runtime (sources, policy, cell
  states, time-sliced activation, fast travel, cancel/reverse, persistence hook, memory guard); **8.3** physics activator +
  `gfx_world_simulation`. Runtime `gfx.assets.types :world` (types/world.cppm/.cpp, **export-imports gfx.core.math** for Vector3):
  `WorldPosition` {int64 cell × 3, float offset ∈ [0, size)} + world_position(meters | cell, local) / normalized / translated /
  world_difference (cells in integers, offsets in doubles) / relative_position → Vector3 / constexpr world_cell(); a remainder rounding
  to the size becomes the next cell's corner. `WorldAsset` (`GWLD`: 64-B header {version, cell size, layers, cells, name bytes, min/max
  cell i32 = exactly the cells'}, layers 16 B {name offset/length, first cell, count; contiguous, in order}, cells 64 B {x, z, layer,
  flags 0, manifest GUID, bounds relative to the corner, assets, instances}, names) and `WorldCellAsset` (`GCEL`: 64-B header, assets 24 B
  {GUID, variant, WorldCellAssetFlag SHARED}, instances 48 B {asset, collision or WORLD_NO_ASSET, translation from the corner, unit
  rotation ±1e-3, scale}); parse() checks all (newer version → **UNSUPPORTED_VERSION**; duplicates per layer via a sorted key list in
  try/catch → OUT_OF_MEMORY); writers deterministic, refuse (DECODE_FAILED) what parse refuses; `world_cell_key()` "cell/<layer>/<x>/<z>".
  Constants WORLD_* (type names "World"/"WorldCell", version 1, CELL_SIZE 128, DEFAULT_LAYER "default", KEY "world", NO_ASSET) and
  MAXIMUM_WORLD_* (layers 64, name 255 B, cells 2^22, cell assets 2^16, instances 2^20, coordinate 2^30 − 1). Cooking: import/world_cook.cpp
  **`cook_scene_world()`** (called by cook_scene() when `SceneCookSettings::world` = `SceneWorldSettings{cell_size, layer}`; sidecar
  `scene.world` even `{}`, settings text with the GUID): node poses composed in doubles (cycle/missing parent/non-finite/zero rotation →
  INVALID_CONTENT; non-uniform parent scale kept per axis), instance = node with a mesh, cell = floor(center of the mesh box's 8 placed
  corners / size), draws mesh/<i> or geometry/<i>, collides with collision/<i>; cells by `hilbert_index()` over their range; manifests
  (assets in first-use order, SHARED when listed by ≥ 2 cells, bounds rounded outward) + `world` part; **pack orders**
  (`CookedSceneAsset::pack_order`, `CookedAsset::pack_order`): world 0, manifest of rank r `(r+1)<<32`, its own needs `| k` (DFS through
  dependencies + geometry pages key+"/pages"), shared `(cells+1)<<32 | k`, unused max. `write_asset_pack()` checks duplicates then
  stable-sorts by pack order (data order; entry table still by GUID; order 0 = old bytes). Scene cache entry magic **`GSC2`** (pack order
  stored). **`inspect_world_pack(pack, merge_gap = DEFAULT_PACK_ENTRY_ALIGNMENT)`** → WorldPackLayout {cells: entries, shared_entries,
  bytes, runs, own_runs; seeks, own_seeks} (decodes the world, manifests, geometry heads for their pages()). Manifests have **no pack
  dependencies** (the streamer requests via request_bundle). Tests gfx_asset_import_tests + 4 (world_test.cpp: WorldPositionTest,
  WorldFormatTest, WorldCookTest; scene_test.cpp: SceneCookTest.WorldsCookIntoPacksWhoseCellsReadTheirOwnAssetsInOneRun — 4 × 4 street:
  own_runs 1 each, 15 seeks (the last cell abuts the shared run), GUID order scatters, cache recook = same pack, world/cell/block loaded);
  mutation-checked (no pack order; composing without the parent's rotation). Gotcha: VS Code's CMake Tools reset build/debug again
  (GPU_XPBD/profiler OFF, g++.exe) after the CMakeLists edits — `python build.py --configure-only` twice restored it.
- **Asset manager AM8.2 as built (2026-12-06)** — docs/asset-manager-design.md "AM8.2 as built" (6 deviations). Module
  `gfx.assets.world` (source/assets/world/streamer.cppm/.cpp, in gfx::assets, re-exported by gfx.assets): **`WorldStreamer`**
  (ResidencyProvider, private HandleIssuer; WorldStreamerDescription {manager, world READY, activators, state provider, layers,
  load/unload radii, prediction seconds, maximum_loading_cells, activation_budget, fast_travel_radius, blocking_fast_travel,
  minimum_radius_factor, relax_updates, retry_updates}; the constructor names every problem incl. WorldCellAsset unregistered and an
  unknown layer; the world's bytes copied, cells found in a sorted (layer, x, z, cell) table). Sources (`StreamingSource` {position,
  velocity, view_direction, radius_scale, importance}, `StreamingSourceHandle` slot + generation; update/remove refuse others').
  Policy per update: per source, cells of enabled layers within the unload radius of its position or of its predicted segment
  (velocity × prediction) — wanted within the load radius, kept within the unload radius, critical where it stands (or within
  fast_travel_radius of a fast travel's destination); key = distance (prediction-only cells + WORLD_PREDICTION_KEY_SHARE × along ×
  travel, + WORLD_BEHIND_VIEW_PENALTY cell behind the view) ÷ importance, smallest of any source; priority CRITICAL/HIGH (< a
  cell)/NORMAL/LOW (prediction only). States `WorldCellState` UNLOADED → REQUESTED (manifest; ≤ maximum_loading_cells REQUESTED +
  LOADING, critical then key first) → LOADING (one Bundle per variant, references copied in manifest order; a more urgent priority asks
  again) → LOADED (bundles complete) → ACTIVE (every CellActivator, time-sliced: `ActivationBudget` expired()/remaining(), LOADED
  critical then nearest first, then DEACTIVATING farthest first; one call per kind per update at least) → DEACTIVATING → UNLOADED
  (references released). **Cancel**: REQUESTED/LOADING not kept → released; a LOADED cell dropped mid-activation → DEACTIVATING by the
  activators called (`CellRecord::partial`: the one in the middle too). **Reverse**: DEACTIVATING kept → `reactivate` → LOADED after its
  deactivation, no load. Fast travel: minimal set = cells within fast_travel_radius, critical, blocking = no budget, ends when ACTIVE;
  not counted as entries. WorldStateProvider cell_activated after / cell_deactivating before the activators. Memory guard: shrink() ×
  WORLD_RADIUS_SHRINK_HIGH 0.85 / _CRITICAL 0.7 (≥ minimum_radius_factor), returns bytes_ready of the cells beyond the new unload
  radius; + WORLD_RADIUS_RELAX_STEP every relax_updates quiet updates; usage() 0. **Retries**: the manager caches LOAD_FAILED (a new
  request returns the failure) → the failed reference kept in `Retry` for retry_updates, then `AssetManager::reload()` and the cell
  waits while `information()->reloading`. Statistics: cells per state, requested/loaded/activated/deactivated, cancelled, reversed,
  failed_manifests, prefetched/prefetch_hits, **entered_not_ready** (a source's cell changed to an existing cell not ACTIVE),
  activation time, radius factor, to_loaded/to_active latencies. Tests world_streaming_test.cpp (gfx_assets_tests, 15
  WorldStreamerTest; synthetic world: cells of 32 m with two own numbers + one shared per 2 × 2 block; RecordingActivator with slices,
  spins, checks of what it gets; Walker): walks at 3/12/48/150 m/s with 0 early entries, async source + 4 ms frames, order by key, time
  slicing, cancel, reverse, partial undo, fast travel, layers, guard, state provider, failed manifest reloaded, a million cells away
  (same order), several sources, refusals. Mutation-checked (scratchpad am82/mutate.py: 9 mutations). Gotchas: an asynchronous
  source's world load must be waited for by time (100 pumps finish before a 300 µs read); a walking source keeps its velocity at the end
  of a path (its predicted segment keeps cells: stand it still before checking hysteresis); GCC -O3 maybe-uninitialized false positive
  copying a struct holding optional<struct with std::string> (make it anew). Fixed by its Release run: tests/assets/geometry_gpu_test.cpp
  waits for pages and page-table copies by time (`update_until()`, `update_until_every_copy_holds()`, UPDATE_TIME_LIMIT 60 s) — counted
  updates ran out on Intel under the full parallel suite.
- **Asset manager AM8.3 as built (2026-12-06)** — docs/asset-manager-design.md "AM8.3 as built" (6 deviations), PERFORMANCE.md **§10**.
  gfx.assets.physics (now `export import gfx.physics.interface`) + physics/world_activator.cpp: **`PhysicsCellActivator`**
  (CellActivator: STATIC body per cell at `relative_position(corner, origin)`, user data = cell index; a collider per instance with
  a PhysicsAsset shape, one an activation unit, user data `world_instance_user_data(cell, instance)` = cell << 32 | instance;
  scaled instances (≠ 1) and missing shapes skipped + counted; deactivation one collider a unit, last first, then the body;
  `origin` WorldPosition + `rebase()` moves the bodies; **`instance_of(body, collider)` → optional<CellInstance>** (no collider →
  user data lookup in the physics interface; `body_cells` map); `cell_body()`, `statistics()`). **`gfx_world_simulation`**
  (benchmarks/assets/world_simulation.cpp; `GFX_WORLD_SIMULATION_PHYSICS` when gfx::assets_physics + gfx::physics exist): seeded
  world written straight into a pack (Hilbert order, shared assets after), ThreadPoolIoBackend + unbuffered VFS + PackAssetSource +
  ThreadJobScheduler manager + WorldStreamer; DrawingStandIn (µs per instance) + `--physics` (reference world stepped each frame);
  walks at `--speeds` 2/6/30/120 + `--fast-travels`, 60 Hz real time, fresh manager per scenario after an unpaced loading screen;
  Markdown report; exit 1 on any entry into a cell not ACTIVE; **`--pumps 2`** (pump, update, pump). CTest
  **WorldSimulation.Smoke** (label example). Measured: 0 entries at every speed, no hitch, worst frame ≤ 1 ms; **a cell = four
  pumps** (manifest filed at a pump, published at the next; assets the same) = 66 ms at 60 Hz; two pumps a frame → 33 ms, fast
  travel 84 → 51 ms; loading screen 49 cells in 12–35 ms; examples should pump twice. Tests PhysicsCellActivatorTest (4, in
  gfx_assets_bridge_tests, which links gfx::physics: same hit points to the bit near the origin and a million cells away,
  instance_of, rebase, 1 ns budget slicing, refusals); mutation-checked (scratchpad am83/mutate.py, 8). Gotcha: a mutation that
  leaves a parameter or helper unused fails to build under -Werror (keep it used: `false && budget.expired()`).
- **Asset manager AM9.1 as built (2026-12-06)** — docs/asset-manager-design.md "AM9 plan" + "AM9.1 as built" (4 deviations). AM9 is
  six committed sub-steps (9.1 framework + basics, 9.2 virtual texturing, 9.3 virtual geometry, 9.4 world streaming, 9.5 all
  combined + GPU XPBD physics + collisions, 9.6 loaders' migration). **`examples/assets/`** (examples/CMakeLists adds it when
  gfx_ui_platform, gfx_ui_atlas_builder, gfx_camera, gfx_assets_graphics and gfx_asset_import exist; each program compiles the
  common modules itself): `common/application.cppm/.cpp` (module asset_examples.application: ExampleOptions + parse/take_option/
  take_flag, ScriptChecks, ExampleDescription {title, size, font, font_size, compute_queue, orbit, fly_speed, keys},
  ExampleFrame, ExampleCallbacks {update(frame, UiFrame&) → bool, prepare, draw(RenderingCommands&), finish, synchronize(waits,
  signals), submitted}, ExampleApplication (window, device GRAPHICS + TRANSFER (+ COMPUTE), WindowSwapchain, FrameTimeline/
  FrameCommandPools 2 in flight, D32 reversed depth, UI pass LOADing the scene's image, orbit/fly camera (RMB turn, MMB pan,
  wheel, F, WASD QE), capture → PPM, validation messages counted → exit 1), **ExampleSkipped** → main returns 77,
  write_ppm), `common/content.cppm/.cpp` (asset_examples.content: encode_png (stored deflate), write_file, write_sidecar,
  path_text, GeneratedMesh/GeneratedMaterial, box/plane/sphere/torus_mesh, gltf_text (base64 data-URI buffer, images by URI),
  CookReport, cooker_description, cook_pack (AssetCooker + DerivedDataCache → write_asset_pack), MountedPack (ThreadPoolIoBackend
  + VirtualFilesystem unbuffered + PackAssetSource)), `common/mesh_renderer.cppm/.cpp` + `common/shaders/mesh.vert/.frag`
  (module asset_examples.shaders via gfx_add_shaders; MeshRenderer: vertex pulling from the MeshAsset's vertex buffer bindless
  index (sink.shader_index), layout word = stride words | normal word << 8 | UV0 word << 16 (0xFF none), octahedral normals,
  unpackHalf2x16 UVs, index buffer from GraphicsGpuSink::buffer(), one draw per submesh, push 128 B {mvp, orientation, color,
  light, vertex buffer, layout, texture, sampler | 0x10000 encode sRGB}; drawn_material()/drawn_materials()), UI atlas
  `example_font` (EMBED MODULE asset_examples.font). **`gfx_asset_basics_example`** (basics/basics_example.cpp; content in
  `<build>/examples/assets/basics_content/{source,cache,patches,basics.gfxpack,content_version.txt}`, compile definition
  GFX_ASSET_EXAMPLE_CONTENT): scene.gltf (ground/crate/ball/ring, checker.png + crate.png), logo.png, settings.json with fixed
  GUIDs (5b0f3a8e-…-0a7b2c9d4e01..03), textures BC7 FAST; typed requests + bundle of 13 + AssetHotReloader on source/; frames
  pump → poll → pump; reclamation_frames 6 (pumps, not frames); --script: READY, bundle, buffers, repaint crate.png → reload
  event (same handle, texels changed) → restore, settings spin 2.5 → restore (15 checks). CTest `AssetBasicsExample.Device{0,1}`
  (`--script --validation`, content per GPU, SKIP_RETURN_CODE 77, TIMEOUT 900); launch "gfx: Asset basics example" (Debug) and
  "(Release, no debugger)" + task "gfx: Build Release (asset basics example)". **Found + fixed**: MinGW
  `std::filesystem::last_write_time` = whole seconds → the FileWatcher (and the animation and Vulkan shader hot reloads)
  missed a second same-size edit within a second → **`gfx.core.file_stamp`** (`FileStamp {time, size}`, `file_stamp(path)`
  noexcept → optional; plain TU file_stamp_native.cpp: GetFileAttributesExW / stat st_mtim) used by all three (§6 defect 19).
  Tests FileStampTest (gfx_core_tests), FileWatcherTest/{NATIVE,SCANS}.QuickEditsOfTheSameSizeAreEachReported. Gotchas: the
  workstation was locked (LogonUI.exe): every windowed example presents ~3 frames a second (scripted runs still pass); probe
  executables built in the scratchpad must be moved under build/ before running (never run from %TEMP%).
- **Asset manager AM9.2 as built (2026-12-07)** — docs/asset-manager-design.md "AM9.2 as built" (3 deviations).
  **`gfx_virtual_texture_example`** (examples/assets/virtual_texture/: virtual_texture_example.cpp, shaders/terrain.glsl
  (push 128 B: view_projection, camera (eye, terrain size), fog, table, texture, sampler, feedback, frame, flags bit 0 sRGB /
  bits 1-2 view / bit 3 feedback, grid, water level; `terrain_height()` five waves), terrain.vert (grid from gl_VertexIndex, 6
  per cell), terrain.frag (lod + trilinear sample + feedback turn 8)): TERRAIN_GUID 7d4c2b1a-…-2e1f0a9b8c01, 2048 m, water −28 m;
  `TerrainSource : TiledImageSource` (R8G8B8A8_SRGB rows on a second ThreadJobScheduler) → `cook_virtual_texture()` + PackWriter
  (head compressed by default, tiles NONE) into `terrain.gfxpack`, stamp = version + size + encoding; options --texture-size (1024..32768, 8192),
  --grid (512), --encoding bc1|bc7. Manager (no GPU sink) loads the head → VirtualTextureProvider (pool of the head's tile
  size/format) + GraphicsGpuSink TRANSFER + ResidencyGovernor + VirtualTextureFeedbackReadback (65 536 entries, read frame − 2);
  prepare: feedback → submit_feedback, governor.update, provider.update(gpu_frame), record_reset; finish: record_readback;
  synchronize: **`sink.submissions_wait()`**. Script 13 checks (overview, low flight, hover at level 0, budget = usage/3 → bias 1 +
  evictions, relax → bias 0). CTest `VirtualTextureExample.Device{0,1}` (`--texture-size 4096`); launch "gfx: Virtual texture
  example" + "(Release, no debugger)" + task. examples/assets/CMakeLists: `_gfx_shaders_<program>`, `_gfx_test_arguments_<program>`,
  gfx_add_shaders with GFX_ASSETS_SHADER_INCLUDE_DIRECTORIES/DEPENDENCIES. **Fixed**: `GraphicsGpuSink::uploads_wait()` = completed
  value → a frame could read a provider's page-table copy being written → new **`GraphicsGpuSink::submissions_wait(stages)`**
  (submitted value); providers' docs + their GPU tests use it; test AssetGraphicsTest.CopiesJustSubmittedAreReadThroughTheSubmissionsWait
  (×4). Measured: 4096² BC1 2.2 s Debug (1365 tiles), 8192² 3.3 s Release (5461 tiles, 20 MiB); READY 11–41 ms.
- **Asset manager AM9.3 as built (2026-12-07)** — docs/asset-manager-design.md "AM9.3 as built" (3 deviations).
  **`gfx_virtual_geometry_example`** (examples/assets/virtual_geometry/: virtual_geometry_example.cpp, shaders/clusters.glsl
  (scratch words: counts 0–6, level triangles 8–15, dispatch arguments from 16, draw arguments 112, four lists of two words from
  128, LIST_CAPACITY 2^18), traversal.comp (modes START/COUNT/NODES/GROUPS/ARGUMENTS), cluster.vert (vertex pulling from the pool,
  instance = cluster), cluster.frag (views shaded/clusters/levels/pages)): ROCK_GUID/KNOT_GUID 4e2a9c71-…-5f01/02; field 9 × 9,
  14 m; `--detail 4..9` (9: rock 1 046 528, knot 524 288 triangles), `--pixel-error` 1.5; pack geometry.gfxpack (heads compressed,
  pages NONE); provider slots 2048 of the largest page, 32 loads a frame; feedback through `VirtualTextureFeedbackReadback::
  geometry_entries()`, synchronize `sink.submissions_wait()`. Script 12 checks: levels compared by the **triangle-weighted mean
  level** (`TraversalCounts::mean_level()`: close up > 1 finer than afar; coarser under the budget), budget = usage/2 → evictions
  and the pool holds less (pinned roots + heads exceed half a small field). CTest `VirtualGeometryExample.Device{0,1}` (`--detail
  6`); launch "gfx: Virtual geometry example" + "(Release, no debugger)" + task. Measured: detail 9 cooked 17.0 s Debug /
  3.1 s Release (22.9 MiB), detail 6 0.16–0.19 s; afar 0.8 % of the field's triangles drawn.
- **Asset manager AM9.4 as built (2026-12-07)** — docs/asset-manager-design.md "AM9.4 as built" (3 deviations).
  **`gfx_world_streaming_example`** (examples/assets/world_streaming/world_streaming_example.cpp): CITY_GUID 6a1e9c3b-…-5b01,
  cells of 64 m (`--cells` 4..64, 24), districts of 4 × 4 cells with a facade PNG each, ground plane + bush sphere shared, four
  box buildings per cell (own meshes) + 2 bushes, parks ((7x + 13z) % 9 == 4) seven bushes; sidecar `scene_world` → cooker →
  city.gfxpack + inspect_world_pack() summary. Content helpers: **`GeneratedNode`** {name, mesh, translation, rotation, scale}
  + `gltf_text(meshes, materials, nodes)` (common/content). WorldStreamer load 176 / unload 240 m, fast_travel_radius 64,
  relax 30; DrawingActivator (CellActivator: instances → draws a few at a time, `work()` spins the cost per instance: 20 µs, 200 µs
  under --script so every activation slices); flight LoopPath at FLIGHT_HEIGHT 55, `--speed` (60); frame: flight, pump, update,
  pump, governor (streamer + manager); cells culled whole by bounds. Script (frames of 1/60 s, limits in frames) 15 checks:
  memory check = came down (to the budget or the radii's floor 0.5). CTest `WorldStreamingExample.Device{0,1}` (`--cells 12
  --speed 120`); launch "gfx: World streaming example" + "(Release, no debugger)" + task.
- **Fix after AM9.4: racy file stamps (2026-12-07)** — docs/asset-manager-design.md "Fix after AM9.4: racy file stamps". A
  write within the file system's clock tick of the previous one, with the same size, keeps the whole FileStamp (Git's "racily
  clean"): the watcher's scan missed the edit right after its first scan (full Debug run). `gfx.core.file_stamp`:
  `file_stamp_now()`, `is_racy(stamp, now)` (within **`FILE_STAMP_RACY_WINDOW`** 2 s, core enums, or in the future). FileWatcher
  `Known {stamp, content}`: XXH3 of the contents while the stamp is racy or was racy at the last look; change = stamp moved or
  hashes differ; `FileWatcherStatistics::hashed`. Tests FileStampTest.StampsAreRacyForAWhileAfterTheirWrite,
  FileWatcherTest/{NATIVE,SCANS}.EditsThatKeepTheStampAreReportedWhileItIsRacy (same time set with last_write_time; fail without
  the hashing). Animation and Vulkan shader hot reloads still compare stamps alone.
- **Asset manager AM9.5 as built (2026-12-13)** — docs/asset-manager-design.md "AM9 plan revised" + "AM9.5 as built" (5 deviations).
  **User 2026-12-13**: the world-streaming example "should use the virtualized geometry to completely remove the LOD system";
  add an example streaming on virtualized geometry + virtual texturing; then a **final example combining world streaming, virtual
  geometry, virtual texturing, GPU XPBD physics and animation (IK, active ragdolls)** with Debug + Release launch entries; then
  **stop the debugger when the window closes** (every launch.json configuration); then **explain/improve why Debug + GPU XPBD is so
  slow** (validation?). AM9 is now 9.5 virtual world, 9.6 open world (final), 9.7 migration. **`gfx_virtual_world_example`**
  (examples/assets/virtual_world/): every mesh virtualized (a 65 × 65 terrain patch per 64 m cell, rocks `--detail` 5–9, trunk +
  crown trees, the village's walls), ground colored by the VT, no LOD system. Shared modules moved to examples/assets/common:
  **asset_examples.terrain** (terrain.cppm/.cpp: height function + TiledImageSource + the VT example's terrain pass),
  **asset_examples.clusters** (clusters.cppm/.cpp: ClusterRenderer over many instances; instance `geometry.w` = material bits 0–7
  (1 = terrain VT) | seed << 8; push block 80 B in shaders/cluster_push.glsl; cluster.frag samples the VT + feedback turn 8, fog =
  squared exponential of the HORIZONTAL distance), **asset_examples.virtual_world** (virtual_world.cppm/.cpp: content (glTF + sidecar
  `scene.world` + `geometry {minimum_triangles 1}` + collision TRIANGLE_MESH for AM9.6; village on the flattest place between water
  and 50 m (snow from 68 m)), VirtualWorld: manager, sink, VT provider, GeometryPageProvider 8192 slots of 16 KiB, ClusterRenderer,
  WorldStreamer load 320 / unload 400 m, DrawingActivator refcounting geometries by GUID (cell ACTIVE once READY or ROOT_FAILED,
  `geometries_refused`), governor order geometry, texture, streamer, manager; props scene (cylinder/sphere/box) for AM9.6). The VT and
  VG examples use these modules. Frame loop of every asset example prints **frame times** at the end (after 60 frames; mean, median,
  p95, slowest). Script 11 checks. CTest `VirtualWorldExample.Device{0,1}` (`--cells 8 --detail 5 --texture-size 2048`); launch
  "gfx: Virtual world example" + "(Release, no debugger)" + task. Measured Release defaults (16², detail 7, 8192²): 787 assets 37 MiB
  cooked in 3.96 s + VT 5461 tiles 2.74 s; 27.5 M triangles at full detail, ~258 k drawn (1.8 % of those in view). **Launch fixes**:
  `.vscode/tasks.json` Release/Profile tasks now `cmake --build --preset release|profile --target X` (+ "gfx: Configure Release/
  Profile") — **VS Code's terminal resolves `python` to the Microsoft Store alias (exit 9009)**: never call `python` from tasks; the
  real interpreter is C:\Users\mathe\AppData\Local\Python\bin\python.exe (also C:\msys64\ucrt64\bin\python.exe); node-terminal
  launch commands end with `; exit $LASTEXITCODE` (their session lasts as long as the shell). Programs and gdb exit within 0.3–3 s
  of WM_CLOSE (also under gdb MI): why cppdbg sessions do not end is still open (DAP replay script dap_close.py in the session
  scratchpad). Gotcha: the shared option parser takes the whole argv (it skips argv[0] itself).
- **Asset manager AM9.6 as built (2026-12-13)** — docs/asset-manager-design.md "AM9.6 as built" (5 deviations), PERFORMANCE.md
  **§11** (validation layers). **`gfx_open_world_example`** (examples/assets/open_world/; built when gfx_assets_physics and
  gfx_animation_physics exist, `GFX_OPEN_WORLD_GPU_XPBD` when the GPU backend is): AM9.5's VirtualWorld + a **physics
  WorldStreamer** (load 96 / unload 128 m; sources camera + village importance 4) with `PhysicsCellActivator` (triangle-mesh
  colliders from the sidecar's `scene.collision`), world GPU XPBD on the example's device by default (`--physics
  gpu_xpbd|box3d|reference`), asynchronous steps (wait at frame start → contact_events() → streaming → characters → begin_step);
  `--characters` (24, 4–96) on plaza/alley routes: humanoid + idle/walk clips + graph made in code, AnimationSystem with
  ProceduralPosePipeline (PhysicsGroundProbe; **ABSTRACTION queries on GPU XPBD** — one GPU query = a submission + wait),
  RagdollInstance (12 parts) + ActiveRagdollController + RagdollBlendController, hands on the alley's walls (shoulder ray,
  TwoBoneSolver per arm, WeightSpring); balls (Space; M = stagger ACTIVE / knock-over PASSIVE) knock walkers only at ≥ **KNOCK_SPEED
  4 m/s** (a leftover rolling ball knocked one over during the trip away). Script 10 checks (shoots until 4 + 4 landed, ≤ 16 shots;
  far point = the world's corner farthest from the village, 40 m inside). CTest `OpenWorldExample.Device{0,1}` (`--cells 8 --detail 5
  --texture-size 2048 --characters 16`, TIMEOUT 900); launch "gfx: Open world example" (Debug) + "(Release, no debugger)" + task.
  **MeshRenderer**: `draw()` with a per-axis scale, **`draw_instances()`** (64-byte records in a per-frame TransientBufferAllocator of
  `maximum_instances` 16384, read by mesh.vert via bindless; push `orientation.xy` = records' buffer + first word as float bits, flags
  bit 17 instanced; `begin(gpu_frame, ...)` needed) — bones/joints/balls in two draws. **Validation finding**: the open world
  validated was ~300 ms a frame (4.17 without layers); instancing → 62–71 ms; the rest is **the MSYS2 layer's locks**: VVL's
  std::shared_mutex = winpthreads pthread_rwlock (defect 17), readers sleep on each other — gdb samples (12) put the main thread and
  the GPU world's recording thread in WaitForSingleObject inside pthread_rwlock_rdlock/wrlock/unlock from the layer (addresses mapped
  on libwinpthread's exports with base 0x7ffaeda20000); core checks off or thread-safety off each halve it, both off = 4.18 ms; one
  recording thread (virtual world) costs nothing. MSYS2 has a clang64 build of the layer (libc++, Win32 threads) — not installed
  (a download: ask). Measured Release defaults: 1 055 assets 53.1 MB cooked 5.09 s; village + physics in 31 frames; step 0.80 ms,
  animation 0.41 ms; frames median 4.17–4.20 ms. Debug + validation scripted 146–163 s Intel, 156–278 s NVIDIA.
- **Fix: debug sessions end with their window (2026-12-13)** — README "Debugging a test in VS Code", PERFORMANCE.md §11 "Under the
  debugger". Cause found by replaying cppdbg launches against OpenDebugAD7 (scratchpad dap_close.py / dap_all.py: DAP client that
  answers runInTerminal — cwd "" → None —, finds the window, posts WM_CLOSE, waits for 'exited'/'terminated'): basics, open world,
  sandbox, windowed ended in 2–5 s; the **animation example never did**. gdb + DebugBreakProcess (scratchpad gdb_hang.py) showed
  the main thread in ~VulkanDevice → vkDestroyDevice waiting on an NVIDIA driver lock while a thread sat in
  `nvgpucomp64!__jit_debug_register_code`: **NVIDIA's shader compiler registers compiled code through GDB's JIT interface**; gdb
  breaks there in every library whose symbols it reads → compiles crawl, the device's destruction waits. Only nvgpucomp64.dll
  (and nvgpucomp32) exports it (Intel's driver does not). gdb has no "jit off" setting; `set auto-solib-add off` avoids it. Fix: every
  cppdbg configuration (17) has `"symbolLoadInfo": { "loadAll": true, "exceptionList": "nvgpucomp64.dll" }` (MIEngine: auto-solib-add
  off + sharedlibrary for the rest) → sessions end 0.5–8 s after the close; gfx's own breakpoints unaffected. Running frames: gdb
  adds nothing to the open world's median (60–63 ms validated). Node-terminal configurations end with `; exit $LASTEXITCODE` (AM9.5).
- **Asset manager AM9.7 as built (2026-12-13)** — docs/asset-manager-design.md "AM9.7 as built" (4 deviations), new
  **docs/asset-migration.md**. Animation: `load_asset_file`, `AnimationLibrary::add_asset_file/poll_changes/watched_contents`,
  `AssetReload::path` removed → **`AnimationLibrary::reload_asset(AssetContents&, span) -> AssetReload`** (A11's rules, any build,
  no file reading). Bridge gfx::assets_animation **`AnimationLibraryAssets{manager, library}`**: add(reference) (READY, once,
  AssetManagerError otherwise; contents in a deque), contents(handle), update() after each pump → each `AssetManager::reloads()`
  event of an added asset → reload_asset (failed new version → UNREADABLE, old kept). UI: `FontAtlas::load_file()` removed. Lint
  **cmake/scripts/GfxCheckFileReads.cmake** (`-DALLOWED` files or `dir/`; std::(i|o)fstream, fopen, _wfopen, freopen, fread,
  _wopen, CreateFile, ReadFile, stbi_load; comment lines skipped; stale entries fail; file(STRINGS) splits at `;` so each piece is
  re-matched): CTests `AssetMigration.SourcesOpenFilesOnlyThroughTheAssetManager` (allow-list with reasons in
  tests/assets/CMakeLists.txt: assets/storage/, assets/import/, assets/tools/, animation/import/, ui/font/, ui/tools/,
  shader_compiler.cpp, vulkan_pipelines.cpp, vulkan_diagnostics.cpp, gpu_resources.cpp, binary_trace.cpp),
  `.FileReadsOutsideTheAllowListAreFound` (fixture tests/assets/file_read_fixture/), `.StaleAllowListEntriesAreFound`. Tests:
  HotReloadTest from bytes, GpuEvaluationTest.ReloadedClipsAreEvaluatedFromTheirNewData (renamed, runs in Release too),
  AnimationBridgeTest.ReloadsReachTheLibraryBehindTheSameHandles (patch pack mounted at 1000 + manager.reload; PackManager
  gained mount()/pump()). **A new library needing content takes bytes and gets an asset type in a bridge; a new tool/cache/
  diagnostic file goes on the allow-list with its reason.** **Fixed with it (found by a Debug failure of
  AssetBasicsExample.Device1 under load)**: the cooker hashed a source's dependencies by reading the files again after the
  import → a file saved during a cook was cached with its new hash next to output made from its old bytes (stale output until
  the file changed again); now `FileSource::reads()` → `FileRead {path, hash of the bytes the import got, changed}`, the cooker
  stores those, and `changed` (two reads of one file disagreed) caches nothing (test
  AssetCookerTest.FilesWrittenDuringACookAreCookedAgainNextTime, both mutations caught). The basics example's scripted run puts
  the first versions of crate.png and settings.json back (a run stopped mid-script left them edited). The readers test of
  AssetReloadTest (wrong values once in AM7.1 and once here, under full load, never in 480 loaded runs) now waits for every reader
  before reloading and reports the first wrong value, its state and the reader's count.
- **Asset manager AM10.1 as built (2026-12-13)** — docs/asset-manager-design.md "AM10 plan" (10.1 metadata, 10.2 every §12 target
  measured + bottlenecks fixed, 10.3 baselines/gates + simulated soak, 10.4 docs/acceptance list) + "AM10.1 as built" (5
  deviations). **Metadata 253.5 → 119.1 B per asset** (118.8 requested): `LoadRecord` pool (chunks of 256: location, ticket,
  token, upload fence, dispatched/fetched/decoded times, link, handoff; taken at load start, given back at publish/retire;
  `SlotChunk::record` index); frames/deadlines as 32-bit words in serial order (`frame_word`, `frame_before`, `frame_of`;
  NO_DEADLINE_FRAMES 2^31 − 1 after the request, deadlines clamped to MAXIMUM_DEADLINE_FRAMES 2^30); unions in `SlotOwned` (36 B,
  bit fields): filed_deadline|version, requested_time|ready_frame; intrusive FIFO free list through pending_next under a
  `SpinLock` (fresh slots lock-free); `ErrorMessages` (1024 interned static strings, u16 per slot); cpu/gpu bytes in chunk arrays;
  `reload_links` side table + `reloading` bit; slot 114 B. **Behavior**: start_load() locates the asset again (+~58 ns a load:
  pump 6.06 → 7.04 µs vs target 0.2 ms; a patch mounted after the request is read; gone → NOT_FOUND); information() ready_frame 0
  outside READY/LOAD_FAILED, version 0 while QUEUED. Fixed: State's destructor leaked the entry-word chunks. A/B method: the
  previous commit checked out in the `build/head` worktree, both built by scratchpad am10/ab_configure.py (minimal Release: assets
  + benchmarks, platform/UI/physics/animation off, FETCHCONTENT_FULLY_DISCONNECTED with sources from build/release/_deps +
  nlohmann_json_header) into build/head/build/bench and build/bench, run in turn by am10/ab_run.py. Tests: metadata test loads
  65 536 on 4 threads and requires ≤ 128; FramesPastTwoToThe32KeepTheirOrderDeadlinesAndReclamation (3 mutations caught).
  **The readers test's failures (AM7.1, AM9.7, AM10.1 Release) were the test's own**: its first load was waited for by
  `pump_until()` (stops after 1 000 pumps silently) while two scheduler threads decoded it; under the full suite the readers
  started on an asset still DECODING and read the placeholder 0xDEAD. Now `pump_until_time()` + ASSERT READY (one-pump wait
  reproduces it 5/5; 480 runs in 12 processes pass). **Wait for work on other threads by time, never by a count of pumps.**
- **Asset manager AM10.2 as built (2026-12-16)** — docs/asset-manager-design.md "AM10.2 as built" (4 deviations), PERFORMANCE.md
  **§12** (every §12 target measured, all met: resolve 1.73/6.6 ns, submit 62/95 ns, 0 frame allocations, pump 7.3/12.9 µs, IO
  99–100 % at QD 16/32 (65–69 % at 8, the manager keeps 32+), zstd 84–86 % at 6 workers (processor alone 92 %: clocks), tiles p50
  1–3 / p99 3–6, pages p50 1–4 / p99 4–7 frames, request → LOADED p99 33–82 ms, activation ≤ 1.00 ms, 0 stalls, 119.1 B). Fixes:
  **`AssetManager::request_bundle(guids, Bundle&)`** + `Bundle::reserve()` (new members before old released; streamer records keep
  bundles sized 2 × the world's largest manifest: 150 allocations/run → 0 on the frame's thread); **`JobScheduler::try_finish()`**
  (core; the pump keeps `unfinished_tickets`, reserves 2 × loads in flight — finish() ran other assets' decoding on the pump);
  providers upload completed reads **before** starting loads (`upload_used`; only half the loads started before); geometry
  provider defaults **64 loads a frame / 64 in flight** (16/32: pages p99 9); **`ActivationBudget::expired()` predicts** (now +
  longest unit seen ≥ deadline; blocking fast travels not in maximum_activation_time); **`WorldStreamer::clear_latencies()`**.
  Added: `gfx_streaming_latency` (+ `--loads-per-frame/--loads-in-flight/--device`), world simulation `--check-allocations`,
  `--stall-ms`, `--warm-up`, **`--trace <dir>`** (profile build; Chrome traces + longest stages in the report), streamer scopes
  "World: update/policy/cell states/requests/activation" + counters, benchmarks decompress_scaling + compute_scaling. Findings: the
  pump's rare 0.15–0.43 ms dispatches = waking the sleeping IO thread (notify_one 9.6 µs median, up to ~200 µs; a test program
  measured WakeByAddressSingle the same: OS wake path, not libstdc++); **Intel UHD with the workstation locked: vkQueueSubmit2 →
  NtGdiDdDDISubmitCommand blocks up to 0.5 s** (gdb sampling, scratchpad am10/sample_stalls.py; RTX never); the SSD's throughput
  right after 2 GiB writes varies 47–100 % (quiet runs only). Gotcha: rebuild the benchmark you run (a run measured a stale binary
  after only gfx_world_simulation was rebuilt).
- **Asset manager AM10.3 as built (2026-12-16)** — docs/asset-manager-design.md "AM10.3 as built" (3 deviations), PERFORMANCE.md
  §12.1. **gfx_asset_benchmark gate** (own main; MedianReporter : ConsoleReporter keeps each `median` aggregate):
  `--record-baseline/--check-baseline <dir>` (+ `--confirmations` 2, `--only-when-asked`), ten repetitions, 0.2 s warm-up,
  `baseline-<FNV-1a 64 of "processor | OS">.tsv` (settings line: build, profiler in/out, repetitions, arguments, logical processors);
  5 % on medians, suspects and missed targets' benchmarks measured again, best judged, targets after the confirmations
  (`check_targets()` → `Miss {message, benchmarks}`); **recorded baseline = median of 3 whole runs**; **gating keeps the process on
  the performance cores at HIGH priority** (`prefer_performance_cores()`), the scaling benchmarks pin each thread to its own P-core
  (`pin_thread_to_performance_core()` / `restore_thread_affinity()`: thread 0 is Google Benchmark's main thread); UNGATED (targets
  only): pump_pipeline, resolve_percentiles, metadata_per_asset. Baseline in **benchmarks/assets/baselines/** (release build,
  "profiler compiled out"). Noise measured: unpinned 4/30 flagged at +5.7–8.6 %; pinned + one-run baseline 2/30; as built 0/30.
  **gfx_world_simulation**: `--check-targets` (stalls, activation ≤ budget × 1.05, LOADED p99 ≤ 250 ms, hitches; optimized builds),
  **`--soak <minutes>`** (`--soak-speed` 30, `--soak-frame-ms` 1, `--soak-budget-mib` 64; fast travel away and back every 5 simulated
  minutes; per-minute private bytes / manager bytes / latencies; fails on growth after the first sixth (> max(2 MiB, 1 %) private,
  max(1 MiB, 2 %) manager), hitches, early entries, a minute's ACTIVE p99 > max(2× median, median + 50 ms), frame allocations;
  stalled pumps reported with `QueryThreadCycleTime` running time, judged by the scenarios' gate), `--only-when-asked`.
  **benchmarks/common/environment.{cpp,hpp}** (moved from physics; namespace **gfx::benchmark_environment** — `gfx::benchmark`
  collided with Google Benchmark's namespace under `using namespace gfx`): + process_memory(), thread_cycles(), the pinning
  helpers; `gfx_add_benchmark_environment(target)` (benchmarks/CMakeLists.txt; compiled per program, psapi). CTests
  `AssetBenchmark.Gate`, `WorldSimulation.Gate`, `WorldSimulation.Soak` (label benchmark, GFX_RUN_BENCHMARKS=1, RUN_SERIAL),
  `WorldSimulation.SoakSmoke` (label example, `--check-allocations`). **Found by the soak, fixed**: the streamer's `order` and
  fast travel's `minimal` lists grew on the frame's thread now and then → reserved at construction (+ candidates, variants, guids).
  Measured: hour soak in 226 s, private bytes flat at 15.8 MiB from minute 30, 0 hitches/early entries/frame allocations.
  Gotchas: `--benchmark_min_warmup_time` takes a plain number (no "s"); GNU sed -i turned benchmark.cpp's CRLF into LF again.
- **Asset manager AM10.4 as built (2026-12-16)** — docs/asset-manager-design.md "AM10.4 as built" (2 deviations: the acceptance
  list not met in full here — no Clang/MSVC/sanitizers/libFuzzer, one machine, no scene-importer swap: step 6 —; footer recovery
  is a function the application calls). README "## Asset manager" (snippet: own asset type `Dialogue`, PackWriter, ThreadPoolIoBackend +
  VirtualFilesystem + PackAssetSource + ThreadJobScheduler, request + request_bundle + progress().complete(); compiled -Werror in a
  temporary examples/readme_snippet_check target, run, removed), libraries + options rows (GFX_BUILD_ASSETS, _ASSET_IMPORT,
  _ASSETS_GRAPHICS, GFX_VULKAN_FAST_VALIDATION_LAYER); architecture.md **§12 The asset manager** (5 diagrams), **build §13**, §1
  lists the asset libraries ("Twenty-five libraries"); 53 diagrams render in Mermaid 10.9.1 + 11.4.1 (scratchpad mermaid_check/
  index.html `?version=&only=`, serves doc.md; wait for `window.results.results`: a rendered SVG element named `results` shadows
  it meanwhile). **Found**: the geometry footer was written and validated but never read back → **`recover_geometry_head(GeometryPageReader&,
  pages_bytes)`** (trailer, checksum, parses into a view of this page data; test DamagedHeadsAreRecoveredFromTheFooterUnlessItIsDamagedToo,
  mutation-checked). Acceptance list table in the design doc.
- **The clang64 validation layer (2026-12-15; user approved the MSYS2 install)** — PERFORMANCE.md §11. MSYS2's
  `mingw-w64-clang-x86_64-vulkan-validation-layers` 1.4.350.0 (+ libc++ 22.1.7, libunwind, SPIRV-Tools, a loader; 11.85 MB in
  C:\msys64\clang64) validates the open world at a 4.16 ms frame median vs 61.5 ms for the ucrt64 layer (libc++'s shared_mutex =
  SRW lock; defect 17 is the ucrt64 one), 0 errors from both; both report VUID-vkQueueSubmit2-commandBuffer-03879 for the headless
  example without its release barrier. It imports `libSPIRV-Tools.dll`/`-opt.dll`, the ucrt64 names Debug programs already hold →
  error 127 → **`cmake/GfxValidationLayer.cmake`** (`gfx_prepare_validation_layer()`, option `GFX_VULKAN_FAST_VALIDATION_LAYER` ON)
  copies it at configure time into `<build>/vulkan-validation-layer` with those renamed `vvlSPIRV-Tools*.dll` in every import
  (`cmake/tools/copy_with_imports.cpp`, built by try_compile, static); without clang64 that folder holds a manifest naming the
  ucrt64 layer by absolute path. `GFX_VULKAN_VALIDATION_LAYER_DIRECTORY` = that folder (tests/graphics/vulkan/CMakeLists.txt
  includes the module); the 11 Debug launch configurations' `VK_ADD_LAYER_PATH` = `${workspaceFolder}/build/debug/vulkan-validation-layer`.
- **Fix: the open world slowed down by balls and staggering characters (2026-12-15; user: "really slow when multiple balls are
  shot at NPC quickly, or one of them is hit")** — gpu-xpbd-design.md §B "Fix after G10: pairs searched within their own motion".
  Cause: G5's one speculative distance a step (world + farthest motion of any body, ball 0.53 m, snapping kinematic ragdoll parts
  up to 1.96 m) grew **every** pair's mesh search box in every direction; the merge pass joins a pair's sub-pairs in one invocation
  → 450–8 030 slots, narrow phase 5–84 ms (Debug). **`GpuOptimization::SWEPT_PAIRS`** (1 << 15, default): pairs_filter mode 2 writes
  per instance {v·T, |ω|·radius·T + |g|·|scale|·T²} (`GpuSolverParameters` 404 B: instance_motions, motion_modes bit 0 reach boxes,
  bit 1 motions); `GpuNarrowPhase::collide(…, GpuSpan motions = {})`: narrow_phase_pairs `searched_box()` sweeps the searched side's
  box by D = m₁ − m₂ (+D first instance's pieces, −D second's, rotated into the other side's frame) + world + both rests;
  narrow_phase_collide keeps points within world + |D| + rests. Without motions: old bits. Example: **`RagdollInstance::place()`**
  (new: kinematic parts at a pose at once, at rest); open world places ragdolls when built / after deactivate (they follow while
  getting up) / back on route, walkers turn at TURN_SPEED 2π rad/s; options `--shot-interval`, `--gpu-optimizations`; step summary
  printed at the end (`StepRecord`, `print_physics_summary()`). Debug, shots 4 frames apart: slowest frame 512 → 11 ms, steps with
  balls p99 14.3 → 7.0 ms. **Replays then** (29/1300 steps: an overflow set that comes and goes — distant contacts of passing
  bodies — or more coloring rounds): RECORDED_PASSES_BY_USE now holds the overflow passes and the most rounds needed for
  **`GPU_XPBD_PASS_HOLD_STEPS` 16** steps (`complete_step()`: overflow_hold, needed_rounds, rounds_hold) → 11 replays; Release
  steps p99 6.1–7.6 → 4.0–4.3 ms (A/B with a copied binary, 3 rounds). Test AnOverflowSetThatComesAndGoesReplaysOnce (ball
  overtaking kinematic balls 9 cm aside: distant band = between |D| and |D| + the world's 2 cm; 12 replays without the hold). Tests
  PairsAreSearchedWithinTheirOwnMotion, FastBodiesMeetMeshesAhead (× 2 GPUs × 2 modes; 4 mutations
  caught — the soup side's motion only with the wall the pair's second instance: pairs are ordered by creation, not position),
  RagdollTest.PlacedPartsArriveAtOnceAndAtRest (× 3 backends; 3 mutations). **Found, not fixed**: 0.4 m boxes dropped 1 mm onto a
  0.1 m-cell mesh floor tip over on GPU XPBD (both GPUs/modes, with or without the flag; spheres rest); **ghost pushes**: a contact's
  normal is fixed for the step, so a fast body passing a corner/sphere closer than its motion along that normal is thrown aside
  (20 m/s ball 2–10 cm from posts/box ends: 4.9–6.7 m sideways; Box3D keeps points within 2 cm only); RELATIVE_SPEED_COLORING's
  "near" uses |v_rel| (a static partner is never distant); the animation example's street walkers have the same snaps (unchanged).
  **User 2026-12-15: after every remaining step (AM10.2–10.4), correct both GPU XPBD defects found here** (box tipping on fine
  mesh floors; ghost pushes of fast bodies). **Then (user, later the same day), after AM10.4 and before those corrections**: the
  open world's characters must ragdoll properly — staggered by hits and collapsing to the floor, not standing up again after a
  few hits —; profile and improve the ragdolls' performance; add debug-view toggles to the open world (geometry, physics,
  virtual texturing, virtual geometry, …).
- **Fix: the open world's characters ragdoll (2026-12-16; user: they "return to a normal position")** — physics-design.md §B
  "Follow-up after PH8: joints' frames from their bodies' poses at their creation", asset-manager-design.md "Follow-up after AM10:
  the open world's characters ragdoll". **Framework defect** (every backend): `apply_to_records()` applies a step's whole batch of
  edits before `backend->apply()`, so a backend making a joint's frames read the bodies' poses at the batch's end; the open world
  builds ragdolls in the T-pose and places them in the same step (since 2026-12-15) → pivots where the T-pose had them, elbows
  30–39 cm apart on all backends, the controller's separation guard reset the ragdoll to the animated pose again and again. Now
  **`edits::CreateJoint::first_pose/second_pose`** written by RecordApplier in order; reference `joint_entry(description, first,
  second)`, Box3D `create_joint(const edits::CreateJoint&)`, GPU joint_frames from them. **`ActiveRagdollController::set_balance()`**
  (root assist × [0, 1], kept by recover()). Open world: phases WALKING/STAGGERING/FALLEN/DOWN/GETTING_UP, balance 0.4^hits, third
  hit (`HITS_TO_STAY_DOWN`) → DOWN until revived (R, panel button), the hit's momentum handed over at activation spread by mass
  (on the touched part alone it tore joints: 1.66 s steps), balls 10 kg, ragdolls built in `ragdoll_build_pose()` (idle's hanging
  arms: from the T-pose the 1.2 rad shoulder cones could not reach them), script TOPPLE + REVIVE. Tests JointConformanceTest.
  JointsKeepTheFramesOfTheirCreationWhenTheirBodiesMoveInTheSameStep (×6, fails on all with the old frames),
  ActiveRagdollTest.ARagdollPlacedBeforeItsFirstStepKeepsItsJointsTogether, .AHitRagdollWithLittleBalanceLeftFalls (×3 each).
  Debugging method: a temporary print of separated joints in the controller + an experiment test (env-var variants: angle,
  passive, no clamps, no controller) isolated it in minutes. `--trace <file.json>` (+ --trace-from/--trace-frames) in every asset
  example (common application, profile build) for the ragdolls' profiling next.
- **The ragdolls profiled (2026-12-16; user: "profile and improve the performance of the ragdoll")** — PERFORMANCE.md §6.6,
  asset-manager-design.md "Follow-up after AM10: the ragdolls profiled", profiler-performance-design.md §B "Fix after PF6: a
  thread's first record no longer stops the others". Open world: K / panel "Knock everyone over (K)", `--knock-all <frame>`
  + `--knock-mode stagger|fall|down` (many ragdolls at once, to measure), `--solver S/P/V` (panel shows it),
  **`GPU_SOLVER_DEFAULT` 4/3/2** on GPU XPBD (96 limp ragdolls 6.3 → 3.9 ms a step, p99 13 → 7.5; the GPU step was half
  velocity iterations; library defaults unchanged). **Profiler fix**: each thread's first record zero-filled its 32 MiB ring
  (ProfileRecord's default member initializers, ~4.3 ms) under the profiler's mutex → 5–30 ms frames filed under "Animation:
  probes"; now `make_unique_for_overwrite`, ProfileRecord trivially default constructible (static_assert), context made before
  the lock. **Framework**: `query_tree_stale` atomic (fresh tree used without the lock), a waiter spins with yield up to
  `QUERY_TREE_SPIN` 500 µs (physics enums) before sleeping (sleepers woke 0.15–0.2 ms after a 0.04 ms update). Ragdoll
  controllers 0.3 ms a step on jobs + 0.15 ms apply (96 active): not batched. Scratchpad tools am10/trace_summary.py (scopes
  per frame), am10/trace_counters.py, step5/measure_solvers.ps1. Gotcha: the workstation locked → frame times meaningless,
  physics step times still valid. Also fixed: WorldStreamingExample's latency limit counts frames of 1/60 s at least (at 240 Hz
  presentation its 120-frame limit failed on Device1 in both builds). **Open world debug views (2026-12-16)**: asset-manager-
  design.md "Follow-up after AM10: the open world's debug views": panel section "Debug views" (`--views` wireframe, cells,
  physics-cells, colliders, boxes, contacts, joints or all; `--surfaces` shaded/clusters/levels/pages/texture-levels/
  texture-fallbacks), `ClusterRenderer::draw_wireframe()` + `has_wireframe()`, examples' `LineRenderer` (line.vert/.frag),
  `PhysicsCellActivator::visit_colliders()`, lines within `DEBUG_LINE_VERTICES` (ragdolls first, cells' colliders nearest
  first, the rest counted); script checks every view drew within the room. Gotcha: 1 s frames in a run = presentation
  throttled (locked/occluded window), not the views — rerun before blaming code. User (2026-12-16): after every step, **guarantee the
  "failed to write compiled module: File exists" build failure is fixed** (seen in build/release's synthesized BMIs).
- **Fix after G10: boxes on fine meshes (2026-12-17)** — physics-design.md §B "Follow-up after PH8: EPA from an origin on its
  start's boundary", gpu-xpbd-design.md §B "Fix after G10: boxes on fine meshes". 0.4 m boxes dropped onto a 0.1 m-cell mesh
  floor toppled on GPU XPBD (both GPUs/modes). Cause in the shared EPA (CPU = GPU bit for bit at poses dumped from the GPU
  world): (1) GJK's simplex left the origin on an edge, PH4's axes' octahedron collapsed on an axis-aligned box's ties, faces
  through the edge filled the storage with a diagonal normal → **`epa_detail::origin_shift()`**: EPA measures from a point moved
  toward the start tetrahedron's centroid by **`EPA_ORIGIN_SHIFT`** 1e-3 × extent (≤ halfway; only when the origin is inside up
  to the start's tolerance), depth = face distance + n·shift (exact for face-on-face; spec constant 69); (2) an expansion removed
  two faces with no edge in common (visibility tolerance) → two holes broke the polytope → the removed region grows from the
  expanded face across shared edges only (`epa_detail::share_edge()`, GPU `region_faces` bits; faces visited in order: joined
  regions give the old bits); (3) found by the GPU agreement test after (1): EPA's deepest points from the best face's
  barycentric weights extrapolate (exactly on a flat side split into coplanar faces, garbage on a curved side's thin faces:
  1.4 m on Intel) → weights more than **`EPA_WEIGHT_TOLERANCE`** 1e-3 outside take a face in the same plane
  (**`EPA_COPLANAR_COSINE`** 0.999, distance within EPA's tolerance) holding its projection, else `epa_detail::closest_weights()`
  (Ericson; spec constants 70–71; clamping alone broke the flat case on NVIDIA). Turned boxes rock within LINEAR_SLOP (the
  reference backend's too) but never topple. Tests
  GjkEpaTest.OriginsOnAnEdgeOfTheStartFindTheFaceBelow, .ExpansionsRemoveOnlyFacesJoinedToTheExpandedOne,
  GpuXpbdRigidTest.BoxesRestOnAFineTriangleMesh (×4); 4 mutations caught. Method: hex poses dumped from the world, CPU/GPU
  manifolds compared at a pose per triangle, a printing copy of epa() in a temporary test. Gotcha: `centroid` is a GLSL reserved
  word (again).
- **Fix after G10: fast bodies passing corners (2026-12-17)** — gpu-xpbd-design.md §B "Fix after G10: fast bodies passing corners
  and spheres". The ghost pushes: a contact's normal is fixed for the step; SWEPT_PAIRS keeps points within the pair's own motion,
  so a ball at 20 m/s passing a post or a sphere 3–12 cm aside got a contact along the start's closest-point line pointing back
  along its motion → thrown aside and held back. **`GpuOptimization::HIT_CHECKED_CONTACTS`** (1 << 16, default, needs the motions):
  narrow_phase_collide.comp runs **conservative advancement** for a sub-pair whose points are all beyond the world's speculative
  distance (pieces moved linearly in the collision frame — world for convex pairs, the triangles' frame for convex/triangle with
  the convex piece's motion less the soup's, second instance when FLIPPED —; rests bound turns and gravity; advance to half the
  near distance max(world speculative, LINEAR_SLOP); gap ≤ near − rests so far = hit → the start's points collided again (one
  call site of collide_pieces in a `[[dont_unroll]]` loop, GL_EXT_control_flow_attributes); no approach / step end / out of the
  shrinking reach → no contact; after **`GPU_XPBD_ADVANCEMENT_STEPS`** 8 (spec constant 72) kept); near sub-pairs and two triangles
  unchanged. `GpuNarrowPhase::collide(…, motions, bool hits_checked = false)`, CollidePush 11 words. Hits keep the start's normal
  (a time-of-impact contact would need separate anchors). Test FastBodiesPassingCornersAndSpheresAreNotPushed (×4; flag off,
  every far point dropped, FLIPPED motion ignored: all caught); AnOverflowSetThatComesAndGoesReplaysOnce runs without the flag.
- **Water W1 as built (2026-12-19)** — docs/water-design.md §E "W1 as built" (12 decisions). In `gfx.physics.gpu_xpbd`:
  exported partition `:water` (gpu_water.cppm: WaterPoint {x, z}, WaterDomain, WaterParameters, WaterDescription, Bathymetry,
  WaterFillDescription, WaterStatistics, WaterTileContents, `Water` {set_bathymetry, fill, statistics, read_tiles}),
  `GpuWorldServices::create_water()` + free `gpu_xpbd::create_water(world, description)` (other backends:
  BackendCapabilityError, PhysicsCapability::WATER); internal `:water_state` (**`GpuWater`** shared by the Water and the
  world, pimpl State in gpu_water.cpp: begin_step → record_begin / record_substep / record_end per attempt → accept_step()
  (false: the step is replayed with more updates) → complete_step(); release(), detach()). Shaders water.glsl (defines
  `GPU_XPBD_LOCAL_SIZE 256` before common.glsl; spec constants 73–75), water_tiles (activate/bed/fill), water_ghosts,
  water_update (a workgroup per quarter tile, 20 × 20 gathered; MUSCL minmod + Hancock predictor, Audusse hydrostatic
  reconstruction, HLL on the flux less the pressure, upwinded tangential momentum, `precise`), water_summaries. Tiles of
  32 × 32 cells + 2 ghosts, planes per tile in a few buffers; **three state buffers take turns** (the step's start is only
  read: replays need no copy). Beds and fill levels rounded to 2^-12 m (`WATER_BED_QUANTUM`) → a lake at rest stays at rest
  **to the last bit**. CFL = Δt/cs (|u| + |v| + 2√(gh)): planned 0.45, replay above 0.9, ≤ 32 updates a substep. Enums
  WaterFlux, StepPhase::WATER; constants WATER_*. A world with water takes no resting step; one with water only runs
  `step_water_alone()`; the water moves before the bodies in each substep. `run_between_steps()` (queries' command buffer).
  Tests gpu_xpbd_water_test.cpp (21): Ritter 0.45 %, Stoker 0.31 % of depth error; the film ahead of a dry front lags (6
  cells at 2 cm: measured at a fortieth of the depth). Worktree `.claude/worktrees/water` (branch claude/water) configured by
  a script with the main checkout's `_deps`, UI/assets/animation OFF.
- **Water W2 as built (2026-12-19)** — docs/water-design.md §E "W2 as built" (11 decisions). `Water::add/update/remove_region()`
  and `_boundary()` with `WaterRegionHandle` / `WaterBoundaryHandle`; `WaterRegionDescription` {mode LAKE|RIVER, area, parameters,
  `WaterFlowMap`}, `WaterBoundaryDescription` {kind INFLOW_DISCHARGE/INFLOW_LEVEL/OUTFLOW_LEVEL/OUTFLOW_FREE/WEIR, first, second,
  discharge, level, velocity, sponge_width, weir_coefficient 0.544}; a segment within a finest cell of a domain edge opens that
  edge, anywhere else it acts on the cells it crosses; `domain()`; statistic `boundary_volume`. Pass `water_marks` (region,
  boundary + weight, weirs on faces per cell; made when a region/boundary changes or a tile starts). Facts: a river's pull
  toward Manning's speed must be bounded by g S (else a gravity 34 times stronger piles it up); a sponge needs the velocity
  outside too (still water given: 0.07 % of a wave returns, 96 % without); on GPUs **x / x may not be 1** (a drowned weir leaked at
  rest: use differences); test constants must be multiples of 2^-12 m for exact rest.
- **Water W3 as built (2026-12-20)** — docs/water-design.md §E "W3 as built" (10 decisions, 2 diagrams). Internal partition
  `:water_quadtree` (`WaterQuadtree`: the tiles as a quadtree of the CPU, changed once a step from the last step's summaries:
  begin_step → follow_fronts → cover → split_needed → join_idle → drop_dry → finish); only ground with water has tiles.
  `WaterDescription::shoreline_level/body_level/influence_cells/look_ahead/coarsen_delay`, `WaterRegionDescription::level`;
  statistics level_tiles, activated/split/joined/dropped/refused tiles, dropped_volume. Passes: `water_tiles` SPLIT and JOIN,
  ghosts across levels (a surface and a velocity, never a depth), **`water_seams`** (a fine tile's edge fluxes, which the coarse
  tile takes: refluxing; both through `water_flux.glsl`). `begin_waters()` gives the bodies' boxes over their way. Facts: **plain
  float sums of small depth changes drift** (1.6e-5 of the water in 3 500 updates): the state has a 4th plane, the rounding rest
  (Kahan); films up to `film_depth()` = 2 × the dry depth hardly run: dry ground for the tree, dropped with their tiles and counted.
- **Water W4 as built (2026-12-20)** — docs/water-design.md §E "W4 as built" (10 decisions, 2 diagrams). Static and kinematic
  colliders of `WaterDescription::obstacle_layers` (convex pieces, compounds' children) stand in the water: wide ones raise the
  floor (SOLID_BED), thin walls close the links they cut, posts narrow (OPEN_SHARE: 16 bits along x, 16 along z) and drag
  (`form_drag_coefficient`), what is above changes nothing; meshes and height fields are ground: **`gpu_xpbd::bake_bathymetry(world,
  {...})`**. `WaterRegionDescription::flood_level`, statistics obstacles / obstacle_tiles. `shape_table.glsl` (the narrow phase's
  table, shared), `water_columns.glsl` (the part of a line inside a convex shape), `water_bed.glsl`, `water_obstacles.comp` (RAISE,
  OPEN); `GpuNarrowPhase::table_index()/child_shape()`; CPU lists in `update_water_obstacles()` / `plan_obstacles()`. Facts: a coarse
  cell's floor is the exact mean of its finest cells' (sampled floors rippled 2 cm); a partly open face passes critical flow of its open
  width at most (not flux × φ); both tiles of a face must find the same share (refresh ghosts first; an obstacle `reaching` for all its
  tiles or none: 10 L lost in a step); a kinematic obstacle's level = the cells nothing raises (`open_surface`), else it feeds on
  itself; `falls`: no reconstruction across a brink above the lower surface (held back 1/5 of a fall). The
  narrow phase's tests cover the shared table too.
- **Water W5 as built (2026-12-20)** — docs/water-design.md §E "W5 as built" (11 decisions, 2 diagrams). Dynamic bodies of
  `WaterDescription::coupling` (`WaterCoupling` {layers, density, buoyancy, drag, added_mass, damping}) float: each substep
  water_couple.comp (a body each: plane through the surface at 16 places around it, submerged volume exact by clipped facets,
  lift, drag, added mass, waterplane damping) → water_bodies.comp (a tile each: DISPLACEMENT, what they drag) → **water_pressure.comp**
  (what the surface over a body stands above its plane pushes back; without it a raft in a basin bobbed ever higher) →
  xpbd_integrate → water_update. `Water::bodies()` → WaterBodyState, statistics bodies / displaced_volume, displacements in
  read_tiles(). CPU lists of pieces per tile; sleeping bodies wake when their load changes (> 0.2 m/s², 0.5 rad/s²). Facts: the
  waves' push is kept only against a body's way through the water (else a crate stayed slower than its river); drag divided by
  1 + its change in the substep; `WATER_STORAGE_BUFFERS` 32. Mutation runs (scratchpad, about 100 s each): a mutation that is
  equivalent in exact arithmetic (a ball's lift through its own center) showed a redundant special case: removed.
- **Water W6 as built (2026-12-20)** — docs/water-design.md §E "W6 as built" (11 decisions, 2 diagrams). What the water shows, made
  by passes of their own at the step's end that the simulation never reads (the same bits whatever is shown; off = no pass, no
  buffer): `Water::set_rendering()` → `render_data()` {tiles, 33 × 33 vertices a tile (WATER_VERTEX_WORDS), curtains + draw
  arguments}; `set_debug_enabled()` (master) + `set_debug_view(WaterDebugView, bool)` (25 views) → `debug_data()` (one heatmap at a
  time: the first enabled; GPU lines: arrows, seam checks; residual, imbalance) + `debug_lines()` (CPU lines); `request_samples()` →
  ticket → `samples()` once; `set_query_batch()`. Two copies take turns: a frame that reads one waits on
  `GpuWorldServices::step_signal()` and the world waits for it (`wait_before_next_step()`). Internal partition `:water_views`
  (gpu_water_views.cppm/.cpp, CPU lines in gpu_water_debug.cpp), shaders water_render/water_debug/water_query.comp, water_seams mode 1;
  applications read through **`gfx/physics/water.glsl`** (CMake `GFX_PHYSICS_SHADER_INCLUDE_DIRECTORY`; a test compares its #defines
  with the constants). Facts: ghosts are an update old at a step's end → views look cells up by their place (tile map of
  water_lookup.glsl); `WATER_STORAGE_BUFFERS` 48. A mutation script must not restore by replacing text that also occurs elsewhere
  (the last one left `writes_surface()` twice: restore from a copy).
- **Water W7 as built (2026-12-20)** — docs/water-design.md §E "W7 as built" (10 decisions, 2 diagrams, the measurements, the table of
  tuning constants with the acceptance tests' values). **`gfx_water_example`** (examples/physics_sandbox, sharing the sandbox's
  modules): modules `physics_sandbox.water_scene` (a valley of 192 × 128 m: river, rocks, bridge, fence, weir, lake, flood meadow,
  about fifty bodies in the lake's west half, a steered boat at 8 m/s in its far half) and `physics_sandbox.water_renderer` (surface,
  curtains, heatmaps, GPU lines from render_data()/debug_data()); panel, `--script` (11 checks; CTest `WaterExample.{SDL3,GLFW}`),
  `--views --flood --camera (… boat) --relief --ripple-reach --no-panel --capture`, keys V/L/H; launch entries Debug + Release. Library:
  **`Water::set_coupling()`**; **a workgroup per body** in water_couple/water_pressure (64 lanes share places, facets, columns; sums
  in lane order = the same bits): water 3.1 → **0.47 ms** a step on the RTX 5060, 7.7 → 4.3 ms Intel (50 finest tiles, 50 bodies,
  300 obstacles); **`WaterDebugView::RIPPLES`** (1 << 25, the 26th, the user's request: the speed at which the surface rises, boxes
  and arrows of the bodies that stir the water, `WATER_RIPPLE_SPEED` 0.1 m/s). **Ripples fade** (the user's request):
  `WaterParameters::ripple_reach` (0 = off; divergence damping ν∇(∇·q) in water_update.comp, same share on every level so coarse tiles
  fade longer waves; ripples of `WATER_RIPPLE_CELLS` 16 cells fall to 1/e over it; currents and rest unchanged to the bit; valley's
  lake 4 m). **Still tiles** (`WaterDescription::still_speed` = `WATER_STILL_SPEED` 1 mm/s, `WATER_STILL_SECONDS` 0.5): tiles calm with
  calm neighbors leave the ghost and update passes (`plan_stillness()`, list at `moving_after()` in tile_lists, header
  `still_beyond` bits + `TILE_STILL`, three states made the same when a tile stills, openings skipped); `WaterStatistics::still_tiles`;
  lake of 256 m: 1024 fine tiles 2.29 → 0.36 ms RTX, 25.2 → 2.4 Intel; by levels 0.31 → 0.30, 4.1 → 2.8. Tests of water at rest set
  still_speed 0. Found by the test of a dam that breaks over a dry valley (domain declared wide, tiles follow the flood; the rectangle
  itself cannot grow): **ghost rows lie inside a tile the domain's edge cuts** → summaries and read_tiles() ask in_domain(). Sandbox
  renderer hook `SceneView::draw_more`,
  `CameraRig::follow()`. Facts: shallow-water waves do not disperse: something slower than √(g h) (5.4 m/s in 3 m) leaves no wake
  while it goes straight; centimeter waves hardly show in shading from true slopes (relief option). Tests
  gpu_xpbd_water_measurement_test.cpp (a minute of a river full of bodies, each pass by the profiler, what it shows).
- **Water W8 as built (2026-12-20)** — documentation (no code): README "## Water on the GPU" (anchor #water-on-the-gpu: a canal
  with an inflow and an outlet, a rock, a floating ball, rendering, two views and a sample; the snippet compiled -Werror in a temporary
  examples/readme_snippet_check target and run: "2061.2 m3 in 13 tiles … 51 % of it under water", removed), capability table row
  Water, threading row `gpu_xpbd::Water`, the water example's paragraph in Examples (`--ripple-reach` …), layout and libraries rows;
  architecture.md **§8.7 "Water"** (class diagram, the step's passes flowchart, the frame/step sequence; dated 2026-12-20; §1 diagram
  and the module diagram name the water; 63 compute shaders; CTest table row) — **56 diagrams render in Mermaid 10.9.1 + 11.4.1**;
  PERFORMANCE.md **§13 "Water on the GPU"** (the request's scene, passes before/after, still tiles on a lake of 256 m, the CFL limit);
  water-design.md status "built: W1 to W8". Every phase of the water plan is built.
- **Water follow-up after W8 (2026-12-20; user: third-person demo in launch.json, performance, a profiled stress test with the water
  < 2 ms of GPU)** — water-design.md §E "Follow-up after W8", PERFORMANCE.md **§13.1**. **`gfx_water_playground`**
  (examples/physics_sandbox: water_playground_example.cpp, modules `physics_sandbox.water_playground` (WaterPlayground: valley
  128 × 96 m, pond bowl + beach ramp, river, reservoir behind a kinematic gate + spillway, outlet, wave machine paddles, density row
  of 8 roped blocks, throwables Throwable {BEACH_BALL … STONE} 60–2 600 kg/m³, light ones with air drag; each channel's cut only
  within its banks — the outlet's capped the reservoir's rim once), `physics_sandbox.water_character` (WaterCharacter capsule 950
  kg/m³, angular locks, mass from the capsule's volume (mass_properties() is 0 before the first step), motions from
  `Water::bodies()`; ThirdPersonCamera over the shoulder; `throwing_velocity(from, to, speed, lob)`), `physics_sandbox.water_interface`
  (the water example's panel sections, shared), `ColliderSpecification::filter`. Options `--scene playground|stress`, `--fast N`
  (N steps a frame with --frames/--script: windows present ~3 fps while the workstation is locked), `--profile`, `--trace`,
  `--budget M`; `--script` 10 checks (floating measured as the mean of the last 100 frames: things bob). CTest
  `WaterPlayground.{SDL3,GLFW}` (`--script --fast 4`), `WaterPlayground.Stress`; launch "gfx: Water playground (third person)",
  "(Release, no debugger)", "gfx: Water stress test (profiled)" (profile build, `--budget 2`) + tasks Build Release/Profile (water
  playground). **Stress test** (900 bodies, 530 in 88 finest tiles, 330 obstacles): water GPU **2.03 → 1.31 ms** a step (p95 3.10 →
  2.43: two updates a substep + rendering on the other queue), CPU planning **1.16 → 0.55 ms**. Changes: **`water_body_cells.comp`**
  (a workgroup per entry `GpuBodyEntry` {piece, values rect bytes, first_share, slot}; columns clipped once into shared memory, 1024
  at a time; shares vec4 {thickness, taken} or −1 into GpuArray `body_cells`; `values_under()` on the CPU, mirrored ghosts included)
  + **`water_bodies.comp` sums** them per tile part in list order (WaterParameters body_cells, body_entries); **TILE_PARTS 6**
  workgroups per tile in water_obstacles/water_bodies; obstacle boxes in shared memory (`may_be_beside()`); hull planes read 4 at a
  time (water_columns.glsl); lane sums by halves (couple, pressure: bits differ from W7's, still fixed); water static obstacles listed
  only when the static list/signature change (`m_water_pieces_dirty` apart; DestroyRigidBody marks statics dirty whatever the kind);
  `WaterQuadtree::visit` / `State::visit_tiles` templates (a std::function capturing > 2 pointers allocates per call); search margin
  from `coarsest_active_level()`. Finding: latency, not work, bound the tile passes (clipping each column once saved only 6 %).
  **Then (user: "frames take 256 ms?"; the whole water ≤ 2 ms)**: the 266 ms frames were a locked workstation pacing presentation
  (~4/s) — the playground now prints `FrameParts` (own CPU work 0.5–1 ms, waiting for the display, the step, the GPU; drawing's GPU
  time via `gfx::GpuProfiler` 4 ms). `water_render.comp` classifies a tile's 36 × 36 cells once in shared memory for the vertices'
  shore (16 lookups a vertex before: 0.15 → 0.07 ms); `water_obstacles.comp` OPEN: a value per invocation, each cell lists its
  first `THICK_AT_ONCE` 4 thick obstacles, the workgroup takes 16 obstacles' 16 samples at a time (`hanging_sample`,
  `hanging_factor` precise, sums in sample order; product order thin × beyond × first four: consistent between a tile and its
  neighbors' ghosts): 0.15 → 0.06 ms; GPU scope `water_body_cells` apart (stage coverage). Measured and dropped: parallel walks of
  the look around, a hull's four reaches in one pass, a separate surroundings pass (0.233 + 0.120 = the old 0.37: each per-body
  pass starts with ~0.04 ms of dependent reads for 530 bodies), pressure without its barrier beside the ghosts, graphics queue
  priority 0 (ignored). Now: water GPU 1.26–1.39 ms alone, 1.97–2.05 beside a drawn frame, CPU 0.40–0.44 ms.
- **Water around the player (2026-12-26; branch `claude/festive-wozniak-liesco`, awaiting validation and the RTX 5060's figures)** —
  water-design.md §E "Follow-up after W8 (2026-12-26)", PERFORMANCE.md §13.2. User: near-player water too coarse to look at; wanted both
  a visual-only tessellation and a finer simulation tested, profiled and pictured. `gfx_water_playground --near off|shading|visual|simulated`
  (default **visual**): module `physics_sandbox.near_water` (NearWater: prepare() before the scene's pass, draw() through the renderer's new
  `SceneView::draw_over` — a second MSAA pass over the finished solids, whose color and depth it reads (`SceneBehind`) —; passes near_base
  (the simulation's surface from above, a texel per cell corner) → near_extend (under the shore) → near_ripple_sources/near_ripples (512²
  texels of 1/32 m, w² = g k, 9 × 9 kernel, bodies press with their shapes; only seen) → near_surface (cubic B-spline + ripples) →
  near_caustics → tessellated patches of 1 m (near_patch.*, `triangle_pixels` 10) + near_far (the other tiles, same look) + near_spray).
  **User (2026-12-26)**: "the meshes are in a type of quadtree, very dense near the player and lower resolution distan[t] from it. Do all simulations
  work like that? ... It should" → **every water names its viewers**. Library: `Water::set_viewers(span<const WaterViewer{position, radius 12 m,
  level 0}>)`: cells of `level` within radius, a level more each time the distance doubles (nearest viewer); far shorelines/boundaries/obstacles ≤
  `WaterDescription::far_shoreline_level` (1), bodies ≤ `far_body_level` (2), regions naming a level keep it; no viewers = W3's rules, same bits
  (asked by the user: far impacts do reach the player; a plunging body (`WATER_PLUNGE_SPEED` 1.5 m/s vertical, `WaterTrigger::plunges`) lands in
  `body_level` cells anywhere: crest 60 m away of a 2 m block: 23.5 mm uniform, 10.8 without that rule, 13.2 with it) (`State::levels_at(place)` → {water, shoreline, bodies}; `WaterQuadtree::cover/join_idle` take level functions). Playground: `seen_from(player)`,
  81 → 39 tiles; valley: `WaterScene::seen_from(eye, forward)`. The window's cut also has a floor by the distance to the player
  (`sides_a_meter` 16, halved each doubling, ≥ 4; `--sides`; 32 drew 12 % slower). `--finest-radius R` (0 = the old uniform cells), `--refined N`, `--focus R`, `--ripples on|off`,
  `--shot wade|swim|splash|shore|river|mesh|overview` (short scenes from close by; overview = the whole tree from high up),
  `--mesh drawn|alone|simulated` (key M: the triangles as lines, one scale of colors by size, near_mesh_color.glsl; key T holds the cut), `--capture-every N`, `--size`, `--measure-after`, `--triangles`; **`compare_near_water.py`** (all ways × shots × rounds → comparison.md + PNGs; launch "gfx: Water around the
  player, compared (pictures and costs)"). CTest WaterPlayground.{SimulatedNear, ShadedNear}; tests GpuXpbdWaterLevelsTest.{CellsGrowWithTheDistanceToTheViewers, ShorelinesAndBodiesFar…,
  RiversFar…, ASplashFarAwayReachesTheViewer, ViewersGiveNoTilesToDryGround}.
  Built and measured in a Linux container on a software Vulkan driver (llvmpipe): **no RTX 5060 figures yet**. Gotchas: the llvmpipe
  timestamps of single graphics passes do not hold their rasterization (compare whole frames); `texture()` after a `discard` has no
  derivatives (sample first); narrow folded caustic triangles leave beads (read the image through its mips); an "Illegal instruction" in
  llvmpipe = its shader cache comes from another host's CPU (new MESA_SHADER_CACHE_DIR).
- **The water as a library of its own (2026-12-27)** — docs/water-design.md §F. User: the water independent of GPU XPBD, simulation and
  drawing in different libraries; no Direct3D/Metal now. **First step, the simulation**: target **`gfx::water`** (source/water, module
  `gfx.water` + `.enums/.handles/.errors`, namespace `gfx::water`, option `GFX_BUILD_WATER` ON, always built with GPU XPBD; depends on
  graphics + `gfx::physics_components` only: `gfx_require_decoupled`, CTest WaterDecoupling.SourcesImportNoPhysicsBackend) and
  **`gfx::physics_gpu_common`** (source/physics/gpu_common: GpuArray, HostBuffer, PassTimer, make_pipeline, GpuPipelineLibrary, barriers,
  `GpuShapeTable`, gpu_common.glsl, shape_table.glsl). The older bullets' `gpu_water*.cpp`, `GpuWater`, `physics::Water…`,
  `gpu_xpbd::Water…`, `physics::WATER_…`, `gfx/physics/water.glsl`, `GFX_PHYSICS_SHADER_INCLUDE_DIRECTORY` are now source/water/solver/*,
  **`WaterSolver`** (public: whoever steps a water drives it), `water::Water…`, `water::WATER_…`, `gfx/water/water.glsl`,
  `GFX_WATER_SHADER_INCLUDE_DIRECTORY`; `gpu_xpbd::create_water()` stays. **`WaterSimulation`** (device; create_water, add/move/
  remove_obstacle (convex shapes and compounds), step(seconds), step_signal, wait_before_next_step) steps waters with no physics
  world. The solver gets the bodies as `WaterBodyArrays` (bindless indices of nine arrays, gravity, substep) and the surroundings as
  `WaterSurroundings`; `reach_of()` / `way_of()` shared by both steppers. Errors: `WaterError` (`[gfx::water::SIMULATION] …`); inside
  `world->step()` still PhysicsError. Proof: hashes of four scenes equal before/after on both GPUs; GpuXpbdWaterSimulationTest compares
  world and WaterSimulation bit for bit (found that moving obstacles must say where they head). New tests: gfx_water_tests (tests/water).
  **Second step, the drawing**: target **`gfx::water_renderer`** (source/water/renderer, module `gfx.water.renderer`, namespace
  `gfx::water`): `WaterRenderer` (surface, curtains, heatmap, lines in the application's pass) and `NearWater` (the window around the
  player), moved out of examples/physics_sandbox with their shaders (`water.vert/.frag` → `water_surface.*`, own `water_line.frag`); no
  `Scene`: `NearWaterView::around` = span of `NearWaterBody` {name (variant RigidBodyHandle | WaterObstacleHandle), pose, shapes},
  `NearWaterBehind` {color, depth, extent}; the playground builds them (`MovingBodies`). Enumerations WaterHeatColors, NearWaterMesh
  (was NearMesh), NearWaterBodyForm in gfx.water.enums. The simulation must not import it (CTest). Tests: gfx_water_renderer_tests.
- **Bodies of any physics world in the water (2026-12-27)** — docs/water-design.md §G, physics-design.md §B "Follow-up after PH8: fluids".
  User: every physics backend is **forced** to make its bodies float. **`gfx.physics.interface :fluid`**: `Fluid::act(FluidStep, loads)`,
  `FluidBody` / `FluidCollider` / `FluidLoad` {force, torque, added_mass, wake}; **`PhysicsWorld::add_fluid(shared_ptr<Fluid>)`** pure virtual (held
  weakly; let go = out of the world, sleepers wake). `SteppedWorld` implements it for every backend (world/fluids.cpp): after the
  edits reached the records and before `backend->apply()`, the fluids act and their loads follow as edits (`ApplyForce`, `ApplyTorque`,
  `SetBodyAwake`): no backend has a line for it. The framework adds up the application's forces and impulses for them and measures what
  contacts and joints did (`measure_constraints()`: m Δv/Δt less what is known; told = what the last two steps had in common per axis, so an
  impact does not push twice). **`FluidLoad::added_mass`**: the body is heavier by it for the backend during the step (`SetBodyMassProperties`
  with its weight compensated; record put back by `restore_masses()`): given as a force from the last step's contacts instead (first version),
  the answer lagged and a foam raft under ten times its weight bobbed ever higher; now 37 times is still. A fluid that throws stops the step before the backend hears of it: `kept_edits` go to the next step
  (`GpuXpbdBackend::apply()` must be followed by its simulate(): edits handed over early were lost). **`WaterSimulation` bodies**:
  `add_body/move_body/body_load/body_state/remove_body`, `WaterBodyHandle`, `set_gravity()`, `water_count()`; internal partition
  `:floating` + pass **`water_carry.comp`** (after each substep's coupling moves the bodies as free ones and sums force × time; the engine
  gets the mean: foam 2 cm thick lies on the water). **`water::WaterHost`** {create_water, wait_before_next_step, step_signal}:
  `WaterSimulation`, `GpuWorldServices`, **`WorldWaters`** (target `gfx::water_physics`, module gfx.water.physics, source/water/physics):
  a GPU world's own waters, else a fluid of the world. Waits for the GPU inside the step (a step late is unstable for light bodies: ωΔt >
  2ζ). Tests: FluidConformanceTest (every backend, CPU fluids), gfx_water_physics_tests (Box3D, reference, GPU × 2 GPUs),
  WaterFloatingTest. GPU XPBD's bits unchanged, until its contacts and joints took a body in water as heavier by the water that
  moves with it (§G5, user, 2026-12-27: `load_body()` × `water_answers`, from `WaterSolver::moving_water()`, the last step's; before,
  a raft of 600 kg under 400 kg displaced 1.878 m³ instead of 1, a foam one lost its load): bodies out of the water or floating free
  keep their bits.
- **Render graph R1 as built (2026-12-23)** — docs/render-design.md §E "R1". Target `gfx::render_graph` (source/render_graph, option
  `GFX_BUILD_RENDER_GRAPH` ON, graphics only, decoupled): modules gfx.render_graph.enums/handles/errors + gfx.render_graph
  (:descriptions, :plan, :graph, internal :state); compiler.cpp (validate → pieces (texture mip×layer cells, buffer segments at
  every access boundary) → version analysis (data edges producer→reader, WAR reader→next write, WAW) → cycles → queues → cull →
  **bridge_culled** (paths through culled passes become order edges) → order → sharing → placement/aliasing → per-piece simulation
  (layout transitions and acquires are pseudo-writes; reads in one layout merged into one barrier/acquire; releases after the owning
  family's last access; final barriers wait for reads pending on other queues; history pieces unified at frame end) → batches);
  dump.cpp. `TextureSizeKind::IN_TEXELS/SCALED` (ABSOLUTE/RELATIVE are windows.h macros). Tests gfx_render_graph_tests (39:
  compile 19, validation 17, random 3 ≈ 10 000 graphs, `GFX_TEST_SEED`), support module gfx.tests.render_graph_support (GraphTestDevice
  with 4 queue setups, GraphSpec/declare, reference scheduler, cell-by-cell hazard checker, generator, describe_spec/describe_plan),
  5 compile-failure tests, RenderGraphDecoupling import scan; fake backend: FakeQueue type/family, FakeDevice::use_queue_families/
  use_memory_requirements. 11 compiler defects found by the tests and fixed; 8 mutations all caught (scratchpad rg_mutate.py).
  Gotcha: Python heredocs read non-ASCII (→) as cp1252 in this shell — match by line or keep patches ASCII.
- **Render graph R2 as built (2026-12-24)** — docs/render-design.md §E "R2", PERFORMANCE.md §14. execution.cpp: `RenderGraph::execute(GraphExecution
  {waits, frame_signal})`, `pass_timings()`, `set_render_scale()` ((0, 1]: render_area/scaled_extent, no recompile), `wait_idle()`,
  PassContext lookups (image/view/sampled_index/storage_index by range, buffer, mapped_memory, …; UNDECLARED_ACCESS at COMMANDS).
  `ExecutionState` in :state: a timeline per queue + a frame timeline; **frame slots** (one per frame in flight: own heaps, transients,
  views, host-visible buffers, chunk pools/command buffers, events, timestamp pool; a frame waits for its slot's last frame itself —
  graph-side pacing —; rebuilt only for a new plan, old objects through the deleter = no stall: `slot_builds`); history pairs shared,
  CONCURRENT across families, remade for unusual usages (`history_remakes`); imported views cached, dropped after FIF + 2 frames
  unused; host passes first; chunks ⌈passes/concurrency⌉ ≤ GRAPH_PASSES_PER_CHUNK 16 recorded by `for_each_range` on the
  description's JobScheduler; submission in plan order (waits relative to base values, app waits on each queue's first batch, binary
  semaphores of imported textures, last batch signals the frame). **Finding**: sync validation does not follow events set in one command
  buffer and waited in another → an event stays within a chunk, else the consumer records a plain barrier (`joined_split_barriers`).
  Pass data overloads `add_<kind>_pass<Data>` → `const Data&` (frame arena). Interface: `ValidationFeature` + `InstanceDescription::
  validation_features` (Vulkan VkValidationFeaturesEXT; null throws), `QueryPool::reset(first, count)`, `Recorder<T>::narrow<U>()`.
  Compiler: placement's first fit was cubic (5.5 of 6.8 ms Debug) → sweep over conflicting members by offset (same offsets): 200 passes
  Release cold 0.43 ms RTX / 0.56 Intel, cached 0.028/0.032 (`gfx_render_graph_benchmark`, CTests RenderGraphBenchmark.Smoke/.Gate).
  Tests gfx_render_graph_gpu_tests (6 × 2 GPUs, sync validation on: every switch combination vs CPU, jobs, unpaced frames, undeclared
  access, timings, resizes + render scales), gfx_render_graph_allocation_tests (0 allocations, × 2); 5 executor mutations caught
  (scratchpad rg_mutate_execution.py). The clang64 layer words hazards ("READ_AFTER_WRITE hazard detected") where ucrt64's names the
  VUID (tests accept both). Split barriers stay off by default (D5: measured in R14).
- **Render graph R3 as built (2026-12-24)** — docs/render-design.md §E "R3". `examples/render_graph` (`gfx_render_graph_examples`):
  modules render_graph_examples.scene (procedural scene animated by frame number, gfx::camera views, constants 64 words/view + 48
  words/instance), .image (PNG stored deflate + stb decode; **A32 metric**: blurred CIEDE2000 mean/p99/max + SSIM of encoded luma —
  reuse it for the renderer's image tests), .pipelines (`ExamplePipelines::declare(graph, pipeline, frame)`: pixel_art, toon,
  cinematic, retro, heat_haze, particles (async compute + history buffer), multi_view), 15 shaders. `--headless` (48 frames 480 × 270,
  `--output/--reference/--plain/--split-barriers/--validation`, exit 77 missing device) or a window (keys 1–7, `--cycle`). CTests
  `RenderGraphExamples.<pipeline>.Device<0|1>` against `examples/render_graph/references/` (written on the RTX 5060, recompressed by
  `tools/compress_png.py`), `RenderGraphExamples.Window`; tolerance p99 ΔE ≤ 1.5, SSIM ≥ 0.99 (GPUs differ ≤ 0.31 / 0.9976; each GPU
  byte-identical run to run and with --plain/--split-barriers). launch.json "gfx: Render graph examples". **Driver defect found and
  fixed in the Vulkan backend** (§6 defect 21). Floats on GPUs: integer texel mapping (NVIDIA's division rounds exact multiples down),
  `precise` + no transcendental functions for cross-GPU-identical simulations.
- **Renderer R4 as built (2026-12-24)** — docs/render-design.md §E "R4". Target `gfx::renderer` (source/renderer, option
  `GFX_BUILD_RENDERER`, needs render graph + physics (camera); decoupled: imports core, graphics, render graph, camera only — CTest
  RendererDecoupling.*): modules gfx.renderer.enums/handles/errors + gfx.renderer (:records WorldPoint/InstanceTransform/GpuVertex
  5 words/GpuMesh 16/GpuMaterial 16/GpuInstance 32 (model rows this frame + last, relative to the origin)/GpuView 96; :culling = the
  cull shader's CPU reference; :scene `Scene` CPU only (pools first fit, uploads within budgets, moved instances re-uploaded the frame
  after so motion settles); :views `Renderer(Device&)` + views (`camera::CameraDescription`, clip forced to [0,1] reversed +Y down,
  camera_origin) + `declare(RenderGraph&)` + outputs/counters). Frame: host staging → scatter → per view prepare → cull phase 1 (last
  frame's bits ∧ frustum) → visibility (R32G32_UINT instance+1, gl_PrimitiveID; draw_indexed_indirect_count) → depth pyramid (min
  2×2, 3 at odd edges) → cull phase 2 (every instance; bits; newly visible drawn) → visibility → resolve (analytic barycentrics,
  thin G-buffer, SHADED preview or 9 DebugViews) → output (ACES, sRGB) → counters read back (frames_in_flight + 1 buffers). Origin =
  first view's camera snapped to 1024 m. New `DeviceFeature::DRAW_INDIRECT_FIRST_INSTANCE` (Vulkan automatic). Needs GEOMETRY_SHADER
  (PrimitiveId). **Render graph fix**: declare_access built a std::string label per access (names > 15 chars allocated; graph test
  frame now has a long name). Tests: gfx_renderer_tests (14 CPU, incl. the include's #defines vs C++), gfx_renderer_gpu_tests
  (9 × 2 GPUs, sync validation: culled = unculled to the bit, decisions/counters/pyramid vs CPU, visibility vs ray casts, 2^20 m world
  + origin crossing, add/remove, multi-view, history, debug views vs tests/renderer/references (A32 via examples/render_graph/common/
  image.cppm), a 10 000-instance measurement), gfx_renderer_allocation_tests (0 allocations). 8 mutations caught (scratchpad
  renderer_mutate.py). Deviation: GPU records hand-written (R5 moves GpuRecordLayout to core and generates them).
- **Renderer R5 as built (2026-12-25)** — docs/render-design.md §E "R5" (7 deviations). `gfx.core.gpu_records` (moved from gfx.assets.core,
  which re-exports it; GpuFieldType + FLOAT_2/FLOAT_4 in core enums); renderer records described once (`gfx.renderer.records` in target
  `gfx_renderer_records` = enums + records) and `gfx/renderer/records.glsl` generated at build time by tool `gfx_renderer_shader_records`
  (cache vars GFX_RENDERER_RECORDS_GLSL, _SHADER_INCLUDE_DIRECTORIES, _SHADER_DEPENDENCIES). Vertex 6 words (tangent octahedral snorm15 × 2 +
  sign bit 31; generated when absent, bitangent toward decreasing v), material 64 words (5 slots of 8: bindless image + sampler + texture
  transform rows; F0/F90 from ior + specular on the CPU), light 24, view 128. Materials STANDARD/UNLIT, SOLID/MASK (BLEND refused until R12),
  double-sided: 4 draw lists/visibility pipelines, masked fragment shader alpha-tests. Lights in physical units (directional lux, point/spot
  candela, tube/rectangle/disk nits, sphere radius), range 0 → derived from RENDERER_LIGHT_CUTOFF 0.05; IES LM-63 type C (`read_ies_profile`)
  → 64 × 32 tables in a storage buffer. Clusters 16 × 9 × 24 log-sliced (renderer_lights.comp, prefix scan, ≤ 128 a cluster + overflow count;
  last list = directional). DFG 32 × 32 RGBA16F computed on the GPU by the first frame; compensation, specular AA; resolve → G-buffer (normal +
  roughness, base color + metallic, emissive + occlusion, specular F0 + F90) + 8 × 8 tile classification per shading model → renderer_shade.comp
  one indirect dispatch per model (3 pipelines, specialization constant 0). Debug views + ROUGHNESS, METALLIC, EMISSIVE, OCCLUSION,
  SHADING_MODEL, LIGHT_COUNT. **MaterialAsset v2** (768 bytes: v1 + MaterialExtension bits + 24 extension factors + 12 more slots + per-slot
  KHR_texture_transform; v1 still read); glTF importer 1.1 reads every KHR_materials_* cgltf parses. **Vulkan defect fixed**:
  ImageCreationOption::ALIASED was VK_IMAGE_CREATE_ALIAS_BIT (images with it + same parameters + same memory = one image sharing layout) →
  the graph's aliased transients got each other's layouts (VUID-vkCmdDraw-None-09600 in the renderer's allocation test); now no flag.
  Tests: gfx_renderer_tests 24 (ShadingTest 5, IesProfileTest 2, SceneMaterialTest 3), gfx_renderer_gpu_tests + LightingTest 8
  (lighting_gpu_test.cpp: DFG vs CPU, cluster lists vs CPU froxels, every pixel vs the CPU shading of its G-buffer, GPU white furnace, far area
  lights = point lights, tiles, cutouts/backs/transforms, reference pictures materials + lights) + RendererTest.ViewsOfEveryCullingModeShareAFrame,
  VulkanEveryDeviceSynchronizationTest.ImagesReusingMemoryAtOtherTimesKeepTheirOwnLayouts, GpuRecordsTest 2, MaterialAssetTest + 1,
  SceneImportTest + 1. Mutations: scratchpad r5_mutate.py (gtest prints "[  PASSED  ] 0 tests" when all fail — a verdict must look for
  "Running 0 tests" instead).
- **Renderer R6 as built (2026-12-25)** — docs/render-design.md §E "R6" (6 deviations). `gfx.renderer:atmosphere` (AtmosphereDescription,
  Earth defaults, km and /km; `sun_direction(latitude, day, solar hour)`; CPU reference of `gfx/renderer/atmosphere.glsl` operation by
  operation: Bruneton transmittance parameterization, Hillaire Ψ, phases, scattered light, sky-view nonlinear rows, AP slices,
  `environment_radiance` = air light + ground lit by the sun below the horizon), `gfx.renderer:environment` (cube directions with Vulkan face
  conventions, solid angles, averaging, GGX prefilter, SH9 irradiance). Planet center `bottom_radius` below world y = 0. Tables RGBA16F, entry i
  ↔ i/(n−1), manual bilinear: transmittance 256×64 and multiple scattering 32×32 (renderer-owned, remade when GpuAtmosphere's physical part
  changes), per view sky view 192×108 (now holds the lit ground below the horizon: the background showed black between the scene and the
  horizon otherwise) and AP 32³ to 32 km. `SkyDescription`/`Scene::set_sky` (off by default; physical or constant environment; sun = a
  directional light whose intensity is lux ABOVE the atmosphere; disk; AP; environment intensity). IBL: environment cube 64² × 7 levels (2D array,
  6 layers) around the first user view's planet camera → levels by 2×2 average → specular cube 6 levels (roughness l/5, 128 samples) + SH9 (level 2,
  ×π, 2π/3, π/4), remade only on atmosphere/camera change. Probes (`ReflectionProbeDescription`, add/update/recapture/remove): 6 internal capture
  views (slots after the user views, GPU_VIEW_CAPTURE, 128², 90°), one probe a frame, only with the sky on; faces stored mirrored; 8 + 6 levels;
  shading blends probes in slot order by influence weight with box parallax, sky the rest; reflections only. Debug views AERIAL_PERSPECTIVE,
  IRRADIANCE, REFLECTIONS, REFLECTION_PROBES. Records GpuAtmosphere 64 words, GpuReflectionProbe 32. Shaders renderer_atmosphere/environment/
  irradiance.comp. **Render graph: several cached plans** (`RenderGraphDescription::cached_plans`, DEFAULT_GRAPH_CACHED_PLANS 4; LRU; switching swaps
  vectors; `plan_switches`; a failed compile keeps the cache): each frame slot keeps one SlotTransients per plan, placed in SlotHeaps shared by its
  plans (j-th heap of a class (kind, memory bits) = slot's j-th; grown to the largest; generations invalidate sets placed in a remade heap) — found
  by the renderer's sky allocation test (1550 allocations a frame when probe captures alternated). **Fixed (R4 defect)**: the resolve's
  barycentrics divided by corners' clip w → NaN for a corner on the camera's plane (axis-aligned captures over a grid floor); now Olano–Greer
  homogeneous form. **Fixed**: the orthographic flag was overwritten by the history flag (`|=`). **GCC module defect**: a
  `std::optional<std::uint32_t>` member in RendererStatistics made gfx.renderer:views unreadable (now bool + index; not minimized). Tests:
  gfx_renderer_tests + 11 (sky_test.cpp), gfx_renderer_gpu_tests + SkyGpuTest 8 × 2 (tables/sky view/AP vs CPU, environment levels/prefilter/SH vs
  CPU, constant-environment furnace, probe capture texel by texel + parallax, corners on the camera plane, day pictures sky_* + sky_debug_*
  references, measurement), 4 black references for EveryDebugView, allocation test under a moving sun + probes, render graph + 1 CPU (cache),
  + 1 × 2 GPU (alternating topologies), + 1 × 2 allocation. Mutations: scratchpad r6_mutate.py (16, all caught after 3 test fixes).
  Measured (Release, 1080p, sun moving + probe every frame): Intel 18.7 ms / RTX 1.76 ms a frame; optimizations from it: prefiltered
  level 0 copies the source, a probe's 6 faces share one sky view, AP columns marched once (0.96 → 0.07 ms Intel). Render graph benchmark:
  cold compilations on a graph with cached_plans 1 + a "switching" measurement. Shading with the sky +2.2 ms Intel (manual cube reads):
  hardware-filtered lookups left to R14.
- **Renderer R7 as built (2026-12-25)** — docs/render-design.md §E "R7" (8 deviations), PERFORMANCE.md §15. Two commits: **R7a**
  (e46d59b) cascades + contact shadows, **R7b** virtual shadow maps. `LightShadow` on a directional light (one shadowed light;
  scene checks every problem): method CASCADES|VIRTUAL, cascades/resolution/distance/split_blend, depth/normal bias + filter radius in
  texels, cascade_blend, contact shadows + length, virtual_levels/virtual_radius; `InstanceFlag::CASTS_NO_SHADOW`. **Cascades**
  (`gfx.renderer:shadowing`, CPU): Zhang splits of the first view's frustum, smallest sphere per slice + filter margin, snapped to light
  texels; internal view slots after user + capture views; R4 culling (GPU_VIEW_SHADOW) → 4 depth-only lists (masked alpha-test frag),
  **depth clamp** (DeviceFeature::DEPTH_CLAMP now required) + slope bias; D32 array; shading 4×4 hardware comparisons, fade over
  cascade_blend. **Contact shadows**: 16 steps in the view's depth, tolerance from the pixel's depth slope. **Virtual shadow maps**: clipmap
  of 1–12 levels (default 8 from 4 m), 128² pages of 128² texels each (16384²), windows centered on the first view's camera snapped to
  pages in integer world pages (any distance), **toroidal page table** (slot = world page mod 128; entry 4 words: physical | MAPPED |
  RENDER | DIRTY | REQUESTED, held world page x/y, last needed frame); per-level depth range centered on the camera snapped to r, ±(4r +
  64 m), recentred (that level reset) beyond 2r along the light; pool D32 4096² = 1024 pages; state buffer (counts, free stack, request
  and render lists, counters, clear draw, 8×8-page block masks). Frame: all views' geometry halves first, then per-view **mark** pass
  (level = first texel ≥ footprint, then first window holding the point with the filter's room; pages under the filter corners at
  level and level+1), **pages** pass (begin, invalidate by `Scene::caster_changes()` spheres × levels, update: free stale (reset/scrolled
  /retention 30 frames/dirty unneeded/pool short), redraw dirty needed, request unmapped; allocate from the free stack, overflow counted;
  finish), **culling** per level × instance (rect of pages narrowed by block masks → one indirect draw, firstInstance = draw << 14),
  one **raster** pass into the pool (clear quads at depth 0 then 4 lists; the vertex shader maps to the physical page and clips with 4
  `gl_ClipDistance`s: new **DeviceFeature::SHADER_CLIP_DISTANCE**, automatic in Vulkan), counters → host per frame in flight
  (`virtual_shadow_counters(frame)`); then all views' shading halves (taps read through the table, clamped half a texel inside the page,
  unmapped → coarser level). Full reset: first frame, light/levels/radius change, mesh/material record uploads (`CasterChanges::everything`)
  or > 1024 changes, a frame without the map. Debug views SHADOW_CASCADES (levels: cascade colors then golden-ratio hues), SHADOW_FACTOR,
  SHADOW_PAGES (per virtual page; red = drawn). Found: the render graph refused an UNDEFINED pool kept (first frame clears); the analytic
  judge missed points beside a sphere (start inside the grown sphere now a hit). Tests: shadow_test.cpp (CPU cascades), shadow_gpu_test.cpp
  (cascades vs analytic occluders under 3 suns, contact shadows, virtual: same judge with the CPU's level = the shown level, pages drawn
  once and only under what moved (CPU lower/upper bounds of invalidated pages), a whole-window camera move (wraparound), levels whose
  depth range moved, window edges with a 0.77° view; measurements), allocation tests with cascades and with VSM. Mutations: scratchpad
  r7_mutate.py (12) + r7b_mutate.py (14), all caught.
- **Renderer R8 as built (2026-12-26)** — docs/render-design.md §E "R8" (R8a–R8d as built, decisions, mutations). **R8a** (0e3df62):
  GGEO version 2 (backface cones), `Scene::add_virtualized_mesh()`, `GpuGeometryCluster` records, per-view candidates from the
  `VirtualGeometrySource` interface, cluster culling (frustum, cones, two-phase occlusion with a retry list), vertex pulling,
  resolve from the pool with implicit tangents, debug views GEOMETRY_CLUSTERS/_LEVELS; bridge **`gfx::renderer_assets`**
  (`GeometryPageSource` over GeometryPageProvider + GraphicsGpuSink, GPU traversal `geometry_selection.comp`; a cleared node list
  dispatches one workgroup — found by a mutation). **R8b**: the first view's candidates cast the shadows (decision); shadow maps declared
  after every view's geometry; cascades cull the shared candidates (`GEOMETRY_SHARED` flag) per cascade; virtual shadow maps cull
  clusters to page rectangles (`renderer_virtual_geometry_cull.comp`, `renderer_virtual_geometry.vert`, `RENDERER_GEOMETRY_DRAW_HEADER_WORDS`
  16); `CASTS_NO_SHADOW` honored for clusters; cached virtual pages keep the level of detail they were drawn with (deviation).
  **R8c**: mesh shading (`renderer_geometry.mesh`, `RendererDescription::geometry_mesh_shading`, MESH_SHADER enabled), software
  rasterizer for clusters ≤ `software_rasterization_pixels` (32) wide (`renderer_geometry_raster.glsl` → `.comp` narrow two passes /
  `_wide.comp` 64-bit atomicMax; hardware rules: 1/256 snapping by round, half-pixel centers, top-left rule, CCW front = negative
  area); **the view's raster buffer is kept** (made per extent, cleared once, imported; tile marks per 8 × 8 tile, the frame's tile list
  drives an indirect merge of tile quads that clears what it reads — the first version's full clear + full-screen merge cost 1.8 ms on
  Intel at 1080p); `RendererCounter::GEOMETRY_SOFTWARE`; header words 72 (`RENDERER_GEOMETRY_MESH_TASKS_WORD` 32, `_SOFTWARE_WORD`
  64). **R8d**: assets `decode_geometry_clusters(view, reader, clusters, weld)`/`GeometryTriangles`, `geometry_clusters_error()`,
  `FilesystemGeometryPageReader` (gfx.assets.geometry; mapped copies or aligned positional reads); bridge `proxy_mesh(geometry, mesh,
  maximum_triangles = DEFAULT_PROXY_TRIANGLES 4096, reader)` → `GeometryProxy` (finest level within the budget; root pages alone
  without a reader); `VirtualizedMeshDescription::proxy`, `Scene::ray_tracing_mesh()`. Tests in gfx_renderer_geometry_gpu_tests
  (the software rasterizer exact to the hardware on both GPUs incl. a grid with edges through pixel centers and a moving camera; mesh
  shading and wide atomics bit-identical; proxies closed within their error), allocation tests with shadows. Mutations: R8a 12, R8b 9
  (2 not observable: recorded), R8c 15 (1 not observable), R8d 7 (1 equivalent). Gotcha: verdicts on reference-picture tests need the
  references retaken after a scene change.
- **Renderer R9 as built (2026-12-26)** — docs/render-design.md §E "R9a/R9b/R9c as built". **R9a**: material slots name virtual
  textures (`VirtualTextureReference {texture, layer, runtime, repeating}`; image word `RENDERER_TEXTURE_VIRTUAL | layer << 16 | index`,
  `RENDERER_TEXTURE_RUNTIME` bit 28, UDIM bit); `VirtualTextureSource` (declare_frame → page table + feedback, feedback_written around
  each resolve, finish_frame); include `gfx/renderer/virtual_texture.glsl` (trilinear + anisotropic: `ceil(major/minor −
  RENDERER_ANISOTROPY_TOLERANCE_256THS/256)` ≤ 8 samples, each located in its own tile); **one feedback list** for textures and geometry
  (geometry entries tagged bit 31); bridge `StreamingFeedback`, `TexturePageSource`, `AssetVirtualTextureSource`. **R9b**: UDIM sets
  (table owned by the bridge's source). **R9c**: runtime virtual textures in the renderer (`gfx.renderer:runtime_textures`,
  `Renderer::add_runtime_texture(RuntimeTextureDescription{…, producer})` → `RuntimeTextureHandle`; `RuntimeTileProducer::produce(graph,
  tiles, pool)` declares the application's passes; page table host-written, one copy a frame in flight + 1, same layout as the asset
  page table; pools 2D arrays imported each frame; coarsest tile first, invalidated tiles in place, requests coarse-first, LRU leaf
  eviction past protection; `invalidate_runtime_texture` renders exactly the tiles whose bordered texels read the region);
  **`MaterialTexture::coordinates` WORLD_XZ** (material flags `world_mapped` bits 17–21; offsets in double relative to the origin,
  reduced to a turn when repeating; world-mapped normal maps' tangent (a, 0, b)); MASK base colors refuse runtime/world. Defects found:
  isotropic footprints rounded to 2 samples (finer level) by float error; a reused runtime slot lost its generation. Test producer
  tests/renderer/shaders/runtime_tiles.comp + CPU port runtime_test_support.hpp.
- **Renderer R10a–b as built (2026-12-26)** — docs/render-design.md §E "R10a as built", "R10b as built". **R10a** (ff58426): a view asks
  for `AmbientOcclusionMethod::SCREEN_SPACE` (GTAO, Jimenez 2016: 4 slices × 8 steps over a 4 × 4 pattern, samples not above the pixel's
  tangent plane skipped — RENDERER_TANGENT_PLANE_TOLERANCE —, plane-aware blur; CPU port `gfx.renderer:screen_space`) and
  `ReflectionMethod::SCREEN_SPACE` (traced on a nearest-depth hierarchy — depth pyramid mode 2 — against last frame's shaded color, from
  where the ray leaves its own texel, thickness RENDERER_SSR_THICKNESS + _SLOPE × distance, faded by roughness and last frame's screen
  edges); debug views AMBIENT_OCCLUSION, SCREEN_SPACE_REFLECTIONS (the confidence: a debug view's history is its own picture). **R10b**:
  `RendererDescription::tracing` (TraceMethod NONE/SOFTWARE/HARDWARE/AUTOMATIC = hardware where RAY_QUERY is enabled), `Renderer::trace_inputs()`
  → `TraceInputs`; `gfx/renderer/tracing.glsl` (`g_trace` TraceSources, `trace_closest/trace_any(origin, direction, t_min, t_max, mask)`;
  passes are two SPIR-V modules: `RENDERER_HARDWARE_RAYS` = ray queries); software = `gfx.renderer:tracing` (binned-SAH BVHs per mesh in
  the scene's trace pool, `TraceSceneBuilder` for the instances, rebuilt on `Scene::trace_changes()` or an origin move); hardware = a
  bottom level per mesh slot (built within `trace_build_scratch_bytes` a frame), frames_in_flight + 1 renderer-owned top-level copies
  rebuilt when out of date, one pass "renderer: acceleration structures" (scratch barrier, builds, barrier, top level). Found: ray queries
  name the counterclockwise side front without FLIP_TRIANGLE_FACING. Render graph: `PassContext::mapped_memory()` → empty span for an
  unread transient (host uploads nothing reads). Tests: TracingTest (CPU, 6), TracingGpuTest (probe `tests/renderer/shaders/trace_probe.glsl`
  vs double-precision CPU casts, point tolerance 5e-7 × (|origin| + t) / cos; both tracers on the RTX), TracingAllocationTest
  (`tests/renderer/tracing_test_support.hpp`), RenderGraphGpuTest.HostWritesNothingReadsHaveNoMemory. Gotcha: the mutation driver calls a
  mutation caught only when every listed test fails — list only the tests meant to see it.
- **Renderer R10c as built (2026-12-26)** — docs/render-design.md §E "R10c as built". Per view: `ViewDescription::shadows`
  (`ShadowSource` MAPS/RAY_TRACED → maps without a tracer), `AmbientOcclusionMethod::RAY_TRACED`, `ReflectionMethod::RAY_TRACED`
  (→ SCREEN_SPACE without rays; capture/shadow views never trace). `renderer_traced.glsl` (+ `renderer_traced.comp` software,
  `renderer_traced_rays.comp` ray queries; push `TracedPush` 21 words): mode 0 one shadow ray in the light's angular-radius cone (16
  strata of the 4 × 4 pattern), mode 1 RENDERER_TRACED_OCCLUSION_RAYS 4 cosine rays (stratum 16k + p of 8 × 8), mode 2 mirror ray faded
  by the SSR roughness band, hit shaded by base color (virtual/world-mapped slots: factor), unlit color, shadowed light + shadow ray,
  irradiance or ambient; origins RENDERER_RAY_OFFSET 2 mm + RENDERER_RAY_OFFSET_SLOPE 1e-4 × distance along the normal; the AO blur
  (renderer_ambient_occlusion.comp mode 1) after soft shadows and occlusion (`declare_traced_pass`, `declare_blur_pass`);
  `ShadePush::shadow_rays` read in light_visibility(); maps skipped (record ENABLED + light only) when every live user view traces its
  shadows and no probe captures; `TraceHit::mesh` (software record word 18, hardware binding-table offset); ViewOutputs
  traced_shadows/traced_shadow_rays. Tests tests/renderer/traced_gpu_test.cpp (CPU casts of every pixel's rays from read-back depth +
  normals with origin/direction margins in `CpuScene::cast()`, now in tracing_test_support.hpp; references traced_*), the tracing
  allocation test traces the effects. Gotcha: a test file's helper named like a renderer constant (`TRACED_SHADOWS`) collides with an
  enumerator under -Wshadow.
- **Renderer R10d as built (2026-12-26)** — docs/render-design.md §E "R10d as built". **Probe volumes** (DDGI): `Scene::add/update/
  remove_probe_volume(ProbeVolumeDescription{origin, spacing, counts ≥ 2, hysteresis 0.97, normal/view bias 0.1, intensity, environment})`
  → `ProbeVolumeHandle`; `SceneDescription::maximum_probe_volumes` 4 / `maximum_probes` 4096 (first-fit ranges); records `GpuProbeVolume`
  (24 words) at `volume_word()` after the virtual shadow block; a changed volume is fresh (hysteresis 0 its first frame). With a tracer:
  RGBA16F atlases (irradiance 8² = 6² octahedral + border, distances 16²; 64 blocks a row; cleared on first use); per frame before the
  views: rays (`RendererDescription::probe_rays` 128, ≤ 256, spherical Fibonacci turned by `probe_ray_rotation(frame)`; hits = emission +
  albedo (base × (1 − metallic)) × (every directional light behind a shadow ray (each workgroup lists them in slot order) + last frame's
  volumes' irradiance + environment beyond them); back faces −0.2 t; misses the sky's cube else the volume's environment), update (a
  workgroup per probe; borders mirror interior texels; **classification**: irradiance alpha = 0 when > `RENDERER_PROBE_BACKFACE_FRACTION`
  0.25 of the rays met back faces, not blended). Shading: `probe_volumes_irradiance()` in gfx/renderer/probes.glsl (8 probes × trilinear ×
  backface weight × Chebyshev³ × state, crushed below 0.2; volumes in slot order by coverage, fading over half a spacing; no probe on →
  the volume gives nothing) replaces the environment's diffuse by coverage (same bits without volumes); debug view `PROBE_VOLUMES`.
  **Path tracer**: `ViewDescription::path_tracing` (with a tracer): renderer_path.glsl after the shade, ≤ RENDERER_PATH_BOUNCES 8, roulette
  after 3, NEE of every light slot (+ shadow ray; physical sun dimmed), diffuse or GGX-VNDF lobe by albedo, **interpolated vertex normals**
  (cofactor matrix; origins along the face normal); accumulation R32G32B32A32 history reset on view constants/record uploads/sky change;
  `ViewOutputs::path_accumulation/path_samples/probe_irradiance/probe_distance`, statistics `probes_updated`, `probe_atlases_cleared`.
  Facts: DDGI probes beside thin one-sided walls leak around their edges (relocation not built; tests use solid walls); the G-buffer's
  8-bit base color makes real-time shading differ from full-precision paths by up to half a step (tests use 8-bit colors); 128 paths left
  a 2.6 % per-pixel standard error (furnace test uses 512). Tests probe_test.cpp (6 CPU), probe_gpu_test.cpp (11 × 2 GPUs, both tracers on
  the RTX), references probe_volumes_shaded/_irradiance, path_traced; allocation test path traces with a volume.
- **Renderer R11a as built (2026-12-26)** — docs/render-design.md §E "R11a as built". `ViewDescription::anti_aliasing`
  (`AntiAliasingMethod` NONE/TEMPORAL) and `render_scale` ((0, 1], `render_extent()`); `temporal_jitter(frame, scale)` Halton (2, 3)
  from index 1, `jitter_phases()` 8/s² ≤ 64, applied as J · VP (pixel center samples (pixel + 0.5) − jitter), `GpuView::jitter_x/y`;
  previous VP unjittered; path-traced/capture/shadow views never jitter. Resolve writes **motion** (`ViewOutputs::motion`, RGBA16F,
  render px: unjittered place − last frame's place via `previous_model`; background by direction). **renderer_temporal.comp** (SHADED
  only, not path-traced; `ViewOutputs::temporal` RGBA16F at the view's extent = history `TEMPORAL_HISTORY`): 3 × 3 Gaussian in OUTPUT
  pixels (RENDERER_TEMPORAL_FILTER_DEVIATION 0.4) × 1/(1 + luma) (Karis: the pass averages T(c) = c/(1 + c) exactly — tests compare in
  T), nearest-depth motion, Catmull-Rom 5 taps, YCoCg clip (γ 1.25), share mix(0.1, RENDERER_TEMPORAL_RESAMPLED_BLEND 0.4, distance of the
  history read from a texel center) × nearest weight. **Dynamic resolution = A13 done by the renderer**: images keep the view's extent,
  passes work in the render-extent corner (constants = render extent; `set_render_area()` viewport/scissor in the visibility and
  software-merge passes; pyramid writes every level of the view extent's image; tile buffers sized for the view; software raster buffer
  sized for the view, laid out by the render extent; SSR reads last frame's color in last frame's render extent (push history_width/
  height); traced/path sizes from the constants; geometry LOD in render px; last frame's pyramid only if the render extent is unchanged)
  → a scale changing every frame compiles/allocates nothing; output pass upsamples a smaller color bilinearly within its corner (SHADED)
  or nearest (debug). The graph's global render scale is refused (it would shrink shadow maps). Found: σ 0.5 render-px filter = blur
  (converged ≈ one sample; upscaling < bilinear); a resampled history blurs (½ px/frame worst), whole-pixel motion does not. Tests
  temporal_gpu_test.cpp (12 × 2 GPUs incl. a 96 × 64 view at 0.5 = a 48 × 32 view at 1 to the bit through screen-space, ray-traced and
  path-traced configurations), allocation test with a scale changing every frame, reference temporal_upscaled.png. Test helpers:
  ImageReader::words()/bytes() (lit_reader.hpp). Gotcha: a template `run(renderer, Reads&&)` beats `run(renderer, std::uint32_t)` for
  an int literal (named run_frames); the plan key includes each history's final state, so a changed declaration costs two compilations.
- **Renderer R11b as built (2026-12-26)** — docs/render-design.md §E "R11b as built". R11 split in three: R11a (TAA), **R11b** (post chain,
  HDR outputs), **R11c** (depth of field, motion blur). Partition `gfx.renderer:post` = CPU references of every shader operation
  (tonemap_aces_fitted/agx/pbr_neutral, encode_srgb/pq, decode_pq, display_mapping (BT.2390 EETF), bt709_to_bt2020, encode_output,
  grading_shaper/unshaper (log2 over [2^−15, 2^8], 23 stops), identity_grading_lut, graded, luminance, exposure_bin,
  metered_log2_luminance, target_ev100, adapted_ev100, vignette_factor, grain_noise). Enums Tonemapper {NONE, ACES_FITTED (default = the
  earlier bits), AGX, PBR_NEUTRAL}, OutputEncoding {SRGB, HDR10 (A2B10G10R10_UNORM, BT.2020 + PQ), SCRGB (RGBA16F, nits/80)}, ExposureMode
  {MANUAL, AUTOMATIC}; constants RENDERER_EXPOSURE_BINS 256/_WORDS 4, bloom levels 6/8, paper white 203, peak 1000, grading LUT 32/64/2,
  DEFAULT_FRAME_SECONDS. ViewDescription += exposure_mode, automatic_exposure, tonemapper, bloom, lens, grading, display; ViewOutputs +=
  exposure (4 floats: exposure, EV100, target, valid — history), exposure_histogram, bloom; `Renderer::set_frame_time()`,
  `output_format(encoding)`; Scene grading LUTs (`add_grading_lut(span<const float>)` → GradingLutHandle, `remove_grading_lut`,
  `grading_lut_ready`, uploaded in pieces through the geometry staging: GeometryTarget::GRADING_LUTS; a view grades once whole; a removed
  LUT is refused at add_view/update_view and at declare). Passes per SHADED view: histogram clear (transfer) → renderer_exposure.comp mode
  0 (16 × 16 shared bins) → mode 1 (one invocation, fixed order) → renderer_bloom.comp (mode 0 first down with Karis weights, 1 down, 2 up;
  valid corners max(1, shown >> (l + 1)), shown = render extent or the temporal output's extent) → renderer_output.comp (CA → bloom mix →
  × exposure → vignette → grain → LUT → tonemap + sRGB or HDR mapping + encode; 24-word push). Defaults reproduce R11a's output pass: every
  earlier reference unchanged. Unsupported output formats → BackendCapabilityError (check_view_resources). Tests post_test.cpp (7 CPU),
  post_gpu_test.cpp (11 × 2 GPUs; reference post_processed.png), allocation test with every effect + HDR10 + changing render scale.
  Gotcha: a new GeometryTarget enumerator needs its EnumeratorName (the traits' static_assert names it); shader_records' constant table is
  a fixed-size std::array (count the entries).
- **Renderer R11c as built (2026-12-26)** — docs/render-design.md §E "R11c as built". Depth of field and motion blur after temporal
  anti-aliasing, on the shown picture (view-sized images, valid in the shown corner; depth and motion read at the render pixel under each
  shown pixel). `DepthOfFieldDescription` {f_number (0 = off), focus_distance, sensor_height, maximum_radius ≤ 32}: thin lens,
  `focal_length()`, `circle_of_confusion_scale()`, `circle_of_confusion()` (gfx.renderer:post; signed, clamped; background = the scale);
  distances from the projection's z/w rows; renderer_depth_of_field.comp mode 0 circles (RG32F: circle, distance) → mode 1 tiles of 32
  (workgroup a tile, shared reduction) → mode 2 gather: 48 Vogel-disk samples from `depth_of_field_disk()` (records.cppm, doubles) written
  into records.glsl as `RENDERER_DEPTH_OF_FIELD_DISK` (CPU = GPU floats); background circle limited to the pixel's own, foreground (2 %
  nearer) with opacity Σ w R²/n; copy under half a pixel; orthographic refused. `MotionBlurDescription` {shutter (0 = off), maximum_radius ≤ 32}:
  McGuire 2012, V = motion × shutter/2 × shown/render, tiles of 32 (longest V, first pixel on ties), 3 × 3 dominant, 15 samples (middle
  skipped), soft depth over 2 %, copy when |V|² < ¼ (still pictures unchanged to the bit). ViewOutputs += circles_of_confusion,
  depth_of_field, motion_blur. Tests: blur_gpu_test.cpp (10 × 2 GPUs: CPU references of both gathers, thin lens, in-focus/spill,
  smear/still foreground, upscaled view, refusals, reference lens_blur.png, measurement), post_test thin lens, include test reads the disk
  back. Measured 1080p: RTX 1.27 ms, Intel 19.8 ms (the DoF gather 15.5: half-resolution gather is a follow-up for R14).
- **Renderer R12a as built (2026-12-27)** — docs/render-design.md §E "R12a as built". R12 split in four: **R12a** transparency, R12b
  extended materials (clearcoat, sheen, anisotropy, iridescence; then transmission, volume, dispersion), R12c particles and decals,
  R12d volumetrics. **Depth peeling** (chosen over forward per-object sorting, weighted blended OIT, k-buffers): `ViewDescription::
  transparency` (`TransparencyDescription{layers}`, DEFAULT_TRANSPARENCY_LAYERS 4, ≤ RENDERER_MAXIMUM_TRANSPARENCY_LAYERS 8). BLEND
  instances go to transparent lists 4/5 (single/double-sided) of the cull pass that tests every instance (counts at
  RENDERER_TRANSPARENT_LIST_COUNTERS 20/21, `RendererCounter::TRANSPARENT_DRAWS` 19), never drawn by phase 1, not VISIBLE, no bits,
  skipped by shadow views (cull + virtual cull); `Scene::traced_instances` leaves them out (material slot `blend`; BLEND↔other = a trace
  change); refused on virtualized geometry. Per layer k: peel (renderer_transparency_peel.frag: nearer than the opaque depth, strictly
  farther than layer k − 1) → the opaque resolve (ResolvePush::coverage = opacity; empty pixels write the coverage only) → the opaque
  shade pipelines (UNLIT + STANDARD tiles) → renderer_transparency.comp mode 0 accumulation (R32G32B32A32: rgb += T α c, T ×= 1 − α;
  later layers skip uncovered pixels); mode 1 composite = rgb + T × opaque, **scene motion + scene depth** (the first layer's where its
  coverage ≥ RENDERER_TRANSPARENCY_MOTION_COVERAGE 0.5, else the opaque surface's: TAA and motion blur read them —
  `ViewOutputs::motion` is that), reactive mask = 1 − T − (followed ? α0 : 0); TAA current share ≥ reactive (3 × 3 max) ×
  RENDERER_TEMPORAL_REACTIVE_SHARE **1.0**. Layers: no SSAO/SSR/traced shadows, contact shadows on the layer depth, no VT feedback; not in
  captures or path-traced views; DoF reads the opaque depth. Debug view TRANSPARENCY_LAYERS (shaders see SHADED until the composite).
  ViewOutputs opaque_color, reactive, transparency_layers, layer_visibility/depth/color/coverage[8]; ViewCounters::transparent_draws.
  Measured 1080p, 4 layers: Intel 15.5 ms, RTX 1.03 ms. Tests tests/renderer/transparency_gpu_test.cpp (13 × 2 GPUs), references
  transparency.png + transparency_layers.png. Found: following only the opaque motion left TAA 2.45× one sample's error on moving bars,
  and TAA picks its motion by the nearest neighbor's depth, so the composite must write the matching depth too.
- **Renderer R12b1 as built (2026-12-27)** — docs/render-design.md §E "R12b1 as built". R12b split: **R12b1** layered reflection models
  (this), **R12b2** transmission, volume, dispersion. `MaterialDescription` += `ClearcoatDescription`, `SheenDescription`,
  `AnisotropyDescription`, `IridescenceDescription`, `extension_textures` (12 `ExtensionTextureSlot`s; TRANSMISSION/THICKNESS refused
  until R12b2; WORLD_XZ refused). Material record 192 words (core 64 unchanged + `GpuMaterialExtension` at
  `RENDERER_MATERIAL_EXTENSION_WORD` 64, its texture slots at +32), flag field `extensions` (`MaterialExtension` bitmask). A STANDARD
  material using a coat, sheen, anisotropy or iridescence is **`ShadingModel::EXTENDED`** in its record (GPU-only: descriptions refuse it;
  specular textures alone stay STANDARD); `Scene::extended_materials()` counts live ones. EXTENDED tiles (`RendererCounter::EXTENDED_TILES`,
  `RENDERER_SHADING_MODELS` 4) shaded by **`renderer_shade_extended.comp`** (= `renderer_shade.glsl` + `#define RENDERER_EXTENDED_SHADING`;
  `renderer_shade.comp` the same body without it); the comparison sampler moved to specialization constant 7 (`SHADOW_SAMPLER`: ShadePush was
  at 128 bytes; `extension` added). G-buffer target **RENDERER_EXTENSION_FORMAT** (RGBA32_UINT: sheen rgb+roughness unorm8; coat, coat
  roughness, anisotropy, iridescence unorm8; coat normal and anisotropy tangent as 12-bit octahedral snorm pairs with the film thickness's
  half bits in their top bytes), declared only while the scene holds an extended material (`ViewOutputs::material_extensions`), also per
  transparency layer. Lobes: coat GGX F0 0.04 (own normal map + roughness with specular AA); sheen Charlie + Neubelt V, albedo E in the DFG
  table's **blue** channel (64² midpoint grid, **clamped at 1**: smooth sheens at grazing views integrate above 1 with either visibility);
  anisotropic GGX (αt = α + (1 − α)s²) with Heitz visibility, bent normal for the environment; Belcour–Barla thin film at n·v (product not
  floored at 1e-5: a film of no thickness then reflects the base's F0 exactly). **Albedo scaling** (OpenPBR) under coats (1 − c·E_c, E_c from
  the DFG table — glTF's 1 − c·F_c lost up to 76 % at grazing angles of rough coats) and sheens (1 − max·max(E(v), E(l))): white furnaces
  stay 1. Debug view MATERIAL_EXTENSIONS. CPU reference in gfx.renderer:shading (sheen_distribution/visibility/albedo/albedo_entry,
  anisotropic_distribution/visibility/alpha, clearcoat_fresnel, film_sensitivity, thin_film_fresnel). Tests: ExtendedShadingTest (5 CPU),
  SceneMaterialTest + 1, Gpu/ExtendedMaterialTest (8 × 2 GPUs in lighting_gpu_test.cpp: every extended pixel vs the CPU from the read-back
  G-buffer + extensions within 1 % — largest 0.10 % —, furnace, specular textures, the target's lifetime, transparent coats, anisotropy
  rotation, pictures extended_materials(_debug).png, measurement), LitReader reads `material_extensions`; DFG test checks the sheen channel;
  references/material_extensions.png. Mutations: scratchpad r12b_mutate.py.
- **Renderer R12b2 as built (2026-12-27)** — docs/render-design.md §E "R12b2 as built". `MaterialDescription::transmission`, `volume`
  (`VolumeDescription {thickness (instance units, scaled per axis), attenuation_distance, attenuation_color}`), `dispersion` (20/Abbe);
  TRANSMISSION/THICKNESS slots accepted; a STANDARD material with transmission is EXTENDED (`MaterialExtension::TRANSMISSION` 1<<5, VOLUME
  1<<6, DISPERSION 1<<7) and transparent for the cull (BLEND or TRANSMISSION; slot `blend` too: not traced, no shadows, refused on
  virtualized geometry); `Scene::transmissive_materials()`. Extension block words 72–96 (transmission, thickness, attenuation distance +
  color, dispersion). **Shade push constants were full**: `ies_tables` and `instances` became specialization constants 8 `IES_TABLES` and
  9 `INSTANCES` (shade pipelines made after the scene's buffers), freeing `transmission` + `transmission_levels`. Layers' resolve writes
  `RENDERER_TRANSMISSION_FORMAT` (R16G16_SFLOAT: factor, thickness) and coverage 1 for transmissive pixels; pass "renderer: transmission
  levels" (renderer_transmission_levels.comp, a pass per level: copy then 2×2 means, odd edges 3) of the opaque color when the scene holds a
  transmissive material and layers are drawn (`ViewOutputs::transmission_levels`). EXTENDED shading: diffuse × (1 − transmission) +
  transmission × (1 − metallic) × (1 − specular albedo) × base × Beer–Lambert × levels at the refracted ray's exit (refract(−v, n, 1/ior),
  thickness), level log2(width) × roughness × clamp(2 ior − 2, 0, 1); dispersion iors ∓ (ior − 1) × `RENDERER_DISPERSION_SPREAD` 0.025 ×
  dispersion (red smaller). CPU references in gfx.renderer:shading (transmission_roughness/level, volume_attenuation, dispersion_iors,
  refracted). Deviations: no punctual light through surfaces; only the opaque scene seen through; off-screen rays read the edge. Tests
  TransmissionShadingTest (CPU), Gpu/TransmissionTest (7 × 2 GPUs: index 1 exact + the specular lobe's share vs the CPU's DFG, volume, Snell +
  dispersion vs CPU within 9.2e-4 on a wall of steep triangle waves, every rough pixel vs CPU-made levels, layers only, picture
  transmission.png, measurement), allocation test with a dispersive sphere. Mutations: scratchpad r12b2_mutate.py.
- **Bridge `gfx.platform.graphics`** (P5; `source/platform_graphics/`, target `gfx::platform_graphics`,
  re-exports gfx + gfx.platform, built with the platform library): `swapchain_description_for(window, base)`,
  constexpr `requires_swapchain_recreation(event, window)` / `(status)`, **`WindowSwapchain`** (owns swapchain
  + semaphores: acquisition semaphores image_count + 1 to start with, **returned through the device Deleter**
  (present() enqueues a deletion setting the semaphore's bit in a shared `atomic<uint64_t>` mask (shared_ptr:
  deletions run on any thread that collects, after the object may be gone); acquire() reclaims the bits,
  collects the deleter when none is free, adds one while the GPU is further behind than ever (≤ 64), else
  `Deleter::flush()`; InvalidUsageError when every one belongs to a frame never presented), rendering
  semaphores one per image; acquire() → nullopt when minimized/zero area/timeout; recreates on framebuffer
  resize, SUBOPTIMAL/OUT_OF_DATE (retry once), new swapchain on SURFACE_LOST; `recreation_count()`).
  **Fix 2026-11-01** (no public API change): until then a semaphore was recycled when its image came back,
  but with FIFO on the NVIDIA laptop GPU, while other work keeps the GPU busy, an image comes back the frame
  after it was presented (index sequences like `0 0 0`), so the next acquisition got the semaphore the frame
  before last still waited on: VUID-vkAcquireNextImageKHR-semaphore-01779, and PhysicsSandbox.Tour hung in a
  full parallel run. Reproduced with a light FIFO loop while another process presented heavy frames (5
  messages in 1500 frames; 0 after the fix in 3 rounds), or another device in the same process (1 run in 4).
  Tests: **gfx_window_swapchain_tests** (6, fake GPU + fake window: scripted image order, GPU lag, pool growth,
  flush past 64, failed acquisition, recreation, never-presented frames; the first fails with the old code:
  30 early reuses), `PresentationTest.FramesPacedLikeTheExamplesStayValidWhileAnotherDeviceKeepsTheGpuBusy`
  (× 4; 3 s each). Fakes added to fake_backend.cppm: FakeGpuProgress, deferring FakeDeleter (collect/flush/
  flushes), FakeSemaphore, FakeQueue (records waits + presents), FakeSwapchain (NextImage script, acquisitions
  with the GPU's submitted/completed counts), FakeDevice::fake_queue/complete_submissions/set_swapchain_images/
  last_swapchain/semaphores_created, wait_idle completes everything (device_test's unimplemented-operation
  example is now create_fence). Rendering semaphores stay per image (validation layers accept their reuse once
  the image is acquired again; VK_KHR_swapchain_maintenance1 present fences would make that exact).
- **Backend factory** (`gfx.backend_factory`, re-exported by `gfx`): `backend_availability()`,
  `available_backends()`, `create_instance(BackendKind, InstanceDescription)`; each backend module
  exports `unavailable_reason()` + `create_instance()`; CMake options `GFX_BACKEND_{VULKAN,NULL,
  DIRECT3D12,METAL}` → `GFX_WITH_<NAME>_BACKEND`.
- **Handle tables** (in core since P0): module `gfx.core.slot_table` (std only): `SlotTable` lock-free
  lookups, mutex on insert/remove, chunks of 4096, FIFO reuse past a threshold; `gfx.core.handle_table`:
  `HandleTable<Tag, Record>` (private HandleIssuer, constructed with a `BackendIdentity`) find/get
  (InvalidHandleError)/insert/remove/for_each. Not in the `gfx.core` umbrella (backend utilities).
- **Core library (P0 of the platform work, 2026-10-15)**: `source/core/`, target `gfx::core` (`gfx_core`),
  namespace `gfx`, modules `gfx.core` (umbrella) = `gfx.core.enums` (machinery: EnumeratorName,
  EnumerationTraits, Described/Bitmask/Sequential/**Backend**Enumeration concepts, ENUMERATOR_COUNT,
  bitmask operators, to_string, **from_string** (sequential + bitmask "A | B"/NONE/0x..), formatter,
  exported `gfx::enumeration_verification::verify` used by every library's enums file; shared
  enumerations ValidationLevel, MemoryDomain, NativeWindowKind, and since U4 (user decision 2026-10-18)
  **Key, KeyCode (+ KEY_CODE_NON_PRINTABLE_FLAG), KeyModifier, MouseButton(Mask), CursorShape** (namespace gfx;
  gfx.platform.enums re-names them with using-declarations); constants HANDLE_*, NAME_HASH_*,
  DEBUG_BUILD, DEFAULT_VALIDATION_LEVEL, WAIT_INDEFINITELY; `GFX_DEBUG_BUILD` is a PUBLIC definition of
  gfx_core), `gfx.core.errors` (Error with **BackendIdentity** {library, name} — implicit from any
  BackendEnumeration (traits give `BACKEND_LIBRARY`: graphics "gfx"), `== BackendKind::X` works, message
  origin "[gfx::VULKAN]"/"[gfx]"; BackendCapabilityError, InvalidUsageError, InvalidHandleError,
  OutOfMemoryError, BackendApiError; protected helpers `suggestion_line`, `indented`), `gfx.core.handles`
  (HandleKey, HandleIssuer, Handle<Tag> (Tag needs NAME), concept TaggedHandle, **Identifier<Tag>**:
  consteval FNV-1a `name_hash`, `from_name` at run time, formatter "Action(0x1A2B3C4D)", concept
  TaggedIdentifier), `gfx.core.types` (Version, Extent, Offset, Rectangle, Vector2),
  `gfx.core.native_window` (**NativeWindowHandle**: std::variant<monostate, Win32/Xlib/Xcb/Wayland/
  Cocoa(+metal_layer)/WebCanvas handles>, integers only, kind() from the index). Graphics keeps its
  module names: `gfx.enums` / `gfx.handles` / `gfx.errors` re-export the core modules (graphics errors
  left: DeviceLostError, ShaderCompilationError, ShaderLayoutMismatchError); `gfx` re-exports
  `gfx.core`; `SwapchainDescription::window` and `surface_support()` take NativeWindowHandle (graphics
  `NativeWindow` removed); target alias `gfx::graphics`.
- **Vulkan backend as built** (`source/graphics/backends/vulkan/`, module `gfx.backends.vulkan`): partitions
  `:common` (result names, check/throw), `:translation` (to_vulkan/from_vulkan for every enum),
  `:instance` (VulkanInstance, VulkanPhysicalDevice, PhysicalDeviceCapabilities), `:device` (records,
  HandleTables, NativeQueue, VulkanQueue, VulkanDeleter, BindlessTable, VulkanDevice), `:pipelines`
  (set/pipeline layouts); implementation units per area (device, queue, bindless, layouts,
  synchronization, resources, pipelines, commands, diagnostics); classes only one unit needs are
  declared in that unit (defect 7). volk (fetched, `vulkan-sdk-1.4.350.0`; per-device VolkDeviceTable;
  debug-utils through the global pointers); VMA 3.4 (plain TU `vma_implementation.cpp`); Vulkan 1.3
  required; cost-free features enabled automatically, RT/ray query/mesh/VRS/conservative/sparse/
  GPU_CRASH_MARKERS (NV checkpoints only) on request. Several gfx queues may share one native queue
  (mutex + progress timeline per NativeQueue; deleter keyed on each native queue's submitted value).
  Barriers: stages masked to the device and the queue type, accesses filtered to their stages.
  Records hold `PipelineState` (atomic VkPipeline + status: async compile, hot reload) and
  `CommandBufferStatus` (a stale handle during recording poisons the buffer; submit refuses it).
  CPU-written memory (HOST_UPLOAD, DEVICE_LOCAL_HOST_VISIBLE) is required HOST_COHERENT.
  RenderDoc in-application API in a plain TU (`renderdoc_capture.cpp`, `<windows.h>`); device loss →
  DeviceLostError with the breadcrumb label chain + `VK_EXT_device_fault` report file.
  **Shared hardware queues** (user: document + detect + throw): on a GPU with one queue (Intel UHD)
  every queue type shares it, so a submission waiting for a value only a later submission to the same
  hardware queue signals would deadlock. Detection (≥ ValidationLevel::CREATION): `TimelineSignals`
  (owned by each timeline semaphore, pointer in its SemaphoreRecord: largest value submitted batches
  promise) + `NativeQueue::unresolved_waits` (waits nothing had signaled or promised when submitted;
  pruned when reached). `VulkanQueue::order_timeline_batches()` simulates the batches (waits before
  signals) and refuses a signal of **exactly** the value of an unresolved wait (the certain case: a
  greater value is accepted, a smaller one from elsewhere may release the wait) — InvalidUsageError
  for the same gfx queue, BackendCapabilityError across queues sharing hardware;
  `record_timeline_batches()` after the submission. Documented on `Queue` (Doxygen) and in README.
- **SPIR-V tools** (`gfx.shader_tools`, `source/shaders/`): `reflect_spirv()` (SPIRV-Cross C API),
  `compile_shader()` / `shader_dependencies()` (glslang C API, Debug only; Release does not link
  glslang). `gfx_add_shaders()` (`cmake/GfxShaders.cmake` + `scripts/GfxEmbedSpirv.cmake`):
  glslangValidator, depfiles, `-g` in Debug, generated module with `<name>_spirv` arrays and
  `ShaderModuleDescription` constants (Debug adds source path, defines, include directories). HLSL
  through glslang (DXC deferred).
- **Platform library (P1 as built, 2026-10-15)**: `source/platform/`, target `gfx::platform`
  (`gfx_platform`, option `GFX_BUILD_PLATFORM` ON), namespace `gfx::platform`, `import gfx.platform;`
  (re-exports gfx.core). Modules: `gfx.platform.enums` (generated tables, moved to core in U4: `Key` = USB HID usages, sparse
  enumeration; `KeyCode` = code points / `KEY_CODE_NON_PRINTABLE_FLAG | HID`; PlatformBackendKind {SDL3,
  GLFW, WINDOWS, XCB, COCOA, WEB} with BACKEND_LIBRARY "gfx::platform"; PlatformFeature, WindowMode,
  WindowFlag, SurfaceApi, CursorShape (`I_BEAM`: TEXT is a windows.h macro), CursorMode, MouseButton(+Mask),
  KeyModifier (SHIFT/CONTROL/ALT/SUPER combined), GamepadButton/Axis/Type, HatPosition, TouchDeviceType,
  EventType, EventWaitMode; constants; `using gfx::operator|` etc. so ADL finds the bitmask operators),
  `gfx.platform.handles` (Window/Monitor/Cursor/Gamepad/Joystick/TouchDevice handles,
  ActionIdentifier/BindingContextIdentifier, PlayerIdentifier slot, literals `_action`/`_context`),
  `gfx.platform.interface` partitions `:platform_object` (PlatformObject : HandleIssuer, mirrors
  BackendObject), `:event` (payload structs with static `TYPES`, `EventPayloadVariant` = std::variant,
  consteval `event_payload_index`, `EventPayload<TYPE>`, `Event::make<TYPE>` / get_if / as / visit /
  text / with_text, ≤ 64 bytes trivially copyable; `CodePoints`/`code_points()`/`is_valid_utf8()`;
  `EventSpan`, `EventQueue` reused per pump with a text buffer), `:image` (ImageData RGBA/PNG,
  `decode_image()` with stb_image 2.30 fetched by URL + SHA-256, PNG only, `STBI_NO_STDIO` in the GMF),
  `:monitor`, `:cursor`, `:window` (thread-safe size/framebuffer/scale/minimized/native handle via atomics;
  backends call update_*; `validate_window_description()`), `:input_devices`, `:platform` (Platform:
  pump = thread check → deferred releases → pushed events → backend `pump(mode, timeout)` → events pushed
  while waiting → drop events of dead windows; watchers called during the pump (RAII `EventWatcher`, weak
  lifetime token, removal during dispatch deferred, re-entrant pump refused); `push_event`/`wake` from any
  thread; `defer_release(HandleKey, fn)` for backends; protected `emit`, `require_platform_thread`,
  `release_deferred`), `gfx.platform.backend_factory` (no backend built yet: every kind reports why).
  Tests: tests/platform (fake platform module + implementation unit; 31 tests) and 4 compile-failure tests.
- **Input system (P2 as built, 2026-10-15)**: module `gfx.platform.input` (`source/platform/input/`,
  re-exported by `gfx.platform`), partitions `:binding` (InputSource {InputSourceKind, code}; `Binding`
  {BindingKind BUTTON/CHORD/GAMEPAD_CHORD/MOUSE_AXIS/COMPOSITE_AXIS/COMPOSITE_2D/STICK, 4 sources,
  modifiers + exact, dead zone, curve, invert, scale, swizzle, normalize, trigger DOWN/HOLD/TAP + time};
  constexpr builders `single`, `chord`, `gamepad_chord`, `composite_axis`, `composite_2d` (normalized),
  `stick` (y flipped: up positive), fluent `with_deadzone`/`with_curve`/`inverted`/`scaled`/`swizzled`/
  `normalized`/`held_for`/`tapped_within`; `bind(action, binding|input)` → ContextBinding), `:schema`
  (ActionDefinition/ContextDefinition hold **names**, identifier() hashes them; ContextDescription
  {priority, consumes_input = true, blocks_lower_contexts, reads_keyboard_during_text_input};
  consteval `action()`, `actions()`, `context()`, `make_input_schema()` → `InputSchema<A, C, B>` (converts
  to `InputSchemaView` of spans); `check_binding()`, `check_input_schema()` → InputSchemaCheck (indices),
  `describe_input_schema_problem()`, `validate_input_schema()`; compile errors are calls to non-constexpr
  `input_schema_error_<problem>()` functions — GCC prints the function name and the schema line, not
  argument values), `:frame` (InputFrame: is_action_pressed / was_action_just_pressed /
  was_action_just_released / get_action_value / get_action_value_2d / action_state (pressed_duration),
  player last (default 0), raw keys/key codes/modifiers/mouse/per-player GamepadState,
  captured_binding(); unknown action or player → InvalidUsageError; non-exported ActionTable shared by
  frames), `:event_channel` (SPSC slots with one atomic flag each, overflow kept on the producer side,
  `send()` every pump), `:input_system` (InputSystem: constructed directly (no factory); `update(events[,
  now])` → double-buffered frame; `activate_context(context, player)` → RAII ContextActivation (weak
  lifetime token); add_context; assign_keyboard_and_mouse / assign_gamepad (AUTOMATIC on first event of
  a gamepad) ; set_text_input_active; bindings / rebind(BindingSlot) / add_binding / remove_binding /
  reset_bindings / find_bindings_using; capture_next_binding (captured press does not reach actions);
  save_bindings / load_bindings (all or nothing, every problem with its JSON path); pimpl
  InputSystemState in input_system.cpp). Evaluation: sticky presses (down or pressed during the frame),
  contexts by priority then latest activation, per-source consumption, blocking contexts, held chords
  hide their key from single-key bindings (Ctrl+S ≠ S), largest magnitude wins, BUTTON pressed from
  actuation_threshold, axes pressed when non-zero, focus lost releases keys and buttons. Saved format
  `{"format": "gfx.input.bindings", "version": 1, "players": [{"player", "bindings": [{"context",
  "action", "bindings": [{"kind", "sources": [{"KEY": "SPACE"}], ...non-default fields}]}]}]}`, only lists
  differing from defaults, unnamed key codes "U+20AC", unknown fields are errors. JSON parsing: nlohmann
  3.12 (`gfx_require_nlohmann_json()`: find_package else single header by URL + SHA-256) SAX parser in
  plain TU `json_reader.cpp` behind std-free `json_reader.hpp` (its headers cannot share a module unit
  with `import std`); writer in binding_storage.cpp. Enums added: ActionValueType, InputSourceKind,
  BindingKind, DeadzoneKind, ResponseCurve, TriggerKind, MouseAxis, GamepadAssignment, InputSchemaProblem
  (incl. MISSING_NAME, INVALID_TRIGGER_TIME, INVALID_RESPONSE_CURVE), BindingCaptureSource; constants
  DEFAULT_ACTUATION_THRESHOLD, MAXIMUM_BINDING_SOURCES, BINDING_STORAGE_VERSION. Deviations from the
  approved snippet C6 are listed in docs/platform-design.md A8 "As built". Tests: input_schema_test,
  input_system_test, binding_storage_test (every input name round trips), event_channel_test (real
  threads), test module `gfx.tests.input_support` (Events builder, GamepadIssuer : HandleIssuer);
  compile-failure tests InputSchemaRejects{DuplicateActions, UndeclaredActions,
  TwoDimensionalBindingsOnButtons, TriggersOnAxes}, CompositesNeedDigitalInputs.
  Gotcha: a helper named `quoted(std::string)` lost to `std::quoted` by argument-dependent lookup —
  named `json_string` instead.
- **SDL3 backend (P3 as built, 2026-10-16)**: module `gfx.platform.backends.sdl3` in
  `source/platform/backends/sdl3/` (PRIVATE file set; option `GFX_PLATFORM_BACKEND_SDL3` ON →
  `GFX_WITH_PLATFORM_SDL3_BACKEND`; the factory imports it under `#if`). Units: `sdl3_backend.cppm`
  (exports `sdl3::unavailable_reason()`, `sdl3::create_platform()`), internal partition `:internal`
  (Sdl3Platform, Sdl3Window, Sdl3Cursor, Sdl3InputDevices, records, translation declarations; every
  member `{}`-initialized), implementation units `sdl3_translation.cpp` (keys = HID scancodes, key codes
  pass through, modifiers, buttons, axes `/32767`, hats, cursors, `throw_sdl_error` → BackendApiError with
  SDL_GetError text), `sdl3_platform.cpp` (SDL_Init VIDEO|GAMEPAD, one platform per process via an atomic
  flag, monitors, clipboard text + PNG/BMP images, cursors, registries; table lookups only here and in
  the other .cpp units — defect 10), `sdl3_events.cpp` (pump; SDL event watch translates events SDL raises
  on the platform thread during a pump at once, copies skipped when polled in this pump or the next —
  SDL's poll stops at a sentinel; `SDL_WaitEventTimeout` in ms, rounded up; wake = registered user
  event), `sdl3_window.cpp` (created hidden then shown, FOCUS_ON_SHOW via SDL_HINT_WINDOW_ACTIVATE_WHEN_SHOWN,
  modes, icons with alternate images, per-window cursor applied on mouse enter, cursor modes, text input
  + IME hint; windows/cursors hold a weak lifetime token and refuse to work after the platform),
  `sdl3_input_devices.cpp` (gamepads/joysticks opened at start-up and on ADDED, reported once;
  rumble/LED capability checked → BackendCapabilityError). SDL headers come through `sdl3_headers.hpp`
  in each unit's global module fragment (C headers only: fine with `import std`).
  `gfx_require_sdl3()` (find_package SDL3 3.4, else URL release-3.4.10 + SHA-256
  12b34280...2785, SYSTEM, static, subsystems trimmed, `_gfx_exclude_from_modules(SDL3-static
  SDL_uclibc)` — SDL's C++ files otherwise rebuilt the std module with SDL's -Wundef).
  Interface changes: `WindowDescription::flags` default += FOCUS_ON_SHOW; `GamepadType::NINTENDO_GAMECUBE`;
  `Platform` watcher dispatch re-entrant (`m_dispatch_depth`, `m_added_watchers`, `settle_watchers()`);
  FakePlatform::emit_now. Tests: tests/platform/backends/sdl3 (gfx_platform_sdl3_tests, module
  `gfx.tests.sdl3_support`: sdl_window_identifier via HWND match, re-exports gfx.tests.backend_support), events injected with
  SDL_PushEvent, virtual gamepads via SDL_AttachVirtualJoystick (no windows in gamepad tests: SDL drops
  joystick input while windows exist without focus). **Clipboard**: test opt-in (`GFX_TEST_CLIPBOARD=1`);
  in Claude's sandboxed shell OpenClipboard fails with ERROR_ACCESS_DENIED (process in a job without UI
  restrictions; cause not identified) — the user must run it once.
- **GLFW backend (P4 as built, 2026-10-16)**: module `gfx.platform.backends.glfw` in
  `source/platform/backends/glfw/` (option `GFX_PLATFORM_BACKEND_GLFW` ON → `GFX_WITH_PLATFORM_GLFW_BACKEND`;
  `gfx_require_glfw()`: find_package glfw3 3.4, else URL glfw-3.4.zip + SHA-256 b5ec004b...a3e9, SYSTEM,
  static). Units: `glfw_backend.cppm` (unavailable_reason, is_active, create_platform), `:internal`
  (GlfwPlatform, GlfwWindow, GlfwCursor, GlfwInputDevices, records), `glfw_translation.cpp` (consteval
  KEY_TOKENS → GLFW_KEYS table with static_asserts; key codes via glfwGetKeyName; modifier sides from
  glfwGetKey; `check_glfw()` after calls: FEATURE_UNAVAILABLE/UNIMPLEMENTED/CURSOR_UNAVAILABLE →
  BackendCapabilityError, else BackendApiError; `clear_glfw_error()`), `glfw_platform.cpp` (glfwInit with
  hat buttons off, one per process, monitors by GLFWmonitor* list, clipboard text only),
  `glfw_events.cpp` (callbacks → `deliver()`: emit during a pump, `m_pending` EventQueue otherwise;
  `with_window` catches exceptions → `record_failure` → rethrown by the pump; process-wide monitor and
  joystick callbacks through `g_callback_platform`; pump loops until an event, `m_wake_requested` or the
  deadline), `glfw_window.cpp` (GLFW_NO_API, created hidden, hints; SHOWN/HIDDEN synthesized by
  show()/hide(); fullscreen through glfwSetWindowMonitor with the windowed place remembered; monitor() =
  largest overlap), `glfw_input_devices.cpp` (polled diff per pump; triggers (v+1)/2; GUID → USB ids),
  `glfw_native.cpp/.hpp` (plain TU: glfw3native.h + windows.h; win32/x11/wayland/cocoa_handles()).
  Factory: one backend active at a time (`active_backend()` via each backend's `is_active()`).
  Both pumps now wait until an event is emitted, a wake is requested or the deadline passes (spurious
  wake-ups from messages/events that become no gfx event). Tests: tests/platform/backends/
  platform_backend_test.cpp (parameterized over available_platform_backends(), 12 × 2),
  backends/glfw (feature set + messages; input via PostMessageW of WM_KEYDOWN/WM_CHAR/WM_MOUSEMOVE/
  WM_*BUTTONDOWN/WM_MOUSEWHEEL/WM_CLOSE to the hidden window — GLFW's window procedure handles them),
  backends/sdl3. `gfx_add_test` gained `MODULE_BASE_DIRECTORY` (backend_test_support.cppm compiled into
  each executable: a shared module library gave "import 'std' has CRC mismatch").
- **Interface additions in the Vulkan task**: `BufferDescription::sparse`; `BufferViewDescriptor` and
  `AccelerationStructureDescriptor` in the `DescriptorResource` variant.
- **Handles**: 32-bit (24-bit slot index, 8-bit generation from 1; 0 = null). Value private; users test,
  compare (`<=>`), hash (`std::hash`) and format (`std::formatter`: `Buffer(index 5, generation 3)`).
  `HandleKey` (constructible only by `HandleIssuer`) gates `Handle::create/index/generation` for backends.
  Concepts: HandleType, GraphicsHandle, ComputeHandle, TransferHandle, ResourceHandle. 21 handle kinds.
  User question answered: users never manage pools; a handle→native lookup is backend-internal (decide
  with the user when the Vulkan backend is implemented; no SlotPool unless necessary).
- **Errors** (`gfx.errors`, below handles because handles throw): Error (base, runtime_error; backend
  optional, operation, source_location) → BackendCapabilityError, InvalidUsageError, InvalidHandleError,
  OutOfMemoryError, DeviceLostError, BackendApiError, ShaderCompilationError (step 1);
  ShaderLayoutMismatchError planned for step 2. Message: `[gfx::VULKAN] Operation: problem\n  Reason/
  Suggestion/Details...\n  Location: file:line (function)`. std::expected for normal outcomes
  (swapchain acquire), WaitStatus for waits. Destructors never throw.
- **Enumerations** (`gfx.enums`): 61 enumerations, each with `EnumerationTraits<E>` (IS_BITMASK, NAMES)
  verified at compile time (order, uniqueness, single bits) **and against GCC's own spelling of each
  enumerator via __PRETTY_FUNCTION__**, which also proves no enumerator is missing. Bitmask operators
  only for bitmask enumerations; `to_string`; `std::formatter`; `ENUMERATOR_COUNT<E>`;
  `FORMAT_PROPERTIES` (bytes/block, block size, components, aspects, numeric type);
  `RESOURCE_STATE_SYNCHRONIZATION` (render graph: ResourceState → stages, accesses, layout, categories, writes).
- **Shader layouts — run-time, reflected from SPIR-V** (step 2b, user decision 2026-10-14, replacing the
  earlier consteval GLSL reflection, which commercial engines do not do): `ShaderLayout` is a run-time
  value (stage, bindings with set/binding/type/count/block size/image format/**name**, push-constant
  offset+size, inputs, outputs, workgroup size) that the backend fills by reflecting the module's SPIR-V
  (SPIRV-Cross, step 4) — the fake backend reads layouts registered by the test instead. Validation at
  pipeline creation, **called by backends** after resolving handles: `validate_compute_pipeline(layout,
  shader)`, `validate_graphics_pipeline(layout, vertex, fragment_or_null, description)` → check_* functions
  (stage, pipeline layout incl. push-constant byte range per stage, vertex attributes, color formats) →
  ShaderLayoutMismatchError. `validate_shader_module_description()` (one stage, entry point, SPIR-V magic,
  GLSL only in Debug). Pipeline layouts explicit (`PipelineLayoutDescription`, bindings may carry names)
  or derived: `Device::create_pipeline_layout_from({shaders})` → `ReflectedPipelineLayout` (owns set
  layouts + pipeline layout; one push-constant range covering all shaders; CONFLICTING_BINDINGS error).
  `PipelineLayout::definition()` (PipelineLayoutDefinition: LayoutBindings with names + ranges;
  backends build it with `make_pipeline_layout_definition()`), `find_binding(name)` → `BindingLocation`
  (look up once). `DescriptorSet::write(BindingLocation, resource)` checks type + array element;
  `write(index, resource)` unchecked. Push constants: `recorder.push_constants(const PipelineLayout&, data,
  offset)` (concept PushConstantData rejects pointers/spans; `push_constant_stages()` checks coverage and
  returns the stages of overlapping ranges). Kept from the compile-time design: Recorder<Q>/scopes.
- **Shaders**: SPIR-V is the input (`ShaderSourceFormat::SPIRV` default). Build-time GLSL→SPIR-V with a
  CMake function `gfx_add_shaders()` (step 4; full GLSL incl. #include). **Debug builds** also accept GLSL
  compiled at run time; **Release builds only load compiled SPIR-V** (user: "release mode should only use
  the compiled code") — `gfx::SHADER_HOT_RELOAD` (enums.cppm) from macro `GFX_SHADER_HOT_RELOAD` set PUBLIC
  for `$<CONFIG:Debug>` in source/CMakeLists.txt; no override option.
- **Shader hot reload** (Debug only; implementation step 4): `Device::poll_shader_changes()` (non-virtual;
  Release returns {} without reaching the backend; Debug calls protected `reload_changed_shaders()`),
  once per frame when no thread records; `ShaderModuleDescription::source_path` names the watched file;
  report `std::vector<ShaderReload>` (ShaderReloadResult RELOADED / COMPILATION_FAILED / LAYOUT_MISMATCH +
  message). Accepted rules: a reload is applied when the new code still fits the pipeline layouts of the
  pipelines using it (old code kept otherwise); pipelines rebuilt automatically behind the same handles;
  synchronous compile in poll.
- **Parallelism**: queues first-class (QueueRequest per type, fallback when no dedicated family);
  CommandPool per thread × queue family (externally synchronized, lock-free recording);
  **FrameCommandPools** (per thread: one pool per frame in flight, `begin_frame(N)` waits on the frame
  timeline for the frame that last used the pool, resets it, reuses its command buffers);
  **parallel rendering passes** (step 2b): `Recorder::begin_parallel_rendering()` → ParallelRenderingScope
  (`inheritance()`, `execute(parts)`, only execute inside the pass) and `RenderingPartRecorder` on
  SECONDARY command buffers (only in-pass commands; base class RenderingCommands shared with
  RenderingScope); RenderingInheritance = primary handle + pass index + formats + samples (Vulkan
  secondaries with inheritance, D3D12 command list per part, Metal parallel render encoder);
  Recorder rejects secondary command buffers, Recorder::execute_commands removed; Device creation
  functions and the backend handle table must be thread-safe (Step 3 slot-table design);
  `Recorder<QueueType Q>` zero-cost typed wrapper with requires-constrained methods (draw does not
  compile on a compute recorder); Queue::submit(batches) non-blocking with timeline semaphore
  waits/signals; binary semaphores only for swapchain; per-queue mutex; Deleter keyed on per-queue
  timeline progress.
- **Render graph enablement**: sync2-style barriers (memory/buffer/image, queue ownership transfer),
  ResourceState table, dynamic rendering via RAII scope, attachment descriptions, memory requirements +
  placed resources (aliasing), transient attachments, concurrent sharing, timestamp/statistics queries.
- **Modules**: `gfx` umbrella re-exports `gfx.core`, `gfx.enums`, `gfx.errors`, `gfx.handles`,
  `gfx.interface`, `gfx.backend_factory`, `gfx.shader_tools`. Interfaces: module `gfx.interface` with
  partitions in `source/graphics/interface/`. Backends: `gfx.backends.<name>` in PRIVATE file sets.
- **`import std;`** is used everywhere (user choice "b"), with the requested **warning comment** in
  `cmake/GfxImportStandardLibrary.cmake` (experimental CMake gate UUID `451f2fe2-a8a2-47c3-bc32-94786d8fc91b`
  for CMake 4.4; `-DGFX_IMPORT_STD_GATE=<uuid>` override). `.hpp` only where a module cannot serve.
- **Tests**: GoogleTest (built from source and linked statically on Windows) + CTest in parallel; every
  test case is its own CTest test (`gtest_discover_tests(... DISCOVERY_MODE POST_BUILD DISCOVERY_TIMEOUT 60)` —
  PRE_TEST wraps each test in a `cmake -P` launcher that debuggers would attach to; the timeout, see §8).
  Compilation-failure tests
  (`gfx_add_compilation_failure_test`, RESOURCE_LOCK on the build tree, regex on the diagnostic), a
  platform-macro collision check (`cmake/scripts/GfxCheckPlatformMacroCollisions.cmake`), toolchain
  conformance tests and toolchain **defect detectors** (pass while a GCC defect exists).

## 6. Toolchain defects found and workarounds (GCC 16 / MinGW)

1. **`import std` emits template static locals as strong symbols** (e.g.
   `std::__format::__write_escaped_unicode_part<...>::__replace_rep`) → "multiple definition" when two
   objects format strings. Workaround: `-Wl,--allow-multiple-definition` on the INTERFACE target
   `gfx::toolchain_workarounds` (linked PUBLIC by `gfx`). GMF `#include`s do not have this defect
   (verified). Detector: `CompilationFailure.ImportStdDuplicatesStaticLocals` (forced `-O0`; optimized
   builds fold that symbol away).
2. **`<windows.h>` cannot share a translation unit with modules** (with `import std` *and* GMF includes):
   it includes libstdc++ config and x86 intrinsics inside `extern "C"`. Workaround header
   `source/include/gfx/windows_headers.hpp` (includes `<cstdlib>` and `<x86intrin.h>` first) — include it
   before any `import`. Detector: `CompilationFailure.WindowsHeadersConflictWithModules`. Includes must
   come **before** imports (import-then-include fails).
3. GMF includes drop declarations the purview never names (defaulted `auto operator<=>` needs
   `std::strong_ordering`) — only relevant if switching away from `import std`.
4. MinGW `std::print` needs `-lstdc++exp` (in toolchain workarounds).
5. GCC reports `std::source_location::current()` of a multi-line call at its **last** line.
6. **A capturing lambda in an in-class constructor of a class declared in one module partition and
   defined in another** (RenderingPartRecorder: `:command_buffer` declares it as a friend) makes the
   defining partition's BMI unreadable ("failed to read compiled module cluster N: Bad file data").
   Workaround: private static `[[noreturn]]` helper (`RenderingPartRecorder::reject`). Detector:
   `CompilationFailure.LambdaInConstructorCorruptsModuleFile` (tests/toolchain/defects, 4 small files;
   `gfx_add_compilation_failure_test` gained a `MODULES` argument for it). Without the cross-partition
   declaration or without the lambda, the BMI is fine.
7. **GCC 16 ICE (segfault) at the end of the mem-initializer list** of a constructor defined in a module
   implementation unit, for a class declared in an internal partition, when it default-initializes a
   member of a class template specialization from another module that no initializer names (e.g.
   `FenceHandle m_handle;` in VulkanFence). Minimized: the template needs neither a constructor nor a
   default member initializer; `FenceHandle m_handle{};` in the class avoids it (as does declaring the
   class in the implementation unit — the workaround used in vulkan_synchronization.cpp). Detector:
   `CompilationFailure.MemberInitializerOfPartitionClassCrashesCompiler` (tests/toolchain/defects,
   member_initializer_*: 5 small files).
8. **glslang 16.2 `-gVS`** (NonSemantic shader debug info) emits invalid SPIR-V for vertex shaders'
   built-in gl_PerVertex block (spirv-val error): `gfx_add_shaders()` uses `-g`, and the run-time
   compiler disables NonSemantic debug info.
9. Backend sources use `-Wno-missing-field-initializers` (per file): Vulkan structs are initialized
   with designated initializers that leave most members zero.
10. **`HandleTable::find()`/`remove()` instantiated in a module interface** (inline or not), for a tag of
   another module (e.g. `gfx::platform::WindowTag`) with a record pointing to a class of the instantiating
   module, makes that module file unreadable for importers ("failed to read compiled module cluster N: Bad
   file data", "failed to load binding"). `insert()` alone is fine; a local tag or a record without the
   pointer is fine. Workaround: table lookups live in module implementation units (Vulkan backend .cpp,
   tests/platform/fake_platform.cpp; the SDL3/GLFW backends must do the same). Detector:
   `CompilationFailure.TableLookupInModuleInterfaceCorruptsModuleFile` (tests/toolchain/defects/
   table_lookup_*). Found by bisecting the fake platform with a script that stubs functions.
11. stb_image's `<stdio.h>` in a global module fragment conflicts with `import std` (vsnprintf linkage):
   define `STBI_NO_STDIO` before including it there. FreeType's headers include `<stdio.h>` too (no option to
   avoid it): FreeType is reached through a plain TU behind a std-free header (freetype_library.hpp). HarfBuzz,
   zstd and stb_truetype headers are fine in a GMF next to `import std`; msdfgen/msdf-atlas-gen (C++ headers) are not.
12. **A block-scope using-declaration of another module's enumeration in a consteval function of a module interface**
   (`using platform::GamepadButton;`) crashes GCC 16 while it writes the module file ("internal compiler error: in
   import_entity_module, at cp/module.cc:4361"). Inline (not consteval), or a using-declaration of a function, is fine.
   Workaround: name the enumeration in full (gfx.ui.platform's navigation_bindings::gamepad()). Detector:
   `CompilationFailure.UsingDeclarationOfImportedEnumerationCrashesCompiler` (tests/toolchain/defects/using_declaration_*).

13. **A handle (`gfx::Handle<Tag>`) whose tag one module declares, instantiated by a second module (`std::optional` members) and
   by a partition of a third** (a braced default initializer `ColliderHandle first{};` or a defaulted `operator==` of a struct
   holding one) makes the partition's module file unreadable ("failed to read compiled module cluster N: Bad file data"), and
   reading on, an implementation unit of that module may hit an internal compiler error in finish_member_declaration.
   Workaround: every physics handle explicitly instantiated at the end of source/physics/handles.cppm (`template class
   gfx::Handle<gfx::physics::WorldTag>;` …) so importers share one instantiation (defect 10 may have the same root cause).
   Detector: `CompilationFailure.HandleInstantiatedInSeveralModulesCorruptsModuleFile` (tests/toolchain/defects/
   handle_instantiation_*: handles, context, key partition, primary, importer). Found by bisecting manifold_cache.cppm.

14. **CMake 4.4.0-rc2: POST_BUILD gtest discovery scripts name no target** (GoogleTest.cmake writes no `TEST_TARGET`), so
   GoogleTestAddTests.cmake hashes "" and every test executable of a directory lists into one
   `cmake_test_discovery_e3b0c44298.json`: executables linking at once clobbered each other's listing ("string sub-command
   JSON failed parsing", the build stops) — seen in PH7 when tests/physics had six executables. Workaround: `gfx_add_test()`
   puts a directory's test executables in a Ninja link job pool of size 1 (`gfx_test_links_<md5 of the binary dir>`,
   `JOB_POOL_LINK`; POST_BUILD commands are part of the link step). Detector: `CMakeDefect.GoogleTestDiscoveryNamesNoTarget`
   (tests/toolchain/CMakeLists.txt + cmake/scripts/GfxCheckTestDiscovery.cmake: passes while the scripts lack TEST_TARGET).

15. **CMake on Windows: `file(REMOVE)` of a file another handle holds open fails silently** (no error, the file stays).
   GoogleTestAddTests.cmake removes an executable's `<target>_<hash>_tests.cmake` then appends what it lists, so a list read
   during the build (VS Code's CMake Tools refreshing its tests, a `ctest -N`) got a second copy: PH8's first Debug run counted
   1007 tests for 975 (Box3D and reference tests twice). Workaround: `gfx_add_test()` adds a POST_BUILD step before the
   discovery running cmake/scripts/GfxEmptyTestLists.cmake (glob `<target>_*_tests.cmake`, name checked by regex,
   `file(WRITE "")` — truncation works where deletion does not). Verified: relink with the list held open by
   `[System.IO.File]::Open(list, 'Open', 'Read', 'ReadWrite')` → one pass. Detector: `CMakeDefect.FileRemoveIgnoresHeldFiles`
   (WIN32 only; cmake/scripts/GfxCheckFileRemove.cmake: a file held by `file(LOCK)` survives `file(REMOVE)`).

16. **GCC 16: a unit importing `gfx.physics.gpu_xpbd:backend` that spells `std::vector`** fails ("failed to read compiled module
   cluster 389: Bad file data", "failed to load pendings for 'std::vector'") — seen in PF4 (2026-11-09) once the partition held
   new members; bisected: not the members (each removed in turn), the spelling (the same code with the parameter a template type
   compiles; HEAD's gpu_events.cpp never spelled it). Workaround: gpu_events.cpp names no `std::vector` (its radix sort is a
   template). **No detector yet** (not minimized; defects 10 and 13 may share its root cause).

17. **MinGW: `std::shared_mutex` takes about 900 ns to lock and unlock**, shared or exclusive, uncontended (libstdc++ on winpthreads'
   pthread_rwlock; `std::mutex` 8.5 ns, an SRW lock 10 ns; measured 2026-11-14). Workaround: `gfx::SharedMutex` (`gfx.core.shared_mutex`,
   SRW lock on Windows). Detector: `SharedMutexTest.UncontendedLocksTakeNanoseconds` (optimized builds, MinGW: passes while
   `std::shared_mutex` takes more than 200 ns; also requires SharedMutex under 100 ns).

18. **GCC 16 at -O2: jump threading miscompiles a loop nest that a goto from another branch enters** (stb_image's HDR loader: the
   run-length branch falls back with `goto main_decode_loop` into the flat loop). Even when the flat branch runs and the goto is
   never taken, rows past the first are written at twice their offset (out of the image: heap damage, garbage texels, results that
   change run to run). -O1 and `-fno-thread-jumps` are correct. Found 2026-12-01 by AM4.1's HDR import tests (Release only).
   Workaround: `-fno-thread-jumps` on source/assets/import/stb_image_codec.cpp. Detector:
   `CompilerDefect.JumpThreadingMiscompilesALoopEnteredByAGoto` (tests/toolchain/defects/jump_threading_loop_entered_by_goto.cpp,
   built at -O2 in every configuration; exits 0 while the rows read back wrong).

19. **MinGW: `std::filesystem::last_write_time` has whole seconds** (libstdc++ reads it through `_wstat64`, `st_mtime`): a file
   written twice within a second with the same size looks unchanged — the asset FileWatcher missed the AM9.1 basics example's
   second settings edit (found 2026-12-06), and the animation and Vulkan shader hot reloads compared the same way. Workaround:
   `gfx::file_stamp()` (`gfx.core.file_stamp`: GetFileAttributesExW, 100 ns). Detector:
   `StandardLibraryDefect.LastWriteTimeHasWholeSeconds` (tests/toolchain/defects/last_write_time_whole_seconds.cpp: three writes
   20 ms apart; exits 0 while every time read is a whole second).

20. **GCC on Windows: a compiled module file another process holds cannot be replaced** ("failed to write compiled module: File
   exists", the build stops; seen 2026-12-16 in build/release on a synthesized BMI, `gfx_physics_components@synth_0.dir/
   87315979dfbd.bmi`, while a test run compiled against the same tree). GCC writes `<file>~`, deletes `<file>` and renames; a
   reader's handle (msvcrt `open()` shares reading and writing, not deletion: another compiler importing the module, a scanner)
   leaves the deletion pending and the rename fails with EEXIST. Reproduced deterministically (hold the `.gcm`, compile again).
   Workaround: **`gfx_compile_launcher`** (cmake/tools/compile_launcher.cpp, built at configure time by
   cmake/GfxCompileLauncher.cmake, option `GFX_COMPILE_LAUNCHER` ON, Windows + GCC): the global **`RULE_LAUNCH_COMPILE`** —
   `CMAKE_CXX_COMPILER_LAUNCHER` does not reach CMake's synthesized `@synth` targets (0 of 297 edges), RULE_LAUNCH_COMPILE is in
   every compile rule (C, C++, scans, rc) —; one compile of an output at a time (named mutex `Local\gfx-compile-<FNV of the
   lowercased full -o path>`), the compile run again while its output says "failed to write compiled module" (32 attempts, waits
   50 ms doubling to 2 s: about a minute); `GFX_COMPILE_LAUNCHER_REPORT` makes it say how many times it ran. Detector:
   `CompilerDefect.ModuleWriteFailsWhileTheOldFileIsHeld`; the workaround's test `CompileLauncher.RetriesModuleWritesWhileTheOld
   FileIsHeld` (tests/toolchain/defects/module_write_held_file.cpp: compile a module, hold its `.gcm`, compile again directly →
   the message; through the launcher with the file released after 0.6 s → success after several runs).

21. **Intel's Windows Vulkan driver (UHD Graphics, RaptorLake, 2026-12) ignores the synchronization2 shader read bits** in a barrier's
   destination: after a storage-image write, a barrier naming VK_ACCESS_2_SHADER_SAMPLED_READ_BIT (or SHADER_STORAGE_READ_BIT) does not
   invalidate the texture cache — sampled reads return the previous texels, a workgroup's tile at a time (the render graph examples'
   bloom changed from run to run; synchronization validation clean; NVIDIA right). VK_ACCESS_2_SHADER_READ_BIT (their union by the
   specification) works. Workaround: `portable_shader_reads()` in vulkan_commands.cpp names VK_ACCESS_2_SHADER_READ_BIT in every
   barrier, on every vendor. Test `Gpu/VulkanEveryDeviceTest.SampledReadsSeeStorageWritesAfterABarrier` (tests/graphics/vulkan/
   synchronization_test.cpp; without the workaround it fails on the Intel GPU every run: round 1 reads round 0's texels).

## 7. Repository layout (current)

```
gfx/
├── CMakeLists.txt            orchestrates cmake/ modules; add_subdirectory(source, tests)
├── CMakePresets.json         debug/release (Ninja, MSYS2 PATH via ${pathListSep}), test jobs ""
├── build.py                  root (user moved it back from builder/); python build.py [--test]
├── .vscode/                  tasks.json, launch.json, settings.json (see §8)
├── .claude/                  this memory
├── cmake/  GfxImportStandardLibrary, GfxToolchainRequirements, GfxProjectOptions (+workarounds),
│           GfxRuntimeDeployment, GfxDependencies (volk, VMA, SPIRV-Cross, glslang, RenderDoc header),
│           GfxShaders (gfx_add_shaders), GfxTesting,
│           scripts/{GfxCheckPlatformMacroCollisions, GfxEmbedSpirv}
├── THIRD_PARTY_LICENSES.md  every dependency + fonts (U10)
├── docs/   platform-design.md (windowing + input design, decisions, phases), architecture.md (as built, diagrams;
│           §6 UI library since U10, §7 physics and camera since PH8), ui-design.md (UI decisions, phases, "Ux as built"),
│           ui-atlas-format.md, physics-design.md (physics + camera decisions, phases, "PHx as built"),
│           physics-sandbox-design.md (interactive sandbox: answers, plan S1–S6, "Sx as built"; architecture.md §9 since G10),
│           gpu-xpbd-design.md (GPU XPBD backend: decisions, phases G0–G10, "Gx as built"; architecture.md §8 since G10),
│           profiler-performance-design.md (profiler + performance: decisions, PF0–PF6 "as built"; architecture.md §10 since PF6,
│           build §11), PERFORMANCE.md (measurements, flags, comparison matrix, follow-ups),
│           animation-design.md (animation system: architecture, questions, phases A0–A11, "Ax as built"), animation-format.md
│           (`.gfxanim`)
├── source/animation/ gfx.animation (A0): CMakeLists, enums/handles/errors .cppm, animation.cppm, runtime/ (runtime.cppm +
│                  transform/skeleton/pose partitions, skeleton.cpp, pose.cpp, pose_kernels.hpp/.cpp SIMDe plain TU),
│                  format/ (format.cppm, format.cpp); A1 runtime clip/blending/events/skinning; A2 import/ (gfx.animation.import:
│                  import/scene/settings/registry/compiler .cppm, gltf/fbx/assimp importers, assimp_scene.hpp/.cpp and
│                  settings_json.hpp/.cpp plain TUs, tools/importer_tool.cpp); A3 graph/ (graph.cppm, definition.cppm,
│                  animation_graph.cppm/.cpp), system/ (system.cppm/.cpp); A4 gpu/ (gpu.cppm/.cpp, shaders/skinning.comp,
│                  shaders/include/gfx/animation/skinning.glsl; A5 textures.cppm/.cpp, bone_texture.glsl); cmake/GfxAnimationAssets.cmake;
│                  tests/animation (A4 gpu_test.cpp, shaders/vertex_skinning.comp; A5 texture_test.cpp, gpu_test_support.hpp,
│                  shaders/texture_sampling.comp)
│                  (support modules, foundations/skeleton/pose/format/clip/blend/skinning/event/asset_sections tests,
│                  allocation_test.cpp, import_test.cpp + import_test_support.cppm, embed_test.cpp + assets/capture.bvh/.json)
├── examples/headless/  gfx_headless_example (2026-11-30: compute, transfer and graphics queues without a window, checked)
├── examples/windowed/  gfx_windowed_example (P6)
├── examples/ui_editor/ gfx_ui_editor_example (U10: render thread, docking editor, allocation check)
├── examples/physics/   gfx_physics_example (PH8: headless scene on Box3D or the reference backend, two cameras, checks)
├── examples/physics_sandbox/ gfx_physics_sandbox (sandbox S2: renderer.cppm/.cpp, scene.cppm/.cpp, physics_sandbox.cpp, shaders/;
│                       S3 interaction.cppm/.cpp; S4 presets.cppm/.cpp; S5 controls.cppm/.cpp) and gfx_physics_comparison (PF6:
│                       physics_comparison.cpp, large_scenes.cppm/.cpp); each program compiles the shared modules itself;
│                       gfx_water_example (W7: water_example.cpp, water_scene.cppm/.cpp), gfx_water_playground; their water drawn by
│                       gfx::water_renderer
├── source/ CMakeLists.txt (add_subdirectory core, graphics)
│   ├── core/      gfx.core: core.cppm, enums.cppm, errors.cppm/.cpp, handles.cppm, types.cppm,
│   │              native_window.cppm, slot_table.cppm, handle_table.cppm, include/gfx/windows_headers.hpp,
│   │              math.cppm (gfx.core.math, PH0) + math_kernels.hpp/.cpp (SIMDe plain TU),
│   │              shared_mutex.cppm (gfx.core.shared_mutex, PF6) + shared_mutex_native.hpp/.cpp (SRW lock plain TU),
│   │              jobs.cppm/.cpp (gfx.core.jobs), binary.cppm (gfx.core.binary), log.cppm/.cpp (gfx.core.log) — A0
│   ├── graphics/  gfx: gfx.cppm, enums.cppm, errors.cppm/.cpp, handles.cppm, backend_factory.cppm/.cpp,
│   │              interface/ (gfx.interface partitions), shaders/ (shader_tools.cppm,
│   │              spirv_reflection.cpp, shader_compiler.cpp), backends/{vulkan, null, d3d12, metal}/
│   └── platform/  gfx.platform: platform.cppm, enums.cppm (generated Key/KeyCode tables), handles.cppm,
│                  backend_factory.cppm/.cpp, interface/ (gfx.platform.interface partitions + image.cpp,
│                  stb_image_implementation.cpp), input/ (gfx.platform.input: input.cppm + partitions
│                  binding, schema, frame, event_channel, input_system; .cpp units + json_reader.hpp/.cpp),
│                  backends/sdl3/ (P3), backends/glfw/ (P4)
│   └── platform_graphics/  gfx.platform.graphics (P5): platform_graphics.cppm/.cpp
│   └── ui/        gfx.ui (U0): ui.cppm, enums.cppm, handles.cppm, errors.cppm; text/ (U2: unicode.cppm, gfx.ui.text
│                  partitions + engine.cppm internal + font_atlas/font_library/bidi/line_breaking/shaping/text_layout .cpp);
│                  font/atlas/atlas_format.cppm (U1,
│                  in gfx.ui); font/ = gfx.ui.atlas_tools (U1): atlas_tools.cppm, implementations.cppm (internal),
│                  source/, decoders/ (+ freetype_library.hpp/.cpp plain TU), sdf/ (+ msdfgen_kernel plain TU),
│                  atlas/ (+ rectangle_packer plain TU), shaping/; tools/atlas_builder/ (gfx_ui_atlas_builder);
│                  draw/ (U3: draw.cppm + draw_list.cpp = gfx.ui.draw, debug_overlay.cppm/.cpp), render/ (U3:
│                  renderer.cppm/.cpp = gfx.ui.renderer, shaders/ui.vert, ui.frag); U4: style/style.cppm,
│                  input/frame_input.cppm, context/ (context.cppm + types/frame/context_class partitions, state.cppm
│                  internal, .cpp units; U5: popups, text_input, numbers, colors, combos; U6: trees, tabs, menus,
│                  tooltips, drag_drop; U7: tables, clipper, visuals; U8: docking, persistence, json_reader;
│                  U9: navigation, shortcuts, accessibility + accessibility_tree.cppm, later.cpp → reports.cpp),
│                  platform/ (gfx_ui_platform: ui_platform.cppm/.cpp, U9 accesskit_bridge.hpp/.cpp);
│                  U5: text/boundaries.cppm, text_editor.cppm/.cpp
│   └── water/     gfx.water (2026-12-27; gfx::water): water.cppm, enums/handles/errors, interface/water_object.cppm, solver/
│                  (solver/shared/quadtree/views .cppm + .cpp units), simulation/ (WaterSimulation, floating = its bodies), bathymetry.cpp, shaders/,
│                  shaders/include/gfx/water/water.glsl; physics/ (gfx::water_physics: WorldWaters);
│                  renderer/ (gfx::water_renderer: WaterRenderer, NearWater, their shaders);
│                  tests/water
│   └── physics/   gpu_common/ (gfx::physics_gpu_common, 2026-12-27: what the GPU backend and the water share);
│                  gfx.physics (PH0): CMakeLists (gfx_physics_common, gfx_camera + gfx_require_decoupled), enums.cppm, handles.cppm,
│                  errors.cppm/.cpp, primitives/ (gfx.physics.primitives: primitives.cppm + partitions, convex_hull.cpp,
│                  primitive_kernels.hpp/.cpp SIMDe plain TU); camera/ (PH1: camera.cppm, camera_factory.cppm/.cpp,
│                  interface/ {interface, projection, camera_object, controller}.cppm + camera.cpp, controller.cpp,
│                  backends/standard/ standard.cppm + standard_camera.cpp, standard_controllers.cpp); PH2: shapes/ (gfx.physics.shapes:
│                  shapes.cppm + convex/hull/mass/static_bvh/mesh/shape partitions, .cpp units, shape_kernels SIMDe plain TU),
│                  narrow_phase/ (gfx.physics.narrow_phase: contact/gjk/epa/clipping/analytic/convex/collide/manifold_cache);
│                  PH3: tasks/ (gfx.physics.tasks), spatial/ (gfx.physics.spatial: structure/bvh/loose_tree/bsp/uniform_grid/
│                  sweep_and_prune/broad_phase partitions, bvh.cpp, bsp.cpp, spatial.cpp; PH4 spatial_structure); PH4: narrow_phase/
│                  queries.cppm/.cpp, interface/ (gfx.physics.interface + interface.cpp), world/ (gfx.physics.world: edits,
│                  snapshot, stepped_world, state internal; stepped_world/world_objects/world_queries/validation/snapshot .cpp),
│                  backends/null/ (null.cppm, null_world.cpp), PH5 backends/box3d/ (box3d.cppm, box3d_backend.cppm internal,
│                  box3d_world/shapes/joints/queries .cpp), PH6 dynamics/ (gfx.physics.dynamics: dynamics, integrators, presets,
│                  soft_body_solver .cppm + xpbd_math internal; integrators/presets/soft_body_model/soft_body_solver .cpp; PH7
│                  sequential_impulses.cppm + joint_rows/sequential_impulses .cpp), PH7 backends/reference/ (reference.cppm,
│                  reference_backend.cppm internal, reference_world/contacts .cpp), sandbox S1 debug_draw/ (gfx.physics.debug_draw:
│                  debug_draw.cppm/.cpp),
│                  physics.cppm (gfx.physics), physics_factory.cppm/.cpp;
│                  G0 backends/gpu_xpbd/ (gfx.physics.gpu_xpbd: gpu_xpbd.cppm + gpu_xpbd_settings/probing/resources/backend .cppm,
│                  .cpp units, shaders/; target gfx_physics_gpu_xpbd; tests/physics/gpu_xpbd_test.cpp; G1 gpu_primitives .cppm/.cpp;
│                  G2 gpu_bvh .cppm/.cpp + shaders bvh*.glsl/comp; G3 gpu_narrow_phase .cppm/.cpp + shaders narrow_phase/gjk/epa/
│                  manifold/analytic .glsl, narrow_phase_collide/shape_bounds/contact_keys/contact_match .comp; G4
                  narrow_phase_pairs/narrow_phase_merge .comp; G5 gpu_solver .cppm/.cpp + shaders solver.glsl,
                  collider_poses/pairs_filter/contact_prepare/islands/graph/ranges/color/contact_solve/contact_velocity/
                  jacobi_gather/sleep .comp; tests gpu_xpbd_rigid_test.cpp; G6 gpu_joints.cpp + shaders joint_solve/
                  joint_forces .comp; tests gpu_xpbd_joint_test.cpp; G7 gpu_soft_bodies .cppm/.cpp + shaders particles.glsl,
                  particle_integrate/particle_velocity_update/soft_solve .comp; tests gpu_xpbd_soft_body_test.cpp; G8
                  gpu_events.cpp, gpu_queries.cpp + shaders contacts_report/triggers_filter/query .comp; tests
                  gpu_xpbd_event_test.cpp; G9 conformance_test.hpp + conformance_{rigid,joint,event,soft_body}_test.cpp =
                  gfx_physics_conformance_tests (every backend); tests
│                  gpu_primitives_test.cpp, gpu_bvh_test.cpp, gpu_narrow_phase_test.cpp, gpu_test.hpp)
└── tests/  toolchain/ (+defects/), core/ (gfx_core_tests incl. math_test.cpp + slot_table/), physics/ (PH0:
            gfx_physics_common_tests, PH1 gfx_camera_tests (camera_projection/camera/controller_test.cpp), PH2 gfx_physics_tests (shape/gjk_epa/contact/collide_test.cpp; PH3 spatial_test.cpp, broad_phase_test.cpp; PH4 shape_query_test.cpp), PH4
            gfx_physics_world_tests (interface_default_test.cpp generated, world_test.cpp, world_test_support.cppm), PH5
            gfx_physics_box3d_tests (box3d_test.cpp, PH6 box3d_soft_body_test.cpp), PH6 gfx_physics_dynamics_tests
            (integrator_test.cpp, soft_body_test.cpp, PH7 solver_test.cpp), PH7 gfx_physics_reference_tests (reference_test.cpp),
            physics_test_support.cppm,
            decoupling_fixture/ (+ camera/)), compilation/physics/, platform/ (fake_platform
            .cppm/.cpp, input_test_support.cppm + 10 test files; backends/ = shared backend suite +
            sdl3/ + glfw/), platform_graphics/ (presentation_test.cpp; includes graphics/vulkan/vulkan_test.hpp;
            window_swapchain_test.cpp = gfx_window_swapchain_tests on the fake device + fake window),
            ui/ (ui_foundations_test.cpp; font_libraries_test.cpp = plain TU, fetched OFL fonts; U1: atlas_*_test.cpp,
            font_*_test.cpp, sdf_generator_test.cpp, module gfx.tests.ui_atlas_support, xxhash_reference plain TU,
            atlas_embed_test.cpp + gfx_add_ui_atlas, scripts/GfxCompareAtlasBuilds.cmake; U2: font_atlas_test.cpp,
            text_layout_test.cpp, text_test_support.cppm, text_allocation_test.cpp; U3: draw_list_test.cpp,
            renderer_test.cpp = gfx_ui_draw_tests with atlas gfx.tests.draw_latin; U4: context_test.cpp,
            context_render_test.cpp, context_test_support.cppm = gfx_ui_context_tests (atlas context_latin; U5
            input_widgets_test.cpp, U6 structure_test.cpp, U7 table_test.cpp, U8 docking_test.cpp, U9 navigation_test.cpp,
            shortcut_test.cpp, accessibility_test.cpp; gfx_ui_platform_tests + U9 navigation_input_test.cpp,
            accessibility_platform_test.cpp = UI Automation client),
            ui_platform_test.cpp = gfx_ui_platform_tests (atlas platform_latin)), compilation/ui/,
            graphics/{backend_factory,
            enums,errors,handles,interface,shader_layout,shader_tools,windows_headers,vulkan}/
            (vulkan: real GPUs, shaders/ via gfx_add_shaders; command_allocation_test.cpp = gfx_vulkan_allocation_tests),
            compilation/{handles,enums,interface,platform}/
```

## 8. Build, test, debug

- `python build.py` (Debug into build/debug) · `python build.py --test` · `--build-type Release` ·
  `--clean-all` (handles read-only Git files).
- `cmake --workflow --preset debug` · `ctest --preset debug` (parallel) · `-L compilation`.
- Presets put `C:/msys64/ucrt64/bin` first on PATH with **`${pathListSep}`** (a `$pathListSep` typo broke
  this until the fix) — builds work from any shell/IDE even without MSYS2 on PATH.
- VS Code: Run and Debug → **gfx: Debug Test** (pick executable + gtest filter; no CMake Tools needed);
  Testing panel "Debug Test" uses **gfx: Debug Test (CMake Tools Testing panel)** (`${cmake.testProgram}`
  placeholders; `cmake.ctest.debugLaunchTarget` in settings.json). preLaunchTask **gfx: Build Debug**
  builds only (never reconfigures — reconfiguring under CMake Tools cancelled its runs).
  GTEST_BREAK_ON_FAILURE=1 stops gdb at the failing assertion (select the test frame in the call stack).
  The executable list in launch.json must be updated when a test executable is added.
- PowerShell splits `-DNAME=a.b` arguments at the dot: quote `-D` arguments.
- **Compiler spelling and cache resets (fixed 2026-12-13)**: CMake deletes the cache when the compiler given differs from
  the cached one **case included**, and its automatic re-run keeps only the compilers: every other -D option is lost (the GPU
  backend, the profiler, FETCHCONTENT_SOURCE_DIR_*). `g++` (the presets) and `C:/msys64/ucrt64/bin/g++.exe` are equal for CMake
  (it resolves names to `.exe`); `…/g++.EXE` (how build.py spelled them until 2026-12-13, from shutil.which's PATHEXT) is not —
  so every switch between build.py and a preset configure (VS Code's CMake Tools configures build/debug through the debug preset
  on its own) reset the tree: 2026-11-08 (the Debug suite ran without the GPU backend: 1039 tests instead of 1453), 2026-11-25,
  2026-12-13 (build/debug without GPU XPBD and the profiler; the animation example then failed to compile: an unused function
  guarded since). build.py now lowercases the extension: build.py and presets configure the same tree in turn without a reset
  (checked both ways). The `.vscode/tasks.json` builds use build presets (`cmake --build --preset ...`, no configure, no Python).
  build/profile still holds `.EXE` (one reset at its next configure: run build.py --profile twice then). Still check `ctest -N`
  against the expected count after any configure you did not run.
- POST_BUILD test discovery runs `--gtest_list_tests`, so static initialization, under **`DISCOVERY_TIMEOUT 60`**
  (`gfx_add_test`; gtest's default is 5 s, and a timed-out discovery fails the build: "Process terminated due to
  timeout"). Executables whose suites enumerate GPUs at static initialization (gfx_ui_draw_tests, gfx_ui_context_tests,
  gfx_presentation_tests) took 7 s the first time the idle NVIDIA GPU woke, 0.7 s after; on a busy machine other
  listings took up to 2.7 s with the GPU awake (gfx_shader_tools_tests). Before the fix, a fresh `python build.py`
  failed twice in a row on gfx_ui_draw_tests; after it, a fresh build (dependencies downloaded) + 810 tests passed
  (2026-10-24).
- Since 2026-10-18 the linker's error output (ld's stderr) is lost in Claude's Bash shell: the defect detector
  `CompilationFailure.ImportStdDuplicatesStaticLocals` fails there with an empty diagnostic. Run ctest from PowerShell.
- Vulkan tests: `build/debug/tests/graphics/vulkan/gfx_vulkan_tests.exe`; physical device 0 is the Intel
  GPU, the default selection is NVIDIA; `GFX_TEST_PHYSICAL_DEVICE=0` runs on Intel, `GFX_TEST_VALIDATION=0`
  disables the layers (the harness sets `VK_ADD_LAYER_PATH` itself). CTest `VulkanCapture.RenderDoc`
  runs one test under `renderdoccmd` (when RenderDoc is installed) and checks the `.rdc` file.
- Source files may have CRLF endings (core.autocrlf=true); scripts that rewrite files must keep them.

## 9. Status

| Step | Content | State |
|---|---|---|
| 0 | Toolchain, CMake/presets/build.py, GoogleTest, toolchain tests | done, committed (ffae3d2, 0c8af25) |
| 1 | enums, errors, handles, unit/compilation/macro tests, workarounds | done, committed (8b750f7, 58bbcfc) |
| — | VS Code debugging, preset PATH fix, POST_BUILD discovery | committed (bafcb25) + later fixes, incl. the 60 s discovery timeout (2026-10-24, §8) |
| 2 | Interfaces, descriptions, Recorder<Q>, shader layouts; **2b**: run-time SPIR-V-reflected layouts, Debug-only reload API, parallel rendering passes, FrameCommandPools; **2c**: production interface (bindless/AZDO, validation levels, RT, mesh, GPU-driven, caches, frame resources, diagnostics) | done, committed (6bacc72, 1bbb792) |
| 3 | backend_factory + Vulkan/Null/D3D12/Metal stubs + thread-safe handle table | done, committed (e839407) |
| 3b | **Real Vulkan backend** (volk, VMA, sync2, dynamic rendering, bindless, pipeline cache, async pipelines, hot reload, RT, mesh, sparse, breadcrumbs, RenderDoc) | done, committed (e839407); presentation added in P5 |
| 4 | Shader toolchain: `gfx_add_shaders()`, SPIRV-Cross reflection, Debug run-time GLSL/HLSL compile + hot reload | **done with step 3b** except DXC (HLSL through glslang) and a shipped shader header declaring the bindless arrays (tests have their own `bindless.glsl`) |
| P | **Platform library: windowing + input** (user prompt 2026-10-15: backend-agnostic windows/surfaces above GLFW, SDL3, Win32, XCB, Cocoa, Web, headless; normalized events; physical `Key` / logical `KeyCode`; action mapping à la Enhanced Input / InputMap with compile-time schema, contexts, per-player routing, rebinding + persistence; lock-free input snapshots; `NativeWindowHandle` bridge to graphics; reused parts moved to a unified core; README with examples; architecture overview with diagrams at the end) | P0 (e3638c0), P1 (5cc9de0), P2 (a42d68a), P3 (SDL3, 2dcac3c), P4 (GLFW, e33b318), P5 (presentation, 4ec3519), P6 (example + docs, bbea683) committed; **follow-up (ignore_held_inputs, Debug frame metrics overlay) committed (a9f1e78)** (451 tests Debug + Release). Every phase of the platform plan is implemented. Design: [docs/platform-design.md](../docs/platform-design.md) |
| UI | **UI + SDF/MSDF font system** (user prompt 2026-10-16: hybrid immediate/retained UI with Dear ImGui + docking parity, tables, accessibility; every text through an SDF/MSDF pipeline: any font format → msdfgen/msdf-atlas-gen atlases built at build time, serialized `.uiatlas`, loaded with no glyph work; HarfBuzz, SheenBidi, line breaking; consumes graphics (and audio) abstractions; GitHub repo) | **design approved 2026-10-17** ([docs/ui-design.md](../docs/ui-design.md), answers in §D: audio out of scope, the rest as recommended); U0 (b1b4ba4), U1 (4ba8362), U2 (fccdc7a), U3 (ba6e838), U4 (5511d8a), U5 (1acbc63), U6 (a77c83e), follow-up after U6 (5e7f8a6: allocation-free cache misses, LRU fix, bidi fast path; cache policy accepted), U7 (855b7c7: tables, list clipper, splitters, resizable child regions, plots, progress bars, images), follow-up after U7 (f0d66c7: cache misses of mixed lengths, replacement by size), U8 (a7d82de: docking, dock builder, JSON layouts), U9 (76ee050: navigation, shortcuts, accessibility tree, AccessKit provider) committed; **U10 (sample `examples/ui_editor` drawn by a render thread, allocation-free after warm-up under CTest; THIRD_PARTY_LICENSES.md; architecture overview §6; library fixes: retained text layouts reusable, draw data published in turn with keyed storage) committed (987476c)** (§B "U10 as built", 5 deviations). Every phase of the UI plan is implemented. Follow-up after U10 (cbafd37: Vulkan command recording allocation-free), fix after U10 (ae811c2: linear caret positions and hit tests) committed; follow-up after U10 (Vulkan submissions and deleter allocation-free; the editor counts its render thread's whole frame) committed and merged into main at the user's request (2026-10-24). |
| PH | **Physics abstraction + camera module** (user prompt 2026-10-24: decoupled C++23 physics over Box3D, GJK/EPA, BVH/octree/quadtree/BSP/grid/SAP on abstract primitives, sequential impulses, XPBD soft bodies, pluggable integrators, custom backends; camera module with quaternions, perspective/orthographic, frustum, unprojection) | **design approved 2026-10-24: every §D answer as recommended** + user rule: math at compile time when possible, else **SIMD via existing MIT libraries (chosen: cglm + SIMDe, downloads approved and pinned)**, parallelize where possible. **PH0 (foundations) committed (636478b; deviations accepted by 'continue')**; **PH1 (camera) committed (527b32c)**; **PH2 (shapes and narrow phase) committed (e970d83)**; **PH3 (spatial structures, broad phase, task schedulers) committed (e33daf0)**; **PH4 (interfaces, SteppedWorld framework, null backend, factory, threading, shape queries, GJK/EPA robustness) committed (db6ecce)**; **PH5 (Box3D backend, task scheduler start/finish, PH3 race fix) committed (d2b2c8e)**; **PH6 (integrators, XPBD soft bodies coupled both ways with any backend, presets) committed (7856f19)**; **PH7 (reference backend, sequential-impulse solver, user constraints, sub-steps) committed (92728b6)**; **PH8 (sample `examples/physics` under CTest on Box3D and the reference backend, README physics section, architecture.md §7 with 7 diagrams; reference joint forces averaged over the sub-steps; test lists emptied before discovery) committed by the user as 16f062e "Corrected tests"** (2026-10-25, during the final test runs; the 2 deviations of docs/physics-design.md §B 'PH8 as built' still to validate; §5 'Physics sample and documentation'). Every phase of the physics plan is implemented. Facts: GCC 16 accepts GMF static inline exposure with -Wno-expose-global-module-tu-local (verified, runs correctly); C++ std headers in a GMF next to import std compiled in a small test. |
| PS | **Physics sandbox** (user prompt 2026-10-25: an interactive visual application over every library) | answers recorded in docs/physics-sandbox-design.md §A; **S1 (gfx.physics.debug_draw) committed (c5d0ac9)**; **S2 (examples/physics_sandbox skeleton: renderer, scene, orbit camera, statistics panel) committed (da1c14e)**; **S3 (interaction: picking, dragging, shooting, spawning, removing, fly camera, scripted CTest run; reference backend contact fixes) committed (378ee8c)**; **S4 (nine presets, soft bodies/joints/triggers drawn, backend and preset switched at run time, refusals noted, --tour CTest; GJK sliver fix) committed (7727d29)**; **S5 (live controls: pause, single step, slow motion, gravity, solver, sleep, broad phase and integrator swapped; debug views: wireframe, boxes, contacts, broad phase structure, joints, sleep and island colors, per-phase plots; control script in --script; library: structures' nodes and BroadPhase::structure_nodes) committed (abbb007)**; **S6 (documentation: architecture.md §8 with 3 diagrams, README debug-drawing snippet compiled, licenses) implemented, awaiting validation**. Every step of the sandbox plan is built. |
| GX | **GPU-exclusive XPBD physics backend** (user prompt 2026-10-31: rigid + soft XPBD on graphics compute only, Karras radix-tree BVH, GPU GJK/EPA, Jones–Plassmann coloring + Jacobi, bit-identical, capability probing, pipeline variants, interface unchanged except `PhysicsBackendKind`) | **design proposed** ([docs/gpu-xpbd-design.md](../docs/gpu-xpbd-design.md): §0 where the prompt meets the code (20 rows), §A decisions, §B phases G0–G10, §D 20 questions); **all answered as recommended (2026-10-31)**; **G0 (foundations: graphics compute features, target, factory, probing, GPU body integration) accepted with its 5 deviations, committed (a0414c5)**; **G1 (GPU primitives: scans, reductions, sorts, compaction) accepted, committed (3e666ee)**; **G2 (Karras BVH: build, refit, treelets, four-wide, pairs, rays; GPU = CPU bit for bit) accepted, committed (6858652)**; **G3 (convex narrow phase: shape table, instance boxes, GJK/EPA/clipping/analytic manifolds as the CPU's, contact cache) accepted, committed (c3623c9)**; **G4 (meshes, height fields, compounds: mid phase in the CPU's order, sub-pair kernel, merge; CPU `TRIANGLE_FACE_TOLERANCE`) accepted, committed (ac87393)**; **G5 (rigid XPBD: colliders in the world, two trees, contact constraints with static/dynamic friction, restitution, rolling, Jones–Plassmann coloring + Jacobi overflow/mode, islands, sleep, replay on overflow) accepted, committed (c51d323)**; **G6 (joints: every kind as XPBD parts, block-solved axes, angular parts about the pivot, limits, motors, springs, breaking, joint states and events, joined bodies kept apart, joints in islands and the coloring) accepted, committed (cad9b8e)**; **G7 (soft bodies: particles as constraint nodes with sphere colliders, soft constraints by static colors incl. tethers, kinematic and PIN pins, two-way contacts, self-collision; Jacobi gather with mass splitting over touching contacts; pairs within their own reach, manifolds sized by kept pairs) accepted, committed (31de7c4)**; **G8 (events, triggers, queries: contact BEGIN/HIT/END and contacts_of from GPU-reported touching contacts, resting pairs carried over; triggers through the narrow phase at the step's end, ENTER/STAY/EXIT; GPU timestamps per phase; every BACKEND query on the GPU with one convex_distance call site; CPU rays fixed on flat meshes and exact on plain boxes) accepted with its 7 deviations, committed (66af4ca)**; **G9 (conformance suite of 27 scenarios on every backend and GPU configuration; the GPU backend in the physics example and the sandbox; the GPU broad phase's trees shown; found and fixed: GPU spinning contacts, GPU bullets through thin walls, GPU static friction with μs > μd, Box3D rolling resistance) accepted with its 7 deviations, committed (fb58b7e; 64-bit atomics setting kept as a reported capability)**; **G10 (documentation: README "Physics on the GPU" + snippet compiled and run, capability table GPU column, options/examples/threading/layout; architecture.md new §8 with 5 diagrams, sandbox §9, build §10, all 37 diagrams render in Mermaid 10.9.1 + 11.4.1; launch.json gpu_xpbd; capability summary text "64-bit atomics: … (reported only)"; module/settings Doxygen as built) accepted with its 3 deviations, committed (66dbbd0)**. Every phase of the GPU XPBD plan is built and accepted. |
| PF | **Profiler + GPU XPBD performance overhaul** (user prompt 2026-11-08: a reusable CPU/GPU profiler (SPSC rings, QueryPool timestamps, sessions, Chrome JSON + binary traces, percentiles, compile-out, ≤ 200 ns/scope) and the GPU backend at least as fast as Box3D, ≥ 1.25× from 10k bodies / 100k constraints, 17 gated optimizations, 6-scene benchmark harness, PERFORMANCE.md) | **design proposed** ([docs/profiler-performance-design.md](../docs/profiler-performance-design.md): §0.1 baseline measured, §0.2 26 rows, §A decisions, §B phases PF0–PF6, §C API, §D 16 questions); **all answered as recommended (2026-11-08)**; **PF0 (profiler core: gfx::profiler, macros header, sessions, traces, reports, Chrome JSON + binary/zstd, option GFX_PROFILER, preset `profile`) accepted with its 5 deviations, committed (73cae0d)**; **PF1 (GPU timing: calibrated timestamps in graphics, GPU sources/scopes in traces and reports, gfx::profiler_graphics GpuTimer, GPU macros) accepted with its 6 deviations ("Accept, start PF2"), committed (b4f12eb)**; **PF2 (instrumentation: framework, Box3D, reference, CPU soft bodies, the GPU backend's phases and passes on a GpuTimer, stage coverage, traces of the §0.1 scenes) accepted with its 6 deviations ("Accept, start PF3"), committed (5c185c8)**; **PF3 (benchmark harness: gfx_physics_benchmark, 7 scenes with quality checks, generated benchmark_report.md, per-machine baseline + 5 % gate on gfx's backends with confirmations; found a GPU defect in `mixed`) accepted with its 8 deviations ("Accept, fix the defect"), committed (2f79abf)**; **fix of the GPU `mixed` defect (mass splitting weighted by the constraints' shares) accepted and committed at the user's request (1597066)**; **PF4 (the CPU side: framework query tree/parallel loops/swaps, GPU contacts sorted and converted in place, denormal-free motion, INCREMENTAL_LAYOUTS + SHARED_PIPELINES flags, zero steady-state allocations; COMPACT_READBACK and REUSE_RECORDING moved to PF5) accepted with its 5 deviations ("Accept, start PF5", 2026-11-10), committed (51f4972)**; **PF5 (the GPU side: CHUNKED_GATHER, NODE_MAXIMA_COLORING, RECORDED_PASSES_BY_USE, REACH_BOXES, Pareto tooling; 7 deviations)
accepted ("Do everything as recommended", 2026-11-10: velocity iterations stay 8) and committed by Claude at the user's request**;
**sandbox follow-up (slow GPU frames, long loads) done: catch-up cap, `_NO_DEBUG_HEAP`, a launch configuration without validation**;
**PF5b (COMPACT_READBACK adaptive, RESTING_STEPS, BVH_REFIT, KERNEL_FUSION, PARTIAL_SUBMISSIONS; framework keeps unmoved
colliders' boxes; tools/tetrahedralize.py; checked against PF5's commit built beside it: no scene or sandbox preset slower; a
read-back regression found that way and fixed) committed at the user's request (6a64914)**; **PF6 (PERFORMANCE.md, README profiler +
performance sections, architecture.md §10, the physics comparison `gfx_physics_comparison` + launch configuration, `gfx::SharedMutex`,
`StepStatistics::wall_seconds`) accepted with its 5 deviations and committed at the user's request (2026-11-14)**. Every phase of
the profiler plan is built and accepted. |
| AN | **Animation system** (user prompts 2026-11-17, five: architecture; CPU/GPU resolver; IK + adaptive movement; passive/active ragdolls; performance, testing, hardening + validation report) | **design proposed** ([docs/animation-design.md](../docs/animation-design.md): §1.2 24 rows where the prompts meet the code, §2 modules, §3 data flow, §4 API, §5 integration, §6 performance, §7 testing, §8 risks, **§9 22 questions**, §10 phases A0–A11); 5 Mermaid diagrams render in 10.9.1 + 11.4.1; **all answered as recommended (2026-11-17)**; **A0 (foundations: core jobs/binary/log, gfx::animation runtime with skeletons, poses, SIMD local-to-model, the `.gfxanim` container) committed by Claude (user, 2026-11-17: "commit and proceed to next step … for all steps … assume everything as recommended")**; **A1 (clips, sampling, blending, events, skinning on the CPU) committed (604ef6e)**; **A2 (import: cgltf, ufbx, assimp — user 2026-11-18: MIT-like packages such as assimp —; CLIPS/SKINS/MESHES sections; gfx_animation_importer, gfx_add_animation_assets) committed (1f0499e)**; **A3 (graphs checked at compile time, state machines with crossfade and inertialization, sync groups, library, characters, policy, CPU resolver) committed (41bcf24)**; **A4 (GPU resolver: fused morph + skinning compute pass bit-exact with the CPU, palettes for vertex shaders, gfx::animation_gpu) committed (1fc1710)**; **A5 (texture animation: bone, vertex and morph textures, playback instances, texture-played characters skinned by the pass) committed**; **A6 (inverse kinematics: two-bone, FABRIK, full-body DLS, limits, targets, weight springs) committed (3d586fd)**; **A7 (adaptive movement: probes, feet, pelvis, slopes, stairs, balance; gfx::animation_physics ground probe) committed (d42bd6d)**; **A8 (ragdolls: profiles, builder, kinematic/dynamic parts, pose read back, rest and get-up; RagdollBlendController) committed (4da2a12)**; **A9 (active ragdolls: stable PD muscles on reduced inertia tensors, weight carried, whole-body root assist field, guards, falls, RagdollSystem) committed (b921cf2)**; **A10 (sample gfx_animation_example beside the sandbox, CTest AnimationExample.{SDL3,GLFW}, launch configurations Debug/Release, benchmark adaptive mode + budgets + baseline gate) committed (67f57d7)**; **A11 (hot reload, frame problems + logging, importer fuzzer, coverage preset, guide, validation report, README section, architecture §11) committed (9d18df4)** — every phase of the animation plan is built; **performance pass on GPU XPBD (sample on the GPU backend + async steps + --trace/--unlocked, model_transforms(), GPU gyroscopic term implicit), the tall-wall contact fix and the street scene at 240 fps committed**. **User request 2026-11-24 (after A11)**: a performance pass — every animation flow profiled, tested and optimized —, then a real scene in launch.json (Release build) where animated actors interact with physics objects, with active ragdolls (GTA style), ragdolls and IK on walls and the floor, **at 240 fps in Release** (optimize further until reached). **AG0 (GPU pose evaluation: pose programs, GPU_EVALUATION, evaluation pass), AG1 (inertialization and histories on the GPU), AG2 (system IK chains; two-bone, FABRIK, look-at on the GPU), AG3 (query batches in the GPU physics backend), AG4 (adaptive movement on the GPU, gfx::animation_gpu_physics GpuGroundProbes), AG5 (GPU ragdolls through the GPU world's body feed, GpuRagdollFeed), AG6 (active ragdolls' muscles in the evaluation pass, GpuActiveRagdoll), AG7 (GPU XPBD the default physics backend; the animation example's street with its animation on the GPU, measured) committed** — every phase of the animation-on-the-GPU plan is built. **User 2026-11-24 (later)**: "always select the recommended approach"; **the profiling runs on the GPU XPBD backend**; after everything, **move most of the animation to the GPU**: animation evaluation (no CPU threads if possible), IK, adaptive movement and active ragdolls on the GPU; and **the project's default physics backend is GPU XPBD** — correct the examples to it after every other step |
| AS | **Asset manager: one loading path, cooker, virtual textures, virtualized geometry, world streaming** (user prompt file 2026-11-28, 16 sections, written for another engine: OpenGL `ren`, C++20 without exceptions, `include/am/`, Linux first) | **design proposed 2026-11-30** ([docs/asset-manager-design.md](../docs/asset-manager-design.md): §1.2 30 rows where the prompt meets the code, §2 targets `gfx::assets` (core + profiler only, `GpuSink`), `gfx::assets_graphics`, `gfx::assets_physics`, `gfx::asset_import` (tools), names table; §3–§12 design; §13 risks; **§14 20 questions**; §15 phases AM0–AM10); its one Mermaid diagram renders in 10.9.1 + 11.4.1; **all answered as recommended (2026-11-30: "Consider everything referencing the gfx engine" — the prompt's `ren`/engine = gfx)**; phases validated one by one; **AM0 (foundations and core: gfx::assets, AssetGuid, handles/references, lock-free queues, Task coroutines, AssetManager with entry-word deduplication, priorities/deadlines, cancellation, bundles, batches, redirects, coroutine loads, eviction and frame reclamation; Google Benchmark micro benchmarks; core JobScheduler::reserve + ring queue; profiler ASSETS category) accepted with its 6 deviations (2026-11-30: "Accept, start AM1")**; then the user: **"Assume everything as recommended and commit/push the code after each step. No need to wait the user for feedback"** (2026-11-30) — each phase is committed and pushed to origin main, and the next started; `GFX_BUILD_ASSETS` ON by default since AM0 was accepted (**AM1 (storage: VFS, .gfxpack, zstd/LZ4/XXH3, IO backends, read planner, PackAssetSource, fuzzer, IO benchmark) implemented and committed**; **AM2 (pipeline and residency: IO thread + asynchronous fetches with merged pack reads, dependencies, GpuSink + null/simulated sinks + uploads with fences, budgets, pins, residency governor, latency histograms, stall detector) implemented and committed (2a57059)**; **AM3 (graphics bridge: gfx::assets_graphics, GraphicsGpuSink over a gfx Device, uploads on a transfer or graphics queue, GPU tests on both GPUs with validation) implemented and committed**; **AM4.1 (import core: gfx::asset_import, importer interface + registry + conformance harness, stb_image/glslang/JSON/binary adapters, BlobAsset + ShaderAsset; GCC 16 jump-threading defect 18 found and worked around) committed (3fba986)**; **AM4.2 (textures: TextureAsset as KTX2 through a libktx subset, texture.directxtex DDS/TGA/HDR, texture.ktx, mip levels and BC1–BC7 encoders through DirectXTex, deterministic banded cooking, uploads in bands; libktx range checks) committed (2176842)**; **AM4.3 (texture.openexr, derived-data cache, .meta sidecars, variants, AssetCooker, gfx_asset_cooker, gfx_add_assets()) committed (2a1c92c)**; **AM4.4 (third-party manifest, license audit CTests, SPDX SBOM target gfx_sbom) committed (5743922)** — AM4 complete; **AM5.1 (MeshAsset, MaterialAsset, scene.cgltf with Draco and meshopt, cook_scene, derived GUIDs and pack dependencies, handle_as) committed (73882fd)**; **AM5.2 (AudioAsset, AudioDecoder, AudioStreamer/AudioStream/AudioStreamConsumer, audio.dr_libs/stb_vorbis/opus, cook_audio with Opus encoding and resampling) committed (e0d2bc8)**; **AM5.3 (physics data GPHY + gfx::assets_physics, gfx::assets_animation, gfx::assets_ui bridges, physics.tetgen, precooked.gfx, scene collision shapes) committed (073331f)**; **AM5.4 (hot reload: AssetManager::reload behind the same handle, FileWatcher, AssetHotReloader with patch packs) committed (827fb75)** — AM5 complete; **AM6.1 (virtual-texture format: head + tile data entries, TiledImageSource row-streamed cooking with memory bounded by the width, Hilbert groups, validator, KTX2 export, `virtual_texture` sidecars in the cooker) committed (1cabc3b)**; **AM6.2 (VirtualTextureProvider: page-table copies per frame in
flight, atlas pools, feedback → demand, coarse-to-fine loads on jobs, LRU leaf eviction with quarantine, retries, prefetch, mip bias
under governor pressure; GpuSink::submitted() for shared sinks) committed (8df9c2d)**; **AM6.3 (GLSL include
gfx/assets/virtual_texture.glsl, VirtualTextureFeedbackReadback, GpuSink::shader_index() in 16-word pool records,
GpuTextureFlag::ARRAY, GPU sampling tests on both GPUs, sparse pools measured and not built) committed** — AM6 complete; **AM7.1 (virtualized geometry: GGEO heads + page data with footer, clusterlod.h graphs with monotonic spheres/errors, locked open
borders, Hilbert-ordered pages with dependencies, per-mesh hierarchies, CPU cuts, validator, glTF export, scene.geometry in
sidecars; cache key now names the GUID) committed**; **AM7.2 (GeometryPageProvider: slot pool, page-table copies per frame in
flight each closed under dependencies whatever staging allowed, leaf LRU, root pages pinned, retries/quarantine/BLOCKED, lod bias under
governor pressure; GpuSink::shader_index(buffer)) committed**; **AM7.3 (records described once in C++ with their GLSL generated at build time,
gfx/assets/geometry.glsl, CPU decisions made bit-identical on the GPU, GPU traversals against the CPU on both GPUs) committed**;
**AM7.4 (the DGF codec, lossless with meshoptimizer fallback streams; gfx_geometry_benchmark and the GPU traversal
measured, recorded in PERFORMANCE.md §9; meshopt, one graph, graph first and 4-wide kept by measurement) committed** — AM7 complete;
**AM8.1 (WorldPosition, the GWLD world and GCEL cell formats, scenes cooked into worlds with cells along a Hilbert curve and each cell's
own assets in one run of the pack, inspect_world_pack() seeks report) committed (636eb31)**; **AM8.2 (WorldStreamer: sources,
policy with prediction/view/importance, cell states, time-sliced activation, cancel and reverse, fast travel, persistence hook,
memory guard, retries, metrics) committed (16326f8)**; **AM8.3 (PhysicsCellActivator, gfx_world_simulation, PERFORMANCE.md §10)
committed** — AM8 complete; **AM9.1 (examples' framework in examples/assets/common, gfx_asset_basics_example; gfx.core.file_stamp fixing quick edits missed by the watchers) committed**; **AM9.2 (gfx_virtual_texture_example: a terrain colored by a streamed virtual texture; GraphicsGpuSink::submissions_wait()) committed**; **AM9.3 (gfx_virtual_geometry_example: a field of million-triangle meshes drawn from clusters chosen on the GPU, pages streamed) committed**; **AM9.4 (gfx_world_streaming_example: a city cooked into a world of cells streamed around a flying camera) committed**; **fix after AM9.4 (the FileWatcher hashes files whose stamps are racy) committed**; **AM9.5 (gfx_virtual_world_example: a world of cells whose every mesh, terrain included, is virtualized geometry colored by a virtual texture; no LOD system; build tasks without Python) committed**; **AM9.6 (gfx_open_world_example: AM9.5's world + GPU XPBD physics streamed per cell + characters with feet IK, hands on walls, passive and active ragdolls; MeshRenderer::draw_instances(); the validation layers' cost explained in PERFORMANCE.md §11) committed** ; **debug sessions end with their window (gdb skips nvgpucomp64.dll's symbols: NVIDIA's compiler registers code through GDB's JIT interface) committed**; **AM9.7 (migration: the animation and UI libraries read no files — AnimationLibrary::reload_asset() + AnimationLibraryAssets, FontAtlas::load_file() removed —, the file-read lint CTests, docs/asset-migration.md; derived-data cache entries hash the bytes an import read) committed** — AM9 complete; **AM10.1 (metadata per asset 253.5 → 119.1 B: load records, 32-bit frames in serial order, interned errors, intrusive free list) committed**; **the clang64 validation layer (Debug validation of the GPU physics 15× faster) committed**; **fix: the open world slowed by balls and staggering characters (GPU XPBD SWEPT_PAIRS, passes held 16 steps, ragdolls placed) committed**; **AM10.2 (every §12 target measured and met, PERFORMANCE.md §12: request_bundle into a kept Bundle, JobScheduler::try_finish, uploads before new loads, geometry loads 64/64, a predicting ActivationBudget, clear_latencies; tools gfx_streaming_latency, world simulation --check-allocations/--trace) committed**; **AM10.3 (gates: the micro benchmarks' per-machine baseline with the 5 % median gate on the performance cores, the world simulation's targets, the one-hour simulated soak; two rare frame allocations of the streamer fixed) committed**; **AM10.4 (README section, architecture §12, formats checked, the acceptance list item by item; geometry heads recovered from their footer) committed** — AM10 complete, every phase of the asset manager plan is built; then (user, 2026-12-15) **the open world's characters ragdolling properly (joints' frames from their bodies' poses at creation, balance, hit phases) committed**, **the ragdolls profiled (profiler rings not filled, query-tree waits spin, the open world's GPU solver 4/3/2) committed**, **the open world's debug views (surfaces by clusters/levels/pages/texture levels/fallbacks, triangles, streamed cells, colliders, boxes, contacts, joints) committed**, **GPU XPBD boxes resting on fine meshes (EPA from a point moved into its start, expansions removing only joined faces, deepest points from a face holding the projection) committed**, **GPU XPBD ghost pushes (HIT_CHECKED_CONTACTS: far speculative points kept only for a hit found by conservative advancement) committed**, **the module-write build failure (gfx_compile_launcher retries compiled-module writes a held file refused; §6 defect 20) committed** — every step the user asked for after AM10 is done; **AM9 extended by the user
(2026-12-06): separate examples for virtual texturing, virtual geometry and world streaming, plus one combining all of them with
physics and collisions** (besides the asset-manager basics example and the loaders' migration; design doc §15 AM9 row); AM0 was developed with it OFF in its own build directories `build/assets-debug`/`build/assets-release`, because two other sessions — headless graphics sample, tall thin walls — build and test in this checkout at the same time) |
| WA | **Shallow water on the GPU, coupled to GPU XPBD** (user prompt 2026-12-17: rivers and lakes on GPU compute, block-quadtree LOD with 2:1 balance and refluxing, static obstacles (bed raise, porosity, form drag, bridges, weirs), well-balanced FV solver with wetting/drying, river/lake modes, two-way coupling (buoyancy, drag, added mass, body sources), ~25 debug views bit-identical, 12 acceptance criteria, <= 2 ms GPU) | **design proposed 2026-12-17** ([docs/water-design.md](../docs/water-design.md): §0 30 rows where the prompt meets the code, §A1–A16 decisions, §B phases W1–W8, §C API, §D 18 questions); its 3 Mermaid diagrams render in 10.9.1 + 11.4.1; **every answer as recommended
(2026-12-19)**; then the user: **"Always accept everything as recommended. After each step, commit the changes and proceed. Do not
wait for user input. Register every important decision and diagram if necessary"** — Claude commits each phase (W1 included) and
starts the next; decisions and deviations go to the design doc's §E "Wx as built"; then (2026-12-20): **"commit and merge the code
to trunk after each step"** — each phase is committed on branch `claude/water` and local `main` fast-forwarded to it (not pushed;
W1–W6 merged that day); **W1 (foundations on one level: tiles, bathymetry,
the well-balanced finite-volume scheme, the CFL plan and replays, statistics) committed**; **W2 (regions: rivers with flow maps,
lakes; boundaries: inflows, outlets, sponges, weirs) committed**; **W3 (the quadtree of tiles: activated, split, joined and dropped
from what each step leaves, seams that keep the water to rounding) committed**; **W4 (what stands in the water: rocks, piers, walls,
gates, posts, decks, baked ground) committed**; **W5 (bodies in the water: lift, drag, added mass, waves that push back, the room
they take of the cells, sleep) committed**; **W6 (what it shows: surface and curtains for renderers, 25 debug views, samples and
query batches, the include for applications' shaders) committed**; **W7 (gfx_water_example, the request's budget met: 0.47 ms a step
on the RTX 5060, set_coupling(), the ripples view, ripples that fade and still tiles the user asked for) committed**; **W8 (README
section with a compiled snippet, architecture.md §8.7, PERFORMANCE.md §13) committed** — every phase of the water plan is built and
merged into main; **the water separated from GPU XPBD into libraries of its own (user, 2026-12-26; design §F): `gfx::water` (the simulation) and `gfx::water_renderer` (its drawing) built**; **the bodies of physics worlds of every backend in the water (user, 2026-12-27; design §G): `PhysicsWorld::add_fluid()`, `WaterSimulation` bodies, `gfx::water_physics` built** |
| RG | **Render graph + PBR renderer** (user prompt 2026-12-23: autonomous, commit + fast-forward main per phase) | design [docs/render-design.md](../docs/render-design.md) (R0); **R0 + R1 (compiler) committed (f5b8413)**; **R2 (execution, benchmark, interface additions) committed (0d94e7b)**; **R3 (examples/render_graph: seven pipelines, screenshot tests on both GPUs, the Intel driver's sync2 read bits worked around) committed (a0ca007)**; **R4 (gfx::renderer foundations: scene, GPU-driven two-phase culling, visibility buffer, resolve, debug views; a render graph allocation fixed) committed (2959d42)**; **R5 (material table, metallic-roughness shading, clustered lights in physical units, IES, tile classification, MaterialAsset v2 + glTF material extensions; the Vulkan ALIASED flag fixed) committed (48d76b3)**; **R6 (physical sky, aerial perspective, IBL with GPU prefilter and SH irradiance, reflection probes with parallax; render graph keeps several plans; resolve barycentrics fixed) committed (525bab6)**; **R7 (cascaded shadow maps + contact shadows (R7a, e46d59b); virtual shadow maps: clipmap of pages cached across frames, invalidated by moved instances (R7b, 0766390)) committed**; **R8 (virtualized geometry in the renderer: GPU-selected clusters culled and drawn by vertex pulling or mesh shading, a software rasterizer for small clusters, clusters in both shadow methods, ray-tracing proxies) committed (a189fa6)**; **R9 (virtual textures in materials: streamed and UDIM through the asset bridge, runtime virtual textures rendered by the application's passes, world-mapped slots; one feedback list) committed (e2301af)**; **R10a (ground-truth ambient occlusion, screen-space reflections on a nearest-depth hierarchy) committed (ff58426)**; **R10b (the tracer: software hierarchies on every GPU, ray queries over acceleration structures where offered, `gfx/renderer/tracing.glsl`) committed (389773c)**; **R10c (ray-traced shadows, ambient occlusion and reflections per view, with fallbacks; shadow maps left out when no view reads them) committed (da45dfd)**; **R10d (DDGI probe volumes with classification, lit by every directional light; the progressive reference path tracer with interpolated normals) committed (be110b8)**; **R11a (jitter, motion vectors, temporal anti-aliasing and upscaling, per-view dynamic resolution in the render extent's corner of view-sized images) committed (1aada18)**; **R11b (automatic exposure, dual-filter bloom, grading LUTs, tonemappers ACES/AgX/PBR Neutral, lens effects, HDR10 and scRGB outputs) committed (2f27581)**; **R11c (thin-lens gather depth of field, McGuire motion blur, after TAA on the shown picture) committed (a5dc74b)**; **R12a (transparency by depth peeling: layers resolved and shaded by the opaque pipelines, composited front to back; motion and depth follow the first layer; reactive mask for TAA) committed (c50ae09)**; **R12b1 (extended materials: clearcoat, sheen, anisotropy, iridescence, specular textures; an EXTENDED shading model with its own tiles, pipeline and G-buffer target; albedo scaling under coats and sheens) committed (38294ab)**; **R12b2 (transmission, volume, dispersion through the transparency layers and a mip chain of the opaque picture) committed**; R12c–R12d to do; then R13 (its water part last, on the water session's `gfx::water_renderer`) and R14 |
| 5 | Samples (headless + windowed) — scope to confirm | **windowed done in P6** (`examples/windowed`), **UI editor in U10** (`examples/ui_editor`), **headless physics in PH8** (`examples/physics`), **headless graphics (compute + transfer + offscreen rendering, all read back and checked) on 2026-11-30** (`examples/headless`, committed at the user's request, 62402b1) |
| 6 | Final README, architecture overview **with diagrams** of the code as built | **README + docs/architecture.md written in P6** (whole project), UI library added in U10 (+ THIRD_PARTY_LICENSES.md); left: CI (MSVC/Clang/Linux), packaging, Doxygen HTML |

Test count at last report: the GPU backend's loaded rafts (2026-12-27, branch claude/sad-montalcini-a026d4 with main up to R12b1; + 12): Release 2983/2983 (56 skipped; 2263 s), Debug, built without assets, animation, benchmarks, render graph and renderer, 2035/2035 (7 skipped; 2402 s; PhysicsSandbox.Tour ran past its 900 s on a locked screen and passed alone without the limit, 1265 s at 2 frames a second). The two FencesLetThroughWhatTheirGapsAreWorth ran alone in each. After merging R12b2 (2998 in Release): Release without the windowed examples, the benchmarks and the fences 2929/2929 (51 skipped; 881 s). Before: bodies of any physics world in the water (2026-12-27, branch claude/sad-montalcini-a026d4 with main up to R12a; + 140): Release 2949/2949 (58 skipped; 3115 s beside another session's suites, the windowed examples at the few frames a second of a locked screen), Debug, built without assets, animation, benchmarks, render graph and renderer, 2023/2023 (9 skipped; 2028 s; PhysicsSandbox.Tour ran past its 900 s at that pace and passed alone without the limit, 668 s). The two FencesLetThroughWhatTheirGapsAreWorth ran alone in each. Before: render worktree after R12b1 (2026-12-27): 2831 (+ 22); Debug 2831/2831, Release 2720 passed + 111 skipped, none failed. Before: render worktree after R12a merged with main (both water libraries, 2026-12-27): 2809; Release 2698 passed + 111 skipped, none failed; Debug 2807/2809 (the water fence pair's timeouts under the full load; 51/60 s alone). Before: render worktree after R12a (2026-12-27): 2765 (+ 28); both full runs overlapped the water session's suites on the GPUs (Debug 11, Release 5 failures, all passing alone except the water fence pair, still timing out under that load). Before: the water's two libraries (2026-12-27, branch claude/water-library with main up to R11c): Release 2781/2781 (56 skipped; 835 s), Debug, built without assets, animation, benchmarks and renderer, 1883/1883 (7 skipped; 768 s). The two GpuXpbdWaterObstaclesTest.FencesLetThroughWhatTheirGapsAreWorth ran alone (46 s each in Release, 52 s in Debug): with the whole suite beside them on 16 processes they ran past their 300 s limit in several runs, before this work too. Before: render worktree after R11c (2026-12-27): 2737 (+ 23); Debug 2737/2737, Release 2626 passed + 111 skipped, none failed. Before: render worktree after R11b (2026-12-26): 2714 (+ 31); Debug 2713/2714, Release 2713/2714 (the Intel water fence test timed out under load in each; 57.6/60.1 s alone). Before: render worktree after R11a (2026-12-26): 2683 (+ 28); Debug 2683/2683, Release 2682/2683 (the Intel water measurement under load; 10.5 s alone). Before: render worktree after R10d (2026-12-26): 2655 (+ 28); Debug 2655/2655, Release 2654/2655 (an Intel water test timed out under load; 48.5 s alone). Before: render worktree after R10c (2026-12-26): 2627 (+ 12); Debug 2626/2627 (VulkanCapture.RenderDoc timed out under load, 1.6 s alone), Release 2626/2627 (the Intel water measurement under load; passes alone). Before: render worktree after R10a–b (2026-12-26): 2615 (+ 22); Debug 2614/2615, Release 2613/2615 (the Intel water measurement timeout under load in both, the compile-launcher test once in Release; all pass alone). Before: render worktree after R9 (2026-12-26): 2593 (+ 22); Debug 2593/2593, Release 2593/2593 (2587 in a run that overlapped a second Release run by mistake, the 6 others alone). Before: render worktree after R8 (2026-12-26): 2571 (+ 33); Debug 2570/2571 (the Intel water fence timeout under load; passes alone, 55 s), Release 2571/2571. Before: render worktree after R7 (2026-12-25): 2538 (+ 22); Debug 2538/2538, Release 2537/2538 (the Intel water fence timeout under load; passes alone). Before: render worktree after R6 (2026-12-25): 2516 (+ 34); Debug and Release 2514/2516 (the render graph
benchmark, fixed; the Intel water fence timeout under load, passes alone). After R5: 2482 (+ 34); Debug 2480/2482 (the file-read lint, fixed: renderer/tools/ allowed;
the Intel water fence timeout), Release 2481/2482 (the fence timeout); both pass alone. After R4: 2448 (+ 35); Debug 2447/2448, Release 2446/2448 (the Intel fence
timeout under load again, and GlfwEventsTest's key once; both 3/3 alone). After R3 (2026-12-24): 2413 (+ 17); Debug 2411/2413, Release 2411/2413 (load failures
passing alone; the Intel water fence test times out in every full run today with or without R3: render-design.md §E R3). After R2: 2396 (+ 20), Debug 2396/2396 (835 s), Release 2391/2394 in the full run
(3 load failures passing alone, see render-design.md §E R2) then + 2 resize tests. Before: water around the player (2026-12-26, branch `claude/festive-wozniak-liesco`; + 5 water level tests a GPU, + CTest
WaterPlayground.{SimulatedNear, ShadedNear}): only in a Linux container on a software Vulkan driver, where the water tests (measurements aside)
and the playground's and the valley's scripted runs pass; **the full suites on Windows are still to be run**. Before: in the water worktree after the playground follow-up (+ 3: WaterPlayground.{SDL3,GLFW,Stress}), Debug
1829/1829 (728 s), Release 1827/1829 (697 s: ProfilerOverheadTest's budget and Gpu/GpuTimerTest.CalibratedTimestampsFollowSteadyClock/
Device0 missed under the full load, 3/3 alone; 2026-12-21). Before: the main checkout's 2173 + 155 water tests (W7: + 28; in the worktree, whose build now has the UI, the
examples and the profiler, Debug 1826/1826 (732 s), Release 1826/1826 (642 s); 2026-12-20). Before: 2173 + 127
(W6: + 22; in the worktree Debug 1422/1422 (559 s), Release 1422/1422 (519 s); 2026-12-20). Before: 2173 + 105 (W5: + 26; in the worktree Debug 1400/1400 (561 s), Release
1399/1400 (573 s): ProfilerOverheadTest's counter budget missed once under the full load (92 ns > 80), 3/3 alone; 2026-12-20).
Before: 2173 + 79 (W4: + 28; in the worktree Debug 1374/1374 (514 s), Release
1374/1374 (475 s); 2026-12-20). Before: 2173 + 51 (W3: + 16; in the worktree Debug 1346/1346 (353 s), Release
1346/1346 (321 s); 2026-12-20). Before: 2173 + 35 (W2: + 14; in the worktree Debug 1330/1330, Release 1330/1330; 2026-12-19). Before: 2173 + 21 water tests (W1; run in the worktree `.claude/worktrees/water`, which
builds without UI, assets and animation: Debug 1316/1316 (498 s), Release 1315/1316: GlfwEventsTest.KeysCarryThePhysicalKey… read
the W key as a backtick once under load, 3/3 alone; 2026-12-19). Before: **2173**, 2026-12-17 (the module-write build failure: + CompilerDefect.ModuleWriteFailsWhileTheOldFileIsHeld, + CompileLauncher.RetriesModuleWritesWhileTheOldFileIsHeld; every compile through gfx_compile_launcher: full Release rebuild 496 s, full Debug rebuild 1029 s, no failure; Debug 2173/2173 (726 s), Release 2173/2173 (473 s)). Before: **2171**, 2026-12-17 (GPU XPBD ghost pushes: + 4 GpuXpbdRigidTest.FastBodiesPassingCornersAndSpheresAreNotPushed; Debug 2171/2171 (923 s), Release 2171/2171 (527 s)). Before: **2167**, 2026-12-17 (GPU XPBD boxes on fine meshes: + 2 GjkEpaTest (origins on an edge, expansions joined to the expanded face), + 4 GpuXpbdRigidTest.BoxesRestOnAFineTriangleMesh; Debug 2167/2167 (1287 s), Release 2167/2167 (781 s)). Before: **2161**, 2026-12-17 (the open world's debug views: no new test case, PhysicsCellActivatorTest extended; Release 2161/2161 (479 s), Debug 2161/2161 (871 s)). Before: **2161**, 2026-12-16 (the ragdolls profiled: no new test; Release 2161/2161 (451 s), Debug 2160/2161 (1019 s): WorldStreamingExample.Device1's latency check at 240 Hz presentation, fixed, then 3/3 in both builds). Before: **2161**, 2026-12-16 (open world ragdolls: + 6 JointConformanceTest.JointsKeepTheFramesOfTheirCreationWhenTheirBodiesMoveInTheSameStep, + 3 ActiveRagdollTest.ARagdollPlacedBeforeItsFirstStepKeepsItsJointsTogether, + 3 .AHitRagdollWithLittleBalanceLeftFalls; Debug 2161/2161 (996 s), Release 2161/2161 (531 s)).
Before: **2149**, 2026-12-16 (AM10.4: + GeometryCookTest.DamagedHeadsAreRecoveredFromTheFooterUnlessItIsDamagedToo; Debug 2149/2149 (1087 s), Release 2149/2149 (500 s)).
Before: **2148**, 2026-12-16 (AM10.3: + WorldSimulation.SoakSmoke, + 3 gates skipped unless GFX_RUN_BENCHMARKS=1 (AssetBenchmark.Gate, WorldSimulation.Gate, WorldSimulation.Soak); Debug 2148/2148 (1044 s), Release 2147/2148 (485 s): the soak smoke under the full load — at 0.5 ms a frame it entered cells early, then a stalled pump's record allocated in the frame (now 2 ms a frame, the list reserved; 8/8 under 32 busy processes, the CTests pass).
Before: **2144**, 2026-12-16 (AM10.2: + 1 JobSchedulerTest.TryFinishReturnsAtOnceWhileTheWorkRuns, + 1 AssetBenchmark.StreamingLatencySmoke, counted in the line below; Release 2144/2144 (507 s; the first build stopped on "failed to write compiled module: File exists", fine when rerun), Debug 2144/2144 (1055 s)).
Before: **2144**, 2026-12-15 (the open world fix: + 4 PairsAreSearchedWithinTheirOwnMotion, + 4 FastBodiesMeetMeshesAhead, + 4 AnOverflowSetThatComesAndGoesReplaysOnce, + 3 RagdollTest.PlacedPartsArriveAtOnceAndAtRest; AM10.2 so far, uncommitted: + 1 JobSchedulerTest.TryFinish…, + 1 AssetBenchmark.StreamingLatencySmoke; Debug 2138/2144 — ContactsThatCannotMeetWithinAStepAreNoConstraints and BodiesMovingTogetherAddNoColors (6) found no contacts with SWEPT_PAIRS: now run without it, then the rigid tests 97/97 —, Release 2144/2144 (435 s; a first Release build stopped on "failed to write compiled module: File exists", fine when rerun)).
Before: **2127**, 2026-12-13 (asset manager AM10.1: + 1 FramesPastTwoToThe32…; Debug 2127/2127 (953 s), Release 2126/2127 (1012 s): the readers test's own wait, fixed (AM10.1 bullet), then the asset tests 114/114 in both).
Before: **2126**, 2026-12-13 (asset manager AM9.7: + 3 AssetMigration lint tests, + 1 AnimationBridgeTest reload, + 1 AssetCookerTest.FilesWrittenDuringACookAreCookedAgainNextTime; Debug 2126/2126 (1093 s), Release 2126/2126 (961 s); a first Debug run of 2125 had 2 failures under load — the readers test and AssetBasicsExample.Device1 —, see the AM9.7 bullet).
Before: **2121**, 2026-12-13 (asset manager AM9.6: + 2 OpenWorldExample; Debug 2121/2121 (1272 s), Release 2121/2121 (1292 s)).
Before: **2119**, 2026-12-13 (asset manager AM9.5: + 2 VirtualWorldExample; Debug 2119/2119, Release 2119/2119).
Before: **2117**, 2026-12-13 (fix after AM9.4, racy file stamps: + 1 FileStampTest, + 2 FileWatcherTest/{NATIVE,SCANS}.EditsThatKeepTheStampAreReportedWhileItIsRacy; Debug 2117/2117 (1127 s); Release with AM9.5's run).
Before: **2114**, 2026-12-07 (asset manager AM9.4: + 2 WorldStreamingExample; suites run with AM9.3 in the tree: Debug 2113/2114 — FileWatcherTest/SCANS.QuickEditsOfTheSameSizeAreEachReported missed an edit whose stamp was racy, fixed next —, Release 2114/2114 (855 s)).
Before: **2112**, 2026-12-07 (asset manager AM9.3: + 2 VirtualGeometryExample; its suites ran with AM9.4 in the tree: Debug 2113/2114 — FileWatcherTest/SCANS.QuickEditsOfTheSameSizeAreEachReported missed an edit whose stamp was racy, fixed after AM9.4 —, Release 2114/2114 (855 s)).
Before: **2110**, 2026-12-07 (asset manager AM9.2: + 2 VirtualTextureExample, + 4 AssetGraphicsTest.CopiesJustSubmittedAreReadThroughTheSubmissionsWait; Debug 2110/2110 (837 s), Release 2110/2110 (997 s)).
Before: **2104**, 2026-12-07 (asset manager AM9.1: + 1 FileStampTest, + 2 FileWatcherTest QuickEdits, + 1 StandardLibraryDefect detector, + 2 AssetBasicsExample; Debug 2104/2104 (793 s), Release 2103/2104 (747 s): AssetPackSourceTest.TheManagerLoadsFromMountedPacksAndFailsDamagedChunks ran out of its 100 000 pumps once under the full load (20/20 alone) — now waits by time (pump_until_time, 60 s), then the 370 asset tests pass in both trees).
Before: **2098**, 2026-12-06 (asset manager AM8.3: + 4 PhysicsCellActivatorTest, + 1 WorldSimulation.Smoke;
Debug 2098/2098 (763 s), Release 2098/2098 (754 s)).
Before: **2093**, 2026-12-06 (asset manager AM8.2: + 15 WorldStreamerTest; Debug 2093/2093 (802 s), Release
2091/2093 (801 s): two GPU geometry tests on Intel waited for pages by counted updates under the full load — now by time (60 s),
then 107 × 3 under load and Debug pass).
Before: **2078**, 2026-12-06 (asset manager AM8.1: + 4 world tests (WorldPositionTest, WorldFormatTest,
WorldCookTest, SceneCookTest.Worlds…); Debug 2078/2078 (893 s), Release 2078/2078 (674 s) — the first Release build stopped on a
GCC -O3 maybe-uninitialized false positive copying a SceneCookSettings with its optional<SceneWorldSettings> (the test now makes
the settings anew)).
Before: **2074**, 2026-12-06 (asset manager AM7.4: + 3 GeometryCodecTest, + 2 GPU traversal measurements,
+ 1 AssetBenchmark.GeometrySmoke; Debug 2074/2074 (716 s), Release 2074/2074 (715 s)).
Before: **2068**, 2026-12-06 (asset manager AM7.3: + 5 gfx_assets_tests, + 8 gfx_geometry_gpu_tests;
Debug 2068/2068 (714 s), Release 2068/2068 (683 s)).
Before: **2055**, 2026-12-06 (asset manager AM7.2: + 8 GeometryProviderTest, + 1 gfx_geometry_allocation_tests;
Debug 2055/2055 (712 s), Release 2055/2055 (640 s)).
Before: **2046**, 2026-12-06 (asset manager AM7.1: + 10 GeometryCookTest, + 1 SceneCookTest; Debug 2046/2046 (664 s), Release 2046/2046 (743 s).
Before: **2035**, 2026-12-05 (asset manager AM6.3: + 9 gfx_virtual_texture_gpu_tests (3 × 2 GPUs, sparse
measurement × 2, the include's constants); Debug 2035/2035 (658 s), Release 2035/2035 (618 s)).
Before: **2026**, 2026-12-05 (asset manager AM6.2: + 9 VirtualTextureProviderTest, + 1 allocation test;
Debug 2026/2026 (662 s), Release 2026/2026 (614 s)). Before: **2016**, 2026-12-05 (asset manager AM6.1: + 8 VirtualTextureTest; Debug
2016/2016 (675 s), Release 2016/2016 (651 s)). Before: **2008**, 2026-12-05 (asset manager AM5.4: + 6 AssetReloadTest, + 6 FileWatcher/AssetHotReloader tests; Debug 2007/2008 — AssetManagerTest.MetadataPerAssetIsMeasured at 261.5 B (the reload fields), fixed by folding retired_frame into ready_frame, then the asset tests 283/283 —, Release 2008/2008 (656 s)). Before: **1996**, 2026-12-05 (asset manager AM5.3: + 9 gfx_assets_bridge_tests; Debug 1996/1996 — 8 GPU XPBD tests that timed out while the laptop slept and the registry test's importer count (13) rerun —, Release 1996/1996 (609 s)). Before: **1987**, 2026-12-02 (asset manager AM5.2: + 14 audio tests, + 1 allocation test; Debug 1985/1987 — the registry test's importer count and `AudioStreamState::FAILED` (a windows.h macro, caught by the macro check; now DECODE_FAILED) fixed and rerun —, Release 1987/1987 (793 s)). Before: **1972**, 2026-12-02 (asset manager AM5.1: + 9 scene/mesh/material import tests, + 4 GPU mesh uploads; Debug 1971/1972 — the registry test still expected 7 built-in importers, fixed and rerun —, Release 1972/1972 (753 s)). Before: **1959**, 2026-12-01 (asset manager AM4.4: + 3 LicenseAudit CTests; Debug 1959/1959, Release 1959/1959 (768 s)). Before: **1956**, 2026-12-01 (asset manager AM4.3: + 7 import/cooker tests, + 1 CTest AssetCooker tool check; Debug 1956/1956 (764 s), Release 1956/1956 (765 s)). Before: **1948**, 2026-12-01 (asset manager AM4.2: + 11 import/texture tests, + 4 GPU texture uploads; Debug 1948/1948 (731 s), Release 1948/1948 (737 s)). Before: **1933**, 2026-12-01 (asset manager AM4.1: + 10 gfx_asset_import_tests, + 1 compiler defect detector (§6 defect 18); Debug the asset tests + detector 121/121, Release 1933/1933). Before: **1922**, 2026-12-01 (asset manager AM3: + 17 gfx_assets_graphics_tests, + 1 decoupling scan; Debug 1922/1922 (771 s), Release 1922/1922). Before: **1904**, 2026-12-01 (asset manager AM1 + AM2, `GFX_BUILD_ASSETS` ON in build/debug and build/release:
+ 29 AM2 asset tests; Debug 1904/1904 (726 s); Release 1903/1904 — AM0's stress test under full load, fixed by pacing its threads
with the pump, then the asset tests 91/91 in both trees). Before: **1819**, 2026-11-30 (asset manager AM0, built with `GFX_BUILD_ASSETS` OFF in build/debug and build/release: + 1 JobSchedulerTest; Debug 1819/1819 (821 s), Release 1819/1819 (777 s); the asset tests (33 + allocation + decoupling + benchmark smoke) pass in build/assets-debug and build/assets-release). Before: **1818**, 2026-11-30 (headless graphics example: + 2 HeadlessExample.Device{0,1}; Release 1818/1818
(674 s); Debug 1821/1822 with 4 GPU tests another session had added then reverted (PlatformTest.WaitsEndWhenAnotherThreadPushesOrWakes
failed once under load, 3/3 alone); build/debug had lost its CMakeCache.txt — `python build.py --configure-only` rebuilt it with the
GPU backend and the profiler). Before: **1816**, 2026-11-26 (animation on the GPU AG6 + AG7: + 4 GPU active ragdoll tests, + AnimationExample.StreetOnTheGpu; Debug 1816/1816 (997 s), Release 1815/1816 (1128 s: EventConformanceTest.WorldsStepTogetherAndAnswerQueriesFromManyThreads/BOX3D found flaky under load — its readers never ran between steps —, fixed in the test and stressed 1 600 times)). Before: **1811**, 2026-11-26 (animation on the GPU AG5: + 4 GpuAdaptiveTest (ragdolls through the body feed, refusals); Debug 1811/1811 (897 s), Release 1811/1811 (891 s)). Before: **1807**, 2026-11-26 (animation on the GPU AG3 + AG4: + 4 GpuXpbdEventTest.QueryBatchesAnswerAtTheEndOfEachStepAsTheBackendsQueries, + 4 GpuAdaptiveTest; Debug 1807/1807 (964 s), Release 1807/1807 (897 s)). Before: **1799**, 2026-11-26 (animation on the GPU AG1 + AG2: + 1 LookAt CPU test, + 2 GPU IK tests; Debug 1799/1799 (864 s), Release 1799/1799 (883 s); build/debug had been reconfigured by VS Code's CMake Tools without GPU XPBD and the profiler (1281 tests listed): `python build.py --configure-only` twice restored it). Before: **1796** (AG0: + 8 GpuEvaluationTest; Debug 656 s, Release 684 s). Before: **1788**, 2026-11-26 (animation performance pass, tall walls on the GPU, the street scene: + 12 animation physics bridge tests on GPU_XPBD, + 2 GpuXpbdTest.ThinBodiesSpinningFastKeepTheirEnergyAndMomentum, + 4 GpuXpbdRigidTest.TallBrickWallsStandOnTheirWarmStartedContacts, + 1 AnimationExample.Street;
Debug 1788/1788 (856 s), Release 1788/1788 (752 s)). Before: **1769**, 2026-11-25 (animation A11: + 1 HotReloadTest, + 1 AnimationFrameProblemTest, + 1 AnimationFuzzTest;
Debug 1769/1769 (8 GPU tests that timed out while the laptop slept and the Bash-only linker detector rerun from PowerShell), Release 1769/1769 (16 sleep timeouts and the detector rerun)). Before: **1766**, 2026-11-24 (animation A10: + 2 AnimationExample (SDL3 Box3D, GLFW reference);
Debug 1765/1766 (the linker-diagnostic detector: Bash only; its PowerShell rerun found build/debug being reconfigured by VS Code's CMake Tools, cache wiped), Release the animation tests, the sample and the benchmark 102/102). Before: **1764**, 2026-11-24 (animation A9: + 10 ActiveRagdollTest (5 × Box3D, reference);
Debug 1764/1764 (the linker-diagnostic detector rerun from PowerShell), Release the animation tests 100/100). Before: **1754**, 2026-11-24 (animation A8: + 10 RagdollTest (5 × Box3D, reference), + 1 RagdollBlendTest;
Debug 1754/1754 (the linker-diagnostic detector rerun from PowerShell), Release the animation tests 90/90). Before: **1743**, 2026-11-24 (animation A7: + 7 AdaptiveMovementTest, + 1 allocation, + 4 PhysicsProbeTest (2 × Box3D, reference), + 1 decoupling;
Debug 1743/1743 (543 s; the linker-diagnostic detector rerun from PowerShell), Release the animation tests 263/263 with the platform tests the filter matched). Before: **1730**, 2026-11-23 (animation A6: + 5 InverseKinematicsTest, + 1 allocation;
Debug 1730/1730 (16 GPU tests timed out while the laptop slept, then passed when rerun; the linker detector fails only under Bash), Release the animation tests 66/66). Before: **1724**, 2026-11-23 (animation A5: + 14 TextureAnimationTest (7 × 2 GPUs);
Debug 1724/1724 (756 s; the linker-diagnostic detector fails only under Bash), Release the animation tests 60/60 (the full Release suite runs at A11)). Before: **1710**, 2026-11-18 (animation A4: + 8 gfx_animation_gpu_tests, + 1 decoupling;
Debug 1710/1710 (654 s), Release 1710/1710 (600 s; the linker-diagnostic detector, which fails only under Bash, rerun from PowerShell)). Before: **1701**, 2026-11-18 (animation A3: + 12 gfx_animation_tests, + 1 allocation, + 3 compile-failure;
Debug 1701/1701, Release 1701/1701 (541 s, 46 skips)). Before: **1685**, 2026-11-18 (animation A2: + 14 gfx_animation_import_tests, + 3 AnimationAssetSectionsTest,
+ 1 gfx_animation_embed_tests; Debug 1685/1685 (586 s), Release 1685/1685 (547 s, 46 skips); ctest from Bash this time: the
linker-diagnostic detector passed). Before: **1667**, 2026-11-17 (animation A1: + 23 gfx_animation_tests, + 1 allocation, + 1
AnimationBenchmark.Smoke; Debug 1667/1667; Release: the animation executables only, the full Release suite runs at the end of A2).
Before: **1642**, 2026-11-17 (animation A0: + 18 gfx_animation_tests, + 1 allocation test, + 1
AnimationDecoupling, + 11 core (jobs 3, binary 2, log 6); Debug 1642/1642, Release 1642/1642). Before: **1611**, 2026-11-15 (contacts reported only when wanted: + 1 WorldsReportingNoContactsPublishNone, + 6
conformance runs; Debug 1611/1611 (596 s), Release 1611/1611 (596 s)). Before: **1604**, 2026-11-15 (follow-up after PF6, small worlds' passes and a large scene alone: + 4
IslandRoundsFollowWhatTheLastStepUsed, + 1 PhysicsComparison.SingleWorld; Debug 1604/1604 (785 s); Release 1604/1604 (524 s; a first
Release run, stopped at 982/1604, had slowed the user's run of the launch configuration to 15 fps)). **Never run the full suites while the user
measures frame rates**: hundreds of GPU tests share the GPU. Before: **1599**, 2026-11-15 (follow-up after PF6, the contact cache: + 4
PushedContactsKeepTheirAnchorsAsWithEveryManifoldCached, + 4 TheContactCacheSortsOnlyThePushedContacts; Debug 1599/1599 (836 s),
Release 1599/1599 (755 s); a first Debug build stopped once on "failed to write compiled module: File exists", fine when rerun).
Before: **1591**, 2026-11-15 (follow-up after PF6, the chains: + 4 ChainsOfLinksSwingAtTheirSpeedInEitherMode,
+ 4 BodiesMovingTogetherAddNoColors, + 4 NewColorsJoinTheOverflowSetInsteadOfSpareColors; Debug 1591/1591 (579 s), Release 1591/1591
(547 s); run from PowerShell with `--timeout 900`). Before: **1579**, 2026-11-14 (follow-up after PF6, the comparison's GPU world: + 4
ContactsThatCannotMeetWithinAStepAreNoConstraints; Debug 1576/1579 (1262 s), Release 1577/1579 (891 s): the sandbox's script runs
(SDL3, GLFW; Debug also the tour) timed out under load and pass alone (39–393 s, window-paced) — their TIMEOUT is now 900). Before:
**1575**, 2026-11-14 (profiler PF6: + 3 SharedMutexTest, + 1 PhysicsComparison.Pile; Debug 1575/1575
(858 s, 8 skips), Release 1575/1575 (518 s, 46 skips: the profiler's tests with GFX_PROFILER off, Debug-only compiler/hot reload,
opt-in clipboard/RenderDoc/benchmark); run from PowerShell with `--timeout 900`; check `ctest -N` = 1575). Before: **1571**,
2026-11-11 (profiler PF5b: + 5 Tetrahedralize.*, + 4 TetrahedralMeshTest, + 20 GPU (compact
readback, resting steps, refit, fused velocity updates, tetrahedralized torus × 4); Debug 1571/1571 (606 s; the 2 stage-coverage tests
fixed then rerun), Release 1571/1571 (506 s); run from PowerShell with `--timeout 900`). Before: **1542**, 2026-11-10 (profiler PF5: + 12 flag tests (gather/coloring, passes by use, reach boxes × 4),
+ 2 storage-buffer tests; Debug 1542/1542 in 1169 s, Release 1540/1540 in 1171 s then the 2 new ones; run from PowerShell with
`--timeout 900`). Before: **1528**, 2026-11-10 (profiler PF4: + 2 GpuXpbdAllocationTest, + 4 TheOptimizationsGiveTheBaselinesBits,
+ 2 WorldsOfADeviceSharePipelinesThroughACacheFile, + 1 ScopesBegunInTheSameClockTickKeepTheOrderTheyRan; Debug 1528/1528 in 1210 s,
Release 1528/1528 in 1185 s; run from PowerShell with `--timeout 900`). Before: **1519**, 2026-11-09 (fix after G10, weighted mass splitting: + 4 AHeavyBoxUnderAClothStaysOnTheFloor;
Debug 1519/1519 in 1124 s, Release 1519/1519 in 1102 s; run from PowerShell with `--timeout 900`). Before: **1515**, 2026-11-09 (profiler PF3: + PhysicsBenchmark.Smoke, + PhysicsBenchmark.Suite (skipped unless
GFX_RUN_BENCHMARKS=1); Debug 1515/1515 in 994 s; Release 1513/1515 (the two benchmark tests not run: their executable did not compile
then), after the fix the benchmark tests pass/skip in Debug, Release and profile). Before: **1513**, 2026-11-08 (profiler PF2: + 3 gfx_physics_profiling_tests, + 8 GpuXpbdProfilingTest, + 1
recording, + 2 GPU timer; Debug 1513/1513 in 1093 s, Release 1513/1513 in 1039 s (44 skipped), profile: 68 profiler-related tests
pass; run from PowerShell with `--timeout 900`). Before: **1499**, 2026-11-08 (profiler PF1: + 2 gfx_profiler_tests, + 17 gfx_profiler_graphics_tests; Debug
1497/1497 in 965 s before the estimate test was added (then its executable 17/17), Release 1499/1499 in 914 s; profile: profiler + GPU
timer tests and compile-out pass; run from PowerShell with `--timeout 900`). Before: **1480**, 2026-11-08 (profiler PF0: + 26 gfx_profiler_tests, + 1 ProfilerCompileOut; Debug 1480/1480 in
1028 s, Release 1480/1480 in 964 s; profile build: every target built, profiler tests 25 + 1 skip; run from PowerShell with `--timeout
900`). Before: **1453**, 2026-11-08 (GPU XPBD G10, documentation: Debug 1453/1453 in 980 s, Release 1453/1453 in
968 s; skips Debug 4, Release 19; run from PowerShell with `--timeout 900`). Before: **1453**, 2026-11-08 (GPU XPBD G9: + 162 conformance cases = 27 scenarios × 6 backends, − 28 Box3D/
reference tests moved into the suite, + PhysicsExample.GPU_XPBD, + PhysicsSandbox.GPU_XPBD; skips Debug 4, Release 19; run from
PowerShell with `--timeout 900`): Debug 1453/1453 (1205 s); Release 1452/1453 (PhysicsSandbox.Tour stopped at its then 300 s
timeout: 2430 frames paced by a 50 Hz display, laptop in ASUS "Silent" mode; with TIMEOUT 900 it passed in 174 s). Sandbox runs'
durations vary wildly with window pacing (the same script 3.7 s or 220 s): unfocused windows are throttled. Before: **1317**, all passing in Debug and Release, 2026-11-02 (GPU XPBD G8: + 48 GpuXpbdEventTest = 12 × 2
GPUs × 2 solver modes, + 4 GpuXpbdEventMeasurementTest, + 2 ShapeQueryTest (flat meshes, exact box rays); skips Debug 4, Release
19; run from PowerShell with `--timeout 900`; Release 1317/1317 in 802 s; Debug 1313/1313 in 902 s before the measurement test
and the query-failure change were added — those then ran alone in Debug: 16/16). Before: **1263**, 2026-11-01 (WindowSwapchain acquisition-semaphore fix, rebased on G7: + 6
gfx_window_swapchain_tests, + 4 PresentationTest contention runs; rebased tree, Debug: 1262/1263 in 1573 s beside another session's full run on the same
GPUs — Gpu/GpuXpbdRigidTest.TheSameStepsGiveTheSameBits/Device1_GRAPH_COLORING timed out, then passed alone in 65 s; Release
not rerun after the rebase, which changed no code of the fix). On its base (G1, 1056 tests): Debug: 1055 passed (skips 4); the 1056th,
Backends/UiAccessibilityPlatformTest.AUiAutomationClientFindsTheNodesAndInvokesAButton/SDL3, **hung again** despite the G1 fix
(about 4 min at 1 s of CPU; the client thread inside query_window, blocked in UIAutomationCore's GetMessageW waiting for the
window's thread; killed by a second gdb attach, exit 0xc0000354, before the main thread's stack was read), then 3/3 alone on
SDL3 + GLFW: still open. Release (skips 19, about 106 s), three full runs: 1056/1056 once; once
Presentation/PresentationTest.FrameLatencyWaitsForPresentation/SDL3_Device1 failed (wait_for_frame_latency(5s) → TIMEOUT; it
ran beside the four new contention tests, but passed 5× alone, 3× beside them and in 3 parallel runs of all 32 presentation
tests: visible-window tests stay sensitive to load — make the contention test RUN_SERIAL if this recurs); once
SteppedWorldTest.QueriesFromManyThreadsSeeOnlyCompletedSteps failed (world_test.cpp:425, answered 0: timing under load).
Before: **1253**, all passing in Debug (721 s) and Release (687 s), 2026-11-01 (GPU XPBD G7: + 48
GpuXpbdSoftBodyTest = 12 × 2 GPUs × 2 solver modes, + 4 GpuXpbdSoftBodyMeasurementTest; skips Debug 4, Release 19; run from
PowerShell with `--timeout 900`; an earlier full Debug run of G7 timed out PhysicsSandbox.Tour (300 s, swapchain semaphore
validation error then a hang) — passed alone and in the next run). Before: **1201**, all passing in Debug (309 s) and Release (310 s), 2026-11-01 (GPU XPBD G6: + 44
GpuXpbdJointTest = 11 × 2 GPUs × 2 solver modes, + 4 GpuXpbdJointMeasurementTest, + 1 GfxTestResources.Gpus from the
test-robustness session's uncommitted CMake changes; skips Debug 4, Release 19; run from PowerShell with `--timeout 900`).
Before: **1152**, 2026-11-01 (GPU XPBD G5: + 40 GpuXpbdRigidTest = 10 × 2 GPUs × 2 solver modes, + 4
GpuXpbdRigidMeasurementTest; skips Debug 4, Release 19; run from PowerShell with `--timeout 900`). Debug 1152/1152 (250 s). Release:
1148 — the 4 others (GpuNarrowPhase tests on NVIDIA, the first to start) failed the harness's 10 s fence wait while the GPU woke
under the parallel load, and pass alone; an earlier Release run had the NVIDIA driver refuse a device (`vkCreateDevice`
INITIALIZATION_FAILED) to one GPU test, and one hung 8 h in the UI Automation test (killed). GPU tests are getting flaky under the
full parallel load (suite now ~110 GPU test processes). Before: **1108**, all passing in Debug and Release, 2026-10-31 (GPU XPBD G4: + 6 GpuNarrowPhaseTest = 3 new × 2
GPUs (meshes/fields/compounds against the CPU, the CPU's collide cases, pairs past the capacity), one renamed (…OnEveryPairOfConvexShapes);
skips Debug 4, Release 19; run from PowerShell; Release 159 s. Debug: three full runs — the first failed PhysicsSandbox.Tour once
(28.7 s, output lost; passed alone, 83 s), the second two VulkanDeviceTest SegFaults right after the validation layer loaded
(TimelineSemaphoresAreSignaledByTheCpuAndByQueues, ImagesAndViewsResolveTheirRanges; 5/5 alone), the third clean (117 s): load
flakiness in tests G4 does not touch). Before: **1102** (GPU XPBD G3: + 12 GpuNarrowPhaseTest = 6 × 2 GPUs,
+ 2 GpuNarrowPhaseMeasurementTest; skips Debug 4, Release 19; run from PowerShell; 192 000 convex pairs: 13.9 ms RTX 5060,
75.8 ms Intel, Release without validation). Before: **1088** (GPU XPBD G2: + 40 GpuBvhTest = 10 × 2 GPUs ×
2 variants, + 2 GpuBvhMeasurementTest; skips Debug 4, Release 19; run from PowerShell). Before: **1046** (GPU XPBD G1: + 28 GpuPrimitivesTest = 7 × 2 GPUs × 2 variants). Debug: 1045 passed;
the 1046th, Backends/UiAccessibilityPlatformTest.AUiAutomationClientFindsTheNodesAndInvokesAButton/SDL3, **hung for an hour** (no CTest
timeout): its main loop stopped pumping 30 s after `start` and joined the UI Automation client thread, blocked in Invoke() on a call only
the window's procedure on the main thread answers (gdb: main in jthread::join, client in UIAutomationCore GetMessageW). Fixed: frames run
until the client returns (its 20 s deadline ends it); 5/5 alone on SDL3 + GLFW. (It hung again on 2026-11-01: the client's wait was UIA's
foreground fallback, not the window's procedure — fixed 2026-11-02, §5 "Fix: the UI Automation platform test's hang".) Release (fix included): 1046/1046, skips 19, 73 s; run from PowerShell. Before: 1018, all passing in
Debug and Release (GPU XPBD G0: + 18 gfx_physics_gpu_xpbd_tests,
+ 2 Vulkan device tests (compute limits/features, 64-bit atomics + memory model), + 1 PhysicsDecoupling.GpuBackendImportsOnlyPhysicsAndGraphics;
skips Debug 4, Release 19; run from PowerShell). Before: 997 (after sandbox S6: documentation only). Before: 997 (after sandbox S5: + 7
SpatialStructureTest/N.NodesCoverEveryProxy; skips Debug 4, Release 19; run from PowerShell; the first Debug build stopped on a CRC mismatch of gfx.interface:device in gfx@synth_0 after the sandbox CMakeLists was edited during the build (a reconfigure mid-build), the rebuild and both runs clean). Before: 990 (after sandbox S4: + 1 GjkEpaTest, + 1
ReferenceTest, + 1 CTest PhysicsSandbox.Tour; skips Debug 4, Release 19; run from PowerShell; the first full Debug run had one
failure, Backends/UiWindowTest.AUiInAVisibleWindowIsDrawnAndClicked/SDL3 (the pushed click never arrived), 10/10 alone, and 3 parallel
runs of the 49 visible-window tests at -j 16 had one failure of another (MinimizedWindowsPresentNothing/GLFW_Device0): visible-window
tests are flaky under load; the second full Debug run clean). Before: 987 (after sandbox S3: + 2 ReferenceTest; the
sandbox runs now scripted; skips Debug 4, Release 19; run from PowerShell; one SegFault of
Presentation/PresentationTest.FrameLatencyWaitsForPresentation/GLFW_Device1 (NVIDIA) at the start of a full Debug run, not reproduced
in 20 runs alone nor 3 parallel runs of the 34 window tests, the next full run clean). Before: 985 (after sandbox S2: + 2 example runs
`PhysicsSandbox.{SDL3,GLFW}`; skips Debug 4, Release 19; run from PowerShell). Before: 983 (after sandbox S1: + 7 DebugDrawTest;
skips Debug 4, Release 19; run from PowerShell). Before: 976 (after PH8: + 2 example runs
`PhysicsExample.{BOX3D,REFERENCE}`, + 1 ReferenceTest, + 1 CMake defect detector; skips Debug 4, Release 19; run from PowerShell). Before: 972 (after PH7: + 15 gfx_physics_reference_tests,
+ 3 solver tests, + 1 SteppedWorldTest, + 1 CMake defect detector; skips Debug 4, Release 19; run from PowerShell). Before: 952 (after PH6: + 17 gfx_physics_dynamics_tests,
+ 4 Box3dSoftBodyTest, + 1 SteppedWorldTest; skips Debug 4, Release 19; run from PowerShell). Before: 930 (after PH5: + 12 gfx_physics_box3d_tests, + 1 TaskSchedulerTest; skips Debug 4, Release 19; run from PowerShell). Before: 917 (after PH4: + 15 gfx_physics_world_tests, + 5
ShapeQueryTest, + 1 run-time spatial structures, + 1 GJK sliver regression; skips Debug 4, Release 19; run from PowerShell). Before: 895 (after PH3: + 12 in gfx_physics_tests — 7 typed structure tests, trees, 3 broad phase, scheduler; skips Debug 4, Release 19; run from PowerShell). Before: 883 (after PH2: + 22 gfx_physics_tests, + 1 defect detector HandleInstantiatedInSeveralModulesCorruptsModuleFile; skips Debug 4, Release 19; run from PowerShell). Before: 860 (after PH1: + 16 gfx_camera_tests, + 2 camera decoupling tests; skips Debug 4, Release 19; run from PowerShell). Before: 842 (after PH0: + 20 gfx_physics_common_tests, + 8 MathTest in gfx_core_tests, + 2 PhysicsDecoupling, + 2 physics compile-failure tests; skips Debug 4, Release 19; run from PowerShell). Before: 810 (after the follow-up on submissions: + 1
submission allocation test, + 1 CTest run of gfx_vulkan_allocation_tests on physical device 0; skips Debug 4, Release 19; run
from PowerShell). Before: 808 (after the fix after U10: + 1 caret/hit-test reference test). Before: 807 (after the follow-up after U10: + 2
gfx_vulkan_allocation_tests; skips Debug 4, Release 19; run from PowerShell). Before: 805 (after U10: + 1 context test (slots in turn),
+ 1 allocation test (retained layouts reused), + 2 example runs `UiEditorExample.{SDL3,GLFW}`; skips Debug 4, Release 19; run from
PowerShell). Before U10: 801 (after U9: + 27 context tests (10 navigation,
8 shortcut, 9 accessibility; − 1 later-phase test), + 1 allocation, + 3 navigation input, + 1 UI Automation client × 2 platform
backends, + 1 compile-failure, + 1 defect detector; skips Debug 4, Release 19; run from PowerShell). Before U9: 767 (after U8:
+ 14 docking/layout tests, + 1 render × 2 GPUs, + 1 allocation, + 1 compile-failure). Before U8: 749 (after the
follow-up after U7: + 1 allocation test). Before: 748 (after U7: + 21 table/visual tests, + 1 render
× 2 GPUs, + 3 draw list, + 1 rounded image × 2 GPUs, + 1 allocation, + 1 compile-failure; skips Debug 4, Release 19; run from
PowerShell, see §8). Before U7: 718 (after the follow-up after U6: + 3
allocation tests, + 2 cache tests; skips Debug 4, Release 19). Before: 713 (after U6: + 27 structure tests, + 1 render
× 2 GPUs, + 1 allocation, + 1 compile-failure; skips Debug 4, Release 19). Before U6: 682 (after U5: + 9 text editor tests, + 26
input widget tests + 2 render × 2 GPUs, + 1 draw list, + 1 allocation, + 1 IME × 2 platform backends, + 1 compile-failure;
skips Debug 4, Release 19). Before U5: 638 (after U4: + 37 context tests + 2
render (2 GPUs), + 6 platform tests (2 backends × adapter, cursors, visible window), + 1 allocation test, + 2
compile-failure tests). Before U4: 590 (after U3: + 52 gfx_ui_draw_tests =
18 CPU + 17 × 2 GPUs, + 1 allocation test, − 5 DebugOverlay unit tests; presentation overlay test replaced by the UI one;
skips Debug 4, Release 19). Before U3: 542 (after U2: + 19 gfx_ui_text_tests,
1 gfx_ui_text_allocation_tests). Before U2: 522 (after U1: + 48
gfx_ui_atlas_tools_tests, 2 gfx_ui_atlas_embed_tests, 4 UiAtlasTool.* CLI tests; skips Debug 4, Release 27). Before U1:
468 (after U0: + 7 gfx_ui_tests,
9 gfx_ui_font_library_tests, 2 UI compile-failure tests; skips: Debug 4, Release 27). Before U0: 451 (after the P6 follow-up:
+ 5 held-input tests, 9 FrameMetrics/DebugOverlay unit tests (7 skip in Release), overlay read back from a
swapchain image × 4 (skip in Release)). After P6: 433 (+ 2 example runs
`WindowedExample.{SDL3,GLFW}` and `OnlySizesThatChangeAreReported` × 2). After P5: 429 (+ 24 presentation
tests = 6 × SDL3/GLFW × NVIDIA/Intel, visible windows, validation required). **Check `CMAKE_BUILD_TYPE` in
build/release/CMakeCache.txt** before trusting a Release run: during P5 it was found set to Debug (cause
unknown; `cmake --preset release` fixed it) — the Release skips (Debug-only compiler/hot reload) prove it.
Before P5: 405 (after P4: 69 platform tests,
24 shared backend tests (12 × SDL3, GLFW), 16 SDL3 + 9 GLFW backend tests (the two clipboard tests skipped
unless GFX_TEST_CLIPBOARD=1), 32 compilation tests; 90 Vulkan tests: NVIDIA 89 + RenderDoc via CTest; Intel 81 + 9 skipped). One unexplained
failure of `CompilationCheck.NamesDoNotCollideWithPlatformMacros` was seen once in a Debug run while the
Release build ran concurrently (output lost); not reproduced in 5 later runs, 3 of them under the same load.

### Step 2c as built (production interface, 2026-10-14)

- **Build macro**: `GFX_DEBUG_BUILD` (PUBLIC, `$<CONFIG:Debug>`) → `DEBUG_BUILD`, `SHADER_HOT_RELOAD`,
  `DEFAULT_VALIDATION_LEVEL` (COMMANDS in Debug, CREATION in Release) in enums.cppm.
- **Validation levels**: `BackendObject` stores the level (non-virtual `validation_level()`,
  `validates(level)`, protected ctor/`set_validation_level`); `InstanceDescription::validation_level`.
  CREATION = descriptions, shader/pipeline checks (backends call validators only at ≥ CREATION),
  recorder/part/execute construction checks; COMMANDS = push-constant coverage, indirect count buffer,
  trace_rays ray-generation region, Uploader texel size. Also `set_debug_name()` (pure virtual).
- **Bindless** (bindless.cppm): `BindlessIndex<Kind>` (public value, GPU data, invalid = INVALID_BINDLESS_INDEX,
  formatter), aliases SampledImageIndex/StorageImageIndex/SamplerIndex/StorageBufferIndex/
  AccelerationStructureIndex; `BindlessResourceKind` value = binding in BINDLESS_SET (0); names
  gfx_sampled_images, gfx_storage_images, gfx_samplers, gfx_storage_buffers, gfx_acceleration_structures;
  `bindless_pipeline_layout_definition()` (arrays PARTIALLY_BOUND|UPDATE_AFTER_BIND, stages ALL, push
  constants [0,128) ALL). `DeviceDescription::bindless` capacities. Resources register by default
  (`bindless = true`): Buffer::bindless_index (STORAGE), ImageView::sampled_index/storage_index,
  Sampler::bindless_index, AccelerationStructure::bindless_index (top level). Pipelines with a null layout
  use `Device::bindless_pipeline_layout()`; backends bind the table in record_begin /
  record_begin_rendering_part; `push_constants(data)` without a layout uses the bindless layout
  (`CommandBuffer::bindless_pipeline_layout()`). `Device::bindless_usage()`.
- **Shaders**: `ShaderSourceFormat::HLSL`; description `source` (renamed from glsl_source), `defines`,
  `include_directories`, `source_path`; `SpecializationConstant` + `specialization_constant(id, value)`;
  ShaderLayout gains `specialization_constants`.
- **Pipelines**: compute/graphics/RT descriptions have specialization_constants, `cache`
  (PipelineCacheHandle), `creation_mode` (IMMEDIATE/ASYNCHRONOUS on `DeviceDescription::task_scheduler`);
  pipelines have `status()` (READY/COMPILING/COMPILATION_FAILED) and `wait()`. Graphics: task, mesh,
  geometry, tessellation shaders, view_mask, `state.dynamic_states` (DynamicState bitmask; viewport,
  scissor, stencil reference, blend constants always dynamic), conservative rasterization, depth bounds,
  primitive restart, sample mask, shading rate, patch control points. `PipelineCache` (serialize,
  loaded_initial_data). Validation: `validate_compute_pipeline(layout, shader, constants)`,
  `validate_graphics_pipeline(layout, GraphicsPipelineShaders, description)` (vertex XOR mesh, task needs
  mesh, tessellation pairs, no geometry/tess with mesh, stage interface last-pre-raster→fragment,
  specialization ids), `validate_ray_tracing_pipeline(layout, description, resolve)`. LayoutMismatch +=
  STAGE_INTERFACE_MISMATCH, UNKNOWN_SPECIALIZATION_CONSTANT.
- **Ray tracing**: AccelerationStructure (+ descriptions, TriangleGeometry, BoundingBoxGeometry,
  InstanceGeometry, build description/sizes, 64-byte `AccelerationStructureInstance` with bitfields +
  `make_instance`), RayTracingPipeline (groups, shader_group_handles), ShaderBindingTable(+Region),
  `shader_binding_table_layout()`; recorder: build/copy/write properties, bind_pipeline(RT), trace_rays(_indirect).
- **Commands**: blit_image, resolve_image, clear_depth_stencil_image, `generate_mipmaps()` (library
  algorithm), clear_attachments, extended dynamic state setters, set_fragment_shading_rate,
  draw_(indexed_)indirect_count (`IndirectCount`), draw_mesh_tasks(_indirect)(_count); argument structs
  double as indirect records (static_asserted sizes); RenderingDescription view_mask +
  shading_rate_attachment; `CommandStatistics` per command buffer (counted by recorders, reset at begin);
  `ParallelRenderingScope::execute(unique_ptrs)` no longer allocates.
- **Memory / sparse / misc**: BufferView, MemoryHeapBudget + `Device::memory_budget()`,
  MemoryStatistics, persistent mapping documented; sparse_binding.cppm + `Queue::bind_sparse()`,
  `Device::sparse_image_requirements()`; Sampler reduction mode; SurfaceSupport +
  `PhysicalDevice::surface_support()`; Swapchain maximum_frame_latency, `wait_for_frame_latency()`,
  `set_hdr_metadata()`; DeviceLimits (+RT, mesh, subgroup, bindless maxima, ...); DeviceFeature += 9;
  ResourceState += SHADER_* (any stage, bindless), ACCELERATION_STRUCTURE_*, SHADING_RATE_ATTACHMENT.
- **Core features**: `CORE_FEATURES` (TIMELINE_SEMAPHORE, DYNAMIC_RENDERING, DESCRIPTOR_INDEXING);
  `select_physical_device()` skips devices lacking them (error lists what each lacks).
- **Diagnostics**: CrashDiagnostic (BREADCRUMBS = debug labels written by the GPU; VENDOR_REPORT),
  `DeviceLostError::active_markers()`/`crash_report_path()` (message "GPU was inside: a > b"),
  CaptureTool + `Device::capture_tool/begin_capture/end_capture`.
- **Library helpers on the interfaces** (backend-independent): `FrameTimeline` (pacing, frame_signal,
  deleter collect), `TransientBufferAllocator` (lock-free CAS bump allocator, persistently mapped,
  per-frame regions; frame N uses region N % frames; `write(range)` / `write(value)` rejecting ranges and
  pointers), `Uploader` (staging + barriers, upload_buffer/upload_image), `GpuProfiler` (timestamp
  scopes, read back N frames later).
- **Tests**: bindless_test, pipeline_validation_test (incl. RT data layouts), frame_resources_test (real
  threads), recorder/device/errors additions; compile-failure: TransferRecorderCannotTraceRays,
  BindlessIndicesOfDifferentKindsDoNotMix. Fake backend: FakeQueryPool, sized FakeBuffer, bindless layout
  (`default_bindless_layout()`), `use_validation_level()`, `last_timeline()`, `last_query_pool()`.
- Gotchas met: lambdas that use a local `constexpr` need it `static constexpr`; span parameters do not
  deduce from fixed-extent spans (accept contiguous ranges instead); `\n` in shell heredocs passed to
  python becomes a newline — write such scripts with the Write tool.
- **Not addressed** (documented as future): external memory/semaphore interop, multi-GPU, video,
  device-generated commands, MSVC/Clang/Linux builds (step 6 CI).

### Step 2 as built (details for the next session)

- `source/interface/`: module `gfx.interface`, 34 partitions (after 2b): common_types (Version, Extent, Offset,
  Rectangle, Viewport, ImageSubresourceRange/Layers, ComponentMapping, MemoryRequirements,
  MemoryPlacement, NativeWindow), backend_object (BackendObject : HandleIssuer; backend(),
  debug_name(), throw_unsupported(), throw_not_implemented()), shader_layout, shader_validation,
  synchronization (GlobalMemoryBarrier/BufferBarrier/ImageBarrier/BarrierBatch, buffer_barrier(),
  image_barrier(), needs_barrier(), semaphore waits/signals), commands (copy regions, draw arguments,
  ColorAttachment, DepthStencilAttachment, RenderingDescription), one partition per object (25 classes),
  recorder, frame_command_pools, interface.cppm (typed_objects and layout_compatibility removed in 2b).
- Rules applied: **non-noexcept operations** are pure virtual with an out-of-class throwing definition;
  **noexcept accessors** (handle(), size(), ...) are plain pure virtual (a noexcept body cannot throw).
  Every description member has a default initializer (GCC -Wmissing-field-initializers otherwise).
- CommandBuffer recording primitives (`record_*`) are **protected**; Recorder<Q>, RenderingScope<Q>,
  RenderingCommands, ParallelRenderingScope and RenderingPartRecorder are friends. Recorder: copies/barriers/queries/labels on every queue; compute pipeline, compute
  descriptor sets, push constants, dispatch, events, begin/end_query need COMPUTE capability;
  begin_rendering needs GRAPHICS and returns RenderingScope (viewport, scissor, graphics pipeline,
  graphics descriptor sets, push constants, vertex/index buffers, draws). Runtime check at Recorder
  construction: has_all(queue_type_capabilities(buffer.queue_type()), CAPABILITIES).
- (Removed in 2b: Device's typed front doors and `DescriptorSet::write<"name", Shader>`; see §5 for the
  run-time replacements.) Texel buffers and acceleration structures cannot be written yet (no BufferView).
- Tests: tests/unit/shader_layout, tests/unit/interface (fake backend module `gfx.tests.fake_backend`),
  10 new compilation-failure tests, macro check now scans every .cppm of source/ (837 names).
- Findings: default arguments are not inherited by overrides — call backends through interface
  references; MinGW `<windows.h>` defines min/max only for C, not C++ (MSVC defines them in C++).

### Production-readiness decisions (user, 2026-10-14) — step 2c

After a gap analysis against Unreal RHI / NVRHI / Diligent / The Forge / Dawn, the user decided:
1. **Define the whole interface now (step 2c, "as much as possible"); the next step is the Vulkan
   backend** (step 3 = factory + stubs + thread-safe handle table, 3b = real Vulkan backend). This reverses
   the earlier "no backend implementation for now".
2. **GLSL and HLSL** accepted, converted to SPIR-V at the appropriate moment (build time with
   `gfx_add_shaders()` — glslang / DXC; run time in Debug builds only).
3. **Bindless by default everywhere, AZDO (Approaching Zero Driver Overhead) at all levels.**
4. **Validation levels as recommended**: full checks in Debug; Release keeps only checks that cost
   nothing per command (creation-time checks); selectable at instance creation.
5. **Keep exceptions.**
6. **Targets: MSVC and Clang on Windows, plus Linux** (GCC/Clang). Metal ignored for now.
7. Order as recommended: 2c interface → 3 → 3b Vulkan → 4 shader toolchain → 5 samples/benchmarks →
   6 CI (MSVC/Clang/GCC, Linux), packaging, Doxygen, architecture document.

## 10. Open questions (asked, not answered yet)

00000000. ~~**Water (2026-12-17)**~~ ANSWERED 2026-12-19: docs/water-design.md §D, **every question as recommended**, every
    phase run through and committed by Claude (user). The recommendations: the water lives in gfx.physics.gpu_xpbd (exported partition `:water`, made by `GpuWorldServices::create_water()`, free `gpu_xpbd::create_water()` throws BackendCapabilityError elsewhere); storage-buffer tile pool (32 x 32 cells, halo 2, cs0 0.25 m, 4 levels); one Δt for every level, k updates per XPBD substep, replay above CFL 0.9; LOD decided on the CPU from the body mirror + GPU tile summaries read back with the step; bodies as a moving bed raise (mass conserved); forces into own arrays added by xpbd_integrate; added mass through forces; obstacles from the world's static/kinematic colliders (no second static buffer); porosity as partial walls + sidewall friction; gathers, no atomics (bit-identical); StepPhase::WATER; plan W1–W8 validated W1 first. Facts found: the prompt's porosity momentum equation is not well-balanced, its coarse/fine ghost description is reversed, "no-slip" has no meaning in inviscid SWE, its body mass source does not conserve mass, "no readbacks" conflicts with the backend's per-step readback (water data rides it); a full GPU world uses 168 of GPU_XPBD_STORAGE_BUFFERS 192 (the water needs ~30 more: 224 proposed).

0000000. ~~**Asset manager (2026-11-30)**~~ ANSWERED 2026-11-30: docs/asset-manager-design.md §14, **every question as
    recommended** (20 questions). Facts found: no meshlet/cluster/LOD, virtual-texture or feedback code exists (the prompt calls a DAG builder and a feedback pass 'existing'); no renderer, no audio; file reads today: AnimationLibrary::add_asset_file, FontAtlas::load_file, Debug GLSL sources, pipeline-cache files, profiler traces, device-fault reports, tools; **MinGW GCC has no sanitizer runtimes** (no libasan/libubsan/libtsan in ucrt64), Clang 22 packaged not installed; **Intel UHD: sparse images yes (VulkanSparseTest passes), mesh shaders no**; RTX 5060 both; MSYS2 has meshoptimizer 1.1, KTX-Software 4.4.0, OpenImageIO 3.1, OpenEXR 3.4, libtiff 4.7.1, LZ4, Draco 1.5.7, DirectXTex 2.0.9, opus, opusfile, Google Benchmark 1.9.5 (xxHash 0.8.3 installed) — but **MSYS2's OpenImageIO depends on ffmpeg/libraw/libheif (LGPL/GPL) and its libtiff on jbigkit (GPL-2.0)**: fetch and build with controlled options instead; machine: one NVMe SSD (Micron 477 GB, 193 GB free), 15.6 GB RAM.

000000. ~~**Animation system (2026-11-17)**~~ ANSWERED 2026-11-17: docs/animation-design.md §9, **every question as
    recommended** (22 questions). Proposed and accepted:
    four targets (`gfx::animation` core+profiler only; `gfx::animation_import` cgltf + ufbx + own BVH; `gfx::animation_gpu`;
    `gfx::animation_physics`), build-time import into in-place `.gfxanim`, own runtime (not ozz/ACL), core additions
    `gfx.core.jobs` (physics TaskScheduler moved, aliases kept), `gfx.core.hash`, `gfx.core.log`; stable-PD muscle torques.
    Facts found: physics has **no character controller**, **no joint drive toward an orientation** (motors are velocity-only;
    CONE_TWIST circular cone, no motor; Box3D refuses SIX_DEGREES_OF_FREEDOM); core `Transform` has **no scale**; no logging
    facility anywhere; MSYS2 has fastgltf 0.9.0, assimp 6.0.5, meshoptimizer 1.1, simdjson (none installed), no cgltf/ufbx
    packages; gcov installed, gcovr not; Blender not installed. Mermaid check page in this session's scratchpad
    (mermaid_check/index.html, `?version=&file=`).

00000. ~~**Profiler + performance (2026-11-08)**~~ ANSWERED 2026-11-08: docs/profiler-performance-design.md §D, **every
    question as recommended**. **Baseline measured** (temporary program, Release, factory worlds, GPU = RTX 5060, Box3D on 16 scheduler
    threads of the i9-14900HX 24C/32T, 16 GB): step ms Box3D / GPU — 10k boxes 5.9 / 9.0; 50k boxes 36.8 / 25–31; pyramid
    29 890 boxes 64.6 / 42–48; 100 chains × 200 rods 13.6 / 12–15; cloth 99 856 particles 16.9 (framework CPU XPBD) / 20.3–20.8.
    Temporary print in `simulate()` (reverted): GPU work ≈ 2.8 ms at 50k boxes; **framework (SteppedWorld, outside simulate)
    6–15 ms**; CPU readback + events 3.6–13 ms; per-step layouts 1–5.7 ms; recording 0.8–4.2 ms; **630–810 dispatches and as
    many barriers per step**; pyramid GPU solver 12 ms. Box3D's own broad/narrow/solver = 4.2 of 36.8 ms (50k boxes). GPU world
    creation 46 s cold (NVIDIA shader cache), 0.4–2.7 s warm (no PipelineCache used, pipelines per world). Graphics facts:
    no calibrated timestamps in the interface; primary command buffers begun with flags 0 (resubmittable in Vulkan);
    CommandStatistics counts dispatches/barriers; GpuProfiler helper + backend StepTimer exist. The baseline program is kept
    in this session's scratchpad (baseline_check.cpp). Key recommendations: gfx::profiler (core only) + bridge
    gfx::profiler_graphics; macros in gfx/profiler.hpp (modules cannot export macros); flags in GpuXpbdDescription; preset
    `profile`; order by measurement (framework + CPU side first); persistent kernels only without inter-workgroup waits.

0000. ~~**GPU XPBD physics backend (2026-10-31)**~~ ANSWERED 2026-10-31: docs/gpu-xpbd-design.md §D, **every question as
    recommended** (interface as built, GPU_XPBD only, factory device + direct entry gfx.physics.gpu_xpbd, separate target + option
    OFF, graphics additions, one readback per step, synchronous GPU queries, λ reset per substep, islands, replay on overflow,
    conformance suite in G9, phases G0–G10). Facts found: no shared conformance suite exists (Box3D/reference/framework tests are separate); `IntegratorKind::XPBD`
    and `SolverKind::XPBD` already exist; the graphics interface does not report subgroup operations, 64-bit atomics, the
    storage-buffer range, shared memory size or the Vulkan memory model (nothing wired in the Vulkan backend);
    `PhysicsWorldDescription` has no device slot and physics targets must not link graphics (gfx_require_decoupled); the
    prompt's λ rules contradict each other (reset per substep vs kept across substeps) and its δ formula and treelet attribution
    are wrong (Karras & Aila 2013).

000. **Physics + camera (2026-10-24)**: docs/physics-design.md §D (17 questions, each with a recommendation). Facts found:
    Box3D is real (erincatto/box3d, announced 2026-06-30, MIT, C17, alpha, tag v0.1.0, PRs disabled, MinGW preset):
    sphere/capsule/hull + static-only mesh/height field/baked compound (boxes = b3BoxHull, no cylinder/cone); joints parallel,
    distance, filter, motor, prismatic, revolute, spherical (cone+twist), weld, wheel; force/torque thresholds → joint events
    only; one friction coefficient + rolling resistance; sensors begin/end; queries; enqueueTask/finishTask; deterministic;
    **no soft bodies, no six-DOF, nothing pluggable** (shapes, solver, integrator, broad phase). MSYS2: glm 1.0.3, Jolt 5.3.0
    (upstream 5.6.0), Bullet 3.25, no Box3D; none installed. GCC 16 folds std::sqrt/sin/tan/atan2/abs/fma in constant
    expressions (even -pedantic-errors), not portable (C++26).

00. ~~**UI system (2026-10-16)**~~ ANSWERED 2026-10-17 (docs/ui-design.md §D): audio ignored altogether; build on
    gfx.platform; same repository (source/ui); core unchanged (Handle/Identifier); UiCapabilityError yes (alias);
    delete DebugOverlay's bitmap font in U3; build-time atlas + `#embed` + consteval validation; .notdef + report
    now, optional run-time SDF cache later; phases U0–U10 in order; FreeType fetched and pinned; UIA vs AccessKit
    decided in U9 after a trial; fetched OFL test fonts. Facts: GCC 16 has flat_map/mdspan/pmr, no constexpr cmath;
    `#embed` works in modules (C++26 extension: -Wno-c++26-extensions on generated files only); MSYS2 packages
    exist for freetype, harfbuzz, libunibreak, woff2, brotli, zstd (only zstd is installed); none for msdfgen,
    msdf-atlas-gen, SheenBidi.
0. **Platform library (2026-10-15)** — answers recorded in docs/platform-design.md §D: restructure into
   source/{core,graphics,platform} (graphics namespace/modules unchanged) YES; one error hierarchy in
   core (`BackendIdentity`) YES; `NativeWindowHandle` in core with OS handles only YES; naming deviations
   (`WindowHandle`/`Window`, `KeyModifier::CONTROL`, `*Identifier`, `PlatformBackendKind`,
   `DELETE_FORWARD`) YES; dependencies: find_package + FetchContent fallback (GLFW 3.4, SDL3 3.4.10
   static), nlohmann-json, stb_image; Vulkan presentation YES ("the windowed example should really
   run"); hold/tap triggers + rumble/LEDs now, sensors/AXIS_3D later; window tests allowed; **no gamepad**
   (inject events, SDL virtual gamepads); **no std::variant** at first (reverted, see follow-up); **threading model of commercial engines** (researched:
   Unreal, Unity, Godot, SDL3, GLFW — design A9: main thread owns the platform and pumps; input once per
   game frame, immutable frame shared with jobs, double-buffered; EventChannel SPSC for a separate game
   thread; render thread never touches platform/input, reads window sizes via atomics).
   **Follow-up (2026-10-15):** events and NativeWindowHandle use **std::variant** (preferred to a union;
   DescriptorResource unchanged); **backends SDL3 and GLFW only** (no headless; others reported as not
   built); A9 threading model confirmed. **Implementation started: P0 (restructure).**
   Facts: MSYS2 has glfw 3.4, sdl3 3.4.10, nlohmann-json 3.12, stb, benchmark (none installed; pacman is
   `C:\msys64\usr\bin\pacman.exe`, not on the Git Bash PATH). Graphics `NativeWindow{connection, window}`
   carries no windowing-system tag; the Vulkan instance enables no surface extensions yet.

1. Keep `import std` + `--allow-multiple-definition`, or switch modules to global-module-fragment
   `#include`s (recommended by Claude: avoids the linker flag and the experimental CMake gate)?
2. Handle tags as `struct` (current) or `class`?
3. Did "builder folder" mean the build **output** directory (currently `build/`)?
4. Add a Doxygen HTML target (needs the MSYS2 `doxygen` package)?
5. (Step 2) Render-graph gaps found: secondary command buffers inside a dynamic rendering pass —
   **done in 2b** (parallel rendering passes); still open: no BufferView object for texel buffers. Add it?
6. (Step 2) Value types named `Extent`/`Offset`/`Rectangle` (no `2D`/`3D` suffix, per the no-abbreviation
   rule; Extent has depth = 1 by default). OK?
**Step 2b done** (2026-10-14): see §5 (shader layouts, shaders, hot reload, parallelism) and §6.6. Files:
source/interface/{shader_layout, shader_validation (replaces layout_compatibility), pipeline_layout,
shader_module, descriptor_set, commands, command_buffer, recorder, frame_command_pools, device}.cppm;
typed_objects.cppm and layout_compatibility.cppm deleted (the user's index still has the old staged
versions: they need `git add -A`). Tests: tests/unit/shader_layout/shader_validation_test.cpp,
tests/unit/interface/{device,recorder,frame_command_pools}_test.cpp (parallel parts recorded on real
std::jthreads), fake backend resolves handles and calls the validators; compile-failure tests: 6 removed
(typed pipelines x2, typed descriptor writes x2, typed push constants, GLSL reflection), 3 added
(ParallelRenderingScopeCannotDraw, RenderingPartsCannotRecordBarriers, PushConstantsRejectPointers) + the
defect detector. README examples (blur with reflected layout; parallel G-buffer) compiled with -Werror.
`gfx_add_shaders()` is referenced in messages/README but arrives in step 4.

7. ~~**Shader redesign requested by the user (2026-10-14)**~~ ANSWERED: all recommendations accepted, done in step 2b. before Step 2 is committed: the user doubts the
   consteval GLSL reflection ("not what commercial engines do") and wants the shader pipeline rebuilt the
   commercial way, with SPIR-V support. Claude proposed: build-time GLSL→SPIR-V (glslang via CMake),
   SPIR-V as the primary input, **run-time reflection (SPIRV-Cross) as the authority**, validation at
   pipeline creation (existing check logic reused at run time), pipeline layouts explicit or derived from
   reflection, descriptor writes by name (looked up once) or by index, push-constant size checked at run
   time, run-time GLSL compiler Debug-only by default (CMake option for Release), hot reload accepted when
   the new shader still fits the pipeline layouts using it, pipelines rebuilt behind the same handles.
   Removes the consteval reflector, GlslShader/DeclaredShader, TypedShaderModule/TypedPipelineLayout, typed
   Device front doors, write<"name", S>, push_constants<S> and their compile-failure tests; keeps
   Recorder<Q>/RenderingScope. Optional extra asked: build-time generated C++ headers (sokol-shdc style).
   Awaiting the user's decisions.
8. ~~**Parallel rendering requested**~~ ANSWERED (done in step 2b; "frames" read as threads, pool ring added). ("add what is missing for CommandPool (split renderpass across
   frames)"): Claude read "frames" as threads/command buffers (a pass cannot span frames) and proposed
   begin_parallel_rendering() → ParallelRenderingScope (inheritance(), execute(parts)) with a
   RenderingPartRecorder for secondary buffers (draw-state commands only), plus an optional per-thread,
   per-frame-in-flight pool ring reset through a timeline semaphore. Awaiting confirmation.
