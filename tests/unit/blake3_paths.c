/* Test-only (D-0052): BLAKE3's dispatcher compiled into one unit with two
   helpers that read the processor features it detects and pin the ones it
   uses, so each implementation can be selected in turn. */
#include "blake3_dispatch.c"

int packer_test_blake3_detect(void) {
    ATOMIC_STORE(g_cpu_features, UNDEFINED);
    return (int)get_cpu_features();
}

void packer_test_blake3_select(int features) {
    ATOMIC_STORE(g_cpu_features, features);
}
