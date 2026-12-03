packer_fetch(libsodium)
# libsodium: every source of src/libsodium (the file list of its MSVC
# project) as one static library, with the version header that project
# uses in place of the one autotools generates; archive encryption (D-0067).
set(SO "${libsodium_SOURCE_DIR}/src/libsodium")
file(GLOB_RECURSE _sodium_sources "${SO}/*.c")
add_library(packer_libsodium STATIC ${_sodium_sources})
set(_sodium_gen "${CMAKE_BINARY_DIR}/_deps/include/packer_libsodium")
configure_file("${libsodium_SOURCE_DIR}/builds/msvc/version.h" "${_sodium_gen}/sodium/version.h" COPYONLY)
target_include_directories(packer_libsodium PRIVATE "${_sodium_gen}/sodium" "${SO}/include/sodium")
target_compile_definitions(packer_libsodium PUBLIC SODIUM_STATIC PRIVATE NATIVE_LITTLE_ENDIAN _CRT_SECURE_NO_WARNINGS)
if(MSVC)
  target_compile_definitions(packer_libsodium PRIVATE inline=__inline)
endif()
file(GLOB _sodium_headers RELATIVE "${SO}/include" "${SO}/include/sodium/*.h")
packer_expose_headers(packer_libsodium "${SO}/include" "" sodium.h ${_sodium_headers})
packer_third_party_target(packer_libsodium)
