# The process killed (no cleanup runs) while creating and while extracting
# (Section 31.7, crash recovery): no incomplete output remains under a final
# name, and the next run removes the temporary files the killed run left and
# reports them.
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

function(no_temporary_files dir)
  file(GLOB_RECURSE left LIST_DIRECTORIES false "${dir}/*.packer-tmp*")
  if(left)
    message(FATAL_ERROR "temporary files left: ${left}")
  endif()
endfunction()

execute_process(COMMAND "${TOOL}" remove "${WORK}")
file(MAKE_DIRECTORY "${WORK}/out")
run(0 "${TOOL}" corpus "${WORK}/corpus" --tier fast)

# Creation: the archive is written under a temporary name for the whole run.
run(0 "${TOOL}" kill "${WORK}/out" 1 "${PACKER}" create "${WORK}/out/a.pkra" "${WORK}/corpus" --profile Maximum --quiet)
if(EXISTS "${WORK}/out/a.pkra")
  message(FATAL_ERROR "the killed creation left an archive under its final name")
endif()
file(GLOB left "${WORK}/out/a.pkra.*.packer-tmp")
list(LENGTH left n)
if(NOT n EQUAL 1)
  message(FATAL_ERROR "expected the killed creation to leave one temporary file, found: ${left}")
endif()
run(0 "${PACKER}" create "${WORK}/out/a.pkra" "${WORK}/corpus" --profile Quick --json)
string(REGEX MATCH "\"leftovers\": \\[\n *{\n *\"path\": \"[^\"]*/a\\.pkra\\.[0-9a-f]+\\.packer-tmp\",\n *\"reason\": \"\",\n *\"removed\": true\n *}\n *\\]" m "${last_out}")
if(NOT m)
  message(FATAL_ERROR "the creation report does not list the removed temporary file")
endif()
no_temporary_files("${WORK}/out")
run(0 "${PACKER}" verify "${WORK}/out/a.pkra" --quiet)

# Extraction: each file is written under a temporary name, then renamed. The
# kill lands once a file is part-written; a run can finish first, so it is
# repeated until one was killed with a temporary file left.
set(killed FALSE)
foreach(attempt RANGE 1 5)
  set(x "${WORK}/x${attempt}")
  execute_process(COMMAND "${TOOL}" kill "${x}" 65536 "${PACKER}" extract "${WORK}/out/a.pkra" --output "${x}"
                          --threads 1 --links restore --quiet
                  RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
  message("$ kill extract (attempt ${attempt})\nexit ${rc}\n${out}${err}")
  if(rc EQUAL 0 AND out MATCHES "killed; exit [0-9]+, [1-9][0-9]* temporary files left")
    set(killed TRUE)
    break()
  endif()
endforeach()
if(NOT killed)
  message(FATAL_ERROR "no extraction was killed with a temporary file left in 5 attempts")
endif()
run(0 "${TOOL}" complete "${WORK}/corpus" "${x}/corpus")
run(0 "${PACKER}" extract "${WORK}/out/a.pkra" --output "${x}" --existing resume --links restore)
if(NOT last_err MATCHES "note: removed the temporary file '[^']*\\.packer-tmp' a killed earlier run left")
  message(FATAL_ERROR "the resumed extraction does not report the removed temporary file")
endif()
no_temporary_files("${x}")
run(0 "${TOOL}" compare "${WORK}/corpus" "${x}/corpus")
run(0 "${TOOL}" remove "${WORK}")
