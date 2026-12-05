packer_fetch(highway)
# Highway (Apache-2.0 OR BSD-3-Clause): portable SIMD primitives used by libjxl.
# Compiled with HWY_COMPILE_ONLY_STATIC and pinned to SSE2 on x86-64 so MSVC,
# clang-cl, and GCC build fast, compact, bit-identical code.
set(H "${highway_SOURCE_DIR}")
add_library(packer_highway STATIC
  "${H}/hwy/abort.cc"
  "${H}/hwy/aligned_allocator.cc"
  "${H}/hwy/nanobenchmark.cc"
  "${H}/hwy/per_target.cc"
  "${H}/hwy/print.cc"
  "${H}/hwy/targets.cc"
  "${H}/hwy/timer.cc")
target_include_directories(packer_highway SYSTEM PUBLIC "${H}")
target_compile_definitions(packer_highway PUBLIC
  HWY_STATIC_DEFINE
  HWY_COMPILE_ONLY_STATIC
  $<$<OR:$<STREQUAL:${CMAKE_SYSTEM_PROCESSOR},AMD64>,$<STREQUAL:${CMAKE_SYSTEM_PROCESSOR},x86_64>>:HWY_BASELINE_TARGETS=HWY_SSE2>)
packer_third_party_target(packer_highway)
