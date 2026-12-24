# Global toolchain policy: static runtimes, reproducibility, platform gating.
include_guard(GLOBAL)

if(NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
  message(FATAL_ERROR "Packer supports 64-bit targets only (CMAKE_SIZEOF_VOID_P=${CMAKE_SIZEOF_VOID_P}).")
endif()
include(TestBigEndian)
test_big_endian(PACKER_BIG_ENDIAN)
if(PACKER_BIG_ENDIAN)
  message(FATAL_ERROR "Packer supports little-endian targets only.")
endif()

# Minimum toolchain versions (docs/build.md#toolchains).
if(CMAKE_CXX_COMPILER_ID STREQUAL "MSVC" AND CMAKE_CXX_COMPILER_VERSION VERSION_LESS 19.40)
  message(FATAL_ERROR "MSVC 19.40 (Visual Studio 2022 17.10) or newer is required.")
elseif(CMAKE_CXX_COMPILER_ID STREQUAL "GNU" AND CMAKE_CXX_COMPILER_VERSION VERSION_LESS 13)
  message(FATAL_ERROR "GCC 13 or newer is required.")
elseif(CMAKE_CXX_COMPILER_ID STREQUAL "AppleClang" AND CMAKE_CXX_COMPILER_VERSION VERSION_LESS 15)
  message(FATAL_ERROR "Apple Clang 15 (Xcode 15) or newer is required.")
elseif(CMAKE_CXX_COMPILER_ID STREQUAL "Clang" AND NOT MSVC AND CMAKE_CXX_COMPILER_VERSION VERSION_LESS 17)
  message(FATAL_ERROR "Clang 17 or newer is required.")
elseif(CMAKE_CXX_COMPILER_ID MATCHES "Clang" AND MSVC AND CMAKE_CXX_COMPILER_VERSION VERSION_LESS 18)
  message(FATAL_ERROR "clang-cl 18 or newer is required (-fcomplex-arithmetic).")
endif()

set(CMAKE_CXX_STANDARD ${PACKER_CXX_STANDARD})
# CMake maps both C++23 and C++26 to /std:c++latest on current MSVC, which would
# make the two configurations identical. Pin the exact language mode instead.
if(MSVC AND NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
  set(CMAKE_CXX23_STANDARD_COMPILE_OPTION "/std:c++23preview")
  set(CMAKE_CXX23_EXTENSION_COMPILE_OPTION "/std:c++23preview")
  set(CMAKE_CXX26_STANDARD_COMPILE_OPTION "/std:c++latest")
  set(CMAKE_CXX26_EXTENSION_COMPILE_OPTION "/std:c++latest")
elseif(MSVC)
  set(CMAKE_CXX23_STANDARD_COMPILE_OPTION "/clang:-std=c++23")
  set(CMAKE_CXX23_EXTENSION_COMPILE_OPTION "/clang:-std=c++23")
  set(CMAKE_CXX26_STANDARD_COMPILE_OPTION "/clang:-std=c++2c")
  set(CMAKE_CXX26_EXTENSION_COMPILE_OPTION "/clang:-std=c++2c")
endif()
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
# The baseline build never uses C++ modules or `import std`.
set(CMAKE_CXX_SCAN_FOR_MODULES OFF)
set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

if(MSVC)
  # Static CRT/STL for every target, first- and third-party alike.
  set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
  # Use embedded CodeView debug info (/Z7) instead of /Zi (CMP0141) so compiler
  # caches (sccache) can cache object files in Debug and RelWithDebInfo builds.
  set(CMAKE_MSVC_DEBUG_INFORMATION_FORMAT "$<$<CONFIG:Debug,RelWithDebInfo>:Embedded>")
  # Reproducible objects: no timestamps, source paths mapped to a fixed prefix.
  add_compile_options(/Brepro /utf-8 /Zc:__cplusplus)
  if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    add_compile_options("/clang:-ffile-prefix-map=${PROJECT_SOURCE_DIR}=/packer-src"
                        "/clang:-ffile-prefix-map=${CMAKE_BINARY_DIR}=/packer-build")
  else()
    # clang-cl's preprocessor conforms already and rejects the switch as unused.
    add_compile_options(/Zc:preprocessor)
    add_compile_options(/experimental:deterministic "/pathmap:${PROJECT_SOURCE_DIR}=/packer-src"
                        "/pathmap:${CMAKE_BINARY_DIR}=/packer-build")
  endif()
  # No incremental linking in any configuration: it is not reproducible, and
  # it embeds the manifest in a second link pass, which duplicates the
  # application manifest the executables carry as a source file (CVT1100 in
  # Debug builds, D-0052).
  add_link_options(/Brepro /INCREMENTAL:NO)
  if(CMAKE_BUILD_TYPE MATCHES "^(Release|RelWithDebInfo)$")
    add_link_options(/OPT:REF /OPT:ICF)
  endif()
  # Never value-changing floating point. clang-cl's /fp:precise
  # contracts a*b+c into one rounding where the target has FMA and rejects
  # turning that off after it; clang's default model is otherwise the same.
  if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    add_compile_options(/clang:-ffp-contract=off /clang:-fcomplex-arithmetic=full)
  else()
    add_compile_options(/fp:precise)
  endif()
  # Exploit mitigations for third-party code too: Control Flow
  # Guard checks its indirect calls, and buffer security checks are on
  # (first-party options are in PackerTargets.cmake).
  add_compile_options(/guard:cf /GS)
  # Strip /Od /Ob0 /RTC1 from global Debug flags and restore them on first-party
  # targets (PackerTargets.cmake) so third-party libraries can compile with /O2
  # while keeping the /MTd CRT and _DEBUG ABI intact.
  if(CMAKE_BUILD_TYPE STREQUAL "Debug")
    foreach(_lang C CXX)
      foreach(_opt /Od /Ob0 /RTC1 /Zi /ZI)
        string(REGEX REPLACE "(^| )${_opt}( |$)" " " CMAKE_${_lang}_FLAGS_DEBUG "${CMAKE_${_lang}_FLAGS_DEBUG}")
      endforeach()
      string(STRIP "${CMAKE_${_lang}_FLAGS_DEBUG}" CMAKE_${_lang}_FLAGS_DEBUG)
    endforeach()
  elseif(CMAKE_BUILD_TYPE STREQUAL "RelWithDebInfo")
    foreach(_lang C CXX)
      string(REGEX REPLACE "(^| )/Ob1( |$)" "\\1/Ob2\\2" CMAKE_${_lang}_FLAGS_RELWITHDEBINFO "${CMAKE_${_lang}_FLAGS_RELWITHDEBINFO}")
      string(REGEX REPLACE "(^| )/Zi( |$)" " " CMAKE_${_lang}_FLAGS_RELWITHDEBINFO "${CMAKE_${_lang}_FLAGS_RELWITHDEBINFO}")
      string(REGEX REPLACE "(^| )/ZI( |$)" " " CMAKE_${_lang}_FLAGS_RELWITHDEBINFO "${CMAKE_${_lang}_FLAGS_RELWITHDEBINFO}")
      string(STRIP "${CMAKE_${_lang}_FLAGS_RELWITHDEBINFO}" CMAKE_${_lang}_FLAGS_RELWITHDEBINFO)
    endforeach()
  endif()
else()
  add_compile_options(-ffp-contract=off -fno-fast-math
                      "-ffile-prefix-map=${PROJECT_SOURCE_DIR}=/packer-src"
                      "-ffile-prefix-map=${CMAKE_BINARY_DIR}=/packer-build"
                      -fstack-protector-strong)
  if(CMAKE_BUILD_TYPE STREQUAL "RelWithDebInfo")
    foreach(_lang C CXX)
      string(REGEX REPLACE "(^| )-O2( |$)" "\\1-O3\\2" CMAKE_${_lang}_FLAGS_RELWITHDEBINFO "${CMAKE_${_lang}_FLAGS_RELWITHDEBINFO}")
      string(REGEX REPLACE "(^| )-g( |$)" "\\1-gline-tables-only\\2" CMAKE_${_lang}_FLAGS_RELWITHDEBINFO "${CMAKE_${_lang}_FLAGS_RELWITHDEBINFO}")
    endforeach()
  endif()
endif()

# ThinLTO (D-0070): every C and C++ object, first- and third-party, is LLVM
# bitcode, archived by llvm-lib and optimized across modules by lld-link.
if(PACKER_LTO)
  if(NOT (MSVC AND CMAKE_CXX_COMPILER_ID MATCHES "Clang") OR NOT CMAKE_AR MATCHES "llvm-lib"
     OR NOT CMAKE_LINKER MATCHES "lld-link")
    message(FATAL_ERROR "PACKER_LTO requires clang-cl with llvm-lib and lld-link "
                        "(found ${CMAKE_CXX_COMPILER_ID}, ${CMAKE_AR}, ${CMAKE_LINKER}).")
  endif()
  add_compile_options($<$<COMPILE_LANGUAGE:C,CXX>:-flto=thin>)
  # The link-time optimization and code generation run at -O3 too (lld's
  # default is 2). Cache codegen outputs across the executables in this build.
  set(PACKER_LTO_CACHE_DIR "${CMAKE_BINARY_DIR}/lto-cache" CACHE PATH "ThinLTO link cache directory")
  add_link_options(/opt:lldlto=3 "/lldltocache:${PACKER_LTO_CACHE_DIR}")
endif()

# Sanitizer / fuzzing / coverage instrumentation applies to all code so that
# third-party decoders are exercised too.
if(PACKER_SANITIZER STREQUAL "address")
  if(MSVC AND NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    add_compile_options(/fsanitize=address /Z7)
    add_link_options(/INCREMENTAL:NO /DEBUG)
  else()
    add_compile_options(-fsanitize=address -fno-omit-frame-pointer)
    add_link_options(-fsanitize=address)
  endif()
elseif(PACKER_SANITIZER STREQUAL "undefined")
  if(MSVC AND NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    message(FATAL_ERROR "MSVC has no UBSan; use the clang-cl presets for PACKER_SANITIZER=undefined.")
  endif()
  add_compile_options(-fsanitize=undefined -fno-sanitize-recover=all -fno-sanitize=function,vptr
                      "-fsanitize-ignorelist=${PROJECT_SOURCE_DIR}/cmake/ubsan-ignorelist.txt")
  if(NOT MSVC)
    add_link_options(-fsanitize=undefined)
  endif()
elseif(PACKER_SANITIZER STREQUAL "address_undefined")
  if(MSVC)
    message(FATAL_ERROR "PACKER_SANITIZER=address_undefined is supported on GCC/Clang POSIX builds.")
  endif()
  add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=all
                      -fno-sanitize=function,vptr
                      "-fsanitize-ignorelist=${PROJECT_SOURCE_DIR}/cmake/ubsan-ignorelist.txt")
  add_link_options(-fsanitize=address,undefined)
elseif(PACKER_SANITIZER STREQUAL "thread")
  if(MSVC)
    message(FATAL_ERROR "PACKER_SANITIZER=thread is supported on GCC/Clang POSIX builds.")
  endif()
  add_compile_options(-fsanitize=thread -fno-omit-frame-pointer)
  add_link_options(-fsanitize=thread)
elseif(PACKER_SANITIZER STREQUAL "fuzzer")
  if(MSVC AND NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    add_compile_options(/fsanitize=address /fsanitize-coverage=inline-8bit-counters
                        /fsanitize-coverage=edge /fsanitize-coverage=trace-cmp /fsanitize-coverage=trace-div /Z7)
    add_link_options(/INCREMENTAL:NO /DEBUG)
  else()
    add_compile_options(-fsanitize=address,fuzzer-no-link)
    add_link_options(-fsanitize=address)
  endif()
elseif(NOT PACKER_SANITIZER STREQUAL "none")
  message(FATAL_ERROR "Unknown PACKER_SANITIZER='${PACKER_SANITIZER}' (none|address|undefined|address_undefined|thread|fuzzer)")
endif()

if(PACKER_COVERAGE)
  if(NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    message(FATAL_ERROR "PACKER_COVERAGE requires clang/clang-cl (source-based coverage).")
  endif()
endif()
