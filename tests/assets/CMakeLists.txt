# Tests of the asset libraries. The runtime's tests link gfx::assets only: it works without graphics, physics or animation.
gfx_add_test(gfx_assets_tests
    SOURCES
        foundation_test.cpp
        manager_test.cpp
        concurrency_test.cpp
        storage_test.cpp
        pipeline_test.cpp
        residency_test.cpp
        reload_test.cpp
        virtual_texture_provider_test.cpp
        gpu_records_test.cpp
        world_streaming_test.cpp
    MODULES assets_test_support.cppm
    LIBRARIES gfx::assets)
# The generated GLSL of the geometry's records, compared with the library's text (AM7.3).
target_compile_definitions(gfx_assets_tests PRIVATE GFX_TEST_GEOMETRY_RECORDS_GLSL="${GFX_ASSETS_GEOMETRY_RECORDS_GLSL}")
add_dependencies(gfx_assets_tests gfx_asset_shader_records_glsl)

# The storage layer's readers under a deterministic mutation fuzzer (400 mutations per seed here; GFX_FUZZ_ITERATIONS=40000
# for a long campaign).
gfx_add_test(gfx_assets_fuzz_tests
    SOURCES fuzz_test.cpp
    MODULES assets_test_support.cppm
    LIBRARIES gfx::assets)

# The steady-state frames allocate nothing (global operator new counted: an executable of its own).
gfx_add_test(gfx_assets_allocation_tests
    SOURCES allocation_test.cpp
    MODULES assets_test_support.cppm
    LIBRARIES gfx::assets)

# The runtime's sources import only core, the profiler and the asset modules (the link check is gfx_require_decoupled in
# source/assets/CMakeLists.txt).
add_test(NAME AssetsDecoupling.RuntimeImportsOnlyCoreAndAssets
         COMMAND ${CMAKE_COMMAND} -DDIRECTORY=${PROJECT_SOURCE_DIR}/source/assets "-DALLOWED=gfx.core;gfx.profiler;gfx.assets" "-DEXCLUDE=graphics;physics;animation;ui"
                 -P ${PROJECT_SOURCE_DIR}/cmake/scripts/GfxCheckModuleImports.cmake)

# The graphics bridge imports the asset runtime and the graphics library's modules only.
add_test(NAME AssetsDecoupling.GraphicsBridgeImportsOnlyGraphicsAndAssets
         COMMAND ${CMAKE_COMMAND} -DDIRECTORY=${PROJECT_SOURCE_DIR}/source/assets/graphics
                 "-DALLOWED=gfx.core;gfx.profiler;gfx.assets;gfx.enums;gfx.errors;gfx.handles;gfx.interface"
                 -P ${PROJECT_SOURCE_DIR}/cmake/scripts/GfxCheckModuleImports.cmake)

# Run-time content is loaded through the asset manager (AM9.7): no library opens files itself, except the build-time tools and
# importers, the asset manager's own storage, caches, Debug shader sources, profiler traces and crash reports listed here
# (docs/asset-migration.md).
set(_gfx_file_reads_allowed
    "assets/storage/"                                   # the virtual filesystem, packs, IO backends
    "assets/import/"                                    # importers, the cooker, its derived-data cache, the file watcher (tools)
    "assets/tools/"                                     # gfx_asset_shader_records (build time)
    "renderer/tools/"                                   # gfx_renderer_shader_records (build time: writes records.glsl)
    "animation/import/"                                 # gfx_animation_importer and its importers (build time)
    "ui/font/"                                          # gfx_ui_atlas_builder's font sources (build time)
    "ui/tools/"                                         # gfx_ui_atlas_builder (build time)
    "graphics/shaders/shader_compiler.cpp"              # Debug: GLSL includes compiled at run time
    "graphics/backends/vulkan/vulkan_pipelines.cpp"     # Debug: shader sources reloaded while editing
    "graphics/backends/vulkan/vulkan_diagnostics.cpp"   # device-fault reports written after a device loss
    "physics/gpu_common/gpu_common.cpp"                 # the pipeline cache file of the GPU libraries of physics and water
    "profiler/binary_trace.cpp")                        # profiler traces written and read back
add_test(NAME AssetMigration.SourcesOpenFilesOnlyThroughTheAssetManager
         COMMAND ${CMAKE_COMMAND} -DDIRECTORY=${PROJECT_SOURCE_DIR}/source "-DALLOWED=${_gfx_file_reads_allowed}"
                 -P ${PROJECT_SOURCE_DIR}/cmake/scripts/GfxCheckFileReads.cmake)
add_test(NAME AssetMigration.FileReadsOutsideTheAllowListAreFound
         COMMAND ${CMAKE_COMMAND} -DDIRECTORY=${CMAKE_CURRENT_SOURCE_DIR}/file_read_fixture "-DALLOWED=tools/;cache.cpp"
                 -P ${PROJECT_SOURCE_DIR}/cmake/scripts/GfxCheckFileReads.cmake)
