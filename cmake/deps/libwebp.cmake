packer_fetch(libwebp)
# libwebp (BSD-3-Clause, RFC 9649): lossless VP8L pixel coding and bit-exact
# WebP stream reconstruction. Built with a fixed SSE2/portable DSP set so
# clang-cl, MSVC, and GCC produce identical VP8L bitstreams.
set(W "${libwebp_SOURCE_DIR}")
set(_webp_cfg "${CMAKE_BINARY_DIR}/_deps/include/packer_webp_cfg")
file(WRITE "${_webp_cfg}/src/webp/config.h.in"
  "#ifndef WEBP_CONFIG_H_\n"
  "#define WEBP_CONFIG_H_\n"
  "#if defined(__x86_64__) || defined(_M_X64)\n"
  "#define WEBP_HAVE_SSE2 1\n"
  "#endif\n"
  "#define WEBP_NEAR_LOSSLESS 1\n"
  "#define WEBP_USE_THREAD 1\n"
  "#endif\n")
configure_file("${_webp_cfg}/src/webp/config.h.in" "${_webp_cfg}/src/webp/config.h" COPYONLY)

file(GLOB _webp_src
  "${W}/sharpyuv/*.c"
  "${W}/src/dec/*.c"
  "${W}/src/demux/*.c"
  "${W}/src/dsp/*.c"
  "${W}/src/enc/*.c"
  "${W}/src/mux/*.c"
  "${W}/src/utils/*.c")
add_library(packer_webp STATIC ${_webp_src})
target_include_directories(packer_webp PRIVATE "${_webp_cfg}" "${W}" "${W}/src")
target_compile_definitions(packer_webp PRIVATE HAVE_CONFIG_H)
if(NOT WIN32)
  set(THREADS_PREFER_PTHREAD_FLAG ON)
  find_package(Threads REQUIRED)
  target_link_libraries(packer_webp PRIVATE Threads::Threads m)
endif()
packer_expose_headers(packer_webp "${W}/src/webp" "webp"
  decode.h demux.h encode.h format_constants.h mux.h mux_types.h types.h)
packer_third_party_target(packer_webp)
