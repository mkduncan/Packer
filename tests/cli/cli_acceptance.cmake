# CLI metadata, redaction, password-stdin, and extraction policy acceptance tests (App6-E5..E9).
# -DPACKER=<packer> -DTOOL=<packer_testtool> -DWORK=<scratch directory>
function(run expect)
  execute_process(COMMAND ${ARGN} RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
  message("$ ${ARGN}\nexit ${rc}\n${out}${err}")
  if(NOT rc EQUAL expect)
    message(FATAL_ERROR "expected exit code ${expect}, got ${rc}")
  endif()
  set(last_out "${out}" PARENT_SCOPE)
  set(last_err "${err}" PARENT_SCOPE)
endfunction()

execute_process(COMMAND "${TOOL}" remove "${WORK}")
file(MAKE_DIRECTORY "${WORK}/in/sub")
file(WRITE "${WORK}/in/alpha_secret_name.txt" "secret-file-payload-1234567890\nsecret-file-payload-1234567890\n")
file(WRITE "${WORK}/in/sub/beta_secret_name.txt" "nested-secret-payload-abcdefghij\n")
file(WRITE "${WORK}/pw_good.txt" "correct-horse-battery-staple\n")
file(WRITE "${WORK}/pw_bad.txt" "wrong-passphrase-999\n")

# 1. --password-stdin on create, verify (good + wrong password), and extract.
execute_process(
  COMMAND "${PACKER}" create "${WORK}/enc.pkra" "${WORK}/in" --profile Quick --encrypt --password-stdin --json
  INPUT_FILE "${WORK}/pw_good.txt"
  RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
if(NOT rc EQUAL 0)
  message(FATAL_ERROR "encrypted create --password-stdin exited ${rc}: ${out}${err}")
endif()

execute_process(
  COMMAND "${PACKER}" verify "${WORK}/enc.pkra" --password-stdin --quiet
  INPUT_FILE "${WORK}/pw_good.txt"
  RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
if(NOT rc EQUAL 0)
  message(FATAL_ERROR "encrypted verify with good --password-stdin exited ${rc}: ${out}${err}")
endif()

execute_process(
  COMMAND "${PACKER}" verify "${WORK}/enc.pkra" --password-stdin --quiet
  INPUT_FILE "${WORK}/pw_bad.txt"
  RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
if(rc EQUAL 0)
  message(FATAL_ERROR "encrypted verify with wrong password unexpectedly succeeded")
endif()

execute_process(
  COMMAND "${PACKER}" extract "${WORK}/enc.pkra" --output "${WORK}/out_enc" --password-stdin --quiet
  INPUT_FILE "${WORK}/pw_good.txt"
  RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
if(NOT rc EQUAL 0)
  message(FATAL_ERROR "encrypted extract --password-stdin exited ${rc}: ${out}${err}")
endif()
run(0 "${TOOL}" compare "${WORK}/in" "${WORK}/out_enc/in")

# 2. --no-names redacts entry paths in create, analyze, and extract JSON reports.
run(0 "${PACKER}" create "${WORK}/plain.pkra" "${WORK}/in" --profile Quick --json --no-names --overwrite)
if(last_out MATCHES "alpha_secret_name|beta_secret_name")
  message(FATAL_ERROR "create --json --no-names leaked file names:\n${last_out}")
endif()
run(0 "${PACKER}" extract "${WORK}/plain.pkra" --output "${WORK}/out_nonames" --json --no-names --existing overwrite)
if(last_out MATCHES "alpha_secret_name|beta_secret_name")
  message(FATAL_ERROR "extract --json --no-names leaked file names:\n${last_out}")
endif()
run(0 "${PACKER}" analyze "${WORK}/in" --profile Quick --json --no-names --quiet)
if(last_out MATCHES "alpha_secret_name|beta_secret_name")
  message(FATAL_ERROR "analyze --json --no-names leaked file names:\n${last_out}")
endif()

# 3. Extraction --dry-run, --existing {fail,skip,overwrite}, --collisions rename, metadata flags.
run(0 "${PACKER}" extract "${WORK}/plain.pkra" --output "${WORK}/out_dry" --dry-run)
if(NOT last_out MATCHES "bytes would be written")
  message(FATAL_ERROR "dry-run extract missing planned byte summary:\n${last_out}")
endif()
if(EXISTS "${WORK}/out_dry")
  message(FATAL_ERROR "dry-run extract must not create destination directory")
endif()

file(MAKE_DIRECTORY "${WORK}/out_policies/in")
file(WRITE "${WORK}/out_policies/in/alpha_secret_name.txt" "PREEXISTING")
run(3 "${PACKER}" extract "${WORK}/plain.pkra" --output "${WORK}/out_policies" --existing fail)
file(READ "${WORK}/out_policies/in/alpha_secret_name.txt" kept)
if(NOT kept STREQUAL "PREEXISTING")
  message(FATAL_ERROR "--existing fail modified existing file")
endif()

run(1 "${PACKER}" extract "${WORK}/plain.pkra" --output "${WORK}/out_policies" --existing skip --no-timestamps --no-attributes --no-alt-streams --links skip)
if(NOT last_out MATCHES "skipped")
  message(FATAL_ERROR "--existing skip output missing skipped summary:\n${last_out}")
endif()
file(READ "${WORK}/out_policies/in/alpha_secret_name.txt" kept)
if(NOT kept STREQUAL "PREEXISTING")
  message(FATAL_ERROR "--existing skip overwrote existing file")
endif()

run(0 "${PACKER}" extract "${WORK}/plain.pkra" --output "${WORK}/out_flags" --collisions rename --names map --no-timestamps --no-attributes --no-alt-streams --links skip)
file(READ "${WORK}/out_flags/in/alpha_secret_name.txt" flags_copy)
if(NOT flags_copy MATCHES "secret-file-payload-1234567890")
  message(FATAL_ERROR "--collisions rename --names map extract missing payload")
endif()

run(0 "${PACKER}" extract "${WORK}/plain.pkra" --output "${WORK}/out_policies" --existing overwrite --links restore)
file(READ "${WORK}/out_policies/in/alpha_secret_name.txt" overwritten)
if(NOT overwritten MATCHES "secret-file-payload-1234567890")
  message(FATAL_ERROR "--existing overwrite did not replace existing file")
endif()
run(0 "${PACKER}" extract "${WORK}/plain.pkra" --output "${WORK}/out_policies" --existing resume --links restore)

execute_process(COMMAND "${TOOL}" remove "${WORK}")
