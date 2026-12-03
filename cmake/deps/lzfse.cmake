packer_fetch(lzfse)
# LZFSE and LZVN encoder and decoder (no command-line tool), plus a decode
# entry point that reports the end-of-stream status (lzfse_decode_exact.c).
set(LF "${lzfse_SOURCE_DIR}/src")
add_library(packer_lzfse STATIC "${LF}/lzfse_decode.c" "${LF}/lzfse_decode_base.c" "${LF}/lzfse_encode.c"
  "${LF}/lzfse_encode_base.c" "${LF}/lzfse_fse.c" "${LF}/lzvn_decode_base.c" "${LF}/lzvn_encode_base.c"
  "${CMAKE_CURRENT_LIST_DIR}/lzfse_decode_exact.c")
target_include_directories(packer_lzfse PRIVATE "${LF}")
# The decoders index matches as dst[i - D] with unsigned values that wrap
# around (cmake/ubsan-ignorelist.txt); MSVC does not optimize on pointer
# overflow, and this makes GCC and Clang wrap too.
if(NOT CMAKE_C_COMPILER_ID STREQUAL "MSVC")
  target_compile_options(packer_lzfse PRIVATE -fno-strict-overflow)
endif()
packer_expose_headers(packer_lzfse "${LF}" "lzfse" lzfse.h)
packer_third_party_target(packer_lzfse)
