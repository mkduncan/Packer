/* Included before every libFLAC source (D-0060). The encoder's LPC windows
   call cosf and its order estimates call log; C libraries round these
   differently (and the Windows CRT differs between processors with and
   without FMA3), which would change the FLAC stream from platform to
   platform. These calls go to portable_math.c instead, which uses only
   IEEE arithmetic, so the stream is the same wherever Packer runs. */
#ifndef PACKER_FLAC_PORTABLE_MATH_H
#define PACKER_FLAC_PORTABLE_MATH_H
#include <math.h>
float packer_flac_cosf(float x);
double packer_flac_log(double x);
#define cosf(x) packer_flac_cosf(x)
#define log(x) packer_flac_log(x)
#endif
