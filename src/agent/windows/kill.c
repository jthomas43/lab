/* Stop every process the agent started for a test, for one command of a
 * test, or for this device at all, wherever it has ended up in the process
 * tree.
 *
 * As on Linux the tags are found in each process's environment. Windows has
 * no call for reading another process's environment, so it is read out of
 * the target's memory: PEB -> process parameters -> environment block. The
 * offsets are those of 64-bit Windows, unchanged since Vista.
 */
#include "../agent.h"
#include "win.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <tlhelp32.h>
#include <winternl.h>

#ifndef _WIN64
#error "the process parameter offsets below are for 64-bit Windows"
#endif

#define PEB_PROCESS_PARAMETERS 0x20
#define PARAMS_ENVIRONMENT 0x80
#define PARAMS_ENVIRONMENT_SIZE 0x3f0
#define MAX_ENVIRONMENT (8u << 20)
#define MAX_TAGS 2

static int read_at(HANDLE process, ULONG_PTR address, void *out, SIZE_T size)
{
    SIZE_T got = 0;
    return ReadProcessMemory(process, (LPCVOID)address, out, size, &got) && got == size;
}

/* True if every tag (L"NAME=value") is an entry of the process's environment. */
static int tagged(HANDLE process, wchar_t tags[][96], int ntags)
{
    PROCESS_BASIC_INFORMATION basic;
    ULONG_PTR params, env;
    SIZE_T size;
    if (NtQueryInformationProcess(process, ProcessBasicInformation, &basic, sizeof basic, NULL) != 0) return 0;
    if (!read_at(process, (ULONG_PTR)basic.PebBaseAddress + PEB_PROCESS_PARAMETERS, &params, sizeof params) ||
        !read_at(process, params + PARAMS_ENVIRONMENT, &env, sizeof env) ||
        !read_at(process, params + PARAMS_ENVIRONMENT_SIZE, &size, sizeof size))
        return 0;
    if (size < sizeof(wchar_t) || size > MAX_ENVIRONMENT) return 0;

    size_t chars = size / sizeof(wchar_t);
    wchar_t *block = malloc((chars + 1) * sizeof *block);
    if (!block) return 0;
    int found = 0;
    if (read_at(process, env, block, chars * sizeof *block)) {
        block[chars] = L'\0';
        for (int t = 0; t < ntags; t++)
            for (wchar_t *p = block; p < block + chars && *p; p += wcslen(p) + 1)
                if (!wcscmp(p, tags[t])) {
                    found++;
                    break;
                }
    }
    free(block);
    return found == ntags;
}

/* Terminate every tagged process but ourselves; returns how many, or -1. */
static int terminate_tagged(wchar_t tags[][96], int ntags)
{
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return -1;
    DWORD self = GetCurrentProcessId();
    int count = 0;
    PROCESSENTRY32W entry = {.dwSize = sizeof entry};
    for (BOOL more = Process32FirstW(snap, &entry); more; more = Process32NextW(snap, &entry)) {
        if (entry.th32ProcessID == self) continue;
        HANDLE process = OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_VM_READ | PROCESS_TERMINATE, FALSE,
                                     entry.th32ProcessID);
        if (!process) continue; /* someone else's, or already gone */
        if (tagged(process, tags, ntags) && TerminateProcess(process, 1)) count++;
        CloseHandle(process);
    }
    CloseHandle(snap);
    return count;
}

int kill_main(int argc, char **argv)
{
    wchar_t tags[MAX_TAGS][96];
    int ntags = 0;

    for (int i = 0; i < argc; i++) {
        const char *var = !strcmp(argv[i], "--test") ? "LAB_TEST_ID"
                        : !strcmp(argv[i], "--exec") ? "LAB_EXEC_ID"
                        : !strcmp(argv[i], "--device") ? "LAB_DEVICE"
                        : NULL;
        if (var && i + 1 < argc && ntags < MAX_TAGS) {
            if (strlen(var) + strlen(argv[i + 1]) + 2 > 96) {
                fprintf(stderr, "lab-agent: kill: id too long\n");
                return 2;
            }
            swprintf(tags[ntags++], 96, L"%hs=%hs", var, argv[i + 1]);
            i++;
        } else if (!strcmp(argv[i], "--grace") && i + 1 < argc) {
            i++; /* accepted for compatibility: Windows has no polite signal to wait out */
        } else {
            ntags = 0;
            break;
        }
    }
    if (ntags == 0) {
        fprintf(stderr, "lab-agent: kill: bad arguments\n");
        return 2;
    }

    /* Repeat until a pass finds nothing: a process may have started a child
     * between being listed and being terminated. */
    for (int pass = 0; pass < 20; pass++) {
        int n = terminate_tagged(tags, ntags);
        if (n < 0) {
            fprintf(stderr, "lab-agent: kill: cannot list processes: %s\n", win_error(GetLastError()));
            return 1;
        }
        if (n == 0) break;
        Sleep(50);
    }
    return 0;
}
