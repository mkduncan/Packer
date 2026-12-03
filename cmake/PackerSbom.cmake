# Software bill of materials (Section 24.3): an SPDX 2.3 JSON document of
# the executables and every third-party library this configuration links,
# from dependencies/manifest.cmake (version, pinned archive URL and SHA-256,
# license, homepage, package URL). Writes <build>/sbom.spdx.json.in at
# configure time; scripts/package.cmake fills in the creation time and the
# revision when it packages a release, so the document in a package names
# the commit it was built from and two packages of one commit are identical.
include_guard(GLOBAL)

function(_packer_json_escape out value)
  string(REPLACE "\\" "\\\\" value "${value}")
  string(REPLACE "\"" "\\\"" value "${value}")
  set(${out} "${value}" PARENT_SCOPE)
endfunction()

function(packer_generate_sbom)
  get_property(deps GLOBAL PROPERTY PACKER_DEPS)
  set(packages "")
  set(relationships "    { \"spdxElementId\": \"SPDXRef-DOCUMENT\", \"relationshipType\": \"DESCRIBES\", \"relatedSpdxElement\": \"SPDXRef-Package-packer\" }")
  set(listed "")
  foreach(name ${deps})
    get_property(dist GLOBAL PROPERTY PACKER_DEP_${name}_DIST)
    string(TOLOWER "${name}" lc)
    if(dist STREQUAL "test-only" OR NOT ${lc}_SOURCE_DIR)
      continue() # not shipped, or not part of this configuration
    endif()
    foreach(f VERSION URL SHA256 SPDX HOMEPAGE PURPOSE MECHANISM)
      get_property(v GLOBAL PROPERTY PACKER_DEP_${name}_${f})
      _packer_json_escape(v "${v}")
      set(${f} "${v}")
    endforeach()
    set(ref "")
    if(HOMEPAGE MATCHES "^https://github\\.com/([^/]+)/([^/]+)$")
      set(ref ",\n      \"externalRefs\": [ { \"referenceCategory\": \"PACKAGE-MANAGER\", \"referenceType\": \"purl\", \"referenceLocator\": \"pkg:github/${CMAKE_MATCH_1}/${CMAKE_MATCH_2}@${VERSION}\" } ]")
    endif()
    string(APPEND packages ",\n    {\n      \"SPDXID\": \"SPDXRef-Package-${lc}\",\n      \"name\": \"${name}\",\n"
      "      \"versionInfo\": \"${VERSION}\",\n      \"downloadLocation\": \"${URL}\",\n      \"homepage\": \"${HOMEPAGE}\",\n"
      "      \"filesAnalyzed\": false,\n"
      "      \"checksums\": [ { \"algorithm\": \"SHA256\", \"checksumValue\": \"${SHA256}\" } ],\n"
      "      \"licenseConcluded\": \"${SPDX}\",\n      \"licenseDeclared\": \"${SPDX}\",\n      \"copyrightText\": \"NOASSERTION\",\n"
      "      \"comment\": \"Used for: ${PURPOSE}. Source: ${MECHANISM}; statically linked.\"${ref}\n    }")
    string(APPEND relationships ",\n    { \"spdxElementId\": \"SPDXRef-Package-packer\", \"relationshipType\": \"CONTAINS\", \"relatedSpdxElement\": \"SPDXRef-Package-${lc}\" }")
    list(APPEND listed ${name})
  endforeach()
  set(product "${PACKER_PRODUCT_NAME}")
  string(TOLOWER "${product}" product_lc)
  string(CONCAT doc "{\n  \"spdxVersion\": \"SPDX-2.3\",\n  \"dataLicense\": \"CC0-1.0\",\n  \"SPDXID\": \"SPDXRef-DOCUMENT\",\n"
    "  \"name\": \"${product_lc}-${PROJECT_VERSION}-${CMAKE_SYSTEM_NAME}\",\n"
    "  \"documentNamespace\": \"${PACKER_REPOSITORY}/spdx/${product_lc}/${PROJECT_VERSION}/${CMAKE_SYSTEM_NAME}/@PACKER_REVISION@\",\n"
    "  \"creationInfo\": { \"created\": \"@PACKER_CREATED@\", \"creators\": [ \"Tool: cmake/PackerSbom.cmake\" ] },\n"
    "  \"packages\": [\n    {\n      \"SPDXID\": \"SPDXRef-Package-packer\",\n      \"name\": \"${product}\",\n"
    "      \"versionInfo\": \"${PROJECT_VERSION}\",\n      \"downloadLocation\": \"${PACKER_REPOSITORY}\",\n"
    "      \"homepage\": \"${PACKER_REPOSITORY}\",\n      \"filesAnalyzed\": false,\n"
    "      \"licenseConcluded\": \"${PACKER_LICENSE}\",\n      \"licenseDeclared\": \"${PACKER_LICENSE}\",\n"
    "      \"copyrightText\": \"Copyright (c) 2026 mkduncan\",\n"
    "      \"comment\": \"Executables of revision @PACKER_REVISION@ (${PACKER_DISTRIBUTION} distribution).\"\n    }"
    "${packages}\n  ],\n  \"relationships\": [\n${relationships}\n  ]\n}\n")
  file(WRITE "${CMAKE_BINARY_DIR}/sbom.spdx.json.in" "${doc}")
  list(LENGTH listed n)
  message(STATUS "SBOM: ${n} libraries (sbom.spdx.json.in)")
endfunction()
