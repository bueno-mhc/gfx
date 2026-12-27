# Tests of the physics and camera libraries. They link gfx::physics_common or gfx::camera only: the libraries work without
# graphics, platform or UI.
gfx_add_test(gfx_physics_common_tests
    SOURCES
        enumeration_test.cpp
        handle_test.cpp
        error_test.cpp
        primitive_test.cpp
        intersection_test.cpp
        batch_test.cpp
    MODULES physics_test_support.cppm
    LIBRARIES gfx::physics_common)

# The camera: projections and matrices at compile time and against hand-computed values, camera objects, controllers.
gfx_add_test(gfx_camera_tests
    SOURCES
        camera_projection_test.cpp
        camera_test.cpp
        controller_test.cpp
    MODULES physics_test_support.cppm
    LIBRARIES gfx::camera)

# Shapes and the narrow phase: hulls, mass properties, meshes, GJK and EPA, manifolds, collision of any two shapes,
# queries against one shape; spatial structures against brute force, the broad phase, the task schedulers; shapes as
# meshes and debug lines.
gfx_add_test(gfx_physics_tests
    SOURCES
        shape_test.cpp
        gjk_epa_test.cpp
        contact_test.cpp
        collide_test.cpp
        shape_query_test.cpp
        spatial_test.cpp
        broad_phase_test.cpp
        debug_draw_test.cpp
    MODULES physics_test_support.cppm
    LIBRARIES gfx::physics)

# Dynamics: the integrators against analytic motion; soft bodies on their own (presets, models, XPBD steps); the
# sequential-impulse solver and the joints' rows.
gfx_add_test(gfx_physics_dynamics_tests
    SOURCES
        integrator_test.cpp
        soft_body_test.cpp
        solver_test.cpp
        tetrahedral_mesh_test.cpp
    MODULES physics_test_support.cppm
    LIBRARIES gfx::physics)

# tools/tetrahedralize.py on the test meshes (meshes/make_test_meshes.py writes a torus OBJ, a binary STL sphere, an ASCII
# PLY box and two overlapping boxes in OFF), each result checked by the script itself (--check: positive volumes, every
# vertex used, a closed boundary, the volume within 10 %); then the torus simulated as an XPBD volume
# (TetrahedralMeshTest.AToolTetrahedralizedTorus..., which skips without the files). Needs Python 3 (the standard library).
set(_gfx_tetrahedral_directory "${CMAKE_CURRENT_BINARY_DIR}/tetrahedral_meshes")
target_compile_definitions(gfx_physics_dynamics_tests PRIVATE GFX_TEST_TETRAHEDRAL_DIRECTORY="${_gfx_tetrahedral_directory}")
find_package(Python3 3.10 COMPONENTS Interpreter)
if(Python3_Interpreter_FOUND)
    add_test(NAME Tetrahedralize.TestMeshes
             COMMAND Python3::Interpreter -I "${CMAKE_CURRENT_SOURCE_DIR}/meshes/make_test_meshes.py" "${_gfx_tetrahedral_directory}")
    set_tests_properties(Tetrahedralize.TestMeshes PROPERTIES FIXTURES_SETUP gfx_test_meshes LABELS tools)
    foreach(_gfx_mesh IN ITEMS torus.obj sphere.stl box.ply two_boxes.off)
        get_filename_component(_gfx_mesh_name "${_gfx_mesh}" NAME_WE)
        add_test(NAME Tetrahedralize.${_gfx_mesh_name}
                 COMMAND Python3::Interpreter -I "${PROJECT_SOURCE_DIR}/tools/tetrahedralize.py" "${_gfx_tetrahedral_directory}/${_gfx_mesh}"
                         --output "${_gfx_tetrahedral_directory}/${_gfx_mesh_name}" --check)
        set_tests_properties(Tetrahedralize.${_gfx_mesh_name} PROPERTIES
            FIXTURES_REQUIRED gfx_test_meshes
            FIXTURES_SETUP gfx_tetrahedral_meshes
            LABELS tools)
    endforeach()
    # The discovered torus test needs the fixture (set when CTest reads the discovered tests).
    set(_gfx_tetrahedral_properties "${CMAKE_CURRENT_BINARY_DIR}/gfx_physics_dynamics_tests_tetrahedral.cmake")
    file(WRITE "${_gfx_tetrahedral_properties}"
        "foreach(test IN LISTS gfx_physics_dynamics_tests_TESTS)\n"
        "    if(test MATCHES [==[TetrahedralMeshTest\\.AToolTetrahedralized]==])\n"
        "        set_tests_properties(\"\${test}\" PROPERTIES FIXTURES_REQUIRED gfx_tetrahedral_meshes)\n"
        "    endif()\n"
        "endforeach()\n")
    set_property(DIRECTORY APPEND PROPERTY TEST_INCLUDE_FILES "${_gfx_tetrahedral_properties}")
