# The asset manager's examples, each a window with a HUD over a scene it streams from a pack:
#   gfx_asset_basics_example [--backend sdl3|glfw] [--device <index>] [--frames <count>] [--script] [--validation]
#                            [--capture <file.ppm>] [--capture-frame <index>] [--content <directory>] [--regenerate]
#     (typed loads, a bundle, uploads through the graphics sink, hot reload of the sources)
#   gfx_virtual_texture_example [common options] [--texture-size <texels>] [--grid <cells>] [--encoding bc1|bc7]
#     (a terrain colored by a virtual texture cooked from a procedural source: feedback, residency, page tables, mip bias)
#   gfx_virtual_geometry_example [common options] [--detail 4..9] [--pixel-error <pixels>]
#     (a field of instanced meshes cooked into cluster hierarchies, traversed on the GPU each frame: cuts, pages, budget)
#   gfx_world_streaming_example [common options] [--cells 4..64] [--speed <m/s>]
#     (a city cooked into a world of cells streamed around a flying camera: cell states, fast travel, the memory guard)
#   gfx_virtual_world_example [common options] [--cells 4..32] [--detail 5..9] [--texture-size <texels>] [--speed <m/s>]
#     (a world streamed in cells whose every piece of geometry is virtualized, the ground too, and whose ground is colored by
#      a virtual texture: the clusters' cut is the level of detail everywhere, no meshes of other levels)
#   gfx_open_world_example [common options] [--cells 4..32] [--detail 5..9] [--texture-size <texels>] [--characters <count>]
#                          [--physics gpu_xpbd|box3d|reference]
#     (all of it together: the virtualized world with physics on the GPU (GPU XPBD) streamed in cells of its own around the
#      camera and the village, and animated characters there — feet on the ground, hands on the walls, active ragdolls)
#
# Each example writes its sources on its first run into <build>/examples/assets/<example>_content/source (with their sidecars),
# cooks them through a derived-data cache there into a pack, and mounts the pack: no binary content in the repository, and
# the cooker, the sidecars and the packs are part of what each example shows.

# The modules every example uses (the window and frame loop, the content helpers, the mesh renderer), then each program's
# own: the terrain (common/terrain: its program compiles terrain.vert/.frag) and the cluster renderer (common/clusters:
# traversal.comp, cluster.vert/.frag) are shared by the programs that list them. Each program compiles the modules itself, as the sandbox's programs do (a static library of modules gave the programs
# BMIs compiled with and without their flags: "import 'std' has CRC mismatch").
set(_gfx_asset_example_shared_sources common/application.cpp common/content.cpp common/mesh_renderer.cpp)
set(_gfx_asset_example_shared_modules common/application.cppm common/content.cppm common/mesh_renderer.cppm)
set(_gfx_asset_example_programs gfx_asset_basics_example gfx_virtual_texture_example gfx_virtual_geometry_example
    gfx_world_streaming_example)
