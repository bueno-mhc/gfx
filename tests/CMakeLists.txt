# One subdirectory per test suite; the helpers live in cmake/GfxTesting.cmake.
add_subdirectory(toolchain)    # toolchain conformance (C++23, import std, GoogleTest with modules)
add_subdirectory(core)         # gfx.core: shared machinery, errors, handles, identifiers, native window handle
add_subdirectory(graphics)     # the graphics library: unit tests, and its backends on the machine's GPUs
add_subdirectory(profiler)     # the profiler: recording, sessions, reports, formats, compile-out, GPU timings (after
                               # graphics: its GPU tests use the validation layers the Vulkan tests find)
if(GFX_BUILD_RENDER_GRAPH)
    add_subdirectory(render_graph) # the render graph (barriers, lifetimes, aliasing, queues; decoupled from the other libraries)
endif()
if(GFX_BUILD_PLATFORM)
    add_subdirectory(platform)          # the platform library (windowing and input)
    add_subdirectory(platform_graphics) # presentation to platform windows (gfx.platform.graphics)
endif()
if(GFX_BUILD_UI)
    add_subdirectory(ui)        # the UI library, and the font pipeline's third-party libraries
endif()
if(GFX_BUILD_PHYSICS)
    add_subdirectory(physics)   # the physics and camera libraries (decoupled from graphics, platform and UI)
endif()
if(GFX_BUILD_WATER)
    add_subdirectory(water)     # the water library on its own (no physics backend), on every GPU
endif()
if(GFX_BUILD_ANIMATION)
    add_subdirectory(animation) # the animation libraries (the runtime decoupled from graphics and physics)
endif()
if(GFX_BUILD_ASSETS)
    add_subdirectory(assets)    # the asset manager (the runtime decoupled from graphics, physics and animation)
endif()
if(GFX_BUILD_RENDERER)
    add_subdirectory(renderer)  # the renderer (GPU scene, culling, visibility buffer, resolve) on every GPU
endif()
add_subdirectory(compilation)  # code that must not compile, and naming checks
add_subdirectory(licenses)     # the license audit of every third-party component, and the SBOM