endif()

# The Box3D backend: what its factory makes, and a light rope holding a heavy Box3D body (its shared scenarios are the
# conformance suite's, below).
if(GFX_PHYSICS_BACKEND_BOX3D)
    gfx_add_test(gfx_physics_box3d_tests
        SOURCES
            box3d_test.cpp
            box3d_soft_body_test.cpp
        LIBRARIES gfx::physics)
endif()

# The reference backend: its components, its integrator's exact fall, discrete bodies tunneling, user constraints in
# detail, components replaced (its shared scenarios are the conformance suite's, below).
gfx_add_test(gfx_physics_reference_tests
    SOURCES reference_test.cpp
    LIBRARIES gfx::physics)

# Profiler traces of the CPU backends' steps: the framework's stages and the reference backend's and Box3D's covered
# (docs/profiler-performance-design.md, PF2; the GPU backend's are in gfx_physics_gpu_xpbd_tests).
gfx_add_test(gfx_physics_profiling_tests
    SOURCES profiling_test.cpp
    LIBRARIES gfx::physics)

# The GPU backend on every GPU of the machine with the Vulkan validation layers (found by tests/graphics/vulkan; its
# fixtures in vulkan_test.hpp), and on the graphics tests' fake device (no compute) for its capability errors.
if(GFX_PHYSICS_BACKEND_GPU_XPBD)
    gfx_add_test(gfx_physics_gpu_xpbd_tests
        SOURCES gpu_xpbd_test.cpp gpu_primitives_test.cpp gpu_bvh_test.cpp gpu_narrow_phase_test.cpp gpu_xpbd_rigid_test.cpp gpu_xpbd_joint_test.cpp
            gpu_xpbd_soft_body_test.cpp gpu_xpbd_event_test.cpp gpu_xpbd_profiling_test.cpp gpu_xpbd_water_test.cpp gpu_xpbd_water_levels_test.cpp
            gpu_xpbd_water_obstacles_test.cpp gpu_xpbd_water_bodies_test.cpp gpu_xpbd_water_views_test.cpp
            gpu_xpbd_water_measurement_test.cpp gpu_xpbd_water_simulation_test.cpp
        MODULES ${PROJECT_SOURCE_DIR}/tests/graphics/interface/fake_backend.cppm
        MODULE_BASE_DIRECTORY ${PROJECT_SOURCE_DIR}/tests/graphics/interface
        LIBRARIES gfx::physics gfx::physics_gpu_xpbd gfx::gfx
        GPU_TESTS .*)
    set(_gfx_physics_layer_directory "")
    if(GFX_VULKAN_VALIDATION_LAYER_DIRECTORY)
        set(_gfx_physics_layer_directory "${GFX_VULKAN_VALIDATION_LAYER_DIRECTORY}")
    endif()
    target_compile_definitions(gfx_physics_gpu_xpbd_tests PRIVATE GFX_TEST_VULKAN_LAYER_DIRECTORY="${_gfx_physics_layer_directory}"
                                                                  GFX_TEST_TETRAHEDRAL_DIRECTORY="${_gfx_tetrahedral_directory}"
                                                                  GFX_TEST_WATER_GLSL="${GFX_WATER_SHADER_INCLUDE_DIRECTORY}/gfx/water/water.glsl")
    # What a water shows, read through the include applications use.
    include(GfxShaders)
    gfx_add_shaders(gfx_physics_gpu_xpbd_tests
        MODULE gfx.tests.water_shaders
        NAMESPACE gfx::tests::water_shaders
        INCLUDE_DIRECTORIES ${GFX_WATER_SHADER_INCLUDE_DIRECTORY}
        SHADERS shaders/water_probe.comp)
    if(Python3_Interpreter_FOUND)
        # The tetrahedralized torus on the GPU needs the fixture too.
        set(_gfx_gpu_tetrahedral_properties "${CMAKE_CURRENT_BINARY_DIR}/gfx_physics_gpu_xpbd_tests_tetrahedral.cmake")
        file(WRITE "${_gfx_gpu_tetrahedral_properties}"
            "foreach(test IN LISTS gfx_physics_gpu_xpbd_tests_TESTS)\n"
            "    if(test MATCHES [==[AToolTetrahedralized]==])\n"
            "        set_tests_properties(\"\${test}\" PROPERTIES FIXTURES_REQUIRED gfx_tetrahedral_meshes)\n"
            "    endif()\n"
            "endforeach()\n")
        set_property(DIRECTORY APPEND PROPERTY TEST_INCLUDE_FILES "${_gfx_gpu_tetrahedral_properties}")
    endif()
    target_include_directories(gfx_physics_gpu_xpbd_tests PRIVATE ${PROJECT_SOURCE_DIR}/tests/graphics/vulkan)

    # The GPU backend's steps allocate nothing after warm-up steps (its own executable: it replaces operator new).
    gfx_add_test(gfx_physics_gpu_xpbd_allocation_tests
        SOURCES gpu_xpbd_allocation_test.cpp
        LIBRARIES gfx::physics gfx::physics_gpu_xpbd gfx::gfx
        GPU_TESTS .*)
    target_compile_definitions(gfx_physics_gpu_xpbd_allocation_tests PRIVATE GFX_TEST_VULKAN_LAYER_DIRECTORY="${_gfx_physics_layer_directory}")
    target_include_directories(gfx_physics_gpu_xpbd_allocation_tests PRIVATE ${PROJECT_SOURCE_DIR}/tests/graphics/vulkan)
