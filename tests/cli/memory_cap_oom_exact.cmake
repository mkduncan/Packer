cmake_minimum_required(VERSION 3.28)
# Dedicated OOM guards for dictionary training (ZDICT COVER, required ->
# exact exit code 5) and Zopfli DEFLATE encoding (user-chosen codec -> stores
# block uncompressed, warns naming codec and cap, exits 1; D-0047) under tight
# OS memory caps (Job Object on Windows, RLIMIT_AS on Linux). Each case first
# runs a matched control under the same cap that must exit 0.
# -DPACKER=<packer> -DTOOL=<packer_testtool> -DWORK=<scratch directory>
# Optional: -DDICT_CAP_MIB=<MiB> -DZOPFLI_CAP_MIB=<MiB>
# (defaults: 72/28 MiB on Windows Job Objects; 56/8 MiB on POSIX where testtool
# memcap offsets RLIMIT_AS by img + 24 MiB)
function(capped var allowed mib)
  execute_process(COMMAND "${TOOL}" memcap ${mib} ${ARGN} RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
  string(LENGTH "${err}" n)
  if(n GREATER 2000)
    string(SUBSTRING "${err}" 0 2000 err)
  endif()
  message("$ memcap ${mib} ${ARGN}\nexit ${rc}\n${out}${err}")
  if(rc STREQUAL "77")
    string(STRIP "${out}${err}" reason)
    string(REGEX REPLACE "[\r\n]+" " " reason "${reason}")
    set(SKIP_REASON "${reason}" PARENT_SCOPE)
    set(${var} 77 PARENT_SCOPE)
    return()
  endif()
  if(NOT rc IN_LIST allowed)
    message(FATAL_ERROR "exit code ${rc} at ${mib} MiB is not one of ${allowed}")
  endif()
  set(LAST_OUTPUT "${out}\n${err}" PARENT_SCOPE)
  set(${var} ${rc} PARENT_SCOPE)
endfunction()

function(no_temporary_files dir)
  file(GLOB_RECURSE left LIST_DIRECTORIES false "${dir}/*.packer-tmp*")
  if(left)
    message(FATAL_ERROR "temporary files left: ${left}")
  endif()
endfunction()

if(NOT DEFINED DICT_CAP_MIB)
  if(WIN32)
    set(DICT_CAP_MIB 72)
  else()
    set(DICT_CAP_MIB 56)
  endif()
endif()
if(NOT DEFINED ZOPFLI_CAP_MIB)
  if(WIN32)
    set(ZOPFLI_CAP_MIB 28)
  else()
    set(ZOPFLI_CAP_MIB 8)
  endif()
endif()

execute_process(COMMAND "${TOOL}" remove "${WORK}")
file(MAKE_DIRECTORY "${WORK}")

# Dictionary-training OOM case: control (dictionaries disabled) must succeed
# with exit 0 under DICT_CAP_MIB, while enabling COVER dictionary training
# under the same cap must fail with exact exit code 5.
file(MAKE_DIRECTORY "${WORK}/dict-in")
set(_dict_line "packer_dict_oom_guard_0123456789abcdef_token_alpha_beta_gamma_delta_epsilon_zeta_line\n")
string(REPEAT "${_dict_line}" 1024 _dict_88k)
string(REPEAT "${_dict_88k}" 96 _dict_8m)
# A single 8.16 MiB file fills block 0 (8.00 MiB, triggering start_training)
# and leaves a 160 KiB tail sealed in finish(), so L.training.get() runs
# without a competing second-file L.buf allocation racing into std::bad_alloc.
file(WRITE "${WORK}/dict-in/a.txt" "${_dict_8m}")
capped(rc "0" ${DICT_CAP_MIB} "${PACKER}" create "${WORK}/dict-ctrl.pkra" "${WORK}/dict-in"
       --codec zstd --level 1 --threads 1
       --set solid.block_mib=8
       --set codecs.zstd.window_log=18
       --set deduplication.enabled=false
       --set dictionaries.enabled=false
       --set optimization.analysis_depth=1
       --no-verify --quiet)
if(rc STREQUAL "77")
  execute_process(COMMAND "${TOOL}" remove "${WORK}")
  message(STATUS "PACKER_TEST_SKIP: ${SKIP_REASON}")
  return()
endif()
no_temporary_files("${WORK}")
capped(rc "5" ${DICT_CAP_MIB} "${PACKER}" create "${WORK}/dict-oom.pkra" "${WORK}/dict-in"
       --codec zstd --level 1 --threads 1
       --set solid.block_mib=8
       --set codecs.zstd.window_log=18
       --set deduplication.enabled=false
       --set dictionaries.enabled=true
       --set dictionaries.training_effort=3
       --set dictionaries.size_kib=256
       --set optimization.analysis_depth=1
       --no-verify --quiet)
if(NOT LAST_OUTPUT MATCHES "out_of_memory" OR NOT LAST_OUTPUT MATCHES "dictionary training")
  message(FATAL_ERROR "dictionary-training OOM did not report out_of_memory from dictionary training:\n${LAST_OUTPUT}")
endif()
if(EXISTS "${WORK}/dict-oom.pkra")
  message(FATAL_ERROR "dictionary-training OOM left an archive behind")
endif()
no_temporary_files("${WORK}")

# Zopfli OOM case (D-0047): control (store) must succeed with exit 0 under
# ZOPFLI_CAP_MIB, while Zopfli encoding the same 1 MiB text block under the same
# cap must unwind cleanly, store the block uncompressed, warn naming zopfli and
# the cap, exit 1, and extract bit-identically.
file(MAKE_DIRECTORY "${WORK}/zopfli-in")
set(_zop_line "packer_zopfli_oom_guard_0123456789abcdef_match_window_entropy_symbol_tree_line\n")
string(REPEAT "${_zop_line}" 1024 _zop_80k)
string(REPEAT "${_zop_80k}" 13 _zop_1m)
file(WRITE "${WORK}/zopfli-in/a.txt" "${_zop_1m}")
capped(rc "0" ${ZOPFLI_CAP_MIB} "${PACKER}" create "${WORK}/zopfli-ctrl.pkra" "${WORK}/zopfli-in"
       --codec store --threads 1
       --set solid.block_mib=1
       --set deduplication.enabled=false
       --set dictionaries.enabled=false
       --set optimization.analysis_depth=0
       --no-verify --quiet)
if(rc STREQUAL "77")
  execute_process(COMMAND "${TOOL}" remove "${WORK}")
  message(STATUS "PACKER_TEST_SKIP: ${SKIP_REASON}")
  return()
endif()
no_temporary_files("${WORK}")
capped(rc "1" ${ZOPFLI_CAP_MIB} "${PACKER}" create "${WORK}/zopfli-oom.pkra" "${WORK}/zopfli-in"
       --codec zopfli --level 1 --threads 1
       --set solid.block_mib=1
       --set deduplication.enabled=false
       --set dictionaries.enabled=false
       --set optimization.analysis_depth=0
       --no-verify --quiet)
if(NOT LAST_OUTPUT MATCHES "warning:" OR NOT LAST_OUTPUT MATCHES "zopfli" OR NOT LAST_OUTPUT MATCHES "memory cap")
  message(FATAL_ERROR "zopfli OOM did not warn naming zopfli and memory cap:\n${LAST_OUTPUT}")
endif()
if(NOT EXISTS "${WORK}/zopfli-oom.pkra")
  message(FATAL_ERROR "zopfli OOM did not write a fallback archive")
endif()
no_temporary_files("${WORK}")
execute_process(COMMAND "${PACKER}" inspect "${WORK}/zopfli-oom.pkra"
                RESULT_VARIABLE _irc OUTPUT_VARIABLE _iout ERROR_VARIABLE _ierr)
if(NOT _irc EQUAL 0 OR NOT _iout MATCHES "store")
  message(FATAL_ERROR "zopfli OOM fallback archive did not inspect as stored (rc=${_irc}):\n${_iout}${_ierr}")
endif()
execute_process(COMMAND "${PACKER}" extract "${WORK}/zopfli-oom.pkra" --output "${WORK}/zopfli-out" --quiet
                RESULT_VARIABLE _erc OUTPUT_VARIABLE _eout ERROR_VARIABLE _eerr)
if(NOT _erc EQUAL 0)
  message(FATAL_ERROR "zopfli OOM fallback archive failed to extract (rc=${_erc}):\n${_eout}${_eerr}")
endif()
execute_process(COMMAND "${TOOL}" compare "${WORK}/zopfli-in" "${WORK}/zopfli-out/zopfli-in"
                RESULT_VARIABLE _crc OUTPUT_VARIABLE _cout ERROR_VARIABLE _cerr)
if(NOT _crc EQUAL 0)
  message(FATAL_ERROR "zopfli OOM fallback archive did not restore bit-identically:\n${_cout}${_cerr}")
endif()

execute_process(COMMAND "${TOOL}" remove "${WORK}")
