packer_fetch(zpaq)
# NOJIT: ZPAQL runs in the portable interpreter, so decoding never executes
# generated machine code and is identical on every platform.
add_library(packer_zpaq STATIC "${zpaq_SOURCE_DIR}/libzpaq.cpp")
packer_expose_headers(packer_zpaq "${zpaq_SOURCE_DIR}" "" libzpaq.h)
target_compile_definitions(packer_zpaq PUBLIC NOJIT)
if(MSVC)
  target_compile_options(packer_zpaq PRIVATE /EHsc)
endif()
packer_third_party_target(packer_zpaq)
