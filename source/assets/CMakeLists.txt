# ==============================================================================
# The asset libraries (docs/asset-manager-design.md). AM0 builds the runtime's foundation and core:
#   gfx::assets   enumerations, handles and GUIDs, errors, the foundation (lock-free queues, sharded counters, Task
#                 coroutines) and the core (asset types, sources, GUID redirects, the AssetManager: asset table, entry words,
#                 requests, references, bundles, coroutine loads, the pump) (`import gfx.assets;`), on gfx::core and the
#                 profiler only: no graphics, platform, UI, physics or animation, which the build checks
#                 (gfx_require_decoupled) along with the modules its sources import (tests/assets).
#                 AM1 adds the storage layer (`gfx.assets.storage`): XXH3 checksums, zstd and LZ4 chunks, normalized paths,
#                 the `.gfxpack` format (docs/asset-formats.md), IO backends (completion port, thread pool, fault
#                 injection), mapped files, the read planner, the virtual filesystem and PackAssetSource; the operating
#                 system's files and the codecs in plain translation units behind std-free headers (native_files, codecs).
# ==============================================================================
include(GfxDecoupling)
include(GfxDependencies)
gfx_require_zstd()
gfx_require_lz4()
gfx_require_xxhash()
gfx_require_ktx()
gfx_require_meshoptimizer()
gfx_require_dgf()
gfx_require_opusfile()
gfx_require_stb_vorbis()

set(GFX_ASSETS_FORBIDDEN_DEPENDENCIES gfx gfx_platform gfx_platform_graphics gfx_ui gfx_ui_platform gfx_ui_atlas_tools
    gfx_physics_common gfx_physics_components gfx_physics gfx_camera
    gfx_animation gfx_animation_import gfx_animation_gpu gfx_animation_physics
    CACHE INTERNAL "Targets the asset runtime must not depend on")

add_library(gfx_assets)
add_library(gfx::assets ALIAS gfx_assets)
target_sources(gfx_assets
    PUBLIC
        FILE_SET public_modules TYPE CXX_MODULES
        BASE_DIRS ${CMAKE_CURRENT_SOURCE_DIR}
        FILES
            assets.cppm
            enums.cppm
            handles.cppm
            errors.cppm
            foundation/foundation.cppm
            foundation/queues.cppm
            foundation/counters.cppm
            foundation/task.cppm
            foundation/histogram.cppm
            core/core.cppm
            core/gpu.cppm
            core/gpu_records.cppm
            core/types.cppm
            core/source.cppm
            core/residency.cppm
            core/manager.cppm
            storage/storage.cppm
            storage/codecs.cppm
            storage/paths.cppm
            storage/pack.cppm
            storage/io.cppm
            storage/filesystem.cppm
            storage/pack_source.cppm
            types/types.cppm
            types/blob.cppm
            types/shader.cppm
            types/texture.cppm
            types/mesh.cppm
            types/audio.cppm
            types/audio_stream.cppm
            types/physics_data.cppm
            types/virtual_texture.cppm
            types/geometry.cppm
            types/world.cppm
            virtual_texture/provider.cppm
            geometry/provider.cppm
            world/streamer.cppm
    PRIVATE
        errors.cpp
        foundation/counters.cpp
        core/gpu.cpp
        core/gpu_records.cpp
        core/source.cpp
        core/residency.cpp
        core/manager.cpp
        storage/codecs_module.cpp
        storage/paths.cpp
        storage/pack.cpp
        storage/io.cpp
        storage/filesystem.cpp
        storage/pack_source.cpp
        types/types.cpp
        types/texture.cpp
        types/mesh.cpp
        types/audio.cpp
        types/audio_stream.cpp
        types/physics_data.cpp
        types/virtual_texture.cpp
        types/geometry.cpp
        types/world.cpp
        virtual_texture/provider.cpp
        geometry/provider.cpp
        world/streamer.cpp
        types/ktx_codec.cpp        # plain translation unit: libktx
        types/mesh_codec.cpp       # plain translation unit: meshoptimizer
        types/dgf_codec.cpp        # plain translation unit: AMD's DGFLib
        types/audio_codec.cpp      # plain translation unit: opusfile, stb_vorbis
        storage/codecs.cpp         # plain translation unit: xxHash, zstd and LZ4 headers
        storage/native_files.cpp)  # plain translation unit: <windows.h> (or POSIX) files, completion ports, mappings

