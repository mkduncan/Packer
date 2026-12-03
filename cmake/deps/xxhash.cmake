packer_fetch(xxhash)
# Header-only use (XXH_INLINE_ALL in first-party code): no exported symbols.
add_library(packer_xxhash INTERFACE)
packer_expose_headers(packer_xxhash "${xxhash_SOURCE_DIR}" "" xxhash.h)
