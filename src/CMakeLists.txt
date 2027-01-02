configure_file(core/build_info.hpp.in "${CMAKE_CURRENT_BINARY_DIR}/generated/core/build_info.hpp" @ONLY)
# Beside the executables (cmake/PackerNotices.cmake).
configure_file("${CMAKE_BINARY_DIR}/THIRD_PARTY_NOTICES.txt" "${CMAKE_CURRENT_BINARY_DIR}/THIRD_PARTY_NOTICES.txt" COPYONLY)

# The archival engine: one static library shared by the CLI and the GUI.
# It must never depend on the GUI framework.
add_library(packer_engine STATIC
  analysis/identify.cpp
  analysis/signatures.cpp
  archive/codec.cpp
  archive/crypto.cpp
  archive/graph.cpp
  archive/pipeline.cpp
  archive/reader.cpp
  archive/recovery.cpp
  archive/writer.cpp
  codecs/brotli.cpp
  codecs/bsc.cpp
  codecs/bzip2.cpp
  codecs/deflate.cpp
  codecs/deflate64.cpp
  codecs/lz4.cpp
  codecs/kanzi.cpp
  codecs/lzfse.cpp
  codecs/lzma.cpp
  codecs/lzma2.cpp
  codecs/ppmd.cpp
  codecs/snappy.cpp
  codecs/store.cpp
  codecs/zopfli.cpp
  codecs/zpaq.cpp
  codecs/filters.cpp
  codecs/zstd.cpp
  config/layout.cpp
  config/profile.cpp
  config/settings.cpp
  core/erasure_code.cpp
  core/error.cpp
  core/hash.cpp
  core/notices.cpp
  core/oom_inject.cpp
  core/system_info.cpp
  core/unicode.cpp
  core/version.cpp
  core/work_meter.cpp
  engine/content_map.cpp
  engine/content_settings.cpp
  engine/create.cpp
  engine/decompose.cpp
  engine/dedup.cpp
  engine/dictionary.cpp
  engine/extract.cpp
  engine/inspect.cpp
  engine/optimizer.cpp
  engine/policy.cpp
  engine/analyze.cpp
  engine/bench.cpp
  engine/decode_times.cpp
  engine/progress.cpp
  engine/report_json.cpp
  engine/repair.cpp
  engine/salvage.cpp
  engine/search_ahead.cpp
  engine/old_version.cpp
  engine/selection.cpp
  engine/selftest.cpp
  engine/update.cpp
  engine/verify.cpp
  filesystem/file.cpp
  filesystem/metadata.cpp
  filesystem/os.cpp
  filesystem/scan.cpp
  registry/method.cpp
  registry/registry.cpp
  transforms/deflate_rebuild.cpp
  transforms/jpeg_brunsli.cpp
  transforms/jpeg_jxl.cpp
  transforms/container_split.cpp
  transforms/bcj2.cpp
  transforms/png_unfilter.cpp
  transforms/png_reencode.cpp
  transforms/pixel_codecs.cpp
  transforms/reencode.cpp
  transforms/bzip2_rebuild.cpp
  transforms/pcm_file.cpp
  transforms/wav_flac.cpp
  transforms/wav_takx.cpp
  transforms/gif_rebuild.cpp
  transforms/base64_split.cpp
  transforms/column_split.cpp
  transforms/zstd_rebuild.cpp
  transforms/lz4_rebuild.cpp
  transforms/xz_rebuild.cpp
  transforms/brotli_rebuild.cpp
  transforms/snappy_rebuild.cpp
  transforms/lzma_rebuild.cpp
  transforms/image_filter.cpp
  transforms/webp_rebuild.cpp
  transforms/jxl_rebuild.cpp
)
target_include_directories(packer_engine PUBLIC
  "${CMAKE_CURRENT_SOURCE_DIR}" "${CMAKE_CURRENT_BINARY_DIR}/generated")
target_link_libraries(packer_engine PUBLIC packer::options PRIVATE packer_zstd packer_lz4 packer_libdeflate packer_snappy packer_brotli packer_lzma packer_bzip2 packer_libbsc packer_ppmd packer_lzma_filters packer_lzma_enc packer_libsodium packer_zlib packer_brunsli packer_zpaq packer_zopfli packer_lzfse packer_kanzi packer_flac packer_takx packer_charls packer_webp packer_jxl packer_blake3 packer_xxhash packer_json)

add_library(packer_cli_lib STATIC cli/cli.cpp cli/password.cpp)
target_link_libraries(packer_cli_lib PUBLIC packer_engine PRIVATE packer_json)

add_executable(packer_cli cli/main.cpp)
set_target_properties(packer_cli PROPERTIES OUTPUT_NAME "${PACKER_CLI_NAME}")
target_link_libraries(packer_cli PRIVATE packer_cli_lib)
packer_configure_executable(packer_cli)

# Coverage-instrumented fuzz builds only produce libFuzzer executables; other
# programs would need the sanitizer-coverage runtime that libFuzzer supplies.
if(PACKER_SANITIZER STREQUAL "fuzzer")
  set_target_properties(packer_cli PROPERTIES EXCLUDE_FROM_ALL ON)
endif()

# Desktop GUI model: pure C++ library (no SDL3/Dear ImGui) shared by packer-gui,
# GUI model unit tests, and the gui_files fuzz target.
add_library(packer_gui_model STATIC gui/model.cpp gui/i18n.cpp gui/diagnostic_log.cpp)
target_link_libraries(packer_gui_model PUBLIC packer_engine PRIVATE packer_json)

# Desktop GUI: rendering links SDL3 + Dear ImGui.
if(PACKER_BUILD_GUI)
  add_executable(packer_gui WIN32 gui/main.cpp gui/views.cpp gui/platform.cpp)
  set_target_properties(packer_gui PROPERTIES OUTPUT_NAME "${PACKER_GUI_NAME}")
  target_link_libraries(packer_gui PRIVATE packer_gui_model packer_imgui)
  packer_configure_executable(packer_gui)
  if(PACKER_SANITIZER STREQUAL "fuzzer")
    set_target_properties(packer_gui PROPERTIES EXCLUDE_FROM_ALL ON)
  endif()
endif()
