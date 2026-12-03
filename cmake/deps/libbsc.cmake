packer_fetch(libbsc)
# Built without OpenMP and CUDA: no runtime dependency, deterministic output.
set(BS "${libbsc_SOURCE_DIR}/libbsc")
add_library(packer_libbsc STATIC
  "${BS}/adler32/adler32.cpp" "${BS}/bwt/bwt.cpp" "${BS}/bwt/libsais/libsais.c"
  "${BS}/coder/coder.cpp" "${BS}/coder/qlfc/qlfc.cpp" "${BS}/coder/qlfc/qlfc_model.cpp"
  "${BS}/filters/detectors.cpp" "${BS}/filters/preprocessing.cpp" "${BS}/libbsc/libbsc.cpp"
  "${BS}/lzp/lzp.cpp" "${BS}/platform/platform.cpp" "${BS}/st/st.cpp")
target_include_directories(packer_libbsc PRIVATE "${BS}")
packer_expose_headers(packer_libbsc "${BS}" "libbsc" libbsc.h)
packer_third_party_target(packer_libbsc)
