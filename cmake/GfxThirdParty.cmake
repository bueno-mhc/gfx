# ==============================================================================
# The third-party manifest (cmake/third_party.json): every component gfx fetches, finds or ships — name, version, SPDX
# license expression, copyright, what uses it, where it comes from (location and SHA-256, the same as cmake/
# GfxDependencies.cmake's declarations, which the license audit checks) — and the SBOM made from it:
#   gfx_sbom  writes <build>/gfx.spdx.json (SPDX 2.3) with every build (cmake/scripts/GfxWriteSbom.cmake).
# The license audit and the SBOM's checks are CTest tests (tests/licenses).
# ==============================================================================
include_guard(GLOBAL)

set(GFX_THIRD_PARTY_MANIFEST "${PROJECT_SOURCE_DIR}/cmake/third_party.json" CACHE INTERNAL "The third-party manifest")
set(GFX_SBOM "${CMAKE_BINARY_DIR}/gfx.spdx.json" CACHE INTERNAL "The SPDX software bill of materials")
add_custom_command(
    OUTPUT "${GFX_SBOM}"
    COMMAND ${CMAKE_COMMAND} -DMANIFEST=${GFX_THIRD_PARTY_MANIFEST} -DOUTPUT=${GFX_SBOM} -DVERSION=${PROJECT_VERSION}
            -DHOMEPAGE=${PROJECT_HOMEPAGE_URL} -P ${PROJECT_SOURCE_DIR}/cmake/scripts/GfxWriteSbom.cmake
    DEPENDS "${GFX_THIRD_PARTY_MANIFEST}" "${PROJECT_SOURCE_DIR}/cmake/scripts/GfxWriteSbom.cmake"
    COMMENT "Writing the SBOM gfx.spdx.json"
    VERBATIM)
add_custom_target(gfx_sbom ALL DEPENDS "${GFX_SBOM}")
