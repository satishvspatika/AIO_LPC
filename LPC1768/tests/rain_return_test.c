/* Host test (7.06): the rain total returned to a restarted CTRL is checked (main.c rain_return_check and
 * keep_cum_from_dipping, the firmware's own code; see bench/host_tests.sh). */
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include "user_config.h"
typedef struct { char present_time[16]; char slot_time[16]; unsigned short rf_tips_15m; float rf_15m_mm; float rf_cum_mm; } telemetry_data_t;
static telemetry_data_t s_frame;    /* what the CTRL reports */
static bool s_wants;
static int s_resets; static bool s_lose_reset;
static bool intermcu_845_wants_rain_total(void) { return s_wants; }
static bool intermcu_get_telemetry(telemetry_data_t *o) { *o = s_frame; return true; }
static void storage_log_debug(const char *t, const char *m) { (void)t; (void)m; }
static void hal_power_rain_reset(void) { s_resets++; if (!s_lose_reset) s_frame.rf_cum_mm = 0.0f; }
#include "rain_return.inc"
static int fails, checks;
#define CHECK(c) do { checks++; if (!(c)) { fails++; printf("FAIL line %d: %s\n", __LINE__, #c); } } while (0)
static void restart(float ctrl_mm, unsigned long tips, unsigned long taken)
{
    memset(&s_frame, 0, sizeof s_frame);
    strcpy(s_frame.slot_time, "20261216120000");
    s_frame.rf_cum_mm = ctrl_mm; s_wants = true; s_resets = 0; s_rain_back_check = false; s_lose_reset = false;
    rain_return_sent(&s_frame, tips);
    rain_return_check(NULL); CHECK(s_rain_back_check && s_resets == 0);      /* not taken yet: waits */
    s_frame.rf_cum_mm += (float)taken * RF_BUCKET_RESOLUTION; s_wants = false;
}
int main(void)
{
    telemetry_data_t use;
    rain_return_check(NULL); CHECK(s_resets == 0);                           /* nothing returned */
    restart(0.0f, 25, 25);   rain_return_check(NULL); CHECK(s_resets == 0 && !s_rain_back_check);
    restart(1.5f, 25, 25);   rain_return_check(NULL); CHECK(s_resets == 0 && !s_rain_back_check);    /* tips since the restart */
    restart(0.0f, 0, 0);     rain_return_check(NULL); CHECK(s_resets == 0 && !s_rain_back_check);
    restart(0.0f, 25, 5);    rain_return_check(NULL); CHECK(s_resets == 0 && !s_rain_back_check);    /* too low: never-dip rule */
    restart(0.0f, 25, 25);                                                   /* a slot with 4 tips closes first */
    strcpy(s_frame.slot_time, "20261216121500"); s_frame.rf_tips_15m = 4; s_frame.rf_cum_mm += 2.0f;
    rain_return_check(NULL); CHECK(s_resets == 0 && !s_rain_back_check);
    restart(0.0f, 25, 85);   rain_return_check(NULL); CHECK(s_resets == 1 && s_frame.rf_cum_mm == 0.0f);    /* 25 read as 85 */
    rain_return_check(NULL); CHECK(s_resets == 1 && !s_rain_back_check);     /* settled, not reset again */
    restart(0.0f, 0, 90);    rain_return_check(NULL); CHECK(s_resets == 1);  /* 0 read as 90 on a dry day */
    restart(0.0f, 25, 255);  use = s_frame; rain_return_check(&use); CHECK(s_resets == 1 && use.rf_cum_mm == 0.0f);  /* in a slot */
    restart(0.0f, 25, 85);   s_lose_reset = true; rain_return_check(NULL); CHECK(s_rain_back_check);
    s_lose_reset = false;    rain_return_check(NULL); CHECK(s_resets == 2 && s_frame.rf_cum_mm == 0.0f);    /* $R lost: again */
    printf(fails ? "FAILED: rain_return_test, %d checks, %d failed\n" : "ALL PASS: rain_return_test, %d checks, %d failed\n", checks, fails);
    return fails != 0;
}
