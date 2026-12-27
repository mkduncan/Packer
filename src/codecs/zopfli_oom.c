/* Thread-local allocation tracker and setjmp/longjmp recovery for Zopfli 1.0.3.
 * Built as part of packer_zopfli without including zopfli_oom_wrap.h. */
#include "zopfli_oom.h"

#include <setjmp.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <zopfli/deflate.h>

#if defined(__GLIBC__)
#include <malloc.h>
#endif

#if defined(_MSC_VER)
#include <intrin.h>
#include <limits.h>
#endif

#if defined(_MSC_VER)
#define PACKER_ZOPFLI_TLS __declspec(thread)
#define PACKER_ZOPFLI_NORETURN __declspec(noreturn)
#elif defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
#define PACKER_ZOPFLI_TLS _Thread_local
#define PACKER_ZOPFLI_NORETURN _Noreturn
#elif defined(__GNUC__) || defined(__clang__)
#define PACKER_ZOPFLI_TLS __thread
#define PACKER_ZOPFLI_NORETURN __attribute__((noreturn))
#else
#error "packer_zopfli_oom requires thread-local storage"
#endif

typedef union PackerZopfliAllocHdr PackerZopfliAllocHdr;

typedef struct PackerZopfliAllocNode {
    PackerZopfliAllocHdr* prev;
    PackerZopfliAllocHdr* next;
    int linked;
} PackerZopfliAllocNode;

union PackerZopfliAllocHdr {
    PackerZopfliAllocNode node;
    long double align_ld;
    long long align_ll;
    void* align_ptr;
    unsigned char pad[32];
};

#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
_Static_assert(sizeof(PackerZopfliAllocHdr) % 16 == 0,
               "PackerZopfliAllocHdr must preserve 16-byte alignment");
#endif

typedef struct PackerZopfliOomState {
    jmp_buf env;
    int active;
    size_t fail_remaining;
    PackerZopfliAllocHdr* head;
    int (*give_up)(void*);
    void* give_up_arg;
    int gave_up;
} PackerZopfliOomState;

static PACKER_ZOPFLI_TLS PackerZopfliOomState g_zopfli_oom = {0};

#if defined(_MSC_VER)
static volatile long g_zopfli_inject_after = 0;
void packer_zopfli_set_oom_after(size_t alloc_count) {
    _InterlockedExchange(&g_zopfli_inject_after,
                         alloc_count > (size_t)LONG_MAX ? LONG_MAX : (long)alloc_count);
}
static size_t zopfli_load_inject_after(void) {
    const long v = _InterlockedCompareExchange(&g_zopfli_inject_after, 0, 0);
    return v > 0 ? (size_t)v : 0;
}
#else
static size_t g_zopfli_inject_after = 0;
void packer_zopfli_set_oom_after(size_t alloc_count) {
    __atomic_store_n(&g_zopfli_inject_after, alloc_count, __ATOMIC_RELEASE);
}
static size_t zopfli_load_inject_after(void) {
    return __atomic_load_n(&g_zopfli_inject_after, __ATOMIC_ACQUIRE);
}
#endif

static void link_hdr(PackerZopfliAllocHdr* hdr) {
    hdr->node.prev = NULL;
    hdr->node.next = g_zopfli_oom.head;
    if (g_zopfli_oom.head != NULL) {
        g_zopfli_oom.head->node.prev = hdr;
    }
    g_zopfli_oom.head = hdr;
    hdr->node.linked = 1;
}

static void unlink_hdr(PackerZopfliAllocHdr* hdr) {
    if (!hdr->node.linked) {
        return;
    }
    if (hdr->node.prev != NULL) {
        hdr->node.prev->node.next = hdr->node.next;
    } else if (g_zopfli_oom.head == hdr) {
        g_zopfli_oom.head = hdr->node.next;
    }
    if (hdr->node.next != NULL) {
        hdr->node.next->node.prev = hdr->node.prev;
    }
    hdr->node.prev = NULL;
    hdr->node.next = NULL;
    hdr->node.linked = 0;
}

static void free_all_tracked(void) {
    PackerZopfliAllocHdr* cur = g_zopfli_oom.head;
    g_zopfli_oom.head = NULL;
    while (cur != NULL) {
        PackerZopfliAllocHdr* next = cur->node.next;
        free(cur);
        cur = next;
    }
}

PACKER_ZOPFLI_NORETURN void packer_zopfli_oom_abort(void) {
    if (g_zopfli_oom.active) {
        longjmp(g_zopfli_oom.env, 1);
    }
    abort();
}

static void check_give_up(void) {
    if (g_zopfli_oom.active && g_zopfli_oom.give_up != NULL &&
        g_zopfli_oom.give_up(g_zopfli_oom.give_up_arg)) {
        g_zopfli_oom.gave_up = 1;
        packer_zopfli_oom_abort();
    }
}

