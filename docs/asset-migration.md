# Loading through the asset manager: the libraries' migration

Since asset manager step AM9.7 (2026-12-13) the asset manager is the one path by which run-time content reaches the libraries:
no library opens a file to load content. A library takes **bytes** (embedded at build time, or handed over by the asset
manager), and the asset manager — packs, budgets, priorities, deduplication, hot reload — does the reading. This page lists
what moved, what each migrated library looked like before and after, what still reads files and why, and the check that keeps
it so. The design behind it is [asset-manager-design.md](asset-manager-design.md) §10 ("Existing file reads and what happens to
them"); the formats are in [asset-formats.md](asset-formats.md).

## 1. What moved

| Before | After | Bridge |
|---|---|---|
| `gfx::animation::load_asset_file(path)` | removed: the asset manager reads `.gfxanim` files (`AnimationAsset`), or the application embeds them (`gfx_add_animation_assets(... EMBED MODULE ...)`) | `gfx::assets_animation` |
| `AnimationLibrary::add_asset_file(path)` | `AnimationLibraryAssets::add(reference)` (an `AnimationAsset` READY in the manager), or `AnimationLibrary::add_asset(bytes)` | `gfx::assets_animation` |
| `AnimationLibrary::poll_changes()` (Debug: the library compared its files' times) | `AnimationLibraryAssets::update()` after each `AssetManager::pump()`: each reload the manager reports goes to **`AnimationLibrary::reload_asset(contents, bytes)`** (the same rules: clips replaced behind their handles, a changed skeleton refused) | `gfx::assets_animation` |
| `AnimationLibrary::watched_contents(path)` | `AnimationLibraryAssets::contents(handle)` | `gfx::assets_animation` |
| `AssetReload::path` | gone (the manager's `AssetReload` names the asset by handle and GUID) | — |
| `gfx::ui::FontAtlas::load_file(path)` | `UiAtlasAsset` (the asset manager loads and decompresses the atlas on its workers), or `FontAtlas::load(bytes)` for an embedded atlas (`gfx_add_ui_atlas(... EMBED ...)`) | `gfx::assets_ui` |

Hot reload is no longer a Debug-only feature of the animation library: the asset manager reloads in any build when asked
(`AssetManager::reload()`), and its `AssetHotReloader` (tools, `gfx::asset_import`) watches and cooks the sources again while
the application runs.

## 2. The animation library

Before (the library read the file, remembered it, and polled its time once a frame in Debug builds):

```cpp
gfx::animation::AnimationLibrary library;
const gfx::animation::AssetContents hero = library.add_asset_file("content/hero.gfxanim");
// each frame, outside AnimationSystem::update():
for (const gfx::animation::AssetReload& reload : library.poll_changes())
{
    log(reload.path, reload.result);
}
```

After (the asset manager reads the file from a pack; the bridge hands its reloads to the library):

```cpp
manager.register_type<gfx::assets::AnimationAsset>();
gfx::animation::AnimationLibrary library;
gfx::assets::AnimationLibraryAssets animations{manager, library};
gfx::assets::AssetReference<gfx::assets::AnimationAsset> hero = manager.request<gfx::assets::AnimationAsset>(hero_guid);
// ... pumped until READY (or a bundle with the rest of the level):
const gfx::animation::AssetContents& contents = animations.add(hero);
// each frame, after manager.pump(frame) and before AnimationSystem::update():
for (const gfx::animation::AssetReload& reload : animations.update())
{
    log(reload.result, reload.clips, reload.message);
}
```

`AnimationLibraryAssets` keeps a reference to each asset it added (the manager keeps it loaded) and the library's handles stay
valid across reloads: characters keep playing the same clip handles and rebind at their next update (`report.rebound`, flag
`CLIPS_REBOUND`). A reload the manager could not load (a damaged new version) keeps the old clips and is reported
`UNREADABLE`; a version whose skeletons changed is `REFUSED`. An application without the asset manager calls
`AnimationLibrary::add_asset(bytes)` and, when it has new bytes, `reload_asset(contents, bytes)` itself.

## 3. The UI library

Before:

```cpp
const std::shared_ptr<const gfx::ui::FontAtlas> atlas = gfx::ui::FontAtlas::load_file("content/fonts.uiatlas");
const gfx::ui::FontAtlasHandle fonts = context.fonts().add_atlas(atlas);
```

After (through the asset manager; the atlas is validated and its pages decompressed on the manager's workers):

```cpp
manager.register_type<gfx::assets::UiAtlasAsset>();
gfx::assets::AssetReference<gfx::assets::UiAtlasAsset> fonts = manager.request<gfx::assets::UiAtlasAsset>(fonts_guid);
// ... once READY:
const gfx::ui::FontAtlasHandle atlas = context.fonts().add_atlas(manager.get(fonts).atlas);
```

or, as every example does, embedded at build time (`gfx_add_ui_atlas(<target> NAME <name> ... EMBED MODULE <module>)`) and
loaded in place with `FontAtlas::load(std::span<const std::byte>)`.

## 4. What still opens files, and why

Not every file is content. These read or write files themselves, on purpose:

| Where | What | Why it stays |
|---|---|---|
| `source/assets/storage/` | the virtual filesystem, packs, IO backends | it *is* the asset manager's reading |
| `source/assets/import/`, `source/assets/tools/` | importers, the cooker, its derived-data cache, the file watcher, generated GLSL | build-time tools (`gfx::asset_import` is never linked into a shipped program) |
| `source/animation/import/` | `gfx_animation_importer` and its importers (cgltf, ufbx, assimp) | build-time tool |
| `source/ui/font/`, `source/ui/tools/` | `gfx_ui_atlas_builder` and its font sources | build-time tool |
| `graphics/shaders/shader_compiler.cpp`, `vulkan_pipelines.cpp` | GLSL sources and includes compiled at run time, shader hot reload | Debug builds only: the graphics library's development path (Release loads compiled SPIR-V) |
| `vulkan_diagnostics.cpp` | the device-fault report written after a device loss | a diagnostic output, not content |
| `physics/gpu_common/gpu_common.cpp` | the pipeline cache file of the GPU libraries of physics and water | a cache the application names, not content |
| `profiler/binary_trace.cpp` | profiler traces written and read back | a diagnostic output |

The platform library's `decode_image()` (icons and cursors) takes bytes and never read files; it stays for applications without
the asset manager (`ImageData` also accepts cooked RGBA8). Tests, examples, benchmarks and tools outside `source/` are not
checked: they write sources, packs and reports on purpose.

## 5. The check

The CTest **`AssetMigration.SourcesOpenFilesOnlyThroughTheAssetManager`** (`cmake/scripts/GfxCheckFileReads.cmake`) scans every
source under `source/` for `std::ifstream`, `std::ofstream`, `std::fstream`, `fopen`, `_wfopen`, `freopen`, `fread`, `_wopen`,
`CreateFile`, `ReadFile` and `stbi_load` (comment lines skipped) and fails on any outside the allow-list of §4, which lives in
`tests/assets/CMakeLists.txt` with a reason per entry; an entry naming a path that no longer exists fails it too. Two more tests
check the check: `AssetMigration.FileReadsOutsideTheAllowListAreFound` (a fixture library loading with `std::ifstream`, `fopen`
and `stbi_load`, beside an allowed tool and cache and a `stbi_load_from_memory` that is no file read) and
`AssetMigration.StaleAllowListEntriesAreFound`. Run on the sources before AM9.7, it names the two loaders this step removed
(`animation/system/system.cpp`, `ui/text/font_atlas.cpp`).

A new library that needs content takes bytes and gets an asset type in a bridge (`source/assets/<library>/`, as
`gfx::assets_animation`, `gfx::assets_physics`, `gfx::assets_ui`); a new build-time tool, cache or diagnostic output is added
to the allow-list with its reason.
