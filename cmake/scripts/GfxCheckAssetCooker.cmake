# Checks gfx_asset_cooker (CTest AssetCooker.ToolCooksTheSamePackOnAnyNumberOfThreads): the corpus cooked on one thread and on
# eight gives the same pack, byte for byte, through a derived-data cache or without one; a source without a sidecar fails
# (exit 1) naming it; a wrong command line fails (exit 2).
#   cmake -DCOOKER=<gfx_asset_cooker> -DCORPUS=<tests/assets/cook_corpus> -DDIRECTORY=<scratch> -P GfxCheckAssetCooker.cmake
foreach(variable IN ITEMS COOKER CORPUS DIRECTORY)
    if(NOT DEFINED ${variable})
        message(FATAL_ERROR "GfxCheckAssetCooker: -D${variable}=... is needed.")
    endif()
endforeach()
file(REMOVE_RECURSE "${DIRECTORY}")
file(MAKE_DIRECTORY "${DIRECTORY}")

function(cook name threads)
    execute_process(COMMAND "${COOKER}" --root "${CORPUS}" --search "${CORPUS}" --threads ${threads} ${ARGN}
                            --output "${DIRECTORY}/${name}.gfxpack" --depfile "${DIRECTORY}/${name}.d" "${CORPUS}"
                    RESULT_VARIABLE result OUTPUT_VARIABLE output ERROR_VARIABLE errors)
    if(NOT result EQUAL 0)
        message(FATAL_ERROR "gfx_asset_cooker (${name}) failed (${result}):\n${output}${errors}")
    endif()
    message(STATUS "${name}: ${output}")
endfunction()

cook(one 1)
cook(eight 8)
cook(cached_one 1 --cache "${DIRECTORY}/cache")
cook(cached_eight 8 --cache "${DIRECTORY}/cache")
file(SHA256 "${DIRECTORY}/one.gfxpack" one)
foreach(name IN ITEMS eight cached_one cached_eight)
    file(SHA256 "${DIRECTORY}/${name}.gfxpack" other)
    if(NOT one STREQUAL other)
        message(FATAL_ERROR "The packs one and ${name} differ.")
    endif()
endforeach()
file(READ "${DIRECTORY}/one.d" depfile)
if(NOT depfile MATCHES "common\\.glsl" OR NOT depfile MATCHES "albedo\\.png\\.meta")
    message(FATAL_ERROR "The depfile does not name the include and the sidecars:\n${depfile}")
endif()

# A source without a sidecar: exit 1 naming it.
file(WRITE "${DIRECTORY}/lonely.json" "{\"a\": 1}")
execute_process(COMMAND "${COOKER}" --root "${DIRECTORY}" --output "${DIRECTORY}/lonely.gfxpack" "${DIRECTORY}/lonely.json"
                RESULT_VARIABLE result ERROR_VARIABLE errors)
if(NOT result EQUAL 1 OR NOT errors MATCHES "lonely\\.json\\.meta")
    message(FATAL_ERROR "A source without a sidecar gave ${result}:\n${errors}")
endif()

# A wrong command line: exit 2.
execute_process(COMMAND "${COOKER}" --threads 0 --output "${DIRECTORY}/x.gfxpack" "${CORPUS}" RESULT_VARIABLE result ERROR_VARIABLE errors)
if(NOT result EQUAL 2)
    message(FATAL_ERROR "A wrong command line gave ${result}:\n${errors}")
endif()
message(STATUS "gfx_asset_cooker: the same pack on one thread and eight, with and without the cache")
