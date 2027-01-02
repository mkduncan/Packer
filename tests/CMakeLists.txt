include(GoogleTest)

# Tier labels: fast = every change, full = before phase
# completion, extended = fuzzing/stress/large corpora.
function(packer_add_test_executable name tier)
  add_executable(${name} ${ARGN})
  target_link_libraries(${name} PRIVATE packer_engine packer_gtest_main)
  target_compile_definitions(${name} PRIVATE PACKER_TEST_SOURCE_DIR="${PROJECT_SOURCE_DIR}")
  gtest_discover_tests(${name}
    DISCOVERY_MODE PRE_TEST
    PROPERTIES LABELS "${tier}"
    TEST_PREFIX "${tier}.")
endfunction()

packer_add_test_executable(packer_unit_tests fast
  unit/test_analysis.cpp
  unit/test_signatures.cpp
  unit/test_archive.cpp
  unit/test_codecs.cpp
  unit/test_config.cpp
  unit/test_crypto.cpp
  unit/test_encrypted_archive.cpp
  unit/test_engine.cpp
  unit/test_salvage.cpp
  unit/test_erasure_code.cpp
  unit/test_recovery.cpp
  unit/test_update.cpp
  unit/test_faults.cpp
  unit/test_filters.cpp
  unit/test_decomposition.cpp
  unit/test_dedup.cpp
  unit/test_dictionary.cpp
  unit/test_delta.cpp
  unit/test_deflate_rebuild.cpp
  unit/test_deflate64.cpp
  unit/test_zopfli_lzfse.cpp
  unit/test_kanzi.cpp
  unit/test_jpeg_brunsli.cpp
  unit/test_bcj2.cpp
  unit/test_png_unfilter.cpp
  unit/test_png_reencode.cpp
  unit/test_content_fidelity.cpp
  unit/test_bzip2_rebuild.cpp
  unit/test_stream_rebuilders.cpp
  unit/test_webp_jxl.cpp
  unit/test_wav_flac.cpp
  unit/test_wav_takx.cpp
  unit/test_gif_rebuild.cpp
  unit/test_base64_split.cpp
  unit/test_column_split.cpp
  unit/test_content_settings.cpp
  unit/test_transform_guard.cpp
  unit/test_bombs.cpp
  unit/test_core.cpp
  unit/test_format.cpp
  unit/test_graph.cpp
  unit/test_memory_fit.cpp
  unit/test_oom_policy.cpp
  unit/test_optimizer.cpp
  unit/test_selection.cpp
  unit/test_delete.cpp
  unit/test_old_versions.cpp
  unit/test_work_meter.cpp
  unit/test_analyze.cpp
  unit/test_bench.cpp
  unit/test_selftest.cpp
  unit/test_registry.cpp
  unit/test_version.cpp
  unit/test_conformance_format.cpp
  unit/test_conformance_transforms.cpp
  unit/test_conformance_engine.cpp
)
# Format samples shared with the identification fuzz seeds.
target_include_directories(packer_unit_tests PRIVATE "${PROJECT_SOURCE_DIR}/fuzz")
# test_filters: xz's independent BCJ converters, and a real x64 executable.
target_link_libraries(packer_unit_tests PRIVATE packer_lzma)
# test_deflate_rebuild: zlib's checksums to build realistic gzip/ZIP/PNG files.
target_link_libraries(packer_unit_tests PRIVATE packer_zlib)
# test_deflate64: zlib's contributed Deflate64 decoder (infback9, test only) as an
# independent reader of the native codec's output.
if(NOT TARGET packer_test_infback9)
  add_library(packer_test_infback9 STATIC "${zlib_SOURCE_DIR}/contrib/infback9/infback9.c"
    "${zlib_SOURCE_DIR}/contrib/infback9/inftree9.c")
  target_include_directories(packer_test_infback9 PRIVATE "${zlib_SOURCE_DIR}")
  packer_expose_headers(packer_test_infback9 "${zlib_SOURCE_DIR}/contrib/infback9" "" infback9.h)
  target_link_libraries(packer_test_infback9 PUBLIC packer_zlib)
  packer_third_party_target(packer_test_infback9)
endif()
target_link_libraries(packer_unit_tests PRIVATE packer_test_infback9)
# test_bzip2_rebuild: a flushed stream libbzip2 does not write on its own.
target_link_libraries(packer_unit_tests PRIVATE packer_bzip2)
# test_png_unfilter: JPEG-LS streams written through CharLS's own interface,
# independently of the transform.
target_link_libraries(packer_unit_tests PRIVATE packer_charls)
# test_bombs: DEFLATE streams from libdeflate, which zlib does not reproduce.
target_link_libraries(packer_unit_tests PRIVATE packer_libdeflate)
# test_stream_rebuilders: custom-window Zstandard frames for content-fidelity tests.
target_link_libraries(packer_unit_tests PRIVATE packer_zstd)
# test_wav_flac: libFLAC decodes the stored stream independently of the transform.
target_link_libraries(packer_unit_tests PRIVATE packer_flac)
# test_wav_takx: TAK-X decodes the stored stream independently of the transform.
target_link_libraries(packer_unit_tests PRIVATE packer_takx)
# test_codecs: Brotli's encoder with a failing allocator.
target_link_libraries(packer_unit_tests PRIVATE packer_brotli)
# test_stream_rebuilders: Snappy raw block encoding for custom-flush framed tests.
target_link_libraries(packer_unit_tests PRIVATE packer_snappy)
# test_webp_jxl: direct libwebp and libjxl encoders/decoders for custom non-preset streams.
target_link_libraries(packer_unit_tests PRIVATE packer_webp packer_jxl)
# test_bench: parses the JSON report.
target_link_libraries(packer_unit_tests PRIVATE packer_json)
# test_oom_policy: exercises CLI exit codes and Zopfli's OOM test hook.
target_link_libraries(packer_unit_tests PRIVATE packer_cli_lib packer_zopfli)
target_compile_definitions(packer_unit_tests PRIVATE PACKER_TEST_EXE="$<TARGET_FILE:packer_cli>")
add_dependencies(packer_unit_tests packer_cli)

# ---- Dependency static-link feasibility probe (Phase 1 evidence) ------------
add_executable(packer_dep_link_probe tools/dep_link_probe.cpp)
target_link_libraries(packer_dep_link_probe PRIVATE packer::options packer_zstd packer_lz4 packer_brotli
  packer_lzma packer_libdeflate packer_zlib packer_snappy packer_libbsc packer_bzip2 packer_ppmd packer_zpaq
  packer_blake3 packer_xxhash packer_json packer_brunsli packer_zopfli packer_lzfse packer_kanzi packer_flac packer_takx
  packer_libsodium packer_charls packer_webp packer_jxl)
