/* Linked into the lab's build of udxperf, which is otherwise unmodified.
 *
 * udxperf's server prints its report but never exits, and stdio holds output
 * to a pipe back until exit. Turning buffering off lets the test read the
 * report before it stops the server.
 *
 * On Linux it also reports a system call the kernel refuses with SIGSYS. An
 * Android app is killed for calls outside Android's list, and without this
 * all there is to go on is exit status 159.
 */
#define _GNU_SOURCE
#include <stdio.h>

#ifdef __linux__
#include <signal.h>
#include <string.h>
#include <unistd.h>

static void lab_blocked_syscall(int sig, siginfo_t *info, void *context)
{
    (void)sig, (void)context;
    char line[64];
    int n = snprintf(line, sizeof line, "blocked by the system: system call %d\n", info->si_syscall);
    if (write(2, line, (size_t)n) < 0) { /* nothing to be done */ }
    _exit(159);
}
#endif

__attribute__((constructor)) static void lab_setup(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
#ifdef __linux__
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = lab_blocked_syscall;
    sa.sa_flags = SA_SIGINFO;
    sigaction(SIGSYS, &sa, NULL);
#endif
}