endif()

# The conformance suite: the same scenarios on every simulating backend of the build — Box3D, the reference backend, and
# the GPU backend on each GPU in its two configurations (a full device; a portable one: no 64-bit atomics, shared-memory
# variants, the Jacobi solver mode) with the Vulkan validation layers — each expectation conditional on what the backend
# refuses (a BackendCapabilityError naming the capability when it is recorded).
set(_gfx_conformance_sources conformance_rigid_test.cpp conformance_joint_test.cpp conformance_event_test.cpp conformance_soft_body_test.cpp
    conformance_fluid_test.cpp)
if(GFX_PHYSICS_BACKEND_GPU_XPBD)
    gfx_add_test(gfx_physics_conformance_tests
        SOURCES ${_gfx_conformance_sources}
        LIBRARIES gfx::physics gfx::physics_gpu_xpbd gfx::gfx
        GPU_TESTS .*GPU_XPBD.*)
    target_compile_definitions(gfx_physics_conformance_tests PRIVATE GFX_TEST_GPU_XPBD=1
                               GFX_TEST_VULKAN_LAYER_DIRECTORY="${_gfx_physics_layer_directory}")
    target_include_directories(gfx_physics_conformance_tests PRIVATE ${PROJECT_SOURCE_DIR}/tests/graphics/vulkan ${CMAKE_CURRENT_SOURCE_DIR})
else()
    gfx_add_test(gfx_physics_conformance_tests
        SOURCES ${_gfx_conformance_sources}
        LIBRARIES gfx::physics)
    target_compile_definitions(gfx_physics_conformance_tests PRIVATE GFX_TEST_GPU_XPBD=0)
endif()

# Worlds: the interfaces' error contract, the factory and the null backend, SteppedWorld on a recording backend (deferred
# edits, publication, destruction, asynchronous steps, the reader handshake, queries, checks).
gfx_add_test(gfx_physics_world_tests
    SOURCES
        interface_default_test.cpp
        world_test.cpp
    MODULES world_test_support.cppm
    LIBRARIES gfx::physics)

