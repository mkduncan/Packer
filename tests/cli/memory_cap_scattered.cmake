cmake_minimum_required(VERSION 3.28)
# Extraction under a memory limit of a file whose small parts each lie in a
# large block of their own: 160 blocks of 4 MiB, of which the block cache holds
# 256 MiB. The parts must not keep the other blocks in memory.
# -DPACKER=<packer> -DTOOL=<packer_testtool> -DCAP_MIB=<MiB> -DWORK=<scratch directory>
function(run expect)
  execute_process(COMMAND ${ARGN} RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
  message("$ ${ARGN}\nexit ${rc}\n${out}${err}")
  if(rc STREQUAL "77")
    message(STATUS "PACKER_TEST_SKIP: ${out}${err}")
    execute_process(COMMAND "${TOOL}" remove "${WORK}")
    set(skipped TRUE PARENT_SCOPE)
  elseif(NOT rc EQUAL expect)
    message(FATAL_ERROR "expected exit code ${expect}, got ${rc}")
  endif()
endfunction()

execute_process(COMMAND "${TOOL}" remove "${WORK}")
file(MAKE_DIRECTORY "${WORK}")
run(0 "${TOOL}" scattered-archive "${WORK}/scattered.pkra" 160 4)
run(0 "${TOOL}" memcap --timeout 60 ${CAP_MIB}
    "${PACKER}" extract "${WORK}/scattered.pkra" --output "${WORK}/out" --threads 1 --quiet)
if(skipped)
  return()
endif()
file(SIZE "${WORK}/out/file" size)
if(NOT size EQUAL 163840)
  message(FATAL_ERROR "the extracted file has ${size} bytes instead of 163840")
endif()
run(0 "${TOOL}" remove "${WORK}")
