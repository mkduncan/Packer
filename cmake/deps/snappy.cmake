packer_fetch(snappy)
set(S "${snappy_SOURCE_DIR}")
set(_gen "${CMAKE_BINARY_DIR}/_deps/snappy-gen")
# snappy-stubs-public.h.in takes the version from upstream's project() line.
file(STRINGS "${S}/CMakeLists.txt" _snappy_project REGEX "^project\\(Snappy VERSION ")
if(NOT _snappy_project MATCHES "VERSION ([0-9]+)\\.([0-9]+)\\.([0-9]+)")
  message(FATAL_ERROR "cannot read Snappy's version from ${S}/CMakeLists.txt")
endif()
file(READ "${S}/snappy-stubs-public.h.in" _stubs)
string(REPLACE "\${PROJECT_VERSION_MAJOR}" "${CMAKE_MATCH_1}" _stubs "${_stubs}")
string(REPLACE "\${PROJECT_VERSION_MINOR}" "${CMAKE_MATCH_2}" _stubs "${_stubs}")
string(REPLACE "\${PROJECT_VERSION_PATCH}" "${CMAKE_MATCH_3}" _stubs "${_stubs}")
string(REPLACE "\${HAVE_SYS_UIO_H_01}" "0" _stubs "${_stubs}")
file(WRITE "${_gen}/snappy-stubs-public.h" "${_stubs}")
file(WRITE "${_gen}/config.h" [=[
#pragma once
#define HAVE_BUILTIN_EXPECT 0
#define HAVE_BUILTIN_CTZ 0
#define HAVE_BUILTIN_PREFETCH 0
#define HAVE_FUNC_MMAP 0
#define HAVE_FUNC_SYSCONF 0
#define HAVE_LIBZ 0
#define HAVE_LIBLZO2 0
#define HAVE_LIBLZ4 0
#define HAVE_SYS_MMAN_H 0
#define HAVE_SYS_RESOURCE_H 0
#define HAVE_SYS_TIME_H 0
#define HAVE_SYS_UIO_H 0
#define HAVE_UNISTD_H 0
#define HAVE_WINDOWS_H 1
#define SNAPPY_HAVE_SSSE3 0
#define SNAPPY_HAVE_X86_CRC32 0
#define SNAPPY_HAVE_BMI2 0
#define SNAPPY_HAVE_NEON 0
#define SNAPPY_RVV_1 0
#define SNAPPY_RVV_0_7 0
#define SNAPPY_HAVE_NEON_CRC32 0
#define SNAPPY_IS_BIG_ENDIAN 0
]=])
add_library(packer_snappy STATIC "${S}/snappy.cc" "${S}/snappy-sinksource.cc" "${S}/snappy-stubs-internal.cc")
target_include_directories(packer_snappy PRIVATE "${S}" "${_gen}")
target_include_directories(packer_snappy SYSTEM PUBLIC "${_gen}")
packer_expose_headers(packer_snappy "${S}" "" snappy.h snappy-sinksource.h snappy-c.h)
target_compile_definitions(packer_snappy PRIVATE HAVE_CONFIG_H)
packer_third_party_target(packer_snappy)
