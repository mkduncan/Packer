# Fuzz targets. Every parser gets a target in the phase that
# introduces it. Two build modes:
#  - PACKER_BUILD_FUZZERS (win-fuzz preset): libFuzzer + ASan executables
#    fuzz_<name>, driven by scripts/fuzz.ps1 for the minimum campaign.
#  - PACKER_BUILD_TESTS: <name> replay drivers that run the seed corpus plus
#    deterministic mutations as part of the full test tier.
set(PACKER_FUZZ_TARGETS index archive profile codec identify transform extract salvage recovery repair update repack cli gui_files)

add_executable(packer_fuzz_seedgen seedgen.cpp)
target_link_libraries(packer_fuzz_seedgen PRIVATE packer_engine)
if(PACKER_SANITIZER STREQUAL "fuzzer")
  # Seeds come from an ordinary build (scripts/fuzz.ps1); see src/CMakeLists.txt.
  set_target_properties(packer_fuzz_seedgen PROPERTIES EXCLUDE_FROM_ALL ON)
endif()

set(PACKER_FUZZ_CORPUS "${CMAKE_BINARY_DIR}/fuzz-corpus")

if(PACKER_BUILD_FUZZERS)
  foreach(t ${PACKER_FUZZ_TARGETS})
    add_executable(fuzz_${t} fuzz_${t}.cpp)
    target_link_libraries(fuzz_${t} PRIVATE packer_engine)
    if(t STREQUAL "cli")
      target_link_libraries(fuzz_${t} PRIVATE packer_cli_lib)
    elseif(t STREQUAL "gui_files")
      target_link_libraries(fuzz_${t} PRIVATE packer_gui_model)
    endif()
    if(MSVC AND NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
      target_compile_options(fuzz_${t} PRIVATE /fsanitize=fuzzer)
      target_link_options(fuzz_${t} PRIVATE /fsanitize=fuzzer)
    else()
      target_compile_options(fuzz_${t} PRIVATE -fsanitize=fuzzer)
      target_link_options(fuzz_${t} PRIVATE -fsanitize=fuzzer)
    endif()
  endforeach()
endif()

if(PACKER_BUILD_TESTS)
  add_test(NAME full.Fuzz.GenerateSeeds COMMAND packer_fuzz_seedgen "${PACKER_FUZZ_CORPUS}")
  set_tests_properties(full.Fuzz.GenerateSeeds PROPERTIES LABELS "full;fast" FIXTURES_SETUP fuzz_seeds)
  foreach(t ${PACKER_FUZZ_TARGETS})
    add_executable(packer_fuzz_${t}_replay fuzz_${t}.cpp replay_main.cpp)
    target_link_libraries(packer_fuzz_${t}_replay PRIVATE packer_engine)
    if(t STREQUAL "cli")
      target_link_libraries(packer_fuzz_${t}_replay PRIVATE packer_cli_lib)
    elseif(t STREQUAL "gui_files")
      target_link_libraries(packer_fuzz_${t}_replay PRIVATE packer_gui_model)
    endif()
    # Committed crash reproducers live in fuzz/regressions/<target>/.
    # The archive, extract, codec, and transform targets do file I/O or decode
    # up to 1 MiB per execution, so they get fewer mutations.
    set(_mutations 2000)
    if(t STREQUAL "archive" OR t STREQUAL "codec" OR t STREQUAL "gui_files")
      set(_mutations 500)
    elseif(t STREQUAL "transform" OR t STREQUAL "extract" OR t STREQUAL "salvage"
           OR t STREQUAL "recovery" OR t STREQUAL "repair" OR t STREQUAL "update"
           OR t STREQUAL "repack")
      set(_mutations 150)
    endif()
    if(NOT PACKER_SANITIZER STREQUAL "none")
      math(EXPR _mutations "(${_mutations} + 2) / 3")
    endif()
    set(_fuzz_cost 100)
    if(t STREQUAL "codec" OR t STREQUAL "transform")
      set(_fuzz_cost 350)
    endif()
    add_test(NAME full.Fuzz.${t}.Replay
      COMMAND packer_fuzz_${t}_replay --mutations ${_mutations}
              "${PACKER_FUZZ_CORPUS}/${t}" "${CMAKE_CURRENT_SOURCE_DIR}/regressions/${t}")
    set_tests_properties(full.Fuzz.${t}.Replay PROPERTIES LABELS full FIXTURES_REQUIRED fuzz_seeds TIMEOUT 900 COST ${_fuzz_cost})
  endforeach()
  # One seed per content signature (D-0073), 1,500 and more: 200 mutations
  # each keeps the replay within the timeout in instrumented Debug builds.
  add_test(NAME full.Fuzz.identify-signatures.Replay
    COMMAND packer_fuzz_identify_replay --mutations 200 "${PACKER_FUZZ_CORPUS}/identify-signatures")
  set_tests_properties(full.Fuzz.identify-signatures.Replay PROPERTIES LABELS full FIXTURES_REQUIRED fuzz_seeds TIMEOUT 900 COST 350)
endif()
