// Deliberately built against the DLL C runtime (/MD) so that the static-link
// verifier can be tested on an artifact that must fail the allowlist.
#include <cstdio>
int main() {
    std::puts("dynamic CRT probe");
}
