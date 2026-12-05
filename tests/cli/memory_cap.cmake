cmake_minimum_required(VERSION 3.28)
# Creation, extraction, and verification with the process's memory capped
# (Section 24: excessive resource allocation; D-0047): every run ends with a
# documented exit code (0; 1 with the failure reported; 5), never a crash or
# a hang, no run leaves a temporary file, and what a run reports as written
# restores bit-exactly.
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
  if(NOT rc IN_LIST allowed)
    message(FATAL_ERROR "exit code ${rc} at ${mib} MiB is not one of ${allowed}")
  endif()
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
  capped(rc "0;1;5" ${mib} "${PACKER}" create "${WORK}/c${mib}.pkra" "${WORK}/corpus" --profile Maximum --quiet)
  if(rc LESS 2)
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
run(0 "${PACKER}" create "${WORK}/m.pkra" "${WORK}/corpus" --profile Maximum --quiet)
foreach(mib 60 25 ${MIN_CAP_MIB})
  capped(rc "0;5" ${mib} "${PACKER}" extract "${WORK}/m.pkra" --output "${WORK}/xm${mib}" --links restore --quiet)
  if(rc EQUAL 0)
    run(0 "${TOOL}" compare "${WORK}/corpus" "${WORK}/xm${mib}/corpus")
  endif()
  no_temporary_files("${WORK}/xm${mib}")
  capped(rc "0;5" ${mib} "${PACKER}" verify "${WORK}/m.pkra" --quiet)
endforeach()
run(0 "${TOOL}" remove "${WORK}")
