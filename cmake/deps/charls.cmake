packer_fetch(charls)
# CharLS (BSD-3-Clause): the library sources only, static; JPEG-LS coding
# of PNG pixels in png-unfilter (D-0068).
set(CS "${charls_SOURCE_DIR}")
file(GLOB _charls_sources "${CS}/src/*.cpp")
add_library(packer_charls STATIC ${_charls_sources})
target_include_directories(packer_charls PRIVATE "${CS}/include")
target_compile_definitions(packer_charls PUBLIC CHARLS_STATIC PRIVATE CHARLS_LIBRARY_BUILD)
packer_expose_headers(packer_charls "${CS}/include/charls" "charls" annotations.h api_abi.h charls.h
  charls_jpegls_decoder.h charls_jpegls_encoder.h jpegls_error.h public_types.h validate_spiff_header.h version.h)
packer_third_party_target(packer_charls)
