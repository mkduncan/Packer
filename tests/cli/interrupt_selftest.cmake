# Interrupted `packer selftest`: cancels cleanly, exits 5, and leaves no
# `packer-selftest-*` or `*.packer-tmp` temporary files behind (App6-B3).
# -DPACKER=<packer> -DTOOL=<packer_testtool> -DWORK=<scratch directory>
execute_process(COMMAND "${TOOL}" remove "${WORK}")
file(MAKE_DIRECTORY "${WORK}/tmp")

set(ENV{TMP} "${WORK}/tmp")
set(ENV{TEMP} "${WORK}/tmp")
set(ENV{TMPDIR} "${WORK}/tmp")

execute_process(
  COMMAND "${TOOL}" interrupt-selftest "${WORK}/tmp" 120 "${PACKER}" selftest
  RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
message("$ interrupt-selftest\nexit ${rc}\n${out}${err}")
if(NOT rc EQUAL 0)
  message(FATAL_ERROR "interrupt-selftest failed with exit code ${rc}")
endif()

file(GLOB left "${WORK}/tmp/packer-selftest-*" "${WORK}/tmp/*.packer-tmp*")
if(left)
  message(FATAL_ERROR "temporary selftest entries left behind: ${left}")
endif()
execute_process(COMMAND "${TOOL}" remove "${WORK}")
