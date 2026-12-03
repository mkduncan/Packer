/* Compiles the LZMA SDK's Ppmd7Enc.c unchanged and adds one exported function.
   Ppmd7Enc.c keeps its single-symbol encoder static, and symbol -1 (the PPMd
   end marker) is reachable only through it. */
#include "Ppmd7Enc.c"

void Packer_Ppmd7z_EncodeEndMarker(CPpmd7 *p) { Ppmd7z_EncodeSymbol(p, -1); }
