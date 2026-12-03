packer_fetch(zlib)
# Reference zlib is the pinned encoder for DEFLATE reconstruction (Section 2.8).
# Z_PREFIX gives every symbol a z_ prefix so this copy cannot collide with any
# other DEFLATE implementation in the link (Section 4.9).
set(ZL "${zlib_SOURCE_DIR}")
add_library(packer_zlib STATIC
  "${ZL}/adler32.c" "${ZL}/compress.c" "${ZL}/crc32.c" "${ZL}/deflate.c" "${ZL}/infback.c"
  "${ZL}/inffast.c" "${ZL}/inflate.c" "${ZL}/inftrees.c" "${ZL}/trees.c" "${ZL}/uncompr.c" "${ZL}/zutil.c")
target_include_directories(packer_zlib PRIVATE "${ZL}")
packer_expose_headers(packer_zlib "${ZL}" "" zlib.h zconf.h)
target_compile_definitions(packer_zlib PUBLIC Z_PREFIX)
packer_third_party_target(packer_zlib)
