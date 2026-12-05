packer_fetch(libjxl)
# libjxl (BSD-3-Clause, ISO/IEC 18181): lossless JPEG transcoding, modular
# lossless pixel coding, and JPEG XL stream reconstruction.
set(JXL "${libjxl_SOURCE_DIR}")
include("${JXL}/lib/jxl_lists.cmake")

set(_jxl_all
  ${JPEGXL_INTERNAL_DEC_SOURCES}
  ${JPEGXL_INTERNAL_DEC_BOX_SOURCES}
  ${JPEGXL_INTERNAL_DEC_JPEG_SOURCES}
  ${JPEGXL_INTERNAL_ENC_SOURCES}
  ${JPEGXL_INTERNAL_CMS_SOURCES})
set(_jxl_cc "")
foreach(_f ${_jxl_all})
  if(_f MATCHES "\\.cc$")
    list(APPEND _jxl_cc "${JXL}/lib/${_f}")
  endif()
endforeach()
list(REMOVE_DUPLICATES _jxl_cc)

set(_jxl_gen "${CMAKE_BINARY_DIR}/_deps/include/packer_jxl")
set(JPEGXL_MAJOR_VERSION 0)
set(JPEGXL_MINOR_VERSION 13)
set(JPEGXL_PATCH_VERSION 0)
configure_file("${JXL}/lib/jxl/version.h.in" "${_jxl_gen}/include/jxl/version.h" @ONLY)

file(WRITE "${_jxl_gen}/include/jxl/jxl_export.h.in"
  "#ifndef JXL_EXPORT_H\n#define JXL_EXPORT_H\n#define JXL_EXPORT\n#define JXL_NO_EXPORT\n#define JXL_DEPRECATED\n#endif\n")
configure_file("${_jxl_gen}/include/jxl/jxl_export.h.in" "${_jxl_gen}/include/jxl/jxl_export.h" COPYONLY)

file(WRITE "${_jxl_gen}/include/jxl/jxl_cms_export.h.in"
  "#ifndef JXL_CMS_EXPORT_H\n#define JXL_CMS_EXPORT_H\n#define JXL_CMS_EXPORT\n#define JXL_CMS_NO_EXPORT\n#define JXL_CMS_DEPRECATED\n#endif\n")
configure_file("${_jxl_gen}/include/jxl/jxl_cms_export.h.in" "${_jxl_gen}/include/jxl/jxl_cms_export.h" COPYONLY)

file(WRITE "${_jxl_gen}/include/jxl/jxl_threads_export.h.in"
  "#ifndef JXL_THREADS_EXPORT_H\n#define JXL_THREADS_EXPORT_H\n#define JXL_THREADS_EXPORT\n#endif\n")
configure_file("${_jxl_gen}/include/jxl/jxl_threads_export.h.in" "${_jxl_gen}/include/jxl/jxl_threads_export.h" COPYONLY)

foreach(_h ${JPEGXL_INTERNAL_PUBLIC_HEADERS})
  get_filename_component(_hname "${_h}" NAME)
  configure_file("${JXL}/lib/${_h}" "${_jxl_gen}/include/jxl/${_hname}" COPYONLY)
endforeach()

add_library(packer_jxl STATIC ${_jxl_cc})
target_include_directories(packer_jxl SYSTEM PUBLIC "${_jxl_gen}/include")
target_include_directories(packer_jxl PRIVATE "${JXL}" "${JXL}/lib/include")
target_compile_definitions(packer_jxl
  PUBLIC JXL_STATIC_DEFINE JXL_CMS_STATIC_DEFINE
  PRIVATE
    JXL_INTERNAL_LIBRARY_BUILD
    JPEGXL_ENABLE_TRANSCODE_JPEG=1
    JPEGXL_ENABLE_BOXES=1
    JPEGXL_ENABLE_SKCMS=1)
target_link_libraries(packer_jxl PUBLIC packer_highway packer_skcms packer_brotli)
if(NOT WIN32)
  set(THREADS_PREFER_PTHREAD_FLAG ON)
  find_package(Threads REQUIRED)
  target_link_libraries(packer_jxl PRIVATE Threads::Threads m)
endif()
packer_third_party_target(packer_jxl)
