cmake_minimum_required(VERSION 3.28)
# Tight-memory nested task concurrency under Job Object / RLIMIT_AS caps:
# exercises high thread fan-out (`--threads 16`) with 1 MiB solid blocks and
# concurrent candidates (`max_concurrent_candidates=4`) so any ThreadPool
# starvation deadlock or hang fails within 60 s rather than stalling.
# -DPACKER=<packer> -DTOOL=<packer_testtool> -DWORK=<scratch directory>
function(run expect)
  execute_process(COMMAND ${ARGN} RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
  message("$ ${ARGN}\nexit ${rc}\n${out}${err}")
  if(NOT rc EQUAL expect)
    message(FATAL_ERROR "expected exit code ${expect}, got ${rc}")
  endif()
endfunction()

function(capped var allowed timeout_s mib)
  execute_process(COMMAND "${TOOL}" memcap --timeout ${timeout_s} ${mib} ${ARGN}
                  RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
  string(LENGTH "${err}" n)
  if(n GREATER 2000)
    string(SUBSTRING "${err}" 0 2000 err)
  endif()
  set(combined "${out}\n${err}")
  set(detail "none")
  if(combined MATCHES "(error[^\r\n]*)")
    set(detail "${CMAKE_MATCH_1}")
  elseif(combined MATCHES "(warning[^\r\n]*)")
    set(detail "${CMAKE_MATCH_1}")
  elseif(combined MATCHES "(the program did not end[^\r\n]*)")
    set(detail "${CMAKE_MATCH_1}")
  elseif(rc STREQUAL "0")
    set(detail "ok")
  endif()
  string(STRIP "${detail}" detail)
  set(status "unexpected")
  if(rc STREQUAL "0")
    set(status "succeeded")
  elseif(rc STREQUAL "1")
    set(status "warning")
  elseif(rc STREQUAL "5")
    set(status "resource_error")
  elseif(rc STREQUAL "77")
    set(status "skipped")
  endif()
  message(STATUS "MEMCAP cap_mib=${mib} exit=${rc} status=${status} detail=${detail}")
  message("$ memcap --timeout ${timeout_s} ${mib} ${ARGN}\nexit ${rc}\n${out}${err}")
  if(rc STREQUAL "77")
    string(STRIP "${out}${err}" reason)
    string(REGEX REPLACE "[\r\n]+" " " reason "${reason}")
    set(SKIP_REASON "${reason}" PARENT_SCOPE)
    set(${var} 77 PARENT_SCOPE)
    return()
  endif()
  if(NOT rc MATCHES "^[0-9]+$" OR NOT rc IN_LIST allowed)
    message(FATAL_ERROR "crash or undocumented exit code ${rc} at ${mib} MiB (allowed: ${allowed}; detail: ${detail})")
  endif()
  if(rc EQUAL 1 AND NOT combined MATCHES "warning:")
    message(FATAL_ERROR "creation exited 1 at ${mib} MiB without a warning:\n${combined}")
  endif()
  set(${var} ${rc} PARENT_SCOPE)
endfunction()

function(no_temporary_files dir)
  file(GLOB_RECURSE left LIST_DIRECTORIES false "${dir}/*.packer-tmp*")
  if(left)
    message(FATAL_ERROR "temporary files left: ${left}")
  endif()
endfunction()

execute_process(COMMAND "${TOOL}" remove "${WORK}")
file(MAKE_DIRECTORY "${WORK}/in")

# Generate 12 x 1 MiB distinct compressible files (12 MiB total across
# 12 solid blocks with deduplication disabled) without invoking external tools.
foreach(idx RANGE 0 11)
  set(line "file_${idx}_0123456789abcdef_packer_nested_task_memory_cap_guard_block_line\n")
  string(REPEAT "${line}" 1024 chunk_74k)
  string(REPEAT "${chunk_74k}" 14 body_1m)
  file(WRITE "${WORK}/in/part_${idx}.txt" "${body_1m}")
endforeach()

foreach(mib 160 128 96 64 48 40 36 24)
  # D-0047: optional candidates and dictionary-gain estimates that run out of
  # memory skip with a warning (exit 1) and write a verified archive; required
  # allocations fail cleanly with exit 5. On Linux, `memcap 24` sets RLIMIT_AS
  # to `img + 48 MiB` (~66 MiB), which can finish with exit 1 once optional
  # estimates catch `std::bad_alloc` (CI run 50711798007); exact exit-5 caps
  # are enforced by memory_cap.cmake, memory_cap_oom_exact.cmake, and
  # OomPolicy.RequiredAllocationsExit5WithNoArchive.
  set(_allowed "0;1;5")
  capped(rc "${_allowed}" 60 ${mib}
         "${PACKER}" create "${WORK}/c${mib}.pkra" "${WORK}/in"
         --profile Balanced --threads 16
         --set solid.block_mib=1
         --set deduplication.enabled=false
         --set optimization.max_concurrent_candidates=4
         --set resources.max_memory_mib=2048
         --quiet)
  if(rc STREQUAL "77")
    execute_process(COMMAND "${TOOL}" remove "${WORK}")
    message(STATUS "PACKER_TEST_SKIP: ${SKIP_REASON}")
    return()
  endif()
  if(rc LESS 2)
    run(0 "${PACKER}" extract "${WORK}/c${mib}.pkra" --output "${WORK}/xc${mib}" --quiet)
    run(0 "${TOOL}" compare "${WORK}/in" "${WORK}/xc${mib}/in")
  elseif(EXISTS "${WORK}/c${mib}.pkra")
    message(FATAL_ERROR "a creation that failed left an archive")
  endif()
  no_temporary_files("${WORK}")
endforeach()

run(0 "${TOOL}" remove "${WORK}")
