/* What this device is: the words the agent says in its hello. */
#include "../agent.h"

#include <sys/utsname.h>
#include <unistd.h>

const char *platform_os(void)
{
    return access("/system/bin/app_process", F_OK) == 0 ? "android" : "linux";
}

const char *platform_arch(void)
{
    static struct utsname u;
    return uname(&u) == 0 ? u.machine : "unknown";
}
