# The render graph (gfx::render_graph): the compiler on the graphics tests' fake device, with queue families and memory
# requirements chosen per test; random graphs checked against a reference scheduler and a hazard checker.
gfx_add_test(gfx_render_graph_tests
    SOURCES compile_test.cpp validation_test.cpp random_graph_test.cpp
    MODULES ${PROJECT_SOURCE_DIR}/tests/graphics/interface/fake_backend.cppm render_graph_test_support.cppm
    MODULE_BASE_DIRECTORY ${PROJECT_SOURCE_DIR}/tests
    LIBRARIES gfx::render_graph gfx::gfx)

# The render graph's sources import only core and the graphics library's modules (the link check is gfx_require_decoupled in
# source/render_graph/CMakeLists.txt).
add_test(NAME RenderGraphDecoupling.SourcesImportOnlyCoreAndGraphics
         COMMAND ${CMAKE_COMMAND} -DDIRECTORY=${PROJECT_SOURCE_DIR}/source/render_graph
                 "-DALLOWED=gfx.core;gfx.enums;gfx.errors;gfx.handles;gfx.interface;gfx.render_graph"
                 -P ${PROJECT_SOURCE_DIR}/cmake/scripts/GfxCheckModuleImports.cmake)

# Execution on every GPU of the machine with the validation layers and synchronization validation: a frame of every kind of
# pass, read back and compared with the CPU for every combination of the compiler's switches.
# A second executable counts every allocation of steady frames (it replaces the global operator new).
if(GFX_BACKEND_VULKAN)
    foreach(_gfx_render_graph_test IN ITEMS gpu allocation)
        set(_gfx_target gfx_render_graph_${_gfx_render_graph_test}_tests)
        gfx_add_test(${_gfx_target}
            SOURCES ${_gfx_render_graph_test}_test.cpp
            LIBRARIES gfx::render_graph gfx::gfx
            GPU_TESTS ^Gpu/)
        target_compile_definitions(${_gfx_target} PRIVATE GFX_TEST_VULKAN_LAYER_DIRECTORY="${GFX_VULKAN_VALIDATION_LAYER_DIRECTORY}")
        target_include_directories(${_gfx_target} PRIVATE ${PROJECT_SOURCE_DIR}/tests/graphics/vulkan)
        gfx_add_shaders(${_gfx_target}
            MODULE gfx.tests.render_graph_shaders
            NAMESPACE gfx::tests::render_graph_shaders
            INCLUDE_DIRECTORIES shaders/include
            SHADERS shaders/words.comp shaders/image.comp shaders/combine.vert shaders/combine.frag)
    endforeach()
endif()
