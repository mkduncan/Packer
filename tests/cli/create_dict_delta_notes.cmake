# CLI text output for dictionary training and similarity/delta coding (App5-B7).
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
file(MAKE_DIRECTORY "${WORK}/delta" "${WORK}/dict")

# 1. Delta coding notes in `packer create` text output.
# Build 128 KiB random base + 1.1 MiB unrelated padding (seals block 0) + similar 128 KiB copy.
string(RANDOM LENGTH 131072 ALPHABET "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz_-" rand_base)
string(RANDOM LENGTH 1150000 ALPHABET "abcdefghijklmnopqrstuvwxyz0123456789" rand_pad)
string(SUBSTRING "${rand_base}" 0 65536 head_half)
string(SUBSTRING "${rand_base}" 65600 -1 tail_half)
file(WRITE "${WORK}/delta/01-base.dat" "${rand_base}")
file(WRITE "${WORK}/delta/02-pad.dat" "${rand_pad}")
file(WRITE "${WORK}/delta/03-similar.dat" "${head_half}___EDITED_MIDDLE_SLICE_0123456789___${tail_half}")

run(0 "${PACKER}" create "${WORK}/delta.pkra" "${WORK}/delta"
  --profile Balanced --set solid.block_mib=1 --set deduplication.enabled=false
  --set deduplication.similarity_detection=true --set deduplication.similarity_threshold=30
  --deterministic --overwrite)
if(NOT last_out MATCHES "deltas: [1-9][0-9]* similar streams, [1-9][0-9]* delta-coded")
  message(FATAL_ERROR "CLI text output missing deltas summary line:\n${last_out}")
endif()
if(NOT last_out MATCHES "    similarity threshold [0-9]+%, delta chains of at most")
  message(FATAL_ERROR "CLI text output missing indented delta threshold note:\n${last_out}")
endif()
if(NOT last_out MATCHES "    [1-9][0-9]* streams delta-coded; the quick test")
  message(FATAL_ERROR "CLI text output missing indented delta quick-test note:\n${last_out}")
endif()

# 2. Dictionary notes in `packer create` text output across >1 block (unique per-doc tokens so dedup does not collapse blocks).
foreach(i RANGE 1 8)
  set(doc_data "")
  foreach(k RANGE 1 3200)
    string(APPEND doc_data "{\"doc\":${i},\"seq\":${k},\"kind\":\"audit_event_record\",\"status\":\"ok_verified\",\"region\":\"us-east-1\",\"code\":")
    string(RANDOM LENGTH 16 ALPHABET "0123456789abcdef" tok)
    string(APPEND doc_data "\"${tok}\"}\n")
  endforeach()
  file(WRITE "${WORK}/dict/doc_${i}.jsonl" "${doc_data}")
endforeach()

run(0 "${PACKER}" create "${WORK}/dict.pkra" "${WORK}/dict"
  --profile Balanced --set solid.block_mib=1 --set deduplication.enabled=false
  --set dictionaries.enabled=true --set dictionaries.size_kib=64 --deterministic --overwrite)
if(NOT last_out MATCHES "    lane [^:]+: .*(dictionary|no dictionary)")
  message(FATAL_ERROR "CLI text output missing indented dictionary note:\n${last_out}")
endif()
execute_process(COMMAND "${TOOL}" remove "${WORK}")
