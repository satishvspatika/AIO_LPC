/* 7.07: when the office is asked again (sim7600_http_get, taken as it stands from sim7600_driver.c, on a pretend modem) */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
typedef uint32_t portTickType;
#define portTICK_RATE_MS 1
static uint32_t s_ms;
static portTickType xTaskGetTickCount(void) { return s_ms; }
static char s_http_req[1024], s_rx_temp[2048], s_get_fail[88];
static bool s_get_open, s_get_once, s_log_quiet;
static bool s_bearer_ready = true;
static char s_active_apn[32] = "apn";
static int s_activated;
static bool activate_apn(const char *a) { s_activated += !strcmp(a, "apn"); return true; }
static const char *s_host = "h";
static char s_to[4][100], s_req[200];
static int s_opens, s_asks, s_at, s_quiet;
static void radio_quiet(void) { s_quiet++; }
static struct { int status; uint32_t ms; bool no_connect; } s_play[4];
static void clear_rx(void) {}
static void delay_ms(uint32_t ms) { s_ms += ms; }
static void send_raw(const char *t) { if (!strncmp(t, "AT+CIPOPEN", 10)) snprintf(s_to[s_opens++ & 3], sizeof(s_to[0]), "%s", t); if (!strncmp(t, "GET ", 4)) { s_asks++; snprintf(s_req, sizeof(s_req), "%s", t); } }
static void close_socket_quiet(uint32_t ms) { (void)ms; }
static void get_fail_note(const char *t) { snprintf(s_get_fail, sizeof(s_get_fail), "%s", t); }
static void sim7600_http_get_close(void) { s_get_open = false; }
static bool wait_response(const char *t, uint32_t ms, char *o, size_t n)
{
    (void)o; (void)n;
    if (!strncmp(t, "+CIPOPEN", 8) && s_play[s_at].no_connect) { s_ms += ms; s_at++; return false; }
    return true;
}
static size_t get_collect(uint32_t timeout, int *status, int *body_at)
{
    (void)timeout;
    const int i = s_at++;
    s_ms += s_play[i].ms; *status = s_play[i].status; *body_at = *status ? 10 : -1;
    if (!*status) return 0;
    snprintf(s_rx_temp, sizeof(s_rx_temp), "0123456789%s", *status == 200 ? "OTA NONE" : "bad");
    return strlen(s_rx_temp);
}
#include "http_get.inc"
static int s_fails, s_checks;
#define CHECK(c) do { s_checks++; if (!(c)) { s_fails++; printf("FAIL line %d: %s\n", __LINE__, #c); } } while (0)
static int go(bool once)
{
    int len, status; s_get_open = false; s_get_once = once; s_opens = s_asks = s_at = s_quiet = 0;
    const char *b = sim7600_http_get(s_host, 80, "/x", &len, &status);
    if (b && status == 200) CHECK(len == 8 && !strcmp(b, "OTA NONE"));
    return b ? status : 0;
}
#define PLAY(...) do { memset(s_play, 0, sizeof(s_play)); __typeof__(s_play) p = { __VA_ARGS__ }; memcpy(s_play, p, sizeof(p)); } while (0)
int main(void)
{
    PLAY({200, 900});                            CHECK(go(true) == 200 && s_asks == 1);
    PLAY({400, 900}, {200, 900});                CHECK(go(true) == 200 && s_asks == 2 && s_opens == 2);  /* Damaged on the way */
    PLAY({400, 900}, {400, 900}, {200, 900});    CHECK(go(true) == 400 && s_asks == 2);                  /* Once more only */
    PLAY({0, 1000}, {200, 900});                 CHECK(go(true) == 200 && s_asks == 2 && s_opens == 2);  /* Dropped at once */
    PLAY({0, 1000}, {0, 1000}, {200, 900});      CHECK(go(true) == 0 && s_asks == 2);
    PLAY({0, 15000}, {200, 900});                CHECK(go(true) == 0 && s_asks == 1);                    /* A silent link: as before */
    PLAY({0, 0, true}, {200, 900});              CHECK(go(true) == 0 && s_asks == 0 && s_opens == 1);    /* No connection: as before */
    PLAY({404, 900}, {200, 900});                CHECK(go(true) == 404 && s_asks == 1);
    PLAY({0, 1000}, {0, 15000}, {200, 900});     CHECK(go(false) == 200 && s_asks == 3);
    PLAY({0, 15000}, {400, 900}, {200, 900});    CHECK(go(false) == 400 && s_asks == 2);
    PLAY({0, 1000}, {0, 1000}, {0, 1000});       CHECK(go(false) == 0 && s_asks == 3);
    /* The pause on 2G: with each new connection, and for each office question; not between a file's pieces */
    PLAY({200, 900});                            CHECK(go(false) == 200 && s_quiet == 1);
    { int len, st; s_at = s_quiet = 0; CHECK(sim7600_http_get("h", 80, "/x", &len, &st) && s_quiet == 0);
      s_get_once = true; s_at = s_quiet = 0; CHECK(sim7600_http_get("h", 80, "/x", &len, &st) && s_quiet == 1); }
    PLAY({400, 900}, {200, 900});                CHECK(go(true) == 200 && s_quiet == 2);
    /* Always the name it was given, in the connection and in the Host line (as the ESP32 units) */
    s_host = "office.name";
    PLAY({0, 0, true}, {0, 0, true}, {200, 900});
    CHECK(go(false) == 200 && strstr(s_to[0], "\"office.name\"") && strstr(s_to[1], "\"office.name\"") && strstr(s_to[2], "\"office.name\""));
    CHECK(!strcmp(s_req, "GET /x HTTP/1.1\r\nHost: office.name\r\nUser-Agent: aio9\r\n\r\n") && s_activated == 0);
    /* The data connection is switched on first when it is not, once */
    s_bearer_ready = false;
    PLAY({200, 900});                            CHECK(go(false) == 200 && s_activated == 1 && s_bearer_ready);
    PLAY({200, 900});                            CHECK(go(false) == 200 && s_activated == 1);
    s_bearer_ready = false; s_active_apn[0] = '\0';
    PLAY({200, 900});                            CHECK(go(false) == 200 && s_activated == 1 && !s_bearer_ready);
    printf("%s: http_get_test, %d checks, %d failed\n", s_fails ? "FAILED" : "ALL PASS", s_checks, s_fails);
    return s_fails ? 1 : 0;
}
