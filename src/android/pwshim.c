/* User database for programs on Android. Written for OpenSSH, which the app
 * no longer carries, and still linked into iperf3 for accept() below.
 *
 * Android has no /etc/passwd, and an app's user id has no name, home or
 * shell. OpenSSH refuses to run without them. These definitions replace the
 * C library's lookups (the programs are linked statically, so these win) and
 * answer every question with the one user there is: the app itself.
 *
 * Home is $LAB_HOME, or the app's files directory if that is not set.
 *
 * The same goes for changing identity. Android kills (not refuses: kills) an
 * app process that makes a setuid- or setgroups-family system call, and sshd
 * makes some unconditionally. An app can only ever be itself, so these
 * succeed without a system call when asked for the identity the process
 * already has, and fail with EPERM otherwise.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <grp.h>
#include <pwd.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <unistd.h>

#ifndef LAB_DEFAULT_HOME
#define LAB_DEFAULT_HOME "/data/data/net.lab.agent/files"
#endif
#define LAB_USER "lab"
#define LAB_SHELL "/system/bin/sh"

static const char *lab_home(void)
{
    const char *home = getenv("LAB_HOME");
    return home && *home ? home : LAB_DEFAULT_HOME;
}

static struct passwd *the_user(void)
{
    static struct passwd pw;
    static char home[512];
    strncpy(home, lab_home(), sizeof home - 1);
    pw.pw_name = LAB_USER;
    pw.pw_passwd = "*";
    pw.pw_uid = getuid();
    pw.pw_gid = getgid();
    pw.pw_gecos = "";
    pw.pw_dir = home;
    pw.pw_shell = LAB_SHELL;
    return &pw;
}

static int copy_user(struct passwd *out, char *buf, size_t size, struct passwd **result)
{
    const char *home = lab_home();
    size_t need = sizeof LAB_USER + strlen(home) + 1 + sizeof LAB_SHELL + 2;
    *result = NULL;
    if (size < need) return ERANGE;
    char *p = buf;
    out->pw_name = strcpy(p, LAB_USER), p += sizeof LAB_USER;
    out->pw_dir = strcpy(p, home), p += strlen(home) + 1;
    out->pw_shell = strcpy(p, LAB_SHELL), p += sizeof LAB_SHELL;
    out->pw_passwd = strcpy(p, "*");
    out->pw_gecos = out->pw_passwd + 1; /* the empty string */
    out->pw_uid = getuid();
    out->pw_gid = getgid();
    *result = out;
    return 0;
}

struct passwd *getpwnam(const char *name) { (void)name; return the_user(); }
struct passwd *getpwuid(uid_t uid) { (void)uid; return the_user(); }

int getpwnam_r(const char *name, struct passwd *pw, char *buf, size_t size, struct passwd **result)
{
    (void)name;
    return copy_user(pw, buf, size, result);
}

int getpwuid_r(uid_t uid, struct passwd *pw, char *buf, size_t size, struct passwd **result)
{
    (void)uid;
    return copy_user(pw, buf, size, result);
}

static int same(long want, long have)
{
    if (want == -1 || want == have) return 0;
    errno = EPERM;
    return -1;
}

int setuid(uid_t uid) { return same(uid, getuid()); }
int seteuid(uid_t uid) { return same(uid, geteuid()); }
int setgid(gid_t gid) { return same(gid, getgid()); }
int setegid(gid_t gid) { return same(gid, getegid()); }
int setreuid(uid_t r, uid_t e) { return same(r, getuid()) | same(e, geteuid()); }
int setregid(gid_t r, gid_t e) { return same(r, getgid()) | same(e, getegid()); }
int setresuid(uid_t r, uid_t e, uid_t s) { return same(r, getuid()) | same(e, geteuid()) | same(s, geteuid()); }
int setresgid(gid_t r, gid_t e, gid_t s) { return same(r, getgid()) | same(e, getegid()) | same(s, getegid()); }
int setgroups(size_t count, const gid_t *list) { (void)count, (void)list; return 0; }
int initgroups(const char *user, gid_t group) { (void)user, (void)group; return 0; }

/* Android's own C library never makes the plain accept system call, so the
 * sandbox does not allow it. accept4 is the same thing with a flags argument.
 * (Called directly: musl's accept4() hands a call without flags to accept().) */
int accept(int fd, struct sockaddr *address, socklen_t *length)
{
    return (int)syscall(SYS_accept4, fd, address, length, 0);
}

static int listed;
void setpwent(void) { listed = 0; }
void endpwent(void) { listed = 0; }
struct passwd *getpwent(void) { return listed++ ? NULL : the_user(); }

/* When Android's sandbox does kill a program for a system call, say which
 * one: otherwise all there is to go on is exit status 159. */
static void blocked_syscall(int sig, siginfo_t *info, void *context)
{
    (void)sig, (void)context;
    char line[64];
    int n = snprintf(line, sizeof line, "blocked by Android: system call %d\n", info->si_syscall);
    if (write(2, line, (size_t)n) < 0) { /* nothing to be done */ }
    _exit(159);
}

__attribute__((constructor)) static void report_blocked_syscalls(void)
{
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = blocked_syscall;
    sa.sa_flags = SA_SIGINFO;
    sigaction(SIGSYS, &sa, NULL);
}
