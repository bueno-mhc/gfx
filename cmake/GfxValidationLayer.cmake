# The Vulkan validation layer the tests and examples enable: gfx_prepare_validation_layer() makes
# <build>/vulkan-validation-layer at configure time and sets GFX_VULKAN_VALIDATION_LAYER_DIRECTORY to it (CTest's
# VK_ADD_LAYER_PATH, the tests' GFX_TEST_VULKAN_LAYER_DIRECTORY; .vscode/launch.json names the same folder).
#
# Which layer (docs/PERFORMANCE.md §11): MSYS2's ucrt64 build of the layer locks its state through libstdc++'s
# std::shared_mutex, which MinGW implements with winpthreads' pthread_rwlock (§6 defect 17: about 900 ns a lock, readers
# sleeping on each other); a GPU XPBD world recording its steps on its own thread made the open world example 61 ms a frame
# validated (4.2 ms without the layer). MSYS2's clang64 build (libc++, Windows locks) validates the same frames in 4.2 ms.
# It imports libSPIRV-Tools.dll and libSPIRV-Tools-opt.dll — names the ucrt64 builds next to every Debug program (glslang's)
# already hold in the process, and Windows binds a DLL to an already loaded module of the same name (error 127) —, so it is
# copied with those two renamed vvlSPIRV-Tools*.dll (same lengths: only the import names change; cmake/tools/
# copy_with_imports.cpp). The loader finds libc++.dll and libunwind.dll beside the layer (it loads layers with
# LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR).
#
# GFX_VULKAN_FAST_VALIDATION_LAYER (ON): use the clang64 layer when MSYS2 has it (pacman -S
# mingw-w64-clang-x86_64-vulkan-validation-layers); otherwise, or OFF, the folder holds a manifest naming the system's layer.
include_guard(GLOBAL)

option(GFX_VULKAN_FAST_VALIDATION_LAYER
       "Validate with MSYS2's clang64 build of the Vulkan validation layer when installed (much faster than the ucrt64 build)" ON)