set(_gfx_terrain_shaders common/shaders/terrain.vert common/shaders/terrain.frag)
set(_gfx_cluster_shaders common/shaders/traversal.comp common/shaders/cluster.vert common/shaders/cluster.frag)
set(_gfx_sources_gfx_asset_basics_example basics/basics_example.cpp)
set(_gfx_content_gfx_asset_basics_example basics_content)
set(_gfx_sources_gfx_virtual_texture_example virtual_texture/virtual_texture_example.cpp common/terrain.cpp)
set(_gfx_modules_gfx_virtual_texture_example common/terrain.cppm)
set(_gfx_shaders_gfx_virtual_texture_example ${_gfx_terrain_shaders})
set(_gfx_content_gfx_virtual_texture_example virtual_texture_content)
set(_gfx_sources_gfx_virtual_geometry_example virtual_geometry/virtual_geometry_example.cpp common/clusters.cpp)
set(_gfx_modules_gfx_virtual_geometry_example common/clusters.cppm)
set(_gfx_shaders_gfx_virtual_geometry_example ${_gfx_cluster_shaders})
set(_gfx_content_gfx_virtual_geometry_example virtual_geometry_content)
set(_gfx_sources_gfx_world_streaming_example world_streaming/world_streaming_example.cpp)
set(_gfx_content_gfx_world_streaming_example world_streaming_content)
# The virtualized world (common/virtual_world: cooking, streaming and drawing it; the terrain module for its heights and
# texture, the clusters for drawing).
list(APPEND _gfx_asset_example_programs gfx_virtual_world_example)
set(_gfx_virtual_world_sources common/terrain.cpp common/clusters.cpp common/virtual_world.cpp)
set(_gfx_virtual_world_modules common/terrain.cppm common/clusters.cppm common/virtual_world.cppm)
set(_gfx_sources_gfx_virtual_world_example virtual_world/virtual_world_example.cpp ${_gfx_virtual_world_sources})
set(_gfx_modules_gfx_virtual_world_example ${_gfx_virtual_world_modules})
set(_gfx_shaders_gfx_virtual_world_example ${_gfx_terrain_shaders} ${_gfx_cluster_shaders})
set(_gfx_content_gfx_virtual_world_example virtual_world_content)
# The open world: the virtualized world, the physics bridges (the cells' colliders; the characters' probes and ragdolls).
if(TARGET gfx_assets_physics AND TARGET gfx_animation_physics)
    list(APPEND _gfx_asset_example_programs gfx_open_world_example)
    set(_gfx_sources_gfx_open_world_example open_world/open_world_example.cpp ${_gfx_virtual_world_sources})
    set(_gfx_modules_gfx_open_world_example ${_gfx_virtual_world_modules})
    set(_gfx_shaders_gfx_open_world_example ${_gfx_terrain_shaders} ${_gfx_cluster_shaders})
    set(_gfx_content_gfx_open_world_example open_world_content)
endif()

include(GfxDependencies)
include(GfxUiAtlas)
gfx_require_ui_test_fonts()

foreach(_gfx_program IN LISTS _gfx_asset_example_programs)
    add_executable(${_gfx_program})
    target_sources(${_gfx_program}
        PRIVATE
            ${_gfx_asset_example_shared_sources}
            ${_gfx_sources_${_gfx_program}}
        PRIVATE
            FILE_SET CXX_MODULES
            FILES
                ${_gfx_asset_example_shared_modules}
                ${_gfx_modules_${_gfx_program}})
    target_link_libraries(${_gfx_program} PRIVATE
        gfx::platform_graphics gfx::ui gfx::ui_platform gfx::camera gfx::assets_graphics gfx::asset_import gfx::project_options)
    if(_gfx_program STREQUAL "gfx_open_world_example")
        target_link_libraries(${_gfx_program} PRIVATE gfx::assets_physics gfx::physics gfx::animation_physics)
        # The GPU backend's world on the example's own device (its direct entry, module gfx.physics.gpu_xpbd).
        if(GFX_PHYSICS_BACKEND_GPU_XPBD)
            target_link_libraries(${_gfx_program} PRIVATE gfx::physics_gpu_xpbd)
            target_compile_definitions(${_gfx_program} PRIVATE GFX_OPEN_WORLD_GPU_XPBD=1)
        else()
            target_compile_definitions(${_gfx_program} PRIVATE GFX_OPEN_WORLD_GPU_XPBD=0)
        endif()
    endif()
    # Where the example writes its content when --content does not say.
    target_compile_definitions(${_gfx_program} PRIVATE
        GFX_ASSET_EXAMPLE_CONTENT="${CMAKE_CURRENT_BINARY_DIR}/${_gfx_content_${_gfx_program}}")

    # The mesh renderer's shaders and the program's own, compiled at build time into the module asset_examples.shaders (the
    # asset library's GLSL includes reachable: gfx/assets/virtual_texture.glsl, gfx/assets/geometry.glsl).
    gfx_add_shaders(${_gfx_program}
        MODULE asset_examples.shaders
        NAMESPACE asset_examples::shaders
        INCLUDE_DIRECTORIES ${GFX_ASSETS_SHADER_INCLUDE_DIRECTORIES}
        DEPENDS ${GFX_ASSETS_SHADER_DEPENDENCIES}
        SHADERS common/shaders/mesh.vert common/shaders/mesh.frag common/shaders/line.vert common/shaders/line.frag
                ${_gfx_shaders_${_gfx_program}})

    # The HUD's font: an atlas built here from a fetched OFL font (Noto Sans), embedded into the module asset_examples.font.
    gfx_add_ui_atlas(${_gfx_program}
        NAME example_font
        FONT ${GFX_UI_TEST_FONT_DIRECTORY}/NotoSans.ttf
        CHARACTERS BASIC_LATIN LATIN_1_SUPPLEMENT
        KIND MTSDF SIZE 32 RANGE 4
        EMBED MODULE asset_examples.font NAMESPACE asset_examples)

    gfx_deploy_runtime_dependencies(${_gfx_program})
