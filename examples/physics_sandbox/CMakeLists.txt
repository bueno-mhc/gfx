# The physics sandbox and the physics comparison:
#   gfx_physics_sandbox [--backend sdl3|glfw] [--physics box3d|reference|gpu_xpbd] [--preset <name>] [--views <list>]
#                       [--device <index>] [--threads <count>] [--frames <count>] [--script | --tour] [--validation]
#                       [--capture <file.ppm>]
#   gfx_physics_comparison [--backend sdl3|glfw] [--scene pyramid|pile|wrecking|chains|cloth] [--size <factor>]
#                          [--left <physics backend>] [--right <physics backend>] [--real-time] [--device <index>]
#                          [--threads <count>] [--frames <count>] [--validation]
#   gfx_animation_example [--backend sdl3|glfw] [--physics gpu_xpbd|box3d|reference] [--animation gpu|cpu] [--characters <count>] [--mode passive|active]
#                         [--device <index>] [--threads <count>] [--frames <count>] [--script] [--validation]
#                         [--capture <file.ppm>] [--capture-frame <index>]
#     (the animation system's sample, on the sandbox's renderer and camera rig: built with the animation's physics bridge)
#   gfx_water_example [--backend sdl3|glfw] [--views <list>|all] [--flood] [--camera <name>] [--sub-steps <count>] [--device <index>]
#                     [--threads <count>] [--frames <count>] [--real-time] [--script] [--validation] [--capture <file.ppm>]
#                     [--capture-frame <index>]
#     (the GPU backend's water: a river, a lake and what floats in them; built with that backend)
#   gfx_water_playground [--scene playground|stress] [--backend sdl3|glfw] [--views <list>|all] [--no-panel] [--sub-steps <count>]
#                        [--device <index>] [--threads <count>] [--frames <count>] [--fast <steps>] [--real-time] [--script]
#                        [--profile] [--trace <file.json>] [--budget <milliseconds>] [--validation] [--capture <file.ppm>]
#                        [--capture-frame <index>] [--near off|shading|visual|simulated] [--refined <halvings>] [--ripples on|off]
#                        [--shot wade|swim|splash|shore|river|mesh] [--mesh hidden|drawn|alone|simulated]
#                        [--size <width>x<height>]
#     (a character seen from behind in the water, throwing things of every density; the water's stress test, profiled; the
#     ways to show the water around the player: near_water.cppm, compared by compare_near_water.py)

# The modules both programs use (the renderer and its shaders, the scenes, the sandbox's presets, the camera rig and the
# interaction), then each program's own: the sandbox's simulation controls, the comparison's large scenes. Each program
# compiles its modules itself: a static library of modules shared by the two made CMake give the programs a mix of the
# libraries' BMIs, compiled with and without the programs' flags ("import 'std' has CRC mismatch"), as for the tests'
# shared support modules (they too are compiled into each test executable).
set(_gfx_sandbox_shared_sources renderer.cpp scene.cpp presets.cpp interaction.cpp)
set(_gfx_sandbox_shared_modules renderer.cppm scene.cppm presets.cppm interaction.cppm)
set(_gfx_sources_gfx_physics_sandbox physics_sandbox.cpp controls.cpp)
set(_gfx_modules_gfx_physics_sandbox controls.cppm)
set(_gfx_sources_gfx_physics_comparison physics_comparison.cpp large_scenes.cpp)
set(_gfx_modules_gfx_physics_comparison large_scenes.cppm)
set(_gfx_sources_gfx_animation_example animation_example.cpp)
set(_gfx_modules_gfx_animation_example "")
set(_gfx_shaders_gfx_animation_example shaders/bones.comp)
set(_gfx_sandbox_programs gfx_physics_sandbox gfx_physics_comparison)
if(TARGET gfx_animation_physics)
    list(APPEND _gfx_sandbox_programs gfx_animation_example)
endif()
set(_gfx_sources_gfx_water_example water_example.cpp water_renderer.cpp water_scene.cpp water_interface.cpp)
set(_gfx_modules_gfx_water_example water_renderer.cppm water_scene.cppm water_interface.cppm)
set(_gfx_shaders_gfx_water_example shaders/water.vert shaders/water.frag shaders/water_curtain.vert shaders/water_curtain.frag shaders/water_line.vert
    INCLUDE_DIRECTORIES ${GFX_PHYSICS_SHADER_INCLUDE_DIRECTORY})
