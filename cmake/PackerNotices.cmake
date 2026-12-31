# Third-party notices: the license text of every
# dependency the executables link, taken from the fetched (hash-verified)
# sources at configure time. Writes <build>/THIRD_PARTY_NOTICES.txt and the
# byte array that src/core/notices.cpp embeds, so the CLI (`packer notices`)
# and the GUI About view show the same text. A shipped dependency without
# license text stops the configuration.
include_guard(GLOBAL)

# License files relative to each source tree (the license that applies to
# the parts linked; see docs/dependency-audit.md).
set(_packer_license_zstd LICENSE)               # BSD-3-Clause (of BSD OR GPL-2.0)
set(_packer_license_lz4 lib/LICENSE)            # lib/ is BSD-2-Clause
set(_packer_license_brotli LICENSE)
set(_packer_license_xz COPYING.0BSD)            # liblzma
set(_packer_license_libdeflate COPYING)
set(_packer_license_zlib LICENSE)
set(_packer_license_snappy COPYING)
set(_packer_license_libbsc LICENSE)
set(_packer_license_bzip2 LICENSE)
set(_packer_license_zpaq COPYING)
set(_packer_license_brunsli LICENSE)
set(_packer_license_zopfli COPYING)
set(_packer_license_lzfse LICENSE)
set(_packer_license_kanzi LICENSE)
set(_packer_license_flac COPYING.Xiph)          # libFLAC (the tools are GPL)
set(_packer_license_takx LICENSE)               # MIT (LICENSE-LGPL-2.1 is for parts not built)
set(_packer_license_blake3 LICENSE_CC0)         # CC0-1.0 branch of CC0-1.0 OR Apache-2.0
set(_packer_license_xxhash LICENSE)
set(_packer_license_charls LICENSE.md)           # BSD-3-Clause
set(_packer_license_libwebp COPYING)             # BSD-3-Clause
set(_packer_license_highway LICENSE)             # Apache-2.0 OR BSD-3-Clause
set(_packer_license_skcms LICENSE)               # BSD-3-Clause
set(_packer_license_libjxl LICENSE)              # BSD-3-Clause
set(_packer_license_libsodium LICENSE)          # ISC
set(_packer_license_nlohmann_json LICENSE.MIT)
set(_packer_license_sdl3 LICENSE.txt)
set(_packer_license_imgui LICENSE.txt)
set(_packer_license_implot LICENSE)

function(packer_generate_notices)
  get_property(deps GLOBAL PROPERTY PACKER_DEPS)
  set(text "Third-party notices for ${PACKER_PRODUCT_NAME} ${PROJECT_VERSION}\n\n")
  string(APPEND text "The ${PACKER_PRODUCT_NAME} executables are statically linked with the libraries below. ")
  string(APPEND text "Each section names the library, its version, its license (SPDX), where it comes from, ")
  string(APPEND text "and what it is used for, followed by its license text.\n")
  set(listed "")
  foreach(name ${deps})
    get_property(dist GLOBAL PROPERTY PACKER_DEP_${name}_DIST)
    if(dist STREQUAL "test-only")
      continue()
    endif()
    string(TOLOWER "${name}" lc)
    set(src "${${lc}_SOURCE_DIR}")
    if(NOT src)
      continue() # not part of this build (e.g. the GUI libraries without the GUI)
    endif()
    get_property(ver GLOBAL PROPERTY PACKER_DEP_${name}_VERSION)
    get_property(spdx GLOBAL PROPERTY PACKER_DEP_${name}_SPDX)
    get_property(home GLOBAL PROPERTY PACKER_DEP_${name}_HOMEPAGE)
    get_property(purpose GLOBAL PROPERTY PACKER_DEP_${name}_PURPOSE)
    if(name STREQUAL "lzmasdk")
      file(READ "${src}/DOC/lzma-sdk.txt" doc)
      string(REGEX MATCH "LZMA SDK is written and placed in the public domain[^\n]*\n.*by any means\\." license "${doc}")
    elseif(DEFINED _packer_license_${name})
      if(NOT EXISTS "${src}/${_packer_license_${name}}")
        message(FATAL_ERROR "notices: ${name} has no ${_packer_license_${name}}")
      endif()
      file(READ "${src}/${_packer_license_${name}}" license)
    else()
      message(FATAL_ERROR "notices: no license file is mapped for ${name} (cmake/PackerNotices.cmake)")
    endif()
    string(STRIP "${license}" license)
    if(license STREQUAL "")
      message(FATAL_ERROR "notices: the license text of ${name} is empty")
    endif()
    string(REPLACE "\r\n" "\n" license "${license}")
    get_property(patches GLOBAL PROPERTY PACKER_DEP_PATCHES_${name})
    set(patch_block "")
    if(patches)
      string(APPEND patch_block "Local patches (applied at configure time):\n")
      foreach(patch_note IN LISTS patches)
        string(APPEND patch_block "  - ${patch_note}\n")
      endforeach()
    endif()
    string(APPEND text "\n==== ${name} ${ver} (${spdx}) ====\n${home}\nUsed for: ${purpose}\n${patch_block}\n${license}\n")
    list(APPEND listed ${name})
  endforeach()
  file(WRITE "${CMAKE_BINARY_DIR}/THIRD_PARTY_NOTICES.txt" "${text}")
  # Bytes, so the compiler's string-literal limits do not apply.
  file(READ "${CMAKE_BINARY_DIR}/THIRD_PARTY_NOTICES.txt" hex HEX)
  string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1," bytes "${hex}")
  string(REGEX REPLACE "(0x..,0x..,0x..,0x..,0x..,0x..,0x..,0x..,0x..,0x..,0x..,0x..,0x..,0x..,0x..,0x..,)" "\\1\n" bytes "${bytes}")
  file(WRITE "${CMAKE_BINARY_DIR}/src/generated/core/notices_data.inc.tmp" "${bytes}\n")
  file(COPY_FILE "${CMAKE_BINARY_DIR}/src/generated/core/notices_data.inc.tmp"
       "${CMAKE_BINARY_DIR}/src/generated/core/notices_data.inc" ONLY_IF_DIFFERENT)
  list(LENGTH listed n)
  message(STATUS "Third-party notices: ${n} libraries (${listed})")
endfunction()
