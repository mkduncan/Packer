packer_fetch(takx)
# TAK-X (MIT): the library with its C interface. The archive's other parts are
# not built; its TAK 2.3.3 compatibility code (src/tak_compat, LGPL-2.1-or-later)
# is not needed. The encoder's stream is the same on every platform, with every
# number of threads, and with or without SIMD (upstream checks this for each
# release); it needs floating point without contraction (PackerToolchain.cmake).
set(TX "${takx_SOURCE_DIR}/src/takx")
add_library(packer_takx STATIC
  "${TX}/takx_lpc.cpp" "${TX}/takx_nlms.cpp" "${TX}/takx_subframe.cpp" "${TX}/takx_decorrelate.cpp"
  "${TX}/takx_float.cpp" "${TX}/takx_predictor.cpp" "${TX}/takx_psycho.cpp" "${TX}/takx_codec.cpp"
  "${TX}/takx_encode.cpp" "${TX}/takx_decode.cpp" "${TX}/takx_c.cpp")
target_include_directories(packer_takx PRIVATE "${takx_SOURCE_DIR}/include")
target_compile_features(packer_takx PRIVATE cxx_std_20)
if(NOT WIN32)
  set(THREADS_PREFER_PTHREAD_FLAG ON)
  find_package(Threads REQUIRED)
  target_link_libraries(packer_takx PRIVATE Threads::Threads)
endif()
packer_expose_headers(packer_takx "${takx_SOURCE_DIR}/include/takx" "takx" takx.h)
packer_third_party_target(packer_takx)