set(_gfx_sources_gfx_water_playground water_playground_example.cpp water_renderer.cpp water_interface.cpp water_playground.cpp water_character.cpp near_water.cpp)
set(_gfx_modules_gfx_water_playground water_renderer.cppm water_interface.cppm water_playground.cppm water_character.cppm near_water.cppm)
set(_gfx_shaders_gfx_water_playground
    shaders/near_base.vert shaders/near_base.frag shaders/near_extend.comp shaders/near_waves.comp shaders/near_ripple_sources.comp shaders/near_ripples.comp
    shaders/near_surface.comp shaders/near_caustics.vert shaders/near_caustics.frag shaders/near_patch.vert shaders/near_patch.tesc shaders/near_patch.tese
    shaders/near_patch.frag shaders/near_far.vert shaders/near_far.frag shaders/near_sky.vert shaders/near_sky.frag shaders/near_spray.vert shaders/near_spray.frag
    shaders/near_mesh_window.frag shaders/near_mesh_far.frag
    ${_gfx_shaders_gfx_water_example})
if(GFX_PHYSICS_BACKEND_GPU_XPBD)
    list(APPEND _gfx_sandbox_programs gfx_water_example gfx_water_playground)
endif()

include(GfxDependencies)
include(GfxUiAtlas)
gfx_require_ui_test_fonts()

foreach(_gfx_program IN LISTS _gfx_sandbox_programs)
    add_executable(${_gfx_program})
    target_sources(${_gfx_program}
        PRIVATE
            ${_gfx_sandbox_shared_sources}
            ${_gfx_sources_${_gfx_program}}
        PRIVATE
            FILE_SET CXX_MODULES
            FILES
                ${_gfx_sandbox_shared_modules}
                ${_gfx_modules_${_gfx_program}})
    target_link_libraries(${_gfx_program} PRIVATE
        gfx::platform_graphics gfx::ui gfx::ui_platform gfx::physics gfx::camera gfx::project_options)
    if(_gfx_program STREQUAL "gfx_animation_example")
        target_link_libraries(${_gfx_program} PRIVATE gfx::animation_physics)
        # --animation gpu: the GPU resolver, its probes and ragdolls through the GPU world.
        if(TARGET gfx_animation_gpu_physics)
            target_link_libraries(${_gfx_program} PRIVATE gfx::animation_gpu_physics)
            target_compile_definitions(${_gfx_program} PRIVATE GFX_SANDBOX_GPU_ANIMATION=1)
        else()
            target_compile_definitions(${_gfx_program} PRIVATE GFX_SANDBOX_GPU_ANIMATION=0)
        endif()
    endif()

    # The GPU backend's worlds on the program's own device (its direct entry, module gfx.physics.gpu_xpbd).
    if(GFX_PHYSICS_BACKEND_GPU_XPBD)
        target_link_libraries(${_gfx_program} PRIVATE gfx::physics_gpu_xpbd)
        target_compile_definitions(${_gfx_program} PRIVATE GFX_SANDBOX_GPU_XPBD=1)
    else()
        target_compile_definitions(${_gfx_program} PRIVATE GFX_SANDBOX_GPU_XPBD=0)
    endif()

    # The renderer's shaders, compiled at build time into the module physics_sandbox.shaders.
    gfx_add_shaders(${_gfx_program}
        MODULE physics_sandbox.shaders
        NAMESPACE physics_sandbox::shaders
        SHADERS shaders/mesh.vert shaders/mesh.frag shaders/line.vert shaders/line.frag shaders/scene_depth.comp ${_gfx_shaders_${_gfx_program}})

    # The UI's font: an atlas built here from a fetched OFL font (Noto Sans), embedded into the module physics_sandbox.font.
    gfx_add_ui_atlas(${_gfx_program}
        NAME sandbox_font
        FONT ${GFX_UI_TEST_FONT_DIRECTORY}/NotoSans.ttf
        CHARACTERS BASIC_LATIN LATIN_1_SUPPLEMENT
        KIND MTSDF SIZE 32 RANGE 4
        EMBED MODULE physics_sandbox.font NAMESPACE physics_sandbox)

    gfx_deploy_runtime_dependencies(${_gfx_program})
