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
