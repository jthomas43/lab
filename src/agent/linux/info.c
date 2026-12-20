/* lab-agent info: describe this device as one line of JSON. */
#include "../agent.h"

#include <stdio.h>
#include <string.h>
#include <sys/sysinfo.h>
#include <sys/utsname.h>
#include <unistd.h>

/* The value of the first line of `path` starting with `key`, after any of the
 * characters in `sep`, without surrounding quotes or the newline. */
static const char *file_value(const char *path, const char *key, const char *sep, char *out, size_t size)
{
    FILE *f = fopen(path, "r");
    if (!f) return NULL;
    char line[512];
    const char *found = NULL;
    while (!found && fgets(line, sizeof line, f)) {
        if (strncmp(line, key, strlen(key))) continue;
        char *v = line + strlen(key);
        v += strspn(v, sep);
        v[strcspn(v, "\n")] = '\0';
        size_t n = strlen(v);
        if (n >= 2 && v[0] == '"' && v[n - 1] == '"') {
            v[n - 1] = '\0';
            v++;
        }
        snprintf(out, size, "%s", v);
        found = out;
    }
    fclose(f);
    return found;
}

/* An Android system property, by way of the getprop tool: the agent is linked
 * statically and cannot use Android's own C library to ask. */
static const char *android_prop(const char *name, char *out, size_t size)
{
    char command[128];
    snprintf(command, sizeof command, "/system/bin/getprop %s 2>/dev/null", name);
    FILE *f = popen(command, "r");
    if (!f) return NULL;
    const char *found = fgets(out, (int)size, f) ? out : NULL;
    pclose(f);
    if (!found) return NULL;
    out[strcspn(out, "\r\n")] = '\0';
    return *out ? out : NULL;
}

static int is_android(void)
{
    return access("/system/bin/app_process", F_OK) == 0;
}

const char *platform_os(void)
{
    return is_android() ? "android" : "linux";
}

const char *platform_arch(void)
{
    static struct utsname u;
    return uname(&u) == 0 ? u.machine : "unknown";
}

int info_main(int argc, char **argv)
{
    (void)argc, (void)argv;
    struct utsname u;
    struct sysinfo si;
    char os_version[256], cpu_model[256];
    int have_uname = uname(&u) == 0;
    int android = is_android();

    putchar('{');
    json_string("agent", LAB_AGENT_VERSION);
    putchar(',');
    json_string("os", android ? "android" : "linux");
    putchar(',');
    const char *version, *cpu;
    if (android) {
        char release[64], model[128];
        const char *r = android_prop("ro.build.version.release", release, sizeof release);
        const char *m = android_prop("ro.product.model", model, sizeof model);
        snprintf(os_version, sizeof os_version, "Android %s%s%s%s", r ? r : "?", m ? " (" : "", m ? m : "", m ? ")" : "");
        version = os_version;
        cpu = android_prop("ro.soc.model", cpu_model, sizeof cpu_model);
        if (!cpu) cpu = file_value("/proc/cpuinfo", "Hardware", " \t:", cpu_model, sizeof cpu_model);
    } else {
        version = file_value("/etc/os-release", "PRETTY_NAME", "=", os_version, sizeof os_version);
        cpu = file_value("/proc/cpuinfo", "model name", " \t:", cpu_model, sizeof cpu_model);
    }
    json_string("os_version", version);
    putchar(',');
    json_string("kernel", have_uname ? u.release : NULL);
    putchar(',');
    json_string("arch", have_uname ? u.machine : NULL);
    putchar(',');
    json_string("hostname", have_uname ? u.nodename : NULL);
    putchar(',');
    json_string("cpu_model", cpu);
    printf(",\"cpus\":%ld", sysconf(_SC_NPROCESSORS_ONLN));
    if (sysinfo(&si) == 0)
        printf(",\"mem_bytes\":%llu", (unsigned long long)si.totalram * si.mem_unit);
    else
        printf(",\"mem_bytes\":null");
    puts("}");
    return 0;
}