endforeach()

# Each example's script on each GPU (--device; 77 when the machine has no such GPU), with the validation layers when the tests
# found them (tests/graphics/vulkan): its content in a directory of its own per GPU (the scripts edit their sources).
if(GFX_BUILD_TESTS)
    set(_gfx_asset_example_arguments --script)
    set(_gfx_asset_example_environment "")
    if(GFX_VULKAN_VALIDATION_LAYER_DIRECTORY)
        list(APPEND _gfx_asset_example_arguments --validation)
        set(_gfx_asset_example_environment "VK_ADD_LAYER_PATH=${GFX_VULKAN_VALIDATION_LAYER_DIRECTORY}")
    endif()
    set(_gfx_test_name_gfx_asset_basics_example AssetBasicsExample)
    set(_gfx_test_name_gfx_virtual_texture_example VirtualTextureExample)
    # A texture of 4096 x 4096 texels under CTest: cooked in seconds in Debug, still five levels to stream.
    set(_gfx_test_arguments_gfx_virtual_texture_example --texture-size 4096)
    set(_gfx_test_name_gfx_virtual_geometry_example VirtualGeometryExample)
    # Meshes of 2^6 rings under CTest: cooked in seconds in Debug, still several levels of clusters.
    set(_gfx_test_arguments_gfx_virtual_geometry_example --detail 6)
    set(_gfx_test_name_gfx_world_streaming_example WorldStreamingExample)
    # A city of 12 x 12 cells under CTest, flown fast: a lap in about a thousand frames.
    set(_gfx_test_arguments_gfx_world_streaming_example --cells 12 --speed 120)
    set(_gfx_test_name_gfx_virtual_world_example VirtualWorldExample)
    # A world of 8 x 8 cells under CTest, rocks of 2^5 rings, a texture of 2048 texels: cooked in seconds in Debug.
    set(_gfx_test_arguments_gfx_virtual_world_example --cells 8 --detail 5 --texture-size 2048)
    set(_gfx_test_name_gfx_open_world_example OpenWorldExample)
    # The same smaller world, 16 characters.
    set(_gfx_test_arguments_gfx_open_world_example --cells 8 --detail 5 --texture-size 2048 --characters 16)
    foreach(_gfx_program IN LISTS _gfx_asset_example_programs)
        foreach(_gfx_device IN ITEMS 0 1)
            set(_gfx_test ${_gfx_test_name_${_gfx_program}}.Device${_gfx_device})
            add_test(NAME ${_gfx_test}
                     COMMAND ${_gfx_program} --device ${_gfx_device} ${_gfx_asset_example_arguments} ${_gfx_test_arguments_${_gfx_program}}
                             --content ${CMAKE_CURRENT_BINARY_DIR}/${_gfx_content_${_gfx_program}}_test_device${_gfx_device})
            # Paced by the window's presentation (an unfocused window's presents may be throttled), as the sandbox's runs.
            set_tests_properties(${_gfx_test} PROPERTIES
                ENVIRONMENT "${_gfx_asset_example_environment}"
                LABELS example
                SKIP_RETURN_CODE 77
                TIMEOUT 900)
            gfx_use_gpu_in_tests(${_gfx_test})
        endforeach()
    endforeach()
endif()
