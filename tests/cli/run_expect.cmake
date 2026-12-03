# Runs a command and checks its exit code and (optionally) its output.
#   cmake -DCMD=<args joined by @@> -DEXPECT_CODE=<n> [-DEXPECT_REGEX=<re>] [-DREJECT_REGEX=<re>] -P run_expect.cmake
string(REPLACE "@@" ";" CMD "${CMD}")
execute_process(COMMAND ${CMD} RESULT_VARIABLE code OUTPUT_VARIABLE out ERROR_VARIABLE errout)
message("exit ${code}\n--- stdout ---\n${out}\n--- stderr ---\n${errout}")
if(NOT code STREQUAL "${EXPECT_CODE}")
  message(FATAL_ERROR "expected exit code ${EXPECT_CODE}, got ${code}")
endif()
if(DEFINED EXPECT_REGEX AND NOT "${out}${errout}" MATCHES "${EXPECT_REGEX}")
  message(FATAL_ERROR "output does not match: ${EXPECT_REGEX}")
endif()
if(DEFINED REJECT_REGEX AND "${out}${errout}" MATCHES "${REJECT_REGEX}")
  message(FATAL_ERROR "output unexpectedly matches: ${REJECT_REGEX}")
endif()
