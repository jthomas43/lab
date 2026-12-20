/* lab-agent info: describe this device as one line of JSON. */
#include "../agent.h"
#include "win.h"

#include <stdio.h>
#include <string.h>

/* GetVersionEx reports Windows 8 to programs without a manifest; this does not lie. */
NTSYSAPI LONG NTAPI RtlGetVersion(OSVERSIONINFOW *info);

#define CURRENT_VERSION "SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion"
#define CPU0 "HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0"

static const char *reg_string(const char *key, const char *name, char *out, DWORD size)
{
    return RegGetValueA(HKEY_LOCAL_MACHINE, key, name, RRF_RT_REG_SZ, NULL, out, &size) == ERROR_SUCCESS ? out : NULL;
}

static const char *native_arch(void)
{
    SYSTEM_INFO si;
    GetNativeSystemInfo(&si);
    return si.wProcessorArchitecture == PROCESSOR_ARCHITECTURE_AMD64 ? "x86_64"
         : si.wProcessorArchitecture == PROCESSOR_ARCHITECTURE_ARM64 ? "aarch64"
         : si.wProcessorArchitecture == PROCESSOR_ARCHITECTURE_INTEL ? "x86"
         : NULL;
}

const char *platform_os(void)
{
    return "windows";
}

const char *platform_arch(void)
{
    const char *arch = native_arch();
    return arch ? arch : "unknown";
}

int info_main(int argc, char **argv)
{
    (void)argc, (void)argv;
    OSVERSIONINFOW v = {.dwOSVersionInfoSize = sizeof v};
    RtlGetVersion(&v);
    DWORD patch = 0, patch_size = sizeof patch;
    RegGetValueA(HKEY_LOCAL_MACHINE, CURRENT_VERSION, "UBR", RRF_RT_REG_DWORD, NULL, &patch, &patch_size);

    /* The registry still says "Windows 10" on Windows 11; the build number tells them apart. */
    char product[128], display[64], os_version[256], kernel[64], cpu_model[256], hostname[256];
    const char *name = reg_string(CURRENT_VERSION, "ProductName", product, sizeof product);
    const char *release = reg_string(CURRENT_VERSION, "DisplayVersion", display, sizeof display);
    if (!name) name = "Windows";
    if (v.dwBuildNumber >= 22000 && !strncmp(name, "Windows 10", 10))
        snprintf(os_version, sizeof os_version, "Windows 11%s", name + 10);
    else
        snprintf(os_version, sizeof os_version, "%s", name);
    if (release) snprintf(os_version + strlen(os_version), sizeof os_version - strlen(os_version), " %s", release);
    snprintf(kernel, sizeof kernel, "%lu.%lu.%lu.%lu", (unsigned long)v.dwMajorVersion,
             (unsigned long)v.dwMinorVersion, (unsigned long)v.dwBuildNumber, (unsigned long)patch);

    const char *arch = native_arch();

    DWORD hostname_size = sizeof hostname;
    if (!GetComputerNameExA(ComputerNameDnsHostname, hostname, &hostname_size)) hostname[0] = '\0';
    const char *model = reg_string(CPU0, "ProcessorNameString", cpu_model, sizeof cpu_model);
    if (model) { /* vendors pad the name with spaces */
        while (*model == ' ') model++;
        for (size_t n = strlen(model); n > 0 && model[n - 1] == ' '; n--) cpu_model[model - cpu_model + n - 1] = '\0';
    }
    MEMORYSTATUSEX mem = {.dwLength = sizeof mem};

    putchar('{');
    json_string("agent", LAB_AGENT_VERSION);
    putchar(',');
    json_string("os", "windows");
    putchar(',');
    json_string("os_version", os_version);
    putchar(',');
    json_string("kernel", kernel);
    putchar(',');
    json_string("arch", arch);
    putchar(',');
    json_string("hostname", hostname);
    putchar(',');
    json_string("cpu_model", model);
    printf(",\"cpus\":%lu", (unsigned long)GetActiveProcessorCount(ALL_PROCESSOR_GROUPS));
    if (GlobalMemoryStatusEx(&mem))
        printf(",\"mem_bytes\":%llu", (unsigned long long)mem.ullTotalPhys);
    else
        printf(",\"mem_bytes\":null");
    puts("}");
    return 0;
}
