/* Wrapper around ZopfliDeflate that converts allocation failures into a clean
 * error return (0) instead of terminating the process with exit(), and that
 * can be stopped while it encodes. */
#ifndef PACKER_ZOPFLI_OOM_H
#define PACKER_ZOPFLI_OOM_H

#include <stddef.h>
#include <zopfli/zopfli.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Returns 1 on success (with *out allocated via plain malloc() and released by
 * the caller with free()). Returns 0 on out-of-memory with *out = NULL and
 * *outsize = 0, having freed every allocation made by Zopfli on this call.
 * `give_up`, unless NULL, is called with `give_up_arg` before each allocation,
 * which means several times per iteration; it must not throw. Once it returns
 * non-zero, the encoding ends as on out-of-memory, but returns -1. */
int packer_zopfli_deflate(const ZopfliOptions* options, int btype, int final, const unsigned char* in,
                          size_t insize, unsigned char* bp, unsigned char** out, size_t* outsize,
                          int (*give_up)(void*), void* give_up_arg);

/* Test-only fault injection: fail the N-th allocation inside
 * packer_zopfli_deflate() (0 disables). */
void packer_zopfli_set_oom_after(size_t alloc_count);

#ifdef __cplusplus
}
#endif

#endif
