# Portable package: copies release executables and notices into
# dist/<name>-<version>-<platform>[<suffix>]/ and archives it deterministically
# (.zip on Windows, .tar.gz on Linux/Unix by default).
# Usage: cmake -DBUILD_DIR=build/win-release -DSOURCE_DIR=. [-DDIST_DIR=<dir>] [-DPKG_SUFFIX=<str>] [-DPKG_FORMAT=zip|tar.gz] -P scripts/package.cmake
if(NOT BUILD_DIR OR NOT SOURCE_DIR)
  message(FATAL_ERROR "BUILD_DIR and SOURCE_DIR are required")
endif()
# Relative paths (as scripts/build.ps1 passes them) are taken from the
# current directory; the glob below needs absolute ones.
get_filename_component(BUILD_DIR "${BUILD_DIR}" ABSOLUTE)
get_filename_component(SOURCE_DIR "${SOURCE_DIR}" ABSOLUTE)
file(READ "${BUILD_DIR}/src/generated/core/build_info.hpp" info)
string(REGEX MATCH "version = \"([^\"]+)\"" _ "${info}")
set(version "${CMAKE_MATCH_1}")
string(REGEX MATCH "product_name = \"([^\"]+)\"" _ "${info}")
set(product "${CMAKE_MATCH_1}")
string(REGEX MATCH "system_name = \"([^\"]+)\"" _ "${info}")
set(sys "${CMAKE_MATCH_1}")
string(TOLOWER "${product}-${version}-${sys}-x64${PKG_SUFFIX}" pkg)
if(NOT PKG_FORMAT)
  if(sys STREQUAL "Windows")
    set(PKG_FORMAT "zip")
  else()
    set(PKG_FORMAT "tar.gz")
  endif()
endif()
if(NOT DIST_DIR)
  set(DIST_DIR "${SOURCE_DIR}/dist")
endif()
get_filename_component(DIST_DIR "${DIST_DIR}" ABSOLUTE)
set(stage "${DIST_DIR}/${pkg}")
file(REMOVE_RECURSE "${stage}")
file(MAKE_DIRECTORY "${stage}")
file(GLOB exes "${BUILD_DIR}/src/*.exe" "${BUILD_DIR}/src/packer" "${BUILD_DIR}/src/packer-gui")
foreach(e ${exes})
  file(COPY "${e}" DESTINATION "${stage}")
endforeach()
foreach(doc LICENSE README.md CHANGELOG.md)
  file(COPY "${SOURCE_DIR}/${doc}" DESTINATION "${stage}")
endforeach()
file(COPY_FILE "${SOURCE_DIR}/docs/user-manual.md" "${stage}/USER-MANUAL.md")
# Generated at configure time from the dependencies' license files.
if(NOT EXISTS "${BUILD_DIR}/src/THIRD_PARTY_NOTICES.txt")
  message(FATAL_ERROR "${BUILD_DIR}/src/THIRD_PARTY_NOTICES.txt is missing; configure the build first")
endif()
file(COPY "${BUILD_DIR}/src/THIRD_PARTY_NOTICES.txt" DESTINATION "${stage}")
# SPDX SBOM (cmake/PackerSbom.cmake): the configure-time document with the
# revision and its commit time, so packages of one commit are identical.
if(NOT EXISTS "${BUILD_DIR}/sbom.spdx.json.in")
  message(FATAL_ERROR "${BUILD_DIR}/sbom.spdx.json.in is missing; configure the build first")
endif()
execute_process(COMMAND git -C "${SOURCE_DIR}" rev-parse HEAD OUTPUT_VARIABLE rev
                OUTPUT_STRIP_TRAILING_WHITESPACE RESULT_VARIABLE git_rc ERROR_QUIET)
if(git_rc EQUAL 0)
  execute_process(COMMAND git -C "${SOURCE_DIR}" log -1 --format=%ct OUTPUT_VARIABLE epoch OUTPUT_STRIP_TRAILING_WHITESPACE)
  execute_process(COMMAND git -C "${SOURCE_DIR}" status --porcelain --untracked-files=no OUTPUT_VARIABLE dirty)
  if(NOT dirty STREQUAL "")
    string(APPEND rev "-modified")
  endif()
else()
  set(rev "unknown")
  set(epoch 0)
endif()
set(ENV{SOURCE_DATE_EPOCH} "${epoch}")
string(TIMESTAMP created "%Y-%m-%dT%H:%M:%SZ" UTC)
file(READ "${BUILD_DIR}/sbom.spdx.json.in" sbom)
string(REPLACE "@PACKER_REVISION@" "${rev}" sbom "${sbom}")
string(REPLACE "@PACKER_CREATED@" "${created}" sbom "${sbom}")
file(WRITE "${stage}/sbom.spdx.json" "${sbom}")
file(WRITE "${stage}/portable.txt" "Portable mode marker: configuration is stored beside the executable.\n")
file(GLOB_RECURSE files RELATIVE "${DIST_DIR}" "${stage}/*")
list(SORT files)
# Reproducible zip: libarchive records each file's modification, access, and
# creation times (the ZIP "UT" field), and `--mtime` replaces only the first,
# so all three are fixed on the staged files first. ZIP also stores local
# times: TZ=UTC0 makes the bytes independent of the packaging machine's time
# zone. (CMake's date parser rejects "T...Z".)
if(PKG_FORMAT STREQUAL "zip")
  if(CMAKE_HOST_WIN32)
    execute_process(COMMAND "${CMAKE_COMMAND}" -E env "PACKER_STAGE=${stage}" powershell -NoProfile -NonInteractive -Command
                            "$ErrorActionPreference = 'Stop'; $t = [DateTime]::new(2000, 1, 1, 0, 0, 0, [DateTimeKind]::Utc); Get-ChildItem -LiteralPath $env:PACKER_STAGE -Recurse -File | ForEach-Object { $_.CreationTimeUtc = $t; $_.LastWriteTimeUtc = $t; $_.LastAccessTimeUtc = $t }"
                    RESULT_VARIABLE rc)
    if(NOT rc EQUAL 0)
      message(FATAL_ERROR "cannot set the staged files' times")
    endif()
  endif()
  set(archive_file "${pkg}.zip")
  execute_process(COMMAND "${CMAKE_COMMAND}" -E env TZ=UTC0
                          "${CMAKE_COMMAND}" -E tar cf "${archive_file}" --format=zip "--mtime=2000-01-01 00:00:00 UTC" ${files}
                  WORKING_DIRECTORY "${DIST_DIR}" RESULT_VARIABLE rc)
elseif(PKG_FORMAT STREQUAL "tar.gz")
  set(archive_file "${pkg}.tar.gz")
  execute_process(COMMAND "${CMAKE_COMMAND}" -E env TZ=UTC0
                          "${CMAKE_COMMAND}" -E tar czf "${archive_file}" --format=gnutar "--mtime=2000-01-01 00:00:00 UTC" ${files}
                  WORKING_DIRECTORY "${DIST_DIR}" RESULT_VARIABLE rc)
else()
  message(FATAL_ERROR "unsupported PKG_FORMAT '${PKG_FORMAT}' (expected zip or tar.gz)")
endif()
if(NOT rc EQUAL 0)
  message(FATAL_ERROR "package archive creation failed (${archive_file})")
endif()
file(SHA256 "${DIST_DIR}/${archive_file}" sha)
file(WRITE "${DIST_DIR}/${archive_file}.sha256" "${sha}  ${archive_file}\n")
message(STATUS "package: ${DIST_DIR}/${archive_file} sha256=${sha}")
