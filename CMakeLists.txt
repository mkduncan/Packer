cmake_minimum_required(VERSION 3.28)

# Application version (semantic versioning). The archive format is versioned
# independently in src/archive/format.hpp; see docs/format/README.md.
project(Packer VERSION 0.6.0 LANGUAGES C CXX
        DESCRIPTION "Lossless archiver with reversible precompression and adaptive compression")

# ---- Project parameters (change in this one place) ---------------------------
set(PACKER_PRODUCT_NAME "Packer" CACHE STRING "Product name")
set(PACKER_CLI_NAME "packer" CACHE STRING "CLI executable name")
set(PACKER_GUI_NAME "packer-gui" CACHE STRING "GUI executable name")
set(PACKER_LICENSE "MIT" CACHE STRING "First-party SPDX license identifier")
set(PACKER_REPOSITORY "https://github.com/mkduncan/Packer" CACHE STRING "Project repository URL")

# ---- Options -----------------------------------------------------------------
set(PACKER_CXX_STANDARD 23 CACHE STRING "C++ standard: 23 (production baseline) or 26 (experimental)")
set_property(CACHE PACKER_CXX_STANDARD PROPERTY STRINGS 23 26)
set(PACKER_DISTRIBUTION "permissive" CACHE STRING "permissive | extended | experimental")
set_property(CACHE PACKER_DISTRIBUTION PROPERTY STRINGS permissive extended experimental)
option(PACKER_BUILD_GUI "Build the desktop GUI (packer-gui)" ON)
option(PACKER_BUILD_TESTS "Build the test suites" ON)
option(PACKER_BUILD_FUZZERS "Build libFuzzer targets (requires PACKER_SANITIZER=fuzzer)" OFF)
option(PACKER_WARNINGS_AS_ERRORS "Treat first-party warnings as errors" ON)
option(PACKER_COVERAGE "Instrument first-party code for source-based coverage (clang)" OFF)
option(PACKER_ANALYZE "Run MSVC code analysis (/analyze) on first-party code" OFF)
option(PACKER_LTO "ThinLTO across first- and third-party code (clang-cl, lld-link, llvm-lib)" OFF)
set(PACKER_SANITIZER "none" CACHE STRING "none | address | undefined | address_undefined | thread | fuzzer")
set(PACKER_PREBUILT_DEPS_DIR "" CACHE PATH "Directory containing prebuilt third-party libraries (PrebuiltDeps.cmake)")

list(APPEND CMAKE_MODULE_PATH "${PROJECT_SOURCE_DIR}/cmake")
include(PackerToolchain)
include(PackerDeps)
include(PackerTargets)

set(_packer_using_prebuilt OFF)
if(PACKER_PREBUILT_DEPS_DIR AND EXISTS "${PACKER_PREBUILT_DEPS_DIR}/PrebuiltDeps.cmake")
  set(_packer_using_prebuilt ON)
  message(STATUS "Packer: using prebuilt third-party libraries from ${PACKER_PREBUILT_DEPS_DIR}")
  if(PACKER_BUILD_TESTS)
    enable_testing()
  endif()
  include("${PACKER_PREBUILT_DEPS_DIR}/PrebuiltDeps.cmake")
else()
  # Engine dependencies (Permissive Production Build set; docs/dependency-audit.md).
  foreach(dep zstd lz4 brotli brunsli xz libdeflate zlib snappy libbsc bzip2 lzmasdk zpaq zopfli lzfse kanzi flac takx charls
              libwebp highway skcms libjxl blake3 xxhash libsodium nlohmann_json)
    include(deps/${dep})
  endforeach()
  if(PACKER_BUILD_GUI)
    include(deps/sdl3)
    include(deps/imgui)
  endif()
  if(PACKER_BUILD_TESTS)
    enable_testing()
    include(deps/googletest)
  endif()
endif()
include(PackerNotices)
packer_generate_notices()
include(PackerSbom)
packer_generate_sbom()

add_subdirectory(src)
if(PACKER_BUILD_TESTS)
  add_subdirectory(tests)
endif()
if(PACKER_BUILD_TESTS OR PACKER_BUILD_FUZZERS)
  add_subdirectory(fuzz)
endif()
if(NOT _packer_using_prebuilt)
  include(PackerPrebuiltDeps)
  packer_setup_prebuilt_deps_export()
endif()

message(STATUS "Packer ${PROJECT_VERSION}: C++${PACKER_CXX_STANDARD}, distribution=${PACKER_DISTRIBUTION}, "
               "gui=${PACKER_BUILD_GUI}, sanitizer=${PACKER_SANITIZER}, compiler=${CMAKE_CXX_COMPILER_ID} ${CMAKE_CXX_COMPILER_VERSION}")
