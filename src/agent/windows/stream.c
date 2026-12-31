/* The Windows side of `lab-agent stream`: see ../stream.c.
 *
 * The command runs in a job object that goes when this process
 * does, so ending the stream for any reason ends everything it started.
 */
#include "../agent.h"
#include "win.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define KEEPALIVE_MS 20000

int stream_spawn(const chan_t *control, int argc, char **argv)
{
    (void)control; /* handles are not inherited */
    char self[MAX_PATH];
    DWORD n = GetModuleFileNameA(NULL, self, sizeof self);
    if (n == 0 || n >= sizeof self) return 0;

    char **words = calloc((size_t)argc + 3, sizeof *words);
    if (!words) return 0;
    words[0] = self;
    words[1] = "stream";
    for (int i = 0; i < argc; i++) words[i + 2] = argv[i];
    wchar_t *line = win_command_line(words);
    free(words);
    if (!line) return 0;

    STARTUPINFOW si = {.cb = sizeof si};
    PROCESS_INFORMATION pi;
    BOOL ok = CreateProcessW(NULL, line, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi);
    free(line);
    if (!ok) return 0;
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return 1;
}

static chan_t *chan;
static CRITICAL_SECTION sending; /* frames come from three threads */

static int send_frame(int type, const void *data, size_t len)
{
    EnterCriticalSection(&sending);
    int rc = stream_send(chan, type, data, len);
    LeaveCriticalSection(&sending);
    return rc;
}

struct output {
    HANDLE pipe;
    int type;
};

static DWORD WINAPI pump(void *arg)
{
    struct output *o = arg;
    static __thread char data[STREAM_DATA_MAX];
    DWORD n;
    while (ReadFile(o->pipe, data, sizeof data, &n, NULL) && n > 0)
        if (send_frame(o->type, data, n) != CHAN_OK) ExitProcess(1); /* takes the job with it */
    return 0;
}

struct ending {
    HANDLE threads[2], process;
};

/* Once both outputs are closed and the command has exited, report and go. */
static DWORD WINAPI finish(void *arg)
{
    struct ending *e = arg;
    DWORD code = 1;
    WaitForMultipleObjects(2, e->threads, TRUE, INFINITE);
    WaitForSingleObject(e->process, INFINITE);
    GetExitCodeProcess(e->process, &code);
    EnterCriticalSection(&sending);
    stream_end(chan, (int)code);
    ExitProcess(0);
}

static int fail(chan_t *ch, const char *what, DWORD err, int status)
{
    stream_message(ch, "lab-agent: %s: %s\n", what, win_error(err));
    stream_end(ch, status);
    return 1;
}

int stream_run(chan_t *ch, const char *device, const char *test, const char *stream, char **cmd, const char *size,
               const char *term)
{
    chan = ch;
    InitializeCriticalSection(&sending);

    (void)term;
    if (size) {
        stream_message(ch, "lab-agent: no terminal on Windows: use `lab exec`\n");
        stream_end(ch, 126);
        return 1;
    }

    /* The command must not inherit the connection, or it would keep it open. */
    SetHandleInformation((HANDLE)(SOCKET)ch->fd, HANDLE_FLAG_INHERIT, 0);

    char self[MAX_PATH];
    if (!strcmp(cmd[0], "lab-agent")) {
        DWORD n = GetModuleFileNameA(NULL, self, sizeof self);
        if (n > 0 && n < sizeof self) cmd[0] = self;
    }
    wchar_t *line = win_command_line(cmd);
    if (!line) return fail(ch, "malformed command", ERROR_INVALID_PARAMETER, 126);

    const char *home = getenv("USERPROFILE");
    if (home) SetCurrentDirectoryA(home);
    SetEnvironmentVariableA("LAB_DEVICE", device);
    SetEnvironmentVariableA("LAB_TEST_ID", test);
    SetEnvironmentVariableA("LAB_EXEC_ID", stream);

    SECURITY_ATTRIBUTES inherit = {.nLength = sizeof inherit, .bInheritHandle = TRUE};
    HANDLE in_r, in_w, out_r, out_w, err_r, err_w;
    if (!CreatePipe(&in_r, &in_w, &inherit, 0) || !CreatePipe(&out_r, &out_w, &inherit, 0) ||
        !CreatePipe(&err_r, &err_w, &inherit, 0))
        return fail(ch, "cannot create a pipe", GetLastError(), 126);
    SetHandleInformation(in_w, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(out_r, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(err_r, HANDLE_FLAG_INHERIT, 0);

    HANDLE job = CreateJobObjectW(NULL, NULL);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits = {0};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!job || !SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof limits))
        return fail(ch, "cannot create a job object", GetLastError(), 126);

    STARTUPINFOW si = {.cb = sizeof si, .dwFlags = STARTF_USESTDHANDLES};
    si.hStdInput = in_r;
    si.hStdOutput = out_w;
    si.hStdError = err_w;
    PROCESS_INFORMATION pi;
    /* Suspended, so it is in the job before it can start anything itself. */
    if (!CreateProcessW(NULL, line, NULL, NULL, TRUE, CREATE_SUSPENDED | CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) {
        DWORD err = GetLastError();
        return fail(ch, cmd[0], err, err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND ? 127 : 126);
    }
    if (!AssignProcessToJobObject(job, pi.hProcess)) {
        DWORD err = GetLastError();
        TerminateProcess(pi.hProcess, 1);
        return fail(ch, "cannot put the command in a job", err, 126);
    }
    CloseHandle(in_r);
    CloseHandle(out_w);
    CloseHandle(err_w);
    ResumeThread(pi.hThread);

    static struct output outputs[2];
    static struct ending ending;
    outputs[0] = (struct output){out_r, STREAM_STDOUT};
    outputs[1] = (struct output){err_r, STREAM_STDERR};
    ending.threads[0] = CreateThread(NULL, 0, pump, &outputs[0], 0, NULL);
    ending.threads[1] = CreateThread(NULL, 0, pump, &outputs[1], 0, NULL);
    ending.process = pi.hProcess;
    if (!ending.threads[0] || !ending.threads[1] || !CreateThread(NULL, 0, finish, &ending, 0, NULL)) return 1;

    /* This thread carries the command's input, and notices the connection
     * closing. Returning ends the process, and the job with it. */
    static uint8_t data[NOISE_FRAME_MAX];
    for (;;) {
        size_t len;
        int rc = chan_recv(ch, data, &len, KEEPALIVE_MS);
        if (rc == CHAN_CLOSED) return 1;
        if (rc == CHAN_TIMEOUT) {
            if (send_frame(STREAM_DATA, NULL, 0) != CHAN_OK) return 1;
            continue;
        }
        if (len < 1 || data[0] != STREAM_DATA || in_w == NULL) continue;
        DWORD wrote;
        if (len == 1 || !WriteFile(in_w, data + 1, (DWORD)(len - 1), &wrote, NULL)) {
            CloseHandle(in_w); /* the end of its input, or it stopped reading */
            in_w = NULL;
        }
    }
}
