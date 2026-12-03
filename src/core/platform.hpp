// Compile-time platform gating (Section 3): 64-bit little-endian only.
#pragma once

#include <bit>
#include <climits>
#include <cstdint>

static_assert(sizeof(void*) == 8, "Packer supports 64-bit targets only");
static_assert(std::endian::native == std::endian::little, "Packer supports little-endian targets only");
static_assert(CHAR_BIT == 8, "Packer requires 8-bit bytes");

#if defined(_WIN32)
#define PACKER_OS_WINDOWS 1
#elif defined(__APPLE__)
#define PACKER_OS_MACOS 1
#define PACKER_OS_POSIX 1
#elif defined(__linux__)
#define PACKER_OS_LINUX 1
#define PACKER_OS_POSIX 1
#else
#error "Unsupported operating system"
#endif

#if __cplusplus < 202302L && !(defined(_MSVC_LANG) && _MSVC_LANG > 202002L)
#error "Packer requires C++23"
#endif
