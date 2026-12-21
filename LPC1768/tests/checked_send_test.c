/* 7.07: a record is read back from the modem before it goes out (sim7600_driver.c CHECKED_SEND), against a pretend
 * modem and a serial line that damages what the unit writes, what the modem repeats, or both. */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define RX_BUFFER_SIZE 2048
#define UART_MODEM 0
#define BLOCKING 0
static char s_rx_buf[RX_BUFFER_SIZE]; static volatile uint16_t s_rx_head, s_rx_tail;
static bool s_log_quiet, s_post_unanswered; static uint32_t now_ms; static int errors_logged;
/* the modem */
static struct { bool echo, data, open; char held[1200], cmd[200]; int nheld, ncmd, explicit_len; } M;
static char server[4000]; static int nserver;
/* the line: bursts every 4.6 ms (53 characters), 0.58 ms long (7 characters); level 0..100 % of 1 bits lost */
static struct { int p_burst, bits, out, in; bool no_echo, manner, refuse, hit_colon, eat_ctrlz, drop; int gives; } L;
static long tick; static bool burst_on;
static int phase;
static char line(char c, int on) {
    if (!on || !burst_on || ((tick + phase) % 53) >= 7) return c;
    unsigned char u = (unsigned char)c;
    for (int b = 0; b < 7; b++) if ((u >> b & 1) && rand() % 100 < L.bits) u &= (unsigned char)~(1u << b);
    return (char)u;
}
static void rx(const char *t, int n, bool wire) { for (int i = 0; i < n; i++) { s_rx_buf[s_rx_head] = wire ? line(t[i], L.in) : t[i]; s_rx_head = (uint16_t)((s_rx_head + 1) % RX_BUFFER_SIZE); } }
static void say(const char *t) { rx(t, (int)strlen(t), false); }
static void deliver(void) { char b[60]; memcpy(server + nserver, M.held, (size_t)M.nheld); nserver += M.nheld; M.data = false;
    snprintf(b, sizeof b, "\r\nOK\r\n\r\n+CIPSEND: 0,%d,%d\r\n", M.nheld, M.nheld); say(b); M.nheld = 0; }
static void modem_char(char c) {
    if (M.data) {
        if (M.explicit_len) { M.held[M.nheld++] = c; if (M.nheld == M.explicit_len) deliver(); return; }
        if (c == 0x1A) { if (L.drop) { M.data = false; say("\r\nERROR\r\n"); return; } deliver(); return; }
        if (c == 0x1B) { M.data = false; M.nheld = 0; say("\r\nERROR\r\n"); return; }
        if (M.nheld < 1100) M.held[M.nheld++] = c;
        if (M.echo && !L.no_echo && !(L.manner && c == '\n')) rx(&c, 1, true);
        return;
    }
    if (M.echo) rx(&c, 1, false);
    if (c != '\n' && M.ncmd < 190) { M.cmd[M.ncmd++] = c; if (c != '\r') return; } else return;
    M.cmd[M.ncmd - 1] = 0; M.ncmd = 0;
    char *a = strstr(M.cmd, "AT"); if (!a) { return; }
    if (!strcmp(a, "ATE1")) { M.echo = true; say("\r\nOK\r\n"); }
    else if (!strcmp(a, "ATE0")) { M.echo = false; say("\r\nOK\r\n"); }
    else if (!strncmp(a, "AT+CIPSEND=0,", 13)) {
        M.explicit_len = atoi(a + 13); M.nheld = 0;
        if (!M.explicit_len) L.gives++;
        if (!M.explicit_len && L.refuse) { say("\r\nERROR\r\n"); return; }
        M.data = true; burst_on = rand() % 100 < L.p_burst; phase = rand() % 53; say("\r\n>");
    } else say("\r\nERROR\r\n");
}
static void UART_Send(int u, uint8_t *d, uint32_t n, int b) { (void)u; (void)b;
    for (uint32_t i = 0; i < n; i++) { char c = (char)d[i];
        if (M.data && c == 0x1A && L.eat_ctrlz) { L.eat_ctrlz = false; c = 0x12; }
        else if (M.data && n > 1) { tick++; /* the echo goes back at the same time */ if (L.hit_colon && c == ':') { L.hit_colon = false; c = 0x1A; } else c = line(c, L.out); }
        modem_char(c); } }
static void storage_log_debug(const char *t, const char *m) { (void)m; if (!strcmp(t, "ERROR")) errors_logged++; }
static void send_raw(const char *c) { UART_Send(0, (uint8_t *)(uintptr_t)c, (uint32_t)strlen(c), 0); }
static void clear_rx(void) { s_rx_head = s_rx_tail = 0; }
static void delay_ms(uint32_t ms) { now_ms += ms; }
static bool wait_response(const char *e, uint32_t t, char *o, size_t n) { (void)o; (void)n; s_rx_buf[s_rx_head] = 0;
    if (strstr(s_rx_buf, e)) { clear_rx(); now_ms += 30; return true; }
    if (strstr(s_rx_buf, "ERROR")) { clear_rx(); now_ms += 30; return false; }
    now_ms += t; return false; }