endforeach()

# The scripted run on each platform backend, one with each physics backend (SDL3 with Box3D, GLFW with the reference
# backend; the GPU backend on the first platform backend): a grab and a drag, a shot, a spawn, a removal and a flight, then a pause, a single step, slow motion, gravity,
# the solver, the broad phase and the integrator, every debug view, their outcomes checked; and the tour on the first
# platform backend: every preset on every physics backend, switched at run time, each scene checked. With the validation
# layers when the tests found them (tests/graphics/vulkan); a failed check or a validation error fails the run.
if(GFX_BUILD_TESTS)
    set(_gfx_sandbox_arguments --script)
    set(_gfx_sandbox_validation "")
    set(_gfx_sandbox_environment "")
    if(GFX_VULKAN_VALIDATION_LAYER_DIRECTORY)
        set(_gfx_sandbox_validation --validation)
        set(_gfx_sandbox_environment "VK_ADD_LAYER_PATH=${GFX_VULKAN_VALIDATION_LAYER_DIRECTORY}")
    endif()
    list(APPEND _gfx_sandbox_arguments ${_gfx_sandbox_validation})
    set(_gfx_sandbox_physics_SDL3 reference)
    if(GFX_PHYSICS_BACKEND_BOX3D)
        set(_gfx_sandbox_physics_SDL3 box3d)
    endif()
    set(_gfx_sandbox_physics_GLFW reference)
    foreach(_gfx_backend IN ITEMS SDL3 GLFW)
        if(GFX_PLATFORM_BACKEND_${_gfx_backend})
            string(TOLOWER ${_gfx_backend} _gfx_backend_name)
            add_test(NAME PhysicsSandbox.${_gfx_backend}
                     COMMAND gfx_physics_sandbox --backend ${_gfx_backend_name} --physics ${_gfx_sandbox_physics_${_gfx_backend}}
                             ${_gfx_sandbox_arguments})
            # Paced by the window's presentation: the same script took 39 s alone and over 300 s in a full parallel run
            # (an unfocused window's presents are throttled), as the tour does.
            set_tests_properties(PhysicsSandbox.${_gfx_backend} PROPERTIES
                ENVIRONMENT "${_gfx_sandbox_environment}"
                LABELS example
                TIMEOUT 900)
            gfx_use_gpu_in_tests(PhysicsSandbox.${_gfx_backend})
            if(NOT TEST PhysicsSandbox.Tour)
                add_test(NAME PhysicsSandbox.Tour
                         COMMAND gfx_physics_sandbox --backend ${_gfx_backend_name} --tour ${_gfx_sandbox_validation})
                # 9 presets × every physics backend × 90 frames, paced by the display (FIFO): 2430 frames with three
                # backends, at least 49 s at 50 Hz, 232 s alone on this laptop in its silent power mode.
                set_tests_properties(PhysicsSandbox.Tour PROPERTIES
                    ENVIRONMENT "${_gfx_sandbox_environment}"
                    LABELS example
                    TIMEOUT 900)
                gfx_use_gpu_in_tests(PhysicsSandbox.Tour)
            endif()
            if(GFX_PHYSICS_BACKEND_GPU_XPBD AND NOT TEST PhysicsSandbox.GPU_XPBD)
                add_test(NAME PhysicsSandbox.GPU_XPBD
                         COMMAND gfx_physics_sandbox --backend ${_gfx_backend_name} --physics gpu_xpbd ${_gfx_sandbox_arguments})
                # The GPU backend under the validation layers: 60–80 ms a frame in Debug (the layers check each of a step's
                # hundreds of commands), 51 s for the script; twice its presents fell to one a second midway (the window's
                # presentation throttled), past 300 s.
                set_tests_properties(PhysicsSandbox.GPU_XPBD PROPERTIES
                    ENVIRONMENT "${_gfx_sandbox_environment}"
                    LABELS example
                    TIMEOUT 900)
                gfx_use_gpu_in_tests(PhysicsSandbox.GPU_XPBD)
            endif()
        endif()
    endforeach()

    # The animation example's script on each platform backend (SDL3 with Box3D, GLFW with the reference backend): shots
    # every 60 frames, then characters knocked over and back on their feet, every pose finite, walking ankles over the ground.
    if(TARGET gfx_animation_example)
        foreach(_gfx_backend IN ITEMS SDL3 GLFW)
            if(GFX_PLATFORM_BACKEND_${_gfx_backend})
                string(TOLOWER ${_gfx_backend} _gfx_backend_name)
                add_test(NAME AnimationExample.${_gfx_backend}
                         COMMAND gfx_animation_example --backend ${_gfx_backend_name} --physics ${_gfx_sandbox_physics_${_gfx_backend}}
                                 --script ${_gfx_sandbox_validation})
                set_tests_properties(AnimationExample.${_gfx_backend} PROPERTIES
                    ENVIRONMENT "${_gfx_sandbox_environment}"
                    LABELS example
                    TIMEOUT 900)
                gfx_use_gpu_in_tests(AnimationExample.${_gfx_backend})
            endif()
        endforeach()
        # The street scene's script on the first platform backend and the GPU backend (Box3D without it), the animation on the
        # CPU then on the GPU: the wrecking ball's knocks, active staggers, props pushed, hands on the walls, besides the park's
        # checks.
        foreach(_gfx_backend IN ITEMS SDL3 GLFW)
            if(GFX_PLATFORM_BACKEND_${_gfx_backend} AND NOT TEST AnimationExample.Street)
                string(TOLOWER ${_gfx_backend} _gfx_backend_name)
                if(GFX_PHYSICS_BACKEND_GPU_XPBD)
                    set(_gfx_street_physics gpu_xpbd)
                else()
                    set(_gfx_street_physics box3d)
                endif()
                add_test(NAME AnimationExample.Street
                         COMMAND gfx_animation_example --backend ${_gfx_backend_name} --scene street --physics ${_gfx_street_physics}
                                 --animation cpu --script ${_gfx_sandbox_validation})
                set_tests_properties(AnimationExample.Street PROPERTIES
                    ENVIRONMENT "${_gfx_sandbox_environment}"
                    LABELS example
                    TIMEOUT 900)
                gfx_use_gpu_in_tests(AnimationExample.Street)
                # The same street with the animation on the GPU (graphs, feet, hands, ragdolls and muscles in the GPU resolver's
                # pass and the GPU world; the bones drawn from the palettes).
                if(TARGET gfx_animation_gpu_physics)
                    add_test(NAME AnimationExample.StreetOnTheGpu
                             COMMAND gfx_animation_example --backend ${_gfx_backend_name} --scene street --physics gpu_xpbd
                                     --animation gpu --script ${_gfx_sandbox_validation})
                    set_tests_properties(AnimationExample.StreetOnTheGpu PROPERTIES
                        ENVIRONMENT "${_gfx_sandbox_environment}"
                        LABELS example
                        TIMEOUT 900)
                    gfx_use_gpu_in_tests(AnimationExample.StreetOnTheGpu)
                endif()
            endif()
        endforeach()
    endif()

    # The water example's script on each platform backend: the river settled, every debug view shown in turn, a flood over the
    # meadow, then its checks (the water kept, what floats and what sinks, the flood's arrival, the views).
    if(TARGET gfx_water_example)
        foreach(_gfx_backend IN ITEMS SDL3 GLFW)
            if(GFX_PLATFORM_BACKEND_${_gfx_backend})
                string(TOLOWER ${_gfx_backend} _gfx_backend_name)
                add_test(NAME WaterExample.${_gfx_backend}
                         COMMAND gfx_water_example --backend ${_gfx_backend_name} --script ${_gfx_sandbox_validation})
                set_tests_properties(WaterExample.${_gfx_backend} PROPERTIES
                    ENVIRONMENT "${_gfx_sandbox_environment}"
                    LABELS example
                    TIMEOUT 900)
                gfx_use_gpu_in_tests(WaterExample.${_gfx_backend})
            endif()
        endforeach()
    endif()

    # The water playground's script on each platform backend (the character walks, wades and swims; one thing of each density
    # thrown; the gate opened; the wave machine; the views; then its checks), and the stress test for a few frames.
    if(TARGET gfx_water_playground)
        foreach(_gfx_backend IN ITEMS SDL3 GLFW)
            if(GFX_PLATFORM_BACKEND_${_gfx_backend})
                string(TOLOWER ${_gfx_backend} _gfx_backend_name)
                add_test(NAME WaterPlayground.${_gfx_backend}
                         COMMAND gfx_water_playground --backend ${_gfx_backend_name} --script --fast 4 ${_gfx_sandbox_validation})
                set_tests_properties(WaterPlayground.${_gfx_backend} PROPERTIES
                    ENVIRONMENT "${_gfx_sandbox_environment}"
                    LABELS example
                    TIMEOUT 900)
                gfx_use_gpu_in_tests(WaterPlayground.${_gfx_backend})
            endif()
        endforeach()
        # The ways to show the water around the player that the scripts above do not take, each on the short scene that asks the
        # most of it: things falling into cells refined around the player, waves running up the beach in the look alone.
        add_test(NAME WaterPlayground.SimulatedNear
                 COMMAND gfx_water_playground --near simulated --shot splash --frames 40 --fast 4 --size 960x540 ${_gfx_sandbox_validation})
        add_test(NAME WaterPlayground.ShadedNear
                 COMMAND gfx_water_playground --near shading --shot shore --frames 30 --fast 4 --size 960x540 ${_gfx_sandbox_validation})
        foreach(_gfx_near IN ITEMS SimulatedNear ShadedNear)
            set_tests_properties(WaterPlayground.${_gfx_near} PROPERTIES
                ENVIRONMENT "${_gfx_sandbox_environment}"
                LABELS example
                TIMEOUT 900)
            gfx_use_gpu_in_tests(WaterPlayground.${_gfx_near})
        endforeach()
        add_test(NAME WaterPlayground.Stress COMMAND gfx_water_playground --scene stress --frames 120 --fast 2 ${_gfx_sandbox_validation})
        set_tests_properties(WaterPlayground.Stress PROPERTIES
            ENVIRONMENT "${_gfx_sandbox_environment}"
            LABELS example
            TIMEOUT 900)
        gfx_use_gpu_in_tests(WaterPlayground.Stress)
    endif()

    # The comparison on a small pile (size 0.25: 500 bodies), 120 frames in lockstep on the first platform backend: Box3D
    # against the GPU backend (the reference backend for either not built), both stepped, no validation error; and the
    # GPU backend's world alone.
    set(_gfx_comparison_left reference)
    if(GFX_PHYSICS_BACKEND_BOX3D)
        set(_gfx_comparison_left box3d)
    endif()
    set(_gfx_comparison_right reference)
    if(GFX_PHYSICS_BACKEND_GPU_XPBD)
        set(_gfx_comparison_right gpu_xpbd)
    endif()
    foreach(_gfx_backend IN ITEMS SDL3 GLFW)
        if(GFX_PLATFORM_BACKEND_${_gfx_backend} AND NOT TEST PhysicsComparison.Pile)
            string(TOLOWER ${_gfx_backend} _gfx_backend_name)
            add_test(NAME PhysicsComparison.Pile
                     COMMAND gfx_physics_comparison --backend ${_gfx_backend_name} --scene pile --size 0.25 --left ${_gfx_comparison_left}
                             --right ${_gfx_comparison_right} --frames 120 ${_gfx_sandbox_validation})
            set_tests_properties(PhysicsComparison.Pile PROPERTIES
                ENVIRONMENT "${_gfx_sandbox_environment}"
                LABELS example
                TIMEOUT 900)
            gfx_use_gpu_in_tests(PhysicsComparison.Pile)
            # One world alone (--single, the large-scale launch configuration's mode): the right one's backend, a small
            # pyramid kept awake, stepped in real time on the scene's own thread while frames shoot into it.
            add_test(NAME PhysicsComparison.SingleWorld
                     COMMAND gfx_physics_comparison --backend ${_gfx_backend_name} --single ${_gfx_comparison_right} --scene pyramid --size 0.25
                             --no-sleep --real-time --shoot-every 10 --frames 120 ${_gfx_sandbox_validation})
            set_tests_properties(PhysicsComparison.SingleWorld PROPERTIES
                ENVIRONMENT "${_gfx_sandbox_environment}"
                LABELS example
                TIMEOUT 900)
            gfx_use_gpu_in_tests(PhysicsComparison.SingleWorld)
        endif()
    endforeach()
endif()
