/* 7.07: every packed log text gives the same line as the plain one, through storage_log.c's own
 * format_log_line (taken by host_tests.sh); cut or odd texts never run past the line or the table. */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define LOG_PACKED 1
#include "log_line.inc"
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
        if (strlen(texts[i].packed) >= strlen(texts[i].plain) + 2) { failed++; printf("longer: %s\n", texts[i].plain); }
    }
    /* A modem reply with bytes over 0x7E is not a packed text: dropped from the line, as before */
    format_log_line(a, sizeof(a), "t", "AT", "\x80OK\xFF\r\n+CSQ: 7");
    checks++; if (strcmp(a, "[t] [AT] OK +CSQ: 7\r\n") != 0) { failed++; printf("reply: %s\n", a); }
    srand(845);
    for (int r = 0; r < 300000; r++) {                              /* any bytes at all after the mark */
        char t[400]; int n = rand() % 399; t[0] = 1;
        for (int i = 1; i <= n; i++) t[i] = (char)(1 + rand() % 255);
        t[n + 1 > 399 ? 399 : n + 1] = '\0';
        size_t size = 40 + (size_t)(rand() % 217);
        int len = format_log_line(b, size, "t", "X", t);
        checks++; if (len <= 0 || (size_t)len >= size || b[len] != '\0') failed++;
    }
    printf("%s: log_pack_test, %d texts, %ld checks, %ld failed\n", failed || N < 100 ? "FAILED" : "ALL PASS", N, checks, failed);
    return failed || N < 100;
}
