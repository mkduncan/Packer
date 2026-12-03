packer_fetch(kanzi)
# Kanzi's library sources (no command-line application, tests, or C API).
# Its headers include each other by relative path, so they keep their layout
# under kanzi/.
set(KZ "${kanzi_SOURCE_DIR}/src")
file(GLOB_RECURSE _kanzi_src RELATIVE "${KZ}" "${KZ}/*.cpp")
list(FILTER _kanzi_src EXCLUDE REGEX "^(app|test|api|msvc)/")
list(TRANSFORM _kanzi_src PREPEND "${KZ}/")
add_library(packer_kanzi STATIC ${_kanzi_src})
target_include_directories(packer_kanzi PRIVATE "${KZ}")
file(GLOB_RECURSE _kanzi_hdr RELATIVE "${KZ}" "${KZ}/*.hpp")
list(FILTER _kanzi_hdr EXCLUDE REGEX "^(app|test|api|msvc)/")
packer_expose_headers(packer_kanzi "${KZ}" "kanzi" ${_kanzi_hdr})
packer_third_party_target(packer_kanzi)