target_compile_features(gfx_assets PUBLIC cxx_std_23)
target_link_libraries(gfx_assets
    PUBLIC gfx::core gfx::profiler
    # xxHash before LZ4: LZ4's lib/ holds an older xxhash.h of its own, and include directories follow this order.
    PRIVATE gfx::project_options gfx::xxhash gfx::zstd gfx::lz4 gfx::ktx gfx::meshoptimizer gfx::dgf gfx::opusfile gfx::stb_vorbis)
gfx_require_decoupled(gfx_assets FORBIDDEN ${GFX_ASSETS_FORBIDDEN_DEPENDENCIES})

# The GLSL include of virtual textures (AM6.3: gfx/assets/virtual_texture.glsl): shaders sampling them add this directory to
# their gfx_add_shaders() include directories.
set(GFX_ASSETS_SHADER_INCLUDE_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/virtual_texture/shaders/include
    CACHE INTERNAL "Include directory of the asset libraries' GLSL headers")

# AM7.3: the GLSL of the records virtualized-geometry shaders read (gfx/assets/geometry_records.glsl) is written at build time
# by gfx_asset_shader_records from the C++ descriptions of the records (GpuRecordLayout: gfx.assets.types, gfx.assets.geometry),
# so shaders and the CPU cannot drift; the file is rewritten only when its text changes. Shaders using the asset libraries'
# includes (virtual textures, gfx/assets/geometry.glsl) pass GFX_ASSETS_SHADER_INCLUDE_DIRECTORIES to gfx_add_shaders()'s
# INCLUDE_DIRECTORIES and GFX_ASSETS_SHADER_DEPENDENCIES to its DEPENDS.
set(_gfx_assets_generated_shaders ${CMAKE_CURRENT_BINARY_DIR}/shaders/include)
add_executable(gfx_asset_shader_records tools/shader_records.cpp)
target_link_libraries(gfx_asset_shader_records PRIVATE gfx::assets gfx::project_options)
include(GfxRuntimeDeployment)
gfx_deploy_runtime_dependencies(gfx_asset_shader_records)
add_custom_command(
    OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/shader_records.stamp
    BYPRODUCTS ${_gfx_assets_generated_shaders}/gfx/assets/geometry_records.glsl
    COMMAND gfx_asset_shader_records ${_gfx_assets_generated_shaders}
    COMMAND ${CMAKE_COMMAND} -E touch ${CMAKE_CURRENT_BINARY_DIR}/shader_records.stamp
    DEPENDS gfx_asset_shader_records
    COMMENT "Writing the GLSL of the asset libraries' GPU records"
    VERBATIM)
add_custom_target(gfx_asset_shader_records_glsl ALL DEPENDS ${CMAKE_CURRENT_BINARY_DIR}/shader_records.stamp)
set(GFX_ASSETS_SHADER_INCLUDE_DIRECTORIES
    ${CMAKE_CURRENT_SOURCE_DIR}/virtual_texture/shaders/include
    ${CMAKE_CURRENT_SOURCE_DIR}/geometry/shaders/include
    ${_gfx_assets_generated_shaders}
    CACHE INTERNAL "Include directories of the asset libraries' GLSL headers, the generated ones included")
set(GFX_ASSETS_GEOMETRY_RECORDS_GLSL ${_gfx_assets_generated_shaders}/gfx/assets/geometry_records.glsl
    CACHE INTERNAL "The generated GLSL of the records virtualized-geometry shaders read")
set(GFX_ASSETS_SHADER_DEPENDENCIES gfx_asset_shader_records_glsl ${GFX_ASSETS_GEOMETRY_RECORDS_GLSL}
    CACHE INTERNAL "What shaders including the asset libraries' GLSL headers depend on (the generated records)")

