#ifndef ASBESTOS_RECOVER_H
#define ASBESTOS_RECOVER_H
#include <signal.h>
#include <stdbool.h>

// In a handler of SIGSEGV or SIGBUS: if guest code did it, lets the thread go
// on where the guest gets the signal, once the handler has returned. False: it
// is no guest's, or this host or engine has no way to.
bool cpu_recover_fault(siginfo_t *info, void *context);
// In such a handler: once it has returned, the thread calls function (which
// does not return) on the stack it was on. False: not on this host.
bool fault_go_on_at(void *context, void (*function)(void));
// Installs a handler of the kernel's own for SIGSEGV or SIGBUS, which passes on
// what is no guest's to the one that was there. Once for each.
void cpu_catch_faults(int sig);

#endif
