# Ctrl+Break while creating and while extracting (Section 24: unexpected
# process termination, unsafe temporary files): the CLI cancels the job,
# exits 5, and leaves no temporary file, and an interrupted creation leaves
# no archive and keeps an archive it was replacing.
# -DPACKER=<packer> -DTOOL=<packer_testtool> -DWORK=<scratch directory>
function(run expect)
  execute_process(COMMAND ${ARGN} RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
  message("$ ${ARGN}\nexit ${rc}\n${out}${err}")
  if(NOT rc EQUAL expect)
    message(FATAL_ERROR "expected exit code ${expect}, got ${rc}")
  endif()
endfunction()

execute_process(COMMAND "${TOOL}" remove "${WORK}")
file(MAKE_DIRECTORY "${WORK}/out" "${WORK}/q")
run(0 "${TOOL}" corpus "${WORK}/corpus" --tier fast)
run(0 "${TOOL}" interrupt "${WORK}/out" "${PACKER}" create "${WORK}/out/a.pkra" "${WORK}/corpus" --profile Maximum)
if(EXISTS "${WORK}/out/a.pkra")
  message(FATAL_ERROR "the interrupted creation left an archive")
endif()
run(0 "${PACKER}" create "${WORK}/q/q.pkra" "${WORK}/corpus" --profile Quick --quiet)
# An interrupted replacement keeps the existing archive.
file(SHA256 "${WORK}/q/q.pkra" before)
run(0 "${TOOL}" interrupt "${WORK}/q" "${PACKER}" create "${WORK}/q/q.pkra" "${WORK}/corpus" --profile Maximum --overwrite)
file(SHA256 "${WORK}/q/q.pkra" after)
if(NOT before STREQUAL after)
  message(FATAL_ERROR "the interrupted replacement changed the existing archive")
endif()
# An interrupted extraction keeps only complete files, and resuming it
# restores the rest.
run(0 "${TOOL}" interrupt "${WORK}/x" "${PACKER}" extract "${WORK}/q/q.pkra" --output "${WORK}/x" --threads 1 --links restore)
run(0 "${PACKER}" extract "${WORK}/q/q.pkra" --output "${WORK}/x" --existing resume --links restore --quiet)
run(0 "${TOOL}" compare "${WORK}/corpus" "${WORK}/x/corpus")
run(0 "${TOOL}" remove "${WORK}")
