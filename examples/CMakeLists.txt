# ==============================================================================
# Examples: programs that show the libraries at work. With the tests, each also runs as a CTest test
# that closes itself after a number of frames (label "example").
# ==============================================================================
include(GfxRuntimeDeployment)

# A headless graphics program: the Game of Life on a compute queue, its generations copied out by a transfer queue and
# drawn offscreen by the graphics queue, all read back and checked against the CPU (graphics only: no window).
if(GFX_BACKEND_VULKAN)
    add_subdirectory(headless)
endif()

# The render graph examples: seven pipelines (pixel art, toon, cinematic, retro, heat haze, particles on the asynchronous
# compute queue, four views) as passes of one render graph, in a window or headless with a screenshot test each (render graph +
# platform + camera).
if(GFX_BACKEND_VULKAN AND TARGET gfx_render_graph AND TARGET gfx_platform_graphics AND TARGET gfx_camera)
    add_subdirectory(render_graph)
endif()

# A window presenting Vulkan frames driven by a compile-time input schema (platform + graphics).
if(GFX_BUILD_PLATFORM AND GFX_BACKEND_VULKAN AND (GFX_PLATFORM_BACKEND_SDL3 OR GFX_PLATFORM_BACKEND_GLFW))
    add_subdirectory(windowed)
endif()

# An editor-like UI (docking, menus, a table, inspectors, SDF text) over a scene, both drawn by a render thread
# (UI + platform + graphics, with the UI's atlas tool for its fonts).
if(GFX_BACKEND_VULKAN AND TARGET gfx_ui_platform AND TARGET gfx_ui_atlas_builder)
    add_subdirectory(ui_editor)
endif()

# A headless physics scene (Box3D, the reference backend or the GPU backend) with a perspective and a map camera,
# checking the step, the queries and the camera math (physics + camera; no graphics, platform or UI but the GPU
# backend's own device).
if(TARGET gfx_physics AND TARGET gfx_camera)
    add_subdirectory(physics)
endif()

# The physics sandbox: a physics world (Box3D, the reference backend or the GPU backend on the sandbox's device) drawn
# as lit meshes with Vulkan, seen through an orbit camera, with UI panels (physics + camera + graphics + platform + UI,
# with the UI's atlas tool for its font).
if(GFX_BACKEND_VULKAN AND TARGET gfx_ui_platform AND TARGET gfx_ui_atlas_builder AND TARGET gfx_physics AND TARGET gfx_camera)
    add_subdirectory(physics_sandbox)
endif()

# The asset manager's examples: content cooked into packs on their first run, streamed through the asset manager and
# drawn with Vulkan, with a HUD (assets + graphics + platform + UI + camera, with the asset cooker and the UI's atlas tool).
if(GFX_BACKEND_VULKAN AND TARGET gfx_ui_platform AND TARGET gfx_ui_atlas_builder AND TARGET gfx_camera AND TARGET gfx_assets_graphics
   AND TARGET gfx_asset_import)
    add_subdirectory(assets)
endif()
