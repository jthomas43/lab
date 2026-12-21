/* What this device is: the words the agent says in its hello. */
#include "../agent.h"
#include "win.h"

const char *platform_os(void)
{
    return "windows";
}

/* The machine's architecture, not this program's: an x86_64 agent may be
 * running on an ARM machine. */
const char *platform_arch(void)
{
    SYSTEM_INFO si;
    GetNativeSystemInfo(&si);
    return si.wProcessorArchitecture == PROCESSOR_ARCHITECTURE_AMD64 ? "x86_64"
         : si.wProcessorArchitecture == PROCESSOR_ARCHITECTURE_ARM64 ? "aarch64"
         : si.wProcessorArchitecture == PROCESSOR_ARCHITECTURE_INTEL ? "x86"
         : "unknown";
}
