// grid lzma <file> <filter> <preset> | grid brotli <file> <quality>: sizes for every setting, one line each.
#include <lzma.h>
#include <brotli/encode.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static uint8_t* rd(const char* f, size_t* n) { FILE* h = fopen(f, "rb"); fseek(h, 0, SEEK_END); *n = ftell(h); rewind(h); uint8_t* b = malloc(*n + 1); if (fread(b, 1, *n, h) != *n) exit(2); fclose(h); return b; }
static size_t lz(const uint8_t* in, size_t n, const char* flt, int preset, int lc, int lp, int pb) {
    lzma_options_lzma o; lzma_lzma_preset(&o, preset); if (o.dict_size > (32u << 20)) o.dict_size = 32u << 20;
    o.lc = lc; o.lp = lp; o.pb = pb;
    lzma_options_delta d = {.type = LZMA_DELTA_TYPE_BYTE}; lzma_filter f[3]; int k = 0;
    if (!strncmp(flt, "delta", 5)) { d.dist = atoi(flt + 5); f[k].id = LZMA_FILTER_DELTA; f[k++].options = &d; }
    else if (strcmp(flt, "none")) { static const struct { const char* n; lzma_vli id; } T[] = {{"x86", LZMA_FILTER_X86}, {"arm", LZMA_FILTER_ARM}, {"armthumb", LZMA_FILTER_ARMTHUMB}, {"arm64", LZMA_FILTER_ARM64}, {"powerpc", LZMA_FILTER_POWERPC}, {"sparc", LZMA_FILTER_SPARC}, {"ia64", LZMA_FILTER_IA64}, {"riscv", LZMA_FILTER_RISCV}};
        for (size_t i = 0; i < 8; i++) if (!strcmp(flt, T[i].n)) { f[k].id = T[i].id; f[k++].options = NULL; } if (!k) exit(3); }
    f[k].id = LZMA_FILTER_LZMA2; f[k++].options = &o; f[k].id = LZMA_VLI_UNKNOWN;
    size_t cap = n + n / 8 + 65536, pos = 0; uint8_t* out = malloc(cap); if (lzma_raw_buffer_encode(f, NULL, in, n, out, &pos, cap) != LZMA_OK) pos = 0; free(out); return pos;
}
static size_t br(const uint8_t* in, size_t n, int q, int mode, int np, int nd) {
    BrotliEncoderState* s = BrotliEncoderCreateInstance(0, 0, 0); BrotliEncoderSetParameter(s, BROTLI_PARAM_QUALITY, q); BrotliEncoderSetParameter(s, BROTLI_PARAM_LGWIN, 24); BrotliEncoderSetParameter(s, BROTLI_PARAM_MODE, mode); BrotliEncoderSetParameter(s, BROTLI_PARAM_SIZE_HINT, n);
    if (np >= 0) { BrotliEncoderSetParameter(s, BROTLI_PARAM_NPOSTFIX, np); BrotliEncoderSetParameter(s, BROTLI_PARAM_NDIRECT, nd); }
    size_t cap = n + n / 8 + 65536, ai = n, ao = cap; uint8_t* out = malloc(cap), *o = out; const uint8_t* i = in; BrotliEncoderCompressStream(s, BROTLI_OPERATION_FINISH, &ai, &i, &ao, &o, 0); size_t r = BrotliEncoderIsFinished(s) ? cap - ao : 0; BrotliEncoderDestroyInstance(s); free(out); return r;
}
int main(int c, char** v) {
    if (c < 4) return 2;
    size_t n; uint8_t* b = rd(v[2], &n); const char* name = strrchr(v[2], '/') ? strrchr(v[2], '/') + 1 : v[2];
    if (!strcmp(v[1], "lzma")) {
        int p = atoi(v[4]); if (v[4][1] == 'e') p |= LZMA_PRESET_EXTREME;
        for (int pb = 0; pb < 4; pb++) for (int lc = 0; lc < 5; lc++) for (int lp = 0; lc + lp < 5; lp++) printf("L %s %s %s %d/%d/%d %zu\n", name, v[3], v[4], lc, lp, pb, lz(b, n, v[3], p, lc, lp, pb));
    } else {
        int q = atoi(v[3]); const int nd[] = {0, 1, 2, 4, 8, 12, 15};
        for (int m = 0; m < 3; m++) printf("B %s %d mode%d %zu\n", name, q, m, br(b, n, q, m, -1, 0));
        if (q < 10) for (int np = 0; np < 4; np++) for (int k = 0; k < 7; k++) printf("B %s %d %d/%d %zu\n", name, q, np, nd[k] << np, br(b, n, q, 0, np, nd[k] << np));
    }
    return 0;
}
