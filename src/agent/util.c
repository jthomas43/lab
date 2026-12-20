/* Helpers shared by the agent's commands on every platform. */
#include "agent.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int hexval(int c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

char **decode_argv(const char *hex)
{
    size_t len = strlen(hex) / 2;
    if (len == 0 || strlen(hex) % 2) return NULL;
    char *buf = malloc(len + 1);
    if (!buf) return NULL;
    size_t count = 1;
    for (size_t i = 0; i < len; i++) {
        int hi = hexval(hex[2 * i]), lo = hexval(hex[2 * i + 1]);
        if (hi < 0 || lo < 0) return NULL;
        buf[i] = (char)(hi << 4 | lo);
        if (!buf[i]) count++;
    }
    buf[len] = '\0';
    char **argv = calloc(count + 1, sizeof *argv);
    if (!argv) return NULL;
    char *p = buf;
    for (size_t k = 0; k < count; k++) {
        argv[k] = p;
        p += strlen(p) + 1;
    }
    return argv;
}

void json_string(const char *key, const char *s)
{
    printf("\"%s\":", key);
    if (!s || !*s) {
        fputs("null", stdout);
        return;
    }
    putchar('"');
    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;
        if (c == '"' || c == '\\') printf("\\%c", c);
        else if (c < 0x20) printf("\\u%04x", c);
        else putchar(c);
    }
    putchar('"');
}
