# CLI contract tests for `packer update`:
#   --dry-run, --json --no-names, --check-content, --keep-deleted,
#   refusal of --no-verify / --deterministic / deterministic archive / damaged archive,
#   and byte-exact round-trip verification with packer_testtool compare.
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
file(MAKE_DIRECTORY "${WORK}/src")
file(WRITE "${WORK}/src/alpha.txt" "alpha initial line 0123456789\n")
file(WRITE "${WORK}/src/beta.txt" "beta initial line abcdefghij\n")
file(WRITE "${WORK}/src/gone.txt" "gone initial content\n")

# Create initial archive and deterministic archive.
run(0 "${PACKER}" create "${WORK}/a.pkra" "${WORK}/src" --profile Quick --overwrite --quiet)
run(0 "${PACKER}" create "${WORK}/det.pkra" "${WORK}/src" --profile Quick --deterministic --overwrite --quiet)

# Mutate source tree: edit alpha, rename beta, delete gone, add gamma.
file(WRITE "${WORK}/src/alpha.txt" "alpha modified content that is longer now\n")
file(RENAME "${WORK}/src/beta.txt" "${WORK}/src/beta_moved.txt")
file(REMOVE "${WORK}/src/gone.txt")
file(WRITE "${WORK}/src/gamma.txt" "gamma brand new file\n")

# Refused flags: --no-verify and --deterministic must exit 2.
run(2 "${PACKER}" update "${WORK}/a.pkra" "${WORK}/src" --no-verify --quiet)
run(2 "${PACKER}" update "${WORK}/a.pkra" "${WORK}/src" --deterministic --quiet)

# Refused deterministic archive: exit 2, message names "create".
run(2 "${PACKER}" update "${WORK}/det.pkra" "${WORK}/src" --quiet)
if(NOT last_err MATCHES "create")
  message(FATAL_ERROR "refusing deterministic archive did not name 'create': ${last_err}")
endif()

# --dry-run must not modify archive bytes and must report counts in JSON.
file(SHA256 "${WORK}/a.pkra" sha_before)
run(0 "${PACKER}" update "${WORK}/a.pkra" "${WORK}/src" --dry-run --json --quiet)
file(SHA256 "${WORK}/a.pkra" sha_after_dry)
if(NOT sha_before STREQUAL sha_after_dry)
  message(FATAL_ERROR "--dry-run modified the archive file")
endif()
if(NOT last_out MATCHES "\"dry_run\": true" OR NOT last_out MATCHES "\"written\": false"
   OR NOT last_out MATCHES "\"added\": 1" OR NOT last_out MATCHES "\"changed\": 1"
   OR NOT last_out MATCHES "\"moved\": 1" OR NOT last_out MATCHES "\"deleted\": 1")
  message(FATAL_ERROR "unexpected --dry-run JSON: ${last_out}")
endif()

# Real update with --json --no-names: file names redacted, verified true, extracted matches disk.
run(0 "${PACKER}" update "${WORK}/a.pkra" "${WORK}/src" --profile Quick --check-content --json --no-names --quiet)
if(last_out MATCHES "alpha\\.txt" OR last_out MATCHES "gamma\\.txt" OR NOT last_out MATCHES "\"post_write_verified\": true")
  message(FATAL_ERROR "unexpected --json --no-names output: ${last_out}")
endif()
run(0 "${PACKER}" verify "${WORK}/a.pkra" --quiet)
run(0 "${PACKER}" extract "${WORK}/a.pkra" --output "${WORK}/out1" --existing overwrite --quiet)
run(0 "${TOOL}" compare "${WORK}/src" "${WORK}/out1/src")

# --keep-deleted keeps a newly deleted file.
file(REMOVE "${WORK}/src/gamma.txt")
run(0 "${PACKER}" update "${WORK}/a.pkra" "${WORK}/src" --profile Quick --keep-deleted --json --quiet)
if(NOT last_out MATCHES "\"kept_deleted\": 1")
  message(FATAL_ERROR "expected kept_deleted=1: ${last_out}")
endif()
run(0 "${PACKER}" extract "${WORK}/a.pkra" --output "${WORK}/out2" --existing overwrite --quiet)
if(NOT EXISTS "${WORK}/out2/src/gamma.txt")
  message(FATAL_ERROR "--keep-deleted did not keep gamma.txt")
endif()

# Damaged archive refused with exit 3 naming "repair".
file(COPY_FILE "${WORK}/a.pkra" "${WORK}/bad.pkra")
file(WRITE "${WORK}/bad.pkra" "not a valid packer archive payload at all")
run(3 "${PACKER}" update "${WORK}/bad.pkra" "${WORK}/src" --quiet)
if(NOT last_err MATCHES "repair")
  message(FATAL_ERROR "refusing damaged archive did not name 'repair': ${last_err}")
endif()

run(0 "${TOOL}" remove "${WORK}")
