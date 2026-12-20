#include "win.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

wchar_t *win_widen(const char *s)
{
    int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, NULL, 0);
    if (n <= 0) return NULL;
    wchar_t *w = malloc((size_t)n * sizeof *w);
    if (w) MultiByteToWideChar(CP_UTF8, 0, s, -1, w, n);
    return w;
}

/* Plain words are left bare, because cmd.exe does not recognise a quoted "/c".
 * Anything else is quoted, including glob characters: programs built on the
 * MSYS/Cygwin runtime (Git's sh, for one) expand those in unquoted arguments. */
wchar_t *win_command_line(char *const *argv)
{
    size_t cap = 1;
    for (int i = 0; argv[i]; i++) cap += 2 * strlen(argv[i]) + 3;
    wchar_t *line = malloc(cap * sizeof *line), *out = line;
    if (!line) return NULL;

    for (int i = 0; argv[i]; i++) {
        wchar_t *arg = win_widen(argv[i]);
        if (!arg) {
            free(line);
            return NULL;
        }
        if (i) *out++ = L' ';
        if (*arg && !wcspbrk(arg, L" \t\n\v\"*?[]{}~'")) {
            for (const wchar_t *p = arg; *p; p++) *out++ = *p;
            free(arg);
            continue;
        }
        *out++ = L'"';
        for (const wchar_t *p = arg;; p++) {
            size_t slashes = 0;
            while (*p == L'\\') p++, slashes++;
            if (!*p) { /* backslashes before the closing quote must be doubled */
                for (size_t k = 0; k < 2 * slashes; k++) *out++ = L'\\';
                break;
            }
            if (*p == L'"') slashes = 2 * slashes + 1; /* and so must those before a literal quote */
            for (size_t k = 0; k < slashes; k++) *out++ = L'\\';
            *out++ = *p;
        }
        *out++ = L'"';
        free(arg);
    }
    *out = L'\0';
    return line;
}

const char *win_error(DWORD code)
{
    static char text[256];
    DWORD n = FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, NULL, code, 0, text,
                             sizeof text, NULL);
    while (n > 0 && (text[n - 1] == '\n' || text[n - 1] == '\r' || text[n - 1] == '.')) text[--n] = '\0';
    if (n == 0) snprintf(text, sizeof text, "error %lu", (unsigned long)code);
    return text;
}
