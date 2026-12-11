packer_fetch(zstd)
set(Z "${zstd_SOURCE_DIR}/lib")
# Upstream zstd 1.6.0 omits a NULL check after calloc() for segmentFreqs in
# ZDICT_trainFromBuffer_fastCover() (lib/dictBuilder/fastcover.c:604), causing
# a NULL-pointer dereference under tight OS memory caps. Patch the extracted
# build-tree copy idempotently so OOM returns ERROR(memory_allocation) instead.
set(_fc "${Z}/dictBuilder/fastcover.c")
file(READ "${_fc}" _fc_src)
set(_fc_bug "U16* segmentFreqs = (U16 *)calloc(((U64)1 << parameters.f), sizeof(U16));\n      const size_t tail =")
set(_fc_fix "U16* segmentFreqs = (U16 *)calloc(((U64)1 << parameters.f), sizeof(U16));\n      if (!segmentFreqs) { FASTCOVER_ctx_destroy(&ctx); return ERROR(memory_allocation); }\n      const size_t tail =")
string(FIND "${_fc_src}" "${_fc_fix}" _fc_already)
if(_fc_already EQUAL -1)
  string(FIND "${_fc_src}" "${_fc_bug}" _fc_found)
  if(_fc_found EQUAL -1)
    message(FATAL_ERROR "zstd.cmake: expected fastcover.c OOM patch site not found")
  endif()
  string(REPLACE "${_fc_bug}" "${_fc_fix}" _fc_src "${_fc_src}")
  file(WRITE "${_fc}" "${_fc_src}")
endif()
file(GLOB _zstd_src "${Z}/common/*.c" "${Z}/compress/*.c" "${Z}/decompress/*.c" "${Z}/dictBuilder/*.c")
add_library(packer_zstd STATIC ${_zstd_src})
packer_expose_headers(packer_zstd "${Z}" "" zstd.h zdict.h zstd_errors.h)
# Assembly fast paths are disabled so every compiler builds the same C decoder.
target_compile_definitions(packer_zstd
  PUBLIC ZSTD_STATIC_LINKING_ONLY ZDICT_STATIC_LINKING_ONLY
  PRIVATE ZSTD_MULTITHREAD ZSTD_DISABLE_ASM ZSTD_LEGACY_SUPPORT=0)
packer_third_party_target(packer_zstd)

# The zstd command-line program from the same pinned sources and options,
# built only on request as an external baseline for scripts/bench-baselines.py
# (build with `cmake --build --preset win-release --target packer_baseline_zstd`).
# It is not part of the default build, the tests, or the packages.
file(GLOB _zstd_cli "${zstd_SOURCE_DIR}/programs/*.c")
add_executable(packer_baseline_zstd EXCLUDE_FROM_ALL ${_zstd_cli})
target_link_libraries(packer_baseline_zstd PRIVATE packer_zstd)
target_compile_definitions(packer_baseline_zstd PRIVATE ZSTD_MULTITHREAD ZSTD_LEGACY_SUPPORT=0)
set_target_properties(packer_baseline_zstd PROPERTIES OUTPUT_NAME zstd RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/baselines")
packer_third_party_target(packer_baseline_zstd)