function(gfx_prepare_validation_layer)
    # The system's layer (MSYS2 installs its manifest in bin/), as the tests always found it.
    cmake_path(GET CMAKE_CXX_COMPILER PARENT_PATH _toolchain_binary_directory)
    find_path(GFX_VULKAN_SYSTEM_VALIDATION_LAYER_DIRECTORY VkLayer_khronos_validation.json
        HINTS "${_toolchain_binary_directory}" "${_toolchain_binary_directory}/../share/vulkan/explicit_layer.d"
              ENV VULKAN_SDK
        PATH_SUFFIXES Bin bin)

    # MSYS2's clang64 layer beside the toolchain's environment (…/ucrt64/bin → …/clang64/bin).
    set(_clang64 "${_toolchain_binary_directory}/../../clang64/bin")
    cmake_path(NORMAL_PATH _clang64)
    string(REGEX REPLACE "/$" "" _clang64 "${_clang64}")
    set(GFX_VULKAN_FAST_VALIDATION_LAYER_SOURCE "${_clang64}" CACHE PATH
        "Where MSYS2's clang64 validation layer and its DLLs are (GFX_VULKAN_FAST_VALIDATION_LAYER)")
    set(_source "${GFX_VULKAN_FAST_VALIDATION_LAYER_SOURCE}")
    set(_layer "${CMAKE_BINARY_DIR}/vulkan-validation-layer")
    set(_fast_files VkLayer_khronos_validation.dll VkLayer_khronos_validation.json libSPIRV-Tools.dll libSPIRV-Tools-opt.dll
                    libc++.dll libunwind.dll)
    set(_fast OFF)
    if(WIN32 AND MINGW AND GFX_VULKAN_FAST_VALIDATION_LAYER)
        set(_fast ON)
        foreach(_file IN LISTS _fast_files)
            if(NOT EXISTS "${_source}/${_file}")
                set(_fast OFF)
            endif()
        endforeach()
    endif()

    if(_fast)
        # The copier, built once per build tree (statically: it runs before anything is deployed).
        set(_tool "${CMAKE_BINARY_DIR}/cmake_tools/gfx_copy_with_imports${CMAKE_EXECUTABLE_SUFFIX}")
        set(_tool_source "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/tools/copy_with_imports.cpp")
        if(NOT EXISTS "${_tool}" OR "${_tool_source}" IS_NEWER_THAN "${_tool}")
            try_compile(_built
                SOURCES "${_tool_source}"
                CXX_STANDARD 17
                LINK_OPTIONS -static
                COPY_FILE "${_tool}"
                OUTPUT_VARIABLE _output)
            if(NOT _built)
                message(WARNING "gfx: the validation layer's copier did not build; the tests use the system's layer:\n${_output}")
                set(_fast OFF)
            endif()
        endif()
    endif()

    file(MAKE_DIRECTORY "${_layer}")
    if(_fast)
        # The layer and its DLLs, the SPIRV-Tools ones renamed in every import; rewritten only when they change.
        set(_renames libSPIRV-Tools.dll=vvlSPIRV-Tools.dll libSPIRV-Tools-opt.dll=vvlSPIRV-Tools-opt.dll)
        foreach(_pair IN ITEMS "VkLayer_khronos_validation.dll|VkLayer_khronos_validation.dll" "libSPIRV-Tools.dll|vvlSPIRV-Tools.dll"
                               "libSPIRV-Tools-opt.dll|vvlSPIRV-Tools-opt.dll" "libc++.dll|libc++.dll" "libunwind.dll|libunwind.dll")
            string(REPLACE "|" ";" _pair "${_pair}")
            list(GET _pair 0 _from)
            list(GET _pair 1 _to)
            execute_process(COMMAND "${_tool}" "${_source}/${_from}" "${_layer}/${_to}" ${_renames}
                            RESULT_VARIABLE _result OUTPUT_QUIET ERROR_VARIABLE _error)
            if(NOT _result EQUAL 0)
                message(WARNING "gfx: copying the validation layer failed (${_error}); the tests use the system's layer")
                set(_fast OFF)
                break()
            endif()
            set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_source}/${_from}")
        endforeach()
    endif()
    if(_fast)
        configure_file("${_source}/VkLayer_khronos_validation.json" "${_layer}/VkLayer_khronos_validation.json" COPYONLY)
        message(STATUS "gfx: Vulkan validation layer: MSYS2's clang64 build, copied into ${_layer}")
    elseif(GFX_VULKAN_SYSTEM_VALIDATION_LAYER_DIRECTORY)
        # A manifest naming the system's layer by its absolute path: the same folder either way.
        file(READ "${GFX_VULKAN_SYSTEM_VALIDATION_LAYER_DIRECTORY}/VkLayer_khronos_validation.json" _manifest)
        string(REGEX MATCH "\"library_path\"[ \t]*:[ \t]*\"([^\"]*)\"" _ "${_manifest}")
        set(_library "${CMAKE_MATCH_1}")
        string(REPLACE "\\\\" "/" _library "${_library}")
        cmake_path(ABSOLUTE_PATH _library BASE_DIRECTORY "${GFX_VULKAN_SYSTEM_VALIDATION_LAYER_DIRECTORY}" NORMALIZE)
        string(REGEX REPLACE "\"library_path\"[ \t]*:[ \t]*\"[^\"]*\"" "\"library_path\": \"${_library}\"" _manifest "${_manifest}")
        file(CONFIGURE OUTPUT "${_layer}/VkLayer_khronos_validation.json" CONTENT "${_manifest}" @ONLY)
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${GFX_VULKAN_SYSTEM_VALIDATION_LAYER_DIRECTORY}/VkLayer_khronos_validation.json")
        message(STATUS "gfx: Vulkan validation layer: ${_library} (named from ${_layer})")
    else()
        message(STATUS "gfx: Vulkan validation layers not found: the Vulkan tests run without them")
        set(GFX_VULKAN_VALIDATION_LAYER_DIRECTORY "" CACHE INTERNAL "The Vulkan validation layer's manifest folder (none found)")
        return()
    endif()
    set(GFX_VULKAN_VALIDATION_LAYER_DIRECTORY "${_layer}" CACHE INTERNAL
        "The Vulkan validation layer's manifest folder the tests and examples point VK_ADD_LAYER_PATH at")
endfunction()
