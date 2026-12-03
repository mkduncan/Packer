packer_fetch(libdeflate)
set(D "${libdeflate_SOURCE_DIR}")
file(GLOB _ld_src "${D}/lib/*.c" "${D}/lib/x86/*.c" "${D}/lib/arm/*.c")
add_library(packer_libdeflate STATIC ${_ld_src})
packer_expose_headers(packer_libdeflate "${D}" "" libdeflate.h)
target_compile_definitions(packer_libdeflate PUBLIC LIBDEFLATE_STATIC)
# Clang 22 removed the evex512 target feature, and Clang ignores a whole
# target attribute that names an unknown feature; libdeflate 1.24 appends
# ",evex512" unless __EVEX512__ is defined, so its AVX-512 functions would
# not compile (D-0052).
if(CMAKE_C_COMPILER_ID STREQUAL "Clang" AND CMAKE_C_COMPILER_VERSION VERSION_GREATER_EQUAL 22)
  target_compile_definitions(packer_libdeflate PRIVATE __EVEX512__)
endif()
packer_third_party_target(packer_libdeflate)
