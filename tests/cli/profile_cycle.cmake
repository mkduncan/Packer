# CLI profile manager cycle in a fresh configuration folder:
# export -> import under a new name -> diff -> rename -> delete.
#   cmake -DPACKER=<exe> -DWORK=<dir> -P profile_cycle.cmake
file(REMOVE_RECURSE "${WORK}")
file(MAKE_DIRECTORY "${WORK}")
set(cfg --config-dir "${WORK}/cfg")

function(run code regex)
  execute_process(COMMAND "${PACKER}" ${ARGN} RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
  message("packer ${ARGN} -> ${rc}\n${out}${err}")
  if(NOT rc STREQUAL "${code}")
    message(FATAL_ERROR "expected exit code ${code}, got ${rc}")
  endif()
  if(regex AND NOT "${out}${err}" MATCHES "${regex}")
    message(FATAL_ERROR "output does not match: ${regex}")
  endif()
endfunction()

run(0 "exported" profiles export quick "${WORK}/quick.json" ${cfg})
file(READ "${WORK}/quick.json" doc)
string(REGEX REPLACE "\"profile_name\": *\"Quick\"" "\"profile_name\": \"Mine\"" doc "${doc}")
string(REGEX REPLACE "\"block_mib\": *[0-9]+" "\"block_mib\": 5" doc "${doc}")
file(WRITE "${WORK}/mine.json" "${doc}")
run(0 "imported 'Mine'" profiles import "${WORK}/mine.json" ${cfg})
run(0 "Mine" profiles list ${cfg})
run(0 "solid\\.block_mib +5 .*2 differences" profiles diff Mine quick ${cfg})
run(0 "\"path\": \"solid.block_mib\"" profiles diff Mine quick --json ${cfg})
run(2 "built-in" profiles rename Mine Balanced ${cfg})
run(0 "renamed 'Mine' to 'Ours'" profiles rename Mine Ours ${cfg})
run(2 "no built-in profile, user profile, or file named 'Mine'" profiles show Mine ${cfg})
run(0 "\"block_mib\": 5" profiles show Ours ${cfg})
run(2 "built-in profiles cannot be deleted" profiles delete balanced ${cfg})
run(0 "deleted 'Ours'" profiles delete Ours ${cfg})
run(3 "no user profile" profiles delete Ours ${cfg})

# App 6 B8: duplicate user profile definitions emit a warning notice and exit 1.
file(MAKE_DIRECTORY "${WORK}/dup-cfg/profiles")
file(WRITE "${WORK}/dup-cfg/profiles/a-dup.json" "${doc}")
file(WRITE "${WORK}/dup-cfg/profiles/b-dup.json" "${doc}")
run(1 "duplicate|skipped" profiles list --config-dir "${WORK}/dup-cfg")

# App 5 B8: target_is_best_effort=false enforces and prints "required" in create output.
string(REGEX REPLACE "\"target_archive_ratio\": *null" "\"target_archive_ratio\": 0.01" req_fail_doc "${doc}")
string(REGEX REPLACE "\"target_is_best_effort\": *true" "\"target_is_best_effort\": false" req_fail_doc "${req_fail_doc}")
file(WRITE "${WORK}/required-fail.json" "${req_fail_doc}")
file(WRITE "${WORK}/sample.txt" "hello required target size check\n")
run(5 "required" create "${WORK}/req-fail.pkra" "${WORK}/sample.txt" --profile "${WORK}/required-fail.json" --overwrite)

string(REGEX REPLACE "\"target_archive_ratio\": *null" "\"target_archive_ratio\": 0.99" req_ok_doc "${doc}")
string(REGEX REPLACE "\"target_is_best_effort\": *true" "\"target_is_best_effort\": false" req_ok_doc "${req_ok_doc}")
file(WRITE "${WORK}/required-ok.json" "${req_ok_doc}")
string(REPEAT "compressible line for required target ratio check\n" 200 big_sample)
file(WRITE "${WORK}/big-sample.txt" "${big_sample}")
run(0 "met.*required" create "${WORK}/req-ok.pkra" "${WORK}/big-sample.txt" --profile "${WORK}/required-ok.json" --overwrite)
