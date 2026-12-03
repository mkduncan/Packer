packer_fetch(zopfli)
# Zopfli's DEFLATE encoder only (no zopflipng, no gzip or zlib containers);
# its output is decoded by libdeflate like the deflate codec's.
set(ZO "${zopfli_SOURCE_DIR}/src/zopfli")
add_library(packer_zopfli STATIC "${ZO}/blocksplitter.c" "${ZO}/cache.c" "${ZO}/deflate.c" "${ZO}/hash.c"
  "${ZO}/katajainen.c" "${ZO}/lz77.c" "${ZO}/squeeze.c" "${ZO}/tree.c" "${ZO}/util.c")
target_include_directories(packer_zopfli PRIVATE "${ZO}")
packer_expose_headers(packer_zopfli "${ZO}" "zopfli" deflate.h lz77.h cache.h hash.h util.h zopfli.h)
packer_third_party_target(packer_zopfli)