# The physics and camera sources import only core, profiler, physics and camera modules, and the camera's only the physics
# foundations (the link side is checked when CMake configures: gfx_require_decoupled); the check itself finds a forbidden
# import in a fixture.
set(_gfx_import_check ${PROJECT_SOURCE_DIR}/cmake/scripts/GfxCheckModuleImports.cmake)
add_test(NAME PhysicsDecoupling.SourcesImportOnlyCoreAndPhysics
         COMMAND ${CMAKE_COMMAND} -DDIRECTORY=${PROJECT_SOURCE_DIR}/source/physics "-DALLOWED=gfx.core;gfx.profiler;gfx.physics;gfx.camera"
                 "-DEXCLUDE=backends/gpu_xpbd;gpu_common" -P ${_gfx_import_check})
# The GPU backend and what the GPU libraries share import graphics too, and only its interface (no platform, UI or camera), and
# the profiler (their GPU timings through gfx.profiler.graphics); the backend the water its worlds hold.
add_test(NAME PhysicsDecoupling.GpuBackendImportsOnlyPhysicsAndGraphics
         COMMAND ${CMAKE_COMMAND} -DDIRECTORY=${PROJECT_SOURCE_DIR}/source/physics/backends/gpu_xpbd
                 "-DALLOWED=gfx.core;gfx.profiler;gfx.physics;gfx.water;gfx.enums;gfx.errors;gfx.handles;gfx.interface;gfx.backend_factory"
                 -P ${_gfx_import_check})
add_test(NAME PhysicsDecoupling.SharedGpuHelpersImportOnlyPhysicsAndGraphics
         COMMAND ${CMAKE_COMMAND} -DDIRECTORY=${PROJECT_SOURCE_DIR}/source/physics/gpu_common
                 "-DALLOWED=gfx.core;gfx.profiler;gfx.physics.enums;gfx.physics.errors;gfx.physics.primitives;gfx.physics.shapes;gfx.physics.gpu_common;gfx.enums;gfx.errors;gfx.handles;gfx.interface"
                 -P ${_gfx_import_check})
set(_gfx_camera_imports "gfx.core;gfx.physics.enums;gfx.physics.handles;gfx.physics.errors;gfx.physics.primitives;gfx.camera")
add_test(NAME PhysicsDecoupling.CameraImportsNoPhysicsInterface
         COMMAND ${CMAKE_COMMAND} -DDIRECTORY=${PROJECT_SOURCE_DIR}/source/physics/camera "-DALLOWED=${_gfx_camera_imports}"
                 -P ${_gfx_import_check})
add_test(NAME PhysicsDecoupling.CameraImportsOfThePhysicsInterfaceAreFound
         COMMAND ${CMAKE_COMMAND} -DDIRECTORY=${CMAKE_CURRENT_SOURCE_DIR}/decoupling_fixture/camera "-DALLOWED=${_gfx_camera_imports}"
                 -P ${_gfx_import_check})
set_tests_properties(PhysicsDecoupling.CameraImportsOfThePhysicsInterfaceAreFound PROPERTIES
    PASS_REGULAR_EXPRESSION "forbidden_camera_import\\.cppm imports gfx\\.physics\\.interface"
    FAIL_REGULAR_EXPRESSION "imports gfx\\.(core|physics\\.primitives|camera)")
add_test(NAME PhysicsDecoupling.ForbiddenImportsAreFound
         COMMAND ${CMAKE_COMMAND} -DDIRECTORY=${CMAKE_CURRENT_SOURCE_DIR}/decoupling_fixture "-DALLOWED=gfx.core;gfx.physics;gfx.camera"
                 -P ${_gfx_import_check})
set_tests_properties(PhysicsDecoupling.ForbiddenImportsAreFound PROPERTIES
    PASS_REGULAR_EXPRESSION "forbidden_import\\.cppm imports gfx\\.platform\n.*forbidden_import\\.cppm imports gfx\\.camerawork")