# ------------------------------------------------------------------------------
# gfx::asset_import (AM4, tools only): the importer interface, intermediate representations, the registry, adapters over
# permissively licensed libraries (stb_image; DirectXTex; OpenEXR; glslang + SPIRV-Cross; nlohmann/json; libktx through the runtime's
# TextureAsset) and cooking into the runtime's formats — textures: mip levels and BC1–BC7 encoding, KTX2 (AM4.2)
# (`import gfx.assets.import;`). Third-party headers only in plain translation units behind std-free headers.
# ------------------------------------------------------------------------------
if(GFX_BUILD_ASSET_IMPORT)
    gfx_require_stb_image()
    gfx_require_directxtex()
    gfx_require_openexr()
    gfx_require_cgltf()
    gfx_require_draco()
    gfx_require_dr_libs()
    gfx_require_glslang()
    gfx_require_spirv_cross()
    gfx_require_nlohmann_json()
    add_library(gfx_asset_import)
    add_library(gfx::asset_import ALIAS gfx_asset_import)
    target_sources(gfx_asset_import
        PUBLIC
            FILE_SET public_modules TYPE CXX_MODULES
            BASE_DIRS ${CMAKE_CURRENT_SOURCE_DIR}
            FILES
                import/import.cppm
                import/context.cppm
                import/imported.cppm
                import/importer.cppm
                import/registry.cppm
                import/adapters.cppm
                import/cook.cppm
                import/meta.cppm
                import/cache.cppm
                import/cooker.cppm
                import/watcher.cppm
                import/hot_reload.cppm
                import/virtual_texture.cppm
                import/geometry.cppm
        PRIVATE
            import/import.cpp
            import/stb_image_importer.cpp
            import/glslang_importer.cpp
            import/blob_importers.cpp
            import/directxtex_importer.cpp
            import/openexr_importer.cpp
            import/gltf_importer.cpp
            import/scene_cook.cpp
            import/world_cook.cpp
            import/audio_importers.cpp
            import/audio_cook.cpp
            import/data_importers.cpp
            import/ktx_importer.cpp
            import/texture_cook.cpp
            import/meta.cpp
            import/cache.cpp
            import/cooker.cpp
            import/watcher.cpp
            import/hot_reload.cpp
            import/virtual_texture_cook.cpp
            import/geometry_cook.cpp
            import/stb_image_codec.cpp   # plain translation unit: stb_image (static implementation)
            import/directxtex_codec.cpp  # plain translation unit: DirectXTex (<windows.h>)
            import/openexr_codec.cpp     # plain translation unit: OpenEXR
            import/scene_codec.cpp       # plain translation unit: Draco, meshoptimizer
            import/dr_libs_codec.cpp     # plain translation unit: dr_wav, dr_flac, dr_mp3
            import/opus_encode.cpp       # plain translation unit: libopus, libogg
            import/shader_compiler.cpp   # plain translation unit: glslang and SPIRV-Cross
            import/json_canonical.cpp    # plain translation unit: nlohmann/json
            import/directory_watch.cpp   # plain translation unit: ReadDirectoryChangesW
            import/cluster_lod.cpp       # plain translation unit: meshoptimizer's clusterlod.h
            import/dgf_encode.cpp)       # plain translation unit: AMD's DGFBaker
    target_compile_features(gfx_asset_import PUBLIC cxx_std_23)
    target_link_libraries(gfx_asset_import
        PUBLIC gfx::assets
        PRIVATE gfx::project_options gfx::stb_image gfx::glslang gfx::spirv_cross gfx::nlohmann_json gfx::directxtex gfx::openexr gfx::cgltf gfx::draco
                gfx::meshoptimizer gfx::dgf_baker gfx::dr_libs gfx::opus gfx::ogg)
    # GCC 16's jump threading miscompiles stb_image's flat HDR loop, which a goto enters from the run-length branch: rows
    # past the first land at twice their offset, out of the image (toolchain defect 18,
    # CompilerDefect.JumpThreadingMiscompilesALoopEnteredByAGoto).
    if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
        set_source_files_properties(import/stb_image_codec.cpp PROPERTIES COMPILE_OPTIONS -fno-thread-jumps)
    endif()
    # The build-time tool behind gfx_add_assets() (cmake/GfxAssets.cmake).
    add_executable(gfx_asset_cooker import/tools/cooker_tool.cpp)
    target_link_libraries(gfx_asset_cooker PRIVATE gfx::asset_import gfx::project_options)
    include(GfxRuntimeDeployment)
    gfx_deploy_runtime_dependencies(gfx_asset_cooker)
    gfx_require_decoupled(gfx_asset_import FORBIDDEN gfx gfx_platform gfx_platform_graphics gfx_ui gfx_ui_platform gfx_ui_atlas_tools
                          gfx_physics_common gfx_physics_components gfx_physics gfx_camera
                          gfx_animation gfx_animation_import gfx_animation_gpu gfx_animation_physics)
endif()

