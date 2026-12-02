# Writes the software bill of materials (SPDX 2.3, JSON) of gfx from the third-party manifest (cmake/third_party.json): gfx
# itself, then every component with its version, download location, SHA-256, declared license and copyright, and how gfx
# relates to it (libraries and runtimes: DEPENDS_ON; build-time tools: BUILD_DEPENDENCY_OF; tests and fonts:
# TEST_DEPENDENCY_OF). The same manifest gives the same bytes (the creation date is the manifest's).
#   cmake -DMANIFEST=<third_party.json> -DOUTPUT=<gfx.spdx.json> -DVERSION=<x.y.z> -DHOMEPAGE=<url> -P GfxWriteSbom.cmake
foreach(variable IN ITEMS MANIFEST OUTPUT VERSION HOMEPAGE)
    if(NOT DEFINED ${variable})
        message(FATAL_ERROR "GfxWriteSbom: -D${variable}=... is needed.")
    endif()
endforeach()

file(READ "${MANIFEST}" manifest)
file(SHA256 "${MANIFEST}" manifest_hash)
string(JSON date GET "${manifest}" date)

# A JSON string of @p text.
function(json_string text output)
    string(REPLACE "\\" "\\\\" escaped "${text}")
    string(REPLACE "\"" "\\\"" escaped "${escaped}")
    string(REPLACE "\n" "\\n" escaped "${escaped}")
    set(${output} "\"${escaped}\"" PARENT_SCOPE)
endfunction()

# An SPDX element identifier for @p name.
function(spdx_identifier name output)
    string(REGEX REPLACE "[^A-Za-z0-9.-]+" "-" identifier "${name}")
    string(REGEX REPLACE "-+$" "" identifier "${identifier}")
    set(${output} "SPDXRef-${identifier}" PARENT_SCOPE)
endfunction()

json_string("gfx ${VERSION}" document_name)
json_string("${HOMEPAGE}/spdx/gfx-${VERSION}-${manifest_hash}" namespace)
json_string("${HOMEPAGE}" homepage)
string(CONCAT packages "    {\n      \"SPDXID\": \"SPDXRef-gfx\",\n      \"name\": \"gfx\",\n      \"versionInfo\": \"${VERSION}\",\n"
             "      \"downloadLocation\": ${homepage},\n      \"homepage\": ${homepage},\n      \"filesAnalyzed\": false,\n"
             "      \"licenseConcluded\": \"MIT\",\n      \"licenseDeclared\": \"MIT\",\n"
             "      \"copyrightText\": \"2026 Matheus Henrique Couto Bueno\",\n      \"primaryPackagePurpose\": \"LIBRARY\"\n    }")
set(relationships "    {\"spdxElementId\": \"SPDXRef-DOCUMENT\", \"relationshipType\": \"DESCRIBES\", \"relatedSpdxElement\": \"SPDXRef-gfx\"}")
string(JSON count LENGTH "${manifest}" components)
math(EXPR last "${count} - 1")
foreach(index RANGE ${last})
    string(JSON name GET "${manifest}" components ${index} name)
    string(JSON version GET "${manifest}" components ${index} version)
    string(JSON license GET "${manifest}" components ${index} license)
    string(JSON copyright GET "${manifest}" components ${index} copyright)
    string(JSON kind GET "${manifest}" components ${index} kind)
    string(JSON users_count LENGTH "${manifest}" components ${index} used_by)
    set(users "")
    if(users_count GREATER 0)
        math(EXPR last_user "${users_count} - 1")
        foreach(user RANGE ${last_user})
            string(JSON used GET "${manifest}" components ${index} used_by ${user})
            list(APPEND users "${used}")
        endforeach()
    endif()
    list(JOIN users ", " users)
    spdx_identifier("${name}" identifier)
    json_string("${name}" name_text)
    json_string("${version}" version_text)
    json_string("${license}" license_text)
    json_string("${copyright}" copyright_text)
    json_string("${kind}; used by ${users}" comment)
    set(location "NOASSERTION")
    set(checksums "")
    string(JSON download_count LENGTH "${manifest}" components ${index} downloads)
    if(download_count GREATER 0)
        string(JSON location GET "${manifest}" components ${index} downloads 0 download)
        string(JSON sha256 GET "${manifest}" components ${index} downloads 0 sha256)
        if(sha256)
            set(checksums "      \"checksums\": [{\"algorithm\": \"SHA256\", \"checksumValue\": \"${sha256}\"}],\n")
        endif()
    endif()
    json_string("${location}" location_text)
    string(APPEND packages ",\n    {\n      \"SPDXID\": \"${identifier}\",\n      \"name\": ${name_text},\n      \"versionInfo\": ${version_text},\n"
                           "      \"downloadLocation\": ${location_text},\n${checksums}      \"filesAnalyzed\": false,\n"
                           "      \"licenseConcluded\": ${license_text},\n      \"licenseDeclared\": ${license_text},\n"
                           "      \"copyrightText\": ${copyright_text},\n      \"comment\": ${comment}\n    }")
    if(kind STREQUAL "library" OR kind STREQUAL "runtime")
        string(APPEND relationships ",\n    {\"spdxElementId\": \"SPDXRef-gfx\", \"relationshipType\": \"DEPENDS_ON\", \"relatedSpdxElement\": \"${identifier}\"}")
    elseif(kind STREQUAL "tool")
        string(APPEND relationships ",\n    {\"spdxElementId\": \"${identifier}\", \"relationshipType\": \"BUILD_DEPENDENCY_OF\", \"relatedSpdxElement\": \"SPDXRef-gfx\"}")
    else()
        string(APPEND relationships ",\n    {\"spdxElementId\": \"${identifier}\", \"relationshipType\": \"TEST_DEPENDENCY_OF\", \"relatedSpdxElement\": \"SPDXRef-gfx\"}")
    endif()
endforeach()

string(CONCAT document "{\n  \"spdxVersion\": \"SPDX-2.3\",\n  \"dataLicense\": \"CC0-1.0\",\n  \"SPDXID\": \"SPDXRef-DOCUMENT\",\n"
             "  \"name\": ${document_name},\n  \"documentNamespace\": ${namespace},\n"
             "  \"creationInfo\": {\"created\": \"${date}T00:00:00Z\", \"creators\": [\"Tool: gfx GfxWriteSbom.cmake\"]},\n"
             "  \"documentDescribes\": [\"SPDXRef-gfx\"],\n"
             "  \"packages\": [\n${packages}\n  ],\n  \"relationships\": [\n${relationships}\n  ]\n}\n")
file(WRITE "${OUTPUT}.part" "${document}")
string(JSON check ERROR_VARIABLE error LENGTH "${document}" packages)
if(error)
    message(FATAL_ERROR "GfxWriteSbom: the document is not valid JSON: ${error}")
endif()
file(RENAME "${OUTPUT}.part" "${OUTPUT}")
math(EXPR described "${check} - 1")
message(STATUS "SBOM: ${OUTPUT} (${described} components)")