void* packer_zopfli_malloc(size_t n) {
    check_give_up();
    if (g_zopfli_oom.active && g_zopfli_oom.fail_remaining > 0) {
        if (--g_zopfli_oom.fail_remaining == 0) {
            packer_zopfli_oom_abort();
        }
    }
    const size_t payload = n ? n : 1;
    if (payload > SIZE_MAX - sizeof(PackerZopfliAllocHdr)) {
        packer_zopfli_oom_abort();
    }
    PackerZopfliAllocHdr* hdr = (PackerZopfliAllocHdr*)malloc(sizeof(PackerZopfliAllocHdr) + payload);
    if (hdr == NULL) {
        packer_zopfli_oom_abort();
    }
    hdr->node.prev = NULL;
    hdr->node.next = NULL;
    hdr->node.linked = 0;
    if (g_zopfli_oom.active) {
        link_hdr(hdr);
    }
    return hdr + 1;
}

void* packer_zopfli_realloc(void* ptr, size_t n) {
    if (ptr == NULL) {
        return packer_zopfli_malloc(n);
    }
    if (n == 0) {
        PackerZopfliAllocHdr* hdr = ((PackerZopfliAllocHdr*)ptr) - 1;
        unlink_hdr(hdr);
        free(hdr);
        return NULL;
    }
    check_give_up();
    PackerZopfliAllocHdr* old_hdr = ((PackerZopfliAllocHdr*)ptr) - 1;
    const int was_linked = old_hdr->node.linked;
    if (g_zopfli_oom.active && g_zopfli_oom.fail_remaining > 0) {
        if (--g_zopfli_oom.fail_remaining == 0) {
            packer_zopfli_oom_abort();
        }
    }
    unlink_hdr(old_hdr);
    if (n > SIZE_MAX - sizeof(PackerZopfliAllocHdr)) {
        if (was_linked) {
            link_hdr(old_hdr);
        }
        packer_zopfli_oom_abort();
    }
    PackerZopfliAllocHdr* new_hdr = (PackerZopfliAllocHdr*)realloc(old_hdr, sizeof(PackerZopfliAllocHdr) + n);
    if (new_hdr == NULL) {
        if (was_linked) {
            link_hdr(old_hdr);
        }
        packer_zopfli_oom_abort();
    }
    new_hdr->node.prev = NULL;
    new_hdr->node.next = NULL;
    new_hdr->node.linked = 0;
    if (was_linked || g_zopfli_oom.active) {
        link_hdr(new_hdr);
    }
    return new_hdr + 1;
}

void packer_zopfli_free(void* ptr) {
    if (ptr == NULL) {
        return;
    }
    PackerZopfliAllocHdr* hdr = ((PackerZopfliAllocHdr*)ptr) - 1;
    unlink_hdr(hdr);
    free(hdr);
}

static void invoke_zopfli_deflate(const ZopfliOptions* options, int btype, int final, const unsigned char* in,
                                  size_t insize, unsigned char* bp, unsigned char** out, size_t* outsize) {
    ZopfliDeflate(options, btype, final, in, insize, bp, out, outsize);
}

int packer_zopfli_deflate(const ZopfliOptions* options, int btype, int final, const unsigned char* in,
                          size_t insize, unsigned char* bp, unsigned char** out, size_t* outsize,
                          int (*give_up)(void*), void* give_up_arg) {
    if (options == NULL || bp == NULL || out == NULL || outsize == NULL || *out != NULL || *outsize != 0) {
        return 0;
    }
    unsigned char* tmp_out = NULL;
    size_t tmp_size = 0;
    unsigned char tmp_bp = *bp;

    g_zopfli_oom.head = NULL;
    g_zopfli_oom.fail_remaining = zopfli_load_inject_after();
    g_zopfli_oom.give_up = give_up;
    g_zopfli_oom.give_up_arg = give_up_arg;
    g_zopfli_oom.gave_up = 0;
    g_zopfli_oom.active = 1;
    if (setjmp(g_zopfli_oom.env) != 0) {
        g_zopfli_oom.active = 0;
        g_zopfli_oom.fail_remaining = 0;
        free_all_tracked();
#if defined(__GLIBC__)
        (void)malloc_trim(0);
#endif
        *out = NULL;
        *outsize = 0;
        return g_zopfli_oom.gave_up ? -1 : 0;
    }
    invoke_zopfli_deflate(options, btype, final, in, insize, &tmp_bp, &tmp_out, &tmp_size);
    g_zopfli_oom.active = 0;
    g_zopfli_oom.fail_remaining = 0;

    if (tmp_out == NULL && tmp_size > 0) {
        free_all_tracked();
        *out = NULL;
        *outsize = 0;
        return 0;
    }
    unsigned char* result = (unsigned char*)malloc(tmp_size ? tmp_size : 1);
    if (result == NULL) {
        free_all_tracked();
        *out = NULL;
        *outsize = 0;
        return 0;
    }
    if (tmp_size > 0 && tmp_out != NULL) {
        memcpy(result, tmp_out, tmp_size);
    }
    free_all_tracked();
    *bp = tmp_bp;
    *out = result;
    *outsize = tmp_size;
    return 1;
}