set_tests_properties(AssetMigration.FileReadsOutsideTheAllowListAreFound PROPERTIES
    PASS_REGULAR_EXPRESSION "loader\\.cpp: std::ifstream stream.*loader\\.cpp: FILE\\* handle = fopen.*loader\\.cpp: unsigned char\\* pixels = stbi_load\\("
    FAIL_REGULAR_EXPRESSION "tool\\.cpp:|cache\\.cpp:|stbi_load_from_memory|in a comment")
add_test(NAME AssetMigration.StaleAllowListEntriesAreFound
         COMMAND ${CMAKE_COMMAND} -DDIRECTORY=${CMAKE_CURRENT_SOURCE_DIR}/file_read_fixture "-DALLOWED=tools/;cache.cpp;moved.cpp;loader.cpp"
                 -P ${PROJECT_SOURCE_DIR}/cmake/scripts/GfxCheckFileReads.cmake)
set_tests_properties(AssetMigration.StaleAllowListEntriesAreFound PROPERTIES
    PASS_REGULAR_EXPRESSION "the allowed path 'moved\\.cpp' does not exist")

# The import side: importers, the registry, cooking (tools only).
if(TARGET gfx_asset_import)
    include(GfxDependencies)
    gfx_require_vorbis()
    gfx_add_test(gfx_asset_import_tests
        SOURCES import_test.cpp
                cooker_test.cpp
                scene_test.cpp
                audio_test.cpp
                hot_reload_test.cpp
                virtual_texture_test.cpp
                geometry_test.cpp
                geometry_provider_test.cpp
                world_test.cpp
                exr_writer.cpp       # plain translation unit: OpenEXR's writer
                scene_writers.cpp    # plain translation unit: Draco's encoder, meshoptimizer's codecs
                audio_writers.cpp    # plain translation unit: libvorbis' encoder
        MODULES assets_test_support.cppm
        LIBRARIES gfx::asset_import gfx::openexr gfx::draco gfx::meshoptimizer gfx::vorbis)
    # The geometry page provider's updates allocate nothing once warm (global operator new counted: an executable of its own;
    # it cooks its geometry, so it links the import side).
    gfx_add_test(gfx_geometry_allocation_tests
        SOURCES geometry_allocation_test.cpp
        MODULES assets_test_support.cppm
        LIBRARIES gfx::asset_import)

    # The cooking corpus: copied by the cooker tests, and cooked at build time by gfx_add_assets() (no cache: the test
    # checks the cooker itself).
    include(GfxAssets)
    gfx_add_assets(gfx_asset_import_tests NAME cook_corpus SOURCES cook_corpus ROOT cook_corpus SEARCH_DIRECTORIES cook_corpus CACHE OFF
                   OUTPUT_VARIABLE _gfx_cooked_pack)
    target_compile_definitions(gfx_asset_import_tests PRIVATE GFX_TEST_COOK_CORPUS="${CMAKE_CURRENT_SOURCE_DIR}/cook_corpus"
                                                              GFX_TEST_COOKED_PACK="${_gfx_cooked_pack}")

    # The tool: the same pack on one thread and eight; a source without a sidecar and a wrong command line refused.
    add_test(NAME AssetCooker.ToolCooksTheSamePackOnAnyNumberOfThreads
             COMMAND ${CMAKE_COMMAND} -DCOOKER=$<TARGET_FILE:gfx_asset_cooker> -DCORPUS=${CMAKE_CURRENT_SOURCE_DIR}/cook_corpus
                     -DDIRECTORY=${CMAKE_CURRENT_BINARY_DIR}/asset_cooker_check
                     -P ${PROJECT_SOURCE_DIR}/cmake/scripts/GfxCheckAssetCooker.cmake)
endif()

# The bridges to the other libraries (AM5.3): physics data, .gfxanim and .uiatlas files cooked and loaded, each test file
# built when its bridge is.
if(TARGET gfx_asset_import AND (TARGET gfx_assets_physics OR TARGET gfx_assets_animation OR TARGET gfx_assets_ui))
    set(_gfx_bridge_sources)
    set(_gfx_bridge_libraries gfx::asset_import)
    if(TARGET gfx_assets_physics)
        list(APPEND _gfx_bridge_sources physics_bridge_test.cpp)
        list(APPEND _gfx_bridge_libraries gfx::assets_physics)
        # World streaming's physics activator (AM8.3) in worlds the physics factory makes.
        if(TARGET gfx_physics)
            list(APPEND _gfx_bridge_sources world_physics_test.cpp)
            list(APPEND _gfx_bridge_libraries gfx::physics)
        endif()
    endif()
    if(TARGET gfx_assets_animation)
        list(APPEND _gfx_bridge_sources animation_bridge_test.cpp)
        list(APPEND _gfx_bridge_libraries gfx::assets_animation)
    endif()
    if(TARGET gfx_assets_ui AND TARGET gfx_ui_atlas_builder)
        list(APPEND _gfx_bridge_sources ui_bridge_test.cpp)
        list(APPEND _gfx_bridge_libraries gfx::assets_ui)
    endif()
    gfx_add_test(gfx_assets_bridge_tests
        SOURCES ${_gfx_bridge_sources}
        MODULES assets_test_support.cppm
        LIBRARIES ${_gfx_bridge_libraries})
    if(TARGET gfx_assets_ui AND TARGET gfx_ui_atlas_builder)
        include(GfxUiAtlas)
        gfx_require_ui_test_fonts()
        gfx_add_ui_atlas(gfx_assets_bridge_tests
            NAME bridge_latin
            FONT ${GFX_UI_TEST_FONT_DIRECTORY}/NotoSans.ttf
            CHARACTERS BASIC_LATIN
            KIND MTSDF SIZE 24 RANGE 4
            OUTPUT_VARIABLE _gfx_bridge_atlas)
        target_compile_definitions(gfx_assets_bridge_tests PRIVATE GFX_TEST_UI_ATLAS="${_gfx_bridge_atlas}")
    endif()
