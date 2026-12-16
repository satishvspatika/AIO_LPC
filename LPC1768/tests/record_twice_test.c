/* 7.06: a stored sample is used only when two $G replies agree (intermcu_protocol.c), and a web page is not
 * a delivery (sim7600_driver.c reply_is_web_page). The firmware's own code; see bench/host_tests.sh. */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#define FRAME_MAX_LEN 176
static volatile int s_record_state;
static char s_record_wanted[16] = "20261216101500";
static int s_record_fields[8];
static int asks;
static void hal_power_request_record(const char *t) { (void)t; asks++; }
#include "record_twice.inc"
#include "web_page.inc"
static int fails, checks;
#define CHECK(c) do { checks++; if (!(c)) { fails++; printf("FAIL line %d: %s\n", __LINE__, #c); } } while (0)

/* replies: rain tips of the 1st, 2nd.. reply; -1 = no such sample, -2 = this reply is lost. Each takes 8 polls */
static int run(const int *r, int n, int *rain, int *polls)
{
    asks = 1; s_record_have = false; s_record_polls = 0; s_record_state = 0;
    int answered = 0, due = 8;
    for (*polls = 1; *polls <= 150; (*polls)++) {
        if (asks > answered && --due <= 0) {
            int v = answered < n ? r[answered] : -2;
            answered++;
            due = 8;
            if (v >= 0) { for (int i = 0; i < 8; i++) s_record_fields[i] = 100 + i; s_record_fields[0] = v; s_record_state = 1; }
            else if (v == -1) s_record_state = -1;
        }
        int st = record_settled();
        if (st) { *rain = s_record_fields[0]; return st; }
    }
    return 0;
}

int main(void)
{
    int rain, polls;
    const char *const K = "rtdas.ksndmc.net";
    CHECK(run((int[]){5, 5}, 2, &rain, &polls) == 1 && rain == 5 && polls < 20);
    CHECK(run((int[]){35, 5, 5}, 3, &rain, &polls) == 1 && rain == 5);          /* first one damaged */
    CHECK(run((int[]){5, 35, 5, 5}, 4, &rain, &polls) == 1 && rain == 5);       /* second one damaged */
    CHECK(run((int[]){5, -2, 5}, 3, &rain, &polls) == 1 && rain == 5);          /* one lost */
    CHECK(run((int[]){5, -1, 5}, 3, &rain, &polls) == 1 && rain == 5);          /* Y read as N */
    CHECK(run((int[]){5}, 1, &rain, &polls) == 1 && rain == 5 && polls < 150);  /* only one ever came: as before */
    CHECK(run((int[]){-1}, 1, &rain, &polls) == -1);                            /* not held */
    CHECK(run((int[]){-2}, 1, &rain, &polls) == 0);                             /* CTRL silent */

    CHECK(!reply_is_web_page("+IPD\r\nHTTP/1.1 200 OK\r\nDate: x\r\n\r\nSuccess", K));
    CHECK(!reply_is_web_page("HTTP/1.1 200 OK\r\n\r\n<html>Success</html>", K));
    CHECK(!reply_is_web_page("HTTP/1.1 200 OK\r\n\r\n", K) && !reply_is_web_page("", K));
    CHECK(reply_is_web_page("HTTP/1.1 200 OK\r\n\r\n<!DOCTYPE html><body>Recharge", K));
    CHECK(reply_is_web_page("HTTP/1.1 200 OK\r\n\r\n<html><body>Recharge", K));
    CHECK(reply_is_web_page("HTTP/1.1 200 OK\r\n\r\n<html>Unsuccessful", K));
    CHECK(!reply_is_web_page("HTTP/1.1 200 OK\r\n\r\n<html>ok", "rtdasbmsk.spatika.net"));   /* answers not known: as before */
    printf(fails ? "FAILED: record_twice_test, %d checks, %d failed\n" : "ALL PASS: record_twice_test, %d checks, %d failed\n", checks, fails);
    return fails != 0;
}
