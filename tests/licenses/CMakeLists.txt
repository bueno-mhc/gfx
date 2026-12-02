# The license audit (docs/asset-manager-design.md §5.3): every third-party component's license allowed, the manifest in step
# with what the build fetches and with THIRD_PARTY_LICENSES.md, the importers' declared licenses allowed; a manifest with a
# forbidden or malformed license refused; the SBOM built from the manifest describing every component.
add_test(NAME LicenseAudit.ThirdPartyComponentsUseAllowedLicenses
         COMMAND ${CMAKE_COMMAND} -DMANIFEST=${GFX_THIRD_PARTY_MANIFEST} -DSOURCE_DIRECTORY=${PROJECT_SOURCE_DIR}
                 -P ${PROJECT_SOURCE_DIR}/cmake/scripts/GfxCheckLicenses.cmake)
add_test(NAME LicenseAudit.ForbiddenAndMalformedLicensesAreFound
         COMMAND ${CMAKE_COMMAND} -DMANIFEST=${CMAKE_CURRENT_SOURCE_DIR}/forbidden_manifest.json -DSOURCE_DIRECTORY=${PROJECT_SOURCE_DIR}
                 -DCROSS_CHECK=OFF "-DEXPECTED_PROBLEMS=Copyleft library|Mixed|Broken"
                 -P ${PROJECT_SOURCE_DIR}/cmake/scripts/GfxCheckLicenses.cmake)
add_test(NAME LicenseAudit.TheSbomDescribesEveryComponent
         COMMAND ${CMAKE_COMMAND} -DMANIFEST=${GFX_THIRD_PARTY_MANIFEST} -DSBOM=${GFX_SBOM}
                 -P ${PROJECT_SOURCE_DIR}/cmake/scripts/GfxCheckSbom.cmake)
