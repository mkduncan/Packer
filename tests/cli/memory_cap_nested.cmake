cmake_minimum_required(VERSION 3.28)
# Tight-memory nested task concurrency under Job Object / RLIMIT_AS caps:
# exercises high thread fan-out (`--threads 12`) with 1 MiB solid blocks and
# concurrent candidates (`max_concurrent_candidates=4`) so any ThreadPool
# starvation deadlock or hang fails within 45 s rather than stalling.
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
  message("$ memcap --timeout ${timeout_s} ${mib} ${ARGN}\nexit ${rc}\n${out}${err}")
  if(NOT rc IN_LIST allowed)
    message(FATAL_ERROR "exit code ${rc} at ${mib} MiB is not one of ${allowed}")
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

# Generate 16 x 512 KiB distinct compressible files (8 MiB total across
# multiple 1 MiB solid blocks) without invoking external tools.
set(seed_unit "0123456789abcdef_packer_nested_task_memory_cap_guard_block_line\n")
string(REPEAT "${seed_unit}" 1024 seed_64k)
string(REPEAT "${seed_64k}" 8 body_512k)
foreach(idx RANGE 0 15)
  file(WRITE "${WORK}/in/part_${idx}.txt" "header-index-${idx}\n${body_512k}")
endforeach()

foreach(mib 128 96 64 48 36)
  capped(rc "0;1;5" 45 ${mib}
         "${PACKER}" create "${WORK}/c${mib}.pkra" "${WORK}/in"
         --profile Balanced --threads 12
         --set solid.block_mib=1
         --set optimization.max_concurrent_candidates=4
         --set resources.max_memory_mib=512
         --quiet)
  if(rc LESS 2)
    run(0 "${PACKER}" extract "${WORK}/c${mib}.pkra" --output "${WORK}/xc${mib}" --quiet)
    run(0 "${TOOL}" compare "${WORK}/in" "${WORK}/xc${mib}/in")
  elseif(EXISTS "${WORK}/c${mib}.pkra")
    message(FATAL_ERROR "a creation that failed left an archive")
  endif()
  no_temporary_files("${WORK}")
endforeach()

run(0 "${TOOL}" remove "${WORK}")
