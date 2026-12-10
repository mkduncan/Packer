execute_process(
  COMMAND "${GUI}" --no-such-option
  RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
if(NOT rc EQUAL 2)
  message(FATAL_ERROR "expected exit code 2 for unknown GUI option, got ${rc}: ${out}${err}")
endif()
set(combined "${out}${err}")
if(NOT combined MATCHES "unknown option --no-such-option")
  message(FATAL_ERROR "missing unknown option diagnostic: ${combined}")
endif()