add_test(NAME full.Deps.StaticLinkProbe COMMAND packer_dep_link_probe)
set_tests_properties(full.Deps.StaticLinkProbe PROPERTIES LABELS full)

# ---- Static-link verification ---------------------------------
if(WIN32 AND MSVC)
  find_program(PACKER_PWSH NAMES pwsh powershell REQUIRED)
  # The verifier must reject an artifact that imports the DLL CRT.
  add_executable(packer_dynamic_crt_probe tools/dynamic_crt_probe.cpp)
  set_target_properties(packer_dynamic_crt_probe PROPERTIES
    MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>DLL")
  add_test(NAME full.StaticLink.VerifierRejectsDynamicCrt
    COMMAND ${PACKER_PWSH} -NoProfile -File "${PROJECT_SOURCE_DIR}/scripts/verify-static.ps1"
            -BuildDir "${CMAKE_BINARY_DIR}" -Artifacts "$<TARGET_FILE:packer_dynamic_crt_probe>"
            -Report "${CMAKE_BINARY_DIR}/static-link-negative-report.txt")
  set_tests_properties(full.StaticLink.VerifierRejectsDynamicCrt PROPERTIES LABELS full WILL_FAIL TRUE)
  # Every shipped executable must pass.
  set(_artifacts "$<TARGET_FILE:packer_cli>" "$<TARGET_FILE:packer_dep_link_probe>")
  if(TARGET packer_gui)
    list(APPEND _artifacts "$<TARGET_FILE:packer_gui>")
  endif()
  # MSVC's AddressSanitizer runtime exists only as a DLL; a sanitizer build
  # names it, and every other import is still checked.
  set(_sanitizer_runtime)
  if(PACKER_SANITIZER STREQUAL "address")
    set(_sanitizer_runtime -SanitizerRuntime "clang_rt.asan_dynamic-x86_64.dll")
  endif()
  add_test(NAME full.StaticLink.ReleaseArtifactsPassAllowlist
    COMMAND ${PACKER_PWSH} -NoProfile -File "${PROJECT_SOURCE_DIR}/scripts/verify-static.ps1"
            -BuildDir "${CMAKE_BINARY_DIR}" -Artifacts "${_artifacts}" ${_sanitizer_runtime})
  set_tests_properties(full.StaticLink.ReleaseArtifactsPassAllowlist PROPERTIES LABELS full)
  # Exploit mitigations and no networking imports.
  set(_shipped "$<TARGET_FILE:packer_cli>")
  if(TARGET packer_gui)
    list(APPEND _shipped "$<TARGET_FILE:packer_gui>")
  endif()
  add_test(NAME full.Security.ReleaseArtifactsAreHardenedAndOffline
    COMMAND ${PACKER_PWSH} -NoProfile -File "${PROJECT_SOURCE_DIR}/scripts/verify-hardening.ps1"
            -Artifacts "${_shipped}" -Report "${CMAKE_BINARY_DIR}/hardening-report.txt")
  set_tests_properties(full.Security.ReleaseArtifactsAreHardenedAndOffline PROPERTIES LABELS full)
  # The portable release package: complete, reproducible, with
  # the SPDX SBOM. Release builds without instrumentation only.
  if(TARGET packer_gui AND CMAKE_BUILD_TYPE STREQUAL "Release" AND PACKER_SANITIZER STREQUAL "none" AND NOT PACKER_COVERAGE)
    add_test(NAME full.Package.PortablePackageIsCompleteAndReproducible
      COMMAND ${CMAKE_COMMAND} -DBUILD_DIR=${CMAKE_BINARY_DIR} -DSOURCE_DIR=${PROJECT_SOURCE_DIR}
              -DWORK=${CMAKE_BINARY_DIR}/package-test -P "${CMAKE_CURRENT_SOURCE_DIR}/cli/package.cmake")
    set_tests_properties(full.Package.PortablePackageIsCompleteAndReproducible PROPERTIES LABELS full)
  endif()
  # The verifier must report an executable linked without the project's
  # options (no Control Flow Guard) and one that imports a networking library.
  add_test(NAME full.Security.VerifierRejectsUnhardenedExecutable
    COMMAND ${PACKER_PWSH} -NoProfile -File "${PROJECT_SOURCE_DIR}/scripts/verify-hardening.ps1"
            -Artifacts "$<TARGET_FILE:packer_dynamic_crt_probe>")
  set_tests_properties(full.Security.VerifierRejectsUnhardenedExecutable PROPERTIES LABELS full
    PASS_REGULAR_EXPRESSION "Control Flow Guard +MISSING")
  add_executable(packer_network_probe tools/network_probe.cpp)
  target_link_libraries(packer_network_probe PRIVATE packer::options ws2_32)
  add_test(NAME full.Security.VerifierRejectsNetworkingImports
    COMMAND ${PACKER_PWSH} -NoProfile -File "${PROJECT_SOURCE_DIR}/scripts/verify-hardening.ps1"
            -Artifacts "$<TARGET_FILE:packer_network_probe>")
  set_tests_properties(full.Security.VerifierRejectsNetworkingImports PROPERTIES LABELS full
    PASS_REGULAR_EXPRESSION "networking imports +ws2_32.dll")
endif()

# ---- Single-copy dependency check -----------------------------
if(WIN32 AND MSVC)
  find_program(PACKER_LLVM_NM NAMES llvm-nm HINTS "$ENV{VCINSTALLDIR}/Tools/Llvm/x64/bin")
  if(PACKER_LLVM_NM)
    set(_libs packer_engine packer_zstd packer_lz4 packer_brotli liblzma packer_libdeflate packer_zlib
              packer_snappy packer_libbsc packer_bzip2 packer_ppmd packer_lzma_filters packer_lzma_enc packer_zpaq
              packer_blake3 packer_brunsli packer_zopfli packer_lzfse packer_kanzi packer_flac packer_takx packer_libsodium
              packer_charls packer_webp packer_highway packer_skcms packer_jxl)
    if(TARGET packer_imgui)
      list(APPEND _libs packer_imgui SDL3-static)
    endif()
    set(_files "")
    foreach(l ${_libs})
      list(APPEND _files "$<TARGET_FILE:${l}>")
    endforeach()
    add_test(NAME full.StaticLink.NoDuplicateSymbols
      COMMAND ${PACKER_PWSH} -NoProfile -File "${PROJECT_SOURCE_DIR}/scripts/check-duplicate-symbols.ps1"
              -Libraries "${_files}" -Nm "${PACKER_LLVM_NM}")
    set_tests_properties(full.StaticLink.NoDuplicateSymbols PROPERTIES LABELS full)
    add_library(packer_dupsym_a STATIC tools/dupsym_a.c)
    add_library(packer_dupsym_b STATIC tools/dupsym_b.c)
    add_test(NAME full.StaticLink.DuplicateCheckDetectsCollision
      COMMAND ${PACKER_PWSH} -NoProfile -File "${PROJECT_SOURCE_DIR}/scripts/check-duplicate-symbols.ps1"
              -Libraries "$<TARGET_FILE:packer_dupsym_a>;$<TARGET_FILE:packer_dupsym_b>" -Nm "${PACKER_LLVM_NM}")
    set_tests_properties(full.StaticLink.DuplicateCheckDetectsCollision PROPERTIES LABELS full WILL_FAIL TRUE)
  else()
    message(WARNING "llvm-nm not found: duplicate-symbol checks are not registered")
  endif()
endif()

# ---- CLI behavior: commands, JSON output, stable exit codes ----
function(packer_cli_test name code)
  cmake_parse_arguments(T "" "REGEX;REJECT;FIXTURE" "ARGS" ${ARGN})
  set(defs -DEXPECT_CODE=${code})
  if(T_REGEX)
    list(APPEND defs "-DEXPECT_REGEX=${T_REGEX}")
  endif()
  if(T_REJECT)
    list(APPEND defs "-DREJECT_REGEX=${T_REJECT}")
  endif()
  string(REPLACE ";" "@@" cmd "$<TARGET_FILE:packer_cli>;${T_ARGS}")
  add_test(NAME full.Cli.${name}
    COMMAND ${CMAKE_COMMAND} "-DCMD=${cmd}" ${defs} -P "${CMAKE_CURRENT_SOURCE_DIR}/cli/run_expect.cmake")
  set_tests_properties(full.Cli.${name} PROPERTIES LABELS full)
  if(T_FIXTURE)
    set_tests_properties(full.Cli.${name} PROPERTIES FIXTURES_REQUIRED ${T_FIXTURE})
  endif()
endfunction()

set(_cfg "${CMAKE_CURRENT_BINARY_DIR}/cli-config")
string(REPLACE "." "\\." _ver_re "${PROJECT_VERSION}")
packer_cli_test(Version 0 ARGS version REGEX "Packer ${_ver_re}")
packer_cli_test(VersionShortFlag 0 ARGS -V REGEX "Packer ${_ver_re}")
packer_cli_test(NoticesListLicenses 0 ARGS notices
  REGEX "==== zstd 1.6.0 .BSD-3-Clause. ====.*Redistribution and use.*==== libbsc .*Apache License.*==== lzmasdk .*public domain"
  REJECT "googletest")
packer_cli_test(VersionJson 0 ARGS version --json REGEX "\"license\": \"MIT\".*\"cxx_standard\"|\"cxx_standard\".*\"license\": \"MIT\"")
packer_cli_test(SubcommandHelp 0 ARGS create --help REGEX "usage: packer create.*--deterministic.*Common options:" REJECT "extract <archive>")
packer_cli_test(HelpTopic 0 ARGS help extract REGEX "usage: packer extract.*--existing.*Common options:" REJECT "create <archive>")
packer_cli_test(HelpWithoutCommandIsUsage 2 REGEX "Exit codes")
packer_cli_test(UnknownCommand 2 ARGS frobnicate REGEX "unknown command")
packer_cli_test(UnknownOption 2 ARGS codecs --nope REGEX "unknown option")
packer_cli_test(CapabilitiesJson 0 ARGS capabilities REGEX "\"archive_format\": \"1\\.2\".*\"archive_writer\".*\"store\"")
packer_cli_test(CodecsListsStore 0 ARGS codecs REGEX "store")
packer_cli_test(TransformsReportUnavailable 0 ARGS transforms --json REGEX "not_compiled")
packer_cli_test(ProfilesList 0 ARGS profiles list --config-dir ${_cfg} REGEX "Archive Preservation")
packer_cli_test(ProfilesValidateBuiltin 0 ARGS profiles validate balanced --config-dir ${_cfg} REGEX "valid")
packer_cli_test(ProfilesValidateInvalid 2
  ARGS profiles validate "${CMAKE_CURRENT_SOURCE_DIR}/data/profiles/invalid.json" --json
  REGEX "no-such-codec.*hard_time_limit|hard_time_limit.*no-such-codec")
packer_cli_test(ProfilesRejectNewerSchema 2
  ARGS profiles validate "${CMAKE_CURRENT_SOURCE_DIR}/data/profiles/newer.json" REGEX "newer")
packer_cli_test(ProfilesDiffBuiltins 0 ARGS profiles diff quick maximum --config-dir ${_cfg}
  REGEX "optimization\\.objective.*[0-9]+ differences")
add_test(NAME full.Cli.ProfilesManageCycle
  COMMAND ${CMAKE_COMMAND} "-DPACKER=$<TARGET_FILE:packer_cli>" "-DWORK=${CMAKE_CURRENT_BINARY_DIR}/profile-cycle"
          -P "${CMAKE_CURRENT_SOURCE_DIR}/cli/profile_cycle.cmake")
set_tests_properties(full.Cli.ProfilesManageCycle PROPERTIES LABELS full)
add_test(NAME fast.Cli.JsonReportsCanLeaveOutNames
  COMMAND ${CMAKE_COMMAND} "-DPACKER=$<TARGET_FILE:packer_cli>" "-DTOOL=$<TARGET_FILE:packer_testtool>"
          "-DWORK=${CMAKE_CURRENT_BINARY_DIR}/no-names" -P "${CMAKE_CURRENT_SOURCE_DIR}/cli/no_names.cmake")
set_tests_properties(fast.Cli.JsonReportsCanLeaveOutNames PROPERTIES LABELS fast)
add_test(NAME full.Cli.EncryptedArchivesTakeThePasswordFromStdinOrTheConsole
  COMMAND ${CMAKE_COMMAND} "-DPACKER=$<TARGET_FILE:packer_cli>" "-DTOOL=$<TARGET_FILE:packer_testtool>"
          "-DWORK=${CMAKE_CURRENT_BINARY_DIR}/encryption" -P "${CMAKE_CURRENT_SOURCE_DIR}/cli/encryption.cmake")
set_tests_properties(full.Cli.EncryptedArchivesTakeThePasswordFromStdinOrTheConsole PROPERTIES LABELS full)
add_test(NAME full.Cli.InterruptCancelsAndLeavesNoTemporaryFiles
  COMMAND ${CMAKE_COMMAND} "-DPACKER=$<TARGET_FILE:packer_cli>" "-DTOOL=$<TARGET_FILE:packer_testtool>"
          "-DWORK=${CMAKE_CURRENT_BINARY_DIR}/interrupt" -P "${CMAKE_CURRENT_SOURCE_DIR}/cli/interrupt.cmake")
set_tests_properties(full.Cli.InterruptCancelsAndLeavesNoTemporaryFiles PROPERTIES LABELS full RUN_SERIAL TRUE)
add_test(NAME full.Cli.InterruptSelftestExits5AndLeavesNoTempFiles
  COMMAND ${CMAKE_COMMAND} "-DPACKER=$<TARGET_FILE:packer_cli>" "-DTOOL=$<TARGET_FILE:packer_testtool>"
          "-DWORK=${CMAKE_CURRENT_BINARY_DIR}/interrupt-selftest" -P "${CMAKE_CURRENT_SOURCE_DIR}/cli/interrupt_selftest.cmake")
set_tests_properties(full.Cli.InterruptSelftestExits5AndLeavesNoTempFiles PROPERTIES LABELS full RUN_SERIAL TRUE)
add_test(NAME full.Cli.CreateTextReportsDictionaryAndDeltaNotes
  COMMAND ${CMAKE_COMMAND} "-DPACKER=$<TARGET_FILE:packer_cli>" "-DTOOL=$<TARGET_FILE:packer_testtool>"
          "-DWORK=${CMAKE_CURRENT_BINARY_DIR}/dict-delta-notes" -P "${CMAKE_CURRENT_SOURCE_DIR}/cli/create_dict_delta_notes.cmake")
set_tests_properties(full.Cli.CreateTextReportsDictionaryAndDeltaNotes PROPERTIES LABELS full)
add_test(NAME full.Cli.AcceptanceMetadataRedactionPasswordAndPolicies
  COMMAND ${CMAKE_COMMAND} "-DPACKER=$<TARGET_FILE:packer_cli>" "-DTOOL=$<TARGET_FILE:packer_testtool>"
          "-DWORK=${CMAKE_CURRENT_BINARY_DIR}/cli-acceptance" -P "${CMAKE_CURRENT_SOURCE_DIR}/cli/cli_acceptance.cmake")
set_tests_properties(full.Cli.AcceptanceMetadataRedactionPasswordAndPolicies PROPERTIES LABELS full)
set(_min_cap_mib 12)
if(WIN32)
  set(_dict_cap_mib 72)
  set(_zopfli_cap_mib 28)
else()
  # testtool memcap offsets POSIX RLIMIT_AS by img + 24 MiB (~12-22 MiB
  # above mib depending on static vs dynamic linking).
  set(_dict_cap_mib 56)
  set(_zopfli_cap_mib 8)
endif()
if(PACKER_SANITIZER STREQUAL "undefined")
  # UBSan check-location tables add ~4.6 MiB of writable .data pages at image load.
  set(_min_cap_mib 18)
  if(WIN32)
    set(_dict_cap_mib 84)
    set(_zopfli_cap_mib 34)
  else()
    set(_dict_cap_mib 62)
    set(_zopfli_cap_mib 14)
  endif()
elseif(PACKER_COVERAGE)
  # LLVM coverage counters and Debug CRT raise dict-ctrl's floor from 32 MiB
  # on win-release to 48 MiB and shift the COVER OOM window upward.
  set(_dict_cap_mib 84)
  set(_zopfli_cap_mib 34)
endif()
add_test(NAME full.Cli.MemoryCapEndsWithADocumentedExitCode
  COMMAND ${CMAKE_COMMAND} "-DPACKER=$<TARGET_FILE:packer_cli>" "-DTOOL=$<TARGET_FILE:packer_testtool>"
          "-DMIN_CAP_MIB=${_min_cap_mib}" "-DWORK=${CMAKE_CURRENT_BINARY_DIR}/memory-cap"
          -P "${CMAKE_CURRENT_SOURCE_DIR}/cli/memory_cap.cmake")
set_tests_properties(full.Cli.MemoryCapEndsWithADocumentedExitCode PROPERTIES LABELS full RUN_SERIAL TRUE SKIP_REGULAR_EXPRESSION "PACKER_TEST_SKIP:")
if(PACKER_SANITIZER MATCHES "address|thread")
  # AddressSanitizer and ThreadSanitizer shadow memory and quarantine do not fit
  # the caps, and their own out-of-memory exit (1) cannot be told from Packer's;
  # the test runs in every other configuration.
  set_tests_properties(full.Cli.MemoryCapEndsWithADocumentedExitCode PROPERTIES DISABLED TRUE)
endif()
add_test(NAME full.Cli.MemoryCapDictExit5AndZopfliExit1
  COMMAND ${CMAKE_COMMAND} "-DPACKER=$<TARGET_FILE:packer_cli>" "-DTOOL=$<TARGET_FILE:packer_testtool>"
          "-DDICT_CAP_MIB=${_dict_cap_mib}" "-DZOPFLI_CAP_MIB=${_zopfli_cap_mib}"
          "-DWORK=${CMAKE_CURRENT_BINARY_DIR}/memory-cap-oom-exact"
          -P "${CMAKE_CURRENT_SOURCE_DIR}/cli/memory_cap_oom_exact.cmake")
set_tests_properties(full.Cli.MemoryCapDictExit5AndZopfliExit1 PROPERTIES LABELS full RUN_SERIAL TRUE TIMEOUT 300 SKIP_REGULAR_EXPRESSION "PACKER_TEST_SKIP:")
if(PACKER_SANITIZER MATCHES "address|thread")
  # AddressSanitizer and ThreadSanitizer shadow memory and quarantine do not fit
  # the caps, and their own out-of-memory exit (1) cannot be told from Packer's;
  # the test runs in every other configuration.
  set_tests_properties(full.Cli.MemoryCapDictExit5AndZopfliExit1 PROPERTIES DISABLED TRUE)
endif()
add_test(NAME full.Cli.MemoryCapNestedTasksDoNotHang
  COMMAND ${CMAKE_COMMAND} "-DPACKER=$<TARGET_FILE:packer_cli>" "-DTOOL=$<TARGET_FILE:packer_testtool>"
          "-DWORK=${CMAKE_CURRENT_BINARY_DIR}/memory-cap-nested"
          -P "${CMAKE_CURRENT_SOURCE_DIR}/cli/memory_cap_nested.cmake")
set_tests_properties(full.Cli.MemoryCapNestedTasksDoNotHang PROPERTIES LABELS full RUN_SERIAL TRUE TIMEOUT 300 SKIP_REGULAR_EXPRESSION "PACKER_TEST_SKIP:")
if(PACKER_SANITIZER MATCHES "address|thread")
  # AddressSanitizer and ThreadSanitizer shadow memory and quarantine do not fit
  # the caps, and their own out-of-memory exit (1) cannot be told from Packer's;
  # the test runs in every other configuration.
  set_tests_properties(full.Cli.MemoryCapNestedTasksDoNotHang PROPERTIES DISABLED TRUE)
endif()
# 0.3.0's reader needs 277 MiB for it on Windows; one that keeps the block of
# every part needs 658 MiB.
add_test(NAME full.Cli.MemoryCapSmallPartsLetTheirBlocksGo
  COMMAND ${CMAKE_COMMAND} "-DPACKER=$<TARGET_FILE:packer_cli>" "-DTOOL=$<TARGET_FILE:packer_testtool>"
          "-DCAP_MIB=320" "-DWORK=${CMAKE_CURRENT_BINARY_DIR}/memory-cap-scattered"
          -P "${CMAKE_CURRENT_SOURCE_DIR}/cli/memory_cap_scattered.cmake")
set_tests_properties(full.Cli.MemoryCapSmallPartsLetTheirBlocksGo PROPERTIES LABELS full RUN_SERIAL TRUE TIMEOUT 300 SKIP_REGULAR_EXPRESSION "PACKER_TEST_SKIP:")
if(PACKER_SANITIZER MATCHES "address|thread")
  # As above: shadow memory does not fit the limit.
  set_tests_properties(full.Cli.MemoryCapSmallPartsLetTheirBlocksGo PROPERTIES DISABLED TRUE)
endif()
add_test(NAME fast.Compat.ReferenceArchivesRestoreBitExactly
  COMMAND ${CMAKE_COMMAND} "-DPACKER=$<TARGET_FILE:packer_cli>" "-DTOOL=$<TARGET_FILE:packer_testtool>"
          "-DREF=${PROJECT_SOURCE_DIR}/tests/reference-archives" "-DWORK=${CMAKE_CURRENT_BINARY_DIR}/reference-archives"
          -P "${CMAKE_CURRENT_SOURCE_DIR}/cli/reference_archives.cmake")
set_tests_properties(fast.Compat.ReferenceArchivesRestoreBitExactly PROPERTIES LABELS fast COST 300)
add_test(NAME full.Cli.KilledRunsLeaveNoIncompleteOutput
  COMMAND ${CMAKE_COMMAND} "-DPACKER=$<TARGET_FILE:packer_cli>" "-DTOOL=$<TARGET_FILE:packer_testtool>"
          "-DWORK=${CMAKE_CURRENT_BINARY_DIR}/crash-recovery" -P "${CMAKE_CURRENT_SOURCE_DIR}/cli/crash_recovery.cmake")
set_tests_properties(full.Cli.KilledRunsLeaveNoIncompleteOutput PROPERTIES LABELS full RUN_SERIAL TRUE)
add_test(NAME full.Cli.UpdateContract
  COMMAND ${CMAKE_COMMAND} "-DPACKER=$<TARGET_FILE:packer_cli>" "-DTOOL=$<TARGET_FILE:packer_testtool>"
          "-DWORK=${CMAKE_CURRENT_BINARY_DIR}/update-contract" -P "${CMAKE_CURRENT_SOURCE_DIR}/cli/update_contract.cmake")
set_tests_properties(full.Cli.UpdateContract PROPERTIES LABELS full)
add_test(NAME full.Cli.EntriesContract
  COMMAND ${CMAKE_COMMAND} "-DPACKER=$<TARGET_FILE:packer_cli>" "-DTOOL=$<TARGET_FILE:packer_testtool>"
          "-DWORK=${CMAKE_CURRENT_BINARY_DIR}/entries-contract" -P "${CMAKE_CURRENT_SOURCE_DIR}/cli/entries_contract.cmake")
set_tests_properties(full.Cli.EntriesContract PROPERTIES LABELS full)
packer_cli_test(InspectArchive 0 ARGS inspect "${CMAKE_BINARY_DIR}/fuzz-corpus/archive/several.pkra" --json
  REGEX "\"decodable\": true" FIXTURE fuzz_seeds)
packer_cli_test(VerifyChunkRefLimitEnforced 5
  ARGS verify "${CMAKE_BINARY_DIR}/fuzz-corpus/archive/several.pkra" --chunk-ref-limit 1
  REGEX "limit_exceeded.*chunk references" FIXTURE fuzz_seeds)
packer_cli_test(VerifyIndexAndKdfLimitsAccepted 0
  ARGS verify "${CMAKE_BINARY_DIR}/fuzz-corpus/archive/several.pkra" --index-limit 1 --kdf-memory-limit 64
  REGEX "full verification passed" FIXTURE fuzz_seeds)
packer_cli_test(VerifyAtBackgroundPriority 0
  ARGS verify "${CMAKE_BINARY_DIR}/fuzz-corpus/archive/several.pkra" --background
  REGEX "full verification passed" REJECT "warning" FIXTURE fuzz_seeds)
packer_cli_test(CapabilitiesListProcessorFeatures 0 ARGS capabilities REGEX "\"features\": \\[\n *\"(SSE2|NEON)\"")
packer_cli_test(InspectTree 0 ARGS inspect "${CMAKE_BINARY_DIR}/fuzz-corpus/archive/derived-nested.pkra" --tree
  REGEX "nested 3 levels deep.*bundle\\.tar\\.gz.*deflate-rebuild.*2: container-split.*2/2: jpeg-brunsli.*2/2/1: stored"
  FIXTURE fuzz_seeds)
packer_cli_test(InspectEntry 0
  ARGS inspect "${CMAKE_BINARY_DIR}/fuzz-corpus/archive/derived-nested.pkra" --entry bundle.tar.gz
  REGEX "content BLAKE3-256: [0-9a-f]+.*part 2/2 jpeg-brunsli.*transforms: container-split, deflate-rebuild, jpeg-brunsli.*block 0 .*archive bytes attributed: [1-9]"
  FIXTURE fuzz_seeds)
packer_cli_test(InspectEntryJson 0
  ARGS inspect "${CMAKE_BINARY_DIR}/fuzz-corpus/archive/derived-nested.pkra" --entry bundle.tar.gz --json
  REGEX "\"attributed_bytes\": [1-9].*\"blake3\": \"[0-9a-f]+\"" FIXTURE fuzz_seeds)
packer_cli_test(InspectEntryMissing 3
  ARGS inspect "${CMAKE_BINARY_DIR}/fuzz-corpus/archive/derived-nested.pkra" --entry no/such/entry
  REGEX "no entry" FIXTURE fuzz_seeds)
# several.pkra holds a folder, files, a hard link, and a symbolic link: with
# the default link policy the hard link is a copy (restored with
# differences) and the symbolic link is skipped (exit 1: warnings).
packer_cli_test(ExtractItems 1
  ARGS extract "${CMAKE_BINARY_DIR}/fuzz-corpus/archive/several.pkra" --output "${CMAKE_CURRENT_BINARY_DIR}/cli-items"
       --existing overwrite --items
  REGEX "restored +folder/f1.*restored with differences hard.*skipped +link.*items: 6 restored, 1 restored with differences, 1 skipped, 0 failed"
  FIXTURE fuzz_seeds)
packer_cli_test(ExtractItemsJson 1
  ARGS extract "${CMAKE_BINARY_DIR}/fuzz-corpus/archive/several.pkra" --output "${CMAKE_CURRENT_BINARY_DIR}/cli-items-json"
       --existing overwrite --items --json
  REGEX "items.: .*entry.: 6,.*hard link written as an independent copy.*outcome.: .restored_with_differences.*items_complete.: true.*outcomes.: .*failed.: 0,.*not_reached.: 0,.*restored.: 6,.*restored_with_differences.: 1,.*skipped.: 1"
  FIXTURE fuzz_seeds)
set(_policy "${CMAKE_CURRENT_SOURCE_DIR}/data/profiles/policy.json")
packer_cli_test(RulesExplainOverrides 0 ARGS rules "${_policy}" --profile "${_policy}" --config-dir ${_cfg}
  REGEX "policy\\.json .json, structured data, application/json.*rule 2 .type:json -> store, priority 10.: applies .method.*rule 1 .\\*\\.json -> codec:zstd.: overridden: rule 2.*method: stored without compression.*lane: rule 2 ")
packer_cli_test(RulesDirectoryAndInclude 0
  ARGS rules data/x/keep.bin data/other.bin --profile "${_policy}" --config-dir ${_cfg}
  REGEX "data/x/keep\\.bin .not found.*rule 3 .dir:data -> exclude.: overridden.*inclusion: archived.*data/other\\.bin .not found.*outcome: excluded from the archive")
packer_cli_test(RulesJson 0 ARGS rules data/x/keep.bin --profile "${_policy}" --config-dir ${_cfg} --json
  REGEX "\"overridden_by\": 4")
set(_bench_in "${CMAKE_CURRENT_SOURCE_DIR}/data/profiles")
packer_cli_test(BenchCodecs 0 ARGS bench "${_bench_in}" --codec zstd:level=3 --codec store --repeat 2 --deterministic
  --config-dir ${_cfg} --quiet
  REGEX "2 runs per candidate.*system: .*logical processors.*build: .*candidate +archive +ratio +overhead.*zstd level=3 .* verified.*store .* verified")
# tests/data/profiles has 3 tiny files (722 B) with zero duplicate content, so
# "Balanced (reference)" and "Balanced without deduplication" write identical
# block payloads and differ only by their profile-derived archive UUIDs (and
# thus UUID-seeded XXH3 block checksums inside the zstd-compressed redundant
# index), which differ by +/- 2-8 bytes of compressed index entropy.
# --sort none preserves canonical ablation order instead of sorting on that
# index-entropy noise (BenchCodecs above covers the default --sort size path).
packer_cli_test(BenchAblationJson 0 ARGS bench "${_bench_in}" --ablate deduplication,deltas --repeat 1 --deterministic --sort none --json
  --config-dir ${_cfg} --quiet
  REGEX "\"notes\": .[^\"]*\"delta coding: already off in Balanced\".*\"candidate\": \"Balanced .reference.\".*\"round_trip_ok\": true.*\"candidate\": \"Balanced without deduplication\"")
packer_cli_test(BenchBadCodecParameter 2 ARGS bench "${_bench_in}" --codec zstd:levl=1 --config-dir ${_cfg}
  REGEX "codec 'zstd' has no parameter 'levl'")
packer_cli_test(BenchCsvRefusesToReplace 3 ARGS bench "${_bench_in}" --codec store --csv "${_policy}" --config-dir ${_cfg}
  REGEX "exists .use --overwrite.")
packer_cli_test(BenchCsvWritten 0 ARGS bench "${_bench_in}" --codec store --repeat 1 --csv "${CMAKE_CURRENT_BINARY_DIR}/bench.csv"
  --overwrite --config-dir ${_cfg} --quiet REGEX "store .* verified")
packer_cli_test(InspectMissingFile 3 ARGS inspect "${CMAKE_CURRENT_BINARY_DIR}/does-not-exist.pkra")
packer_cli_test(InspectNotAnArchive 3 ARGS inspect "${CMAKE_CURRENT_SOURCE_DIR}/data/profiles/newer.json"
  REGEX "corrupt")
packer_cli_test(Selftest 0 ARGS selftest --quiet REGEX "self-test: [0-9]+ passed, 0 failed")
packer_cli_test(SelftestJson 0 ARGS selftest --json --quiet REGEX "\"failed\": 0")
packer_cli_test(AnalyzeComparesProfiles 0
  ARGS analyze "${CMAKE_CURRENT_SOURCE_DIR}/data" --profile quick --profile maximum --config-dir ${_cfg} --quiet
  REGEX "not guarantees.*Quick .*Maximum .*objective")
packer_cli_test(AnalyzeJson 0
  ARGS analyze "${CMAKE_CURRENT_SOURCE_DIR}/data" --json --files --config-dir ${_cfg} --quiet
  REGEX "\"guarantee\": false.*\"records\"")
packer_cli_test(AnalyzeRejectsBadSampleBudget 2
  ARGS analyze "${CMAKE_CURRENT_SOURCE_DIR}/data" --sample-mib lots --config-dir ${_cfg} REGEX "sample-mib")
packer_cli_test(OptionScopingRejectsForeignFlag 2
  ARGS version --deterministic REGEX "unknown option")
packer_cli_test(FormatsListsBasisAndCount 0
  ARGS formats REGEX "detector.*signature.*1980 formats")
packer_cli_test(ReaderLimitsAcceptedOnInspect 0
  ARGS inspect "${CMAKE_BINARY_DIR}/fuzz-corpus/archive/several.pkra" --index-limit 16 --chunk-ref-limit 100000 --kdf-memory-limit 64 --json
  REGEX "\"decodable\": true" FIXTURE fuzz_seeds)
packer_cli_test(ReaderLimitsRejectZeroIndexLimit 2
  ARGS inspect "${CMAKE_BINARY_DIR}/fuzz-corpus/archive/several.pkra" --index-limit 0
  REGEX "index-limit" FIXTURE fuzz_seeds)
packer_cli_test(ExtractMaxOutputZeroIsUsage 2
  ARGS extract "${CMAKE_BINARY_DIR}/fuzz-corpus/archive/several.pkra" --output "${CMAKE_CURRENT_BINARY_DIR}/cli-maxout"
       --dry-run --max-output 0
  REGEX "max-output" FIXTURE fuzz_seeds)
packer_cli_test(ExtractDryRunFlagsAccepted 1
  ARGS extract "${CMAKE_BINARY_DIR}/fuzz-corpus/archive/several.pkra" --output "${CMAKE_CURRENT_BINARY_DIR}/cli-dryrun"
       --dry-run --no-space-check --max-output 10 --collisions rename --no-timestamps --no-attributes --no-alt-streams --sync
  REGEX "bytes would be written.*dry run for" FIXTURE fuzz_seeds)
packer_cli_test(CreateExplainNoVerifyExcludeAtime 0
  ARGS create "${CMAKE_CURRENT_BINARY_DIR}/cli-explain.pkra" "${CMAKE_CURRENT_SOURCE_DIR}/data/profiles"
       --profile Quick --overwrite --deterministic --no-verify --explain --exclude "invalid.json" --atime --on-unreadable abort --quiet
  REGEX "created .*cli-explain\\.pkra")

# ---- Whole-archive round trips through the CLI --------
add_executable(packer_testtool tools/testtool.cpp)
target_link_libraries(packer_testtool PRIVATE packer_engine packer_zstd)
add_executable(packer_cli_interrupt_probe tools/cli_interrupt_probe.cpp)
target_link_libraries(packer_cli_interrupt_probe PRIVATE packer_cli_lib packer_engine)
add_test(NAME full.Cli.SigintCancelsImmediately
  COMMAND packer_cli_interrupt_probe measure "${CMAKE_CURRENT_BINARY_DIR}/interrupt-latency")
set_tests_properties(full.Cli.SigintCancelsImmediately PROPERTIES LABELS full RUN_SERIAL TRUE)
# The engine-library example of docs/integration-guide.md, compiled and run.
add_executable(packer_integration_example tools/integration_example.cpp)
target_link_libraries(packer_integration_example PRIVATE packer_engine)
add_test(NAME fast.Integration.EngineExampleRoundTrips
  COMMAND packer_integration_example "${CMAKE_CURRENT_BINARY_DIR}/integration-example")
set_tests_properties(fast.Integration.EngineExampleRoundTrips PROPERTIES LABELS fast
  PASS_REGULAR_EXPRESSION "round trip: 1 file\\(s\\) restored bit-exactly")
function(packer_roundtrip_test tier name mode)
  add_test(NAME ${tier}.RoundTrip.${name}
    COMMAND ${CMAKE_COMMAND} "-DCLI=$<TARGET_FILE:packer_cli>" "-DTOOL=$<TARGET_FILE:packer_testtool>"
      "-DWORK=${CMAKE_CURRENT_BINARY_DIR}/rt/${name}" "-DMODE=${mode}"
      -P "${CMAKE_CURRENT_SOURCE_DIR}/roundtrip/roundtrip.cmake")
  set_tests_properties(${tier}.RoundTrip.${name} PROPERTIES LABELS ${tier} ${ARGN})
endfunction()
packer_roundtrip_test(fast CorpusFast corpus-fast)
packer_roundtrip_test(full CorpusFull corpus-full COST 500)
packer_roundtrip_test(full Deterministic deterministic COST 300)
packer_roundtrip_test(full HostileNames hostile)
packer_roundtrip_test(full CliContract cli-contract)
foreach(codec zstd lz4 deflate snappy brotli lzma2 lzma bzip2 bsc ppmd zpaq deflate64 zopfli lzfse kanzi)
  set(_codec_cost)
  if(codec STREQUAL "zopfli" OR codec STREQUAL "zpaq")
    set(_codec_cost COST 2000)
  elseif(codec STREQUAL "ppmd")
    set(_codec_cost COST 1000)
  elseif(codec STREQUAL "brotli" OR codec STREQUAL "bsc")
    set(_codec_cost COST 600)
  elseif(codec STREQUAL "lzma" OR codec STREQUAL "lzma2" OR codec STREQUAL "bzip2")
    set(_codec_cost COST 500)
  endif()
  packer_roundtrip_test(full Codec.${codec} codec-${codec} ${_codec_cost})
endforeach()
packer_roundtrip_test(extended Over4GiB huge TIMEOUT 3600)

# ---- Full-tier unit tests: multi-thread stress, corruption sweep.
packer_add_test_executable(packer_full_unit_tests full unit/test_stress.cpp unit/test_corruption.cpp)
# Memory-leak detection with the debug CRT heap, which only Debug builds have.
if(MSVC AND CMAKE_BUILD_TYPE STREQUAL "Debug")
  packer_add_test_executable(packer_leak_tests full unit/test_leaks.cpp)
endif()

# ---- Processor paths and a DEFLATE differential test (D-0052).
# Test-only copies of BLAKE3 (its dispatcher with a helper that selects each
# implementation) and libdeflate (with its test switch
# LIBDEFLATE_DISABLE_CPU_FEATURES), built from the same sources with the same
# flags as the shipped ones, which stay unchanged. x86 only: the ARM64 paths
# are not testable on this host (Tier 3).
if(CMAKE_SYSTEM_PROCESSOR MATCHES "^([Aa][Mm][Dd]64|x86_64|[Xx]86|i[3-6]86)$")
  if(NOT TARGET packer_blake3_paths)
    set(B3 "${blake3_SOURCE_DIR}/c")
    set(_b3_simd "${B3}/blake3_sse2.c" "${B3}/blake3_sse41.c" "${B3}/blake3_avx2.c" "${B3}/blake3_avx512.c")
    add_library(packer_blake3_paths STATIC unit/blake3_paths.c "${B3}/blake3.c" "${B3}/blake3_portable.c" ${_b3_simd})
    target_include_directories(packer_blake3_paths PUBLIC "${B3}")
    if(MSVC AND NOT CMAKE_C_COMPILER_ID MATCHES "Clang")
      set_source_files_properties("${B3}/blake3_avx2.c" PROPERTIES COMPILE_OPTIONS "/arch:AVX2")
      set_source_files_properties("${B3}/blake3_avx512.c" PROPERTIES COMPILE_OPTIONS "/arch:AVX512")
    else()
      set_source_files_properties("${B3}/blake3_sse2.c" PROPERTIES COMPILE_OPTIONS "-msse2")
      set_source_files_properties("${B3}/blake3_sse41.c" PROPERTIES COMPILE_OPTIONS "-msse4.1")
      set_source_files_properties("${B3}/blake3_avx2.c" PROPERTIES COMPILE_OPTIONS "-mavx2")
      set_source_files_properties("${B3}/blake3_avx512.c" PROPERTIES COMPILE_OPTIONS "-mavx512f;-mavx512vl")
    endif()
    packer_third_party_target(packer_blake3_paths)
  endif()
  if(NOT TARGET packer_libdeflate_paths)
    file(GLOB _ld_paths_src "${libdeflate_SOURCE_DIR}/lib/*.c" "${libdeflate_SOURCE_DIR}/lib/x86/*.c")
    add_library(packer_libdeflate_paths STATIC ${_ld_paths_src})
    target_include_directories(packer_libdeflate_paths PUBLIC "${libdeflate_SOURCE_DIR}")
    # The test switch's parser calls strtok_r, which Windows names strtok_s.
    target_compile_definitions(packer_libdeflate_paths PUBLIC LIBDEFLATE_STATIC PRIVATE TEST_SUPPORT__DO_NOT_USE
      $<$<BOOL:${WIN32}>:strtok_r=strtok_s>)
    get_target_property(_ld_defs packer_libdeflate COMPILE_DEFINITIONS)
    if(_ld_defs)
      target_compile_definitions(packer_libdeflate_paths PRIVATE ${_ld_defs})
    endif()
    packer_third_party_target(packer_libdeflate_paths)
  endif()
  add_executable(packer_simd_tests unit/test_simd_paths.cpp)
  target_link_libraries(packer_simd_tests PRIVATE packer::options packer_blake3_paths packer_libdeflate_paths
    packer_zlib packer_json packer_gtest_main)
  target_compile_definitions(packer_simd_tests PRIVATE
    PACKER_BLAKE3_VECTORS="${blake3_SOURCE_DIR}/test_vectors/test_vectors.json")
  add_test(NAME full.SimdPaths.EveryProcessorPathGivesTheSameResults
    COMMAND ${CMAKE_COMMAND} -DEXE=$<TARGET_FILE:packer_simd_tests> -P "${CMAKE_CURRENT_SOURCE_DIR}/unit/simd_paths.cmake")
  set_tests_properties(full.SimdPaths.EveryProcessorPathGivesTheSameResults PROPERTIES LABELS full)
endif()

# ---- GUI: application model without a window, then an offscreen
# end-to-end run of the real executable with the software renderer.
if(TARGET packer_gui)
  packer_add_test_executable(packer_gui_tests fast unit/test_gui_model.cpp)
  target_link_libraries(packer_gui_tests PRIVATE packer_gui_model packer_json)
  # archive_builders.hpp: zlib's checksums for the nested-archive fixture.
  target_link_libraries(packer_gui_tests PRIVATE packer_zlib)
  target_compile_definitions(packer_gui_tests PRIVATE PACKER_EXPECTED_VERSION="${PROJECT_VERSION}")
  add_test(NAME fast.Gui.OffscreenSmoke
    COMMAND ${CMAKE_COMMAND} -E env --unset=SDL_VIDEO_DRIVER
      "$<TARGET_FILE:packer_gui>" --config-dir "${CMAKE_CURRENT_BINARY_DIR}/gui-smoke/config"
      --smoke-test "${CMAKE_CURRENT_BINARY_DIR}/gui-smoke/work")
  set_tests_properties(fast.Gui.OffscreenSmoke PROPERTIES LABELS fast TIMEOUT 600 COST 400
    PASS_REGULAR_EXPRESSION "smoke test passed")
  add_test(NAME fast.Gui.SoftwareRendererFallback
    COMMAND ${CMAKE_COMMAND} -E env --unset=SDL_VIDEO_DRIVER
      "$<TARGET_FILE:packer_gui>" --software-renderer --config-dir "${CMAKE_CURRENT_BINARY_DIR}/gui-sw/config"
      --smoke-renderer)
  set_tests_properties(fast.Gui.SoftwareRendererFallback PROPERTIES LABELS fast TIMEOUT 120
    PASS_REGULAR_EXPRESSION "software renderer check passed")
  add_test(NAME fast.Gui.InvalidOptionExits2
    COMMAND ${CMAKE_COMMAND} -E env --unset=SDL_VIDEO_DRIVER
      ${CMAKE_COMMAND} "-DGUI=$<TARGET_FILE:packer_gui>" -P "${CMAKE_CURRENT_SOURCE_DIR}/gui/invalid_option.cmake")
  set_tests_properties(fast.Gui.InvalidOptionExits2 PROPERTIES LABELS fast TIMEOUT 60)
endif()

# ---- Documentation count and relative-link drift guard ----------------------
find_package(Python3 COMPONENTS Interpreter QUIET)
if(UNIX AND Python3_Interpreter_FOUND)
  add_test(NAME full.Cli.PasswordPromptRestoresTermiosAndReraisesSigint
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/cli/password_pty_sigint.py"
      --packer "$<TARGET_FILE:packer_cli>"
      --archive "${PROJECT_SOURCE_DIR}/tests/reference-archives/format-1.1/encrypted-one.pkra")
  set_tests_properties(full.Cli.PasswordPromptRestoresTermiosAndReraisesSigint PROPERTIES LABELS full TIMEOUT 30)
endif()
if(Python3_Interpreter_FOUND)
  add_test(NAME fast.Docs.CountsAndLinksMatchCode
    COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/scripts/check-docs-counts.py"
      --source "${PROJECT_SOURCE_DIR}" --packer "$<TARGET_FILE:packer_cli>"
      --build-dir "${PROJECT_BINARY_DIR}" --ctest "${CMAKE_CTEST_COMMAND}"
      --run-selftest --check)
  set_tests_properties(fast.Docs.CountsAndLinksMatchCode PROPERTIES LABELS fast)
endif()
