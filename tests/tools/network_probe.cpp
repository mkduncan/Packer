// Imports a networking library, so that
// full.Security.VerifierRejectsNetworkingImports can check that
// scripts/verify-hardening.ps1 reports it. Built, never run.
#include <winsock2.h>

int main() {
    WSADATA d;
    return WSAStartup(MAKEWORD(2, 2), &d);
}
