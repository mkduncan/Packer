packer_fetch(flac)
# libFLAC (BSD-3-Clause; not libFLAC++, the tools, or Ogg) with a fixed
# configuration header (flac/config.h) instead of upstream's checks. The
# encoder's stream must be the same on every platform (the wav-flac
# known-answer vector re-encodes it, D-0060): no assembly or intrinsics
# (FLAC__NO_ASM), floating point without contraction (PackerToolchain.cmake),
# and cosf and log from flac/portable_math.c instead of the C library.
set(FL "${flac_SOURCE_DIR}/src/libFLAC")
add_library(packer_flac STATIC
  "${FL}/bitmath.c" "${FL}/bitreader.c" "${FL}/bitwriter.c" "${FL}/cpu.c" "${FL}/crc.c" "${FL}/fixed.c"
  "${FL}/float.c" "${FL}/format.c" "${FL}/lpc.c" "${FL}/md5.c" "${FL}/memory.c" "${FL}/metadata_iterators.c"
  "${FL}/metadata_object.c" "${FL}/stream_decoder.c" "${FL}/stream_encoder.c" "${FL}/stream_encoder_framing.c"
  "${FL}/window.c" "${CMAKE_CURRENT_LIST_DIR}/flac/portable_math.c")
if(WIN32)
  target_sources(packer_flac PRIVATE "${flac_SOURCE_DIR}/src/share/win_utf8_io/win_utf8_io.c")
endif()
target_include_directories(packer_flac PRIVATE "${CMAKE_CURRENT_LIST_DIR}/flac" "${FL}/include"
  "${flac_SOURCE_DIR}/include")
target_compile_definitions(packer_flac PRIVATE HAVE_CONFIG_H FLAC__NO_ASM PUBLIC FLAC__NO_DLL)
if(MSVC)
  target_compile_options(packer_flac PRIVATE "/FI${CMAKE_CURRENT_LIST_DIR}/flac/portable_math.h")
else()
  target_compile_options(packer_flac PRIVATE "SHELL:-include ${CMAKE_CURRENT_LIST_DIR}/flac/portable_math.h")
endif()
packer_expose_headers(packer_flac "${flac_SOURCE_DIR}/include/FLAC" "FLAC" all.h assert.h callback.h export.h
  format.h metadata.h ordinals.h stream_decoder.h stream_encoder.h)
packer_third_party_target(packer_flac)
