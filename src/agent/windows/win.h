#ifndef LAB_AGENT_WIN_H
#define LAB_AGENT_WIN_H

#include <windows.h>

/* UTF-8 -> UTF-16, allocated; NULL on failure. */
wchar_t *win_widen(const char *s);

/* One command line for CreateProcess from an argv, quoted so the program's
 * C runtime splits it back into exactly these arguments. Allocated. */
wchar_t *win_command_line(char *const *argv);

/* Text for GetLastError(), in a static buffer. */
const char *win_error(DWORD code);

#endif
