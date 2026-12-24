# Dependency acquisition: FetchContent from pinned, hash-verified archives.
include_guard(GLOBAL)
include(FetchContent)

set(PACKER_DEPS_DOWNLOAD_DIR "${PROJECT_SOURCE_DIR}/.deps/dl" CACHE PATH
    "Directory that caches downloaded dependency archives (enables offline builds)")
set(FETCHCONTENT_QUIET ON)

# packer_dep(): records manifest metadata in global properties.
function(packer_dep)
  cmake_parse_arguments(D "" "NAME;VERSION;URL;SHA256;SPDX;TIER;DIST;HOMEPAGE;MECHANISM;PURPOSE" "" ${ARGN})
  if(NOT D_NAME OR NOT D_URL OR NOT D_SHA256)
    message(FATAL_ERROR "packer_dep: NAME, URL and SHA256 are required")
  endif()
  set_property(GLOBAL APPEND PROPERTY PACKER_DEPS ${D_NAME})
  foreach(f VERSION URL SHA256 SPDX TIER DIST HOMEPAGE MECHANISM PURPOSE)
    set_property(GLOBAL PROPERTY PACKER_DEP_${D_NAME}_${f} "${D_${f}}")
  endforeach()
endfunction()

include("${PROJECT_SOURCE_DIR}/dependencies/manifest.cmake")

# packer_fetch(<name>): downloads (or reuses the cached archive), verifies the
# hash, extracts, and sets <name>_SOURCE_DIR in the caller's scope. Upstream
# CMake projects are never added; targets are defined in cmake/deps/<name>.cmake
# so every library is built with the project's runtime, flags, and options.
function(packer_fetch name)
  get_property(url GLOBAL PROPERTY PACKER_DEP_${name}_URL)
  get_property(sha GLOBAL PROPERTY PACKER_DEP_${name}_SHA256)
  get_property(ver GLOBAL PROPERTY PACKER_DEP_${name}_VERSION)
  if(NOT url)
    message(FATAL_ERROR "packer_fetch: '${name}' is not declared in dependencies/manifest.cmake")
  endif()
  string(REGEX MATCH "\.(tar\.gz|tar\.xz|tar\.bz2|tgz|zip)$" ext "${url}")
  FetchContent_Declare(${name}
    URL "${url}"
    URL_HASH SHA256=${sha}
    DOWNLOAD_DIR "${PACKER_DEPS_DOWNLOAD_DIR}"
    DOWNLOAD_NAME "${name}-${ver}${ext}"
    DOWNLOAD_EXTRACT_TIMESTAMP FALSE
    SOURCE_SUBDIR "__packer_targets_defined_in_cmake_deps__")
  FetchContent_MakeAvailable(${name})
  string(TOLOWER "${name}" lc)
  set(${name}_SOURCE_DIR "${${lc}_SOURCE_DIR}" PARENT_SCOPE)
endfunction()

# packer_third_party_target(<target>): applies the settings shared by all
# third-party static libraries (no first-party warnings-as-errors).
function(packer_third_party_target target)
  set_target_properties(${target} PROPERTIES FOLDER third_party POSITION_INDEPENDENT_CODE ON)
  if(MSVC)
    target_compile_options(${target} PRIVATE /W0 /utf-8)
    if(CMAKE_BUILD_TYPE STREQUAL "Debug")
      target_compile_options(${target} PRIVATE /O2 /Ob2)
    endif()
    target_compile_definitions(${target} PRIVATE _CRT_SECURE_NO_WARNINGS _CRT_NONSTDC_NO_DEPRECATE)
  else()
    target_compile_options(${target} PRIVATE -w)
  endif()
endfunction()

# packer_expose_headers(<target> <src_dir> <dest_subdir> <header>...): copies only
# the public headers into a private include root so that unrelated files in a
# dependency's source tree (for example lz4's bundled xxhash.h or libbsc's
# `version` file) can never shadow other headers.
function(packer_expose_headers target src_dir dest_subdir)
  set(root "${CMAKE_BINARY_DIR}/_deps/include/${target}")
  foreach(h ${ARGN})
    configure_file("${src_dir}/${h}" "${root}/${dest_subdir}/${h}" COPYONLY)
  endforeach()
  get_target_property(_type ${target} TYPE)
  if(_type STREQUAL "INTERFACE_LIBRARY")
    target_include_directories(${target} SYSTEM INTERFACE "${root}")
  else()
    target_include_directories(${target} SYSTEM PUBLIC "${root}")
  endif()
endfunction()
