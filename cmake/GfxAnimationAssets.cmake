# ==============================================================================
# gfx_add_animation_assets(): imports animation sources (glTF 2.0, FBX, OBJ, BVH, Collada and the other formats assimp
# reads) into a .gfxanim asset at build time with
# gfx_animation_importer and, optionally, embeds it into a C++ module of the target (docs/animation-format.md).
# ==============================================================================
include_guard(GLOBAL)

# gfx_add_animation_assets(<target>
#     NAME <identifier>                asset <identifier>.gfxanim; with EMBED, also the C++ constant
#     SOURCES <file>...                the first source with skins gives the skeleton, skins and meshes; every source
#                                      gives clips (joints matched by name)
#     [SETTINGS <file.json>]           scale, influences, key encoding and reduction, per-clip names, loops, root motion,
#                                      events and curves (gfx.animation.import:settings)
#     [IMPORTER glTF|FBX|assimp]       read every source with that importer (default: the first that recognizes it)
#     [OUTPUT_VARIABLE <variable>]     receives the path of the .gfxanim
#     [EMBED                           also generate a module holding the asset (16-byte aligned):
#      [MODULE <name>]                 its name (default: <target>.<identifier>, made identifiers)
#      [NAMESPACE <namespace>]         namespace of the constant (default: global)
#      [EMBEDDING EMBED_DIRECTIVE|BYTE_LIST]  default #embed on GCC 15 and Clang 19 or later
#      [PUBLIC]])                      export the module to the target's consumers (default: private)
#
# The module exports `alignas(16) inline constexpr std::array<std::byte, N> <identifier>`, which
# gfx::animation::AnimationAssetView reads at run time and checks in constant expressions:
#   static_assert(gfx::animation::AnimationAssetView::parse(hero).has_value());
# The asset is rebuilt when a source, the settings or the tool changes (depfile).
function(gfx_add_animation_assets target)
    cmake_parse_arguments(PARSE_ARGV 1 argument "EMBED;PUBLIC" "NAME;SETTINGS;IMPORTER;OUTPUT_VARIABLE;MODULE;NAMESPACE;EMBEDDING" "SOURCES")
    set(context "gfx_add_animation_assets(${target})")
    if(argument_UNPARSED_ARGUMENTS)
        message(FATAL_ERROR "${context}: unknown arguments ${argument_UNPARSED_ARGUMENTS}.")
    endif()
    if(NOT TARGET ${target})
        message(FATAL_ERROR "${context}: ${target} is not a target.")
    endif()
    if(NOT TARGET gfx_animation_importer)
        message(FATAL_ERROR "${context}: the importer is not built.\n"
                            "  Suggestion: configure with GFX_BUILD_ANIMATION=ON and GFX_BUILD_ANIMATION_IMPORT=ON.")
    endif()

    # The description, checked now rather than when the build runs the tool.
    if(NOT argument_NAME MATCHES "^[A-Za-z_][A-Za-z0-9_]*$")
        message(FATAL_ERROR "${context}: NAME '${argument_NAME}' must be a C++ identifier (letters, digits, underscores).")
    endif()
    set(name "${argument_NAME}")
    if(NOT argument_SOURCES)
        message(FATAL_ERROR "${context}: no SOURCES were given.")
    endif()
    if(DEFINED argument_IMPORTER AND NOT argument_IMPORTER MATCHES "^(glTF|FBX|assimp)$")
        message(FATAL_ERROR "${context}: IMPORTER ${argument_IMPORTER} is not one of: glTF FBX assimp.")
    endif()
    if(DEFINED argument_EMBEDDING AND NOT argument_EMBEDDING MATCHES "^(EMBED_DIRECTIVE|BYTE_LIST)$")
        message(FATAL_ERROR "${context}: EMBEDDING ${argument_EMBEDDING} is not one of: EMBED_DIRECTIVE BYTE_LIST.")
    endif()
    set(sources "")
    foreach(file IN LISTS argument_SOURCES)
        cmake_path(ABSOLUTE_PATH file BASE_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}" NORMALIZE OUTPUT_VARIABLE source)
        if(NOT EXISTS "${source}")
            message(FATAL_ERROR "${context}: the source '${source}' does not exist.")
        endif()
        list(APPEND sources "${source}")
    endforeach()
    set(arguments "")
    set(settings "")
    if(argument_SETTINGS)
        cmake_path(ABSOLUTE_PATH argument_SETTINGS BASE_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}" NORMALIZE OUTPUT_VARIABLE settings)
        if(NOT EXISTS "${settings}")
            message(FATAL_ERROR "${context}: the settings '${settings}' do not exist.")
        endif()
        list(APPEND arguments --settings "${settings}")
    endif()

    if(argument_IMPORTER)
        list(APPEND arguments --importer "${argument_IMPORTER}")
    endif()

    # Outputs: the asset, its depfile, and the module when it is embedded.
    set(output_directory "${CMAKE_CURRENT_BINARY_DIR}/gfx_animation_assets/${target}")
    file(MAKE_DIRECTORY "${output_directory}")
    set(asset "${output_directory}/${name}.gfxanim")
    set(depfile "${output_directory}/${name}.gfxanim.d")
    set(outputs "${asset}")
    if(argument_EMBED)
        if(NOT argument_MODULE)
            string(MAKE_C_IDENTIFIER "${target}" module_target)
            set(argument_MODULE "${module_target}.${name}")
        endif()
        if(NOT argument_EMBEDDING)
            set(argument_EMBEDDING BYTE_LIST)
            if((CMAKE_CXX_COMPILER_ID STREQUAL "GNU" AND CMAKE_CXX_COMPILER_VERSION VERSION_GREATER_EQUAL 15)
               OR (CMAKE_CXX_COMPILER_ID MATCHES "Clang" AND CMAKE_CXX_COMPILER_VERSION VERSION_GREATER_EQUAL 19))
                set(argument_EMBEDDING EMBED_DIRECTIVE)
            endif()
        endif()
        string(REPLACE "." "_" module_file_name "${argument_MODULE}")
        set(module_file "${output_directory}/${module_file_name}.cppm")
        list(APPEND outputs "${module_file}")
        list(APPEND arguments --embed-module "${module_file}" --module-name "${argument_MODULE}" --constant "${name}"
                              --embedding "${argument_EMBEDDING}")
        if(argument_NAMESPACE)
            list(APPEND arguments --namespace "${argument_NAMESPACE}")
        endif()
    endif()
    add_custom_command(
        OUTPUT ${outputs}
        COMMAND gfx_animation_importer ${arguments} --output "${asset}" --depfile "${depfile}" --quiet ${sources}
        DEPENDS gfx_animation_importer ${sources} ${settings}
        DEPFILE "${depfile}"
        COMMENT "Importing animation asset ${name}"
        COMMAND_EXPAND_LISTS
        VERBATIM)

    # The target depends on the asset; with EMBED, it compiles the module (`#embed` is a C++26 extension in C++23: the
    # warning is turned off for that file only).
    target_sources(${target} PRIVATE "${asset}")
    if(argument_EMBED)
        set(visibility PRIVATE)
        if(argument_PUBLIC)
            set(visibility PUBLIC)
        endif()
        target_sources(${target} ${visibility}
            FILE_SET gfx_animation_asset_${name} TYPE CXX_MODULES
            BASE_DIRS "${output_directory}"
            FILES "${module_file}")
        if(argument_EMBEDDING STREQUAL "EMBED_DIRECTIVE" AND CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
            set_source_files_properties("${module_file}" TARGET_DIRECTORY ${target} PROPERTIES COMPILE_OPTIONS "-Wno-c++26-extensions")
        endif()
    endif()
    if(argument_OUTPUT_VARIABLE)
        set(${argument_OUTPUT_VARIABLE} "${asset}" PARENT_SCOPE)
    endif()
endfunction()
