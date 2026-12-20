cmake_minimum_required(VERSION 3.28)
# Creation, extraction, and verification with the process's memory capped
# (excessive resource allocation; D-0047): every run ends with exit code 0 or
# exact exit code 5 on out-of-memory (never 1, a crash, or a hang), no run
# leaves a temporary file, and what a run reports as written restores
# bit-exactly.
# -DPACKER=<packer> -DTOOL=<packer_testtool> -DWORK=<scratch directory>
function(run expect)
  execute_process(COMMAND ${ARGN} RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
  message("$ ${ARGN}\nexit ${rc}\n${out}${err}")
  if(NOT rc EQUAL expect)
    message(FATAL_ERROR "expected exit code ${expect}, got ${rc}")
  endif()
endfunction()

# Sets <var> to the exit code; anything but the allowed codes fails the test.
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

# A run that ran out of memory leaves no temporary file (D-0047).
function(no_temporary_files dir)
  file(GLOB_RECURSE left LIST_DIRECTORIES false "${dir}/*.packer-tmp*")
  if(left)
    message(FATAL_ERROR "temporary files left: ${left}")
  endif()
endfunction()

execute_process(COMMAND "${TOOL}" remove "${WORK}")
file(MAKE_DIRECTORY "${WORK}")
run(0 "${TOOL}" corpus "${WORK}/corpus" --tier fast)

foreach(mib 200 80 40)
  set(_allowed "0;5")
  if(mib EQUAL 40)
    set(_allowed "5")
  endif()
  capped(rc "${_allowed}" ${mib} "${PACKER}" create "${WORK}/c${mib}.pkra" "${WORK}/corpus" --profile Maximum --quiet)
  if(rc STREQUAL "77")
    execute_process(COMMAND "${TOOL}" remove "${WORK}")
    message(STATUS "PACKER_TEST_SKIP: ${SKIP_REASON}")
    return()
  endif()
  if(rc EQUAL 0)
    run(0 "${PACKER}" extract "${WORK}/c${mib}.pkra" --output "${WORK}/xc${mib}" --links restore --quiet)
    run(0 "${TOOL}" compare "${WORK}/corpus" "${WORK}/xc${mib}/corpus")
  elseif(EXISTS "${WORK}/c${mib}.pkra")
    message(FATAL_ERROR "a creation that failed left an archive")
  endif()
  no_temporary_files("${WORK}")
endforeach()

if(NOT DEFINED MIN_CAP_MIB)
  set(MIN_CAP_MIB 12)
endif()
if(NOT DEFINED DICT_CAP_MIB)
  set(DICT_CAP_MIB 80)
endif()
if(NOT DEFINED ZOPFLI_CAP_MIB)
  set(ZOPFLI_CAP_MIB 32)
endif()
run(0 "${PACKER}" create "${WORK}/m.pkra" "${WORK}/corpus" --profile Maximum --quiet)
foreach(mib 60 25 ${MIN_CAP_MIB})
  set(_allowed "0;5")
  if(mib EQUAL MIN_CAP_MIB)
    set(_allowed "5")
  endif()
  capped(rc "${_allowed}" ${mib} "${PACKER}" extract "${WORK}/m.pkra" --output "${WORK}/xm${mib}" --links restore --quiet)
  if(rc STREQUAL "77")
    execute_process(COMMAND "${TOOL}" remove "${WORK}")
    message(STATUS "PACKER_TEST_SKIP: ${SKIP_REASON}")
    return()
  endif()
  if(rc EQUAL 0)
    run(0 "${TOOL}" compare "${WORK}/corpus" "${WORK}/xm${mib}/corpus")
  endif()
  no_temporary_files("${WORK}/xm${mib}")
  capped(rc "${_allowed}" ${mib} "${PACKER}" verify "${WORK}/m.pkra" --quiet)
  if(rc STREQUAL "77")
    execute_process(COMMAND "${TOOL}" remove "${WORK}")
    message(STATUS "PACKER_TEST_SKIP: ${SKIP_REASON}")
    return()
  endif()
endforeach()

# Dedicated dictionary-training OOM case: control (dictionaries disabled) must
# succeed with exit 0 under DICT_CAP_MIB, while enabling COVER dictionary
# training under the same cap must fail with exact exit code 5.
file(MAKE_DIRECTORY "${WORK}/dict-in")
set(_dict_line "packer_dict_oom_guard_0123456789abcdef_token_alpha_beta_gamma_delta_epsilon_zeta_line\n")
string(REPEAT "${_dict_line}" 1024 _dict_88k)
string(REPEAT "${_dict_88k}" 96 _dict_8m)
file(WRITE "${WORK}/dict-in/a.txt" "${_dict_8m}")
file(WRITE "${WORK}/dict-in/b.txt" "${_dict_8m}_b\n")
capped(rc "0" ${DICT_CAP_MIB} "${PACKER}" create "${WORK}/dict-ctrl.pkra" "${WORK}/dict-in"
       --codec zstd --level 1 --threads 1
       --set solid.block_mib=8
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

# Dedicated Zopfli OOM case: control (store) must succeed with exit 0 under
# ZOPFLI_CAP_MIB, while Zopfli encoding the same 1 MiB text block under the same
# cap must unwind cleanly and fail with exact exit code 5.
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
capped(rc "5" ${ZOPFLI_CAP_MIB} "${PACKER}" create "${WORK}/zopfli-oom.pkra" "${WORK}/zopfli-in"
       --codec zopfli --level 1 --threads 1
       --set solid.block_mib=1
       --set deduplication.enabled=false
       --set dictionaries.enabled=false
       --set optimization.analysis_depth=0
       --no-verify --quiet)
if(NOT LAST_OUTPUT MATCHES "out_of_memory" OR NOT LAST_OUTPUT MATCHES "zopfli")
  message(FATAL_ERROR "zopfli OOM did not report out_of_memory from zopfli:\n${LAST_OUTPUT}")
endif()
if(EXISTS "${WORK}/zopfli-oom.pkra")
  message(FATAL_ERROR "zopfli OOM left an archive behind")
endif()
no_temporary_files("${WORK}")
run(0 "${TOOL}" remove "${WORK}")
