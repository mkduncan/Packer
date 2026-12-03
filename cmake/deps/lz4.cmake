packer_fetch(lz4)
# Only lib/ (BSD-2-Clause) is compiled; programs/ is GPL and never linked.
set(L "${lz4_SOURCE_DIR}/lib")
add_library(packer_lz4 STATIC "${L}/lz4.c" "${L}/lz4hc.c")
packer_expose_headers(packer_lz4 "${L}" "" lz4.h lz4hc.h)
packer_third_party_target(packer_lz4)
