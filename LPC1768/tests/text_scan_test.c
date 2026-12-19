/* text_scan against the C library's sscanf: every format the firmware uses, with real answers, every cut
 * of them, and random damage. argv: the firmware's sources, read to check that no other format is in use. */
#include "text_scan.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static long checks, failed;
static const char *const formats[] = {
    "%d %3s %d %d:%d:%d", "%d/%d/%d,%d:%d:%d", "%23s %19s", "+ICCID: %20s", "%15s", "+CSQ: %d,%d",
    "+IPADDR: %31s", "%d", "%8lx %8lx %lu %c %c %u t%2u", "%43s %u %1u %5u %1u", "%lu %8lx %8lx", "%u %u", "%u", "%1u %1u" };
#define NF (int)(sizeof(formats) / sizeof(formats[0]))
typedef struct { union { int i; unsigned u; unsigned long l; char s[64]; } v[7]; } out_t;

static int run(int lib, int f, const char *t, out_t *o)
{
    memset(o, 0x5A, sizeof(*o));
#define GO(...) (lib ? sscanf(t, formats[f], __VA_ARGS__) : text_scan(t, formats[f], __VA_ARGS__))
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wformat"
#pragma GCC diagnostic ignored "-Wformat-nonliteral"
    switch (f) {
    case 0: return GO(&o->v[0].i, o->v[1].s, &o->v[2].i, &o->v[3].i, &o->v[4].i, &o->v[5].i);
    case 1: return GO(&o->v[0].i, &o->v[1].i, &o->v[2].i, &o->v[3].i, &o->v[4].i, &o->v[5].i);
    case 2: return GO(o->v[0].s, o->v[1].s);
    case 3: case 4: case 6: return GO(o->v[0].s);
    case 5: return GO(&o->v[0].i, &o->v[1].i);
    case 7: return GO(&o->v[0].i);
    case 8: return GO(&o->v[0].l, &o->v[1].l, &o->v[2].l, o->v[3].s, o->v[4].s, &o->v[5].u, &o->v[6].u);
    case 9: return GO(o->v[0].s, &o->v[1].u, &o->v[2].u, &o->v[3].u, &o->v[4].u);
    case 10: return GO(&o->v[0].l, &o->v[1].l, &o->v[2].l);
    case 11: case 13: return GO(&o->v[0].u, &o->v[1].u);
    default: return GO(&o->v[0].u);
    }
#pragma GCC diagnostic pop
}
/* "0x" in front of a hex number is the one known difference: never written by the firmware or the office */
static int has_0x(const char *t)
{
    for (; *t; t++) if (*t == '0' && (t[1] == 'x' || t[1] == 'X')) return 1;
    return 0;
}
static void same(int f, const char *t)
{
    if (has_0x(t)) return;
    out_t a, b;
    int ra = run(1, f, t, &a), rb = run(0, f, t, &b);
    checks++;
    if (ra != rb || memcmp(&a, &b, sizeof(a)) != 0) {
        if (failed++ < 10) printf("DIFF \"%s\" on [%s]: library %d, text_scan %d\n", formats[f], t, ra, rb);
    }
}
static void check_sources(int argc, char **argv)
{
    int uses = 0;
    for (int i = 1; i < argc; i++) {
        FILE *fp = fopen(argv[i], "r");
        char line[1024];
        if (!fp) { printf("can't open %s\n", argv[i]); failed++; continue; }
        while (fgets(line, sizeof(line), fp)) {
            if (strstr(line, "sscanf(")) { printf("sscanf still used: %s", line); failed++; }
            char *p = strstr(line, "text_scan(");
            if (!p) continue;
            char *q = strchr(p, '"'), *e = q ? strchr(q + 1, '"') : NULL;
            int known = 0;
            if (e) { *e = '\0'; for (int f = 0; f < NF; f++) known |= !strcmp(q + 1, formats[f]); }
            uses++; checks++;
            if (!known) { printf("format not tested: %s\n", line); failed++; }
        }
        fclose(fp);
    }
    checks++;
    if (uses != 17) { printf("%d uses found, 17 expected: add new ones here\n", uses); failed++; }
}
int main(int argc, char **argv)
{
    static const char *const seeds[] = {
        "19 Dec 2026 03:12:45 GMT\r\n", " 7 Jan 2027 00:00:00", "26/12/19,08:41:05+22\"\r\n\r\nOK\r\n", "80/01/06,00:00:12+00\"",
        "8991710324928185042F airtelgprs.com\r\n", "89917103249281 bsnlnet", "+ICCID: 8991710324928185042F\r\n\r\nOK", "+ICCID: \r\nOK",
        "404450123456789\r\n\r\nOK\r\n", "+CSQ: 21,99\r\n", "+CSQ: 99,99\r\n\r\nOK\r\n", "+CSQ: 7", " 21,99", "+IPADDR: 100.83.12.7\r\n",
        "8A0F11C2 00190D1F 367187 D - 0\r\n", "8A0F11C2 00190D1F 0111000 I - 03 t41\r\n", "10.1.2.3 8080 1 00012 0\r\n", "FFFFFFFF 1 4294967295 F N 8", "8a0f11c2 00190d1f 367187 L", "187.127.175.183 80\r\n",
        "office.spatika.net", "367187 8A0F11C2 00190D1F\n", "NONE\n", "003 012\r\n", "", " ", "\r\n", "-5 +7", "-", "+", "- 5", "99999999999999999999999 1",
        "-99999999999999999999999 2", "2147483648 4294967296", "123456789ABCDEF0 55" };
    const int ns = sizeof(seeds) / sizeof(seeds[0]);
    check_sources(argc, argv);
    char t[96];
    for (int f = 0; f < NF; f++) {
        for (int s = 0; s < ns; s++) {
            const size_t n = strlen(seeds[s]);
            for (size_t cut = 0; cut <= n; cut++) { memcpy(t, seeds[s], cut); t[cut] = '\0'; same(f, t); same(f, seeds[s] + cut); }
        }
    }
    srand(1768);
    static const char soup[] = "0123456789abcdefABCDEF +-:/,.\r\n\tDINZg\"%";
    for (long r = 0; r < 3000000; r++) {
        int f = rand() % NF;
        snprintf(t, sizeof(t), "%s", seeds[rand() % ns]);
        size_t n = strlen(t);
        for (int k = rand() % 5; k > 0 && n; k--) t[rand() % n] = soup[rand() % (sizeof(soup) - 1)];
        if (rand() % 4 == 0) { n = rand() % 60; for (size_t i = 0; i < n; i++) t[i] = soup[rand() % (sizeof(soup) - 1)]; t[n] = '\0'; }
        same(f, t);
    }
    printf("%s: text_scan_test, %ld checks, %ld failed\n", failed ? "FAILED" : "ALL PASS", checks, failed);
    return failed != 0;
}