endif()

# GraphicsGpuSink on every GPU of the machine with the Vulkan validation layers (found by tests/graphics/vulkan; its
# fixtures in vulkan_test.hpp).
if(TARGET gfx_assets_graphics)
    gfx_add_test(gfx_assets_graphics_tests
        SOURCES graphics_test.cpp
        MODULES assets_test_support.cppm
        LIBRARIES gfx::assets_graphics
        GPU_TESTS ^Gpu/)
    set(_gfx_assets_layer_directory "")
    if(GFX_VULKAN_VALIDATION_LAYER_DIRECTORY)
        set(_gfx_assets_layer_directory "${GFX_VULKAN_VALIDATION_LAYER_DIRECTORY}")
    endif()
    target_compile_definitions(gfx_assets_graphics_tests PRIVATE GFX_TEST_VULKAN_LAYER_DIRECTORY="${_gfx_assets_layer_directory}")
    target_include_directories(gfx_assets_graphics_tests PRIVATE ${PROJECT_SOURCE_DIR}/tests/graphics/vulkan)

    # Virtual textures on the GPU (AM6.3): textures cooked by gfx::asset_import, streamed by the provider into a
    # GraphicsGpuSink, sampled through gfx/assets/virtual_texture.glsl by a test shader; the include's constants checked.
    if(TARGET gfx_asset_import)
        gfx_add_test(gfx_virtual_texture_gpu_tests
            SOURCES virtual_texture_gpu_test.cpp
            MODULES assets_test_support.cppm
            LIBRARIES gfx::assets_graphics gfx::asset_import
            GPU_TESTS ^Gpu/)
        target_compile_definitions(gfx_virtual_texture_gpu_tests PRIVATE
            GFX_TEST_VULKAN_LAYER_DIRECTORY="${_gfx_assets_layer_directory}"
            GFX_TEST_VIRTUAL_TEXTURE_GLSL="${GFX_ASSETS_SHADER_INCLUDE_DIRECTORY}/gfx/assets/virtual_texture.glsl")
        target_include_directories(gfx_virtual_texture_gpu_tests PRIVATE ${PROJECT_SOURCE_DIR}/tests/graphics/vulkan)
        gfx_add_shaders(gfx_virtual_texture_gpu_tests
            MODULE gfx.tests.virtual_texture_shaders
            NAMESPACE gfx::tests::virtual_texture_shaders
            INCLUDE_DIRECTORIES ${GFX_ASSETS_SHADER_INCLUDE_DIRECTORY}
            SHADERS shaders/virtual_texture_probe.comp)

        # Virtualized geometry on the GPU (AM7.3): toruses cooked by gfx::asset_import, streamed by the GeometryPageProvider
        # into a GraphicsGpuSink, traversed through gfx/assets/geometry.glsl by a test shader against the CPU's traversal.
        gfx_add_test(gfx_geometry_gpu_tests
            SOURCES geometry_gpu_test.cpp
            MODULES assets_test_support.cppm
            LIBRARIES gfx::assets_graphics gfx::asset_import
            GPU_TESTS ^Gpu/)
        target_compile_definitions(gfx_geometry_gpu_tests PRIVATE GFX_TEST_VULKAN_LAYER_DIRECTORY="${_gfx_assets_layer_directory}")
        target_include_directories(gfx_geometry_gpu_tests PRIVATE ${PROJECT_SOURCE_DIR}/tests/graphics/vulkan)
        gfx_add_shaders(gfx_geometry_gpu_tests
            MODULE gfx.tests.geometry_shaders
            NAMESPACE gfx::tests::geometry_shaders
            INCLUDE_DIRECTORIES ${GFX_ASSETS_SHADER_INCLUDE_DIRECTORIES}
            DEPENDS ${GFX_ASSETS_SHADER_DEPENDENCIES}
            SHADERS shaders/geometry_traversal.comp)
    endif()
endif()
