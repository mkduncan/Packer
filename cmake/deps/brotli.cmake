packer_fetch(brotli)
set(B "${brotli_SOURCE_DIR}/c")
file(GLOB _brotli_src "${B}/common/*.c" "${B}/enc/*.c" "${B}/dec/*.c")
add_library(packer_brotli STATIC ${_brotli_src})
target_include_directories(packer_brotli SYSTEM PUBLIC "${B}/include")
# By default the encoder calls exit() when an allocation fails; with cleanup
# the call fails and frees what it allocated.
target_compile_definitions(packer_brotli PRIVATE BROTLI_ENCODER_CLEANUP_ON_OOM)
packer_third_party_target(packer_brotli)
