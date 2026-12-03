packer_fetch(bzip2)
set(BZ "${bzip2_SOURCE_DIR}")
add_library(packer_bzip2 STATIC "${BZ}/blocksort.c" "${BZ}/huffman.c" "${BZ}/crctable.c"
  "${BZ}/randtable.c" "${BZ}/compress.c" "${BZ}/decompress.c" "${BZ}/bzlib.c")
target_include_directories(packer_bzip2 PRIVATE "${BZ}")
packer_expose_headers(packer_bzip2 "${BZ}" "" bzlib.h)
# BZ_NO_STDIO removes the FILE*-based API and the stderr diagnostics path.
target_compile_definitions(packer_bzip2 PUBLIC BZ_NO_STDIO)
packer_third_party_target(packer_bzip2)
