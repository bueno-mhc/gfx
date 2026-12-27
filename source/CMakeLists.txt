# ==============================================================================
# The gfx libraries: core (shared), the profiler (`import gfx.profiler;`, on core only), graphics (`import gfx;`),
# platform (`import gfx.platform;`), the bridge between platform windows and graphics swapchains
# (`import gfx.platform.graphics;`), the UI (`import gfx.ui;`), physics (`import gfx.physics;`), water
# (`import gfx.water;`) and animation (`import gfx.animation;`).
# ==============================================================================
add_subdirectory(core)
add_subdirectory(profiler)
add_subdirectory(graphics)
add_subdirectory(profiler_graphics)   # the profiler's GPU timings through the graphics library (QueryPool)
if(GFX_BUILD_RENDER_GRAPH)
    add_subdirectory(render_graph)    # the render graph (`import gfx.render_graph;`), on core and graphics only
endif()
if(GFX_BUILD_PLATFORM)
    add_subdirectory(platform)
    add_subdirectory(platform_graphics)
endif()
if(GFX_BUILD_UI)
    add_subdirectory(ui)
endif()
if(GFX_BUILD_PHYSICS)
    add_subdirectory(physics)
endif()
if(GFX_BUILD_WATER)
    add_subdirectory(water)  # the water library (`import gfx.water;`), on graphics and the physics library's shapes
endif()
if(GFX_BUILD_ANIMATION)
    add_subdirectory(animation)
endif()
if(GFX_BUILD_ASSETS)
    add_subdirectory(assets)  # the asset manager (`import gfx.assets;`), on core and the profiler only
endif()
if(GFX_BUILD_RENDERER)
    add_subdirectory(renderer)  # the renderer (`import gfx.renderer;`), on the render graph and the camera library
endif()
