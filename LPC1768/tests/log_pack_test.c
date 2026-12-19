/* 7.07: every packed log text gives the same line as the plain one, through storage_log.c's own
 * format_log_line (taken by host_tests.sh); cut or odd texts never run past the line or the table. */
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define LOG_PACKED 1
/* snprintf_packed: catches the format it hands on */
static int s_suspended;
static char s_format[400];
static void vTaskSuspendAll(void) { s_suspended++; }
static void xTaskResumeAll(void) { s_suspended--; }
static int caught(char *out, size_t size, const char *format, va_list ap)
{
    strcpy(s_format, format);
    if (s_suspended != 1) strcpy(s_format, "NOT SUSPENDED");
    return size ? vsnprintf(out, size, format, ap) : 0;
}
#define vsnprintf caught
#include "log_line.inc"
#undef vsnprintf
static const struct { const char *plain, *packed; } texts[] = {
#include "log_pack_texts.inc"
};
#define N (int)(sizeof(texts) / sizeof(texts[0]))
int main(void)
{
    long checks = 0, failed = 0;
    char a[256], b[256];
    for (int i = 0; i < N; i++) {
        for (size_t size = 60; size <= sizeof(a); size += 7) {      /* cut short too: the "..." ending */
            int x = format_log_line(a, size, "2026-12-19 08:51:06 +12s", "ERROR", texts[i].plain);
            int y = format_log_line(b, size, "2026-12-19 08:51:06 +12s", "ERROR", texts[i].packed);
            checks++;
            if (x != y || x <= 0 || strcmp(a, b) != 0) { failed++; printf("DIFF: %s\n", texts[i].plain); }
        }
        checks++;
        if (strlen(texts[i].plain) < LOG_PACK_FORMAT) {             /* as a format: exactly the same text */
            snprintf_packed(a, 0, texts[i].packed);
            checks++; if (strcmp(s_format, texts[i].plain) != 0) { failed++; printf("FORMAT: %s\n", texts[i].plain); }
        }
        if (strchr(texts[i].plain, '%') && strlen(texts[i].plain) >= LOG_PACK_FORMAT) { failed++; printf("too long: %s\n", texts[i].plain); }
        checks++;
        if (strlen(texts[i].packed) >= strlen(texts[i].plain) + 2) { failed++; printf("longer: %s\n", texts[i].plain); }
    }
    /* A modem reply with bytes over 0x7E is not a packed text: dropped from the line, as before */
    format_log_line(a, sizeof(a), "t", "AT", "\x80OK\xFF\r\n+CSQ: 7");
    checks++; if (strcmp(a, "[t] [AT] OK +CSQ: 7\r\n") != 0) { failed++; printf("reply: %s\n", a); }
    checks++; if (snprintf_packed(a, 8, "\001%s=%d %ld", "ab", 5, -70000L) != 11 || strcmp(a, "ab=5 -7") != 0 || s_suspended) { failed++; printf("values: %s\n", a); }
    srand(845);
    for (int r = 0; r < 300000; r++) {                              /* any bytes at all after the mark */
        char t[400]; int n = rand() % 399; t[0] = 1;
        for (int i = 1; i <= n; i++) t[i] = (char)(1 + rand() % 255);
        t[n + 1 > 399 ? 399 : n + 1] = '\0';
        size_t size = 40 + (size_t)(rand() % 217);
        int len = format_log_line(b, size, "t", "X", t);
        checks++; if (len <= 0 || (size_t)len >= size || b[len] != '\0') failed++;
        snprintf_packed(b, 0, t);
        checks++; if (strlen(s_format) >= LOG_PACK_FORMAT) failed++;
    }
    printf("%s: log_pack_test, %d texts, %ld checks, %ld failed\n", failed || N < 100 ? "FAILED" : "ALL PASS", N, checks, failed);
    return failed || N < 100;
}
