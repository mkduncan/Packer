/* Private allocation redirection header included only by patched Zopfli 1.0.3
 * source files after their system headers. */
#ifndef PACKER_ZOPFLI_OOM_WRAP_H
#define PACKER_ZOPFLI_OOM_WRAP_H

#include <stddef.h>
#include <stdlib.h>

#ifdef __cplusplus
extern "C" {
#endif

void* packer_zopfli_malloc(size_t n);
void* packer_zopfli_realloc(void* ptr, size_t n);
void packer_zopfli_free(void* ptr);
#if defined(_MSC_VER)
__declspec(noreturn) void packer_zopfli_oom_abort(void);
#elif defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
_Noreturn void packer_zopfli_oom_abort(void);
#elif defined(__GNUC__) || defined(__clang__)
__attribute__((noreturn)) void packer_zopfli_oom_abort(void);
#else
void packer_zopfli_oom_abort(void);
#endif

#ifdef __cplusplus
}
#endif

#undef malloc
#undef realloc
#undef free
#define malloc(n) packer_zopfli_malloc(n)
#define realloc(p, n) packer_zopfli_realloc((p), (n))
#define free(p) packer_zopfli_free(p)

#endif
