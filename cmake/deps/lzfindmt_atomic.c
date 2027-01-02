/* Compiles the LZMA SDK's LzFindMt.c unchanged, with CMtSync::stopWriting as
   an atomic flag. One thread sets the flag while another may read it, and the
   SDK declares it as a plain int, which is a data race in C. The layout stays
   the same, and LzmaEnc.c, which includes the header too, does not use it. */
#if defined(_MSC_VER) && !defined(__clang__)
#define stopWriting volatile stopWriting
#else
#define stopWriting _Atomic stopWriting
#endif
#include "Precomp.h"

#include "LzFindMt.h"
#undef stopWriting

#include "LzFindMt.c"
