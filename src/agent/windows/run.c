/* lab-agent run: start a command tagged with the test it belongs to.
 *
 * The commander sends the command as one hex word (the arguments joined by
 * NUL bytes), so a shell between the caller and the agent has nothing to
 * expand, split or quote. The tags go into the environment, which children
 * inherit; `lab-agent kill` finds them there.
 *
 * Windows cannot replace a process with another, so unlike on Linux the agent
 * stays as the command's parent and passes its exit status on.
 *
 * The command runs in a job object that is torn down when the agent exits,
 * so nothing it started outlives it. That is stricter than on Linux, where a
 * background process lives until the test ends, and it is deliberate: the
 * tags alone cannot be trusted here, because programs built on the
 * MSYS/Cygwin runtime (everything in Git Bash) start each other with an
 * environment `lab-agent kill` cannot see. Killing the tagged command makes
 * the agent exit, and the job takes the rest of the tree with it.
 */
#include "../agent.h"
#include "win.h"

#include <stdio.h>
#include <string.h>

static BOOL WINAPI ignore_ctrl(DWORD type)
{
    (void)type;
    return TRUE; /* the command gets the same Ctrl-C and decides for itself */
}

static int usage(void)
{
    fprintf(stderr, "usage: lab-agent run [--test ID] [--exec ID] [--device ID] (HEX | -- COMMAND [ARG...])\n");
    return 2;
}

int run_main(int argc, char **argv)
{
    static const struct { const char *flag, *var; } tags[] = {
        {"--test", "LAB_TEST_ID"}, {"--exec", "LAB_EXEC_ID"}, {"--device", "LAB_DEVICE"},
    };
    int i = 0;
    while (i + 1 < argc) {
        size_t t = 0;
        while (t < 3 && strcmp(argv[i], tags[t].flag)) t++;
        if (t == 3) break;
        if (!SetEnvironmentVariableA(tags[t].var, argv[i + 1])) {
            fprintf(stderr, "lab-agent: run: cannot set %s: %s\n", tags[t].var, win_error(GetLastError()));
            return 1;
        }
        i += 2;
    }

    char **cmd;
    if (i < argc && !strcmp(argv[i], "--")) {
        cmd = argv + i + 1; /* typed by hand on the device */
        if (!cmd[0]) return usage();
    } else if (i == argc - 1) {
        cmd = decode_argv(argv[i]);
        if (!cmd) {
            fprintf(stderr, "lab-agent: run: malformed command\n");
            return 2;
        }
    } else {
        return usage();
    }

    wchar_t *line = win_command_line(cmd);
    if (!line) {
        fprintf(stderr, "lab-agent: run: malformed command\n");
        return 2;
    }

    STARTUPINFOW si = {.cb = sizeof si, .dwFlags = STARTF_USESTDHANDLES};
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    si.hStdOutput = GetStdHandle(STD_OUTPUT_HANDLE);
    si.hStdError = GetStdHandle(STD_ERROR_HANDLE);
    PROCESS_INFORMATION pi;
    SetConsoleCtrlHandler(ignore_ctrl, TRUE);
    HANDLE job = CreateJobObjectW(NULL, NULL);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits = {0};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!job || !SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof limits)) {
        fprintf(stderr, "lab-agent: run: cannot create a job object: %s\n", win_error(GetLastError()));
        return 1;
    }
    /* Suspended, so it is in the job before it can start anything itself. */
    if (!CreateProcessW(NULL, line, NULL, NULL, TRUE, CREATE_SUSPENDED, NULL, NULL, &si, &pi)) {
        DWORD err = GetLastError();
        fprintf(stderr, "lab-agent: run: %s: %s\n", cmd[0], win_error(err));
        return err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND ? 127 : 126;
    }
    if (!AssignProcessToJobObject(job, pi.hProcess)) {
        fprintf(stderr, "lab-agent: run: cannot put the command in a job: %s\n", win_error(GetLastError()));
        TerminateProcess(pi.hProcess, 1);
        return 1;
    }
    ResumeThread(pi.hThread);
    DWORD code = 1;
    WaitForSingleObject(pi.hProcess, INFINITE);
    GetExitCodeProcess(pi.hProcess, &code);
    return (int)code;
}
