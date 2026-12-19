/* See text_scan.h. Pure text handling: host-tested against the C library's sscanf (tests/text_scan_test.c) */
#include "text_scan.h"
#include <limits.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>

static bool is_space(char c)
{
    return c == ' ' || (c >= '\t' && c <= '\r');
}

static int digit_of(char c, int base)
{
    int v = (c >= '0' && c <= '9') ? c - '0' :
            (c >= 'a' && c <= 'f') ? c - 'a' + 10 :
            (c >= 'A' && c <= 'F') ? c - 'A' + 10 : 99;
    return v < base ? v : -1;
}

int text_scan(const char *s, const char *fmt, ...)
{
    va_list ap;
    int got = 0;
    bool ended = false;     /* The text ran out where a value was wanted */

    va_start(ap, fmt);
    for (; *fmt; fmt++) {
        if (is_space(*fmt)) {
            while (is_space(*s)) s++;
            continue;
        }
        if (*fmt != '%') {
            if (*s != *fmt) {
                ended = (*s == '\0');
                break;
            }
            s++;
            continue;
        }
        fmt++;
        int width = 0;
        while (*fmt >= '0' && *fmt <= '9') {
            width = width * 10 + (*fmt++ - '0');
        }
        if (width == 0) {
            width = INT_MAX;
        }
        const bool is_long = (*fmt == 'l');
        if (is_long) {
            fmt++;
        }
        if (*fmt != 'c') {
            while (is_space(*s)) s++;
        }
        if (*s == '\0') {
            ended = true;
            break;
        }
        if (*fmt == 'c') {
            *va_arg(ap, char *) = *s++;
        } else if (*fmt == 's') {
            char *out = va_arg(ap, char *);
            while (*s && !is_space(*s) && width-- > 0) {
                *out++ = *s++;
            }
            *out = '\0';
        } else if (*fmt == 'd' || *fmt == 'u' || *fmt == 'x') {
            const unsigned base = (*fmt == 'x') ? 16U : 10U;
            bool minus = false, over = false;
            unsigned long v = 0;
            int d, digits = 0;
            if (*s == '-' || *s == '+') {
                minus = (*s++ == '-');
                width--;
            }
            while (width > 0 && (d = digit_of(*s, (int)base)) >= 0) {
                if (v > (ULONG_MAX - (unsigned long)d) / base) {
                    over = true;
                }
                v = v * base + (unsigned long)d;
                digits++;
                width--;
                s++;
            }
            if (digits == 0) {
                break;
            }
            if (*fmt == 'd') {
                const unsigned long most = (unsigned long)LONG_MAX + (minus ? 1UL : 0UL);
                if (over || v > most) {
                    v = most;
                }
                v = minus ? 0UL - v : v;
            } else {
                v = over ? ULONG_MAX : minus ? 0UL - v : v;
            }
            if (is_long) {
                *va_arg(ap, unsigned long *) = v;
            } else {
                *va_arg(ap, unsigned int *) = (unsigned int)v;
            }
        } else {
            break;      /* A format this function doesn't know: nothing more is read */
        }
        got++;
    }
    va_end(ap);
    return (got == 0 && ended) ? -1 : got;
}
