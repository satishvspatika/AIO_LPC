/* Host test (7.06): a SIM full of messages. The modem's AT+CMGL list is longer than the 2 KB receive
 * buffer, so its closing OK never arrives. Runs the driver's own ring, wait_response(), split_inbox()
 * and list_sms(), taken from sim7600_driver.c by bench/host_tests.sh (sms_list.inc). */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "sms_cmd.h"
#define RX_BUFFER_SIZE 2048
#define SMS_INBOX_MAX 4
static char s_rx_buf[RX_BUFFER_SIZE];
static volatile uint16_t s_rx_head, s_rx_tail;
static char s_rx_temp[RX_BUFFER_SIZE];
static bool s_log_quiet, s_list_wait;
typedef struct { int index; char from[24]; char ts[24]; char body[168]; } sms_in_t;
static sms_in_t s_inbox[SMS_INBOX_MAX];
static void storage_log_debug(const char *t, const char *m) { (void)t; (void)m; }
static void note_sms_arrival(void) {}
static void delay_ms(uint32_t ms) { (void)ms; }
static void clear_rx(void) { s_rx_head = s_rx_tail = 0; }

static struct { int used; char from[24]; char body[700]; } s_sim[60];
static void rx(const char *p)      /* as UART2_IRQHandler: what does not fit is lost */
{
    for (; *p; p++) {
        uint16_t next = (uint16_t)((s_rx_head + 1) % RX_BUFFER_SIZE);
        if (next != s_rx_tail) { s_rx_buf[s_rx_head] = *p; s_rx_head = next; }
    }
}
static bool s_modem_dead;
static void send_raw(const char *cmd)
{
    if (strncmp(cmd, "AT+CMGL", 7) != 0 || s_modem_dead) return;
    char line[900];
    for (int i = 0; i < 60; i++) {
        if (!s_sim[i].used) continue;
        snprintf(line, sizeof line, "\r\n+CMGL: %d,\"REC READ\",\"%s\",\"\",\"26/12/16,10:00:00+22\"\r\n%s\r\n", i, s_sim[i].from, s_sim[i].body);
        rx(line);
    }
    rx("\r\nOK\r\n");
}
#include "sms_list.inc"

static int s_fails;
static void check(const char *what, long got, long want)
{
    if (got != want) s_fails++;
    printf("%s %-66s got %4ld want %4ld\n", got == want ? "PASS" : "FAIL", what, got, want);
}
static void put(int i, const char *from, const char *body)
{
    s_sim[i].used = 1;
    snprintf(s_sim[i].from, sizeof s_sim[i].from, "%s", from);
    snprintf(s_sim[i].body, sizeof s_sim[i].body, "%s", body);
}
/* Checks as the firmware does: list, take whole messages, delete them. Returns the check that saw the command */
static int checks_until_command(int max)
{
    static char cap[1024];
    for (int c = 1; c <= max; c++) {
        if (!list_sms(cap, sizeof cap)) continue;
        int n = split_inbox(cap), seen = 0;
        for (int i = 0; i < n; i++) {
            if (strncmp(s_inbox[i].body, "VARSHA GET_STATUS", 17) == 0) seen = strcspn(s_inbox[i].body, "\r\n") == 17 ? 1 : -1;   /* the parser trims the line end */
            s_sim[s_inbox[i].index].used = 0;
        }
        if (seen) return seen * c;
    }
    return 0;
}
int main(void)
{
    char ad[161], ucs2[641];
    static char cap[1024];
    memset(ad, 'x', 160); ad[160] = 0; memset(ucs2, '0', 640); ucs2[640] = 0;
    put(0, "+919980945474", "VARSHA GET_STATUS");
    check("one command alone: seen at the first check", checks_until_command(3), 1);
    memset(s_sim, 0, sizeof s_sim);
    for (int i = 0; i < 39; i++) put(i, "AD-AIRTEL", ad);
    put(39, "+919980945474", "VARSHA GET_STATUS");
    check("behind 39 adverts (9 KB list): seen, whole, at check 10", checks_until_command(20), 10);
    memset(s_sim, 0, sizeof s_sim);
    for (int i = 0; i < 10; i++) put(i, "AD-AIRTEL", ucs2);
    put(10, "+919980945474", "VARSHA GET_STATUS");
    int c = checks_until_command(20);
    check("behind 10 long Kannada/Hindi adverts: seen", c > 0, 1);
    memset(s_sim, 0, sizeof s_sim);
    check("empty SIM: list taken, nothing in it", list_sms(cap, sizeof cap) && split_inbox(cap) == 0, 1);
    s_modem_dead = true;
    check("modem silent: still reported as not listed", list_sms(cap, sizeof cap), 0);
    printf("%s (%d failed)\n", s_fails ? "FAILED" : "ALL PASSED", s_fails);
    return s_fails != 0;
}