# ------------------------------------------------------------------------------
# gfx::assets_graphics (AM3): the bridge to the graphics library — GraphicsGpuSink, the GpuSink of gfx::assets over a
# gfx Device (`import gfx.assets.graphics;`). The runtime above stays free of graphics.
# ------------------------------------------------------------------------------
if(GFX_BUILD_ASSETS_GRAPHICS)
    add_library(gfx_assets_graphics)
    add_library(gfx::assets_graphics ALIAS gfx_assets_graphics)
    target_sources(gfx_assets_graphics
        PUBLIC
            FILE_SET public_modules TYPE CXX_MODULES
            BASE_DIRS ${CMAKE_CURRENT_SOURCE_DIR}
            FILES graphics/graphics.cppm
        PRIVATE graphics/graphics_gpu_sink.cpp
                graphics/virtual_texture_feedback.cpp)
    target_compile_features(gfx_assets_graphics PUBLIC cxx_std_23)
    target_link_libraries(gfx_assets_graphics
        PUBLIC gfx::assets gfx::graphics
        PRIVATE gfx::project_options)
    gfx_require_decoupled(gfx_assets_graphics FORBIDDEN gfx_platform gfx_platform_graphics gfx_ui gfx_ui_platform gfx_ui_atlas_tools
                          gfx_physics_common gfx_physics_components gfx_physics gfx_camera
                          gfx_animation gfx_animation_import gfx_animation_gpu gfx_animation_physics)
endif()

# ------------------------------------------------------------------------------
# AM5.3: bridges to the other libraries, each built when its library is — physics data (gfx::assets_physics: PhysicsAsset,
# cooked physics data built into gfx::physics shapes), `.gfxanim` files (gfx::assets_animation: AnimationAsset) and `.uiatlas`
# files (gfx::assets_ui: UiAtlasAsset). The runtime above stays free of all of them.
# ------------------------------------------------------------------------------
if(TARGET gfx_physics_components)
    add_library(gfx_assets_physics)
    add_library(gfx::assets_physics ALIAS gfx_assets_physics)
    target_sources(gfx_assets_physics
        PUBLIC FILE_SET public_modules TYPE CXX_MODULES BASE_DIRS ${CMAKE_CURRENT_SOURCE_DIR} FILES physics/physics.cppm
        PRIVATE physics/physics.cpp physics/world_activator.cpp)
    target_compile_features(gfx_assets_physics PUBLIC cxx_std_23)
    target_link_libraries(gfx_assets_physics PUBLIC gfx::assets gfx::physics_components PRIVATE gfx::project_options)
    gfx_require_decoupled(gfx_assets_physics FORBIDDEN gfx gfx_platform gfx_platform_graphics gfx_ui gfx_ui_platform gfx_ui_atlas_tools
                          gfx_animation gfx_animation_import gfx_animation_gpu gfx_animation_physics)
endif()
if(TARGET gfx_animation)
    add_library(gfx_assets_animation)
    add_library(gfx::assets_animation ALIAS gfx_assets_animation)
    target_sources(gfx_assets_animation
        PUBLIC FILE_SET public_modules TYPE CXX_MODULES BASE_DIRS ${CMAKE_CURRENT_SOURCE_DIR} FILES animation/animation.cppm
        PRIVATE animation/animation.cpp)
    target_compile_features(gfx_assets_animation PUBLIC cxx_std_23)
    target_link_libraries(gfx_assets_animation PUBLIC gfx::assets gfx::animation PRIVATE gfx::project_options)
    gfx_require_decoupled(gfx_assets_animation FORBIDDEN gfx gfx_platform gfx_platform_graphics gfx_ui gfx_ui_platform gfx_ui_atlas_tools
                          gfx_physics_common gfx_physics_components gfx_physics gfx_camera)
endif()
if(TARGET gfx_ui)
    add_library(gfx_assets_ui)
    add_library(gfx::assets_ui ALIAS gfx_assets_ui)
    target_sources(gfx_assets_ui
        PUBLIC FILE_SET public_modules TYPE CXX_MODULES BASE_DIRS ${CMAKE_CURRENT_SOURCE_DIR} FILES ui/ui.cppm
        PRIVATE ui/ui.cpp)
    target_compile_features(gfx_assets_ui PUBLIC cxx_std_23)
    target_link_libraries(gfx_assets_ui PUBLIC gfx::assets gfx::ui PRIVATE gfx::project_options)
    gfx_require_decoupled(gfx_assets_ui FORBIDDEN gfx_physics_common gfx_physics_components gfx_physics gfx_camera
                          gfx_animation gfx_animation_import gfx_animation_gpu gfx_animation_physics)
endif()