#include "checked_send.inc"

static const char REQ[] = "POST /rest/post_data HTTP/1.1\r\nHost: rtdas.ksndmc.net:8080\r\nContent-Type: application/x-www-form-urlencoded\r\n"
    "Content-Length: 131\r\nConnection: close\r\n\r\nstn_id=001961&rec_time=2026-12-21,12:45&key=9f3cA71d&rainfall=12.50&temp=31.4&humid=67&w_speed=0.0&signal=-075&bat_volt=13.2&solar=1";
static int fails;
static void check(bool ok, const char *what) { if (!ok) { fails++; printf("FAIL %s\n", what); } }
static void reset(void) { memset(&M, 0, sizeof M); memset(&L, 0, sizeof L); nserver = 0; now_ms = 0; errors_logged = 0; tick = 0; s_echo_useless = s_wire_damaged = s_post_unanswered = false; clear_rx(); burst_on = false; }
static bool arrived(void) { return nserver >= (int)sizeof REQ - 1 && !memcmp(server, REQ, sizeof REQ - 1); }
/* What the server could store as a record: the whole length came */
static bool whole(void) { return nserver >= (int)sizeof REQ - 1; }

int main(void)
{
    const uint16_t n = sizeof REQ - 1;
    reset(); check(send_checked(REQ, n) == CHECKED_SENT && arrived() && nserver == n && L.gives == 1 && s_post_unanswered, "clean line: once, whole, unchanged");
    check(now_ms < 300, "clean line: under 0.3 s"); echo_off(); check(!M.echo, "echo off again");
    reset(); L.no_echo = true; check(send_checked(REQ, n) == CHECKED_ORDINARY && nserver == 0 && !M.data && s_echo_useless && now_ms < 1000, "modem repeats nothing: ordinary way, once, under 1 s");
    reset(); L.manner = true; check(send_checked(REQ, n) == CHECKED_ORDINARY && nserver == 0 && !M.data && s_echo_useless, "modem repeats it changed the same way: ordinary way");
    reset(); L.refuse = true; check(send_checked(REQ, n) == CHECKED_ORDINARY && nserver == 0 && !s_wire_damaged && now_ms < 1000, "no length refused: ordinary way");
    reset(); L.hit_colon = true; check(send_checked(REQ, n) == CHECKED_FAILED && !whole() && s_wire_damaged && !s_post_unanswered, "a ':' turned into Ctrl+Z: no whole request, new connection");
    reset(); L.eat_ctrlz = true; check(send_checked(REQ, n) == CHECKED_SENT && arrived(), "Ctrl+Z damaged: given again");
    reset(); L.drop = true; check(send_checked(REQ, n) == CHECKED_SENT && nserver == 0 && s_post_unanswered, "connection gone at Ctrl+Z: no answer, as before");
    /* The real strength (47 % of 1 bits), weaker ones, each direction, bursts in some or all tries */
    static const int bits[] = { 3, 10, 47 }, p[] = { 30, 100 };
    long runs = 0, sent = 0, kept = 0, wrong = 0; uint32_t worst = 0;
    for (int b = 0; b < 3; b++) for (int q = 0; q < 2; q++) for (int dir = 1; dir < 4; dir++) {
        long ok = 0, t = 0;
        for (int i = 0; i < 2000; i++) {
            srand((unsigned)(b * 100000 + q * 50000 + dir * 10000 + i));
            reset(); L.p_burst = p[q]; L.bits = bits[b]; L.out = dir & 1; L.in = dir >> 1;
            int r = send_checked(REQ, n);
            if (r == CHECKED_FAILED) { if (whole()) wrong++; nserver = 0; if (M.data) wrong++; r = send_checked(REQ, n); }     /* The second way: a new connection */
            runs++; t += now_ms; if (now_ms > worst) worst = now_ms;
            if (r == CHECKED_SENT) { if (arrived()) { ok++; sent++; } else wrong++; }
            else if (r == CHECKED_FAILED) { kept++; if (whole()) wrong++; }
            else { wrong++; }
            if (M.data) wrong++;
        }
        printf("  %2d %% of bits, bursts in %3d %% of tries, %s: %ld of 2000 sent right, mean %ld ms\n", bits[b], p[q], dir == 1 ? "to the modem" : dir == 2 ? "from the modem" : "both ways", ok, t / 2000);
    }
    check(wrong == 0, "no damaged record ever goes out, no modem left waiting for data");
    check(sent * 100 > runs * 95, "over 95 % still go at once");
    check(worst < 45000, "never over 45 s");
    printf("%s: checked_send_test, %ld runs: %ld sent right, %ld kept for later, %ld wrong, longest %u ms\n", fails ? "FAILED" : "ALL PASS", runs, sent, kept, wrong, worst);
    return fails != 0;
}
