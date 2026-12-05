packer_fetch(skcms)
# skcms (BSD-3-Clause): ICC color-profile parser used by libjxl.
set(SK "${skcms_SOURCE_DIR}")
add_library(packer_skcms STATIC
  "${SK}/skcms.cc"
  "${SK}/src/skcms_TransformBaseline.cc")
target_include_directories(packer_skcms SYSTEM PUBLIC "${SK}")
target_compile_definitions(packer_skcms PRIVATE SKCMS_DISABLE_HSW SKCMS_DISABLE_SKX)
packer_third_party_target(packer_skcms)
