/* Signs each line of its input (bench/host_tests.sh compares with Python's hmac) */
#include "office_sign.h"
#include <stdio.h>
#include <string.h>
int main(void)
{
    char line[400], sig[65];
    while (fgets(line, sizeof(line), stdin)) {
        line[strcspn(line, "\n")] = '\0';
        if (!office_sign(line, sig)) return 1;
        puts(sig);
    }
    return 0;
}
