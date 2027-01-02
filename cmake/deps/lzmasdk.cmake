packer_fetch(lzmasdk)
# Only the PPMd variant H, branch-converter (BCJ, BCJ2), delta, and LZMA2
# encoder sources of the public-domain LZMA SDK are compiled.
set(LS "${lzmasdk_SOURCE_DIR}/C")
# Ppmd7Enc.c is compiled through a wrapper that also exports the end-marker
# encoder (static in the SDK); the SDK source itself is not modified.
add_library(packer_ppmd STATIC "${LS}/Ppmd7.c" "${CMAKE_CURRENT_LIST_DIR}/ppmd7enc_endmark.c" "${LS}/Ppmd7Dec.c")
target_include_directories(packer_ppmd PRIVATE "${LS}")
packer_expose_headers(packer_ppmd "${LS}" "" Ppmd7.h Ppmd.h CpuArch.h 7zTypes.h Compiler.h)
packer_third_party_target(packer_ppmd)

# Branch converters (BCJ) and the delta filter, used as block filters (D-0026),
# and the BCJ2 converter, used as a stream transform (D-0056).
add_library(packer_lzma_filters STATIC "${LS}/Bra.c" "${LS}/Bra86.c" "${LS}/Delta.c" "${LS}/Bcj2.c" "${LS}/Bcj2Enc.c")
target_include_directories(packer_lzma_filters PRIVATE "${LS}")
packer_expose_headers(packer_lzma_filters "${LS}" "" Bra.h Bcj2.h Delta.h CpuArch.h 7zTypes.h Compiler.h)
packer_third_party_target(packer_lzma_filters)

# 7-Zip's LZMA2 encoder, an alternative to liblzma's for the lzma2 codec
# (D-0066); liblzma decodes its streams. Its match finder can run on a thread
# of its own (D-0113). Z7_ST leaves out the threads that Lzma2Enc.c would start
# for blocks of its own, which change the stream. LzFindMt.c is compiled through
# a wrapper that makes the flag that its threads share atomic.
add_library(packer_lzma_enc STATIC "${LS}/LzmaEnc.c" "${LS}/Lzma2Enc.c" "${LS}/LzFind.c"
  "${CMAKE_CURRENT_LIST_DIR}/lzfindmt_atomic.c" "${LS}/LzFindOpt.c" "${LS}/Threads.c" "${LS}/CpuArch.c")
set_source_files_properties("${LS}/Lzma2Enc.c" PROPERTIES COMPILE_DEFINITIONS Z7_ST)
target_include_directories(packer_lzma_enc PRIVATE "${LS}")
if(NOT WIN32)
  set(THREADS_PREFER_PTHREAD_FLAG ON)
  find_package(Threads REQUIRED)
  target_link_libraries(packer_lzma_enc PRIVATE Threads::Threads)
endif()
packer_expose_headers(packer_lzma_enc "${LS}" "" Lzma2Enc.h LzmaEnc.h 7zTypes.h Compiler.h)
packer_third_party_target(packer_lzma_enc)
